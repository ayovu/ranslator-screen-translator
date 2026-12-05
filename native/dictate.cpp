// Dictation: speech-to-text input for the translator.
//
// The microphone is read as raw 16 kHz mono 16-bit PCM, either from a recorder process
// (pw-record, parecord or arecord; on the host when running in Flatpak) or, when built with
// RANSLATOR_QT_MULTIMEDIA, from QAudioSource. The same stream feeds the level meter and the
// silence detector, and is saved as a WAV for `src/modes/dictate.rs` to transcribe.
#include "dictate.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"

#include <QtWidgets>
#include <algorithm>
#include <cmath>
#include <memory>

#ifdef HAVE_QT_MULTIMEDIA
#include <QAudioFormat>
#include <QAudioSource>
#include <QMediaDevices>
#endif

namespace Dictation {
namespace {

constexpr int sampleRate = 16000;
constexpr int bytesPerSecond = sampleRate * 2;
constexpr int silenceMs = 1500;
constexpr int maximumSeconds = 120;
const QColor recordingColor("#ff453a");

QStringList recorderOverride;

QJsonObject options() {
    const auto &host = Modes::host();
    if (!host.config)
        return {};
    return host.config()["modes"].toObject()["dictate"].toObject();
}

// Root-mean-square level of little-endian s16 samples, 0..1.
qreal rms(const char *data, qsizetype bytes) {
    const auto count = bytes / 2;
    if (count <= 0)
        return 0;
    double sum = 0;
    for (qsizetype i = 0; i < count; ++i) {
        const auto sample = qint16(quint8(data[2 * i]) | (quint8(data[2 * i + 1]) << 8));
        sum += double(sample) * sample;
    }
    return std::sqrt(sum / count) / 32768.0;
}

// ----- Recording -------------------------------------------------------------------------

class Recorder : public QObject {
  public:
    std::function<void(const char *, qsizetype)> data;
    // A sentence for the user, and the recorder's own message (if any) for details and logs.
    std::function<void(QString message, QString detail)> failed;

    QString start() {
#ifdef HAVE_QT_MULTIMEDIA
        if (recorderOverride.isEmpty() && startAudioSource())
            return {};
#endif
        auto argv = recorderOverride.isEmpty() ? recorderCommand() : recorderOverride;
        if (argv.isEmpty())
            return UiText::tr("No microphone recorder was found. Install PipeWire's pw-record "
                              "(pipewire), parecord (pulseaudio-utils) or arecord (alsa-utils).");
        process = new QProcess(this);
        process->setProgram(argv.takeFirst());
        process->setArguments(argv);
        process->setProcessChannelMode(QProcess::SeparateChannels);
        connect(process, &QProcess::readyReadStandardOutput, this, [this] {
            const auto bytes = process->readAllStandardOutput();
            if (data)
                data(bytes.constData(), bytes.size());
        });
        connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart && failed)
                failed(UiText::tr("The microphone recorder %1 could not start.")
                           .arg(process->program()),
                       process->errorString());
        });
        connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) {
            if (!stopping && failed) {
                const auto detail = QString::fromLocal8Bit(process->readAllStandardError())
                                        .trimmed()
                                        .section('\n', -1);
                qWarning("Ranslator: the microphone recorder %s stopped with code %d: %s",
                         qPrintable(process->program()), code, qPrintable(detail));
                failed(recorderFailure(detail, code), detail);
            }
        });
        process->start();
        return {};
    }
    // Stops the device and delivers what remains in the pipe.
    void stop() {
        stopping = true;
#ifdef HAVE_QT_MULTIMEDIA
        if (source) {
            if (input && data) {
                const auto rest = input->readAll();
                data(rest.constData(), rest.size());
            }
            source->stop();
            return;
        }
#endif
        if (!process || process->state() == QProcess::NotRunning)
            return;
        process->terminate();
        if (!process->waitForFinished(800))
            process->kill();
        process->waitForFinished(200);
        const auto rest = process->readAllStandardOutput();
        if (data)
            data(rest.constData(), rest.size());
    }

  private:
    QProcess *process = nullptr;
    bool stopping = false;
