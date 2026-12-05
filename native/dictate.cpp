// Dictation: speech-to-text input for the translator.
#include "i18n.hpp"
#include "modes.hpp"

namespace Dictation {
void start() { Modes::host().status(UiText::tr("Dictation is not available yet.")); }
bool receive(const QJsonObject &message) {
    (void)message;
    return true;
}
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options) {
    (void)page;
    (void)options;
}
} // namespace Dictation
