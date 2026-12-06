//! Shared request handling for online services: one quick retry for transient failures,
//! cancellation checks, bounded JSON bodies, and errors that never echo URLs, server
//! bodies or credentials.
use crate::process::{self, Cancellation};
use anyhow::{Result, bail};
use serde_json::Value;
use std::{
    io::ErrorKind,
    sync::{Mutex, atomic::Ordering},
    thread,
    time::{Duration, Instant},
};

pub(crate) type Response = ureq::http::Response<ureq::Body>;

pub(crate) const SUGGESTION: &str =
    "Choose Automatic or another provider in Settings → Translation.";

/// How long Automatic mode (and dictionary lookups) leave alone a keyless service that said it
/// is blocking this network, instead of extending the block with more requests.
pub const BLOCK_PAUSE: Duration = Duration::from_secs(5 * 60);
/// Endpoints that recently answered with a block, and when.
static BLOCKED: Mutex<Vec<(String, Instant)>> = Mutex::new(Vec::new());

/// Whether `endpoint` reported a block less than [`BLOCK_PAUSE`] ago.
pub fn recently_blocked(endpoint: &str) -> bool {
    let mut blocked = BLOCKED.lock().unwrap_or_else(|poison| poison.into_inner());
    blocked.retain(|(_, since)| since.elapsed() < BLOCK_PAUSE);
    blocked.iter().any(|(url, _)| url == endpoint)
}

/// Records that `endpoint` blocked this network (`now`), or answered normally again.
pub(crate) fn set_blocked(endpoint: &str, now: bool) {
    let mut blocked = BLOCKED.lock().unwrap_or_else(|poison| poison.into_inner());
    blocked.retain(|(url, _)| url != endpoint);
    if now {
        blocked.push((endpoint.into(), Instant::now()));
    }
}

/// Fast failures worth repeating once: server hiccups and dropped connections. Timeouts are
/// not retried because they already consumed the configured waiting time.
pub(crate) fn transient(error: &ureq::Error) -> bool {
    match error {
        ureq::Error::StatusCode(500 | 502 | 503) => true,
        ureq::Error::Io(error) => matches!(
            error.kind(),
            ErrorKind::ConnectionReset
                | ErrorKind::ConnectionAborted
                | ErrorKind::UnexpectedEof
                | ErrorKind::BrokenPipe
        ),
        _ => false,
    }
}

fn cancelled(cancel: &Cancellation) -> bool {
    cancel.load(Ordering::Relaxed)
}

/// Runs `attempt`, repeating it once after a short pause when the failure is transient.
pub(crate) fn send_with(
    cancel: &Cancellation,
    mut attempt: impl FnMut() -> Result<Response, ureq::Error>,
    describe: impl Fn(ureq::Error) -> anyhow::Error,
) -> Result<Response> {
    if cancelled(cancel) {
        bail!("Operation cancelled.");
    }
    match attempt() {
        Err(error) if transient(&error) => {
            for _ in 0..6 {
                if cancelled(cancel) {
                    bail!("Operation cancelled.");
                }
                thread::sleep(Duration::from_millis(50));
            }
            // A status from the retry is the freshest diagnosis; if the retry could not even
            // connect, the first failure describes the service better.
            attempt().map_err(|retry| match retry {
                ureq::Error::StatusCode(_) => describe(retry),
                _ => describe(error),
            })
        }
        result => result.map_err(describe),
    }
}

/// Turns an error status into [`ureq::Error::StatusCode`] unless `keep` accepts it, so the
/// caller can read the service's own explanation (quota, missing key) from that response's
/// body. Requests must disable `http_status_as_error` for this to see error statuses.
pub(crate) fn keep_status(
    result: Result<Response, ureq::Error>,
    keep: impl Fn(u16) -> bool,
) -> Result<Response, ureq::Error> {
    let response = result?;
    let status = response.status().as_u16();
    if status >= 400 && !keep(status) {
        return Err(ureq::Error::StatusCode(status));
    }
    Ok(response)
}

pub(crate) fn send(
    name: &str,
    cancel: &Cancellation,
    attempt: impl FnMut() -> Result<Response, ureq::Error>,
) -> Result<Response> {
    send_with(cancel, attempt, |error| service_error(name, error))
}

pub(crate) fn read_json(name: &str, mut response: Response) -> Result<Value> {
    response
        .body_mut()
        .with_config()
        .limit(process::OUTPUT_LIMIT)
        .read_json()
        .map_err(|_| unexpected(name))
}

/// A response that is not the service's JSON answer, or is too large to read.
pub(crate) fn unexpected(name: &str) -> anyhow::Error {
    anyhow::anyhow!(
        "{name} returned an unexpected or oversized response. The service may be down or blocking automated requests. {SUGGESTION}"
    )
}

/// Actionable message for a failed request to a translation service (not an LLM).
pub(crate) fn service_error(name: &str, error: ureq::Error) -> anyhow::Error {
    let detail = match error {
        ureq::Error::StatusCode(400 | 422) => {
            "rejected the request. Check the source and target languages, or select a shorter passage."
        }
        ureq::Error::StatusCode(401 | 403) => {
            "refused access. Check the API key, or the service may be blocking requests from this network."
        }
        ureq::Error::StatusCode(404) => "endpoint was not found. Check the URL in Settings.",
        ureq::Error::StatusCode(408 | 504) | ureq::Error::Timeout(_) => {
            "timed out. Retry, or increase the request timeout in Settings."
        }
        ureq::Error::StatusCode(413 | 414) => {
            "rejected the request size. Select a shorter passage."
        }
        ureq::Error::StatusCode(429) => {
            "reached its rate limit or quota for this network or key. Wait a few minutes and retry."
        }
        ureq::Error::StatusCode(500..=599) => "is temporarily unavailable. Retry later.",
        ureq::Error::HostNotFound | ureq::Error::ConnectionFailed | ureq::Error::Io(_) => {
            "could not be reached. Check your network connection."
        }
        _ => "request failed. Check your network connection and retry.",
    };
    anyhow::anyhow!("{name} {detail} {SUGGESTION}")
}
