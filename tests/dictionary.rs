//! Dictionary cards for single words: response parsing (fixtures shaped like real `client=gtx`
//! answers, with synthetic definitions), which inputs qualify, privacy rules, and lookups
//! against a local mock server. No word leaves the machine.
use ranslator::{
    config::Config,
    dictionary::{self, Entry},
    provider::Translation,
};
use serde_json::Value;
use std::{
    io::{Read, Write},
    net::TcpListener,
    sync::{Arc, Mutex, atomic::AtomicBool},
    time::Duration,
};

fn fixture(name: &str) -> Value {
    let path = format!(
        "{}/tests/fixtures/dictionary/{name}.json",
        env!("CARGO_MANIFEST_DIR")
    );
    serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap()
}

#[test]
fn noun_and_verb_groups_keep_order_reverse_translations_scores_and_articles() {
    let entry = dictionary::parse(&fixture("bank_en_de"), "bank", "en", "de").unwrap();
    assert_eq!(entry.word, "bank");
    assert_eq!((entry.source.as_str(), entry.target.as_str()), ("en", "de"));
    let parts: Vec<&str> = entry.groups.iter().map(|g| g.pos.as_str()).collect();
    assert_eq!(parts, ["noun", "verb"]);
    let noun = &entry.groups[0].terms;
    assert_eq!(noun[0].word, "Bank");
    assert_eq!(noun[0].article, "die");
    assert!(noun[0].score > noun[1].score);
    // Reverse translations are capped and keep the service's order.
    assert_eq!(noun[0].reverse, ["bank", "bench", "seat", "pew"]);
    assert_eq!(entry.groups[1].terms[1].word, "sich verlassen");
    assert!(entry.groups[1].terms[1].article.is_empty());
    // Latin-script words get no transliteration (the service sends a pronunciation hint).
    assert_eq!(entry.transliteration, "");

    // Two definitions per part of speech; a missing example comes from the example list,
    // without markup and with entities decoded.
    let definitions: Vec<(&str, &str)> = entry
        .definitions
        .iter()
        .map(|d| (d.pos.as_str(), d.example.as_str()))
        .collect();
    assert_eq!(
        definitions,
        [
            ("noun", "they had a picnic on the bank"),
            ("noun", "she paid the cheque into her bank & left"),
            ("verb", "she banked her first salary"),
        ]
    );
    assert_eq!(
        entry.definitions[0].text,
        "the sloping ground beside a river or a lake."
    );

    // The message the controller sends: protocol keys the native card reads.
    let message = serde_json::to_value(&entry).unwrap();
    assert_eq!(message["groups"][0]["terms"][0]["article"], "die");
    assert!(message["groups"][1]["terms"][0].get("article").is_none());
    assert!(message["definitions"][0]["example"].is_string());
    assert_eq!(message["transliteration"], "");
}

#[test]
fn word_without_dictionary_data_has_no_entry() {
    assert_eq!(
        dictionary::parse(&fixture("no_data"), "qwzxv", "en", "ru"),
        None
    );
}

#[test]
fn cjk_and_cyrillic_words_carry_a_transliteration() {
    let entry = dictionary::parse(&fixture("shu_zh_en"), "书", "auto", "en").unwrap();
    assert_eq!(entry.transliteration, "Shū");
    // An automatic source becomes the language the service detected.
    assert_eq!(entry.source, "zh");
    assert_eq!(entry.groups.len(), 2);
    assert_eq!(entry.groups[0].terms[0].word, "book");
    assert_eq!(entry.groups[0].terms[0].reverse[0], "书");
    assert_eq!(entry.groups[1].pos, "verb");
    assert!(entry.definitions.is_empty());

    let entry = dictionary::parse(&fixture("kniga_ru_en"), "книга", "ru", "en").unwrap();
    assert_eq!(entry.transliteration, "kniga");
    assert_eq!(entry.groups[1].pos, "abbreviation");
    assert_eq!(entry.definitions.len(), 2);
    assert_eq!(entry.definitions[0].example, "Новая книга");
    assert_eq!(entry.definitions[1].example, "");
}

