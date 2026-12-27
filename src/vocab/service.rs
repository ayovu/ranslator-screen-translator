//! The work around the saved words. One thread does what the interface asks for, in order, because
//! writing to a disk can take longer than the controller may wait. Another one exchanges words with
//! the server, so that the network never holds up a press on Save.
#[cfg(ranslator_ultimate)]
use super::connection::{self, Connection};
#[cfg(ranslator_ultimate)]
use super::sync::{self, Check, Outcome, Schedule, Watch, Words, uptime};
use super::{
    lock,
    store::{self, Counts, Store},
    word::{self, Details, Fields, UNKNOWN, Word, iso},
};
#[cfg(ranslator_ultimate)]
use crate::keyfile::KeyFile;
use crate::{modes::Emitter, pronounce};
use anyhow::{Context, Result, anyhow};
#[cfg(ranslator_ultimate)]
use serde_json::Map;
use serde_json::{Value, json};
#[cfg(ranslator_ultimate)]
use std::sync::Condvar;
#[cfg(ranslator_ultimate)]
use std::time::Instant;
use std::{
    panic::{AssertUnwindSafe, catch_unwind},
    path::{Path, PathBuf},
    sync::{
        Arc, Mutex,
        mpsc::{self, Receiver, Sender},
    },
    thread,
    time::Duration,
};
#[cfg(ranslator_ultimate)]
use zeroize::Zeroizing;

/// Between a change and sending it, in milliseconds: whoever saves three words sends one request.
#[cfg(ranslator_ultimate)]
pub const SOON: u64 = 2_000;
/// The background thread looks at the clock at least this often, because it stands still while the
/// computer sleeps.
#[cfg(ranslator_ultimate)]
const NAP: u64 = 60_000;
/// How often to see whether the network is back.
#[cfg(ranslator_ultimate)]
const LOOK: u64 = 5_000;
/// Without a connection there is nothing to look at.
#[cfg(ranslator_ultimate)]
const REST: u64 = 24 * 3_600_000;
/// The last exchange when Ranslator quits.
#[cfg(ranslator_ultimate)]
const LAST: Duration = Duration::from_secs(2);
/// The owner is told this long before the key ends, at most once a day.
#[cfg(ranslator_ultimate)]
const REMIND_MS: i64 = 14 * 86_400_000;
#[cfg(ranslator_ultimate)]
const REMIND_AGAIN_MS: i64 = 20 * 3_600_000;

pub type Transcriber = Arc<dyn Fn(&pronounce::Options, &str, &str) -> Option<String> + Send + Sync>;
#[cfg(ranslator_ultimate)]
pub type Variables = Arc<dyn Fn(&str) -> Option<String> + Send + Sync>;

/// What the work needs from outside. Tests bring their own.
pub struct Setup {
    pub database: PathBuf,
    #[cfg(ranslator_ultimate)]
    pub key: KeyFile,
    #[cfg(ranslator_ultimate)]
    pub variables: Variables,
    pub transcribe: Transcriber,
    #[cfg(ranslator_ultimate)]
    pub soon: u64,
}

type Job = Box<dyn FnOnce(&Arc<Service>) + Send>;

/// Options of the message that is being answered.
pub struct Asked {
    pub emit: Emitter,
    pub save_context: bool,
    pub pronunciation: pronounce::Options,
}

/// The database, opened when it is needed first.
struct Shelf {
    path: PathBuf,
    open: Mutex<Option<(Store, Option<u64>)>>,
    /// Something about the file that the owner has to know.
    notice: Mutex<String>,
}
impl Shelf {
    /// Like `with`, without creating a file when there is none.
    fn look<R>(&self, act: impl FnMut(&mut Store) -> Result<R>) -> Result<Option<R>> {
        if !self.path.exists() {
            return Ok(None);
        }
        self.with(act).map(Some)
    }
    fn with<R>(&self, mut act: impl FnMut(&mut Store) -> Result<R>) -> Result<R> {
        let mut open = lock(&self.open);
        // A file that was deleted or replaced while Ranslator runs is not written to any more:
        // nobody would find the words in it.
        if open
            .as_ref()
            .is_some_and(|(_, file)| *file != identity(&self.path))
        {
            *open = None;
        }
        let mut repaired = false;
        loop {
            if open.is_none() {
                let opened = Store::open(&self.path, word::now())?;
                if let Some((aside, words)) = opened.set_aside {
                    *lock(&self.notice) = describe_damage(&aside, words);
                }
                *open = Some((opened.store, identity(&self.path)));
            }
            let (store, _) = open.as_mut().context("The saved words are not open.")?;
            match act(store) {
                // Opening it again finds the damage and puts the file aside.
                Err(error) if store::is_damaged(&error) && !repaired => {
                    repaired = true;
                    *open = None;
                }
                result => return result,
            }
        }
    }
}
#[cfg(ranslator_ultimate)]
impl Words for Shelf {
    fn with<R>(&self, act: impl FnMut(&mut Store) -> Result<R>) -> Result<R> {
        Shelf::with(self, act)
    }
}
fn describe_damage(aside: &Path, words: usize) -> String {
    let name = aside
        .file_name()
        .map(|name| name.to_string_lossy().into_owned())
        .unwrap_or_default();
    anyhow!("The file with the saved words was damaged and is kept as {name}. Words that could be read from it: {words}.")
        .to_string()
}
/// Tells one file from another one with the same name.
fn identity(path: &Path) -> Option<u64> {
    #[cfg(unix)]
    return std::fs::metadata(path)
        .ok()
        .map(|metadata| std::os::unix::fs::MetadataExt::ino(&metadata));
    #[cfg(not(unix))]
    return path.exists().then_some(0);
}

/// What both threads know about the connection.
#[cfg(ranslator_ultimate)]
struct Desk {
    enabled: bool,
    connection: Option<Connection>,
    /// Why there is no connection although there should be one.
    problem: String,
    /// Counts connections, so that an answer to an older one is recognised.
    generation: u64,
    schedule: Schedule,
    running: bool,
    outcome: Option<Outcome>,
    /// The number of the key check that runs, or 0.
    checking: u64,
    checks: u64,
    closing: bool,
    /// Goes up with everything the background thread should look at.
    version: u64,
}

pub struct Service {
    setup: Setup,
    shelf: Shelf,
    #[cfg(ranslator_ultimate)]
    desk: Mutex<Desk>,
    #[cfg(ranslator_ultimate)]
    wake: Condvar,
    jobs: Mutex<Option<Sender<Job>>>,
    ends: Mutex<Vec<Receiver<()>>>,
    #[cfg_attr(not(ranslator_ultimate), allow(dead_code))]
    emit: Mutex<Emitter>,
    /// The state that was sent last, with the time of the next try.
    #[cfg(ranslator_ultimate)]
    reported: Mutex<Option<(Value, Option<u64>)>>,
}

impl Service {
    pub fn start(
        setup: Setup,
        #[cfg_attr(not(ranslator_ultimate), allow(unused))] enabled: bool,
        emit: Emitter,
    ) -> Arc<Self> {
        let (jobs, queue) = mpsc::channel::<Job>();
        let service = Arc::new(Self {
            shelf: Shelf {
                path: setup.database.clone(),
                open: Mutex::new(None),
                notice: Mutex::new(String::new()),
            },
            #[cfg(ranslator_ultimate)]
            desk: Mutex::new(Desk {
                enabled,
                connection: None,
                problem: String::new(),
                generation: 0,
                schedule: Schedule::new(setup.soon),
                running: false,
                outcome: None,
                checking: 0,
                checks: 0,
                closing: false,
                version: 0,
            }),
            #[cfg(ranslator_ultimate)]
            wake: Condvar::new(),
            jobs: Mutex::new(Some(jobs)),
            ends: Mutex::new(Vec::new()),
            emit: Mutex::new(emit),
            #[cfg(ranslator_ultimate)]
            reported: Mutex::new(None),
            setup,
        });
        let worker = service.clone();
        service.spawn("vocabulary", move || {
            for job in queue {
                // A mistake in one job must not cost the words of the next one.
                let _ = catch_unwind(AssertUnwindSafe(|| job(&worker)));
            }
        });
        #[cfg(ranslator_ultimate)]
        {
            let courier = service.clone();
            service.spawn("vocabulary-sync", move || courier.background());
            service.connect_as_kept(service.setup.soon);
            service.queue(|service| {
                service.report(None);
                service.remind();
            });
        }
        service
    }
    fn spawn(&self, name: &str, work: impl FnOnce() + Send + 'static) {
        let (done, end) = mpsc::channel();
        let spawned = thread::Builder::new().name(name.into()).spawn(move || {
            let _done = done;
            work();
        });
        if spawned.is_ok() {
            lock(&self.ends).push(end);
        }
    }

