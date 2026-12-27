#pragma once
// Optional interaction modes: Screen translate (Lens-style in-place translation), Visual search
// (Circle to Search-style) and Dictation. The main window (`ui.cpp`) owns capture, settings and
// the tray; each mode lives in its own file and talks to the window only through `Modes::Host`.
//
// Protocol: the Rust controller emits {"type":"mode","mode":<id>} when a mode's action fires and
// the mode is enabled ({"type":"mode_disabled","mode":<id>} otherwise). Messages whose type starts
// with "<id>_" travel both ways: native → Rust is handled by `src/modes/<id>.rs`, Rust → native
// by `<Mode>::receive`.
#include "design.hpp"
#include <QImage>
#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QRect>
#include <QString>
#include <functional>

class QBoxLayout;
class QLabel;
class QScreen;
class QWidget;

namespace Modes {

// Services the main window provides to modes.
struct Host {
    QWidget *window = nullptr;
    // Current saved settings (the full config object).
    std::function<QJsonObject()> config;
    // Sends a message to the Rust controller.
    std::function<void(QJsonObject)> send;
    // Shows a short status/error in the translator UI (tray message when hidden).
    std::function<void(QString)> status;
    // Starts the shared screen capture pipeline (Settings → Screen text decides how). When the
    // screenshot is ready, `Modes::captured(purpose, ...)` is called instead of opening Snapshot.
    std::function<void(QString purpose)> capture;
    // Opens Snapshot over a screenshot another capture mode already froze (device pixels of
    // `screen`). A non-empty `selection` (image pixels) becomes its first translation card.
    std::function<void(QImage image, QScreen *screen, QRect selection)> snapshot;
    // Shows the translator with this source text and translates it.
    std::function<void(QString text)> translateText;
    // Dictation: as translateText, but History records the translation as dictated. Falls back
    // to translateText when unset.
    std::function<void(QString text)> translateDictated;
    // Dictation: translates `text` (spoken in `source`, or "auto") the way a selection is
    // translated, in the compact popup. Returns false when the open translator shows it instead.
    std::function<bool(QString text, QString source)> translateInPopup;
    // The translator's source language: "auto" or a language code.
    std::function<QString()> sourceLanguage;
    // Shows a finished translation (a history entry: source_text, text, source, target,
    // requested_source, requested_target, provider) in the translator without a new request.
    std::function<void(QJsonObject entry)> showTranslation;
    // Directory for temporary files; removed when the app quits.
    std::function<QString()> temporaryDirectory;
    std::function<void()> openSettings;
    // Saves an option chosen in a mode's own interface as the setting `modes.<mode>.<key>`,
    // the value Settings → Modes shows (the Search area toolbar's image search engine). It is
    // saved at once, like other remembered interface state.
    std::function<void(QString mode, QString key, QJsonValue value)> rememberOption;
    // A mode's full-screen view closed (done, Esc, an error or another mode taking over). The
    // window brings the translator back once no capture mode is left running.
    std::function<void()> ended;
};
void setHost(Host host);
const Host &host();

// Rows a mode may add to Settings → Modes. Collectors write the mode's values into the
// candidate config when the user presses Save.
struct SettingsPage {
    std::function<void(QWidget *)> addWidget;
    std::function<void(const QString &title, QWidget *field)> addField;
    std::function<void(QWidget *field, bool visible)> setRowVisible;
    std::function<QLabel *(const QString &text)> heading;
    std::function<QLabel *(const QString &text)> help;
    QList<std::function<void(QJsonObject &candidate)>> *collectors = nullptr;
    // A key goes to the core by itself and is no setting. Save hands over one that is still in its
    // field, and closing the dialog asks about it like about every other change.
    struct Draft {
        std::function<bool()> typed;
        std::function<void()> enter;
    };
    QList<Draft> *drafts = nullptr;
};

// Called by the window. `id` is "screen_translate", "visual_search", "dictate", or "scan_qr":
// Search area with a scan of the whole screen for QR codes (part of "visual_search", not a mode
// with settings of its own).
void action(const QString &id);
// The screenshot requested with `Host::capture(purpose)`: the image of `screen` (device pixels).
// Also how one capture mode hands its frozen screen to another ("snapshot" included): the
// area the user had selected there (image pixels) stays selected, so switching modes never
// drops it.
void captured(const QString &purpose, const QImage &image, QScreen *screen,
              const QRect &selection = {});
// Closes the full-screen mode overlays before a new screenshot, so they are never captured. The
// dictation pill stays. Returns true when a visible overlay was closed.
bool closeOverlays();
// Whether the full-screen view of "screen_translate" or "visual_search" is open.
bool open(const QString &id);
// Closes that view, as its button or shortcut pressed again does. Returns true when it was open.
bool close(const QString &id);
// Rust → native messages with a mode prefix. Returns true when handled.
bool receive(const QJsonObject &message);
void addSettings(const SettingsPage &page, const QJsonObject &config);
// Human-readable mode name for menus and shortcut rows.
QString title(const QString &id);
bool enabled(const QJsonObject &config, const QString &id);
// The saved shortcut of a mode or tool ("Ctrl+Alt+E"), empty when none is set.
QString shortcut(const QString &id);
// Snapshot, Translate screen and Search screen area as labeled overlay segments, with what
// each does and its shortcut in the tooltips: every overlay offers the same visible switcher.
QList<Design::OverlaySegment> captureSegments(bool area = false);
// What choosing mode `id` in the switcher does, with or without a selected `area`.
QString captureTip(const QString &id, bool area);
// Updates the switcher's tooltips once an area is selected, or no longer is.
void describeSegments(QWidget *segments, bool area);

} // namespace Modes

namespace ScreenTranslate {
void start();
// Translates `area` (image pixels) of the screenshot in place, or all of it when empty.
void captured(const QImage &image, QScreen *screen, const QRect &area = {});
// Closes the translated-screen view. Returns true when it was visible.
bool close();
bool open();
bool receive(const QJsonObject &message);
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options);
} // namespace ScreenTranslate

namespace VisualSearch {
void start();
// Opens the overlay over the screenshot; a non-empty `selection` (image pixels) is selected.
void captured(const QImage &image, QScreen *screen, const QRect &selection = {});
// Closes the selection overlay and cancels its request. Returns true when it was visible.
bool close();
bool open();
bool receive(const QJsonObject &message);
// Opens a search saved in History ({engine, url, image}): in the results panel over a new
// frozen screen, or in the browser when the panel is not available.
void reopen(const QJsonObject &saved);
// Finds the QR codes on the whole screen, on this computer: over the open overlay's frozen
// screen, or over a new one. An area selected in the overlay is scanned without asking.
void scanQr();
// Results that stepped aside when one of them went to the browser: start() and resume() bring
// them back (tray: Back to search results) until a new Search area starts.
bool resumable();
void resume();
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options);
} // namespace VisualSearch

namespace Dictation {
// Toggles recording: starts listening, or stops and transcribes.
void start();
bool receive(const QJsonObject &message);
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options);
// Adds a microphone button to a header layout. It hides itself while the mode is disabled.
void attachButton(QBoxLayout *layout, int index = -1);
} // namespace Dictation
