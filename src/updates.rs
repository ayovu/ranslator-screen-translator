use crate::provider::http;
use anyhow::Result;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    cmp::Ordering,
    fs,
    io::{Read, Write},
    path::{Path, PathBuf},
    time::{Duration, SystemTime, UNIX_EPOCH},
};

pub const RELEASES_API_URL: &str =
    "https://api.github.com/repos/ayovu/ranslator-screen-translator/releases?per_page=10";
pub const ALLOWED_RELEASE_URL_PREFIX: &str =
    "https://github.com/ayovu/ranslator-screen-translator/releases/";
pub const CHECK_INTERVAL_SECS: u64 = 24 * 60 * 60;
pub const STARTUP_DELAY_SECS: u64 = 15;
const REQUEST_TIMEOUT_SECS: u64 = 10;
const MAX_BODY_BYTES: usize = 512 * 1024;
const MAX_NOTES_CHARS: usize = 2_000;

#[derive(Clone, Debug, Eq, PartialEq)]
enum PreIdent {
    Num(u64),
    Alpha(String),
}

impl Ord for PreIdent {
    fn cmp(&self, other: &Self) -> Ordering {
        match (self, other) {
            (Self::Num(a), Self::Num(b)) => a.cmp(b),
            (Self::Num(_), Self::Alpha(_)) => Ordering::Less,
            (Self::Alpha(_), Self::Num(_)) => Ordering::Greater,
            (Self::Alpha(a), Self::Alpha(b)) => a.cmp(b),
        }
    }
}

impl PartialOrd for PreIdent {
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}

/// SemVer 2.0 version with prerelease ordering (`0.3.0-beta.1 < 0.3.0-beta.2 < 0.3.0 < 0.3.1`).
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Version {
    pub major: u64,
    pub minor: u64,
    pub patch: u64,
    pre: Vec<PreIdent>,
    raw: String,
}

impl Version {
    pub fn parse(input: &str) -> Option<Self> {
        let trimmed = input.trim();
        let stripped = trimmed
            .strip_prefix('v')
            .or_else(|| trimmed.strip_prefix('V'))
            .unwrap_or(trimmed);
        // Ignore SemVer build metadata (`+...`) for precedence.
        let without_build = stripped.split('+').next()?;
        let (core, pre_str) = match without_build.split_once('-') {
            Some((c, p)) if !p.is_empty() => (c, Some(p)),
            Some(_) => return None,
            None => (without_build, None),
        };
        let mut parts = core.split('.');
        let major = parts.next()?.parse::<u64>().ok()?;
        let minor = parts.next()?.parse::<u64>().ok()?;
        let patch = parts.next()?.parse::<u64>().ok()?;
        if parts.next().is_some() {
            return None;
        }
        let mut pre = Vec::new();
        if let Some(pre_str) = pre_str {
            for ident in pre_str.split('.') {
                if ident.is_empty()
                    || !ident
                        .bytes()
                        .all(|b| b.is_ascii_alphanumeric() || b == b'-')
                {
                    return None;
                }
                if ident.bytes().all(|b| b.is_ascii_digit()) {
                    pre.push(PreIdent::Num(ident.parse::<u64>().ok()?));
                } else {
                    pre.push(PreIdent::Alpha(ident.to_string()));
                }
            }
        }
        Some(Self {
            major,
            minor,
            patch,
            pre,
            raw: without_build.to_string(),
        })
    }

    pub fn is_prerelease(&self) -> bool {
        !self.pre.is_empty()
    }

    pub fn as_str(&self) -> &str {
        &self.raw
    }
}

impl Ord for Version {
    fn cmp(&self, other: &Self) -> Ordering {
        (self.major, self.minor, self.patch)
            .cmp(&(other.major, other.minor, other.patch))
            .then_with(|| match (self.pre.is_empty(), other.pre.is_empty()) {
                (true, true) => Ordering::Equal,
                (true, false) => Ordering::Greater,
                (false, true) => Ordering::Less,
                (false, false) => self.pre.cmp(&other.pre),
            })
    }
}

impl PartialOrd for Version {
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}

/// Strict allowlist for release links opened from the update dialog.
pub fn is_allowed_release_url(url: &str) -> bool {
    let trimmed = url.trim();
    if trimmed.len() > 512 || !trimmed.starts_with(ALLOWED_RELEASE_URL_PREFIX) {
        return false;
    }
    let tail = &trimmed[ALLOWED_RELEASE_URL_PREFIX.len()..];
    if tail.is_empty() {
        return false;
    }
    !trimmed.bytes().any(|b| b.is_ascii_control() || b == b' ')
        && !tail.contains("..")
        && !trimmed.contains('@')
}

