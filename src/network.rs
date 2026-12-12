//! Proxy configuration, bypass matching, system proxy discovery (environment variables, KDE
//! `kioslaverc`, GNOME `gsettings`, XDG Desktop Portal), and connection diagnostics.
//!
//! Credentials are never embedded in `proxy_url`, never echoed in errors or `--doctor`, and
//! stored via [`crate::secrets`] by default.
use crate::secrets::{PROXY_PASSWORD_ACCOUNT, SecretStorage, SecretStore, StoreError};
use anyhow::{Result, bail};
use serde::{Deserialize, Serialize};
use std::{
    fmt,
    net::{IpAddr, Ipv4Addr, Ipv6Addr},
    path::PathBuf,
    process::Command,
};
use zeroize::Zeroizing;

pub const DEFAULT_NO_PROXY: &str =
    "localhost,127.0.0.1,::1,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16";
pub const DEFAULT_PROXY_PASSWORD_ENV: &str = "RANSLATOR_PROXY_PASSWORD";
const MAX_PROXY_URL_LEN: usize = 512;

fn redacted(secret: &str) -> &'static str {
    if secret.is_empty() { "" } else { "<redacted>" }
}

/// Network and proxy settings stored under `Config::network`.
#[derive(Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct NetworkConfig {
    /// `system` (environment variables and desktop proxy settings), `none`, or `manual`.
    pub proxy_mode: String,
    /// Manual proxy URL (`http://`, `https://`, `socks5://`, `socks5h://`, `socks4://`, `socks4a://`).
    /// Credentials must not be embedded in the URL.
    pub proxy_url: String,
    /// Optional proxy username for manual mode.
    pub proxy_username: String,
    /// Opt-in plaintext proxy password (empty whenever stored in the system keyring).
    pub proxy_password: String,
    /// Where the manual proxy password is stored (`none`, `keyring`, or `plaintext`).
    pub proxy_password_storage: SecretStorage,
    /// Environment variable name for the proxy password (takes priority when set).
    pub proxy_password_env: String,
    /// Comma-separated host, suffix, IP, or CIDR patterns that bypass the proxy.
    pub no_proxy: String,
}

impl Default for NetworkConfig {
    fn default() -> Self {
        Self {
            proxy_mode: "system".into(),
            proxy_url: String::new(),
            proxy_username: String::new(),
            proxy_password: String::new(),
            proxy_password_storage: SecretStorage::None,
            proxy_password_env: DEFAULT_PROXY_PASSWORD_ENV.into(),
            no_proxy: DEFAULT_NO_PROXY.into(),
        }
    }
}

impl fmt::Debug for NetworkConfig {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("NetworkConfig")
            .field("proxy_mode", &self.proxy_mode)
            .field("proxy_url", &self.proxy_url)
            .field("proxy_username", &self.proxy_username)
            .field("proxy_password", &redacted(&self.proxy_password))
            .field("proxy_password_storage", &self.proxy_password_storage)
            .field("proxy_password_env", &self.proxy_password_env)
            .field("no_proxy", &self.no_proxy)
            .finish()
    }
}

impl NetworkConfig {
    pub fn effective_password_storage(&self) -> SecretStorage {
        if !self.proxy_password.is_empty() {
            SecretStorage::Plaintext
        } else {
            self.proxy_password_storage
        }
    }

    /// Validates proxy mode, manual proxy URL, and credential characters. Never echoes passwords.
    pub fn validate(&self) -> Result<()> {
        if !matches!(self.proxy_mode.as_str(), "system" | "none" | "manual") {
            bail!("Choose System, No proxy, or Manual proxy in Settings → Network.");
        }
        let url = self.proxy_url.trim();
        if self.proxy_mode == "manual" && url.is_empty() {
            bail!("Enter a proxy URL, or choose System or No proxy in Settings → Network.");
        }
        if !url.is_empty() {
            parse_proxy_url(url, false)?;
        }
        if !self.proxy_username.is_empty() {
            validate_credential_part(&self.proxy_username, "username")?;
        }
        if !self.proxy_password.is_empty() {
            validate_credential_part(&self.proxy_password, "password")?;
        }
        Ok(())
    }

    /// Resolves the manual proxy password from (1) environment variable, (2) inline plaintext,
    /// or (3) the system keyring. Returns `Ok(None)` when no password is configured.
    pub fn resolve_password_in(&self, store: &SecretStore) -> Result<Option<Zeroizing<String>>> {
        if !self.proxy_password_env.is_empty()
            && let Ok(value) = std::env::var(&self.proxy_password_env)
            && !value.is_empty()
        {
            return Ok(Some(Zeroizing::new(value)));
        }
        if !self.proxy_password.is_empty() {
            return Ok(Some(Zeroizing::new(self.proxy_password.clone())));
        }
        if self.proxy_password_storage == SecretStorage::Keyring {
            match store.get(PROXY_PASSWORD_ACCOUNT) {
                Ok(Some(secret)) => return Ok(Some(secret)),
                Ok(None) => bail!(
                    "The saved proxy password was not found in the system keyring. Re-enter it in Settings → Network."
                ),
                Err(StoreError::Locked(_)) => {
                    bail!("The system keyring is locked. Unlock it and retry.")
                }
                Err(StoreError::Unavailable(_)) => bail!(
                    "The system keyring is not available. Start a keyring service, set an environment variable, or re-enter the proxy password in Settings → Network."
                ),
                Err(StoreError::Other(_)) => {
                    bail!("Could not read the proxy password from the system keyring.")
                }
            }
        }
        Ok(None)
    }