#ifdef HAVE_QT_MULTIMEDIA
    QAudioSource *source = nullptr;
    QIODevice *input = nullptr;
    bool startAudioSource() {
        const auto device = QMediaDevices::defaultAudioInput();
        QAudioFormat format;
        format.setSampleRate(sampleRate);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        if (device.isNull() || !device.isFormatSupported(format))
            return false;
        source = new QAudioSource(device, format, this);
        input = source->start();
        if (!input) {
            delete source;
            source = nullptr;
            return false;
        }
        connect(input, &QIODevice::readyRead, this, [this] {
            const auto bytes = input->readAll();
            if (data)
                data(bytes.constData(), bytes.size());
        });
        return true;
    }
#endif
    static QStringList recorderCommand() {
        const QList<QStringList> candidates{
            {"pw-record", "--raw", "--rate", "16000", "--channels", "1", "--format", "s16",
             "--media-category", "Capture", "--media-role", "Communication", "-P",
             "{ node.description = \"Ranslator dictation\" }", "-"},
            {"parecord", "--raw", "--format=s16le", "--rate=16000", "--channels=1",
             "--client-name=Ranslator"},
            {"arecord", "-q", "-t", "raw", "-f", "S16_LE", "-r", "16000", "-c", "1"}};
        // The sandbox cannot open the microphone without an audio socket; record on the host,
        // as the provider and OCR runtimes already do.
        if (QFile::exists("/.flatpak-info")) {
            auto argv = candidates.first();
            argv.prepend("--host");
            argv.prepend("flatpak-spawn");
            return argv;
        }
        for (const auto &candidate : candidates)
            if (!QStandardPaths::findExecutable(candidate.first()).isEmpty())
                return candidate;
        return {};
    }
};

// ----- Interface -------------------------------------------------------------------------

// Mirrors the quiet toolbar icons; draws a microphone, red while recording.
class MicButton : public GlassButton {
  protected:
    void paintEvent(QPaintEvent *event) override {
        GlassButton::paintEvent(event);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const bool active = property("recording").toBool();
        const auto &theme = Design::theme();
        QColor color = active ? recordingColor : (underMouse() ? theme.ink() : theme.secondary());
        if (!isEnabled())
            p.setOpacity(.35);
        const qreal size = std::min<qreal>(17, height() * .62);
        const QRectF rect((width() - size) / 2, (height() - size) / 2, size, size);
        if (active) {
            QColor halo = recordingColor;
            halo.setAlpha(46);
            p.setPen(Qt::NoPen);
            p.setBrush(halo);
            p.drawEllipse(rect.center(), size * .82, size * .82);
        }
        drawMicrophone(p, rect, color);
    }

  public:
    MicButton() {
        setProperty("quiet", true);
        setFixedSize(30, 30);
        setCursor(Qt::PointingHandCursor);
        setObjectName("dictateButton");
        setAccessibleName(UiText::tr("Dictate"));
        setToolTip(UiText::tr("Dictate: speak, and Ranslator types and translates it"));
        setAttribute(Qt::WA_Hover);
    }
    static void drawMicrophone(QPainter &p, QRectF rect, QColor color) {
        p.save();
        p.translate(rect.topLeft());
        p.scale(rect.width() / 24, rect.height() / 24);
        p.setPen(QPen(color, 1.65, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(QRectF(8.5, 2.5, 7, 12), 3.5, 3.5);
        QPainterPath cup;
        cup.moveTo(5, 11);
        cup.cubicTo(5, 19, 19, 19, 19, 11);
        p.drawPath(cup);
        p.drawLine(QPointF(12, 17.2), QPointF(12, 21));
        p.drawLine(QPointF(8.5, 21), QPointF(15.5, 21));
        p.restore();
    }
};

QList<QPointer<MicButton>> buttons;

// A rolling bar graph of the recent input level.
class LevelMeter : public QWidget {
    QList<qreal> levels = QList<qreal>(22, 0.0);

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const qreal gap = 3, bar = (width() - gap * (levels.size() - 1)) / levels.size();
        QColor color = active ? Design::theme().accent : Design::theme().secondary();
        for (int i = 0; i < levels.size(); ++i) {
            const qreal h = std::max<qreal>(bar, levels[i] * height());
            color.setAlphaF(active ? .45 + .55 * levels[i] : .4);
            p.setPen(Qt::NoPen);
            p.setBrush(color);
            p.drawRoundedRect(QRectF(i * (bar + gap), (height() - h) / 2, bar, h), bar / 2,
                              bar / 2);
        }
    }

  public:
    bool active = true;
    LevelMeter() {
        setFixedSize(112, 30);
        setAccessibleName(UiText::tr("Microphone level"));
    }
    void push(qreal level) {
        levels.removeFirst();
        levels.append(std::clamp(level, 0.0, 1.0));
        update();
    }
    void sweep(qreal phase) {
        for (int i = 0; i < levels.size(); ++i)
            levels[i] = .18 + .22 * (1 + std::sin(phase - i * .45)) / 2;
        update();
    }
};

// A pulsing recording dot.
class Dot : public QWidget {
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPointF center = QRectF(rect()).center();
        QColor halo = color;
        halo.setAlphaF(.25 * pulse);
        p.setPen(Qt::NoPen);
        p.setBrush(halo);
        p.drawEllipse(center, 6 + 5 * pulse, 6 + 5 * pulse);
        p.setBrush(color);
        p.drawEllipse(center, 6, 6);
    }

