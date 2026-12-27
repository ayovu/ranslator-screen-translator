#pragma once
// The word row: how a word sounds (its transcription, listening at normal speed and slowly), a
// check of one's own pronunciation, and Save (vocabulary.hpp). The quick popup shows it under the
// translation (under the field in Look up a word), the translator in the footer of the original
// text. It is about the original, so it works before and without a translation, and without a
// network.
//
// Protocol: messages starting with `pronounce_` travel both ways; `src/pronounce` lists them. The
// design is in docs/design/words.md.
#include <QFont>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QWidget>
#include <functional>
#include <memory>

class QObject;
namespace Modes {
struct SettingsPage;
}

namespace Words {

// What the row is about, as Save keeps it.
struct Word {
    // The word or phrase without the punctuation around it.
    QString term;
    // Language codes, empty while unknown. A guess is not here: a word is kept with the language
    // that the person or the translation named.
    QString source, target;
    QString translation;
    // Without slashes; empty when there is no trustworthy transcription.
    QString ipa;
    // From the dictionary entry; the part of speech in English ("noun").
    QString partOfSpeech, definition;
    // The sentence `term` was picked from; empty when only the word itself is known.
    QString context;
};

// The longest text that can be kept as a word, in characters (code points).
constexpr int maxTerm = 200;
// `text` as a word or phrase to keep: one line without the punctuation around it. Empty when it
// has no letters or is longer than `maxTerm`.
QString term(const QString &text);
// Whether `text` is a single word or a short phrase, for which a transcription is shown (as
// `dictionary::word` decides in the core).
bool isWord(const QString &text);
// The sentence of `text` around the characters [from, to).
QString sentenceAround(const QString &text, int from, int to);
// The words of `text`, each once and in order. Punctuation, numbers and addresses are not words,
// and scripts written without spaces between words give none.
QStringList wordsIn(const QString &text);

enum class Place { Popup, Translator };

class Row : public QWidget {
  public:
    // `grow` changes the height of the popup around the row by the given pixels, when it may: for
    // the row itself, for the line with an answer and for the words of a sentence. The
    // translator's row stands beside the Translate button and may be as narrow as 220 pixels.
    explicit Row(Place place, std::function<void(int)> grow = {}, QWidget *parent = nullptr);
    ~Row() override;
    // The original text, as soon as it is known; `typing` waits for a short pause before anything
    // is asked about it. The same text again changes nothing. An empty text hides the row.
    void begin(const QString &text, const QString &source, bool typing = false);
    // Its translation into `target` ("auto" included) was asked for and is on its way; empty when
    // it failed. A word that is saved now gets it even if the popup closes before.
    void expect(const QString &target);
    // The `translation` message that belongs to it.
    void translated(const QJsonObject &message);
    // One word of the text, with the sentence around it; unpick() returns to the whole text. A
    // selection being made with the mouse calls it many times, so it waits for a pause too.
    void pick(const QString &word, const QString &sentence);
    void unpick();
    // Says the text, from the beginning if it is being said. The row's buttons and their keys
    // stop it instead.
    void speak(bool slow);
    // Stops playing, recording and checking, and forgets the answer and the word chosen from the
    // text: the popup closed. The microphone also closes whenever the row disappears.
    void stop();
    const Word &word() const;

    // As high as its lines are at its present width.
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

    class Impl;

  protected:
    bool event(QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

  private:
    std::unique_ptr<Impl> impl;
};

// Rust → native messages. Handles `pronounce_*` and the answers to its own `vocab_translate`, and
// returns true; of other messages it only notes the `dictionary_entry` of a translation.
bool receive(const QJsonObject &message);
// Whether anything can speak, as the core last reported, for the Listen buttons. `changed` runs
// each time that changes, for as long as `owner` exists.
bool canSpeak();
void whenSpeechChanges(QObject *owner, std::function<void()> changed);
// Reads a whole text aloud, for the translator's Listen buttons. Called again for the same text
// while it is being read, it stops.
void listen(const QString &text, const QString &language);
void addSettings(const Modes::SettingsPage &page, const QJsonObject &config);
// A font that has every letter of the transcriptions, marks included.
QFont transcriptionFont(const QFont &font);

} // namespace Words
