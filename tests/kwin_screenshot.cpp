// KWin's ScreenShot2 interface against a fake KWin on a private session bus: the pixels arrive
// through the pipe as KWin writes them, and every failure ends in an error for the Spectacle
// fallback instead of an image.
#include "kwin_screenshot.hpp"
#include <QDBusVirtualObject>
#include <QtDBus>
#include <QtTest>
#include <cstdio>
#include <unistd.h>

namespace {
constexpr auto service = "org.kde.KWin";
constexpr auto path = "/org/kde/KWin/ScreenShot2";
constexpr auto interface = "org.kde.KWin.ScreenShot2";
constexpr auto control = "/test";
constexpr int width = 64, height = 40, stride = width * 4 + 16;

// The fake screen: every pixel differs from its neighbours, and rows carry padding.
QByteArray pixels() {
    QByteArray data(stride * height, '\x5a');
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            auto *pixel = reinterpret_cast<uchar *>(data.data()) + y * stride + x * 4;
            pixel[0] = uchar(x * 4);
            pixel[1] = uchar(y * 6);
            pixel[2] = uchar((x + y) * 2);
            pixel[3] = 255;
        }
    return data;
}

bool writeAll(int fd, const QByteArray &data) {
    qsizetype written = 0;
    while (written < data.size()) {
        const auto count = ::write(fd, data.constData() + written, size_t(data.size() - written));
        if (count <= 0)
            return false;
        written += count;
    }
    return true;
}
} // namespace

class FakeKWin : public QDBusVirtualObject {
    Q_OBJECT
    QString behaviour = "ok";
    QJsonObject last;

  public:
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &bus) override {
        const auto args = message.arguments();
        if (message.path() == QLatin1String(control)) {
            QVariantList result;
            if (message.member() == "Behave")
                behaviour = args.value(0).toString();
            else if (message.member() == "LastCall")
                result << QString::fromUtf8(QJsonDocument(last).toJson(QJsonDocument::Compact));
            bus.send(message.createReply(result));
            return true;
        }
        const auto member = message.member();
        if (member != "CaptureScreen" && member != "CaptureActiveScreen" &&
            member != "CaptureWorkspace") {
            bus.send(message.createErrorReply(QDBusError::UnknownMethod, "Unknown method"));
            return true;
        }
        const auto options = qdbus_cast<QVariantMap>(args.value(member == "CaptureScreen" ? 1 : 0));
        last = {{"member", member},
                {"screen", member == "CaptureScreen" ? args.value(0).toString() : QString()},
                {"options", QJsonObject::fromVariantMap(options)}};
        if (behaviour == "refuse") {
            bus.send(
                message.createErrorReply("org.kde.KWin.ScreenShot2.Error.NoAuthorized",
                                         "The process is not authorized to take a screenshot"));
            return true;
        }
        const int fd = ::dup(args.last().value<QDBusUnixFileDescriptor>().fileDescriptor());
        const QString screen = member == "CaptureScreen" ? args.value(0).toString() : "Virtual-1";
        const QVariantMap metadata{{"type", "raw"},
                                   {"width", uint(width)},
                                   {"height", uint(height)},
                                   {"stride", uint(stride)},
                                   {"format", uint(QImage::Format_RGBX8888)},
                                   {"scale", 1.0},
                                   {"screen", screen}};
        bus.send(message.createReply(QVariantList{metadata}));
        if (behaviour == "silent") {
            // Keeps the pipe open without writing, as a stuck compositor would.
            QTimer::singleShot(5000, this, [fd] { ::close(fd); });
            return true;
        }
        const int delay = behaviour == "late" ? 300 : 0;
        const auto data = behaviour == "short" ? pixels().left(stride * height / 2) : pixels();
        QTimer::singleShot(delay, this, [fd, data] {
            writeAll(fd, data);
            ::close(fd);
        });
        return true;
    }
};

