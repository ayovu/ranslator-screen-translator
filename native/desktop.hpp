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
} // namespace Desktop
