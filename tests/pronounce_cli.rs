//! `ranslator --pronounce`, `--doctor` and `--look-up` from the outside.
//!
//! No sound is ever played. Every program that speaks or plays is a script of this test, which
//! writes down how it was called. The scripts lie in `~/.local/bin` of a private home: Ranslator
//! looks there before anywhere else (`src/host.rs`), so a player that is really installed is not
//! found, wherever it is. Settings, data and cache are private too, there is no session bus, and
//! nothing but 127.0.0.1 is contacted.
#![cfg(unix)]

use serde_json::{Value, json};
use std::{
    fs,
    os::unix::fs::PermissionsExt,
    path::{Path, PathBuf},
    process::{Command, Stdio},
    time::{Duration, Instant},
};

const PLAYERS: [&str; 6] = ["pw-play", "paplay", "aplay", "ffplay", "mpv", "afplay"];
const SAMPLE_RATE: u32 = 22050;

/// Speaks like espeak-ng 1.52: the same options, the same transcriptions, and a sound file that
/// is loud from its first sample to its last. Without `-q`, `-w` or `--stdout` the real program
/// plays through the speakers itself, which is written down as `aloud`.
const ESPEAK: &str = r#"#!/bin/sh
PATH=/usr/bin:/bin
file= quiet= ipa= stdin= voice= speed=175 words=
while [ $# -gt 0 ]; do
    case $1 in
        --voices*) cat <<'VOICES'
Pty Language       Age/Gender VoiceName          File                 Other Languages
 5  de              --/M      German             gmw/de
 2  en-gb           --/M      English_(Great_Britain) gmw/en               (en 2)
 2  en-us           --/M      English_(America)  gmw/en-US            (en 3)
 5  ru              --/M      Russian            zle/ru
 5  uk              --/M      Ukrainian          zle/uk
VOICES
            exit 0 ;;
        --version)
            echo 'eSpeak NG text-to-speech: 1.52.0  Data at: /usr/share/espeak-ng-data'
            exit 0 ;;
        --ipa*) ipa=1 ;;
        --stdin) stdin=1 ;;
        --stdout) file=/dev/stdout ;;
        --) shift; words=$*; break ;;
        --*) ;;
        -q*) quiet=1 ;;
        -w) file=$2; shift ;;
        -w*) file=${1#-w} ;;
        -v) voice=$2; shift ;;
        -v*) voice=${1#-v} ;;
        -s) speed=$2; shift ;;
        -s*) speed=${1#-s} ;;
        -f) words=$(cat "$2"); shift ;;
        -[abdgklpP]) shift ;;
        -?*) ;;
        *) words="$words $1" ;;
    esac
    shift
done
if [ -n "$stdin" ]; then words=$(cat); fi
words=$(echo $words)
if [ -n "$ipa" ]; then
    case $words in
        ubiquitous) echo ' juːbˈɪkwɪtəs' ;;
        thorough) echo ' θˈʌɹə' ;;
        Straße) echo ' ʃtɾˈɑːsə' ;;
        повсюдний) echo ' pofsjˈudnɪj' ;;
        *) echo " $words" ;;
    esac
fi
if [ -n "$file" ]; then
    cat "$HOME/spoken.wav" > "$file"
    echo "espeak-ng sound $voice $speed $words" >> "$HOME/log"
elif [ -n "$ipa$quiet" ]; then
    echo "espeak-ng ipa $voice $speed $words" >> "$HOME/log"
fi
if [ -z "$file$quiet" ]; then echo "espeak-ng aloud $words" >> "$HOME/log"; fi
"#;

/// Plays nothing: keeps a copy of the file it was given, and takes a moment like a real player.
const PLAYER: &str = r#"#!/bin/sh
PATH=/usr/bin:/bin
name=${0##*/}
case " $* " in *" --version "* | *" --help "* | *" -version "*) exit 0 ;; esac
file=
for argument do
    if [ -f "$argument" ]; then file=$argument; fi
