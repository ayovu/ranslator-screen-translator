//! One exchange with the vocabulary server, and when the next one is due (sections 7, 9 and 11 of
//! `VOCAB_SYNC_CONTRACT.md`).
//!
//! Errors say what is wrong with the connection. They never repeat an answer, a word or the key.
use super::{
    connection::Connection,
    store::{self, Answer, Item, Store, Verdict},
    word::{self, Fields},
};
use crate::provider::http;
use anyhow::{Result, anyhow};
use serde_json::{Value, json};
use std::{
    io::ErrorKind,
    time::{Duration, Instant},
};
use time::{OffsetDateTime, format_description::well_known::Rfc2822};
use ureq::{Timeout, http::header};

/// The longest an exchange waits for one answer.
const TIMEOUT: Duration = Duration::from_secs(20);
/// What the server takes in one request, and well under the size it allows.
const MAX_ITEMS: usize = 100;
const MAX_BYTES: usize = 512 * 1024;
/// 200 words with ten sentences each are at most half of this.
const MAX_ANSWER: u64 = 32 * 1024 * 1024;
/// Far more requests than any exchange needs.
const MAX_ROUNDS: usize = 1000;

const SECOND: u64 = 1000;
const MINUTE: u64 = 60 * SECOND;
/// Without a reason, news is asked for this often.
const REGULAR: u64 = 15 * MINUTE;
/// Growing pauses after a failure; the last one repeats.
const PAUSES: [u64; 6] = [
    30 * SECOND,
    MINUTE,
    2 * MINUTE,
    5 * MINUTE,
    15 * MINUTE,
    60 * MINUTE,
];

/// How an exchange ended.
#[derive(Clone, PartialEq)]
#[cfg_attr(test, derive(Debug))]
pub enum Outcome {
    /// Nothing waits, and there is no more news.
    Done,
    /// It was called off: another connection, or Ranslator quits.
    Stopped,
    /// The server does not accept the key. Nothing is sent until there is another one.
    Key,
    /// The server asks to be left alone for a while.
    Wait(Duration),
    /// No answer, or a server in trouble. `offline`: it was not even reached.
    Later { offline: bool, text: String },
    /// Something that waiting alone will hardly cure.
    Trouble(String),
}

/// What an exchange led to.
pub struct Exchange {
    pub outcome: Outcome,
    pub changed: bool,
    pub moved: Vec<(String, String)>,
}

/// Where the words are. Each call is short, so that a press on Save never waits for the network.
pub trait Words {
    fn with<R>(&self, act: impl FnMut(&mut Store) -> Result<R>) -> Result<R>;
}

/// Why there is no useful answer.
enum Failure {
    /// 400: nothing was stored, and it must not be repeated as it is.
    Malformed,
    TooLarge,
    Key,
    Wait(Duration),
    /// Something else answers at this address.
    Elsewhere,
    /// An answer, but not the one of a vocabulary server.
    Strange,
    /// The server has a problem.
    Broken,
    /// No answer. `sent`: the request may have arrived.
    Silent {
        sent: bool,
        text: Option<String>,
    },
}
impl Failure {
    fn outcome(self) -> Outcome {
        match self {
            Self::Key => Outcome::Key,
            Self::Wait(pause) => Outcome::Wait(pause),
            Self::Malformed | Self::TooLarge => Outcome::Trouble(
                anyhow!("The server does not understand this version of Ranslator. Your words are kept on this computer.").to_string(),
            ),
            Self::Elsewhere => Outcome::Trouble(
                anyhow!("There is no vocabulary server at this address.").to_string(),
            ),
            Self::Strange | Self::Broken => Outcome::Later {
                offline: false,
                text: anyhow!("The server has a problem at the moment.").to_string(),
            },
            Self::Silent { text, .. } => Outcome::Later {
                offline: true,
                text: text.unwrap_or_else(|| {
                    anyhow!("The server does not answer.").to_string()
                }),
            },
        }
    }
}

/// Asks the server something and reads its answer. A connection that breaks is tried once more at
/// once: the one that was kept open since the last time may have been closed by the server.
fn call(
    connection: &Connection,
    body: Option<&Value>,
    timeout: Duration,
) -> Result<Value, Failure> {
    let silent = |error: anyhow::Error| Failure::Silent {
        sent: false,
        text: Some(error.to_string()),
    };
    let authorization = connection.authorization().map_err(|_| Failure::Key)?;
    let agent = format!("Ranslator/{}", env!("CARGO_PKG_VERSION"));
    let url = &connection.address;
    let send = || -> Result<Result<http::Response, (ureq::Error, bool)>, Failure> {
        let seconds = timeout.as_secs().max(1);
        Ok(match body {
            Some(body) => {
                let (request, proxied) = http::post(url, seconds).map_err(silent)?;
                request
                    .config()
                    .http_status_as_error(false)
                    .timeout_global(Some(timeout))
                    .build()
                    .header(header::AUTHORIZATION, authorization.clone())
                    .header(header::USER_AGENT, &agent)
                    .send_json(body)
                    .map_err(|error| (error, proxied))
            }
            None => {
                let (request, proxied) = http::get(url, seconds).map_err(silent)?;
                request
                    .config()
                    .http_status_as_error(false)
                    .timeout_global(Some(timeout))
                    .build()
                    .header(header::AUTHORIZATION, authorization.clone())
                    .header(header::USER_AGENT, &agent)
                    .call()
                    .map_err(|error| (error, proxied))
            }
        })
    };
    let mut response = match send()? {
        Err((error, _)) if http::transient(&error) => match send()? {
            Ok(response) => response,
            // The first try may have arrived, whatever became of the second.
            Err((error, proxied)) => {
                return Err(Failure::Silent {
                    sent: true,
                    text: reason(&error, proxied),
                });
            }
        },
        Err((error, proxied)) => {
            return Err(Failure::Silent {
                sent: !never_arrived(&error),
                text: reason(&error, proxied),
            });
        }
        Ok(response) => response,
    };
    match response.status().as_u16() {
        200..=299 => (),
        300..=399 | 404 | 405 | 410 => return Err(Failure::Elsewhere),
        400 | 422 => return Err(Failure::Malformed),
        401 => return Err(Failure::Key),
        413 => return Err(Failure::TooLarge),
        429 => {
            let after = response
                .headers()
                .get(header::RETRY_AFTER)
                .and_then(|value| value.to_str().ok())
                .map(str::to_owned);
            let body: Option<Value> = response
                .body_mut()
                .with_config()
                .limit(64 * 1024)
                .read_to_vec()
                .ok()
                .and_then(|body| serde_json::from_slice(&body).ok());
            return Err(Failure::Wait(pause(
                body.as_ref(),
                after.as_deref(),
                word::now(),
            )));
        }
        407 => {
            return Err(Failure::Silent {
                sent: false,
                text: reason(&ureq::Error::StatusCode(407), true),
            });
        }
        _ => return Err(Failure::Broken),
    }
    let body = response
        .body_mut()
        .with_config()
        .limit(MAX_ANSWER)
        .read_to_vec()
        .map_err(|error| match error {
            ureq::Error::BodyExceedsLimit(_) => Failure::Strange,
            _ => Failure::Silent {
                sent: true,
                text: None,
            },
        })?;
    serde_json::from_slice(&body)
        .ok()
        .filter(|value: &Value| value["ok"] == true)
        .ok_or(Failure::Strange)
}

