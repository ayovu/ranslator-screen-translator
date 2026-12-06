#include "file_chooser.hpp"
#include "design.hpp"
#include "portal.hpp"
#include <QAbstractItemView>
#include <QApplication>
#include <QCompleter>
#include <QDebug>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QLineEdit>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QWindow>
#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#if defined(Q_OS_LINUX) && defined(HAVE_KWINDOWSYSTEM)
#include <KWaylandExtras>
#include <KWindowSystem>
#include <kwindowsystem_version.h>
#endif

namespace FileChooser {
std::function<void(QWidget *, const Request &, Done)> present;

namespace {
QStringList nameFilters(const Request &request) {
    QStringList filters;
    for (const auto &filter : request.filters)
        if (!filter.name.isEmpty() && !filter.patterns.isEmpty())
            filters.append(QString("%1 (%2)").arg(filter.name, filter.patterns.join(' ')));
    return filters;
}
// A folder that was never created (no Pictures folder, no models yet) starts the dialog in the
// nearest folder that exists.
QString existingFolder(const QString &folder) {
    if (folder.isEmpty())
        return folder;
    auto path = QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
    while (!QFileInfo(path).isDir()) {
        const auto parent = QFileInfo(path).path();
        if (parent == path)
            return {};
        path = parent;
    }
    return path;
}

// The dialog shown for one parent. Deleting the session (with its parent, or for a newer request
// from that parent) closes the dialog without an answer; finish() answers once.
class Session final : public QObject {
  public:
    Session(QObject *owner, Done done) : QObject(owner), done(std::move(done)) {
        setObjectName("fileChooserSession");
    }
    ~Session() override {
        if (auto closeDialog = std::exchange(close, nullptr))
            closeDialog();
        release();
    }
    void finish(const QString &path) {
        // No longer the parent's open dialog: a request made from the answer keeps this one.
        setObjectName({});
        close = nullptr;
        release();
        auto answer = std::exchange(done, nullptr);
        deleteLater();
        if (answer)
            answer(path);
    }
    // Releases what the dialog needed (the exported parent window, blocked clicks).
    void release() {
        for (const auto &undo : std::exchange(cleanups, {}))
            undo();
    }
    // Closes the dialog that is open (the portal request or the in-process dialog).
    std::function<void()> close;
    QList<std::function<void()>> cleanups;

  private:
    Done done;
};

void showFallback(QWidget *parent, Session *session, const Request &request) {
    auto *dialog = fallbackDialog(parent, request);
    QPointer<Session> guard(session);
    const auto finished =
        QObject::connect(dialog, &QDialog::finished, session, [guard, dialog](int result) {
            const auto path =
                result == QDialog::Accepted ? dialog->selectedFiles().value(0) : QString();
            if (guard)
                guard->finish(path);
        });
    session->close = [dialog = QPointer<QFileDialog>(dialog), finished] {
        QObject::disconnect(finished);
        if (dialog) {
            dialog->hide();
            dialog->deleteLater();
        }
    };
    dialog->open();
}

#ifdef Q_OS_LINUX
Portal &portal() {
    // Its own instance: rebinding shortcuts cancels the main window's portal requests.
    static QPointer<Portal> instance;
    if (!instance)
        instance = new Portal(qApp);
    return *instance;
}

// Keeps clicks from reaching `window` while a dialog of another process belongs to it, as an
// in-process modal dialog would. Keys still do, so Esc closes an overlay and with it the dialog.
class PointerBlock final : public QObject {
  public:
    PointerBlock(QWidget *window, QObject *owner) : QObject(owner), blocked(window) {
        qApp->installEventFilter(this);
    }

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        switch (event->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseButtonDblClick:
        case QEvent::Wheel:
        case QEvent::ContextMenu:
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd:
        case QEvent::TabletPress:
        case QEvent::TabletRelease: {
            auto *widget = qobject_cast<QWidget *>(watched);
            return widget && blocked && widget->window() == blocked;
        }
        default:
            return false;
        }
    }

