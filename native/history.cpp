#include "history.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"
#include "search_panel.hpp"

#include <QtWidgets>

namespace {

constexpr int EntryRole = Qt::UserRole + 1;
// Transparent margin around the panel body for its soft shadow.
constexpr int shadowMargin = 12;
constexpr int rowHeight = 82;
constexpr int listLimit = 200;
// In wide windows the sheet keeps a readable column, centred, instead of stretching each row.
constexpr int maximumBodyWidth = 760;

enum class Action { None, Copy, Star, Delete };

QString originLabel(const QString &origin) {
    if (origin == "selection")
        return UiText::tr("Selection");
    if (origin == "snapshot")
        return UiText::tr("Snapshot");
    if (origin == "dictation")
        return UiText::tr("Dictation");
    if (origin == "window")
        return UiText::tr("Typed");
    return {};
}
QString routeLabel(const QJsonObject &entry) {
    auto source = entry["source"].toString();
    if (source.isEmpty() || source == "auto")
        source = UiText::tr("Auto");
    return source.toUpper() + QStringLiteral(" → ") + entry["target"].toString().toUpper();
}
QColor starColor() { return Design::theme().dark ? QColor("#ffcc4d") : QColor("#e0a100"); }
// An image search from Search area (the Searches filter), not a translation.
bool isSearch(const QJsonObject &entry) { return entry.contains("engine"); }
// What choosing a saved search does: Bing and Yandex keep a results link; Google Lens and
// TinEye results stay with the session that searched, so the picture is searched again.
QString searchDetail(const QJsonObject &entry) {
    return entry["url"].toString().isEmpty() ? UiText::tr("Searches the picture again")
                                             : UiText::tr("Opens the saved results");
}

// Hover actions sit in the top-right corner of a row, where the time is shown otherwise.
QRect actionRect(const QRect &row, Action action) {
    const int size = 28, slot = action == Action::Delete ? 0 : action == Action::Star ? 1 : 2;
    return {row.right() - 14 - (slot + 1) * size - slot * 2, row.top() + 7, size, size};
}
// A saved search can only be deleted.
QList<Action> actionsFor(const QJsonObject &entry) {
    if (isSearch(entry))
        return {Action::Delete};
    return {Action::Copy, Action::Star, Action::Delete};
}
Action actionAt(const QRect &row, const QPoint &point, const QJsonObject &entry) {
    for (auto action : actionsFor(entry))
        if (actionRect(row, action).contains(point))
            return action;
    return Action::None;
}

class HistoryView : public QListView {
  public:
    QPersistentModelIndex hoverIndex;
    Action hoverAction = Action::None;
    std::function<void(const QModelIndex &, Action)> act;
    std::function<void(const QModelIndex &)> open;

    explicit HistoryView(QWidget *parent) : QListView(parent) {
        setMouseTracking(true);
        setAttribute(Qt::WA_Hover);
    }
    void moveCurrent(int step) {
        const int rows = model()->rowCount();
        if (!rows)
            return;
        const int row =
            std::clamp(currentIndex().isValid() ? currentIndex().row() + step : 0, 0, rows - 1);
        setCurrentIndex(model()->index(row, 0));
        scrollTo(currentIndex());
    }

  protected:
    void setHover(const QModelIndex &index, Action action) {
        if (index == hoverIndex && action == hoverAction)
            return;
        if (hoverIndex.isValid())
            viewport()->update(visualRect(hoverIndex));
        hoverIndex = index;
        hoverAction = action;
        if (index.isValid())
            viewport()->update(visualRect(index));
        viewport()->setCursor(index.isValid() ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        const auto index = indexAt(event->position().toPoint());
        setHover(index, index.isValid() ? actionAt(visualRect(index), event->position().toPoint(),
                                                   index.data(EntryRole).toJsonObject())
                                        : Action::None);
        QListView::mouseMoveEvent(event);
    }
    void leaveEvent(QEvent *event) override {
        setHover({}, Action::None);
        QListView::leaveEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        QListView::mouseReleaseEvent(event);
        const auto index = indexAt(event->position().toPoint());
        if (event->button() != Qt::LeftButton || !index.isValid())
            return;
        const auto action = actionAt(visualRect(index), event->position().toPoint(),
                                     index.data(EntryRole).toJsonObject());
        if (action != Action::None) {
            if (act)
                act(index, action);
        } else if (open) {
            open(index);
        }
    }
    void keyPressEvent(QKeyEvent *event) override {
        if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) &&
            currentIndex().isValid() && open) {
            open(currentIndex());
            return;
        }
        if (event->key() == Qt::Key_Delete && currentIndex().isValid() && act) {
            act(currentIndex(), Action::Delete);
            return;
        }
        QListView::keyPressEvent(event);
    }
    bool viewportEvent(QEvent *event) override {
        if (event->type() == QEvent::ToolTip) {
            auto *help = static_cast<QHelpEvent *>(event);
            const auto index = indexAt(help->pos());
            const auto entry = index.data(EntryRole).toJsonObject();
            QString tip;
            switch (index.isValid() ? actionAt(visualRect(index), help->pos(), entry)
                                    : Action::None) {
            case Action::Copy:
                tip = UiText::tr("Copy translation");
                break;
            case Action::Star:
                tip = entry["pinned"].toBool() ? UiText::tr("Remove star")
                                               : UiText::tr("Star this translation");
                break;
            case Action::Delete:
                tip = UiText::tr("Delete from history");
                break;
            case Action::None:
                if (index.isValid() && isSearch(entry))
                    tip = searchDetail(entry);
                break;
            }
            if (tip.isEmpty())
                QToolTip::hideText();
            else
                QToolTip::showText(help->globalPos(), tip, viewport());
            return true;
        }
        return QListView::viewportEvent(event);
    }
};

