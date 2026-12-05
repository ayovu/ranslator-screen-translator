#include "dictionary.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"

#include <QtWidgets>

namespace {

// Chips wrap onto as many lines as the width needs; the card reports the resulting height.
class FlowLayout : public QLayout {
    QList<QLayoutItem *> items;
    int gap;

    int arrange(const QRect &rect, bool apply) const {
        int x = rect.x(), y = rect.y(), line = 0;
        for (auto *item : items) {
            const auto hint = item->sizeHint();
            const int width = qMin(hint.width(), qMax(1, rect.width()));
            if (x > rect.x() && x + width > rect.x() + rect.width()) {
                x = rect.x();
                y += line + gap;
                line = 0;
            }
            if (apply)
                item->setGeometry(QRect(x, y, width, hint.height()));
            x += width + gap;
            line = qMax(line, hint.height());
        }
        return y + line - rect.y();
    }

  public:
    FlowLayout(QWidget *parent, int spacing) : QLayout(parent), gap(spacing) {
        setContentsMargins(0, 0, 0, 0);
    }
    ~FlowLayout() override {
        while (auto *item = FlowLayout::takeAt(0))
            delete item;
    }
    void addItem(QLayoutItem *item) override { items.append(item); }
    int count() const override { return int(items.size()); }
    QLayoutItem *itemAt(int index) const override { return items.value(index); }
    QLayoutItem *takeAt(int index) override {
        return index >= 0 && index < items.size() ? items.takeAt(index) : nullptr;
    }
    Qt::Orientations expandingDirections() const override { return {}; }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return arrange({0, 0, width, 0}, false); }
    void setGeometry(const QRect &rect) override {
        QLayout::setGeometry(rect);
        arrange(rect, true);
    }
    QSize sizeHint() const override { return minimumSize(); }
    QSize minimumSize() const override {
        QSize size;
        for (auto *item : items)
            size = size.expandedTo(
                QSize(qMin(item->sizeHint().width(), 160), item->sizeHint().height()));
        return size;
    }
};

QColor withAlpha(QColor color, int alpha) {
    color.setAlpha(alpha);
    return color;
}

// One alternative translation: a frequency meter, the word (with its article, if any) and the
// source words it translates back to.
class Chip : public QAbstractButton {
    QTimer feedback;
    bool copied = false;

    QFont reverseFont() const {
        auto small = font();
        small.setPixelSize(compact ? 11 : 12);
        return small;
    }
    int padding() const { return compact ? 9 : 11; }
    int meterWidth() const { return frequency > 0 ? 14 : 0; }

  public:
    QString word, article, reverse;
    int frequency = 0; // 0 unknown, 1 rare, 2 uncommon, 3 common
    bool current = false, compact = false;
    std::function<void()> use;

    explicit Chip(QWidget *parent = nullptr) : QAbstractButton(parent) {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
        feedback.setSingleShot(true);
        feedback.setInterval(1100);
        connect(&feedback, &QTimer::timeout, this, [this] {
            copied = false;
            update();
        });
        connect(this, &QAbstractButton::clicked, this, [this] {
            QApplication::clipboard()->setText(word);
            copied = true;
            feedback.start();
            update();
        });
    }
    void describe() {
        static const QStringList levels{QString(), UiText::tr("Rare"), UiText::tr("Uncommon"),
                                        UiText::tr("Common")};
        setAccessibleName(article.isEmpty() ? word : article + ' ' + word);
        QStringList details;
        if (!reverse.isEmpty())
            details << UiText::tr("Also means %1").arg(reverse);
        if (frequency > 0)
            details << levels[frequency];
        setAccessibleDescription(details.join(QStringLiteral(". ")));
        setToolTip((details.isEmpty() ? QString() : details.join(QStringLiteral(" · ")) + '\n') +
                   UiText::tr("Click to copy · Double-click to use as the translation"));
    }
    QSize sizeHint() const override {
        // The style sheet sets the font size when the chip is polished.
        const_cast<Chip *>(this)->ensurePolished();
        const QFontMetrics metrics(font()), small(reverseFont());
        // Rounded advances can be a fraction short of the laid-out text, which would elide it.
        int width = padding() * 2 + meterWidth() + metrics.horizontalAdvance(word) + 2;
        if (!article.isEmpty())
            width += small.horizontalAdvance(article) + 5;
        const auto tail = copied ? UiText::tr("Copied") : reverse;
        if (!tail.isEmpty())
            width += 8 + small.horizontalAdvance(tail) + 2;
        return {width, compact ? 24 : 27};
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        const QRectF body = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        QColor fill = theme.dark ? QColor(255, 255, 255, 17) : QColor(255, 255, 255, 165);
        QColor edge = theme.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 22);
        if (current) {
            fill = withAlpha(theme.accent, theme.dark ? 58 : 34);
            edge = withAlpha(theme.accent, theme.dark ? 150 : 120);
        } else if (isDown() || underMouse()) {
            fill = theme.dark ? QColor(255, 255, 255, 34) : QColor(255, 255, 255, 235);
            edge = withAlpha(theme.accent, 110);
        }
        if (hasFocus() && focusPolicy() != Qt::NoFocus && !underMouse())
            edge = withAlpha(theme.accent, 220);
        if (theme.highContrast)
            edge = theme.ink();
        p.setPen(QPen(edge, 1));
        p.setBrush(fill);
        p.drawRoundedRect(body, body.height() / 2, body.height() / 2);

