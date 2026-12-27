//! Pronunciation through the entry points the application uses. Scripts stand in for every program
//! that speaks, plays or understands speech, and the speech server is one on this computer: no
//! sound is played, no microphone is opened, and no text leaves the machine.
//!
//! This file holds a single test, because it points HOME, PATH and the XDG folders at a temporary
//! folder for the whole process.
#![cfg(unix)]
use ranslator::{
    config::Config,
    host,
    modes::{Context, Emitter, dictate},
    pronounce::{self, Engine, Options},
};
use serde_json::{Value, json};
use std::{
    fs,
    io::{Read, Write},
    net::TcpListener,
    os::unix::fs::PermissionsExt,
    path::{Path, PathBuf},
    sync::{Arc, Mutex},
    thread,
    time::{Duration, Instant},
};

/// Every program this test replaces. All players are among them, so that a real one is never
/// started, whatever is installed.
const PROGRAMS: [&str; 10] = [
    "espeak-ng",
    "piper-tts",
    "piper",
    "spd-say",
    "pw-play",
    "paplay",
    "aplay",
    "ffplay",
    "mpv",
    "afplay",
];
const PLAYERS: [&str; 6] = ["pw-play", "paplay", "aplay", "ffplay", "mpv", "afplay"];

/// Speaks nothing: writes the sound the test prepared, and notes voice, speed and text.
const ESPEAK: &str = r#"
case "$1" in --voices) exec /bin/cat "$STAGE/voices" ;; esac
ipa=
while [ $# -gt 0 ]; do
    case "$1" in
        --ipa) ipa=1 ;;
        -v) voice=$2; shift ;;
        -s) speed=$2; shift ;;
        -w) file=$2; shift ;;
    esac
    shift
done
text=$(/bin/cat)
if [ -n "$ipa" ]; then
    printf '%s\n' "$voice $text" >> "$STAGE/log/transcribed"
    exec /bin/cat "$STAGE/ipa/$voice $text"
fi
printf '%s\n' "$voice $speed $text" >> "$STAGE/log/espeak-ng"
/bin/cat "$STAGE/sound.wav" > "$file"
"#;
const PIPER: &str = r#"
# piper-tts
printf '%s\n' "$*" >> "$STAGE/log/piper-tts"
while [ $# -gt 0 ]; do
    case "$1" in --output_file) file=$2; shift ;; esac
    shift
done
/bin/cat >> "$STAGE/log/piper-text"
/bin/cat "$STAGE/sound.wav" > "$file"
"#;
/// The settings program for gaming mice, which has the name of the speech program.
const MOUSE: &str = r#"
# from gi.repository import Gtk
printf 'started\n' >> "$STAGE/log/mouse"
"#;
/// Plays nothing: keeps what it was given, and "plays" for as long as `$STAGE/long` exists.
const PLAYER: &str = r#"
name=${0##*/}
for file; do :; done
printf '%s\n' "$name $file" >> "$STAGE/log/players"
[ ! -f "$STAGE/broken-$name" ] || exit 1
/bin/cat "$file" > "$STAGE/played.wav"
if [ -f "$STAGE/long" ]; then
    printf '%s\n' "$$" > "$STAGE/player"
    exec /bin/sleep 30
fi
"#;
const DISPATCHER: &str = r#"
printf '%s\n' "$*" >> "$STAGE/log/spd-say"
case "$1" in --cancel) exit ;; esac
if [ -f "$STAGE/long" ]; then
    printf '%s\n' "$$" > "$STAGE/player"
    exec /bin/sleep 30
fi
"#;
/// Understands what the test wrote down.
const RECOGNISER: &str = r#"
printf '%s\n' "$*" >> "$STAGE/log/recogniser"
if [ -f "$STAGE/long" ]; then
    printf '%s\n' "$$" > "$STAGE/player"
    exec /bin/sleep 30
fi
/bin/cat "$STAGE/heard"
"#;

const RATE: u32 = 16_000;

fn wav(samples: &[i16]) -> Vec<u8> {
    let bytes = samples.len() as u32 * 2;
    let mut wav = b"RIFF".to_vec();
    wav.extend((36 + bytes).to_le_bytes());
    wav.extend(b"WAVEfmt ");
    wav.extend(16u32.to_le_bytes());
    wav.extend([1u16, 1].map(u16::to_le_bytes).concat());
    wav.extend([RATE, RATE * 2].map(u32::to_le_bytes).concat());
    wav.extend([2u16, 16].map(u16::to_le_bytes).concat());
    wav.extend(b"data");
    wav.extend(bytes.to_le_bytes());
    wav.extend(samples.iter().flat_map(|sample| sample.to_le_bytes()));
    wav
}
fn tone(milliseconds: u32) -> Vec<i16> {
    (0..RATE * milliseconds / 1000)
        .map(|at| {
            let angle = std::f64::consts::TAU * 220.0 * f64::from(at) / f64::from(RATE);
            (angle.sin() * 10_000.0) as i16
        })
        .collect()
}
fn samples(wav: &[u8]) -> Vec<i16> {
    wav[44..]
        .chunks_exact(2)
        .map(|sample| i16::from_le_bytes([sample[0], sample[1]]))
        .collect()
}

struct Stage {
    folder: tempfile::TempDir,
    messages: Arc<Mutex<Vec<Value>>>,
}