  private:
    QPointer<QWidget> blocked;
};

// Calls `ready` once with the portal identifier of `parent`'s window ("wayland:…" exported with
// xdg-foreign, "x11:…"), or an empty string when it has none. The session revokes an export.
void identifyWindow(QWidget *parent, Session *session, std::function<void(QString)> ready) {
    auto *window =
        parent && parent->window()->isVisible() ? parent->window()->windowHandle() : nullptr;
    const auto platform = QGuiApplication::platformName();
    if (window && platform == "xcb")
        return ready(QString("x11:%1").arg(window->winId(), 0, 16));
#ifdef HAVE_KWINDOWSYSTEM
    if (window && platform.startsWith("wayland") && KWindowSystem::isPlatformWayland()) {
        auto once = std::make_shared<std::function<void(QString)>>(std::move(ready));
        auto answer = [once](const QString &handle) {
            if (auto callback = std::exchange(*once, nullptr))
                callback(handle.isEmpty() ? QString() : "wayland:" + handle);
        };
        QPointer<QWindow> exported(window);
        session->cleanups.append([exported] {
            if (!exported)
                return;
#if KWINDOWSYSTEM_VERSION >= QT_VERSION_CHECK(6, 28, 0)
            KWaylandExtras::unexportToplevel(exported);
#else
            KWaylandExtras::unexportWindow(exported);
#endif
        });
#if KWINDOWSYSTEM_VERSION >= QT_VERSION_CHECK(6, 28, 0)
        KWaylandExtras::exportToplevel(window).then(session, answer);
#else
        QObject::connect(KWaylandExtras::self(), &KWaylandExtras::windowExported, session,
                         [exported, answer](QWindow *from, const QString &handle) {
                             if (from == exported)
                                 answer(handle);
                         });
        KWaylandExtras::exportWindow(window);
#endif
        // A compositor answers within a frame; never keep the dialog waiting for one that
        // does not.
        QTimer::singleShot(1000, session, [answer] { answer({}); });
        return;
    }
#else
    Q_UNUSED(session)
#endif
    ready({});
}

void showPortal(QWidget *parent, Session *session, const Request &request) {
    QPointer<Session> guard(session);
    QPointer<QWidget> owner(parent);
    QPointer<PointerBlock> block;
    if (parent)
        block = new PointerBlock(parent->window(), session);
    const auto unblock = [block] { delete block.data(); };
    session->cleanups.append(unblock);
    // Qt's dialog, modal for the parent's window, when the portal cannot show one.
    const auto fallback = [guard, owner, request, unblock] {
        unblock();
        guard->close = nullptr;
        showFallback(owner, guard, request);
    };
    identifyWindow(parent, session, [guard, owner, request, fallback](const QString &handle) {
        if (!guard)
            return;
        // Without a parent the portal's dialog would be lost behind the overlay at the first
        // click on it; Qt's dialog is the overlay's child and stays above it.
        if (!portalCanParent(owner, handle))
            return fallback();
        guard->close = portal().chooseFile(
            handle, request, [guard, fallback](uint code, const QString &result) {
                if (!guard)
                    return;
                if (code == 2) {
                    qWarning().noquote() << "File chooser portal unavailable:" << result;
                    return fallback();
                }
                guard->finish(code == 0 ? result : QString());
            });
    });
}
#endif

QColor mix(const QColor &a, const QColor &b, qreal amount) {
    return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * amount,
                            a.greenF() + (b.greenF() - a.greenF()) * amount,
                            a.blueF() + (b.blueF() - a.blueF()) * amount);
}
double luminance(const QColor &color) {
    const auto linear = [](double v) {
        return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
    };
    return .2126 * linear(color.redF()) + .7152 * linear(color.greenF()) +
           .0722 * linear(color.blueF());
}
double contrast(const QColor &a, const QColor &b) {
    const auto x = luminance(a), y = luminance(b);
    return (std::max(x, y) + .05) / (std::min(x, y) + .05);
}
} // namespace

bool portalCanParent(QWidget *parent, const QString &windowIdentifier) {
    if (!windowIdentifier.isEmpty())
        return true;
    auto *window = parent ? parent->window() : nullptr;
    return !window || !window->isVisible() ||
           (!window->isFullScreen() && !window->windowFlags().testFlag(Qt::WindowStaysOnTopHint));
}

