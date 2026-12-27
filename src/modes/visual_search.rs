//! Circle to Search-style: select an area of the screen and search it on the web.
//!
//! The native overlay saves the selected area as a PNG and asks for one of three things:
//!
//! * `visual_search_upload` {id, path, engine?}: upload the image to an image search engine and
//!   reply `visual_search_url` {id, url, engine, paste} with the results page. `paste` is true
//!   for the [`PASTE_ENGINES`], which cannot take an upload from the app: the native side then
//!   copies the image and opens the engine's own upload page, where the user pastes it with
//!   Ctrl+V, so the browser uploads it itself. Failures reply
//!   `visual_search_error` {id, text, fallback_url, engine, kind}; `fallback_url` is that
//!   engine's own upload page, where the copied image can be pasted, and `kind` is `network` when
//!   the engine could not be reached in time and `unavailable` when it answered without results.
//! * `visual_search_ocr` {id, path, purpose}: read the text in the image and reply
//!   `visual_search_text` {id, text, url, purpose}, where `url` searches the text with the
//!   configured text engine. Failures reply `visual_search_error` {id, text}.
//! * `visual_search_qr` {id, path}: find the QR codes in the area, here a grayscale PGM file
//!   (nothing to compress or decode), and reply `visual_search_qr_codes` {id, codes}, empty when
//!   there are none. It never leaves this computer; see [`super::qr`]. An unreadable file replies
//!   `visual_search_error` {id, text}.
//!
//! Requests are independent: the Search area results panel may upload for several results at
//! once. `visual_search_cancel` {id} drops the request with that id (without an id, every request
//! in flight), and a new request with the id of one still running replaces it. The PNG holds part
//! of the screen, so the
//! worker deletes it as soon as it has read it, whether the request succeeds, fails or is
//! cancelled; the native side keeps its own copy of the selection. Nothing leaves the computer
//! before the user has selected an area and chosen to search it; see
//! `docs/design/visual-search.md`.
use super::{Context, qr};
use crate::{config::Config, ocr, process::Cancellation};
use anyhow::{Context as _, Result, anyhow, bail};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    io::Read,
    path::{Path, PathBuf},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU64, Ordering},
    },
    time::{Duration, SystemTime, UNIX_EPOCH},
};

/// Image search engines, in the order the interface lists them.
pub const ENGINES: [&str; 4] = ["google", "bing", "yandex", "tineye"];
/// Engines the browser must upload to itself: the image is copied and pasted on the engine's
/// page. Google Lens binds its results (`vsrid`) to the client that uploaded the image, so a
/// results URL from the app's own upload shows "expired" in the browser; a form posted from a
/// local page loses Google's `SameSite=Lax` consent cookie and stops at the consent page in the
/// EU. TinEye puts its upload endpoint behind a Cloudflare check that only a browser can pass.
pub const PASTE_ENGINES: [&str; 2] = ["google", "tineye"];
/// Web search engines for recognized text.
pub const TEXT_ENGINES: [&str; 5] = ["google", "bing", "duckduckgo", "yandex", "custom"];
pub const ACTIONS: [&str; 3] = ["ask", "search", "translate"];
/// Screenshots above this size are not uploaded; the overlay scales selections far below it.
const IMAGE_LIMIT: u64 = 16 * 1024 * 1024;
const RESPONSE_LIMIT: u64 = 2 * 1024 * 1024;
/// The results panel shows an error after about 20 s at every stage, so the upload gives up then.
const UPLOAD_TIMEOUT: Duration = Duration::from_secs(20);
/// Search engines answer automated clients differently (or not at all); the upload pages are
/// written for browsers.
const USER_AGENT: &str = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) \
                          Chrome/131.0.0.0 Safari/537.36";
