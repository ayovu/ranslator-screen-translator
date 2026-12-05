#pragma once
// Dictionary card for single words and short phrases: alternative translations grouped by part
// of speech (click a chip to copy it, double-click to use it as the translation), reverse
// translations, a definition or two with an example, and a transliteration for words in
// non-Latin scripts. The Rust controller looks words up (`src/dictionary.rs`).
//
// Protocol: Rust → native `dictionary_entry {request_id, word, source, target, groups: [{pos,
// terms: [{word, reverse, score, article?}]}], definitions: [{pos, text, example}],
// transliteration}`, sent after the `translation` with the same request id. Entries for any
// other request are stale and ignored. The card hides as soon as a new request starts.
#include <QJsonObject>
#include <QString>
#include <functional>

class QBoxLayout;
class QPlainTextEdit;
namespace Modes {
struct SettingsPage;
}

namespace Dictionary {
// Adds the card to the translator's result layout, after `translation`.
void attach(QBoxLayout *layout, QPlainTextEdit *translation);
// Adds a collapsed "More meanings" expander after the quick popup's `translation`. `grow`
// changes the popup's height by the given pixels (negative shrinks) when it may resize.
void attachCompact(QBoxLayout *layout, QPlainTextEdit *translation, std::function<void(int)> grow);
// Rust → native messages. Handles `dictionary_*` and returns true; other messages only update
// which request is current (`translation`, `selected`, `busy`, `error`, `cancelled`).
bool receive(const QJsonObject &message);
// "Show dictionary for single words" and "Look up words online…" rows for Settings.
void addSettings(const Modes::SettingsPage &page, const QJsonObject &config);
// Localized part of speech for a service key such as "noun".
QString partOfSpeech(const QString &pos);
} // namespace Dictionary
