# Dictation (speech-to-text input)

Status: implemented as the optional `dictate` mode. This note records the decisions.

## Goal

Speak instead of typing in the translator and see the translation immediately, using a
speech-to-text engine that is already installed locally (for example Voxtype). Nothing is
uploaded; no model is downloaded by Ranslator.

## Interaction

- A microphone button sits in the header of the translator's source field and in the quick
  popup header. The `dictate` action (tray menu, global shortcut, `ranslator --dictate`) does
  the same from any application.
- Readiness is known before the first press. The interface asks the core for
  `dictate_engines` when a window with a microphone is shown or activated (at most once a
  minute), when the options change, and on **Check again**. The button tooltip explains how
  dictation works and names the shortcut; when no engine or no recorder is available the button
  carries an amber dot and its tooltip names what is missing. Pressing it then shows a
  **Dictation needs setup** pill (**Check again**, **Set up dictation**, **Close**) instead of
  recording something that cannot be transcribed.
- The pill has one look per state:

  | State | Title | Hint | Actions |
  | --- | --- | --- | --- |
  | Listening | Listening… speak now (red dot, level meter, elapsed time) | Stops after N s of silence · Stop to finish now · Esc to cancel | Stop, Cancel |
  | Transcribing | Transcribing with Voxtype / whisper.cpp / your custom command… | Your speech stays on this computer | Cancel |
  | Translating (copy translation) | Translating… | the transcript | Cancel |
  | Done | Inserted into the translator and translated. / Transcript copied. Paste it with Ctrl+V. / Translation copied. … | the text | — (goes after 2.5 s docked, 4 s floating) |
  | Failed | Dictation failed | the reason, the raw message as tooltip | Try again, Open settings, Close |
  | Setup | Dictation needs setup | what is missing | Check again, Set up dictation, Close |

  The microphone button mirrors the state (idle, recording in red, transcribing, setup).
- Ending: a pause after speech (`stop_on_silence`, `silence_seconds`), **Stop**, the
  microphone button or the shortcut again, or `max_seconds`. **Cancel** and Esc discard the
  recording. The pill never takes focus, so Esc is caught application-wide: it cancels
  whenever a Ranslator window is active (menus and dialogs keep their own Esc). Started from a
  global shortcut in another app, Esc belongs to that app; the hint then leaves Esc out.
- Placement: the pill docks as a child of the window that receives the text (over the bottom
  of the source field in the translator, over the popup body in the quick popup). Started from
  the shortcut or the tray while no Ranslator window is active, it floats at the bottom centre
  of the screen; on Plasma Wayland it is a LayerShellQt overlay so KWin neither centres it over
  other apps nor maps it behind them. A translator that is open but not active (covered by the
  app the user works in) is not used to hold the pill. Where floating is not possible (Wayland
  without layer shell) and the text goes to the translator, the translator is brought forward
  at the start and holds the pill.
- Errors carry a `reason` from the core (`no_speech`, `no_model`, `no_engine`,
  `engine_failed`, `audio`, `translate`, `clipboard`, `other`) so the interface can explain
  them in any language; the core's text is already localized and becomes the detail.

## Destination

| Started from | Text goes to |
| --- | --- |
| Microphone in the translator | translator: inserted at the cursor, translated unless `auto_translate` is off |
| Microphone in the quick popup | the quick popup, translated there |
| Shortcut / tray while the translator is the active window | translator |
| Shortcut / tray otherwise | `after`: `translator` (default), `popup`, `copy_transcript`, `copy_translation` |

`popup` follows the selection rule: an open translator (even one behind other apps) takes
the text and is brought forward. `copy_translation` asks the core to translate
(`dictate_translate`, recorded in History with the origin "dictation"); if translation fails,
the transcript is copied instead and the pill says so. Copies made while no Ranslator window
has focus go through the core (`dictate_copy`), which uses Wayland data control
(`wl-clipboard-rs`): a Wayland client without keyboard focus cannot set the clipboard itself.

## Recording

Fewest new hard dependencies win:

1. **Default: a recorder process** writing raw 16 kHz mono s16le PCM to stdout:
   `pw-record --raw --rate 16000 --channels 1 --format s16 -` (PipeWire, present on Plasma 6),
   else `parecord --raw …`, else `arecord -t raw …`. The interface reads the stream, computes
   the level meter and silence from it, and writes the WAV itself. Inside Flatpak the recorder
   runs on the host through `flatpak-spawn --host` (the app already talks to
   `org.freedesktop.Flatpak`), so no audio socket is needed.
2. **Optional: Qt Multimedia** (`QAudioSource`, same raw PCM pipeline) when configured with
   `-DRANSLATOR_QT_MULTIMEDIA=ON` and found by CMake. It is off by default: linking it would add
   `libQt6Multimedia` plus backend plugins to every bundle and the AUR/AppImage/Flatpak
   dependency lists, while the process path already gives levels and silence detection. It is
   the natural path for a future macOS port (no `pw-record` there). If the device rejects
   16 kHz mono Int16, the process recorder is used.

The WAV lives in the session's temporary directory and is deleted after transcription.

## Engines (Rust, `src/modes/dictate.rs`)

