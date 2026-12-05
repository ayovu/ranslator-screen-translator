#include "modes.hpp"
#include "actions.hpp"
#include "dictionary.hpp"
#include "history.hpp"
#include "i18n.hpp"

#include <QCheckBox>
#include <QLabel>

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
    return id;
}
bool enabled(const QJsonObject &config, const QString &id) { return modeEnabled(config, id); }
void action(const QString &id) {
    if (id == "screen_translate")
        ScreenTranslate::start();
    else if (id == "visual_search")
        VisualSearch::start();
    else if (id == "dictate")
        Dictation::start();
}
void captured(const QString &purpose, const QImage &image, QScreen *screen) {
    if (purpose == "screen_translate")
        ScreenTranslate::captured(image, screen);
    else if (purpose == "visual_search")
        VisualSearch::captured(image, screen);
}
bool closeOverlays() {
    const bool screen = ScreenTranslate::close();
    const bool search = VisualSearch::close();
    return screen || search;
}
bool receive(const QJsonObject &message) {
    const auto type = message["type"].toString();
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
void addSettings(const SettingsPage &page, const QJsonObject &config) {
    const auto modes = config["modes"].toObject();
    const QList<QPair<QString, QString>> list{
        {"screen_translate",
         UiText::tr("Capture the screen and paint translations over every block of text, "
                    "like Google Lens. Languages are detected per block.")},
        {"visual_search", UiText::tr("Select an area and search it with an image search "
                                     "engine in your browser, like Circle to Search.")},
        {"dictate", UiText::tr("Speak instead of typing in the translator, using a local "
                               "speech-to-text engine.")}};
    for (const auto &[id, description] : list) {
        page.addWidget(page.heading(title(id)));
        auto *toggle = new QCheckBox(UiText::tr("Enable %1").arg(title(id)));
        toggle->setObjectName(QString("modeEnabled_%1").arg(id));
        toggle->setChecked(modes[id].toObject()["enabled"].toBool(true));
        page.addWidget(toggle);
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
    // Translation history is not a mode, but its privacy switch belongs with these options.
    History::addSettings(page, config);
    Dictionary::addSettings(page, config);
}
} // namespace Modes
