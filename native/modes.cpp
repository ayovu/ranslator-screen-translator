#include "modes.hpp"
#include "actions.hpp"
#include "design.hpp"
#include "dictionary.hpp"
#include "history.hpp"
#include "i18n.hpp"
#include "vocabulary.hpp"
#include "words.hpp"

#include <QCheckBox>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QPushButton>

namespace Modes {
static Host currentHost;
void setHost(Host value) { currentHost = std::move(value); }
const Host &host() { return currentHost; }

QString title(const QString &id) {
    if (id == "screen_translate")
        return UiText::tr("Translate screen");
    if (id == "visual_search")
        return UiText::tr("Search screen area");
    if (id == "dictate")
        return UiText::tr("Dictate");
    if (id == "look_up_word")
        return UiText::tr("Look up a word");
    if (id == "scan_qr")
        return UiText::tr("Scan QR codes");
    return id;
}
bool enabled(const QJsonObject &config, const QString &id) { return modeEnabled(config, id); }
QString shortcut(const QString &id) {
    const auto config = currentHost.config ? currentHost.config() : QJsonObject{};
    const auto binding = config[id].toObject();
    const auto sequence = binding["sequence"].toString().trimmed();
    if (sequence.isEmpty())
        return {};
    const int taps = binding["taps"].toInt(1);
    return QKeySequence(sequence, QKeySequence::PortableText).toString(QKeySequence::NativeText) +
           (taps > 1 ? QString(" ×%1").arg(taps) : QString());
}
QString captureTip(const QString &id, bool area) {
    if (id == "snapshot")
        return area ? UiText::tr("Translate this area in a Snapshot card")
                    : UiText::tr("Select words on the screen and translate them");
    if (id == "screen_translate")
        return area ? UiText::tr("Translate this area in place; Whole screen extends it")
                    : UiText::tr("Translate the whole screen in place");
    if (id == "visual_search")
        return area ? UiText::tr("Search this area as an image or as text")
                    : UiText::tr("Select part of the screen to search for it");
    return {};
}
// "What it does · Ctrl+Alt+E": the segment's tooltip follows its name.
static QString segmentTip(const QString &id, bool area) {
    const auto keys = shortcut(id);
    return keys.isEmpty() ? captureTip(id, area) : captureTip(id, area) + " · " + keys;
}
QList<Design::OverlaySegment> captureSegments(bool area) {
    QList<Design::OverlaySegment> segments;
    for (const auto &[id, glyph, name, label] :
         QList<std::tuple<QString, QString, QString, QString>>{
             {"snapshot", "snapshot", UiText::tr("Snapshot"), UiText::tr("Snapshot")},
             {"screen_translate", "screen", title("screen_translate"),
              UiText::tr("Translate screen")},
             {"visual_search", "search-area", title("visual_search"), UiText::tr("Search area")}})
        segments.append({id, glyph, name, label, segmentTip(id, area)});
    return segments;
}
void describeSegments(QWidget *segments, bool area) {
    if (!segments)
        return;
    for (auto *button : segments->findChildren<QPushButton *>()) {
        const auto id = button->property("overlayMode").toString();
        button->setToolTip(button->accessibleName() + " · " + segmentTip(id, area));
    }
}
void action(const QString &id) {
    if (id == "screen_translate")
        ScreenTranslate::start();
    else if (id == "visual_search")
        VisualSearch::start();
    else if (id == "dictate")
        Dictation::start();
    else if (id == "scan_qr")
        VisualSearch::scanQr();
}
void captured(const QString &purpose, const QImage &image, QScreen *screen,
              const QRect &selection) {
    if (purpose == "snapshot") {
        // The window opens Snapshot; without that hook it takes a new screenshot for it.
        if (currentHost.snapshot)
            currentHost.snapshot(image, screen, selection);
        else if (currentHost.capture)
            currentHost.capture("snapshot");
    } else if (purpose == "screen_translate") {
        ScreenTranslate::captured(image, screen, selection);
    } else if (purpose == "visual_search") {
        VisualSearch::captured(image, screen, selection);
    }
}
bool closeOverlays() {
    const bool screen = ScreenTranslate::close();
    const bool search = VisualSearch::close();
    return screen || search;
}
bool open(const QString &id) {
    return id == "screen_translate" ? ScreenTranslate::open()
           : id == "visual_search"  ? VisualSearch::open()
                                    : false;
}
bool close(const QString &id) {
    return id == "screen_translate" ? ScreenTranslate::close()
           : id == "visual_search"  ? VisualSearch::close()
                                    : false;
}
bool receive(const QJsonObject &message) {
    const auto type = message["type"].toString();
    // The word row notes the dictionary entry of its word before the card takes the message.
    if (Words::receive(message) || Vocabulary::receive(message))
        return true;
    // The dictionary card also follows the translation lifecycle without consuming it.
    if (Dictionary::receive(message))
        return true;
    if (type.startsWith("screen_translate_"))
        return ScreenTranslate::receive(message);
    if (type.startsWith("visual_search_"))
        return VisualSearch::receive(message);
    if (type.startsWith("dictate_"))
        return Dictation::receive(message);
    if (type.startsWith("history_"))
        return History::receive(message);
    return false;
}
void addSettings(const SettingsPage &original, const QJsonObject &config) {
    // Every section heading on this page starts at the same left edge as its fields: a styled
    // label would otherwise indent itself by half an "x".
    SettingsPage page = original;
    if (original.heading)
        page.heading = [heading = original.heading](const QString &text) {
            auto *label = heading(text);
            label->setIndent(0);
            return label;
        };
    const auto modes = config["modes"].toObject();
    // What each tool does, in plain words, before how it works.
    const QList<QPair<QString, QString>> list{
        {"screen_translate",
         UiText::tr("Translates all the text on your screen at once and shows each translation "
                    "over the original. The language of each block is detected on its own.")},
        {"visual_search",
         UiText::tr("Select part of the screen to look it up: search the picture, or the text "
                    "in it, in your web browser. QR codes are read too, on this computer.")},
        {"dictate", UiText::tr("Speak instead of typing. Press the microphone, speak, then pause: "
                               "your words are transcribed on this computer and translated. "
                               "Needs a speech-to-text engine such as Voxtype or whisper.cpp.")}};
    for (const auto &[id, description] : list) {
        // The mode's name and its switch share one heading row, so no sentence has to wrap the
        // name ("Enable …" cannot be translated with the right grammatical case).
        auto *row = new QWidget;
        row->setObjectName(QString("modeHeading_%1").arg(id));
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(12);
        auto *heading = page.heading(title(id));
        rowLayout->addWidget(heading, 1);
        auto *toggle = new GlassSwitch;
        toggle->setObjectName(QString("modeEnabled_%1").arg(id));
        toggle->setAccessibleName(title(id));
        toggle->setToolTip(UiText::tr("Turn this tool on or off"));
        toggle->setChecked(modes[id].toObject()["enabled"].toBool(true));
        // The heading's padding sits above its text; keep the switch on the text's line.
        rowLayout->addWidget(toggle, 0, Qt::AlignBottom);
        heading->setBuddy(toggle);
        page.addWidget(row);
        page.addWidget(page.help(description));
        const auto options = modes[id].toObject();
        if (id == "screen_translate")
            ScreenTranslate::addSettings(page, options);
        else if (id == "visual_search")
            VisualSearch::addSettings(page, options);
        else
            Dictation::addSettings(page, options);
        page.collectors->append([id, toggle](QJsonObject &candidate) {
            auto modes = candidate["modes"].toObject();
            auto mode = modes[id].toObject();
            mode["enabled"] = toggle->isChecked();
            modes[id] = mode;
            candidate["modes"] = modes;
        });
    }
    Dictionary::addSettings(page, config);
}
} // namespace Modes
