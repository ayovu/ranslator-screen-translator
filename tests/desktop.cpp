// Host programs from a bundle: the environment AppRun changed is undone for them, and URLs open
// through xdg-open in that environment. Nothing opens on the display: the launcher is replaced,
// and the one real start runs a fake xdg-open that only records its call.
#include "desktop.hpp"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

namespace {
// What packaging/appimage/AppRun exports for a session with these original values.
QProcessEnvironment bundled(const QString &appdir) {
    QProcessEnvironment environment;
    environment.insert("HOME", "/home/user");
    environment.insert("RANSLATOR_BUNDLE", appdir);
    environment.insert("RANSLATOR_HOST_PATH", "/usr/local/bin:/usr/bin");
    environment.insert("RANSLATOR_HOST_QT_QPA_PLATFORMTHEME", "kde");
    environment.insert("RANSLATOR_HOST_QT_PLUGIN_PATH", "");
    environment.insert("PATH", appdir + "/usr/bin:/usr/local/bin:/usr/bin");
    environment.insert("LD_LIBRARY_PATH", appdir + "/usr/lib");
    environment.insert("QT_PLUGIN_PATH", appdir + "/usr/plugins");
    environment.insert("QT_QPA_PLATFORM_PLUGIN_PATH", appdir + "/usr/plugins/platforms");
    environment.insert("QTWEBENGINEPROCESS_PATH", appdir + "/usr/libexec/QtWebEngineProcess");
    environment.insert("QTWEBENGINE_RESOURCES_PATH", appdir + "/usr/share/qt6/resources");
    environment.insert("QTWEBENGINE_LOCALES_PATH",
                       appdir + "/usr/share/qt6/translations/qtwebengine_locales");
    environment.insert("RANSLATOR_TESSDATA", appdir + "/usr/share/ranslator/tessdata");
    return environment;
}

struct Call {
    QString program;
    QStringList arguments;
    QProcessEnvironment environment;
};
} // namespace

class DesktopTest : public QObject {
    Q_OBJECT
    QList<Call> started;
    QList<QUrl> openedWithQt;
    bool startResult = true;

    Desktop::Launcher builtIn;

  private slots:
    void initTestCase() { builtIn = Desktop::launcher; }
    void init() {
        started.clear();
        openedWithQt.clear();
        startResult = true;
        Desktop::launcher.startDetached = [this](const QString &program,
                                                 const QStringList &arguments,
                                                 const QProcessEnvironment &environment) {
            started.append({program, arguments, environment});
            return startResult;
        };
        Desktop::launcher.openWithQt = [this](const QUrl &url) {
            openedWithQt.append(url);
            return true;
        };
    }

    void bundle_values_are_replaced_by_the_recorded_originals() {
        const auto host = Desktop::hostEnvironment(bundled("/opt/ranslator"));
        QCOMPARE(host.value("PATH"), QString("/usr/local/bin:/usr/bin"));
        QCOMPARE(host.value("QT_QPA_PLATFORMTHEME"), QString("kde"));
        // Set but empty before AppRun: restored as empty, not removed.
        QVERIFY(host.contains("QT_PLUGIN_PATH"));
        QCOMPARE(host.value("QT_PLUGIN_PATH"), QString());
        // Unset before AppRun: unset again, so the bundle's libsystemd never reaches libmount.
        QVERIFY(!host.contains("LD_LIBRARY_PATH"));
        QVERIFY(!host.contains("QT_QPA_PLATFORM_PLUGIN_PATH"));
        QVERIFY(!host.contains("QTWEBENGINEPROCESS_PATH"));
        QVERIFY(!host.contains("QTWEBENGINE_RESOURCES_PATH"));
        QVERIFY(!host.contains("QTWEBENGINE_LOCALES_PATH"));
        // The records themselves do not leak into host programs.
        for (const auto &key : host.keys())
            QVERIFY2(!key.startsWith("RANSLATOR_HOST_") && key != "RANSLATOR_BUNDLE",
                     qPrintable(key));
        QCOMPARE(host.value("HOME"), QString("/home/user"));
    }

    void a_users_own_library_path_is_restored_exactly() {
        auto environment = bundled("/opt/ranslator");
        environment.insert("RANSLATOR_HOST_LD_LIBRARY_PATH", "/home/user/lib");
        environment.insert("LD_LIBRARY_PATH", "/opt/ranslator/usr/lib:/home/user/lib");
        QCOMPARE(Desktop::hostEnvironment(environment).value("LD_LIBRARY_PATH"),
                 QString("/home/user/lib"));
    }

