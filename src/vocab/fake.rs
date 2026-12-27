//! A vocabulary server for the tests, written from the text of `VOCAB_SYNC_CONTRACT.md` and not
//! from the client. [`Model`] is its behaviour, [`Server`] puts it on a port of this computer.
#[cfg(test)]
pub(super) use tests::{Fault, Model, Server};

#[cfg(test)]
mod tests {
    use crate::vocab::{
        lock,
        word::{instant, iso, key},
    };
    use serde_json::{Map, Value, json};
    use std::{
        collections::{HashMap, HashSet, VecDeque},
        io::{BufRead, BufReader, Read, Write},
        net::{TcpListener, TcpStream},
        sync::{
            Arc, Mutex,
            atomic::{AtomicBool, Ordering},
        },
        thread,
        time::Duration,
    };

    const NULLABLE: [&str; 8] = [
        "translation",
        "target_lang",
        "ipa",
        "part_of_speech",
        "definition",
        "context_sentence",
        "source_title",
        "source_url",
    ];

    #[derive(Clone)]
    pub struct Kept {
        pub fields: Map<String, Value>,
        /// When each field was set.
        times: HashMap<String, i64>,
        pub times_met: i64,
        more: Vec<Value>,
        place: i64,
    }
    impl Kept {
        fn text(&self, name: &str) -> Option<&str> {
            self.fields.get(name).and_then(Value::as_str)
        }
        pub fn removed(&self) -> bool {
            self.text("deleted_at").is_some()
        }
        fn family(&self, name: &str) -> Option<String> {
            self.text(name)
                .map(|tag| tag.split('-').next().unwrap_or(tag).to_owned())
        }
        fn speak(&mut self) {
            let language = self.family("source_lang").unwrap();
            if self.text("ipa").is_none() && language != "uk" {
                let sounds = format!("{} in {language}", self.text("term").unwrap());
                self.fields.insert("ipa".into(), sounds.into());
                self.fields.insert("ipa_made".into(), true.into());
            }
        }
        fn same(&self, other: &Kept) -> bool {
            let (a, b) = (self.family("target_lang"), other.family("target_lang"));
            let language = self.family("source_lang");
            language == other.family("source_lang")
                && key(self.text("term").unwrap(), language.as_deref().unwrap())
                    == key(other.text("term").unwrap(), language.as_deref().unwrap())
                && (a.is_none() || b.is_none() || a == b)
        }
    }

    #[derive(Clone)]
    pub struct Model {
        pub words: HashMap<String, Kept>,
        pub merged: HashMap<String, String>,
        place: i64,
        /// The cursors that were given out. Another one is from before a restore.
        given: HashSet<i64>,
        pub page: usize,
        pub expires_at: Option<String>,
        /// The clock of the server.
        pub now: i64,
        /// Study makes the sounds of a word that has none, except for Ukrainian.
        pub speaks: bool,
        /// Asks for everything always, or never, instead of after a cursor it cannot have given.
        pub send_all: Option<bool>,
    }
    impl Default for Model {
        fn default() -> Self {
            Self {
                words: HashMap::new(),
                merged: HashMap::new(),
                place: 1_798_270_280_405,
                given: HashSet::new(),
                page: 200,
                expires_at: None,
                now: instant("2026-12-26T07:31:20.412Z").unwrap(),
                speaks: false,
                send_all: None,
            }
        }
    }

    impl Model {
        fn step(&mut self) -> i64 {
            self.place += 7;
            self.place
        }
        pub fn live(&self) -> Vec<&Kept> {
            self.words.values().filter(|word| !word.removed()).collect()
        }
        /// The only live word with this term.
        pub fn word(&self, term: &str) -> (&String, &Kept) {
            let mut found = self
                .words
                .iter()
                .filter(|(_, word)| !word.removed() && word.text("term") == Some(term));
            let word = found.next().expect("no such word");
            assert!(found.next().is_none(), "two cards for one word");
            word
        }
        pub fn field(&self, term: &str, name: &str) -> Value {
            let (_, word) = self.word(term);
            word.fields.get(name).cloned().unwrap_or_default()
        }

        /// What another device sends.
        pub fn phone_sends(&mut self, item: Value) -> Value {
            self.take(&item)
        }

