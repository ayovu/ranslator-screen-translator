use ranslator::{
    config::Config,
    network::NetworkConfig,
    provider::http,
    updates::{
        self, CHECK_INTERVAL_SECS, Version, cached_status, check_updates_at, detect_install_kind,
        is_allowed_release_url, plain_text_notes, preview_at, skip_version,
    },
};
use serde_json::json;
use std::{
    io::{Read, Write},
    net::TcpListener,
    path::Path,
    sync::{
        Arc, Mutex,
        atomic::{AtomicUsize, Ordering},
    },
    thread,
    time::Duration,
};
use tempfile::tempdir;

#[derive(Clone)]
struct MockReply {
    status: &'static str,
    headers: Vec<(String, String)>,
    body: Vec<u8>,
}

struct MockServer {
    addr: String,
    hits: Arc<AtomicUsize>,
    requests: Arc<Mutex<Vec<String>>>,
    replies: Arc<Mutex<Vec<MockReply>>>,
}

impl MockServer {
    fn start(replies: Vec<MockReply>) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = format!("http://{}", listener.local_addr().unwrap());
        let hits = Arc::new(AtomicUsize::new(0));
        let requests = Arc::new(Mutex::new(Vec::new()));
        let queue = Arc::new(Mutex::new(replies));

        let hits_c = hits.clone();
        let reqs_c = requests.clone();
        let queue_c = queue.clone();
        thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { break };
                let _ = stream.set_read_timeout(Some(Duration::from_secs(3)));
                let mut data = Vec::new();
                let mut buf = [0u8; 4096];
                while !data.windows(4).any(|w| w == b"\r\n\r\n") {
                    let n = stream.read(&mut buf).unwrap_or(0);
                    if n == 0 {
                        break;
                    }
                    data.extend_from_slice(&buf[..n]);
                }
                if data.is_empty() {
                    continue;
                }
                let raw = String::from_utf8_lossy(&data).to_string();
                hits_c.fetch_add(1, Ordering::SeqCst);
                reqs_c.lock().unwrap().push(raw);

                let reply = {
                    let mut q = queue_c.lock().unwrap();
                    if q.len() > 1 {
                        q.remove(0)
                    } else if q.len() == 1 {
                        q[0].clone()
                    } else {
                        MockReply {
                            status: "500 Internal Server Error",
                            headers: vec![],
                            body: b"empty".to_vec(),
                        }
                    }
                };
                let mut head = format!(
                    "HTTP/1.1 {}\r\nContent-Length: {}\r\nConnection: close\r\n",
                    reply.status,
                    reply.body.len()
                );
                for (k, v) in reply.headers {
                    head.push_str(&format!("{k}: {v}\r\n"));
                }
                head.push_str("\r\n");
                let _ = stream.write_all(head.as_bytes());
                let _ = stream.write_all(&reply.body);
                let _ = stream.flush();
            }
        });

        Self {
            addr,
            hits,
            requests,
            replies: queue,
        }
    }

    fn set_replies(&self, replies: Vec<MockReply>) {
        *self.replies.lock().unwrap() = replies;
    }
}

fn json_reply(body: serde_json::Value, etag: Option<&str>) -> MockReply {
    let mut headers = vec![("Content-Type".into(), "application/json".into())];
    if let Some(tag) = etag {
        headers.push(("ETag".into(), tag.into()));
    }
    MockReply {
        status: "200 OK",
        headers,
        body: body.to_string().into_bytes(),
    }
}