impl Stage {
    fn new() -> Self {
        let folder = tempfile::tempdir().unwrap();
        let path = |name: &str| folder.path().join(name);
        let environment = [
            ("STAGE", ""),
            ("HOME", "home"),
            // The first folder a program is looked for in, so that these come before any other.
            ("PATH", "home/.local/bin"),
            ("XDG_CACHE_HOME", "cache"),
            ("XDG_CONFIG_HOME", "config"),
            ("XDG_DATA_HOME", "data"),
            ("RANSLATOR_CONFIG", "config/config.json"),
        ];
        // SAFETY: this test binary runs one test, so no other thread reads the environment.
        unsafe {
            for (name, value) in environment {
                std::env::set_var(name, path(value));
            }
            for name in ["RANSLATOR_SPEECH_KEY", "APPDIR", "RANSLATOR_BUNDLE"] {
                std::env::remove_var(name);
            }
        }
        for name in ["home/.local/bin", "config", "data", "ipa"] {
            fs::create_dir_all(path(name)).unwrap();
        }
        fs::write(
            path("voices"),
            "Pty Language       Age/Gender VoiceName          File        Other Languages\n\
             \x205  de              --/M      German             gmw/de\n\
             \x202  en-gb           --/M      English_(Britain)  gmw/en      (en 2)\n\
             \x205  en-us           --/M      English_(America)  gmw/en-US   (en 3)\n\
             \x205  uk              --/M      Ukrainian          zle/uk\n",
        )
        .unwrap();
        // As espeak-ng writes with ipa::ARGUMENTS, which put U+200C between two sounds.
        for (word, ipa) in [
            ("en-gb ubiquitous", "j_uː_b_ˈɪ_k_w_ɪ_t_ə_s"),
            ("en-gb water", "w_ˈɔː_t_ə"),
            ("en-gb what a", "w_ɒ_t ɐ"),
            ("en-gb ten", "t_ˈɛ_n"),
            ("en-gb 10", "t_ˈɛ_n"),
            ("en-gb ship", "ʃ_ˈɪ_p"),
            ("en-gb sheep", "ʃ_ˈiː_p"),
            ("en-gb elephant", "ˈɛ_l_ɪ_f_ə_n_t"),
            ("en-us water", "w_ˈɔː_ɾ_ɚ"),
            ("uk вода", "β_ˈo_d_a"),
            ("uk рука", "r_ˈu_k_a"),
        ] {
            let ipa = ipa.replace('_', "\u{200C}");
            fs::write(path("ipa").join(word), format!("{ipa}\n")).unwrap();
        }
        Self {
            folder,
            messages: Arc::default(),
        }
    }

    fn path(&self, name: &str) -> PathBuf {
        self.folder.path().join(name)
    }

    fn install(&self, name: &str, script: &str) {
        let program = self.path("home/.local/bin").join(name);
        fs::write(&program, format!("#!/bin/sh\n{script}")).unwrap();
        fs::set_permissions(&program, fs::Permissions::from_mode(0o755)).unwrap();
    }
    fn uninstall(&self, name: &str) {
        let _ = fs::remove_file(self.path("home/.local/bin").join(name));
    }

    /// A computer with espeak-ng, all players and the mouse program, on which nothing was spoken
    /// yet.
    fn reset(&self) {
        for name in [
            "cache",
            "log",
            "voices-of-piper",
            "home/.local/opt",
            "data/piper",
        ] {
            let _ = fs::remove_dir_all(self.path(name));
        }
        fs::create_dir(self.path("log")).unwrap();
        for flag in ["long", "player", "played.wav", "config/speech-key"] {
            let _ = fs::remove_file(self.path(flag));
        }
        for player in PLAYERS {
            let _ = fs::remove_file(self.path(&format!("broken-{player}")));
            self.install(player, PLAYER);
        }
        self.install("espeak-ng", ESPEAK);
        self.install("piper", MOUSE);
        self.uninstall("piper-tts");
        self.uninstall("spd-say");
        fs::write(self.path("sound.wav"), wav(&tone(500))).unwrap();
        self.look_again(&Config::default());
        self.messages.lock().unwrap().clear();
    }

    /// Makes the core look for the programs again, and answers what it found. Fails when it
    /// would use a program that is not a script of this test.
    fn look_again(&self, config: &Config) -> Value {
        for program in host::find_programs(&PROGRAMS)
            .unwrap()
            .into_iter()
            .flatten()
        {
            assert!(
                program.starts_with(self.folder.path()),
                "a real program would be used: {program:?}"
            );
        }
        let before = self.of_type("pronounce_engines").len();
        self.send(config, json!({"type": "pronounce_engines"}));
        self.wait_for("the programs", || {
            self.of_type("pronounce_engines").get(before).cloned()
        })
    }

    fn emitter(&self) -> Emitter {
        let messages = self.messages.clone();
        Arc::new(move |message| messages.lock().unwrap().push(message))
    }
    fn send(&self, config: &Config, message: Value) {
        let context = Context {
            config,
            resolved: config,
            emit: self.emitter(),
        };
        pronounce::handle(&context, &message);
    }

    fn all(&self) -> Vec<Value> {
        self.messages.lock().unwrap().clone()
    }
    fn of_type(&self, kind: &str) -> Vec<Value> {
        let mut messages = self.all();
        messages.retain(|message| message["type"] == kind);
        messages
    }
    fn wait_for<T>(&self, what: &str, mut ready: impl FnMut() -> Option<T>) -> T {
        let start = Instant::now();
        loop {
            if let Some(ready) = ready() {
                return ready;
            }
            assert!(
                start.elapsed() < Duration::from_secs(20),
                "{what} did not come; there were {:#?}",
                self.all()
            );
            thread::sleep(Duration::from_millis(5));
        }
    }
    /// The answer to the question `id`.
    fn answer(&self, id: u64) -> Value {
        self.wait_for("an answer", || {
            self.all().into_iter().find(|message| message["id"] == id)
        })
    }

