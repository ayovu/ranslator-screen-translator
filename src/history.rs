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
//!
//! Image searches from Search area are kept beside the translations ([`Searches`]):
//! `searches.jsonl` and their pictures in `searches/<id>.png`. `history_search {path, engine,
//! url, session}` records one from a picture the native side wrote to the temporary directory
//! (the file is moved into the history, or deleted when history is off); `history_list {kind:
//! "searches"}` answers `history_items {kind: "searches", items: [{id, time, engine, url,
//! session, image}]}` with `image` the stored picture's path, and `history_delete {id, kind:
//! "searches"}` deletes one with its picture. `history_clear` deletes both histories and every stored picture.
use crate::{config::Config, modes::Emitter, provider::Translation};
use anyhow::{Context, Result, bail};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    fs,
    io::{Read, Write},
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

/// The most image searches kept; older ones go with their pictures.
pub const MAX_SEARCHES: usize = 200;
/// Pictures larger than this are not kept (the native side stores at most 512 px).
pub const MAX_SEARCH_IMAGE_BYTES: u64 = 4 * 1024 * 1024;

/// One image search from Search area.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Search {
    pub id: String,
    /// Unix time in milliseconds.
    pub time: u64,
    /// One of `modes::visual_search::ENGINES`.
    pub engine: String,
    /// The results page when another session can open it (Bing, Yandex); empty for Google Lens
    /// and TinEye, whose results are searched again.
    #[serde(skip_serializing_if = "String::is_empty")]
    pub url: String,
    /// The Search area session (one overlay's results), so History reopens them together.
    #[serde(skip_serializing_if = "String::is_empty")]
    pub session: String,
}

