//! A vocabulary server on 127.0.0.1 for `tests/vocab_sync.rs`. It keeps the rules of the
//! vocabulary sync contract, v1, and was written from the contract alone, without looking at the
//! code of the real server or of Ranslator's client.
//!
//! It answers as the contract says, also to a request that is wrong. A real server forgives a
//! client a lot: a language tag in capitals counts as unknown, a time without milliseconds is
//! still a time. What the contract forbids is noted here as a complaint besides, and every test
//! ends by asking for complaints, so that a careless client does not pass.
//!
//! The JSON files beside this one are the examples of the contract, word for word.
use serde_json::{Value, json};
use std::{
    collections::{BTreeMap, BTreeSet, VecDeque},
    io::{BufRead, BufReader, Read, Write},
    net::{SocketAddr, TcpListener, TcpStream},
    sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError},
    thread::JoinHandle,
    time::{Duration, Instant},
};
use time::{OffsetDateTime, format_description, format_description::well_known::Rfc3339};
use unicode_normalization::UnicodeNormalization;

/// How long a test waits for something that has to happen by itself. Longer than the first pause
/// after a failure (30 seconds).
pub const PATIENCE: Duration = Duration::from_secs(45);
const PATH: &str = "/api/vocab/sync";
/// The key every server starts with, and its name in the owner's settings.
pub const KEY: &str = "study_fixture-key-one";
pub const KEY_LABEL: &str = "Ranslator on the PC";

const MAX_BODY: usize = 1024 * 1024;
const MAX_WORDS: usize = 100;
const MAX_REVIEWS: usize = 500;
const PAGE: usize = 200;
const REQUESTS_A_MINUTE: usize = 60;
const NEW_PER_DAY: usize = 10;
/// A clock that is further ahead is not believed.
const CLOCK_AHEAD_MS: i64 = 5 * 60 * 1000;
/// Cursors are large from the start, like those of the real server: a client that squeezes them
/// into 32 bits or into a fraction comes back with one that was never given.
const FIRST_CURSOR: i64 = 1_798_270_280_405;

/// Texts of a word that may be empty, and how many characters are kept.
const TEXTS: [(&str, usize); 6] = [
    ("translation", 500),
    ("ipa", 200),
    ("part_of_speech", 40),
    ("definition", 1000),
    ("context_sentence", 1000),
    ("source_title", 200),
];
/// Where a word was met is one thing: sentence, title and address stay together.
const PLACE: [&str; 3] = ["context_sentence", "source_title", "source_url"];
/// Sounds the server makes by rule for a word that came without any, as Study does.
const SOUNDS: [(&str, &str, &str); 1] = [("en", "ubiquitous", "juːˈbɪkwɪtəs")];

pub fn now() -> i64 {
    (OffsetDateTime::now_utc().unix_timestamp_nanos() / 1_000_000) as i64
}
/// A time as the server writes it: UTC with milliseconds and `Z`.
pub fn stamp(at: i64) -> String {
    let format = format_description::parse(
        "[year]-[month]-[day]T[hour]:[minute]:[second].[subsecond digits:3]Z",
    )
    .unwrap();
    OffsetDateTime::from_unix_timestamp_nanos(i128::from(at) * 1_000_000)
        .unwrap()
        .format(&format)
        .unwrap()
}
/// ISO 8601 in UTC with `Z`. Anything finer than a millisecond is lost, as in JavaScript.
pub fn read_stamp(text: &str) -> Option<i64> {
    text.ends_with('Z').then_some(())?;
    let time = OffsetDateTime::parse(text, &Rfc3339).ok()?;
    Some((time.unix_timestamp_nanos() / 1_000_000) as i64)
}

/// A new id as a device makes it (UUID, version 4).
pub fn uuid() -> String {
    let mut bytes = [0u8; 16];
    getrandom::fill(&mut bytes).unwrap();
    bytes[6] = bytes[6] & 0x0f | 0x40;
    bytes[8] = bytes[8] & 0x3f | 0x80;
    let hex: String = bytes.iter().map(|byte| format!("{byte:02x}")).collect();
    [
        &hex[..8],
        &hex[8..12],
        &hex[12..16],
        &hex[16..20],
        &hex[20..],
    ]
    .join("-")
}
fn is_uuid(text: &str) -> bool {
    text.split('-').map(str::len).eq([8, 4, 4, 4, 12])
        && text
            .bytes()
            .all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f' | b'-'))
}
/// BCP 47 in lower case: `en`, `uk`, `pt-br`.
fn is_tag(text: &str) -> bool {
    let mut parts = text.split('-');
    text.len() <= 35
        && parts.next().is_some_and(|language| {
            (2..=3).contains(&language.len()) && language.bytes().all(|b| b.is_ascii_lowercase())
        })
        && parts.all(|part| {
            (1..=8).contains(&part.len())
                && part.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'z'))
        })
}
fn is_client_id(text: &str) -> bool {
    (3..=64).contains(&text.len())
        && text
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'-'))
}
/// Punctuation that does not belong to a word when it stands around it.
fn around_a_word(c: char) -> bool {
    c.is_whitespace() || ".,;:!?…\"“”„«»()[]{}—–-'‘’".contains(c)
}
fn language(tag: &str) -> &str {
    tag.split('-').next().unwrap_or(tag)
}
fn cut(text: &str, limit: usize) -> String {
    text.chars().take(limit).collect()
}

/// One field of a word and when it was decided.
#[derive(Clone)]
struct Field {
    value: Value,
    at: i64,
}

