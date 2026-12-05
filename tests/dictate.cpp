// Dictation regression tests. The microphone is replaced by a recorder command that plays
// synthetic PCM; no real audio device is opened.
#include "design.hpp"
#include "dictate.hpp"
#include "modes.hpp"

#include <QtTest>
#include <cmath>

static QList<QJsonObject> sentMessages;
static QStringList statuses, translated;
static QJsonObject testConfig;

// 16 kHz mono s16le: `toneMs` of a 220 Hz tone, then `silenceMs` of near silence.
static QByteArray synthetic(int toneMs, int silenceMs) {
    QByteArray pcm;
    const int toneSamples = 16 * toneMs, total = 16 * (toneMs + silenceMs);
    for (int i = 0; i < total; ++i) {
        const double value = i < toneSamples ? .3 * std::sin(2 * M_PI * 220 * i / 16000.0)
                                             : (i % 7 - 3) / 32768.0;
        const auto sample = qint16(std::lround(value * 32767));
        pcm.append(char(sample & 0xff));
        pcm.append(char((sample >> 8) & 0xff));
    }
    return pcm;
}

static QString screenshotDirectory() { return qEnvironmentVariable("RANSLATOR_DICTATE_SCREENSHOTS"); }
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
        Modes::Host host;
        host.window = &window;
        host.config = [] { return testConfig; };
        host.send = [](QJsonObject message) { sentMessages.append(message); };
        host.status = [](QString text) { statuses << text; };
        host.translateText = [this](QString text) {
            translated << text;
            source->setPlainText(text);
        };
        host.temporaryDirectory = [this] { return temporary.path(); };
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
        QCOMPARE(Dictation::insertAt("Good morning", 4, "sunny", &end), QString("Good sunny morning"));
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
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QVERIFY(Dictation::pill() && Dictation::pill()->isVisible());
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
        Modes::receive({{"type", "dictate_text"}, {"id", request["id"].toInt() - 1}, {"text", "old"}});
        QVERIFY(translated.isEmpty());
        Modes::receive({{"type", "dictate_text"}, {"id", request["id"]}, {"text", "middle"}});
        QCOMPARE(translated, QStringList{"Before middle after"});
        QCOMPARE(source->textCursor().position(), 13);
        QVERIFY(!Dictation::isBusy());
        QVERIFY(!Dictation::pill()->isVisible());
        QVERIFY(!QFile::exists(path));
        window.hide();
    }

    // Optional: RANSLATOR_DICTATE_SPEECH=raw 16 kHz s16le speech followed by silence, and
    // RANSLATOR_DICTATE_KEEP=where to copy the recorded WAV for an engine check.
    void synthetic_speech_is_recorded_through_word_gaps_until_the_pause() {
        const auto speech = qEnvironmentVariable("RANSLATOR_DICTATE_SPEECH");
        if (speech.isEmpty())
            QSKIP("Set RANSLATOR_DICTATE_SPEECH to a raw synthetic speech recording");
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", speech});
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
        Modes::receive({{"type", "dictate_error"}, {"id", lastOfType("dictate_transcribe")["id"]}, {"text", "done"}});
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
        QVERIFY(statuses.last().contains("could not start"));
        QVERIFY(Dictation::pill()->isVisible());
        screenshot(Dictation::pill(), "dictation-error");
        // Pressing again retries rather than leaving the error up.
        const auto raw = writeRaw("again.raw", synthetic(600, 1800));
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", raw});
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QTRY_VERIFY_WITH_TIMEOUT(!lastOfType("dictate_transcribe").isEmpty(), 5000);
        const auto id = lastOfType("dictate_transcribe")["id"];
        Modes::receive({{"type", "dictate_error"}, {"id", id}, {"text", "Voxtype could not transcribe the recording."}});
        QCOMPARE(statuses.last(), QString("Voxtype could not transcribe the recording."));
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
        // The pill is never activated; Esc pressed in the translator cancels the recording.
        QVERIFY(!Dictation::pill()->isActiveWindow());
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
        for (auto *button : Dictation::pill()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                button->click();
        QVERIFY(!Dictation::isBusy());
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
        QCOMPARE(Dictation::recorderFailure("something unusual", 3),
                 QString("The microphone recorder stopped: something unusual"));
        QCOMPARE(Dictation::recorderFailure("", 3),
                 QString("The microphone recorder stopped (exit code 3)."));

        Dictation::setRecorderCommand(
            {"/bin/sh", "-c", "echo 'error: pw_context_connect() failed: Host is down' >&2; exit 1"});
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
        for (auto *button : Dictation::pill()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Cancel dictation")
                button->click();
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

    void settings_collect_engine_options() {
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) { form->addRow(title, field); };
        rows.setRowVisible = [form](QWidget *field, bool visible) { form->setRowVisible(field, visible); };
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
        page.findChild<QLineEdit *>("dictateLanguage")->setText("ja");
        page.findChild<QLineEdit *>("dictateModel")->setText("/models/ggml-small.bin");
        page.findChild<QCheckBox *>("dictateStopOnSilence")->setChecked(false);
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
        // Engine discovery replies fill the status line.
        Modes::receive({{"type", "dictate_engines"},
                        {"active", "voxtype"},
                        {"engines", QJsonArray{QJsonObject{{"id", "voxtype"}, {"label", "Voxtype"},
                                                           {"available", true},
                                                           {"detail", "/usr/bin/voxtype"}},
                                               QJsonObject{{"id", "whisper-cpp"}, {"label", "whisper.cpp"},
                                                           {"available", false}}}}});
        const auto status = page.findChild<QLabel *>("dictateEngineStatus")->text();
        QVERIFY2(status.contains("Voxtype: /usr/bin/voxtype (in use)"), qPrintable(status));
        QVERIFY(status.contains("whisper.cpp: not found"));
    }
};

QTEST_MAIN(DictationTests)
#include "dictate.moc"
