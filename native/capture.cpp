#include "capture.hpp"
#include "desktop.hpp"
#include "i18n.hpp"
#include <memory>
#ifdef Q_OS_MACOS
#include "macos.hpp"
#endif
#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#endif

namespace Capture {
QList<QRect> desktopCrops(QSize pixels, const QList<QRect> &outputs) {
    QRect bounds;
    for (const auto &output : outputs)
        bounds |= output;
    if (bounds.isEmpty() || pixels.isEmpty())
        return {};
    const qreal scale = qreal(pixels.width()) / bounds.width();
    // Do not stretch a region/single-monitor screenshot over an unrelated desktop layout.
    if (qAbs(pixels.height() - bounds.height() * scale) > 2)
        return {};
    QList<QRect> crops;
    for (const auto &output : outputs) {
        const auto origin = output.topLeft() - bounds.topLeft();
        const int x = qRound(origin.x() * scale), y = qRound(origin.y() * scale);
        const int right = qRound((origin.x() + output.width()) * scale);
        const int bottom = qRound((origin.y() + output.height()) * scale);
        crops.append(QRect(x, y, right - x, bottom - y).intersected(QRect(QPoint(), pixels)));
    }
    return crops;
}
QScreen *screenNamed(const QString &name) {
    for (auto *screen : QGuiApplication::screens())
        if (screen->name() == name)
            return screen;
    return nullptr;
}
QScreen *fallbackScreen() {
    auto *screen = QGuiApplication::screenAt(QCursor::pos());
    return screen ? screen : QGuiApplication::primaryScreen();
}
void invocationScreen(QObject *owner, std::function<void(QScreen *)> done) {
    QPointer<QScreen> fallback = fallbackScreen();
#ifdef Q_OS_LINUX
    if (!QGuiApplication::platformName().startsWith("wayland") ||
        !qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains("KDE")) {
        done(fallback);
        return;
    }
    // This is the same output KWin's CaptureActiveScreen uses. The method is read-only.
    auto message =
        QDBusMessage::createMethodCall("org.kde.KWin", "/KWin", "org.kde.KWin", "activeOutputName");
    auto *watcher =
        new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(message, 250), owner);
    QObject::connect(
        watcher, &QDBusPendingCallWatcher::finished, owner,
        [done = std::move(done), fallback](QDBusPendingCallWatcher *call) {
            QDBusPendingReply<QString> reply = *call;
            auto *screen = reply.isError() ? nullptr : screenNamed(reply.value());
            done(screen ? screen : fallback ? fallback.data() : QGuiApplication::primaryScreen());
            call->deleteLater();
        });
#else
    Q_UNUSED(owner)
    done(fallback);
#endif
}
QScreen *imageScreen(const QImage &image, QScreen *invocation, bool useMetadata) {
    // Spectacle preserves the captured output name in PNG metadata. Prefer the actual image
    // if the pointer changed outputs while the external screenshot process was starting.
    if (useMetadata)
        if (auto *screen = screenNamed(image.text("screen")))
            return screen;
    if (QGuiApplication::screens().contains(invocation))
        return invocation;
    return QGuiApplication::primaryScreen();
}
void showOnScreen(QWidget *widget, QScreen *screen, bool fullscreen) {
    if (!screen || !QGuiApplication::screens().contains(screen))
        screen = QGuiApplication::primaryScreen();
    // setGeometry alone cannot select a Wayland output. Bind the native window before mapping.
    widget->setScreen(screen);
    widget->winId();
    widget->windowHandle()->setScreen(screen);
#ifdef Q_OS_MACOS
    NativeMac::prepareOverlay(widget);
    if (fullscreen)
        widget->setGeometry(screen->geometry());
    // AppKit fullscreen creates a separate Space. Snapshot must stay above the current one.
    widget->show();
    widget->raise();
#else
    if (fullscreen) {
        widget->setGeometry(screen->geometry());
        widget->showFullScreen();
    } else {
        widget->show();
    }
#endif
}
bool directCaptureAvailable() {
    return qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains("KDE") &&
           (QFile::exists("/.flatpak-info")
                ? !QStandardPaths::findExecutable("flatpak-spawn").isEmpty()
                : !QStandardPaths::findExecutable("spectacle").isEmpty());
}
QStringList spectacleArguments(const QString &mode, const QString &path) {
    // Spectacle is a unique application. Without --new-instance a resident instance (D-Bus
    // activated by the Print key, or an open Spectacle window) takes the request and this
    // process exits with code 0 before the file exists.
    return {"--background",
            "--new-instance",
            "--nonotify",
            "--delay",
            "0",
            mode == "desktop"  ? "--fullscreen"
            : mode == "region" ? "--region"
                               : "--current",
            "--output",
            path};
}
Command spectacleCommand(const QString &mode, const QString &path) {
    Command command;
    // Spectacle is a host program: give it the session's environment, not the bundle's.
    command.environment = Desktop::hostEnvironment();
    if (QFile::exists("/.flatpak-info")) {
        command.program = QStandardPaths::findExecutable("flatpak-spawn");
        command.arguments = {"--host", "--watch-bus", "spectacle"};
    } else {
        command.program = QStandardPaths::findExecutable("spectacle");
    }
    command.arguments.append(spectacleArguments(mode, path));
    return command;
}
// 1 when `path` is a PNG that ends with its IEND chunk, 0 when it is a PNG without it yet, -1 when
// it is no PNG.
static int pngComplete(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return -1;
    static const QByteArray signature("\x89PNG\r\n\x1a\n", 8);
    if (file.read(8) != signature)
        return -1;
    static const QByteArray end("\0\0\0\0IEND\xae\x42\x60\x82", 12);
    return file.size() >= 8 + 12 && file.seek(file.size() - 12) && file.read(12) == end ? 1 : 0;
}

