#include "placement.hpp"
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QPointer>
#include <QScreen>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>
#include <QWindow>
#include <memory>
#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVirtualObject>
#include <unistd.h>
#endif
#ifdef HAVE_LAYERSHELLQT
#include <LayerShellQt/Window>
#endif

namespace Placement {
namespace {
// Distance between the pointer and the popup's visible card; the window's 20 px shadow canvas
// is part of `size`, so the card itself sits a little further away.
constexpr int gapX = 6, gapBelow = 10, gapAbove = 4;

bool plasmaWayland() {
    return QGuiApplication::platformName().startsWith("wayland") &&
           qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains("KDE");
}

#ifdef Q_OS_LINUX
const QString pointerPath = QStringLiteral("/io/github/ranslator/Pointer");
const QString pointerInterface = QStringLiteral("io.github.ranslator.Pointer");

struct Request {
    QPointer<QObject> owner;
    PointerResult done;
    // `kwin`: the unique bus name owning org.kde.KWin, the only sender accepted for `position`.
    QString plugin, file, kwin;
    bool finished = false;
};
QHash<int, std::shared_ptr<Request>> &pending() {
    static QHash<int, std::shared_ptr<Request>> requests;
    return requests;
}
QDBusMessage unloadMessage(const Request &request) {
    auto unload = QDBusMessage::createMethodCall("org.kde.KWin", "/Scripting",
                                                 "org.kde.kwin.Scripting", "unloadScript");
    unload << request.plugin;
    return unload;
}
void finish(int id, bool found, QPoint position = {}, const QString &output = {}) {
    auto request = pending().take(id);
    if (!request || request->finished)
        return;
    request->finished = true;
    // Unload even after a timeout: a loaded script keeps its plugin name reserved in KWin.
    QDBusConnection::sessionBus().asyncCall(unloadMessage(*request), 1000);
    QFile::remove(request->file);
    if (request->owner && request->done)
        request->done(found, position, output);
}
// Runs on the main thread for each reported position.
void deliver(int id, const QString &sender, QPoint position, const QString &output) {
    const auto request = pending().value(id);
    // Only the KWin that loaded this request's script may answer it.
    if (!request || request->kwin.isEmpty() || sender != request->kwin)
        return;
    finish(id, true, position, output);
}
// A script still loaded when the application quits would stay in KWin until it restarts.
void unloadOnQuit() {
    static const bool connected = [] {
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, [] {
            const auto requests = pending().values();
            pending().clear();
            for (const auto &request : requests) {
                request->finished = true;
                QDBusConnection::sessionBus().call(unloadMessage(*request), QDBus::Block, 300);
                QFile::remove(request->file);
            }
        });
        return true;
    }();
    Q_UNUSED(connected)
}

// Receives the script's callDBus(). Registered on the session bus under this process's unique
// name only, so no well-known service name is claimed.
class PointerReceiver : public QDBusVirtualObject {
  public:
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override {
        if (message.interface() != pointerInterface || message.member() != "position")
            return false;
        const auto arguments = message.arguments();
        if (message.isReplyRequired())
            connection.send(message.createReply());
        if (arguments.size() < 3)
            return true;
        const int id = arguments.at(0).toInt();
        const QPoint position(qRound(arguments.at(1).toDouble()),
                              qRound(arguments.at(2).toDouble()));
        const auto output = arguments.size() > 3 ? arguments.at(3).toString() : QString();
        const auto sender = message.service();
        QTimer::singleShot(
            0, qApp, [id, sender, position, output] { deliver(id, sender, position, output); });
        return true;
    }
};
bool registerReceiver() {
    static bool registered = [] {
        static PointerReceiver receiver;
        return QDBusConnection::sessionBus().registerVirtualObject(pointerPath, &receiver);
    }();
    return registered;
}
QString scriptDirectory() {
    static QTemporaryDir directory(QDir::tempPath() + "/ranslator-kwin-XXXXXX");
    return directory.isValid() ? directory.path() : QString();
}
void loadScript(int id, const Request &request, int timeoutMs) {
    auto load = QDBusMessage::createMethodCall("org.kde.KWin", "/Scripting",
                                               "org.kde.kwin.Scripting", "loadScript");
    load << request.file << request.plugin;
    auto *loading =
        new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(load, timeoutMs), qApp);
    QObject::connect(loading, &QDBusPendingCallWatcher::finished, qApp,
                     [id](QDBusPendingCallWatcher *call) {
                         call->deleteLater();
                         QDBusPendingReply<int> reply = *call;
                         if (reply.isError() || reply.value() < 0 || !pending().contains(id))
                             return finish(id, false);
                         // KWin reuses script ids, so the object path comes from this reply.
                         auto run = QDBusMessage::createMethodCall(
                             "org.kde.KWin", QString("/Scripting/Script%1").arg(reply.value()),
                             "org.kde.kwin.Script", "run");
                         auto *running = new QDBusPendingCallWatcher(
                             QDBusConnection::sessionBus().asyncCall(run, 1000), qApp);
                         QObject::connect(running, &QDBusPendingCallWatcher::finished, qApp,
                                          [id](QDBusPendingCallWatcher *started) {
                                              started->deleteLater();
                                              if (started->isError())
                                                  finish(id, false);
                                          });
                     });
}
#endif
} // namespace