        qreal x = padding();
        const qreal middle = height() / 2.0;
        if (frequency > 0) {
            // Three ascending bars, filled up to the term's frequency.
            for (int bar = 0; bar < 3; ++bar) {
                const qreal barHeight = 4 + bar * 2.5;
                p.setPen(Qt::NoPen);
                p.setBrush(withAlpha(current ? theme.accent : theme.ink(),
                                     bar < frequency ? (theme.dark ? 190 : 150) : 38));
                p.drawRoundedRect(QRectF(x + bar * 3.5, middle + 4.5 - barHeight, 2, barHeight), 1,
                                  1);
            }
            x += meterWidth();
        }
        const QFontMetrics metrics(font());
        const auto small = reverseFont();
        const QFontMetrics smallMetrics(small);
        const qreal right = width() - padding();
        if (!article.isEmpty()) {
            p.setFont(small);
            p.setPen(theme.secondary());
            p.drawText(QRectF(x, 0, right - x, height()), Qt::AlignVCenter | Qt::AlignLeft,
                       article);
            x += smallMetrics.horizontalAdvance(article) + 5;
        }
        p.setFont(font());
        p.setPen(theme.ink());
        const auto shown = metrics.elidedText(word, Qt::ElideRight, int(right - x));
        p.drawText(QRectF(x, 0, right - x, height()), Qt::AlignVCenter | Qt::AlignLeft, shown);
        x += metrics.horizontalAdvance(shown) + 10;
        const auto tail = copied ? UiText::tr("Copied") : reverse;
        if (!tail.isEmpty() && right - x > 12) {
            p.setFont(small);
            p.setPen(copied ? theme.accent : theme.secondary());
            p.drawText(QRectF(x, 0, right - x, height()), Qt::AlignVCenter | Qt::AlignLeft,
                       smallMetrics.elidedText(tail, Qt::ElideRight, int(right - x)));
        }
    }
    void mouseDoubleClickEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton && use)
            use();
    }
    void keyPressEvent(QKeyEvent *event) override {
        if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) && use) {
            use();
            return;
        }
        QAbstractButton::keyPressEvent(event);
    }
};