/// Image searches: `searches.jsonl` and a picture per search in `searches/<id>.png`, both
/// owner-only. Every operation holds the store's lock.
pub struct Searches {
    path: PathBuf,
    images: PathBuf,
    lock: Mutex<()>,
}
impl Searches {
    /// The searches kept beside the translation history at `history` (`history.jsonl`).
    pub fn beside(history: &Path) -> Self {
        let directory = history.parent().unwrap_or(Path::new("."));
        Self {
            path: directory.join("searches.jsonl"),
            images: directory.join("searches"),
            lock: Mutex::new(()),
        }
    }
    pub fn image(&self, id: &str) -> PathBuf {
        self.images.join(format!("{id}.png"))
    }
    fn guard(&self) -> std::sync::MutexGuard<'_, ()> {
        self.lock.lock().unwrap_or_else(|e| e.into_inner())
    }
    fn read(&self) -> Result<Vec<Search>> {
        let data = match fs::read(&self.path) {
            Ok(data) => data,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(vec![]),
            Err(e) => return Err(e).context("Could not read the search history"),
        };
        Ok(data
            .split(|&b| b == b'\n')
            .filter_map(|line| serde_json::from_slice::<Search>(line).ok())
            .filter(|search| valid_id(&search.id))
            .collect())
    }
    fn write_all(&self, searches: &[Search]) -> Result<()> {
        if searches.is_empty() {
            return remove_file(&self.path);
        }
        let parent = self.path.parent().context("History path has no parent")?;
        fs::create_dir_all(parent)?;
        let mut file = tempfile::NamedTempFile::new_in(parent)?;
        for search in searches {
            serde_json::to_writer(&mut file, search)?;
            file.write_all(b"\n")?;
        }
        file.as_file().sync_all()?;
        file.persist(&self.path).map_err(|e| e.error)?;
        Ok(())
    }
    /// Keeps the picture at `picture` (moved into the store) as a new search. Returns false
    /// when history is off; the picture is deleted then, too.
    pub fn record(
        &self,
        options: &Options,
        engine: &str,
        url: &str,
        picture: &Path,
    ) -> Result<bool> {
        self.record_in(options, engine, url, "", picture)
    }
    /// [`Searches::record`] for a search of the Search area session `session` (kept when it
    /// is a valid id).
    pub fn record_in(
        &self,
        options: &Options,
        engine: &str,
        url: &str,
        session: &str,
        picture: &Path,
    ) -> Result<bool> {
        if !options.enabled {
            let _ = fs::remove_file(picture);
            return Ok(false);
        }
        let image = {
            let read = fs::File::open(picture).and_then(|file| {
                let mut data = Vec::new();
                file.take(MAX_SEARCH_IMAGE_BYTES + 1)
                    .read_to_end(&mut data)
                    .map(|_| data)
            });
            let _ = fs::remove_file(picture);
            read.context("Could not save the search in history")?
        };
        if image.len() as u64 > MAX_SEARCH_IMAGE_BYTES || !image.starts_with(b"\x89PNG") {
            bail!("Could not save the search in history");
        }
        let time = now();
        let search = Search {
            id: format!("s{time:x}-{:x}", std::process::id() ^ counter()),
            time,
            engine: engine.into(),
            url: if crate::modes::visual_search::reopenable(engine, url) {
                url.into()
            } else {
                String::new()
            },
            session: if valid_id(session) {
                session.into()
            } else {
                String::new()
            },
        };
        let _guard = self.guard();
        create_private_dir(&self.images)?;
        let mut file = tempfile::NamedTempFile::new_in(&self.images)?;
        file.write_all(&image)?;
        file.persist(self.image(&search.id)).map_err(|e| e.error)?;
        let mut searches = self.read()?;
        searches.push(search);
        let dropped = searches.len().saturating_sub(MAX_SEARCHES);
        for old in searches.drain(..dropped) {
            let _ = fs::remove_file(self.image(&old.id));
        }
        self.write_all(&searches)?;
        Ok(true)
    }
    /// Newest first, filtered by a case-insensitive query over the engine. Returns the matches
    /// (at most `limit`) and the number of searches.
    pub fn list(&self, query: &str, limit: usize) -> Result<(Vec<Search>, usize)> {
        let searches = {
            let _guard = self.guard();
            self.read()?
        };
        let total = searches.len();
        let query = query.trim().to_lowercase();
        let items = searches
            .into_iter()
            .rev()
            .filter(|search| {
                query.is_empty()
                    || search.engine.contains(&query)
                    || crate::modes::visual_search::engine_name(&search.engine)
                        .to_lowercase()
                        .contains(&query)
            })
            .take(limit.clamp(1, 1000))
            .collect();
        Ok((items, total))
    }
    /// Returns false when no search has this id.
    pub fn delete(&self, id: &str) -> Result<bool> {
        let _guard = self.guard();
        let mut searches = self.read()?;
        let before = searches.len();
        searches.retain(|search| search.id != id);
        if searches.len() == before {
            return Ok(false);
        }
        if valid_id(id) {
            let _ = fs::remove_file(self.image(id));
        }
        self.write_all(&searches)?;
        Ok(true)
    }
    /// Deletes every search and every stored picture.
    pub fn clear(&self) -> Result<()> {
        let _guard = self.guard();
        remove_file(&self.path)?;
        match fs::remove_dir_all(&self.images) {
            Err(e) if e.kind() != std::io::ErrorKind::NotFound => Err(e.into()),
            _ => Ok(()),
        }
    }
}
/// Ids name picture files, so only the characters [`Searches::record`] uses are accepted.
fn valid_id(id: &str) -> bool {
    !id.is_empty() && id.len() <= 64 && id.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
}
fn remove_file(path: &Path) -> Result<()> {
    match fs::remove_file(path) {
        Err(e) if e.kind() != std::io::ErrorKind::NotFound => Err(e.into()),
        _ => Ok(()),
    }
}
fn create_private_dir(path: &Path) -> Result<()> {
    let mut builder = fs::DirBuilder::new();
    builder.recursive(true);
    #[cfg(unix)]
    std::os::unix::fs::DirBuilderExt::mode(&mut builder, 0o700);
    builder.create(path)?;
    Ok(())
}
/// Only pictures the native side wrote for this purpose are taken: `visual-search-*.png`.
fn search_picture(path: &str) -> Option<PathBuf> {
    let path = PathBuf::from(path);
    let name = path.file_name()?.to_str()?;
    (path.is_absolute() && name.starts_with("visual-search-") && name.ends_with(".png"))
        .then_some(path)
}

struct Active {
    store: Store,
    searches: Searches,
    notify: Emitter,
}
static ACTIVE: OnceLock<Active> = OnceLock::new();