  public:
    QColor color = recordingColor;
    qreal pulse = 0;
    Dot() { setFixedSize(26, 26); }
};

class Pill : public GlassWindow {
  protected:
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape && cancel)
            cancel();
        else
            GlassWindow::keyPressEvent(event);
    }

  public:
    Dot *dot;
    QLabel *title, *hint, *elapsed;
    LevelMeter *meter;
    QPushButton *stopButton, *cancelButton;
    std::function<void()> stop, cancel;

    explicit Pill(QWidget *owner) : GlassWindow(owner) {
        setObjectName("dictationPill");
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setWindowTitle(UiText::tr("Dictation"));
        setAccessibleName(UiText::tr("Dictation"));
        auto *layout = new QHBoxLayout(this);
        layout->setContentsMargins(36, 30, 32, 30);
        layout->setSizeConstraint(QLayout::SetFixedSize);
        layout->setSpacing(12);
        dot = new Dot;
        layout->addWidget(dot);
        auto *text = new QVBoxLayout;
        text->setSpacing(0);
        title = new QLabel;
        title->setObjectName("dictationTitle");
        QFont font = title->font();
        font.setWeight(QFont::DemiBold);
        title->setFont(font);
        hint = new QLabel;
        hint->setObjectName("muted");
        text->addWidget(title);
        text->addWidget(hint);
        layout->addLayout(text, 1);
        meter = new LevelMeter;
        layout->addWidget(meter);
        elapsed = new QLabel("0:00");
        elapsed->setObjectName("muted");
        elapsed->setMinimumWidth(elapsed->fontMetrics().horizontalAdvance("00:00"));
        elapsed->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        layout->addWidget(elapsed);
        stopButton = new GlassButton(UiText::tr("Stop"));
        stopButton->setObjectName("primary");
        stopButton->setCursor(Qt::PointingHandCursor);
        stopButton->setAccessibleName(UiText::tr("Stop and transcribe"));
        layout->addWidget(stopButton);
        cancelButton = new GlassButton;
        cancelButton->setProperty("glyph", "close");
        cancelButton->setProperty("quiet", true);
        cancelButton->setFixedSize(34, 34);
        cancelButton->setCursor(Qt::PointingHandCursor);
        cancelButton->setAccessibleName(UiText::tr("Cancel dictation"));
        cancelButton->setToolTip(UiText::tr("Cancel dictation"));
        layout->addWidget(cancelButton);
        connect(stopButton, &QPushButton::clicked, this, [this] {
            if (stop)
                stop();
        });
        connect(cancelButton, &QPushButton::clicked, this, [this] {
            if (cancel)
                cancel();
        });
    }
    // `escape`: Esc reaches Ranslator, because one of its windows is active. Started from a
    // global shortcut in another app, Esc belongs to that app and only × cancels.
    void listening(bool stopOnSilence, bool escape) {
        title->setText(UiText::tr("Listening…"));
        hint->setWordWrap(false);
        hint->setFixedWidth(QWIDGETSIZE_MAX);
        hint->setMinimumWidth(0);
        hint->setToolTip({});
        if (escape)
            hint->setText(stopOnSilence ? UiText::tr("Pause to finish · Esc to cancel")
                                        : UiText::tr("Press Stop when done · Esc to cancel"));
        else
            hint->setText(stopOnSilence ? UiText::tr("Pause to finish")
                                        : UiText::tr("Press Stop when done"));
        dot->color = recordingColor;
        meter->active = true;
        meter->show();
        elapsed->show();
        stopButton->show();
        stopButton->setEnabled(true);
        adjustSize();
    }
    void transcribing(const QString &engine) {
        title->setText(UiText::tr("Transcribing…"));
        hint->setText(engine);
        dot->color = Design::theme().accent;
        meter->active = false;
        elapsed->hide();
        stopButton->hide();
        adjustSize();
    }
    void failed(const QString &message, const QString &detail) {
        title->setText(UiText::tr("Dictation failed"));
        hint->setWordWrap(true);
        hint->setFixedWidth(340);
        hint->setText(message);
        // The recorder's own words help with support, but are not the headline.
        hint->setToolTip(detail);
        dot->color = Design::theme().secondary();
        dot->pulse = 0;
        dot->update();
        meter->hide();
        elapsed->hide();
        stopButton->hide();
        adjustSize();
    }
    void place() {
        auto *screen = QGuiApplication::screenAt(QCursor::pos());
        if (!screen)
            screen = QGuiApplication::primaryScreen();
        if (!screen)
            return;
        const auto area = screen->availableGeometry();
        adjustSize();
        move(area.center().x() - width() / 2, area.bottom() - height() - 40);
    }
};

