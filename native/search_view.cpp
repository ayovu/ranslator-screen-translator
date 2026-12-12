// The Search area results panel's web view: Qt WebEngine (built with RANSLATOR_WEBENGINE).
//
// One persistent profile for every panel page, created on the first search: cookies (a consent
// choice), cache and history live under <data>/ranslator/web and <cache>/ranslator/web, apart
// from any browser. Its user agent reads as Chrome on a phone, so engines send the layout that
// fits the panel, and it asks for pages in the interface language. Nothing here is created at
// startup, so no web engine process runs until the user searches; on Linux this file is a module
// that is not even loaded before (search_view.hpp).
#include "search_view.hpp"
#include "i18n.hpp"

#include <QAuthenticator>
#include <QCoreApplication>
#include <QDir>
#include <QNetworkCookie>
#include <QPointer>
#include <QSet>
#include <QStandardPaths>
#include <QWebEngineCookieStore>
#include <QWebEngineDownloadRequest>
#include <QWebEngineHistory>
#include <QWebEngineHttpRequest>
#include <QWebEngineLoadingInfo>
#include <QWebEngineNewWindowRequest>
#include <QWebEnginePage>
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineSettings>
#include <QWebEngineView>
#include <QtWebEngineCore/qtwebenginecoreversion.h>
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 8, 0)
#include <QWebEngineClientHints>
#include <QWebEnginePermission>
#endif
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 9, 0)
#include <QWebEngineProfileBuilder>
#endif

namespace SearchPanel {
namespace {
QPointer<QWebEngineProfile> shared;
// Cookie names and domains the profile holds, so a search can tell whether Google has been
// visited before. Values are never kept.
QSet<QPair<QString, QString>> &cookies() {
    static QSet<QPair<QString, QString>> known;
    return known;
}

QWebEngineProfile *profile() {
    if (shared)
        return shared;
    const QString name = QStringLiteral("ranslator-search");
    constexpr int cacheSize = 64 * 1024 * 1024;
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    // The builder sets the paths before the profile opens anything, so no default
    // <data>/Ranslator/ranslator/QtWebEngine directory appears. Pages get no camera, location
    // or notifications, and nothing of that is remembered.
    QWebEngineProfileBuilder builder;
    builder.setPersistentStoragePath(webStoragePath())
        .setCachePath(webCachePath())
        .setPersistentCookiesPolicy(QWebEngineProfile::ForcePersistentCookies)
        .setHttpCacheType(QWebEngineProfile::DiskHttpCache)
        .setHttpCacheMaximumSize(cacheSize)
        .setPersistentPermissionsPolicy(
            QWebEngineProfile::PersistentPermissionsPolicy::AskEveryTime);
    auto *created = builder.createProfile(name, qApp);
#else
    auto *created = new QWebEngineProfile(name, qApp);
    created->setPersistentStoragePath(webStoragePath());
    created->setCachePath(webCachePath());
    created->setPersistentCookiesPolicy(QWebEngineProfile::ForcePersistentCookies);
    created->setHttpCacheType(QWebEngineProfile::DiskHttpCache);
    created->setHttpCacheMaximumSize(cacheSize);
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    created->setPersistentPermissionsPolicy(
        QWebEngineProfile::PersistentPermissionsPolicy::AskEveryTime);
#endif
#endif
    created->setHttpUserAgent(phoneUserAgent(created->httpUserAgent()));
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // Client hints say the same, or engines that read them (Google) send the desktop layout.
    created->clientHints()->setIsMobile(true);
    created->clientHints()->setPlatform(QStringLiteral("Android"));
    created->clientHints()->setPlatformVersion(QStringLiteral("10.0.0"));
#endif
    created->setHttpAcceptLanguage(acceptLanguage(I18n::interfaceLanguage()));
    created->setSpellCheckEnabled(false);
    auto *store = created->cookieStore();
    QObject::connect(store, &QWebEngineCookieStore::cookieAdded, created,
                     [](const QNetworkCookie &cookie) {
                         cookies().insert({QString::fromLatin1(cookie.name()), cookie.domain()});
                     });
    QObject::connect(store, &QWebEngineCookieStore::cookieRemoved, created,
                     [](const QNetworkCookie &cookie) {
                         cookies().remove({QString::fromLatin1(cookie.name()), cookie.domain()});
                     });
    store->loadAllCookies();
    // On quit the panels' pages and then the profile go while the web engine still runs, so
    // cookies and cache reach the disk and its GPU thread stops before the process exits.
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, created, [] {
        releaseViews();
        delete shared.data();
    });
    shared = created;
    return created;
}

class WebView;
class Page final : public QWebEnginePage {
    WebView *owner;