    /// Stable non-secret fingerprint used to detect configuration changes (clears blocked-engine
    /// caches when the user changes proxy settings).
    pub fn fingerprint(&self) -> String {
        format!(
            "{}|{}|{}|{}|{}|{}",
            self.proxy_mode,
            self.proxy_url.trim(),
            self.proxy_username,
            self.effective_password_storage().as_str(),
            self.proxy_password_env,
            self.no_proxy
        )
    }
}

/// Validates a proxy username or password against characters that `ureq::Proxy` cannot represent
/// in a URI authority without breaking parsing or auth encoding. Never echoes the input.
pub fn validate_credential_part(value: &str, kind: &str) -> Result<()> {
    if value.len() > 256 {
        bail!("The proxy {kind} is too long.");
    }
    if value
        .chars()
        .any(|c| c.is_control() || c.is_whitespace() || matches!(c, '@' | '/' | '?' | '#' | '\\'))
    {
        bail!(
            "The proxy {kind} contains unsupported characters (spaces, control characters, or @ / ? # \\)."
        );
    }
    Ok(())
}

/// Supported proxy schemes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ProxyScheme {
    Http,
    Https,
    Socks4,
    Socks4a,
    Socks5,
    Socks5h,
}

impl ProxyScheme {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Http => "http",
            Self::Https => "https",
            Self::Socks4 => "socks4",
            Self::Socks4a => "socks4a",
            Self::Socks5 => "socks5",
            Self::Socks5h => "socks5h",
        }
    }

    pub fn default_port(self) -> u16 {
        match self {
            Self::Http => 8080,
            Self::Https => 443,
            Self::Socks4 | Self::Socks4a | Self::Socks5 | Self::Socks5h => 1080,
        }
    }

    pub fn to_ureq(self) -> ureq::ProxyProtocol {
        match self {
            Self::Http => ureq::ProxyProtocol::Http,
            Self::Https => ureq::ProxyProtocol::Https,
            Self::Socks4 => ureq::ProxyProtocol::Socks4,
            Self::Socks4a => ureq::ProxyProtocol::Socks4A,
            // Treat socks5:// as socks5h:// (remote DNS resolution via proxy) so DNS lookups
            // never leak or suffer DNS poisoning behind firewalls.
            Self::Socks5 | Self::Socks5h => ureq::ProxyProtocol::Socks5h,
        }
    }

    pub fn is_socks(self) -> bool {
        matches!(
            self,
            Self::Socks4 | Self::Socks4a | Self::Socks5 | Self::Socks5h
        )
    }
}

/// Parsed proxy endpoint, separated from credentials for safe display and building.
#[derive(Clone)]
pub struct ParsedProxy {
    pub scheme: ProxyScheme,
    pub host: String,
    pub port: u16,
    pub username: Option<String>,
    pub password: Option<Zeroizing<String>>,
}

impl fmt::Debug for ParsedProxy {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("ParsedProxy")
            .field("scheme", &self.scheme)
            .field("host", &self.host)
            .field("port", &self.port)
            .field(
                "has_auth",
                &(self.username.is_some() || self.password.is_some()),
            )
            .finish()
    }
}

impl ParsedProxy {
    /// Non-sensitive `scheme://host:port` string safe for `--doctor`, UI status, and logs.
    pub fn display_endpoint(&self) -> String {
        if self.host.contains(':') && !self.host.starts_with('[') {
            format!("{}://[{}]:{}", self.scheme.as_str(), self.host, self.port)
        } else {
            format!("{}://{}:{}", self.scheme.as_str(), self.host, self.port)
        }
    }

    pub fn has_password(&self) -> bool {
        self.password.as_ref().is_some_and(|p| !p.is_empty())
    }

    /// Builds a `ureq::Proxy` with remote DNS resolution enforced for HTTP, HTTPS, SOCKS4a, and
    /// SOCKS5/SOCKS5h.
    pub fn to_ureq_proxy(&self) -> Result<ureq::Proxy> {
        let host_for_uri = if self.host.contains(':') && !self.host.starts_with('[') {
            format!("[{}]", self.host)
        } else {
            self.host.clone()
        };
        let mut builder = ureq::Proxy::builder(self.scheme.to_ureq())
            .host(&host_for_uri)
            .port(self.port)
            // Only SOCKS4 requires local DNS resolution; SOCKS5/SOCKS5h/HTTP/HTTPS must resolve
            // remotely through the proxy to prevent DNS leaks and DNS poisoning.
            .resolve_target(matches!(self.scheme, ProxyScheme::Socks4));
        if let Some(user) = &self.username
            && !user.is_empty()
        {
            builder = builder.username(user);
            if let Some(pass) = &self.password
                && !pass.is_empty()
            {
                builder = builder.password(pass);
            }
        } else if let Some(pass) = &self.password
            && !pass.is_empty()
        {
            // Password-only proxy auth: ureq expects empty username + password.
            builder = builder.username("").password(pass);
        }
        builder.build().map_err(|_| {
            anyhow::anyhow!(
                "The proxy address or credentials are not valid. Check Settings → Network."
            )
        })
    }
}