// Route and origin, then the original and its translation, each on one line. A saved search
// shows its picture, the engine and what choosing it does.
class EntryDelegate : public QStyledItemDelegate {
    HistoryView *view;
    mutable QHash<QString, QPixmap> thumbnails;

    // The whole searched area, fitted into the square (SearchPanel::thumbnail), as its result
    // chip in the panel shows it.
    QPixmap thumbnail(const QString &path, int size, qreal ratio) const {
        const bool dark = Design::theme().dark;
        const QString key = path + '@' + QString::number(ratio) + (dark ? "d" : "l");
        if (auto found = thumbnails.find(key); found != thumbnails.end())
            return *found;
        const QPixmap tile = SearchPanel::thumbnail(QImage(path), size, ratio, 10, dark);
        if (thumbnails.size() > 300)
            thumbnails.clear();
        thumbnails.insert(key, tile);
        return tile;
    }
    void paintSearch(QPainter *p, const QStyleOptionViewItem &option, const QJsonObject &entry,
                     const QRect &row, bool hovered) const {
        const auto &t = Design::theme();
        const int size = rowHeight - 22;
        const QRect picture(row.left() + 12, row.top() + (row.height() - size) / 2, size, size);
        p->drawPixmap(picture.topLeft(),
                      thumbnail(entry["image"].toString(), size, p->device()->devicePixelRatioF()));
        p->setBrush(Qt::NoBrush);
        p->setPen(QPen(t.dark ? QColor(255, 255, 255, 36) : QColor(0, 0, 0, 30), 1));
        p->drawRoundedRect(QRectF(picture).adjusted(.5, .5, -.5, -.5), 10, 10);
        const QRect inner = row.adjusted(picture.width() + 26, 0, -14, 0);
        QFont font = option.font;
        QFont name = font;
        name.setPixelSize(13);
        name.setWeight(QFont::Medium);
        p->setFont(name);
        p->setPen(t.ink());
        p->drawText(QRect(inner.left(), row.top() + 18, inner.width() - 100, 20),
                    Qt::AlignLeft | Qt::AlignVCenter,
                    SearchPanel::engineName(entry["engine"].toString()));
        QFont small = font;
        small.setPixelSize(12);
        p->setFont(small);
        p->setPen(t.secondary());
        p->drawText(QRect(inner.left(), row.top() + 42, inner.width(), 19),
                    Qt::AlignLeft | Qt::AlignVCenter, searchDetail(entry));
        if (hovered) {
            const QRectF box = actionRect(row, Action::Delete);
            if (view->hoverAction == Action::Delete) {
                p->setPen(Qt::NoPen);
                p->setBrush(t.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 16));
                p->drawEllipse(box);
            }
            Design::drawGlyph(*p, "trash", box.adjusted(6, 6, -6, -6),
                              view->hoverAction == Action::Delete ? t.ink() : t.secondary());
        } else {
            QFont time = font;
            time.setPixelSize(11);
            p->setFont(time);
            p->drawText(QRect(inner.right() - 160, row.top() + 19, 160, 19),
                        Qt::AlignRight | Qt::AlignVCenter,
                        History::relativeTime(qint64(entry["time"].toDouble()),
                                              QDateTime::currentMSecsSinceEpoch()));
        }
    }

  public:
    explicit EntryDelegate(HistoryView *owner) : QStyledItemDelegate(owner), view(owner) {}
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override {
        return {320, rowHeight};
    }
    void paint(QPainter *p, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override {
        const auto &t = Design::theme();
        const auto entry = index.data(EntryRole).toJsonObject();
        const QRect row = option.rect.adjusted(0, 2, 0, -2);
        const bool hovered = view->hoverIndex == index;
        const bool selected = option.state & QStyle::State_Selected;
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        if (selected || hovered) {
            QColor fill = t.accent;
            fill.setAlpha(selected ? (t.dark ? 70 : 30) : (t.dark ? 34 : 16));
            p->setPen(Qt::NoPen);
            p->setBrush(fill);
            p->drawRoundedRect(QRectF(row), 12, 12);
        }
        if (isSearch(entry)) {
            paintSearch(p, option, entry, row, hovered);
            p->restore();
            return;
        }
        const QRect inner = row.adjusted(14, 0, -14, 0);
        QFont font = option.font;
        // Route as a small accent capsule.
        QFont chip = font;
        chip.setPixelSize(10);
        chip.setWeight(QFont::DemiBold);
        chip.setLetterSpacing(QFont::AbsoluteSpacing, .6);
        const QString route = routeLabel(entry);
        const QFontMetrics chipMetrics(chip);
        const QRect chipRect(inner.left(), row.top() + 12,
                             chipMetrics.horizontalAdvance(route) + 14, 19);
        QColor chipFill = t.accent;
        chipFill.setAlpha(t.dark ? 56 : 26);
        p->setPen(Qt::NoPen);
        p->setBrush(chipFill);
        p->drawRoundedRect(QRectF(chipRect), 9.5, 9.5);
        p->setFont(chip);
        p->setPen(t.dark ? t.accent.lighter(150) : t.accent.darker(115));
        p->drawText(chipRect, Qt::AlignCenter, route);
        QFont small = font;
        small.setPixelSize(11);
        p->setFont(small);
        p->setPen(t.secondary());
        const QString origin = originLabel(entry["origin"].toString());
        if (!origin.isEmpty())
            p->drawText(QRect(chipRect.right() + 9, chipRect.top(), 140, chipRect.height()),
                        Qt::AlignLeft | Qt::AlignVCenter, origin);
        if (hovered) {
            for (auto action : {Action::Copy, Action::Star, Action::Delete}) {
                const QRectF box = actionRect(row, action);
                if (view->hoverAction == action) {
                    p->setPen(Qt::NoPen);
                    p->setBrush(t.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 16));
                    p->drawEllipse(box);
                }
                const bool starred = action == Action::Star && entry["pinned"].toBool();
                const QString glyph = action == Action::Copy   ? "copy"
                                      : action == Action::Star ? (starred ? "starred" : "star")
                                                               : "trash";
                QColor ink = view->hoverAction == action ? t.ink() : t.secondary();
                if (starred)
                    ink = starColor();
                Design::drawGlyph(*p, glyph, box.adjusted(6, 6, -6, -6), ink);
            }
        } else {
            const QString when = History::relativeTime(qint64(entry["time"].toDouble()),
                                                       QDateTime::currentMSecsSinceEpoch());
            const QRect timeRect(inner.right() - 160, chipRect.top(), 160, chipRect.height());
            p->drawText(timeRect, Qt::AlignRight | Qt::AlignVCenter, when);
            if (entry["pinned"].toBool()) {
                const int width = QFontMetrics(small).horizontalAdvance(when);
                Design::drawGlyph(*p, "starred",
                                  QRectF(inner.right() - width - 19, chipRect.top() + 2, 14, 14),
                                  starColor());
            }
        }
        // The original in full ink, its translation quieter, in the target's font.
        QFont text = font;
        text.setPixelSize(13);
        const QRect sourceRect(inner.left(), row.top() + 37, inner.width(), 19);
        const QRect resultRect(inner.left(), row.top() + 57, inner.width(), 19);
        const QString source = entry["source_text"].toString().simplified();
        const QString result = entry["text"].toString().simplified();
        QFont sourceFont = Design::textFont(text, entry["source"].toString());
        sourceFont.setPixelSize(13);
        sourceFont.setWeight(QFont::Medium);
        p->setFont(sourceFont);
        p->setPen(t.ink());
        p->drawText(
            sourceRect, Qt::AlignLeft | Qt::AlignVCenter,
            QFontMetrics(sourceFont).elidedText(source, Qt::ElideRight, sourceRect.width()));
        QFont resultFont = Design::textFont(text, entry["target"].toString());
        resultFont.setPixelSize(13);
        p->setFont(resultFont);
        p->setPen(t.secondary());
        p->drawText(
            resultRect, Qt::AlignLeft | Qt::AlignVCenter,
            QFontMetrics(resultFont).elidedText(result, Qt::ElideRight, resultRect.width()));
        p->restore();
    }
};

