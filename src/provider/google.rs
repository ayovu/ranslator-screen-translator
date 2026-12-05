//! Google Translate through the keyless `translate_a/single?client=gtx` endpoint used by
//! Crow Translate and Translate Shell. Text goes in a form body so long passages do not
//! inflate the URL; the service still limits each request to about 5000 characters.
use super::{Fetched, chunk, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Context, Result};
use serde_json::Value;

pub const DEFAULT_ENDPOINT: &str = "https://translate.googleapis.com/translate_a/single";
/// Characters per request, below the service's ~5000 limit.
pub const CHUNK_CHARS: usize = 4500;
const NAME: &str = "Google Translate";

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
    agent: &ureq::Agent,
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
    let source = source.map_or_else(|| "auto".to_owned(), code);
    let target = code(target);
    let mut detected = None;
    let translated = chunk::translate(text, CHUNK_CHARS, chunk::Measure::Chars, cancel, |piece| {
        let response = http::send(NAME, cancel, || {
            agent
                .post(endpoint)
                .query("client", "gtx")
                .query("sl", &source)
                .query("tl", &target)
                .query("dt", "t")
                .query("ie", "UTF-8")
                .query("oe", "UTF-8")
                .send_form([("q", piece)])
        })?;
        let (text, language) = parse(&http::read_json(NAME, response)?)?;
        detected = detected.take().or(language);
        Ok(text)
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