QPalette dialogPalette(bool dark) {
    // The desktop's palette (the platform theme's; design.cpp never replaces it), when it has the
    // interface's brightness and readable text.
    const QPalette desktop = QGuiApplication::palette();
    const auto opaque = [&desktop](QPalette::ColorRole role) {
        return desktop.color(QPalette::Active, role).alpha() == 255;
    };
    const bool desktopDark = desktop.color(QPalette::Window).lightness() < 128;
    if (desktopDark == dark && opaque(QPalette::Window) && opaque(QPalette::Base) &&
        opaque(QPalette::AlternateBase) && opaque(QPalette::Button) &&
        contrast(desktop.color(QPalette::WindowText), desktop.color(QPalette::Window)) >= 4.5 &&
        contrast(desktop.color(QPalette::Text), desktop.color(QPalette::Base)) >= 4.5 &&
        contrast(desktop.color(QPalette::Text), desktop.color(QPalette::AlternateBase)) >= 4.5 &&
        contrast(desktop.color(QPalette::ButtonText), desktop.color(QPalette::Button)) >= 4.5)
        return desktop;
    // Neutral colors of the interface's brightness, close to the common desktop themes.
    const QColor window = dark ? QColor("#202326") : QColor("#eff0f1");
    const QColor base = dark ? QColor("#141618") : QColor("#ffffff");
    const QColor alternate = dark ? QColor("#1c1f22") : QColor("#f5f6f7");
    const QColor button = dark ? QColor("#2b2e33") : QColor("#fcfcfc");
    const QColor text = dark ? QColor("#f0f1f2") : QColor("#232629");
    const QColor disabled = dark ? QColor("#80848a") : QColor("#8a8d91");
    QPalette palette(button, window);
    for (const auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
        const bool off = group == QPalette::Disabled;
        palette.setColor(group, QPalette::Window, window);
        palette.setColor(group, QPalette::Base, base);
        palette.setColor(group, QPalette::AlternateBase, alternate);
        palette.setColor(group, QPalette::Button, button);
        palette.setColor(group, QPalette::WindowText, off ? disabled : text);
        palette.setColor(group, QPalette::Text, off ? disabled : text);
        palette.setColor(group, QPalette::ButtonText, off ? disabled : text);
        palette.setColor(group, QPalette::PlaceholderText, disabled);
        palette.setColor(group, QPalette::Highlight, Design::theme().accent);
        palette.setColor(group, QPalette::HighlightedText, Design::theme().onAccent());
        palette.setColor(group, QPalette::ToolTipBase, base);
        palette.setColor(group, QPalette::ToolTipText, text);
        palette.setColor(group, QPalette::Light, mix(button, Qt::white, dark ? .12 : .6));
        palette.setColor(group, QPalette::Midlight, mix(button, window, .5));
        palette.setColor(group, QPalette::Mid, mix(window, text, .28));
        palette.setColor(group, QPalette::Dark, mix(window, text, .45));
        palette.setColor(group, QPalette::Shadow, Qt::black);
        palette.setColor(group, QPalette::Link, Design::theme().accent);
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        palette.setColor(group, QPalette::Accent, Design::theme().accent);
#endif
    }
    return palette;
}