#[test]
fn semver_ordering_and_release_channels() {
    let v_b1 = Version::parse("v0.3.0-beta.1").unwrap();
    let v_b2 = Version::parse("0.3.0-beta.2").unwrap();
    let v_b10 = Version::parse("0.3.0-beta.10").unwrap();
    let v_rc1 = Version::parse("0.3.0-rc.1").unwrap();
    let v_30 = Version::parse("0.3.0").unwrap();
    let v_31 = Version::parse("0.3.1").unwrap();
    assert!(v_b1 < v_b2);
    assert!(v_b2 < v_b10);
    assert!(v_b10 < v_rc1);
    assert!(v_rc1 < v_30);
    assert!(v_30 < v_31);
    assert!(v_b1.is_prerelease());
    assert!(!v_30.is_prerelease());

    let releases = json!([
        {
            "tag_name": "v0.4.0-beta.1",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.4.0-beta.1",
            "body": "Beta release",
            "draft": false,
            "prerelease": true
        },
        {
            "tag_name": "v0.5.0",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.5.0",
            "body": "Draft release",
            "draft": true,
            "prerelease": false
        },
        {
            "tag_name": "v0.3.1",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1",
            "body": "Stable patch",
            "draft": false,
            "prerelease": false
        },
        {
            "tag_name": "v0.2.9",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.2.9",
            "body": "Old release",
            "draft": false,
            "prerelease": false
        }
    ]);
    let server = MockServer::start(vec![json_reply(releases, Some("\"v1\""))]);
    let dir = tempdir().unwrap();

    // Stable user on 0.3.0 ignores prerelease 0.4.0-beta.1 and draft 0.5.0, sees 0.3.1.
    let stable = check_updates_at(
        &server.addr,
        "0.3.0",
        &dir.path().join("s1.json"),
        10_000,
        true,
    )
    .unwrap();
    assert_eq!(stable.state, "available");
    assert_eq!(stable.latest, "0.3.1");

    // Stable user already on 0.3.1 sees no update (ignores beta 0.4.0-beta.1 and older 0.2.9).
    let up_to_date = check_updates_at(
        &server.addr,
        "0.3.1",
        &dir.path().join("s2.json"),
        10_000,
        true,
    )
    .unwrap();
    assert_eq!(up_to_date.state, "up_to_date");

    // Beta user on 0.3.0-beta.1 sees 0.4.0-beta.1 (highest eligible across prereleases + stable).
    let beta = check_updates_at(
        &server.addr,
        "0.3.0-beta.1",
        &dir.path().join("s3.json"),
        10_000,
        true,
    )
    .unwrap();
    assert_eq!(beta.state, "available");
    assert_eq!(beta.latest, "0.4.0-beta.1");
}

#[test]
fn etag_if_none_match_and_304_preserve_cached_release() {
    let releases = json!([{
        "tag_name": "v0.3.1",
        "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1",
        "body": "Proxy support added.",
        "draft": false,
        "prerelease": false
    }]);
    let server = MockServer::start(vec![
        json_reply(releases, Some("W/\"abc123\"")),
        MockReply {
            status: "304 Not Modified",
            headers: vec![],
            body: vec![],
        },
    ]);
    let dir = tempdir().unwrap();
    let state_file = dir.path().join("updates.json");

    let first = check_updates_at(&server.addr, "0.3.0-beta.1", &state_file, 1_000, false).unwrap();
    assert_eq!(first.state, "available");
    assert_eq!(first.latest, "0.3.1");

    // Advance past 24 hours: second request sends If-None-Match and handles 304.
    let second = check_updates_at(
        &server.addr,
        "0.3.0-beta.1",
        &state_file,
        1_000 + CHECK_INTERVAL_SECS + 10,
        false,
    )
    .unwrap();
    assert_eq!(second.state, "available");
    assert_eq!(second.latest, "0.3.1");
    assert_eq!(second.notes, "Proxy support added.");

    let reqs = server.requests.lock().unwrap();
    assert_eq!(reqs.len(), 2);
    assert!(
        reqs[1]
            .to_ascii_lowercase()
            .contains("if-none-match: w/\"abc123\""),
        "expected If-None-Match header, got: {}",
        reqs[1]
    );
    assert!(
        reqs[0]
            .to_ascii_lowercase()
            .contains("user-agent: ranslator/0.3.0-beta.1"),
        "expected User-Agent header, got: {}",
        reqs[0]
    );
}

