#pragma once
#include <QJsonObject>
#include <QStringList>

// Shortcut action IDs in settings order. Every shortcut backend and the settings dialog use these
// IDs, matching the Rust `Config::bindings`. An empty sequence leaves an action unbound.
inline const QStringList shortcutActions{"translate_selection", "once",
                                         "continuous",          "snapshot",
                                         "screen_translate",    "visual_search",
                                         "dictate"};
// Optional actions may be left unbound with an empty sequence.
inline bool optionalShortcutAction(const QString &id) {
    return id == "translate_selection" || id == "screen_translate" || id == "visual_search" ||
           id == "dictate";
}
// Optional modes can be turned off in Settings → Modes (`config.modes.<id>.enabled`).
inline bool modeAction(const QString &id) {
    return id == "screen_translate" || id == "visual_search" || id == "dictate";
}
inline bool modeEnabled(const QJsonObject &config, const QString &id) {
    return config["modes"].toObject()[id].toObject()["enabled"].toBool(true);
}
// Whether a backend registers this action's shortcut: it has a sequence, and it is not a mode that
// is turned off. Inactive chords stay free for other applications and for other actions.
inline bool shortcutActive(const QJsonObject &config, const QString &id) {
    if (config[id].toObject()["sequence"].toString().trimmed().isEmpty())
        return false;
    return !modeAction(id) || modeEnabled(config, id);
}
