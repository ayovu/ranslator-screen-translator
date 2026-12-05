#include "i18n.hpp"
#include "backend_messages.hpp"
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QTranslator>

// Answers only the "Messages" context, like a catalog with Rust-core message entries.
class MessageTranslator : public QTranslator {
  public:
    QHash<QString, QString> entries;
    bool isEmpty() const override { return false; }
    QString translate(const char *context, const char *source, const char *, int) const override {
        return QByteArray(context) == "Messages" ? entries.value(QString::fromUtf8(source))
                                                 : QString();
    }
};

class I18nTests : public QObject {
    Q_OBJECT
  private slots:
    void locale_fallback_and_unfinished_messages_keep_source_english() {
        QTranslator translator;
        const auto loaded = I18n::load(translator, "fr_CA", {I18N_FIXTURE_DIR});
        QVERIFY2(loaded.loaded, qPrintable(loaded.warning));
        QCOMPARE(loaded.locale, "fr");
        QVERIFY(QCoreApplication::installTranslator(&translator));
        QCOMPARE(UiText::tr("Settings"), QString::fromUtf8("Paramètres"));
        QCOMPARE(UiText::tr("Hello %1").arg("Synthetic"), "Bonjour Synthetic");
        QCOMPARE(UiText::tr("%n item(s)", nullptr, 1), QString::fromUtf8("1 élément"));
        QCOMPARE(UiText::tr("%n item(s)", nullptr, 3), QString::fromUtf8("3 éléments"));
        QCOMPARE(UiText::tr("Unfinished label"), "Unfinished label");
        QCOMPARE(UiText::tr("No catalog entry"), "No catalog entry");
        QCoreApplication::removeTranslator(&translator);
    }
    void english_override_clears_reused_translator() {
        QTranslator translator;
        QVERIFY(I18n::load(translator, "fr", {I18N_FIXTURE_DIR}).loaded);
        QVERIFY(!I18n::load(translator, "en", {I18N_FIXTURE_DIR}).loaded);
        QVERIFY(translator.isEmpty());
        QVERIFY(!I18n::load(translator, "C", {I18N_FIXTURE_DIR}).loaded);
        QVERIFY(!I18n::load(translator, "POSIX", {I18N_FIXTURE_DIR}).loaded);
    }
    void locale_or_directory_cannot_select_relative_files() {
        QTranslator translator;
        const auto badLocale = I18n::load(translator, "../../fr", {I18N_FIXTURE_DIR});
        QVERIFY(!badLocale.loaded);
        QVERIFY(!badLocale.warning.isEmpty());
        const auto badDirectory = I18n::load(translator, "fr", {"tests/fixtures/i18n"});
        QVERIFY(!badDirectory.loaded);
        QVERIFY(!badDirectory.warning.isEmpty());
    }
    void invalid_catalog_falls_back_to_next_trusted_directory() {
        QTemporaryDir directory;
        QFile invalid(directory.filePath("ranslator_fr.qm"));
        QVERIFY(invalid.open(QIODevice::WriteOnly));
        invalid.write("not a Qt catalog");
        invalid.close();
        QTranslator translator;
        const auto result = I18n::load(translator, "fr", {directory.path(), I18N_FIXTURE_DIR});
        QVERIFY(result.loaded);
        QVERIFY(!result.warning.isEmpty());
        QVERIFY(result.file.startsWith(I18N_FIXTURE_DIR));
    }
    void missing_catalog_does_not_change_source_text() {
        QTemporaryDir directory;
        QTranslator translator;
        const auto result = I18n::load(translator, "ja", {directory.path()});
        QVERIFY(!result.loaded);
        QVERIFY(result.warning.isEmpty());
        QCOMPARE(UiText::tr("Settings"), "Settings");
    }
    void script_fallback_does_not_invent_another_scripts_territory() {
        QTemporaryDir directory;
        const QString fixture = QString(I18N_FIXTURE_DIR) + "/ranslator_fr.qm";
        for (const auto *name : {"zh_Hans_CN", "zh_CN", "zh_Hans"})
            QVERIFY(QFile::copy(fixture, directory.filePath(QString("ranslator_%1.qm").arg(name))));
        QTranslator translator;
        // A Traditional Chinese preference must not invent Simplified Chinese
        // candidates by expanding its generic "zh" fallback again.
        QVERIFY(!I18n::load(translator, "zh_Hant_HK", {directory.path()}).loaded);
    }
    void rust_messages_translate_exactly_and_through_format_patterns() {
        MessageTranslator translator;
        translator.entries = {
            {"Select or enter text first.", QString::fromUtf8("Сначала выделите текст.")},
            {"Automatic mode could not translate this text. %1",
             QString::fromUtf8("Не удалось перевести. %1")},
            {"%1 rejected the image size. Select a smaller area.",
             QString::fromUtf8("%1 не принял размер.")},
        };
        QVERIFY(QCoreApplication::installTranslator(&translator));
        QCOMPARE(BackendMessages::translate("Select or enter text first."),
                 QString::fromUtf8("Сначала выделите текст."));
        // Formatted messages keep their values; a known message inside one is translated too.
        QCOMPARE(BackendMessages::translate(
                     "Automatic mode could not translate this text. Select or enter text first."),
                 QString::fromUtf8("Не удалось перевести. Сначала выделите текст."));
        QCOMPARE(
            BackendMessages::translate("Bing %2 rejected the image size. Select a smaller area."),
            QString::fromUtf8("Bing %2 не принял размер."));
        // Missing entries and unknown text keep the original English wording.
        QCOMPARE(BackendMessages::translate("Process exited with 3. Check the executable, model, "
                                            "and OCR language data."),
                 "Process exited with 3. Check the executable, model, and OCR language data.");
        QCOMPARE(BackendMessages::translate("connection refused"), "connection refused");
        // Only status/error lines are translated; translations and selections are content.
        const auto error = BackendMessages::translate(
            QJsonObject{{"type", "error"}, {"text", "Select or enter text first."}});
        QCOMPARE(error["text"].toString(), QString::fromUtf8("Сначала выделите текст."));
        const auto models = BackendMessages::translate(
            QJsonObject{{"type", "models"}, {"error", "Select or enter text first."}});
        QCOMPARE(models["error"].toString(), QString::fromUtf8("Сначала выделите текст."));
        const auto content = BackendMessages::translate(
            QJsonObject{{"type", "translation"}, {"text", "Select or enter text first."}});
        QCOMPARE(content["text"].toString(), "Select or enter text first.");
        // Nothing is added: a stray "error": null made every Translate screen block fail.
        const QJsonObject block{{"type", "screen_translate_block"}, {"id", 4}, {"text", "Hi"}};
        QCOMPARE(BackendMessages::translate(block), block);
        QVERIFY(!BackendMessages::translate(QJsonObject{{"type", "error"}}).contains("text"));
        QCoreApplication::removeTranslator(&translator);
    }
};
QTEST_GUILESS_MAIN(I18nTests)
#include "i18n.moc"