#[derive(Clone)]
struct Word {
    id: String,
    fields: BTreeMap<&'static str, Field>,
    /// The sounds were made by rule and may be wrong.
    ipa_made: bool,
    created_at: i64,
    times_met: u64,
    more_contexts: Vec<Value>,
    reviews: BTreeMap<String, i64>,
    /// The place in the order in which the words reached the server.
    arrived: usize,
    /// The cursor of the last change.
    changed: i64,
}
impl Word {
    fn get(&self, name: &str) -> &Value {
        self.fields
            .get(name)
            .map_or(&Value::Null, |field| &field.value)
    }
    fn text(&self, name: &str) -> &str {
        self.get(name).as_str().unwrap_or_default()
    }
    fn removed(&self) -> bool {
        !self.get("deleted_at").is_null()
    }
    fn updated_at(&self) -> i64 {
        let newest = self.fields.values().map(|field| field.at).max();
        newest.unwrap_or(self.created_at)
    }
    /// What makes two words the same: the term as the contract compares it, and both languages.
    fn sameness(&self) -> (String, String, Option<String>) {
        let source = language(self.text("source_lang")).to_owned();
        let straight = self.text("term").nfkc().map(|c| match c {
            '’' | '‘' | 'ʼ' | '`' => '\'',
            c => c,
        });
        let line = straight.collect::<String>();
        let line = line.split_whitespace().collect::<Vec<_>>().join(" ");
        let term = line.trim_matches(around_a_word);
        let term = match source.as_str() {
            "de" => term.to_owned(),
            _ => term.to_lowercase(),
        };
        let target = self.get("target_lang").as_str().map(language);
        (source, term, target.map(str::to_owned))
    }
    fn is_same(&self, other: &Self) -> bool {
        let (source, term, target) = self.sameness();
        let (other_source, other_term, other_target) = other.sameness();
        source == other_source
            && term == other_term
            && (target == other_target || target.is_none() || other_target.is_none())
    }
    /// Takes a field that was changed `at` this time, if nothing newer has decided it.
    fn decide(&mut self, name: &'static str, value: &Value, at: i64, made: bool) -> bool {
        let newer = self.fields.get(name).is_none_or(|field| at > field.at);
        let taken = if name == "ipa" && !self.get("ipa").is_null() && !value.is_null() {
            match (self.ipa_made, made) {
                (true, false) => true,
                (false, true) => false,
                _ => newer,
            }
        } else {
            newer
        };
        if taken {
            let value = value.clone();
            self.fields.insert(name, Field { value, at });
            if name == "ipa" {
                self.ipa_made = made;
            }
        }
        taken
    }
    /// The same word, saved once more: what is empty here is filled from it, what is filled stays.
    fn absorb(&mut self, other: &Word) {
        for name in ["translation", "target_lang", "part_of_speech", "definition"] {
            if self.get(name).is_null()
                && let Some(field) = other.fields.get(name)
            {
                self.fields.insert(name, field.clone());
            }
        }
        if !other.get("ipa").is_null()
            && (self.get("ipa").is_null() || self.ipa_made && !other.ipa_made)
        {
            self.fields.insert("ipa", other.fields["ipa"].clone());
            self.ipa_made = other.ipa_made;
        }
        if PLACE.iter().all(|name| self.get(name).is_null()) {
            for name in PLACE {
                if let Some(field) = other.fields.get(name) {
                    self.fields.insert(name, field.clone());
                }
            }
        } else if !other.get("context_sentence").is_null() {
            self.meet(json!({
                "sentence": other.get("context_sentence"),
                "source_app": other.get("source_app"),
                "source_title": other.get("source_title"),
                "source_url": other.get("source_url"),
                "met_at": stamp(other.created_at),
            }));
        }
        for context in other.more_contexts.iter().rev() {
            self.meet(context.clone());
        }
        self.reviews.extend(other.reviews.clone());
        self.times_met += other.times_met;
    }
    /// Keeps one more sentence, the newest first.
    fn meet(&mut self, context: Value) {
        let known = |sentence: &Value| {
            self.get("context_sentence") == sentence
                || self
                    .more_contexts
                    .iter()
                    .any(|kept| kept["sentence"] == *sentence)
        };
        if !known(&context["sentence"]) {
            self.more_contexts.insert(0, context);
            self.more_contexts.truncate(10);
        }
    }
    fn answer(&self) -> Value {
        json!({
            "id": self.id,
            "term": self.get("term"),
            "translation": self.get("translation"),
            "source_lang": self.get("source_lang"),
            "target_lang": self.get("target_lang"),
            "ipa": self.get("ipa"),
            "part_of_speech": self.get("part_of_speech"),
            "definition": self.get("definition"),
            "context_sentence": self.get("context_sentence"),
            "source_app": self.get("source_app"),
            "source_title": self.get("source_title"),
            "source_url": self.get("source_url"),
            "known": self.get("known").as_bool().unwrap_or(false),
            "created_at": stamp(self.created_at),
            "updated_at": stamp(self.updated_at()),
            "deleted_at": self.get("deleted_at"),
            "times_met": self.times_met,
            "ipa_made": self.ipa_made,
            "more_contexts": self.more_contexts,
            "card": self.card(),
        })
    }
    /// Not a schedule, only its form: a client must not compute one, it takes what it is given.
    /// The numbers after one review are those of the contract's example.
    fn card(&self) -> Value {
        let times = || self.reviews.values().copied();
        match (times().min(), times().max()) {
            (Some(first), Some(last)) => json!({
                "state": "learning",
                "due_at": stamp(last + 10 * 60 * 1000),
                "stability": 2.3065,
                "difficulty": 2.11810397,
                "reps": self.reviews.len(),
                "lapses": 0,
                "learning_step": 1,
                "first_review_at": stamp(first),
                "last_review_at": stamp(last),
                "next_sec": {"again": 60, "hard": 360, "good": 172800, "easy": 345600},
            }),
            _ => json!({
                "state": "new",
                "due_at": stamp(self.created_at),
                "stability": 0,
                "difficulty": 0,
                "reps": 0,
                "lapses": 0,
                "learning_step": 0,
                "first_review_at": null,
                "last_review_at": null,
                "next_sec": {"again": 60, "hard": 360, "good": 600, "easy": 691200},
            }),
        }
    }
}

