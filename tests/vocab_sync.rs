//! Saving words and bringing them to the vocabulary server, the way their owner lives through it:
//! `ranslator::vocab` from the outside, with the calls the application's controller makes
//! (`activate`, `handle`, `stop`), against the server in `fixtures/vocab/server.rs`.
//!
//! Written from the vocabulary sync contract and the messages described in `src/vocab/mod.rs`,
//! not from the module's code. The first tests check the server itself.
//!
//! Every run of the application is a process of its own: the module keeps one connection and one
//! background task for a process, and only a process can be killed. Home, settings, data, cache
//! and temporary files are private to each test, there is no session bus and no program to find,
//! and nothing but 127.0.0.1 is contacted.
#![cfg(all(unix, ranslator_ultimate))]

#[path = "fixtures/vocab/server.rs"]
mod server;

use ranslator::{
    config::Config,
    modes::{Context, Emitter},
    vocab,
};
use serde_json::{Value, json};
use server::{KEY, KEY_LABEL, PATIENCE, Server, Trouble, now, read_stamp, stamp, uuid};
use std::{
    cell::{Cell, RefCell},
    collections::BTreeSet,
    fs,
    io::{BufRead, BufReader, Write},
    os::unix::fs::PermissionsExt,
    path::{Path, PathBuf},
    process::{Child, ChildStdin, Command, Stdio},
    sync::{Arc, Condvar, Mutex, PoisonError},
    time::{Duration, Instant},
};

const SECOND_KEY: &str = "study_fixture-key-two";
/// Part of every key in these tests.
const SECRET: &str = "fixture-key";
const MINUTE_MS: i64 = 60 * 1000;

/// Set for a process that is a run of the application and not a test run.
const RUN: &str = "RANSLATOR_TEST_RUN";
/// Stands before every message of such a process: the test harness writes to the same output.
const MARK: &str = "\u{1}";

/// One run of the application, as far as saved words are concerned. The other tests start it as a
/// process of its own and tell it what the interface and the controller would.
#[test]
#[ignore = "a run of the application, started by the other tests"]
fn application() {
    if std::env::var_os(RUN).is_none() {
        return;
    }
    let emit: Emitter = Arc::new(|message: Value| println!("\n{MARK}{message}"));
    let mut config = Config::load().unwrap();
    for line in std::io::stdin().lines() {
        let message: Value = serde_json::from_str(&line.unwrap()).unwrap();
        match message["type"].as_str().unwrap() {
            "activate" => {
                // The controller installs the settings before dispatching subsequent requests.
                config.vocabulary = serde_json::from_value(message["options"].clone()).unwrap();
                vocab::activate(&config.vocabulary, emit.clone());
            }
            "doctor" => emit(json!({"type": "doctor", "doctor": vocab::doctor()})),
            "stop" => {
                vocab::stop();
                emit(json!({"type": "stopped"}));
                return;
            }
            _ => {
                let context = Context {
                    config: &config,
                    resolved: &config,
                    emit: emit.clone(),
                };
                vocab::handle(&context, &message);
            }
        }
    }
}