/// Converts GitHub release notes (Markdown / HTML) into bounded plain text without clickable
/// markup or raw HTML.
pub fn plain_text_notes(raw: &str) -> String {
    // 1. Strip HTML tags (<...>).
    let mut no_html = String::with_capacity(raw.len());
    let mut in_tag = false;
    for ch in raw.chars() {
        match ch {
            '<' => in_tag = true,
            '>' if in_tag => in_tag = false,
            _ if !in_tag => no_html.push(ch),
            _ => {}
        }
    }
    // 2. Decode common safe entities.
    let decoded = no_html
        .replace("&amp;", "&")
        .replace("&lt;", "<")
        .replace("&gt;", ">")
        .replace("&quot;", "\"")
        .replace("&#39;", "'")
        .replace("&nbsp;", " ");

    // 3. Simplify Markdown links/images (`![alt](url)` -> `alt`, `[label](url)` -> `label`).
    let mut text = strip_markdown_links(&decoded);
    text = text.replace('\r', "");

    // 4. Clean lines: strip heading `#`, emphasis markers, code ticks, and control chars.
    // Tables read as one line per row ("cell — cell", without the header row), list items as
    // bullets; code fences, table rules and horizontal rules are dropped. A leading `# ` title
    // repeats the release name the window already shows.
    let source: Vec<&str> = text.lines().collect();
    let mut lines = Vec::new();
    let mut blank_run = 0usize;
    let mut seen_text = false;
    for (index, raw_line) in source.iter().enumerate() {
        let indent = raw_line.len() - raw_line.trim_start().len();
        let mut line = raw_line.trim().to_string();
        if line.starts_with("```") || line.starts_with("~~~") || is_rule_line(&line) {
            continue;
        }
        if is_table_row(&line) {
            if source
                .get(index + 1)
                .is_some_and(|next| is_rule_line(next.trim()))
            {
                continue; // The header row.
            }
            line = line
                .trim_matches('|')
                .split('|')
                .map(str::trim)
                .filter(|cell| !cell.is_empty())
                .collect::<Vec<_>>()
                .join(" — ");
        }
        if !seen_text && line.starts_with("# ") {
            seen_text = true;
            continue;
        }
        if line.starts_with('#') {
            line = line.trim_start_matches('#').trim().to_string();
        }
        if let Some(rest) = line.strip_prefix("> ") {
            line = rest.to_string();
        }
        if let Some(rest) = ["- ", "* ", "+ ", "• "]
            .iter()
            .find_map(|bullet| line.strip_prefix(bullet))
        {
            line = format!(
                "{}• {}",
                if indent >= 2 { "    " } else { "" },
                rest.trim_start()
            );
        }
        line = line
            .replace("**", "")
            .replace("__", "")
            .replace('`', "")
            .chars()
            .filter(|c| !c.is_control() || *c == '\t')
            .collect();
        let line = line.trim_end();
        if line.trim().is_empty() {
            blank_run += 1;
            if blank_run == 1 && !lines.is_empty() {
                lines.push(String::new());
            }
        } else {
            seen_text = true;
            blank_run = 0;
            lines.push(line.to_string());
        }
    }
    while lines.last().is_some_and(String::is_empty) {
        lines.pop();
    }
    let joined = lines.join("\n");
    if joined.chars().count() <= MAX_NOTES_CHARS {
        return joined;
    }
    let mut truncated: String = joined.chars().take(MAX_NOTES_CHARS - 1).collect();
    truncated = truncated.trim_end().to_string();
    truncated.push('…');
    truncated
}

/// A Markdown table row: `| a | b |` (or `a | b` with at least two cells).
fn is_table_row(line: &str) -> bool {
    line.starts_with('|') && line.len() > 1 && line[1..].contains('|')
}

/// A table's header rule (`| --- | :---: |`) or a horizontal rule (`---`, `***`, `___`).
fn is_rule_line(line: &str) -> bool {
    line.chars()
        .filter(|c| matches!(c, '-' | '*' | '_'))
        .count()
        >= 3
        && line
            .chars()
            .all(|c| matches!(c, '|' | ':' | '-' | '*' | '_' | ' '))
}

