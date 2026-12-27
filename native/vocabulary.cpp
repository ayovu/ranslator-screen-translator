#include "vocabulary.hpp"
#include "i18n.hpp"
#include "modes.hpp"

#include <QtWidgets>

namespace {
#if RANSLATOR_ULTIMATE
class Connection;
#endif
struct Registry {
    QList<Vocabulary::SaveButton::Impl *> buttons;
#if RANSLATOR_ULTIMATE
    QList<Connection *> settings;
#endif
    int lastRequest = 0;
    // Words that were left before their id was known, by the number of the request that saves
    // them: the `vocab_complete` that waits for it.
    QHash<int, QJsonObject> unfinished;
#if RANSLATOR_ULTIMATE
    // The server refuses the key, and that was said.
    bool refused = false;
#endif
};
Registry &registry() {
    static Registry instance;
    return instance;
}
void send(QJsonObject message) {
    if (Modes::host().send)
        Modes::host().send(std::move(message));
}
void status(const QString &text) {
    if (Modes::host().status)
        Modes::host().status(text);
}
#if RANSLATOR_ULTIMATE
QString localTime(const QJsonValue &value) {
    const auto time = QDateTime::fromString(value.toString(), Qt::ISODate);
    return time.isValid() ? QLocale().toString(time.toLocalTime(), QLocale::ShortFormat)
                          : QString();
}

// The key goes straight to the core. It is never a field of the settings candidate.
class Connection : public QObject {
    QLabel *summary;
    QLineEdit *key;
    GlassButton *connectButton, *sync, *disconnectButton;
    bool confirming = false;

