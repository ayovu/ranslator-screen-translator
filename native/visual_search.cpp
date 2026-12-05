// Visual search: select a screen area and search it on the web.
#include "i18n.hpp"
#include "modes.hpp"

namespace VisualSearch {
void start() { Modes::host().capture("visual_search"); }
void captured(const QImage &image, QScreen *screen) {
    (void)image;
    (void)screen;
}
bool receive(const QJsonObject &message) {
    (void)message;
    return true;
}
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options) {
    (void)page;
    (void)options;
}
} // namespace VisualSearch