    void another_appimage_launcher_keeps_only_entries_outside_the_bundle() {
        QProcessEnvironment environment;
        environment.insert("APPDIR", "/tmp/.mount_ranslator");
        environment.insert("PATH", "/tmp/.mount_ranslator/usr/bin:/usr/bin");
        environment.insert("LD_LIBRARY_PATH", "/tmp/.mount_ranslator/usr/lib");
        environment.insert("QT_PLUGIN_PATH", "/tmp/.mount_ranslator/usr/plugins:/opt/qt");
        environment.insert("QT_QPA_PLATFORMTHEME", "gtk3");
        const auto host = Desktop::hostEnvironment(environment);
        QCOMPARE(host.value("PATH"), QString("/usr/bin"));
        QVERIFY(!host.contains("LD_LIBRARY_PATH"));
        QCOMPARE(host.value("QT_PLUGIN_PATH"), QString("/opt/qt"));
        QCOMPARE(host.value("QT_QPA_PLATFORMTHEME"), QString("gtk3"));
    }

    void outside_a_bundle_the_environment_is_untouched() {
        QProcessEnvironment environment;
        environment.insert("PATH", "/usr/bin");
        environment.insert("LD_LIBRARY_PATH", "/home/user/lib");
        environment.insert("QT_PLUGIN_PATH", "/home/user/plugins");
        environment.insert("RANSLATOR_HOST_PATH", "/stale");
        QVERIFY(Desktop::bundleDirectory(environment).isEmpty());
        QCOMPARE(Desktop::hostEnvironment(environment), environment);
    }

    void outside_a_bundle_urls_open_through_qt() {
        QProcessEnvironment environment;
        environment.insert("PATH", "/usr/bin");
        QVERIFY(Desktop::openUrl(QUrl("https://example.com/a b"), environment));
        QCOMPARE(openedWithQt, QList<QUrl>{QUrl("https://example.com/a b")});
        QVERIFY(started.isEmpty());
    }

    void inside_a_bundle_urls_open_through_xdg_open_in_the_host_environment() {
        QTemporaryDir bin;
        QVERIFY(bin.isValid());
        QFile opener(bin.filePath("xdg-open"));
        QVERIFY(opener.open(QIODevice::WriteOnly));
        opener.write("#!/bin/sh\nexit 0\n");
        opener.close();
        opener.setPermissions(opener.permissions() | QFileDevice::ExeOwner);
        auto environment = bundled("/opt/ranslator");
        environment.insert("RANSLATOR_HOST_PATH", bin.path());

        QVERIFY(Desktop::openUrl(QUrl("https://example.com/search?q=a b"), environment));
        QVERIFY(openedWithQt.isEmpty());
        QCOMPARE(started.size(), 1);
        QCOMPARE(started[0].program, bin.filePath("xdg-open"));
        QCOMPARE(started[0].arguments, QStringList{"https://example.com/search?q=a%20b"});
        QVERIFY(!started[0].environment.contains("LD_LIBRARY_PATH"));
        QCOMPARE(started[0].environment.value("PATH"), bin.path());

        // A failed start is reported to the caller instead of pretending the page opened.
        startResult = false;
        QVERIFY(!Desktop::openUrl(QUrl("https://example.com"), environment));
        // No opener on the host's PATH: nothing to start.
        started.clear();
        environment.insert("RANSLATOR_HOST_PATH", bin.filePath("missing"));
        QVERIFY(!Desktop::openUrl(QUrl("https://example.com"), environment));
        QVERIFY(started.isEmpty());
    }

    void the_real_launcher_starts_the_opener_without_bundle_libraries() {
        QTemporaryDir bin;
        QVERIFY(bin.isValid());
        const auto record = bin.filePath("call");
        QFile opener(bin.filePath("xdg-open"));
        QVERIFY(opener.open(QIODevice::WriteOnly));
        opener.write(QString("#!/bin/sh\nprintf '%s|%s|%s' \"$1\" \"${LD_LIBRARY_PATH-unset}\" "
                             "\"${RANSLATOR_BUNDLE-unset}\" > '%1.tmp' && mv '%1.tmp' '%1'\n")
                         .arg(record)
                         .toUtf8());
        opener.close();
        opener.setPermissions(opener.permissions() | QFileDevice::ExeOwner);
        auto environment = bundled("/opt/ranslator");
        environment.insert("RANSLATOR_HOST_PATH", bin.path() + ":/usr/bin:/bin");

        Desktop::launcher = builtIn;
        QVERIFY(Desktop::openUrl(QUrl("https://example.com/?q=1"), environment));
        QTRY_VERIFY(QFile::exists(record));
        QFile call(record);
        QVERIFY(call.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(call.readAll()),
                 QString("https://example.com/?q=1|unset|unset"));
    }