    fn describe(&self, config: &Config, id: u64, text: &str, language: &str) -> Value {
        let message =
            json!({"type": "pronounce_describe", "id": id, "text": text, "language": language});
        self.send(config, message);
        self.answer(id)
    }
    fn speak(&self, config: &Config, id: u64, text: &str, language: &str, slow: bool) {
        self.send(
            config,
            json!({
                "type": "pronounce_speak", "id": id, "text": text, "language": language,
                "slow": slow,
            }),
        );
    }
    /// The phases of the sound `id` until its last one; an error is `error: ` and its text.
    fn phases(&self, id: u64) -> Vec<String> {
        let phases = || {
            let mut phases: Vec<String> = Vec::new();
            for message in self.all() {
                if message["id"] != id {
                    continue;
                }
                match message["type"].as_str().unwrap() {
                    "pronounce_playing" => phases.push(message["phase"].as_str().unwrap().into()),
                    "pronounce_error" => {
                        phases.push(format!("error: {}", message["text"].as_str().unwrap()));
                    }
                    _ => (),
                }
            }
            phases
        };
        let is_last = |phase: &String| !matches!(phase.as_str(), "loading" | "playing");
        self.wait_for("the last phase", || {
            phases().iter().any(is_last).then_some(())
        });
        let phases = phases();
        assert_eq!(
            phases.iter().filter(|p| is_last(p)).count(),
            1,
            "{phases:?}"
        );
        phases
    }

    fn log(&self, name: &str) -> Vec<String> {
        fs::read_to_string(self.path("log").join(name))
            .unwrap_or_default()
            .lines()
            .map(str::to_owned)
            .collect()
    }
    fn flag(&self, name: &str) {
        fs::write(self.path(name), "").unwrap();
    }
    /// The process that plays or listens now.
    fn running(&self) -> i32 {
        let process = self.wait_for("a running program", || {
            let process = fs::read_to_string(self.path("player")).ok()?;
            process.trim().parse().ok()
        });
        assert!(is_running(process));
        let _ = fs::remove_file(self.path("player"));
        process
    }
    fn kept(&self) -> Vec<PathBuf> {
        let Ok(files) = fs::read_dir(self.path("cache/ranslator/speech")) else {
            return vec![];
        };
        files.map(|file| file.unwrap().path()).collect()
    }
    fn played(&self) -> Vec<i16> {
        samples(&fs::read(self.path("played.wav")).unwrap())
    }
    fn recording(&self, samples: &[i16]) -> PathBuf {
        let path = self.path("word-1.wav");
        fs::write(&path, wav(samples)).unwrap();
        path
    }
}

fn is_running(process: i32) -> bool {
    // SAFETY: signal 0 only asks whether the process exists.
    unsafe { libc::kill(process, 0) == 0 }
}

fn with(change: impl FnOnce(&mut Options)) -> Config {
    let mut config = Config::default();
    change(&mut config.pronunciation);
    config
}

