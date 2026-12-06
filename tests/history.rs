//! Translation history on disk, through the same entry points the application uses. This file
//! holds a single test because it points XDG_DATA_HOME at a temporary directory for the process.
use ranslator::{
    config::Config,
    history::{self, Entry, MAX_FILE_BYTES, MAX_TEXT_BYTES, Options, Store},
    provider::Translation,
};
use serde_json::{Value, json};
use std::sync::{Arc, Mutex};

fn translation(text: &str) -> Translation {
    Translation {
        text: text.into(),
        source: "en".into(),
        target: "ru".into(),
        provider: "test".into(),
    }
}
fn entry(origin: &str, source: &str, result: &str) -> Entry {
    Entry::new(origin, source, ("auto", "ru"), &translation(result))
}
fn wait_for(messages: &Mutex<Vec<Value>>, count: usize) -> Vec<Value> {
    for _ in 0..200 {
        let current = messages.lock().unwrap().clone();
        if current.len() >= count {
            return current;
        }
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
    panic!("History did not answer");
}

#[test]
fn history_appends_dedupes_caps_respects_privacy_and_clears() {
    let data = tempfile::tempdir().unwrap();
    // SAFETY: this test binary runs one test, so no other thread reads the environment.
    unsafe { std::env::set_var("XDG_DATA_HOME", data.path()) };
    let path = history::default_path();
    assert_eq!(path, data.path().join("ranslator/history.jsonl"));

    // Store: append, consecutive duplicates, owner-only permissions.
    let store = Store::new(&path);
    let options = Options::default();
    assert!(
        store
            .record(&options, entry("selection", "Hello", "Привет"))
            .unwrap()
    );
    assert!(
        !store
            .record(&options, entry("selection", "Hello", "Привет"))
            .unwrap()
    );
    assert!(
        store
            .record(&options, entry("snapshot", "World", "Мир"))
            .unwrap()
    );
    assert!(
        store
            .record(&options, entry("selection", "Hello", "Привет"))
            .unwrap()
    );
    let (items, total) = store.list("", false, 50).unwrap();
    assert_eq!(total, 3);
    assert_eq!(items[0].source_text, "Hello"); // Newest first.
    assert_eq!(items[1].origin, "snapshot");
    assert_eq!(items[0].requested_target, "ru");
    assert_eq!(std::fs::read_to_string(&path).unwrap().lines().count(), 3);
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = std::fs::metadata(&path).unwrap().permissions().mode();
        assert_eq!(mode & 0o777, 0o600);
    }

    // Search matches either text, case-insensitively.
    assert_eq!(store.list("мир", false, 50).unwrap().0.len(), 1);
    assert_eq!(store.list("HELLO", false, 50).unwrap().0.len(), 2);
    assert!(store.list("absent", false, 50).unwrap().0.is_empty());

    // Disabled history records nothing.
    let off = Options {
        enabled: false,
        ..Options::default()
    };
    assert!(
        !store
            .record(&off, entry("window", "Private", "Личное"))
            .unwrap()
    );
    assert!(store.list("Private", false, 50).unwrap().0.is_empty());

    // Starred entries survive the cap; the oldest unstarred ones go first.
    let world = store.list("World", false, 1).unwrap().0[0].id.clone();
    assert!(store.pin(&world, true).unwrap());
    let small = Options {
        enabled: true,
        max_entries: 10,
        ..Options::default()
    };
    for index in 0..25 {
        let text = format!("Sentence number {index}");
        assert!(
            store
                .record(&small, entry("selection", &text, &text))
                .unwrap()
        );
    }
    let (items, total) = store.list("", false, 100).unwrap();
    assert_eq!(total, 10);
    assert_eq!(items[0].source_text, "Sentence number 24");
    assert!(items.iter().any(|e| e.id == world && e.pinned));
    assert_eq!(store.list("", true, 100).unwrap().0.len(), 1);
    assert!(!items.iter().any(|e| e.source_text == "Hello"));

    // Delete and unstar by id; unknown ids change nothing.
    assert!(store.delete(&items[0].id).unwrap());
    assert!(!store.delete("missing").unwrap());
    assert!(store.pin(&world, false).unwrap());
    assert_eq!(store.list("", false, 100).unwrap().1, 9);

    // Very long text is stored truncated and the file stays under its size cap.
    let long = "word ".repeat(MAX_TEXT_BYTES);
    for index in 0..150 {
        let text = format!("{index} {long}");
        store
            .record(&Options::default(), entry("selection", &text, &text))
            .unwrap();
    }
    let (items, _) = store.list("", false, 1).unwrap();
    assert!(items[0].truncated);
    assert!(items[0].source_text.len() <= MAX_TEXT_BYTES);
    assert!(std::fs::metadata(&path).unwrap().len() as usize <= MAX_FILE_BYTES);

    // Damaged lines are skipped rather than losing the whole history.
    std::fs::write(
        &path,
        b"not json\n{\"id\":\"a\",\"source_text\":\"x\",\"text\":\"y\"}\n",
    )
    .unwrap();
    assert_eq!(store.list("", false, 10).unwrap().1, 1);

    store.clear().unwrap();
    assert!(!path.exists());
    assert_eq!(store.list("", false, 10).unwrap().1, 0);
    store.clear().unwrap(); // Clearing an empty history is not an error.

    // The application path: nothing is written until the store is activated, then only while
    // history is enabled, and the native messages answer through the emitter.
    let config = Config::default();
    history::record(
        &config,
        "window",
        "Before",
        ("auto", "auto"),
        &translation("До"),
    );
    assert!(!path.exists());
    let messages = Arc::new(Mutex::new(Vec::<Value>::new()));
    let sink = messages.clone();
    history::activate(
        path.clone(),
        Arc::new(move |value| sink.lock().unwrap().push(value)),
    );
    let mut disabled = Config::default();
    disabled.history.enabled = false;
    history::record(
        &disabled,
        "window",
        "Secret",
        ("auto", "auto"),
        &translation("Тайна"),
    );
    assert!(!path.exists());
    history::record(
        &config,
        "window",
        "After",
        ("auto", "auto"),
        &translation("После"),
    );
    assert_eq!(wait_for(&messages, 1)[0]["type"], "history_changed");
    history::handle(
        &config,
        &json!({"type":"history_list", "query":"aft", "limit":5}),
    );
    let reply = wait_for(&messages, 2)[1].clone();
    assert_eq!(reply["type"], "history_items");
    assert_eq!(reply["query"], "aft");
    assert_eq!(reply["enabled"], true);
    assert_eq!(reply["total"], 1);
    assert_eq!(reply["items"][0]["text"], "После");
    let id = reply["items"][0]["id"].as_str().unwrap().to_string();
    history::handle(
        &config,
        &json!({"type":"history_pin", "id":id, "pinned":true}),
    );
    assert_eq!(wait_for(&messages, 3)[2]["type"], "history_changed");
    assert!(store.list("", true, 5).unwrap().0[0].pinned);
    history::handle(&config, &json!({"type":"history_delete", "id":id}));
    wait_for(&messages, 4);
    assert_eq!(store.list("", false, 5).unwrap().1, 0);
    history::record(
        &config,
        "window",
        "Again",
        ("auto", "auto"),
        &translation("Снова"),
    );
    wait_for(&messages, 5);

    // Image searches from Search area: the native side's picture moves into the history, with
    // the results URL only where another session can open it.
    let temporary = tempfile::tempdir().unwrap();
    let png = b"\x89PNG\r\n\x1a\nsynthetic flag";
    let picture = temporary.path().join("visual-search-history-1.png");
    std::fs::write(&picture, png).unwrap();
    let bing = "https://www.bing.com/images/search?view=detailV2&insightsToken=bcid_X";
    history::handle(
        &config,
        &json!({"type":"history_search", "engine":"bing", "url":bing,
            "path":picture.to_str().unwrap()}),
    );
    assert_eq!(wait_for(&messages, 6)[5]["type"], "history_changed");
    assert!(!picture.exists());
    // History off: the picture is deleted and nothing is kept.
    let private = temporary.path().join("visual-search-history-2.png");
    std::fs::write(&private, png).unwrap();
    history::handle(
        &disabled,
        &json!({"type":"history_search", "engine":"google", "path":private.to_str().unwrap()}),
    );
    for _ in 0..200 {
        if !private.exists() {
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
    assert!(!private.exists());
    history::handle(
        &config,
        &json!({"type":"history_list", "kind":"searches", "query":"", "limit":10}),
    );
    let reply = wait_for(&messages, 7)[6].clone();
    assert_eq!(reply["kind"], "searches");
    assert_eq!(reply["total"], 1);
    assert_eq!(reply["items"][0]["engine"], "bing");
    assert_eq!(reply["items"][0]["url"], bing);
    let image = std::path::PathBuf::from(reply["items"][0]["image"].as_str().unwrap());
    assert_eq!(std::fs::read(&image).unwrap(), png);
    assert!(image.starts_with(data.path().join("ranslator/searches")));
    // Translations and searches are listed apart.
    history::handle(
        &config,
        &json!({"type":"history_list", "query":"", "limit":10}),
    );
    let reply = wait_for(&messages, 8)[7].clone();
    assert_eq!(reply["total"], 1);
    assert_eq!(reply["items"][0]["text"], "Снова");

    // Clearing history deletes both, with every stored picture.
    history::handle(&config, &json!({"type":"history_clear"}));
    assert_eq!(wait_for(&messages, 9)[8]["type"], "history_changed");
    assert!(!path.exists());
    assert!(!image.exists());
    assert!(!data.path().join("ranslator/searches").exists());
}