// ----- Session ---------------------------------------------------------------------------

enum class State { Idle, Recording, Transcribing, Failed };

struct Session : QObject {
    State state = State::Idle;
    QPointer<Pill> pill;
    std::unique_ptr<Recorder> recorder;
    QByteArray pcm;
    QElapsedTimer clock;
    QTimer tick;
    qint64 quietSince = -1;
    bool heardSpeech = false, stopOnSilence = true, stopQueued = false;
    qreal floor = 1, smoothed = 0, peak = 0;
    int request = 0;
    QString path;
    QPointer<QLabel> engineStatus;

    Session() {
        tick.setInterval(50);
        connect(&tick, &QTimer::timeout, this, [this] { animate(); });
        // The pill never takes focus (it would steal it from the text being dictated about), so
        // Esc is caught application-wide: in the translator, the quick popup or the pill.
        qApp->installEventFilter(this);
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        const auto type = event->type();
        if ((type != QEvent::ShortcutOverride && type != QEvent::KeyPress) ||
            (state != State::Recording && state != State::Transcribing))
            return QObject::eventFilter(watched, event);
        const auto *key = static_cast<QKeyEvent *>(event);
        // Menus, combo box lists and dialogs keep their own Esc.
        if (key->key() != Qt::Key_Escape || key->modifiers() != Qt::NoModifier ||
            QApplication::activePopupWidget() || QApplication::activeModalWidget())
            return QObject::eventFilter(watched, event);
        if (type == QEvent::ShortcutOverride) {
            // Deliver Esc as a key press instead of triggering a window's Esc shortcut.
            event->accept();
            return true;
        }
        cancel();
        return true;
    }