/// A computer of the owner: what stays there when the application ends.
struct Computer {
    root: tempfile::TempDir,
    environment: Vec<(&'static str, String)>,
    runs: Cell<usize>,
    /// Everything the application has told its interface, in all runs.
    told: Arc<Mutex<Vec<String>>>,
}
impl Computer {
    fn new() -> Self {
        let root = tempfile::tempdir().unwrap();
        for directory in [
            "home", "config", "data", "cache", "state", "tmp", "log", "bin",
        ] {
            fs::create_dir(root.path().join(directory)).unwrap();
        }
        let runtime = root.path().join("runtime");
        fs::create_dir(&runtime).unwrap();
        fs::set_permissions(&runtime, fs::Permissions::from_mode(0o700)).unwrap();
        Self {
            root,
            environment: vec![],
            runs: Cell::new(0),
            told: Arc::default(),
        }
    }
    fn path(&self, name: &str) -> PathBuf {
        self.root.path().join(name)
    }
    fn key_file(&self) -> PathBuf {
        self.path("config/ranslator").join(vocab::CONNECTION_FILE)
    }
    fn process(&self) -> App {
        self.runs.set(self.runs.get() + 1);
        let log = self.path(&format!("log/{}.txt", self.runs.get()));
        let mut command = Command::new(std::env::current_exe().unwrap());
        command
            .args(["application", "--exact", "--ignored", "--nocapture"])
            .env_clear()
            .env(RUN, "1")
            .env("PATH", self.path("bin"))
            .env("LANG", "C.UTF-8")
            .env("HOME", self.path("home"))
            .env("TMPDIR", self.path("tmp"))
            .env("XDG_CONFIG_HOME", self.path("config"))
            .env("XDG_DATA_HOME", self.path("data"))
            .env("XDG_CACHE_HOME", self.path("cache"))
            .env("XDG_STATE_HOME", self.path("state"))
            .env("XDG_RUNTIME_DIR", self.path("runtime"))
            .env(
                "DBUS_SESSION_BUS_ADDRESS",
                format!("unix:path={}", self.path("runtime/no-bus").display()),
            )
            .envs(self.environment.iter().cloned())
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(fs::File::create(log).unwrap());
        // Builds against a Qt outside the default library path need the caller's.
        if let Some(libraries) = std::env::var_os("LD_LIBRARY_PATH") {
            command.env("LD_LIBRARY_PATH", libraries);
        }
        let mut process = command.spawn().unwrap();
        let output = BufReader::new(process.stdout.take().unwrap());
        let heard: Arc<Heard> = Arc::default();
        let (ears, told) = (heard.clone(), self.told.clone());
        std::thread::spawn(move || {
            for line in output.lines().map_while(Result::ok) {
                let Some((_, message)) = line.split_once(MARK) else {
                    continue;
                };
                told.lock().unwrap().push(message.to_owned());
                ears.add(serde_json::from_str(message).unwrap());
            }
        });
        App {
            orders: RefCell::new(process.stdin.take()),
            process,
            heard,
            asked: Cell::new(0),
        }
    }
    /// Starts the application.
    fn start(&self) -> App {
        self.start_with(json!({}))
    }
    fn start_with(&self, options: Value) -> App {
        let app = self.process();
        app.tell(json!({"type": "activate", "options": options}));
        app
    }
    /// Starts the application and connects it to the server. Afterwards everything that belongs
    /// to connecting is over: the first sync, and the question whether the key is good.
    fn connected(&self, server: &Server) -> App {
        let app = self.start();
        app.connect(&server.connection(KEY));
        app.connection("the first sync is done", |connection| {
            // Empty as long as there was none.
            connection["state"] == "idle"
                && connection["last_sync"] != ""
                && connection["key_label"] == KEY_LABEL
        });
        app
    }
    /// `ranslator --doctor`, which runs beside the application.
    fn doctor(&self) -> Value {
        let run = self.process();
        run.tell(json!({"type": "doctor"}));
        run.until("--doctor answers", |heard| {
            heard.iter().find(|m| m["type"] == "doctor").cloned()
        })["doctor"]
            .clone()
    }
    fn files(&self) -> Vec<PathBuf> {
        fn walk(directory: &Path, files: &mut Vec<PathBuf>) {
            for entry in fs::read_dir(directory).unwrap().flatten() {
                let path = entry.path();
                if path.is_dir() {
                    walk(&path, files);
                } else if path.is_file() {
                    files.push(path);
                }
            }
        }
        let mut files = vec![];
        walk(self.root.path(), &mut files);
        files
    }
    /// The files that hold `text`, whatever their format.
    fn files_with(&self, text: &str) -> Vec<PathBuf> {
        let mut files = self.files();
        files.retain(|file| {
            // A file of a run that goes on may disappear in between (SQLite's journal).
            let contents = fs::read(file).unwrap_or_default();
            contents
                .windows(text.len())
                .any(|part| part == text.as_bytes())
        });
        files
    }
    /// The key lies in its own file and nowhere else, and only the owner reads what was saved.
    fn keeps_its_secrets(&self) {
        let key_file = self.key_file();
        for file in self.files_with(SECRET) {
            assert_eq!(file, key_file, "The key is in another file");
        }
        for file in self.files() {
            let mode = fs::metadata(&file).map_or(0, |data| data.permissions().mode() & 0o777);
            if file == key_file {
                assert_eq!(mode, 0o600, "{}", file.display());
            } else if file.starts_with(self.path("data")) {
                assert_eq!(mode & 0o077, 0, "Others can read {}", file.display());
            }
        }
        for message in self.told.lock().unwrap().iter() {
            assert!(!message.contains(SECRET), "The key is in a message");
        }
    }
}

#[derive(Default)]
struct Heard {
    messages: Mutex<Vec<Value>>,
    added: Condvar,
}
impl Heard {
    fn add(&self, message: Value) {
        self.messages.lock().unwrap().push(message);
        self.added.notify_all();
    }
}

/// A run of the application.
struct App {
    process: Child,
    orders: RefCell<Option<ChildStdin>>,
    heard: Arc<Heard>,
    asked: Cell<u64>,
}
impl App {
    fn tell(&self, message: Value) {
        let mut orders = self.orders.borrow_mut();
        writeln!(orders.as_mut().unwrap(), "{message}").unwrap();
    }
    /// Waits until the messages of this run are as `test` wants them.
    fn until<T>(&self, what: &str, test: impl Fn(&[Value]) -> Option<T>) -> T {
        let deadline = Instant::now() + PATIENCE;
        let mut messages = self.heard.messages.lock().unwrap();
        loop {
            if let Some(found) = test(&messages) {
                return found;
            }
            let left = deadline.saturating_duration_since(Instant::now());
            let last = &messages[messages.len().saturating_sub(12)..];
            assert!(!left.is_zero(), "In vain: {what}. Heard last: {last:#?}");
            let waited = self.heard.added.wait_timeout(messages, left);
            messages = waited.unwrap_or_else(PoisonError::into_inner).0;
        }
    }
    /// Sends a message as a word row does: with a number that comes back with the answer.
    fn ask(&self, message: Value) -> Value {
        let id = self.send(message);
        self.answer(id)
    }
    fn send(&self, mut message: Value) -> u64 {
        let id = self.asked.get() + 1;
        self.asked.set(id);
        message["id"] = json!(id);
        self.tell(message);
        id
    }
    fn answer(&self, id: u64) -> Value {
        self.until("an answer to a row", |heard| {
            heard.iter().find(|message| message["id"] == id).cloned()
        })
    }
    /// Asks for something that must leave the word saved. Returns the answer.
    fn ask_saved(&self, message: Value) -> Value {
        let answer = self.ask(message);
        assert_eq!(answer["type"], "vocab_word", "{answer}");
        assert_eq!(answer["saved"], true, "{answer}");
        answer
    }
    /// Presses Save. Returns the word's id.
    fn save(&self, word: Value) -> String {
        let answer = self.ask_saved(json!({"type": "vocab_save", "word": word}));
        answer["word_id"].as_str().unwrap().to_owned()
    }
    fn translate_as(&self, id: &str, translation: &str) -> Value {
        self.ask_saved(json!({
            "type": "vocab_edit", "word_id": id, "changes": {"translation": translation},
        }))
    }
    /// What the word row shows for a term that was just selected.
    fn find(&self, term: &str) -> Value {
        let answer =
            self.ask(json!({"type": "vocab_find", "term": term, "source": "en", "target": "uk"}));
        assert_eq!(answer["type"], "vocab_word", "{answer}");
        answer
    }
    /// Asks the server for news until the row for `term` shows them.
    fn until_found(&self, term: &str, what: &str, test: impl Fn(&Value) -> bool) -> Value {
        let deadline = Instant::now() + PATIENCE;
        loop {
            self.sync();
            for _ in 0..40 {
                let found = self.find(term);
                if test(&found) {
                    return found;
                }
                assert!(Instant::now() < deadline, "In vain: {what}. Last: {found}");
                std::thread::sleep(Duration::from_millis(50));
            }
        }
    }
    /// "Sync now" in Settings.
    fn sync(&self) {
        self.tell(json!({"type": "vocab_sync"}));
    }
    /// "Sync now", until the server has answered.
    fn synced(&self, server: &Server) -> Value {
        let before = server.lock().syncs().count();
        self.sync();
        server.until("the sync that was asked for", |state| {
            (state.syncs().count() > before).then_some(())
        });
        self.settled()
    }
    /// Pastes the two lines from the server's settings.
    fn connect(&self, lines: &str) -> Value {
        self.tell(json!({"type": "vocab_connect", "text": lines}));
        self.connection("connected", |c| c["connected"] == true)
    }
    /// Waits for a state of the connection. It is told whenever something in it changes, so
    /// nobody has to ask.
    fn connection(&self, what: &str, test: impl Fn(&Value) -> bool) -> Value {
        self.until(what, |heard| {
            let mut newest = heard.iter().rev();
            let newest = newest.find(|message| message["type"] == "vocab_connection")?;
            test(newest).then(|| newest.clone())
        })
    }
    /// Waits until nothing waits to be sent.
    fn settled(&self) -> Value {
        self.connection("everything is sent", |connection| {
            connection["state"] == "idle" && connection["waiting"] == 0
        })
    }
    /// The controller quits: what waits is sent, for a moment.
    fn quit(mut self) {
        self.tell(json!({"type": "stop"}));
        self.until("the background task ends", |heard| {
            heard.iter().find(|m| m["type"] == "stopped").map(|_| ())
        });
        assert!(self.process.wait().unwrap().success());
    }
    /// The process is gone from one moment to the next.
    fn kill(mut self) {
        self.process.kill().unwrap();
        self.process.wait().unwrap();
    }
}
impl Drop for App {
    fn drop(&mut self) {
        // A test that waited for the server in vain has to say what the application did.
        if std::thread::panicking() {
            let messages = self.heard.messages.lock();
            let messages = messages.unwrap_or_else(PoisonError::into_inner);
            let last = &messages[messages.len().saturating_sub(12)..];
            println!("The application said last: {last:#?}");
        }
        let _ = self.process.kill();
        let _ = self.process.wait();
    }
}

/// A word as the interface hands it over when Save is pressed.
fn word(term: &str) -> Value {
    json!({
        "term": term, "translation": format!("переклад {term}"), "source": "en", "target": "uk",
        "context": format!("A sentence with {term} in it."),
    })
}
/// The same as the owner's phone sends it, saved some minutes ago.
fn phone_word(id: &str, term: &str, minutes_ago: i64) -> Value {
    let at = stamp(now() - minutes_ago * MINUTE_MS);
    json!({
        "id": id, "term": term, "source_lang": "en", "source_app": "commissariat",
        "created_at": at, "updated_at": at,
    })
}
/// At the end of every story the client has kept to the contract and to its secrets.
fn finish(servers: &[&Server], computers: &[&Computer]) {
    for server in servers {
        let complaints = server.complaints();
        assert!(
            complaints.is_empty(),
            "The contract forbids: {complaints:#?}"
        );
    }
    for computer in computers {
        computer.keeps_its_secrets();
    }
}

// The server.

fn fixture(name: &str) -> Value {
    let path = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("tests/fixtures/vocab")
        .join(name);
    serde_json::from_slice(&fs::read(path).unwrap()).unwrap()
}
/// The same fields everywhere, whatever stands in them.
fn same_fields(ours: &Value, example: &Value, place: &str) {
    if let (Some(ours), Some(example)) = (ours.as_object(), example.as_object()) {
        let names = |object: &serde_json::Map<String, Value>| -> BTreeSet<String> {
            object.keys().cloned().collect()
        };
        assert_eq!(names(ours), names(example), "{place}");
        for (name, value) in example {
            same_fields(&ours[name], value, &format!("{place}.{name}"));
        }
    }
}
fn statuses(results: &Value) -> Vec<&str> {
    let results = results.as_array().unwrap();
    results
        .iter()
        .map(|result| result["status"].as_str().unwrap())
        .collect()
}
/// A request over HTTP: status, `Cache-Control` and body.
fn http(server: &Server, method: &str, key: &str, body: &str) -> (u16, String, Value) {
    let agent: ureq::Agent = ureq::Agent::config_builder()
        .http_status_as_error(false)
        .build()
        .into();
    let authorization = format!("Bearer {key}");
    let answer = match method {
        "GET" => agent
            .get(server.url())
            .header("Authorization", &authorization)
            .call(),
        _ => agent
            .post(server.url())
            .header("Authorization", &authorization)
            .header("Content-Type", "application/json")
            .send(body),
    };
    let mut answer = answer.unwrap();
    let cache = answer.headers()["cache-control"].to_str().unwrap().into();
    let text = answer.body_mut().read_to_string().unwrap();
    (
        answer.status().as_u16(),
        cache,
        serde_json::from_str(&text).unwrap_or_default(),
    )
}

#[test]
fn the_server_answers_the_examples_of_the_contract() {
    let server = Server::start();
    // The second word of the example was merged into another one earlier.
    let stayed = "91b0c7d2-5e44-4c1a-b0f3-6d2e8a7c9b03";
    let gone = "c2d1a9b4-6f30-4b8e-8a75-1e9d0c3b7f21";
    server.phone(json!([
        phone_word(stayed, "resilient", 2),
        phone_word(gone, "Resilient", 1),
    ]));
    let (status, answer) = server.sync(&fixture("sync-request.json"));
    let example = fixture("sync-answer.json");
    assert_eq!(status, 200);
    assert_eq!(answer["results"], example["results"]);
    let words = answer["words"].as_array().unwrap();
    let ours = words
        .iter()
        .find(|word| word["id"] == example["words"][0]["id"])
        .unwrap();
    assert_eq!(*ours, example["words"][0]);
    same_fields(&answer, &example, "answer");
    assert!(answer["cursor"].as_i64().unwrap() > i64::from(i32::MAX));
    for word in words {
        same_fields(word, &example["words"][0], "word");
    }
    // The whole word of the example, and its review once more.
    let whole = fixture("word.json");
    let request = json!({
        "client_id": "test-0001", "cursor": answer["cursor"],
        "words": [whole], "reviews": [fixture("review.json")],
    });
    let (_, again) = server.sync(&request);
    assert_eq!(statuses(&again["results"]["words"]), ["stored"]);
    assert_eq!(statuses(&again["results"]["reviews"]), ["duplicate"]);
    let word = &again["words"][0];
    assert_eq!(word["definition"], whole["definition"]);
    // The device sent sounds from a dictionary, so they are not made by rule any more.
    assert_eq!(word["ipa_made"], false);
    // A further sentence has the form of the example.
    let mut met = phone_word(&uuid(), "ubiquitous", 0);
    met["context_sentence"] = json!("Cameras are ubiquitous now.");
    server.phone(json!([met]));
    let context = server.until_word("ubiquitous")["more_contexts"][0].clone();
    same_fields(&context, &fixture("more-context.json"), "context");
    assert_eq!(context["sentence"], "Cameras are ubiquitous now.");
    // The key.
    let (status, cache, check) = http(&server, "GET", KEY, "");
    assert_eq!((status, cache.as_str()), (200, "no-store"));
    same_fields(&check, &fixture("key-check.json"), "key");
    assert_eq!(check["words"], 2);
    let lines = include_str!("fixtures/vocab/connection.txt");
    let ours = server.connection("study_fixture-key");
    assert_eq!(
        ours.replace(&server.url(), "https://study.example/api/vocab/sync"),
        lines
    );
}

#[test]
fn the_server_brings_the_same_word_together() {
    let server = Server::start();
    let same = |term: &str, other: &str, changes: Value| {
        let server = Server::start();
        let mut second = phone_word(&uuid(), other, 0);
        let mut first = phone_word(&uuid(), term, 1);
        for (name, value) in changes.as_object().unwrap() {
            second[name] = value.clone();
        }
        first["target_lang"] = json!("uk");
        let results = server.phone(json!([first, second]));
        results[1]["status"] == "merged"
    };
    assert!(same("don't", "Don’t", json!({})));
    assert!(same("take off", "  «take   off», ", json!({})));
    assert!(same("ﬁne", "fine", json!({"source_lang": "en-gb"})));
    assert!(same("fine", "fine", json!({"target_lang": "uk"})));
    assert!(!same("fine", "fine", json!({"target_lang": "de"})));
    assert!(!same("fine", "fine", json!({"source_lang": "it"})));
    let mut noun = phone_word(&uuid(), "Essen", 0);
    let mut verb = phone_word(&uuid(), "essen", 0);
    noun["source_lang"] = json!("de");
    verb["source_lang"] = json!("de");
    let results = server.phone(json!([noun, verb]));
    assert_eq!(statuses(&results), ["stored", "stored"]);

    // What is empty is filled, what is filled stays, and nothing is counted twice.
    let (first, second) = (uuid(), uuid());
    let mut here = phone_word(&first, "mundane", 9);
    here["translation"] = json!("буденний");
    here["known"] = json!(true);
    here["ipa"] = json!("mʌnˈdeɪn");
    here["ipa_made"] = json!(true);
    let mut there = phone_word(&second, "mundane", 3);
    there["translation"] = json!("світський");
    there["target_lang"] = json!("uk");
    there["context_sentence"] = json!("A mundane task.");
    there["source_title"] = json!("A book");
    there["ipa"] = json!("ˈmʌndeɪn");
    server.phone(json!([here]));
    for _ in 0..2 {
        let results = server.phone(json!([there]));
        assert_eq!(statuses(&results), ["merged"]);
        assert_eq!(results[0]["word_id"], first.as_str());
        let word = server.until_word("mundane");
        assert_eq!(word["translation"], "буденний");
        assert_eq!(word["target_lang"], "uk");
        assert_eq!(word["context_sentence"], "A mundane task.");
        assert_eq!(word["source_title"], "A book");
        assert_eq!(word["ipa"], "ˈmʌndeɪn");
        assert_eq!(word["known"], false);
        assert_eq!(word["times_met"], 2);
    }
    // An edit under the id that went away reaches the word that stayed. A removal does not: it
    // takes back that save, once.
    let edit = json!([{"id": second, "translation": "земний", "updated_at": stamp(now())}]);
    assert_eq!(server.phone(edit)[0]["word_id"], first.as_str());
    assert_eq!(server.until_word("mundane")["translation"], "земний");
    let at = stamp(now());
    let undo = json!([{"id": second, "deleted_at": at, "updated_at": at}]);
    for _ in 0..2 {
        let results = server.phone(undo.clone());
        assert_eq!(statuses(&results), ["merged"]);
        assert_eq!(results[0]["word_id"], first.as_str());
        let word = server.until_word("mundane");
        assert_eq!(word["times_met"], 1);
        assert_eq!(word["translation"], "земний");
    }
    // A removed word does not count.
    let at = stamp(now() + 1);
    server.phone(json!([{"id": first, "deleted_at": at, "updated_at": at}]));
    let third = uuid();
    let results = server.phone(json!([phone_word(&third, "mundane", 0)]));
    assert_eq!(statuses(&results), ["stored"]);
    // Undo meets the new one: the word that was here first stays, the other one is gone.
    let undo = json!([{"id": first, "deleted_at": null, "updated_at": stamp(now() + 2)}]);
    assert_eq!(statuses(&server.phone(undo)), ["merged"]);
    assert_eq!(server.until_word("mundane")["id"], first.as_str());
    let (_, all) = server.sync(&json!({"client_id": "test-0002", "cursor": 0}));
    let all = all["words"].as_array().unwrap();
    let gone = all.iter().find(|word| word["id"] == third.as_str());
    assert!(!gone.unwrap()["deleted_at"].is_null());
}

#[test]
fn the_server_decides_each_field_by_its_time() {
    let server = Server::start();
    let id = uuid();
    let mut word = phone_word(&id, "thorough", 60);
    word["translation"] = json!("ретельний");
    server.phone(json!([word]));
    let edit = |changes: Value, at: i64| {
        let mut edit = changes;
        edit["id"] = json!(id);
        edit["updated_at"] = json!(stamp(at));
        server.phone(json!([edit]))[0]["status"].clone()
    };
    let at = now() - 10 * MINUTE_MS;
    assert_eq!(edit(json!({"translation": "докладний"}), at), "stored");
    // The other field was changed earlier and arrives later.
    assert_eq!(edit(json!({"known": true}), at - 1000), "stored");
    // Not later than what is there: nothing changes, not even with the same time.
    let updated = server.until_word("thorough")["updated_at"].clone();
    assert_eq!(edit(json!({"translation": "старий"}), at), "duplicate");
    assert_eq!(edit(json!({"translation": "старий"}), at - 1), "duplicate");
    let word = server.until_word("thorough");
    assert_eq!(word["updated_at"], updated);
    assert_eq!(word["translation"], "докладний");
    assert_eq!(word["known"], true);
    // One millisecond is enough, null empties, and a clock far ahead is not believed.
    assert_eq!(edit(json!({"translation": null}), at + 1), "stored");
    assert!(server.until_word("thorough")["translation"].is_null());
    let far = now() + 60 * MINUTE_MS;
    assert_eq!(edit(json!({"translation": "майбутній"}), far), "stored");
    let believed = server.until_word("thorough")["updated_at"].clone();
    assert!(read_stamp(believed.as_str().unwrap()).unwrap() <= now());
    // Sounds made by rule never replace those from a dictionary, and give way to them.
    let made = |ipa: &str, made: bool| json!({"ipa": ipa, "ipa_made": made});
    assert_eq!(edit(made("ˈθʌrə", true), at), "stored");
    assert_eq!(edit(made("ˈθʌɹə", false), at - 5000), "stored");
    assert_eq!(edit(made("wrong", true), now()), "duplicate");
    let word = server.until_word("thorough");
    assert_eq!(
        (&word["ipa"], &word["ipa_made"]),
        (&json!("ˈθʌɹə"), &json!(false))
    );
    // Other letters take made sounds with them, and the server makes new ones where it can.
    let sounds = |term: &str| {
        let word = server.until_word(term);
        (word["ipa"].clone(), word["ipa_made"].clone())
    };
    assert_eq!(edit(json!({"term": "through"}), now()), "stored");
    assert_eq!(sounds("through"), (json!("ˈθʌɹə"), json!(false)));
    let mut typo = phone_word(&uuid(), "ubiqutous", 60);
    typo["ipa"] = json!("juːbɪˈkjuːtəs");
    typo["ipa_made"] = json!(true);
    server.phone(json!([typo]));
    for (term, minutes_ago, right) in [
        ("ubiquitous", 2, (json!("juːˈbɪkwɪtəs"), json!(true))),
        ("ubiquity", 1, (json!(null), json!(false))),
    ] {
        let at = stamp(now() - minutes_ago * MINUTE_MS);
        let respelled = json!([{"id": typo["id"], "term": term, "updated_at": at}]);
        assert_eq!(statuses(&server.phone(respelled)), ["stored"]);
        assert_eq!(sounds(term), right);
    }
    // A server that does not have the word says so.
    let edit = json!([{"id": uuid(), "known": true, "updated_at": stamp(now())}]);
    let result = &server.phone(edit)[0];
    assert_eq!(result["status"], "invalid");
    let issues = result["issues"].as_array().unwrap();
    assert!(issues.contains(&json!("term: missing")), "{issues:?}");
    assert_eq!(server.complaints(), [""; 0]);
}

#[test]
fn the_server_refuses_what_the_contract_forbids() {
    let server = Server::start();
    let post = |request: &Value| http(&server, "POST", KEY, &request.to_string());
    let hello = json!({"client_id": "test-0001", "cursor": 0});
    let (status, cache, answer) = post(&hello);
    assert_eq!((status, cache.as_str()), (200, "no-store"));
    assert_eq!(answer["words"], json!([]));
    assert_eq!(server.complaints(), [""; 0]);

    // Whole requests.
    let with = |name: &str, value: Value| {
        let mut request = hello.clone();
        request[name] = value;
        request
    };
    let many: Vec<_> = (0..101)
        .map(|n| phone_word(&uuid(), &format!("w{n}"), 0))
        .collect();
    for (request, issue) in [
        (with("client_id", json!("no")), "client_id"),
        (with("cursor", json!(1798270280405.0)), "cursor"),
        (with("cursor", json!(null)), "cursor"),
        (with("words", json!(many)), "words: at most 100"),
        (with("words", json!({})), "words: not a list"),
    ] {
        let (status, _, answer) = post(&request);
        assert_eq!((status, &answer["error"]), (400, &json!("invalid")));
        let named = answer["issues"][0].as_str().unwrap();
        assert!(named.starts_with(issue), "{named}");
    }
    let (status, _, answer) = http(&server, "POST", KEY, "{");
    assert_eq!((status, &answer["error"]), (400, &json!("invalid")));
    let large = with("words", json!([{"definition": "x".repeat(1024 * 1024)}]));
    assert_eq!(post(&large).0, 413);
    let (status, _, answer) = http(&server, "POST", SECOND_KEY, &hello.to_string());
    assert_eq!((status, &answer["error"]), (401, &json!("unauthorized")));
    // The words were not stored, and each of these is noted.
    assert_eq!(server.lock().words().len(), 0);
    assert!(server.complaints().len() >= 6);

    // One bad word does not stop the others.
    let changed = |name: &str, value: Value| {
        let mut word = phone_word(&uuid(), &format!("with another {name}"), 0);
        word["translation"] = json!("слово");
        word["target_lang"] = json!("uk");
        word[name] = value;
        word
    };
    let words = json!([
        changed("term", json!("")),
        changed("term", json!("x".repeat(201))),
        changed("term", json!(7)),
        changed("source_lang", json!(null)),
        changed("source_app", json!("Commissariat!")),
        changed("created_at", json!("2026-12-25T22:10:00+01:00")),
        changed("id", json!("5F0C1B7E-3A52-4D0E-9C1F-7A2B6D8E4F10")),
        changed("known", json!("yes")),
        changed("translation", json!("ї".repeat(501))),
        changed("source_url", json!("file:///home/someone/book.pdf")),
    ]);
    let (_, _, answer) = post(&with("words", words));
    let results = &answer["results"]["words"];
    assert_eq!(
        statuses(results),
        [
            "invalid", "invalid", "invalid", "invalid", "invalid", "invalid", "invalid", "invalid",
            "stored", "stored"
        ]
    );
    let long = server.until_word("with another translation");
    let long = long["translation"].as_str().unwrap();
    assert_eq!(long.chars().count(), 500);
    assert!(server.until_word("with another source_url")["source_url"].is_null());
    assert!(!results.to_string().contains("Commissariat"));

    // What a real server forgives is a complaint here.
    for (word, complaint) in [
        (changed("source_lang", json!("EN")), "source_lang"),
        (changed("target_lang", json!("pt_BR")), "target_lang"),
        (changed("target_lang", json!("auto")), "target_lang"),
        (changed("translation", json!("")), "target_lang"),
        (changed("term", json!("“quoted”,")), "term"),
        (changed("ipa", json!("/ˈθʌrə/")), "ipa"),
        (changed("definition", json!("study_something")), "a key"),
        (
            json!({"id": uuid(), "known": true, "updated_at": "2026-12-25T22:10:00Z"}),
            "updated_at",
        ),
    ] {
        let server = Server::start();
        http(
            &server,
            "POST",
            KEY,
            &with("words", json!([word])).to_string(),
        );
        let complaints = server.complaints();
        assert_eq!(complaints.len(), 1, "{complaints:?}");
        assert!(complaints[0].starts_with(complaint), "{complaints:?}");
    }
    let second = with("client_id", json!("test-0002"));
    post(&second);
    let complaints = server.complaints();
    assert!(complaints.iter().any(|c| c.starts_with("client_id")));
}

#[test]
fn the_server_gives_pages_and_starts_over_after_a_cursor_it_never_gave() {
    let server = Server::start();
    server.pages_of(3);
    for n in 0..7 {
        server.phone(json!([phone_word(&uuid(), &format!("word {n}"), 0)]));
    }
    let ask = |cursor: &Value| {
        let request = json!({"client_id": "test-0001", "cursor": cursor});
        http(&server, "POST", KEY, &request.to_string()).2
    };
    let mut cursor = json!(0);
    let mut pages = vec![];
    loop {
        let answer = ask(&cursor);
        assert!(answer["cursor"].as_i64() > cursor.as_i64());
        assert!(answer.get("send_all").is_none());
        cursor = answer["cursor"].clone();
        pages.push(answer["words"].as_array().unwrap().len());
        if answer["more"] == false {
            break;
        }
    }
    assert_eq!(pages, [3, 3, 1]);
    assert_eq!(ask(&cursor)["words"], json!([]));
    assert_eq!(server.complaints(), [""; 0]);
    // As a client that keeps 32 bits would send it back.
    let squeezed = cursor.as_i64().unwrap() as i32 as u32;
    let over = ask(&json!(squeezed));
    assert_eq!(over["words"].as_array().unwrap().len(), 3);
    assert_eq!(over["send_all"], true);
    assert_eq!(server.complaints().len(), 1);
    // A restored backup does not know the later cursors, goes back to its own, and never gives
    // one of the forgotten to a new change.
    server.pages_of(200);
    let backup = server.backup();
    server.phone(json!([phone_word(&uuid(), "forgotten", 0)]));
    let later = ask(&cursor)["cursor"].clone();
    server.restore(&backup);
    let over = ask(&later);
    assert_eq!(
        (&over["send_all"], &over["cursor"]),
        (&json!(true), &cursor)
    );
    assert_eq!(over["words"].as_array().unwrap().len(), 7);
    server.phone(json!([phone_word(&uuid(), "new", 0)]));
    let answer = ask(&cursor);
    assert!(answer["cursor"].as_i64() > later.as_i64());
    assert!(answer.get("send_all").is_none());
    assert_eq!(server.complaints().len(), 1);

    // What goes wrong on request.
    server.next(Trouble::Busy(7));
    let request = json!({"client_id": "test-0001", "cursor": cursor}).to_string();
    let (status, _, answer) = http(&server, "POST", KEY, &request);
    assert_eq!((status, &answer["retryAfterSec"]), (429, &json!(7)));
    server.next(Trouble::Page(502));
    let (status, _, answer) = http(&server, "POST", KEY, &request);
    assert_eq!((status, answer), (502, Value::Null));
    let agent = ureq::Agent::new_with_defaults();
    let raw = || {
        agent
            .post(server.url())
            .header("Authorization", &format!("Bearer {KEY}"))
            .header("Content-Type", "application/json")
            .send(&request)
            .and_then(|mut answer| answer.body_mut().read_to_string())
    };
    server.next(Trouble::LoseAnswer);
    assert!(raw().is_err());
    server.next(Trouble::CutAnswer);
    assert!(raw().is_err());
    server.offline(true);
    assert!(raw().is_err());
    server.offline(false);
    assert!(raw().is_ok());
}

// The client.

#[test]
fn a_word_saved_without_a_server_arrives_when_one_is_connected() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.start();
    let pressed = now();
    let saved = app.ask(json!({"type": "vocab_save", "word": {
        "term": "ubiquitous", "translation": "повсюдний", "source": "en", "target": "uk",
        "ipa": "juːˈbɪkwɪtəs", "part_of_speech": "adjective",
        "definition": "present, appearing, or found everywhere",
        "context": "Smartphones have become ubiquitous in everyday life.",
        "title": "A magazine",
    }}));
    assert_eq!(saved["type"], "vocab_word", "{saved}");
    assert_eq!(saved["saved"], true);
    assert_eq!(saved["term"], "ubiquitous");
    assert_eq!(saved["translation"], "повсюдний");
    assert_eq!(saved["known"], false);
    assert_eq!(saved["source_app"], "ranslator");
    assert!(!saved["saved_at"].is_null());
    // Without a server the word simply stays here, also over a restart.
    let alone = app.connection("the word is counted", |c| c["words"] == 1);
    assert_eq!(alone["connected"], false);
    assert_eq!(alone["state"], "off");
    assert_eq!(alone["waiting"], 1);
    app.quit();
    let app = pc.start();
    assert_eq!(app.find("ubiquitous")["word_id"], saved["word_id"]);
    assert_eq!(app.find("mundane")["saved"], false);