    /// The settings were saved: saving words may be on or off now, and the connection another one.
    pub fn configure(
        &self,
        #[cfg_attr(not(ranslator_ultimate), allow(unused))] enabled: bool,
        emit: Emitter,
    ) {
        *lock(&self.emit) = emit;
        #[cfg(ranslator_ultimate)]
        {
            lock(&self.desk).enabled = enabled;
            self.connect_as_kept(0);
            self.nudge(|_| ());
            self.queue(|service| service.report(None));
        }
    }

    /// Finishes what was asked for, sends what waits if that is quick, and ends. Never takes long:
    /// what cannot be sent now is sent the next time.
    pub fn stop(&self) {
        drop(lock(&self.jobs).take());
        let ends = std::mem::take(&mut *lock(&self.ends));
        let mut ends = ends.into_iter();
        if let Some(worker) = ends.next() {
            let _ = worker.recv_timeout(Duration::from_secs(5));
        }
        #[cfg(ranslator_ultimate)]
        {
            self.nudge(|desk| desk.closing = true);
            if let Some(courier) = ends.next() {
                let _ = courier.recv_timeout(LAST + Duration::from_millis(300));
            }
        }
    }

    /// Does something on the thread for the interface. `false` when it is not there any more.
    fn queue(&self, job: impl FnOnce(&Arc<Self>) + Send + 'static) -> bool {
        lock(&self.jobs)
            .as_ref()
            .is_some_and(|jobs| jobs.send(Box::new(job)).is_ok())
    }
    /// Changes something the background thread waits for.
    #[cfg(ranslator_ultimate)]
    fn nudge(&self, change: impl FnOnce(&mut Desk)) {
        let mut desk = lock(&self.desk);
        change(&mut desk);
        desk.version += 1;
        self.wake.notify_all();
    }
    #[cfg(ranslator_ultimate)]
    fn say(&self, message: Value) {
        if !lock(&self.desk).closing {
            let emit = lock(&self.emit).clone();
            emit(message);
        }
    }

    // ---- messages of the interface -------------------------------------------------------------

    /// Takes a message, to be answered on the thread for the interface. `false` when that is not
    /// there any more.
    pub fn take(&self, message: &Value, asked: Asked) -> bool {
        match message["type"].as_str().unwrap_or("") {
            #[cfg(ranslator_ultimate)]
            "vocab_status" => self.queue(move |service| service.report(Some(&asked.emit))),
            #[cfg(not(ranslator_ultimate))]
            "vocab_status" => self.queue(move |service| service.report_local(&asked.emit)),
            #[cfg(ranslator_ultimate)]
            "vocab_connect" => {
                let text = Zeroizing::new(message["text"].as_str().unwrap_or("").to_owned());
                self.queue(move |service| service.connect(&text, &asked.emit))
            }
            #[cfg(ranslator_ultimate)]
            "vocab_disconnect" => self.queue(move |service| service.disconnect(&asked.emit)),
            #[cfg(ranslator_ultimate)]
            "vocab_sync" => self.queue(move |service| service.sync(&asked.emit)),
            #[cfg(not(ranslator_ultimate))]
            "vocab_connect" | "vocab_disconnect" | "vocab_sync" => {
                (asked.emit)(disconnected_message(0, 0, 0, "", ""));
                true
            }
            _ => {
                let message = message.clone();
                self.queue(move |service| service.message(&message, &asked))
            }
        }
    }

    /// Answers one message about a word.
    fn message(self: &Arc<Self>, message: &Value, asked: &Asked) {
        // Whoever pressed Save waits for an answer, whatever happens.
        if catch_unwind(AssertUnwindSafe(|| self.answer(message, asked))).is_err() {
            (asked.emit)(json!({"type": "vocab_error", "id": message["id"],
                "text": "The word could not be saved."}));
        }
    }
    fn answer(self: &Arc<Self>, message: &Value, asked: &Asked) {
        let id = &message["id"];
        let word_id = message["word_id"].as_str().unwrap_or("").to_owned();
        let now = word::now;
        let changed = match message["type"].as_str().unwrap_or("") {
            "vocab_find" => {
                let term = message["term"].as_str().unwrap_or("");
                // A file that cannot be read is reported by the state, and by a press on Save.
                let found = word::term(term).ok().and_then(|clean| {
                    let tag = |name: &str| message[name].as_str().and_then(word::tag);
                    let (source, target) = (tag("source"), tag("target"));
                    self.shelf
                        .look(|store| store.find(&clean, source.as_deref(), target.as_deref()))
                        .ok()
                        .flatten()
                        .flatten()
                });
                (asked.emit)(word_message(id, found.as_ref(), "", term));
                return;
            }
            "vocab_save" => self.save(message, asked),
            "vocab_edit" => self.shelf.with(|store| {
                let term = store.word(&word_id)?.map(|word| word.term);
                let missing = Details::from_message(&message["fill"], &term.unwrap_or_default());
                let missing = allowed(missing, asked).fields();
                let changes = word::changes(&message["changes"]);
                store.edit(&word_id, changes, missing, now())
            }),
            "vocab_again" => self
                .shelf
                .with(|store| {
                    let term = store.word(&word_id)?.map(|word| word.term);
                    let details = Details::from_message(message, &term.unwrap_or_default());
                    store.again(&word_id, &allowed(details, asked), now())
                })
                .map(|pressed| {
                    let pressed = pressed?;
                    let mut answer = word_message(id, Some(&pressed.word), &word_id, "");
                    answer["press"] = pressed.press.into();
                    (asked.emit)(answer);
                    self.changed();
                    Some(pressed.word)
                }),
            "vocab_remove" => self.shelf.with(|store| store.remove(&word_id, now())),
            "vocab_restore" => self.shelf.with(|store| store.restore(&word_id, now())),
            _ => return,
        };
        let answered = matches!(message["type"].as_str(), Some("vocab_save" | "vocab_again"));
        match changed {
            Ok(Some(word)) => {
                if !answered {
                    (asked.emit)(word_message(id, Some(&word), &word_id, ""));
                    self.changed();
                }
                self.transcribe(&word, &asked.pronunciation);
            }
            Ok(None) => {
                (asked.emit)(word_message(id, None, &word_id, ""));
                self.changed();
            }
            Err(error) => (asked.emit)(json!({"type": "vocab_error", "id": id,
                "text": store::explain(&error).to_string()})),
        }
        self.report(None);
    }

    fn save(&self, message: &Value, asked: &Asked) -> Result<Option<Word>> {
        let word = &message["word"];
        let term = word::term(word["term"].as_str().unwrap_or(""))?;
        let details = allowed(Details::from_message(word, &term), asked);
        let pressed = self
            .shelf
            .with(|store| store.save(&term, &details, word::now()))?;
        let mut answer = word_message(&message["id"], Some(&pressed.word), "", "");
        answer["press"] = pressed.press.into();
        (asked.emit)(answer);
        self.changed();
        Ok(Some(pressed.word))
    }

    /// Something waits to be sent.
    fn changed(&self) {
        #[cfg(ranslator_ultimate)]
        self.nudge(|desk| desk.schedule.changed(uptime()));
    }

    /// Finds out how a word sounds when it was saved without that. This never delays a press.
    fn transcribe(self: &Arc<Self>, word: &Word, options: &pronounce::Options) {
        if word.removed() || word.ipa.is_some() || word.source_lang == UNKNOWN {
            return;
        }
        let service = self.clone();
        let (id, term, language) = (word.id.clone(), word.term.clone(), word.source_lang.clone());
        let options = options.clone();
        thread::spawn(move || {
            let Some(ipa) = (service.setup.transcribe)(&options, &term, &language) else {
                return;
            };
            let missing = Details::from_message(&json!({"ipa": ipa}), "").fields();
            if missing.is_empty() {
                return;
            }
            service.queue(move |service| {
                let done = service
                    .shelf
                    .with(|store| store.edit(&id, Fields::new(), missing.clone(), word::now()));
                if matches!(done, Ok(Some(_))) {
                    service.changed();
                    service.report(None);
                }
            });
        });
    }

    // ---- the connection ------------------------------------------------------------------------

    #[cfg(not(ranslator_ultimate))]
    fn report(&self, _asked: Option<&Emitter>) {}

    #[cfg(not(ranslator_ultimate))]
    fn report_local(&self, emit: &Emitter) {
        let (counts, text) = match self.shelf.look(|store| store.counts()) {
            Ok(Some(counts)) => (counts, String::new()),
            Ok(None) => (Counts::default(), String::new()),
            Err(error) => (Counts::default(), store::explain(&error).to_string()),
        };
        let notice = lock(&self.shelf.notice).clone();
        emit(disconnected_message(
            counts.words,
            counts.waiting,
            counts.refused,
            &text,
            &notice,
        ));
    }
}