    Pill *ensurePill() {
        if (!pill) {
            pill = new Pill(Modes::host().window);
            pill->stop = [this] { finish(); };
            pill->cancel = [this] { cancel(); };
        }
        return pill;
    }
    void setButtons() {
        for (const auto &button : std::as_const(buttons))
            if (button) {
                button->setProperty("recording", state == State::Recording);
                button->setAccessibleName(state == State::Recording
                                              ? UiText::tr("Stop dictation")
                                              : UiText::tr("Dictate"));
                button->update();
            }
    }
    void begin() {
        const auto config = options();
        stopOnSilence = config["stop_on_silence"].toBool(true);
        pcm.clear();
        heardSpeech = false;
        stopQueued = false;
        quietSince = -1;
        floor = 1;
        smoothed = 0;
        peak = 0;
        recorder = std::make_unique<Recorder>();
        recorder->data = [this](const char *data, qsizetype size) { consume(data, size); };
        recorder->failed = [this](QString message, QString detail) {
            if (state == State::Recording)
                fail(message, detail);
        };
        state = State::Recording;
        ensurePill()->listening(stopOnSilence, QApplication::activeWindow() != nullptr);
        pill->elapsed->setText("0:00");
        pill->place();
        pill->show();
        pill->raise();
        clock.start();
        tick.start();
        setButtons();
        const auto error = recorder->start();
        if (!error.isEmpty())
            fail(error);
    }
    void consume(const char *data, qsizetype size) {
        if (state != State::Recording || size <= 0)
            return;
        // Judge the stream in 50 ms windows of audio time, however the pipe delivers it.
        constexpr qsizetype window = bytesPerSecond / 20;
        for (qsizetype offset = 0; offset < size && !stopQueued; offset += window) {
            const auto length = std::min(window, size - offset);
            pcm.append(data + offset, length);
            measure(rms(data + offset, length));
        }
    }
    void measure(qreal level) {
        // The quietest level is the room; the loudest is the speaker. Speech is anything well
        // above the room, and a pause is a return to near the room for `silenceMs`.
        floor = std::min(floor * 1.01 + 1e-5, std::max<qreal>(level, 1e-4));
        smoothed = smoothed * .6 + level * .4;
        peak = std::max(peak, smoothed);
        const qreal decibels = 20 * std::log10(std::max<qreal>(smoothed, 1e-5));
        if (pill)
            pill->meter->push((decibels + 58) / 50);
        const qint64 now = pcm.size() * 1000 / bytesPerSecond;
        heardSpeech = heardSpeech || peak > std::max<qreal>(floor * 4, .012);
        if (smoothed > std::max({peak * .15, floor * 2.5, .006}))
            quietSince = -1;
        else if (quietSince < 0)
            quietSince = now;
        if (stopOnSilence && heardSpeech && quietSince >= 0 && now - quietSince >= silenceMs &&
            !stopQueued) {
            stopQueued = true;
            QTimer::singleShot(0, this, [this] { finish(); });
        }
    }
    void animate() {
        if (!pill)
            return;
        const auto ms = clock.elapsed();
        if (state == State::Recording) {
            const int seconds = int(ms / 1000);
            pill->elapsed->setText(
                QString("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QChar('0')));
            pill->dot->pulse = (1 + std::sin(ms / 260.0)) / 2;
            pill->dot->update();
            if (seconds >= maximumSeconds)
                finish();
        } else if (state == State::Transcribing) {
            pill->meter->sweep(ms / 140.0);
            pill->dot->pulse = (1 + std::sin(ms / 200.0)) / 2;
            pill->dot->update();
        }
    }
    // The recorder may be reporting from one of its own signals; delete it afterwards.
    void dropRecorder() {
        if (recorder) {
            recorder->data = nullptr;
            recorder->failed = nullptr;
            recorder.release()->deleteLater();
        }
    }
    void finish() {
        if (state != State::Recording)
            return;
        recorder->stop();
        dropRecorder();
        state = State::Transcribing;
        setButtons();
        if (pcm.size() < bytesPerSecond * 3 / 10) {
            fail(UiText::tr("The recording is too short. Speak after the pill appears."));
            return;
        }
        const auto &host = Modes::host();
        QString directory = host.temporaryDirectory ? host.temporaryDirectory() : QString();
        if (directory.isEmpty())
            directory = QDir::tempPath();
        path = QDir(directory).filePath(QString("dictation-%1.wav").arg(++request));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
            file.write(wav(pcm)) < 0) {
            fail(UiText::tr("The recording could not be saved in %1.").arg(directory));
            return;
        }
        file.close();
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        pcm.clear();
        pill->transcribing(UiText::tr("Speech to text runs on this computer"));
        if (host.send)
            host.send({{"type", "dictate_transcribe"},
                       {"id", request},
                       {"path", path},
                       {"language", options()["language"].toString("auto")}});
    }
    void cancel() {
        if (state == State::Recording && recorder)
            recorder->stop();
        if (state == State::Transcribing && Modes::host().send)
            Modes::host().send({{"type", "dictate_cancel"}});
        if (!path.isEmpty())
            QFile::remove(path);
        reset();
    }
    void reset() {
        dropRecorder();
        state = State::Idle;
        pcm.clear();
        tick.stop();
        ++request; // Late results of a cancelled request are ignored.
        if (pill)
            pill->hide();
        setButtons();
    }
    void fail(const QString &message, const QString &detail = {}) {
        dropRecorder();
        state = State::Failed;
        tick.stop();
        setButtons();
        ensurePill()->failed(message, detail);
        if (!pill->isVisible()) {
            pill->place();
            pill->show();
        }
        if (Modes::host().status)
            Modes::host().status(message);
        const int failedRequest = request;
        QTimer::singleShot(6000, this, [this, failedRequest] {
            if (state == State::Failed && request == failedRequest)
                reset();
        });
    }
    void deliver(const QString &text) {
        const auto &host = Modes::host();
        QFile::remove(path);
        reset();
        auto *window = host.window;
        auto *source = window ? window->findChild<QPlainTextEdit *>("sourceText") : nullptr;
        QString full = text;
        int end = text.size();
        // Continue the text the user is editing; a hidden translator starts afresh.
        if (source && window->isVisible())
            full = insertAt(source->toPlainText(), source->textCursor().position(), text, &end);
        if (options()["auto_translate"].toBool(true) && host.translateText) {
            host.translateText(full);
        } else if (source) {
            source->setPlainText(full);
            window->show();
            window->raise();
            window->activateWindow();
        }
        if (source) {
            auto cursor = source->textCursor();
            cursor.setPosition(std::min<int>(end, source->toPlainText().size()));
            source->setTextCursor(cursor);
            source->setFocus(Qt::OtherFocusReason);
        }
    }
};

Session &session() {
    static auto *instance = new Session;
    return *instance;
}

QString engineSummary(const QJsonObject &message) {
    QStringList lines;
    const auto active = message["active"].toString();
    for (const auto &value : message["engines"].toArray()) {
        const auto engine = value.toObject();
        const auto id = engine["id"].toString();
        QString name = engine["label"].toString();
        if (id == "custom")
            name = UiText::tr("Custom command");
        QString line;
        if (engine["available"].toBool())
            line = id == "whisper-cpp" ? UiText::tr("%1: %2 with %3")
                                             .arg(name, engine["detail"].toString(),
                                                  QFileInfo(engine["model"].toString()).fileName())
                                       : UiText::tr("%1: %2").arg(name, engine["detail"].toString());
        else if (id == "whisper-cpp" && !engine["detail"].toString().isEmpty())
            line = UiText::tr("%1: no ggml model found").arg(name);
        else if (id == "custom")
            line = UiText::tr("%1: not set").arg(name);
        else
            line = UiText::tr("%1: not found").arg(name);
        if (id == active)
            line = UiText::tr("%1 (in use)").arg(line);
        lines << line;
    }
    if (active.isEmpty())
        lines.prepend(UiText::tr("No engine is ready with the saved settings."));
    return lines.join('\n');
}

} // namespace