        /// A backup is put back; the clock goes on.
        pub fn restore(&mut self, backup: Model) {
            *self = Model {
                now: self.now,
                place: self.place + 1000,
                ..backup
            };
        }
        /// The same with a backup from before the first word.
        pub fn forget_everything(&mut self) {
            self.words.clear();
            self.merged.clear();
            self.given.clear();
            self.place += 1000;
        }

        /// `None` when the whole request is malformed.
        pub fn sync(&mut self, request: &Value) -> Option<Value> {
            let client = request["client_id"].as_str()?;
            let good = |c: char| c.is_ascii_alphanumeric() || c == '_' || c == '-';
            let cursor = request["cursor"].as_i64()?;
            let items = match request.get("words") {
                None => Vec::new(),
                Some(items) => items.as_array()?.clone(),
            };
            if !(3..=64).contains(&client.len()) || !client.chars().all(good) || items.len() > 100 {
                return None;
            }
            let results: Vec<Value> = items.iter().map(|item| self.take(item)).collect();
            let restored = cursor != 0 && !self.given.contains(&cursor);
            let cursor = if restored { 0 } else { cursor };
            let mut news: Vec<_> = self
                .words
                .iter()
                .filter(|(_, word)| word.place > cursor)
                .collect();
            news.sort_by_key(|(_, word)| word.place);
            let more = news.len() > self.page;
            news.truncate(self.page);
            let next = if more {
                news.last().unwrap().1.place
            } else {
                self.place
            };
            let words: Vec<Value> = news.iter().map(|(id, word)| self.show(id, word)).collect();
            self.given.insert(next);
            let mut answer = json!({
                "ok": true, "server_time": iso(self.now),
                "results": {"words": results, "reviews": []},
                "words": words, "cursor": next, "more": more,
                "settings": {"new_per_day": 10}, "key_expires_at": self.expires_at,
                "from_a_newer_server": [1, 2, 3],
            });
            if self.send_all.unwrap_or(restored) {
                answer["send_all"] = true.into();
            }
            Some(answer)
        }

        fn show(&self, id: &str, word: &Kept) -> Value {
            let mut fields = word.fields.clone();
            let updated = word.times.values().max().copied().unwrap_or(0);
            fields.insert("id".into(), id.into());
            fields.insert("updated_at".into(), iso(updated).into());
            for name in NULLABLE.iter().chain(&["deleted_at"]) {
                fields.entry(*name).or_insert(Value::Null);
            }
            fields.entry("known").or_insert(false.into());
            let made = fields["ipa"].is_string() && fields.get("ipa_made") == Some(&true.into());
            fields.insert("ipa_made".into(), made.into());
            fields.insert("times_met".into(), word.times_met.into());
            fields.insert("more_contexts".into(), word.more.clone().into());
            fields.insert(
                "card".into(),
                json!({"state": "new", "due_at": fields["created_at"], "reps": 0}),
            );
            fields.insert("unheard_of".into(), json!({"kept": "as it came"}));
            Value::Object(fields)
        }