    // Restart now: a plain build runs itself again in its own environment, with the options
    // that say how it runs and without the one-shot commands it was started with.
    void a_plain_build_relaunches_itself_with_lasting_options_only() {
        QProcessEnvironment environment;
        environment.insert("HOME", "/home/user");
        environment.insert("PATH", "/usr/bin");
        environment.insert("XDG_ACTIVATION_TOKEN", "spent-token");
        environment.insert("DESKTOP_STARTUP_ID", "spent-id");
        // An editor started from an AppImage passes its own AppImage variables on.
        environment.insert("APPIMAGE", "/home/user/Apps/Editor.AppImage");
        environment.insert("APPDIR", "/tmp/.mount_EditorX1");
        const QString executable = "/home/user/src/ranslator/target/release/ranslator";
        auto next = Desktop::relaunch(executable, {"--toggle-window", "--background"}, environment);
        QCOMPARE(next.program, executable);
        QCOMPARE(next.arguments, QStringList{"--background"});
        QCOMPARE(next.environment.value("APPIMAGE"), QString("/home/user/Apps/Editor.AppImage"));
        QCOMPARE(next.environment.value("PATH"), QString("/usr/bin"));
        QVERIFY(!next.environment.contains("XDG_ACTIVATION_TOKEN"));
        QVERIFY(!next.environment.contains("DESKTOP_STARTUP_ID"));
        next = Desktop::relaunch(executable, {"--image", "/home/user/shot.png"}, environment);
        QCOMPARE(next.arguments, QStringList{});
        next = Desktop::relaunch(executable, {}, environment);
        QCOMPARE(next.arguments, QStringList{});
    }

    // The AppImage's mount disappears when this process exits: the image itself runs again, in
    // the environment the user started it with, so its AppRun records the originals again.
    void an_appimage_relaunches_its_image_in_the_host_environment() {
        const QString mount = "/tmp/.mount_RanslaAb12";
        auto environment = bundled(mount);
        environment.insert("APPDIR", mount);
        environment.insert("APPIMAGE", "/home/user/Apps/Ranslator-x86_64.AppImage");
        environment.insert("ARGV0", "Ranslator-x86_64.AppImage");
        environment.insert("OWD", "/home/user");
        const auto next =
            Desktop::relaunch(mount + "/usr/bin/ranslator", {"--background"}, environment);
        QCOMPARE(next.program, QString("/home/user/Apps/Ranslator-x86_64.AppImage"));
        QCOMPARE(next.arguments, QStringList{"--background"});
        QCOMPARE(next.environment.value("PATH"), QString("/usr/local/bin:/usr/bin"));
        QCOMPARE(next.environment.value("QT_QPA_PLATFORMTHEME"), QString("kde"));
        QVERIFY(!next.environment.contains("LD_LIBRARY_PATH"));
        for (const auto &name :
             {"RANSLATOR_BUNDLE", "RANSLATOR_HOST_PATH", "APPDIR", "APPIMAGE", "ARGV0", "OWD"})
            QVERIFY2(!next.environment.contains(name), name);
        // Without the image's path, nothing outside the vanishing mount can start it again.
        environment.remove("APPIMAGE");
        QVERIFY(Desktop::relaunch(mount + "/usr/bin/ranslator", {}, environment).program.isEmpty());
    }

    // A portable bundle or the AUR -bin package runs its AppRun again, in the host environment.
    void a_bundle_started_by_apprun_runs_apprun_again() {
        QTemporaryDir bundle;
        QVERIFY(bundle.isValid());
        QVERIFY(QDir(bundle.path()).mkpath("usr/bin"));
        for (const auto &name : {"AppRun", "usr/bin/ranslator"}) {
            QFile file(bundle.filePath(name));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/bin/sh\n");
            file.close();
            file.setPermissions(file.permissions() | QFileDevice::ExeOwner);
        }
        const auto directory = QFileInfo(bundle.path()).canonicalFilePath();
        const auto environment = bundled(directory);
        auto next = Desktop::relaunch(bundle.filePath("usr/bin/ranslator"),
                                      {"--settings", "--background"}, environment);
        QCOMPARE(next.program, directory + "/AppRun");
        QCOMPARE(next.arguments, QStringList{"--background"});
        QCOMPARE(next.environment.value("PATH"), QString("/usr/local/bin:/usr/bin"));
        QVERIFY(!next.environment.contains("RANSLATOR_BUNDLE"));
        QVERIFY(!next.environment.contains("LD_LIBRARY_PATH"));
        // Without an AppRun the binary runs again with the bundle's environment as it is.
        QVERIFY(QFile::remove(bundle.filePath("AppRun")));
        next = Desktop::relaunch(bundle.filePath("usr/bin/ranslator"), {}, environment);
        QCOMPARE(next.program, directory + "/usr/bin/ranslator");
        QCOMPARE(next.environment.value("RANSLATOR_BUNDLE"), directory);
    }
};

QTEST_GUILESS_MAIN(DesktopTest)
#include "desktop.moc"
