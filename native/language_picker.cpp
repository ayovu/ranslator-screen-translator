#include "language_picker.hpp"
#include "i18n.hpp"
#include <algorithm>

namespace {
constexpr int ComboIndexRole = Qt::UserRole + 1;
constexpr int SecondaryRole = Qt::UserRole + 2;
constexpr int HeaderRole = Qt::UserRole + 3;
constexpr int CustomTagRole = Qt::UserRole + 4;

// Search aliases for people who type language names in Russian. QLocale only knows each
// language's own name and its English name; a catalog can add more through "Languages".
const QHash<QString, QString> &russianNames() {
    static const QHash<QString, QString> names{{"en", "английский"},
                                               {"es", "испанский"},
                                               {"ru", "русский"},
                                               {"de", "немецкий"},
                                               {"fr", "французский"},
                                               {"it", "итальянский"},
                                               {"pt", "португальский"},
                                               {"uk", "украинский"},
                                               {"pl", "польский"},
                                               {"zh", "китайский"},
                                               {"zh-TW", "китайский традиционный"},
                                               {"ja", "японский"},
                                               {"ko", "корейский"},
                                               {"ar", "арабский"},
                                               {"hi", "хинди"},
                                               {"tr", "турецкий"},
                                               {"nl", "нидерландский голландский"},
                                               {"sv", "шведский"},
                                               {"da", "датский"},
                                               {"nb", "норвежский"},
                                               {"nn", "норвежский нюнорск"},
                                               {"fi", "финский"},
                                               {"cs", "чешский"},
                                               {"sk", "словацкий"},
                                               {"ro", "румынский"},
                                               {"hu", "венгерский"},
                                               {"el", "греческий"},
                                               {"he", "иврит"},
                                               {"fa", "персидский фарси"},
                                               {"bn", "бенгальский"},
                                               {"vi", "вьетнамский"},
                                               {"th", "тайский"},
                                               {"id", "индонезийский"},
                                               {"ms", "малайский"},
                                               {"ca", "каталанский"},
                                               {"bg", "болгарский"},
                                               {"sr", "сербский"},
                                               {"hr", "хорватский"},
                                               {"et", "эстонский"},
                                               {"lv", "латышский"},
                                               {"lt", "литовский"},
                                               {"be", "белорусский"},
                                               {"kk", "казахский"},
                                               {"uz", "узбекский"},
                                               {"ka", "грузинский"},
                                               {"hy", "армянский"},
                                               {"az", "азербайджанский"},
                                               {"sl", "словенский"},
                                               {"mk", "македонский"},
                                               {"sq", "албанский"},
                                               {"la", "латынь латинский"},
                                               {"ga", "ирландский"},
                                               {"is", "исландский"},
                                               {"eo", "эсперанто"},
                                               {"af", "африкаанс"},
                                               {"sw", "суахили"},
                                               {"ta", "тамильский"},
                                               {"ur", "урду"},
                                               {"mn", "монгольский"},
                                               {"tg", "таджикский"},
                                               {"ky", "киргизский"},
                                               {"tk", "туркменский"},
                                               {"yi", "идиш"},
                                               {"cy", "валлийский"},
                                               {"eu", "баскский"},
                                               {"gl", "галисийский"},
                                               {"bs", "боснийский"},
                                               {"pa", "панджаби пенджабский"},
                                               {"gu", "гуджарати"},
                                               {"mr", "маратхи"},
                                               {"te", "телугу"},
                                               {"kn", "каннада"},
                                               {"ml", "малаялам"},
                                               {"si", "сингальский"},
                                               {"ne", "непальский"},
                                               {"my", "бирманский"},
                                               {"km", "кхмерский"},
                                               {"lo", "лаосский"},
                                               {"am", "амхарский"},
                                               {"so", "сомали"},
                                               {"ha", "хауса"},
                                               {"yo", "йоруба"},
                                               {"zu", "зулу"},
                                               {"xh", "коса"},
                                               {"mt", "мальтийский"},
                                               {"lb", "люксембургский"},
                                               {"fy", "фризский"},
                                               {"tt", "татарский"},
                                               {"ps", "пушту"},
                                               {"ku", "курдский"},
                                               {"ug", "уйгурский"},
                                               {"bo", "тибетский"}};
    return names;
}
const QHash<QString, QString> &englishAliases() {
    static const QHash<QString, QString> names{
        {"zh", "chinese simplified mandarin zh-cn zh-hans"},
        {"zh-TW", "chinese traditional taiwan zh-hant zh-hk"},
        {"fa", "farsi"},
        {"nb", "norwegian bokmal no"},
        {"he", "iw"},
        {"id", "in"},
        {"pt", "brazilian"},
        {"ms", "malay"},
        {"el", "greek"}};
    return names;
}

QString capitalized(const QString &text, const QLocale &locale) {
    if (text.isEmpty())
        return text;
    return locale.toUpper(text.left(1)) + text.mid(1);
}

QList<LanguageEntry> buildCatalog() {
    QList<LanguageEntry> entries;
    QSet<QString> seen;
    const auto locales =
        QLocale::matchingLocales(QLocale::AnyLanguage, QLocale::AnyScript, QLocale::AnyTerritory);
    // CLDR names some default locales with their region ("American English", "español de
    // España"); the shortest name among a language's locales is its plain name.
    QHash<QLocale::Language, QString> plainNames;
    for (const auto &locale : locales) {
        const auto name = locale.nativeLanguageName();
        auto &plain = plainNames[locale.language()];
        if (!name.isEmpty() && (plain.isEmpty() || name.size() < plain.size()))
            plain = name;
    }
    for (const auto &locale : locales) {
        const auto language = locale.language();
        if (language == QLocale::C || language == QLocale::AnyLanguage)
            continue;
        const QString code = QLocale::languageToCode(language, QLocale::ISO639Part1);
        if (code.isEmpty() || seen.contains(code))
            continue;
        seen.insert(code);
        const QLocale own(language);
        LanguageEntry entry;
        entry.code = code;
        entry.english = QLocale::languageToString(language);
        entry.native = capitalized(plainNames.value(language), own);
        if (entry.native.isEmpty())
            entry.native = entry.english;
        for (auto type : {QLocale::ISO639Part2B, QLocale::ISO639Part2T, QLocale::ISO639Part3}) {
            const auto alias = QLocale::languageToCode(language, type);
            if (!alias.isEmpty() && alias != code && !entry.aliases.contains(alias))
                entry.aliases.append(alias);
        }
        if (code == "zh") {
            entry.native = QStringLiteral("中文 (简体)");
            entry.english = QStringLiteral("Chinese (Simplified)");
        }
        entries.append(entry);
    }
    entries.append({"zh-TW",
                    QStringLiteral("中文 (繁體)"),
                    QStringLiteral("Chinese (Traditional)"),
                    {},
                    {"zh-hant"}});
    for (auto &entry : entries) {
        entry.localized =
            QCoreApplication::translate("Languages", entry.english.toUtf8().constData());
        if (auto russian = russianNames().value(entry.code); !russian.isEmpty())
            entry.aliases += russian.split(' ');
        if (auto english = englishAliases().value(entry.code); !english.isEmpty())
            entry.aliases += english.split(' ');
    }
    QCollator collator;
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(entries.begin(), entries.end(), [&](const LanguageEntry &a, const LanguageEntry &b) {
        return collator.compare(a.localized, b.localized) < 0;
    });
    return entries;
}

QPointer<LanguagePicker> openPicker;

QStringList &recentCodes() {
    static QStringList codes;
    return codes;
}

bool startsWord(const QString &haystack, const QString &needle) {
    if (haystack.startsWith(needle))
        return true;
    for (qsizetype i = haystack.indexOf(needle, 1); i > 0; i = haystack.indexOf(needle, i + 1))
        if (!haystack.at(i - 1).isLetterOrNumber())
            return true;
    return false;
}
} // namespace

