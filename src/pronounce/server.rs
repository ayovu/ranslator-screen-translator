//! A speech server with OpenAI's `/audio/speech`, on this computer or online. It gets the text,
//! so it is asked only when the person chose it, and its address and key come from the person.
//!
//! No error text contains the text to speak, the key or the address.
use super::{KEY_FILE, Options, sound::Sound};
use crate::{keyfile::KeyFile, process::Cancellation, provider, provider::http};
use anyhow::{Result, anyhow, bail};
use serde_json::json;
use zeroize::Zeroizing;

const PATH: &str = "/audio/speech";
const TIMEOUT_SECONDS: u64 = 45;
/// A sentence of 300 characters at 48,000 samples a second takes about three megabytes.
const MAX_ANSWER: u64 = 16 * 1024 * 1024;

/// The key from the environment, else from its file. `None` for a server without one.
pub fn key(options: &Options) -> Result<Option<Zeroizing<String>>> {
    if let Ok(key) = std::env::var(&options.server_key_env)
        && !key.trim().is_empty()
    {
        return Ok(Some(Zeroizing::new(key.trim().to_owned())));
    }
    KeyFile::beside_settings(KEY_FILE).read()
}

/// Stores the key; an empty one deletes it.
pub fn keep_key(key: &str) -> Result<()> {
    let file = KeyFile::beside_settings(KEY_FILE);
    if key.trim().is_empty() {
        file.remove()
    } else {
        file.write(key)
    }
}

/// Where speech is made. People also paste the whole address from the server's manual.
fn endpoint(options: &Options) -> String {
    let address = options.server_url.trim().trim_end_matches('/');
    if address.ends_with(PATH) {
        address.to_owned()
    } else {
        format!("{address}{PATH}")
    }
}

/// Asks the server for `text` at normal speed.
pub fn speak(options: &Options, text: &str, cancel: &Cancellation) -> Result<Sound> {
    let endpoint = endpoint(options);
    provider::validate_endpoint(&endpoint)?;
    let authorization = key(options)?.map(|key| Zeroizing::new(format!("Bearer {}", *key)));
    if authorization
        .as_ref()
        .is_some_and(|header| !header.bytes().all(|byte| (0x20..0x7F).contains(&byte)))
    {
        bail!("The key of the speech server has characters a key cannot have. Enter it again.");
    }
    let body = json!({
        "model": options.server_model,
        "voice": options.server_voice,
        "input": text,
        "response_format": "wav",
    });
    let (_, via_proxy) = http::agent_for(&endpoint)?;
    let mut response = http::send_proxied(
        via_proxy,
        cancel,
        || {
            let (request, _) =
                http::post(&endpoint, TIMEOUT_SECONDS).map_err(|_| ureq::Error::InvalidProxyUrl)?;
            let mut request = request.config().http_status_as_error(false).build();
            if let Some(authorization) = &authorization {
                request = request.header("Authorization", authorization.as_str());
            }
            http::keep_status(request.send_json(&body), |_| false)
        },
        explain,
    )?;
    // The agent follows no redirect, so the key and the text stay with the address the person
    // entered.
    if !response.status().is_success() {
        bail!(
            "The speech server points to another address. Enter that address in Settings → Words."
        );
    }
    let answer = response
        .body_mut()
        .with_config()
        .limit(MAX_ANSWER)
        .read_to_vec()
        .map_err(|_| anyhow!("The answer of the speech server broke off or is too large."))?;
    let sound = Sound::read(&answer).map_err(|_| {
        anyhow!("The speech server did not send a WAV sound. Check its model in Settings → Words.")
    })?;
    if sound.samples.is_empty() {
        bail!("The speech server sent an empty sound. Check its voice in Settings → Words.");
    }
    Ok(sound)
}

fn explain(error: ureq::Error) -> anyhow::Error {
    match error {
        ureq::Error::StatusCode(401 | 403) => {
            anyhow!("The speech server refused the key. Check it in Settings → Words.")
        }
        ureq::Error::StatusCode(404 | 405) => anyhow!(
            "The speech server offers no speech at this address. Check it in Settings → Words."
        ),
        ureq::Error::StatusCode(400 | 422) => anyhow!(
            "The speech server rejected the request. Check its model and voice in Settings → Words."
        ),
        ureq::Error::StatusCode(429) => {
            anyhow!("The speech server has reached its limit. Wait a while, then try again.")
        }
        ureq::Error::StatusCode(408 | 504) | ureq::Error::Timeout(_) => {
            anyhow!("The speech server took too long to answer.")
        }
        ureq::Error::StatusCode(_) => {
            anyhow!("The speech server has a problem of its own. Try again later.")
        }
        _ => anyhow!("The speech server cannot be reached. Check that it is running."),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_address_may_be_the_base_or_the_whole() {
        for (entered, expected) in [
            (
                "http://127.0.0.1:8880/v1",
                "http://127.0.0.1:8880/v1/audio/speech",
            ),
            (
                " https://speech.example/v1/ ",
                "https://speech.example/v1/audio/speech",
            ),
            (
                "https://speech.example/v1/audio/speech",
                "https://speech.example/v1/audio/speech",
            ),
        ] {
            let options = Options {
                server_url: entered.into(),
                ..Options::default()
            };
            assert_eq!(endpoint(&options), expected);
        }
    }

    #[test]
    fn a_text_is_never_sent_unencrypted_to_another_computer() {
        let options = Options {
            server_url: "http://speech.example/v1".into(),
            ..Options::default()
        };
        let error = speak(&options, "secret word", &Default::default()).unwrap_err();
        assert!(!format!("{error:#}").contains("secret"));
        assert!(!format!("{error:#}").contains("speech.example"));
    }
}
