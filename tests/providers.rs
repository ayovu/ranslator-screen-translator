//! Online translation providers: chunking, response parsing, language detection, and the
//! Automatic chain. Network tests use local mock servers only; no text leaves the machine.
use ranslator::{
    config::Config,
    language,
    provider::{self, chunk, deepl, google, libretranslate, lingva, mymemory, yandex},
};
use serde_json::{Value, json};
use std::{
    io::{Read, Write},
    net::TcpListener,
    sync::{Arc, Mutex, atomic::AtomicBool},
    time::Duration,
};

fn never() -> Arc<AtomicBool> {
    Arc::new(AtomicBool::new(false))
}

// ---------- chunking ----------

fn assert_chunks(text: &str, max: usize, measure: chunk::Measure) -> Vec<&str> {
    let pieces = chunk::split(text, max, measure);
    assert_eq!(pieces.concat(), text, "chunks must reproduce the source");
    for piece in &pieces {
        let size = match measure {
            chunk::Measure::Bytes => piece.len(),
            chunk::Measure::Chars => piece.chars().count(),
        };
        assert!(size <= max, "chunk of {size} exceeds {max}: {piece:?}");
        assert!(!piece.is_empty());
    }
    pieces
}

#[test]
fn short_text_is_one_chunk() {
    assert_eq!(
        assert_chunks("Hello world.", 500, chunk::Measure::Bytes),
        ["Hello world."]
    );
    assert!(chunk::split("", 500, chunk::Measure::Bytes).is_empty());
}

#[test]
fn chunks_split_after_sentences_not_inside_words() {
    let text = "This is a synthetic sentence number one. ".repeat(30);
    let pieces = assert_chunks(&text, 500, chunk::Measure::Bytes);
    assert!(pieces.len() >= 3);
    for piece in &pieces {
        assert!(piece.ends_with(". "), "split inside a sentence: {piece:?}");
    }
}

#[test]
fn cyrillic_chunks_respect_byte_limit_and_char_boundaries() {
    // ~1200 bytes: two bytes per Cyrillic letter.
    let text = "Это синтетическое предложение. ".repeat(21);
    let pieces = assert_chunks(&text, 500, chunk::Measure::Bytes);
    assert_eq!(pieces.len(), 3);
    for piece in &pieces {
        assert!(piece.ends_with(". "));
    }
}

#[test]
fn cjk_without_spaces_splits_after_full_width_punctuation() {
    let text = "这是一个用于测试的句子。".repeat(40);
    let pieces = assert_chunks(&text, 500, chunk::Measure::Bytes);
    for piece in &pieces {
        assert!(piece.ends_with('。'), "{piece:?}");
    }
    // No punctuation or spaces at all: hard cut on a character boundary.
    let unbroken = "漢".repeat(400);
    let pieces = assert_chunks(&unbroken, 500, chunk::Measure::Bytes);
    assert!(pieces.iter().all(|piece| piece.len() % 3 == 0));
}

#[test]
fn paragraphs_are_preferred_and_character_limits_count_chars() {
    let paragraph = "Word ".repeat(70);
    let text = format!("{paragraph}\n\n{paragraph}");
    let pieces = assert_chunks(&text, 400, chunk::Measure::Chars);
    assert!(pieces[0].ends_with("\n\n"), "{:?}", pieces[0]);
    // Exactly at the limit stays whole; one more character splits.
    let exact = "é".repeat(100);
    assert_eq!(assert_chunks(&exact, 100, chunk::Measure::Chars).len(), 1);
    assert_eq!(
        assert_chunks(&format!("{exact}é"), 100, chunk::Measure::Chars).len(),
        2
    );
    assert_eq!(assert_chunks(&exact, 200, chunk::Measure::Bytes).len(), 1);
    assert_eq!(assert_chunks(&exact, 199, chunk::Measure::Bytes).len(), 2);
}

// ---------- language detection ----------

#[test]
fn short_ui_strings_are_detected_among_the_users_languages() {
    let mine = ["ru", "en", "eng+rus+ukr"];
    for (text, expected) in [
        ("OK", "en"),
        ("Save", "en"),
        ("Settings", "en"),
        ("Open", "en"),
        ("Cancel", "en"),
        ("Hello world", "en"),
        ("error: file not found", "en"),
        ("Да", "ru"),
        ("Настройки", "ru"),
        ("Налаштування", "uk"),
        ("Привіт, як справи? Що нового? Їжак", "uk"),
    ] {
        assert_eq!(
            language::detect_among(text, &mine).as_deref(),
            Some(expected),
            "{text}"
        );
    }
    assert_eq!(language::detect_among("12345 + 6", &mine), None);
    // A reliable guess outside the user's languages still wins.
    assert_eq!(
        language::detect_among(
            "Dies ist ein vollständiger deutscher Satz über das Übersetzen von Texten am Computer.",
            &mine
        )
        .as_deref(),
        Some("de")
    );
    // Scripts used by a single language need no allowlist.
    assert_eq!(
        language::detect_among("こんにちは", &mine).as_deref(),
        Some("ja")
    );
}

// ---------- response parsing ----------

#[test]
fn google_response_joins_segments_and_reports_detected_language() {
    let value = json!([
        [
            ["Привет, мир. ", "Hello world. ", null, null, 10],
            [
                "Как вы?",
                "How are you?",
                null,
                null,
                10,
                null,
                null,
                [[]],
                [[["x", "y"]]]
            ]
        ],
        null,
        "en",
        null,
        null,
        null,
        0.98,
        [],
        [["en"], null, [0.98], ["en"]]
    ]);
    let (text, detected) = google::parse(&value).unwrap();
    assert_eq!(text, "Привет, мир. Как вы?");
    assert_eq!(detected.as_deref(), Some("en"));
    let (_, detected) = google::parse(&json!([[["你好", "Hello"]], null, "zh-CN"])).unwrap();
    assert_eq!(detected.as_deref(), Some("zh"));
    for invalid in [json!(null), json!([]), json!([[]]), json!([[[null, "x"]]])] {
        assert!(google::parse(&invalid).is_err(), "{invalid}");
    }
    assert_eq!(google::code("zh"), "zh-CN");
    assert_eq!(google::code("ru"), "ru");
}