/// A word as it came in a request, after the form of every field was checked.
struct Sent {
    id: String,
    at: i64,
    created_at: Option<i64>,
    ipa_made: bool,
    fields: BTreeMap<&'static str, Value>,
}

/// An id that was merged away.
#[derive(Clone)]
struct Gone {
    into: String,
    /// The time of what had been sent for it: the same request once more changes nothing.
    taken: i64,
    /// Whether its save still counts, and when that was decided.
    counts: bool,
    decided: i64,
}

/// Everything the server knows about the owner's words. A clone of it is a backup.
#[derive(Clone)]
pub struct Vocabulary {
    words: BTreeMap<String, Word>,
    merged: BTreeMap<String, Gone>,
    arrivals: usize,
    /// The newest change.
    cursor: i64,
    /// Cursors go up like a clock: a restored backup does not give an old one to a new change.
    clock: i64,
    /// Every cursor that a client has received from this server, as far as it remembers.
    given: BTreeSet<i64>,
}
impl Vocabulary {
    fn new() -> Self {
        Self {
            words: BTreeMap::new(),
            merged: BTreeMap::new(),
            arrivals: 0,
            cursor: FIRST_CURSOR,
            clock: FIRST_CURSOR,
            given: BTreeSet::new(),
        }
    }
    /// The id a word has today.
    fn today(&self, id: &str) -> String {
        let mut id = id.to_owned();
        while let Some(gone) = self.merged.get(&id) {
            id = gone.into.clone();
        }
        id
    }
    fn merge(&mut self, id: String, into: &str, taken: i64) {
        let gone = Gone {
            into: into.into(),
            taken,
            counts: true,
            decided: taken,
        };
        self.merged.insert(id, gone);
    }
    fn change(&mut self, id: &str) {
        self.clock += 1;
        self.cursor = self.clock;
        self.words.get_mut(id).unwrap().changed = self.cursor;
    }
    fn twin(&self, word: &Word) -> Option<String> {
        let twin = self
            .words
            .values()
            .find(|other| other.id != word.id && !other.removed() && other.is_same(word))?;
        Some(twin.id.clone())
    }
    fn take(&mut self, mut sent: Sent, edited_goes: bool) -> Value {
        if let Some(gone) = self.merged.get(&sent.id) {
            // The same request once more is not a second save, and not an edit either.
            let repeated = sent.at <= gone.taken;
            let stayed = self.today(&sent.id);
            if !repeated {
                if let Some(removed) = sent.fields.remove("deleted_at") {
                    self.count(&sent.id, &stayed, removed.is_null(), sent.at);
                }
                self.edit(&stayed, &sent);
            }
            return json!({"id": sent.id, "status": "merged", "word_id": stayed});
        }
        if !self.words.contains_key(&sent.id) {
            return self.add(sent);
        }
        if !self.edit(&sent.id, &sent) {
            return json!({"id": sent.id, "status": "duplicate"});
        }
        match self.unite(&sent.id, edited_goes) {
            Some(stayed) if stayed == sent.id => json!({"id": sent.id, "status": "merged"}),
            Some(stayed) => json!({"id": sent.id, "status": "merged", "word_id": stayed}),
            None => json!({"id": sent.id, "status": "stored"}),
        }
    }
    /// Only a removal does not go on to the word that stayed: it takes back the save that was made
    /// under this id, and nothing else.
    fn count(&mut self, id: &str, stayed: &str, counts: bool, at: i64) {
        let gone = self.merged.get_mut(id).unwrap();
        if at <= gone.decided {
            return;
        }
        gone.decided = at;
        if std::mem::replace(&mut gone.counts, counts) != counts {
            let word = self.words.get_mut(stayed).unwrap();
            word.times_met = if counts {
                word.times_met + 1
            } else {
                word.times_met - 1
            };
            self.change(stayed);
        }
    }
    fn add(&mut self, sent: Sent) -> Value {
        let missing: Vec<_> = [
            ("term", sent.fields.contains_key("term")),
            ("source_lang", sent.fields.contains_key("source_lang")),
            ("source_app", sent.fields.contains_key("source_app")),
            ("created_at", sent.created_at.is_some()),
        ]
        .into_iter()
        .filter(|(_, there)| !there)
        .map(|(name, _)| format!("{name}: missing"))
        .collect();
        if !missing.is_empty() {
            return json!({"id": sent.id, "status": "invalid", "issues": missing});
        }
        let mut word = Word {
            id: sent.id.clone(),
            fields: BTreeMap::new(),
            ipa_made: sent.ipa_made,
            created_at: sent.created_at.unwrap(),
            times_met: 1,
            more_contexts: vec![],
            reviews: BTreeMap::new(),
            arrived: self.arrivals,
            changed: 0,
        };
        for (name, value) in sent.fields {
            word.fields.insert(name, Field { value, at: sent.at });
        }
        // A removed word does not count: saving it again makes a new one.
        if !word.removed()
            && let Some(stayed) = self.twin(&word)
        {
            let other = self.words.get_mut(&stayed).unwrap();
            other.absorb(&word);
            // Whoever saves a word again has not remembered it.
            other.decide("known", &json!(false), sent.at, false);
            self.change(&stayed);
            self.merge(sent.id.clone(), &stayed, sent.at);
            return json!({"id": sent.id, "status": "merged", "word_id": stayed});
        }
        self.arrivals += 1;
        self.words.insert(sent.id.clone(), word);
        self.sound(&sent.id);
        self.change(&sent.id);
        json!({"id": sent.id, "status": "stored"})
    }
    /// Whether anything in the word changed.
    fn edit(&mut self, id: &str, sent: &Sent) -> bool {
        let word = self.words.get_mut(id).unwrap();
        let letters = |word: &Word| ["term", "source_lang"].map(|name| word.get(name).clone());
        let before = letters(word);
        let mut changed = false;
        for (name, value) in &sent.fields {
            changed |= word.decide(name, value, sent.at, sent.ipa_made);
        }
        // Sounds made by rule belong to the letters they were made from.
        if letters(word) != before && word.ipa_made && !sent.fields.contains_key("ipa") {
            let (value, at) = (Value::Null, sent.at);
            word.fields.insert("ipa", Field { value, at });
            word.ipa_made = false;
        }
        if changed {
            self.sound(id);
            self.change(id);
        }
        changed
    }
    /// Fills in sounds where there are none.
    fn sound(&mut self, id: &str) {
        let word = self.words.get_mut(id).unwrap();
        let (source, term, _) = word.sameness();
        let sound = SOUNDS.iter().find(|s| s.0 == source && s.1 == term);
        if let Some((_, _, ipa)) = sound
            && word.get("ipa").is_null()
        {
            let at = word.updated_at();
            let value = json!(ipa);
            word.fields.insert("ipa", Field { value, at });
            word.ipa_made = true;
        }
    }
    /// An edit or an Undo can make a word the same as another one. Returns the id that stays: the
    /// word that was here first, unless a test asks for the edited one to go.
    fn unite(&mut self, id: &str, edited_goes: bool) -> Option<String> {
        let word = &self.words[id];
        if word.removed() {
            return None;
        }
        let twin = self.twin(word)?;
        let (stays, goes) = if edited_goes || self.words[&twin].arrived < word.arrived {
            (twin, id.to_owned())
        } else {
            (id.to_owned(), twin)
        };
        let gone = self.words[&goes].clone();
        self.words.get_mut(&stays).unwrap().absorb(&gone);
        let at = gone.updated_at() + 1;
        let removed = json!(stamp(now()));
        let word = self.words.get_mut(&goes).unwrap();
        word.decide("deleted_at", &removed, at, false);
        self.change(&goes);
        self.change(&stays);
        self.merge(goes, &stays, at);
        Some(stays)
    }
    fn review(&mut self, sent: &Value) -> Value {
        let id = sent["id"].as_str().unwrap_or_default();
        let word_id = sent["word_id"].as_str().unwrap_or_default();
        let at = sent["reviewed_at"].as_str().and_then(read_stamp);
        let issues: Vec<_> = [
            ("id: a UUID in lower case", is_uuid(id)),
            ("word_id: a UUID in lower case", is_uuid(word_id)),
            (
                "rating: again, hard, good or easy",
                ["again", "hard", "good", "easy"]
                    .contains(&sent["rating"].as_str().unwrap_or_default()),
            ),
            ("reviewed_at: a time with Z", at.is_some()),
        ]
        .into_iter()
        .filter(|(_, right)| !right)
        .map(|(issue, _)| issue)
        .collect();
        if !issues.is_empty() {
            return json!({"id": sent["id"], "status": "invalid", "issues": issues});
        }
        let stayed = self.today(word_id);
        let Some(word) = self.words.get_mut(&stayed) else {
            return json!({"id": id, "status": "unknown_word"});
        };
        let status = match word.reviews.insert(id.to_owned(), at.unwrap()) {
            Some(_) => "duplicate",
            None => "stored",
        };
        self.change(&stayed);
        if stayed == word_id {
            json!({"id": id, "status": status})
        } else {
            json!({"id": id, "status": status, "word_id": stayed})
        }
    }
}