fn strip_markdown_links(input: &str) -> String {
    let bytes = input.as_bytes();
    let mut out = String::with_capacity(input.len());
    let mut i = 0;
    while i < bytes.len() {
        let is_image = bytes[i] == b'!' && i + 1 < bytes.len() && bytes[i + 1] == b'[';
        let bracket_start = if is_image {
            i + 1
        } else if bytes[i] == b'[' {
            i
        } else {
            let ch = input[i..].chars().next().unwrap();
            out.push(ch);
            i += ch.len_utf8();
            continue;
        };
        if let Some(close_bracket_rel) = input[bracket_start + 1..].find(']') {
            let close_bracket = bracket_start + 1 + close_bracket_rel;
            if close_bracket + 1 < bytes.len()
                && bytes[close_bracket + 1] == b'('
                && let Some(close_paren_rel) = input[close_bracket + 2..].find(')')
            {
                let label = &input[bracket_start + 1..close_bracket];
                out.push_str(label);
                i = close_bracket + 2 + close_paren_rel + 1;
                continue;
            }
        }
        let ch = input[i..].chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

pub fn detect_install_kind(
    is_flatpak: bool,
    is_appimage: bool,
    exe_or_bundle: Option<&Path>,
) -> &'static str {
    if is_flatpak {
        return "flatpak";
    }
    if is_appimage {
        return "appimage";
    }
    if let Some(path) = exe_or_bundle {
        let s = path.to_string_lossy();
        if s.starts_with("/usr/") || s.starts_with("/opt/") {
            return "package_manager";
        }
    }
    "portable"
}

pub fn install_kind() -> &'static str {
    let is_flatpak =
        Path::new("/.flatpak-info").exists() || std::env::var_os("FLATPAK_ID").is_some();
    let is_appimage = std::env::var_os("APPIMAGE").is_some();
    let bundle_or_exe = std::env::var_os("RANSLATOR_BUNDLE")
        .map(PathBuf::from)
        .or_else(|| std::env::current_exe().ok());
    detect_install_kind(is_flatpak, is_appimage, bundle_or_exe.as_deref())
}

pub fn now_unix() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs()
}

pub fn state_path() -> PathBuf {
    if let Some(path) = std::env::var_os("RANSLATOR_UPDATE_STATE") {
        return path.into();
    }
    let base = if cfg!(target_os = "macos") {
        PathBuf::from(std::env::var_os("HOME").unwrap_or_default())
            .join("Library/Application Support")
    } else {
        std::env::var_os("XDG_STATE_HOME")
            .map(PathBuf::from)
            .unwrap_or_else(|| {
                PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".local/state")
            })
    };
    base.join("ranslator/updates.json")
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
pub struct UpdateState {
    pub last_checked_unix: u64,
    pub etag: String,
    pub skipped_version: String,
    pub latest_version: String,
    pub latest_url: String,
    pub latest_notes: String,
}

impl UpdateState {
    pub fn load(path: &Path) -> Self {
        fs::read(path)
            .ok()
            .and_then(|bytes| serde_json::from_slice(&bytes).ok())
            .unwrap_or_default()
    }

    pub fn save(&self, path: &Path) -> Result<()> {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent)?;
        }
        let data = serde_json::to_vec_pretty(self)?;
        let tmp = path.with_extension("json.tmp");
        let mut file = fs::File::create(&tmp)?;
        file.write_all(&data)?;
        file.sync_all()?;
        drop(file);
        fs::rename(tmp, path)?;
        Ok(())
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UpdateStatus {
    pub state: &'static str, // "idle" | "up_to_date" | "available" | "error"
    pub current: String,
    pub latest: String,
    pub url: String,
    pub notes: String,
    pub checked_at: u64,
    pub manual: bool,
    pub error: String,
}

impl UpdateStatus {
    /// The same message marked as a preview: the window opens, the update state stays as it is.
    pub fn to_preview_message(&self) -> Value {
        let mut message = self.to_message();
        message["preview"] = json!(true);
        message
    }

    pub fn to_message(&self) -> Value {
        json!({
            "type": "update_status",
            "state": self.state,
            "current": self.current,
            "latest": self.latest,
            "url": self.url,
            "notes": self.notes,
            "checked_at": self.checked_at,
            "manual": self.manual,
            "error": self.error,
        })
    }
}

#[derive(Deserialize)]
struct GithubRelease {
    #[serde(default)]
    tag_name: String,
    #[serde(default)]
    html_url: String,
    #[serde(default)]
    body: Option<String>,
    #[serde(default)]
    draft: bool,
    #[serde(default)]
    prerelease: bool,
}