        fn take(&mut self, item: &Value) -> Value {
            let answer = |id: &Value, status: &str| json!({"id": id, "status": status});
            let invalid =
                |issue: &str| json!({"id": item["id"], "status": "invalid", "issues": [issue]});
            let Some(id) = item["id"].as_str().filter(|id| id.len() == 36) else {
                return invalid("id: must be a UUID");
            };
            assert_eq!(id, id.to_lowercase());
            let Some(at) = item["updated_at"].as_str().and_then(instant) else {
                return invalid("updated_at: missing");
            };
            // A clock that is far ahead is taken as the time of the server.
            let at = if at > self.now + 300_000 {
                self.now
            } else {
                at
            };
            let mut fields = Map::new();
            for (name, value) in item.as_object().unwrap() {
                let limit = match name.as_str() {
                    "id" | "updated_at" | "times_met" | "card" | "more_contexts" => continue,
                    "known" | "ipa_made" => {
                        if !value.is_boolean() {
                            return invalid(&format!("{name}: must be true or false"));
                        }
                        fields.insert(name.clone(), value.clone());
                        continue;
                    }
                    "created_at" | "deleted_at" => {
                        let time = value.as_str().and_then(instant).map(|at| at.min(self.now));
                        if time.is_none() && !value.is_null() {
                            return invalid(&format!("{name}: must be a time"));
                        }
                        fields.insert(name.clone(), time.map_or(Value::Null, |at| iso(at).into()));
                        continue;
                    }
                    "term" | "ipa" | "source_title" => 200,
                    "translation" => 500,
                    "source_lang" | "target_lang" => 35,
                    "part_of_speech" | "source_app" => 40,
                    "definition" | "context_sentence" | "source_url" => 1000,
                    _ => continue,
                };
                let value = match value {
                    Value::Null => None,
                    Value::String(text) => Some(text.trim()).filter(|text| !text.is_empty()),
                    _ => return invalid(&format!("{name}: must be text")),
                };
                if name == "term" && value.is_none_or(|text| text.chars().count() > limit) {
                    return invalid("term: empty or longer than 200 characters");
                }
                let value: Option<String> = value.map(|text| text.chars().take(limit).collect());
                fields.insert(name.clone(), value.map_or(Value::Null, Value::String));
            }
            if let Some(stayed) = self.merged.get(id).cloned() {
                let gone = fields.get("deleted_at").is_some_and(|at| !at.is_null());
                let word = self.words.get_mut(&stayed).unwrap();
                if gone {
                    // Only that save is taken back.
                    word.times_met -= 1;
                    return json!({"id": id, "status": "merged", "word_id": stayed});
                }
                if fields.contains_key("term") {
                    return json!({"id": id, "status": "merged", "word_id": stayed});
                }
                let changed = self.set(&stayed, &fields, at);
                let status = if changed { "stored" } else { "duplicate" };
                return json!({"id": id, "status": status, "word_id": stayed});
            }
            if self.words.contains_key(id) {
                if !self.set(id, &fields, at) {
                    return answer(&item["id"], "duplicate");
                }
                let word = self.words[id].clone();
                let other = self
                    .words
                    .iter()
                    .find(|(other, kept)| *other != id && !kept.removed() && kept.same(&word))
                    .map(|(other, _)| other.clone());
                if let Some(other) = other.filter(|_| !word.removed()) {
                    self.merge(&other, &word, at);
                    self.merged.insert(id.into(), other.clone());
                    let place = self.step();
                    let now = iso(self.now);
                    let gone = self.words.get_mut(id).unwrap();
                    gone.fields.insert("deleted_at".into(), now.into());
                    gone.place = place;
                    return json!({"id": id, "status": "merged", "word_id": other});
                }
                return answer(&item["id"], "stored");
            }
            for name in ["term", "source_lang", "source_app", "created_at"] {
                if !fields.contains_key(name) {
                    return invalid(&format!("{name}: missing"));
                }
            }
            let mut word = Kept {
                times: fields.keys().map(|name| (name.clone(), at)).collect(),
                fields,
                times_met: 1,
                more: Vec::new(),
                place: 0,
            };
            let there = self
                .words
                .iter()
                .find(|(_, kept)| !kept.removed() && kept.same(&word))
                .map(|(there, _)| there.clone());
            if let Some(there) = there.filter(|_| !word.removed()) {
                self.merge(&there, &word, at);
                self.merged.insert(id.into(), there.clone());
                return json!({"id": id, "status": "merged", "word_id": there});
            }
            if self.speaks {
                word.speak();
            }
            let place = self.step();
            self.words.insert(id.into(), Kept { place, ..word });
            answer(&item["id"], "stored")
        }

        /// Each field by itself: the newest time wins. Returns whether anything changed.
        fn set(&mut self, id: &str, fields: &Map<String, Value>, at: i64) -> bool {
            let place = self.step();
            let speaks = self.speaks;
            let word = self.words.get_mut(id).unwrap();
            let mut changed = false;
            // Sounds made by rule go with the old letters.
            let other = ["term", "source_lang"].iter().any(|name| {
                let newer = word.times.get(*name).is_none_or(|before| at > *before);
                newer
                    && fields
                        .get(*name)
                        .is_some_and(|new| Some(new) != word.fields.get(*name))
            });
            if other && word.fields.get("ipa_made") == Some(&true.into()) {
                word.fields.insert("ipa".into(), Value::Null);
                word.fields.insert("ipa_made".into(), false.into());
            }
            for (name, value) in fields {
                if name == "ipa_made" {
                    continue;
                }
                let mut newer = word.times.get(name).is_none_or(|before| at > *before);
                if name == "ipa" {
                    let made =
                        |fields: &Map<String, Value>| fields.get("ipa_made") == Some(&true.into());
                    let here = word.text("ipa").is_some();
                    if value.is_string() && here && made(fields) != made(&word.fields) {
                        newer = !made(fields);
                    }
                    if newer {
                        word.fields.insert("ipa_made".into(), made(fields).into());
                    }
                }
                if newer {
                    word.fields.insert(name.clone(), value.clone());
                    word.times.insert(name.clone(), at);
                    changed = true;
                }
            }
            if changed {
                word.place = place;
                if speaks {
                    word.speak();
                }
            }
            changed
        }