namespace Languages {
const QList<LanguageEntry> &catalog() {
    static const QList<LanguageEntry> entries = buildCatalog();
    return entries;
}
const LanguageEntry *find(const QString &code) {
    for (const auto &entry : catalog())
        if (entry.code.compare(code, Qt::CaseInsensitive) == 0)
            return &entry;
    return nullptr;
}
QString fold(const QString &text) {
    QString result;
    const auto decomposed = text.trimmed().toCaseFolded().normalized(QString::NormalizationForm_D);
    result.reserve(decomposed.size());
    for (const auto ch : decomposed) {
        if (ch.category() == QChar::Mark_NonSpacing)
            continue;
        result.append(ch == u'_' ? QChar(u'-') : ch);
    }
    return result;
}
QString automaticTarget(const QString &resolved) {
    if (resolved.trimmed().isEmpty() || resolved == "auto")
        return UiText::tr("Auto · preferred language");
    // Named in the current interface language, as the language list names it.
    const auto *entry = find(resolved);
    return UiText::tr("Auto · %1")
        .arg(entry ? QCoreApplication::translate("Languages", entry->english.toUtf8().constData())
                   : resolved.toUpper());
}
QString resolve(const QString &text) {
    const auto query = fold(text);
    if (query.isEmpty())
        return {};
    for (const auto &entry : catalog()) {
        if (fold(entry.code) == query || fold(entry.native) == query ||
            fold(entry.english) == query || fold(entry.localized) == query)
            return entry.code;
    }
    for (const auto &entry : catalog())
        for (const auto &alias : entry.aliases)
            if (fold(alias) == query && alias.size() <= 3)
                return entry.code;
    return {};
}
QList<QPair<int, const LanguageEntry *>> search(const QString &text) {
    QList<QPair<int, const LanguageEntry *>> matches;
    const auto query = fold(text);
    if (query.isEmpty())
        return matches;
    const auto recents = recent();
    for (const auto &entry : catalog()) {
        const QStringList names{fold(entry.localized), fold(entry.native), fold(entry.english)};
        QStringList aliases;
        for (const auto &alias : entry.aliases)
            aliases.append(fold(alias));
        int score = -1;
        if (fold(entry.code) == query || aliases.contains(query))
            score = 0;
        else if (std::any_of(names.begin(), names.end(),
                             [&](const QString &n) { return n.startsWith(query); }))
            score = 1;
        else if (std::any_of(names.begin(), names.end(),
                             [&](const QString &n) { return startsWord(n, query); }) ||
                 std::any_of(aliases.begin(), aliases.end(),
                             [&](const QString &a) { return a.startsWith(query); }))
            score = 2;
        else if (query.size() >= 3 &&
                 std::any_of(names.begin(), names.end(),
                             [&](const QString &n) { return n.contains(query); }))
            score = 3;
        if (score < 0)
            continue;
        // Recently used languages win ties.
        const auto recentIndex = recents.indexOf(entry.code);
        matches.append({score * 100 + (recentIndex >= 0 ? recentIndex : 50), &entry});
    }
    std::stable_sort(matches.begin(), matches.end(),
                     [](const auto &a, const auto &b) { return a.first < b.first; });
    return matches;
}
QStringList recent() { return recentCodes(); }
void remember(const QString &code) {
    if (code.isEmpty() || code == "auto")
        return;
    auto &codes = recentCodes();
    codes.removeAll(code);
    codes.prepend(code);
    while (codes.size() > 5)
        codes.removeLast();
}
void seedRecent(const QStringList &codes) {
    auto &current = recentCodes();
    for (const auto &code : codes)
        if (!code.isEmpty() && code != "auto" && !current.contains(code) && current.size() < 5)
            current.append(code);
}
} // namespace Languages

