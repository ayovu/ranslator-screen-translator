#pragma once
// Search area results inside the overlay, like Circle to Search on a phone. After Search image
// the frozen screen and the selection stay; a panel in the overlay's glass material opens beside
// the selection (a side panel on wide screens, a bottom sheet on narrow ones) and shows the
// engine's own page. The panel can be dragged by its header to the left, the right or the bottom,
// and collapsed to a tab on its edge. Every search, also of another area selected while the panel
// is open, becomes a result chip with a thumbnail in a row that scrolls; switching keeps each
// page, and at most `livePages` pages stay loaded (only the current one once nobody has seen the
// panel for a minute: `idleRelease`). In builds with Qt WebEngine
// (RANSLATOR_WEBENGINE) the page runs in a web view with a persistent profile of its own
// (<data>/ranslator/web): Google Lens, Bing and TinEye keep their results with the client that
// uploaded the image, so the page uploads it itself; Yandex is uploaded by the Rust core and its
// results URL loads in the panel. Links to other sites open in the default browser. Each stage has
// a timeout, so the panel always ends in a page or in a state that names the problem and offers
// Retry and another engine. Without WebEngine nothing here shows and Search image opens the browser
// as before. See docs/design/visual-search.md.
#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QList>
#include <QPixmap>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QWidget>
#include <functional>
#include <memory>

