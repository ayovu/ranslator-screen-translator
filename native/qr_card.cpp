#include "qr_card.hpp"
#include "design.hpp"
#include "i18n.hpp"

#include <QApplication>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QTextEdit>
#include <QVBoxLayout>

namespace QrCard {
namespace {
constexpr int margin = 14, smallestWidth = 340, bodyLimit = 300;

QString kindTitle(const QString &kind) {
    if (kind == "url")
        return UiText::tr("Web link");
    if (kind == "wifi")
        return UiText::tr("Wi-Fi network");
    if (kind == "otp")
        return UiText::tr("One-time password setup");
    if (kind == "contact")
        return UiText::tr("Contact");
    if (kind == "email")
        return UiText::tr("Email");
    if (kind == "phone")
        return UiText::tr("Phone number");
    if (kind == "sms")
        return UiText::tr("Text message");
    if (kind == "uri")
        return UiText::tr("App link");
    return UiText::tr("Text");
}
QString fieldTitle(const QString &name) {
    if (name == "ssid")
        return UiText::tr("Network");
    if (name == "security")
        return UiText::tr("Security");
    if (name == "identity")
        return UiText::tr("User name");
    if (name == "hidden")
        return UiText::tr("Hidden network");
    if (name == "issuer")
        return UiText::tr("Service");
    if (name == "account")
        return UiText::tr("Account");
    if (name == "name")
        return UiText::tr("Name");
    if (name == "organization")
        return UiText::tr("Organization");
    if (name == "job")
        return UiText::tr("Job title");
    if (name == "phone")
        return UiText::tr("Phone");
    if (name == "email")
        return UiText::tr("Email");
    if (name == "website")
        return UiText::tr("Website");
    if (name == "address")
        return UiText::tr("Address");
    if (name == "note")
        return UiText::tr("Note");
    if (name == "cc")
        return UiText::tr("Copy to");
    if (name == "subject")
        return UiText::tr("Subject");
    if (name == "body")
        return UiText::tr("Message");
    return name;
}
QString fieldValue(const QString &name, const QString &value) {
    if (name == "hidden")
        return UiText::tr("Yes");
    if (name != "security")
        return value;
    if (value == "open")
        return UiText::tr("None (open network)");
    if (value == "wpa")
        return QStringLiteral("WPA/WPA2");
    if (value == "wpa3")
        return QStringLiteral("WPA3");
    if (value == "wep")
        return QStringLiteral("WEP");
    if (value == "eap")
        return QStringLiteral("WPA Enterprise (EAP)");
    return UiText::tr("Password");
}

// A value that wraps anywhere, so a long address shows completely. Its text can be selected.
class Value : public QTextEdit {
  public:
    Value(const QString &text, int width, bool address = false, bool strong = false) {
        setReadOnly(true);
        setFrameShape(QFrame::NoFrame);
        setFocusPolicy(Qt::ClickFocus);
        setContextMenuPolicy(Qt::NoContextMenu);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        setStyleSheet(QString("QTextEdit { background: transparent; border: none; padding: 0; "
                              "color: %1; font-size: %2px; font-weight: %3; }")
                          .arg(Design::theme().ink().name())
                          .arg(strong ? 16 : 13)
                          .arg(strong ? 600 : 400));
        viewport()->setAutoFillBackground(false);
        document()->setDocumentMargin(0);
        if (address) {
            // An address reads from left to right whatever its letters are.
            auto option = document()->defaultTextOption();
            option.setTextDirection(Qt::LeftToRight);
            document()->setDefaultTextOption(option);
        }
        setPlainText(text);
        ensurePolished();
        document()->setDefaultFont(font());
        document()->setTextWidth(width);
        setFixedSize(width, qCeil(document()->size().height()));
    }
};
QLabel *caption(const QString &text, int width) {
    auto *label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setStyleSheet(
        QString("color: %1; font-size: 12px;").arg(Design::theme().secondary().name()));
    label->ensurePolished();
    label->setFixedWidth(width);
    label->setFixedHeight(label->heightForWidth(width));
    return label;
}
QPushButton *tagged(QPushButton *button, const QString &name) {
    button->setProperty("qrAction", name);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}
} // namespace

QUrl webUrl(const QString &text) {
    const auto address = text.trimmed();
    for (const uint point : address.toUcs4()) {
        const auto category = QChar::category(point);
        if (category == QChar::Other_Control || category == QChar::Other_Format ||
            QChar::isSpace(point) || point == '\\')
            return {};
    }
    const QUrl url(address);
    const auto scheme = url.scheme();
    if (!url.isValid() || url.host().isEmpty() || (scheme != "http" && scheme != "https"))
        return {};
    return url;
}
QString shown(const QString &text) {
    QString result;
    result.reserve(text.size());
    const QString lines = QString(text).replace("\r\n", "\n");
    for (const QChar character : lines) {
        const auto code = character.unicode();
        const bool direction =
            (code >= 0x202a && code <= 0x202e) || (code >= 0x2066 && code <= 0x2069);
        const bool control =
            character.category() == QChar::Other_Control && character != '\n' && character != '\t';
        if (direction || control)
            result += QString("[U+%1]").arg(uint(code), 4, 16, QChar('0')).toUpper();
        else
            result += character;
    }
    return result;
}
Code fromMessage(const QJsonObject &message) {
    Code code;
    code.kind = message["kind"].toString("text");
    code.text = message["text"].toString();
    code.password = message["password"].toString();
    code.secret = message["secret"].toBool();
    if (code.kind == "url") {
        code.url = webUrl(message["url"].toString());
        // What this side would not open is only text.
        if (code.url.isEmpty())
            code.kind = "text";
    }
    for (const auto &item : message["fields"].toArray())
        code.fields.append(
            {item.toObject()["name"].toString(), item.toObject()["value"].toString()});
    for (const auto &item : message["corners"].toArray())
        code.corners << QPointF(item.toArray().at(0).toDouble(), item.toArray().at(1).toDouble());
    return code;
}

Card::Card(QWidget *parent) : QWidget(parent) {
    setObjectName("qrCard");
    // Presses on the card never start a selection or close the overlay behind it.
    setAttribute(Qt::WA_NoMousePropagation);
    setCursor(Qt::ArrowCursor);
    setFocusPolicy(Qt::ClickFocus);
    Design::addOverlayShadow(this);
    column = new QVBoxLayout(this);
    column->setContentsMargins(margin, 8, margin, 12);
    column->setSpacing(8);
    header = new QHBoxLayout;
    header->setSpacing(2);
    title = new QLabel;
    title->setObjectName("qrCardTitle");
    title->setTextFormat(Qt::PlainText);
    header->addWidget(title, 1);
    pager = new QWidget;
    pager->setObjectName("qrCardPager");
    auto *pages = new QHBoxLayout(pager);
    pages->setContentsMargins(0, 0, 0, 0);
    pages->setSpacing(2);
    previous = tagged(Design::overlayTool("back", UiText::tr("Previous code"), {}), "previous");
    next = tagged(Design::overlayTool("arrow", UiText::tr("Next code"), {}), "next");
    position = new QLabel;
    position->setObjectName("qrCardPosition");
    position->setAlignment(Qt::AlignCenter);
    pages->addWidget(previous);
    pages->addWidget(position);
    pages->addWidget(next);
    header->addWidget(pager);
    close = tagged(
        Design::overlayTool("close", UiText::tr("Close the QR code"), UiText::tr("Close (Esc)")),
        "close");
    header->addWidget(close);
    column->addLayout(header);
    scroll = new QScrollArea;
    scroll->setObjectName("qrCardScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFocusPolicy(Qt::NoFocus);
    column->addWidget(scroll);
    connect(previous, &QPushButton::clicked, this, [this] { choose(index - 1); });
    connect(next, &QPushButton::clicked, this, [this] { choose(index + 1); });
    connect(close, &QPushButton::clicked, this, [this] {
        if (dismissed)
            dismissed();
    });
    hide();
}
void Card::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    Design::paintOverlayMaterial(p, rect(), 18, 1);
}
void Card::present(const QList<Code> &found, int height) {
    codes = found;
    index = 0;
    revealed = false;
    room = height;
    if (codes.isEmpty()) {
        // Nothing of an earlier code stays in the hidden card.
        discardRows();
        hide();
        return;
    }
    rebuild();
    setVisible(true);
    raise();
}
void Card::choose(int code) {
    if (codes.isEmpty())
        return;
    index = (code + int(codes.size())) % int(codes.size());
    revealed = false;
    rebuild();
    setVisible(true);
    raise();
    if (changed)
        changed();
}
void Card::setRoom(int height) {
    if (codes.isEmpty() || room == height)
        return;
    room = height;
    rebuild();
}
void Card::copyCurrent() {
    if (codes.isEmpty() || !copy)
        return;
    const auto &code = codes[index];
    copy(code.text, code.secret, UiText::tr("Copied"));
}
void Card::focusCopy() {
    for (const QString name : {"copy-password", "copy"})
        for (auto *button : findChildren<QPushButton *>())
            if (button->property("qrAction") == name)
                return button->setFocus();
}
// Until they are deleted, the old rows are not found as the card's own any more.
void Card::discardRows() {
    if (auto *old = scroll->takeWidget()) {
        old->hide();
        old->deleteLater();
    }
    if (actions) {
        actions->hide();
        column->removeWidget(actions);
        actions->setObjectName({});
        for (auto *button : actions->findChildren<QPushButton *>())
            button->setProperty("qrAction", {});
        actions->deleteLater();
    }
    body = actions = nullptr;
}
void Card::rebuild() {
    // The keyboard stays on the same control when its row is built again (Reveal).
    const auto *focus = QApplication::focusWidget();
    const QString focused =
        focus && isAncestorOf(focus) ? focus->property("qrAction").toString() : QString();
    const auto &code = codes[index];
    const auto &theme = Design::theme();
    title->setText(kindTitle(code.kind));
    title->setStyleSheet(
        QString("color: %1; font-size: 14px; font-weight: 600;").arg(theme.ink().name()));
    pager->setVisible(codes.size() > 1);
    position->setText(UiText::tr("%1 of %2").arg(index + 1).arg(codes.size()));
    position->setStyleSheet(QString("color: %1; font-size: 12px;").arg(theme.secondary().name()));
    // "Web link, 1 of 3": what a screen reader says for the card.
    setAccessibleName(UiText::tr("QR code: %1").arg(title->text()) +
                      (codes.size() > 1 ? ", " + position->text() : QString()));

    // A button that is clicked right now is deleted once its click is over.
    discardRows();
    actions = new QWidget(this);
    actions->setObjectName("qrCardActions");
    addActions(actions);
    actions->ensurePolished();
    // The longest title and the pager fit side by side in every language.
    title->ensurePolished();
    position->ensurePolished();
    header->invalidate();
    const int width = qMax(
        smallestWidth, qMax(actions->sizeHint().width(), header->sizeHint().width()) + 2 * margin);
    const int inner = width - 2 * margin;

    body = new QWidget;
    body->setObjectName("qrCardBody");
    auto *layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    // Room for the scroll bar beside the text.
    addBody(layout, inner - 10);
    body->setFixedWidth(inner - 8);
    // Exactly as high as its rows; adjustSize() has a minimum for a widget without a parent.
    layout->activate();
    body->setFixedHeight(layout->totalMinimumSize().height());
    scroll->setWidget(body);
    const int chrome = 8 + Design::overlayControl + 8 + 8 + Design::overlayControl + 12;
    const int height = qMin(body->height(), qBound(40, room - chrome, bodyLimit));
    scroll->setFixedSize(inner, height);
    column->addWidget(actions);
    column->activate();
    setFixedWidth(width);
    setFixedHeight(chrome + height);
    body->show();
    actions->show();
    if (!focused.isEmpty())
        for (auto *button : findChildren<QPushButton *>())
            if (button->property("qrAction") == focused)
                button->setFocus();
}
void Card::addBody(QVBoxLayout *layout, int width) {
    const auto &code = codes[index];
    const auto add = [layout](QWidget *widget, const QString &name) {
        widget->setObjectName(name);
        layout->addWidget(widget);
    };
    // A value that is masked until the eye button reveals it.
    const auto addMasked = [&](const QString &name, const QString &value, bool address) {
        layout->addWidget(caption(name, width));
        auto *row = new QWidget;
        auto *line = new QHBoxLayout(row);
        line->setContentsMargins(0, 0, 0, 0);
        line->setSpacing(6);
        const int left = width - Design::overlayControl - 6;
        QWidget *field;
        if (revealed) {
            field = new Value(shown(value), left, address);
        } else {
            // Always as many dots, so they do not tell the length.
            auto *dots = new QLabel(QString(10, QChar(0x2022)));
            dots->setStyleSheet(
                QString("color: %1; font-size: 14px;").arg(Design::theme().ink().name()));
            dots->setAccessibleName(UiText::tr("%1, hidden").arg(name));
            dots->setFixedWidth(left);
            field = dots;
        }
        field->setObjectName("qrCardSecret");
        line->addWidget(field);
        auto *reveal =
            tagged(Design::overlayTool(revealed ? "eye-off" : "eye",
                                       revealed ? UiText::tr("Hide") : UiText::tr("Show"), {}),
                   "reveal");
        line->addWidget(reveal, 0, Qt::AlignTop);
        connect(reveal, &QPushButton::clicked, this, [this] {
            revealed = !revealed;
            rebuild();
            if (changed)
                changed();
        });
        layout->addWidget(row);
    };
    if (code.kind == "url") {
        // The site first and in full: it is what decides whether to trust the link. Taken from
        // the address that would be opened, not from the text.
        const auto host = code.url.host(QUrl::PrettyDecoded);
        const auto ascii = code.url.host(QUrl::FullyEncoded);
        add(new Value(shown(host), width, true, true), "qrCardHost");
        // A name in other letters can imitate a known site; its registered form cannot.
        if (ascii != host)
            add(new Value(ascii, width, true), "qrCardAsciiHost");
        add(new Value(shown(code.text.trimmed()), width, true), "qrCardText");
        return;
    }
    if (code.fields.isEmpty() && code.kind != "otp") {
        add(new Value(shown(code.text), width), "qrCardText");
        if (code.kind == "uri")
            layout->addWidget(
                caption(UiText::tr("Only web links can be opened from here."), width));
        return;
    }
    for (const auto &[name, value] : code.fields) {
        layout->addWidget(caption(fieldTitle(name), width));
        auto *field = new Value(shown(fieldValue(name, value)), width);
        field->setObjectName("qrCardField_" + name);
        field->setAccessibleName(fieldTitle(name));
        layout->addWidget(field);
    }
    if (code.kind == "wifi" && !code.password.isEmpty())
        addMasked(UiText::tr("Password"), code.password, false);
    if (code.kind == "otp") {
        addMasked(UiText::tr("Secret code"), code.text, true);
        layout->addWidget(caption(
            UiText::tr("Anyone who has this code can create your one-time passwords."), width));
    }
}
void Card::addActions(QWidget *row) {
    const auto code = codes[index];
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    const auto addCopy = [&](bool primary, const QString &label, const QString &tip,
                             const QString &name, const QString &text, const QString &done) {
        auto *button = tagged(primary ? Design::overlayPrimary("copy", {label})
                                      : Design::overlayAction("copy", label, tip),
                              name);
        button->setToolTip(tip);
        button->setAccessibleName(tip);
        layout->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, text, secret = code.secret, done] {
            if (copy)
                copy(text, secret, done);
        });
    };
    if (code.kind == "url") {
        auto *button = tagged(Design::overlayPrimary("browser", {UiText::tr("Open link")}), "open");
        button->setAccessibleName(button->text());
        button->setToolTip(UiText::tr("Open %1 in your browser").arg(shown(code.url.host())));
        layout->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, url = code.url] {
            if (open)
                open(url);
        });
        addCopy(false, UiText::tr("Copy"), UiText::tr("Copy the link"), "copy", code.text.trimmed(),
                UiText::tr("Link copied"));
    } else if (code.kind == "wifi") {
        if (!code.password.isEmpty())
            addCopy(true, UiText::tr("Copy password"), UiText::tr("Copy the Wi-Fi password"),
                    "copy-password", code.password, UiText::tr("Password copied"));
        addCopy(code.password.isEmpty(), UiText::tr("Copy code"),
                UiText::tr("Copy the whole content of the QR code"), "copy", code.text,
                UiText::tr("Copied"));
    } else if (code.kind == "text" || code.kind == "uri") {
        auto *button =
            tagged(Design::overlayPrimary("language", {UiText::tr("Translate")}), "translate");
        button->setAccessibleName(UiText::tr("Translate the text of the QR code"));
        button->setToolTip(UiText::tr("Translate the text of the QR code"));
        layout->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, text = code.text] {
            if (translate)
                translate(text);
        });
        addCopy(false, UiText::tr("Copy"), UiText::tr("Copy the whole content of the QR code"),
                "copy", code.text, UiText::tr("Copied"));
    } else {
        // A code with just a number or an address is copied as that, without its "tel:".
        const bool single = (code.kind == "phone" || code.kind == "email") &&
                            code.fields.size() == 1 && !code.fields.first().second.isEmpty();
        addCopy(true, UiText::tr("Copy"),
                single && code.kind == "phone" ? UiText::tr("Copy the phone number")
                : single ? UiText::tr("Copy the email address")
                         : UiText::tr("Copy the whole content of the QR code"),
                "copy", single ? code.fields.first().second : code.text, UiText::tr("Copied"));
    }
    layout->addStretch();
}
} // namespace QrCard
