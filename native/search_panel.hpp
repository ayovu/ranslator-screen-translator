#pragma once
// Search area results in a Ranslator window ("Show results in Ranslator"), like Circle to Search
// on a phone. In builds with Qt WebEngine (RANSLATOR_WEBENGINE) the engine's own page runs in a
// web view with a persistent profile of its own (<data>/ranslator/web): Google Lens and TinEye
// keep their results with the client that uploaded the image, so the page uploads it itself.
// Bing and Yandex are still uploaded by the Rust core; their results URL loads in the window.
// Links to other sites open in the default browser. Without WebEngine nothing here is used and
// Search image opens the browser as before. See docs/design/visual-search.md.
#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QList>
#include <QPoint>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <functional>

class QScreen;
class QWidget;

namespace SearchPanel {

// Image search engines in the order the interface lists them. Brand names are not translated.
struct Engine {
    QString id, name;
};
QList<Engine> engines();
QString engineName(const QString &id);

// Decisions, free of WebEngine so that every build tests them.

// Whether Search image shows `engine`'s results in the window: the build has WebEngine
// (`built`), "Show results in Ranslator" (`results_in_app` in the modes.visual_search
// `options`, default on) is set, and the window knows the engine.
bool shouldUse(bool built, const QJsonObject &options, const QString &engine);
// True when `host` belongs to `engine`'s own site, whose pages stay in the window: Google
// (google.<tld>, www.google.<tld>, lens.google.com, consent.google.<tld>), Bing (*.bing.com),
// Yandex (yandex.<tld>, its subdomains, ya.ru) and TinEye (tineye.com).
bool engineHost(const QString &engine, const QString &host);

enum class Route {
    Stay,    // Loads in the window.
    Browser, // Opens in the default browser; the window keeps its page.
    Refuse,  // Neither (data:, file:, view-source:, …).
};
struct Decision {
    Route route = Route::Refuse;
    // For Route::Browser: what the browser opens. A Google /url?q= redirector opens its target;
    // its /goto redirector, which carries no plain URL, opens as it is.
    QUrl url;
};
// A navigation of the page. Subframes (a Cloudflare check, a consent frame) stay; main-frame
// navigations stay on the engine's own site and go to the browser everywhere else.
Decision navigation(const QString &engine, const QUrl &url, bool mainFrame);
// target=_blank links and window.open(): always the browser.
Decision newWindow(const QString &engine, const QUrl &url);

// What stands between the upload and the results. The user handles it; the window only says so.
enum class Blocker { None, Consent, Check };
// From the page's URL and the page probe's findings (probeScript()).
Blocker blocker(const QString &engine, const QUrl &url, const QJsonObject &probe = {});
// JavaScript that reports, as a JSON string, whether the page shows a consent dialog
// ("consent"), a robot check ("check") or a file input ("file").
QString probeScript();
// JavaScript that puts the PNG into the page's file input and announces the change, as a
// person choosing the file would. Returns "filled" or "missing".
QString fillScript(const QByteArray &png);

struct Request {
    QUrl url;
    QByteArray contentType, body;
};
// The Google Lens upload a browser's own form sends: a multipart POST of `encoded_image`.
// `language` is the interface language ("ru", "pt_BR"); Google answers in it, not in the
// language of the network's country.
Request lensUpload(const QByteArray &png, qint64 epochMsecs, const QByteArray &boundary,
                   const QString &language = {});
// Accept-Language for the interface language, such as "pt-BR,pt;q=0.9,en;q=0.8".
QString acceptLanguage(const QString &locale);
// The profile's user agent without the "QtWebEngine/x.y.z" token, so it reads as Chrome.
QString browserUserAgent(const QString &agent);
// Top-left corner for a window of `frame` size beside `selection`, inside `available`: right of
// the selection, else left of it, else over the screen's right edge.
QPoint placement(const QRect &available, const QSize &frame, const QRect &selection);
// The engine's own page where a copied image is pasted with Ctrl+V (the browser flow; see
// paste_url in src/modes/visual_search.rs).
QUrl pasteUrl(const QString &engine);

// The window's web view. The real one wraps a QWebEngineView (search_view.cpp); tests inject a
// fake. The window sets the callbacks.
class View {
  public:
    virtual ~View() = default;
    virtual QWidget *widget() = 0;
    virtual void load(const QUrl &url) = 0;
    virtual void post(const Request &request) = 0;
    // Runs `script` in a world of its own, isolated from the page's scripts.
    virtual void run(const QString &script, std::function<void(const QVariant &)> done) = 0;
    virtual QUrl url() const = 0;
    virtual bool canGoBack() const = 0;
    virtual void back() = 0;
    virtual void reload() = 0;
    // Forgets the pages before the current one, so Back stays with this search's engine.
    virtual void clearHistory() = 0;
    // Domains for which the profile holds a cookie called `name`.
    virtual QStringList cookieDomains(const QString &name) const = 0;

    // Return false to keep the page where it is.
    std::function<bool(const QUrl &url, bool mainFrame)> navigationRequested;
    std::function<void(const QUrl &url)> newWindowRequested, downloadRequested, urlChanged;
    std::function<void()> loadStarted, crashed;
    std::function<void(int percent)> loadProgress;
    std::function<void(bool ok)> loadFinished;
};
// Creates the view for the window; empty in builds without WebEngine. Tests replace it.
extern std::function<View *(QWidget *parent)> createView;
// Deletes the profile's cookies, cache and history (Settings → Clear search data).
extern std::function<void()> clearData;
// Whether this build can show results in the window.
bool available();

// Searches `image` with `engine` in the window, opening it if needed. `selection` is the
// searched area in global coordinates; the window opens beside it where the platform lets an
// application place windows.
void search(const QImage &image, const QString &engine, const QRect &selection = {},
            QScreen *screen = nullptr);
// Rust → native replies (visual_search_url, visual_search_error) to the window's own uploads.
// Returns true when the message was the window's.
bool receive(const QJsonObject &message);
// The open results window, if any.
QWidget *window();

} // namespace SearchPanel