/// What goes wrong with the next sync.
pub enum Trouble {
    /// It is carried out, and the connection breaks before the answer.
    LoseAnswer,
    /// It is carried out, and the answer breaks off in the middle.
    CutAnswer,
    /// It is not carried out: a proxy in front of the server answers with a page.
    Page(u16),
    /// 429 with this many seconds to wait.
    Busy(u64),
    /// It is sent on to another address.
    Redirect(String),
}

struct Key {
    label: String,
    created_at: i64,
    expires_at: Option<i64>,
    refused: bool,
    /// The one device that uses this key, by its first `client_id`.
    client: Option<String>,
    used: Vec<Instant>,
}

/// A request of the client under test, with its answer.
pub struct Request {
    pub method: String,
    pub body: Value,
    pub status: u16,
    pub answer: Value,
}
impl Request {
    pub fn words(&self) -> &[Value] {
        self.body["words"].as_array().map_or(&[], Vec::as_slice)
    }
    pub fn cursor(&self) -> i64 {
        self.body["cursor"].as_i64().unwrap_or(-1)
    }
}

pub struct State {
    vocabulary: Vocabulary,
    keys: BTreeMap<String, Key>,
    /// Cursors that each client has received.
    given: BTreeMap<String, BTreeSet<i64>>,
    pub requests: Vec<Request>,
    complaints: Vec<String>,
    troubles: VecDeque<Trouble>,
    /// Nobody answers at this address.
    offline: bool,
    /// Syncs are carried out, and after this many further answers the next ones wait.
    held_after: Option<usize>,
    pub holding: usize,
    /// How many tries met no server while it was offline.
    pub missed: usize,
    /// Terms that are answered with `invalid` and this issue, whatever the contract says.
    refused_terms: BTreeMap<String, &'static str>,
    edited_goes: bool,
    /// Whether it notices a cursor that it cannot have given.
    knows_cursors: bool,
    page: usize,
    max_body: usize,
    stopping: bool,
}

