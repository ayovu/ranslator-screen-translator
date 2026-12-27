//! Curated one-click downloader for Piper neural voices.
//!
//! Security guarantees:
//! * No arbitrary URLs are accepted: callers specify only a voice ID from [`CATALOG`].
//! * Every initial request starts with [`ALLOWED_BASE`] (`https://huggingface.co/rhasspy/piper-voices/`).
//! * Redirects are followed manually (at most [`MAX_REDIRECTS`] hops) and every hop must stay on
//!   HTTPS and an allowlisted Hugging Face host (`huggingface.co`, `*.huggingface.co`, `hf.co`,
//!   `*.hf.co`) with no embedded credentials.
//! * Both `.onnx` and `.onnx.json` are streamed into private temporary files inside the target
//!   directory with strict byte limits and incremental SHA-256 verification before atomic rename.
//! * No shell commands are invoked; cancellation cleans up temporary files immediately.
use crate::{process::Cancellation, provider::http};
use anyhow::{Context, Result, anyhow, bail};
use sha2::{Digest, Sha256};
use std::{
    fs,
    io::{Read, Write},
    path::Path,
    sync::atomic::Ordering,
    time::{Duration, Instant},
};

/// Strict HTTPS prefix for all curated Piper voice downloads.
pub const ALLOWED_BASE: &str = "https://huggingface.co/rhasspy/piper-voices/";
/// Pinned upstream commit in `rhasspy/piper-voices` so byte counts and SHA-256 digests stay stable.
const REVISION: &str = "6992629d6fdfcf57cbf19cae34e747a532a390f6";
const MAX_REDIRECTS: usize = 4;
const REQUEST_TIMEOUT: Duration = Duration::from_secs(300);
const RECV_TIMEOUT: Duration = Duration::from_secs(15);
const PROGRESS_INTERVAL: Duration = Duration::from_millis(200);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CuratedVoice {
    pub id: &'static str,
    pub language: &'static str,
    pub speaker: &'static str,
    pub quality: &'static str,
    pub path: &'static str,
    pub onnx_bytes: u64,
    pub onnx_sha256: &'static str,
    pub json_bytes: u64,
    pub json_sha256: &'static str,
}

impl CuratedVoice {
    pub fn total_bytes(&self) -> u64 {
        self.onnx_bytes + self.json_bytes
    }

    pub fn onnx_url(&self) -> String {
        format!("{ALLOWED_BASE}resolve/{REVISION}/{}.onnx", self.path)
    }

    pub fn json_url(&self) -> String {
        format!("{ALLOWED_BASE}resolve/{REVISION}/{}.onnx.json", self.path)
    }
}