/// A name for the output, and what is tried.
type Scenario = (&'static str, fn(&Stage));

#[test]
fn words_are_transcribed_spoken_and_checked() {
    let stage = Stage::new();
    let scenarios: [Scenario; 14] = [
        ("transcriptions", transcriptions),
        ("a word is made once", a_word_is_made_once),
        ("one sound at a time", one_sound_at_a_time),
        ("the next player", the_next_player),
        ("a long text", a_long_text),
        ("without a program", without_a_program),
        ("Piper", piper),
        (
            "Piper opt install and curated catalog",
            piper_opt_and_catalog,
        ),
        ("settings are tried", settings_are_tried),
        ("the speech server", the_speech_server),
        ("answers that are no speech", answers_that_are_no_speech),
        ("the check", the_check),
        ("the check without a result", the_check_without_a_result),
        ("the command line", the_command_line),
    ];
    for (name, scenario) in scenarios {
        // Printed when the test fails.
        println!("{name}");
        stage.reset();
        scenario(&stage);
        assert_eq!(stage.log("mouse"), [""; 0], "the mouse program was started");
    }
    pronounce::stop();
}

fn transcriptions(stage: &Stage) {
    let config = Config::default();
    let answer = stage.describe(&config, 1, " ubiquitous ", "en");
    assert_eq!(answer["type"], "pronounce_described");
    assert_eq!(answer["ipa"], "juːˈbɪkwɪtəs");
    assert_eq!(answer["language"], "en-gb");
    assert_eq!(
        (&answer["speech"], &answer["reason"]),
        (&json!(true), &json!(""))
    );
    assert_eq!(answer["stress_uncertain"], false);
    // An accent for English without a region, and the region of a named one.
    let american = with(|options| options.english = pronounce::English::American);
    assert_eq!(stage.describe(&american, 2, "water", "")["ipa"], "ˈwɔːɾɚ");
    assert_eq!(
        stage.describe(&american, 3, "water", "en-GB")["ipa"],
        "ˈwɔːtə"
    );

    // espeak-ng would write a transcription with the wrong stress. The sound follows the same
    // rules, so the interface is told to warn.
    let transcribed = stage.log("transcribed").len();
    let answer = stage.describe(&config, 4, "вода", "uk");
    assert_eq!(
        (&answer["ipa"], &answer["speech"]),
        (&json!(""), &json!(true))
    );
    assert_eq!(answer["stress_uncertain"], true);
    assert_eq!(stage.log("transcribed").len(), transcribed);
    let server = with(|options| {
        options.engine = Engine::Server;
        options.server_url = "http://127.0.0.1:9/v1".into();
    });
    assert_eq!(
        stage.describe(&server, 5, "вода", "uk")["stress_uncertain"],
        false
    );

    // The same for words that are saved without a transcription.
    let options = Options::default();
    let transcribe = |text: &str, language: &str| pronounce::transcribe(&options, text, language);
    assert_eq!(
        transcribe("ubiquitous", "en").as_deref(),
        Some("juːˈbɪkwɪtəs")
    );
    assert_eq!(transcribe("вода", "uk"), None);
    assert_eq!(transcribe(&"water ".repeat(20), "en"), None);
}

fn a_word_is_made_once(stage: &Stage) {
    let config = Config::default();
    stage.speak(&config, 1, "water", "en", false);
    assert_eq!(stage.phases(1), ["loading", "playing", "finished"]);
    assert_eq!(stage.log("espeak-ng"), ["en-gb 175 water"]);
    let kept = stage.kept();
    assert_eq!(kept.len(), 1);
    assert_eq!(
        stage.log("players"),
        [format!("pw-play {}", kept[0].display())]
    );
    // Only for the owner, and the name does not tell the word.
    let mode = |path: &Path| fs::metadata(path).unwrap().permissions().mode() & 0o777;
    assert_eq!(mode(&kept[0]), 0o600);
    assert_eq!(mode(kept[0].parent().unwrap()), 0o700);
    assert!(!kept[0].display().to_string().contains("water"));
    // Silence comes first: an output that was asleep swallows the first consonant.
    let played = stage.played();
    let lead = RATE as usize * 12 / 100;
    assert!(played[..lead].iter().all(|sample| *sample == 0));
    assert_eq!(played[lead..][..tone(500).len()], tone(500));
    assert!(played.len() > lead + tone(500).len());

    stage.speak(&config, 2, "water", "en", false);
    assert_eq!(stage.phases(2), ["loading", "playing", "finished"]);
    stage.speak(&config, 3, "water", "en", true);
    assert_eq!(stage.phases(3), ["loading", "playing", "finished"]);
    // Slower by its own speed, so it stays clear.
    let slow = (175.0f64 * 0.7).round();
    assert_eq!(
        stage.log("espeak-ng"),
        ["en-gb 175 water".to_owned(), format!("en-gb {slow} water")]
    );
    assert_eq!(stage.kept().len(), 2);
    assert_eq!(stage.log("players").len(), 3);
}

fn one_sound_at_a_time(stage: &Stage) {
    let config = Config::default();
    stage.flag("long");
    stage.speak(&config, 1, "water", "en", false);
    let first = stage.running();
    stage.speak(&config, 2, "ten", "en", false);
    let second = stage.running();
    assert!(!is_running(first));
    assert_eq!(stage.phases(1), ["loading", "playing", "stopped"]);
    // The end of the old sound is told before the beginning of the new one.
    let order: Vec<_> = stage
        .of_type("pronounce_playing")
        .iter()
        .map(|message| (message["id"].as_u64(), message["phase"].clone()))
        .collect();
    let at = |id, phase: &str| {
        order
            .iter()
            .position(|step| *step == (Some(id), json!(phase)))
    };
    assert!(at(1, "stopped").unwrap() < at(2, "loading").unwrap());

    stage.send(&config, json!({"type": "pronounce_stop"}));
    assert_eq!(stage.phases(2), ["loading", "playing", "stopped"]);
    assert!(!is_running(second));
    // Nothing plays any more: another stop has nothing to say.
    stage.send(&config, json!({"type": "pronounce_stop"}));

    // Ranslator quits.
    stage.speak(&config, 3, "water", "en", false);
    let third = stage.running();
    pronounce::stop();
    assert!(!is_running(third));
    assert_eq!(stage.phases(3), ["loading", "playing", "stopped"]);

    // Pressed many times in a row: every sound has one end, and one is heard.
    fs::remove_file(stage.path("long")).unwrap();
    for id in 10..20 {
        stage.speak(&config, id, "water", "en", id % 2 == 0);
    }
    for id in 10..20 {
        stage.phases(id);
    }
    assert_eq!(stage.phases(19).last().unwrap(), "finished");
}

/// `pw-play` may be installed where PulseAudio plays the sound.
fn the_next_player(stage: &Stage) {
    let config = Config::default();
    stage.flag("broken-pw-play");
    stage.speak(&config, 1, "water", "en", false);
    assert_eq!(stage.phases(1), ["loading", "playing", "finished"]);
    let names = |log: Vec<String>| {
        log.iter()
            .map(|line| line.split(' ').next().unwrap().to_owned())
            .collect::<Vec<_>>()
    };
    assert_eq!(names(stage.log("players")), ["pw-play", "paplay"]);
    for player in PLAYERS {
        stage.flag(&format!("broken-{player}"));
    }
    stage.speak(&config, 2, "water", "en", false);
    let phases = stage.phases(2);
    assert!(phases[2].starts_with("error: The sound could not be played."));
    assert_eq!(names(stage.log("players"))[2..], PLAYERS);
}

fn a_long_text(stage: &Stage) {
    let config = Config::default();
    let text = "Plastic is ubiquitous in the sea. Nobody was surprised to hear it. \
        The council met again on Thursday.";
    stage.speak(&config, 1, text, "en", false);
    assert_eq!(stage.phases(1), ["loading", "playing", "finished"]);
    assert_eq!(
        stage.log("espeak-ng"),
        [
            "en-gb 175 Plastic is ubiquitous in the sea.",
            "en-gb 175 Nobody was surprised to hear it.",
            "en-gb 175 The council met again on Thursday.",
        ]
    );
    assert_eq!(stage.log("players").len(), 3);
    // Sentences are not kept.
    assert!(stage.kept().is_empty());

    stage.flag("long");
    stage.speak(&config, 2, text, "en", false);
    let player = stage.running();
    stage.send(&config, json!({"type": "pronounce_stop"}));
    assert_eq!(stage.phases(2), ["loading", "playing", "stopped"]);
    assert!(!is_running(player));
    assert_eq!(stage.log("players").len(), 4);
}

fn without_a_program(stage: &Stage) {
    let config = Config::default();
    let found = stage.look_again(&config);
    assert_eq!(
        (&found["available"], &found["active"]),
        (&json!(true), &json!("espeak-ng"))
    );
    assert_eq!(found["player"], "pw-play");
    assert_eq!(found["transcription"], true);

    // Without a player the sound cannot be heard, but the transcription is there.
    for player in PLAYERS {
        stage.uninstall(player);
    }
    let found = stage.look_again(&config);
    assert_eq!(
        (&found["available"], &found["player"]),
        (&json!(false), &json!(""))
    );
    let answer = stage.describe(&config, 1, "water", "en");
    assert_eq!(
        (&answer["ipa"], &answer["speech"]),
        (&json!("ˈwɔːtə"), &json!(false))
    );
    assert_eq!(answer["reason"], "no_player");
    stage.speak(&config, 2, "water", "en", false);
    assert!(
        stage
            .phases(2)
            .last()
            .unwrap()
            .contains("Install pw-play or paplay")
    );

    stage.uninstall("espeak-ng");
    let found = stage.look_again(&config);
    assert_eq!(
        (&found["available"], &found["active"]),
        (&json!(false), &json!(""))
    );
    assert_eq!(found["transcription"], false);
    let answer = stage.describe(&config, 3, "water", "en");
    assert_eq!(
        (&answer["ipa"], &answer["reason"]),
        (&json!(""), &json!("no_engine"))
    );
    stage.speak(&config, 4, "water", "en", false);
    assert_eq!(
        stage.phases(4),
        [
            "loading",
            "error: No program that speaks was found. Install espeak-ng."
        ]
    );
    assert_eq!(
        stage.of_type("pronounce_error").last().unwrap()["reason"],
        "no_engine"
    );

    // speech-dispatcher speaks and plays by itself, and is stopped by a command of its own.
    stage.install("spd-say", DISPATCHER);
    let found = stage.look_again(&config);
    assert_eq!(found["active"], "speech-dispatcher");
    stage.speak(&config, 5, "water", "en", false);
    assert_eq!(stage.phases(5), ["loading", "playing", "finished"]);
    stage.flag("long");
    stage.speak(&config, 6, "water", "en", true);
    let speaking = stage.running();
    stage.send(&config, json!({"type": "pronounce_stop"}));
    assert_eq!(stage.phases(6).last().unwrap(), "stopped");
    assert!(!is_running(speaking));
    assert_eq!(
        stage.log("spd-say"),
        [
            "--wait --language en -- water",
            "--wait --language en --rate -60 -- water",
            "--cancel",
        ]
    );
}

fn piper(stage: &Stage) {
    let voices = stage.path("voices-of-piper/en/en_GB/alba");
    fs::create_dir_all(&voices).unwrap();
    let model = voices.join("en_GB-alba-medium.onnx");
    fs::write(&model, "a model").unwrap();
    fs::write(
        voices.join("en_GB-alba-medium.onnx.json"),
        r#"{"audio": {"quality": "medium"}, "inference": {"length_scale": 1.25},
            "language": {"code": "en_GB"}}"#,
    )
    .unwrap();
    let config = with(|options| {
        options.piper_voices = stage.path("voices-of-piper").display().to_string();
    });
    // A voice without the program. The program called `piper` here is the one for mice.
    let found = stage.look_again(&config);
    let engine = |found: &Value, id: &str| {
        let engines = found["engines"].as_array().unwrap().clone();
        engines
            .into_iter()
            .find(|engine| engine["id"] == id)
            .unwrap()
    };
    assert_eq!(engine(&found, "piper")["ready"], false);
    assert_eq!(engine(&found, "piper")["voices"], json!(["en-gb"]));
    assert_eq!(found["active"], "espeak-ng");

    stage.install("piper-tts", PIPER);
    let found = stage.look_again(&config);
    assert_eq!(engine(&found, "piper")["ready"], true);
    assert_eq!(found["active"], "piper");
    stage.speak(&config, 1, "take  off", "en", false);
    assert_eq!(stage.phases(1), ["loading", "playing", "finished"]);
    stage.speak(&config, 2, "take off", "en", true);
    assert_eq!(stage.phases(2), ["loading", "playing", "finished"]);
    let calls = stage.log("piper-tts");
    assert_eq!(calls.len(), 2);
    // Slower than the voice speaks by itself.
    for (call, scale) in calls.iter().zip(["1.250", "1.786"]) {
        assert!(
            call.starts_with(&format!("--model {} --output_file ", model.display())),
            "{call}"
        );
        assert!(
            call.ends_with(&format!(" --length_scale {scale}")),
            "{call}"
        );
    }
    // As a sentence, which is what its voices know.
    assert_eq!(stage.log("piper-text"), ["take off.", "take off."]);
    // A language it has no voice for.
    stage.speak(&config, 3, "Wasser", "de", false);
    stage.phases(3);
    assert_eq!(stage.log("espeak-ng"), ["de 175 Wasser"]);
    let only_piper = Config {
        pronunciation: Options {
            engine: Engine::Piper,
            ..config.pronunciation.clone()
        },
        ..config.clone()
    };
    stage.speak(&only_piper, 4, "Wasser", "de", false);
    assert_eq!(
        stage.phases(4),
        ["loading", "error: There is no voice for this language."]
    );

    // If Piper fails before playback starts, Automatic falls back to espeak-ng, while explicit
    // Piper reports the failure.
    stage.install(
        "piper-tts",
        "# piper-tts\necho 'broken model' >&2\nexit 1\n",
    );
    stage.speak(&config, 5, "water", "en", false);
    assert_eq!(stage.phases(5), ["loading", "playing", "finished"]);
    assert_eq!(stage.log("espeak-ng").last().unwrap(), "en-gb 175 water");
    stage.speak(&only_piper, 6, "water", "en", false);
    assert!(
        stage
            .phases(6)
            .last()
            .unwrap()
            .starts_with("error: Piper could not speak this text.")
    );
}