// Native name on the left, the localized name and code quietly on the right. Section headers
// are small capitals that cannot be selected.
class LanguageDelegate : public QStyledItemDelegate {
  public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const override {
        return {200, index.data(HeaderRole).toBool() ? 26 : 32};
    }
    void paint(QPainter *p, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override {
        const auto &t = Design::theme();
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        QRectF r = QRectF(option.rect).adjusted(4, 1, -4, -1);
        QFont font = option.font;
        if (index.data(HeaderRole).toBool()) {
            font.setPixelSize(10);
            font.setWeight(QFont::DemiBold);
            font.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
            p->setFont(font);
            p->setPen(t.secondary());
            p->drawText(r.adjusted(10, 4, -10, 0), Qt::AlignLeft | Qt::AlignVCenter,
                        index.data().toString().toUpper());
            p->restore();
            return;
        }
        const bool selected = option.state & QStyle::State_Selected;
        const bool hovered = option.state & QStyle::State_MouseOver;
        if (selected || hovered) {
            QColor fill = t.accent;
            fill.setAlpha(selected ? (t.dark ? 150 : 46) : (t.dark ? 40 : 18));
            p->setPen(Qt::NoPen);
            p->setBrush(fill);
            p->drawRoundedRect(r, 7, 7);
        }
        const bool enabled = index.flags() & Qt::ItemIsEnabled;
        font.setPixelSize(13);
        p->setFont(font);
        const QFontMetricsF metrics(font);
        const QString secondary = index.data(SecondaryRole).toString();
        const qreal secondaryWidth =
            secondary.isEmpty()
                ? 0
                : std::min(metrics.horizontalAdvance(secondary) + 4, r.width() * .48);
        QColor ink = enabled ? t.ink() : t.secondary();
        p->setPen(ink);
        const QRectF primaryRect = r.adjusted(10, 0, -(secondaryWidth + 16), 0);
        p->drawText(
            primaryRect, Qt::AlignLeft | Qt::AlignVCenter,
            metrics.elidedText(index.data().toString(), Qt::ElideRight, primaryRect.width()));
        if (!secondary.isEmpty()) {
            QFont small = font;
            small.setPixelSize(12);
            p->setFont(small);
            QColor quiet = t.secondary();
            if (selected && !t.highContrast) {
                // Grey on the accent fill is too faint; a softened ink keeps the hierarchy.
                quiet = t.ink();
                quiet.setAlphaF(t.dark ? .78 : .72);
            }
            p->setPen(quiet);
            const QRectF secondaryRect(r.right() - 10 - secondaryWidth, r.top(), secondaryWidth,
                                       r.height());
            p->drawText(
                secondaryRect, Qt::AlignRight | Qt::AlignVCenter,
                QFontMetricsF(small).elidedText(secondary, Qt::ElideRight, secondaryRect.width()));
        }
        p->restore();
    }
};

// The suggestion list lives inside the picker's own window, not in a separate popup surface:
// keyboard focus never leaves the field, and Wayland never has to place or grab a popup.
class LanguageList : public QFrame {
    LanguagePicker *picker;
    QListView *view;
    QStandardItemModel model;

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &t = Design::theme();
        const QRectF r = QRectF(rect()).adjusted(.5, .5, -.5, -.5);
        p.setPen(QPen(t.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 34), 1));
        p.setBrush(t.dark ? QColor("#2a2a2e") : QColor("#fbfbfd"));
        p.drawRoundedRect(r, 12, 12);
    }

  public:
    LanguageList(LanguagePicker *owner, QWidget *window) : QFrame(window), picker(owner) {
        setObjectName("languagePickerList");
        setAttribute(Qt::WA_TranslucentBackground);
        setFocusPolicy(Qt::NoFocus);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(5, 5, 5, 5);
        view = new QListView(this);
        view->setObjectName("languagePickerView");
        view->setAccessibleName(UiText::tr("Languages"));
        view->setFocusPolicy(Qt::NoFocus);
        view->setFrameShape(QFrame::NoFrame);
        view->setMouseTracking(true);
        view->setAttribute(Qt::WA_Hover);
        view->setUniformItemSizes(false);
        view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        view->viewport()->setAutoFillBackground(false);
        view->setStyleSheet("QListView { background: transparent; border: none; }");
        view->setItemDelegate(new LanguageDelegate(view));
        view->setModel(&model);
        layout->addWidget(view);
        connect(view, &QListView::clicked, this,
                [this](const QModelIndex &index) { accept(index); });
        hide();
    }
    QListView *listView() const { return view; }
    void accept(const QModelIndex &index) {
        if (!index.isValid() || !(index.flags() & Qt::ItemIsSelectable))
            return;
        if (const auto tag = index.data(CustomTagRole).toString(); !tag.isEmpty()) {
            picker->closeList();
            picker->lineEdit()->setText(tag);
            picker->finishTyping(false);
            emit picker->lineEdit()->editingFinished();
            return;
        }
        picker->choose(index.data(ComboIndexRole).toInt());
    }
    bool acceptCurrent() {
        const auto index = view->currentIndex();
        if (!index.isValid() || !(index.flags() & Qt::ItemIsSelectable))
            return false;
        accept(index);
        return true;
    }
    void move(int delta) {
        const int rows = model.rowCount();
        const int start = view->currentIndex().isValid() ? view->currentIndex().row() : -1;
        const int direction = delta > 0 ? 1 : -1;
        int row = start;
        for (int remaining = std::abs(delta); remaining > 0; --remaining) {
            int next = row + direction;
            while (next >= 0 && next < rows && !model.item(next)->isSelectable())
                next += direction;
            if (next < 0 || next >= rows)
                break;
            row = next;
        }
        if (row >= 0 && row != start) {
            view->setCurrentIndex(model.index(row, 0));
            view->scrollTo(model.index(row, 0));
        }
    }
    QStandardItem *addHeader(const QString &text) {
        auto *item = new QStandardItem(text);
        item->setData(true, HeaderRole);
        item->setFlags(Qt::NoItemFlags);
        model.appendRow(item);
        return item;
    }
    QStandardItem *addLanguage(int comboIndex, const QString &secondary) {
        auto *item = new QStandardItem(picker->itemText(comboIndex));
        item->setData(comboIndex, ComboIndexRole);
        item->setData(secondary, SecondaryRole);
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        model.appendRow(item);
        return item;
    }
    static QString secondaryFor(const LanguageEntry &entry) {
        return entry.native.compare(entry.localized, Qt::CaseInsensitive) == 0
                   ? entry.code
                   : entry.native + QStringLiteral("  ·  ") + entry.code;
    }
    void populate(const QString &query) {
        model.clear();
        QStandardItem *select = nullptr;
        const auto folded = Languages::fold(query);
        const int current = picker->currentIndex();
        auto addCode = [this](const QString &code) -> QStandardItem * {
            const int index = picker->findData(code);
            const auto *entry = Languages::find(code);
            return index >= 0 && entry ? addLanguage(index, secondaryFor(*entry)) : nullptr;
        };
        const int autoIndex = picker->findData("auto");
        const QString autoKeys = Languages::fold(
            picker->itemText(std::max(0, autoIndex)) + " auto detect automatic " +
            (picker->source ? UiText::tr("Detect language") : Languages::automaticTarget({})));
        if (folded.isEmpty()) {
            QStandardItem *automatic = autoIndex >= 0 ? addLanguage(autoIndex, {}) : nullptr;
            if (automatic && current == autoIndex)
                select = automatic;
            const auto recents = Languages::recent();
            bool header = false;
            for (const auto &code : recents) {
                if (!header) {
                    addHeader(UiText::tr("Recent"));
                    header = true;
                }
                if (auto *item = addCode(code);
                    item && !select && item->data(ComboIndexRole) == current)
                    select = item;
            }
            addHeader(UiText::tr("All languages"));
            for (int i = 0; i < picker->count(); ++i) {
                if (i == autoIndex)
                    continue;
                const auto *entry = Languages::find(picker->itemData(i).toString());
                auto *item = addLanguage(i, entry ? secondaryFor(*entry) : QString());
                if (!select && i == current)
                    select = item;
            }
            if (!select)
                select = automatic;
        } else {
            // The automatic entry matches words that start with the query ("aut", "detect"), and
            // is highlighted only when no language matches: "de" must pick German, not
            // "detect".
            bool autoMatches = false;
            if (autoIndex >= 0 && folded.size() >= 2)
                for (const auto &word : autoKeys.split(' ', Qt::SkipEmptyParts))
                    autoMatches = autoMatches || word.startsWith(folded);
            QStandardItem *automatic = autoMatches ? addLanguage(autoIndex, {}) : nullptr;
            for (const auto &match : Languages::search(query)) {
                auto *item = addCode(match.second->code);
                if (!select)
                    select = item;
            }
            if (!select)
                select = automatic;
            if (!select) {
                const auto tag = query.trimmed();
                if (LanguagePicker::plausibleTag(tag)) {
                    auto *item = new QStandardItem(UiText::tr("Use “%1”").arg(tag));
                    item->setData(tag, CustomTagRole);
                    item->setData(UiText::tr("language code"), SecondaryRole);
                    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
                    model.appendRow(item);
                    select = item;
                } else {
                    auto *item = new QStandardItem(UiText::tr("No matching language"));
                    item->setFlags(Qt::NoItemFlags);
                    model.appendRow(item);
                }
            }
        }
        place();
        // Lay out the new size first, so scrolling to the selection uses the real viewport.
        layout()->activate();
        view->doItemsLayout();
        view->scrollToTop();
        if (select) {
            view->setCurrentIndex(select->index());
            view->scrollTo(select->index(), QAbstractItemView::EnsureVisible);
        }
    }
    void place() {
        auto *window = parentWidget();
        const bool glass = window->property("glassWindow").toBool();
        const int inset = glass ? int(Design::windowInset) + 6 : 6;
        const QRect inner = window->rect().adjusted(inset, inset, -inset, -inset);
        const QRect field(picker->mapTo(window, QPoint()), picker->size());
        int rowsHeight = 10;
        for (int row = 0; row < model.rowCount(); ++row)
            rowsHeight += model.item(row)->data(HeaderRole).toBool() ? 26 : 32;
        const int wanted = std::min(rowsHeight, 340);
        const int below = inner.bottom() - field.bottom() - 4;
        const int above = field.top() - inner.top() - 4;
        const int width = std::min(std::max(field.width(), 290), inner.width());
        const int x = std::clamp(field.left(), inner.left(), inner.right() - width + 1);
        if (below >= std::min(wanted, 180) || below >= above) {
            setGeometry(x, field.bottom() + 4, width, std::max(44, std::min(wanted, below)));
        } else {
            const int height = std::max(44, std::min(wanted, above));
            setGeometry(x, field.top() - 4 - height, width, height);
        }
        raise();
    }
};

