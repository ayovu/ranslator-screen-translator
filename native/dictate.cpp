// Dictation: speech-to-text input for the translator.
//
// The microphone is read as raw 16 kHz mono 16-bit PCM, either from a recorder process
// (pw-record, parecord or arecord; on the host when running in Flatpak) or, when built with
// RANSLATOR_QT_MULTIMEDIA, from QAudioSource. The same stream feeds the level meter and the
// silence detector, and is saved as a WAV for `src/modes/dictate.rs` to transcribe.
//
// Every step is shown: the microphone buttons say whether speech to text is set up, the pill
// says "Listening… speak now" with how the recording ends, which engine transcribes, and where
// the text went. See docs/design/dictation.md.
#include "dictate.hpp"
#include "activation.hpp"
#include "design.hpp"
#include "desktop.hpp"
#include "file_chooser.hpp"
#include "i18n.hpp"
#include "language_picker.hpp"
#include "modes.hpp"
#include "placement.hpp"

#include <QAccessible>
#include <QtWidgets>
#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

#ifdef HAVE_QT_MULTIMEDIA
#include <QAudioFormat>
#include <QAudioSource>
#include <QMediaDevices>
#endif

namespace Dictation {
namespace {

constexpr int sampleRate = 16000;
constexpr int bytesPerSecond = sampleRate * 2;
// Test microphone listens this long.
constexpr int testSeconds = 3;
const QColor recordingColor("#ff453a");
const QColor doneColor("#30b158");
const QColor setupColor("#ff9f0a");

QStringList recorderOverride;
// -1: ask the platform; 0/1: tests pretend toplevel windows cannot / can be placed.
int toplevelPlacement = -1;
bool canPlaceToplevels() {
    if (toplevelPlacement >= 0)
        return toplevelPlacement == 1;
    return !QGuiApplication::platformName().startsWith("wayland");
}

QJsonObject options() {
    const auto &host = Modes::host();
    if (!host.config)
        return {};
    return host.config()["modes"].toObject()["dictate"].toObject();
}
// The pause after speech that ends a recording, and the longest recording, as saved.
qreal silenceSeconds(const QJsonObject &config) {
    return std::clamp(config["silence_seconds"].toDouble(1.5), 0.8, 5.0);
}
int maximumSeconds(const QJsonObject &config) {
    return std::clamp(config["max_seconds"].toInt(120), 10, 600);
}
// Where a dictation started outside a Ranslator window goes (`modes.dictate.after`).
QString afterOption(const QJsonObject &config) {
    const auto value = config["after"].toString("translator");
    return QStringList{"translator", "popup", "copy_transcript", "copy_translation"}.contains(value)
               ? value
               : QString("translator");
}
QString secondsText(qreal value) { return QLocale().toString(value, 'g', 2); }
// A language tag the controller accepts: lower-case primary subtag, optional subtags.
bool plausibleLanguage(const QString &code) {
    static const QRegularExpression tag("^[a-z]{2,3}([-_][A-Za-z0-9]{2,8})*$");
    return tag.match(code).hasMatch();
}
// The spoken language sent with a recording: "auto", the translator's source language
// ("source") or the chosen code.
QString spokenLanguage() {
    auto language = options()["language"].toString("auto");
    if (language == "source") {
        const auto &host = Modes::host();
        language = host.sourceLanguage ? host.sourceLanguage() : QString("auto");
    }
    return plausibleLanguage(language) ? language : QString("auto");
}
// The engine that transcribes, for "Transcribing with %1…".
QString engineName(const QString &id) {
    if (id == "voxtype")
        return "Voxtype";
    if (id == "whisper-cpp")
        return "whisper.cpp";
    if (id == "custom")
        return UiText::tr("your custom command");
    return {};
}
QString pasteKeys() { return QKeySequence(QKeySequence::Paste).toString(QKeySequence::NativeText); }
// A dictated or translated text, shortened for one or two lines of the pill.
QString excerpt(const QString &text) {
    const auto simple = text.simplified();
    return UiText::tr("“%1”").arg(simple.size() > 90 ? simple.left(88) + "…" : simple);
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
// A level on the meter's 0..1 scale: -58 dBFS and below is empty, -8 dBFS is full.
qreal meterLevel(qreal level) { return (20 * std::log10(std::max<qreal>(level, 1e-5)) + 58) / 50; }

// Tells speech from the room and finds the pause after it, from the levels of short windows.
struct SpeechLevel {
    // The quietest level is the room; the loudest is the speaker.
    qreal floor = 1, smoothed = 0, peak = 0;
    bool heard = false;
    qint64 quietSince = -1;

    // `now`: how much has been recorded, in milliseconds.
    void measure(qreal level, qint64 now) {
        // Speech is anything well above the room, and a pause is a return to near the room.
        floor = std::min(floor * 1.01 + 1e-5, std::max<qreal>(level, 1e-4));
        smoothed = smoothed * .6 + level * .4;
        peak = std::max(peak, smoothed);
        heard = heard || peak > std::max<qreal>(floor * 4, .012);
        if (smoothed > std::max({peak * .15, floor * 2.5, .006}))
            quietSince = -1;
        else if (quietSince < 0)
            quietSince = now;
    }
    bool paused(qint64 now, int silenceMs) const {
        return heard && quietSince >= 0 && now - quietSince >= silenceMs;
    }
};

QString noRecorderMessage() {
    return UiText::tr("No microphone recorder was found. Install PipeWire's pw-record "
                      "(pipewire), parecord (pulseaudio-utils) or arecord (alsa-utils).");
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
            return noRecorderMessage();
        process = new QProcess(this);
        process->setProgram(argv.takeFirst());
        process->setArguments(argv);
        // The recorder is a host program; the bundle's libraries would replace its own.
        process->setProcessEnvironment(Desktop::hostEnvironment());
        process->setProcessChannelMode(QProcess::SeparateChannels);
        connect(process, &QProcess::readyReadStandardOutput, this, [this] {
            const auto bytes = process->readAllStandardOutput();
            if (data)
                data(bytes.constData(), bytes.size());
        });
        connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            // The program and the system's reason go to the details, not the headline.
            if (error == QProcess::FailedToStart && failed)
                failed(noRecorderMessage(),
                       QString("%1: %2").arg(process->program(), process->errorString()));
        });
        connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) {
            if (!stopping && failed) {
                const auto detail = QString::fromLocal8Bit(process->readAllStandardError())
                                        .trimmed()
                                        .section('\n', -1);
                qWarning("Ranslator: the microphone recorder %s stopped with code %d: %s",
                         qPrintable(process->program()), code, qPrintable(detail));
                failed(recorderFailure(detail, code),
                       detail.isEmpty() ? UiText::tr("Exit code %1").arg(code) : detail);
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
    // Why the microphone cannot be recorded, or empty when a recorder is available. Nothing
    // is started to find out.
    static QString problem() {
        if (!recorderOverride.isEmpty() || QFile::exists("/.flatpak-info"))
            return {};
#ifdef HAVE_QT_MULTIMEDIA
        if (!QMediaDevices::defaultAudioInput().isNull())
            return {};
#endif
        return recorderCommand().isEmpty() ? noRecorderMessage() : QString();
    }
    // The recorder that would be used, for Settings.
    static QString program() {
        if (!recorderOverride.isEmpty())
            return QFileInfo(recorderOverride.first()).fileName();
#ifdef HAVE_QT_MULTIMEDIA
        if (!QMediaDevices::defaultAudioInput().isNull())
            return QMediaDevices::defaultAudioInput().description();
#endif
        const auto argv = recorderCommand();
        if (argv.isEmpty())
            return {};
        return argv.first() == "flatpak-spawn" ? argv.value(2) : argv.first();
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

// ----- Readiness -------------------------------------------------------------------------

// What the last `dictate_engines` reply said about the saved settings. Until a reply arrives
// nothing is assumed: dictation records, and a missing engine is reported after it.
struct Readiness {
    bool known = false, ready = false, pending = false;
    // The engine in use ("voxtype", "whisper-cpp", "custom") when ready.
    QString active;
    // Why no engine is ready, in one sentence.
    QString problem;
    // The options the reply describes, and when it arrived.
    QJsonObject checked;
    QElapsedTimer age;
};

// One sentence on why no engine is ready, from a `dictate_engines` reply.
QString engineProblem(const QJsonObject &message, const QString &engine) {
    QJsonObject whisper;
    for (const auto &value : message["engines"].toArray())
        if (value.toObject()["id"].toString() == "whisper-cpp")
            whisper = value.toObject();
    const bool whisperProgram = !whisper["detail"].toString().isEmpty();
    if (engine == "voxtype")
        return UiText::tr("Voxtype was not found. Install it, or choose another engine in "
                          "settings.");
    if (engine == "whisper-cpp")
        return whisperProgram
                   ? UiText::tr("whisper.cpp has no model yet. Choose a ggml model file in "
                                "settings.")
                   : UiText::tr("whisper-cli (whisper.cpp) was not found. Install it, or choose "
                                "another engine in settings.");
    if (engine == "custom")
        return UiText::tr("The custom command is not set. Enter it in settings.");
    return UiText::tr("No speech-to-text engine was found. Install Voxtype, or whisper.cpp with "
                      "a ggml model, or set a custom command.");
}

// The settings status: whether dictation is ready, then one line per engine and the recorder.
QString engineSummary(const QJsonObject &message, const QString &engine) {
    QStringList lines;
    const auto active = message["active"].toString();
    if (!active.isEmpty())
        lines << UiText::tr("Ready: dictation uses %1.").arg(engineName(active));
    else
        lines << UiText::tr("Not ready: %1").arg(engineProblem(message, engine));
    for (const auto &value : message["engines"].toArray()) {
        const auto entry = value.toObject();
        const auto id = entry["id"].toString();
        const bool available = entry["available"].toBool();
        const auto detail = entry["detail"].toString();
        QString line;
        if (id == "voxtype")
            line = available ? UiText::tr("Voxtype found: %1").arg(detail)
                             : UiText::tr("Voxtype not found");
        else if (id == "whisper-cpp")
            line = available ? UiText::tr("whisper-cli found, model %1")
                                   .arg(QFileInfo(entry["model"].toString()).fileName())
                   : !detail.isEmpty()
                       ? UiText::tr("whisper-cli found, but no ggml model: choose one below")
                       : UiText::tr("whisper-cli (whisper.cpp) not found");
        else if (id == "custom")
            line =
                available ? UiText::tr("Custom command set") : UiText::tr("Custom command not set");
        else
            continue;
        lines << (available ? "✓ " : "✗ ") + line;
    }
    const auto recorder = Recorder::problem();
    lines << (recorder.isEmpty()
                  ? "✓ " + UiText::tr("Microphone recorder: %1").arg(Recorder::program())
                  : "✗ " + recorder);
    if (active.isEmpty())
        lines << UiText::tr("Install Voxtype, or whisper.cpp (on Arch: whisper-cpp) and a ggml "
                            "model, then press Check again.");
    return lines.join('\n');
}

// ----- Interface -------------------------------------------------------------------------

// Mirrors the quiet toolbar icons; draws a microphone, red while recording, with an amber
// badge while speech to text needs setup.
class MicButton : public GlassButton {
  protected:
    void paintEvent(QPaintEvent *event) override {
        GlassButton::paintEvent(event);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto state = property("dictation").toString();
        const bool recording = state == "recording", transcribing = state == "transcribing";
        const auto &theme = Design::theme();
        QColor color = recording      ? recordingColor
                       : transcribing ? theme.accent
                       : underMouse() ? theme.ink()
                                      : theme.secondary();
        if (!isEnabled())
            p.setOpacity(.35);
        const qreal size = std::min<qreal>(17, height() * .62);
        const QRectF rect((width() - size) / 2, (height() - size) / 2, size, size);
        if (recording || transcribing) {
            QColor halo = color;
            halo.setAlpha(46);
            p.setPen(Qt::NoPen);
            p.setBrush(halo);
            p.drawEllipse(rect.center(), size * .82, size * .82);
        }
        drawMicrophone(p, rect, color);
        if (state == "setup") {
            p.setPen(QPen(theme.dark ? QColor("#2a2a2e") : QColor("#fbfbfd"), 1.5));
            p.setBrush(setupColor);
            p.drawEllipse(QPointF(rect.right() - 1, rect.top() + 2), 4, 4);
        }
    }

  public:
    MicButton() {
        setProperty("quiet", true);
        setFixedSize(30, 30);
        setCursor(Qt::PointingHandCursor);
        setObjectName("dictateButton");
        setAccessibleName(UiText::tr("Dictate"));
        setAttribute(Qt::WA_Hover);
        describe("idle", {});
    }
    // `state`: idle, recording, transcribing or setup (with `problem`).
    void describe(const QString &state, const QString &problem) {
        setProperty("dictation", state);
        setAccessibleName(state == "recording"      ? UiText::tr("Stop dictation")
                          : state == "transcribing" ? UiText::tr("Transcribing…")
                          : state == "setup"        ? UiText::tr("Dictation needs setup")
                                                    : UiText::tr("Dictate"));
        QString tip;
        if (state == "recording")
            tip = UiText::tr("Listening. Press to stop and transcribe now.");
        else if (state == "transcribing")
            tip = UiText::tr("Transcribing your speech…");
        else if (state == "setup")
            tip = UiText::tr("Dictation needs setup: %1 Press to set it up.").arg(problem);
        else {
            tip = UiText::tr("Dictate: speak, then pause or press again. Your speech is "
                             "transcribed on this computer, then translated.");
            if (const auto keys = Modes::shortcut("dictate"); !keys.isEmpty())
                tip += "\n" + UiText::tr("Shortcut: %1").arg(keys);
        }
        setToolTip(tip);
        setAccessibleDescription(tip);
        update();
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
        // A narrow meter (in a small window) shows only the most recent levels that fit.
        const qreal gap = 3;
        const int count = std::clamp(int((width() + gap) / (2.5 + gap)), 1, int(levels.size()));
        const qreal bar = (width() - gap * (count - 1)) / count;
        QColor color = active ? Design::theme().accent : Design::theme().secondary();
        for (int i = 0; i < count; ++i) {
            const qreal level = levels[levels.size() - count + i];
            const qreal h = std::max<qreal>(bar, level * height());
            color.setAlphaF(active ? .45 + .55 * level : .4);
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
    void clear() {
        levels.fill(0);
        update();
    }
    void sweep(qreal phase) {
        for (int i = 0; i < levels.size(); ++i)
            levels[i] = .18 + .22 * (1 + std::sin(phase - i * .45)) / 2;
        update();
    }
};

// A pulsing recording dot; a check mark when done.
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
        p.drawEllipse(center, check ? 8 : 6, check ? 8 : 6);
        if (check) {
            p.setPen(QPen(Qt::white, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath mark;
            mark.moveTo(center + QPointF(-3.6, 0.2));
            mark.lineTo(center + QPointF(-1, 2.8));
            mark.lineTo(center + QPointF(3.8, -2.6));
            p.setBrush(Qt::NoBrush);
            p.drawPath(mark);
        }
    }

  public:
    QColor color = recordingColor;
    qreal pulse = 0;
    bool check = false;
    Dot() { setFixedSize(26, 26); }
};

// Shows listening, transcription, the result and failures. It is docked inside the Ranslator
// window that owns the dictation (translator or quick popup), over the bottom of the text
// being dictated into: a child widget is placed the same way on every platform, while Wayland
// ignores move() for toplevel windows. Without such a window it floats at the bottom of the
// screen: a layer-shell surface on Plasma Wayland, an ordinary tool window elsewhere.
class Pill : public GlassWindow {
  protected:
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape && cancel)
            cancel();
        else
            GlassWindow::keyPressEvent(event);
    }
    void leaveEvent(QEvent *event) override {
        GlassWindow::leaveEvent(event);
        if (left)
            left();
    }
    void paintEvent(QPaintEvent *event) override {
        if (isWindow()) {
            GlassWindow::paintEvent(event);
            return;
        }
        // Docked: an opaque raised sheet, like the history panel. The window material would
        // clear the pixels underneath and punch a hole through the translucent window.
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        const qreal inset = Design::windowInset;
        const QRectF body = QRectF(rect()).adjusted(inset, inset, -inset, -inset);
        const qreal radius = std::min<qreal>(Design::windowRadius, body.height() / 2);
        p.setPen(Qt::NoPen);
        for (int i = 12; i > 0; --i) {
            p.setBrush(QColor(0, 0, 0, t.dark ? 8 : 5));
            p.drawRoundedRect(body.adjusted(-i, -i * .6, i, i).translated(0, 3), radius + i,
                              radius + i);
        }
        p.setBrush(t.dark ? QColor("#2a2a2e") : QColor("#fbfbfd"));
        p.setPen(QPen(t.highContrast ? t.ink()
                      : t.dark       ? QColor(255, 255, 255, 30)
                                     : QColor(0, 0, 0, 26),
                      1));
        p.drawRoundedRect(body.adjusted(.5, .5, -.5, -.5), radius, radius);
    }

  public:
    enum class Look { Listening, Transcribing, Translating, Done, Failed, Setup };
    Look look = Look::Listening;
    Dot *dot;
    QLabel *title, *hint, *elapsed;
    LevelMeter *meter;
    QWidget *actions;
    QVBoxLayout *actionRows = nullptr;
    QHBoxLayout *actionRow1 = nullptr, *actionRow2 = nullptr;
    QPushButton *stopButton, *cancelButton, *retryButton, *settingsButton;
    std::function<void()> stop, cancel, retry, settings, left;
    // A layer-shell surface (floating on Plasma Wayland).
    bool layered = false;

    explicit Pill(QWidget *owner) : GlassWindow(owner) {
        setObjectName("dictationPill");
        setAttribute(Qt::WA_ShowWithoutActivating);
        setWindowTitle(UiText::tr("Dictation"));
        setAccessibleName(UiText::tr("Dictation"));
        // Around the rounded body: the 20 px shadow canvas plus the body's own padding.
        const int inset = int(Design::windowInset);
        auto *layout = new QHBoxLayout(this);
        layout->setContentsMargins(inset + 14, inset + 11, inset + 14, inset + 11);
        layout->setSizeConstraint(QLayout::SetFixedSize);
        layout->setSpacing(10);
        dot = new Dot;
        layout->addWidget(dot, 0, Qt::AlignTop);
        auto *column = new QVBoxLayout;
        column->setSpacing(1);
        auto *top = new QHBoxLayout;
        top->setSpacing(8);
        title = new QLabel;
        title->setObjectName("dictationTitle");
        title->setWordWrap(true);
        QFont font = title->font();
        font.setWeight(QFont::DemiBold);
        title->setFont(font);
        top->addWidget(title, 1);
        meter = new LevelMeter;
        top->addWidget(meter, 0, Qt::AlignVCenter);
        elapsed = new QLabel("0:00");
        elapsed->setObjectName("dictationElapsed");
        elapsed->setProperty("muted", true);
        elapsed->setAccessibleName(UiText::tr("Recording time"));
        elapsed->setFixedWidth(elapsed->fontMetrics().horizontalAdvance("00:00") + 2);
        elapsed->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        top->addWidget(elapsed);
        column->addLayout(top);
        hint = new QLabel;
        hint->setObjectName("muted");
        hint->setWordWrap(true);
        column->addWidget(hint);
        actions = new QWidget;
        actions->setObjectName("dictationActions");
        actionRows = new QVBoxLayout(actions);
        actionRows->setContentsMargins(0, 8, 0, 0);
        actionRows->setSpacing(0);
        actionRow1 = new QHBoxLayout;
        actionRow1->setContentsMargins(0, 0, 0, 0);
        actionRow1->setSpacing(6);
        actionRow2 = new QHBoxLayout;
        actionRow2->setContentsMargins(0, 0, 0, 0);
        actionRow2->setSpacing(6);
        actionRows->addLayout(actionRow1);
        actionRows->addLayout(actionRow2);
        stopButton = new GlassButton(UiText::tr("Stop"));
        stopButton->setObjectName("primary");
        stopButton->setAccessibleName(UiText::tr("Stop and transcribe"));
        stopButton->setToolTip(UiText::tr("Stop listening and transcribe what you said"));
        retryButton = new GlassButton(UiText::tr("Try again"));
        retryButton->setObjectName("dictationRetry");
        settingsButton = new GlassButton(UiText::tr("Open settings"));
        settingsButton->setObjectName("dictationSettings");
        settingsButton->setAccessibleName(UiText::tr("Open dictation settings"));
        cancelButton = new GlassButton(UiText::tr("Cancel"));
        cancelButton->setObjectName("dictationCancel");
        for (auto *button : {stopButton, retryButton, settingsButton, cancelButton}) {
            button->setFixedHeight(30);
            actionRow1->addWidget(button);
        }
        actionRow1->addStretch();
        column->addWidget(actions);
        layout->addLayout(column, 1);
        // A click must not move focus out of the text being dictated into; Tab still reaches
        // the buttons.
        for (auto *button : findChildren<QPushButton *>()) {
            button->setFocusPolicy(Qt::TabFocus);
            button->setCursor(Qt::PointingHandCursor);
        }
        const auto call = [](std::function<void()> *action) {
            return [action] {
                if (*action)
                    (*action)();
            };
        };
        connect(stopButton, &QPushButton::clicked, this, call(&stop));
        connect(cancelButton, &QPushButton::clicked, this, call(&cancel));
        connect(retryButton, &QPushButton::clicked, this, call(&retry));
        connect(settingsButton, &QPushButton::clicked, this, call(&settings));
    }
    // Which buttons the current look offers, and what they say.
    void showActions(bool stopping, bool retrying, bool setup, const QString &dismiss) {
        stopButton->setVisible(stopping);
        retryButton->setVisible(retrying);
        retryButton->setEnabled(true);
        retryButton->setText(setup ? UiText::tr("Check again") : UiText::tr("Try again"));
        retryButton->setAccessibleName(retryButton->text());
        settingsButton->setVisible(retrying && bool(Modes::host().openSettings));
        settingsButton->setText(setup ? UiText::tr("Set up dictation")
                                      : UiText::tr("Open settings"));
        cancelButton->setVisible(!dismiss.isEmpty());
        cancelButton->setText(dismiss);
        cancelButton->setAccessibleName(look == Look::Failed || look == Look::Setup
                                            ? UiText::tr("Close")
                                            : UiText::tr("Cancel dictation"));
        cancelButton->setToolTip(look == Look::Failed || look == Look::Setup
                                     ? QString()
                                     : UiText::tr("Stop without using what you said"));
        actions->setVisible(stopping || retrying || !dismiss.isEmpty());
    }
    void arrangeActions(int column) {
        if (!actions->isVisibleTo(this))
            return;
        QList<QPushButton *> row1, row2;
        int used = 0;
        const int gap = actionRow1->spacing();
        for (auto *button : {stopButton, retryButton, settingsButton, cancelButton}) {
            if (!button->isVisibleTo(actions))
                continue;
            button->ensurePolished();
            const int wide = button->sizeHint().width();
            if (!row1.isEmpty() && used + gap + wide > column)
                row2 << button;
            else {
                used += (row1.isEmpty() ? 0 : gap) + wide;
                row1 << button;
            }
        }
        const auto clear = [](QHBoxLayout *row) {
            while (auto *item = row->takeAt(0))
                delete item;
        };
        clear(actionRow1);
        clear(actionRow2);
        for (auto *button : row1)
            actionRow1->addWidget(button);
        actionRow1->addStretch();
        for (auto *button : row2)
            actionRow2->addWidget(button);
        if (!row2.isEmpty())
            actionRow2->addStretch();
        actionRows->setSpacing(row2.isEmpty() ? 0 : 6);
    }
    void announce(const QString &headline, const QString &detail = {}) {
        const auto spoken = detail.isEmpty() ? headline : headline + " " + detail;
        title->setAccessibleName(spoken);
        setAccessibleDescription(spoken);
        QAccessibleEvent event(title, QAccessible::Alert);
        QAccessible::updateAccessibility(&event);
    }
    void setHint(const QString &text, const QString &detail = {}) {
        hint->setText(text);
        hint->setToolTip(detail);
        hint->setVisible(!text.isEmpty());
    }
    // `escape`: Esc reaches Ranslator, because one of its windows is active. Started from a
    // global shortcut in another app, Esc belongs to that app and only Cancel cancels.
    void listening(bool stopOnSilence, qreal silence, bool escape) {
        look = Look::Listening;
        title->setText(UiText::tr("Listening… speak now"));
        const auto pause = secondsText(silence);
        if (stopOnSilence)
            setHint(
                escape ? UiText::tr("Stops after %1 s of silence · Stop to finish now · Esc "
                                    "to cancel")
                             .arg(pause)
                       : UiText::tr("Stops after %1 s of silence · Stop to finish now").arg(pause));
        else
            setHint(escape ? UiText::tr("Press Stop when you finish · Esc to cancel")
                           : UiText::tr("Press Stop when you finish"));
        dot->color = recordingColor;
        dot->check = false;
        meter->active = true;
        meter->clear();
        showActions(true, false, false, UiText::tr("Cancel"));
        stopButton->setEnabled(true);
        place();
        announce(title->text());
    }
    void transcribing(const QString &engine, bool escape) {
        look = Look::Transcribing;
        title->setText(engine.isEmpty() ? UiText::tr("Transcribing…")
                                        : UiText::tr("Transcribing with %1…").arg(engine));
        setHint(escape ? UiText::tr("Your speech stays on this computer · Esc to cancel")
                       : UiText::tr("Your speech stays on this computer"));
        dot->color = Design::theme().accent;
        dot->check = false;
        meter->active = false;
        showActions(false, false, false, UiText::tr("Cancel"));
        place();
        announce(title->text());
    }
    void translating(const QString &transcript) {
        look = Look::Translating;
        title->setText(UiText::tr("Translating…"));
        setHint(excerpt(transcript));
        dot->color = Design::theme().accent;
        meter->active = false;
        showActions(false, false, false, UiText::tr("Cancel"));
        place();
        announce(title->text());
    }
    // Where the text went; `text` is shown under it when it is not visible elsewhere.
    void done(const QString &message, const QString &text) {
        look = Look::Done;
        title->setText(message);
        setHint(text);
        dot->color = doneColor;
        dot->check = true;
        dot->pulse = 0;
        dot->update();
        showActions(false, false, false, {});
        place();
        announce(message, text);
    }
    // `message` is a sentence for people; `detail` is the engine's or recorder's own words,
    // which help with support but are never the headline.
    void failed(const QString &message, const QString &detail) {
        look = Look::Failed;
        title->setText(UiText::tr("Dictation failed"));
        setHint(message, detail);
        dot->color = Design::errorColor();
        dot->check = false;
        dot->pulse = 0;
        dot->update();
        showActions(false, true, false, UiText::tr("Close"));
        place();
        announce(title->text(), message);
    }
    // Speech to text cannot work yet: no engine or no recorder. Nothing was recorded.
    void setup(const QString &problem) {
        look = Look::Setup;
        title->setText(UiText::tr("Dictation needs setup"));
        setHint(problem);
        dot->color = setupColor;
        dot->check = false;
        dot->pulse = 0;
        dot->update();
        showActions(false, true, true, UiText::tr("Close"));
        place();
        announce(title->text(), problem);
    }
    // Shows the parts of the current look in at most `maximum` pixels: the text wraps, and a
    // narrow pill gets a shorter level meter.
    void fit(int maximum) {
        const auto margins = layout()->contentsMargins();
        const int chrome = margins.left() + margins.right() + dot->width() + layout()->spacing();
        const int preferred = look == Look::Failed || look == Look::Setup ? 400 : 380;
        const int column = std::clamp(std::min(maximum, preferred + chrome) - chrome, 170, 440);
        const bool level =
            look == Look::Listening || look == Look::Transcribing || look == Look::Translating;
        meter->setVisible(level);
        meter->setFixedWidth(column >= 320 ? 112 : 56);
        elapsed->setVisible(look == Look::Listening);
        int titleWidth = column;
        if (meter->isVisibleTo(this))
            titleWidth -= meter->width() + 8;
        if (elapsed->isVisibleTo(this))
            titleWidth -= elapsed->width() + 8;
        title->setFixedWidth(std::max(80, titleWidth));
        hint->setFixedWidth(column);
        arrangeActions(column);
        // Measures and resizes once, without a relayout of the window the pill is docked in
        // for every nested layout: activation resizes this SetFixedSize pill, which relayouts
        // that window, and that relayout would place the pill again.
        invalidateItems(layout());
        layout()->activate();
    }
    static void invalidateItems(QLayoutItem *item) {
        item->invalidate();
        if (auto *nested = item->layout())
            for (int i = 0; auto *child = nested->itemAt(i); ++i)
                invalidateItems(child);
    }
    // The rectangle the docked pill is centred under: the source text (translator) or the
    // window (quick popup).
    static QRect anchorIn(QWidget *owner) {
        if (auto *surface = owner->findChild<QWidget *>("sourceEditorSurface");
            surface && surface->isVisible())
            return QRect(surface->mapTo(owner, QPoint()), surface->size());
        if (auto *source = owner->findChild<QPlainTextEdit *>("sourceText");
            source && source->isVisible())
            return QRect(source->mapTo(owner, QPoint()), source->size());
        const int inset = int(Design::windowInset);
        return owner->rect().adjusted(inset, inset, -inset, -inset);
    }
    // Where the docked pill was last placed: its window's size and the anchor.
    QSize placedOwner;
    QRect placedAnchor;
    // Places the docked pill again only when its window was resized or the anchor moved, so a
    // relayout of the window cannot loop through the pill.
    void follow() {
        auto *owner = parentWidget();
        if (isWindow() || !owner ||
            (owner->size() == placedOwner && anchorIn(owner) == placedAnchor))
            return;
        place();
    }
    // Docked: centred over the bottom of the source text (translator) or of the window
    // (quick popup). Floating (no window to dock in): bottom centre of the screen.
    void place() {
        const int inset = int(Design::windowInset);
        if (isWindow()) {
            placedOwner = {};
            auto *screen = QGuiApplication::screenAt(QCursor::pos());
            if (!screen)
                screen = QGuiApplication::primaryScreen();
            if (!screen)
                return;
            const auto area = screen->availableGeometry();
            fit(std::min(area.width(), 640));
            const QPoint topLeft(area.center().x() - width() / 2, area.bottom() - height() - 40);
            if (layered && isVisible())
                Placement::showAt(this, screen, topLeft);
            else
                move(topLeft);
            placedScreen = screen;
            placedAt = topLeft;
            return;
        }
        auto *owner = parentWidget();
        if (!owner)
            return;
        const QRect anchor = anchorIn(owner);
        placedOwner = owner->size();
        placedAnchor = anchor;
        // The body keeps 8 px from the anchor's sides; the shadow canvas may overlap them.
        fit(std::max(260, anchor.width() - 16 + 2 * inset));
        const int x = anchor.center().x() + 1 - width() / 2;
        const int y = anchor.bottom() + 1 - 10 - (height() - inset);
        move(std::clamp(x, 0, std::max(0, owner->width() - width())),
             std::clamp(y, 0, std::max(0, owner->height() - height())));
        raise();
    }
    QPointer<QScreen> placedScreen;
    QPoint placedAt;
    // Shows the pill where place() put it.
    void reveal() {
        if (layered && isWindow() && placedScreen)
            Placement::showAt(this, placedScreen, placedAt);
        else
            show();
        raise();
    }
    // Moves the pill into `owner` as a child, or out as a floating tool window (owner null).
    void dock(QWidget *owner, QWidget *fallbackParent) {
        const bool floating = !owner;
        if (floating && (!isWindow() || parentWidget() != fallbackParent)) {
            hide();
            setParent(fallbackParent,
                      Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
            // Plasma Wayland ignores positions of ordinary windows and would centre the pill
            // over the user's other applications; an overlay surface can sit at the bottom.
            layered = !canPlaceToplevels() && Placement::useLayerShell(this);
        } else if (!floating && (isWindow() || parentWidget() != owner)) {
            hide();
            // The floating pill was made native for its overlay surface; a native child would
            // become a subsurface that paints an opaque box over the window.
            setAttribute(Qt::WA_NativeWindow, false);
            setProperty("layerShell", false);
            setParent(owner, Qt::Widget);
            layered = false;
        }
        setAttribute(Qt::WA_ShowWithoutActivating);
        place();
    }
};

// Holds a wrapped label at the height its text needs at the current width. A settings form in
// a scroll area laid the engine status out for its first, one-line text and left the lines it
// gained later under the rows below; this box has no height-for-width for the form to cache.
class WrappedBox : public QWidget {
    QLabel *label;

    int heightAt(int width) const { return std::max(0, label->heightForWidth(std::max(1, width))); }

  public:
    explicit WrappedBox(QLabel *label) : label(label) {
        label->setParent(this);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }
    QSize sizeHint() const override { return {label->sizeHint().width(), heightAt(width())}; }
    QSize minimumSizeHint() const override { return {0, heightAt(width())}; }

  protected:
    void resizeEvent(QResizeEvent *) override {
        label->setGeometry(rect());
        if (heightAt(width()) != height())
            updateGeometry();
    }
};

// ----- Session ---------------------------------------------------------------------------

// Ends the recording of a single word (Clip), if there is one.
std::function<void()> endClip;

enum class State { Idle, Recording, Transcribing, Translating, Failed, Setup };

struct Session : QObject {
    State state = State::Idle;
    QPointer<Pill> pill;
    std::unique_ptr<Recorder> recorder;
    QByteArray pcm;
    QElapsedTimer clock;
    QTimer tick;
    SpeechLevel speech;
    bool stopOnSilence = true, stopQueued = false, escape = false;
    int silenceMs = 1500, maxSeconds = 120;
    int request = 0, doneShown = 0;
    // A floating failure whose time ran out under the pointer; it goes once the pointer leaves.
    int lingering = -1;
    QString path, transcript;
    // Where the text goes: translator, popup, copy_transcript or copy_translation.
    QString destination = "translator";
    Readiness readiness;
    // Told after each `dictate_engines` reply (whenRecognizerChanges).
    QList<QPair<QPointer<QObject>, std::function<void()>>> watchers;
    QPointer<QLabel> engineStatus;
    // The window whose microphone button started the dictation, and the one the pill is in.
    QPointer<QWidget> origin, dockedIn;

    Session() {
        tick.setInterval(50);
        connect(&tick, &QTimer::timeout, this, [this] { animate(); });
        // The pill never takes focus (it would steal it from the text being dictated about), so
        // Esc is caught application-wide: in the translator, the quick popup or the pill.
        qApp->installEventFilter(this);
    }
    bool showsMessage() const { return state == State::Failed || state == State::Setup; }
    bool eventFilter(QObject *watched, QEvent *event) override {
        const auto type = event->type();
        if (watched == dockedIn && pill && pill->isVisible() && !pill->isWindow()) {
            // Follow the window the pill is docked in.
            if (type == QEvent::Resize || type == QEvent::LayoutRequest)
                QTimer::singleShot(0, pill, [this] {
                    if (pill)
                        pill->follow();
                });
            else if (type == QEvent::Hide)
                QTimer::singleShot(0, this, [this] {
                    if (showsMessage())
                        reset();
                    else if (state != State::Idle)
                        showPill(false);
                });
        }
        // A click on a floating failure activates it, so Esc reaches it as well as Close.
        if (type == QEvent::MouseButtonPress && showsMessage() && pill && pill->isWindow() &&
            pill->isVisible()) {
            if (auto *widget = qobject_cast<QWidget *>(watched);
                widget && widget->window() == pill && !pill->isActiveWindow())
                pill->activateWindow();
        }
        if ((type != QEvent::ShortcutOverride && type != QEvent::KeyPress) || state == State::Idle)
            return QObject::eventFilter(watched, event);
        // A failure only takes Esc in the window that shows it.
        auto *widget = qobject_cast<QWidget *>(watched);
        if (showsMessage() &&
            (!pill || !pill->isVisible() || !widget || widget->window() != pill->window()))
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
            pill->hide();
            pill->stop = [this] { finish(); };
            pill->cancel = [this] { cancel(); };
            pill->retry = [this] {
                if (state == State::Setup) {
                    pill->retryButton->setEnabled(false);
                    pill->title->setText(UiText::tr("Checking…"));
                    pill->announce(pill->title->text());
                    checkEngines(true);
                    return;
                }
                reset();
                begin();
            };
            pill->settings = [this] {
                reset();
                openSettings();
            };
            pill->left = [this] {
                if (showsMessage() && lingering == request) {
                    lingering = -1;
                    expireMessage(request, 3000);
                }
            };
        }
        return pill;
    }
    // The Ranslator window to dock the pill in: the one whose microphone was pressed, or the
    // active one when it is the translator or has a microphone (quick popup). A translator
    // left open behind the app the user works in is not one: a pill docked there would be
    // hidden, so the shortcut and the tray show it floating instead. `preferred` (the window
    // that just received the text) counts while it is visible.
    QWidget *ownerWindow(QWidget *preferred = nullptr) const {
        const auto usable = [this](QWidget *window) {
            return window && window->isVisible() && !window->isMinimized() && window != pill;
        };
        const auto hasMicrophone = [](QWidget *window) {
            for (const auto &button : std::as_const(buttons))
                if (button && button->window() == window)
                    return true;
            return false;
        };
        if (usable(origin))
            return origin;
        if (usable(preferred))
            return preferred;
        if (auto *active = QApplication::activeWindow();
            usable(active) && (active == Modes::host().window || hasMicrophone(active)))
            return active;
        return nullptr;
    }
    // Shows the pill docked in its owner. With no Ranslator window open (a global shortcut),
    // it floats at the bottom of the screen over the app the user works in. On a Wayland
    // desktop without overlay surfaces, which would centre a floating pill over other apps
    // (or map it behind them), text that goes to the translator opens the translator at once
    // and the pill docks there.
    void showPill(bool mayOpenTranslator, QWidget *preferred = nullptr) {
        ensurePill();
        auto *translator = Modes::host().window;
        auto *owner = ownerWindow(preferred);
        if (!owner) {
            pill->dock(nullptr, translator);
            if (mayOpenTranslator && translator && !canPlaceToplevels() && !pill->layered) {
                Activation::bringToFront(translator, {}, true);
                owner = translator;
            }
        }
        dockedIn = owner;
        pill->dock(owner, translator);
        pill->reveal();
    }
    // Settings, turned to the dictation options on the Modes page.
    static void openSettings() {
        const auto &host = Modes::host();
        if (!host.openSettings)
            return;
        host.openSettings();
        for (auto *top : QApplication::topLevelWidgets()) {
            auto *pages = top->findChild<QStackedWidget *>("settingsPages");
            auto *section = top->findChild<QWidget *>("modeHeading_dictate");
            if (!pages || !section || !top->isVisible())
                continue;
            for (int i = 0; i < pages->count(); ++i) {
                if (!pages->widget(i)->isAncestorOf(section))
                    continue;
                for (auto *group : top->findChildren<QButtonGroup *>())
                    if (auto *nav = group->button(i); nav && nav->property("navigation").toBool())
                        nav->click();
                if (auto *scroll = qobject_cast<QScrollArea *>(pages->widget(i)))
                    QTimer::singleShot(0, scroll, [scroll, section] {
                        scroll->verticalScrollBar()->setValue(
                            section->mapTo(scroll->widget(), QPoint()).y() - 8);
                    });
                break;
            }
        }
    }
    // Why dictation cannot start now, or empty: no recorder, or the last check found no engine.
    QString setupProblem() const {
        if (const auto problem = Recorder::problem(); !problem.isEmpty())
            return problem;
        if (readiness.known && !readiness.ready && readiness.checked == options())
            return readiness.problem;
        return {};
    }
    void setButtons() {
        const auto problem = state == State::Idle ? setupProblem() : QString();
        const QString look = state == State::Recording ? "recording"
                             : state == State::Transcribing || state == State::Translating
                                 ? "transcribing"
                             : !problem.isEmpty() ? "setup"
                                                  : "idle";
        for (const auto &button : std::as_const(buttons))
            if (button)
                button->describe(look, problem);
    }
    // Asks the controller which engine the saved settings would use. Only when the answer is
    // unknown, the settings changed or it is a minute old, unless `force`.
    void checkEngines(bool force) {
        const auto &host = Modes::host();
        if (!host.send || (readiness.pending && !force))
            return;
        const bool stale = !readiness.known || readiness.checked != options() ||
                           !readiness.age.isValid() || readiness.age.elapsed() > 60000;
        if (!force && !stale)
            return;
        readiness.pending = true;
        host.send({{"type", "dictate_engines"}});
    }
    void engines(const QJsonObject &message) {
        const auto config = options();
        readiness.known = true;
        readiness.pending = false;
        readiness.active = message["active"].toString();
        readiness.ready = !readiness.active.isEmpty();
        readiness.checked = config;
        readiness.age.start();
        const auto engine = config["engine"].toString("auto");
        readiness.problem = readiness.ready ? QString() : engineProblem(message, engine);
        if (engineStatus) {
            engineStatus->setText(engineSummary(message, engine));
            engineStatus->parentWidget()->updateGeometry();
        }
        if (state == State::Setup && pill && pill->isVisible()) {
            if (const auto problem = setupProblem(); problem.isEmpty()) {
                // Installed since: say so, and let the next press start listening.
                reset();
                if (Modes::host().status)
                    Modes::host().status(
                        UiText::tr("Speech to text is ready. Press the microphone to dictate."));
            } else
                pill->setup(problem);
        }
        setButtons();
        watchers.removeIf([](const auto &watcher) { return !watcher.first; });
        for (const auto &[owner, changed] : std::as_const(watchers))
            changed();
    }
    // Where the text of this dictation goes: into the window whose microphone was pressed,
    // the active translator, or as "After dictation" says for the shortcut and the tray.
    QString chooseDestination() const {
        auto *translator = Modes::host().window;
        if (origin)
            return origin == translator ? "translator" : "popup";
        if (translator && QApplication::activeWindow() == translator)
            return "translator";
        return afterOption(options());
    }
    void needsSetup(const QString &problem) {
        dropRecorder();
        state = State::Setup;
        tick.stop();
        setButtons();
        if (!ensurePill()->isVisible())
            showPill(false);
        pill->setup(problem);
        pill->reveal();
        if (Modes::host().status)
            Modes::host().status(UiText::tr("Dictation needs setup: %1").arg(problem));
        if (pill->isWindow())
            expireMessage(request, 12000);
    }
    void begin() {
        const auto config = options();
        destination = chooseDestination();
        escape = QApplication::activeWindow() != nullptr;
        if (const auto problem = setupProblem(); !problem.isEmpty()) {
            needsSetup(problem);
            // Installed since the last check: the answer updates the pill.
            checkEngines(true);
            return;
        }
        checkEngines(false);
        stopOnSilence = config["stop_on_silence"].toBool(true);
        silenceMs = int(silenceSeconds(config) * 1000);
        maxSeconds = maximumSeconds(config);
        pcm.clear();
        transcript.clear();
        speech = {};
        stopQueued = false;
        if (endClip)
            std::exchange(endClip, nullptr)();
        recorder = std::make_unique<Recorder>();
        recorder->data = [this](const char *data, qsizetype size) { consume(data, size); };
        recorder->failed = [this](QString message, QString detail) {
            if (state == State::Recording)
                fail(message, detail);
        };
        state = State::Recording;
        showPill(destination == "translator");
        pill->elapsed->setText("0:00");
        pill->listening(stopOnSilence, silenceSeconds(config), escape);
        pill->reveal();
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
        const qint64 now = pcm.size() * 1000 / bytesPerSecond;
        speech.measure(level, now);
        if (pill)
            pill->meter->push(meterLevel(speech.smoothed));
        if (stopOnSilence && speech.paused(now, silenceMs) && !stopQueued) {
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
            if (seconds >= maxSeconds)
                finish();
        } else if (state == State::Transcribing || state == State::Translating) {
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
            fail(UiText::tr("The recording is too short. Speak after “Listening… speak now” "
                            "appears."));
            return;
        }
        const auto &host = Modes::host();
        QString directory = host.temporaryDirectory ? host.temporaryDirectory() : QString();
        if (directory.isEmpty())
            directory = QDir::tempPath();
        path = QDir(directory).filePath(QString("dictation-%1.wav").arg(++request));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
            !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
            file.write(wav(pcm)) < 0) {
            file.remove();
            fail(UiText::tr("The recording could not be saved in %1.").arg(directory));
            return;
        }
        file.close();
        pcm.clear();
        // The engine the last check found; the controller names the one that runs.
        pill->transcribing(readiness.ready ? engineName(readiness.active) : QString(), escape);
        if (host.send)
            host.send({{"type", "dictate_transcribe"},
                       {"id", request},
                       {"path", path},
                       {"language", spokenLanguage()}});
    }
    void cancel() {
        if (state == State::Recording && recorder)
            recorder->stop();
        if ((state == State::Transcribing || state == State::Translating) && Modes::host().send)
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
        if (!ensurePill()->isVisible())
            showPill(false);
        pill->failed(message, detail);
        pill->reveal();
        if (Modes::host().status)
            Modes::host().status(message);
        // Docked in a window, the failure waits for Try again, Open settings, Esc or Close. A
        // floating pill over other apps goes away on its own.
        if (!pill->isWindow())
            return;
        expireMessage(request, 12000);
    }
    // A floating message goes after `ms`, or as soon as the pointer leaves it after that.
    void expireMessage(int shownRequest, int ms) {
        QTimer::singleShot(ms, this, [this, shownRequest] {
            if (!showsMessage() || request != shownRequest || !pill)
                return;
            if (pill->underMouse())
                lingering = shownRequest;
            else
                reset();
        });
    }
    // Says where the text went, briefly: in the window it went to, or at the bottom of the
    // screen when it was copied for another app.
    void showDone(const QString &message, const QString &text) {
        state = State::Idle;
        tick.stop();
        setButtons();
        // A floating pill moves into the window that now shows the text.
        auto *received = destination == "translator" ? Modes::host().window : nullptr;
        if (!ensurePill()->isVisible() || (pill->isWindow() && ownerWindow(received)))
            showPill(false, received);
        pill->done(message, text);
        pill->reveal();
        if (Modes::host().status && dockedIn && dockedIn == Modes::host().window)
            Modes::host().status(message);
        const int shown = ++doneShown;
        QTimer::singleShot(pill->isWindow() ? 4000 : 2500, this, [this, shown] {
            if (doneShown == shown && state == State::Idle && pill &&
                pill->look == Pill::Look::Done)
                pill->hide();
        });
    }
    // On Wayland only the focused app may set the clipboard, and the user is in another app
    // while dictating with the shortcut: the core then copies through data control.
    void copy(const QString &text) const {
        const auto &host = Modes::host();
        if (QGuiApplication::platformName().startsWith("wayland") &&
            !QApplication::activeWindow() && host.send) {
            host.send({{"type", "dictate_copy"}, {"id", request}, {"text", text}});
            return;
        }
        QGuiApplication::clipboard()->setText(text);
    }
    void deliver(const QString &text) {
        const auto &host = Modes::host();
        QFile::remove(path);
        const auto spoken = spokenLanguage();
        if (destination == "copy_transcript") {
            reset();
            copy(text);
            showDone(UiText::tr("Transcript copied. Paste it with %1.").arg(pasteKeys()),
                     excerpt(text));
            return;
        }
        if (destination == "copy_translation" && host.send) {
            transcript = text;
            state = State::Translating;
            setButtons();
            pill->translating(text);
            pill->reveal();
            host.send({{"type", "dictate_translate"},
                       {"id", request},
                       {"text", text},
                       {"source", spoken}});
            return;
        }
        reset();
        if (destination == "popup" && host.translateInPopup) {
            // An open translator, even one behind other apps, takes the text instead of the
            // popup, as it does for a selection: bring it forward to show it.
            if (!host.translateInPopup(text, spoken)) {
                destination = "translator";
                if (host.window)
                    Activation::bringToFront(host.window, {}, true);
                showDone(UiText::tr("Inserted into the translator and translated."), {});
            }
            return;
        }
        auto *window = host.window;
        auto *source = window ? window->findChild<QPlainTextEdit *>("sourceText") : nullptr;
        QString full = text;
        int end = text.size();
        // Continue the text the user is editing; a hidden translator starts afresh.
        if (source && window->isVisible())
            full = insertAt(source->toPlainText(), source->textCursor().position(), text, &end);
        const bool translate = options()["auto_translate"].toBool(true);
        if (translate && (host.translateDictated || host.translateText)) {
            (host.translateDictated ? host.translateDictated : host.translateText)(full);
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
        showDone(translate ? UiText::tr("Inserted into the translator and translated.")
                           : UiText::tr("Inserted into the translator."),
                 {});
    }
    // The copied translation arrived.
    void translated(const QString &text) {
        reset();
        copy(text);
        showDone(UiText::tr("Translation copied. Paste it with %1.").arg(pasteKeys()),
                 excerpt(text));
    }
    // The transcript could not be translated: it is still worth something, so it is copied.
    void untranslated(const QString &detail) {
        const auto text = transcript;
        reset();
        copy(text);
        fail(UiText::tr("Your speech was recognized, but it could not be translated. The "
                        "transcript was copied instead."),
             detail);
    }
};

Session &session() {
    static auto *instance = new Session;
    return *instance;
}

// Listens for a few seconds and shows the level only: nothing is saved or transcribed.
class MicrophoneTest : public QWidget {
    std::unique_ptr<Recorder> recorder;
    QElapsedTimer clock;
    QTimer timer;
    qreal loudest = 0, smoothed = 0;
    qsizetype received = 0;

  public:
    QPushButton *button;
    LevelMeter *meter;
    QLabel *result;

    MicrophoneTest() {
        setObjectName("dictateMicrophoneTest");
        auto *layout = new QHBoxLayout(this);
        layout->setContentsMargins(0, 4, 0, 0);
        layout->setSpacing(12);
        button = new GlassButton(UiText::tr("Test microphone"));
        button->setObjectName("dictateTestMicrophone");
        button->setToolTip(UiText::tr("Listens for %1 seconds and shows the level. Nothing is "
                                      "recorded or transcribed.")
                               .arg(testSeconds));
        layout->addWidget(button);
        meter = new LevelMeter;
        meter->active = false;
        layout->addWidget(meter);
        result = new QLabel;
        result->setObjectName("dictateTestResult");
        result->setProperty("muted", true);
        result->setWordWrap(true);
        result->installEventFilter(this);
        layout->addWidget(result, 1);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        timer.setInterval(50);
        connect(&timer, &QTimer::timeout, this, [this] {
            if (clock.elapsed() >= testSeconds * 1000)
                stop();
        });
        connect(button, &QPushButton::clicked, this, [this] {
            if (recorder)
                stop();
            else
                start();
        });
    }
    ~MicrophoneTest() override { drop(); }
    // As WrappedBox: a fixed height for the wrapped result, which the settings form would
    // otherwise keep at the height of the first, one-line message.
    bool hasHeightForWidth() const override { return false; }
    QSize minimumSizeHint() const override {
        const int text = result->width() > 0 ? result->heightForWidth(result->width()) : 0;
        return {QWidget::minimumSizeHint().width(),
                std::max(button->sizeHint().height(), text) + layout()->contentsMargins().top()};
    }
    QSize sizeHint() const override {
        return {QWidget::sizeHint().width(), minimumSizeHint().height()};
    }
    bool running() const { return bool(recorder); }
    void say(const QString &text) {
        result->setText(text);
        result->setAccessibleName(text);
        updateGeometry();
        QAccessibleEvent event(result, QAccessible::Alert);
        QAccessible::updateAccessibility(&event);
    }
    void start() {
        if (isBusy()) {
            say(UiText::tr("Finish the dictation first."));
            return;
        }
        if (const auto problem = Recorder::problem(); !problem.isEmpty()) {
            say(problem);
            return;
        }
        loudest = smoothed = 0;
        received = 0;
        meter->clear();
        meter->active = true;
        recorder = std::make_unique<Recorder>();
        recorder->data = [this](const char *data, qsizetype size) {
            received += size;
            constexpr qsizetype window = bytesPerSecond / 20;
            for (qsizetype offset = 0; offset < size; offset += window) {
                const auto level = rms(data + offset, std::min(window, size - offset));
                smoothed = smoothed * .6 + level * .4;
                loudest = std::max(loudest, smoothed);
                meter->push(meterLevel(smoothed));
            }
        };
        recorder->failed = [this](QString message, QString detail) {
            drop();
            say(message);
            result->setToolTip(detail);
            finished();
        };
        button->setText(UiText::tr("Stop test"));
        say(UiText::tr("Listening for %1 seconds… say something.").arg(testSeconds));
        result->setToolTip({});
        clock.start();
        timer.start();
        if (const auto error = recorder->start(); !error.isEmpty()) {
            drop();
            say(error);
            finished();
        }
    }
    void stop() {
        if (!recorder)
            return;
        recorder->stop();
        drop();
        if (received < bytesPerSecond / 4)
            say(UiText::tr("The microphone sent no sound. Check the input device in "
                           "your sound settings."));
        else if (loudest < .012)
            say(UiText::tr("Only silence was heard. Speak louder, or check the "
                           "input device and its volume in your sound settings."));
        else
            say(UiText::tr("The microphone works."));
        finished();
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        // New text or a new width can change the lines the result needs.
        if (watched == result && event->type() == QEvent::Resize)
            updateGeometry();
        return QWidget::eventFilter(watched, event);
    }
    void drop() {
        timer.stop();
        if (recorder) {
            recorder->data = nullptr;
            recorder->failed = nullptr;
            recorder->stop();
            recorder.release()->deleteLater();
        }
    }
    void finished() {
        meter->active = false;
        meter->update();
        button->setText(UiText::tr("Test microphone"));
    }
};

} // namespace

// ----- One word --------------------------------------------------------------------------

class Clip::Impl {
  public:
    Clip *clip;
    std::unique_ptr<Recorder> recorder;
    QByteArray pcm;
    SpeechLevel speech;
    QElapsedTimer clock;
    QTimer longest;
    int silenceMs = 0, saved = 0;
    bool stopQueued = false;

    explicit Impl(Clip *clip) : clip(clip) {
        longest.setSingleShot(true);
        QObject::connect(&longest, &QTimer::timeout, clip, [this] { finish(); });
    }
    ~Impl() { drop(); }
    void start(int longestMs, int silence) {
        drop();
        if (isBusy()) {
            fail(UiText::tr("Finish the dictation first."));
            return;
        }
        if (const auto problem = Recorder::problem(); !problem.isEmpty()) {
            fail(problem);
            return;
        }
        if (endClip)
            std::exchange(endClip, nullptr)();
        endClip = [this] {
            drop();
            fail({});
        };
        pcm.clear();
        speech = {};
        silenceMs = silence;
        stopQueued = false;
        recorder = std::make_unique<Recorder>();
        recorder->data = [this](const char *data, qsizetype size) { consume(data, size); };
        recorder->failed = [this](QString message, QString detail) {
            drop();
            fail(message, detail);
        };
        clock.start();
        longest.start(longestMs);
        if (const auto error = recorder->start(); !error.isEmpty()) {
            drop();
            fail(error);
        }
    }
    void consume(const char *data, qsizetype size) {
        // 50 ms windows of audio time, as in Session.
        constexpr qsizetype window = bytesPerSecond / 20;
        for (qsizetype offset = 0; offset < size && !stopQueued; offset += window) {
            const auto length = std::min(window, size - offset);
            pcm.append(data + offset, length);
            const qint64 now = pcm.size() * 1000 / bytesPerSecond;
            speech.measure(rms(data + offset, length), now);
            if (clip->level)
                clip->level(std::clamp(meterLevel(speech.smoothed), 0.0, 1.0));
            if (speech.paused(now, silenceMs)) {
                stopQueued = true;
                QTimer::singleShot(0, clip, [this] { finish(); });
            }
        }
    }
    void finish() {
        if (!recorder)
            return;
        const auto lasted = clock.elapsed();
        recorder->stop();
        drop();
        const auto sound = std::exchange(pcm, {});
        // Pressed twice: the person thought better of it.
        if (lasted < 500 && !speech.heard) {
            fail({});
            return;
        }
        if (sound.size() < bytesPerSecond / 4) {
            fail(UiText::tr("The microphone sent no sound. Check the input device in "
                            "your sound settings."));
            return;
        }
        if (speech.peak < .012) {
            fail(UiText::tr("Only silence was heard. Speak louder, or check the "
                            "input device and its volume in your sound settings."));
            return;
        }
        const auto &host = Modes::host();
        QString directory = host.temporaryDirectory ? host.temporaryDirectory() : QString();
        if (directory.isEmpty())
            directory = QDir::tempPath();
        static int number = 0;
        QFile file(QDir(directory).filePath(
            QString("word-%1-%2.wav").arg(QCoreApplication::applicationPid()).arg(++number)));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
            !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
            file.write(wav(sound)) < 0) {
            file.remove();
            fail(UiText::tr("The recording could not be saved in %1.").arg(directory));
            return;
        }
        file.close();
        if (clip->finished)
            clip->finished(file.fileName());
        else
            file.remove();
    }
    void fail(const QString &message, const QString &detail = {}) {
        if (clip->failed)
            clip->failed(message, detail);
    }
    // The recorder may be reporting from one of its own signals; it is deleted afterwards.
    void drop() {
        longest.stop();
        if (!recorder)
            return;
        endClip = nullptr;
        recorder->data = nullptr;
        recorder->failed = nullptr;
        recorder->stop();
        recorder.release()->deleteLater();
    }
};

Clip::Clip(QObject *parent) : QObject(parent), impl(std::make_unique<Impl>(this)) {}
Clip::~Clip() = default;
void Clip::start(int longestMs, int silenceMs) { impl->start(longestMs, silenceMs); }
void Clip::finish() { impl->finish(); }
void Clip::cancel() { impl->drop(); }
bool Clip::isRecording() const { return bool(impl->recorder); }

Recognizer recognizer() {
    const auto &host = Modes::host();
    if (!host.config)
        return {};
    if (!Modes::enabled(host.config(), "dictate"))
        return {{}, UiText::tr("Dictation is turned off in Settings → Modes.")};
    if (const auto problem = Recorder::problem(); !problem.isEmpty())
        return {{}, problem};
    auto &current = session();
    current.checkEngines(false);
    const auto &readiness = current.readiness;
    if (!readiness.known || readiness.checked != options())
        return {};
    return {engineName(readiness.active), readiness.problem};
}
void whenRecognizerChanges(QObject *owner, std::function<void()> changed) {
    session().watchers.append({owner, std::move(changed)});
}

// ----- Public API ------------------------------------------------------------------------

void setRecorderCommand(const QStringList &argv) { recorderOverride = argv; }
void setToplevelPlacement(int supported) { toplevelPlacement = supported; }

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
    if (mentions({"no such device", "no such entity", "audio open error", "no target", "no source",
                  "no capture"}))
        return UiText::tr("No microphone was found. Connect one, or choose an input device in "
                          "your sound settings.");
    // Anything else: the raw line is shown as the details (tooltip), not here.
    Q_UNUSED(exitCode);
    return UiText::tr("The microphone stopped unexpectedly. Check your sound settings, then try "
                      "again.");
}

QString engineFailure(const QString &detail, const QString &reason) {
    // The controller's reason code works in every interface language; the English text is
    // matched only for messages without one.
    const auto text = detail.toLower();
    if (reason == "no_speech" || text.contains("no speech was recognized"))
        return UiText::tr("No speech was recognized. Speak closer to the microphone and try "
                          "again.");
    if (reason == "no_model" || text.contains("no whisper.cpp model"))
        return UiText::tr("No whisper.cpp model was found. Choose a model file in settings.");
    if (reason == "no_engine" || text.contains("no speech-to-text engine") ||
        text.contains("was not found") || text.contains("custom dictation command") ||
        text.contains("dictation language") || text.contains("model path"))
        return UiText::tr("Speech to text is not set up yet. Open settings to choose an "
                          "engine, or install Voxtype or whisper.cpp.");
    if (reason == "engine_failed" || reason == "audio" || text.contains("could not transcribe") ||
        text.contains("ffmpeg"))
        return UiText::tr("The speech-to-text engine could not transcribe the recording. Try "
                          "again, or choose another engine in settings.");
    return UiText::tr("Dictation could not finish. Try again, or check the speech-to-text "
                      "settings.");
}

QByteArray wav(const QByteArray &pcm) {
    QByteArray bytes;
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);
    const quint32 size = quint32(pcm.size());
    out.writeRawData("RIFF", 4);
    out << quint32(36 + size);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << quint32(sampleRate) << quint32(bytesPerSecond)
        << quint16(2) << quint16(16);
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
QString destination() { return session().destination; }

static void toggle() {
    auto &current = session();
    switch (current.state) {
    case State::Recording:
        current.finish();
        break;
    case State::Transcribing:
    case State::Translating:
        if (Modes::host().status)
            Modes::host().status(UiText::tr("Still transcribing the last dictation…"));
        break;
    case State::Failed:
    case State::Setup:
        current.reset();
        current.begin();
        break;
    case State::Idle:
        current.begin();
        break;
    }
}

void start() {
    // The shortcut, the tray and the menu: no microphone button was pressed.
    if (!isBusy() || session().showsMessage())
        session().origin = nullptr;
    toggle();
}

bool receive(const QJsonObject &message) {
    auto &current = session();
    const auto type = message["type"].toString();
    if (type == "dictate_engines") {
        current.engines(message);
        return true;
    }
    const bool stale = message["id"].toInt() != current.request;
    if (type == "dictate_progress") {
        if (!stale && current.state == State::Transcribing && current.pill)
            current.pill->transcribing(engineName(message["engine"].toString()), current.escape);
        return true;
    }
    if (type == "dictate_text") {
        if (stale || current.state != State::Transcribing)
            return true;
        const auto text = message["text"].toString().trimmed();
        if (text.isEmpty())
            current.fail(UiText::tr("No speech was recognized."));
        else
            current.deliver(text);
        return true;
    }
    if (type == "dictate_translation") {
        if (!stale && current.state == State::Translating)
            current.translated(message["text"].toString());
        return true;
    }
    if (type == "dictate_error") {
        if (stale)
            return true;
        const auto detail = message["text"].toString();
        if (message["reason"].toString() == "clipboard") {
            current.fail(UiText::tr("The text could not be copied to the clipboard."),
                         message["detail"].toString());
            return true;
        }
        if (current.state == State::Translating)
            current.untranslated(detail);
        else if (current.state == State::Transcribing) {
            QFile::remove(current.path);
            const auto reason = message["reason"].toString();
            current.fail(engineFailure(detail, reason), detail);
            if (reason == "no_engine" || reason == "no_model")
                current.checkEngines(true);
        }
        return true;
    }
    return false;
}

void attachButton(QBoxLayout *layout, int index) {
    auto *button = new MicButton;
    layout->insertWidget(index, button);
    buttons.append(button);
    session().setButtons();
    QObject::connect(button, &QPushButton::clicked, button, [button] {
        // The pill docks, and the text goes, in the window whose microphone was pressed.
        if (!isBusy() || session().showsMessage())
            session().origin = button->window();
        toggle();
    });
    // Follow the saved setting each time the translator or popup appears or is reactivated,
    // and find out (at most once a minute) whether speech to text is set up.
    struct Visibility : QObject {
        QPointer<QWidget> target;
        bool eventFilter(QObject *watched, QEvent *event) override {
            if (target &&
                (event->type() == QEvent::Show || event->type() == QEvent::WindowActivate)) {
                // Only ask the window that owns this button: the host may belong to another
                // translator window that no longer exists (as in tests).
                const auto &host = Modes::host();
                bool owned = false;
                for (auto *widget = target->parentWidget(); widget && !owned;
                     widget = widget->parentWidget())
                    owned = widget == host.window;
                if (owned && host.config) {
                    const bool enabled = Modes::enabled(host.config(), "dictate");
                    target->setVisible(enabled);
                    if (enabled) {
                        session().checkEngines(false);
                        session().setButtons();
                    }
                }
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
    // Engine, with what was found for it.
    auto *engine = new GlassComboBox;
    engine->setObjectName("dictateEngine");
    engine->addItem(UiText::tr("Automatic"), "auto");
    engine->addItem("Voxtype", "voxtype");
    engine->addItem("whisper.cpp", "whisper-cpp");
    engine->addItem(UiText::tr("Custom command"), "custom");
    engine->setCurrentIndex(std::max(0, engine->findData(options["engine"].toString("auto"))));
    engine->setToolTip(UiText::tr("Automatic uses Voxtype when it is installed, then whisper.cpp "
                                  "with a model, then your custom command."));
    page.addField(UiText::tr("Speech-to-text engine"), engine);

    auto *status = page.help(UiText::tr("Looking for speech-to-text engines…"));
    status->setObjectName("dictateEngineStatus");
    status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    page.addWidget(new WrappedBox(status));
    session().engineStatus = status;
    auto *checkRow = new QWidget;
    auto *checkLayout = new QHBoxLayout(checkRow);
    checkLayout->setContentsMargins(0, 0, 0, 0);
    auto *check = new GlassButton(UiText::tr("Check again"));
    check->setObjectName("dictateCheck");
    check->setToolTip(UiText::tr("Looks again for the engines the saved settings use. Save "
                                 "first after changing them."));
    checkLayout->addWidget(check);
    checkLayout->addStretch();
    page.addWidget(checkRow);
    const auto lookForEngines = [status] {
        status->setText(UiText::tr("Looking for speech-to-text engines…"));
        status->parentWidget()->updateGeometry();
        session().checkEngines(true);
    };
    QObject::connect(check, &QPushButton::clicked, status, lookForEngines);
    // Opening the page answers "is it set up?" without a click.
    QTimer::singleShot(0, status, lookForEngines);

    auto *model = new QWidget;
    auto *modelLayout = new QHBoxLayout(model);
    modelLayout->setContentsMargins(0, 0, 0, 0);
    auto *modelPath = new QLineEdit(options["model_path"].toString());
    modelPath->setObjectName("dictateModel");
    modelPath->setPlaceholderText(UiText::tr("Found automatically"));
    auto *browse = new GlassButton(UiText::tr("Choose…"));
    browse->setObjectName("dictateModelBrowse");
    modelLayout->addWidget(modelPath, 1);
    modelLayout->addWidget(browse);
    page.addField(UiText::tr("whisper.cpp model"), model);
    QObject::connect(browse, &QPushButton::clicked, model, [model, modelPath] {
        FileChooser::Request request;
        request.title = UiText::tr("Choose a whisper.cpp model");
        request.filters = {{UiText::tr("ggml models"), {"*.bin"}},
                           {UiText::tr("All files"), {"*"}}};
        request.folder = modelPath->text().isEmpty()
                             ? QDir::home().filePath(".local/share/voxtype/models")
                             : QFileInfo(modelPath->text()).absolutePath();
        // The answer only arrives while the field exists (the dialog closes with Settings).
        FileChooser::choose(model, request, [modelPath](const QString &file) {
            if (!file.isEmpty())
                modelPath->setText(file);
        });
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
    auto *commandHelp = page.help(
        UiText::tr("The custom command is run without a shell: {wav} is replaced by a 16 kHz "
                   "mono WAV file and {language} by the spoken language. It prints the text."));
    page.addWidget(commandHelp);

    // Spoken language: detected, the translator's source language, or a chosen one.
    auto *spokenMode = new GlassComboBox;
    spokenMode->setObjectName("dictateLanguageMode");
    spokenMode->addItem(UiText::tr("Detect automatically"), "auto");
    spokenMode->addItem(UiText::tr("Same as the translator's source language"), "source");
    spokenMode->addItem(UiText::tr("Choose a language"), "chosen");
    const auto saved = options["language"].toString("auto");
    spokenMode->setCurrentIndex(saved == "auto" ? 0 : saved == "source" ? 1 : 2);
    page.addField(UiText::tr("Spoken language"), spokenMode);
    // The same searchable picker as the translator; its "Detect language" entry saves "auto".
    auto *language = new LanguagePicker(true);
    language->setObjectName("dictateLanguage");
    language->setAccessibleName(UiText::tr("Spoken language"));
    language->setToolTip(
        UiText::tr("Type to search by name or ISO code, or choose from the list."));
    language->setValue(saved == "source" ? QString("auto") : saved);
    page.addField(UiText::tr("Language"), language);

    // How a recording ends.
    auto *silence = new WrappingCheckBox(UiText::tr("Stop listening after a pause"));
    silence->setObjectName("dictateStopOnSilence");
    silence->setChecked(options["stop_on_silence"].toBool(true));
    page.addWidget(silence);
    auto *pause = new GlassComboBox;
    pause->setObjectName("dictateSilence");
    const qreal pauseSaved = silenceSeconds(options);
    for (const qreal value : {0.8, 1.0, 1.5, 2.0, 3.0, 5.0})
        pause->addItem(UiText::tr("%1 s").arg(secondsText(value)), value);
    if (pause->findData(pauseSaved) < 0)
        pause->addItem(UiText::tr("%1 s").arg(secondsText(pauseSaved)), pauseSaved);
    pause->setCurrentIndex(pause->findData(pauseSaved));
    page.addField(UiText::tr("Pause length"), pause);
    auto *longest = new GlassComboBox;
    longest->setObjectName("dictateMaxLength");
    const int longestSaved = maximumSeconds(options);
    const auto duration = [](int seconds) {
        return seconds % 60 == 0 ? UiText::tr("%1 min").arg(seconds / 60)
                                 : UiText::tr("%1 s").arg(seconds);
    };
    for (const int value : {30, 60, 120, 300, 600})
        longest->addItem(duration(value), value);
    if (longest->findData(longestSaved) < 0)
        longest->addItem(duration(longestSaved), longestSaved);
    longest->setCurrentIndex(longest->findData(longestSaved));
    page.addField(UiText::tr("Longest recording"), longest);

    // What happens to the text.
    auto *after = new GlassComboBox;
    after->setObjectName("dictateAfter");
    after->addItem(UiText::tr("Translate it in the translator window"), "translator");
    after->addItem(UiText::tr("Show the translation in the compact popup"), "popup");
    after->addItem(UiText::tr("Copy the transcript"), "copy_transcript");
    after->addItem(UiText::tr("Copy the translation"), "copy_translation");
    after->setCurrentIndex(std::max(0, after->findData(afterOption(options))));
    page.addField(UiText::tr("After dictation"), after);
    page.addWidget(page.help(
        UiText::tr("For the Dictate shortcut and tray entry, used while you work in another app. "
                   "The microphone buttons always put the text where you pressed them.")));
    auto *translate = new WrappingCheckBox(UiText::tr("Translate text dictated into the translator"));
    translate->setObjectName("dictateAutoTranslate");
    translate->setChecked(options["auto_translate"].toBool(true));
    page.addWidget(translate);

    auto *test = new MicrophoneTest;
    page.addWidget(test);

    // Automatic needs no setup; the engine-specific fields appear once one is chosen.
    auto update = [=] {
        const auto id = engine->currentData().toString();
        page.setRowVisible(model, id == "whisper-cpp");
        page.setRowVisible(command, id == "custom");
        page.setRowVisible(commandHelp, id == "custom");
        page.setRowVisible(language, spokenMode->currentData().toString() == "chosen");
        pause->setEnabled(silence->isChecked());
    };
    QObject::connect(engine, &QComboBox::currentIndexChanged, model, update);
    QObject::connect(spokenMode, &QComboBox::currentIndexChanged, model, update);
    QObject::connect(silence, &QCheckBox::toggled, model, update);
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
        const auto how = spokenMode->currentData().toString();
        const auto spoken = language->value().trimmed();
        mode["language"] = how != "chosen" ? how : spoken.isEmpty() ? QString("auto") : spoken;
        mode["auto_translate"] = translate->isChecked();
        mode["stop_on_silence"] = silence->isChecked();
        mode["silence_seconds"] = pause->currentData().toDouble();
        mode["max_seconds"] = longest->currentData().toInt();
        mode["after"] = after->currentData().toString();
        modes["dictate"] = mode;
        candidate["modes"] = modes;
    });
}

} // namespace Dictation
