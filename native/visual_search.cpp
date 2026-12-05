// Visual search: select a screen area and search it on the web, like Circle to Search.
//
// The overlay freezes the monitor the shortcut was used on. Dragging selects a rectangle;
// scribbling or circling selects the bounding box of the stroke. The selection can then be
// moved and resized, and a floating action bar offers image search (uploaded by the Rust
// controller, see src/modes/visual_search.rs), text search, translation, copy and save.
// Nothing leaves the computer until the user selects an area and chooses a search.
#include "visual_search.hpp"
#include "capture.hpp"
#include "design.hpp"
#include "i18n.hpp"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QScreen>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>
#include <QVariantAnimation>
#include <cmath>

namespace VisualSearch {
std::function<bool(const QUrl &)> openUrl = [](const QUrl &url) {
    return QDesktopServices::openUrl(url);
};
std::function<QString(QWidget *, const QString &)> savePath = [](QWidget *parent,
                                                                 const QString &suggested) {
    return QFileDialog::getSaveFileName(parent, UiText::tr("Save selected area"), suggested,
                                        UiText::tr("Images (*.png *.jpg *.webp)"));
};

namespace {
struct Engine {
    QString id, name;
};
// Brand names are not translated.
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
// Search engines do not need more detail than this; smaller uploads are faster and more private.
constexpr int uploadLimit = 2048;

void notify(const QString &text) {
    if (Modes::host().status)
        Modes::host().status(text);
}

class Overlay;
QPointer<Overlay> current;
int nextRequest = 0;

QPushButton *barButton(const QString &text, const QString &glyph, const QString &name,
                       bool primary = false) {
    auto *button = new GlassButton(text);
    button->setObjectName(primary ? "primary" : "");
    button->setProperty("visualSearchAction", name);
    button->setCursor(Qt::PointingHandCursor);
    button->setFocusPolicy(Qt::TabFocus);
    if (!glyph.isEmpty())
        button->setProperty("glyph", glyph);
    if (text.isEmpty()) {
        button->setProperty("quiet", true);
        button->setFixedSize(34, 34);
    } else {
        button->setMinimumHeight(34);
    }
    return button;
}

// A floating capsule that can be dragged by its background or grip.
class ActionBar final : public QWidget {
    QPoint pressOffset;
    bool dragging = false;

  public:
    std::function<void()> moved;
    explicit ActionBar(QWidget *parent) : QWidget(parent) {
        setObjectName("visualSearchBar");
        setAttribute(Qt::WA_TranslucentBackground);
        setCursor(Qt::OpenHandCursor);
        setAccessibleName(UiText::tr("Search actions"));
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        const QRectF body = QRectF(rect()).adjusted(10, 8, -10, -12);
        const qreal radius = body.height() / 2;
        // A soft drop shadow separates the bar from any screenshot.
        for (int i = 0; i < 6; ++i) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 14 - i * 2));
            p.drawRoundedRect(body.adjusted(-i, -i + 2, i, i + 3), radius + i, radius + i);
        }
        QColor fill = theme.dark ? QColor(34, 35, 40, theme.reducedTransparency ? 255 : 226)
                                 : QColor(250, 250, 252, theme.reducedTransparency ? 255 : 230);
        p.setBrush(fill);
        p.setPen(QPen(theme.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 22), 1));
        p.drawRoundedRect(body.adjusted(.5, .5, -.5, -.5), radius, radius);
        // Grip dots on the left edge.
        p.setPen(Qt::NoPen);
        p.setBrush(theme.secondary());
        const qreal x = body.left() + 15, y = body.center().y();
        for (int row = -1; row <= 1; ++row)
            for (int column = 0; column < 2; ++column)
                p.drawEllipse(QPointF(x + column * 5, y + row * 5), 1.3, 1.3);
    }
    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() != Qt::LeftButton)
            return;
        dragging = true;
        pressOffset = event->position().toPoint();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        if (!dragging || !parentWidget())
            return;
        const auto area = parentWidget()->rect();
        QPoint target = mapToParent(event->position().toPoint()) - pressOffset;
        target.setX(qBound(0, target.x(), qMax(0, area.width() - width())));
        target.setY(qBound(0, target.y(), qMax(0, area.height() - height())));
        move(target);
        if (moved)
            moved();
        event->accept();
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        dragging = false;
        setCursor(Qt::OpenHandCursor);
        event->accept();
    }
};

