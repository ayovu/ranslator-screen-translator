// The word row. Everything it shows comes from the core (`src/pronounce`), asked for with a number
// that comes back with the answer, so a late answer about an earlier word is ignored.
//
// The row lays itself out: what gives way in a narrow place is decided in one spot (Bar), and the
// lines under it (the meaning of a chosen word, what was understood, the words of a sentence) come
// and go with the height of the popup around it.
#include "words.hpp"
#include "backend_messages.hpp"
#include "design.hpp"
#include "dictate.hpp"
#include "file_chooser.hpp"
#include "i18n.hpp"
#include "language_picker.hpp"
#include "modes.hpp"
#include "vocabulary.hpp"

#include <QAccessible>
#include <QUrl>
#include <QtWidgets>
#include <algorithm>
#include <utility>

namespace {
constexpr int maxWordCharacters = 40, maxWordCount = 3;
// Say it: a word is over after this silence, and nobody needs longer than this for one.
constexpr int sayPause = 900, sayLongest = 6000;
constexpr int barHeight = 28, buttonWidth = 32, buttonGap = 4, lineGap = 6;
// The words of a sentence take this many lines at most; the others are one press away.
constexpr int chipHeight = 26, chipGap = 6, chipLines = 3, maxChips = 200;

struct Registry {
    QList<Words::Row::Impl *> rows;
    // Told when `available` changes, and after every `pronounce_engines` (Settings → Words).
    QList<QPair<QPointer<QObject>, std::function<void()>>> watchers, engineWatchers;
    bool available = false;
    // The last `pronounce_engines`, and the saved options it was sent for.
    QJsonObject engines, options;
    // Every request has its own number, so an answer finds its row. Far from the numbers of the
    // Save buttons, which count from 1 and also get a `vocab_error`.
    int lastRequest = 1000000;
    // The last request to speak that has not ended yet, from a row or elsewhere.
    int sounding = 0;
    // Listen buttons outside the rows.
    int listening = 0;
    QString listeningTo;
    // The sample in Settings → Words, its speed/phase, and why it could not be heard.
    int trial = 0;
    bool trialSlow = false;
    QString trialPhase;
    QString trialProblem;
    // Active curated Piper voice download in Settings → Words.
    int downloadId = 0;
    QString downloadVoice;
    int downloadPercent = 0;
    qint64 downloadDone = 0, downloadTotal = 0;
    QString downloadText, downloadError;
    // The newest dictionary entry: it may come before the row hears of its translation.
    QJsonObject entry;
};
Registry &registry() {
    static Registry instance;
    return instance;
}
void send(QJsonObject message) {
    if (Modes::host().send)
        Modes::host().send(std::move(message));
}
QJsonObject savedOptions() {
    return Modes::host().config ? Modes::host().config()["pronunciation"].toObject()
                                : QJsonObject{};
}
bool savesWords() {
    return !Modes::host().config ||
           Modes::host().config()["vocabulary"].toObject()["enabled"].toBool(true);
}
void tell(QList<QPair<QPointer<QObject>, std::function<void()>>> &watchers) {
    watchers.removeIf([](const auto &watcher) { return !watcher.first; });
    const auto told = watchers;
    for (const auto &[owner, changed] : told)
        if (owner)
            changed();
}
QString trimmed(QString text) {
    static const QString edges = QStringLiteral(".,;:!?¡¿\"'«»“”„‘’()[]{}…");
    const auto edge = [](QChar c) { return c.isSpace() || edges.contains(c); };
    int from = 0, to = int(text.size());
    while (from < to && edge(text[from]))
        ++from;
    while (to > from && edge(text[to - 1]))
        --to;
    return text.mid(from, to - from);
}
QString baseOf(const QString &language) {
    return language.section(QRegularExpression("[-_]"), 0, 0).toLower();
}
// The language the core spoke a word in, as the rest of the app names it.
QString appLanguage(const QString &spoken) {
    const auto base = baseOf(spoken);
    return base == "cmn" || base == "yue" ? QString("zh") : base;
}
QString nativeKeys(const QKeySequence &keys) { return keys.toString(QKeySequence::NativeText); }
QString speedText(qreal speed) { return UiText::tr("%1×").arg(QLocale().toString(speed, 'g', 2)); }
qreal slowSpeed() { return std::clamp(savedOptions()["slow"].toDouble(.7), .5, .9); }

// ----- The words of a sentence -----------------------------------------------------------

struct Piece {
    QString word;
    int from = 0, to = 0;
};
// Scripts without spaces between words: a run of their letters is no word.
bool runsTogether(const QString &text) {
    static const QList<QChar::Script> scripts{
        QChar::Script_Han, QChar::Script_Hiragana, QChar::Script_Katakana, QChar::Script_Thai,
        QChar::Script_Lao, QChar::Script_Khmer,    QChar::Script_Myanmar,  QChar::Script_Tibetan};
    const auto letters = text.toUcs4();
    return std::any_of(letters.begin(), letters.end(),
                       [](uint c) { return scripts.contains(QChar::script(c)); });
}
QList<Piece> piecesOf(const QString &text) {
    static const QRegularExpression chunk(R"(\S+)"), dotted(R"(^\P{L}*(?:\p{L}\.){2,}\P{L}*$)"),
        word(R"([\p{L}\p{M}\p{N}]+(?:['’ʼ‐-][\p{L}\p{M}\p{N}]+)*)",
             QRegularExpression::UseUnicodePropertiesOption);
    QList<Piece> pieces;
    QSet<QString> known;
    for (auto chunks = chunk.globalMatch(text); chunks.hasNext() && pieces.size() < maxChips;) {
        const auto part = chunks.next();
        // Addresses are not made of words, and "e.g." is none.
        if (part.captured().contains("://") || part.captured().contains('@') ||
            part.captured().startsWith("www.") || dotted.match(part.captured()).hasMatch())
            continue;
        for (auto words = word.globalMatch(part.captured()); words.hasNext();) {
            const auto found = words.next();
            const auto piece = found.captured();
            if (!piece.front().isLetter() || piece.size() > maxWordCharacters ||
                runsTogether(piece) || known.contains(piece.toCaseFolded()))
                continue;
            known.insert(piece.toCaseFolded());
            const int from = int(part.capturedStart() + found.capturedStart());
            pieces.append({piece, from, from + int(piece.size())});
        }
    }
    return pieces;
}

class WordChip : public QAbstractButton {
  public:
    explicit WordChip(const QString &word, QWidget *parent) : QAbstractButton(parent) {
        setObjectName("wordChip");
        setText(word);
        setAccessibleName(word);
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        // A click leaves the keyboard where it is, as for every button of the row.
        setFocusPolicy(Qt::TabFocus);
        setAttribute(Qt::WA_Hover);
    }
    QSize sizeHint() const override {
        const_cast<WordChip *>(this)->ensurePolished();
        return {fontMetrics().horizontalAdvance(text()) + 22, chipHeight};
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        QColor fill = theme.dark ? QColor(255, 255, 255, 17) : QColor(255, 255, 255, 165);
        QColor edge = theme.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 22);
        const auto accent = [&](int alpha) {
            QColor color = theme.accent;
            color.setAlpha(alpha);
            return color;
        };
        if (isChecked()) {
            fill = accent(theme.dark ? 58 : 34);
            edge = accent(theme.dark ? 200 : 170);
        } else if (isDown() || underMouse()) {
            fill = theme.dark ? QColor(255, 255, 255, 34) : QColor(255, 255, 255, 235);
            edge = accent(110);
        }
        if (hasFocus())
            edge = accent(220);
        if (theme.highContrast)
            edge = theme.ink();
        const QRectF body = QRectF(rect()).adjusted(.75, .75, -.75, -.75);
        p.setPen(QPen(edge, isChecked() ? 1.5 : 1));
        p.setBrush(fill);
        p.drawRoundedRect(body, body.height() / 2, body.height() / 2);
        p.setPen(theme.ink());
        p.drawText(rect().adjusted(10, 0, -10, 0), Qt::AlignCenter,
                   fontMetrics().elidedText(text(), Qt::ElideRight, width() - 20));
    }
};

// The words of a sentence on a few lines, and a button for the ones that do not fit.
class WordChips : public QWidget {
    QList<WordChip *> chips;
    WordChip *more;
    int first = 0, current = -1;
    bool leftwards = false;

    struct Page {
        QList<QRect> places;
        QRect more;
        int lines = 0;
    };
    Page page(int width) const {
        const auto flow = [&](bool withMore) {
            Page page;
            const int moreWidth = more->sizeHint().width();
            int x = 0, line = 0;
            const auto at = [&](int left, int wide) {
                return QRect(leftwards ? width - left - wide : left, line * (chipHeight + chipGap),
                             wide, chipHeight);
            };
            for (int i = first; i < chips.size(); ++i) {
                const int wide = std::min(chips[i]->sizeHint().width(), width);
                if (x > 0 && x + wide > width) {
                    if (line + 1 == chipLines)
                        break;
                    ++line;
                    x = 0;
                }
                if (withMore && line + 1 == chipLines && x + wide + chipGap + moreWidth > width)
                    break;
                page.places.append(at(x, wide));
                x += wide + chipGap;
            }
            if (withMore) {
                if (x > 0 && x + moreWidth > width) {
                    ++line;
                    x = 0;
                }
                page.more = at(x, moreWidth);
            }
            page.lines = line + 1;
            return page;
        };
        auto page = flow(first > 0);
        if (first + page.places.size() < chips.size())
            page = flow(true);
        // The last page is as high as the ones before it, so the popup stands still.
        if (first > 0)
            page.lines = chipLines;
        return page;
    }

  public:
    std::function<void(int index)> chosen;
    // Another page of words has another height.
    std::function<void()> turned;

    explicit WordChips(QWidget *parent) : QWidget(parent) {
        setObjectName("wordChips");
        setAccessibleName(UiText::tr("Words of the sentence"));
        more = new WordChip("…", this);
        more->setObjectName("wordChipsMore");
        more->setCheckable(false);
        more->setAccessibleName(UiText::tr("More words"));
        more->setToolTip(more->accessibleName());
        connect(more, &QAbstractButton::clicked, this, [this] {
            const int next = first + int(page(width()).places.size());
            first = next < chips.size() ? next : 0;
            turned();
        });
    }
    void setWords(const QList<Piece> &words, const QString &language) {
        qDeleteAll(chips);
        chips.clear();
        first = 0;
        current = -1;
        leftwards = !words.isEmpty() && words.first().word.isRightToLeft();
        for (int i = 0; i < words.size(); ++i) {
            auto *chip = new WordChip(words[i].word, this);
            chip->setFont(Design::textFont(chip->font(), language));
            connect(chip, &QAbstractButton::clicked, this, [this, i] {
                chips[i]->setChecked(i == current);
                chosen(i);
            });
            chips.append(chip);
        }
    }
    void mark(int index) {
        current = index;
        for (int i = 0; i < chips.size(); ++i)
            chips[i]->setChecked(i == index);
    }
    int heightAt(int width) const {
        const int lines = page(std::max(1, width)).lines;
        return lines * chipHeight + (lines - 1) * chipGap;
    }
    void arrange() {
        const auto shown = page(std::max(1, width()));
        for (int i = 0; i < chips.size(); ++i) {
            const int place = i - first;
            const bool fits = place >= 0 && place < shown.places.size();
            if (fits)
                chips[i]->setGeometry(shown.places[place]);
            chips[i]->setVisible(fits);
        }
        if (!shown.more.isNull())
            more->setGeometry(shown.more);
        more->setVisible(!shown.more.isNull());
    }
};

