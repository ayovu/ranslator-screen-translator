use ranslator::{
    config::Config,
    modes::visual_search,
    network::{
        NetworkConfig, NoProxyList, ParsedProxy, ProxyScheme, ResolvedProxy, SystemProxyResult,
        parse_gnome_proxy, parse_kioslaverc, parse_proxy_url, resolve_system_proxy_with,
        system_proxy_from_env,
    },
    provider::{self, http},
    secrets::{
        MemoryBackend, PROXY_PASSWORD_ACCOUNT, SaveOutcome, SecretStorage, SecretStore,
        SecretUpdate, apply_and_save,
    },
};
use std::{
    collections::BTreeMap,
    fs,
    io::{Read, Write},
    net::{TcpListener, TcpStream},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicUsize, Ordering},
    },
    thread,
    time::Duration,
};
use zeroize::Zeroizing;

static HTTP_LOCK: Mutex<()> = Mutex::new(());

fn read_http_head(stream: &mut TcpStream) -> String {
    stream
        .set_read_timeout(Some(Duration::from_secs(5)))
        .unwrap();
    let mut buf = Vec::new();
    let mut chunk = [0u8; 1024];
    while !buf.windows(4).any(|w| w == b"\r\n\r\n") {
        match stream.read(&mut chunk) {
            Ok(0) | Err(_) => break,
            Ok(n) => buf.extend_from_slice(&chunk[..n]),
        }
    }
    String::from_utf8_lossy(&buf).into_owned()
}

/// Spawns a local CONNECT proxy that captures every CONNECT request and serves `response_body`
/// directly inside the tunnel as an HTTP 200 JSON response (so `upstream.invalid` works without
/// real DNS or TLS).
fn spawn_connect_proxy(
    status_line: &'static str,
    inner_response: Option<&'static str>,
) -> (u16, Arc<Mutex<Vec<String>>>, Arc<AtomicUsize>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let requests = Arc::new(Mutex::new(Vec::new()));
    let count = Arc::new(AtomicUsize::new(0));
    let reqs_bg = requests.clone();
    let count_bg = count.clone();
    thread::spawn(move || {
        listener.set_nonblocking(false).unwrap();
        // Serve up to 8 connections for the test.
        for _ in 0..8 {
            let Ok((mut stream, _)) = listener.accept() else {
                break;
            };
            count_bg.fetch_add(1, Ordering::SeqCst);
            let head = read_http_head(&mut stream);
            reqs_bg.lock().unwrap().push(head);
            let _ = write!(stream, "{status_line}\r\n\r\n");
            let _ = stream.flush();
            if let Some(reply) = inner_response {
                let _inner_req = read_http_head(&mut stream);
                let _ = stream.write_all(reply.as_bytes());
                let _ = stream.flush();
            }
        }
    });
    (port, requests, count)
}

#[test]
fn proxy_url_validation_rejects_invalid_and_embedded_credentials() {
    for bad in [
        "",
        "ftp://127.0.0.1:8080",
        "http://",
        "http://127.0.0.1:0",
        "http://127.0.0.1:70000",
        "http://127.0.0.1: 8080",
        "http://user:pass@127.0.0.1:8080",
        "socks5://user@127.0.0.1:1080",
        "http://127.0.0.1:8080/path",
        "127.0.0.1:8080",
    ] {
        assert!(
            parse_proxy_url(bad, false).is_err(),
            "should reject {bad:?}"
        );
    }
    for (good, scheme, host, port) in [
        (
            "http://127.0.0.1:7890",
            ProxyScheme::Http,
            "127.0.0.1",
            7890,
        ),
        (
            "https://proxy.example.com:8443",
            ProxyScheme::Https,
            "proxy.example.com",
            8443,
        ),
        (
            "socks5://127.0.0.1:1080",
            ProxyScheme::Socks5,
            "127.0.0.1",
            1080,
        ),
        ("socks5h://[::1]:1080", ProxyScheme::Socks5h, "::1", 1080),
        (
            "socks4://127.0.0.1:1080",
            ProxyScheme::Socks4,
            "127.0.0.1",
            1080,
        ),
    ] {
        let parsed = parse_proxy_url(good, false).unwrap_or_else(|e| panic!("{good}: {e}"));
        assert_eq!(parsed.scheme, scheme);
        assert_eq!(parsed.host, host);
        assert_eq!(parsed.port, port);
    }

    // Invalid credential characters never echo the secret in the error message.
    let bad_cfg = NetworkConfig {
        proxy_mode: "manual".into(),
        proxy_url: "http://127.0.0.1:8080".into(),
        proxy_password: "secret#password".into(),
        ..NetworkConfig::default()
    };
    let err = bad_cfg.validate().unwrap_err().to_string();
    assert!(!err.contains("secret#password"), "{err}");
}