GlassButton *iconButton(const QString &glyph, const QString &name, int size = 30) {
    auto *button = new GlassButton;
    button->setProperty("glyph", glyph);
    button->setProperty("quiet", true);
    button->setFixedSize(size, size);
    button->setCursor(Qt::PointingHandCursor);
    button->setAccessibleName(name);
    button->setToolTip(name);
    return button;
}

class HistoryPanel;
QList<QPointer<HistoryPanel>> &panels() {
    static QList<QPointer<HistoryPanel>> list;
    return list;
}
// Settings → History's usage lines, updated by `history_usage`.
QList<QPointer<QLabel>> &usageLabels() {
    static QList<QPointer<QLabel>> list;
    return list;
}
// "1.4 MB", "820 KB": decimal units, as the disk space limit is set.
QString bytesText(qint64 bytes) {
    return QLocale().formattedDataSize(bytes, bytes < 10'000'000 ? 1 : 0,
                                       QLocale::DataSizeSIFormat);
}

// The history sheet lives inside the translator window, like the language list: it never needs
// a separate Wayland surface, and keyboard focus stays in the window.
class HistoryPanel : public QFrame {
    QPointer<QWidget> owner;
    QPointer<QWidget> returnFocus;
    QLabel *summary, *notice, *emptyTitle, *emptyDetail;
    QHBoxLayout *headerRow = nullptr; // Set once its chips exist.
    QLineEdit *search;
    GlassButton *starredOnly, *searchesOnly, *clearAll, *closeButton;
    DestructiveButton *confirmClear;
    QWidget *confirm, *emptyState;
    HistoryView *view;
    QStandardItemModel model;
    QTimer debounce, flashTimer;
    QString requestedQuery;
    bool requestedPinned = false, requestedSearches = false;
    int total = 0;
    QString summaryText;

