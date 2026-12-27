//! Saved words: one press keeps a word on this computer, and a background task brings it to the
//! owner's vocabulary server, from where the phone and the web deck take it. The client half of
//! `VOCAB_SYNC_CONTRACT.md` (v1); the design is in `docs/design/words.md`.
//!
//! A word is saved in a local database first and never waits for the network. Without a
//! connection to a server the words simply stay on this computer.
//!
//! * [`word`]: the fields, their limits, and which two words are the same;
//! * [`store`]: the database, with the changes that wait;
//! * [`connection`]: the address and the key;
//! * [`sync`]: one exchange with the server, and when the next one is due;
//! * [`service`]: the two threads around them, and the messages below;
//! * [`translate`]: the translation of one word.
//!
//! Native messages (`id` is the asking row's number and comes back unchanged):
//!
//! * `vocab_find {id, term, source, target}` → `vocab_word`. Without a language it finds a word of
//!   any language that is written like this.
//! * `vocab_save {id, word: {term, translation, source, target, ipa, part_of_speech, definition,
//!   context, title}}` → `vocab_word`. Only `term` is required. A word that is here already is met
//!   once more.
//! * `vocab_edit {id, word_id, changes: {translation?, ipa?, part_of_speech?, definition?, known?,
//!   source?, target?}, fill: {…}?}`, `vocab_again {id, word_id, context}` (met once more, not
//!   remembered), `vocab_remove {id, word_id}` and `vocab_restore {id, word_id}` (undo) →
//!   `vocab_word`. `fill` has the fields of `vocab_save` and adds only what the word does not have.
//! * `vocab_word {id, saved, word_id, term, translation, known, saved_at, source_app, press}` is the
//!   answer to all of these. `saved` is false for an unknown or removed word. `press` is only in the
//!   answers to `vocab_save` and `vocab_again`: the id of that press. `vocab_remove` with it takes
//!   back the press and nothing else, so a word that was here before, or that another device had
//!   saved, stays; with the `word_id` of the word it removes the word itself.
//! * `vocab_changed {moved}`: an exchange with the server changed words here, so whoever shows one
//!   asks again. `moved` leads from ids that went into other words to those (`{old: new}`). An old
//!   id goes on working in every message.
//! * `vocab_error {id, text}`: the word could not be kept on this computer.
//! * `vocab_translate {id, term, source, target}` → `vocab_translation {id, term, translation,
//!   source, target, text}`: one word picked from a text that was just translated. Not recorded.
//!   Without a translation `text` says why; it is empty when another word was asked for since.
//! * `vocab_complete {word_id, term, source, target}`: the word was saved while its translation was
//!   on the way, and whoever waited for that went. The word gets it all the same. No answer.
//! * `vocab_status {}`, `vocab_connect {text}`, `vocab_disconnect {}` and `vocab_sync {}` →
//!   `vocab_connection {connected, address, state, waiting, words, refused, last_sync,
//!   next_try_seconds, key_label, key_expires_at, text, notice, checking, failed}`, which is also
//!   sent whenever something in it changes. `state` is `off`, `idle`, `syncing`, `waiting` (no
//!   network, will try again), `key` (the key was refused) or `error`. `refused` counts the words
//!   the server did not take, `notice` says that the database was damaged, `checking` is true while
//!   an entered key is tried, and `failed` is only there when `text` says why `vocab_connect` or
//!   `vocab_disconnect` changed nothing. Times are written as in the contract, or empty. The key
//!   itself is never part of a message to the interface.
//! * `vocab_key_ends {days, key_expires_at}`: at most once a day, from 14 days before.
#[cfg(ranslator_ultimate)]
use crate::keyfile::KeyFile;
use crate::modes::{Context, Emitter};
use anyhow::Result;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    path::PathBuf,
    sync::{Arc, Mutex, MutexGuard},
};

#[cfg(ranslator_ultimate)]
mod connection;
#[cfg(all(test, ranslator_ultimate))]
mod fake;
mod service;
mod store;
#[cfg(ranslator_ultimate)]
mod sync;
mod translate;
mod word;

use service::{Asked, Service, Setup};

/// The file with the connection, beside `config.json` (see [`crate::keyfile`]): the two lines the
/// server shows once, [`URL_VARIABLE`] and [`TOKEN_VARIABLE`].
#[cfg(ranslator_ultimate)]
pub const CONNECTION_FILE: &str = "vocabulary-key";
/// The same names work as environment variables and win over the file.
#[cfg(ranslator_ultimate)]
pub const URL_VARIABLE: &str = "STUDY_VOCAB_URL";
#[cfg(ranslator_ultimate)]
pub const TOKEN_VARIABLE: &str = "STUDY_VOCAB_TOKEN";

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    /// Offers Save beside a word.
    pub enabled: bool,
    /// Keeps the sentence a word was picked from together with it.
    pub save_context: bool,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            save_context: true,
        }
    }
}
impl Options {
    pub fn validate(&self) -> Result<()> {
        Ok(())
    }
}