fn settings_are_tried(stage: &Stage) {
    let config = Config::default();
    let attempt = |id: u64, options: Value| {
        stage.send(
            &config,
            json!({
                "type": "pronounce_speak", "id": id, "text": "water", "language": "en",
                "slow": true, "options": options,
            }),
        );
        stage.phases(id)
    };
    let phases = attempt(
        1,
        json!({"engine": "espeak-ng", "english": "american", "slow": 0.5}),
    );
    assert_eq!(phases, ["loading", "playing", "finished"]);
    let slow = (175.0f64 * 0.5).round();
    assert_eq!(stage.log("espeak-ng"), [format!("en-us {slow} water")]);
    assert_eq!(
        attempt(2, json!({"engine": "server"})),
        ["error: Enter the address of the speech server."]
    );
    assert_eq!(
        attempt(3, json!({"engine": "gramophone"})),
        ["error: These settings cannot be used."]
    );
}

/// A speech server that gives each request the next answer (status, headers, body), and keeps
/// what it was asked.
fn serve(answers: Vec<(u16, String, Vec<u8>)>) -> (String, Arc<Mutex<Vec<String>>>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = format!("http://{}/v1", listener.local_addr().unwrap());
    let asked = Arc::new(Mutex::new(Vec::new()));
    let kept = asked.clone();
    thread::spawn(move || {
        for (status, headers, body) in answers {
            let Ok((mut stream, _)) = listener.accept() else {
                return;
            };
            stream
                .set_read_timeout(Some(Duration::from_secs(5)))
                .unwrap();
            let mut request = Vec::new();
            let mut bytes = [0; 8192];
            loop {
                let length = stream.read(&mut bytes).unwrap_or(0);
                request.extend_from_slice(&bytes[..length]);
                let text = String::from_utf8_lossy(&request);
                let whole = text.split_once("\r\n\r\n").is_some_and(|(head, body)| {
                    let expected = head.to_lowercase().lines().find_map(|line| {
                        let length = line.strip_prefix("content-length:")?;
                        length.trim().parse::<usize>().ok()
                    });
                    body.len() >= expected.unwrap_or(0)
                });
                if length == 0 || whole {
                    break;
                }
            }
            kept.lock()
                .unwrap()
                .push(String::from_utf8_lossy(&request).into_owned());
            let _ = write!(
                stream,
                "HTTP/1.1 {status} Fixture\r\n{headers}Content-Length: {}\r\n\
                 Connection: close\r\n\r\n",
                body.len()
            );
            let _ = stream.write_all(&body);
        }
    });
    (address, asked)
}
fn asks(address: &str) -> Config {
    with(|options| {
        options.engine = Engine::Server;
        options.server_url = address.into();
        options.server_model = "kokoro".into();
        options.server_voice = "bf_emma".into();
    })
}