/// Parses and validates a proxy URL. When `allow_embedded_credentials` is false (manual Settings),
/// URLs containing `user:pass@` are rejected so passwords are never saved in `proxy_url`.
/// Environment/system proxies may contain embedded credentials, which are extracted cleanly.
pub fn parse_proxy_url(raw: &str, allow_embedded_credentials: bool) -> Result<ParsedProxy> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        bail!("Enter a proxy URL, or choose System or No proxy in Settings → Network.");
    }
    if trimmed.len() > MAX_PROXY_URL_LEN {
        bail!("The proxy URL is too long.");
    }
    if trimmed.chars().any(|c| c.is_whitespace() || c.is_control()) {
        bail!("The proxy URL must not contain spaces.");
    }
    let Some((scheme_raw, rest)) = trimmed.split_once("://") else {
        bail!("Start the proxy URL with http://, https://, socks5://, or socks4://.");
    };
    let scheme = match scheme_raw.to_ascii_lowercase().as_str() {
        "http" => ProxyScheme::Http,
        "https" => ProxyScheme::Https,
        "socks4" => ProxyScheme::Socks4,
        "socks4a" => ProxyScheme::Socks4a,
        "socks" | "socks5" => ProxyScheme::Socks5,
        "socks5h" => ProxyScheme::Socks5h,
        _ => bail!("Unsupported proxy scheme. Use http://, https://, socks5://, or socks4://."),
    };
    let authority = rest.strip_suffix('/').unwrap_or(rest);
    if authority.contains('/') || authority.contains('?') || authority.contains('#') {
        bail!("The proxy URL must contain only scheme, host, and port.");
    }
    let (auth_part, host_port) = match authority.rsplit_once('@') {
        Some((creds, hp)) => {
            if !allow_embedded_credentials {
                bail!("Put proxy credentials in the username and password fields, not the URL.");
            }
            (Some(creds), hp)
        }
        None => (None, authority),
    };
    let (host, port) = parse_host_port(host_port, scheme.default_port())?;
    let (username, password) = match auth_part {
        Some(creds) => match creds.split_once(':') {
            Some((u, p)) => (
                (!u.is_empty()).then(|| u.to_owned()),
                (!p.is_empty()).then(|| Zeroizing::new(p.to_owned())),
            ),
            None => ((!creds.is_empty()).then(|| creds.to_owned()), None),
        },
        None => (None, None),
    };
    Ok(ParsedProxy {
        scheme,
        host,
        port,
        username,
        password,
    })
}

fn parse_host_port(host_port: &str, default_port: u16) -> Result<(String, u16)> {
    if host_port.is_empty() {
        bail!("The proxy URL needs a host name or IP address.");
    }
    let (host, port_str) = if let Some(rest) = host_port.strip_prefix('[') {
        let Some((ipv6, after)) = rest.split_once(']') else {
            bail!("The proxy IPv6 address is missing a closing bracket.");
        };
        if ipv6.is_empty() || ipv6.parse::<Ipv6Addr>().is_err() {
            bail!("The proxy IPv6 address is not valid.");
        }
        let port = match after {
            "" => None,
            s => match s.strip_prefix(':') {
                Some(p) => Some(p),
                None => bail!("The proxy URL port is not valid."),
            },
        };
        (ipv6.to_ascii_lowercase(), port)
    } else if let Some((h, p)) = host_port.rsplit_once(':') {
        // Bare IPv6 without brackets has multiple colons.
        if h.contains(':') {
            bail!("Put brackets around IPv6 proxy addresses, such as http://[::1]:8080.");
        }
        (h.to_ascii_lowercase(), Some(p))
    } else {
        (host_port.to_ascii_lowercase(), None)
    };
    if host.is_empty()
        || !host
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '-' | ':' | '_'))
    {
        bail!("The proxy host name is not valid.");
    }
    let port = match port_str {
        Some("") => bail!("Enter a proxy port between 1 and 65535."),
        Some(raw) => {
            let parsed: u32 = raw
                .parse()
                .map_err(|_| anyhow::anyhow!("Proxy port must be a number between 1 and 65535."))?;
            if !(1..=65535).contains(&parsed) {
                bail!("Proxy port must be between 1 and 65535.");
            }
            parsed as u16
        }
        None => default_port,
    };
    Ok((host, port))
}

/// Parsed `no_proxy` bypass rules supporting exact hosts, wildcards/dot suffixes, IP addresses,
/// IPv4/IPv6 CIDR ranges, and optional `:port` qualifiers.
#[derive(Clone, Debug, Default)]
pub struct NoProxyList {
    rules: Vec<BypassRule>,
}

#[derive(Clone, Debug)]
enum BypassRule {
    Any,
    Exact { host: String, port: Option<u16> },
    Suffix { suffix: String, port: Option<u16> },
    Ipv4Cidr { net: u32, mask: u32 },
    Ipv6Cidr { net: u128, mask: u128 },
}