#[cfg(not(ranslator_ultimate))]
fn disconnected_message(words: i64, waiting: i64, refused: i64, text: &str, notice: &str) -> Value {
    json!({
        "type": "vocab_connection",
        "connected": false,
        "address": "",
        "state": "off",
        "text": text,
        "notice": notice,
        "checking": false,
        "waiting": waiting,
        "words": words,
        "refused": refused,
        "last_sync": "",
        "next_try_seconds": Value::Null,
        "key_label": "",
        "key_expires_at": "",
    })
}

#[cfg(ranslator_ultimate)]
impl Service {
    /// Takes the connection from the file and the environment, if it is another one than before.
    fn connect_as_kept(&self, delay: u64) {
        let kept = connection::load(&self.setup.key, &*self.setup.variables);
        self.nudge(|desk| {
            let (connection, problem) = match kept {
                Ok(connection) => (connection, String::new()),
                Err(error) => (None, format!("{error:#}")),
            };
            desk.problem = problem;
            if desk.connection != connection {
                desk.connection = connection;
                desk.generation += 1;
                desk.outcome = None;
                desk.schedule.connected(uptime(), delay);
            }
        });
    }

    /// The owner pasted the lines of the server. The key is tried before anything is said about it.
    fn connect(self: &Arc<Self>, text: &Zeroizing<String>, emit: &Emitter) {
        let mut known = lock(&self.desk)
            .connection
            .as_ref()
            .map(|connection| connection.address.clone());
        if known.is_none() {
            let before = self.shelf.look(|store| store.address());
            known = before.ok().flatten().flatten();
        }
        let wanted = match connection::read(text).complete(known) {
            Ok(wanted) => wanted,
            Err(error) => return self.not_connected("error", &error.to_string(), emit),
        };
        let mut number = 0;
        self.nudge(|desk| {
            desk.checks += 1;
            desk.checking = desk.checks;
            number = desk.checks;
        });
        self.report(Some(emit));
        let (service, emit) = (self.clone(), emit.clone());
        thread::spawn(move || {
            let check = sync::check(&wanted);
            service.queue(move |service| service.checked(number, &wanted, check, &emit));
        });
    }

    fn checked(&self, number: u64, wanted: &Connection, check: Check, emit: &Emitter) {
        {
            let mut desk = lock(&self.desk);
            if desk.checking != number {
                // Something else was entered in the meantime, or the connection was ended.
                return;
            }
            desk.checking = 0;
        }
        let (label, expires_at, outcome) = match check {
            Check::Good { label, expires_at } => (label, expires_at, None),
            Check::Unknown(outcome) => (None, None, Some(outcome)),
            Check::Bad { key, text } => {
                let state = if key { "key" } else { "error" };
                return self.not_connected(state, &text, emit);
            }
        };
        if let Err(error) = wanted.save(&self.setup.key) {
            return self.not_connected("error", &format!("{error:#}"), emit);
        }
        // Variables win over what was entered.
        let kept = connection::load(&self.setup.key, &*self.setup.variables);
        let active = kept.ok().flatten().unwrap_or_else(|| wanted.clone());
        if active != *wanted {
            self.connect_as_kept(self.setup.soon);
            let text = anyhow!(
                "STUDY_VOCAB_URL or STUDY_VOCAB_TOKEN is set in the environment and is used instead of what you entered."
            );
            return self.not_connected("error", &text.to_string(), emit);
        }
        let address = active.address.clone();
        self.nudge(|desk| {
            desk.connection = Some(active);
            desk.problem.clear();
            desk.generation += 1;
            // Not before the words are prepared for this server.
            desk.schedule.connected(uptime(), NAP);
        });
        let prepared = self.shelf.with(|store| {
            store.meet_server(&address, true)?;
            store.set_note("key_label", label.as_deref())?;
            store.set_note("key_expires_at", expires_at.as_deref())?;
            store.set_note("key_reminded", None)
        });
        self.nudge(|desk| {
            let now = uptime();
            desk.schedule.connected(now, 0);
            desk.outcome.clone_from(&outcome);
            if let Some(outcome) = &outcome {
                desk.schedule.begin(now);
                desk.schedule.finished(outcome, now);
            }
        });
        if let Err(error) = prepared {
            return self.not_connected("error", &store::explain(&error).to_string(), emit);
        }
        self.report(Some(emit));
        self.remind();
    }

    /// Says why a connection did not come about. An older one goes on.
    fn not_connected(&self, state: &str, text: &str, emit: &Emitter) {
        let (mut status, _) = self.status();
        if status["connected"] == false {
            status["state"] = state.into();
        }
        status["text"] = text.into();
        status["failed"] = true.into();
        *lock(&self.reported) = None;
        emit(status);
    }

    /// Forgets the key. The words stay here, and so does what waits.
    fn disconnect(&self, emit: &Emitter) {
        if let Err(error) = self.setup.key.remove() {
            return self.not_connected("error", &format!("{error:#}"), emit);
        }
        self.nudge(|desk| desk.checking = 0);
        self.connect_as_kept(0);
        let _ = self.shelf.look(|store| {
            store.set_note("key_label", None)?;
            store.set_note("key_expires_at", None)
        });
        if lock(&self.desk).connection.is_some() {
            let text = anyhow!(
                "The connection is set by STUDY_VOCAB_URL and STUDY_VOCAB_TOKEN in the environment. Remove them there."
            );
            return self.not_connected("error", &text.to_string(), emit);
        }
        self.report(Some(emit));
    }

    /// The owner does not want to wait for the next exchange.
    fn sync(&self, emit: &Emitter) {
        self.nudge(|desk| desk.schedule.asked(uptime()));
        self.report(Some(emit));
    }

    // ---- the state -----------------------------------------------------------------------------

    /// Sends the state when something in it changed, and always to `asked`.
    fn report(&self, asked: Option<&Emitter>) {
        // Held to the end, so that an older state never overtakes a newer one.
        let mut reported = lock(&self.reported);
        let (status, next) = self.status();
        let mut plain = status.clone();
        plain["next_try_seconds"] = Value::Null;
        let now = Some((plain, next));
        if asked.is_none() && *reported == now {
            return;
        }
        *reported = now;
        match asked {
            Some(emit) => emit(status),
            None => self.say(status),
        }
    }

    fn status(&self) -> (Value, Option<u64>) {
        let read = self.shelf.look(|store| {
            let note = |name: &str| Ok::<_, anyhow::Error>(store.note(name)?.unwrap_or_default());
            Ok((
                store.counts()?,
                [
                    note("last_sync")?,
                    note("key_label")?,
                    note("key_expires_at")?,
                ],
            ))
        });
        let (counts, [last_sync, label, expires_at], trouble) = match read {
            Ok(Some((counts, notes))) => (counts, notes, None),
            Ok(None) => (Counts::default(), Default::default(), None),
            Err(error) => (
                Counts::default(),
                Default::default(),
                Some(store::explain(&error).to_string()),
            ),
        };
        let notice = lock(&self.shelf.notice).clone();
        let desk = lock(&self.desk);
        let connected = desk.connection.is_some();
        let nothing = String::new;
        let (state, text) = match &desk.outcome {
            _ if trouble.is_some() => ("error", trouble.unwrap_or_default()),
            _ if !connected || !desk.enabled => ("off", desk.problem.clone()),
            _ if desk.running => ("syncing", nothing()),
            None | Some(Outcome::Done | Outcome::Stopped) => ("idle", nothing()),
            Some(Outcome::Key) => (
                "key",
                anyhow!("Your Study server does not accept the key any more. Make a new one there and paste both lines in Settings → Words. Until then your words wait on this computer.").to_string(),
            ),
            Some(Outcome::Wait(_)) => (
                "waiting",
                anyhow!("The server asks for a pause.").to_string(),
            ),
            Some(Outcome::Later { text, .. }) => ("waiting", text.clone()),
            Some(Outcome::Trouble(text)) => ("error", text.clone()),
        };
        let next = matches!(state, "waiting" | "error")
            .then(|| desk.schedule.due())
            .flatten()
            .filter(|_| connected && desk.enabled);
        let seconds = next.map(|at| at.saturating_sub(uptime()).div_ceil(1000));
        let address = desk
            .connection
            .as_ref()
            .map_or("", |connection| &connection.address);
        let status = json!({
            "type": "vocab_connection", "connected": connected, "address": address,
            "state": state, "text": text, "notice": notice, "checking": desk.checking != 0,
            "waiting": counts.waiting, "words": counts.words, "refused": counts.refused,
            "last_sync": last_sync, "next_try_seconds": seconds,
            "key_label": if connected { label } else { nothing() },
            "key_expires_at": if connected { expires_at } else { nothing() },
        });
        (status, next)
    }