#[test]
fn throttle_24h_and_skip_version_persist_across_restarts() {
    let r31 = json!([{
        "tag_name": "v0.3.1",
        "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1",
        "body": "Release 0.3.1",
        "draft": false,
        "prerelease": false
    }]);
    let server = MockServer::start(vec![json_reply(r31, Some("\"t1\""))]);
    let dir = tempdir().unwrap();
    let state_file = dir.path().join("updates.json");

    let first = check_updates_at(&server.addr, "0.3.0", &state_file, 50_000, false).unwrap();
    assert_eq!(first.state, "available");
    assert_eq!(server.hits.load(Ordering::SeqCst), 1);

    // Within 24h: automatic check makes ZERO HTTP requests and returns cached update.
    let within =
        check_updates_at(&server.addr, "0.3.0", &state_file, 50_000 + 3600, false).unwrap();
    assert_eq!(within.state, "available");
    assert_eq!(within.latest, "0.3.1");
    assert_eq!(server.hits.load(Ordering::SeqCst), 1);

    // Skip 0.3.1: suppressed immediately and across restarts.
    let skipped = skip_version(&state_file, "0.3.0", "0.3.1");
    assert_eq!(skipped.state, "up_to_date");
    let restarted = cached_status("0.3.0", &state_file);
    assert_eq!(restarted.state, "up_to_date");

    // When 0.3.2 is published later, skipping 0.3.1 does NOT suppress 0.3.2.
    let r32 = json!([{
        "tag_name": "v0.3.2",
        "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.2",
        "body": "Release 0.3.2",
        "draft": false,
        "prerelease": false
    }]);
    server.set_replies(vec![json_reply(r32, Some("\"t2\""))]);
    let newer = check_updates_at(
        &server.addr,
        "0.3.0",
        &state_file,
        50_000 + CHECK_INTERVAL_SECS + 5,
        false,
    )
    .unwrap();
    assert_eq!(newer.state, "available");
    assert_eq!(newer.latest, "0.3.2");
}

#[test]
fn errors_are_silent_automatically_and_reported_manually() {
    let dir = tempdir().unwrap();
    let cases = vec![
        MockReply {
            status: "403 Forbidden",
            headers: vec![],
            body: b"rate limit".to_vec(),
        },
        MockReply {
            status: "404 Not Found",
            headers: vec![],
            body: b"not found".to_vec(),
        },
        MockReply {
            status: "500 Internal Server Error",
            headers: vec![],
            body: b"oops".to_vec(),
        },
        MockReply {
            status: "200 OK",
            headers: vec![("Content-Type".into(), "application/json".into())],
            body: b"{not valid json".to_vec(),
        },
        MockReply {
            status: "200 OK",
            headers: vec![("Content-Type".into(), "application/json".into())],
            body: vec![b'x'; 600 * 1024], // exceeds 512 KiB limit
        },
    ];
    for (idx, reply) in cases.into_iter().enumerate() {
        let server = MockServer::start(vec![reply]);
        let state_file = dir.path().join(format!("err_{idx}.json"));
        // Automatic check: completely silent (None).
        let auto = check_updates_at(&server.addr, "0.3.0", &state_file, 10_000, false);
        assert!(
            auto.is_none(),
            "case {idx} should stay silent automatically"
        );
        // Manual check: reports clean error.
        let manual = check_updates_at(&server.addr, "0.3.0", &state_file, 10_000, true).unwrap();
        assert_eq!(
            manual.state, "error",
            "case {idx} should report error manually"
        );
        assert!(!manual.error.is_empty());
    }
    // Unreachable port: silent automatically, error manually.
    let dead = check_updates_at(
        "http://127.0.0.1:9/releases",
        "0.3.0",
        &dir.path().join("dead.json"),
        10_000,
        false,
    );
    assert!(dead.is_none());
    let dead_manual = check_updates_at(
        "http://127.0.0.1:9/releases",
        "0.3.0",
        &dir.path().join("dead.json"),
        10_000,
        true,
    )
    .unwrap();
    assert_eq!(dead_manual.state, "error");
}

#[test]
fn foreign_release_urls_are_rejected_and_notes_are_plain_text() {
    assert!(is_allowed_release_url(
        "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1"
    ));
    assert!(!is_allowed_release_url(
        "https://evil.example/ayovu/ranslator-screen-translator/releases/tag/v0.3.1"
    ));
    assert!(!is_allowed_release_url(
        "https://github.com/other/repo/releases/tag/v0.3.1"
    ));
    assert!(!is_allowed_release_url(
        "https://github.com/ayovu/ranslator-screen-translator/releases/../../other"
    ));
    assert!(!is_allowed_release_url("javascript:alert(1)"));

    let releases = json!([
        {
            "tag_name": "v9.9.9",
            "html_url": "https://evil.example/releases/v9.9.9",
            "body": "Malicious release",
            "draft": false,
            "prerelease": false
        },
        {
            "tag_name": "v0.3.1",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1",
            "body": "## Highlights\n<script>alert(1)</script><b>Proxy</b> support &amp; [docs](https://evil.example/x) and ![img](https://evil.example/a.png)\n\n\n`code` **bold**",
            "draft": false,
            "prerelease": false
        }
    ]);
    let server = MockServer::start(vec![json_reply(releases, None)]);
    let dir = tempdir().unwrap();
    let res = check_updates_at(
        &server.addr,
        "0.3.0",
        &dir.path().join("u.json"),
        1_000,
        true,
    )
    .unwrap();
    // v9.9.9 with foreign URL was rejected; v0.3.1 with valid GitHub URL was picked.
    assert_eq!(res.state, "available");
    assert_eq!(res.latest, "0.3.1");
    assert!(!res.notes.contains("<script>"));
    assert!(!res.notes.contains("<b>"));
    assert!(!res.notes.contains("https://evil.example"));
    assert!(res.notes.contains("Highlights"));
    assert!(res.notes.contains("Proxy support & docs and img"));
    assert!(res.notes.contains("code bold"));

    // Very long notes are truncated cleanly.
    let huge = "a".repeat(5_000);
    let cleaned = plain_text_notes(&huge);
    assert!(cleaned.chars().count() <= 2_000);
    assert!(cleaned.ends_with('…'));
}