done
number=$(($(ls "$HOME/played" | wc -l) + 1))
if [ -n "$file" ]; then cat "$file" > "$HOME/played/$number.wav"
else cat > "$HOME/played/$number.wav"; fi
sleep 0.4
echo "$name played $number" >> "$HOME/log"
"#;

/// The settings program for gaming mice, which is called `piper` too: the first lines of the
/// real one. Starting it would open a window.
const MOUSE_PIPER: &str = r#"#!/usr/bin/python3
import sys
import gi
from gi.repository import Gio
open(__import__("os").environ["HOME"] + "/log", "a").write("mouse program started\n")
"#;

/// The start script that pip and pipx write for Piper 1.9, where the module has a new name.
const SPEECH_PIPER: &str = r#"#!/usr/bin/python3
import sys
from piper_tts.__main__ import main
if __name__ == '__main__':
    if sys.argv[0].endswith('.exe'):
        sys.argv[0] = sys.argv[0][:-4]
    sys.exit(main())
"#;
/// Piper itself, as far as its command line goes. Without a file it plays through ffplay.
const PIPER_MODULE: &str = r#"
import argparse, os, shutil, sys
def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("-m", "--model", required=True)
    parser.add_argument("-c", "--config")
    parser.add_argument("-i", "--input-file", "--input_file", action="append")
    parser.add_argument("-f", "--output-file", "--output_file")
    parser.add_argument("-d", "--output-dir", "--output_dir")
    parser.add_argument("--output-raw", "--output_raw", action="store_true")
    parser.add_argument("-s", "--speaker", type=int)
    parser.add_argument("--length-scale", "--length_scale", type=float)
    parser.add_argument("--noise-scale", "--noise_scale", type=float)
    parser.add_argument("--noise-w-scale", "--noise_w_scale", "--noise-w", "--noise_w", type=float)
    parser.add_argument("--cuda", action="store_true")
    parser.add_argument("--sentence-silence", "--sentence_silence", type=float, default=0.0)
    parser.add_argument("--volume", type=float, default=1.0)
    parser.add_argument("--no-normalize", action="store_true")
    parser.add_argument("--data-dir", "--data_dir", action="append")
    parser.add_argument("--debug", action="store_true")
    parser.add_argument("text", nargs="*")
    options = parser.parse_args()
    home = os.environ["HOME"]
    text = " ".join(options.text)
    for name in options.input_file or []:
        text += open(name, encoding="utf-8").read()
    text = (text or sys.stdin.read()).strip()
    log = open(home + "/log", "a", encoding="utf-8")
    if options.output_file is None:
        log.write(f"piper aloud {text}\n")
        return
    target = sys.stdout.buffer if options.output_file == "-" else open(options.output_file, "wb")
    with open(home + "/spoken.wav", "rb") as sound:
        shutil.copyfileobj(sound, target)
    model = os.path.basename(options.model)
    log.write(f"piper sound {model} {options.length_scale or 1.0} {text}\n")
"#;

