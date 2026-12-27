#pragma once
#include <QHash>
#include <QJsonObject>
#include <QStringList>

// Shortcut action IDs in settings order. Every shortcut backend and the settings dialog use these
// IDs, matching the Rust `Config::bindings`. An empty sequence leaves an action unbound.
inline const QStringList shortcutActions{"show_window",
                                         "translate_selection",
                                         "translate_clipboard",
                                         "look_up_word",
                                         "once",
                                         "continuous",
                                         "snapshot",
                                         "screen_translate",
                                         "visual_search",
                                         "scan_qr",
                                         "dictate"};
// Every action may be left unbound with an empty sequence; the others keep working.
inline bool optionalShortcutAction(const QString &id) { return shortcutActions.contains(id); }
// Default chords, matching the Rust `Config::default` (a Rust test compares the two).
inline QString defaultShortcut(const QString &id) {
    static const QHash<QString, QString> defaults{
        {"translate_selection", "Alt+Shift+C"}, {"once", "Ctrl+Alt+R"},
        {"continuous", "Ctrl+Alt+Y"},           {"snapshot", "Ctrl+Alt+O"},
        {"screen_translate", "Ctrl+Alt+E"},     {"visual_search", "Ctrl+Alt+F"},
        {"look_up_word", "Ctrl+Alt+W"},         {"scan_qr", "Ctrl+Alt+Q"}};
    return defaults.value(id);
}
// Optional modes can be turned off in Settings → Modes (`config.modes.<id>.enabled`). The QR scan
// is part of Search area and is on and off with it.
inline bool modeAction(const QString &id) {
    return id == "screen_translate" || id == "visual_search" || id == "scan_qr" || id == "dictate";
}
inline bool modeEnabled(const QJsonObject &config, const QString &id) {
    return config["modes"]
        .toObject()[id == "scan_qr" ? "visual_search" : id]
        .toObject()["enabled"]
        .toBool(true);
}
// Whether a backend registers this action's shortcut: it has a sequence, and it is not a mode that
// is turned off. Inactive chords stay free for other applications and for other actions.
inline bool shortcutActive(const QJsonObject &config, const QString &id) {
    if (config[id].toObject()["sequence"].toString().trimmed().isEmpty())
        return false;
    return !modeAction(id) || modeEnabled(config, id);
}
