// Search area results in a Ranslator window; see search_panel.hpp. The window itself is plain
// Qt Widgets, so every build compiles and tests it; only the web view (search_view.cpp) needs
// Qt WebEngine.
#include "search_panel.hpp"
#include "activation.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"
#include "visual_search.hpp"

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QProgressBar>
#include <QRegularExpression>
#include <QScreen>
#include <QSet>
#include <QShortcut>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>
#include <QVBoxLayout>

namespace SearchPanel {
#ifndef HAVE_WEBENGINE
std::function<View *(QWidget *)> createView;
std::function<void()> clearData;
#endif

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

QPoint placement(const QRect &available, const QSize &frame, const QRect &selection) {
    constexpr int gap = 16;
    int x = selection.right() + 1 + gap;
    if (x + frame.width() > available.right() + 1) {
        x = selection.left() - gap - frame.width();
        if (x < available.left())
            x = available.right() + 1 - frame.width();
    }
    x = qBound(available.left(), x, qMax(available.left(), available.right() + 1 - frame.width()));
    const int y = qBound(available.top(), selection.top(),
                         qMax(available.top(), available.bottom() + 1 - frame.height()));
    return {x, y};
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

bool available() { return static_cast<bool>(createView); }

namespace {
constexpr QSize defaultSize(560, 820);
// Uploads through the Rust core time out after 30 s; a reply that never comes (the request was
// replaced by another one) must not leave the window searching forever.
constexpr int uploadGuard = 45000;
// After a load, the upload box of TinEye's page may still be rendering: look again this often,
// this many times.
constexpr int pollInterval = 700, pollLimit = 40;
int nextRequest = 0;

QPushButton *headerTool(const QString &glyph, const QString &name, const QString &tip,
                        const QString &object) {
    auto *button = new GlassButton;
    button->setObjectName(object);
    button->setProperty("glyph", glyph);
    button->setProperty("quiet", true);
    button->setFixedSize(34, 34);
    button->setCursor(Qt::PointingHandCursor);
    button->setAccessibleName(name);
    button->setToolTip(tip);
    return button;
}
QColor surfaceColor() { return Design::theme().dark ? QColor(22, 22, 26) : QColor(238, 238, 242); }

class Window final : public QWidget {
    QImage image;
    QByteArray png;
    QString engine;
    View *view = nullptr;
    QWidget *header = nullptr, *hintRow = nullptr;
    QLabel *thumbnail = nullptr, *hint = nullptr;
    QComboBox *engineBox = nullptr;
    QPushButton *backButton = nullptr, *reloadButton = nullptr, *browserButton = nullptr,
                *closeButton = nullptr, *retryButton = nullptr;
    QProgressBar *progress = nullptr;
    QTimer poll, guard;
    // Where the search is: uploading through the Rust core (Bing, Yandex), opening Google first
    // so the user can answer its consent dialog, the Lens upload sent, waiting for TinEye's
    // upload box, the image given to it, results showing, or failed.
    enum class Stage { Uploading, WarmUp, Posted, WaitingForInput, Filled, Showing, Failed };
    Stage stage = Stage::Showing;
    Blocker blocked = Blocker::None;
    // A consent page or a robot check came up after the upload was sent; once it is gone the
    // upload is sent again, at most once for each kind.
    bool blockedSinceSend = false;
    QSet<int> resentAfter;
    QString requestId;
    int polls = 0;
    bool hintIsError = false;
    // A new search: the history goes once its engine's first page is there.
    bool freshHistory = false;

    void setHint(const QString &text, bool error = false) {
        hintIsError = error && !text.isEmpty();
        hint->setText(text);
        hint->setStyleSheet(
            hintIsError ? QString("color: %1; font-size: 12px;").arg(Design::errorColor().name())
                        : QString());
        hint->setProperty("muted", !hintIsError);
        hint->style()->unpolish(hint);
        hint->style()->polish(hint);
        hint->setAccessibleName(text);
        retryButton->setVisible(stage == Stage::Failed);
        hintRow->setVisible(!text.isEmpty());
    }
    void clearHint() {
        if (!hintIsError)
            setHint({});
    }
    void setBusy(bool indefinite) {
        progress->setRange(0, indefinite ? 0 : 100);
        if (!indefinite)
            progress->setValue(5);
        progress->show();
    }
    void updateButtons() {
        backButton->setEnabled(view && view->canGoBack());
        const bool pastes = engine == "google" || engine == "tineye";
        browserButton->setToolTip(
            pastes ? UiText::tr("Open %1 in your browser. Its results cannot move to another "
                                "browser, so the image is copied for you to paste there with "
                                "Ctrl+V.")
                         .arg(engineName(engine))
                   : UiText::tr("Open these results in your browser"));
    }
    void open(const QUrl &url) {
        if (VisualSearch::openUrl(url))
            return;
        QApplication::clipboard()->setText(url.toString(QUrl::FullyEncoded));
        setHint(
            UiText::tr("Could not open the browser. The results link was copied to the clipboard."),
            true);
    }
    void notify(const QString &text) {
        if (Modes::host().status)
            Modes::host().status(text);
    }
    // Google has set its cookies in this profile before (SOCS, also while its cookie dialog is
    // unanswered): the upload goes straight out. A dialog still open shows over the results.
    bool googleVisited() const {
        for (auto domain : view->cookieDomains("SOCS")) {
            while (domain.startsWith('.'))
                domain.remove(0, 1);
            if (engineHost("google", domain))
                return true;
        }
        return false;
    }
    static bool resultsPage(const QString &engine, const QUrl &url) {
        return engine == "google" && engineHost(engine, url.host()) && url.path() == "/search" &&
               QUrlQuery(url).hasQueryItem("vsrid");
    }
    void postLens() {
        stage = Stage::Posted;
        blockedSinceSend = false;
        const QByteArray boundary =
            "----RanslatorLens" + QUuid::createUuid().toString(QUuid::Id128).toLatin1();
        view->post(lensUpload(png, QDateTime::currentMSecsSinceEpoch(), boundary,
                              I18n::interfaceLanguage()));
    }
    void cancelUpload() {
        guard.stop();
        if (requestId.isEmpty())
            return;
        // The Rust core cancels whatever runs; an open overlay may own that request.
        if (!VisualSearch::overlay() && Modes::host().send)
            Modes::host().send({{"type", "visual_search_cancel"}, {"id", requestId}});
        requestId.clear();
    }
    void upload() {
        stage = Stage::Uploading;
        const auto &host = Modes::host();
        const QString directory =
            host.temporaryDirectory ? host.temporaryDirectory() : QDir::tempPath();
        // The Rust core deletes the file as soon as it has read it.
        const QString path = QDir(directory).filePath(
            "visual-search-" + QUuid::createUuid().toString(QUuid::Id128) + ".png");
        QFile file(path);
        if (!host.send || !file.open(QIODevice::WriteOnly) || file.write(png) != png.size()) {
            file.remove();
            return fail(UiText::tr("Could not prepare the selected area. Select it again."));
        }
        file.close();
        requestId = QString("results-%1").arg(++nextRequest);
        host.send({{"type", "visual_search_upload"},
                   {"id", requestId},
                   {"path", path},
                   {"engine", engine}});
        guard.start(uploadGuard);
    }
    void fail(const QString &text) {
        stage = Stage::Failed;
        progress->hide();
        setHint(text, true);
        retryButton->setFocus();
    }
    // Looks at the page: a consent dialog or robot check is left to the user and named in the
    // header; otherwise the search moves on.
    void check() {
        if (!view)
            return;
        const QUrl at = view->url();
        view->run(probeScript(), [self = QPointer<Window>(this), at](const QVariant &result) {
            if (self)
                self->checked(at, QJsonDocument::fromJson(result.toString().toUtf8()).object());
        });
    }
    void checked(const QUrl &at, const QJsonObject &probe) {
        const auto found = blocker(engine, at, probe);
        if (found != Blocker::None) {
            blocked = found;
            if (stage == Stage::Posted)
                blockedSinceSend = true;
            // Answering often closes a dialog without a new page: look again until it is gone.
            poll.start();
            progress->hide();
            setHint(found == Blocker::Consent
                        ? UiText::tr("Choose your cookie settings for %1 below. The search "
                                     "continues afterwards.")
                              .arg(engineName(engine))
                        : UiText::tr("%1 wants to check that you are not a robot. Complete the "
                                     "check below.")
                              .arg(engineName(engine)));
            return;
        }
        const auto was = std::exchange(blocked, Blocker::None);
        if (was != Blocker::None)
            setHint(UiText::tr("Searching with %1…").arg(engineName(engine)));
        // A page that finishes while the Rust core uploads belongs to the previous search.
        if (stage == Stage::Uploading)
            return;
        if (stage == Stage::WarmUp) {
            postLens();
            return;
        }
        if (stage == Stage::Posted && was != Blocker::None && blockedSinceSend &&
            !resentAfter.contains(int(was)) && !resultsPage(engine, at)) {
            resentAfter.insert(int(was));
            postLens();
            return;
        }
        if (stage == Stage::WaitingForInput) {
            if (probe["file"].toBool())
                return fill();
            if (polls++ < pollLimit)
                poll.start();
            return;
        }
        clearHint();
    }
    void fill() {
        stage = Stage::Filled;
        poll.stop();
        view->run(fillScript(png), [self = QPointer<Window>(this)](const QVariant &result) {
            if (!self || result.toString() == "filled")
                return;
            self->stage = Stage::WaitingForInput;
            self->poll.start();
        });
    }
    void navigationFinished(bool) {
        polls = 0;
        if (stage != Stage::Uploading)
            progress->hide();
        updateButtons();
        check();
    }
    bool navigationRequested(const QUrl &url, bool mainFrame) {
        const auto decision = navigation(engine, url, mainFrame);
        if (decision.route == Route::Browser)
            open(decision.url);
        return decision.route == Route::Stay;
    }
    void openInBrowser() {
        const QUrl at = view ? view->url() : QUrl();
        const bool movable = engine == "bing" || engine == "yandex";
        if (movable && stage != Stage::Failed && engineHost(engine, at.host()) &&
            (at.scheme() == "https" || at.scheme() == "http")) {
            open(at);
            return;
        }
        // Google Lens and TinEye results belong to this window's session: the browser gets
        // the image to paste on the engine's own page, as without this window.
        QApplication::clipboard()->setImage(image);
        if (!VisualSearch::openUrl(pasteUrl(engine))) {
            setHint(UiText::tr("Could not open the browser."), true);
            return;
        }
        const auto text =
            UiText::tr("Image copied. Paste it on %1 with Ctrl+V.").arg(engineName(engine));
        notify(text);
        setHint(text);
    }
    void createWebView() {
        view = createView(this);
        view->navigationRequested = [this](const QUrl &url, bool mainFrame) {
            return navigationRequested(url, mainFrame);
        };
        view->newWindowRequested = [this](const QUrl &url) {
            const auto decision = newWindow(engine, url);
            if (decision.route == Route::Browser)
                open(decision.url);
        };
        view->downloadRequested = [this](const QUrl &url) {
            // Files are not saved from this window; the browser downloads what it can reach.
            const auto scheme = url.scheme().toLower();
            if (scheme == "https" || scheme == "http")
                open(url);
        };
        view->urlChanged = [this](const QUrl &url) {
            // Back stays with this search: pages of an earlier engine would open in the browser.
            if (freshHistory && engineHost(engine, url.host())) {
                freshHistory = false;
                view->clearHistory();
            }
            updateButtons();
        };
        view->loadStarted = [this] {
            if (stage != Stage::Uploading)
                setBusy(false);
        };
        view->loadProgress = [this](int percent) {
            if (progress->maximum() > 0)
                progress->setValue(qMax(5, percent));
        };
        view->loadFinished = [this](bool ok) { navigationFinished(ok); };
        view->crashed = [this] {
            progress->hide();
            setHint(UiText::tr("The page stopped working. Press Reload."), true);
        };
        view->widget()->setObjectName("searchPanelView");
        view->widget()->setAccessibleName(UiText::tr("Search results"));
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), surfaceColor());
        // A hairline between the header and the page.
        p.fillRect(QRect(0, view->widget()->geometry().top() - 1, width(), 1),
                   Design::theme().dark ? QColor(255, 255, 255, 24) : QColor(0, 0, 0, 22));
    }
    void closeEvent(QCloseEvent *event) override {
        cancelUpload();
        const QSize kept = isMaximized() || isFullScreen() ? normalGeometry().size() : size();
        const auto saved = Modes::host().config ? Modes::host()
                                                      .config()["modes"]
                                                      .toObject()["visual_search"]
                                                      .toObject()["results_size"]
                                                      .toArray()
                                                : QJsonArray();
        const QJsonArray remembered{kept.width(), kept.height()};
        if (saved != remembered && Modes::host().rememberOption)
            Modes::host().rememberOption("visual_search", "results_size", remembered);
        QWidget::closeEvent(event);
    }

  public:
    explicit Window(QScreen *screen) : QWidget(nullptr, Qt::Window) {
        setAttribute(Qt::WA_DeleteOnClose);
        setObjectName("searchPanel");
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);

        header = new QWidget;
        header->setObjectName("searchPanelHeader");
        auto *row = new QHBoxLayout(header);
        row->setContentsMargins(12, 8, 8, 8);
        row->setSpacing(4);
        thumbnail = new QLabel;
        thumbnail->setObjectName("searchPanelImage");
        thumbnail->setFixedSize(34, 34);
        thumbnail->setAccessibleName(UiText::tr("Searched area"));
        thumbnail->setToolTip(UiText::tr("Searched area"));
        row->addWidget(thumbnail);
        row->addSpacing(6);
        engineBox = new GlassComboBox;
        engineBox->setObjectName("searchPanelEngine");
        engineBox->setAccessibleName(UiText::tr("Image search engine"));
        engineBox->setToolTip(UiText::tr("Search this image with another engine"));
        for (const auto &item : engines())
            engineBox->addItem(item.name, item.id);
        row->addWidget(engineBox);
        row->addStretch();
        backButton = headerTool("back", UiText::tr("Back"), UiText::tr("Back (Alt+Left)"),
                                "searchPanelBack");
        reloadButton =
            headerTool("loop", UiText::tr("Reload"), UiText::tr("Reload"), "searchPanelReload");
        browserButton =
            headerTool("browser", UiText::tr("Open in browser"), {}, "searchPanelBrowser");
        closeButton =
            headerTool("close", UiText::tr("Close"), UiText::tr("Close (Esc)"), "searchPanelClose");
        for (auto *button : {backButton, reloadButton, browserButton, closeButton})
            row->addWidget(button);
        layout->addWidget(header);

        hintRow = new QWidget;
        hintRow->setObjectName("searchPanelHintRow");
        auto *hintLayout = new QHBoxLayout(hintRow);
        hintLayout->setContentsMargins(16, 0, 12, 6);
        hintLayout->setSpacing(8);
        hint = new QLabel;
        hint->setObjectName("searchPanelHint");
        hint->setWordWrap(true);
        hint->setTextInteractionFlags(Qt::TextSelectableByMouse);
        hintLayout->addWidget(hint, 1);
        retryButton = new GlassButton(UiText::tr("Retry"));
        retryButton->setObjectName("searchPanelRetry");
        retryButton->setFixedHeight(30);
        retryButton->hide();
        hintLayout->addWidget(retryButton, 0, Qt::AlignTop);
        hintRow->hide();
        layout->addWidget(hintRow);

        progress = new QProgressBar;
        progress->setObjectName("searchPanelProgress");
        progress->setTextVisible(false);
        progress->setFixedHeight(2);
        progress->hide();
        layout->addWidget(progress);
        layout->addSpacing(1); // The hairline under the header.

        createWebView();
        layout->addWidget(view->widget(), 1);

        connect(engineBox, &QComboBox::currentIndexChanged, this, [this] {
            const auto chosen = engineBox->currentData().toString();
            if (chosen != engine)
                search(chosen);
        });
        connect(backButton, &QPushButton::clicked, this, [this] { view->back(); });
        connect(reloadButton, &QPushButton::clicked, this, [this] { reload(); });
        connect(browserButton, &QPushButton::clicked, this, [this] { openInBrowser(); });
        connect(closeButton, &QPushButton::clicked, this, &QWidget::close);
        connect(retryButton, &QPushButton::clicked, this, [this] { search(engine); });
        auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
        connect(escape, &QShortcut::activated, this, &QWidget::close);
        for (const auto &key : {QKeySequence(Qt::ALT | Qt::Key_Left), QKeySequence(Qt::Key_Back)})
            connect(new QShortcut(key, this), &QShortcut::activated, this, [this] {
                if (view->canGoBack())
                    view->back();
            });
        connect(new QShortcut(QKeySequence::Refresh, this), &QShortcut::activated, this,
                [this] { reload(); });

        poll.setSingleShot(true);
        poll.setInterval(pollInterval);
        connect(&poll, &QTimer::timeout, this, [this] {
            if (stage == Stage::WaitingForInput || blocked != Blocker::None)
                check();
        });
        guard.setSingleShot(true);
        connect(&guard, &QTimer::timeout, this, [this] {
            requestId.clear();
            fail(UiText::tr("%1 did not answer in time. Check the network and retry.")
                     .arg(engineName(engine)));
        });
        // A window still open when the application quits goes first, before its web engine.
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { delete this; });