#[test]
fn update_check_routes_through_configured_proxy() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let proxy_addr = listener.local_addr().unwrap();
    let seen = Arc::new(Mutex::new(String::new()));
    let seen_c = seen.clone();
    let body = json!([{
        "tag_name": "v0.3.1",
        "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1",
        "body": "Via proxy",
        "draft": false,
        "prerelease": false
    }])
    .to_string();

    thread::spawn(move || {
        if let Ok((mut stream, _)) = listener.accept() {
            let mut data = Vec::new();
            let mut buf = [0u8; 4096];
            while !data.windows(4).any(|w| w == b"\r\n\r\n") {
                let n = stream.read(&mut buf).unwrap_or(0);
                if n == 0 {
                    break;
                }
                data.extend_from_slice(&buf[..n]);
            }
            let req = String::from_utf8_lossy(&data).to_string();
            *seen_c.lock().unwrap() = req.clone();
            if req.starts_with("CONNECT ") {
                let _ = stream.write_all(b"HTTP/1.1 200 Connection Established\r\n\r\n");
                let _ = stream.flush();
                let mut inner = Vec::new();
                while !inner.windows(4).any(|w| w == b"\r\n\r\n") {
                    let n = stream.read(&mut buf).unwrap_or(0);
                    if n == 0 {
                        break;
                    }
                    inner.extend_from_slice(&buf[..n]);
                }
            }
            let resp = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(resp.as_bytes());
            let _ = stream.flush();
        }
    });

    let net = NetworkConfig {
        proxy_mode: "manual".into(),
        proxy_url: format!("http://{proxy_addr}"),
        ..NetworkConfig::default()
    };
    http::configure(&net);

    let dir = tempdir().unwrap();
    // Unresolvable host proves request MUST have traversed the mock HTTP proxy.
    let res = check_updates_at(
        "http://updates.invalid/releases",
        "0.3.0",
        &dir.path().join("proxy.json"),
        1_000,
        true,
    )
    .unwrap();

    // Reset global HTTP state before asserting so other tests stay clean.
    http::configure(&NetworkConfig {
        proxy_mode: "none".into(),
        ..NetworkConfig::default()
    });

    let captured = seen.lock().unwrap().clone();
    assert!(
        captured.contains("updates.invalid"),
        "expected request to go via proxy, got: {captured}"
    );
    assert_eq!(res.state, "available");
    assert_eq!(res.latest, "0.3.1");
    assert_eq!(res.notes, "Via proxy");
}

#[test]
fn config_default_and_install_kind_detection() {
    assert!(Config::default().check_updates);
    assert_eq!(detect_install_kind(true, false, None), "flatpak");
    assert_eq!(detect_install_kind(false, true, None), "appimage");
    assert_eq!(
        detect_install_kind(false, false, Some(Path::new("/usr/bin/ranslator"))),
        "package_manager"
    );
    assert_eq!(
        detect_install_kind(false, false, Some(Path::new("/opt/ranslator"))),
        "package_manager"
    );
    assert_eq!(
        detect_install_kind(false, false, Some(Path::new("/home/user/ranslator"))),
        "portable"
    );
    assert_eq!(
        updates::ALLOWED_RELEASE_URL_PREFIX,
        "https://github.com/ayovu/ranslator-screen-translator/releases/"
    );
}