/// Enables recording for this process. Called once by the application's controller.
pub fn activate(path: PathBuf, notify: Emitter) {
    let _ = ACTIVE.set(Active {
        searches: Searches::beside(&path),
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
    let picture = (message["type"] == "history_search")
        .then(|| search_picture(message["path"].as_str().unwrap_or("")))
        .flatten();
    let Some(active) = ACTIVE.get() else {
        // Nothing keeps history in this process: the picture is not kept either.
        if let Some(picture) = picture {
            let _ = fs::remove_file(picture);
        }
        return;
    };
    let options = config.history.clone();
    let enabled = options.enabled;
    let message = message.clone();
    std::thread::spawn(move || {
        let store = &active.store;
        let searches = &active.searches;
        let id = message["id"].as_str().unwrap_or("");
        let kind = message["kind"].as_str().unwrap_or("");
        let reply = match message["type"].as_str().unwrap_or("") {
            "history_list" if kind == "searches" => {
                let query = message["query"].as_str().unwrap_or("");
                let limit = message["limit"].as_u64().unwrap_or(200) as usize;
                searches.list(query, limit).map(|(items, total)| {
                    let items: Vec<Value> = items
                        .into_iter()
                        .map(|search| {
                            let image = searches.image(&search.id);
                            let mut item = json!(search);
                            item["image"] = json!(image);
                            item
                        })
                        .collect();
                    json!({"type":"history_items", "kind":"searches", "items":items,
                        "query":query, "pinned":false, "total":total, "enabled":enabled})
                })
            }
            "history_list" => {
                let query = message["query"].as_str().unwrap_or("");
                let pinned = message["pinned"].as_bool().unwrap_or(false);
                let limit = message["limit"].as_u64().unwrap_or(200) as usize;
                store.list(query, pinned, limit).map(|(items, total)| {
                    json!({"type":"history_items", "items":items, "query":query,
                        "pinned":pinned, "total":total, "enabled":enabled})
                })
            }
            "history_search" => {
                let engine = message["engine"].as_str().unwrap_or("");
                match picture {
                    Some(picture) if crate::modes::visual_search::ENGINES.contains(&engine) => {
                        let url = message["url"].as_str().unwrap_or("");
                        let session = message["session"].as_str().unwrap_or("");
                        match searches.record_in(&options, engine, url, session, &picture) {
                            Ok(true) => Ok(json!({"type":"history_changed"})),
                            Ok(false) => return,
                            Err(e) => Err(e),
                        }
                    }
                    Some(picture) => {
                        let _ = fs::remove_file(picture);
                        return;
                    }
                    None => return,
                }
            }
            "history_clear" => store
                .clear()
                .and_then(|()| searches.clear())
                .map(|()| json!({"type":"history_changed"})),
            "history_delete" if kind == "searches" => searches
                .delete(id)
                .map(|_| json!({"type":"history_changed"})),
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

    const PNG: &[u8] = b"\x89PNG\r\n\x1a\nsynthetic";

    fn picture(directory: &Path, name: &str) -> PathBuf {
        let path = directory.join(name);
        std::fs::write(&path, PNG).unwrap();
        path
    }

    #[test]
    fn searches_keep_pictures_and_reopenable_urls_and_clear_them() {
        let data = tempfile::tempdir().unwrap();
        let temporary = tempfile::tempdir().unwrap();
        let searches = Searches::beside(&data.path().join("ranslator/history.jsonl"));
        let options = Options::default();
        let bing = "https://www.bing.com/images/search?view=detailV2&insightsToken=bcid_X";
        let first = picture(temporary.path(), "visual-search-a.png");
        assert!(searches.record(&options, "bing", bing, &first).unwrap());
        assert!(!first.exists(), "the picture moves into the history");
        let second = picture(temporary.path(), "visual-search-b.png");
        // Google's results URL cannot be reopened elsewhere, so it is not kept.
        let google = "https://www.google.com/search?vsrid=X";
        assert!(
            searches
                .record(&options, "google", google, &second)
                .unwrap()
        );
        let (items, total) = searches.list("", 10).unwrap();
        assert_eq!(total, 2);
        assert_eq!(items[0].engine, "google");
        assert_eq!(items[0].url, "");
        assert_eq!(items[1].url, bing);
        for item in &items {
            assert_eq!(std::fs::read(searches.image(&item.id)).unwrap(), PNG);
        }
        assert_eq!(searches.list("lens", 10).unwrap().0.len(), 1);
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let images = data.path().join("ranslator/searches");
            let mode = std::fs::metadata(&images).unwrap().permissions().mode();
            assert_eq!(mode & 0o777, 0o700);
            let file = std::fs::metadata(searches.image(&items[0].id)).unwrap();
            assert_eq!(file.permissions().mode() & 0o077, 0);
        }
        // Deleting one deletes its picture.
        assert!(searches.delete(&items[0].id).unwrap());
        assert!(!searches.image(&items[0].id).exists());
        assert!(!searches.delete("../history").unwrap());
        // Off: nothing is kept, and the picture is deleted.
        let off = Options {
            enabled: false,
            ..Options::default()
        };
        let third = picture(temporary.path(), "visual-search-c.png");
        assert!(!searches.record(&off, "yandex", "", &third).unwrap());
        assert!(!third.exists());
        assert_eq!(searches.list("", 10).unwrap().1, 1);
        // Not a PNG: refused, and the file is gone as well.
        let fake = temporary.path().join("visual-search-d.png");
        std::fs::write(&fake, b"<html>").unwrap();
        assert!(searches.record(&options, "bing", "", &fake).is_err());
        assert!(!fake.exists());
        // Clearing deletes the list and every picture.
        searches.clear().unwrap();
        assert_eq!(searches.list("", 10).unwrap().1, 0);
        assert!(!data.path().join("ranslator/searches").exists());
        assert!(!data.path().join("ranslator/searches.jsonl").exists());
    }

    #[test]
    fn searches_keep_their_search_area_session() {
        let data = tempfile::tempdir().unwrap();
        let searches = Searches::beside(&data.path().join("history.jsonl"));
        let options = Options::default();
        let session = "6f1c2a9e-3b4d-4e5f-8a7b-9c0d1e2f3a4b";
        for (index, id) in [session, session, "../not an id"].iter().enumerate() {
            let path = picture(data.path(), &format!("visual-search-s{index}.png"));
            assert!(searches.record_in(&options, "bing", "", id, &path).unwrap());
        }
        let path = picture(data.path(), "visual-search-none.png");
        assert!(searches.record(&options, "yandex", "", &path).unwrap());
        let (items, _) = searches.list("", 10).unwrap();
        let sessions: Vec<&str> = items.iter().map(|item| item.session.as_str()).collect();
        assert_eq!(sessions, ["", "", session, session]);
        // Searches without a session are written as before, without the field.
        let saved = std::fs::read_to_string(data.path().join("searches.jsonl")).unwrap();
        assert_eq!(saved.matches("\"session\"").count(), 2);
    }

    #[test]
    fn searches_drop_the_oldest_with_their_pictures() {
        let data = tempfile::tempdir().unwrap();
        let searches = Searches::beside(&data.path().join("history.jsonl"));
        let options = Options::default();
        for index in 0..MAX_SEARCHES + 3 {
            let path = picture(data.path(), &format!("visual-search-{index}.png"));
            assert!(searches.record(&options, "yandex", "", &path).unwrap());
        }
        let (items, total) = searches.list("", 1000).unwrap();
        assert_eq!(total, MAX_SEARCHES);
        let pictures = std::fs::read_dir(data.path().join("searches"))
            .unwrap()
            .count();
        assert_eq!(pictures, MAX_SEARCHES);
        assert!(items.iter().all(|item| searches.image(&item.id).exists()));
    }

    #[test]
    fn only_the_native_sides_search_pictures_are_taken() {
        assert!(search_picture("/tmp/ranslator/visual-search-1.png").is_some());
        for path in [
            "relative/visual-search-1.png",
            "/home/a/Pictures/holiday.png",
            "/tmp/visual-search-1.jpg",
            "",
        ] {
            assert!(search_picture(path).is_none(), "{path}");
        }
        assert!(valid_id("s18c-1f") && !valid_id("../x") && !valid_id(""));
    }
}