    static void send(const QJsonObject &message) {
        if (Modes::host().send)
            Modes::host().send(message);
    }
    void place() {
        if (!owner)
            return;
        // Below the header row and inside the window's content margins.
        // From the margins, not the layout's rectangle: adding this panel invalidates that.
        QRect area = owner->layout()
                         ? owner->rect().marginsRemoved(owner->layout()->contentsMargins())
                         : owner->rect().adjusted(44, 42, -44, -40);
        int top = area.top() + 46;
        if (auto *button = owner->findChild<QWidget *>("historyButton"))
            top = button->mapTo(owner, QPoint(0, button->height())).y() + 10;
        area.setTop(top);
        if (area.width() > maximumBodyWidth) {
            area.setLeft(area.center().x() - maximumBodyWidth / 2);
            area.setWidth(maximumBodyWidth);
        }
        setGeometry(area.adjusted(-shadowMargin, -shadowMargin, shadowMargin, shadowMargin + 4));
    }
    void updateSummary() {
        // English has no plural catalog: "%n searches" read "1 searches". "%n saved" fits
        // translations and searches alike, in every language.
        summaryText = UiText::tr("%n saved", nullptr, total);
        if (!flashTimer.isActive())
            setSummary(total ? summaryText : QString());
        clearAll->setEnabled(total > 0);
    }
    void flash(const QString &text) {
        setSummary(text);
        flashTimer.start(1400);
    }
    void setSummary(const QString &text) {
        summary->setText(text);
        fitHeader();
    }
    // Longer names, such as Russian ones, do not fit in one row at the window's usual width.
    // Then Searches shows only its icon, the count goes, and last Starred shows only its star;
    // the chips keep their names as tooltips.
    void fitHeader() {
        if (!headerRow)
            return;
        for (auto *chip : {searchesOnly, starredOnly}) {
            chip->setText(chip->property("label").toString());
            chip->setMinimumWidth(0);
            chip->setMaximumWidth(QWIDGETSIZE_MAX);
        }
        summary->show();
        headerRow->invalidate();
        const auto margins = layout()->contentsMargins();
        const int available = width() - margins.left() - margins.right();
        int needed = headerRow->sizeHint().width();
        const auto compact = [&](GlassButton *chip) {
            if (needed <= available)
                return;
            needed -= chip->sizeHint().width() - chip->height();
            chip->setText({});
            chip->setFixedWidth(chip->height());
        };
        compact(searchesOnly);
        if (needed > available && !summary->text().isEmpty()) {
            needed -= summary->sizeHint().width() + headerRow->spacing();
            summary->hide();
        }
        compact(starredOnly);
    }
    void updateEmptyState(bool enabled) {
        const bool empty = model.rowCount() == 0;
        view->setVisible(!empty);
        emptyState->setVisible(empty);
        notice->setVisible(!enabled);
        if (!empty)
            return;
        if (requestedSearches && !requestedQuery.trimmed().isEmpty()) {
            emptyTitle->setText(UiText::tr("No matches"));
            emptyDetail->setText(
                UiText::tr("No saved search used “%1”.").arg(requestedQuery.trimmed()));
        } else if (requestedSearches) {
            emptyTitle->setText(enabled ? UiText::tr("No image searches yet")
                                        : UiText::tr("History is off"));
            emptyDetail->setText(UiText::tr("Searches from Search area appear here with their "
                                            "picture, so you can open them again."));
        } else if (!enabled && total == 0) {
            emptyTitle->setText(UiText::tr("History is off"));
            emptyDetail->setText(UiText::tr("Turn on “Keep history” in Settings → History to "
                                            "find your translations here later."));
        } else if (!requestedQuery.trimmed().isEmpty()) {
            emptyTitle->setText(UiText::tr("No matches"));
            emptyDetail->setText(
                UiText::tr("Nothing in your history contains “%1”.").arg(requestedQuery.trimmed()));
        } else if (requestedPinned) {
            emptyTitle->setText(UiText::tr("No starred translations"));
            emptyDetail->setText(
                UiText::tr("Star a translation to keep it here. Starred entries are never "
                           "removed to make room."));
        } else {
            emptyTitle->setText(UiText::tr("No translations yet"));
            emptyDetail->setText(UiText::tr("Your translations appear here, newest first.\n"
                                            "They stay on this computer."));
        }
    }
    void setConfirming(bool confirming) {
        confirm->setVisible(confirming);
        clearAll->setVisible(!confirming);
        if (confirming)
            confirmClear->setFocus();
        else if (isVisible())
            search->setFocus();
    }
    void act(const QModelIndex &index, Action action) {
        auto entry = index.data(EntryRole).toJsonObject();
        const auto id = entry["id"].toString();
        switch (action) {
        case Action::Copy:
            QGuiApplication::clipboard()->setText(entry["text"].toString());
            flash(UiText::tr("Translation copied"));
            break;
        case Action::Star: {
            const bool pinned = !entry["pinned"].toBool();
            entry["pinned"] = pinned;
            model.setData(index, QVariant(entry), EntryRole);
            send({{"type", "history_pin"}, {"id", id}, {"pinned", pinned}});
            break;
        }
        case Action::Delete:
            model.removeRow(index.row());
            total = std::max(0, total - 1);
            updateSummary();
            updateEmptyState(notice->isHidden());
            if (isSearch(entry))
                send({{"type", "history_delete"}, {"id", id}, {"kind", "searches"}});
            else
                send({{"type", "history_delete"}, {"id", id}});
            break;
        case Action::None:
            break;
        }
    }
    void open(const QModelIndex &index) {
        auto entry = index.data(EntryRole).toJsonObject();
        dismiss();
        if (isSearch(entry)) {
            // The other searches of its Search area session come back with it, oldest first.
            const auto session = entry["session"].toString();
            QJsonArray together;
            for (int row = model.rowCount() - 1; !session.isEmpty() && row >= 0; --row) {
                const auto other = model.index(row, 0).data(EntryRole).toJsonObject();
                if (isSearch(other) && other["session"].toString() == session)
                    together.append(other);
            }
            if (together.size() > 1)
                entry["session_items"] = together;
            VisualSearch::reopen(entry);
            return;
        }
        if (Modes::host().showTranslation)
            Modes::host().showTranslation(entry);
    }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        QFrame::resizeEvent(event);
        fitHeader();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        const QRectF body =
            QRectF(rect()).adjusted(shadowMargin, shadowMargin, -shadowMargin, -shadowMargin - 4);
        const qreal radius = 20;
        // A soft, slightly lowered shadow so the sheet reads as lifted above the panes.
        p.setPen(Qt::NoPen);
        for (int i = shadowMargin; i > 0; --i) {
            const qreal fade = 1 - qreal(i) / shadowMargin;
            p.setBrush(QColor(0, 0, 0, int((t.dark ? 9 : 5) * fade * fade + .5)));
            p.drawRoundedRect(body.adjusted(-i, -i + 3, i, i + 3), radius + i, radius + i);
        }
        // Opaque: without a backdrop blur, text from the panes underneath would only add noise.
        p.setBrush(t.dark ? QColor("#2a2a2e") : QColor("#fbfbfd"));
        p.setPen(QPen(t.highContrast ? t.ink()
                      : t.dark       ? QColor(255, 255, 255, 30)
                                     : QColor(0, 0, 0, 26),
                      1));
        p.drawRoundedRect(body.adjusted(.5, .5, -.5, -.5), radius, radius);
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == owner) {
            if (event->type() == QEvent::Resize && isVisible())
                place();
            else if (event->type() == QEvent::Hide)
                dismiss(false);
            return false;
        }
        if (event->type() == QEvent::ShortcutOverride) {
            // Escape belongs to the panel, not the window's "hide translator" shortcut.
            if (static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
                event->accept();
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->key() == Qt::Key_Escape) {
                if (confirm->isVisible())
                    setConfirming(false);
                else if (watched == search && !search->text().isEmpty())
                    search->clear();
                else
                    dismiss();
                return true;
            }
            if (watched == search && (key->key() == Qt::Key_Down || key->key() == Qt::Key_Up)) {
                view->moveCurrent(key->key() == Qt::Key_Down ? 1 : -1);
                return true;
            }
            if (watched == search &&
                (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)) {
                if (!view->currentIndex().isValid())
                    view->moveCurrent(0);
                if (view->currentIndex().isValid())
                    open(view->currentIndex());
                return true;
            }
        }
        return QFrame::eventFilter(watched, event);
    }

  public:
    explicit HistoryPanel(QWidget *window) : QFrame(window), owner(window) {
        setObjectName("historyPanel");
        setAttribute(Qt::WA_TranslucentBackground);
        setAccessibleName(UiText::tr("Translation history"));
        setStyleSheet("QLabel#historyTitle, QLabel#historyEmptyTitle { font-size: 15px; "
                      "font-weight: 600; letter-spacing: -0.2px; }"
                      "QListView { background: transparent; border: none; }");
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(shadowMargin + 14, shadowMargin + 12, shadowMargin + 10,
                                   shadowMargin + 14);
        layout->setSpacing(10);

        auto *header = new QHBoxLayout;
        header->setSpacing(6);
        auto *title = new QLabel(UiText::tr("History"));
        title->setObjectName("historyTitle");
        header->addWidget(title);
        summary = new QLabel;
        summary->setObjectName("muted");
        summary->setAccessibleName(UiText::tr("History status"));
        header->addSpacing(4);
        header->addWidget(summary);
        header->addStretch();
        // A labelled filter chip: an unlabelled star read as "star this", not "show starred".
        starredOnly = new GlassButton(UiText::tr("Starred"));
        starredOnly->setProperty("label", starredOnly->text());
        starredOnly->setProperty("glyph", "star");
        starredOnly->setProperty("toggle", true);
        starredOnly->setObjectName("historyStarredOnly");
        starredOnly->setAccessibleName(UiText::tr("Show starred only"));
        starredOnly->setToolTip(UiText::tr("Show starred only"));
        starredOnly->setCheckable(true);
        starredOnly->setFixedHeight(30);
        header->addWidget(starredOnly);
        // Image searches from Search area, with their pictures.
        searchesOnly = new GlassButton(UiText::tr("Searches"));
        searchesOnly->setProperty("label", searchesOnly->text());
        searchesOnly->setProperty("glyph", "search-area");
        searchesOnly->setProperty("toggle", true);
        searchesOnly->setObjectName("historySearchesOnly");
        searchesOnly->setAccessibleName(UiText::tr("Show image searches"));
        searchesOnly->setToolTip(UiText::tr("Show image searches"));
        searchesOnly->setCheckable(true);
        searchesOnly->setFixedHeight(30);
        header->addWidget(searchesOnly);
        clearAll = new GlassButton(UiText::tr("Clear all"));
        clearAll->setObjectName("historyClearAll");
        clearAll->setProperty("quiet", true);
        clearAll->setCursor(Qt::PointingHandCursor);
        clearAll->setFixedHeight(30);
        header->addWidget(clearAll);
        closeButton = iconButton("close", UiText::tr("Close history"));
        closeButton->setObjectName("historyClose");
        header->addWidget(closeButton);
        layout->addLayout(header);
        headerRow = header;

        search = new QLineEdit;
        search->setObjectName("historySearch");
        search->setPlaceholderText(UiText::tr("Search history"));
        search->setAccessibleName(UiText::tr("Search history"));
        search->setClearButtonEnabled(true);
        search->addAction(Design::icon("search"), QLineEdit::LeadingPosition);
        layout->addWidget(search);

        confirm = new QWidget;
        confirm->setObjectName("historyConfirm");
        auto *confirmRow = new QHBoxLayout(confirm);
        confirmRow->setContentsMargins(4, 0, 0, 0);
        confirmRow->setSpacing(6);
        auto *question = new QLabel(UiText::tr("Delete all history? Starred entries too."));
        question->setWordWrap(true);
        confirmRow->addWidget(question, 1);
        auto *cancel = new GlassButton(UiText::tr("Cancel"));
        cancel->setObjectName("historyConfirmCancel");
        cancel->setFixedHeight(30);
        confirmRow->addWidget(cancel);
        auto *clear = confirmClear = new DestructiveButton(UiText::tr("Clear all"));
        // Red, not the accent: this deletes everything and cannot be undone.
        clear->setObjectName("historyConfirmClear");
        clear->setFixedHeight(30);
        clear->setAccessibleName(UiText::tr("Confirm clearing all history"));
        confirmRow->addWidget(clear);
        confirm->hide();
        layout->addWidget(confirm);

        notice = new QLabel(UiText::tr("History is off. New translations are not saved."));
        notice->setObjectName("muted");
        notice->setWordWrap(true);
        notice->hide();
        layout->addWidget(notice);

        view = new HistoryView(this);
        view->setObjectName("historyList");
        view->setAccessibleName(UiText::tr("Saved translations"));
        view->setFrameShape(QFrame::NoFrame);
        view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        view->setSelectionMode(QAbstractItemView::SingleSelection);
        view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        view->setUniformItemSizes(true);
        view->viewport()->setAutoFillBackground(false);
        view->setItemDelegate(new EntryDelegate(view));
        view->setModel(&model);
        view->act = [this](const QModelIndex &index, Action action) { act(index, action); };
        view->open = [this](const QModelIndex &index) { open(index); };
        layout->addWidget(view, 1);

        emptyState = new QWidget;
        auto *emptyLayout = new QVBoxLayout(emptyState);
        emptyLayout->setContentsMargins(36, 0, 36, 40);
        emptyLayout->setSpacing(6);
        emptyLayout->addStretch();
        emptyTitle = new QLabel;
        emptyTitle->setObjectName("historyEmptyTitle");
        emptyTitle->setAlignment(Qt::AlignCenter);
        emptyLayout->addWidget(emptyTitle);
        emptyDetail = new QLabel;
        emptyDetail->setObjectName("muted");
        emptyDetail->setAlignment(Qt::AlignCenter);
        emptyDetail->setWordWrap(true);
        emptyLayout->addWidget(emptyDetail);
        emptyLayout->addStretch();
        layout->addWidget(emptyState, 1);
        emptyState->hide();

        debounce.setSingleShot(true);
        debounce.setInterval(90);
        flashTimer.setSingleShot(true);
        connect(&flashTimer, &QTimer::timeout, this,
                [this] { setSummary(total ? summaryText : QString()); });
        connect(&debounce, &QTimer::timeout, this, [this] { request(); });
        connect(search, &QLineEdit::textChanged, this, [this] { debounce.start(); });
        connect(starredOnly, &QPushButton::toggled, this, [this](bool on) {
            starredOnly->setProperty("glyph", on ? "starred" : "star");
            starredOnly->update();
            // One filter at a time: searches have no stars.
            if (on && searchesOnly->isChecked()) {
                const QSignalBlocker block(searchesOnly);
                searchesOnly->setChecked(false);
            }
            request();
        });
        connect(searchesOnly, &QPushButton::toggled, this, [this](bool on) {
            if (on && starredOnly->isChecked()) {
                const QSignalBlocker block(starredOnly);
                starredOnly->setChecked(false);
                starredOnly->setProperty("glyph", "star");
            }
            view->setAccessibleName(on ? UiText::tr("Saved image searches")
                                       : UiText::tr("Saved translations"));
            request();
        });
        connect(clearAll, &QPushButton::clicked, this, [this] { setConfirming(true); });
        connect(cancel, &QPushButton::clicked, this, [this] { setConfirming(false); });
        connect(clear, &QPushButton::clicked, this, [this] {
            setConfirming(false);
            model.clear();
            total = 0;
            updateSummary();
            updateEmptyState(notice->isHidden());
            send({{"type", "history_clear"}});
        });
        connect(closeButton, &QPushButton::clicked, this, [this] { dismiss(); });
        for (QObject *child :
             {static_cast<QObject *>(search), static_cast<QObject *>(view),
              static_cast<QObject *>(clearAll), static_cast<QObject *>(cancel),
              static_cast<QObject *>(clear), static_cast<QObject *>(starredOnly),
              static_cast<QObject *>(searchesOnly), static_cast<QObject *>(closeButton)})
            child->installEventFilter(this);
        window->installEventFilter(this);
        panels().append(this);
        hide();
    }
    ~HistoryPanel() override { panels().removeAll(this); }
    void request() {
        debounce.stop();
        requestedQuery = search->text();
        requestedPinned = starredOnly->isChecked();
        requestedSearches = searchesOnly->isChecked();
        QJsonObject message{{"type", "history_list"},
                            {"query", requestedQuery},
                            {"limit", listLimit},
                            {"pinned", requestedPinned}};
        if (requestedSearches)
            message["kind"] = "searches";
        send(message);
    }
    void present() {
        returnFocus = QApplication::focusWidget();
        place();
        show();
        raise();
        Design::fadeIn(this);
        setConfirming(false);
        search->setFocus(Qt::ShortcutFocusReason);
        search->selectAll();
        request();
    }
    void dismiss(bool restoreFocus = true) {
        if (isHidden())
            return;
        debounce.stop();
        hide();
        if (restoreFocus && returnFocus && returnFocus->isVisible())
            returnFocus->setFocus(Qt::OtherFocusReason);
        else if (restoreFocus && owner)
            if (auto *source = owner->findChild<QPlainTextEdit *>("sourceText"))
                source->setFocus(Qt::OtherFocusReason);
    }
    void receive(const QJsonObject &message) {
        const auto type = message["type"].toString();
        if (type == "history_changed") {
            if (isVisible())
                request();
        } else if (type == "history_error") {
            flash(message["text"].toString());
        } else if (type == "history_items") {
            // Typing faster than the reply: only the answer to the latest query is shown.
            if (message["query"].toString() != requestedQuery ||
                message["pinned"].toBool() != requestedPinned ||
                (message["kind"].toString() == "searches") != requestedSearches)
                return;
            const QJsonValue current =
                view->currentIndex().data(EntryRole).toJsonObject().value("id");
            model.clear();
            int currentRow = -1;
            for (const auto &value : message["items"].toArray()) {
                const auto entry = value.toObject();
                auto *item = new QStandardItem;
                item->setData(QVariant(entry), EntryRole);
                // What a screen reader announces for the row.
                if (isSearch(entry))
                    item->setData(
                        UiText::tr("%1 image search, %2. %3")
                            .arg(SearchPanel::engineName(entry["engine"].toString()),
                                 History::relativeTime(qint64(entry["time"].toDouble()),
                                                       QDateTime::currentMSecsSinceEpoch()),
                                 searchDetail(entry)),
                        Qt::DisplayRole);
                else
                    item->setData(UiText::tr("%1: %2 — %3")
                                      .arg(routeLabel(entry), entry["source_text"].toString(),
                                           entry["text"].toString()),
                                  Qt::DisplayRole);
                item->setEditable(false);
                if (entry["id"] == current)
                    currentRow = model.rowCount();
                model.appendRow(item);
            }
            if (currentRow >= 0)
                view->setCurrentIndex(model.index(currentRow, 0));
            total = message["total"].toInt();
            updateSummary();
            updateEmptyState(message["enabled"].toBool(true));
        }
    }
};

