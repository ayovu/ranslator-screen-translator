// The word row: how a word sounds, listening, checking one's own pronunciation, and Save. No
// sound is played and no microphone is opened: the core's answers are synthetic, and the
// recorder is a command that writes synthetic PCM.
#include "words.hpp"
#include "design.hpp"
#include "dictate.hpp"
#include "modes.hpp"
#include "vocabulary.hpp"

#include <QScopeGuard>
#include <QTextLayout>
#include <QTranslator>
#include <QtTest>
#include <QtWidgets>
#include <cmath>

static QList<QJsonObject> sentMessages;
static QStringList statuses;
static QJsonObject testConfig;

static QJsonObject lastOfType(const QString &type) {
    for (auto it = sentMessages.crbegin(); it != sentMessages.crend(); ++it)
        if ((*it)["type"].toString() == type)
            return *it;
    return {};
}
static int countOfType(const QString &type) {
    return int(std::count_if(sentMessages.cbegin(), sentMessages.cend(), [&](const auto &message) {
        return message["type"].toString() == type;
    }));
}

// ----- What the core answers -----

static void answer(const QString &question, QJsonObject reply, const QJsonObject &more) {
    reply["id"] = lastOfType(question)["id"];
    for (auto it = more.begin(); it != more.end(); ++it)
        reply[it.key()] = it.value();
    QVERIFY(Words::receive(reply));
}
static void described(const QString &ipa, const QJsonObject &more = {}) {
    answer("pronounce_describe",
           {{"type", "pronounce_described"},
            {"language", "en-gb"},
            {"ipa", ipa},
            {"speech", true},
            {"stress_uncertain", false}},
           more);
}
static void sounds(const QString &phase) {
    answer("pronounce_speak", {{"type", "pronounce_playing"}, {"phase", phase}}, {});
}
static void checked(const QString &verdict, const QString &heard, const QJsonObject &more = {}) {
    answer("pronounce_check",
           {{"type", "pronounce_checked"}, {"verdict", verdict}, {"heard", heard}}, more);
}
static void translatedWord(const QString &translation) {
    answer("vocab_translate", {{"type", "vocab_translation"}, {"translation", translation}}, {});
}
// What Dictation has to understand speech with; empty for nothing.
static void recognizer(const QString &engine = "voxtype") {
    Modes::receive({{"type", "dictate_engines"}, {"active", engine}});
}

// 16 kHz mono s16le: `toneMs` of a 220 Hz tone, then `silenceMs` of near silence.
static QByteArray synthetic(int toneMs, int silenceMs) {
    QByteArray pcm;
    const int toneSamples = 16 * toneMs, total = 16 * (toneMs + silenceMs);
    for (int i = 0; i < total; ++i) {
        const double value =
            i < toneSamples ? .3 * std::sin(2 * M_PI * 220 * i / 16000.0) : (i % 7 - 3) / 32768.0;
        const auto sample = qint16(std::lround(value * 32767));
        pcm.append(char(sample & 0xff));
        pcm.append(char((sample >> 8) & 0xff));
    }
    return pcm;
}

static QString pictures() { return qEnvironmentVariable("RANSLATOR_WORDS_SCREENSHOTS"); }
static void screenshot(QWidget *widget, const QString &name) {
    if (!pictures().isEmpty())
        QVERIFY(Design::preview(widget).save(QDir(pictures()).filePath(name + ".png")));
}

// A window like the quick popup, with a field to type in, and the row under it.
class Popup : public GlassWindow {
  public:
    int grown = 0, escapes = 0;
    QLineEdit *field;
    Words::Row *row;

    explicit Popup(int width = 470) {
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(38, 32, 38, 34);
        layout->setSpacing(12);
        field = new QLineEdit;
        layout->addWidget(field);
        row = new Words::Row(Words::Place::Popup, [this](int pixels) {
            grown += pixels;
            resize(this->width(), height() + pixels);
        });
        layout->addWidget(row);
        layout->addStretch(1);
        // As in the quick popup: without a size of its own the layout would set the smallest
        // height, and that lags behind while the row gives room back.
        setMinimumSize(200, 60);
        resize(width, 130);
    }
    template <typename T = QPushButton> T *part(const QString &name) const {
        return row->findChild<T *>(name);
    }
    // The words offered now, without those of another page.
    QStringList words() const {
        QStringList shown;
        for (auto *chip : row->findChildren<QAbstractButton *>("wordChip"))
            if (chip->isVisible())
                shown << chip->text();
        return shown;
    }
    void choose(const QString &word) {
        for (auto *chip : row->findChildren<QAbstractButton *>("wordChip"))
            if (chip->isVisible() && chip->text() == word) {
                chip->click();
                return;
            }
        QFAIL(qPrintable("No such word: " + word));
    }

  protected:
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape)
            ++escapes;
    }
};

// What covers something else in the row, or sticks out of it.
static QString collisions(const QWidget *row) {
    QStringList found;
    QList<const QWidget *> shown;
    for (const auto *child : row->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly)) {
        if (!child->isVisible() || child->size().isEmpty())
            continue;
        if (!row->rect().contains(child->geometry()))
            found << child->objectName() + " sticks out";
        for (const auto *other : shown)
            if (other->geometry().intersects(child->geometry()))
                found << child->objectName() + " covers " + other->objectName();
        shown << child;
    }
    return found.join(", ");
}

static constexpr auto sentence = "Plastic is ubiquitous in the sea, and the sea is not small.";

// The section of Settings → Words.
struct Settings {
    QWidget page;
    QList<std::function<void(QJsonObject &)>> collectors;
    QList<Modes::SettingsPage::Draft> drafts;

    explicit Settings(const QJsonObject &pronunciation = {}) {
        auto *form = new QFormLayout(&page);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        const auto label = [](const QString &text, const QString &name) {
            auto *label = new QLabel(text);
            label->setObjectName(name);
            label->setWordWrap(true);
            return label;
        };
        rows.heading = [label](const QString &text) { return label(text, "sectionHeading"); };
        rows.help = [label](const QString &text) { return label(text, "muted"); };
        rows.collectors = &collectors;
        rows.drafts = &drafts;
        Words::addSettings(rows, {{"pronunciation", pronunciation}});
        page.resize(560, 720);
        page.show();
    }
    template <typename T> T *field(const QString &name) { return page.findChild<T *>(name); }
    void choose(const QString &name, const QVariant &value) {
        auto *box = field<QComboBox>(name);
        QVERIFY(box->findData(value) >= 0);
        box->setCurrentIndex(box->findData(value));
    }
    QJsonObject saved() const {
        QJsonObject candidate{
            {"pronunciation", QJsonObject{{"server_key_env", "MY_KEY"}, {"future", 1}}}};
        for (const auto &collect : collectors)
            collect(candidate);
        return candidate["pronunciation"].toObject();
    }
};
static void found(const QStringList &ready, const QJsonObject &more = {},
                  const QStringList &piperVoices = {}, bool piperProgram = false) {
    QJsonArray engines;
    for (const auto &id : {"piper", "espeak-ng", "speech-dispatcher", "server"})
        engines.append(
            QJsonObject{{"id", id},
                        {"ready", ready.contains(id)},
                        {"program", ready.contains(id) || (QString(id) == "piper" && piperProgram)},
                        {"voices", QString(id) == "piper" ? QJsonArray::fromStringList(piperVoices)
                                                          : QJsonArray()}});
    QJsonObject message{{"type", "pronounce_engines"},
                        {"available", !ready.isEmpty()},
                        {"engines", engines},
                        {"player", "pw-play"},
                        {"transcription", ready.contains("espeak-ng")},
                        {"key", false}};
    for (auto it = more.begin(); it != more.end(); ++it)
        message[it.key()] = it.value();
    Words::receive(message);
}
// Labels as long as in Russian, for the pictures.
class Russian : public QTranslator {
  public:
    Russian() { QCoreApplication::installTranslator(this); }
    ~Russian() override { QCoreApplication::removeTranslator(this); }
    bool isEmpty() const override { return false; }
    QString translate(const char *, const char *source, const char *, int) const override {
        static const QHash<QString, QString> texts{
            {"Say it", "Произнести"},
            {"Save", "Сохранить"},
            {"Saved", "Сохранено"},
            {"Words…", "Выбрать слово…"},
            {"Understood as “%1”.", "Распознано как «%1»."},
            {"Understood as “%1”, which sounds the same.",
             "Распознано как «%1» — звучит одинаково."},
            {"Different: %1", "Отличается: %1"},
            {"Listening… Say “%1” now.", "Слушаю… Произнесите «%1»."},
            {"Checking what was understood…", "Проверяю, что распознано…"},
            {"Nothing was understood. Speak a little louder, closer to the microphone. A very "
             "short word may stay unheard even when you say it well.",
             "Ничего не удалось распознать. Говорите чуть громче и ближе к микрофону. Очень "
             "короткое слово может остаться нераспознанным, даже если вы произнесли его хорошо."},
        };
        return texts.value(QString::fromUtf8(source));
    }
};

class WordsTests : public QObject {
    Q_OBJECT
    QTemporaryDir temporary;
    QWidget window;