/// Curated natural neural voices from the official `rhasspy/piper-voices` collection.
pub const CATALOG: &[CuratedVoice] = &[
    CuratedVoice {
        id: "en_GB-cori-high",
        language: "en-gb",
        speaker: "Cori",
        quality: "high",
        path: "en/en_GB/cori/high/en_GB-cori-high",
        onnx_bytes: 114_219_352,
        onnx_sha256: "470b4dd634c98f8a4850d7626ffc3dfc90774628eeef6605a6dd8f88f30a5903",
        json_bytes: 4_963,
        json_sha256: "9e7fb5b5671612c22f3c81cbe46c1ae87b031a4632bcb509e499dad6f1e2adec",
    },
    CuratedVoice {
        id: "en_US-lessac-high",
        language: "en-us",
        speaker: "Lessac",
        quality: "high",
        path: "en/en_US/lessac/high/en_US-lessac-high",
        onnx_bytes: 113_895_201,
        onnx_sha256: "4cabf7c3a638017137f34a1516522032d4fe3f38228a843cc9b764ddcbcd9e09",
        json_bytes: 4_883,
        json_sha256: "db42b97d9859f257bc1561b8ed980e7fb2398402050a74ddd6cbec931a92412f",
    },
    CuratedVoice {
        id: "uk_UA-tetiana-high",
        language: "uk-ua",
        speaker: "Tetiana",
        quality: "high",
        path: "uk/uk_UA/tetiana/high/uk_UA-tetiana-high",
        onnx_bytes: 114_204_024,
        onnx_sha256: "1206d8447b99632badeb63d6132241f76cf551874e5254eb8836db36aed7c85c",
        json_bytes: 4_905,
        json_sha256: "c96a051028976afc74269f73470651384deb6872431f890cad3b6424d09e812b",
    },
    CuratedVoice {
        id: "ru_RU-dmitri-medium",
        language: "ru-ru",
        speaker: "Dmitri",
        quality: "medium",
        path: "ru/ru_RU/dmitri/medium/ru_RU-dmitri-medium",
        onnx_bytes: 63_221_984,
        onnx_sha256: "9ed9941bac7373f2ec1be36627e0e71a349a59ca5522d4363fd50701db05193a",
        json_bytes: 6_197,
        json_sha256: "c3741c9c1558fc38e902fd80d39155c32a7d019d7d17e3a43eac66b7bd3fbe09",
    },
    CuratedVoice {
        id: "de_DE-thorsten-high",
        language: "de-de",
        speaker: "Thorsten",
        quality: "high",
        path: "de/de_DE/thorsten/high/de_DE-thorsten-high",
        onnx_bytes: 113_895_201,
        onnx_sha256: "9df1c43c61149ef9b39e618e2b861fbe41e1fcea9390b2dac62e8761573ea4f1",
        json_bytes: 4_875,
        json_sha256: "6de734444e4c3f9e33b7ebe2746dbc19b71e85f613e79c65acf623200b99a76a",
    },
    CuratedVoice {
        id: "fr_FR-siwis-medium",
        language: "fr-fr",
        speaker: "Siwis",
        quality: "medium",
        path: "fr/fr_FR/siwis/medium/fr_FR-siwis-medium",
        onnx_bytes: 63_221_984,
        onnx_sha256: "b1d946fd68d0347155fa59bce0a018924abbef3c1561181db45ca463d83963ef",
        json_bytes: 6_369,
        json_sha256: "3b3efdbcdcae930c40d8255527170ec5c87bf05e510b67f53d75fd028df40f43",
    },
    CuratedVoice {
        id: "es_ES-davefx-medium",
        language: "es-es",
        speaker: "DaveFX",
        quality: "medium",
        path: "es/es_ES/davefx/medium/es_ES-davefx-medium",
        onnx_bytes: 63_221_984,
        onnx_sha256: "d2c9224e122321aac3c33343957fff4d0f465226cb74c66b0f520ca3f8c0dd07",
        json_bytes: 6_175,
        json_sha256: "7d82d069eccca0f87963bd23c33166fe1ef6d24a6b231543931bfe692397f256",
    },
    CuratedVoice {
        id: "pl_PL-gosia-medium",
        language: "pl-pl",
        speaker: "Gosia",
        quality: "medium",
        path: "pl/pl_PL/gosia/medium/pl_PL-gosia-medium",
        onnx_bytes: 63_221_984,
        onnx_sha256: "d322ded1f1daffeab41bbacd43d6f62ac83a4a5d4d63a297aa39f345f506b358",
        json_bytes: 6_131,
        json_sha256: "f0cc2f4f53d60274a79bf6ec9d8d17c02e188ae3c7cc170f6d308a97526c351b",
    },
];

pub fn lookup(id: &str) -> Option<&'static CuratedVoice> {
    CATALOG.iter().find(|voice| voice.id == id)
}

/// Validates an initial catalog URL against the strict `rhasspy/piper-voices` HTTPS allowlist.
pub fn validate_source_url(url: &str) -> Result<()> {
    if !url.starts_with(ALLOWED_BASE) {
        bail!("Voice downloads are restricted to the official Piper voices catalog.");
    }
    let uri: ureq::http::Uri = url
        .parse()
        .context("Voice download address is not a valid URL.")?;
    if uri.scheme_str() != Some("https") {
        bail!("Voice downloads require HTTPS.");
    }
    if uri.host() != Some("huggingface.co") || !uri.path().starts_with("/rhasspy/piper-voices/") {
        bail!("Voice downloads are restricted to the official Piper voices catalog.");
    }
    if uri.authority().is_some_and(|a| a.as_str().contains('@')) {
        bail!("Voice download address may not contain credentials.");
    }
    if uri
        .path()
        .split('/')
        .any(|segment| segment == ".." || segment.contains('\\'))
    {
        bail!("Voice download address contains an invalid path.");
    }
    Ok(())
}