impl State {
    fn new() -> Self {
        Self {
            vocabulary: Vocabulary::new(),
            keys: BTreeMap::new(),
            given: BTreeMap::new(),
            requests: vec![],
            complaints: vec![],
            troubles: VecDeque::new(),
            offline: false,
            held_after: None,
            holding: 0,
            missed: 0,
            refused_terms: BTreeMap::new(),
            edited_goes: false,
            knows_cursors: true,
            page: PAGE,
            max_body: MAX_BODY,
            stopping: false,
        }
    }
    /// The words that are not removed, as an answer would show them.
    pub fn words(&self) -> Vec<Value> {
        let words = self.vocabulary.words.values();
        words
            .filter(|word| !word.removed())
            .map(Word::answer)
            .collect()
    }
    /// The one live word with this term.
    pub fn word(&self, term: &str) -> Option<Value> {
        let found: Vec<_> = self
            .words()
            .into_iter()
            .filter(|word| word["term"] == term)
            .collect();
        assert!(found.len() < 2, "{term:?} is there twice: {found:#?}");
        found.into_iter().next()
    }
    /// A word by its id, also a removed one.
    pub fn by_id(&self, id: &str) -> Option<Value> {
        let id = self.vocabulary.today(id);
        self.vocabulary.words.get(&id).map(Word::answer)
    }
    /// The syncs, without the questions whether the key is good.
    pub fn syncs(&self) -> impl DoubleEndedIterator<Item = &Request> {
        let requests = self.requests.iter();
        requests.filter(|request| request.method == "POST")
    }
    /// Every word and edit that was sent, repeats included.
    pub fn sent(&self) -> impl Iterator<Item = &Value> {
        self.syncs().flat_map(Request::words)
    }
    fn complain(&mut self, complaint: impl Into<String>) {
        let complaint = complaint.into();
        if !self.complaints.contains(&complaint) {
            self.complaints.push(complaint);
        }
    }

    /// Reads a word of a request, or says what is wrong with it. Never repeats what was sent.
    fn read(&mut self, item: &Value, now: i64) -> Result<Sent, Vec<String>> {
        let mut issues = vec![];
        let mut fields = BTreeMap::new();
        let id = item["id"].as_str().unwrap_or_default().to_owned();
        if !is_uuid(&id) {
            issues.push("id: a UUID in lower case".into());
        }
        let time = |name: &str, issues: &mut Vec<String>| {
            let at = item[name].as_str().and_then(read_stamp);
            if at.is_none() && !item[name].is_null() {
                issues.push(format!("{name}: a time with Z"));
            }
            at.map(|at| if at > now + CLOCK_AHEAD_MS { now } else { at })
        };
        let at = time("updated_at", &mut issues);
        if item["updated_at"].is_null() {
            issues.push("updated_at: missing".into());
        }
        let created_at = time("created_at", &mut issues);
        if let Some(value) = item.get("deleted_at") {
            let at = time("deleted_at", &mut issues);
            if value.is_null() || at.is_some() {
                fields.insert("deleted_at", json!(at.map(stamp)));
            }
        }
        match item.get("term") {
            None => (),
            Some(Value::String(term)) if term.trim().is_empty() => {
                issues.push("term: empty".into());
            }
            Some(Value::String(term)) if term.chars().count() > 200 => {
                issues.push("term: at most 200".into());
            }
            Some(Value::String(term)) => {
                if term.contains(['\n', '\r']) || term.trim_matches(around_a_word) != term {
                    self.complain("term: not one line without spaces and punctuation around it");
                }
                let line = term.split_whitespace().collect::<Vec<_>>().join(" ");
                fields.insert("term", json!(line));
            }
            Some(_) => issues.push("term: not a text".into()),
        }
        for (name, limit) in TEXTS {
            match item.get(name) {
                None => (),
                Some(Value::Null) => {
                    fields.insert(name, Value::Null);
                }
                Some(Value::String(text)) => {
                    let text = cut(text.trim(), limit);
                    let value = if text.is_empty() {
                        Value::Null
                    } else {
                        json!(text)
                    };
                    fields.insert(name, value);
                }
                Some(_) => issues.push(format!("{name}: not a text")),
            }
        }
        // The language of a translation that is not there would keep the word apart from the same
        // word with another translation.
        let untranslated = item["translation"].as_str().is_none_or(str::is_empty);
        if item.get("term").is_some() && untranslated && item["target_lang"].is_string() {
            self.complain("target_lang: without a translation");
        }
        if let Some(ipa) = item["ipa"].as_str()
            && ipa.contains(['/', '[', ']'])
        {
            self.complain("ipa: with slashes or brackets");
        }
        match item.get("source_url") {
            None => (),
            Some(Value::String(url))
                if (url.starts_with("https://") || url.starts_with("http://"))
                    && url.chars().count() <= 1000 =>
            {
                fields.insert("source_url", json!(url));
            }
            Some(Value::Null | Value::String(_)) => {
                fields.insert("source_url", Value::Null);
            }
            Some(_) => issues.push("source_url: not a text".into()),
        }
        for name in ["source_lang", "target_lang"] {
            match item.get(name) {
                None => (),
                Some(Value::Null) if name == "target_lang" => {
                    fields.insert(name, Value::Null);
                }
                Some(Value::String(tag)) if is_tag(tag) => {
                    fields.insert(name, json!(tag));
                }
                Some(Value::String(_)) => {
                    self.complain(format!("{name}: not a language tag in lower case"));
                    fields.insert(name, json!("und"));
                }
                Some(_) => issues.push(format!("{name}: not a text")),
            }
        }
        match item.get("source_app") {
            None => (),
            Some(Value::String(app))
                if (1..=40).contains(&app.len())
                    && app
                        .bytes()
                        .all(|b| matches!(b, b'a'..=b'z' | b'0'..=b'9' | b'.' | b'_' | b'-')) =>
            {
                fields.insert("source_app", json!(app));
            }
            Some(_) => issues.push("source_app: letters a-z0-9._-".into()),
        }
        match item.get("known") {
            None => (),
            Some(Value::Bool(known)) => {
                fields.insert("known", json!(known));
            }
            Some(_) => issues.push("known: true or false".into()),
        }
        let ipa_made = match item.get("ipa_made") {
            None => false,
            Some(Value::Bool(made)) => {
                if *made && item["ipa"].as_str().unwrap_or_default().is_empty() {
                    self.complain("ipa_made: without ipa");
                }
                *made
            }
            Some(_) => {
                issues.push("ipa_made: true or false".into());
                false
            }
        };
        // An edit names the word by its id only.
        let whole_second = item["updated_at"]
            .as_str()
            .is_some_and(|t| !t.contains('.'));
        if item.get("term").is_none() && whole_second {
            self.complain("updated_at: the time of an edit without milliseconds");
        }
        let refused = item["term"].as_str();
        if let Some(issue) = refused.and_then(|term| self.refused_terms.get(term)) {
            issues.push((*issue).into());
        }
        match at {
            Some(at) if issues.is_empty() => Ok(Sent {
                id,
                at,
                created_at,
                ipa_made,
                fields,
            }),
            _ => Err(issues),
        }
    }