const KEY: &str = "synthetic-speech-key";

fn the_speech_server(stage: &Stage) {
    // Sent while it is spoken: the lengths in the header are not known yet.
    let mut streamed = wav(&tone(500));
    streamed[4..8].copy_from_slice(&u32::MAX.to_le_bytes());
    streamed[40..44].copy_from_slice(&u32::MAX.to_le_bytes());
    let (address, asked) = serve(vec![(200, "Content-Type: audio/wav\r\n".into(), streamed)]);
    let config = asks(&address);
    let file = stage.path("config/speech-key");
    stage.send(&config, json!({"type": "pronounce_key", "key": KEY}));
    stage.wait_for("the key", || {
        let answers = stage.of_type("pronounce_engines");
        answers
            .last()
            .filter(|answer| answer["key"] == true)
            .cloned()
    });
    assert_eq!(fs::read_to_string(&file).unwrap().trim(), KEY);
    assert_eq!(
        fs::metadata(&file).unwrap().permissions().mode() & 0o777,
        0o600
    );

    stage.speak(&config, 1, "ubiquitous", "en", false);
    assert_eq!(stage.phases(1), ["loading", "playing", "finished"]);
    let normal = stage.played();
    let silence = normal.len() - tone(500).len();
    assert_eq!(silence, RATE as usize * 20 / 100);
    // The slow version is made from it: the same word is not sent a second time.
    stage.speak(&config, 2, "ubiquitous", "en", true);
    assert_eq!(stage.phases(2), ["loading", "playing", "finished"]);
    let longer = stage.played().len() as f64 / normal.len() as f64;
    assert!((longer - 1.0 / 0.7).abs() < 0.02, "{longer}");
    stage.speak(&config, 3, "ubiquitous", "en", false);
    assert_eq!(stage.phases(3), ["loading", "playing", "finished"]);
    let asked = asked.lock().unwrap().clone();
    assert_eq!(asked.len(), 1);
    let (head, body) = asked[0].split_once("\r\n\r\n").unwrap();
    assert!(head.starts_with("POST /v1/audio/speech "), "{head}");
    assert!(
        head.to_lowercase()
            .contains(&format!("authorization: bearer {KEY}"))
    );
    assert_eq!(
        serde_json::from_str::<Value>(body).unwrap(),
        json!({
            "model": "kokoro", "voice": "bf_emma", "input": "ubiquitous", "response_format": "wav",
        })
    );
    // Nothing on this computer spoke.
    assert!(stage.log("espeak-ng").is_empty());

    stage.send(&config, json!({"type": "pronounce_key", "key": ""}));
    stage.wait_for("the key to go", || {
        let answers = stage.of_type("pronounce_engines");
        answers
            .last()
            .filter(|answer| answer["key"] == false)
            .cloned()
    });
    assert!(!file.exists());
    assert!(!format!("{:?}", stage.all()).contains(KEY));
    assert!(
        !pronounce::doctor(&config.pronunciation)
            .to_string()
            .contains(KEY)
    );
}