        resize(initialSize(screen));
    }
    ~Window() override {
        cancelUpload();
        // The page and its renderer go with the window; the profile stays.
        delete std::exchange(view, nullptr);
    }
    static QSize initialSize(QScreen *screen) {
        QSize size = defaultSize;
        if (Modes::host().config) {
            const auto saved = Modes::host()
                                   .config()["modes"]
                                   .toObject()["visual_search"]
                                   .toObject()["results_size"]
                                   .toArray();
            if (saved.size() == 2 && saved[0].toInt() >= 320 && saved[1].toInt() >= 320)
                size = QSize(saved[0].toInt(), saved[1].toInt());
        }
        if (screen) {
            const auto room = screen->availableGeometry().size() - QSize(32, 32);
            size = size.boundedTo(room).expandedTo(QSize(320, 320));
        }
        return size;
    }
    void setImage(const QImage &picture) {
        image = picture;
        png.clear();
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        const qreal ratio = devicePixelRatioF();
        QPixmap tile(thumbnail->size() * ratio);
        tile.setDevicePixelRatio(ratio);
        tile.fill(Qt::transparent);
        QPainter p(&tile);
        p.setRenderHint(QPainter::Antialiasing);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        QPainterPath clip;
        const QRectF box(QPointF(), QSizeF(thumbnail->size()));
        clip.addRoundedRect(box, 8, 8);
        p.setClipPath(clip);
        const auto fitted = image.scaled(thumbnail->size() * ratio, Qt::KeepAspectRatioByExpanding,
                                         Qt::SmoothTransformation);
        const QRectF source((fitted.width() - box.width() * ratio) / 2,
                            (fitted.height() - box.height() * ratio) / 2, box.width() * ratio,
                            box.height() * ratio);
        p.drawImage(box, fitted, source);
        p.end();
        thumbnail->setPixmap(tile);
    }
    void search(const QString &id) {
        engine = knownEngine(id) ? id : QStringLiteral("google");
        {
            const QSignalBlocker block(engineBox);
            engineBox->setCurrentIndex(qMax(0, engineBox->findData(engine)));
        }
        const auto title = UiText::tr("Results from %1").arg(engineName(engine));
        setWindowTitle(title);
        setAccessibleName(title);
        cancelUpload();
        poll.stop();
        blocked = Blocker::None;
        freshHistory = true;
        blockedSinceSend = false;
        resentAfter.clear();
        polls = 0;
        stage = Stage::Showing;
        setHint(UiText::tr("Searching with %1…").arg(engineName(engine)));
        setBusy(true);
        updateButtons();
        if (engine == "google") {
            // The first search opens Google itself, as a browser would, so a consent dialog
            // comes up there; once a choice is stored the upload goes straight out.
            if (googleVisited()) {
                postLens();
            } else {
                stage = Stage::WarmUp;
                view->load(QUrl("https://www.google.com/"));
            }
        } else if (engine == "tineye") {
            stage = Stage::WaitingForInput;
            view->load(QUrl("https://tineye.com/"));
        } else {
            upload();
        }
    }
    void reload() {
        if (stage == Stage::Failed || stage == Stage::Uploading || view->url().isEmpty() ||
            view->url().scheme() == "about")
            search(engine);
        else
            view->reload();
    }
    bool receive(const QJsonObject &message) {
        if (requestId.isEmpty() || message["id"].toString() != requestId)
            return false;
        requestId.clear();
        guard.stop();
        const auto type = message["type"].toString();
        if (type == "visual_search_url") {
            stage = Stage::Showing;
            setBusy(false);
            view->load(QUrl(message["url"].toString()));
        } else if (type == "visual_search_error") {
            fail(message["text"].toString());
        }
        return true;
    }
};

QPointer<Window> current;
} // namespace

void search(const QImage &image, const QString &engine, const QRect &selection, QScreen *screen) {
    if (!available() || image.isNull())
        return;
    const bool opened = !current;
    if (opened)
        current = new Window(screen);
    current->setImage(image);
    if (opened && screen && selection.isValid() &&
        !QGuiApplication::platformName().startsWith("wayland")) {
        // Wayland compositors place new windows themselves.
        current->move(placement(screen->availableGeometry(), current->size(), selection));
    }
    Activation::bringToFront(current);
    current->search(engine);
}

bool receive(const QJsonObject &message) { return current && current->receive(message); }

QWidget *window() { return current; }
} // namespace SearchPanel