    /// `POST /api/vocab/sync`: takes what was sent, and gives back what changed.
    fn sync(&mut self, request: &Value) -> (u16, Value) {
        let mut issues = vec![];
        let client = request["client_id"].as_str().unwrap_or_default().to_owned();
        if !is_client_id(&client) {
            issues.push("client_id: [A-Za-z0-9_-]{3,64}");
        }
        let cursor = request["cursor"].as_i64().filter(|cursor| *cursor >= 0);
        if cursor.is_none() {
            issues.push("cursor: a whole number");
        }
        let list = |name: &str| match &request[name] {
            Value::Null => Some(vec![]),
            Value::Array(items) => Some(items.clone()),
            _ => None,
        };
        let (words, reviews) = (list("words"), list("reviews"));
        match &words {
            None => issues.push("words: not a list"),
            Some(words) if words.len() > MAX_WORDS => issues.push("words: at most 100"),
            _ => (),
        }
        match &reviews {
            None => issues.push("reviews: not a list"),
            Some(reviews) if reviews.len() > MAX_REVIEWS => issues.push("reviews: at most 500"),
            _ => (),
        }
        if !issues.is_empty() {
            self.complain(format!("a request the server cannot use: {issues:?}"));
            return (400, json!({"error": "invalid", "issues": issues}));
        }
        let now = now();
        let mut cursor = cursor.unwrap();
        let given = self.given.entry(client.clone()).or_default();
        if cursor != 0 && !given.contains(&cursor) {
            self.complain(format!("cursor: {cursor} was never given to this client"));
        }
        // This server was restored from a backup and has forgotten what was saved since then.
        let forgot = cursor != 0 && self.knows_cursors && !self.vocabulary.given.contains(&cursor);
        if forgot {
            cursor = 0;
        }

        let mut results = (vec![], vec![]);
        for item in words.unwrap() {
            results.0.push(match self.read(&item, now) {
                Ok(sent) => self.vocabulary.take(sent, self.edited_goes),
                Err(issues) => json!({"id": item["id"], "status": "invalid", "issues": issues}),
            });
        }
        for item in reviews.unwrap() {
            results.1.push(self.vocabulary.review(&item));
        }
        let mut answer = json!({
            "ok": true,
            "server_time": stamp(now),
            "results": {"words": results.0, "reviews": results.1},
            "words": [],
            "cursor": cursor,
            "more": false,
            "settings": {"new_per_day": NEW_PER_DAY},
            "key_expires_at": null,
        });
        if request["pull"] != false {
            let words = self.vocabulary.words.values();
            let mut changed: Vec<_> = words.filter(|word| word.changed > cursor).collect();
            changed.sort_by_key(|word| word.changed);
            let more = changed.len() > self.page;
            changed.truncate(self.page);
            answer["cursor"] = match changed.last() {
                Some(last) if more => json!(last.changed),
                _ => json!(self.vocabulary.cursor),
            };
            answer["words"] = changed.into_iter().map(Word::answer).collect();
            answer["more"] = json!(more);
        }
        if forgot {
            answer["send_all"] = json!(true);
        }
        let cursor = answer["cursor"].as_i64().unwrap();
        self.vocabulary.given.insert(cursor);
        self.given.entry(client).or_default().insert(cursor);
        (200, answer)
    }

    fn key_check(&self, key: &Key) -> Value {
        let words = self.words();
        let due = |word: &&Value| {
            let at = word["card"]["due_at"].as_str().and_then(read_stamp);
            word["known"] == false && at.is_some_and(|at| at <= now())
        };
        let (new, answered): (Vec<_>, Vec<_>) = words
            .iter()
            .filter(due)
            .partition(|word| word["card"]["state"] == "new");
        json!({
            "ok": true,
            "words": words.len(),
            "due": answered.len() + new.len().min(NEW_PER_DAY),
            "key": {
                "label": key.label,
                "created_at": stamp(key.created_at),
                "expires_at": key.expires_at.map(stamp),
            },
        })
    }

