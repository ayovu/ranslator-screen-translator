#pragma once
// Window activation for windows that already exist behind others (Settings, the translator, the
// quick popup). Wayland compositors only focus a window for a valid xdg-activation token, so the
// token a launcher gave to a second `ranslator` process, to the tray (StatusNotifierItem) or to a
// portal shortcut has to reach the window that is raised.
#include <QJsonObject>
#include <QString>

class QWidget;

namespace Activation {
// The launcher context of this process, read before QApplication consumes or clears it:
// {"_activation_token": XDG_ACTIVATION_TOKEN, "_startup_id": DESKTOP_STARTUP_ID}. Empty values
// are omitted.
QJsonObject launchContext();
// Stores the token or startup id forwarded by a second instance for the next bringToFront().
void adopt(const QJsonObject &command);
// Shows, un-minimizes, raises and activates `widget`. Uses `token` when given, otherwise a token
// adopted from a launcher or provided by the tray, otherwise the focus serial of this app. With
// `remapIfRefused`, a window that is still inactive shortly afterwards is hidden and shown again
// once: compositors place and focus a newly mapped window under their default policy.
void bringToFront(QWidget *widget, const QString &token = {}, bool remapIfRefused = false);
// The token bringToFront() would use next, without consuming it (for tests and diagnostics).
QString pendingToken();
} // namespace Activation