/// The other side is not who it should be: a certificate that ended, or a stranger in between.
/// Neither the key nor a word was sent then.
fn unproven(error: &ureq::Error) -> bool {
    matches!(error, ureq::Error::Io(error) if error.kind() == ErrorKind::InvalidData
        && error.to_string().contains("certificate"))
}

/// Why there was no answer, when it is something its owner can do something about.
fn reason(error: &ureq::Error, proxied: bool) -> Option<String> {
    if unproven(error) {
        let text = anyhow!(
            "The server could not prove who it is, so nothing was sent. Check the date of this computer."
        );
        return Some(text.to_string());
    }
    http::proxy_error(error, proxied).map(|error| error.to_string())
}

/// Whether an error shows that the request never got to the server.
fn never_arrived(error: &ureq::Error) -> bool {
    match error {
        _ if unproven(error) => true,
        ureq::Error::Io(error) => matches!(
            error.kind(),
            ErrorKind::ConnectionRefused
                | ErrorKind::HostUnreachable
                | ErrorKind::NetworkUnreachable
                | ErrorKind::NetworkDown
                | ErrorKind::AddrNotAvailable
        ),
        ureq::Error::Timeout(when) => matches!(when, Timeout::Resolve | Timeout::Connect),
        ureq::Error::HostNotFound
        | ureq::Error::ConnectionFailed
        | ureq::Error::ConnectProxyFailed(_)
        | ureq::Error::InvalidProxyUrl
        | ureq::Error::Tls(_)
        | ureq::Error::BadUri(_) => true,
        _ => false,
    }
}

/// How long the server wants to be left alone: `retryAfterSec`, or the header as seconds or as a
/// date. A minute when it does not say.
fn pause(body: Option<&Value>, header: Option<&str>, now: i64) -> Duration {
    let said = body.and_then(|body| {
        let value = &body["retryAfterSec"];
        value
            .as_f64()
            .or_else(|| value.as_str()?.trim().parse().ok())
    });
    let header = header.map(str::trim);
    let seconds = said
        .or_else(|| header?.parse().ok())
        .or_else(|| {
            let until = OffsetDateTime::parse(header?, &Rfc2822).ok()?;
            Some(until.unix_timestamp() as f64 - now as f64 / 1000.0)
        })
        .filter(|seconds| seconds.is_finite())
        .unwrap_or(60.0);
    Duration::from_secs_f64(seconds.ceil().clamp(1.0, 86_400.0))
}

pub(super) fn request(client: &str, cursor: i64, items: &[Item]) -> Value {
    let words: Vec<&Value> = items.iter().map(|item| &item.body).collect();
    json!({"client_id": client, "cursor": cursor, "words": words})
}

/// Reads what an answer says about the words. Everything but `ok` may be missing.
pub(super) fn read_answer(value: &Value, items: &[Item]) -> Answer {
    let results = value["results"]["words"].as_array();
    let results = results.map_or(&[][..], Vec::as_slice);
    let is_about = |result: &Value, item: &Item| {
        result["id"].as_str().is_some_and(|id| {
            item.body["id"]
                .as_str()
                .is_some_and(|sent| id.eq_ignore_ascii_case(sent))
        })
    };
    let in_order = results.len() == items.len()
        && results
            .iter()
            .zip(items)
            .all(|(result, item)| result["id"].is_null() || is_about(result, item));
    let verdicts = items
        .iter()
        .enumerate()
        .map(|(place, item)| {
            let result = if in_order {
                results.get(place)
            } else {
                results.iter().find(|result| is_about(result, item))
            };
            result.map_or_else(Verdict::default, |result| Verdict {
                status: result["status"].as_str().unwrap_or("").to_owned(),
                word_id: result["word_id"].as_str().map(str::to_owned),
                issues: result["issues"]
                    .as_array()
                    .into_iter()
                    .flatten()
                    .filter_map(Value::as_str)
                    .map(str::to_owned)
                    .collect(),
            })
        })
        .collect();
    let words = value["words"].as_array().into_iter().flatten();
    Answer {
        verdicts,
        words: words
            .filter_map(Value::as_object)
            .cloned()
            .collect::<Vec<Fields>>(),
        cursor: value["cursor"].as_i64(),
        more: value["more"] == true,
        send_all: value["send_all"] == true,
        key_expires_at: value
            .get("key_expires_at")
            .map(|at| at.as_str().map(str::to_owned)),
    }
}

/// What an exchange watches while it waits for the network.
pub struct Watch<'a> {
    /// When it has to end.
    pub deadline: Option<Instant>,
    /// Turns false when there is another connection. An answer that comes after that is not used.
    pub current: &'a dyn Fn() -> bool,
    /// Turns true when Ranslator quits: no further request.
    pub closing: &'a dyn Fn() -> bool,
}