void waitForImage(QObject *owner, const QString &path, int timeoutMs,
                  std::function<void(bool)> done) {
    struct State {
        QElapsedTimer elapsed;
        qint64 size = -1;
        int stable = 0;
        bool finished = false;
    };
    auto state = std::make_shared<State>();
    state->elapsed.start();
    auto *timer = new QTimer(owner);
    timer->setInterval(10);
    auto check = [timer, state, path, timeoutMs, done = std::move(done)] {
        if (state->finished)
            return;
        const QFileInfo info(path);
        const qint64 size = info.exists() ? info.size() : -1;
        state->stable = size > 0 && size == state->size ? state->stable + 1 : 0;
        state->size = size;
        bool ready = false;
        // A PNG is complete once its last chunk is written (Spectacle has usually written it by
        // the time it exits); another image once its size stopped growing for 50 ms.
        const int png = size > 0 ? pngComplete(path) : -1;
        if (png == 1 || (png < 0 && state->stable >= 5)) {
            QImageReader reader(path);
            ready = reader.canRead() && reader.size().isValid();
        }
        if (!ready && state->elapsed.elapsed() < timeoutMs)
            return;
        state->finished = true;
        timer->stop();
        timer->deleteLater();
        done(ready);
    };
    auto shared = std::make_shared<decltype(check)>(std::move(check));
    QObject::connect(timer, &QTimer::timeout, owner, [shared] { (*shared)(); });
    timer->start();
    // The first look is at once, not after an interval.
    QTimer::singleShot(0, timer, [shared] { (*shared)(); });
}
QString temporaryDirectoryTemplate() {
    if (!QFile::exists("/.flatpak-info"))
        return QDir::tempPath() + "/ranslator-snapshot-XXXXXX";
    const auto cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (cache.isEmpty() || !QDir().mkpath(cache))
        return {};
    return cache + "/snapshot-XXXXXX";
}
bool x11Available() {
    return QGuiApplication::platformName() == "xcb" &&
           qEnvironmentVariable("XDG_SESSION_TYPE") != "wayland";
}
QImage x11Image(const QString &mode, QScreen *screen) {
    if (!x11Available())
        return {};
    if (!QGuiApplication::screens().contains(screen))
        screen = fallbackScreen();
    if (!screen)
        return {};
    if (mode != "desktop" && mode != "region") {
        auto image = screen->grabWindow(0).toImage();
        image.setText("screen", screen->name());
        return image;
    }
    QRect bounds;
    qreal scale = 1;
    const auto screens = QGuiApplication::screens();
    for (auto *output : screens) {
        bounds |= output->geometry();
        scale = qMax(scale, output->devicePixelRatio());
    }
    // Keep the sharpest display's resolution when composing mixed-DPI outputs.
    const auto size = QSize(qCeil(bounds.width() * scale), qCeil(bounds.height() * scale));
    if (qint64(size.width()) * size.height() > 128 * 1024 * 1024)
        return {};
    QImage image(size, QImage::Format_RGB32);
    image.fill(Qt::black);
    QPainter painter(&image);
    for (auto *output : screens) {
        const auto part = output->grabWindow(0);
        if (part.isNull())
            return {};
        const QRectF target((output->geometry().topLeft() - bounds.topLeft()) * scale,
                            QSizeF(output->size()) * scale);
        painter.drawImage(target, part.toImage());
    }
    painter.end();
    image.setDevicePixelRatio(scale);
    return image;
}
class RegionSelector final : public QWidget {
    QImage image;
    QPoint start;
    QRect selection;
    bool dragging = false;
    std::function<void(QImage)> done;
    void finish(QImage selected) {
        hide();
        auto callback = std::move(done);
        deleteLater();
        if (callback)
            callback(std::move(selected));
    }

