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
//!
//! Limits ([`Options`]): an age (`keep_days`), a count (`max_entries`) and the disk space of
//! both lists and the pictures together (`max_megabytes`). [`enforce`] applies them at startup,
//! after the settings change and after each new entry; starred translations are never deleted
//! by a limit. `history_usage` answers `history_usage {entries, starred, searches, bytes,
//! starred_bytes, max_bytes, directory}` for Settings.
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

/// What history keeps and for how long (`history` in the settings). Every field has a default,
/// so settings written before a field existed keep working.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    pub enabled: bool,
    /// Translations kept (10–5000), and image searches up to [`MAX_SEARCHES`]. Starred entries
    /// are kept beyond this limit.
    pub max_entries: usize,
    /// Unstarred translations and searches older than this many days are deleted. 0 keeps them
    /// until another limit removes them.
    pub keep_days: u32,
    /// Most disk space history uses, in megabytes (10–1024): both lists and the search pictures
    /// together. Starred translations count toward it but are never deleted for it.
    pub max_megabytes: u64,
    /// Keep translations (their text).
    pub save_translations: bool,
    /// Keep Search area image searches: a picture of the area and, where possible, the results
    /// link.
    pub save_searches: bool,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            max_entries: 500,
            keep_days: 0,
            max_megabytes: 100,
            save_translations: true,
            save_searches: true,
        }
    }
}
impl Options {
    fn cap(&self) -> usize {
        self.max_entries.clamp(10, 5000)
    }
    fn search_cap(&self) -> usize {
        self.cap().min(MAX_SEARCHES)
    }
    /// The disk space limit in bytes (megabytes of 1,000,000 bytes, as Settings shows them).
    pub fn max_bytes(&self) -> u64 {
        self.max_megabytes.clamp(10, 1024) * 1_000_000
    }
    /// Unstarred entries older than this time (Unix milliseconds) have expired.
    fn cutoff(&self, now: u64) -> Option<u64> {
        (self.keep_days > 0)
            .then(|| now.saturating_sub(u64::from(self.keep_days.min(36_500)) * 86_400_000))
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

/// Exclusive use of one history file, by one thread of one process. Released when dropped.
struct Guard<'a> {
    _thread: std::sync::MutexGuard<'a, ()>,
    _process: Option<fs::File>,
}

/// Locks `file` for this thread (`lock`) and, on Unix, for this process: another Ranslator of
/// the same user, such as one started for a second desktop session or the `ranslator
/// --snapshot` command that applies the limits at startup before it hands its request to the
/// running one, would otherwise read the file, let this process append a translation and then
/// replace the file with its own copy, losing that translation. The lock is an advisory
/// `flock` on `<file>.lock` beside it, which is never deleted (deleting a lock file others may
/// hold would let two processes lock different files). Without the directory, which only
/// writing creates, where locking fails, or when another process holds the lock for longer
/// than [`PROCESS_LOCK_WAIT`] (a stopped process must not hold up translations, which are
/// recorded before they are shown), the thread lock still applies.
fn guard<'a>(lock: &'a Mutex<()>, file: &Path) -> Guard<'a> {
    let thread = lock.lock().unwrap_or_else(|e| e.into_inner());
    Guard {
        _thread: thread,
        _process: lock_file(file),
    }
}
const PROCESS_LOCK_WAIT: std::time::Duration = std::time::Duration::from_secs(2);
#[cfg(unix)]
fn lock_file(file: &Path) -> Option<fs::File> {
    use std::os::unix::{fs::OpenOptionsExt, io::AsRawFd};
    let mut name = file.file_name()?.to_os_string();
    name.push(".lock");
    let lock = fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .mode(0o600)
        .open(file.with_file_name(name))
        .ok()?;
    let started = std::time::Instant::now();
    loop {
        // SAFETY: the descriptor belongs to `lock`, which outlives the call.
        if unsafe { libc::flock(lock.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } == 0 {
            return Some(lock);
        }
        let error = std::io::Error::last_os_error();
        let busy = matches!(
            error.kind(),
            std::io::ErrorKind::WouldBlock | std::io::ErrorKind::Interrupted
        );
        if !busy || started.elapsed() >= PROCESS_LOCK_WAIT {
            return None;
        }
        std::thread::sleep(std::time::Duration::from_millis(2));
    }
}
#[cfg(not(unix))]
fn lock_file(_file: &Path) -> Option<fs::File> {
    None
}

/// One history file. Every operation holds the store's lock, so appends, rewrites and reads
/// from different threads and processes never interleave (see [`guard`]).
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
    fn guard(&self) -> Guard<'_> {
        guard(&self.lock, &self.path)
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
        if !options.enabled
            || !options.save_translations
            || entry.source_text.trim().is_empty()
            || entry.text.trim().is_empty()
        {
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
        let cutoff = options.cutoff(now());
        let expired = |e: &Entry| !e.pinned && cutoff.is_some_and(|cutoff| e.time < cutoff);
        if rewrite
            || entries.len() > options.cap()
            || bytes > MAX_FILE_BYTES
            || entries.iter().any(expired)
        {
            compact(&mut entries, options.cap(), cutoff);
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

/// Drops unstarred entries older than `cutoff`, then the oldest unstarred entries until both
/// limits hold. A full file shrinks to 7/8 of its limit, so the following translations append
/// instead of rewriting it each time. The newest entry is always kept.
fn compact(entries: &mut Vec<Entry>, cap: usize, cutoff: Option<u64>) {
    if let Some(cutoff) = cutoff {
        let newest = entries.len().saturating_sub(1);
        let mut index = 0;
        entries.retain(|entry| {
            index += 1;
            entry.pinned || entry.time >= cutoff || index - 1 == newest
        });
    }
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
    fn guard(&self) -> Guard<'_> {
        guard(&self.lock, &self.path)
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
        if !options.enabled || !options.save_searches {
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
        let cutoff = options.cutoff(time);
        let mut dropped: Vec<Search> = Vec::new();
        let newest = searches.len() - 1;
        let mut index = 0;
        searches.retain(|search| {
            index += 1;
            let keep = cutoff.is_none_or(|cutoff| search.time >= cutoff) || index - 1 == newest;
            if !keep {
                dropped.push(search.clone());
            }
            keep
        });
        let extra = searches.len().saturating_sub(options.search_cap());
        dropped.extend(searches.drain(..extra));
        for old in dropped {
            let _ = fs::remove_file(self.image(&old.id));
        }
        self.write_all(&searches)?;
        Ok(true)
    }
    fn picture_bytes(&self, search: &Search) -> u64 {
        fs::metadata(self.image(&search.id)).map_or(0, |m| m.len())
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

fn search_line_size(search: &Search) -> u64 {
    serde_json::to_vec(search).map_or(0, |line| line.len() as u64 + 1)
}

/// Applies every limit to both lists: age, count, and the disk space of the translations, the
/// searches and their pictures together. Over the space limit, the oldest unstarred translation
/// or search goes first; starred translations and the newest entry of each list are kept.
/// Returns whether anything was deleted.
pub fn enforce(options: &Options, store: &Store, searches: &Searches) -> Result<bool> {
    // The translations' lock first: nothing else holds both.
    let _store = store.guard();
    let _searches = searches.guard();
    let mut entries = store.read()?;
    let mut list = searches.read()?;
    let (entries_before, list_before) = (entries.len(), list.len());
    let cutoff = options.cutoff(now());
    compact(&mut entries, options.cap(), cutoff);
    let mut dropped: Vec<Search> = Vec::new();
    let newest = list.len().saturating_sub(1);
    let mut index = 0;
    list.retain(|search| {
        index += 1;
        let keep = cutoff.is_none_or(|cutoff| search.time >= cutoff) || index - 1 == newest;
        if !keep {
            dropped.push(search.clone());
        }
        keep
    });
    let extra = list.len().saturating_sub(options.search_cap());
    dropped.extend(list.drain(..extra));
    let mut pictures: Vec<u64> = list
        .iter()
        .map(|search| searches.picture_bytes(search))
        .collect();
    let mut total = entries.iter().map(line_size).sum::<usize>() as u64
        + list.iter().map(search_line_size).sum::<u64>()
        + pictures.iter().sum::<u64>();
    while total > options.max_bytes() {
        // The oldest unstarred translation and the oldest search, never the newest of either.
        let entry = entries
            .iter()
            .enumerate()
            .take(entries.len().saturating_sub(1))
            .find(|(_, entry)| !entry.pinned)
            .map(|(index, entry)| (index, entry.time));
        let search = (list.len() > 1).then(|| list[0].time);
        match (entry, search) {
            (Some((index, time)), search) if search.is_none_or(|search| time <= search) => {
                total = total.saturating_sub(line_size(&entries[index]) as u64);
                entries.remove(index);
            }
            (_, Some(_)) => {
                total = total.saturating_sub(search_line_size(&list[0]) + pictures[0]);
                pictures.remove(0);
                dropped.push(list.remove(0));
            }
            _ => break,
        }
    }
    let changed = (entries.len() != entries_before, list.len() != list_before);
    if changed.0 {
        store.write_all(&entries)?;
    }
    if changed.1 {
        searches.write_all(&list)?;
        for search in &dropped {
            let _ = fs::remove_file(searches.image(&search.id));
        }
    }
    Ok(changed.0 || changed.1)
}

/// What history holds on disk, for Settings.
#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct Usage {
    pub entries: usize,
    pub starred: usize,
    pub searches: usize,
    /// Both lists and the search pictures, in bytes.
    pub bytes: u64,
    /// The part of `bytes` that starred translations use.
    pub starred_bytes: u64,
}
pub fn usage(store: &Store, searches: &Searches) -> Result<Usage> {
    let _store = store.guard();
    let _searches = searches.guard();
    let entries = store.read()?;
    let list = searches.read()?;
    let file = |path: &Path| fs::metadata(path).map_or(0, |m| m.len());
    let starred: Vec<&Entry> = entries.iter().filter(|entry| entry.pinned).collect();
    Ok(Usage {
        entries: entries.len(),
        starred: starred.len(),
        searches: list.len(),
        bytes: file(&store.path)
            + file(&searches.path)
            + list
                .iter()
                .map(|search| searches.picture_bytes(search))
                .sum::<u64>(),
        starred_bytes: starred.iter().map(|entry| line_size(entry) as u64).sum(),
    })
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

/// Applies the history limits on a worker thread: at startup and after the settings change.
/// Sends `history_changed` when something was deleted.
pub fn enforce_limits(config: &Config) {
    let Some(active) = ACTIVE.get() else {
        return;
    };
    let options = config.history.clone();
    std::thread::spawn(
        move || match enforce(&options, &active.store, &active.searches) {
            Ok(true) => (active.notify)(json!({"type":"history_changed"})),
            Ok(false) => (),
            Err(e) => eprintln!("Ranslator: could not apply the history limits: {e:#}"),
        },
    );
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
    if !config.history.enabled || !config.history.save_translations {
        return;
    }
    match active
        .store
        .record(
            &config.history,
            Entry::new(origin, source_text, requested, translation),
        )
        .and_then(|recorded| {
            // The space limit covers the searches' pictures too.
            enforce(&config.history, &active.store, &active.searches)?;
            Ok(recorded)
        }) {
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
                        match searches
                            .record_in(&options, engine, url, session, &picture)
                            .and_then(|recorded| {
                                enforce(&options, store, searches)?;
                                Ok(recorded)
                            }) {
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
            "history_usage" => usage(store, searches).map(|usage| {
                let mut reply = json!(usage);
                reply["type"] = json!("history_usage");
                reply["directory"] = json!(store.path().parent());
                reply["max_bytes"] = json!(options.max_bytes());
                reply
            }),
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

    const DAY: u64 = 86_400_000;

    /// Writes translations and searches as earlier versions did, `days` old each.
    fn seed(directory: &Path, entries: &[(u64, bool)], searches: &[(u64, usize)]) {
        let now = now();
        let mut lines = String::new();
        for (index, (days, pinned)) in entries.iter().enumerate() {
            let mut entry = entry("selection", &format!("Text {index}"), "Текст");
            entry.id = format!("e{index}");
            entry.time = now - days * DAY - index as u64;
            entry.pinned = *pinned;
            lines += &(serde_json::to_string(&entry).unwrap() + "\n");
        }
        std::fs::write(directory.join("history.jsonl"), lines).unwrap();
        let mut lines = String::new();
        std::fs::create_dir_all(directory.join("searches")).unwrap();
        for (index, (days, bytes)) in searches.iter().enumerate() {
            let search = Search {
                id: format!("s{index}"),
                time: now - days * DAY - index as u64,
                engine: "yandex".into(),
                url: String::new(),
                session: String::new(),
            };
            let mut picture = PNG.to_vec();
            picture.resize(*bytes, 0);
            std::fs::write(directory.join(format!("searches/s{index}.png")), picture).unwrap();
            lines += &(serde_json::to_string(&search).unwrap() + "\n");
        }
        std::fs::write(directory.join("searches.jsonl"), lines).unwrap();
    }
    fn ids(store: &Store) -> Vec<String> {
        let (items, _) = store.list("", false, 1000).unwrap();
        items.into_iter().map(|entry| entry.id).collect()
    }
    fn search_ids(searches: &Searches) -> Vec<String> {
        let (items, _) = searches.list("", 1000).unwrap();
        items.into_iter().map(|search| search.id).collect()
    }

    #[test]
    fn settings_without_the_new_history_keys_keep_working() {
        let options: Options =
            serde_json::from_str(r#"{"enabled":false,"max_entries":42}"#).unwrap();
        assert!(!options.enabled);
        assert_eq!(options.max_entries, 42);
        assert_eq!(options.keep_days, 0);
        assert_eq!(options.max_megabytes, 100);
        assert!(options.save_translations && options.save_searches);
        // Out-of-range values are clamped rather than refused.
        let odd = Options {
            max_megabytes: 1,
            max_entries: 1,
            ..Options::default()
        };
        assert_eq!(odd.max_bytes(), 10_000_000);
        assert_eq!(odd.cap(), 10);
        assert_eq!(Options::default().search_cap(), MAX_SEARCHES);
    }

    #[test]
    fn age_limit_drops_old_unstarred_entries_and_searches_with_their_pictures() {
        let data = tempfile::tempdir().unwrap();
        let path = data.path().join("history.jsonl");
        // Oldest first: 40 days (starred), 10 days, 3 days, today.
        seed(
            data.path(),
            &[(40, true), (10, false), (3, false), (0, false)],
            &[(30, 100), (2, 100)],
        );
        let (store, searches) = (Store::new(&path), Searches::beside(&path));
        // Forever: nothing expires.
        assert!(!enforce(&Options::default(), &store, &searches).unwrap());
        let week = Options {
            keep_days: 7,
            ..Options::default()
        };
        assert!(enforce(&week, &store, &searches).unwrap());
        assert_eq!(ids(&store), ["e3", "e2", "e0"]);
        assert_eq!(search_ids(&searches), ["s1"]);
        assert!(!searches.image("s0").exists());
        assert!(searches.image("s1").exists());
        // Applying the same limits again changes nothing.
        assert!(!enforce(&week, &store, &searches).unwrap());
        let day = Options {
            keep_days: 1,
            ..Options::default()
        };
        assert!(enforce(&day, &store, &searches).unwrap());
        // The newest search stays even when it is older than the limit.
        assert_eq!(ids(&store), ["e3", "e0"]);
        assert_eq!(search_ids(&searches), ["s1"]);
        // A new translation drops expired ones while it is recorded.
        seed(data.path(), &[(40, false), (0, false)], &[]);
        assert!(
            store
                .record(&week, entry("window", "Fresh", "Свежий"))
                .unwrap()
        );
        assert_eq!(store.list("", false, 10).unwrap().1, 2);
    }

    #[test]
    fn space_limit_covers_both_lists_and_pictures_and_keeps_starred_entries() {
        let data = tempfile::tempdir().unwrap();
        let path = data.path().join("history.jsonl");
        let mb: usize = 1_000_000;
        // Pictures of 3 MB, 4 MB and 2 MB from 5, 3 and 1 days ago; translations between them.
        seed(
            data.path(),
            &[(6, true), (4, false), (2, false), (0, false)],
            &[(5, 3 * mb), (3, 4 * mb), (1, 2 * mb)],
        );
        let (store, searches) = (Store::new(&path), Searches::beside(&path));
        let before = usage(&store, &searches).unwrap();
        assert_eq!((before.entries, before.starred, before.searches), (4, 1, 3));
        assert!(before.bytes > 9 * mb as u64 && before.starred_bytes > 0);
        let small = Options {
            max_megabytes: 10,
            ..Options::default()
        };
        assert!(!enforce(&small, &store, &searches).unwrap());
        // Add 3 MB: over 10 MB, so the oldest search goes, not the starred translation.
        std::fs::write(searches.image("s2"), vec![0; 5 * mb]).unwrap();
        assert!(enforce(&small, &store, &searches).unwrap());
        assert_eq!(search_ids(&searches), ["s2", "s1"]);
        assert!(!searches.image("s0").exists());
        assert_eq!(ids(&store), ["e3", "e2", "e1", "e0"]);
        let after = usage(&store, &searches).unwrap();
        assert!(after.bytes <= 10 * mb as u64, "{after:?}");
        // Over again: the 4-day-old translation goes first, then the 3-day-old search.
        std::fs::write(searches.image("s2"), vec![0; 6 * mb + 500]).unwrap();
        assert!(enforce(&small, &store, &searches).unwrap());
        assert_eq!(ids(&store), ["e3", "e2", "e0"]);
        assert_eq!(search_ids(&searches), ["s2"]);
        assert!(usage(&store, &searches).unwrap().bytes <= 10 * mb as u64);
    }

    #[test]
    fn count_limit_applies_to_searches_and_translations() {
        let data = tempfile::tempdir().unwrap();
        let path = data.path().join("history.jsonl");
        let entries: Vec<(u64, bool)> = (0..30).map(|i| (30 - i, i == 0)).collect();
        let list: Vec<(u64, usize)> = (0..15).map(|i| (15 - i, 64)).collect();
        seed(data.path(), &entries, &list);
        let (store, searches) = (Store::new(&path), Searches::beside(&path));
        let ten = Options {
            max_entries: 10,
            ..Options::default()
        };
        assert!(enforce(&ten, &store, &searches).unwrap());
        let kept = ids(&store);
        // Ten entries plus nothing more: the starred one counts toward the ten here.
        assert_eq!(kept.len(), 10);
        assert!(kept.contains(&"e0".to_string()));
        assert_eq!(kept[0], "e29");
        assert_eq!(search_ids(&searches).len(), 10);
        assert_eq!(
            std::fs::read_dir(data.path().join("searches"))
                .unwrap()
                .count(),
            10
        );
    }

    #[test]
    fn turning_off_one_kind_keeps_the_other() {
        let data = tempfile::tempdir().unwrap();
        let path = data.path().join("history.jsonl");
        let (store, searches) = (Store::new(&path), Searches::beside(&path));
        let text_only = Options {
            save_searches: false,
            ..Options::default()
        };
        let picture = picture(data.path(), "visual-search-x.png");
        assert!(!searches.record(&text_only, "bing", "", &picture).unwrap());
        assert!(!picture.exists());
        assert!(
            store
                .record(&text_only, entry("window", "Hello", "Привет"))
                .unwrap()
        );
        let searches_only = Options {
            save_translations: false,
            ..Options::default()
        };
        assert!(
            !store
                .record(&searches_only, entry("window", "Bye", "Пока"))
                .unwrap()
        );
        assert_eq!(store.list("", false, 10).unwrap().1, 1);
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

    /// Two stores on one file stand for two Ranslator processes: each opens the lock file
    /// itself, so their `flock`s exclude each other just as separate processes' do. The other
    /// process stars and unstars an entry over and over, with a short pause between rewrites as
    /// any process doing work has: one that takes the lock back the moment it lets it go holds
    /// it all the time, and a writer that waited [`PROCESS_LOCK_WAIT`] for it writes without it
    /// (see the next test).
    #[test]
    fn a_second_process_rewriting_the_history_never_loses_appended_translations() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("history.jsonl");
        let options = Options::default();
        let starred = Store::new(&path);
        assert!(
            starred
                .record(&options, entry("selection", "Keep", "Хранить"))
                .unwrap()
        );
        let id = starred.list("", false, 1).unwrap().0[0].id.clone();
        const APPENDS: usize = 150;
        let done = std::sync::atomic::AtomicBool::new(false);
        std::thread::scope(|scope| {
            scope.spawn(|| {
                let mut pinned = false;
                while !done.load(std::sync::atomic::Ordering::Relaxed) {
                    pinned = !pinned;
                    assert!(starred.pin(&id, pinned).unwrap());
                    std::thread::sleep(std::time::Duration::from_micros(500));
                }
            });
            let recorder = Store::new(&path);
            for n in 0..APPENDS {
                let text = format!("Line {n}");
                assert!(
                    recorder
                        .record(&options, entry("selection", &text, &text))
                        .unwrap()
                );
            }
            done.store(true, std::sync::atomic::Ordering::Relaxed);
        });
        let (items, total) = Store::new(&path).list("", false, 1000).unwrap();
        assert_eq!(total, APPENDS + 1, "translations were lost");
        assert!(items.iter().any(|e| e.id == id));
        assert!(dir.path().join("history.jsonl.lock").exists());
    }

    #[test]
    fn a_process_holding_the_history_lock_too_long_does_not_hold_up_translations() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("history.jsonl");
        let holder = Store::new(&path);
        assert!(
            holder
                .record(&Options::default(), entry("selection", "One", "Один"))
                .unwrap()
        );
        let _held = holder.guard();
        let started = std::time::Instant::now();
        let other = Store::new(&path);
        assert!(
            other
                .record(&Options::default(), entry("selection", "Two", "Два"))
                .unwrap()
        );
        let waited = started.elapsed();
        assert!(waited >= PROCESS_LOCK_WAIT, "{waited:?}");
        assert!(waited < PROCESS_LOCK_WAIT * 3, "{waited:?}");
    }
}
