#pragma once
// File dialogs (Open image, Save selected area, the whisper.cpp model) that look like the
// desktop's own. The application style sheet (design.cpp) gives every widget in this process a
// transparent background and the glass theme's text color; a file dialog drawn in this process
// with those rules has black, unreadable windows and rows.
//
// On Linux the XDG Desktop Portal shows the dialog in its own process (portal.hpp), above the
// window that asked for it. Without a portal (or when it fails, or for a parent the dialog could
// end up behind), Qt's own file dialog opens in this process with a style sheet of its own that
// restores opaque, readable colors. macOS and Windows keep their native panels.
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>

class QFileDialog;
class QPalette;
class QWidget;

namespace FileChooser {
struct Filter {
    QString name;         // "Images"
    QStringList patterns; // "*.png", "*.jpg"
};
struct Request {
    bool save = false;
    QString title;
    // The first filter is selected.
    QList<Filter> filters;
    // Where the dialog starts; empty lets the desktop choose.
    QString folder;
    // When saving: the suggested file name.
    QString name;
};
// Gets the chosen local path, or an empty string when nothing was chosen.
using Done = std::function<void(const QString &path)>;

// Shows the dialog for `parent`'s window without blocking. `done` runs once on the interface
// thread, unless `parent` is destroyed first: that closes the dialog. A new request for the same
// parent closes the dialog it still has open.
void choose(QWidget *parent, const Request &request, Done done);

// Tests replace the dialogs: the hook receives every request and answers through `done`, at once
// or later. Empty (the default) shows the dialogs.
extern std::function<void(QWidget *parent, const Request &request, Done done)> present;

// Whether the portal's dialog, attached to `parent`'s window by `windowIdentifier` (empty when
// the window could not be exported), stays visible. A fullscreen or keep-above window (the
// Search area overlay) covers a dialog that is not its child as soon as it is clicked; Qt's own
// dialog is its child and stays above it.
bool portalCanParent(QWidget *parent, const QString &windowIdentifier);
// The in-process dialog used without a portal: Qt's own widgets, never the platform theme's
// (which would inherit the application style sheet), with dialogStyleSheet().
QFileDialog *fallbackDialog(QWidget *parent, const Request &request);
// Opaque backgrounds, borders and readable text for a dialog and all of its children, from the
// desktop's palette when its brightness matches the interface (light or dark), otherwise from a
// neutral palette of that brightness.
QPalette dialogPalette(bool dark);
QString dialogStyleSheet(const QPalette &palette);
} // namespace FileChooser