  public:
    RegionSelector(QImage source, QScreen *screen, std::function<void(QImage)> callback)
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint),
          image(std::move(source)), done(std::move(callback)) {
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(UiText::tr("Select Snapshot area"));
        setCursor(Qt::CrossCursor);
        if (screen && QGuiApplication::screens().contains(screen)) {
            showOnScreen(this, screen, true);
        } else {
            QRect bounds;
            for (auto *output : QGuiApplication::screens())
                bounds |= output->geometry();
            setGeometry(bounds);
#ifdef Q_OS_MACOS
            winId();
            NativeMac::prepareOverlay(this);
#endif
            show();
        }
        raise();
        activateWindow();
        grabKeyboard();
        grabMouse();
    }
    ~RegionSelector() override {
        if (done)
            done({});
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.drawImage(rect(), image);
        painter.fillRect(rect(), QColor(0, 0, 0, 105));
        if (!selection.isEmpty()) {
            painter.save();
            painter.setClipRect(selection);
            painter.drawImage(rect(), image);
            painter.restore();
            painter.setPen(QPen(QColor(150, 208, 255), 2));
            painter.drawRect(selection.adjusted(1, 1, -1, -1));
        }
    }
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape)
            finish({});
    }
    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() == Qt::RightButton) {
            finish({});
            return;
        }
        if (event->button() != Qt::LeftButton)
            return;
        start = event->position().toPoint();
        dragging = true;
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        if (!dragging)
            return;
        selection = QRect(start, event->position().toPoint()).normalized().intersected(rect());
        update();
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        if (event->button() != Qt::LeftButton || !dragging)
            return;
        selection = QRect(start, event->position().toPoint()).normalized().intersected(rect());
        if (selection.width() < 3 || selection.height() < 3) {
            finish({});
            return;
        }
        const auto scaleX = qreal(image.width()) / width();
        const auto scaleY = qreal(image.height()) / height();
        auto selected = image.copy(
            QRect(qFloor(selection.x() * scaleX), qFloor(selection.y() * scaleY),
                  qCeil(selection.width() * scaleX), qCeil(selection.height() * scaleY)));
        if (auto *screen = QGuiApplication::screenAt(mapToGlobal(selection.center())))
            selected.setText("screen", screen->name());
        finish(std::move(selected));
    }
};
QWidget *captureX11(QObject *owner, const QString &mode, QScreen *screen,
                    std::function<void(QImage)> done) {
    auto image = x11Image(mode, screen);
    if (mode != "region" || image.isNull()) {
        done(std::move(image));
        return nullptr;
    }
    return selectRegion(owner, std::move(image), nullptr, std::move(done));
}
QWidget *selectRegion(QObject *owner, QImage image, QScreen *screen,
                      std::function<void(QImage)> done) {
    if (image.isNull()) {
        done({});
        return nullptr;
    }
    const QPointer<QObject> guard(owner);
    auto *selector =
        new RegionSelector(std::move(image), screen, [guard, done = std::move(done)](QImage image) {
            if (guard)
                done(std::move(image));
        });
    QObject::connect(owner, &QObject::destroyed, selector, &QWidget::close);
    return selector;
}
} // namespace Capture