  protected:
    bool acceptNavigationRequest(const QUrl &url, NavigationType type, bool mainFrame) override;
    QWebEnginePage *createWindow(WebWindowType) override { return nullptr; }

  public:
    Page(QWebEngineProfile *profile, QObject *parent, WebView *view)
        : QWebEnginePage(profile, parent), owner(view) {}
};

class WebView final : public View {
    QPointer<QWebEngineView> view;
    QPointer<Page> page;

  public:
    explicit WebView(QWidget *parent) {
        auto *engine = profile();
        view = new QWebEngineView(parent);
        view->setContextMenuPolicy(Qt::DefaultContextMenu);
        page = new Page(engine, view, this);
        auto *settings = page->settings();
        settings->setAttribute(QWebEngineSettings::FullScreenSupportEnabled, false);
        settings->setAttribute(QWebEngineSettings::ScreenCaptureEnabled, false);
        settings->setAttribute(QWebEngineSettings::PluginsEnabled, false);
        settings->setAttribute(QWebEngineSettings::PdfViewerEnabled, false);
        settings->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls, false);
        settings->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, false);
        settings->setAttribute(QWebEngineSettings::NavigateOnDropEnabled, false);
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        // Phones have touch events; the page sees the same as it would on one.
        settings->setAttribute(QWebEngineSettings::TouchEventsApiEnabled, true);
#endif
        view->setPage(page);
        QObject::connect(page, &QWebEnginePage::urlChanged, view, [this](const QUrl &url) {
            if (urlChanged)
                urlChanged(url);
        });
        QObject::connect(page, &QWebEnginePage::loadStarted, view, [this] {
            if (loadStarted)
                loadStarted();
        });
        QObject::connect(page, &QWebEnginePage::loadProgress, view, [this](int percent) {
            if (loadProgress)
                loadProgress(percent);
        });
        QObject::connect(
            page, &QWebEnginePage::loadingChanged, view, [this](const QWebEngineLoadingInfo &info) {
                if (!loadFinished)
                    return;
                if (info.status() == QWebEngineLoadingInfo::LoadSucceededStatus)
                    return loadFinished(true);
                if (info.status() != QWebEngineLoadingInfo::LoadFailedStatus)
                    return; // Started, or stopped by the panel.
                // An HTTP error page has content to show (Google's "unusual
                // traffic" page answers 429). A navigation that was refused or
                // replaced by another ends as ERR_ABORTED: no page was lost.
                if (info.errorDomain() == QWebEngineLoadingInfo::HttpStatusCodeDomain) {
                    if (info.errorCode() >= 500 && serverError)
                        serverError(info.errorCode());
                    return loadFinished(true);
                }
                constexpr int aborted = -3;
                if (info.errorCode() == aborted)
                    return;
                loadFinished(false);
            });
        QObject::connect(page, &QWebEnginePage::newWindowRequested, view,
                         [this](QWebEngineNewWindowRequest &request) {
                             if (newWindowRequested)
                                 newWindowRequested(request.requestedUrl());
                         });
        QObject::connect(page, &QWebEnginePage::proxyAuthenticationRequired, view,
                         [](const QUrl &, QAuthenticator *auth, const QString &) {
                             QString user, pass;
                             if (auth && readProxyCredentials(user, pass)) {
                                 auth->setUser(user);
                                 auth->setPassword(pass);
                                 pass.fill(QChar(0));
                             }
                         });
        QObject::connect(page, &QWebEnginePage::renderProcessTerminated, view,
                         [this](QWebEnginePage::RenderProcessTerminationStatus status, int) {
                             if (status != QWebEnginePage::NormalTerminationStatus && crashed)
                                 crashed();
                         });
#if QTWEBENGINECORE_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        QObject::connect(page, &QWebEnginePage::permissionRequested, view,
                         [](QWebEnginePermission permission) { permission.deny(); });