    /// Tells the owner that the key ends soon, at most once a day.
    fn remind(&self) {
        if lock(&self.desk).connection.is_none() {
            return;
        }
        let now = word::now();
        let due = self.shelf.look(|store| {
            let at = |note: Option<String>| note.as_deref().and_then(word::instant);
            let Some(expires_at) = at(store.note("key_expires_at")?) else {
                return Ok(None);
            };
            let left = expires_at - now;
            let reminded = at(store.note("key_reminded")?);
            if !(0..REMIND_MS).contains(&left)
                || reminded.is_some_and(|before| (now - before).abs() < REMIND_AGAIN_MS)
            {
                return Ok(None);
            }
            store.set_note("key_reminded", Some(&iso(now)))?;
            Ok(Some((left / 86_400_000, iso(expires_at))))
        });
        if let Ok(Some(Some((days, expires_at)))) = due {
            self.say(json!({"type": "vocab_key_ends", "days": days, "key_expires_at": expires_at}));
        }
    }

    // ---- the exchange with the server ----------------------------------------------------------

    fn background(&self) {
        let mut routes = sync::routes();
        loop {
            let mut desk = lock(&self.desk);
            if desk.closing {
                break;
            }
            let now = uptime();
            let ready = desk.enabled && desk.connection.is_some();
            let due = desk.schedule.due().filter(|_| ready);
            let Some(connection) = desk
                .connection
                .clone()
                .filter(|_| due.is_some_and(|at| at <= now))
            else {
                let offline =
                    ready && matches!(desk.outcome, Some(Outcome::Later { offline: true, .. }));
                let nap = due.map_or(REST, |at| (at - now).min(if offline { LOOK } else { NAP }));
                let version = desk.version;
                if offline {
                    drop(desk);
                    let before = std::mem::replace(&mut routes, sync::routes());
                    let back =
                        routes != before && routes.as_ref().is_some_and(|now| !now.is_empty());
                    desk = lock(&self.desk);
                    if back {
                        desk.schedule.network(uptime());
                        drop(desk);
                        self.report(None);
                        continue;
                    }
                }
                if desk.version == version && !desk.closing {
                    let _ = self.wake.wait_timeout(desk, Duration::from_millis(nap));
                }
                continue;
            };
            let generation = desk.generation;
            if desk.schedule.only_for_changes(now) {
                // What was changed may have been sent already, with an exchange that was running.
                desk.schedule.nothing_to_send();
                drop(desk);
                let waiting = self.shelf.with(|store| Ok(store.counts()?.waiting));
                if waiting.is_ok_and(|waiting| waiting == 0) {
                    continue;
                }
                desk = lock(&self.desk);
            }
            if desk.generation != generation || desk.closing {
                continue;
            }
            desk.schedule.begin(now);
            desk.running = true;
            drop(desk);
            self.report(None);
            let exchange = sync::run(
                &self.shelf,
                &connection,
                &Watch {
                    deadline: None,
                    current: &|| lock(&self.desk).generation == generation,
                    closing: &|| lock(&self.desk).closing,
                },
            );
            let mut desk = lock(&self.desk);
            desk.running = false;
            if desk.generation == generation {
                desk.schedule.finished(&exchange.outcome, uptime());
                desk.outcome = Some(exchange.outcome);
            }
            if matches!(desk.outcome, Some(Outcome::Later { offline: true, .. })) {
                routes = sync::routes();
            }
            drop(desk);
            if exchange.changed {
                let moved: Map<String, Value> = exchange
                    .moved
                    .into_iter()
                    .map(|(old, new)| (old, new.into()))
                    .collect();
                self.say(json!({"type": "vocab_changed", "moved": moved}));
            }
            self.report(None);
            self.remind();
        }
        self.last_exchange();
    }

    /// One short try to send what was saved just before Ranslator quits.
    fn last_exchange(&self) {
        let (connection, generation) = {
            let desk = lock(&self.desk);
            let hopeful = desk.enabled && desk.schedule.hopeful(uptime());
            (desk.connection.clone().filter(|_| hopeful), desk.generation)
        };
        let Some(connection) = connection else { return };
        let waiting = self.shelf.look(|store| Ok(store.counts()?.waiting));
        if !matches!(waiting, Ok(Some(1..))) {
            return;
        }
        sync::run(
            &self.shelf,
            &connection,
            &Watch {
                deadline: Some(Instant::now() + LAST),
                current: &|| lock(&self.desk).generation == generation,
                closing: &|| false,
            },
        );
    }
}

/// Leaves out the sentence when the owner does not want to keep it. Its title goes with it: the
/// two are one thing.
fn allowed(mut details: Details, asked: &Asked) -> Details {
    if !asked.save_context {
        details.context = None;
        details.title = None;
    }
    details
}

/// The answer to every message about one word.
fn word_message(id: &Value, word: Option<&Word>, asked: &str, term: &str) -> Value {
    let saved = word.filter(|word| !word.removed());
    let text = |field: Option<&Option<String>>| field.cloned().flatten().unwrap_or_default();
    json!({
        "type": "vocab_word", "id": id, "saved": saved.is_some(),
        "word_id": word.map_or(asked, |word| &word.id),
        "term": word.map_or(term, |word| &word.term),
        "translation": text(saved.map(|word| &word.translation)),
        "known": saved.is_some_and(|word| word.known),
        "saved_at": saved.map_or_else(String::new, |word| iso(word.created_at)),
        "source_app": saved.map_or("", |word| &word.source_app),
    })
}

#[cfg(all(test, ranslator_ultimate))]
mod tests {
    use super::*;
    use crate::vocab::{
        describe,
        fake::{Fault, Model, Server},
    };
    use std::collections::HashMap;

    const KEY: &str = "study_a-key-nobody-may-see";
    const SENTENCE: &str = "A quokka nobody may read about.";

    /// Ranslator with its folder and a server on this computer.
    struct Room {
        folder: tempfile::TempDir,
        server: Server,
        said: Arc<Mutex<Vec<Value>>>,
        variables: Arc<Mutex<HashMap<String, String>>>,
        service: Option<Arc<Service>>,
        soon: u64,
        save_context: bool,
        asked: std::cell::Cell<i64>,
    }
    impl Room {
        fn new() -> Self {
            let server = Server::start(KEY);
            server.model(|model| model.now = word::now());
            Self {
                folder: tempfile::tempdir().unwrap(),
                server,
                said: Arc::default(),
                variables: Arc::default(),
                service: None,
                soon: 20,
                save_context: true,
                asked: 0.into(),
            }
        }
        /// Running, without a server.
        fn alone() -> Self {
            let mut room = Self::new();
            room.start();
            room
        }
        /// Running, with a connection that was made on another day.
        fn connected() -> Self {
            let mut room = Self::new();
            room.key().write(&room.server.lines()).unwrap();
            room.start();
            room.state("connected", |state| state["last_sync"] != "");
            room
        }
        fn database(&self) -> PathBuf {
            self.folder.path().join("data/vocabulary.sqlite")
        }
        fn key(&self) -> KeyFile {
            KeyFile::at(self.folder.path().join("config/vocabulary-key"))
        }
        fn emitter(&self) -> Emitter {
            let said = self.said.clone();
            Arc::new(move |message| lock(&said).push(message))
        }
        fn variables(&self) -> Variables {
            let variables = self.variables.clone();
            Arc::new(move |name| lock(&variables).get(name).cloned())
        }
        fn start(&mut self) {
            self.start_with(true);
        }
        fn start_with(&mut self, enabled: bool) {
            assert!(self.service.is_none());
            let setup = Setup {
                database: self.database(),
                key: self.key(),
                variables: self.variables(),
                transcribe: Arc::new(|_, text, language| {
                    (language != "uk").then(|| format!("/{text} {language}/"))
                }),
                soon: self.soon,
            };
            self.service = Some(Service::start(setup, enabled, self.emitter()));
        }
        fn stop(&mut self) -> Duration {
            let start = Instant::now();
            self.service.take().unwrap().stop();
            start.elapsed()
        }
        fn service(&self) -> &Arc<Service> {
            self.service.as_ref().unwrap()
        }
        fn send(&self, message: Value) {
            let asked = Asked {
                emit: self.emitter(),
                save_context: self.save_context,
                pronunciation: pronounce::Options::default(),
            };
            assert!(self.service().take(&message, asked));
        }
        /// The answer to a message about a word.
        fn ask(&self, mut message: Value) -> Value {
            let id = self.asked.get() + 1;
            self.asked.set(id);
            message["id"] = id.into();
            self.send(message);
            self.heard("an answer", |said| said["id"] == id)
        }
        fn save(&self, term: &str, more: Value) -> Value {
            let mut word = json!({"term": term, "source": "en", "target": "uk"});
            for (name, value) in more.as_object().unwrap() {
                word[name] = value.clone();
            }
            let answer = self.ask(json!({"type": "vocab_save", "word": word}));
            assert_eq!(
                (&answer["type"], &answer["saved"]),
                (&json!("vocab_word"), &json!(true))
            );
            answer
        }
        /// The first message like this, waiting for it if necessary.
        fn heard(&self, what: &str, like: impl Fn(&Value) -> bool) -> Value {
            let mut found = None;
            self.until(what, |room| {
                found = lock(&room.said).iter().find(|said| like(said)).cloned();
                found.is_some()
            });
            found.unwrap()
        }
        /// Waits until the newest state is like this.
        fn state(&self, what: &str, like: impl Fn(&Value) -> bool) -> Value {
            let mut last = Value::Null;
            self.until(what, |room| {
                let said = lock(&room.said);
                let state = said.iter().rfind(|said| said["type"] == "vocab_connection");
                last = state.cloned().unwrap_or_default();
                state.is_some_and(&like)
            });
            last
        }
        fn until(&self, what: &str, mut done: impl FnMut(&Self) -> bool) {
            let start = Instant::now();
            while !done(self) {
                if start.elapsed() > Duration::from_secs(20) {
                    let said = lock(&self.said);
                    let last: Vec<String> =
                        said.iter().rev().take(5).map(Value::to_string).collect();
                    panic!("still waiting: {what}\n{}", last.join("\n"));
                }
                thread::sleep(Duration::from_millis(3));
            }
        }
        fn connect(&self, text: &str) {
            lock(&self.said).clear();
            self.send(json!({"type": "vocab_connect", "text": text}));
        }
        fn there(&self) -> usize {
            self.server.model(|model| model.live().len())
        }
        fn see<R>(&self, look: impl FnOnce(&mut Model) -> R) -> R {
            self.server.model(look)
        }
    }
    impl Drop for Room {
        fn drop(&mut self) {
            if let Some(service) = self.service.take() {
                self.server.always(None);
                service.stop();
            }
        }
    }