QString dialogStyleSheet(const QPalette &palette) {
    // Every property the application style sheet sets on these classes is set again here: a
    // dialog's own style sheet wins over the application's, one property at a time.
    const auto color = [&palette](QPalette::ColorRole role,
                                  QPalette::ColorGroup group = QPalette::Active) {
        return palette.color(group, role);
    };
    const QColor window = color(QPalette::Window), text = color(QPalette::Text);
    const QColor border = mix(window, color(QPalette::WindowText), .28);
    const QColor highlight = color(QPalette::Highlight);
    const QColor hover = mix(color(QPalette::Button), highlight, .14);
    const QColor pressed = mix(color(QPalette::Button), highlight, .28);
    const QColor handle = mix(window, color(QPalette::WindowText), .35);
    const QColor disabled = contrast(color(QPalette::Text, QPalette::Disabled), window) > 1.6
                                ? color(QPalette::Text, QPalette::Disabled)
                                : mix(window, text, .5);
    QHash<QString, QString> values{{"window", window.name()},
                                   {"windowText", color(QPalette::WindowText).name()},
                                   {"base", color(QPalette::Base).name()},
                                   {"alternate", color(QPalette::AlternateBase).name()},
                                   {"text", text.name()},
                                   {"button", color(QPalette::Button).name()},
                                   {"buttonText", color(QPalette::ButtonText).name()},
                                   {"highlight", highlight.name()},
                                   {"highlightedText", color(QPalette::HighlightedText).name()},
                                   {"border", border.name()},
                                   {"hover", hover.name()},
                                   {"pressed", pressed.name()},
                                   {"handle", handle.name()},
                                   {"disabled", disabled.name()}};
    QString sheet = R"(
      QWidget { color: @windowText; background: transparent; font-size: 13px;
                selection-background-color: @highlight; selection-color: @highlightedText; }
      QDialog, QMessageBox { background: @window; }
      QLabel { background: transparent; border: none; }
      QStackedWidget, QSplitter, QSplitter::handle { background: transparent; border: none; }
      QAbstractItemView { background: @base; alternate-background-color: @alternate; color: @text;
                          border: 1px solid @border; border-radius: 0; padding: 0; outline: 0;
                          selection-background-color: @highlight; selection-color: @highlightedText; }
      QHeaderView { background: @base; border: none; }
      QHeaderView::section { background: @button; color: @buttonText; border: none;
                             border-right: 1px solid @border; border-bottom: 1px solid @border;
                             padding: 4px 6px; }
      QLineEdit, QComboBox { background: @base; color: @text; border: 1px solid @border;
                             border-radius: 4px; padding: 4px 6px; min-height: 18px;
                             selection-background-color: @highlight; selection-color: @highlightedText; }
      QLineEdit:focus, QComboBox:focus { border: 1px solid @highlight; }
      QComboBox::drop-down { border: none; width: 22px; }
      QComboBox QAbstractItemView { background: @base; color: @text; border: 1px solid @border;
                                    border-radius: 0; padding: 2px; }
      QComboBox QAbstractItemView::item { min-height: 22px; padding: 2px 6px; border-radius: 0;
                                          color: @text; background: @base; }
      QComboBox QAbstractItemView::item:selected { background: @highlight; color: @highlightedText; }
      QPushButton { background: @button; color: @buttonText; border: 1px solid @border;
                    border-radius: 4px; padding: 5px 14px; min-width: 64px; }
      QPushButton:hover { background: @hover; }
      QPushButton:pressed { background: @pressed; }
      QPushButton:default { background: @highlight; color: @highlightedText; border: 1px solid @highlight; }
      QToolButton { background: transparent; color: @buttonText; border: 1px solid transparent;
                    border-radius: 4px; padding: 3px; }
      QToolButton:hover { background: @hover; border: 1px solid @border; }
      QToolButton:pressed, QToolButton:checked { background: @pressed; border: 1px solid @border; }
      QMenu { background: @base; color: @text; border: 1px solid @border; border-radius: 0;
              padding: 4px; }
      QMenu::item { padding: 4px 22px; background: transparent; color: @text; }
      QMenu::item:selected { background: @highlight; color: @highlightedText; }
      QMenu::separator { height: 1px; background: @border; margin: 4px 6px; }
      QScrollBar:vertical { background: transparent; width: 12px; margin: 0; border: none; }
      QScrollBar:horizontal { background: transparent; height: 12px; margin: 0; border: none; }
      QScrollBar::handle:vertical { background: @handle; border-radius: 3px; min-height: 24px;
                                    margin: 2px 3px; }
      QScrollBar::handle:horizontal { background: @handle; border-radius: 3px; min-width: 24px;
                                      margin: 3px 2px; }
      QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; border: none; background: transparent; }
      QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
      QWidget:disabled, QAbstractItemView:disabled, QLineEdit:disabled, QComboBox:disabled,
      QMenu::item:disabled { color: @disabled; }
      QPushButton:disabled, QPushButton:default:disabled { background: @button; color: @disabled;
                                                          border: 1px solid @border; }
    )";
    // Longest names first: "@highlightedText" before "@highlight".
    auto names = values.keys();
    std::sort(names.begin(), names.end(),
              [](const QString &a, const QString &b) { return a.size() > b.size(); });
    for (const auto &name : names)
        sheet.replace('@' + name, values.value(name));
    return sheet;
}

