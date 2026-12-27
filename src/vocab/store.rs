//! The words on this computer and the changes that still have to reach the server, in one SQLite
//! file that only its owner can read.
//!
//! * `words` has every word as its owner sees it, under the names of the contract, so that a person
//!   can read the file with `sqlite3`. `server` is the word as the server knows it, with what only
//!   the server knows (`card`, `times_met`, `more_contexts` and fields that are not known here).
//! * `outbox` has the changes that wait, in the order they were made. What the owner sees is always
//!   the word of the server with these on top, so an answer never takes back a press.
//! * `merged` leads from an id that went into another word to that word: a word that was saved on
//!   two devices, or a second press on Save for a word that was here already. Everything that is
//!   said about the old id reaches the word that stayed, except a removal: that one takes back the
//!   press, and the word stays (section 4 of the contract).
//! * `meta` has the name of this installation, the cursor, and what is known about the key.
//!
//! Every function here is one transaction. Errors never quote what the file holds.
#![cfg_attr(not(ranslator_ultimate), allow(dead_code))]
use super::word::{self, Details, Fields, SOURCE_APP, UNKNOWN, Word, iso};
use crate::keyfile::create_private_directory;
use anyhow::{Context, Result, anyhow, bail};
use rusqlite::{
    Connection, ErrorCode, OpenFlags, OptionalExtension, Transaction, TransactionBehavior, params,
    types::ToSql,
};
use serde_json::{Value, json};
use std::{
    collections::{HashSet, VecDeque},
    path::{Path, PathBuf},
    time::Duration,
};

/// `user_version` of the file. A file with a higher one is left alone.
const VERSION: i64 = 1;
const SCHEMA: &str = "
CREATE TABLE words (
    id TEXT PRIMARY KEY NOT NULL,
    term TEXT NOT NULL,
    translation TEXT,
    source_lang TEXT NOT NULL,
    target_lang TEXT,
    ipa TEXT,
    ipa_made INTEGER NOT NULL DEFAULT 0,
    part_of_speech TEXT,
    definition TEXT,
    context_sentence TEXT,
    source_app TEXT NOT NULL,
    source_title TEXT,
    source_url TEXT,
    known INTEGER NOT NULL DEFAULT 0,
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    deleted_at TEXT,
    server TEXT,
    term_key TEXT NOT NULL,
    seen INTEGER NOT NULL DEFAULT 0,
    stale INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX words_by_key ON words (term_key);
CREATE TABLE outbox (
    seq INTEGER PRIMARY KEY AUTOINCREMENT,
    word_id TEXT NOT NULL,
    item_id TEXT NOT NULL,
    kind TEXT NOT NULL,
    changes TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    fill INTEGER NOT NULL DEFAULT 0,
    sent INTEGER NOT NULL DEFAULT 0,
    refused TEXT
);
CREATE INDEX outbox_by_word ON outbox (word_id);
CREATE TABLE merged (old_id TEXT PRIMARY KEY NOT NULL, new_id TEXT NOT NULL);
CREATE TABLE meta (name TEXT PRIMARY KEY NOT NULL, value);
";
const COLUMNS: &str = "id, term, translation, source_lang, target_lang, ipa, ipa_made, \
    part_of_speech, definition, context_sentence, source_app, source_title, source_url, known, \
    created_at, updated_at, deleted_at";
const CHANGE_COLUMNS: &str =
    "seq, word_id, item_id, kind, changes, updated_at, fill, sent, refused";

/// Saving the same word again within this time is one press that was made twice.
const SAME_PRESS_MS: i64 = 60_000;
/// Removed words are forgotten here after this time. The server keeps their history.
const KEEP_REMOVED_MS: i64 = 60 * 86_400_000;
/// Presses that can still be taken back.
const REMEMBERED: usize = 32;
/// How long to wait for another program that uses the file.
const BUSY: Duration = Duration::from_secs(5);

#[derive(Clone, Copy, PartialEq, Eq)]
#[cfg_attr(test, derive(Debug))]
pub enum Kind {
    /// A word that was saved here, whole.
    New,
    /// Changed fields.
    Edit,
    /// A word that was met once more: whole, with an id of its own that the server merges.
    Again,
    /// The whole word, because the server does not have it.
    Whole,
    /// Takes back a press whose word went into another one, which stays.
    Undo,
}
impl Kind {
    fn name(self) -> &'static str {
        match self {
            Self::New => "new",
            Self::Edit => "edit",
            Self::Again => "again",
            Self::Whole => "whole",
            Self::Undo => "undo",
        }
    }
    fn from_name(name: &str) -> Self {
        match name {
            "new" => Self::New,
            "again" => Self::Again,
            "whole" => Self::Whole,
            "undo" => Self::Undo,
            _ => Self::Edit,
        }
    }
    /// The row carries the whole word it belongs to.
    fn is_whole(self) -> bool {
        matches!(self, Self::New | Self::Whole)
    }
}

/// One row of the outbox.
#[derive(Clone)]
struct Change {
    seq: i64,
    /// The word here.
    word_id: String,
    /// The id it is sent with: for a press that went into another word, its own.
    item_id: String,
    kind: Kind,
    fields: Fields,
    updated_at: i64,
    /// Only adds what is missing: it never replaces what the server has by now.
    fill: bool,
    /// It was part of a request, so the server may know it.
    sent: bool,
    /// Why the server did not take it. It is never sent again.
    refused: Option<String>,
}
impl Change {
    fn new(word_id: &str, kind: Kind, fields: Fields, updated_at: i64) -> Self {
        Self {
            seq: 0,
            word_id: word_id.to_owned(),
            item_id: word_id.to_owned(),
            kind,
            fields,
            updated_at,
            fill: false,
            sent: false,
            refused: None,
        }
    }
    /// The fields that must not be set twice in one request: when the clock of this computer is far
    /// ahead, the server gives both the same time, and which one wins is open.
    fn touches(&self) -> Vec<&str> {
        match self.kind {
            Kind::Again => vec!["known"],
            Kind::Undo => vec!["deleted_at", "known"],
            _ => self.fields.keys().map(String::as_str).collect(),
        }
    }
    fn removes(&self) -> bool {
        self.fields
            .get("deleted_at")
            .is_some_and(|at| !at.is_null())
    }
    fn body(&self) -> Value {
        let mut body = self.fields.clone();
        body.insert("id".into(), self.item_id.as_str().into());
        body.insert("updated_at".into(), iso(self.updated_at).into());
        Value::Object(body)
    }
}

/// A row of `words`.
#[derive(Clone)]
struct Kept {
    word: Word,
    /// The word as the server knows it, as far as it is known here.
    server: Option<Fields>,
    /// It was part of the current full exchange with the server.
    seen: bool,
    /// The server has something newer that may still arrive.
    stale: bool,
}

impl Kept {
    /// A word no server has said anything about.
    fn own(word: Word) -> Self {
        Self {
            word,
            server: None,
            seen: false,
            stale: false,
        }
    }
}

/// A change that goes into a request.
pub struct Item {
    seq: i64,
    pub body: Value,
    /// No request had it before.
    first: bool,
}

/// What the server says about one item of a request.
#[derive(Clone, Default)]
pub struct Verdict {
    pub status: String,
    pub word_id: Option<String>,
    pub issues: Vec<String>,
}

/// The answer to a request, as far as it concerns the words here.
#[derive(Default)]
pub struct Answer {
    /// One for each item, in the same order.
    pub verdicts: Vec<Verdict>,
    pub words: Vec<Fields>,
    /// A whole number of 64 bits whose meaning is the server's business.
    pub cursor: Option<i64>,
    pub more: bool,
    /// The server was restored from a backup and does not know the cursor: what was stored there
    /// since is only on the devices now.
    pub send_all: bool,
    /// `None` when the answer does not mention it.
    pub key_expires_at: Option<Option<String>>,
}

/// What an answer changed here.
#[derive(Default)]
pub struct Received {
    /// Words look different than before.
    pub changed: bool,
    /// Ids that went into other words, old and new.
    pub moved: Vec<(String, String)>,
    /// Something moved on, so another request leads further.
    pub progress: bool,
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
#[cfg_attr(test, derive(Debug))]
pub struct Counts {
    pub words: i64,
    /// Changes that were not sent yet.
    pub waiting: i64,
    /// Words with a change the server did not take.
    pub refused: i64,
}

/// What a press on Save, or on "Review again soon", led to.
#[cfg_attr(test, derive(Debug))]
pub struct Pressed {
    pub word: Word,
    /// The id of this press. Removing this id takes back the press and nothing else.
    pub press: String,
}

struct Press {
    id: String,
    at: i64,
}

pub struct Store {
    db: Connection,
    /// The latest presses on Save, to tell a double press from meeting the word again.
    presses: VecDeque<Press>,
    /// Words that were taken back before the server knew them, for bringing them back.
    undone: VecDeque<(Kept, Vec<Change>)>,
}

/// What opening found.
pub struct Opened {
    pub store: Store,
    /// Where a damaged file was put, and how many words could be read from it.
    pub set_aside: Option<(PathBuf, usize)>,
}

impl Store {
    /// Opens the file, creating it when it is missing. A damaged one is put aside under another
    /// name, and what can still be read from it is taken over.
    pub fn open(path: &Path, now: i64) -> Result<Opened> {
        let parent = path.parent().context("The words have no folder")?;
        create_private_directory(parent)
            .with_context(|| format!("Could not create {}", parent.display()))?;
        match Self::connect(path, now) {
            Err(error) if is_damaged(&error) => {
                let aside = set_aside(path, now)?;
                let mut store = Self::connect(path, now)?;
                let words = store.salvage(&aside).unwrap_or(0);
                Ok(Opened {
                    store,
                    set_aside: Some((aside, words)),
                })
            }
            result => Ok(Opened {
                store: result?,
                set_aside: None,
            }),
        }
    }

    fn connect(path: &Path, now: i64) -> Result<Self> {
        prepare_file(path).with_context(|| format!("Could not write to {}", path.display()))?;
        let db = Connection::open_with_flags(
            path,
            OpenFlags::SQLITE_OPEN_READ_WRITE | OpenFlags::SQLITE_OPEN_NO_MUTEX,
        )?;
        db.busy_timeout(BUSY)?;
        db.set_prepared_statement_cache_capacity(64);
        let version: i64 = db.query_row("PRAGMA user_version", [], |row| row.get(0))?;
        if version > VERSION {
            bail!(
                "The saved words were written by a newer version of Ranslator. Update Ranslator to use them here."
            );
        }
        // A file system that cannot do this answers with another mode, which works too.
        let _: String = db.query_row("PRAGMA journal_mode = WAL", [], |row| row.get(0))?;
        db.pragma_update(None, "synchronous", "FULL")?;
        let state: String = db.query_row("PRAGMA quick_check(1)", [], |row| row.get(0))?;
        if state != "ok" {
            return Err(Damaged.into());
        }
        let mut store = Self {
            db,
            presses: VecDeque::new(),
            undone: VecDeque::new(),
        };
        let tx = store.begin()?;
        let version: i64 = tx.query_row("PRAGMA user_version", [], |row| row.get(0))?;
        if version < 1 {
            tx.execute_batch(SCHEMA)?;
            tx.pragma_update(None, "user_version", VERSION)?;
        }
        if meta::<String>(&tx, "client_id")?.is_none() {
            set_meta(&tx, "client_id", &word::new_client()?)?;
        }
        tx.execute(
            "DELETE FROM words WHERE deleted_at < ?1 AND id NOT IN (SELECT word_id FROM outbox)",
            [iso(now.saturating_sub(KEEP_REMOVED_MS))],
        )?;
        tx.commit()?;
        Ok(store)
    }

    /// A transaction that may write from its first moment on, so that it cannot fail half-way
    /// because another program wrote in between.
    fn begin(&mut self) -> Result<Transaction<'_>> {
        Ok(self
            .db
            .transaction_with_behavior(TransactionBehavior::Immediate)?)
    }

    // ---- what the owner does -------------------------------------------------------------------

    /// Keeps a word. One that is here already, by the rule of the contract, is met once more: the
    /// server learns about it under a new id, and what the word did not have is added to it.
    pub fn save(&mut self, term: &str, details: &Details, now: i64) -> Result<Pressed> {
        let presses: Vec<String> = self.recent_presses(now);
        let tx = self.begin()?;
        let source = details.source_lang.as_deref().unwrap_or(UNKNOWN);
        let target = details.target_lang.as_deref();
        let mut fields = details.fields();
        let pressed = if let Some(kept) = same(&tx, term, Some(source), target)? {
            let mut again = None;
            for press in &presses {
                if resolve(&tx, press)? == kept.word.id {
                    again = Some(press.clone());
                    break;
                }
            }
            if let Some(press) = again {
                Pressed {
                    word: change(&tx, &kept, fields, true, now)?,
                    press,
                }
            } else {
                fields.insert("term".into(), term.into());
                meet(&tx, &kept, fields, now)?
            }
        } else {
            let id = word::new_id()?;
            fields.insert("id".into(), id.as_str().into());
            fields.insert("term".into(), term.into());
            fields.insert("source_app".into(), SOURCE_APP.into());
            fields.insert("created_at".into(), iso(now).into());
            fields.insert("updated_at".into(), iso(now).into());
            let word = Word::from_server(&fields).context("There is no word to save here.")?;
            add(&tx, &Change::new(&id, Kind::New, word.whole(), now))?;
            put(&tx, &Kept::own(word.clone()))?;
            Pressed { word, press: id }
        };
        tx.commit()?;
        self.remember(&pressed.press, now);
        Ok(pressed)
    }

    /// Changes fields, and adds others only where the word has nothing yet. `None` for a word that
    /// is not here.
    pub fn edit(
        &mut self,
        id: &str,
        fields: Fields,
        missing: Fields,
        now: i64,
    ) -> Result<Option<Word>> {
        let tx = self.begin()?;
        let id = resolve(&tx, id)?;
        let Some(mut kept) = kept(&tx, &id)? else {
            return Ok(None);
        };
        kept.word = change(&tx, &kept, fields, false, now)?;
        // Something that is found out about a word later does not bring a removed one back to life.
        if !kept.word.removed() {
            kept.word = change(&tx, &kept, missing, true, now)?;
        }
        tx.commit()?;
        Ok(Some(kept.word))
    }

    /// The word was met once more and not remembered: it comes back into the reviews, at the server
    /// through a second press on Save.
    pub fn again(&mut self, id: &str, context: &Details, now: i64) -> Result<Option<Pressed>> {
        let recent = self.recent_presses(now);
        let tx = self.begin()?;
        let id = resolve(&tx, id)?;
        let Some(kept) = kept(&tx, &id)?.filter(|kept| !kept.word.removed()) else {
            return Ok(None);
        };
        let mut fields = kept.word.whole();
        for name in ["context_sentence", "source_title", "source_url", "known"] {
            fields.remove(name);
        }
        for name in ["context_sentence", "source_title"] {
            if let Some(value) = context.fields().remove(name) {
                fields.insert(name.into(), value);
            }
        }
        // The same button pressed twice is one time.
        let waiting = changes(&tx, &id)?;
        let pressed = match waiting.iter().rev().find(|change| {
            change.kind == Kind::Again
                && recent.contains(&change.item_id)
                && change.fields.get("context_sentence") == fields.get("context_sentence")
        }) {
            Some(change) => Pressed {
                press: change.item_id.clone(),
                word: kept.word,
            },
            None => meet(&tx, &kept, fields, now)?,
        };
        tx.commit()?;
        self.remember(&pressed.press, now);
        Ok(Some(pressed))
    }

