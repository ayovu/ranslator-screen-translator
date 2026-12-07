#include "portal.hpp"
#include "file_chooser.hpp"
#include <QDBusContext>
#include <QDBusInterface>
#include <QDBusMetaType>
#include <QDBusReply>
#include <QProcess>
#include <QTest>
#include <QTimer>

// Runs in a separate process on a private bus; no real desktop content or permissions are used.
class FakePortal : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.Screenshot")
    Q_PROPERTY(uint version READ portalVersion)
    Q_PROPERTY(uint AvailableTargets READ targets)
    uint code = 0;
    uint version = 2, availableTargets = 0;
    bool legacy = false, immediate = false;
    QVariantMap lastOptions;

  public:
    uint portalVersion() const { return version; }
    uint targets() const { return availableTargets; }

  public slots:
    void Configure(uint nextCode) { code = nextCode; }
    void Behavior(bool useLegacyPath, bool respondImmediately, uint apiVersion, uint targetFlags) {
        legacy = useLegacyPath;
        immediate = respondImmediately;
        version = apiVersion;
        availableTargets = targetFlags;
    }
    QVariantMap LastOptions() { return lastOptions; }
    QDBusObjectPath Screenshot(const QString &, const QVariantMap &options) {
        lastOptions = options;
        const auto caller = message().service().mid(1).replace('.', '_');
        const auto path = "/org/freedesktop/portal/desktop/request/" + caller + "/" +
                          (legacy ? "legacy_" : "") + options.value("handle_token").toString();
        auto reply = [path, response = code] {
            auto signal =
                QDBusMessage::createSignal(path, "org.freedesktop.portal.Request", "Response");
            signal << response << QVariantMap{{"uri", "file:///synthetic-screenshot.png"}};
            QDBusConnection::sessionBus().send(signal);
        };
        if (immediate)
            reply();
        else
            QTimer::singleShot(60, this, reply);
        return QDBusObjectPath(path);
    }
};

class FakeSession : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.Session")
    std::function<void()> closed;

  public:
    FakeSession(QObject *parent, std::function<void()> callback)
        : QObject(parent), closed(std::move(callback)) {}
  public slots:
    void Close() { closed(); }
};
class FakeShortcuts : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.GlobalShortcuts")
    QStringList sessions, bound, closed;
    QDBusObjectPath response(const QVariantMap &options, const QVariantMap &results, int delay) {
        const auto caller = message().service().mid(1).replace('.', '_');
        const auto path = "/org/freedesktop/portal/desktop/request/" + caller + "/" +
                          options.value("handle_token").toString();
        QTimer::singleShot(delay, this, [path, results] {
            auto signal =
                QDBusMessage::createSignal(path, "org.freedesktop.portal.Request", "Response");
            signal << 0u << results;
            QDBusConnection::sessionBus().send(signal);
        });
        return QDBusObjectPath(path);
    }
  public slots:
    QDBusObjectPath CreateSession(const QVariantMap &options) {
        const auto caller = message().service().mid(1).replace('.', '_');
        const auto path = "/org/freedesktop/portal/desktop/session/" + caller + "/" +
                          options.value("session_handle_token").toString();
        sessions.append(path);
        auto *session = new FakeSession(this, [this, path] { closed.append(path); });
        QDBusConnection::sessionBus().registerObject(path, session,
                                                     QDBusConnection::ExportAllSlots);
        return response(options, {{"session_handle", path}}, sessions.size() == 1 ? 150 : 20);
    }
    QDBusObjectPath BindShortcuts(const QDBusObjectPath &session,
                                  const QList<PortalShortcut> &shortcuts, const QString &,
                                  const QVariantMap &options) {
        bound.append(session.path());
        return response(options, {{"shortcuts", QVariant::fromValue(shortcuts)}}, 20);
    }
    QVariantMap State() { return {{"sessions", sessions}, {"bound", bound}, {"closed", closed}}; }
    void ActivateAll() {
        for (const auto &session : sessions) {
            auto signal =
                QDBusMessage::createSignal("/org/freedesktop/portal/desktop",
                                           "org.freedesktop.portal.GlobalShortcuts", "Activated");
            signal << QVariant::fromValue(QDBusObjectPath(session)) << QString("once")
                   << qulonglong(1) << QVariantMap{};
            QDBusConnection::sessionBus().send(signal);
        }
    }
};