#[test]
fn no_proxy_handles_loopback_whitespace_cidr_ipv6_and_suffixes() {
    let list = NoProxyList::parse(
        " localhost , 127.0.0.1 , ::1 , 10.0.0.0/8 , 192.168.0.0/16 , fc00::/7 , *.internal.lan , .corp.local , api.direct.test:8443 ",
    );
    for direct in [
        "http://localhost:11434/api/tags",
        "http://127.0.0.1:11434/api/chat",
        "http://127.0.0.42:8080/",
        "http://[::1]:11434/api/tags",
        "https://10.20.30.40/v1",
        "https://192.168.1.50/v1",
        "https://[fd12::1]/v1",
        "https://llm.internal.lan/v1",
        "https://sub.corp.local/v1",
        "https://api.direct.test:8443/v1",
    ] {
        assert!(list.should_bypass(direct), "should bypass {direct}");
    }
    for proxied in [
        "https://translate.googleapis.com/translate_a/single",
        "https://api-free.deepl.com/v2/translate",
        "https://internal.lan.evil.com/",
        "https://api.direct.test:443/v1",
        "https://172.16.0.1/v1",
    ] {
        assert!(!list.should_bypass(proxied), "should proxy {proxied}");
    }

    // Even an empty no_proxy list ALWAYS bypasses loopback so local Ollama never breaks.
    let empty = NoProxyList::parse("");
    assert!(empty.should_bypass("http://127.0.0.1:11434/api/tags"));
    assert!(empty.should_bypass("http://localhost:11434/api/tags"));
    assert!(empty.should_bypass("http://[::1]:11434/api/tags"));
}

