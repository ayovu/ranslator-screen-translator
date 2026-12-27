//! The programs that speak and play sound, and which of them speaks a word.
use super::{Engine, Options, Reason, ipa, voices, voices::PiperVoice};
use crate::{
    host,
    process::{self, Cancellation},
};
use anyhow::{Context, Result};
use std::{
    collections::HashSet,
    io::Read,
    path::{Path, PathBuf},
    process::Command,
    sync::{Arc, Mutex},
    time::Duration,
};

const LOOKUP_TIMEOUT: Duration = Duration::from_secs(6);
const PROBE_TIMEOUT: Duration = Duration::from_secs(3);
const TRANSCRIBE_TIMEOUT: Duration = Duration::from_secs(6);
/// How much of a program's file is read to recognise it.
const BEGINNING: u64 = 64 * 1024;

/// Programs that play a sound file and end with it, the best first. Every one is told to open
/// no window.
const PLAYERS: [(&str, &[&str]); 6] = [
    ("pw-play", &[]),
    ("paplay", &[]),
    ("aplay", &["-q"]),
    ("ffplay", &["-nodisp", "-autoexit", "-loglevel", "error"]),
    (
        "mpv",
        &[
            "--no-config",
            "--no-video",
            "--no-terminal",
            "--force-window=no",
        ],
    ),
    // Part of macOS.
    ("afplay", &[]),
];

#[derive(Clone, Debug)]
pub struct Player {
    pub name: &'static str,
    program: PathBuf,
    arguments: &'static [&'static str],
}
impl Player {
    pub fn command(&self, file: &Path) -> Command {
        let mut command = Command::new(&self.program);
        command.args(self.arguments).arg(file);
        command
    }
}

/// What was found on this computer.
#[derive(Clone, Debug, Default)]
pub struct Installed {
    pub espeak: Option<PathBuf>,
    pub espeak_voices: Vec<String>,
    pub piper: Option<PathBuf>,
    pub piper_voices: Vec<PiperVoice>,
    pub dispatcher: Option<PathBuf>,
    pub players: Vec<Player>,
}

/// Who speaks one text, and how to ask for it.
#[derive(Clone, Debug, PartialEq)]
pub enum Speaker {
    Espeak { program: PathBuf, voice: String },
    Piper { program: PathBuf, voice: PiperVoice },
    Dispatcher { program: PathBuf, language: String },
    Server,
}
impl Speaker {
    pub fn engine(&self) -> Engine {
        match self {
            Self::Espeak { .. } => Engine::EspeakNg,
            Self::Piper { .. } => Engine::Piper,
            Self::Dispatcher { .. } => Engine::SpeechDispatcher,
            Self::Server => Engine::Server,
        }
    }
    /// Whether the speech often has the wrong stress, or a wrong sound, in `language`. A speech
    /// server has rules of its own; the voices on this computer follow espeak-ng's.
    pub fn stress_uncertain(&self, language: &str) -> bool {
        *self != Self::Server && ipa::is_uncertain(language)
    }
}

/// Kept for the life of the process, because the lookup starts programs. With the folder of
/// Piper's voices it was made for.
static INSTALLED: Mutex<Option<(String, Arc<Installed>)>> = Mutex::new(None);

/// What is installed, looked up on first use. Not for the controller thread.
pub fn installed(options: &Options) -> Arc<Installed> {
    let mut known = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some((folder, installed)) = known.as_ref()
        && *folder == options.piper_voices
    {
        return installed.clone();
    }
    let found = Arc::new(Installed::find(options));
    *known = Some((options.piper_voices.clone(), found.clone()));
    found
}

/// The same after looking again: something may have been installed since.
pub fn look_again(options: &Options) -> Arc<Installed> {
    *INSTALLED.lock().unwrap_or_else(|e| e.into_inner()) = None;
    installed(options)
}