    /// Removes a word by its own id. The id of a press that went into another word takes back that
    /// press only. Returns the word that is left, if there is one.
    pub fn remove(&mut self, id: &str, now: i64) -> Result<Option<Word>> {
        self.presses.retain(|press| press.id != id);
        let tx = self.begin()?;
        if let Some(holder) = merged_into(&tx, id)? {
            let press = changes(&tx, &holder)?
                .into_iter()
                .rfind(|change| change.item_id == id);
            match press {
                Some(press)
                    if press.kind == Kind::Again && (!press.sent || press.refused.is_some()) =>
                {
                    // Nobody has heard of it.
                    drop_change(&tx, press.seq)?;
                    tx.execute("DELETE FROM merged WHERE old_id = ?1", [id])?;
                }
                Some(press) if press.kind == Kind::Undo => (),
                _ => {
                    let at = kept(&tx, &holder)?.map_or(now, |kept| later(&kept.word, now));
                    take_back(&tx, &holder, id, at)?;
                }
            }
            let word = refresh(&tx, &holder, false)?;
            tx.commit()?;
            return Ok(word);
        }
        let Some(kept) = kept(&tx, id)? else {
            return Ok(None);
        };
        if kept.word.removed() {
            return Ok(Some(kept.word));
        }
        let waiting = changes(&tx, id)?;
        let unheard = kept.server.is_none()
            && waiting
                .iter()
                .all(|change| !change.sent || change.refused.is_some());
        if unheard {
            forget(&tx, id)?;
            tx.commit()?;
            self.undone.push_front((kept, waiting));
            self.undone.truncate(REMEMBERED);
            return Ok(None);
        }
        // What the server refused is gone with the word.
        for change in waiting {
            if change.refused.is_some() {
                drop_change(&tx, change.seq)?;
            }
        }
        let mut fields = Fields::new();
        fields.insert("deleted_at".into(), iso(later(&kept.word, now)).into());
        let word = change(&tx, &kept, fields, false, now)?;
        tx.commit()?;
        Ok(Some(word))
    }

    /// Brings a removed word back.
    pub fn restore(&mut self, id: &str, now: i64) -> Result<Option<Word>> {
        let back = self.undone.iter().position(|(kept, _)| kept.word.id == id);
        let tx = self
            .db
            .transaction_with_behavior(TransactionBehavior::Immediate)?;
        // The press counts after all, if nobody has heard that it was taken back.
        tx.execute(
            "DELETE FROM outbox WHERE kind = 'undo' AND item_id = ?1 AND sent = 0",
            [id],
        )?;
        let id = resolve(&tx, id)?;
        if let Some(mut word) = kept(&tx, &id)? {
            if word.word.removed() {
                // A removal that nobody has heard of is as good as never made.
                for change in changes(&tx, &id)? {
                    if change.kind == Kind::Edit && !change.sent {
                        without(&tx, change, |name| name == "deleted_at")?;
                    }
                }
                word.word = refresh(&tx, &id, false)?.unwrap_or(word.word);
            }
            if word.word.removed() {
                let mut fields = Fields::new();
                fields.insert("deleted_at".into(), Value::Null);
                word.word = change(&tx, &word, fields, false, now)?;
            }
            tx.commit()?;
            return Ok(Some(word.word));
        }
        let Some((kept, waiting)) = back.map(|at| self.undone[at].clone()) else {
            return Ok(None);
        };
        put(&tx, &kept)?;
        for change in &waiting {
            add(&tx, change)?;
            if change.item_id != change.word_id {
                lead(&tx, &change.item_id, &change.word_id)?;
            }
        }
        tx.commit()?;
        self.undone.retain(|(undone, _)| undone.word.id != id);
        Ok(Some(kept.word))
    }

    /// The word that is the same as this one by the rule of the contract. Without a language, a
    /// word of any language that is written like this. Removed words do not count.
    pub fn find(
        &self,
        term: &str,
        source: Option<&str>,
        target: Option<&str>,
    ) -> Result<Option<Word>> {
        Ok(same(&self.db, term, source, target)?.map(|kept| kept.word))
    }

    /// A word by its id, or by an id that went into it.
    pub fn word(&self, id: &str) -> Result<Option<Word>> {
        let id = resolve(&self.db, id)?;
        Ok(kept(&self.db, &id)?.map(|kept| kept.word))
    }

    fn remember(&mut self, press: &str, now: i64) {
        if !self.presses.iter().any(|known| known.id == press) {
            self.presses.push_front(Press {
                id: press.to_owned(),
                at: now,
            });
            self.presses.truncate(REMEMBERED);
        }
    }
    fn recent_presses(&self, now: i64) -> Vec<String> {
        self.presses
            .iter()
            .filter(|press| (now - press.at).abs() < SAME_PRESS_MS)
            .map(|press| press.id.clone())
            .collect()
    }

    // ---- the exchange with the server ----------------------------------------------------------

    /// Prepares the exchange with the server at `address`. After a new connection (`fresh`), or at
    /// another address, everything is exchanged once from the start: the cursor is 0, and words
    /// that the server turns out not to have are sent whole.
    pub fn meet_server(&mut self, address: &str, fresh: bool) -> Result<()> {
        let known: Option<String> = meta(&self.db, "address")?;
        let other = known.as_deref() != Some(address);
        if !other && !fresh {
            return Ok(());
        }
        let tx = self.begin()?;
        set_meta(&tx, "cursor", &0i64)?;
        set_meta(&tx, "full", &1i64)?;
        tx.execute("UPDATE words SET seen = 0", [])?;
        if other {
            // What one server did not take, another one may.
            tx.execute("UPDATE outbox SET refused = NULL", [])?;
            set_meta(&tx, "address", &address)?;
        }
        tx.commit()?;
        Ok(())
    }

    /// The changes for the next request, in the order they were made: at most `limit` and about
    /// `bytes` of them. They are marked as sent before anything is, because an answer can get lost.
    pub fn batch(&mut self, limit: usize, bytes: usize) -> Result<Vec<Item>> {
        let tx = self.begin()?;
        let rows = query_changes(
            &tx,
            "refused IS NULL ORDER BY seq LIMIT ?1",
            &[&(limit as i64)],
        )?;
        let mut items: Vec<Item> = Vec::new();
        let mut touched = HashSet::new();
        let mut size = 0;
        for change in rows {
            let fields = change.touches();
            if fields
                .iter()
                .any(|name| touched.contains(&(change.word_id.clone(), (*name).to_owned())))
            {
                break;
            }
            let body = change.body();
            size += body.to_string().len() + 1;
            if size > bytes && !items.is_empty() {
                break;
            }
            touched.extend(
                fields
                    .iter()
                    .map(|name| (change.word_id.clone(), (*name).to_owned())),
            );
            if !change.sent {
                tx.prepare_cached("UPDATE outbox SET sent = 1 WHERE seq = ?1")?
                    .execute([change.seq])?;
            }
            items.push(Item {
                seq: change.seq,
                body,
                first: !change.sent,
            });
        }
        tx.commit()?;
        Ok(items)
    }

    /// The request certainly did not reach the server, or was turned away as a whole.
    pub fn not_delivered(&mut self, items: &[Item]) -> Result<()> {
        let tx = self.begin()?;
        for item in items.iter().filter(|item| item.first) {
            tx.prepare_cached("UPDATE outbox SET sent = 0 WHERE seq = ?1")?
                .execute([item.seq])?;
        }
        // A second press taken back while its request was on its way to nowhere.
        let cancelled: Vec<(i64, i64, String, String)> = tx
            .prepare(
                "SELECT again.seq, undo.seq, again.item_id, again.word_id \
                 FROM outbox again \
                 JOIN outbox undo ON undo.item_id = again.item_id \
                 WHERE again.kind = 'again' AND again.sent = 0 \
                 AND undo.kind = 'undo' AND undo.sent = 0",
            )?
            .query_map([], |row| {
                Ok((row.get(0)?, row.get(1)?, row.get(2)?, row.get(3)?))
            })?
            .collect::<rusqlite::Result<_>>()?;
        for (again_seq, undo_seq, item_id, word_id) in cancelled {
            drop_change(&tx, again_seq)?;
            drop_change(&tx, undo_seq)?;
            tx.execute("DELETE FROM merged WHERE old_id = ?1", [&item_id])?;
            refresh(&tx, &word_id, false)?;
        }
        // Saved and taken back while the request was on its way to nowhere.
        let gone: Vec<String> = tx
            .prepare(
                "SELECT id FROM words WHERE deleted_at IS NOT NULL AND server IS NULL \
                 AND id IN (SELECT word_id FROM outbox) \
                 AND id NOT IN (SELECT word_id FROM outbox WHERE sent != 0)",
            )?
            .query_map([], |row| row.get(0))?
            .collect::<rusqlite::Result<_>>()?;
        let mut undone = Vec::new();
        for id in gone {
            let mut waiting = changes(&tx, &id)?;
            waiting.retain(|change| !change.removes());
            if let Some(word) = compose(&id, None, &waiting, true) {
                undone.push((Kept::own(word), waiting));
            }
            forget(&tx, &id)?;
        }
        tx.commit()?;
        for word in undone {
            self.undone.push_front(word);
        }
        self.undone.truncate(REMEMBERED);
        Ok(())
    }

    /// Puts an answer into effect: takes the changes of that request out of the outbox, stores the
    /// words, then the cursor, all or nothing. A change that was made while the request was on its
    /// way stays, and stays on top.
    pub fn receive(&mut self, items: &[Item], answer: &Answer, now: i64) -> Result<Received> {
        let tx = self.begin()?;
        let mut received = Received::default();
        for (item, verdict) in items.iter().zip(&answer.verdicts) {
            judge(&tx, item, verdict, &mut received)?;
        }
        if answer.send_all {
            // Before the older words of the server come in. What it has just taken it has.
            let taken: HashSet<&str> = items
                .iter()
                .zip(&answer.verdicts)
                .filter(|(item, verdict)| {
                    item.body.get("term").is_some()
                        && matches!(verdict.status.as_str(), "stored" | "duplicate")
                })
                .filter_map(|(item, _)| item.body["id"].as_str())
                .collect();
            received.progress |= bring_all(&tx, "TRUE", |id| !taken.contains(id))?;
        }
        for fields in &answer.words {
            received.changed |= arrive(&tx, fields)?;
        }
        if !answer.more {
            finish(&tx, &mut received)?;
        }
        if let Some(cursor) = answer.cursor {
            received.progress |= meta::<i64>(&tx, "cursor")? != Some(cursor);
            set_meta(&tx, "cursor", &cursor)?;
        }
        set_meta(&tx, "last_sync", &iso(now))?;
        if let Some(at) = &answer.key_expires_at {
            set_meta(&tx, "key_expires_at", at)?;
        }
        received.changed |= !received.moved.is_empty();
        tx.commit()?;
        Ok(received)
    }

    /// The server does not take this one item, though it takes requests: it is kept here, is never
    /// sent again as it is, and the owner is told.
    pub fn refuse(&mut self, item: &Item, why: &str) -> Result<()> {
        self.db.execute(
            "UPDATE outbox SET refused = ?2 WHERE seq = ?1",
            params![item.seq, why],
        )?;
        Ok(())
    }

    pub fn counts(&self) -> Result<Counts> {
        counts(&self.db)
    }
    pub fn client_id(&self) -> Result<String> {
        meta(&self.db, "client_id")?.context("The words file is incomplete.")
    }
    pub fn cursor(&self) -> Result<i64> {
        Ok(meta(&self.db, "cursor")?.unwrap_or(0))
    }
    /// The server these words were exchanged with last.
    pub fn address(&self) -> Result<Option<String>> {
        meta(&self.db, "address")
    }
    pub fn note(&self, name: &str) -> Result<Option<String>> {
        meta(&self.db, name)
    }
    pub fn set_note(&mut self, name: &str, value: Option<&str>) -> Result<()> {
        set_meta(&self.db, name, &value)
    }

    /// Takes over the words and waiting changes that can still be read from a damaged file. The
    /// rest comes back from the server, if there is one.
    fn salvage(&mut self, from: &Path) -> Result<usize> {
        let old = Connection::open_with_flags(from, OpenFlags::SQLITE_OPEN_READ_ONLY)?;
        let tx = self.begin()?;
        // A broken page ends a reading, so the tables are read from both ends.
        for order in ["ASC", "DESC"] {
            let _ = (|| -> Result<()> {
                let mut rows = old.prepare(&format!(
                    "SELECT {COLUMNS}, server FROM words ORDER BY rowid {order}"
                ))?;
                let mut rows = rows.query([])?;
                while let Some(row) = rows.next()? {
                    let kept = read_kept(row)?;
                    if self::kept(&tx, &kept.word.id)?.is_none() && !kept.word.id.is_empty() {
                        put(&tx, &kept)?;
                    }
                }
                Ok(())
            })();
            let _ = (|| -> Result<()> {
                let mut rows = old.prepare(&format!(
                    "SELECT {CHANGE_COLUMNS} FROM outbox ORDER BY seq {order}"
                ))?;
                let mut rows = rows.query([])?;
                while let Some(row) = rows.next()? {
                    let change = read_change(row)?;
                    if !change.fields.is_empty()
                        && query_changes(&tx, "seq = ?1", &[&change.seq])?.is_empty()
                    {
                        add(&tx, &change)?;
                    }
                }
                Ok(())
            })();
        }
        let _ = (|| -> Result<()> {
            let mut rows = old.prepare("SELECT old_id, new_id FROM merged")?;
            let mut rows = rows.query([])?;
            while let Some(row) = rows.next()? {
                lead(&tx, &row.get::<_, String>(0)?, &row.get::<_, String>(1)?)?;
            }
            Ok(())
        })();
        // A change whose word could not be read still has the word, when it is a whole one.
        let lost: Vec<String> = tx
            .prepare(
                "SELECT DISTINCT word_id FROM outbox WHERE word_id NOT IN (SELECT id FROM words)",
            )?
            .query_map([], |row| row.get(0))?
            .collect::<rusqlite::Result<_>>()?;
        for id in lost {
            refresh(&tx, &id, false)?;
        }
        let words = counts(&tx)?.words;
        tx.commit()?;
        Ok(words as usize)
    }
}

// ---- reading and writing rows ------------------------------------------------------------------

fn read_word(row: &rusqlite::Row) -> rusqlite::Result<Word> {
    let time = |at: Option<String>| at.as_deref().and_then(word::instant);
    Ok(Word {
        id: row.get(0)?,
        term: row.get(1)?,
        translation: row.get(2)?,
        source_lang: row.get(3)?,
        target_lang: row.get(4)?,
        ipa: row.get(5)?,
        ipa_made: row.get(6)?,
        part_of_speech: row.get(7)?,
        definition: row.get(8)?,
        context_sentence: row.get(9)?,
        source_app: row.get(10)?,
        source_title: row.get(11)?,
        source_url: row.get(12)?,
        known: row.get(13)?,
        created_at: time(row.get(14)?).unwrap_or(0),
        updated_at: time(row.get(15)?).unwrap_or(0),
        deleted_at: time(row.get(16)?),
    })
}
/// A row of `COLUMNS` with `server`, `seen` and `stale`, the last two only when they were asked for.
fn read_kept(row: &rusqlite::Row) -> rusqlite::Result<Kept> {
    let server: Option<String> = row.get(17)?;
    Ok(Kept {
        word: read_word(row)?,
        server: server.and_then(|text| serde_json::from_str(&text).ok()),
        seen: row.get(18).unwrap_or(false),
        stale: row.get(19).unwrap_or(false),
    })
}
fn kept(db: &Connection, id: &str) -> Result<Option<Kept>> {
    Ok(db
        .prepare_cached(&format!(
            "SELECT {COLUMNS}, server, seen, stale FROM words WHERE id = ?1"
        ))?
        .query_row([id], read_kept)
        .optional()?)
}
fn put(db: &Connection, kept: &Kept) -> Result<()> {
    let word = &kept.word;
    db.prepare_cached(&format!(
        "INSERT OR REPLACE INTO words ({COLUMNS}, server, term_key, seen, stale) VALUES \
         (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19, ?20, ?21)"
    ))?
    .execute(params![
        word.id,
        word.term,
        word.translation,
        word.source_lang,
        word.target_lang,
        word.ipa,
        word.ipa_made,
        word.part_of_speech,
        word.definition,
        word.context_sentence,
        word.source_app,
        word.source_title,
        word.source_url,
        word.known,
        iso(word.created_at),
        iso(word.updated_at),
        word.deleted_at.map(iso),
        kept.server.as_ref().map(|fields| json!(fields).to_string()),
        word::key(&word.term, &word.source_lang),
        kept.seen,
        kept.stale,
    ])?;
    Ok(())
}