#endif
        QObject::connect(engine, &QWebEngineProfile::downloadRequested, view,
                         [this](QWebEngineDownloadRequest *download) {
                             if (download->page() != page)
                                 return;
                             const auto url = download->url();
                             download->cancel();
                             if (downloadRequested)
                                 downloadRequested(url);
                         });
    }
    ~WebView() override {
        // The page is going away: nothing it set may run while the page is torn down. The
        // page is the view's child and goes with it, ending its renderer.
        navigationRequested = nullptr;
        navigationDecided = nullptr;
        newWindowRequested = downloadRequested = urlChanged = nullptr;
        loadStarted = crashed = nullptr;
        loadProgress = nullptr;
        loadFinished = nullptr;
        delete view.data();
    }
    bool navigation(const QUrl &url, bool mainFrame, bool userInitiated) {
        if (navigationDecided)
            return navigationDecided(url, mainFrame, userInitiated);
        return !navigationRequested || navigationRequested(url, mainFrame);
    }
    QWidget *widget() override { return view; }
    void load(const QUrl &url) override { page->load(url); }
    void stop() override { page->triggerAction(QWebEnginePage::Stop); }
    void post(const Request &request) override {
        QWebEngineHttpRequest http(request.url, QWebEngineHttpRequest::Post);
        http.setHeader("Content-Type", request.contentType);
        http.setPostData(request.body);
        page->load(http);
    }
    void run(const QString &script, std::function<void(const QVariant &)> done) override {
        QPointer<Page> guard = page;
        page->runJavaScript(script, QWebEngineScript::ApplicationWorld,
                            [guard, done](const QVariant &result) {
                                if (guard && done)
                                    done(result);
                            });
    }
    QUrl url() const override { return page ? page->url() : QUrl(); }
    QList<QUrl> historyUrls() const override {
        QList<QUrl> urls;
        if (page)
            for (const auto &item : page->history()->items())
                urls << item.url();
        return urls;
    }
    int historyIndex() const override { return page ? page->history()->currentItemIndex() : -1; }
    void goTo(int index) override {
        auto *history = page ? page->history() : nullptr;
        if (history && index >= 0 && index < history->count() &&
            index != history->currentItemIndex())
            history->goToItem(history->itemAt(index));
    }
    void reload() override { page->triggerAction(QWebEnginePage::Reload); }
    void clearHistory() override { page->history()->clear(); }
    QStringList cookieDomains(const QString &name) const override {
        QStringList domains;
        for (const auto &[cookie, domain] : cookies())
            if (cookie == name)
                domains << domain;
        return domains;
    }
};

bool Page::acceptNavigationRequest(const QUrl &url, NavigationType type, bool mainFrame) {
    const bool userInitiated = type == QWebEnginePage::NavigationTypeLinkClicked;
    return owner->navigation(url, mainFrame, userInitiated);
}

} // namespace

View *createWebView(QWidget *parent) { return new WebView(parent); }
void clearWebData() {
    if (shared) {
        // In use this session: clear through the engine, which owns the files.
        shared->cookieStore()->deleteAllCookies();
        shared->clearHttpCache();
        shared->clearAllVisitedLinks();
        cookies().clear();
        return;
    }
    // Not loaded: the files can simply go, without starting the web engine.
    QDir(webStoragePath()).removeRecursively();
    QDir(webCachePath()).removeRecursively();
}
#ifndef RANSLATOR_SEARCH_VIEW_MODULE
std::function<View *(QWidget *)> createView = createWebView;
std::function<void()> clearData = clearWebData;
#endif
} // namespace SearchPanel
