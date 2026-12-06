#pragma once
// Translation history panel. The Rust controller records successful translations
// (`src/history.rs`); this panel lists, searches, stars and deletes them, and reopens one in the
// translator through `Modes::Host::showTranslation` without translating again.
//
// Protocol: native → Rust `history_list {query, limit, pinned}`, `history_clear`,
// `history_delete {id}`, `history_pin {id, pinned}`; Rust → native `history_items {items,
// query, pinned, total, enabled}`, `history_changed` and `history_error {text}`. The Searches
// filter lists Search area image searches with `kind: "searches"` (items {id, time, engine, url,
// image}); choosing one reopens it through `VisualSearch::reopen`.
#include <QJsonObject>
#include <QString>

class QBoxLayout;
class QWidget;
namespace Modes {
struct SettingsPage;
}

namespace History {
// Adds the clock button to a header layout, and Ctrl+H to the window that owns it.
void attachButton(QBoxLayout *layout, int index = -1);
// Opens the panel over `window`, or closes it when it is open.
void toggle(QWidget *window);
// The panel belonging to `window`, if it was ever opened.
QWidget *panel(QWidget *window);
// Rust → native messages whose type starts with "history_". Returns true when handled.
bool receive(const QJsonObject &message);
// Settings → History: what is kept (translations, image searches), the age, count and disk
// space limits, the space used (`history_usage`), Open folder and Clear history.
void addSettings(const Modes::SettingsPage &page, const QJsonObject &config);
// "Just now", "5 min ago", "Yesterday", or a date. Times are milliseconds since the epoch.
QString relativeTime(qint64 time, qint64 now);
} // namespace History
