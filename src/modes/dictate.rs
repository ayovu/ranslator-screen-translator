//! Speech-to-text input for the translator.
//!
//! The interface records the microphone and sends `dictate_transcribe` with a WAV path. A
//! worker thread normalises the audio to 16 kHz mono 16-bit WAV, runs a locally installed
//! engine (Voxtype, whisper.cpp or a custom argv template) through the host adapter and
//! replies `dictate_progress` (the engine that runs), then `dictate_text` or `dictate_error`.
//! `dictate_engines` reports what was found, and `dictate_translate` translates a transcript
//! for the "copy the translation" choice without touching the translator window.
use super::{Context, Emitter};
use crate::{config::Config, history, host, process::Cancellation, provider};
use anyhow::{Context as _, Result, bail};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    path::{Path, PathBuf},
    process::Command,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, Ordering},
    },
    thread,
    time::Duration,
};

/// Engines can load a large model on every call; transcription of a 2-minute recording on a
/// CPU stays well below this.
const TIMEOUT: Duration = Duration::from_secs(180);
const DISCOVERY_TIMEOUT: Duration = Duration::from_secs(6);
const VOXTYPE: &[&str] = &["voxtype"];
const WHISPER_CPP: &[&str] = &["whisper-cli", "whisper-cpp", "whisper.cpp"];
/// Directories searched (on the host) for ggml whisper models, relative to `$HOME` when they do
/// not start with `/`.
const MODEL_DIRECTORIES: &[&str] = &[
    ".local/share/voxtype/models",
    ".local/share/whisper.cpp",
    ".local/share/whisper.cpp/models",
    ".local/share/whisper",
    ".cache/whisper.cpp",
    ".cache/whisper",
    "/usr/share/whisper.cpp/models",
    "/usr/local/share/whisper.cpp/models",
];

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum Engine {
    #[default]
    Auto,
    Voxtype,
    WhisperCpp,
    Custom,
}
impl Engine {
    pub fn id(self) -> &'static str {
        match self {
            Engine::Auto => "auto",
            Engine::Voxtype => "voxtype",
            Engine::WhisperCpp => "whisper-cpp",
            Engine::Custom => "custom",
        }
    }
}

/// What happens to the text of a dictation started from the shortcut, the tray or the menu. A
/// microphone button always puts the text where it was pressed (translator or quick popup).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum After {
    /// Insert into the translator window and translate there (see `auto_translate`).
    #[default]
    Translator,
    /// Translate and show the result in the compact popup.
    Popup,
    /// Copy the recognized text to the clipboard.
    CopyTranscript,
    /// Translate in the background and copy the translation to the clipboard.
    CopyTranslation,
}

/// Bounds of the pause that ends a recording, in seconds.
pub const SILENCE_SECONDS: std::ops::RangeInclusive<f64> = 0.8..=5.0;
/// Bounds of the longest recording, in seconds.
pub const MAX_SECONDS: std::ops::RangeInclusive<u32> = 10..=600;

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    pub enabled: bool,
    pub engine: Engine,
    /// A ggml model for whisper.cpp; empty selects the best model found.
    pub model_path: String,
    /// Argument vector with `{wav}` and `{language}` placeholders. Never run by a shell.
    pub custom_command: Vec<String>,
    /// "auto", "source" (the translator's source language, resolved by the interface when the
    /// recording ends) or a language code passed to the engine.
    pub language: String,
    /// Translate text dictated into the translator at once instead of only inserting it.
    pub auto_translate: bool,
    /// Stop recording after a pause following speech.
    pub stop_on_silence: bool,
    /// Length of that pause, in seconds (see [`SILENCE_SECONDS`]).
    pub silence_seconds: f64,
    /// Recording stops after this many seconds (see [`MAX_SECONDS`]).
    pub max_seconds: u32,
    /// Where the text of a dictation started outside a Ranslator window goes.
    pub after: After,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            engine: Engine::Auto,
            model_path: String::new(),
            custom_command: Vec::new(),
            language: "auto".into(),
            auto_translate: true,
            stop_on_silence: true,
            silence_seconds: 1.5,
            max_seconds: 120,
            after: After::Translator,
        }
    }
}
impl Options {
    pub fn validate(&self) -> Result<()> {
        if self.language != "source" && !valid_language(&self.language) {
            bail!(
                "Dictation language must be \"auto\" or a language code such as \"en\" or \"pt-BR\"."
            );
        }
        if !SILENCE_SECONDS.contains(&self.silence_seconds) {
            bail!("The pause that ends dictation must be between 0.8 and 5 seconds.");
        }
        if !MAX_SECONDS.contains(&self.max_seconds) {
            bail!("The longest dictation must be between 10 seconds and 10 minutes.");
        }
        if !self.model_path.is_empty() && !Path::new(&self.model_path).is_absolute() {
            bail!("Dictation model path must be an absolute path.");
        }
        if self.model_path.len() > 4096 || self.custom_command.len() > 64 {
            bail!("Dictation settings are too long.");
        }
        if !self.custom_command.is_empty() {
            if self.custom_command[0].trim().is_empty() {
                bail!("The custom dictation command must start with a program.");
            }
            if self.custom_command.iter().any(|value| value.len() > 4096) {
                bail!("A custom dictation argument is too long.");
            }
            if !self
                .custom_command
                .iter()
                .any(|value| value.contains("{wav}"))
            {
                bail!(
                    "The custom dictation command needs a {{wav}} placeholder for the recording."
                );
            }
        } else if self.engine == Engine::Custom {
            bail!("Enter a custom dictation command, or choose another engine.");
        }
        Ok(())
    }
}

fn valid_language(value: &str) -> bool {
    if value == "auto" {
        return true;
    }
    let mut parts = value.split(['-', '_']);
    let primary = parts.next().unwrap_or("");
    (2..=3).contains(&primary.len())
        && primary.bytes().all(|byte| byte.is_ascii_lowercase())
        && parts.all(|part| {
            (2..=8).contains(&part.len()) && part.bytes().all(|byte| byte.is_ascii_alphanumeric())
        })
}

