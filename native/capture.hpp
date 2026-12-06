#pragma once
#include <QtWidgets>
#include <functional>

namespace Capture {
QScreen *screenNamed(const QString &name);
QScreen *fallbackScreen();
// Resolve before hiding any windows. QCursor::pos() is not a global cursor query on Wayland.
void invocationScreen(QObject *owner, std::function<void(QScreen *)> done);
QScreen *imageScreen(const QImage &image, QScreen *invocation, bool useMetadata);
// Pixel crops for a desktop image composed in logical output coordinates, at any DPR.
QList<QRect> desktopCrops(QSize pixels, const QList<QRect> &outputs);
void showOnScreen(QWidget *widget, QScreen *screen, bool fullscreen);
bool directCaptureAvailable();
QStringList spectacleArguments(const QString &mode, const QString &path);
struct Command {
    QString program;
    QStringList arguments;
    QProcessEnvironment environment;
};
Command spectacleCommand(const QString &mode, const QString &path);
// Polls until `path` holds a complete, readable image or `timeoutMs` passes. Screenshot tools may
// exit before their output file is flushed; `done(false)` means no usable image appeared. The
// first look is at once and the next ones every 10 ms; a PNG is complete once it ends with its
// IEND chunk, another image once its size stopped growing.
void waitForImage(QObject *owner, const QString &path, int timeoutMs,
                  std::function<void(bool)> done);
// Host processes cannot see a Flatpak's private /tmp. The app cache is shared with its host.
QString temporaryDirectoryTemplate();
bool x11Available();
QImage x11Image(const QString &mode, QScreen *screen);
// Region mode uses an in-process frozen-screen selector; cancelling returns an empty image.
QWidget *captureX11(QObject *owner, const QString &mode, QScreen *screen,
                    std::function<void(QImage)> done);
QWidget *selectRegion(QObject *owner, QImage image, QScreen *screen,
                      std::function<void(QImage)> done);
} // namespace Capture
