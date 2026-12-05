#include "activation.hpp"
#include <QGuiApplication>
#include <QPointer>
#include <QTimer>
#include <QWidget>
#include <QWindow>
#include <utility>
#ifdef HAVE_KWINDOWSYSTEM
#include <KWindowSystem>
#include <config-kwindowsystem.h>
#if KWINDOWSYSTEM_HAVE_X11
#include <KStartupInfo>
#endif
#endif

namespace Activation {
static QString adoptedToken, adoptedStartupId;

QJsonObject launchContext() {
    QJsonObject context;
    const auto token = qEnvironmentVariable("XDG_ACTIVATION_TOKEN");
    const auto startup = qEnvironmentVariable("DESKTOP_STARTUP_ID");
    if (!token.isEmpty())
        context["_activation_token"] = token;
    if (!startup.isEmpty())
        context["_startup_id"] = startup;
    return context;
}
void adopt(const QJsonObject &command) {
    const auto token = command["_activation_token"].toString();
    const auto startup = command["_startup_id"].toString();
    if (!token.isEmpty())
        adoptedToken = token;
    if (!startup.isEmpty())
        adoptedStartupId = startup;
}
QString pendingToken() {
    return adoptedToken.isEmpty() ? qEnvironmentVariable("XDG_ACTIVATION_TOKEN") : adoptedToken;
}
// Tokens are single-use: take it from the caller, a forwarded launch, or the tray, which stores
// the token of a StatusNotifierItem activation in the environment.
static QString takeToken(const QString &explicitToken) {
    QString token = explicitToken;
    if (token.isEmpty())
        token = std::exchange(adoptedToken, {});
    if (token.isEmpty())
        token = qEnvironmentVariable("XDG_ACTIVATION_TOKEN");
    qunsetenv("XDG_ACTIVATION_TOKEN");
    return token;
}
static void activate(QWidget *widget, const QString &token) {
    auto *window = widget->windowHandle();
    const auto platform = QGuiApplication::platformName();
    if (platform.startsWith("wayland") && window && !token.isEmpty()) {
#ifdef HAVE_KWINDOWSYSTEM
        if (KWindowSystem::isPlatformWayland()) {
            KWindowSystem::setCurrentXdgActivationToken(token);
            KWindowSystem::activateWindow(window);
            return;
        }
#endif
        // Qt's xdg-shell requestActivate() consumes this variable.
        qputenv("XDG_ACTIVATION_TOKEN", token.toUtf8());
    }
#if defined(HAVE_KWINDOWSYSTEM) && KWINDOWSYSTEM_HAVE_X11
    if (platform == "xcb" && window) {
        const auto startup = std::exchange(adoptedStartupId, {});
        if (!startup.isEmpty()) {
            // Completes the launcher's startup notification and activates with its timestamp.
            KStartupInfo::setNewStartupId(window, startup.toUtf8());
            return;
        }
    }
#endif
    // Without a token Qt asks for one with this app's last input serial (in-app clicks).
    widget->activateWindow();
}
void bringToFront(QWidget *widget, const QString &explicitToken, bool remapIfRefused) {
    if (!widget)
        return;
    const auto token = takeToken(explicitToken);
    const bool wasVisible = widget->isVisible();
    if (widget->windowState() & Qt::WindowMinimized)
        widget->setWindowState((widget->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    widget->show();
    widget->raise();
    activate(widget, token);
    if (!remapIfRefused || !wasVisible)
        return;
    // raise() is a no-op on Wayland, and a compositor may refuse activation without a valid
    // token (focus-stealing prevention). A newly mapped window is placed on top and focused by
    // the default policy, so remap a window that stayed in the background once.
    QPointer<QWidget> guard(widget);
    QTimer::singleShot(450, widget, [guard] {
        if (!guard || !guard->isVisible() || guard->isActiveWindow())
            return;
        guard->hide();
        guard->show();
        guard->raise();
        guard->activateWindow();
    });
}
} // namespace Activation