fn select_best_release(
    current: &Version,
    releases: &[GithubRelease],
) -> Option<(Version, String, String)> {
    let mut best: Option<(Version, String, String)> = None;
    for r in releases {
        if r.draft {
            continue;
        }
        let Some(ver) = Version::parse(&r.tag_name) else {
            continue;
        };
        if !current.is_prerelease() && (r.prerelease || ver.is_prerelease()) {
            continue;
        }
        if ver <= *current {
            continue;
        }
        if !is_allowed_release_url(&r.html_url) {
            continue;
        }
        let replace = match &best {
            None => true,
            Some((best_ver, _, _)) => ver > *best_ver,
        };
        if replace {
            let notes = plain_text_notes(r.body.as_deref().unwrap_or(""));
            best = Some((ver, r.html_url.trim().to_string(), notes));
        }
    }
    best
}

fn status_from_state(current: &Version, state: &UpdateState, manual: bool) -> UpdateStatus {
    let available = Version::parse(&state.latest_version).filter(|latest| {
        *latest > *current
            && (current.is_prerelease() || !latest.is_prerelease())
            && state.skipped_version != latest.as_str()
            && is_allowed_release_url(&state.latest_url)
    });
    if let Some(latest) = available {
        UpdateStatus {
            state: "available",
            current: current.as_str().to_string(),
            latest: latest.as_str().to_string(),
            url: state.latest_url.clone(),
            // Notes saved by an earlier version kept Markdown tables; the same cleanup again
            // leaves cleaned notes as they are.
            notes: plain_text_notes(&state.latest_notes),
            checked_at: state.last_checked_unix,
            manual,
            error: String::new(),
        }
    } else {
        UpdateStatus {
            state: if state.last_checked_unix > 0 {
                "up_to_date"
            } else {
                "idle"
            },
            current: current.as_str().to_string(),
            latest: String::new(),
            url: String::new(),
            notes: String::new(),
            checked_at: state.last_checked_unix,
            manual,
            error: String::new(),
        }
    }
}

pub fn cached_status(current_version: &str, state_path: &Path) -> UpdateStatus {
    let Some(current) = Version::parse(current_version) else {
        return UpdateStatus {
            state: "idle",
            current: current_version.to_string(),
            latest: String::new(),
            url: String::new(),
            notes: String::new(),
            checked_at: 0,
            manual: false,
            error: String::new(),
        };
    };
    let state = UpdateState::load(state_path);
    status_from_state(&current, &state, false)
}

pub fn skip_version(state_path: &Path, current_version: &str, version: &str) -> UpdateStatus {
    let mut state = UpdateState::load(state_path);
    let normalized = Version::parse(version)
        .map(|v| v.as_str().to_string())
        .unwrap_or_else(|| version.trim().to_string());
    state.skipped_version = normalized;
    let _ = state.save(state_path);
    cached_status(current_version, state_path)
}

/// Checks for updates using `endpoint` (GitHub Releases API in production, local mock server in
/// tests). When `force` is false, enforces the 24-hour cache interval and stays silent on all
/// network/HTTP/parse errors.
const CHECK_FAILED: &str = "Could not check for updates right now.";

enum Fetched {
    NotModified,
    Releases(Vec<GithubRelease>, String),
}

/// One request to the Releases API through the configured proxy, with `etag` when there is one.
/// Errors are the message for the person who asked (a proxy error names the proxy).
fn fetch_releases(endpoint: &str, current: &Version, etag: &str) -> Result<Fetched, String> {
    let (agent, via_proxy) = http::agent_for(endpoint).map_err(|err| err.to_string())?;
    let mut req = agent
        .get(endpoint)
        .header("Accept", "application/vnd.github+json")
        .header("X-GitHub-Api-Version", "2022-11-28")
        .header("User-Agent", &format!("Ranslator/{}", current.as_str()));
    if !etag.is_empty() {
        req = req.header("If-None-Match", etag);
    }
    let response = req
        .config()
        .timeout_global(Some(Duration::from_secs(REQUEST_TIMEOUT_SECS)))
        .http_status_as_error(false)
        .build()
        .call()
        .map_err(|err| {
            http::proxy_error(&err, via_proxy)
                .map(|e| e.to_string())
                .unwrap_or_else(|| CHECK_FAILED.to_string())
        })?;
    match response.status().as_u16() {
        304 => return Ok(Fetched::NotModified),
        200 => {}
        _ => return Err(CHECK_FAILED.to_string()),
    }
    let etag = response
        .headers()
        .get("etag")
        .and_then(|v| v.to_str().ok())
        .map(str::trim)
        .unwrap_or("")
        .to_string();
    let mut body = Vec::new();
    let read_res = response
        .into_body()
        .into_reader()
        .take((MAX_BODY_BYTES + 1) as u64)
        .read_to_end(&mut body);
    if read_res.is_err() || body.len() > MAX_BODY_BYTES {
        return Err(CHECK_FAILED.to_string());
    }
    let releases = serde_json::from_slice(&body).map_err(|_| CHECK_FAILED.to_string())?;
    Ok(Fetched::Releases(releases, etag))
}