HistoryPanel *panelFor(QWidget *window) {
    for (const auto &panel : panels())
        if (panel && panel->parentWidget() == window)
            return panel;
    return nullptr;
}

} // namespace

namespace History {

QString relativeTime(qint64 time, qint64 now) {
    const qint64 seconds = std::max<qint64>(0, (now - time) / 1000);
    if (seconds < 60)
        return UiText::tr("Just now");
    if (seconds < 3600)
        return UiText::tr("%n min ago", nullptr, int(seconds / 60));
    const QDate then = QDateTime::fromMSecsSinceEpoch(time).date();
    const QDate today = QDateTime::fromMSecsSinceEpoch(now).date();
    const qint64 days = then.daysTo(today);
    if (days <= 0)
        return UiText::tr("%n h ago", nullptr, int(seconds / 3600));
    if (days == 1)
        return UiText::tr("Yesterday");
    if (days < 7)
        return QLocale().standaloneDayName(then.dayOfWeek(), QLocale::LongFormat);
    return QLocale().toString(then, then.year() == today.year() ? "d MMM" : "d MMM yyyy");
}

void toggle(QWidget *window) {
    if (!window)
        return;
    auto *panel = panelFor(window);
    if (!panel)
        panel = new HistoryPanel(window);
    if (panel->isVisible())
        panel->dismiss();
    else
        panel->present();
}

QWidget *panel(QWidget *window) { return panelFor(window); }

void attachButton(QBoxLayout *layout, int index) {
    const QKeySequence keys(Qt::CTRL | Qt::Key_H);
    auto *button = iconButton("history", UiText::tr("Translation history"), 34);
    button->setObjectName("historyButton");
    button->setToolTip(
        UiText::tr("Translation history · %1").arg(keys.toString(QKeySequence::NativeText)));
    layout->insertWidget(index, button);
    QObject::connect(button, &QPushButton::clicked, button, [button] { toggle(button->window()); });
    auto *shortcut = new QShortcut(keys, button);
    shortcut->setContext(Qt::WindowShortcut);
    QObject::connect(shortcut, &QShortcut::activated, button,
                     [button] { toggle(button->window()); });
}

bool receive(const QJsonObject &message) {
    const auto type = message["type"].toString();
    if (!type.startsWith("history_"))
        return false;
    if (type == "history_usage") {
        const auto &labels = usageLabels();
        for (const auto &label : labels)
            if (label) {
                label->setText(
                    UiText::tr("Translations: %1 (starred: %2) · Image searches: %3 · Disk "
                               "space: %4 of %5")
                        .arg(message["entries"].toInteger())
                        .arg(message["starred"].toInteger())
                        .arg(message["searches"].toInteger())
                        .arg(bytesText(message["bytes"].toInteger()),
                             bytesText(message["max_bytes"].toInteger())));
                label->setProperty("directory", message["directory"].toString());
            }
        return true;
    }
    // A new entry, a deletion or a limit applied after saving: the usage changed too.
    if (type == "history_changed") {
        usageLabels().removeAll(nullptr);
        if (!usageLabels().isEmpty() && Modes::host().send)
            Modes::host().send({{"type", "history_usage"}});
    }
    const auto open = panels();
    for (const auto &panel : open)
        if (panel)
            panel->receive(message);
    return true;
}

namespace {
// A spin box whose number lines up with the other fields' text (see NumberField in ui.cpp).
class CountField : public QSpinBox {
    void inset() { lineEdit()->setTextMargins(12, 0, 2, 0); }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        QSpinBox::resizeEvent(event);
        inset();
    }
    void showEvent(QShowEvent *event) override {
        QSpinBox::showEvent(event);
        inset();
    }