    #[test]
    fn a_press_is_answered_at_once_and_arrives_on_its_own() {
        let room = Room::connected();
        let answer = room.save(
            " word, ",
            json!({"translation": "слово", "context": "A word is enough.", "title": "A book"}),
        );
        for (name, value) in [
            ("term", json!("word")),
            ("translation", json!("слово")),
            ("known", json!(false)),
            ("source_app", json!("ranslator")),
            ("press", answer["word_id"].clone()),
        ] {
            assert_eq!(answer[name], value, "{name}");
        }
        assert!(word::instant(answer["saved_at"].as_str().unwrap()).is_some());
        room.until("the word is there", |room| room.there() == 1);
        room.until("its sounds are there", |room| {
            room.see(|model| model.field("word", "ipa") == "word en")
        });
        room.see(|model| {
            assert_eq!(*model.word("word").0, answer["word_id"]);
            assert_eq!(model.field("word", "context_sentence"), "A word is enough.");
            assert_eq!(model.field("word", "source_title"), "A book");
            assert_eq!(model.field("word", "ipa_made"), true);
        });
        let state = room.state("everything is sent", |state| {
            state["state"] == "idle" && state["waiting"] == 0 && state["words"] == 1
        });
        assert_eq!(state["connected"], true);
        assert_eq!(state["address"], room.server.address);
        assert_eq!(state["refused"], 0);
        assert!(state["next_try_seconds"].is_null() && state["text"] == "");
        assert!(word::instant(state["last_sync"].as_str().unwrap()).is_some());
        // The interface is asked to look again when an exchange changed something.
        let known = room.ask(json!({"type": "vocab_find", "term": "Word", "source": "en-GB"}));
        assert_eq!(known["word_id"], answer["word_id"]);
        assert!(known["saved"] == true && known["press"].is_null());
        let unknown = room.ask(json!({"type": "vocab_find", "term": "Word", "source": "de"}));
        assert_eq!(
            (&unknown["saved"], &unknown["word_id"], &unknown["term"]),
            (&json!(false), &json!(""), &json!("Word"))
        );
    }

    #[test]
    fn every_message_about_a_word_is_answered() {
        let room = Room::alone();
        let saved = room.save("word", json!({}));
        let id = &saved["word_id"];
        let edited = room.ask(json!({"type": "vocab_edit", "word_id": id,
            "changes": {"known": true, "translation": "слово"}, "fill": {"translation": "вираз",
                "part_of_speech": "Noun", "context": "In a word."}}));
        assert_eq!(
            (&edited["known"], &edited["translation"]),
            (&json!(true), &json!("слово"))
        );
        let again = room.ask(json!({"type": "vocab_again", "word_id": id, "context": "Word!"}));
        assert_eq!(
            (&again["known"], &again["saved"]),
            (&json!(false), &json!(true))
        );
        assert!(again["press"].is_string() && again["press"] != *id);
        // Taking back the press leaves the word, removing the word does not.
        let left = room.ask(json!({"type": "vocab_remove", "word_id": again["press"]}));
        assert_eq!((&left["saved"], &left["word_id"]), (&json!(true), id));
        let gone = room.ask(json!({"type": "vocab_remove", "word_id": id}));
        assert_eq!((&gone["saved"], &gone["word_id"]), (&json!(false), id));
        assert_eq!(
            (&gone["translation"], &gone["saved_at"]),
            (&json!(""), &json!(""))
        );
        let back = room.ask(json!({"type": "vocab_restore", "word_id": id}));
        assert_eq!(
            (&back["saved"], &back["translation"]),
            (&json!(true), &json!("слово"))
        );
        for kind in ["vocab_edit", "vocab_again", "vocab_remove", "vocab_restore"] {
            let nobody = room.ask(json!({"type": kind, "word_id": "nobody"}));
            assert_eq!(
                (&nobody["type"], &nobody["saved"]),
                (&json!("vocab_word"), &json!(false))
            );
        }
        for (term, text) in [
            ("...", "no word"),
            ("", "no word"),
            (&"a".repeat(201), "too long"),
        ] {
            let error = room.ask(json!({"type": "vocab_save", "word": {"term": term}}));
            assert_eq!(error["type"], "vocab_error");
            assert!(error["text"].as_str().unwrap().contains(text));
        }
        let error = room.ask(json!({"type": "vocab_save"}));
        assert_eq!(error["type"], "vocab_error");
        // Without a server the word stays on this computer.
        let state = room.state("one word", |state| state["words"] == 1);
        assert_eq!(
            (&state["state"], &state["connected"]),
            (&json!("off"), &json!(false))
        );
        assert_eq!(room.server.count(), 0);
    }

    #[test]
    fn nothing_is_created_before_something_is_saved() {
        let mut room = Room::alone();
        assert_eq!(
            room.ask(json!({"type": "vocab_find", "term": "word"}))["saved"],
            false
        );
        room.send(json!({"type": "vocab_status"}));
        room.send(json!({"type": "vocab_disconnect"}));
        room.state("the state", |state| state["words"] == 0);
        room.stop();
        assert!(!room.database().exists());
        assert!(!room.folder.path().join("config").exists());
        let nothing = describe(&room.key(), &*room.variables(), &room.database());
        assert_eq!(
            (&nothing["connected"], &nothing["words"]),
            (&json!(false), &json!(0))
        );
        assert_eq!(std::fs::read_dir(room.folder.path()).unwrap().count(), 0);
    }

    #[test]
    fn connecting_checks_the_key_and_sends_what_was_saved_before() {
        let room = Room::alone();
        room.see(|model| model.expires_at = Some("2099-03-25T22:05:00.000Z".into()));
        room.save("one", json!({}));
        room.save("two", json!({}));
        // However the lines were copied.
        room.connect(&format!(
            "export {}",
            room.server.lines().replace('\n', " export ")
        ));
        let trying = room.heard("it is tried", |said| said["checking"] == true);
        assert_eq!(trying["connected"], false);
        let state = room.state("connected", |state| {
            state["waiting"] == 0 && state["state"] == "idle"
        });
        assert_eq!(
            (&state["connected"], &state["checking"]),
            (&json!(true), &json!(false))
        );
        assert_eq!(state["key_label"], "Ranslator on the PC");
        assert_eq!(state["key_expires_at"], "2099-03-25T22:05:00.000Z");
        assert!(state.get("failed").is_none());
        assert_eq!(room.there(), 2);
        let kept = room.key().read().unwrap().unwrap();
        assert_eq!(*kept, room.server.lines());
        assert_eq!(room.server.shared.lock().unwrap().requests[0].method, "GET");
        // For --doctor: where, how many, and nothing else.
        let seen = describe(&room.key(), &*room.variables(), &room.database());
        assert_eq!(
            seen,
            json!({"edition": "ultimate", "connected": true, "server": "127.0.0.1", "problem": null,
            "words": 2, "waiting": 0, "refused": 0})
        );
    }