/// The language passed to an engine. The interface resolves "source" before sending a
/// recording; one that reaches the controller unresolved means automatic detection.
pub fn spoken_language(language: &str) -> &str {
    if language == "source" {
        "auto"
    } else {
        language
    }
}

/// The primary language subtag (`pt-BR` → `pt`, `zh-Hans` → `zh`). whisper.cpp and Voxtype know
/// only bare codes and reject a region or script as an unknown language; `auto` is unchanged.
pub fn primary_language(language: &str) -> &str {
    language.split(['-', '_']).next().unwrap_or(language)
}

/// Replaces `{wav}` and `{language}` inside each argument. Arguments stay separate: a path
/// with spaces or quotes is still one argument.
pub fn substitute(template: &[String], wav: &str, language: &str) -> Vec<String> {
    template
        .iter()
        .map(|argument| {
            argument
                .replace("{wav}", wav)
                .replace("{language}", language)
        })
        .collect()
}

/// A command ready to run: program and arguments.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Invocation {
    pub engine: Engine,
    pub argv: Vec<String>,
}

pub fn voxtype_command(program: &str, wav: &str, language: &str) -> Vec<String> {
    let mut argv = vec![program.to_string(), "-q".to_string()];
    if language != "auto" {
        argv.extend([
            "--language".to_string(),
            primary_language(language).to_string(),
        ]);
    }
    argv.extend(["transcribe".to_string(), wav.to_string()]);
    argv
}

pub fn whisper_cpp_command(program: &str, model: &str, wav: &str, language: &str) -> Vec<String> {
    [
        program,
        "-m",
        model,
        "-f",
        wav,
        "-nt",
        "-np",
        "-l",
        primary_language(language),
    ]
    .iter()
    .map(|value| value.to_string())
    .collect()
}

/// What discovery found on the host.
#[derive(Clone, Debug, Default)]
pub struct Found {
    pub voxtype: Option<PathBuf>,
    pub whisper_cpp: Option<PathBuf>,
    pub models: Vec<PathBuf>,
}

/// Lower is better: fast multilingual models first, English-only after their multilingual twin.
fn model_rank(path: &Path) -> (usize, bool, String) {
    let name = path
        .file_name()
        .and_then(|name| name.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let order = ["large-v3-turbo", "small", "base", "medium", "large", "tiny"];
    let rank = order
        .iter()
        .position(|size| name.contains(size))
        .unwrap_or(order.len());
    (rank, name.contains(".en"), name)
}

/// Picks the preferred ggml model from a discovered list.
pub fn best_model(models: &[PathBuf]) -> Option<PathBuf> {
    models
        .iter()
        .filter(|path| {
            let name = path
                .file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("");
            name.starts_with("ggml-") && name.ends_with(".bin")
        })
        .min_by_key(|path| model_rank(path))
        .cloned()
}

/// Chooses the command for `options`. `model` is the configured or discovered ggml model.
pub fn plan(options: &Options, found: &Found, wav: &str) -> Result<Invocation> {
    let language = spoken_language(&options.language);
    let model = if options.model_path.is_empty() {
        best_model(&found.models)
    } else {
        Some(PathBuf::from(&options.model_path))
    };
    let voxtype = || {
        found.voxtype.as_ref().map(|program| Invocation {
            engine: Engine::Voxtype,
            argv: voxtype_command(&program.to_string_lossy(), wav, language),
        })
    };
    let whisper = || {
        let program = found.whisper_cpp.as_ref()?;
        let model = model.as_ref()?;
        Some(Invocation {
            engine: Engine::WhisperCpp,
            argv: whisper_cpp_command(
                &program.to_string_lossy(),
                &model.to_string_lossy(),
                wav,
                language,
            ),
        })
    };
    let custom = || {
        (!options.custom_command.is_empty()).then(|| Invocation {
            engine: Engine::Custom,
            argv: substitute(&options.custom_command, wav, language),
        })
    };
    let chosen = match options.engine {
        Engine::Auto => voxtype().or_else(whisper).or_else(custom),
        Engine::Voxtype => voxtype(),
        Engine::WhisperCpp => whisper(),
        Engine::Custom => custom(),
    };
    if let Some(chosen) = chosen {
        return Ok(chosen);
    }
    match options.engine {
        Engine::Voxtype => bail!(
            "Voxtype was not found. Install voxtype or choose another dictation engine in Settings → Modes."
        ),
        Engine::WhisperCpp if found.whisper_cpp.is_none() => bail!(
            "whisper-cli (whisper.cpp) was not found. Install whisper.cpp or choose another dictation engine."
        ),
        Engine::WhisperCpp => bail!(
            "No whisper.cpp model was found. Choose a ggml model file in Settings → Modes → Dictate."
        ),
        Engine::Custom => bail!("Enter a custom dictation command in Settings → Modes → Dictate."),
        Engine::Auto => bail!(
            "No speech-to-text engine was found. Install voxtype or whisper.cpp with a model, or set a custom command in Settings → Modes → Dictate."
        ),
    }
}

/// Turns engine output into the dictated text: strips Voxtype's progress lines and whisper's
/// non-speech markers, and joins lines with spaces.
pub fn clean_transcript(engine: Engine, output: &str) -> String {
    let mut words = Vec::new();
    for line in output.lines() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        if engine == Engine::Voxtype
            && (line.starts_with("Loading audio file:")
                || line.starts_with("Audio format:")
                || (line.starts_with("Processing ") && line.ends_with("...")))
        {
            continue;
        }
        let line = line
            .replace("[BLANK_AUDIO]", "")
            .replace("[ Silence ]", "")
            .replace("(silence)", "");
        let line = line.trim();
        if !line.is_empty() {
            words.push(line.to_string());
        }
    }
    words.join(" ")
}

/// A WAV header's audio description.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct WavFormat {
    pub format: u16,
    pub channels: u16,
    pub rate: u32,
    pub bits: u16,
}

