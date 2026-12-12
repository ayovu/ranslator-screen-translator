//! DeepL API Free and Pro. Free keys end in `:fx` and only work on `api-free.deepl.com`.
use super::{Fetched, http};
use crate::{config::Config, language, process::Cancellation};
use anyhow::{Result, bail};
use serde_json::{Value, json};

pub const FREE_ENDPOINT: &str = "https://api-free.deepl.com";
pub const PRO_ENDPOINT: &str = "https://api.deepl.com";
const NAME: &str = "DeepL";

/// The API host for a key; an explicit base URL (proxy or self-managed gateway) wins.
pub fn endpoint(key: &str, configured: &str) -> String {
    let configured = configured.trim().trim_end_matches('/');
    if !configured.is_empty() {
        return configured.into();
    }
    if key.trim().ends_with(":fx") {
        FREE_ENDPOINT.into()
    } else {
        PRO_ENDPOINT.into()
    }
}

/// DeepL language codes are upper-case ISO 639-1 codes.
pub fn code(language: &str) -> String {
    language.to_uppercase()
}

fn error(error: ureq::Error) -> anyhow::Error {
    match error {
        ureq::Error::StatusCode(401 | 403) => anyhow::anyhow!(
            "DeepL rejected the API key. Check the key in Settings → Translation; DeepL API Free keys end in :fx."
        ),
        ureq::Error::StatusCode(456) => anyhow::anyhow!(
            "Your DeepL character quota for this billing period is used up. Wait for it to reset, upgrade the plan, or choose another provider in Settings → Translation."
        ),
        ureq::Error::StatusCode(400) => anyhow::anyhow!(
            "DeepL rejected the request. It may not support this language pair or formality option. {}",
            http::SUGGESTION
        ),
        other => http::service_error(NAME, other),
    }
}

pub fn parse(value: &Value) -> Result<(String, Option<String>)> {
    let first = &value["translations"][0];
    let Some(text) = first["text"]
        .as_str()
        .filter(|text| !text.trim().is_empty())
    else {
        bail!(
            "DeepL returned no translation. Retry, or choose another provider in Settings → Translation."
        );
    };
    let detected = first["detected_source_language"]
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
    let key = config.resolve_key()?;
    if key.trim().is_empty() {
        bail!(
            "Enter your DeepL API key in Settings → Translation, or choose Google Translate for translation without an account."
        );
    }
    let url = format!("{}/v2/translate", endpoint(&key, &config.endpoint));
    super::validate_endpoint(&url)?;
    let mut body = json!({"text":[text], "target_lang":code(target)});
    if let Some(source) = source {
        body["source_lang"] = json!(code(source));
    }
    if !config.formality.is_empty() {
        body["formality"] = json!(config.formality);
    }
    let (agent, via_proxy) = http::agent_for(&url)?;
    let response = http::send_proxied(
        via_proxy,
        cancel,
        || {
            agent
                .post(&url)
                .config()
                .timeout_global(Some(std::time::Duration::from_secs(timeout)))
                .build()
                .header("Authorization", &format!("DeepL-Auth-Key {}", key.trim()))
                .send_json(&body)
        },
        error,
    )?;
    let (text, detected) = parse(&http::read_json(NAME, response)?)?;
    Ok(Fetched { text, detected })
}