// ---- File chooser (OpenFile/SaveFile) -----------------------------------------------------
class FakeRequest : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.Request")
    std::function<void()> closed;

  public:
    FakeRequest(QObject *parent, std::function<void()> callback)
        : QObject(parent), closed(std::move(callback)) {}
  public slots:
    void Close() { closed(); }
};
// Records the last request in plain D-Bus types and answers with the configured code and URI
// after a delay (never when it is negative).
class FakeFileChooser : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.FileChooser")
    uint code = 0;
    QString uri;
    int delay = 40;
    int calls = 0;
    QVariantMap last;
    QStringList closed;
    static QString describe(const PortalFilter &filter) {
        QStringList parts{filter.name};
        for (const auto &rule : filter.rules)
            parts << QString::number(rule.type) << rule.pattern;
        return parts.join('|');
    }
    QDBusObjectPath record(const QString &method, const QString &parent, const QString &title,
                           const QVariantMap &options) {
        const auto caller = message().service().mid(1).replace('.', '_');
        const auto path = "/org/freedesktop/portal/desktop/request/" + caller + "/" +
                          options.value("handle_token").toString();
        ++calls;
        last = {{"method", method},
                {"parent", parent},
                {"title", title},
                {"path", path},
                {"token", options.value("handle_token").toString()},
                {"hasName", options.contains("current_name")},
                {"name", options.value("current_name").toString()},
                {"folder", options.value("current_folder").toByteArray()},
                {"keys", QStringList(options.keys())}};
        if (options.contains("filters")) {
            const auto argument = options.value("filters").value<QDBusArgument>();
            last["filtersSignature"] = argument.currentSignature();
            QList<PortalFilter> filters;
            argument >> filters;
            QStringList described;
            for (const auto &filter : filters)
                described << describe(filter);
            last["filters"] = described;
        }
        if (options.contains("current_filter")) {
            const auto argument = options.value("current_filter").value<QDBusArgument>();
            last["currentFilterSignature"] = argument.currentSignature();
            PortalFilter filter;
            argument >> filter;
            last["currentFilter"] = describe(filter);
        }
        QDBusConnection::sessionBus().registerObject(
            path, new FakeRequest(this, [this, path] { closed.append(path); }),
            QDBusConnection::ExportAllSlots);
        if (delay >= 0)
            QTimer::singleShot(delay, this, [path, response = code, file = uri] {
                auto signal =
                    QDBusMessage::createSignal(path, "org.freedesktop.portal.Request", "Response");
                QVariantMap results;
                if (!file.isEmpty())
                    results["uris"] = QStringList{file};
                signal << response << results;
                QDBusConnection::sessionBus().send(signal);
            });
        return QDBusObjectPath(path);
    }

  public slots:
    void Configure(uint nextCode, const QString &nextUri, int nextDelay) {
        code = nextCode;
        uri = nextUri;
        delay = nextDelay;
    }
    QDBusObjectPath OpenFile(const QString &parent, const QString &title,
                             const QVariantMap &options) {
        return record("OpenFile", parent, title, options);
    }
    QDBusObjectPath SaveFile(const QString &parent, const QString &title,
                             const QVariantMap &options) {
        return record("SaveFile", parent, title, options);
    }
    QVariantMap State() {
        auto state = last;
        state["calls"] = calls;
        state["closed"] = closed;
        return state;
    }
};
// ---- End of file chooser fakes -------------------------------------------------------------

class PortalTest : public QObject {
    Q_OBJECT
    QProcess service;
    void restart(const QString &mode = "--fake") {
        if (service.state() != QProcess::NotRunning) {
            service.terminate();
            QVERIFY(service.waitForFinished(3000));
        }
        service.start(QCoreApplication::applicationFilePath(), {mode});
        QVERIFY(service.waitForStarted(3000));
        QVERIFY(service.waitForReadyRead(3000));
        QCOMPARE(service.readLine(), QByteArray("READY\n"));
    }
    void configure(uint code) {
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.Screenshot");
        QCOMPARE(remote.call("Configure", code).type(), QDBusMessage::ReplyMessage);
    }
    void behavior(bool legacy, bool immediate, uint version = 2, uint targets = 0) {
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.Screenshot");
        QCOMPARE(remote.call("Behavior", legacy, immediate, version, targets).type(),
                 QDBusMessage::ReplyMessage);
    }