// ----- The buttons -----------------------------------------------------------------------

GlassButton *rowButton(const QString &glyph, const QString &text, const QString &name) {
    auto *button = new GlassButton(text);
    button->setObjectName(name);
    button->setProperty("glyph", glyph);
    button->setProperty("quiet", true);
    button->setMinimumHeight(barHeight);
    // The popup's field keeps the keyboard while the row is used with the mouse.
    button->setFocusPolicy(Qt::TabFocus);
    return button;
}
void describe(QAbstractButton *button, const QString &name, const QString &tip,
              const QString &detail = {}) {
    button->setAccessibleName(name);
    button->setToolTip(detail.isEmpty() ? tip : tip + '\n' + detail);
    button->setAccessibleDescription(detail);
}

// "Say it". While it records it is a red capsule with the last levels, so that a person sees the
// microphone hear them.
class SayButton : public GlassButton {
    QList<qreal> levels = QList<qreal>(6, 0.0);

  public:
    bool recording = false;
    explicit SayButton(const QString &text) : GlassButton(text) {}
    void hear(qreal level) {
        levels.removeFirst();
        levels.append(level);
        update();
    }
    void setRecording(bool on) {
        if (std::exchange(recording, on) == on)
            return;
        levels.fill(0);
        update();
    }

  protected:
    void paintEvent(QPaintEvent *event) override {
        if (!recording) {
            GlassButton::paintEvent(event);
            return;
        }
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QColor red = Design::errorColor();
        QColor fill = red;
        fill.setAlphaF(.16 + .3 * levels.last());
        p.setPen(Design::theme().highContrast ? QPen(red, 1.5) : Qt::NoPen);
        p.setBrush(fill);
        const QRectF body = QRectF(rect()).adjusted(1, 1, -1, -1);
        p.drawRoundedRect(body, body.height() / 2, body.height() / 2);
        const bool small = property("compact").toBool();
        const qreal icon = 16, bar = 2.5, gap = 2.5, meter = levels.size() * (bar + gap) - gap;
        qreal x = (width() - icon - (small ? 0 : 7 + meter)) / 2;
        Design::drawGlyph(p, "mic", QRectF(x, (height() - icon) / 2, icon, icon), red);
        if (small)
            return;
        x += icon + 7;
        p.setPen(Qt::NoPen);
        p.setBrush(red);
        for (const qreal level : std::as_const(levels)) {
            const qreal high = std::max(bar, level * (height() - 12));
            p.drawRoundedRect(QRectF(x, (height() - high) / 2, bar, high), bar / 2, bar / 2);
            x += bar + gap;
        }
    }
};

// A wrapped line of text that is as high as its text needs at its width. A form in a scroll area
// keeps the height-for-width of a label's first text, so this one has none for it to keep.
class Note : public QLabel {
  public:
    explicit Note(QWidget *parent = nullptr) : QLabel(parent) {
        setProperty("muted", true);
        setWordWrap(true);
        setTextInteractionFlags(Qt::TextSelectableByMouse);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }
    int heightAt(int width) const { return std::max(0, heightForWidth(std::max(1, width))); }
    bool hasHeightForWidth() const override { return false; }
    QSize sizeHint() const override { return {QLabel::sizeHint().width(), heightAt(width())}; }
    QSize minimumSizeHint() const override { return {0, heightAt(width())}; }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        QLabel::resizeEvent(event);
        if (heightAt(width()) != height())
            updateGeometry();
    }
};
} // namespace

namespace Words {

QString term(const QString &text) {
    const auto word = trimmed(text.simplified());
    const auto letters =
        std::any_of(word.begin(), word.end(), [](QChar c) { return c.isLetter(); });
    return letters && word.toUcs4().size() <= maxTerm ? word : QString();
}
bool isWord(const QString &text) {
    const auto word = term(text);
    return !word.isEmpty() && !text.trimmed().contains('\n') &&
           word.toUcs4().size() <= maxWordCharacters && word.count(' ') < maxWordCount;
}
QString sentenceAround(const QString &text, int from, int to) {
    static const QString ends = QStringLiteral(".!?…。！？\n");
    int start = std::clamp(from, 0, int(text.size())),
        stop = std::clamp(to, start, int(text.size()));
    while (start > 0 && !ends.contains(text[start - 1]))
        --start;
    while (stop < text.size() && !ends.contains(text[stop]))
        ++stop;
    if (stop < text.size() && text[stop] != '\n')
        ++stop;
    return text.mid(start, stop - start).simplified();
}
QStringList wordsIn(const QString &text) {
    QStringList words;
    for (const auto &piece : piecesOf(text))
        words << piece.word;
    return words;
}
QFont transcriptionFont(const QFont &font) {
    // One font for all of it: a mark from another font than its letter lands beside it.
    auto chosen = font;
    auto families = font.families();
    families.removeAll("Noto Sans");
    families.prepend("Noto Sans");
    chosen.setFamilies(families);
    return chosen;
}

class Row::Impl : public QObject {
  public:
    // What the row can be about: the whole original, or one word picked from it.
    struct Subject {
        Word word;
        // As it is read aloud: a sentence keeps its punctuation.
        QString aloud;
        // The language it probably is, as long as nobody has named it. Only for its sounds.
        QString guess;
        // A translation into this language is on its way.
        QString expected;
        // From the core: the language it is spoken in, whether anything here can speak it, and
        // whether that voice may stress the wrong syllable.
        QString language;
        bool speech = true, uncertain = false, described = false;

        QString spoken() const {
            return described ? language : word.source.isEmpty() ? guess : word.source;
        }
        // The translation names the language: "en" does not contradict "en-US", and says less.
        // Returns whether the sounds are other ones now.
        bool name(const QString &source) {
            if (source.isEmpty() || source == "auto" || baseOf(source) == baseOf(word.source))
                return false;
            word.source = source;
            if (described && baseOf(source) == appLanguage(language))
                return false; // Guessed right.
            described = false;
            return true;
        }
    };
    enum class Sound { Idle, Loading, Playing };
    enum class Saying { Idle, Waiting, Recording, Checking };

    Row *row;
    Place place;
    std::function<void(int)> grow;
    Subject whole, part;
    // The row is about `part`: selected in the translator, or `chosen` from the chips.
    bool picked = false;
    int chosen = -1;
    QList<Piece> pieces;
    bool chipsOpen = false;
    // The translation the whole text belongs to; its dictionary entry comes with the same id.
    QString request;
    int describing = 0, playing = 0, checking = 0, translating = 0;
    // The question about the word waits until the translator is on the screen.
    bool waiting = false;
    Sound sound = Sound::Idle;
    bool soundSlow = false;
    Saying saying = Saying::Idle;
    int sayingTurn = 0;
    // The line under the row says why something failed, and not what was understood.
    bool problemShown = false;
    // The height `grow` knows about.
    int taken = 0;
    QTimer pause;
    QLabel *ipa;
    Note *meaning, *answer;
    GlassButton *back, *normal, *slow, *choose;
    SayButton *say;
    WordChips *chips;
    Vocabulary::SaveButton *save;
    Dictation::Clip *clip = nullptr;

    Impl(Row *row, Place place, std::function<void(int)> grow)
        : QObject(row), row(row), place(place), grow(std::move(grow)) {
        const auto add = [row](auto *widget) {
            widget->setParent(row);
            return widget;
        };
        back = add(rowButton("back", {}, "wordBack"));
        describeButton(back, UiText::tr("Back to the whole text"));
        ipa = add(new QLabel);
        ipa->setObjectName("wordTranscription");
        ipa->setTextFormat(Qt::PlainText);
        ipa->setLayoutDirection(Qt::LeftToRight);
        ipa->setTextInteractionFlags(Qt::TextSelectableByMouse);
        ipa->setFont(transcriptionFont(Design::textFont(ipa->font())));
        normal = add(rowButton("speak", {}, "wordListen"));
        slow = add(rowButton({}, {}, "wordListenSlowly"));
        for (auto *button : {normal, slow}) {
            // The one that is heard stays tinted until it is over.
            button->setCheckable(true);
            button->setProperty("toggle", true);
        }
        choose = add(rowButton({}, UiText::tr("Words…"), "wordChoose"));
        choose->setCheckable(true);
        choose->setProperty("toggle", true);
        describeButton(choose, UiText::tr("Choose a word of the sentence to hear, check or keep"));
        say = add(new SayButton(UiText::tr("Say it")));
        say->setObjectName("wordSay");
        say->setProperty("quiet", true);
        say->setMinimumHeight(barHeight);
        say->setFocusPolicy(Qt::TabFocus);
        meaning = add(new Note);
        meaning->setObjectName("wordMeaning");
        meaning->setWordWrap(place == Place::Popup);
        meaning->setTextFormat(place == Place::Popup ? Qt::RichText : Qt::PlainText);
        save = add(new Vocabulary::SaveButton);
        save->setFocusPolicy(Qt::TabFocus);
        answer = add(new Note);
        answer->setObjectName("wordAnswer");
        chips = add(new WordChips(row));
        chips->chosen = [this](int index) { index == chosen ? leaveWord() : chooseWord(index); };
        chips->turned = [this] { refresh(); };
        for (auto *widget : std::initializer_list<QWidget *>{back, ipa, normal, slow, choose, say,
                                                             meaning, answer, chips})
            widget->hide();

        pause.setSingleShot(true);
        pause.setInterval(250);
        connect(&pause, &QTimer::timeout, this, [this] { ask(); });
        connect(back, &QPushButton::clicked, this, [this] { leaveWord(); });
        connect(normal, &QPushButton::clicked, this, [this] { listen(false); });
        connect(slow, &QPushButton::clicked, this, [this] { listen(true); });
        connect(say, &QPushButton::clicked, this, [this] { pressSay(); });
        connect(choose, &QPushButton::clicked, this, [this] {
            openChips(!chipsOpen);
            refresh();
        });
        // A key does nothing the row does not offer.
        const auto press = [](QAbstractButton *button) {
            if (button->isVisible())
                button->click();
        };
        shortcut(listenKeys(false), [press](Impl *front) { press(front->normal); });
        shortcut(listenKeys(true), [press](Impl *front) { press(front->slow); });
        shortcut(sayKeys(), [press](Impl *front) { press(front->say); });
        shortcut(QKeySequence(Qt::CTRL | Qt::Key_S), [press](Impl *front) { press(front->save); });
        Dictation::whenRecognizerChanges(this, [this] { refresh(); });
        registry().rows.append(this);
        row->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        row->hide();
    }
    ~Impl() override {
        if (playing && registry().sounding == playing)
            registry().sounding = 0;
        registry().rows.removeAll(this);
    }

    static QKeySequence listenKeys(bool slowly) {
        return slowly ? QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_P)
                      : QKeySequence(Qt::CTRL | Qt::Key_P);
    }
    static QKeySequence sayKeys() { return {Qt::CTRL | Qt::Key_M}; }
    static void describeButton(QAbstractButton *button, const QString &name) {
        describe(button, name, name);
    }
    // The popup and the translator behind it both have a row, and while the popup is active Qt
    // also offers it the keys of the window it belongs to. So whichever shortcut fires, the row
    // in front acts.
    void shortcut(const QKeySequence &keys, const std::function<void(Impl *)> &press) {
        auto *shortcut = new QShortcut(keys, row);
        shortcut->setAutoRepeat(false);
        const auto fire = [press] {
            for (auto *each : std::as_const(registry().rows))
                if (each->row->isVisible() && each->row->window() == QApplication::activeWindow()) {
                    press(each);
                    return;
                }
        };
        connect(shortcut, &QShortcut::activated, this, fire);
        connect(shortcut, &QShortcut::activatedAmbiguously, this, fire);
    }