    #[test]
    fn a_connection_that_does_not_work_is_explained_and_not_kept() {
        let room = Room::alone();
        room.save("word", json!({}));
        let shop = format!(
            "STUDY_VOCAB_URL={}/shop\nSTUDY_VOCAB_TOKEN={KEY}",
            room.server.address
        );
        let insecure = format!("STUDY_VOCAB_URL=http://study.example/\nSTUDY_VOCAB_TOKEN={KEY}");
        let wrong = room.server.lines().replace(KEY, "study_wrong-key");
        for (text, state, reason) in [
            ("", "error", "The key is missing"),
            ("hello", "error", "The key is missing"),
            (KEY, "error", "The address is missing"),
            (
                &shop,
                "error",
                "There is no vocabulary server at this address",
            ),
            (&insecure, "error", "not the address of a vocabulary server"),
            (&wrong, "key", "Your Study server does not accept this key"),
        ] {
            room.connect(text);
            let answer = room.state("an explanation", |state| state["failed"] == true);
            assert!(
                answer["text"].as_str().unwrap().contains(reason),
                "{answer}"
            );
            assert_eq!(
                (&answer["state"], &answer["connected"]),
                (&json!(state), &json!(false))
            );
            assert_eq!(answer["checking"], false);
            assert!(!room.key().exists());
        }
        assert_eq!(room.there(), 0);
        // A connection that works goes on when another one is refused.
        room.connect(&room.server.lines());
        room.state("connected", |state| {
            state["waiting"] == 0 && state["connected"] == true
        });
        room.connect(&wrong);
        let answer = room.state("an explanation", |state| state["failed"] == true);
        assert_eq!(
            (&answer["connected"], &answer["state"]),
            (&json!(true), &json!("idle"))
        );
        assert_eq!(*room.key().read().unwrap().unwrap(), room.server.lines());
        room.save("other", json!({}));
        room.until("the other word is there", |room| room.there() == 2);
    }

    #[test]
    fn a_good_looking_connection_is_kept_without_a_network() {
        let room = Room::alone();
        room.save("word", json!({}));
        room.server.always(Some(Fault::Lost));
        room.connect(&room.server.lines());
        let state = room.state("it waits", |state| {
            state["connected"] == true && state["state"] == "waiting"
        });
        assert!(state["text"].as_str().unwrap().contains("does not answer"));
        assert!(
            (1..=30).contains(&state["next_try_seconds"].as_i64().unwrap()),
            "{state}"
        );
        assert!(room.key().exists());
        room.server.always(None);
        room.send(json!({"type": "vocab_sync"}));
        room.state("sent", |state| {
            state["state"] == "idle" && state["waiting"] == 0
        });
        assert_eq!(room.there(), 1);
    }