  public:
    CountField() { inset(); }
};
} // namespace

void addSettings(const Modes::SettingsPage &page, const QJsonObject &config) {
    const auto options = config["history"].toObject();
    auto *keep = new QCheckBox(UiText::tr("Keep history"));
    keep->setObjectName("historyEnabled");
    keep->setChecked(options["enabled"].toBool(true));
    page.addWidget(keep);
    page.addWidget(page.help(
        UiText::tr("Saves history on this computer only, so you can search and reopen it with "
                   "%1. Turning this off stops saving; existing entries stay until you clear "
                   "them.")
            .arg(QKeySequence(Qt::CTRL | Qt::Key_H).toString(QKeySequence::NativeText))));

    auto *kinds = page.heading(UiText::tr("What to keep"));
    kinds->setIndent(0);
    page.addWidget(kinds);
    auto *translations = new QCheckBox(UiText::tr("Translations · the text and its translation"));
    translations->setObjectName("historySaveTranslations");
    translations->setChecked(options["save_translations"].toBool(true));
    page.addWidget(translations);
    auto *searches = new QCheckBox(
        UiText::tr("Image searches · a picture of the searched area and the results link"));
    searches->setObjectName("historySaveSearches");
    searches->setChecked(options["save_searches"].toBool(true));
    page.addWidget(searches);
    page.addWidget(
        page.help(UiText::tr("Search area keeps each picture at most 512 pixels wide. Snapshot and "
                             "Translate screen keep no screenshots: only the text you translate is "
                             "saved, as a translation.")));

    auto *limits = page.heading(UiText::tr("Limits"));
    limits->setIndent(0);
    page.addWidget(limits);
    auto *age = new GlassComboBox;
    age->setObjectName("historyKeepDays");
    age->setAccessibleName(UiText::tr("Keep history for"));
    age->addItem(UiText::tr("Forever"), 0);
    age->addItem(UiText::tr("1 day"), 1);
    age->addItem(UiText::tr("7 days"), 7);
    age->addItem(UiText::tr("30 days"), 30);
    age->addItem(UiText::tr("90 days"), 90);
    age->addItem(UiText::tr("1 year"), 365);
    const int days = options["keep_days"].toInt(0);
    if (age->findData(days) < 0)
        age->addItem(UiText::tr("Days: %1").arg(days), days);
    age->setCurrentIndex(age->findData(days));
    page.addField(UiText::tr("Keep for"), age);
    auto *count = new CountField;
    count->setObjectName("historyMaxEntries");
    count->setAccessibleName(UiText::tr("Most entries"));
    count->setRange(10, 5000);
    count->setSingleStep(50);
    count->setValue(options["max_entries"].toInt(500));
    page.addField(UiText::tr("Most entries"), count);
    auto *space = new GlassComboBox;
    space->setObjectName("historyMaxMegabytes");
    space->setAccessibleName(UiText::tr("Most disk space"));
    for (const int megabytes : {10, 50, 100, 250, 500, 1000})
        space->addItem(bytesText(qint64(megabytes) * 1'000'000), megabytes);
    const int megabytes = options["max_megabytes"].toInt(100);
    if (space->findData(megabytes) < 0)
        space->addItem(bytesText(qint64(megabytes) * 1'000'000), megabytes);
    space->setCurrentIndex(space->findData(megabytes));
    page.addField(UiText::tr("Most disk space"), space);
    page.addWidget(page.help(
        UiText::tr("When a limit is reached, the oldest entries are deleted first. Starred "
                   "translations are never deleted by these limits, but they count toward the "
                   "disk space. Image searches keep at most 200 entries.")));

    auto *usage = page.help(UiText::tr("Checking how much history is saved…"));
    usage->setObjectName("historyUsage");
    usageLabels().append(usage);
    page.addWidget(usage);
    auto *row = new QWidget;
    auto *rowLayout = new QHBoxLayout(row);
    rowLayout->setContentsMargins(0, 0, 0, 0);
    auto *folder = new GlassButton(UiText::tr("Open folder"));
    folder->setObjectName("historyOpenFolder");
    folder->setCursor(Qt::PointingHandCursor);
    rowLayout->addWidget(folder);
    QObject::connect(folder, &QPushButton::clicked, usage, [usage] {
        const auto directory = usage->property("directory").toString();
        if (directory.isEmpty())
            return;
        QDir().mkpath(directory);
        QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
    });
    auto *clear = new DestructiveButton(UiText::tr("Clear history…"));
    // Quiet until armed; the second press, which deletes, is red.
    clear->setDestructive(false);
    clear->setObjectName("historyClear");
    clear->setCursor(Qt::PointingHandCursor);
    rowLayout->addWidget(clear);
    rowLayout->addStretch();
    page.addWidget(row);
    if (Modes::host().send)
        Modes::host().send({{"type", "history_usage"}});
    const auto follow = [=] {
        const bool on = keep->isChecked();
        for (QWidget *field :
             std::initializer_list<QWidget *>{translations, searches, age, count, space})
            field->setEnabled(on);
    };
    QObject::connect(keep, &QCheckBox::toggled, keep, follow);
    follow();
    // Two presses: the first asks, the second clears. The question expires on its own.
    auto *expire = new QTimer(clear);
    expire->setSingleShot(true);
    expire->setInterval(5000);
    const auto reset = [clear] {
        clear->setText(UiText::tr("Clear history…"));
        clear->setProperty("armed", false);
        clear->setDestructive(false);
    };
    QObject::connect(expire, &QTimer::timeout, clear, reset);
    QObject::connect(clear, &QPushButton::clicked, clear, [clear, expire, reset] {
        if (!clear->property("armed").toBool()) {
            clear->setText(UiText::tr("Delete all history? Press again"));
            clear->setProperty("armed", true);
            clear->setDestructive(true);
            expire->start();
            return;
        }
        expire->stop();
        if (Modes::host().send)
            Modes::host().send({{"type", "history_clear"}});
        reset();
        clear->setText(UiText::tr("History cleared"));
        clear->setEnabled(false);
        QTimer::singleShot(2000, clear, [clear, reset] {
            clear->setEnabled(true);
            reset();
        });
    });
    page.collectors->append([=](QJsonObject &candidate) {
        auto history = options;
        history["enabled"] = keep->isChecked();
        history["save_translations"] = translations->isChecked();
        history["save_searches"] = searches->isChecked();
        history["keep_days"] = age->currentData().toInt();
        history["max_entries"] = count->value();
        history["max_megabytes"] = space->currentData().toInt();
        candidate["history"] = history;
    });
}

} // namespace History
