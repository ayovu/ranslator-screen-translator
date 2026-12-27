//! Pronunciation: how a word sounds (played at normal speed or slowly), its transcription (IPA),
//! and a check of the person's own pronunciation. See `docs/design/words.md`.
//!
//! Everything works on this computer. A speech server is asked only when the person chose it.
//!
//! Native messages (`id` is the asking row's number and comes back unchanged):
//!
//! * `pronounce_describe {id, text, language}` → `pronounce_described {id, text, language, ipa,
//!   speech, stress_uncertain, reason}`. `language` may be `auto` or empty; the answer names the
//!   one that was used. `ipa` has no slashes and is empty when there is no trustworthy
//!   transcription. `speech` says whether the text can be spoken; if not, `reason` is one of
//!   [`Reason`]'s codes. `stress_uncertain` is true when it can be spoken, but by a voice whose
//!   rules often stress the wrong syllable in this language, or get a sound wrong
//!   ([`ipa::UNCERTAIN`]): the Listen buttons say so. It is never true for the speech server,
//!   which has rules of its own.
//! * `pronounce_speak {id, text, language, slow}` → `pronounce_playing {id, slow, phase}` with
//!   the phases `loading`, `playing`, and one last `finished` or `stopped`; or `pronounce_error
//!   {id, reason, text}`. A new one stops the one before. Settings are tried before they are saved
//!   with `options`, an object like `pronunciation` in the configuration.
//! * `pronounce_stop {}` stops what is playing, and a check that is still running.
//! * `pronounce_check {id, path, text, language}`, with a recording of the person saying `text`
//!   (a WAV file, deleted afterwards) → `pronounce_checked {id, verdict, heard, heard_ipa, ipa,
//!   parts}` or `pronounce_error`. `verdict` is `match`, `close`, `different` or `unheard`;
//!   `parts` is the expected transcription in pieces, `[{text, ok}]`. Where there is no
//!   trustworthy transcription, `ipa`, `heard_ipa` and `parts` are empty: the sounds only decide
//!   the verdict, and the interface shows `heard` as plain text.
//! * `pronounce_engines {}` → `pronounce_engines {available, active, engines, player,
//!   transcription, key}`, for Settings and the Listen buttons; what is installed is looked up
//!   again. Also sent once at start-up and after settings were saved. `available` says whether
//!   anything can speak, `active` what speaks English now, `player` what plays the sound,
//!   `transcription` whether espeak-ng is there to make transcriptions, and `key` whether the
//!   speech server has a key. `engines` lists `{id, ready, voices}` for every engine but `auto`,
//!   with the languages of the installed voices (only for Piper); `ready` means it can speak.
//! * `pronounce_key {key}` stores the speech server's key (an empty one deletes it) and answers
//!   with `pronounce_engines`. The key itself is never sent to the interface.
mod check;
mod download;
mod engines;
pub mod ipa;
mod playback;
mod server;
mod sound;
mod speech;
mod voices;

use crate::{
    config::Config,
    modes::{Context, Emitter},
    process::Cancellation,
};
use anyhow::{Context as _, Result, anyhow, bail};
use engines::Installed;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    path::{Path, PathBuf},
    sync::{Mutex, atomic::Ordering},
    thread,
};

/// The file with the speech server's key, beside `config.json` (see [`crate::keyfile`]).
pub const KEY_FILE: &str = "speech-key";
/// Longer texts are not spoken as a whole.
pub const MAX_SPOKEN_CHARS: usize = 4000;

/// What speaks. `Auto` prefers a Piper voice for the language, then espeak-ng, then
/// speech-dispatcher; it never chooses the server.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum Engine {
    #[default]
    Auto,
    EspeakNg,
    Piper,
    Server,
    SpeechDispatcher,
}
impl Engine {
    pub fn id(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::EspeakNg => "espeak-ng",
            Self::Piper => "piper",
            Self::Server => "server",
            Self::SpeechDispatcher => "speech-dispatcher",
        }
    }
}