    app.connect(&server.connection(KEY));
    let word = server.until_word("ubiquitous");
    for (name, value) in [
        ("id", &saved["word_id"]),
        ("translation", &json!("повсюдний")),
        ("source_lang", &json!("en")),
        ("target_lang", &json!("uk")),
        ("ipa", &json!("juːˈbɪkwɪtəs")),
        // The transcription in the row is always made by espeak-ng, so it may be wrong.
        ("ipa_made", &json!(true)),
        ("part_of_speech", &json!("adjective")),
        (
            "definition",
            &json!("present, appearing, or found everywhere"),
        ),
        (
            "context_sentence",
            &json!("Smartphones have become ubiquitous in everyday life."),
        ),
        ("source_app", &json!("ranslator")),
        ("source_title", &json!("A magazine")),
        ("source_url", &Value::Null),
        ("known", &json!(false)),
    ] {
        assert_eq!(word[name], *value, "{name}");
    }
    // The time of the press, not of the sending.
    let created = read_stamp(word["created_at"].as_str().unwrap()).unwrap();
    assert!((pressed - 1000..=pressed + 5000).contains(&created));

    let connection = app.connection("the key's name is known", |c| c["key_label"] == KEY_LABEL);
    assert_eq!(connection["connected"], true);
    assert!(
        connection["address"]
            .as_str()
            .unwrap()
            .contains("127.0.0.1")
    );
    let settled = app.settled();
    assert_eq!(settled["words"], 1);
    assert_ne!(settled["last_sync"], "");
    let doctor = pc.doctor();
    assert_eq!(doctor["connected"], true);
    assert_eq!(doctor["words"], 1);
    assert_eq!(doctor["waiting"], 0);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn saving_never_waits_for_the_server_and_the_word_is_sent_by_itself() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    // The server takes everything and does not answer.
    server.hold();
    for term in ["thorough", "through"] {
        let pressed = Instant::now();
        app.save(word(term));
        assert_eq!(app.find(term)["saved"], true);
        // Far shorter than anybody waits for an answer.
        assert!(pressed.elapsed() < Duration::from_secs(5));
        if term == "thorough" {
            server.until_word(term);
        }
    }
    server.release();
    server.until_word("through");
    assert_eq!(app.settled()["words"], 2);
    // One background task, however often the settings are saved.
    for _ in 0..3 {
        app.tell(json!({"type": "activate", "options": {}}));
    }
    app.save(word("though"));
    server.until_word("though");
    app.settled();
    app.quit();
    let state = server.lock();
    let sent = |term: &str| state.sent().filter(|word| word["term"] == term).count();
    assert_eq!(
        (sent("thorough"), sent("through"), sent("though")),
        (1, 1, 1)
    );
    drop(state);
    finish(&[&server], &[&pc]);
}