// "More meanings · noun, verb" with a chevron that turns when open.
class Expander : public QAbstractButton {
  public:
    QString summary;
    explicit Expander(QWidget *parent = nullptr) : QAbstractButton(parent) {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setObjectName("dictionaryExpander");
        setText(UiText::tr("More meanings"));
        setAccessibleName(text());
        setFixedHeight(24);
    }
    QSize sizeHint() const override { return {200, 24}; }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        const QColor ink = underMouse() || hasFocus() ? theme.ink() : theme.secondary();
        // Chevron: right when closed, down when open.
        p.setPen(QPen(ink, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        const QPointF c(5, height() / 2.0);
        QPainterPath chevron;
        if (isChecked()) {
            chevron.moveTo(c + QPointF(-3.5, -2));
            chevron.lineTo(c + QPointF(0, 1.8));
            chevron.lineTo(c + QPointF(3.5, -2));
        } else {
            chevron.moveTo(c + QPointF(-1.8, -3.5));
            chevron.lineTo(c + QPointF(2, 0));
            chevron.lineTo(c + QPointF(-1.8, 3.5));
        }
        p.drawPath(chevron);
        auto bold = font();
        bold.setPixelSize(12);
        bold.setWeight(QFont::DemiBold);
        p.setFont(bold);
        p.setPen(ink);
        const QRectF area(16, 0, width() - 16, height());
        p.drawText(area, Qt::AlignVCenter | Qt::AlignLeft, text());
        const int used = QFontMetrics(bold).horizontalAdvance(text());
        if (!summary.isEmpty()) {
            auto plain = bold;
            plain.setWeight(QFont::Normal);
            p.setFont(plain);
            p.setPen(theme.secondary());
            const QFontMetrics metrics(plain);
            p.drawText(area.adjusted(used + 6, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft,
                       metrics.elidedText(QStringLiteral("· ") + summary, Qt::ElideRight,
                                          int(area.width()) - used - 6));
        }
    }
};

class Card;
struct State {
    QString request, translation;
    QList<QPointer<Card>> cards;
};
State &state() {
    static State value;
    return value;
}
void useTranslation(const QString &word);

class Card : public QWidget {
    QScrollArea *scroll;
    QWidget *content = nullptr;
    Expander *expander = nullptr;
    QJsonObject entry;
    int grown = 0, lastWidth = -1, editorMinimum = -1;

    int top() const { return compact ? 0 : 9; }
    int contentHeight() const {
        if (!content)
            return 0;
        const int width = qMax(120, (compact ? this->width() : scroll->viewport()->width()));
        return content->hasHeightForWidth() ? content->heightForWidth(width)
                                            : content->sizeHint().height();
    }
    void growWindow(int delta) {
        if (!delta || !grow)
            return;
        grow(delta);
        grown += delta;
        // Keep a grown popup on its screen.
        auto *window = this->window();
        if (auto *screen = window->screen(); screen && window->isVisible()) {
            const auto area = screen->availableGeometry();
            if (window->frameGeometry().bottom() > area.bottom())
                window->move(window->x(), qMax(area.top(), area.bottom() - window->height()));
        }
    }

  public:
    const bool compact;
    QPointer<QPlainTextEdit> editor;
    std::function<void(int)> grow;

    Card(bool compactCard, QPlainTextEdit *translation)
        : compact(compactCard), editor(translation) {
        setObjectName(compact ? "dictionaryCompact" : "dictionaryCard");
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, top(), 0, 0);
        layout->setSpacing(6);
        if (compact) {
            expander = new Expander;
            layout->addWidget(expander);
            connect(expander, &QAbstractButton::toggled, this,
                    [this](bool open) { setOpen(open); });
        }
        scroll = new QScrollArea;
        scroll->setObjectName("dictionaryScroll");
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->viewport()->setAutoFillBackground(false);
        layout->addWidget(scroll);
        scroll->setVisible(!compact);
        setSizePolicy(QSizePolicy::Preferred,
                      compact ? QSizePolicy::Fixed : QSizePolicy::Preferred);
        hide();
    }
    QSize sizeHint() const override {
        if (compact)
            return QWidget::sizeHint();
        // As tall as the entry, up to most of the pane; the rest scrolls. A word's translation
        // needs a line or two, so the card takes the room before the translation grows.
        const int cap = parentWidget() ? qMax(160, parentWidget()->height() * 3 / 5) : 260;
        return {QWidget::sizeHint().width(), top() + qMin(contentHeight() + 2, cap)};
    }
    QSize minimumSizeHint() const override {
        if (compact)
            return QWidget::minimumSizeHint();
        return {0, top() + qMin(contentHeight() + 2, 96)};
    }
    // While the card is shown, the translation above it keeps only the height its text needs,
    // so the alternatives get the room. Hiding the card restores the editor's own limits.
    void fitEditor(bool fit) {
        if (compact || !editor)
            return;
        if (!fit) {
            if (editorMinimum >= 0) {
                editor->setMinimumHeight(editorMinimum);
                editor->setMaximumHeight(QWIDGETSIZE_MAX);
                editorMinimum = -1;
            }
            return;
        }
        if (editorMinimum < 0)
            editorMinimum = editor->minimumHeight();
        const auto metrics = editor->fontMetrics();
        const int width = qMax(120, editor->viewport()->width() - 8);
        const int text =
            metrics.boundingRect(QRect(0, 0, width, 4000), Qt::TextWordWrap, editor->toPlainText())
                .height();
        const int needed = text + int(editor->document()->documentMargin() * 2) + 14;
        const int least = qMin(metrics.lineSpacing() + 24, editorMinimum);
        editor->setMinimumHeight(qBound(least, needed, qMax(least, editorMinimum)));
        editor->setMaximumHeight(qMax(editor->minimumHeight(), needed));
    }
    void dismiss() {
        entry = {};
        if (expander && expander->isChecked()) {
            const QSignalBlocker block(expander);
            expander->setChecked(false);
            scroll->hide();
        }
        grown = 0; // The popup sizes itself for the next translation.
        fitEditor(false);
        hide();
    }
    void present(const QJsonObject &value) {
        entry = value;
        rebuild();
        show();
        if (compact) {
            QStringList parts;
            for (const auto &group : entry["groups"].toArray())
                parts << Dictionary::partOfSpeech(group.toObject()["pos"].toString());
            if (parts.isEmpty())
                parts << UiText::tr("definitions");
            parts.removeDuplicates();
            expander->summary = parts.mid(0, 3).join(QStringLiteral(", "));
            expander->update();
            growWindow(expander->height() + 12);
        } else {
            fitEditor(true);
            updateGeometry();
            Design::fadeIn(this);
        }
    }
    void markCurrent() {
        if (!content)
            return;
        const auto current = state().translation.trimmed();
        for (auto *button : content->findChildren<QAbstractButton *>()) {
            if (auto *chip = dynamic_cast<Chip *>(button)) {
                chip->current = chip->word.compare(current, Qt::CaseInsensitive) == 0;
                chip->update();
            }
        }
    }
    void setOpen(bool open) {
        if (open == scroll->isVisible())
            return;
        if (open) {
            const int height = qMin(contentHeight() + 2, 236);
            scroll->setFixedHeight(height);
            scroll->show();
            growWindow(height + 6);
        } else {
            const int height = scroll->height();
            scroll->hide();
            growWindow(-(height + 6));
        }
    }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        if (event->size().width() != lastWidth) {
            lastWidth = event->size().width();
            if (!compact)
                QTimer::singleShot(0, this, [this] { updateGeometry(); });
        }
    }
    void paintEvent(QPaintEvent *) override {
        if (compact)
            return;
        // A hairline separates the card from the translation above it.
        QPainter p(this);
        p.setPen(QPen(withAlpha(Design::theme().secondary(), Design::theme().dark ? 60 : 45), 1));
        p.drawLine(QPointF(0, 0.5), QPointF(width() - 12, 0.5));
    }

