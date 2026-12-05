//! Google Translate through the keyless `translate_a/single?client=gtx` endpoint used by
//! Crow Translate and Translate Shell. Text goes in a form body so long passages do not
//! inflate the URL; the service still limits each request to about 5000 characters.
//!
//! When Google sees "unusual traffic" from a network it answers every endpoint, keyed or not,
//! with a redirect to `www.google.com/sorry/…` (a CAPTCHA page), sometimes with that page
//! itself as a 429 or 200 response. The block covers the whole network, so other public
//! endpoints (`translate_a/t`, `clients5…/translate_a/t`, `translate.google.com/m`) are
//! blocked at the same time and are not worth trying. After a block, Automatic mode and
//! dictionary lookups leave Google alone for [`BLOCK_PAUSE`] instead of extending it; an
//! explicitly chosen Google provider still tries, so Retry shows when the block is over.
use super::{Fetched, chunk, http};
use crate::{
    config::Config,
    language,
    process::{self, Cancellation},
};
use anyhow::{Context, Result};
use serde_json::Value;
use std::{
    sync::{LazyLock, Mutex},
    time::{Duration, Instant},
};

pub const DEFAULT_ENDPOINT: &str = "https://translate.googleapis.com/translate_a/single";
/// Characters per request, below the service's ~5000 limit.
pub const CHUNK_CHARS: usize = 4500;
const NAME: &str = "Google Translate";
/// How long Automatic mode and dictionary lookups skip an endpoint that reported a block.
pub const BLOCK_PAUSE: Duration = Duration::from_secs(5 * 60);

/// One agent for every Google request, so repeated translations and dictionary lookups reuse
/// the TLS connection. Timeouts are set per request; redirects are never followed, so a
/// `/sorry/` redirect is seen instead of fetching the CAPTCHA page.
static AGENT: LazyLock<ureq::Agent> = LazyLock::new(|| {
    ureq::Agent::config_builder()
        .max_redirects(0)
        .http_status_as_error(false)
        .build()
        .into()
});
/// Endpoints that recently answered with a block, and when.
static BLOCKED: Mutex<Vec<(String, Instant)>> = Mutex::new(Vec::new());

pub(crate) fn blocked() -> anyhow::Error {
    anyhow::anyhow!(
        "Google is temporarily limiting requests from your network (\"unusual traffic\"). Try again later, or choose another provider."
    )
}

/// Whether a response is Google's "unusual traffic" block: a redirect to its `/sorry/` page,
/// or that page served directly. A JSON body is an answer, even one that quotes the phrase.
pub fn is_block(status: u16, location: Option<&str>, body: &str) -> bool {
    if (300..400).contains(&status) {
        return location.is_some_and(|url| url.contains("/sorry/"));
    }
    if serde_json::from_str::<Value>(body).is_ok() {
        return false;
    }
    let body = body.to_ascii_lowercase();
    body.contains("unusual traffic") || body.contains("/sorry/")
}

/// Whether `endpoint` reported a block less than [`BLOCK_PAUSE`] ago.
pub fn recently_blocked(endpoint: &str) -> bool {
    let mut blocked = BLOCKED.lock().unwrap_or_else(|poison| poison.into_inner());
    blocked.retain(|(_, since)| since.elapsed() < BLOCK_PAUSE);
    blocked.iter().any(|(url, _)| url == endpoint)
}

fn set_blocked(endpoint: &str, now: bool) {
    let mut blocked = BLOCKED.lock().unwrap_or_else(|poison| poison.into_inner());
    blocked.retain(|(url, _)| url != endpoint);
    if now {
        blocked.push((endpoint.into(), Instant::now()));
    }
}

/// Sends `text` in a form body to a `translate_a/single` endpoint with the `client=gtx`
/// parameters plus `query`, and returns the JSON answer. Blocks get their own message.
pub(crate) fn request(
    endpoint: &str,
    query: &[(&str, &str)],
    text: &str,
    timeout: u64,
    cancel: &Cancellation,
) -> Result<Value> {
    let mut response = http::send(NAME, cancel, || {
        let mut request = AGENT
            .post(endpoint)
            .config()
            .timeout_global(Some(Duration::from_secs(timeout)))
            .build()
            .query("client", "gtx");
        for (key, value) in query {
            request = request.query(*key, *value);
        }
        let result = request
            .query("ie", "UTF-8")
            .query("oe", "UTF-8")
            .send_form([("q", text)]);
        // Google serves its block page with these statuses; the body tells them apart.
        http::keep_status(result, |status| matches!(status, 403 | 429))
    })?;
    let status = response.status().as_u16();
    let location = response
        .headers()
        .get("location")
        .and_then(|value| value.to_str().ok())
        .map(str::to_owned);
    let body = response
        .body_mut()
        .with_config()
        .limit(process::OUTPUT_LIMIT)
        .read_to_string()
        .map_err(|_| http::unexpected(NAME))?;
    if status < 300
        && let Ok(value) = serde_json::from_str(&body)
    {
        set_blocked(endpoint, false);
        return Ok(value);
    }
    if is_block(status, location.as_deref(), &body) {
        set_blocked(endpoint, true);
        return Err(blocked());
    }
    if status >= 400 {
        return Err(http::service_error(NAME, ureq::Error::StatusCode(status)));
    }
    Err(http::unexpected(NAME))
}

/// Google uses region subtags for Chinese; other ISO 639-1 codes are accepted as-is.
pub fn code(language: &str) -> String {
    match language {
        "zh" => "zh-CN".into(),
        other => other.into(),
    }
}

/// Extracts the translation and the detected source language from a `dt=t` response:
/// `[[["translated","source",…],…],null,"en",…]`.
pub fn parse(value: &Value) -> Result<(String, Option<String>)> {
    let segments = value
        .get(0)
        .and_then(Value::as_array)
        .context("Google Translate returned no translation. Retry, or choose another provider in Settings → Translation.")?;
    let text: String = segments
        .iter()
        .filter_map(|segment| segment.get(0).and_then(Value::as_str))
        .collect();
    if text.trim().is_empty() {
        anyhow::bail!(
            "Google Translate returned no translation. Retry, or choose another provider in Settings → Translation."
        );
    }
    let detected = value
        .get(2)
        .and_then(Value::as_str)
        .filter(|code| !code.is_empty())
        .map(language::normalize);
    Ok((text, detected))
}

pub(crate) fn translate(
    config: &Config,
    text: &str,
    source: Option<&str>,
    target: &str,
    cancel: &Cancellation,
) -> Result<Fetched> {
    let endpoint = config
        .service_endpoints
        .get("google")
        .map_or(DEFAULT_ENDPOINT, String::as_str);
    super::validate_endpoint(endpoint)?;
    // Automatic mode moves on to the next engine without adding to the block.
    if config.automatic && recently_blocked(endpoint) {
        return Err(blocked());
    }
    let source = source.map_or_else(|| "auto".to_owned(), code);
    let target = code(target);
    let mut detected = None;
    let translated = chunk::translate(text, CHUNK_CHARS, chunk::Measure::Chars, cancel, |piece| {
        let query = [("sl", source.as_str()), ("tl", &target), ("dt", "t")];
        let value = request(endpoint, &query, piece, config.timeout_seconds, cancel)?;
        let (text, language) = parse(&value)?;
        detected = detected.take().or(language);
        Ok(text)
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