    #[test]
    fn a_refused_key_waits_for_another_one_and_loses_nothing() {
        let room = Room::connected();
        room.save("one", json!({}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 1);
        room.server.shared.lock().unwrap().key = "study_the-next-key".into();
        let answer = room.save("two", json!({}));
        assert_eq!(answer["saved"], true);
        let state = room.state("the key is refused", |state| state["state"] == "key");
        assert_eq!(state["connected"], true);
        assert!(
            state["text"]
                .as_str()
                .unwrap()
                .contains("does not accept the key any more")
        );
        assert!(state["next_try_seconds"].is_null());
        let before = room.server.count();
        room.save("three", json!({}));
        room.send(json!({"type": "vocab_sync"}));
        room.ask(json!({"type": "vocab_find", "term": "three"}));
        thread::sleep(Duration::from_millis(100));
        assert_eq!(
            room.server.count(),
            before,
            "a refused key is not tried again"
        );
        // A key alone belongs to the address that is known.
        room.connect("study_the-next-key");
        let state = room.state("sent", |state| {
            state["state"] == "idle" && state["waiting"] == 0
        });
        assert_eq!(
            (&state["words"], &state["address"]),
            (&json!(3), &json!(room.server.address))
        );
        assert_eq!(room.there(), 3);
    }

    #[test]
    fn disconnecting_keeps_the_words_and_sends_nothing_more() {
        let room = Room::connected();
        room.save("word", json!({}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 1);
        room.send(json!({"type": "vocab_disconnect"}));
        let state = room.state("off", |state| state["connected"] == false);
        assert_eq!(
            (&state["state"], &state["words"]),
            (&json!("off"), &json!(1))
        );
        assert_eq!(
            (&state["address"], &state["key_label"]),
            (&json!(""), &json!(""))
        );
        assert!(state.get("failed").is_none());
        assert!(!room.key().exists());
        let before = room.server.count();
        room.save("other", json!({}));
        thread::sleep(Duration::from_millis(100));
        assert_eq!(room.server.count(), before);
        // The address is remembered, so a new key is enough.
        room.connect(KEY);
        room.state("sent", |state| {
            state["state"] == "idle" && state["waiting"] == 0
        });
        assert_eq!(room.there(), 2);
    }

    #[test]
    fn another_server_gets_every_word() {
        let room = Room::connected();
        room.save("one", json!({}));
        room.save("two", json!({}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 2);
        let other = Server::start("study_another-server");
        other.model(|model| model.now = word::now());
        room.connect(&other.lines());
        let state = room.state("sent there too", |state| {
            state["state"] == "idle" && state["waiting"] == 0 && state["address"] == other.address
        });
        assert_eq!(
            (&state["words"], &state["connected"]),
            (&json!(2), &json!(true))
        );
        assert_eq!(other.model(|model| model.live().len()), 2);
        assert_eq!(other.shared.lock().unwrap().requests[1].body["cursor"], 0);
    }

    #[test]
    fn variables_win_over_the_file() {
        let mut room = Room::new();
        room.key()
            .write("STUDY_VOCAB_URL=https://study.example\nSTUDY_VOCAB_TOKEN=study_from-the-file")
            .unwrap();
        lock(&room.variables).extend([
            ("STUDY_VOCAB_URL".to_owned(), room.server.address.clone()),
            ("STUDY_VOCAB_TOKEN".to_owned(), KEY.to_owned()),
        ]);
        room.start();
        room.save("word", json!({}));
        room.state("the word is there", |state| {
            state["state"] == "idle" && state["waiting"] == 0 && state["words"] == 1
        });
        assert_eq!(room.there(), 1);
        // Neither can be ended or replaced in the interface, and it says why.
        room.send(json!({"type": "vocab_disconnect"}));
        let answer = room.state("an explanation", |state| state["failed"] == true);
        assert_eq!(answer["connected"], true);
        assert!(
            answer["text"]
                .as_str()
                .unwrap()
                .contains("Remove them there")
        );
        let other = Server::start("study_another-server");
        room.connect(&other.lines());
        let answer = room.state("an explanation", |state| state["failed"] == true);
        assert!(answer["text"].as_str().unwrap().contains("is used instead"));
        assert_eq!(answer["address"], room.server.address);
    }

    #[test]
    fn half_a_connection_is_a_problem_that_is_named() {
        let mut room = Room::new();
        room.key()
            .write("STUDY_VOCAB_TOKEN=study_a-key-nobody-may-see")
            .unwrap();
        room.start();
        let state = room.state("the state", |state| state["text"] != "");
        assert_eq!(
            (&state["state"], &state["connected"]),
            (&json!("off"), &json!(false))
        );
        assert!(state["text"].as_str().unwrap().contains("not complete"));
        let seen = describe(&room.key(), &*room.variables(), &room.database());
        assert!(seen["problem"].as_str().unwrap().contains("not complete"));
    }

    #[test]
    fn saving_turned_off_sends_nothing_until_it_is_turned_on() {
        let mut room = Room::new();
        room.key().write(&room.server.lines()).unwrap();
        room.start_with(false);
        let state = room.state("the state", |_| true);
        assert_eq!(
            (&state["state"], &state["connected"]),
            (&json!("off"), &json!(true))
        );
        thread::sleep(Duration::from_millis(60));
        assert_eq!(room.server.count(), 0);
        room.service().configure(true, room.emitter());
        room.state("connected", |state| state["last_sync"] != "");
        assert!(room.server.count() > 0);
        // The settings were saved without a change that matters here: the same connection goes on.
        let before = room.server.count();
        room.service().configure(true, room.emitter());
        room.ask(json!({"type": "vocab_find", "term": "word"}));
        thread::sleep(Duration::from_millis(60));
        assert_eq!(room.server.count(), before);
    }

    #[test]
    fn the_last_words_are_sent_before_ranslator_ends() {
        let mut room = Room::new();
        room.key().write(&room.server.lines()).unwrap();
        room.soon = 60_000;
        room.start();
        room.save("word", json!({}));
        let took = room.stop();
        assert_eq!(room.there(), 1);
        assert!(took < Duration::from_secs(2), "{took:?}");
        // Nothing waits: nothing is asked.
        room.start();
        let before = room.server.count();
        room.ask(json!({"type": "vocab_find", "term": "word"}));
        room.stop();
        assert_eq!(room.server.count(), before);
    }

    #[test]
    fn ranslator_never_waits_long_to_end() {
        let mut room = Room::new();
        room.key().write(&room.server.lines()).unwrap();
        room.soon = 60_000;
        room.start();
        room.server.fail(Fault::Slow(Duration::from_secs(8)));
        room.save("word", json!({"translation": "слово"}));
        let took = room.stop();
        assert!(took < Duration::from_millis(3500), "{took:?}");
        // The next start sends it again, and it is there once.
        room.soon = 20;
        room.start();
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 1);
        assert_eq!(room.see(|model| model.word("word").1.times_met), 1);
        // A server that failed a moment ago is not tried again on the way out.
        room.server.always(Some(Fault::Status(503, "", "")));
        room.save("other", json!({}));
        room.state("it waits", |state| state["state"] == "waiting");
        let before = room.server.count();
        let took = room.stop();
        assert!(took < Duration::from_secs(1), "{took:?}");
        assert_eq!(room.server.count(), before);
        room.server.always(None);
    }

    #[test]
    fn the_sentence_is_only_kept_when_its_owner_wants_that() {
        let mut room = Room::connected();
        room.save_context = false;
        let more = json!({"context": SENTENCE, "title": "A diary", "translation": "квока"});
        let saved = room.save("quokka", more.clone());
        room.ask(json!({"type": "vocab_edit", "word_id": saved["word_id"], "fill": more}));
        room.ask(json!({"type": "vocab_again", "word_id": saved["word_id"], "context": SENTENCE}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 1);
        assert_eq!(
            room.see(|model| model.field("quokka", "context_sentence")),
            Value::Null
        );
        room.stop();
        assert!(!everything_on_disk(&room).contains("nobody may read"));
        let requests = &room.server.shared.lock().unwrap().requests;
        assert!(requests.iter().all(|request| {
            let body = request.body.to_string();
            !body.contains("nobody may read") && !body.contains("diary")
        }));
    }

    /// The bytes of all files in the folder, as text.
    fn everything_on_disk(room: &Room) -> String {
        let folder = room.database().parent().unwrap().to_owned();
        let mut all = String::new();
        for entry in std::fs::read_dir(folder).unwrap() {
            let bytes = std::fs::read(entry.unwrap().path()).unwrap();
            all.push_str(&String::from_utf8_lossy(&bytes));
        }
        all
    }

    #[test]
    fn a_word_saved_on_another_device_leads_the_button_to_it() {
        let room = Room::connected();
        let phone = "00000000-0000-4000-8000-000000000001";
        room.see(|model| {
            model.phone_sends(json!({
                "id": phone, "term": "word", "source_lang": "en", "target_lang": "uk",
                "translation": "слово", "source_app": "commissariat", "known": true,
                "created_at": "2026-12-20T10:00:00Z", "updated_at": "2026-12-20T10:00:00Z",
            }))
        });
        let saved = room.save("word", json!({"translation": "вираз"}));
        let changed = room.heard("the words changed", |said| {
            said["type"] == "vocab_changed" && said["moved"] != json!({})
        });
        let old = saved["word_id"].as_str().unwrap();
        assert_eq!(changed["moved"], json!({old: phone}));
        // The interface may still use the old id.
        let edited =
            room.ask(json!({"type": "vocab_edit", "word_id": old, "changes": {"known": true}}));
        assert_eq!(
            (&edited["word_id"], &edited["translation"]),
            (&json!(phone), &json!("слово"))
        );
        assert_eq!(edited["source_app"], "commissariat");
        // Undo takes back the press, and the word of the phone stays in both places.
        let left = room.ask(json!({"type": "vocab_remove", "word_id": saved["press"]}));
        assert_eq!(
            (&left["saved"], &left["word_id"]),
            (&json!(true), &json!(phone))
        );
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 1);
        assert_eq!(room.there(), 1);
        // Removing the word removes it in both.
        let gone = room.ask(json!({"type": "vocab_remove", "word_id": phone}));
        assert_eq!(gone["saved"], false);
        room.until("it is gone", |room| room.there() == 0);
        room.state("nothing is left", |state| {
            state["words"] == 0 && state["waiting"] == 0
        });
    }

    #[test]
    fn a_server_that_forgot_everything_gets_every_word_again() {
        let room = Room::connected();
        let first = room.save("first", json!({"translation": "перший"}));
        room.save("second", json!({}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 2);
        let before = room.see(|model| model.field("first", "created_at"));
        room.see(|model| model.forget_everything());
        lock(&room.said).clear();
        room.send(json!({"type": "vocab_sync"}));
        room.until("both are there", |room| room.there() == 2);
        room.state("sent", |state| {
            state["waiting"] == 0 && state["state"] == "idle"
        });
        room.see(|model| {
            assert_eq!(*model.word("first").0, first["word_id"]);
            assert_eq!(model.field("first", "created_at"), before);
            assert_eq!(model.field("first", "translation"), "перший");
        });
    }

    #[test]
    fn a_refused_word_is_counted_and_the_others_go_on() {
        let room = Room::connected();
        room.server.always(Some(Fault::Allergic("poison")));
        room.save("poison", json!({}));
        room.save("word", json!({}));
        let state = room.state("one is refused", |state| {
            state["refused"] == 1 && state["waiting"] == 0 && state["state"] == "idle"
        });
        assert_eq!(state["words"], 2);
        assert_eq!(room.there(), 1);
        assert_eq!(
            room.ask(json!({"type": "vocab_find", "term": "poison"}))["saved"],
            true
        );
    }

    #[test]
    fn a_damaged_or_newer_file_is_reported() {
        let mut room = Room::alone();
        room.save("word", json!({}));
        room.stop();
        lock(&room.said).clear();
        std::fs::write(
            room.database(),
            "this is no database at all, not even a bit",
        )
        .unwrap();
        room.start();
        let state = room.state("the damage", |state| state["notice"] != "");
        assert!(
            state["notice"]
                .as_str()
                .unwrap()
                .contains("was damaged and is kept as vocabulary-damaged-")
        );
        room.save("word", json!({}));
        // Damage that is only found while Ranslator runs costs no press either.
        room.stop();
        let newer = rusqlite::Connection::open(room.database()).unwrap();
        newer.pragma_update(None, "user_version", 99).unwrap();
        drop(newer);
        lock(&room.said).clear();
        room.start();
        let state = room.state("the version", |state| state["text"] != "");
        assert_eq!(state["state"], "error");
        assert!(
            state["text"]
                .as_str()
                .unwrap()
                .contains("newer version of Ranslator")
        );
        let error = room.ask(json!({"type": "vocab_save", "word": {"term": "other"}}));
        assert_eq!(error["type"], "vocab_error");
        assert!(
            error["text"]
                .as_str()
                .unwrap()
                .contains("newer version of Ranslator")
        );
    }

    #[test]
    fn a_file_that_was_deleted_while_ranslator_runs_is_made_again() {
        let room = Room::alone();
        room.save("one", json!({}));
        let folder = room.database().parent().unwrap().to_owned();
        std::fs::remove_dir_all(&folder).unwrap();
        room.save("two", json!({}));
        let state = room.state("one word", |state| state["words"] == 1);
        assert_eq!(state["notice"], "");
        let seen = describe(&room.key(), &*room.variables(), &room.database());
        assert_eq!(seen["words"], 1);
    }

    #[test]
    fn the_end_of_a_key_is_announced_once_a_day() {
        let mut room = Room::new();
        let ends = word::now() + 10 * 86_400_000 + 3_600_000;
        room.see(|model| model.expires_at = Some(iso(ends)));
        room.key().write(&room.server.lines()).unwrap();
        room.start();
        let told = room.heard("the end of the key", |said| {
            said["type"] == "vocab_key_ends"
        });
        assert_eq!(
            (&told["days"], &told["key_expires_at"]),
            (&json!(10), &json!(iso(ends)))
        );
        room.save("word", json!({}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 1);
        room.stop();
        room.start();
        room.save("other", json!({}));
        room.state("sent", |state| state["waiting"] == 0 && state["words"] == 2);
        let count = |room: &Room| {
            let said = lock(&room.said);
            said.iter()
                .filter(|said| said["type"] == "vocab_key_ends")
                .count()
        };
        assert_eq!(count(&room), 1);
        // A day later.
        let earlier = iso(word::now() - 21 * 3_600_000);
        room.service()
            .shelf
            .with(|store| store.set_note("key_reminded", Some(&earlier)))
            .unwrap();
        room.save("third", json!({}));
        room.until("told again", |room| count(room) == 2);
        // One that never ends, or not for a long time, is not mentioned.
        room.see(|model| model.expires_at = None);
        room.service()
            .shelf
            .with(|store| store.set_note("key_reminded", None))
            .unwrap();
        room.save("fourth", json!({}));
        room.state("no end", |state| {
            state["key_expires_at"] == "" && state["waiting"] == 0
        });
        assert_eq!(count(&room), 2);
    }

    #[test]
    fn a_mistake_in_one_message_costs_no_other() {
        let room = Room::alone();
        assert!(room.service().queue(|_| panic!("a mistake")));
        room.save("word", json!({}));
        // Also while something was locked.
        assert!(room.service().queue(|service| {
            let _shelf = lock(&service.shelf.open);
            let _desk = lock(&service.desk);
            panic!("a mistake");
        }));
        room.save("other", json!({}));
        room.state("two words", |state| state["words"] == 2);
        // Messages that nobody has heard of are left alone.
        room.send(json!({"type": "vocab_from_the_future"}));
        room.send(json!({}));
        room.save("third", json!({}));
    }

    /// Goes through everything that works and everything that fails. Used twice: here to search
    /// the messages, and in a process of its own to search what is printed.
    fn whole_life() -> Room {
        let mut room = Room::alone();
        room.see(|model| model.expires_at = Some(iso(word::now() + 5 * 86_400_000)));
        let secret = json!({"translation": "квока", "context": SENTENCE});
        let lines = room.server.lines();
        for text in [
            KEY.to_owned(),
            lines.replace("STUDY_VOCAB_URL=http", "STUDY_VOCAB_URL=ftp"),
            lines.replace("/api/vocab/sync", &format!("/{KEY}?{KEY}")),
            lines.replace("//", &format!("//{KEY}@")),
            lines.replace(KEY, &format!("{KEY}\u{7f}ї")),
            lines.replace(KEY, &format!("{KEY}-but-wrong")),
        ] {
            room.connect(&text);
            room.state("an explanation", |state| state["failed"] == true);
        }
        room.connect(&lines);
        room.state("connected", |state| {
            state["connected"] == true && state["last_sync"] != ""
        });
        room.save("quokka", secret.clone());
        // A server that repeats everything it hears.
        let gossip =
            r#"{"error":"study_a-key-nobody-may-see quokka A quokka nobody may read about."}"#;
        for status in [200, 400, 413, 429, 500, 404, 301] {
            lock(&room.said).clear();
            room.server.always(Some(Fault::Status(status, "", gossip)));
            room.save("quokka", secret.clone());
            room.ask(
                json!({"type": "vocab_save", "word": {"term": "quokka", "source": "en",
                "context": SENTENCE}}),
            );
            room.send(json!({"type": "vocab_sync"}));
            room.state("a failure", |state| {
                state["text"] != "" && state["state"] != "syncing"
            });
            room.connect(&lines);
            room.state("an answer", |state| {
                state["checking"] == false && state["state"] != "syncing"
            });
        }
        room.server.always(Some(Fault::Lost));
        room.connect(&lines);
        room.state("it waits", |state| state["state"] == "waiting");
        room.server.shared.lock().unwrap().key = "study_the-next-key".into();
        room.server.always(None);
        room.send(json!({"type": "vocab_sync"}));
        room.state("refused", |state| state["state"] == "key");
        room.stop();
        // Files that cannot be read.
        std::fs::remove_file(room.key().path()).unwrap();
        std::fs::create_dir(room.key().path()).unwrap();
        room.start();
        room.state("a problem", |state| state["text"] != "");
        room.connect(&lines);
        room.state("an explanation", |state| state["failed"] == true);
        room
    }
    const PRINTED: &str = "RANSLATOR_TEST_PRINTED";

    #[test]
    fn neither_the_key_nor_a_word_is_in_any_message_or_file_it_does_not_belong_to() {
        let mut room = Room::new();
        // Everything that is said, also what the scenario throws away in between.
        let all: Arc<Mutex<Vec<String>>> = Arc::default();
        {
            let life = whole_life();
            lock(&all).extend(lock(&life.said).iter().map(Value::to_string));
            room.folder = tempfile::tempdir().unwrap();
            assert!(!everything_on_disk(&life).contains("nobody-may-see"));
            let seen = describe(&life.key(), &*life.variables(), &life.database()).to_string();
            assert!(!seen.contains("nobody-may-see") && !seen.contains("quokka"));
        }
        for said in lock(&all).iter() {
            assert!(!said.contains("nobody-may-see"), "{said}");
        }
    }

    #[test]
    fn nothing_secret_is_printed() {
        if std::env::var_os(PRINTED).is_some() {
            // The process that is started below.
            whole_life();
            println!("the end of a whole life");
            return;
        }
        let name = "vocab::service::tests::nothing_secret_is_printed";
        let output = std::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", name, "--nocapture", "--test-threads=1"])
            .env(PRINTED, "1")
            .env("RUST_BACKTRACE", "full")
            .env("RUST_LOG", "trace")
            .output()
            .unwrap();
        let printed = [output.stdout, output.stderr].map(|text| String::from_utf8(text).unwrap());
        let printed = printed.join("\n");
        assert!(printed.contains("the end of a whole life"), "{printed}");
        for secret in ["nobody-may-see", "quokka", "nobody may read", "квока"] {
            assert!(!printed.contains(secret), "{secret} was printed");
        }
    }
}

#[cfg(all(test, not(ranslator_ultimate)))]
mod standard_tests {
    use super::*;

    #[test]
    fn standard_saves_locally_and_never_connects_to_cloud() {
        let dir = tempfile::tempdir().unwrap();
        let db = dir.path().join("vocabulary.sqlite");
        let key_path = dir.path().join("vocabulary-key");
        let said: Arc<Mutex<Vec<Value>>> = Arc::default();
        let emit: Emitter = {
            let said = said.clone();
            Arc::new(move |value| lock(&said).push(value))
        };
        let service = Service::start(
            Setup {
                database: db.clone(),
                transcribe: Arc::new(|_, _, _| None),
            },
            true,
            emit.clone(),
        );
        let asked = || Asked {
            emit: emit.clone(),
            save_context: true,
            pronunciation: pronounce::Options::default(),
        };
        // Cloud actions immediately emit a disconnected state without touching disk or network.
        for message in [
            json!({"type": "vocab_connect", "text": "STUDY_VOCAB_URL=https://example.invalid/api/vocab/sync\nSTUDY_VOCAB_TOKEN=study_ignored"}),
            json!({"type": "vocab_sync"}),
            json!({"type": "vocab_disconnect"}),
        ] {
            assert!(service.take(&message, asked()));
        }
        assert!(!key_path.exists());
        assert!(!db.exists());
        {
            let messages = lock(&said);
            assert_eq!(messages.len(), 3);
            for m in messages.iter() {
                assert_eq!(m["type"], "vocab_connection");
                assert_eq!(m["connected"], false);
                assert_eq!(m["address"], "");
                assert_eq!(m["state"], "off");
            }
            drop(messages);
        }
        // Only the local worker thread exists — never a cloud sync thread.
        assert_eq!(lock(&service.ends).len(), 1);
        // Local save and find work end to end.
        assert!(service.take(
            &json!({"type": "vocab_save", "id": 1, "word": {"term": "ubiquitous", "source": "en", "target": "ru", "translation": "вездесущий"}}),
            asked(),
        ));
        assert!(service.take(
            &json!({"type": "vocab_find", "id": 2, "term": "ubiquitous", "source": "en", "target": "ru"}),
            asked(),
        ));
        assert!(service.take(&json!({"type": "vocab_status"}), asked()));
        service.stop();
        let messages = lock(&said);
        let saved = messages.iter().find(|m| m["id"] == 1).unwrap();
        assert_eq!(saved["type"], "vocab_word");
        assert_eq!(saved["saved"], true);
        let found = messages.iter().find(|m| m["id"] == 2).unwrap();
        assert_eq!(found["type"], "vocab_word");
        assert_eq!(found["saved"], true);
        assert_eq!(found["translation"], "вездесущий");
        let status = messages
            .iter()
            .rfind(|m| m["type"] == "vocab_connection")
            .unwrap();
        assert_eq!(status["connected"], false);
        assert_eq!(status["state"], "off");
        assert_eq!(status["words"], 1);
        assert!(!key_path.exists());
    }
}