/// The accent used for English without a region (`en`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum English {
    #[default]
    British,
    American,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    /// Shows how a word is pronounced, in the popup and the translator: its transcription, the
    /// buttons to listen, and "Say it". Save beside them has its own switch (`vocabulary.enabled`).
    pub enabled: bool,
    pub engine: Engine,
    pub english: English,
    /// Speed of the slow playback, as a share of the normal one.
    pub slow: f64,
    /// Speaks a word looked up with the keyboard as soon as Enter is pressed.
    pub speak_lookups: bool,
    /// Directory with Piper voices (`*.onnx`); empty looks in the usual places.
    pub piper_voices: String,
    /// Base URL of an OpenAI-compatible speech server, such as `http://127.0.0.1:8880/v1`.
    pub server_url: String,
    pub server_model: String,
    pub server_voice: String,
    /// Environment variable with the server's key; it wins over the key file.
    pub server_key_env: String,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            engine: Engine::Auto,
            english: English::British,
            slow: 0.7,
            speak_lookups: true,
            piper_voices: String::new(),
            server_url: String::new(),
            server_model: "tts-1".into(),
            server_voice: "alloy".into(),
            server_key_env: "RANSLATOR_SPEECH_KEY".into(),
        }
    }
}
impl Options {
    pub fn validate(&self) -> Result<()> {
        if !(0.5..=0.9).contains(&self.slow) {
            bail!("Slow playback must be between 0.5 and 0.9 of the normal speed.");
        }
        if !self.piper_voices.is_empty() && !std::path::Path::new(&self.piper_voices).is_absolute()
        {
            bail!("Choose the folder with Piper voices by its full path.");
        }
        if !self.server_url.trim().is_empty() {
            crate::provider::validate_endpoint(self.server_url.trim())?;
        } else if self.engine == Engine::Server {
            bail!("Enter the address of the speech server.");
        }
        Ok(())
    }
}

/// Why a text cannot be spoken, transcribed or checked. The interface explains each code in its
/// own language.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Reason {
    /// No program that speaks is installed.
    NoEngine,
    /// The engine has no voice for the language.
    NoVoice,
    /// The engine cannot read this script (Chinese characters with a Japanese voice).
    Unreadable,
    /// No program that plays sound is installed.
    NoPlayer,
    /// The speech server did not answer, or refused.
    Server,
    /// The recording could not be read.
    Audio,
    /// No speech-to-text engine is set up.
    NoRecognizer,
    /// Anything else; `text` says what.
    Failed,
}
impl Reason {
    pub fn id(self) -> &'static str {
        match self {
            Self::NoEngine => "no_engine",
            Self::NoVoice => "no_voice",
            Self::Unreadable => "unreadable",
            Self::NoPlayer => "no_player",
            Self::Server => "server",
            Self::Audio => "audio",
            Self::NoRecognizer => "no_recognizer",
            Self::Failed => "failed",
        }
    }
}

impl Reason {
    /// The same for the command line, and for an interface that does not know the code.
    fn explain(self) -> anyhow::Error {
        match self {
            Self::NoEngine => anyhow!("No program that speaks was found. Install espeak-ng."),
            Self::NoVoice => anyhow!("There is no voice for this language."),
            Self::Unreadable => anyhow!("The voice cannot read these characters."),
            Self::NoPlayer => {
                anyhow!("No program that plays sound was found. Install pw-play or paplay.")
            }
            Self::Server => anyhow!("The speech server cannot be used."),
            Self::Audio => anyhow!("The recording could not be read."),
            Self::NoRecognizer => anyhow!("No speech-to-text engine was found."),
            Self::Failed => anyhow!("The word could not be spoken."),
        }
    }
}

/// Why something ended without its result.
#[derive(Debug)]
enum Failure {
    /// The person stopped it, or a newer sound took its place.
    Stopped,
    Because(Reason, anyhow::Error),
}
impl From<Reason> for Failure {
    fn from(reason: Reason) -> Self {
        Self::Because(reason, reason.explain())
    }
}

/// The transcription of a word without slashes, or `None` when no trustworthy one can be made on
/// this computer. For saved words that arrive without one. Takes milliseconds.
pub fn transcribe(options: &Options, text: &str, language: &str) -> Option<String> {
    let language = voices::language_of(text, language, &[], options.english);
    transcribe_word(
        &engines::installed(options),
        text,
        &language,
        &Default::default(),
    )
}