/// Sends what waits and takes what is new, until neither is left.
pub fn run(words: &impl Words, connection: &Connection, watch: &Watch) -> Exchange {
    let mut exchange = Exchange {
        outcome: Outcome::Done,
        changed: false,
        moved: Vec::new(),
    };
    exchange.outcome = match rounds(words, connection, watch, &mut exchange) {
        Ok(outcome) => outcome,
        Err(error) => Outcome::Trouble(store::explain(&error).to_string()),
    };
    exchange
}

fn rounds(
    words: &impl Words,
    connection: &Connection,
    watch: &Watch,
    exchange: &mut Exchange,
) -> Result<Outcome> {
    words.with(|store| store.meet_server(&connection.address, false))?;
    let mut limit = MAX_ITEMS;
    // The one item the server did not take. It is only blamed when a request without any works.
    let mut suspect: Option<Item> = None;
    let mut sent_all = false;
    for _ in 0..MAX_ROUNDS {
        let timeout = match watch.deadline {
            Some(end) => end.saturating_duration_since(Instant::now()).min(TIMEOUT),
            None => TIMEOUT,
        };
        if (watch.closing)() || !(watch.current)() || timeout < Duration::from_millis(50) {
            return Ok(Outcome::Stopped);
        }
        let count = if suspect.is_some() { 0 } else { limit };
        // Whether it is still the same connection is asked while nobody else can use the words:
        // the cursor of one server must never be stored for another one.
        let prepared = words.with(|store| {
            if !(watch.current)() {
                return Ok(None);
            }
            let items = store.batch(count, MAX_BYTES)?;
            let body = request(&store.client_id()?, store.cursor()?, &items);
            Ok(Some((items, body)))
        })?;
        let Some((items, body)) = prepared else {
            return Ok(Outcome::Stopped);
        };
        let answer = call(connection, Some(&body), timeout);
        match answer {
            Ok(value) => {
                let mut answer = read_answer(&value, &items);
                // Once in an exchange is enough, so that no server can make this go on for ever.
                answer.send_all &= !sent_all;
                sent_all |= answer.send_all;
                let received = words.with(|store| {
                    if !(watch.current)() {
                        return Ok(None);
                    }
                    if let Some(item) = &suspect {
                        store.refuse(item, "400")?;
                    }
                    let received = store.receive(&items, &answer, word::now())?;
                    Ok(Some((received, store.counts()?.waiting)))
                })?;
                let Some((received, left)) = received else {
                    return Ok(Outcome::Stopped);
                };
                exchange.changed |= received.changed;
                exchange.moved.extend(received.moved);
                let further = answer.more || left > 0;
                if suspect.take().is_some() {
                    limit = MAX_ITEMS;
                    if further {
                        continue;
                    }
                }
                if !(received.progress && further) {
                    return Ok(Outcome::Done);
                }
            }
            Err(failure @ (Failure::Malformed | Failure::TooLarge)) => {
                words.with(|store| store.not_delivered(&items))?;
                match items.len() {
                    0 => return Ok(failure.outcome()),
                    1 => suspect = items.into_iter().next(),
                    sent => limit = sent / 2,
                }
            }
            Err(failure) => {
                if !matches!(
                    failure,
                    Failure::Broken | Failure::Strange | Failure::Silent { sent: true, .. }
                ) {
                    words.with(|store| store.not_delivered(&items))?;
                }
                return Ok(failure.outcome());
            }
        }
    }
    Ok(Failure::Broken.outcome())
}

/// What the server said about a key that was entered.
pub enum Check {
    Good {
        label: Option<String>,
        expires_at: Option<String>,
    },
    /// The connection looks good, but nothing could be learned about it now.
    Unknown(Outcome),
    /// The connection is of no use.
    Bad { key: bool, text: String },
}

/// Asks the server whether a key is good. Leaves nothing behind there.
pub fn check(connection: &Connection) -> Check {
    match call(connection, None, TIMEOUT) {
        Ok(value) => Check::Good {
            label: value["key"]["label"]
                .as_str()
                .map(|label| label.chars().take(100).collect()),
            expires_at: value["key"]["expires_at"].as_str().map(str::to_owned),
        },
        Err(Failure::Key) => Check::Bad {
            key: true,
            text: anyhow!("Your Study server does not accept this key. Make a new one there and paste both lines in Settings → Words.").to_string(),
        },
        Err(Failure::Malformed | Failure::TooLarge | Failure::Elsewhere | Failure::Strange) => {
            Check::Bad {
                key: false,
                text: anyhow!("There is no vocabulary server at this address.").to_string(),
            }
        }
        Err(failure) => Check::Unknown(failure.outcome()),
    }
}

