#include "kwin_screenshot.hpp"
#include "background.hpp"
#include "timing.hpp"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QPointer>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <poll.h>
#include <unistd.h>

namespace KWinScreenshot {
namespace {
// Set once the interface answered in a way that will not change in this session.
bool unusable = false;

// Errors after which the interface is not tried again until Ranslator restarts.
bool lasting(const QString &error) {
    return error == QLatin1String("org.freedesktop.DBus.Error.ServiceUnknown") ||
           error == QLatin1String("org.freedesktop.DBus.Error.UnknownMethod") ||
           error == QLatin1String("org.freedesktop.DBus.Error.UnknownObject") ||
           error == QLatin1String("org.freedesktop.DBus.Error.UnknownInterface") ||
           error == QLatin1String("org.freedesktop.DBus.Error.AccessDenied") ||
           error.endsWith(QLatin1String(".NoAuthorized"));
}

// Reads the pipe until KWin closes it. Runs on a worker thread; an empty result means the pipe
// failed or stayed silent for `timeoutMs`.
QByteArray readPipe(int fd, qint64 expected, int timeoutMs) {
    QByteArray data(qMax<qint64>(expected, 1 << 20), Qt::Uninitialized);
    qint64 used = 0;
    QElapsedTimer elapsed;
    elapsed.start();
    bool ended = false;
    while (!ended) {
        const qint64 left = timeoutMs - elapsed.elapsed();
        if (left <= 0)
            break;
        pollfd ready{fd, POLLIN, 0};
        const int polled = ::poll(&ready, 1, int(left));
        if (polled < 0 && errno == EINTR)
            continue;
        if (polled <= 0)
            break;
        // A full buffer grows only when more than the expected bytes arrive, not for the end.
        char spill[65536];
        const bool full = used == data.size();
        const ssize_t count = full ? ::read(fd, spill, sizeof spill)
                                   : ::read(fd, data.data() + used, size_t(data.size() - used));
        if (count < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (count < 0)
            break;
        if (count == 0) {
            ended = true;
        } else if (full) {
            data.resize(qMax(data.size() * 2, used + count));
            std::memcpy(data.data() + used, spill, size_t(count));
            used += count;
        } else {
            used += count;
        }
    }
    ::close(fd);
    if (!ended)
        return {};
    data.truncate(used);
    return data;
}

struct Pending {
    QPointer<QObject> owner;
    std::function<void(QImage, QString)> done;
    QString screen;
    bool replied = false, read = false, finished = false;
    QVariantMap metadata;
    QString error;
    QByteArray data;
};

void finish(const std::shared_ptr<Pending> &state) {
    if (state->finished || !state->replied || !state->read)
        return;
    state->finished = true;
    if (!state->owner)
        return;
    if (!state->error.isEmpty()) {
        state->done({}, state->error);
        return;
    }
    QImage image = fromRaw(std::move(state->data), state->metadata);
    if (image.isNull()) {
        state->done({}, QStringLiteral("KWin sent an incomplete screenshot"));
        return;
    }
    // The formats Qt paints without converting on every frame, as a decoded PNG screenshot
    // has (KWin sends RGBX8888).
    const auto native =
        image.hasAlphaChannel() ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32;
    if (image.format() != native)
        image.convertTo(native);
    const QString screen = state->metadata.value(QStringLiteral("screen")).toString();
    image.setText(QStringLiteral("screen"), screen.isEmpty() ? state->screen : screen);
    state->done(std::move(image), {});
}
} // namespace

bool available() {
    return !unusable && QGuiApplication::platformName().startsWith(QLatin1String("wayland")) &&
           qEnvironmentVariable("XDG_CURRENT_DESKTOP").contains(QLatin1String("KDE")) &&
           !QFile::exists(QStringLiteral("/.flatpak-info")) &&
           qEnvironmentVariable("RANSLATOR_KWIN_SCREENSHOT") != QLatin1String("0");
}

bool refused() { return unusable; }

void reset() { unusable = false; }

QImage fromRaw(QByteArray data, const QVariantMap &metadata) {
    if (metadata.value(QStringLiteral("type")).toString() != QLatin1String("raw"))
        return {};
    const qint64 width = metadata.value(QStringLiteral("width")).toLongLong();
    const qint64 height = metadata.value(QStringLiteral("height")).toLongLong();
    const qint64 stride = metadata.value(QStringLiteral("stride")).toLongLong();
    const uint value = metadata.value(QStringLiteral("format")).toUInt();
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535 ||
        value <= QImage::Format_Invalid || value >= QImage::NImageFormats)
        return {};
    const auto format = QImage::Format(value);
    const qint64 row = (width * QImage::toPixelFormat(format).bitsPerPixel() + 7) / 8;
    if (stride < row || stride > std::numeric_limits<int>::max() ||
        qint64(data.size()) < stride * height)
        return {};
    // The image keeps the buffer it was read into: no copy of a full screen.
    auto *held = new QByteArray(std::move(data));
    return QImage(
        reinterpret_cast<uchar *>(held->data()), int(width), int(height), qsizetype(stride), format,
        [](void *buffer) { delete static_cast<QByteArray *>(buffer); }, held);
}

void capture(QObject *owner, const Request &request, std::function<void(QImage, QString)> done) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        done({}, QStringLiteral("Could not create a pipe for the screenshot"));
        return;
    }
    const QString service = QStringLiteral("org.kde.KWin");
    const QString path = QStringLiteral("/org/kde/KWin/ScreenShot2");
    const QString interface = QStringLiteral("org.kde.KWin.ScreenShot2");
    // As Spectacle asks: the output's own pixels (not scaled to logical size), no pointer.
    const QVariantMap options{{QStringLiteral("native-resolution"), true},
                              {QStringLiteral("include-cursor"), false}};
    QDBusMessage message;
    if (request.workspace) {
        message = QDBusMessage::createMethodCall(service, path, interface,
                                                 QStringLiteral("CaptureWorkspace"));
        message << options;
    } else if (!request.screen.isEmpty()) {
        message = QDBusMessage::createMethodCall(service, path, interface,
                                                 QStringLiteral("CaptureScreen"));
        message << request.screen << options;
    } else {
        message = QDBusMessage::createMethodCall(service, path, interface,
                                                 QStringLiteral("CaptureActiveScreen"));
        message << options;
    }
    // The message holds a duplicate of the write end; ours closes now, so the pipe ends when
    // KWin has written everything and closed its own.
    message << QVariant::fromValue(QDBusUnixFileDescriptor(fds[1]));
    ::close(fds[1]);
    auto state = std::make_shared<Pending>();
    state->owner = owner;
    state->done = std::move(done);
    state->screen = request.screen;
    const int timeout = request.timeoutMs;
    const qint64 expected = request.expectedBytes;
    const int readEnd = fds[0];
    Background::run<QByteArray>(
        [readEnd, expected, timeout] { return readPipe(readEnd, expected, timeout); },
        [state](QByteArray data) {
            Timing::mark("kwin screenshot read");
            state->data = std::move(data);
            state->read = true;
            finish(state);
        });
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(message, timeout), qApp);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, qApp,
                     [state](QDBusPendingCallWatcher *call) {
                         QDBusPendingReply<QVariantMap> reply = *call;
                         if (reply.isError()) {
                             const auto error = reply.error();
                             if (lasting(error.name()))
                                 unusable = true;
                             state->error = error.name() + QStringLiteral(": ") + error.message();
                         } else {
                             state->metadata = reply.value();
                         }
                         state->replied = true;
                         call->deleteLater();
                         finish(state);
                     });
}
} // namespace KWinScreenshot
