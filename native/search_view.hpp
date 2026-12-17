#pragma once
// The Search area results panel's web view (search_view.cpp, Qt WebEngine). On Linux it is built
// as a module of its own, embedded in Ranslator and loaded with the first search
// (search_view_loader.cpp): Ranslator itself does not link Qt WebEngine, so starting it and
// running it until the first search costs no WebEngine libraries. Elsewhere search_view.cpp is
// linked in and sets createView and clearData itself.
#include "search_panel.hpp"
#include <QDir>
#include <QStandardPaths>

namespace SearchPanel {
// Where the web profile keeps cookies and history, and its cache.
inline QString webStoragePath() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation))
        .filePath("ranslator/web");
}
inline QString webCachePath() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation))
        .filePath("ranslator/web");
}
// The web view (search_view.cpp).
View *createWebView(QWidget *parent);
// Deletes the profile's cookies, cache and history; without a profile in this session, only its
// files.
void clearWebData();
// Loads the module once; false when it could not be loaded (search_view_loader.cpp).
bool loadWebView();
// Why Chromium could not sandbox web pages here, or empty when it can or the sandbox is turned
// off (QTWEBENGINE_DISABLE_SANDBOX, --no-sandbox). Chromium stops the whole process when it
// cannot, so the module does not load then (search_view_loader.cpp).
QString sandboxProblem();
} // namespace SearchPanel

// What the module uses of Ranslator, and what it gives back. The module is built with Ranslator
// from the same sources, so both sides always agree on these.
struct SearchViewHost {
    QString (*phoneUserAgent)(const QString &agent);
    QString (*acceptLanguage)(const QString &locale);
    QString (*interfaceLanguage)();
    void (*releaseViews)();
    bool (*proxyCredentials)(QString &user, QString &password);
};
struct SearchViewModule {
    SearchPanel::View *(*create)(QWidget *parent) = nullptr;
    void (*clearData)() = nullptr;
};
// The module's one exported function.
using SearchViewInstall = void (*)(const SearchViewHost *host, SearchViewModule *module);
constexpr auto searchViewInstallSymbol = "ranslator_search_view_install";
