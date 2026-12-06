//! Yandex Translate through the keyless endpoint Yandex Browser uses to translate pages:
//! `GET browser.translate.yandex.net/api/v1/tr.json/translate?srv=yabrowser&format=html&
//! lang={source-}target&id={session}-0-0&text=…&text=…`. The session is a random ID made once
//! per run, as the browser does; nothing is scraped from a web page.
//!
//! Answers: `{"code":200,"lang":"en-ru","text":["…","…"]}`, one translation per `text`, with
//! the detected pair in `lang` when only a target was given. Only `format=html` is accepted
//! (`text`/`plain` answer 413), so text is HTML-escaped on the way in and unescaped on the way
//! out, and every line is sent as its own `text` so line breaks survive. POST answers 405, so
//! text travels in the URL and pieces are kept short.
//!
//! Like Google, Yandex answers suspicious networks with a CAPTCHA (`/showcaptcha`) or a 403/429.
//! Such a block makes Automatic mode leave Yandex alone for [`http::BLOCK_PAUSE`].
use super::{Fetched, chunk, http};
use crate::{
    config::Config,
    language,
    process::{self, Cancellation},
};
use anyhow::{Result, bail};
use serde_json::Value;
use std::{
    hash::{BuildHasher, Hasher},
    sync::LazyLock,
    time::{Duration, SystemTime},
};

pub const DEFAULT_ENDPOINT: &str = "https://browser.translate.yandex.net/api/v1/tr.json/translate";
/// Source bytes per request. Text is percent-encoded into the URL, which can triple its size.
pub const CHUNK_BYTES: usize = 1500;
const NAME: &str = "Yandex Translate";

/// Redirects are never followed, so a CAPTCHA redirect is seen instead of fetching that page.
static AGENT: LazyLock<ureq::Agent> = LazyLock::new(|| {
    ureq::Agent::config_builder()
        .max_redirects(0)
        .http_status_as_error(false)
        .build()
        .into()
});
/// A random 32-digit hexadecimal session ID for this run, like Yandex Browser's.
static SESSION: LazyLock<String> = LazyLock::new(|| {
    let mut id = String::new();
    for salt in 0..2u64 {
        let mut hasher = std::collections::hash_map::RandomState::new().build_hasher();
        hasher.write_u64(salt);
        hasher.write_u128(
            SystemTime::now()
                .duration_since(SystemTime::UNIX_EPOCH)
                .map_or(0, |time| time.as_nanos()),
        );
        hasher.write_u32(std::process::id());
        id.push_str(&format!("{:016x}", hasher.finish()));
    }
    id
});

pub(crate) fn blocked() -> anyhow::Error {
    anyhow::anyhow!(
        "Yandex Translate is temporarily limiting requests from your network. Try again later, or choose another provider."
    )
}

/// Whether a response is Yandex's anti-robot block: a redirect to its CAPTCHA page, that page
/// itself, or a refusal (403/429, or the same codes in the JSON body) of this keyless client.
pub fn is_block(status: u16, location: Option<&str>, body: &str) -> bool {
    if (300..400).contains(&status) {
        return location.is_some_and(|url| url.contains("captcha"));
    }
    if matches!(status, 403 | 429) {
        return true;
    }
    if let Ok(value) = serde_json::from_str::<Value>(body) {
        return matches!(value["code"].as_u64(), Some(401 | 402 | 403 | 429));
    }
    body.to_ascii_lowercase().contains("captcha")
}

/// Yandex names languages by ISO 639-1 code, without region or script subtags.
pub fn code(language: &str) -> String {
    language::normalize(language)
}

/// Escapes text for `format=html`, which would otherwise read `<`, `>` and `&` as markup.
pub fn escape(text: &str) -> String {
    let mut escaped = String::with_capacity(text.len());
    for character in text.chars() {
        match character {
            '&' => escaped.push_str("&amp;"),
            '<' => escaped.push_str("&lt;"),
            '>' => escaped.push_str("&gt;"),
            other => escaped.push(other),
        }
    }
    escaped
}

/// Decodes the character references an HTML answer may contain. Unknown ones stay as they are.
pub fn unescape(text: &str) -> String {
    let mut output = String::with_capacity(text.len());
    let mut rest = text;
    while let Some(start) = rest.find('&') {
        output.push_str(&rest[..start]);
        rest = &rest[start..];
        let decoded = rest.find(';').filter(|end| *end <= 10).and_then(|end| {
            let name = &rest[1..end];
            let character = match name {
                "amp" => Some('&'),
                "lt" => Some('<'),
                "gt" => Some('>'),
                // An escape: a quote literal would confuse scripts/extract-rust-messages.py.
                "quot" => Some('\u{22}'),
                "apos" => Some('\''),
                "nbsp" => Some('\u{a0}'),
                _ => name
                    .strip_prefix("#x")
                    .or_else(|| name.strip_prefix("#X"))
                    .map(|hex| u32::from_str_radix(hex, 16))
                    .or_else(|| name.strip_prefix('#').map(str::parse::<u32>))
                    .and_then(Result::ok)
                    .and_then(char::from_u32),
            }?;
            Some((character, end + 1))
        });
        match decoded {
            Some((character, length)) => {
                output.push(character);
                rest = &rest[length..];
            }
            None => {
                output.push('&');
                rest = &rest[1..];
            }
        }
    }
    output.push_str(rest);
    output
}