/// When the next exchange is due. Times are milliseconds of [`uptime`]; nothing here waits.
#[derive(Default)]
pub struct Schedule {
    /// The next exchange that needs no reason.
    regular: Option<u64>,
    /// An earlier one, because something was changed here.
    early: Option<u64>,
    /// When a failed exchange is repeated. An early one that fails as well does not move it.
    planned: u64,
    /// The server does not want to hear anything before.
    not_before: u64,
    failures: usize,
    last: Option<u64>,
    refused: bool,
    /// How long a change waits for more of its kind.
    soon: u64,
}
impl Schedule {
    /// `soon`: how long after a change it is sent, in milliseconds.
    pub fn new(soon: u64) -> Self {
        Self {
            soon,
            ..Self::default()
        }
    }
    /// Starts again with a new connection, `delay` milliseconds from now.
    pub fn connected(&mut self, now: u64, delay: u64) {
        *self = Self::new(self.soon);
        self.regular = Some(now + delay);
    }
    /// Something waits to be sent.
    pub fn changed(&mut self, now: u64) {
        if self.refused {
            return;
        }
        let mut at = (now + self.soon).max(self.not_before);
        if self.failures > 0 {
            // A press on Save is a reason to try again, but not more often than this.
            at = at.max(self.last.unwrap_or(0) + PAUSES[0]);
        }
        self.early = Some(self.early.map_or(at, |early| early.min(at)));
    }
    /// The owner asked for it.
    pub fn asked(&mut self, now: u64) {
        if !self.refused {
            self.regular = Some(now.max(self.not_before));
        }
    }
    /// The network came back, or is another one.
    pub fn network(&mut self, now: u64) {
        if !self.refused {
            self.failures = 0;
            self.planned = 0;
            self.regular = Some((now + self.soon).max(self.not_before));
        }
    }
    pub fn due(&self) -> Option<u64> {
        match (self.regular, self.early) {
            (Some(regular), Some(early)) => Some(regular.min(early)),
            (regular, early) => regular.or(early),
        }
    }
    /// An exchange is due only because something was changed; without anything waiting it can be
    /// left out.
    pub fn only_for_changes(&self, now: u64) -> bool {
        self.regular.is_none_or(|at| at > now)
    }
    pub fn nothing_to_send(&mut self) {
        self.early = None;
    }
    pub fn begin(&mut self, now: u64) {
        self.regular = None;
        self.early = None;
        self.last = Some(now);
    }
    pub fn finished(&mut self, outcome: &Outcome, now: u64) {
        match outcome {
            Outcome::Done => {
                self.failures = 0;
                self.planned = 0;
                self.regular = Some(now + REGULAR);
            }
            Outcome::Stopped => self.regular = Some(now + self.soon),
            Outcome::Key => {
                self.refused = true;
                self.regular = None;
                self.early = None;
            }
            Outcome::Wait(pause) => {
                self.not_before = now + pause.as_millis() as u64;
                self.regular = Some(self.not_before);
                self.early = None;
            }
            Outcome::Later { .. } | Outcome::Trouble(_) => {
                if self.failures == 0 || self.last.is_none_or(|last| last >= self.planned) {
                    self.failures += 1;
                    self.planned = now + PAUSES[self.failures.min(PAUSES.len()) - 1];
                }
                self.regular = Some(self.planned);
                self.early = None;
            }
        }
    }
    /// Whether it makes sense to try quickly once more before Ranslator quits.
    pub fn hopeful(&self, now: u64) -> bool {
        !self.refused && self.failures == 0 && now >= self.not_before
    }
}

/// Milliseconds since the computer was started, the time it slept included: after a night the
/// regular exchange is due at once.
pub fn uptime() -> u64 {
    #[cfg(unix)]
    {
        #[cfg(target_os = "linux")]
        const CLOCK: libc::clockid_t = libc::CLOCK_BOOTTIME;
        #[cfg(not(target_os = "linux"))]
        const CLOCK: libc::clockid_t = libc::CLOCK_MONOTONIC;
        let mut time = libc::timespec {
            tv_sec: 0,
            tv_nsec: 0,
        };
        // SAFETY: the pointer is to a value that lives longer than the call.
        if unsafe { libc::clock_gettime(CLOCK, &mut time) } == 0 {
            return time.tv_sec as u64 * 1000 + time.tv_nsec as u64 / 1_000_000;
        }
    }
    static START: std::sync::OnceLock<Instant> = std::sync::OnceLock::new();
    START.get_or_init(Instant::now).elapsed().as_millis() as u64
}

