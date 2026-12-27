// Visual search: select a screen area and search it on the web, like Circle to Search.
//
// The overlay freezes the monitor the shortcut was used on. Dragging selects a rectangle;
// scribbling or circling selects the bounding box of the stroke. The selection can then be
// moved and resized, and a floating action bar offers image search (uploaded by the Rust
// controller, see src/modes/visual_search.rs), text search, translation in place (Translate
// screen's rendering, limited to the selection), copy and save. The mode switcher keeps the
// selection: Snapshot and Translate screen open over the same frozen screen with it.
// Nothing leaves the computer until the user selects an area and chooses a search.
// QR codes in a selected area are found on their own, on this computer, and shown in a card
// (qr_card.hpp, src/modes/qr.rs); the whole screen is scanned when asked to.
#include "visual_search.hpp"
#include "background.hpp"
#include "capture.hpp"
#include "design.hpp"
#include "desktop.hpp"
#include "file_chooser.hpp"
#include "i18n.hpp"
#include "qr_card.hpp"
#include "screen_translate.hpp"
#include "search_panel.hpp"
#include "timing.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QScreen>
#include <QShortcut>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>
#include <QVariantAnimation>
#include <cmath>
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
#include <QRhiWidget>
#endif

namespace VisualSearch {
std::function<bool(const QUrl &)> openUrl = [](const QUrl &url) { return Desktop::openUrl(url); };

namespace {
using SearchPanel::engineName;
using SearchPanel::engines;
// Engines the browser uploads to itself: the overlay copies the image and opens the engine's
// page, where the user pastes it (see PASTE_ENGINES in src/modes/visual_search.rs).
bool pastesImage(const QString &id) { return id == "google" || id == "tineye"; }
// Whether Search image shows the results in the overlay's panel (search_panel.hpp).
bool inPanel(const QJsonObject &options, const QString &id) {
    return SearchPanel::shouldUse(SearchPanel::available(), options, id);
}
// Search engines do not need more detail than this; smaller uploads are faster and more private.
constexpr int uploadLimit = 2048;

void notify(const QString &text) {
    if (Modes::host().status)
        Modes::host().status(text);
}

// Settings → Modes → Image search while Settings is open.
QPointer<QComboBox> settingsEngine;
// The toolbar's engine is the saved Image search setting, not a second value: it is remembered
// at once, and an open Settings dialog shows it unless its own choice was changed there.
void rememberEngine(const QString &chosen) {
    const auto &host = Modes::host();
    const auto saved =
        host.config
            ? host.config()["modes"].toObject()["visual_search"].toObject()["engine"].toString(
                  "google")
            : QString();
    if (settingsEngine && settingsEngine->currentData().toString() == saved)
        settingsEngine->setCurrentIndex(qMax(0, settingsEngine->findData(chosen)));
    if (host.rememberOption)
        host.rememberOption("visual_search", "engine", chosen);
}

class Overlay;
QPointer<Overlay> current;
int nextRequest = 0;
// A History search to reopen once the overlay for it has captured the screen.
QJsonObject pendingReopen;
// The next captured screen is scanned for QR codes at once (tray, --scan-qr).
bool pendingScan = false;

// Marks a bar control so tests and assistive tooling can find it by role.
QPushButton *tagged(QPushButton *button, const QString &name) {
    button->setProperty("visualSearchAction", name);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

class Overlay final : public QWidget {
    QImage image;
    qreal captureRatio = 1;
    QWidget *modes = nullptr;
    QJsonObject options;
    QString engine;
    enum class Drag { None, Stroke, Move, Resize } drag = Drag::None;
    Qt::Edges resizeEdges;
    QPolygonF stroke;
    QPointF pressPoint;
    QRectF selection, pressSelection;
    bool selected = false, userMovedBar = false, busy = false, firstSelection = true;
    // The toolbar's size at its most compact, measured once.
    QSize compactBar;
    OverlayBar *bar = nullptr;
    OverlayHint *status = nullptr;
    QPushButton *searchButton = nullptr, *moreButton = nullptr;
    // Search text and Translate: on a screen narrower than the compact toolbar they show only
    // their icons.
    QList<QPushButton *> textActions;
    QMenu *moreMenu = nullptr;
    QAction *saveAction = nullptr, *pasteAction = nullptr;
    // The results panel (builds with WebEngine); it stays hidden until the first search.
    SearchPanel::Panel *panel = nullptr;
    QList<QWidget *> actions;
    QComboBox *engineBox = nullptr;
    QTimer glowTimer;
    QElapsedTimer activity;
    qreal phase = 0;
    QVariantAnimation appear;
    qreal reveal = 1;
    int requestId = 0;
    QString fallbackUrl;
    // The last request, which the primary button repeats as Retry after an error:
    // "upload", or the purpose of a text request ("search" or "translate").
    QString lastRequest, failedRequest;
    // Translate: the selection translated in place, and its small result bar (status, Copy,
    // Open in translator, hide).
    std::unique_ptr<ScreenTranslate::AreaTranslation> translation;
    OverlayBar *resultBar = nullptr;
    QLabel *resultStatus = nullptr;
    QPushButton *resultCopy = nullptr, *resultOpen = nullptr;
    // The output the overlay froze, to show it there again after it stepped aside.
    QPointer<QScreen> output;
    // A result went to the browser: the overlay hides once the browser takes over, or closes
    // when it holds no search results to come back to.
    bool leaving = false, closing = false;
    // QR codes: the card, the button for the whole screen while nothing is selected, and the
    // scan in flight. `qrAsked` is a scan the user asked for, which also says when it finds
    // nothing; the scan of every new selection stays silent.
    QrCard::Card *qrCard = nullptr;
    OverlayBar *scanBar = nullptr;
    QTimer qrTimer;
    QString qrRequest;
    bool qrSent = false, qrAsked = false, qrWhole = false;
    // Where the scanned pixels start in the image, and the codes' outlines (image pixels).
    QPoint qrOrigin;
    QRect qrWanted;
    QList<QPolygonF> qrOutlines;

    QString hint() const {
        return UiText::tr("Circle or drag over what you want to search · Esc to cancel");
    }
    // The hint pill: under the bar once there is a selection, at the top centre before.
    void setStatus(const QString &text, bool error = false) {
        status->showMessage(text, 0, error);
        placeStatus();
    }
    bool panelShown() const { return panel && panel->isVisible(); }
    // The instructions show exactly while the overlay waits for an area: nothing is selected
    // and no results are open. Other messages (progress, errors) are left as they are.
    void syncHint() {
        const bool waiting = !selected && !panelShown() && !qrShown();
        const bool showing = status->isVisibleTo(this) && status->text() == hint();
        if (showing && !waiting)
            setStatus({});
        else if (waiting && !showing && (status->isHidden() || status->text().isEmpty()))
            setStatus(hint());
        placeScanBar();
    }
    // The overlay outside the results panel, where the toolbar and the hint go.
    QRect freeArea() const { return panelShown() ? panel->freeArea() : rect(); }
    void placeStatus() {
        if (!bar->isVisible()) {
            status->place({});
            const QRect free = freeArea();
            if (panelShown() && !free.contains(status->geometry()))
                status->move(qBound(free.left() + 8, free.center().x() - status->width() / 2,
                                    qMax(free.left() + 8, free.right() - status->width() - 8)),
                             status->y());
            placeScanBar();
            return;
        }
        placeScanBar();
        // Beside the bar, on the side away from the selection.
        const QRect at = bar->geometry();
        const QRect free = freeArea();
        const bool below = at.center().y() >= selection.center().y();
        int y = below ? at.bottom() + 10 : at.top() - 10 - status->height();
        if (y < free.top() + 8 || y + status->height() > free.bottom() - 8)
            y = below ? at.top() - 10 - status->height() : at.bottom() + 10;
        status->move(
            qBound(free.left() + 8, at.center().x() - status->width() / 2,
                   qMax(free.left() + 8, free.right() - status->width() - 8)),
            qBound(free.top() + 8, y, qMax(free.top() + 8, free.bottom() - status->height() - 8)));
    }
    // After an error the primary action repeats the failed request, and the engine's own page
    // (where the image can be pasted) is offered in the overflow menu. Neither changes the
    // bar's size or place.
    void setFailed(const QString &request) {
        failedRequest = request;
        const bool failed = !request.isEmpty();
        searchButton->setText(failed ? UiText::tr("Retry") : UiText::tr("Search image"));
        searchButton->setProperty("glyph", failed ? "loop" : "search-area");
        searchButton->setAccessibleName(searchButton->text());
        if (failed)
            searchButton->setToolTip(UiText::tr("Try again"));
        else
            updateSearchTip();
        pasteAction->setVisible(failed && !fallbackUrl.isEmpty());
        searchButton->update();
    }
    void primary() {
        // A copy: starting the request clears `failedRequest`.
        const QString failed = failedRequest;
        if (failed.isEmpty() || failed == "upload")
            searchImage();
        else
            readText(failed);
    }
    void setBusy(bool value, const QString &text = {}) {
        busy = value;
        for (auto *button : actions)
            button->setEnabled(!value);
        if (value) {
            fallbackUrl.clear();
            setFailed({});
            setStatus(text);
        }
        wake();
    }
    // Selection in image pixels.
    QRect crop() const {
        const qreal sx = qreal(image.width()) / qMax(1, width());
        const qreal sy = qreal(image.height()) / qMax(1, height());
        // Edges round to the nearest pixel, so an area handed over from another mode comes
        // back exactly.
        const QPoint from(qRound(selection.left() * sx), qRound(selection.top() * sy));
        const QPoint to(qRound(selection.right() * sx), qRound(selection.bottom() * sy));
        return QRect(from, QSize(to.x() - from.x(), to.y() - from.y())).intersected(image.rect());
    }
    // The selection as it is searched: no larger than the upload limit.
    QImage searchedImage() const {
        QImage picture = selectedImage();
        if (qMax(picture.width(), picture.height()) > uploadLimit)
            picture = picture.scaled(uploadLimit, uploadLimit, Qt::KeepAspectRatio,
                                     Qt::SmoothTransformation);
        return picture;
    }
    QString writeSelection() {
        const QImage picture = searchedImage();
        const auto &host = Modes::host();
        const QString directory =
            host.temporaryDirectory ? host.temporaryDirectory() : QDir::tempPath();
        const QString path = QDir(directory).filePath(
            "visual-search-" + QUuid::createUuid().toString(QUuid::Id128) + ".png");
        if (!picture.save(path, "PNG")) {
            setStatus(UiText::tr("Could not prepare the selected area. Select it again."), true);
            return {};
        }
        return path;
    }
    void request(QJsonObject message) {
        requestId = ++nextRequest;
        message["id"] = requestId;
        if (Modes::host().send)
            Modes::host().send(message);
    }
    void cancelRequest() {
        if (requestId && busy && Modes::host().send)
            Modes::host().send({{"type", "visual_search_cancel"}, {"id", requestId}});
        requestId = 0;
    }
    bool open(const QString &url) {
        if (openUrl(QUrl(url)))
            return true;
        QApplication::clipboard()->setText(url);
        notify(UiText::tr(
            "Could not open the browser. The results link was copied to the clipboard."));
        return false;
    }
    void placeBar() {
        if (!selected) {
            bar->hide();
            return;
        }
        const QRect area = freeArea().adjusted(8, 8, -8, -8);
        labelTextActions(true);
        Design::fitSegments(modes, bar, area.width());
        if (bar->sizeHint().width() > area.width())
            labelTextActions(false);
        bar->adjustSize();
        bar->resize(bar->sizeHint());
        // The panel opened over a toolbar the user had moved: it comes back beside the selection.
        if (userMovedBar && !area.contains(bar->geometry()))
            userMovedBar = false;
        if (!userMovedBar) {
            const QRect anchor = selection.toAlignedRect();
            QPoint position(anchor.center().x() - bar->width() / 2, anchor.bottom() + 14);
            if (position.y() + bar->height() > area.bottom())
                position.setY(anchor.top() - bar->height() - 14);
            if (position.y() < area.top() + 56)
                position.setY(anchor.bottom() - bar->height() - 14);
            // A bar wider (or taller) than the screen keeps its start edge on screen.
            position.setX(
                qBound(area.left(), position.x(), qMax(area.left(), area.right() - bar->width())));
            position.setY(
                qBound(area.top(), position.y(), qMax(area.top(), area.bottom() - bar->height())));
            bar->move(position);
        }
        bar->show();
        bar->raise();
        placeStatus();
        placeResult();
        placeQrCard();
    }
    // The translation's result bar: on the side of the selection away from the toolbar, or
    // inside its top edge when neither side has room.
    void placeResult() {
        if (!translation || !selected) {
            resultBar->hide();
            return;
        }
        resultBar->adjustSize();
        const QRect area = freeArea().adjusted(8, 8, -8, -8);
        const QRect anchor = selection.toAlignedRect();
        const QSize size = resultBar->sizeHint();
        const int x = qBound(area.left(), anchor.center().x() - size.width() / 2,
                             qMax(area.left(), area.right() - size.width()));
        const bool barBelow =
            bar->isVisible() && bar->geometry().center().y() > anchor.center().y();
        const QList<int> rows{barBelow ? anchor.top() - size.height() - 12 : anchor.bottom() + 12,
                              barBelow ? anchor.bottom() + 12 : anchor.top() - size.height() - 12,
                              anchor.top() + 8};
        QPoint position(x, rows.last());
        for (const int y : rows) {
            const QRect place(QPoint(x, y), size);
            if (area.contains(place) &&
                !(bar->isVisible() && place.intersects(bar->geometry().adjusted(-6, -6, 6, 6)))) {
                position.setY(y);
                break;
            }
        }
        position.setY(
            qBound(area.top(), position.y(), qMax(area.top(), area.bottom() - size.height())));
        resultBar->resize(size);
        resultBar->move(position);
        resultBar->show();
        resultBar->raise();
    }
    bool qrShown() const { return qrCard && qrCard->isVisibleTo(this); }
    // From image pixels to the overlay.
    QPolygonF onScreen(const QPolygonF &pixels) const {
        return QTransform::fromScale(qreal(width()) / qMax(1, image.width()),
                                     qreal(height()) / qMax(1, image.height()))
            .map(pixels);
    }
    // The found code at `point`, or -1.
    int codeAt(QPointF point) const {
        for (int i = 0; i < qrOutlines.size(); ++i)
            if (onScreen(qrOutlines[i]).boundingRect().adjusted(-8, -8, 8, 8).contains(point))
                return i;
        return -1;
    }
    // "Scan QR codes" under the instructions, while the overlay waits for an area.
    void placeScanBar() {
        if (!scanBar)
            return;
        const bool idle = !selected && drag == Drag::None && !panelShown() && !qrShown();
        scanBar->setVisible(idle);
        if (!idle)
            return;
        scanBar->adjustSize();
        const QRect free = freeArea();
        const int top = status->isVisibleTo(this) ? status->geometry().bottom() + 10 : 22;
        scanBar->move(free.center().x() - scanBar->width() / 2, qMax(free.top() + 8, top));
        scanBar->raise();
    }
    // Beside the selection, or beside the shown code after a scan of the whole screen, where it
    // covers neither the toolbar nor the translation's bar.
    void placeQrCard() {
        if (!qrShown())
            return;
        const QRect area = freeArea().adjusted(8, 8, -8, -8);
        qrCard->setRoom(area.height());
        const QSize size = qrCard->size();
        QRect anchor = selection.toAlignedRect();
        if (!selected && qrCard->current() < qrOutlines.size())
            anchor = onScreen(qrOutlines[qrCard->current()]).boundingRect().toAlignedRect();
        anchor.adjust(-14, -14, 14, 14);
        const auto within = [&](QPoint at) {
            return QPoint(
                qBound(area.left(), at.x(), qMax(area.left(), area.right() - size.width() + 1)),
                qBound(area.top(), at.y(), qMax(area.top(), area.bottom() - size.height() + 1)));
        };
        const int right = area.right() - size.width() + 1,
                  bottom = area.bottom() - size.height() + 1;
        // The sides of the area first, then the corners of the screen.
        const QList<QPoint> places{
            {anchor.right() + 1, anchor.top() + 14},
            {anchor.left() - size.width(), anchor.top() + 14},
            {anchor.center().x() - size.width() / 2, anchor.bottom() + 1},
            {anchor.center().x() - size.width() / 2, anchor.top() - size.height()},
            {right, area.top()},
            {area.left(), area.top()},
            {right, bottom},
            {area.left(), bottom}};
        const auto covered = [](const QRect &a, const QRect &b) {
            const QRect both = a & b;
            return both.isEmpty() ? 0 : both.width() * both.height();
        };
        QPoint best;
        qint64 least = -1;
        for (const auto &wanted : places) {
            const QRect place(within(wanted), size);
            // Covering a toolbar is worse than covering the area.
            qint64 cost = covered(place, anchor.adjusted(14, 14, -14, -14));
            for (const auto *other : {bar, resultBar})
                if (other->isVisibleTo(this))
                    cost += 1000LL * covered(place, other->geometry().adjusted(-6, -6, 6, 6));
            if (least < 0 || cost < least) {
                least = cost;
                best = place.topLeft();
            }
            if (!cost)
                break;
        }
        qrCard->move(best);
        qrCard->raise();
    }
    void cancelScan() {
        qrTimer.stop();
        if (qrSent && Modes::host().send)
            Modes::host().send({{"type", "visual_search_cancel"}, {"id", qrRequest}});
        // A file still being written is deleted when it arrives for a request nobody waits for.
        qrRequest.clear();
        qrSent = false;
    }
    void clearCodes() {
        cancelScan();
        if (qrOutlines.isEmpty() && !qrShown())
            return;
        qrOutlines.clear();
        qrCard->present({}, 0);
        update();
    }
    // Reads the QR codes in the selection, or on the whole screen. Only the Rust core of this
    // process sees the pixels.
    void scan(bool whole, bool asked) {
        clearCodes();
        // A little more than the selection: strokes often cut through a code's edge or leave
        // out the quiet zone it needs.
        const QRect wanted = whole ? image.rect() : crop();
        if (wanted.isEmpty())
            return;
        const int room = qMax(24, qMax(wanted.width(), wanted.height()) / 8);
        const QRect area = wanted.adjusted(-room, -room, room, room) & image.rect();
        qrWhole = whole;
        qrAsked = asked;
        qrWanted = wanted;
        qrOrigin = area.topLeft();
        qrRequest = QString("qr-%1").arg(++nextRequest);
        if (asked)
            setStatus(UiText::tr("Looking for QR codes…"));
        const auto &host = Modes::host();
        const QString path =
            QDir(host.temporaryDirectory ? host.temporaryDirectory() : QDir::tempPath())
                .filePath("visual-search-" + QUuid::createUuid().toString(QUuid::Id128) + ".pgm");
        // Gray is all the decoder needs, and an uncompressed file is written in no time.
        Background::run<bool>(
            [picture = image, area, path] {
                return picture.copy(area)
                    .convertToFormat(QImage::Format_Grayscale8)
                    .save(path, "PGM");
            },
            [overlay = QPointer<QWidget>(this), this, path, id = qrRequest](bool saved) {
                if (!overlay || qrRequest != id) {
                    QFile::remove(path);
                } else if (!saved) {
                    QFile::remove(path);
                    scanned({{"type", "visual_search_error"},
                             {"text", UiText::tr("Could not prepare the selected area. Select "
                                                 "it again.")}});
                } else if (Modes::host().send) {
                    qrSent = true;
                    Modes::host().send({{"type", "visual_search_qr"}, {"id", id}, {"path", path}});
                }
            });
    }
    // The answer to a scan: `visual_search_qr_codes`, or why there is none.
    void scanned(const QJsonObject &message) {
        qrRequest.clear();
        qrSent = false;
        if (message["type"] != "visual_search_qr_codes") {
            if (qrAsked)
                setStatus(message["text"].toString(), true);
            return;
        }
        QList<QrCard::Code> codes;
        for (const auto &item : message["codes"].toArray()) {
            auto code = QrCard::fromMessage(item.toObject());
            code.corners.translate(qrOrigin);
            // The strip around the selection only completes codes that lie in it.
            if (qrWhole || qrWanted.contains(code.corners.boundingRect().center().toPoint()))
                codes.append(code);
        }
        if (codes.isEmpty()) {
            if (qrAsked)
                setStatus(qrWhole ? UiText::tr("No QR codes found on this screen.")
                                  : UiText::tr("No QR code found in this area. Select the whole "
                                               "code, with a little space around it."));
            return;
        }
        for (const auto &code : codes)
            qrOutlines << code.corners;
        if (qrAsked)
            setStatus({});
        qrCard->present(codes, freeArea().height() - 16);
        syncHint();
        placeQrCard();
        // Asked for: the keyboard goes to the card. Otherwise Enter still searches the area.
        if (qrAsked) {
            activateWindow();
            qrCard->focusCopy();
        }
        update();
    }
    void copyCode(const QString &text, bool secret, const QString &done) {
        auto *data = new QMimeData;
        data->setText(text);
        // Clipboard managers do not keep what is marked like this, and Ranslator's own
        // clipboard watcher does not translate it.
        if (secret)
            data->setData("x-kde-passwordManagerHint", "secret");
        QApplication::clipboard()->setMimeData(data);
        status->showMessage(done, 2200);
        placeStatus();
    }
    // Open link, chosen on the card. Checked again here, right before the browser gets it.
    void openCode(const QUrl &address) {
        const QUrl url = QrCard::webUrl(address.toString(QUrl::FullyEncoded));
        if (url.isEmpty() || leaving)
            return;
        // The browser starts while this window has the focus (see stepAside()).
        if (!openUrl(url)) {
            QApplication::clipboard()->setText(url.toString(QUrl::FullyEncoded));
            setStatus(UiText::tr("Could not open the browser. The link was copied to the "
                                 "clipboard."),
                      true);
            return;
        }
        closing = !panelShown();
        stepAside();
    }
    void translateCode(const QString &text) {
        const auto &host = Modes::host();
        close();
        if (host.translateText)
            host.translateText(text);
    }
    // Translate: the selected area is read and translated in place on the frozen screen.
    void translateArea() {
        if (!selected || busy)
            return;
        clearTranslation();
        translation = ScreenTranslate::AreaTranslation::start(this, image, captureRatio, crop(),
                                                              [this] { return QRectF(rect()); });
        if (!translation) {
            setStatus(UiText::tr("Could not prepare the selected area. Select it again."), true);
            return;
        }
        translation->changed = [this] { syncTranslation(); };
        setStatus({});
        syncTranslation();
        wake();
    }
    void syncTranslation() {
        if (!translation)
            return;
        const bool failed = translation->failed();
        const bool done = translation->finished() && !failed;
        resultStatus->setText(translation->status());
        const auto &theme = Design::theme();
        resultStatus->setStyleSheet(
            QString("color: %1; font-size: 13px;")
                .arg((failed && !theme.highContrast ? Design::errorColor() : theme.ink()).name()));
        resultCopy->setEnabled(done);
        resultOpen->setEnabled(done);
        placeResult();
        update();
    }
    // Back to the original pixels; the selection stays.
    void clearTranslation() {
        if (!translation)
            return;
        translation.reset();
        resultBar->hide();
        update();
    }
    void copyTranslation() {
        if (!translation || !translation->finished())
            return;
        QApplication::clipboard()->setText(translation->translatedText());
        status->showMessage(UiText::tr("Translation copied"), 2200);
        placeStatus();
    }
    // The recognized text and its translation in the translator, as Translate did before it
    // translated in place.
    void openTranslation() {
        if (!translation || !translation->finished())
            return;
        const auto entry = translation->entry();
        const auto &host = Modes::host();
        close();
        if (host.showTranslation)
            host.showTranslation(entry);
        else if (host.translateText)
            host.translateText(entry["source_text"].toString());
    }
    // Names Search text and Translate on the toolbar, or shows only their icons (their
    // accessible names and tooltips stay).
    void labelTextActions(bool named) {
        for (auto *button : textActions) {
            const QString label = button->property("label").toString();
            if (button->text().isEmpty() != named)
                continue;
            button->setText(named ? label : QString());
            const QFontMetrics metrics(button->font());
            button->setFixedSize(named ? metrics.horizontalAdvance(label) + 48
                                       : Design::overlayControl,
                                 Design::overlayControl);
        }
        if (bar->layout())
            bar->layout()->activate();
        bar->adjustSize();
    }
    // The glow runs while the user works with the selection or a request is in flight, and
    // rests a few seconds after the last interaction so an idle overlay does not keep waking
    // the CPU. Any pointer movement, drag or key brings it back.
    static constexpr int glowRest = 4000;
    bool idle() const { return !busy && drag == Drag::None && activity.elapsed() > glowRest; }
    void wake() {
        activity.restart();
        animate();
    }
    void animate() {
        const bool running = isVisible() && !Design::theme().reducedMotion &&
                             !property("designPreview").toBool() &&
                             (selected || drag == Drag::Stroke) && !idle();
        if (running && !glowTimer.isActive())
            glowTimer.start();
        else if (!running)
            glowTimer.stop();
    }
    void select(QRectF area) {
        clearTranslation();
        clearCodes();
        selection = area.intersected(QRectF(rect()));
        selected = true;
        userMovedBar = false;
        fallbackUrl.clear();
        setFailed({});
        Modes::describeSegments(modes, true);
        placeBar();
        setStatus({});
        if (!Design::theme().reducedMotion && !property("designPreview").toBool()) {
            appear.stop();
            appear.start();
        }
        wake();
        update();
        // The automatic action applies to the first selection; adjusting or selecting again
        // leaves the choice to the action bar. While the results panel is open, another area
        // is searched at once and becomes a new result, as in Circle to Search.
        const auto after = options["action_after_select"].toString("ask");
        const bool first = std::exchange(firstSelection, false);
        if (panelShown())
            searchImage();
        else if (first && after == "search")
            searchImage();
        else if (first && after == "translate")
            translateArea();
        else
            searchButton->setFocus();
        qrTimer.start();
    }
    Qt::Edges edgesAt(QPointF point) const {
        if (!selected || busy)
            return {};
        const qreal margin = 12;
        if (!selection.adjusted(-margin, -margin, margin, margin).contains(point))
            return {};
        Qt::Edges edges;
        if (qAbs(point.x() - selection.left()) <= margin)
            edges |= Qt::LeftEdge;
        else if (qAbs(point.x() - selection.right()) <= margin)
            edges |= Qt::RightEdge;
        if (qAbs(point.y() - selection.top()) <= margin)
            edges |= Qt::TopEdge;
        else if (qAbs(point.y() - selection.bottom()) <= margin)
            edges |= Qt::BottomEdge;
        return edges;
    }
    void updateCursor(QPointF point) {
        const auto edges = edgesAt(point);
        const int code = codeAt(point);
        if (!edges && code >= 0 && (!selected || code != qrCard->current()))
            setCursor(Qt::PointingHandCursor);
        else if (edges == (Qt::LeftEdge | Qt::TopEdge) || edges == (Qt::RightEdge | Qt::BottomEdge))
            setCursor(Qt::SizeFDiagCursor);
        else if (edges == (Qt::RightEdge | Qt::TopEdge) || edges == (Qt::LeftEdge | Qt::BottomEdge))
            setCursor(Qt::SizeBDiagCursor);
        else if (edges & (Qt::LeftEdge | Qt::RightEdge))
            setCursor(Qt::SizeHorCursor);
        else if (edges)
            setCursor(Qt::SizeVerCursor);
        else if (selected && !busy && selection.contains(point))
            setCursor(Qt::SizeAllCursor);
        else
            setCursor(Qt::CrossCursor);
    }
    static qreal strokeLength(const QPolygonF &points) {
        qreal length = 0;
        for (int i = 1; i < points.size(); ++i)
            length += QLineF(points[i - 1], points[i]).length();
        return length;
    }
    // A stroke much longer than its span is a scribble or circle rather than a drag.
    bool freeform() const {
        return stroke.size() > 2 &&
               strokeLength(stroke) > 1.35 * QLineF(stroke.first(), stroke.last()).length() + 24;
    }
    QRectF strokeBounds() const {
        if (stroke.size() < 2)
            return {};
        if (!freeform())
            return QRectF(stroke.first(), stroke.last()).normalized();
        // The stroke runs over the object's edge; keep a little room around it.
        return stroke.boundingRect().adjusted(-10, -10, 10, 10);
    }
    static QPainterPath smooth(const QPolygonF &points) {
        QPainterPath path;
        if (points.isEmpty())
            return path;
        path.moveTo(points.first());
        for (int i = 1; i + 1 < points.size(); ++i)
            path.quadTo(points[i], (points[i] + points[i + 1]) / 2);
        path.lineTo(points.last());
        return path;
    }
    static QConicalGradient rainbow(QPointF center, qreal angle, int alpha = 255) {
        QConicalGradient gradient(center, angle);
        const QList<QColor> colors{QColor("#4f8cff"), QColor("#9a6bff"), QColor("#ff5fa8"),
                                   QColor("#ffb547"), QColor("#47d1ff"), QColor("#4f8cff")};
        for (int i = 0; i < colors.size(); ++i) {
            QColor color = colors[i];
            color.setAlpha(alpha);
            gradient.setColorAt(qreal(i) / (colors.size() - 1), color);
        }
        return gradient;
    }
    void paintSelection(QPainter &p, QRectF area, bool settled) {
        const qreal radius = qMin<qreal>(18, qMin(area.width(), area.height()) / 3);
        const QPointF center = area.center();
        const qreal angle = phase * 360;
        const qreal strength = settled ? reveal : 1;
        // Glow: wide, faint strokes outside the area, so the content stays unobstructed, under
        // a crisp animated ring.
        p.save();
        QPainterPath outside, inside;
        outside.addRect(QRectF(rect()).adjusted(-40, -40, 40, 40));
        inside.addRoundedRect(area, radius, radius);
        p.setClipPath(outside.subtracted(inside));
        p.setBrush(Qt::NoBrush);
        for (int i = 4; i >= 1; --i) {
            p.setPen(QPen(QBrush(rainbow(center, angle, int((22 + 14 * (4 - i)) * strength))),
                          i * 7.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawRoundedRect(area, radius, radius);
        }
        p.restore();
        p.setPen(
            QPen(QBrush(rainbow(center, angle)), 3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawRoundedRect(area, radius, radius);
        if (!settled)
            return;
        // Corner brackets double as resize handles.
        const qreal length = qMin<qreal>(28, qMin(area.width(), area.height()) / 2.4);
        const qreal bend = qMin(radius, length - 2);
        QPainterPath corners;
        const auto corner = [&](QPointF at, qreal dx, qreal dy) {
            corners.moveTo(at + QPointF(0, dy * length));
            corners.lineTo(at + QPointF(0, dy * bend));
            corners.quadTo(at, at + QPointF(dx * bend, 0));
            corners.lineTo(at + QPointF(dx * length, 0));
        };
        const QRectF outer = area.adjusted(-4, -4, 4, 4);
        corner(outer.topLeft(), 1, 1);
        corner(outer.topRight(), -1, 1);
        corner(outer.bottomLeft(), 1, -1);
        corner(outer.bottomRight(), -1, -1);
        p.setPen(QPen(QColor(0, 0, 0, 70), 8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(corners);
        p.setPen(QPen(Qt::white, 5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(corners);
        // Edge handles in the middle of each side.
        p.setPen(QPen(QColor(0, 0, 0, 60), 1));
        p.setBrush(Qt::white);
        if (area.width() > 90) {
            p.drawRoundedRect(QRectF(center.x() - 11, outer.top() - 2.5, 22, 5), 2.5, 2.5);
            p.drawRoundedRect(QRectF(center.x() - 11, outer.bottom() - 2.5, 22, 5), 2.5, 2.5);
        }
        if (area.height() > 90) {
            p.drawRoundedRect(QRectF(outer.left() - 2.5, center.y() - 11, 5, 22), 2.5, 2.5);
            p.drawRoundedRect(QRectF(outer.right() - 2.5, center.y() - 11, 5, 22), 2.5, 2.5);
        }
    }

  public:
    Overlay(QImage screenshot, QScreen *screen, QJsonObject settings)
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint),
          image(std::move(screenshot)), options(std::move(settings)) {
        captureRatio = image.devicePixelRatio();
        image.setDevicePixelRatio(1);
        engine = options["engine"].toString("google");
        setAttribute(Qt::WA_DeleteOnClose);
        setObjectName("visualSearchOverlay");
        setWindowTitle(UiText::tr("Search screen area"));
        setAccessibleName(UiText::tr(
            "Search screen area. Drag or circle what you want to search. Enter searches the "
            "image; Escape cancels."));
        setMouseTracking(true);
        setCursor(Qt::CrossCursor);
        setFocusPolicy(Qt::StrongFocus);

        status = new OverlayHint(this);
        status->setObjectName("visualSearchStatus");

        // One capsule in the Snapshot toolbar's style: grip · primary search and its engine ·
        // text actions · copy, more and close.
        bar = new OverlayBar(this);
        bar->setObjectName("visualSearchBar");
        bar->setAccessibleName(UiText::tr("Search actions"));
        bar->restSolidity = .6;
        bar->grip->setObjectName("visualSearchBarGrip");
        bar->grip->setAccessibleName(UiText::tr("Move the toolbar"));
        bar->grip->setToolTip(UiText::tr("Drag to move · Double-click to reset"));
        auto *row = bar->row;
        // The capture modes, to switch without taking a new screenshot where possible.
        modes = Design::overlaySegments(Modes::captureSegments(), "visual_search",
                                        [this](const QString &id) { switchMode(id); });
        modes->setObjectName("visualSearchModes");
        modes->setAccessibleName(UiText::tr("Capture mode"));
        row->addWidget(modes);
        row->addWidget(Design::overlayDivider());
        searchButton = tagged(Design::overlayPrimary(
                                  "search-area", {UiText::tr("Search image"), UiText::tr("Retry")}),
                              "search");
        searchButton->setAccessibleName(searchButton->text());
        engineBox = new GlassComboBox;
        engineBox->setObjectName("visualSearchEngineChoice");
        Design::styleOverlayChip(engineBox);
        engineBox->setAccessibleName(UiText::tr("Image search engine"));
        engineBox->setFocusPolicy(Qt::TabFocus);
        for (const auto &item : engines())
            engineBox->addItem(item.name, item.id);
        engineBox->setCurrentIndex(qMax(0, engineBox->findData(engine)));
        auto *text = tagged(Design::overlayAction("search", UiText::tr("Search text"),
                                                  UiText::tr("Read the text in the area and "
                                                             "search for it")),
                            "text");
        auto *translate = tagged(Design::overlayAction("language", UiText::tr("Translate"),
                                                       UiText::tr("Translate this area in place")),
                                 "translate");
        translate->setAccessibleName(UiText::tr("Translate this area"));
        auto *copy = tagged(Design::overlayTool("copy", UiText::tr("Copy image"),
                                                UiText::tr("Copy image (Ctrl+C)")),
                            "copy");
        moreButton = tagged(Design::overlayTool("more", UiText::tr("More options"),
                                                UiText::tr("Save the image, scan it for QR codes, "
                                                           "or open the search page to paste it")),
                            "more");
        auto *close = tagged(
            Design::overlayTool("close", UiText::tr("Close"), UiText::tr("Close (Esc)")), "close");
        moreMenu = new QMenu(this);
        moreMenu->setObjectName("visualSearchMore");
        // The overlay handles Ctrl+S itself; the menu only shows the key after a tab.
        saveAction = moreMenu->addAction(
            UiText::tr("Save image…") + '\t' +
                QKeySequence(QKeySequence::Save).toString(QKeySequence::NativeText),
            this, [this] { saveImage(); });
        saveAction->setObjectName("visualSearchSave");
        moreMenu
            ->addAction(UiText::tr("Scan this area for QR codes"), this,
                        [this] { scan(false, true); })
            ->setObjectName("visualSearchScanArea");
        moreMenu
            ->addAction(UiText::tr("Scan the whole screen for QR codes"), this,
                        [this] { scanScreen(); })
            ->setObjectName("visualSearchScanScreen");
        // Offered after an upload fails: the engine's page, where the copied image is pasted.
        pasteAction = moreMenu->addAction({}, this, [this] { pasteFallback(); });
        pasteAction->setObjectName("visualSearchPaste");
        pasteAction->setVisible(false);
        row->addWidget(searchButton);
        row->addWidget(engineBox);
        row->addWidget(Design::overlayDivider());
        row->addWidget(text);
        row->addWidget(translate);
        row->addWidget(Design::overlayDivider());
        row->addWidget(copy);
        row->addWidget(moreButton);
        row->addWidget(close);
        actions = {searchButton, engineBox, text, translate, copy, moreButton};
        textActions = {text, translate};
        for (auto *button : textActions)
            button->setProperty("label", button->text());

        qrCard = new QrCard::Card(this);
        qrCard->open = [this](const QUrl &url) { openCode(url); };
        qrCard->copy = [this](const QString &text, bool secret, const QString &done) {
            copyCode(text, secret, done);
        };
        qrCard->translate = [this](const QString &text) { translateCode(text); };
        qrCard->dismissed = [this] { dismissCodes(); };
        qrCard->changed = [this] {
            placeQrCard();
            update();
        };
        scanBar = new OverlayBar(this);
        scanBar->setObjectName("visualSearchScan");
        scanBar->setAccessibleName(UiText::tr("Scan QR codes"));
        scanBar->restSolidity = .6;
        scanBar->grip->hide();
        scanBar->row->setContentsMargins(6, 6, 6, 6);
        auto *scanButton =
            tagged(Design::overlayAction("qr", UiText::tr("Scan QR codes"),
                                         UiText::tr("Find the QR codes on the whole screen. They "
                                                    "are read on this computer.")),
                   "scan-screen");
        scanBar->row->addWidget(scanButton);
        scanBar->hide();
        connect(scanButton, &QPushButton::clicked, this, [this] { scanScreen(); });
        // A short pause, so adjusting an area does not scan every step of it.
        qrTimer.setSingleShot(true);
        qrTimer.setInterval(150);
        connect(&qrTimer, &QTimer::timeout, this, [this] {
            if (selected && drag == Drag::None)
                scan(false, false);
        });
        bar->moved = [this] {
            userMovedBar = true;
            placeStatus();
        };
        bar->reset = [this] {
            userMovedBar = false;
            placeBar();
        };
        bar->hide();
        bar->installEventFilter(this);
        updateSearchTip();

        // Translate's result: how far it got, and what to do with the translation.
        resultBar = new OverlayBar(this);
        resultBar->setObjectName("visualSearchTranslation");
        resultBar->setAccessibleName(UiText::tr("Translation of this area"));
        resultBar->restSolidity = .6;
        resultBar->grip->hide();
        resultStatus = new QLabel;
        resultStatus->setObjectName("visualSearchTranslationStatus");
        resultStatus->setTextFormat(Qt::PlainText);
        resultBar->row->addSpacing(8);
        resultBar->row->addWidget(resultStatus);
        resultBar->row->addSpacing(6);
        resultBar->row->addWidget(Design::overlayDivider());
        resultCopy = tagged(
            Design::overlayAction("copy", UiText::tr("Copy"), UiText::tr("Copy the translation")),
            "copy-translation");
        resultCopy->setAccessibleName(UiText::tr("Copy the translation"));
        resultOpen = tagged(Design::overlayAction("window", UiText::tr("Open in translator"),
                                                  UiText::tr("Open the recognized text and its "
                                                             "translation in the translator")),
                            "open-translation");
        auto *hideTranslation =
            tagged(Design::overlayTool("close", UiText::tr("Show the original"),
                                       UiText::tr("Hide the translation (Esc)")),
                   "hide-translation");
        resultBar->row->addWidget(resultCopy);
        resultBar->row->addWidget(resultOpen);
        resultBar->row->addWidget(hideTranslation);
        resultBar->hide();
        connect(resultCopy, &QPushButton::clicked, this, [this] { copyTranslation(); });
        connect(resultOpen, &QPushButton::clicked, this, [this] { openTranslation(); });
        connect(hideTranslation, &QPushButton::clicked, this, [this] {
            clearTranslation();
            setFocus();
        });

        connect(searchButton, &QPushButton::clicked, this, [this] { primary(); });
        connect(engineBox, &QComboBox::currentIndexChanged, this, [this] {
            engine = engineBox->currentData().toString();
            rememberEngine(engine);
            // Another engine is a new search, not a retry of the failed one.
            if (failedRequest == "upload") {
                fallbackUrl.clear();
                setFailed({});
                setStatus({});
            }
            updateSearchTip();
        });
        connect(text, &QPushButton::clicked, this, [this] { readText("search"); });
        connect(translate, &QPushButton::clicked, this, [this] { translateArea(); });
        connect(copy, &QPushButton::clicked, this, [this] { copyImage(); });
        connect(moreButton, &QPushButton::clicked, this, [this] {
            moreMenu->popup(moreButton->mapToGlobal(QPoint(0, moreButton->height() + 6)));
        });
        connect(moreMenu, &QMenu::aboutToShow, this, [this] {
            bar->engaged = true;
            bar->refresh();
        });
        connect(moreMenu, &QMenu::aboutToHide, this, [this] {
            bar->engaged = false;
            bar->refresh();
        });
        connect(close, &QPushButton::clicked, this, [this] { this->close(); });
        glowTimer.setInterval(33);
        activity.start();
        connect(&glowTimer, &QTimer::timeout, this, [this] {
            if (idle()) {
                glowTimer.stop();
                return;
            }
            phase = std::fmod(phase + (busy ? .03 : .008), 1.0);
            update(selected ? selection.toAlignedRect().adjusted(-30, -30, 30, 30) : rect());
        });
        appear.setDuration(320);
        appear.setStartValue(0.0);
        appear.setEndValue(1.0);
        appear.setEasingCurve(Design::spring());
        connect(&appear, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
            reveal = value.toReal();
            update();
        });
        connect(qApp, &QGuiApplication::screenRemoved, this, [this](QScreen *removed) {
            if (windowHandle() && windowHandle()->screen() == removed)
                this->close();
        });
        // Esc closes the results panel first, then the overlay, also while a page has focus.
        auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
        escape->setContext(Qt::WindowShortcut);
        connect(escape, &QShortcut::activated, this, [this] { escapePressed(); });

        panel = new SearchPanel::Panel(this);
        panel->currentChanged = [this](const QRectF &area) {
            // The overlay highlights the area the current result searched.
            if (area.isEmpty() || drag != Drag::None)
                return;
            if (area.intersected(QRectF(rect())) != selection)
                clearTranslation();
            selection = area.intersected(QRectF(rect()));
            selected = true;
            placeBar();
            syncHint();
            update();
        };
        panel->visibilityChanged = [this] {
            placeBar();
            syncHint();
            placeStatus();
            if (!panel->isVisible()) {
                activateWindow();
                setFocus();
            }
        };
        // The toolbar at its most compact, also for a panel opened before any selection
        // (a search reopened from History): a size set by hand leaves room for it.
        bar->ensurePolished();
        Design::fitSegments(modes, bar, 0);
        compactBar = bar->sizeHint();
        panel->keepFree = [this] { return compactBar; };
        panel->sizeChanged = [this] {
            placeBar();
            placeStatus();
            update();
        };
        panel->leave = [this] { stepAside(); };
        panel->engineChanged = [this](const QString &id) {
            // The toolbar's engine follows, so the next area is searched with it too.
            engineBox->setCurrentIndex(qMax(0, engineBox->findData(id)));
        };
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
        // A web view added to a window that is already shown makes Qt re-create the
        // window's native surface for GPU composition, which drops the fullscreen overlay
        // for a moment on Wayland. A hidden RHI widget makes the window GPU-composited from
        // the start. Offscreen test platforms have no GPU surface.
        const auto platform = QGuiApplication::platformName();
        if (SearchPanel::available() && inPanel(options, engine) && platform != "offscreen" &&
            platform != "minimal") {
            auto *seed = new QRhiWidget(this);
            seed->setObjectName("visualSearchSurface");
            seed->hide();
        }
#endif

        output = screen ? screen : Capture::fallbackScreen();
        Capture::showOnScreen(this, screen ? screen : Capture::fallbackScreen(), true);
        if (size() != (screen ? screen : Capture::fallbackScreen())->geometry().size())
            resize((screen ? screen : Capture::fallbackScreen())->geometry().size());
        setStatus(hint());
        raise();
        activateWindow();
        setFocus();
    }
    ~Overlay() override {
        cancelScan();
        cancelRequest();
    }
    // Snapshot and Translate screen open over this same frozen screen, and the selection goes
    // with them: Snapshot translates it in a card, Translate screen translates it in place.
    void switchMode(const QString &id) {
        const auto &host = Modes::host();
        if (id != "snapshot" && host.config && !Modes::enabled(host.config(), id)) {
            setStatus(UiText::tr("%1 is turned off. Enable it in Settings → Modes.")
                          .arg(Modes::title(id)),
                      true);
            for (auto *button : modes->findChildren<QPushButton *>())
                if (button->property("overlayMode") == "visual_search")
                    button->setChecked(true);
            return;
        }
        QImage shot = image;
        shot.setDevicePixelRatio(captureRatio);
        const QRect area = selected ? crop() : QRect();
        const QPointer<QScreen> output = screen();
        close();
        Modes::captured(id, shot, output, area);
    }
    // An area selected in another capture mode (image pixels) is selected here too, without
    // the automatic action after a first selection.
    void carrySelection(const QRect &area) {
        const QRect pixels = area.intersected(image.rect());
        if (pixels.width() < 2 || pixels.height() < 2)
            return;
        const qreal sx = qreal(width()) / qMax(1, image.width());
        const qreal sy = qreal(height()) / qMax(1, image.height());
        firstSelection = false;
        select(QRectF(pixels.x() * sx, pixels.y() * sy, pixels.width() * sx, pixels.height() * sy));
    }
    QImage selectedImage() const { return selected ? image.copy(crop()) : QImage(); }
    // Every QR code on the frozen screen. The selection goes: the codes can be anywhere.
    void scanScreen() {
        if (panelShown())
            panel->dismiss();
        clearTranslation();
        selected = false;
        bar->hide();
        Modes::describeSegments(modes, false);
        scan(true, true);
        animate();
        update();
    }
    // The card's ×, or Esc: back to the selection, or to the instructions.
    void dismissCodes() {
        clearCodes();
        setFocus();
        syncHint();
    }
    // Used by interaction tests and design previews.
    void selectArea(QRectF area) { select(area); }
    void updateSearchTip() {
        searchButton->setToolTip(
            inPanel(options, engine)
                ? UiText::tr("Search the selected area with %1 and show the results beside it")
                      .arg(engineName(engine))
            : pastesImage(engine)
                ? UiText::tr("Copy the selected area and open %1 to paste it with Ctrl+V")
                      .arg(engineName(engine))
                : UiText::tr("Upload the selected area to %1 and open the results in your "
                             "browser")
                      .arg(engineName(engine)));
    }
    void searchImage() {
        if (!selected || busy)
            return;
        if (panel && inPanel(options, engine)) {
            // The results open in the panel; the frozen screen and the selection stay.
            fallbackUrl.clear();
            setFailed({});
            panel->search(searchedImage(), engine, selection);
            setStatus({});
            placeBar();
            return;
        }
        const auto path = writeSelection();
        if (path.isEmpty())
            return;
        setBusy(true, pastesImage(engine)
                          ? UiText::tr("Opening %1…").arg(engineName(engine))
                          : UiText::tr("Searching with %1…").arg(engineName(engine)));
        lastRequest = "upload";
        request({{"type", "visual_search_upload"}, {"path", path}, {"engine", engine}});
    }
    void readText(const QString &purpose) {
        if (!selected || busy)
            return;
        const auto path = writeSelection();
        if (path.isEmpty())
            return;
        setBusy(true, UiText::tr("Reading text…"));
        lastRequest = purpose;
        request({{"type", "visual_search_ocr"}, {"path", path}, {"purpose", purpose}});
    }
    void copyImage() {
        if (!selected)
            return;
        QApplication::clipboard()->setImage(selectedImage());
        close();
        notify(UiText::tr("Image copied."));
    }
    void saveImage() {
        if (!selected)
            return;
        const auto picture = selectedImage();
        FileChooser::Request request;
        request.save = true;
        request.title = UiText::tr("Save selected area");
        request.filters = {{UiText::tr("Images"), {"*.png", "*.jpg", "*.webp"}}};
        request.folder = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        request.name = QString("Ranslator %1.png")
                           .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd hh.mm.ss"));
        // The dialog belongs to the overlay: it stays above the frozen screen and closes with it.
        FileChooser::choose(this, request, [this, picture](const QString &path) {
            if (path.isEmpty()) {
                activateWindow();
                setFocus();
                return;
            }
            // A name without an extension (some portal dialogs do not add one) is saved as PNG.
            if (!picture.save(path, QFileInfo(path).suffix().isEmpty() ? "PNG" : nullptr)) {
                setStatus(UiText::tr("Could not save the image. Choose another folder."), true);
                return;
            }
            close();
            notify(UiText::tr("Image saved."));
        });
    }
    void pasteFallback() {
        if (fallbackUrl.isEmpty())
            return;
        QApplication::clipboard()->setImage(selectedImage());
        const auto url = fallbackUrl;
        close();
        if (open(url))
            notify(UiText::tr("Image copied. Paste it on %1 with Ctrl+V.").arg(engineName(engine)));
    }
    // Esc: the results panel goes first, then the translation, then the overlay.
    void escapePressed() {
        if (moreMenu->isVisible())
            return moreMenu->hide();
        if (panelShown())
            return panel->dismiss();
        if (qrShown())
            return dismissCodes();
        if (translation) {
            clearTranslation();
            setFocus();
            return;
        }
        close();
    }
    // A History search: its results open in the panel over this frozen screen.
    void reopen(const QJsonObject &saved) {
        if (panel)
            panel->reopen(saved);
        syncHint();
    }
    // A result went to the browser, which was started while this window still had focus (on
    // Wayland its activation token comes from the focused window). The overlay hides once the
    // browser takes over, or shortly after, and keeps the frozen screen and the results: the
    // Search area shortcut or the tray brings them back until a new Search area starts.
    static constexpr int stepAsideDelay = 600;
    void stepAside() {
        if (leaving || !isVisible())
            return;
        leaving = true;
        QTimer::singleShot(stepAsideDelay, this, [this] { conceal(); });
    }
    void conceal() {
        if (!std::exchange(leaving, false))
            return;
        moreMenu->hide();
        if (std::exchange(closing, false)) {
            close();
            return;
        }
        hide();
        // Said once a run: how to come back.
        static bool told = false;
        if (std::exchange(told, true))
            return;
        const auto keys = Modes::shortcut("visual_search");
        notify(keys.isEmpty()
                   ? UiText::tr("Your search results are kept. Choose Back to search results in "
                                "the tray menu to return to them.")
                   : UiText::tr("Your search results are kept. Press %1 or choose Back to search "
                                "results in the tray menu to return to them.")
                         .arg(keys));
    }
    bool steppedAside() const { return !isVisible() && !leaving; }
    void resume() {
        leaving = false;
        if (!isVisible())
            Capture::showOnScreen(this, output ? output.data() : Capture::fallbackScreen(), true);
        raise();
        activateWindow();
        setFocus();
        setStatus(UiText::tr("Your earlier results. Close Search area for a new screenshot."));
    }
    void receive(const QJsonObject &message) {
        if (!qrRequest.isEmpty() && message["id"].toString() == qrRequest)
            return scanned(message);
        if (panel && panel->receive(message))
            return;
        if (!requestId || message["id"].toInt() != requestId)
            return;
        const auto type = message["type"].toString();
        busy = false;
        requestId = 0;
        if (type == "visual_search_url") {
            const bool paste = message["paste"].toBool();
            const auto name = engineName(message["engine"].toString(engine));
            if (paste)
                QApplication::clipboard()->setImage(selectedImage());
            // Saved in History like a search in the panel: Bing and Yandex with their results.
            SearchPanel::remember(searchedImage(), message["engine"].toString(engine),
                                  paste ? QUrl() : QUrl(message["url"].toString()));
            close();
            // TinEye may first show a browser check; the image stays on the clipboard.
            if (open(message["url"].toString()) && paste)
                notify(UiText::tr("Image copied. When %1 has opened, paste it with Ctrl+V.")
                           .arg(name));
        } else if (type == "visual_search_text") {
            const auto text = message["text"].toString();
            close();
            if (message["purpose"].toString() == "translate") {
                if (Modes::host().translateText)
                    Modes::host().translateText(text);
            } else {
                open(message["url"].toString());
            }
        } else if (type == "visual_search_error") {
            setBusy(false);
            fallbackUrl = message["fallback_url"].toString();
            QString text = message["text"].toString();
            if (!fallbackUrl.isEmpty()) {
                pasteAction->setText(UiText::tr("Open %1 and paste").arg(engineName(engine)));
                pasteAction->setToolTip(
                    UiText::tr("Copy the selected area and open %1, where you paste it with Ctrl+V")
                        .arg(engineName(engine)));
                text += "\n" + UiText::tr("Retry, or choose More options → Open %1 and paste.")
                                   .arg(engineName(engine));
            }
            setFailed(lastRequest.isEmpty() ? QString("upload") : lastRequest);
            setStatus(text, true);
            searchButton->setFocus();
        }
    }

  protected:
    bool event(QEvent *event) override {
        // The browser took over: step aside now rather than at the timeout.
        if (event->type() == QEvent::WindowDeactivate && leaving)
            QTimer::singleShot(0, this, [this] { conceal(); });
        return QWidget::event(event);
    }
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        animate();
    }
    void hideEvent(QHideEvent *event) override {
        QWidget::hideEvent(event);
        glowTimer.stop();
    }
    void closeEvent(QCloseEvent *event) override {
        // Stops a translation in flight before another mode starts its own.
        translation.reset();
        clearCodes();
        QWidget::closeEvent(event);
        if (Modes::host().ended)
            Modes::host().ended();
    }
    void resizeEvent(QResizeEvent *event) override {
        // The selection stays on the same part of the frozen screen.
        if (selected && !event->oldSize().isEmpty() && event->oldSize() != size()) {
            const qreal sx = qreal(width()) / event->oldSize().width();
            const qreal sy = qreal(height()) / event->oldSize().height();
            selection = QRectF(selection.x() * sx, selection.y() * sy, selection.width() * sx,
                               selection.height() * sy);
        }
        if (translation)
            translation->relayout();
        QWidget::resizeEvent(event);
        // The message on show is fitted to the new width; one that has faded stays away.
        status->refit();
        if (panelShown())
            panel->place();
        placeBar();
        placeStatus();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.drawImage(rect(), image);
        const QColor dim(6, 10, 22, selected || !qrOutlines.isEmpty() ? 138 : 92);
        const QRectF live = drag == Drag::Stroke ? strokeBounds() : QRectF();
        if (!selected && live.isEmpty() && !qrOutlines.isEmpty()) {
            // The codes found on the whole screen show at full brightness.
            QPainterPath shade, codes;
            shade.addRect(rect());
            for (const auto &outline : qrOutlines)
                codes.addRoundedRect(onScreen(outline).boundingRect().adjusted(-8, -8, 8, 8), 8, 8);
            p.fillPath(shade.subtracted(codes), dim);
        } else if (selected || !live.isEmpty()) {
            const QRectF hole = selected ? selection : live;
            const qreal radius = qMin<qreal>(18, qMin(hole.width(), hole.height()) / 3);
            QPainterPath shade;
            shade.addRect(rect());
            QPainterPath cut;
            cut.addRoundedRect(hole, radius, radius);
            p.fillPath(shade.subtracted(cut), dim);
        } else {
            p.fillRect(rect(), dim);
        }
        // Translate: the selection's text, translated in place over the original.
        if (translation && selected) {
            p.save();
            translation->paint(p);
            p.restore();
        }
        if (drag == Drag::Stroke && stroke.size() > 1) {
            if (freeform()) {
                const auto path = smooth(stroke);
                const auto center = stroke.boundingRect().center();
                for (int i = 3; i >= 1; --i) {
                    p.setPen(QPen(QBrush(rainbow(center, phase * 360, 26 + 18 * (3 - i))),
                                  4 + i * 5.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                    p.drawPath(path);
                }
                p.setPen(QPen(Qt::white, 6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p.drawPath(path);
                p.setPen(QPen(QBrush(rainbow(center, phase * 360)), 3, Qt::SolidLine, Qt::RoundCap,
                              Qt::RoundJoin));
                p.drawPath(path);
                // The area that will be searched.
                p.setPen(QPen(QColor(255, 255, 255, 120), 1.2, Qt::DashLine));
                p.setBrush(Qt::NoBrush);
                p.drawRoundedRect(live, 12, 12);
            } else if (!live.isEmpty()) {
                paintSelection(p, live, false);
            }
        }
        if (selected) {
            if (reveal < 1) {
                // Settle from slightly larger into place.
                const qreal grow = (1 - reveal) * 10;
                paintSelection(p, selection.adjusted(-grow, -grow, grow, grow), true);
            } else {
                paintSelection(p, selection, true);
            }
        }
        paintCodes(p);
    }
    // A frame around every code found, with its number when there are several; the one on the
    // card in the accent colour.
    void paintCodes(QPainter &p) {
        const auto &theme = Design::theme();
        for (int i = 0; i < qrOutlines.size(); ++i) {
            const bool shown = i == qrCard->current();
            const QRectF frame = onScreen(qrOutlines[i]).boundingRect().adjusted(-6, -6, 6, 6);
            const QColor color = shown ? theme.accent : QColor(Qt::white);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(0, 0, 0, 90), 5));
            p.drawRoundedRect(frame, 7, 7);
            p.setPen(QPen(color, 3));
            p.drawRoundedRect(frame, 7, 7);
            if (qrOutlines.size() < 2)
                continue;
            QRectF badge(0, 0, 24, 24);
            badge.moveCenter({qBound(14.0, frame.left(), width() - 14.0),
                              qBound(14.0, frame.top(), height() - 14.0)});
            p.setPen(QPen(QColor(0, 0, 0, 90), 1));
            p.setBrush(color);
            p.drawEllipse(badge);
            QFont font = this->font();
            font.setPixelSize(13);
            font.setWeight(QFont::DemiBold);
            p.setFont(font);
            p.setPen(shown ? theme.onAccent() : QColor("#1d1d1f"));
            p.drawText(badge, Qt::AlignCenter, QString::number(i + 1));
        }
    }
    void mousePressEvent(QMouseEvent *event) override {
        const auto point = event->position();
        if (event->button() == Qt::RightButton) {
            close();
            return;
        }
        if (event->button() != Qt::LeftButton || busy)
            return;
        setFocus();
        activity.restart();
        pressPoint = point;
        pressSelection = selection;
        if (const auto edges = edgesAt(point)) {
            drag = Drag::Resize;
            resizeEdges = edges;
        } else if (selected && selection.contains(point)) {
            drag = Drag::Move;
            setCursor(Qt::ClosedHandCursor);
        } else {
            drag = Drag::Stroke;
            // Codes found on the whole screen stay for a click on one of them.
            if (selected)
                clearCodes();
            selected = false;
            bar->hide();
            resultBar->hide();
            Modes::describeSegments(modes, false);
            stroke = {point};
            // A new area: the instructions, unless results are open beside it.
            setStatus(panelShown() || qrShown() ? QString() : hint());
            animate();
        }
        update();
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        if (!glowTimer.isActive())
            wake();
        else
            activity.restart();
        const auto point = event->position();
        if (drag == Drag::None) {
            updateCursor(point);
            return;
        }
        const QRectF bounds(rect());
        // A moved or resized selection is another area: its translation no longer fits it.
        if (drag != Drag::Stroke && point != pressPoint) {
            clearTranslation();
            clearCodes();
        }
        if (drag == Drag::Stroke) {
            if (stroke.isEmpty() || QLineF(stroke.last(), point).length() >= 1.5)
                stroke << QPointF(qBound(0.0, point.x(), bounds.right()),
                                  qBound(0.0, point.y(), bounds.bottom()));
            // A new area that reaches under the results panel: it collapses to its edge
            // until the new search opens it again.
            if (panelShown())
                panel->makeRoom(strokeBounds());
            const auto drawn = strokeBounds();
            if (drawn.width() >= 8 && drawn.height() >= 8)
                clearCodes();
        } else if (drag == Drag::Move) {
            QRectF moved = pressSelection.translated(point - pressPoint);
            moved.moveLeft(qBound(0.0, moved.left(), bounds.width() - moved.width()));
            moved.moveTop(qBound(0.0, moved.top(), bounds.height() - moved.height()));
            selection = moved;
            placeBar();
        } else {
            QRectF r = pressSelection;
            const QPointF delta = point - pressPoint;
            const qreal minimum = 16;
            if (resizeEdges & Qt::LeftEdge)
                r.setLeft(qBound(0.0, r.left() + delta.x(), r.right() - minimum));
            if (resizeEdges & Qt::RightEdge)
                r.setRight(qBound(r.left() + minimum, r.right() + delta.x(), bounds.right()));
            if (resizeEdges & Qt::TopEdge)
                r.setTop(qBound(0.0, r.top() + delta.y(), r.bottom() - minimum));
            if (resizeEdges & Qt::BottomEdge)
                r.setBottom(qBound(r.top() + minimum, r.bottom() + delta.y(), bounds.bottom()));
            selection = r;
            placeBar();
        }
        update();
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        if (event->button() != Qt::LeftButton)
            return;
        const auto finished = std::exchange(drag, Drag::None);
        if ((finished == Drag::Move || finished == Drag::Resize) && selection != pressSelection) {
            qrTimer.start();
        } else if (const int code = codeAt(event->position());
                   code >= 0 && finished != Drag::None &&
                   QLineF(pressPoint, event->position()).length() < 6) {
            // A click on a code shows it on the card.
            qrCard->choose(code);
        }
        if (finished == Drag::Stroke) {
            stroke << event->position();
            const auto area = strokeBounds();
            stroke.clear();
            if (area.width() >= 8 && area.height() >= 8) {
                select(area);
            } else if (panelShown() && !pressSelection.isEmpty()) {
                // A stray click beside the panel keeps the searched area.
                panel->restoreRoom();
                selection = pressSelection;
                selected = true;
                Modes::describeSegments(modes, true);
                placeBar();
            } else {
                if (panelShown())
                    panel->restoreRoom();
                animate();
            }
            syncHint();
        }
        updateCursor(event->position());
        update();
    }
    bool eventFilter(QObject *object, QEvent *event) override {
        if (object == bar && (event->type() == QEvent::Enter || event->type() == QEvent::KeyPress))
            wake();
        return QWidget::eventFilter(object, event);
    }
    void keyPressEvent(QKeyEvent *event) override {
        wake();
        if (event->key() == Qt::Key_Escape) {
            escapePressed();
        } else if (const auto *focus = QApplication::focusWidget();
                   qrShown() && focus && (focus == qrCard || qrCard->isAncestorOf(focus)) &&
                   (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter ||
                    event->matches(QKeySequence::Copy))) {
            // On the card, Enter presses the focused button and Ctrl+C copies the code; neither
            // reaches the area behind it.
            if (event->matches(QKeySequence::Copy))
                qrCard->copyCurrent();
            else if (auto *button = qobject_cast<QPushButton *>(QApplication::focusWidget()))
                button->click();
        } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (!selected) {
                auto *button = qobject_cast<QPushButton *>(QApplication::focusWidget());
                if (button && scanBar->isAncestorOf(button))
                    button->click();
                return;
            }
            // Enter presses the focused bar button, or the primary action (Retry after an
            // error), which is also what the focused primary button does.
            auto *button = qobject_cast<QPushButton *>(QApplication::focusWidget());
            if (button && bar->isAncestorOf(button) && button != searchButton)
                button->click();
            else if (button == searchButton || !failedRequest.isEmpty())
                primary();
            else if (options["action_after_select"].toString() == "translate")
                translateArea();
            else
                searchImage();
        } else if (event->matches(QKeySequence::Copy)) {
            copyImage();
        } else if (event->matches(QKeySequence::Save)) {
            saveImage();
        } else {
            QWidget::keyPressEvent(event);
        }
    }
};
} // namespace

QWidget *overlay() { return current; }

void start() {
    if (current) {
        // Results that stepped aside for the browser come back as they were.
        if (current->isVisible()) {
            current->raise();
            current->activateWindow();
        } else {
            current->resume();
        }
        return;
    }
    pendingScan = false;
    Modes::host().capture("visual_search");
}
void scanQr() {
    if (current && current->isVisible()) {
        current->raise();
        current->activateWindow();
        current->scanScreen();
        return;
    }
    pendingScan = true;
    Modes::host().capture("visual_search");
}
bool resumable() { return current && current->steppedAside(); }
void resume() {
    if (resumable())
        current->resume();
}
void captured(const QImage &image, QScreen *screen, const QRect &selection) {
    const auto saved = std::exchange(pendingReopen, {});
    const bool scan = std::exchange(pendingScan, false);
    if (image.isNull()) {
        if (Modes::host().status)
            notify(UiText::tr("Could not capture the screen for searching."));
        return;
    }
    if (current)
        current->close();
    QJsonObject options;
    if (Modes::host().config)
        options = Modes::host().config()["modes"].toObject()["visual_search"].toObject();
    current = new Overlay(image, screen, options);
    Timing::mark("visual search overlay shown");
    if (!saved.isEmpty())
        current->reopen(saved);
    else if (!selection.isEmpty())
        current->carrySelection(selection);
    else if (scan)
        current->scanScreen();
}
void reopen(const QJsonObject &saved) {
    const auto engine = saved["engine"].toString();
    const QUrl url(saved["url"].toString());
    QJsonObject options;
    if (Modes::host().config)
        options = Modes::host().config()["modes"].toObject()["visual_search"].toObject();
    if (!inPanel(options, engine)) {
        // Without the panel the browser opens the results, or the engine's page to paste on.
        if (SearchPanel::movable(engine) && SearchPanel::engineHost(engine, url.host()) &&
            url.scheme() == "https") {
            if (!openUrl(url))
                notify(UiText::tr("Could not open the browser."));
            return;
        }
        const QImage picture(saved["image"].toString());
        if (picture.isNull())
            return notify(UiText::tr("The saved picture of this search is gone."));
        QApplication::clipboard()->setImage(picture);
        if (openUrl(SearchPanel::pasteUrl(engine)))
            notify(UiText::tr("Image copied. Paste it on %1 with Ctrl+V.").arg(engineName(engine)));
        else
            notify(UiText::tr("Could not open the browser."));
        return;
    }
    if (current && current->isVisible()) {
        current->raise();
        current->activateWindow();
        current->reopen(saved);
        return;
    }
    // The results open over a frozen screen, as after Search image; results that stepped
    // aside for the browser end there.
    pendingReopen = saved;
    Modes::host().capture("visual_search");
}
bool close() {
    // Results that stepped aside for the browser stay until a new Search area starts.
    if (!current || resumable())
        return false;
    const bool visible = current->isVisible();
    current->close();
    return visible;
}
bool open() { return current && current->isVisible(); }
bool receive(const QJsonObject &message) {
    // The panel's uploads carry ids of their own; the overlay passes them on.
    if (current)
        current->receive(message);
    return true;
}
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options) {
    auto *engine = new GlassComboBox;
    engine->setObjectName("visualSearchEngine");
    for (const auto &item : engines())
        engine->addItem(item.name, item.id);
    engine->setCurrentIndex(qMax(0, engine->findData(options["engine"].toString("google"))));
    settingsEngine = engine;
    page.addField(UiText::tr("Image search"), engine);
    // The results panel always opens inside the overlay unless turned off here; in builds
    // without Qt WebEngine it shows a card with Open in browser and engine switching.
    auto *inApp = new WrappingCheckBox(UiText::tr("Show results in Ranslator"));
    inApp->setObjectName("visualSearchInApp");
    inApp->setChecked(options["results_in_app"].toBool(true));
    inApp->setToolTip(UiText::tr("Search image shows the engine's results in a panel beside "
                                 "the selected area; links on it open in your browser."));
    auto *privacy = page.help({});
    privacy->setObjectName("visualSearchPrivacy");
    const auto explain = [engine, privacy, inApp] {
        const auto id = engine->currentData().toString();
        privacy->setText(
            inApp->isChecked()
                ? UiText::tr("Search image sends the selected area to %1 and shows the results "
                             "in a panel beside it. Nothing is sent until you select an area "
                             "and choose a search.")
                      .arg(engineName(id))
            : pastesImage(id)
                ? UiText::tr("Search image copies the selected area and opens %1, where you "
                             "paste it with Ctrl+V. Your browser then uploads it; nothing is "
                             "sent before that.")
                      .arg(engineName(id))
                : UiText::tr("Search image uploads the selected area to %1 and opens the results "
                             "in your browser. Nothing is sent until you select an area and "
                             "choose a search.")
                      .arg(engineName(id)));
    };
    explain();
    QObject::connect(engine, &QComboBox::currentIndexChanged, privacy, explain);
    QObject::connect(inApp, &QCheckBox::toggled, privacy, explain);
    auto *row = new QWidget;
    row->setObjectName("visualSearchInAppRow");
    auto *rowLayout = new QHBoxLayout(row);
    rowLayout->setContentsMargins(0, 0, 0, 0);
    rowLayout->setSpacing(12);
    rowLayout->addWidget(inApp);
    rowLayout->addStretch();
    if (SearchPanel::available()) {
        // The panel's own cookies (a consent choice), cache and history; the browser's are
        // not touched.
        auto *clear = new GlassButton(UiText::tr("Clear search data"));
        clear->setObjectName("visualSearchClearData");
        clear->setToolTip(UiText::tr("Delete the cookies, cache and history of the results "
                                     "panel. Your browser is not affected."));
        clear->setFixedHeight(32);
        // Beside the check box's first line when its label wraps in a narrow window.
        rowLayout->addWidget(clear, 0, Qt::AlignTop);
        QObject::connect(clear, &QPushButton::clicked, clear, [clear] {
            if (SearchPanel::clearData)
                SearchPanel::clearData();
            clear->setText(UiText::tr("Search data cleared"));
            clear->setEnabled(false);
            QTimer::singleShot(2000, clear, [clear] {
                clear->setText(UiText::tr("Clear search data"));
                clear->setEnabled(true);
            });
        });
    }
    page.addWidget(row);
    page.addWidget(privacy);

    auto *text = new GlassComboBox;
    text->setObjectName("visualSearchTextEngine");
    for (const auto &[id, name] :
         QList<QPair<QString, QString>>{{"google", QStringLiteral("Google")},
                                        {"bing", QStringLiteral("Bing")},
                                        {"duckduckgo", QStringLiteral("DuckDuckGo")},
                                        {"yandex", QStringLiteral("Yandex")},
                                        {"custom", UiText::tr("Custom URL")}})
        text->addItem(name, id);
    text->setCurrentIndex(qMax(0, text->findData(options["text_engine"].toString("google"))));
    page.addField(UiText::tr("Text search"), text);
    auto *custom = new QLineEdit(options["custom_text_url"].toString());
    custom->setObjectName("visualSearchCustomUrl");
    custom->setPlaceholderText("https://example.com/search?q={query}");
    custom->setAccessibleName(UiText::tr("Custom search URL"));
    page.addField(UiText::tr("Search URL"), custom);
    const auto showCustom = [page, text, custom] {
        page.setRowVisible(custom, text->currentData().toString() == "custom");
    };
    showCustom();
    QObject::connect(text, &QComboBox::currentIndexChanged, custom, showCustom);
    page.addWidget(page.help(UiText::tr(
        "Search text reads the selected area and searches the recognized text. In a custom URL, "
        "{query} is replaced with the text.")));

    auto *after = new GlassComboBox;
    after->setObjectName("visualSearchAfterSelect");
    after->addItem(UiText::tr("Show the actions"), "ask");
    after->addItem(UiText::tr("Search the image"), "search");
    after->addItem(UiText::tr("Translate the text"), "translate");
    after->setCurrentIndex(
        qMax(0, after->findData(options["action_after_select"].toString("ask"))));
    page.addField(UiText::tr("After selecting"), after);

    page.collectors->append([engine, text, custom, after, inApp](QJsonObject &candidate) {
        auto modes = candidate["modes"].toObject();
        auto mode = modes["visual_search"].toObject();
        mode["engine"] = engine->currentData().toString();
        mode["results_in_app"] = inApp->isChecked();
        mode["text_engine"] = text->currentData().toString();
        mode["custom_text_url"] = custom->text().trimmed();
        mode["action_after_select"] = after->currentData().toString();
        modes["visual_search"] = mode;
        candidate["modes"] = modes;
    });
}
} // namespace VisualSearch