impl Installed {
    fn find(options: &Options) -> Self {
        let mut names = vec!["espeak-ng", "piper-tts", "piper", "spd-say"];
        names.extend(PLAYERS.iter().map(|(name, _)| *name));
        let mut programs = host::find_programs(&names)
            .unwrap_or_else(|_| vec![None; names.len()])
            .into_iter();
        let mut next = || programs.next().flatten();
        let (espeak, piper_tts, piper, dispatcher) = (next(), next(), next(), next());
        let players = PLAYERS
            .iter()
            .filter_map(|(name, arguments)| {
                Some(Player {
                    name,
                    program: next()?,
                    arguments,
                })
            })
            .collect();
        let espeak_voices = espeak.as_deref().map(espeak_voices).unwrap_or_default();
        let folders = if options.piper_voices.is_empty() {
            voices::usual_folders()
        } else {
            vec![PathBuf::from(&options.piper_voices)]
        };
        let piper = find_piper_candidates(piper_tts, piper)
            .into_iter()
            .find(|path| is_piper(path));
        Self {
            // Without a voice (its data is missing) the program can do nothing.
            espeak: espeak.filter(|_| !espeak_voices.is_empty()),
            espeak_voices,
            piper,
            piper_voices: voices::piper_voices(&folders),
            dispatcher,
            players,
        }
    }

    /// Who speaks `text` in `language`, or why nobody can.
    pub fn speaker(
        &self,
        options: &Options,
        text: &str,
        language: &str,
    ) -> Result<Speaker, Reason> {
        self.speakers(options, text, language)
            .map(|mut candidates| candidates.remove(0))
    }

    /// Ordered speakers for `text` in `language`, or why nobody can. Automatic mode keeps local
    /// fallbacks behind the primary voice so a broken runtime can fall back cleanly; the speech
    /// server is never chosen automatically.
    pub fn speakers(
        &self,
        options: &Options,
        text: &str,
        language: &str,
    ) -> Result<Vec<Speaker>, Reason> {
        if !text.chars().any(char::is_alphanumeric) {
            return Err(Reason::Unreadable);
        }
        // speech-dispatcher plays its sound itself; all others make a file.
        let with_player = |speaker: Result<Speaker, Reason>| {
            speaker.and_then(|speaker| {
                (!self.players.is_empty())
                    .then_some(speaker)
                    .ok_or(Reason::NoPlayer)
            })
        };
        match options.engine {
            Engine::Auto => {
                let mut candidates = Vec::new();
                let mut reason = None;
                let mut consider = |attempt: Result<Speaker, Reason>| match attempt {
                    Ok(speaker) => candidates.push(speaker),
                    Err(next) => {
                        reason = Some(match reason {
                            // Keep a specific reason (NoVoice, Unreadable, NoPlayer) over NoEngine.
                            Some(prev) if next == Reason::NoEngine => prev,
                            Some(prev) if prev == Reason::NoPlayer && next == Reason::NoVoice => {
                                prev
                            }
                            _ => next,
                        });
                    }
                };
                consider(with_player(self.piper(language)));
                consider(with_player(self.espeak(text, language)));
                // speech-dispatcher does not say which languages it speaks, so it comes last.
                consider(self.dispatcher(language));
                if candidates.is_empty() {
                    Err(reason.unwrap_or(Reason::NoEngine))
                } else {
                    Ok(candidates)
                }
            }
            Engine::EspeakNg => with_player(self.espeak(text, language)).map(|s| vec![s]),
            Engine::Piper => with_player(self.piper(language)).map(|s| vec![s]),
            Engine::SpeechDispatcher => self.dispatcher(language).map(|s| vec![s]),
            Engine::Server if options.server_url.trim().is_empty() => Err(Reason::NoEngine),
            Engine::Server => with_player(Ok(Speaker::Server)).map(|s| vec![s]),
        }
    }

    fn espeak(&self, text: &str, language: &str) -> Result<Speaker, Reason> {
        let program = self.espeak.clone().ok_or(Reason::NoEngine)?;
        let voice = voices::espeak_voice(&self.espeak_voices, language).ok_or(Reason::NoVoice)?;
        if !ipa::speaks(&voice, text) {
            return Err(Reason::Unreadable);
        }
        Ok(Speaker::Espeak { program, voice })
    }