/// A computer with the programs a test puts there.
struct Computer {
    root: tempfile::TempDir,
}
struct Answer {
    ended_well: bool,
    output: String,
    errors: String,
}
impl Computer {
    fn new() -> Self {
        let root = tempfile::tempdir().unwrap();
        for directory in [
            "home/.local/bin",
            "home/played",
            "config/ranslator",
            "data/ranslator",
            "cache",
            "runtime",
            "tmp",
            "bin",
        ] {
            fs::create_dir_all(root.path().join(directory)).unwrap();
        }
        let private = fs::Permissions::from_mode(0o700);
        fs::set_permissions(root.path().join("runtime"), private).unwrap();
        let computer = Self { root };
        fs::write(computer.path("home/spoken.wav"), tone(0.5)).unwrap();
        // Nothing may look a word up in an online dictionary.
        computer.configure(json!({}));
        computer
    }
    /// One that speaks with espeak-ng and plays with `player`. The other players are there as
    /// well, because one of them may be installed where a test cannot hide it.
    fn that_speaks() -> Self {
        let computer = Self::new();
        computer.program("espeak-ng", ESPEAK);
        for player in PLAYERS {
            computer.program(player, PLAYER);
        }
        computer.stays_silent();
        computer
    }
    /// Refuses to go on when Ranslator found a player that is not a script of this test, because
    /// the person at this computer would hear it.
    fn stays_silent(&self) {
        let player = self.player();
        let ours = PathBuf::from(&player).starts_with(self.root.path());
        assert!(
            ours || PLAYERS.contains(&player.as_str()),
            "This would be heard: {player}"
        );
    }
    /// The player that Ranslator would use, by its name or its path.
    fn player(&self) -> String {
        let answer = self.run(&["--doctor"]);
        let doctor: Value = serde_json::from_str(&answer.output).unwrap();
        doctor["pronunciation"]["player"].as_str().unwrap().into()
    }
    fn path(&self, name: &str) -> PathBuf {
        self.root.path().join(name)
    }
    fn configure(&self, mut settings: Value) {
        settings["dictionary"] = json!({"enabled": false});
        settings["welcome_shown"] = json!(true);
        let file = self.path("config/ranslator/config.json");
        fs::write(file, settings.to_string()).unwrap();
    }
    fn program(&self, name: &str, script: &str) {
        let file = self.path("home/.local/bin").join(name);
        fs::write(&file, script).unwrap();
        fs::set_permissions(&file, fs::Permissions::from_mode(0o755)).unwrap();
    }
    fn command(&self, arguments: &[&str]) -> Command {
        let mut command = Command::new(env!("CARGO_BIN_EXE_ranslator"));
        command
            .args(arguments)
            .env_clear()
            .env("PATH", self.path("bin"))
            .env("LANG", "C.UTF-8")
            .env("HOME", self.path("home"))
            .env("TMPDIR", self.path("tmp"))
            .env("XDG_CONFIG_HOME", self.path("config"))
            .env("XDG_DATA_HOME", self.path("data"))
            .env("XDG_CACHE_HOME", self.path("cache"))
            .env("XDG_RUNTIME_DIR", self.path("runtime"))
            .env("QT_QPA_PLATFORM", "offscreen")
            .env(
                "DBUS_SESSION_BUS_ADDRESS",
                format!("unix:path={}", self.path("runtime/no-bus").display()),
            )
            .env("NO_AT_BRIDGE", "1")
            .stdin(Stdio::null());
        // Builds against a Qt outside the default library path need the caller's.
        if let Some(libraries) = std::env::var_os("LD_LIBRARY_PATH") {
            command.env("LD_LIBRARY_PATH", libraries);
        }
        command
    }
    fn run(&self, arguments: &[&str]) -> Answer {
        let (output, errors) = (self.path("output"), self.path("errors"));
        let mut process = self
            .command(arguments)
            .stdout(fs::File::create(&output).unwrap())
            .stderr(fs::File::create(&errors).unwrap())
            .spawn()
            .unwrap();
        let deadline = Instant::now() + Duration::from_secs(30);
        let status = loop {
            if let Some(status) = process.try_wait().unwrap() {
                break status;
            }
            if Instant::now() > deadline {
                let _ = process.kill();
                let _ = process.wait();
                panic!("{arguments:?} did not end:\n{}", self.log());
            }
            std::thread::sleep(Duration::from_millis(20));
        };
        Answer {
            ended_well: status.success(),
            output: fs::read_to_string(output).unwrap(),
            errors: fs::read_to_string(errors).unwrap(),
        }
    }
    /// Says a word and expects that all went well.
    fn pronounce(&self, arguments: &[&str]) -> String {
        let answer = self.run(&[&["--pronounce"], arguments].concat());
        assert!(answer.ended_well, "{}\n{}", answer.errors, self.log());
        answer.output
    }
    fn log(&self) -> String {
        fs::read_to_string(self.path("home/log")).unwrap_or_default()
    }
    /// What the programs whose lines begin like this wrote down.
    fn calls(&self, beginning: &str) -> Vec<String> {
        let log = self.log();
        let lines = log.lines().filter(|line| line.starts_with(beginning));
        lines.map(str::to_owned).collect()
    }
    fn played(&self) -> Vec<Vec<u8>> {
        let count = fs::read_dir(self.path("home/played")).unwrap().count();
        (1..=count)
            .map(|n| fs::read(self.path(&format!("home/played/{n}.wav"))).unwrap())
            .collect()
    }
}