    QStringList recordings() const {
        return QDir(temporary.path()).entryList({"word-*.wav"}, QDir::Files);
    }
    // The microphone hears `pcm`, and stays open.
    void microphone(const QByteArray &pcm) {
        const auto path = temporary.filePath("microphone.raw");
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(pcm) != pcm.size())
            qFatal("Could not write the synthetic recording");
        Dictation::setRecorderCommand({"/bin/sh", "-c", "cat \"$1\"; exec sleep 30", "fake", path});
    }
    // The offscreen platform keeps a hidden window focused, so another one gets the focus first.
    static void activate(QWidget &target) {
        QVERIFY(QTest::qWaitForWindowExposed(&target));
        QWidget other;
        other.show();
        other.activateWindow();
        QTRY_COMPARE(QApplication::activeWindow(), &other);
        other.hide();
        target.activateWindow();
        QTRY_COMPARE(QApplication::activeWindow(), &target);
    }
    // A popup about "ubiquitous", with everything known and a microphone that hears `pcm`.
    void readyToSay(Popup &popup, const QByteArray &pcm) {
        microphone(pcm);
        recognizer();
        popup.row->begin("ubiquitous", "en");
        described("juːˈbɪkwɪtəs");
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        QVERIFY(popup.part("wordSay")->isVisible());
    }
    void takePictures(const QString &prefix);

  private slots:
    void initTestCase() {
        Design::initialize();
        Design::configure({{"appearance", "light"}, {"reduce_motion", true}});
        QVERIFY(temporary.isValid());
        window.resize(640, 420);
        Modes::Host host;
        host.window = &window;
        host.config = [] { return testConfig; };
        host.send = [](QJsonObject message) { sentMessages.append(message); };
        host.status = [](QString text) { statuses << text; };
        host.temporaryDirectory = [this] { return temporary.path(); };
        Modes::setHost(host);
    }
    void init() {
        testConfig = {};
        // Never the real microphone: a recorder that hears nothing.
        Dictation::setRecorderCommand({"/bin/sleep", "30"});
        recognizer({});
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        sentMessages.clear();
        statuses.clear();
        // The core deletes a recording once it was checked.
        for (const auto &name : recordings())
            QFile::remove(temporary.filePath(name));
    }
    void cleanupTestCase() { Modes::setHost({}); }

    // ----- Text -----

    void a_term_is_one_line_without_surrounding_punctuation() {
        QCOMPARE(Words::term("  «ubiquitous»,\n"), QString("ubiquitous"));
        QCOMPARE(Words::term("take\n off"), QString("take off"));
        QCOMPARE(Words::term("don't"), QString("don't"));
        QVERIFY(Words::term("— 42 —").isEmpty());
        QVERIFY(Words::term(QString(Words::maxTerm + 1, 'a')).isEmpty());
        QVERIFY(Words::isWord("take off"));
        QVERIFY(!Words::isWord("Plastic is ubiquitous in the sea."));
    }
    void the_sentence_around_a_word_ends_at_its_punctuation() {
        const QString text = "First one. Plastic is ubiquitous in the sea! Last one";
        const int from = text.indexOf("ubiquitous");
        QCOMPARE(Words::sentenceAround(text, from, from + 10),
                 QString("Plastic is ubiquitous in the sea!"));
        const int last = text.indexOf("Last");
        QCOMPARE(Words::sentenceAround(text, last, last + 4), QString("Last one"));
    }
    void the_words_of_a_text_come_once_and_in_order() {
        QCOMPARE(Words::wordsIn("Don’t panic: the sea, the SEA — 42 times in the 1990s!"),
                 QStringList({"Don’t", "panic", "the", "sea", "times", "in"}));
        QCOMPARE(Words::wordsIn("«Вода»… и well-known l'eau"),
                 QStringList({"Вода", "и", "well-known", "l'eau"}));
        // Addresses, e-mail addresses and abbreviations with full stops are not made of words.
        QCOMPARE(Words::wordsIn("See https://sea.example/water, www.sea.example or "
                                "captain@sea.example, e.g. today (U.S.)."),
                 QStringList({"See", "or", "today"}));
        // Without spaces between words there is nothing to choose; a foreign word in between is.
        QCOMPARE(Words::wordsIn("海は広いな、hello 大きいな"), QStringList({"hello"}));
        QCOMPARE(Words::wordsIn("나는 학교에 간다"), QStringList({"나는", "학교에", "간다"}));
        QVERIFY(Words::wordsIn("42 — 43").isEmpty());
    }

    // ----- One word -----

    void a_word_is_described_and_spoken_in_its_language() {
        int grown = 0;
        Words::Row row(Words::Place::Popup, [&](int pixels) { grown += pixels; });
        row.begin("ubiquitous", "auto");
        QVERIFY(!row.isHidden());
        QVERIFY(grown > 0);
        const auto asked = lastOfType("pronounce_describe");
        QCOMPARE(asked["text"].toString(), QString("ubiquitous"));
        QCOMPARE(asked["language"].toString(), QString());
        described("juːˈbɪkwɪtəs");
        QCOMPARE(row.findChild<QLabel *>("wordTranscription")->text(), QString("/juːˈbɪkwɪtəs/"));
        QCOMPARE(row.word().ipa, QString("juːˈbɪkwɪtəs"));
        // The core has guessed. Nobody has said which language it is.
        QCOMPARE(row.word().source, QString());
        row.findChild<QPushButton *>("wordListenSlowly")->click();
        QCOMPARE(lastOfType("pronounce_speak")["slow"].toBool(), true);
        QCOMPARE(lastOfType("pronounce_speak")["language"].toString(), QString("en-gb"));
        row.begin({}, "auto");
        QVERIFY(row.isHidden());
        QCOMPARE(grown, 0);
        QCOMPARE(countOfType("pronounce_stop"), 1);
    }
    void typing_waits_for_a_pause_and_late_answers_are_ignored() {
        Words::Row row(Words::Place::Popup);
        for (const auto &text : {"w", "wa", "wat", "water"})
            row.begin(text, "en", true);
        QCOMPARE(countOfType("pronounce_describe"), 0);
        QTRY_COMPARE(countOfType("pronounce_describe"), 1);
        const auto first = lastOfType("pronounce_describe");
        QCOMPARE(first["text"].toString(), QString("water"));
        row.begin("waiter", "en", true);
        const auto *ipa = row.findChild<QLabel *>("wordTranscription");
        Words::receive({{"type", "pronounce_described"},
                        {"id", first["id"]},
                        {"language", "en-gb"},
                        {"ipa", "ˈwɔːtə"},
                        {"speech", true}});
        QVERIFY(ipa->isHidden());
        // Enter does not wait.
        row.begin("waiter", "en");
        QCOMPARE(countOfType("pronounce_describe"), 2);
        described("ˈweɪtə");
        QCOMPARE(ipa->text(), QString("/ˈweɪtə/"));
        // The same text again asks nothing.
        row.begin("waiter", "en");
        row.begin("waiter ", "auto", true);
        QTest::qWait(300);
        QCOMPARE(countOfType("pronounce_describe"), 2);
        // Numbers and punctuation are nothing to pronounce here.
        row.begin("42", "en");
        QVERIFY(row.isHidden());
    }
    void listening_shows_what_happens_and_the_same_button_stops_it() {
        Words::Row row(Words::Place::Popup);
        row.begin("water", "en");
        described("ˈwɔːtə");
        auto *normal = row.findChild<QPushButton *>("wordListen");
        auto *slowly = row.findChild<QPushButton *>("wordListenSlowly");
        const auto speed = QString("%1×").arg(QLocale().toString(.7));
        QCOMPARE(slowly->text(), speed);
        QCOMPARE(slowly->accessibleName(), QString("Listen slowly"));
        QVERIFY(normal->toolTip().contains(
            QKeySequence(Qt::CTRL | Qt::Key_P).toString(QKeySequence::NativeText)));

        normal->click();
        QCOMPARE(lastOfType("pronounce_speak")["slow"].toBool(), false);
        QCOMPARE(normal->accessibleName(), QString("Getting the sound…"));
        QVERIFY(normal->isChecked() && !slowly->isChecked());
        sounds("loading");
        sounds("playing");
        QCOMPARE(normal->accessibleName(), QString("Stop"));
        QCOMPARE(normal->property("glyph").toString(), QString("stop"));

        // The other speed takes over, and the end of the first sound is not its end.
        const auto first = lastOfType("pronounce_speak")["id"];
        slowly->click();
        QCOMPARE(countOfType("pronounce_stop"), 0);
        QVERIFY(lastOfType("pronounce_speak")["slow"].toBool());
        QVERIFY(!normal->isChecked() && slowly->isChecked());
        Words::receive({{"type", "pronounce_playing"}, {"id", first}, {"phase", "stopped"}});
        QVERIFY(slowly->isChecked());
        sounds("playing");
        slowly->click();
        QCOMPARE(countOfType("pronounce_stop"), 1);
        QVERIFY(!slowly->isChecked());
        QCOMPARE(slowly->text(), speed);

        // Enter in the lookup says the word from its beginning, each time.
        row.speak(false);
        row.speak(false);
        QCOMPARE(countOfType("pronounce_speak"), 4);
        QCOMPARE(countOfType("pronounce_stop"), 1);
        sounds("finished");
        QVERIFY(!normal->isChecked());
        QCOMPARE(normal->accessibleName(), QString("Listen"));

        testConfig["pronunciation"] = QJsonObject{{"slow", .5}};
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QCOMPARE(slowly->text(), QString("%1×").arg(QLocale().toString(.5)));
    }
    void a_failure_is_explained_until_the_next_try() {
        Words::Row row(Words::Place::Popup);
        row.begin("water", "en");
        described("ˈwɔːtə");
        const auto *line = row.findChild<QLabel *>("wordAnswer");
        QVERIFY(line->isHidden());
        row.speak(false);
        answer("pronounce_speak",
               {{"type", "pronounce_error"},
                {"reason", "no_player"},
                {"text", "No program that plays sound was found. Install pw-play or paplay."}},
               {});
        QVERIFY(!line->isHidden());
        QCOMPARE(line->text(),
                 QString("No program that plays sound was found. Install pw-play or paplay."));
        QVERIFY(!row.findChild<QPushButton *>("wordListen")->isChecked());
        row.speak(false);
        QVERIFY(line->isHidden());
    }
    // espeak-ng's rules, which Piper's voices follow too, often stress the wrong syllable in
    // some languages. Listening stays possible there, with a warning, and without a transcription.
    void a_voice_that_may_stress_the_wrong_syllable_says_so() {
        Words::Row row(Words::Place::Popup);
        row.begin("вода", "uk");
        described({}, {{"language", "uk"}, {"stress_uncertain", true}});
        QVERIFY(row.findChild<QLabel *>("wordTranscription")->isHidden());
        const QString warning =
            "This voice may stress the wrong syllable in this language, or get a sound wrong.";
        for (const auto &name : {"wordListen", "wordListenSlowly"}) {
            auto *button = row.findChild<QPushButton *>(name);
            QVERIFY(!button->isHidden());
            QCOMPARE(button->accessibleDescription(), warning);
            QCOMPARE(button->toolTip().section('\n', 1), warning);
            // Also while it is heard.
            button->click();
            sounds("playing");
            QCOMPARE(button->accessibleDescription(), warning);
            sounds("finished");
        }
        // A speech server has rules of its own, and other languages are reliable.
        row.begin("вода", "ru");
        described("vʌˈda", {{"language", "ru"}});
        for (const auto &name : {"wordListen", "wordListenSlowly"}) {
            QVERIFY(row.findChild<QPushButton *>(name)->accessibleDescription().isEmpty());
            QVERIFY(!row.findChild<QPushButton *>(name)->toolTip().contains(warning));
        }
    }
    void a_row_without_a_voice_or_switched_off_keeps_the_rest() {
        Words::Row row(Words::Place::Popup);
        row.begin("water", "en");
        described("ˈwɔːtə", {{"speech", false}, {"reason", "no_voice"}});
        auto *normal = row.findChild<QPushButton *>("wordListen");
        auto *ipa = row.findChild<QLabel *>("wordTranscription");
        auto *save = row.findChild<QPushButton *>("wordSave");
        QVERIFY(normal->isHidden() && !ipa->isHidden() && !save->isHidden());
        // Settings → Words, "Show how a word is pronounced": Save has its own switch.
        testConfig["pronunciation"] = QJsonObject{{"enabled", false}};
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QVERIFY(normal->isHidden() && ipa->isHidden() && !save->isHidden());
        QVERIFY(!row.isHidden());
        sentMessages.clear();
        row.begin("waiter", "en");
        row.speak(false);
        QCOMPARE(countOfType("pronounce_describe") + countOfType("pronounce_speak"), 0);
        testConfig["vocabulary"] = QJsonObject{{"enabled", false}};
        row.begin("walker", "en");
        QVERIFY(row.isHidden());
        // Switched on again, the word that is shown is asked for.
        testConfig = {};
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QVERIFY(!row.isHidden());
        QCOMPARE(lastOfType("pronounce_describe")["text"].toString(), QString("walker"));
    }
    void the_dictionary_entry_belongs_to_its_translation() {
        const auto entry = [](const QString &request, const QString &meaning) {
            return QJsonObject{
                {"type", "dictionary_entry"},
                {"request_id", request},
                {"groups", QJsonArray{QJsonObject{{"pos", "adjective"}}}},
                {"definitions",
                 QJsonArray{QJsonObject{{"pos", "noun"}, {"text", "Something else."}},
                            QJsonObject{{"pos", "adjective"}, {"text", meaning}}}}};
        };
        Words::Row row(Words::Place::Popup);
        row.begin("ubiquitous", "auto");
        // The dictionary shows the entry as well, so the message is not used up.
        QVERIFY(!Words::receive(entry("selection-2", "Found everywhere.")));
        QVERIFY(row.word().definition.isEmpty());
        // It may come before its translation or after it.
        row.translated({{"request_id", "selection-2"},
                        {"text", "вездесущий"},
                        {"source", "en"},
                        {"target", "ru"}});
        QCOMPARE(row.word().partOfSpeech, QString("adjective"));
        QCOMPARE(row.word().definition, QString("Found everywhere."));
        QCOMPARE(row.word().translation, QString("вездесущий"));
        QCOMPARE(row.word().target, QString("ru"));
        Words::receive(entry("selection-3", "Another word."));
        QCOMPARE(row.word().definition, QString("Found everywhere."));
        Words::receive(entry("selection-2", "Seeming to be everywhere."));
        QCOMPARE(row.word().definition, QString("Seeming to be everywhere."));
    }
    // The language of the translation wins over the guess from one word.
    void a_translation_corrects_the_language() {
        Words::Row row(Words::Place::Popup);
        row.begin("gift", "auto");
        described("ˈɡɪft");
        row.translated(
            {{"request_id", "1"}, {"text", "poison"}, {"source", "de"}, {"target", "en"}});
        QCOMPARE(lastOfType("pronounce_describe")["language"].toString(), QString("de"));
        described("ˈɡɪft", {{"language", "de"}});
        QCOMPARE(row.word().source, QString("de"));
        const int asked = countOfType("pronounce_describe");
        row.translated({{"request_id", "2"}, {"text", "Gift"}, {"source", "de"}, {"target", "en"}});
        QCOMPARE(countOfType("pronounce_describe"), asked);
        // Where the guess was right, nothing is asked for again.
        row.begin("water", "auto");
        described("ˈwɔːtə");
        const int guessed = countOfType("pronounce_describe");
        row.translated({{"request_id", "3"}, {"text", "Wasser"}, {"source", "en"}});
        QCOMPARE(countOfType("pronounce_describe"), guessed);
        QCOMPARE(row.word().source, QString("en"));
        QCOMPARE(row.word().ipa, QString("ˈwɔːtə"));
    }
    // Save was pressed before the translation said that the word is German. It is one word, and
    // what belongs to the wrong guess is not kept.
    void a_guessed_language_is_not_saved() {
        Words::Row row(Words::Place::Popup);
        row.begin("Handy", "auto");
        row.expect("ru");
        described("ˈhændi");
        auto *save = row.findChild<QPushButton *>("wordSave");
        save->click();
        const auto word = lastOfType("vocab_save")["word"].toObject();
        QCOMPARE(word["term"].toString(), QString("Handy"));
        QCOMPARE(word["source"].toString(), QString());
        QCOMPARE(word["ipa"].toString(), QString());
        Vocabulary::receive({{"type", "vocab_word"},
                             {"id", lastOfType("vocab_save")["id"]},
                             {"saved", true},
                             {"word_id", "handy"},
                             {"press", "handy"}});
        row.translated({{"request_id", "1"},
                        {"text", "мобильный телефон"},
                        {"source", "de"},
                        {"target", "ru"}});
        auto edit = lastOfType("vocab_edit");
        auto fill = edit["fill"].toObject();
        QCOMPARE(edit["word_id"].toString(), QString("handy"));
        QCOMPARE(fill["source"].toString(), QString("de"));
        QCOMPARE(fill["translation"].toString(), QString("мобильный телефон"));
        QCOMPARE(fill["ipa"].toString(), QString());
        Vocabulary::receive(
            {{"type", "vocab_word"}, {"id", edit["id"]}, {"saved", true}, {"word_id", "handy"}});
        QCOMPARE(save->property("glyph").toString(), QString("starred"));
        described("ˈhɛndi", {{"language", "de"}});
        QCOMPARE(lastOfType("vocab_edit")["fill"].toObject()["ipa"].toString(), QString("ˈhɛndi"));
        // Its translation has arrived, so nothing is left to do when the popup closes.
        row.stop();
        QVERIFY(lastOfType("vocab_complete").isEmpty());
    }
    // Save, and the popup closes at once: the core brings the translation to the word.
    void a_word_saved_in_a_hurry_gets_its_translation() {
        Popup popup;
        popup.row->begin("The queue is long.", "auto");
        popup.row->expect("auto");
        described({});
        popup.show();
        popup.part("wordChoose")->click();
        popup.choose("queue");
        described("ˈkjuː");
        popup.part("wordSave")->click();
        Vocabulary::receive({{"type", "vocab_word"},
                             {"id", lastOfType("vocab_save")["id"]},
                             {"saved", true},
                             {"word_id", "queue"},
                             {"press", "queue"}});
        QVERIFY(lastOfType("vocab_complete").isEmpty());
        popup.hide();
        popup.row->stop();
        QCOMPARE(countOfType("vocab_complete"), 1);
        QCOMPARE(lastOfType("vocab_complete")["word_id"].toString(), QString("queue"));
        QCOMPARE(lastOfType("vocab_complete")["target"].toString(), QString("auto"));
        // The next time nothing is on its way until somebody asks for it.
        popup.row->begin("sea", "auto");
        popup.part("wordSave")->click();
        Vocabulary::receive({{"type", "vocab_word"},
                             {"id", lastOfType("vocab_save")["id"]},
                             {"saved", true},
                             {"word_id", "sea"},
                             {"press", "sea"}});
        popup.row->stop();
        QCOMPARE(countOfType("vocab_complete"), 1);
    }

    // ----- Room -----

    // Save gives up its text first, then Say it, then the transcription ends in "…".
    void a_narrow_row_gives_way_in_order() {
        microphone(synthetic(700, 0));
        recognizer();
        Popup popup;
        popup.row->begin("incomprehensibilities", "en");
        const QString ipa = "ɪnˌkɒmpɹɪˌhɛnsəˈbɪlɪtiz";
        described(ipa);
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        auto *label = popup.part<QLabel>("wordTranscription");
        auto *say = popup.part("wordSay"), *save = popup.part("wordSave");
        const auto small = [](QWidget *button) { return button->property("compact").toBool(); };
        bool sayHadGone = false, elided = false;
        for (int width = 560; width >= 296; width -= 4) {
            popup.resize(width, popup.height());
            QCoreApplication::sendPostedEvents();
            const auto problem = collisions(popup.row);
            QVERIFY2(problem.isEmpty(), qPrintable(QString("%1: %2").arg(width).arg(problem)));
            QVERIFY(!small(say) || small(save));
            const bool whole = label->text() == "/" + ipa + "/";
            QVERIFY(whole || (small(say) && small(save)));
            QCOMPARE(label->toolTip(), whole ? QString() : "/" + ipa + "/");
            sayHadGone = sayHadGone || small(say);
            elided = elided || label->text().endsWith("…");
        }
        QVERIFY(sayHadGone && elided);
        // Without its text it still has a name, and with room the text returns.
        QCOMPARE(say->accessibleName(), QString("Say it"));
        popup.resize(620, popup.height());
        QCoreApplication::sendPostedEvents();
        QVERIFY(!small(say) && !small(save));
    }
    // A short word has a short transcription, narrower than what is worth showing of a long one.
    void a_short_transcription_is_shown() {
        Popup popup;
        popup.row->begin("eye", "en");
        described("aɪ");
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        auto *label = popup.part<QLabel>("wordTranscription");
        QCOMPARE(label->text(), QString("/aɪ/"));
        QCOMPARE(label->layoutDirection(), Qt::LeftToRight);
        QVERIFY(label->width() > 0);
        QCOMPARE(collisions(popup.row), QString());
    }
    void the_popup_makes_exactly_the_room_the_row_takes() {
        microphone(synthetic(700, 0));
        recognizer();
        Popup popup;
        const int before = popup.height();
        const auto fits = [&] {
            QCoreApplication::sendPostedEvents();
            const int taken = popup.row->isHidden() ? 0 : popup.row->height() + 12;
            return popup.grown == taken && popup.height() == before + taken &&
                   (popup.row->isHidden() ||
                    popup.row->height() == popup.row->sizeHint().height()) &&
                   collisions(popup.row).isEmpty();
        };
        popup.row->begin(sentence, "en");
        described({});
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        QVERIFY(fits());
        const int one = popup.grown;
        popup.part("wordChoose")->click();
        QVERIFY(fits());
        QVERIFY(popup.grown > one);
        popup.choose("ubiquitous");
        described("juːˈbɪkwɪtəs");
        QVERIFY(fits());
        // Two lines of an answer.
        popup.row->speak(false);
        answer("pronounce_speak",
               {{"type", "pronounce_error"},
                {"text", "The speech server did not answer in time. Check its address in "
                         "Settings → Words, and that it runs."}},
               {});
        QVERIFY(fits());
        const int two = popup.part<QLabel>("wordAnswer")->height();
        QVERIFY(two > popup.fontMetrics().height());
        // Another width, another number of lines.
        popup.resize(400, popup.height());
        QCoreApplication::sendPostedEvents();
        QCOMPARE(popup.row->height(), popup.row->sizeHint().height());
        popup.resize(470, popup.height());
        QCoreApplication::sendPostedEvents();
        popup.row->stop();
        QVERIFY(fits());
        QCOMPARE(popup.grown, one);
        popup.row->begin({}, "en");
        QVERIFY(fits());
        QCOMPARE(popup.grown, 0);
    }

    // ----- A sentence -----

    void a_sentence_offers_its_words() {
        Popup popup;
        popup.row->begin(sentence, "en");
        // A sentence is heard with its punctuation. Nobody reads a line of transcription.
        QCOMPARE(lastOfType("pronounce_describe")["text"].toString(), QString(sentence));
        described("ˈplæstɪk", {{"language", "en-gb"}});
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        QVERIFY(!popup.part<QLabel>("wordTranscription")->isVisible());
        QVERIFY(!popup.part("wordSay")->isVisible());
        QVERIFY(popup.part("wordSave")->isVisible());
        popup.row->translated({{"request_id", "selection-1"},
                               {"text", "Пластик вездесущ в море."},
                               {"source", "en"},
                               {"target", "ru"}});
        auto *choose = popup.part("wordChoose");
        QVERIFY(choose->isVisible());
        choose->click();
        QCOMPARE(popup.words(), QStringList({"Plastic", "is", "ubiquitous", "in", "the", "sea",
                                             "and", "not", "small"}));

        // The row turns to the word, with its own translation and the sentence it was found in.
        popup.choose("ubiquitous");
        QCOMPARE(lastOfType("pronounce_describe")["text"].toString(), QString("ubiquitous"));
        QCOMPARE(lastOfType("pronounce_describe")["language"].toString(), QString("en"));
        described("juːˈbɪkwɪtəs");
        const auto asked = lastOfType("vocab_translate");
        QCOMPARE(asked["term"].toString(), QString("ubiquitous"));
        QCOMPARE(asked["source"].toString(), QString("en"));
        QCOMPARE(asked["target"].toString(), QString("ru"));
        const auto *meaning = popup.part<QLabel>("wordMeaning");
        QVERIFY(meaning->isVisible());
        translatedWord("вездесущий");
        QCOMPARE(meaning->accessibleName(), QString("ubiquitous — вездесущий"));
        QVERIFY(popup.part<QLabel>("wordTranscription")->isVisible());
        QVERIFY(!choose->isVisible());
        const auto word = popup.row->word();
        QCOMPARE(word.term, QString("ubiquitous"));
        QCOMPARE(word.translation, QString("вездесущий"));
        QCOMPARE(word.ipa, QString("juːˈbɪkwɪtəs"));
        QCOMPARE(word.context, QString(sentence));
        QCOMPARE(word.target, QString("ru"));

        // Another word at once, and an answer about the one before it.
        const auto old = asked["id"];
        popup.choose("sea");
        QCOMPARE(countOfType("vocab_translate"), 2);
        QVERIFY(
            !Words::receive({{"type", "vocab_translation"}, {"id", old}, {"translation", "x"}}));
        QVERIFY(popup.row->word().translation.isEmpty());
        // Without a translation the word stands alone, and the line under it says why.
        answer("vocab_translate",
               {{"type", "vocab_translation"}, {"translation", ""}, {"text", "Offline"}}, {});
        QCOMPARE(meaning->accessibleName(), QString("sea"));
        QCOMPARE(popup.part<QLabel>("wordAnswer")->text(), QString("Offline"));

        // Back to the sentence, by the button or by the same word again.
        popup.part("wordBack")->click();
        QVERIFY(!meaning->isVisible());
        QVERIFY(choose->isVisible());
        QCOMPARE(popup.row->word().term, Words::term(sentence));
        QCOMPARE(popup.row->word().translation, QString("Пластик вездесущ в море."));
        popup.choose("sea");
        popup.choose("sea");
        QCOMPARE(popup.row->word().term, Words::term(sentence));
        choose->click();
        QVERIFY(popup.words().isEmpty());

        // The popup closed: the next one starts afresh.
        choose->click();
        popup.choose("small");
        popup.hide();
        popup.row->stop();
        QVERIFY(popup.part<>("wordBack")->isHidden());
        QVERIFY(popup.part<QWidget>("wordChips")->isHidden());
    }
    // Dictation or a missing translation: the word's language comes from the sentence.
    void a_word_takes_the_language_of_its_sentence() {
        Popup popup;
        popup.row->begin("Das Gift ist im Wasser.", "auto");
        described({}, {{"language", "de"}});
        popup.show();
        popup.part("wordChoose")->click();
        popup.choose("Gift");
        QCOMPARE(lastOfType("pronounce_describe")["language"].toString(), QString("de"));
        // Nothing says yet into which language.
        QCOMPARE(countOfType("vocab_translate"), 0);
        popup.row->translated({{"request_id", "1"},
                               {"text", "The poison is in the water."},
                               {"source", "de"},
                               {"target", "en"}});
        QCOMPARE(lastOfType("vocab_translate")["target"].toString(), QString("en"));
    }
    void a_long_text_shows_its_words_page_by_page() {
        QStringList all;
        for (int i = 0; i < 130; ++i)
            all << QString("word%1%2").arg(QChar('a' + i / 26)).arg(QChar('a' + i % 26));
        const auto text = all.join(' ');
        QVERIFY(text.size() > Words::maxTerm);
        Popup popup;
        popup.row->begin(text, "en");
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        // Too long to keep, but it can be heard, and its words can be chosen.
        QVERIFY(!popup.part("wordSave")->isVisible());
        QVERIFY(popup.part("wordListen")->isVisible());
        popup.part("wordChoose")->click();
        QStringList seen;
        QSet<int> heights;
        auto *more = popup.part<QAbstractButton>("wordChipsMore");
        const auto first = popup.words();
        for (int page = 0; page < 40; ++page) {
            const auto words = popup.words();
            QVERIFY(!words.isEmpty());
            QSet<int> lines;
            for (auto *chip : popup.row->findChildren<QAbstractButton *>("wordChip"))
                if (chip->isVisible()) {
                    lines.insert(chip->y());
                    QVERIFY(chip->parentWidget()->rect().contains(chip->geometry()));
                    QVERIFY(!more->isVisible() || !chip->geometry().intersects(more->geometry()));
                }
            QVERIFY(lines.size() <= 3);
            QVERIFY(more->parentWidget()->rect().contains(more->geometry()));
            heights.insert(popup.height());
            seen << words;
            more->click();
            if (popup.words() == first)
                break;
        }
        QCOMPARE(seen, all);
        // The popup stands still while one looks for the word.
        QCOMPARE(heights.size(), 1);
    }

    // ----- The translator -----

    // It is closed while a word is recorded: nothing on the screen would say so any more.
    void the_microphone_closes_with_the_translator() {
        microphone(synthetic(700, 0));
        recognizer();
        QWidget translator;
        auto *footer = new QHBoxLayout(&translator);
        auto *row = new Words::Row(Words::Place::Translator);
        footer->addWidget(row, 1);
        translator.resize(420, 60);
        row->begin("water", "en");
        translator.show();
        QVERIFY(QTest::qWaitForWindowExposed(&translator));
        described("ˈwɔːtə");
        auto *say = row->findChild<QPushButton *>("wordSay");
        say->click();
        const auto *clip = [&]() -> Dictation::Clip * {
            for (auto *object : row->findChildren<QObject *>())
                if (auto *found = dynamic_cast<Dictation::Clip *>(object))
                    return found;
            return nullptr;
        }();
        QVERIFY(clip && clip->isRecording());
        translator.hide();
        QVERIFY(!clip->isRecording());
        translator.show();
        QCOMPARE(say->accessibleName(), QString("Say it"));
        QVERIFY(row->findChild<QLabel *>("wordAnswer")->isHidden());
        QCOMPARE(countOfType("pronounce_check"), 0);
    }
    // The translator goes on translating while it is closed, and a word that was just saved there
    // gets the answer.
    void a_word_saved_in_the_translator_is_filled_in_while_it_is_closed() {
        QWidget translator;
        auto *footer = new QHBoxLayout(&translator);
        auto *row = new Words::Row(Words::Place::Translator);
        footer->addWidget(row, 1);
        translator.resize(420, 60);
        row->begin("water", "auto");
        row->expect("uk");
        translator.show();
        described("ˈwɔːtə");
        row->findChild<QPushButton *>("wordSave")->click();
        Vocabulary::receive({{"type", "vocab_word"},
                             {"id", lastOfType("vocab_save")["id"]},
                             {"saved", true},
                             {"word_id", "water"},
                             {"press", "water"}});
        translator.hide();
        row->translated(
            {{"request_id", "1"}, {"text", "вода"}, {"source", "en"}, {"target", "uk"}});
        QCOMPARE(lastOfType("vocab_edit")["fill"].toObject()["translation"].toString(),
                 QString("вода"));
    }
    void the_translators_row_asks_only_while_it_is_seen() {
        QWidget translator;
        auto *footer = new QHBoxLayout(&translator);
        auto *row = new Words::Row(Words::Place::Translator);
        footer->addWidget(row, 1);
        footer->addWidget(new QPushButton("Translate"));
        translator.resize(420, 60);
        row->begin("water", "en");
        QTest::qWait(300);
        QCOMPARE(countOfType("pronounce_describe"), 0);
        translator.show();
        QCOMPARE(countOfType("pronounce_describe"), 1);
        described("ˈwɔːtə");
        // A sentence gets no row there, a word selected in it does.
        row->begin(sentence, "en");
        QVERIFY(row->isHidden());
        row->translated(
            {{"request_id", "1"}, {"text", "Море"}, {"source", "en"}, {"target", "ru"}});
        row->pick("ubiquitous", sentence);
        QVERIFY(!row->isHidden());
        QTRY_COMPARE(lastOfType("pronounce_describe")["text"].toString(), QString("ubiquitous"));
        QCOMPARE(row->word().context, QString(sentence));
        // "Translate as you type" is on, so its translation is asked for as well.
        QCOMPARE(lastOfType("vocab_translate")["term"].toString(), QString("ubiquitous"));
        translatedWord("вездесущий");
        QCOMPARE(row->findChild<QLabel *>("wordMeaning")->toolTip(), QString("вездесущий"));
        row->unpick();
        QVERIFY(row->isHidden());
        // Where translating waits for a press, a selection sends nothing out.
        testConfig["translate_as_you_type"] = false;
        row->pick("small", sentence);
        QTRY_COMPARE(lastOfType("pronounce_describe")["text"].toString(), QString("small"));
        QCOMPARE(countOfType("vocab_translate"), 1);
    }
    void the_translators_row_fits_in_220_pixels() {
        microphone(synthetic(700, 0));
        recognizer();
        QWidget translator;
        auto *row = new Words::Row(Words::Place::Translator, {}, &translator);
        translator.resize(300, 60);
        translator.show();
        row->begin("incomprehensibilities", "en");
        row->translated({{"request_id", "1"}, {"text", "x"}, {"source", "en"}, {"target", "ru"}});
        described("ɪnˌkɒmpɹɪˌhɛnsəˈbɪlɪtiz");
        for (const int width : {220, 260, 300}) {
            row->setGeometry(0, 0, width, 40);
            QCoreApplication::sendPostedEvents();
            QVERIFY2(collisions(row).isEmpty(), qPrintable(collisions(row)));
            for (const auto &name : {"wordListen", "wordListenSlowly", "wordSay", "wordSave"})
                QVERIFY(row->findChild<QPushButton *>(name)->isVisible());
        }
    }

    // ----- Keys and the focus -----

    void keys_work_while_the_field_has_the_focus() {
        Popup popup;
        readyToSay(popup, synthetic(700, 0));
        // The translator behind it has a row, too: the one in front acts.
        QWidget behind;
        auto *other = new Words::Row(Words::Place::Translator, {}, &behind);
        other->begin("water", "en");
        behind.show();
        activate(popup);
        popup.field->setFocus();
        sentMessages.clear();
        QTest::keyClick(popup.field, Qt::Key_S, Qt::ControlModifier);
        QCOMPARE(countOfType("vocab_save"), 1);
        QCOMPARE(lastOfType("vocab_save")["word"].toObject()["term"].toString(),
                 QString("ubiquitous"));
        QTest::keyClick(popup.field, Qt::Key_P, Qt::ControlModifier);
        QCOMPARE(countOfType("pronounce_speak"), 1);
        QCOMPARE(lastOfType("pronounce_speak")["text"].toString(), QString("ubiquitous"));
        QVERIFY(!lastOfType("pronounce_speak")["slow"].toBool());
        QTest::keyClick(popup.field, Qt::Key_P, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(countOfType("pronounce_speak"), 2);
        QVERIFY(lastOfType("pronounce_speak")["slow"].toBool());
        sounds("finished");
        QTest::keyClick(popup.field, Qt::Key_M, Qt::ControlModifier);
        QVERIFY(popup.part("wordSay")->accessibleName().startsWith("Listening."));
        QTest::keyClick(popup.field, Qt::Key_Escape);

        // A click leaves the keyboard in the field, for every button of the row.
        QVERIFY(popup.field->hasFocus());
        for (const auto &name : {"wordListen", "wordListenSlowly", "wordSave"}) {
            QTest::mouseClick(popup.part(name), Qt::LeftButton);
            QVERIFY(popup.field->hasFocus());
        }
        QVERIFY(popup.field->text().isEmpty());
    }

    // ----- Say it -----

    void saying_a_word_shows_what_was_understood() {
        Popup popup;
        readyToSay(popup, synthetic(700, 4000));
        auto *say = popup.part("wordSay");
        auto *line = popup.part<QLabel>("wordAnswer");
        say->click();
        QCOMPARE(say->accessibleName(), QString("Listening. Press when you have said it."));
        // It ends by itself after a pause, long before the silence is over.
        QTRY_VERIFY(!lastOfType("pronounce_check").isEmpty());
        const auto asked = lastOfType("pronounce_check");
        QCOMPARE(asked["text"].toString(), QString("ubiquitous"));
        QCOMPARE(asked["language"].toString(), QString("en-gb"));
        QFileInfo recording(asked["path"].toString());
        QVERIFY(recording.exists());
        QCOMPARE(recording.permissions() &
                     (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther),
                 QFile::Permissions());
        QVERIFY(recording.size() > 44 + 32 * 1500 && recording.size() < 44 + 32 * 2000);
        QCOMPARE(line->accessibleName(), QString("Checking what was understood…"));

        checked("match", "Ubiquitous.");
        QCOMPARE(line->accessibleName(), QString("Understood as “Ubiquitous”."));
        QCOMPARE(say->accessibleName(), QString("Say it"));

        // Sounds that differ are underlined and bold, not only coloured.
        say->click();
        QTRY_COMPARE(countOfType("pronounce_check"), 2);
        checked("close", "ubiquitos",
                {{"ipa", "juːˈbɪkwɪtəs"},
                 {"heard_ipa", "juːˈbɪkwɪtɒs"},
                 {"parts", QJsonArray{QJsonObject{{"text", "juːˈbɪkwɪt"}, {"ok", true}},
                                      QJsonObject{{"text", "ə"}, {"ok", false}},
                                      QJsonObject{{"text", "s"}, {"ok", true}}}}});
        QCOMPARE(line->accessibleName(), QString("Understood as “ubiquitos”. Different: ə"));
        QTextDocument shown;
        shown.setHtml(line->text());
        QCOMPARE(shown.toPlainText(),
                 QString("Understood as “ubiquitos”. Different: /juːˈbɪkwɪtəs/"));
        QTextCursor cursor(&shown);
        cursor.setPosition(int(shown.toPlainText().indexOf("ə")) + 1);
        QVERIFY(cursor.charFormat().fontUnderline());
        QCOMPARE(cursor.charFormat().fontWeight(), int(QFont::Bold));
        cursor.setPosition(int(shown.toPlainText().indexOf("t")) + 1);
        QVERIFY(!cursor.charFormat().fontUnderline());

        // Another spelling of the same sounds is right.
        say->click();
        QTRY_COMPARE(countOfType("pronounce_check"), 3);
        checked("match", "you bick witness");
        QCOMPARE(line->accessibleName(),
                 QString("Understood as “you bick witness”, which sounds the same."));
        say->click();
        QTRY_COMPARE(countOfType("pronounce_check"), 4);
        checked("unheard", {});
        QVERIFY(line->text().startsWith("Nothing was understood."));
        // Where nothing was right there is nothing to point out.
        say->click();
        QTRY_COMPARE(countOfType("pronounce_check"), 5);
        checked("different", "<b>water</b>",
                {{"parts", QJsonArray{QJsonObject{{"text", "juːˈbɪkwɪtəs"}, {"ok", false}}}}});
        QCOMPARE(line->accessibleName(), QString("Understood as “<b>water</b>”."));
        shown.setHtml(line->text());
        QCOMPARE(shown.toPlainText(), line->accessibleName());

        // The answer belongs to this word.
        popup.row->begin("water", "en");
        QVERIFY(!line->isVisible());
    }
    void without_a_transcription_the_answer_is_plain_text() {
        Popup popup;
        microphone(synthetic(700, 4000));
        recognizer();
        popup.row->begin("вода", "uk");
        described({}, {{"language", "uk"}, {"stress_uncertain", true}});
        popup.show();
        popup.part("wordSay")->click();
        QTRY_VERIFY(!lastOfType("pronounce_check").isEmpty());
        checked("different", "рука", {{"ipa", ""}, {"heard_ipa", ""}, {"parts", QJsonArray{}}});
        QCOMPARE(popup.part<QLabel>("wordAnswer")->text(), QString("Understood as “рука”."));
    }
    void a_recording_can_be_ended_and_given_up() {
        Popup popup;
        readyToSay(popup, synthetic(700, 0));
        auto *say = popup.part("wordSay");
        auto *line = popup.part<QLabel>("wordAnswer");
        activate(popup);
        popup.field->setFocus();

        // Esc gives it up and leaves the popup open; the next Esc is the popup's.
        say->click();
        QTRY_COMPARE(line->accessibleName(), QString("Listening… Say “ubiquitous” now."));
        QTest::keyClick(popup.field, Qt::Key_Escape);
        QCOMPARE(say->accessibleName(), QString("Say it"));
        QVERIFY(!line->isVisible());
        QCOMPARE(popup.escapes, 0);
        QTest::keyClick(popup.field, Qt::Key_Escape);
        QCOMPARE(popup.escapes, 1);
        QCOMPARE(countOfType("pronounce_check"), 0);
        QVERIFY(recordings().isEmpty());

        // Pressed twice in a hurry, nothing was said.
        say->click();
        say->click();
        QCOMPARE(say->accessibleName(), QString("Say it"));
        QVERIFY(!line->isVisible());
        QCOMPARE(countOfType("pronounce_check"), 0);

        // Pressed again after the word, it ends at once with what was said.
        say->click();
        QTRY_VERIFY(line->isVisible());
        QTest::qWait(600);
        say->click();
        QCOMPARE(countOfType("pronounce_check"), 1);
        // Nobody waits for the answer any more.
        const auto late = lastOfType("pronounce_check")["id"];
        say->click();
        QCOMPARE(countOfType("pronounce_stop"), 1);
        Words::receive({{"type", "pronounce_checked"},
                        {"id", late},
                        {"verdict", "match"},
                        {"heard", "ubiquitous"}});
        QVERIFY(!line->isVisible());

        // So does closing the popup, and listening to the word.
        say->click();
        QTRY_VERIFY(line->isVisible());
        popup.part("wordListen")->click();
        QCOMPARE(say->accessibleName(), QString("Say it"));
        QVERIFY(!line->isVisible());
        QCOMPARE(countOfType("pronounce_check"), 1);
        popup.row->stop();
        QVERIFY(!popup.part("wordListen")->isChecked());
    }
    // The microphone would hear the voice instead of the person.
    void the_microphone_waits_until_the_voice_is_silent() {
        Popup popup;
        readyToSay(popup, synthetic(700, 0));
        const auto records = [&] {
            for (auto *child : popup.row->findChildren<QObject *>())
                if (auto *clip = dynamic_cast<Dictation::Clip *>(child))
                    return clip->isRecording();
            return false;
        };
        popup.row->speak(false);
        sounds("playing");
        popup.part("wordSay")->click();
        QCOMPARE(countOfType("pronounce_stop"), 1);
        QVERIFY(popup.part("wordSay")->accessibleName().startsWith("Listening."));
        QVERIFY(!records());
        sounds("stopped");
        QVERIFY(records());
        popup.row->stop();
        QVERIFY(!records());
    }
    void dictation_and_a_word_share_one_microphone() {
        Popup popup;
        readyToSay(popup, synthetic(700, 0));
        auto *say = popup.part("wordSay");
        auto *line = popup.part<QLabel>("wordAnswer");
        say->click();
        QTRY_VERIFY(line->isVisible());
        Dictation::start();
        QVERIFY(Dictation::isRecording());
        QCOMPARE(say->accessibleName(), QString("Say it"));
        QVERIFY(!line->isVisible());
        say->click();
        QCOMPARE(line->text(), QString("Finish the dictation first."));
        QVERIFY(Dictation::isRecording());
        Dictation::pill()->findChild<QPushButton *>("dictationCancel")->click();
        QVERIFY(!Dictation::isBusy());
        say->click();
        QTRY_COMPARE(line->accessibleName(), QString("Listening… Say “ubiquitous” now."));
        popup.row->stop();
    }
    void nothing_to_understand_speech_with_offers_nothing() {
        Popup popup;
        microphone(synthetic(700, 0));
        popup.row->begin("water", "en");
        described("ˈwɔːtə");
        popup.show();
        auto *say = popup.part("wordSay");
        QVERIFY(!say->isVisible());
        // Installed since, and Settings → Modes looked again.
        recognizer();
        QVERIFY(say->isVisible());
        // Dictation is switched off in Settings → Modes.
        testConfig["modes"] = QJsonObject{{"dictate", QJsonObject{{"enabled", false}}}};
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QVERIFY(!say->isVisible());
        QVERIFY(Dictation::recognizer().problem.startsWith("Dictation is turned off"));
        testConfig = {};
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QVERIFY(say->isVisible());
        // No recorder.
        const auto path = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", path); });
        qputenv("PATH", "/nonexistent");
        Dictation::setRecorderCommand({});
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QVERIFY(!say->isVisible());
        QVERIFY(Dictation::recognizer().problem.startsWith("No microphone recorder was found"));
    }

    // ----- The recorder for one word -----

    void a_clip_explains_silence_and_leaves_nothing_behind() {
        Dictation::Clip clip;
        QStringList paths, messages, details;
        int levels = 0;
        clip.finished = [&](const QString &path) { paths << path; };
        clip.failed = [&](const QString &message, const QString &detail) {
            messages << message;
            details << detail;
        };
        clip.level = [&](qreal level) {
            QVERIFY(level >= 0 && level <= 1);
            ++levels;
        };
        // Only the room, until the longest time is over.
        microphone(synthetic(0, 3000));
        clip.start(600, 900);
        QVERIFY(clip.isRecording());
        QTRY_COMPARE(messages.size(), 1);
        QVERIFY(messages.last().startsWith("Only silence was heard."));
        QVERIFY(levels > 0);
        // A microphone that sends nothing.
        Dictation::setRecorderCommand({"/bin/sleep", "30"});
        clip.start(600, 900);
        QTRY_COMPARE(messages.size(), 2);
        QVERIFY(messages.last().startsWith("The microphone sent no sound."));
        // One that fails, with its own words for the details.
        Dictation::setRecorderCommand({"/bin/sh", "-c", "echo 'no such device' >&2; exit 3"});
        clip.start(5000, 900);
        QTRY_COMPARE(messages.size(), 3);
        QVERIFY(!messages.last().isEmpty());
        QCOMPARE(details.last(), QString("no such device"));
        QVERIFY(!clip.isRecording());
        // Pressed twice: there is nothing to explain.
        Dictation::setRecorderCommand({"/bin/sleep", "30"});
        clip.start(5000, 900);
        clip.finish();
        QCOMPARE(messages.size(), 4);
        QVERIFY(messages.last().isEmpty());
        // Given up: nobody hears of it, and no file stays.
        microphone(synthetic(700, 0));
        levels = 0;
        clip.start(5000, 900);
        QTRY_VERIFY(levels > 0);
        clip.cancel();
        QVERIFY(!clip.isRecording());
        QTest::qWait(50);
        QCOMPARE(messages.size(), 4);
        QVERIFY(paths.isEmpty());
        // Endless speech ends at the longest time.
        clip.start(700, 900);
        QTRY_COMPARE(paths.size(), 1);
        QVERIFY(QFile::remove(paths.first()));
    }

    // ----- Listen buttons outside the row -----

    void a_whole_text_is_read_aloud_and_stopped_by_the_same_button() {
        QObject owner;
        int changes = 0;
        Words::whenSpeechChanges(&owner, [&] { ++changes; });
        QVERIFY(Words::canSpeak());
        Words::receive({{"type", "pronounce_engines"}, {"available", false}});
        Words::receive({{"type", "pronounce_engines"}, {"available", false}});
        Words::receive({{"type", "pronounce_engines"}, {"available", true}});
        QCOMPARE(changes, 2);

        Words::listen(sentence, "en");
        QCOMPARE(lastOfType("pronounce_speak")["text"].toString(), QString(sentence));
        QCOMPARE(lastOfType("pronounce_speak")["slow"].toBool(), false);
        sounds("playing");
        Words::listen(sentence, "en");
        QCOMPARE(countOfType("pronounce_speak"), 1);
        QCOMPARE(countOfType("pronounce_stop"), 1);
        sounds("stopped");
        Words::listen(sentence, "en");
        // The translation's button takes over from the original's.
        Words::listen("Пластик в море.", "ru");
        QCOMPARE(countOfType("pronounce_speak"), 3);
        sounds("finished");
        Words::listen("Пластик в море.", "ru");
        QCOMPARE(countOfType("pronounce_speak"), 4);
        QVERIFY(statuses.isEmpty());
        answer("pronounce_speak",
               {{"type", "pronounce_error"}, {"text", "There is no voice for this language."}}, {});
        QCOMPARE(statuses, QStringList("There is no voice for this language."));
        Words::listen("  ", "en");
        QCOMPARE(countOfType("pronounce_speak"), 4);
    }

    // ----- Settings -----

    void the_settings_say_what_speaks_and_what_to_install() {
        Settings settings;
        const auto status = [&] { return settings.field<QLabel>("pronunciationStatus")->text(); };
        const auto badge = [&] { return settings.field<QLabel>("pronunciationTierBadge")->text(); };
        const auto badgeTone = [&] {
            return settings.field<QLabel>("pronunciationTierBadge")->property("tone").toString();
        };
        // Opening the page looks, without a click.
        QTRY_COMPARE(countOfType("pronounce_engines"), 1);
        found({"espeak-ng"});
        QVERIFY2(status().startsWith("espeak-ng speaks: clear, but robotic. For natural offline"),
                 qPrintable(status()));
        QCOMPARE(badge(), QString("Robotic fallback · espeak-ng active"));
        QCOMPARE(badgeTone(), QString("caution"));
        auto *engine = settings.field<QComboBox>("pronunciationEngine");
        QCOMPARE(engine->itemText(engine->findData("piper")),
                 QString("Piper · Neural local (not found)"));
        QCOMPARE(engine->itemText(engine->findData("espeak-ng")),
                 QString("espeak-ng · Robotic fallback"));
        QCOMPARE(engine->itemText(engine->findData("auto")), QString("Automatic"));
        QCOMPARE(engine->itemText(engine->findData("speech-dispatcher")),
                 QString("System speech · OS fallback (not found)"));
        // The server is not something to be found.
        QCOMPARE(engine->itemText(engine->findData("server")),
                 QString("Speech server · Cloud / local API"));

        found({"espeak-ng", "piper"}, {}, {"en-gb", "de"});
        QCOMPARE(badge(), QString("Neural local · Piper active"));
        QCOMPARE(badgeTone(), QString("good"));
        QCOMPARE(status(),
                 QString("Piper speaks English, German with natural neural voices, and espeak-ng "
                         "falls back for every other language."));
        settings.choose("pronunciationEngine", "piper");
        QCOMPARE(badge(), QString("Neural local · Ready"));
        QVERIFY(status().startsWith("Piper speaks English, German locally with natural neural"));
        found({"espeak-ng"}, {}, {"en-gb"});
        QCOMPARE(badge(), QString("Neural local · piper-tts missing"));
        QVERIFY(status().startsWith("Voice files were found, but not the piper-tts program."));
        found({"espeak-ng"}, {}, {}, true);
        QCOMPARE(engine->itemText(engine->findData("piper")),
                 QString("Piper · Neural local (no voices)"));
        QCOMPARE(badge(), QString("Neural local · No voices"));
        QVERIFY(status().startsWith("piper-tts is ready, but no voice files are installed yet."));
        found({"espeak-ng"});
        QVERIFY(status().startsWith("Piper needs the piper-tts program"));
        found({"espeak-ng"}, {{"player", ""}});
        QCOMPARE(badgeTone(), QString("error"));
        QVERIFY(status().startsWith("No program that plays sound was found."));
        // Even if system speech is ready, engines that need an audio player report the missing player.
        found({"espeak-ng", "speech-dispatcher"}, {{"player", ""}});
        settings.choose("pronunciationEngine", "espeak-ng");
        QVERIFY(status().startsWith("No program that plays sound was found."));
        settings.choose("pronunciationEngine", "speech-dispatcher");
        QCOMPARE(badge(), QString("OS fallback · System speech"));
        QVERIFY(status().startsWith("The speech service of your system speaks"));
        // The server validates URL safety and reflects local vs cloud readiness.
        found({"espeak-ng"});
        settings.choose("pronunciationEngine", "server");
        QCOMPARE(badge(), QString("Speech server · Setup needed"));
        QVERIFY(status().startsWith("Choose a preset below or enter the address"));
        settings.field<QLineEdit>("pronunciationServer")->setText("http://speech.example/v1");
        QCOMPARE(badge(), QString("Speech server · Invalid URL"));
        QCOMPARE(badgeTone(), QString("error"));
        QVERIFY(status().contains("HTTPS"));
        settings.field<QLineEdit>("pronunciationServer")->setText("https://speech.example/v1");
        QCOMPARE(badge(), QString("Cloud server · Ready"));
        QCOMPARE(badgeTone(), QString("good"));
        QVERIFY(status().startsWith("Your speech server speaks."));
        settings.field<QLineEdit>("pronunciationServer")->setText("http://127.0.0.1:8880/v1");
        QCOMPARE(badge(), QString("Local server · Ready"));
        settings.choose("pronunciationEngine", "auto");
        found({});
        QCOMPARE(badge(), QString("Unavailable · No engine found"));
        QVERIFY(status().startsWith("Nothing here can speak yet. Install espeak-ng"));
        QVERIFY(settings.field<QLabel>("pronunciationTranscription")
                    ->text()
                    .startsWith("Transcriptions need espeak-ng"));
        // Check again looks again.
        sentMessages.clear();
        settings.field<QPushButton>("pronunciationCheck")->click();
        QCOMPARE(countOfType("pronounce_engines"), 1);
        // Say it belongs to the recognizer of Dictation.
        auto *saying = settings.field<QLabel>("pronunciationSaying");
        QVERIFY(saying->text().startsWith("“Say it” is not offered: No speech-to-text engine"));
        recognizer();
        QCOMPARE(saying->text(),
                 QString("“Say it” uses Voxtype, the speech recognizer of Dictation."));
    }
    void the_settings_are_collected() {
        Settings settings({{"slow", .75}, {"english", "american"}});
        // A speed from the file that is not in the list stays.
        QCOMPARE(settings.saved()["slow"].toDouble(), .75);
        QCOMPARE(settings.saved()["english"].toString(), QString("american"));
        QVERIFY(settings.field<QPushButton>("pronunciationAccentAmerican")->isChecked());
        settings.field<QCheckBox>("pronunciationEnabled")->setChecked(false);
        QVERIFY(!settings.field<QCheckBox>("pronunciationLookups")->isEnabled());
        settings.field<QCheckBox>("pronunciationLookups")->setChecked(false);
        settings.field<QPushButton>("pronunciationAccentBritish")->click();
        QCOMPARE(settings.saved()["english"].toString(), QString("british"));
        settings.choose("pronunciationSlow", .6);
        settings.field<QLineEdit>("pronunciationPiperVoices")->setText(" /voices ");
        // The server's fields show only with the server, and say where the words go.
        auto *address = settings.field<QLineEdit>("pronunciationServer");
        QVERIFY(!address->isVisible());
        settings.choose("pronunciationEngine", "server");
        for (const auto &name : {"pronunciationServer", "pronunciationModel", "pronunciationVoice",
                                 "pronunciationKey"})
            QVERIFY(settings.field<QLineEdit>(name)->isVisible());
        QVERIFY(!settings.field<QLineEdit>("pronunciationPiperVoices")->isVisible());
        const auto labels = settings.page.findChildren<QLabel *>();
        QVERIFY(std::any_of(labels.begin(), labels.end(), [](auto *label) {
            return label->isVisible() && label->text().contains("are sent to this server");
        }));
        address->setText(" http://127.0.0.1:8880/v1 ");
        settings.field<QLineEdit>("pronunciationModel")->setText("kokoro");
        settings.field<QLineEdit>("pronunciationVoice")->clear();
        QCOMPARE(settings.saved(), (QJsonObject{{"enabled", false},
                                                {"engine", "server"},
                                                {"english", "british"},
                                                {"slow", .6},
                                                {"speak_lookups", false},
                                                {"piper_voices", "/voices"},
                                                {"server_url", "http://127.0.0.1:8880/v1"},
                                                {"server_model", "kokoro"},
                                                {"server_voice", "alloy"},
                                                // What the page does not show stays as it is.
                                                {"server_key_env", "MY_KEY"},
                                                {"future", 1}}));
    }
    void server_presets_fill_safe_defaults_and_voice_catalog_downloads_work() {
        Settings settings;
        const QJsonArray catalog{
            QJsonObject{{"id", "en_GB-cori-high"},
                        {"language", "en-gb"},
                        {"speaker", "Cori"},
                        {"quality", "high"},
                        {"bytes", 114224315},
                        {"installed", true}},
            QJsonObject{{"id", "en_US-lessac-high"},
                        {"language", "en-us"},
                        {"speaker", "Lessac"},
                        {"quality", "high"},
                        {"bytes", 113900084},
                        {"installed", false}},
            QJsonObject{{"id", "uk_UA-tetiana-high"},
                        {"language", "uk-ua"},
                        {"speaker", "Tetiana"},
                        {"quality", "high"},
                        {"bytes", 114208929},
                        {"installed", false}},
            QJsonObject{{"id", "ru_RU-dmitri-medium"},
                        {"language", "ru-ru"},
                        {"speaker", "Dmitri"},
                        {"quality", "medium"},
                        {"bytes", 63228181},
                        {"installed", false}},
            QJsonObject{{"id", "de_DE-thorsten-high"},
                        {"language", "de-de"},
                        {"speaker", "Thorsten"},
                        {"quality", "high"},
                        {"bytes", 113900076},
                        {"installed", false}},
        };
        const QJsonArray details{QJsonObject{{"name", "en_GB-cori-high"},
                                             {"speaker", "Cori"},
                                             {"language", "en-gb"},
                                             {"quality", "high"}}};
        found({"espeak-ng", "piper"},
              {{"piper_catalog", catalog},
               {"piper_voices", details},
               {"piper_folder", "/home/user/.local/share/piper/voices"}},
              {"en-gb"}, true);
        QVERIFY(settings.field<QLabel>("pronunciationInstalledVoices")->text().contains("Cori"));
        auto *coriBtn = settings.field<QPushButton>("pronunciationDownload_en_GB-cori-high");
        auto *lessacBtn = settings.field<QPushButton>("pronunciationDownload_en_US-lessac-high");
        auto *deBtn = settings.field<QPushButton>("pronunciationDownload_de_DE-thorsten-high");
        QVERIFY(coriBtn && lessacBtn && deBtn);
        QVERIFY(!coriBtn->isEnabled());
        QCOMPARE(coriBtn->text(), QString("Installed"));
        QVERIFY(lessacBtn->isEnabled());
        QVERIFY(!deBtn->isVisible());
        settings.field<QPushButton>("pronunciationMoreVoices")->click();
        QVERIFY(deBtn->isVisible());

        // Clicking Download sends pronounce_download_voice and clicking again cancels it.
        sentMessages.clear();
        lessacBtn->click();
        const auto req = lastOfType("pronounce_download_voice");
        QCOMPARE(req["voice_id"].toString(), QString("en_US-lessac-high"));
        QCOMPARE(lessacBtn->text(), QString("Cancel"));
        Words::receive({{"type", "pronounce_download_progress"},
                        {"id", req["id"]},
                        {"voice_id", "en_US-lessac-high"},
                        {"downloaded", 50000000},
                        {"total", 113900084},
                        {"percent", 44},
                        {"text", "Downloading Lessac…"}});
        auto *dlStatus = settings.field<QLabel>("pronunciationDownloadStatus");
        QVERIFY(dlStatus->text().contains("44%"));
        lessacBtn->click();
        QCOMPARE(countOfType("pronounce_cancel_download"), 1);
        Words::receive({{"type", "pronounce_download_done"},
                        {"id", req["id"]},
                        {"voice_id", "en_US-lessac-high"},
                        {"ok", true}});
        QCOMPARE(dlStatus->text(), QString("Voice installed and ready."));

        // Speech server presets fill Kokoro (matching UK/US accent) and OpenAI cleanly.
        settings.choose("pronunciationEngine", "server");
        settings.field<QPushButton>("pronunciationAccentBritish")->click();
        settings.field<QPushButton>("pronunciationPresetKokoro")->click();
        QCOMPARE(settings.field<QLineEdit>("pronunciationServer")->text(),
                 QString("http://127.0.0.1:8880/v1"));
        QCOMPARE(settings.field<QLineEdit>("pronunciationModel")->text(), QString("kokoro"));
        QCOMPARE(settings.field<QLineEdit>("pronunciationVoice")->text(), QString("bf_emma"));
        settings.field<QPushButton>("pronunciationAccentAmerican")->click();
        settings.field<QPushButton>("pronunciationPresetKokoro")->click();
        QCOMPARE(settings.field<QLineEdit>("pronunciationVoice")->text(), QString("af_heart"));
        settings.field<QPushButton>("pronunciationPresetOpenAI")->click();
        QCOMPARE(settings.field<QLineEdit>("pronunciationServer")->text(),
                 QString("https://api.openai.com/v1"));
        QCOMPARE(settings.field<QLineEdit>("pronunciationModel")->text(), QString("tts-1"));
        QCOMPARE(settings.field<QLineEdit>("pronunciationVoice")->text(), QString("alloy"));
    }
    // The key goes to the core once. The page only learns that there is one.
    void the_key_of_the_server_leaves_the_page_at_once() {
        Settings settings({{"engine", "server"}, {"server_url", "http://127.0.0.1:8880/v1"}});
        found({"espeak-ng"});
        auto *key = settings.field<QLineEdit>("pronunciationKey");
        auto *store = settings.field<QPushButton>("pronunciationKeyStore");
        auto *remove = settings.field<QPushButton>("pronunciationKeyRemove");
        QVERIFY(key->isVisible() && !store->isEnabled() && !remove->isVisible());
        QCOMPARE(key->echoMode(), QLineEdit::Password);
        key->setText(" synthetic-key ");
        QVERIFY(!QJsonDocument(settings.saved()).toJson().contains("synthetic-key"));
        store->click();
        QCOMPARE(lastOfType("pronounce_key")["key"].toString(), QString("synthetic-key"));
        QVERIFY(key->text().isEmpty());
        found({"espeak-ng", "server"}, {{"key", true}});
        QVERIFY(!key->isVisible() && !store->isVisible() && remove->isVisible());
        remove->click();
        QCOMPARE(lastOfType("pronounce_key")["key"], QJsonValue(""));
        found({"espeak-ng", "server"});
        QVERIFY(key->isVisible() && !remove->isVisible());

        // One that is still in its field is entered by the dialog's Save, if the server is chosen.
        QCOMPARE(settings.drafts.size(), 1);
        const auto &draft = settings.drafts[0];
        QVERIFY(!draft.typed());
        key->setText("second-key");
        QVERIFY(draft.typed());
        settings.choose("pronunciationEngine", "espeak-ng");
        QVERIFY(!draft.typed());
        settings.choose("pronunciationEngine", "server");
        draft.enter();
        QCOMPARE(lastOfType("pronounce_key")["key"].toString(), QString("second-key"));
        QVERIFY(key->text().isEmpty() && !draft.typed());
    }
    void a_voice_is_tried_before_it_is_saved() {
        Settings settings;
        found({"espeak-ng"});
        auto *attempt = settings.field<QPushButton>("pronunciationTry");
        auto *attemptSlow = settings.field<QPushButton>("pronunciationTrySlow");
        auto *status = settings.field<QLabel>("pronunciationStatus");
        settings.choose("pronunciationEngine", "espeak-ng");
        settings.field<QPushButton>("pronunciationAccentAmerican")->click();
        attempt->click();
        const auto asked = lastOfType("pronounce_speak");
        QCOMPARE(asked["language"].toString(), QString("en"));
        QCOMPARE(asked["slow"].toBool(), false);
        QCOMPARE(asked["options"].toObject()["engine"].toString(), QString("espeak-ng"));
        QCOMPARE(asked["options"].toObject()["english"].toString(), QString("american"));
        QCOMPARE(attempt->text(), QString("Loading…"));
        sounds("playing");
        QCOMPARE(attempt->text(), QString("Stop"));
        attempt->click();
        QCOMPARE(countOfType("pronounce_stop"), 1);
        QCOMPARE(attempt->text(), QString("Test voice"));
        // Slow preview uses the selected slow speed and updates its label dynamically.
        settings.choose("pronunciationSlow", .6);
        QVERIFY(attemptSlow->text().contains(QLocale().toString(.6)));
        attemptSlow->click();
        QCOMPARE(lastOfType("pronounce_speak")["slow"].toBool(), true);
        QCOMPARE(lastOfType("pronounce_speak")["options"].toObject()["slow"].toDouble(), .6);
        sounds("playing");
        QCOMPARE(attemptSlow->text(), QString("Stop"));
        attemptSlow->click();
        // Why it cannot be heard, until something else is chosen.
        attempt->click();
        answer("pronounce_speak",
               {{"type", "pronounce_error"}, {"text", "The speech server cannot be used."}}, {});
        QCOMPARE(status->text(), QString("The speech server cannot be used."));
        QCOMPARE(attempt->text(), QString("Test voice"));
        settings.choose("pronunciationEngine", "auto");
        QVERIFY(status->text().startsWith("espeak-ng speaks"));
        // Piper without an English voice says something in a language it has.
        found({"piper"}, {}, {"de"});
        settings.choose("pronunciationEngine", "piper");
        attempt->click();
        QCOMPARE(lastOfType("pronounce_speak")["language"].toString(), QString("de"));
        QCOMPARE(lastOfType("pronounce_speak")["text"].toString(), QString("Deutsch"));
        attempt->click();
    }

    // ----- Letters -----

    // Transcriptions are drawn with a font Ranslator brings, so that they are complete on every
    // computer, and with one font, so that a mark sits on its letter. The check runs again in a
    // process that sees no other fonts.
    void every_phonetic_letter_is_in_the_bundled_font() {
        if (qEnvironmentVariableIsEmpty("RANSLATOR_BUNDLED_FONTS_ONLY")) {
            const auto fonts = QFINDTESTDATA("fixtures/bundled-fonts-only.conf");
            QVERIFY(!fonts.isEmpty());
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert("FONTCONFIG_FILE", fonts);
            environment.insert("RANSLATOR_BUNDLED_FONTS_ONLY", "1");
            QProcess again;
            again.setProcessEnvironment(environment);
            again.setProcessChannelMode(QProcess::MergedChannels);
            again.start(QCoreApplication::applicationFilePath(),
                        {"every_phonetic_letter_is_in_the_bundled_font"});
            QVERIFY(again.waitForFinished(60000));
            QVERIFY2(again.exitStatus() == QProcess::NormalExit && again.exitCode() == 0,
                     again.readAll().constData());
            return;
        }
        // What `is_ipa` in src/pronounce/ipa.rs lets through and a voice of espeak-ng writes.
        const QString letters = "aæɐɑɒʌəɚɜɝɞɘeɛiɨɪᵻyʏøœɶoɔɤuɯʉʊᵿɵäãẽĩõũ"
                                "pbtdʈɖcɟkɡqɢfvθðszʃʒɕʑʂʐçʝxɣχhɦħʕβɸɬmɱnɲŋɳɴlɫɭʎʟrɹɾɻɽʀʁjwɥʋɰʔ"
                                "ːˑʰʱʲʷˠˤⁿˡ˞ᵊᵝʼˈˌ/";
        const QString marks = QStringLiteral("\u0303\u0306\u0308\u030a\u0318\u0319\u031a\u031c"
                                             "\u031d\u031e\u031f\u0320\u0324\u0325\u0329\u032a"
                                             "\u032c\u032f\u0330\u0339\u033a\u033b\u033c\u0361");
        const auto font = Words::transcriptionFont(Design::textFont(QFont()));
        const auto missing = [&](const QString &text) {
            QTextLayout layout(text, font);
            layout.beginLayout();
            layout.createLine().setLineWidth(1000);
            layout.endLayout();
            for (const auto &run : layout.glyphRuns())
                if (run.rawFont().familyName() != "Noto Sans" || run.glyphIndexes().contains(0))
                    return true;
            return layout.glyphRuns().isEmpty();
        };
        QStringList without;
        for (const auto letter : letters)
            if (missing(letter))
                without << letter;
        for (const auto mark : marks)
            if (missing(QString("t") + mark))
                without << QString("U+%1").arg(int(mark.unicode()), 4, 16, QChar('0'));
        QVERIFY2(without.isEmpty(), qPrintable(without.join(' ')));
    }

    // ----- Pictures -----

    // Set RANSLATOR_WORDS_SCREENSHOTS to a folder to look at the row in its states, in both themes,
    // with short and with long labels.
    void pictures_of_the_row() {
        if (pictures().isEmpty())
            QSKIP("Set RANSLATOR_WORDS_SCREENSHOTS to a folder for pictures of the row.");
        const auto restore = qScopeGuard(
            [] { Design::configure({{"appearance", "light"}, {"reduce_motion", true}}); });
        for (const bool dark : {false, true})
            for (const bool russian : {false, true}) {
                Design::configure(
                    {{"appearance", dark ? "dark" : "light"}, {"reduce_motion", true}});
                std::unique_ptr<Russian> texts;
                if (russian)
                    texts = std::make_unique<Russian>();
                takePictures(QString(dark ? "dark-" : "light-") + (russian ? "ru-" : "en-"));
                if (QTest::currentTestFailed())
                    return;
            }
    }
};

