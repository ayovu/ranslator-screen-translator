// Dictation regression tests. The microphone is replaced by a recorder command that plays
// synthetic PCM; no real audio device is opened.
#include "dictate.hpp"
#include "design.hpp"
#include "language_picker.hpp"
#include "modes.hpp"

#include <QtTest>
#include <cmath>

static QList<QJsonObject> sentMessages;
static QStringList statuses, translated, popups;
static QString sourceLanguage = "auto";
static int settingsOpened = 0;
static QJsonObject testConfig;

// 16 kHz mono s16le: `toneMs` of a 220 Hz tone, then `silenceMs` of near silence.
static QByteArray synthetic(int toneMs, int silenceMs) {
    QByteArray pcm;
    const int toneSamples = 16 * toneMs, total = 16 * (toneMs + silenceMs);
    for (int i = 0; i < total; ++i) {
        const double value =
            i < toneSamples ? .3 * std::sin(2 * M_PI * 220 * i / 16000.0) : (i % 7 - 3) / 32768.0;
        const auto sample = qint16(std::lround(value * 32767));
        pcm.append(char(sample & 0xff));
        pcm.append(char((sample >> 8) & 0xff));
    }
    return pcm;
}

static QString screenshotDirectory() {
    return qEnvironmentVariable("RANSLATOR_DICTATE_SCREENSHOTS");
}
static void screenshot(QWidget *widget, const QString &name) {
    const auto directory = screenshotDirectory();
    if (!directory.isEmpty())
        QVERIFY(Design::preview(widget).save(QDir(directory).filePath(name + ".png")));
}

class DictationTests : public QObject {
    Q_OBJECT
    QTemporaryDir temporary;
    QWidget window;
    QPlainTextEdit *source = nullptr;

