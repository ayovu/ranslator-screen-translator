// Search area results inside the overlay; see search_panel.hpp. The panel itself is plain Qt
// Widgets, so every build compiles and tests it; only the web view (search_view.cpp) needs
// Qt WebEngine.
#include "search_panel.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"
#include "visual_search.hpp"

#include <QAbstractButton>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QStackedLayout>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <vector>

namespace SearchPanel {
#ifndef HAVE_WEBENGINE
std::function<View *(QWidget *)> createView;
std::function<void()> clearData;
#endif
int stageTimeout = 20000;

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

bool shouldUse(bool built, const QJsonObject &options, const QString &engine) {
    return built && options["results_in_app"].toBool(true) && knownEngine(engine);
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

Decision navigation(const QString &engine, const QUrl &url, bool mainFrame) {
    // Frames inside the page (a Cloudflare check, a consent dialog, embedded results) belong to
    // it; only where the page itself goes is decided here.
    if (!mainFrame)
        return {Route::Stay, {}};
    const QString scheme = url.scheme().toLower();
    if (scheme == "about")
        return {Route::Stay, {}};
    if (scheme == "mailto" || scheme == "tel")
        return {Route::Browser, url};
    if (scheme != "https" && scheme != "http")
        return {Route::Refuse, {}};
    const QString path = url.path();
    if (engine == "google" && engineHost(engine, url.host()) &&
        (path == "/url" || path == "/goto")) {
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
    // Click trackers that redirect to the result: the browser follows them.
    if ((engine == "bing" && path.startsWith("/ck/")) ||
        (engine == "yandex" && path.startsWith("/clck/")))
        return {Route::Browser, url};
    if (engineHost(engine, url.host()))
        return {Route::Stay, {}};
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
    if (engine == "yandex" && (path.contains("showcaptcha") || path.contains("checkcaptcha")))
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

Placement placement(QSize overlay, const QRectF &selection, QSize keep) {
    constexpr int margin = 12;
    Placement result;
    // Beside the selection when the screen is wide enough for both, as on a tablet in
    // landscape; under it, as a bottom sheet, on narrow or portrait screens. A side panel of the
    // smallest width must also leave the toolbar room beside it: a sheet leaves it a full row.
    result.side = overlay.width() >= 1100 && overlay.width() >= overlay.height() &&
                  (keep.width() <= 0 || roomShare(overlay, true, keep) >= minSide);
    if (result.side) {
        // Engines lay their results out for at least about 600 px.
        const int width = std::clamp(int(overlay.width() * 0.4), 400, 680);
        const bool left = selection.isValid() && selection.center().x() > overlay.width() / 2.0;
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

void remember(const QImage &image, const QString &engine, const QUrl &url) {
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
               {"url", movable(engine) ? url.toString(QUrl::FullyEncoded) : QString()}});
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

namespace {
// While a consent dialog or robot check is on the page, or TinEye's upload box has not come
// yet, the page is read again this often.
constexpr int pollInterval = 700;
// Transparent margin around the panel body for its soft shadow.
constexpr int shadow = 14;
constexpr qreal radius = 22;
constexpr int chipSize = 40;
int nextRequest = 0;

// Where a result's search is: uploading through the Rust core (Bing, Yandex), opening Google
// first so the user can answer its consent dialog, the Lens upload sent, waiting for TinEye's
// upload box, the image given to it, loading a results URL, results showing, or failed.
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

// A result as a round-cornered thumbnail. The current one has an accent ring; a small dot says
// that it is loading (accent), waits for the user (amber) or failed (red).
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

class ResultChip final : public QAbstractButton {
  public:
    QPixmap thumb;
    State state = State::Loading;
    explicit ResultChip(QWidget *parent) : QAbstractButton(parent) {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        setFixedSize(chipSize + 6, chipSize + 6);
    }

  protected:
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
            p.setPen(QPen(t.dark ? QColor(255, 255, 255, underMouse() ? 90 : 40)
                                 : QColor(0, 0, 0, underMouse() ? 80 : 34),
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
        if (dot.isValid()) {
            const QRectF mark(box.right() - 9, box.top() - 1, 10, 10);
            p.setPen(QPen(t.dark ? QColor(40, 40, 44) : Qt::white, 2));
            p.setBrush(dot);
            p.drawEllipse(mark);
        }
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

// The state card: a spinner while loading, a mark for errors, a title, a detail line and the
// actions Retry and Try another engine.
class StateCard final : public QWidget {
    QTimer spin;
    qreal angle = 0;

  public:
    State state = State::Loading;
    QLabel *title, *detail;
    QPushButton *retry, *other;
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
    // A new search: the page history goes once its engine's first page is there.
    bool freshHistory = false;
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
    bool placed = false, side = true, left = false;
    QRect body;
    Grip *grip = nullptr;
    // The panel's height (a sheet) or width (a side panel) when a drag of the handle began.
    int dragStart = 0;

    QComboBox *engineBox = nullptr;
    QPushButton *backButton = nullptr, *reloadButton = nullptr, *browserButton = nullptr,
                *closeButton = nullptr;
    QScrollArea *chipScroll = nullptr;
    QWidget *chipRow = nullptr;
    QHBoxLayout *chipLayout = nullptr;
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
    // The overlay closes before the browser opens, as Circle to Search does when a result
    // opens: the frozen screen would cover the browser. It closes first because on Wayland Qt
    // asks the focused window for an activation token before it starts the browser, and a
    // window that closes meanwhile drops that request and the browser with it. The overlay
    // is deleted later, so the panel is still here afterwards.
    void leave() {
        if (q->leave)
            q->leave();
    }
    void openLink(const QUrl &url) {
        leave();
        open(url);
    }
    void openInBrowser() {
        if (!current)
            return;
        const QUrl at = current->view ? current->view->url() : QUrl();
        if (movable(current->engine) && current->stage == Stage::Showing &&
            engineHost(current->engine, at.host()) &&
            (at.scheme() == "https" || at.scheme() == "http")) {
            openLink(at);
            return;
        }
        // Results the panel could not show, such as Bing's start page shown instead: the
        // browser opens the results link with its own cookies.
        if (movable(current->engine) && current->url.isValid()) {
            openLink(current->url);
            return;
        }
        // Google Lens and TinEye results belong to the panel's session: the browser gets the
        // image to paste on the engine's own page, as without the panel.
        const QString engine = current->engine;
        QApplication::clipboard()->setImage(current->image);
        leave();
        if (!VisualSearch::openUrl(pasteUrl(engine))) {
            notify(UiText::tr("Could not open the browser."));
            return;
        }
        notify(UiText::tr("Image copied. Paste it on %1 with Ctrl+V.").arg(engineName(engine)));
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
    View *ensureView(Result *r) {
        if (r->view)
            return r->view;
        evict(r);
        r->view = createView(pageHost);
        auto *view = r->view;
        view->widget()->setObjectName("searchPanelView");
        view->widget()->setAccessibleName(UiText::tr("Search results"));
        stack->addWidget(view->widget());
        view->navigationRequested = [this, r](const QUrl &url, bool mainFrame) {
            const auto decision = navigation(r->engine, url, mainFrame);
            if (decision.route == Route::Browser)
                openLink(decision.url);
            return decision.route == Route::Stay;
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
            // Back stays with this search: pages of an earlier engine would open in the browser.
            if (r->freshHistory && engineHost(r->engine, url.host())) {
                r->freshHistory = false;
                r->view->clearHistory();
            }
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
        // The oldest result goes when there are too many to show as chips.
        while (int(results.size()) >= maxResults)
            remove(results.front().get());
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
        QObject::connect(r->chip, &QAbstractButton::clicked, q, [this, r] { select(r); });
        results.push_back(std::move(owned));
        updateChipTip(r);
        return r;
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
        chipScroll->ensureWidgetVisible(r->chip, 8, 0);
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
    // Bing sends a results link to its Images start page instead when it doubts that a person
    // is searching; a browser with its own cookies still opens the link.
    static bool startPage(const QString &engine, const QUrl &url) {
        const QString path = url.path();
        return engine == "bing" && engineHost(engine, url.host()) &&
               (path == "/images" || path == "/images/") && !QUrlQuery(url).hasQueryItem("q");
    }
    static bool resultsPage(const QString &engine, const QUrl &url) {
        if (!engineHost(engine, url.host()) || startPage(engine, url))
            return false;
        if (engine == "google")
            return url.path() == "/search";
        if (engine == "tineye")
            return url.path().startsWith("/search");
        return true;
    }
    void start(Result *r) {
        cancelUpload(r);
        r->timer.stop();
        r->poll.stop();
        r->blocked = Blocker::None;
        r->blockedSinceSend = false;
        r->resentAfter.clear();
        r->url.clear();
        if (r->engine == "google") {
            auto *view = ensureView(r);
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
        r->freshHistory = true;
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
            if (was != Blocker::None && r->blockedSinceSend && !r->resentAfter.contains(int(was))) {
                r->resentAfter.insert(int(was));
                postLens(r);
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
                unavailable(r, UiText::tr("%1 showed its start page instead of the results. Open "
                                          "them in your browser, or try another engine.")
                                   .arg(engineName(r->engine)));
            return;
        case Stage::Showing:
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
        setState(r, State::Showing);
        // Saved once per engine; a reopened search was saved before.
        if (!r->recorded.contains(r->engine)) {
            r->recorded.insert(r->engine);
            remember(r->image, r->engine, r->url);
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
        backButton->setEnabled(page && current->view->canGoBack());
        reloadButton->setEnabled(current != nullptr);
        browserButton->setEnabled(current != nullptr);
        if (!current)
            return;
        browserButton->setToolTip(
            movable(current->engine)
                ? UiText::tr("Open these results in your browser")
                : UiText::tr("Open %1 in your browser. Its results cannot move to another "
                             "browser, so the image is copied for you to paste there with "
                             "Ctrl+V.")
                      .arg(engineName(current->engine)));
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
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(shadow + 10, shadow + 8, shadow + 10, shadow + 10);
    layout->setSpacing(6);

    // A handle line: the panel reads as a sheet over the frozen screen.
    auto *header = new QHBoxLayout;
    header->setSpacing(2);
    d->engineBox = new GlassComboBox;
    d->engineBox->setObjectName("searchPanelEngine");
    Design::styleOverlayChip(d->engineBox);
    d->engineBox->setAccessibleName(UiText::tr("Image search engine"));
    d->engineBox->setToolTip(UiText::tr("Search this image with another engine"));
    d->engineBox->setFocusPolicy(Qt::TabFocus);
    for (const auto &item : engines())
        d->engineBox->addItem(item.name, item.id);
    header->addWidget(d->engineBox);
    header->addStretch();
    d->backButton =
        tool("back", UiText::tr("Back"), UiText::tr("Back (Alt+Left)"), "searchPanelBack");
    d->reloadButton = tool("loop", UiText::tr("Reload"), UiText::tr("Reload"), "searchPanelReload");
    d->browserButton = tool("browser", UiText::tr("Open in browser"), {}, "searchPanelBrowser");
    d->closeButton = tool("close", UiText::tr("Close results"), UiText::tr("Close results (Esc)"),
                          "searchPanelClose");
    for (auto *button : {d->backButton, d->reloadButton, d->browserButton, d->closeButton})
        header->addWidget(button);
    layout->addLayout(header);

    // The results of this overlay, newest last.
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
    layout->addWidget(d->chipScroll);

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

    d->otherMenu = new QMenu(this);
    d->otherMenu->setObjectName("searchPanelOtherEngines");

    connect(d->engineBox, &QComboBox::currentIndexChanged, this,
            [this] { d->switchEngine(d->engineBox->currentData().toString()); });
    connect(d->backButton, &QPushButton::clicked, this, [this] {
        if (d->current && d->current->view && d->current->view->canGoBack())
            d->current->view->back();
    });
    connect(d->reloadButton, &QPushButton::clicked, this, [this] { d->reload(); });
    connect(d->browserButton, &QPushButton::clicked, this, [this] { d->openInBrowser(); });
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
    for (const auto &key : {QKeySequence(Qt::ALT | Qt::Key_Left), QKeySequence(Qt::Key_Back)}) {
        auto *shortcut = new QShortcut(key, this);
        shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(shortcut, &QShortcut::activated, this, [this] {
            if (d->current && d->current->view && d->current->view->canGoBack())
                d->current->view->back();
        });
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
    if (image.isNull() || !available())
        return;
    auto *r = d->add(image, engine, area);
    // Current before the panel opens, so it opens on the side away from this area.
    d->current = r;
    present();
    d->start(r);
    d->select(r);
}

void Panel::reopen(const QJsonObject &saved) {
    const QImage image(saved["image"].toString());
    const auto engine = saved["engine"].toString();
    if (image.isNull() || !available())
        return;
    auto *r = d->add(image, engine, {});
    // A saved search is in History already.
    r->recorded.insert(r->engine);
    const QUrl url(saved["url"].toString());
    d->current = r;
    present();
    if (movable(r->engine) && url.isValid() && engineHost(r->engine, url.host()) &&
        url.scheme() == "https") {
        r->url = url;
        d->loadResults(r);
    } else {
        d->start(r);
    }
    d->select(r);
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
    // The side is chosen when the panel opens; it does not jump with each new selection.
    if (!d->placed) {
        d->placed = true;
        const auto at = placement(size, d->current ? d->current->area : QRectF(), keep);
        d->left = at.side && at.rect.center().x() < size.width() / 2;
    }
    // A selection in the right half puts a side panel on the left.
    const auto at =
        placement(size, d->left ? QRectF(size.width() - 2, 0, 1, 1) : QRectF(1, 0, 1, 1), keep);
    d->side = at.side;
    const QRect before = d->body;
    d->body = resizedRect(size, at, at.side ? sideShare : sheetShare, keep);
    setGeometry(d->body.adjusted(-shadow, -shadow, shadow, shadow));
    // The handle covers the panel's inner edge, outside the controls: the top edge of a sheet,
    // the edge of a side panel that faces the screen.
    const QRect body(shadow, shadow, d->body.width(), d->body.height());
    const int inset = int(radius);
    if (!d->side) {
        d->grip->setGeometry(body.left() + inset, body.top() - 6, body.width() - 2 * inset, 14);
        d->grip->setCursor(Qt::SizeVerCursor);
    } else {
        d->grip->setGeometry(d->left ? body.right() - 9 : body.left() - 6, body.top() + inset, 16,
                             body.height() - 2 * inset);
        d->grip->setCursor(Qt::SizeHorCursor);
    }
    d->grip->raise();
    if (d->body != before && !before.isNull() && sizeChanged)
        sizeChanged();
}

QRect Panel::freeArea() const {
    if (!d->overlay)
        return {};
    const QRect all = d->overlay->rect();
    if (isHidden())
        return all;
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
    hide();
    if (visibilityChanged)
        visibilityChanged();
}

int Panel::count() const { return int(d->results.size()); }
State Panel::state() const { return d->current ? d->current->state : State::Loading; }
QString Panel::engine() const { return d->current ? d->current->engine : QString(); }

void Panel::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const auto &t = Design::theme();
    const QRectF body = QRectF(rect()).adjusted(shadow, shadow, -shadow, -shadow);
    // A soft, slightly lowered shadow, painted: a graphics effect cannot hold a web view.
    p.setPen(Qt::NoPen);
    for (int i = shadow; i > 0; --i) {
        const qreal fade = 1 - qreal(i) / shadow;
        p.setBrush(QColor(0, 0, 0, int((t.dark ? 14 : 8) * fade * fade + .5)));
        p.drawRoundedRect(body.adjusted(-i, -i + 4, i, i + 4), radius + i, radius + i);
    }
    // The overlay toolbar's material, in its solid state: the panel carries a page.
    Design::paintOverlayMaterial(p, body, radius, 1);
    // The page sits on an opaque card, so a page that is still empty does not show the
    // frozen screen through it.
    if (d->pageHost) {
        const QRectF page = QRectF(d->pageHost->geometry()).adjusted(-1, -1, 1, 1);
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

} // namespace SearchPanel