/// Notes for `ranslator --update-preview` when the latest release cannot be loaded: a line of
/// each kind release notes have, to judge the window by.
const PREVIEW_SAMPLE_NOTES: &str = "# Ranslator
This is a preview of the update window with sample notes: the latest release could not be \
loaded.

## What's new
- **Search screen area** shows results inside Ranslator.
- Clearer messages when the results view cannot start.
  - Open in browser is the main action then.

## Where it was tested
| Platform | Status |
| --- | --- |
| Arch Linux, KDE Plasma, Wayland | Tested |
| macOS | Not launched |
";

/// The latest published release offered as an update, whatever version runs, so the update
/// window can be opened on demand (`ranslator --update-preview`). The same request and proxy as
/// a check, but the saved update state is neither read (no ETag, no skipped version) nor
/// written. Without `endpoint`, or when the request fails, sample notes for this version.
pub fn preview_at(endpoint: Option<&str>, current_version: &str) -> UpdateStatus {
    let current = Version::parse(current_version);
    // Beta builds are offered betas, stable builds only stable releases (select_best_release).
    let floor = Version::parse(if current.as_ref().is_some_and(Version::is_prerelease) {
        "0.0.0-0"
    } else {
        "0.0.0"
    })
    .expect("a valid version");
    let latest =
        endpoint
            .zip(current.as_ref())
            .and_then(
                |(endpoint, current)| match fetch_releases(endpoint, current, "") {
                    Ok(Fetched::Releases(releases, _)) => select_best_release(&floor, &releases),
                    _ => None,
                },
            );
    let version = current
        .as_ref()
        .map_or(current_version.trim(), Version::as_str)
        .to_string();
    let (latest, url, notes) = match latest {
        Some((latest, url, notes)) => (latest.as_str().to_string(), url, notes),
        None => (
            version.clone(),
            format!("{ALLOWED_RELEASE_URL_PREFIX}tag/v{version}"),
            plain_text_notes(PREVIEW_SAMPLE_NOTES),
        ),
    };
    UpdateStatus {
        state: "available",
        current: version,
        latest,
        url,
        notes,
        checked_at: now_unix(),
        manual: true,
        error: String::new(),
    }
}

/// `preview_at` against GitHub; offline (sample notes) with RANSLATOR_NO_UPDATE_CHECK.
pub fn preview(current_version: &str) -> UpdateStatus {
    let online = std::env::var_os("RANSLATOR_NO_UPDATE_CHECK").is_none();
    preview_at(online.then_some(RELEASES_API_URL), current_version)
}

pub fn check_updates_at(
    endpoint: &str,
    current_version: &str,
    state_path: &Path,
    now: u64,
    force: bool,
) -> Option<UpdateStatus> {
    let current = Version::parse(current_version)?;
    let mut state = UpdateState::load(state_path);
    if !force
        && state.last_checked_unix > 0
        && now.saturating_sub(state.last_checked_unix) < CHECK_INTERVAL_SECS
    {
        return Some(status_from_state(&current, &state, false));
    }

    let (releases, etag) = match fetch_releases(endpoint, &current, &state.etag) {
        Ok(Fetched::Releases(releases, etag)) => (releases, etag),
        Ok(Fetched::NotModified) => {
            state.last_checked_unix = now;
            let _ = state.save(state_path);
            return Some(status_from_state(&current, &state, force));
        }
        Err(error) => {
            if !force {
                return None;
            }
            return Some(UpdateStatus {
                state: "error",
                current: current.as_str().to_string(),
                latest: String::new(),
                url: String::new(),
                notes: String::new(),
                checked_at: state.last_checked_unix,
                manual: true,
                error,
            });
        }
    };

    state.last_checked_unix = now;
    if !etag.is_empty() {
        state.etag = etag;
    }
    if let Some((ver, url, notes)) = select_best_release(&current, &releases) {
        state.latest_version = ver.as_str().to_string();
        state.latest_url = url;
        state.latest_notes = notes;
    } else {
        state.latest_version.clear();
        state.latest_url.clear();
        state.latest_notes.clear();
    }
    let _ = state.save(state_path);
    Some(status_from_state(&current, &state, force))
}

pub fn check_updates(force: bool) -> Option<UpdateStatus> {
    check_updates_at(
        RELEASES_API_URL,
        env!("CARGO_PKG_VERSION"),
        &state_path(),
        now_unix(),
        force,
    )
}