        fn merge(&mut self, id: &str, from: &Kept, at: i64) {
            let place = self.step();
            let word = self.words.get_mut(id).unwrap();
            let sentence = ["context_sentence", "source_title", "source_url"];
            let empty = sentence.iter().all(|name| word.text(name).is_none());
            for name in NULLABLE {
                if sentence.contains(&name) && !empty {
                    continue;
                }
                if word.text(name).is_none()
                    && let Some(value) = from.fields.get(name).filter(|value| value.is_string())
                {
                    word.fields.insert(name.into(), value.clone());
                    word.times.insert(name.into(), at);
                    if name == "ipa" {
                        let made = from.fields.get("ipa_made") == Some(&true.into());
                        word.fields.insert("ipa_made".into(), made.into());
                    }
                }
            }
            if !empty && from.text("context_sentence") != word.text("context_sentence") {
                if let Some(sentence) = from.text("context_sentence") {
                    word.more.insert(0, json!({"sentence": sentence}));
                }
            }
            word.fields.insert("known".into(), false.into());
            word.times.insert("known".into(), at);
            word.times_met += from.times_met;
            word.place = place;
        }
    }

    /// What happens to the next request instead of an ordinary answer.
    #[derive(Clone)]
    pub enum Fault {
        /// A status with a body and further headers. Nothing is stored.
        Status(u16, &'static str, &'static str),
        /// The connection breaks before the server has looked at the request.
        Lost,
        /// The server does its work, but its answer gets lost.
        AnswerLost,
        /// The answer takes this long.
        Slow(Duration),
        /// The ordinary answer, but only for a request without this text; `400` for others.
        Allergic(&'static str),
        /// The ordinary answer for at most so many words; `413` for more.
        AtMost(usize),
    }

    pub struct Request {
        pub method: String,
        pub path: String,
        pub headers: String,
        pub body: Value,
    }

    #[derive(Default)]
    pub struct Shared {
        pub model: Model,
        pub faults: VecDeque<Fault>,
        /// Stays until it is taken away.
        pub always: Option<Fault>,
        pub requests: Vec<Request>,
        pub key: String,
    }