impl NoProxyList {
    pub fn parse(raw: &str) -> Self {
        let mut rules = Vec::new();
        for token in raw.split([',', ';']) {
            let entry = token.trim();
            if entry.is_empty() {
                continue;
            }
            if entry == "*" {
                rules.push(BypassRule::Any);
                continue;
            }
            if let Some((ip_part, prefix_part)) = entry.split_once('/')
                && let Ok(prefix) = prefix_part.parse::<u32>()
            {
                let ip_clean = ip_part.trim_matches(|c| c == '[' || c == ']');
                if let Ok(ip) = ip_clean.parse::<Ipv4Addr>()
                    && prefix <= 32
                {
                    let mask = if prefix == 0 {
                        0
                    } else {
                        u32::MAX << (32 - prefix)
                    };
                    rules.push(BypassRule::Ipv4Cidr {
                        net: u32::from(ip) & mask,
                        mask,
                    });
                    continue;
                }
                if let Ok(ip) = ip_clean.parse::<Ipv6Addr>()
                    && prefix <= 128
                {
                    let mask = if prefix == 0 {
                        0
                    } else {
                        u128::MAX << (128 - prefix)
                    };
                    rules.push(BypassRule::Ipv6Cidr {
                        net: u128::from(ip) & mask,
                        mask,
                    });
                    continue;
                }
            }
            let (host_part, port) = split_rule_host_port(entry);
            let lower = host_part
                .trim_matches(|c| c == '[' || c == ']')
                .to_ascii_lowercase();
            if lower.is_empty() {
                continue;
            }
            if let Some(rest) = lower.strip_prefix("*.") {
                if !rest.is_empty() {
                    rules.push(BypassRule::Suffix {
                        suffix: rest.to_owned(),
                        port,
                    });
                }
            } else if let Some(rest) = lower.strip_prefix('.') {
                if !rest.is_empty() {
                    rules.push(BypassRule::Suffix {
                        suffix: rest.to_owned(),
                        port,
                    });
                }
            } else {
                rules.push(BypassRule::Exact { host: lower, port });
            }
        }
        Self { rules }
    }

    pub fn extend_from(&mut self, other: &NoProxyList) {
        self.rules.extend(other.rules.iter().cloned());
    }

    /// Returns whether `url` should connect directly instead of going through a proxy.
    /// Loopback addresses (`localhost`, `*.localhost`, `127.0.0.0/8`, `::1`) always bypass the
    /// proxy so local runtimes such as Ollama never fail or loop.
    pub fn should_bypass(&self, url: &str) -> bool {
        let Ok(uri) = url.parse::<ureq::http::Uri>() else {
            return false;
        };
        let Some(raw_host) = uri.host() else {
            return false;
        };
        let host = raw_host
            .trim_matches(|c| c == '[' || c == ']')
            .to_ascii_lowercase();
        let port = uri.port_u16().unwrap_or(match uri.scheme_str() {
            Some("https") => 443,
            _ => 80,
        });
        if is_loopback_host(&host) {
            return true;
        }
        let parsed_ip = host.parse::<IpAddr>().ok();
        for rule in &self.rules {
            match rule {
                BypassRule::Any => return true,
                BypassRule::Exact {
                    host: target,
                    port: rule_port,
                } => {
                    if rule_port.is_none_or(|p| p == port) && host == *target {
                        return true;
                    }
                }
                BypassRule::Suffix {
                    suffix,
                    port: rule_port,
                } => {
                    if rule_port.is_none_or(|p| p == port)
                        && (host == *suffix || host.ends_with(&format!(".{suffix}")))
                    {
                        return true;
                    }
                }
                BypassRule::Ipv4Cidr { net, mask } => {
                    if let Some(IpAddr::V4(ip)) = parsed_ip
                        && (u32::from(ip) & mask) == *net
                    {
                        return true;
                    }
                }
                BypassRule::Ipv6Cidr { net, mask } => {
                    if let Some(IpAddr::V6(ip)) = parsed_ip
                        && (u128::from(ip) & mask) == *net
                    {
                        return true;
                    }
                }
            }
        }
        false
    }
}

fn split_rule_host_port(entry: &str) -> (&str, Option<u16>) {
    if let Some(rest) = entry.strip_prefix('[')
        && let Some((ipv6, after)) = rest.split_once(']')
    {
        let port = after.strip_prefix(':').and_then(|p| p.parse::<u16>().ok());
        return (ipv6, port);
    }
    // Single colon -> host:port; multiple colons -> bare IPv6 (e.g. `::1`).
    if entry.matches(':').count() == 1
        && let Some((host, port_str)) = entry.rsplit_once(':')
        && let Ok(port) = port_str.parse::<u16>()
    {
        return (host, Some(port));
    }
    (entry, None)
}

pub fn is_loopback_host(host: &str) -> bool {
    let clean = host
        .trim_matches(|c| c == '[' || c == ']')
        .to_ascii_lowercase();
    if clean == "localhost" || clean.ends_with(".localhost") {
        return true;
    }
    match clean.parse::<IpAddr>() {
        Ok(IpAddr::V4(ip)) => ip.is_loopback(),
        Ok(IpAddr::V6(ip)) => ip.is_loopback(),
        Err(_) => false,
    }
}

/// Resolved effective proxy for a request or diagnostic report.
#[derive(Clone, Debug)]
pub struct ResolvedProxy {
    pub mode: String,
    pub source: &'static str,
    pub endpoint: Option<ParsedProxy>,
    pub no_proxy: NoProxyList,
    pub warning: Option<String>,
}

impl ResolvedProxy {
    pub fn direct(mode: &str, source: &'static str) -> Self {
        Self {
            mode: mode.to_owned(),
            source,
            endpoint: None,
            no_proxy: NoProxyList::default(),
            warning: None,
        }
    }

