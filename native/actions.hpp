#pragma once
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
