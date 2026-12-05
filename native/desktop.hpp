#pragma once
// Host programs started from a portable bundle or AppImage.
//
// AppRun (packaging/appimage/AppRun) points PATH, LD_LIBRARY_PATH and Qt's plugin paths at the
// bundle and records the values it replaced as RANSLATOR_HOST_<NAME>. A host program must not
// inherit the bundle's libraries: the bundle's older libsystemd breaks the system's libmount,
// so xdg-open, kde-open, gio and the browser fail without a window. src/host.rs does the same
// for the programs the Rust core starts.
#include <QProcessEnvironment>
#include <QStringList>
#include <QUrl>
#include <functional>

namespace Desktop {
// The bundle directory AppRun started from, or an empty string outside a bundle.
QString bundleDirectory(const QProcessEnvironment &environment);
// The environment for a program of the user's system: AppRun's values replaced by the recorded
// originals. Outside a bundle the environment is returned unchanged.
QProcessEnvironment
hostEnvironment(const QProcessEnvironment &environment = QProcessEnvironment::systemEnvironment());

struct Launcher {
    // Starts a program detached; false when it could not be started.
    std::function<bool(const QString &program, const QStringList &arguments,
                       const QProcessEnvironment &environment)>
        startDetached;
    // Qt's own opener, used outside a bundle (and through the portal inside Flatpak).
    std::function<bool(const QUrl &url)> openWithQt;
};
// Tests replace it so nothing starts.
extern Launcher launcher;

// Starts a host program detached in hostEnvironment().
bool startHostProgram(const QString &program, const QStringList &arguments);
// Opens a URL with the desktop's default application. Inside a bundle it runs xdg-open in
// hostEnvironment(), because Qt would start it with the bundle's libraries. False when no opener
// could be started.
bool openUrl(const QUrl &url,
             const QProcessEnvironment &environment = QProcessEnvironment::systemEnvironment());

// How this copy of Ranslator starts again (Settings → Restart now).
struct Relaunch {
    // Empty when this copy cannot start itself again: its files disappear when it exits (an
    // AppImage's mount without APPIMAGE naming the image).
    QString program;
    QStringList arguments;
    QProcessEnvironment environment;
};
// `executable` is the running binary and `arguments` its command-line options. An AppImage runs
// its image (APPIMAGE) again, a bundle started through AppRun runs AppRun again, both in
// hostEnvironment() so AppRun records the user's own values once more; a plain build runs
// `executable` in `environment`. Only options that say how Ranslator runs (--background) are
// kept; one-shot commands such as --toggle-window or --image PATH are dropped. Stale launcher
// tokens are removed.
Relaunch relaunch(const QString &executable, const QStringList &arguments,
                  const QProcessEnvironment &environment);
} // namespace Desktop