// What stands in the popup and the translator around the row, so that the pictures show it in
// its place.
static QLabel *surrounding(const QString &text, int pixels) {
    auto *label = new QLabel(text);
    label->setWordWrap(true);
    label->setStyleSheet(QString("font-size: %1px").arg(pixels));
    return label;
}

void WordsTests::takePictures(const QString &prefix) {
    for (const int width : {470, 400}) {
        const auto name = prefix + (width == 470 ? "popup-" : "small-");
        microphone(synthetic(700, 0));
        recognizer();
        Popup popup(width);
        auto *rows = static_cast<QVBoxLayout *>(popup.layout());
        popup.field->hide();
        rows->insertWidget(0, surrounding("вездесущий, повсеместный", 19));
        rows->addWidget(surrounding("Auto · EN  →  Auto · Russian", 12));
        popup.resize(width, 170);
        popup.row->begin("ubiquitous", "en");
        described("juːˈbɪkwɪtəs");
        popup.show();
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        screenshot(&popup, name + "word");
        popup.row->speak(false);
        screenshot(&popup, name + "getting-the-sound");
        sounds("playing");
        screenshot(&popup, name + "playing");
        sounds("finished");
        popup.row->speak(true);
        sounds("playing");
        screenshot(&popup, name + "playing-slowly");
        sounds("finished");

        popup.part("wordSay")->click();
        QTRY_VERIFY(popup.part<QLabel>("wordAnswer")->isVisible());
        QTest::qWait(600);
        screenshot(&popup, name + "recording");
        popup.part("wordSay")->click();
        screenshot(&popup, name + "checking");
        checked("match", "ubiquitous");
        screenshot(&popup, name + "understood");
        const QJsonArray parts{
            QJsonObject{{"text", "juːˈb"}, {"ok", true}}, QJsonObject{{"text", "ɪ"}, {"ok", false}},
            QJsonObject{{"text", "kwɪt"}, {"ok", true}}, QJsonObject{{"text", "ə"}, {"ok", false}},
            QJsonObject{{"text", "s"}, {"ok", true}}};
        popup.part("wordSay")->click();
        QTRY_VERIFY(popup.part<QLabel>("wordAnswer")->isVisible());
        QTest::qWait(600);
        popup.part("wordSay")->click();
        checked("close", "you because", {{"parts", parts}});
        screenshot(&popup, name + "close");
        popup.row->stop();

        popup.row->begin("incomprehensibilities", "en");
        described("ɪnˌkɒmpɹɪˌhɛnsəˈbɪlɪtiz");
        screenshot(&popup, name + "long-word");
        popup.row->begin("szczęście", "pl");
        described("ˈʃtʃɛ̃ɲɕtɕɛ", {{"language", "pl"}});
        screenshot(&popup, name + "polish");
        popup.row->begin("вода", "uk");
        described({}, {{"language", "uk"}, {"stress_uncertain", true}});
        screenshot(&popup, name + "without-transcription");

        const QString text = "The town council, which had met every Thursday since 1952, "
                             "announced that plastic is ubiquitous in the sea, and that nobody "
                             "who lives near the harbour should be surprised by it any more.";
        popup.row->begin(text, "en");
        described({});
        popup.row->translated(
            {{"request_id", "1"}, {"text", "Пластик"}, {"source", "en"}, {"target", "ru"}});
        screenshot(&popup, name + "sentence");
        popup.part("wordChoose")->click();
        screenshot(&popup, name + "words");
        popup.choose("Thursday");
        described("ˈθɜːzdeɪ");
        translatedWord("четверг");
        screenshot(&popup, name + "chosen-word");
        popup.hide();
        popup.row->stop();
    }
    for (const int width : {360, 480, 640}) {
        sentMessages.clear();
        GlassWindow translator;
        auto *outer = new QVBoxLayout(&translator);
        outer->setContentsMargins(40, 34, 40, 36);
        outer->addWidget(surrounding("Plastic is ubiquitous in the sea.", 15));
        auto *footer = new QHBoxLayout;
        footer->setSpacing(12);
        auto *row = new Words::Row(Words::Place::Translator);
        footer->addWidget(row, 1);
        auto *translate = new GlassButton(prefix.contains("-ru-") ? "Перевести" : "Translate");
        translate->setObjectName("primary");
        translate->setMinimumWidth(116);
        translate->setFixedHeight(34);
        footer->addWidget(translate, 0, Qt::AlignVCenter);
        outer->addLayout(footer);
        // 360 leaves the row about as much room as the smallest translator does.
        translator.resize(width + 40, 150);
        translator.show();
        QVERIFY(QTest::qWaitForWindowExposed(&translator));
        const auto name = QString("%1translator-%2-").arg(prefix).arg(width);
        row->begin(sentence, "en");
        row->translated(
            {{"request_id", "1"}, {"text", "Пластик"}, {"source", "en"}, {"target", "ru"}});
        row->pick("ubiquitous", sentence);
        QTRY_COMPARE(lastOfType("pronounce_describe")["text"].toString(), QString("ubiquitous"));
        described("juːˈbɪkwɪtəs");
        screenshot(&translator, name + "word");
        translatedWord("вездесущий");
        screenshot(&translator, name + "translated");
        row->findChild<QPushButton *>("wordSay")->click();
        auto *line = row->findChild<QLabel *>("wordAnswer");
        QTRY_VERIFY(line->isVisible());
        QTest::qWait(600);
        row->findChild<QPushButton *>("wordSay")->click();
        checked("match", "ubiquitous");
        screenshot(&translator, name + "understood");
        row->stop();
    }
    {
        Settings settings;
        found({"espeak-ng"});
        QCoreApplication::processEvents();
        screenshot(&settings.page, prefix + "settings");
        settings.choose("pronunciationEngine", "server");
        QCoreApplication::processEvents();
        screenshot(&settings.page, prefix + "settings-server");
    }
}

QTEST_MAIN(WordsTests)
#include "words.moc"
