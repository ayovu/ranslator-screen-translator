//! Shared request handling for online services and model runtimes: one connection pool,
//! hot-swappable proxy configuration, one quick retry for transient failures, cancellation checks,
//! bounded JSON bodies, and errors that never echo URLs, server bodies, or credentials.
use crate::{
    network::{self, NetworkConfig, NoProxyList, ResolvedProxy},
    process::{self, Cancellation},
    secrets::{self, SecretStorage},
};
use anyhow::{Result, bail};
use serde_json::Value;
use std::{
    io::ErrorKind,
    sync::{Arc, LazyLock, Mutex, RwLock, atomic::Ordering},
    thread,
    time::{Duration, Instant},
};
use zeroize::Zeroizing;

pub type Response = ureq::http::Response<ureq::Body>;

/// The longest wait for a connection, TLS handshake included. A local runtime that is not
/// running refuses at once; a remote service that has not accepted a connection by then is
/// unreachable, and waiting for the provider's whole timeout would only delay the error (or
/// Automatic mode's next engine). Each request's overall limit is its provider's timeout.
pub(crate) const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
/// How long an idle connection stays open for the next request.
const IDLE_CONNECTION: Duration = Duration::from_secs(60);

fn build_agent(proxy: Option<ureq::Proxy>) -> Arc<ureq::Agent> {
    Arc::new(
        ureq::Agent::config_builder()
            .proxy(proxy)
            .max_redirects(0)
            .timeout_connect(Some(CONNECT_TIMEOUT))
            .max_idle_age(IDLE_CONNECTION)
            .build()
            .into(),
    )
}

enum ProxySource {
    Config(NetworkConfig),
    Fixed(ResolvedProxy),
}

struct BuiltProxy {
    proxied: Option<Arc<ureq::Agent>>,
    no_proxy: NoProxyList,
    resolved: ResolvedProxy,
}

struct HttpState {
    direct: Arc<ureq::Agent>,
    source: ProxySource,
    fingerprint: String,
    built: Mutex<Option<BuiltProxy>>,
}

impl HttpState {
    fn from_config(config: NetworkConfig) -> Self {
        let fingerprint = config.fingerprint();
        Self {
            direct: build_agent(None),
            source: ProxySource::Config(config),
            fingerprint,
            built: Mutex::new(None),
        }
    }

    fn from_resolved(resolved: ResolvedProxy) -> Self {
        let fingerprint = format!(
            "fixed|{}|{}|{:?}",
            resolved.mode,
            resolved.source,
            resolved.display_endpoint()
        );
        Self {
            direct: build_agent(None),
            source: ProxySource::Fixed(resolved),
            fingerprint,
            built: Mutex::new(None),
        }
    }

    /// Lazily resolves the proxy (and reads any keyring password) on the first non-loopback
    /// request, caching the resulting `ureq::Agent` for subsequent requests. Failures (such as a
    /// locked keyring) are not cached so retrying after unlocking succeeds immediately.
    fn resolve_built(&self) -> Result<(Option<Arc<ureq::Agent>>, NoProxyList)> {
        let mut guard = self.built.lock().unwrap_or_else(|p| p.into_inner());
        if let Some(built) = guard.as_ref() {
            return Ok((built.proxied.clone(), built.no_proxy.clone()));
        }
        let resolved = match &self.source {
            ProxySource::Config(cfg) => network::resolve_proxy(cfg, secrets::store(), true)?,
            ProxySource::Fixed(res) => res.clone(),
        };
        let proxied = match &resolved.endpoint {
            Some(parsed) => Some(build_agent(Some(parsed.to_ureq_proxy()?))),
            None => None,
        };
        let no_proxy = resolved.no_proxy.clone();
        *guard = Some(BuiltProxy {
            proxied: proxied.clone(),
            no_proxy: no_proxy.clone(),
            resolved,
        });
        Ok((proxied, no_proxy))
    }

    fn credentials(&self) -> Option<(String, Zeroizing<String>)> {
        let _ = self.resolve_built();
        let guard = self.built.lock().unwrap_or_else(|p| p.into_inner());
        let endpoint = guard.as_ref()?.resolved.endpoint.as_ref()?;
        let user = endpoint.username.clone().unwrap_or_default();
        let pass = endpoint.password.clone()?;
        if pass.is_empty() {
            return None;
        }
        Some((user, pass))
    }