#[test]
fn mymemory_in_body_errors_are_actionable() {
    for (value, expected) in [
        (
            json!({"responseStatus":"403","responseDetails":"PLEASE SELECT TWO DISTINCT LANGUAGES","responseData":{"translatedText":"PLEASE SELECT TWO DISTINCT LANGUAGES"}}),
            "same",
        ),
        (
            json!({"responseStatus":"403","responseDetails":"'AUTO' IS AN INVALID SOURCE LANGUAGE . EXAMPLE: LANGPAIR=EN|IT","responseData":{"translatedText":"'AUTO' IS AN INVALID SOURCE LANGUAGE"}}),
            "does not support this language pair",
        ),
        (
            json!({"responseStatus":403,"responseDetails":"QUERY LENGTH LIMIT EXCEEDED. MAX ALLOWED QUERY : 500 CHARS","responseData":{"translatedText":"QUERY LENGTH LIMIT EXCEEDED"}}),
            "too long",
        ),
        (
            json!({"responseStatus":200,"quotaFinished":false,"responseData":{"translatedText":"MYMEMORY WARNING: YOU USED ALL AVAILABLE FREE TRANSLATIONS FOR TODAY. NEXT AVAILABLE IN  10 HOURS 05 MINUTES 07 SECONDS VISIT HTTPS://MYMEMORY.TRANSLATED.NET/DOC/USAGELIMITS.PHP TO TRANSLATE MORE"}}),
            "quota",
        ),
        (
            json!({"responseStatus":"429","responseData":{"translatedText":""}}),
            "quota",
        ),
        (
            json!({"responseStatus":"500","responseData":{"translatedText":"x"}}),
            "status 500",
        ),
        (
            json!({"responseStatus":200,"responseData":{"translatedText":" "}}),
            "no translation",
        ),
    ] {
        let error = mymemory::parse(&value).unwrap_err().to_string();
        assert!(error.contains(expected), "{value}: {error}");
        assert!(!error.contains("MYMEMORY.TRANSLATED.NET"));
    }
    let quota = mymemory::parse(&json!({"responseStatus":200,"responseData":{"translatedText":"MYMEMORY WARNING: YOU USED ALL AVAILABLE FREE TRANSLATIONS FOR TODAY. NEXT AVAILABLE IN  10 HOURS 05 MINUTES 07 SECONDS VISIT X"}}))
        .unwrap_err()
        .to_string();
    assert!(quota.contains("It resets in 10 h 5 min."), "{quota}");
    let (text, detected) = mymemory::parse_with_language(
        &json!({"responseStatus":200,"responseData":{"translatedText":"Привет","detectedLanguage":"en"}}),
    )
    .unwrap();
    assert_eq!(text, "Привет");
    assert_eq!(detected.as_deref(), Some("en"));
}

#[test]
fn deepl_endpoint_follows_the_key_type_unless_overridden() {
    assert_eq!(deepl::endpoint("abc-123:fx", ""), deepl::FREE_ENDPOINT);
    assert_eq!(deepl::endpoint(" abc-123:fx \n", ""), deepl::FREE_ENDPOINT);
    assert_eq!(deepl::endpoint("abc-123", ""), deepl::PRO_ENDPOINT);
    assert_eq!(
        deepl::endpoint("abc:fx", "https://proxy.example/"),
        "https://proxy.example"
    );
    assert_eq!(deepl::code("pt"), "PT");
    let (text, detected) =
        deepl::parse(&json!({"translations":[{"detected_source_language":"EN","text":"Hallo"}]}))
            .unwrap();
    assert_eq!((text.as_str(), detected.as_deref()), ("Hallo", Some("en")));
    assert!(deepl::parse(&json!({"translations":[]})).is_err());
}

#[test]
fn lingva_encodes_text_as_a_single_path_segment() {
    assert_eq!(lingva::encode_segment("a/b c?é"), "a%2Fb%20c%3F%C3%A9");
    let (text, detected) =
        lingva::parse(&json!({"translation":"Hallo","info":{"detectedSource":"en"}})).unwrap();
    assert_eq!((text.as_str(), detected.as_deref()), ("Hallo", Some("en")));
    assert!(lingva::parse(&json!({"error":"x"})).is_err());
}

// ---------- mock servers ----------

struct Request {
    line: String,
    headers: String,
    body: Vec<u8>,
}

/// Serves one scripted JSON response per connection, in order, and records the requests.
fn serve(responses: Vec<(u16, String)>) -> (String, Arc<Mutex<Vec<Request>>>) {
    serve_with_headers(
        responses
            .into_iter()
            .map(|(status, body)| (status, "Content-Type: application/json\r\n".into(), body))
            .collect(),
    )
}

/// Like [`serve`], with each response's own header lines (each ending in CRLF).
fn serve_with_headers(responses: Vec<(u16, String, String)>) -> (String, Arc<Mutex<Vec<Request>>>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let base = format!("http://{}", listener.local_addr().unwrap());
    let log = Arc::new(Mutex::new(Vec::new()));
    let recorded = log.clone();
    std::thread::spawn(move || {
        for (status, headers, response) in responses {
            let Ok((mut stream, _)) = listener.accept() else {
                return;
            };
            stream
                .set_read_timeout(Some(Duration::from_secs(5)))
                .unwrap();
            let mut input = Vec::new();
            let (head, body) = loop {
                let mut bytes = [0; 8192];
                let length = stream.read(&mut bytes).unwrap_or(0);
                if length == 0 {
                    break (String::from_utf8_lossy(&input).into_owned(), Vec::new());
                }
                input.extend_from_slice(&bytes[..length]);
                if let Some(end) = input.windows(4).position(|part| part == b"\r\n\r\n") {
                    let head = String::from_utf8_lossy(&input[..end]).into_owned();
                    let length = head
                        .to_lowercase()
                        .lines()
                        .find_map(|line| line.strip_prefix("content-length:").map(str::to_owned))
                        .map_or(0, |value| value.trim().parse::<usize>().unwrap());
                    if input.len() >= end + 4 + length {
                        break (head, input[end + 4..end + 4 + length].to_vec());
                    }
                }
            };
            let mut lines = head.lines();
            recorded.lock().unwrap().push(Request {
                line: lines.next().unwrap_or_default().into(),
                headers: lines.collect::<Vec<_>>().join("\n"),
                body,
            });
            let _ = write!(
                stream,
                "HTTP/1.1 {status} Fixture\r\n{headers}Content-Length: {}\r\nConnection: close\r\n\r\n{response}",
                response.len()
            );
        }
    });
    (base, log)
}

fn query_value(line: &str, key: &str) -> Option<String> {
    let target = line.split(' ').nth(1)?;
    let query = target.split_once('?')?.1;
    query.split('&').find_map(|pair| {
        let (name, value) = pair.split_once('=')?;
        (name == key).then(|| decode(value))
    })
}

fn decode(value: &str) -> String {
    let bytes = value.as_bytes();
    let mut output = Vec::new();
    let mut index = 0;
    while index < bytes.len() {
        match bytes[index] {
            b'%' => {
                output.push(u8::from_str_radix(&value[index + 1..index + 3], 16).unwrap());
                index += 3;
            }
            b'+' => {
                output.push(b' ');
                index += 1;
            }
            byte => {
                output.push(byte);
                index += 1;
            }
        }
    }
    String::from_utf8(output).unwrap()
}

fn with_services(services: &[(&str, &str)], provider: &str) -> Config {
    let mut config = Config {
        provider: provider.into(),
        preferred_language: "ru".into(),
        fallback_language: "en".into(),
        ocr_languages: "eng+rus".into(),
        ..Config::default()
    };
    for (id, url) in services {
        config.service_endpoints.insert((*id).into(), (*url).into());
    }
    config
}

