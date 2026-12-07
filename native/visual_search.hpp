#pragma once
// Visual search internals shared with the interaction tests. The mode contract is in modes.hpp.
#include "modes.hpp"
#include <QUrl>
#include <functional>

class QWidget;

namespace VisualSearch {
// Opens a results page in the default browser. Tests replace it so no browser starts.
extern std::function<bool(const QUrl &)> openUrl;
// The selection overlay while it is open.
QWidget *overlay();
} // namespace VisualSearch