/// The former results window's default size (logical pixels) and the smallest and largest size
/// it remembered. Results now show inside the Search area overlay; the setting is kept so saved
/// configurations stay valid.
pub const RESULTS_SIZE: [u32; 2] = [560, 820];
const RESULTS_SIZE_RANGE: std::ops::RangeInclusive<u64> = 320..=8192;

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    pub enabled: bool,
    /// Image search engine: one of [`ENGINES`].
    pub engine: String,
    /// Web search for recognized text: one of [`TEXT_ENGINES`].
    pub text_engine: String,
    /// With `text_engine` "custom": an http(s) URL containing `{query}`.
    pub custom_text_url: String,
    /// What happens after an area is selected: one of [`ACTIONS`].
    pub action_after_select: String,
    /// Search image shows the results in a panel inside the Search area overlay (builds with
    /// Qt WebEngine only; others ignore it and open the browser).
    pub results_in_app: bool,
    /// The former results window's size. Unused since results show in the overlay; kept so
    /// saved configurations load unchanged.
    pub results_size: [u32; 2],
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            engine: "google".into(),
            text_engine: "google".into(),
            custom_text_url: String::new(),
            action_after_select: "ask".into(),
            results_in_app: true,
            results_size: RESULTS_SIZE,
        }
    }
}
impl Options {
    pub fn validate(&self) -> Result<()> {
        if !ENGINES.contains(&self.engine.as_str()) {
            bail!("Choose Google Lens, Bing, Yandex or TinEye as the image search engine.");
        }
        if !TEXT_ENGINES.contains(&self.text_engine.as_str()) {
            bail!("Choose Google, Bing, DuckDuckGo, Yandex or a custom URL for text search.");
        }
        if !ACTIONS.contains(&self.action_after_select.as_str()) {
            bail!("Choose what happens after selecting an area: ask, search or translate.");
        }
        let template = self.custom_text_url.trim();
        if self.text_engine == "custom" && template.is_empty() {
            bail!("Enter a custom search URL containing {{query}}, or choose another text search.");
        }
        if !template.is_empty() {
            validate_template(template)?;
        }
        Ok(())
    }
    /// Applies the engine chosen on the Search area toolbar (`ui_state`), the same setting as
    /// Settings → Modes → Image search, and the results window's size. Unknown engines and
    /// implausible sizes are ignored.
    pub fn apply_ui_state(&mut self, state: &Value) {
        if let Some(engine) = state["engine"]
            .as_str()
            .filter(|engine| ENGINES.contains(engine))
        {
            self.engine = engine.into();
        }
        let size: Option<Vec<u64>> = state["results_size"]
            .as_array()
            .and_then(|size| size.iter().map(Value::as_u64).collect());
        if let Some([width, height]) = size.as_deref()
            && RESULTS_SIZE_RANGE.contains(width)
            && RESULTS_SIZE_RANGE.contains(height)
        {
            self.results_size = [*width as u32, *height as u32];
        }
    }
}

fn validate_template(template: &str) -> Result<()> {
    let uri: ureq::http::Uri = template
        .replace("{query}", "query")
        .parse()
        .context("The custom search URL is not a valid URL.")?;
    if !matches!(uri.scheme_str(), Some("https" | "http")) || uri.host().is_none() {
        bail!("The custom search URL must start with https:// and name a website.");
    }
    if !template.contains("{query}") {
        bail!("Put {{query}} in the custom search URL where the search text belongs.");
    }
    Ok(())
}

/// Human-readable engine name for messages.
pub fn engine_name(engine: &str) -> &'static str {
    match engine {
        "google" => "Google Lens",
        "bing" => "Bing Visual Search",
        "yandex" => "Yandex Images",
        "tineye" => "TinEye",
        _ => "the search engine",
    }
}

/// The site where an image copied to the clipboard can be pasted (Ctrl+V) by hand.
pub fn paste_url(engine: &str) -> &'static str {
    match engine {
        "bing" => "https://www.bing.com/images",
        "yandex" => "https://yandex.com/images/",
        "tineye" => "https://tineye.com/",
        _ => "https://www.google.com/?olud",
    }
}

fn origin(engine: &str) -> &'static str {
    match engine {
        "bing" => "https://www.bing.com",
        "yandex" => "https://yandex.com",
        "tineye" => "https://tineye.com",
        _ => "https://lens.google.com",
    }
}

/// Percent-encodes a URL query component (RFC 3986 unreserved characters stay literal).
pub fn encode_component(text: &str) -> String {
    let mut encoded = String::with_capacity(text.len());
    for byte in text.bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.' | b'~') {
            encoded.push(byte as char);
        } else {
            encoded.push_str(&format!("%{byte:02X}"));
        }
    }
    encoded
}