    fn safe_cli_env(&self) -> Vec<(&'static str, String)> {
        match &self.source {
            ProxySource::Config(cfg) => {
                // Never touch the keyring or export credentials to child CLI runtimes.
                if cfg.proxy_mode == "manual"
                    && (!cfg.proxy_username.is_empty()
                        || cfg.effective_password_storage() != SecretStorage::None
                        || (!cfg.proxy_password_env.is_empty()
                            && std::env::var(&cfg.proxy_password_env).is_ok_and(|v| !v.is_empty())))
                {
                    return Vec::new();
                }
                network::resolve_proxy(cfg, secrets::store(), false)
                    .map(|r| r.safe_cli_env())
                    .unwrap_or_default()
            }
            ProxySource::Fixed(res) => res.safe_cli_env(),
        }
    }
}

static STATE: LazyLock<RwLock<Arc<HttpState>>> =
    LazyLock::new(|| RwLock::new(Arc::new(HttpState::from_config(NetworkConfig::default()))));

fn state() -> Arc<HttpState> {
    STATE
        .read()
        .unwrap_or_else(|poison| poison.into_inner())
        .clone()
}

/// Atomically applies `network` for all future HTTP requests. Requests already in flight finish
/// on their previous agent. Changing proxy settings clears the blocked-engine cache so a user
/// enabling a proxy to bypass a block is not kept waiting for [`BLOCK_PAUSE`].
pub fn configure(network: &NetworkConfig) {
    let next = Arc::new(HttpState::from_config(network.clone()));
    let mut guard = STATE.write().unwrap_or_else(|poison| poison.into_inner());
    let changed = guard.fingerprint != next.fingerprint;
    *guard = next;
    drop(guard);
    if changed {
        clear_blocked();
    }
}

/// Atomically installs an explicit [`ResolvedProxy`] (used by tests to avoid mutating process
/// environment variables).
pub fn configure_resolved(resolved: ResolvedProxy) {
    let next = Arc::new(HttpState::from_resolved(resolved));
    let mut guard = STATE.write().unwrap_or_else(|poison| poison.into_inner());
    *guard = next;
    drop(guard);
    clear_blocked();
}

/// Returns the HTTP agent to use for `url`, and whether the request will traverse a proxy.
/// Loopback hosts (`localhost`, `127.0.0.0/8`, `::1`) always use the direct agent without ever
/// consulting the proxy or unlocking the keyring.
pub fn agent_for(url: &str) -> Result<(Arc<ureq::Agent>, bool)> {
    let current = state();
    if let Ok(uri) = url.parse::<ureq::http::Uri>()
        && let Some(host) = uri.host()
        && network::is_loopback_host(host)
    {
        return Ok((current.direct.clone(), false));
    }
    if let ProxySource::Config(cfg) = &current.source {
        if cfg.proxy_mode == "none" {
            return Ok((current.direct.clone(), false));
        }
        // Check user no_proxy before touching the keyring so bypassed LAN endpoints never prompt.
        if NoProxyList::parse(&cfg.no_proxy).should_bypass(url) {
            return Ok((current.direct.clone(), false));
        }
    }
    let (proxied, no_proxy) = current.resolve_built()?;
    if let Some(agent) = proxied
        && !no_proxy.should_bypass(url)
    {
        return Ok((agent, true));
    }
    Ok((current.direct.clone(), false))
}

/// Returns proxy credentials for WebEngine's `proxyAuthenticationRequired` callback when an
/// authenticated proxy is active.
pub fn current_proxy_credentials() -> Option<(String, Zeroizing<String>)> {
    state().credentials()
}

/// Environment variables safe to forward to child CLI providers (only passwordless proxies).
pub fn safe_cli_env() -> Vec<(&'static str, String)> {
    state().safe_cli_env()
}