fn answers_that_are_no_speech(stage: &Stage) {
    fs::write(stage.path("config/speech-key"), KEY).unwrap();
    let (elsewhere, asked_elsewhere) = serve(vec![(200, String::new(), wav(&tone(100)))]);
    let redirect = format!("Location: {elsewhere}/audio/speech\r\n");
    let page = || b"<html>secretive is not a sound</html>".to_vec();
    let mut id = 0;
    for (status, headers, body, expected) in [
        (302, redirect.clone(), vec![], "points to another address"),
        (307, redirect, vec![], "points to another address"),
        (401, String::new(), page(), "refused the key"),
        (
            404,
            String::new(),
            page(),
            "offers no speech at this address",
        ),
        (422, String::new(), page(), "rejected the request"),
        (429, String::new(), page(), "reached its limit"),
        (500, String::new(), page(), "a problem of its own"),
        (200, String::new(), page(), "did not send a WAV sound"),
        (200, String::new(), wav(&[]), "sent an empty sound"),
    ] {
        // A failure that may pass is tried twice.
        let (address, _) = serve(vec![
            (status, headers.clone(), body.clone()),
            (status, headers, body),
        ]);
        let config = asks(&address);
        id += 1;
        stage.speak(&config, id, "secretive", "en", false);
        let phases = stage.phases(id);
        assert_eq!(phases[0], "loading");
        assert!(phases[1].contains(expected), "{status}: {phases:?}");
    }
    // Nobody listens there any more.
    let closed = TcpListener::bind("127.0.0.1:0").unwrap();
    let config = asks(&format!("http://{}/v1", closed.local_addr().unwrap()));
    drop(closed);
    id += 1;
    stage.speak(&config, id, "secretive", "en", false);
    assert!(stage.phases(id)[1].contains("cannot be reached"));

    // The key and the word stay with the address the person entered.
    assert!(asked_elsewhere.lock().unwrap().is_empty());
    // No message tells the word, the key or the address.
    let messages = format!("{:?}", stage.all());
    for secret in ["secretive", KEY, "127.0.0.1"] {
        assert!(!messages.contains(secret), "{messages}");
    }
    assert!(stage.kept().is_empty());
    assert!(stage.log("players").is_empty());
}

fn understands(stage: &Stage) -> Config {
    stage.install("understands", RECOGNISER);
    let mut config = Config::default();
    config.modes.dictate.engine = dictate::Engine::Custom;
    config.modes.dictate.custom_command = vec![
        stage
            .path("home/.local/bin/understands")
            .display()
            .to_string(),
        "{language}".into(),
        "{wav}".into(),
    ];
    config
}
fn check(stage: &Stage, config: &Config, id: u64, recording: &Path, text: &str, language: &str) {
    stage.send(
        config,
        json!({
            "type": "pronounce_check", "id": id, "path": recording, "text": text,
            "language": language,
        }),
    );
}

fn the_check(stage: &Stage) {
    let config = understands(stage);
    let mut id = 0;
    let mut say = |text: &str, language: &str, heard: &str| {
        id += 1;
        fs::write(stage.path("heard"), heard).unwrap();
        let recording = stage.recording(&tone(400));
        check(stage, &config, id, &recording, text, language);
        let answer = stage.answer(id);
        assert_eq!(answer["type"], "pronounce_checked", "{answer}");
        // Whatever comes of it, the recording is gone.
        assert!(!recording.exists());
        answer
    };
    let answer = say("ubiquitous", "en", " Ubiquitous.\n");
    assert_eq!(answer["verdict"], "match");
    assert_eq!(answer["heard"], "Ubiquitous.");
    assert_eq!(answer["ipa"], "juːˈbɪkwɪtəs");
    assert_eq!(
        answer["parts"],
        json!([{"text": "juːˈbɪkwɪtəs", "ok": true}])
    );
    // The recogniser gets the language of the word.
    assert!(stage.log("recogniser")[0].starts_with("en /"));
    // Other letters for the same sounds.
    assert_eq!(say("ten", "en", "10")["verdict"], "match");

    let answer = say("ship", "en", "sheep");
    assert_eq!(answer["verdict"], "close");
    assert_eq!(
        (&answer["ipa"], &answer["heard_ipa"]),
        (&json!("ˈʃɪp"), &json!("ˈʃiːp"))
    );
    assert_eq!(
        answer["parts"],
        json!([
            {"text": "ˈʃ", "ok": true}, {"text": "ɪ", "ok": false}, {"text": "p", "ok": true},
        ])
    );
    assert_eq!(say("ship", "en", "elephant")["verdict"], "different");

    // Where no transcription can be trusted, the sounds only decide the verdict.
    let answer = say("вода", "uk", "рука");
    assert_eq!(
        (&answer["verdict"], &answer["heard"]),
        (&json!("different"), &json!("рука"))
    );
    assert_eq!(
        (&answer["ipa"], &answer["heard_ipa"]),
        (&json!(""), &json!(""))
    );
    assert_eq!(answer["parts"], json!([]));
    assert_eq!(say("вода", "uk", "Вода")["verdict"], "match");
    // Only what was asked for is spoken: nothing.
    assert!(stage.log("players").is_empty());
}

