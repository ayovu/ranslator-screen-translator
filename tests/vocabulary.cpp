// The Save button and the connection to a vocabulary server in Settings. The core's answers are
// synthetic; no database and no network.
#include "vocabulary.hpp"
#include "design.hpp"
#include "modes.hpp"

#include <QtTest>
#include <QtWidgets>

static QList<QJsonObject> sentMessages;
static QJsonObject testConfig;
static QString lastStatus;

static QJsonObject lastOfType(const QString &type) {
    for (auto it = sentMessages.crbegin(); it != sentMessages.crend(); ++it)
        if ((*it)["type"].toString() == type)
            return *it;
    return {};
}

class VocabularyTests : public QObject {
    Q_OBJECT
    QWidget window;

    static void reply(const QJsonObject &request, QString id, QString press = {},
                      bool known = false) {
        Vocabulary::receive({{"type", "vocab_word"},
                             {"id", request["id"]},
                             {"saved", !id.isEmpty()},
                             {"word_id", id},
                             {"press", press},
                             {"known", known}});
    }
    static bool choose(Vocabulary::SaveButton &button, const QString &label) {
        button.click();
        auto *menu = button.findChild<QMenu *>();
        if (!menu || !menu->isVisible())
            return false;
        for (auto *action : menu->actions())
            if (action->text() == label) {
                menu->close();
                action->trigger();
                return true;
            }
        return false;
    }

  private slots:
    void initTestCase() {
        Design::initialize();
        Modes::Host host;
        host.window = &window;
        host.config = [] { return testConfig; };
        host.send = [](QJsonObject message) { sentMessages.append(message); };
        host.status = [](QString text) { lastStatus = text; };
        Modes::setHost(host);
    }
    void init() {
        sentMessages.clear();
        lastStatus.clear();
        testConfig = {};
    }
    void cleanupTestCase() { Modes::setHost({}); }

    void one_press_saves_the_word_with_everything_known_about_it() {
        Vocabulary::SaveButton button;
        Words::Word word;
        word.term = "ubiquitous";
        word.source = "en";
        word.target = "ru";
        word.translation = "вездесущий";
        word.ipa = "juːˈbɪkwɪtəs";
        word.context = "Plastic is ubiquitous in the sea.";
        button.setWord(word);
        QCOMPARE(lastOfType("vocab_find")["term"].toString(), word.term);
        button.click();
        const auto saved = lastOfType("vocab_save");
        QCOMPARE(saved["word"].toObject()["term"].toString(), word.term);
        QCOMPARE(saved["word"].toObject()["context"].toString(), word.context);
        Vocabulary::receive({{"type", "vocab_word"},
                             {"id", saved["id"]},
                             {"saved", true},
                             {"word_id", "2f1f7a52-6a3b-4d51-9d6a-0f8f3d1c7e90"},
                             {"term", word.term}});
        QCOMPARE(button.property("glyph").toString(), QString("starred"));
    }

    void a_late_translation_only_fills_the_word_we_just_saved() {
        Vocabulary::SaveButton button;
        Words::Word word;
        word.term = "water";
        button.setWord(word);
        const auto find = lastOfType("vocab_find");
        button.click();
        const auto save = lastOfType("vocab_save");
        button.click();
        QCOMPARE(lastOfType("vocab_save"), save);
        // A late find must not cancel the save. The translation joins the word even if
        // it was still being written to disk when the translation arrived.
        reply(find, {});
        word.source = "en";
        word.target = "uk";
        word.translation = "вода";
        button.setWord(word);
        QVERIFY(lastOfType("vocab_edit").isEmpty());
        reply(save, "local", "local");
        const auto edit = lastOfType("vocab_edit");
        QCOMPARE(edit["word_id"].toString(), QString("local"));
        QVERIFY(!edit.contains("changes"));
        QCOMPARE(edit["fill"].toObject()["translation"].toString(), word.translation);
        reply(edit, "local");
        sentMessages.clear();
        button.setWord(word);
        QVERIFY(sentMessages.isEmpty());
        // Looking up the same term in a different sentence is not consent to save it.
        word.context = "There is water on the table.";
        button.setWord(word);
        QVERIFY(!lastOfType("vocab_find").isEmpty());
        QVERIFY(lastOfType("vocab_edit").isEmpty());
    }