/// Sentences get no transcription: nobody reads a line of it.
fn transcribe_word(
    installed: &Installed,
    text: &str,
    language: &str,
    cancel: &Cancellation,
) -> Option<String> {
    let text = text.trim();
    (text.chars().count() <= speech::MAX_WORD)
        .then(|| installed.transcribe(text, language, cancel))
        .flatten()
}

/// Tells the interface once, at start-up, whether anything can speak. Again after settings were
/// saved.
pub fn announce(options: &Options, emit: Emitter) {
    let options = options.clone();
    thread::spawn(move || emit(engines_message(&options, &engines::look_again(&options))));
}

/// Stops the sound when Ranslator quits. No player, recogniser or download is left behind.
pub fn stop() {
    cancel_check();
    cancel_download();
    playback::stop();
}

/// For `--doctor`: which engines, voices and players were found. No text, no key.
pub fn doctor(options: &Options) -> Value {
    let installed = engines::installed(options);
    let state = engines_message(options, &installed);
    json!({
        "engine": options.engine.id(),
        "available": state["available"],
        "active": state["active"],
        "player": state["player"],
        "espeak_ng": installed.espeak,
        "espeak_ng_voices": installed.espeak_voices.len(),
        "piper": installed.piper,
        "piper_voices": installed.piper_voices.iter().map(|voice| &voice.name).collect::<Vec<_>>(),
        "piper_default_folder": voices::default_download_dir(),
        "speech_dispatcher": installed.dispatcher,
        "server_configured": !options.server_url.trim().is_empty(),
        "server_key": state["key"],
        "players": installed.players.iter().map(|player| player.name).collect::<Vec<_>>(),
        "speaks_english_with": state["active"],
    })
}

/// `ranslator --pronounce [--slow] WORD [LANG]`: prints the transcription and speaks the word.
pub fn command_line(options: &Options, arguments: &[String]) -> Result<()> {
    let slow = arguments.iter().any(|argument| argument == "--slow");
    let words: Vec<&str> = arguments
        .iter()
        .map(|argument| argument.trim())
        .filter(|argument| !matches!(*argument, "" | "--slow"))
        .collect();
    let (word, named) = match words[..] {
        [word] => (word, ""),
        [word, language] => (word, language),
        _ => bail!("Usage: ranslator --pronounce [--slow] WORD [LANG]"),
    };
    let installed = engines::installed(options);
    let language = voices::language_of(word, named, &[], options.english);
    if let Some(ipa) = transcribe_word(&installed, word, &language, &Default::default()) {
        println!("/{ipa}/");
    } else if installed.espeak.is_some() && word.chars().count() <= speech::MAX_WORD {
        // Not on the standard output, where a script expects a transcription.
        if ipa::transcribes(&language) {
            eprintln!("There is no trustworthy transcription for this word ({language}).");
        } else {
            eprintln!("There is no trustworthy transcription for this language ({language}).");
        }
    }
    let speech = playback::Speech {
        options: options.clone(),
        text: word.to_owned(),
        language,
        own: vec![],
        slow,
    };
    match playback::say(&speech, &Default::default(), &|| ()) {
        Ok(()) | Err(Failure::Stopped) => Ok(()),
        Err(Failure::Because(_, error)) => Err(error),
    }
}

/// What speaks English now, for Settings. Empty when nothing does.
fn active(options: &Options, installed: &Installed) -> &'static str {
    let language = voices::language_of("water", "en", &[], options.english);
    installed
        .speaker(options, "water", &language)
        .map_or("", |speaker| speaker.engine().id())
}

fn has_server_key(options: &Options) -> bool {
    server::key(options).is_ok_and(|key| key.is_some())
}