fn read_change(row: &rusqlite::Row) -> rusqlite::Result<Change> {
    let fields: String = row.get(4)?;
    let updated_at: String = row.get(5)?;
    Ok(Change {
        seq: row.get(0)?,
        word_id: row.get(1)?,
        item_id: row.get(2)?,
        kind: Kind::from_name(&row.get::<_, String>(3)?),
        fields: serde_json::from_str(&fields).unwrap_or_default(),
        updated_at: word::instant(&updated_at).unwrap_or(0),
        fill: row.get(6)?,
        sent: row.get(7)?,
        refused: row.get(8)?,
    })
}
fn query_changes(db: &Connection, condition: &str, values: &[&dyn ToSql]) -> Result<Vec<Change>> {
    let mut statement = db.prepare_cached(&format!(
        "SELECT {CHANGE_COLUMNS} FROM outbox WHERE {condition}"
    ))?;
    let rows = statement.query_map(values, read_change)?;
    Ok(rows.collect::<rusqlite::Result<_>>()?)
}
/// What waits for a word, or was refused, in the order it was made.
fn changes(db: &Connection, word_id: &str) -> Result<Vec<Change>> {
    query_changes(db, "word_id = ?1 ORDER BY seq", &[&word_id])
}
/// Adds a row. One with a number (a row that was there before) gets its old place back.
fn add(db: &Connection, change: &Change) -> Result<()> {
    db.prepare_cached(&format!(
        "INSERT INTO outbox ({CHANGE_COLUMNS}) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)"
    ))?
    .execute(params![
        (change.seq > 0).then_some(change.seq),
        change.word_id,
        change.item_id,
        change.kind.name(),
        json!(change.fields).to_string(),
        iso(change.updated_at),
        change.fill,
        change.sent,
        change.refused,
    ])?;
    Ok(())
}
fn update_change(db: &Connection, change: &Change) -> Result<()> {
    db.prepare_cached(
        "UPDATE outbox SET word_id = ?2, item_id = ?3, kind = ?4, changes = ?5, updated_at = ?6, \
         fill = ?7, sent = ?8, refused = ?9 WHERE seq = ?1",
    )?
    .execute(params![
        change.seq,
        change.word_id,
        change.item_id,
        change.kind.name(),
        json!(change.fields).to_string(),
        iso(change.updated_at),
        change.fill,
        change.sent,
        change.refused,
    ])?;
    Ok(())
}
fn drop_change(db: &Connection, seq: i64) -> Result<()> {
    db.prepare_cached("DELETE FROM outbox WHERE seq = ?1")?
        .execute([seq])?;
    Ok(())
}
/// Takes fields out of a waiting change, and the change itself when nothing is left of it.
fn without(db: &Connection, mut change: Change, out: impl Fn(&str) -> bool) -> Result<()> {
    let before = change.fields.len();
    change.fields.retain(|name, _| !out(name));
    if !change.fields.contains_key("ipa") {
        change.fields.remove("ipa_made");
    }
    if change.fields.is_empty() {
        drop_change(db, change.seq)
    } else if change.fields.len() != before {
        update_change(db, &change)
    } else {
        Ok(())
    }
}
/// Removes a word with everything that belongs to it.
fn forget(db: &Connection, id: &str) -> Result<()> {
    for sql in [
        "DELETE FROM outbox WHERE word_id = ?1",
        "DELETE FROM merged WHERE new_id = ?1",
        "DELETE FROM words WHERE id = ?1",
    ] {
        db.execute(sql, [id])?;
    }
    Ok(())
}

fn meta<T: rusqlite::types::FromSql>(db: &Connection, name: &str) -> Result<Option<T>> {
    Ok(db
        .prepare_cached("SELECT value FROM meta WHERE name = ?1")?
        .query_row([name], |row| row.get::<_, Option<T>>(0))
        .optional()?
        .flatten())
}
fn set_meta(db: &Connection, name: &str, value: &dyn ToSql) -> Result<()> {
    db.prepare_cached("INSERT OR REPLACE INTO meta (name, value) VALUES (?1, ?2)")?
        .execute(params![name, value])?;
    Ok(())
}
fn counts(db: &Connection) -> Result<Counts> {
    Ok(db.query_row(
        "SELECT (SELECT count(*) FROM words WHERE deleted_at IS NULL), \
         (SELECT count(*) FROM outbox WHERE refused IS NULL), \
         (SELECT count(DISTINCT word_id) FROM outbox WHERE refused IS NOT NULL)",
        [],
        |row| {
            Ok(Counts {
                words: row.get(0)?,
                waiting: row.get(1)?,
                refused: row.get(2)?,
            })
        },
    )?)
}

/// The word an id went into, or `None` for a word's own id.
fn merged_into(db: &Connection, id: &str) -> Result<Option<String>> {
    Ok(db
        .prepare_cached("SELECT new_id FROM merged WHERE old_id = ?1")?
        .query_row([id], |row| row.get(0))
        .optional()?)
}
/// The id of the word that holds `id` today. `lead` keeps every way one step long.
fn resolve(db: &Connection, id: &str) -> Result<String> {
    Ok(merged_into(db, id)?.unwrap_or_else(|| id.to_owned()))
}
fn lead(db: &Connection, old: &str, new: &str) -> Result<()> {
    if old == new {
        return Ok(());
    }
    db.execute("DELETE FROM merged WHERE old_id = ?1", [new])?;
    db.execute(
        "UPDATE merged SET new_id = ?2 WHERE new_id = ?1",
        [old, new],
    )?;
    db.execute(
        "INSERT OR REPLACE INTO merged (old_id, new_id) VALUES (?1, ?2)",
        [old, new],
    )?;
    Ok(())
}

// ---- the rules -----------------------------------------------------------------------------------

/// The time of a change: later than everything that is known about the word here, also when the
/// clock stands still or was set back.
fn later(word: &Word, now: i64) -> i64 {
    now.max(word.updated_at.saturating_add(1))
}

/// Section 4 of the contract: the same language, the same term, and the same language of the
/// translation or one of them without any.
fn same(
    db: &Connection,
    term: &str,
    source: Option<&str>,
    target: Option<&str>,
) -> Result<Option<Kept>> {
    let source = source.map(word::family);
    let target = target.map(word::family);
    let mut statement = db.prepare_cached(&format!(
        "SELECT {COLUMNS}, server, seen, stale FROM words \
         WHERE term_key IN (?1, ?2) AND deleted_at IS NULL"
    ))?;
    let rows = statement
        .query_map([word::key(term, "de"), word::key(term, UNKNOWN)], read_kept)?
        .collect::<rusqlite::Result<Vec<_>>>()?;
    let translated_to = |kept: &Kept| kept.word.target_lang.as_deref().map(word::family);
    Ok(rows
        .into_iter()
        .filter(|kept| {
            let word = &kept.word;
            word::key(&word.term, &word.source_lang) == word::key(term, &word.source_lang)
                && source
                    .as_ref()
                    .is_none_or(|source| *source == word::family(&word.source_lang))
                && match (translated_to(kept), &target) {
                    (Some(here), Some(asked)) => here == *asked,
                    _ => true,
                }
        })
        .max_by_key(|kept| {
            (
                translated_to(kept) == target,
                kept.server.is_some(),
                kept.word.updated_at,
            )
        }))
}

/// Records that a word which is here was met again: the server gets it under an id of its own.
fn meet(db: &Connection, kept: &Kept, mut fields: Fields, now: i64) -> Result<Pressed> {
    let id = word::new_id()?;
    let at = later(&kept.word, now);
    for (name, value) in [
        ("source_app", Value::from(SOURCE_APP)),
        ("created_at", iso(at).into()),
    ] {
        fields.insert(name.into(), value);
    }
    if !fields.contains_key("source_lang") {
        fields.insert("source_lang".into(), kept.word.source_lang.as_str().into());
    }
    let mut change = Change::new(&kept.word.id, Kind::Again, fields, at);
    change.item_id.clone_from(&id);
    add(db, &change)?;
    lead(db, &id, &kept.word.id)?;
    Ok(Pressed {
        word: refresh(db, &kept.word.id, false)?.unwrap_or_else(|| kept.word.clone()),
        press: id,
    })
}

/// Asks the server to take back the press `press`, whose word went into `holder`.
fn take_back(db: &Connection, holder: &str, press: &str, at: i64) -> Result<()> {
    let mut fields = Fields::new();
    fields.insert("deleted_at".into(), iso(at).into());
    let mut change = Change::new(holder, Kind::Undo, fields, at);
    change.item_id = press.to_owned();
    add(db, &change)
}

/// Changes fields of a word here and puts the change into the outbox.
fn change(db: &Connection, kept: &Kept, mut fields: Fields, fill: bool, now: i64) -> Result<Word> {
    let word = &kept.word;
    if fill {
        word.only_missing(&mut fields);
    }
    if word.keeps_its_sounds(&fields) {
        fields.remove("ipa");
    }
    let made = fields.remove("ipa_made");
    let silent = word.outgrows_its_sounds(&fields);
    // What is so already is not a change.
    let before = word.whole();
    fields.retain(|name, value| match before.get(name) {
        Some(old) => old != value || (silent && name == "ipa"),
        None => !value.is_null(),
    });
    if fields.is_empty() {
        return Ok(word.clone());
    }
    if let Some(made) = made
        && fields.get("ipa").is_some_and(|ipa| !ipa.is_null())
    {
        // Left out it would mean that the sounds are from a dictionary.
        fields.insert("ipa_made".into(), made);
    }
    let at = later(word, now);
    let waiting = changes(db, &word.id)?;
    if let Some(refused) = waiting
        .iter()
        .find(|change| change.kind.is_whole() && change.refused.is_some())
    {
        // The server did not take the word as it was. As it is now it is worth another try.
        let mut after = word.clone();
        after.apply(&fields);
        for change in &waiting {
            if change.kind.is_whole() || change.kind == Kind::Edit {
                drop_change(db, change.seq)?;
            }
        }
        add(db, &Change::new(&word.id, refused.kind, after.whole(), at))?;
    } else if let Some(whole) = waiting
        .last()
        .filter(|change| change.kind.is_whole() && !change.sent)
    {
        // It was never sent, so it can carry the change itself.
        let mut whole = whole.clone();
        if silent || fields.contains_key("ipa") {
            whole.fields.remove("ipa");
            whole.fields.remove("ipa_made");
        }
        whole.fields.extend(fields);
        whole.updated_at = at;
        update_change(db, &whole)?;
    } else {
        for earlier in waiting {
            // An earlier change of the same field that nobody has seen is out of date, and so is
            // one that the server did not take.
            if earlier.kind == Kind::Edit && (!earlier.sent || earlier.refused.is_some()) {
                without(db, earlier, |name| fields.contains_key(name))?;
            }
        }
        let mut change = Change::new(&word.id, Kind::Edit, fields, at);
        change.fill = fill;
        add(db, &change)?;
    }
    Ok(refresh(db, &word.id, false)?.unwrap_or_else(|| word.clone()))
}

/// The word as its owner sees it: what the server has, with everything that waits on top.
/// `arrived` is true when the server has just sent the word.
fn compose(id: &str, kept: Option<&Kept>, waiting: &[Change], arrived: bool) -> Option<Word> {
    let read = |fields: &Fields, at: Option<i64>| {
        let mut fields = fields.clone();
        fields.insert("id".into(), id.into());
        if let Some(at) = at {
            fields.insert("updated_at".into(), iso(at).into());
        }
        Word::from_server(&fields)
    };
    let whole = waiting.iter().find(|change| change.kind.is_whole());
    let mut word = kept
        .and_then(|kept| kept.server.as_ref())
        .and_then(|fields| read(fields, None))
        .or_else(|| whole.and_then(|change| read(&change.fields, Some(change.updated_at))))
        .or_else(|| kept.map(|kept| kept.word.clone()))?;
    for change in waiting {
        let mut fields = change.fields.clone();
        match change.kind {
            Kind::Undo => continue,
            Kind::Again => {
                word.only_missing(&mut fields);
                word.apply(&fields);
                word.known = false;
            }
            _ => {
                if change.fill {
                    word.only_missing(&mut fields);
                }
                word.apply(&fields);
            }
        }
        word.updated_at = word.updated_at.max(change.updated_at);
    }
    if let Some(kept) = kept
        && !arrived
    {
        word.updated_at = word.updated_at.max(kept.word.updated_at);
    }
    Some(word)
}

/// Writes the word as `compose` sees it now.
fn refresh(db: &Connection, id: &str, arrived: bool) -> Result<Option<Word>> {
    let before = kept(db, id)?;
    let Some(word) = compose(id, before.as_ref(), &changes(db, id)?, arrived) else {
        return Ok(None);
    };
    let (server, seen, stale) = before.map_or((None, false, false), |kept| {
        (kept.server, kept.seen, kept.stale)
    });
    let kept = Kept {
        word,
        server,
        seen,
        stale,
    };
    put(db, &kept)?;
    Ok(Some(kept.word))
}

/// Stores a word that the server sent. Returns whether its owner sees something else than before.
fn arrive(db: &Connection, fields: &Fields) -> Result<bool> {
    let Some(sent) = Word::from_server(fields) else {
        return Ok(false);
    };
    let before = kept(db, &sent.id)?;
    if before.is_none() {
        if sent.removed() {
            // It was never here, or it went into another word.
            return Ok(false);
        }
        // It is a word of its own after all.
        db.execute("DELETE FROM merged WHERE old_id = ?1", [&sent.id])?;
    }
    // The word with the changes that were made before the one that is looked at.
    let mut word = sent.clone();
    for change in changes(db, &sent.id)? {
        if change.kind.is_whole() && change.refused.is_some() {
            // The server has it.
            drop_change(db, change.seq)?;
        } else if change.kind == Kind::Edit {
            let mut left = change.fields.clone();
            if change.fill {
                // Somebody else was faster.
                word.only_missing(&mut left);
            }
            if word.keeps_its_sounds(&left) {
                // Somebody else knows better how the word sounds.
                left.remove("ipa");
            }
            word.apply(&left);
            without(db, change, |name| !left.contains_key(name))?;
        }
    }
    let known = before.as_ref().map(|kept| kept.word.clone());
    put(
        db,
        &Kept {
            word: before.map_or(sent.clone(), |kept| kept.word),
            server: Some(fields.clone()),
            seen: true,
            stale: false,
        },
    )?;
    let after = refresh(db, &sent.id, true)?;
    Ok(match (known, after) {
        (Some(mut before), Some(after)) => {
            before.updated_at = after.updated_at;
            before != after
        }
        _ => true,
    })
}