QPoint popupPosition(const QRect &area, const QSize &size, const QPoint &pointer) {
    int x = pointer.x() + gapX;
    int y = pointer.y() + gapBelow;
    // Not enough room below: open above the pointer instead of covering the selection.
    if (y + size.height() > area.bottom() + 1 &&
        pointer.y() - gapAbove - size.height() >= area.top())
        y = pointer.y() - gapAbove - size.height();
    x = qBound(area.left(), x, qMax(area.left(), area.right() + 1 - size.width()));
    y = qBound(area.top(), y, qMax(area.top(), area.bottom() + 1 - size.height()));
    return {x, y};
}
QPoint fallbackPosition(const QRect &area, const QSize &size) {
    return {area.left() + qMax(0, (area.width() - size.width()) / 2),
            area.top() + qMax(0, (area.height() / 3) - size.height() / 2)};
}
QPoint grownPosition(const QRect &area, const QRect &placed, const QSize &size,
                     const QPoint &pointer, bool pointerKnown) {
    int y = placed.top();
    // Opened above the pointer: keep the bottom edge, so the popup grows away from the selection.
    if (pointerKnown && placed.bottom() < pointer.y())
        y = placed.bottom() + 1 - size.height();
    // Below it with no room left to grow: move above the pointer, as popupPosition() would.
    else if (pointerKnown && y + size.height() > area.bottom() + 1 &&
             pointer.y() - gapAbove - size.height() >= area.top())
        y = pointer.y() - gapAbove - size.height();
    const int x =
        qBound(area.left(), placed.left(), qMax(area.left(), area.right() + 1 - size.width()));
    y = qBound(area.top(), y, qMax(area.top(), area.bottom() + 1 - size.height()));
    return {x, y};
}

bool pointerQueryAvailable() {
#ifdef Q_OS_LINUX
    return plasmaWayland() && QDBusConnection::sessionBus().isConnected();
#else
    return false;
#endif
}

QString pointerScript(const QString &service, int id) {
    // String values are JSON-quoted; the unique bus name never contains quotes anyway.
    auto quoted = [](const QString &text) {
        QString escaped = text;
        escaped.replace('\\', "\\\\").replace('"', "\\\"");
        return '"' + escaped + '"';
    };
#ifdef Q_OS_LINUX
    const auto path = pointerPath, interface = pointerInterface;
#else
    const QString path = "/io/github/ranslator/Pointer", interface = "io.github.ranslator.Pointer";
#endif
    return QString("callDBus(%1, %2, %3, \"position\", %4, workspace.cursorPos.x, "
                   "workspace.cursorPos.y, workspace.activeScreen ? "
                   "String(workspace.activeScreen.name) : \"\");\n")
        .arg(quoted(service), quoted(path), quoted(interface))
        .arg(id);
}

void queryPointer(QObject *owner, PointerResult done, int timeoutMs) {
#ifdef Q_OS_LINUX
    static int counter = 0;
    const int id = ++counter;
    auto fail = [&] {
        if (done)
            done(false, {}, {});
    };
    if (!pointerQueryAvailable() || !registerReceiver() || scriptDirectory().isEmpty())
        return fail();
    auto request = std::make_shared<Request>();
    request->owner = owner;
    request->done = std::move(done);
    request->plugin = QString("ranslator-pointer-%1-%2").arg(getpid()).arg(id);
    request->file = scriptDirectory() + QString("/pointer-%1.js").arg(id);
    QFile script(request->file);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        script.write(pointerScript(QDBusConnection::sessionBus().baseService(), id).toUtf8()) < 0) {
        if (request->done)
            request->done(false, {}, {});
        return;
    }
    script.close();
    unloadOnQuit();
    pending().insert(id, request);
    QTimer::singleShot(timeoutMs, qApp, [id] { finish(id, false); });
    // KWin's unique bus name first: replies to the script's callDBus() must come from it.
    auto lookup = QDBusMessage::createMethodCall("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                 "org.freedesktop.DBus", "GetNameOwner");
    lookup << QStringLiteral("org.kde.KWin");
    auto *owning = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(lookup, timeoutMs), qApp);
    QObject::connect(owning, &QDBusPendingCallWatcher::finished, qApp,
                     [id, timeoutMs](QDBusPendingCallWatcher *call) {
                         call->deleteLater();
                         QDBusPendingReply<QString> kwin = *call;
                         const auto request = pending().value(id);
                         if (kwin.isError() || kwin.value().isEmpty() || !request)
                             return finish(id, false);
                         request->kwin = kwin.value();
                         loadScript(id, *request, timeoutMs);
                     });