LanguagePicker::LanguagePicker(bool isSource, QWidget *parent)
    : GlassComboBox(parent), source(isSource) {
    setObjectName("languagePicker");
    setEditable(true);
    setInsertPolicy(QComboBox::NoInsert);
    // The default inline completer rewrites what people type; the list below replaces it.
    setCompleter(nullptr);
    setMaxVisibleItems(12);
    addItem(source ? UiText::tr("Detect language") : Languages::automaticTarget({}), "auto");
    for (const auto &entry : Languages::catalog())
        addItem(entry.localized, entry.code);
    committed = "auto";
    auto *edit = lineEdit();
    edit->installEventFilter(this);
    installEventFilter(this);
    edit->setPlaceholderText(UiText::tr("Search languages"));
    connect(edit, &QLineEdit::textEdited, this,
            [this](const QString &text) { openList(text, false); });
    connect(edit, &QLineEdit::textChanged, this, [this, edit](const QString &) {
        if (committing)
            return;
        // A programmatic change while people are not typing here defines the value.
        if (!edit->hasFocus() && !isListVisible())
            syncCommitted();
    });
    connect(this, &QComboBox::currentIndexChanged, this, [this](int) {
        if (!committing && !(lineEdit()->hasFocus() && isListVisible()))
            syncCommitted();
    });
}
LanguagePicker::~LanguagePicker() {
    if (list)
        list->deleteLater();
}
void LanguagePicker::syncCommitted() { committed = value(); }
QString LanguagePicker::value() const {
    return currentIndex() >= 0 && currentText() == itemText(currentIndex())
               ? currentData().toString()
               : currentText().trimmed();
}
void LanguagePicker::setValue(const QString &next) {
    committing = true;
    const int index = findData(next);
    if (index >= 0) {
        setCurrentIndex(index);
        if (lineEdit()->text() != itemText(index))
            lineEdit()->setText(itemText(index));
    } else {
        setEditText(next);
    }
    if (!lineEdit()->hasFocus())
        lineEdit()->setCursorPosition(0);
    committed = next;
    committing = false;
}
bool LanguagePicker::plausibleTag(const QString &text) {
    static const QRegularExpression tag(
        QStringLiteral("^[A-Za-z]{2,3}([-_][A-Za-z]{4})?([-_]([A-Za-z]{2}|[0-9]{3}))?$"));
    return tag.match(text.trimmed()).hasMatch();
}
LanguagePicker *LanguagePicker::active() {
    return openPicker && openPicker->isListVisible() ? openPicker.data() : nullptr;
}
bool LanguagePicker::isListVisible() const { return list && !list->isHidden(); }
QListView *LanguagePicker::listView() const { return list ? list->listView() : nullptr; }
void LanguagePicker::showPopup() {
    lineEdit()->setFocus(Qt::PopupFocusReason);
    openList({}, true);
}
void LanguagePicker::hidePopup() {
    closeList();
    GlassComboBox::hidePopup();
}
void LanguagePicker::openList(const QString &query, bool selectAll) {
    auto *top = window();
    if (!top)
        return;
    if (!list || list->parentWidget() != top) {
        if (list)
            list->deleteLater();
        list = new LanguageList(this, top);
    }
    if (list->isHidden()) {
        qApp->installEventFilter(this);
        top->installEventFilter(this);
    }
    if (openPicker && openPicker != this)
        openPicker->closeList();
    openPicker = this;
    list->show();
    list->raise();
    list->populate(query);
    if (selectAll)
        lineEdit()->selectAll();
}
void LanguagePicker::closeList() {
    if (!list || list->isHidden())
        return;
    list->hide();
    if (openPicker == this)
        openPicker = nullptr;
    qApp->removeEventFilter(this);
    if (auto *top = window())
        top->removeEventFilter(this);
}
void LanguagePicker::choose(int comboIndex) {
    closeList();
    if (comboIndex < 0 || comboIndex >= count())
        return;
    committing = true;
    setCurrentIndex(comboIndex);
    if (lineEdit()->text() != itemText(comboIndex))
        lineEdit()->setText(itemText(comboIndex));
    lineEdit()->setCursorPosition(lineEdit()->hasFocus() ? lineEdit()->text().size() : 0);
    committed = itemData(comboIndex).toString();
    Languages::remember(committed);
    committing = false;
    emit activated(comboIndex);
}
void LanguagePicker::restore() {
    closeList();
    setValue(committed);
}
bool LanguagePicker::finishTyping(bool fromReturn) {
    const QString text = lineEdit()->text().trimmed();
    // Unchanged text, including an "Auto · RO" label, keeps the current value.
    if (currentIndex() >= 0 && text == itemText(currentIndex()).trimmed()) {
        if (value() != committed)
            committed = value();
        return false;
    }
    if (text.isEmpty()) {
        restore();
        return true;
    }
    if (const auto code = Languages::resolve(text); !code.isEmpty()) {
        if (const int index = findData(code); index >= 0) {
            if (code == committed && !fromReturn) {
                restore();
                return true;
            }
            choose(index);
            return true;
        }
    }
    if (plausibleTag(text)) {
        // A provider-specific code: kept as typed and submitted through editingFinished.
        committed = text;
        return false;
    }
    restore();
    QToolTip::showText(mapToGlobal(QPoint(0, height())), UiText::tr("Unknown language"), this, {},
                       1800);
    return true;
}
void LanguagePicker::wheelEvent(QWheelEvent *event) {
    // Scrolling past a language field must not silently change the language.
    event->ignore();
}
void LanguagePicker::focusOutEvent(QFocusEvent *event) { GlassComboBox::focusOutEvent(event); }
void LanguagePicker::hideEvent(QHideEvent *event) {
    closeList();
    GlassComboBox::hideEvent(event);
}
bool LanguagePicker::eventFilter(QObject *watched, QEvent *event) {
    auto *edit = lineEdit();
    // QComboBox is its line edit's focus proxy: real key and focus events arrive at the combo
    // box, which forwards them to the line edit without passing the line edit's filters.
    if (watched == edit || watched == this) {
        switch (event->type()) {
        case QEvent::KeyPress: {
            auto *key = static_cast<QKeyEvent *>(event);
            switch (key->key()) {
            case Qt::Key_Down:
            case Qt::Key_Up:
            case Qt::Key_PageDown:
            case Qt::Key_PageUp: {
                if (!isListVisible()) {
                    openList({}, true);
                    return true;
                }
                const int step = key->key() == Qt::Key_PageDown ? 8
                                 : key->key() == Qt::Key_PageUp ? -8
                                 : key->key() == Qt::Key_Down   ? 1
                                                                : -1;
                list->move(step);
                return true;
            }
            case Qt::Key_Return:
            case Qt::Key_Enter:
                if (isListVisible() && list->acceptCurrent())
                    return true;
                closeList();
                return finishTyping(true);
            case Qt::Key_Escape:
                if (isListVisible() || value() != committed) {
                    restore();
                    edit->selectAll();
                    return true;
                }
                return false;
            case Qt::Key_Tab:
            case Qt::Key_Backtab:
                if (isListVisible() && !edit->text().trimmed().isEmpty() &&
                    edit->text() != itemText(currentIndex()))
                    list->acceptCurrent();
                closeList();
                return false;
            default:
                return false;
            }
        }
        case QEvent::ShortcutOverride: {
            // Keys that drive the list must reach it before window shortcuts such as Escape.
            const int key = static_cast<QKeyEvent *>(event)->key();
            const bool editing = isListVisible() || value() != committed;
            if (editing && (key == Qt::Key_Escape || key == Qt::Key_Return ||
                            key == Qt::Key_Enter || key == Qt::Key_Up || key == Qt::Key_Down)) {
                event->accept();
                return true;
            }
            return false;
        }
        case QEvent::MouseButtonRelease:
            if (watched == edit && !isListVisible() &&
                static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton &&
                !edit->hasSelectedText())
                openList({}, true);
            return false;
        case QEvent::FocusOut:
            if (static_cast<QFocusEvent *>(event)->reason() != Qt::PopupFocusReason) {
                closeList();
                finishTyping(false);
            }
            return false;
        default:
            return false;
        }
    }
    if (!isListVisible())
        return false;
    if (watched == window() && (event->type() == QEvent::Resize || event->type() == QEvent::Hide ||
                                event->type() == QEvent::WindowDeactivate)) {
        closeList();
        return false;
    }
    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::Wheel) {
        // Real input reaches the window (a QWindow, not a widget) first, which passes it on to
        // the widget under the pointer; a wheel turn the list cannot use (at its top or end)
        // then goes on to the widgets around it, up to the window. Where the pointer is
        // decides, not which object sees the event.
        // The position is the global one: a scroll area hands its wheel turns on to its scroll
        // bar with the viewport's local position unchanged.
        auto *widget = qobject_cast<QWidget *>(watched);
        if (!widget)
            return false;
        const QPointF global = event->type() == QEvent::Wheel
                                   ? static_cast<QWheelEvent *>(event)->globalPosition()
                                   : static_cast<QMouseEvent *>(event)->globalPosition();
        const bool part = widget == list || list->isAncestorOf(widget) || widget == this ||
                          isAncestorOf(widget);
        bool inside = part;
        if (auto *top = window(); !inside && top && widget->window() == top) {
            const QPoint at = top->mapFromGlobal(global).toPoint();
            inside = list->geometry().contains(at) ||
                     QRect(mapTo(top, QPoint()), size()).contains(at);
        }
        if (!inside) {
            closeList();
            finishTyping(false);
        } else if (event->type() == QEvent::Wheel && widget != list &&
                   !list->isAncestorOf(widget)) {
            // Left over by the list (or the field): it must not scroll what lies beneath.
            return true;
        }
    }
    return false;
}
