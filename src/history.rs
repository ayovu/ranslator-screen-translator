//! Translation history: successful translations, kept only on this computer.
//!
//! Entries are JSON lines in `$XDG_DATA_HOME/ranslator/history.jsonl` (owner-only, 0600). A new
//! translation appends one line; deleting, starring and the size cap rewrite the file through an
//! atomic replacement. Nothing is recorded while `history.enabled` is off, and nothing at all
//! until the application activates a store with [`activate`], so tests and command-line tools
//! never write to a person's history.
//!
//! Native messages: `history_list {query, limit, pinned}` → `history_items {items, query,
//! pinned, total, enabled}`; `history_clear`, `history_delete {id}` and `history_pin {id,
//! pinned}` answer with `history_changed`, which is also sent after each new entry.
use crate::{config::Config, modes::Emitter, provider::Translation};
use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    fs,
    io::Write,
    path::{Path, PathBuf},
    sync::{Mutex, OnceLock},
    time::{SystemTime, UNIX_EPOCH},
};

/// Longer source or translated text is stored truncated, marked with `truncated`.
pub const MAX_TEXT_BYTES: usize = 8 * 1024;
/// The file is compacted below this size by dropping the oldest unstarred entries.
pub const MAX_FILE_BYTES: usize = 2 * 1024 * 1024;
/// Translate-as-you-type refines one entry while its text grows or shrinks within this time.
const TYPING_MERGE_MS: u64 = 120_000;

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    pub enabled: bool,
    /// Starred entries are kept beyond this limit.
    pub max_entries: usize,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            max_entries: 500,
        }
    }
}
impl Options {
    fn cap(&self) -> usize {
        self.max_entries.clamp(10, 5000)
    }
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Entry {
    pub id: String,
    /// Unix time in milliseconds.
    pub time: u64,
    /// `window`, `selection`, `snapshot` or `dictation`.
    pub origin: String,
    pub source_text: String,
    pub text: String,
    /// Languages of the result: the detected source and the target.
    pub source: String,
    pub target: String,
    /// Languages that were asked for, such as `auto`; restored when the entry is reopened.
    pub requested_source: String,
    pub requested_target: String,
    pub provider: String,
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    pub pinned: bool,
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    pub truncated: bool,
}
impl Entry {
    pub fn new(
        origin: &str,
        source_text: &str,
        requested: (&str, &str),
        translation: &Translation,
    ) -> Self {
        let time = now();
        Self {
            id: format!("{time:x}-{:x}", std::process::id() ^ counter()),
            time,
            origin: origin.into(),
            source_text: source_text.trim().into(),
            text: translation.text.trim().into(),
            source: translation.source.clone(),
            target: translation.target.clone(),
            requested_source: requested.0.into(),
            requested_target: requested.1.into(),
            provider: translation.provider.clone(),
            pinned: false,
            truncated: false,
        }
    }
    fn same_translation(&self, other: &Entry) -> bool {
        self.source_text == other.source_text
            && self.text == other.text
            && self.source == other.source
            && self.target == other.target
    }
    /// A later request while typing in the translator replaces the entry it extends or trims.
    fn refines(&self, earlier: &Entry) -> bool {
        let (new, old) = (self.source_text.as_str(), earlier.source_text.as_str());
        self.origin == "window"
            && earlier.origin == "window"
            && !earlier.pinned
            && self.requested_source == earlier.requested_source
            && self.requested_target == earlier.requested_target
            && self.time.saturating_sub(earlier.time) <= TYPING_MERGE_MS
            && (new.starts_with(old) || old.starts_with(new))
    }
}

fn now() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_millis() as u64)
}
fn counter() -> u32 {
    static NEXT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(1);
    NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
}
fn truncate(text: &mut String) -> bool {
    if text.len() <= MAX_TEXT_BYTES {
        return false;
    }
    let mut end = MAX_TEXT_BYTES;
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    text.truncate(end);
    true
}

/// Origin of a controller translation request, from its request id.
pub fn origin(request_id: &str) -> &'static str {
    if request_id.starts_with("selection-") {
        "selection"
    } else if request_id.starts_with("dictate-") {
        "dictation"
    } else {
        "window"
    }
}