  private:
    void rebuild() {
        delete content;
        content = new QWidget;
        content->setObjectName("dictionaryContent");
        auto *rows = new QVBoxLayout(content);
        rows->setContentsMargins(0, compact ? 2 : 4, compact ? 4 : 8, 4);
        rows->setSpacing(compact ? 5 : 6);
        const auto source = entry["source"].toString(), target = entry["target"].toString();

        const auto transliteration = entry["transliteration"].toString();
        if (!transliteration.isEmpty()) {
            auto *line = new QHBoxLayout;
            line->setSpacing(8);
            auto *word = new QLabel(entry["word"].toString());
            word->setObjectName("dictionaryWord");
            word->setTextFormat(Qt::PlainText);
            auto font = Design::textFont(word->font(), source);
            font.setWeight(QFont::DemiBold);
            word->setFont(font);
            auto *reading = new QLabel(transliteration);
            reading->setObjectName("muted");
            reading->setTextFormat(Qt::PlainText);
            reading->setAccessibleName(UiText::tr("Transliteration: %1").arg(transliteration));
            reading->setTextInteractionFlags(Qt::TextSelectableByMouse);
            line->addWidget(word);
            line->addWidget(reading);
            line->addStretch();
            rows->addLayout(line);
        }

        const auto groups = entry["groups"].toArray();
        const int maxGroups = compact ? 3 : 4, maxTerms = compact ? 6 : 8;
        const auto looked = entry["word"].toString();
        for (int index = 0; index < qMin(int(groups.size()), maxGroups); ++index) {
            const auto group = groups[index].toObject();
            auto *heading = new QLabel(Dictionary::partOfSpeech(group["pos"].toString()).toUpper());
            heading->setObjectName("eyebrow");
            heading->setTextFormat(Qt::PlainText);
            if (index > 0)
                rows->addSpacing(compact ? 2 : 4);
            rows->addWidget(heading);
            auto *flow = new QWidget;
            flow->setObjectName("dictionaryTerms");
            auto *chips = new FlowLayout(flow, 6);
            const auto terms = group["terms"].toArray();
            double best = 0;
            for (const auto &term : terms)
                best = qMax(best, term.toObject()["score"].toDouble());
            for (int t = 0; t < qMin(int(terms.size()), maxTerms); ++t) {
                const auto term = terms[t].toObject();
                auto *chip = new Chip;
                chip->compact = compact;
                chip->word = term["word"].toString();
                chip->article = term["article"].toString();
                chip->setFont(Design::textFont(chip->font(), target));
                QStringList reverse;
                for (const auto &back : term["reverse"].toArray())
                    if (back.toString().compare(looked, Qt::CaseInsensitive) != 0 &&
                        reverse.size() < (compact ? 2 : 3))
                        reverse << back.toString();
                chip->reverse = reverse.join(QStringLiteral(", "));
                const double ratio = best > 0 ? term["score"].toDouble() / best : 0;
                chip->frequency = best <= 0 ? 0 : ratio >= 0.3 ? 3 : ratio >= 0.03 ? 2 : 1;
                chip->describe();
                const auto word = chip->word;
                chip->use = [word] { useTranslation(word); };
                chips->addWidget(chip);
            }
            rows->addWidget(flow);
        }

        const auto definitions = entry["definitions"].toArray();
        if (!definitions.isEmpty()) {
            rows->addSpacing(compact ? 2 : 4);
            auto *heading = new QLabel(UiText::tr("Definitions").toUpper());
            heading->setObjectName("eyebrow");
            rows->addWidget(heading);
            const int shown = qMin(int(definitions.size()), compact ? 1 : 2);
            // Name the part of speech only when the shown definitions differ in it.
            QStringList parts;
            for (int d = 0; d < shown; ++d)
                parts << definitions[d].toObject()["pos"].toString();
            parts.removeDuplicates();
            for (int d = 0; d < shown; ++d) {
                const auto definition = definitions[d].toObject();
                auto text = definition["text"].toString();
                if (parts.size() > 1)
                    text = Dictionary::partOfSpeech(definition["pos"].toString()) +
                           QStringLiteral(" · ") + text;
                auto *meaning = new QLabel(text);
                meaning->setObjectName("dictionaryDefinition");
                meaning->setTextFormat(Qt::PlainText);
                meaning->setWordWrap(true);
                meaning->setTextInteractionFlags(Qt::TextSelectableByMouse);
                meaning->setFont(Design::textFont(meaning->font(), source));
                rows->addWidget(meaning);
                const auto example = definition["example"].toString();
                if (!example.isEmpty()) {
                    auto *sample = new QLabel(QStringLiteral("“%1”").arg(example));
                    sample->setObjectName("muted");
                    sample->setProperty("dictionaryExample", true);
                    sample->setTextFormat(Qt::PlainText);
                    sample->setWordWrap(true);
                    sample->setTextInteractionFlags(Qt::TextSelectableByMouse);
                    auto font = Design::textFont(sample->font(), source);
                    font.setItalic(true);
                    sample->setFont(font);
                    rows->addWidget(sample);
                }
            }
        }
        rows->addStretch();
        scroll->setWidget(content);
        markCurrent();
        lastWidth = -1;
    }
};

