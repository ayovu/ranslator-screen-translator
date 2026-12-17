// Search area results inside the overlay; see search_panel.hpp. The panel itself is plain Qt
// Widgets, so every build compiles and tests it; only the web view (search_view.cpp) needs
// Qt WebEngine.
#include "search_panel.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"
#include "timing.hpp"
#include "visual_search.hpp"

#include <QAbstractButton>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QComboBox>
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QStackedLayout>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWindow>
#include <memory>
#include <vector>

namespace SearchPanel {
#ifndef HAVE_WEBENGINE
std::function<View *(QWidget *)> createView;
std::function<void()> clearData;
#endif
std::function<bool(QString &user, QString &password)> proxyCredentials;
bool readProxyCredentials(QString &user, QString &password) {
    return proxyCredentials && proxyCredentials(user, password);
}
int stageTimeout = 20000;
int idleRelease = 60000;

QList<Engine> engines() {
    return {{"google", QStringLiteral("Google Lens")},
            {"bing", QStringLiteral("Bing")},
            {"yandex", QStringLiteral("Yandex")},
            {"tineye", QStringLiteral("TinEye")}};
}
QString engineName(const QString &id) {
    for (const auto &engine : engines())
        if (engine.id == id)
            return engine.name;
    return engines().first().name;
}
static bool knownEngine(const QString &id) {
    for (const auto &engine : engines())
        if (engine.id == id)
            return true;
    return false;
}

bool shouldUse(bool, const QJsonObject &options, const QString &engine) {
    // The panel is always shown when results_in_app is enabled (default on), even in builds
    // without Qt WebEngine or when the web view fails to start, where it renders a state card
    // offering Open in browser and Try another engine instead of closing the overlay.
    return options["results_in_app"].toBool(true) && knownEngine(engine);
}
bool movable(const QString &engine) { return engine == "bing" || engine == "yandex"; }

namespace {
// "com", "de", "co.uk", "com.tr": the public suffixes a search engine's country sites use.
bool countrySuffix(const QString &suffix, bool threeLetters) {
    static const QRegularExpression two(
        QStringLiteral("^(?:com|[a-z]{2}|co\\.[a-z]{2}|com\\.[a-z]{2})$"));
    static const QRegularExpression three(
        QStringLiteral("^(?:com|[a-z]{2,3}|co\\.[a-z]{2}|com\\.[a-z]{2})$"));
    return (threeLetters ? three : two).match(suffix).hasMatch();
}
QString normalizedHost(const QString &host) {
    QString result = host.toLower();
    while (result.endsWith('.'))
        result.chop(1);
    return result;
}
} // namespace

bool engineHost(const QString &engine, const QString &rawHost) {
    const QString host = normalizedHost(rawHost);
    if (host.isEmpty())
        return false;
    if (engine == "google") {
        if (host == "lens.google.com")
            return true;
        QString site = host;
        for (const auto &prefix : {QStringLiteral("www."), QStringLiteral("consent.")})
            if (site.startsWith(prefix)) {
                site = site.mid(prefix.size());
                break;
            }
        return site.startsWith("google.") && countrySuffix(site.mid(7), false);
    }
    if (engine == "bing")
        return host == "bing.com" || host.endsWith(".bing.com");
    if (engine == "yandex") {
        if (host == "ya.ru" || host.endsWith(".ya.ru"))
            return true;
        const auto labels = host.split('.');
        for (int i = 0; i < labels.size(); ++i)
            if (labels[i] == "yandex")
                return countrySuffix(labels.mid(i + 1).join('.'), true);
        return false;
    }
    if (engine == "tineye")
        return host == "tineye.com" || host.endsWith(".tineye.com");
    return false;
}

static bool engineAuxiliaryHost(const QString &engine, const QString &rawHost) {
    const QString host = normalizedHost(rawHost);
    if (engine == "yandex")
        return host == "dzen.ru" || host.endsWith(".dzen.ru") || host == "yandex.net" ||
               host.endsWith(".yandex.net") || host == "smartcaptcha.yandexcloud.net" ||
               host.endsWith(".yandexcloud.net");
    if (engine == "bing")
        return host == "login.live.com" || host == "login.microsoftonline.com";
    return false;
}

Decision navigation(const QString &engine, const QUrl &url, bool mainFrame, bool userInitiated) {
    // Frames inside the page (a Cloudflare check, a consent dialog, embedded results) belong to
    // it; only where the page itself goes is decided here.
    if (!mainFrame)
        return {Route::Stay, {}};
    const QString scheme = url.scheme().toLower();
    if (scheme == "about")
        return {Route::Stay, {}};
    if (scheme == "mailto" || scheme == "tel")
        return userInitiated ? Decision{Route::Browser, url} : Decision{Route::Refuse, {}};
    if (scheme != "https" && scheme != "http")
        return {Route::Refuse, {}};
    const QString path = url.path();
    if (engine == "google" && engineHost(engine, url.host()) &&
        (path == "/url" || path == "/goto")) {
        if (!userInitiated)
            return {Route::Refuse, {}};
        // Google's redirectors: the browser opens the target itself, not Google's notice page.
        const QUrlQuery query(url);
        for (const auto &key : {QStringLiteral("q"), QStringLiteral("url")}) {
            const QUrl target(query.queryItemValue(key, QUrl::FullyDecoded));
            const auto targetScheme = target.scheme().toLower();
            if (target.isValid() && !target.host().isEmpty() &&
                (targetScheme == "https" || targetScheme == "http"))
                return {Route::Browser, target};
        }
        return {Route::Browser, url};
    }
    // Click trackers that redirect to the result: the browser follows them on user clicks.
    if ((engine == "bing" && path.startsWith("/ck/")) ||
        (engine == "yandex" && path.startsWith("/clck/")))
        return userInitiated ? Decision{Route::Browser, url} : Decision{Route::Refuse, {}};
    if (engineHost(engine, url.host()))
        return {Route::Stay, {}};
    // Automatic redirects during page load (e.g. Yandex SSO/captcha sync or Bing login redirect)
    // must never hijack the external browser or hide the overlay.
    if (!userInitiated) {
        if (engineAuxiliaryHost(engine, url.host()))
            return {Route::Stay, {}};
        return {Route::Refuse, {}};
    }
    return {Route::Browser, url};
}

Decision newWindow(const QString &engine, const QUrl &url) {
    auto decision = navigation(engine, url, true);
    if (decision.route == Route::Stay) {
        const QString scheme = url.scheme().toLower();
        if (scheme != "https" && scheme != "http")
            return {Route::Refuse, {}};
        return {Route::Browser, url};
    }
    return decision;
}

Blocker blocker(const QString &engine, const QUrl &url, const QJsonObject &probe) {
    const QString host = normalizedHost(url.host());
    const QString path = url.path();
    if (host.startsWith("consent.") || probe["consent"].toBool())
        return Blocker::Consent;
    if (engine == "google" && engineHost(engine, host) && path.startsWith("/sorry"))
        return Blocker::Check;
    if (engine == "yandex" &&
        (path.contains("showcaptcha") || path.contains("checkcaptcha") ||
         host == "smartcaptcha.yandexcloud.net"))
        return Blocker::Check;
    if (probe["check"].toBool())
        return Blocker::Check;
    return Blocker::None;
}

QString probeScript() {
    return QStringLiteral(R"JS((() => {
  const q = s => document.querySelector(s);
  const shown = s => [...document.querySelectorAll(s)].some(e => e.getClientRects().length > 0);
  const title = (document.title || '').toLowerCase();
  return JSON.stringify({
    // Google's cookie dialog ("Reject all", "Accept all"), or a consent form or frame.
    consent: shown('#W0wltc, #L2AGLb, form[action*="consent.google."], ' +
                   'form[action*="consent.yandex."], iframe[src*="consent.google."]'),
    check: /just a moment|checking your browser|attention required/.test(title) ||
      !!q('#challenge-form, #challenge-running, #challenge-stage, #cf-challenge-running, ' +
          'iframe[src*="challenges.cloudflare.com"], form#captcha-form, .g-recaptcha, ' +
          '.CheckboxCaptcha, .AdvancedCaptcha, form[action*="checkcaptcha"]'),
    file: !!q('input[type=file]')
  });
})())JS");
}

QString fillScript(const QByteArray &png) {
    return QStringLiteral(R"JS((() => {
  const input = document.querySelector('input[type=file]');
  if (!input) return 'missing';
  const bytes = atob('%1');
  const data = new Uint8Array(bytes.length);
  for (let i = 0; i < bytes.length; i++) data[i] = bytes.charCodeAt(i);
  const transfer = new DataTransfer();
  transfer.items.add(new File([data], 'image.png', {type: 'image/png'}));
  input.files = transfer.files;
  input.dispatchEvent(new Event('input', {bubbles: true}));
  input.dispatchEvent(new Event('change', {bubbles: true}));
  return 'filled';
})())JS")
        .arg(QString::fromLatin1(png.toBase64()));
}

Request lensUpload(const QByteArray &png, qint64 epochMsecs, const QByteArray &boundary,
                   const QString &language) {
    Request request;
    request.url =
        QUrl("https://lens.google.com/upload?ep=ccm&s=&st=" + QString::number(epochMsecs) +
             "&hl=" + acceptLanguage(language).section(',', 0, 0));
    request.contentType = "multipart/form-data; boundary=" + boundary;
    request.body = "--" + boundary +
                   "\r\nContent-Disposition: form-data; name=\"encoded_image\"; "
                   "filename=\"image.png\"\r\nContent-Type: image/png\r\n\r\n" +
                   png + "\r\n--" + boundary + "--\r\n";
    return request;
}

Request bingUpload(const QByteArray &png, const QByteArray &boundary) {
    Request request;
    request.url = QUrl("https://www.bing.com/images/search?view=detailv2&iss=sbiupload&FORM=SBIHMP");
    request.contentType = "multipart/form-data; boundary=" + boundary;
    request.body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"imageBin\"\r\n\r\n" +
                   png.toBase64() + "\r\n--" + boundary + "--\r\n";
    return request;
}

bool startPage(const QString &engine, const QUrl &url) {
    if (!engineHost(engine, url.host()))
        return false;
    const QString path = url.path();
    const QUrlQuery query(url);
    if (engine == "bing")
        return (path == "/images" || path == "/images/") && !query.hasQueryItem("q");
    // Yandex: an Images page that names no image (cbir_id, url) and no text, such as the upload
    // page /images/touch/ that a results link it no longer knows leads to.
    if (engine == "yandex")
        return path.startsWith("/images") && !query.hasQueryItem("cbir_id") &&
               !query.hasQueryItem("url") && !query.hasQueryItem("text");
    return false;
}

QString acceptLanguage(const QString &locale) {
    QString tag = locale.trimmed();
    tag.replace('_', '-');
    if (tag.isEmpty() || tag == "C" || tag == "POSIX")
        tag = "en";
    QStringList languages{tag};
    const QString primary = tag.section('-', 0, 0).toLower();
    if (primary != tag)
        languages << primary;
    if (primary != "en")
        languages << "en";
    QStringList weighted;
    for (int i = 0; i < languages.size(); ++i)
        weighted << (i == 0 ? languages[i] : QString("%1;q=0.%2").arg(languages[i]).arg(10 - i));
    return weighted.join(',');
}

QString browserUserAgent(const QString &agent) {
    static const QRegularExpression token(QStringLiteral("\\s*QtWebEngine/\\S+"));
    return QString(agent).remove(token).simplified();
}

QString phoneUserAgent(const QString &agent) {
    QString result = browserUserAgent(agent);
    // Chrome on Android names no device ("K") since its user agent reduction.
    static const QRegularExpression platform(QStringLiteral("\\([^)]*\\)"));
    const auto match = platform.match(result);
    if (match.hasMatch())
        result.replace(match.capturedStart(), match.capturedLength(),
                       QStringLiteral("(Linux; Android 10; K)"));
    static const QRegularExpression safari(QStringLiteral("(?<!Mobile )Safari/"));
    result.replace(safari, QStringLiteral("Mobile Safari/"));
    return result;
}

QUrl pasteUrl(const QString &engine) {
    if (engine == "bing")
        return QUrl("https://www.bing.com/images");
    if (engine == "yandex")
        return QUrl("https://yandex.com/images/");
    if (engine == "tineye")
        return QUrl("https://tineye.com/");
    return QUrl("https://www.google.com/?olud");
}