/// `$XDG_DATA_HOME/ranslator/history.jsonl`, or the platform's data directory.
pub fn default_path() -> PathBuf {
    path_from(
        std::env::var_os("XDG_DATA_HOME"),
        std::env::var_os("HOME"),
        cfg!(target_os = "macos"),
    )
}
fn path_from(
    data_home: Option<std::ffi::OsString>,
    home: Option<std::ffi::OsString>,
    macos: bool,
) -> PathBuf {
    let base = data_home
        .map(PathBuf::from)
        .filter(|path| path.is_absolute())
        .unwrap_or_else(|| {
            let home = PathBuf::from(home.unwrap_or_default());
            if macos {
                home.join("Library/Application Support")
            } else {
                home.join(".local/share")
            }
        });
    base.join("ranslator/history.jsonl")
}

/// One history file. Every operation holds the store's lock, so appends, rewrites and reads
/// from different threads never interleave.
pub struct Store {
    path: PathBuf,
    lock: Mutex<()>,
}
impl Store {
    pub fn new(path: impl Into<PathBuf>) -> Self {
        Self {
            path: path.into(),
            lock: Mutex::new(()),
        }
    }
    pub fn path(&self) -> &Path {
        &self.path
    }
    fn guard(&self) -> std::sync::MutexGuard<'_, ()> {
        self.lock.lock().unwrap_or_else(|e| e.into_inner())
    }
    /// Oldest first. A missing file is an empty history; damaged lines are skipped.
    fn read(&self) -> Result<Vec<Entry>> {
        let data = match fs::read(&self.path) {
            Ok(data) => data,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(vec![]),
            Err(e) => return Err(e).context("Could not read translation history"),
        };
        Ok(data
            .split(|&b| b == b'\n')
            .filter_map(|line| serde_json::from_slice::<Entry>(line).ok())
            .filter(|entry| !entry.id.is_empty())
            .collect())
    }
    fn parent(&self) -> Result<&Path> {
        let parent = self.path.parent().context("History path has no parent")?;
        fs::create_dir_all(parent)?;
        Ok(parent)
    }
    fn write_all(&self, entries: &[Entry]) -> Result<()> {
        if entries.is_empty() {
            return self.remove();
        }
        let mut file = tempfile::NamedTempFile::new_in(self.parent()?)?;
        // NamedTempFile is created 0600 on Unix; the atomic replacement keeps it.
        for entry in entries {
            serde_json::to_writer(&mut file, entry)?;
            file.write_all(b"\n")?;
        }
        file.as_file().sync_all()?;
        file.persist(&self.path).map_err(|e| e.error)?;
        Ok(())
    }
    fn append(&self, entry: &Entry) -> Result<()> {
        let mut options = fs::OpenOptions::new();
        options.create(true).append(true);
        #[cfg(unix)]
        std::os::unix::fs::OpenOptionsExt::mode(&mut options, 0o600);
        self.parent()?;
        let mut file = options.open(&self.path)?;
        let mut line = serde_json::to_vec(entry)?;
        line.push(b'\n');
        // One write per line: with O_APPEND a reader never sees half of two lines interleaved.
        file.write_all(&line)?;
        Ok(())
    }
    fn remove(&self) -> Result<()> {
        match fs::remove_file(&self.path) {
            Err(e) if e.kind() != std::io::ErrorKind::NotFound => Err(e.into()),
            _ => Ok(()),
        }
    }
    /// Adds a translation. Returns false when nothing changed: history is off, the text is
    /// empty, or the entry repeats the newest one.
    pub fn record(&self, options: &Options, mut entry: Entry) -> Result<bool> {
        if !options.enabled || entry.source_text.trim().is_empty() || entry.text.trim().is_empty() {
            return Ok(false);
        }
        entry.truncated |= truncate(&mut entry.source_text);
        entry.truncated |= truncate(&mut entry.text);
        let _guard = self.guard();
        let mut entries = self.read()?;
        let mut bytes = fs::metadata(&self.path).map_or(0, |m| m.len() as usize);
        let rewrite = match entries.last() {
            Some(last) if last.same_translation(&entry) => return Ok(false),
            Some(last) if entry.refines(last) => {
                entries.pop();
                true
            }
            _ => false,
        };
        bytes += line_size(&entry);
        entries.push(entry);
        if rewrite || entries.len() > options.cap() || bytes > MAX_FILE_BYTES {
            compact(&mut entries, options.cap());
            self.write_all(&entries)?;
        } else {
            self.append(entries.last().expect("just pushed"))?;
        }
        Ok(true)
    }
    /// Newest first, filtered by a case-insensitive query over both texts. Returns the
    /// matching entries (at most `limit`) and the number of entries in the whole history.
    pub fn list(
        &self,
        query: &str,
        pinned_only: bool,
        limit: usize,
    ) -> Result<(Vec<Entry>, usize)> {
        let entries = {
            let _guard = self.guard();
            self.read()?
        };
        let total = entries.len();
        let query = query.trim().to_lowercase();
        let items = entries
            .into_iter()
            .rev()
            .filter(|e| !pinned_only || e.pinned)
            .filter(|e| {
                query.is_empty()
                    || e.source_text.to_lowercase().contains(&query)
                    || e.text.to_lowercase().contains(&query)
            })
            .take(limit.clamp(1, 1000))
            .collect();
        Ok((items, total))
    }
    pub fn clear(&self) -> Result<()> {
        let _guard = self.guard();
        self.remove()
    }
    /// Returns false when no entry has this id.
    pub fn delete(&self, id: &str) -> Result<bool> {
        let _guard = self.guard();
        let mut entries = self.read()?;
        let before = entries.len();
        entries.retain(|e| e.id != id);
        if entries.len() == before {
            return Ok(false);
        }
        self.write_all(&entries)?;
        Ok(true)
    }
    /// Stars or unstars an entry. Returns false when no entry has this id.
    pub fn pin(&self, id: &str, pinned: bool) -> Result<bool> {
        let _guard = self.guard();
        let mut entries = self.read()?;
        let Some(entry) = entries.iter_mut().find(|e| e.id == id) else {
            return Ok(false);
        };
        if entry.pinned == pinned {
            return Ok(true);
        }
        entry.pinned = pinned;
        self.write_all(&entries)?;
        Ok(true)
    }
}