/// Whether `host` belongs to Hugging Face's official download CDN (`huggingface.co` or `hf.co`).
fn is_allowed_cdn_host(host: &str) -> bool {
    let host = host.to_ascii_lowercase();
    host == "huggingface.co"
        || host.ends_with(".huggingface.co")
        || host == "hf.co"
        || host.ends_with(".hf.co")
}

/// Resolves a redirect `Location` relative to `current` and verifies it remains on HTTPS and an
/// allowlisted Hugging Face host.
pub fn validate_redirect_url(current: &str, location: &str) -> Result<String> {
    let location = location.trim();
    if location.is_empty() {
        bail!("Voice download redirect did not specify a destination.");
    }
    let resolved = if location.starts_with('/') && !location.starts_with("//") {
        let base: ureq::http::Uri = current
            .parse()
            .context("Voice download base URL is invalid.")?;
        let authority = base
            .authority()
            .context("Voice download base URL is missing a host.")?;
        format!("https://{authority}{location}")
    } else {
        location.to_owned()
    };
    let uri: ureq::http::Uri = resolved
        .parse()
        .context("Voice download redirect address is not a valid URL.")?;
    if uri.scheme_str() != Some("https") {
        bail!("Voice download redirect must use HTTPS.");
    }
    let host = uri
        .host()
        .context("Voice download redirect is missing a host.")?;
    if !is_allowed_cdn_host(host) {
        bail!("Voice download redirected outside the allowed host.");
    }
    if uri.authority().is_some_and(|a| a.as_str().contains('@')) {
        bail!("Voice download redirect may not contain credentials.");
    }
    Ok(resolved)
}

/// Downloads and verifies `voice_id` into `directory`, writing temporary files first and
/// atomically moving both `.onnx.json` and `.onnx` into place only after full SHA-256 verification.
pub fn install(
    voice_id: &str,
    directory: &Path,
    cancel: &Cancellation,
    mut on_progress: impl FnMut(u64, u64),
) -> Result<()> {
    let voice = lookup(voice_id).context("Unknown Piper voice.")?;
    if !directory.is_absolute() {
        bail!("Choose the folder with Piper voices by its full path.");
    }
    if !voice
        .id
        .chars()
        .all(|c| c.is_ascii_alphanumeric() || matches!(c, '_' | '-'))
    {
        bail!("Invalid voice name.");
    }
    if cancel.load(Ordering::Relaxed) {
        bail!("Voice download cancelled.");
    }
    fs::create_dir_all(directory).context("Could not create the Piper voices folder.")?;

    let total = voice.total_bytes();
    on_progress(0, total);

    let json_url = voice.json_url();
    let onnx_url = voice.onnx_url();
    validate_source_url(&json_url)?;
    validate_source_url(&onnx_url)?;

    let json_temp = download_verified(
        &json_url,
        directory,
        voice.json_bytes,
        voice.json_sha256,
        cancel,
        |written| on_progress(written, total),
    )?;
    let onnx_temp = download_verified(
        &onnx_url,
        directory,
        voice.onnx_bytes,
        voice.onnx_sha256,
        cancel,
        |written| on_progress(voice.json_bytes + written, total),
    )?;

    if cancel.load(Ordering::Relaxed) {
        bail!("Voice download cancelled.");
    }

    let json_dest = directory.join(format!("{}.onnx.json", voice.id));
    let onnx_dest = directory.join(format!("{}.onnx", voice.id));
    persist_pair(json_temp, &json_dest, onnx_temp, &onnx_dest)?;
    on_progress(total, total);
    Ok(())
}

fn persist_pair(
    json_temp: tempfile::NamedTempFile,
    json_dest: &Path,
    onnx_temp: tempfile::NamedTempFile,
    onnx_dest: &Path,
) -> Result<()> {
    json_temp
        .persist(json_dest)
        .map_err(|e| anyhow!("Could not save the voice configuration: {}", e.error))?;
    if let Err(e) = onnx_temp.persist(onnx_dest) {
        let _ = fs::remove_file(json_dest);
        bail!("Could not save the voice model: {}", e.error);
    }
    Ok(())
}