/// Parses a RIFF/WAVE file into its format and the byte range of the `data` chunk.
pub fn parse_wav(bytes: &[u8]) -> Result<(WavFormat, std::ops::Range<usize>)> {
    if bytes.len() < 12 || &bytes[0..4] != b"RIFF" || &bytes[8..12] != b"WAVE" {
        bail!("not a WAV file");
    }
    let mut offset = 12;
    let mut format = None;
    while offset + 8 <= bytes.len() {
        let id = &bytes[offset..offset + 4];
        let size = u32::from_le_bytes(bytes[offset + 4..offset + 8].try_into()?) as usize;
        let body = offset + 8;
        let end = body.saturating_add(size).min(bytes.len());
        if id == b"fmt " && end - body >= 16 {
            let field = |at: usize| u16::from_le_bytes([bytes[body + at], bytes[body + at + 1]]);
            let mut kind = field(0);
            if kind == 0xFFFE && end - body >= 26 {
                kind = field(24); // WAVE_FORMAT_EXTENSIBLE: the sub-format's first two bytes.
            }
            format = Some(WavFormat {
                format: kind,
                channels: field(2),
                rate: u32::from_le_bytes(bytes[body + 4..body + 8].try_into()?),
                bits: field(14),
            });
        } else if id == b"data" {
            let format = format.context("WAV data precedes its format")?;
            // Recorders that were stopped abruptly may leave a zero or oversized length.
            let end = if size == 0 || size == u32::MAX as usize {
                bytes.len()
            } else {
                end
            };
            return Ok((format, body..end));
        }
        offset = body.saturating_add(size + (size & 1));
    }
    bail!("WAV file has no audio data")
}

/// Encodes 16 kHz mono 16-bit PCM samples as WAV.
pub fn encode_wav(samples: &[i16]) -> Vec<u8> {
    encode_wav_at(16_000, samples)
}
pub(crate) fn encode_wav_at(rate: u32, samples: &[i16]) -> Vec<u8> {
    let data = (samples.len() * 2) as u32;
    let mut bytes = Vec::with_capacity(44 + data as usize);
    bytes.extend_from_slice(b"RIFF");
    bytes.extend_from_slice(&(36 + data).to_le_bytes());
    bytes.extend_from_slice(b"WAVEfmt ");
    bytes.extend_from_slice(&16u32.to_le_bytes());
    bytes.extend_from_slice(&1u16.to_le_bytes());
    bytes.extend_from_slice(&1u16.to_le_bytes());
    bytes.extend_from_slice(&rate.to_le_bytes());
    bytes.extend_from_slice(&(rate * 2).to_le_bytes());
    bytes.extend_from_slice(&2u16.to_le_bytes());
    bytes.extend_from_slice(&16u16.to_le_bytes());
    bytes.extend_from_slice(b"data");
    bytes.extend_from_slice(&data.to_le_bytes());
    for sample in samples {
        bytes.extend_from_slice(&sample.to_le_bytes());
    }
    bytes
}

/// Converts a PCM or float WAV to 16 kHz mono 16-bit. Returns `None` when the file already has
/// that format, so it can be used as is.
pub fn normalize_wav(bytes: &[u8]) -> Result<Option<Vec<u8>>> {
    let (format, range) = parse_wav(bytes)?;
    if format.format == 1 && format.channels == 1 && format.rate == 16_000 && format.bits == 16 {
        return Ok(None);
    }
    Ok(Some(encode_wav(&mono_samples(
        format,
        &bytes[range],
        16_000,
    )?)))
}

/// The audio `data` of a WAV file as mono 16-bit samples at `rate`.
pub(crate) fn mono_samples(format: WavFormat, data: &[u8], rate: u32) -> Result<Vec<i16>> {
    let width = usize::from(format.bits / 8);
    let channels = usize::from(format.channels);
    if channels == 0
        || format.rate == 0
        || !matches!(
            (format.format, format.bits),
            (1, 8 | 16 | 24 | 32) | (3, 32 | 64)
        )
    {
        bail!("unsupported WAV encoding");
    }
    let frames = data.len() / (width * channels);
    let sample = |frame: usize, channel: usize| -> f64 {
        let at = (frame * channels + channel) * width;
        let raw = &data[at..at + width];
        match (format.format, format.bits) {
            (1, 8) => (f64::from(raw[0]) - 128.0) / 128.0,
            (1, 16) => f64::from(i16::from_le_bytes([raw[0], raw[1]])) / 32768.0,
            (1, 24) => {
                f64::from(i32::from_le_bytes([0, raw[0], raw[1], raw[2]]) >> 8) / 8_388_608.0
            }
            (1, _) => {
                f64::from(i32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]])) / 2_147_483_648.0
            }
            (_, 32) => f64::from(f32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]])),
            _ => f64::from_le_bytes(raw.try_into().unwrap_or([0; 8])),
        }
    };
    let mono = |frame: usize| -> f64 {
        (0..channels)
            .map(|channel| sample(frame, channel))
            .sum::<f64>()
            / channels as f64
    };
    let output_frames = (frames as u64 * u64::from(rate) / u64::from(format.rate)) as usize;
    let step = f64::from(format.rate) / f64::from(rate);
    let mut samples = Vec::with_capacity(output_frames);
    for index in 0..output_frames {
        let position = index as f64 * step;
        let left = position.floor() as usize;
        let right = (left + 1).min(frames.saturating_sub(1));
        let fraction = position - left as f64;
        let value = mono(left) * (1.0 - fraction) + mono(right) * fraction;
        samples.push((value.clamp(-1.0, 1.0) * 32767.0).round() as i16);
    }
    Ok(samples)
}

/// Parses NUL-separated paths printed by the model search.
pub fn parse_paths(output: &[u8]) -> Vec<PathBuf> {
    output
        .split(|byte| *byte == 0)
        .filter(|entry| !entry.is_empty())
        .filter_map(|entry| std::str::from_utf8(entry).ok())
        .map(PathBuf::from)
        .filter(|path| path.is_absolute())
        .collect()
}

