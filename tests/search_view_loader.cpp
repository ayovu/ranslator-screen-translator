// The web view module embedded in Ranslator (search_view.hpp): Qt WebEngine is not loaded until
// the first search asks for a view, and the module then loads from memory with everything it
// needs from Ranslator.
#include "search_view.hpp"
#include <QFile>
#include <QProcess>
#include <QtTest>
#include <unistd.h>

// What the module asks Ranslator for (search_panel.cpp and i18n.cpp in the application).
namespace SearchPanel {
QString phoneUserAgent(const QString &agent) { return agent + " phone"; }
QString acceptLanguage(const QString &locale) { return locale; }
void releaseViews() {}
bool readProxyCredentials(QString &, QString &) { return false; }
bool sandboxUnavailable = false;
} // namespace SearchPanel
namespace I18n {
QString interfaceLanguage() { return QStringLiteral("en"); }
} // namespace I18n

namespace {
bool webEngineLoaded() {
    QFile maps("/proc/self/maps");
    return maps.open(QIODevice::ReadOnly) && maps.readAll().contains("libQt6WebEngineCore");
}
void createStoredData() {
    for (const auto &path : {SearchPanel::webStoragePath(), SearchPanel::webCachePath()}) {
        QVERIFY(QDir().mkpath(path));
        QFile file(QDir(path).filePath("Cookies"));
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
}
bool storedData() {
    return QDir(SearchPanel::webStoragePath()).exists() ||
           QDir(SearchPanel::webCachePath()).exists();
}
} // namespace

class SearchViewLoaderTest : public QObject {
    Q_OBJECT
  private slots:
    void initTestCase() {
        // Never the user's own search data.
        QStandardPaths::setTestModeEnabled(true);
    }
    void clearing_data_before_any_search_does_not_load_the_web_engine() {
        QVERIFY(!webEngineLoaded());
        QVERIFY(SearchPanel::createView);
        createStoredData();
        QVERIFY(storedData());
        SearchPanel::clearData();
        QVERIFY(!storedData());
        QVERIFY(!webEngineLoaded());
    }
    // Chromium stops the whole process when it cannot sandbox web pages: then the module does
    // not load, and the panel says why. Turning the sandbox off skips the check.
    void the_sandbox_check_matches_what_the_system_allows() {
        if (qEnvironmentVariableIsSet("RANSLATOR_EXPECT_NO_SANDBOX"))
            QSKIP("Checked by the_first_view_loads_the_module_once in this run");
        if (::getuid() == 0)
            QSKIP("Chromium does not use its sandbox as root");
        const QString unshare = QStandardPaths::findExecutable("unshare");
        if (unshare.isEmpty())
            QSKIP("util-linux unshare is not installed");
        const auto disabled = qgetenv("QTWEBENGINE_DISABLE_SANDBOX");
        const auto flags = qgetenv("QTWEBENGINE_CHROMIUM_FLAGS");
        qunsetenv("QTWEBENGINE_DISABLE_SANDBOX");
        qunsetenv("QTWEBENGINE_CHROMIUM_FLAGS");
        QProcess process;
        process.start(unshare, {"--user", "--map-root-user", "true"});
        QVERIFY(process.waitForFinished());
        const bool namespaces =
            process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
        QCOMPARE(SearchPanel::sandboxProblem().isEmpty(), namespaces);
        qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");
        QVERIFY(SearchPanel::sandboxProblem().isEmpty());
        qunsetenv("QTWEBENGINE_DISABLE_SANDBOX");
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS", "--lang=en --no-sandbox");
        QVERIFY(SearchPanel::sandboxProblem().isEmpty());
        qunsetenv("QTWEBENGINE_CHROMIUM_FLAGS");
        if (!disabled.isNull())
            qputenv("QTWEBENGINE_DISABLE_SANDBOX", disabled);
        if (!flags.isNull())
            qputenv("QTWEBENGINE_CHROMIUM_FLAGS", flags);
        QVERIFY(!webEngineLoaded());
    }
    void the_first_view_loads_the_module_once() {
        if (qEnvironmentVariableIsSet("RANSLATOR_EXPECT_NO_SANDBOX")) {
            // Run without user namespaces (CMakeLists.txt): no web engine, and no abort.
            QVERIFY(!SearchPanel::sandboxProblem().isEmpty());
            QVERIFY(!SearchPanel::loadWebView());
            QVERIFY(SearchPanel::sandboxUnavailable);
            QVERIFY(!webEngineLoaded());
            QTRY_VERIFY(!SearchPanel::createView);
            return;
        }
        // Loading is what this checks; containers that build releases may have no user
        // namespaces for the sandbox.
        if (!SearchPanel::sandboxProblem().isEmpty())
            qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");
        QVERIFY(SearchPanel::loadWebView());
        QVERIFY(!SearchPanel::sandboxUnavailable);
        QVERIFY(webEngineLoaded());
        QVERIFY(SearchPanel::loadWebView());
        // Through the module now, still without a profile: only the files go.
        createStoredData();
        SearchPanel::clearData();
        QVERIFY(!storedData());
        QVERIFY(SearchPanel::createView);
    }
};

int main(int argc, char **argv) {
    // As Ranslator does before its application exists (placement.cpp).
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QApplication app(argc, argv);
    SearchViewLoaderTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "search_view_loader.moc"