// ----- Public API ------------------------------------------------------------------------

void setRecorderCommand(const QStringList &argv) { recorderOverride = argv; }

QString recorderFailure(const QString &detail, int exitCode) {
    const auto text = detail.toLower();
    const auto mentions = [&text](std::initializer_list<const char *> needles) {
        return std::any_of(needles.begin(), needles.end(),
                           [&text](const char *needle) { return text.contains(needle); });
    };
    if (mentions({"pw_context_connect", "pa_context_connect", "connection refused",
                  "connection failure", "host is down", "daemon not running"}))
        return UiText::tr("Ranslator can't reach the audio server (PipeWire or PulseAudio). "
                          "Check that sound is running, then try again.");
    if (mentions({"permission denied", "access denied", "not authorized", "not permitted"}))
        return UiText::tr("Ranslator is not allowed to use the microphone. Allow microphone "
                          "access in your system settings, then try again.");
    if (mentions({"device or resource busy"}))
        return UiText::tr("The microphone is in use by another application. Close it, then "
                          "try again.");
    if (mentions({"no such device", "no such entity", "audio open error", "no target",
                  "no source", "no capture"}))
        return UiText::tr("No microphone was found. Connect one, or choose an input device in "
                          "your sound settings.");
    return detail.isEmpty()
               ? UiText::tr("The microphone recorder stopped (exit code %1).").arg(exitCode)
               : UiText::tr("The microphone recorder stopped: %1").arg(detail);
}