class KWinScreenshotTest : public QObject {
    Q_OBJECT
    QProcess fake;
    void start() {
        fake.start(QCoreApplication::applicationFilePath(), {"--fake"});
        QVERIFY(fake.waitForStarted(3000));
        QVERIFY(fake.waitForReadyRead(3000));
        QCOMPARE(fake.readLine(), QByteArray("READY\n"));
    }
    QDBusMessage call(const QString &name, const QVariantList &args = {}) {
        auto message =
            QDBusMessage::createMethodCall(service, control, "io.github.ranslator.Test", name);
        message.setArguments(args);
        return QDBusConnection::sessionBus().call(message, QDBus::Block, 1000);
    }
    QJsonObject lastCall() {
        return QJsonDocument::fromJson(call("LastCall").arguments().value(0).toString().toUtf8())
            .object();
    }
    struct Result {
        bool done = false;
        QImage image;
        QString error;
    };
    std::shared_ptr<Result> capture(const KWinScreenshot::Request &request, QObject *owner) {
        auto result = std::make_shared<Result>();
        KWinScreenshot::capture(owner, request, [result](QImage image, QString error) {
            result->done = true;
            result->image = std::move(image);
            result->error = std::move(error);
        });
        return result;
    }
    static QImage expected() {
        const auto data = pixels();
        return QImage(reinterpret_cast<const uchar *>(data.constData()), width, height, stride,
                      QImage::Format_RGBX8888)
            .copy();
    }