/// Puts what the server says about one item into effect.
fn judge(db: &Connection, item: &Item, verdict: &Verdict, received: &mut Received) -> Result<()> {
    let Some(change) = query_changes(db, "seq = ?1", &[&item.seq])?.pop() else {
        return Ok(());
    };
    let stayed = verdict
        .word_id
        .clone()
        .filter(|id| !id.is_empty() && id.len() <= 64 && *id != change.item_id);
    match verdict.status.as_str() {
        "stored" | "duplicate" | "merged" => (),
        "invalid" => {
            received.progress = true;
            return refused(db, change, &verdict.issues);
        }
        // A status this version does not know. The change stays and is sent again another time.
        _ => return Ok(()),
    }
    received.progress = true;
    drop_change(db, change.seq)?;
    if change.kind == Kind::Undo {
        // The press is taken back, or was never there. The word that stayed is not touched.
        return Ok(());
    }
    if let Some(stayed) = stayed {
        if change.kind != Kind::Again {
            follow(db, &change.item_id, &stayed)?;
            received.moved.push((change.item_id.clone(), stayed));
        } else if let Some(holder) =
            merged_into(db, &change.item_id)?.filter(|holder| *holder != stayed)
        {
            // The word it was meant for is not the one the server found, and gets back what this
            // press gave it here.
            lead(db, &change.item_id, &stayed)?;
            received.changed |= refresh(db, &holder, true)?.is_some();
        }
        return Ok(());
    }
    if change.kind == Kind::Again {
        // The word it was meant for is not there any more: it is a word of its own now, which
        // arrives with this answer or the next one.
        db.execute("DELETE FROM merged WHERE old_id = ?1", [&change.item_id])?;
        return Ok(());
    }
    let Some(mut kept) = kept(db, &change.word_id)? else {
        return Ok(());
    };
    kept.seen = true;
    if verdict.status == "duplicate" && kept.server.is_some() {
        kept.stale = true;
    } else if change.kind.is_whole() || kept.server.is_some() {
        let mut server = kept.server.take().unwrap_or_default();
        let before = Word::from_server(&server);
        let says = |rule: fn(&Word, &Fields) -> bool| {
            before
                .as_ref()
                .is_some_and(|word| rule(word, &change.fields))
        };
        let (keeps, outgrows) = (
            says(Word::keeps_its_sounds),
            says(Word::outgrows_its_sounds),
        );
        if outgrows {
            server.remove("ipa");
            server.remove("ipa_made");
        }
        for (name, value) in change.body().as_object().into_iter().flatten() {
            if keeps && matches!(name.as_str(), "ipa" | "ipa_made") {
                continue;
            }
            server.insert(name.clone(), value.clone());
        }
        server.insert("id".into(), change.word_id.as_str().into());
        kept.server = Some(server);
    }
    put(db, &kept)
}

/// The word `old` is the word `new` from now on.
fn follow(db: &Connection, old: &str, new: &str) -> Result<()> {
    lead(db, old, new)?;
    for mut change in changes(db, old)? {
        change.word_id = new.to_owned();
        if change.removes() {
            // Whoever removed the word here did not know about the other one: only what was saved
            // here is taken back. A removal does not go on to the word that stayed.
            change.kind = Kind::Undo;
        } else if change.item_id == old {
            change.item_id = new.to_owned();
        }
        update_change(db, &change)?;
    }
    let Some(mut row) = kept(db, old)? else {
        return Ok(());
    };
    db.execute("DELETE FROM words WHERE id = ?1", [old])?;
    if kept(db, new)?.is_some() {
        refresh(db, new, false)?;
    } else if !row.word.removed() {
        // The word itself may come on a later page. Until then this is what is known about it.
        row.word.id = new.to_owned();
        row.server = None;
        row.seen = true;
        put(db, &row)?;
    }
    Ok(())
}

/// An item the server did not take. A server that does not know the word gets the whole one, once.
fn refused(db: &Connection, mut change: Change, issues: &[String]) -> Result<()> {
    let unknown = issues
        .iter()
        .any(|issue| issue.starts_with("term") && issue.contains("missing"));
    if unknown && matches!(change.kind, Kind::Edit | Kind::Undo) {
        let waiting = changes(db, &change.word_id)?;
        let word = kept(db, &change.word_id)?.map(|kept| kept.word);
        let whole = waiting.iter().find(|change| change.kind.is_whole());
        match (word, whole) {
            // A word that is not wanted any more does not have to be brought there.
            _ if change.kind == Kind::Undo => return drop_change(db, change.seq),
            (None, _) => return drop_change(db, change.seq),
            (Some(word), _) if word.removed() => return drop_change(db, change.seq),
            (Some(_), Some(whole)) if whole.refused.is_none() => {
                return drop_change(db, change.seq);
            }
            (Some(word), None) => return bring(db, &word.id),
            // The whole word was refused as well: that is the end of it.
            (Some(_), Some(_)) => (),
        }
    }
    if change.kind == Kind::Undo {
        return drop_change(db, change.seq);
    }
    // The issues name fields and rules, never what was sent.
    let why: String = issues.join("; ").chars().take(200).collect();
    change.refused = Some(why);
    update_change(db, &change)
}

/// Puts the whole word into the outbox, with the times it has: the server does not have it, or not
/// as it is here.
fn bring(db: &Connection, id: &str) -> Result<()> {
    let Some(kept) = kept(db, id)? else {
        return Ok(());
    };
    let (refused, waiting): (Vec<_>, Vec<_>) = changes(db, id)?
        .into_iter()
        .partition(|change| change.refused.is_some());
    // A change the server did not take must not cost it the word.
    let word = if refused.is_empty() {
        kept.word
    } else {
        compose(id, Some(&kept), &waiting, true).unwrap_or(kept.word)
    };
    let mut fields = word.whole();
    // The server may have it as a removed one.
    fields.entry("deleted_at").or_insert(Value::Null);
    add(db, &Change::new(id, Kind::Whole, fields, word.updated_at))?;
    for mut change in waiting {
        drop_change(db, change.seq)?;
        if matches!(change.kind, Kind::Again | Kind::Undo) {
            // Meeting the word again comes after the word.
            change.seq = 0;
            add(db, &change)?;
        }
    }
    Ok(())
}

/// Brings every word that fits, except for those that wait as whole ones already, and those the
/// server refused as such. Returns whether there was any.
fn bring_all(db: &Connection, condition: &str, fits: impl Fn(&str) -> bool) -> Result<bool> {
    let ids: Vec<String> = db
        .prepare(&format!(
            "SELECT id FROM words WHERE {condition} AND id NOT IN \
             (SELECT word_id FROM outbox WHERE kind IN ('new', 'whole')) ORDER BY created_at, id"
        ))?
        .query_map([], |row| row.get(0))?
        .collect::<rusqlite::Result<_>>()?;
    let mut any = false;
    for id in ids.iter().filter(|id| fits(id)) {
        bring(db, id)?;
        any = true;
    }
    Ok(any)
}

/// The last page of an exchange is in.
fn finish(db: &Connection, received: &mut Received) -> Result<()> {
    // The server had something newer than a change from here, and did not have to send it.
    let stale: Vec<String> = db
        .prepare_cached("SELECT id FROM words WHERE stale != 0")?
        .query_map([], |row| row.get(0))?
        .collect::<rusqlite::Result<_>>()?;
    for id in stale {
        let before = kept(db, &id)?.map(|kept| kept.word);
        db.execute("UPDATE words SET stale = 0 WHERE id = ?1", [&id])?;
        received.changed |= refresh(db, &id, false)? != before;
    }
    if meta::<i64>(db, "full")?.unwrap_or(0) == 0 {
        return Ok(());
    }
    // Everything the server has was here. What was not among it is new to it.
    received.progress |= bring_all(db, "seen = 0 AND deleted_at IS NULL", |_| true)?;
    set_meta(db, "full", &0i64)
}

// ---- the file ------------------------------------------------------------------------------------

/// The file cannot be read as a database any more.
#[derive(Debug)]
struct Damaged;
impl std::fmt::Display for Damaged {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("damaged")
    }
}
impl std::error::Error for Damaged {}

fn sqlite_code(error: &anyhow::Error) -> Option<ErrorCode> {
    error
        .chain()
        .find_map(|cause| cause.downcast_ref::<rusqlite::Error>())
        .and_then(rusqlite::Error::sqlite_error_code)
}
pub fn is_damaged(error: &anyhow::Error) -> bool {
    error.chain().any(|cause| cause.is::<Damaged>())
        || matches!(
            sqlite_code(error),
            Some(ErrorCode::DatabaseCorrupt | ErrorCode::NotADatabase)
        )
}
/// What to tell the owner when words could not be read or written. SQLite's own texts are not
/// shown: they do not help, and nothing of the file may end up in a message.
pub fn explain(error: &anyhow::Error) -> anyhow::Error {
    match sqlite_code(error) {
        Some(ErrorCode::DiskFull) => {
            anyhow!("The disk is full, so nothing was saved. Free some space and try again.")
        }
        Some(ErrorCode::DatabaseBusy | ErrorCode::DatabaseLocked) => {
            anyhow!("Another program is using the saved words. Try again in a moment.")
        }
        Some(ErrorCode::ReadOnly | ErrorCode::PermissionDenied | ErrorCode::CannotOpen) => {
            anyhow!("The saved words cannot be written. Check the permissions of the folder.")
        }
        Some(ErrorCode::DatabaseCorrupt | ErrorCode::NotADatabase) => {
            anyhow!("The file with the saved words is damaged.")
        }
        Some(ErrorCode::SystemIoFailure) => {
            anyhow!("The disk reported an error, so nothing was saved.")
        }
        Some(_) => anyhow!("The word could not be saved."),
        None if error.chain().any(|cause| cause.is::<rusqlite::Error>()) => {
            anyhow!("The word could not be saved.")
        }
        None if is_damaged(error) => anyhow!("The file with the saved words is damaged."),
        None => anyhow!("{error:#}"),
    }
}

/// The names SQLite uses beside the file.
fn beside(path: &Path, ending: &str) -> PathBuf {
    let mut name = path.as_os_str().to_owned();
    name.push(ending);
    name.into()
}
/// Creates a missing file so that nobody else can ever read it, and closes one that others can.
/// SQLite gives its `-wal` and `-shm` files the mode of the file itself.
fn prepare_file(path: &Path) -> std::io::Result<()> {
    let mut options = std::fs::OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    std::os::unix::fs::OpenOptionsExt::mode(&mut options, 0o600);
    match options.open(path) {
        Err(error) if error.kind() != std::io::ErrorKind::AlreadyExists => return Err(error),
        _ => (),
    }
    #[cfg(unix)]
    for path in [path.to_owned(), beside(path, "-wal"), beside(path, "-shm")] {
        use std::os::unix::fs::PermissionsExt;
        // By name, not through an open file: closing one would end the locks SQLite holds on it.
        if let Ok(metadata) = std::fs::metadata(&path)
            && metadata.is_file()
            && metadata.permissions().mode() & 0o077 != 0
        {
            std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))?;
        }
    }
    Ok(())
}
/// Renames a damaged file, never deleting anything. What belongs to it goes first: beside a new
/// file it would be taken for a part of that one.
fn set_aside(path: &Path, now: i64) -> Result<PathBuf> {
    let stem = path.file_stem().unwrap_or_default().to_string_lossy();
    let day: String = iso(now)
        .chars()
        .take(19)
        .filter(char::is_ascii_digit)
        .collect();
    let name = |number: u32| match number {
        0 => format!("{stem}-damaged-{day}.sqlite"),
        number => format!("{stem}-damaged-{day}-{number}.sqlite"),
    };
    let to = (0..1000)
        .map(|number| path.with_file_name(name(number)))
        .find(|path| !path.exists())
        .context("The damaged file with the saved words could not be put aside.")?;
    for ending in ["-wal", "-shm", ""] {
        match std::fs::rename(beside(path, ending), beside(&to, ending)) {
            Err(error) if error.kind() != std::io::ErrorKind::NotFound => {
                return Err(error)
                    .context("The damaged file with the saved words could not be put aside.");
            }
            _ => (),
        }
    }
    Ok(to)
}

/// The numbers for `--doctor`, from the file as it lies there. Never creates or changes one.
pub fn glance(path: &Path) -> Option<Counts> {
    if !path.is_file() {
        return None;
    }
    // While Ranslator runs, the newest words are in the file beside. Without one the main file is
    // complete, and `immutable` keeps SQLite from creating anything.
    let running = beside(path, "-wal").exists() && beside(path, "-shm").exists();
    let name: String = path
        .to_str()?
        .bytes()
        .map(|byte| match byte {
            b'a'..=b'z' | b'A'..=b'Z' | b'0'..=b'9' | b'/' | b'.' | b'-' | b'_' => {
                char::from(byte).to_string()
            }
            byte => format!("%{byte:02X}"),
        })
        .collect();
    let mode = if running { "mode=ro" } else { "immutable=1" };
    let db = Connection::open_with_flags(
        format!("file:{name}?{mode}"),
        OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_URI,
    )
    .ok()?;
    db.busy_timeout(Duration::from_millis(500)).ok()?;
    counts(&db).ok()
}

#[cfg(all(test, ranslator_ultimate))]
mod tests {
    use super::*;
    use crate::vocab::{fake::Model, sync};

    const HOME: &str = "https://study.example/api/vocab/sync";
    const DAY: i64 = 86_400_000;

    struct Bench {
        folder: tempfile::TempDir,
        store: Store,
        model: Model,
        now: i64,
    }
    impl Bench {
        fn new() -> Self {
            let folder = tempfile::tempdir().unwrap();
            let model = Model::default();
            // Some hours before the clock of the server.
            let now = model.now - 9 * 3_600_000;
            let store = Store::open(&folder.path().join("new/vocabulary.sqlite"), now)
                .unwrap()
                .store;
            Self {
                folder,
                store,
                model,
                now,
            }
        }
        fn path(&self) -> PathBuf {
            self.folder.path().join("new/vocabulary.sqlite")
        }
        /// Ranslator ends, however it ends, and starts again.
        fn restart(&mut self) {
            let other = self.folder.path().join("other");
            self.store = Store::open(&other, self.now).unwrap().store;
            self.store = Store::open(&self.path(), self.now).unwrap().store;
        }
        fn later(&mut self, milliseconds: i64) {
            self.now += milliseconds;
            self.model.now += milliseconds;
        }
        fn save(&mut self, term: &str, more: Value) -> Pressed {
            let mut message = json!({"source": "en", "target": "uk"});
            for (name, value) in more.as_object().unwrap() {
                message[name] = value.clone();
            }
            let details = Details::from_message(&message, term);
            self.store.save(term, &details, self.now).unwrap()
        }
        fn edit(&mut self, id: &str, changes: Value) -> Word {
            let fields = word::changes(&changes);
            let word = self.store.edit(id, fields, Fields::new(), self.now);
            word.unwrap().unwrap()
        }
        fn fill(&mut self, id: &str, fields: Value) -> Word {
            let fields = Details::from_message(&fields, "").fields();
            let word = self.store.edit(id, Fields::new(), fields, self.now);
            word.unwrap().unwrap()
        }
        fn remove(&mut self, id: &str) -> Option<Word> {
            self.store.remove(id, self.now).unwrap()
        }
        fn restore(&mut self, id: &str) -> Option<Word> {
            self.store.restore(id, self.now).unwrap()
        }
        fn here(&self, id: &str) -> Word {
            self.store.word(id).unwrap().unwrap()
        }
        fn live(&self) -> Vec<String> {
            let mut statement = self
                .store
                .db
                .prepare("SELECT term FROM words WHERE deleted_at IS NULL ORDER BY term")
                .unwrap();
            let rows = statement.query_map([], |row| row.get(0)).unwrap();
            rows.collect::<rusqlite::Result<_>>().unwrap()
        }
        fn batch(&mut self) -> Vec<Item> {
            self.store.batch(100, 512 * 1024).unwrap()
        }
        fn ask(&mut self, items: &[Item]) -> Answer {
            let request = sync::request(
                &self.store.client_id().unwrap(),
                self.store.cursor().unwrap(),
                items,
            );
            let answer = self.model.sync(&request).expect("a malformed request");
            sync::read_answer(&answer, items)
        }
        fn receive(&mut self, items: &[Item], answer: &Answer) -> Received {
            self.store.receive(items, answer, self.now).unwrap()
        }
        /// An exchange as `sync::run` makes it. Returns how many items each request had, and what
        /// changed here.
        fn exchange(&mut self) -> (Vec<usize>, Received) {
            self.store.meet_server(HOME, false).unwrap();
            let (mut sizes, mut all) = (Vec::new(), Received::default());
            while sizes.len() < 50 {
                let items = self.batch();
                sizes.push(items.len());
                let answer = self.ask(&items);
                let received = self.receive(&items, &answer);
                all.changed |= received.changed;
                all.moved.extend(received.moved);
                let left = self.store.counts().unwrap().waiting;
                if !(received.progress && (answer.more || left > 0)) {
                    return (sizes, all);
                }
            }
            panic!("the exchange does not end");
        }
        fn counts(&self) -> (i64, i64, i64) {
            let counts = self.store.counts().unwrap();
            (counts.words, counts.waiting, counts.refused)
        }
    }
    /// A word as the phone sends it.
    fn phone(id: u32, term: &str, more: Value) -> Value {
        let mut item = json!({
            "id": format!("00000000-0000-4000-8000-{id:012}"), "term": term, "source_lang": "en",
            "target_lang": "uk", "source_app": "commissariat",
            "created_at": "2026-12-20T10:00:00Z", "updated_at": "2026-12-20T10:00:00Z",
        });
        for (name, value) in more.as_object().unwrap() {
            item[name] = value.clone();
        }
        item
    }
    fn phone_id(id: u32) -> String {
        format!("00000000-0000-4000-8000-{id:012}")
    }