/// The web search URL for recognized text. Whitespace is collapsed and very long text is
/// shortened at a word boundary: search engines ignore or reject queries of thousands of
/// characters.
pub fn text_search_url(options: &Options, text: &str) -> Result<String> {
    let mut query = String::new();
    for word in text.split_whitespace() {
        if query.len() + word.len() > 400 {
            break;
        }
        if !query.is_empty() {
            query.push(' ');
        }
        query.push_str(word);
    }
    if query.is_empty() {
        if let Some(word) = text.split_whitespace().next() {
            query = word.chars().take(400).collect();
        } else {
            bail!("No readable text found. Select a larger area or change the OCR language.");
        }
    }
    let template = match options.text_engine.as_str() {
        "bing" => "https://www.bing.com/search?q={query}",
        "duckduckgo" => "https://duckduckgo.com/?q={query}",
        "yandex" => "https://yandex.com/search/?text={query}",
        "custom" => {
            validate_template(options.custom_text_url.trim())?;
            options.custom_text_url.trim()
        }
        _ => "https://www.google.com/search?q={query}",
    };
    Ok(template.replace("{query}", &encode_component(&query)))
}

fn base64(bytes: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let value = (u32::from(chunk[0]) << 16)
            | (u32::from(*chunk.get(1).unwrap_or(&0)) << 8)
            | u32::from(*chunk.get(2).unwrap_or(&0));
        for index in 0..4 {
            if index <= chunk.len() {
                out.push(TABLE[(value >> (18 - 6 * index)) as usize & 63] as char);
            } else {
                out.push('=');
            }
        }
    }
    out
}

fn image_type(image: &[u8]) -> &'static str {
    if image.starts_with(b"\x89PNG") {
        "image/png"
    } else if image.starts_with(b"\xFF\xD8") {
        "image/jpeg"
    } else {
        "application/octet-stream"
    }
}

/// A multipart/form-data body with one field: a file, or (`file` false) a text value.
fn multipart(field: &str, value: &[u8], file: Option<&str>) -> (String, Vec<u8>) {
    let boundary = format!(
        "----RanslatorBoundary{:x}",
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos()
    );
    let mut body = format!("--{boundary}\r\nContent-Disposition: form-data; name=\"{field}\"");
    if let Some(content_type) = file {
        let extension = if content_type == "image/jpeg" {
            "jpg"
        } else {
            "png"
        };
        body.push_str(&format!(
            "; filename=\"image.{extension}\"\r\nContent-Type: {content_type}"
        ));
    }
    body.push_str("\r\n\r\n");
    let mut bytes = body.into_bytes();
    bytes.extend_from_slice(value);
    bytes.extend_from_slice(format!("\r\n--{boundary}--\r\n").as_bytes());
    (format!("multipart/form-data; boundary={boundary}"), bytes)
}