// GitHub release notes are Markdown: the window shows tables one row per line, list items as
// bullets, and no fences or rules; the leading title repeats the release name it already shows.
#[test]
fn release_notes_read_as_text_with_tables_and_lists() {
    let notes = plain_text_notes(
        "# Ranslator 0.3.0-beta.3 (beta)\n\nFixes **Search** in the AppImage.\n\n\
         ## Where it was tested\n\n| Platform | Status |\n| --- | :---: |\n\
         | **Arch Linux**, KDE | Tested here |\n| macOS | Not launched |\n\n---\n\n\
         ### Changes\n- First item\n  - Nested item\n* Star item\n\n```sh\n./Ranslator.AppImage\n```\n\
         > Quoted line",
    );
    assert_eq!(
        notes,
        "Fixes Search in the AppImage.\n\nWhere it was tested\n\n\
         Arch Linux, KDE — Tested here\nmacOS — Not launched\n\nChanges\n• First item\n    \
         • Nested item\n• Star item\n\n./Ranslator.AppImage\nQuoted line"
    );
    // A heading that is not the first line stays.
    assert_eq!(plain_text_notes("Intro\n# Title"), "Intro\nTitle");
    // Cleaning again changes nothing, so saved notes can be cleaned when they are read.
    assert_eq!(plain_text_notes(&notes), notes);
}

// Notes saved by 0.3.0-beta.3 and earlier kept table rows: they read as lines when shown.
#[test]
fn notes_saved_by_earlier_versions_are_cleaned_when_shown() {
    let dir = tempdir().unwrap();
    let state_file = dir.path().join("updates.json");
    std::fs::write(
        &state_file,
        json!({
            "last_checked_unix": 1_000,
            "latest_version": "0.3.0-beta.4",
            "latest_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.0-beta.4",
            "latest_notes": "Where it was tested\n\n| Platform | Status |\n| --- | --- |\n| Arch | Tested |"
        })
        .to_string(),
    )
    .unwrap();
    let status = cached_status("0.3.0-beta.3", &state_file);
    assert_eq!(status.state, "available");
    assert_eq!(status.notes, "Where it was tested\n\nArch — Tested");
}

// ranslator --update-preview: the latest release for this channel, even when it is the running
// version, with no saved state involved; offline, sample notes for the running version.
#[test]
fn update_preview_offers_the_latest_release_whatever_version_runs() {
    let releases = json!([
        {
            "tag_name": "v0.3.0-beta.3",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.0-beta.3",
            "body": "# Ranslator 0.3.0-beta.3\n\n| Platform | Status |\n| --- | --- |\n| Arch | Tested |",
            "draft": false,
            "prerelease": true
        },
        {
            "tag_name": "v0.2.0",
            "html_url": "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.2.0",
            "body": "Stable",
            "draft": false,
            "prerelease": false
        }
    ]);
    let server = MockServer::start(vec![json_reply(releases, Some("\"p1\""))]);
    let beta = preview_at(Some(&server.addr), "0.3.0-beta.3");
    assert_eq!(beta.state, "available");
    assert_eq!(
        (beta.current.as_str(), beta.latest.as_str()),
        ("0.3.0-beta.3", "0.3.0-beta.3")
    );
    assert_eq!(
        beta.url,
        "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.0-beta.3"
    );
    assert_eq!(beta.notes, "Arch — Tested");
    // No ETag of a check is sent, so the preview always gets the list.
    assert!(
        !server.requests.lock().unwrap()[0]
            .to_ascii_lowercase()
            .contains("if-none-match")
    );
    let message = beta.to_preview_message();
    assert_eq!(message["type"], "update_status");
    assert_eq!(message["preview"], true);
    assert!(beta.to_message().get("preview").is_none());
    // A stable build is shown the latest stable release.
    assert_eq!(preview_at(Some(&server.addr), "0.2.0").latest, "0.2.0");

    // Offline: sample notes for the running version, on its own release page.
    let offline = preview_at(None, "0.3.0-beta.3");
    assert_eq!(offline.state, "available");
    assert_eq!(offline.latest, "0.3.0-beta.3");
    assert!(is_allowed_release_url(&offline.url));
    assert!(
        offline
            .notes
            .starts_with("This is a preview of the update window")
    );
    assert!(
        offline
            .notes
            .contains("• Search screen area shows results inside Ranslator.")
    );
    assert!(
        offline
            .notes
            .contains("Arch Linux, KDE Plasma, Wayland — Tested")
    );
    // An unreachable server ends the same way.
    let unreachable = preview_at(Some("http://127.0.0.1:9"), "0.3.0-beta.3");
    assert_eq!(unreachable.notes, offline.notes);
}