namespace {
// The share of the overlay a panel may take and still leave `keep` (the toolbar) room beside it,
// before the limits: the panel's 12 px margin, the free part's 8 px gap and the toolbar's 8 px
// on both sides. Negative when the toolbar is wider (or taller) than the overlay.
double roomShare(QSize overlay, bool side, QSize keep) {
    const int extent = side ? overlay.width() : overlay.height();
    const int room = side ? keep.width() : keep.height();
    return (extent - 36 - room) / double(extent);
}
} // namespace

Dock dock = Dock::Auto;

bool fits(QSize overlay, Dock edge, QSize keep) {
    if (edge != Dock::Left && edge != Dock::Right)
        return true;
    // A side panel of the smallest width must leave the toolbar room beside it; a sheet leaves
    // it a full row.
    return overlay.width() >= 700 &&
           (keep.width() <= 0 || roomShare(overlay, true, keep) >= minSide);
}

Placement placement(QSize overlay, const QRectF &selection, QSize keep, Dock edge) {
    constexpr int margin = 12;
    Placement result;
    if (!fits(overlay, edge, keep))
        edge = Dock::Auto;
    bool left = edge == Dock::Left;
    if (edge == Dock::Auto) {
        // Beside the selection when the screen is wide enough for both, as on a tablet in
        // landscape; under it, as a bottom sheet, on narrow or portrait screens.
        result.side = overlay.width() >= 1100 && overlay.width() >= overlay.height() &&
                      fits(overlay, Dock::Right, keep);
        left = selection.isValid() && selection.center().x() > overlay.width() / 2.0;
    } else {
        result.side = edge != Dock::Bottom;
    }
    if (result.side) {
        // Engines lay their results out for at least about 600 px.
        const int width = std::clamp(int(overlay.width() * 0.4), 400, 680);
        result.rect = QRect(left ? margin : overlay.width() - margin - width, margin, width,
                            overlay.height() - 2 * margin);
    } else {
        const int height = std::clamp(int(overlay.height() * 0.6), std::min(300, overlay.height()),
                                      std::max(300, overlay.height() - 140));
        result.rect =
            QRect(margin, overlay.height() - margin - height, overlay.width() - 2 * margin, height);
    }
    return result;
}

Dock nextDock(QSize overlay, Dock from, QSize keep) {
    const QList<Dock> order{Dock::Right, Dock::Left, Dock::Bottom};
    const int at = std::max(0, int(order.indexOf(from)));
    for (int step = 1; step < order.size(); ++step) {
        const Dock next = order[(at + step) % order.size()];
        if (fits(overlay, next, keep))
            return next;
    }
    return from;
}

Dock dropDock(QSize overlay, QPointF point, QSize keep) {
    if (!fits(overlay, Dock::Left, keep) || overlay.isEmpty())
        return Dock::Bottom;
    const double x = point.x() / overlay.width(), y = point.y() / overlay.height();
    if (y > 2.0 / 3 && x > 0.25 && x < 0.75)
        return Dock::Bottom;
    return x < 0.5 ? Dock::Left : Dock::Right;
}

QRect tabRect(QSize overlay, Dock edge) {
    constexpr int margin = 12, thick = 56, length = 148;
    if (edge != Dock::Left && edge != Dock::Right)
        return QRect((overlay.width() - length) / 2, overlay.height() - margin - thick, length,
                     thick);
    const int height = std::min(length, std::max(thick, overlay.height() - 2 * margin));
    return QRect(edge == Dock::Left ? margin : overlay.width() - margin - thick,
                 (overlay.height() - height) / 2, thick, height);
}

double sheetShare = 0, sideShare = 0;

double largestShare(QSize overlay, bool side, QSize keep) {
    const int extent = side ? overlay.width() : overlay.height();
    const int room = side ? keep.width() : keep.height();
    const double least = side ? minSide : minSheet, most = side ? maxSide : maxSheet;
    if (extent <= 0 || room <= 0)
        return most;
    return std::clamp(roomShare(overlay, side, keep), least, most);
}

QRect resizedRect(QSize overlay, const Placement &at, double share, QSize keep) {
    const int extent = at.side ? overlay.width() : overlay.height();
    if (at.rect.isEmpty() || extent <= 0)
        return at.rect;
    const double largest = largestShare(overlay, at.side, keep);
    // A size set by hand stays within the limits. The default size only becomes smaller, where
    // it would cover the toolbar's room (a side panel on a screen not much wider than 1100 px).
    const int size =
        share > 0
            ? qRound(extent * std::clamp(share, at.side ? minSide : minSheet, largest))
            : std::min(at.side ? at.rect.width() : at.rect.height(), qRound(extent * largest));
    QRect rect = at.rect;
    if (at.side) {
        if (rect.center().x() < overlay.width() / 2)
            rect.setWidth(size);
        else
            rect.setLeft(rect.right() + 1 - size);
    } else {
        rect.setTop(rect.bottom() + 1 - size);
    }
    return rect;
}

void remember(const QImage &image, const QString &engine, const QUrl &url, const QString &session) {
    const auto &host = Modes::host();
    if (!host.send || image.isNull() || !knownEngine(engine))
        return;
    // "Keep translation history" covers searches too; nothing is written while it is off.
    if (host.config && !host.config()["history"].toObject()["enabled"].toBool(true))
        return;
    QImage picture = image;
    if (std::max(picture.width(), picture.height()) > 512)
        picture = picture.scaled(512, 512, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    const QString directory =
        host.temporaryDirectory ? host.temporaryDirectory() : QDir::tempPath();
    // The Rust core moves the file into the history, or deletes it.
    const QString path = QDir(directory).filePath(
        "visual-search-history-" + QUuid::createUuid().toString(QUuid::Id128) + ".png");
    if (!picture.save(path, "PNG"))
        return;
    host.send({{"type", "history_search"},
               {"path", path},
               {"engine", engine},
               {"url", movable(engine) ? url.toString(QUrl::FullyEncoded) : QString()},
               {"session", session}});
}

QPixmap thumbnail(const QImage &image, int size, qreal ratio, qreal corner, bool dark) {
    QPixmap tile(QSize(size, size) * ratio);
    tile.setDevicePixelRatio(ratio);
    tile.fill(Qt::transparent);
    QPainter p(&tile);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath clip;
    const QRectF box(0, 0, size, size);
    clip.addRoundedRect(box, corner, corner);
    p.setClipPath(clip);
    // A wide or tall area keeps its edges: it is letterboxed on a quiet backdrop, as a photo
    // viewer shows it, instead of cut to a square ("I To" of "Eiffel Tower").
    p.fillRect(box, dark ? QColor(255, 255, 255, 22) : QColor(0, 0, 0, 14));
    if (!image.isNull()) {
        const auto fitted =
            image.scaled(QSize(size, size) * ratio, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        const QSizeF shown = QSizeF(fitted.size()) / ratio;
        p.drawImage(QRectF((size - shown.width()) / 2, (size - shown.height()) / 2, shown.width(),
                           shown.height()),
                    fitted);
    }
    return tile;
}

bool available() { return static_cast<bool>(createView); }
bool sandboxUnavailable = false;

namespace {
// While a consent dialog or robot check is on the page, or TinEye's upload box has not come
// yet, the page is read again this often.
constexpr int pollInterval = 700;
// Transparent margin around the panel body for its soft shadow.
constexpr int shadow = 14;
constexpr qreal radius = 22;
constexpr int chipSize = 40;
int nextRequest = 0;

// Where a result's search is: uploading through the Rust core (Yandex), opening Google first
// so the user can answer its consent dialog, the Lens or Bing upload sent from the page, waiting
// for TinEye's upload box, the image given to it, loading a results URL, results showing, or
// failed.
enum class Stage {
    Idle,
    Uploading,
    WarmUp,
    Posted,
    WaitingForInput,
    Filled,
    Loading,
    Showing,
    Failed
};

// The panel's handle: dragging it resizes the panel, a double-click switches between the default
// and the largest size.
class Grip final : public QWidget {
  public:
    explicit Grip(QWidget *parent) : QWidget(parent) {
        setObjectName("searchPanelGrip");
        setAttribute(Qt::WA_NoMousePropagation);
        setToolTip(UiText::tr("Drag to resize · Double-click to enlarge or restore"));
        setAccessibleName(toolTip());
    }
    // `start` when a drag begins; then the pointer's way since then.
    std::function<void(QPoint moved, bool start)> dragged;
    std::function<void()> toggled;

  protected:
    void mousePressEvent(QMouseEvent *event) override {
        event->accept();
        if (event->button() != Qt::LeftButton)
            return;
        origin = event->globalPosition().toPoint();
        pressed = true;
        if (dragged)
            dragged({}, true);
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        event->accept();
        if (pressed && dragged)
            dragged(event->globalPosition().toPoint() - origin, false);
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        event->accept();
        pressed = false;
    }
    void mouseDoubleClickEvent(QMouseEvent *event) override {
        event->accept();
        if (event->button() == Qt::LeftButton && toggled)
            toggled();
    }

  private:
    QPoint origin;
    bool pressed = false;
};

// A result as a round-cornered thumbnail. The current one has an accent ring; a small dot says
// that it is loading (accent), waits for the user (amber) or failed (red). Hovered, it shows a
// close mark in that corner; Delete does the same from the keyboard.
class ResultChip final : public QAbstractButton {
    bool closing = false;
    bool watching = false;

  public:
    QPixmap thumb;
    State state = State::Loading;
    std::function<void()> closeRequested;
    explicit ResultChip(QWidget *parent) : QAbstractButton(parent) {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        setFixedSize(chipSize + 6, chipSize + 6);
        setAccessibleDescription(UiText::tr("Delete removes this result"));
    }
    static QRectF closeMark() { return QRectF(chipSize - 11, 0, 16, 16); }
    // Under the pointer: the row scrolls chips away from a still pointer, and Qt announces
    // neither that nor, at times, the pointer moving on, so a chip checks for itself.
    bool hovered() const { return underMouse() && rect().contains(mapFromGlobal(QCursor::pos())); }

  protected:
    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton && closeMark().contains(event->position())) {
            closing = true;
            event->accept();
            return;
        }
        QAbstractButton::mousePressEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        if (std::exchange(closing, false)) {
            event->accept();
            if (closeMark().contains(event->position()) && closeRequested)
                closeRequested();
            return;
        }
        QAbstractButton::mouseReleaseEvent(event);
    }
    void keyPressEvent(QKeyEvent *event) override {
        if ((event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) &&
            closeRequested) {
            event->accept();
            closeRequested();
            return;
        }
        QAbstractButton::keyPressEvent(event);
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        const QRectF box(3, 3, chipSize, chipSize);
        p.drawPixmap(box.topLeft(), thumb);
        p.setBrush(Qt::NoBrush);
        if (isChecked()) {
            p.setPen(QPen(t.accent, 2.2));
            p.drawRoundedRect(box.adjusted(-1.5, -1.5, 1.5, 1.5), 11, 11);
        } else {
            p.setPen(QPen(t.dark ? QColor(255, 255, 255, hovered() ? 90 : 40)
                                 : QColor(0, 0, 0, hovered() ? 80 : 34),
                          1));
            p.drawRoundedRect(box.adjusted(.5, .5, -.5, -.5), 10, 10);
        }
        QColor dot;
        if (state == State::Loading)
            dot = t.accent;
        else if (state == State::Consent || state == State::Check)
            dot = QColor("#f5a524");
        else if (state == State::NetworkError || state == State::Unavailable)
            dot = Design::errorColor();
        else if (state == State::NoView)
            dot = t.secondary();
        if (hovered()) {
            // The close mark: a small disc with a cross, over the state dot.
            const QRectF mark = closeMark().adjusted(1, 1, -1, -1);
            p.setPen(QPen(t.dark ? QColor(40, 40, 44) : Qt::white, 1.5));
            p.setBrush(t.dark ? QColor(235, 235, 240) : QColor(60, 60, 67));
            p.drawEllipse(mark);
            p.setPen(
                QPen(t.dark ? QColor(30, 30, 34) : Qt::white, 1.6, Qt::SolidLine, Qt::RoundCap));
            const QPointF c = mark.center();
            p.drawLine(c + QPointF(-3, -3), c + QPointF(3, 3));
            p.drawLine(c + QPointF(3, -3), c + QPointF(-3, 3));
        } else if (dot.isValid()) {
            const QRectF mark(box.right() - 9, box.top() - 1, 10, 10);
            p.setPen(QPen(t.dark ? QColor(40, 40, 44) : Qt::white, 2));
            p.setBrush(dot);
            p.drawEllipse(mark);
        }
    }
    void enterEvent(QEnterEvent *event) override {
        QAbstractButton::enterEvent(event);
        watch(true);
        update();
    }
    void leaveEvent(QEvent *event) override {
        QAbstractButton::leaveEvent(event);
        watch(false);
        update();
    }
    void hideEvent(QHideEvent *event) override {
        QAbstractButton::hideEvent(event);
        watch(false);
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watching && event->type() == QEvent::MouseMove &&
            !rect().contains(
                mapFromGlobal(static_cast<QMouseEvent *>(event)->globalPosition().toPoint()))) {
            watch(false);
            setAttribute(Qt::WA_UnderMouse, false);
            update();
        }
        return QAbstractButton::eventFilter(watched, event);
    }

  private:
    void watch(bool on) {
        if (on == std::exchange(watching, on))
            return;
        if (on)
            qApp->installEventFilter(this);
        else
            qApp->removeEventFilter(this);
    }
};