class Overlay final : public QWidget {
    QImage image;
    QJsonObject options;
    QString engine;
    enum class Drag { None, Stroke, Move, Resize } drag = Drag::None;
    Qt::Edges resizeEdges;
    QPolygonF stroke;
    QPointF pressPoint;
    QRectF selection, pressSelection;
    bool selected = false, userMovedBar = false, busy = false, firstSelection = true;
    ActionBar *bar = nullptr;
    QLabel *status = nullptr;
    QPushButton *searchButton = nullptr, *pasteButton = nullptr;
    QList<QPushButton *> actions;
    QComboBox *engineBox = nullptr;
    QTimer glowTimer;
    qreal phase = 0;
    QVariantAnimation appear;
    qreal reveal = 1;
    int requestId = 0;
    QString fallbackUrl;

    QString hint() const {
        return UiText::tr("Circle or drag over what you want to search · Esc to cancel");
    }
    void setStatus(const QString &text, bool error = false) {
        status->setText(text);
        status->setProperty("error", error);
        status->style()->unpolish(status);
        status->style()->polish(status);
        status->adjustSize();
        status->move((width() - status->width()) / 2, 22);
        status->setVisible(!text.isEmpty());
    }
    void setBusy(bool value, const QString &text = {}) {
        busy = value;
        for (auto *button : actions)
            button->setEnabled(!value);
        engineBox->setEnabled(!value);
        if (value) {
            pasteButton->hide();
            setStatus(text);
        }
        animate();
    }
    // Selection in image pixels.
    QRect crop() const {
        const qreal sx = qreal(image.width()) / qMax(1, width());
        const qreal sy = qreal(image.height()) / qMax(1, height());
        return QRectF(selection.x() * sx, selection.y() * sy, selection.width() * sx,
                      selection.height() * sy)
            .toAlignedRect()
            .intersected(image.rect());
    }
    QString writeSelection() {
        QImage picture = selectedImage();
        if (qMax(picture.width(), picture.height()) > uploadLimit)
            picture = picture.scaled(uploadLimit, uploadLimit, Qt::KeepAspectRatio,
                                     Qt::SmoothTransformation);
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
        bar->adjustSize();
        bar->resize(bar->sizeHint());
        if (!userMovedBar) {
            const QRect area = rect().adjusted(8, 8, -8, -8);
            const QRect anchor = selection.toAlignedRect();
            QPoint position(anchor.center().x() - bar->width() / 2, anchor.bottom() + 14);
            if (position.y() + bar->height() > area.bottom())
                position.setY(anchor.top() - bar->height() - 14);
            if (position.y() < area.top() + 56)
                position.setY(anchor.bottom() - bar->height() - 14);
            position.setX(qBound(area.left(), position.x(), area.right() - bar->width()));
            position.setY(qBound(area.top(), position.y(), area.bottom() - bar->height()));
            bar->move(position);
        }
        bar->show();
        bar->raise();
    }
    void animate() {
        const bool running = isVisible() && !Design::theme().reducedMotion &&
                             !property("designPreview").toBool() &&
                             (selected || drag == Drag::Stroke);
        if (running && !glowTimer.isActive())
            glowTimer.start();
        else if (!running)
            glowTimer.stop();
    }
    void select(QRectF area) {
        selection = area.intersected(QRectF(rect()));
        selected = true;
        userMovedBar = false;
        fallbackUrl.clear();
        pasteButton->hide();
        setStatus({});
        placeBar();
        if (!Design::theme().reducedMotion && !property("designPreview").toBool()) {
            appear.stop();
            appear.start();
        }
        animate();
        update();
        // The automatic action applies to the first selection; adjusting or selecting again
        // leaves the choice to the action bar.
        const auto after = options["action_after_select"].toString("ask");
        const bool first = std::exchange(firstSelection, false);
        if (first && after == "search")
            searchImage();
        else if (first && after == "translate")
            readText("translate");
        else
            searchButton->setFocus();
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
        if (edges == (Qt::LeftEdge | Qt::TopEdge) || edges == (Qt::RightEdge | Qt::BottomEdge))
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

        status = new QLabel(this);
        status->setObjectName("visualSearchStatus");
        status->setTextFormat(Qt::PlainText);
        status->setAttribute(Qt::WA_TransparentForMouseEvents);
        status->setStyleSheet(
            "QLabel#visualSearchStatus { background: rgba(24,25,30,214); color: #f5f5f7; "
            "border: 1px solid rgba(255,255,255,30); border-radius: 17px; padding: 8px 18px; "
            "font-size: 14px; }"
            "QLabel#visualSearchStatus[error=\"true\"] { background: rgba(120,28,40,230); }");

        bar = new ActionBar(this);
        auto *row = new QHBoxLayout(bar);
        // Room for the shadow and the grip on the left.
        row->setContentsMargins(40, 15, 20, 19);
        row->setSpacing(6);
        searchButton = barButton(UiText::tr("Search image"), "scan", "search", true);
        engineBox = new GlassComboBox;
        engineBox->setObjectName("visualSearchEngineChoice");
        engineBox->setProperty("compactLanguage", true);
        engineBox->setAccessibleName(UiText::tr("Image search engine"));
        for (const auto &item : engines())
            engineBox->addItem(item.name, item.id);
        engineBox->setCurrentIndex(qMax(0, engineBox->findData(engine)));
        auto *text = barButton(UiText::tr("Search text"), "", "text");
        auto *translate = barButton(UiText::tr("Translate"), "language", "translate");
        auto *copy = barButton("", "copy", "copy");
        copy->setAccessibleName(UiText::tr("Copy image"));
        copy->setToolTip(UiText::tr("Copy image"));
        auto *save = barButton(UiText::tr("Save…"), "", "save");
        save->setAccessibleName(UiText::tr("Save image…"));
        auto *close = barButton("", "close", "close");
        close->setAccessibleName(UiText::tr("Close"));
        close->setToolTip(UiText::tr("Close (Esc)"));
        // Shown with the engine's name when an upload fails.
        pasteButton = barButton(UiText::tr("Paste"), "", "paste");
        pasteButton->hide();
        const auto separator = [] {
            auto *line = new QWidget;
            line->setFixedSize(1, 20);
            line->setStyleSheet(Design::theme().dark ? "background: rgba(255,255,255,40);"
                                                     : "background: rgba(0,0,0,30);");
            return line;
        };
        row->addWidget(searchButton);
        row->addWidget(engineBox);
        row->addWidget(pasteButton);
        row->addWidget(separator());
        row->addWidget(text);
        row->addWidget(translate);
        row->addWidget(separator());
        row->addWidget(copy);
        row->addWidget(save);
        row->addWidget(close);
        actions = {searchButton, pasteButton, text, translate, copy, save};
        bar->moved = [this] { userMovedBar = true; };
        bar->hide();
        updateSearchTip();

        connect(searchButton, &QPushButton::clicked, this, [this] { searchImage(); });
        connect(engineBox, &QComboBox::currentIndexChanged, this, [this] {
            engine = engineBox->currentData().toString();
            updateSearchTip();
        });
        connect(pasteButton, &QPushButton::clicked, this, [this] { pasteFallback(); });
        connect(text, &QPushButton::clicked, this, [this] { readText("search"); });
        connect(translate, &QPushButton::clicked, this, [this] { readText("translate"); });
        connect(copy, &QPushButton::clicked, this, [this] { copyImage(); });
        connect(save, &QPushButton::clicked, this, [this] { saveImage(); });
        connect(close, &QPushButton::clicked, this, [this] { this->close(); });

        glowTimer.setInterval(33);
        connect(&glowTimer, &QTimer::timeout, this, [this] {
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

        Capture::showOnScreen(this, screen ? screen : Capture::fallbackScreen(), true);
        if (size() != (screen ? screen : Capture::fallbackScreen())->geometry().size())
            resize((screen ? screen : Capture::fallbackScreen())->geometry().size());
        setStatus(hint());
        raise();
        activateWindow();
        setFocus();
    }
    ~Overlay() override { cancelRequest(); }
    QImage selectedImage() const { return selected ? image.copy(crop()) : QImage(); }
    // Used by interaction tests and design previews.
    void selectArea(QRectF area) { select(area); }
    void updateSearchTip() {
        searchButton->setToolTip(
            engine == "tineye"
                ? UiText::tr("Copy the selected area and open TinEye to paste it")
                : UiText::tr("Upload the selected area to %1 and open the results in your "
                             "browser")
                      .arg(engineName(engine)));
    }
    void searchImage() {
        if (!selected || busy)
            return;
        const auto path = writeSelection();
        if (path.isEmpty())
            return;
        setBusy(true, engine == "tineye"
                          ? UiText::tr("Opening %1…").arg(engineName(engine))
                          : UiText::tr("Searching with %1…").arg(engineName(engine)));
        request({{"type", "visual_search_upload"}, {"path", path}, {"engine", engine}});
    }
    void readText(const QString &purpose) {
        if (!selected || busy)
            return;
        const auto path = writeSelection();
        if (path.isEmpty())
            return;
        setBusy(true, UiText::tr("Reading text…"));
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
        const QString folder = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        const QString suggested = QDir(folder).filePath(
            QString("Ranslator %1.png")
                .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd hh.mm.ss")));
        const QString path = savePath(this, suggested);
        if (path.isEmpty()) {
            activateWindow();
            setFocus();
            return;
        }
        if (!picture.save(path)) {
            setStatus(UiText::tr("Could not save the image. Choose another folder."), true);
            return;
        }
        close();
        notify(UiText::tr("Image saved."));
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
    void receive(const QJsonObject &message) {
        if (message["id"].toInt() != requestId)
            return;
        const auto type = message["type"].toString();
        busy = false;
        requestId = 0;
        if (type == "visual_search_url") {
            const bool paste = message["paste"].toBool();
            const auto name = engineName(message["engine"].toString(engine));
            if (paste)
                QApplication::clipboard()->setImage(selectedImage());
            close();
            if (open(message["url"].toString()) && paste)
                notify(UiText::tr("Image copied. Paste it on %1 with Ctrl+V.").arg(name));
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
            setStatus(message["text"].toString(), true);
            fallbackUrl = message["fallback_url"].toString();
            if (!fallbackUrl.isEmpty()) {
                pasteButton->setText(UiText::tr("Paste on %1").arg(engineName(engine)));
                pasteButton->setToolTip(
                    UiText::tr("Copy the selected area and open %1, where you paste it with Ctrl+V")
                        .arg(engineName(engine)));
                pasteButton->show();
                placeBar();
                pasteButton->setFocus();
            }
        }
    }

  protected:
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        animate();
    }
    void hideEvent(QHideEvent *event) override {
        QWidget::hideEvent(event);
        glowTimer.stop();
    }
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        status->move((width() - status->width()) / 2, 22);
        placeBar();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.drawImage(rect(), image);
        const QColor dim(6, 10, 22, selected ? 138 : 92);
        const QRectF live = drag == Drag::Stroke ? strokeBounds() : QRectF();
        if (selected || !live.isEmpty()) {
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
            selected = false;
            bar->hide();
            stroke = {point};
            setStatus(hint());
            animate();
        }
        update();
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        const auto point = event->position();
        if (drag == Drag::None) {
            updateCursor(point);
            return;
        }
        const QRectF bounds(rect());
        if (drag == Drag::Stroke) {
            if (stroke.isEmpty() || QLineF(stroke.last(), point).length() >= 1.5)
                stroke << QPointF(qBound(0.0, point.x(), bounds.right()),
                                  qBound(0.0, point.y(), bounds.bottom()));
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
        if (finished == Drag::Stroke) {
            stroke << event->position();
            const auto area = strokeBounds();
            stroke.clear();
            if (area.width() >= 8 && area.height() >= 8)
                select(area);
            else
                animate();
        }
        updateCursor(event->position());
        update();
    }
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape) {
            close();
        } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (!selected)
                return;
            if (!fallbackUrl.isEmpty())
                pasteFallback();
            else if (options["action_after_select"].toString() == "translate")
                readText("translate");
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
        current->raise();
        current->activateWindow();
        return;
    }
    Modes::host().capture("visual_search");
}
void captured(const QImage &image, QScreen *screen) {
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
}
bool close() {
    if (!current)
        return false;
    const bool visible = current->isVisible();
    current->close();
    return visible;
}
bool receive(const QJsonObject &message) {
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
    page.addField(UiText::tr("Image search"), engine);
    auto *privacy = page.help({});
    privacy->setObjectName("visualSearchPrivacy");
    const auto explain = [engine, privacy] {
        const auto id = engine->currentData().toString();
        privacy->setText(
            id == "tineye"
                ? UiText::tr("TinEye does not accept uploads from apps. Search image copies the "
                             "selected area and opens TinEye, where you paste it with Ctrl+V.")
                : UiText::tr("Search image uploads the selected area to %1 and opens the results "
                             "in your browser. Nothing is sent until you select an area and "
                             "choose a search.")
                      .arg(engineName(id)));
    };
    explain();
    QObject::connect(engine, &QComboBox::currentIndexChanged, privacy, explain);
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

    page.collectors->append([engine, text, custom, after](QJsonObject &candidate) {
        auto modes = candidate["modes"].toObject();
        auto mode = modes["visual_search"].toObject();
        mode["engine"] = engine->currentData().toString();
        mode["text_engine"] = text->currentData().toString();
        mode["custom_text_url"] = custom->text().trimmed();
        mode["action_after_select"] = after->currentData().toString();
        modes["visual_search"] = mode;
        candidate["modes"] = modes;
    });
}
} // namespace VisualSearch