#[test]
fn a_word_saved_on_the_phone_first_is_one_card() {
    let (server, pc) = (Server::start(), Computer::new());
    let phone_id = uuid();
    let mut first = phone_word(&phone_id, "Ubiquitous", 60);
    // From a dictionary.
    first["ipa"] = json!("juˈbɪkwɪtəs");
    first["context_sentence"] = json!("Cameras are ubiquitous now.");
    first["source_title"] = json!("YouTube");
    server.phone(json!([first]));

    let app = pc.start();
    let mut second = word("ubiquitous");
    second["ipa"] = json!("juːˈbɪkwɪtəs");
    let own_id = app.save(second);
    assert_ne!(own_id, phone_id);
    app.connect(&server.connection(KEY));
    let word = server.until("the two words are one", |state| {
        state.word("Ubiquitous").filter(|w| w["times_met"] == 2)
    });
    assert_eq!(word["id"], phone_id.as_str());
    assert_eq!(word["translation"], "переклад ubiquitous");
    assert_eq!(
        (&word["ipa"], &word["ipa_made"]),
        (&json!("juˈbɪkwɪtəs"), &json!(false))
    );
    let more = &word["more_contexts"][0];
    assert_eq!(more["sentence"], "A sentence with ubiquitous in it.");
    assert_eq!(more["source_app"], "ranslator");

    // This device drops its own row and takes the word that stayed.
    assert_eq!(app.settled()["words"], 1);
    let found = app.find("ubiquitous");
    assert_eq!(found["saved"], true);
    assert_eq!(found["word_id"], phone_id.as_str());
    assert_eq!(found["source_app"], "commissariat");
    // The popup that saved the word is still open and knows the id it was given.
    let answer = app.translate_as(&own_id, "всюдисущий");
    assert_eq!(answer["translation"], "всюдисущий");
    server.until("the correction arrives", |state| {
        state
            .word("Ubiquitous")
            .filter(|w| w["translation"] == "всюдисущий")
    });
    assert_eq!(app.settled()["words"], 1);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_correction_here_and_i_know_it_on_the_phone_both_stay() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    for (term, phone_arrives_first) in [("thorough", true), ("through", false)] {
        let id = app.save(word(term));
        server.until_word(term);
        app.settled();
        let known = json!([{"id": id, "known": true, "updated_at": stamp(now())}]);
        if phone_arrives_first {
            server.phone(known.clone());
        }
        assert_eq!(
            app.translate_as(&id, "виправлено")["translation"],
            "виправлено"
        );
        server.until("the correction arrives", |state| {
            state
                .word(term)
                .filter(|w| w["translation"] == "виправлено")
        });
        if !phone_arrives_first {
            assert_eq!(statuses(&server.phone(known)), ["stored"]);
        }
        let found = app.until_found(term, "the phone's press is here", |w| w["known"] == true);
        assert_eq!(found["translation"], "виправлено");
        let there = server.until_word(term);
        assert_eq!(there["known"], true);
        assert_eq!(there["translation"], "виправлено");
        // An edit sends what changed, and empties nothing else.
        let sentence = format!("A sentence with {term} in it.");
        assert_eq!(there["context_sentence"], sentence.as_str());
        assert_eq!(there["target_lang"], "uk");
    }
    // The other way round: "I know it" here, a correction on the phone.
    let found = app.find("thorough");
    let changes = json!({"known": false});
    let answer = app
        .ask_saved(json!({"type": "vocab_edit", "word_id": found["word_id"], "changes": changes}));
    assert_eq!(answer["known"], false);
    let corrected = json!([{
        "id": found["word_id"], "translation": "докладний", "updated_at": stamp(now()),
    }]);
    server.phone(corrected);
    let both = |w: &Value| w["known"] == false && w["translation"] == "докладний";
    app.until_found("thorough", "both changes are here", both);
    server.until("both changes are there", |state| {
        state.word("thorough").filter(both)
    });
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_spelling_corrected_on_the_phone_counts_here_too() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let mut typo = word("ubiqutous");
    typo["ipa"] = json!("juːbɪˈkjuːtəs");
    let typo = app.save(typo);
    let (first, second) = (app.save(word("lie")), app.save(word("lay")));
    server.until("three words arrive", |state| {
        (state.words().len() == 3).then_some(())
    });
    app.settled();
    let edit = |id: &str, name: &str, value: Value| {
        let edit = json!([{"id": id, name: value, "updated_at": stamp(now())}]);
        assert_eq!(statuses(&server.phone(edit)), ["stored"]);
    };
    edit(&typo, "term", json!("ubiquitous"));
    // One word takes the letters that another one had before. That one is changed once more, so
    // its new letters come here last.
    edit(&second, "term", json!("lain"));
    edit(&first, "term", json!("lay"));
    edit(&second, "known", json!(true));

    app.until_found("lain", "the corrections are here", |w| w["known"] == true);
    for (term, id) in [("ubiquitous", &typo), ("lay", &first), ("lain", &second)] {
        assert_eq!(app.find(term)["word_id"], id.as_str(), "{term}");
    }
    for term in ["ubiqutous", "lie"] {
        assert_eq!(app.find(term)["saved"], false, "{term}");
    }
    assert_eq!(app.settled()["words"], 3);
    // A later edit from here does not bring back what belonged to the old letters.
    app.translate_as(&typo, "повсюдний");
    server.until("the translation arrives", |state| {
        state
            .word("ubiquitous")
            .filter(|w| w["translation"] == "повсюдний")
    });
    assert_eq!(server.until_word("ubiquitous")["ipa"], "juːˈbɪkwɪtəs");
    app.settled();
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_lost_answer_never_saves_a_word_twice() {
    for trouble in [Trouble::LoseAnswer, Trouble::CutAnswer] {
        let (server, pc) = (Server::start(), Computer::new());
        let app = pc.connected(&server);
        server.phone(json!([phone_word(&uuid(), "mundane", 5)]));
        // A socket closed before the headers gets one immediate retry. Lose that answer
        // too, so both scenarios exercise the durable queue and the scheduled retry.
        if matches!(trouble, Trouble::LoseAnswer) {
            server.next(Trouble::LoseAnswer);
        }
        server.next(trouble);
        let id = app.save(word("thorough"));
        app.save(word("mundane"));
        let waiting = app.connection("the lost answer is noticed", |c| c["state"] == "waiting");
        assert!(waiting["waiting"].as_i64().unwrap() > 0, "{waiting}");
        let pause = waiting["next_try_seconds"].as_i64().unwrap();
        assert!((1..=30).contains(&pause), "{waiting}");
        app.sync();
        server.until_word("thorough");
        assert_eq!(app.settled()["words"], 2);
        let state = server.lock();
        let word = state.word("thorough").unwrap();
        assert_eq!(word["id"], id.as_str());
        assert_eq!(word["times_met"], 1);
        // Met on the phone and here, not once more with every repeat.
        assert_eq!(state.word("mundane").unwrap()["times_met"], 2);
        drop(state);
        app.quit();
        finish(&[&server], &[&pc]);
    }
}

#[test]
fn a_refused_key_stops_the_sending_and_a_new_one_loses_nothing() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let id = app.save(word("thorough"));
    server.until_word("thorough");
    app.settled();
    let first_client = server.lock().syncs().next().unwrap().body["client_id"].clone();

    server.refuse_key(KEY);
    app.save(word("through"));
    let refused = app.connection("the key is refused", |c| c["state"] == "key");
    assert_eq!(refused["waiting"], 1);
    let asked = server.lock().requests.len();
    app.save(word("though"));
    app.translate_as(&id, "ретельний");
    // Longer than the two seconds after which a change is sent.
    std::thread::sleep(Duration::from_secs(4));
    assert_eq!(
        server.lock().requests.len(),
        asked,
        "It goes on with a refused key"
    );
    assert_eq!(app.find("though")["saved"], true);
    app.quit();
    let app = pc.start();
    let refused = app.connection("the key is still refused", |c| c["state"] == "key");
    assert!(refused["waiting"].as_i64().unwrap() >= 3, "{refused}");
    assert_eq!(refused["words"], 3);

    server.add_key(SECOND_KEY, "Ranslator, second key");
    app.connect(&server.connection(SECOND_KEY));
    server.until_word("through");
    server.until_word("though");
    server.until("the correction arrives", |state| {
        state
            .word("thorough")
            .filter(|w| w["translation"] == "ретельний")
    });
    assert_eq!(app.settled()["words"], 3);
    let renewed = "Ranslator, second key";
    app.connection("the new key's name is known", |c| c["key_label"] == renewed);
    let state = server.lock();
    let last = state.syncs().next_back().unwrap();
    assert_eq!(last.body["client_id"], first_client, "Another install?");
    drop(state);
    app.quit();
    let file = fs::read_to_string(pc.key_file()).unwrap();
    assert!(file.contains(SECOND_KEY) && !file.contains(KEY));
    finish(&[&server], &[&pc]);
}

