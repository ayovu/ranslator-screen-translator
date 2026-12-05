// Screen translate: Lens-style translation painted over the captured screen.
#include "i18n.hpp"
#include "modes.hpp"

namespace ScreenTranslate {
void start() { Modes::host().capture("screen_translate"); }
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
} // namespace ScreenTranslate
