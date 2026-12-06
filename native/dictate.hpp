#pragma once
// Dictation internals exposed for regression tests. The mode's public entry points are declared
// in modes.hpp.
#include <QStringList>

class QWidget;

namespace Dictation {
// Replaces the microphone recorder with a command that writes raw 16 kHz mono s16le PCM to
// stdout. An empty list restores automatic selection.
void setRecorderCommand(const QStringList &argv);
// Tests: 0 behaves as on Wayland (a separate pill window cannot be placed), 1 as on X11, -1
// asks the platform.
void setToplevelPlacement(int supported);
// An actionable sentence for a recorder's last error line (no audio server, no microphone,
// no permission), or a general one; the raw line is shown only as details.
QString recorderFailure(const QString &detail, int exitCode);
// A sentence for a speech-to-text error from the controller; the original text becomes details.
// `reason` is the controller's code (no_engine, no_model, no_speech, engine_failed, audio); the
// text itself may already be translated into the interface language.
QString engineFailure(const QString &detail, const QString &reason = {});
// Raw 16 kHz mono s16le PCM as a WAV file.
QByteArray wav(const QByteArray &pcm);
// Inserts `text` into `existing` at `position` with separating spaces. Returns the new text and
// sets `end` to the position after the insertion.
QString insertAt(const QString &existing, int position, const QString &text, int *end);
// Parses a custom command line into arguments and back, quoting arguments with spaces.
QStringList splitCommand(const QString &line);
QString joinCommand(const QStringList &argv);
bool isRecording();
bool isBusy();
// The floating "listening" pill while dictation is active.
QWidget *pill();
// Where the text of the current (or last) dictation goes: translator, popup, copy_transcript or
// copy_translation.
QString destination();
} // namespace Dictation