    QString writeRaw(const QString &name, const QByteArray &pcm) {
        const auto path = temporary.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(pcm) != pcm.size())
            qFatal("Could not write the synthetic recording");
        return path;
    }
    QJsonObject lastOfType(const QString &type) {
        for (auto it = sentMessages.crbegin(); it != sentMessages.crend(); ++it)
            if ((*it)["type"].toString() == type)
                return *it;
        return {};
    }
    static QString title() {
        return Dictation::pill()->findChild<QLabel *>("dictationTitle")->text();
    }
    static QString hintText() { return Dictation::pill()->findChild<QLabel *>("muted")->text(); }
    static void cancelDictation() {
        Dictation::pill()->findChild<QPushButton *>("dictationCancel")->click();
        QVERIFY(!Dictation::isBusy());
    }
    // The translator in front: the shortcut docks the pill only in an active Ranslator window.
    static void activate(QWidget &target) {
        QVERIFY(QTest::qWaitForWindowExposed(&target));
        // The offscreen platform keeps a hidden window focused, so showing it again would not
        // make it active: focus another window first.
        QWidget other;
        other.show();
        other.activateWindow();
        QTRY_COMPARE(QApplication::activeWindow(), &other);
        other.hide();
        target.activateWindow();
        // Not qWaitForWindowActive: a focused Tool window of `target` (the pill) satisfies it.
        QTRY_COMPARE(QApplication::activeWindow(), &target);
    }
    void setOptions(const QJsonObject &options) {
        QJsonObject modes;
        modes["dictate"] = options;
        testConfig["modes"] = modes;
    }

  private slots:
    void initTestCase() {
        Design::initialize();
        QVERIFY(temporary.isValid());
        source = new QPlainTextEdit(&window);
        source->setObjectName("sourceText");
        (new QVBoxLayout(&window))->addWidget(source);
        window.resize(640, 420);
        Modes::Host host;
        host.window = &window;
        host.config = [] { return testConfig; };
        host.send = [](QJsonObject message) { sentMessages.append(message); };
        host.status = [](QString text) { statuses << text; };
        host.translateText = [this](QString text) {
            translated << text;
            source->setPlainText(text);
        };
        host.translateInPopup = [](QString text, QString source) {
            popups << text + "|" + source;
            return true;
        };
        host.sourceLanguage = [] { return sourceLanguage; };
        host.temporaryDirectory = [this] { return temporary.path(); };
        host.openSettings = [] { ++settingsOpened; };
        Modes::setHost(host);
    }
    void init() {
        sentMessages.clear();
        statuses.clear();
        translated.clear();
        setOptions({});
        Dictation::setRecorderCommand({});
    }

    void wav_header_describes_16k_mono_pcm() {
        const auto bytes = Dictation::wav(QByteArray(3200, '\0'));
        QCOMPARE(bytes.size(), 44 + 3200);
        QCOMPARE(bytes.left(4), QByteArray("RIFF"));
        QCOMPARE(bytes.mid(8, 8), QByteArray("WAVEfmt "));
        auto u32 = [&](int at) { return qFromLittleEndian<quint32>(bytes.constData() + at); };
        auto u16 = [&](int at) { return qFromLittleEndian<quint16>(bytes.constData() + at); };
        QCOMPARE(u32(4), 36u + 3200u);
        QCOMPARE(u16(20), quint16(1));
        QCOMPARE(u16(22), quint16(1));
        QCOMPARE(u32(24), 16000u);
        QCOMPARE(u16(34), quint16(16));
        QCOMPARE(bytes.mid(36, 4), QByteArray("data"));
        QCOMPARE(u32(40), 3200u);
    }

    void dictated_text_is_inserted_at_the_cursor_with_spaces() {
        int end = 0;
        QCOMPARE(Dictation::insertAt("", 0, " hello ", &end), QString("hello"));
        QCOMPARE(end, 5);
        QCOMPARE(Dictation::insertAt("Good morning", 4, "sunny", &end),
                 QString("Good sunny morning"));
        QCOMPARE(end, 10);
        QCOMPARE(Dictation::insertAt("Hi.", 3, "Bye.", &end), QString("Hi. Bye."));
        QCOMPARE(Dictation::insertAt("Hi. ", 99, "Bye.", &end), QString("Hi. Bye."));
    }

    void custom_commands_round_trip_as_argument_lists() {
        const QStringList argv{"/opt/my stt/run", "--in", "{wav}", "--note", "say \"hi\""};
        QCOMPARE(Dictation::splitCommand(Dictation::joinCommand(argv)), argv);
        QCOMPARE(Dictation::splitCommand("stt -f {wav} -l {language}"),
                 QStringList({"stt", "-f", "{wav}", "-l", "{language}"}));
    }

    void pause_after_speech_stops_records_wav_and_translates_the_result() {
        // The recorder keeps running after its data, as a microphone would.
        const auto raw = writeRaw("speech.raw", synthetic(700, 2000));
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", raw});
        source->setPlainText("Before after");
        auto cursor = source->textCursor();
        cursor.setPosition(6);
        source->setTextCursor(cursor);
        window.show();
        activate(window);
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QVERIFY(Dictation::pill() && Dictation::pill()->isVisible());
        // Docked in the translator over the bottom of the source text, not a separate window
        // (Wayland would ignore its position and centre it over other apps).
        auto *pill = Dictation::pill();
        QVERIFY(!pill->isWindow());
        QCOMPARE(pill->parentWidget(), &window);
        QVERIFY(window.rect().contains(pill->geometry()));
        const QRect sourceRect(source->mapTo(&window, QPoint()), source->size());
        QVERIFY(pill->geometry().center().y() > sourceRect.center().y());
        QVERIFY(qAbs(pill->geometry().center().x() - sourceRect.center().x()) <= 2);
        screenshot(&window, "dictation-docked");
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 5000);
        QVERIFY(!Dictation::isRecording());
        QVERIFY(Dictation::isBusy());
        const auto request = lastOfType("dictate_transcribe");
        QCOMPARE(request["language"].toString(), QString("auto"));
        const auto path = request["path"].toString();
        QVERIFY(path.startsWith(temporary.path()));
        QFile wav(path);
        QVERIFY(wav.open(QIODevice::ReadOnly));
        const auto size = wav.size() - 44;
        // Stopped after ~1.5 s of the 2 s pause: speech plus the pause, never the whole file.
        QVERIFY2(size >= 32000 * 2 && size < 32000 * 5 / 2, qPrintable(QString::number(size)));
        QVERIFY(wav.permissions() & QFileDevice::ReadOwner);
        QVERIFY(!(wav.permissions() & QFileDevice::ReadOther));
        wav.close();
        screenshot(Dictation::pill(), "dictation-transcribing");

        // A stale reply is ignored; the current one is inserted and translated.
        Modes::receive(
            {{"type", "dictate_text"}, {"id", request["id"].toInt() - 1}, {"text", "old"}});
        QVERIFY(translated.isEmpty());
        Modes::receive({{"type", "dictate_text"}, {"id", request["id"]}, {"text", "middle"}});
        QCOMPARE(translated, QStringList{"Before middle after"});
        QCOMPARE(source->textCursor().position(), 13);
        QVERIFY(!Dictation::isBusy());
        QCOMPARE(Dictation::destination(), QString("translator"));
        // The pill says where the text went, briefly, then goes.
        QVERIFY(Dictation::pill()->isVisible());
        QCOMPARE(title(), QString("Inserted into the translator and translated."));
        QCOMPARE(statuses.last(), QString("Inserted into the translator and translated."));
        screenshot(&window, "dictation-done");
        QTRY_VERIFY_WITH_TIMEOUT(!Dictation::pill()->isVisible(), 4000);
        QVERIFY(!QFile::exists(path));
        window.hide();
    }

    // Optional: RANSLATOR_DICTATE_SPEECH=raw 16 kHz s16le speech followed by silence, and
    // RANSLATOR_DICTATE_KEEP=where to copy the recorded WAV for an engine check.
    void synthetic_speech_is_recorded_through_word_gaps_until_the_pause() {
        const auto speech = qEnvironmentVariable("RANSLATOR_DICTATE_SPEECH");
        if (speech.isEmpty())
            QSKIP("Set RANSLATOR_DICTATE_SPEECH to a raw synthetic speech recording");
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", speech});
        Dictation::start();
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 10000);
        const auto path = lastOfType("dictate_transcribe")["path"].toString();
        const auto recorded = QFileInfo(path).size() - 44, total = QFileInfo(speech).size();
        qInfo() << "recorded" << recorded << "of" << total << "bytes";
        // Everything up to the final pause was kept: word gaps did not stop the recording.
        QVERIFY(recorded > total - 32000 * 2);
        const auto keep = qEnvironmentVariable("RANSLATOR_DICTATE_KEEP");
        if (!keep.isEmpty()) {
            QFile::remove(keep);
            QVERIFY(QFile::copy(path, keep));
        }
        Modes::receive({{"type", "dictate_error"},
                        {"id", lastOfType("dictate_transcribe")["id"]},
                        {"text", "done"}});
        Dictation::start();
        for (auto *button : Dictation::pill()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                button->click();
    }

    void without_auto_translate_the_text_is_only_inserted() {
        setOptions({{"auto_translate", false}, {"language", "de"}});
        const auto raw = writeRaw("short.raw", synthetic(600, 1800));
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", raw});
        window.show();
        activate(window);
        source->clear();
        Dictation::start();
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 5000);
        const auto request = lastOfType("dictate_transcribe");
        QCOMPARE(request["language"].toString(), QString("de"));
        Modes::receive({{"type", "dictate_text"}, {"id", request["id"]}, {"text", "Guten Morgen"}});
        QVERIFY(translated.isEmpty());
        QCOMPARE(source->toPlainText(), QString("Guten Morgen"));
        window.hide();
    }

    void manual_stop_and_listening_pill() {
        setOptions({{"stop_on_silence", false}});
        const auto raw = writeRaw("tone.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        Dictation::start();
        QTest::qWait(900);
        QVERIFY(Dictation::isRecording());
        screenshot(Dictation::pill(), "dictation-listening");
        Dictation::start(); // The shortcut and the microphone button toggle.
        QVERIFY(!Dictation::isRecording());
        QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
        // Cancelling while transcribing tells the controller and hides the pill.
        auto *cancel = Dictation::pill()->findChild<QPushButton *>();
        QVERIFY(cancel);
        for (auto *button : Dictation::pill()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                cancel = button;
        cancel->click();
        QCOMPARE(lastOfType("dictate_cancel")["type"].toString(), QString("dictate_cancel"));
        QVERIFY(!Dictation::isBusy());
    }

    void engine_errors_and_missing_recorders_are_explained() {
        Dictation::setRecorderCommand({"/nonexistent/ranslator-recorder"});
        Dictation::start();
        QTRY_VERIFY(!statuses.isEmpty());
        // A sentence for people; the program and the system's reason only in the details.
        QVERIFY2(statuses.last().startsWith("No microphone recorder was found"),
                 qPrintable(statuses.last()));
        QVERIFY(!statuses.last().contains("/nonexistent"));
        QVERIFY(Dictation::pill()->isVisible());
        auto *message = Dictation::pill()->findChild<QLabel *>("muted");
        QCOMPARE(message->text(), statuses.last());
        QVERIFY(message->toolTip().contains("/nonexistent/ranslator-recorder"));
        screenshot(Dictation::pill(), "dictation-error");
        // Pressing again retries rather than leaving the error up.
        const auto raw = writeRaw("again.raw", synthetic(600, 1800));
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", raw});
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 5000);
        const auto id = lastOfType("dictate_transcribe")["id"];
        Modes::receive({{"type", "dictate_error"},
                        {"id", id},
                        {"text", "Voxtype could not transcribe the recording: exit status 1"}});
        QVERIFY2(statuses.last().startsWith("The speech-to-text engine could not transcribe"),
                 qPrintable(statuses.last()));
        QVERIFY(translated.isEmpty());
        Dictation::start(); // Dismisses the error and listens again.
        QVERIFY(Dictation::isRecording());
        auto *pill = Dictation::pill();
        for (auto *button : pill->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                button->click();
        QVERIFY(!Dictation::isBusy());
    }

    void escape_in_any_ranslator_window_cancels_dictation() {
        setOptions({{"stop_on_silence", false}});
        const auto raw = writeRaw("esc.raw", synthetic(100, 0));
        const QStringList recorder{"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done",
                                   "fake", raw};
        // The translator window has its own Esc shortcut, as the quick popup does.
        int windowEscapes = 0;
        auto *shortcut = new QShortcut(QKeySequence(Qt::Key_Escape), &window);
        connect(shortcut, &QShortcut::activated, [&windowEscapes] { ++windowEscapes; });
        const auto guard = qScopeGuard([shortcut] { delete shortcut; });
        window.show();
        window.activateWindow();
        // Not qWaitForWindowActive: a focused Tool window of `window` (the pill) satisfies it.
        QTRY_COMPARE(QApplication::activeWindow(), &window);
        source->setFocus();
        QTest::keyClick(source, Qt::Key_Escape);
        QCOMPARE(windowEscapes, 1); // Without dictation Esc is left alone.

        Dictation::setRecorderCommand(recorder);
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        auto *hint = Dictation::pill()->findChild<QLabel *>("muted");
        QVERIFY(hint && hint->text().contains("Esc"));
        // The pill is docked and never takes focus; Esc in the translator cancels the recording.
        QVERIFY(!Dictation::pill()->isWindow());
        QCOMPARE(QApplication::focusWidget(), source);
        QTest::keyClick(source, Qt::Key_Escape);
        QVERIFY(!Dictation::isBusy());
        QCOMPARE(windowEscapes, 1);
        QVERIFY(!Dictation::pill()->isVisible());

        // While transcribing, Esc cancels the transcription as well.
        Dictation::start();
        QTest::qWait(400);
        Dictation::start();
        QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
        QTest::keyClick(source, Qt::Key_Escape);
        QCOMPARE(lastOfType("dictate_cancel")["type"].toString(), QString("dictate_cancel"));
        QVERIFY(!Dictation::isBusy());
        QCOMPARE(windowEscapes, 1);

        // Started from a global shortcut in another app, Esc goes to that app: no Esc hint.
        window.hide();
        QTRY_VERIFY(!QApplication::activeWindow());
        Dictation::start();
        QVERIFY(!hint->text().contains("Esc"));
        // With no Ranslator window open (and outside Wayland), the pill floats on its own.
        QVERIFY(Dictation::pill()->isWindow());
        for (auto *button : Dictation::pill()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                button->click();
        QVERIFY(!Dictation::isBusy());
    }

    void without_a_window_on_wayland_the_translator_opens_to_hold_the_pill() {
        // A separate pill window would be centred over other apps by the compositor.
        Dictation::setToplevelPlacement(0);
        const auto restore = qScopeGuard([] { Dictation::setToplevelPlacement(-1); });
        window.hide();
        QTRY_VERIFY(!window.isVisible());
        setOptions({{"stop_on_silence", false}});
        const auto raw = writeRaw("wayland.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QVERIFY(window.isVisible());
        QVERIFY(!Dictation::pill()->isWindow());
        QCOMPARE(Dictation::pill()->parentWidget(), &window);
        for (auto *button : Dictation::pill()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                button->click();
        QVERIFY(!Dictation::isBusy());
        window.hide();
    }

    void recorder_failures_are_explained_with_the_raw_message_as_detail() {
        // Common failures of pw-record, parecord and arecord.
        QVERIFY(Dictation::recorderFailure("error: pw_context_connect() failed: Host is down", 1)
                    .contains("can't reach the audio server"));
        QVERIFY(Dictation::recorderFailure("Connection failure: Connection refused", 1)
                    .contains("can't reach the audio server"));
        QVERIFY(Dictation::recorderFailure(
                    "arecord: main:831: audio open error: No such file or directory", 1)
                    .contains("No microphone was found"));
        QVERIFY(Dictation::recorderFailure("audio open error: Permission denied", 1)
                    .contains("not allowed to use the microphone"));
        QVERIFY(Dictation::recorderFailure("audio open error: Device or resource busy", 1)
                    .contains("in use by another application"));
        // Unknown lines stay out of the sentence; they are shown as details.
        QVERIFY(!Dictation::recorderFailure("something unusual", 3).contains("something unusual"));
        QVERIFY(Dictation::recorderFailure("", 3).startsWith("The microphone stopped"));
        QVERIFY(Dictation::engineFailure("No speech-to-text engine was found. Install voxtype")
                    .startsWith("Speech to text is not set up"));
        QVERIFY(Dictation::engineFailure("No whisper.cpp model was found. Choose a ggml model")
                    .contains("model file"));
        QVERIFY(Dictation::engineFailure("No speech was recognized. Speak closer")
                    .startsWith("No speech was recognized"));
        QVERIFY(
            Dictation::engineFailure("thread panicked").startsWith("Dictation could not finish"));

        Dictation::setRecorderCommand(
            {"/bin/sh", "-c",
             "echo 'error: pw_context_connect() failed: Host is down' >&2; exit 1"});
        Dictation::start();
        QTRY_VERIFY(!statuses.isEmpty());
        QVERIFY2(statuses.last().startsWith("Ranslator can't reach the audio server"),
                 qPrintable(statuses.last()));
        QLabel *hint = nullptr;
        for (auto *label : Dictation::pill()->findChildren<QLabel *>())
            if (label->text() == statuses.last())
                hint = label;
        QVERIFY(hint);
        QCOMPARE(hint->toolTip(), QString("error: pw_context_connect() failed: Host is down"));
        // A failure is dismissed with Close.
        auto *close = Dictation::pill()->findChild<QPushButton *>("dictationCancel");
        QCOMPARE(close->text(), QString("Close"));
        close->click();
        QVERIFY(!Dictation::isBusy());
    }

    void microphone_button_follows_the_mode_setting() {
        auto *host = new QWidget(&window, Qt::Window);
        auto *layout = new QHBoxLayout(host);
        Dictation::attachButton(layout);
        auto *button = host->findChild<QPushButton *>("dictateButton");
        QVERIFY(button);
        QCOMPARE(button->accessibleName(), QString("Dictate"));
        setOptions({{"enabled", false}});
        host->show();
        QTRY_VERIFY(!button->isVisible());
        host->hide();
        setOptions({{"enabled", true}});
        host->show();
        QTRY_VERIFY(button->isVisible());
        screenshot(host, "dictation-button");
        // Buttons in windows the host does not own leave their visibility alone.
        QWidget stranger;
        Dictation::attachButton(new QHBoxLayout(&stranger));
        setOptions({{"enabled", false}});
        stranger.show();
        QTest::qWait(20);
        QVERIFY(stranger.findChild<QPushButton *>("dictateButton")->isVisible());
        delete host;
    }

    void failed_dictation_offers_try_again_and_settings_in_the_window() {
        window.show();
        activate(window);
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c",
             "echo 'error: pw_context_connect() failed: Host is down' >&2; exit 1"});
        Dictation::start();
        QTRY_VERIFY(!statuses.isEmpty());
        auto *pill = Dictation::pill();
        QVERIFY(pill->isVisible());
        QCOMPARE(pill->parentWidget(), &window);
        QVERIFY(window.rect().contains(pill->geometry()));
        auto *message = pill->findChild<QLabel *>("muted");
        QVERIFY(message->text().startsWith("Ranslator can't reach the audio server"));
        QVERIFY(!message->text().contains("pw_context_connect"));
        QVERIFY(message->toolTip().contains("pw_context_connect"));
        auto *retry = pill->findChild<QPushButton *>("dictationRetry");
        auto *settings = pill->findChild<QPushButton *>("dictationSettings");
        QVERIFY(retry && retry->isVisible());
        QVERIFY(settings && settings->isVisible());
        QVERIFY(pill->findChild<QPushButton *>("primary")->isHidden());
        screenshot(&window, "dictation-error-docked");
        screenshot(pill, "dictation-error-actions");
        // The failure stays until it is acted on, and Esc in the window dismisses it.
        QTest::qWait(50);
        QVERIFY(Dictation::isBusy());
        QTest::keyClick(source, Qt::Key_Escape);
        QVERIFY(!Dictation::isBusy());
        QVERIFY(!pill->isVisible());

        // Try again listens again.
        statuses.clear();
        Dictation::start();
        QTRY_VERIFY(!statuses.isEmpty());
        const auto raw = writeRaw("retry.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        retry->click();
        QVERIFY(Dictation::isRecording());
        QVERIFY(!retry->isVisible());
        QTest::qWait(400);
        Dictation::pill()->findChild<QPushButton *>("primary")->click();
        QVERIFY(!Dictation::isRecording());
        QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
        Modes::receive({{"type", "dictate_error"},
                        {"id", lastOfType("dictate_transcribe")["id"]},
                        {"text", "No speech-to-text engine was found. Install voxtype."}});
        QVERIFY(message->text().startsWith("Speech to text is not set up"));
        QCOMPARE(message->toolTip(),
                 QString("No speech-to-text engine was found. Install voxtype."));
        // Open settings opens Settings and dismisses the failure.
        const int opened = settingsOpened;
        settings->click();
        QCOMPARE(settingsOpened, opened + 1);
        QVERIFY(!Dictation::isBusy());
        window.hide();
    }

    // A docked pill that has to shrink must not relayout its window over and over: it once
    // kept a core busy in the narrow quick popup for the whole dictation.
    void docked_pill_settles_in_a_narrow_window() {
        struct LayoutCounter : QObject {
            int requests = 0;
            bool eventFilter(QObject *watched, QEvent *event) override {
                if (event->type() == QEvent::LayoutRequest)
                    ++requests;
                return QObject::eventFilter(watched, event);
            }
        } counter;
        const auto size = window.size();
        window.resize(360, 420);
        window.show();
        activate(window);
        window.installEventFilter(&counter);
        const auto restore = qScopeGuard([&] {
            window.removeEventFilter(&counter);
            if (Dictation::isBusy())
                QTest::keyClick(source, Qt::Key_Escape);
            window.hide();
            window.resize(size);
        });
        const auto settled = [&](const char *look) {
            auto *pill = Dictation::pill();
            QTRY_VERIFY(pill && pill->isVisible());
            QCOMPARE(pill->parentWidget(), &window);
            QTest::qWait(100);
            counter.requests = 0;
            QTest::qWait(300);
            QVERIFY2(counter.requests < 5,
                     qPrintable(QString("%1 pill: %2 layout requests in 300 ms")
                                    .arg(look)
                                    .arg(counter.requests)));
            // The body fits; only the shadow canvas around it may be clipped.
            QVERIFY(pill->width() - 2 * int(Design::windowInset) <= window.width());
        };

        setOptions({{"stop_on_silence", false}});
        const auto raw = writeRaw("narrow.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        settled("listening");
        QTest::keyClick(source, Qt::Key_Escape);
        QVERIFY(!Dictation::isBusy());

        statuses.clear();
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c",
             "echo 'error: pw_context_connect() failed: Host is down' >&2; exit 1"});
        Dictation::start();
        QTRY_VERIFY(!statuses.isEmpty());
        settled("failed");
        QTest::keyClick(source, Qt::Key_Escape);
        QVERIFY(!Dictation::isBusy());

        // Setup pill with multiple wide action buttons wraps cleanly inside a narrow window.
        Modes::receive({{"type", "dictate_engines"},
                        {"active", QJsonValue::Null},
                        {"engines", QJsonArray{QJsonObject{{"id", "voxtype"}, {"available", false}}}}});
        Dictation::start();
        settled("setup");
        auto *pill = Dictation::pill();
        auto *setup = pill->findChild<QPushButton *>("dictationSettings");
        auto *again = pill->findChild<QPushButton *>("dictationRetry");
        auto *close = pill->findChild<QPushButton *>("dictationCancel");
        QVERIFY(setup->isVisible() && again->isVisible() && close->isVisible());
        QVERIFY(pill->rect().contains(setup->geometry()));
        QVERIFY(pill->rect().contains(again->geometry()));
        QVERIFY(pill->rect().contains(close->geometry()));
        Modes::receive({{"type", "dictate_engines"},
                        {"active", "voxtype"},
                        {"engines", QJsonArray{QJsonObject{{"id", "voxtype"},
                                                           {"available", true},
                                                           {"detail", "/usr/bin/voxtype"}}}}});
    }

    // A form in a scroll area kept the status at the height of "Looking…", cutting lines off.
    void engine_status_shows_every_line_in_a_scrolling_form() {
        auto *content = new QWidget;
        auto *form = new QFormLayout(content);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        QScrollArea scroll;
        scroll.setWidgetResizable(true);
        scroll.setWidget(content);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) {
            auto *l = new QLabel(text);
            l->setWordWrap(true);
            return l;
        };
        rows.collectors = &collectors;
        Dictation::addSettings(rows, {{"engine", "whisper-cpp"}});
        scroll.resize(520, 400);
        scroll.show();
        QTest::qWait(100);
        Modes::receive(
            {{"type", "dictate_engines"},
             {"active", ""},
             {"engines",
              QJsonArray{
                  QJsonObject{{"id", "voxtype"}, {"available", true}, {"path", "/bin/voxtype"}},
                  QJsonObject{{"id", "whisper-cpp"}, {"available", false}},
                  QJsonObject{{"id", "custom"}, {"available", false}}}}});
        QTest::qWait(200);
        auto *status = content->findChild<QLabel *>("dictateEngineStatus");
        QVERIFY(status->text().count('\n') >= 4);
        QTRY_VERIFY(status->height() >= status->heightForWidth(status->width()));
        // The rows below start under its last line.
        auto *check = content->findChild<QWidget *>("dictateCheck");
        QTRY_VERIFY(check->mapTo(content, QPoint()).y() >=
                    status->mapTo(content, QPoint(0, status->height())).y());
    }

    void settings_collect_engine_options() {
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        Dictation::addSettings(rows, {{"engine", "custom"},
                                      {"custom_command", QJsonArray{"/opt/my stt", "{wav}"}},
                                      {"auto_translate", false}});
        auto *engine = page.findChild<QComboBox *>("dictateEngine");
        QCOMPARE(engine->currentData().toString(), QString("custom"));
        auto *command = page.findChild<QLineEdit *>("dictateCommand");
        QCOMPARE(command->text(), QString("\"/opt/my stt\" {wav}"));
        // The spoken language is the searchable language picker; "auto" is its first entry.
        auto *spoken = page.findChild<LanguagePicker *>("dictateLanguage");
        QVERIFY(spoken);
        QCOMPARE(spoken->value(), QString("auto"));
        // Detected, the translator's source language, or a chosen one (only then the picker).
        auto *mode = page.findChild<QComboBox *>("dictateLanguageMode");
        QCOMPARE(mode->currentData().toString(), QString("auto"));
        page.show();
        QVERIFY(!spoken->isVisible());
        mode->setCurrentIndex(mode->findData("chosen"));
        QVERIFY(spoken->isVisible());
        spoken->setValue("ja");
        page.findChild<QLineEdit *>("dictateModel")->setText("/models/ggml-small.bin");
        page.findChild<QCheckBox *>("dictateStopOnSilence")->setChecked(false);
        // The pause length only matters while stopping on a pause.
        auto *pause = page.findChild<QComboBox *>("dictateSilence");
        QVERIFY(!pause->isEnabled());
        QCOMPARE(pause->currentData().toDouble(), 1.5);
        pause->setCurrentIndex(pause->findData(3.0));
        auto *longest = page.findChild<QComboBox *>("dictateMaxLength");
        QCOMPARE(longest->currentData().toInt(), 120);
        QCOMPARE(longest->currentText(), QString("2 min"));
        longest->setCurrentIndex(longest->findData(300));
        auto *after = page.findChild<QComboBox *>("dictateAfter");
        QCOMPARE(after->currentData().toString(), QString("translator"));
        after->setCurrentIndex(after->findData("copy_translation"));
        QJsonObject candidate{{"modes", QJsonObject{{"dictate", QJsonObject{{"enabled", true}}}}}};
        for (const auto &collect : collectors)
            collect(candidate);
        const auto saved = candidate["modes"].toObject()["dictate"].toObject();
        QCOMPARE(saved["enabled"].toBool(), true);
        QCOMPARE(saved["engine"].toString(), QString("custom"));
        QCOMPARE(saved["custom_command"].toArray(), (QJsonArray{"/opt/my stt", "{wav}"}));
        QCOMPARE(saved["language"].toString(), QString("ja"));
        QCOMPARE(saved["model_path"].toString(), QString("/models/ggml-small.bin"));
        QCOMPARE(saved["auto_translate"].toBool(), false);
        QCOMPARE(saved["stop_on_silence"].toBool(), false);
        QCOMPARE(saved["silence_seconds"].toDouble(), 3.0);
        QCOMPARE(saved["max_seconds"].toInt(), 300);
        QCOMPARE(saved["after"].toString(), QString("copy_translation"));
        mode->setCurrentIndex(mode->findData("source"));
        for (const auto &collect : collectors)
            collect(candidate);
        QCOMPARE(candidate["modes"].toObject()["dictate"].toObject()["language"].toString(),
                 QString("source"));
        // Opening the page asks which engines are installed, without a click.
        QTRY_VERIFY(!lastOfType("dictate_engines").isEmpty());
        // Engine discovery replies fill the status line.
        Modes::receive({{"type", "dictate_engines"},
                        {"active", "voxtype"},
                        {"engines", QJsonArray{QJsonObject{{"id", "voxtype"},
                                                           {"label", "Voxtype"},
                                                           {"available", true},
                                                           {"detail", "/usr/bin/voxtype"}},
                                               QJsonObject{{"id", "whisper-cpp"},
                                                           {"label", "whisper.cpp"},
                                                           {"available", false}}}}});
        const auto status = page.findChild<QLabel *>("dictateEngineStatus")->text();
        QVERIFY2(status.startsWith("Ready: dictation uses Voxtype."), qPrintable(status));
        QVERIFY(status.contains("✓ Voxtype found: /usr/bin/voxtype"));
        QVERIFY(status.contains("✗ whisper-cli (whisper.cpp) not found"));
        QVERIFY(status.contains("Microphone recorder:"));
        // The engine check is always offered, Automatic included.
        engine->setCurrentIndex(engine->findData("auto"));
        QVERIFY(page.findChild<QPushButton *>("dictateCheck")->isVisible());
        screenshot(&page, "dictation-settings");

        // Test microphone listens through the same recorder and shows only the level.
        const auto tone = writeRaw("test-tone.raw", synthetic(3000, 1000));
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", tone});
        auto *test = page.findChild<QPushButton *>("dictateTestMicrophone");
        auto *result = page.findChild<QLabel *>("dictateTestResult");
        test->click();
        QVERIFY(result->text().startsWith("Listening for 3 seconds"));
        QVERIFY(!Dictation::isBusy());
        QTRY_COMPARE_WITH_TIMEOUT(result->text(), QString("The microphone works."), 6000);
        QCOMPARE(test->text(), QString("Test microphone"));
        screenshot(&page, "dictation-microphone-test");
        const auto quiet = writeRaw("test-quiet.raw", synthetic(0, 4000));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", quiet});
        test->click();
        QTRY_VERIFY_WITH_TIMEOUT(result->text().startsWith("Only silence was heard"), 6000);
        Dictation::setRecorderCommand({"/nonexistent/ranslator-recorder"});
        test->click();
        QTRY_VERIFY_WITH_TIMEOUT(result->text().startsWith("No microphone recorder was found"),
                                 3000);
        // Nothing was sent for transcription.
        QVERIFY(lastOfType("dictate_transcribe").isEmpty());
    }

    // Without an engine nothing is recorded: the button and the pill say what to set up.
    void missing_engine_is_explained_before_recording() {
        window.show();
        activate(window);
        Modes::receive({{"type", "dictate_engines"},
                        {"active", QJsonValue::Null},
                        {"engines", QJsonArray{QJsonObject{{"id", "voxtype"}, {"available", false}},
                                               QJsonObject{{"id", "whisper-cpp"},
                                                           {"available", false},
                                                           {"detail", "/usr/bin/whisper-cli"}}}}});
        auto *host = new QWidget(&window, Qt::Window);
        Dictation::attachButton(new QHBoxLayout(host));
        auto *button = host->findChild<QPushButton *>("dictateButton");
        QTRY_VERIFY(
            button->toolTip().startsWith("Dictation needs setup: No speech-to-text engine"));
        QCOMPARE(button->accessibleName(), QString("Dictation needs setup"));
        const auto raw = writeRaw("setup.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        Dictation::start();
        QVERIFY(!Dictation::isRecording());
        QVERIFY(Dictation::isBusy());
        auto *pill = Dictation::pill();
        QVERIFY(pill->isVisible());
        QCOMPARE(title(), QString("Dictation needs setup"));
        QVERIFY(hintText().startsWith("No speech-to-text engine was found"));
        auto *setup = pill->findChild<QPushButton *>("dictationSettings");
        auto *again = pill->findChild<QPushButton *>("dictationRetry");
        QVERIFY(setup->isVisible() && again->isVisible());
        QCOMPARE(setup->text(), QString("Set up dictation"));
        QCOMPARE(again->text(), QString("Check again"));
        screenshot(&window, "dictation-setup");
        // Check again asks again; an engine installed since lets the next press listen.
        sentMessages.clear();
        again->click();
        QVERIFY(!again->isEnabled());
        QCOMPARE(lastOfType("dictate_engines")["type"].toString(), QString("dictate_engines"));
        Modes::receive({{"type", "dictate_engines"},
                        {"active", "voxtype"},
                        {"engines", QJsonArray{QJsonObject{{"id", "voxtype"},
                                                           {"available", true},
                                                           {"detail", "/usr/bin/voxtype"}}}}});
        QVERIFY(!Dictation::isBusy());
        QVERIFY(!pill->isVisible());
        QVERIFY(statuses.last().startsWith("Speech to text is ready"));
        QVERIFY(button->toolTip().startsWith("Dictate: speak, then pause"));
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QCOMPARE(title(), QString("Listening… speak now"));
        cancelDictation();
        delete host;
        window.hide();
    }

    void listening_says_how_it_ends_and_who_transcribes() {
        setOptions({{"silence_seconds", 0.8}});
        const auto raw = writeRaw("quick.raw", synthetic(700, 2000));
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", raw});
        window.show();
        activate(window);
        Dictation::start();
        QCOMPARE(title(), QString("Listening… speak now"));
        QCOMPARE(hintText(),
                 QString("Stops after 0.8 s of silence · Stop to finish now · Esc to cancel"));
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 5000);
        // A shorter pause ends the recording sooner: speech plus about 0.8 s.
        const auto request = lastOfType("dictate_transcribe");
        const auto size = QFileInfo(request["path"].toString()).size() - 44;
        QVERIFY2(size < 32000 * 9 / 5, qPrintable(QString::number(size)));
        QCOMPARE(title(), QString("Transcribing with Voxtype…"));
        Modes::receive({{"type", "dictate_progress"}, {"id", request["id"]}, {"engine", "custom"}});
        QCOMPARE(title(), QString("Transcribing with your custom command…"));
        // Reasons work whatever language the message was translated into.
        Modes::receive({{"type", "dictate_error"},
                        {"id", request["id"]},
                        {"reason", "no_speech"},
                        {"text", "Речь не распознана."}});
        QVERIFY(hintText().startsWith("No speech was recognized"));
        QCOMPARE(Dictation::engineFailure("Не найдено", "no_engine"),
                 Dictation::engineFailure("No speech-to-text engine was found."));
        // An engine/model disappearance on an active transcription refreshes engine readiness.
        sentMessages.clear();
        Dictation::pill()->findChild<QPushButton *>("dictationRetry")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 5000);
        const auto retryRequest = lastOfType("dictate_transcribe");
        Modes::receive({{"type", "dictate_error"},
                        {"id", retryRequest["id"]},
                        {"reason", "no_engine"},
                        {"text", "No speech-to-text engine was found."}});
        QCOMPARE(lastOfType("dictate_engines")["type"].toString(), QString("dictate_engines"));
        cancelDictation();
        window.hide();
    }

    void spoken_language_can_follow_the_translator() {
        setOptions({{"language", "source"}, {"stop_on_silence", false}});
        const auto raw = writeRaw("source.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        sourceLanguage = "de";
        Dictation::start();
        QTest::qWait(400);
        Dictation::start();
        QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
        QCOMPARE(lastOfType("dictate_transcribe")["language"].toString(), QString("de"));
        cancelDictation();
        sentMessages.clear();
        sourceLanguage = "auto";
        Dictation::start();
        QTest::qWait(400);
        Dictation::start();
        QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
        QCOMPARE(lastOfType("dictate_transcribe")["language"].toString(), QString("auto"));
        cancelDictation();
    }

    // From the shortcut or tray while another app is focused, the text goes where "After
    // dictation" says, without opening the translator.
    void a_translator_left_behind_another_app_does_not_hide_the_pill() {
        // The translator is open but covered: the user works in another app and presses the
        // shortcut. A pill docked in the translator would be invisible.
        source->clear();
        window.show();
        QWidget other;
        other.show();
        other.activateWindow();
        QTRY_COMPARE(QApplication::activeWindow(), &other);
        setOptions({{"stop_on_silence", false}});
        const auto raw = writeRaw("behind.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QVERIFY(Dictation::pill()->isVisible() && Dictation::pill()->isWindow());
        QTest::qWait(400);
        Dictation::start();
        QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
        Modes::receive({{"type", "dictate_text"},
                        {"id", lastOfType("dictate_transcribe")["id"]},
                        {"text", "Servus"}});
        // The text went to the translator, and the pill moved there to say so.
        QCOMPARE(translated, QStringList{"Servus"});
        QCOMPARE(Dictation::pill()->parentWidget(), &window);
        QVERIFY(!Dictation::pill()->isWindow());
        QCOMPARE(title(), QString("Inserted into the translator and translated."));
        Dictation::pill()->hide();
        window.hide();
    }

    void after_dictation_choices_from_another_app() {
        window.hide();
        QTRY_VERIFY(!QApplication::activeWindow());
        const auto raw = writeRaw("after.raw", synthetic(100, 0));
        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "while :; do cat \"$1\"; sleep 0.1; done", "fake", raw});
        const auto dictate = [this](const QJsonObject &options, const QString &text) {
            setOptions(options);
            sentMessages.clear();
            Dictation::start();
            QTest::qWait(400);
            Dictation::start();
            QTRY_VERIFY(!lastOfType("dictate_transcribe").isEmpty());
            Modes::receive({{"type", "dictate_text"},
                            {"id", lastOfType("dictate_transcribe")["id"]},
                            {"text", text}});
        };

        dictate({{"stop_on_silence", false}, {"after", "copy_transcript"}}, "Guten Tag");
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("Guten Tag"));
        QVERIFY(!window.isVisible());
        QVERIFY(translated.isEmpty());
        QVERIFY(Dictation::pill()->isVisible() && Dictation::pill()->isWindow());
        QVERIFY(title().startsWith("Transcript copied. Paste it with"));
        QCOMPARE(hintText(), QString("“Guten Tag”"));
        screenshot(Dictation::pill(), "dictation-copied");
        // On Wayland the core copies while another app is focused; its failure is shown.
        Modes::receive({{"type", "dictate_error"},
                        {"id", lastOfType("dictate_transcribe")["id"].toInt() + 1},
                        {"reason", "clipboard"},
                        {"text", "The text could not be copied to the clipboard."},
                        {"detail", "A required Wayland protocol is not supported"}});
        QCOMPARE(title(), QString("Dictation failed"));
        QVERIFY(hintText().startsWith("The text could not be copied to the clipboard."));

        dictate({{"stop_on_silence", false}, {"after", "copy_translation"}, {"language", "de"}},
                "Guten Abend");
        const auto request = lastOfType("dictate_translate");
        QCOMPARE(request["text"].toString(), QString("Guten Abend"));
        QCOMPARE(request["source"].toString(), QString("de"));
        QVERIFY(Dictation::isBusy());
        QCOMPARE(title(), QString("Translating…"));
        Modes::receive(
            {{"type", "dictate_translation"}, {"id", request["id"]}, {"text", "Good evening"}});
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("Good evening"));
        QVERIFY(title().startsWith("Translation copied. Paste it with"));
        QVERIFY(!Dictation::isBusy());
        QVERIFY(!window.isVisible());
        // A failed translation still leaves the transcript on the clipboard.
        dictate({{"stop_on_silence", false}, {"after", "copy_translation"}}, "Bonsoir");
        Modes::receive({{"type", "dictate_error"},
                        {"id", lastOfType("dictate_translate")["id"]},
                        {"reason", "translate"},
                        {"text", "The provider is offline."}});
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("Bonsoir"));
        QVERIFY(hintText().contains("transcript was copied instead"));
        cancelDictation();

        dictate({{"stop_on_silence", false}, {"after", "popup"}}, "Hola");
        QCOMPARE(popups, QStringList{"Hola|auto"});
        QVERIFY(translated.isEmpty());
        QVERIFY(!Dictation::pill()->isVisible());

        // The default opens the translator with the text, and says so.
        dictate({{"stop_on_silence", false}}, "Ciao");
        QCOMPARE(translated, QStringList{"Ciao"});
        QCOMPARE(title(), QString("Inserted into the translator and translated."));
        popups.clear();
        translated.clear();
        window.hide();
        Dictation::pill()->hide();
    }
};

QTEST_MAIN(DictationTests)
#include "dictate.moc"