  public:
    explicit Connection(const Modes::SettingsPage &page)
        : QObject(), summary(page.help({})), key(new QLineEdit),
          connectButton(new GlassButton(UiText::tr("Connect"))),
          sync(new GlassButton(UiText::tr("Sync now"))),
          disconnectButton(new GlassButton(UiText::tr("Disconnect"))) {
        setParent(summary);
        registry().settings.append(this);
        summary->setTextFormat(Qt::PlainText);
        summary->setObjectName("vocabularyStatus");
        page.addWidget(summary);
        auto *entry = new QWidget;
        auto *line = new QHBoxLayout(entry);
        line->setContentsMargins(0, 0, 0, 0);
        key->setEchoMode(QLineEdit::Password);
        key->setObjectName("vocabularyKey");
        key->setAccessibleName(UiText::tr("Study connection"));
        key->setPlaceholderText(UiText::tr("Paste both lines from Study"));
        key->setMaxLength(4096);
        connectButton->setObjectName("vocabularyConnect");
        line->addWidget(key, 1);
        line->addWidget(connectButton);
        page.addWidget(entry);
        auto *actions = new QWidget;
        auto *row = new QHBoxLayout(actions);
        row->setContentsMargins(0, 0, 0, 0);
        sync->setObjectName("vocabularySync");
        disconnectButton->setObjectName("vocabularyDisconnect");
        row->addWidget(sync);
        row->addWidget(disconnectButton);
        row->addStretch();
        page.addWidget(actions);
        const auto enter = [this] {
            const auto text = key->text().trimmed();
            key->setText({});
            if (!text.isEmpty())
                send({{"type", "vocab_connect"}, {"text", text}});
        };
        connect(connectButton, &QPushButton::clicked, this, enter);
        // Study shows the lines once. Whoever presses Save instead of Connect means the same.
        page.drafts->append({[this] { return !key->text().trimmed().isEmpty(); }, enter});
        connect(key, &QLineEdit::returnPressed, connectButton, &QPushButton::click);
        connect(sync, &QPushButton::clicked, this, [] { send({{"type", "vocab_sync"}}); });
        connect(disconnectButton, &QPushButton::clicked, this, [this] {
            if (!confirming) {
                confirming = true;
                disconnectButton->setText(UiText::tr("Press again to disconnect"));
                QTimer::singleShot(5000, this, [this] { reset(); });
                return;
            }
            reset();
            key->setText({});
            send({{"type", "vocab_disconnect"}});
        });
        show({});
        send({{"type", "vocab_status"}});
    }
    ~Connection() override { registry().settings.removeAll(this); }
    void reset() {
        confirming = false;
        disconnectButton->setText(UiText::tr("Disconnect"));
    }
    void show(const QJsonObject &message) {
        const bool connected = message["connected"].toBool(),
                   checking = message["checking"].toBool();
        const auto state = message["state"].toString();
        QStringList lines;
        if (checking)
            lines << UiText::tr("Checking the key…");
        if (connected) {
            const auto host = QUrl(message["address"].toString()).host();
            const auto keyLabel = message["key_label"].toString().trimmed();
            lines << (keyLabel.isEmpty() ? UiText::tr("Connected to %1").arg(host)
                                         : UiText::tr("Connected to %1 (%2)").arg(host, keyLabel));
            if (state == "syncing")
                lines << UiText::tr("Syncing…");
            else if (state == "off")
                lines << UiText::tr("Sync is paused while saving is turned off.");
            const auto last = localTime(message["last_sync"]);
            if (!last.isEmpty())
                lines << UiText::tr("Last sync %1").arg(last);
            const auto end = localTime(message["key_expires_at"]);
            if (!end.isEmpty())
                lines << UiText::tr("Key expires %1").arg(end);
        } else {
            lines << UiText::tr("Your words stay on this computer.");
            reset();
        }
        lines << UiText::tr("Words saved: %1. Changes waiting: %2.")
                     .arg(message["words"].toInteger())
                     .arg(message["waiting"].toInteger());
        if (const auto refused = message["refused"].toInteger())
            lines << UiText::tr("Words the server refused: %1. They are still here.").arg(refused);
        for (const auto *field : {"text", "notice"})
            if (!message[field].toString().isEmpty())
                lines << message[field].toString();
        if (const auto seconds = message["next_try_seconds"].toInteger())
            lines << UiText::tr("Trying again in %1 s.").arg(seconds);
        summary->setText(lines.join('\n'));
        key->setEnabled(!checking);
        connectButton->setEnabled(!checking);
        sync->parentWidget()->setVisible(connected);
        sync->setEnabled(!checking && state != "key" && state != "syncing" && state != "off");
        disconnectButton->setEnabled(!checking);
    }
};
#endif
} // namespace

namespace Vocabulary {

class SaveButton::Impl : public QObject {
    SaveButton *button;
    Words::Word word;
    QMenu *menu;
    // A press may have been merged. Undo uses its original id, Remove the canonical one.
    QString saved, press, removed, pending;
    // The language of the translation that is on its way.
    QString expected;
    QJsonObject sent;
    int request = 0;
    bool known = false, refreshAfter = false;