    Subject &now() { return picked ? part : whole; }
    const Subject &now() const { return picked ? part : whole; }
    // Settings → Words, "Show how a word is pronounced".
    static bool offered() { return savedOptions()["enabled"].toBool(true); }

    // ----- What it shows -----

    void refresh() {
        const auto &subject = now();
        const bool word = isWord(subject.word.term), offers = offered();
        const bool speaks = offers && registry().available && subject.speech;
        back->setVisible(chosen >= 0);
        ipa->setVisible(offers && !subject.word.ipa.isEmpty());
        normal->setVisible(speaks);
        slow->setVisible(speaks);
        describeListening();
        choose->setVisible(!picked && !pieces.isEmpty() && (offers || savesWords()));
        choose->setChecked(chipsOpen);
        // Asking what understands speech can send a question of its own, so not while hidden.
        const bool looked = place == Place::Popup || row->window()->isVisible();
        say->setVisible(
            offers && word &&
            (saying != Saying::Idle || (looked && !Dictation::recognizer().name.isEmpty())));
        describeSaying();
        describeMeaning();
        chips->setVisible(chipsOpen);
        answer->setVisible(!answer->text().isEmpty());

        // Save hears of a word a moment later than the row, and appears then.
        const auto buttons = std::initializer_list<QWidget *>{back, ipa, normal, choose, say};
        const bool something = (savesWords() && !subject.word.term.isEmpty()) ||
                               std::any_of(buttons.begin(), buttons.end(),
                                           [](auto *each) { return !each->isHidden(); });
        const bool visible =
            !subject.aloud.isEmpty() && something && (place == Place::Popup || word || picked);
        const auto *outer = row->parentWidget() ? row->parentWidget()->layout() : nullptr;
        const int height =
            visible ? arrange(row->width(), false) + (outer ? outer->spacing() : 0) : 0;
        const int extra = height - std::exchange(taken, height);
        // Room is made before the row appears or grows, and given back after it went. Showing a
        // widget lays out its window at once, which would make the window taller for good.
        if (grow && extra > 0)
            grow(extra);
        row->setVisible(visible);
        row->updateGeometry();
        if (grow && extra < 0)
            grow(extra);
        arrange(row->width(), true);
    }

    // Places everything for a width; returns the height it takes. With `apply` false it only
    // measures.
    int arrange(int width, bool apply) {
        if (apply)
            arrangeBar(width);
        int y = barHeight;
        const auto line = [&](QWidget *widget, int height) {
            if (widget->isHidden())
                return;
            if (apply)
                widget->setGeometry(0, y + lineGap, width, height);
            y += lineGap + height;
        };
        if (place == Place::Popup)
            line(meaning, meaning->heightAt(width));
        line(answer, answer->heightAt(width));
        line(chips, chips->heightAt(width));
        if (apply && !chips->isHidden())
            chips->arrange();
        return y;
    }
    // One line. In a narrow place the text of Save goes first, then the text of Say it; then the
    // transcription ends in "…" and its tooltip has the whole.
    void arrangeBar(int width) {
        // The style sheet sets the font sizes when a widget is polished, not before.
        for (auto *widget : std::initializer_list<QWidget *>{ipa, slow, choose, say, meaning, save})
            widget->ensurePolished();
        const auto shown = [](QWidget *widget) { return !widget->isHidden(); };
        const auto wide = [](GlassButton *button) {
            // The hint is made for a capsule; without one the text needs less room around it.
            return button->sizeHint().width() - 14;
        };
        const auto text = "/" + now().word.ipa + "/";
        const int whole = shown(ipa) ? ipa->fontMetrics().horizontalAdvance(text) + 2 : 0;
        int fixed = 0;
        for (auto *button : {back, normal, slow, choose})
            if (shown(button))
                fixed += (button == slow     ? slowWidth()
                          : button == choose ? wide(choose)
                                             : buttonWidth) +
                         buttonGap;
        if (shown(ipa))
            fixed += 2 * buttonGap;
        bool saveText = true, sayText = true;
        const auto needed = [&] {
            const auto optional = [&](GlassButton *button, bool withText) {
                button->setProperty("compact", !withText);
                return shown(button) ? (withText ? wide(button) : buttonWidth) + buttonGap : 0;
            };
            return fixed + whole + optional(say, sayText) + optional(save, saveText);
        };
        int need = needed();
        if (need > width) {
            saveText = false;
            need = needed();
        }
        if (need > width) {
            sayText = false;
            need = needed();
        }
        // The first letters of a long one say nothing, so then it is left out.
        const int room = whole - std::max(0, need - width);
        const bool legible = shown(ipa) && room >= std::min(whole, 40);
        ipa->setText(legible ? ipa->fontMetrics().elidedText(text, Qt::ElideRight, room)
                             : QString());
        ipa->setToolTip(ipa->text() == text ? QString() : text);
        ipa->setAccessibleName(UiText::tr("Transcription: %1").arg(now().word.ipa));

        int x = 0;
        const auto put = [&](QWidget *widget, int wide, int after = buttonGap) {
            if (!shown(widget))
                return;
            widget->setGeometry(x, 0, wide, barHeight);
            x += wide + after;
        };
        put(back, buttonWidth);
        put(ipa, legible ? room : 0, legible ? 3 * buttonGap : 0);
        put(normal, buttonWidth);
        put(slow, slowWidth());
        put(choose, wide(choose));
        put(say, sayText ? wide(say) : buttonWidth);
        if (shown(save)) {
            const int saveWidth = saveText ? wide(save) : buttonWidth;
            const int left = std::max(x, width - saveWidth);
            save->setGeometry(left, 0, saveWidth, barHeight);
            width = left - buttonGap;
        }
        for (auto *button : std::initializer_list<QWidget *>{say, save})
            button->update();
        if (place == Place::Translator && shown(meaning)) {
            // The free space of the bar: there is no line of its own beside the button.
            const int free = width - x - buttonGap;
            const auto &translation = now().word.translation;
            meaning->setText(
                free < 40 ? QString()
                          : meaning->fontMetrics().elidedText(translation, Qt::ElideRight, free));
            meaning->setToolTip(translation);
            meaning->setGeometry(x + buttonGap, 0, std::max(0, free), barHeight);
        }
    }
    int slowWidth() const {
        return slow->fontMetrics().horizontalAdvance(speedText(slowSpeed())) + 18;
    }

    void describeListening() {
        // Some voices stress the wrong syllable in some languages, or get a sound wrong. They are
        // worth hearing, but nobody should learn from them unwarned.
        const auto warning =
            now().uncertain
                ? UiText::tr("This voice may stress the wrong syllable in this language, or get "
                             "a sound wrong.")
                : QString();
        const auto show = [&](GlassButton *button, bool slowly) {
            const auto state = sound != Sound::Idle && soundSlow == slowly ? sound : Sound::Idle;
            const auto speed = speedText(slowSpeed());
            const auto name = slowly ? UiText::tr("Listen slowly") : UiText::tr("Listen");
            button->setProperty("glyph", state == Sound::Playing   ? "stop"
                                         : state == Sound::Loading ? "more"
                                         : slowly                  ? ""
                                                                   : "speak");
            button->setText(slowly && state == Sound::Idle ? speed : QString());
            button->setChecked(state != Sound::Idle);
            const auto keys = nativeKeys(listenKeys(slowly));
            describe(button,
                     state == Sound::Playing   ? UiText::tr("Stop")
                     : state == Sound::Loading ? UiText::tr("Getting the sound…")
                                               : name,
                     state == Sound::Playing   ? UiText::tr("Stop · %1").arg(keys)
                     : state == Sound::Loading ? UiText::tr("Getting the sound… Press to stop.")
                                               : UiText::tr("%1 · %2").arg(name, keys),
                     warning);
            button->update();
        };
        show(normal, false);
        show(slow, true);
    }
    void describeSaying() {
        const bool records = saying == Saying::Recording || saying == Saying::Waiting;
        say->setRecording(records);
        say->setProperty("glyph", saying == Saying::Checking ? "more" : "mic");
        const auto keys = nativeKeys(sayKeys());
        if (records)
            describe(say, UiText::tr("Listening. Press when you have said it."),
                     UiText::tr("Listening. Press when you have said it."));
        else if (saying == Saying::Checking)
            describe(say, UiText::tr("Checking what was understood…"),
                     UiText::tr("Checking what was understood… Press to stop."));
        else
            describe(say, UiText::tr("Say it"),
                     UiText::tr("Say it yourself and see what is understood · %1").arg(keys));
        say->update();
    }
    // A word chosen in the popup has a line with its translation. In the translator the word is
    // marked in the text above, and its translation takes the free space of the bar.
    void describeMeaning() {
        const auto &word = part.word;
        const bool shown = picked && (place == Place::Popup || !word.translation.isEmpty());
        meaning->setVisible(shown);
        if (!shown || place == Place::Translator)
            return;
        const auto translation = translating ? QString("…") : word.translation;
        meaning->setFont(Design::textFont(meaning->font(), word.source));
        meaning->setText(
            QString("<span style=\"font-weight:600; color:%1\">%2</span>%3")
                .arg(Design::theme().ink().name(), word.term.toHtmlEscaped(),
                     translation.isEmpty() ? QString() : " — " + translation.toHtmlEscaped()));
        meaning->setAccessibleName(translation.isEmpty() ? word.term
                                                         : word.term + " — " + translation);
    }

    // ----- The line under it -----

    void forget() {
        answer->clear();
        answer->setToolTip({});
        problemShown = false;
    }
    // `spoken` is the same without marks, for a screen reader.
    void showAnswer(const QString &html, const QString &spoken) {
        problemShown = false;
        answer->setTextFormat(Qt::RichText);
        answer->setText(html);
        answer->setToolTip({});
        announce(spoken);
    }
    void showProblem(const QString &message, const QString &detail = {}) {
        problemShown = true;
        answer->setTextFormat(Qt::PlainText);
        answer->setText(message);
        answer->setToolTip(detail);
        announce(message);
    }
    void announce(const QString &text) {
        answer->setAccessibleName(text);
        refresh();
        QAccessibleEvent event(answer, QAccessible::Alert);
        QAccessible::updateAccessibility(&event);
    }

    // ----- What it is about -----