fn line_size(entry: &Entry) -> usize {
    serde_json::to_vec(entry).map_or(0, |line| line.len() + 1)
}

/// Drops the oldest unstarred entries until both limits hold. A full file shrinks to 7/8 of
/// its limit, so the following translations append instead of rewriting it each time.
fn compact(entries: &mut Vec<Entry>, cap: usize) {
    let mut bytes: usize = entries.iter().map(line_size).sum();
    let limit = if bytes > MAX_FILE_BYTES {
        MAX_FILE_BYTES / 8 * 7
    } else {
        MAX_FILE_BYTES
    };
    let mut count = entries.len();
    let mut keep = vec![true; entries.len()];
    // Never drop the newest entry, even when it alone is large.
    for (index, entry) in entries
        .iter()
        .enumerate()
        .take(entries.len().saturating_sub(1))
    {
        if count <= cap && bytes <= limit {
            break;
        }
        if !entry.pinned {
            keep[index] = false;
            count -= 1;
            bytes = bytes.saturating_sub(line_size(entry));
        }
    }
    let mut keep = keep.into_iter();
    entries.retain(|_| keep.next().unwrap_or(true));
}

struct Active {
    store: Store,
    notify: Emitter,
}
static ACTIVE: OnceLock<Active> = OnceLock::new();

/// Enables recording for this process. Called once by the application's controller.
pub fn activate(path: PathBuf, notify: Emitter) {
    let _ = ACTIVE.set(Active {
        store: Store::new(path),
        notify,
    });
}

/// Records a successful translation when the store is active and history is on. Runs on the
/// caller's thread: call it from worker threads, never from the controller loop.
pub fn record(
    config: &Config,
    origin: &str,
    source_text: &str,
    requested: (&str, &str),
    translation: &Translation,
) {
    let Some(active) = ACTIVE.get() else {
        return;
    };
    if !config.history.enabled {
        return;
    }
    match active.store.record(
        &config.history,
        Entry::new(origin, source_text, requested, translation),
    ) {
        Ok(true) => (active.notify)(json!({"type":"history_changed"})),
        Ok(false) => (),
        Err(e) => eprintln!("Ranslator: could not save translation history: {e:#}"),
    }
}

