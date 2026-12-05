#pragma once
#include "design.hpp"
#include <QtWidgets>

// One language a provider can be asked for. `code` is what the providers receive (ISO 639-1,
// or a regional tag such as zh-TW); the names and aliases only help people find it.
struct LanguageEntry {
    QString code;
    QString native;      // In the language itself: "Deutsch".
    QString english;     // "German".
    QString localized;   // In the interface language when a catalog provides it; else English.
    QStringList aliases; // ISO 639-2/3 codes and common names in other languages.
};

namespace Languages {
// Every language the pickers offer, sorted by localized name. Built once from QLocale.
const QList<LanguageEntry> &catalog();
const LanguageEntry *find(const QString &code);
// Resolves typed text to a code: exact code, ISO 639-2/3 code or full name, else empty.
QString resolve(const QString &text);
// Ranked matches for a query; an empty query returns nothing. Lower score is better.
QList<QPair<int, const LanguageEntry *>> search(const QString &query);
// Case- and accent-insensitive search key.
QString fold(const QString &text);
// The one name of the automatic target ("auto") in every picker: the language it resolves to,
// named in the interface language, "Auto · English". Before that language is known (an empty
// code or "auto") it is the generic "Auto · preferred language".
QString automaticTarget(const QString &resolved);
// Shared most-recently-used list (newest first), seeded from the configuration.
QStringList recent();
void remember(const QString &code);
void seedRecent(const QStringList &codes);
} // namespace Languages

class LanguageList;

// A searchable language picker. It stays a QComboBox, so currentData()/setCurrentIndex(),
// `activated` and the line edit's `editingFinished` keep their meaning for existing callers.
// Typing filters an in-window list by native, English or localized name and ISO code;
// ↑/↓ move, Enter chooses, Esc restores. Leaving the field with text that is not a language
// restores the last valid choice, so the field never keeps a broken value.
class LanguagePicker : public GlassComboBox {
    Q_OBJECT
    friend class LanguageList;
    QPointer<LanguageList> list;
    bool source;
    // The last committed value: a code from the list, or a typed language tag.
    QString committed;
    bool committing = false;
    void openList(const QString &query, bool selectAll);
    void closeList();
    void choose(int comboIndex);
    // Accepts, resolves or reverts the typed text. Returns true when it changed the value.
    bool finishTyping(bool fromReturn);
    void restore();
    void syncCommitted();

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void hideEvent(QHideEvent *event) override;

  public:
    explicit LanguagePicker(bool source, QWidget *parent = nullptr);
    ~LanguagePicker() override;
    void showPopup() override;
    void hidePopup() override;
    bool isListVisible() const;
    // The picker whose suggestion list is open, if any. Window-level Escape and reader
    // shortcuts defer to it, as they do to a popup menu.
    static LanguagePicker *active();
    // The list widget, for tests and accessibility.
    QListView *listView() const;
    // A language tag that is not in the catalog but looks valid: "eo", "pt-BR", "sr-Latn".
    static bool plausibleTag(const QString &text);
    QString value() const;
    void setValue(const QString &value);
};
