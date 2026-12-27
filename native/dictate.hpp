#pragma once
// What else uses the microphone (the word row's "Say it", words.hpp), and Dictation internals
// exposed for regression tests. The mode's public entry points are declared in modes.hpp.
#include <QObject>
#include <QStringList>
#include <functional>
#include <memory>

class QWidget;

namespace Dictation {
// Records one spoken word: Dictation's recorder and its way to tell speech from the room, without
// its pill and without a transcription. It stops by itself after a pause or at its longest time.
// Of a cancelled recording nothing is kept.
class Clip : public QObject {
  public:
    explicit Clip(QObject *parent = nullptr);
    ~Clip() override;
    // Each start() ends with one of these two, unless it is cancelled. `finished` gives a private
    // WAV file, which the receiver deletes. `failed` gives a sentence for the person and the
    // recorder's own words for a tooltip; the sentence is empty when there is nothing to explain
    // (Dictation took the microphone, or it was stopped before anything was said).
    std::function<void(const QString &path)> finished;
    std::function<void(const QString &message, const QString &detail)> failed;
    // The level for a meter (0..1), twenty times a second once the microphone is open.
    std::function<void(qreal level)> level;

    void start(int longestMs, int silenceMs);
    // Ends it now, with what was said so far.
    void finish();
    void cancel();
    bool isRecording() const;

    class Impl;

  private:
    std::unique_ptr<Impl> impl;
};
// What understands speech here, as Dictation last found it: its name, or why there is none. Both
// are empty while that is not known. Asks the core again when the answer is missing or old.
struct Recognizer {
    QString name, problem;
};
Recognizer recognizer();
// `changed` runs after each answer of the core, for as long as `owner` exists.
void whenRecognizerChanges(QObject *owner, std::function<void()> changed);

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
