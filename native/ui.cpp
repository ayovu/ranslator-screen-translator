#include "accessibility.hpp"
#include "actions.hpp"
#include "activation.hpp"
#include "autostart.hpp"
#include "backend_messages.hpp"
#include "background.hpp"
#include "capture.hpp"
#include "design.hpp"
#include "desktop.hpp"
#include "dictate.hpp"
#include "dictionary.hpp"
#include "file_chooser.hpp"
#include "gnome.hpp"
#include "history.hpp"
#include "i18n.hpp"
#include "language_picker.hpp"
#include "modes.hpp"
#include "placement.hpp"
#include "portal.hpp"
#include "reader.hpp"
#include "search_panel.hpp"
#include "shortcut_recorder.hpp"
#include "timing.hpp"
#include "vocabulary.hpp"
#include "words.hpp"
#include "x11.hpp"
#ifdef Q_OS_MACOS
#include "macos.hpp"
#endif
#ifdef Q_OS_LINUX
#include "kwin_screenshot.hpp"
#endif
#include <QImageReader>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QNetworkProxy>
#include <QTemporaryDir>
#include <QtWidgets>
#include <cmath>
#include <limits>
#include <memory>
#if defined(Q_OS_UNIX) && !defined(Q_OS_LINUX)
#include <cerrno>
#include <signal.h>
#endif
#ifdef HAVE_KGLOBALACCEL
#include <KGlobalAccel>
#include <KGlobalShortcutInfo>
#endif
#ifdef Q_OS_UNIX
#include <QSocketNotifier>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using Callback = void (*)(const char *);
static Callback callback = nullptr;
using ProxyCredsFn = bool (*)(char *, size_t, char *, size_t);
static ProxyCredsFn rustProxyCredentials = nullptr;
extern "C" void ranslator_ui_set_proxy_credentials(ProxyCredsFn fn) {
    rustProxyCredentials = fn;
}
// Configures Qt's application proxy (used by Qt WebEngine) from config["network"].
// Credentials are never placed in UI config; WebEngine fetches them on demand via
// proxyAuthenticationRequired -> ranslator_proxy_credentials.
static void applyQtProxy(const QJsonObject &config) {
    const auto net = config["network"].toObject();
    const auto mode = net["proxy_mode"].toString("system");
    if (mode == "none") {
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        return;
    }
    if (mode == "manual") {
        const QUrl url(net["proxy_url"].toString().trimmed());
        const auto scheme = url.scheme().toLower();
        if (!url.host().isEmpty()) {
            const auto type = (scheme == "socks5" || scheme == "socks5h" || scheme == "socks" ||
                               scheme == "socks4" || scheme == "socks4a")
                                  ? QNetworkProxy::Socks5Proxy
                                  : QNetworkProxy::HttpProxy;
            const quint16 port =
                static_cast<quint16>(url.port(type == QNetworkProxy::Socks5Proxy ? 1080 : 8080));
            QNetworkProxy proxy(type, url.host(), port);
            const auto user = net["proxy_username"].toString();
            if (!user.isEmpty())
                proxy.setUser(user);
            QNetworkProxy::setApplicationProxy(proxy);
            return;
        }
    }
    QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::DefaultProxy));
}
static void send(QJsonObject value) {
    auto bytes = QJsonDocument(value).toJson(QJsonDocument::Compact);
    if (callback)
        callback(bytes.constData());
}
static void action(const QString &id) { send({{"type", "action"}, {"action", id}}); }
// Quitting closes every window; Settings must not ask about unsaved edits then, or the prompt
// would cancel the quit after the controller has already stopped.
static bool quitting = false;
static void quitApplication() {
    quitting = true;
    qApp->quit();
}
#ifdef Q_OS_UNIX
// SIGTERM (logout, `kill`), SIGINT (Ctrl+C) and SIGHUP (a closed terminal) quit like Quit in the
// tray menu, so the screenshot folder and the instance lock are cleaned up and the core stops
// its work. The handler only writes a byte; the event loop quits. A second signal while
// quitting ends the process at once, as without a handler.
static int quitSignalPipe[2] = {-1, -1};
static volatile sig_atomic_t quitSignals = 0;
static void onQuitSignal(int signal) {
    if (quitSignals++ > 0) {
        ::signal(signal, SIG_DFL);
        ::raise(signal);
        return;
    }
    const int saved = errno;
    const char byte = 1;
    [[maybe_unused]] const auto written = ::write(quitSignalPipe[1], &byte, 1);
    errno = saved;
}
static void quitOnSignals() {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, quitSignalPipe) != 0)
        return;
    for (const int end : quitSignalPipe)
        ::fcntl(end, F_SETFD, FD_CLOEXEC);
    ::fcntl(quitSignalPipe[1], F_SETFL, O_NONBLOCK);
    auto *notifier = new QSocketNotifier(quitSignalPipe[0], QSocketNotifier::Read, qApp);
    QObject::connect(notifier, &QSocketNotifier::activated, qApp, [notifier] {
        char byte;
        [[maybe_unused]] const auto read = ::read(quitSignalPipe[0], &byte, 1);
        notifier->setEnabled(false);
        send({{"type", "quit"}});
        quitApplication();
    });
    struct sigaction action = {};
    action.sa_handler = onQuitSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    for (const int signal : {SIGTERM, SIGINT, SIGHUP}) {
        struct sigaction previous = {};
        // A signal ignored by whoever started Ranslator (nohup) stays ignored.
        if (::sigaction(signal, nullptr, &previous) == 0 && previous.sa_handler == SIG_IGN)
            continue;
        ::sigaction(signal, &action, nullptr);
    }
}
#endif
// Settings → Restart now starts a new process with the old one's process ID in this variable
// (src/main.rs takes it out of the environment and passes it on as "_restart_after"). The new
// process tells the old instance that it runs, so the old one quits, and waits until the old
// process has exited before it takes the single-instance lock: handing its launch to the old
// instance, as a second `ranslator` normally does, would end the restart. Waiting for the exit
// (not only for the socket) also leaves the old process's shortcut grabs, tray item, portal
// session and settings writes finished before the new one starts.
static const char restartVariable[] = "RANSLATOR_RESTART_AFTER";
// How long the old instance waits for the new one to report, and the new one for the old to exit.
static int restartReportTimeout = 15000;
static constexpr int restartExitTimeout = 30000;
// This process's command-line options, for Restart now.
static QStringList startupArguments;
// RANSLATOR_UI_LANGUAGE was set by the user, so it wins over the setting even after a restart;
// otherwise it was set from the saved interface language and the new process must not inherit it.
static bool interfaceLanguageFromEnvironment = false;
static bool interfaceLanguageFromSettings = false;
static std::function<bool(const QUrl &)> openExternalUrl = [](const QUrl &url) {
    return Desktop::openUrl(url);
};
static bool isAllowedReleaseUrl(const QString &url) {
    static const QString prefix =
        QStringLiteral("https://github.com/ayovu/ranslator-screen-translator/releases/");
    const QString trimmed = url.trimmed();
    if (trimmed.size() > 512 || !trimmed.startsWith(prefix))
        return false;
    const QString tail = trimmed.mid(prefix.size());
    if (tail.isEmpty() || tail.contains("..") || trimmed.contains('@'))
        return false;
    for (const QChar ch : trimmed)
        if (ch.isSpace() || ch.unicode() < 0x20 || ch.unicode() == 0x7f)
            return false;
    return true;
}
// Whether process `pid` has exited. A zombie counts: it has released everything it held.
static bool processExited(qint64 pid) {
#if defined(Q_OS_LINUX)
    QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!stat.open(QIODevice::ReadOnly))
        return true;
    const auto fields = stat.readAll();
    // The command name in parentheses may contain spaces; the state follows it.
    const auto end = fields.lastIndexOf(')');
    return end < 0 || fields.mid(end + 2, 1) == "Z";
#elif defined(Q_OS_UNIX)
    return ::kill(pid_t(pid), 0) != 0 && errno == ESRCH;
#else
    Q_UNUSED(pid);
    return true;
#endif
}
static QLabel *label(const QString &text, const QString &name = {}) {
    auto *l = new QLabel(text);
    l->setObjectName(name);
    l->setTextFormat(Qt::PlainText);
    return l;
}
static QPushButton *button(const QString &text, const QString &name = {}) {
    auto *b = new GlassButton(text);
    b->setObjectName(name);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}
static QPushButton *iconButton(const QString &glyph, const QString &name) {
    auto *b = button("");
    b->setProperty("glyph", glyph);
    b->setProperty("quiet", true);
    b->setFixedSize(34, 34);
    b->setAccessibleName(name);
    b->setToolTip(name);
    return b;
}
#ifdef HAVE_KGLOBALACCEL
static bool shortcutConflict(const QKeySequence &key) {
    const auto owners = KGlobalAccel::globalShortcutsByKey(key);
    for (const auto &owner : owners)
        if (owner.componentUniqueName() != "ranslator")
            return true;
    return false;
}
#endif
static bool modifierOnly(const QString &sequence) {
    for (const auto &part : sequence.split('+'))
        if (!QStringList{"Ctrl", "Control", "Alt", "Shift", "Meta", "Super"}.contains(
                part.trimmed(), Qt::CaseInsensitive))
            return false;
    return !sequence.trimmed().isEmpty();
}
// Every language selector (window, quick popup, snapshot cards, Settings) is the same
// searchable picker; see language_picker.hpp.
static QComboBox *languages(bool source) {
    auto *box = new LanguagePicker(source);
    box->setMinimumWidth(170);
    box->setToolTip(UiText::tr("Type to search by name or ISO code, or choose from the list."));
    box->setAccessibleName(source ? UiText::tr("Source language")
                                  : UiText::tr("Translation language"));
    if (auto *edit = box->lineEdit())
        // A name wider than a compact field shows its beginning, not its scrolled-off end.
        QObject::connect(edit, &QLineEdit::textChanged, edit, [edit] {
            if (!edit->hasFocus())
                edit->setCursorPosition(0);
        });
    return box;
}
static QString languageValue(QComboBox *box) {
    return box->currentIndex() >= 0 && box->currentText() == box->itemText(box->currentIndex())
               ? box->currentData().toString()
               : box->currentText().trimmed();
}
static void setLanguage(QComboBox *box, const QString &value) {
    if (auto *picker = qobject_cast<LanguagePicker *>(box)) {
        picker->setValue(value);
        return;
    }
    int index = box->findData(value);
    if (index >= 0)
        box->setCurrentIndex(index);
    else
        box->setEditText(value);
}
static void compactLanguage(QComboBox *box, const QString &name) {
    box->setObjectName(name);
    box->setProperty("compactLanguage", true);
    box->setMinimumWidth(90);
    box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    box->setMinimumContentsLength(8);
    box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
}
// Two compact pickers share their row by what they show, so a short "Auto · ZH" leaves room for
// a long target such as "Auto · Chinese (Simplified)". 36 px is the field's frame, padding and
// arrow.
static void shareRoute(QBoxLayout *row, QComboBox *source, QComboBox *target) {
    for (auto *box : {source, target})
        row->setStretchFactor(
            box, box->lineEdit()->fontMetrics().horizontalAdvance(box->currentText()) + 36);
}
static QString translatedRoute(QComboBox *source, const QJsonObject &value) {
    const QString detected = value["source"].toString();
    const bool automatic = languageValue(source) == "auto";
    const bool known = !detected.isEmpty() && detected != "auto";
    if (automatic) {
        const QSignalBlocker blocker(source);
        source->setItemText(0, known ? UiText::tr("Auto · %1").arg(detected.toUpper())
                                     : UiText::tr("Auto"));
        source->setToolTip(
            known ? UiText::tr("Detected source: %1. Choose a language to correct this estimate.")
                        .arg(detected.toUpper())
                  : UiText::tr("Detect the source language, or choose it yourself."));
    }
    return (automatic && known ? UiText::tr("Detected %1 → %2") : UiText::tr("%1 → %2"))
        .arg(known ? detected.toUpper() : UiText::tr("Auto"), value["target"].toString().toUpper());
}
// The translator and the quick popup name languages in full ("Chinese → English"); compact
// pickers and chips keep codes.
static QString languageName(const QString &code) {
    const auto *entry = Languages::find(code);
    return entry ? entry->localized : code.toUpper();
}
static QString routeText(const QString &source, const QString &target) {
    return UiText::tr("%1 → %2").arg(languageName(source), languageName(target));
}
// Whether a reply went into another language than the one requested ("de", answered in "en");
// a regional variant of the requested language ("zh", answered in "zh-CN") does not count.
static bool otherLanguage(const QString &requested, const QString &answered) {
    const auto base = [](const QString &code) {
        return code.section('-', 0, 0).section('_', 0, 0).toLower();
    };
    return !requested.isEmpty() && requested != "auto" && !answered.isEmpty() &&
           answered != "auto" && base(requested) != base(answered);
}
// A failed translation reads as one plain sentence; the whole message stays in the tooltip.
static QString firstSentence(const QString &message) {
    auto text = message.trimmed().section('\n', 0, 0).trimmed();
    static const QRegularExpression end(QStringLiteral("[.!?。](\\s|$)"));
    const auto match = end.match(text);
    if (match.hasMatch())
        text = text.left(match.capturedStart() + 1);
    return text.size() > 160 ? text.left(157).trimmed() + QStringLiteral("…") : text;
}

// The error row shared by the translator and the quick popup: what went wrong, in the error
// colour, and the two ways out of it.
class TranslationError : public QWidget {
    QLabel *text;

  public:
    QPushButton *retry, *provider;
    TranslationError(const QString &retryName, QWidget *parent = nullptr) : QWidget(parent) {
        setObjectName("translationErrorRow");
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 2, 0, 2);
        layout->setSpacing(8);
        text = label({}, "translationError");
        text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(text);
        auto *actions = new QHBoxLayout;
        actions->setSpacing(6);
        retry = button(UiText::tr("Retry"), "translationRetry");
        retry->setAccessibleName(retryName);
        retry->setProperty("glyph", "loop");
        provider = button(UiText::tr("Change provider…"), "translationProvider");
        provider->setToolTip(UiText::tr("Open Settings → Translation"));
        for (auto *action : {retry, provider}) {
            action->setFixedHeight(32);
            actions->addWidget(action);
        }
        actions->addStretch();
        layout->addLayout(actions);
        // Never squeezed below its text and buttons; the result area gives way instead.
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
        hide();
    }
    // Called when the row is shown or hidden, so the result area can make room for it.
    std::function<void(bool)> visibilityChanged;
    void setVisible(bool visible) override {
        QWidget::setVisible(visible);
        if (visibilityChanged)
            visibilityChanged(visible);
    }
    void showMessage(const QString &message) {
        text->setText(firstSentence(message));
        text->setToolTip(message);
        text->setAccessibleName(message);
        show();
    }
};

// Settings is its own top-level window: a transient of the (often hidden) translator would make
// KWin raise the translator together with it. Closing with unsaved edits asks first.
class SettingsDialog : public GlassDialog {
  protected:
    void showEvent(QShowEvent *event) override {
        if (auto *handle = windowHandle())
            handle->setTransientParent(nullptr);
        GlassDialog::showEvent(event);
    }

  public:
    using GlassDialog::GlassDialog;
    // Returns false to keep the dialog open.
    std::function<bool()> confirmClose;
    void reject() override {
        if (!quitting && confirmClose && !confirmClose())
            return;
        GlassDialog::reject();
    }
};

class NumberField : public QSpinBox {
    void insetText() { lineEdit()->setTextMargins(12, 0, 2, 0); }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        QSpinBox::resizeEvent(event);
        insetText();
    }
    void showEvent(QShowEvent *event) override {
        QSpinBox::showEvent(event);
        insetText();
    }

  public:
    NumberField() { insetText(); }
};

// The rows of a settings page from the top: each caption with its field, check boxes and hints,
// kept together when provider-specific rows hide. A box layout, not QFormLayout: QFormLayout
// keeps one set of wrapped-text heights for two widths, and laid a hint that gained a line out
// at its old height, under the row below it. Nothing in a row may make the page wider than its
// window: captions wrap, a long choice in a list ends in "…", and the check boxes are
// WrappingCheckBox.
class SettingsForm : public QVBoxLayout {
    QHash<QWidget *, QWidget *> rows;
    static void fitNarrowSpace(QWidget *widget) {
        auto boxes = widget->findChildren<QComboBox *>();
        boxes << qobject_cast<QComboBox *>(widget);
        for (auto *box : std::as_const(boxes))
            if (auto *glass = dynamic_cast<GlassComboBox *>(box))
                glass->fitNarrowSpace();
    }

  public:
    explicit SettingsForm(QWidget *parent) : QVBoxLayout(parent) {
        setSpacing(8);
        // Rows keep their own heights; the rest of a short page stays empty below them.
        addStretch(1);
    }
    void addRow(QWidget *widget) { insertRow(count() - 1, widget); }
    void insertRow(int index, QWidget *widget) {
        fitNarrowSpace(widget);
        insertWidget(index, widget);
    }
    void addRow(const QString &title, QWidget *field) {
        auto *row = new QWidget;
        auto *layout = new QVBoxLayout(row);
        layout->setContentsMargins(0, 10, 0, 6);
        layout->setSpacing(7);
        auto *caption = label(title, "fieldLabel");
        caption->setWordWrap(true);
        caption->setBuddy(field);
        fitNarrowSpace(field);
        layout->addWidget(caption);
        layout->addWidget(field);
        if (qobject_cast<QSpinBox *>(field))
            field->setMaximumWidth(190);
        rows.insert(field, row);
        addRow(row);
    }
    void setRowVisible(QWidget *field, bool visible) {
        rows.value(field, field)->setVisible(visible);
    }
};

// Credential input that never displays stored secrets back to the UI. When a secret is already
// stored (in the system keyring or opt-in plaintext), it shows the storage status alongside
// Replace and Clear controls; otherwise it presents a masked password input.
class SecretField final : public QWidget {
  public:
    QLineEdit *edit = nullptr;
    QLabel *status = nullptr;
    QPushButton *replaceButton = nullptr;
    QPushButton *clearButton = nullptr;
    QPushButton *cancelButton = nullptr;
    QWidget *statusRow = nullptr;
    QWidget *editRow = nullptr;
    QString storage = "none";
    QString action = "keep";
    std::function<void()> changed;
    std::function<void()> editingFinished;

    SecretField(const QString &prefix, const QString &placeholder, QWidget *parent = nullptr)
        : QWidget(parent) {
        setObjectName(prefix + "Field");
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(6);

        statusRow = new QWidget;
        auto *statusLayout = new QVBoxLayout(statusRow);
        statusLayout->setContentsMargins(0, 0, 0, 0);
        statusLayout->setSpacing(6);
        status = label("", "muted");
        status->setObjectName(prefix + "Status");
        status->setWordWrap(true);
        statusLayout->addWidget(status);
        auto *actions = new QHBoxLayout;
        actions->setContentsMargins(0, 0, 0, 0);
        actions->setSpacing(8);
        replaceButton = button(UiText::tr("Replace"));
        replaceButton->setObjectName(prefix + "Replace");
        replaceButton->setFixedHeight(32);
        clearButton = button(UiText::tr("Clear"));
        clearButton->setObjectName(prefix + "Clear");
        clearButton->setFixedHeight(32);
        cancelButton = button(UiText::tr("Cancel"));
        cancelButton->setObjectName(prefix + "Cancel");
        cancelButton->setFixedHeight(32);
        actions->addWidget(replaceButton);
        actions->addWidget(clearButton);
        actions->addStretch();
        statusLayout->addLayout(actions);
        layout->addWidget(statusRow);

        editRow = new QWidget;
        auto *editLayout = new QHBoxLayout(editRow);
        editLayout->setContentsMargins(0, 0, 0, 0);
        editLayout->setSpacing(8);
        edit = new QLineEdit;
        edit->setObjectName(prefix);
        edit->setEchoMode(QLineEdit::Password);
        edit->setPlaceholderText(placeholder);
        editLayout->addWidget(edit, 1);
        editLayout->addWidget(cancelButton);
        layout->addWidget(editRow);

        connect(replaceButton, &QPushButton::clicked, this, [this] {
            action = "set";
            edit->clear();
            sync();
            edit->setFocus();
            if (changed)
                changed();
        });
        connect(clearButton, &QPushButton::clicked, this, [this] {
            if (action == "clear") {
                action = "keep";
            } else {
                action = "clear";
                edit->clear();
            }
            sync();
            if (changed)
                changed();
        });
        connect(cancelButton, &QPushButton::clicked, this, [this] {
            action = "keep";
            edit->clear();
            sync();
            if (changed)
                changed();
        });
        connect(edit, &QLineEdit::textChanged, this, [this](const QString &text) {
            if (suppress)
                return;
            if (storage == "none")
                action = text.isEmpty() ? "keep" : "set";
            else if (action != "set")
                action = "set";
            if (changed)
                changed();
        });
        connect(edit, &QLineEdit::editingFinished, this, [this] {
            if (!suppress && editingFinished)
                editingFinished();
        });
        sync();
    }

    bool stored() const { return storage == "keyring" || storage == "plaintext"; }

    void setState(const QString &newStorage, const QString &newAction, const QString &draftValue) {
        suppress = true;
        storage = newStorage.isEmpty() ? QStringLiteral("none") : newStorage;
        action = newAction.isEmpty() ? QStringLiteral("keep") : newAction;
        if (!stored() && action == "clear")
            action = "keep";
        edit->setText(action == "set" ? draftValue : QString());
        sync();
        suppress = false;
    }

    QString currentAction() const {
        if (action == "set" && edit->text().isEmpty())
            return "keep";
        return action;
    }

    QString draftValue() const { return action == "set" ? edit->text() : QString(); }

    QJsonObject exportUpdate() const {
        const auto effective = currentAction();
        if (effective == "set")
            return QJsonObject{{"action", "set"}, {"value", edit->text()}};
        if (effective == "clear")
            return QJsonObject{{"action", "clear"}};
        return QJsonObject{{"action", "keep"}};
    }

    void sync() {
        const bool hasStored = stored();
        if (!hasStored) {
            statusRow->hide();
            editRow->show();
            cancelButton->hide();
            return;
        }
        if (action == "set") {
            statusRow->hide();
            editRow->show();
            cancelButton->setText(UiText::tr("Cancel"));
            cancelButton->show();
        } else if (action == "clear") {
            editRow->hide();
            statusRow->show();
            status->setText(UiText::tr("Will be removed when saved."));
            replaceButton->hide();
            clearButton->setText(UiText::tr("Undo"));
            clearButton->show();
        } else {
            editRow->hide();
            statusRow->show();
            status->setText(storage == "keyring"
                                ? UiText::tr("Saved in system keyring")
                                : UiText::tr("Saved in config file (unencrypted)"));
            replaceButton->show();
            clearButton->setText(UiText::tr("Clear"));
            clearButton->show();
        }
    }

  private:
    bool suppress = false;
};

// A Tesseract model code ("deu", "chi_sim", "srp_latn") named in the interface language. A code
// Ranslator cannot name keeps `fallback` (the pack catalog's English name), else the code.
static QString ocrLanguageName(const QString &code, const QString &fallback = {}) {
    auto rest = code.toLower();
    if (rest == "equ")
        return UiText::tr("Math equations");
    enum { Plain, Vertical, Latin, Cyrillic, Fraktur, Historical } variant = Plain;
    if (rest.endsWith("_vert")) {
        rest.chop(5);
        variant = Vertical;
    }
    // Codes that are not ISO 639-2/3, and historical models.
    static const QHash<QString, QPair<QString, int>> special{
        {"chi_sim", {"zh", Plain}},      {"chi_tra", {"zh-TW", Plain}},
        {"frk", {"de", Fraktur}},        {"enm", {"en", Historical}},
        {"frm", {"fr", Historical}},     {"grc", {"el", Historical}},
        {"kmr", {"ku", Plain}},          {"ita_old", {"it", Historical}},
        {"spa_old", {"es", Historical}}, {"kat_old", {"ka", Historical}}};
    QString iso;
    if (const auto found = special.constFind(rest); found != special.cend()) {
        iso = found->first;
        if (found->second != Plain)
            variant = decltype(variant)(found->second);
    } else {
        const auto parts = rest.split('_');
        iso = Languages::resolve(parts.first());
        const auto suffix = parts.value(1);
        if (suffix == "latn")
            variant = Latin;
        else if (suffix == "cyrl")
            variant = Cyrillic;
        else if (suffix == "frak")
            variant = Fraktur;
        else if (suffix == "old")
            variant = Historical;
        else if (parts.size() > 1)
            iso.clear(); // An unknown model variant keeps its own name.
    }
    const auto *entry = iso.isEmpty() ? nullptr : Languages::find(iso);
    if (!entry)
        return fallback.isEmpty() ? code : fallback;
    switch (variant) {
    case Vertical:
        return UiText::tr("%1 (vertical)").arg(entry->localized);
    case Latin:
        return UiText::tr("%1 (Latin)").arg(entry->localized);
    case Cyrillic:
        return UiText::tr("%1 (Cyrillic)").arg(entry->localized);
    case Fraktur:
        return UiText::tr("%1 (Fraktur)").arg(entry->localized);
    case Historical:
        return UiText::tr("%1 (historical)").arg(entry->localized);
    case Plain:
        break;
    }
    return entry->localized;
}

// How to install Tesseract models that Ranslator cannot download itself, on this system.
static QString ocrInstallHint(const QStringList &codes) {
#ifdef Q_OS_MACOS
    Q_UNUSED(codes);
    return UiText::tr("Install them with Homebrew: %1").arg("brew install tesseract-lang");
#else
    const auto folder = UiText::tr("Or put their .traineddata files in a folder and choose it as "
                                   "the custom model directory below.");
    // Flatpak, Snap and AppImage builds do not read system packages installed later.
    if (!qEnvironmentVariableIsEmpty("FLATPAK_ID") || QFile::exists("/.flatpak-info") ||
        !qEnvironmentVariableIsEmpty("SNAP") || !qEnvironmentVariableIsEmpty("APPIMAGE"))
        return UiText::tr("Put their .traineddata files in a folder and choose it as the custom "
                          "model directory below.");
    QStringList systems;
    QFile release("/etc/os-release");
    if (release.open(QIODevice::ReadOnly))
        for (const auto &line : QString::fromUtf8(release.readAll()).split('\n'))
            if (line.startsWith("ID=") || line.startsWith("ID_LIKE="))
                systems += line.section('=', 1).remove('"').split(' ', Qt::SkipEmptyParts);
    QStringList packages;
    QString command;
    for (const auto &code : codes) {
        if (systems.contains("arch")) {
            command = "sudo pacman -S";
            packages << "tesseract-data-" + code.toLower();
        } else if (systems.contains("debian") || systems.contains("ubuntu")) {
            command = "sudo apt install";
            packages << "tesseract-ocr-" + code.toLower().replace('_', '-');
        } else if (systems.contains("fedora") || systems.contains("rhel")) {
            command = "sudo dnf install";
            packages << "tesseract-langpack-" + code.toLower();
        }
    }
    if (command.isEmpty())
        return UiText::tr("Install your distribution's Tesseract language packages for them.") +
               ' ' + folder;
    // The command ends its line, so it is never read as running into the next sentence.
    return UiText::tr("Install them with: %1").arg(command + ' ' + packages.join(' ')) + '\n' +
           folder;
#endif
}

// Under the OCR languages when chosen models are missing: one calm line that names them, with
// Download and How to install beside it, or under it when they do not fit beside it. The install
// command stays folded until asked for, so on its own the notice is at most two lines tall; a
// summary too long for its line ends in "…" and is whole in its tooltip.
class OcrNotice : public QWidget {
    QLabel *summary, *details;
    QPushButton *download, *guide;
    QString fullSummary;
    static constexpr int glyph = 16, gap = 8, spacing = 2, actionHeight = 28;

    QList<QPushButton *> actions() const {
        QList<QPushButton *> list;
        for (auto *action : {download, guide})
            if (!action->isHidden())
                list << action;
        return list;
    }
    int actionsWidth() const {
        int width = 0;
        for (auto *action : actions())
            width += action->sizeHint().width() + (width ? spacing : 0);
        return width;
    }
    // The summary on one line of `width`, ending in "…" when it is longer.
    QString line(int width) const {
        return summary->fontMetrics().elidedText(fullSummary, Qt::ElideRight, std::max(1, width));
    }
    // Places the parts for `width` (only measures without `apply`); returns the height.
    int arrange(int width, bool apply) {
        const auto metrics = summary->fontMetrics();
        const int left = glyph + gap, column = std::max(1, width - left);
        const auto buttons = actions();
        const int actionsSpan = actionsWidth();
        const int textWidth = metrics.horizontalAdvance(fullSummary);
        const bool beside = buttons.isEmpty() || textWidth + gap + actionsSpan <= column;
        const int row = std::max(metrics.height(), buttons.isEmpty() ? 0 : actionHeight);
        int height = row;
        QRect text(left, (row - metrics.height()) / 2, column, metrics.height());
        int x = width - actionsSpan, y = (row - actionHeight) / 2;
        if (!beside) {
            // The actions on the second line, their labels under the summary's first letter.
            height = metrics.height() + 2 + actionHeight;
            text.moveTop(0);
            x = left - 16;
            y = metrics.height() + 2;
        } else if (!buttons.isEmpty()) {
            text.setWidth(column - actionsSpan - gap);
        }
        if (apply) {
            glyphTop = text.top() + (metrics.height() - glyph) / 2;
            summary->setText(line(text.width()));
            summary->setGeometry(text);
            for (auto *action : buttons) {
                action->setGeometry(x, y, action->sizeHint().width(), actionHeight);
                x += action->sizeHint().width() + spacing;
            }
        }
        if (!details->isHidden()) {
            const int top = height + 4, tall = details->heightForWidth(column);
            if (apply)
                details->setGeometry(left, top, column, tall);
            height = top + tall;
        }
        return height;
    }
    // Where the glyph is drawn: centred on the summary's line.
    int glyphTop = 0;

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        Design::drawGlyph(painter, "notice", QRectF(0, glyphTop, glyph, glyph),
                          Design::warningColor(), false);
    }
    void resizeEvent(QResizeEvent *) override { arrange(width(), true); }
    // The parts have no layout: a font or text change of theirs asks for a new arrangement.
    bool event(QEvent *event) override {
        if (event->type() == QEvent::LayoutRequest) {
            updateGeometry();
            arrange(width(), true);
        }
        return QWidget::event(event);
    }

  public:
    std::function<void()> downloadRequested;
    OcrNotice() {
        setObjectName("ocrMissingNotice");
        auto policy = sizePolicy();
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
        summary = label({}, "ocrMissingSummary");
        summary->setParent(this);
        summary->setStyleSheet("font-size: 12px;");
        download = button(UiText::tr("Download…"), "ocrDownloadMissing");
        guide = button(UiText::tr("How to install"), "ocrInstallGuide");
        guide->setCheckable(true);
        guide->setProperty("toggle", true);
        guide->setProperty("dropdown", true);
        for (auto *action : {download, guide}) {
            action->setParent(this);
            action->setProperty("quiet", true);
            action->setStyleSheet("font-size: 12px;");
            action->setFixedHeight(actionHeight);
        }
        details = label({}, "ocrInstallHint");
        details->setParent(this);
        details->setProperty("muted", true);
        details->setWordWrap(true);
        details->setTextInteractionFlags(Qt::TextSelectableByMouse);
        details->hide();
        connect(download, &QPushButton::clicked, this, [this] {
            if (downloadRequested)
                downloadRequested();
        });
        connect(guide, &QPushButton::toggled, this, [this](bool open) {
            details->setVisible(open);
            updateGeometry();
            arrange(width(), true);
        });
    }
    // `names` are every missing language; `downloadable` the ones Ranslator can download, and
    // `install` how to install the others (empty when there are none). `why` is the whole story,
    // for the tooltip and screen readers.
    void setMissing(const QStringList &names, const QStringList &downloadable,
                    const QString &install, const QString &why) {
        fullSummary = UiText::tr("Not installed: %1").arg(names.join(", "));
        summary->setToolTip(why);
        setAccessibleName(fullSummary);
        setAccessibleDescription(why);
        download->setVisible(!downloadable.isEmpty());
        download->setAccessibleName(UiText::tr("Download %1").arg(downloadable.join(", ")));
        download->setToolTip(download->accessibleName());
        guide->setVisible(!install.isEmpty());
        if (install.isEmpty())
            guide->setChecked(false);
        details->setText(install);
        updateGeometry();
        arrange(width(), true);
        update();
    }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override {
        return const_cast<OcrNotice *>(this)->arrange(width, false);
    }
    QSize sizeHint() const override {
        const int width = glyph + gap + summary->fontMetrics().horizontalAdvance(fullSummary) +
                          gap + actionsWidth();
        return {width, heightForWidth(width)};
    }
    QSize minimumSizeHint() const override {
        const int width = glyph + gap + std::max(actionsWidth() - 16, 60);
        return {width, heightForWidth(width)};
    }
};

// Settings → Text recognition → OCR languages: the chosen Tesseract languages in recognition
// order, each named in the interface language with whether its model is installed. Languages
// are added with the checkbox list of Choose installed languages; the order changes here. The
// saved value stays Tesseract's own "eng+deu".
class OcrLanguagesField : public GlassSurface {
    QStringList chosen;
    // Each code's entry from the last `packs_list`: installed, downloadable, name.
    QHash<QString, QJsonObject> packs;
    bool listed = false;
    QVBoxLayout *rows;
    // The order hint while every model is installed; the notice while some are missing.
    QLabel *note;
    OcrNotice *notice;
    QList<QPointer<QWidget>> rowWidgets;

    void rebuild() {
        for (const auto &row : std::as_const(rowWidgets))
            if (row) {
                // Out of the layout now: a row's own button may still be handling its click.
                rows->removeWidget(row);
                row->hide();
                row->deleteLater();
            }
        rowWidgets.clear();
        QStringList missingNames, downloadable, absent;
        for (int index = 0; index < chosen.size(); ++index) {
            const auto code = chosen[index];
            const auto pack = packs.value(code);
            const auto name = ocrLanguageName(code, pack["name"].toString());
            auto *row = new QWidget;
            row->setObjectName("ocrLanguage_" + code);
            auto *line = new QHBoxLayout(row);
            line->setContentsMargins(12, 2, 4, 2);
            line->setSpacing(8);
            auto *number = label(QString::number(index + 1), "muted");
            number->setFixedWidth(18);
            line->addWidget(number);
            auto *title = label(name == code ? code : name + " · " + code);
            title->setToolTip(pack["path"].toString());
            // A long name takes a second line rather than widening the page.
            title->setWordWrap(true);
            line->addWidget(title, 1);
            const bool installed = pack["installed"].toBool();
            if (listed && installed) {
                line->addWidget(label(UiText::tr("Installed"), "muted"));
            } else if (listed) {
                // The notice under the list offers the download or the install command.
                missingNames << name;
                if (pack["downloadable"].toBool())
                    downloadable << name;
                else
                    absent << code;
                auto *missing = label(UiText::tr("Not installed"));
                missing->setObjectName("ocrMissing_" + code);
                missing->setStyleSheet(
                    QString("color: %1; font-size: 12px;").arg(Design::warningColor().name()));
                line->addWidget(missing);
            }
            auto *up = button(QStringLiteral("↑"));
            up->setProperty("quiet", true);
            up->setFixedSize(34, 34);
            up->setAccessibleName(UiText::tr("Recognize %1 earlier").arg(name));
            up->setToolTip(UiText::tr("Earlier in the recognition order"));
            up->setEnabled(index > 0);
            connect(up, &QPushButton::clicked, this, [this, index] {
                chosen.swapItemsAt(index, index - 1);
                rebuild();
            });
            line->addWidget(up);
            auto *remove = iconButton("close", UiText::tr("Remove %1").arg(name));
            // At least one language stays: Tesseract needs one.
            remove->setEnabled(chosen.size() > 1);
            connect(remove, &QPushButton::clicked, this, [this, code] {
                chosen.removeAll(code);
                rebuild();
            });
            line->addWidget(remove);
            rows->addWidget(row);
            // Shown now, not by the layout's queued show: a row still hidden counts as empty, so
            // the page would measure the list without it and keep that height.
            row->show();
            rowWidgets << row;
        }
        // What a missing model means stays in the notice's tooltip; the page shows one line.
        QStringList why;
        if (!downloadable.isEmpty())
            why << UiText::tr("Not installed: %1. Text recognition reports an error until "
                              "you download it or remove it here.")
                       .arg(downloadable.join(", "));
        QString install;
        if (!absent.isEmpty()) {
            QStringList names;
            for (const auto &code : std::as_const(absent))
                names << ocrLanguageName(code, packs.value(code)["name"].toString());
            why << UiText::tr("Not installed: %1. Text recognition reports an error until "
                              "it is installed or removed here.")
                       .arg(names.join(", "));
            install = ocrInstallHint(absent);
        }
        notice->setMissing(missingNames, downloadable, install, why.join('\n'));
        notice->setVisible(!missingNames.isEmpty());
        note->setVisible(missingNames.isEmpty());
    }

  public:
    // Opens the language pack list with the missing languages selected for download.
    std::function<void()> download;
    // Asks which models are installed again, after a download or a new model directory.
    std::function<void()> refresh;
    explicit OcrLanguagesField(const QString &value) {
        setObjectName("ocrLanguages");
        setAccessibleName(UiText::tr("OCR languages"));
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(6, 6, 6, 6);
        layout->setSpacing(2);
        rows = new QVBoxLayout;
        rows->setSpacing(0);
        layout->addLayout(rows);
        note = label(UiText::tr("Recognition prefers the languages in this order; put the one you "
                                "read most first."),
                     "ocrLanguagesNote");
        note->setProperty("muted", true);
        note->setWordWrap(true);
        note->setContentsMargins(12, 4, 12, 6);
        layout->addWidget(note);
        notice = new OcrNotice;
        notice->downloadRequested = [this] {
            if (download)
                download();
        };
        notice->hide();
        auto *noticeRow = new QHBoxLayout;
        noticeRow->setContentsMargins(12, 4, 6, 4);
        noticeRow->addWidget(notice);
        layout->addLayout(noticeRow);
        setCodes(value.split('+', Qt::SkipEmptyParts));
    }
    QStringList codes() const { return chosen; }
    void setCodes(QStringList codes) {
        codes.removeDuplicates();
        chosen = codes;
        rebuild();
    }
    // The `packs` of a `packs_list`: which models are installed or can be downloaded.
    void setPacks(const QJsonArray &list) {
        packs.clear();
        for (const auto &entry : list)
            packs.insert(entry.toObject()["code"].toString(), entry.toObject());
        listed = true;
        rebuild();
    }
};

// Child cards share the frozen screenshot's surface and stacking order on every compositor.
// Snapshot surfaces name languages in the interface language. An automatic target is shown
// as the language it resolves to, the preferred language from Settings: "Auto · English".
static QString snapshotLanguageName(const QString &code) {
    const auto *entry = Languages::find(code);
    return entry ? entry->localized : code.toUpper();
}
static QString snapshotPreferredLanguage() {
    const auto &host = Modes::host();
    return host.config ? host.config().value("preferred_language").toString() : QString();
}
// The target chosen by hand in the translator or popup; quick Snapshot selections use it too.
static QString snapshotRememberedTarget() {
    const auto &host = Modes::host();
    const auto target =
        host.config ? host.config().value("last_target").toString("auto") : QString("auto");
    return target.isEmpty() ? QString("auto") : target;
}

class SnapshotCard : public GlassSurface {
    QLabel *caption = nullptr, *excerpt = nullptr;
    QWidget *header;
    QPlainTextEdit *result;
    QComboBox *source, *target;
    QHBoxLayout *route;
    QPushButton *copy, *retry, *reader;
    QLabel *readerHint;
    TranslationResizeHandle *resizeHandle;
    QColor accent;
    bool moving = false, active = false, reading = false;
    // The region's text has been read; until then the excerpt tells what is happening.
    bool hasSource = false;
    QRect compactGeometry;
    QPoint dragOrigin, originalPosition;
    QString requestedSource = "auto", requestedTarget = "auto";
    QObject *readerKeys = nullptr;
    void request(bool force = false) {
        shareRoute(route, source, target);
        const auto nextSource = languageValue(source), nextTarget = languageValue(target);
        if (!force && nextSource == requestedSource && nextTarget == requestedTarget)
            return;
        requestedSource = nextSource;
        requestedTarget = nextTarget;
        if (requested)
            requested(nextSource, nextTarget);
    }

  protected:
    bool eventFilter(QObject *object, QEvent *event) override {
        if (event->type() == QEvent::MouseButtonPress) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (activated)
                activated();
            if (!reading && mouse->button() == Qt::LeftButton &&
                (object == header || (qobject_cast<QLabel *>(object) &&
                                      header->isAncestorOf(qobject_cast<QWidget *>(object))))) {
                moving = true;
                dragOrigin = mouse->globalPosition().toPoint();
                originalPosition = pos();
                if (!QGuiApplication::platformName().startsWith("wayland"))
                    header->grabMouse();
                header->setCursor(Qt::ClosedHandCursor);
                return true;
            }
        } else if (moving && event->type() == QEvent::MouseMove) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            move(originalPosition + mouse->globalPosition().toPoint() - dragOrigin);
            if (moved)
                moved();
            return true;
        } else if (moving && event->type() == QEvent::MouseButtonRelease) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            move(originalPosition + mouse->globalPosition().toPoint() - dragOrigin);
            if (moved)
                moved();
            moving = false;
            if (QWidget::mouseGrabber() == header)
                header->releaseMouse();
            header->setCursor(Qt::OpenHandCursor);
            return true;
        }
        return GlassSurface::eventFilter(object, event);
    }
    void resizeEvent(QResizeEvent *event) override {
        GlassSurface::resizeEvent(event);
        if (excerpt)
            excerpt->setText(excerpt->fontMetrics().elidedText(excerpt->toolTip().simplified(),
                                                               Qt::ElideRight, width() - 32));
        if (moved)
            moved();
    }
    // Opaque, so overlapping cards never show the controls of the card beneath.
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        const QRectF body = QRectF(rect()).adjusted(.5, .5, -.5, -.5);
        p.setPen(QPen(theme.highContrast ? theme.ink()
                      : theme.dark       ? QColor(255, 255, 255, 34)
                                         : QColor(0, 0, 0, 30),
                      1));
        p.setBrush(theme.dark ? QColor(40, 40, 44) : QColor(251, 251, 253));
        p.drawRoundedRect(body, 18, 18);
        QColor edge = accent;
        edge.setAlpha(active ? 215 : 95);
        p.setPen(QPen(edge, active ? 1.6 : 1));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(body.adjusted(.5, .5, -.5, -.5), 17.5, 17.5);
    }

  public:
    std::function<void()> activated, moved, dismissed;
    std::function<void(bool)> readingChanged;
    std::function<void(QString, QString)> requested;
    SnapshotCard(QWidget *parent, int number, QColor color) : GlassSurface(parent), accent(color) {
        setObjectName(QString("snapshotCard%1").arg(number));
        setAccessibleName(QString(UiText::tr("Snapshot translation %1")).arg(number));
        setAttribute(Qt::WA_NoMousePropagation);
        setCursor(Qt::ArrowCursor);
        setProperty("overlayToolbar", true);
        setMinimumSize(320, 184);
        resize(380, 212);
        auto *shadow = new QGraphicsDropShadowEffect(this);
        shadow->setBlurRadius(24);
        shadow->setOffset(0, 6);
        shadow->setColor(QColor(5, 15, 35, 65));
        setGraphicsEffect(shadow);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(12, 10, 12, 10);
        layout->setSpacing(4);
        header = new QWidget(this);
        header->setObjectName("cardDragHandle");
        header->setAccessibleName(UiText::tr("Drag translation card"));
        header->setCursor(Qt::OpenHandCursor);
        auto *row = new QHBoxLayout(header);
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(8);
        auto *badge = label(QString::number(number));
        badge->setAlignment(Qt::AlignCenter);
        badge->setFixedSize(26, 26);
        badge->setStyleSheet(
            QString("background:%1; color:white; border-radius:13px; font-weight:600;")
                .arg(accent.name()));
        row->addWidget(badge);
        caption = label(UiText::tr("TRANSLATION"), "eyebrow");
        row->addWidget(caption, 1);
        reader = iconButton("expand", UiText::tr("Read this translation full screen"));
        row->addWidget(reader);
        auto *close = iconButton("close", UiText::tr("Close this translation"));
        row->addWidget(close);
        layout->addWidget(header);
        excerpt = label(UiText::tr("Reading selected area…"), "muted");
        excerpt->setFixedHeight(18);
        layout->addWidget(excerpt);
        readerHint = label(UiText::tr("Shift or Esc to return to the card"), "muted");
        readerHint->hide();
        layout->addWidget(readerHint);
        result = new QPlainTextEdit;
        result->setObjectName("snapshotTranslation");
        result->setAccessibleName(QString(UiText::tr("Translated text %1")).arg(number));
        result->setReadOnly(true);
        result->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        result->setFrameShape(QFrame::NoFrame);
        result->setStyleSheet("font-size:17px;");
        result->setPlaceholderText(UiText::tr("Waiting to translate…"));
        layout->addWidget(result, 1);
        route = new QHBoxLayout;
        route->setSpacing(6);
        source = languages(true);
        compactLanguage(source, "snapshotSourceLanguage");
        source->setItemText(0, UiText::tr("Auto"));
        route->addWidget(source, 1);
        route->addWidget(label("→", "muted"));
        target = languages(false);
        compactLanguage(target, "snapshotTargetLanguage");
        // The footer states the same route as the header: "Auto · EN → Auto · Russian".
        target->setItemText(0, Languages::automaticTarget(snapshotPreferredLanguage()));
        route->addWidget(target, 1);
        shareRoute(route, source, target);
        retry = button(UiText::tr("Retry"));
        retry->hide();
        route->addWidget(retry);
        copy = iconButton("copy", UiText::tr("Copy this translation"));
        copy->setEnabled(false);
        route->addWidget(copy);
        resizeHandle = new TranslationResizeHandle(this);
        route->addWidget(resizeHandle, 0, Qt::AlignBottom);
        layout->addLayout(route);
        connect(copy, &QPushButton::clicked, this, [this] {
            QApplication::clipboard()->setText(result->toPlainText());
            // Brief confirmation in place of the icon.
            copy->setProperty("glyph", "check");
            copy->update();
            QTimer::singleShot(1200, copy, [button = copy] {
                button->setProperty("glyph", "copy");
                button->update();
            });
        });
        connect(close, &QPushButton::clicked, this, [this] {
            if (dismissed)
                dismissed();
        });
        connect(retry, &QPushButton::clicked, this, [this] { request(true); });
        connect(reader, &QPushButton::clicked, this, [this] { setReading(!reading); });
        for (auto *language : {source, target}) {
            connect(language, &QComboBox::activated, this, [this] { request(); });
            connect(language->lineEdit(), &QLineEdit::editingFinished, this, [this] { request(); });
        }
        installEventFilter(this);
        for (auto *child : findChildren<QWidget *>())
            child->installEventFilter(this);
        readerKeys =
            new ReaderKeyFilter(this, [this] { return reading; }, [this] { setReading(false); });
    }
    // Destroying the card deletes its children and moves focus out of them; nothing may call
    // back into the card while its base classes are destroyed.
    ~SnapshotCard() override {
        delete readerKeys;
        for (auto *language : {source, target})
            if (language->lineEdit())
                disconnect(language->lineEdit(), nullptr, this, nullptr);
    }
    bool isReading() const { return reading; }
    void focusReadingText() { result->setFocus(); }
    void fitReader() {
        if (reading && parentWidget())
            setGeometry(parentWidget()->rect().adjusted(16, 16, -16, -16));
    }
    void setReading(bool expanded) {
        if (reading == expanded)
            return;
        if (expanded)
            compactGeometry = geometry();
        reading = expanded;
        if (readingChanged)
            readingChanged(reading);
        setProperty("expandedReader", reading);
        readerHint->setVisible(reading);
        resizeHandle->setVisible(!reading);
        header->setCursor(reading ? Qt::ArrowCursor : Qt::OpenHandCursor);
        reader->setAccessibleName(reading ? UiText::tr("Return to translation card")
                                          : UiText::tr("Read this translation full screen"));
        reader->setToolTip(reader->accessibleName());
        reader->setProperty("glyph", reading ? "collapse" : "expand");
        reader->update();
        result->setStyleSheet(reading ? "font-size:22px;" : "font-size:17px;");
        if (reading)
            fitReader();
        else
            setGeometry(compactGeometry);
        if (activated)
            activated();
        result->setFocus();
    }
    void setActive(bool value) {
        active = value;
        update();
    }
    void setSource(const QString &text) {
        hasSource = !text.isEmpty();
        excerpt->setText(
            excerpt->fontMetrics().elidedText(text.simplified(), Qt::ElideRight, width() - 32));
        excerpt->setToolTip(text);
        setAccessibleDescription(text);
    }
    void setTarget(const QString &value) {
        setLanguage(target, value);
        requestedTarget = value;
        shareRoute(route, source, target);
    }
    void busy() {
        if (!hasSource)
            excerpt->setText(UiText::tr("Reading selected area…"));
        result->clear();
        result->setPlaceholderText(UiText::tr("Waiting to translate…"));
        caption->setText(UiText::tr("TRANSLATION"));
        copy->setEnabled(false);
        retry->hide();
    }
    void display(const QJsonObject &value) {
        const bool error = value["phase"].toString() == "error";
        result->setFont(Design::textFont(result->font(), value["target"].toString()));
        result->setPlainText(value["text"].toString());
        if (error) {
            caption->setText(UiText::tr("COULD NOT TRANSLATE"));
            // Reading failed: the excerpt no longer says it is reading.
            if (!hasSource)
                excerpt->setText(UiText::tr("No text read in this area"));
        } else {
            // The source field becomes "Auto · EN" and the automatic target names its
            // language, so the header can state the route once, compactly: "EN → RU".
            translatedRoute(source, value);
            const auto from = value["source"].toString(), to = value["target"].toString();
            if (languageValue(target) == "auto" && !to.isEmpty()) {
                const QSignalBlocker blocker(target);
                target->setItemText(0, Languages::automaticTarget(to));
            }
            shareRoute(route, source, target);
            caption->setText(UiText::tr("%1 → %2").arg(
                from.isEmpty() || from == "auto" ? UiText::tr("Auto") : from.toUpper(),
                to.toUpper()));
        }
        copy->setEnabled(!error);
        retry->setVisible(error);
    }
};

class SnapshotView;
struct SnapshotSession {
    QString id = QUuid::createUuid().toString(QUuid::Id128);
    int nextCard = 0, nextRequest = 0;
    bool multiple = false, keepOpen = false;
    // Target language for new selections: the remembered target until one is chosen in the
    // toolbar, which then turns selections into cards.
    QString target = snapshotRememberedTarget();
    bool targetChosen = false;
    QList<QPointer<SnapshotView>> views;
};

// Where the user left the snapshot toolbar, as fractions of the free space (session only).
static QPointF toolbarFraction{.5, -1};

// The snapshot toolbar, its panels and its status share one material over the frozen screen:
// translucent at rest (solidity 0), nearly opaque in use (1), opaque when transparency is
// reduced or contrast is increased.
static void paintOverlayMaterial(QPainter &p, QRectF r, qreal radius, qreal solidity) {
    const auto &theme = Design::theme();
    const bool opaque = theme.reducedTransparency || theme.highContrast;
    // About 75% opaque at rest so the frozen text below stays readable.
    const int alpha = opaque ? 255 : int(190 + (248 - 190) * solidity);
    p.setBrush(theme.dark ? QColor(40, 40, 44, alpha) : QColor(251, 251, 253, alpha));
    p.setPen(QPen(theme.highContrast ? theme.ink()
                  : theme.dark       ? QColor(255, 255, 255, 34)
                                     : QColor(0, 0, 0, 30),
                  1));
    p.drawRoundedRect(r.adjusted(.5, .5, -.5, -.5), radius, radius);
}
static void addOverlayShadow(QWidget *widget) {
    auto *shadow = new QGraphicsDropShadowEffect(widget);
    shadow->setBlurRadius(24);
    shadow->setOffset(0, 5);
    shadow->setColor(QColor(0, 0, 0, Design::theme().dark ? 95 : 44));
    widget->setGraphicsEffect(shadow);
}
static bool animatedOverlay() {
    return !Design::theme().reducedMotion && QGuiApplication::platformName() != "offscreen";
}

// A hairline between groups of toolbar controls (vertical) or menu sections (horizontal).
class SnapshotDivider : public QWidget {
    Qt::Orientation orientation;

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const QColor line = Design::theme().dark ? QColor(255, 255, 255, 34) : QColor(0, 0, 0, 26);
        if (orientation == Qt::Vertical)
            p.fillRect(QRectF(width() / 2.0 - .5, (height() - 18) / 2.0, 1, 18), line);
        else
            p.fillRect(QRectF(4, height() / 2.0 - .5, width() - 8, 1), line);
    }

  public:
    explicit SnapshotDivider(Qt::Orientation direction = Qt::Vertical) : orientation(direction) {
        if (orientation == Qt::Vertical)
            setFixedSize(11, 24);
        else
            setFixedHeight(9);
    }
};

// The six-dot handle that moves the toolbar.
class SnapshotGrip : public QLabel {
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const auto &theme = Design::theme();
        const qreal size = 18;
        Design::drawGlyph(p, "grip",
                          QRectF((width() - size) / 2, (height() - size) / 2, size, size),
                          underMouse() ? theme.ink() : theme.secondary(), false);
    }
    void enterEvent(QEnterEvent *event) override {
        QLabel::enterEvent(event);
        update();
    }
    void leaveEvent(QEvent *event) override {
        QLabel::leaveEvent(event);
        update();
    }

  public:
    explicit SnapshotGrip(QWidget *parent) : QLabel(parent) {}
};

// A panel that drops from a toolbar button: the overflow menu and the target language field.
// Like the cards, it is a child of the snapshot and shares the frozen screen's surface.
class SnapshotPopover : public QWidget {
    QPointer<QWidget> anchor;
    static bool inLanguageList(QWidget *widget) {
        for (; widget; widget = widget->parentWidget())
            if (widget->objectName() == "languagePickerList")
                return true;
        return false;
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        paintOverlayMaterial(p, rect(), 14, 1);
    }
    bool eventFilter(QObject *object, QEvent *event) override {
        if (event->type() == QEvent::MouseButtonPress && isVisible()) {
            auto *widget = qobject_cast<QWidget *>(object);
            if (widget && widget != this && !isAncestorOf(widget) && !inLanguageList(widget) &&
                !(anchor && (widget == anchor || anchor->isAncestorOf(widget)))) {
                hide();
                // A press on the screenshot only closes the panel; it does not select text.
                return widget == parentWidget();
            }
        }
        return QWidget::eventFilter(object, event);
    }
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        qApp->installEventFilter(this);
        if (visibilityChanged)
            visibilityChanged();
    }
    void hideEvent(QHideEvent *event) override {
        qApp->removeEventFilter(this);
        QWidget::hideEvent(event);
        if (visibilityChanged)
            visibilityChanged();
    }

  public:
    std::function<void()> visibilityChanged;
    SnapshotPopover(QWidget *view, const QString &name) : QWidget(view) {
        setObjectName(name);
        setAttribute(Qt::WA_NoMousePropagation);
        setCursor(Qt::ArrowCursor);
        addOverlayShadow(this);
        hide();
    }
    // Opens under the toolbar, or over it near the bottom of the screen, aligned with the end
    // of the button that opened it.
    void open(QWidget *button, QRect bar) {
        anchor = button;
        if (layout())
            layout()->activate();
        resize(sizeHint().expandedTo(minimumSizeHint()));
        auto *view = parentWidget();
        const QRect area = view->rect().adjusted(8, 8, -8, -8);
        const int end = button->mapTo(view, QPoint(button->width(), 0)).x() + 6;
        const int x = qBound(area.left(), end - width(), qMax(area.left(), area.right() - width()));
        int y = bar.bottom() + 8;
        if (y + height() > area.bottom() && bar.top() - 8 - height() >= area.top())
            y = bar.top() - 8 - height();
        move(x, y);
        show();
        raise();
    }
};

// Status as a small capsule beside the toolbar instead of a permanent row. Progress and
// errors stay until replaced; confirmations and instructions fade after a moment.
class SnapshotToast : public QLabel {
    QVariantAnimation fade;
    QTimer timer;
    qreal shown = 0;
    bool error = false;
    void animate(qreal to) {
        fade.stop();
        if (!animatedOverlay()) {
            shown = to;
            setVisible(to > 0);
            update();
            return;
        }
        fade.setStartValue(shown);
        fade.setEndValue(to);
        fade.start();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setOpacity(shown);
        paintOverlayMaterial(p, rect(), qMin(15.0, height() / 2.0), 1);
        const bool dark = Design::theme().dark;
        p.setPen(error ? QColor(dark ? "#ff6b70" : "#d1343a") : Design::theme().ink());
        p.setFont(font());
        p.drawText(QRectF(rect()).adjusted(16, 5, -16, -5), Qt::AlignCenter | Qt::TextWordWrap,
                   text());
    }

  public:
    explicit SnapshotToast(QWidget *parent) : QLabel(parent) {
        setObjectName("snapshotStatus");
        setTextFormat(Qt::PlainText);
        setAttribute(Qt::WA_TransparentForMouseEvents);
        timer.setSingleShot(true);
        connect(&timer, &QTimer::timeout, this, [this] { animate(0); });
        fade.setDuration(180);
        fade.setEasingCurve(QEasingCurve::OutCubic);
        connect(&fade, &QVariantAnimation::valueChanged, this, [this](QVariant value) {
            shown = value.toReal();
            update();
        });
        connect(&fade, &QVariantAnimation::finished, this, [this] {
            if (shown <= 0)
                hide();
        });
        hide();
    }
    // A `timeout` of 0 keeps the message until the next one.
    void showMessage(const QString &message, int timeout, bool failure) {
        error = failure;
        setText(message);
        ensurePolished();
        const int widest = qMax(160, qMin(parentWidget()->width() - 32, 560));
        const QRect bounds = QFontMetrics(font()).boundingRect(
            QRect(0, 0, widest - 32, 400), Qt::AlignCenter | Qt::TextWordWrap, message);
        resize(bounds.width() + 32, qMax(30, bounds.height() + 12));
        timer.stop();
        if (timeout > 0)
            timer.start(timeout);
        show();
        raise();
        animate(1);
    }
    void dismiss() {
        timer.stop();
        if (isVisible())
            animate(0);
    }
};

// Floating snapshot controls in one capsule: moved with the grip, translucent until the
// pointer, keyboard focus or one of its panels is on it.
class SnapshotToolbar : public GlassSurface {
    bool dragging = false;
    QPoint dragOffset;
    QVariantAnimation solidAnimation;
    qreal solidity = 0;

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        paintOverlayMaterial(p, rect(), height() / 2.0, solidity);
    }
    void enterEvent(QEnterEvent *event) override {
        GlassSurface::enterEvent(event);
        refresh();
    }
    void leaveEvent(QEvent *event) override {
        GlassSurface::leaveEvent(event);
        refresh();
    }
    bool eventFilter(QObject *object, QEvent *event) override {
        if (object != grip)
            return GlassSurface::eventFilter(object, event);
        if (event->type() == QEvent::MouseButtonPress) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() != Qt::LeftButton)
                return false;
            dragging = true;
            dragOffset = mouse->globalPosition().toPoint() - pos();
            grip->setCursor(Qt::ClosedHandCursor);
            if (dragStarted)
                dragStarted();
            refresh();
            return true;
        }
        if (dragging &&
            (event->type() == QEvent::MouseMove || event->type() == QEvent::MouseButtonRelease)) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            moveWithin(mouse->globalPosition().toPoint() - dragOffset);
            if (event->type() == QEvent::MouseButtonRelease) {
                dragging = false;
                grip->setCursor(Qt::OpenHandCursor);
                refresh();
            }
            if (moved)
                moved();
            return true;
        }
        if (event->type() == QEvent::MouseButtonDblClick) {
            // Double-clicking the grip returns the bar to its default place. The press before
            // it started a drag; the release after it must not move the bar back.
            dragging = false;
            grip->setCursor(Qt::OpenHandCursor);
            toolbarFraction = {.5, -1};
            if (reset)
                reset();
            return true;
        }
        return GlassSurface::eventFilter(object, event);
    }

  public:
    QLabel *grip;
    std::function<void()> moved, reset, dragStarted;
    // An open panel from the bar keeps it opaque.
    bool engaged = false;
    explicit SnapshotToolbar(QWidget *parent) : GlassSurface(parent) {
        setObjectName("snapshotBar");
        setProperty("overlayToolbar", true);
        setAttribute(Qt::WA_Hover);
        setAttribute(Qt::WA_NoMousePropagation);
        setCursor(Qt::ArrowCursor);
        addOverlayShadow(this);
        grip = new SnapshotGrip(this);
        grip->setObjectName("snapshotBarGrip");
        grip->setAccessibleName(UiText::tr("Move the snapshot toolbar"));
        grip->setToolTip(UiText::tr("Drag to move · Double-click to reset"));
        grip->setCursor(Qt::OpenHandCursor);
        grip->setFixedSize(20, 32);
        grip->installEventFilter(this);
        solidAnimation.setDuration(160);
        solidAnimation.setEasingCurve(QEasingCurve::OutCubic);
        connect(&solidAnimation, &QVariantAnimation::valueChanged, this, [this](QVariant value) {
            solidity = value.toReal();
            update();
        });
        connect(qApp, &QApplication::focusChanged, this, [this] { refresh(); });
    }
    void refresh() {
        const auto *focus = QApplication::focusWidget();
        const qreal target =
            underMouse() || dragging || engaged || (focus && isAncestorOf(focus)) ? 1 : 0;
        if (!animatedOverlay() || !isVisible()) {
            solidAnimation.stop();
            solidity = target;
            update();
            return;
        }
        if (solidAnimation.state() == QAbstractAnimation::Running &&
            solidAnimation.endValue().toReal() == target)
            return;
        solidAnimation.stop();
        solidAnimation.setStartValue(solidity);
        solidAnimation.setEndValue(target);
        solidAnimation.start();
    }
    void moveWithin(QPoint point) {
        if (!parentWidget())
            return;
        const auto area = parentWidget()->rect().adjusted(8, 8, -8, -8);
        move(qBound(area.left(), point.x(), qMax(area.left(), area.right() - width())),
             qBound(area.top(), point.y(), qMax(area.top(), area.bottom() - height())));
    }
};

class SnapshotView : public QWidget {
    QImage image;
    QJsonArray words;
    QPointF start, end;
    bool dragging = false;
    bool ready = false, pending = false, submitted = false;
    // "Reading selected area…" is shown for a region being read.
    bool reading = false;
    // A selection thinner than this (logical pixels) is read with this much around it.
    static constexpr double minimumRead = 48;
    QPointF hover;
    bool pointerInside = false;
    SnapshotToast *toast = nullptr;
    QString lastHint;
    // The instructions capsule fades after a moment and for good after the first selection;
    // the grip and the toolbar keep the text as their tooltip.
    bool hintShowing = false, hintRetired = false;
    std::function<void(QImage, QPoint)> recognizeRegion;
    bool copySelection = false;
    bool panning = false;
    QPointF pan, panStart;
    double zoom = 1.0;
    QLabel *zoomLabel = nullptr;
    QPushButton *selectAllAction = nullptr, *primaryAction = nullptr, *copyAction = nullptr;
    QPushButton *keepOpenAction = nullptr, *openAction = nullptr;
    QPushButton *moreAction = nullptr, *screenMode = nullptr, *searchMode = nullptr;
    QWidget *modeSwitch = nullptr;
    SnapshotDivider *modesDivider = nullptr;
    SnapshotPopover *moreMenu = nullptr;
    // Target language for new selections: the shared searchable picker, in the toolbar itself.
    LanguagePicker *sessionTarget = nullptr;
    QSet<int> chosen;
    struct Region {
        SnapshotCard *card;
        QColor color;
        QJsonArray boxes;
        QRectF bounds;
        QJsonObject request;
        int requestId = 0;
        // The target is the remembered one, not chosen in this session or on this card.
        bool rememberedTarget = false;
        // The exact area another mode handed over (image pixels): it goes back unchanged.
        QRect carried;
    };
    QMap<int, Region> regions;
    std::shared_ptr<SnapshotSession> sharedSession;
    QString session;
    bool ownsSession;
    QTemporaryDir regionShots;
    bool keepSelection = false;
    int activeCard = 0;
    SnapshotToolbar *toolbar = nullptr;
    QRectF mapImageRect(const QRectF &raw) const {
        const auto area = imageRect();
        const double scale = area.width() / image.width();
        return QRectF(area.topLeft() + raw.topLeft() * scale, raw.size() * scale);
    }
    static QRectF rawWordRect(const QJsonObject &word) {
        return {word["x"].toDouble(), word["y"].toDouble(), word["width"].toDouble(),
                word["height"].toDouble()};
    }
    QRectF rawSelection() const {
        const auto area = imageRect();
        const double scale = image.width() / area.width();
        const auto selection = QRectF(start, end).normalized();
        return {(selection.topLeft() - area.topLeft()) * scale, selection.size() * scale};
    }
    // Status appears briefly beside the toolbar; `timeout` 0 keeps it until the next message.
    void notify(const QString &text, int timeout = 0, bool error = false) {
        hintShowing = false;
        toast->showMessage(text, timeout, error);
        placeToast();
        toolbar->setAccessibleDescription(text);
    }
    void placeToast() {
        if (!toast || !toolbar)
            return;
        const QRect bar = toolbar->geometry();
        bool below = bar.center().y() < height() / 2;
        // Keep clear of an open panel: the status goes to the other side of the bar.
        if (moreMenu && moreMenu->isVisible() && (moreMenu->y() > bar.y()) == below)
            below = !below;
        const int x =
            qBound(8, bar.center().x() - toast->width() / 2, qMax(8, width() - toast->width() - 8));
        const int y = below ? bar.bottom() + 10 : bar.top() - 10 - toast->height();
        toast->move(x, qBound(8, y, qMax(8, height() - toast->height() - 8)));
    }
    QString hintText() const {
        if (cardsMode())
            return UiText::tr("Select more text · Drag cards · Esc to leave");
        auto text = UiText::tr("Select text · Hold Shift for several · Esc to leave");
        // Points at the mode people miss: the whole screen translated in place.
        const auto &host = Modes::host();
        const auto keys = Modes::shortcut("screen_translate");
        if (!keys.isEmpty() && (!host.config || Modes::enabled(host.config(), "screen_translate")))
            text += "\n" + UiText::tr("Tip: %1 translates the whole screen").arg(keys);
        return text;
    }
    // Instructions are shown briefly when they change, not again for every new card, and not
    // at all after the first selection. They stay available as the toolbar's tooltip.
    void updateHint(bool force = false) {
        const auto text = hintText();
        toolbar->setToolTip(text);
        toolbar->grip->setToolTip(text + "\n" + UiText::tr("Drag to move · Double-click to reset"));
        if (hintRetired || (!force && text == lastHint))
            return;
        lastHint = text;
        notify(text, 3000);
        hintShowing = true;
    }
    // The first selection shows the instructions were understood: they fade at once.
    void retireHint() {
        if (hintRetired)
            return;
        hintRetired = true;
        if (hintShowing)
            toast->dismiss();
        hintShowing = false;
    }
    // Selections become cards in this snapshot instead of one quick translation.
    bool cardsMode() const {
        return sharedSession->multiple || sharedSession->keepOpen || sharedSession->targetChosen;
    }
    QString selectedText(bool fallbackToAll) const {
        QString text, line;
        for (int i = 0; i < words.size(); ++i) {
            if (!chosen.contains(i) && !(fallbackToAll && chosen.isEmpty()))
                continue;
            const auto word = words[i].toObject();
            const auto next = word["line"].toString();
            if (!text.isEmpty())
                text += next == line ? " " : "\n";
            text += word["text"].toString();
            line = next;
        }
        return text;
    }
    void copyText() {
        const auto text = selectedText(true);
        if (text.isEmpty())
            return;
        QApplication::clipboard()->setText(text);
        notify(chosen.isEmpty() ? UiText::tr("Copied all recognized text.")
                                : UiText::tr("Copied the selected text."),
               2200);
        // Brief confirmation in place of the icon, as on the cards.
        copyAction->setProperty("glyph", "check");
        copyAction->update();
        QTimer::singleShot(1200, copyAction, [button = copyAction] {
            button->setProperty("glyph", "copy");
            button->update();
        });
    }
    // One primary action: the selection when there is one, otherwise everything recognized.
    void syncActions() {
        const bool recognized = !words.isEmpty(), selection = !chosen.isEmpty();
        for (auto *action : {selectAllAction, copyAction, openAction, primaryAction})
            action->setEnabled(recognized);
        primaryAction->setText(selection ? UiText::tr("Translate") : UiText::tr("Translate all"));
        primaryAction->setAccessibleName(selection ? UiText::tr("Translate selection")
                                                   : UiText::tr("Translate all"));
        primaryAction->setToolTip(selection ? UiText::tr("Translate the selected words (Enter)")
                                            : UiText::tr("Translate all recognized text"));
        // The other modes take the selected words (or the active card) along.
        Modes::describeSegments(modeSwitch, !selectedArea().isEmpty());
    }
    // The target always names a language: "Auto · English" or "German".
    void syncTargetChip() {
        const auto value = sharedSession->target;
        const bool automatic = value.isEmpty() || value == "auto";
        const auto automaticName = Languages::automaticTarget(snapshotPreferredLanguage());
        // Never rewrite the field while someone is typing a language into it.
        if (!sessionTarget->lineEdit()->hasFocus()) {
            const QSignalBlocker blocker(sessionTarget);
            sessionTarget->setItemText(0, automaticName);
            setLanguage(sessionTarget, value);
        }
        const QString name = automatic ? automaticName : snapshotLanguageName(value);
        sessionTarget->setToolTip(
            UiText::tr("New selections are translated into %1. Click to change.").arg(name));
        // The field fits its language, so a longer name widens the capsule instead of
        // squeezing its controls.
        sessionTarget->ensurePolished();
        const int text = sessionTarget->fontMetrics().horizontalAdvance(
            sessionTarget->lineEdit()->hasFocus() ? name : sessionTarget->currentText());
        sessionTarget->setFixedWidth(qBound(80, text + 38, 210));
        if (toolbar->isVisible())
            placeToolbar();
    }
    void syncSession() {
        {
            const QSignalBlocker blocker(keepOpenAction);
            keepOpenAction->setChecked(sharedSession->keepOpen || sharedSession->multiple);
        }
        syncTargetChip();
        updateHint();
    }
    // Modes turned off in Settings are not offered in the switcher; with neither on, Snapshot
    // alone needs no switcher.
    void syncModes() {
        const auto &host = Modes::host();
        const auto config = host.config ? host.config() : QJsonObject{};
        const bool screen = !host.config || Modes::enabled(config, "screen_translate");
        const bool search = !host.config || Modes::enabled(config, "visual_search");
        screenMode->setVisible(screen);
        searchMode->setVisible(search);
        modeSwitch->setVisible(screen || search);
        modesDivider->setVisible(screen || search);
        if (toolbar->isVisible())
            placeToolbar();
    }
    // Closes the toolbar's panels; true when one was open.
    bool closePanels() {
        bool closed = false;
        if (moreMenu && moreMenu->isVisible()) {
            moreMenu->hide();
            closed = true;
        }
        if (sessionTarget && sessionTarget->isListVisible()) {
            sessionTarget->hidePopup();
            closed = true;
        }
        if (closed)
            setFocus();
        return closed;
    }
    void togglePanel(SnapshotPopover *panel, QPushButton *anchor) {
        const bool open = !panel->isVisible();
        closePanels();
        if (!open)
            return;
        if (panel == moreMenu)
            syncModes();
        toast->dismiss();
        panel->open(anchor, toolbar->geometry());
    }
    // What the user has selected, in image pixels: the chosen words, or the area of the active
    // card. Another mode opened from here keeps it selected.
    QRect selectedArea() const {
        QRectF bounds;
        for (const int i : chosen)
            if (i >= 0 && i < words.size())
                bounds |= rawWordRect(words[i].toObject());
        // An area that came from another mode returns as it was, so switching back and forth
        // never grows it.
        if (bounds.isEmpty() && regions.contains(activeCard) &&
            !regions[activeCard].carried.isEmpty())
            return regions[activeCard].carried;
        if (bounds.isEmpty() && regions.contains(activeCard))
            bounds = regions[activeCard].bounds;
        if (bounds.isEmpty())
            return {};
        return bounds.adjusted(-8, -8, 8, 8).toAlignedRect().intersected(image.rect());
    }
    // Reuses this screenshot for another mode instead of capturing the screen again.
    void handOver(const QString &mode) {
        const auto &host = Modes::host();
        if (host.config && !Modes::enabled(host.config(), mode)) {
            const auto text = UiText::tr("%1 is turned off. Enable it in Settings → Modes.")
                                  .arg(Modes::title(mode));
            closePanels();
            notify(text, 5000);
            if (host.status)
                host.status(text);
            return;
        }
        const auto shot = image;
        const QRect area = selectedArea();
        QPointer<QScreen> output = screen();
        close();
        Modes::captured(mode, shot, output, area);
    }
    // Area of recognized text a toolbar at `bar` would cover, with a small clearance.
    double coveredText(const QRect &bar) const {
        const QRectF area = QRectF(bar).adjusted(-8, -8, 8, 8);
        double covered = 0;
        for (int i = 0; i < words.size(); ++i) {
            const auto overlap = area.intersected(wordRect(i));
            covered += overlap.width() * overlap.height();
        }
        return covered;
    }
    void placeToolbar() {
        Design::fitSegments(modeSwitch, toolbar, width() - 16);
        toolbar->adjustSize();
        toolbar->resize(qMin(toolbar->sizeHint().width(), width() - 16),
                        toolbar->sizeHint().height());
        const QSize free = size() - toolbar->size();
        QPoint point(qRound(toolbarFraction.x() * free.width()),
                     qRound(toolbarFraction.y() * free.height()));
        if (toolbarFraction.y() < 0) {
            // Top centre, unless the bar would cover recognized text there and less at the
            // bottom, as the macOS screenshot bar does. A place the user chose always wins.
            const QPoint top(free.width() / 2, 24), bottom(free.width() / 2, free.height() - 24);
            point = coveredText(QRect(top, toolbar->size())) >
                            coveredText(QRect(bottom, toolbar->size()))
                        ? bottom
                        : top;
        }
        toolbar->moveWithin(point);
        placeToast();
    }
    void keepCardsClear() {
        for (auto &region : regions)
            if (!region.card->isReading())
                region.card->move(boundedPosition(region.card->pos(), region.card->size()));
    }
    // Cards stay inside the screen and off the toolbar's rectangle, not the band above it.
    QPoint boundedPosition(QPoint point, QSize size) const {
        QPoint position(qBound(8, point.x(), qMax(8, width() - size.width() - 8)),
                        qBound(8, point.y(), qMax(8, height() - size.height() - 8)));
        if (!toolbar || !toolbar->isVisible())
            return position;
        const auto bar = toolbar->geometry().adjusted(-10, -10, 10, 10);
        if (!QRect(position, size).intersects(bar))
            return position;
        const int below = bar.bottom() + 1, above = bar.top() - size.height();
        const bool fitsBelow = below + size.height() <= height() - 8, fitsAbove = above >= 8;
        if (fitsBelow && (!fitsAbove || qAbs(below - position.y()) <= qAbs(above - position.y())))
            position.setY(below);
        else if (fitsAbove)
            position.setY(above);
        return position;
    }
    void activateCard(int id) {
        activeCard = id;
        for (auto it = regions.begin(); it != regions.end(); ++it)
            it->card->setActive(it.key() == id);
        if (regions.contains(id))
            regions[id].card->raise();
        update();
    }
    bool restoreReader() {
        for (auto &region : regions) {
            if (region.card->isReading()) {
                region.card->setReading(false);
                return true;
            }
        }
        return false;
    }
    SnapshotCard *expandedReader() const {
        for (const auto &region : regions)
            if (region.card->isReading())
                return region.card;
        return nullptr;
    }
    void requestRegion(int id, const QString &source, const QString &target) {
        if (!regions.contains(id))
            return;
        auto &region = regions[id];
        if (region.requestId)
            send({{"type", "snapshot_cancel_region"},
                  {"session", session},
                  {"id", region.requestId}});
        region.requestId = ++sharedSession->nextRequest;
        region.request["type"] = "snapshot_request";
        region.request["session"] = session;
        region.request["id"] = region.requestId;
        region.request["source"] = source;
        region.request["target"] = target;
        region.card->busy();
        send(region.request);
    }
    void addRegion(QString text, QJsonArray boxes, QRectF bounds, QJsonObject request = {}) {
        sharedSession->multiple = true;
        for (auto view : sharedSession->views)
            if (view)
                view->syncSession();
        static const QColor colors[] = {QColor("#477edb"), QColor("#ad59be"), QColor("#258b80"),
                                        QColor("#bf7c2f"), QColor("#ce597a"), QColor("#6474bd")};
        const int id = ++sharedSession->nextCard;
        auto color = colors[(id - 1) % 6];
        auto *card = new SnapshotCard(this, id, color);
        request["text"] = text;
        regions.insert(id, {card, color, boxes, bounds, request, 0});
        if (!text.isEmpty()) {
            card->setSource(text);
            if (copySelection)
                QApplication::clipboard()->setText(text);
        }
        card->activated = [this, id] { activateCard(id); };
        card->moved = [this, card] {
            if (!card->isReading())
                card->move(boundedPosition(card->pos(), card->size()));
            update();
        };
        card->readingChanged = [this, id](bool reading) {
            for (auto it = regions.begin(); it != regions.end(); ++it)
                if (it.key() != id)
                    it->card->setEnabled(!reading);
            if (reading)
                closePanels();
            toolbar->setEnabled(!reading);
        };
        card->requested = [this, id](QString source, QString target) {
            if (auto it = regions.find(id);
                it != regions.end() && target != it->request["target"].toString())
                it->rememberedTarget = false;
            requestRegion(id, source, target);
        };
        card->dismissed = [this, id] {
            if (regions[id].card->isReading())
                regions[id].card->setReading(false);
            auto region = regions.take(id);
            send({{"type", "snapshot_cancel_region"},
                  {"session", session},
                  {"id", region.requestId}});
            region.card->hide();
            region.card->deleteLater();
            setFocus();
            if (!regions.isEmpty())
                activateCard(regions.lastKey());
            update();
        };
        const QRectF anchor = mapImageRect(bounds);
        const QList<QPoint> candidates = {
            anchor.bottomRight().toPoint() + QPoint(20, 14),
            anchor.topRight().toPoint() + QPoint(20, -card->height()),
            anchor.bottomLeft().toPoint() + QPoint(-card->width() - 20, 14),
            anchor.topLeft().toPoint() - QPoint(card->width() + 20, card->height() + 14),
            QPoint(width() - card->width() - 24, 100 + (id - 1) * 32),
            QPoint(24, height() - card->height() - 24)};
        double best = std::numeric_limits<double>::max();
        QPoint position;
        for (auto candidate : candidates) {
            const QPoint preferred = candidate;
            candidate = boundedPosition(candidate, card->size());
            QRectF area(candidate, card->size());
            auto overlap = area.intersected(anchor);
            double score = overlap.width() * overlap.height() * 2;
            for (auto it = regions.cbegin(); it != regions.cend(); ++it) {
                if (it.key() == id)
                    continue;
                overlap = area.intersected(it->card->geometry());
                score += overlap.width() * overlap.height();
            }
            for (int i = 0; i < words.size(); ++i) {
                overlap = area.intersected(wordRect(i));
                score += overlap.width() * overlap.height() * .2;
            }
            // Avoid clamping a left-hand candidate back over the source's text column.
            score += QLineF(preferred, candidate).length() * 10;
            score += QLineF(anchor.center(), area.center()).length() * .01;
            if (score < best) {
                best = score;
                position = candidate;
            }
        }
        card->move(position);
        card->show();
        activateCard(id);
        chosen.clear();
        syncActions();
        card->setTarget(sharedSession->target);
        regions[id].rememberedTarget = !sharedSession->targetChosen;
        requestRegion(id, "auto", sharedSession->target);
    }
    QRectF imageRect() const {
        QSizeF size = image.size();
        size.scale(QSizeF(width(), height()), Qt::KeepAspectRatio);
        size *= zoom;
        return QRectF((width() - size.width()) / 2 + pan.x(),
                      (height() - size.height()) / 2 + pan.y(), size.width(), size.height());
    }
    void setZoom(double value, QPointF anchor) {
        const auto before = imageRect();
        const QPointF fraction((anchor.x() - before.x()) / before.width(),
                               (anchor.y() - before.y()) / before.height());
        zoom = qBound(1.0, value, 8.0);
        const auto after = imageRect();
        pan += anchor - QPointF(after.x() + fraction.x() * after.width(),
                                after.y() + fraction.y() * after.height());
        if (zoom == 1.0)
            pan = {};
        const auto level = QString::number(qRound(zoom * 100)) + "%";
        zoomLabel->setText(level);
        // Zooming with the wheel or keyboard reports the level, since its controls are folded.
        if (!moreMenu->isVisible())
            notify(UiText::tr("Zoom %1").arg(level), 1400);
        update();
    }
    QRectF wordRect(int i) const { return mapImageRect(rawWordRect(words[i].toObject())); }
    void choose() {
        chosen.clear();
        QRectF region(start, end);
        region = region.normalized();
        const bool click = region.width() < 5 && region.height() < 5;
        // A flat drag along a line of text (or down a column) has no area of its own: it takes
        // the words it crosses.
        if (region.width() < 2)
            region.adjust(-1, 0, 1, 0);
        if (region.height() < 2)
            region.adjust(0, -1, 0, 1);
        for (int i = 0; i < words.size(); ++i) {
            const auto box = wordRect(i);
            if (click ? box.adjusted(-3, -3, 3, 3).contains(end) : region.intersects(box))
                chosen.insert(i);
        }
        syncActions();
    }
    void finish() {
        if (activated)
            activated();
        QString text, line;
        QJsonArray boxes;
        QRectF bounds;
        for (int i = 0; i < words.size(); ++i)
            if (chosen.contains(i)) {
                auto word = words[i].toObject();
                QString next = word["line"].toString();
                if (!text.isEmpty())
                    text += next == line ? " " : "\n";
                text += word["text"].toString();
                line = next;
                boxes.append(word);
                bounds = bounds.united(rawWordRect(word));
            }
        if (text.isEmpty())
            return;
        if (cardsMode() || keepSelection) {
            addRegion(text, boxes, bounds);
            return;
        }
        if (submitted)
            return;
        submitted = true;
        if (copySelection)
            QApplication::clipboard()->setText(text);
        notify(UiText::tr("Translating…"));
        send({{"type", "ocr_selected"}, {"text", text}});
    }
    void paintRegion(QPainter &p, int id, const Region &region) {
        QColor color = region.color.lighter(125);
        color.setAlpha(id == activeCard ? 255 : 195);
        p.setPen(QPen(color, id == activeCard ? 3 : 2, Qt::SolidLine, Qt::RoundCap));
        for (const auto &box : region.boxes) {
            const auto r = mapImageRect(rawWordRect(box.toObject()));
            p.drawLine(r.bottomLeft() + QPointF(0, 3), r.bottomRight() + QPointF(0, 3));
        }
        auto source = mapImageRect(region.bounds);
        if (region.boxes.isEmpty())
            p.drawLine(source.bottomLeft(), source.bottomRight());
        const QRectF card = region.card->geometry();
        // Nearest edges keep the pointer short, including after zooming, panning or dragging.
        const auto nearest = [](QRectF rect, QPointF point) {
            QPointF p(qBound(rect.left(), point.x(), rect.right()),
                      qBound(rect.top(), point.y(), rect.bottom()));
            if (rect.contains(point)) {
                const double distances[] = {point.x() - rect.left(), rect.right() - point.x(),
                                            point.y() - rect.top(), rect.bottom() - point.y()};
                int edge =
                    int(std::min_element(std::begin(distances), std::end(distances)) - distances);
                if (edge == 0)
                    p.setX(rect.left());
                else if (edge == 1)
                    p.setX(rect.right());
                else if (edge == 2)
                    p.setY(rect.top());
                else
                    p.setY(rect.bottom());
            }
            return p;
        };
        QPointF from = nearest(source, card.center()), to = nearest(card, from);
        QPainterPath line(from);
        const double mid = (from.x() + to.x()) / 2;
        line.cubicTo(QPointF(mid, from.y()), QPointF(mid, to.y()), to);
        p.setPen(QPen(color, id == activeCard ? 1.8 : 1.2));
        p.setBrush(Qt::NoBrush);
        p.drawPath(line);
        p.setBrush(color);
        p.setPen(Qt::NoPen);
        p.drawEllipse(from, 3, 3);
        // Numbers preserve the association when colors repeat or cannot be distinguished.
        QRectF badge(source.topLeft() - QPointF(25, 2), QSizeF(21, 21));
        p.setBrush(region.color);
        p.drawEllipse(badge);
        p.setPen(Qt::white);
        p.drawText(badge, Qt::AlignCenter, QString::number(id));
    }

  protected:
    void closeEvent(QCloseEvent *event) override {
        if (ownsSession)
            send({{"type", "snapshot_end"}, {"session", session}});
        if (closed)
            closed();
        QWidget::closeEvent(event);
    }
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        if (toolbar) {
            closePanels();
            placeToolbar();
        }
        for (auto &region : regions) {
            if (region.card->isReading())
                region.card->fitReader();
            else
                region.card->move(boundedPosition(region.card->pos(), region.card->size()));
        }
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.fillRect(rect(), QColor(17, 20, 30));
        p.drawImage(imageRect(), image);
        // A light, even shade says the screen is frozen for Snapshot while the text stays easy
        // to read; the area being dragged shows at full brightness.
        {
            QPainterPath shade;
            shade.addRect(QRectF(rect()));
            if (dragging) {
                QPainterPath selection;
                selection.addRect(QRectF(start, end).normalized());
                shade = shade.subtracted(selection);
            }
            p.fillPath(shade, QColor(8, 15, 30, 46));
        }
        // A faint accent glow marks the pointer, without continuous animation or GPU work. It
        // is a little stronger over dark content than over light, and never a white stain.
        if (pointerInside && !dragging) {
            const auto area = imageRect();
            const QPoint pixel(
                ((hover - area.topLeft()) * (image.width() / area.width())).toPoint());
            const bool darkUnder = image.rect().contains(pixel) && qGray(image.pixel(pixel)) < 110;
            QColor glow = Design::theme().accent;
            glow.setAlpha(darkUnder ? 30 : 18);
            QRadialGradient halo(hover, 56);
            halo.setColorAt(0, glow);
            halo.setColorAt(1, Qt::transparent);
            p.fillRect(QRectF(hover - QPointF(56, 56), QSizeF(112, 112)), halo);
        }
        for (int i = 0; i < words.size(); ++i) {
            QRectF r = wordRect(i).adjusted(-2, -1, 2, 1);
            const bool selected = chosen.contains(i);
            // Words stay quiet away from the pointer: a faint tick under each one marks what
            // can be picked, on every output and before the pointer arrives. Outlines grow in
            // near the pointer and stay on the selection, so the page never becomes a grid.
            qreal nearness = selected ? 1 : 0;
            if (!selected && pointerInside) {
                const qreal dx = qMax(0.0, qMax(r.left() - hover.x(), hover.x() - r.right()));
                const qreal dy = qMax(0.0, qMax(r.top() - hover.y(), hover.y() - r.bottom()));
                nearness = qBound(0.0, 1 - std::hypot(dx, dy) / 60, 1.0);
            }
            if (nearness < 1) {
                p.setPen(QPen(QColor(72, 132, 255, int(150 * (1 - nearness))), 1.5, Qt::SolidLine,
                              Qt::RoundCap));
                p.drawLine(QPointF(r.left() + 2, r.bottom() + 1),
                           QPointF(r.right() - 2, r.bottom() + 1));
            }
            if (nearness <= 0)
                continue;
            // A dark outer edge keeps the outline visible over light screenshots.
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(10, 25, 45, int(110 * nearness)), 3));
            p.drawRoundedRect(r, 2, 2);
            p.setPen(
                QPen(selected ? QColor(106, 175, 255) : QColor(155, 205, 255, int(240 * nearness)),
                     1.5));
            p.setBrush(selected ? QColor(50, 130, 255, 100) : Qt::transparent);
            p.drawRoundedRect(r, 2, 2);
        }
        if (dragging) {
            p.setPen(QPen(QColor(120, 180, 255), 1));
            p.setBrush(QColor(70, 130, 255, 30));
            p.drawRect(QRectF(start, end).normalized());
        }
        for (auto it = regions.cbegin(); it != regions.cend(); ++it)
            if (it.key() != activeCard)
                paintRegion(p, it.key(), *it);
        if (regions.contains(activeCard))
            paintRegion(p, activeCard, regions[activeCard]);
    }
    void mousePressEvent(QMouseEvent *e) override {
        if (activated)
            activated();
        if (auto *reader = expandedReader()) {
            reader->focusReadingText();
            e->accept();
            return;
        }
        if (e->button() == Qt::MiddleButton || e->button() == Qt::RightButton) {
            panning = true;
            panStart = e->position();
            setCursor(Qt::ClosedHandCursor);
            return;
        }
        if (e->button() != Qt::LeftButton)
            return;
        setFocus();
        retireHint();
        keepSelection = e->modifiers().testFlag(Qt::ShiftModifier) ||
                        e->modifiers().testFlag(Qt::ControlModifier);
        dragging = true;
        start = end = e->position();
        choose();
        update();
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (expandedReader()) {
            e->accept();
            return;
        }
        hover = e->position();
        pointerInside = true;
        update();
        if (panning) {
            pan += e->position() - panStart;
            panStart = e->position();
            update();
            return;
        }
        if (dragging) {
            keepSelection = keepSelection || e->modifiers().testFlag(Qt::ShiftModifier) ||
                            e->modifiers().testFlag(Qt::ControlModifier);
            end = e->position();
            choose();
            update();
        }
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (expandedReader()) {
            e->accept();
            return;
        }
        if (panning && (e->button() == Qt::MiddleButton || e->button() == Qt::RightButton)) {
            panning = false;
            setCursor(Qt::IBeamCursor);
            return;
        }
        if (e->button() != Qt::LeftButton || !dragging)
            return;
        end = e->position();
        keepSelection = keepSelection || e->modifiers().testFlag(Qt::ShiftModifier) ||
                        e->modifiers().testFlag(Qt::ControlModifier);
        choose();
        dragging = false;
        update();
        if (!ready || chosen.isEmpty()) {
            const auto area = imageRect();
            const double scale = image.width() / area.width();
            QRectF selection(start, end);
            selection = selection.normalized();
            if (selection.width() < 6 && selection.height() < 6)
                selection = QRectF(end - QPointF(180, 60), QSizeF(360, 120));
            // A flat drag is read with enough around it for whole lines of text.
            if (selection.height() < minimumRead)
                selection.adjust(0, -(minimumRead - selection.height()) / 2, 0,
                                 (minimumRead - selection.height()) / 2);
            if (selection.width() < minimumRead)
                selection.adjust(-(minimumRead - selection.width()) / 2, 0,
                                 (minimumRead - selection.width()) / 2, 0);
            QRect crop =
                QRectF((selection.topLeft() - area.topLeft()) * scale, selection.size() * scale)
                    .toAlignedRect()
                    .adjusted(-12, -12, 12, 12)
                    .intersected(image.rect());
            if (cardsMode() || keepSelection) {
                if (!crop.isEmpty()) {
                    const auto path =
                        regionShots.filePath(QUuid::createUuid().toString(QUuid::Id128) + ".png");
                    if (!image.copy(crop).save(path)) {
                        notify(UiText::tr("Could not prepare this region. Select again to retry."),
                               0, true);
                        return;
                    }
                    const QRectF raw = rawSelection();
                    const bool click = QLineF(start, end).length() < 6;
                    // A click needs a small visible anchor until OCR supplies its word bounds.
                    const QRectF anchor = click ? raw.adjusted(-3, -3, 3, 3) : raw;
                    addRegion({}, {}, anchor,
                              {{"path", path},
                               {"offset", QJsonArray{crop.x(), crop.y()}},
                               {"rect", QJsonArray{raw.x(), raw.y(), raw.width(), raw.height()}},
                               {"click", click}});
                }
                return;
            }
            pending = true;
            if (!crop.isEmpty() && recognizeRegion) {
                ready = false;
                reading = true;
                notify(UiText::tr("Reading selected area…"));
                recognizeRegion(image.copy(crop), crop.topLeft());
            }
        } else
            finish();
    }
    void leaveEvent(QEvent *event) override {
        QWidget::leaveEvent(event);
        pointerInside = false;
        update();
    }
    void wheelEvent(QWheelEvent *e) override {
        if (expandedReader()) {
            e->accept();
            return;
        }
        setZoom(zoom * std::pow(1.0015, e->angleDelta().y()), e->position());
        e->accept();
    }
    void keyPressEvent(QKeyEvent *e) override {
        if (expandedReader() && e->key() != Qt::Key_Escape) {
            e->accept();
            return;
        }
        if (e->key() == Qt::Key_Escape) {
            if (auto *popup = QApplication::activePopupWidget()) {
                popup->close();
                return;
            }
            if (auto *picker = LanguagePicker::active()) {
                picker->hidePopup();
                return;
            }
            if (closePanels() || restoreReader())
                return;
            close();
            send({{"type", "cancel"}});
        }
        if (e->matches(QKeySequence::SelectAll)) {
            retireHint();
            for (int i = 0; i < words.size(); ++i)
                chosen.insert(i);
            syncActions();
            update();
        }
        if (e->matches(QKeySequence::Copy))
            copyText();
        if (e->modifiers().testFlag(Qt::ControlModifier)) {
            if (e->key() == Qt::Key_Plus || e->key() == Qt::Key_Equal)
                setZoom(zoom * 1.4, rect().center());
            else if (e->key() == Qt::Key_Minus)
                setZoom(zoom / 1.4, rect().center());
            else if (e->key() == Qt::Key_0)
                setZoom(1, rect().center());
        }
        if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
            keepSelection = e->modifiers().testFlag(Qt::ShiftModifier) ||
                            e->modifiers().testFlag(Qt::ControlModifier);
            finish();
        }
    }

  public:
    // An area another capture mode had selected (image pixels) becomes a card, read and
    // translated as an area selected here with Shift held would be.
    void translateArea(const QRect &area) {
        const QRect raw = area.intersected(image.rect());
        if (raw.width() < 2 || raw.height() < 2)
            return;
        retireHint();
        const QRect crop = raw.adjusted(-12, -12, 12, 12).intersected(image.rect());
        const auto path = regionShots.filePath(QUuid::createUuid().toString(QUuid::Id128) + ".png");
        if (!image.copy(crop).save(path)) {
            notify(UiText::tr("Could not prepare this region. Select again to retry."), 0, true);
            return;
        }
        addRegion({}, {}, QRectF(raw),
                  {{"path", path},
                   {"offset", QJsonArray{crop.x(), crop.y()}},
                   {"rect", QJsonArray{raw.x(), raw.y(), raw.width(), raw.height()}},
                   {"click", false}});
        if (regions.contains(activeCard))
            regions[activeCard].carried = raw;
    }
    void receiveRegion(const QJsonObject &value) {
        if (value["session"].toString() != session)
            return;
        const int requestId = value["id"].toInt();
        for (auto &region : regions) {
            if (region.requestId != requestId)
                continue;
            if (value["phase"].toString() == "source") {
                const QString text = value["text"].toString();
                region.request["text"] = text;
                region.boxes = value["words"].toArray();
                region.bounds = {};
                for (const auto &word : region.boxes)
                    region.bounds = region.bounds.united(rawWordRect(word.toObject()));
                region.card->setSource(text);
                if (copySelection)
                    QApplication::clipboard()->setText(text);
                update();
            } else {
                // Text already in the remembered target language went to the automatic
                // target; the card's picker shows that, so a change of source asks for it too.
                if (region.rememberedTarget && value["phase"].toString() != "error" &&
                    otherLanguage(region.request["target"].toString(),
                                  value["target"].toString())) {
                    region.rememberedTarget = false;
                    region.request["target"] = "auto";
                    region.card->setTarget("auto");
                }
                region.card->display(value);
            }
            return;
        }
    }
    void setWords(QJsonArray data, QPoint offset = {}) {
        words = data;
        for (int i = 0; i < words.size(); ++i) {
            auto w = words[i].toObject();
            w["x"] = w["x"].toInt() + offset.x();
            w["y"] = w["y"].toInt() + offset.y();
            words[i] = w;
        }
        ready = true;
        syncActions();
        QStringList recognized;
        for (auto w : words)
            recognized << w.toObject()["text"].toString();
        setAccessibleDescription(recognized.join(' '));
        // The default place may now cover text; a place the user chose stays.
        placeToolbar();
        keepCardsClear();
        updateHint(true);
        if (pending || dragging) {
            choose();
            if (pending && !dragging)
                finish();
        }
        // The area was read but the selection crossed none of its words: "Reading…" ends with
        // what to do instead.
        if (std::exchange(reading, false) && pending && !dragging && chosen.isEmpty())
            notify(UiText::tr("No text in the selected area. Drag across the words to "
                              "translate."),
                   0, true);
        pending = false;
        update();
    }
    void showError(const QString &text) {
        notify(UiText::tr("%1 · Select an area to retry").arg(text), 0, true);
        // Words read before stay choosable when reading an area or translating fails; only
        // without any is the next selection read as an area.
        ready = !words.isEmpty();
        reading = false;
        pending = false;
        submitted = false;
    }
    std::function<void()> closed, activated;
    SnapshotView(QImage img, bool copy, std::function<void(QImage, QPoint)> recognize,
                 QScreen *targetScreen = nullptr, std::shared_ptr<SnapshotSession> group = {})
        : image(std::move(img)), recognizeRegion(std::move(recognize)), copySelection(copy),
          sharedSession(group ? group : std::make_shared<SnapshotSession>()),
          session(sharedSession->id), ownsSession(!group) {
        sharedSession->views.append(this);
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(UiText::tr("Ranslator — select text"));
        QStringList recognized;
        for (auto entry : words)
            recognized << entry.toObject()["text"].toString();
        setAccessibleDescription(recognized.join(' '));
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        toolbar = new SnapshotToolbar(this);
        toast = new SnapshotToast(this);
        // One capsule: grip · the capture modes, named · select all, copy, keep open, open in
        // translator · target language and the primary action · zoom menu and cancel.
        auto *controls = new QHBoxLayout(toolbar);
        controls->setContentsMargins(6, 6, 8, 6);
        controls->setSpacing(2);
        controls->addWidget(toolbar->grip);
        // The same labeled switcher as Translate screen and Search screen area: the other modes
        // reuse this screenshot.
        modeSwitch = Design::overlaySegments(Modes::captureSegments(), "snapshot",
                                             [this](const QString &id) { handOver(id); });
        modeSwitch->setObjectName("snapshotModes");
        modeSwitch->setAccessibleName(UiText::tr("Capture mode"));
        for (auto *segment : modeSwitch->findChildren<QPushButton *>()) {
            const auto id = segment->property("overlayMode").toString();
            if (id == "screen_translate")
                screenMode = segment, segment->setObjectName("snapshotScreenTranslate");
            else if (id == "visual_search")
                searchMode = segment, segment->setObjectName("snapshotVisualSearch");
        }
        controls->addWidget(modeSwitch);
        modesDivider = new SnapshotDivider;
        controls->addWidget(modesDivider);
        // Toolbar buttons leave keyboard focus on the screenshot, so its shortcuts keep
        // working after a click; Tab still reaches them.
        const auto tool = [](const QString &glyph, const QString &name, const QString &tip) {
            auto *action = iconButton(glyph, name);
            action->setFixedSize(32, 32);
            action->setToolTip(tip);
            action->setFocusPolicy(Qt::TabFocus);
            return action;
        };
        selectAllAction = tool("select-all", UiText::tr("Select all"),
                               UiText::tr("Select all recognized text (Ctrl+A)"));
        copyAction = tool("copy", UiText::tr("Copy text"),
                          UiText::tr("Copy the selected text, or all recognized text, without "
                                     "translating (Ctrl+C)"));
        keepOpenAction = tool("pin", UiText::tr("Keep open"),
                              UiText::tr("Keep the snapshot open and show each selection as a "
                                         "card (or hold Shift)"));
        keepOpenAction->setCheckable(true);
        keepOpenAction->setProperty("toggle", true);
        keepOpenAction->setChecked(sharedSession->keepOpen || sharedSession->multiple);
        openAction = tool("window", UiText::tr("Open in translator"),
                          UiText::tr("Edit and translate the selected or recognized text in the "
                                     "full translator"));
        for (auto *action : {selectAllAction, copyAction, keepOpenAction, openAction})
            controls->addWidget(action);
        controls->addWidget(new SnapshotDivider);
        // The target language is the shared searchable picker itself, not a panel around it:
        // click or Tab to it and type, and the list opens under the field.
        auto *arrow = label("→", "muted");
        controls->addSpacing(4);
        controls->addWidget(arrow);
        sessionTarget = static_cast<LanguagePicker *>(languages(false));
        compactLanguage(sessionTarget, "snapshotSessionTarget");
        sessionTarget->setAccessibleName(UiText::tr("Target language for new selections"));
        sessionTarget->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        sessionTarget->setFixedHeight(30);
        controls->addWidget(sessionTarget);
        controls->addSpacing(4);
        primaryAction = button(UiText::tr("Translate all"), "primary");
        primaryAction->setFocusPolicy(Qt::TabFocus);
        {
            // Wide enough for either label, so the bar keeps its size as the label changes.
            primaryAction->ensurePolished();
            QFont font = primaryAction->font();
            font.setWeight(QFont::Medium);
            const QFontMetrics metrics(font);
            primaryAction->setFixedSize(qMax(metrics.horizontalAdvance(UiText::tr("Translate all")),
                                             metrics.horizontalAdvance(UiText::tr("Translate"))) +
                                            34,
                                        32);
        }
        controls->addWidget(primaryAction);
        controls->addSpacing(4);
        moreAction = tool("more", UiText::tr("More options"), UiText::tr("Zoom"));
        moreAction->setObjectName("snapshotMore");
        moreAction->setCheckable(true);
        moreAction->setProperty("toggle", true);
        controls->addWidget(moreAction);
        auto *cancel = tool("close", UiText::tr("Cancel"), UiText::tr("Leave the snapshot (Esc)"));
        controls->addWidget(cancel);

        // The overflow menu: zoom. The modes are in the bar itself.
        moreMenu = new SnapshotPopover(this, "snapshotMoreMenu");
        moreMenu->setAccessibleName(UiText::tr("More options"));
        auto *menu = new QVBoxLayout(moreMenu);
        menu->setContentsMargins(8, 8, 8, 8);
        menu->setSpacing(2);
        auto *zoomRow = new QHBoxLayout;
        zoomRow->setSpacing(2);
        auto *zoomOut = tool("zoom-out", UiText::tr("Zoom out"), UiText::tr("Zoom out (Ctrl+-)"));
        auto *zoomIn = tool("zoom-in", UiText::tr("Zoom in"), UiText::tr("Zoom in (Ctrl++)"));
        zoomLabel = label("100%", "zoomLevel");
        zoomLabel->setAccessibleName(UiText::tr("Zoom level"));
        zoomLabel->setMinimumWidth(50);
        zoomLabel->setAlignment(Qt::AlignCenter);
        auto *fit = button(UiText::tr("Fit"));
        fit->setProperty("quiet", true);
        fit->setFixedHeight(32);
        fit->setFocusPolicy(Qt::TabFocus);
        fit->setToolTip(UiText::tr("Fit the screenshot (Ctrl+0)"));
        zoomRow->addWidget(zoomOut);
        zoomRow->addWidget(zoomLabel);
        zoomRow->addWidget(zoomIn);
        zoomRow->addStretch();
        zoomRow->addWidget(fit);
        menu->addLayout(zoomRow);
        moreMenu->setMinimumWidth(228);

        syncModes();
        syncTargetChip();
        syncActions();
        lastHint = hintText();
        updateHint();
        notify(UiText::tr("Select text · Reading screen…"));
        hintShowing = true;

        moreMenu->visibilityChanged = [this] {
            const bool menuOpen = moreMenu->isVisible();
            {
                const QSignalBlocker blocker(moreAction);
                moreAction->setChecked(menuOpen);
            }
            toolbar->engaged = menuOpen;
            toolbar->refresh();
        };
        toolbar->dragStarted = [this] { closePanels(); };
        toolbar->moved = [this] {
            const QSize free = size() - toolbar->size();
            toolbarFraction = {free.width() > 0 ? qreal(toolbar->x()) / free.width() : .5,
                               free.height() > 0 ? qreal(toolbar->y()) / free.height() : 0};
            keepCardsClear();
            placeToast();
            update();
        };
        // Back to the default place, which again avoids covering text.
        toolbar->reset = [this] {
            placeToolbar();
            keepCardsClear();
            update();
        };
        placeToolbar();
        connect(zoomOut, &QPushButton::clicked, this,
                [this] { setZoom(zoom / 1.4, rect().center()); });
        connect(zoomIn, &QPushButton::clicked, this,
                [this] { setZoom(zoom * 1.4, rect().center()); });
        connect(fit, &QPushButton::clicked, this, [this] { setZoom(1, rect().center()); });
        connect(selectAllAction, &QPushButton::clicked, this, [this] {
            retireHint();
            for (int i = 0; i < words.size(); ++i)
                chosen.insert(i);
            syncActions();
            update();
        });
        connect(copyAction, &QPushButton::clicked, this, [this] { copyText(); });
        connect(primaryAction, &QPushButton::clicked, this, [this] {
            if (chosen.isEmpty())
                for (int i = 0; i < words.size(); ++i)
                    chosen.insert(i);
            const auto modifiers = QApplication::keyboardModifiers();
            keepSelection =
                modifiers.testFlag(Qt::ShiftModifier) || modifiers.testFlag(Qt::ControlModifier);
            finish();
        });
        connect(moreAction, &QPushButton::clicked, this,
                [this] { togglePanel(moreMenu, moreAction); });
        const auto chooseTarget = [this] {
            const auto value = languageValue(sessionTarget);
            if (value.isEmpty())
                return;
            sharedSession->targetChosen =
                sharedSession->targetChosen || value != sharedSession->target;
            sharedSession->target = value;
            // Back to the screenshot, so its shortcuts work again.
            setFocus();
            for (auto view : sharedSession->views)
                if (view)
                    view->syncSession();
        };
        connect(sessionTarget, &QComboBox::activated, this, chooseTarget);
        // A typed provider tag ("pt-BR") is committed when the field is left.
        connect(sessionTarget->lineEdit(), &QLineEdit::editingFinished, this, [this, chooseTarget] {
            if (languageValue(sessionTarget) != sharedSession->target)
                chooseTarget();
        });
        connect(keepOpenAction, &QPushButton::toggled, this, [this](bool checked) {
            sharedSession->keepOpen = checked;
            for (auto view : sharedSession->views)
                if (view)
                    view->syncSession();
        });
        connect(openAction, &QPushButton::clicked, this, [this] {
            const auto text = selectedText(true);
            if (text.isEmpty() || !Modes::host().translateText)
                return;
            const auto translateText = Modes::host().translateText;
            close();
            translateText(text);
        });
        connect(cancel, &QPushButton::clicked, this, [this] {
            close();
            send({{"type", "cancel"}});
        });
        setMouseTracking(true);
        hover = mapFromGlobal(QCursor::pos());
        setCursor(Qt::IBeamCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAccessibleName(
            UiText::tr("Screenshot text selection. Turn on Keep open, or hold Shift or Control "
                       "while selecting, for multiple translations. Control A selects all; "
                       "Control C copies; Enter translates; Escape cancels."));
        auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
        escape->setContext(Qt::WidgetWithChildrenShortcut);
        connect(escape, &QShortcut::activated, this, [this] {
            if (auto *popup = QApplication::activePopupWidget()) {
                popup->close();
                return;
            }
            if (auto *picker = LanguagePicker::active()) {
                picker->hidePopup();
                return;
            }
            if (closePanels() || restoreReader())
                return;
            close();
            send({{"type", "cancel"}});
        });
        Capture::showOnScreen(this, targetScreen ? targetScreen : Capture::fallbackScreen(), true);
        activateWindow();
        setFocus();
        if (ownsSession)
            send({{"type", "snapshot_start"}, {"session", session}});
    }
};

// What the quick popup opens for: a text whose translation is on its way, or (`lookup`) a word to
// type, which may already be given.
struct QuickOriginal {
    QString text, source = "auto";
    bool lookup = false;
};

class QuickPopup : public GlassWindow {
    QObject *readerKeys = nullptr;
    QPlainTextEdit *result;
    QLabel *caption, *readerHint;
    // Look up a word: the field to type it in, and the word that was last looked up.
    QLineEdit *lookup;
    QString lookedUpWord;
    bool looking = false, speakLookups = false;
    // How the original sounds, and Save.
    Words::Row *words = nullptr;
    QPushButton *copy, *reader;
    TranslationError *failure;
    TranslationResizeHandle *resizeHandle;
    QComboBox *source, *target;
    QHBoxLayout *route;
    QString requestedSource = "auto", requestedTarget = "auto";
    bool opening = false, reading = false, userSized = false, programmaticSize = false,
         layerShellPrepared = false;
    QuickOriginal original;
    QRect compactGeometry;
    // Where showPrepared() put the popup: layer-shell surfaces do not report their position.
    QPointer<QScreen> placedOn;
    QPoint placedAt, placedPointer;
    bool pointerAnchored = false;
    std::function<void()> dismissed;
    void fitRoute() { shareRoute(route, source, target); }
    // The height of everything around the translation: header, languages, and the rows shown now.
    int surroundings() const {
        int height = 175;
        for (const QWidget *row : {static_cast<QWidget *>(lookup), static_cast<QWidget *>(words)})
            if (!row->isHidden() || row->sizePolicy().retainSizeWhenHidden())
                height +=
                    qMax(row->sizeHint().height(), row->minimumHeight()) + layout()->spacing();
        return height;
    }
    // The height the word row asked for, and what it was given. Look up a word keeps the row's
    // place free from the start, so nothing moves when the first letter is typed.
    int wordsAsked = 0, wordsGiven = 0;
    int wordsHeight() const {
        return looking ? qMax(wordsAsked, words->minimumHeight() + layout()->spacing())
                       : wordsAsked;
    }
    void keepWordsPlace() {
        auto policy = words->sizePolicy();
        policy.setRetainSizeWhenHidden(looking);
        words->setSizePolicy(policy);
        wordsGiven = wordsHeight();
    }

    // Resizes the popup for its content and keeps it beside the pointer: the edge nearest the
    // pointer stays put, so a popup opened above the selection grows upward, and the popup
    // stays on its screen.
    void fitHeight(int height) {
        const QRect before(Placement::isLayerShell(this) ? placedAt : pos(), size());
        if (placedOn) {
            const int maxHeight = placedOn->availableGeometry().height();
            if (maxHeight > 0)
                height = qMin(height, qMax(minimumHeight(), maxHeight));
        }
        programmaticSize = true;
        resize(width(), height);
        programmaticSize = false;
        if (!isVisible() || reading || !placedOn || size() == before.size())
            return;
        placedAt = Placement::grownPosition(placedOn->availableGeometry(), before, size(),
                                            placedPointer, pointerAnchored);
        if (Placement::isLayerShell(this))
            Placement::showAt(this, placedOn, placedAt);
        else
            move(placedAt);
    }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        GlassWindow::resizeEvent(event);
        if (isVisible() && event->oldSize().isValid() && !reading && !programmaticSize)
            userSized = true;
    }
    bool event(QEvent *e) override {
        if (e->type() == QEvent::Hide && words)
            words->stop();
        if (e->type() == QEvent::WindowDeactivate && isVisible() && !opening) {
            QTimer::singleShot(0, this, [this] {
                if (!isVisible() || isActiveWindow() || QApplication::activePopupWidget() ||
                    LanguagePicker::active())
                    return;
                hide();
                if (dismissed)
                    dismissed();
            });
        }
        return GlassWindow::event(e);
    }
    void keyPressEvent(QKeyEvent *e) override {
        if (e->key() == Qt::Key_Escape) {
            if (auto *popup = QApplication::activePopupWidget()) {
                popup->close();
                return;
            }
            if (auto *picker = LanguagePicker::active()) {
                picker->hidePopup();
                return;
            }
            hide();
            if (dismissed)
                dismissed();
        } else
            GlassWindow::keyPressEvent(e);
    }

  public:
    QuickPopup(QWidget *owner, std::function<void()> expand,
               std::function<void(QString, QString)> changeLanguages, std::function<void()> dismiss)
        : GlassWindow(owner), dismissed(std::move(dismiss)) {
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        setWindowTitle(UiText::tr("Quick translation"));
        // Wide enough for "Auto · ZH → Auto · Chinese (Simplified)" in Russian as well.
        resize(470, 240);
        setMinimumSize(400, 220);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(38, 32, 38, 34);
        layout->setSpacing(12);
        auto *header = new QHBoxLayout;
        header->setSpacing(8);
        // The header states what the popup is doing; the language route is in the footer only.
        caption = label(UiText::tr("TRANSLATION"), "eyebrow");
        caption->setMinimumWidth(1);
        header->addWidget(caption, 1);
        Dictation::attachButton(header);
        // Arrows out to the corners read the translation full screen; an application window
        // opens the whole translator, as Open in translator does in Snapshot.
        reader = iconButton("expand", UiText::tr("Read translation full screen"));
        reader->setObjectName("quickReader");
        header->addWidget(reader);
        auto *expandButton = iconButton("window", UiText::tr("Open full translator"));
        expandButton->setObjectName("quickOpenTranslator");
        auto *close = iconButton("close", UiText::tr("Dismiss translation"));
        header->addWidget(expandButton);
        header->addWidget(close);
        layout->addLayout(header);
        readerHint = label(UiText::tr("Shift or Esc to return to the widget"), "muted");
        readerHint->hide();
        layout->addWidget(readerHint);
        lookup = new QLineEdit;
        lookup->setObjectName("quickLookup");
        lookup->setPlaceholderText(UiText::tr("Type a word…"));
        lookup->setAccessibleName(UiText::tr("Word to look up"));
        lookup->setMaxLength(Words::maxTerm);
        lookup->hide();
        layout->addWidget(lookup);
        failure = new TranslationError(UiText::tr("Retry quick translation"));
        layout->addWidget(failure);
        result = new QPlainTextEdit;
        result->setReadOnly(true);
        result->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        result->setObjectName("quickTranslation");
        result->setAccessibleName(UiText::tr("Quick translated text"));
        result->setFrameShape(QFrame::NoFrame);
        result->viewport()->setAutoFillBackground(false);
        result->setPlaceholderText(UiText::tr("Translating…"));
        layout->addWidget(result, 1);
        const auto grow = [this](int extra) {
            if (reading || userSized)
                return;
            fitHeight(qMax(minimumHeight(), height() + extra));
        };
        Dictionary::attachCompact(layout, result, grow);
        words = new Words::Row(Words::Place::Popup, [this, grow](int extra) {
            wordsAsked += extra;
            const int change = wordsHeight() - wordsGiven;
            wordsGiven += change;
            if (change)
                grow(change);
        });
        words->setMinimumHeight(28);
        layout->addWidget(words);
        route = new QHBoxLayout;
        route->setSpacing(6);
        source = languages(true);
        compactLanguage(source, "quickSourceLanguage");
        source->setItemText(0, UiText::tr("Auto"));
        // The only route in the popup: the detected source as a code ("Auto · ZH") and the
        // target named in full ("Auto · English").
        route->addWidget(source, 2);
        route->addWidget(label("→", "muted"));
        target = languages(false);
        compactLanguage(target, "quickTargetLanguage");
        route->addWidget(target, 3);
        copy = iconButton("copy", UiText::tr("Copy quick translation"));
        route->addWidget(copy);
        resizeHandle = new TranslationResizeHandle(this);
        route->addWidget(resizeHandle, 0, Qt::AlignBottom);
        layout->addLayout(route);
        connect(copy, &QPushButton::clicked, this,
                [this] { QApplication::clipboard()->setText(result->toPlainText()); });
        connect(close, &QPushButton::clicked, this, [this] {
            hide();
            if (dismissed)
                dismissed();
        });
        connect(expandButton, &QPushButton::clicked, this, [this, expand] {
            opening = true;
            hide();
            expand();
            opening = false;
        });
        connect(reader, &QPushButton::clicked, this, [this] { setReading(!reading); });
        auto changed = [this, changeLanguages] {
            fitRoute();
            const auto nextSource = languageValue(source), nextTarget = languageValue(target);
            if (nextSource == requestedSource && nextTarget == requestedTarget)
                return;
            // A corrected language changes how the word sounds before its translation arrives.
            if (nextSource != requestedSource)
                words->begin(looking ? lookup->text() : original.text, nextSource);
            requestedSource = nextSource;
            requestedTarget = nextTarget;
            changeLanguages(nextSource, nextTarget);
        };
        for (auto *language : {source, target}) {
            connect(language, &QComboBox::activated, this, changed);
            connect(language->lineEdit(), &QLineEdit::editingFinished, this, changed);
        }
        connect(lookup, &QLineEdit::textEdited, this, [this](const QString &text) {
            words->begin(text, languageValue(source), true);
            // What is shown belongs to the word before.
            if (lookedUpWord.isEmpty() || text.simplified() == lookedUpWord)
                return;
            lookedUpWord.clear();
            if (lookupChanged)
                lookupChanged();
            awaitWord();
        });
        connect(lookup, &QLineEdit::returnPressed, this, [this] { lookUp(); });
        connect(failure->retry, &QPushButton::clicked, this, [this, changeLanguages] {
            if (retryRequested)
                retryRequested();
            else
                changeLanguages(languageValue(source), languageValue(target));
        });
        connect(failure->provider, &QPushButton::clicked, this, [this] {
            if (!changeProvider)
                return;
            opening = true;
            hide();
            changeProvider();
            opening = false;
        });
        readerKeys =
            new ReaderKeyFilter(this, [this] { return reading; }, [this] { setReading(false); });
    }
    // Plasma Wayland: a layer-shell overlay can be placed at the pointer; see placement.hpp.
    // Set up just before the popup is first shown, not when the translator starts: creating the
    // native surface at startup disturbed the translator window's own rendering under KWin.
    void prepareLayerShell() {
        if (layerShellPrepared || isVisible())
            return;
        layerShellPrepared = true;
        Placement::useLayerShell(this);
    }
    // Nothing may call back into the popup while its base classes are destroyed.
    ~QuickPopup() override {
        delete readerKeys;
        for (auto *language : {source, target})
            if (language->lineEdit())
                disconnect(language->lineEdit(), nullptr, this, nullptr);
    }
    // Retry sends the failed request again; Change provider… opens Settings → Translation.
    std::function<void()> retryRequested, changeProvider;
    // Look up a word: Enter was pressed on a word, and a looked-up word is being changed.
    std::function<void(QString word)> lookupRequested;
    std::function<void()> lookupChanged;
    // The popup has a field to type a word in, and nothing was looked up yet.
    bool awaitsWord() const { return looking && lookedUpWord.isEmpty(); }
    bool isLookup() const { return looking; }
    void selectWord() {
        lookup->setFocus(Qt::ShortcutFocusReason);
        lookup->selectAll();
    }
    // Translates and says the word in the field. Pressed again, it says the word once more.
    void lookUp() {
        const auto word = lookup->text().simplified();
        if (word.isEmpty())
            return;
        if (word != lookedUpWord) {
            lookedUpWord = word;
            words->begin(word, languageValue(source));
            busy();
            if (lookupRequested)
                lookupRequested(word);
        }
        if (speakLookups && Words::canSpeak())
            words->speak(false);
    }
    bool isReading() const { return reading; }
    void setReading(bool expanded) {
        if (reading == expanded)
            return;
        const bool wasVisible = isVisible();
        opening = true;
        programmaticSize = true;
        if (expanded)
            compactGeometry = geometry();
        reading = expanded;
        setProperty("expandedReader", reading);
        readerHint->setVisible(reading);
        resizeHandle->setVisible(!reading);
        reader->setAccessibleName(reading ? UiText::tr("Return to translation widget")
                                          : UiText::tr("Read translation full screen"));
        reader->setToolTip(reader->accessibleName());
        reader->setProperty("glyph", reading ? "collapse" : "expand");
        reader->update();
        if (reading) {
            if (!Placement::fill(this, placedOn ? placedOn.data() : screen()))
                Capture::showOnScreen(this, screen(), true);
        } else if (Placement::isLayerShell(this)) {
            resize(compactGeometry.size());
            if (wasVisible)
                Placement::showAt(this, placedOn, placedAt);
        } else {
            setWindowState(Qt::WindowNoState);
            setGeometry(compactGeometry);
            if (wasVisible)
                show();
        }
        programmaticSize = false;
        result->setFocus();
        QTimer::singleShot(120, this, [this] { opening = false; });
    }
    void begin(const QJsonObject &config, const QuickOriginal &text = {},
               QScreen *targetScreen = nullptr, bool reveal = true) {
        opening = true;
        if (reading) {
            hide();
            setReading(false);
        }
        original = text;
        looking = text.lookup;
        keepWordsPlace();
        lookedUpWord.clear();
        speakLookups = config["pronunciation"].toObject()["speak_lookups"].toBool(true);
        result->clear();
        result->show();
        copy->setEnabled(false);
        failure->hide();
        if (!looking && lookup->hasFocus())
            result->setFocus(Qt::OtherFocusReason);
        lookup->setVisible(looking);
        lookup->setText(looking ? text.text : QString());
        // The row about the original follows the word: under the field it is typed in, or under
        // the translation of a text the user already sees elsewhere.
        auto *rows = static_cast<QVBoxLayout *>(layout());
        rows->removeWidget(words);
        rows->insertWidget(looking ? rows->indexOf(lookup) + 1 : rows->indexOf(route), words);
        if (looking) {
            awaitWord();
            lookup->setFocus(Qt::OtherFocusReason);
        } else {
            result->setPlaceholderText(UiText::tr("Translating…"));
            caption->setText(UiText::tr("TRANSLATION"));
        }
        words->begin(text.text, text.source);
        if (!userSized)
            fitHeight(35 + surroundings());
        requestedSource = "auto";
        // A target chosen by hand earlier stays chosen; see Window::rememberTarget().
        requestedTarget = config["last_target"].toString("auto");
        if (requestedTarget.isEmpty())
            requestedTarget = "auto";
        source->setItemText(0, UiText::tr("Auto"));
        source->setToolTip(UiText::tr("Detect the source language, or choose it yourself."));
        setLanguage(source, "auto");
        target->setItemText(0, Languages::automaticTarget(config["preferred_language"].toString()));
        target->setToolTip(UiText::tr("Translate into %1; use %2 when the source already "
                                      "matches. Choose a language to override.")
                               .arg(languageName(config["preferred_language"].toString()),
                                    languageName(config["fallback_language"].toString())));
        setLanguage(target, requestedTarget);
        // Of a text that was selected, the translation is on its way already.
        words->expect(looking ? QString() : requestedTarget);
        fitRoute();
        // Wayland reports the pointer only over this app's own windows, such as Snapshot.
        const bool pointerKnown =
            targetScreen || !QGuiApplication::platformName().startsWith("wayland");
        if (reveal)
            showPrepared(targetScreen, QCursor::pos(), pointerKnown);
        else
            hide();
    }
    // Shows the popup next to `cursor` (global logical coordinates) on `targetScreen`, or in
    // the upper middle of the screen when the pointer position is unknown.
    void showPrepared(QScreen *targetScreen, QPoint cursor, bool cursorKnown = true) {
        opening = true;
        auto *screen = targetScreen ? targetScreen : Capture::fallbackScreen();
        if (!Placement::isLayerShell(this)) {
            setScreen(screen);
            winId();
            windowHandle()->setScreen(screen);
        }
        if (screen) {
            const auto area = screen->availableGeometry();
            placedOn = screen;
            placedPointer = cursor;
            pointerAnchored = cursorKnown;
            placedAt = cursorKnown ? Placement::popupPosition(area, size(), cursor)
                                   : Placement::fallbackPosition(area, size());
            Placement::showAt(this, screen, placedAt);
        }
        Activation::bringToFront(this);
        QTimer::singleShot(120, this, [this] { opening = false; });
    }
    // The controller chose the target itself (the selection was already in the remembered
    // target language): the picker shows the automatic entry, and a change of source asks
    // for it too.
    void useAutomaticTarget() {
        requestedTarget = "auto";
        setLanguage(target, "auto");
        fitRoute();
    }
    // Look up a word: nothing is on its way; the popup says what Enter does.
    void awaitWord() {
        result->clear();
        result->show();
        failure->hide();
        copy->setEnabled(false);
        caption->setText(UiText::tr("LOOK UP A WORD"));
        result->setPlaceholderText(speakLookups && Words::canSpeak()
                                       ? UiText::tr("Press Enter to hear it and translate it.")
                                       : UiText::tr("Press Enter to translate it."));
    }
    void busy() {
        words->expect(requestedTarget);
        result->clear();
        result->setPlaceholderText(UiText::tr("Translating…"));
        copy->setEnabled(false);
        caption->setText(UiText::tr("TRANSLATING"));
        failure->hide();
        result->show();
    }
    void display(const QJsonObject &value) {
        result->setFont(Design::textFont(result->font(), value["target"].toString()));
        result->setPlainText(value["text"].toString());
        // The pickers below state the route: "Auto · ZH → Auto · English".
        translatedRoute(source, value);
        caption->setText(UiText::tr("TRANSLATION"));
        // Automatic mode used another engine: which one, and why.
        caption->setToolTip(value["notice"].toString());
        if (languageValue(target) == "auto") {
            const QSignalBlocker blocker(target);
            target->setItemText(0, Languages::automaticTarget(value["target"].toString()));
        }
        fitRoute();
        copy->setEnabled(true);
        failure->hide();
        result->show();
        words->translated(value);
        const auto bounds = result->fontMetrics().boundingRect(
            QRect(0, 0, qMax(180, result->viewport()->width() - 8), 2000), Qt::TextWordWrap,
            value["text"].toString());
        if (!reading && !userSized)
            fitHeight(surroundings() + qBound(35, bounds.height(), 265));
    }
    // A failed translation offers Retry and Change provider…; other problems (a capture that
    // failed, no selection) are explained in the result area.
    void error(const QString &message, bool translationFailed = true) {
        words->expect({});
        caption->setText(UiText::tr("COULD NOT TRANSLATE"));
        result->clear();
        result->setPlaceholderText(QString());
        if (!translationFailed) {
            failure->hide();
            result->show();
            result->setPlainText(message);
            copy->setEnabled(false);
            return;
        }
        // The error row takes the result's place, and the popup grows to fit it.
        result->hide();
        failure->showMessage(message);
        copy->setEnabled(false);
        if (!reading && !userSized) {
            layout()->activate();
            fitHeight(qMax(height(), layout()->totalHeightForWidth(width())));
        }
    }
};

class Window : public GlassWindow {
    QJsonObject config;
    Portal portal;
    Autostart *autostart;
    QAction *autostartAction = nullptr;
    QPointer<QCheckBox> autostartToggle;
    QPointer<QLabel> autostartDetail;
    QPointer<QPushButton> loginSettingsButton;
    QString autostartError;
    QJsonObject updateInfo;
    QPushButton *updateBanner = nullptr;
    QPointer<QLabel> settingsUpdateStatus;
    QPointer<QPushButton> settingsUpdateCheck;
    QPointer<QPushButton> settingsUpdateNotes;
    QPointer<QDialog> updateDialog;
    X11Shortcuts x11Shortcuts;
    AccessibilitySelection accessibleSelection;
    GnomeDesktop gnomeDesktop;
    QJsonObject pendingGnomeCapture;
    QElapsedTimer pendingGnomeCaptureTime;
    quint64 nativeSelectionGeneration = 0;
    bool nativeSelectionArmed = false;
    quint64 quickPlacementGeneration = 0;
#ifdef Q_OS_MACOS
    MacShortcuts macShortcuts{this};
#endif
    QSystemTrayIcon *tray;
    QLabel *status, *providerLabel, *route;
    QPlainTextEdit *sourceText, *translated;
    // How the original (or a word selected in it) sounds, and Save.
    Words::Row *wordRow = nullptr;
    QComboBox *sourceLanguage, *targetLanguage;
    QPushButton *translateButton, *continuousButton, *copyButton;
    QPushButton *onceButton, *stopButton;
    // The bottom action bar: Next selection, Auto translate and the capture modes, then ⋯.
    QWidget *actionBar = nullptr;
    QPushButton *snapshotButton = nullptr, *screenButton = nullptr, *searchButton = nullptr;
    QList<QPushButton *> actionButtons;
    QAction *onceAction = nullptr;
    // The "once" action: the next text selected in any app is translated, then it stops.
    static QString onceTitle() { return UiText::tr("Translate next selection"); }
    // The selection listener as the controller last reported it: "off", "once" or "continuous".
    QString listenMode = "off";
    // When Translate next selection stops waiting (Forever: no limit). The status line counts the
    // time left down while it shows what the translator listens for.
    QDeadlineTimer listenDeadline{QDeadlineTimer::Forever};
    QTimer *listenCountdown = nullptr;
    QString shownListenStatus;
    int listenSecondsLeft() const {
        if (listenDeadline.isForever())
            return 0;
        // A selection that is still settling holds the wait open after the time is up.
        return qMax<qint64>(1, (listenDeadline.remainingTime() + 999) / 1000);
    }
    // Shows the capture modes that are on, and drops labels (keeping glyph and tooltip) when the
    // bar is too narrow for them: Next selection and Auto translate first, Translate screen last.
    void fitActionBar() {
        if (!actionBar)
            return;
        screenButton->setVisible(Modes::enabled(config, "screen_translate"));
        searchButton->setVisible(Modes::enabled(config, "visual_search"));
        auto *row = static_cast<QHBoxLayout *>(actionBar->layout());
        const auto margins = row->contentsMargins();
        // A centred bar is as wide as its names; one that changes (Waiting for a selection…)
        // may take the room up to its cap, not only the width the previous names needed.
        int width = actionBar->width();
        if (auto *outer = actionBar->parentWidget(); outer && outer->layout())
            width = std::max(width, std::min(actionBar->maximumWidth(),
                                             outer->contentsRect()
                                                 .marginsRemoved(outer->layout()->contentsMargins())
                                                 .width()));
        int available = width - margins.left() - margins.right();
        QList<QPushButton *> shown;
        for (auto *b : actionButtons)
            if (!b->isHidden())
                shown << b;
        available -= 36 + row->spacing() * shown.size(); // ⋯ and the gaps
        int needed = 0;
        for (auto *b : shown) {
            b->setText(b->property("label").toString());
            needed += b->sizeHint().width();
        }
        // Translate screen keeps its name longest: it is the mode people miss. A listener that
        // is on keeps its name even longer, so «Waiting for a selection…» stays readable.
        QList<QPushButton *> dropOrder{onceButton, continuousButton, snapshotButton, searchButton,
                                       screenButton};
        for (auto *listener : {onceButton, continuousButton})
            if (listener->isChecked())
                dropOrder.move(dropOrder.indexOf(listener), dropOrder.size() - 1);
        for (auto *b : dropOrder) {
            if (b->isHidden())
                continue;
            const bool compact = needed > available;
            if (compact) {
                needed -= b->sizeHint().width() - 36;
                b->setText({});
            }
            b->setMaximumWidth(compact ? 36 : QWIDGETSIZE_MAX);
            // A named button never gets less than its name needs (the layout shares space
            // evenly otherwise and clips long names such as «Следующее выделение»).
            b->setMinimumWidth(compact ? 36 : b->sizeHint().width());
        }
        actionBar->updateGeometry();
    }
    // Each action's tooltip says what it does and its current shortcut. A listening action
    // says that it is on and how to turn it off: its button, its shortcut or Esc.
    void syncActionTips() {
        const auto withKeys = [this](const QString &text, const char *id) {
            const auto keys = bindingDescription(id);
            return keys.isEmpty() ? text : text + " · " + keys;
        };
        const int limit = config.value("select_timeout_seconds").toInt(5);
        onceButton->setToolTip(withKeys(
            listenMode == "once"
                ? (listenDeadline.isForever()
                       ? UiText::tr("Waiting for you to select text in another app. Click or "
                                    "press Esc to stop waiting.")
                       : UiText::tr("Waiting for you to select text in another app; stops "
                                    "waiting after %n s. Click or press Esc to stop now.",
                                    nullptr, limit))
            : limit > 0 ? UiText::tr("Translate the next text you select in any app within %n "
                                     "s, then stop.",
                                     nullptr, limit)
                        : UiText::tr("Translate the next text you select in any app, then stop."),
            "once"));
        continuousButton->setToolTip(withKeys(
            listenMode == "continuous"
                ? UiText::tr("Auto translate is on: every text you select in other apps is "
                             "translated. Click or press Esc to turn it off.")
                : UiText::tr("Translate every text you select in other apps until you turn it "
                             "off."),
            "continuous"));
        snapshotButton->setToolTip(withKeys(
            UiText::tr("Snapshot: freeze the screen and select text to translate"), "snapshot"));
        screenButton->setToolTip(
            withKeys(UiText::tr("Translate screen: translate all text on the screen in place"),
                     "screen_translate"));
        searchButton->setToolTip(withKeys(UiText::tr("Search screen area: select part of the "
                                                     "screen and search for it on the web"),
                                          "visual_search"));
    }
    // The bar, the tray and the status line follow the listener the controller reports, never
    // a click that the controller has not answered yet. While waiting for a selection, the
    // button says so and offers to stop (×); Auto translate keeps its name, tinted, with a dot.
    void syncListenState() {
        const bool once = listenMode == "once", continuous = listenMode == "continuous";
        onceButton->setChecked(once);
        onceButton->setProperty("toggle", once);
        onceButton->setProperty("glyph", once ? "close" : "select");
        onceButton->setProperty("label",
                                once ? UiText::tr("Waiting for a selection…") : onceTitle());
        onceButton->setAccessibleDescription(once ? UiText::tr("Waiting for a selection…")
                                                  : QString());
        continuousButton->setChecked(continuous);
        if (onceAction)
            onceAction->setChecked(once);
        if (autoTranslateAction)
            autoTranslateAction->setChecked(continuous);
        syncActionTips();
        fitActionBar();
        onceButton->update();
    }

    // A capture mode (Snapshot, Translate screen, Search area, or a Snapshot of an opened image)
    // hides every Ranslator window (the translator, Settings and the dialogs opened from them) so
    // that none is in the screenshot. They return when the mode ends, whatever ended it, in their
    // previous stacking order, with their size, state and focus, the one that was active on top;
    // one that was not open stays closed. Switching from one capture mode to another is still
    // the same absence.
    struct HiddenWindow {
        QPointer<QWidget> widget;
        Qt::WindowStates state;
        QRect geometry;
        QPointer<QWidget> focus;
    };
    struct ModeReturn {
        // Lowest first; with `active`, the last one was the active window.
        QList<HiddenWindow> windows;
        bool active = false;
        bool pending() const { return !windows.isEmpty(); }
    } modeReturn;
    // Windows of a return under way, shown one after another (lowest first) so the compositor
    // stacks them in that order.
    ModeReturn returning;
    QTimer *modeReturnTimer = nullptr;
    // Ranslator's windows, least recently active first, for the stacking order above.
    QList<QPointer<QWidget>> activationOrder;
    void noteActivated(QWidget *widget) {
        activationOrder.removeIf(
            [widget](const auto &window) { return !window || window == widget; });
        activationOrder.append(widget);
    }
    // The translator and the dialogs it opened (Settings, its packs and questions, Welcome).
    bool ownWindow(QWidget *widget) const {
        if (widget == this)
            return true;
        if (!widget || !widget->isWindow() || !qobject_cast<QDialog *>(widget))
            return false;
        for (auto *parent = widget->parentWidget(); parent; parent = parent->parentWidget())
            if (parent == this)
                return true;
        return false;
    }
    QList<QWidget *> openOwnWindows() const {
        QList<QWidget *> open;
        const auto windows = QApplication::topLevelWidgets();
        for (auto *widget : windows)
            if (ownWindow(widget) && widget->isVisible() &&
                (widget == this || !widget->isMinimized()))
                open.append(widget);
        return open;
    }
    static bool holds(const QList<HiddenWindow> &windows, const QWidget *widget) {
        return std::any_of(windows.begin(), windows.end(),
                           [widget](const auto &window) { return window.widget == widget; });
    }
    // Whether the translator, hidden for a capture mode, returns open (not minimized) after it.
    bool translatorReturns() const {
        for (const auto *pending : {&modeReturn, &returning})
            for (const auto &window : pending->windows)
                if (window.widget == this && !(window.state & Qt::WindowMinimized))
                    return true;
        return false;
    }
    // Called before a capture mode hides the windows. Windows opened while a mode runs, and
    // those of a return still under way, join the ones already waiting.
    void noteModeStart() {
        auto open = openOwnWindows();
        open.removeIf([this](QWidget *widget) { return holds(modeReturn.windows, widget); });
        const auto rank = [this](QWidget *widget) { return int(activationOrder.indexOf(widget)); };
        std::stable_sort(open.begin(), open.end(),
                         [&rank](QWidget *a, QWidget *b) { return rank(a) < rank(b); });
        auto *active = QApplication::activeWindow();
        const bool openActive = active && open.removeOne(active);
        if (openActive)
            open.append(active);
        auto next = std::exchange(modeReturn, {});
        for (auto *widget : open)
            next.windows.append(
                {widget, widget->windowState(), widget->geometry(), widget->focusWidget()});
        if (openActive)
            next.active = true;
        auto rest = std::exchange(returning, {});
        rest.windows.removeIf([&next](const auto &window) {
            return !window.widget || holds(next.windows, window.widget);
        });
        if (!rest.windows.isEmpty()) {
            next.windows.append(rest.windows);
            next.active = rest.active;
        }
        modeReturn = next;
    }
    // Hides the windows noted by noteModeStart(), topmost first.
    void hideForMode() {
        for (auto it = modeReturn.windows.crbegin(); it != modeReturn.windows.crend(); ++it)
            if (it->widget && it->widget != this)
                it->widget->hide();
        hide();
    }
    bool snapshotOpen() const {
        return std::any_of(snapshotViews.begin(), snapshotViews.end(),
                           [](const auto &view) { return view && view->isVisible(); });
    }
    // Whether the capture mode `id` ("snapshot", "screen_translate" or "visual_search") is
    // running: its screenshot is being taken or its full-screen view is open.
    bool captureModeActive(const QString &id) const {
        if (captureInFlight && capturePurpose == id)
            return true;
        return id == "snapshot" ? snapshotOpen() : Modes::open(id);
    }
    // After anything that may end a capture mode; the check runs once the event that ended it
    // is handled, so a mode handing over to another one does not bring the translator back.
    void scheduleModeReturn() {
        if (modeReturn.pending() && modeReturnTimer)
            modeReturnTimer->start();
    }
    void returnAfterMode() {
        if (!modeReturn.pending() || captureInFlight || snapshotOpen() ||
            Modes::open("screen_translate") || Modes::open("visual_search"))
            return;
        returning = std::exchange(modeReturn, {});
        returnNextWindow();
    }
    // Shows the lowest window still waiting, then the next one once the compositor has mapped
    // it: shown together, the compositor may stack or activate them out of order.
    void returnNextWindow() {
        // Closed meanwhile, or already back, such as a result opened in the translator.
        returning.windows.removeIf([](const auto &window) {
            return !window.widget || (window.widget->isVisible() && !window.widget->isMinimized());
        });
        while (returning.pending()) {
            const auto next = returning.windows.takeFirst();
            auto *widget = next.widget.data();
            const bool last = !returning.pending(), activate = last && returning.active;
            if (last)
                returning = {};
            if (next.state & Qt::WindowMinimized) {
                widget->showMinimized();
                continue;
            }
            if (!(next.state & (Qt::WindowMaximized | Qt::WindowFullScreen)))
                widget->setGeometry(next.geometry);
            if (activate)
                Activation::bringToFront(widget);
            else
                widget->show();
            const QPointer<QWidget> focus =
                next.focus ? next.focus : QPointer<QWidget>(widget == this ? sourceText : nullptr);
            if (focus) {
                focus->setFocus(Qt::OtherFocusReason);
                QTimer::singleShot(0, widget, [widget, focus] {
                    if (focus && widget->isVisible() && QApplication::activeWindow() == widget)
                        focus->setFocus(Qt::OtherFocusReason);
                });
            }
            if (last)
                return;
            // Waits until the window is on screen (at most 400 ms), then one more frame.
            auto waited = std::make_shared<QElapsedTimer>();
            waited->start();
            auto *poll = new QTimer(this);
            poll->setInterval(15);
            connect(poll, &QTimer::timeout, this, [this, poll, waited, guard = QPointer(widget)] {
                const bool exposed =
                    guard && guard->windowHandle() && guard->windowHandle()->isExposed();
                if (!exposed && guard && waited->elapsed() < 400)
                    return;
                poll->stop();
                poll->deleteLater();
                QTimer::singleShot(exposed ? 30 : 0, this, [this] { returnNextWindow(); });
            });
            poll->start();
            return;
        }
    }
    // A capture mode's button, tray entry or shortcut pressed while that mode runs ends it.
    void endCaptureMode(const QString &id) {
        if (captureInFlight && capturePurpose == id)
            cancelCapture();
        if (id == "snapshot")
            closeSnapshots();
        else
            Modes::close(id);
        scheduleModeReturn();
    }
    // The action of a capture mode (its button, tray entry or shortcut): starts the mode, or
    // ends it when it already runs. A repeat just after the start is a double press, which
    // capture() ignores so the screenshot that is about to arrive is kept.
    void captureModeAction(const QString &id) {
        const bool justStarted = captureInFlight && capturePurpose == id &&
                                 captureStarted.isValid() && captureStarted.elapsed() < 1500;
        if (!justStarted && captureModeActive(id))
            endCaptureMode(id);
        else if (id == "snapshot")
            capture();
        else
            Modes::action(id);
    }
    // Stops a screenshot that is being taken, whoever asked for it.
    void cancelCapture() {
        ++captureGeneration;
        captureCancelled();
        portal.cancelScreenshots();
        gnomeDesktop.cancelCapture();
        if (captureSelector)
            captureSelector->close();
        if (captureProcess)
            captureProcess->kill();
    }
    QProgressBar *progress;
    TranslationError *translationError = nullptr;
    // The last request sent for translation, so Retry can send it again.
    QJsonObject lastRequest;
    // The newest translation, and the text it is one of.
    QJsonObject answer;
    QString answeredText;
    QAction *autoTranslateAction = nullptr;
    QPointer<QDialog> settings;
    QPointer<QLabel> settingsError;
    QPointer<SnapshotView> overlay;
    QList<QPointer<SnapshotView>> snapshotViews;
    std::shared_ptr<SnapshotSession> snapshotSession;
    struct OcrTarget {
        QPointer<SnapshotView> view;
        QRect crop;
        QPoint offset;
    };
    QHash<QString, QList<OcrTarget>> ocrTargets;
    QuickPopup *quick = nullptr;
    bool quickSession = false;
    bool quickPending = false;
    QString translationRequest;
    // Translate-as-you-type: a debounce timer and the last text/language pair that was sent.
    QTimer *typingTimer = nullptr;
    QString lastRequestKey;
    QLabel *characterCount = nullptr;
    QPushButton *swapButton = nullptr, *clearButton = nullptr;
    QPushButton *listenSource = nullptr, *listenResult = nullptr;
    // One-click target languages under the language bar (recent hand-picked targets).
    QHBoxLayout *chipRow = nullptr;
    QList<QPointer<QPushButton>> chips;
    // When the translator last lost activation: a tray click may arrive just after.
    QElapsedTimer lastDeactivated;
    QPointer<QDialog> welcome;
    bool closeSettingsAfterSave = false;
    std::function<void()> settingsSaved;
    std::function<void(const QString &)> settingsPlaintextPrompt;
    std::function<void(const QString &, const QString &, const QJsonValue &)>
        settingsOptionRemembered;
    // The interface language this process started with (the setting, such as "system").
    QString startedInterfaceLanguage;
    // Restart now: saving first, then waiting for the new process to report.
    bool restartAfterSave = false, restartWaiting = false;
    unsigned restartAttempt = 0;
    // Restart now needs a process that outlives this one. A Flatpak sandbox ends with its main
    // process, and RANSLATOR_UI_LANGUAGE from the user's environment would keep the language.
    static bool restartAvailable() {
        return !interfaceLanguageFromEnvironment && !QFile::exists("/.flatpak-info");
    }
    void showRestartState(const QString &text, bool failed) {
        setStatus(text);
        if (settingsError) {
            settingsError->setStyleSheet(failed ? "" : "color: #4f8c73;");
            settingsError->setText(text);
        }
        if (settings)
            if (auto *restartNow =
                    settings->findChild<QPushButton *>("restartForInterfaceLanguage"))
                restartNow->setEnabled(!restartWaiting);
    }
    // Settings → Restart now, once the settings are saved: starts this Ranslator again and quits
    // when the new process reports that it runs (see restartVariable). If it cannot start or does
    // not report in time, this one keeps running.
    void restart() {
        auto next = Desktop::relaunch(QCoreApplication::applicationFilePath(), startupArguments,
                                      QProcessEnvironment::systemEnvironment());
        // The new process opens Settings again, now in the chosen language.
        next.arguments.prepend("--settings");
        if (interfaceLanguageFromSettings)
            next.environment.remove("RANSLATOR_UI_LANGUAGE");
        next.environment.insert(restartVariable,
                                QString::number(QCoreApplication::applicationPid()));
        if (next.program.isEmpty() ||
            !Desktop::launcher.startDetached(next.program, next.arguments, next.environment)) {
            restartFailed();
            return;
        }
        restartWaiting = true;
        const auto attempt = ++restartAttempt;
        QTimer::singleShot(restartReportTimeout, this, [this, attempt] {
            if (restartWaiting && attempt == restartAttempt)
                restartFailed();
        });
        showRestartState(UiText::tr("Restarting Ranslator…"), false);
    }
    void restartFailed() {
        restartWaiting = false;
        showRestartState(UiText::tr("Could not restart Ranslator. Quit it and start it again to "
                                    "use the new interface language."),
                         true);
    }
    // The new process runs and waits for this one to exit.
    void restarted() {
        if (!std::exchange(restartWaiting, false))
            return;
        send({{"type", "quit"}});
        quitApplication();
    }
    // Text panes stack vertically and sit side by side in a wide window.
    QBoxLayout *panes = nullptr;
    QPushButton *maximizeButton = nullptr;
    QWidget *languageBar = nullptr, *tagline = nullptr;
    // The height before a long text made the window taller, 0 while it has not grown. A shorter
    // text returns toward it, Clear returns to it, and a height set by hand replaces it.
    int heightBeforeText = 0;
    // The height the text last gave the window, to tell its own resizes from the user's.
    int textHeight = 0;
    QTimer *fitTimer = nullptr;
    // Runs while someone types or deletes: a shorter text shrinks the window only after it.
    QTimer *typingPause = nullptr;
    // The text was replaced as a whole, or typing paused: the next fit may shrink the window.
    bool textReplaced = false;
    // A translation for the window is on its way. The height waits for it instead of following
    // the cleared or dimmed result shown meanwhile, so it does not shrink and grow back.
    bool resultPending = false;
    QTemporaryDir shots{Capture::temporaryDirectoryTemplate()};
    QList<QAction *> shortcuts;
    QString translatedSource, translatedTarget;
    bool smokeMode;
    bool readingSelection = false;
    QElapsedTimer ignoreClipboardUntil;
    bool selectionFocus = false;
    unsigned captureGeneration = 0;
    bool captureNeedsFrameDelay = false;
    QPointer<QProcess> captureProcess;
    QPointer<QScreen> captureScreen;
    QPointer<QWidget> captureSelector;
    quint64 settingsRequest = 0;
    std::function<void(QJsonObject)> onModels, onPacks, onRuntimes, onNetworkTest;
    // Settings → Text recognition: which chosen OCR models are installed (every packs_list).
    std::function<void(const QJsonObject &)> onOcrStatus;
    void syncAutostart() {
        const auto &state = autostart->state();
        const bool busy = autostart->isBusy();
        QString detail =
            busy ? UiText::tr("Waiting for the system… Approve its permission dialog if shown.")
                 : state.detail;
        if (!autostartError.isEmpty() && !busy)
            detail = autostartError + "\n" + detail;
        if (autostartAction) {
            QSignalBlocker blocker(autostartAction);
            autostartAction->setChecked(state.enabled || state.requiresApproval);
            autostartAction->setEnabled(state.supported && !busy);
            autostartAction->setText(busy ? UiText::tr("Start at login — applying…")
                                     : state.requiresApproval
                                         ? UiText::tr("Start at login — approval needed")
                                     : !state.known ? UiText::tr("Start at login — not verified")
                                                    : UiText::tr("Start at login"));
            autostartAction->setToolTip(detail);
        }
        if (autostartToggle) {
            QSignalBlocker blocker(autostartToggle);
            autostartToggle->setChecked(state.enabled || state.requiresApproval);
            autostartToggle->setEnabled(state.supported && !busy);
            autostartToggle->setToolTip(detail);
        }
        if (autostartDetail)
            autostartDetail->setText(detail);
        if (loginSettingsButton)
            loginSettingsButton->setVisible(state.requiresApproval);
    }
    void changeAutostart(bool enabled) {
        autostartError.clear();
        autostart->setEnabled(enabled);
        syncAutostart();
    }
    QString appVersion() const {
        const auto reported = updateInfo["current"].toString();
        return reported.isEmpty() ? config["_app_version"].toString() : reported;
    }
    QString installKind() const { return config["_install_kind"].toString("portable"); }
    void syncUpdateUi() {
        const QString state = updateInfo["state"].toString();
        const QString latest = updateInfo["latest"].toString();
        const QString current = appVersion();
        const QString url = updateInfo["url"].toString();
        const QString err = updateInfo["error"].toString();
        const bool manual = updateInfo["manual"].toBool();
        const bool available = (state == "available") && !latest.isEmpty() && isAllowedReleaseUrl(url);
        if (updateBanner) {
            if (available) {
                updateBanner->setText(UiText::tr("Update %1 available").arg(latest));
                updateBanner->setToolTip(UiText::tr("View release notes for %1").arg(latest));
                updateBanner->show();
            } else {
                updateBanner->hide();
            }
        }
        if (settingsUpdateCheck) {
            const bool checking = (state == "checking");
            settingsUpdateCheck->setEnabled(!checking);
            settingsUpdateCheck->setText(checking ? UiText::tr("Checking…")
                                                  : UiText::tr("Check now"));
        }
        if (settingsUpdateNotes)
            settingsUpdateNotes->setVisible(available);
        if (settingsUpdateStatus) {
            settingsUpdateStatus->setStyleSheet("");
            if (state == "checking") {
                settingsUpdateStatus->setText(UiText::tr("Checking for updates…"));
            } else if (available) {
                settingsUpdateStatus->setStyleSheet("color: #4f8c73;");
                settingsUpdateStatus->setText(
                    current.isEmpty()
                        ? UiText::tr("Update %1 available").arg(latest)
                        : UiText::tr("Update available: %1 → %2").arg(current, latest));
            } else if (state == "error" && manual) {
                settingsUpdateStatus->setStyleSheet(
                    QString("color: %1;").arg(Design::errorColor().name()));
                settingsUpdateStatus->setText(
                    err.isEmpty() ? UiText::tr("Could not check for updates right now.") : err);
            } else if (state == "up_to_date") {
                settingsUpdateStatus->setText(
                    current.isEmpty()
                        ? UiText::tr("You are up to date.")
                        : UiText::tr("Version %1 · Up to date").arg(current));
            } else {
                settingsUpdateStatus->setText(
                    current.isEmpty() ? UiText::tr("Not checked yet.")
                                      : UiText::tr("Version %1").arg(current));
            }
        }
    }
    void openUpdateDialog() { showUpdateDialog(updateInfo, false); }
    // The newest release and its notes, in the same glass card as the welcome and Settings
    // (a plain QDialog has no background of its own under the app's style sheet: it showed
    // black, with the light theme's dark text on it). `preview` (ranslator --update-preview)
    // shows the window for the latest published release whatever version runs; Skip then only
    // closes it.
    void showUpdateDialog(const QJsonObject &info, bool preview) {
        const QString latest = info["latest"].toString();
        const QString url = info["url"].toString();
        if (latest.isEmpty() || !isAllowedReleaseUrl(url))
            return;
        if (updateDialog) {
            if (!smokeMode)
                Activation::bringToFront(updateDialog);
            return;
        }
        QWidget *owner = settings ? static_cast<QWidget *>(settings.data())
                                  : static_cast<QWidget *>(this);
        auto *dialog = new GlassDialog(owner);
        updateDialog = dialog;
        dialog->setObjectName("updateDialog");
        dialog->setProperty("preview", preview);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(UiText::tr("Update available"));
        dialog->setWindowModality(Qt::WindowModal);
        dialog->setMinimumWidth(520);
        dialog->resize(560, 560);
        auto *layout = new QVBoxLayout(dialog);
        layout->setContentsMargins(30, 26, 30, 26);
        layout->setSpacing(10);
        auto *top = new QHBoxLayout;
        top->addWidget(
            label(preview ? UiText::tr("UPDATE WINDOW PREVIEW") : UiText::tr("UPDATE AVAILABLE"),
                  "eyebrow"));
        top->addStretch();
        auto *close = iconButton("close", UiText::tr("Close update window"));
        close->setObjectName("updateDialogClose");
        top->addWidget(close);
        layout->addLayout(top);
        const QString current = appVersion();
        auto *heading = label(current.isEmpty() || current == latest
                                  ? UiText::tr("Ranslator %1").arg(latest)
                                  : UiText::tr("Ranslator %1 → %2").arg(current, latest),
                              "updateDialogHeading");
        heading->setWordWrap(true);
        layout->addWidget(heading);
        layout->addSpacing(4);
        auto *card = new GlassSurface;
        card->setObjectName("updateDialogNotesCard");
        auto *cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(16, 12, 6, 12);
        auto *notes = new QPlainTextEdit;
        notes->setObjectName("updateDialogNotes");
        notes->setReadOnly(true);
        notes->setFrameShape(QFrame::NoFrame);
        notes->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        const QString body = info["notes"].toString().trimmed();
        notes->setPlainText(body.isEmpty() ? UiText::tr("No release notes provided.") : body);
        notes->setMinimumHeight(220);
        cardLayout->addWidget(notes);
        layout->addWidget(card, 1);
        const QString kind = installKind();
        const QString installNote =
            kind == "package_manager"
                ? UiText::tr("Installed via a package manager. Update Ranslator using your "
                             "system's package manager, or open the release page on GitHub.")
            : kind == "flatpak"
                ? UiText::tr("Installed via Flatpak. Update Ranslator through your software "
                             "store or Flatpak, or open the release page on GitHub.")
                : UiText::tr("Download the new release from the GitHub release page.");
        auto *hint = label(installNote, "muted");
        hint->setObjectName("updateDialogInstallHint");
        hint->setProperty("muted", true);
        hint->setWordWrap(true);
        layout->addWidget(hint);
        layout->addSpacing(6);
        auto *row = new QHBoxLayout;
        row->setSpacing(10);
        auto *skip = button(UiText::tr("Skip this version"));
        skip->setObjectName("updateSkipVersion");
        auto *closeBtn = button(UiText::tr("Close"));
        closeBtn->setObjectName("updateCloseDialog");
        auto *openBtn = button(UiText::tr("Open release page"), "primary");
        openBtn->setObjectName("updateOpenRelease");
        openBtn->setDefault(true);
        for (auto *b : {skip, closeBtn, openBtn})
            b->setFixedHeight(36);
        row->addWidget(skip);
        row->addStretch();
        row->addWidget(closeBtn);
        row->addWidget(openBtn);
        layout->addLayout(row);
        connect(openBtn, &QPushButton::clicked, dialog, [url] {
            if (isAllowedReleaseUrl(url))
                openExternalUrl(QUrl(url));
        });
        connect(skip, &QPushButton::clicked, dialog, [this, dialog, latest, preview] {
            if (!preview) {
                send({{"type", "update_skip"}, {"version", latest}});
                updateInfo["state"] = "up_to_date";
                updateInfo["latest"] = "";
                syncUpdateUi();
            }
            dialog->accept();
        });
        connect(close, &QPushButton::clicked, dialog, &QDialog::reject);
        connect(closeBtn, &QPushButton::clicked, dialog, &QDialog::reject);
        dialog->open();
        if (!smokeMode)
            Activation::bringToFront(dialog);
    }
    void updateLanguageHint() {
        Languages::seedRecent(recentTargets() +
                              QStringList{config["preferred_language"].toString(),
                                          config["fallback_language"].toString()});
        const QSignalBlocker blocker(targetLanguage);
        targetLanguage->setItemText(
            0, Languages::automaticTarget(config["preferred_language"].toString()));
        targetLanguage->setToolTip(UiText::tr("Translate into %1; use %2 when the source already "
                                              "matches. Choose a language to override.")
                                       .arg(languageName(config["preferred_language"].toString()),
                                            languageName(config["fallback_language"].toString())));
    }
    void setStatus(QString text) {
        status->setText(text);
        status->setToolTip(text);
    }
    void syncSelectionFocus() {
        const auto *active = QApplication::activeWindow();
        // Wayland may retain ApplicationActive after our last window is hidden. Only an
        // actually visible focused window should suppress text from the selection watcher.
        const bool focused = active && active->isVisible() &&
                             QGuiApplication::applicationState() == Qt::ApplicationActive;
        if (focused == selectionFocus)
            return;
        selectionFocus = focused;
        send({{"type", "focus"}, {"active", focused}});
    }
    // The status line while nothing runs: what the translator listens for.
    QString listenStatus() const {
        if (listenMode == "once" && !listenDeadline.isForever())
            return UiText::tr("Select text in another app within %n s to translate it · Esc "
                              "stops waiting",
                              nullptr, listenSecondsLeft());
        return listenMode == "once"
                   ? UiText::tr("Select text in another app to translate it · Esc stops waiting")
               : listenMode == "continuous" ? UiText::tr("Auto translate is on · Esc turns it off")
                                            : UiText::tr("Ready");
    }
    void showListenStatus() {
        shownListenStatus = listenStatus();
        setStatus(shownListenStatus);
    }
    // Each second, while the status line still shows the wait and not other news.
    void tickListenCountdown() {
        if (listenMode != "once" || listenDeadline.isForever()) {
            listenCountdown->stop();
            return;
        }
        if (status->text() == shownListenStatus)
            showListenStatus();
    }
    void working(bool busy) {
        progress->setVisible(busy);
        translateButton->setText(busy ? UiText::tr("Translate again") : UiText::tr("Translate"));
        stopButton->setEnabled(busy || continuousButton->isChecked() || onceButton->isChecked());
        stopButton->setVisible(stopButton->isEnabled());
        if (!busy)
            setResultStale(false);
    }
    // While a newer request runs, the previous translation stays readable but dimmed.
    void setResultStale(bool stale) {
        if (translated->property("stale").toBool() == stale)
            return;
        translated->setProperty("stale", stale);
        translated->style()->unpolish(translated);
        translated->style()->polish(translated);
        translated->update();
    }
    QString requestKey(const QString &text) const {
        return languageValue(sourceLanguage) + QChar(0x1f) + languageValue(targetLanguage) +
               QChar(0x1f) + text.trimmed();
    }
    QString requestKey() const { return requestKey(sourceText->toPlainText()); }
    // Text placed by the app (selection, swap, dictation) is translated by its own request.
    void setSourceText(const QString &text) {
        const QSignalBlocker blocker(sourceText->document());
        sourceText->setPlainText(text);
        updateSourceChrome();
        wordRow->begin(text, languageValue(sourceLanguage));
        // A new text as a whole: the window may fit it, shorter or taller.
        textReplaced = true;
        fitTimer->start();
    }
    // Typing and deleting wait for a pause before a shorter text may shrink the window. A paste,
    // a text replaced in one edit, or one the app places may shrink it at once.
    void noteSourceEdit(int removed, int added) {
        const bool whole = !sourceText->hasFocus() || added - removed > 3 ||
                           added >= sourceText->document()->characterCount() - 1;
        if (whole)
            textReplaced = true;
        else
            typingPause->start();
    }
    // The awaited translation, its failure or a stop arrived: the height may follow the result.
    void resultSettled() {
        wordRow->expect({});
        if (!resultPending)
            return;
        resultPending = false;
        textReplaced = true;
        fitTimer->start();
    }
    // The row hears of a translation only while it is about the text that was translated: not
    // after the text was changed, and again when it is the same as before.
    void tellWordRow() {
        if (!answer.isEmpty() && sourceText->toPlainText().trimmed() == answeredText)
            wordRow->translated(answer);
    }
    void updateSourceChrome() {
        const auto text = sourceText->toPlainText();
        const auto count = text.size();
        characterCount->setText(count ? QLocale().toString(qlonglong(count)) : QString());
        clearButton->setVisible(count > 0);
        // With translate as you type the button is only a shortcut for "now", so it steps back
        // from the accent style that suggests it is required.
        const auto role = config["translate_as_you_type"].toBool(true) ? QString() : "primary";
        if (translateButton->objectName() != role) {
            translateButton->setObjectName(role);
            translateButton->update();
        }
        listenSource->setVisible(Words::canSpeak() && !text.trimmed().isEmpty());
        listenResult->setVisible(Words::canSpeak() && !translated->toPlainText().isEmpty());
    }
    void setupTypingConveniences() {
        typingTimer = new QTimer(this);
        typingTimer->setSingleShot(true);
        typingTimer->setInterval(700);
        connect(typingTimer, &QTimer::timeout, this, [this] { translate(true); });
        connect(sourceText->document(), &QTextDocument::contentsChange, this,
                [this](int, int removed, int added) {
                    updateSourceChrome();
                    wordRow->begin(sourceText->toPlainText(), languageValue(sourceLanguage), true);
                    tellWordRow();
                    noteSourceEdit(removed, added);
                    // Only people typing or pasting here start a request; text the app places
                    // has its own.
                    if (!sourceText->hasFocus())
                        return;
                    if (sourceText->toPlainText().trimmed().isEmpty()) {
                        typingTimer->stop();
                        lastRequestKey.clear();
                        translationRequest.clear();
                        resultPending = false;
                        translated->clear();
                        translationError->hide();
                        copyButton->setEnabled(false);
                        route->setText(UiText::tr("TRANSLATION"));
                        updateSourceChrome();
                        return;
                    }
                    if (!config["translate_as_you_type"].toBool(true))
                        return;
                    // A paste is complete already; typing waits for a short pause.
                    typingTimer->start(added - removed > 3 ? 0 : 700);
                });
        connect(translated->document(), &QTextDocument::contentsChanged, this,
                [this] { updateSourceChrome(); });
        connect(listenSource, &QPushButton::clicked, this, [this] {
            Words::listen(sourceText->toPlainText(), translatedSource.isEmpty()
                                                         ? languageValue(sourceLanguage)
                                                         : translatedSource);
        });
        connect(listenResult, &QPushButton::clicked, this,
                [this] { Words::listen(translated->toPlainText(), translatedTarget); });
        Words::whenSpeechChanges(this, [this] { updateSourceChrome(); });
        // A word selected inside the text: the word row follows it, with its sentence.
        connect(sourceText, &QPlainTextEdit::selectionChanged, this, [this] {
            const auto text = sourceText->toPlainText();
            const auto cursor = sourceText->textCursor();
            const int from = cursor.selectionStart(), to = cursor.selectionEnd();
            const auto selected = text.mid(from, to - from);
            if (Words::isWord(selected) && Words::term(selected) != Words::term(text))
                wordRow->pick(selected, Words::sentenceAround(text, from, to));
            else
                wordRow->unpick();
        });
        auto *swapKeys = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_S), this);
        connect(swapKeys, &QShortcut::activated, swapButton, &QPushButton::click);
        auto *copyKeys = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C), this);
        connect(copyKeys, &QShortcut::activated, this, [this] {
            if (copyButton->isEnabled())
                copyButton->click();
        });
        updateSourceChrome();
    }
    void showCard() {
        quickSession = false;
        if (quick)
            quick->hide();
        Activation::bringToFront(this, {}, true);
        if (welcomeDue() && !welcome && !smokeMode)
            QTimer::singleShot(0, this, [this] { showWelcome(); });
        sourceText->setFocus(Qt::OtherFocusReason);
        QTimer::singleShot(0, this, [this] {
            if (isVisible() && QApplication::activeWindow() == this)
                sourceText->setFocus(Qt::OtherFocusReason);
        });
    }

  public:
    // Tray icon: a click toggles the translator (Plasma convention), a middle click starts
    // Snapshot.
    void trayActivated(QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger) {
            toggleWindow();
        } else if (reason == QSystemTrayIcon::MiddleClick) {
            action("snapshot");
        }
    }
    // Look up a word: type it, hear it, see how it is pronounced and what it means. An open
    // translator has a field for it already; otherwise the compact popup opens with one.
    void lookUp(const QString &given = {}) {
        const auto word = given.simplified().left(Words::maxTerm);
        if ((isVisible() && !isMinimized()) || translatorReturns() ||
            !config["popup_mode"].toBool(true)) {
            showCard();
            if (word.isEmpty()) {
                sourceText->selectAll();
                return;
            }
            setLanguage(sourceLanguage, "auto");
            setSourceText(word);
            translate(false, "lookup");
            return;
        }
        // Pressed again, the shortcut is ready for the next word.
        if (quickSession && quick->isVisible() && quick->isLookup() && word.isEmpty()) {
            quick->selectWord();
            return;
        }
        // Whatever was being translated no longer belongs in the popup. Not "cancel": its reply
        // would close what opens here.
        send({{"type", "dismiss_popup"}});
        closeSnapshots();
        translationRequest.clear();
        resultPending = false;
        setLanguage(sourceLanguage, "auto");
        setLanguage(targetLanguage, rememberedTarget());
        openQuick({word, "auto", true});
        if (!word.isEmpty())
            quick->lookUp();
    }
    // The tray click and the Show translator shortcut: bring the translator forward with its
    // text field focused, or hide it when it is already in front.
    void toggleWindow() {
        const bool inFront =
            isVisible() && !isMinimized() &&
            (isActiveWindow() || (lastDeactivated.isValid() && lastDeactivated.elapsed() < 400));
        if (inFront)
            hide();
        else
            showCard();
    }
    void translateClipboard() {
        showCard();
        const auto generation = ++clipboardRequest;
        if (!QGuiApplication::platformName().startsWith("wayland"))
            return readClipboard(generation, false);
        // Wayland offers the clipboard only to the focused client: read it once the translator
        // is active (or after 1.5 s), and once more shortly after if the offer came late.
        auto *wait = new QTimer(this);
        wait->setInterval(40);
        QElapsedTimer started;
        started.start();
        connect(wait, &QTimer::timeout, this, [this, wait, started, generation] {
            if (generation == clipboardRequest && !isActiveWindow() && started.elapsed() < 1500)
                return;
            wait->stop();
            wait->deleteLater();
            readClipboard(generation, true);
        });
        wait->start();
    }
    quint64 clipboardRequest = 0;
    void readClipboard(quint64 generation, bool retry) {
        if (generation != clipboardRequest)
            return;
        const auto text = QApplication::clipboard()->text();
        if (text.trimmed().isEmpty()) {
            if (retry)
                QTimer::singleShot(300, this,
                                   [this, generation] { readClipboard(generation, false); });
            else
                setStatus(UiText::tr("The clipboard has no text to translate."));
            return;
        }
        setSourceText(text);
        translate();
    }
    void openImage() {
        FileChooser::Request request;
        request.title = UiText::tr("Translate text in an image");
        request.filters = {{UiText::tr("Images"), {"*.png", "*.jpg", "*.jpeg", "*.webp", "*.bmp"}}};
        FileChooser::choose(this, request, [this](const QString &path) {
            if (!path.isEmpty())
                loadImage(path);
        });
    }
    QString rememberedTarget() const {
        const auto target = config["last_target"].toString("auto");
        return target.isEmpty() ? QString("auto") : target;
    }
    QStringList recentTargets() const {
        QStringList codes;
        for (const auto &code : config["recent_targets"].toArray())
            if (!code.toString().isEmpty() && code.toString() != "auto")
                codes.append(code.toString());
        return codes;
    }
    // A target language chosen by hand (picker, popup or chip) is used for later selections
    // too, and across restarts. A language already among the chips keeps its place, so the
    // chips do not jump around under the pointer.
    void rememberTarget(const QString &code) {
        if (code.isEmpty())
            return;
        auto recent = recentTargets();
        if (code != "auto" && !chipTargets().contains(code)) {
            recent.prepend(code);
            while (recent.size() > 3)
                recent.removeLast();
        }
        if (code == rememberedTarget() && recent == recentTargets())
            return;
        config["last_target"] = code;
        config["recent_targets"] = QJsonArray::fromStringList(recent);
        send({{"type", "ui_state"},
              {"last_target", code},
              {"recent_targets", config["recent_targets"]}});
        updateTargetChips();
    }
    // An option chosen in a mode's own interface (the Search area toolbar's engine) is its saved
    // setting: the controller saves it with the remembered interface state, and an open Settings
    // dialog takes it as the saved value, so it is not an unsaved change there.
    void rememberModeOption(const QString &mode, const QString &key, const QJsonValue &value) {
        auto modes = config["modes"].toObject();
        auto options = modes[mode].toObject();
        if (options[key] == value)
            return;
        options[key] = value;
        modes[mode] = options;
        config["modes"] = modes;
        send({{"type", "ui_state"}, {"modes", QJsonObject{{mode, QJsonObject{{key, value}}}}}});
        if (settings && settingsOptionRemembered)
            settingsOptionRemembered(mode, key, value);
    }
    // Up to three chips: recent targets first, then the preferred and fallback languages.
    QStringList chipTargets() const {
        auto codes = recentTargets();
        for (const auto &code :
             {config["preferred_language"].toString(), config["fallback_language"].toString()})
            if (codes.size() < 3 && !code.isEmpty() && !codes.contains(code))
                codes.append(code);
        return codes.mid(0, 3);
    }
    void updateTargetChips() {
        if (!chipRow)
            return;
        for (auto &chip : chips)
            if (chip) {
                chipRow->removeWidget(chip);
                chip->hide();
                chip->deleteLater();
            }
        chips.clear();
        const auto current = languageValue(targetLanguage);
        int index = 0;
        for (const auto &code : chipTargets()) {
            const auto *entry = Languages::find(code);
            const auto name = entry ? entry->localized : code;
            auto *chip = button(entry ? entry->native : code.toUpper(), "targetChip");
            chip->setProperty("quiet", true);
            chip->setProperty("chip", true);
            chip->setProperty("language", code);
            chip->setCheckable(true);
            chip->setChecked(code == current);
            chip->setFixedHeight(28);
            chip->setFocusPolicy(Qt::TabFocus);
            chip->setAccessibleName(UiText::tr("Translate into %1").arg(name));
            chip->setToolTip(UiText::tr("Translate into %1 · %2")
                                 .arg(name, QKeySequence(Qt::ALT | (Qt::Key_1 + index))
                                                .toString(QKeySequence::NativeText)));
            connect(chip, &QPushButton::clicked, this, [this, code] { chooseTarget(code); });
            chipRow->addWidget(chip);
            chip->show(); // Widgets added to a visible window stay hidden otherwise.
            chips.append(chip);
            ++index;
        }
    }
    void syncTargetChips() {
        const auto current = languageValue(targetLanguage);
        for (auto &chip : chips)
            if (chip)
                chip->setChecked(chip->property("language").toString() == current);
    }
    void chooseTarget(const QString &code) {
        setLanguage(targetLanguage, code);
        rememberTarget(code);
        syncTargetChips();
        if (!sourceText->toPlainText().trimmed().isEmpty())
            translate(true);
    }
    // Esc in the translator: first stop waiting for a selection (Translate next selection or
    // Auto translate), then leave the text or language field, then hide the window.
    void escapePressed() {
        if (auto *popup = QApplication::activePopupWidget()) {
            popup->close();
            return;
        }
        if (auto *picker = LanguagePicker::active()) {
            picker->hidePopup();
            return;
        }
        if (listenMode == "once" || listenMode == "continuous") {
            action(listenMode); // Pressed again, the action turns its listener off.
            return;
        }
        auto *focus = focusWidget();
        const bool editingText =
            focus == sourceText && !sourceText->toPlainText().trimmed().isEmpty();
        if (focus && (editingText || qobject_cast<QLineEdit *>(focus))) {
            focus->clearFocus();
            setStatus(UiText::tr("Press Esc again to hide the translator."));
            return;
        }
        hide();
    }
    QString privacyNote() const {
        const auto provider = config["provider"].toString("auto");
        if (provider == "auto")
            return UiText::tr("Automatic mode translates on this computer with Ollama when it is "
                              "installed. Otherwise the text you translate is sent to Google "
                              "Translate, Yandex Translate or MyMemory.");
        if (provider == "ollama")
            return UiText::tr("Translations stay on this computer with Ollama.");
        if (provider == "cli")
            return UiText::tr("Translations run through your local command, which may contact "
                              "its own online service.");
        const QHash<QString, QString> names{{"google", "Google Translate"},
                                            {"yandex", "Yandex Translate"},
                                            {"deepl", "DeepL"},
                                            {"lingva", "Lingva"},
                                            {"mymemory", "MyMemory"}};
        const auto host = QUrl(config["endpoint"].toString()).host();
        const auto name = names.value(provider, host.isEmpty() ? provider : host);
        return UiText::tr("The text you translate is sent to %1.").arg(name);
    }
    // First launch: what the shortcuts do and where text goes. Any way of closing it counts as
    // seen, so it never comes back.
    void showWelcome() {
        if (welcome) {
            Activation::bringToFront(welcome);
            return;
        }
        auto *card = new GlassDialog(this);
        welcome = card;
        card->setObjectName("welcome");
        card->setAttribute(Qt::WA_DeleteOnClose);
        card->setWindowTitle(UiText::tr("Welcome to Ranslator"));
        card->setMinimumWidth(580);
        auto *layout = new QVBoxLayout(card);
        layout->setContentsMargins(46, 40, 46, 38);
        layout->setSpacing(10);
        auto *top = new QHBoxLayout;
        top->addWidget(label(UiText::tr("WELCOME"), "eyebrow"));
        top->addStretch();
        auto *close = iconButton("close", UiText::tr("Close welcome"));
        top->addWidget(close);
        layout->addLayout(top);
        auto *title = label(UiText::tr("Translate anything you can select or see."), "heading");
        title->setWordWrap(true);
        layout->addWidget(title);
        auto *intro =
            label(UiText::tr("Ranslator waits in the system tray. Use these shortcuts in any app:"),
                  "muted");
        intro->setWordWrap(true);
        layout->addWidget(intro);
        layout->addSpacing(4);
        auto *list = new GlassSurface;
        list->setObjectName("welcomeShortcuts");
        auto *rows = new QVBoxLayout(list);
        rows->setContentsMargins(16, 6, 16, 6);
        rows->setSpacing(0);
        const bool selectionKey =
            !config["translate_selection"].toObject()["sequence"].toString().isEmpty();
        struct Row {
            QString id, glyph, title, detail;
        };
        const QList<Row> entries{
            selectionKey ? Row{"translate_selection", "select", UiText::tr("Translate selection"),
                               UiText::tr("Select text in any app, then press the shortcut.")}
                         : Row{"once", "select", onceTitle(),
                               UiText::tr("Press the shortcut, then select text in any app.")},
            {"snapshot", "snapshot", UiText::tr("Snapshot"),
             UiText::tr("Drag over text on the screen to translate it.")},
            {"screen_translate", "screen", Modes::title("screen_translate"),
             UiText::tr("Translate everything on the screen in place.")},
            {"visual_search", "search-area", Modes::title("visual_search"),
             UiText::tr("Circle part of the screen to search the web for it.")},
            {"dictate", "mic", Modes::title("dictate"),
             UiText::tr("Speak instead of typing into the translator.")},
            {"look_up_word", "speak", Modes::title("look_up_word"),
             UiText::tr("Type a word to hear it, see how it is pronounced and translate it.")}};
        bool first = true;
        for (const auto &entry : entries) {
            if (Modes::title(entry.id) != entry.id && !Modes::enabled(config, entry.id))
                continue;
            if (!first) {
                auto *rule = new QFrame;
                rule->setObjectName("welcomeRule");
                rule->setFixedHeight(1);
                rows->addWidget(rule);
            }
            first = false;
            auto *row = new QHBoxLayout;
            row->setContentsMargins(0, 10, 0, 10);
            row->setSpacing(14);
            auto *icon = new QLabel;
            icon->setFixedSize(22, 22);
            const qreal ratio = qMax<qreal>(2, card->devicePixelRatioF());
            QPixmap glyph(QSize(22, 22) * ratio);
            glyph.setDevicePixelRatio(ratio);
            glyph.fill(Qt::transparent);
            {
                QPainter painter(&glyph);
                Design::drawGlyph(painter, entry.glyph, QRectF(1, 1, 20, 20),
                                  Design::theme().accent, false);
            }
            icon->setPixmap(glyph);
            row->addWidget(icon, 0, Qt::AlignVCenter);
            auto *text = new QVBoxLayout;
            text->setSpacing(2);
            text->addWidget(label(entry.title, "rowTitle"));
            auto *detail = label(entry.detail, "muted");
            detail->setWordWrap(true);
            text->addWidget(detail);
            row->addLayout(text, 1);
            const auto keys = bindingDescription(entry.id.toUtf8().constData());
            if (keys.isEmpty()) {
                // No shortcut yet: one click leads to the place where it is set.
                auto *set = button(UiText::tr("Set shortcut…"), "welcomeSetShortcut");
                set->setToolTip(UiText::tr(
                    "Choose a shortcut in Settings → Shortcuts, or start it from the tray menu."));
                connect(set, &QPushButton::clicked, this, [this, card] {
                    card->accept();
                    openSettings();
                    if (settings)
                        namedPreviewPage(settings, UiText::tr("Shortcuts"));
                });
                row->addWidget(set, 0, Qt::AlignVCenter);
            } else {
                row->addWidget(label(keys, "keycap"), 0, Qt::AlignVCenter);
            }
            rows->addLayout(row);
        }
        layout->addWidget(list);
        layout->addSpacing(6);
        auto *privacy = label(privacyNote(), "muted");
        privacy->setObjectName("welcomePrivacy");
        privacy->setProperty("muted", true);
        privacy->setWordWrap(true);
        layout->addWidget(privacy);
        layout->addSpacing(10);
        auto *buttons = new QHBoxLayout;
        buttons->setSpacing(10);
        auto *engine = button(UiText::tr("Translation settings"));
        engine->setObjectName("welcomeEngine");
        engine->setProperty("glyph", "settings");
        engine->setFixedHeight(36);
        buttons->addWidget(engine);
        buttons->addStretch();
        auto *done = button(UiText::tr("Got it"), "primary");
        done->setMinimumWidth(120);
        done->setFixedHeight(36);
        done->setDefault(true);
        buttons->addWidget(done);
        layout->addLayout(buttons);
        connect(close, &QPushButton::clicked, card, &QDialog::reject);
        connect(done, &QPushButton::clicked, card, &QDialog::accept);
        connect(engine, &QPushButton::clicked, this, [this, card] {
            card->accept();
            openSettings();
            if (settings)
                namedPreviewPage(settings, UiText::tr("Translation"));
        });
        connect(card, &QDialog::finished, this, [this] {
            if (config["welcome_shown"].toBool(false))
                return;
            config["welcome_shown"] = true;
            send({{"type", "ui_state"}, {"welcome_shown", true}});
        });
        card->adjustSize();
        // Wrapped descriptions need the height for the card's actual width (longer in Russian),
        // which adjustSize() alone underestimates, squeezing the rows into each other.
        if (auto *cardLayout = card->layout(); cardLayout && cardLayout->hasHeightForWidth())
            card->resize(card->width(),
                         qMax(card->height(), cardLayout->totalHeightForWidth(card->width())));
        if (!smokeMode)
            Activation::bringToFront(card);
    }
    bool welcomeDue() const { return !config["welcome_shown"].toBool(true); }

  private:
    static QKeySequence translateKeys() {
        // Command-Return on a Mac (Meta is Command with AA_MacDontSwapCtrlAndMeta); Ctrl+Return
        // elsewhere.
        return QKeySequence(Design::macStyle ? (Qt::META | Qt::Key_Return)
                                             : (Qt::CTRL | Qt::Key_Return));
    }
    // "Ctrl+Enter" (the key's printed name), "⌘↩" on a Mac.
    static QString translateKeyLabel() {
        return Design::macStyle ? translateKeys().toString(QKeySequence::NativeText)
                                : QStringLiteral("Ctrl+Enter");
    }
    QString readyHint() const {
        const auto bound = [this](const char *id) {
            return !config[id].toObject()["sequence"].toString().trimmed().isEmpty();
        };
        if (bound("translate_selection"))
            return UiText::tr("Select text, then press %1")
                .arg(bindingDescription("translate_selection"));
        // Both selection shortcuts may be turned off.
        return bound("once") ? UiText::tr("Press %1, then select text in any app")
                                   .arg(bindingDescription("once"))
                             : UiText::tr("Ready");
    }
    QString bindingDescription(const char *id) const {
        auto b = config[id].toObject();
        // A turned-off shortcut has no description, whatever its press count.
        if (b["sequence"].toString().trimmed().isEmpty())
            return {};
        return shortcutLabel(b["sequence"].toString()) +
               (b["taps"].toInt() > 1 ? QString(" ×%1").arg(b["taps"].toInt()) : "");
    }
    // `automatic` requests come from typing or a language change: they skip text that was
    // already sent with the same languages and keep the previous result visible meanwhile.
    // `kind` prefixes the request id ("dictate"), which History records as the text's origin.
    void translate(bool automatic = false, const QString &kind = {}) {
        if (sourceText->toPlainText().trimmed().isEmpty()) {
            if (automatic)
                return;
            sourceText->setFocus();
            setStatus(UiText::tr("Select, paste, or type something to translate."));
            return;
        }
        const auto key = requestKey();
        if (automatic && key == lastRequestKey)
            return;
        if (typingTimer)
            typingTimer->stop();
        lastRequestKey = key;
        translationError->hide();
        translated->setPlaceholderText(UiText::tr("Your words,\nin another language."));
        if (automatic && !translated->toPlainText().isEmpty()) {
            setResultStale(true);
        } else {
            translated->clear();
            copyButton->setEnabled(false);
        }
        translationRequest =
            (kind.isEmpty() ? QString() : kind + "-") + QUuid::createUuid().toString(QUuid::Id128);
        lastRequest = {{"type", "translate"},
                       {"request_id", translationRequest},
                       {"text", sourceText->toPlainText()},
                       {"source", languageValue(sourceLanguage)},
                       {"target", languageValue(targetLanguage)}};
        resultPending = true;
        wordRow->expect(languageValue(targetLanguage));
        send(lastRequest);
    }
    // Sends the failed request again: the same text and languages, under a new identity so a
    // late reply to the old one is still ignored. Selections and dictation keep their origin.
    // Text or languages changed since the failure are translated as they are now instead.
    void retryTranslation() {
        const auto failedKey = lastRequest["source"].toString() + QChar(0x1f) +
                               lastRequest["target"].toString() + QChar(0x1f) +
                               lastRequest["text"].toString().trimmed();
        if (lastRequest.isEmpty() || failedKey != requestKey()) {
            translate();
            if (quickSession && quick && quick->isVisible())
                quick->busy();
            return;
        }
        // The pending as-you-type request would repeat this one.
        if (typingTimer)
            typingTimer->stop();
        const auto origin = lastRequest["request_id"].toString().section('-', 0, 0);
        translationRequest =
            (origin == "selection" || origin == "dictate" || origin == "lookup" ? origin + "-retry-"
                                                                                : QString()) +
            QUuid::createUuid().toString(QUuid::Id128);
        lastRequest["request_id"] = translationRequest;
        lastRequestKey = requestKey();
        translationError->hide();
        translated->setPlaceholderText(UiText::tr("Translating…"));
        route->setText(UiText::tr("TRANSLATING"));
        if (quickSession && quick && quick->isVisible())
            quick->busy();
        resultPending = true;
        wordRow->expect(languageValue(targetLanguage));
        send(lastRequest);
    }
    void openProviderSettings() {
        openSettings();
        if (settings)
            namedPreviewPage(settings, UiText::tr("Translation"));
    }
    void closeSnapshots(SnapshotView *closing = nullptr) {
        const auto views = std::exchange(snapshotViews, {});
        for (auto view : views)
            if (view) {
                view->closed = {};
                if (view != closing)
                    view->close();
            }
        overlay = nullptr;
        ocrTargets.clear();
        if (snapshotSession) {
            send({{"type", "snapshot_end"}, {"session", snapshotSession->id}});
            snapshotSession.reset();
        }
        scheduleModeReturn();
    }
    void loadImage(const QString &path, QScreen *targetScreen = nullptr, bool imageMetadata = false,
                   bool desktopImage = false, const QString &purpose = "snapshot") {
        QImageReader reader(path);
        const QSize size = reader.size();
        if (!size.isValid() || qint64(size.width()) * size.height() > 120000000) {
            showCaptureError(UiText::tr("Image is invalid or exceeds 120 megapixels."));
            return;
        }
        auto img = reader.read();
        if (img.isNull()) {
            showCaptureError(UiText::tr("Could not open screenshot."));
            return;
        }
        Timing::mark("screenshot decoded");
        showImage(std::move(img), targetScreen, imageMetadata, desktopImage, purpose, path);
    }
    // Opens a screenshot or an opened image in Snapshot or in the mode it was taken for. Text
    // recognition reads `file` when it holds the same image; otherwise the image is written for
    // it off the interface thread.
    void showImage(QImage img, QScreen *targetScreen, bool imageMetadata, bool desktopImage,
                   const QString &purpose, const QString &file = {}) {
        // As read from a file: pixels at their own size, whatever scale the capture had.
        img.setDevicePixelRatio(1);
        auto *screen = Capture::imageScreen(
            img, targetScreen ? targetScreen : Capture::fallbackScreen(), imageMetadata);
        if (purpose != "snapshot") {
            // Optional modes work on the monitor the shortcut was used on.
            QImage shot = img;
            if (desktopImage || (imageMetadata && img.text("screen").isEmpty())) {
                QList<QRect> geometries;
                const auto outputs = QGuiApplication::screens();
                for (auto *output : outputs)
                    geometries.append(output->geometry());
                const auto crops = Capture::desktopCrops(img.size(), geometries);
                const int index = outputs.indexOf(screen);
                if (index >= 0 && index < crops.size()) {
                    shot = img.copy(crops[index]);
                } else if (desktopImage) {
                    // As in Snapshot: never squash the whole desktop onto one monitor.
                    showCaptureError(UiText::tr("The screenshot does not match the monitor "
                                                "layout. Try Current monitor or System picker."));
                    return;
                }
            }
            noteModeStart();
            closeSnapshots();
            hideForMode();
            Timing::mark("mode starting");
            Modes::captured(purpose, shot, screen);
            Timing::mark("mode started");
            // A mode that could not open its view (such as an empty image) has ended.
            scheduleModeReturn();
            return;
        }
        auto outputs = QGuiApplication::screens();
        QList<QRect> geometries;
        for (auto *output : outputs)
            geometries.append(output->geometry());
        QList<QRect> crops;
        // A portal may return the whole workspace even when asked for the current output.
        if (desktopImage || (imageMetadata && img.text("screen").isEmpty()))
            crops = Capture::desktopCrops(img.size(), geometries);
        if (desktopImage && crops.isEmpty()) {
            showCaptureError(UiText::tr("The screenshot does not match the monitor layout. Try "
                                        "Current monitor or System picker."));
            return;
        }
        if (crops.isEmpty()) {
            outputs = {screen};
            crops = {img.rect()};
        }
        // Open image… hides the translator as a capture does.
        noteModeStart();
        closeSnapshots();
        hideForMode();
        const auto screenshotPath = shots.filePath(QUuid::createUuid().toString(QUuid::Id128) +
                                                   (file.isEmpty() ? ".bmp" : ".png"));
        if (!ensureShots() || (!file.isEmpty() && !QFile::copy(file, screenshotPath))) {
            showCaptureError(UiText::tr("Could not prepare the screenshot in %1. Check free space "
                                        "and permissions.")
                                 .arg(shots.path()));
            return;
        }
        snapshotSession = std::make_shared<SnapshotSession>();
        send({{"type", "snapshot_start"}, {"session", snapshotSession->id}});
        for (int index = 0; index < outputs.size(); ++index) {
            auto *view = addSnapshotView(img.copy(crops[index]), outputs[index]);
            ocrTargets[screenshotPath].append({view, crops[index], {}});
            if (outputs[index] == screen)
                overlay = view;
        }
        if (!overlay && !snapshotViews.isEmpty())
            overlay = snapshotViews.first();
        if (overlay) {
            overlay->activateWindow();
            overlay->setFocus();
        }
        if (file.isEmpty()) {
            Timing::mark("snapshot shown");
            recognizeLater(std::move(img), screenshotPath);
            return;
        }
        send({{"type", "ocr"}, {"path", screenshotPath}});
        Timing::mark("snapshot shown, text recognition requested");
    }
    // Writes a screenshot for text recognition off the interface thread, then asks for its
    // words. BMP: nothing to compress, and Tesseract reads it faster than PNG. The targets
    // registered under `path` receive the words; a session closed meanwhile only deletes the file.
    void recognizeLater(QImage image, const QString &path) {
        const QPointer<Window> self(this);
        Background::run<bool>([image = std::move(image), path] { return image.save(path, "BMP"); },
                              [self, path](bool saved) {
                                  if (!self || !self->ocrTargets.contains(path)) {
                                      QFile::remove(path);
                                      return;
                                  }
                                  if (!saved) {
                                      QFile::remove(path);
                                      self->ocrTargets.remove(path);
                                      self->showCaptureError(
                                          UiText::tr("Could not save the captured image."));
                                      return;
                                  }
                                  send({{"type", "ocr"}, {"path", path}});
                                  Timing::mark("text recognition requested");
                              });
    }
    // One Snapshot view of the current session on `output`.
    SnapshotView *addSnapshotView(const QImage &image, QScreen *output) {
        auto holder = std::make_shared<QPointer<SnapshotView>>();
        auto *view = new SnapshotView(
            image, config["snapshot_copy_text"].toBool(),
            [this, holder](QImage crop, QPoint offset) {
                if (!*holder)
                    return;
                const auto path =
                    shots.filePath(QUuid::createUuid().toString(QUuid::Id128) + ".bmp");
                if (!ensureShots() || !crop.save(path, "BMP")) {
                    (*holder)->showError(UiText::tr("Could not prepare this region"));
                    return;
                }
                ocrTargets.insert(path, {{*holder, {}, offset}});
                send({{"type", "ocr"}, {"path", path}});
            },
            output, snapshotSession);
        *holder = view;
        view->closed = [this, view] { closeSnapshots(view); };
        view->activated = [this, view] { overlay = view; };
        snapshotViews.append(view);
        if (output)
            connect(output, &QObject::destroyed, view, [this] { closeSnapshots(); });
        return view;
    }
    // Snapshot over the screen another capture mode froze (Modes::Host::snapshot): no new
    // screenshot, and the area selected there becomes the first card.
    void openSnapshot(QImage image, QScreen *output, const QRect &selection) {
        if (image.isNull())
            return;
        image.setDevicePixelRatio(1);
        noteModeStart();
        closeSnapshots();
        hideForMode();
        const auto screenshotPath =
            shots.filePath(QUuid::createUuid().toString(QUuid::Id128) + ".bmp");
        if (!ensureShots()) {
            showCaptureError(UiText::tr("Could not prepare the screenshot in %1. Check free space "
                                        "and permissions.")
                                 .arg(shots.path()));
            return;
        }
        snapshotSession = std::make_shared<SnapshotSession>();
        send({{"type", "snapshot_start"}, {"session", snapshotSession->id}});
        auto *view = addSnapshotView(image, output ? output : Capture::fallbackScreen());
        ocrTargets[screenshotPath].append({view, image.rect(), {}});
        overlay = view;
        view->activateWindow();
        view->setFocus();
        recognizeLater(image, screenshotPath);
        if (!selection.isEmpty())
            view->translateArea(selection);
    }
    void capturePortal(unsigned generation, const QString &previousFailure = {}) {
        const auto mode = config["capture_mode"].toString("auto");
        portal.screenshot(
            [this, generation, mode, previousFailure](QString uri, QString error) {
                if (generation != captureGeneration)
                    return;
                if (!error.isEmpty()) {
                    captureFailed(previousFailure.isEmpty()
                                      ? error
                                      : UiText::tr("%1 The screenshot portal also failed: %2")
                                            .arg(previousFailure, error));
                    return;
                }
                QUrl url(uri);
                if (!url.isLocalFile()) {
                    captureFailed(UiText::tr("Screenshot portal returned an unsupported URI."));
                    return;
                }
                const auto path = url.toLocalFile();
                loadCaptured(path, true, mode == "desktop");
                // A non-interactive portal screenshot is written for this request only; do not
                // leave copies of the screen in the user's folders.
                if (mode != "picker" && mode != "region")
                    QFile::remove(path);
            },
            mode);
    }
    // Translate selection reads what is already selected in the frontmost application.
    void readSelection() {
        auto finish = [this](const QString &text, const QString &error) {
            // A copy fallback changes and then restores the clipboard; neither is a new selection.
            ignoreClipboardUntil.start();
            send(error.isEmpty() ? QJsonObject{{"type", "selection_read"}, {"text", text}}
                                 : QJsonObject{{"type", "selection_read"}, {"error", error}});
        };
#ifdef Q_OS_MACOS
        ignoreClipboardUntil.invalidate();
        readingSelection = true;
        NativeMac::readSelection(this, [this, finish](QString text, QString error) {
            readingSelection = false;
            finish(text, error);
        });
#else
        if (QGuiApplication::platformName() == "xcb")
            finish(QApplication::clipboard()->text(QClipboard::Selection), {});
        else
            finish({}, UiText::tr("This desktop does not share the current selection. Use "
                                  "Translate next selection or Snapshot instead."));
#endif
    }
    bool clipboardChangeIsOurs() const {
        return readingSelection ||
               (ignoreClipboardUntil.isValid() && ignoreClipboardUntil.elapsed() < 1500);
    }
    // Who receives the next screenshot: Snapshot, or an optional mode (see modes.hpp).
    QString capturePurpose = "snapshot", retryPurpose = "snapshot";
    bool captureInFlight = false;
    QElapsedTimer captureStarted, captureErrorShown;
    // The tray app runs for days; tmpfiles.d may delete an idle directory under /tmp.
    // tmpfiles.d may delete the idle directory; recreate it private, as QTemporaryDir made it.
    bool ensureShots() {
        return shots.isValid() &&
               (QFileInfo(shots.path()).isDir() ||
                QDir().mkdir(shots.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    // Every capture ends in loadCaptured(), captureFailed() or captureCancelled(), so a purpose
    // never leaks into the next screenshot or into Open image.
    void loadCaptured(const QString &path, bool imageMetadata, bool desktopImage) {
        captureInFlight = false;
        loadImage(path, captureScreen, imageMetadata, desktopImage,
                  std::exchange(capturePurpose, "snapshot"));
    }
    // A screenshot taken in memory goes to its view as it is: no file to encode and read again.
    void loadCapturedImage(QImage captured, bool imageMetadata = false) {
        if (captured.isNull()) {
            captureCancelled();
            return;
        }
        Timing::mark("screenshot in memory");
        captureInFlight = false;
        showImage(std::move(captured), captureScreen, imageMetadata,
                  config["capture_mode"].toString() == "desktop",
                  std::exchange(capturePurpose, "snapshot"));
    }
    void captureCancelled() {
        captureInFlight = false;
        capturePurpose = "snapshot";
        scheduleModeReturn();
    }
    void captureFailed(const QString &text) {
        captureInFlight = false;
        retryPurpose = std::exchange(capturePurpose, "snapshot");
        showCaptureError(text);
    }
    // Capture and OCR problems usually happen while every Ranslator window is hidden. Use a surface
    // the user can see: the open snapshot, a desktop notification, or the quick popup/window.
    void showCaptureError(const QString &text) {
        setStatus(text);
        if (overlay && overlay->isVisible()) {
            overlay->showError(text);
            return;
        }
        // A translator hidden for this capture returns at once and shows the reason itself.
        returnAfterMode();
        if (isVisible() && !isMinimized()) {
            receive({{"type", "error"}, {"text", text}});
            return;
        }
        if (!smokeMode && tray && tray->isVisible() && QSystemTrayIcon::supportsMessages()) {
            captureErrorShown.start();
            tray->showMessage(
                UiText::tr("Snapshot failed"),
                UiText::tr(
                    "%1\nTry again, or choose another method in Settings → Text recognition.")
                    .arg(text),
                QSystemTrayIcon::Warning, 12000);
            return;
        }
        receive({{"type", "error"}, {"text", text}});
    }
    void capture(const QString &purpose = "snapshot") {
        // A repeated shortcut (or --snapshot plus a shortcut) must not abort the screenshot that
        // is about to arrive.
        if (captureInFlight && purpose == capturePurpose && captureStarted.isValid() &&
            captureStarted.elapsed() < 1500)
            return;
        noteModeStart();
        capturePurpose = purpose;
        captureInFlight = true;
        captureStarted.start();
        Timing::begin("capture " + purpose.toUtf8());
        // Open mode overlays (Translate screen, Search screen area) must not be in the new shot.
        captureNeedsFrameDelay = Modes::closeOverlays() || !openOwnWindows().isEmpty() ||
                                 (quick && quick->isVisible()) || (overlay && overlay->isVisible());
        ++quickPlacementGeneration;
        quickPending = false;
        quickSession = false;
        if (quick)
            quick->hide();
        const auto generation = ++captureGeneration;
        portal.cancelScreenshots();
        gnomeDesktop.cancelCapture();
        if (captureSelector)
            captureSelector->close();
        if (captureProcess)
            captureProcess->kill();
        if (!ensureShots()) {
            captureFailed(UiText::tr("Could not create a temporary folder for the screenshot in "
                                     "%1. Check free space and permissions.")
                              .arg(QDir::tempPath()));
            return;
        }
        if (gnomeDesktop.available() && !Capture::x11Available() &&
            config["capture_mode"].toString("auto") != "picker") {
            auto start = [this, generation](QJsonObject context, const QString &error) {
                if (generation != captureGeneration)
                    return;
                if (!error.isEmpty()) {
                    captureFailed(error);
                    return;
                }
                captureScreen = GnomeDesktop::screenForContext(context);
                captureOnScreen(generation, context["index"].toInt(-1));
            };
            if (!pendingGnomeCapture.isEmpty() && pendingGnomeCaptureTime.isValid() &&
                pendingGnomeCaptureTime.elapsed() < 250) {
                auto context = pendingGnomeCapture;
                pendingGnomeCapture = {};
                start(context, {});
            } else {
                pendingGnomeCapture = {};
                gnomeDesktop.context(start);
            }
            return;
        }
        Capture::invocationScreen(this, [this, generation](QScreen *screen) {
            if (generation != captureGeneration)
                return;
            captureScreen = screen;
            captureOnScreen(generation);
        });
    }
    void captureOnScreen(unsigned generation, int gnomeMonitor = -1) {
        const bool wasVisible = !openOwnWindows().isEmpty() || captureNeedsFrameDelay;
        hideForMode();
        if (quick)
            quick->hide();
        closeSnapshots();
        // Let the compositor unmap our windows before the screen is read (several frames). KWin
        // leaves the windows of the process that asks out of its screenshot by itself, also
        // those still fading out.
        int delay = wasVisible ? 120 : 0;
#ifdef Q_OS_LINUX
        if (capturesThroughKWin(config["capture_mode"].toString("auto"), gnomeMonitor))
            delay = 0;
#endif
        QTimer::singleShot(delay, this, [this, generation, gnomeMonitor, wasVisible] {
#ifndef Q_OS_LINUX
            Q_UNUSED(wasVisible)
#endif
            if (generation != captureGeneration)
                return;
            const auto mode = config["capture_mode"].toString("auto");
            if (gnomeMonitor >= 0 && gnomeDesktop.available()) {
                gnomeDesktop.capture(
                    mode == "desktop" ? "desktop" : "auto", gnomeMonitor,
                    [this, generation, mode](QImage image, QJsonObject context, QString error) {
                        if (generation != captureGeneration)
                            return;
                        if (!error.isEmpty()) {
                            captureFailed(error);
                            return;
                        }
                        if (auto *screen = GnomeDesktop::screenForContext(context))
                            captureScreen = screen;
                        auto finish = [this, generation](QImage captured) {
                            if (generation == captureGeneration)
                                loadCapturedImage(captured);
                        };
                        if (mode == "region")
                            captureSelector =
                                Capture::selectRegion(this, image, captureScreen, finish);
                        else
                            finish(std::move(image));
                    });
                return;
            }
#ifdef Q_OS_MACOS
            NativeMac::capture(
                this, mode, captureScreen, [this, generation, mode](QImage image, QString error) {
                    if (generation != captureGeneration)
                        return;
                    if (!error.isEmpty()) {
                        captureFailed(error);
                        return;
                    }
                    auto finish = [this, generation](QImage captured) {
                        if (generation == captureGeneration)
                            loadCapturedImage(captured);
                    };
                    if (mode == "region" || mode == "picker")
                        captureSelector = Capture::selectRegion(this, image, captureScreen, finish);
                    else
                        finish(std::move(image));
                });
            return;
#endif
            if (mode != "picker" && Capture::x11Available()) {
                captureSelector = Capture::captureX11(
                    this, mode, captureScreen, [this, generation, mode](QImage image) {
                        if (generation != captureGeneration)
                            return;
                        if (image.isNull() && mode != "region")
                            captureFailed(
                                UiText::tr("The X11 server did not return a screenshot."));
                        else
                            loadCapturedImage(image);
                    });
                return;
            }
#ifdef Q_OS_LINUX
            if (capturesThroughKWin(mode, gnomeMonitor)) {
                captureWithKWin(generation, mode, wasVisible);
                return;
            }
#endif
            if (mode == "picker" || !Capture::directCaptureAvailable()) {
                capturePortal(generation);
                return;
            }
            captureWithSpectacle(generation, mode);
        });
    }
#ifdef Q_OS_LINUX
    // Plasma on Wayland, except for the area selection, which stays Spectacle's own.
    bool capturesThroughKWin(const QString &mode, int gnomeMonitor) {
        return !(gnomeMonitor >= 0 && gnomeDesktop.available()) && !Capture::x11Available() &&
               mode != "picker" && mode != "region" && KWinScreenshot::available();
    }
    // KWin hands the pixels over directly: no Spectacle process, no PNG. When it cannot,
    // Spectacle (or the portal) takes the screenshot as before, once windows that were shown
    // have left the screen.
    void captureWithKWin(unsigned generation, const QString &mode, bool windowsWereShown) {
        KWinScreenshot::Request request;
        request.workspace = mode == "desktop";
        if (!request.workspace && captureScreen &&
            QGuiApplication::screens().contains(captureScreen)) {
            request.screen = captureScreen->name();
            const QSizeF pixels = QSizeF(captureScreen->size()) * captureScreen->devicePixelRatio();
            request.expectedBytes = qint64(qCeil(pixels.width())) * qCeil(pixels.height()) * 4;
        }
        Timing::mark("kwin screenshot requested");
        auto done = [this, generation, mode, windowsWereShown](QImage image, QString error) {
            if (generation != captureGeneration)
                return;
            if (image.isNull()) {
                qWarning("Ranslator: KWin screenshot failed, using %s: %s",
                         Capture::directCaptureAvailable() ? "Spectacle" : "the portal",
                         qPrintable(error));
                QTimer::singleShot(windowsWereShown ? 120 : 0, this, [this, generation, mode] {
                    if (generation != captureGeneration)
                        return;
                    if (Capture::directCaptureAvailable())
                        captureWithSpectacle(generation, mode);
                    else
                        capturePortal(generation);
                });
                return;
            }
            Timing::mark("kwin screenshot received");
            // The output KWin captured, as Spectacle names it in its PNG.
            loadCapturedImage(std::move(image), mode != "desktop");
        };
        KWinScreenshot::capture(this, request, done);
    }
#endif
    void captureWithSpectacle(unsigned generation, const QString &mode) {
        const auto path = shots.filePath(QUuid::createUuid().toString(QUuid::Id128) + ".png");
        auto *process = new QProcess(this);
        captureProcess = process;
        const auto command = Capture::spectacleCommand(mode, path);
        process->setProcessEnvironment(command.environment);
        process->setStandardOutputFile(QProcess::nullDevice());
        // Keep Spectacle's own explanation for the message and the journal.
        auto errors = std::make_shared<QByteArray>();
        connect(process, &QProcess::readyReadStandardError, this, [process, errors] {
            errors->append(process->readAllStandardError());
            if (errors->size() > 2048)
                *errors = errors->right(2048);
        });
        auto complete = [this, generation, path, mode, process, errors](const QString &failure) {
            if (process->property("handled").toBool())
                return;
            process->setProperty("handled", true);
            if (process->state() == QProcess::NotRunning)
                errors->append(process->readAllStandardError());
            process->deleteLater();
            if (generation != captureGeneration) {
                QFile::remove(path);
                return;
            }
            if (!failure.isEmpty()) {
                QFile::remove(path);
                spectacleFailed(generation, mode, failure, *errors);
                return;
            }
            Timing::mark("spectacle exited");
            // Exit code 0 can precede the file (for example a hand-off to another Spectacle
            // instance), so wait for a complete image instead of checking once.
            Capture::waitForImage(
                this, path, mode == "region" ? 600 : 3000,
                [this, generation, path, mode, errors](bool ready) {
                    if (generation == captureGeneration) {
                        if (ready) {
                            Timing::mark("screenshot file ready");
                            loadCaptured(path, mode != "desktop", mode == "desktop");
                        } else if (mode == "region") {
                            captureCancelled(); // Esc in Spectacle's area selector.
                        } else {
                            spectacleFailed(
                                generation, mode,
                                UiText::tr("Spectacle finished without saving a screenshot."),
                                *errors);
                        }
                    }
                    QFile::remove(path);
                });
        };
        connect(process, &QProcess::finished, this,
                [complete, process](int code, QProcess::ExitStatus status) {
                    complete(process->property("timedOut").toBool()
                                 ? UiText::tr("Spectacle did not finish in time.")
                             : status != QProcess::NormalExit
                                 ? UiText::tr("Spectacle stopped unexpectedly.")
                             : code != 0 ? UiText::tr("Spectacle failed with code %1.").arg(code)
                                         : QString());
                });
        connect(process, &QProcess::errorOccurred, this, [complete](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart)
                complete(UiText::tr("Spectacle could not be started."));
        });
        QTimer::singleShot(mode == "region" ? 120000 : 15000, process, [process] {
            if (process->state() != QProcess::NotRunning) {
                process->setProperty("timedOut", true);
                process->kill();
            }
        });
        Timing::mark("spectacle starting");
        process->start(command.program, command.arguments);
    }
    void spectacleFailed(unsigned generation, const QString &mode, const QString &failure,
                         const QByteArray &errors) {
        const auto detail = QString::fromLocal8Bit(errors).simplified().right(240);
        qWarning("Ranslator: Spectacle capture failed: %s %s", qPrintable(failure),
                 qPrintable(detail));
        const auto reason = detail.isEmpty() ? failure : failure + " (" + detail + ")";
        // Every non-interactive mode can use the portal, which reaches the same compositor
        // screenshot service without Spectacle. The region selector cannot be replayed.
        if (mode != "region") {
            capturePortal(generation, reason);
            return;
        }
        captureFailed(reason);
    }
    QString validateShortcuts(const QJsonObject &candidate) {
        QSet<QString> used;
        for (const auto &id : shortcutActions) {
            const auto sequence = candidate[id].toObject()["sequence"].toString().trimmed();
            // A turned-off mode keeps its chord but does not claim it.
            if (optionalShortcutAction(id) && !shortcutActive(candidate, id))
                continue;
            if (modifierOnly(sequence))
                continue;
            const auto key = QKeySequence::fromString(sequence, QKeySequence::PortableText);
            if (key.isEmpty() || key.count() != 1 || key[0].key() == Qt::Key_unknown)
                return UiText::tr("Use one key chord, for example Ctrl+Alt+R, or Shift.");
            QString canonical = key.toString(QKeySequence::PortableText);
            if (used.contains(canonical))
                return UiText::tr("Use a different chord for each action.");
            used.insert(canonical);
#ifdef HAVE_KGLOBALACCEL
            if (qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains("KDE") &&
                shortcutConflict(key))
                return UiText::
                    tr("Shortcut %1 is already used by another application. Choose another chord.")
                        .arg(canonical);
#endif
        }
        return {};
    }
    void dispatchShortcut(const QString &id, bool exact = true, QString sequence = {},
                          const QJsonObject &context = {}) {
        if (auto *recorder = ShortcutRecorder::active()) {
            if (exact)
                recorder->acceptRegisteredShortcut(
                    sequence.isEmpty() ? config[id].toObject()["sequence"].toString() : sequence);
            else
                recorder->interceptedShortcut();
            return;
        }
        if (ShortcutRecorder::justFinished())
            return;
        if (id == "snapshot" && !context.isEmpty()) {
            pendingGnomeCapture = context;
            pendingGnomeCaptureTime.start();
        }
        send({{"type", "shortcut"}, {"action", id}});
    }
    void registerShortcuts() {
        if (smokeMode)
            return;
#ifdef Q_OS_MACOS
        macShortcuts.bind(
            config, [this](QString id) { dispatchShortcut(id); },
            [this](QString error) { setStatus(error); });
        return;
#endif
#ifdef HAVE_KGLOBALACCEL
        if (qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains("KDE")) {
            if (x11Shortcuts.available())
                x11Shortcuts.bind(
                    config, [this](QString id) { dispatchShortcut(id); },
                    [this](QString error) { setStatus(error); }, true);
            for (auto *a : shortcuts) {
                KGlobalAccel::self()->removeAllShortcuts(a);
                delete a;
            }
            shortcuts.clear();
            for (const auto &id : shortcutActions) {
                QString sequence = config[id].toObject()["sequence"].toString();
                if (!shortcutActive(config, id) || modifierOnly(sequence))
                    continue;
                auto key = QKeySequence::fromString(sequence, QKeySequence::PortableText);
                if (shortcutConflict(key)) {
                    setStatus(
                        UiText::tr("Shortcut %1 is in use. Change it in Settings.").arg(sequence));
                    continue;
                }
                auto *a = new QAction(QString(UiText::tr("Ranslator: %1")).arg(id), this);
                a->setObjectName(id);
                a->setProperty("componentName", "ranslator");
                a->setProperty("componentDisplayName", "Ranslator");
                a->setAutoRepeat(false);
                connect(a, &QAction::triggered, this, [this, id] {
                    if (ShortcutRecorder::active()) {
                        const auto keys = KGlobalAccel::self()->globalShortcut("ranslator", id);
                        dispatchShortcut(id, keys.size() == 1,
                                         keys.size() == 1
                                             ? keys.first().toString(QKeySequence::PortableText)
                                             : QString());
                    } else {
                        dispatchShortcut(id);
                    }
                });
                KGlobalAccel::self()->setShortcut(a, {key}, KGlobalAccel::NoAutoloading);
                shortcuts.append(a);
            }
            return;
        }
#endif
        if (x11Shortcuts.available()) {
            x11Shortcuts.bind(
                config, [this](QString id) { dispatchShortcut(id); },
                [this](QString error) { setStatus(error); });
            return;
        }
#ifdef Q_OS_LINUX
        if (gnomeDesktop.available()) {
            portal.cancelRequests();
            gnomeDesktop.bind(
                config,
                [this](QString id, QJsonObject context) {
                    dispatchShortcut(id, true, {}, context);
                },
                [this](QString error) { setStatus(error); });
            return;
        }
        portal.bindShortcuts(
            config, [this](QString id) { dispatchShortcut(id, false); },
            [this](QString error) { setStatus(error); });
#endif
    }
    void openPacks(OcrLanguagesField *codes, QLineEdit *directory, QDialog *parent,
                   bool installedOnly = false) {
        auto *dialog = new GlassDialog(parent);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(UiText::tr("OCR language packs"));
        dialog->setWindowModality(Qt::WindowModal);
        dialog->resize(640, 700);
        auto *layout = new QVBoxLayout(dialog);
        layout->setContentsMargins(42, 42, 42, 42);
        layout->addWidget(label(UiText::tr("Choose OCR languages"), "heading"));
        auto *explanation = label(
            UiText::tr(
                "Installed models are detected automatically. Select the languages you want to "
                "recognize, or use Select all. More active languages can make recognition slower."),
            "muted");
        explanation->setWordWrap(true);
        layout->addWidget(explanation);
        auto *search = new QLineEdit;
        search->setObjectName("ocrLanguageSearch");
        search->setPlaceholderText(UiText::tr("Search by language or code…"));
        search->setAccessibleName(UiText::tr("Search OCR languages"));
        search->setClearButtonEnabled(true);
        layout->addWidget(search);
        auto *installedFilter = new QCheckBox(UiText::tr("Installed only"));
        installedFilter->setObjectName("ocrInstalledOnly");
        installedFilter->setChecked(installedOnly);
        auto *refresh = button(UiText::tr("Refresh installed models"));
        auto *filterRow = new QHBoxLayout;
        filterRow->addWidget(installedFilter);
        filterRow->addStretch();
        filterRow->addWidget(refresh);
        layout->addLayout(filterRow);
        auto *list = new QScrollArea;
        list->setWidgetResizable(true);
        auto *listContents = new QWidget;
        auto *listLayout = new QVBoxLayout(listContents);
        listLayout->setAlignment(Qt::AlignTop);
        list->setWidget(listContents);
        const auto checks = std::make_shared<QList<QCheckBox *>>();
        list->setAccessibleName(UiText::tr("OCR languages to use"));
        list->setObjectName("ocrModelList");
        layout->addWidget(list);
        auto *bulk = button(UiText::tr("Download all packs"));
        auto *selectAll = button(UiText::tr("Select all"));
        auto *clearChoices = button(UiText::tr("Clear selection"));
        auto *bulkRow = new QHBoxLayout;
        bulkRow->addWidget(bulk);
        bulkRow->addWidget(selectAll);
        bulkRow->addWidget(clearChoices);
        layout->addLayout(bulkRow);
        auto *message = label(UiText::tr("Loading language packs…"), "muted");
        message->setWordWrap(true);
        layout->addWidget(message);
        auto *buttons = new QDialogButtonBox;
        buttons->addButton(button(UiText::tr("Cancel")), QDialogButtonBox::RejectRole);
        auto *apply = button(UiText::tr("Use selected"), "primary");
        buttons->addButton(apply, QDialogButtonBox::AcceptRole);
        apply->setEnabled(false);
        layout->addWidget(buttons);
        const auto id = ++settingsRequest;
        const auto downloadAll = std::make_shared<bool>(false);
        const QPointer<QDialog> guard(dialog);
        const auto chosen = codes->codes();
        // Recognition priority: the languages chosen before, then each one in the order it is
        // checked.
        const auto order = std::make_shared<QStringList>(chosen);
        auto selectedCodes = [=] {
            QStringList selected;
            for (const auto &code : *order)
                for (auto *check : *checks)
                    if (check->isChecked() && check->property("code").toString() == code)
                        selected << code;
            for (auto *check : *checks)
                if (check->isChecked() && !selected.contains(check->property("code").toString()))
                    selected << check->property("code").toString();
            return selected;
        };
        const auto pendingChoice = std::make_shared<QStringList>(chosen);
        auto filter = [=] {
            const auto query = Languages::fold(search->text());
            for (auto *check : *checks)
                check->setVisible(
                    (!installedFilter->isChecked() || check->property("installed").toBool() ||
                     check->isChecked()) &&
                    (query.isEmpty() || check->property("search").toString().contains(query)));
            bulk->setVisible(!installedFilter->isChecked());
        };
        connect(search, &QLineEdit::textChanged, dialog, filter);
        connect(installedFilter, &QCheckBox::toggled, dialog, filter);
        auto update = [=] {
            int count = 0, installed = 0;
            QStringList unavailable;
            qint64 bytes = 0;
            for (auto *check : *checks) {
                installed += check->property("installed").toBool();
                if (check->isChecked()) {
                    ++count;
                    bytes += check->property("bytes").toLongLong();
                    if (!check->property("installed").toBool() &&
                        !check->property("downloadable").toBool())
                        unavailable << ocrLanguageName(check->property("code").toString());
                }
            }
            apply->setEnabled(unavailable.isEmpty() && count > 0);
            apply->setText(bytes > 0 ? UiText::tr("Download and use") : UiText::tr("Use selected"));
            message->setText(
                !unavailable.isEmpty()
                    // Named: a language kept from the saved list may be scrolled out of sight.
                    ? UiText::tr("Not found and not downloadable: %1. Deselect it or choose its "
                                 "folder.")
                          .arg(unavailable.join(", "))
                    : UiText::tr("%1 installed · %2 selected · %3 to download")
                          .arg(installed)
                          .arg(count)
                          .arg(I18n::dataSize(bytes)));
            filter();
        };
        onPacks = [=](QJsonObject value) {
            if (!guard || quint64(value["id"].toDouble()) != id)
                return;
            const auto type = value["type"].toString();
            if (type == "packs_list") {
                bulk->setEnabled(true);
                qDeleteAll(*checks);
                checks->clear();
                auto entries = value["packs"].toArray();
                for (const auto &code : *pendingChoice) {
                    bool found = false;
                    for (const auto &entry : entries)
                        found |= entry.toObject()["code"].toString() == code;
                    if (!found)
                        entries.append(QJsonObject{{"code", code},
                                                   {"name", code},
                                                   {"installed", false},
                                                   {"downloadable", false}});
                }
                for (auto entry : entries) {
                    auto pack = entry.toObject();
                    const auto code = pack["code"].toString();
                    const bool installed = pack["installed"].toBool();
                    const bool downloadable = pack["downloadable"].toBool(true);
                    const auto english = pack["name"].toString();
                    const auto name = ocrLanguageName(code, english);
                    auto *check = new QCheckBox(
                        (name == code ? code : name + " · " + code) +
                            (installed ? UiText::tr(" · Installed")
                             : !downloadable
                                 ? UiText::tr(" · Not found")
                                 : " · " + I18n::dataSize(pack["bytes"].toInteger())),
                        listContents);
                    check->setMinimumHeight(30);
                    check->setProperty("code", code);
                    // Found by its name here, its English name or its code.
                    check->setProperty("search",
                                       Languages::fold(name + ' ' + english + ' ' + code));
                    check->setProperty("installed", installed);
                    check->setProperty("downloadable", downloadable);
                    check->setToolTip(pack["path"].toString());
                    check->setProperty("bytes", installed ? 0 : pack["bytes"].toDouble());
                    listLayout->addWidget(check);
                    checks->append(check);
                    check->setChecked(pendingChoice->contains(code));
                    connect(check, &QCheckBox::toggled, dialog, [update, order, code](bool on) {
                        order->removeAll(code);
                        if (on)
                            order->append(code);
                        update();
                    });
                }
                update();
            } else if (type == "packs_progress")
                message->setText(value["text"].toString());
            else if (type == "packs_done") {
                clearChoices->setEnabled(true);
                selectAll->setEnabled(true);
                bulk->setEnabled(true);
                refresh->setEnabled(true);
                const auto error = value["error"].toString();
                if (!error.isEmpty()) {
                    list->setEnabled(true);
                    bulk->setEnabled(true);
                    *downloadAll = false;
                    update();
                    message->setText(error);
                } else if (*downloadAll) {
                    *downloadAll = false;
                    list->setEnabled(true);
                    installedFilter->setChecked(true);
                    message->setText(UiText::tr(
                        "All packs downloaded. Choose your active OCR languages below."));
                    send({{"type", "list_packs"},
                          {"id", qint64(id)},
                          {"directory", directory->text()}});
                } else {
                    codes->setCodes(selectedCodes());
                    if (codes->refresh)
                        codes->refresh();
                    dialog->accept();
                }
            }
        };
        connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
        connect(dialog, &QDialog::finished, this, [](int) { send({{"type", "cancel_packs"}}); });
        connect(selectAll, &QPushButton::clicked, dialog, [=] {
            for (auto *check : *checks)
                if (!check->isHidden())
                    check->setChecked(true);
        });
        connect(refresh, &QPushButton::clicked, dialog, [=] {
            *pendingChoice = selectedCodes();
            send({{"type", "list_packs"}, {"id", qint64(id)}, {"directory", directory->text()}});
        });
        connect(clearChoices, &QPushButton::clicked, dialog, [=] {
            for (auto *check : *checks)
                check->setChecked(false);
        });
        connect(bulk, &QPushButton::clicked, dialog, [=] {
            QJsonArray missing;
            for (auto *check : *checks)
                if (check->property("bytes").toLongLong() > 0)
                    missing.append(check->property("code").toString());
            if (missing.isEmpty()) {
                message->setText(UiText::tr("All language packs are already installed."));
                return;
            }
            *downloadAll = true;
            *pendingChoice = chosen;
            *order = chosen;
            list->setEnabled(false);
            apply->setEnabled(false);
            bulk->setEnabled(false);
            clearChoices->setEnabled(false);
            selectAll->setEnabled(false);
            refresh->setEnabled(false);
            send({{"type", "install_packs"}, {"id", qint64(id)}, {"codes", missing}});
        });
        connect(apply, &QPushButton::clicked, dialog, [=] {
            QJsonArray download;
            bool missing = false;
            for (auto *check : *checks)
                if (check->isChecked()) {
                    missing |= check->property("bytes").toLongLong() > 0;
                    if (check->property("bytes").toLongLong() > 0)
                        download.append(check->property("code").toString());
                }
            if (!missing) {
                codes->setCodes(selectedCodes());
                dialog->accept();
                return;
            }
            list->setEnabled(false);
            apply->setEnabled(false);
            bulk->setEnabled(false);
            selectAll->setEnabled(false);
            clearChoices->setEnabled(false);
            refresh->setEnabled(false);
            message->setText(UiText::tr("Starting download…"));
            send({{"type", "install_packs"}, {"id", qint64(id)}, {"codes", download}});
        });
        send({{"type", "list_packs"}, {"id", qint64(id)}, {"directory", directory->text()}});
        dialog->show();
    }
    void openSettings() {
        autostart->refresh();
        if (settings) {
            // An existing dialog may be behind other windows; show() and raise() cannot bring it
            // forward on Wayland.
            Activation::bringToFront(settings, {}, true);
            return;
        }
        auto *dialog = new SettingsDialog(this);
        settings = dialog;
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(UiText::tr("Ranslator Settings"));
        dialog->resize(850, 690);
        dialog->setMinimumSize(740, 580);
        auto *layout = new QVBoxLayout(dialog);
        layout->setContentsMargins(42, 36, 42, 36);
        layout->setSpacing(16);
        auto *heading = new QHBoxLayout;
        heading->addWidget(label("Ranslator", "brand"));
        heading->addWidget(label(UiText::tr("/ Settings"), "muted"));
        heading->addStretch();
        auto *close = iconButton("close", UiText::tr("Close settings"));
        connect(close, &QPushButton::clicked, dialog, &QDialog::reject);
        heading->addWidget(close);
        layout->addLayout(heading);
        auto *body = new QHBoxLayout;
        body->setSpacing(24);
        auto *sidebar = new GlassSurface;
        // Wide enough for "Text recognition" and the Russian «Комбинации клавиш».
        sidebar->setFixedWidth(204);
        auto *navigation = new QVBoxLayout(sidebar);
        navigation->setContentsMargins(9, 12, 9, 12);
        navigation->setSpacing(6);
        auto *tabs = new QStackedWidget;
        tabs->setObjectName("settingsPages");
        auto *group = new QButtonGroup(dialog);
        group->setExclusive(true);
        body->addWidget(sidebar);
        body->addWidget(tabs, 1);
        layout->addLayout(body, 1);
        auto page = [=](QString title, QString subtitle = {}) {
            auto *w = new QWidget;
            auto *f = new SettingsForm(w);
            f->setContentsMargins(0, 10, 16, 20);
            f->addRow(label(title, "heading"));
            if (!subtitle.isEmpty()) {
                auto *help = label(subtitle, "muted");
                help->setWordWrap(true);
                f->addRow(help);
            }
            auto *scroll = new QScrollArea;
            scroll->setWidgetResizable(true);
            scroll->setFrameShape(QFrame::NoFrame);
            scroll->setWidget(w);
            const int index = tabs->addWidget(scroll);
            auto *nav = button(title);
            nav->setProperty("navigation", true);
            nav->setProperty("quiet", true);
            // Text recognition reads text (scan); Snapshot, a tool, has its own glyph.
            nav->setProperty("glyph",
                             QStringList{"language", "translate", "keyboard", "scan", "appearance",
                                         "power", "modes", "speak", "history", "network"}
                                 .value(index));
            nav->setMinimumHeight(42);
            nav->setCheckable(true);
            group->addButton(nav, index);
            navigation->addWidget(nav);
            if (index == 0)
                nav->setChecked(true);
            connect(nav, &QPushButton::clicked, dialog, [=] {
                tabs->setCurrentIndex(index);
                Design::fadeIn(scroll);
            });
            return f;
        };
        auto *general = page(UiText::tr("Languages"),
                             UiText::tr("Text is translated into your preferred language, or into "
                                        "the second language when it is already in the first."));
        auto *preferred = languages(false), *fallback = languages(false);
        preferred->removeItem(0);
        fallback->removeItem(0);
        setLanguage(preferred, config["preferred_language"].toString());
        setLanguage(fallback, config["fallback_language"].toString());
        general->addRow(UiText::tr("Translate into"), preferred);
        general->addRow(UiText::tr("When text is already in that language"), fallback);
        auto *popupMode = new WrappingCheckBox(UiText::tr("Show translations as a compact popup"));
        popupMode->setChecked(config["popup_mode"].toBool(true));
        general->addRow(popupMode);
        auto *popupHelp =
            label(UiText::tr("Appears only when translating. Click outside to dismiss; expand "
                             "to keep working in the full app."),
                  "muted");
        popupHelp->setWordWrap(true);
        general->addRow(popupHelp);
        auto *typing = new WrappingCheckBox(UiText::tr("Translate as you type"));
        typing->setObjectName("translateAsYouType");
        typing->setChecked(config["translate_as_you_type"].toBool(true));
        general->addRow(typing);
        auto *typingHelp = label(UiText::tr("The full translator translates shortly after you stop "
                                            "typing. %1 always translates immediately.")
                                     .arg(translateKeyLabel()),
                                 "muted");
        typingHelp->setWordWrap(true);
        general->addRow(typingHelp);
        // The interface language sits with the other languages; it needs a restart.
        auto *interfaceLanguage = new GlassComboBox;
        interfaceLanguage->setObjectName("interfaceLanguage");
        // Language names stay in their own language so people can find theirs.
        interfaceLanguage->addItem(UiText::tr("Follow system"), "system");
        interfaceLanguage->addItem(QStringLiteral("English"), "en");
        interfaceLanguage->addItem(QStringLiteral("Русский"), "ru");
        const auto currentInterface = config["ui_language"].toString("system");
        interfaceLanguage->setCurrentIndex(
            std::max(0, interfaceLanguage->findData(currentInterface)));
        general->addRow(UiText::tr("Interface language"), interfaceLanguage);
        auto *interfaceHelp = label(UiText::tr("Restart Ranslator to apply a new interface "
                                               "language. Translation languages are separate."),
                                    "muted");
        interfaceHelp->setWordWrap(true);
        // Offered once the chosen language differs from the one this process runs in.
        auto *restartNow = button(UiText::tr("Restart now"), "restartForInterfaceLanguage");
        restartNow->setToolTip(
            UiText::tr("Save the settings and restart Ranslator in the chosen language"));
        auto *interfaceRow = new QWidget;
        auto *interfaceLayout = new QHBoxLayout(interfaceRow);
        interfaceLayout->setContentsMargins(0, 0, 0, 0);
        interfaceLayout->setSpacing(14);
        interfaceLayout->addWidget(interfaceHelp, 1);
        interfaceLayout->addWidget(restartNow, 0, Qt::AlignVCenter);
        general->addRow(interfaceRow);
        const auto offerRestart = [=, this] {
            restartNow->setVisible(restartAvailable() &&
                                   interfaceLanguage->currentData().toString() !=
                                       startedInterfaceLanguage);
            restartNow->setEnabled(!restartWaiting);
        };
        offerRestart();
        connect(interfaceLanguage, &QComboBox::currentIndexChanged, restartNow,
                [offerRestart](int) { offerRestart(); });
        auto *providers = page(UiText::tr("Translation"),
                               UiText::tr("Choose the service that translates your text."));
        auto *provider = new GlassComboBox;
        provider->setObjectName("providerSelect");
        for (auto item : QList<QPair<QString, QString>>{
                 {UiText::tr("Automatic · local Ollama, otherwise Google, Yandex, then MyMemory"),
                  "auto"},
                 {UiText::tr("Ollama · local models"), "ollama"},
                 {UiText::tr("Google Translate · free online, no account"), "google"},
                 {UiText::tr("Yandex Translate · free online, no account"), "yandex"},
                 {UiText::tr("DeepL · API key (Free or Pro)"), "deepl"},
                 {UiText::tr("Compatible LLM API"), "compatible"},
                 {"LibreTranslate", "libretranslate"},
                 {UiText::tr("Lingva · Google through a Lingva instance"), "lingva"},
                 {UiText::tr("MyMemory · free online service"), "mymemory"},
                 {UiText::tr("Local command / runtime"), "cli"}})
            provider->addItem(item.first, item.second);
        provider->setCurrentIndex(provider->findData(config["provider"].toString()));
        providers->addRow(UiText::tr("Provider"), provider);
        auto *endpoint = new QLineEdit(config["endpoint"].toString());
        endpoint->setObjectName("providerEndpoint");
        endpoint->setPlaceholderText(UiText::tr("http://127.0.0.1:11434 or https://server/v1"));
        providers->addRow(UiText::tr("Base URL"), endpoint);
        auto *model = new GlassComboBox;
        model->setObjectName("providerModel");
        model->setEditable(true);
        model->setInsertPolicy(QComboBox::NoInsert);
        model->setAccessibleName(UiText::tr("Translation model"));
        model->setEditText(config["model"].toString());
        model->lineEdit()->setPlaceholderText(
            UiText::tr("First installed model, or type a model name"));
        auto *modelRow = new QWidget;
        auto *modelLayout = new QHBoxLayout(modelRow);
        modelLayout->setContentsMargins(0, 0, 0, 0);
        auto *refresh = button(UiText::tr("Refresh"));
        refresh->setAccessibleName(UiText::tr("Refresh available models"));
        modelLayout->addWidget(model, 1);
        modelLayout->addWidget(refresh);
        providers->addRow(UiText::tr("Model"), modelRow);
        auto *modelStatus =
            label(UiText::tr("Discover models from your running local runtime or API."), "muted");
        modelStatus->setWordWrap(true);
        providers->addRow(modelStatus);
        auto *keyField = new SecretField("providerKey", UiText::tr("Enter API key"));
        auto *key = keyField->edit;
        providers->addRow(UiText::tr("API key"), keyField);
        auto *keyEnv = new QLineEdit(config["api_key_env"].toString());
        keyEnv->setObjectName("providerKeyEnv");
        providers->addRow(UiText::tr("Or environment variable"), keyEnv);
        auto *formality = new GlassComboBox;
        formality->setObjectName("providerFormality");
        formality->addItem(UiText::tr("Default"), "");
        formality->addItem(UiText::tr("More formal"), "prefer_more");
        formality->addItem(UiText::tr("Less formal"), "prefer_less");
        formality->setCurrentIndex(
            std::max(0, formality->findData(config["formality"].toString())));
        providers->addRow(UiText::tr("Formality"), formality);
        auto *email = new QLineEdit(config["email"].toString());
        email->setObjectName("providerEmail");
        email->setPlaceholderText(UiText::tr("Optional · raises the free daily limit"));
        providers->addRow(UiText::tr("Email for MyMemory"), email);
        auto *runtime = new GlassComboBox;
        runtime->setAccessibleName(UiText::tr("CLI runtime"));
        runtime->setObjectName("runtimeSelect");
        runtime->addItem(UiText::tr("Custom command"), "custom");
        const auto initialRuntime = config["cli_runtime"].toString("custom");
        if (initialRuntime != "custom") {
            runtime->addItem(initialRuntime, initialRuntime);
            runtime->setCurrentIndex(1);
        }
        auto *detect = button(UiText::tr("Detect runtimes"));
        auto *runtimeRow = new QWidget;
        auto *runtimeLayout = new QHBoxLayout(runtimeRow);
        runtimeLayout->setContentsMargins(0, 0, 0, 0);
        runtimeLayout->setSpacing(10);
        runtimeLayout->addWidget(runtime, 1);
        runtimeLayout->addWidget(detect);
        providers->addRow(UiText::tr("CLI runtime"), runtimeRow);
        auto *freeOnly = new WrappingCheckBox(UiText::tr("Show models labeled free by OpenCode"));
        freeOnly->setChecked(config["cli_free_only"].toBool(true));
        providers->addRow(freeOnly);
        auto *runtimeStatus = label("", "muted");
        runtimeStatus->setWordWrap(true);
        providers->addRow(runtimeStatus);
        auto *cli = new QLineEdit(config["cli_program"].toString());
        cli->setObjectName("runtimeExecutable");
        cli->setPlaceholderText("/path/to/translator");
        providers->addRow(UiText::tr("CLI executable"), cli);
        auto *args = new QLineEdit(QString::fromUtf8(
            QJsonDocument(config["cli_args"].toArray()).toJson(QJsonDocument::Compact)));
        args->setObjectName("runtimeArguments");
        args->setPlaceholderText("[\"--target\", \"{target}\"]");
        providers->addRow(UiText::tr("CLI arguments (JSON array)"), args);
        auto *timeout = new NumberField;
        timeout->setObjectName("requestTimeout");
        timeout->setRange(5, 300);
        timeout->setSuffix(UiText::tr(" seconds"));
        timeout->setValue(config["timeout_seconds"].toInt());
        providers->addRow(UiText::tr("Request timeout"), timeout);
        // Loading a local model takes seconds; Ollama unloads it after this long without use.
        auto *keepAlive = new GlassComboBox;
        keepAlive->setObjectName("ollamaKeepAlive");
        keepAlive->setAccessibleName(UiText::tr("Keep the model loaded"));
        keepAlive->addItem(UiText::tr("5 minutes"), "5m");
        keepAlive->addItem(UiText::tr("30 minutes"), "30m");
        keepAlive->addItem(UiText::tr("2 hours"), "2h");
        keepAlive->addItem(UiText::tr("Until Ranslator quits"), "quit");
        keepAlive->setCurrentIndex(
            std::max(0, keepAlive->findData(config["ollama_keep_alive"].toString("30m"))));
        providers->addRow(UiText::tr("Keep the model loaded"), keepAlive);
        auto *privacy = label("", "muted");
        privacy->setWordWrap(true);
        providers->addRow(privacy);
        const auto request = std::make_shared<quint64>(0);
        const auto loading = std::make_shared<bool>(false);
        const auto restoring = std::make_shared<bool>(false);
        const auto modelEdited = std::make_shared<bool>(false);
        const auto profiles = std::make_shared<QJsonObject>(config["provider_profiles"].toObject());
        const auto secretDrafts =
            std::make_shared<QHash<QString, QPair<QString, QString>>>();
        auto effectiveStorage = [](const QJsonObject &obj) -> QString {
            const auto s = obj["api_key_storage"].toString();
            if (s == "keyring" || s == "plaintext")
                return s;
            if (!obj["api_key"].toString().isEmpty())
                return "plaintext";
            return "none";
        };
        auto profileKey = [=] {
            const auto id = provider->currentData().toString();
            return id == "cli" ? id + "/" + runtime->currentData().toString() : id;
        };
        const auto activeProfile = std::make_shared<QString>(profileKey());
        auto storageFor = [=, this](const QString &profKey) -> QString {
            const auto savedId = config["provider"].toString();
            const auto savedProf =
                savedId == "cli" ? savedId + "/" + config["cli_runtime"].toString("custom")
                                 : savedId;
            if (profKey == savedProf)
                return effectiveStorage(config);
            if (profiles->contains(profKey))
                return effectiveStorage(profiles->value(profKey).toObject());
            return "none";
        };
        keyField->setState(storageFor(*activeProfile), "keep", {});
        auto readProfile = [=] {
            QJsonParseError parse;
            const auto document = QJsonDocument::fromJson(args->text().toUtf8(), &parse);
            return QJsonObject{
                {"endpoint", endpoint->text().trimmed()},
                {"model", model->currentText().trimmed()},
                {"api_key", ""},
                {"api_key_storage", keyField->storage},
                {"api_key_env", keyEnv->text().trimmed()},
                {"cli_program", cli->text().trimmed()},
                // Retain unfinished argument edits in the dialog; Save validates every draft.
                {"cli_args", parse.error == QJsonParseError::NoError && document.isArray()
                                 ? QJsonValue(document.array())
                                 : QJsonValue(args->text())},
                {"cli_free_only", freeOnly->isChecked()},
                {"timeout_seconds", timeout->value()},
                {"formality", formality->currentData().toString()},
                {"email", email->text().trimmed()}};
        };
        profiles->insert(*activeProfile, readProfile());
        auto canListModels = [=] {
            const auto id = provider->currentData().toString();
            return id == "auto" || id == "ollama" || id == "compatible" ||
                   (id == "cli" && runtime->currentData().toString() == "opencode");
        };
        const QPointer<QDialog> guard(dialog);
        auto refreshModels = [=, this] {
            if (!canListModels())
                return;
            auto candidate = config;
            const auto draft = readProfile();
            for (auto it = draft.begin(); it != draft.end(); ++it)
                candidate[it.key()] = it.value();
            candidate["provider_profiles"] = QJsonObject{};
            candidate["provider"] = provider->currentData().toString();
            candidate["cli_runtime"] = runtime->currentData().toString();
            *request = ++settingsRequest;
            *loading = true;
            *modelEdited = false;
            refresh->setEnabled(false);
            modelStatus->setText(UiText::tr("Looking for models…"));
            QJsonObject message{
                {"type", "list_models"}, {"id", qint64(*request)}, {"config", candidate}};
            if (keyField->currentAction() == "set" && !keyField->draftValue().isEmpty())
                message["api_key_override"] = keyField->draftValue();
            else if (keyField->currentAction() == "clear")
                message["api_key_cleared"] = true;
            send(message);
        };
        onModels = [=](QJsonObject value) {
            if (!guard || quint64(value["id"].toDouble()) != *request)
                return;
            *loading = false;
            refresh->setEnabled(canListModels());
            const auto error = value["error"].toString();
            if (!error.isEmpty()) {
                modelStatus->setText(error);
                return;
            }
            const auto selected = model->currentText();
            model->clear();
            for (auto entry : value["models"].toArray())
                model->addItem(entry.toString());
            // Compatible APIs can accept custom IDs absent from their catalog. Local catalogs
            // are authoritative, unless the user explicitly typed an ID during this lookup.
            if (!selected.isEmpty() && (model->findText(selected) >= 0 || *modelEdited ||
                                        provider->currentData().toString() == "compatible"))
                model->setEditText(selected);
            // English has no plural catalog: one model has its own text.
            modelStatus->setText(
                model->count() == 1 ? UiText::tr("Connected · 1 model available")
                : model->count() > 0
                    ? UiText::tr("Connected · %n models available", nullptr, model->count())
                    : UiText::tr("Connected, but no models installed. Install a model in your "
                                 "runtime, then Refresh."));
        };
        connect(refresh, &QPushButton::clicked, dialog, refreshModels);
        auto updateProvider = [=] {
            const auto id = provider->currentData().toString();
            endpoint->setPlaceholderText(
                id == "ollama"   ? UiText::tr("http://127.0.0.1:11434 (default)")
                : id == "lingva" ? UiText::tr("https://lingva.ml (default)")
                : id == "deepl"  ? UiText::tr("Automatic from the key (api-free or api.deepl.com)")
                                 : "https://server/v1");
            endpoint->setEnabled(id == "ollama" || id == "compatible" || id == "libretranslate" ||
                                 id == "lingva" || id == "deepl");
            model->setEnabled(id == "auto" || id == "ollama" || id == "compatible" ||
                              (id == "cli" && runtime->currentData().toString() != "custom"));
            refresh->setEnabled(canListModels() && !*loading);
            keyField->setEnabled(id == "compatible" || id == "libretranslate" || id == "deepl");
            keyEnv->setEnabled(keyField->isEnabled());
            formality->setEnabled(id == "deepl");
            cli->setEnabled(id == "cli");
            args->setEnabled(id == "cli");
            providers->setRowVisible(runtimeRow, id == "cli");
            providers->setRowVisible(runtimeStatus, id == "cli");
            providers->setRowVisible(freeOnly, id == "cli" &&
                                                   runtime->currentData().toString() == "opencode");
            providers->setRowVisible(endpoint, endpoint->isEnabled());
            providers->setRowVisible(modelRow, model->isEnabled());
            providers->setRowVisible(modelStatus, model->isEnabled());
            providers->setRowVisible(keyField, keyField->isEnabled());
            providers->setRowVisible(keyEnv, keyEnv->isEnabled());
            providers->setRowVisible(formality, formality->isEnabled());
            email->setEnabled(id == "mymemory");
            providers->setRowVisible(email, email->isEnabled());
            providers->setRowVisible(cli, cli->isEnabled());
            providers->setRowVisible(args, args->isEnabled());
            providers->setRowVisible(timeout, id != "auto" && id != "mymemory");
            providers->setRowVisible(keepAlive, id == "auto" || id == "ollama");
            privacy->setText(
                id == "auto"
                    ? UiText::tr(
                          "Uses a local Ollama model when one is installed; your text then "
                          "stays on this device, and its errors are shown instead of trying "
                          "online services. Without a local model, selected text is sent online "
                          "to Google Translate, then Yandex Translate, then MyMemory; an engine "
                          "that blocks your network is skipped for a few minutes. The widget "
                          "shows which provider answered.")
                : id == "ollama"
                    ? UiText::tr("Models run on your Ollama server. Use localhost to keep your "
                                 "words on this device.")
                : id == "google"
                    ? UiText::tr("Selected text is sent to Google without an account; Google's "
                                 "terms and privacy policy apply. Long text is sent in parts. "
                                 "Screenshots are processed on your device.")
                : id == "yandex"
                    ? UiText::tr("Selected text is sent to Yandex without an account, through the "
                                 "service Yandex Browser uses to translate pages; Yandex's terms "
                                 "and privacy policy apply. Long text is sent in parts. "
                                 "Screenshots are processed on your device.")
                : id == "deepl"
                    ? UiText::tr("Selected text is sent to DeepL with your API key. Keys ending "
                                 "in :fx use DeepL API Free automatically. Formality applies to "
                                 "languages that support it.")
                : id == "lingva"
                    ? UiText::tr("Selected text is sent to the Lingva instance you enter, which "
                                 "forwards it to Google. Public instances are often unavailable; "
                                 "use one you host or trust.")
                : id == "mymemory"
                    ? UiText::tr("Selected text is sent to MyMemory online in pieces of up to "
                                 "500 bytes. Its free daily quota is small; an email address, "
                                 "sent with each request, raises it. Google Translate is usually "
                                 "more reliable.")
                : id == "cli"
                    ? UiText::tr(
                          "Custom: raw text on stdin, translation on stdout. Presets add a "
                          "translation "
                          "prompt and decode runtime output. CLI models may use cloud services and "
                          "account quotas. Arguments remain editable: {target}, {source}, {model}.")
                    : UiText::tr("Only text you choose to translate is sent to this provider. "
                                 "Screenshots are processed on your device."));
        };
        auto invalidateModels = [=, this] {
            *request = ++settingsRequest;
            *loading = false;
            const auto selected = model->currentText();
            model->clear();
            model->setEditText(selected);
            refresh->setEnabled(canListModels());
            modelStatus->setText(
                canListModels() ? UiText::tr("Refresh to discover models for these settings.")
                                : UiText::tr("Uses the runtime default, or enter a model ID."));
        };
        auto switchProfile = [=] {
            if (*activeProfile == profileKey())
                return;
            profiles->insert(*activeProfile, readProfile());
            secretDrafts->insert(*activeProfile,
                                 {keyField->currentAction(), keyField->draftValue()});
            *activeProfile = profileKey();
            const bool known = profiles->contains(*activeProfile);
            auto draft = profiles->value(*activeProfile).toObject();
            if (!known && provider->currentData().toString() == "cli" &&
                runtime->currentData().toString() != "custom") {
                const auto id = runtime->currentData().toString();
                auto path = runtime->currentData(Qt::UserRole + 1).toJsonValue().toString();
                if (path.isEmpty())
                    path = id == "antigravity" ? "agy" : id;
                draft["cli_program"] = path;
                draft["cli_args"] = runtime->currentData(Qt::UserRole + 2).toJsonValue().toArray();
            }
            *restoring = true;
            endpoint->setText(draft["endpoint"].toString());
            model->clear();
            model->setEditText(draft["model"].toString());
            const auto savedDraft =
                secretDrafts->value(*activeProfile, QPair<QString, QString>{"keep", {}});
            keyField->setState(storageFor(*activeProfile), savedDraft.first, savedDraft.second);
            keyEnv->setText(draft["api_key_env"].toString("RANSLATOR_API_KEY"));
            cli->setText(draft["cli_program"].toString());
            args->setText(draft["cli_args"].isString()
                              ? draft["cli_args"].toString()
                              : QString::fromUtf8(QJsonDocument(draft["cli_args"].toArray())
                                                      .toJson(QJsonDocument::Compact)));
            freeOnly->setChecked(draft["cli_free_only"].toBool(true));
            timeout->setValue(draft["timeout_seconds"].toInt(90));
            formality->setCurrentIndex(
                std::max(0, formality->findData(draft["formality"].toString())));
            email->setText(draft["email"].toString());
            *restoring = false;
            invalidateModels();
            updateProvider();
            refreshModels();
        };
        keyField->changed = [=] {
            if (!*restoring)
                invalidateModels();
        };
        keyField->editingFinished = [=] {
            if (!*restoring && !*loading && canListModels())
                refreshModels();
        };
        connect(provider, &QComboBox::currentIndexChanged, dialog, [=](int) { switchProfile(); });
        connect(runtime, &QComboBox::currentIndexChanged, dialog, [=](int) { switchProfile(); });
        connect(model->lineEdit(), &QLineEdit::textEdited, dialog, [=] { *modelEdited = true; });
        connect(model, &QComboBox::activated, dialog, [=] { *modelEdited = true; });
        for (auto *field : {endpoint, keyEnv, cli, args}) {
            connect(field, &QLineEdit::textChanged, dialog, [=] {
                if (!*restoring)
                    invalidateModels();
            });
            connect(field, &QLineEdit::editingFinished, dialog, [=] {
                if (!*restoring && !*loading && canListModels())
                    refreshModels();
            });
        }
        updateProvider();
        connect(tabs, &QStackedWidget::currentChanged, dialog, [=](int index) {
            if (index == 1 && canListModels() && !*loading && model->count() == 0)
                refreshModels();
        });
        onRuntimes = [=](QJsonObject value) {
            if (!guard)
                return;
            const QSignalBlocker blocker(runtime);
            const auto selected = runtime->currentData().toString();
            runtime->clear();
            runtime->addItem(UiText::tr("Custom command"), "custom");
            int found = 0;
            for (auto entry : value["runtimes"].toArray()) {
                const auto item = entry.toObject();
                const bool installed = item["installed"].toBool();
                found += installed;
                runtime->addItem(item["name"].toString() + (installed
                                                                ? UiText::tr(" · Found")
                                                                : UiText::tr(" · Not installed")),
                                 item["id"].toString());
                runtime->setItemData(runtime->count() - 1, item["path"], Qt::UserRole + 1);
                runtime->setItemData(runtime->count() - 1, item["args"], Qt::UserRole + 2);
            }
            if (runtime->findData(selected) < 0)
                runtime->addItem(selected, selected);
            runtime->setCurrentIndex(runtime->findData(selected));
            // English has no plural catalog, so one runtime has its own sentence; n still picks
            // the plural form in other languages.
            const bool host = value["sandboxed"].toBool();
            runtimeStatus->setText(
                !value["host_error"].toString().isEmpty() ? value["host_error"].toString()
                : found == 1 && host
                    ? UiText::tr("1 runtime found on the host. Uses its existing login; no "
                                 "account setup is changed.")
                : found == 1 ? UiText::tr("1 runtime found. Uses its existing login; no account "
                                          "setup is changed.")
                : host       ? UiText::tr("%n runtimes found on the host. Uses each runtime's "
                                          "existing login; no account setup is changed.",
                                          nullptr, found)
                             : UiText::tr("%n runtimes found. Uses each runtime's existing login; "
                                          "no account setup is changed.",
                                          nullptr, found));
            updateProvider();
        };
        connect(detect, &QPushButton::clicked, dialog, [] { send({{"type", "list_runtimes"}}); });
        connect(freeOnly, &QCheckBox::toggled, dialog, [=](bool) {
            if (!*restoring && provider->currentData().toString() == "cli" &&
                runtime->currentData().toString() == "opencode") {
                invalidateModels();
                refreshModels();
            }
        });
        send({{"type", "list_runtimes"}});
        auto *bindings = page(UiText::tr("Shortcuts"),
                              UiText::tr("Start each tool from any app with a key combination."));
        QList<ShortcutRecorder *> sequences;
        QList<QSpinBox *> taps;
        QList<QPushButton *> clears;
        for (const auto &id : shortcutActions) {
            auto b = config[id].toObject();
            const QString title = id == "show_window"           ? UiText::tr("Show translator")
                                  : id == "translate_selection" ? UiText::tr("Translate selection")
                                  : id == "translate_clipboard" ? UiText::tr("Translate clipboard")
                                  : id == "once"                ? onceTitle()
                                  : id == "continuous"          ? UiText::tr("Auto translate")
                                  : id == "snapshot"            ? UiText::tr("Snapshot")
                                                                : Modes::title(id);
            auto *row = new QWidget;
            auto *h = new QHBoxLayout(row);
            h->setContentsMargins(0, 0, 0, 0);
            // Every row reserves the Turn off column, so the recorders line up; Turn off is
            // disabled while the shortcut is not set. An icon, so the row fits a narrow window
            // in every language; its name says what it does.
            auto *off = iconButton("close", UiText::tr("Turn off shortcut: %1").arg(title));
            const auto recorder = std::make_shared<QPointer<ShortcutRecorder>>();
            auto *seq =
                new ShortcutRecorder(b["sequence"].toString(),
                                     [recorder, off = QPointer<QPushButton>(off)](bool active) {
                                         send({{"type", "shortcut_recording"}, {"active", active}});
                                         if (!active && off && *recorder)
                                             off->setEnabled(!(*recorder)->sequence().isEmpty());
                                     });
            *recorder = seq;
            seq->setObjectName(QString("shortcut_%1").arg(id));
            seq->setAccessibleName(QString(UiText::tr("Record shortcut: %1")).arg(title));
            auto *tap = new NumberField;
            tap->setObjectName(QString("shortcutTaps_%1").arg(id));
            tap->setRange(1, 3);
            tap->setValue(b["taps"].toInt());
            const auto describePresses = [tap](int count) {
                // The number is drawn by QSpinBox; n still selects the language's plural form.
                tap->setSuffix(count == 1 ? UiText::tr(" press", nullptr, count)
                                          : UiText::tr(" presses", nullptr, count));
            };
            describePresses(tap->value());
            connect(tap, &QSpinBox::valueChanged, tap, describePresses);
            tap->setAccessibleName(QString(UiText::tr("Shortcut presses: %1")).arg(title));
            h->addWidget(seq, 1);
            h->addWidget(tap);
            h->addWidget(off);
            // Every action is optional: the others remain available without it.
            off->setObjectName(QString("shortcutClear_%1").arg(id));
            off->setEnabled(!seq->sequence().isEmpty());
            connect(off, &QPushButton::clicked, seq, [seq, off] {
                seq->clear();
                off->setEnabled(false);
            });
            sequences << seq;
            taps << tap;
            clears << off;
            bindings->addRow(title, row);
        }
        // Restores every action's default chord and a single press; Save applies it.
        auto *resetShortcuts = button(UiText::tr("Reset to defaults"), "shortcutsReset");
        resetShortcuts->setAccessibleName(UiText::tr("Reset all shortcuts to defaults"));
        connect(resetShortcuts, &QPushButton::clicked, dialog, [sequences, taps, clears] {
            for (int i = 0; i < shortcutActions.size(); ++i) {
                sequences[i]->setSequence(defaultShortcut(shortcutActions[i]));
                taps[i]->setValue(1);
                clears[i]->setEnabled(!sequences[i]->sequence().isEmpty());
            }
        });
        auto *resetRow = new QWidget;
        auto *resetLayout = new QHBoxLayout(resetRow);
        resetLayout->setContentsMargins(0, 0, 0, 0);
        resetLayout->addStretch();
        resetLayout->addWidget(resetShortcuts);
        bindings->addRow(QString(), resetRow);
        // Each timing says what it changes right under it.
        const auto hint = [bindings](const QString &text) {
            auto *hint = label(text, "muted");
            hint->setWordWrap(true);
            bindings->addRow(hint);
            return hint;
        };
        // Translate next selection stops waiting after this long, so a shortcut pressed by
        // accident does not translate text selected much later. The slider's last step is "No
        // limit" (0 in the settings file).
        constexpr int noSelectLimit = 61;
        auto *selectWait = new QWidget;
        auto *selectWaitLayout = new QHBoxLayout(selectWait);
        selectWaitLayout->setContentsMargins(0, 0, 0, 0);
        selectWaitLayout->setSpacing(12);
        auto *selectTimeout = new QSlider(Qt::Horizontal);
        selectTimeout->setObjectName("selectTimeout");
        selectTimeout->setRange(1, noSelectLimit);
        selectTimeout->setSingleStep(1);
        selectTimeout->setPageStep(5);
        const int selectSeconds = config.value("select_timeout_seconds").toInt(5);
        selectTimeout->setValue(selectSeconds <= 0 ? noSelectLimit : qMin(selectSeconds, 60));
        auto *selectTimeoutValue = label(QString(), "fieldLabel");
        selectTimeoutValue->setObjectName("selectTimeoutValue");
        selectTimeoutValue->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        const auto describeSelectTimeout = [selectTimeout, selectTimeoutValue](int value) {
            const auto text = value >= noSelectLimit ? UiText::tr("No limit")
                                                     : UiText::tr("%n s", nullptr, value);
            selectTimeoutValue->setText(text);
            selectTimeout->setAccessibleDescription(text);
        };
        selectTimeoutValue->setMinimumWidth(
            qMax(selectTimeoutValue->fontMetrics().horizontalAdvance(UiText::tr("No limit")),
                 selectTimeoutValue->fontMetrics().horizontalAdvance(
                     UiText::tr("%n s", nullptr, 60))) +
            4);
        describeSelectTimeout(selectTimeout->value());
        connect(selectTimeout, &QSlider::valueChanged, selectTimeoutValue, describeSelectTimeout);
        selectWaitLayout->addWidget(selectTimeout, 1);
        selectWaitLayout->addWidget(selectTimeoutValue);
        bindings->addRow(UiText::tr("Translate next selection waits"), selectWait);
        selectTimeout->setAccessibleName(UiText::tr("Translate next selection waits"));
        hint(UiText::tr("After you press Translate next selection, Ranslator waits this long for "
                        "you to select text in another app, then stops waiting. A shortcut "
                        "pressed by accident then does not translate text you select much "
                        "later. The status line counts the time down; Esc stops waiting "
                        "sooner."));
        auto *tapWindow = new NumberField;
        tapWindow->setRange(150, 2000);
        tapWindow->setSuffix(UiText::tr(" ms"));
        tapWindow->setValue(config["tap_window_ms"].toInt());
        bindings->addRow(UiText::tr("Time between presses"), tapWindow);
        hint(UiText::tr("For a shortcut pressed 2 or 3 times, such as Shift ×2: the longest "
                        "pause between the presses. Shorter means fewer shortcuts triggered by "
                        "accident while typing; longer is easier for slow presses."));
        auto *settle = new NumberField;
        settle->setRange(100, 3000);
        settle->setSuffix(UiText::tr(" ms"));
        settle->setValue(config["selection_delay_ms"].toInt());
        bindings->addRow(UiText::tr("Wait for selection to settle"), settle);
        hint(UiText::tr("A selection is translated once it has stayed the same this long, so "
                        "text is not translated while you are still selecting it."));
        auto *clipboard = new WrappingCheckBox(UiText::tr("Also translate copied text while listening"));
        clipboard->setChecked(config["watch_clipboard"].toBool());
        bindings->addRow(clipboard);
        auto *rules = label(
            UiText::tr(
                "Choose how selected text gets translated. Translate selection: select text "
                "first, then press the shortcut. Translate next selection: press the shortcut, "
                "then select. Auto translate: every new selection is translated until you press "
                "it again."),
            "muted");
        rules->setObjectName("shortcutRules");
        rules->setWordWrap(true);
        bindings->insertRow(2, rules); // After the page heading and subtitle.
        auto *help = label(
            UiText::tr(
                "Click a shortcut to record it, then press and release the keys. Esc cancels; "
                "click outside to keep the previous shortcut. Save applies your changes. "
                "Choose 1–3 presses separately. Examples: Ctrl+Alt+R, Shift ×2, Ctrl+Shift ×2. "
                "Modifier-only chords need support "
                "from your desktop and count on release. A selection triggers after it stays "
                "unchanged for the delay above. The same shortcut toggles each listener off."),
            "muted");
        help->setWordWrap(true);
        bindings->addRow(help);
#ifdef Q_OS_MACOS
        auto *copyHelp = label(
            UiText::tr("Translate selection reads the selection through Accessibility. In apps "
                       "that do not share it, Ranslator copies it with ⌘C and then restores your "
                       "clipboard. Password fields are never read."),
            "muted");
        copyHelp->setWordWrap(true);
        bindings->addRow(copyHelp);
#endif
        auto *ocr = page(UiText::tr("Text recognition"),
                         UiText::tr("How Snapshot captures the screen and reads its text."));
        auto *copySnapshot = new WrappingCheckBox(UiText::tr("Copy selected snapshot text to clipboard"));
        copySnapshot->setChecked(config["snapshot_copy_text"].toBool());
        ocr->addRow(copySnapshot);
        auto *captureMode = new GlassComboBox;
        captureMode->setObjectName("captureMode");
        captureMode->setAccessibleName(UiText::tr("Snapshot capture mode"));
        captureMode->addItem(UiText::tr("Current monitor · where Snapshot is invoked"), "auto");
        captureMode->addItem(UiText::tr("All monitors · one view on each screen"), "desktop");
        captureMode->addItem(UiText::tr("Select a rectangular area"), "region");
#ifndef Q_OS_MACOS
        captureMode->addItem(UiText::tr("System screenshot picker"), "picker");
#endif
        captureMode->setCurrentIndex(
            captureMode->findData(config["capture_mode"].toString("auto")));
        if (captureMode->currentIndex() < 0)
            captureMode->setCurrentIndex(captureMode->findData("region"));
        ocr->addRow(UiText::tr("Snapshot"), captureMode);
        auto *captureHelp = label("", "muted");
        captureHelp->setObjectName("captureModeHelp");
        captureHelp->setWordWrap(true);
        auto describeCapture = [this, captureMode, captureHelp] {
            const auto mode = captureMode->currentData().toString();
            const bool nativeCapture = Capture::directCaptureAvailable() ||
                                       Capture::x11Available() || gnomeDesktop.available()
#ifdef Q_OS_MACOS
                                       || true
#endif
                ;
            if (mode == "picker" || !nativeCapture) {
                captureHelp->setText(UiText::tr(
                    "Your desktop's screenshot service chooses the monitor or area and may ask "
                    "for permission. Available capture presets depend on that service. The "
                    "selection view returns to the monitor where Snapshot was invoked."));
            } else if (mode == "desktop") {
                captureHelp->setText(UiText::tr(
                    "Each monitor shows its own screenshot at the correct scale. Select text on "
                    "any screen; its translation stays there. Escape closes all snapshot views."));
            } else if (mode == "region") {
                captureHelp->setText(UiText::tr(
                    "Choose a rectangular area, then select its text in the frozen snapshot."));
            } else {
                captureHelp->setText(UiText::tr(
                    "Captures the current monitor. The frozen selection view and translation "
                    "stay on that monitor. Move to the desired monitor before pressing the "
                    "shortcut."));
            }
        };
        connect(captureMode, &QComboBox::currentIndexChanged, dialog, describeCapture);
        describeCapture();
        ocr->addRow(captureHelp);
        // Apple Vision exists only on macOS. Elsewhere the saved value is kept and Tesseract runs.
        auto *ocrEngine = new GlassComboBox;
        ocrEngine->setObjectName("ocrEngine");
        ocrEngine->setAccessibleName(UiText::tr("Text recognition engine"));
#ifdef Q_OS_MACOS
        ocrEngine->addItem(UiText::tr("Apple Vision · built into macOS"), "vision");
#endif
        ocrEngine->addItem(UiText::tr("Tesseract · uses language packs"), "tesseract");
        ocrEngine->setCurrentIndex(std::max(
            0, ocrEngine->findData(
                   config["ocr_engine"].toString("auto") == "tesseract" ? "tesseract" : "vision")));
        ocr->addRow(UiText::tr("Recognition"), ocrEngine);
        ocr->setRowVisible(ocrEngine, ocrEngine->count() > 1);
        auto *ocrLang = new OcrLanguagesField(config["ocr_languages"].toString());
        ocr->addRow(UiText::tr("OCR languages"), ocrLang);
        auto *chooseOcr = button(UiText::tr("Choose installed languages…"));
        chooseOcr->setObjectName("chooseInstalledOcr");
        ocr->addRow(chooseOcr);
        auto *data = new QLineEdit(config["tessdata_dir"].toString());
        data->setObjectName("ocrModelDirectory");
        data->setPlaceholderText(UiText::tr("Automatic · bundled, downloaded and system models"));
        ocr->addRow(UiText::tr("Custom model directory"), data);
        auto *packs = button(UiText::tr("Language packs…"));
        packs->setObjectName("ocrLanguagePacks");
        ocr->addRow(packs);
        connect(chooseOcr, &QPushButton::clicked, dialog,
                [=, this] { openPacks(ocrLang, data, dialog, true); });
        connect(packs, &QPushButton::clicked, dialog,
                [=, this] { openPacks(ocrLang, data, dialog); });
        ocrLang->download = [=, this] { openPacks(ocrLang, data, dialog); };
        // Which chosen models are installed: every model list answers it, this request first.
        ocrLang->refresh = [this, data, ocrEngine] {
            if (ocrEngine->currentData().toString() != "vision")
                send({{"type", "list_packs"},
                      {"id", qint64(++settingsRequest)},
                      {"directory", data->text().trimmed()}});
        };
        onOcrStatus = [field = QPointer<OcrLanguagesField>(ocrLang)](const QJsonObject &value) {
            if (field)
                field->setPacks(value["packs"].toArray());
        };
        connect(data, &QLineEdit::editingFinished, ocrLang, [ocrLang] { ocrLang->refresh(); });
        ocrLang->refresh();
        auto *ocrHelp = label("", "muted");
        ocrHelp->setObjectName("ocrEngineHelp");
        ocrHelp->setWordWrap(true);
        ocr->addRow(ocrHelp);
        auto describeEngine = [ocrEngine, ocrLang, data, packs, chooseOcr, ocrHelp] {
            const bool vision = ocrEngine->currentData().toString() == "vision";
            // Vision needs no model files, so Tesseract's model controls would have no effect.
            data->setEnabled(!vision);
            packs->setEnabled(!vision);
            chooseOcr->setVisible(!vision);
            ocrHelp->setText(
                vision ? UiText::tr(
                             "Apple Vision reads most scripts and detects languages on its own; "
                             "OCR languages tell it which to prefer. The first recognition after "
                             "installing or updating macOS prepares its models in the background "
                             "and can take about a minute. Screenshot text recognition stays on "
                             "your device; only the words you select go to the translation "
                             "provider.")
                       : UiText::tr(
                             "Choose installed languages with checkboxes; no language codes need "
                             "to be typed. System, downloaded and custom models are detected "
                             "automatically. Language packs adds more models. Recognition stays on "
                             "your device; only the words you select go to the translation "
                             "provider."));
        };
        connect(ocrEngine, &QComboBox::currentIndexChanged, dialog, describeEngine);
        describeEngine();
        auto *appearance =
            page(UiText::tr("Appearance"), UiText::tr("Color scheme, transparency and motion."));
        auto *theme = new GlassComboBox;
        theme->addItem(UiText::tr("Follow system"), "system");
        theme->addItem(UiText::tr("Light"), "light");
        theme->addItem(UiText::tr("Dark"), "dark");
        theme->setCurrentIndex(theme->findData(config["appearance"].toString("system")));
        appearance->addRow(UiText::tr("Color scheme"), theme);
        auto *opaque = new WrappingCheckBox(UiText::tr("Reduce transparency"));
        opaque->setChecked(config["reduce_transparency"].toBool());
        auto *motion = new WrappingCheckBox(UiText::tr("Reduce motion"));
        motion->setChecked(config["reduce_motion"].toBool());
        appearance->addRow(opaque);
        appearance->addRow(motion);
        auto *materialHelp =
            label(UiText::tr("Glass picks up the colors behind your window. Reduce "
                             "transparency for a solid, higher-contrast surface."),
                  "muted");
        materialHelp->setWordWrap(true);
        appearance->addRow(materialHelp);
        auto previewAppearance = [=, this] {
            auto candidate = config;
            candidate["appearance"] = theme->currentData().toString();
            candidate["reduce_transparency"] = opaque->isChecked();
            candidate["reduce_motion"] = motion->isChecked();
            Design::configure(candidate);
        };
        connect(theme, &QComboBox::currentIndexChanged, dialog, [=](int) { previewAppearance(); });
        connect(opaque, &QCheckBox::toggled, dialog, [=](bool) { previewAppearance(); });
        connect(motion, &QCheckBox::toggled, dialog, [=](bool) { previewAppearance(); });
        connect(dialog, &QDialog::finished, this, [this](int) { Design::configure(config); });
        auto *startup = page(UiText::tr("Startup"),
                             UiText::tr("Start Ranslator automatically when you log in."));
        autostartToggle = new WrappingCheckBox(UiText::tr("Start Ranslator when I log in"));
        autostartToggle->setObjectName("autostartToggle");
        startup->addRow(autostartToggle);
        autostartDetail = label("", "muted");
        autostartDetail->setObjectName("autostartDetail");
        autostartDetail->setWordWrap(true);
        startup->addRow(autostartDetail);
        startup->addRow(label(UiText::tr("Changes take effect immediately."), "muted"));
        loginSettingsButton = button(UiText::tr("Open Login Items settings"));
        startup->addRow(loginSettingsButton);
        connect(loginSettingsButton, &QPushButton::clicked, dialog,
                [this] { autostart->openSystemSettings(); });
        connect(autostartToggle, &QCheckBox::toggled, dialog,
                [this](bool enabled) { changeAutostart(enabled); });
        syncAutostart();
        startup->addRow(label(UiText::tr("Updates"), "sectionHeading"));
        auto *checkUpdates = new WrappingCheckBox(UiText::tr("Check for updates automatically"));
        checkUpdates->setObjectName("checkUpdatesToggle");
        checkUpdates->setChecked(config["check_updates"].toBool(true));
        startup->addRow(checkUpdates);
        settingsUpdateStatus = label("", "muted");
        settingsUpdateStatus->setObjectName("settingsUpdateStatus");
        settingsUpdateStatus->setWordWrap(true);
        startup->addRow(settingsUpdateStatus);
        auto *updateRow = new QWidget;
        auto *updateActions = new QHBoxLayout(updateRow);
        updateActions->setContentsMargins(0, 0, 0, 0);
        updateActions->setSpacing(8);
        settingsUpdateCheck = button(UiText::tr("Check now"));
        settingsUpdateCheck->setObjectName("settingsUpdateCheck");
        settingsUpdateNotes = button(UiText::tr("What's new"), "primary");
        settingsUpdateNotes->setObjectName("settingsUpdateNotes");
        settingsUpdateNotes->hide();
        updateActions->addWidget(settingsUpdateCheck);
        updateActions->addWidget(settingsUpdateNotes);
        updateActions->addStretch();
        startup->addRow(updateRow);
        auto *updatePrivacy = label(
            UiText::tr("Checks GitHub Releases at most once a day using your network proxy "
                       "settings. No personal data is sent."),
            "muted");
        updatePrivacy->setWordWrap(true);
        startup->addRow(updatePrivacy);
        connect(settingsUpdateCheck, &QPushButton::clicked, dialog,
                [] { send({{"type", "update_check"}}); });
        connect(settingsUpdateNotes, &QPushButton::clicked, dialog, [this] { openUpdateDialog(); });
        syncUpdateUi();
        auto *modesPage =
            page(UiText::tr("Modes"),
                 UiText::tr("Choose which tools Ranslator offers, and how they work."));
        auto modeCollectors = std::make_shared<QList<std::function<void(QJsonObject &)>>>();
        auto modeDrafts = std::make_shared<QList<Modes::SettingsPage::Draft>>();
        Modes::SettingsPage modeRows;
        modeRows.addWidget = [modesPage](QWidget *widget) { modesPage->addRow(widget); };
        modeRows.addField = [modesPage](const QString &title, QWidget *field) {
            modesPage->addRow(title, field);
        };
        modeRows.setRowVisible = [modesPage](QWidget *field, bool visible) {
            modesPage->setRowVisible(field, visible);
        };
        modeRows.heading = [](const QString &text) { return label(text, "sectionHeading"); };
        modeRows.help = [](const QString &text) {
            auto *help = label(text, "muted");
            // Modes may rename a hint to find it again; the property keeps it muted.
            help->setProperty("muted", true);
            help->setWordWrap(true);
            return help;
        };
        modeRows.collectors = modeCollectors.get();
        modeRows.drafts = modeDrafts.get();
        Modes::addSettings(modeRows, config);
        auto *wordsPage = page(UiText::tr("Words"),
                               UiText::tr("Hear a word, see how it is pronounced, and keep the "
                                          "ones you want to learn."));
        auto wordRows = modeRows;
        wordRows.addWidget = [wordsPage](QWidget *widget) { wordsPage->addRow(widget); };
        wordRows.addField = [wordsPage](const QString &title, QWidget *field) {
            wordsPage->addRow(title, field);
        };
        wordRows.setRowVisible = [wordsPage](QWidget *field, bool visible) {
            wordsPage->setRowVisible(field, visible);
        };
        Words::addSettings(wordRows, config);
        Vocabulary::addSettings(wordRows, config);
        auto *historyPage = page(UiText::tr("History"),
                                 UiText::tr("What Ranslator keeps on this computer, and for how "
                                            "long. Nothing in history leaves your device."));
        auto historyRows = modeRows;
        historyRows.addWidget = [historyPage](QWidget *widget) { historyPage->addRow(widget); };
        historyRows.addField = [historyPage](const QString &title, QWidget *field) {
            historyPage->addRow(title, field);
        };
        historyRows.setRowVisible = [historyPage](QWidget *field, bool visible) {
            historyPage->setRowVisible(field, visible);
        };
        History::addSettings(historyRows, config);
        auto *networkPage =
            page(UiText::tr("Network"),
                 UiText::tr("Route online requests through a proxy. Applies to online translation "
                            "services, dictionary lookups, OCR language downloads, visual search "
                            "and update checks; local Ollama and your browser are unaffected."));
        const auto net = config["network"].toObject();
        auto *proxyMode = new GlassComboBox;
        proxyMode->setObjectName("networkProxyMode");
        proxyMode->addItem(UiText::tr("Follow system (environment, KDE, GNOME)"), "system");
        proxyMode->addItem(UiText::tr("No proxy (direct connection)"), "none");
        proxyMode->addItem(UiText::tr("Manual proxy"), "manual");
        proxyMode->setCurrentIndex(
            std::max(0, proxyMode->findData(net["proxy_mode"].toString("system"))));
        networkPage->addRow(UiText::tr("Proxy"), proxyMode);
        auto *proxyUrl = new QLineEdit(net["proxy_url"].toString());
        proxyUrl->setObjectName("networkProxyUrl");
        proxyUrl->setPlaceholderText("http://127.0.0.1:7890 or socks5://127.0.0.1:1080");
        networkPage->addRow(UiText::tr("Proxy URL"), proxyUrl);
        auto *proxyUser = new QLineEdit(net["proxy_username"].toString());
        proxyUser->setObjectName("networkProxyUser");
        proxyUser->setPlaceholderText(UiText::tr("Optional"));
        networkPage->addRow(UiText::tr("Username"), proxyUser);
        auto *proxyPasswordField =
            new SecretField("networkProxyPassword", UiText::tr("Optional"));
        auto proxyPasswordStorage = [](const QJsonObject &netObj) -> QString {
            const auto s = netObj["proxy_password_storage"].toString();
            if (s == "keyring" || s == "plaintext")
                return s;
            if (!netObj["proxy_password"].toString().isEmpty())
                return "plaintext";
            return "none";
        };
        proxyPasswordField->setState(proxyPasswordStorage(net), "keep", {});
        networkPage->addRow(UiText::tr("Password"), proxyPasswordField);
        auto *proxyPasswordEnv = new QLineEdit(
            net["proxy_password_env"].toString("RANSLATOR_PROXY_PASSWORD"));
        proxyPasswordEnv->setObjectName("networkProxyPasswordEnv");
        networkPage->addRow(UiText::tr("Or password environment variable"), proxyPasswordEnv);
        auto *noProxy = new QLineEdit(net["no_proxy"].toString(
            "localhost,127.0.0.1,::1,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16"));
        noProxy->setObjectName("networkNoProxy");
        noProxy->setPlaceholderText("localhost,127.0.0.1,::1,192.168.0.0/16");
        networkPage->addRow(UiText::tr("Bypass proxy for"), noProxy);
        auto *networkHelp = label(
            UiText::tr("Localhost and 127.0.0.1 always connect directly so local Ollama keeps "
                       "working. SOCKS5 resolves domain names through the proxy."),
            "muted");
        networkHelp->setWordWrap(true);
        networkPage->addRow(networkHelp);
        auto *testRow = new QWidget;
        auto *testLayout = new QHBoxLayout(testRow);
        testLayout->setContentsMargins(0, 6, 0, 0);
        testLayout->setSpacing(12);
        auto *testNetwork = button(UiText::tr("Test connection"));
        testNetwork->setObjectName("networkTestButton");
        auto *networkTestStatus = label("", "muted");
        networkTestStatus->setObjectName("networkTestStatus");
        networkTestStatus->setWordWrap(true);
        testLayout->addWidget(testNetwork, 0, Qt::AlignTop);
        testLayout->addWidget(networkTestStatus, 1, Qt::AlignVCenter);
        networkPage->addRow(testRow);
        auto updateProxyFields = [=] {
            const auto mode = proxyMode->currentData().toString();
            const bool manual = mode == "manual";
            const bool active = mode != "none";
            proxyUrl->setEnabled(manual);
            proxyUser->setEnabled(manual);
            proxyPasswordField->setEnabled(manual);
            proxyPasswordEnv->setEnabled(manual);
            noProxy->setEnabled(active);
            networkPage->setRowVisible(proxyUrl, manual);
            networkPage->setRowVisible(proxyUser, manual);
            networkPage->setRowVisible(proxyPasswordField, manual);
            networkPage->setRowVisible(proxyPasswordEnv, manual);
            networkPage->setRowVisible(noProxy, active);
        };
        updateProxyFields();
        connect(proxyMode, &QComboBox::currentIndexChanged, dialog,
                [=](int) { updateProxyFields(); });
        const auto networkTestId = std::make_shared<quint64>(0);
        connect(testNetwork, &QPushButton::clicked, dialog, [=, this] {
            *networkTestId = ++settingsRequest;
            testNetwork->setEnabled(false);
            networkTestStatus->setStyleSheet("");
            networkTestStatus->setText(UiText::tr("Testing connection…"));
            QJsonObject netDraft{{"proxy_mode", proxyMode->currentData().toString()},
                                 {"proxy_url", proxyUrl->text().trimmed()},
                                 {"proxy_username", proxyUser->text().trimmed()},
                                 {"proxy_password", ""},
                                 {"proxy_password_storage", proxyPasswordField->storage},
                                 {"proxy_password_env", proxyPasswordEnv->text().trimmed()},
                                 {"no_proxy", noProxy->text().trimmed()}};
            QJsonObject msg{{"type", "network_test"},
                            {"id", qint64(*networkTestId)},
                            {"network", netDraft}};
            if (proxyPasswordField->currentAction() == "set" &&
                !proxyPasswordField->draftValue().isEmpty())
                msg["proxy_password_override"] = proxyPasswordField->draftValue();
            else if (proxyPasswordField->currentAction() == "clear")
                msg["proxy_password_cleared"] = true;
            send(msg);
        });
        onNetworkTest = [=](QJsonObject value) {
            if (!guard || quint64(value["id"].toDouble()) != *networkTestId)
                return;
            testNetwork->setEnabled(true);
            const auto err = value["error"].toString();
            if (!err.isEmpty()) {
                networkTestStatus->setStyleSheet(
                    QString("color: %1;").arg(Design::errorColor().name()));
                networkTestStatus->setText(err);
                return;
            }
            QStringList lines;
            const auto warning = value["warning"].toString();
            if (!warning.isEmpty())
                lines << warning;
            for (const auto &entry : value["results"].toArray()) {
                const auto obj = entry.toObject();
                const QString mark = obj["ok"].toBool() ? QStringLiteral("✓") : QStringLiteral("✕");
                lines << QString("%1 %2: %3")
                             .arg(mark, obj["name"].toString(), obj["detail"].toString());
            }
            networkTestStatus->setStyleSheet(
                value["ok"].toBool() ? QStringLiteral("color: #4f8c73;") : QString());
            networkTestStatus->setText(lines.join('\n'));
        };
        navigation->addStretch();
        auto *error = label("", "error");
        error->setWordWrap(true);
        settingsError = error;
        layout->addWidget(error);
        auto *buttons = new QDialogButtonBox;
        buttons->addButton(button(UiText::tr("Save"), "primary"), QDialogButtonBox::AcceptRole);
        buttons->addButton(button(UiText::tr("Close")), QDialogButtonBox::RejectRole);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
        // Builds the settings to save from the form; returns a problem to show instead.
        const std::function<QString(QJsonObject &)> collectSettings =
            [=, this](QJsonObject &candidate) -> QString {
            candidate = config;
            for (const auto &collect : *modeCollectors)
                collect(candidate);
            candidate["ui_language"] = interfaceLanguage->currentData().toString();
            candidate["preferred_language"] = languageValue(preferred);
            candidate["popup_mode"] = popupMode->isChecked();
            candidate["translate_as_you_type"] = typing->isChecked();
            candidate["fallback_language"] = languageValue(fallback);
            candidate["provider"] = provider->currentData().toString();
            candidate["endpoint"] = endpoint->text().trimmed();
            candidate["cli_program"] = cli->text().trimmed();
            candidate["cli_runtime"] = runtime->currentData().toString();
            candidate["cli_free_only"] = freeOnly->isChecked();
            candidate["model"] = model->currentText().trimmed();
            candidate["api_key"] = "";
            candidate["api_key_storage"] = keyField->storage;
            candidate["api_key_env"] = keyEnv->text().trimmed();
            candidate["cli_program"] = cli->text().trimmed();
            QJsonParseError parse;
            auto parsed = QJsonDocument::fromJson(args->text().toUtf8(), &parse);
            if (parse.error != QJsonParseError::NoError || !parsed.isArray()) {
                return UiText::tr("CLI arguments must be a JSON array of strings.");
            }
            for (auto value : parsed.array())
                if (!value.isString()) {
                    return UiText::tr("Every CLI argument must be a string.");
                }
            candidate["cli_args"] = parsed.array();
            candidate["timeout_seconds"] = timeout->value();
            candidate["formality"] = formality->currentData().toString();
            candidate["email"] = email->text().trimmed();
            candidate["ollama_keep_alive"] = keepAlive->currentData().toString();
            profiles->insert(*activeProfile, readProfile());
            secretDrafts->insert(*activeProfile,
                                 {keyField->currentAction(), keyField->draftValue()});
            QJsonObject sanitizedProfiles;
            for (auto it = profiles->begin(); it != profiles->end(); ++it) {
                auto entry = it.value().toObject();
                const auto arguments = entry["cli_args"];
                bool valid = arguments.isArray();
                for (const auto &argument : arguments.toArray())
                    valid = valid && argument.isString();
                if (!valid) {
                    return UiText::tr("Fix the CLI argument array in %1 before saving.")
                        .arg(it.key());
                }
                entry["api_key"] = "";
                sanitizedProfiles.insert(it.key(), entry);
            }
            candidate["provider_profiles"] = sanitizedProfiles;
            QJsonObject secretEdits;
            for (auto it = secretDrafts->cbegin(); it != secretDrafts->cend(); ++it) {
                if (it.value().first == "set" && !it.value().second.isEmpty())
                    secretEdits.insert("api_key/" + it.key(),
                                       QJsonObject{{"action", "set"}, {"value", it.value().second}});
                else if (it.value().first == "clear")
                    secretEdits.insert("api_key/" + it.key(), QJsonObject{{"action", "clear"}});
            }
            if (proxyPasswordField->currentAction() == "set" &&
                !proxyPasswordField->draftValue().isEmpty())
                secretEdits.insert("network/proxy_password",
                                   QJsonObject{{"action", "set"},
                                               {"value", proxyPasswordField->draftValue()}});
            else if (proxyPasswordField->currentAction() == "clear")
                secretEdits.insert("network/proxy_password", QJsonObject{{"action", "clear"}});
            candidate["network"] =
                QJsonObject{{"proxy_mode", proxyMode->currentData().toString()},
                            {"proxy_url", proxyUrl->text().trimmed()},
                            {"proxy_username", proxyUser->text().trimmed()},
                            {"proxy_password", ""},
                            {"proxy_password_storage", proxyPasswordField->storage},
                            {"proxy_password_env", proxyPasswordEnv->text().trimmed()},
                            {"no_proxy", noProxy->text().trimmed()}};
            candidate["check_updates"] = checkUpdates->isChecked();
            candidate["_secret_edits"] = secretEdits;
            candidate["tap_window_ms"] = tapWindow->value();
            candidate["select_timeout_seconds"] =
                selectTimeout->value() >= noSelectLimit ? 0 : selectTimeout->value();
            candidate["selection_delay_ms"] = settle->value();
            candidate["watch_clipboard"] = clipboard->isChecked();
            candidate["ocr_languages"] = ocrLang->codes().join(QLatin1Char('+'));
#ifdef Q_OS_MACOS
            candidate["ocr_engine"] = ocrEngine->currentData().toString();
#endif
            candidate["tessdata_dir"] = data->text().trimmed();
            candidate["snapshot_copy_text"] = copySnapshot->isChecked();
            candidate["capture_mode"] = captureMode->currentData().toString();
            candidate["appearance"] = theme->currentData().toString();
            candidate["reduce_transparency"] = opaque->isChecked();
            candidate["reduce_motion"] = motion->isChecked();
            int i = 0;
            for (const auto &id : shortcutActions) {
                candidate[id] =
                    QJsonObject{{"sequence", sequences[i]->sequence()}, {"taps", taps[i]->value()}};
                ++i;
            }
            auto problem = validateShortcuts(candidate);
            if (!problem.isEmpty()) {
                return problem;
            }
            return {};
        };
        auto saveSettingsWithConsent = [=, this](bool allowPlaintext) {
            error->setStyleSheet("");
            QJsonObject candidate;
            const auto problem = collectSettings(candidate);
            if (!problem.isEmpty()) {
                error->setText(problem);
                return false;
            }
            const auto secretUpdates = candidate.take("_secret_edits").toObject();
            candidate.remove("_secrets");
            candidate.remove("_app_version");
            candidate.remove("_install_kind");
            send({{"type", "save_config"},
                  {"config", candidate},
                  {"secret_updates", secretUpdates},
                  {"allow_plaintext", allowPlaintext}});
            for (const auto &draft : *modeDrafts)
                if (draft.typed())
                    draft.enter();
            return true;
        };
        auto saveSettings = [saveSettingsWithConsent] { return saveSettingsWithConsent(false); };
        settingsPlaintextPrompt = [=, this, guard = QPointer<SettingsDialog>(dialog)](
                                      const QString &message) {
            if (!guard || guard->findChild<QMessageBox *>("plaintextConsentDialog"))
                return;
            auto *box = new QMessageBox(QMessageBox::Warning,
                                        UiText::tr("No system keyring available"), message,
                                        QMessageBox::Cancel, guard);
            box->setObjectName("plaintextConsentDialog");
            box->setAttribute(Qt::WA_DeleteOnClose);
            auto *savePlain =
                box->addButton(UiText::tr("Save unencrypted"), QMessageBox::AcceptRole);
            box->setDefaultButton(QMessageBox::Cancel);
            box->setWindowModality(Qt::WindowModal);
            box->setFont(guard->font());
            connect(box, &QDialog::finished, guard, [=, this](int) {
                if (box->clickedButton() == savePlain) {
                    saveSettingsWithConsent(true);
                } else {
                    closeSettingsAfterSave = false;
                    restartAfterSave = false;
                }
            });
            box->open();
        };
        connect(buttons, &QDialogButtonBox::accepted, dialog, [saveSettings] { saveSettings(); });
        // Saves exactly like Save; the restart follows once the controller has saved them.
        connect(restartNow, &QPushButton::clicked, dialog,
                [this, saveSettings] { restartAfterSave = saveSettings(); });
        // Unsaved edits: the form compared with what it showed when it opened or last saved.
        // Remembered interface state (target language, welcome card) is not a settings edit.
        auto settled = [](QJsonObject values) {
            for (const auto *key : {"last_target", "recent_targets", "welcome_shown", "_secrets",
                                    "_app_version", "_install_kind"})
                values.remove(key);
            return values;
        };
        const auto baseline = std::make_shared<QJsonObject>();
        collectSettings(*baseline);
        // A model list that fills in the model field is not an edit: an unedited form stays
        // unedited.
        onModels = [=, this, modelsArrived = onModels,
                    open = QPointer<SettingsDialog>(dialog)](QJsonObject value) {
            QJsonObject before;
            const bool clean =
                open && collectSettings(before).isEmpty() && settled(before) == settled(*baseline);
            modelsArrived(value);
            if (clean && open) {
                *baseline = {};
                collectSettings(*baseline);
            }
        };
        // A mode option remembered while Settings is open is the saved value now; the mode's own
        // control follows it unless it was changed here (see VisualSearch::rememberEngine).
        settingsOptionRemembered = [baseline](const QString &mode, const QString &key,
                                              const QJsonValue &value) {
            auto modes = (*baseline)["modes"].toObject();
            auto options = modes[mode].toObject();
            options[key] = value;
            modes[mode] = options;
            (*baseline)["modes"] = modes;
        };
        closeSettingsAfterSave = false;
        settingsSaved = [=, this, guard = QPointer<SettingsDialog>(dialog)] {
            if (!guard)
                return;
            *profiles = config["provider_profiles"].toObject();
            secretDrafts->clear();
            *restoring = true;
            keyField->setState(storageFor(*activeProfile), "keep", {});
            proxyPasswordField->setState(proxyPasswordStorage(config["network"].toObject()), "keep",
                                         {});
            *restoring = false;
            *baseline = {};
            collectSettings(*baseline);
            if (std::exchange(closeSettingsAfterSave, false))
                guard->reject();
        };
        // Asks without a nested event loop; the choice closes, saves or keeps the dialog.
        const auto discarding = std::make_shared<bool>(false);
        dialog->confirmClose = [=, this]() -> bool {
            QJsonObject current;
            const auto problem = collectSettings(current);
            const bool typed = std::any_of(modeDrafts->cbegin(), modeDrafts->cend(),
                                           [](const auto &draft) { return draft.typed(); });
            if (*discarding ||
                (!typed && problem.isEmpty() && settled(current) == settled(*baseline)))
                return true;
            if (dialog->findChild<QMessageBox *>("unsavedSettings"))
                return false;
            auto *box = new QMessageBox(
                QMessageBox::Question, UiText::tr("Unsaved changes"),
                UiText::tr("Save your changes before closing Settings?"),
                QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, dialog);
            box->setObjectName("unsavedSettings");
            box->setAttribute(Qt::WA_DeleteOnClose);
            box->setDefaultButton(QMessageBox::Save);
            box->setWindowModality(Qt::WindowModal);
            // An ordinary opaque window, measured with the style sheet's font so the question
            // is not cut off.
            box->setAttribute(Qt::WA_TranslucentBackground, false);
            box->ensurePolished();
            box->adjustSize();
            connect(box, &QMessageBox::finished, dialog, [=, this] {
                const auto choice = box->standardButton(box->clickedButton());
                if (choice == QMessageBox::Discard) {
                    *discarding = true;
                    dialog->reject();
                } else if (choice == QMessageBox::Save && saveSettings()) {
                    closeSettingsAfterSave = true; // Closes once the settings are saved.
                }
            });
            box->open();
            return false;
        };
        Activation::bringToFront(dialog);
    }

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        // A maximized pane's room decides the result's type size.
        if (event->type() == QEvent::Resize && translated && watched == translated->viewport())
            QTimer::singleShot(0, translated, [this] { fitResultFont(); });
        if (watched == actionBar && event->type() == QEvent::Resize)
            fitActionBar();
        if (watched == wordRow &&
            (event->type() == QEvent::ShowToParent || event->type() == QEvent::HideToParent))
            characterCount->setVisible(wordRow->isHidden());
        if (event->type() == QEvent::WindowDeactivate && watched == this)
            lastDeactivated.start();
        if (event->type() == QEvent::WindowActivate)
            if (auto *widget = qobject_cast<QWidget *>(watched); widget && ownWindow(widget))
                noteActivated(widget);
        if (event->type() == QEvent::WindowDeactivate) {
            if (auto *recorder = ShortcutRecorder::active();
                recorder && watched == recorder->window())
                recorder->cancelOnWindowDeactivation();
        }
        if (event->type() == QEvent::Hide || event->type() == QEvent::Show ||
            event->type() == QEvent::WindowActivate || event->type() == QEvent::WindowDeactivate) {
            if (auto *widget = qobject_cast<QWidget *>(watched); widget && widget->isWindow())
                QTimer::singleShot(0, this, [this] { syncSelectionFocus(); });
        }
        return GlassWindow::eventFilter(watched, event);
    }
    void resizeEvent(QResizeEvent *e) override {
        GlassWindow::resizeEvent(e);
        adaptLayout();
        // A height set by hand becomes the new base: a shorter text never shrinks the window
        // below it. The text's own resizes reach the height it asked for.
        if (heightBeforeText && !edgeToEdge() && height() != textHeight &&
            height() != e->oldSize().height()) {
            heightBeforeText = 0;
            textHeight = 0;
        }
    }
    void showEvent(QShowEvent *e) override {
        GlassWindow::showEvent(e);
        // A local model unloaded since the last translation is loaded while the user types.
        if (!smokeMode)
            send({{"type", "translator_shown"}});
        // Opened while a capture mode runs (from the tray, or with a result): it is back, and
        // hiding it again before the mode ends is the user's choice. The windows that return
        // after the mode leave it active.
        if (modeReturn.pending() && modeReturn.windows.last().widget == this)
            modeReturn.active = false;
        modeReturn.windows.removeIf([this](const auto &window) { return window.widget == this; });
        // Text that arrived while the window was hidden, such as a selection shown in the
        // popup, is fitted once it opens.
        if (fitTimer)
            fitTimer->start();
    }
    void changeEvent(QEvent *e) override {
        GlassWindow::changeEvent(e);
        if (e->type() == QEvent::WindowStateChange)
            syncWindowState();
    }
    // Double-clicking the header maximizes or restores, as a title bar does.
    void mouseDoubleClickEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton && languageBar &&
            e->position().y() < languageBar->geometry().top()) {
            toggleMaximized();
            e->accept();
            return;
        }
        GlassWindow::mouseDoubleClickEvent(e);
    }
    bool edgeToEdge() const {
        return isMaximized() || isFullScreen() || property("edgeToEdge").toBool();
    }
    void toggleMaximized() {
        if (isMaximized() || isFullScreen())
            showNormal();
        else
            showMaximized();
    }
    void syncWindowState() {
        if (!maximizeButton)
            return;
        const bool large = edgeToEdge();
        maximizeButton->setProperty("glyph", large ? "restore" : "maximize");
        const auto name = large ? UiText::tr("Restore window size") : UiText::tr("Maximize window");
        maximizeButton->setAccessibleName(name);
        maximizeButton->setToolTip(name);
        maximizeButton->update();
        adaptLayout();
        Design::applyBackdrop(this);
        update();
    }
    // Panes sit side by side in a wide window. Content keeps a readable width: beyond it the
    // column is centred, and the action bar keeps its natural width instead of stretching.
    void adaptLayout() {
        if (!panes)
            return;
        const bool wide = width() >= 900;
        panes->setDirection(wide ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
        // Edge-to-edge glass has no 20 px shadow canvas around it.
        const int rim = edgeToEdge() ? 0 : int(Design::windowInset);
        // A maximized window gives the tagline's row to the text.
        if (tagline)
            tagline->setVisible(!edgeToEdge());
        const int maxContent = 1680;
        const int side = std::max(24 + rim, (width() - maxContent) / 2);
        layout()->setContentsMargins(side, 22 + rim, side, 20 + rim);
        if (auto *bar = findChild<QWidget *>("actionBar")) {
            // Room for every action with its name, also in longer languages, but no wider.
            bar->setMaximumWidth(wide ? std::max(bar->minimumSizeHint().width(), 1040)
                                      : QWIDGETSIZE_MAX);
            layout()->setAlignment(bar, wide ? Qt::AlignHCenter : Qt::Alignment());
        }
    }
    // How many pixels a text pane needs beyond what it shows.
    static int overflow(QPlainTextEdit *edit) {
        const auto text = edit->toPlainText();
        if (text.isEmpty())
            return 0;
        const qreal margin = edit->document()->documentMargin();
        const QFontMetricsF metrics(edit->font());
        const qreal width = std::max<qreal>(40, edit->viewport()->width() - 2 * margin - 4);
        const auto bounds = metrics.boundingRect(QRectF(0, 0, width, 1e7),
                                                 Qt::TextWordWrap | Qt::TextExpandTabs, text);
        return int(std::ceil(bounds.height() + 2 * margin)) - edit->viewport()->height();
    }
    // A long text makes the window taller, up to 85% of the screen's free height. A shorter one
    // makes it shorter again, never below the height it had before: only once the text was
    // replaced as a whole or typing paused, and not while a translation is on its way, so
    // translate-as-you-type never makes it bounce. Clear returns to the earlier size.
    void fitToText() {
        if (!isVisible() || edgeToEdge() || !screen() || !panes)
            return;
        const bool shrink = textReplaced && !resultPending && !typingPause->isActive();
        if (shrink)
            textReplaced = false;
        const int source = overflow(sourceText), result = overflow(translated);
        // Stacked panes share added height equally. A little headroom means a growing text
        // takes a few steps, not one per line, and a window that shrank does not grow again
        // for the next line.
        const bool stacked = panes->direction() == QBoxLayout::TopToBottom;
        const int wanted = height() + (stacked ? 2 : 1) * std::max(source, result) + 48;
        if (source <= 0 && result <= 0) {
            if (shrink && heightBeforeText)
                shrinkForText(shrunkHeight(height(), wanted, heightBeforeText));
            return;
        }
        // Tests and previews may stand in a larger screen than the offscreen one.
        const auto forced = property("availableArea").toRect();
        const auto available = forced.isValid() ? forced : screen()->availableGeometry();
        const int target = grownHeight(height(), wanted, available.height());
        if (target <= height())
            return;
        if (!heightBeforeText)
            heightBeforeText = height();
        textHeight = target;
        if (QGuiApplication::platformName() == "wayland") {
            resize(width(), target); // The compositor keeps it on screen.
            return;
        }
        QRect frame = geometry();
        frame.setHeight(target);
        if (frame.bottom() > available.bottom())
            frame.moveBottom(available.bottom());
        if (frame.top() < available.top())
            frame.moveTop(available.top());
        setGeometry(frame);
    }
    // The top edge stays where it is, so the text the user reads does not move.
    void shrinkForText(int target) {
        if (target >= height())
            return;
        textHeight = target > heightBeforeText ? target : 0;
        if (!textHeight)
            heightBeforeText = 0;
        resize(width(), target);
    }
    void restoreTextHeight() {
        const int base = heightBeforeText;
        heightBeforeText = textHeight = 0;
        textReplaced = false;
        if (base && !edgeToEdge() && height() > base)
            resize(width(), base);
    }
    // Long results read in a smaller face; a short phrase stays large. The two thresholds keep
    // the size from flipping back and forth while a text is typed around one length.
    void fitResultFont() {
        const auto text = translated->toPlainText();
        const int lines = text.count('\n') + 1;
        const bool wasLong = translated->property("long").toBool();
        // A maximized window holds more at the large size: about the characters that fill the
        // pane at 21 px (each roughly 11.5 px wide on a 30 px line). A normal window uses
        // fixed limits, so growing for a long text does not switch the size back.
        const auto area = edgeToEdge() ? translated->viewport()->size() : QSize();
        const int room = int(qint64(area.width()) * area.height() / (11.5 * 30));
        const int lineRoom = std::max(4, area.height() / 30 / 2);
        const bool isLong = wasLong
                                ? text.size() > std::max(220, room * 3 / 4) || lines > lineRoom - 1
                                : text.size() > std::max(280, room) || lines > lineRoom;
        if (isLong == wasLong)
            return;
        translated->setProperty("long", isLong);
        translated->style()->unpolish(translated);
        translated->style()->polish(translated);
        translated->setFont(Design::textFont(translated->font(), translatedTarget));
        translated->update();
    }
    void closeEvent(QCloseEvent *e) override {
        if (QSystemTrayIcon::isSystemTrayAvailable()) {
            hide();
            e->ignore();
        } else {
            send({{"type", "quit"}});
            quitApplication();
        }
    }

  public:
    // The height a long text may take: never less than now, at most 85% of the free height.
    static int grownHeight(int current, int wanted, int available) {
        const int cap = std::max(current, available * 85 / 100);
        return std::clamp(wanted, current, cap);
    }
    // The height a shorter text returns to: what it needs, never below the base. Steps under
    // 60 px wait unless they reach the base, so deleting a word does not nudge the window.
    static int shrunkHeight(int current, int wanted, int base) {
        const int target = std::max(wanted, base);
        return target < current && (target == base || current - target >= 60) ? target : current;
    }
    Window(QJsonObject cfg, bool smoke, Autostart *startup = nullptr)
        : config(cfg), portal(this), autostart(startup ? startup : new Autostart(this, !smoke)),
          x11Shortcuts(this), accessibleSelection(this), gnomeDesktop(this, !smoke),
          smokeMode(smoke) {
        startedInterfaceLanguage = cfg["ui_language"].toString("system");
        setObjectName("card");
        setWindowTitle("Ranslator");
        setMinimumSize(470, 600);
        resize(564, 720);
        auto *layout = new QVBoxLayout(this);
        // The painted glass begins 20 px inside the window's shadow canvas.
        // Leave real padding inside that rim, including the rounded header corners.
        layout->setContentsMargins(44, 42, 44, 40);
        layout->setSpacing(12);
        auto *top = new QHBoxLayout;
        auto *title = new QVBoxLayout;
        title->setSpacing(4);
        title->addWidget(label("Ranslator", "brand"));
        tagline = label(UiText::tr("A little closer to understanding."), "muted");
        title->addWidget(tagline);
        top->addLayout(title);
        top->addStretch();
        auto *settingsButton = iconButton("settings", UiText::tr("Open settings"));
        auto *closeButton = iconButton("close", UiText::tr("Close translator"));
        maximizeButton = iconButton("maximize", UiText::tr("Maximize window"));
        maximizeButton->setObjectName("maximizeWindow");
        History::attachButton(top);
        top->addWidget(settingsButton);
        top->addWidget(maximizeButton);
        top->addWidget(closeButton);
        connect(closeButton, &QPushButton::clicked, this, &QWidget::close);
        connect(maximizeButton, &QPushButton::clicked, this, [this] { toggleMaximized(); });
        connect(settingsButton, &QPushButton::clicked, this, [this] { openSettings(); });
        layout->addLayout(top);
        layout->addSpacing(4);
        auto *languageSurface = new GlassSurface;
        languageSurface->setProperty("radius", 23);
        auto *langs = new QHBoxLayout(languageSurface);
        langs->setContentsMargins(10, 5, 10, 5);
        langs->setSpacing(0);
        sourceLanguage = languages(true);
        targetLanguage = languages(false);
        sourceLanguage->setObjectName("language");
        targetLanguage->setObjectName("language");
        sourceLanguage->setMinimumWidth(140);
        targetLanguage->setMinimumWidth(140);
        updateLanguageHint();
        setLanguage(targetLanguage, rememberedTarget());
        langs->addWidget(sourceLanguage, 1);
        swapButton = iconButton("swap", UiText::tr("Swap languages"));
        swapButton->setToolTip(UiText::tr("Swap languages and texts · %1")
                                   .arg(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_S)
                                            .toString(QKeySequence::NativeText)));
        langs->addWidget(swapButton);
        langs->addWidget(targetLanguage, 1);
        connect(swapButton, &QPushButton::clicked, this, [this] {
            auto source = languageValue(sourceLanguage);
            auto target = languageValue(targetLanguage);
            if (!translated->toPlainText().isEmpty()) {
                source = translatedSource;
                target = translatedTarget;
                setSourceText(translated->toPlainText());
                translated->clear();
            }
            if (target == "auto")
                target = config["preferred_language"].toString();
            setLanguage(sourceLanguage, target);
            setLanguage(targetLanguage,
                        source == "auto" ? config["fallback_language"].toString() : source);
            if (!sourceText->toPlainText().isEmpty())
                translate();
        });
        layout->addWidget(languageSurface);
        languageBar = languageSurface;
        chipRow = new QHBoxLayout;
        chipRow->setContentsMargins(0, 0, 4, 0);
        chipRow->setSpacing(4);
        chipRow->addStretch(1);
        layout->addLayout(chipRow);
        updateTargetChips();
        connect(targetLanguage, &QComboBox::currentIndexChanged, this,
                [this] { syncTargetChips(); });
        connect(targetLanguage->lineEdit(), &QLineEdit::textChanged, this,
                [this] { syncTargetChips(); });
        for (int index = 0; index < 3; ++index) {
            auto *keys = new QShortcut(QKeySequence(Qt::ALT | (Qt::Key_1 + index)), this);
            connect(keys, &QShortcut::activated, this, [this, index] {
                if (index < chips.size() && chips[index])
                    chips[index]->click();
            });
        }
        auto *sourceSurface = new GlassSurface;
        sourceSurface->setObjectName("sourceEditorSurface");
        sourceSurface->setProperty("pane", "input");
        auto *sourceLayout = new QVBoxLayout(sourceSurface);
        sourceLayout->setContentsMargins(18, 12, 12, 10);
        sourceLayout->setSpacing(6);
        auto *sourceHeader = new QHBoxLayout;
        sourceHeader->setSpacing(2);
        sourceHeader->addWidget(label(UiText::tr("ORIGINAL"), "eyebrow"));
        sourceHeader->addStretch();
        Dictation::attachButton(sourceHeader);
        listenSource = iconButton("speak", UiText::tr("Listen to the original"));
        listenSource->setFixedSize(28, 28);
        sourceHeader->addWidget(listenSource);
        clearButton = iconButton("close", UiText::tr("Clear text"));
        clearButton->setFixedSize(28, 28);
        sourceHeader->addWidget(clearButton);
        sourceLayout->addLayout(sourceHeader);
        sourceText = new QPlainTextEdit;
        sourceText->setObjectName("sourceText");
        sourceText->setPlaceholderText(
            UiText::tr("Type or paste text here…\n%1 to translate")
                .arg(Design::macStyle ? shortcutLabel("Meta+Return") : QString("Ctrl+Enter")));
        sourceText->setAccessibleName(UiText::tr("Text to translate"));
        sourceText->setMinimumHeight(96);
        sourceText->setFrameShape(QFrame::NoFrame);
        sourceText->viewport()->setAutoFillBackground(false);
        sourceLayout->addWidget(sourceText, 1);
        auto *sourceFooter = new QHBoxLayout;
        sourceFooter->setSpacing(8);
        characterCount = label({}, "characterCount");
        characterCount->setToolTip(UiText::tr("Characters"));
        characterCount->setAccessibleName(UiText::tr("Character count"));
        sourceFooter->addWidget(characterCount, 1);
        // The word row stands in for the character count, which says nothing about a word: so it
        // needs no height of its own, and a word never makes the window taller.
        wordRow = new Words::Row(Words::Place::Translator);
        sourceFooter->addWidget(wordRow, 1);
        translateButton = button(UiText::tr("Translate"), "primary");
        translateButton->setProperty("glyph", "arrow");
        translateButton->setMinimumWidth(116);
        translateButton->setFixedHeight(34);
        translateButton->setToolTip(UiText::tr("Translate now · %1").arg(translateKeyLabel()));
        sourceFooter->addWidget(translateButton);
        sourceLayout->addLayout(sourceFooter);
        sourceSurface->setFocusPolicy(Qt::StrongFocus);
        sourceSurface->setFocusProxy(sourceText);
        sourceSurface->setCursor(Qt::IBeamCursor);
        panes = new QBoxLayout(QBoxLayout::TopToBottom);
        panes->setSpacing(12);
        panes->addWidget(sourceSurface, 1);
        layout->addLayout(panes, 1);
        connect(qApp, &QApplication::focusChanged, sourceSurface,
                [sourceSurface] { sourceSurface->update(); });
        auto *resultSurface = new GlassSurface;
        resultSurface->setObjectName("translationSurface");
        resultSurface->setProperty("pane", "output");
        auto *resultLayout = new QVBoxLayout(resultSurface);
        resultLayout->setContentsMargins(18, 12, 12, 10);
        resultLayout->setSpacing(6);
        auto *outHeader = new QHBoxLayout;
        outHeader->setSpacing(2);
        route = label(UiText::tr("TRANSLATION"), "eyebrow");
        outHeader->addWidget(route);
        outHeader->addStretch();
        listenResult = iconButton("speak", UiText::tr("Listen to the translation"));
        listenResult->setFixedSize(28, 28);
        outHeader->addWidget(listenResult);
        copyButton = iconButton("copy", UiText::tr("Copy"));
        copyButton->setFixedSize(28, 28);
        copyButton->setToolTip(UiText::tr("Copy translation · %1")
                                   .arg(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C)
                                            .toString(QKeySequence::NativeText)));
        copyButton->setEnabled(false);
        outHeader->addWidget(copyButton);
        resultLayout->addLayout(outHeader);
        translationError = new TranslationError(UiText::tr("Retry translation"));
        resultLayout->addWidget(translationError);
        connect(translationError->retry, &QPushButton::clicked, this,
                [this] { retryTranslation(); });
        connect(translationError->provider, &QPushButton::clicked, this,
                [this] { openProviderSettings(); });
        translated = new QPlainTextEdit;
        translated->setObjectName("translation");
        translated->setReadOnly(true);
        translated->setPlaceholderText(UiText::tr("Your words,\nin another language."));
        translated->setAccessibleName(UiText::tr("Translated text"));
        translated->setMinimumHeight(96);
        // A failure leaves the result empty; its row takes the room, so its buttons are not
        // cut off in a short window.
        translationError->visibilityChanged = [this](bool visible) {
            translated->setMinimumHeight(visible ? 0 : 96);
            translated->setSizePolicy(QSizePolicy::Expanding,
                                      visible ? QSizePolicy::Ignored : QSizePolicy::Expanding);
        };
        translated->setFrameShape(QFrame::NoFrame);
        translated->viewport()->setAutoFillBackground(false);
        resultLayout->addWidget(translated, 1);
        Dictionary::attach(resultLayout, translated);
        translated->viewport()->installEventFilter(this);
        fitTimer = new QTimer(this);
        fitTimer->setSingleShot(true);
        fitTimer->setInterval(150);
        connect(fitTimer, &QTimer::timeout, this, [this] { fitToText(); });
        typingPause = new QTimer(this);
        typingPause->setSingleShot(true);
        // Longer than translate-as-you-type's pause, so its request is on its way by then and
        // the height waits for that result.
        typingPause->setInterval(750);
        connect(typingPause, &QTimer::timeout, this, [this] {
            if (typingTimer->isActive()) {
                typingPause->start(); // Coarse timers may fire a little out of order.
                return;
            }
            textReplaced = true;
            fitToText();
        });
        connect(sourceText, &QPlainTextEdit::textChanged, fitTimer, qOverload<>(&QTimer::start));
        // Nobody types into the result: each change replaces it as a whole.
        connect(translated, &QPlainTextEdit::textChanged, this, [this] {
            fitResultFont();
            textReplaced = true;
            fitTimer->start();
        });
        connect(clearButton, &QPushButton::clicked, this, [this] {
            send({{"type", "cancel"}});
            typingTimer->stop();
            lastRequestKey.clear();
            translationRequest.clear();
            resultPending = false;
            sourceText->clear();
            translated->clear();
            translationError->hide();
            copyButton->setEnabled(false);
            route->setText(UiText::tr("TRANSLATION"));
            restoreTextHeight();
            sourceText->setFocus();
        });
        connect(copyButton, &QPushButton::clicked, this, [this] {
            QApplication::clipboard()->setText(translated->toPlainText());
            setStatus(UiText::tr("Translation copied."));
            copyButton->setProperty("glyph", "check");
            copyButton->update();
            QTimer::singleShot(1200, copyButton, [button = copyButton] {
                button->setProperty("glyph", "copy");
                button->update();
            });
        });
        progress = new QProgressBar;
        progress->setRange(0, 0);
        progress->setTextVisible(false);
        progress->setFixedHeight(3);
        progress->hide();
        resultLayout->addWidget(progress);
        auto *bottom = new QHBoxLayout;
        providerLabel = label(UiText::tr("Connecting…"), "provider");
        providerLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
        bottom->addWidget(providerLabel, 1);
        stopButton = iconButton("stop", UiText::tr("Stop"));
        stopButton->setFixedSize(28, 28);
        stopButton->setEnabled(false);
        stopButton->hide();
        bottom->addWidget(stopButton);
        resultLayout->addLayout(bottom);
        panes->addWidget(resultSurface, 1);
        connect(stopButton, &QPushButton::clicked, this, [] { send({{"type", "cancel"}}); });
        connect(translateButton, &QPushButton::clicked, this, [this] { translate(); });
        setupTypingConveniences();
        // Actions, not a segmented control: each starts its tool and, pressed again while the
        // tool runs, stops it. ⋯ holds the less used ways in.
        auto *modeSurface = new GlassSurface;
        actionBar = modeSurface;
        modeSurface->setObjectName("actionBar");
        modeSurface->setProperty("radius", 26);
        auto *modes = new QHBoxLayout(modeSurface);
        modes->setContentsMargins(6, 5, 6, 5);
        modes->setSpacing(4);
        // One name per tool, here and in the tray, Shortcuts and accessible names.
        onceButton = button(onceTitle());
        onceButton->setObjectName("nextSelection");
        onceButton->setAccessibleName(onceTitle());
        onceButton->setProperty("glyph", "select");
        onceButton->setCheckable(true);
        continuousButton = button(UiText::tr("Auto translate"));
        continuousButton->setObjectName("autoTranslate");
        continuousButton->setAccessibleName(UiText::tr("Auto translate"));
        continuousButton->setProperty("glyph", "loop");
        // While on: an accent tint and a live dot, so it does not read as hover.
        continuousButton->setProperty("toggle", true);
        continuousButton->setProperty("liveDot", true);
        continuousButton->setCheckable(true);
        auto *snapshot = button(UiText::tr("Snapshot"));
        snapshotButton = snapshot;
        snapshot->setObjectName("actionSnapshot");
        snapshot->setAccessibleName(UiText::tr("Snapshot"));
        snapshot->setProperty("glyph", "snapshot");
        // Translate screen and Search screen area are first-class: one click, never hidden in ⋯.
        screenButton = button(UiText::tr("Translate screen"));
        screenButton->setObjectName("actionScreenTranslate");
        screenButton->setAccessibleName(Modes::title("screen_translate"));
        screenButton->setProperty("glyph", "screen");
        searchButton = button(UiText::tr("Search area"));
        searchButton->setObjectName("actionVisualSearch");
        searchButton->setAccessibleName(Modes::title("visual_search"));
        searchButton->setProperty("glyph", "search-area");
        actionButtons = {onceButton, continuousButton, snapshot, screenButton, searchButton};
        for (auto *b : actionButtons) {
            b->setProperty("quiet", true);
            b->setProperty("label", b->text());
            b->setFixedHeight(36);
            modes->addWidget(b, 1);
        }
        auto *more = iconButton("more", UiText::tr("More ways to translate"));
        more->setObjectName("moreActions");
        more->setFixedSize(36, 36);
        modes->addWidget(more);
        auto *moreMenu = new QMenu(more);
        moreMenu->setObjectName("moreActionsMenu");
        QList<QPair<QString, QAction *>> modeEntries;
        for (const QString id : {"dictate"}) {
            auto *entry = moreMenu->addAction(Modes::title(id), this, [id] { action(id); });
            entry->setObjectName(QString("moreMode_%1").arg(id));
            modeEntries.append({id, entry});
        }
        moreMenu->addSeparator();
        moreMenu
            ->addAction(UiText::tr("Translate clipboard"), this, [this] { translateClipboard(); })
            ->setObjectName("moreClipboard");
        moreMenu->addAction(UiText::tr("Open image…"), this, [this] { openImage(); });
        connect(moreMenu, &QMenu::aboutToShow, this, [this, modeEntries] {
            // Shortcuts may change in Settings; disabled modes are not offered. Each mode keeps
            // its glyph from the welcome card, drawn in the current theme's ink.
            static const QHash<QString, QString> glyphs{{"dictate", "mic"}};
            for (const auto &[id, entry] : modeEntries) {
                const auto keys = bindingDescription(id.toUtf8().constData());
                entry->setText(Modes::title(id) + (keys.isEmpty() ? QString() : "\t" + keys));
                entry->setIcon(Design::icon(glyphs.value(id)));
                entry->setVisible(Modes::enabled(config, id));
            }
        });
        connect(more, &QPushButton::clicked, this, [more, moreMenu] {
            moreMenu->adjustSize();
            const auto size = moreMenu->sizeHint();
            moreMenu->popup(
                more->mapToGlobal(QPoint(more->width() - size.width(), -size.height() - 6)));
        });
        syncListenState();
        // The controller decides and reports the new state (see syncListenState).
        for (auto *listener : {onceButton, continuousButton})
            connect(listener, &QPushButton::clicked, this, [this, listener] {
                syncListenState();
                action(listener == onceButton ? "once" : "continuous");
            });
        connect(snapshot, &QPushButton::clicked, this, [] { action("snapshot"); });
        connect(screenButton, &QPushButton::clicked, this, [] { action("screen_translate"); });
        connect(searchButton, &QPushButton::clicked, this, [] { action("visual_search"); });
        layout->addWidget(modeSurface);

        updateBanner = button("", "quiet");
        updateBanner->setObjectName("updateBanner");
        updateBanner->setProperty("quiet", true);
        updateBanner->setFixedHeight(28);
        updateBanner->hide();
        connect(updateBanner, &QPushButton::clicked, this, [this] { openUpdateDialog(); });
        auto *updateBannerRow = new QHBoxLayout;
        updateBannerRow->setContentsMargins(0, 0, 0, 0);
        updateBannerRow->addWidget(updateBanner);
        updateBannerRow->addStretch();
        layout->addLayout(updateBannerRow);

        status = label(readyHint(), "status");
        status->setAlignment(Qt::AlignCenter);
        status->setWordWrap(true);
        layout->addWidget(status);
        syncUpdateUi();
        listenCountdown = new QTimer(this);
        listenCountdown->setInterval(250);
        connect(listenCountdown, &QTimer::timeout, this, [this] { tickListenCountdown(); });
        syncWindowState();
        auto *shortcut = new QShortcut(translateKeys(), this);
        connect(shortcut, &QShortcut::activated, this, [this] { translate(); });
        auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
        connect(escape, &QShortcut::activated, this, [this] { escapePressed(); });
        connect(targetLanguage, &QComboBox::activated, this,
                [this](int) { rememberTarget(languageValue(targetLanguage)); });
        for (auto *language : {sourceLanguage, targetLanguage}) {
            // A changed language translates the current text again, once.
            connect(language, &QComboBox::activated, this, [this](int) {
                if (!sourceText->toPlainText().trimmed().isEmpty())
                    translate(true);
            });
            connect(language->lineEdit(), &QLineEdit::editingFinished, this, [this] {
                if (!sourceText->toPlainText().trimmed().isEmpty())
                    translate(true);
            });
        }
        connect(qApp, &QGuiApplication::applicationStateChanged, this,
                [this](Qt::ApplicationState) { syncSelectionFocus(); });
        connect(qApp, &QGuiApplication::focusWindowChanged, this,
                [this](QWindow *) { syncSelectionFocus(); });
        qApp->installEventFilter(this);
        connect(&accessibleSelection, &AccessibilitySelection::selected, this,
                [](const QString &text, quint64 generation) {
                    send({{"type", "selection"},
                          {"text", text},
                          {"generation", static_cast<qint64>(generation)}});
                });
        connect(&accessibleSelection, &AccessibilitySelection::availability, this,
                [](bool available, const QString &detail, quint64 generation) {
                    if (!available)
                        send({{"type", "selection_unavailable"},
                              {"text", detail},
                              {"generation", static_cast<qint64>(generation)}});
                });
        connect(&gnomeDesktop, &GnomeDesktop::availabilityChanged, this,
                [this](bool) { registerShortcuts(); });
        if (QGuiApplication::platformName() != "wayland") {
            connect(QApplication::clipboard(), &QClipboard::selectionChanged, this, [] {
                if (QApplication::activeWindow() == nullptr)
                    send({{"type", "selection"},
                          {"text", QApplication::clipboard()->text(QClipboard::Selection)}});
            });
            connect(QApplication::clipboard(), &QClipboard::dataChanged, this, [this] {
                if (config["watch_clipboard"].toBool() && QApplication::activeWindow() == nullptr &&
                    !clipboardChangeIsOurs())
                    send({{"type", "selection"}, {"text", QApplication::clipboard()->text()}});
            });
        }
        const QIcon icon(":/design/app-icon.svg");
        QApplication::setWindowIcon(icon);
        setWindowIcon(icon);
        QIcon trayIcon = icon;
#ifdef Q_OS_MACOS
        trayIcon = QIcon(":/design/tray-icon.svg");
        trayIcon.setIsMask(true);
#endif
        tray = new QSystemTrayIcon(trayIcon, this);
        tray->setToolTip(UiText::tr("Ranslator — ready"));
        auto *menu = new QMenu(this);
        menu->addAction(UiText::tr("Open translator"), this, [this] { showCard(); });
        menu->addAction(Design::icon("history"), UiText::tr("History"), this,
                        [this] {
                            showCard();
                            const auto *panel = History::panel(this);
                            if (!panel || !panel->isVisible())
                                History::toggle(this);
                        })
            ->setObjectName("trayHistory");
        menu->addSeparator();
        // The capture modes first, then the selection tools; each shows its current shortcut
        // (Settings may change it) and turned-off modes are not offered.
        const auto trayEntry = [this, menu](const QString &id, const QString &title,
                                            const QString &glyph) {
            auto *entry = menu->addAction(title, this, [id] { action(id); });
            entry->setObjectName(QString("trayMode_%1").arg(id));
            connect(menu, &QMenu::aboutToShow, entry, [this, entry, id, title, glyph] {
                const auto keys = bindingDescription(id.toUtf8().constData());
                entry->setText(title + (keys.isEmpty() ? QString() : "\t" + keys));
                entry->setIcon(Design::icon(glyph));
                if (id == "screen_translate" || id == "visual_search" || id == "scan_qr" ||
                    id == "dictate")
                    entry->setVisible(Modes::enabled(config, id));
            });
            return entry;
        };
        trayEntry("snapshot", UiText::tr("Snapshot"), "snapshot");
        trayEntry("screen_translate", Modes::title("screen_translate"), "screen");
        trayEntry("visual_search", Modes::title("visual_search"), "search-area");
        // Search area results that stepped aside when one of them went to the browser.
        auto *resumeSearch = menu->addAction(UiText::tr("Back to search results"), this,
                                             [] { VisualSearch::resume(); });
        resumeSearch->setObjectName("trayResumeSearch");
        connect(menu, &QMenu::aboutToShow, resumeSearch, [resumeSearch] {
            resumeSearch->setIcon(Design::icon("search-area"));
            resumeSearch->setVisible(VisualSearch::resumable());
        });
        resumeSearch->setVisible(false);
        trayEntry("scan_qr", Modes::title("scan_qr"), "qr");
        trayEntry("dictate", Modes::title("dictate"), "mic");
        trayEntry("look_up_word", Modes::title("look_up_word"), "speak");
        menu->addSeparator();
        onceAction = trayEntry("once", onceTitle(), "select");
        onceAction->setCheckable(true);
        autoTranslateAction = trayEntry("continuous", UiText::tr("Auto translate"), "loop");
        autoTranslateAction->setObjectName("trayAutoTranslate");
        autoTranslateAction->setCheckable(true);
        menu->addAction(UiText::tr("Translate clipboard"), this, [this] { translateClipboard(); })
            ->setObjectName("trayClipboard");
        menu->addAction(UiText::tr("Open image…"), this, [this] { openImage(); });
        menu->addSeparator();
        autostartAction = menu->addAction(UiText::tr("Start at login"));
        autostartAction->setObjectName("autostartAction");
        autostartAction->setCheckable(true);
        connect(autostartAction, &QAction::triggered, this,
                [this](bool enabled) { changeAutostart(enabled); });
        connect(menu, &QMenu::aboutToShow, autostart, &Autostart::refresh);
        connect(autostart, &Autostart::changed, this, [this] { syncAutostart(); });
        connect(autostart, &Autostart::failed, this, [this](const QString &error) {
            autostartError = error;
            syncAutostart();
            setStatus(error);
            if (!smokeMode)
                tray->showMessage(UiText::tr("Start at login"), error, QSystemTrayIcon::Warning,
                                  10000);
        });
        connect(qApp, &QGuiApplication::applicationStateChanged, this,
                [this](Qt::ApplicationState state) {
                    if (state == Qt::ApplicationActive)
                        autostart->refresh();
                });
        syncAutostart();
        menu->addAction(UiText::tr("Settings"), this, [this] { openSettings(); });
        menu->addAction(UiText::tr("Quit"), this, [] {
            send({{"type", "quit"}});
            quitApplication();
        });
        tray->setContextMenu(menu);
        // Clicking a recent "Snapshot failed" notification tries the same capture again.
        connect(tray, &QSystemTrayIcon::messageClicked, this, [this] {
            if (captureErrorShown.isValid() && captureErrorShown.elapsed() < 15000) {
                captureErrorShown.invalidate();
                capture(retryPurpose);
            }
        });
        connect(tray, &QSystemTrayIcon::activated, this,
                [this](QSystemTrayIcon::ActivationReason reason) { trayActivated(reason); });
        if (!smokeMode)
            tray->show();
        quick = new QuickPopup(
            this, [this] { showCard(); },
            [this](QString source, QString target) {
                if (target != languageValue(targetLanguage))
                    rememberTarget(target);
                setLanguage(sourceLanguage, source);
                setLanguage(targetLanguage, target);
                syncTargetChips();
                if (quick->awaitsWord())
                    return;
                quick->busy();
                translate();
            },
            [this] {
                quickSession = false;
                quickPending = false;
                ++quickPlacementGeneration;
                // Dismissing stops the translation: no result is on its way any more.
                resultPending = false;
                send({{"type", "dismiss_popup"}});
            });
        quick->retryRequested = [this] { retryTranslation(); };
        quick->lookupRequested = [this](QString word) {
            setSourceText(word);
            translate(false, "lookup");
        };
        quick->lookupChanged = [this] {
            // The answer for the word before would replace the one being typed.
            translationRequest.clear();
            resultPending = false;
            send({{"type", "dismiss_popup"}});
        };
        quick->changeProvider = [this] {
            quickSession = false;
            resultPending = false;
            send({{"type", "dismiss_popup"}});
            openProviderSettings();
        };
        sourceText->setFocus();
        Modes::Host modeHost;
        modeHost.window = this;
        modeHost.config = [this] { return config; };
        modeHost.send = [](QJsonObject message) { send(std::move(message)); };
        modeHost.status = [this](QString text) {
            setStatus(text);
            // A translator hidden for a capture mode returns and shows it in its status line.
            if (!isVisible() && !translatorReturns() && tray && !smokeMode)
                tray->showMessage(QStringLiteral("Ranslator"), text, QSystemTrayIcon::Information,
                                  5000);
        };
        modeHost.capture = [this](QString purpose) { capture(purpose); };
        modeHost.snapshot = [this](QImage image, QScreen *output, QRect selection) {
            openSnapshot(std::move(image), output, selection);
        };
        modeReturnTimer = new QTimer(this);
        modeReturnTimer->setSingleShot(true);
        modeReturnTimer->setInterval(0);
        connect(modeReturnTimer, &QTimer::timeout, this, [this] { returnAfterMode(); });
        modeHost.ended = [this] { scheduleModeReturn(); };
        modeHost.translateText = [this](QString text) {
            showCard();
            setSourceText(text);
            translate();
        };
        modeHost.translateDictated = [this](QString text) {
            showCard();
            setSourceText(text);
            translate(false, "dictate");
        };
        // A dictation from another app, shown as a selection would be: in the compact popup.
        modeHost.translateInPopup = [this](QString text, QString source) {
            const bool popup =
                presentSelection(text, "dictate-" + QUuid::createUuid().toString(QUuid::Id128),
                                 source, rememberedTarget(), true);
            send(lastRequest);
            return popup;
        };
        modeHost.sourceLanguage = [this] { return languageValue(sourceLanguage); };
        // Reopens a history entry as it was: same text and languages, no new request.
        modeHost.showTranslation = [this](QJsonObject entry) {
            showCard();
            if (typingTimer)
                typingTimer->stop();
            setSourceText(entry["source_text"].toString());
            setLanguage(sourceLanguage, entry["requested_source"].toString("auto"));
            setLanguage(targetLanguage, entry["requested_target"].toString("auto"));
            lastRequestKey = requestKey();
            translationRequest = QUuid::createUuid().toString(QUuid::Id128);
            entry["type"] = "translation";
            entry["request_id"] = translationRequest;
            receive(entry);
        };
        modeHost.temporaryDirectory = [this] {
            ensureShots(); // Dictation and modes write here without a new screenshot.
            return shots.path();
        };
        modeHost.openSettings = [this] { openSettings(); };
        modeHost.rememberOption = [this](QString mode, QString key, QJsonValue value) {
            rememberModeOption(mode, key, value);
        };
        Modes::setHost(std::move(modeHost));
        registerShortcuts();
    }
    ~Window() override {
        // Modes must never call back into a destroyed window (tests create several windows).
        if (Modes::host().window == this)
            Modes::setHost({});
        // Neither may the application or a language field that loses focus as the window
        // hides while its base classes are destroyed.
        qApp->removeEventFilter(this);
        disconnect(qApp, nullptr, this, nullptr);
        for (auto *language : {sourceLanguage, targetLanguage})
            if (language && language->lineEdit())
                disconnect(language->lineEdit(), nullptr, this, nullptr);
    }
    void launch(const QJsonObject &command) {
        // Restart now: the new process reports that it runs.
        if (command["_restarted"].toBool()) {
            restarted();
            return;
        }
        // The launcher's activation token lets the requested window take focus on Wayland.
        Activation::adopt(command);
        const auto image = command["_image"].toString();
        if (!image.isEmpty())
            loadImage(image);
        else if (command["_settings"].toBool())
            openSettings();
        else if (command["_quit"].toBool()) {
            send({{"type", "quit"}});
            quitApplication();
        } else if (!command["_action"].toString().isEmpty()) {
            const auto word = command["_word"].toString();
            if (auto *recorder = ShortcutRecorder::active())
                recorder->interceptedShortcut();
            else if (!word.isEmpty() && command["_action"].toString() == "look_up_word")
                lookUp(word);
            else
                action(command["_action"].toString());
        } else if (command["_window"].toBool() || !config["popup_mode"].toBool(true))
            showCard();
    }
    static void namedPreviewPage(QWidget *root, const QString &title) {
        for (auto *b : root->findChildren<QPushButton *>())
            if (b->text() == title) {
                b->click();
                return;
            }
    }
    // Stands in for the core while the word row is drawn for a preview: the pictures are the same
    // whatever can speak and listen on this computer.
    static void answerPreview(const char *bytes) {
        auto message = QJsonDocument::fromJson(bytes).object();
        const auto type = message["type"].toString();
        if (type == "pronounce_describe") {
            message["type"] = "pronounce_described";
            message["ipa"] =
                message["text"].toString() == "ubiquitous" ? QString("juːˈbɪkwɪtəs") : QString();
            message["speech"] = true;
        } else if (type == "vocab_find") {
            message["type"] = "vocab_word";
            message["saved"] = false;
        } else if (type == "vocab_translate") {
            message["type"] = "vocab_translation";
            message["translation"] = "allgegenwärtig";
        } else if (type == "dictate_engines") {
            message["active"] = "voxtype";
        } else
            return;
        Modes::receive(message);
    }
    void previewWords(const std::function<void(QWidget *, const QString &)> &save) {
        const auto core = std::exchange(callback, answerPreview);
        Dictation::setRecorderCommand({"pw-record"});
        Modes::receive({{"type", "pronounce_engines"},
                        {"available", true},
                        {"active", "piper"},
                        {"player", "pw-play"},
                        {"transcription", true}});
        const auto appear = [this](const char *appearance) {
            config["appearance"] = appearance;
            Design::configure(config);
        };
        const auto press = [this](const char *name, const QString &text = {}) {
            for (auto *button : quick->findChildren<QAbstractButton *>(name))
                if (text.isEmpty() || button->text() == text) {
                    button->click();
                    return;
                }
        };
        const QJsonObject word{{"text", "allgegenwärtig"}, {"source", "en"}, {"target", "de"}};
        quick->begin(config, {"ubiquitous", "en"});
        quick->display(word);
        save(quick, "quick-word-light");
        appear("dark");
        save(quick, "quick-word-dark");
        appear("light");
        // One word of a sentence, chosen from the words below it.
        quick->begin(config, {"Phones with a good camera are ubiquitous now.", "en"});
        quick->display({{"text", "Handys mit guter Kamera sind heute allgegenwärtig."},
                        {"source", "en"},
                        {"target", "de"}});
        press("wordChoose");
        press("wordChip", "ubiquitous");
        save(quick, "quick-sentence-word-light");
        // Look up a word, before Enter.
        quick->begin(config, {"ubiquitous", "en", true});
        save(quick, "quick-look-up-light");
        appear("dark");
        save(quick, "quick-look-up-dark");
        appear("light");
        quick->hide();
        setLanguage(sourceLanguage, "en");
        setSourceText("ubiquitous");
        translated->setPlainText(word["text"].toString());
        wordRow->translated(word);
        route->setText(routeText("en", "de").toUpper());
        save(this, "translator-word-light");
        Dictation::setRecorderCommand({});
        callback = core;
    }
    void renderDesignPreview(const QString &directory) {
        auto save = [&directory](QWidget *widget, const QString &name) {
            auto image = Design::preview(widget);
            image.save(directory + "/" + name + ".png");
            image.save(directory + "/" + name + ".jpg", "JPG", 88);
        };
        config["preferred_language"] = "en";
        config["fallback_language"] = "zh";
        config["recent_targets"] = QJsonArray{"de"};
        updateLanguageHint();
        setLanguage(sourceLanguage, "zh");
        sourceText->setPlainText("在时间存在之前，在任何事物存在之前，什么都没有。");
        translated->setPlainText(
            "Before there was time, before there was anything, there was nothing");
        copyButton->setEnabled(true);
        setLanguage(targetLanguage, "en");
        updateTargetChips();
        route->setText(routeText("zh", "en").toUpper());
        providerLabel->setText("●  On-device · Ollama");
        status->setText(readyHint());
        sourceText->clearFocus();
        config["appearance"] = "light";
        Design::configure(config);
        save(this, "translator-light");
        continuousButton->setChecked(true);
        save(this, "translator-active-light");
        continuousButton->setChecked(false);
        // A failed request: one sentence in the error colour, Retry and Change provider….
        const auto failure = BackendMessages::translate(QStringLiteral(
            "Google Translate returned no translation. Retry, or choose another provider in "
            "Settings → Translation."));
        translated->clear();
        translated->setPlaceholderText(QString());
        translationError->showMessage(failure);
        route->setText(UiText::tr("COULD NOT TRANSLATE"));
        save(this, "translator-error-light");
        translationError->hide();
        translated->setPlainText(
            "Before there was time, before there was anything, there was nothing");
        route->setText(routeText("zh", "en").toUpper());
        if (auto *picker = qobject_cast<LanguagePicker *>(targetLanguage)) {
            // The searchable language list, filtered as a person types "ger".
            picker->lineEdit()->setText("ger");
            emit picker->lineEdit()->textEdited("ger");
            save(this, "language-picker-light");
            picker->hidePopup();
            setLanguage(targetLanguage, "en");
        }
        // Without compositor blur (or with Reduce transparency) the material is opaque.
        config["reduce_transparency"] = true;
        Design::configure(config);
        save(this, "translator-opaque-light");
        config["appearance"] = "dark";
        Design::configure(config);
        save(this, "translator-opaque-dark");
        // A wide window places the panes side by side.
        resize(1000, 600);
        panes->setDirection(QBoxLayout::LeftToRight);
        save(this, "translator-wide-dark");
        resize(564, 720);
        panes->setDirection(QBoxLayout::TopToBottom);
        config["reduce_transparency"] = false;
        config["appearance"] = "light";
        Design::configure(config);
        config["appearance"] = "dark";
        Design::configure(config);
        save(this, "translator-dark");
        continuousButton->setChecked(true);
        save(this, "translator-active-dark");
        continuousButton->setChecked(false);
        if (auto *picker = qobject_cast<LanguagePicker *>(sourceLanguage)) {
            picker->showPopup();
            save(this, "language-picker-dark");
            picker->hidePopup();
            setLanguage(sourceLanguage, "zh");
        }
        quick->begin(config);
        quick->display(
            {{"text", "Before there was time, before there was anything, there was nothing"},
             {"source", "zh"},
             {"target", "en"}});
        save(quick, "quick-dark");
        quick->hide();
        config["appearance"] = "light";
        Design::configure(config);
        quick->begin(config);
        quick->display(
            {{"text", "Before there was time, before there was anything, there was nothing"},
             {"source", "zh"},
             {"target", "en"}});
        save(quick, "quick-light");
        quick->begin(config);
        quick->error(failure);
        save(quick, "quick-error-light");
        quick->hide();
        previewWords(save);
        // The first-run welcome card. Deleted, not closed: a preview must not mark it as seen.
        showWelcome();
        if (welcome) {
            save(welcome, "welcome-light");
            config["appearance"] = "dark";
            Design::configure(config);
            save(welcome, "welcome-dark");
            config["appearance"] = "light";
            Design::configure(config);
            delete welcome.data();
        }
        Design::glyphSheet().save(directory + "/glyphs.png");
        openSettings();
        QTimer::singleShot(180, this, [this, directory] {
            if (!settings) {
                quitApplication();
                return;
            }
            Design::preview(settings).save(directory + "/settings-light.png");
            Design::preview(settings).save(directory + "/settings-light.jpg", "JPG", 88);
            namedPreviewPage(settings, UiText::tr("Translation"));
            auto *provider = settings->findChild<QComboBox *>("providerSelect");
            provider->setCurrentIndex(provider->findData("ollama"));
            Design::preview(settings).save(directory + "/settings-translation.png");
            Design::preview(settings).save(directory + "/settings-translation.jpg", "JPG", 87);
            namedPreviewPage(settings, UiText::tr("Shortcuts"));
            Design::preview(settings).save(directory + "/settings-shortcuts.png");
            namedPreviewPage(settings, UiText::tr("Text recognition"));
            Design::preview(settings).save(directory + "/settings-text-recognition.png");
            namedPreviewPage(settings, UiText::tr("Words"));
            Design::preview(settings).save(directory + "/settings-words.png");
            // Navigate as a person would, so the sidebar selection matches the page.
            namedPreviewPage(settings, UiText::tr("Languages"));
            config["appearance"] = "dark";
            Design::configure(config);
            Design::preview(settings).save(directory + "/settings-dark.png");
            Design::preview(settings).save(directory + "/settings-dark.jpg", "JPG", 88);
            quitApplication();
        });
    }
    // Opens the compact popup beside the pointer, as soon as the desktop has said where it is.
    void openQuick(const QuickOriginal &original) {
        const auto placement = ++quickPlacementGeneration;
        quickSession = true;
        quickPending = false;
        hide();
        if (gnomeDesktop.available() && !(overlay && overlay->isVisible())) {
            quickPending = true;
            quick->begin(config, original, nullptr, false);
            gnomeDesktop.context([this, placement](QJsonObject context, const QString &) {
                if (!quickSession || !quickPending || placement != quickPlacementGeneration)
                    return;
                quickPending = false;
                const QPoint cursor = context.isEmpty() ? QCursor::pos()
                                                        : QPoint(context["cursor_x"].toInt(),
                                                                 context["cursor_y"].toInt());
                quick->showPrepared(GnomeDesktop::screenForContext(context), cursor);
            });
        } else if ((quick->prepareLayerShell(), Placement::isLayerShell(quick)) &&
                   Placement::pointerQueryAvailable() && !(overlay && overlay->isVisible())) {
            // Plasma Wayland: KWin reports the pointer, so the popup opens beside the
            // selection instead of wherever the compositor would place a new window.
            // Only a layer surface can be placed; an ordinary window is not queried.
            quickPending = true;
            quick->begin(config, original, nullptr, false);
            Placement::queryPointer(
                this, [this, placement](bool found, QPoint pointer, QString output) {
                    if (!quickSession || !quickPending || placement != quickPlacementGeneration)
                        return;
                    quickPending = false;
                    QScreen *screen = found ? QGuiApplication::screenAt(pointer) : nullptr;
                    if (!screen)
                        screen = Capture::screenNamed(output);
                    quick->showPrepared(screen, pointer, found && screen);
                });
        } else
            quick->begin(config, original,
                         overlay && overlay->isVisible() ? overlay->screen() : nullptr);
        quick->setAccessibleDescription(original.text);
    }
    // Shows a selected (or dictated) text and the translation that is on its way: in the open
    // translator, or in the compact popup beside the pointer when the translator is closed and
    // `popup` asks for it. Returns whether the popup shows it.
    bool presentSelection(const QString &text, const QString &requestId, const QString &source,
                          const QString &target, bool popup) {
        translationRequest = requestId;
        resultPending = true;
        ++quickPlacementGeneration;
        quickPending = false;
        setSourceText(text);
        translated->clear();
        translationError->hide();
        copyButton->setEnabled(false);
        setLanguage(sourceLanguage, source);
        setLanguage(targetLanguage, target);
        wordRow->expect(target);
        lastRequest = {{"type", "translate"},
                       {"request_id", translationRequest},
                       {"text", text},
                       {"source", source},
                       {"target", target}};
        // The controller already translates this selection; typing must not repeat it.
        if (typingTimer)
            typingTimer->stop();
        lastRequestKey = requestKey();
        // An open translator shows the selection itself; the compact popup is for when it
        // is closed. One that a capture mode hid for its screenshot counts as open.
        const bool shown = isVisible() && !isMinimized();
        const bool windowOpen = shown || translatorReturns();
        quickSession = popup && !windowOpen;
        if (quickSession) {
            openQuick({text, source});
        } else if (!(shown && listenMode == "continuous")) {
            // Auto translate updates an open translator where it is, without taking the focus
            // from the app being read.
            showCard();
        }
        return quickSession;
    }
    void receive(const QJsonObject &value) {
        const QString type = value["type"].toString();
        if (Modes::receive(value))
            return;
        if (type == "mode") {
            const auto id = value["mode"].toString();
            if (id == "screen_translate" || id == "visual_search")
                captureModeAction(id);
            else
                Modes::action(id);
        } else if (type == "mode_disabled") {
            const auto text = UiText::tr("%1 is turned off. Enable it in Settings → Modes.")
                                  .arg(Modes::title(value["mode"].toString()));
            setStatus(text);
            if (!isVisible() && tray && !smokeMode)
                tray->showMessage(QStringLiteral("Ranslator"), text, QSystemTrayIcon::Information,
                                  5000);
        } else if (type == "snapshot_region") {
            for (auto view : snapshotViews)
                if (view && view->isVisible())
                    view->receiveRegion(value);
        } else if (type == "runtimes") {
            if (onRuntimes)
                onRuntimes(value);
        } else if (type == "models") {
            if (onModels)
                onModels(value);
        } else if (type.startsWith("packs_")) {
            if (onPacks)
                onPacks(value);
            if (type == "packs_list" && onOcrStatus)
                onOcrStatus(value);
        } else if (type == "show_window")
            toggleWindow();
        else if (type == "translate_clipboard")
            translateClipboard();
        else if (type == "look_up_word")
            lookUp();
        else if (type == "capture")
            captureModeAction("snapshot");
        else if (type == "read_selection")
            readSelection();
        else if (type == "selection_missing") {
            const auto shortcut = bindingDescription("translate_selection");
            receive({{"type", "error"},
                     {"text",
                      shortcut.isEmpty()
                          ? UiText::tr("Select some text first, then try again.")
                          : UiText::tr("Select some text first, then press %1.").arg(shortcut)}});
        } else if (type == "busy") {
            working(true);
            setStatus(value["text"].toString());
        } else if (type == "selected") {
            presentSelection(value["text"].toString(), value["request_id"].toString(), "auto",
                             rememberedTarget(), config["popup_mode"].toBool(true));
            closeSnapshots();
        } else if (type == "translation") {
            if (value["request_id"].toString() != translationRequest)
                return;
            working(false);
            resultSettled();
            answer = value;
            answeredText = lastRequestKey.section(QChar(0x1f), 2);
            translatedSource = value["source"].toString();
            translatedTarget = value["target"].toString();
            translated->setFont(Design::textFont(translated->font(), translatedTarget));
            translated->setPlaceholderText(UiText::tr("Your words,\nin another language."));
            translated->setPlainText(value["text"].toString());
            translationError->hide();
            // A selection already in the remembered target language was translated into the
            // automatic target instead. Show that choice, so an edit or a new source language
            // does not ask for the remembered language again.
            if ((translationRequest.startsWith("selection-") ||
                 translationRequest.startsWith("lookup-")) &&
                otherLanguage(lastRequest["target"].toString(), translatedTarget)) {
                setLanguage(targetLanguage, "auto");
                lastRequest["target"] = "auto";
                // Of the text that was sent: one that was changed since is still to be translated.
                lastRequestKey = requestKey(answeredText);
                if (quick)
                    quick->useAutomaticTarget();
            }
            if (quickSession && (quick->isVisible() || quickPending))
                quick->display(value);
            tellWordRow();
            copyButton->setEnabled(true);
            route->setText(
                routeText(value["source"].toString(), value["target"].toString()).toUpper());
            if (languageValue(targetLanguage) == "auto") {
                // The automatic target names the language it chose this time.
                const QSignalBlocker blocker(targetLanguage);
                targetLanguage->setItemText(0, Languages::automaticTarget(translatedTarget));
            }
            // Automatic mode may answer with a fallback; name the provider that produced it.
            const auto answered = value["provider"].toString();
            if (!answered.isEmpty() && !providerLabel->text().startsWith(answered))
                providerLabel->setText(answered);
            // "Google Translate is limiting requests from this network — used Yandex …"
            const auto notice = value["notice"].toString();
            setStatus(notice.isEmpty()
                          ? UiText::tr("Ready · Change the target language to translate again.")
                          : notice);
        } else if (type == "error") {
            if (value.contains("request_id") &&
                value["request_id"].toString() != translationRequest)
                return;
            working(false);
            setStatus(value["text"].toString());
            const bool translationFailed =
                value.contains("request_id") && !value["request_id"].toString().isEmpty();
            if (translationFailed) {
                resultSettled();
                // Show the failure where the translation would be, not only in the status line.
                translated->clear();
                translated->setPlaceholderText(QString());
                translationError->showMessage(value["text"].toString());
                route->setText(UiText::tr("COULD NOT TRANSLATE"));
                copyButton->setEnabled(false);
                lastRequestKey.clear();
            }
            // Requests typed in the translator have no "selection-" origin; their failures
            // stay in it rather than in a quick popup over it.
            const bool fromWindow =
                translationFailed && !value["request_id"].toString().startsWith("selection-");
            if (overlay && overlay->isVisible())
                overlay->showError(value["text"].toString());
            else if (quickSession && (quick->isVisible() || quickPending))
                quick->error(value["text"].toString(), translationFailed);
            else if (isVisible() && !isMinimized()) {
                // Shown in the error row or the status line of the open translator.
            } else if (config["popup_mode"].toBool(true) && !fromWindow) {
                quickSession = true;
                quick->begin(config, translationFailed ? QuickOriginal{sourceText->toPlainText()}
                                                       : QuickOriginal{});
                quick->error(value["text"].toString(), translationFailed);
            } else
                showCard();
        } else if (type == "cancelled") {
            // Leaving Snapshot also cancels, often after its text was read: the status names
            // only work that was stopped, and otherwise no longer says "Working…".
            const bool stopped = !progress->isHidden() || resultPending || quickPending;
            ++quickPlacementGeneration;
            quickPending = false;
            cancelCapture();
            closeSnapshots();
            working(false);
            resultSettled();
            if (stopped)
                setStatus(UiText::tr("Stopped. Your text stays here."));
            else
                showListenStatus();
        } else if (type == "provider")
            providerLabel->setText(value["text"].toString());
        else if (type == "listening") {
            QString mode = value["mode"].toString();
            listenDeadline = mode == "once" && value.contains("expires_in_ms")
                                 ? QDeadlineTimer(value["expires_in_ms"].toInteger())
                                 : QDeadlineTimer(QDeadlineTimer::Forever);
            nativeSelectionGeneration = value["generation"].toVariant().toULongLong();
            nativeSelectionArmed = mode != "off" && value["accessibility"].toBool();
            const auto generation = nativeSelectionGeneration;
            if (nativeSelectionArmed && gnomeDesktop.available() && !Capture::x11Available()) {
                accessibleSelection.setArmed(false, generation);
                gnomeDesktop.armSelection(
                    true, config["watch_clipboard"].toBool(),
                    [generation](const QString &text) {
                        send({{"type", "selection"},
                              {"text", text},
                              {"generation", static_cast<qint64>(generation)}});
                    },
                    [this, generation](const QString &error) {
                        if (nativeSelectionArmed && nativeSelectionGeneration == generation) {
                            setStatus(
                                UiText::tr("%1 Trying application accessibility.").arg(error));
                            accessibleSelection.setArmed(true, generation);
                        }
                    });
            } else {
                gnomeDesktop.armSelection(false, false, {});
                accessibleSelection.setArmed(nativeSelectionArmed, generation);
            }
            // Listening starts with the translator where it is; only an earlier popup goes.
            if (std::exchange(listenMode, mode) == "off" && mode != "off") {
                ++quickPlacementGeneration;
                quickPending = false;
                if (quick)
                    quick->hide();
                quickSession = false;
            }
            syncListenState();
            syncSelectionFocus();
            stopButton->setEnabled(mode != "off" || progress->isVisible());
            tray->setToolTip(UiText::tr("Ranslator — %1")
                                 .arg(mode == "once" ? UiText::tr("Waiting for a selection…")
                                      : mode == "continuous" ? UiText::tr("Auto translate is on")
                                                             : UiText::tr("Ready")));
            showListenStatus();
            if (listenDeadline.isForever())
                listenCountdown->stop();
            else
                listenCountdown->start();
        } else if (type == "listen_expired") {
            // Said once, then the status line goes back to what it shows when nothing runs.
            setStatus(UiText::tr("Stopped waiting: no text was selected within %n s. Press the "
                                 "shortcut again to translate the next selection.",
                                 nullptr, value["seconds"].toInt()));
        } else if (type == "ocr") {
            Timing::mark("snapshot words received");
            working(false);
            const auto path = value["path"].toString();
            for (const auto &target : ocrTargets.take(path)) {
                if (!target.view)
                    continue;
                QJsonArray words;
                for (const auto &entry : value["words"].toArray()) {
                    auto word = entry.toObject();
                    const QRect box(word["x"].toInt(), word["y"].toInt(), word["width"].toInt(),
                                    word["height"].toInt());
                    if (!target.crop.isEmpty()) {
                        if (!target.crop.contains(box.center()))
                            continue;
                        word["x"] = box.x() - target.crop.x();
                        word["y"] = box.y() - target.crop.y();
                    }
                    words.append(word);
                }
                target.view->setWords(words, target.offset);
            }
            QFile::remove(path);
        } else if (type == "update_status") {
            // ranslator --update-preview: the window for the latest release, leaving the
            // update state (tray, banner, Settings) as it is.
            if (value["preview"].toBool())
                showUpdateDialog(value, true);
            else {
                updateInfo = value;
                syncUpdateUi();
            }
        } else if (type == "network_test_result") {
            if (onNetworkTest)
                onNetworkTest(value);
        } else if (type == "config_saved") {
            config = value["config"].toObject();
            Design::configure(config);
            applyQtProxy(config);
            if (settingsError) {
                settingsError->setStyleSheet("color: #4f8c73;");
                settingsError->setText(UiText::tr("Saved. You can keep changing settings."));
            }
            registerShortcuts();
            syncActionTips();
            fitActionBar();
            updateLanguageHint();
            updateTargetChips();
            updateSourceChrome();
            setStatus(UiText::tr("Settings saved."));
            working(false);
            if (settings && settingsSaved)
                settingsSaved();
            syncUpdateUi();
            if (std::exchange(restartAfterSave, false))
                restart();
        } else if (type == "config_plaintext_prompt") {
            if (settings && settingsPlaintextPrompt)
                settingsPlaintextPrompt(value["text"].toString());
        } else if (type == "config_error") {
            closeSettingsAfterSave = false;
            restartAfterSave = false;
            if (settingsError)
                settingsError->setText(value["text"].toString());
        } else if (type == "capability") {
            status->setToolTip(value["text"].toString());
        }
    }
};

static Window *window = nullptr;
extern "C" void ranslator_ui_emit(const char *raw) {
    if (!qApp)
        return;
    QByteArray data(raw);
    QMetaObject::invokeMethod(
        qApp,
        [data] {
            if (window)
                window->receive(BackendMessages::translate(QJsonDocument::fromJson(data).object()));
        },
        Qt::QueuedConnection);
}
// The single-instance lock and socket ("lock" or "socket") belong to one graphical session. On
// Linux they live in the session's runtime directory ($XDG_RUNTIME_DIR) and name the display, so
// a second session of the same user, or an isolated test session, runs its own instance instead
// of sending commands to another display. Elsewhere, and without a runtime directory, the
// per-user temporary directory is used.
static QString instancePath(const QString &kind) {
    QString directory, name = "ranslator";
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    if (!qEnvironmentVariableIsEmpty("XDG_RUNTIME_DIR"))
        directory = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    auto display = qEnvironmentVariable("WAYLAND_DISPLAY");
    if (display.isEmpty())
        display = qEnvironmentVariable("DISPLAY");
    // WAYLAND_DISPLAY may be an absolute socket path; keep socket paths short and plain.
    display.replace(QRegularExpression("[^A-Za-z0-9._-]"), "_");
    if (display.size() > 24)
        display =
            QCryptographicHash::hash(display.toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    if (!display.isEmpty())
        name += "-" + display;
#endif
    if (directory.isEmpty()) {
        directory = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
        name += "-" + qEnvironmentVariable("USER");
    }
    return QDir(directory).filePath(name + "." + kind);
}
// Sends one command line to the running instance. It may be busy for a moment (for example
// while starting), so a few attempts are made.
static bool sendToInstance(const QString &instanceSocket, const QJsonObject &request) {
    const auto line = QJsonDocument(request).toJson(QJsonDocument::Compact) + "\n";
    for (int attempt = 0; attempt < 3; ++attempt) {
        QLocalSocket socket;
        socket.connectToServer(instanceSocket);
        if (socket.waitForConnected(1000)) {
            socket.write(line);
            if (socket.bytesToWrite() == 0 || socket.waitForBytesWritten(1000)) {
                socket.waitForDisconnected(2000);
                return true;
            }
        }
        QThread::msleep(250);
    }
    return false;
}
extern "C" int ranslator_ui_run(const char *settings, Callback cb, bool background,
                                const char *smokePath) {
    // QApplication remains alive until process exit, so queued Rust worker messages never target a
    // destroyed app.
    static int argc = 1;
    static char name[] = "ranslator";
    static char *argv[] = {name, nullptr};
    // Read before QApplication: the xcb plugin clears DESKTOP_STARTUP_ID while starting.
    const auto launchContext = Activation::launchContext();
#ifdef Q_OS_MACOS
    QCoreApplication::setAttribute(Qt::AA_MacDontSwapCtrlAndMeta);
#endif
    Placement::prepareApplication();
    qputenv("QT_LINUX_ACCESSIBILITY_ALWAYS_ON", "1");
    auto *app = new QApplication(argc, argv);
    callback = cb;
    app->setApplicationName("ranslator");
    app->setOrganizationName("Ranslator");
    app->setDesktopFileName("io.github.ranslator.Ranslator");
    app->setQuitOnLastWindowClosed(false);
    // Settings → Languages → Interface language; the environment variable still wins.
    auto startup = QJsonDocument::fromJson(settings).object();
    // Startup details from the Rust core, not settings: the command-line options, and the
    // process this one replaces after Restart now.
    for (const auto &argument : startup.take("_arguments").toArray())
        startupArguments << argument.toString();
    const auto replaces = startup.take("_restart_after").toInteger();
    const auto uiLanguage = startup["ui_language"].toString("system");
    interfaceLanguageFromEnvironment = !qEnvironmentVariableIsEmpty("RANSLATOR_UI_LANGUAGE");
    interfaceLanguageFromSettings = !interfaceLanguageFromEnvironment && uiLanguage != "system";
    if (interfaceLanguageFromSettings)
        qputenv("RANSLATOR_UI_LANGUAGE", uiLanguage.toUtf8());
    I18n::install(*app);
    bool smoke = QString::fromUtf8(smokePath).size() > 0;
    QLockFile lock(instancePath("lock"));
    const auto instanceSocket = instancePath("socket");
    QLocalServer server;
    if (!smoke) {
        // Started by Restart now: the instance being replaced quits once told that this one
        // runs. Its lock is taken only after that process has exited (see restartVariable).
        if (replaces > 0) {
            sendToInstance(instanceSocket, {{"_restarted", true}});
            QElapsedTimer waited;
            waited.start();
            while (!processExited(replaces) && waited.elapsed() < restartExitTimeout)
                QThread::msleep(50);
        }
        if (!lock.tryLock(0)) {
            QJsonObject request{
                {"_image", startup["_image"]},       {"_action", startup["_action"]},
                {"_word", startup["_word"]},         {"_quit", startup["_quit"]},
                {"_settings", startup["_settings"]}, {"_window", startup["_window"]}};
            // Forward this launch's activation token so the running instance may take focus.
            for (auto it = launchContext.begin(); it != launchContext.end(); ++it)
                request.insert(it.key(), it.value());
            if (sendToInstance(instanceSocket, request))
                return 0;
            fprintf(stderr, "Ranslator is already running but did not answer. Quit it from the "
                            "tray (or end the process) and start it again.\n");
            return 1;
        }
        QLocalServer::removeServer(instanceSocket);
        server.setSocketOptions(QLocalServer::UserAccessOption);
        server.listen(instanceSocket);
    }
#ifdef Q_OS_UNIX
    if (!smoke)
        quitOnSignals();
#endif
    Design::initialize();
    Design::configure(startup);
    applyQtProxy(startup);
    SearchPanel::proxyCredentials = [](QString &user, QString &password) -> bool {
        if (!rustProxyCredentials)
            return false;
        char u[512] = {};
        char p[512] = {};
        const bool ok = rustProxyCredentials(u, sizeof u, p, sizeof p);
        if (ok) {
            user = QString::fromUtf8(u);
            password = QString::fromUtf8(p);
        }
        volatile char *vp = p;
        for (size_t i = 0; i < sizeof p; ++i)
            vp[i] = 0;
        return ok;
    };
    window = new Window(startup, smoke);
    QObject::connect(&server, &QLocalServer::newConnection, window, [&server] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QLocalSocket::readyRead, window, [socket] {
                if (socket->canReadLine()) {
                    const auto data = socket->readLine(65536);
                    window->launch(QJsonDocument::fromJson(data).object());
                    socket->disconnectFromServer();
                }
            });
            QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
    if (smoke ||
        (!background && !QJsonDocument::fromJson(settings).object()["popup_mode"].toBool(true)) ||
        !QSystemTrayIcon::isSystemTrayAvailable())
        window->show();
    if (smoke) {
        QString output = QString::fromUtf8(smokePath);
        const auto preview =
            QJsonDocument::fromJson(settings).object()["_design_preview"].toString();
        QTimer::singleShot(300, window, [output, preview] {
            if (!preview.isEmpty())
                window->renderDesignPreview(preview);
            else {
                window->grab().save(output);
                const auto report =
                    QJsonDocument(
                        QJsonObject{
                            {"platform", QGuiApplication::platformName()},
                            {"desktop_blur_available", window->property("desktopBlur").toBool()},
                            {"accent_color", Design::theme().accent.name()},
                            {"font_family", qApp->font().family()},
                            {"reduced_motion", Design::theme().reducedMotion},
                            {"reduced_transparency", Design::theme().reducedTransparency},
                            {"high_contrast", Design::theme().highContrast},
                            {"translucent_window",
                             window->testAttribute(Qt::WA_TranslucentBackground)}})
                        .toJson(QJsonDocument::Compact);
                fprintf(stdout, "%s\n", report.constData());
                quitApplication();
            }
        });
    } else {
        for (auto it = launchContext.begin(); it != launchContext.end(); ++it)
            startup.insert(it.key(), it.value());
        QTimer::singleShot(0, window, [startup, background] {
            Timing::wallClock("startup ready");
            send({{"type", "ready"}});
            if (startup.contains("_image") || startup.contains("_quit") ||
                startup.contains("_settings") || startup.contains("_window") ||
                startup.contains("_action"))
                window->launch(startup);
            // First launch from a menu or terminal: explain the shortcuts. A login start or a
            // shortcut command waits until the translator is opened for the first time.
            if (window && window->welcomeDue() && !background && !startup.contains("_action") &&
                !startup.contains("_quit") && !startup.contains("_image"))
                window->showWelcome();
        });
    }
    int result = app->exec();
    auto *finished = window;
    window = nullptr;
    delete finished;
    return result;
}
