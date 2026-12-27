//! Playing: one sound at a time, and nothing left running afterwards.
use super::{
    Failure, MAX_SPOKEN_CHARS, Options, Reason,
    engines::{self, Installed, Player, Speaker},
    speech::{self, Cache, Clip, MAX_WORD, Order},
    voices,
};
use crate::{host, modes::Emitter, process::Cancellation};
use anyhow::anyhow;
use serde_json::{Value, json};
use std::{
    path::Path,
    process::Command,
    sync::{Arc, Condvar, Mutex, atomic::Ordering, mpsc},
    thread,
    time::Duration,
};

/// How much longer than its sound a player may run before it counts as stuck.
const PLAYER_GRACE: Duration = Duration::from_secs(10);
/// speech-dispatcher speaks a whole text in one go.
const DISPATCHER_TIMEOUT: Duration = Duration::from_secs(15 * 60);
/// The longest wait at the end of the program for a player to be gone.
const STOP_WAIT: Duration = Duration::from_secs(2);

/// What to say, as the interface or the command line asked for it.
pub struct Speech {
    pub options: Options,
    pub text: String,
    /// As given: may be empty or `auto`.
    pub language: String,
    /// The person's languages, for a text without a named one.
    pub own: Vec<String>,
    pub slow: bool,
}

/// One text being spoken, from the first request to the end of its last player.
#[derive(Default)]
struct Turn {
    cancel: Cancellation,
    over: Mutex<bool>,
    changed: Condvar,
}
impl Turn {
    fn cancel(&self) {
        self.cancel.store(true, Ordering::Relaxed);
    }
    fn is_cancelled(&self) -> bool {
        self.cancel.load(Ordering::Relaxed)
    }
    /// Waits until its last player is gone.
    fn wait(&self) {
        let over = self.over.lock().unwrap_or_else(|e| e.into_inner());
        drop(self.changed.wait_while(over, |over| !*over));
    }
    fn wait_at_most(&self, longest: Duration) {
        let over = self.over.lock().unwrap_or_else(|e| e.into_inner());
        drop(
            self.changed
                .wait_timeout_while(over, longest, |over| !*over),
        );
    }
}
/// Ends a turn in every case, also when its thread panics.
struct End(Arc<Turn>);
impl Drop for End {
    fn drop(&mut self) {
        *self.0.over.lock().unwrap_or_else(|e| e.into_inner()) = true;
        self.0.changed.notify_all();
    }
}

static CURRENT: Mutex<Option<Arc<Turn>>> = Mutex::new(None);

/// Stops what is playing, without waiting for it.
pub fn cancel() {
    if let Some(turn) = &*CURRENT.lock().unwrap_or_else(|e| e.into_inner()) {
        turn.cancel();
    }
}

/// Stops what is playing and waits until its player is gone: the program ends now.
pub fn stop() {
    let turn = CURRENT.lock().unwrap_or_else(|e| e.into_inner()).take();
    if let Some(turn) = turn {
        turn.cancel();
        turn.wait_at_most(STOP_WAIT);
    }
}

/// Speaks in a thread of its own and stops what was playing before. The last message about the
/// old sound goes out before the first about the new one, so the interface can tell them apart
/// even when both belong to the same button.
pub fn speak(speech: Speech, id: Value, emit: Emitter) {
    let turn = Arc::new(Turn::default());
    let before = CURRENT
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .replace(turn.clone());
    if let Some(before) = &before {
        before.cancel();
    }
    thread::spawn(move || {
        let _end = End(turn.clone());
        if let Some(before) = before {
            before.wait();
        }
        let phase = |phase: &str| {
            emit(json!({
                "type": "pronounce_playing", "id": id, "slow": speech.slow, "phase": phase,
            }));
        };
        phase("loading");
        match say(&speech, &turn.cancel, &|| phase("playing")) {
            _ if turn.is_cancelled() => phase("stopped"),
            Ok(()) => phase("finished"),
            Err(Failure::Stopped) => phase("stopped"),
            Err(Failure::Because(reason, error)) => emit(json!({
                "type": "pronounce_error", "id": id, "reason": reason.id(),
                "text": error.to_string(),
            })),
        }
    });
}

/// Speaks and returns when everything was heard. `playing` is called when the first sound
/// starts. In Automatic mode, a voice that fails before playback starts falls back to the next
/// local engine.
pub fn say(speech: &Speech, cancel: &Cancellation, playing: &dyn Fn()) -> Result<(), Failure> {
    let options = &speech.options;
    let installed = engines::installed(options);
    let text = speech.text.trim();
    let own: Vec<&str> = speech.own.iter().map(String::as_str).collect();
    let language = voices::language_of(text, &speech.language, &own, options.english);
    let speakers = installed.speakers(options, text, &language)?;
    let mut first_error = None;
    for speaker in &speakers {
        let started = std::cell::Cell::new(false);
        let notify = || {
            started.set(true);
            playing();
        };
        match say_with(speech, &installed, text, speaker, cancel, &notify) {
            Ok(()) => return Ok(()),
            Err(Failure::Stopped) => return Err(Failure::Stopped),
            Err(error) => {
                if started.get() {
                    return Err(error);
                }
                if first_error.is_none() {
                    first_error = Some(error);
                }
            }
        }
    }
    Err(first_error.unwrap_or_else(|| Reason::NoEngine.into()))
}