/// The translations of a `tr.json/translate` answer, one per `text` sent, and the detected
/// source language from `lang` (`"en-ru"`).
pub fn parse(value: &Value, expected: usize) -> Result<(Vec<String>, Option<String>)> {
    let texts: Option<Vec<String>> = value["text"].as_array().map(|items| {
        items
            .iter()
            .filter_map(Value::as_str)
            .map(unescape)
            .collect()
    });
    let Some(texts) = texts.filter(|texts| texts.len() == expected) else {
        return Err(http::unexpected(NAME));
    };
    if texts.iter().all(|text| text.trim().is_empty()) {
        bail!(
            "Yandex Translate returned no translation. Retry, or choose another provider in Settings → Translation."
        );
    }
    let detected = value["lang"]
        .as_str()
        .and_then(|pair| pair.split_once('-'))
        .map(|(source, _)| source)
        .filter(|source| !source.is_empty())
        .map(language::normalize);
    Ok((texts, detected))
}

/// The error for a refused request that is not a block, from the status or the JSON `code`.
fn refusal(code: u16) -> anyhow::Error {
    match code {
        501 => anyhow::anyhow!(
            "Yandex Translate does not support this language pair. Choose another target language, or another provider in Settings → Translation."
        ),
        422 => anyhow::anyhow!(
            "Yandex Translate could not translate this text. Retry, or choose another provider in Settings → Translation."
        ),
        other => http::service_error(NAME, ureq::Error::StatusCode(other)),
    }
}

/// Sends the lines of one piece in one request and returns their translations.
fn request(
    endpoint: &str,
    lang: &str,
    lines: &[&str],
    timeout: u64,
    cancel: &Cancellation,
) -> Result<(Vec<String>, Option<String>)> {
    let mut response = http::send(NAME, cancel, || {
        let mut request = AGENT
            .get(endpoint)
            .config()
            .timeout_global(Some(Duration::from_secs(timeout)))
            .build()
            .query("translateMode", "context")
            .query("format", "html")
            .query("srv", "yabrowser")
            .query("lang", lang)
            .query("id", format!("{}-0-0", SESSION.as_str()));
        for line in lines {
            request = request.query("text", escape(line));
        }
        // Client errors explain themselves in the body; server errors are retried once.
        http::keep_status(request.call(), |status| status < 500)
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
    if is_block(status, location.as_deref(), &body) {
        http::set_blocked(endpoint, true);
        return Err(blocked());
    }
    let value: Option<Value> = serde_json::from_str(&body).ok();
    let code = value
        .as_ref()
        .and_then(|value| value["code"].as_u64())
        .and_then(|code| u16::try_from(code).ok())
        .unwrap_or(status);
    let Some(value) = value.filter(|_| (200..300).contains(&status)) else {
        // An unexplained redirect or page, or an error status with or without a JSON code.
        return Err(if status < 400 {
            http::unexpected(NAME)
        } else {
            refusal(code)
        });
    };
    if code != 200 {
        return Err(refusal(code));
    }
    let parsed = parse(&value, lines.len())?;
    http::set_blocked(endpoint, false);
    Ok(parsed)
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
        .get("yandex")
        .map_or(DEFAULT_ENDPOINT, String::as_str);
    super::validate_endpoint(endpoint)?;
    // Automatic mode moves on to the next engine without adding to the block.
    if config.automatic && http::recently_blocked(endpoint) {
        return Err(blocked());
    }
    // Only a target asks Yandex to detect the source and report it in `lang`.
    let lang = match source {
        Some(source) => format!("{}-{}", code(source), code(target)),
        None => code(target),
    };
    let mut detected = None;
    let translated = chunk::translate(text, CHUNK_BYTES, chunk::Measure::Bytes, cancel, |piece| {
        let lines: Vec<&str> = piece.split('\n').collect();
        let wanted: Vec<&str> = lines
            .iter()
            .map(|line| line.trim())
            .filter(|line| !line.is_empty())
            .collect();
        let (translations, language) =
            request(endpoint, &lang, &wanted, config.timeout_seconds, cancel)?;
        detected = detected.take().or(language);
        // Each line keeps its own surrounding whitespace; empty lines stay empty.
        let mut translations = translations.into_iter();
        let rebuilt: Vec<String> = lines
            .iter()
            .map(|line| {
                let core = line.trim();
                if core.is_empty() {
                    return (*line).to_owned();
                }
                let leading = &line[..line.len() - line.trim_start().len()];
                let trailing = &line[line.trim_end().len()..];
                let translation = translations.next().unwrap_or_default();
                format!("{leading}{}{trailing}", translation.trim())
            })
            .collect();
        Ok(rebuilt.join("\n"))
    })?;
    Ok(Fetched {
        text: translated,
        detected,
    })
}