void useTranslation(const QString &word) {
    auto &current = state();
    const auto previous = current.translation.trimmed();
    for (const auto &card : std::as_const(current.cards)) {
        if (card && card->editor && card->editor->toPlainText().trimmed() == previous)
            card->editor->setPlainText(word);
    }
    current.translation = word;
    for (const auto &card : std::as_const(current.cards))
        if (card && !card->isHidden()) {
            card->markCurrent();
            card->fitEditor(true);
        }
}

void dismissAll() {
    for (const auto &card : std::as_const(state().cards))
        if (card)
            card->dismiss();
}

Card *addCard(QBoxLayout *layout, QPlainTextEdit *translation, bool compact) {
    auto *card = new Card(compact, translation);
    const int index = layout->indexOf(translation);
    layout->insertWidget(index < 0 ? -1 : index + 1, card);
    auto &cards = state().cards;
    cards.removeAll(nullptr);
    cards.append(card);
    return card;
}

} // namespace

namespace Dictionary {

void attach(QBoxLayout *layout, QPlainTextEdit *translation) {
    addCard(layout, translation, false);
}

void attachCompact(QBoxLayout *layout, QPlainTextEdit *translation, std::function<void(int)> grow) {
    addCard(layout, translation, true)->grow = std::move(grow);
}

bool receive(const QJsonObject &message) {
    const auto type = message["type"].toString();
    auto &current = state();
    if (type == "dictionary_entry") {
        const auto request = message["request_id"].toString();
        if (request.isEmpty() || request != current.request)
            return true;
        const auto shown = current.translation.trimmed();
        for (const auto &card : std::as_const(current.cards))
            if (card && card->editor && card->editor->toPlainText().trimmed() == shown)
                card->present(message);
        return true;
    }
    if (type.startsWith("dictionary_"))
        return true;
    if (type == "translation") {
        current.request = message["request_id"].toString();
        current.translation = message["text"].toString();
        dismissAll();
    } else if (type == "selected" || type == "busy" || type == "cancelled" ||
               (type == "error" && message.contains("request_id"))) {
        current.request.clear();
        current.translation.clear();
        dismissAll();
    }
    return false;
}

QString partOfSpeech(const QString &pos) {
    static const QHash<QString, const char *> names{
        {"noun", QT_TRANSLATE_NOOP("Ranslator", "noun")},
        {"verb", QT_TRANSLATE_NOOP("Ranslator", "verb")},
        {"adjective", QT_TRANSLATE_NOOP("Ranslator", "adjective")},
        {"adverb", QT_TRANSLATE_NOOP("Ranslator", "adverb")},
        {"pronoun", QT_TRANSLATE_NOOP("Ranslator", "pronoun")},
        {"preposition", QT_TRANSLATE_NOOP("Ranslator", "preposition")},
        {"conjunction", QT_TRANSLATE_NOOP("Ranslator", "conjunction")},
        {"interjection", QT_TRANSLATE_NOOP("Ranslator", "interjection")},
        {"article", QT_TRANSLATE_NOOP("Ranslator", "article")},
        {"particle", QT_TRANSLATE_NOOP("Ranslator", "particle")},
        {"numeral", QT_TRANSLATE_NOOP("Ranslator", "numeral")},
        {"abbreviation", QT_TRANSLATE_NOOP("Ranslator", "abbreviation")},
        {"phrase", QT_TRANSLATE_NOOP("Ranslator", "phrase")},
        {"prefix", QT_TRANSLATE_NOOP("Ranslator", "prefix")},
        {"suffix", QT_TRANSLATE_NOOP("Ranslator", "suffix")},
        {"auxiliary verb", QT_TRANSLATE_NOOP("Ranslator", "auxiliary verb")},
    };
    if (pos.isEmpty())
        return UiText::tr("translations");
    const auto found = names.constFind(pos);
    return found == names.cend() ? pos : UiText::tr(found.value());
}

void addSettings(const Modes::SettingsPage &page, const QJsonObject &config) {
    const auto options = config["dictionary"].toObject();
    page.addWidget(page.heading(UiText::tr("Dictionary")));
    auto *show = new QCheckBox(UiText::tr("Show dictionary for single words"));
    show->setObjectName("dictionaryEnabled");
    show->setChecked(options["enabled"].toBool(true));
    page.addWidget(show);
    page.addWidget(page.help(
        UiText::tr("When you translate a word or a short phrase, shows other meanings by part of "
                   "speech, definitions and examples. Click an alternative to copy it; "
                   "double-click to use it as the translation.")));
    auto *online = new QCheckBox(UiText::tr("Look up words online even when using a local engine"));
    online->setObjectName("dictionaryOnline");
    online->setChecked(options["online_lookup"].toBool(false));
    online->setEnabled(show->isChecked());
    page.addWidget(online);
    page.addWidget(page.help(
        UiText::tr("Dictionary data comes from Google Translate. With Google Translate, or "
                   "Automatic without a local model, the word already goes to Google. With a "
                   "local engine (Ollama, a local command) or another service, words are sent "
                   "to Google only when this is on.")));
    QObject::connect(show, &QCheckBox::toggled, online, &QWidget::setEnabled);
    page.collectors->append([show, online, options](QJsonObject &candidate) {
        auto dictionary = options;
        dictionary["enabled"] = show->isChecked();
        dictionary["online_lookup"] = online->isChecked();
        candidate["dictionary"] = dictionary;
    });
}

} // namespace Dictionary
