// The web view module embedded in Ranslator (search_view.hpp): Qt WebEngine is not loaded until
// the first search asks for a view, and the module then loads from memory with everything it
// needs from Ranslator.
#include "search_view.hpp"
#include <QFile>
#include <QtTest>

// What the module asks Ranslator for (search_panel.cpp and i18n.cpp in the application).
namespace SearchPanel {
QString phoneUserAgent(const QString &agent) { return agent + " phone"; }
QString acceptLanguage(const QString &locale) { return locale; }
void releaseViews() {}
bool readProxyCredentials(QString &, QString &) { return false; }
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
    void the_first_view_loads_the_module_once() {
        QVERIFY(SearchPanel::loadWebView());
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