    pub fn display_endpoint(&self) -> Option<String> {
        self.endpoint.as_ref().map(ParsedProxy::display_endpoint)
    }

    /// Environment variables safe to pass to child CLI runtimes (never passes proxy passwords,
    /// which would leak through `flatpak-spawn --env=` argv or into third-party CLIs).
    pub fn safe_cli_env(&self) -> Vec<(&'static str, String)> {
        let Some(proxy) = &self.endpoint else {
            return Vec::new();
        };
        if proxy.has_password() || proxy.username.as_ref().is_some_and(|u| !u.is_empty()) {
            return Vec::new();
        }
        let url = proxy.display_endpoint();
        let mut vars = vec![
            ("HTTPS_PROXY", url.clone()),
            ("HTTP_PROXY", url.clone()),
            ("ALL_PROXY", url),
        ];
        if !DEFAULT_NO_PROXY.is_empty() {
            vars.push(("NO_PROXY", DEFAULT_NO_PROXY.to_owned()));
        }
        vars
    }
}

/// System proxy lookup result from one source (env, KDE, GNOME, or portal).
#[derive(Clone, Debug)]
pub enum SystemProxyResult {
    /// Source explicitly configures no proxy (direct connection).
    Direct,
    /// Source configures a usable proxy and optional bypass list.
    Proxy {
        proxy: ParsedProxy,
        no_proxy: NoProxyList,
    },
    /// Source configures PAC / auto-discovery, which is unsupported.
    UnsupportedPac,
    /// Source is absent or has no proxy configured.
    NotConfigured,
}

/// Reads proxy settings from injected environment variables (no process env mutation in tests).
pub fn system_proxy_from_env(env: impl Fn(&str) -> Option<String>) -> SystemProxyResult {
    let no_proxy = env("NO_PROXY")
        .or_else(|| env("no_proxy"))
        .map(|v| NoProxyList::parse(&v))
        .unwrap_or_default();
    for key in [
        "HTTPS_PROXY",
        "https_proxy",
        "ALL_PROXY",
        "all_proxy",
        "HTTP_PROXY",
        "http_proxy",
    ] {
        if let Some(raw) = env(key) {
            let trimmed = raw.trim();
            if trimmed.is_empty() {
                continue;
            }
            let normalized = if trimmed.contains("://") {
                trimmed.to_owned()
            } else {
                format!("http://{trimmed}")
            };
            if let Ok(proxy) = parse_proxy_url(&normalized, true) {
                return SystemProxyResult::Proxy { proxy, no_proxy };
            }
        }
    }
    SystemProxyResult::NotConfigured
}

/// Parses KDE Plasma's `~/.config/kioslaverc` `[Proxy Settings]` section.
pub fn parse_kioslaverc(content: &str, env: impl Fn(&str) -> Option<String>) -> SystemProxyResult {
    let mut in_section = false;
    let mut proxy_type: Option<i32> = None;
    let mut https_proxy = String::new();
    let mut http_proxy = String::new();
    let mut socks_proxy = String::new();
    let mut no_proxy_for = String::new();

    for raw_line in content.lines() {
        let line = raw_line.trim();
        if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
            continue;
        }
        if line.starts_with('[') && line.ends_with(']') {
            in_section = line == "[Proxy Settings]";
            continue;
        }
        if !in_section {
            continue;
        }
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        let key = key.trim();
        let value = value.trim();
        match key {
            "ProxyType" => proxy_type = value.parse::<i32>().ok(),
            "httpsProxy" => https_proxy = value.to_owned(),
            "httpProxy" => http_proxy = value.to_owned(),
            "socksProxy" => socks_proxy = value.to_owned(),
            "NoProxyFor" => no_proxy_for = value.to_owned(),
            _ => {}
        }
    }

    match proxy_type {
        Some(0) => SystemProxyResult::Direct,
        Some(1) => {
            // Manual KDE proxy. KDE sometimes separates host and port with a space (`http://127.0.0.1 7890`).
            let no_proxy = NoProxyList::parse(&no_proxy_for);
            for (raw, default_scheme) in [
                (&https_proxy, "http"),
                (&socks_proxy, "socks5"),
                (&http_proxy, "http"),
            ] {
                if let Some(proxy) = parse_kde_proxy_value(raw, default_scheme) {
                    return SystemProxyResult::Proxy { proxy, no_proxy };
                }
            }
            SystemProxyResult::NotConfigured
        }
        Some(2 | 3) => SystemProxyResult::UnsupportedPac,
        Some(4) => {
            // KDE "Use preset proxy environment variables": values hold env var names.
            let lookup = |var_name: &str| {
                let name = var_name.trim();
                if name.is_empty() { None } else { env(name) }
            };
            let no_proxy = lookup(&no_proxy_for)
                .map(|v| NoProxyList::parse(&v))
                .unwrap_or_default();
            for var_name in [&https_proxy, &socks_proxy, &http_proxy] {
                if let Some(raw) = lookup(var_name)
                    && let Some(proxy) = parse_kde_proxy_value(&raw, "http")
                {
                    return SystemProxyResult::Proxy { proxy, no_proxy };
                }
            }
            SystemProxyResult::NotConfigured
        }
        _ => SystemProxyResult::NotConfigured,
    }
}