// A chevron at `center` that points at `edge` (Left, Right or Bottom), or away from it into the
// screen with `inward` (up from the bottom edge).
void drawChevron(QPainter &p, QPointF center, Dock edge, bool inward, QColor color, qreal size) {
    const qreal s = size / 2;
    QPointF a, tip, b;
    const bool left = (edge == Dock::Left) != inward, bottom = edge == Dock::Bottom;
    if (!bottom) {
        const qreal x = left ? -1 : 1;
        a = center + QPointF(-x * s / 2, -s);
        tip = center + QPointF(x * s / 2, 0);
        b = center + QPointF(-x * s / 2, s);
    } else {
        const qreal y = inward ? -1 : 1;
        a = center + QPointF(-s, -y * s / 2);
        tip = center + QPointF(0, y * s / 2);
        b = center + QPointF(s, -y * s / 2);
    }
    QPainterPath path(a);
    path.lineTo(tip);
    path.lineTo(b);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(color, 1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(path);
}

// The header's Collapse button: a chevron toward the panel's edge.
class EdgeButton final : public GlassButton {
  public:
    Dock edge = Dock::Right;
    EdgeButton() {
        setProperty("quiet", true);
        setMinimumHeight(Design::overlayControl);
        setFixedSize(Design::overlayControl, Design::overlayControl);
        setFocusPolicy(Qt::TabFocus);
    }

  protected:
    void paintEvent(QPaintEvent *event) override {
        GlassButton::paintEvent(event);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        // A chevron against a bar: into the edge, unlike Forward's arrow.
        const QColor ink = underMouse() || hasFocus() ? t.ink() : t.secondary();
        const QPointF c = QRectF(rect()).center();
        const bool bottom = edge == Dock::Bottom, left = edge == Dock::Left;
        const QPointF toward = bottom ? QPointF(0, 1) : QPointF(left ? -1 : 1, 0);
        drawChevron(p, c - toward * 2, edge, false, ink, 9);
        p.setPen(QPen(ink, 1.7, Qt::SolidLine, Qt::RoundCap));
        const QPointF bar = c + toward * 4.5, along = bottom ? QPointF(5, 0) : QPointF(0, 5);
        p.drawLine(bar - along, bar + along);
    }
};

// A collapsed panel: a slim tab on its edge with the current result's thumbnail, the number of
// results and a chevron into the screen. Choosing it expands the panel.
class CollapsedTab final : public QAbstractButton {
  public:
    QPixmap thumb;
    int count = 0;
    Dock edge = Dock::Right;
    explicit CollapsedTab(QWidget *parent) : QAbstractButton(parent) {
        setObjectName("searchPanelTab");
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        setToolTip(UiText::tr("Show the search results"));
        setAccessibleName(toolTip());
        hide();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        const bool across = edge == Dock::Left || edge == Dock::Right;
        const QRectF all(rect());
        // The thumbnail first, then the count, then the chevron into the screen.
        const QPointF at = across ? QPointF((all.width() - chipSize) / 2, 8)
                                  : QPointF(8, (all.height() - chipSize) / 2);
        p.drawPixmap(at, thumb);
        p.setPen(QPen(t.accent, 2));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(QRectF(at, QSizeF(chipSize, chipSize)).adjusted(-1, -1, 1, 1), 11, 11);
        QFont font = p.font();
        font.setPixelSize(13);
        font.setWeight(QFont::DemiBold);
        p.setFont(font);
        const QColor ink = underMouse() || hasFocus() ? t.ink() : t.secondary();
        p.setPen(ink);
        const QRectF number = across ? QRectF(0, 8 + chipSize + 4, all.width(), 22)
                                     : QRectF(8 + chipSize + 6, 0, 34, all.height());
        p.drawText(number, Qt::AlignCenter, QString::number(count));
        const QPointF chevron = across ? QPointF(all.center().x(), all.bottom() - 20)
                                       : QPointF(all.right() - 24, all.center().y());
        drawChevron(p, chevron, edge, true, ink, 10);
    }
    void enterEvent(QEnterEvent *event) override {
        QAbstractButton::enterEvent(event);
        update();
    }
    void leaveEvent(QEvent *event) override {
        QAbstractButton::leaveEvent(event);
        update();
    }
};

// Where a dragged panel will snap: an outline on that edge of the overlay.
class DropHint final : public QWidget {
  public:
    explicit DropHint(QWidget *parent) : QWidget(parent) {
        setObjectName("searchPanelDropHint");
        setAttribute(Qt::WA_TransparentForMouseEvents);
        hide();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        QColor fill = t.accent;
        fill.setAlpha(46);
        p.setBrush(fill);
        p.setPen(QPen(t.accent, 2, Qt::DashLine));
        p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), radius, radius);
    }
};

// The state card: a spinner while loading, a mark for errors, a title, a detail line and the
// actions Retry and Try another engine.
class StateCard final : public QWidget {
    QTimer spin;
    qreal angle = 0;

  public:
    State state = State::Loading;
    QLabel *title, *detail;
    QPushButton *retry, *other, *browser;
    explicit StateCard(QWidget *parent) : QWidget(parent) {
        setObjectName("searchPanelState");
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(28, 0, 28, 0);
        layout->setSpacing(8);
        layout->addStretch(3);
        layout->addSpacing(64); // The spinner or mark is painted here.
        title = new QLabel;
        title->setObjectName("searchPanelStateTitle");
        title->setAlignment(Qt::AlignCenter);
        title->setWordWrap(true);
        title->setStyleSheet("font-size: 15px; font-weight: 600;");
        layout->addWidget(title);
        detail = new QLabel;
        detail->setObjectName("searchPanelStateDetail");
        detail->setProperty("muted", true);
        detail->setAlignment(Qt::AlignCenter);
        detail->setWordWrap(true);
        detail->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(detail);
        layout->addSpacing(10);
        auto *row = new QHBoxLayout;
        row->setSpacing(8);
        row->addStretch();
        retry = new GlassButton(UiText::tr("Retry"));
        retry->setObjectName("searchPanelRetry");
        retry->setProperty("glyph", "loop");
        retry->setFixedHeight(32);
        retry->setCursor(Qt::PointingHandCursor);
        row->addWidget(retry);
        other = new GlassButton(UiText::tr("Try another engine"));
        other->setObjectName("searchPanelOtherEngine");
        other->setProperty("quiet", true);
        other->setFixedHeight(32);
        other->setCursor(Qt::PointingHandCursor);
        row->addWidget(other);
        // Results the panel could not get: the engine's page in the browser, where the image
        // is pasted (or a results link opens with the browser's own session).
        browser = new GlassButton(UiText::tr("Open in browser"));
        browser->setObjectName("searchPanelStateBrowser");
        browser->setProperty("quiet", true);
        browser->setFixedHeight(32);
        browser->setCursor(Qt::PointingHandCursor);
        browser->hide();
        row->addWidget(browser);
        row->addStretch();
        layout->addLayout(row);
        layout->addStretch(4);
        spin.setInterval(16);
        connect(&spin, &QTimer::timeout, this, [this] {
            angle = std::fmod(angle + 6, 360.0);
            update(markRect().toAlignedRect().adjusted(-4, -4, 4, 4));
        });
    }
    void setState(State value, const QString &heading, const QString &text) {
        state = value;
        title->setText(heading);
        detail->setText(text);
        detail->setVisible(!text.isEmpty());
        // Without a results view, retrying or another engine cannot help: the browser is the way.
        const bool noView = value == State::NoView;
        retry->setVisible(!noView);
        other->setVisible(!noView);
        browser->setVisible(value == State::Unavailable || noView);
        if (browser->property("quiet").toBool() == noView) {
            browser->setProperty("quiet", !noView);
            browser->style()->unpolish(browser);
            browser->style()->polish(browser);
            browser->update();
        }
        setAccessibleName(text.isEmpty() ? heading : heading + ". " + text);
        animate();
        update();
    }
    QRectF markRect() const {
        const int top = title->geometry().top() - 64;
        return QRectF(width() / 2.0 - 20, top + 6, 40, 40);
    }
    void animate() {
        const bool running = isVisible() && state == State::Loading && Design::animatedOverlay() &&
                             !property("designPreview").toBool();
        if (running && !spin.isActive())
            spin.start();
        else if (!running)
            spin.stop();
    }

  protected:
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        animate();
    }
    void hideEvent(QHideEvent *event) override {
        QWidget::hideEvent(event);
        spin.stop();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        const QRectF mark = markRect();
        if (state == State::Loading) {
            p.setPen(QPen(t.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 22), 3.5));
            p.drawEllipse(mark.adjusted(4, 4, -4, -4));
            QConicalGradient sweep(mark.center(), -angle);
            sweep.setColorAt(0, t.accent);
            sweep.setColorAt(0.7, QColor(t.accent.red(), t.accent.green(), t.accent.blue(), 0));
            p.setPen(QPen(QBrush(sweep), 3.5, Qt::SolidLine, Qt::RoundCap));
            p.drawArc(mark.adjusted(4, 4, -4, -4), int(-angle * 16), -270 * 16);
            return;
        }
        if (state == State::NoView) {
            // An "i" in a soft accent disc: nothing failed, the results open elsewhere.
            QColor disc = t.accent;
            disc.setAlpha(t.dark ? 60 : 36);
            p.setPen(Qt::NoPen);
            p.setBrush(disc);
            p.drawEllipse(mark);
            p.setBrush(t.accent);
            const QPointF c = mark.center();
            p.drawEllipse(QRectF(c.x() - 2.4, c.y() - 11, 4.8, 4.8));
            p.drawRoundedRect(QRectF(c.x() - 2, c.y() - 3, 4, 14), 2, 2);
            return;
        }
        // An exclamation mark in a soft disc: red for errors, amber for a check.
        const QColor color = state == State::Check || state == State::Consent
                                 ? QColor("#f5a524")
                                 : Design::errorColor();
        QColor disc = color;
        disc.setAlpha(t.dark ? 60 : 36);
        p.setPen(Qt::NoPen);
        p.setBrush(disc);
        p.drawEllipse(mark);
        p.setBrush(color);
        const QPointF c = mark.center();
        p.drawRoundedRect(QRectF(c.x() - 2, c.y() - 11, 4, 14), 2, 2);
        p.drawEllipse(QRectF(c.x() - 2.4, c.y() + 6, 4.8, 4.8));
    }
};

QPushButton *tool(const QString &glyph, const QString &name, const QString &tip,
                  const QString &object) {
    auto *button = Design::overlayTool(glyph, name, tip);
    button->setObjectName(object);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

QList<QPointer<Panel>> &panels() {
    static QList<QPointer<Panel>> list;
    return list;
}
} // namespace

struct Result {
    int number = 0;
    QString engine;
    QImage image;
    QByteArray png;
    QRectF area;
    // A results URL that loads in any session (Bing, Yandex).
    QUrl url;
    View *view = nullptr;
    qint64 shown = 0;
    Stage stage = Stage::Idle;
    State state = State::Loading;
    QString title, detail;
    Blocker blocked = Blocker::None;
    QString requestId;
    // A consent page or a robot check came up after the upload was sent; once it is gone the
    // upload is sent again, at most once for each kind.
    bool blockedSinceSend = false;
    QSet<int> resentAfter;
    // The engine showed its start page instead of results once already: the search was sent
    // again, and the next start page ends it.
    bool retried = false;
    // A new search: the page history goes once its engine's first page is there.
    bool freshHistory = false;
    // The history entry of the first results page, where Back stops (the upload, consent and
    // redirect pages before it are never shown again); -1 until results show.
    int home = -1;
    bool loading = false, checkedEarly = false;
    int progress = 0;
    // Engines this result was saved in History with.
    QSet<QString> recorded;
    ResultChip *chip = nullptr;
    QTimer timer, poll;
};

