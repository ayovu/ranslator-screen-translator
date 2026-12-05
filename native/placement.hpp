#pragma once
// Places the quick translation popup next to the pointer.
//
// Wayland clients can neither read the global pointer position nor move their own windows. On
// KDE Plasma (Wayland) a one-shot KWin script reports the pointer over D-Bus, and the popup is a
// layer-shell surface (LayerShellQt, when it was found at build time) whose margins place it.
// Everywhere else the popup is an ordinary window: moved directly on X11 and macOS, and left to
// the compositor's placement on other Wayland desktops.
#include <QPoint>
#include <QRect>
#include <QSize>
#include <QString>
#include <functional>

class QObject;
class QScreen;
class QWidget;

namespace Placement {
// Top-left corner for a window of `size` next to `pointer`, inside `area`: below and to the
// right of the pointer, or above it when there is no room below, so the selected text near the
// pointer stays visible. `size` includes the window's transparent shadow canvas.
QPoint popupPosition(const QRect &area, const QSize &size, const QPoint &pointer);
// Where a popup goes when the pointer is unknown: centred, in the upper third of `area`.
QPoint fallbackPosition(const QRect &area, const QSize &size);
// Top-left corner for a popup that was at `placed` and now has `size`: the edge nearest
// `pointer` stays put (a popup above the pointer grows upward), and it stays inside `area`. A
// popup below the pointer that no longer fits there moves above it, as popupPosition() would.
QPoint grownPosition(const QRect &area, const QRect &placed, const QSize &size,
                     const QPoint &pointer, bool pointerKnown);

// True in a KDE Plasma Wayland session, where KWin can report the pointer position.
bool pointerQueryAvailable();
// Asks KWin for the global pointer position (logical coordinates). `done` runs exactly once:
// with found=false after an error or `timeoutMs`. `output` names KWin's active output.
using PointerResult = std::function<void(bool found, QPoint position, QString output)>;
void queryPointer(QObject *owner, PointerResult done, int timeoutMs = 400);
// The KWin script that reports the pointer to `service` for request `id` (exposed for tests).
QString pointerScript(const QString &service, int id);

// Call before creating the QApplication. A popup or overlay parented to the main window gets
// its native window early (winId()); by default Qt then makes every child of the main window
// native too, and on Wayland each of those draws as its own opaque rectangle over the
// translucent window. Builds with Qt WebEngine also share OpenGL contexts, as it requires.
void prepareApplication();

// Turns `widget` (a top-level that has not been shown yet) into a layer-shell overlay surface
// when LayerShellQt is available and the session is KDE Plasma Wayland. Set
// RANSLATOR_LAYER_SHELL=0 to keep an ordinary window. Child widgets are refused: making one
// native would turn it into a subsurface. Returns whether it did.
bool useLayerShell(QWidget *widget);
bool isLayerShell(const QWidget *widget);
// Shows `widget` with its top-left corner at `topLeft` (global logical coordinates).
void showAt(QWidget *widget, QScreen *screen, QPoint topLeft);
// Shows a layer-shell `widget` over the whole of `screen` (the reader). Returns false for an
// ordinary window, which callers show full screen instead.
bool fill(QWidget *widget, QScreen *screen);
} // namespace Placement