fn parse_kde_proxy_value(raw: &str, default_scheme: &str) -> Option<ParsedProxy> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    // KDE KConfig often writes `http://127.0.0.1 7890` or `socks://127.0.0.1 1080`.
    let normalized = if let Some((left, right)) = trimmed.rsplit_once(' ')
        && right.chars().all(|c| c.is_ascii_digit())
        && !right.is_empty()
    {
        format!("{}:{right}", left.trim())
    } else {
        trimmed.to_owned()
    };
    let with_scheme = if normalized.contains("://") {
        normalized
    } else {
        format!("{default_scheme}://{normalized}")
    };
    parse_proxy_url(&with_scheme, true).ok()
}

/// Parses GNOME `org.gnome.system.proxy` settings via an injected key reader `(schema, key) -> Option<String>`.
pub fn parse_gnome_proxy(read: impl Fn(&str, &str) -> Option<String>) -> SystemProxyResult {
    let unquote = |raw: String| {
        let t = raw.trim();
        t.strip_prefix('\'')
            .and_then(|s| s.strip_suffix('\''))
            .unwrap_or(t)
            .to_owned()
    };
    let Some(mode) = read("org.gnome.system.proxy", "mode").map(unquote) else {
        return SystemProxyResult::NotConfigured;
    };
    match mode.as_str() {
        "none" => SystemProxyResult::Direct,
        "auto" => SystemProxyResult::UnsupportedPac,
        "manual" => {
            let ignore_raw = read("org.gnome.system.proxy", "ignore-hosts").unwrap_or_default();
            let no_proxy = parse_gsettings_string_list(&ignore_raw);

            // Check HTTPS proxy (CONNECT over HTTP), then SOCKS, then HTTP.
            for (schema, scheme) in [
                ("org.gnome.system.proxy.https", ProxyScheme::Http),
                ("org.gnome.system.proxy.socks", ProxyScheme::Socks5),
                ("org.gnome.system.proxy.http", ProxyScheme::Http),
            ] {
                let host = read(schema, "host").map(unquote).unwrap_or_default();
                let port = read(schema, "port")
                    .and_then(|v| v.trim().parse::<u16>().ok())
                    .unwrap_or(0);
                if host.is_empty() || port == 0 {
                    continue;
                }
                let mut username = None;
                let mut password = None;
                if schema == "org.gnome.system.proxy.http"
                    && read(schema, "use-authentication")
                        .map(|v| v.trim() == "true")
                        .unwrap_or(false)
                {
                    let u = read(schema, "authentication-user")
                        .map(unquote)
                        .unwrap_or_default();
                    let p = read(schema, "authentication-password")
                        .map(unquote)
                        .unwrap_or_default();
                    if !u.is_empty() {
                        username = Some(u);
                    }
                    if !p.is_empty() {
                        password = Some(Zeroizing::new(p));
                    }
                }
                let candidate = format!("{}://{host}:{port}", scheme.as_str());
                if let Ok(mut proxy) = parse_proxy_url(&candidate, false) {
                    proxy.username = username;
                    proxy.password = password;
                    return SystemProxyResult::Proxy { proxy, no_proxy };
                }
            }
            SystemProxyResult::NotConfigured
        }
        _ => SystemProxyResult::NotConfigured,
    }
}

fn parse_gsettings_string_list(raw: &str) -> NoProxyList {
    let trimmed = raw
        .trim()
        .strip_prefix("@as")
        .unwrap_or(raw.trim())
        .trim()
        .trim_matches(|c| c == '[' || c == ']');
    let joined: String = trimmed
        .split(',')
        .map(|item| {
            item.trim()
                .trim_matches(|c| c == '\'' || c == '"')
                .to_owned()
        })
        .filter(|s| !s.is_empty())
        .collect::<Vec<_>>()
        .join(",");
    NoProxyList::parse(&joined)
}

#[cfg(target_os = "linux")]
fn probe_portal_proxy() -> SystemProxyResult {
    let Ok(connection) = zbus::blocking::Connection::session() else {
        return SystemProxyResult::NotConfigured;
    };
    let Ok(proxy) = zbus::blocking::Proxy::new(
        &connection,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ProxyResolver",
    ) else {
        return SystemProxyResult::NotConfigured;
    };
    let Ok(uris) =
        proxy.call::<_, _, Vec<String>>("Lookup", &("https://translate.googleapis.com",))
    else {
        return SystemProxyResult::NotConfigured;
    };
    for uri in uris {
        let trimmed = uri.trim();
        if trimmed.eq_ignore_ascii_case("direct://") {
            return SystemProxyResult::Direct;
        }
        if let Ok(parsed) = parse_proxy_url(trimmed, true) {
            return SystemProxyResult::Proxy {
                proxy: parsed,
                no_proxy: NoProxyList::default(),
            };
        }
    }
    SystemProxyResult::NotConfigured
}

fn read_kioslaverc_file() -> Option<String> {
    let base = std::env::var_os("XDG_CONFIG_HOME")
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config")))?;
    std::fs::read_to_string(base.join("kioslaverc")).ok()
}

fn read_gsettings_key(schema: &str, key: &str) -> Option<String> {
    let output = Command::new("gsettings")
        .args(["get", schema, key])
        .output()
        .ok()?;
    if !output.status.success() {
        return None;
    }
    String::from_utf8(output.stdout).ok()
}