#[test]
fn malformed_answers_never_panic() {
    for value in [
        serde_json::json!(null),
        serde_json::json!({}),
        serde_json::json!([]),
        serde_json::json!([null, "noun", 3]),
        serde_json::json!([[], [[null, null, [[null], [5, null]]]]]),
        serde_json::json!([
            [],
            [["noun", 7, "x"]],
            null,
            null,
            null,
            null,
            null,
            null,
            null,
            null,
            null,
            null,
            [["noun", [[null], [7]]]],
            4
        ]),
    ] {
        assert_eq!(dictionary::parse(&value, "x", "en", "de"), None, "{value}");
    }
    // Older answers list words without details.
    let entry = dictionary::parse(
        &serde_json::json!([[], [["Noun", ["Haus", "Heim", "Haus"]]]]),
        "house",
        "en",
        "de",
    )
    .unwrap();
    assert_eq!(entry.groups[0].pos, "noun");
    let words: Vec<&str> = entry.groups[0]
        .terms
        .iter()
        .map(|t| t.word.as_str())
        .collect();
    assert_eq!(words, ["Haus", "Heim"]);
}

#[test]
fn only_single_words_and_short_phrases_qualify() {
    assert_eq!(dictionary::word("  run ").as_deref(), Some("run"));
    assert_eq!(dictionary::word("«Haus».").as_deref(), Some("Haus"));
    assert_eq!(
        dictionary::word("take off from").as_deref(),
        Some("take off from")
    );
    assert_eq!(dictionary::word("книга").as_deref(), Some("книга"));
    assert_eq!(
        dictionary::word("ありがとう").as_deref(),
        Some("ありがとう")
    );
    for text in [
        "",
        "   ",
        "42",
        "?!",
        "this is four words",
        "line\nbreak",
        "supercalifragilisticexpialidociouslyyyyyyy",
        "今日はとても良い天気ですね散歩",
    ] {
        assert_eq!(dictionary::word(text), None, "{text:?}");
    }
}

fn translation(provider: &str) -> Translation {
    Translation {
        text: "бегать".into(),
        source: "en".into(),
        target: "ru".into(),
        provider: provider.into(),
    }
}

#[test]
fn words_go_to_google_only_where_the_translation_already_went_unless_allowed() {
    let google = Config {
        provider: "google".into(),
        ..Config::default()
    };
    assert!(dictionary::allowed(&google, "google"));
    // Automatic mode without a local model resolves to Google.
    let automatic_online = Config {
        provider: "google".into(),
        automatic: true,
        ..Config::default()
    };
    assert!(dictionary::allowed(&automatic_online, "mymemory"));
    // Automatic mode with a local model: only when it fell back to Google.
    let automatic_local = Config {
        provider: "ollama".into(),
        automatic: true,
        ..Config::default()
    };
    assert!(!dictionary::allowed(&automatic_local, "ollama"));
    assert!(dictionary::allowed(&automatic_local, "google"));
    for provider in ["ollama", "cli", "compatible", "deepl", "mymemory", "lingva"] {
        let mut config = Config {
            provider: provider.into(),
            ..Config::default()
        };
        assert!(!dictionary::allowed(&config, provider), "{provider}");
        assert!(dictionary::Request::new(&config, "run", &translation(provider), "r1").is_none());
        config.dictionary.online_lookup = true;
        assert!(dictionary::allowed(&config, provider), "{provider}");
        assert!(dictionary::Request::new(&config, "run", &translation(provider), "r1").is_some());
    }
    // Turning the card off stops every lookup, including Google's.
    let mut off = google.clone();
    off.dictionary.enabled = false;
    assert!(!dictionary::allowed(&off, "google"));
    // Sentences and untranslated text are never looked up.
    assert!(
        dictionary::Request::new(
            &google,
            "Run to the bank now please",
            &translation("google"),
            "r1"
        )
        .is_none()
    );
    let mut same = translation("google");
    same.target = "en".into();
    assert!(dictionary::Request::new(&google, "run", &same, "r1").is_none());
}

/// Answers every connection with `body` and counts the requests; records the last request.
fn serve(body: String) -> (String, Arc<Mutex<Vec<String>>>) {
    serve_response(format!(
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
        body.len()
    ))
}

/// Like [`serve`], answering with the complete HTTP `response`.
fn serve_response(response: String) -> (String, Arc<Mutex<Vec<String>>>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let base = format!(
        "http://{}/translate_a/single",
        listener.local_addr().unwrap()
    );
    let log = Arc::new(Mutex::new(Vec::new()));
    let recorded = log.clone();
    std::thread::spawn(move || {
        for stream in listener.incoming() {
            let Ok(mut stream) = stream else { return };
            stream
                .set_read_timeout(Some(Duration::from_secs(5)))
                .unwrap();
            let mut input = Vec::new();
            loop {
                let mut bytes = [0; 8192];
                let length = stream.read(&mut bytes).unwrap_or(0);
                if length == 0 {
                    break;
                }
                input.extend_from_slice(&bytes[..length]);
                if let Some(end) = input.windows(4).position(|part| part == b"\r\n\r\n") {
                    let head = String::from_utf8_lossy(&input[..end]).to_lowercase();
                    let length = head
                        .lines()
                        .find_map(|line| line.strip_prefix("content-length:"))
                        .map_or(0, |value| value.trim().parse::<usize>().unwrap());
                    if input.len() >= end + 4 + length {
                        break;
                    }
                }
            }
            recorded
                .lock()
                .unwrap()
                .push(String::from_utf8_lossy(&input).into_owned());
            let _ = stream.write_all(response.as_bytes());
        }
    });
    (base, log)
}

