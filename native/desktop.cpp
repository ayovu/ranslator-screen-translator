#include "desktop.hpp"

#include <QDesktopServices>
#include <QDir>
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
    for (const auto &name : pathLists + QStringList{"QT_QPA_PLATFORMTHEME"}) {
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
} // namespace Desktop