/// Resolves the system proxy from environment variables, then desktop settings (KDE/GNOME/portal).
pub fn resolve_system_proxy() -> ResolvedProxy {
    resolve_system_proxy_with(
        |k| std::env::var(k).ok(),
        read_kioslaverc_file,
        read_gsettings_key,
        || {
            #[cfg(target_os = "linux")]
            {
                if crate::host::sandboxed() {
                    probe_portal_proxy()
                } else {
                    SystemProxyResult::NotConfigured
                }
            }
            #[cfg(not(target_os = "linux"))]
            {
                SystemProxyResult::NotConfigured
            }
        },
    )
}

/// Testable system proxy resolver with all OS inputs injected.
pub fn resolve_system_proxy_with(
    env: impl Fn(&str) -> Option<String> + Copy,
    kde_file: impl FnOnce() -> Option<String>,
    gsettings: impl Fn(&str, &str) -> Option<String>,
    portal: impl FnOnce() -> SystemProxyResult,
) -> ResolvedProxy {
    // 1. Standard proxy environment variables always win when set.
    if let SystemProxyResult::Proxy { proxy, no_proxy } = system_proxy_from_env(env) {
        return ResolvedProxy {
            mode: "system".into(),
            source: "environment",
            endpoint: Some(proxy),
            no_proxy,
            warning: None,
        };
    }
    // 2. XDG ProxyResolver portal (primary path inside Flatpak).
    match portal() {
        SystemProxyResult::Proxy { proxy, no_proxy } => {
            return ResolvedProxy {
                mode: "system".into(),
                source: "portal",
                endpoint: Some(proxy),
                no_proxy,
                warning: None,
            };
        }
        SystemProxyResult::UnsupportedPac => {
            return ResolvedProxy {
                mode: "system".into(),
                source: "pac_unsupported",
                endpoint: None,
                no_proxy: NoProxyList::default(),
                warning: Some(
                    "Automatic proxy configuration (PAC) is not supported. Enter the proxy URL manually in Settings → Network.".into(),
                ),
            };
        }
        SystemProxyResult::Direct | SystemProxyResult::NotConfigured => {}
    }
    // 3. Desktop-native settings (prefer KDE on KDE sessions, GNOME on GNOME sessions, fall back to the other).
    let desktop = env("XDG_CURRENT_DESKTOP")
        .unwrap_or_default()
        .to_ascii_lowercase();
    let prefer_gnome =
        desktop.contains("gnome") || desktop.contains("ubuntu") || desktop.contains("cinnamon");
    let check_kde = || -> Option<ResolvedProxy> {
        let content = kde_file()?;
        match parse_kioslaverc(&content, env) {
            SystemProxyResult::Proxy { proxy, no_proxy } => Some(ResolvedProxy {
                mode: "system".into(),
                source: "kde",
                endpoint: Some(proxy),
                no_proxy,
                warning: None,
            }),
            SystemProxyResult::UnsupportedPac => Some(ResolvedProxy {
                mode: "system".into(),
                source: "pac_unsupported",
                endpoint: None,
                no_proxy: NoProxyList::default(),
                warning: Some(
                    "Automatic proxy configuration (PAC) is not supported. Enter the proxy URL manually in Settings → Network.".into(),
                ),
            }),
            SystemProxyResult::Direct => Some(ResolvedProxy::direct("system", "kde")),
            SystemProxyResult::NotConfigured => None,
        }
    };
    let check_gnome = || -> Option<ResolvedProxy> {
        match parse_gnome_proxy(&gsettings) {
            SystemProxyResult::Proxy { proxy, no_proxy } => Some(ResolvedProxy {
                mode: "system".into(),
                source: "gnome",
                endpoint: Some(proxy),
                no_proxy,
                warning: None,
            }),
            SystemProxyResult::UnsupportedPac => Some(ResolvedProxy {
                mode: "system".into(),
                source: "pac_unsupported",
                endpoint: None,
                no_proxy: NoProxyList::default(),
                warning: Some(
                    "Automatic proxy configuration (PAC) is not supported. Enter the proxy URL manually in Settings → Network.".into(),
                ),
            }),
            SystemProxyResult::Direct => Some(ResolvedProxy::direct("system", "gnome")),
            SystemProxyResult::NotConfigured => None,
        }
    };

    if prefer_gnome {
        if let Some(found) = check_gnome() {
            return found;
        }
        if let Some(found) = check_kde() {
            return found;
        }
    } else {
        if let Some(found) = check_kde() {
            return found;
        }
        if let Some(found) = check_gnome() {
            return found;
        }
    }
    ResolvedProxy::direct("system", "none")
}

/// Resolves the effective proxy from `config`. When `load_secret` is false (e.g. `--doctor` or
/// passive diagnostics), the system keyring is NEVER queried so no unlock prompt is shown.
pub fn resolve_proxy(
    config: &NetworkConfig,
    store: &SecretStore,
    load_secret: bool,
) -> Result<ResolvedProxy> {
    match config.proxy_mode.as_str() {
        "none" => Ok(ResolvedProxy::direct("none", "none")),
        "manual" => {
            let mut parsed = parse_proxy_url(&config.proxy_url, false)?;
            if !config.proxy_username.is_empty() {
                parsed.username = Some(config.proxy_username.clone());
            }
            if load_secret {
                parsed.password = config.resolve_password_in(store)?;
            }
            Ok(ResolvedProxy {
                mode: "manual".into(),
                source: "manual",
                endpoint: Some(parsed),
                no_proxy: NoProxyList::parse(&config.no_proxy),
                warning: None,
            })
        }
        _ => {
            let mut resolved = resolve_system_proxy();
            // Always merge user-configured no_proxy entries alongside system bypass rules.
            let extra = NoProxyList::parse(&config.no_proxy);
            resolved.no_proxy.extend_from(&extra);
            Ok(resolved)
        }
    }
}