  private slots:
    void init() {
        KWinScreenshot::reset();
        start();
    }
    void cleanup() {
        if (fake.state() != QProcess::NotRunning) {
            fake.terminate();
            QVERIFY(fake.waitForFinished(3000));
        }
    }
    void captures_the_named_output_with_its_exact_pixels() {
        KWinScreenshot::Request request;
        request.screen = "DP-2";
        request.expectedBytes = stride * height;
        const auto result = capture(request, this);
        QTRY_VERIFY(result->done);
        QVERIFY2(result->error.isEmpty(), qPrintable(result->error));
        QCOMPARE(result->image.size(), QSize(width, height));
        QCOMPARE(result->image.format(), QImage::Format_RGB32);
        QCOMPARE(result->image, expected().convertToFormat(QImage::Format_RGB32));
        QCOMPARE(result->image.text("screen"), QString("DP-2"));
        const auto last = lastCall();
        QCOMPARE(last["member"].toString(), QString("CaptureScreen"));
        QCOMPARE(last["screen"].toString(), QString("DP-2"));
        // The output's own pixels, without the pointer, as Spectacle takes them.
        QCOMPARE(last["options"].toObject()["native-resolution"].toBool(), true);
        QCOMPARE(last["options"].toObject()["include-cursor"].toBool(), false);
        QVERIFY(!KWinScreenshot::refused());
    }
    void captures_the_active_output_or_the_workspace() {
        auto result = capture({}, this);
        QTRY_VERIFY(result->done);
        QCOMPARE(result->image, expected().convertToFormat(QImage::Format_RGB32));
        // Without a name, the image names the output KWin chose.
        QCOMPARE(result->image.text("screen"), QString("Virtual-1"));
        QCOMPARE(lastCall()["member"].toString(), QString("CaptureActiveScreen"));
        KWinScreenshot::Request workspace;
        workspace.workspace = true;
        workspace.screen = "ignored";
        result = capture(workspace, this);
        QTRY_VERIFY(result->done);
        QCOMPARE(result->image, expected().convertToFormat(QImage::Format_RGB32));
        QCOMPARE(lastCall()["member"].toString(), QString("CaptureWorkspace"));
    }
    void more_pixels_than_expected_and_late_writes_still_arrive_whole() {
        KWinScreenshot::Request request;
        request.screen = "DP-1";
        request.expectedBytes = 100;
        auto result = capture(request, this);
        QTRY_VERIFY(result->done);
        QCOMPARE(result->image, expected().convertToFormat(QImage::Format_RGB32));
        // The reply comes before the pixels.
        call("Behave", {"late"});
        result = capture(request, this);
        QTRY_VERIFY_WITH_TIMEOUT(result->done, 3000);
        QCOMPARE(result->image, expected().convertToFormat(QImage::Format_RGB32));
    }
    void incomplete_or_missing_pixels_fail_without_giving_up_the_interface() {
        call("Behave", {"short"});
        auto result = capture({}, this);
        QTRY_VERIFY(result->done);
        QVERIFY(result->image.isNull());
        QVERIFY(!result->error.isEmpty());
        QVERIFY(!KWinScreenshot::refused());
        call("Behave", {"silent"});
        KWinScreenshot::Request request;
        request.timeoutMs = 300;
        QElapsedTimer elapsed;
        elapsed.start();
        result = capture(request, this);
        QTRY_VERIFY_WITH_TIMEOUT(result->done, 3000);
        QVERIFY(elapsed.elapsed() < 2000);
        QVERIFY(result->image.isNull());
        QVERIFY(!KWinScreenshot::refused());
    }
    void a_refusal_or_a_missing_service_is_remembered() {
        call("Behave", {"refuse"});
        auto result = capture({}, this);
        QTRY_VERIFY(result->done);
        QVERIFY(result->image.isNull());
        QVERIFY2(result->error.contains("NoAuthorized"), qPrintable(result->error));
        QVERIFY(KWinScreenshot::refused());
        KWinScreenshot::reset();
        QVERIFY(!KWinScreenshot::refused());
        fake.terminate();
        QVERIFY(fake.waitForFinished(3000));
        result = capture({}, this);
        QTRY_VERIFY(result->done);
        QVERIFY(result->image.isNull());
        QVERIFY(KWinScreenshot::refused());
    }
    void a_destroyed_owner_receives_nothing() {
        call("Behave", {"late"});
        auto *owner = new QObject;
        const auto result = capture({}, owner);
        delete owner;
        QTest::qWait(600);
        QVERIFY(!result->done);
    }
    void raw_images_must_match_their_description() {
        const QVariantMap good{{"type", "raw"},
                               {"width", uint(width)},
                               {"height", uint(height)},
                               {"stride", uint(stride)},
                               {"format", uint(QImage::Format_RGBX8888)}};
        // The image keeps the buffer it was read into.
        QByteArray data = pixels();
        const char *buffer = data.constData();
        const auto image = KWinScreenshot::fromRaw(std::move(data), good);
        QCOMPARE(image, expected());
        QCOMPARE(reinterpret_cast<const char *>(image.constBits()), buffer);
        auto with = [&good](const char *key, QVariant value) {
            auto metadata = good;
            metadata.insert(key, value);
            return metadata;
        };
        QVERIFY(KWinScreenshot::fromRaw(pixels(), with("type", "png")).isNull());
        QVERIFY(KWinScreenshot::fromRaw(pixels(), with("stride", uint(width * 4 - 1))).isNull());
        QVERIFY(KWinScreenshot::fromRaw(pixels(), with("height", uint(height + 1))).isNull());
        QVERIFY(KWinScreenshot::fromRaw(pixels(), with("width", 0u)).isNull());
        QVERIFY(KWinScreenshot::fromRaw(pixels(), with("format", 0u)).isNull());
        QVERIFY(KWinScreenshot::fromRaw(pixels(), with("format", 9999u)).isNull());
        QVERIFY(KWinScreenshot::fromRaw(pixels().left(stride * height - 1), good).isNull());
    }
};

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    if (!qEnvironmentVariableIsSet("RANSLATOR_TEST_BUS"))
        return 2;
    if (app.arguments().contains("--fake")) {
        FakeKWin kwin;
        auto bus = QDBusConnection::sessionBus();
        if (!bus.registerService(service) || !bus.registerVirtualObject(path, &kwin) ||
            !bus.registerVirtualObject(control, &kwin))
            return 3;
        std::puts("READY");
        std::fflush(stdout);
        return app.exec();
    }
    KWinScreenshotTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "kwin_screenshot.moc"