/// Mono, 16 bits, a tone that is loud all the time.
fn tone(seconds: f64) -> Vec<u8> {
    let samples = (f64::from(SAMPLE_RATE) * seconds) as u32;
    let mut sound = Vec::new();
    sound.extend(b"RIFF");
    sound.extend((36 + samples * 2).to_le_bytes());
    sound.extend(b"WAVEfmt ");
    sound.extend(16u32.to_le_bytes());
    sound.extend(1u16.to_le_bytes());
    sound.extend(1u16.to_le_bytes());
    sound.extend(SAMPLE_RATE.to_le_bytes());
    sound.extend((SAMPLE_RATE * 2).to_le_bytes());
    sound.extend(2u16.to_le_bytes());
    sound.extend(16u16.to_le_bytes());
    sound.extend(b"data");
    sound.extend((samples * 2).to_le_bytes());
    for n in 0..samples {
        let value: i16 = if n / 50 % 2 == 0 { 8000 } else { -8000 };
        sound.extend(value.to_le_bytes());
    }
    sound
}
/// How long a mono sound of 16 bits is, and how much of it is silent at the beginning.
fn silence_and_length(sound: &[u8]) -> (f64, f64) {
    assert_eq!((&sound[..4], &sound[8..12]), (&b"RIFF"[..], &b"WAVE"[..]));
    let rate = u32::from_le_bytes(sound[24..28].try_into().unwrap());
    let data = sound.windows(4).position(|part| part == b"data").unwrap();
    let samples: Vec<_> = sound[data + 8..].chunks_exact(2).collect();
    let quiet = samples
        .iter()
        .take_while(|sample| i16::from_le_bytes([sample[0], sample[1]]).unsigned_abs() < 200)
        .count();
    let seconds = |samples: usize| samples as f64 / f64::from(rate);
    (seconds(quiet), seconds(samples.len()))
}
/// The speed in a line of the fake espeak-ng: `espeak-ng sound VOICE SPEED WORDS`.
fn speed(call: &str) -> f64 {
    call.split(' ').nth(3).unwrap().parse().unwrap()
}

#[test]
fn a_word_is_transcribed_and_played_once() {
    let computer = Computer::that_speaks();
    let output = computer.pronounce(&["ubiquitous"]);
    // As dictionaries write it: the stress before the syllable, not before the vowel.
    assert!(output.contains("juːˈbɪkwɪtəs"), "{output}");
    let played = computer.played();
    assert_eq!(played.len(), 1, "{}", computer.log());
    // The command does not end before the sound does.
    assert_eq!(computer.log().matches("played 1").count(), 1);
    // Sound outputs that were asleep swallow the beginning, so there is a little silence first.
    let (silence, length) = silence_and_length(&played[0]);
    assert!((0.09..0.4).contains(&silence), "{silence} s");
    assert!(length >= silence + 0.4, "{length} s");
    assert_eq!(computer.calls("espeak-ng aloud"), [""; 0]);

    // The second time the sound is there already, and only its owner can read it.
    computer.pronounce(&["ubiquitous"]);
    assert_eq!(computer.played().len(), 2);
    assert_eq!(computer.calls("espeak-ng sound").len(), 1);
    let folder = computer.path("cache/ranslator/speech");
    let mode = |path: &Path| fs::metadata(path).unwrap().permissions().mode() & 0o777;
    assert_eq!(mode(&folder), 0o700);
    for file in fs::read_dir(folder).unwrap() {
        let file = file.unwrap();
        assert_eq!(mode(&file.path()), 0o600);
        let name = file.file_name().into_string().unwrap();
        assert!(!name.contains("ubiq"), "The word is in the name {name}");
    }
}