QByteArray wav(const QByteArray &pcm) {
    QByteArray bytes;
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);
    const quint32 size = quint32(pcm.size());
    out.writeRawData("RIFF", 4);
    out << quint32(36 + size);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << quint32(sampleRate)
        << quint32(bytesPerSecond) << quint16(2) << quint16(16);
    out.writeRawData("data", 4);
    out << size;
    out.writeRawData(pcm.constData(), pcm.size());
    return bytes;
}

QString insertAt(const QString &existing, int position, const QString &text, int *end) {
    position = std::clamp(position, 0, int(existing.size()));
    auto before = existing.left(position), after = existing.mid(position);
    auto insert = text.trimmed();
    if (!before.isEmpty() && !before.back().isSpace())
        insert.prepend(' ');
    if (!after.isEmpty() && !after.front().isSpace())
        insert.append(' ');
    if (end)
        *end = int(before.size() + insert.size());
    return before + insert + after;
}

QStringList splitCommand(const QString &line) { return QProcess::splitCommand(line); }

QString joinCommand(const QStringList &argv) {
    QStringList quoted;
    for (auto argument : argv) {
        if (argument.isEmpty() || argument.contains(QRegularExpression(R"([\s"'])"))) {
            argument.replace('"', "\"\"\"");
            argument = '"' + argument + '"';
        }
        quoted << argument;
    }
    return quoted.join(' ');
}

bool isRecording() { return session().state == State::Recording; }
bool isBusy() { return session().state != State::Idle; }
QWidget *pill() { return session().pill; }

void start() {
    auto &current = session();
    switch (current.state) {
    case State::Recording:
        current.finish();
        break;
    case State::Transcribing:
        if (Modes::host().status)
            Modes::host().status(UiText::tr("Still transcribing the last dictation…"));
        break;
    case State::Failed:
        current.reset();
        current.begin();
        break;
    case State::Idle:
        current.begin();
        break;
    }
}

bool receive(const QJsonObject &message) {
    auto &current = session();
    const auto type = message["type"].toString();
    if (type == "dictate_engines") {
        if (current.engineStatus)
            current.engineStatus->setText(engineSummary(message));
        return true;
    }
    const bool stale = current.state != State::Transcribing || message["id"].toInt() != current.request;
    if (type == "dictate_text") {
        if (stale)
            return true;
        const auto text = message["text"].toString().trimmed();
        if (text.isEmpty())
            current.fail(UiText::tr("No speech was recognized."));
        else
            current.deliver(text);
        return true;
    }
    if (type == "dictate_error") {
        if (!stale) {
            QFile::remove(current.path);
            current.fail(message["text"].toString());
        }
        return true;
    }
    return false;
}

void attachButton(QBoxLayout *layout, int index) {
    auto *button = new MicButton;
    layout->insertWidget(index, button);
    buttons.append(button);
    QObject::connect(button, &QPushButton::clicked, button, [] { start(); });
    // Follow the saved setting each time the translator or popup appears or is reactivated.
    struct Visibility : QObject {
        QPointer<QWidget> target;
        bool eventFilter(QObject *watched, QEvent *event) override {
            if (target && (event->type() == QEvent::Show ||
                           event->type() == QEvent::WindowActivate)) {
                // Only ask the window that owns this button: the host may belong to another
                // translator window that no longer exists (as in tests).
                const auto &host = Modes::host();
                bool owned = false;
                for (auto *widget = target->parentWidget(); widget && !owned;
                     widget = widget->parentWidget())
                    owned = widget == host.window;
                if (owned && host.config)
                    target->setVisible(Modes::enabled(host.config(), "dictate"));
            }
            return QObject::eventFilter(watched, event);
        }
    };
    QTimer::singleShot(0, button, [button] {
        auto *filter = new Visibility;
        filter->setParent(button);
        filter->target = button;
        button->window()->installEventFilter(filter);
    });
}

void addSettings(const Modes::SettingsPage &page, const QJsonObject &options) {
    auto *engine = new GlassComboBox;
    engine->setObjectName("dictateEngine");
    engine->addItem(UiText::tr("Automatic"), "auto");
    engine->addItem("Voxtype", "voxtype");
    engine->addItem("whisper.cpp", "whisper-cpp");
    engine->addItem(UiText::tr("Custom command"), "custom");
    engine->setCurrentIndex(std::max(0, engine->findData(options["engine"].toString("auto"))));
    page.addField(UiText::tr("Speech-to-text engine"), engine);

    auto *model = new QWidget;
    auto *modelLayout = new QHBoxLayout(model);
    modelLayout->setContentsMargins(0, 0, 0, 0);
    auto *modelPath = new QLineEdit(options["model_path"].toString());
    modelPath->setObjectName("dictateModel");
    modelPath->setPlaceholderText(UiText::tr("Found automatically"));
    auto *browse = new GlassButton(UiText::tr("Choose…"));
    modelLayout->addWidget(modelPath, 1);
    modelLayout->addWidget(browse);
    page.addField(UiText::tr("whisper.cpp model"), model);
    QObject::connect(browse, &QPushButton::clicked, model, [model, modelPath] {
        const auto start = modelPath->text().isEmpty()
                               ? QDir::home().filePath(".local/share/voxtype/models")
                               : QFileInfo(modelPath->text()).absolutePath();
        const auto file = QFileDialog::getOpenFileName(
            model, UiText::tr("Choose a whisper.cpp model"), start,
            UiText::tr("ggml models (*.bin);;All files (*)"));
        if (!file.isEmpty())
            modelPath->setText(file);
    });

    auto *command = new QLineEdit(joinCommand([&] {
        QStringList argv;
        for (const auto &value : options["custom_command"].toArray())
            argv << value.toString();
        return argv;
    }()));
    command->setObjectName("dictateCommand");
    command->setPlaceholderText("my-stt --input {wav} --language {language}");
    page.addField(UiText::tr("Custom command"), command);

    auto *language = new QLineEdit(options["language"].toString("auto"));
    language->setObjectName("dictateLanguage");
    language->setPlaceholderText("auto");
    language->setToolTip(UiText::tr("auto, or a language code such as en, de or ja"));
    page.addField(UiText::tr("Spoken language"), language);

    auto *translate = new QCheckBox(UiText::tr("Translate after dictation"));
    translate->setObjectName("dictateAutoTranslate");
    translate->setChecked(options["auto_translate"].toBool(true));
    page.addWidget(translate);
    auto *silence = new QCheckBox(UiText::tr("Stop listening after a pause"));
    silence->setObjectName("dictateStopOnSilence");
    silence->setChecked(options["stop_on_silence"].toBool(true));
    page.addWidget(silence);
    page.addWidget(page.help(
        UiText::tr("The custom command is run without a shell: {wav} is replaced by a 16 kHz "
                   "mono WAV file and {language} by the spoken language. It prints the text.")));

    auto *check = new GlassButton(UiText::tr("Check engines"));
    check->setObjectName("dictateCheck");
    page.addWidget(check);
    auto *status = page.help(UiText::tr("Checks the saved settings for installed engines."));
    status->setObjectName("dictateEngineStatus");
    status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    page.addWidget(status);
    session().engineStatus = status;
    QObject::connect(check, &QPushButton::clicked, status, [status] {
        status->setText(UiText::tr("Looking for speech-to-text engines…"));
        if (Modes::host().send)
            Modes::host().send({{"type", "dictate_engines"}});
    });

    auto update = [=] {
        const auto id = engine->currentData().toString();
        page.setRowVisible(model, id == "auto" || id == "whisper-cpp");
        page.setRowVisible(command, id == "auto" || id == "custom");
    };
    QObject::connect(engine, &QComboBox::currentIndexChanged, model, update);
    update();

    page.collectors->append([=](QJsonObject &candidate) {
        auto modes = candidate["modes"].toObject();
        auto mode = modes["dictate"].toObject();
        mode["engine"] = engine->currentData().toString();
        mode["model_path"] = modelPath->text().trimmed();
        QJsonArray argv;
        for (const auto &argument : splitCommand(command->text().trimmed()))
            argv.append(argument);
        mode["custom_command"] = argv;
        const auto spoken = language->text().trimmed();
        mode["language"] = spoken.isEmpty() ? QString("auto") : spoken;
        mode["auto_translate"] = translate->isChecked();
        mode["stop_on_silence"] = silence->isChecked();
        modes["dictate"] = mode;
        candidate["modes"] = modes;
    });
}

} // namespace Dictation
