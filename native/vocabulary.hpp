#pragma once
// Saved words: the Save button of the word row (words.hpp), and the connection to the owner's
// vocabulary server in Settings → Words. The core keeps the words and sends them (`src/vocab`).
//
// Protocol: messages starting with `vocab_` travel both ways; `src/vocab` lists them. The key of
// the server goes to the core once, when it is entered, and never comes back.
#include "design.hpp"
#include "words.hpp"
#include <QJsonObject>
#include <memory>

namespace Modes {
struct SettingsPage;
}

namespace Vocabulary {

// One press keeps the word. Afterwards the button says that it is kept, and a press opens a small
// menu: undo, review it again soon, "I know this word", remove.
class SaveButton : public GlassButton {
  public:
    explicit SaveButton(QWidget *parent = nullptr);
    ~SaveButton() override;
    // The word the button is about. It is called again whenever more becomes known (the
    // transcription, the translation, the dictionary entry). An empty term hides the button.
    void setWord(const Words::Word &word);
    // A translation of this word into `target` ("auto" included) is on its way; empty when none is.
    void expect(const QString &target);
    // Nobody waits for that translation here any more: the popup closed. A word that was just
    // saved gets it all the same. Another word for the button does the same.
    void leave();
    // Whether the word was just saved here, so that it takes what becomes known about it.
    bool pressed() const;

    class Impl;

  private:
    std::unique_ptr<Impl> impl;
};

// Rust → native messages. Handles `vocab_*` and returns true.
bool receive(const QJsonObject &message);
void addSettings(const Modes::SettingsPage &page, const QJsonObject &config);

} // namespace Vocabulary