#[test]
fn a_key_that_ends_soon_is_said_in_time() {
    let (server, pc) = (Server::start(), Computer::new());
    let end = now() + 5 * 24 * 60 * MINUTE_MS;
    server.expire_key(KEY, end);
    let app = pc.connected(&server);
    let connection = app.connection("the end of the key is known", |c| {
        c["key_expires_at"].is_string()
    });
    let known = read_stamp(connection["key_expires_at"].as_str().unwrap()).unwrap();
    assert_eq!(known / 1000, end / 1000);
    finish(&[&server], &[&pc]);
}

#[test]
fn quitting_or_crashing_right_after_a_save_loses_nothing() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    app.save(word("thorough"));
    app.quit();
    assert!(
        server.lock().word("thorough").is_some(),
        "Quitting did not send what was waiting"
    );
    // The connection is remembered.
    let app = pc.start();
    app.settled();
    app.save(word("through"));
    app.kill();
    // Nobody presses anything after the restart.
    let app = pc.start();
    server.until_word("through");
    app.settled();
    // A server that takes a request and never answers does not hold up the end.
    server.hold();
    app.save(word("though"));
    let asked = Instant::now();
    app.quit();
    assert!(
        asked.elapsed() < Duration::from_secs(10),
        "{:?}",
        asked.elapsed()
    );
    server.release();
    server.offline(true);
    let app = pc.start();
    assert_eq!(app.find("though")["saved"], true);
    app.save(word("tough"));
    app.quit();
    server.offline(false);
    let app = pc.start();
    server.until_word("though");
    server.until_word("tough");
    assert_eq!(app.settled()["words"], 4);
    for word in server.lock().words() {
        assert_eq!(word["times_met"], 1, "{}", word["term"]);
    }
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn an_edit_made_while_an_answer_is_on_its_way_stays_on_top() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let id = app.save(word("thorough"));
    server.until_word("thorough");
    app.settled();
    // The answer that is held back brings the phone's press and the word as it was before the
    // second correction. It also answers for the first correction, and only for that one.
    server.phone(json!([{"id": id, "known": true, "updated_at": stamp(now())}]));
    server.hold();
    app.translate_as(&id, "перший");
    app.sync();
    server.until(
        "the first correction is there, its answer is not here",
        |state| {
            let word = state.word("thorough")?;
            (state.holding > 0 && word["translation"] == "перший").then_some(())
        },
    );
    app.translate_as(&id, "другий");
    server.release();
    app.until_found("thorough", "the phone's press is here", |found| {
        assert_eq!(found["translation"], "другий", "The correction jumped back");
        found["known"] == true
    });
    server.until("the second correction arrives", |state| {
        let word = state.word("thorough")?;
        (word["translation"] == "другий" && word["known"] == true).then_some(())
    });
    app.settled();
    assert_eq!(app.find("thorough")["translation"], "другий");
    // The same for a removal: the word does not come back with a late answer.
    server.phone(json!([{"id": id, "definition": "careful", "updated_at": stamp(now())}]));
    server.hold();
    app.sync();
    server.until("a request whose answer waits", |state| {
        (state.holding > 0).then_some(())
    });
    let removed = app.ask(json!({"type": "vocab_remove", "word_id": id}));
    assert_eq!(removed["saved"], false);
    server.release();
    server.until("the removal arrives", |state| {
        state.by_id(&id).filter(|w| !w["deleted_at"].is_null())
    });
    assert_eq!(app.settled()["words"], 0);
    assert_eq!(app.find("thorough")["saved"], false);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn the_last_of_several_quick_edits_wins() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let id = app.save(word("thorough"));
    server.until_word("thorough");
    app.settled();
    let edit = |translation: &str| json!({"type": "vocab_edit", "word_id": id, "changes": {"translation": translation}});
    let arrives = |translation: &str| {
        server.until(&format!("{translation:?} arrives"), |state| {
            state
                .word("thorough")
                .filter(|w| w["translation"] == translation)
        });
    };
    // Faster than a clock with milliseconds moves on.
    let presses: Vec<_> = (0..20)
        .map(|n| app.send(edit(&format!("варіант {n}"))))
        .collect();
    let last = app.answer(*presses.last().unwrap());
    assert_eq!(last["translation"], "варіант 19");
    app.sync();
    arrives("варіант 19");
    app.settled();
    assert_eq!(app.find("thorough")["translation"], "варіант 19");
    // Two corrections in two requests, one right after the other.
    for translation in ["ще раз", "і ще раз", "нарешті"] {
        app.ask_saved(edit(translation));
        app.sync();
        arrives(translation);
    }
    app.settled();
    assert_eq!(app.find("thorough")["translation"], "нарешті");
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_correction_wins_over_a_word_from_a_clock_that_runs_ahead() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let id = app.save(word("thorough"));
    server.until_word("thorough");
    app.settled();
    let ahead = now() + 3 * MINUTE_MS;
    server.phone(json!([{"id": id, "translation": "з телефона", "updated_at": stamp(ahead)}]));
    let from_phone = |w: &Value| w["translation"] == "з телефона";
    app.until_found("thorough", "the phone's correction is here", from_phone);
    // The owner sees it and corrects it. By the clock of this computer that was earlier.
    app.translate_as(&id, "виправлено");
    app.sync();
    server.until("the later correction wins", |state| {
        state
            .word("thorough")
            .filter(|w| w["translation"] == "виправлено")
    });
    app.settled();
    assert_eq!(app.find("thorough")["translation"], "виправлено");
    // Removing it is an edit like any other.
    app.ask(json!({"type": "vocab_remove", "word_id": id}));
    server.until("the removal arrives", |state| {
        state.by_id(&id).filter(|w| !w["deleted_at"].is_null())
    });
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_removed_word_is_gone_everywhere_and_undo_brings_it_back() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let id = app.save(word("thorough"));
    server.until_word("thorough");
    app.settled();
    let remove = |id: &str| app.ask(json!({"type": "vocab_remove", "word_id": id}));
    let restore = |id: &str| app.ask_saved(json!({"type": "vocab_restore", "word_id": id}));
    let removed_there = |server: &Server| {
        server.until("the removal arrives", |state| {
            state.by_id(&id).filter(|w| !w["deleted_at"].is_null())
        })
    };

    assert_eq!(remove(&id)["saved"], false);
    removed_there(&server);
    assert_eq!(app.settled()["words"], 0);
    assert_eq!(app.find("thorough")["saved"], false);
    let undone = restore(&id);
    assert_eq!(undone["word_id"], id.as_str());
    assert_eq!(undone["translation"], "переклад thorough");
    let back = server.until_word("thorough");
    assert_eq!(back["id"], id.as_str());
    assert_eq!(back["times_met"], 1);
    assert_eq!(back["translation"], "переклад thorough");
    assert_eq!(back["context_sentence"], "A sentence with thorough in it.");
    assert_eq!(app.settled()["words"], 1);

    // The same from the phone.
    let at = stamp(now());
    server.phone(json!([{"id": id, "deleted_at": at, "updated_at": at}]));
    app.until_found("thorough", "it is gone here too", |w| w["saved"] == false);
    app.connection("it is not counted", |c| c["words"] == 0);
    server.phone(json!([{"id": id, "deleted_at": null, "updated_at": stamp(now())}]));
    app.until_found("thorough", "it is back here too", |w| w["saved"] == true);

    // Removed before the server heard of it, and removed and brought back.
    server.offline(true);
    let fleeting = app.save(word("fleeting"));
    let lasting = app.save(word("lasting"));
    remove(&fleeting);
    remove(&lasting);
    restore(&lasting);
    server.offline(false);
    app.sync();
    server.until_word("lasting");
    assert_eq!(app.settled()["words"], 2);
    assert!(server.lock().word("fleeting").is_none());
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn undo_takes_back_one_save_and_remove_takes_the_word() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let remove = |id: &str| app.ask(json!({"type": "vocab_remove", "word_id": id}));
    let phone_id = uuid();
    server.phone(json!([phone_word(&phone_id, "thorough", 60)]));
    // This device has not heard of the phone's word when Save is pressed.
    let pressed = app.save(word("thorough"));
    assert_ne!(pressed, phone_id);
    server.until("the two words are one", |state| {
        state.word("thorough").filter(|w| w["times_met"] == 2)
    });
    app.settled();
    // "Undo" takes back that press and names the id it made, although the word has another one
    // by now. The phone's word, with everything the owner has learned, stays.
    remove(&pressed);
    server.until("the undo arrives", |state| {
        let mut sent = state.sent();
        sent.find(|w| w["id"] == pressed.as_str() && w["deleted_at"].is_string())
            .cloned()
    });
    app.settled();
    assert_eq!(server.until_word("thorough")["id"], phone_id.as_str());
    let found = app.until_found("thorough", "the phone's word is here", |w| {
        w["saved"] == true
    });
    assert_eq!(found["word_id"], phone_id.as_str());
    assert_eq!(app.settled()["words"], 1);
    // "Remove" means the word itself.
    assert_eq!(remove(&phone_id)["saved"], false);
    server.until("the removal arrives", |state| {
        state
            .by_id(&phone_id)
            .filter(|w| !w["deleted_at"].is_null())
    });
    assert_eq!(app.settled()["words"], 0);
    assert_eq!(app.find("thorough")["saved"], false);

    // Saved and taken back before the server heard of either.
    server.offline(true);
    let other_id = uuid();
    server.phone(json!([phone_word(&other_id, "mundane", 60)]));
    let pressed = app.save(word("mundane"));
    assert_eq!(remove(&pressed)["saved"], false);
    server.offline(false);
    app.until_found("mundane", "the phone's word is here", |found| {
        found["saved"] == true && found["word_id"] == other_id.as_str()
    });
    app.settled();
    assert_eq!(server.until_word("mundane")["id"], other_id.as_str());
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn an_undo_can_meet_the_same_word_from_another_device() {
    // Whichever of the two the server keeps, one card is left here.
    for edited_word_goes in [false, true] {
        let (server, pc) = (Server::start(), Computer::new());
        if edited_word_goes {
            server.edited_word_goes();
        }
        let app = pc.connected(&server);
        let id = app.save(word("thorough"));
        server.until_word("thorough");
        app.ask(json!({"type": "vocab_remove", "word_id": id}));
        server.until("the removal arrives", |state| {
            state.by_id(&id).filter(|w| !w["deleted_at"].is_null())
        });
        app.settled();
        let phone_id = uuid();
        server.phone(json!([phone_word(&phone_id, "thorough", 0)]));
        app.ask_saved(json!({"type": "vocab_restore", "word_id": id}));
        app.sync();
        let stayed = server.until("the two words are one", |state| {
            state.word("thorough").filter(|w| w["times_met"] == 2)
        });
        let expected = if edited_word_goes { &phone_id } else { &id };
        assert_eq!(stayed["id"], expected.as_str());
        app.until_found("thorough", "the word that stayed is here", |found| {
            found["saved"] == true && found["word_id"] == stayed["id"]
        });
        app.connection("one card is left", |c| c["words"] == 1 && c["waiting"] == 0);
        app.quit();
        finish(&[&server], &[&pc]);
    }
}