    // Asks what is not known yet: at once, or after a pause while a text is typed or selected.
    void askSoon(bool typing) {
        describing = translating = 0;
        waiting = false;
        if (typing) {
            save->setWord({});
            pause.start();
        } else
            ask();
    }
    void ask() {
        pause.stop();
        // The translator is filled in while it is hidden, too. Its questions wait until someone
        // looks; the popup's are asked before it appears, so that it appears complete.
        waiting = place == Place::Translator && !row->isHidden() && !row->isVisible();
        if (waiting) {
            // A word that was just saved gets what arrives in the meantime.
            if (save->pressed())
                keep();
            return;
        }
        keep();
        if (row->isHidden())
            return;
        if (offered() && !now().described) {
            describing = ++registry().lastRequest;
            send({{"type", "pronounce_describe"},
                  {"id", describing},
                  {"text", now().aloud},
                  {"language", now().spoken()}});
        }
        askTranslation();
    }
    // The settings changed. What is shown stays until the new answer is there.
    void askAgain() {
        whole.described = part.described = false;
        if (!now().aloud.isEmpty() && !pause.isActive())
            ask();
    }
    // Save hears of everything that became known, and takes its place in the bar.
    void keep() {
        auto word = now().word;
        // The transcription belongs to a language. The core finds it when the language is known.
        if (word.source.isEmpty() || !now().described)
            word.ipa.clear();
        save->setWord(word);
        save->expect(expected());
        arrangeBar(row->width());
    }
    // Where the translation goes to that is on its way for the word in the row. One of a chosen
    // word is asked for when the one of the text is there.
    QString expected() const {
        if (!picked)
            return whole.expected;
        if (translating)
            return part.word.target;
        return part.word.translation.isEmpty() ? whole.expected : QString();
    }
    // One word of a text that was just translated. For a word that is only selected in the
    // translator this happens by itself, so not where translating waits for a press.
    void askTranslation() {
        const auto &word = part.word;
        if (!picked || translating || !word.translation.isEmpty() || word.target.isEmpty() ||
            (place == Place::Translator && Modes::host().config &&
             !Modes::host().config()["translate_as_you_type"].toBool(true)))
            return;
        translating = ++registry().lastRequest;
        send({{"type", "vocab_translate"},
              {"id", translating},
              {"term", word.term},
              {"source", word.source},
              {"target", word.target}});
        save->expect(expected());
    }
    void setWhole(const QString &text, const QString &language) {
        quiet();
        picked = false;
        chosen = -1;
        whole = {};
        whole.word.term = term(text);
        whole.word.source = language;
        whole.aloud = isWord(whole.word.term) ? whole.word.term : text;
        request.clear();
        pieces = place == Place::Popup && !text.isEmpty() && !isWord(whole.word.term)
                     ? piecesOf(text)
                     : QList<Piece>{};
        openChips(false);
    }
    void setPart(const QString &text, const QString &sentence) {
        quiet();
        picked = true;
        part = {};
        part.word.term = term(text);
        part.word.source = whole.word.source;
        // A language guessed from the sentence beats one guessed from a word.
        part.guess = appLanguage(whole.spoken());
        part.word.target = whole.word.target;
        part.word.context = sentence;
        part.aloud = part.word.term;
    }
    void openChips(bool open) {
        chipsOpen = open && !pieces.isEmpty();
        if (chipsOpen)
            chips->setWords(pieces, whole.word.source);
    }
    void chooseWord(int index) {
        const auto piece = pieces.value(index);
        setPart(piece.word, sentenceAround(whole.aloud, piece.from, piece.to));
        chosen = index;
        chips->mark(index);
        refresh();
        askSoon(false);
        refresh();
    }
    void leaveWord() {
        if (!picked)
            return;
        quiet();
        picked = false;
        chosen = -1;
        chips->mark(-1);
        refresh();
        askSoon(false);
    }
    // The dictionary entry of a translation: what kind of word it is, and what it means.
    void learn(const QJsonObject &entry) {
        if (request.isEmpty() || entry["request_id"].toString() != request)
            return;
        const auto groups = entry["groups"].toArray(), definitions = entry["definitions"].toArray();
        const auto first = definitions.isEmpty() ? QJsonObject{} : definitions[0].toObject();
        auto &word = whole.word;
        word.partOfSpeech =
            groups.isEmpty() ? first["pos"].toString() : groups[0].toObject()["pos"].toString();
        word.definition = first["text"].toString();
        // The definition of the same kind of word, where there is one.
        for (const auto &value : definitions)
            if (value.toObject()["pos"].toString() == word.partOfSpeech) {
                word.definition = value.toObject()["text"].toString();
                break;
            }
        if (!picked)
            keep();
    }

    // ----- Listening -----

    void listen(bool slowly) {
        if (sound != Sound::Idle && soundSlow == slowly) {
            endSound();
            refresh();
        } else
            speak(slowly);
    }
    void speak(bool slowly) {
        if (!offered() || now().aloud.isEmpty())
            return;
        // The microphone would hear the voice instead of the person.
        endSaying();
        if (problemShown)
            forget();
        sound = Sound::Loading;
        soundSlow = slowly;
        playing = registry().sounding = ++registry().lastRequest;
        refresh();
        send({{"type", "pronounce_speak"},
              {"id", playing},
              {"text", now().aloud},
              {"language", now().spoken()},
              {"slow", slowly}});
    }
    void endSound() {
        if (std::exchange(playing, 0))
            send({{"type", "pronounce_stop"}});
        sound = Sound::Idle;
    }

    // ----- Saying it -----

    void pressSay() {
        if (say->isHidden())
            return;
        if (saying == Saying::Recording)
            clip->finish();
        else if (saying != Saying::Idle) {
            endSaying();
            refresh();
        } else
            startSaying();
    }
    void startSaying() {
        forget();
        saying = Saying::Waiting;
        const int turn = ++sayingTurn;
        if (registry().sounding) {
            // The microphone opens when the voice is silent (see soundEnded).
            send({{"type", "pronounce_stop"}});
            const int waiting = registry().sounding;
            QTimer::singleShot(700, this, [this, turn, waiting] {
                if (saying == Saying::Waiting && sayingTurn == turn) {
                    if (registry().sounding == waiting)
                        registry().sounding = 0;
                    record();
                }
            });
            refresh();
        } else
            record();
    }
    void soundEnded() {
        if (saying == Saying::Waiting)
            record();
    }
    void record() {
        if (!clip) {
            clip = new Dictation::Clip(this);
            clip->level = [this](qreal level) {
                say->hear(level);
                // Only now the microphone hears something.
                if (!answer->text().isEmpty())
                    return;
                const auto text = UiText::tr("Listening… Say “%1” now.").arg(now().word.term);
                showAnswer(text.toHtmlEscaped(), text);
            };
            clip->finished = [this](const QString &path) { check(path); };
            clip->failed = [this](const QString &message, const QString &detail) {
                saying = Saying::Idle;
                message.isEmpty() ? forget() : showProblem(message, detail);
                refresh();
            };
        }
        saying = Saying::Recording;
        qApp->installEventFilter(this);
        refresh();
        clip->start(sayLongest, sayPause);
    }
    void check(const QString &path) {
        saying = Saying::Checking;
        const auto text = UiText::tr("Checking what was understood…");
        showAnswer(text, text);
        checking = ++registry().lastRequest;
        send({{"type", "pronounce_check"},
              {"id", checking},
              {"path", path},
              {"text", now().word.term},
              {"language", now().spoken()}});
    }
    // Ends a recording, or a check whose answer nobody waits for any more.
    void endSaying() {
        if (saying == Saying::Idle)
            return;
        if (clip)
            clip->cancel();
        if (std::exchange(checking, 0))
            send({{"type", "pronounce_stop"}});
        saying = Saying::Idle;
        forget();
    }
    // Esc ends the recording or the check, and leaves the popup open.
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (saying == Saying::Idle) {
            qApp->removeEventFilter(this);
            return false;
        }
        const auto type = event->type();
        if (type != QEvent::ShortcutOverride && type != QEvent::KeyPress)
            return false;
        auto *widget = qobject_cast<QWidget *>(watched);
        if (static_cast<QKeyEvent *>(event)->key() != Qt::Key_Escape || !widget ||
            widget->window() != row->window() || QApplication::activePopupWidget())
            return false;
        if (type == QEvent::ShortcutOverride) {
            // As a key press, not as the shortcut that closes the window.
            event->accept();
            return true;
        }
        endSaying();
        refresh();
        return true;
    }
    void quiet() {
        endSound();
        endSaying();
        forget();
    }
    void showVerdict(const QJsonObject &message) {
        const auto verdict = message["verdict"].toString();
        if (verdict == "unheard") {
            showProblem(UiText::tr("Nothing was understood. Speak a little louder, closer to the "
                                   "microphone. A very short word may stay unheard even when you "
                                   "say it well."));
            return;
        }
        const auto heard = trimmed(message["heard"].toString().simplified());
        const auto same = [&](const QString &a, const QString &b) {
            return a.compare(b, Qt::CaseInsensitive) == 0;
        };
        QString text = UiText::tr("Understood as “%1”.").arg(heard);
        if (verdict == "match" && !same(heard, now().word.term))
            text = UiText::tr("Understood as “%1”, which sounds the same.").arg(heard);
        QString html = text.toHtmlEscaped(), spoken = text;
        // The sounds that were understood differently: underlined and bold, not only red. Where
        // nothing was right there is nothing to point out.
        QString marked;
        QStringList missed;
        const auto parts = message["parts"].toArray();
        const bool some = std::any_of(parts.begin(), parts.end(), [](const auto &part) {
            return part.toObject()["ok"].toBool();
        });
        for (const auto &value : parts) {
            const auto part = value.toObject();
            const auto letters = part["text"].toString();
            if (part["ok"].toBool()) {
                marked += letters.toHtmlEscaped();
                continue;
            }
            missed << letters.trimmed();
            marked += QString("<span style=\"color:%1; font-weight:700; "
                              "text-decoration:underline\">%2</span>")
                          .arg(Design::errorColor().name(), letters.toHtmlEscaped());
        }
        if (verdict != "match" && some && !missed.isEmpty()) {
            QStringList escaped;
            for (const auto &family : transcriptionFont(answer->font()).families()) {
                auto name = family;
                name.replace('\\', "\\\\").replace('\'', "\\'");
                escaped << "'" + name.toHtmlEscaped() + "'";
            }
            html += " " +
                    UiText::tr("Different: %1")
                        .toHtmlEscaped()
                        .arg(QString("<span dir=\"ltr\" style=\"font-family:%1; color:%2\">/%3/</span>")
                                 .arg(escaped.join(','), Design::theme().ink().name(), marked));
            spoken += " " + UiText::tr("Different: %1").arg(missed.join(", "));
        }
        showAnswer(html, spoken);
    }

    // ----- Answers -----

    void receive(const QJsonObject &message) {
        const auto type = message["type"].toString();
        const int id = message["id"].toInt();
        if (!id)
            return;
        if (type == "pronounce_described" && id == describing) {
            describing = 0;
            auto &subject = now();
            subject.described = true;
            subject.language = message["language"].toString();
            subject.speech = message["speech"].toBool(true);
            subject.uncertain = message["stress_uncertain"].toBool();
            subject.word.ipa = isWord(subject.word.term) ? message["ipa"].toString() : QString();
            refresh();
            keep();
        } else if (type == "pronounce_playing" && id == playing) {
            const auto phase = message["phase"].toString();
            sound = phase == "loading"   ? Sound::Loading
                    : phase == "playing" ? Sound::Playing
                                         : Sound::Idle;
            if (sound == Sound::Idle)
                playing = 0;
            refresh();
        } else if (type == "pronounce_checked" && id == checking) {
            checking = 0;
            saying = Saying::Idle;
            showVerdict(message);
        } else if (type == "pronounce_error" && (id == playing || id == checking)) {
            if (id == playing) {
                playing = 0;
                sound = Sound::Idle;
            } else {
                checking = 0;
                saying = Saying::Idle;
            }
            showProblem(BackendMessages::translate(message["text"].toString()));
        }
    }
    // Whether the message answers this row's question for the translation of one word.
    bool receiveTranslation(const QJsonObject &message) {
        if (!translating || message["id"].toInt() != translating)
            return false;
        translating = 0;
        part.word.translation = message["translation"].toString();
        refresh();
        keep();
        const auto problem = message["text"].toString();
        if (part.word.translation.isEmpty() && !problem.isEmpty())
            showProblem(problem);
        return true;
    }
};