/// A GET request on the shared agent that gives up after `timeout_seconds` in total, along with
/// whether the request routes through a proxy.
pub(crate) fn get(
    url: &str,
    timeout_seconds: u64,
) -> Result<(ureq::RequestBuilder<ureq::typestate::WithoutBody>, bool)> {
    let (agent, via_proxy) = agent_for(url)?;
    let req = agent
        .get(url)
        .config()
        .timeout_global(Some(Duration::from_secs(timeout_seconds)))
        .build();
    Ok((req, via_proxy))
}

/// A POST request on the shared agent that gives up after `timeout_seconds` in total, along with
/// whether the request routes through a proxy.
pub(crate) fn post(
    url: &str,
    timeout_seconds: u64,
) -> Result<(ureq::RequestBuilder<ureq::typestate::WithBody>, bool)> {
    let (agent, via_proxy) = agent_for(url)?;
    let req = agent
        .post(url)
        .config()
        .timeout_global(Some(Duration::from_secs(timeout_seconds)))
        .build();
    Ok((req, via_proxy))
}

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

/// Clears all recorded endpoint blocks (called when proxy settings change).
pub fn clear_blocked() {
    BLOCKED
        .lock()
        .unwrap_or_else(|poison| poison.into_inner())
        .clear();
}

/// Classifies proxy-specific transport errors before generic provider error handling. Never echoes
/// URLs, usernames, or passwords.
pub fn proxy_error(error: &ureq::Error, via_proxy: bool) -> Option<anyhow::Error> {
    match error {
        ureq::Error::StatusCode(407) => Some(anyhow::anyhow!(
            "The proxy server requires authentication. Check the username and password in Settings → Network."
        )),
        ureq::Error::ConnectProxyFailed(reason) => {
            if reason.contains("407") {
                Some(anyhow::anyhow!(
                    "The proxy server requires authentication. Check the username and password in Settings → Network."
                ))
            } else {
                Some(anyhow::anyhow!(
                    "The proxy server refused the connection. Check your proxy settings in Settings → Network."
                ))
            }
        }
        ureq::Error::InvalidProxyUrl => Some(anyhow::anyhow!(
            "The proxy address is not valid. Check Settings → Network."
        )),
        ureq::Error::Io(io_err) if via_proxy => {
            let text = io_err.to_string().to_ascii_lowercase();
            if text.contains("authentication")
                || text.contains("auth")
                || text.contains("username")
                || text.contains("password")
                || text.contains("no acceptable")
            {
                Some(anyhow::anyhow!(
                    "The proxy server rejected the username or password. Check Settings → Network."
                ))
            } else if io_err.kind() == ErrorKind::ConnectionRefused {
                Some(anyhow::anyhow!(
                    "Could not reach the proxy server. Check that it is running and verify Settings → Network."
                ))
            } else if text.contains("socks") {
                Some(anyhow::anyhow!(
                    "The SOCKS proxy refused the connection. Check Settings → Network."
                ))
            } else {
                None
            }
        }
        _ => None,
    }
}

/// Fast failures worth repeating once: server hiccups and dropped connections. Timeouts and proxy
/// auth/refusal failures are not retried.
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

/// Like [`send_with`], checking proxy errors first when the request traversed a proxy.
pub(crate) fn send_proxied(
    via_proxy: bool,
    cancel: &Cancellation,
    attempt: impl FnMut() -> Result<Response, ureq::Error>,
    describe: impl Fn(ureq::Error) -> anyhow::Error,
) -> Result<Response> {
    send_with(cancel, attempt, |error| {
        proxy_error(&error, via_proxy).unwrap_or_else(|| describe(error))
    })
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
    via_proxy: bool,
    cancel: &Cancellation,
    attempt: impl FnMut() -> Result<Response, ureq::Error>,
) -> Result<Response> {
    send_proxied(via_proxy, cancel, attempt, |error| {
        service_error(name, error)
    })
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
pub fn service_error(name: &str, error: ureq::Error) -> anyhow::Error {
    if let Some(proxy_err) = proxy_error(&error, false) {
        return proxy_err;
    }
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
            "could not be reached. Check your network connection or configure a proxy in Settings → Network."
        }
        _ => "request failed. Check your network connection and retry.",
    };
    anyhow::anyhow!("{name} {detail} {SUGGESTION}")
}
