//! MyMemory (Translated). Limits: 500 bytes of `q` per request, a concrete source language
//! (`auto` is rejected; `autodetect` is accepted), and a daily quota of 5000 characters
//! (50000 with a contact address in `de=`). Failures are often reported in the body of an
//! HTTP 200 response, sometimes in place of the translated text, with `responseStatus` given
//! as a number or a string; an exhausted quota comes as HTTP 429 with the same JSON body.
use super::{Fetched, chunk, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Result, bail};
use serde_json::Value;

pub const DEFAULT_ENDPOINT: &str = "https://api.mymemory.translated.net/get";
/// MyMemory's per-request limit on `q`.
pub const CHUNK_BYTES: usize = 500;
/// The anonymous daily quota in characters; a longer passage would fail part-way.
pub const MAX_CHARS: usize = 5000;
/// The daily quota with a contact address.
pub const MAX_CHARS_WITH_EMAIL: usize = 50_000;
/// Each 500-byte request is small; a stuck one should not look like a hang.
pub const TIMEOUT_SECONDS: u64 = 20;
const NAME: &str = "MyMemory";

/// `wait` is MyMemory's own "NEXT AVAILABLE IN …" interval as hours and minutes, when it
/// reported one.
fn quota(wait: Option<(u64, u64)>) -> anyhow::Error {
    match wait {
        Some((hours, minutes)) => anyhow::anyhow!(
            "MyMemory's free daily quota is used up for this network. It resets in {hours} h {minutes} min. Add an email address in Settings → Translation to raise it, or choose Google Translate or another provider."
        ),
        None => anyhow::anyhow!(
            "MyMemory's free daily quota is used up for this network. Add an email address in Settings → Translation to raise it, or choose Google Translate or another provider."
        ),
    }
}

/// Reads e.g. "NEXT AVAILABLE IN  10 HOURS 05 MINUTES 07 SECONDS" from an upper-cased quota
/// warning as (10, 5); seconds are dropped.
fn reset_interval(message: &str) -> Option<(u64, u64)> {
    let rest = message.split("NEXT AVAILABLE IN").nth(1)?;
    let words: Vec<&str> = rest.split_whitespace().collect();
    let (mut hours, mut minutes, mut found) = (0, 0, false);
    for pair in words.chunks(2) {
        let [number, unit] = pair else { break };
        let Ok(number) = number.parse::<u64>() else {
            break;
        };
        match unit.trim_end_matches(['.', ',']) {
            "HOUR" | "HOURS" => hours = number,
            "MINUTE" | "MINUTES" => minutes = number,
            "SECOND" | "SECONDS" => {}
            _ => break,
        }
        found = true;
    }
    found.then_some((hours, minutes))
}

/// Upper-cased failure text MyMemory reports in the details and in place of the translation.
fn failure_text(value: &Value) -> String {
    let translated = value["responseData"]["translatedText"]
        .as_str()
        .unwrap_or_default();
    let details = value["responseDetails"].as_str().unwrap_or_default();
    format!("{details} {translated}").to_uppercase()
}

/// The error for an HTTP 429 response, with the reset time from its body when readable.
pub fn quota_error(body: Option<&Value>) -> anyhow::Error {
    quota(body.and_then(|value| reset_interval(&failure_text(value))))
}

/// Characters MyMemory translates per day, which depends on whether an email address is set.
pub fn daily_limit(email: &str) -> usize {
    if email.trim().is_empty() {
        MAX_CHARS
    } else {
        MAX_CHARS_WITH_EMAIL
    }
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
    let message = failure_text(value);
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
    timeout: u64,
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
    let email = config.email.trim();
    if text.chars().count() > daily_limit(email) {
        if email.is_empty() {
            bail!(
                "MyMemory translates only 5000 characters per day without an email address. Select less text, add an email address in Settings → Translation, or choose Google Translate."
            );
        }
        bail!(
            "MyMemory translates at most 50000 characters per day. Select less text, or choose Google Translate or another provider in Settings → Translation."
        );
    }
    let endpoint = config
        .service_endpoints
        .get("mymemory")
        .map_or(DEFAULT_ENDPOINT, String::as_str);
    super::validate_endpoint(endpoint)?;
    // `auto` is rejected; `autodetect` lets the service detect text we could not.
    let pair = format!("{}|{target}", source.unwrap_or("autodetect"));
    let mut detected = None;
    let translated = chunk::translate(text, CHUNK_BYTES, chunk::Measure::Bytes, cancel, |piece| {
        let (agent, via_proxy) = http::agent_for(endpoint)?;
        let response = http::send_proxied(
            via_proxy,
            cancel,
            || {
                let mut request = agent
                    .get(endpoint)
                    .config()
                    .timeout_global(Some(std::time::Duration::from_secs(timeout)))
                    .http_status_as_error(false)
                    .build()
                    .query("q", piece)
                    .query("langpair", &pair);
                if !email.is_empty() {
                    request = request.query("de", email);
                }
                // The 429 body says when the quota resets.
                http::keep_status(request.call(), |status| status == 429)
            },
            |error| match error {
                ureq::Error::StatusCode(429) => quota(None),
                other => http::service_error(NAME, other),
            },
        )?;
        if response.status() == 429 {
            return Err(quota_error(http::read_json(NAME, response).ok().as_ref()));
        }
        let (text, language) = parse_with_language(&http::read_json(NAME, response)?)?;
        detected = detected.take().or(language);
        Ok(text)
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
