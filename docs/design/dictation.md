# Dictation (speech-to-text input)

Status: implemented as the optional `dictate` mode. This note records the decisions.

## Goal

Speak instead of typing in the translator and see the translation immediately, using a
speech-to-text engine that is already installed locally (for example Voxtype). Nothing is
uploaded; no model is downloaded by Ranslator.

## Interaction

- A microphone button sits in the header of the translator's source field and in the quick
  popup header. The `dictate` action (tray menu, global shortcut) does the same.
- Pressing it starts recording and shows a small floating, draggable "listening" pill near the
  bottom of the screen: pulsing dot, live level meter, elapsed time, **Stop** and **Cancel**.
  The pill never takes focus, so Esc is caught application-wide while recording or
  transcribing: it cancels whenever a Ranslator window is active (menus and dialogs keep their
  own Esc). Started from a global shortcut in another app, Esc belongs to that app; the hint
  then leaves Esc out and only Cancel stops.
- Pressing the button / shortcut again, pressing Stop, or about 1.5 s of silence after speech
  ("Stop on silence", on by default) ends the recording. Recording also stops after 2 minutes.
- The pill switches to "Transcribing…". The text is inserted at the cursor of the source field
  (with a separating space) and, with "Translate after dictation" (default), translated at
  once. Without it, the translator just shows the inserted text.
- Errors (no recorder, no engine, engine failure, empty result) appear in the pill and in the
  translator status with an actionable sentence.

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
| native → Rust | `{"type":"dictate_cancel"}` |
| Rust → native | `{"type":"dictate_text","id":n,"text":…,"engine":id}` / `{"type":"dictate_error","id":n,"text":…}` |

A newer `dictate_transcribe` cancels the previous job; stale ids are ignored by the interface.

## Options (`modes.dictate`)

`enabled` (true), `engine` ("auto"), `model_path` (""), `custom_command` ([]), `language`
("auto"), `auto_translate` (true), `stop_on_silence` (true). Validation: language is `auto` or a
short code, the model path is absolute, a custom command has a program and a `{wav}`
placeholder, and `engine: "custom"` requires a custom command.

## Not done / later

Streaming partial text, push-to-talk (hold) gestures, choosing the input device in Settings
(the recorder uses the desktop default source), and a microphone test that records.