/// The upload request for `engine` (Bing or Yandex) at `origin` (the engine's real origin, or a
/// test server).
fn upload_request(engine: &str, origin: &str, image: &[u8]) -> (String, String, Vec<u8>) {
    if engine == "bing" {
        let (content_type, body) = multipart("imageBin", base64(image).as_bytes(), None);
        let url = format!("{origin}/images/search?view=detailv2&iss=sbiupload&FORM=SBIHMP");
        return (url, content_type, body);
    }
    let (content_type, body) = multipart("upfile", image, Some(image_type(image)));
    let url = format!(
        "{origin}/images/search?rpt=imageview&format=json&request={}",
        encode_component(r#"{"blocks":[{"block":"b-page_type_search-by-image__link"}]}"#)
    );
    (url, content_type, body)
}

fn host(url: &str) -> Option<String> {
    let uri: ureq::http::Uri = url.parse().ok()?;
    Some(uri.host()?.to_ascii_lowercase())
}

/// Only result pages on the engine's own site are opened.
fn trusted(engine: &str, origin: &str, url: &str) -> bool {
    if url.starts_with(&format!("{origin}/")) {
        return true;
    }
    let Some(host) = host(url) else {
        return false;
    };
    let domain = match engine {
        "google" => "google.com",
        "bing" => "bing.com",
        "yandex" => "yandex.com",
        _ => return false,
    };
    url.starts_with("https://") && (host == domain || host.ends_with(&format!(".{domain}")))
}

/// Whether `url` is a results page of `engine` that another browser or a later session can
/// open: Bing and Yandex results from the app's own upload, on the engine's own site. Google Lens
/// and TinEye results belong to the client that uploaded the image.
pub fn reopenable(engine: &str, url: &str) -> bool {
    matches!(engine, "bing" | "yandex") && trusted(engine, origin(engine), url)
}

fn changed(engine: &str) -> anyhow::Error {
    anyhow!(
        "{} did not return a results page; its upload service may have changed.",
        engine_name(engine)
    )
}

/// Finds the results page in an upload response. Bing redirects to it (as Google does, whose
/// results only open in the uploading client); Yandex returns JSON naming the stored image.
pub fn results_url(
    engine: &str,
    origin: &str,
    status: u16,
    location: Option<&str>,
    body: &str,
) -> Result<String> {
    match status {
        429 => bail!(
            "{} is limiting requests from this network. Wait a moment and retry.",
            engine_name(engine)
        ),
        413 => bail!(
            "{} rejected the image size. Select a smaller area.",
            engine_name(engine)
        ),
        500..=599 => bail!(
            "{} is temporarily unavailable. Retry later or choose another engine.",
            engine_name(engine)
        ),
        _ => (),
    }
    let url = if engine == "yandex" {
        let value: Value = serde_json::from_str(body).map_err(|_| changed(engine))?;
        let params = value["blocks"]
            .as_array()
            .and_then(|blocks| blocks.iter().find(|block| block["params"].is_object()))
            .map(|block| &block["params"])
            .ok_or_else(|| changed(engine))?;
        if let Some(id) = params["cbirId"].as_str().filter(|id| !id.is_empty()) {
            format!(
                "{origin}/images/search?rpt=imageview&cbir_id={}",
                encode_component(id)
            )
        } else if let Some(url) = params["url"].as_str().filter(|url| !url.is_empty()) {
            // Older responses name the results page directly, relative to /images/search.
            if url.starts_with("http") {
                url.to_owned()
            } else {
                format!("{origin}/images/search?{}", url.trim_start_matches('?'))
            }
        } else {
            return Err(changed(engine));
        }
    } else {
        let location = location
            .filter(|_| (300..400).contains(&status))
            .map(str::trim)
            .filter(|location| !location.is_empty())
            .ok_or_else(|| changed(engine))?;
        if location.starts_with('/') && !location.starts_with("//") {
            format!("{origin}{location}")
        } else {
            location.to_owned()
        }
    };
    if host(&url).is_some_and(|host| host.starts_with("consent.")) {
        bail!(
            "{} asks for cookie consent before it accepts uploads from this app.",
            engine_name(engine)
        );
    }
    if !trusted(engine, origin, &url) {
        return Err(changed(engine));
    }
    Ok(url)
}

/// Why an upload failed. `network` is true when the engine could not be reached or did not
/// answer in time; otherwise it answered without a results page (the engine is unavailable).
#[derive(Debug)]
pub struct UploadError {
    pub network: bool,
    pub error: anyhow::Error,
}
impl std::fmt::Display for UploadError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        self.error.fmt(f)
    }
}
impl From<anyhow::Error> for UploadError {
    fn from(error: anyhow::Error) -> Self {
        Self {
            network: false,
            error,
        }
    }
}
impl UploadError {
    /// `network` or `unavailable`: the `kind` of a `visual_search_error`.
    pub fn kind(&self) -> &'static str {
        if self.network {
            "network"
        } else {
            "unavailable"
        }
    }
}

/// Uploads `image` and returns the results page. `origin` replaces the engine's real origin
/// in tests.
pub fn upload_at(
    engine: &str,
    origin: &str,
    image: &[u8],
    timeout: Duration,
) -> Result<String, UploadError> {
    if PASTE_ENGINES.contains(&engine) {
        return Err(anyhow!(
            "{} does not accept uploads from apps; paste the image on its page.",
            engine_name(engine)
        )
        .into());
    }
    let (url, content_type, body) = upload_request(engine, origin, image);
    let (agent, via_proxy) =
        crate::provider::http::agent_for(&url).map_err(|error| UploadError {
            network: true,
            error,
        })?;
    let mut response = agent
        .post(&url)
        .config()
        .timeout_global(Some(timeout))
        .max_redirects(0)
        .http_status_as_error(false)
        .user_agent(USER_AGENT)
        .build()
        .header("Content-Type", &content_type)
        .header("Origin", origin)
        .header("Referer", &format!("{origin}/"))
        .send(&body[..])
        .map_err(|error| UploadError {
            network: true,
            error: crate::provider::http::proxy_error(&error, via_proxy).unwrap_or_else(|| {
                match error {
                    ureq::Error::Timeout(_) => anyhow!(
                        "{} did not answer in time. Check the network and retry.",
                        engine_name(engine)
                    ),
                    _ => anyhow!(
                        "Could not reach {}. Check the network connection and retry.",
                        engine_name(engine)
                    ),
                }
            }),
        })?;
    let status = response.status().as_u16();
    let location = response
        .headers()
        .get("location")
        .and_then(|value| value.to_str().ok())
        .map(str::to_owned);
    let text = if engine == "yandex" {
        response
            .body_mut()
            .with_config()
            .limit(RESPONSE_LIMIT)
            .read_to_string()
            .unwrap_or_default()
    } else {
        String::new()
    };
    Ok(results_url(
        engine,
        origin,
        status,
        location.as_deref(),
        &text,
    )?)
}