namespace SearchPanel {

// Image search engines in the order the interface lists them. Brand names are not translated.
struct Engine {
    QString id, name;
};
QList<Engine> engines();
QString engineName(const QString &id);

// Decisions, free of WebEngine so that every build tests them.

// Whether Search image shows `engine`'s results in the panel: the build has WebEngine
// (`built`), "Show results in Ranslator" (`results_in_app` in the modes.visual_search
// `options`, default on) is set, and the panel knows the engine.
bool shouldUse(bool built, const QJsonObject &options, const QString &engine);
// True when `host` belongs to `engine`'s own site, whose pages stay in the panel: Google
// (google.<tld>, www.google.<tld>, lens.google.com, consent.google.<tld>), Bing (*.bing.com),
// Yandex (yandex.<tld>, its subdomains, ya.ru) and TinEye (tineye.com).
bool engineHost(const QString &engine, const QString &host);
// Whether `engine`'s results URL opens in another browser or session (Bing, Yandex). Google
// Lens and TinEye results belong to the client that uploaded the image; they are searched again.
bool movable(const QString &engine);

enum class Route {
    Stay,    // Loads in the panel.
    Browser, // Opens in the default browser; the panel keeps its page.
    Refuse,  // Neither (data:, file:, view-source:, …).
};
struct Decision {
    Route route = Route::Refuse;
    // For Route::Browser: what the browser opens. A Google /url?q= redirector opens its target;
    // its /goto redirector, which carries no plain URL, opens as it is.
    QUrl url;
};
// A navigation of the page. Subframes (a Cloudflare check, a consent frame) stay; main-frame
// navigations stay on the engine's own site, and user-initiated links go to the browser.
// Automatic redirects (`userInitiated == false`) never open the external browser or close the
// overlay: known engine SSO/captcha redirects stay in the panel and unknown ones are refused.
Decision navigation(const QString &engine, const QUrl &url, bool mainFrame,
                    bool userInitiated = true);
// target=_blank links and window.open(): always the browser.
Decision newWindow(const QString &engine, const QUrl &url);

// What stands between the upload and the results. The user handles it; the panel only says so.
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
// The Bing visual search upload its own page sends: a multipart POST of `imageBin`, the image
// in base64. Bing ties the results to the session that uploaded the image, so the panel's page
// sends it itself instead of the Rust core.
Request bingUpload(const QByteArray &png, const QByteArray &boundary);
// Bing's Images start page (no search) or Yandex's image upload page (no image searched): what
// the engine shows instead of results it does not give.
bool startPage(const QString &engine, const QUrl &url);
// Accept-Language for the interface language, such as "pt-BR,pt;q=0.9,en;q=0.8".
QString acceptLanguage(const QString &locale);
// The profile's user agent without the "QtWebEngine/x.y.z" token, so it reads as Chrome.
QString browserUserAgent(const QString &agent);
// The same as Chrome on an Android phone. The panel is about as wide as a phone held sideways,
// narrower than the desktop layouts of Bing and Yandex: with it engines send the layout they
// make for phones, which fits the panel without scrolling sideways, as Circle to Search does.
QString phoneUserAgent(const QString &agent);
// The engine's own page where a copied image is pasted with Ctrl+V (the browser flow; see
// paste_url in src/modes/visual_search.rs).
QUrl pasteUrl(const QString &engine);
// The overlay's edge the panel sits on. Auto is the default: a side panel opposite the
// selection on wide screens, a bottom sheet on narrow ones.
enum class Dock { Auto, Left, Right, Bottom };
// The edge chosen by dragging the panel's header or with its Move button, kept for this session
// (not in the config). Auto until the user chooses.
extern Dock dock;
// Whether a panel fits on `edge` of an overlay of `overlay` size and still leaves `keep` (the
// overlay's toolbar at its most compact) room beside it. The bottom always fits.
bool fits(QSize overlay, Dock edge, QSize keep = {});
// Where the panel sits in an overlay of `overlay` size. With Dock::Auto (or an edge that does
// not fit): a side panel when the overlay is wide enough to keep the selection visible beside
// it, and `keep` beside a panel of the smallest width; otherwise a bottom sheet. An automatic
// side panel goes to the right unless `selection` lies mostly in the right half.
struct Placement {
    QRect rect;
    bool side = true;
};
Placement placement(QSize overlay, const QRectF &selection, QSize keep = {},
                    Dock edge = Dock::Auto);
// The edge the panel's Move button goes to next: right → left → bottom → right, skipping
// edges that do not fit.
Dock nextDock(QSize overlay, Dock from, QSize keep = {});
// The edge a header dragged to `point` snaps to: the bottom from the lower third of the middle,
// otherwise the nearer side; only edges that fit.
Dock dropDock(QSize overlay, QPointF point, QSize keep = {});
// A collapsed panel: a slim tab on its edge of the overlay (`edge` Left, Right or Bottom).
QRect tabRect(QSize overlay, Dock edge);
// Sizes set by dragging the panel's handle, kept for this session as shares of the overlay: the
// bottom sheet's height and the side panel's width. 0 is the default size.
extern double sheetShare, sideShare;
// The shares a size set by hand stays within.
constexpr double minSheet = 0.3, maxSheet = 0.9, minSide = 0.3, maxSide = 0.7;
// The largest share for a panel (`side` or a bottom sheet) that still leaves `keep` (the
// overlay's toolbar) room beside it, within the ranges above.
double largestShare(QSize overlay, bool side, QSize keep = {});
// `at` with `share` of the overlay (its height for a bottom sheet, its width for a side panel),
// within the ranges above and leaving `keep` free; the edge along the overlay's border stays.
// 0 keeps the default size of `at`, made smaller where it would not leave `keep` free.
QRect resizedRect(QSize overlay, const Placement &at, double share, QSize keep = {});
// A square thumbnail of a searched area, `size` px wide with round corners: the whole picture,
// fitted and centred on a subtle backdrop for the `dark` or light theme, never cropped. Used by
// the panel's result chips and by History → Searches.
QPixmap thumbnail(const QImage &image, int size, qreal ratio, qreal corner, bool dark);
// Saves a search in History (Searches): a copy of `image` at most 512 px on its longer side
// goes to the Rust core with the engine, the results URL where it can be reopened and the
// `session` (the overlay's results, reopened together). Nothing is sent while "Keep translation
// history" is off.
void remember(const QImage &image, const QString &engine, const QUrl &url = {},
              const QString &session = {});

// The panel's web view. The real one wraps a QWebEngineView (search_view.cpp); tests inject a
// fake. The panel sets the callbacks.
class View {
  public:
    virtual ~View() = default;
    virtual QWidget *widget() = 0;
    virtual void load(const QUrl &url) = 0;
    virtual void post(const Request &request) = 0;
    // Stops a load in progress (a stage that took too long).
    virtual void stop() = 0;
    // Runs `script` in a world of its own, isolated from the page's scripts.
    virtual void run(const QString &script, std::function<void(const QVariant &)> done) = 0;
    virtual QUrl url() const = 0;
    // The page's session history: the URL of every entry and the current entry's index.
    virtual QList<QUrl> historyUrls() const = 0;
    virtual int historyIndex() const = 0;
    // Goes to the history entry at `index` (Back, Forward, the result's first page).
    virtual void goTo(int index) = 0;
    virtual void reload() = 0;
    // Forgets the pages before the current one, so Back stays with this search's engine.
    virtual void clearHistory() = 0;
    // Domains for which the profile holds a cookie called `name`.
    virtual QStringList cookieDomains(const QString &name) const = 0;