    QJsonObject details() const {
        return {{"term", word.term},
                {"translation", word.translation},
                {"source", word.source},
                {"target", word.target},
                {"ipa", word.ipa},
                {"part_of_speech", word.partOfSpeech},
                {"definition", word.definition},
                {"context", word.context}};
    }
    void describe() {
        const bool kept = !saved.isEmpty(), undo = !removed.isEmpty();
        button->setProperty("glyph", undo ? "back" : kept ? "starred" : "star");
        button->setText(undo   ? UiText::tr("Undo")
                        : kept ? UiText::tr("Saved")
                               : UiText::tr("Save"));
        button->setAccessibleName(undo   ? UiText::tr("Undo removal")
                                  : kept ? UiText::tr("Saved word")
                                         : UiText::tr("Save this word"));
        button->setToolTip(button->accessibleName() + " (" +
                           QKeySequence(Qt::CTRL | Qt::Key_S).toString(QKeySequence::NativeText) +
                           ")");
        button->updateGeometry();
        button->update();
    }
    void ask(const QString &action, QJsonObject data = {}) {
        request = ++registry().lastRequest;
        pending = action;
        data["id"] = request;
        data["type"] = action;
        if (action != "vocab_find" && action != "vocab_save" && !data.contains("word_id"))
            data["word_id"] = saved;
        send(std::move(data));
    }
    void offer() {
        if (word.term.isEmpty() || busy())
            return;
        if (!removed.isEmpty()) {
            ask("vocab_restore", {{"word_id", removed}});
        } else if (saved.isEmpty()) {
            sent = details();
            ask("vocab_save", {{"word", sent}});
        } else {
            menu->clear();
            if (!press.isEmpty())
                menu->addAction(UiText::tr("Undo save"), this, [this] {
                    ask("vocab_remove", {{"word_id", press}, {"undo", true}});
                });
            menu->addAction(UiText::tr("Review again soon"), this,
                            [this] { ask("vocab_again", {{"context", word.context}}); });
            menu->addAction(
                known ? UiText::tr("Learn it again") : UiText::tr("I know this word"), this,
                [this] { ask("vocab_edit", {{"changes", QJsonObject{{"known", !known}}}}); });
            menu->addSeparator();
            menu->addAction(UiText::tr("Remove"), this, [this] { ask("vocab_remove"); });
            menu->popup(button->mapToGlobal(
                QPoint(button->width() - menu->sizeHint().width(), button->height())));
        }
    }
    bool busy() const { return !pending.isEmpty() && pending != "vocab_find"; }
    void fill() {
        // Only a word the owner just saved may acquire details as the lookup finishes.
        if (!busy() && pressed() && sent != details()) {
            sent = details();
            ask("vocab_edit", {{"fill", sent}});
        }
    }

  public:
    explicit Impl(SaveButton *button) : QObject(button), button(button), menu(new QMenu(button)) {
        // Without this its rounded corners stand in white ones.
        menu->setAttribute(Qt::WA_TranslucentBackground);
        connect(button, &QPushButton::clicked, this, [this] { offer(); });
        registry().buttons.append(this);
        describe();
    }
    ~Impl() override { registry().buttons.removeAll(this); }