#[test]
fn words_of_other_devices_arrive_in_pages_and_only_once() {
    let (server, pc) = (Server::start(), Computer::new());
    server.pages_of(3);
    let terms: Vec<_> = (0..10).map(|n| format!("word number {n}")).collect();
    for term in &terms {
        server.phone(json!([phone_word(&uuid(), term, 30)]));
    }
    let asked = |server: &Server| -> Vec<i64> {
        let state = server.lock();
        state.syncs().map(|request| request.cursor()).collect()
    };
    // The application dies while the second page is on its way.
    server.hold_after(1);
    let app = pc.start();
    app.connect(&server.connection(KEY));
    server.until("the second page is on its way", |state| {
        (state.holding > 0).then_some(())
    });
    app.kill();
    server.release();
    let app = pc.start();
    app.connection("all pages are here", |c| {
        c["words"] == 10 && c["state"] == "idle"
    });
    for term in &terms {
        let found = app.find(term);
        assert_eq!(found["saved"], true, "{term}");
        assert_eq!(found["source_app"], "commissariat");
    }
    app.quit();
    // The next start goes on where this one ended.
    let last = server.lock().syncs().next_back().unwrap().answer["cursor"].clone();
    let before = asked(&server).len();
    let app = pc.start();
    server.until("a request of the next start", |state| {
        (state.syncs().count() > before).then_some(())
    });
    assert_eq!(asked(&server)[before], last.as_i64().unwrap());
    app.quit();

    // Without an accident every page is asked for once.
    let other = Computer::new();
    server.add_key(SECOND_KEY, "Another computer");
    let before = asked(&server).len();
    let app = other.start();
    app.connect(&server.connection(SECOND_KEY));
    app.connection("all pages are here", |c| {
        c["words"] == 10 && c["state"] == "idle"
    });
    app.quit();
    let cursors = &asked(&server)[before..];
    assert_eq!(cursors[0], 0);
    assert!(cursors.len() >= 4);
    assert!(
        cursors[..4].is_sorted_by(|one, next| one < next),
        "{cursors:?}"
    );
    finish(&[&server], &[&pc, &other]);
}