    /// Answers one HTTP request.
    fn answer(&mut self, raw: &Raw) -> (u16, Value) {
        let bearer = raw.header("authorization").strip_prefix("Bearer ");
        let sent = bearer.unwrap_or_default().to_owned();
        // A key travels in its header and nowhere else.
        let elsewhere = String::from_utf8_lossy(&raw.body).contains("study_");
        if raw.target.contains("study_") || elsewhere {
            self.complain("a key outside the Authorization header");
        }
        if raw.target != PATH {
            self.complain(format!("a request to another address: {}", raw.target));
            return (404, json!({"error": "not_found"}));
        }
        let Some(mut key) = self.keys.remove(&sent) else {
            self.complain("a key that was never given out");
            return (401, json!({"error": "unauthorized"}));
        };
        let answer = self.answer_to(&mut key, raw);
        self.keys.insert(sent, key);
        answer
    }
    fn answer_to(&mut self, key: &mut Key, raw: &Raw) -> (u16, Value) {
        if key.refused || key.expires_at.is_some_and(|at| at <= now()) {
            return (401, json!({"error": "unauthorized"}));
        }
        key.used.retain(|at| at.elapsed() < Duration::from_secs(60));
        key.used.push(Instant::now());
        if key.used.len() > REQUESTS_A_MINUTE {
            self.complain("more than 60 requests a minute");
            return (429, json!({"error": "rate_limited", "retryAfterSec": 60}));
        }
        if raw.method == "GET" {
            return (200, self.key_check(key));
        }
        if raw.method != "POST" {
            self.complain(format!("a request with the method {}", raw.method));
            return (405, json!({"error": "method_not_allowed"}));
        }
        if raw.body.len() > self.max_body {
            return (413, json!({"error": "too_large"}));
        }
        if !raw.header("content-type").starts_with("application/json") {
            self.complain("a request that does not say it is JSON");
        }
        let Ok(request) = serde_json::from_slice::<Value>(&raw.body) else {
            self.complain("a request that is not JSON");
            return (
                400,
                json!({"error": "invalid", "issues": ["body: not JSON"]}),
            );
        };
        let client = request["client_id"].as_str().unwrap_or_default();
        match &key.client {
            Some(first) if first != client => {
                self.complain("client_id: another one than before from the same install");
            }
            Some(_) => (),
            None => key.client = Some(client.to_owned()),
        }
        let (status, mut answer) = self.sync(&request);
        if status == 200 {
            answer["key_expires_at"] = json!(key.expires_at.map(stamp));
            // A newer server knows more than this client.
            answer["from_a_newer_server"] = json!({"list": [1, "two"]});
            for word in answer["words"].as_array_mut().unwrap() {
                word["from_a_newer_server"] = json!([{"deep": null}]);
            }
        }
        (status, answer)
    }
}

/// An HTTP request as it came in.
struct Raw {
    method: String,
    target: String,
    headers: BTreeMap<String, String>,
    body: Vec<u8>,
}
impl Raw {
    fn header(&self, name: &str) -> &str {
        self.headers.get(name).map_or("", String::as_str)
    }
    fn read(stream: &TcpStream) -> Option<Self> {
        let mut input = BufReader::new(stream);
        let mut line = String::new();
        input.read_line(&mut line).ok()?;
        let mut parts = line.split_whitespace();
        let (method, target) = (parts.next()?.to_owned(), parts.next()?.to_owned());
        let mut headers = BTreeMap::new();
        loop {
            line.clear();
            input.read_line(&mut line).ok()?;
            match line.trim_end().split_once(':') {
                Some((name, value)) => {
                    headers.insert(name.to_ascii_lowercase(), value.trim().to_owned());
                }
                None => break,
            }
        }
        let mut raw = Self {
            method,
            target,
            headers,
            body: vec![],
        };
        if raw
            .header("transfer-encoding")
            .eq_ignore_ascii_case("chunked")
        {
            loop {
                line.clear();
                input.read_line(&mut line).ok()?;
                let size = usize::from_str_radix(line.split(';').next()?.trim(), 16).ok()?;
                let mut chunk = vec![0; size + 2];
                input.read_exact(&mut chunk).ok()?;
                if size == 0 {
                    break;
                }
                raw.body.extend_from_slice(&chunk[..size]);
            }
        } else {
            let length = raw.header("content-length").parse().unwrap_or(0);
            raw.body.resize(length, 0);
            input.read_exact(&mut raw.body).ok()?;
        }
        Some(raw)
    }
}

/// The JSON of a request to another service that a test plays itself.
pub fn read_json(stream: &TcpStream) -> Value {
    let raw = Raw::read(stream).expect("a request");
    serde_json::from_slice(&raw.body).expect("JSON")
}

struct Shared {
    state: Mutex<State>,
    changed: Condvar,
}
impl Shared {
    fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(PoisonError::into_inner)
    }
    fn serve(&self, mut stream: TcpStream) {
        let _ = stream.set_read_timeout(Some(Duration::from_secs(10)));
        {
            let mut state = self.lock();
            if state.offline || state.stopping {
                state.missed += 1;
                self.changed.notify_all();
                return;
            }
        }
        let Some(raw) = Raw::read(&stream) else {
            return;
        };
        let mut state = self.lock();
        let sync = raw.method == "POST";
        let trouble = if sync {
            state.troubles.pop_front()
        } else {
            None
        };
        let mut extra = String::new();
        let (status, answer) = match &trouble {
            Some(Trouble::Page(status)) => (*status, Value::Null),
            Some(Trouble::Busy(seconds)) => {
                extra = format!("Retry-After: {seconds}\r\n");
                let body = json!({"error": "rate_limited", "retryAfterSec": seconds});
                (429, body)
            }
            Some(Trouble::Redirect(address)) => {
                extra = format!("Location: {address}\r\n");
                (307, Value::Null)
            }
            _ => state.answer(&raw),
        };
        state.requests.push(Request {
            method: raw.method.clone(),
            body: serde_json::from_slice(&raw.body).unwrap_or_default(),
            status,
            answer: answer.clone(),
        });
        let waits = sync && state.held_after == Some(0);
        if sync && let Some(answers) = &mut state.held_after {
            *answers = answers.saturating_sub(1);
        }
        state.holding += usize::from(waits);
        self.changed.notify_all();
        while waits && state.held_after.is_some() && !state.stopping {
            state = self
                .changed
                .wait(state)
                .unwrap_or_else(PoisonError::into_inner);
        }
        state.holding -= usize::from(waits);
        drop(state);
        let (kind, body) = match answer {
            Value::Null => ("text/html", "<html><h1>Not the server</h1></html>".into()),
            answer => ("application/json", answer.to_string()),
        };
        let mut response = format!(
            "HTTP/1.1 {status} Fixture\r\nContent-Type: {kind}\r\nCache-Control: no-store\r\n\
             {extra}Content-Length: {}\r\nConnection: close\r\n\r\n",
            body.len()
        )
        .into_bytes();
        match trouble {
            Some(Trouble::LoseAnswer) => return,
            Some(Trouble::CutAnswer) => response.extend(&body.as_bytes()[..body.len() / 2]),
            _ => response.extend(body.as_bytes()),
        }
        // The client may be gone: some tests end it in the middle of a request.
        let _ = stream.write_all(&response);
    }
}