#[test]
fn slowly_means_a_slower_voice_and_the_accent_follows_the_settings() {
    let computer = Computer::that_speaks();
    computer.pronounce(&["thorough"]);
    computer.pronounce(&["--slow", "thorough"]);
    let calls = computer.calls("espeak-ng sound");
    assert_eq!(calls.len(), 2, "{}", computer.log());
    // Not the same sound stretched: the voice itself speaks at 0.7 of its speed.
    let share = speed(&calls[1]) / speed(&calls[0]);
    assert!((0.65..0.75).contains(&share), "{calls:?}");
    assert!(!calls[0].to_lowercase().contains("us "), "{calls:?}");

    computer.configure(json!({"pronunciation": {"english": "american", "slow": 0.5}}));
    computer.pronounce(&["ubiquitous"]);
    computer.pronounce(&["--slow", "ubiquitous"]);
    let calls = computer.calls("espeak-ng sound");
    assert!(calls[2].to_lowercase().contains("en-us"), "{calls:?}");
    let share = speed(&calls[3]) / speed(&calls[2]);
    assert!((0.45..0.55).contains(&share), "{calls:?}");
}

#[test]
fn a_language_can_be_named_and_an_untrustworthy_transcription_is_left_out() {
    let computer = Computer::that_speaks();
    let output = computer.pronounce(&["Straße", "de"]);
    assert!(output.contains("ˈʃtʁaːsə"), "{output}");
    assert!(computer.calls("espeak-ng sound")[0].contains("de "));
    // espeak-ng often stresses the wrong syllable in Ukrainian. The word is spoken, and nothing
    // is written that somebody could learn wrongly.
    let output = computer.pronounce(&["повсюдний", "uk"]);
    assert!(
        !output.contains('ˈ') && !output.contains("pofsj"),
        "{output}"
    );
    assert_eq!(computer.played().len(), 2);
}

#[test]
fn without_a_voice_or_a_player_it_says_so_and_fails() {
    let elsewhere = |names: &[&str]| {
        let folders = ["/usr/local/bin", "/opt/homebrew/bin", "/opt/local/bin"];
        folders.iter().any(|folder| {
            names
                .iter()
                .any(|name| Path::new(folder).join(name).exists())
        })
    };
    if elsewhere(&["espeak-ng", "piper", "piper-tts", "spd-say"]) || elsewhere(&PLAYERS) {
        eprintln!(
            "Skipped: programs that speak or play are installed where they are always found."
        );
        return;
    }
    let computer = Computer::new();
    let answer = computer.run(&["--pronounce", "ubiquitous"]);
    assert!(!answer.ended_well);
    assert!(answer.errors.contains("espeak-ng"), "{}", answer.errors);

    // The mouse program is called `piper` too, and it must not be started to find that out.
    computer.program("piper", MOUSE_PIPER);
    let answer = computer.run(&["--pronounce", "ubiquitous"]);
    assert!(!answer.ended_well);
    assert!(answer.errors.contains("espeak-ng"), "{}", answer.errors);
    computer.run(&["--doctor"]);
    assert_eq!(computer.log(), "");

    // A Mac always has a player.
    if cfg!(target_os = "macos") {
        return;
    }
    computer.program("espeak-ng", ESPEAK);
    assert_eq!(computer.player(), "");
    let answer = computer.run(&["--pronounce", "ubiquitous"]);
    assert!(!answer.ended_well);
    assert!(!answer.errors.trim().is_empty());
    assert_eq!(computer.calls("espeak-ng aloud"), [""; 0]);
    assert_eq!(computer.calls("mouse"), [""; 0]);
}

