#pragma once
#include <QCoreApplication>
#include <QStringList>

class QTranslator;

// One stable context even when controls move between widget classes/files.
// lupdate understands this declaration without aliases or a custom extractor.
class UiText {
    Q_DECLARE_TR_FUNCTIONS(Ranslator)
};

namespace I18n {
struct Result {
    bool loaded = false;
    QString locale;
    QString file;
    QString warning;
};

// Testable loader. Directories must be absolute paths or Qt resource paths.
// An empty language uses OS UI preferences; "en"/"C" forces source English.
Result load(QTranslator &translator, const QString &language, const QStringList &directories);

// Call after application metadata is set, before creating any widgets.
// The installed translator is owned by the application for its whole lifetime.
Result install(QCoreApplication &application);

// The locale of the installed catalog ("ru", "pt_BR"), or "en" for the source English. Web pages
// the app shows ask for this language (Search area results).
QString interfaceLanguage();

// A size on disk or to download, in decimal units as the history limit is set, with the
// number and unit in the interface language: "0 bytes", "1 byte", "820 kB", "1.4 MB"; in
// Russian "0 байт", "2 байта", "1,4 МБ". Byte counts take the language's plural form, which
// QLocale::formattedDataSize does not.
QString dataSize(qint64 bytes);
} // namespace I18n