pub struct Server {
    address: SocketAddr,
    shared: Arc<Shared>,
    thread: Option<JoinHandle<()>>,
}
impl Server {
    pub fn start() -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let shared = Arc::new(Shared {
            state: Mutex::new(State::new()),
            changed: Condvar::new(),
        });
        let server = Self {
            address: listener.local_addr().unwrap(),
            shared: shared.clone(),
            thread: Some(std::thread::spawn(move || {
                for stream in listener.incoming().flatten() {
                    if shared.lock().stopping {
                        break;
                    }
                    let shared = shared.clone();
                    std::thread::spawn(move || shared.serve(stream));
                }
            })),
        };
        server.add_key(KEY, KEY_LABEL);
        server
    }
    pub fn url(&self) -> String {
        format!("http://{}{PATH}", self.address)
    }
    /// The two lines that the owner copies from the settings of the server.
    pub fn connection(&self, key: &str) -> String {
        format!("STUDY_VOCAB_URL={}\nSTUDY_VOCAB_TOKEN={key}\n", self.url())
    }
    pub fn lock(&self) -> MutexGuard<'_, State> {
        self.shared.lock()
    }
    fn change(&self, change: impl FnOnce(&mut State)) {
        change(&mut self.lock());
        self.shared.changed.notify_all();
    }
    /// Waits until the server is as `test` wants it.
    pub fn until<T>(&self, what: &str, mut test: impl FnMut(&State) -> Option<T>) -> T {
        let deadline = Instant::now() + PATIENCE;
        let mut state = self.lock();
        loop {
            if let Some(found) = test(&state) {
                return found;
            }
            let left = deadline.saturating_duration_since(Instant::now());
            assert!(!left.is_zero(), "In vain: {what}\n{}", report(&state));
            let waited = self.shared.changed.wait_timeout(state, left);
            state = waited.unwrap_or_else(PoisonError::into_inner).0;
        }
    }
    /// Waits for a word that is not removed.
    pub fn until_word(&self, term: &str) -> Value {
        self.until(&format!("{term:?} arrives"), |state| state.word(term))
    }

    pub fn add_key(&self, key: &str, label: &str) {
        let key_of_one_device = Key {
            label: label.into(),
            created_at: now(),
            expires_at: None,
            refused: false,
            client: None,
            used: vec![],
        };
        self.change(|state| {
            state.keys.insert(key.into(), key_of_one_device);
        });
    }
    pub fn refuse_key(&self, key: &str) {
        self.change(|state| state.keys.get_mut(key).unwrap().refused = true);
    }
    pub fn expire_key(&self, key: &str, at: i64) {
        self.change(|state| state.keys.get_mut(key).unwrap().expires_at = Some(at));
    }
    pub fn next(&self, trouble: Trouble) {
        self.change(|state| state.troubles.push_back(trouble));
    }
    pub fn offline(&self, offline: bool) {
        self.change(|state| state.offline = offline);
    }
    /// From now on syncs are carried out, and their answers wait for [`Server::release`].
    pub fn hold(&self) {
        self.hold_after(0);
    }
    pub fn hold_after(&self, answers: usize) {
        self.change(|state| state.held_after = Some(answers));
    }
    pub fn release(&self) {
        self.change(|state| state.held_after = None);
    }
    pub fn pages_of(&self, words: usize) {
        self.change(|state| state.page = words);
    }
    pub fn at_most(&self, bytes: usize) {
        self.change(|state| state.max_body = bytes);
    }
    pub fn refuse_term(&self, term: &str, issue: &'static str) {
        self.change(|state| {
            state.refused_terms.insert(term.into(), issue);
        });
    }
    /// When an edit or an Undo makes two words the same, the edited one goes and not the later.
    pub fn edited_word_goes(&self) {
        self.change(|state| state.edited_goes = true);
    }
    pub fn backup(&self) -> Vocabulary {
        self.lock().vocabulary.clone()
    }
    /// The owner restores a backup: whatever happened since then is forgotten.
    pub fn restore(&self, backup: &Vocabulary) {
        self.change(|state| {
            let clock = state.vocabulary.clock;
            state.vocabulary = backup.clone();
            state.vocabulary.clock = clock;
        });
    }
    /// After a restore it takes every cursor for one of its own, because it has gone on since
    /// then, and so it does not ask for what it has forgotten.
    pub fn does_not_know_its_cursors(&self) {
        self.change(|state| state.knows_cursors = false);
    }
    /// A request that does not come over HTTP.
    pub fn sync(&self, request: &Value) -> (u16, Value) {
        let answer = self.lock().sync(request);
        self.shared.changed.notify_all();
        answer
    }
    /// The owner's phone sends words or edits. Returns the results.
    pub fn phone(&self, words: Value) -> Value {
        let (status, answer) =
            self.sync(&json!({"client_id": "phone-0001", "cursor": 0, "words": words}));
        assert_eq!(status, 200, "{answer}");
        answer["results"]["words"].clone()
    }
    /// What the client did that the contract forbids.
    pub fn complaints(&self) -> Vec<String> {
        self.lock().complaints.clone()
    }
}
impl Drop for Server {
    fn drop(&mut self) {
        self.change(|state| state.stopping = true);
        // Wakes the thread that waits for the next connection.
        let _ = TcpStream::connect(self.address);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

/// For a test that failed: what the client asked, without the words' contents.
fn report(state: &State) -> String {
    let requests = state.requests.iter().map(|request| {
        format!(
            "{} cursor {} with {} words: {} {}",
            request.method,
            request.cursor(),
            request.words().len(),
            request.status,
            request.answer["results"]["words"]
        )
    });
    format!(
        "Requests: {:#?}\nTries without a server: {}\nComplaints: {:#?}",
        requests.collect::<Vec<_>>(),
        state.missed,
        state.complaints
    )
}