Row::Row(Place place, std::function<void(int)> grow, QWidget *parent) : QWidget(parent) {
    setObjectName("wordRow");
    impl = std::make_unique<Impl>(this, place, std::move(grow));
}
Row::~Row() = default;
QSize Row::sizeHint() const { return {320, impl->arrange(width(), false)}; }
QSize Row::minimumSizeHint() const { return {120, impl->arrange(width(), false)}; }
bool Row::event(QEvent *event) {
    // Save changed its text or went away.
    if (event->type() == QEvent::LayoutRequest)
        impl->arrange(width(), true);
    else if (impl && (event->type() == QEvent::ApplicationFontChange ||
                      event->type() == QEvent::PaletteChange ||
                      event->type() == QEvent::StyleChange)) {
        impl->ipa->setFont(transcriptionFont(Design::textFont(font())));
        impl->describeMeaning();
        impl->arrange(width(), true);
    }
    return QWidget::event(event);
}
void Row::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    // Another width can need another number of lines.
    if (event->size().width() != event->oldSize().width())
        impl->refresh();
}
void Row::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    impl->refresh();
    if (impl->waiting)
        impl->ask();
}
void Row::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    // Nothing on the screen would say that the microphone is open. (Hidden the first time while it
    // is being built.)
    if (impl)
        impl->endSaying();
}
void Row::begin(const QString &text, const QString &source, bool typing) {
    const auto language = source == "auto" ? QString() : source;
    const auto next = term(text).isEmpty() && text.simplified().toUcs4().size() <= maxTerm
                          ? QString() // Numbers and punctuation only.
                          : text.trimmed();
    const auto aloud = isWord(term(next)) ? term(next) : next;
    if (!impl->picked && aloud == impl->whole.aloud &&
        (language.isEmpty() || language == impl->whole.word.source)) {
        if (!typing && impl->pause.isActive())
            impl->ask();
        return;
    }
    impl->setWhole(next, language);
    impl->refresh();
    impl->askSoon(typing);
}
void Row::expect(const QString &target) {
    impl->whole.expected = target;
    impl->save->expect(impl->expected());
}
void Row::translated(const QJsonObject &message) {
    auto &whole = impl->whole;
    const auto source = message["source"].toString();
    whole.word.translation = message["text"].toString();
    whole.word.target = message["target"].toString();
    whole.expected.clear();
    bool other = whole.name(source);
    impl->request = message["request_id"].toString();
    impl->learn(registry().entry);
    if (impl->picked) {
        impl->part.word.target = whole.word.target;
        other = impl->part.name(source);
    }
    if (other)
        impl->askSoon(false);
    else {
        impl->askTranslation();
        impl->keep();
    }
    impl->refresh();
}
void Row::pick(const QString &text, const QString &sentence) {
    const auto word = term(text);
    if (impl->picked && word == impl->part.word.term && sentence == impl->part.word.context)
        return;
    impl->setPart(word, sentence);
    impl->refresh();
    impl->askSoon(true);
}
void Row::unpick() { impl->leaveWord(); }
void Row::speak(bool slow) { impl->speak(slow); }
void Row::stop() {
    impl->quiet();
    impl->openChips(false);
    if (impl->chosen >= 0)
        impl->leaveWord();
    impl->whole.expected.clear();
    impl->save->leave();
    impl->refresh();
}
const Word &Row::word() const { return impl->now().word; }

// ----- Messages --------------------------------------------------------------------------

bool receive(const QJsonObject &message) {
    const auto type = message["type"].toString();
    auto &all = registry();
    if (type == "dictionary_entry") {
        all.entry = message;
        for (auto *row : std::as_const(all.rows))
            row->learn(message);
        return false;
    }
    if (type == "vocab_translation" || type == "vocab_error")
        return std::any_of(all.rows.begin(), all.rows.end(),
                           [&](auto *row) { return row->receiveTranslation(message); });
    if (!type.startsWith("pronounce_"))
        return false;
    if (type == "pronounce_engines") {
        const bool before = std::exchange(all.available, message["available"].toBool());
        // Another voice, accent or speed, or a program installed since: what the rows show is
        // asked for again.
        const auto options = savedOptions();
        const bool news = message != all.engines || options != all.options;
        all.engines = message;
        all.options = options;
        for (auto *row : std::as_const(all.rows)) {
            row->refresh();
            if (news)
                row->askAgain();
        }
        if (before != all.available)
            tell(all.watchers);
        tell(all.engineWatchers);
        return true;
    }
    if (type == "pronounce_download_progress") {
        const int id = message["id"].toInt();
        if (id && id == all.downloadId) {
            all.downloadVoice = message["voice_id"].toString();
            all.downloadPercent = message["percent"].toInt();
            all.downloadDone = message["downloaded"].toInteger();
            all.downloadTotal = message["total"].toInteger();
            all.downloadText = BackendMessages::translate(message["text"].toString());
            all.downloadError.clear();
            tell(all.engineWatchers);
        }
        return true;
    }
    if (type == "pronounce_download_done") {
        const int id = message["id"].toInt();
        if (id && id == all.downloadId) {
            all.downloadId = 0;
            all.downloadVoice.clear();
            all.downloadPercent = 0;
            all.downloadDone = all.downloadTotal = 0;
            if (message["ok"].toBool()) {
                all.downloadError.clear();
                all.downloadText = UiText::tr("Voice installed and ready.");
            } else {
                all.downloadText.clear();
                all.downloadError = BackendMessages::translate(message["error"].toString());
            }
            tell(all.engineWatchers);
        }
        return true;
    }
    const int id = message["id"].toInt();
    const auto phase = message["phase"].toString();
    const bool failed = type == "pronounce_error";
    const bool over = failed || phase == "finished" || phase == "stopped";
    const auto problem =
        failed ? BackendMessages::translate(message["text"].toString()) : QString();
    if (over && id && id == all.listening) {
        all.listening = 0;
        if (failed && Modes::host().status)
            Modes::host().status(problem);
    }
    if (id && id == all.trial) {
        if (over) {
            all.trial = 0;
            all.trialSlow = false;
            all.trialPhase.clear();
            all.trialProblem = problem;
            tell(all.engineWatchers);
        } else if (type == "pronounce_playing") {
            all.trialPhase = phase;
            tell(all.engineWatchers);
        }
    }
    for (auto *row : std::as_const(all.rows))
        row->receive(message);
    if (over && id && id == all.sounding) {
        all.sounding = 0;
        for (auto *row : std::as_const(all.rows))
            row->soundEnded();
    }
    return true;
}
bool canSpeak() { return registry().available; }
void whenSpeechChanges(QObject *owner, std::function<void()> changed) {
    registry().watchers.append({owner, std::move(changed)});
}
void listen(const QString &text, const QString &language) {
    auto &all = registry();
    if (text.trimmed().isEmpty())
        return;
    if (all.listening && all.listeningTo == text) {
        all.listening = 0;
        send({{"type", "pronounce_stop"}});
        return;
    }
    all.listening = all.sounding = ++all.lastRequest;
    all.listeningTo = text;
    send({{"type", "pronounce_speak"},
          {"id", all.listening},
          {"text", text},
          {"language", language},
          {"slow", false}});
}

// ----- Settings --------------------------------------------------------------------------

namespace {
// A compact status capsule showing engine quality tier and readiness (Neural local, Cloud/local
// API, Robotic fallback, Unavailable).
class TierBadge : public QLabel {
    QString tone = "neutral";

    QColor dotColor() const {
        if (tone == "good")
            return Design::theme().accent;
        if (tone == "caution")
            return Design::warningColor();
        if (tone == "error")
            return Design::errorColor();
        return Design::theme().secondary();
    }

  public:
    explicit TierBadge(QWidget *parent = nullptr) : QLabel(parent) {
        setObjectName("pronunciationTierBadge");
        setTextFormat(Qt::PlainText);
        setContentsMargins(22, 4, 12, 4);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    }
    void setBadge(const QString &text, const QString &nextTone) {
        tone = nextTone;
        setProperty("tone", tone);
        setText(text);
        setAccessibleName(text);
        updateGeometry();
        update();
    }

  protected:
    void paintEvent(QPaintEvent *event) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        const QColor dot = dotColor();
        QColor fill = dot;
        fill.setAlpha(theme.dark ? 44 : 26);
        QColor edge = dot;
        edge.setAlpha(theme.highContrast ? 230 : (theme.dark ? 115 : 85));
        const QRectF body = QRectF(rect()).adjusted(.75, .75, -.75, -.75);
        p.setPen(QPen(edge, theme.highContrast ? 1.5 : 1));
        p.setBrush(fill);
        p.drawRoundedRect(body, body.height() / 2, body.height() / 2);
        p.setPen(Qt::NoPen);
        p.setBrush(dot);
        p.drawEllipse(QPointF(11.5, height() / 2.0), 3.5, 3.5);
        QLabel::paintEvent(event);
    }
};

// The names of the languages with a Piper voice, for a sentence.
QString languageNames(const QStringList &codes) {
    QStringList names;
    for (const auto &code : codes) {
        const auto *entry = Languages::find(appLanguage(code));
        names << (entry ? entry->localized : code);
    }
    names.removeDuplicates();
    names.sort(Qt::CaseInsensitive);
    return names.join(", ");
}

QString localeDisplay(const QString &code) {
    const auto normalized = code.toLower();
    if (normalized == "en-gb")
        return UiText::tr("English (UK)");
    if (normalized == "en-us")
        return UiText::tr("English (US)");
    const auto *entry = Languages::find(appLanguage(normalized));
    return entry ? entry->localized : code;
}

QString qualityDisplay(const QString &quality) {
    const auto q = quality.toLower();
    if (q == "high")
        return UiText::tr("High");
    if (q == "medium")
        return UiText::tr("Medium");
    if (q == "low")
        return UiText::tr("Low");
    if (q == "x_low" || q == "x-low")
        return UiText::tr("Very low");
    return quality;
}

bool isLocalHost(const QString &host) {
    const auto lower = host.toLower();
    return lower == "localhost" || lower == "127.0.0.1" || lower == "::1" || lower == "[::1]";
}

// Mirrors `provider::validate_endpoint` in Rust so users get instant URL safety feedback.
QString validateServerAddress(const QString &raw) {
    const auto trimmed = raw.trimmed();
    if (trimmed.isEmpty())
        return {};
    const QUrl url(trimmed, QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty())
        return UiText::tr("Enter a valid server address (for example http://127.0.0.1:8880/v1 or "
                          "https://api.openai.com/v1).");
    if (!url.userInfo().isEmpty())
        return UiText::tr("Put credentials in the Key field, not the server address.");
    const auto scheme = url.scheme().toLower();
    if (scheme != "https" && !(scheme == "http" && isLocalHost(url.host())))
        return UiText::tr("Use HTTPS for remote servers, or HTTP for localhost only.");
    return {};
}

// What was found, as the last `pronounce_engines` said it.
struct Voices {
    struct InstalledVoice {
        QString name, speaker, language, quality;
    };
    struct CatalogVoice {
        QString id, language, speaker, quality;
        qint64 bytes = 0;
        bool installed = false, languageCovered = false;
    };
    bool known = false, player = false, transcription = false, key = false, piperProgram = false;
    QSet<QString> ready;
    QStringList piper;
    QList<InstalledVoice> installedVoices;
    QList<CatalogVoice> catalog;
    QString piperFolder, piperProgramPath;