#[test]
fn hundreds_of_words_go_in_portions() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.start();
    let saves: Vec<_> = (0..230)
        .map(|n| app.send(json!({"type": "vocab_save", "word": word(&format!("word {n}"))})))
        .collect();
    for save in saves {
        assert_eq!(app.answer(save)["saved"], true);
    }
    app.connection("all are counted", |c| c["waiting"] == 230);
    app.connect(&server.connection(KEY));
    server.until("all have arrived", |state| {
        (state.words().len() == 230).then_some(())
    });
    assert_eq!(app.settled()["words"], 230);
    let state = server.lock();
    let sent = state.syncs().map(|request| request.words().len());
    let portions: Vec<_> = sent.filter(|words| *words > 0).collect();
    assert_eq!(portions.iter().sum::<usize>(), 230, "{portions:?}");
    // At most 100 in each, and not one by one.
    assert!(portions.len() <= 10, "{portions:?}");
    drop(state);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn what_is_too_large_is_sent_in_smaller_portions() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.start();
    for n in 0..40 {
        let mut long = word(&format!("word {n}"));
        long["context"] = json!(format!("Речення {n}. {}", "ї".repeat(900)));
        app.save(long);
    }
    server.at_most(20_000);
    app.connect(&server.connection(KEY));
    let deadline = Instant::now() + PATIENCE;
    while server.lock().words().len() < 40 {
        assert!(
            Instant::now() < deadline,
            "Only {} words arrived",
            server.lock().words().len()
        );
        std::thread::sleep(Duration::from_secs(1));
        app.sync();
    }
    app.settled();
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn an_edit_of_a_word_the_server_has_lost_brings_the_whole_word() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    app.save(word("early"));
    server.until_word("early");
    app.settled();
    let backup = server.backup();
    let late = app.save(word("late"));
    let refused = app.save(word("refused"));
    let before = server.until_word("late");
    server.until_word("refused");
    app.settled();
    // Restored from a backup, the server has gone on and does not notice what it has lost.
    server.restore(&backup);
    server.does_not_know_its_cursors();
    // It refuses this one also as a whole word, and with the same reason: once is enough.
    server.refuse_term("refused", "term: missing");

    app.translate_as(&late, "пізній");
    app.translate_as(&refused, "відхилений");
    let word = server.until_word("late");
    assert_eq!(word["id"], late.as_str());
    assert_eq!(word["translation"], "пізній");
    assert_eq!(word["created_at"], before["created_at"]);
    assert_eq!(word["context_sentence"], before["context_sentence"]);
    // The other one is refused as a whole too, and that is the end of it.
    app.settled();
    app.sync();
    app.save(self::word("later"));
    server.until_word("later");
    app.settled();
    let state = server.lock();
    let sent = |whole: bool| {
        let edits = state.sent().filter(|word| word["id"] == refused.as_str());
        edits
            .filter(|word| word["term"].is_string() == whole)
            .filter(|word| word["translation"] == "відхилений")
            .count()
    };
    assert_eq!(sent(true), 1, "The whole word is sent once");
    assert!(sent(false) <= 1, "The edit is repeated");
    assert_eq!(state.word("early").unwrap()["times_met"], 1);
    drop(state);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_server_restored_from_a_backup_is_told_everything_again() {
    let (server, pc) = (Server::start(), Computer::new());
    let nothing = server.backup();
    let app = pc.connected(&server);
    let mut early = word("early");
    early["ipa"] = json!("ˈɜːli");
    let early = app.save(early);
    let removed = app.save(word("removed"));
    server.until("both are there", |state| {
        (state.words().len() == 2).then_some(())
    });
    app.settled();
    let backup = server.backup();
    app.translate_as(&early, "ранній");
    app.ask(json!({"type": "vocab_remove", "word_id": removed}));
    let late = app.save(word("late"));
    // What the server knows: two words and one that is gone.
    let known = |state: &server::State| {
        let gone = state.by_id(&removed)?;
        (!gone["deleted_at"].is_null()).then(|| (state.words(), gone))
    };
    let before = server.until("everything has arrived", |state| {
        let corrected = state.word("early")?["translation"] == "ранній";
        known(state).filter(|(words, _)| corrected && words.len() == 2)
    });
    app.settled();
    // All of it is there again, with the old times and only once, also the removal: neither here
    // nor there does the backup bring anything back.
    for older in [&backup, &nothing] {
        server.restore(older);
        app.sync();
        server.until("everything is there again", |state| {
            known(state).filter(|now| *now == before)
        });
        assert_eq!(app.settled()["words"], 2);
        let found = app.find("early");
        assert_eq!(found["word_id"], early.as_str());
        assert_eq!(found["translation"], "ранній");
        assert_eq!(app.find("removed")["saved"], false);
    }

    // It is noticed with a correction of a word that the server does not know any more. What was
    // pressed on the phone in the meantime is newer than what this device sends again.
    server.restore(&backup);
    server.phone(json!([{"id": early, "known": true, "updated_at": stamp(now())}]));
    app.translate_as(&late, "пізній");
    server.until("the correction is there", |state| {
        state.word("late").filter(|w| w["translation"] == "пізній")
    });
    app.until_found("early", "the phone's press is here", |w| w["known"] == true);
    assert_eq!(app.settled()["words"], 2);
    let there = server.until_word("early");
    assert_eq!(
        (&there["known"], &there["translation"]),
        (&json!(true), &json!("ранній"))
    );

    // Only an answer from the phone is lost. The second time nothing that comes from here is new
    // to the server, so its cursor stays lower than the last one that this device received.
    for _ in 0..2 {
        let backup = server.backup();
        let review = json!({
            "id": uuid(), "word_id": early, "rating": "good", "reviewed_at": stamp(now()),
        });
        server.sync(&json!({"client_id": "phone-0001", "cursor": 0, "reviews": [review]}));
        app.synced(&server);
        server.restore(&backup);
        app.synced(&server);
        app.synced(&server);
    }
    app.quit();
    let state = server.lock();
    assert_eq!(state.words().len(), 2);
    assert!(state.words().iter().all(|word| word["times_met"] == 1));
    // Once for every restore: from then on the cursor counts that came with it.
    let asked = state.syncs().filter(|sync| sync.answer["send_all"] == true);
    assert_eq!(asked.count(), 5);
    drop(state);
    finish(&[&server], &[&pc]);
}

#[test]
fn trouble_on_the_way_is_waited_out() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    for (n, status) in [500, 502, 503].into_iter().enumerate() {
        let term = format!("word {n}");
        server.next(Trouble::Page(status));
        app.save(word(&term));
        let waiting = app.connection("the trouble is noticed", |c| c["state"] == "waiting");
        assert_eq!(waiting["connected"], true);
        assert_eq!(waiting["waiting"], 1);
        assert!(server.lock().word(&term).is_none());
        app.sync();
        server.until_word(&term);
        app.settled();
    }
    // Asked to wait, it waits, and then goes on without anybody.
    server.next(Trouble::Busy(3));
    app.save(word("patience"));
    let asked = server.until("the server is busy", |state| {
        let last = state.requests.last()?;
        (last.status == 429).then_some(state.requests.len())
    });
    let busy = Instant::now();
    server.until("the next request", |state| {
        (state.requests.len() > asked).then_some(())
    });
    assert!(
        busy.elapsed() >= Duration::from_millis(2500),
        "{:?}",
        busy.elapsed()
    );
    server.until_word("patience");
    app.settled();
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn a_refused_word_does_not_hold_up_the_others() {
    let (server, pc) = (Server::start(), Computer::new());
    server.refuse_term("impossible", "term: refused by this test");
    let app = pc.start();
    for term in ["before", "impossible", "after"] {
        app.save(word(term));
    }
    app.connect(&server.connection(KEY));
    server.until_word("before");
    server.until_word("after");
    app.settled();
    app.save(word("later"));
    server.until_word("later");
    app.settled();
    let state = server.lock();
    let sent = state.sent().filter(|word| word["term"] == "impossible");
    assert_eq!(sent.count(), 1, "A refused word is sent again");
    drop(state);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn the_key_goes_only_to_the_address_that_was_entered() {
    let (server, pc) = (Server::start(), Computer::new());
    let elsewhere = Server::start();
    let app = pc.connected(&server);
    server.next(Trouble::Redirect(elsewhere.url()));
    app.save(word("thorough"));
    app.connection("the answer is no answer", |c| {
        c["state"] == "waiting" || c["state"] == "error"
    });
    assert_eq!(elsewhere.lock().requests.len(), 0, "The key was sent on");
    app.sync();
    server.until_word("thorough");
    app.settled();
    app.quit();
    finish(&[&server, &elsewhere], &[&pc]);

    // An address that would carry the key in the open, and text that is no connection at all.
    let pc = Computer::new();
    let app = pc.start();
    app.save(word("thorough"));
    for text in [
        format!("STUDY_VOCAB_URL=http://192.0.2.1/api/vocab/sync\nSTUDY_VOCAB_TOKEN={KEY}"),
        format!("STUDY_VOCAB_URL={}", elsewhere.url()),
        "a shopping list".into(),
    ] {
        let heard = app.until("something", |heard| Some(heard.len()));
        app.tell(json!({"type": "vocab_connect", "text": text}));
        // The saved word may still be announced in between, so the answer is the one that explains.
        let answer = app.until("an explanation of what is wrong with the text", |all| {
            let explains = |m: &&Value| {
                m["type"] == "vocab_connection" && m["text"].as_str().is_some_and(|t| !t.is_empty())
            };
            all[heard..].iter().find(explains).cloned()
        });
        assert_eq!(answer["connected"], false, "{answer}");
        assert!(!pc.key_file().exists());
    }
    assert_eq!(app.find("thorough")["saved"], true);
    app.quit();
    assert_eq!(elsewhere.lock().requests.len(), 0);
    finish(&[&elsewhere], &[&pc]);
}

#[test]
fn two_computers_share_one_vocabulary() {
    let server = Server::start();
    server.add_key(SECOND_KEY, "The other computer");
    let (desk, lap) = (Computer::new(), Computer::new());
    let at_desk = desk.connected(&server);
    let on_lap = lap.start();
    on_lap.connect(&server.connection(SECOND_KEY));
    on_lap.settled();

    let id = at_desk.save(word("thorough"));
    server.until_word("thorough");
    let found = on_lap.until_found("thorough", "it is on the laptop", |w| w["saved"] == true);
    assert_eq!(found["word_id"], id.as_str());
    assert_eq!(found["translation"], "переклад thorough");
    on_lap.translate_as(&id, "ретельний");
    server.until("the correction arrives", |state| {
        state
            .word("thorough")
            .filter(|w| w["translation"] == "ретельний")
    });
    at_desk.until_found("thorough", "the correction is at the desk", |w| {
        w["translation"] == "ретельний"
    });
    // Both save the same word before they hear of each other.
    server.offline(true);
    at_desk.save(word("mundane"));
    on_lap.save(word("mundane"));
    server.offline(false);
    at_desk.sync();
    server.until_word("mundane");
    on_lap.sync();
    let one = server.until("the two words are one", |state| {
        state.word("mundane").filter(|w| w["times_met"] == 2)
    });
    for app in [&at_desk, &on_lap] {
        app.until_found("mundane", "the word that stayed is here", |w| {
            w["word_id"] == one["id"]
        });
        app.connection("two cards", |c| c["words"] == 2);
    }
    // Two installs are two clients.
    let state = server.lock();
    let clients = state.syncs().map(|request| &request.body["client_id"]);
    assert_eq!(
        clients.map(Value::to_string).collect::<BTreeSet<_>>().len(),
        2
    );
    drop(state);
    at_desk.quit();
    on_lap.quit();
    finish(&[&server], &[&desk, &lap]);
}

#[test]
fn a_word_met_again_is_due_again_and_keeps_its_new_sentence() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    let id = app.save(word("thorough"));
    server.until_word("thorough");
    app.ask_saved(json!({"type": "vocab_edit", "word_id": id, "changes": {"known": true}}));
    server.until("it is known", |state| {
        state.word("thorough").filter(|w| w["known"] == true)
    });
    app.settled();
    let again = "They made a thorough search of the house.";
    app.ask_saved(json!({"type": "vocab_again", "word_id": id, "context": again}));
    let met = server.until("it was met again", |state| {
        state.word("thorough").filter(|w| w["times_met"] == 2)
    });
    assert_eq!(met["id"], id.as_str());
    assert_eq!(met["known"], false);
    assert_eq!(met["context_sentence"], "A sentence with thorough in it.");
    assert_eq!(met["more_contexts"][0]["sentence"], again);
    assert_eq!(app.settled()["words"], 1);
    let found = app.find("thorough");
    assert_eq!(
        (&found["word_id"], &found["known"]),
        (&json!(id), &json!(false))
    );
    // Save pressed on a word that is here already does not make a second card either.
    app.save(word("thorough"));
    app.synced(&server);
    app.connection("still one card", |c| c["words"] == 1 && c["waiting"] == 0);
    assert_eq!(server.lock().words().len(), 1);
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn what_the_settings_turn_off_is_off() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.connected(&server);
    app.save(word("thorough"));
    server.until_word("thorough");
    app.settled();
    app.quit();
    // Saving words was turned off: the server hears nothing more.
    let asked = server.lock().requests.len();
    let app = pc.start_with(json!({"enabled": false}));
    app.sync();
    app.connection("it is off", |c| c["state"] == "off");
    std::thread::sleep(Duration::from_secs(4));
    assert_eq!(server.lock().requests.len(), asked);
    // Turned on again, everything is where it was.
    app.tell(json!({"type": "activate", "options": {"enabled": true, "save_context": false}}));
    app.settled();
    assert_eq!(app.find("thorough")["saved"], true);
    // Without the sentence: it goes nowhere, not even into the database.
    let mut private = word("through");
    private["context"] = json!("A private sentence with through in it.");
    app.save(private);
    let there = server.until_word("through");
    assert!(there["context_sentence"].is_null());
    app.settled();
    app.quit();
    assert!(pc.files_with("A private sentence").is_empty());
    finish(&[&server], &[&pc]);
}