struct Panel::Private {
    Panel *q;
    QPointer<QWidget> overlay;
    std::vector<std::unique_ptr<Result>> results;
    Result *current = nullptr;
    int nextNumber = 0;
    // The edge is chosen when the panel opens (Dock::Auto opposite the selection, or the edge
    // the user chose this session); `side` and `left` follow from it and the overlay's size.
    bool placed = false, side = true, left = false;
    Dock at = Dock::Auto;
    // Collapsed to a tab; `autoCollapsed` while a new selection is drawn under the panel.
    bool collapsed = false, autoCollapsed = false;
    QString session;
    QRect body;
    Grip *grip = nullptr;
    // The panel's height (a sheet) or width (a side panel) when a drag of the handle began.
    int dragStart = 0;
    // Dragging the panel by its header: where the press was, the panel's place then, and
    // whether the pointer has moved far enough to be a drag.
    QPoint headerPress;
    QRect headerStart;
    bool headerDown = false, headerDragging = false;
    Dock dropTarget = Dock::Auto;
    DropHint *dropHint = nullptr;

    QWidget *header = nullptr, *content = nullptr;
    QComboBox *engineBox = nullptr;
    QPushButton *backButton = nullptr, *forwardButton = nullptr, *reloadButton = nullptr,
                *browserButton = nullptr, *moveButton = nullptr, *closeButton = nullptr;
    EdgeButton *collapseButton = nullptr;
    CollapsedTab *tab = nullptr;
    QMenu *browserMenu = nullptr;
    QScrollArea *chipScroll = nullptr;
    QPushButton *chipsBack = nullptr, *chipsForward = nullptr;
    QWidget *chipRow = nullptr;
    QHBoxLayout *chipLayout = nullptr;
    // A short note under the results (the oldest one went), hidden after a few seconds.
    QLabel *note = nullptr;
    QTimer noteTimer;
    // Runs while nobody sees the panel: the other results' pages go when it ends.
    QTimer idle;
    QWidget *strip = nullptr;
    QLabel *stripText = nullptr;
    QPushButton *stripRetry = nullptr, *stripOther = nullptr;
    QWidget *pageHost = nullptr;
    QStackedLayout *stack = nullptr;
    StateCard *card = nullptr;
    QWidget *progress = nullptr;
    QMenu *otherMenu = nullptr;

    explicit Private(Panel *panel) : q(panel) {}

    // --- History and the browser ---------------------------------------------------------
    void notify(const QString &text) {
        if (Modes::host().status)
            Modes::host().status(text);
    }
    bool open(const QUrl &url) {
        if (VisualSearch::openUrl(url))
            return true;
        QApplication::clipboard()->setText(url.toString(QUrl::FullyEncoded));
        notify(UiText::tr("Could not open the browser. The results link was copied to the "
                          "clipboard."));
        return false;
    }
    // The overlay steps aside once the browser opens, as Circle to Search does when a result
    // opens: the frozen screen would cover the browser. The browser is started first, while the
    // overlay still has focus: on Wayland Qt asks the focused window for an activation token
    // before it starts the browser, and without one (the overlay hidden first) a browser that
    // already runs opens the page behind the other windows. The overlay only hides, so its
    // results stay to come back to.
    void leave() {
        if (q->leave)
            q->leave();
    }
    void openLink(const QUrl &url) {
        if (open(url))
            leave();
    }
    // What the browser opens for a Bing or Yandex result: the page the user went on to in the
    // panel, or else the results URL from the upload. The panel's own first page is the phone
    // layout (Bing's is a text search for the guessed name); the results URL shows the desktop
    // visual search. Empty for Google Lens and TinEye, whose results cannot move.
    static QUrl browserUrl(const Result *r) {
        if (!movable(r->engine))
            return {};
        if (r->view && r->stage == Stage::Showing && r->home >= 0 &&
            r->view->historyIndex() > r->home) {
            const QUrl at = r->view->url();
            if (engineHost(r->engine, at.host()) &&
                (at.scheme() == "https" || at.scheme() == "http"))
                return at;
        }
        if (r->url.isValid())
            return r->url;
        const QUrl at = r->view ? r->view->url() : QUrl();
        if (r->stage == Stage::Showing && engineHost(r->engine, at.host()) &&
            (at.scheme() == "https" || at.scheme() == "http"))
            return at;
        return {};
    }
    void openInBrowser() {
        if (!current)
            return;
        // Results the panel could not show, such as Bing's start page shown instead, open too:
        // the browser opens the results link with its own cookies.
        if (const QUrl url = browserUrl(current); url.isValid()) {
            openLink(url);
            return;
        }
        // Google Lens and TinEye results belong to the panel's session: the browser gets the
        // image to paste on the engine's own page, as without the panel.
        const QString engine = current->engine;
        QApplication::clipboard()->setImage(current->image);
        if (!VisualSearch::openUrl(pasteUrl(engine))) {
            notify(UiText::tr("Could not open the browser."));
            return;
        }
        leave();
        notify(UiText::tr("Image copied. Paste it on %1 with Ctrl+V.").arg(engineName(engine)));
    }
    // Every result that can move to the browser, oldest first, each in a tab of its own.
    QList<QUrl> browserUrls() const {
        QList<QUrl> urls;
        for (const auto &result : results)
            if (const QUrl url = browserUrl(result.get()); url.isValid() && !urls.contains(url))
                urls << url;
        return urls;
    }
    void openAll() {
        const auto urls = browserUrls();
        if (urls.isEmpty())
            return openInBrowser();
        QStringList failed;
        for (const auto &url : urls)
            if (!VisualSearch::openUrl(url))
                failed << url.toString(QUrl::FullyEncoded);
        if (failed.size() == urls.size()) {
            QApplication::clipboard()->setText(failed.join('\n'));
            notify(UiText::tr("Could not open the browser. The results link was copied to the "
                              "clipboard."));
            return;
        }
        leave();
    }
    // A choice only when two results or more can open as pages of their own; Google Lens and
    // TinEye results cannot, so for them the button opens the current one.
    void showBrowserMenu() {
        const int movableCount = int(browserUrls().size());
        if (movableCount < 2)
            return openInBrowser();
        browserMenu->clear();
        browserMenu
            ->addAction(UiText::tr("Open this result"), q,
                        [this] { afterMenu([this] { openInBrowser(); }); })
            ->setObjectName("searchPanelOpenThis");
        browserMenu
            ->addAction(UiText::tr("Open all results (%1)").arg(movableCount), q,
                        [this] { afterMenu([this] { openAll(); }); })
            ->setObjectName("searchPanelOpenAll");
        // Under the button, its right edge with the button's (the button is near the panel's).
        const QSize size = browserMenu->sizeHint();
        browserMenu->popup(browserButton->mapToGlobal(
            QPoint(browserButton->width() - size.width(), browserButton->height() + 4)));
    }
    // The browser is raised with an activation token for the focused window. A menu that
    // just closed leaves no window focused until the compositor gives the overlay the focus
    // again, so the browser would open behind it: wait for that, a little at most.
    void afterMenu(const std::function<void()> &run) {
        if (QGuiApplication::focusWindow())
            return run();
        auto done = std::make_shared<bool>(false);
        auto once = [done, run, panel = QPointer<Panel>(q)] {
            if (!panel || std::exchange(*done, true))
                return;
            run();
        };
        auto *watch = new QObject(q);
        QObject::connect(qGuiApp, &QGuiApplication::focusWindowChanged, watch,
                         [watch, once](QWindow *window) {
                             if (!window)
                                 return;
                             watch->deleteLater();
                             once();
                         });
        QTimer::singleShot(300, watch, [watch, once] {
            watch->deleteLater();
            once();
        });
    }

