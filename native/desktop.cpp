#include "desktop.hpp"

#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

namespace Desktop {
namespace {
// The search paths AppRun changes; QT_QPA_PLATFORMTHEME is the one other variable it records.
const QStringList pathLists{"PATH", "LD_LIBRARY_PATH", "QT_PLUGIN_PATH",
                            "QT_QPA_PLATFORM_PLUGIN_PATH"};
const QString recordedPrefix = QStringLiteral("RANSLATOR_HOST_");

bool inside(const QString &path, const QString &directory) {
    const auto clean = QDir::cleanPath(path);
    return clean == directory || clean.startsWith(directory + '/');
}
QString normalized(const QString &path) {
    const auto canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(path) : canonical;
}
} // namespace

QString bundleDirectory(const QProcessEnvironment &environment) {
    // AppRun sets RANSLATOR_BUNDLE; an AppImage's runtime also sets APPDIR.
    for (const auto &name : {"RANSLATOR_BUNDLE", "APPDIR"}) {
        const auto value = environment.value(name);
        if (!value.isEmpty())
            return QDir::cleanPath(value);
    }
    return {};
}

QProcessEnvironment hostEnvironment(const QProcessEnvironment &environment) {
    const auto bundle = bundleDirectory(environment);
    if (bundle.isEmpty())
        return environment;
    auto host = environment;
    const bool recorded = environment.contains("RANSLATOR_BUNDLE");
    for (const auto &name :
         pathLists + QStringList{"QT_QPA_PLATFORMTHEME", "QTWEBENGINEPROCESS_PATH",
                                 "QTWEBENGINE_RESOURCES_PATH", "QTWEBENGINE_LOCALES_PATH"}) {
        if (environment.contains(recordedPrefix + name)) {
            host.insert(name, environment.value(recordedPrefix + name));
        } else if (recorded) {
            // AppRun records every variable that was set, so this one was not.
            host.remove(name);
        } else if (pathLists.contains(name) && environment.contains(name)) {
            // Another launcher: keep the entries that are not part of the bundle.
            QStringList kept;
            for (const auto &entry : environment.value(name).split(':', Qt::SkipEmptyParts))
                if (!inside(entry, bundle))
                    kept << entry;
            if (kept.isEmpty())
                host.remove(name);
            else
                host.insert(name, kept.join(':'));
        }
        host.remove(recordedPrefix + name);
    }
    host.remove("RANSLATOR_BUNDLE");
    return host;
}

Launcher launcher{
    [](const QString &program, const QStringList &arguments,
       const QProcessEnvironment &environment) {
        QProcess process;
        process.setProgram(program);
        process.setArguments(arguments);
        process.setProcessEnvironment(environment);
        process.setStandardInputFile(QProcess::nullDevice());
        return process.startDetached();
    },
    [](const QUrl &url) { return QDesktopServices::openUrl(url); },
};

bool startHostProgram(const QString &program, const QStringList &arguments) {
    return launcher.startDetached(program, arguments, hostEnvironment());
}

bool openUrl(const QUrl &url, const QProcessEnvironment &environment) {
    if (!url.isValid())
        return false;
    if (bundleDirectory(environment).isEmpty())
        return launcher.openWithQt(url);
    const auto host = hostEnvironment(environment);
    const auto opener = QStandardPaths::findExecutable(
        "xdg-open", host.value("PATH").split(':', Qt::SkipEmptyParts));
    if (opener.isEmpty())
        return false;
    return launcher.startDetached(opener, {url.toString(QUrl::FullyEncoded)}, host);
}

Relaunch relaunch(const QString &executable, const QStringList &arguments,
                  const QProcessEnvironment &environment) {
    Relaunch result;
    // Options that describe how Ranslator runs rather than a command for the running app.
    for (const auto &argument : arguments)
        if (argument == "--background" && !result.arguments.contains(argument))
            result.arguments << argument;
    result.program = normalized(executable);
    result.environment = environment;
    // APPIMAGE can belong to the terminal's parent application (for example an editor): only
    // an executable inside APPDIR is this AppImage's.
    const auto appDir = environment.value("APPDIR");
    const auto appImage = environment.value("APPIMAGE");
    const auto bundle = bundleDirectory(environment);
    if (!appDir.isEmpty() && !appImage.isEmpty() &&
        result.program == normalized(appDir + "/usr/bin/ranslator")) {
        // The mount under APPDIR goes away with this process; the image mounts it again.
        result.program = appImage;
        result.environment = hostEnvironment(environment);
        for (const auto &name : {"APPDIR", "APPIMAGE", "ARGV0", "OWD"})
            result.environment.remove(name);
    } else if (!bundle.isEmpty() && result.program == normalized(bundle + "/usr/bin/ranslator") &&
               QFileInfo(bundle + "/AppRun").isExecutable()) {
        result.program = normalized(bundle + "/AppRun");
        result.environment = hostEnvironment(environment);
    }
    if (result.program.contains("/.mount_") || result.program.contains("/appimage_extracted_"))
        result.program.clear();
    // Tokens from this process's launcher are spent; a new one would be refused.
    for (const auto &name : {"XDG_ACTIVATION_TOKEN", "DESKTOP_STARTUP_ID"})
        result.environment.remove(name);
    return result;
}
} // namespace Desktop