/// Lists ggml models on the host (inside Flatpak too, where the sandbox cannot see them).
fn find_models(cancel: &Cancellation) -> Vec<PathBuf> {
    let mut command = Command::new("/bin/sh");
    command.args([
        "-c",
        r#"for directory do
    case "$directory" in /*) ;; *) directory="$HOME/$directory" ;; esac
    for file in "$directory"/ggml-*.bin; do
        if [ -f "$file" ]; then printf '%s\0' "$file"; fi
    done
done"#,
        "ranslator-models",
    ]);
    command.args(MODEL_DIRECTORIES);
    host::run(&mut command, vec![], DISCOVERY_TIMEOUT, cancel)
        .map(|output| parse_paths(&output))
        .unwrap_or_default()
}

fn discover(cancel: &Cancellation) -> Found {
    let mut names: Vec<&str> = VOXTYPE.to_vec();
    names.extend(WHISPER_CPP);
    let programs = host::find_programs(&names).unwrap_or_else(|_| vec![None; names.len()]);
    Found {
        voxtype: programs[0].clone(),
        whisper_cpp: programs[1..].iter().flatten().next().cloned(),
        models: find_models(cancel),
    }
}

/// The `dictate_engines` reply.
pub fn engines_reply(options: &Options, found: &Found) -> Value {
    let model = if options.model_path.is_empty() {
        best_model(&found.models)
    } else {
        Some(PathBuf::from(&options.model_path))
    };
    let path = |value: &Option<PathBuf>| {
        value
            .as_ref()
            .map(|path| path.to_string_lossy().to_string())
    };
    let active = plan(options, found, "{wav}")
        .ok()
        .map(|plan| plan.engine.id());
    json!({
        "type": "dictate_engines",
        "active": active,
        "engines": [
            {"id": "voxtype", "label": "Voxtype", "available": found.voxtype.is_some(),
             "detail": path(&found.voxtype)},
            {"id": "whisper-cpp", "label": "whisper.cpp", "available": found.whisper_cpp.is_some() && model.is_some(),
             "detail": path(&found.whisper_cpp), "model": path(&model)},
            {"id": "custom", "label": "Custom command", "available": !options.custom_command.is_empty(),
             "detail": (!options.custom_command.is_empty()).then(|| options.custom_command.join(" "))},
        ],
        "models": found.models.iter().map(|path| path.to_string_lossy()).collect::<Vec<_>>(),
    })
}

/// Copies the recording into a host-visible workspace as 16 kHz mono WAV.
fn prepare_audio(source: &Path, workspace: &Path, cancel: &Cancellation) -> Result<PathBuf> {
    let bytes = std::fs::read(source).context("Could not read the recording")?;
    let target = workspace.join("dictation.wav");
    match normalize_wav(&bytes) {
        Ok(None) => std::fs::write(&target, &bytes)?,
        Ok(Some(converted)) => std::fs::write(&target, converted)?,
        Err(_) => {
            // Not a WAV we can read: let ffmpeg convert it, on the host when sandboxed.
            let input = workspace.join("dictation-input");
            std::fs::write(&input, &bytes)?;
            let mut command = Command::new("ffmpeg");
            command
                .args(["-nostdin", "-loglevel", "error", "-y", "-i"])
                .arg(&input)
                .args(["-ar", "16000", "-ac", "1", "-c:a", "pcm_s16le"])
                .arg(&target);
            host::run(&mut command, vec![], Duration::from_secs(60), cancel).context(
                "The recording is not a 16 kHz WAV and ffmpeg could not convert it. Install ffmpeg.",
            )?;
        }
    }
    Ok(target)
}

/// Transcribes the recording at `path`. `started` is told which engine runs, before it runs.
/// The pronunciation check uses it too.
pub(crate) fn transcribe(
    options: &Options,
    path: &Path,
    cancel: &Cancellation,
    started: &dyn Fn(Engine),
) -> Result<(Engine, String)> {
    let workspace = host::workspace()?;
    let wav = prepare_audio(path, workspace.path(), cancel)?;
    let found = discover(cancel);
    let invocation = plan(options, &found, &wav.to_string_lossy())?;
    if cancel.load(Ordering::Relaxed) {
        bail!("Dictation was cancelled.");
    }
    started(invocation.engine);
    let mut command = Command::new(&invocation.argv[0]);
    command
        .args(&invocation.argv[1..])
        .current_dir(workspace.path());
    let output = host::run(&mut command, vec![], TIMEOUT, cancel).map_err(|error| {
        anyhow::anyhow!(
            "{} could not transcribe the recording: {error}",
            match invocation.engine {
                Engine::Voxtype => "Voxtype",
                Engine::WhisperCpp => "whisper.cpp",
                _ => "The dictation command",
            }
        )
    })?;
    let text = clean_transcript(invocation.engine, &String::from_utf8_lossy(&output));
    if text.is_empty() {
        bail!("No speech was recognized. Speak closer to the microphone and try again.");
    }
    Ok((invocation.engine, text))
}

/// A stable code for a failure message of this module, sent with `dictate_error`: the text is
/// translated into the interface language on its way, so the interface cannot match it.
pub fn failure_reason(message: &str) -> &'static str {
    if message.starts_with("No speech was recognized") {
        "no_speech"
    } else if message.starts_with("No whisper.cpp model") {
        "no_model"
    } else if message.starts_with("No speech-to-text engine")
        || message.contains("was not found")
        || message.starts_with("Enter a custom dictation command")
    {
        "no_engine"
    } else if message.contains("could not transcribe") {
        "engine_failed"
    } else if message.starts_with("Could not read the recording")
        || message.contains("ffmpeg")
        || message.starts_with("The recording path")
    {
        "audio"
    } else {
        "other"
    }
}

static CURRENT: Mutex<Option<Cancellation>> = Mutex::new(None);

fn cancel_current() {
    if let Some(cancel) = CURRENT.lock().unwrap_or_else(|e| e.into_inner()).take() {
        cancel.store(true, Ordering::Relaxed);
    }
}

/// Cancels the running transcription or translation and returns the token of a new one.
fn start_job() -> Cancellation {
    cancel_current();
    let cancel: Cancellation = Arc::new(AtomicBool::new(false));
    *CURRENT.lock().unwrap_or_else(|e| e.into_inner()) = Some(cancel.clone());
    cancel
}

fn spawn_transcription(options: Options, emit: Emitter, id: Value, path: PathBuf) {
    let cancel = start_job();
    thread::spawn(move || {
        let started = |engine: Engine| {
            if !cancel.load(Ordering::Relaxed) {
                emit(json!({"type": "dictate_progress", "id": id, "engine": engine.id()}));
            }
        };
        let result = transcribe(&options, &path, &cancel, &started);
        let _ = std::fs::remove_file(&path);
        if cancel.load(Ordering::Relaxed) {
            return;
        }
        match result {
            Ok((engine, text)) => emit(json!({
                "type": "dictate_text", "id": id, "text": text, "engine": engine.id()
            })),
            Err(error) => {
                let text = error.to_string();
                emit(json!({
                    "type": "dictate_error", "id": id, "reason": failure_reason(&text), "text": text
                }))
            }
        }
    });
}

/// Translates a transcript as the translator would translate a selection (into the remembered
/// target, or the preferred/fallback language when it is already in it), records it in
/// History as a dictation and replies `dictate_translation`.
fn spawn_translation(config: Config, emit: Emitter, id: Value, text: String, source: String) {
    let cancel = start_job();
    thread::spawn(move || {
        let target = config.last_target.clone();
        let result = provider::translate_preferring(&config, &text, &source, &target, &cancel);
        if cancel.load(Ordering::Relaxed) {
            return;
        }
        match result {
            Ok(translation) => {
                history::record(
                    &config,
                    "dictation",
                    &text,
                    (&source, &target),
                    &translation,
                );
                emit(json!({
                    "type": "dictate_translation", "id": id, "text": translation.text,
                    "source": translation.source, "target": translation.target,
                    "provider": translation.provider
                }))
            }
            Err(error) => emit(json!({
                "type": "dictate_error", "id": id, "reason": "translate", "text": error.to_string()
            })),
        }
    });
}

/// Handles native messages whose type starts with `dictate_`.
/// The clipboard for text dictated while another app is focused (see `platform::linux`).
fn copy_text(text: &str) -> Result<()> {
    #[cfg(target_os = "linux")]
    return crate::platform::linux::copy_text(text);
    #[cfg(not(target_os = "linux"))]
    {
        let _ = text;
        bail!("this desktop offers no clipboard to background apps")
    }
}

pub fn handle(context: &Context, message: &Value) {
    let mut options = context.config.modes.dictate.clone();
    let emit = context.emit.clone();
    match message["type"].as_str().unwrap_or("") {
        "dictate_engines" => {
            thread::spawn(move || {
                let cancel: Cancellation = Arc::new(AtomicBool::new(false));
                emit(engines_reply(&options, &discover(&cancel)));
            });
        }
        "dictate_cancel" => cancel_current(),
        "dictate_transcribe" => {
            let id = message["id"].clone();
            let path = message["path"].as_str().unwrap_or("");
            if path.is_empty() || !Path::new(path).is_absolute() {
                emit(json!({
                    "type": "dictate_error", "id": id, "reason": "audio",
                    "text": "The recording path is invalid."
                }));
                return;
            }
            if let Some(language) = message["language"]
                .as_str()
                .filter(|value| valid_language(value))
            {
                options.language = language.to_string();
            }
            spawn_transcription(options, emit, id, PathBuf::from(path));
        }
        "dictate_copy" => {
            let id = message["id"].clone();
            let text = message["text"].as_str().unwrap_or("").to_string();
            thread::spawn(move || {
                if let Err(error) = copy_text(&text) {
                    emit(json!({
                        "type": "dictate_error", "id": id, "reason": "clipboard",
                        "text": "The text could not be copied to the clipboard.",
                        "detail": format!("{error:#}"),
                    }));
                }
            });
        }
        "dictate_translate" => {
            let text = message["text"].as_str().unwrap_or("").to_string();
            let source = message["source"]
                .as_str()
                .filter(|value| valid_language(value))
                .unwrap_or("auto")
                .to_string();
            spawn_translation(
                context.resolved.clone(),
                emit,
                message["id"].clone(),
                text,
                source,
            );
        }
        _ => (),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn strings(values: &[&str]) -> Vec<String> {
        values.iter().map(|value| value.to_string()).collect()
    }

    #[test]
    fn placeholders_stay_inside_single_arguments() {
        let template = strings(&["stt", "--lang={language}", "{wav}", "literal;rm -rf ~"]);
        assert_eq!(
            substitute(&template, "/tmp/a b'c.wav", "de"),
            strings(&["stt", "--lang=de", "/tmp/a b'c.wav", "literal;rm -rf ~"])
        );
    }

    #[test]
    fn options_validate_language_paths_and_custom_commands() {
        let mut options = Options::default();
        assert!(options.validate().is_ok());
        for language in ["en", "pt-BR", "zh-Hans", "yue"] {
            options.language = language.into();
            assert!(options.validate().is_ok(), "{language}");
        }
        for language in ["", "EN", "english", "de;", "e"] {
            options.language = language.into();
            assert!(options.validate().is_err(), "{language}");
        }
        options.language = "auto".into();
        options.model_path = "models/ggml-base.bin".into();
        assert!(options.validate().is_err());
        options.model_path = "/models/ggml-base.bin".into();
        assert!(options.validate().is_ok());
        options.engine = Engine::Custom;
        assert!(options.validate().is_err());
        options.custom_command = strings(&["stt", "input.wav"]);
        assert!(options.validate().is_err());
        options.custom_command = strings(&["", "{wav}"]);
        assert!(options.validate().is_err());
        options.custom_command = strings(&["stt", "{wav}"]);
        assert!(options.validate().is_ok());
    }

    #[test]
    fn options_round_trip_with_defaults_for_missing_keys() {
        let options: Options = serde_json::from_value(json!({"engine": "whisper-cpp"})).unwrap();
        assert_eq!(options.engine, Engine::WhisperCpp);
        assert!(options.enabled && options.auto_translate && options.stop_on_silence);
        assert_eq!(options.language, "auto");
        let saved = serde_json::to_value(&options).unwrap();
        assert_eq!(saved["engine"], "whisper-cpp");
        assert!(serde_json::from_value::<Options>(json!({"engine": "shell"})).is_err());
    }

    fn found() -> Found {
        Found {
            voxtype: Some("/usr/bin/voxtype".into()),
            whisper_cpp: Some("/usr/bin/whisper-cli".into()),
            models: vec![
                "/m/ggml-large-v3.bin".into(),
                "/m/ggml-base.en.bin".into(),
                "/m/ggml-large-v3-turbo.bin".into(),
                "/m/parakeet-ultra-Q8_0.gguf".into(),
            ],
        }
    }

    #[test]
    fn commands_are_built_for_each_engine() {
        let mut options = Options::default();
        let auto = plan(&options, &found(), "/w/d.wav").unwrap();
        assert_eq!(auto.engine, Engine::Voxtype);
        assert_eq!(
            auto.argv,
            strings(&["/usr/bin/voxtype", "-q", "transcribe", "/w/d.wav"])
        );
        options.language = "de".into();
        assert_eq!(
            plan(&options, &found(), "/w/d.wav").unwrap().argv,
            strings(&[
                "/usr/bin/voxtype",
                "-q",
                "--language",
                "de",
                "transcribe",
                "/w/d.wav"
            ])
        );
        options.engine = Engine::WhisperCpp;
        assert_eq!(
            plan(&options, &found(), "/w/d.wav").unwrap().argv,
            strings(&[
                "/usr/bin/whisper-cli",
                "-m",
                "/m/ggml-large-v3-turbo.bin",
                "-f",
                "/w/d.wav",
                "-nt",
                "-np",
                "-l",
                "de"
            ])
        );
        options.model_path = "/own/ggml-small.bin".into();
        assert!(
            plan(&options, &found(), "/w/d.wav")
                .unwrap()
                .argv
                .contains(&"/own/ggml-small.bin".to_string())
        );
        options.engine = Engine::Custom;
        options.custom_command = strings(&["/opt/stt", "-i", "{wav}", "-l", "{language}"]);
        assert_eq!(
            plan(&options, &found(), "/w/d.wav").unwrap().argv,
            strings(&["/opt/stt", "-i", "/w/d.wav", "-l", "de"])
        );
    }

    #[test]
    fn whisper_cpp_and_voxtype_receive_only_the_primary_language_subtag() {
        assert_eq!(primary_language("pt-BR"), "pt");
        assert_eq!(primary_language("zh_Hans"), "zh");
        assert_eq!(primary_language("yue"), "yue");
        assert_eq!(primary_language("auto"), "auto");
        let mut options = Options {
            language: "pt-BR".into(),
            model_path: "/m/ggml-small.bin".into(),
            ..Options::default()
        };
        options.validate().unwrap();
        let argv = plan(&options, &found(), "/w/d.wav").unwrap().argv;
        assert_eq!(
            argv[argv.len() - 4..],
            strings(&["--language", "pt", "transcribe", "/w/d.wav"])
        );
        options.engine = Engine::WhisperCpp;
        options.language = "zh-Hans".into();
        let argv = plan(&options, &found(), "/w/d.wav").unwrap().argv;
        assert_eq!(argv[argv.len() - 2..], strings(&["-l", "zh"]));
        // A custom command receives the code as configured.
        options.engine = Engine::Custom;
        options.custom_command = strings(&["/opt/stt", "{wav}", "{language}"]);
        assert_eq!(
            plan(&options, &found(), "/w/d.wav").unwrap().argv,
            strings(&["/opt/stt", "/w/d.wav", "zh-Hans"])
        );
    }

    #[test]
    fn auto_falls_back_and_explains_what_is_missing() {
        let mut options = Options::default();
        let mut available = found();
        available.voxtype = None;
        assert_eq!(
            plan(&options, &available, "x").unwrap().engine,
            Engine::WhisperCpp
        );
        available.models.clear();
        let error = plan(&options, &available, "x").unwrap_err().to_string();
        assert!(error.contains("No speech-to-text engine"), "{error}");
        options.custom_command = strings(&["stt", "{wav}"]);
        assert_eq!(
            plan(&options, &available, "x").unwrap().engine,
            Engine::Custom
        );
        options.engine = Engine::WhisperCpp;
        assert!(
            plan(&options, &available, "x")
                .unwrap_err()
                .to_string()
                .contains("model")
        );
        options.engine = Engine::Voxtype;
        assert!(
            plan(&options, &available, "x")
                .unwrap_err()
                .to_string()
                .contains("Voxtype")
        );
    }

    #[test]
    fn model_discovery_prefers_fast_multilingual_ggml_models() {
        let paths = parse_paths(
            b"/a/ggml-tiny.en.bin\0relative/ggml-x.bin\0/a/ggml-base.bin\0/a/ggml-base.en.bin\0\0",
        );
        assert_eq!(paths.len(), 3);
        assert_eq!(best_model(&paths), Some("/a/ggml-base.bin".into()));
        assert_eq!(
            best_model(&found().models),
            Some("/m/ggml-large-v3-turbo.bin".into())
        );
        assert_eq!(best_model(&["/m/parakeet.gguf".into()]), None);
    }

    #[test]
    fn transcripts_drop_progress_lines_and_markers() {
        let voxtype = "Loading audio file: \"d.wav\"\nAudio format: 16000 Hz, 1 channel(s), Int\nProcessing 64831 samples (4.05s)...\n\nHello world.\n";
        assert_eq!(clean_transcript(Engine::Voxtype, voxtype), "Hello world.");
        assert_eq!(
            clean_transcript(
                Engine::WhisperCpp,
                " Guten Morgen,\n wie geht es?\n[BLANK_AUDIO]\n"
            ),
            "Guten Morgen, wie geht es?"
        );
        assert_eq!(clean_transcript(Engine::WhisperCpp, "[BLANK_AUDIO]\n"), "");
    }

    #[test]
    fn engines_reply_reports_availability_and_active_engine() {
        let reply = engines_reply(&Options::default(), &found());
        assert_eq!(reply["type"], "dictate_engines");
        assert_eq!(reply["active"], "voxtype");
        assert_eq!(reply["engines"][1]["model"], "/m/ggml-large-v3-turbo.bin");
        assert_eq!(reply["engines"][2]["available"], false);
        let none = engines_reply(&Options::default(), &Found::default());
        assert!(none["active"].is_null());
    }

    #[test]
    fn custom_engine_runs_as_argv_on_a_normalised_copy() {
        let directory = tempfile::tempdir().unwrap();
        let source = directory.path().join("recording 'one'.wav");
        let stereo: Vec<u8> = (0..9600i16)
            .flat_map(|i| [i.to_le_bytes(), i.to_le_bytes()])
            .flatten()
            .collect();
        std::fs::write(&source, wav(1, 2, 48_000, 16, &stereo)).unwrap();
        let options = Options {
            engine: Engine::Custom,
            language: "de".into(),
            custom_command: strings(&[
                "/bin/sh",
                "-c",
                "head -c 44 \"$1\" | od -An -tu4 -j24 -N4 | tr -d ' '; printf '%s\\n' \"$2\"",
                "fake-engine",
                "{wav}",
                "lang={language}",
            ]),
            ..Options::default()
        };
        let cancel: Cancellation = Arc::new(AtomicBool::new(false));
        let (engine, text) = transcribe(&options, &source, &cancel, &|_| ()).unwrap();
        assert_eq!(engine, Engine::Custom);
        assert_eq!(text, "16000 lang=de");
        // The original recording is left to the caller; the engine saw a private copy.
        assert!(source.exists());
    }

    /// Tests that start a dictation job: a new job cancels the running one, so they take turns.
    static JOBS: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn handler_replies_with_the_transcript_for_the_request() {
        let _turn = JOBS.lock().unwrap_or_else(|e| e.into_inner());
        let directory = tempfile::tempdir().unwrap();
        let recording = directory.path().join("dictation-7.wav");
        std::fs::write(&recording, encode_wav(&[0; 8000])).unwrap();
        let mut config = crate::config::Config::default();
        config.modes.dictate.engine = Engine::Custom;
        config.modes.dictate.custom_command = strings(&[
            "/bin/sh",
            "-c",
            "printf ' heard %s \\n' \"$1\"",
            "fake",
            "{language}",
        ]);
        let replies = Arc::new(Mutex::new(Vec::new()));
        let sink = replies.clone();
        let context = Context {
            config: &config,
            resolved: &config,
            emit: Arc::new(move |value| sink.lock().unwrap().push(value)),
        };
        handle(
            &context,
            &json!({"type": "dictate_transcribe", "id": 7, "path": recording, "language": "fr"}),
        );
        handle(
            &context,
            &json!({"type": "dictate_transcribe", "id": 8, "path": "relative.wav"}),
        );
        let deadline = std::time::Instant::now() + Duration::from_secs(10);
        while replies.lock().unwrap().len() < 3 && std::time::Instant::now() < deadline {
            thread::sleep(Duration::from_millis(20));
        }
        let replies = replies.lock().unwrap();
        // The engine is named before it runs, so the interface can say who transcribes.
        let progress = replies
            .iter()
            .position(|reply| reply["id"] == 7 && reply["type"] == "dictate_progress")
            .unwrap();
        assert_eq!(replies[progress]["engine"], "custom");
        let done = replies
            .iter()
            .position(|reply| reply["id"] == 7 && reply["type"] == "dictate_text")
            .unwrap();
        assert!(progress < done);
        assert_eq!(replies[done]["text"], "heard fr");
        assert_eq!(replies[done]["engine"], "custom");
        let error = replies.iter().find(|reply| reply["id"] == 8).unwrap();
        assert_eq!(error["type"], "dictate_error");
        assert_eq!(error["reason"], "audio");
        assert!(!recording.exists());
    }

    #[test]
    fn failures_carry_a_reason_the_interface_can_explain_in_any_language() {
        let found = Found::default();
        let mut options = Options::default();
        let reason = |options: &Options| {
            failure_reason(&plan(options, &found, "x").unwrap_err().to_string())
        };
        assert_eq!(reason(&options), "no_engine");
        options.engine = Engine::Voxtype;
        assert_eq!(reason(&options), "no_engine");
        options.engine = Engine::WhisperCpp;
        assert_eq!(reason(&options), "no_engine");
        let with_program = Found {
            whisper_cpp: Some("/usr/bin/whisper-cli".into()),
            ..Found::default()
        };
        assert_eq!(
            failure_reason(&plan(&options, &with_program, "x").unwrap_err().to_string()),
            "no_model"
        );
        options.engine = Engine::Custom;
        assert_eq!(reason(&options), "no_engine");
        assert_eq!(
            failure_reason(
                "No speech was recognized. Speak closer to the microphone and try again."
            ),
            "no_speech"
        );
        assert_eq!(
            failure_reason("Voxtype could not transcribe the recording: exit status 1"),
            "engine_failed"
        );
        assert_eq!(failure_reason("thread panicked"), "other");
    }

    #[test]
    fn translation_failures_are_reported_for_the_request() {
        let _turn = JOBS.lock().unwrap_or_else(|e| e.into_inner());
        let config = crate::config::Config::default();
        let replies = Arc::new(Mutex::new(Vec::new()));
        let sink = replies.clone();
        let context = Context {
            config: &config,
            resolved: &config,
            emit: Arc::new(move |value| sink.lock().unwrap().push(value)),
        };
        // Empty text fails before any provider is asked.
        handle(
            &context,
            &json!({"type": "dictate_translate", "id": 4, "text": " ", "source": "de"}),
        );
        let deadline = std::time::Instant::now() + Duration::from_secs(10);
        while replies.lock().unwrap().is_empty() && std::time::Instant::now() < deadline {
            thread::sleep(Duration::from_millis(20));
        }
        let replies = replies.lock().unwrap();
        assert_eq!(replies[0]["type"], "dictate_error");
        assert_eq!(replies[0]["id"], 4);
        assert_eq!(replies[0]["reason"], "translate");
    }

    #[test]
    fn new_options_have_defaults_and_bounds() {
        // Settings saved before these options existed keep working.
        let options: Options =
            serde_json::from_value(json!({"enabled": true, "auto_translate": false})).unwrap();
        assert_eq!(options.after, After::Translator);
        assert_eq!(options.silence_seconds, 1.5);
        assert_eq!(options.max_seconds, 120);
        assert!(!options.auto_translate);
        options.validate().unwrap();
        for (after, id) in [
            (After::Translator, "translator"),
            (After::Popup, "popup"),
            (After::CopyTranscript, "copy_transcript"),
            (After::CopyTranslation, "copy_translation"),
        ] {
            assert_eq!(serde_json::to_value(after).unwrap(), id);
        }
        assert!(serde_json::from_value::<Options>(json!({"after": "email"})).is_err());
        let check = |change: &dyn Fn(&mut Options)| {
            let mut options = Options::default();
            change(&mut options);
            options.validate()
        };
        assert!(check(&|o| o.silence_seconds = 0.8).is_ok());
        assert!(check(&|o| o.silence_seconds = 5.0).is_ok());
        assert!(check(&|o| o.silence_seconds = 0.5).is_err());
        assert!(check(&|o| o.silence_seconds = 6.0).is_err());
        assert!(check(&|o| o.max_seconds = 10).is_ok());
        assert!(check(&|o| o.max_seconds = 600).is_ok());
        assert!(check(&|o| o.max_seconds = 5).is_err());
        assert!(check(&|o| o.max_seconds = 601).is_err());
        // "source" follows the translator; unresolved, the engine detects the language.
        assert!(check(&|o| o.language = "source".into()).is_ok());
        let options = Options {
            language: "source".into(),
            ..Options::default()
        };
        assert_eq!(
            plan(&options, &found(), "/w/d.wav").unwrap().argv,
            strings(&["/usr/bin/voxtype", "-q", "transcribe", "/w/d.wav"])
        );
    }

    /// Real engine check with synthetic speech: set RANSLATOR_DICTATE_SAMPLE to a WAV file and
    /// RANSLATOR_DICTATE_EXPECT to a word it contains, then run with `--ignored`.
    #[test]
    #[ignore]
    fn installed_engine_transcribes_a_synthetic_sample() {
        let sample = std::env::var("RANSLATOR_DICTATE_SAMPLE").unwrap();
        let expected = std::env::var("RANSLATOR_DICTATE_EXPECT").unwrap();
        let engine = std::env::var("RANSLATOR_DICTATE_ENGINE").unwrap_or_else(|_| "auto".into());
        let options = Options {
            engine: serde_json::from_value(json!(engine)).unwrap(),
            ..Options::default()
        };
        let cancel: Cancellation = Arc::new(AtomicBool::new(false));
        let (engine, text) = transcribe(&options, Path::new(&sample), &cancel, &|_| ()).unwrap();
        eprintln!("{}: {text}", engine.id());
        assert!(
            text.to_lowercase().contains(&expected.to_lowercase()),
            "{text}"
        );
    }

    fn wav(format: u16, channels: u16, rate: u32, bits: u16, data: &[u8]) -> Vec<u8> {
        let mut bytes = b"RIFF\0\0\0\0WAVEfmt ".to_vec();
        bytes.extend_from_slice(&16u32.to_le_bytes());
        bytes.extend_from_slice(&format.to_le_bytes());
        bytes.extend_from_slice(&channels.to_le_bytes());
        bytes.extend_from_slice(&rate.to_le_bytes());
        bytes.extend_from_slice(&(rate * u32::from(channels * bits / 8)).to_le_bytes());
        bytes.extend_from_slice(&(channels * bits / 8).to_le_bytes());
        bytes.extend_from_slice(&bits.to_le_bytes());
        bytes.extend_from_slice(b"LIST\x03\0\0\0abc\0"); // Odd-sized chunk with padding.
        bytes.extend_from_slice(b"data");
        bytes.extend_from_slice(&(data.len() as u32).to_le_bytes());
        bytes.extend_from_slice(data);
        bytes
    }

    #[test]
    fn wav_normalisation_keeps_16k_mono_and_converts_the_rest() {
        let samples: Vec<i16> = (0..160).map(|i| (i * 100) as i16).collect();
        let native = encode_wav(&samples);
        assert_eq!(normalize_wav(&native).unwrap(), None);
        // 48 kHz stereo, identical channels: a third of the frames, same values.
        let mut stereo = Vec::new();
        for i in 0..480i16 {
            for _ in 0..2 {
                stereo.extend_from_slice(&(i * 10).to_le_bytes());
            }
        }
        let converted = normalize_wav(&wav(1, 2, 48_000, 16, &stereo))
            .unwrap()
            .unwrap();
        let (format, range) = parse_wav(&converted).unwrap();
        assert_eq!(
            format,
            WavFormat {
                format: 1,
                channels: 1,
                rate: 16_000,
                bits: 16
            }
        );
        let output: Vec<i16> = converted[range]
            .chunks(2)
            .map(|pair| i16::from_le_bytes([pair[0], pair[1]]))
            .collect();
        assert_eq!(output.len(), 160);
        assert!((i32::from(output[10]) - 300).abs() <= 1);
        // Float input is clamped to the 16-bit range.
        let float: Vec<u8> = [0.5f32, 2.0].iter().flat_map(|v| v.to_le_bytes()).collect();
        let converted = normalize_wav(&wav(3, 1, 8_000, 32, &float))
            .unwrap()
            .unwrap();
        let (_, range) = parse_wav(&converted).unwrap();
        assert_eq!(
            i16::from_le_bytes([converted[range.start], converted[range.start + 1]]),
            16384
        );
        assert!(normalize_wav(b"OggS....").is_err());
    }
}