    void a_merged_save_and_the_word_have_different_undo_targets() {
        Vocabulary::SaveButton button;
        Words::Word word;
        word.term = "water";
        button.setWord(word);
        button.click();
        const auto save = lastOfType("vocab_save");
        Vocabulary::receive({{"type", "vocab_changed"}});
        reply(save, "local", "local");
        QVERIFY(lastOfType("vocab_find")["id"].toInt() > save["id"].toInt());
        reply(lastOfType("vocab_find"), "phone");
        QVERIFY(choose(button, "Undo save"));
        QCOMPARE(lastOfType("vocab_remove")["word_id"].toString(), QString("local"));
        reply(lastOfType("vocab_remove"), "phone");
        QCOMPARE(button.text(), QString("Saved"));
        QVERIFY(choose(button, "I know this word"));
        auto edit = lastOfType("vocab_edit");
        QVERIFY(edit["changes"].toObject()["known"].toBool());
        QCOMPARE(edit["word_id"].toString(), QString("phone"));
        reply(edit, "phone", {}, true);
        QVERIFY(choose(button, "Learn it again"));
        edit = lastOfType("vocab_edit");
        QCOMPARE(edit["changes"].toObject()["known"].toBool(true), false);
        reply(edit, "phone");
        QVERIFY(choose(button, "Remove"));
        QCOMPARE(lastOfType("vocab_remove")["word_id"].toString(), QString("phone"));
        reply(lastOfType("vocab_remove"), {});
        QCOMPARE(button.text(), QString("Undo"));
        QCOMPARE(button.property("glyph").toString(), QString("back"));
        button.click();
        QCOMPARE(lastOfType("vocab_restore")["word_id"].toString(), QString("phone"));
        reply(lastOfType("vocab_restore"), "phone");
        QCOMPARE(button.text(), QString("Saved"));
    }

    void changing_the_term_ignores_a_late_save_but_reports_a_failed_write() {
        Vocabulary::SaveButton button;
        Words::Word word;
        word.term = "one";
        button.setWord(word);
        button.click();
        const auto one = lastOfType("vocab_save");
        word.term = "two";
        button.setWord(word);
        reply(one, "old", "old");
        QCOMPARE(button.text(), QString("Save"));
        button.click();
        const auto two = lastOfType("vocab_save");
        word.term = "three";
        button.setWord(word);
        Vocabulary::receive({{"type", "vocab_error"}, {"id", two["id"]}, {"text", "Disk full"}});
        QCOMPARE(lastStatus, QString("Disk full"));
        QCOMPARE(button.text(), QString("Save"));
        sentMessages.clear();
        testConfig["vocabulary"] = QJsonObject{{"enabled", false}};
        button.setWord(word);
        QVERIFY(button.isHidden());
        button.click();
        QVERIFY(sentMessages.isEmpty());
    }

    // Save was pressed while the translation was on its way, and then the popup closed or the row
    // went on to another word.
    void a_word_left_before_its_translation_is_completed() {
        Vocabulary::SaveButton button;
        Words::Word word;
        word.term = "Handy";
        button.setWord(word);
        button.expect("uk");
        // Nobody has saved it.
        button.leave();
        QVERIFY(lastOfType("vocab_complete").isEmpty());
        button.expect("uk");
        button.click();
        reply(lastOfType("vocab_save"), "handy", "handy");
        button.leave();
        const auto asked = lastOfType("vocab_complete");
        QCOMPARE(asked["word_id"].toString(), QString("handy"));
        QCOMPARE(asked["term"].toString(), QString("Handy"));
        QCOMPARE(asked["source"].toString(), QString());
        QCOMPARE(asked["target"].toString(), QString("uk"));
        // Once is enough.
        sentMessages.clear();
        button.leave();
        QVERIFY(sentMessages.isEmpty());

        // Its id is not known yet when another word comes.
        word.term = "Gift";
        button.setWord(word);
        button.expect("auto");
        button.click();
        const auto save = lastOfType("vocab_save");
        word.term = "Rat";
        button.setWord(word);
        QVERIFY(lastOfType("vocab_complete").isEmpty());
        reply(save, "gift", "gift");
        QCOMPARE(lastOfType("vocab_complete")["word_id"].toString(), QString("gift"));
        QCOMPARE(lastOfType("vocab_complete")["term"].toString(), QString("Gift"));

        // With its translation there is nothing left to do, and without one on its way neither.
        sentMessages.clear();
        button.expect("uk");
        button.click();
        reply(lastOfType("vocab_save"), "rat", "rat");
        word.translation = "порада";
        button.setWord(word);
        button.leave();
        word.term = "Tat";
        word.translation.clear();
        button.setWord(word);
        button.expect({});
        button.click();
        reply(lastOfType("vocab_save"), "tat", "tat");
        button.leave();
        QVERIFY(lastOfType("vocab_complete").isEmpty());
    }