    static Voices found() {
        const auto &message = registry().engines;
        Voices voices;
        voices.known = message.contains("engines");
        voices.player = !message["player"].toString().isEmpty();
        voices.transcription = message["transcription"].toBool();
        voices.key = message["key"].toBool();
        voices.piperFolder = message["piper_folder"].toString();
        voices.piperProgramPath = message["piper_program"].toString();
        for (const auto &value : message["engines"].toArray()) {
            const auto engine = value.toObject();
            const auto id = engine["id"].toString();
            if (engine["ready"].toBool())
                voices.ready.insert(id);
            if (id == "piper")
                voices.piperProgram = engine["program"].toBool();
            for (const auto &language : engine["voices"].toArray())
                voices.piper << language.toString();
        }
        for (const auto &value : message["piper_voices"].toArray()) {
            const auto item = value.toObject();
            voices.installedVoices.append({item["name"].toString(), item["speaker"].toString(),
                                           item["language"].toString(),
                                           item["quality"].toString()});
        }
        for (const auto &value : message["piper_catalog"].toArray()) {
            const auto item = value.toObject();
            voices.catalog.append({item["id"].toString(), item["language"].toString(),
                                   item["speaker"].toString(), item["quality"].toString(),
                                   item["bytes"].toInteger(), item["installed"].toBool(),
                                   item["language_covered"].toBool()});
        }
        return voices;
    }

    QPair<QString, QString> tierBadge(const QString &engine, const QString &server) const {
        const bool espeak = ready.contains("espeak-ng"), piperReady = ready.contains("piper"),
                   system = ready.contains("speech-dispatcher");
        if (!known)
            return {UiText::tr("Checking voices…"), "neutral"};
        if (!player && engine != "speech-dispatcher" && (engine != "auto" || !system))
            return {UiText::tr("Unavailable · No audio player"), "error"};
        if (engine == "server") {
            if (server.isEmpty())
                return {UiText::tr("Speech server · Setup needed"), "caution"};
            if (!validateServerAddress(server).isEmpty())
                return {UiText::tr("Speech server · Invalid URL"), "error"};
            const QUrl url(server, QUrl::StrictMode);
            return isLocalHost(url.host())
                       ? QPair<QString, QString>{UiText::tr("Local server · Ready"), "good"}
                       : QPair<QString, QString>{UiText::tr("Cloud server · Ready"), "good"};
        }
        if (engine == "piper") {
            if (piperReady)
                return {UiText::tr("Neural local · Ready"), "good"};
            if (piperProgram)
                return {UiText::tr("Neural local · No voices"), "caution"};
            if (!piper.isEmpty())
                return {UiText::tr("Neural local · piper-tts missing"), "caution"};
            return {UiText::tr("Neural local · Not set up"), "caution"};
        }
        if (engine == "espeak-ng")
            return espeak ? QPair<QString, QString>{UiText::tr("Robotic fallback · espeak-ng"),
                                                    "caution"}
                          : QPair<QString, QString>{UiText::tr("Robotic fallback · Not found"),
                                                    "error"};
        if (engine == "speech-dispatcher")
            return system ? QPair<QString, QString>{UiText::tr("OS fallback · System speech"),
                                                    "neutral"}
                          : QPair<QString, QString>{UiText::tr("OS fallback · Not found"), "error"};
        if (piperReady)
            return {UiText::tr("Neural local · Piper active"), "good"};
        if (espeak)
            return {UiText::tr("Robotic fallback · espeak-ng active"), "caution"};
        if (system)
            return {UiText::tr("OS fallback · System speech active"), "neutral"};
        return {UiText::tr("Unavailable · No engine found"), "error"};
    }

    QString installedSummary() const {
        if (installedVoices.isEmpty()) {
            if (piper.isEmpty())
                return {};
            return UiText::tr("Installed Piper languages: %1").arg(languageNames(piper));
        }
        QStringList items;
        for (const auto &v : installedVoices) {
            const auto speaker = v.speaker.isEmpty() ? v.name : v.speaker;
            items << UiText::tr("%1 (%2 · %3)")
                         .arg(speaker, v.language, qualityDisplay(v.quality));
        }
        return UiText::tr("Installed Piper voices: %1").arg(items.join(", "));
    }

    // One plain sentence: what speaks with this choice, or what is missing. `server` is the
    // address on the page.
    QString explain(const QString &engine, const QString &server) const {
        const bool espeak = ready.contains("espeak-ng"), piperReady = ready.contains("piper"),
                   system = ready.contains("speech-dispatcher");
        if (!known)
            return UiText::tr("Looking for voices…");
        if (!player && engine != "speech-dispatcher" && (engine != "auto" || !system))
            return UiText::tr("No program that plays sound was found. Install pw-play (pipewire) "
                              "or paplay (pulseaudio-utils).");
        if (engine == "server") {
            if (server.isEmpty())
                return UiText::tr("Choose a preset below or enter the address of your speech "
                                  "server.");
            const auto urlError = validateServerAddress(server);
            if (!urlError.isEmpty())
                return urlError;
            return UiText::tr("Your speech server speaks. A word is asked for once, then "
                              "its sound is kept on this computer.");
        }
        if (engine == "espeak-ng")
            return espeak ? UiText::tr("espeak-ng speaks: fast and clear, but robotic. Choose "
                                       "Piper or a speech server for natural voices.")
                          : UiText::tr("espeak-ng was not found. Install the package espeak-ng.");
        if (engine == "speech-dispatcher")
            return system ? UiText::tr("The speech service of your system speaks, with the voice "
                                       "that is set there.")
                          : UiText::tr("spd-say was not found. Install speech-dispatcher.");
        if (piperReady)
            return engine == "piper" || !espeak
                       ? UiText::tr("Piper speaks %1 locally with natural neural voices. Other "
                                    "languages need a voice file of their own.")
                             .arg(languageNames(piper))
                       : UiText::tr("Piper speaks %1 with natural neural voices, and espeak-ng "
                                    "falls back for every other language.")
                             .arg(languageNames(piper));
        if (engine == "piper")
            return !piper.isEmpty()
                       ? UiText::tr("Voice files were found, but not the piper-tts program. "
                                    "Install piper-tts (note: /usr/bin/piper is the gaming mouse "
                                    "tool).")
                   : piperProgram
                       ? UiText::tr("piper-tts is ready, but no voice files are installed yet. "
                                    "Download a curated voice below or choose an existing folder.")
                       : UiText::tr("Piper needs the piper-tts program and a voice file for each "
                                    "language. Download curated voices below.");
        if (espeak)
            return UiText::tr("espeak-ng speaks: clear, but robotic. For natural offline speech, "
                              "install piper-tts and download a neural voice below.");
        if (system)
            return UiText::tr("The speech service of your system speaks. Install espeak-ng for "
                              "clearer slow speech.");
        return UiText::tr("Nothing here can speak yet. Install espeak-ng (for transcriptions) and "
                          "piper-tts (for natural local voices).");
    }
    QString explainTranscription() const {
        return !known || transcription
                   ? UiText::tr("Transcriptions follow the rules of espeak-ng, also when another "
                                "voice speaks. They can be wrong for names and rare words, and "
                                "languages with unreliable rules have none.")
                   : UiText::tr("Transcriptions need espeak-ng, which was not found.");
    }
};
} // namespace