    fn piper(&self, language: &str) -> Result<Speaker, Reason> {
        let program = self.piper.clone().ok_or(Reason::NoEngine)?;
        let voice = voices::piper_voice(&self.piper_voices, language).ok_or(Reason::NoVoice)?;
        Ok(Speaker::Piper {
            program,
            voice: voice.clone(),
        })
    }

    fn dispatcher(&self, language: &str) -> Result<Speaker, Reason> {
        Ok(Speaker::Dispatcher {
            program: self.dispatcher.clone().ok_or(Reason::NoEngine)?,
            language: language.to_owned(),
        })
    }

    /// The transcription of `text`, when espeak-ng can make one a reader may trust.
    pub fn transcribe(&self, text: &str, language: &str, cancel: &Cancellation) -> Option<String> {
        let voice = voices::espeak_voice(&self.espeak_voices, language)?;
        // Without a transcription in this language the program need not be started.
        if ipa::is_uncertain(&voice) {
            return None;
        }
        let output = self.espeak_output(text, &voice, cancel).ok()?;
        ipa::from_espeak(&voice, text, &output)
    }

    /// The sounds of `text`, to compare two words by. Empty without espeak-ng.
    pub fn sounds(&self, text: &str, language: &str, cancel: &Cancellation) -> Vec<String> {
        voices::espeak_voice(&self.espeak_voices, language)
            .and_then(|voice| {
                let output = self.espeak_output(text, &voice, cancel).ok()?;
                Some(ipa::sounds_of(&voice, text, &output))
            })
            .unwrap_or_default()
    }

    fn espeak_output(&self, text: &str, voice: &str, cancel: &Cancellation) -> Result<String> {
        let program = self.espeak.as_ref().context("espeak-ng is missing")?;
        let mut command = Command::new(program);
        command.args(ipa::ARGUMENTS).args(["-v", voice]);
        let output = host::run(&mut command, espeak_input(text), TRANSCRIBE_TIMEOUT, cancel)?;
        Ok(String::from_utf8_lossy(&output).into_owned())
    }
}

/// A text as espeak-ng reads it from its standard input: ending with a newline (see
/// [`ipa::ARGUMENTS`]), and without the double brackets that mark phoneme names.
pub fn espeak_input(text: &str) -> Vec<u8> {
    format!("{}\n", text.replace(['[', ']'], " ")).into_bytes()
}

fn espeak_voices(program: &Path) -> Vec<String> {
    let mut command = Command::new(program);
    command.arg("--voices");
    host::run(&mut command, vec![], LOOKUP_TIMEOUT, &Default::default())
        .map(|output| voices::parse_espeak_voices(&String::from_utf8_lossy(&output)))
        .unwrap_or_default()
}

/// Collects candidate Piper executables in strict priority order:
/// 1. `piper-tts` from `host::find_programs`
/// 2. User-local `~/.local/bin/piper-tts` and `~/.local/opt/piper-tts/{bin/,}{piper-tts,piper}`
/// 3. Any additional `piper-tts` entries across `PATH`
/// 4. `piper` from `host::find_programs` and remaining `PATH` entries (so `/usr/bin/piper` for
///    gaming mice never hides a real `piper` binary elsewhere in `PATH`)
fn find_piper_candidates(piper_tts: Option<PathBuf>, piper: Option<PathBuf>) -> Vec<PathBuf> {
    let mut candidates = Vec::new();
    let mut seen = HashSet::new();
    let mut push = |path: PathBuf| {
        if path.is_absolute() && seen.insert(path.clone()) {
            candidates.push(path);
        }
    };

    if let Some(path) = piper_tts {
        push(path);
    }
    if !host::sandboxed() {
        if let Some(home) = std::env::var_os("HOME")
            .map(PathBuf::from)
            .filter(|path| path.is_absolute())
        {
            for rel in [
                ".local/bin/piper-tts",
                ".local/opt/piper-tts/bin/piper-tts",
                ".local/opt/piper-tts/piper-tts",
                ".local/opt/piper-tts/bin/piper",
                ".local/opt/piper-tts/piper",
            ] {
                let candidate = home.join(rel);
                if is_executable(&candidate) {
                    push(candidate);
                }
            }
        }
        if let Some(path_env) = std::env::var_os("PATH") {
            for dir in std::env::split_paths(&path_env) {
                let candidate = dir.join("piper-tts");
                if is_executable(&candidate) {
                    push(candidate);
                }
            }
        }
    }
    if let Some(path) = piper {
        push(path);
    }
    if !host::sandboxed()
        && let Some(path_env) = std::env::var_os("PATH")
    {
        for dir in std::env::split_paths(&path_env) {
            let candidate = dir.join("piper");
            if is_executable(&candidate) {
                push(candidate);
            }
        }
    }
    candidates
}