#[test]
fn system_proxy_parsers_support_env_kde_and_gnome() {
    // Env vars: HTTPS_PROXY takes priority, NO_PROXY parsed.
    let env_res = system_proxy_from_env(|k| match k {
        "HTTPS_PROXY" => Some("socks5://127.0.0.1:7891".into()),
        "HTTP_PROXY" => Some("http://127.0.0.1:7890".into()),
        "NO_PROXY" => Some("localhost, *.corp.example".into()),
        _ => None,
    });
    match env_res {
        SystemProxyResult::Proxy { proxy, no_proxy } => {
            assert_eq!(proxy.display_endpoint(), "socks5://127.0.0.1:7891");
            assert!(no_proxy.should_bypass("https://a.corp.example/"));
        }
        other => panic!("expected Proxy, got {other:?}"),
    }

    // KDE kioslaverc manual proxy with KDE's space-separated host/port format.
    let kde_manual = "\
[Proxy Settings]
ProxyType=1
httpsProxy=http://127.0.0.1 7890
NoProxyFor=localhost,127.0.0.1,192.168.0.0/16
";
    match parse_kioslaverc(kde_manual, |_| None) {
        SystemProxyResult::Proxy { proxy, no_proxy } => {
            assert_eq!(proxy.display_endpoint(), "http://127.0.0.1:7890");
            assert!(no_proxy.should_bypass("http://192.168.1.9/"));
        }
        other => panic!("expected KDE manual proxy, got {other:?}"),
    }
    assert!(matches!(
        parse_kioslaverc("[Proxy Settings]\nProxyType=0\n", |_| None),
        SystemProxyResult::Direct
    ));
    assert!(matches!(
        parse_kioslaverc("[Proxy Settings]\nProxyType=2\n", |_| None),
        SystemProxyResult::UnsupportedPac
    ));

    // GNOME gsettings manual SOCKS proxy and PAC detection.
    let gnome_manual = parse_gnome_proxy(|schema, key| match (schema, key) {
        ("org.gnome.system.proxy", "mode") => Some("'manual'\n".into()),
        ("org.gnome.system.proxy", "ignore-hosts") => {
            Some("['localhost', '127.0.0.0/8', '*.local']\n".into())
        }
        ("org.gnome.system.proxy.socks", "host") => Some("'127.0.0.1'\n".into()),
        ("org.gnome.system.proxy.socks", "port") => Some("10808\n".into()),
        _ => None,
    });
    match gnome_manual {
        SystemProxyResult::Proxy { proxy, no_proxy } => {
            assert_eq!(proxy.display_endpoint(), "socks5://127.0.0.1:10808");
            assert!(no_proxy.should_bypass("https://nas.local/"));
        }
        other => panic!("expected GNOME manual proxy, got {other:?}"),
    }
    let gnome_pac = parse_gnome_proxy(|s, k| {
        (s == "org.gnome.system.proxy" && k == "mode").then(|| "'auto'".into())
    });
    assert!(matches!(gnome_pac, SystemProxyResult::UnsupportedPac));

    // Full resolver precedence: KDE PAC surfaces a clear warning instead of failing silently.
    let pac_resolved = resolve_system_proxy_with(
        |k| (k == "XDG_CURRENT_DESKTOP").then(|| "KDE".into()),
        || Some("[Proxy Settings]\nProxyType=2\n".into()),
        |_, _| None,
        || SystemProxyResult::NotConfigured,
    );
    assert_eq!(pac_resolved.source, "pac_unsupported");
    assert!(
        pac_resolved
            .warning
            .as_deref()
            .unwrap_or("")
            .contains("PAC")
    );
}

#[test]
fn connect_proxy_routes_requests_and_sends_basic_auth() {
    let _guard = HTTP_LOCK.lock().unwrap_or_else(|p| p.into_inner());
    let (port, requests, count) = spawn_connect_proxy(
        "HTTP/1.1 200 Connection Established",
        Some("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"),
    );
    let parsed = ParsedProxy {
        scheme: ProxyScheme::Http,
        host: "127.0.0.1".into(),
        port,
        username: Some("alice".into()),
        password: Some(Zeroizing::new("supersecret".into())),
    };
    http::configure_resolved(ResolvedProxy {
        mode: "manual".into(),
        source: "manual",
        endpoint: Some(parsed),
        no_proxy: NoProxyList::default(),
        warning: None,
    });

    let (agent, via_proxy) = http::agent_for("http://upstream.invalid/ping").unwrap();
    assert!(via_proxy);
    let body = agent
        .get("http://upstream.invalid/ping")
        .call()
        .unwrap()
        .body_mut()
        .read_to_string()
        .unwrap();
    assert_eq!(body, "ok");
    assert_eq!(count.load(Ordering::SeqCst), 1);

    let captured = requests.lock().unwrap();
    assert!(
        captured[0].starts_with("CONNECT upstream.invalid:80 HTTP/1.1"),
        "{}",
        captured[0]
    );
    // "alice:supersecret" base64 = "YWxpY2U6c3VwZXJzZWNyZXQ="
    assert!(
        captured[0].contains("Proxy-Authorization: Basic YWxpY2U6c3VwZXJzZWNyZXQ="),
        "{}",
        captured[0]
    );
    // Passworded proxy must NOT be exported to child CLI runtimes (prevents flatpak-spawn argv leak).
    assert!(http::safe_cli_env().is_empty());

    http::configure(&NetworkConfig {
        proxy_mode: "none".into(),
        ..NetworkConfig::default()
    });
}