  private slots:
    void initTestCase() { restart(); }
    void acceptedScreenshotReturnsUri() {
        configure(0);
        Portal portal;
        bool done = false;
        QString uri, error;
        portal.screenshot([&](QString result, QString problem) {
            uri = result;
            error = problem;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
        QCOMPARE(uri, "file:///synthetic-screenshot.png");
        QVERIFY(error.isEmpty());
    }
    void requestHandlesAreFollowedIncludingResponsesBeforeTheMethodReply() {
        for (bool legacy : {false, true})
            for (bool immediate : {false, true}) {
                behavior(legacy, immediate);
                configure(0);
                Portal portal;
                bool done = false;
                portal.screenshot([&](QString uri, QString error) {
                    QVERIFY2(error.isEmpty(), qPrintable(error));
                    QCOMPARE(uri, "file:///synthetic-screenshot.png");
                    done = true;
                });
                QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
            }
        behavior(false, false);
    }
    void captureModesUsePortalCapabilitiesWithoutInventingMonitorSupport() {
        for (uint version : {2u, 3u}) {
            behavior(false, false, version, 5u);
            configure(0);
            for (const auto &mode : {"auto", "desktop", "region", "picker"}) {
                Portal portal;
                bool done = false;
                portal.screenshot(
                    [&](QString uri, QString error) {
                        QVERIFY(!uri.isEmpty());
                        QVERIFY(error.isEmpty());
                        done = true;
                    },
                    mode);
                QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
                QDBusInterface remote("org.freedesktop.portal.Desktop",
                                      "/org/freedesktop/portal/desktop",
                                      "org.freedesktop.portal.Screenshot");
                QDBusReply<QVariantMap> reply = remote.call("LastOptions");
                QVERIFY(reply.isValid());
                const auto options = reply.value();
                QCOMPARE(options.value("interactive").toBool(),
                         QString(mode) == "region" || QString(mode) == "picker");
                if (version == 3 && QString(mode) != "picker")
                    QCOMPARE(options.value("target").toUInt(), QString(mode) == "region" ? 4u : 1u);
                else
                    QVERIFY(!options.contains("target"));
            }
        }
        behavior(false, false);
    }
    void cancellationAndFailureAreReported() {
        for (uint code : {1u, 2u}) {
            configure(code);
            Portal portal;
            bool done = false;
            QString error;
            portal.screenshot([&](QString uri, QString problem) {
                QVERIFY(uri.isEmpty());
                error = problem;
                done = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
            QVERIFY(error.contains(code == 1 ? "cancelled" : "unavailable"));
        }
    }
    void concurrentCaptureIsRejectedAndClosedRequestIgnoresLateReply() {
        configure(0);
        Portal portal;
        bool first = false, second = false;
        portal.screenshot([&](QString, QString) { first = true; });
        portal.screenshot([&](QString, QString error) { second = error.contains("already open"); });
        QVERIFY(second);
        portal.cancelRequests();
        QTest::qWait(180);
        QVERIFY(!first);
        bool next = false;
        portal.screenshot(
            [&](QString uri, QString error) { next = !uri.isEmpty() && error.isEmpty(); });
        QTRY_VERIFY_WITH_TIMEOUT(next, 3000);
    }
    void replacingShortcutSessionsIgnoresStaleRepliesAndScreenshotCancellation() {
        restart("--fake-shortcuts");
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.GlobalShortcuts");
        auto state = [&] {
            QDBusReply<QVariantMap> reply = remote.call("State");
            return reply.value();
        };
        QStringList triggered, errors;
        const QJsonObject config{{"once", QJsonObject{{"sequence", "Ctrl+Alt+R"}}},
                                 {"continuous", QJsonObject{{"sequence", "Ctrl+Alt+Y"}}},
                                 {"snapshot", QJsonObject{{"sequence", "Ctrl+Alt+O"}}}};
        {
            Portal portal;
            auto trigger = [&](QString id) { triggered.append(id); };
            auto error = [&](QString text) { errors.append(text); };
            portal.bindShortcuts(config, trigger, error);
            QTRY_COMPARE_WITH_TIMEOUT(state()["sessions"].toStringList().size(), 1, 3000);
            portal.bindShortcuts(config, trigger, error);
            portal.cancelScreenshots();
            QTRY_COMPARE_WITH_TIMEOUT(state()["bound"].toStringList().size(), 1, 3000);
            QTRY_COMPARE_WITH_TIMEOUT(state()["closed"].toStringList().size(), 1, 3000);
            const auto result = state();
            QCOMPARE(result["bound"].toStringList().first(),
                     result["sessions"].toStringList().last());
            QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
            QCOMPARE(remote.call("ActivateAll").type(), QDBusMessage::ReplyMessage);
            QTRY_COMPARE_WITH_TIMEOUT(triggered, QStringList{"once"}, 3000);
            // Switching to a native adapter must release completed portal grabs as well.
            portal.cancelRequests();
            QTRY_COMPARE_WITH_TIMEOUT(state()["closed"].toStringList().size(), 2, 3000);
            QCOMPARE(remote.call("ActivateAll").type(), QDBusMessage::ReplyMessage);
            QTest::qWait(80);
            QCOMPARE(triggered, QStringList{"once"});
        }
        QTRY_COMPARE_WITH_TIMEOUT(state()["closed"].toStringList().size(), 2, 3000);
        restart();
    }

    // ---- File chooser (OpenFile/SaveFile) -------------------------------------------------
    void fileChooserSendsFiltersFolderAndParentAndReturnsTheLocalPath() {
        restart("--fake-files");
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.FileChooser");
        QCOMPARE(
            remote.call("Configure", 0u, QString("file:///synthetic/dir/picture%20one.png"), 40)
                .type(),
            QDBusMessage::ReplyMessage);
        FileChooser::Request request;
        request.title = "Translate text in an image";
        request.filters = {{"Images", {"*.png", "*.JPG"}}, {"All files", {"*"}}};
        request.folder = "/synthetic/Pictures";
        request.name = "ignored when opening.png";
        Portal portal;
        int answers = 0;
        uint code = 99;
        QString path;
        portal.chooseFile("wayland:synthetic-handle", request, [&](uint result, QString file) {
            ++answers;
            code = result;
            path = file;
        });
        QTRY_COMPARE_WITH_TIMEOUT(answers, 1, 3000);
        QCOMPARE(code, 0u);
        QCOMPARE(path, QString("/synthetic/dir/picture one.png"));
        QDBusReply<QVariantMap> reply = remote.call("State");
        QVERIFY(reply.isValid());
        const auto state = reply.value();
        QCOMPARE(state["method"].toString(), QString("OpenFile"));
        QCOMPARE(state["parent"].toString(), QString("wayland:synthetic-handle"));
        QCOMPARE(state["title"].toString(), request.title);
        QVERIFY(!state["token"].toString().isEmpty());
        QVERIFY(state["path"].toString().endsWith("/" + state["token"].toString()));
        // Portal patterns are case-sensitive: each letter matches both cases.
        QCOMPARE(state["filtersSignature"].toString(), QString("a(sa(us))"));
        QCOMPARE(state["filters"].toStringList(),
                 QStringList({"Images|0|*.[pP][nN][gG]|0|*.[jJ][pP][gG]", "All files|0|*"}));
        QCOMPARE(state["currentFilterSignature"].toString(), QString("(sa(us))"));
        QCOMPARE(state["currentFilter"].toString(),
                 QString("Images|0|*.[pP][nN][gG]|0|*.[jJ][pP][gG]"));
        // File system paths are NUL-terminated byte strings.
        QCOMPARE(state["folder"].toByteArray(), QByteArray("/synthetic/Pictures\0", 20));
        QVERIFY(!state["hasName"].toBool());
        QTest::qWait(60);
        QCOMPARE(answers, 1);
    }
    void fileChooserSavesWithASuggestedNameAndNoFolderWhenNoneIsGiven() {
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.FileChooser");
        QCOMPARE(
            remote.call("Configure", 0u, QString("file:///synthetic/Pictures/area.png"), 0).type(),
            QDBusMessage::ReplyMessage);
        FileChooser::Request request;
        request.save = true;
        request.title = "Save selected area";
        request.filters = {{"Images", {"*.png"}}, {"", {"*.ignored"}}, {"Empty", {}}};
        request.name = "Ranslator 2026-01-02 03.04.05.png";
        Portal portal;
        QString path;
        portal.chooseFile({}, request, [&](uint code, QString file) {
            QCOMPARE(code, 0u);
            path = file;
        });
        QTRY_COMPARE_WITH_TIMEOUT(path, QString("/synthetic/Pictures/area.png"), 3000);
        QDBusReply<QVariantMap> reply = remote.call("State");
        const auto state = reply.value();
        QCOMPARE(state["method"].toString(), QString("SaveFile"));
        QCOMPARE(state["parent"].toString(), QString());
        QVERIFY(state["hasName"].toBool());
        QCOMPARE(state["name"].toString(), request.name);
        // Filters without a name or a pattern are left out; no folder lets the desktop choose.
        QCOMPARE(state["filters"].toStringList(), QStringList({"Images|0|*.[pP][nN][gG]"}));
        QVERIFY(!state["keys"].toStringList().contains("current_folder"));
    }
    void fileChooserReportsCancellationFailureAndNonLocalFiles() {
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.FileChooser");
        const QList<std::tuple<uint, QString, uint, QString>> cases{
            {1u, "file:///synthetic/a.png", 1u, ""},
            {2u, "", 2u, ""},
            {0u, "https://example.invalid/picture.png", 2u, "not local"},
            {0u, "", 2u, "no file"}};
        for (const auto &[response, uri, expected, detail] : cases) {
            QCOMPARE(remote.call("Configure", response, uri, 20).type(),
                     QDBusMessage::ReplyMessage);
            Portal portal;
            int answers = 0;
            uint code = 99;
            QString text;
            portal.chooseFile({}, FileChooser::Request{}, [&](uint result, QString value) {
                ++answers;
                code = result;
                text = value;
            });
            QTRY_COMPARE_WITH_TIMEOUT(answers, 1, 3000);
            QCOMPARE(code, expected);
            if (detail.isEmpty())
                QVERIFY2(text.isEmpty(), qPrintable(text));
            else
                QVERIFY2(text.contains(detail), qPrintable(text));
        }
    }
    void fileChooserCancelClosesTheRequestAndIgnoresALateAnswer() {
        QDBusInterface remote("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                              "org.freedesktop.portal.FileChooser");
        auto state = [&] {
            QDBusReply<QVariantMap> reply = remote.call("State");
            return reply.value();
        };
        const int before = state()["calls"].toInt();
        // The dialog stays open until it is closed; then a late answer arrives anyway.
        QCOMPARE(remote.call("Configure", 0u, QString("file:///synthetic/late.png"), 250).type(),
                 QDBusMessage::ReplyMessage);
        Portal portal;
        bool answered = false;
        auto cancel =
            portal.chooseFile({}, FileChooser::Request{}, [&](uint, QString) { answered = true; });
        QTRY_COMPARE_WITH_TIMEOUT(state()["calls"].toInt(), before + 1, 3000);
        const auto path = state()["path"].toString();
        cancel();
        cancel(); // Twice is harmless.
        QTRY_VERIFY_WITH_TIMEOUT(state()["closed"].toStringList().contains(path), 3000);
        QTest::qWait(400);
        QVERIFY(!answered);
        // A cancel that outlives its portal does nothing.
        std::function<void()> orphan;
        {
            Portal gone;
            QCOMPARE(remote.call("Configure", 0u, QString("file:///synthetic/late.png"), -1).type(),
                     QDBusMessage::ReplyMessage);
            orphan = gone.chooseFile({}, FileChooser::Request{}, [](uint, QString) {});
        }
        orphan();
        restart();
    }
    // ---- End of file chooser tests ----------------------------------------------------------

    void cleanupTestCase() {
        service.terminate();
        service.waitForFinished(3000);
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (qEnvironmentVariable("RANSLATOR_TEST_BUS") != "1")
        return 2;
    qDBusRegisterMetaType<PortalShortcut>();
    qDBusRegisterMetaType<QList<PortalShortcut>>();
    qDBusRegisterMetaType<PortalFilterRule>();
    qDBusRegisterMetaType<QList<PortalFilterRule>>();
    qDBusRegisterMetaType<PortalFilter>();
    qDBusRegisterMetaType<QList<PortalFilter>>();
    if (app.arguments().contains("--fake-files")) {
        FakeFileChooser portal;
        auto bus = QDBusConnection::sessionBus();
        if (!bus.registerService("org.freedesktop.portal.Desktop") ||
            !bus.registerObject("/org/freedesktop/portal/desktop", &portal,
                                QDBusConnection::ExportAllSlots))
            return 3;
        fprintf(stdout, "READY\n");
        fflush(stdout);
        return app.exec();
    }
    if (app.arguments().contains("--fake-shortcuts")) {
        FakeShortcuts portal;
        auto bus = QDBusConnection::sessionBus();
        if (!bus.registerService("org.freedesktop.portal.Desktop") ||
            !bus.registerObject("/org/freedesktop/portal/desktop", &portal,
                                QDBusConnection::ExportAllSlots))
            return 3;
        fprintf(stdout, "READY\n");
        fflush(stdout);
        return app.exec();
    }
    if (app.arguments().contains("--fake")) {
        FakePortal portal;
        auto bus = QDBusConnection::sessionBus();
        if (!bus.registerService("org.freedesktop.portal.Desktop") ||
            !bus.registerObject("/org/freedesktop/portal/desktop", &portal,
                                QDBusConnection::ExportAllSlots |
                                    QDBusConnection::ExportAllProperties))
            return 3;
        fprintf(stdout, "READY\n");
        fflush(stdout);
        return app.exec();
    }
    PortalTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "portal.moc"