    void setWord(const Words::Word &next) {
        const auto config = Modes::host().config ? Modes::host().config() : QJsonObject{};
        const bool show =
            !next.term.isEmpty() && config["vocabulary"].toObject()["enabled"].toBool(true);
        const auto differs = [](const QString &a, const QString &b) {
            return !a.isEmpty() && !b.isEmpty() && a != b;
        };
        const bool same = show && word.term == next.term && word.context == next.context &&
                          !differs(word.source, next.source) && !differs(word.target, next.target);
        const bool language = word.source != next.source || word.target != next.target;
        if (!same)
            leave();
        word = show ? next : Words::Word{};
        button->setVisible(show);
        if (same && (!language || !press.isEmpty() || busy())) {
            fill();
            return;
        }
        menu->close();
        pending.clear();
        press.clear();
        saved.clear();
        removed.clear();
        refreshAfter = false;
        request = 0;
        describe();
        if (show)
            find();
    }
    void expect(const QString &target) { expected = target; }
    void leave() {
        const auto target = std::exchange(expected, {});
        if (target.isEmpty() || !word.translation.isEmpty())
            return;
        QJsonObject message{{"type", "vocab_complete"},
                            {"term", word.term},
                            {"source", word.source},
                            {"target", target}};
        if (pending == "vocab_save")
            registry().unfinished.insert(request, message);
        else if (pressed()) {
            message["word_id"] = saved;
            send(std::move(message));
        }
    }
    bool pressed() const { return !press.isEmpty() && !saved.isEmpty(); }
    void find() {
        if (word.term.isEmpty())
            return;
        if (busy()) {
            refreshAfter = true;
            return;
        }
        ask("vocab_find", {{"term", word.term}, {"source", word.source}, {"target", word.target}});
    }
    void receive(const QJsonObject &message) {
        if (!request || message["id"].toInt() != request)
            return;
        const auto action = std::exchange(pending, {});
        request = 0;
        if (message["type"] != "vocab_error") {
            const auto before = saved;
            saved = message["saved"].toBool() ? message["word_id"].toString() : QString();
            known = message["known"].toBool();
            if (action == "vocab_remove" && saved.isEmpty())
                removed = before;
            if (!saved.isEmpty())
                removed.clear();
            if (action == "vocab_save" || action == "vocab_again")
                press = message["press"].toString();
            else if (action == "vocab_remove" || saved.isEmpty())
                press.clear();
            menu->close();
            describe();
            fill();
        }
        if (std::exchange(refreshAfter, false))
            find();
    }
};

SaveButton::SaveButton(QWidget *parent) : GlassButton({}, parent) {
    setObjectName("wordSave");
    setProperty("quiet", true);
    setFixedHeight(28);
    setCursor(Qt::PointingHandCursor);
    impl = std::make_unique<Impl>(this);
}
SaveButton::~SaveButton() = default;
void SaveButton::setWord(const Words::Word &word) { impl->setWord(word); }
void SaveButton::expect(const QString &target) { impl->expect(target); }
void SaveButton::leave() { impl->leave(); }
bool SaveButton::pressed() const { return impl->pressed(); }

#if RANSLATOR_ULTIMATE
// Without the settings page nobody sees that the words wait here, or that the lines entered last
// do not work. A refused key is told once.
static void tellTrouble(const QJsonObject &message) {
    if (!message["failed"].toBool()) {
        const auto state = message["state"].toString();
        // As long as an exchange runs, it says nothing about the key.
        if (state == "syncing" || message["checking"].toBool())
            return;
        if (std::exchange(registry().refused, state == "key") || state != "key")
            return;
    }
    if (registry().settings.isEmpty())
        status(message["text"].toString());
}
#endif

bool receive(const QJsonObject &message) {
    const auto type = message["type"].toString();
    if (!type.startsWith("vocab_"))
        return false;
#if RANSLATOR_ULTIMATE
    if (type == "vocab_connection") {
        for (auto *settings : std::as_const(registry().settings))
            settings->show(message);
        tellTrouble(message);
    } else if (type == "vocab_key_ends") {
        status(UiText::tr("Your Study key expires %1. Renew it in Study.")
                   .arg(localTime(message["key_expires_at"])));
    } else
#endif
        if (type == "vocab_word" || type == "vocab_error" || type == "vocab_changed") {
        // A failed save still matters after the popup has moved on to the next word.
        if (type == "vocab_error")
            status(message["text"].toString());
        auto unfinished = registry().unfinished.take(message["id"].toInt());
        if (type == "vocab_word" && !unfinished.isEmpty()) {
            unfinished["word_id"] = message["word_id"];
            send(std::move(unfinished));
        }
        for (auto *button : std::as_const(registry().buttons))
            if (type == "vocab_changed")
                button->find();
            else
                button->receive(message);
    }
    return true;
}

void addSettings(const Modes::SettingsPage &page, const QJsonObject &config) {
    const auto options = config["vocabulary"].toObject();
    page.addWidget(page.heading(UiText::tr("Vocabulary")));
    auto *show = new WrappingCheckBox(UiText::tr("Offer to save words"));
    show->setObjectName("vocabularyEnabled");
    show->setChecked(options["enabled"].toBool(true));
    page.addWidget(show);
    auto *context = new WrappingCheckBox(UiText::tr("Keep the sentence with the word"));
    context->setObjectName("vocabularyContext");
    context->setChecked(options["save_context"].toBool(true));
    page.addWidget(context);
    page.collectors->append([show, context](QJsonObject &candidate) {
        auto options = candidate["vocabulary"].toObject();
        options["enabled"] = show->isChecked();
        options["save_context"] = context->isChecked();
        candidate["vocabulary"] = options;
    });
#if RANSLATOR_ULTIMATE
    new Connection(page);
#endif
}
} // namespace Vocabulary