QFileDialog *fallbackDialog(QWidget *parent, const Request &request) {
    auto *dialog = new QFileDialog(parent, request.title, existingFolder(request.folder));
    dialog->setObjectName("fileChooserDialog");
    // Qt's own widgets: a platform theme's dialog drawn in this process (Plasma's) would
    // inherit the application style sheet instead of the one below.
    dialog->setOption(QFileDialog::DontUseNativeDialog);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setAttribute(Qt::WA_TranslucentBackground, false);
    dialog->setAcceptMode(request.save ? QFileDialog::AcceptSave : QFileDialog::AcceptOpen);
    dialog->setFileMode(request.save ? QFileDialog::AnyFile : QFileDialog::ExistingFile);
    if (const auto filters = nameFilters(request); !filters.isEmpty())
        dialog->setNameFilters(filters);
    if (request.save && !request.name.isEmpty())
        dialog->selectFile(request.name);
    // A name typed without an extension gets the first filter's, as desktop dialogs do.
    static const QRegularExpression extension(R"(^\*\.(\w+)$)");
    const auto match = extension.match(request.filters.value(0).patterns.value(0));
    if (request.save && match.hasMatch())
        dialog->setDefaultSuffix(match.captured(1));
    const auto palette = dialogPalette(Design::theme().dark);
    const auto sheet = dialogStyleSheet(palette);
    dialog->setPalette(palette);
    dialog->setStyleSheet(sheet);
    // The file name completer's list is a window of its own, outside the dialog.
    for (auto *edit : dialog->findChildren<QLineEdit *>())
        if (auto *completer = edit->completer(); completer && completer->popup()) {
            completer->popup()->setPalette(palette);
            completer->popup()->setStyleSheet(sheet);
        }
    // Qt leaves a dialog whose parent is a Qt::Tool window (the Search area overlay) without a
    // transient parent (Qt 6.12, Wayland): the dialog would not block the overlay, and a click
    // on the overlay would raise it over the dialog.
    if (parent && parent->window()->windowHandle()) {
        dialog->winId();
        dialog->windowHandle()->setTransientParent(parent->window()->windowHandle());
    }
    return dialog;
}

void choose(QWidget *parent, const Request &request, Done done) {
    QObject *owner = parent ? static_cast<QObject *>(parent) : qApp;
    // One dialog per parent: a newer request closes the one still open.
    delete owner->findChild<QObject *>("fileChooserSession", Qt::FindDirectChildrenOnly);
    auto *session = new Session(owner, std::move(done));
    QPointer<Session> guard(session);
    if (present) {
        present(parent, request, [guard](const QString &path) {
            if (guard)
                guard->finish(path);
        });
        return;
    }
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    // Native panels are not widgets: the application style sheet does not reach them.
    const auto path =
        request.save
            ? QFileDialog::getSaveFileName(
                  parent, request.title,
                  QDir(existingFolder(request.folder)).filePath(request.name),
                  nameFilters(request).join(";;"))
            : QFileDialog::getOpenFileName(parent, request.title, existingFolder(request.folder),
                                           nameFilters(request).join(";;"));
    if (guard)
        guard->finish(path);
#else
    Request start = request;
    start.folder = existingFolder(request.folder);
    // Offscreen and minimal platforms (tests, smoke runs) have no desktop to show a portal
    // dialog on.
#ifdef Q_OS_LINUX
    const auto platform = QGuiApplication::platformName();
    if (platform != "offscreen" && platform != "minimal")
        return showPortal(parent, session, start);
#endif
    showFallback(parent, session, start);
#endif
}
} // namespace FileChooser