#[test]
fn socks5_proxy_sends_domain_to_proxy_without_local_dns_leak() {
    let _guard = HTTP_LOCK.lock().unwrap_or_else(|p| p.into_inner());
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let seen_domain = Arc::new(Mutex::new(String::new()));
    let seen_auth = Arc::new(Mutex::new((String::new(), String::new())));
    let dom_bg = seen_domain.clone();
    let auth_bg = seen_auth.clone();

    thread::spawn(move || {
        let Ok((mut s, _)) = listener.accept() else {
            return;
        };
        s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
        // 1. Greeting: VER(5), NMETHODS, METHODS...
        let mut hdr = [0u8; 2];
        s.read_exact(&mut hdr).unwrap();
        assert_eq!(hdr[0], 0x05);
        let mut methods = vec![0u8; hdr[1] as usize];
        s.read_exact(&mut methods).unwrap();
        assert!(methods.contains(&0x02), "expected user/pass auth method");
        // Select username/password auth (0x02).
        s.write_all(&[0x05, 0x02]).unwrap();
        // 2. RFC 1929 username/password subnegotiation.
        let mut ahdr = [0u8; 2];
        s.read_exact(&mut ahdr).unwrap();
        assert_eq!(ahdr[0], 0x01);
        let mut u = vec![0u8; ahdr[1] as usize];
        s.read_exact(&mut u).unwrap();
        let mut plen = [0u8; 1];
        s.read_exact(&mut plen).unwrap();
        let mut p = vec![0u8; plen[0] as usize];
        s.read_exact(&mut p).unwrap();
        *auth_bg.lock().unwrap() = (
            String::from_utf8_lossy(&u).into_owned(),
            String::from_utf8_lossy(&p).into_owned(),
        );
        s.write_all(&[0x01, 0x00]).unwrap(); // auth OK
        // 3. CONNECT request: VER(5), CMD(1), RSV(0), ATYP
        let mut req = [0u8; 4];
        s.read_exact(&mut req).unwrap();
        assert_eq!(req[0], 0x05);
        assert_eq!(req[1], 0x01);
        assert_eq!(
            req[3], 0x03,
            "SOCKS5 MUST send ATYP=0x03 (domain name) to avoid DNS leaks!"
        );
        let mut dlen = [0u8; 1];
        s.read_exact(&mut dlen).unwrap();
        let mut domain = vec![0u8; dlen[0] as usize];
        s.read_exact(&mut domain).unwrap();
        let mut dport = [0u8; 2];
        s.read_exact(&mut dport).unwrap();
        *dom_bg.lock().unwrap() = format!(
            "{}:{}",
            String::from_utf8_lossy(&domain),
            u16::from_be_bytes(dport)
        );
        // Reply succeeded (bound 127.0.0.1:0).
        s.write_all(&[0x05, 0x00, 0x00, 0x01, 127, 0, 0, 1, 0, 0])
            .unwrap();
        let _http_req = read_http_head(&mut s);
        let _ = s.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nsocks");
        let _ = s.flush();
    });

    // User specifies plain `socks5://` (NOT `socks5h://`); we must still do remote DNS!
    let mut parsed = parse_proxy_url(&format!("socks5://127.0.0.1:{port}"), false).unwrap();
    parsed.username = Some("bob".into());
    parsed.password = Some(Zeroizing::new("pw123".into()));
    http::configure_resolved(ResolvedProxy {
        mode: "manual".into(),
        source: "manual",
        endpoint: Some(parsed),
        no_proxy: NoProxyList::default(),
        warning: None,
    });

    let (agent, via_proxy) = http::agent_for("http://upstream.invalid:8080/test").unwrap();
    assert!(via_proxy);
    let body = agent
        .get("http://upstream.invalid:8080/test")
        .call()
        .unwrap()
        .body_mut()
        .read_to_string()
        .unwrap();
    assert_eq!(body, "socks");
    assert_eq!(*seen_domain.lock().unwrap(), "upstream.invalid:8080");
    assert_eq!(
        *seen_auth.lock().unwrap(),
        ("bob".to_owned(), "pw123".to_owned())
    );

    http::configure(&NetworkConfig {
        proxy_mode: "none".into(),
        ..NetworkConfig::default()
    });
}