fn engines_message(options: &Options, installed: &Installed) -> Value {
    let alone = |engine: Engine| Options {
        engine,
        ..options.clone()
    };
    let ready = |engine| !active(&alone(engine), installed).is_empty();
    // Piper speaks only the languages it has a voice for, which may leave English out.
    let piper = installed.piper.is_some() && !installed.piper_voices.is_empty();
    let mut languages: Vec<&str> = installed
        .piper_voices
        .iter()
        .map(|voice| voice.language.as_str())
        .collect();
    languages.sort_unstable();
    languages.dedup();
    let engines = [
        (
            Engine::Piper,
            piper && !installed.players.is_empty(),
            languages,
            installed.piper.is_some(),
        ),
        (
            Engine::EspeakNg,
            ready(Engine::EspeakNg),
            vec![],
            installed.espeak.is_some(),
        ),
        (
            Engine::SpeechDispatcher,
            ready(Engine::SpeechDispatcher),
            vec![],
            installed.dispatcher.is_some(),
        ),
        (
            Engine::Server,
            ready(Engine::Server),
            vec![],
            !options.server_url.trim().is_empty(),
        ),
    ];
    let available = engines
        .iter()
        .any(|(engine, ready, _, _)| match options.engine {
            Engine::Auto => *ready && *engine != Engine::Server,
            chosen => *ready && *engine == chosen,
        });
    let target_folder = if options.piper_voices.trim().is_empty() {
        voices::default_download_dir()
    } else {
        PathBuf::from(options.piper_voices.trim())
    };
    let installed_details: Vec<Value> = installed
        .piper_voices
        .iter()
        .map(|voice| {
            json!({
                "name": voice.name,
                "speaker": voice.speaker_label(),
                "language": voice.language,
                "quality": voice.quality_name(),
            })
        })
        .collect();
    let catalog: Vec<Value> = download::CATALOG
        .iter()
        .map(|entry| {
            let exact = installed
                .piper_voices
                .iter()
                .any(|voice| voice.name == entry.id);
            let language_covered = installed
                .piper_voices
                .iter()
                .any(|voice| voice.language == entry.language);
            json!({
                "id": entry.id,
                "language": entry.language,
                "speaker": entry.speaker,
                "quality": entry.quality,
                "bytes": entry.total_bytes(),
                "installed": exact,
                "language_covered": language_covered,
            })
        })
        .collect();
    json!({
        "type": "pronounce_engines",
        "available": available,
        "active": active(options, installed),
        "engines": engines.iter().map(|(engine, ready, voices, program)| json!({
            "id": engine.id(), "ready": ready, "voices": voices, "program": program,
        })).collect::<Vec<_>>(),
        "piper_voices": installed_details,
        "piper_catalog": catalog,
        "piper_folder": target_folder.display().to_string(),
        "piper_program": installed.piper.as_ref().map(|p| p.display().to_string()).unwrap_or_default(),
        "player": installed.players.first().map_or("", |player| player.name),
        "transcription": installed.espeak.is_some(),
        "key": has_server_key(options),
    })
}

/// The languages the person uses, likeliest first, for a word nobody named the language of.
fn own_languages(config: &Config) -> Vec<String> {
    let mut languages = vec![
        config.preferred_language.clone(),
        config.fallback_language.clone(),
        config.last_target.clone(),
    ];
    languages.extend(config.recent_targets.iter().cloned());
    languages.retain(|language| !matches!(language.as_str(), "" | "auto"));
    languages
}

/// The answer to `pronounce_describe`.
fn describe(options: &Options, own: &[String], message: &Value) -> Value {
    let text = message["text"].as_str().unwrap_or("").trim();
    let installed = engines::installed(options);
    let own: Vec<&str> = own.iter().map(String::as_str).collect();
    let named = message["language"].as_str().unwrap_or("");
    let language = voices::language_of(text, named, &own, options.english);
    let speaker = installed.speaker(options, text, &language);
    let ipa = transcribe_word(&installed, text, &language, &Default::default());
    json!({
        "type": "pronounce_described",
        "id": message["id"],
        "text": message["text"],
        "language": language,
        "ipa": ipa.unwrap_or_default(),
        "speech": speaker.is_ok(),
        "stress_uncertain": speaker.as_ref().is_ok_and(|s| s.stress_uncertain(&language)),
        "reason": speaker.as_ref().err().map_or("", |reason| reason.id()),
    })
}

static CHECK: Mutex<Option<Cancellation>> = Mutex::new(None);
static DOWNLOAD: Mutex<Option<Cancellation>> = Mutex::new(None);

fn cancel_check() {
    if let Some(cancel) = CHECK.lock().unwrap_or_else(|e| e.into_inner()).take() {
        cancel.store(true, Ordering::Relaxed);
    }
}

fn cancel_download() {
    if let Some(cancel) = DOWNLOAD.lock().unwrap_or_else(|e| e.into_inner()).take() {
        cancel.store(true, Ordering::Relaxed);
    }
}