fn say_with(
    speech: &Speech,
    installed: &Installed,
    text: &str,
    speaker: &Speaker,
    cancel: &Cancellation,
    playing: &dyn Fn(),
) -> Result<(), Failure> {
    if let Speaker::Dispatcher { program, language } = speaker {
        let text: String = text.chars().take(MAX_SPOKEN_CHARS).collect();
        playing();
        return dispatch(program, language, &text, speech, cancel);
    }
    let order = Order {
        options: &speech.options,
        speaker,
        slow: speech.slow,
    };
    let workspace = host::workspace().map_err(|error| Failure::Because(Reason::Failed, error))?;
    if text.chars().count() <= MAX_WORD {
        let text = text.split_whitespace().collect::<Vec<_>>().join(" ");
        let clip = order.word(&text, Cache::standard().as_ref(), workspace.path(), cancel)?;
        playing();
        return play(&installed.players, &clip, cancel);
    }
    say_pieces(&order, text, installed, workspace.path(), cancel, playing)
}

/// Speaks a longer text sentence by sentence. While one is heard the next is made, so there is
/// no gap between them.
fn say_pieces(
    order: &Order,
    text: &str,
    installed: &Installed,
    workspace: &Path,
    cancel: &Cancellation,
    playing: &dyn Fn(),
) -> Result<(), Failure> {
    let pieces = speech::pieces(text, MAX_SPOKEN_CHARS);
    // Ends the thread below also when a player failed, which is no cancellation.
    let abandoned = Cancellation::default();
    thread::scope(|scope| {
        let (sender, receiver) = mpsc::sync_channel::<Result<Clip, Failure>>(1);
        let (pieces, maker_abandoned) = (&pieces, &abandoned);
        scope.spawn(move || {
            for (number, piece) in pieces.iter().enumerate() {
                if maker_abandoned.load(Ordering::Relaxed) {
                    return;
                }
                let clip = order.piece(number, piece, workspace, cancel);
                let failed = clip.is_err();
                if sender.send(clip).is_err() || failed {
                    return;
                }
            }
        });
        let mut heard = false;
        let mut result = Ok(());
        for clip in receiver {
            result = clip.and_then(|clip| {
                if !std::mem::replace(&mut heard, true) {
                    playing();
                }
                let result = play(&installed.players, &clip, cancel);
                let _ = std::fs::remove_file(&clip.path);
                result
            });
            if result.is_err() {
                break;
            }
        }
        abandoned.store(true, Ordering::Relaxed);
        result
    })
}

/// Plays a file to its end. A player that fails leaves it to the next one: `pw-play` may be
/// installed where PulseAudio plays the sound.
fn play(players: &[Player], clip: &Clip, cancel: &Cancellation) -> Result<(), Failure> {
    let longest = Duration::from_secs_f64(clip.seconds) + PLAYER_GRACE;
    for player in players {
        let played = host::run(&mut player.command(&clip.path), vec![], longest, cancel);
        if cancel.load(Ordering::Relaxed) {
            return Err(Failure::Stopped);
        }
        if played.is_ok() {
            return Ok(());
        }
    }
    Err(Failure::Because(
        Reason::Failed,
        anyhow!("The sound could not be played. Check the sound output of this computer."),
    ))
}

/// speech-dispatcher makes the sound and plays it. Stopping its client does not stop the
/// speech, so that takes a command of its own.
fn dispatch(
    program: &Path,
    language: &str,
    text: &str,
    speech: &Speech,
    cancel: &Cancellation,
) -> Result<(), Failure> {
    let mut command = Command::new(program);
    // Its modules know languages, few of them regions.
    command.args(["--wait", "--language", voices::base(language)]);
    if speech.slow {
        // From -100 (about half the speed) to 0 (normal).
        let rate = ((speech.options.slow - 1.0) * 200.0).round();
        command.args(["--rate", &rate.to_string()]);
    }
    command.args(["--", text]);
    let spoken = host::run(&mut command, vec![], DISPATCHER_TIMEOUT, cancel);
    if cancel.load(Ordering::Relaxed) {
        let mut command = Command::new(program);
        command.arg("--cancel");
        let _ = host::run(
            &mut command,
            vec![],
            Duration::from_secs(4),
            &Default::default(),
        );
        return Err(Failure::Stopped);
    }
    spoken.map(drop).map_err(|_| {
        Failure::Because(
            Reason::Failed,
            anyhow!("speech-dispatcher could not speak. Try spd-say in a terminal."),
        )
    })
}