    pub struct Server {
        pub address: String,
        pub shared: Arc<Mutex<Shared>>,
        stop: Arc<AtomicBool>,
        port: u16,
    }
    impl Server {
        pub fn start(key: &str) -> Self {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let port = listener.local_addr().unwrap().port();
            let shared = Arc::new(Mutex::new(Shared {
                key: key.into(),
                ..Shared::default()
            }));
            let stop = Arc::new(AtomicBool::new(false));
            let (state, ended) = (shared.clone(), stop.clone());
            thread::spawn(move || {
                for stream in listener.incoming() {
                    if ended.load(Ordering::SeqCst) {
                        break;
                    }
                    let state = state.clone();
                    thread::spawn(move || {
                        if let Ok(stream) = stream {
                            serve(stream, &state);
                        }
                    });
                }
            });
            Self {
                address: format!("http://127.0.0.1:{port}/api/vocab/sync"),
                shared,
                stop,
                port,
            }
        }
        pub fn fail(&self, fault: Fault) {
            lock(&self.shared).faults.push_back(fault);
        }
        pub fn always(&self, fault: Option<Fault>) {
            lock(&self.shared).always = fault;
        }
        pub fn count(&self) -> usize {
            lock(&self.shared).requests.len()
        }
        /// The two lines the owner copies in Settings.
        pub fn lines(&self) -> String {
            let key = &lock(&self.shared).key;
            format!("STUDY_VOCAB_URL={}\nSTUDY_VOCAB_TOKEN={key}", self.address)
        }
        pub fn model<R>(&self, look: impl FnOnce(&mut Model) -> R) -> R {
            look(&mut lock(&self.shared).model)
        }
    }
    impl Drop for Server {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::SeqCst);
            let _ = TcpStream::connect(("127.0.0.1", self.port));
        }
    }

    fn serve(stream: TcpStream, shared: &Mutex<Shared>) {
        let mut reader = BufReader::new(stream.try_clone().unwrap());
        let mut first = String::new();
        if reader.read_line(&mut first).unwrap_or(0) == 0 {
            return;
        }
        let mut parts = first.split_whitespace();
        let method = parts.next().unwrap_or("").to_owned();
        let path = parts.next().unwrap_or("").to_owned();
        let (mut headers, mut length, mut chunked) = (String::new(), 0, false);
        loop {
            let mut line = String::new();
            if reader.read_line(&mut line).unwrap_or(0) == 0 || line.trim().is_empty() {
                break;
            }
            let lower = line.to_ascii_lowercase();
            if let Some(value) = lower.strip_prefix("content-length:") {
                length = value.trim().parse().unwrap();
            }
            chunked |= lower.starts_with("transfer-encoding:") && lower.contains("chunked");
            headers.push_str(&line);
        }
        let mut body = vec![0; length];
        if chunked {
            loop {
                let mut line = String::new();
                reader.read_line(&mut line).unwrap();
                let size = usize::from_str_radix(line.trim(), 16).unwrap();
                let mut part = vec![0; size + 2];
                reader.read_exact(&mut part).unwrap();
                if size == 0 {
                    break;
                }
                body.extend_from_slice(&part[..size]);
            }
        } else if reader.read_exact(&mut body).is_err() {
            return;
        }
        let text = String::from_utf8(body).unwrap();
        let request: Value = serde_json::from_str(&text).unwrap_or(Value::Null);
        let words = request["words"].as_array().map_or(0, Vec::len);
        let mut slow = Duration::ZERO;
        let (status, more, answer) = {
            let mut shared = lock(shared);
            let allowed = headers.lines().any(|line| {
                line.trim() == format!("Authorization: Bearer {}", shared.key)
                    || line.trim() == format!("authorization: Bearer {}", shared.key)
            });
            shared.requests.push(Request {
                method: method.clone(),
                path: path.clone(),
                headers,
                body: request.clone(),
            });
            let fault = shared.faults.pop_front().or_else(|| shared.always.clone());
            let mut lost = false;
            let mut turned_away = None;
            match fault {
                None => (),
                Some(Fault::Status(status, more, body)) => {
                    turned_away = Some((status, more, body.to_owned()));
                }
                Some(Fault::Lost) => return,
                Some(Fault::AnswerLost) => lost = true,
                Some(Fault::Slow(time)) => slow = time,
                Some(Fault::Allergic(word)) if text.contains(word) => {
                    turned_away =
                        Some((400, "", r#"{"error":"invalid","issues":["words"]}"#.into()));
                }
                Some(Fault::AtMost(limit)) if words > limit => {
                    turned_away = Some((413, "", r#"{"error":"too_large"}"#.into()));
                }
                Some(Fault::Allergic(_) | Fault::AtMost(_)) => (),
            }
            let answer = if let Some(answer) = turned_away {
                answer
            } else if path != "/api/vocab/sync" {
                (404, "", r#"{"error":"not_found"}"#.into())
            } else if !allowed {
                (401, "", r#"{"error":"unauthorized"}"#.into())
            } else if method == "GET" {
                let model = &shared.model;
                let answer = json!({"ok": true, "words": model.live().len(), "due": 0, "key": {
                    "label": "Ranslator on the PC", "created_at": "2026-12-25T22:05:00.000Z",
                    "expires_at": model.expires_at}});
                (200, "", answer.to_string())
            } else {
                match shared.model.sync(&request) {
                    Some(answer) => (200, "", answer.to_string()),
                    None => (
                        400,
                        "",
                        r#"{"error":"invalid","issues":["request"]}"#.into(),
                    ),
                }
            };
            if lost {
                return;
            }
            answer
        };
        thread::sleep(slow);
        let mut stream = stream;
        let _ = write!(
            stream,
            "HTTP/1.1 {status} Whatever\r\nContent-Type: application/json\r\n\
             Content-Length: {}\r\nConnection: close\r\n{more}\r\n{answer}",
            answer.len()
        );
        let _ = stream.flush();
    }
}