fn the_check_without_a_result(stage: &Stage) {
    let config = understands(stage);
    fs::write(stage.path("heard"), "ten").unwrap();
    // Nobody spoke: the recogniser would invent something.
    let silence = stage.recording(&[0; 16_000]);
    check(stage, &config, 1, &silence, "ten", "en");
    assert_eq!(stage.answer(1)["verdict"], "unheard");
    assert!(stage.log("recogniser").is_empty());
    assert!(!silence.exists());
    // It understood nothing.
    fs::write(stage.path("heard"), " \n").unwrap();
    check(stage, &config, 2, &stage.recording(&tone(400)), "ten", "en");
    assert_eq!(stage.answer(2)["verdict"], "unheard");

    let reason = |id: u64| {
        let answer = stage.answer(id);
        assert_eq!(answer["type"], "pronounce_error", "{answer}");
        answer["reason"].as_str().unwrap().to_owned()
    };
    check(stage, &config, 3, &stage.path("missing.wav"), "ten", "en");
    assert_eq!(reason(3), "audio");
    let broken = stage.path("word-1.wav");
    fs::write(&broken, "no sound").unwrap();
    check(stage, &config, 4, &broken, "ten", "en");
    assert_eq!(reason(4), "audio");
    assert!(!broken.exists());
    let mut without = config.clone();
    without.modes.dictate.engine = dictate::Engine::Voxtype;
    let recording = stage.recording(&tone(400));
    check(stage, &without, 5, &recording, "ten", "en");
    assert_eq!(reason(5), "no_recognizer");
    assert!(!recording.exists());

    // The popup closed while it was still listening: no answer, and nothing is left.
    stage.flag("long");
    let recording = stage.recording(&tone(400));
    check(stage, &config, 6, &recording, "ten", "en");
    let listening = stage.running();
    stage.send(&config, json!({"type": "pronounce_stop"}));
    stage.wait_for("the recording to go", || {
        (!recording.exists()).then_some(())
    });
    assert!(!is_running(listening));
    fs::remove_file(stage.path("long")).unwrap();
    fs::write(stage.path("heard"), "ten").unwrap();
    check(stage, &config, 7, &stage.recording(&tone(400)), "ten", "en");
    assert_eq!(stage.answer(7)["verdict"], "match");
    assert!(stage.all().iter().all(|message| message["id"] != 6));
}

/// `ranslator --pronounce [--slow] WORD [LANG]`
fn the_command_line(stage: &Stage) {
    let options = Options::default();
    let run = |arguments: &[&str]| {
        let arguments: Vec<String> = arguments.iter().map(|text| (*text).to_owned()).collect();
        pronounce::command_line(&options, &arguments).map_err(|error| error.to_string())
    };
    assert_eq!(run(&["water"]), Ok(()));
    assert_eq!(run(&["--slow", "Wasser", "de"]), Ok(()));
    let slow = (175.0f64 * 0.7).round();
    assert_eq!(
        stage.log("espeak-ng"),
        ["en-gb 175 water".to_owned(), format!("de {slow} Wasser")]
    );
    assert_eq!(stage.log("players").len(), 2);
    assert!(run(&[]).unwrap_err().starts_with("Usage: "));
    assert!(run(&["a", "b", "c"]).unwrap_err().starts_with("Usage: "));
    stage.uninstall("espeak-ng");
    stage.look_again(&Config::default());
    assert_eq!(
        run(&["water"]).unwrap_err(),
        "No program that speaks was found. Install espeak-ng."
    );
}

fn piper_opt_and_catalog(stage: &Stage) {
    // Real piper-tts installed under ~/.local/opt/piper-tts/bin/piper-tts is discovered even when
    // PATH only contains the libratbag mouse GUI named `piper`.
    let opt_bin = stage.path("home/.local/opt/piper-tts/bin");
    fs::create_dir_all(&opt_bin).unwrap();
    let opt_piper = opt_bin.join("piper-tts");
    fs::write(&opt_piper, format!("#!/bin/sh\n{PIPER}")).unwrap();
    fs::set_permissions(&opt_piper, fs::Permissions::from_mode(0o755)).unwrap();

    // Voices inside XDG_DATA_HOME/piper/voices are discovered cleanly with metadata & catalog match.
    let voices_dir = stage.path("data/piper/voices");
    fs::create_dir_all(&voices_dir).unwrap();
    fs::write(voices_dir.join("en_US-lessac-high.onnx"), b"model").unwrap();
    fs::write(
        voices_dir.join("en_US-lessac-high.onnx.json"),
        r#"{"audio": {"quality": "high"}, "language": {"code": "en_US"}}"#,
    )
    .unwrap();

    let config = Config::default();
    let found = stage.look_again(&config);
    assert_eq!(found["active"], "piper");
    assert_eq!(found["piper_program"], opt_piper.display().to_string());
    assert_eq!(found["piper_folder"], voices_dir.display().to_string());
    let details = found["piper_voices"].as_array().unwrap();
    assert_eq!(details.len(), 1);
    assert_eq!(details[0]["name"], "en_US-lessac-high");
    assert_eq!(details[0]["speaker"], "Lessac");
    assert_eq!(details[0]["quality"], "high");
    assert_eq!(details[0]["language"], "en-us");
    let catalog = found["piper_catalog"].as_array().unwrap();
    assert!(catalog.len() >= 4);
    let lessac = catalog
        .iter()
        .find(|entry| entry["id"] == "en_US-lessac-high")
        .unwrap();
    assert_eq!(lessac["installed"], true);
    let cori = catalog
        .iter()
        .find(|entry| entry["id"] == "en_GB-cori-high")
        .unwrap();
    assert_eq!(cori["installed"], false);

    // Invalid voice downloads fail fast without network access.
    stage.send(
        &config,
        json!({
            "type": "pronounce_download_voice",
            "id": 91,
            "voice_id": "https://evil.example/voice.onnx",
        }),
    );
    let denied = stage.answer(91);
    assert_eq!(denied["type"], "pronounce_download_done");
    assert_eq!(denied["ok"], false);
    assert!(
        denied["error"]
            .as_str()
            .unwrap()
            .contains("Unknown Piper voice")
    );

    stage.send(
        &config,
        json!({
            "type": "pronounce_download_voice",
            "id": 92,
            "voice_id": "en_GB-cori-high",
            "folder": "relative/path",
        }),
    );
    let bad_folder = stage.answer(92);
    assert_eq!(bad_folder["type"], "pronounce_download_done");
    assert_eq!(bad_folder["ok"], false);
    assert!(bad_folder["error"].as_str().unwrap().contains("full path"));
}
