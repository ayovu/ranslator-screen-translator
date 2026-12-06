#pragma once
// Screenshots through KWin's org.kde.KWin.ScreenShot2 interface (Plasma 6 on Wayland). KWin writes
// the raw pixels of an output into a pipe: no Spectacle process starts, and no PNG is encoded and
// decoded again. KWin 6.8 serves every client of the session bus; older versions answer
// NoAuthorized to an application whose desktop file does not list the interface, and Spectacle
// stays the way to capture there. Any failure leaves the capture to Spectacle. Linux only.
#include <QImage>
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <functional>

namespace KWinScreenshot {
struct Request {
    // The output to capture by name; empty captures the active output.
    QString screen;
    // The whole workspace instead of one output.
    bool workspace = false;
    // Bytes the image is expected to take (preallocated for reading the pipe); 0 when unknown.
    qint64 expectedBytes = 0;
    int timeoutMs = 4000;
};
// Whether to try the interface: Plasma on Wayland, outside Flatpak, until it proved unusable in
// this session. RANSLATOR_KWIN_SCREENSHOT=0 turns it off.
bool available();
// Whether KWin refused or lacks the interface, so it is not tried again.
bool refused();
// Captures without user interaction and calls `done` with the image (its "screen" text names the
// captured output) or the reason it failed. `done` runs on `owner`'s thread, never after `owner`
// is destroyed.
void capture(QObject *owner, const Request &request, std::function<void(QImage, QString)> done);
// The image KWin describes with `metadata` (type "raw", width, height, stride, format) in `data`.
// Null when they do not match.
QImage fromRaw(QByteArray data, const QVariantMap &metadata);
// For tests: forgets that the interface was refused.
void reset();
} // namespace KWinScreenshot