/// Runs only after [`activate`]: tests and command-line tools never touch a person's words.
static SERVICE: Mutex<Option<Arc<Service>>> = Mutex::new(None);

/// A mistake in one thread must not cost the words of the others.
fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|poison| poison.into_inner())
}
#[cfg(ranslator_ultimate)]
fn variable(name: &str) -> Option<String> {
    std::env::var(name).ok()
}
/// Beside the history, by the same rules.
fn database() -> PathBuf {
    crate::history::default_path().with_file_name("vocabulary.sqlite")
}

/// Starts sending, or stops when saving words was turned off. Called by the application's
/// controller at start-up and after the settings changed, and by nothing else, so that tests and
/// command-line tools never touch a person's words. The database is opened when it is needed first.
pub fn activate(options: &Options, emit: Emitter) {
    translate::forget();
    let mut service = lock(&SERVICE);
    match service.as_ref() {
        Some(service) => service.configure(options.enabled, emit),
        None => {
            #[cfg(ranslator_ultimate)]
            let setup = Setup {
                database: database(),
                key: KeyFile::beside_settings(CONNECTION_FILE),
                variables: Arc::new(variable),
                transcribe: Arc::new(crate::pronounce::transcribe),
                soon: service::SOON,
            };
            #[cfg(not(ranslator_ultimate))]
            let setup = Setup {
                database: database(),
                transcribe: Arc::new(crate::pronounce::transcribe),
            };
            *service = Some(Service::start(setup, options.enabled, emit));
        }
    }
}

/// Sends what is waiting, for a moment, and ends the background task.
pub fn stop() {
    let service = lock(&SERVICE).take();
    if let Some(service) = service {
        service.stop();
    }
}

/// For `--doctor`: whether a server is connected and how many words wait. Never the key.
#[cfg(ranslator_ultimate)]
pub fn doctor() -> Value {
    describe(
        &KeyFile::beside_settings(CONNECTION_FILE),
        &variable,
        &database(),
    )
}
/// For `--doctor` in Standard builds: local saved-word count only, with no cloud connection.
#[cfg(not(ranslator_ultimate))]
pub fn doctor() -> Value {
    let counts = store::glance(&database()).unwrap_or_default();
    json!({
        "edition": "standard",
        "connected": false,
        "words": counts.words,
    })
}
#[cfg(ranslator_ultimate)]
fn describe(
    key: &KeyFile,
    variables: &dyn Fn(&str) -> Option<String>,
    database: &std::path::Path,
) -> Value {
    let connection = connection::load(key, variables);
    let counts = store::glance(database).unwrap_or_default();
    json!({
        "edition": "ultimate",
        "connected": matches!(connection, Ok(Some(_))),
        "server": connection.as_ref().ok().and_then(Option::as_ref).map(|kept| kept.host()),
        "problem": connection.as_ref().err().map(|error| format!("{error:#}")),
        "words": counts.words, "waiting": counts.waiting, "refused": counts.refused,
    })
}

/// Handles native messages whose type starts with `vocab_`. Runs on the controller thread:
/// anything slower than a few milliseconds moves to a worker.
pub fn handle(context: &Context, message: &Value) {
    let kind = message["type"].as_str().unwrap_or("");
    if kind == "vocab_translate" {
        return translate::handle(context, message);
    }
    let asked = Asked {
        emit: context.emit.clone(),
        save_context: context.config.vocabulary.save_context,
        pronunciation: context.config.pronunciation.clone(),
    };
    let service = lock(&SERVICE).clone();
    if kind == "vocab_complete" {
        if let Some(service) = service {
            let word_id = message["word_id"].clone();
            translate::complete(context, message, move |fill| {
                let edit = json!({"type": "vocab_edit", "word_id": word_id, "fill": fill});
                service.take(&edit, asked);
            });
        }
        return;
    }
    if !service.is_some_and(|service| service.take(message, asked)) {
        not_running(&context.emit, message);
    }
}

/// The answers while there is no database: before the application is ready, and after it ended.
fn not_running(emit: &Emitter, message: &Value) {
    let id = &message["id"];
    match message["type"].as_str().unwrap_or("") {
        "vocab_find" => emit(json!({
            "type": "vocab_word", "id": id, "saved": false, "word_id": "", "term": message["term"],
        })),
        "vocab_save" | "vocab_edit" | "vocab_again" | "vocab_remove" | "vocab_restore" => {
            emit(json!({"type": "vocab_error", "id": id,
                "text": "Words cannot be saved at the moment. Try again."}));
        }
        "vocab_status" | "vocab_connect" | "vocab_disconnect" | "vocab_sync" => {
            emit(
                json!({"type": "vocab_connection", "connected": false, "address": "",
                "state": "off", "waiting": 0, "words": 0}),
            );
        }
        _ => (),
    }
}
