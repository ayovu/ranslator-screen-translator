//! Lingva Translate: an open-source front end that forwards text to Google. The text is a
//! path segment, so requests are kept short; instances are configurable because public
//! ones come and go.
use super::{Fetched, chunk, google, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Result, bail};
use serde_json::Value;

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
    agent: &ureq::Agent,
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
        let response = http::send(NAME, cancel, || agent.get(&url).call())?;
        let (text, language) = parse(&http::read_json(NAME, response)?)?;
        detected = detected.take().or(language);
        Ok(text)
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