#[test]
fn lookups_ask_for_dictionary_data_and_are_cached() {
    let (base, log) = serve(fixture("bank_en_de").to_string());
    let mut config = Config {
        provider: "google".into(),
        ..Config::default()
    };
    config.service_endpoints.insert("google".into(), base);
    let cancel = Arc::new(AtomicBool::new(false));
    let translation = Translation {
        text: "Bank".into(),
        source: "en".into(),
        target: "de".into(),
        provider: "google".into(),
    };
    let request = dictionary::Request::new(&config, "bank", &translation, "req-7").unwrap();
    let message = request.run(&cancel).unwrap();
    assert_eq!(message["type"], "dictionary_entry");
    assert_eq!(message["request_id"], "req-7");
    assert_eq!(message["word"], "bank");
    assert_eq!(message["groups"][0]["terms"][0]["word"], "Bank");
    {
        let requests = log.lock().unwrap();
        assert_eq!(requests.len(), 1);
        let request = &requests[0];
        for part in [
            "client=gtx",
            "sl=en",
            "tl=de",
            "hl=en",
            "dt=bd",
            "dt=md",
            "dt=ex",
            "dt=rm",
        ] {
            assert!(request.contains(part), "{part} missing from {request}");
        }
        // The word travels in the form body, not the URL.
        assert!(request.ends_with("q=bank"));
    }
    // The same word again comes from memory.
    let cached: Entry =
        dictionary::lookup(&config, "bank", "en", "de", &cancel).expect("cached entry");
    assert_eq!(cached.groups.len(), 2);
    assert_eq!(log.lock().unwrap().len(), 1);
    // A cancelled lookup sends nothing.
    let cancelled = Arc::new(AtomicBool::new(true));
    assert!(dictionary::lookup(&config, "run", "en", "de", &cancelled).is_none());
    assert_eq!(log.lock().unwrap().len(), 1);
}

#[test]
fn unreachable_service_yields_no_entry_and_no_error() {
    let mut config = Config::default();
    config.service_endpoints.insert(
        "google".into(),
        "http://127.0.0.1:9/translate_a/single".into(),
    );
    let cancel = Arc::new(AtomicBool::new(false));
    assert!(dictionary::lookup(&config, "house", "en", "de", &cancel).is_none());
}

#[test]
fn google_block_yields_no_entry_and_pauses_further_lookups() {
    let (base, log) = serve_response(
        "HTTP/1.1 302 Found\r\nLocation: https://www.google.com/sorry/index?continue=x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
            .into(),
    );
    let mut config = Config {
        provider: "google".into(),
        ..Config::default()
    };
    config.service_endpoints.insert("google".into(), base);
    let cancel = Arc::new(AtomicBool::new(false));
    let translation = Translation {
        text: "Haus".into(),
        source: "en".into(),
        target: "de".into(),
        provider: "google".into(),
    };
    for word in ["house", "garden"] {
        let request = dictionary::Request::new(&config, word, &translation, "req-1").unwrap();
        assert!(request.run(&cancel).is_none());
    }
    assert_eq!(
        log.lock().unwrap().len(),
        1,
        "a blocked network is left alone"
    );
}

/// Contacts the real service with synthetic words: `cargo test --test dictionary -- --ignored`.
#[test]
#[ignore = "sends synthetic words to translate.googleapis.com"]
fn live_lookup_of_synthetic_words() {
    let config = Config::default();
    let cancel = Arc::new(AtomicBool::new(false));
    for (word, source, target) in [
        ("run", "en", "ru"),
        ("bank", "en", "de"),
        ("Haus", "de", "en"),
        ("книга", "ru", "en"),
    ] {
        let entry = dictionary::lookup(&config, word, source, target, &cancel)
            .unwrap_or_else(|| panic!("no entry for {word}"));
        assert!(!entry.groups.is_empty(), "{word}: {entry:?}");
        println!("{}", serde_json::to_string(&entry).unwrap());
    }
}
