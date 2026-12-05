//! Visual search uploads against a local fixture server: request shape, response parsing,
//! timeouts and failures. No request leaves the machine.
use ranslator::modes::visual_search;
use std::{
    io::{Read, Write},
    net::TcpListener,
    time::Duration,
};

const PNG: &[u8] = b"\x89PNG\r\n\x1a\nsynthetic image bytes";

struct Request {
    head: String,
    body: Vec<u8>,
}

/// Serves one request with `response` (a full HTTP response without Content-Length).
fn server(status: &str, headers: &str, body: &str) -> (String, std::thread::JoinHandle<Request>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let origin = format!("http://{}", listener.local_addr().unwrap());
    let response = format!(
        "HTTP/1.1 {status}\r\n{headers}Content-Length: {}\r\nConnection: close\r\n\r\n{body}",
        body.len()
    );
    let worker = std::thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(5)))
            .unwrap();
        let mut input = Vec::new();
        let request = loop {
            let mut bytes = [0; 4096];
            let length = stream.read(&mut bytes).unwrap();
            assert!(length > 0, "Request ended before its body");
            input.extend_from_slice(&bytes[..length]);
            if let Some(end) = input.windows(4).position(|part| part == b"\r\n\r\n") {
                let head = String::from_utf8_lossy(&input[..end]).to_string();
                let length = head
                    .to_lowercase()
                    .lines()
                    .find_map(|line| line.strip_prefix("content-length:").map(str::to_owned))
                    .unwrap()
                    .trim()
                    .parse::<usize>()
                    .unwrap();
                if input.len() >= end + 4 + length {
                    break Request {
                        head,
                        body: input[end + 4..end + 4 + length].to_vec(),
                    };
                }
            }
        };
        stream.write_all(response.as_bytes()).unwrap();
        request
    });
    (origin, worker)
}

fn contains(haystack: &[u8], needle: &[u8]) -> bool {
    haystack.windows(needle.len()).any(|part| part == needle)
}

#[test]
fn google_lens_upload_sends_the_image_and_follows_its_redirect() {
    let results = "https://www.google.com/search?vsrid=fixture&udm=26";
    let (origin, worker) = server("302 Found", &format!("Location: {results}\r\n"), "");
    let url = visual_search::upload_at("google", &origin, PNG, Duration::from_secs(5)).unwrap();
    assert_eq!(url, results);
    let request = worker.join().unwrap();
    assert!(
        request.head.starts_with("POST /upload?ep=ccm&s=&st="),
        "{}",
        request.head
    );
    assert!(request.head.contains("multipart/form-data; boundary="));
    assert!(contains(
        &request.body,
        b"name=\"encoded_image\"; filename=\"image.png\"\r\nContent-Type: image/png"
    ));
    assert!(contains(&request.body, PNG));
}

#[test]
fn bing_upload_sends_base64_and_resolves_a_relative_redirect() {
    let (origin, worker) = server(
        "302 Found",
        "Location: /images/search?view=detailV2&insightsToken=bcid_fixture\r\n",
        "",
    );
    let url = visual_search::upload_at("bing", &origin, PNG, Duration::from_secs(5)).unwrap();
    assert_eq!(
        url,
        format!("{origin}/images/search?view=detailV2&insightsToken=bcid_fixture")
    );
    let request = worker.join().unwrap();
    assert!(
        request
            .head
            .starts_with("POST /images/search?view=detailv2&iss=sbiupload")
    );
    assert!(contains(
        &request.body,
        b"name=\"imageBin\"\r\n\r\niVBORw0KGgpzeW50aGV0aWM"
    ));
}

#[test]
fn yandex_upload_reads_the_stored_image_id_from_json() {
    let fixture = include_str!("fixtures/visual_search/yandex.json");
    let (origin, worker) = server("200 OK", "Content-Type: application/json\r\n", fixture);
    let url = visual_search::upload_at("yandex", &origin, PNG, Duration::from_secs(5)).unwrap();
    assert_eq!(
        url,
        format!(
            "{origin}/images/search?rpt=imageview&cbir_id=9636409%2FouIwyOOP0l6M9ZrPatq1DA1051"
        )
    );
    let request = worker.join().unwrap();
    assert!(request.head.contains("format=json&request=%7B%22blocks%22"));
    assert!(contains(
        &request.body,
        b"name=\"upfile\"; filename=\"image.png\""
    ));
}

#[test]
fn server_failures_and_redirects_elsewhere_are_reported_without_opening_them() {
    for (status, headers, expected) in [
        ("429 Too Many Requests", "", "limiting requests"),
        ("503 Unavailable", "", "temporarily unavailable"),
        ("200 OK", "", "did not return a results page"),
        (
            "302 Found",
            "Location: https://phishing.example/search\r\n",
            "did not return a results page",
        ),
        (
            "302 Found",
            "Location: https://consent.google.com/m?continue=x\r\n",
            "cookie consent",
        ),
    ] {
        let (origin, worker) = server(status, headers, "");
        let error = visual_search::upload_at("google", &origin, PNG, Duration::from_secs(5))
            .unwrap_err()
            .to_string();
        assert!(error.contains(expected), "{status}: {error}");
        assert!(
            !error.contains(&origin),
            "Errors must not expose request URLs"
        );
        worker.join().unwrap();
    }
}

#[test]
fn unresponsive_engine_times_out_with_an_actionable_message() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let origin = format!("http://{}", listener.local_addr().unwrap());
    let hold = std::thread::spawn(move || {
        let (stream, _) = listener.accept().unwrap();
        std::thread::sleep(Duration::from_millis(1500));
        drop(stream);
    });
    let error = visual_search::upload_at("bing", &origin, PNG, Duration::from_millis(400))
        .unwrap_err()
        .to_string();
    assert!(error.contains("did not answer in time"), "{error}");
    hold.join().unwrap();
}

#[test]
fn tineye_is_never_uploaded_to() {
    let error =
        visual_search::upload_at("tineye", "http://127.0.0.1:9", PNG, Duration::from_secs(1))
            .unwrap_err()
            .to_string();
    assert!(error.contains("paste"), "{error}");
}

/// Manual check against the real engines with a synthetic picture (never a screenshot):
/// `RANSLATOR_LIVE_IMAGE=/path/to/synthetic.png cargo test --test visual_search -- --ignored`
#[test]
#[ignore = "uploads a synthetic image to the real search engines"]
fn live_engines_return_result_pages() {
    let path = std::env::var("RANSLATOR_LIVE_IMAGE").expect("Set RANSLATOR_LIVE_IMAGE");
    let image = std::fs::read(path).unwrap();
    for engine in ["google", "bing", "yandex"] {
        let url = visual_search::upload(engine, &image).unwrap();
        println!("{engine}: {url}");
    }
}