#[test]
fn piper_from_pip_is_recognised_and_speaks_the_languages_it_has_a_voice_for() {
    if !Path::new("/usr/bin/python3").exists() {
        eprintln!("Skipped: there is no /usr/bin/python3 for Piper's start script.");
        return;
    }
    let computer = Computer::that_speaks();
    computer.program("piper-tts", SPEECH_PIPER);
    let module = computer.path("home/.local/bin/piper_tts");
    fs::create_dir(&module).unwrap();
    fs::write(module.join("__init__.py"), "").unwrap();
    fs::write(module.join("__main__.py"), PIPER_MODULE).unwrap();
    // A voice as the project's page offers it: the model and its description.
    let voices = computer.path("data/piper-voices");
    fs::create_dir(&voices).unwrap();
    fs::write(voices.join("en_GB-alba-medium.onnx"), "no real model").unwrap();
    let description = json!({
        "audio": {"sample_rate": SAMPLE_RATE, "quality": "medium"},
        "espeak": {"voice": "en-gb-x-rp"},
        "inference": {"noise_scale": 0.667, "length_scale": 1, "noise_w": 0.8},
        "num_speakers": 1, "speaker_id_map": {}, "piper_version": "1.0.0",
        "language": {"code": "en_GB", "family": "en", "region": "GB",
            "name_native": "English", "name_english": "English", "country_english": "Great Britain"},
        "dataset": "alba",
    });
    let file = voices.join("en_GB-alba-medium.onnx.json");
    fs::write(file, description.to_string()).unwrap();

    let output = computer.pronounce(&["thorough"]);
    // The natural voice speaks; the transcription still comes from espeak-ng.
    assert!(output.contains("ˈθʌɹə"), "{output}");
    computer.pronounce(&["--slow", "thorough"]);
    let calls = computer.calls("piper sound en_GB-alba-medium.onnx");
    assert_eq!(calls.len(), 2, "{}", computer.log());
    let scale = |call: &str| -> f64 { call.split(' ').nth(3).unwrap().parse().unwrap() };
    let share = scale(&calls[0]) / scale(&calls[1]);
    assert!((0.65..0.75).contains(&share), "{calls:?}");
    assert_eq!(computer.calls("espeak-ng sound"), [""; 0]);
    // No Piper voice for German here.
    computer.pronounce(&["Straße", "de"]);
    assert_eq!(computer.calls("espeak-ng sound").len(), 1);
    assert_eq!(computer.played().len(), 3);
    assert_eq!(computer.calls("piper aloud"), [""; 0]);
}

#[test]
fn doctor_reports_programs_and_the_connection_without_a_key() {
    let computer = Computer::that_speaks();
    // A server that would notice being asked.
    let server = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    server.set_nonblocking(true).unwrap();
    let address = server.local_addr().unwrap();
    let settings = computer.path("config/ranslator");
    let lines = format!(
        "STUDY_VOCAB_URL=http://{address}/api/vocab/sync\nSTUDY_VOCAB_TOKEN=study_fixture-key\n"
    );
    for (name, text) in [
        ("vocabulary-key", lines.as_str()),
        ("speech-key", "fixture-key"),
    ] {
        fs::write(settings.join(name), text).unwrap();
        let private = fs::Permissions::from_mode(0o600);
        fs::set_permissions(settings.join(name), private).unwrap();
    }
    let answer = computer.run(&["--doctor"]);
    assert!(answer.ended_well, "{}", answer.errors);
    assert!(!answer.output.contains("fixture-key"));
    assert!(!answer.errors.contains("fixture-key"));
    assert!(server.accept().is_err(), "--doctor asked the server");
    let doctor: Value = serde_json::from_str(&answer.output).unwrap();
    let pronunciation = &doctor["pronunciation"];
    assert_eq!(pronunciation["available"], true, "{pronunciation}");
    assert_eq!(pronunciation["active"], "espeak-ng");
    let player = pronunciation["player"].as_str().unwrap();
    assert!(PLAYERS.iter().any(|name| player.contains(name)), "{player}");
    if cfg!(ranslator_ultimate) {
        assert_eq!(doctor["vocabulary"]["edition"], "ultimate");
        assert_eq!(doctor["vocabulary"]["connected"], true);
    } else {
        assert_eq!(doctor["vocabulary"]["edition"], "standard");
        assert_eq!(doctor["vocabulary"]["connected"], false);
    }
    assert_eq!(doctor["vocabulary"]["words"], 0);
    // Looking does not leave anything behind, and says nothing aloud.
    assert_eq!(
        fs::read_dir(computer.path("data/ranslator"))
            .unwrap()
            .count(),
        0
    );
    assert_eq!(computer.calls("espeak-ng aloud"), [""; 0]);
    assert_eq!(computer.played().len(), 0);
}