/// Result of testing one target host in Settings → Network → Test connection.
#[derive(Clone, Debug, Serialize)]
pub struct ProbeResult {
    pub name: String,
    pub ok: bool,
    pub ms: u64,
    pub detail: String,
}

/// Probes translation, OCR pack host, and visual search host through a candidate `NetworkConfig`
/// without mutating global HTTP state and without sending user text.
pub fn test_connection(
    config: &crate::config::Config,
    network: &NetworkConfig,
    store: &SecretStore,
) -> serde_json::Value {
    if let Err(err) = network.validate() {
        return serde_json::json!({
            "ok": false,
            "error": err.to_string(),
            "results": [],
        });
    }
    let resolved = match resolve_proxy(network, store, true) {
        Ok(r) => r,
        Err(err) => {
            return serde_json::json!({
                "ok": false,
                "error": err.to_string(),
                "results": [],
            });
        }
    };
    let warning = resolved.warning.clone();
    let proxy_label = resolved.display_endpoint().unwrap_or_default();
    let proxy_source = resolved.source;
    let direct_agent: ureq::Agent = ureq::Agent::config_builder()
        .proxy(None)
        .max_redirects(0)
        .http_status_as_error(false)
        .timeout_connect(Some(std::time::Duration::from_secs(6)))
        .timeout_global(Some(std::time::Duration::from_secs(8)))
        .build()
        .into();
    let proxied_agent = match &resolved.endpoint {
        Some(parsed) => match parsed.to_ureq_proxy() {
            Ok(proxy) => Some(
                ureq::Agent::config_builder()
                    .proxy(Some(proxy))
                    .max_redirects(0)
                    .http_status_as_error(false)
                    .timeout_connect(Some(std::time::Duration::from_secs(6)))
                    .timeout_global(Some(std::time::Duration::from_secs(8)))
                    .build()
                    .into(),
            ),
            Err(err) => {
                return serde_json::json!({
                    "ok": false,
                    "error": err.to_string(),
                    "results": [],
                });
            }
        },
        None => None,
    };

    let translation_target = match config.provider.as_str() {
        "yandex" => ("Yandex Translate", "https://browser.translate.yandex.net/"),
        "deepl" => ("DeepL", "https://api-free.deepl.com/"),
        "mymemory" => ("MyMemory", "https://api.mymemory.translated.net/"),
        "lingva" => {
            let base = config.endpoint.trim();
            if base.is_empty() {
                ("Lingva", crate::provider::lingva::DEFAULT_ENDPOINT)
            } else {
                ("Lingva", base)
            }
        }
        "libretranslate" if !config.endpoint.trim().is_empty() => {
            ("LibreTranslate", config.endpoint.trim())
        }
        "compatible" if !config.endpoint.trim().is_empty() => {
            ("Compatible LLM API", config.endpoint.trim())
        }
        _ => ("Google Translate", "https://translate.googleapis.com/"),
    };
    let search_target = match config.modes.visual_search.engine.as_str() {
        "bing" => ("Bing Visual Search", "https://www.bing.com/"),
        "yandex" => ("Yandex Images", "https://yandex.com/"),
        "tineye" => ("TinEye", "https://tineye.com/"),
        _ => ("Google Lens", "https://www.google.com/"),
    };
    let targets = [
        translation_target,
        ("OCR packs & updates", "https://raw.githubusercontent.com/"),
        search_target,
    ];

    let mut results = Vec::with_capacity(targets.len());
    let mut all_ok = true;
    for (name, url) in targets {
        let bypass = resolved.no_proxy.should_bypass(url);
        let (agent, via_proxy): (&ureq::Agent, bool) = match &proxied_agent {
            Some(proxy_agent) if !bypass => (proxy_agent, true),
            _ => (&direct_agent, false),
        };
        let started = std::time::Instant::now();
        let outcome = agent.head(url).call();
        let ms = started.elapsed().as_millis() as u64;
        let probe = match outcome {
            Ok(resp) => {
                let status = resp.status().as_u16();
                if status == 407 {
                    all_ok = false;
                    ProbeResult {
                        name: name.into(),
                        ok: false,
                        ms,
                        detail: "Proxy authentication required (HTTP 407).".into(),
                    }
                } else {
                    ProbeResult {
                        name: name.into(),
                        ok: true,
                        ms,
                        detail: if via_proxy {
                            format!("Reachable via proxy ({ms} ms)")
                        } else {
                            format!("Reachable directly ({ms} ms)")
                        },
                    }
                }
            }
            Err(error) => {
                all_ok = false;
                let detail = crate::provider::http::proxy_error(&error, via_proxy)
                    .unwrap_or_else(|| crate::provider::http::service_error(name, error))
                    .to_string();
                ProbeResult {
                    name: name.into(),
                    ok: false,
                    ms,
                    detail,
                }
            }
        };
        results.push(probe);
    }

    serde_json::json!({
        "ok": all_ok,
        "proxy": proxy_label,
        "source": proxy_source,
        "warning": warning,
        "results": results,
    })
}
