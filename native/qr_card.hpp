#pragma once
// QR codes in the Search area overlay: what a found code holds, and the card that shows it. The
// Rust core finds and reads the codes on this computer (src/modes/qr.rs); this file only shows
// them. Nothing here opens, logs or stores a code: the overlay does what the user chooses on the
// card. Wi-Fi passwords and one-time password codes are masked until revealed. See
// docs/design/qr-scan.md.
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QPolygonF>
#include <QString>
#include <QUrl>
#include <QWidget>
#include <functional>

class QLabel;
class QPushButton;
class QScrollArea;
class QHBoxLayout;
class QVBoxLayout;

namespace QrCard {

struct Code {
    // "url", "wifi", "otp", "contact", "email", "phone", "sms", "uri" (a scheme that is never
    // opened) or "text".
    QString kind;
    // The whole content, for Copy.
    QString text;
    // Set for "url" only: the address Open link opens.
    QUrl url;
    QString password;
    bool secret = false;
    // {name, value} in display order; names are protocol keys such as "ssid".
    QList<QPair<QString, QString>> fields;
    // The code's corners, clockwise from its top left, in pixels of the scanned image.
    QPolygonF corners;
};
Code fromMessage(const QJsonObject &message);
// The address in `text` when a browser may open it, otherwise an invalid URL: only http and https
// with a host, and without characters that hide or reorder parts of the address.
QUrl webUrl(const QString &text);
// `text` for display: control characters and those that change the text direction are spelled out
// ("[U+202E]"), so a code cannot look like something else.
QString shown(const QString &text);

// The result card over the frozen screen: one code at a time, with arrows between several.
class Card : public QWidget {
    QList<Code> codes;
    int index = 0;
    bool revealed = false;
    int room = 0;
    QLabel *title, *position;
    QPushButton *previous, *next, *close;
    QWidget *pager, *body = nullptr, *actions = nullptr;
    QScrollArea *scroll;
    QHBoxLayout *header = nullptr;
    QVBoxLayout *column;
    void discardRows();
    void rebuild();
    void addBody(QVBoxLayout *layout, int width);
    void addActions(QWidget *row);

  protected:
    void paintEvent(QPaintEvent *) override;

  public:
    explicit Card(QWidget *parent);
    // The user's choices. `copy` gets a text and whether clipboard managers should not keep it.
    std::function<void(const QUrl &)> open;
    std::function<void(const QString &text, bool secret, const QString &done)> copy;
    std::function<void(const QString &)> translate;
    std::function<void()> dismissed;
    // Another code is shown (the arrows, or choose()).
    std::function<void()> changed;
    // Shows the first of `found`; without any the card hides and forgets the earlier codes.
    void present(const QList<Code> &found, int height);
    void choose(int code);
    int current() const { return index; }
    const QList<Code> &all() const { return codes; }
    // At most this high; the content scrolls beyond it.
    void setRoom(int height);
    // Copies the shown code's content (Ctrl+C on the card).
    void copyCurrent();
    // Focuses Copy, never Open link: Enter pressed too early must not open a link unread.
    void focusCopy();
};

} // namespace QrCard