/// The ways out of this computer, to notice cheaply that the network came back. `None` where the
/// system has no such list; then only the pauses count.
pub fn routes() -> Option<String> {
    if !cfg!(target_os = "linux") {
        return None;
    }
    let read = |path: &str| std::fs::read_to_string(path).unwrap_or_default();
    Some(default_routes(
        &read("/proc/net/route"),
        &read("/proc/net/ipv6_route"),
    ))
}
fn default_routes(four: &str, six: &str) -> String {
    let mut found: Vec<String> = Vec::new();
    for line in four.lines().skip(1) {
        let fields: Vec<&str> = line.split_whitespace().collect();
        if let [name, "00000000", gateway, ..] = fields[..] {
            found.push(format!("{name} {gateway}"));
        }
    }
    for line in six.lines() {
        let fields: Vec<&str> = line.split_whitespace().collect();
        if let [target, "00", _, _, gateway, .., name] = fields[..]
            && target.bytes().all(|byte| byte == b'0')
            && name != "lo"
        {
            found.push(format!("{name} {gateway}"));
        }
    }
    found.sort();
    found.dedup();
    found.join("\n")
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::vocab::{
        fake::{Fault, Server},
        lock,
        store::Counts,
        word::Details,
    };
    use std::sync::{
        Mutex,
        atomic::{AtomicBool, Ordering},
    };

    const KEY: &str = "study_a-key-nobody-may-see";

    impl Words for Mutex<Store> {
        fn with<R>(&self, mut act: impl FnMut(&mut Store) -> Result<R>) -> Result<R> {
            act(&mut lock(self))
        }
    }

    struct Bench {
        _folder: tempfile::TempDir,
        store: Mutex<Store>,
        server: Server,
        connection: Connection,
    }
    impl Bench {
        fn new(words: usize) -> Self {
            let folder = tempfile::tempdir().unwrap();
            let path = folder.path().join("vocabulary.sqlite");
            let store = Store::open(&path, word::now()).unwrap().store;
            let server = Server::start(KEY);
            server.model(|model| model.now = word::now());
            let connection = Connection::new(&server.address, KEY).unwrap();
            let bench = Self {
                _folder: folder,
                store: Mutex::new(store),
                server,
                connection,
            };
            for number in 0..words {
                bench.save(&format!("word{number}"));
            }
            bench
        }
        fn save(&self, term: &str) -> String {
            let details = Details::default();
            let saved = lock(&self.store).save(term, &details, word::now());
            saved.unwrap().press
        }
        fn counts(&self) -> (i64, i64, i64) {
            let Counts {
                words,
                waiting,
                refused,
            } = lock(&self.store).counts().unwrap();
            (words, waiting, refused)
        }
        fn run(&self) -> Outcome {
            self.run_within(None).outcome
        }
        fn run_within(&self, limit: Option<Duration>) -> Exchange {
            run(
                &self.store,
                &self.connection,
                &Watch {
                    deadline: limit.map(|limit| Instant::now() + limit),
                    current: &|| true,
                    closing: &|| false,
                },
            )
        }
    }
    fn later(outcome: &Outcome) -> Option<bool> {
        match outcome {
            Outcome::Later { offline, .. } => Some(*offline),
            _ => None,
        }
    }

    #[test]
    fn a_request_is_what_the_contract_says() {
        let bench = Bench::new(250);
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.counts(), (250, 0, 0));
        assert_eq!(bench.server.model(|model| model.live().len()), 250);
        let shared = bench.server.shared.lock().unwrap();
        let sizes: Vec<_> = shared
            .requests
            .iter()
            .map(|request| request.body["words"].as_array().unwrap().len())
            .collect();
        assert_eq!(sizes, [100, 100, 50]);
        let first = &shared.requests[0];
        assert_eq!(
            (first.method.as_str(), first.path.as_str()),
            ("POST", "/api/vocab/sync")
        );
        let headers = first.headers.to_ascii_lowercase();
        assert!(headers.contains(&format!("authorization: bearer {KEY}\r\n")));
        assert!(headers.contains(&format!(
            "user-agent: ranslator/{}\r\n",
            env!("CARGO_PKG_VERSION")
        )));
        assert!(headers.contains("content-type: application/json"));
        assert_eq!(first.body["cursor"], 0);
        assert!(shared.requests[1].body["cursor"].as_i64().unwrap() > 1_798_270_280_405);
        let client = &first.body["client_id"];
        assert!(client.as_str().unwrap().starts_with("ranslator-"));
        assert!(
            shared
                .requests
                .iter()
                .all(|request| request.body["client_id"] == *client)
        );
        let item = &first.body["words"][0];
        for name in [
            "id",
            "term",
            "source_lang",
            "source_app",
            "created_at",
            "updated_at",
        ] {
            assert!(item[name].is_string(), "{name}");
        }
        assert_eq!(item["source_lang"], "und");
    }

    #[test]
    fn every_failure_keeps_the_words_and_says_when_to_try_again() {
        let status = |status: u16, body: &'static str| Fault::Status(status, "", body);
        let json = r#"{"error":"internal"}"#;
        for fault in [
            status(500, json),
            status(502, "<html>Bad gateway</html>"),
            status(503, ""),
            status(200, "<html>Sign in to this network</html>"),
            status(200, r#"{"hello": "world"}"#),
            status(200, r#"{"ok": false}"#),
            status(200, ""),
            status(418, json),
        ] {
            let bench = Bench::new(2);
            bench.server.fail(fault);
            assert_eq!(later(&bench.run()), Some(false));
            assert_eq!(bench.counts(), (2, 2, 0));
            assert_eq!(bench.server.count(), 1, "a failure is not repeated at once");
            assert_eq!(bench.run(), Outcome::Done);
            assert_eq!(bench.counts(), (2, 0, 0));
        }
        for fault in [
            status(404, r#"{"error":"not_found"}"#),
            status(405, ""),
            Fault::Status(301, "Location: http://127.0.0.1:1/other\r\n", ""),
            Fault::Status(307, "Location: http://127.0.0.1:1/other\r\n", ""),
        ] {
            let bench = Bench::new(1);
            bench.server.fail(fault);
            assert!(
                matches!(bench.run(), Outcome::Trouble(text) if text.contains("no vocabulary server"))
            );
            assert_eq!(bench.counts(), (1, 1, 0));
            assert_eq!(bench.server.count(), 1);
        }
        for (fault, seconds) in [
            (
                Fault::Status(
                    429,
                    "Retry-After: 99\r\n",
                    r#"{"error":"rate_limited","retryAfterSec":17}"#,
                ),
                17,
            ),
            (Fault::Status(429, "Retry-After: 21\r\n", "slow down"), 21),
            (Fault::Status(429, "", ""), 60),
        ] {
            let bench = Bench::new(1);
            bench.server.fail(fault);
            assert_eq!(bench.run(), Outcome::Wait(Duration::from_secs(seconds)));
            assert_eq!(bench.counts(), (1, 1, 0));
        }
    }

    #[test]
    fn a_refused_key_stops_everything_and_loses_nothing() {
        let bench = Bench::new(3);
        bench.server.shared.lock().unwrap().key = "study_another-one".into();
        assert_eq!(bench.run(), Outcome::Key);
        assert_eq!(bench.counts(), (3, 3, 0));
        // Nothing was stored there, so taking a word back leaves nothing behind.
        let word = lock(&bench.store)
            .find("word1", None, None)
            .unwrap()
            .unwrap();
        assert!(
            lock(&bench.store)
                .remove(&word.id, word::now())
                .unwrap()
                .is_none()
        );
        let renewed = Connection::new(&bench.server.address, "study_another-one").unwrap();
        let bench = Bench {
            connection: renewed,
            ..bench
        };
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.server.model(|model| model.live().len()), 2);
    }

    #[test]
    fn a_broken_connection_is_tried_once_more_at_once() {
        // The connection from last time was closed by the server in the meantime.
        let bench = Bench::new(1);
        bench.server.fail(Fault::Lost);
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.server.count(), 2);
        // The answer got lost: the server has the word already, and has it once.
        bench.save("other");
        bench.server.fail(Fault::AnswerLost);
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.counts(), (2, 0, 0));
        assert_eq!(bench.server.model(|model| model.live().len()), 2);
        assert_eq!(
            bench.server.model(|model| model.word("other").1.times_met),
            1
        );
        // It goes on breaking.
        let press = bench.save("third");
        bench.server.always(Some(Fault::AnswerLost));
        let before = bench.server.count();
        assert_eq!(later(&bench.run()), Some(true));
        assert_eq!(bench.server.count(), before + 2);
        // The server may have the word, so taking it back has to be said.
        let left = lock(&bench.store).remove(&press, word::now()).unwrap();
        assert!(left.unwrap().removed());
        bench.server.always(None);
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.server.model(|model| model.live().len()), 2);
    }

    #[test]
    fn without_a_network_nothing_counts_as_sent() {
        let bench = Bench::new(0);
        let press = bench.save("word");
        // Nobody listens on this port any more.
        let port = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let address = format!("http://{}/api/vocab/sync", port.local_addr().unwrap());
        drop(port);
        let nobody = Connection::new(&address, KEY).unwrap();
        let bench = Bench {
            connection: nobody,
            ..bench
        };
        assert_eq!(later(&bench.run()), Some(true));
        assert_eq!(bench.counts(), (1, 1, 0));
        assert!(
            lock(&bench.store)
                .remove(&press, word::now())
                .unwrap()
                .is_none()
        );
        assert_eq!(bench.counts(), (0, 0, 0));
    }

    #[test]
    fn a_server_that_is_not_who_it_should_be_gets_nothing() {
        let error = |kind, text: &'static str| ureq::Error::Io(std::io::Error::new(kind, text));
        let stranger = error(
            ErrorKind::InvalidData,
            "invalid peer certificate: UnknownIssuer",
        );
        assert!(never_arrived(&stranger));
        assert!(
            reason(&stranger, false)
                .unwrap()
                .contains("prove who it is")
        );
        // Broken data later on is something else.
        let broken = error(ErrorKind::InvalidData, "received corrupt message");
        assert!(!never_arrived(&broken) && reason(&broken, false).is_none());
    }

    #[test]
    fn a_slow_answer_is_given_up_in_time() {
        let bench = Bench::new(1);
        bench.server.fail(Fault::Slow(Duration::from_secs(5)));
        let start = Instant::now();
        let exchange = bench.run_within(Some(Duration::from_millis(400)));
        assert!(start.elapsed() < Duration::from_secs(2));
        assert_eq!(later(&exchange.outcome), Some(true));
        assert_eq!(bench.counts(), (1, 1, 0));
        // It was stored there nevertheless, and is not doubled.
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(
            bench.server.model(|model| model.word("word0").1.times_met),
            1
        );
    }

    #[test]
    fn a_request_that_is_too_large_is_divided() {
        let bench = Bench::new(100);
        bench.server.always(Some(Fault::AtMost(30)));
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.counts(), (100, 0, 0));
        assert_eq!(bench.server.model(|model| model.live().len()), 100);
        // 100, 50, then four times 25.
        assert_eq!(bench.server.count(), 6);
    }

    #[test]
    fn the_one_word_a_server_chokes_on_is_found_and_kept() {
        let bench = Bench::new(60);
        bench.save("poison");
        for number in 60..99 {
            bench.save(&format!("word{number}"));
        }
        bench.server.always(Some(Fault::Allergic("poison")));
        assert_eq!(bench.run(), Outcome::Done);
        // It stays here and is counted, and everything else arrived.
        assert_eq!(bench.counts(), (100, 0, 1));
        assert_eq!(bench.server.model(|model| model.live().len()), 99);
        assert!(bench.server.count() < 20, "{}", bench.server.count());
        // It is not offered again.
        let before = bench.server.count();
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.server.count(), before + 1);
        assert_eq!(bench.counts(), (100, 0, 1));
        // The only word there is: an empty request shows that it is the word.
        let bench = Bench::new(0);
        bench.save("poison");
        bench.server.always(Some(Fault::Allergic("poison")));
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.counts(), (1, 0, 1));
        assert_eq!(bench.server.count(), 2);
    }

    #[test]
    fn a_server_that_takes_no_request_at_all_costs_no_word() {
        for status in [400, 413, 422] {
            let bench = Bench::new(5);
            bench.server.always(Some(Fault::Status(
                status,
                "",
                r#"{"error":"invalid","issues":["client_id: private"]}"#,
            )));
            let outcome = bench.run();
            assert!(matches!(&outcome, Outcome::Trouble(text) if !text.contains("private")));
            assert_eq!(bench.counts(), (5, 5, 0));
            assert!(bench.server.count() < 6);
        }
        // The network breaks while the culprit is looked for: nobody is blamed.
        let bench = Bench::new(1);
        bench.server.fail(Fault::Status(400, "", "{}"));
        bench.server.fail(Fault::Status(500, "", "{}"));
        assert_eq!(later(&bench.run()), Some(false));
        assert_eq!(bench.counts(), (1, 1, 0));
        assert_eq!(bench.run(), Outcome::Done);
    }

    #[test]
    fn a_server_that_asks_for_everything_gets_it_once() {
        let bench = Bench::new(250);
        assert_eq!(bench.run(), Outcome::Done);
        // It was restored from an older backup, and two words were not sent yet.
        bench.server.model(|model| model.forget_everything());
        bench.save("late");
        let early = lock(&bench.store)
            .find("word7", None, None)
            .unwrap()
            .unwrap();
        let mut fields = Fields::new();
        fields.insert("known".into(), true.into());
        let now = word::now();
        lock(&bench.store)
            .edit(&early.id, fields, Fields::new(), now)
            .unwrap();
        let before = bench.server.count();
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.counts(), (251, 0, 0));
        assert_eq!(bench.server.model(|model| model.live().len()), 251);
        assert_eq!(
            bench.server.model(|model| model.field("word7", "known")),
            true
        );
        {
            let shared = lock(&bench.server.shared);
            let mut sent = std::collections::HashMap::new();
            let requests = &shared.requests[before..];
            for item in requests
                .iter()
                .flat_map(|r| r.body["words"].as_array().unwrap())
            {
                if item["term"].is_string() {
                    *sent.entry(item["id"].to_string()).or_insert(0) += 1;
                }
            }
            assert_eq!(sent.len(), 251);
            assert!(
                sent.values().all(|times| *times == 1),
                "a word was sent twice"
            );
            assert_eq!(requests.len(), 4);
        }
        // One that asks in every answer does not get it for ever.
        bench.server.model(|model| model.send_all = Some(true));
        let before = bench.server.count();
        assert_eq!(bench.run(), Outcome::Done);
        assert_eq!(bench.server.count(), before + 4);
        assert_eq!(bench.counts(), (251, 0, 0));
        assert!(
            bench
                .server
                .model(|model| model.live().iter().all(|word| word.times_met == 1))
        );
    }

    #[test]
    fn an_answer_to_an_older_connection_is_not_used() {
        let bench = Bench::new(1);
        let current = AtomicBool::new(true);
        let asked = |current: &AtomicBool, bench: &Bench| {
            // The connection changes while the request runs.
            if bench.server.count() > 0 {
                current.store(false, Ordering::SeqCst);
            }
            current.load(Ordering::SeqCst)
        };
        let exchange = run(
            &bench.store,
            &bench.connection,
            &Watch {
                deadline: None,
                current: &|| asked(&current, &bench),
                closing: &|| false,
            },
        );
        assert_eq!(exchange.outcome, Outcome::Stopped);
        assert_eq!(bench.counts(), (1, 1, 0));
        assert_eq!(lock(&bench.store).cursor().unwrap(), 0);
        // When Ranslator quits, an answer that came is used, and nothing more is asked.
        let bench = Bench::new(101);
        let exchange = run(
            &bench.store,
            &bench.connection,
            &Watch {
                deadline: None,
                current: &|| true,
                closing: &|| bench.server.count() > 0,
            },
        );
        assert_eq!(exchange.outcome, Outcome::Stopped);
        assert_eq!(bench.counts(), (101, 1, 0));
    }

    #[test]
    fn results_are_matched_even_when_their_order_is_not_kept() {
        let bench = Bench::new(3);
        let items = lock(&bench.store).batch(100, 1 << 20).unwrap();
        let id = |place: usize| items[place].body["id"].clone();
        let answer = read_answer(
            &json!({"ok": true, "results": {"words": [
                {"id": id(2), "status": "invalid", "issues": ["a", 5, "b"]},
                {"id": id(0), "status": "merged", "word_id": "x"},
            ]}, "words": [{"id": "x"}, 5], "cursor": 3.5, "more": 1}),
            &items,
        );
        let status: Vec<_> = answer
            .verdicts
            .iter()
            .map(|verdict| &*verdict.status)
            .collect();
        assert_eq!(status, ["merged", "", "invalid"]);
        assert_eq!(answer.verdicts[0].word_id.as_deref(), Some("x"));
        assert_eq!(answer.verdicts[2].issues, ["a", "b"]);
        assert_eq!(
            (answer.words.len(), answer.cursor, answer.more),
            (1, None, false)
        );
        assert!(answer.key_expires_at.is_none());
        // Capitals in an id and one without any do not matter.
        let answer = read_answer(
            &json!({"results": {"words": [
                {"id": id(0).as_str().unwrap().to_uppercase(), "status": "stored"},
                {"id": null, "status": "invalid"},
                {"id": id(2), "status": "duplicate"},
            ]}, "key_expires_at": null}),
            &items,
        );
        let status: Vec<_> = answer
            .verdicts
            .iter()
            .map(|verdict| &*verdict.status)
            .collect();
        assert_eq!(status, ["stored", "invalid", "duplicate"]);
        assert_eq!(answer.key_expires_at, Some(None));
    }

    #[test]
    fn a_key_is_checked_before_it_is_believed() {
        let bench = Bench::new(0);
        bench
            .server
            .model(|model| model.expires_at = Some("2027-03-25T22:05:00.000Z".into()));
        assert!(
            matches!(check(&bench.connection), Check::Good { label: Some(label), expires_at: Some(at) }
            if label == "Ranslator on the PC" && at.starts_with("2027-03-25"))
        );
        assert_eq!(
            bench.server.shared.lock().unwrap().requests[0].method,
            "GET"
        );
        let wrong = Connection::new(&bench.server.address, "study_wrong-key").unwrap();
        assert!(
            matches!(check(&wrong), Check::Bad { key: true, text } if !text.contains("wrong-key"))
        );
        let elsewhere = bench
            .server
            .address
            .replace("/api/vocab/sync", "/somewhere");
        let elsewhere = Connection::new(&elsewhere, KEY).unwrap();
        assert!(matches!(check(&elsewhere), Check::Bad { key: false, .. }));
        for (fault, good) in [
            (Fault::Status(200, "", "<html>A shop</html>"), false),
            (Fault::Status(302, "Location: /login\r\n", ""), false),
            (Fault::Status(503, "", ""), true),
            (Fault::Status(429, "", ""), true),
        ] {
            bench.server.fail(fault);
            match check(&bench.connection) {
                Check::Bad { key: false, .. } => assert!(!good),
                Check::Unknown(_) => assert!(good),
                _ => panic!("an answer nobody gave"),
            }
        }
        bench.server.fail(Fault::Lost);
        bench.server.fail(Fault::Lost);
        assert!(matches!(
            check(&bench.connection),
            Check::Unknown(Outcome::Later { offline: true, .. })
        ));
    }

    #[test]
    fn a_pause_is_read_from_the_body_or_the_header() {
        let now = word::instant("2026-12-26T07:31:20Z").unwrap();
        let read = |body: Value, header: Option<&str>| pause(Some(&body), header, now).as_secs();
        assert_eq!(read(json!({"retryAfterSec": 17}), Some("5")), 17);
        assert_eq!(read(json!({"retryAfterSec": 0.2}), None), 1);
        assert_eq!(read(json!({"retryAfterSec": "9"}), None), 9);
        assert_eq!(read(json!({}), Some(" 5 ")), 5);
        assert_eq!(read(json!({}), Some("Sat, 26 Dec 2026 07:32:00 GMT")), 40);
        assert_eq!(read(json!({}), Some("Sat, 26 Dec 2026 07:00:00 GMT")), 1);
        assert_eq!(read(json!(null), Some("soon")), 60);
        assert_eq!(read(json!({"retryAfterSec": -5}), None), 1);
        assert_eq!(read(json!({"retryAfterSec": 1e12}), None), 86_400);
        assert_eq!(pause(None, None, now).as_secs(), 60);
    }

    const T: u64 = 5_000_000;
    fn trouble() -> Outcome {
        Outcome::Later {
            offline: true,
            text: String::new(),
        }
    }

    #[test]
    fn a_change_is_sent_after_two_seconds_and_news_is_asked_for_every_quarter_of_an_hour() {
        let mut schedule = Schedule::new(2000);
        assert_eq!(schedule.due(), None);
        schedule.connected(T, 0);
        assert_eq!(schedule.due(), Some(T));
        schedule.begin(T);
        assert_eq!(schedule.due(), None);
        schedule.finished(&Outcome::Done, T + 300);
        assert_eq!(schedule.due(), Some(T + 300 + 900_000));
        // Three words in a row are one request.
        schedule.changed(T + 1000);
        schedule.changed(T + 1500);
        schedule.changed(T + 2900);
        assert_eq!(schedule.due(), Some(T + 3000));
        assert!(schedule.only_for_changes(T + 3000));
        // They may have gone with an exchange that was running anyway.
        schedule.nothing_to_send();
        assert_eq!(schedule.due(), Some(T + 300 + 900_000));
        assert!(!schedule.only_for_changes(T + 300 + 900_000));
        // A change during an exchange is not forgotten.
        schedule.begin(T + 10_000);
        schedule.changed(T + 10_100);
        schedule.finished(&Outcome::Done, T + 10_200);
        assert_eq!(schedule.due(), Some(T + 12_100));
        schedule.asked(T + 11_000);
        assert_eq!(schedule.due(), Some(T + 11_000));
    }

    #[test]
    fn pauses_grow_and_an_early_try_does_not_make_them_longer() {
        let mut schedule = Schedule::new(2000);
        schedule.connected(T, 0);
        let mut now = T;
        for pause in [30, 60, 120, 300, 900, 3600, 3600, 3600] {
            schedule.begin(now);
            schedule.finished(&trouble(), now + 100);
            assert_eq!(schedule.due(), Some(now + 100 + pause * 1000));
            assert!(!schedule.hopeful(now + 100));
            now = schedule.due().unwrap();
        }
        // The owner saves a word in the middle of a long pause: one try, not more often than every
        // half a minute, and the plan stays as it was.
        schedule.begin(now);
        schedule.finished(&trouble(), now);
        let plan = now + 3_600_000;
        schedule.changed(now + 1000);
        assert_eq!(schedule.due(), Some(now + 30_000));
        schedule.begin(now + 30_000);
        schedule.finished(&trouble(), now + 30_100);
        assert_eq!(schedule.due(), Some(plan));
        schedule.changed(now + 600_000);
        assert_eq!(schedule.due(), Some(now + 602_000));
        // The network comes back: soon, and the pauses start again with the shortest.
        schedule.network(now + 700_000);
        assert_eq!(schedule.due(), Some(now + 602_000));
        schedule.begin(now + 700_000);
        schedule.finished(&trouble(), now + 700_000);
        assert_eq!(schedule.due(), Some(now + 730_000));
        schedule.begin(now + 730_000);
        schedule.finished(&Outcome::Done, now + 730_000);
        assert_eq!(schedule.due(), Some(now + 730_000 + 900_000));
        assert!(schedule.hopeful(now + 730_000));
    }

    #[test]
    fn a_server_that_asks_for_a_pause_gets_it() {
        let mut schedule = Schedule::new(2000);
        schedule.connected(T, 0);
        schedule.begin(T);
        schedule.finished(&Outcome::Wait(Duration::from_secs(17)), T);
        assert_eq!(schedule.due(), Some(T + 17_000));
        // Neither a press on Save, nor "Sync now", nor another network shortens it.
        schedule.changed(T + 1000);
        schedule.asked(T + 2000);
        schedule.network(T + 3000);
        assert_eq!(schedule.due(), Some(T + 17_000));
        assert!(!schedule.hopeful(T + 16_999));
        schedule.begin(T + 17_000);
        schedule.finished(&Outcome::Done, T + 17_000);
        schedule.changed(T + 18_000);
        assert_eq!(schedule.due(), Some(T + 20_000));
    }

    #[test]
    fn after_a_refused_key_only_another_one_helps() {
        let mut schedule = Schedule::new(2000);
        schedule.connected(T, 0);
        schedule.begin(T);
        schedule.changed(T + 50);
        schedule.finished(&Outcome::Key, T + 100);
        schedule.changed(T + 1000);
        schedule.asked(T + 1000);
        schedule.network(T + 1000);
        assert_eq!(schedule.due(), None);
        assert!(!schedule.hopeful(T + 1000));
        schedule.connected(T + 2000, 0);
        assert_eq!(schedule.due(), Some(T + 2000));
    }

    #[test]
    fn the_clock_goes_on_and_the_ways_out_are_read() {
        let before = uptime();
        std::thread::sleep(Duration::from_millis(5));
        let after = uptime();
        assert!(after >= before + 4 && after < before + 10_000);
        let four = "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\n\
            wlan0\t00000000\t0100A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n\
            wlan0\t0000A8C0\t00000000\t0001\t0\t0\t600\t00FFFFFF\t0\t0\t0\n";
        let six = "00000000000000000000000000000000 00 00000000000000000000000000000000 00 \
            fe800000000000000000000000000001 00000258 00000001 00000000 00000003 wlan0\n\
            00000000000000000000000000000000 00 00000000000000000000000000000000 00 \
            00000000000000000000000000000000 ffffffff 00000001 00000000 00200200       lo\n\
            fe800000000000000000000000000000 40 00000000000000000000000000000000 00 \
            00000000000000000000000000000000 00000100 00000001 00000000 00000001 wlan0\n";
        assert_eq!(default_routes(four, ""), "wlan0 0100A8C0");
        assert_eq!(
            default_routes(four, six),
            "wlan0 0100A8C0\nwlan0 fe800000000000000000000000000001"
        );
        assert_eq!(default_routes(four.lines().next().unwrap(), ""), "");
        assert_eq!(default_routes("", ""), "");
        assert_eq!(routes().is_some(), cfg!(target_os = "linux"));
    }
}