    // Return false to keep the page where it is.
    std::function<bool(const QUrl &url, bool mainFrame)> navigationRequested;
    std::function<bool(const QUrl &url, bool mainFrame, bool userInitiated)> navigationDecided;
    std::function<void(const QUrl &url)> newWindowRequested, downloadRequested, urlChanged;
    std::function<void()> loadStarted, crashed;
    std::function<void(int percent)> loadProgress;
    // `ok` is false when no page arrived (a network error); an HTTP error page with content,
    // such as Google's "unusual traffic" page (429), arrives with `ok` true. Navigations the
    // panel refused or replaced are not reported.
    std::function<void(bool ok)> loadFinished;
    // A main-frame page arrived with a server error (HTTP 5xx), just before loadFinished(true).
    std::function<void(int status)> serverError;
};
// Creates a view for the panel; empty in builds without WebEngine. Tests replace it.
extern std::function<View *(QWidget *parent)> createView;
// Deletes the profile's cookies, cache and history (Settings → Clear search data).
extern std::function<void()> clearData;
// Provides active proxy credentials to Qt WebEngine on demand (proxyAuthenticationRequired).
extern std::function<bool(QString &user, QString &password)> proxyCredentials;
bool readProxyCredentials(QString &user, QString &password);
// Whether this build can show results in the panel.
bool available();
// Set when the web view did not start because this system does not let Chromium keep web pages
// in its sandbox (search_view_loader.cpp); the panel then says so. Tests set it.
extern bool sandboxUnavailable;
// How long a stage (upload, loading a page, waiting for an upload box) may take before the
// panel shows an error instead of loading, in milliseconds. Tests shorten it.
extern int stageTimeout;
// How long a panel nobody sees (closed, or its overlay stepped aside for the browser)
// keeps the pages of its other results loaded, in milliseconds; then only the current result's
// page stays, and the others load again when chosen. Each page is a web renderer process of its
// own. Tests shorten it.
extern int idleRelease;
// Pages kept loaded; choosing an older result loads it again.
constexpr int livePages = 4;
// Results kept as chips in one overlay, for memory: beyond it the oldest goes, and the panel says
// so.
constexpr int maxResults = 50;

// What the panel shows for the current result.
enum class State {
    Loading, // Uploading or loading; a spinner that names the engine.
    Consent, // The engine's cookie dialog is on the page: the user answers it.
    Check,   // A robot check ("unusual traffic", Cloudflare): the user completes it.
    NetworkError,
    Unavailable, // The engine answered without results, or its page stopped working.
    NoView,      // No results view here (a build without Qt WebEngine, or it could not start):
                 // the browser shows the results.
    Showing,     // The results page.
};

// The results panel, a child of the Search area overlay.
class Panel : public QWidget {
  public:
    explicit Panel(QWidget *overlay);
    ~Panel() override;
    // Searches `image`, the overlay's selected `area`, with `engine` as a new result.
    void search(const QImage &image, const QString &engine, const QRectF &area);
    // Reopens a saved search ({id, engine, url, image, session}: the History entry): its results
    // URL where one is kept, otherwise its picture is searched again. `session_items`, the
    // History entries of the same session oldest first, come back as chips too; each loads
    // when it is chosen.
    void reopen(const QJsonObject &saved);
    // Rust → native replies (visual_search_url, visual_search_error) to the panel's uploads.
    // Returns true when the message was the panel's.
    bool receive(const QJsonObject &message);
    // Places the panel for the overlay's size; the side is chosen once, when it opens.
    void place();
    // The part of the overlay the panel leaves free for the selection and the toolbar.
    QRect freeArea() const;
    void present();
    void dismiss();
    int count() const;
    State state() const;
    QString engine() const;
    // The edge the panel is on (Left, Right or Bottom once placed).
    Dock edge() const;
    // Moves the panel to `edge` (remembered in `dock`); an edge that does not fit is ignored.
    void moveTo(Dock edge);
    // Collapses the panel to a tab on its edge, or expands it again. A collapsed panel leaves the
    // frozen screen under it free to select.
    void setCollapsed(bool collapsed);
    bool isCollapsed() const;
    // While the user draws a new selection: a panel over `area` collapses until the new search
    // opens it again (or restoreRoom(), when no area was selected).
    void makeRoom(const QRectF &area);
    void restoreRoom();
    // This overlay's session: saved with each search, so History reopens its results together.
    QString session() const;

    // The current result changed: the overlay highlights its area (empty for a reopened one).
    std::function<void(const QRectF &area)> currentChanged;
    // The panel was shown or hidden.
    std::function<void()> visibilityChanged;
    // A link or the results went to the browser: the overlay steps aside so the browser shows,
    // and keeps its results to come back to.
    std::function<void()> leave;
    // The user chose another engine for the current result in the panel.
    std::function<void(const QString &engine)> engineChanged;
    // The panel was resized with its handle.
    std::function<void()> sizeChanged;
    // The room the overlay's toolbar needs at least; a size set by hand leaves it free.
    std::function<QSize()> keepFree;

  protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    void hideEvent(QHideEvent *) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

  private:
    friend void releaseViews();
    struct Private;
    std::unique_ptr<Private> d;
};
// Deletes every panel's pages; the application calls it on quit, before the web profile goes.
void releaseViews();

} // namespace SearchPanel