#[test]
fn proxy_407_and_dead_proxy_do_not_retry_or_mark_engine_blocked() {
    let _guard = HTTP_LOCK.lock().unwrap_or_else(|p| p.into_inner());
    let (port, _reqs, count) =
        spawn_connect_proxy("HTTP/1.1 407 Proxy Authentication Required", None);
    let parsed = parse_proxy_url(&format!("http://127.0.0.1:{port}"), false).unwrap();
    http::configure_resolved(ResolvedProxy {
        mode: "manual".into(),
        source: "manual",
        endpoint: Some(parsed),
        no_proxy: NoProxyList::default(),
        warning: None,
    });

    // Test via Google provider against https://upstream.invalid (non-loopback!).
    let mut cfg = Config {
        provider: "google".into(),
        ..Config::default()
    };
    cfg.service_endpoints
        .insert("google".into(), "https://upstream.invalid/translate".into());
    let cancel = Arc::new(AtomicBool::new(false));
    let err = provider::translate(&cfg, "hello", Some("en"), Some("ru"), &cancel)
        .unwrap_err()
        .to_string();
    assert!(err.contains("authentication"), "{err}");
    assert_eq!(
        count.load(Ordering::SeqCst),
        1,
        "407 must not retry in a loop"
    );
    assert!(
        !http::recently_blocked("https://upstream.invalid/translate"),
        "proxy failure must NEVER mark the translation engine as blocked"
    );

    // Dead proxy port (immediately closed): clear proxy error, not marked blocked.
    let closed_port = {
        let l = TcpListener::bind("127.0.0.1:0").unwrap();
        l.local_addr().unwrap().port()
    };
    let dead = parse_proxy_url(&format!("http://127.0.0.1:{closed_port}"), false).unwrap();
    http::configure_resolved(ResolvedProxy {
        mode: "manual".into(),
        source: "manual",
        endpoint: Some(dead),
        no_proxy: NoProxyList::default(),
        warning: None,
    });
    let err2 = provider::translate(&cfg, "hello", Some("en"), Some("ru"), &cancel)
        .unwrap_err()
        .to_string();
    assert!(err2.to_ascii_lowercase().contains("proxy"), "{err2}");
    assert!(!http::recently_blocked(
        "https://upstream.invalid/translate"
    ));

    // Local Ollama on 127.0.0.1 bypasses even an unreachable proxy host!
    let ollama_server = TcpListener::bind("127.0.0.1:0").unwrap();
    let ollama_port = ollama_server.local_addr().unwrap().port();
    thread::spawn(move || {
        if let Ok((mut s, _)) = ollama_server.accept() {
            let _ = read_http_head(&mut s);
            let body = r#"{"models":[{"name":"qwen3:4b"}]}"#;
            let _ = write!(
                s,
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{body}",
                body.len()
            );
        }
    });
    let unresolvable_proxy = parse_proxy_url("socks5://proxy.invalid:1080", false).unwrap();
    http::configure_resolved(ResolvedProxy {
        mode: "manual".into(),
        source: "manual",
        endpoint: Some(unresolvable_proxy),
        no_proxy: NoProxyList::default(),
        warning: None,
    });
    let mut ollama_cfg = Config {
        provider: "ollama".into(),
        endpoint: format!("http://127.0.0.1:{ollama_port}"),
        ..Config::default()
    };
    ollama_cfg.api_key_env.clear();
    let models = provider::models(&ollama_cfg).unwrap();
    assert_eq!(models, vec!["qwen3:4b"]);

    http::configure(&NetworkConfig {
        proxy_mode: "none".into(),
        ..NetworkConfig::default()
    });
}