void addSettings(const Modes::SettingsPage &page, const QJsonObject &config) {
    const auto options = config["pronunciation"].toObject();
    page.addWidget(page.heading(UiText::tr("Pronunciation")));
    auto *show = new WrappingCheckBox(UiText::tr("Show how a word is pronounced"));
    show->setObjectName("pronunciationEnabled");
    show->setChecked(options["enabled"].toBool(true));
    page.addWidget(show);
    page.addWidget(page.help(
        UiText::tr("Beside a word in the quick popup and the translator: its transcription, "
                   "buttons to hear it at normal speed and slowly, and “Say it”, which shows what "
                   "is understood when you say it yourself.")));

    // The voice engine selector with explicit quality tiers.
    auto *engine = new GlassComboBox;
    engine->setObjectName("pronunciationEngine");
    engine->fitNarrowSpace();
    const QList<QPair<QString, QString>> engines{
        {"auto", UiText::tr("Automatic")},
        {"piper", UiText::tr("Piper · Neural local")},
        {"server", UiText::tr("Speech server · Cloud / local API")},
        {"espeak-ng", UiText::tr("espeak-ng · Robotic fallback")},
        {"speech-dispatcher", UiText::tr("System speech · OS fallback")}};
    for (const auto &[id, name] : engines)
        engine->addItem(name, id);
    engine->setCurrentIndex(std::max(0, engine->findData(options["engine"].toString("auto"))));
    engine->setToolTip(UiText::tr("Automatic prefers a natural local Piper voice for the language, "
                                  "then falls back to espeak-ng, then System speech. It never "
                                  "sends text to a speech server automatically."));
    page.addField(UiText::tr("Voice"), engine);

    auto *tierBadge = new TierBadge;
    page.addWidget(tierBadge);
    auto *status = new Note;
    status->setObjectName("pronunciationStatus");
    page.addWidget(status);

    // Quick preview & re-check controls right in Voice settings.
    auto *actions = new QWidget;
    auto *actionLayout = new QHBoxLayout(actions);
    actionLayout->setContentsMargins(0, 0, 0, 0);
    actionLayout->setSpacing(6);
    auto *attempt = new GlassButton(UiText::tr("Test voice"));
    attempt->setObjectName("pronunciationTry");
    attempt->setToolTip(UiText::tr("Plays a sample sentence at normal speed with the choices on "
                                   "this page, before you save them."));
    auto *attemptSlow = new GlassButton(UiText::tr("Test %1").arg(speedText(
        std::clamp(options["slow"].toDouble(.7), .5, .9))));
    attemptSlow->setObjectName("pronunciationTrySlow");
    attemptSlow->setToolTip(UiText::tr("Plays the sample sentence slowly at the selected slow "
                                       "speed."));
    auto *look = new GlassButton(UiText::tr("Check again"));
    look->setObjectName("pronunciationCheck");
    look->setToolTip(UiText::tr("Looks again for installed speech programs and Piper voices."));
    actionLayout->addWidget(attempt);
    actionLayout->addWidget(attemptSlow);
    actionLayout->addWidget(look);
    actionLayout->addStretch();
    page.addWidget(actions);

    // Quick 1-click UK / US accent switcher and slow speed selector.
    auto *accentRow = new QWidget;
    auto *accentRowLayout = new QHBoxLayout(accentRow);
    accentRowLayout->setContentsMargins(0, 0, 0, 0);
    auto *accentSurface = new GlassSurface;
    accentSurface->setObjectName("pronunciationEnglish");
    accentSurface->setProperty("radius", 30);
    auto *accentLayout = new QHBoxLayout(accentSurface);
    accentLayout->setContentsMargins(2, 2, 2, 2);
    accentLayout->setSpacing(0);
    auto *accentGroup = new QButtonGroup(accentSurface);
    accentGroup->setExclusive(true);
    auto *accentBritish = new GlassButton(UiText::tr("British (UK)"));
    accentBritish->setObjectName("pronunciationAccentBritish");
    accentBritish->setProperty("quiet", true);
    accentBritish->setCheckable(true);
    accentBritish->setToolTip(UiText::tr("British English (en-GB) for English without a region."));
    accentBritish->setAccessibleName(UiText::tr("British English"));
    auto *accentAmerican = new GlassButton(UiText::tr("American (US)"));
    accentAmerican->setObjectName("pronunciationAccentAmerican");
    accentAmerican->setProperty("quiet", true);
    accentAmerican->setCheckable(true);
    accentAmerican->setToolTip(
        UiText::tr("American English (en-US) for English without a region."));
    accentAmerican->setAccessibleName(UiText::tr("American English"));
    const bool isAmerican = options["english"].toString("british") == "american";
    accentBritish->setChecked(!isAmerican);
    accentAmerican->setChecked(isAmerican);
    accentGroup->addButton(accentBritish);
    accentGroup->addButton(accentAmerican);
    accentLayout->addWidget(accentBritish);
    accentLayout->addWidget(accentAmerican);
    accentSurface->setSegments({accentBritish, accentAmerican});
    accentRowLayout->addWidget(accentSurface);
    accentRowLayout->addStretch();
    page.addField(UiText::tr("English accent"), accentRow);

    auto *speed = new GlassComboBox;
    speed->setObjectName("pronunciationSlow");
    speed->fitNarrowSpace();
    const double saved = std::clamp(options["slow"].toDouble(.7), .5, .9);
    for (const double value : {.5, .6, .7, .8, .9})
        speed->addItem(speedText(value), value);
    const auto indexOf = [speed](double value) {
        for (int i = 0; i < speed->count(); ++i)
            if (std::abs(speed->itemData(i).toDouble() - value) < .001)
                return i;
        return -1;
    };
    if (indexOf(saved) < 0)
        speed->addItem(speedText(saved), saved);
    speed->setCurrentIndex(indexOf(saved));
    page.addField(UiText::tr("Slow speed"), speed);

    // Piper local neural voices folder, installed list & curated one-click downloader.
    auto *folder = new QWidget;
    auto *folderLayout = new QHBoxLayout(folder);
    folderLayout->setContentsMargins(0, 0, 0, 0);
    auto *folderPath = new QLineEdit(options["piper_voices"].toString());
    folderPath->setObjectName("pronunciationPiperVoices");
    folderPath->setPlaceholderText(UiText::tr("Found automatically"));
    folderPath->setToolTip(UiText::tr("The folder with the voice files of Piper: *.onnx with "
                                      "*.onnx.json beside it."));
    auto *browse = new GlassButton(UiText::tr("Choose…"));
    browse->setObjectName("pronunciationPiperBrowse");
    folderLayout->addWidget(folderPath, 1);
    folderLayout->addWidget(browse);
    page.addField(UiText::tr("Piper voices"), folder);
    QObject::connect(browse, &QPushButton::clicked, folder, [folder, folderPath] {
        FileChooser::Request request;
        request.title = UiText::tr("Choose a Piper voice; the others are taken from its folder");
        request.filters = {{UiText::tr("Piper voices"), {"*.onnx"}}};
        request.folder = folderPath->text();
        FileChooser::choose(folder, request, [folderPath](const QString &file) {
            if (!file.isEmpty())
                folderPath->setText(QFileInfo(file).absolutePath());
        });
    });

    auto *installedSummary = new Note;
    installedSummary->setObjectName("pronunciationInstalledVoices");
    page.addWidget(installedSummary);

    auto *piperInstallHint = new Note;
    piperInstallHint->setObjectName("pronunciationPiperInstallHint");
    piperInstallHint->setText(
        UiText::tr("Install piper-tts without root (for example via uv or pipx into "
                   "~/.local/bin/piper-tts). Note: /usr/bin/piper is the gaming mouse tool, not "
                   "speech synthesis."));
    page.addWidget(piperInstallHint);

    auto *catalogBox = new QWidget;
    catalogBox->setObjectName("pronunciationVoiceCatalog");
    auto *catalogLayout = new QVBoxLayout(catalogBox);
    catalogLayout->setContentsMargins(0, 4, 0, 4);
    catalogLayout->setSpacing(6);
    auto *catalogTitle = new Note(catalogBox);
    catalogTitle->setText(UiText::tr("Curated neural voices (verified HTTPS downloads from "
                                     "rhasspy/piper-voices):"));
    catalogLayout->addWidget(catalogTitle);
    auto *catalogRows = new QWidget(catalogBox);
    auto *catalogRowsLayout = new QVBoxLayout(catalogRows);
    catalogRowsLayout->setContentsMargins(0, 0, 0, 0);
    catalogRowsLayout->setSpacing(4);
    catalogLayout->addWidget(catalogRows);
    auto *moreVoices = new GlassButton(UiText::tr("More languages…"), catalogBox);
    moreVoices->setObjectName("pronunciationMoreVoices");
    moreVoices->setCheckable(true);
    moreVoices->setProperty("quiet", true);
    auto *moreWrap = new QWidget(catalogBox);
    auto *moreWrapLayout = new QHBoxLayout(moreWrap);
    moreWrapLayout->setContentsMargins(0, 0, 0, 0);
    moreWrapLayout->addWidget(moreVoices);
    moreWrapLayout->addStretch();
    catalogLayout->addWidget(moreWrap);
    auto *downloadStatus = new Note(catalogBox);
    downloadStatus->setObjectName("pronunciationDownloadStatus");
    catalogLayout->addWidget(downloadStatus);
    page.addWidget(catalogBox);

    // Speech server presets and endpoint configuration.
    const auto line = [&](const QString &name, const QString &value, const QString &hint) {
        auto *edit = new QLineEdit(value);
        edit->setObjectName(name);
        edit->setPlaceholderText(hint);
        return edit;
    };
    auto *serverHelp = page.help(
        UiText::tr("The words and sentences you listen to are sent to this server. It can be on "
                   "this computer or online: any with an OpenAI-compatible /audio/speech."));
    page.addWidget(serverHelp);
    auto *presetsWidget = new QWidget;
    presetsWidget->setObjectName("pronunciationServerPresets");
    auto *presetsLayout = new QHBoxLayout(presetsWidget);
    presetsLayout->setContentsMargins(0, 0, 0, 0);
    presetsLayout->setSpacing(6);
    auto *presetKokoro = new GlassButton(UiText::tr("Kokoro-82M"));
    presetKokoro->setObjectName("pronunciationPresetKokoro");
    presetKokoro->setToolTip(
        UiText::tr("Fill settings for a local Kokoro-82M OpenAI-compatible server "
                   "(http://127.0.0.1:8880/v1)."));
    auto *presetOpenAI = new GlassButton(UiText::tr("OpenAI TTS"));
    presetOpenAI->setObjectName("pronunciationPresetOpenAI");
    presetOpenAI->setToolTip(
        UiText::tr("Fill settings for OpenAI's cloud speech API (https://api.openai.com/v1)."));
    auto *presetCustom = new GlassButton(UiText::tr("Custom"));
    presetCustom->setObjectName("pronunciationPresetCustom");
    presetCustom->setToolTip(
        UiText::tr("Configure any custom OpenAI-compatible /v1/audio/speech endpoint."));
    presetsLayout->addWidget(presetKokoro);
    presetsLayout->addWidget(presetOpenAI);
    presetsLayout->addWidget(presetCustom);
    presetsLayout->addStretch();
    page.addWidget(presetsWidget);

    auto *serverHint = new Note;
    serverHint->setObjectName("pronunciationServerHint");
    page.addWidget(serverHint);

    auto *address =
        line("pronunciationServer", options["server_url"].toString(), "http://127.0.0.1:8880/v1");
    page.addField(UiText::tr("Server address"), address);
    auto *model = line("pronunciationModel", options["server_model"].toString("tts-1"), "tts-1");
    page.addField(UiText::tr("Model"), model);
    auto *voice = line("pronunciationVoice", options["server_voice"].toString("alloy"), "alloy");
    page.addField(UiText::tr("Voice name"), voice);
    // The key goes to the core at once and never comes back, only whether there is one.
    auto *key = new QWidget;
    auto *keyLayout = new QHBoxLayout(key);
    keyLayout->setContentsMargins(0, 0, 0, 0);
    auto *keyEdit = line("pronunciationKey", {}, UiText::tr("Only if the server asks for one"));
    keyEdit->setEchoMode(QLineEdit::Password);
    auto *keyStore = new GlassButton(UiText::tr("Store"));
    keyStore->setObjectName("pronunciationKeyStore");
    keyStore->setEnabled(false);
    auto *keyState = new Note;
    keyState->setText(UiText::tr("A key is stored in a private file on this computer."));
    auto *keyRemove = new GlassButton(UiText::tr("Remove"));
    keyRemove->setObjectName("pronunciationKeyRemove");
    keyLayout->addWidget(keyEdit, 1);
    keyLayout->addWidget(keyStore);
    keyLayout->addWidget(keyState, 1);
    keyLayout->addWidget(keyRemove);
    page.addField(UiText::tr("Key"), key);
    const auto storeKey = [keyEdit](const QString &value) {
        send({{"type", "pronounce_key"}, {"key", value}});
        keyEdit->clear();
    };
    QObject::connect(keyEdit, &QLineEdit::textChanged, keyStore, [keyStore](const QString &text) {
        keyStore->setEnabled(!text.trimmed().isEmpty());
    });
    const auto enterKey = [keyEdit, storeKey] { storeKey(keyEdit->text().trimmed()); };
    QObject::connect(keyStore, &QPushButton::clicked, keyEdit, enterKey);
    // Only a key that can be seen: the field is hidden for the other voices.
    page.drafts->append({[engine, keyEdit] {
                             return engine->currentData() == "server" &&
                                    !keyEdit->text().trimmed().isEmpty();
                         },
                         enterKey});
    QObject::connect(keyRemove, &QPushButton::clicked, keyEdit, [storeKey] { storeKey({}); });

    auto *lookups = new WrappingCheckBox(UiText::tr("Say a looked-up word when I press Enter"));
    lookups->setObjectName("pronunciationLookups");
    lookups->setChecked(options["speak_lookups"].toBool(true));
    page.addWidget(lookups);
    auto *transcription = new Note;
    transcription->setObjectName("pronunciationTranscription");
    page.addWidget(transcription);
    auto *check = new Note;
    check->setObjectName("pronunciationSaying");
    page.addWidget(check);

    const auto currentEnglish = [accentAmerican] {
        return accentAmerican->isChecked() ? QString("american") : QString("british");
    };
    const auto collect = [=](QJsonObject &candidate) {
        auto chosen = candidate["pronunciation"].toObject();
        const auto or_ = [](const QLineEdit *edit, const char *standard) {
            const auto text = edit->text().trimmed();
            return text.isEmpty() ? QString(standard) : text;
        };
        chosen["enabled"] = show->isChecked();
        chosen["engine"] = engine->currentData().toString();
        chosen["english"] = currentEnglish();
        chosen["slow"] = speed->currentData().toDouble();
        chosen["speak_lookups"] = lookups->isChecked();
        chosen["piper_voices"] = folderPath->text().trimmed();
        chosen["server_url"] = address->text().trimmed();
        chosen["server_model"] = or_(model, "tts-1");
        chosen["server_voice"] = or_(voice, "alloy");
        candidate["pronunciation"] = chosen;
    };
    page.collectors->append(collect);

    // Track catalog rows built dynamically from `pronounce_engines`.
    struct CatalogRowUi {
        QWidget *row = nullptr;
        Note *label = nullptr;
        GlassButton *button = nullptr;
        QString voiceId;
        bool extra = false;
    };
    auto catalogUi = std::make_shared<QList<CatalogRowUi>>();
    auto catalogKey = std::make_shared<QString>();

    const auto updateServerHint = [=] {
        const auto addr = address->text().trimmed().toLower();
        const auto mdl = model->text().trimmed().toLower();
        if (addr.contains("127.0.0.1:8880") || addr.contains("localhost:8880") || mdl == "kokoro") {
            serverHint->setText(
                UiText::tr("Kokoro-82M (local): run docker run -p 127.0.0.1:8880:8880 "
                           "ghcr.io/remsky/kokoro-fastapi-cpu:latest. Voices: bf_emma (UK) or "
                           "af_heart (US). No API key needed."));
        } else if (addr.contains("api.openai.com")) {
            serverHint->setText(
                UiText::tr("OpenAI TTS (cloud): requires an OpenAI API key stored below. Models: "
                           "tts-1, tts-1-hd, gpt-4o-mini-tts; voices: alloy, nova, shimmer."));
        } else {
            serverHint->setText(
                UiText::tr("Custom OpenAI-compatible /v1/audio/speech endpoint. Remote servers "
                           "must use HTTPS; HTTP is allowed for localhost only."));
        }
    };

    const auto update = [=] {
        const auto voices = Voices::found();
        const auto id = engine->currentData().toString();
        const auto addr = address->text().trimmed();
        for (int i = 0; i < engines.size(); ++i) {
            const auto &[each, name] = engines[i];
            if (voices.known && each == "piper" && !voices.ready.contains("piper")) {
                engine->setItemText(
                    i, voices.piperProgram ? UiText::tr("%1 (no voices)").arg(name)
                                           : UiText::tr("%1 (not found)").arg(name));
            } else {
                const bool missing = voices.known && each != "auto" && each != "server" &&
                                     !voices.ready.contains(each);
                engine->setItemText(i, missing ? UiText::tr("%1 (not found)").arg(name) : name);
            }
        }
        const auto [badgeText, badgeTone] = voices.tierBadge(id, addr);
        tierBadge->setBadge(badgeText, badgeTone);
        const bool trying = registry().trial != 0;
        const bool tryingSlow = trying && registry().trialSlow;
        const bool tryingNormal = trying && !registry().trialSlow;
        const bool loading = registry().trialPhase == "loading";
        status->setText(registry().trialProblem.isEmpty() ? voices.explain(id, addr)
                                                          : registry().trialProblem);
        attempt->setText(tryingNormal ? (loading ? UiText::tr("Loading…") : UiText::tr("Stop"))
                                      : UiText::tr("Test voice"));
        attemptSlow->setText(
            tryingSlow ? (loading ? UiText::tr("Loading…") : UiText::tr("Stop"))
                       : UiText::tr("Test %1").arg(speedText(speed->currentData().toDouble())));
        transcription->setText(voices.explainTranscription());
        const auto recognizer = Dictation::recognizer();
        check->setText(!recognizer.name.isEmpty()
                           ? UiText::tr("“Say it” uses %1, the speech recognizer of Dictation.")
                                 .arg(recognizer.name)
                       : !recognizer.problem.isEmpty()
                           ? UiText::tr("“Say it” is not offered: %1").arg(recognizer.problem)
                           : UiText::tr("“Say it” uses the speech recognizer of Dictation."));

        const bool showPiper = id == "auto" || id == "piper";
        page.setRowVisible(folder, showPiper);
        if (!voices.piperFolder.isEmpty())
            folderPath->setPlaceholderText(voices.piperFolder);
        const auto summary = voices.installedSummary();
        installedSummary->setText(summary);
        page.setRowVisible(installedSummary, showPiper && !summary.isEmpty());
        page.setRowVisible(piperInstallHint, showPiper && voices.known && !voices.piperProgram);

        // Rebuild curated voice catalog rows when the catalog list changes.
        QString nextKey;
        for (const auto &entry : voices.catalog)
            nextKey += entry.id + '|';
        if (nextKey != *catalogKey) {
            *catalogKey = nextKey;
            for (const auto &item : *catalogUi)
                delete item.row;
            catalogUi->clear();
            constexpr int primaryCount = 4;
            for (int idx = 0; idx < voices.catalog.size(); ++idx) {
                const auto &entry = voices.catalog[idx];
                auto *rowWidget = new QWidget(catalogRows);
                auto *rowLayout = new QHBoxLayout(rowWidget);
                rowLayout->setContentsMargins(0, 0, 0, 0);
                rowLayout->setSpacing(8);
                auto *lbl = new Note(rowWidget);
                lbl->setProperty("muted", false);
                lbl->setText(UiText::tr("%1 · %2 · %3 · %4")
                                 .arg(localeDisplay(entry.language), entry.speaker,
                                      qualityDisplay(entry.quality), I18n::dataSize(entry.bytes)));
                auto *btn = new GlassButton(UiText::tr("Download"), rowWidget);
                btn->setObjectName("pronunciationDownload_" + entry.id);
                rowLayout->addWidget(lbl, 1);
                rowLayout->addWidget(btn);
                catalogRowsLayout->addWidget(rowWidget);
                const QString vid = entry.id;
                QObject::connect(btn, &QPushButton::clicked, catalogRows, [vid, folderPath] {
                    auto &all = registry();
                    if (all.downloadId && all.downloadVoice == vid) {
                        send({{"type", "pronounce_cancel_download"}});
                        return;
                    }
                    if (all.downloadId)
                        return;
                    all.downloadId = ++all.lastRequest;
                    all.downloadVoice = vid;
                    all.downloadPercent = 0;
                    all.downloadDone = all.downloadTotal = 0;
                    all.downloadError.clear();
                    all.downloadText = UiText::tr("Starting download…");
                    QJsonObject req{{"type", "pronounce_download_voice"},
                                    {"id", all.downloadId},
                                    {"voice_id", vid}};
                    const auto customDir = folderPath->text().trimmed();
                    if (!customDir.isEmpty())
                        req["folder"] = customDir;
                    send(req);
                    tell(all.engineWatchers);
                });
                catalogUi->append({rowWidget, lbl, btn, vid, idx >= primaryCount});
            }
            moreWrap->setVisible(voices.catalog.size() > primaryCount);
        }
        const bool showExtra = moreVoices->isChecked();
        moreVoices->setText(showExtra ? UiText::tr("Fewer languages")
                                      : UiText::tr("More languages…"));
        const auto &all = registry();
        for (int idx = 0; idx < catalogUi->size() && idx < voices.catalog.size(); ++idx) {
            const auto &ui = (*catalogUi)[idx];
            const auto &entry = voices.catalog[idx];
            const bool activeThis = all.downloadId && all.downloadVoice == entry.id;
            ui.row->setVisible(!ui.extra || showExtra || activeThis);
            if (activeThis) {
                ui.button->setText(UiText::tr("Cancel"));
                ui.button->setEnabled(true);
            } else if (entry.installed) {
                ui.button->setText(UiText::tr("Installed"));
                ui.button->setEnabled(false);
            } else {
                ui.button->setText(UiText::tr("Download"));
                ui.button->setEnabled(all.downloadId == 0);
            }
        }
        QString dlMessage;
        if (all.downloadId) {
            dlMessage =
                all.downloadTotal > 0
                    ? UiText::tr("%1 %2% (%3 / %4)")
                          .arg(all.downloadText.isEmpty() ? UiText::tr("Downloading…")
                                                          : all.downloadText)
                          .arg(all.downloadPercent)
                          .arg(I18n::dataSize(all.downloadDone), I18n::dataSize(all.downloadTotal))
                    : (all.downloadText.isEmpty() ? UiText::tr("Downloading…") : all.downloadText);
        } else if (!all.downloadError.isEmpty()) {
            dlMessage = all.downloadError;
        } else if (!all.downloadText.isEmpty()) {
            dlMessage = all.downloadText;
        }
        downloadStatus->setText(dlMessage);
        downloadStatus->setVisible(!dlMessage.isEmpty());
        page.setRowVisible(catalogBox, showPiper && !voices.catalog.isEmpty());

        const bool showServer = id == "server";
        for (auto *field : std::initializer_list<QWidget *>{serverHelp, presetsWidget, serverHint,
                                                            address, model, voice, key})
            page.setRowVisible(field, showServer);
        updateServerHint();
        keyEdit->setVisible(!voices.key);
        keyStore->setVisible(!voices.key);
        keyState->setVisible(voices.key);
        keyRemove->setVisible(voices.key);
        lookups->setEnabled(show->isChecked());
    };
    const auto choose = [update] {
        registry().trialProblem.clear();
        update();
    };
    QObject::connect(engine, &QComboBox::currentIndexChanged, status, choose);
    QObject::connect(address, &QLineEdit::textChanged, status, choose);
    QObject::connect(model, &QLineEdit::textChanged, status, updateServerHint);
    QObject::connect(speed, &QComboBox::currentIndexChanged, status, update);
    QObject::connect(accentBritish, &QAbstractButton::toggled, status, [choose](bool checked) {
        if (checked)
            choose();
    });
    QObject::connect(accentAmerican, &QAbstractButton::toggled, status, [choose](bool checked) {
        if (checked)
            choose();
    });
    QObject::connect(show, &QCheckBox::toggled, status, update);
    QObject::connect(moreVoices, &QAbstractButton::toggled, status, update);

    QObject::connect(presetKokoro, &QPushButton::clicked, status, [=] {
        address->setText("http://127.0.0.1:8880/v1");
        model->setText("kokoro");
        voice->setText(accentAmerican->isChecked() ? "af_heart" : "bf_emma");
        choose();
    });
    QObject::connect(presetOpenAI, &QPushButton::clicked, status, [=] {
        address->setText("https://api.openai.com/v1");
        model->setText("tts-1");
        voice->setText("alloy");
        choose();
    });
    QObject::connect(presetCustom, &QPushButton::clicked, status, [=] {
        address->setFocus();
        address->selectAll();
        choose();
    });

    const auto startPreview = [=](bool slowly) {
        auto &all = registry();
        all.trialProblem.clear();
        if (all.trial && all.trialSlow == slowly) {
            all.trial = 0;
            all.trialSlow = false;
            all.trialPhase.clear();
            send({{"type", "pronounce_stop"}});
            update();
            return;
        }
        QJsonObject candidate = config;
        collect(candidate);
        // Piper may have voices, but none for English: then it says the name of its language.
        QString text = "The weather gets better towards evening.", language = "en";
        const auto voices = Voices::found();
        const bool speaksEnglish = std::any_of(voices.piper.begin(), voices.piper.end(),
                                               [](auto &each) { return baseOf(each) == "en"; });
        if (engine->currentData().toString() == "piper" && !voices.piper.isEmpty() &&
            !speaksEnglish) {
            language = voices.piper.first();
            text = QLocale(language).nativeLanguageName();
        }
        all.trial = all.sounding = ++all.lastRequest;
        all.trialSlow = slowly;
        all.trialPhase = "loading";
        send({{"type", "pronounce_speak"},
              {"id", all.trial},
              {"text", text},
              {"language", language},
              {"slow", slowly},
              {"options", candidate["pronunciation"]}});
        update();
    };
    QObject::connect(attempt, &QPushButton::clicked, status, [startPreview] { startPreview(false); });
    QObject::connect(attemptSlow, &QPushButton::clicked, status,
                     [startPreview] { startPreview(true); });
    const auto lookAgain = [choose, folderPath] {
        choose();
        QJsonObject req{{"type", "pronounce_engines"}};
        const auto customDir = folderPath->text().trimmed();
        if (!customDir.isEmpty())
            req["piper_voices"] = customDir;
        send(req);
    };
    QObject::connect(look, &QPushButton::clicked, status, lookAgain);
    registry().engineWatchers.append({status, update});
    Dictation::whenRecognizerChanges(status, update);
    update();
    // Opening the page answers "what speaks now?" without a click.
    QTimer::singleShot(0, status, lookAgain);
}

} // namespace Words