struct DownloadGuard(Cancellation);
impl Drop for DownloadGuard {
    fn drop(&mut self) {
        let mut active = DOWNLOAD.lock().unwrap_or_else(|e| e.into_inner());
        if active
            .as_ref()
            .is_some_and(|current| std::sync::Arc::ptr_eq(current, &self.0))
        {
            *active = None;
        }
    }
}

/// The answer to `pronounce_check`. The recording is deleted in every case.
fn check(options: &Options, config: &Config, message: &Value, cancel: &Cancellation) -> Value {
    let id = &message["id"];
    let recording = Recording(PathBuf::from(message["path"].as_str().unwrap_or("")));
    let text = message["text"].as_str().unwrap_or("").trim();
    let own = own_languages(config);
    let own: Vec<&str> = own.iter().map(String::as_str).collect();
    let named = message["language"].as_str().unwrap_or("");
    let language = voices::language_of(text, named, &own, options.english);
    let attempt = check::Attempt {
        options,
        recogniser: config.modes.dictate.clone(),
        recording: &recording.0,
        text,
        language: &language,
    };
    match attempt.check(cancel) {
        Ok(mut answer) => {
            answer["type"] = "pronounce_checked".into();
            answer["id"] = id.clone();
            answer
        }
        Err(Failure::Stopped) => Value::Null,
        Err(Failure::Because(reason, error)) => json!({
            "type": "pronounce_error", "id": id, "reason": reason.id(), "text": error.to_string(),
        }),
    }
}

/// A recording the interface made for one check.
struct Recording(PathBuf);
impl Drop for Recording {
    fn drop(&mut self) {
        if self.0.is_absolute() {
            let _ = std::fs::remove_file(Path::new(&self.0));
        }
    }
}

/// The options a request brings with it, from a settings page that was not saved yet.
fn tried_options(message: &Value) -> Result<Option<Options>> {
    let Some(tried) = message.get("options") else {
        return Ok(None);
    };
    let options: Options =
        serde_json::from_value(tried.clone()).context("These settings cannot be used.")?;
    options.validate()?;
    Ok(Some(options))
}