#[test]
fn visual_search_upload_and_cli_env_follow_proxy_rules() {
    let _guard = HTTP_LOCK.lock().unwrap_or_else(|p| p.into_inner());
    let (port, requests, count) = spawn_connect_proxy(
        "HTTP/1.1 200 Connection Established",
        Some(
            "HTTP/1.1 302 Found\r\nLocation: /images/search?view=detailV2&insightsToken=bcid_1&iss=SBIUPLOADGET\r\nContent-Length: 0\r\n\r\n",
        ),
    );
    let parsed = parse_proxy_url(&format!("http://127.0.0.1:{port}"), false).unwrap();
    http::configure_resolved(ResolvedProxy {
        mode: "manual".into(),
        source: "manual",
        endpoint: Some(parsed),
        no_proxy: NoProxyList::default(),
        warning: None,
    });

    // Passwordless proxy IS safely exported for CLI runtimes.
    let cli_env = http::safe_cli_env();
    assert!(
        cli_env
            .iter()
            .any(|(k, v)| *k == "HTTPS_PROXY" && v == &format!("http://127.0.0.1:{port}")),
        "{cli_env:?}"
    );

    // visual_search::upload_at routes through the shared proxy!
    let url = visual_search::upload_at(
        "bing",
        "http://upstream.invalid",
        b"\x89PNG\r\n\x1a\nfake",
        Duration::from_secs(5),
    )
    .unwrap();
    assert_eq!(
        url,
        "http://upstream.invalid/images/search?view=detailV2&insightsToken=bcid_1&iss=SBIUPLOADGET"
    );
    assert_eq!(count.load(Ordering::SeqCst), 1);
    assert!(requests.lock().unwrap()[0].starts_with("CONNECT upstream.invalid:80 HTTP/1.1"));

    // Hot-swapping to proxy_mode=none stops contacting the proxy immediately.
    http::configure(&NetworkConfig {
        proxy_mode: "none".into(),
        ..NetworkConfig::default()
    });
    let (_, via_proxy) = http::agent_for("https://upstream.invalid/").unwrap();
    assert!(!via_proxy);
    assert!(http::safe_cli_env().is_empty());
}

#[test]
fn proxy_password_uses_keyring_and_requires_consent_without_keyring() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("config.json");
    let backend = Arc::new(MemoryBackend::new());
    let store = SecretStore::new(backend.clone());

    let candidate = Config {
        network: NetworkConfig {
            proxy_mode: "manual".into(),
            proxy_url: "http://127.0.0.1:7890".into(),
            proxy_username: "proxyuser".into(),
            proxy_password_env: String::new(),
            ..NetworkConfig::default()
        },
        ..Config::default()
    };
    let mut updates = BTreeMap::new();
    updates.insert(
        PROXY_PASSWORD_ACCOUNT.to_owned(),
        SecretUpdate::Set {
            value: "proxy-secret-99".into(),
        },
    );
    let saved = match apply_and_save(
        &Config::default(),
        candidate.clone(),
        &updates,
        false,
        &store,
        &path,
    ) {
        SaveOutcome::Saved(c) => *c,
        other => panic!("expected Saved, got {other:?}"),
    };
    assert_eq!(saved.network.proxy_password_storage, SecretStorage::Keyring);
    assert!(saved.network.proxy_password.is_empty());
    let on_disk = fs::read_to_string(&path).unwrap();
    assert!(!on_disk.contains("proxy-secret-99"), "{on_disk}");
    assert_eq!(
        saved
            .network
            .resolve_password_in(&store)
            .unwrap()
            .as_deref()
            .map(String::as_str),
        Some("proxy-secret-99")
    );
    assert!(
        !saved
            .for_ui(&store)
            .unwrap()
            .to_string()
            .contains("proxy-secret-99")
    );

    // Without a keyring, requires explicit consent before writing plaintext.
    let no_keyring = SecretStore::new(Arc::new(MemoryBackend::unavailable()));
    let path2 = dir.path().join("config2.json");
    assert!(matches!(
        apply_and_save(
            &Config::default(),
            candidate,
            &updates,
            false,
            &no_keyring,
            &path2
        ),
        SaveOutcome::NeedsPlaintextConsent(_)
    ));
    assert!(!path2.exists());
}