pub fn upload(engine: &str, image: &[u8]) -> Result<String, UploadError> {
    upload_at(engine, origin(engine), image, UPLOAD_TIMEOUT)
}

/// The area as `visual_search_qr` sends it.
fn read_gray(path: &Path) -> Result<qr::Gray> {
    let bytes =
        std::fs::read(path).context("The selected area could not be read. Select it again.")?;
    qr::Gray::from_pgm(&bytes).context("The selected area could not be read. Select it again.")
}

fn read_image(path: &Path) -> Result<Vec<u8>> {
    let file = std::fs::File::open(path)
        .context("The selected area could not be read. Select it again.")?;
    let mut image = Vec::new();
    file.take(IMAGE_LIMIT + 1)
        .read_to_end(&mut image)
        .context("The selected area could not be read. Select it again.")?;
    if image.len() as u64 > IMAGE_LIMIT {
        bail!("The selected area is too large to upload. Select a smaller area.");
    }
    Ok(image)
}

/// The selection file the native overlay wrote for one request. Dropping it deletes the file, so
/// screen fragments never outlive the request, even on errors and cancellation. Only files the
/// overlay names `visual-search-*.png` (or `.pgm`, for QR codes) are deleted.
struct Crop(PathBuf);
impl Crop {
    fn new(path: &str) -> Self {
        Self(PathBuf::from(path))
    }
    fn path(&self) -> &Path {
        &self.0
    }
}
impl Drop for Crop {
    fn drop(&mut self) {
        let ours = self
            .0
            .file_name()
            .and_then(|name| name.to_str())
            .is_some_and(|name| {
                name.starts_with("visual-search-")
                    && (name.ends_with(".png") || name.ends_with(".pgm"))
            });
        if ours {
            let _ = std::fs::remove_file(&self.0);
        }
    }
}

/// Recognized text in reading order: words on one OCR line joined by spaces, lines by newlines.
pub fn join_words(words: &[ocr::Word]) -> String {
    let mut text = String::new();
    let mut line = "";
    for word in words {
        if !text.is_empty() {
            text.push(if line == word.line { ' ' } else { '\n' });
        }
        text.push_str(&word.text);
        line = &word.line;
    }
    text
}

/// Requests in flight: the native id, a ticket and the request's cancellation. Requests with
/// different ids run side by side (one per result in the results panel); a new request with
/// the id of one in flight, or `visual_search_cancel` with that id, cancels it, and its late
/// result is dropped.
type Running = Vec<(Value, u64, Cancellation)>;
static RUNNING: Mutex<Running> = Mutex::new(Vec::new());
static NEXT: AtomicU64 = AtomicU64::new(1);

fn running() -> std::sync::MutexGuard<'static, Running> {
    RUNNING.lock().unwrap_or_else(|error| error.into_inner())
}
fn begin(id: &Value) -> (u64, Cancellation) {
    let ticket = NEXT.fetch_add(1, Ordering::Relaxed);
    let cancel: Cancellation = Arc::new(AtomicBool::new(false));
    let mut running = running();
    running.retain(|(other, _, previous)| {
        let same = other == id;
        if same {
            previous.store(true, Ordering::Relaxed);
        }
        !same
    });
    running.push((id.clone(), ticket, cancel.clone()));
    (ticket, cancel)
}
fn finish(ticket: u64, cancel: &Cancellation) -> bool {
    running().retain(|(_, other, _)| *other != ticket);
    !cancel.load(Ordering::Relaxed)
}
/// Cancels the request with `id`, or every request when `id` is null.
fn cancel(id: &Value) {
    running().retain(|(other, _, cancel)| {
        let matches = id.is_null() || other == id;
        if matches {
            cancel.store(true, Ordering::Relaxed);
        }
        !matches
    });
}