#else
    Q_UNUSED(owner)
    Q_UNUSED(timeoutMs)
    if (done)
        done(false, {}, {});
#endif
}

void prepareApplication() {
    QCoreApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
#ifdef HAVE_WEBENGINE
    // Qt WebEngine (the Search area results window) shares OpenGL contexts with the widgets that
    // show it; this has to be set before the application exists. The web engine itself starts
    // only with the first search.
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
#endif
}

bool useLayerShell(QWidget *widget) {
    // Only a top-level can become a layer surface: winId() on a child makes it a subsurface.
    if (!widget || !widget->isWindow())
        return false;
    // Records which window asked, so tests can check it on every platform.
    widget->setProperty("layerShellCandidate", true);
#ifdef HAVE_LAYERSHELLQT
    if (!plasmaWayland() || qEnvironmentVariable("RANSLATOR_LAYER_SHELL") == "0")
        return false;
    // The layer surface replaces the xdg toplevel, so it is chosen before the first show.
    widget->winId();
    auto *handle = widget->windowHandle();
    auto *layer = handle ? LayerShellQt::Window::get(handle) : nullptr;
    if (!layer)
        return false;
    layer->setLayer(LayerShellQt::Window::LayerOverlay);
    layer->setScope(QStringLiteral("ranslator-quick-translation"));
    // On demand: Esc, typing in the language pickers and copying work after a click or the
    // activation on show, without grabbing the keyboard from the application underneath.
    layer->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityOnDemand);
    // -1: margins count from the output's edges, not from the space panels leave free.
    layer->setExclusiveZone(-1);
    layer->setAnchors(LayerShellQt::Window::Anchors(LayerShellQt::Window::AnchorTop |
                                                    LayerShellQt::Window::AnchorLeft));
    widget->setProperty("layerShell", true);
    return true;
#else
    Q_UNUSED(widget)
    return false;
#endif
}
bool isLayerShell(const QWidget *widget) { return widget->property("layerShell").toBool(); }

void showAt(QWidget *widget, QScreen *screen, QPoint topLeft) {
#ifdef HAVE_LAYERSHELLQT
    if (isLayerShell(widget) && widget->windowHandle()) {
        auto *layer = LayerShellQt::Window::get(widget->windowHandle());
        if (screen && layer->screen() != screen) {
            // A layer surface keeps the output it was created on.
            if (widget->isVisible())
                widget->hide();
            layer->setScreen(screen);
        }
        const auto origin = screen ? screen->geometry().topLeft() : QPoint();
        layer->setAnchors(LayerShellQt::Window::Anchors(LayerShellQt::Window::AnchorTop |
                                                        LayerShellQt::Window::AnchorLeft));
        layer->setMargins(QMargins(topLeft.x() - origin.x(), topLeft.y() - origin.y(), 0, 0));
        widget->show();
        return;
    }
#endif
    Q_UNUSED(screen)
    widget->move(topLeft);
    widget->show();
}
bool fill(QWidget *widget, QScreen *screen) {
#ifdef HAVE_LAYERSHELLQT
    if (isLayerShell(widget) && widget->windowHandle() && screen) {
        auto *layer = LayerShellQt::Window::get(widget->windowHandle());
        if (widget->isVisible())
            widget->hide();
        layer->setScreen(screen);
        layer->setMargins({});
        layer->setAnchors(LayerShellQt::Window::Anchors(
            LayerShellQt::Window::AnchorTop | LayerShellQt::Window::AnchorBottom |
            LayerShellQt::Window::AnchorLeft | LayerShellQt::Window::AnchorRight));
        widget->resize(screen->geometry().size());
        widget->show();
        return true;
    }
#endif
    Q_UNUSED(widget)
    Q_UNUSED(screen)
    return false;
}
} // namespace Placement
