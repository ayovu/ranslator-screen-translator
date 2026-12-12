//! Lingva Translate: an open-source front end that forwards text to Google. The text is a
//! path segment, so requests are kept short; instances are configurable because public
//! ones come and go.
use super::{Fetched, chunk, google, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Result, bail};
use serde_json::Value;

/// Kept so that existing settings without a URL behave as before; when it is down, the error
/// names it and suggests another server or Google Translate.
pub const DEFAULT_ENDPOINT: &str = "https://lingva.ml";
/// Source bytes per request; percent-encoding can triple this in the URL.
pub const CHUNK_BYTES: usize = 1000;
const NAME: &str = "The Lingva instance";

/// Percent-encodes everything except RFC 3986 unreserved characters, including `/`.
pub fn encode_segment(text: &str) -> String {
    let mut encoded = String::with_capacity(text.len() * 3);
    for byte in text.bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'.' | b'_' | b'~') {
            encoded.push(byte as char);
        } else {
            encoded.push_str(&format!("%{byte:02X}"));
        }
    }
    encoded
}

/// Public instances, the default included, often go down or sit behind bot checks, so a
/// failing server is named with what to do instead of a generic retry hint.
pub fn failure(base: &str, error: ureq::Error) -> anyhow::Error {
    let host = base
        .parse::<ureq::http::Uri>()
        .ok()
        .and_then(|uri| uri.host().map(str::to_owned))
        .unwrap_or_else(|| base.to_owned());
    match error {
        ureq::Error::StatusCode(429 | 500..=599)
        | ureq::Error::HostNotFound
        | ureq::Error::ConnectionFailed
        | ureq::Error::Io(_)
        | ureq::Error::Timeout(_) => anyhow::anyhow!(
            "The Lingva server {host} is not responding. Choose another Lingva server in Settings → Translation, or use Google Translate, which Lingva uses behind the scenes."
        ),
        ureq::Error::StatusCode(403) => anyhow::anyhow!(
            "The Lingva server {host} refused the request, possibly with a bot check. Choose another Lingva server in Settings → Translation, or use Google Translate, which Lingva uses behind the scenes."
        ),
        other => http::service_error(NAME, other),
    }
}

pub fn parse(value: &Value) -> Result<(String, Option<String>)> {
    let Some(text) = value["translation"]
        .as_str()
        .filter(|text| !text.trim().is_empty())
    else {
        bail!(
            "The Lingva instance returned no translation. It may be overloaded; try another instance URL. {}",
            http::SUGGESTION
        );
    };
    let detected = value["info"]["detectedSource"]
        .as_str()
        .map(language::normalize);
    Ok((text.into(), detected))
}

pub(crate) fn translate(
    config: &Config,
    timeout: u64,
    text: &str,
    source: Option<&str>,
    target: &str,
    cancel: &Cancellation,
) -> Result<Fetched> {
    let base = match config.endpoint.trim().trim_end_matches('/') {
        "" => DEFAULT_ENDPOINT,
        configured => configured,
    };
    super::validate_endpoint(base)?;
    let source = source.map_or_else(|| "auto".to_owned(), google::code);
    let target = google::code(target);
    let mut detected = None;
    let translated = chunk::translate(text, CHUNK_BYTES, chunk::Measure::Bytes, cancel, |piece| {
        let url = format!(
            "{base}/api/v1/{}/{}/{}",
            encode_segment(&source),
            encode_segment(&target),
            encode_segment(piece)
        );
        let (agent, via_proxy) = http::agent_for(&url)?;
        let response = http::send_proxied(
            via_proxy,
            cancel,
            || {
                agent
                    .get(&url)
                    .config()
                    .timeout_global(Some(std::time::Duration::from_secs(timeout)))
                    .build()
                    .call()
            },
            |error| failure(base, error),
        )?;
        let (text, language) = parse(&http::read_json(NAME, response)?)?;
        detected = detected.take().or(language);
        Ok(text)
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