fn google_reply(text: &str, detected: &str) -> String {
    json!([[[text, "source", null, null, 10]], null, detected]).to_string()
}

#[test]
fn google_sends_long_text_in_form_bodies_and_reports_the_detected_source() {
    let first = "Synthetic sentence for chunking. ".repeat(140); // > 4500 chars
    let (base, log) = serve(vec![
        (200, google_reply("Часть один.", "en")),
        (200, google_reply("Часть два.", "en")),
    ]);
    let config = with_services(&[("google", &format!("{base}/translate"))], "google");
    let result = provider::translate(&config, &first, None, None, &never()).unwrap();
    assert_eq!(result.provider, "google");
    assert_eq!(result.source, "en");
    assert_eq!(result.target, "ru");
    assert_eq!(result.text, "Часть один. Часть два.");
    let requests = log.lock().unwrap();
    assert_eq!(requests.len(), 2);
    for request in requests.iter() {
        assert!(request.line.starts_with("POST /translate?"));
        assert_eq!(query_value(&request.line, "sl").as_deref(), Some("auto"));
        assert_eq!(query_value(&request.line, "tl").as_deref(), Some("ru"));
        assert_eq!(query_value(&request.line, "client").as_deref(), Some("gtx"));
        let body = String::from_utf8(request.body.clone()).unwrap();
        let q = decode(body.strip_prefix("q=").unwrap());
        assert!(q.chars().count() <= google::CHUNK_CHARS);
        assert!(q.ends_with("chunking."), "split inside a sentence");
    }
}

#[test]
fn google_retries_one_transient_server_error() {
    let (base, log) = serve(vec![
        (503, "{}".into()),
        (200, google_reply("Привет", "en")),
    ]);
    let config = with_services(&[("google", &base)], "google");
    let result = provider::translate(&config, "Hello", None, None, &never()).unwrap();
    assert_eq!(result.text, "Привет");
    assert_eq!(log.lock().unwrap().len(), 2);
}