#[test]
fn terms_and_languages_are_sent_in_the_form_of_the_contract() {
    let (server, pc) = (Server::start(), Computer::new());
    let app = pc.start();
    // Nothing that a server would refuse is accepted here: the owner would lose the word later.
    for term in ["", " \n ", &"x".repeat(201)] {
        let answer = app.ask(json!({"type": "vocab_save", "word": {"term": term}}));
        assert_eq!(answer["type"], "vocab_error", "{answer}");
        assert!(!answer["text"].as_str().unwrap().is_empty());
    }
    app.save(json!({"term": "  “take\n off”, ", "source": "en", "target": "uk"}));
    app.save(
        json!({"term": "saudade", "translation": "longing", "source": "pt-BR", "target": "en"}),
    );
    app.save(json!({"term": "Ünbekannt", "source": "auto", "target": "auto"}));
    app.save(json!({
        "term": "long", "source": "en", "target": "zh-Hans", "translation": "长",
        "context": "ї".repeat(3000), "definition": "ї".repeat(3000), "title": "ї".repeat(3000),
    }));
    app.save(json!({"term": "don't", "source": "en", "target": "uk", "translation": ""}));
    // The same word by the contract: case, apostrophe and region do not count.
    assert_eq!(app.find("Don’t")["saved"], true);
    let british =
        json!({"type": "vocab_find", "term": "take off", "source": "en-GB", "target": "uk"});
    assert_eq!(app.ask(british)["saved"], true);

    app.connect(&server.connection(KEY));
    assert_eq!(server.until_word("take off")["source_lang"], "en");
    let regional = server.until_word("saudade");
    assert_eq!(regional["source_lang"], "pt-br");
    assert_eq!(server.until_word("Ünbekannt")["source_lang"], "und");
    let long = server.until_word("long");
    assert_eq!(long["target_lang"], "zh-hans");
    assert!(long["context_sentence"].as_str().unwrap().starts_with('ї'));
    let short = server.until_word("don't");
    assert!(short["translation"].is_null());
    app.settled();
    app.quit();
    finish(&[&server], &[&pc]);
}

/// A translation service (LibreTranslate's form) for this computer. It finds `language` and answers
/// everything with `translation`. Returns what it was asked.
fn translator(pc: &Computer, language: &str, translation: &str) -> Arc<Mutex<Vec<Value>>> {
    let service = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    let endpoint = format!("http://{}", service.local_addr().unwrap());
    let answer = json!({
        "translatedText": translation,
        "detectedLanguage": {"language": language, "confidence": 90},
    });
    let answer = answer.to_string();
    let questions: Arc<Mutex<Vec<Value>>> = Arc::default();
    let asked = questions.clone();
    std::thread::spawn(move || {
        for mut stream in service.incoming().flatten() {
            asked.lock().unwrap().push(server::read_json(&stream));
            let _ = write!(
                stream,
                "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{answer}",
                answer.len()
            );
        }
    });
    fs::create_dir_all(pc.path("config/ranslator")).unwrap();
    fs::write(
        pc.path("config/ranslator/config.json"),
        json!({"provider": "libretranslate", "endpoint": endpoint}).to_string(),
    )
    .unwrap();
    questions
}

#[test]
fn a_word_picked_from_a_sentence_is_translated_and_not_recorded() {
    let pc = Computer::new();
    let asked = translator(&pc, "en", "ретельний");
    let app = pc.start();
    let answer = app.ask(json!({
        "type": "vocab_translate", "term": "thorough", "source": "en", "target": "uk",
    }));
    assert_eq!(answer["type"], "vocab_translation", "{answer}");
    assert_eq!(answer["term"], "thorough");
    assert_eq!(answer["translation"], "ретельний");
    assert_eq!(
        (&answer["source"], &answer["target"]),
        (&json!("en"), &json!("uk"))
    );
    assert_eq!(asked.lock().unwrap()[0]["q"], "thorough");
    assert_eq!(app.find("thorough")["saved"], false);
    app.quit();
    assert!(pc.files_with("ретельний").is_empty(), "It is in a file");
    finish(&[], &[&pc]);
}

/// Save was pressed and the popup closed while the translation was still on its way.
#[test]
fn a_word_saved_before_its_translation_gets_it_all_the_same() {
    let (server, pc) = (Server::start(), Computer::new());
    let asked = translator(&pc, "de", "мобільний телефон");
    let app = pc.connected(&server);
    let complete = |id: &str, term: &str| {
        app.tell(json!({
            "type": "vocab_complete", "word_id": id, "term": term, "source": "", "target": "uk",
        }));
    };
    // Nobody has said yet that it is German.
    let id = app.save(json!({"term": "Handy"}));
    assert_eq!(server.until_word("Handy")["source_lang"], "und");
    complete(&id, "Handy");
    let word = server.until("the word is complete", |state| {
        state
            .word("Handy")
            .filter(|word| !word["translation"].is_null())
    });
    assert_eq!(word["translation"], "мобільний телефон");
    assert_eq!(
        (&word["source_lang"], &word["target_lang"]),
        (&json!("de"), &json!("uk"))
    );

    // What the owner has written stays, and so does a word they have removed since.
    let corrected = app.save(json!({"term": "Gift", "source": "de"}));
    app.translate_as(&corrected, "отрута");
    let removed = app.save(json!({"term": "Rat", "source": "de"}));
    app.ask(json!({"type": "vocab_remove", "word_id": removed}));
    complete(&corrected, "Gift");
    complete(&removed, "Rat");
    let deadline = Instant::now() + PATIENCE;
    while asked.lock().unwrap().len() < 3 {
        assert!(Instant::now() < deadline, "In vain: both are asked for");
        std::thread::sleep(Duration::from_millis(20));
    }
    std::thread::sleep(Duration::from_millis(300));
    let found = |term: &str| {
        app.ask(json!({"type": "vocab_find", "term": term, "source": "de", "target": "uk"}))
    };
    assert_eq!(found("Gift")["translation"], "отрута");
    assert_eq!(found("Rat")["saved"], false);
    app.settled();
    assert!(server.lock().word("Rat").is_none());
    app.quit();
    finish(&[&server], &[&pc]);
}

#[test]
fn the_connection_can_come_from_the_environment() {
    let (server, mut pc) = (Server::start(), Computer::new());
    pc.environment = vec![
        (vocab::URL_VARIABLE, server.url()),
        (vocab::TOKEN_VARIABLE, KEY.into()),
    ];
    let app = pc.start();
    app.save(word("thorough"));
    server.until_word("thorough");
    assert_eq!(app.settled()["connected"], true);
    assert_eq!(pc.doctor()["connected"], true);
    app.quit();
    assert!(!pc.key_file().exists());
    finish(&[&server], &[&pc]);
}

#[test]
fn disconnecting_keeps_the_words_and_another_server_gets_them_all() {
    let (first, second, pc) = (Server::start(), Server::start(), Computer::new());
    // The other server has words of its own, and its cursors look like those of the first.
    second.phone(json!([phone_word(&uuid(), "already there", 60)]));
    let app = pc.connected(&first);
    app.save(word("thorough"));
    first.until_word("thorough");
    app.settled();
    // As it comes out of a browser on another system, with an empty line before it.
    let pasted = |server: &Server| {
        let lines = server.connection(KEY).replace('\n', "\r\n");
        format!("\r\n  {lines}\r\n")
    };
    app.tell(json!({"type": "vocab_disconnect"}));
    let off = app.connection("disconnected", |c| c["connected"] == false);
    assert_eq!(off["state"], "off");
    assert_eq!(off["words"], 1);
    assert!(!pc.key_file().exists());
    let asked = first.lock().requests.len();
    app.save(word("through"));
    app.connect(&pasted(&second));
    second.until_word("through");
    second.until_word("thorough");
    app.connection("the words of the other server are here", |c| {
        c["words"] == 3
    });
    app.settled();
    assert_eq!(first.lock().requests.len(), asked);
    app.quit();
    finish(&[&first, &second], &[&pc]);
}