    #[test]
    fn a_word_is_kept_at_once_and_reaches_the_server_later() {
        let mut bench = Bench::new();
        let saved = bench.save(
            "ubiquitous",
            json!({"translation": "повсюдний", "ipa": "juːˈbɪkwɪtəs",
                "context": "Smartphones have become ubiquitous."}),
        );
        assert_eq!(saved.press, saved.word.id);
        assert_eq!(bench.counts(), (1, 1, 0));
        // A night offline and a new start.
        bench.restart();
        bench.later(9 * 3_600_000);
        assert_eq!(bench.here(&saved.word.id), saved.word);
        assert_eq!(bench.exchange().0, [1]);
        assert_eq!(bench.counts(), (1, 0, 0));
        let (id, _) = bench.model.word("ubiquitous");
        assert_eq!(*id, saved.word.id);
        for (name, value) in [
            ("translation", json!("повсюдний")),
            ("source_lang", json!("en")),
            ("target_lang", json!("uk")),
            ("source_app", json!("ranslator")),
            ("ipa_made", json!(true)),
            (
                "context_sentence",
                json!("Smartphones have become ubiquitous."),
            ),
            ("created_at", json!(iso(saved.word.created_at))),
        ] {
            assert_eq!(bench.model.field("ubiquitous", name), value, "{name}");
        }
        // What only the server knows is kept as it came.
        let server: String = bench
            .store
            .db
            .query_row("SELECT server FROM words", [], |row| row.get(0))
            .unwrap();
        let server: Value = serde_json::from_str(&server).unwrap();
        assert_eq!(server["times_met"], 1);
        assert_eq!(server["unheard_of"]["kept"], "as it came");
        assert!(server["card"]["due_at"].is_string());
        // Nothing is left to say.
        assert_eq!(bench.exchange().0, [0]);
    }

    #[test]
    fn a_lost_answer_and_a_crash_neither_lose_nor_double_a_word() {
        let mut bench = Bench::new();
        let word = bench.save("word", json!({})).word;
        let items = bench.batch();
        bench.ask(&items);
        // The answer never arrived, or Ranslator ended before it was stored.
        bench.restart();
        assert_eq!(bench.counts(), (1, 1, 0));
        // In the meantime the owner does something else with it, which travels on its own.
        bench.later(1000);
        bench.edit(&word.id, json!({"translation": "слово"}));
        assert_eq!(bench.counts(), (1, 2, 0));
        assert_eq!(bench.exchange().0, [2]);
        assert_eq!(bench.counts(), (1, 0, 0));
        assert_eq!(bench.model.live().len(), 1);
        assert_eq!(bench.model.field("word", "translation"), "слово");
        assert_eq!(bench.model.word("word").1.times_met, 1);
        // An answer that is stored twice changes nothing either.
        let items = bench.batch();
        let answer = bench.ask(&items);
        bench.receive(&items, &answer);
        bench.receive(&items, &answer);
        assert_eq!(bench.live(), ["word"]);
    }