fn fetch_following_allowlisted(
    initial_url: &str,
    cancel: &Cancellation,
) -> Result<ureq::http::Response<ureq::Body>> {
    let mut url = initial_url.to_owned();
    for _ in 0..=MAX_REDIRECTS {
        if cancel.load(Ordering::Relaxed) {
            bail!("Voice download cancelled.");
        }
        let (agent, via_proxy) = http::agent_for(&url)?;
        let response = agent
            .get(&url)
            .config()
            .timeout_global(Some(REQUEST_TIMEOUT))
            .timeout_recv_body(Some(RECV_TIMEOUT))
            .max_redirects(0)
            .http_status_as_error(false)
            .build()
            .call()
            .map_err(|error| {
                http::proxy_error(&error, via_proxy).unwrap_or_else(|| {
                    anyhow!(
                        "Could not download the voice file. Check your connection or proxy settings and try again."
                    )
                })
            })?;
        let status = response.status().as_u16();
        if matches!(status, 301 | 302 | 303 | 307 | 308) {
            let location = response
                .headers()
                .get("location")
                .and_then(|value| value.to_str().ok())
                .context("Voice download redirect was missing a destination.")?;
            url = validate_redirect_url(&url, location)?;
            continue;
        }
        if !(200..300).contains(&status) {
            bail!("The voice server returned an error (HTTP {status}). Try again later.");
        }
        return Ok(response);
    }
    bail!("Voice download followed too many redirects.");
}

fn download_verified(
    url: &str,
    directory: &Path,
    expected_bytes: u64,
    expected_sha256: &str,
    cancel: &Cancellation,
    mut on_bytes: impl FnMut(u64),
) -> Result<tempfile::NamedTempFile> {
    let mut response = fetch_following_allowlisted(url, cancel)?;
    stream_to_temp(
        response.body_mut().as_reader(),
        directory,
        expected_bytes,
        expected_sha256,
        cancel,
        &mut on_bytes,
    )
}