`engine` = `auto` | `voxtype` | `whisper-cpp` | `custom`.

- **voxtype**: `voxtype -q [--language L] transcribe <wav>`. Uses whatever engine/model the
  user configured in Voxtype (Parakeet, Whisper, …); Ranslator never edits Voxtype's config and
  does not talk to its daemon. The informational lines it prints before the text are stripped.
- **whisper-cpp**: `whisper-cli -m <model> -f <wav> -nt -np -l <L|auto>`. The model is
  `model_path`, or the best ggml model found in `~/.local/share/voxtype/models`,
  `~/.local/share/whisper.cpp`, `~/.cache/whisper.cpp`, `~/.cache/whisper`,
  `/usr/share/whisper.cpp/models` (preference: large-v3-turbo, small, base, medium, large,
  tiny; multilingual before `.en`).
- voxtype and whisper-cpp receive only the primary language subtag (`pt-BR` → `pt`,
  `zh-Hans` → `zh`): both know bare codes only and treat a region or script as an unknown
  language.
- **custom**: an argv array with `{wav}` and `{language}` placeholders, never a shell string.
  Settings edits it as one line split with quote-aware rules and stores the array. `{language}`
  is the code exactly as configured.
- **auto**: voxtype → whisper-cpp with a model → custom (if set).
- Discovery and execution resolve names the same way (`host::find_programs`, `SEARCH_PATH`
  in [host.rs](../../src/host.rs)): the session's `PATH`, with per-user and package-manager
  directories it lacks (`~/.local/bin`, `~/.cargo/bin`, Bun, nvm, Homebrew, Nix…) put in
  front, so `~/.local/bin/voxtype` wins over `/usr/bin/voxtype` as in the user's terminal;
  directories `PATH` already lists keep their order. `host::run` puts the directory of an
  absolute program first on `PATH` (so a CLI finds its siblings), but not for the helper
  `/bin/sh`: that used to put `/bin` (= `/usr/bin` on merged-`/usr` systems) before every
  `PATH` entry and made the system copy win every lookup.

Every command runs through `host::run` (desktop search path, Flatpak host spawning,
process-group kill on cancel/timeout, 4 MiB output cap). Before running, the recording is
copied into a host-visible workspace and normalised to 16 kHz mono s16 WAV in Rust (PCM 8/16/
24/32-bit or float WAV, any rate/channels); other containers go through `ffmpeg` when present.

## Protocol

| Direction | Message |
| --- | --- |
| native → Rust | `{"type":"dictate_engines"}` |
| Rust → native | `{"type":"dictate_engines","engines":[{"id","label","available","detail"}],"active":id\|null}` |
| native → Rust | `{"type":"dictate_transcribe","id":n,"path":wav,"language":"auto"\|code}` |
| Rust → native | `{"type":"dictate_progress","id":n,"engine":id}` (the engine chosen, before it runs) |
| Rust → native | `{"type":"dictate_text","id":n,"text":…,"engine":id}` |
| native → Rust | `{"type":"dictate_translate","id":n,"text":…,"source":"auto"\|code}` |
| Rust → native | `{"type":"dictate_translation","id":n,"text":…,"source","target","provider"}` |
| native → Rust | `{"type":"dictate_copy","id":n,"text":…}` (Wayland, no Ranslator window focused) |
| Rust → native | `{"type":"dictate_error","id":n,"reason":…,"text":…,"detail"?:…}` |
| native → Rust | `{"type":"dictate_cancel"}` |

A newer `dictate_transcribe` cancels the previous job; stale ids are ignored by the interface.
The language sent is resolved by the interface: `source` becomes the translator's source
language (or `auto` when that is "Detect language").

## Options (`modes.dictate`)

All keys have serde defaults, so settings files from earlier versions load unchanged.

| Key | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | button, shortcut and tray entry |
| `engine` | `"auto"` | `auto`, `voxtype`, `whisper-cpp`, `custom` |
| `model_path` | `""` | whisper.cpp model; empty finds one |
| `custom_command` | `[]` | argv with `{wav}` and `{language}` |
| `language` | `"auto"` | `auto`, `source` (the translator's source language) or a code |
| `auto_translate` | `true` | translate text dictated into the translator |
| `stop_on_silence` | `true` | end the recording after a pause |
| `silence_seconds` | `1.5` | that pause, 0.8–5 s |
| `max_seconds` | `120` | longest recording, 10–600 s (Settings offers 30 s–10 min) |
| `after` | `"translator"` | shortcut/tray destination: `translator`, `popup`, `copy_transcript`, `copy_translation` |

Validation: language is `auto`, `source` or a short code, the model path is absolute, a custom
command has a program and a `{wav}` placeholder, `engine: "custom"` requires a custom command,
and the two durations are within their ranges.

**Settings → Modes → Dictate** also has **Test microphone**: it runs the same recorder for 3 s
and shows the level only (nothing is saved or transcribed), then says whether the microphone
works, heard only silence or sent no sound.

## Not done / later

Streaming partial text, push-to-talk (hold) gestures, typing the text into the focused
application, and choosing the input device in Settings (the recorder uses the desktop default
source).