/// Handles native messages whose type starts with `pronounce_`. Runs on the controller thread:
/// anything slower than a few milliseconds moves to a worker.
pub fn handle(context: &Context, message: &Value) {
    let emit = context.emit.clone();
    let options = context.config.pronunciation.clone();
    let message = message.clone();
    let text = |field: &str| message[field].as_str().unwrap_or("").to_owned();
    match message["type"].as_str().unwrap_or("") {
        "pronounce_describe" => {
            let own = own_languages(context.config);
            thread::spawn(move || emit(describe(&options, &own, &message)));
        }
        "pronounce_speak" => {
            let options = match tried_options(&message) {
                Ok(tried) => tried.unwrap_or(options),
                Err(error) => {
                    return emit(json!({
                        "type": "pronounce_error", "id": message["id"],
                        "reason": Reason::Failed.id(), "text": error.to_string(),
                    }));
                }
            };
            let speech = playback::Speech {
                options,
                text: text("text"),
                language: text("language"),
                own: own_languages(context.config),
                slow: message["slow"].as_bool().unwrap_or(false),
            };
            playback::speak(speech, message["id"].clone(), emit);
        }
        "pronounce_stop" => {
            cancel_check();
            playback::cancel();
        }
        "pronounce_check" => {
            cancel_check();
            let cancel = Cancellation::default();
            *CHECK.lock().unwrap_or_else(|e| e.into_inner()) = Some(cancel.clone());
            let config = context.config.clone();
            thread::spawn(move || {
                let answer = check(&options, &config, &message, &cancel);
                if !cancel.load(Ordering::Relaxed) && !answer.is_null() {
                    emit(answer);
                }
            });
        }
        "pronounce_engines" => {
            let mut options = options;
            let folder = text("piper_voices");
            let folder = folder.trim();
            if !folder.is_empty() && Path::new(folder).is_absolute() {
                options.piper_voices = folder.to_owned();
            }
            announce(&options, emit);
        }
        "pronounce_download_voice" => {
            let id = message["id"].clone();
            let voice_id = text("voice_id");
            let requested_folder = text("folder");
            let requested_folder = requested_folder.trim().to_owned();
            let target_dir = if !requested_folder.is_empty() {
                let path = PathBuf::from(&requested_folder);
                if !path.is_absolute() {
                    return emit(json!({
                        "type": "pronounce_download_done",
                        "id": id,
                        "voice_id": voice_id,
                        "ok": false,
                        "error": "Choose the folder with Piper voices by its full path.",
                    }));
                }
                path
            } else if !options.piper_voices.trim().is_empty() {
                PathBuf::from(options.piper_voices.trim())
            } else {
                voices::default_download_dir()
            };
            let cancel = {
                let mut active = DOWNLOAD.lock().unwrap_or_else(|e| e.into_inner());
                if active.is_some() {
                    return emit(json!({
                        "type": "pronounce_download_done",
                        "id": id,
                        "voice_id": voice_id,
                        "ok": false,
                        "error": "Another voice download is already in progress.",
                    }));
                }
                let cancel = Cancellation::default();
                *active = Some(cancel.clone());
                cancel
            };
            let mut refreshed_options = options;
            if !requested_folder.is_empty() {
                refreshed_options.piper_voices = requested_folder;
            }
            thread::spawn(move || {
                let _guard = DownloadGuard(cancel.clone());
                let speaker = download::lookup(&voice_id).map_or(voice_id.as_str(), |v| v.speaker);
                let result = download::install(&voice_id, &target_dir, &cancel, |done, total| {
                    let percent = done
                        .saturating_mul(100)
                        .checked_div(total)
                        .unwrap_or(0)
                        .min(100);
                    emit(json!({
                        "type": "pronounce_download_progress",
                        "id": id,
                        "voice_id": voice_id,
                        "downloaded": done,
                        "total": total,
                        "percent": percent,
                        "text": format!("Downloading voice {speaker}…"),
                    }));
                });
                match result {
                    Ok(()) => {
                        emit(json!({
                            "type": "pronounce_download_done",
                            "id": id,
                            "voice_id": voice_id,
                            "ok": true,
                        }));
                        emit(engines_message(
                            &refreshed_options,
                            &engines::look_again(&refreshed_options),
                        ));
                    }
                    Err(error) => {
                        emit(json!({
                            "type": "pronounce_download_done",
                            "id": id,
                            "voice_id": voice_id,
                            "ok": false,
                            "error": error.to_string(),
                        }));
                    }
                }
            });
        }
        "pronounce_cancel_download" => cancel_download(),
        "pronounce_key" => {
            let key = zeroize::Zeroizing::new(text("key"));
            thread::spawn(move || {
                if server::keep_key(&key).is_err() {
                    emit(json!({
                        "type": "pronounce_error", "id": message["id"],
                        "reason": Reason::Failed.id(),
                        "text": "The key of the speech server could not be stored.",
                    }));
                }
                emit(engines_message(&options, &engines::installed(&options)));
            });
        }
        _ => (),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn options_have_defaults_and_bounds() {
        let options: Options = serde_json::from_value(json!({})).unwrap();
        assert_eq!(options, Options::default());
        options.validate().unwrap();
        let check = |change: &dyn Fn(&mut Options)| {
            let mut options = Options::default();
            change(&mut options);
            options.validate()
        };
        assert!(check(&|o| o.slow = 0.5).is_ok());
        assert!(check(&|o| o.slow = 0.4).is_err());
        assert!(check(&|o| o.slow = 1.0).is_err());
        assert!(check(&|o| o.piper_voices = "voices".into()).is_err());
        assert!(check(&|o| o.engine = Engine::Server).is_err());
        assert!(check(&|o| o.server_url = "http://127.0.0.1:8880/v1".into()).is_ok());
        assert!(check(&|o| o.server_url = "http://speech.example/v1".into()).is_err());
        // Tried settings are held to the same bounds.
        assert_eq!(tried_options(&json!({"text": "water"})).unwrap(), None);
        let tried = tried_options(&json!({"options": {"engine": "piper", "slow": 0.6}}));
        assert_eq!(tried.unwrap().unwrap().engine, Engine::Piper);
        assert!(tried_options(&json!({"options": {"engine": "server"}})).is_err());
        assert!(tried_options(&json!({"options": {"engine": "nobody"}})).is_err());
        assert_eq!(
            serde_json::to_value(Engine::SpeechDispatcher).unwrap(),
            Engine::SpeechDispatcher.id()
        );
    }
}