fn stream_to_temp(
    reader: impl Read,
    directory: &Path,
    expected_bytes: u64,
    expected_sha256: &str,
    cancel: &Cancellation,
    on_bytes: &mut impl FnMut(u64),
) -> Result<tempfile::NamedTempFile> {
    let mut temp = tempfile::NamedTempFile::new_in(directory)
        .context("Could not create a temporary file for the voice download.")?;
    let mut limited = reader.take(expected_bytes.saturating_add(1));
    let mut hasher = Sha256::new();
    let mut buffer = [0u8; 65_536];
    let mut written: u64 = 0;
    let mut last_report = Instant::now();
    loop {
        if cancel.load(Ordering::Relaxed) {
            bail!("Voice download cancelled.");
        }
        let count = limited
            .read(&mut buffer)
            .context("Voice download was interrupted. Try again.")?;
        if count == 0 {
            break;
        }
        written = written.saturating_add(count as u64);
        if written > expected_bytes {
            bail!("Voice download exceeded its expected size. Nothing was installed.");
        }
        hasher.update(&buffer[..count]);
        temp.write_all(&buffer[..count])
            .context("Could not write the voice file. Check the free disk space.")?;
        if last_report.elapsed() >= PROGRESS_INTERVAL {
            on_bytes(written);
            last_report = Instant::now();
        }
    }
    if cancel.load(Ordering::Relaxed) {
        bail!("Voice download cancelled.");
    }
    let digest = format!("{:x}", hasher.finalize());
    if written != expected_bytes || digest != expected_sha256 {
        bail!("Voice download failed its checksum. Nothing was installed; try again.");
    }
    temp.as_file()
        .sync_all()
        .context("Could not finish writing the voice file.")?;
    on_bytes(written);
    Ok(temp)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    #[test]
    fn curated_catalog_urls_pass_strict_https_allowlist() {
        assert!(!CATALOG.is_empty());
        for voice in CATALOG {
            validate_source_url(&voice.onnx_url()).unwrap();
            validate_source_url(&voice.json_url()).unwrap();
            assert_eq!(voice.onnx_sha256.len(), 64);
            assert_eq!(voice.json_sha256.len(), 64);
            assert!(voice.onnx_bytes > 0 && voice.json_bytes > 0);
        }
        for bad in [
            "http://huggingface.co/rhasspy/piper-voices/resolve/main/en.onnx",
            "https://evil.example/rhasspy/piper-voices/resolve/main/en.onnx",
            "https://huggingface.co/other-user/repo/resolve/main/en.onnx",
            "https://evil-huggingface.co/rhasspy/piper-voices/resolve/main/en.onnx",
            "https://user:pass@huggingface.co/rhasspy/piper-voices/resolve/main/en.onnx",
            "https://huggingface.co/rhasspy/piper-voices/resolve/main/../../etc/passwd",
            "file:///etc/passwd",
        ] {
            assert!(validate_source_url(bad).is_err(), "{bad}");
        }
    }

    #[test]
    fn redirects_stay_on_https_and_allowlisted_hosts() {
        let base = "https://huggingface.co/rhasspy/piper-voices/resolve/main/voice.onnx";
        assert_eq!(
            validate_redirect_url(base, "/api/resolve-cache/models/rhasspy/piper-voices/abc")
                .unwrap(),
            "https://huggingface.co/api/resolve-cache/models/rhasspy/piper-voices/abc"
        );
        assert!(validate_redirect_url(base, "https://us.aws.cdn.hf.co/xet-bridge-us/file").is_ok());
        assert!(validate_redirect_url(base, "https://cdn-lfs.huggingface.co/file").is_ok());
        assert!(validate_redirect_url(base, "https://hf.co/file").is_ok());
        for bad in [
            "",
            "http://us.aws.cdn.hf.co/xet-bridge-us/file",
            "https://evil-hf.co/file",
            "https://evil-huggingface.co/file",
            "https://attacker.example/file",
            "//attacker.example/file",
            "https://user@us.aws.cdn.hf.co/file",
        ] {
            assert!(validate_redirect_url(base, bad).is_err(), "{bad}");
        }
    }

    #[test]
    fn streaming_verifies_checksum_size_cancellation_and_atomic_persist() {
        let dir = tempfile::tempdir().unwrap();
        let data = b"synthetic neural voice weights";
        let sha = format!("{:x}", Sha256::digest(data));
        let cancel = Cancellation::default();

        // Valid stream persists atomically.
        let mut reported = Vec::new();
        let temp = stream_to_temp(
            Cursor::new(data),
            dir.path(),
            data.len() as u64,
            &sha,
            &cancel,
            &mut |n| reported.push(n),
        )
        .unwrap();
        assert_eq!(reported.last(), Some(&(data.len() as u64)));
        let cfg_data = br#"{"language":{"code":"en_US"}}"#;
        let cfg_sha = format!("{:x}", Sha256::digest(cfg_data));
        let cfg_temp = stream_to_temp(
            Cursor::new(cfg_data),
            dir.path(),
            cfg_data.len() as u64,
            &cfg_sha,
            &cancel,
            &mut |_| (),
        )
        .unwrap();
        let json_dest = dir.path().join("demo.onnx.json");
        let onnx_dest = dir.path().join("demo.onnx");
        persist_pair(cfg_temp, &json_dest, temp, &onnx_dest).unwrap();
        assert_eq!(fs::read(&onnx_dest).unwrap(), data);
        assert_eq!(fs::read(&json_dest).unwrap(), cfg_data);

        // Wrong checksum fails and leaves no leftover temp file.
        let before_entries = fs::read_dir(dir.path()).unwrap().count();
        let bad_sha = "0".repeat(64);
        assert!(
            stream_to_temp(
                Cursor::new(data),
                dir.path(),
                data.len() as u64,
                &bad_sha,
                &cancel,
                &mut |_| (),
            )
            .is_err()
        );
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), before_entries);

        // Oversized stream fails immediately.
        assert!(
            stream_to_temp(
                Cursor::new(data),
                dir.path(),
                (data.len() - 1) as u64,
                &sha,
                &cancel,
                &mut |_| (),
            )
            .is_err()
        );
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), before_entries);

        // Cancellation fails and leaves no leftover temp file.
        let cancelled = Cancellation::new(true.into());
        assert!(
            stream_to_temp(
                Cursor::new(data),
                dir.path(),
                data.len() as u64,
                &sha,
                &cancelled,
                &mut |_| (),
            )
            .is_err()
        );
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), before_entries);
    }
}