    #[test]
    fn a_change_during_a_request_stays_on_top_and_goes_next() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        bench.exchange();
        bench.edit(&id, json!({"known": true}));
        let items = bench.batch();
        let answer = bench.ask(&items);
        // While the request was on its way.
        bench.later(5);
        bench.edit(&id, json!({"known": false, "translation": "вираз"}));
        let before = bench.here(&id);
        // The answer has the word as the server knew it.
        assert_eq!(answer.words[0]["known"], true);
        bench.receive(&items, &answer);
        let after = bench.here(&id);
        assert!(!after.known);
        assert_eq!(after.translation.as_deref(), Some("вираз"));
        assert!(after.updated_at >= before.updated_at);
        assert_eq!(bench.counts(), (1, 1, 0));
        assert_eq!(bench.exchange().0, [1]);
        assert_eq!(bench.model.field("word", "known"), false);
        assert_eq!(bench.model.field("word", "translation"), "вираз");
    }

    #[test]
    fn undo_before_the_first_request_leaves_nothing_and_sends_nothing() {
        let mut bench = Bench::new();
        let saved = bench.save("word", json!({"translation": "слово"}));
        bench.edit(&saved.word.id, json!({"known": true}));
        let before = bench.here(&saved.word.id);
        assert!(bench.remove(&saved.press).is_none());
        assert_eq!(bench.counts(), (0, 0, 0));
        assert_eq!(bench.exchange().0, [0]);
        // It can be brought back as it was.
        assert_eq!(bench.restore(&saved.press), Some(before));
        assert_eq!(bench.counts(), (1, 1, 0));
        assert_eq!(bench.exchange().0, [1]);
        assert_eq!(bench.model.field("word", "known"), true);
        // There is nothing a second time.
        assert!(bench.restore("somebody else").is_none());
        assert!(bench.remove("somebody else").is_none());
    }

    #[test]
    fn a_word_the_server_has_is_removed_and_brought_back_there_too() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        bench.exchange();
        // The clock stands still from here on.
        assert!(bench.remove(&id).unwrap().removed());
        assert!(bench.store.find("word", None, None).unwrap().is_none());
        assert_eq!(bench.counts(), (0, 1, 0));
        bench.exchange();
        assert!(bench.model.live().is_empty());
        assert!(bench.here(&id).removed());
        assert!(!bench.restore(&id).unwrap().removed());
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(*bench.model.word("word").0, id);
        // A removal nobody has heard of is as good as never made.
        bench.remove(&id);
        assert!(!bench.restore(&id).unwrap().removed());
        assert_eq!(bench.counts(), (1, 0, 0));
    }

    #[test]
    fn undo_during_the_first_request_reaches_the_server() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        let items = bench.batch();
        let answer = bench.ask(&items);
        assert!(bench.remove(&id).unwrap().removed());
        bench.receive(&items, &answer);
        assert!(bench.here(&id).removed());
        assert_eq!(bench.live(), [""; 0]);
        bench.exchange();
        assert!(bench.model.live().is_empty());
        // The request never got there: then there is nothing to say at all.
        let id = bench.save("other", json!({})).word.id;
        let items = bench.batch();
        bench.remove(&id);
        bench.store.not_delivered(&items).unwrap();
        assert_eq!(bench.counts(), (0, 0, 0));
        assert_eq!(bench.restore(&id).unwrap().term, "other");
        assert_eq!(bench.live(), ["other"]);
        // A repetition that does not arrive says nothing about the first request.
        let items = bench.batch();
        bench.ask(&items);
        let again = bench.batch();
        bench.store.not_delivered(&again).unwrap();
        assert!(bench.remove(&id).unwrap().removed());
        bench.exchange();
        assert!(bench.model.live().is_empty());
    }

    #[test]
    fn a_word_from_another_device_stays_when_the_press_is_taken_back() {
        let mut bench = Bench::new();
        let old = phone(1, "ubiquitous", json!({"translation": "повсюдний"}));
        bench.model.phone_sends(old);
        let saved = bench.save(
            "Ubiquitous",
            json!({"translation": "всюдисущий",
            "definition": "found everywhere", "context": "It is ubiquitous now."}),
        );
        let (_, received) = bench.exchange();
        // The row follows to the word that was there first, and the interface is told.
        assert_eq!(received.moved, [(saved.press.clone(), phone_id(1))]);
        assert!(received.changed);
        let here = bench.here(&saved.word.id);
        assert_eq!(here.id, phone_id(1));
        assert_eq!(here.translation.as_deref(), Some("повсюдний"));
        assert_eq!(here.definition.as_deref(), Some("found everywhere"));
        assert_eq!(bench.live(), ["ubiquitous"]);
        assert_eq!(bench.model.word("ubiquitous").1.times_met, 2);
        // Undo: only what this computer did is taken back, here and there.
        let left = bench.remove(&saved.press).unwrap();
        assert!(!left.removed() && left.id == phone_id(1));
        assert_eq!(bench.counts(), (1, 1, 0));
        let items = bench.batch();
        assert_eq!(items[0].body["id"], json!(saved.press));
        assert!(items[0].body["deleted_at"].is_string());
        let answer = bench.ask(&items);
        assert_eq!(answer.verdicts[0].status, "merged");
        bench.receive(&items, &answer);
        assert_eq!(bench.counts(), (1, 0, 0));
        assert_eq!(bench.live(), ["ubiquitous"]);
        assert_eq!(bench.model.word("ubiquitous").1.times_met, 1);
        bench.exchange();
        assert_eq!(bench.live(), ["ubiquitous"]);

        // Remove, with the id of the word itself: gone in both places.
        assert!(bench.remove(&phone_id(1)).unwrap().removed());
        bench.exchange();
        assert_eq!(bench.live(), [""; 0]);
        assert!(bench.model.live().is_empty());
    }

    #[test]
    fn a_removed_row_for_a_merged_save_does_not_hide_the_surviving_word() {
        for removed_first in [false, true] {
            let mut bench = Bench::new();
            bench.model.phone_sends(phone(1, "water", json!({})));
            let saved = bench.save("water", json!({"translation": "вода"}));
            let items = bench.batch();
            let mut answer = bench.ask(&items);
            assert_eq!(answer.verdicts[0].status, "merged");

            // Study also returns the retired id as a removed row. A change to the
            // surviving word can reverse the order when both rows are read again.
            let mut removed = saved.word.whole();
            removed.insert("id".into(), saved.press.clone().into());
            removed.insert("updated_at".into(), iso(bench.model.now).into());
            removed.insert("deleted_at".into(), iso(bench.model.now).into());
            answer.words.push(removed);
            if removed_first {
                answer.words.reverse();
            }
            bench.receive(&items, &answer);
            bench.restart();
            assert_eq!(bench.counts(), (1, 0, 0));
            let word = bench.here(&saved.press);
            assert_eq!(word.id, phone_id(1));
            assert_eq!(word.translation.as_deref(), Some("вода"));

            // Undo still belongs to the original press, even after reopening SQLite.
            assert_eq!(bench.remove(&saved.press).unwrap().id, phone_id(1));
            bench.exchange();
            assert_eq!(bench.live(), ["water"]);
            assert_eq!(bench.model.word("water").1.times_met, 1);
            assert_eq!(bench.counts(), (1, 0, 0));
        }
    }

    #[test]
    fn undo_on_its_way_to_a_merge_never_removes_the_older_word() {
        // The press is taken back while its request runs, so nobody here knows of the other word.
        let mut bench = Bench::new();
        bench.model.phone_sends(phone(1, "word", json!({})));
        let saved = bench.save("word", json!({}));
        let items = bench.batch();
        let answer = bench.ask(&items);
        assert!(bench.remove(&saved.press).unwrap().removed());
        bench.receive(&items, &answer);
        assert_eq!(bench.live(), ["word"]);
        assert!(!bench.here(&saved.press).removed());
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.word("word").1.times_met, 1);

        // The same when the answer was lost and both travel together.
        let mut bench = Bench::new();
        bench.model.phone_sends(phone(1, "word", json!({})));
        let saved = bench.save("word", json!({}));
        let items = bench.batch();
        bench.ask(&items);
        bench.remove(&saved.press);
        assert_eq!(bench.exchange().0, [2]);
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.live().len(), 1);
    }

    #[test]
    fn a_second_press_on_a_word_that_is_here_can_be_taken_back_too() {
        let mut bench = Bench::new();
        let first = bench.save("word", json!({"translation": "слово"}));
        bench.exchange();
        bench.edit(&first.word.id, json!({"known": true}));
        bench.exchange();
        // A week later it is met again: the same word, and it is not known any more.
        bench.later(7 * DAY);
        let again = bench.save("Word", json!({"definition": "a unit of language"}));
        assert_eq!(again.word.id, first.word.id);
        assert_ne!(again.press, first.press);
        assert!(!again.word.known);
        assert_eq!(again.word.definition.as_deref(), Some("a unit of language"));
        assert_eq!(bench.counts(), (1, 1, 0));
        // Undo before it was sent: as if nothing had happened.
        let left = bench.remove(&again.press).unwrap();
        assert!(left.known && left.definition.is_none() && !left.removed());
        assert_eq!(bench.counts(), (1, 0, 0));
        assert_eq!(bench.exchange().0, [0]);

        // Undo after it was sent.
        let again = bench.save("word", json!({"definition": "a unit of language"}));
        bench.exchange();
        assert_eq!(bench.model.word("word").1.times_met, 2);
        assert_eq!(bench.model.field("word", "known"), false);
        assert_eq!(
            bench.here(&first.word.id).definition.as_deref(),
            Some("a unit of language")
        );
        assert!(!bench.remove(&again.press).unwrap().removed());
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.word("word").1.times_met, 1);

        // Undo while it is on its way.
        let again = bench.save("word", json!({}));
        let items = bench.batch();
        let answer = bench.ask(&items);
        bench.remove(&again.press);
        bench.receive(&items, &answer);
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.word("word").1.times_met, 1);
    }

    #[test]
    fn a_second_press_that_merged_elsewhere_leaves_the_original_known() {
        let mut bench = Bench::new();
        let first = bench.save("word", json!({}));
        bench.exchange();
        bench.edit(&first.word.id, json!({"known": true}));
        bench.exchange();
        bench.later(DAY);
        let again = bench.save("word", json!({"definition": "a new sense"}));
        assert!(!again.word.known);
        let batch = bench.batch();
        // The server chose a different match. Its full row is on the next page.
        let answer = Answer {
            verdicts: vec![Verdict {
                status: "merged".into(),
                word_id: Some(phone_id(2)),
                ..Verdict::default()
            }],
            more: true,
            ..Answer::default()
        };
        assert!(bench.receive(&batch, &answer).changed);
        let original = bench.here(&first.word.id);
        assert!(original.known);
        assert!(original.definition.is_none());
        assert_eq!(bench.counts(), (1, 0, 0));
    }

    #[test]
    fn a_double_press_is_one_press() {
        let mut bench = Bench::new();
        let first = bench.save("word", json!({}));
        bench.later(400);
        let second = bench.save("word", json!({"translation": "слово"}));
        assert_eq!(
            (&second.press, &second.word.id),
            (&first.press, &first.word.id)
        );
        // What it did not have is added.
        assert_eq!(second.word.translation.as_deref(), Some("слово"));
        assert_eq!(second.word.target_lang.as_deref(), Some("uk"));
        assert_eq!(bench.exchange().0, [1]);
        assert_eq!(bench.model.word("word").1.times_met, 1);
        assert_eq!(bench.model.field("word", "translation"), "слово");
        // After Undo the next press is a new one, also when it comes at once.
        bench.remove(&first.press);
        let third = bench.save("word", json!({}));
        assert_ne!(third.press, first.press);
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.live().len(), 1);
    }

    #[test]
    fn without_a_server_a_second_press_adds_what_is_missing_and_keeps_every_sentence() {
        let mut bench = Bench::new();
        let first = bench.save("word", json!({"context": "A word is enough."}));
        bench.edit(&first.word.id, json!({"known": true}));
        bench.later(DAY);
        let again = bench.save(
            "word",
            json!({"translation": "слово", "context": "Not a word was said."}),
        );
        assert_eq!(again.word.translation.as_deref(), Some("слово"));
        assert_eq!(
            again.word.context_sentence.as_deref(),
            Some("A word is enough.")
        );
        assert!(!again.word.known);
        bench.restart();
        // Taking it back leaves the first press as it was.
        let left = bench.remove(&again.press).unwrap();
        assert!(left.known && left.translation.is_none());
        bench
            .store
            .again(&first.word.id, &Details::default(), bench.now)
            .unwrap();
        assert!(!bench.here(&first.word.id).known);
        // When a server comes, it gets all of it in order.
        bench.exchange();
        assert_eq!(bench.model.word("word").1.times_met, 2);
        // Removing a word that was never sent removes its presses with it.
        let other = bench.save("other", json!({}));
        bench.later(DAY);
        bench.save("other", json!({}));
        assert!(bench.remove(&other.word.id).is_none());
        assert_eq!(bench.counts(), (1, 0, 0));
    }

    #[test]
    fn the_word_that_stayed_may_come_on_a_later_page() {
        let mut bench = Bench::new();
        bench.model.page = 2;
        for number in 1..=5 {
            let term = format!("word{number}");
            bench
                .model
                .phone_sends(phone(number, &term, json!({"translation": "т"})));
        }
        let saved = bench.save("word4", json!({"translation": "мій переклад"}));
        bench.edit(&saved.word.id, json!({"part_of_speech": "noun"}));
        let items = bench.batch();
        let answer = bench.ask(&items);
        assert!(answer.more);
        assert!(answer.words.iter().all(|word| word["term"] != "word4"));
        let received = bench.receive(&items, &answer);
        assert_eq!(received.moved.len(), 1);
        // Until it comes, the owner sees what was saved here, once.
        let here = bench.here(&saved.word.id);
        assert_eq!(here.id, phone_id(4));
        assert_eq!(here.translation.as_deref(), Some("мій переклад"));
        assert_eq!(bench.live(), ["word1", "word2", "word4"]);
        bench.restart();
        // A change to the old id reaches the word that stayed.
        bench.edit(&saved.word.id, json!({"definition": "the fourth"}));
        bench.exchange();
        assert_eq!(bench.live(), ["word1", "word2", "word3", "word4", "word5"]);
        let here = bench.here(&saved.word.id);
        assert_eq!(here.translation.as_deref(), Some("т"));
        assert_eq!(here.definition.as_deref(), Some("the fourth"));
        assert_eq!(bench.model.field("word4", "definition"), "the fourth");
        assert_eq!(bench.model.field("word4", "part_of_speech"), "noun");
    }

    #[test]
    fn an_edit_or_undo_can_make_two_words_one() {
        // The word was looked up without its translation and removed. Later the phone saved it,
        // and then the owner takes the removal back.
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        bench.exchange();
        bench.remove(&id);
        bench.exchange();
        bench
            .model
            .phone_sends(phone(1, "word", json!({"translation": "слово"})));
        assert!(!bench.restore(&id).unwrap().removed());
        let (_, received) = bench.exchange();
        assert_eq!(received.moved, [(id.clone(), phone_id(1))]);
        // The old id comes as a removed word, which must not touch the row that took its place.
        assert!(bench.model.words[&id].removed());
        assert_eq!(bench.here(&id).id, phone_id(1));
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.here(&id).translation.as_deref(), Some("слово"));

        // The same by an edit: two meanings turn out to be translations into one language.
        let mut bench = Bench::new();
        bench.model.phone_sends(phone(
            1,
            "gift",
            json!({"target_lang": "uk", "translation": "дар"}),
        ));
        let id = bench
            .save("gift", json!({"target": "de", "translation": "Geschenk"}))
            .word
            .id;
        bench.exchange();
        assert_eq!(bench.live(), ["gift", "gift"]);
        bench.edit(&id, json!({"translation": "подарунок", "target": "uk"}));
        let (_, received) = bench.exchange();
        assert_eq!(received.moved, [(id.clone(), phone_id(1))]);
        assert_eq!(bench.live(), ["gift"]);
        assert_eq!(bench.here(&id).id, phone_id(1));
        // Everything that is said about the old id reaches the word that stayed.
        bench.edit(&id, json!({"known": true}));
        bench.exchange();
        assert_eq!(bench.model.field("gift", "known"), true);
    }

    #[test]
    fn changes_are_always_later_than_the_word_whatever_the_clock_says() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        bench.exchange();
        let start = bench.here(&id).updated_at;
        let mut times = vec![start];
        // The clock stands still, then it is set back by a day.
        for (step, changes) in [
            json!({"known": true}),
            json!({"known": false}),
            json!({"known": true}),
            json!({"translation": "слово"}),
            json!({"translation": "вираз"}),
        ]
        .into_iter()
        .enumerate()
        {
            if step == 3 {
                bench.now -= DAY;
            }
            bench.edit(&id, changes.clone());
            let items = bench.batch();
            let at = items[0].body["updated_at"].as_str().unwrap();
            assert_eq!(at.len(), "2026-12-25T22:10:00.000Z".len());
            times.push(word::instant(at).unwrap());
            let answer = bench.ask(&items);
            assert_eq!(answer.verdicts[0].status, "stored", "{changes}");
            bench.receive(&items, &answer);
        }
        bench.remove(&id);
        times.push(bench.here(&id).updated_at);
        bench.exchange();
        assert!(bench.model.live().is_empty());
        bench.restore(&id);
        times.push(bench.here(&id).updated_at);
        bench.exchange();
        assert_eq!(bench.model.field("word", "translation"), "вираз");
        assert_eq!(bench.model.field("word", "known"), true);
        assert!(times.is_sorted_by(|a, b| a < b), "{times:?}");
        assert_eq!(times[1], start + 1);

        // The server may write a time without decimals; it is a time and not a text.
        let mut bench = Bench::new();
        bench.model.phone_sends(phone(
            2,
            "other",
            json!({"updated_at": "2026-12-26T00:00:00Z"}),
        ));
        bench.exchange();
        bench.now = word::instant("2026-12-26T00:00:00.000Z").unwrap();
        bench.edit(&phone_id(2), json!({"known": true}));
        assert_eq!(
            iso(bench.here(&phone_id(2)).updated_at),
            "2026-12-26T00:00:00.001Z"
        );
        bench.exchange();
        assert_eq!(bench.model.field("other", "known"), true);
    }

    #[test]
    fn two_changes_of_one_field_never_share_a_request() {
        // This clock is an hour ahead, so the server gives every change its own time, the same one
        // for a whole request.
        let mut bench = Bench::new();
        bench.now = bench.model.now + 3_600_000;
        let id = bench.save("word", json!({})).word.id;
        bench.exchange();
        bench.edit(&id, json!({"known": true}));
        let items = bench.batch();
        assert_eq!(items.len(), 1);
        // The answer gets lost before the server saw anything.
        bench.edit(&id, json!({"known": false}));
        bench.model.now += 1;
        bench.now += 1;
        let items = bench.batch();
        assert_eq!(items.len(), 1, "both would get the same time");
        let answer = bench.ask(&items);
        bench.receive(&items, &answer);
        bench.model.now += 1;
        assert_eq!(bench.exchange().0, [1]);
        assert_eq!(bench.model.field("word", "known"), false);
        assert!(!bench.here(&id).known);
    }

    #[test]
    fn changes_that_nobody_has_seen_are_folded_into_one() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        bench.edit(&id, json!({"translation": "слово", "target": "uk"}));
        bench.fill(&id, json!({"ipa": "wˈɜːd"}));
        assert_eq!(bench.counts(), (1, 1, 0));
        bench.exchange();
        assert_eq!(bench.model.field("word", "ipa"), "wˈɜːd");
        assert_eq!(bench.model.field("word", "ipa_made"), true);
        for known in [true, false, true, false] {
            bench.edit(
                &id,
                json!({"known": known, "definition": format!("{known}")}),
            );
        }
        // Setting what is so already is no change.
        bench.edit(&id, json!({"known": false, "translation": "слово"}));
        assert_eq!(bench.counts(), (1, 1, 0));
        let items = bench.batch();
        let body = items[0].body.as_object().unwrap();
        let names: Vec<_> = body.keys().map(String::as_str).collect();
        // The last press on "I know this word" counts, also when it only takes the first one back:
        // the phone may have said something else in between.
        assert_eq!(names, ["definition", "id", "known", "updated_at"]);
        assert_eq!(
            (&body["known"], &body["definition"]),
            (&json!(false), &json!("false"))
        );
        // "I know this word" after "Review again soon" is the last word on it.
        bench.exchange();
        bench
            .store
            .again(&id, &Details::default(), bench.now)
            .unwrap();
        bench.edit(&id, json!({"known": true}));
        assert!(bench.here(&id).known);
        bench.exchange();
        assert_eq!(bench.model.field("word", "known"), true);
        // Also when the word itself was never sent.
        let id = bench.save("other", json!({})).word.id;
        bench
            .store
            .again(&id, &Details::default(), bench.now)
            .unwrap();
        bench.edit(&id, json!({"known": true}));
        bench.exchange();
        assert_eq!(bench.model.field("other", "known"), true);
        assert!(bench.here(&id).known);
    }

    #[test]
    fn an_addition_never_replaces_what_somebody_else_wrote() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        bench.exchange();
        // The phone was faster.
        bench.later(1000);
        bench.model.phone_sends(
            json!({"id": id, "translation": "слово", "target_lang": "uk",
            "ipa": "wɜːd", "ipa_made": false, "updated_at": iso(bench.now)}),
        );
        bench.later(1000);
        let filled = bench.fill(
            &id,
            json!({"translation": "вираз", "target": "uk", "ipa": "wˈɜːd", "definition": "a unit"}),
        );
        assert_eq!(filled.translation.as_deref(), Some("вираз"));
        // The first answer brings the word of the phone, while the addition is being sent. A second
        // addition, made in the meantime, only keeps what is still missing.
        let mut items = bench.batch();
        items.clear();
        let answer = bench.ask(&items);
        bench.receive(&items, &answer);
        let here = bench.here(&id);
        assert_eq!(here.translation.as_deref(), Some("слово"));
        assert_eq!((here.ipa.as_deref(), here.ipa_made), (Some("wɜːd"), false));
        assert_eq!(here.definition.as_deref(), Some("a unit"));
        let items = bench.batch();
        let body = items[0].body.as_object().unwrap();
        assert!(body.contains_key("definition"));
        assert!(!body.contains_key("translation") && !body.contains_key("target_lang"));
        assert!(!body.contains_key("ipa") && !body.contains_key("ipa_made"));
        bench.exchange();
        assert_eq!(bench.model.field("word", "translation"), "слово");
        assert_eq!(bench.model.field("word", "definition"), "a unit");
    }

    #[test]
    fn sounds_made_by_rule_never_replace_better_ones() {
        let mut bench = Bench::new();
        bench
            .model
            .phone_sends(phone(1, "word", json!({"ipa": "wɜːd"})));
        bench.exchange();
        let id = phone_id(1);
        let here = bench.here(&id);
        assert_eq!((here.ipa.as_deref(), here.ipa_made), (Some("wɜːd"), false));
        // Neither as an addition nor as a change, and not by meeting the word again.
        bench.fill(&id, json!({"ipa": "wˈɜːd"}));
        bench.edit(&id, json!({"ipa": "wˈɜːd"}));
        assert_eq!(bench.counts(), (1, 0, 0));
        bench.later(DAY);
        bench.save("word", json!({"ipa": "wˈɜːd"}));
        assert_eq!(bench.here(&id).ipa.as_deref(), Some("wɜːd"));
        bench.exchange();
        assert_eq!(bench.here(&id).ipa.as_deref(), Some("wɜːd"));
        assert_eq!(bench.model.field("word", "ipa"), "wɜːd");
        // Better ones that arrive replace the ones made here, also when those still wait.
        let id = bench.save("other", json!({})).word.id;
        bench.exchange();
        bench.fill(&id, json!({"ipa": "ˈʌðə"}));
        bench
            .model
            .phone_sends(json!({"id": id, "ipa": "ˈʌðər", "updated_at": "2026-12-20T10:00:00Z"}));
        bench.exchange();
        let here = bench.here(&id);
        assert_eq!((here.ipa.as_deref(), here.ipa_made), (Some("ˈʌðər"), false));
        // Made ones may be replaced by made ones, and say what they are.
        let id = bench.save("third", json!({"ipa": "θɜːd"})).word.id;
        bench.exchange();
        bench.edit(&id, json!({"ipa": "θˈɜːd"}));
        assert_eq!(bench.batch()[0].body["ipa_made"], true);
    }

    #[test]
    fn sounds_made_by_rule_go_with_the_old_letters() {
        let mut bench = Bench::new();
        bench.model.speaks = true;
        let sounds = |word: &Word| word.ipa.clone().unwrap_or_default();
        let id = bench.save("gift", json!({"ipa": "ɡˈɪft"})).word.id;
        bench.exchange();
        assert_eq!(sounds(&bench.here(&id)), "ɡˈɪft");
        // The word was German after all.
        let changed = bench.edit(&id, json!({"source": "de"}));
        assert_eq!((changed.ipa, changed.ipa_made), (None, false));
        let items = bench.batch();
        assert_eq!(items[0].body["source_lang"], "de");
        assert!(items[0].body.get("ipa").is_none());
        bench.exchange();
        assert_eq!(sounds(&bench.here(&id)), "gift in de");
        // Another device changes it once more, while a change waits here that has nothing to do
        // with the sounds.
        bench.later(1000);
        bench.edit(&id, json!({"known": true}));
        let now = iso(bench.now);
        bench
            .model
            .phone_sends(json!({"id": id, "source_lang": "uk", "updated_at": now}));
        bench.exchange();
        assert_eq!(bench.here(&id).ipa, None);
        // One that was never sent travels without them.
        let id = bench.save("chat", json!({"ipa": "tʃˈæt"})).word.id;
        assert!(bench.edit(&id, json!({"source": "fr"})).ipa.is_none());
        let items = bench.batch();
        assert_eq!(items[0].body["source_lang"], "fr");
        assert!(items[0].body.get("ipa").is_none() && items[0].body.get("ipa_made").is_none());
        // The new sounds may come with the language, also when they are written like the old ones.
        for before in [json!({"source": "en"}), json!({"source": ""})] {
            for sent in [false, true] {
                let mut bench = Bench::new();
                let mut more = before.clone();
                more["ipa"] = "nˈa".into();
                let id = bench.save("na", more).word.id;
                if sent {
                    bench.exchange();
                }
                let changes = json!({"source": "pl", "ipa": "nˈa"});
                let word = if before["source"] == "" {
                    bench.fill(&id, changes)
                } else {
                    bench.edit(&id, changes)
                };
                assert_eq!((sounds(&word).as_str(), word.ipa_made), ("nˈa", true));
                bench.exchange();
                assert_eq!(bench.model.field("na", "ipa"), "nˈa");
                assert_eq!(bench.model.field("na", "source_lang"), "pl");
                assert_eq!(bench.here(&id).ipa.as_deref(), Some("nˈa"));
            }
        }
        // Better ones stay until somebody changes them.
        let mut bench = Bench::new();
        bench
            .model
            .phone_sends(phone(1, "gift", json!({"ipa": "ɡɪft"})));
        bench.exchange();
        assert_eq!(
            sounds(&bench.edit(&phone_id(1), json!({"source": "de"}))),
            "ɡɪft"
        );
        bench.exchange();
        assert_eq!(sounds(&bench.here(&phone_id(1))), "ɡɪft");
    }

    #[test]
    fn a_refused_word_stays_here_and_is_not_sent_again_as_it_is() {
        let mut bench = Bench::new();
        bench.model.send_all = Some(false);
        let id = bench.save("word", json!({})).word.id;
        let good = bench.save("good", json!({})).word.id;
        let items = bench.batch();
        let mut answer = bench.ask(&items);
        bench.model.forget_everything();
        answer.words.clear();
        answer.verdicts[0] = Verdict {
            status: "invalid".into(),
            word_id: None,
            issues: vec!["translation: must be text".into()],
        };
        bench.receive(&items, &answer);
        assert_eq!(bench.counts(), (2, 0, 1));
        assert_eq!(bench.live(), ["good", "word"]);
        bench.restart();
        assert!(bench.batch().is_empty());
        // A change makes it worth another try, whole, because the server never had it.
        bench.edit(&id, json!({"translation": "слово"}));
        assert_eq!(bench.counts(), (2, 1, 0));
        let items = bench.batch();
        assert_eq!(items[0].body["term"], "word");
        assert_eq!(items[0].body["translation"], "слово");
        // Removing a word nobody took leaves nothing behind.
        let mut answer = bench.ask(&items);
        bench.model.forget_everything();
        answer.words.clear();
        answer.verdicts[0].status = "invalid".into();
        bench.receive(&items, &answer);
        assert_eq!(bench.counts(), (2, 0, 1));
        assert!(bench.remove(&id).is_none());
        assert_eq!(bench.counts(), (1, 0, 0));
        // A refused change of a word the server has stays visible here.
        bench.edit(&good, json!({"translation": "добрий"}));
        let items = bench.batch();
        let mut answer = bench.ask(&items);
        answer.verdicts[0] = Verdict {
            status: "invalid".into(),
            word_id: None,
            issues: vec!["translation: must be text".into()],
        };
        bench.receive(&items, &answer);
        assert_eq!(bench.here(&good).translation.as_deref(), Some("добрий"));
        assert_eq!(bench.counts(), (1, 0, 1));
        // Another value takes its place.
        bench.edit(&good, json!({"translation": "гарний"}));
        assert_eq!(bench.counts(), (1, 1, 0));
    }

    #[test]
    fn a_server_that_lost_a_word_gets_the_whole_one_once() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        let gone = bench.save("gone", json!({})).word.id;
        bench.exchange();
        // It was restored from a backup that is older than the words, and does not say so.
        bench.model.forget_everything();
        bench.model.send_all = Some(false);
        bench.edit(&id, json!({"known": true}));
        bench.remove(&gone);
        let (sizes, _) = bench.exchange();
        assert_eq!(sizes, [2, 1]);
        let word = bench.model.word("word").1;
        assert_eq!(word.fields["translation"], "слово");
        assert_eq!(word.fields["known"], true);
        assert_eq!(
            bench.model.words.len(),
            1,
            "a removed word is not brought back"
        );
        assert_eq!(bench.counts(), (1, 0, 0));

        // The whole word is refused as well: that is the end of it.
        bench.edit(&id, json!({"definition": "a unit"}));
        let unknown = |items: &[Item]| Answer {
            verdicts: items
                .iter()
                .map(|_| Verdict {
                    status: "invalid".into(),
                    word_id: None,
                    issues: vec!["term: missing".into()],
                })
                .collect(),
            ..Answer::default()
        };
        let edit = bench.batch();
        assert!(edit[0].body.get("term").is_none());
        bench.receive(&edit, &unknown(&edit));
        assert_eq!(bench.counts(), (1, 1, 0));
        let whole = bench.batch();
        assert_eq!((whole.len(), &whole[0].body["term"]), (1, &json!("word")));
        assert_eq!(whole[0].body["definition"], "a unit");
        bench.receive(&whole, &unknown(&whole));
        assert_eq!(bench.counts(), (1, 0, 1));
        assert!(bench.batch().is_empty(), "a loop");
        assert_eq!(bench.here(&id).definition.as_deref(), Some("a unit"));
        // Several changes of one word still lead to one whole word.
        let id = bench.save("other", json!({})).word.id;
        bench.exchange();
        bench.edit(&id, json!({"known": true}));
        let first = bench.batch();
        bench.edit(&id, json!({"translation": "інший"}));
        let both = bench.batch();
        assert_eq!((first.len(), both.len()), (1, 2));
        bench.receive(&both, &unknown(&both));
        assert_eq!(bench.counts().1, 1);
        assert_eq!(bench.batch()[0].body["translation"], "інший");
    }

    #[test]
    fn a_restored_server_gets_every_word_back_with_its_times() {
        let mut bench = Bench::new();
        let old = bench.save("old", json!({"translation": "старий", "ipa": "ˈəʊld"}));
        let back = bench.save("back", json!({})).word.id;
        let gone = bench.save("gone", json!({})).word.id;
        bench.model.phone_sends(phone(
            1,
            "phone",
            json!({"ipa": "fəʊn", "translation": "телефон"}),
        ));
        bench.exchange();
        bench.remove(&back);
        bench.exchange();
        let backup = bench.model.clone();
        // What happened since the backup.
        bench.later(DAY);
        bench.restore(&back);
        bench.edit(&old.word.id, json!({"translation": "давній"}));
        bench.edit(&phone_id(1), json!({"known": true}));
        bench.remove(&gone);
        for number in 0..230 {
            bench.save(&format!("word{number}"), json!({"translation": "слово"}));
        }
        bench.model.phone_sends(phone(2, "both", json!({})));
        let both = bench.save("both", json!({"translation": "обидва"}));
        bench.exchange();
        assert_eq!(bench.here(&both.press).id, phone_id(2));
        // Something waits when the exchange begins.
        bench.later(DAY);
        bench.save("waiting", json!({}));
        bench.edit(&old.word.id, json!({"known": true}));
        let everything = |bench: &Bench| -> Vec<Word> {
            let mut statement = bench.store.db.prepare("SELECT id FROM words ORDER BY id");
            let ids = statement.as_mut().unwrap().query_map([], |row| row.get(0));
            let ids: Vec<String> = ids.unwrap().map(Result::unwrap).collect();
            ids.iter().map(|id| bench.here(id)).collect()
        };
        let before = everything(&bench);
        assert_eq!(before.len(), 236);
        bench.model.restore(backup);

        // The first answer has the older words of the backup, and they do not show.
        let items = bench.batch();
        assert_eq!(items.len(), 2);
        let answer = bench.ask(&items);
        assert!(answer.send_all && answer.words.len() == 5);
        let received = bench.receive(&items, &answer);
        assert!(received.progress && !received.changed);
        assert!(everything(&bench) == before);
        // The word that was in this request is there already.
        assert_eq!(bench.counts(), (235, 235, 0));
        bench.restart();
        assert_eq!(bench.exchange().0, [100, 100, 35]);
        assert_eq!(bench.counts(), (235, 0, 0));
        assert!(everything(&bench) == before, "something was lost here");
        assert_eq!(bench.model.words.len(), 236);
        for word in &before {
            let there = &bench.model.words[&word.id];
            for (name, value) in word.whole() {
                assert_eq!(there.fields[&name], value, "{name} of {}", word.term);
            }
            assert_eq!(there.removed(), word.removed(), "{}", word.term);
            assert_eq!(there.times_met, 1, "{}", word.term);
        }
        // A second time there is nothing to do.
        assert_eq!(bench.exchange().0, [0]);
    }

    #[test]
    fn what_another_device_wrote_after_the_backup_stays() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        bench.exchange();
        let backup = bench.model.clone();
        bench.later(1000);
        bench.edit(&id, json!({"definition": "a unit of language"}));
        bench.exchange();
        bench.later(1000);
        // The phone was faster, and the owner has written something there in the meantime.
        bench.model.restore(backup);
        let now = iso(bench.now);
        bench
            .model
            .phone_sends(json!({"id": id, "translation": "вираз", "updated_at": now}));
        bench.later(1000);
        bench.exchange();
        let here = bench.here(&id);
        assert_eq!(here.translation.as_deref(), Some("вираз"));
        assert_eq!(here.definition.as_deref(), Some("a unit of language"));
        assert_eq!(bench.model.field("word", "translation"), "вираз");
        assert_eq!(
            bench.model.field("word", "definition"),
            "a unit of language"
        );
        assert_eq!(bench.counts(), (1, 0, 0));

        // A second press that waits comes after the word, so that the word keeps its id. So does
        // a removal that is made before the rest was sent.
        let other = bench.save("other", json!({})).word.id;
        bench.exchange();
        bench.model.forget_everything();
        let items = bench.batch();
        let answer = bench.ask(&items);
        bench.later(DAY);
        bench.save("word", json!({"context": "In a word."}));
        bench.receive(&items, &answer);
        bench.remove(&other);
        bench.exchange();
        assert_eq!(*bench.model.word("word").0, id);
        assert_eq!(bench.model.word("word").1.times_met, 2);
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.live().len(), 1);
        assert_eq!(bench.counts(), (1, 0, 0));
    }

    #[test]
    fn a_change_the_server_refused_does_not_cost_it_the_word() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        bench.exchange();
        bench.edit(&id, json!({"definition": "poison"}));
        let items = bench.batch();
        bench.store.refuse(&items[0], "400").unwrap();
        assert_eq!(bench.counts(), (1, 0, 1));
        bench.model.forget_everything();
        bench.exchange();
        assert_eq!(bench.model.field("word", "translation"), "слово");
        assert_eq!(bench.model.field("word", "definition"), Value::Null);
        // It is still seen here, and still counted.
        assert_eq!(bench.here(&id).definition.as_deref(), Some("poison"));
        assert_eq!(bench.counts(), (1, 0, 1));
    }

    #[test]
    fn a_newer_value_of_the_server_wins_after_the_last_page() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        bench.exchange();
        // The phone corrected it with a later time, and that arrived here before.
        let later = iso(bench.model.now + 1000);
        bench
            .model
            .phone_sends(json!({"id": id, "translation": "вираз", "updated_at": later}));
        bench.exchange();
        assert_eq!(bench.here(&id).translation.as_deref(), Some("вираз"));
        // A change with an older time cannot happen any more; the row says otherwise by itself.
        let mut change = Change::new(&id, Kind::Edit, Fields::new(), bench.now);
        change.fields.insert("translation".into(), "старе".into());
        add(&bench.store.db, &change).unwrap();
        refresh(&bench.store.db, &id, false).unwrap();
        assert_eq!(bench.here(&id).translation.as_deref(), Some("старе"));
        let items = bench.batch();
        let answer = bench.ask(&items);
        assert_eq!(answer.verdicts[0].status, "duplicate");
        assert!(answer.words.is_empty());
        assert!(bench.receive(&items, &answer).changed);
        assert_eq!(bench.here(&id).translation.as_deref(), Some("вираз"));
    }

    #[test]
    fn another_server_gets_every_word_and_the_same_one_nothing_twice() {
        let mut bench = Bench::new();
        for number in 0..130 {
            bench.save(&format!("word{number}"), json!({"translation": "т"}));
        }
        let (sizes, _) = bench.exchange();
        assert_eq!(sizes, [100, 30]);
        let removed = bench.here(&bench.store.find("word7", None, None).unwrap().unwrap().id);
        bench.remove(&removed.id);
        bench.exchange();
        assert_eq!(bench.counts(), (129, 0, 0));
        // The same server with a new key: everything comes once more, and nothing goes.
        bench.store.meet_server(HOME, true).unwrap();
        assert_eq!(bench.store.cursor().unwrap(), 0);
        assert_eq!(bench.exchange().0, [0]);
        assert_eq!(
            (bench.counts(), bench.model.live().len()),
            ((129, 0, 0), 129)
        );

        // Another server, which has some of the words from the phone. A change still waits.
        let known = bench.store.find("word1", None, None).unwrap().unwrap();
        bench.edit(&known.id, json!({"known": true}));
        bench.remove(&bench.store.find("word2", None, None).unwrap().unwrap().id);
        bench.model = Model::default();
        bench
            .model
            .phone_sends(phone(1, "word5", json!({"translation": "п'ять"})));
        bench.model.phone_sends(phone(2, "elsewhere", json!({})));
        bench
            .store
            .meet_server("https://other.example/api/vocab/sync", false)
            .unwrap();
        let mut sizes = Vec::new();
        for _ in 0..9 {
            let items = bench.batch();
            sizes.push(items.len());
            let answer = bench.ask(&items);
            let received = bench.receive(&items, &answer);
            if !(received.progress && bench.counts().1 > 0) {
                break;
            }
        }
        // First what waited, then what the server turned out not to have.
        assert_eq!(sizes, [2, 100, 28]);
        assert_eq!(bench.counts(), (129, 0, 0));
        assert_eq!(bench.model.live().len(), 129);
        assert_eq!(bench.model.field("word1", "known"), true);
        assert_eq!(bench.model.field("word5", "translation"), "п'ять");
        assert!(bench.model.words.values().all(|word| !word.removed()));
        assert_eq!(
            bench.store.address().unwrap().as_deref(),
            Some("https://other.example/api/vocab/sync")
        );
    }

    #[test]
    fn what_a_server_refused_is_offered_to_another_one() {
        let mut bench = Bench::new();
        bench.save("word", json!({}));
        bench.store.meet_server(HOME, false).unwrap();
        let items = bench.batch();
        bench.store.refuse(&items[0], "400").unwrap();
        assert_eq!(bench.counts(), (1, 0, 1));
        bench.store.meet_server(HOME, true).unwrap();
        assert_eq!(bench.counts(), (1, 0, 1));
        bench
            .store
            .meet_server("https://other.example", true)
            .unwrap();
        assert_eq!(bench.counts(), (1, 1, 0));
    }

    #[test]
    fn the_cursor_is_kept_as_it_is() {
        let mut bench = Bench::new();
        bench.exchange();
        assert!(bench.store.cursor().unwrap() > i64::from(i32::MAX));
        // A number that a floating point one would round.
        for cursor in [9_007_199_254_740_993, i64::MAX, 0, -1] {
            let answer = Answer {
                cursor: Some(cursor),
                ..Answer::default()
            };
            assert!(bench.receive(&[], &answer).progress);
            bench.restart();
            assert_eq!(bench.store.cursor().unwrap(), cursor);
            assert!(!bench.receive(&[], &answer).progress);
        }
        // An answer without one changes nothing.
        bench.receive(&[], &Answer::default());
        assert_eq!(bench.store.cursor().unwrap(), -1);
    }

    #[test]
    fn removed_words_of_others_are_not_stored_and_own_ones_not_forever() {
        let mut bench = Bench::new();
        bench.model.phone_sends(phone(1, "word", json!({})));
        bench.model.phone_sends(
            json!({"id": phone_id(1), "deleted_at": "2026-12-21T10:00:00Z",
            "updated_at": "2026-12-21T10:00:00Z"}),
        );
        bench.model.phone_sends(phone(2, "other", json!({})));
        assert!(bench.exchange().1.changed);
        assert_eq!(bench.live(), ["other"]);
        assert!(bench.store.word(&phone_id(1)).unwrap().is_none());
        // Another device removes a word that is here.
        bench.model.phone_sends(
            json!({"id": phone_id(2), "deleted_at": "2026-12-25T10:00:00Z",
            "updated_at": "2026-12-25T10:00:00Z"}),
        );
        assert!(bench.exchange().1.changed);
        assert!(!bench.exchange().1.changed);
        assert_eq!(bench.live(), [""; 0]);
        assert!(bench.here(&phone_id(2)).removed());
        bench.later(70 * DAY);
        bench.restart();
        assert!(bench.store.word(&phone_id(2)).unwrap().is_none());
    }

    #[test]
    fn many_words_travel_in_small_requests() {
        let mut bench = Bench::new();
        for number in 0..250 {
            bench.save(&format!("word{number}"), json!({}));
        }
        assert_eq!(bench.exchange().0, [100, 100, 50]);
        assert_eq!(bench.model.live().len(), 250);
        assert_eq!(bench.counts(), (250, 0, 0));
        // Long ones in requests of less than a megabyte.
        let long = "ж".repeat(1000);
        for number in 0..100 {
            let more = json!({"translation": long, "definition": long,
                "context": format!("{long}{number}")});
            bench.save(&format!("long{number}"), more);
        }
        let first = bench.batch();
        let size: usize = first.iter().map(|item| item.body.to_string().len()).sum();
        assert!(
            first.len() < 100 && size < 512 * 1024,
            "{} {size}",
            first.len()
        );
        bench.exchange();
        assert_eq!(bench.model.live().len(), 350);
        // They come back in pages.
        bench.store.meet_server(HOME, true).unwrap();
        assert_eq!(bench.exchange().0, [0, 0]);
        assert_eq!(bench.counts(), (350, 0, 0));
    }

    #[test]
    fn a_status_from_a_newer_server_keeps_the_change() {
        let mut bench = Bench::new();
        bench.save("word", json!({}));
        let items = bench.batch();
        let answer = Answer {
            verdicts: vec![Verdict {
                status: "postponed".into(),
                ..Verdict::default()
            }],
            ..Answer::default()
        };
        assert!(!bench.receive(&items, &answer).progress);
        assert_eq!(bench.counts(), (1, 1, 0));
        // The same for an answer without any result.
        assert!(!bench.receive(&items, &Answer::default()).progress);
        assert_eq!(bench.counts(), (1, 1, 0));
    }

    #[test]
    fn a_word_is_found_by_the_rule_of_the_contract() {
        let mut bench = Bench::new();
        let english = bench
            .save("Take off", json!({"translation": "злітати"}))
            .word
            .id;
        let german = bench
            .save("Essen", json!({"source": "de", "translation": "їжа"}))
            .word
            .id;
        let bare = bench.save("gift", json!({})).word.id;
        let find = |term: &str, source: Option<&str>, target: Option<&str>| {
            let found = bench.store.find(term, source, target).unwrap();
            found.map(|word| word.id)
        };
        assert_eq!(
            find("“take  off”", Some("en-gb"), Some("uk")),
            Some(english.clone())
        );
        assert_eq!(find("take off", Some("en"), None), Some(english.clone()));
        assert_eq!(find("take off", Some("en"), Some("pl")), None);
        assert_eq!(find("take off", Some("nl"), Some("uk")), None);
        // Nobody knows the language yet: whatever is written like this.
        assert_eq!(find("TAKE OFF", None, Some("uk")), Some(english));
        assert_eq!(find("Essen", None, None), Some(german.clone()));
        assert_eq!(find("Essen", Some("de"), None), Some(german));
        assert_eq!(find("essen", Some("de"), None), None);
        // Without a translation it is the same word whatever it would be translated to.
        assert_eq!(find("gift", Some("en"), Some("pl")), Some(bare));
        // The one with the same language of the translation comes first.
        let polish = bench
            .save(
                "take off",
                json!({"target": "pl", "translation": "startować"}),
            )
            .word;
        assert_eq!(
            bench
                .store
                .find("take off", Some("en"), Some("pl"))
                .unwrap(),
            Some(polish)
        );
    }

    #[test]
    fn a_language_that_is_found_out_later_belongs_to_the_word() {
        let mut bench = Bench::new();
        let details = Details::default();
        let id = bench
            .store
            .save("слово", &details, bench.now)
            .unwrap()
            .word
            .id;
        assert_eq!(bench.here(&id).source_lang, UNKNOWN);
        let filled = bench.fill(
            &id,
            json!({"source": "uk", "translation": "word", "target": "en"}),
        );
        assert_eq!(filled.source_lang, "uk");
        assert_eq!(filled.target_lang.as_deref(), Some("en"));
        // A known one is not replaced by a guess.
        assert_eq!(bench.fill(&id, json!({"source": "bg"})).source_lang, "uk");
        bench.exchange();
        assert_eq!(bench.model.field("слово", "source_lang"), "uk");
    }

    #[test]
    fn review_again_soon_sends_the_whole_word_with_the_new_sentence() {
        let mut bench = Bench::new();
        let id = bench
            .save(
                "word",
                json!({"translation": "слово", "context": "A word is enough."}),
            )
            .word
            .id;
        bench.exchange();
        bench.edit(&id, json!({"known": true}));
        bench.exchange();
        let sentence = Details::from_message(&json!({"context": "Not a word was said."}), "word");
        let pressed = bench
            .store
            .again(&id, &sentence, bench.now)
            .unwrap()
            .unwrap();
        assert!(!pressed.word.known && !bench.here(&id).known);
        // Pressed twice is one time.
        let twice = bench
            .store
            .again(&id, &sentence, bench.now + 300)
            .unwrap()
            .unwrap();
        assert_eq!(twice.press, pressed.press);
        let items = bench.batch();
        assert_eq!(items.len(), 1);
        assert_ne!(items[0].body["id"], json!(id));
        for (name, value) in [
            ("term", json!("word")),
            ("translation", json!("слово")),
            ("context_sentence", json!("Not a word was said.")),
            ("source_app", json!("ranslator")),
        ] {
            assert_eq!(items[0].body[name], value, "{name}");
        }
        assert!(items[0].body["created_at"].is_string());
        bench.exchange();
        let word = bench.model.word("word");
        assert_eq!((word.0, word.1.times_met), (&id, 2));
        assert_eq!(bench.model.field("word", "known"), false);
        assert!(
            bench
                .store
                .again("nobody", &sentence, bench.now)
                .unwrap()
                .is_none()
        );
        bench.remove(&id);
        assert!(
            bench
                .store
                .again(&id, &sentence, bench.now)
                .unwrap()
                .is_none()
        );
    }

    #[test]
    fn a_press_whose_word_was_removed_elsewhere_makes_a_new_one() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({})).word.id;
        bench.exchange();
        bench.later(DAY);
        bench
            .model
            .phone_sends(json!({"id": id, "deleted_at": iso(bench.now),
            "updated_at": iso(bench.now)}));
        // Here it still looks as if it were there.
        let again = bench.save("word", json!({}));
        assert_eq!(again.word.id, id);
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(*bench.model.word("word").0, again.press);
        assert!(bench.here(&id).removed());
        // The press is the word now, so taking it back removes it.
        assert!(bench.remove(&again.press).unwrap().removed());
        bench.exchange();
        assert!(bench.model.live().is_empty());
    }

    #[test]
    fn offline_again_and_undo_survive_restarts_and_separate_batches() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        bench.exchange();
        bench.edit(&id, json!({"known": true}));
        bench.exchange();
        assert!(bench.here(&id).known);

        // Meet the word again offline, then try sending: the HTTP request is lost before an
        // answer arrives, while the user already pressed Undo save.
        bench.later(DAY);
        let pressed = bench.save("word", json!({"context": "New sentence."}));
        assert_eq!(pressed.word.id, id);
        assert!(!bench.here(&id).known);
        let first_batch = bench.batch();
        assert_eq!(first_batch.len(), 1);
        assert_eq!(first_batch[0].body["id"], json!(pressed.press));

        // Undo save while the Again row is still marked sent = 1.
        let after = bench.remove(&pressed.press).unwrap();
        assert_eq!(after.id, id);
        // Repeating remove(press) must not enqueue a duplicate Undo row.
        bench.remove(&pressed.press);
        assert_eq!(bench.counts(), (1, 2, 0));

        // Simulate a restart without answer: not_delivered resets sent = 0 and cancels the
        // paired unsent Again + Undo cleanly, restoring the holder word.
        bench.restart();
        bench.store.not_delivered(&first_batch).unwrap();
        assert_eq!(bench.counts(), (1, 0, 0));
        assert!(bench.here(&id).known);
        assert_eq!(bench.here(&id).context_sentence, None);

        // Verify batch separation: Again and Undo for the same word must never travel in the
        // same HTTP batch (preventing clock-clamp timestamp ties), and both survive a restart.
        bench.later(DAY);
        let second = bench.save("word", json!({"context": "Second sentence."}));
        let sent_again = bench.batch();
        assert_eq!(sent_again.len(), 1);
        bench.remove(&second.press);
        bench.restart();
        let only_again = bench.batch();
        assert_eq!(only_again.len(), 1);
        assert_eq!(only_again[0].body["id"], json!(second.press));
        assert!(only_again[0].body.get("deleted_at").is_none());
        let answer = bench.ask(&only_again);
        bench.receive(&only_again, &answer);
        let only_undo = bench.batch();
        assert_eq!(only_undo.len(), 1);
        assert_eq!(only_undo[0].body["id"], json!(second.press));
        assert!(only_undo[0].body["deleted_at"].is_string());
        let undo_answer = bench.ask(&only_undo);
        bench.receive(&only_undo, &undo_answer);
        assert_eq!(bench.counts(), (1, 0, 0));
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.live().len(), 1);
    }

    #[test]
    fn offline_remove_and_restore_survive_restarts_after_lost_answer() {
        let mut bench = Bench::new();
        let id = bench.save("word", json!({"translation": "слово"})).word.id;
        // Start sending, lose the answer, then remove and restore across restarts.
        let first = bench.batch();
        assert_eq!(first.len(), 1);
        let removed = bench.remove(&id).unwrap();
        assert!(removed.removed());
        bench.restart();
        assert!(bench.here(&id).removed());
        bench.later(10);
        let restored = bench.restore(&id).unwrap();
        assert!(!restored.removed());
        bench.restart();
        assert!(!bench.here(&id).removed());
        bench.exchange();
        assert_eq!(bench.live(), ["word"]);
        assert_eq!(bench.model.live().len(), 1);
        assert_eq!(bench.counts(), (1, 0, 0));
    }

    #[cfg(unix)]
    #[test]
    fn nobody_else_can_read_any_of_the_files() {
        use std::os::unix::fs::PermissionsExt;
        let mode = |path: &Path| std::fs::metadata(path).unwrap().permissions().mode() & 0o777;
        let mut bench = Bench::new();
        bench.save("word", json!({}));
        let path = bench.path();
        let all = [path.clone(), beside(&path, "-wal"), beside(&path, "-shm")];
        for path in &all {
            assert_eq!(mode(path), 0o600, "{path:?}");
        }
        assert_eq!(mode(path.parent().unwrap()), 0o700);
        // A copy that was put back with other rights is closed again.
        for path in &all {
            std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o644)).unwrap();
        }
        let _second = Store::open(&path, bench.now).unwrap();
        for path in &all {
            assert_eq!(mode(path), 0o600, "{path:?}");
        }
        // The file is a database that a person can read.
        assert!(
            std::fs::read(&path)
                .unwrap()
                .starts_with(b"SQLite format 3\0")
        );
    }

    #[test]
    fn a_damaged_file_is_put_aside_and_what_it_still_has_is_taken_over() {
        // Not a database at all.
        let folder = tempfile::tempdir().unwrap();
        let path = folder.path().join("vocabulary.sqlite");
        std::fs::write(&path, "something else ".repeat(1000)).unwrap();
        let now = word::instant("2026-12-25T22:42:48Z").unwrap();
        let opened = Store::open(&path, now).unwrap();
        let (aside, words) = opened.set_aside.unwrap();
        assert_eq!(words, 0);
        assert_eq!(
            aside.file_name().unwrap(),
            "vocabulary-damaged-20261225224248.sqlite"
        );
        assert!(
            std::fs::read(&aside)
                .unwrap()
                .starts_with(b"something else")
        );
        assert_eq!(opened.store.counts().unwrap(), Counts::default());
        drop(opened.store);
        // A second one in the same second gets a name of its own.
        std::fs::write(&path, "something else ".repeat(1000)).unwrap();
        let (second, _) = Store::open(&path, now).unwrap().set_aside.unwrap();
        assert_ne!(aside, second);
        assert!(aside.exists() && second.exists());

        // A database with a broken page in the middle.
        let mut bench = Bench::new();
        for number in 0..300 {
            let more = json!({"translation": "переклад", "definition": "д".repeat(300)});
            bench.save(&format!("word{number}"), more);
        }
        let client = bench.store.client_id().unwrap();
        let path = bench.path();
        bench.store = Store::open(&bench.folder.path().join("other"), 0)
            .unwrap()
            .store;
        let mut bytes = std::fs::read(&path).unwrap();
        let page = 4096;
        let middle = bytes.len() / page / 2;
        bytes[middle * page..(middle + 1) * page].fill(0xA5);
        std::fs::write(&path, &bytes).unwrap();
        let opened = Store::open(&path, bench.now).unwrap();
        let (aside, words) = opened.set_aside.unwrap();
        assert!((1..=300).contains(&words), "{words}");
        assert_eq!(
            std::fs::read(&aside).unwrap(),
            bytes,
            "the damaged file was changed"
        );
        let counts = opened.store.counts().unwrap();
        assert_eq!(counts.words as usize, words);
        assert!(counts.waiting > 0);
        assert_ne!(opened.store.client_id().unwrap(), client);
        // What could be read goes on as if nothing had happened.
        bench.store = opened.store;
        bench.exchange();
        assert_eq!(bench.model.live().len(), words);
        assert_eq!(bench.counts(), (words as i64, 0, 0));
    }

    #[test]
    fn a_file_of_a_newer_version_is_left_alone() {
        let folder = tempfile::tempdir().unwrap();
        let path = folder.path().join("vocabulary.sqlite");
        let db = Connection::open(&path).unwrap();
        db.execute_batch("CREATE TABLE words (id TEXT, other TEXT); PRAGMA user_version = 7;")
            .unwrap();
        drop(db);
        let before = std::fs::read(&path).unwrap();
        let error = Store::open(&path, 0).err().unwrap();
        assert!(error.to_string().contains("newer version"));
        assert!(explain(&error).to_string().contains("newer version"));
        assert!(!is_damaged(&error));
        assert_eq!(std::fs::read(&path).unwrap(), before);
        assert_eq!(std::fs::read_dir(folder.path()).unwrap().count(), 1);
    }

    #[test]
    fn a_glance_never_creates_a_file_and_sees_what_is_there() {
        let folder = tempfile::tempdir().unwrap();
        let path = folder.path().join("a folder/100% #1?.sqlite");
        assert!(glance(&path).is_none());
        assert!(!path.parent().unwrap().exists());
        let mut store = Store::open(&path, 0).unwrap().store;
        let details = Details::default();
        store.save("word", &details, 1_000_000).unwrap();
        let expected = Counts {
            words: 1,
            waiting: 1,
            refused: 0,
        };
        // While it is open and after it was closed.
        assert_eq!(glance(&path), Some(expected));
        drop(store);
        let files = || std::fs::read_dir(path.parent().unwrap()).unwrap().count();
        assert_eq!(files(), 1);
        assert_eq!(glance(&path), Some(expected));
        assert_eq!(files(), 1);
        std::fs::write(&path, "nothing of the kind").unwrap();
        assert!(glance(&path).is_none());
    }

    #[test]
    fn errors_say_what_to_do_and_nothing_else() {
        let sqlite = |code: i32| {
            anyhow::Error::from(rusqlite::Error::SqliteFailure(
                rusqlite::ffi::Error::new(code),
                Some("near \"private\": secret".into()),
            ))
            .context("while saving private")
        };
        for (code, part) in [
            (rusqlite::ffi::SQLITE_FULL, "disk is full"),
            (rusqlite::ffi::SQLITE_BUSY, "Another program"),
            (rusqlite::ffi::SQLITE_READONLY, "permissions"),
            (rusqlite::ffi::SQLITE_CORRUPT, "damaged"),
            (rusqlite::ffi::SQLITE_NOTADB, "damaged"),
            (rusqlite::ffi::SQLITE_IOERR, "disk reported"),
            (rusqlite::ffi::SQLITE_ERROR, "could not be saved"),
        ] {
            let text = explain(&sqlite(code)).to_string();
            assert!(text.contains(part), "{code}: {text}");
            assert!(!text.contains("private") && !text.contains("secret"));
        }
        let other = anyhow::Error::from(rusqlite::Error::InvalidQuery);
        assert_eq!(explain(&other).to_string(), "The word could not be saved.");
        let own = word::term("").err().unwrap();
        assert_eq!(explain(&own).to_string(), own.to_string());
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let folder = tempfile::tempdir().unwrap();
            let closed = folder.path().join("closed");
            std::fs::create_dir(&closed).unwrap();
            std::fs::set_permissions(&closed, std::fs::Permissions::from_mode(0o500)).unwrap();
            if let Err(error) = Store::open(&closed.join("vocabulary.sqlite"), 0) {
                let text = explain(&error).to_string();
                assert!(text.contains("Could not write to"), "{text}");
            }
        }
    }
}