/// Handles a `history_*` message from the native interface on a worker thread.
pub fn handle(config: &Config, message: &Value) {
    let Some(active) = ACTIVE.get() else {
        return;
    };
    let enabled = config.history.enabled;
    let message = message.clone();
    std::thread::spawn(move || {
        let store = &active.store;
        let id = message["id"].as_str().unwrap_or("");
        let reply = match message["type"].as_str().unwrap_or("") {
            "history_list" => {
                let query = message["query"].as_str().unwrap_or("");
                let pinned = message["pinned"].as_bool().unwrap_or(false);
                let limit = message["limit"].as_u64().unwrap_or(200) as usize;
                store.list(query, pinned, limit).map(|(items, total)| {
                    json!({"type":"history_items", "items":items, "query":query,
                        "pinned":pinned, "total":total, "enabled":enabled})
                })
            }
            "history_clear" => store.clear().map(|()| json!({"type":"history_changed"})),
            "history_delete" => store.delete(id).map(|_| json!({"type":"history_changed"})),
            "history_pin" => store
                .pin(id, message["pinned"].as_bool().unwrap_or(true))
                .map(|_| json!({"type":"history_changed"})),
            _ => return,
        };
        (active.notify)(
            reply.unwrap_or_else(|e| json!({"type":"history_error", "text":format!("{e:#}")})),
        );
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    fn translation(text: &str) -> Translation {
        Translation {
            text: text.into(),
            source: "en".into(),
            target: "ru".into(),
            provider: "test".into(),
        }
    }
    fn entry(origin: &str, source: &str, result: &str) -> Entry {
        Entry::new(origin, source, ("auto", "auto"), &translation(result))
    }

    #[test]
    fn default_path_follows_xdg_data_home_and_falls_back_to_home() {
        assert_eq!(
            path_from(Some("/data".into()), Some("/home/a".into()), false),
            PathBuf::from("/data/ranslator/history.jsonl")
        );
        // A relative XDG_DATA_HOME is invalid by the specification.
        assert_eq!(
            path_from(Some("relative".into()), Some("/home/a".into()), false),
            PathBuf::from("/home/a/.local/share/ranslator/history.jsonl")
        );
        assert_eq!(
            path_from(None, Some("/Users/a".into()), true),
            PathBuf::from("/Users/a/Library/Application Support/ranslator/history.jsonl")
        );
    }

    #[test]
    fn origins_follow_request_ids() {
        assert_eq!(origin("selection-4"), "selection");
        assert_eq!(origin("dictate-1"), "dictation");
        assert_eq!(origin("0f3c1a"), "window");
    }

    #[test]
    fn inactive_history_never_records() {
        // Tests never activate the process-wide store, so translations are not written.
        record(
            &Config::default(),
            "window",
            "Hello",
            ("auto", "auto"),
            &translation("Привет"),
        );
        assert!(ACTIVE.get().is_none());
    }

    #[test]
    fn truncation_keeps_utf8_boundaries() {
        let mut text = "й".repeat(MAX_TEXT_BYTES);
        assert!(truncate(&mut text));
        assert!(text.len() <= MAX_TEXT_BYTES);
        assert!(text.chars().all(|c| c == 'й'));
        let mut short = "short".to_string();
        assert!(!truncate(&mut short));
    }

    #[test]
    fn typing_refines_one_window_entry_but_not_selections() {
        let dir = tempfile::tempdir().unwrap();
        let store = Store::new(dir.path().join("history.jsonl"));
        let options = Options::default();
        for text in ["Hel", "Hello", "Hello wor", "Hello world"] {
            assert!(store.record(&options, entry("window", text, text)).unwrap());
        }
        let (items, total) = store.list("", false, 10).unwrap();
        assert_eq!(total, 1);
        assert_eq!(items[0].source_text, "Hello world");
        // A selection is never folded into the window's entry.
        assert!(
            store
                .record(&options, entry("selection", "Hello world!", "x"))
                .unwrap()
        );
        assert!(
            store
                .record(&options, entry("window", "Goodbye", "y"))
                .unwrap()
        );
        assert_eq!(store.list("", false, 10).unwrap().1, 3);
    }
}