fn is_executable(path: &Path) -> bool {
    let Ok(metadata) = std::fs::metadata(path) else {
        return false;
    };
    if !metadata.is_file() {
        return false;
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        metadata.permissions().mode() & 0o111 != 0
    }
    #[cfg(not(unix))]
    {
        true
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum PiperFile {
    /// Compiled ELF/Mach-O executable; safe to probe with `--help` without launching a GUI script.
    Compiled,
    /// Statically verified `piper-tts` launcher script (never executed during discovery).
    Script,
    /// Unknown script or libratbag mouse configuration GUI.
    Reject,
}

/// Whether a candidate program is real `piper-tts`. The settings program for gaming mice
/// (`/usr/bin/piper` on Arch Linux) is a GTK Python script with the same name; starting it would
/// open a GUI window. So every file is inspected statically first, and only compiled binaries are
/// probed with `--help` (with display variables cleared).
fn is_piper(program: &Path) -> bool {
    let Ok(bytes) = beginning(program) else {
        return false;
    };
    match classify_piper_file(&bytes) {
        PiperFile::Script => true,
        PiperFile::Compiled => probe_compiled_piper(program),
        PiperFile::Reject => false,
    }
}

fn classify_piper_file(beginning: &[u8]) -> PiperFile {
    // Compiled for Linux or macOS. The mouse program is a Python GTK script.
    const COMPILED: [&[u8]; 4] = [
        b"\x7fELF",
        b"\xcf\xfa\xed\xfe",
        b"\xfe\xed\xfa\xcf",
        b"\xca\xfe\xba\xbe",
    ];
    if COMPILED.iter().any(|magic| beginning.starts_with(magic)) {
        return PiperFile::Compiled;
    }
    let script = String::from_utf8_lossy(beginning);
    let mentions = |names: &[&str]| names.iter().any(|name| script.contains(name));
    let is_mouse_gui = mentions(&[
        "gi.repository",
        "ratbag",
        "piper.gresource",
        "piper.application",
        "Gtk",
    ]);
    let is_tts_script = mentions(&[
        "piper.__main__",
        "piper_tts.__main__",
        "piper.cli",
        "PiperVoice",
        "piper_tts",
        "piper-tts",
    ]);
    if script.starts_with("#!") && !is_mouse_gui && is_tts_script {
        PiperFile::Script
    } else {
        PiperFile::Reject
    }
}

#[cfg(test)]
fn is_piper_file(beginning: &[u8]) -> bool {
    classify_piper_file(beginning) != PiperFile::Reject
}

/// Verifies that `--help` output from a compiled binary matches Piper TTS flags.
fn is_piper_help(output: &str) -> bool {
    let lower = output.to_ascii_lowercase();
    lower.contains("--model")
        && (lower.contains("--output_file")
            || lower.contains("--output-file")
            || lower.contains("--length_scale")
            || lower.contains("--length-scale")
            || lower.contains("onnx"))
}

fn probe_compiled_piper(program: &Path) -> bool {
    if host::sandboxed() {
        let mut command = Command::new("/bin/sh");
        command
            .args([
                "-c",
                "DISPLAY= WAYLAND_DISPLAY= \"$1\" --help 2>&1 || true",
                "ranslator-piper-probe",
            ])
            .arg(program);
        return host::run(&mut command, vec![], PROBE_TIMEOUT, &Default::default())
            .is_ok_and(|out| is_piper_help(&String::from_utf8_lossy(&out)));
    }
    let mut command = Command::new(program);
    command
        .arg("--help")
        .env_remove("DISPLAY")
        .env_remove("WAYLAND_DISPLAY");
    process::run_capture(&mut command, vec![], PROBE_TIMEOUT, &Default::default()).is_ok_and(
        |out| {
            let combined = format!(
                "{}\n{}",
                String::from_utf8_lossy(&out.stdout),
                String::from_utf8_lossy(&out.stderr)
            );
            is_piper_help(&combined)
        },
    )
}

/// The first part of a program's file. Inside Flatpak the program is one of the host's, whose
/// files the sandbox does not show at the same path.
fn beginning(program: &Path) -> Result<Vec<u8>> {
    if host::sandboxed() {
        let mut command = Command::new("head");
        command
            .args(["-c", &BEGINNING.to_string(), "--"])
            .arg(program);
        return host::run(&mut command, vec![], LOOKUP_TIMEOUT, &Default::default());
    }
    let mut bytes = Vec::new();
    std::fs::File::open(program)?
        .take(BEGINNING)
        .read_to_end(&mut bytes)?;
    Ok(bytes)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_mouse_settings_program_is_not_the_speech_program() {
        // As libratbag's program begins (Arch Linux /usr/bin/piper). It imports a module named piper as well.
        let mouse = "#!/usr/bin/python3\nimport sys\nimport gi\n\
            gi.require_version('Gtk', '3.0')\nfrom gi.repository import Gio, Gtk\n\
            resource = Gio.resource_load('/usr/share/piper/piper.gresource')\n\
            from piper.application import Application\n";
        assert!(!is_piper_file(mouse.as_bytes()));
        let mouse = "#!/usr/bin/python3\nfrom piper.ratbagd import Ratbagd, PiperVoice\n";
        assert!(!is_piper_file(mouse.as_bytes()));
        // As pip, pipx, and uv write it (including piper-tts 1.9+), a wrapper, and a compiled binary.
        let pip = "#!/home/someone/venv/bin/python\n# -*- coding: utf-8 -*-\nimport re\n\
            import sys\nfrom piper.__main__ import main\nif __name__ == '__main__':\n\
            \x20   sys.exit(main())\n";
        assert_eq!(classify_piper_file(pip.as_bytes()), PiperFile::Script);
        let piper_1_9 = "#!/home/someone/.local/opt/piper-tts/bin/python\n\
            import sys\nfrom piper_tts.__main__ import main\nsys.exit(main())\n";
        assert_eq!(classify_piper_file(piper_1_9.as_bytes()), PiperFile::Script);
        let piper_cli = "#!/usr/bin/python3\nfrom piper.cli import main\nmain()\n";
        assert_eq!(classify_piper_file(piper_cli.as_bytes()), PiperFile::Script);
        assert!(is_piper_file(
            b"#!/bin/sh\nexec /opt/piper-tts/piper \"$@\"\n"
        ));
        assert_eq!(
            classify_piper_file(b"\x7fELF\x02\x01\x01\x00"),
            PiperFile::Compiled
        );
        // Nobody knows what these are, so they are not started.
        assert!(!is_piper_file(b"#!/bin/sh\nexec something \"$@\"\n"));
        assert!(!is_piper_file(b"from piper.__main__ import main\n"));
        assert!(!is_piper_file(b""));

        // Compiled binary help validation rejects unrelated tools and accepts real Piper CLI.
        assert!(is_piper_help(
            "usage: piper [-h] -m MODEL [-f OUTPUT_FILE] [--length-scale LENGTH_SCALE]\n\
             -m MODEL, --model MODEL  Path to Onnx model file\n\
             --output_file OUTPUT_FILE"
        ));
        assert!(is_piper_help(
            "usage: piper --model path.onnx --output-file out.wav"
        ));
        assert!(!is_piper_help(
            "Usage: piper [OPTIONS]\nConfigure gaming mice via ratbagd"
        ));
        assert!(!is_piper_help("GNU coreutils 9.5"));
    }

    #[test]
    fn a_program_is_recognised_by_its_file_without_being_started() {
        let folder = tempfile::tempdir().unwrap();
        let started = folder.path().join("started");
        let program = folder.path().join("piper");
        std::fs::write(
            &program,
            format!(
                "#!/bin/sh\n: > '{}'\n# from gi.repository import Gtk\n",
                started.display()
            ),
        )
        .unwrap();
        #[cfg(unix)]
        std::fs::set_permissions(
            &program,
            std::os::unix::fs::PermissionsExt::from_mode(0o755),
        )
        .unwrap();
        assert!(!is_piper(&program));
        assert!(!is_piper(&folder.path().join("missing")));
        assert!(!started.exists());
        // An unrelated compiled ELF binary is rejected by --help verification.
        let true_bin = Path::new("/usr/bin/true");
        if true_bin.exists() {
            assert!(!is_piper(true_bin));
        }
    }

    fn everything() -> Installed {
        let program = |name: &str| Some(PathBuf::from("/bin").join(name));
        let voice = |name: &str, language: &str| {
            let folder = tempfile::tempdir().unwrap();
            std::fs::write(folder.path().join(format!("{name}.onnx")), b"").unwrap();
            std::fs::write(
                folder.path().join(format!("{name}.onnx.json")),
                format!(r#"{{"language": {{"code": "{language}"}}}}"#),
            )
            .unwrap();
            voices::piper_voices(&[folder.path().to_owned()]).remove(0)
        };
        Installed {
            espeak: program("espeak-ng"),
            espeak_voices: ["en-gb", "en-us", "de", "uk", "ja", "cmn"]
                .map(str::to_owned)
                .to_vec(),
            piper: program("piper-tts"),
            piper_voices: vec![
                voice("en_US-amy-low", "en_US"),
                voice("uk_UA-lada", "uk_UA"),
            ],
            dispatcher: program("spd-say"),
            players: vec![Player {
                name: "pw-play",
                program: "/bin/pw-play".into(),
                arguments: &[],
            }],
        }
    }

    #[test]
    fn automatic_takes_piper_then_espeak_then_the_dispatcher_and_never_the_server() {
        let mut installed = everything();
        let options = Options {
            server_url: "http://127.0.0.1:8880/v1".into(),
            ..Options::default()
        };
        let engine = |installed: &Installed, text: &str, language: &str| {
            installed
                .speaker(&options, text, language)
                .map(|speaker| speaker.engine())
        };
        assert_eq!(engine(&installed, "water", "en-us"), Ok(Engine::Piper));
        // No Piper voice for German.
        assert_eq!(engine(&installed, "Wasser", "de"), Ok(Engine::EspeakNg));
        // espeak-ng has no voice for Klingon, and only names Chinese characters in Japanese.
        assert_eq!(
            engine(&installed, "bIQ", "tlh"),
            Ok(Engine::SpeechDispatcher)
        );
        assert_eq!(
            engine(&installed, "日本", "ja"),
            Ok(Engine::SpeechDispatcher)
        );
        installed.dispatcher = None;
        assert_eq!(engine(&installed, "bIQ", "tlh"), Err(Reason::NoVoice));
        assert_eq!(engine(&installed, "日本", "ja"), Err(Reason::Unreadable));
        assert_eq!(engine(&installed, "…", "en-gb"), Err(Reason::Unreadable));
        installed.piper = None;
        assert_eq!(engine(&installed, "water", "en-us"), Ok(Engine::EspeakNg));
        installed.espeak = None;
        assert_eq!(engine(&installed, "water", "en-us"), Err(Reason::NoEngine));
    }

    #[test]
    fn automatic_lists_local_fallbacks_in_order_and_preserves_specific_errors() {
        let mut installed = everything();
        let options = Options {
            server_url: "http://127.0.0.1:8880/v1".into(),
            ..Options::default()
        };
        let list = |installed: &Installed, text: &str, language: &str| {
            installed.speakers(&options, text, language).map(|all| {
                all.into_iter()
                    .map(|speaker| speaker.engine())
                    .collect::<Vec<_>>()
            })
        };
        assert_eq!(
            list(&installed, "water", "en-us"),
            Ok(vec![
                Engine::Piper,
                Engine::EspeakNg,
                Engine::SpeechDispatcher,
            ])
        );
        // Piper is installed, espeak-ng and dispatcher are not: a missing Piper voice reports
        // NoVoice rather than collapsing into NoEngine.
        installed.espeak = None;
        installed.dispatcher = None;
        assert_eq!(list(&installed, "Wasser", "de"), Err(Reason::NoVoice));
        // Without a player, Piper installed alone reports NoPlayer rather than NoEngine.
        installed.players.clear();
        assert_eq!(list(&installed, "water", "en-us"), Err(Reason::NoPlayer));
    }

    #[test]
    fn a_chosen_engine_speaks_or_says_why_not() {
        let installed = everything();
        let ask = |engine: Engine, server: &str, text: &str, language: &str| {
            let options = Options {
                engine,
                server_url: server.into(),
                ..Options::default()
            };
            installed
                .speaker(&options, text, language)
                .map(|speaker| speaker.engine())
        };
        assert_eq!(
            ask(Engine::EspeakNg, "", "water", "en-us"),
            Ok(Engine::EspeakNg)
        );
        assert_eq!(ask(Engine::Piper, "", "Wasser", "de"), Err(Reason::NoVoice));
        assert_eq!(
            ask(Engine::SpeechDispatcher, "", "Wasser", "de"),
            Ok(Engine::SpeechDispatcher)
        );
        assert_eq!(
            ask(Engine::Server, "", "Wasser", "de"),
            Err(Reason::NoEngine)
        );
        // A server reads every script.
        assert_eq!(
            ask(Engine::Server, "https://speech.example/v1", "日本", "ja"),
            Ok(Engine::Server)
        );
    }

    #[test]
    fn only_the_dispatcher_can_do_without_a_player() {
        let installed = Installed {
            players: vec![],
            ..everything()
        };
        let ask = |engine| {
            let options = Options {
                engine,
                server_url: "http://127.0.0.1:8880/v1".into(),
                ..Options::default()
            };
            installed
                .speaker(&options, "water", "en-us")
                .map(|speaker| speaker.engine())
        };
        for engine in [Engine::EspeakNg, Engine::Piper, Engine::Server] {
            assert_eq!(ask(engine), Err(Reason::NoPlayer));
        }
        assert_eq!(ask(Engine::Auto), Ok(Engine::SpeechDispatcher));
        assert_eq!(ask(Engine::SpeechDispatcher), Ok(Engine::SpeechDispatcher));
    }

    #[test]
    fn every_voice_on_this_computer_warns_of_an_uncertain_stress() {
        let installed = everything();
        let uncertain = |engine: Engine, text: &str, language: &str| {
            let options = Options {
                engine,
                server_url: "http://127.0.0.1:8880/v1".into(),
                ..Options::default()
            };
            installed
                .speaker(&options, text, language)
                .unwrap()
                .stress_uncertain(language)
        };
        for engine in [Engine::EspeakNg, Engine::Piper, Engine::SpeechDispatcher] {
            assert!(uncertain(engine, "вода", "uk"), "{engine:?}");
            assert!(!uncertain(engine, "water", "en-us"), "{engine:?}");
        }
        assert!(!uncertain(Engine::Server, "вода", "uk"));
    }

    #[test]
    fn the_input_of_espeak_ends_with_a_newline() {
        assert_eq!(espeak_input("take off"), b"take off\n");
        // [[…]] would be read as phoneme names.
        assert_eq!(espeak_input("[[hello]]"), b"  hello  \n");
    }
}
