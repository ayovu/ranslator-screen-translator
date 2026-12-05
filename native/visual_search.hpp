#pragma once
// Visual search internals shared with the interaction tests. The mode contract is in modes.hpp.
#include "modes.hpp"
#include <QUrl>
#include <functional>

class QWidget;

namespace VisualSearch {
// Opens a results page in the default browser. Tests replace it so no browser starts.
extern std::function<bool(const QUrl &)> openUrl;
// Asks where to save the selected area; an empty result cancels. Tests replace the dialog.
extern std::function<QString(QWidget *parent, const QString &suggested)> savePath;
// The selection overlay while it is open.
QWidget *overlay();
} // namespace VisualSearch