    void settings_keep_the_key_out_of_the_config_and_show_the_queue() {
        QWidget settings;
        QList<std::function<void(QJsonObject &)>> collectors;
        QList<Modes::SettingsPage::Draft> drafts;
        Modes::SettingsPage page;
        page.drafts = &drafts;
        page.addWidget = [&](QWidget *widget) { widget->setParent(&settings); };
        page.help = page.heading = [](const QString &text) { return new QLabel(text); };
        page.collectors = &collectors;
        Vocabulary::addSettings(page, {});
        QVERIFY(!lastOfType("vocab_status").isEmpty());
        auto *key = settings.findChild<QLineEdit *>("vocabularyKey");
        auto *context = settings.findChild<QCheckBox *>("vocabularyContext");
        auto *summary = settings.findChild<QLabel *>("vocabularyStatus");
        auto *sync = settings.findChild<QPushButton *>("vocabularySync");
        auto *disconnect = settings.findChild<QPushButton *>("vocabularyDisconnect");
        auto *connect = settings.findChild<QPushButton *>("vocabularyConnect");
        QVERIFY(key && context && summary && sync && disconnect && connect);
        QCOMPARE(key->echoMode(), QLineEdit::Password);
        key->setText("synthetic connection");
        context->setChecked(false);
        QJsonObject config;
        for (const auto &collect : collectors)
            collect(config);
        QCOMPARE(config["vocabulary"].toObject(),
                 (QJsonObject{{"enabled", true}, {"save_context", false}}));
        connect->click();
        QVERIFY(key->text().isEmpty() && !key->isUndoAvailable());
        QCOMPARE(lastOfType("vocab_connect")["text"].toString(), QString("synthetic connection"));
        // The dialog's own Save takes a key along that is still in its field.
        QCOMPARE(drafts.size(), 1);
        QVERIFY(!drafts[0].typed());
        key->setText(" another connection ");
        QVERIFY(drafts[0].typed());
        drafts[0].enter();
        QVERIFY(key->text().isEmpty() && !drafts[0].typed());
        QCOMPARE(lastOfType("vocab_connect")["text"].toString(), QString("another connection"));
        QJsonObject state{{"type", "vocab_connection"},
                          {"state", "waiting"},
                          {"connected", true},
                          {"address", "https://study.example/api/vocab/sync"},
                          {"key_label", "Ranslator on the PC"},
                          {"words", 15},
                          {"waiting", 4},
                          {"next_try_seconds", 30},
                          {"refused", 1}};
        Vocabulary::receive(state);
        QCOMPARE(summary->textFormat(), Qt::PlainText);
        for (auto part :
             {"study.example (Ranslator on the PC)", "15", "waiting: 4", "30 s", "refused: 1"})
            QVERIFY(summary->text().contains(part));
        QVERIFY(!summary->text().contains("synthetic connection"));
        sync->click();
        QVERIFY(!lastOfType("vocab_sync").isEmpty());
        state["state"] = "key";
        state["text"] = "Renew the key";
        Vocabulary::receive(state);
        QVERIFY(!sync->isEnabled() && key->isEnabled());
        QVERIFY(summary->text().contains("Renew the key"));
        // It stands on the page that is open.
        QVERIFY(lastStatus.isEmpty());
        disconnect->click();
        QVERIFY(lastOfType("vocab_disconnect").isEmpty());
        disconnect->click();
        QVERIFY(!lastOfType("vocab_disconnect").isEmpty());
        Vocabulary::receive({{"type", "vocab_connection"}, {"state", "off"}});
        QVERIFY(disconnect->parentWidget()->isHidden());
        Vocabulary::receive(
            {{"type", "vocab_key_ends"}, {"key_expires_at", "2027-01-02T00:00:00Z"}});
        QVERIFY(lastStatus.contains("Renew"));
    }

    // Without the settings page nobody would see that the words wait here.
    void trouble_with_the_key_is_told_once() {
        QJsonObject state{{"type", "vocab_connection"},
                          {"connected", true},
                          {"state", "key"},
                          {"waiting", 3},
                          {"text", "The key is refused"}};
        const auto told = [&](const char *now) {
            lastStatus.clear();
            state["state"] = now;
            Vocabulary::receive(state);
            return lastStatus;
        };
        Vocabulary::receive({{"type", "vocab_connection"}, {"state", "off"}});
        QVERIFY(told("idle").isEmpty());
        QCOMPARE(told("key"), QString("The key is refused"));
        // It is tried again with every word that is saved.
        QVERIFY(told("syncing").isEmpty());
        QVERIFY(told("key").isEmpty());
        QVERIFY(told("idle").isEmpty());
        QCOMPARE(told("key"), QString("The key is refused"));
        // Settings were saved and closed with a key that turns out to be wrong.
        lastStatus.clear();
        Vocabulary::receive({{"type", "vocab_connection"},
                             {"state", "key"},
                             {"failed", true},
                             {"text", "This key is wrong"}});
        QCOMPARE(lastStatus, QString("This key is wrong"));
    }
};

QTEST_MAIN(VocabularyTests)
#include "vocabulary.moc"
