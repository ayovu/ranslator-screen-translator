//! LibreTranslate: a self-hostable service at a user-supplied URL. Servers explain refusals
//! in a JSON `error` field (e.g. libretranslate.com asks for an API key with HTTP 400), so
//! that explanation is shown instead of a generic status message.
use super::{Fetched, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Context, Result};
use serde_json::{Value, json};

const NAME: &str = "LibreTranslate";
/// Longest server explanation shown; longer ones are cut at a character boundary.
const ERROR_CHARS: usize = 200;

/// The error for a refused request, from the server's JSON body when it has one. `key` is
/// the configured API key: it tells "key required" from "key rejected" and is never echoed.
pub fn refusal(status: u16, body: Option<&Value>, key: &str) -> anyhow::Error {
    let explanation = body
        .and_then(|value| value["error"].as_str())
        .map(|text| {
            let mut text = text.split_whitespace().collect::<Vec<_>>().join(" ");
            let key = key.trim();
            if !key.is_empty() {
                text = text.replace(key, "…");
            }
            match text.char_indices().nth(ERROR_CHARS) {
                Some((end, _)) => format!("{}…", &text[..end]),
                None => text,
            }
        })
        .filter(|text| !text.is_empty());
    let Some(explanation) = explanation else {
        return http::service_error(NAME, ureq::Error::StatusCode(status));
    };
    let lower = explanation.to_lowercase();
    if lower.contains("api key") || lower.contains("api_key") || lower.contains("apikey") {
        if key.trim().is_empty() {
            return anyhow::anyhow!(
                "This LibreTranslate server requires an API key ({explanation}). Enter the key in Settings → Translation, or choose Google Translate or another provider."
            );
        }
        return anyhow::anyhow!(
            "This LibreTranslate server rejected the API key ({explanation}). Check the key in Settings → Translation, or choose another provider."
        );
    }
    anyhow::anyhow!(
        "LibreTranslate refused the request: {explanation}. Check the server URL and languages in Settings → Translation, or choose another provider."
    )
}

pub fn parse(value: &Value) -> Result<(String, Option<String>)> {
    let text = value["translatedText"]
        .as_str()
        .context("Translation service returned no text")?
        .to_owned();
    let detected = value["detectedLanguage"]["language"]
        .as_str()
        .map(language::normalize);
    Ok((text, detected))
}

pub(crate) fn translate(
    config: &Config,
    timeout: u64,
    text: &str,
    source: Option<&str>,
    target: &str,
    cancel: &Cancellation,
) -> Result<Fetched> {
    let url = format!("{}/translate", config.endpoint.trim().trim_end_matches('/'));
    super::validate_endpoint(&url)?;
    let key = config.resolve_key()?;
    let mut body =
        json!({"q":text, "source":source.unwrap_or("auto"), "target":target, "format":"text"});
    if !key.is_empty() {
        body["api_key"] = json!(key.as_str());
    }
    let (agent, via_proxy) = http::agent_for(&url)?;
    let response = http::send(NAME, via_proxy, cancel, || {
        let request = agent
            .post(&url)
            .config()
            .timeout_global(Some(std::time::Duration::from_secs(timeout)))
            .http_status_as_error(false)
            .build();
        // Client errors carry the server's explanation; 407 belongs to the proxy, 5xx retries once.
        http::keep_status(request.send_json(&body), |status| {
            status < 500 && status != 407
        })
    })?;
    let status = response.status().as_u16();
    if status >= 400 {
        return Err(refusal(
            status,
            http::read_json(NAME, response).ok().as_ref(),
            &key,
        ));
    }
    let (text, detected) = parse(&http::read_json(NAME, response)?)?;
    Ok(Fetched { text, detected })
}
