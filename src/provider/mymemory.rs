//! MyMemory (Translated). Limits: 500 bytes of `q` per request, a concrete source language
//! (`auto` is rejected; `autodetect` is accepted), and a small anonymous daily quota that an
//! optional contact address (`de=`) raises. Failures are often reported in the body of an
//! HTTP 200 response, sometimes in place of the translated text, with `responseStatus` given
//! as a number or a string.
use super::{Fetched, chunk, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Result, bail};
use serde_json::Value;

pub const DEFAULT_ENDPOINT: &str = "https://api.mymemory.translated.net/get";
pub const CHUNK_BYTES: usize = 500;
/// Roughly the anonymous daily quota; longer passages would fail part-way.
pub const MAX_BYTES: usize = 6000;
/// Each 500-byte request is small; a stuck one should not look like a hang.
pub const TIMEOUT_SECONDS: u64 = 20;
const NAME: &str = "MyMemory";

/// `wait` is MyMemory's own "NEXT AVAILABLE IN …" interval, when it reported one.
fn quota(wait: Option<String>) -> anyhow::Error {
    let wait = wait
        .map(|wait| format!(" It resets in {wait}."))
        .unwrap_or_default();
    anyhow::anyhow!(
        "MyMemory's free daily quota is used up for this network.{wait} Add an email address in Settings → Translation to raise it, or choose Google Translate or another provider."
    )
}

/// Extracts e.g. "10 hours 05 minutes 07 seconds" from MyMemory's quota warning.
fn reset_interval(message: &str) -> Option<String> {
    let rest = message.split("NEXT AVAILABLE IN").nth(1)?;
    let words: Vec<&str> = rest
        .split_whitespace()
        .take_while(|word| {
            word.chars().all(|c| c.is_ascii_digit())
                || matches!(
                    word.trim_end_matches(['.', ',']),
                    "HOUR" | "HOURS" | "MINUTE" | "MINUTES" | "SECOND" | "SECONDS"
                )
        })
        .collect();
    (!words.is_empty()).then(|| words.join(" ").trim_end_matches(['.', ',']).to_lowercase())
}

/// Returns the translated text, or an actionable error for MyMemory's in-body failures.
pub fn parse(value: &Value) -> Result<String> {
    parse_with_language(value).map(|(text, _)| text)
}

/// Like [`parse`], also returning the language MyMemory detected for an `autodetect` pair.
pub fn parse_with_language(value: &Value) -> Result<(String, Option<String>)> {
    let status = value["responseStatus"]
        .as_i64()
        .or_else(|| value["responseStatus"].as_str()?.trim().parse().ok());
    let translated = value["responseData"]["translatedText"]
        .as_str()
        .unwrap_or_default();
    let details = value["responseDetails"].as_str().unwrap_or_default();
    let message = format!("{details} {translated}").to_uppercase();
    if value["quotaFinished"].as_bool() == Some(true)
        || message.contains("MYMEMORY WARNING")
        || message.contains("USED ALL AVAILABLE FREE TRANSLATIONS")
        || status == Some(429)
    {
        return Err(quota(reset_interval(&message)));
    }
    if status != Some(200) {
        if message.contains("QUERY LENGTH LIMIT") {
            bail!(
                "MyMemory rejected the passage as too long (500 bytes per request). Select less text, or choose Google Translate in Settings → Translation."
            );
        }
        if message.contains("DISTINCT LANGUAGES") {
            bail!(
                "The source and target languages are the same. Choose another target language, or the correct source language on the translation card."
            );
        }
        if message.contains("INVALID")
            && (message.contains("LANGUAGE") || message.contains("LANGPAIR"))
        {
            bail!(
                "MyMemory does not support this language pair. Choose the source language on the translation card, or choose Google Translate in Settings → Translation."
            );
        }
        if message.contains("EMAIL") {
            bail!(
                "MyMemory rejected the email address. Correct or remove it in Settings → Translation."
            );
        }
        bail!(
            "MyMemory could not translate this text{}. Retry later, or choose Google Translate or another provider in Settings → Translation.",
            status
                .map(|code| format!(" (status {code})"))
                .unwrap_or_default()
        );
    }
    if translated.trim().is_empty() {
        bail!("MyMemory returned no translation. {}", http::SUGGESTION);
    }
    let detected = value["responseData"]["detectedLanguage"]
        .as_str()
        .filter(|code| !code.is_empty())
        .map(language::normalize);
    Ok((translated.into(), detected))
}

pub(crate) fn translate(
    config: &Config,
    agent: &ureq::Agent,
    text: &str,
    source: Option<&str>,
    target: &str,
    cancel: &Cancellation,
) -> Result<Fetched> {
    if source == Some(target) {
        bail!(
            "The source and target languages are the same. Choose another target language, or the correct source language on the translation card."
        );
    }
    if text.len() > MAX_BYTES {
        bail!(
            "MyMemory's free service allows only a few thousand characters per day. Select less text, or choose Google Translate or another provider in Settings → Translation."
        );
    }
    let endpoint = config
        .service_endpoints
        .get("mymemory")
        .map_or(DEFAULT_ENDPOINT, String::as_str);
    super::validate_endpoint(endpoint)?;
    // `auto` is rejected; `autodetect` lets the service detect text we could not.
    let pair = format!("{}|{target}", source.unwrap_or("autodetect"));
    let email = config.email.trim();
    let mut detected = None;
    let translated = chunk::translate(text, CHUNK_BYTES, chunk::Measure::Bytes, cancel, |piece| {
        let response = http::send_with(
            cancel,
            || {
                let mut request = agent
                    .get(endpoint)
                    .query("q", piece)
                    .query("langpair", &pair);
                if !email.is_empty() {
                    request = request.query("de", email);
                }
                request.call()
            },
            |error| match error {
                ureq::Error::StatusCode(429) => quota(None),
                other => http::service_error(NAME, other),
            },
        )?;
        let (text, language) = parse_with_language(&http::read_json(NAME, response)?)?;
        detected = detected.take().or(language);
        Ok(text)
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