/// The interface is needed to look a word up: the running instance opens its popup or uses the
/// open translator, and asks the translation service, which this test plays.
#[cfg(all(target_os = "linux", not(core_only)))]
#[test]
fn a_word_to_look_up_goes_to_the_running_instance() {
    use std::{
        io::{BufRead, BufReader, Read, Write},
        net::TcpListener,
        sync::{Arc, Mutex},
    };
    let computer = Computer::that_speaks();
    let service = TcpListener::bind("127.0.0.1:0").unwrap();
    let endpoint = format!("http://{}", service.local_addr().unwrap());
    let asked: Arc<Mutex<Vec<String>>> = Arc::default();
    let questions = asked.clone();
    std::thread::spawn(move || {
        for stream in service.incoming().flatten() {
            let mut input = BufReader::new(&stream);
            let (mut line, mut length) = (String::new(), 0);
            while input.read_line(&mut line).is_ok_and(|read| read > 2) {
                let lower = line.to_lowercase();
                if let Some(value) = lower.strip_prefix("content-length:") {
                    length = value.trim().parse().unwrap();
                }
                line.clear();
            }
            let mut body = vec![0; length];
            input.read_exact(&mut body).unwrap();
            let question: Value = serde_json::from_slice(&body).unwrap();
            let text = question["q"].as_str().unwrap().to_owned();
            questions.lock().unwrap().push(text);
            let answer = json!({"translatedText": "ein Wort"}).to_string();
            let _ = write!(
                &stream,
                "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{answer}",
                answer.len()
            );
        }
    });
    computer.configure(json!({"provider": "libretranslate", "endpoint": endpoint}));
    let wait = |what: &str, test: &dyn Fn() -> bool| {
        let deadline = Instant::now() + Duration::from_secs(30);
        while !test() {
            let errors = fs::read_to_string(computer.path("instance.log")).unwrap();
            assert!(Instant::now() < deadline, "In vain: {what}\n{errors}");
            std::thread::sleep(Duration::from_millis(50));
        }
    };
    let mut instance = computer
        .command(&["--background"])
        .stdout(Stdio::null())
        .stderr(fs::File::create(computer.path("instance.log")).unwrap())
        .spawn()
        .unwrap();
    let socket = computer.path("runtime/ranslator.socket");
    wait("the instance runs", &|| socket.exists());
    // Two words are one phrase.
    for (arguments, text) in [
        (vec!["thorough"], "thorough"),
        (vec!["take", "off"], "take off"),
    ] {
        let answer = computer.run(&[&["--look-up"], &arguments[..]].concat());
        assert!(answer.ended_well, "{}", answer.errors);
        wait(text, &|| asked.lock().unwrap().iter().any(|q| q == text));
    }
    assert!(computer.run(&["--quit"]).ended_well);
    wait("the instance ends", &|| !socket.exists());
    assert!(instance.wait().unwrap().success());
}