#[test]
fn google_rate_limit_is_reported_without_falling_back() {
    let (google, _) = serve(vec![(429, "private-server-body".into())]);
    let (memory, memory_log) = serve(vec![(200, "{}".into())]);
    let config = with_services(&[("google", &google), ("mymemory", &memory)], "google");
    let error = provider::translate(&config, "Hello there", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(
        error.contains("Google Translate") && error.contains("rate limit"),
        "{error}"
    );
    assert!(error.contains("Automatic or another provider"), "{error}");
    assert!(!error.contains("private-server-body"));
    std::thread::sleep(Duration::from_millis(100));
    assert!(
        memory_log.lock().unwrap().is_empty(),
        "explicit provider must not fall back"
    );
}

/// Headers of Google's answer when it blocks a network: a redirect to its CAPTCHA page.
const SORRY_REDIRECT: &str = "Location: https://www.google.com/sorry/index?continue=https://translate.googleapis.com/translate_a/single&q=token\r\nContent-Type: text/html; charset=UTF-8\r\n";
const SORRY_PAGE: &str = "<html><body>Our systems have detected unusual traffic from your computer network.</body></html>";
const BLOCK_MESSAGE: &str = "Google is temporarily limiting requests from your network (\"unusual traffic\"). Try again later, or choose another provider.";

#[test]
fn google_block_is_recognised_but_answers_quoting_the_phrase_are_not() {
    let sorry = Some("https://www.google.com/sorry/index?continue=x");
    assert!(google::is_block(302, sorry, "<HTML>302 Moved</HTML>"));
    assert!(google::is_block(302, Some("/sorry/index?continue=x"), ""));
    assert!(google::is_block(429, None, SORRY_PAGE));
    assert!(google::is_block(200, None, SORRY_PAGE));
    assert!(google::is_block(403, None, "<a href=\"/sorry/index\">"));
    assert!(!google::is_block(
        302,
        Some("https://example.org/"),
        SORRY_PAGE
    ));
    assert!(!google::is_block(302, None, ""));
    assert!(!google::is_block(429, None, "{}"));
    assert!(!google::is_block(
        200,
        None,
        &google_reply("необычный трафик", "unusual traffic")
    ));
    assert!(!google::is_block(
        503,
        None,
        "<html>Service Unavailable</html>"
    ));
}

#[test]
fn google_sorry_redirect_is_reported_as_a_block_without_retrying_or_falling_back() {
    let (google, google_log) = serve_with_headers(vec![
        (302, SORRY_REDIRECT.into(), "<HTML>302 Moved</HTML>".into()),
        (
            200,
            "Content-Type: application/json\r\n".into(),
            google_reply("Привет", "en"),
        ),
    ]);
    let (memory, memory_log) = serve(vec![(200, "{}".into())]);
    let config = with_services(&[("google", &google), ("mymemory", &memory)], "google");
    let error = provider::translate(&config, "Hello there", None, None, &never())
        .unwrap_err()
        .to_string();
    assert_eq!(error, BLOCK_MESSAGE);
    assert_eq!(
        google_log.lock().unwrap().len(),
        1,
        "a block is not retried"
    );
    // An explicitly chosen Google still tries on Retry, and works once the block is over.
    let result = provider::translate(&config, "Hello", None, None, &never()).unwrap();
    assert_eq!(result.text, "Привет");
    assert_eq!(google_log.lock().unwrap().len(), 2);
    std::thread::sleep(Duration::from_millis(100));
    assert!(memory_log.lock().unwrap().is_empty());
}

#[test]
fn google_block_page_served_directly_is_recognised() {
    let html = "Content-Type: text/html\r\n";
    let (google, _) = serve_with_headers(vec![
        (429, html.into(), SORRY_PAGE.into()),
        (200, html.into(), SORRY_PAGE.into()),
        (200, html.into(), "<html>Something else</html>".into()),
    ]);
    let config = with_services(&[("google", &google)], "google");
    for text in ["First text", "Second text"] {
        let error = provider::translate(&config, text, None, None, &never()).unwrap_err();
        assert_eq!(error.to_string(), BLOCK_MESSAGE);
    }
    let error = provider::translate(&config, "Third text", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(
        error.contains("unexpected or oversized response"),
        "{error}"
    );
}

#[test]
fn automatic_mode_moves_past_a_blocked_google_and_then_leaves_it_alone() {
    let closed = TcpListener::bind("127.0.0.1:0").unwrap();
    let dead = format!("http://{}", closed.local_addr().unwrap());
    drop(closed);
    let (google, google_log) = serve_with_headers(vec![
        (302, SORRY_REDIRECT.into(), String::new()),
        (
            200,
            "Content-Type: application/json\r\n".into(),
            google_reply("x", "en"),
        ),
    ]);
    let (yandex, yandex_log) = serve(vec![
        (200, yandex_reply(&["Привет всем"], "en-ru")),
        (200, yandex_reply(&["Доброе утро"], "en-ru")),
    ]);
    let (memory, memory_log) = serve(vec![(200, "{}".into())]);
    let config = with_services(
        &[
            ("ollama", &dead),
            ("google", &google),
            ("yandex", &yandex),
            ("mymemory", &memory),
        ],
        "auto",
    );
    let resolved = provider::resolve_auto(&config);
    let result = provider::translate(&config, "Hello everyone", None, None, &never()).unwrap();
    assert_eq!(
        (result.provider.as_str(), result.text.as_str()),
        ("yandex", "Привет всем")
    );
    // The status line says which engine translated, and why.
    assert_eq!(
        provider::fallback_notice(&resolved, &result.provider).as_deref(),
        Some("Google Translate is limiting requests from this network — used Yandex Translate.")
    );
    // While the block lasts, Automatic mode goes straight to the next engine.
    let result = provider::translate(&config, "Good morning", None, None, &never()).unwrap();
    assert_eq!(
        (result.provider.as_str(), result.text.as_str()),
        ("yandex", "Доброе утро")
    );
    assert_eq!(google_log.lock().unwrap().len(), 1);
    assert_eq!(yandex_log.lock().unwrap().len(), 2);
    std::thread::sleep(Duration::from_millis(50));
    assert!(memory_log.lock().unwrap().is_empty());
}

#[test]
fn google_answer_in_the_target_language_switches_to_the_fallback() {
    // Local detection guesses English, but Google finds Russian: translate into English.
    let (base, log) = serve(vec![
        (200, google_reply("Привет", "ru")),
        (200, google_reply("Hello", "ru")),
    ]);
    let config = with_services(&[("google", &base)], "google");
    let result = provider::translate(&config, "Privet", None, None, &never()).unwrap();
    assert_eq!(
        (result.text.as_str(), result.target.as_str()),
        ("Hello", "en")
    );
    let requests = log.lock().unwrap();
    assert_eq!(query_value(&requests[1].line, "tl").as_deref(), Some("en"));
}

#[test]
fn a_wrong_local_guess_that_picked_the_fallback_follows_the_service_detection() {
    // Short Italian is guessed as English (the preferred language here), which would send it
    // to the fallback, Spanish. Google reports Italian, so it goes to English after all.
    let (base, log) = serve(vec![
        (200, google_reply("Destacados de hoy", "it")),
        (200, google_reply("Today's highlights", "it")),
    ]);
    let mut config = with_services(&[("google", &base)], "google");
    config.preferred_language = "en".into();
    config.fallback_language = "es".into();
    config.ocr_languages = "eng".into();
    let result = provider::translate(&config, "Oggi in evidenza", None, None, &never()).unwrap();
    assert_eq!(
        (
            result.text.as_str(),
            result.source.as_str(),
            result.target.as_str()
        ),
        ("Today's highlights", "it", "en")
    );
    let requests = log.lock().unwrap();
    assert_eq!(requests.len(), 2);
    assert_eq!(query_value(&requests[1].line, "tl").as_deref(), Some("en"));
}

#[test]
fn mymemory_uses_detected_pairs_and_chunks_cyrillic() {
    let reply = |text: &str| {
        json!({"responseStatus":200,"responseData":{"translatedText":text}}).to_string()
    };
    let (base, log) = serve(vec![
        (200, reply("Save it")),
        (200, reply("Settings")),
        (200, reply("One.")),
        (200, reply("Two.")),
        (200, reply("Three.")),
    ]);
    let config = with_services(&[("mymemory", &base)], "mymemory");
    let save = provider::translate(&config, "Save", None, None, &never()).unwrap();
    assert_eq!((save.source.as_str(), save.target.as_str()), ("en", "ru"));
    let settings = provider::translate(&config, "Настройки", None, None, &never()).unwrap();
    assert_eq!(
        (settings.source.as_str(), settings.target.as_str()),
        ("ru", "en")
    );
    let long = "Это синтетическое предложение. ".repeat(21);
    let result = provider::translate(&config, &long, None, None, &never()).unwrap();
    assert_eq!(result.text, "One. Two. Three.");
    let requests = log.lock().unwrap();
    assert_eq!(
        query_value(&requests[0].line, "langpair").as_deref(),
        Some("en|ru")
    );
    assert_eq!(
        query_value(&requests[1].line, "langpair").as_deref(),
        Some("ru|en")
    );
    for request in &requests[2..] {
        let q = query_value(&request.line, "q").unwrap();
        assert!(
            q.len() <= mymemory::CHUNK_BYTES && !q.is_empty(),
            "{}",
            q.len()
        );
        assert_eq!(
            query_value(&request.line, "langpair").as_deref(),
            Some("ru|en")
        );
        assert!(query_value(&request.line, "de").is_none());
    }
}

#[test]
fn mymemory_sends_optional_email_and_never_sends_auto() {
    let reply = json!({"responseStatus":200,"responseData":{"translatedText":"Bonjour","detectedLanguage":"en"}}).to_string();
    let (base, log) = serve(vec![(200, reply)]);
    let mut config = with_services(&[("mymemory", &base)], "mymemory");
    config.email = "someone@example.org".into();
    let result = provider::translate(&config, "Hi!", Some("auto"), Some("fr"), &never()).unwrap();
    assert_eq!(result.text, "Bonjour");
    let requests = log.lock().unwrap();
    let pair = query_value(&requests[0].line, "langpair").unwrap();
    assert!(!pair.starts_with("auto|"), "{pair}");
    assert_eq!(
        query_value(&requests[0].line, "de").as_deref(),
        Some("someone@example.org")
    );
}

#[test]
fn mymemory_quota_and_same_language_errors_are_distinct() {
    let (base, _) = serve(vec![
        (429, "{}".into()),
        (
            200,
            json!({"responseStatus":"403","responseDetails":"PLEASE SELECT TWO DISTINCT LANGUAGES","responseData":{"translatedText":"PLEASE SELECT TWO DISTINCT LANGUAGES"}}).to_string(),
        ),
        (200, "<html>private-page</html>".into()),
    ]);
    let config = with_services(&[("mymemory", &base)], "mymemory");
    let quota = provider::translate(&config, "Good morning everyone", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(quota.contains("quota"), "{quota}");
    let same = provider::translate(&config, "Good evening everyone", Some("de"), None, &never())
        .unwrap_err()
        .to_string();
    assert!(same.contains("same"), "{same}");
    let html = provider::translate(&config, "Good night everyone", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(html.contains("unexpected"), "{html}");
    assert!(!html.contains("private-page"));
}

#[test]
fn text_without_letters_passes_through_without_a_request() {
    let (base, log) = serve(vec![(200, "{}".into())]);
    let config = with_services(&[("mymemory", &base)], "mymemory");
    let result = provider::translate(&config, " 12345 ", None, None, &never()).unwrap();
    assert_eq!(result.text, "12345");
    std::thread::sleep(Duration::from_millis(50));
    assert!(log.lock().unwrap().is_empty());
}

/// Reliability audit, section B: preferred ru, fallback en, OCR eng+rus+ukr. whatlang alone
/// routed these as tur|ru ("Save" → "Саве"), nld|ru, bg|ru (Russian "translated" into
/// Russian) and bel|ru, and failed on "12345".
#[test]
fn audit_strings_route_to_sensible_mymemory_pairs() {
    let cases = [
        ("Save", "en|ru"),
        ("Hello world", "en|ru"),
        ("OK", "en|ru"),
        ("Настройки", "ru|en"),
        ("Налаштування", "uk|ru"),
    ];
    let reply =
        json!({"responseStatus":200,"responseData":{"translatedText":"Translated"}}).to_string();
    let (base, log) = serve(cases.iter().map(|_| (200, reply.clone())).collect());
    let mut config = with_services(&[("mymemory", &base)], "mymemory");
    config.ocr_languages = "eng+rus+ukr".into();
    for (text, pair) in cases {
        let result = provider::translate(&config, text, None, None, &never()).unwrap();
        let (source, target) = pair.split_once('|').unwrap();
        assert_eq!(
            (result.source.as_str(), result.target.as_str()),
            (source, target),
            "{text}"
        );
        assert_eq!(result.text, "Translated");
        let requests = log.lock().unwrap();
        let sent = requests.last().unwrap();
        assert_eq!(query_value(&sent.line, "q").as_deref(), Some(text));
        assert_eq!(query_value(&sent.line, "langpair").as_deref(), Some(pair));
    }
    // Digits alone pass through unchanged, without a request or an error.
    let digits = provider::translate(&config, "12345", None, None, &never()).unwrap();
    assert_eq!(
        (
            digits.text.as_str(),
            digits.source.as_str(),
            digits.target.as_str()
        ),
        ("12345", "auto", "ru")
    );
    assert_eq!(log.lock().unwrap().len(), cases.len());
}

#[test]
fn deepl_sends_key_header_formality_and_parses_detection() {
    let (base, log) = serve(vec![(
        200,
        json!({"translations":[{"detected_source_language":"EN","text":"Guten Tag"}]}).to_string(),
    )]);
    let config = Config {
        provider: "deepl".into(),
        endpoint: base,
        api_key: "private-key:fx".into(),
        api_key_env: String::new(),
        formality: "prefer_more".into(),
        ..Config::default()
    };
    let result = provider::translate(&config, "Good day", None, Some("de"), &never()).unwrap();
    assert_eq!(
        (result.text.as_str(), result.source.as_str()),
        ("Guten Tag", "en")
    );
    let requests = log.lock().unwrap();
    assert!(requests[0].line.starts_with("POST /v2/translate "));
    assert!(
        requests[0]
            .headers
            .to_lowercase()
            .contains("authorization: deepl-auth-key private-key:fx")
    );
    let body: Value = serde_json::from_slice(&requests[0].body).unwrap();
    assert_eq!(body["text"], json!(["Good day"]));
    assert_eq!(body["target_lang"], "DE");
    assert_eq!(body["formality"], "prefer_more");
    assert!(body.get("source_lang").is_none());
}

#[test]
fn deepl_quota_and_key_errors_are_specific() {
    for (status, expected) in [(456, "quota"), (403, "API key")] {
        let (base, _) = serve(vec![(status, "private-server-body".into())]);
        let config = Config {
            provider: "deepl".into(),
            endpoint: base,
            api_key: "private-key".into(),
            api_key_env: String::new(),
            ..Config::default()
        };
        let error = provider::translate(&config, "Good day", None, Some("de"), &never())
            .unwrap_err()
            .to_string();
        assert!(error.contains(expected), "{status}: {error}");
        assert!(!error.contains("private-"));
    }
    let missing = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        ..Config::default()
    };
    assert!(
        provider::translate(&missing, "Good day", None, Some("de"), &never())
            .unwrap_err()
            .to_string()
            .contains("DeepL API key")
    );
}

#[test]
fn lingva_requests_use_the_configured_instance() {
    let (base, log) = serve(vec![(
        200,
        json!({"translation":"Hallo Welt","info":{"detectedSource":"en"}}).to_string(),
    )]);
    let config = Config {
        provider: "lingva".into(),
        endpoint: format!("{base}/"),
        ..Config::default()
    };
    let result = provider::translate(&config, "Hello/world", None, Some("de"), &never()).unwrap();
    assert_eq!(
        (result.text.as_str(), result.source.as_str()),
        ("Hallo Welt", "en")
    );
    assert!(
        log.lock().unwrap()[0]
            .line
            .starts_with("GET /api/v1/auto/de/Hello%2Fworld ")
    );
}

// ---------- Automatic chain ----------

fn ollama_tags() -> String {
    json!({"models":[{"name":"fixture-model"}]}).to_string()
}

#[test]
fn automatic_mode_with_a_local_model_never_falls_back_online() {
    // Ollama lists a model, then fails the chat request. The text must stay on the device.
    let (ollama, ollama_log) = serve(vec![(200, ollama_tags()), (404, "{}".into())]);
    let (google, google_log) = serve(vec![(200, google_reply("Привет", "en"))]);
    let (yandex, yandex_log) = serve(vec![(200, yandex_reply(&["Привет"], "en-ru"))]);
    let (memory, memory_log) = serve(vec![(200, "{}".into())]);
    let config = with_services(
        &[
            ("ollama", &ollama),
            ("google", &google),
            ("yandex", &yandex),
            ("mymemory", &memory),
        ],
        "auto",
    );
    let resolved = provider::resolve_auto(&config);
    assert_eq!(resolved.provider, "ollama");
    assert_eq!(resolved.model, "fixture-model");
    let error = provider::translate(&resolved, "Hello there", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(error.starts_with("Ollama: "), "{error}");
    assert!(
        error.ends_with(
            "Choose Google, Yandex or MyMemory in Settings → Translation to use an online service."
        ),
        "{error}"
    );
    assert_eq!(ollama_log.lock().unwrap().len(), 2);
    std::thread::sleep(Duration::from_millis(100));
    assert!(google_log.lock().unwrap().is_empty());
    assert!(yandex_log.lock().unwrap().is_empty());
    assert!(memory_log.lock().unwrap().is_empty());
}

#[test]
fn automatic_mode_uses_google_then_yandex_then_mymemory_without_ollama() {
    let closed = TcpListener::bind("127.0.0.1:0").unwrap();
    let dead = format!("http://{}", closed.local_addr().unwrap());
    drop(closed);
    let (google, _) = serve(vec![(429, "{}".into())]);
    // Yandex is unreachable (closed port): Automatic mode moves on to MyMemory.
    let (memory, memory_log) = serve(vec![(
        200,
        json!({"responseStatus":200,"responseData":{"translatedText":"Привет всем"}}).to_string(),
    )]);
    let mut config = with_services(
        &[
            ("ollama", &dead),
            ("google", &google),
            ("yandex", &dead),
            ("mymemory", &memory),
        ],
        "auto",
    );
    // Saved settings of other providers are never forwarded to online fallbacks.
    config.endpoint = "http://127.0.0.1:9".into();
    config.api_key = "private-key".into();
    config.email = "someone@example.org".into();
    let resolved = provider::resolve_auto(&config);
    assert_eq!(resolved.provider, "google");
    let result = provider::translate(&config, "Hello everyone", None, None, &never()).unwrap();
    assert_eq!(result.provider, "mymemory");
    assert_eq!(result.text, "Привет всем");
    // A rate limit without Google's block page is a failure, not a block of the network.
    assert_eq!(
        provider::fallback_notice(&resolved, &result.provider).as_deref(),
        Some("Google Translate could not translate this — used MyMemory.")
    );
    let requests = memory_log.lock().unwrap();
    assert!(!requests[0].line.contains("private-key"));
    assert!(query_value(&requests[0].line, "de").is_none());
}

#[test]
fn automatic_mode_reports_every_failure_when_the_chain_is_exhausted() {
    let closed = TcpListener::bind("127.0.0.1:0").unwrap();
    let dead = format!("http://{}", closed.local_addr().unwrap());
    drop(closed);
    let (google, _) = serve(vec![(429, "{}".into())]);
    let (yandex, _) = serve(vec![(429, "{}".into())]);
    let (memory, _) = serve(vec![(429, "{}".into())]);
    let config = with_services(
        &[
            ("ollama", &dead),
            ("google", &google),
            ("yandex", &yandex),
            ("mymemory", &memory),
        ],
        "auto",
    );
    let error = provider::translate(&config, "Hello everyone", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(
        error.starts_with("Automatic mode could not translate"),
        "{error}"
    );
    assert!(
        error.contains("Google Translate:")
            && error.contains("Yandex Translate:")
            && error.contains("MyMemory:"),
        "{error}"
    );
}

// ---------- Ollama keep-alive and warm-up ----------

fn ollama_config(base: &str, keep_alive: &str) -> Config {
    Config {
        provider: "ollama".into(),
        endpoint: base.into(),
        model: "fixture-model".into(),
        ollama_keep_alive: keep_alive.into(),
        preferred_language: "ru".into(),
        fallback_language: "en".into(),
        ..Config::default()
    }
}

fn body_json(request: &Request) -> Value {
    serde_json::from_slice(&request.body).unwrap()
}

#[test]
fn ollama_keeps_the_model_loaded_and_warm_up_loads_it_only_when_unloaded() {
    let (base, log) = serve(vec![
        (
            200,
            json!({"message":{"content":"Привет"},"done":true,"done_reason":"stop"}).to_string(),
        ),
        (200, json!({"models":[]}).to_string()),
        (
            200,
            json!({"model":"fixture-model","response":"","done":true,"done_reason":"load"})
                .to_string(),
        ),
        (
            200,
            json!({"models":[{"name":"fixture-model:latest","model":"fixture-model:latest"}]})
                .to_string(),
        ),
    ]);
    let config = ollama_config(&base, "2h");
    let result = provider::translate(&config, "Hello", None, None, &never()).unwrap();
    assert_eq!(result.text, "Привет");
    // Unloaded: the warm-up loads the model without a prompt.
    assert!(provider::warm_up(&config).unwrap());
    // Loaded: nothing to do.
    assert!(!provider::warm_up(&config).unwrap());
    let requests = log.lock().unwrap();
    let lines: Vec<_> = requests
        .iter()
        .map(|request| {
            request
                .line
                .split(' ')
                .take(2)
                .collect::<Vec<_>>()
                .join(" ")
        })
        .collect();
    assert_eq!(
        lines,
        [
            "POST /api/chat",
            "GET /api/ps",
            "POST /api/generate",
            "GET /api/ps"
        ]
    );
    assert_eq!(body_json(&requests[0])["keep_alive"], "2h");
    assert_eq!(
        body_json(&requests[2]),
        json!({"model":"fixture-model", "keep_alive":"2h"})
    );
    // Other providers never contact Ollama.
    let mut google = config.clone();
    google.provider = "google".into();
    assert!(!provider::warm_up(&google).unwrap());
}

#[test]
fn until_quit_keeps_the_model_loaded_and_quitting_unloads_it() {
    let loaded = json!({"model":"fixture-model","response":"","done":true}).to_string();
    let (base, log) = serve(vec![
        (200, json!({"models":[]}).to_string()),
        (200, loaded.clone()),
        (200, loaded),
    ]);
    let config = ollama_config(&base, "quit");
    assert_eq!(provider::keep_alive(&config), json!(-1));
    assert_eq!(provider::keep_alive(&Config::default()), json!("30m"));
    assert!(provider::warm_up(&config).unwrap());
    provider::unload_models();
    // Only once: the model is forgotten after unloading.
    provider::unload_models();
    let requests = log.lock().unwrap();
    assert_eq!(requests.len(), 3);
    assert_eq!(body_json(&requests[1])["keep_alive"], -1);
    assert!(requests[2].line.starts_with("POST /api/generate "));
    assert_eq!(
        body_json(&requests[2]),
        json!({"model":"fixture-model", "keep_alive":0})
    );
}

#[test]
fn keep_alive_setting_is_validated_and_defaults_for_old_settings() {
    let mut config = Config::default();
    assert_eq!(config.ollama_keep_alive, "30m");
    for value in provider::KEEP_ALIVE {
        config.ollama_keep_alive = value.into();
        config.validate().unwrap();
    }
    config.ollama_keep_alive = "forever".into();
    assert!(config.validate().is_err());
    let old: Config = serde_json::from_str("{\"provider\":\"ollama\"}").unwrap();
    assert_eq!(old.ollama_keep_alive, "30m");
    assert!(provider::PROVIDERS.contains(&"yandex"));
    assert_eq!(provider::display_name("yandex"), "Yandex Translate");
}

#[test]
fn cancellation_prevents_requests() {
    let (google, google_log) = serve(vec![(200, google_reply("x", "en"))]);
    let config = with_services(&[("google", &google)], "google");
    let cancel = Arc::new(AtomicBool::new(true));
    assert!(provider::translate(&config, "Hello", None, None, &cancel).is_err());
    std::thread::sleep(Duration::from_millis(50));
    assert!(google_log.lock().unwrap().is_empty());
}

#[test]
fn old_settings_load_with_new_provider_fields_defaulted() {
    let config: Config = serde_json::from_value(json!({
        "provider":"mymemory", "endpoint":"http://127.0.0.1:11434",
        "provider_profiles": {"compatible": {"endpoint":"https://x.example/v1"}}
    }))
    .unwrap();
    config.validate().unwrap();
    assert!(config.formality.is_empty() && config.email.is_empty());
    assert!(config.service_endpoints.is_empty() && !config.automatic);
    let saved = serde_json::to_value(&config).unwrap();
    assert!(saved.get("service_endpoints").is_none() && saved.get("automatic").is_none());
    for id in ["google", "deepl", "lingva"] {
        let mut next = config.clone();
        next.provider = id.into();
        next.endpoint.clear();
        next.validate().unwrap();
    }
    let mut invalid = config.clone();
    invalid.formality = "very".into();
    assert!(invalid.validate().is_err());
    invalid = config.clone();
    invalid.email = "not an email".into();
    assert!(invalid.validate().is_err());
}

// ---------- service failures seen in a live audit ----------

#[test]
fn unresponsive_lingva_server_is_named_with_alternatives() {
    for status in [503, 429] {
        let (base, _) = serve(vec![(status, "{}".into()), (status, "{}".into())]);
        let config = Config {
            provider: "lingva".into(),
            endpoint: base,
            ..Config::default()
        };
        let error = provider::translate(&config, "Good morning", None, Some("de"), &never())
            .unwrap_err()
            .to_string();
        assert!(
            error.contains("The Lingva server 127.0.0.1 is not responding."),
            "{status}: {error}"
        );
        assert!(error.contains("Google Translate"), "{error}");
    }
    let refused = lingva::failure("https://lingva.example", ureq::Error::ConnectionFailed);
    assert!(
        refused
            .to_string()
            .starts_with("The Lingva server lingva.example is not responding."),
        "{refused}"
    );
    let blocked = lingva::failure("https://lingva.example", ureq::Error::StatusCode(403));
    assert!(blocked.to_string().contains("bot check"), "{blocked}");
}

fn libretranslate_config(base: &str, key: &str) -> Config {
    Config {
        provider: "libretranslate".into(),
        endpoint: base.into(),
        api_key: key.into(),
        api_key_env: String::new(),
        ..Config::default()
    }
}

#[test]
fn libretranslate_shows_the_server_explanation_for_a_missing_key() {
    // Body as libretranslate.com sent it with HTTP 400 during the audit.
    let (base, log) = serve(vec![(
        400,
        json!({"error":"Visit https://portal.libretranslate.com to get an API key"}).to_string(),
    )]);
    let config = libretranslate_config(&base, "");
    let error = provider::translate(&config, "Good morning", None, Some("de"), &never())
        .unwrap_err()
        .to_string();
    assert!(error.contains("requires an API key"), "{error}");
    assert!(error.contains("portal.libretranslate.com"), "{error}");
    assert!(!error.contains("model"), "{error}");
    assert!(log.lock().unwrap()[0].line.starts_with("POST /translate "));
}

#[test]
fn libretranslate_refusals_are_specific_and_never_echo_the_key() {
    let wrong = libretranslate::refusal(
        403,
        Some(&json!({"error":"Invalid API key: secret-key-123"})),
        "secret-key-123",
    )
    .to_string();
    assert!(wrong.contains("rejected the API key"), "{wrong}");
    assert!(!wrong.contains("secret-key-123"), "{wrong}");
    let language =
        libretranslate::refusal(400, Some(&json!({"error":"zz is not supported"})), "").to_string();
    assert!(
        language.contains("LibreTranslate refused the request: zz is not supported."),
        "{language}"
    );
    let long = libretranslate::refusal(400, Some(&json!({"error":"x".repeat(1000)})), "");
    assert!(long.to_string().len() < 500, "{long}");
    let plain = libretranslate::refusal(429, None, "").to_string();
    assert!(plain.contains("rate limit"), "{plain}");

    let (base, _) = serve(vec![(500, "{}".into()), (500, "{}".into())]);
    let config = libretranslate_config(&base, "");
    let unavailable = provider::translate(&config, "Good morning", None, Some("de"), &never())
        .unwrap_err()
        .to_string();
    assert!(
        unavailable.contains("temporarily unavailable"),
        "{unavailable}"
    );
}

#[test]
fn mymemory_http_429_reports_when_the_quota_resets() {
    // Body as MyMemory sent it with HTTP 429 during the audit.
    let body = r#"{"responseData":{"translatedText":"MYMEMORY WARNING: YOU USED ALL AVAILABLE FREE TRANSLATIONS FOR TODAY. NEXT AVAILABLE IN  24 HOURS 00 MINUTES 00 SECONDS VISIT HTTPS:\/\/MYMEMORY.TRANSLATED.NET\/DOC\/USAGELIMITS.PHP TO TRANSLATE MORE"},"quotaFinished":null,"mtLangSupported":null,"responseDetails":"MYMEMORY WARNING: YOU USED ALL AVAILABLE FREE TRANSLATIONS FOR TODAY. NEXT AVAILABLE IN  24 HOURS 00 MINUTES 00 SECONDS VISIT HTTPS:\/\/MYMEMORY.TRANSLATED.NET\/DOC\/USAGELIMITS.PHP TO TRANSLATE MORE","responseStatus":429,"responderId":null,"exception_code":null,"matches":""}"#;
    let (base, _) = serve(vec![(429, body.into()), (429, "not json".into())]);
    let config = with_services(&[("mymemory", &base)], "mymemory");
    let error = provider::translate(&config, "Good morning", Some("en"), None, &never())
        .unwrap_err()
        .to_string();
    assert!(error.contains("It resets in 24 h 0 min."), "{error}");
    assert!(!error.to_uppercase().contains("MYMEMORY.TRANSLATED.NET"));
    let unreadable = provider::translate(&config, "Good evening", Some("en"), None, &never())
        .unwrap_err()
        .to_string();
    assert!(unreadable.contains("quota"), "{unreadable}");
    assert!(!unreadable.contains("resets"), "{unreadable}");
}

#[test]
fn mymemory_rejects_more_than_the_daily_quota_without_a_request() {
    assert_eq!(mymemory::daily_limit(""), mymemory::MAX_CHARS);
    assert_eq!(
        mymemory::daily_limit("me@example.com"),
        mymemory::MAX_CHARS_WITH_EMAIL
    );
    assert_eq!((mymemory::MAX_CHARS, mymemory::CHUNK_BYTES), (5000, 500));
    let (base, log) = serve(vec![(200, "{}".into())]);
    let config = with_services(&[("mymemory", &base)], "mymemory");
    let text = "Good morning. ".repeat(400);
    let error = provider::translate(&config, &text, Some("en"), None, &never())
        .unwrap_err()
        .to_string();
    assert!(error.contains("5000 characters"), "{error}");
    std::thread::sleep(Duration::from_millis(50));
    assert!(log.lock().unwrap().is_empty());
}

// ---------- Yandex Translate ----------

fn yandex_reply(texts: &[&str], lang: &str) -> String {
    json!({"code":200, "lang":lang, "text":texts}).to_string()
}

/// Every value of `key` in the request line's query, decoded, in order.
fn query_values(line: &str, key: &str) -> Vec<String> {
    let Some(query) = line
        .split(' ')
        .nth(1)
        .and_then(|target| target.split_once('?'))
    else {
        return vec![];
    };
    query
        .1
        .split('&')
        .filter_map(|pair| pair.split_once('='))
        .filter(|(name, _)| *name == key)
        .map(|(_, value)| decode(value))
        .collect()
}

#[test]
fn yandex_escapes_html_and_reads_the_detected_language() {
    assert_eq!(yandex::escape("3 < 5 & 6 > 2"), "3 &lt; 5 &amp; 6 &gt; 2");
    assert_eq!(
        yandex::unescape("3 &lt; 5 &amp; &quot;6&quot; &#39;x&#x27; &gt; 2 &unknown; AT&T"),
        "3 < 5 & \"6\" 'x' > 2 &unknown; AT&T"
    );
    let (texts, detected) = yandex::parse(
        &json!({"code":200,"lang":"ru-en","text":["Hi &amp; bye"]}),
        1,
    )
    .unwrap();
    assert_eq!(texts, ["Hi & bye"]);
    assert_eq!(detected.as_deref(), Some("ru"));
    // A different number of answers than lines sent cannot be matched to the lines.
    assert!(yandex::parse(&json!({"code":200,"text":["a"]}), 2).is_err());
    assert!(yandex::parse(&json!({"code":200,"text":[" "]}), 1).is_err());
    assert_eq!(yandex::code("zh-CN"), "zh");
    assert_eq!(yandex::code("English"), "en");
}

#[test]
fn yandex_block_is_recognised() {
    let captcha = Some("https://translate.yandex.net/showcaptcha?cc=1&retpath=x");
    assert!(yandex::is_block(302, captcha, ""));
    assert!(yandex::is_block(403, None, "{\"code\":403}"));
    assert!(yandex::is_block(429, None, ""));
    assert!(yandex::is_block(200, None, "<html>SmartCaptcha</html>"));
    assert!(yandex::is_block(
        200,
        None,
        "{\"code\":402,\"message\":\"blocked\"}"
    ));
    assert!(!yandex::is_block(302, Some("https://example.org/"), ""));
    assert!(!yandex::is_block(
        200,
        None,
        &yandex_reply(&["captcha"], "en-ru")
    ));
    assert!(!yandex::is_block(
        200,
        None,
        "{\"code\":501,\"message\":\"The specified translation direction is not supported\"}"
    ));
}

#[test]
fn yandex_sends_each_line_as_its_own_text_and_keeps_line_breaks() {
    let (base, log) = serve(vec![(
        200,
        yandex_reply(
            &["Привет &lt;мир&gt; &amp; ты.", "Вторая строка", "Третья"],
            "en-ru",
        ),
    )]);
    let config = with_services(&[("yandex", &base)], "yandex");
    let text = "Hello <world> & you.\n\n  Second line\nThird";
    let result = provider::translate(&config, text, None, None, &never()).unwrap();
    assert_eq!(result.text, "Привет <мир> & ты.\n\n  Вторая строка\nТретья");
    assert_eq!(
        (result.source.as_str(), result.target.as_str()),
        ("en", "ru")
    );
    assert_eq!(result.provider, "yandex");
    let requests = log.lock().unwrap();
    assert_eq!(requests.len(), 1);
    let line = &requests[0].line;
    assert!(line.starts_with("GET /?"), "{line}");
    assert_eq!(
        query_values(line, "text"),
        ["Hello &lt;world&gt; &amp; you.", "Second line", "Third"]
    );
    // Only the target: Yandex detects the source and reports it in `lang`.
    assert_eq!(query_value(line, "lang").as_deref(), Some("ru"));
    assert_eq!(query_value(line, "format").as_deref(), Some("html"));
    assert_eq!(query_value(line, "srv").as_deref(), Some("yabrowser"));
    let id = query_value(line, "id").unwrap();
    let session = id.strip_suffix("-0-0").unwrap();
    assert!(
        session.len() == 32 && session.chars().all(|c| c.is_ascii_hexdigit()),
        "{id}"
    );
}

#[test]
fn yandex_splits_long_text_into_short_requests_with_the_chosen_source() {
    let sentence = "Это предложение для проверки длинного текста. ";
    let text = sentence.repeat(40);
    assert!(text.len() > yandex::CHUNK_BYTES * 2);
    let replies = (0..4)
        .map(|_| (200, yandex_reply(&["Part."], "ru-en")))
        .collect();
    let (base, log) = serve(replies);
    let config = with_services(&[("yandex", &base)], "yandex");
    let result = provider::translate(&config, &text, Some("ru"), Some("en"), &never()).unwrap();
    let requests = log.lock().unwrap();
    assert!((3..=4).contains(&requests.len()), "{}", requests.len());
    assert_eq!(result.text.matches("Part.").count(), requests.len());
    for request in requests.iter() {
        assert_eq!(query_value(&request.line, "lang").as_deref(), Some("ru-en"));
        let sent: usize = query_values(&request.line, "text")
            .iter()
            .map(String::len)
            .sum();
        assert!(sent <= yandex::CHUNK_BYTES, "{sent}");
    }
}

#[test]
fn yandex_captcha_is_reported_as_a_block_without_falling_back() {
    let (base, log) = serve_with_headers(vec![
        (
            302,
            "Location: https://translate.yandex.net/showcaptcha?retpath=x\r\n".into(),
            String::new(),
        ),
        (
            200,
            "Content-Type: application/json\r\n".into(),
            yandex_reply(&["x"], "en-ru"),
        ),
    ]);
    let (memory, memory_log) = serve(vec![(200, "{}".into())]);
    let config = with_services(&[("yandex", &base), ("mymemory", &memory)], "yandex");
    let error = provider::translate(&config, "Hello there", None, None, &never())
        .unwrap_err()
        .to_string();
    assert_eq!(
        error,
        "Yandex Translate is temporarily limiting requests from your network. Try again later, or choose another provider."
    );
    // Chosen explicitly, Yandex is still asked next time, so Retry shows when the block ends.
    let result = provider::translate(&config, "Hello again", None, None, &never()).unwrap();
    assert_eq!(result.text, "x");
    assert_eq!(log.lock().unwrap().len(), 2);
    std::thread::sleep(Duration::from_millis(50));
    assert!(memory_log.lock().unwrap().is_empty());
}

#[test]
fn yandex_refusals_in_the_body_are_specific() {
    let (base, _) = serve(vec![
        (
            200,
            json!({"code":501,"message":"The specified translation direction is not supported"})
                .to_string(),
        ),
        (
            413,
            json!({"code":413,"message":"The text size exceeds the maximum"}).to_string(),
        ),
    ]);
    let config = with_services(&[("yandex", &base)], "yandex");
    let error = provider::translate(&config, "Hello there", None, Some("xx"), &never())
        .unwrap_err()
        .to_string();
    assert!(
        error.contains("does not support this language pair"),
        "{error}"
    );
    let error = provider::translate(&config, "Hello world", None, None, &never())
        .unwrap_err()
        .to_string();
    assert!(
        error.contains("Yandex Translate rejected the request size"),
        "{error}"
    );
    assert!(!error.contains("exceeds the maximum"), "{error}");
}