    // --- Results ------------------------------------------------------------------------
    Result *byRequest(const QString &id) {
        for (auto &result : results)
            if (!result->requestId.isEmpty() && result->requestId == id)
                return result.get();
        return nullptr;
    }
    void cancelUpload(Result *r) {
        if (r->requestId.isEmpty())
            return;
        if (Modes::host().send)
            Modes::host().send({{"type", "visual_search_cancel"}, {"id", r->requestId}});
        r->requestId.clear();
    }
    void dropView(Result *r) {
        if (!r->view)
            return;
        r->timer.stop();
        r->poll.stop();
        r->loading = false;
        // Callbacks first: nothing may reach this result while the page is torn down.
        auto *view = std::exchange(r->view, nullptr);
        stack->removeWidget(view->widget());
        delete view;
        // Its page is gone: choosing it again loads or searches it again.
        r->home = -1;
        if (r->stage != Stage::Uploading && r->stage != Stage::Failed)
            r->stage = Stage::Idle;
    }
    // Keeps at most `livePages` pages: the result shown longest ago gives its page up.
    void evict(Result *keep) {
        for (;;) {
            int live = 0;
            Result *oldest = nullptr;
            for (auto &result : results) {
                if (!result->view)
                    continue;
                ++live;
                if (result.get() != keep && result.get() != current &&
                    (!oldest || result->shown < oldest->shown))
                    oldest = result.get();
            }
            if (live < livePages || !oldest)
                return;
            dropView(oldest);
        }
    }
    // Only the current result's page stays loaded (idleRelease).
    void releaseIdle() {
        for (auto &result : results)
            if (result.get() != current)
                dropView(result.get());
    }
    // Null when the web view could not start (its module did not load).
    View *ensureView(Result *r) {
        if (r->view)
            return r->view;
        evict(r);
        r->view = createView ? createView(pageHost) : nullptr;
        auto *view = r->view;
        if (!view) {
#ifdef HAVE_WEBENGINE
            // Qt WebEngine is part of this build but did not start (see the warning on stderr).
            if (sandboxUnavailable)
                fail(r, State::NoView,
                     UiText::tr("%1 opens in your browser").arg(engineName(r->engine)),
                     UiText::tr("This system does not allow the sandbox Ranslator keeps web "
                                "pages in. Choose Open in browser to see the results."));
            else
                fail(r, State::NoView, UiText::tr("The results view could not start"),
                     UiText::tr("Open the results of %1 in your browser instead.")
                         .arg(engineName(r->engine)));
#else
            fail(r, State::NoView,
                 UiText::tr("%1 opens in your browser").arg(engineName(r->engine)),
                 UiText::tr("This build of Ranslator has no results view. Choose Open in "
                            "browser to see the results."));
#endif
            return nullptr;
        }
        view->widget()->setObjectName("searchPanelView");
        view->widget()->setAccessibleName(UiText::tr("Search results"));
        stack->addWidget(view->widget());
        view->navigationDecided = [this, r](const QUrl &url, bool mainFrame, bool userInitiated) {
            // Bing redirects from the upload to its results (and, on a phone, on to a search
            // for the guessed name): the results link is kept for History and the browser.
            if (mainFrame)
                noteResults(r, url);
            const auto decision = navigation(r->engine, url, mainFrame, userInitiated);
            if (decision.route == Route::Browser)
                openLink(decision.url);
            return decision.route == Route::Stay;
        };
        view->navigationRequested = [view](const QUrl &url, bool mainFrame) {
            return !view->navigationDecided || view->navigationDecided(url, mainFrame, true);
        };
        view->newWindowRequested = [this, r](const QUrl &url) {
            const auto decision = newWindow(r->engine, url);
            if (decision.route == Route::Browser)
                openLink(decision.url);
        };
        view->downloadRequested = [this](const QUrl &url) {
            // Files are not saved from the panel; the browser downloads what it can reach.
            const auto scheme = url.scheme().toLower();
            if (scheme == "https" || scheme == "http")
                open(url);
        };
        view->urlChanged = [this, r](const QUrl &url) {
            noteResults(r, url);
            // Back stays with this search: pages of an earlier engine would open in the browser.
            if (r->freshHistory && engineHost(r->engine, url.host())) {
                r->freshHistory = false;
                r->view->clearHistory();
            }
            // Nothing goes back past the first results page (a mouse's Back button, the page's
            // own history.back()): the search returns to its results.
            const int index = r->view->historyIndex();
            if (r->home >= 0 && index >= 0 && index < r->home)
                r->view->goTo(r->home);
            if (r == current)
                updateTools();
        };
        view->loadStarted = [this, r] {
            r->loading = true;
            r->progress = 0;
            r->checkedEarly = false;
            if (r == current)
                updateProgress();
        };
        view->loadProgress = [this, r](int percent) {
            r->progress = percent;
            // Heavy results pages (Yandex) finish loading long after they show: look once the
            // page is mostly there, so it shows without waiting for every picture.
            if (percent >= 60 && !r->checkedEarly && r->view &&
                (r->stage == Stage::Loading || r->stage == Stage::Posted ||
                 r->stage == Stage::Filled) &&
                resultsPage(r->engine, r->view->url())) {
                r->checkedEarly = true;
                check(r);
            }
            if (r == current)
                updateProgress();
        };
        view->loadFinished = [this, r](bool ok) { finished(r, ok); };
        view->serverError = [this, r](int status) {
            // The engine failed before its results: waiting for the timeout would not help.
            switch (r->stage) {
            case Stage::WarmUp:
            case Stage::Posted:
            case Stage::WaitingForInput:
            case Stage::Filled:
            case Stage::Loading:
                unavailable(r, UiText::tr("%1 answered with a server error (%2).")
                                   .arg(engineName(r->engine))
                                   .arg(status));
                break;
            default:
                break;
            }
        };
        view->crashed = [this, r] {
            r->loading = false;
            fail(r, State::Unavailable,
                 UiText::tr("%1 is not available right now").arg(engineName(r->engine)),
                 UiText::tr("The page stopped working."));
        };
        return view;
    }
    void remove(Result *r) {
        cancelUpload(r);
        dropView(r);
        delete r->chip;
        if (current == r)
            current = nullptr;
        results.erase(std::remove_if(results.begin(), results.end(),
                                     [r](const auto &result) { return result.get() == r; }),
                      results.end());
    }
    Result *add(const QImage &image, const QString &engine, const QRectF &area) {
        // The oldest result goes when there are too many to keep, and the panel says so.
        bool dropped = false;
        while (int(results.size()) >= maxResults) {
            remove(results.front().get());
            dropped = true;
        }
        if (dropped)
            showNote(UiText::tr("Only the latest %1 searches are kept here. The oldest one was "
                                "removed.")
                         .arg(maxResults));
        auto owned = std::make_unique<Result>();
        auto *r = owned.get();
        r->number = ++nextNumber;
        r->engine = knownEngine(engine) ? engine : QStringLiteral("google");
        r->image = image;
        QBuffer buffer(&r->png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        r->area = area;
        r->timer.setSingleShot(true);
        QObject::connect(&r->timer, &QTimer::timeout, q, [this, r] { timedOut(r); });
        r->poll.setSingleShot(true);
        r->poll.setInterval(pollInterval);
        QObject::connect(&r->poll, &QTimer::timeout, q, [this, r] {
            if (r->stage == Stage::WaitingForInput || r->blocked != Blocker::None)
                check(r);
        });
        r->chip = new ResultChip(chipRow);
        r->chip->setObjectName(QString("searchPanelResult%1").arg(r->number));
        r->chip->thumb =
            thumbnail(image, chipSize, q->devicePixelRatioF(), 10, Design::theme().dark);
        chipLayout->insertWidget(chipLayout->count() - 1, r->chip);
        QObject::connect(r->chip, &QAbstractButton::clicked, q, [this, r] { chipClicked(r); });
        r->chip->closeRequested = [this, r] {
            // After the click that asked for it is handled: the chip goes with the result.
            QTimer::singleShot(0, q, [this, r] {
                if (alive(r))
                    discard(r);
            });
        };
        results.push_back(std::move(owned));
        updateChipTip(r);
        return r;
    }
    // The close mark of a chip: the result goes; the next newer one (or else the one before)
    // shows, and the panel closes with the last one.
    void discard(Result *r) {
        Result *next = nullptr;
        if (r == current) {
            for (size_t i = 0; i < results.size(); ++i)
                if (results[i].get() == r) {
                    next = i + 1 < results.size() ? results[i + 1].get()
                           : i > 0                ? results[i - 1].get()
                                                  : nullptr;
                    break;
                }
        }
        const bool wasCurrent = r == current;
        remove(r);
        if (wasCurrent) {
            if (next) {
                select(next);
            } else {
                updateView();
                q->dismiss();
            }
        }
        updateTab();
        QTimer::singleShot(0, q, [this] { updateArrows(); });
    }
    // Choosing the current result again returns to its first results page.
    void chipClicked(Result *r) {
        if (r != current)
            return select(r);
        r->chip->setChecked(true);
        if (r->stage == Stage::Idle)
            return select(r);
        goHome(r);
    }
    void showNote(const QString &text) {
        note->setText(text);
        note->setAccessibleName(text);
        note->show();
        noteTimer.start();
    }
    // Scrolls the chip row so the chip of `r` is in view, once the row has its new width.
    void reveal(Result *r) {
        const auto scrollTo = [this](ResultChip *chip) {
            // A new chip shows only later on its own, and the layout leaves it out until then.
            chip->show();
            chipLayout->activate();
            chipRow->resize(std::max(chipRow->sizeHint().width(), chipScroll->viewport()->width()),
                            chipScroll->viewport()->height());
            chipScroll->ensureWidgetVisible(chip, 8, 0);
            updateArrows();
        };
        scrollTo(r->chip);
        // Again once the panel has its size (it may have opened just now).
        QTimer::singleShot(0, q, [this, scrollTo, chip = QPointer<ResultChip>(r->chip)] {
            if (chip && current && current->chip == chip)
                scrollTo(chip);
            else
                updateArrows();
        });
    }
    // The arrows beside the chip row show only when it overflows; each one scrolls a page.
    void updateArrows() {
        const auto *bar = chipScroll->horizontalScrollBar();
        const bool overflow = bar->maximum() > bar->minimum();
        chipsBack->setVisible(overflow);
        chipsForward->setVisible(overflow);
        chipsBack->setEnabled(bar->value() > bar->minimum());
        chipsForward->setEnabled(bar->value() < bar->maximum());
    }
    void scrollChips(int direction) {
        auto *bar = chipScroll->horizontalScrollBar();
        bar->setValue(bar->value() +
                      direction * std::max(chipSize, chipScroll->viewport()->width() * 3 / 4));
    }
    // --- Back and Forward ----------------------------------------------------------------
    // Pages Back and Forward step over: another site, a consent or robot check page, and
    // Google's upload. Back never goes before the result's first results page.
    static bool passable(const QString &engine, const QUrl &url) {
        if (!engineHost(engine, url.host()) || blocker(engine, url) != Blocker::None)
            return false;
        return !(engine == "google" && normalizedHost(url.host()) == "lens.google.com" &&
                 url.path().startsWith("/upload"));
    }
    static int backTarget(const Result *r) {
        if (!r || !r->view || r->home < 0)
            return -1;
        const auto urls = r->view->historyUrls();
        for (int i = std::min(r->view->historyIndex(), int(urls.size())) - 1; i >= r->home; --i)
            if (passable(r->engine, urls[i]))
                return i;
        return -1;
    }
    static int forwardTarget(const Result *r) {
        if (!r || !r->view || r->home < 0)
            return -1;
        const auto urls = r->view->historyUrls();
        for (int i = std::max(0, r->view->historyIndex() + 1); i < urls.size(); ++i)
            if (passable(r->engine, urls[i]))
                return i;
        return -1;
    }
    void goBack() {
        if (const int target = backTarget(current); target >= 0)
            current->view->goTo(target);
    }
    void goForward() {
        if (const int target = forwardTarget(current); target >= 0)
            current->view->goTo(target);
    }
    void goHome(Result *r) {
        if (r && r->view && r->home >= 0 && r->view->historyIndex() != r->home)
            r->view->goTo(r->home);
    }
    void updateChipTip(Result *r) {
        const auto when =
            QLocale().toString(QDateTime::currentDateTime().time(), QLocale::ShortFormat);
        const auto tip = UiText::tr("%1 · %2").arg(engineName(r->engine), when);
        r->chip->setToolTip(tip);
        r->chip->setAccessibleName(UiText::tr("Result %1: %2").arg(r->number).arg(tip));
    }
    void select(Result *r) {
        current = r;
        r->shown = QDateTime::currentMSecsSinceEpoch() * 100 + r->number % 100;
        for (auto &result : results)
            result->chip->setChecked(result.get() == r);
        reveal(r);
        updateTab();
        if (r->stage == Stage::Idle) {
            // Its page was given up for newer ones: load or search it again.
            if (movable(r->engine) && r->url.isValid())
                loadResults(r);
            else
                start(r);
        }
        updateView();
        if (q->currentChanged)
            q->currentChanged(r->area);
    }

    // --- Stages -----------------------------------------------------------------------
    void arm(Result *r) { r->timer.start(stageTimeout); }
    void setState(Result *r, State state, const QString &title = {}, const QString &detail = {}) {
        if (state == State::Showing && r->state != State::Showing)
            Timing::mark("search results showing");
        r->state = state;
        r->title = title;
        r->detail = detail;
        r->chip->state = state;
        r->chip->update();
        if (r == current)
            updateView();
    }
    void loadingState(Result *r) {
        setState(r, State::Loading, UiText::tr("Searching with %1…").arg(engineName(r->engine)),
                 r->stage == Stage::Uploading
                     ? UiText::tr("Uploading the selected area…")
                     : UiText::tr("Waiting for %1…").arg(engineName(r->engine)));
    }
    void fail(Result *r, State state, const QString &title, const QString &detail) {
        r->stage = Stage::Failed;
        r->timer.stop();
        r->poll.stop();
        cancelUpload(r);
        setState(r, state, title, detail);
    }
    void networkError(Result *r, const QString &detail) {
        fail(r, State::NetworkError, UiText::tr("Could not reach %1").arg(engineName(r->engine)),
             detail);
    }
    void unavailable(Result *r, const QString &detail) {
        fail(r, State::Unavailable,
             UiText::tr("%1 is not available right now").arg(engineName(r->engine)), detail);
    }
    // Google has set its cookies in this profile before (SOCS, also while its cookie dialog is
    // unanswered): the upload goes straight out. A dialog still open shows over the results.
    static bool googleVisited(View *view) {
        for (auto domain : view->cookieDomains("SOCS")) {
            while (domain.startsWith('.'))
                domain.remove(0, 1);
            if (engineHost("google", domain))
                return true;
        }
        return false;
    }
    static bool resultsPage(const QString &engine, const QUrl &url) {
        if (!engineHost(engine, url.host()) || startPage(engine, url))
            return false;
        if (engine == "google")
            return url.path() == "/search";
        if (engine == "tineye")
            return url.path().startsWith("/search");
        // Yandex's sign-in and cookie sync pages pass on to the results.
        if (engine == "yandex") {
            const QString host = normalizedHost(url.host());
            return !host.startsWith("sso.") && !host.startsWith("passport.");
        }
        return true;
    }
    // Bing's results for an upload, which load again in this profile (History, a page given up
    // for newer ones) and open in a browser.
    static bool bingResults(const QUrl &url) {
        return engineHost("bing", url.host()) && url.path() == "/images/search" &&
               QUrlQuery(url).hasQueryItem("insightsToken");
    }
    void noteResults(Result *r, const QUrl &url) {
        if (r->engine == "bing" && (r->stage == Stage::Posted || r->stage == Stage::Loading) &&
            bingResults(url))
            r->url = url;
    }
    void start(Result *r) {
        cancelUpload(r);
        r->timer.stop();
        r->poll.stop();
        r->blocked = Blocker::None;
        r->blockedSinceSend = false;
        r->resentAfter.clear();
        r->retried = false;
        r->url.clear();
        r->home = -1;
        if (r->engine == "bing") {
            // Without an embedded web view, upload via the Rust core so Open in browser opens
            // Bing's results page directly; with WebEngine, the page posts the image itself.
            if (!available()) {
                upload(r);
                if (r->stage == Stage::Failed)
                    return;
            } else {
                auto *view = ensureView(r);
                if (!view)
                    return;
                r->freshHistory = true;
                post(r);
            }
        } else if (r->engine == "google") {
            auto *view = ensureView(r);
            if (!view)
                return;
            r->freshHistory = true;
            // The first search opens Google itself, as a browser would, so a consent dialog
            // comes up there; once a choice is stored the upload goes straight out.
            if (googleVisited(view)) {
                postLens(r);
            } else {
                r->stage = Stage::WarmUp;
                view->load(QUrl("https://www.google.com/"));
            }
        } else if (r->engine == "tineye") {
            auto *view = ensureView(r);
            if (!view)
                return;
            r->freshHistory = true;
            r->stage = Stage::WaitingForInput;
            view->load(QUrl("https://tineye.com/"));
        } else {
            upload(r);
            if (r->stage == Stage::Failed)
                return;
        }
        arm(r);
        loadingState(r);
    }
    // The upload the engine's own page sends: Google Lens or Bing.
    void post(Result *r) {
        if (r->engine == "bing") {
            r->stage = Stage::Posted;
            r->blockedSinceSend = false;
            r->view->post(bingUpload(
                r->png, "----RanslatorBing" + QUuid::createUuid().toString(QUuid::Id128).toLatin1()));
            return;
        }
        postLens(r);
    }
    // The engine showed its start page (Bing) or upload page (Yandex) instead of results: the
    // image is searched once more, then the panel says so and offers the browser, where the
    // image is pasted on the engine's own page.
    void startPageShown(Result *r) {
        r->url.clear();
        if (!r->retried && !r->png.isEmpty()) {
            r->retried = true;
            r->home = -1;
            r->freshHistory = true;
            r->blocked = Blocker::None;
            if (r->engine == "bing")
                post(r);
            else
                upload(r);
            if (r->stage == Stage::Failed)
                return;
            arm(r);
            loadingState(r);
            return;
        }
        unavailable(r, UiText::tr("%1 showed its start page instead of the results. Open it in "
                                  "your browser and paste the image there, retry, or try "
                                  "another engine.")
                           .arg(engineName(r->engine)));
    }
    void postLens(Result *r) {
        r->stage = Stage::Posted;
        r->blockedSinceSend = false;
        const QByteArray boundary =
            "----RanslatorLens" + QUuid::createUuid().toString(QUuid::Id128).toLatin1();
        r->view->post(lensUpload(r->png, QDateTime::currentMSecsSinceEpoch(), boundary,
                                 I18n::interfaceLanguage()));
    }
    void upload(Result *r) {
        r->stage = Stage::Uploading;
        const auto &host = Modes::host();
        const QString directory =
            host.temporaryDirectory ? host.temporaryDirectory() : QDir::tempPath();
        // The Rust core deletes the file as soon as it has read it.
        const QString path = QDir(directory).filePath(
            "visual-search-" + QUuid::createUuid().toString(QUuid::Id128) + ".png");
        QFile file(path);
        if (!host.send || !file.open(QIODevice::WriteOnly) || file.write(r->png) != r->png.size()) {
            file.remove();
            unavailable(r, UiText::tr("Could not prepare the selected area. Select it again."));
            return;
        }
        file.close();
        r->requestId = QString("results-%1").arg(++nextRequest);
        host.send({{"type", "visual_search_upload"},
                   {"id", r->requestId},
                   {"path", path},
                   {"engine", r->engine}});
    }
    void loadResults(Result *r) {
        auto *view = ensureView(r);
        if (!view)
            return;
        r->freshHistory = true;
        r->home = -1;
        r->stage = Stage::Loading;
        r->blocked = Blocker::None;
        view->load(r->url);
        arm(r);
        loadingState(r);
    }
    void timedOut(Result *r) {
        // Results that are there but still loading pictures or scripts: show them.
        if ((r->stage == Stage::Loading || r->stage == Stage::Posted ||
             r->stage == Stage::Filled) &&
            r->view && resultsPage(r->engine, r->view->url()) && r->progress >= 30)
            return showing(r);
        switch (r->stage) {
        case Stage::Uploading:
        case Stage::WarmUp:
        case Stage::Loading:
            if (r->view && r->loading)
                r->view->stop();
            networkError(r, UiText::tr("%1 did not answer in time. Check the network and retry.")
                                .arg(engineName(r->engine)));
            break;
        case Stage::Posted:
        case Stage::Filled:
            if (r->view && r->loading) {
                r->view->stop();
                networkError(r,
                             UiText::tr("%1 did not answer in time. Check the network and retry.")
                                 .arg(engineName(r->engine)));
            } else {
                unavailable(r, UiText::tr("%1 did not show results for this image.")
                                   .arg(engineName(r->engine)));
            }
            break;
        case Stage::WaitingForInput:
            if (r->view && r->loading)
                r->view->stop();
            unavailable(r,
                        UiText::tr("%1 did not show its upload box.").arg(engineName(r->engine)));
            break;
        default:
            break;
        }
    }
    void finished(Result *r, bool ok) {
        r->loading = false;
        if (r == current)
            updateProgress();
        if (!ok) {
            switch (r->stage) {
            case Stage::WarmUp:
            case Stage::Posted:
            case Stage::WaitingForInput:
            case Stage::Filled:
            case Stage::Loading:
                networkError(r, UiText::tr("Could not load %1. Check the network connection and "
                                           "retry.")
                                    .arg(engineName(r->engine)));
                return;
            default:
                break;
            }
        }
        if (r == current)
            updateTools();
        check(r);
    }
    // Looks at the page: a consent dialog or robot check is left to the user and named in the
    // panel; otherwise the search moves on.
    void check(Result *r) {
        if (!r->view)
            return;
        const QUrl at = r->view->url();
        r->view->run(probeScript(), [panel = QPointer<Panel>(q), r, at](const QVariant &result) {
            if (panel)
                panel->d->checked(r, at,
                                  QJsonDocument::fromJson(result.toString().toUtf8()).object());
        });
    }
    bool alive(Result *r) const {
        for (const auto &result : results)
            if (result.get() == r)
                return true;
        return false;
    }
    void checked(Result *r, const QUrl &at, const QJsonObject &probe) {
        if (!alive(r) || !r->view || r->stage == Stage::Failed || r->stage == Stage::Idle)
            return;
        const auto found = blocker(r->engine, at, probe);
        if (found != Blocker::None) {
            r->blocked = found;
            if (r->stage == Stage::Posted || r->stage == Stage::Filled)
                r->blockedSinceSend = true;
            // The user is answering: no timeout. Answering often closes a dialog without a new
            // page, so look again until it is gone.
            r->timer.stop();
            r->poll.start();
            const auto name = engineName(r->engine);
            if (found == Blocker::Consent)
                setState(r, State::Consent,
                         UiText::tr("Choose your cookie settings for %1 below. The search "
                                    "continues afterwards.")
                             .arg(name));
            else
                setState(r, State::Check,
                         UiText::tr("%1 asks to confirm you're not a robot. Complete the check "
                                    "below, or try another engine.")
                             .arg(name));
            return;
        }
        const auto was = std::exchange(r->blocked, Blocker::None);
        if (was != Blocker::None) {
            r->poll.stop();
            if (r->stage != Stage::Showing) {
                arm(r);
                loadingState(r);
            }
        }
        switch (r->stage) {
        case Stage::Uploading:
            // A page that finishes while the Rust core uploads belongs to the previous search.
            return;
        case Stage::WarmUp:
            postLens(r);
            arm(r);
            return;
        case Stage::Posted:
            if (resultsPage(r->engine, at))
                return showing(r);
            if (startPage(r->engine, at))
                return startPageShown(r);
            if (was != Blocker::None && r->blockedSinceSend && !r->resentAfter.contains(int(was))) {
                r->resentAfter.insert(int(was));
                post(r);
                arm(r);
            }
            return;
        case Stage::WaitingForInput:
            if (probe["file"].toBool())
                return fill(r);
            r->poll.start();
            return;
        case Stage::Filled:
            if (resultsPage(r->engine, at))
                showing(r);
            return;
        case Stage::Loading:
            if (resultsPage(r->engine, at))
                showing(r);
            else if (startPage(r->engine, at))
                startPageShown(r);
            return;
        case Stage::Showing:
            // Shown early, then the results went on to the start page before the user went
            // anywhere: no results after all.
            if (startPage(r->engine, at) && r->home >= 0 && r->view->historyIndex() <= r->home)
                return startPageShown(r);
            if (was != Blocker::None || r->state != State::Showing)
                setState(r, State::Showing);
            return;
        default:
            return;
        }
    }
    void fill(Result *r) {
        r->stage = Stage::Filled;
        r->poll.stop();
        arm(r);
        r->view->run(fillScript(r->png), [panel = QPointer<Panel>(q), r](const QVariant &result) {
            if (!panel || !panel->d->alive(r) || result.toString() == "filled")
                return;
            r->stage = Stage::WaitingForInput;
            r->poll.start();
        });
    }
    void showing(Result *r) {
        r->stage = Stage::Showing;
        r->timer.stop();
        r->poll.stop();
        // Back stops here: the pages before the first results page (Google's own page, the
        // upload, a consent page) belong to the search, not to the results.
        if (r->home < 0 && r->view)
            r->home = std::max(0, r->view->historyIndex());
        setState(r, State::Showing);
        // Saved once per engine; a reopened search was saved before.
        if (!r->recorded.contains(r->engine)) {
            r->recorded.insert(r->engine);
            remember(r->image, r->engine, r->url, session);
        }
    }

    // --- Presentation --------------------------------------------------------------------
    void updateProgress() {
        const bool busy = current && current->loading && current->state == State::Showing;
        progress->setVisible(busy);
    }
    void updateTools() {
        const bool page = current && current->view &&
                          (current->state == State::Showing || current->state == State::Consent ||
                           current->state == State::Check);
        backButton->setEnabled(page && backTarget(current) >= 0);
        forwardButton->setVisible(page && forwardTarget(current) >= 0);
        reloadButton->setEnabled(current != nullptr);
        browserButton->setEnabled(current != nullptr);
        updateDocking();
        if (!current)
            return;
        browserButton->setToolTip(
            browserUrls().size() > 1 ? UiText::tr("Open this result or all results in your browser")
            : movable(current->engine)
                ? UiText::tr("Open these results in your browser")
                : UiText::tr("Open %1 in your browser. Its results cannot move to another "
                             "browser, so the image is copied for you to paste there with "
                             "Ctrl+V.")
                      .arg(engineName(current->engine)));
    }
    // The Move button names the edge it goes to next; Collapse points at the panel's edge.
    Dock shownEdge() const { return !side ? Dock::Bottom : left ? Dock::Left : Dock::Right; }
    void updateDocking() {
        const QSize size = overlay ? overlay->size() : QSize();
        const QSize keep = q->keepFree ? q->keepFree() : QSize();
        const Dock next = nextDock(size, shownEdge(), keep);
        moveButton->setVisible(next != shownEdge());
        const QString tip = next == Dock::Left    ? UiText::tr("Move to the left")
                            : next == Dock::Right ? UiText::tr("Move to the right")
                                                  : UiText::tr("Move to the bottom");
        moveButton->setToolTip(tip);
        moveButton->setAccessibleName(tip);
        if (collapseButton->edge != shownEdge()) {
            collapseButton->edge = shownEdge();
            collapseButton->update();
        }
    }
    // A drag of the header ends: the panel snaps to the edge it was dropped on (`apply`), or
    // goes back to its place.
    void endHeaderDrag(bool apply) {
        const bool dragging = std::exchange(headerDragging, false);
        if (std::exchange(headerDown, false))
            qApp->removeEventFilter(q);
        header->setCursor(Qt::OpenHandCursor);
        dropHint->hide();
        if (!dragging)
            return;
        if (apply && dropTarget != Dock::Auto)
            q->moveTo(dropTarget);
        else
            q->place();
    }
    void updateTab() {
        tab->count = int(results.size());
        tab->edge = shownEdge();
        if (current)
            tab->thumb = current->chip->thumb;
        tab->setAccessibleName(UiText::tr("Show the search results (%1)").arg(results.size()));
        tab->update();
    }
    void updateView() {
        if (!current) {
            stack->setCurrentWidget(card);
            strip->hide();
            return;
        }
        auto *r = current;
        {
            const QSignalBlocker block(engineBox);
            engineBox->setCurrentIndex(qMax(0, engineBox->findData(r->engine)));
        }
        const bool page = r->view && (r->state == State::Showing || r->state == State::Consent ||
                                      r->state == State::Check);
        if (page) {
            stack->setCurrentWidget(r->view->widget());
        } else {
            card->setState(r->state, r->title, r->detail);
            stack->setCurrentWidget(card);
        }
        const bool waiting = r->state == State::Consent || r->state == State::Check;
        strip->setVisible(waiting);
        if (waiting) {
            stripText->setText(r->title);
            stripText->setAccessibleName(r->title);
            stripRetry->setVisible(r->state == State::Check);
        }
        q->setAccessibleName(UiText::tr("Results from %1").arg(engineName(r->engine)));
        updateTools();
        updateProgress();
    }
    void showOtherEngines(QPushButton *anchor) {
        otherMenu->clear();
        for (const auto &item : engines()) {
            if (current && item.id == current->engine)
                continue;
            otherMenu->addAction(item.name, q, [this, id = item.id] { switchEngine(id); });
        }
        otherMenu->popup(anchor->mapToGlobal(QPoint(0, anchor->height() + 4)));
    }
    void switchEngine(const QString &id) {
        if (!current || !knownEngine(id))
            return;
        current->engine = id;
        updateChipTip(current);
        if (q->engineChanged)
            q->engineChanged(id);
        start(current);
        updateView();
    }
    void reload() {
        if (!current)
            return;
        if (current->stage == Stage::Showing && current->view && current->state == State::Showing)
            current->view->reload();
        else
            start(current);
        updateView();
    }
};

Panel::Panel(QWidget *overlay) : QWidget(overlay), d(std::make_unique<Private>(this)) {
    d->overlay = overlay;
    setObjectName("searchPanel");
    setAttribute(Qt::WA_NoMousePropagation);
    setCursor(Qt::ArrowCursor);
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(shadow + 10, shadow + 8, shadow + 10, shadow + 10);
    outer->setSpacing(0);
    // Everything but the collapsed tab: it hides while the panel is collapsed.
    d->content = new QWidget;
    d->content->setObjectName("searchPanelContent");
    outer->addWidget(d->content);
    auto *layout = new QVBoxLayout(d->content);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    // The header: the engine, the page's tools and the panel's own. Its empty part drags the
    // panel to another edge.
    d->header = new QWidget;
    d->header->setObjectName("searchPanelHeader");
    d->header->setCursor(Qt::OpenHandCursor);
    d->header->setToolTip(UiText::tr("Drag to move the results to another edge"));
    d->header->installEventFilter(this);
    auto *header = new QHBoxLayout(d->header);
    header->setContentsMargins(0, 0, 0, 0);
    header->setSpacing(2);
    d->engineBox = new GlassComboBox;
    d->engineBox->setObjectName("searchPanelEngine");
    Design::styleOverlayChip(d->engineBox);
    d->engineBox->setAccessibleName(UiText::tr("Image search engine"));
    d->engineBox->setToolTip(UiText::tr("Search this image with another engine"));
    d->engineBox->setFocusPolicy(Qt::TabFocus);
    d->engineBox->setCursor(Qt::PointingHandCursor);
    for (const auto &item : engines())
        d->engineBox->addItem(item.name, item.id);
    header->addWidget(d->engineBox);
    header->addStretch();
    d->backButton =
        tool("back", UiText::tr("Back"), UiText::tr("Back (Alt+Left)"), "searchPanelBack");
    d->forwardButton = tool("arrow", UiText::tr("Forward"), UiText::tr("Forward (Alt+Right)"),
                            "searchPanelForward");
    d->forwardButton->hide();
    d->reloadButton = tool("loop", UiText::tr("Reload"), UiText::tr("Reload"), "searchPanelReload");
    d->browserButton = tool("browser", UiText::tr("Open in browser"), {}, "searchPanelBrowser");
    d->moveButton = tool("swap", UiText::tr("Move to the left"), {}, "searchPanelMove");
    d->collapseButton = new EdgeButton;
    d->collapseButton->setObjectName("searchPanelCollapse");
    d->collapseButton->setCursor(Qt::PointingHandCursor);
    d->collapseButton->setAccessibleName(UiText::tr("Collapse results"));
    d->collapseButton->setToolTip(
        UiText::tr("Collapse the results to the edge, to select under them"));
    d->closeButton = tool("close", UiText::tr("Close results"), UiText::tr("Close results (Esc)"),
                          "searchPanelClose");
    for (QPushButton *button :
         {d->backButton, d->forwardButton, d->reloadButton, d->browserButton, d->moveButton,
          static_cast<QPushButton *>(d->collapseButton), d->closeButton})
        header->addWidget(button);
    layout->addWidget(d->header);

    // The results of this overlay, newest last, in a row that scrolls with the wheel or the
    // touchpad; arrows at its ends show while it overflows.
    auto *chipsLine = new QHBoxLayout;
    chipsLine->setSpacing(2);
    d->chipsBack = tool("back", UiText::tr("Earlier results"), {}, "searchPanelResultsBack");
    d->chipsForward = tool("arrow", UiText::tr("Later results"), {}, "searchPanelResultsForward");
    for (auto *arrow : {d->chipsBack, d->chipsForward}) {
        arrow->setFixedSize(22, chipSize + 6);
        arrow->setFocusPolicy(Qt::NoFocus);
        arrow->hide();
    }
    d->chipScroll = new QScrollArea;
    d->chipScroll->setObjectName("searchPanelResults");
    d->chipScroll->setAccessibleName(UiText::tr("Searches"));
    d->chipScroll->setFrameShape(QFrame::NoFrame);
    d->chipScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    d->chipScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    d->chipScroll->setWidgetResizable(true);
    d->chipScroll->setFixedHeight(chipSize + 8);
    d->chipScroll->setStyleSheet("QScrollArea, QScrollArea > QWidget > QWidget "
                                 "{ background: transparent; }");
    d->chipRow = new QWidget;
    d->chipLayout = new QHBoxLayout(d->chipRow);
    d->chipLayout->setContentsMargins(0, 0, 0, 0);
    d->chipLayout->setSpacing(4);
    d->chipLayout->addStretch();
    d->chipScroll->setWidget(d->chipRow);
    d->chipScroll->viewport()->installEventFilter(this);
    chipsLine->addWidget(d->chipsBack);
    chipsLine->addWidget(d->chipScroll, 1);
    chipsLine->addWidget(d->chipsForward);
    layout->addLayout(chipsLine);
    auto *chipBar = d->chipScroll->horizontalScrollBar();
    connect(chipBar, &QScrollBar::rangeChanged, this, [this] { d->updateArrows(); });
    connect(chipBar, &QScrollBar::valueChanged, this, [this] {
        d->updateArrows();
        for (auto *chip : d->chipRow->findChildren<QAbstractButton *>())
            chip->update();
    });
    connect(d->chipsBack, &QPushButton::clicked, this, [this] { d->scrollChips(-1); });
    connect(d->chipsForward, &QPushButton::clicked, this, [this] { d->scrollChips(1); });

    d->note = new QLabel;
    d->note->setObjectName("searchPanelNote");
    d->note->setProperty("muted", true);
    d->note->setWordWrap(true);
    d->note->setStyleSheet("font-size: 12px;");
    d->note->hide();
    layout->addWidget(d->note);
    d->noteTimer.setSingleShot(true);
    d->noteTimer.setInterval(6000);
    connect(&d->noteTimer, &QTimer::timeout, this, [this] { d->note->hide(); });

    // Consent dialogs and robot checks are the user's: the page shows, and this line says so.
    d->strip = new QWidget;
    d->strip->setObjectName("searchPanelHintRow");
    auto *stripLayout = new QHBoxLayout(d->strip);
    stripLayout->setContentsMargins(4, 0, 0, 2);
    stripLayout->setSpacing(6);
    d->stripText = new QLabel;
    d->stripText->setObjectName("searchPanelHint");
    d->stripText->setWordWrap(true);
    d->stripText->setStyleSheet("font-size: 12px;");
    stripLayout->addWidget(d->stripText, 1);
    d->stripRetry = new GlassButton(UiText::tr("Retry"));
    d->stripRetry->setObjectName("searchPanelHintRetry");
    d->stripRetry->setProperty("quiet", true);
    d->stripRetry->setFixedHeight(28);
    stripLayout->addWidget(d->stripRetry, 0, Qt::AlignTop);
    d->stripOther = new GlassButton(UiText::tr("Try another engine"));
    d->stripOther->setObjectName("searchPanelHintOther");
    d->stripOther->setProperty("quiet", true);
    d->stripOther->setFixedHeight(28);
    stripLayout->addWidget(d->stripOther, 0, Qt::AlignTop);
    d->strip->hide();
    layout->addWidget(d->strip);

    d->progress = new QWidget;
    d->progress->setObjectName("searchPanelProgress");
    d->progress->setFixedHeight(2);
    d->progress->setStyleSheet(QString("background: %1;").arg(Design::theme().accent.name()));
    d->progress->hide();
    layout->addWidget(d->progress);

    d->pageHost = new QWidget;
    d->pageHost->setObjectName("searchPanelPage");
    d->stack = new QStackedLayout(d->pageHost);
    d->stack->setContentsMargins(0, 0, 0, 0);
    d->card = new StateCard(d->pageHost);
    d->stack->addWidget(d->card);
    layout->addWidget(d->pageHost, 1);

    d->tab = new CollapsedTab(this);
    connect(d->tab, &QAbstractButton::clicked, this, [this] { setCollapsed(false); });
    d->dropHint = new DropHint(overlay);
    d->session = QUuid::createUuid().toString(QUuid::Id128);

    d->otherMenu = new QMenu(this);
    d->otherMenu->setObjectName("searchPanelOtherEngines");
    d->browserMenu = new QMenu(this);
    d->browserMenu->setObjectName("searchPanelBrowserMenu");

    connect(d->engineBox, &QComboBox::currentIndexChanged, this,
            [this] { d->switchEngine(d->engineBox->currentData().toString()); });
    connect(d->backButton, &QPushButton::clicked, this, [this] { d->goBack(); });
    connect(d->forwardButton, &QPushButton::clicked, this, [this] { d->goForward(); });
    connect(d->reloadButton, &QPushButton::clicked, this, [this] { d->reload(); });
    connect(d->browserButton, &QPushButton::clicked, this, [this] { d->showBrowserMenu(); });
    connect(d->moveButton, &QPushButton::clicked, this, [this] {
        if (d->overlay)
            moveTo(nextDock(d->overlay->size(), d->shownEdge(), keepFree ? keepFree() : QSize()));
    });
    connect(d->collapseButton, &QPushButton::clicked, this, [this] { setCollapsed(true); });
    connect(d->closeButton, &QPushButton::clicked, this, [this] { dismiss(); });
    for (auto *retry : {d->card->retry, d->stripRetry})
        connect(retry, &QPushButton::clicked, this, [this] {
            if (d->current) {
                d->start(d->current);
                d->updateView();
            }
        });
    for (auto *other : {d->card->other, d->stripOther})
        connect(other, &QPushButton::clicked, this, [this, other] { d->showOtherEngines(other); });
    connect(d->card->browser, &QPushButton::clicked, this, [this] { d->openInBrowser(); });
    for (const auto &key : {QKeySequence(Qt::ALT | Qt::Key_Left), QKeySequence(Qt::Key_Back)}) {
        auto *shortcut = new QShortcut(key, this);
        shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(shortcut, &QShortcut::activated, this, [this] { d->goBack(); });
    }
    for (const auto &key : {QKeySequence(Qt::ALT | Qt::Key_Right), QKeySequence(Qt::Key_Forward)}) {
        auto *shortcut = new QShortcut(key, this);
        shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(shortcut, &QShortcut::activated, this, [this] { d->goForward(); });
    }
    d->grip = new Grip(this);
    d->grip->dragged = [this](QPoint moved, bool start) {
        if (!d->overlay)
            return;
        if (start) {
            d->dragStart = d->side ? d->body.width() : d->body.height();
            return;
        }
        const QSize size = d->overlay->size();
        if (d->side)
            sideShare = std::clamp((d->dragStart + (d->left ? moved.x() : -moved.x())) /
                                       double(size.width()),
                                   minSide, maxSide);
        else
            sheetShare =
                std::clamp((d->dragStart - moved.y()) / double(size.height()), minSheet, maxSheet);
        place();
    };
    d->grip->toggled = [this] {
        if (!d->overlay)
            return;
        const QSize size = d->overlay->size();
        auto &share = d->side ? sideShare : sheetShare;
        const double largest = largestShare(size, d->side, keepFree ? keepFree() : QSize());
        const double now = d->side ? d->body.width() / double(size.width())
                                   : d->body.height() / double(size.height());
        share = now >= largest - 0.01 ? 0 : largest;
        place();
    };
    panels().append(this);
    d->idle.setSingleShot(true);
    connect(&d->idle, &QTimer::timeout, this, [this] { d->releaseIdle(); });
    d->updateView();
    hide();
}

Panel::~Panel() {
    panels().removeAll(this);
    // The pages and their renderers go first, while the web engine still runs.
    for (auto &result : d->results) {
        d->cancelUpload(result.get());
        result->timer.stop();
        result->poll.stop();
        delete std::exchange(result->view, nullptr);
    }
    d->current = nullptr;
}

void releaseViews() {
    for (const auto &panel : panels())
        if (panel)
            for (auto &result : panel->d->results)
                panel->d->dropView(result.get());
}

void Panel::search(const QImage &image, const QString &engine, const QRectF &area) {
    if (image.isNull())
        return;
    // A collapsed panel, which the user collapsed or which stepped aside for this selection,
    // opens again away from it, unless the user chose its edge.
    const bool away = d->collapsed && dock == Dock::Auto;
    Timing::begin("search " + engine.toUtf8());
    auto *r = d->add(image, engine, area);
    // Current before the panel opens, so it opens on the side away from this area.
    d->current = r;
    if (d->collapsed) {
        d->collapsed = d->autoCollapsed = false;
        if (away)
            d->placed = false;
    }
    present();
    d->start(r);
    d->select(r);
}

void Panel::reopen(const QJsonObject &saved) {
    // The whole session comes back as chips, oldest first; only the chosen one loads now.
    QJsonArray items = saved["session_items"].toArray();
    if (items.isEmpty())
        items.append(saved);
    const QString session = saved["session"].toString();
    if (!session.isEmpty() && d->results.empty())
        d->session = session;
    Result *chosen = nullptr, *last = nullptr;
    for (const auto &value : items) {
        const auto item = value.toObject();
        const QImage image(item["image"].toString());
        if (image.isNull())
            continue;
        auto *r = d->add(image, item["engine"].toString(), {});
        // A saved search is in History already.
        r->recorded.insert(r->engine);
        const QUrl url(item["url"].toString());
        if (movable(r->engine) && url.isValid() && engineHost(r->engine, url.host()) &&
            url.scheme() == "https")
            r->url = url;
        // Not loaded yet: no state dot until it is chosen.
        r->state = r->chip->state = State::Showing;
        last = r;
        if (!saved["id"].toString().isEmpty() && item["id"].toString() == saved["id"].toString())
            chosen = r;
    }
    if (!chosen)
        chosen = last;
    if (!chosen)
        return;
    d->current = chosen;
    d->collapsed = d->autoCollapsed = false;
    present();
    d->select(chosen);
    d->updateTab();
}

bool Panel::receive(const QJsonObject &message) {
    auto *r = d->byRequest(message["id"].toString());
    if (!r || message["id"].isDouble())
        return false;
    r->requestId.clear();
    const auto type = message["type"].toString();
    if (type == "visual_search_url") {
        r->url = QUrl(message["url"].toString());
        d->loadResults(r);
    } else if (type == "visual_search_error") {
        if (message["kind"].toString() == "network")
            d->networkError(r, message["text"].toString());
        else
            d->unavailable(r, message["text"].toString());
    }
    return true;
}

void Panel::place() {
    if (!d->overlay)
        return;
    const QSize size = d->overlay->size();
    // The toolbar at its most compact keeps its room beside or above the panel.
    const QSize keep = keepFree ? keepFree() : QSize();
    // The edge is chosen when the panel opens: the one the user chose this session, or else
    // opposite the selection. It does not jump with each new selection.
    if (!d->placed) {
        d->placed = true;
        const auto at = placement(size, d->current ? d->current->area : QRectF(), keep, dock);
        d->left = at.side && at.rect.center().x() < size.width() / 2;
        d->at = !at.side ? Dock::Bottom : d->left ? Dock::Left : Dock::Right;
    }
    // The default follows the overlay's size (a side panel or a sheet) and keeps its side; an
    // edge the user chose stays, unless it no longer fits (a smaller screen).
    const auto at =
        placement(size, d->left ? QRectF(size.width() - 2, 0, 1, 1) : QRectF(1, 0, 1, 1), keep,
                  dock == Dock::Auto ? Dock::Auto : d->at);
    d->side = at.side;
    const QRect before = d->body;
    if (d->collapsed) {
        d->body = tabRect(size, d->shownEdge());
        d->content->hide();
        d->grip->hide();
        d->tab->setGeometry(shadow, shadow, d->body.width(), d->body.height());
        d->updateTab();
        d->tab->show();
        setGeometry(d->body.adjusted(-shadow, -shadow, shadow, shadow));
    } else {
        d->tab->hide();
        d->content->show();
        d->body = resizedRect(size, at, at.side ? sideShare : sheetShare, keep);
        setGeometry(d->body.adjusted(-shadow, -shadow, shadow, shadow));
        // The handle covers the panel's inner edge, outside the controls: the top edge of a
        // sheet, the edge of a side panel that faces the screen.
        const QRect body(shadow, shadow, d->body.width(), d->body.height());
        const int inset = int(radius);
        if (!d->side) {
            d->grip->setGeometry(body.left() + inset, body.top() - 6, body.width() - 2 * inset, 14);
            d->grip->setCursor(Qt::SizeVerCursor);
        } else {
            d->grip->setGeometry(d->left ? body.right() - 9 : body.left() - 6, body.top() + inset,
                                 16, body.height() - 2 * inset);
            d->grip->setCursor(Qt::SizeHorCursor);
        }
        d->grip->show();
        d->grip->raise();
    }
    d->updateDocking();
    update();
    if (d->body != before && !before.isNull() && sizeChanged)
        sizeChanged();
}

QRect Panel::freeArea() const {
    if (!d->overlay)
        return {};
    const QRect all = d->overlay->rect();
    if (isHidden())
        return all;
    // The collapsed tab keeps its strip of the edge, as the panel does.
    const QRect body = d->body;
    if (!d->side)
        return QRect(all.left(), all.top(), all.width(), std::max(0, body.top() - 8));
    // A panel on the right, also one widened past the middle, leaves the part on its left.
    if (!d->left)
        return QRect(all.left(), all.top(), std::max(0, body.left() - 8), all.height());
    return QRect(body.right() + 9, all.top(), std::max(0, all.right() - body.right() - 8),
                 all.height());
}

void Panel::present() {
    const bool was = isVisible();
    place();
    show();
    raise();
    if (!was && visibilityChanged)
        visibilityChanged();
}

void Panel::dismiss() {
    if (isHidden())
        return;
    d->endHeaderDrag(false);
    hide();
    if (visibilityChanged)
        visibilityChanged();
}

int Panel::count() const { return int(d->results.size()); }
State Panel::state() const { return d->current ? d->current->state : State::Loading; }
QString Panel::engine() const { return d->current ? d->current->engine : QString(); }
Dock Panel::edge() const { return d->placed ? d->shownEdge() : Dock::Auto; }
QString Panel::session() const { return d->session; }
bool Panel::isCollapsed() const { return d->collapsed; }

void Panel::moveTo(Dock edge) {
    if (!d->overlay || edge == Dock::Auto ||
        !fits(d->overlay->size(), edge, keepFree ? keepFree() : QSize()))
        return;
    dock = edge;
    d->at = edge;
    if (edge != Dock::Bottom)
        d->left = edge == Dock::Left;
    d->placed = true;
    place();
}

void Panel::setCollapsed(bool collapsed) {
    d->autoCollapsed = false;
    if (d->collapsed == collapsed)
        return;
    d->collapsed = collapsed;
    d->endHeaderDrag(false);
    if (isVisible())
        place();
    if (!collapsed && d->current && d->current->view && d->stack->currentWidget())
        d->stack->currentWidget()->setFocus();
}

void Panel::makeRoom(const QRectF &area) {
    if (isHidden() || d->collapsed || !QRectF(d->body).intersects(area))
        return;
    setCollapsed(true);
    d->autoCollapsed = true;
}

void Panel::restoreRoom() {
    if (d->autoCollapsed)
        setCollapsed(false);
}

bool Panel::eventFilter(QObject *watched, QEvent *event) {
    if (d->chipScroll && watched == d->chipScroll->viewport() && event->type() == QEvent::Wheel) {
        // The wheel and the touchpad scroll the chip row sideways, whichever way they turn.
        const auto *wheel = static_cast<QWheelEvent *>(event);
        const QPoint pixels = wheel->pixelDelta(), angle = wheel->angleDelta();
        const auto larger = [](QPoint delta) {
            return std::abs(delta.x()) > std::abs(delta.y()) ? delta.x() : delta.y();
        };
        const int delta = !pixels.isNull() ? larger(pixels) : larger(angle) * (chipSize + 10) / 120;
        auto *bar = d->chipScroll->horizontalScrollBar();
        bar->setValue(bar->value() - delta);
        return true;
    }
    // While the header drags the panel, a release anywhere ends the drag, and so does a move
    // without the button when the release went to another window.
    if (d->headerDown && watched != d->header &&
        (event->type() == QEvent::MouseButtonRelease ||
         (event->type() == QEvent::MouseMove &&
          !(static_cast<QMouseEvent *>(event)->buttons() & Qt::LeftButton))))
        d->endHeaderDrag(true);
    if (watched == d->header) {
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() != Qt::LeftButton)
                break;
            // A drag whose release never came ends where it is first.
            if (d->headerDown)
                d->endHeaderDrag(true);
            d->headerDown = true;
            // Until the release: it may go to another widget or window.
            qApp->installEventFilter(this);
            d->headerDragging = false;
            d->headerPress = mouse->globalPosition().toPoint();
            d->headerStart = geometry();
            return true;
        }
        case QEvent::MouseMove: {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (!d->headerDown || !d->overlay)
                break;
            // A release that went elsewhere (another window) ends the drag, too.
            if (!(mouse->buttons() & Qt::LeftButton)) {
                d->endHeaderDrag(true);
                return true;
            }
            const QPoint moved = mouse->globalPosition().toPoint() - d->headerPress;
            if (!d->headerDragging && moved.manhattanLength() < 8)
                return true;
            d->headerDragging = true;
            d->header->setCursor(Qt::ClosedHandCursor);
            // The panel follows the pointer; the outline shows the edge it will snap to.
            const QRect bounds = d->overlay->rect().adjusted(-shadow, -shadow, shadow, shadow);
            QRect to = d->headerStart.translated(moved);
            to.moveLeft(std::clamp(to.left(), bounds.left(),
                                   std::max(bounds.left(), bounds.right() - to.width() + 1)));
            to.moveTop(std::clamp(to.top(), bounds.top(),
                                  std::max(bounds.top(), bounds.bottom() - to.height() + 1)));
            move(to.topLeft());
            const QSize size = d->overlay->size();
            const QSize keep = keepFree ? keepFree() : QSize();
            d->dropTarget =
                dropDock(size, d->overlay->mapFromGlobal(mouse->globalPosition()), keep);
            const auto target = placement(size, {}, keep, d->dropTarget);
            d->dropHint->setGeometry(
                resizedRect(size, target, target.side ? sideShare : sheetShare, keep));
            d->dropHint->show();
            d->dropHint->stackUnder(this);
            return true;
        }
        case QEvent::MouseButtonRelease:
            if (!d->headerDown)
                break;
            d->endHeaderDrag(true);
            return true;
        default:
            break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void Panel::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const auto &t = Design::theme();
    const QRectF body = QRectF(rect()).adjusted(shadow, shadow, -shadow, -shadow);
    const qreal corner = d->collapsed ? 18 : radius;
    // A soft, slightly lowered shadow, painted: a graphics effect cannot hold a web view.
    p.setPen(Qt::NoPen);
    for (int i = shadow; i > 0; --i) {
        const qreal fade = 1 - qreal(i) / shadow;
        p.setBrush(QColor(0, 0, 0, int((t.dark ? 14 : 8) * fade * fade + .5)));
        p.drawRoundedRect(body.adjusted(-i, -i + 4, i, i + 4), corner + i, corner + i);
    }
    // The overlay toolbar's material, in its solid state: the panel carries a page.
    Design::paintOverlayMaterial(p, body, corner, 1);
    if (d->collapsed)
        return;
    // The page sits on an opaque card, so a page that is still empty does not show the
    // frozen screen through it.
    if (d->pageHost) {
        const QRectF page =
            QRectF(d->pageHost->geometry().translated(d->content->pos())).adjusted(-1, -1, 1, 1);
        p.setBrush(t.dark ? QColor(30, 30, 34) : QColor(255, 255, 255));
        p.setPen(QPen(t.dark ? QColor(255, 255, 255, 22) : QColor(0, 0, 0, 20), 1));
        p.drawRoundedRect(page, 12, 12);
    }
    // The handle: along the top edge of a sheet, along the inner edge of a side panel.
    p.setPen(Qt::NoPen);
    p.setBrush(t.dark ? QColor(255, 255, 255, 60) : QColor(0, 0, 0, 40));
    if (!d->side)
        p.drawRoundedRect(QRectF(body.center().x() - 18, body.top() + 5, 36, 4), 2, 2);
    else
        p.drawRoundedRect(
            QRectF(d->left ? body.right() - 9 : body.left() + 5, body.center().y() - 18, 4, 36), 2,
            2);
}

void Panel::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    update();
}

void Panel::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    d->idle.stop();
}

void Panel::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    // Closed, or hidden with its overlay: nobody sees the pages.
    d->idle.start(idleRelease);
}
} // namespace SearchPanel