/// Handles native messages whose type starts with `visual_search_`.
pub fn handle(context: &Context, message: &Value) {
    let id = message["id"].clone();
    let emit = context.emit.clone();
    match message["type"].as_str().unwrap_or("") {
        "visual_search_cancel" => cancel(&id),
        "visual_search_upload" => {
            let options = &context.config.modes.visual_search;
            let engine = message["engine"]
                .as_str()
                .filter(|engine| ENGINES.contains(engine))
                .unwrap_or(&options.engine)
                .to_owned();
            let crop = Crop::new(message["path"].as_str().unwrap_or(""));
            let (ticket, cancel) = begin(&id);
            std::thread::spawn(move || {
                if PASTE_ENGINES.contains(&engine.as_str()) {
                    // Nothing is uploaded; the native side copies its own image.
                    drop(crop);
                    if finish(ticket, &cancel) {
                        emit(json!({"type":"visual_search_url", "id":id, "engine":engine,
                            "url":paste_url(&engine), "paste":true}));
                    }
                    return;
                }
                let image = read_image(crop.path());
                drop(crop);
                let result = image
                    .map_err(UploadError::from)
                    .and_then(|image| upload(&engine, &image));
                if !finish(ticket, &cancel) {
                    return;
                }
                emit(match result {
                    Ok(url) => json!({"type":"visual_search_url", "id":id, "engine":engine,
                        "url":url, "paste":false}),
                    Err(error) => json!({"type":"visual_search_error", "id":id, "engine":engine,
                        "text":error.to_string(), "kind":error.kind(),
                        "fallback_url":paste_url(&engine)}),
                });
            });
        }
        "visual_search_qr" => {
            let crop = Crop::new(message["path"].as_str().unwrap_or(""));
            let (ticket, cancel) = begin(&id);
            std::thread::spawn(move || {
                let image = read_gray(crop.path());
                drop(crop);
                let codes = image.map(|image| qr::find(&image, &cancel));
                if !finish(ticket, &cancel) {
                    return;
                }
                emit(match codes {
                    Ok(codes) => json!({"type":"visual_search_qr_codes", "id":id,
                        "codes":codes.iter().map(qr::Code::message).collect::<Vec<_>>()}),
                    Err(error) => json!({"type":"visual_search_error", "id":id,
                        "text":error.to_string()}),
                });
            });
        }
        "visual_search_ocr" => {
            let config: Config = context.config.clone();
            let crop = Crop::new(message["path"].as_str().unwrap_or(""));
            let purpose = message["purpose"].as_str().unwrap_or("search").to_owned();
            let (ticket, cancel) = begin(&id);
            std::thread::spawn(move || {
                let words = ocr::recognize(&config, crop.path(), &cancel);
                drop(crop);
                let result = words.and_then(|words| {
                    let text = join_words(&words);
                    let url = text_search_url(&config.modes.visual_search, &text)?;
                    Ok((text, url))
                });
                if !finish(ticket, &cancel) {
                    return;
                }
                emit(match result {
                    Ok((text, url)) => json!({"type":"visual_search_text", "id":id,
                        "text":text, "url":url, "purpose":purpose}),
                    Err(error) => json!({"type":"visual_search_error", "id":id,
                        "text":error.to_string(), "purpose":purpose}),
                });
            });
        }
        _ => (),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn base64_matches_rfc_4648_vectors() {
        for (input, output) in [
            ("", ""),
            ("f", "Zg=="),
            ("fo", "Zm8="),
            ("foo", "Zm9v"),
            ("foob", "Zm9vYg=="),
            ("fooba", "Zm9vYmE="),
            ("foobar", "Zm9vYmFy"),
        ] {
            assert_eq!(base64(input.as_bytes()), output);
        }
    }

    #[test]
    fn options_reject_unknown_values_and_unsafe_templates() {
        assert!(Options::default().validate().is_ok());
        for change in [
            |o: &mut Options| o.engine = "altavista".into(),
            |o: &mut Options| o.text_engine = "gopher".into(),
            |o: &mut Options| o.action_after_select = "print".into(),
            |o: &mut Options| o.text_engine = "custom".into(),
            |o: &mut Options| o.custom_text_url = "https://example.com/search".into(),
            |o: &mut Options| o.custom_text_url = "file:///etc/passwd?{query}".into(),
            |o: &mut Options| o.custom_text_url = "javascript:alert({query})".into(),
        ] {
            let mut options = Options::default();
            change(&mut options);
            assert!(options.validate().is_err(), "{options:?}");
        }
        let options = Options {
            text_engine: "custom".into(),
            custom_text_url: "https://search.example/?q={query}&lang=en".into(),
            ..Options::default()
        };
        assert!(options.validate().is_ok());
    }

    #[test]
    fn text_search_urls_encode_the_query_for_each_engine() {
        let mut options = Options::default();
        let text = "Grüße &  Co.\n50% #1 a+b";
        let query = "Gr%C3%BC%C3%9Fe%20%26%20Co.%2050%25%20%231%20a%2Bb";
        for (engine, url) in [
            ("google", format!("https://www.google.com/search?q={query}")),
            ("bing", format!("https://www.bing.com/search?q={query}")),
            ("duckduckgo", format!("https://duckduckgo.com/?q={query}")),
            ("yandex", format!("https://yandex.com/search/?text={query}")),
        ] {
            options.text_engine = engine.into();
            assert_eq!(text_search_url(&options, text).unwrap(), url);
        }
        options.text_engine = "custom".into();
        options.custom_text_url = "https://search.example/find?lang=en&q={query}".into();
        assert_eq!(
            text_search_url(&options, "a b").unwrap(),
            "https://search.example/find?lang=en&q=a%20b"
        );
        assert!(text_search_url(&options, " \n ").is_err());
        let long = "word ".repeat(500);
        let url = text_search_url(&Options::default(), &long).unwrap();
        assert!(url.len() < 700 && url.ends_with("word"), "{url}");
    }

    #[test]
    fn redirect_and_json_responses_resolve_to_engine_result_pages() {
        let google = "https://www.google.com/search?vsrid=CP-R&udm=26&lns_mode=un";
        assert_eq!(
            results_url("google", origin("google"), 302, Some(google), "").unwrap(),
            google
        );
        assert_eq!(
            results_url(
                "bing",
                origin("bing"),
                302,
                Some("/images/search?view=detailV2&insightsToken=bcid_X&iss=SBIUPLOADGET"),
                ""
            )
            .unwrap(),
            "https://www.bing.com/images/search?view=detailV2&insightsToken=bcid_X&iss=SBIUPLOADGET"
        );
        let yandex = include_str!("../../tests/fixtures/visual_search/yandex.json");
        assert_eq!(
            results_url("yandex", origin("yandex"), 200, None, yandex).unwrap(),
            "https://yandex.com/images/search?rpt=imageview&cbir_id=9636409%2FouIwyOOP0l6M9ZrPatq1DA1051"
        );
        let legacy = r#"{"blocks":[{"params":{"url":"rpt=imageview&url=x"}}]}"#;
        assert_eq!(
            results_url("yandex", origin("yandex"), 200, None, legacy).unwrap(),
            "https://yandex.com/images/search?rpt=imageview&url=x"
        );
    }

    #[test]
    fn unexpected_responses_have_actionable_errors_and_never_open_other_sites() {
        let consent = "https://consent.google.com/m?continue=https://lens.google.com/v3/upload";
        let error = results_url("google", origin("google"), 302, Some(consent), "").unwrap_err();
        assert!(error.to_string().contains("cookie consent"), "{error}");
        for location in [
            "https://evil.example/search",
            "https://www.google.com.evil.example/",
            "//evil.example/x",
            "javascript:alert(1)",
        ] {
            let error =
                results_url("google", origin("google"), 302, Some(location), "").unwrap_err();
            assert!(error.to_string().contains("did not return a results page"));
        }
        assert!(
            results_url("bing", origin("bing"), 200, None, "<html>")
                .unwrap_err()
                .to_string()
                .contains("upload service may have changed")
        );
        assert!(
            results_url("yandex", origin("yandex"), 200, None, "{\"blocks\":[]}")
                .unwrap_err()
                .to_string()
                .contains("Yandex Images")
        );
        assert!(
            results_url("google", origin("google"), 429, None, "")
                .unwrap_err()
                .to_string()
                .contains("limiting requests")
        );
        assert!(
            results_url("bing", origin("bing"), 503, None, "")
                .unwrap_err()
                .to_string()
                .contains("temporarily unavailable")
        );
    }

    #[test]
    fn google_and_tineye_open_their_paste_pages_without_an_upload() {
        let (sender, receiver) = std::sync::mpsc::channel();
        let sender = Mutex::new(sender);
        let config = Config::default();
        let emit: super::super::Emitter = Arc::new(move |message| {
            let _ = sender.lock().unwrap().send(message);
        });
        let context = Context {
            config: &config,
            resolved: &config,
            emit,
        };
        for (engine, url) in [
            ("google", "https://www.google.com/?olud"),
            ("tineye", "https://tineye.com/"),
        ] {
            // The path does not exist: nothing is read, let alone uploaded. Concurrent tests
            // may cancel the request, which then answers nothing; ask again.
            let reply = (0..20)
                .find_map(|_| {
                    handle(
                        &context,
                        &json!({"type":"visual_search_upload", "id":engine, "engine":engine,
                            "path":"/nonexistent/visual-search-x.png"}),
                    );
                    receiver.recv_timeout(Duration::from_secs(2)).ok()
                })
                .unwrap();
            assert_eq!(reply["type"], "visual_search_url", "{reply}");
            assert_eq!(reply["url"], url);
            assert_eq!(reply["paste"], true);
        }
        assert!(!PASTE_ENGINES.contains(&"bing") && !PASTE_ENGINES.contains(&"yandex"));
    }

    #[test]
    fn ocr_words_join_in_reading_order() {
        let word = |text: &str, line: &str| ocr::Word {
            text: text.into(),
            x: 0,
            y: 0,
            width: 1,
            height: 1,
            line: line.into(),
        };
        assert_eq!(
            join_words(&[word("Hello", "1"), word("Lens", "1"), word("again", "2")]),
            "Hello Lens\nagain"
        );
    }

    #[test]
    fn requests_with_other_ids_run_side_by_side() {
        // Ids of this test only: other tests run requests concurrently.
        let (a, b) = (json!("cancel-test-a"), json!("cancel-test-b"));
        let (first, first_cancel) = begin(&a);
        let (second, second_cancel) = begin(&b);
        assert!(!first_cancel.load(Ordering::Relaxed));
        // The same id again replaces the request in flight.
        let (third, third_cancel) = begin(&a);
        assert!(first_cancel.load(Ordering::Relaxed));
        assert!(!finish(first, &first_cancel));
        cancel(&b);
        assert!(!finish(second, &second_cancel));
        assert!(!third_cancel.load(Ordering::Relaxed));
        assert!(finish(third, &third_cancel));
        let (fourth, fourth_cancel) = begin(&json!(7_000_001));
        cancel(&json!("cancel-test-other"));
        assert!(finish(fourth, &fourth_cancel));
    }

    #[test]
    fn only_bing_and_yandex_results_can_be_reopened() {
        assert!(reopenable(
            "bing",
            "https://www.bing.com/images/search?view=detailV2&insightsToken=bcid_X"
        ));
        assert!(reopenable(
            "yandex",
            "https://yandex.com/images/search?rpt=imageview&cbir_id=1"
        ));
        for (engine, url) in [
            ("google", "https://www.google.com/search?vsrid=X"),
            ("tineye", "https://tineye.com/search/abc"),
            ("bing", "https://evil.example/images/search"),
            ("bing", "javascript:alert(1)"),
            ("yandex", "https://yandex.com.evil.example/images/"),
        ] {
            assert!(!reopenable(engine, url), "{engine} {url}");
        }
    }

    #[test]
    fn selection_files_are_deleted_once_read_whatever_the_outcome() {
        let directory = tempfile::tempdir().unwrap();
        let config = Config::default();
        let emit: super::super::Emitter = Arc::new(|_| ());
        let context = Context {
            config: &config,
            resolved: &config,
            emit,
        };
        let crop = |name: &str| {
            let path = directory.path().join(name);
            std::fs::write(&path, b"not a real PNG").unwrap();
            path
        };
        let gone = |path: &Path| {
            // Workers run on their own threads; a concurrent test may cancel them, which must
            // not keep the file either.
            for _ in 0..200 {
                if !path.exists() {
                    return true;
                }
                std::thread::sleep(Duration::from_millis(50));
            }
            false
        };
        // Paste engines receive nothing from the app, so their crops are deleted at once.
        for engine in PASTE_ENGINES {
            let pasted = crop(&format!("visual-search-{engine}.png"));
            handle(
                &context,
                &json!({"type":"visual_search_upload", "id":1, "engine":engine,
                    "path":pasted.to_str().unwrap()}),
            );
            assert!(gone(&pasted), "{engine}");
        }
        // Recognition fails on this file, then the crop is deleted; cancelling changes nothing.
        let unreadable = crop("visual-search-unreadable.png");
        handle(
            &context,
            &json!({"type":"visual_search_ocr", "id":2, "purpose":"search",
                "path":unreadable.to_str().unwrap()}),
        );
        handle(&context, &json!({"type":"visual_search_cancel", "id":2}));
        assert!(gone(&unreadable));
        // Paths that are not the overlay's crops are never deleted.
        let other = crop("holiday.png");
        handle(
            &context,
            &json!({"type":"visual_search_upload", "id":3, "engine":"tineye",
                "path":other.to_str().unwrap()}),
        );
        std::thread::sleep(Duration::from_millis(200));
        assert!(other.exists());
    }
}
