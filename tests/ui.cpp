#include "../native/ui.cpp"
#include "../native/background.hpp"
#include "../native/dictate.hpp"
#include "../native/file_chooser.hpp"
#include "../native/qr_card.hpp"
#include "../native/search_panel.hpp"
#include "../native/visual_search.hpp"
#include <QAccessible>
#include <QFileInfo>
#include <QMenu>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QTranslator>
#include <QtTest>

class ScopedUiTranslator final : public QTranslator {
  public:
    ScopedUiTranslator() { QCoreApplication::installTranslator(this); }
    ~ScopedUiTranslator() override { QCoreApplication::removeTranslator(this); }
    bool isEmpty() const override { return false; }
    QString translate(const char *context, const char *source, const char *, int) const override {
        if (qstrcmp(context, "Ranslator") != 0)
            return {};
        if (qstrcmp(source, "Open settings") == 0)
            return "TEST Open settings";
        if (qstrcmp(source, "Translation") == 0)
            return "TEST Translation";
        if (qstrcmp(source, "Save") == 0)
            return "TEST Save";
        return {};
    }
};

static QJsonObject sent;
static QList<QJsonObject> messages;
static void record(const char *text) {
    sent = QJsonDocument::fromJson(text).object();
    messages.append(sent);
}
static QPushButton *named(QWidget *root, const QString &name) {
    for (auto *button : root->findChildren<QPushButton *>())
        if (button->text() == name || button->accessibleName() == name)
            return button;
    return nullptr;
}
// Whether a language field shows its whole text; QLineEdit keeps 2 px free on each side.
static bool showsWholeText(QComboBox *box) {
    auto *edit = box->lineEdit();
    const auto margins = edit->textMargins();
    return edit->fontMetrics().horizontalAdvance(edit->text()) + 4 <=
           edit->width() - margins.left() - margins.right();
}
static QJsonObject defaults() {
    QFile file(QString(RANSLATOR_SOURCE_DIR) + "/config.example.json");
    file.open(QIODevice::ReadOnly);
    return QJsonDocument::fromJson(file.readAll()).object();
}
// A synthetic article page the size of a monitor, with browser-like chrome along the top edge
// where the snapshot toolbar floats, and a recognized word box for every drawn word.
static QImage syntheticPage(QSize size, bool dark, QJsonArray &words) {
    QImage image(size, QImage::Format_RGB32);
    image.fill(dark ? QColor("#1f2023") : QColor("#f6f4ef"));
    QPainter p(&image);
    p.setRenderHint(QPainter::TextAntialiasing);
    p.fillRect(QRect(0, 0, size.width(), 46), dark ? QColor("#2c2d31") : QColor("#e6e2d8"));
    const QColor ink = dark ? QColor("#e8e6e1") : QColor("#1d1d1f");
    const int margin = size.width() / 9, scale = size.width() >= 1280 ? 2 : 1;
    int y = 0, line = 0;
    const auto write = [&](const QString &text, int pixels, bool bold, int baseline) {
        QFont font("DejaVu Sans");
        font.setPixelSize(pixels * (scale + 2) / 3);
        font.setBold(bold);
        p.setFont(font);
        p.setPen(ink);
        const QFontMetrics metrics(font);
        int x = margin;
        ++line;
        for (const auto &word : text.split(' ', Qt::SkipEmptyParts)) {
            const int advance = metrics.horizontalAdvance(word);
            if (x + advance > size.width() - margin) {
                x = margin;
                baseline += metrics.lineSpacing();
                ++line;
            }
            p.drawText(QPoint(x, baseline), word);
            words.append(QJsonObject{{"x", x},
                                     {"y", baseline - metrics.ascent()},
                                     {"width", advance},
                                     {"height", metrics.height()},
                                     {"line", QString::number(line)},
                                     {"text", word}});
            x += advance + metrics.horizontalAdvance(' ');
        }
        return baseline + metrics.lineSpacing();
    };
    write("Home News Science Culture Travel Weather", 15, false, 29);
    y = write("Northern lights were seen unusually far south", 38, true, 130);
    y = write("Observers across the region reported green and violet arcs after a strong solar "
              "storm reached Earth late on Tuesday evening.",
              20, false, y + 24);
    y = write("Forecasters expect more displays tonight if skies stay clear. The best views are "
              "away from city lights, looking north after midnight.",
              20, false, y + 18);
    write("Photographs shared by readers show the glow reflected in lakes and over snowy "
          "fields, with colors stronger on camera than to the naked eye.",
          20, false, y + 18);
    return image;
}
// The Search area results panel's web view without a web engine: it records what the panel
// asks of it, and tests play the page's part (loads, cookies, the probe's answers).
struct FakeSearchView final : SearchPanel::View {
    struct Registry {
        FakeSearchView *last = nullptr;
        QList<FakeSearchView *> live;
        int created = 0, destroyed = 0;
    };
    Registry *registry;
    QWidget *page;
    QList<QUrl> loads;
    QList<SearchPanel::Request> posts;
    QStringList scripts, socs;
    QUrl current;
    // The session history: every page that arrived, and the current one.
    QList<QUrl> entries;
    int index = -1;
    QList<int> visits;
    int reloads = 0, historyCleared = 0, stops = 0;
    // The probe's findings for the current page; the fill script reports "filled".
    QJsonObject probe;
    FakeSearchView(QWidget *parent, Registry *owner) : registry(owner), page(new QWidget(parent)) {
        page->setObjectName("fakeSearchPage");
        registry->last = this;
        registry->live << this;
        ++registry->created;
    }
    ~FakeSearchView() override {
        ++registry->destroyed;
        registry->live.removeAll(this);
        if (registry->last == this)
            registry->last = nullptr;
        delete page;
    }
    QWidget *widget() override { return page; }
    void load(const QUrl &url) override {
        loads << url;
        current = url;
        if (loadStarted)
            loadStarted();
    }
    void post(const SearchPanel::Request &request) override {
        posts << request;
        current = request.url;
        if (loadStarted)
            loadStarted();
    }
    void stop() override { ++stops; }
    // No page arrived: a network error.
    void fail() {
        if (loadFinished)
            loadFinished(false);
    }
    void run(const QString &script, std::function<void(const QVariant &)> done) override {
        scripts << script;
        const auto answer = script.contains("DataTransfer")
                                ? QVariant("filled")
                                : QVariant(QString::fromUtf8(QJsonDocument(probe).toJson()));
        if (done)
            done(answer);
    }
    QUrl url() const override { return current; }
    QList<QUrl> historyUrls() const override { return entries; }
    int historyIndex() const override { return index; }
    // Goes to an entry, as Back and Forward do: the page is there again at once.
    void goTo(int at) override {
        visits << at;
        index = at;
        current = entries.value(at);
        if (urlChanged)
            urlChanged(current);
        if (loadFinished)
            loadFinished(true);
    }
    void reload() override { ++reloads; }
    void clearHistory() override {
        ++historyCleared;
        if (index >= 0)
            entries = {entries[index]};
        index = entries.isEmpty() ? -1 : 0;
    }
    QStringList cookieDomains(const QString &name) const override {
        return name == "SOCS" ? socs : QStringList();
    }
    // The page arrives at `url` and finishes loading.
    // A page arrives; `status` 500 and above arrives as a server error page, as in the real view.
    void arrive(const QUrl &url, const QJsonObject &found = {}, int status = 200) {
        current = url;
        probe = found;
        // A new entry after the current one; the entries after it go, as in a browser.
        entries = entries.mid(0, index + 1);
        entries << url;
        index = int(entries.size()) - 1;
        if (urlChanged)
            urlChanged(url);
        if (status >= 500 && serverError)
            serverError(status);
        if (loadFinished)
            loadFinished(true);
    }
};
// Replaces the panel's web view with fakes while it lives; null `available` builds a
// Ranslator without Qt WebEngine. Stages time out after `timeout` ms.
struct FakeSearchViews {
    FakeSearchView::Registry registry;
    std::function<SearchPanel::View *(QWidget *)> previousView;
    std::function<void()> previousClear;
    int previousTimeout;
    int cleared = 0;
    explicit FakeSearchViews(bool available = true, int timeout = 60000)
        : previousView(SearchPanel::createView), previousClear(SearchPanel::clearData),
          previousTimeout(SearchPanel::stageTimeout) {
        SearchPanel::createView = nullptr;
        if (available)
            SearchPanel::createView = [this](QWidget *parent) -> SearchPanel::View * {
                return new FakeSearchView(parent, &registry);
            };
        SearchPanel::clearData = [this] { ++cleared; };
        SearchPanel::stageTimeout = timeout;
    }
    ~FakeSearchViews() {
        if (auto *overlay = VisualSearch::overlay())
            overlay->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        SearchPanel::createView = previousView;
        SearchPanel::clearData = previousClear;
        SearchPanel::stageTimeout = previousTimeout;
    }
    FakeSearchView *view() const { return registry.last; }
};
static QImage flagImage() {
    QImage image(300, 200, QImage::Format_RGB32);
    image.fill(Qt::white);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(188, 0, 45));
    p.drawEllipse(QPointF(150, 100), 60, 60);
    return image;
}
// The first child of `parent` of a widget class without Q_OBJECT (findChild needs one).
template <class T> static T *childOf(QWidget *parent) {
    for (auto *child : parent->findChildren<QWidget *>())
        if (auto *found = dynamic_cast<T *>(child))
            return found;
    return nullptr;
}
class UiTests : public QObject {
    Q_OBJECT
  public:
    // Runs before QTEST_MAIN creates the QApplication, as ranslator_ui_run() does.
    static void initMain() { Placement::prepareApplication(); }

  private slots:
    void initTestCase() {
        callback = record;
        Design::initialize();
        Design::configure(defaults());
        // Every test sees a build without the results panel unless it installs fake views,
        // whether or not this build has Qt WebEngine.
        SearchPanel::createView = nullptr;
    }
    void partial_ui_catalog_changes_labels_but_not_content_or_protocol() {
        {
            ScopedUiTranslator translator;
            const auto config = defaults();
            Window window(config, true);
            QCOMPARE(window.windowTitle(), "Ranslator");
            auto *open = named(&window, "TEST Open settings");
            QVERIFY(open);
            auto *source = window.findChild<QPlainTextEdit *>("sourceText");
            QVERIFY(source);
            source->setPlainText("Synthetic user text: Save");
            QCOMPARE(source->toPlainText(), "Synthetic user text: Save");
            open->click();
            auto *dialog = window.findChild<QDialog *>();
            QVERIFY(dialog);
            QVERIFY(named(dialog, "TEST Translation"));
            QVERIFY(named(dialog, "Languages")); // Missing catalog entry falls back to English.
            auto *provider = dialog->findChild<QComboBox *>("providerSelect");
            QVERIFY(provider);
            QCOMPARE(provider->currentData().toString(), config["provider"].toString());
            QVERIFY(provider->findData("compatible") >= 0);
            auto *presses = dialog->findChild<QSpinBox *>("shortcutTaps_once");
            QVERIFY(presses);
            presses->setValue(1);
            QCOMPARE(presses->suffix(), " press");
            presses->setValue(2);
            QCOMPARE(presses->suffix(), " presses");
            auto *save = named(dialog, "TEST Save");
            QVERIFY(save);
            save->click();
            QCOMPARE(sent["type"].toString(), "save_config");
            const auto saved = sent["config"].toObject();
            QCOMPARE(saved["provider"], config["provider"]);
            QCOMPARE(saved["preferred_language"], config["preferred_language"]);
            QCOMPARE(saved["once"].toObject()["sequence"], config["once"].toObject()["sequence"]);
        }
        QCOMPARE(UiText::tr("Save"), "Save"); // RAII also removes the translator after failures.
    }
    void settings_save_stays_open_and_fields_do_not_overlap() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        QVERIFY(dialog);
        named(dialog, "Translation")->click();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        provider->setCurrentIndex(provider->findData("ollama"));
        QTest::qWait(40);
        auto *timeout = dialog->findChild<QSpinBox *>("requestTimeout");
        QVERIFY(timeout->height() >= 36);
        QVERIFY(timeout->findChild<QLineEdit *>()->textMargins().left() >= 12);
        auto *caption = timeout->parentWidget()->findChild<QLabel *>();
        QVERIFY(caption);
        QVERIFY(caption->geometry().bottom() < timeout->geometry().top());
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), "save_config");
        window.receive({{"type", "config_saved"}, {"config", sent["config"]}});
        QVERIFY(dialog->isVisible());
        named(dialog, "Close")->click();
    }
    void shortcut_recorder_waits_for_release_and_keeps_modifier_only_gestures() {
        QList<bool> recording;
        ShortcutRecorder field("Ctrl+Alt+R", [&](bool active) { recording << active; });
        field.show();
        field.click();
        QVERIFY(field.isRecording());
        QVERIFY(field.text().contains("Listening"));
        QCOMPARE(field.sequence(), QString("Ctrl+Alt+R"));
        QTest::keyPress(&field, Qt::Key_Control);
        QTest::keyPress(&field, Qt::Key_Shift);
        // Modifiers are already held; QTest's modifier argument would synthesize
        // additional modifier releases together with the ordinary key release.
        QTest::keyPress(&field, Qt::Key_K);
        QTest::keyRelease(&field, Qt::Key_K);
        QVERIFY(field.isRecording());
        QTest::keyRelease(&field, Qt::Key_Shift);
        QVERIFY(field.isRecording());
        QTest::keyRelease(&field, Qt::Key_Control);
        QVERIFY(!field.isRecording());
        QCOMPARE(field.sequence(), QString("Ctrl+Shift+K"));
        QCOMPARE(recording, QList<bool>({true, false}));
        field.click();
        QTest::keyPress(&field, Qt::Key_Shift);
        QKeyEvent repeated(QEvent::KeyRelease, Qt::Key_Shift, Qt::ShiftModifier, {}, true);
        QCoreApplication::sendEvent(&field, &repeated);
        QVERIFY(field.isRecording());
        QTest::keyRelease(&field, Qt::Key_Shift);
        QCOMPARE(field.sequence(), QString("Shift"));
    }
    void shortcut_recorder_cancels_without_saving_and_intercepts_local_shortcuts() {
        QDialog dialog;
        auto *layout = new QVBoxLayout(&dialog);
        auto *field = new ShortcutRecorder("Ctrl+Alt+R", {});
        auto *other = new QLineEdit;
        layout->addWidget(field);
        layout->addWidget(other);
        auto *translate = new QShortcut(QKeySequence("Ctrl+Return"), &dialog);
        QSignalSpy triggered(translate, &QShortcut::activated);
        dialog.show();
        QApplication::setActiveWindow(&dialog);
        field->click();
        QTest::keyClick(field, Qt::Key_Escape);
        QVERIFY(dialog.isVisible());
        QVERIFY(!field->isRecording());
        QCOMPARE(field->sequence(), QString("Ctrl+Alt+R"));
        field->click();
        QTest::keyClick(field, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(triggered.count(), 0);
        QCOMPARE(field->sequence(), QString("Ctrl+Return"));
        field->click();
        QTest::keyPress(field, Qt::Key_Shift);
        other->setFocus();
        QTRY_VERIFY(!field->isRecording());
        QCOMPARE(field->sequence(), QString("Ctrl+Return"));
        field->click();
        QTest::keyClick(field, Qt::Key_Tab, Qt::ControlModifier);
        QCOMPARE(field->sequence(), QString("Ctrl+Tab"));
        field->click();
        dialog.hide();
        QVERIFY(!field->isRecording());
        QVERIFY(!ShortcutRecorder::active());
    }
    void shortcut_recorder_normalizes_backtab_and_its_release() {
        ShortcutRecorder field("Ctrl+Alt+R", {});
        field.show();
        field.begin();
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Backtab, Qt::ShiftModifier);
        QCoreApplication::sendEvent(&field, &press);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_Tab, Qt::NoModifier);
        QCoreApplication::sendEvent(&field, &release);
        QVERIFY(!field.isRecording());
        QCOMPARE(field.sequence(), QString("Shift+Tab"));
        // Qt takes Shift for held until another key event, and a recorder waits for its release.
        QTest::keyRelease(&field, Qt::Key_Shift);
    }
    void shortcut_recorder_keeps_registered_chord_active_until_physical_modifiers_release() {
        if (QGuiApplication::platformName() != "xcb" ||
            qEnvironmentVariable("RANSLATOR_TEST_X11") != "1")
            QSKIP("Requires real key input on the isolated Xvfb regression display.");
        ShortcutRecorder field("Ctrl+Alt+R", {});
        field.show();
        field.activateWindow();
        field.setFocus();
        QVERIFY(QTest::qWaitForWindowExposed(&field));
        field.begin();
        QCOMPARE(QProcess::execute("xdotool", {"keydown", "ctrl+alt"}), 0);
        QTest::qWait(20);
        field.acceptRegisteredShortcut("Ctrl+Alt+O");
        QVERIFY(field.isRecording());
        QTest::qWait(310); // Exceeds the post-recording guard used by the controller.
        QVERIFY(field.isRecording());
        QCOMPARE(field.sequence(), QString("Ctrl+Alt+R"));
        QCOMPARE(QProcess::execute("xdotool", {"keyup", "alt+ctrl"}), 0);
        QTRY_VERIFY(!field.isRecording());
        QCOMPARE(field.sequence(), QString("Ctrl+Alt+O"));
        field.begin();
        QCOMPARE(QProcess::execute("xdotool", {"keydown", "ctrl"}), 0);
        field.acceptRegisteredShortcut("Ctrl+O");
        field.cancel();
        QCOMPARE(QProcess::execute("xdotool", {"keyup", "ctrl"}), 0);
        QTest::qWait(40);
        QCOMPARE(field.sequence(), QString("Ctrl+Alt+O"));
        QVERIFY(!field.isRecording());
    }
    void shortcut_recorder_rejects_multiple_keys_and_accepts_known_desktop_activation() {
        ShortcutRecorder field("Ctrl+Alt+R", {});
        field.show();
        field.click();
        QTest::keyPress(&field, Qt::Key_A);
        QTest::keyPress(&field, Qt::Key_B);
        QTest::keyRelease(&field, Qt::Key_A);
        QTest::keyRelease(&field, Qt::Key_B);
        QVERIFY(field.isRecording());
        QCOMPARE(field.sequence(), QString("Ctrl+Alt+R"));
        field.interceptedShortcut();
        QVERIFY(field.isRecording());
        QCOMPARE(field.sequence(), QString("Ctrl+Alt+R"));
        field.acceptRegisteredShortcut("Alt+F10");
        QTRY_COMPARE(field.sequence(), QString("Alt+F10"));
        QTRY_VERIFY(!field.isRecording());
    }
    void shortcut_recorder_captures_native_grab_and_cancels_on_real_focus_loss() {
        if (QGuiApplication::platformName() != "xcb" ||
            qEnvironmentVariable("RANSLATOR_TEST_X11") != "1")
            QSKIP("Requires real key input on the isolated Xvfb regression display.");
        auto click = [](QWidget *widget) {
            QVERIFY(widget);
            const auto point = widget->mapToGlobal(widget->rect().center());
            QCOMPARE(QProcess::execute("xdotool", {"mousemove", QString::number(point.x()),
                                                   QString::number(point.y()), "click", "1"}),
                     0);
            QTest::qWait(60);
        };
        Window window(defaults(), false); // Real native grabs on the private display/bus.
        window.show();
        window.activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        click(named(&window, "Open settings"));
        auto *dialog = window.findChild<QDialog *>();
        QVERIFY(dialog);
        click(named(dialog, "Shortcuts"));
        auto *field =
            dynamic_cast<ShortcutRecorder *>(dialog->findChild<QPushButton *>("shortcut_once"));
        QVERIFY(field);
        for (auto *parent = field->parentWidget(); parent; parent = parent->parentWidget())
            if (auto *scroll = qobject_cast<QScrollArea *>(parent)) {
                scroll->ensureWidgetVisible(field);
                QCoreApplication::processEvents();
                break;
            }
        click(field);
        QVERIFY(field->isRecording());
        QCOMPARE(QProcess::execute("xdotool", {"key", "ctrl+alt+k"}), 0);
        QTRY_VERIFY(!field->isRecording());
        QCOMPARE(field->sequence(), QString("Ctrl+Alt+K"));
        QTest::qWait(270);
        QCOMPARE(QProcess::execute("xdotool", {"key", "ctrl+alt+o"}), 0);
        QTRY_COMPARE(sent["type"].toString(), QString("shortcut"));
        QCOMPARE(sent["action"].toString(), QString("snapshot"));

        click(field);
        QVERIFY(field->isRecording());
        const auto start = messages.size();
        QCOMPARE(QProcess::execute("xdotool", {"keydown", "ctrl", "alt", "o"}), 0);
        QTest::qWait(310);
        const bool retained = field->isRecording();
        // Always release the synthetic keys before any assertion can return early.
        QCOMPARE(QProcess::execute("xdotool", {"keyup", "o", "alt", "ctrl"}), 0);
        QVERIFY(retained);
        QTRY_VERIFY(!field->isRecording());
        QCOMPARE(field->sequence(), QString("Ctrl+Alt+O"));
        for (const auto &message : messages.mid(start)) {
            QVERIFY(message["type"] != "shortcut");
            QVERIFY(message["type"] != "action");
            QVERIFY(message["type"] != "snapshot_start");
        }

        click(field);
        QVERIFY(field->isRecording());
        click(dialog->findChild<QSpinBox *>("shortcutTaps_once"));
        QVERIFY(!field->isRecording());
        QCOMPARE(field->sequence(), QString("Ctrl+Alt+O"));
        click(field);
        QVERIFY(field->isRecording());
        QWidget otherWindow;
        otherWindow.show();
        QVERIFY(QTest::qWaitForWindowExposed(&otherWindow));
        QCOMPARE(
            QProcess::execute("xdotool", {"windowfocus", QString::number(otherWindow.winId())}), 0);
        QTRY_VERIFY(!field->isRecording());
        QCOMPARE(field->sequence(), QString("Ctrl+Alt+O"));
    }
    void settings_save_recorded_binding_and_press_count_without_triggering_capture() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Shortcuts")->click();
        auto *field =
            dynamic_cast<ShortcutRecorder *>(dialog->findChild<QPushButton *>("shortcut_once"));
        QVERIFY(field);
        field->click();
        QCOMPARE(sent["type"].toString(), QString("shortcut_recording"));
        QVERIFY(sent["active"].toBool());
        window.launch({{"_action", "snapshot"}});
        QCOMPARE(sent["type"].toString(), QString("shortcut_recording"));
        QTest::keyClick(field, Qt::Key_Shift);
        QVERIFY(!sent["active"].toBool());
        dialog->findChild<QSpinBox *>("shortcutTaps_once")->setValue(3);
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        const auto binding = sent["config"].toObject()["once"].toObject();
        QCOMPARE(binding["sequence"].toString(), QString("Shift"));
        QCOMPARE(binding["taps"].toInt(), 3);
    }
    void desktop_command_actions_leave_the_full_translator_hidden() {
        Window window(defaults(), true);
        for (const auto &id : {"once", "continuous", "snapshot"}) {
            window.launch({{"_action", id}});
            QCOMPARE(sent["type"].toString(), "action");
            QCOMPARE(sent["action"].toString(), QString(id));
            QVERIFY(!window.isVisible());
        }
    }
    void quick_result_survives_delayed_monitor_placement() {
        QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [] {});
        popup.begin(defaults(), {}, nullptr, false);
        QVERIFY(!popup.isVisible());
        popup.display({{"text", "翻訳"}, {"source", "en"}, {"target", "ja"}});
        popup.showPrepared(QGuiApplication::primaryScreen(), QPoint(80, 80));
        QVERIFY(popup.isVisible());
        auto *text = popup.findChild<QPlainTextEdit *>();
        QCOMPARE(text->toPlainText(), QString("翻訳"));
        // Japanese text uses Japanese Han forms: Hiragino on macOS, the bundled Noto elsewhere.
        QVERIFY(text->font().families().contains(Design::macStyle ? "Hiragino Sans"
                                                                  : "Noto Sans CJK JP"));
    }
    void theme_changes_keep_child_backgrounds_transparent() {
        GlassWindow window;
        window.resize(360, 260);
        auto *container = new QWidget(&window);
        container->setGeometry(60, 90, 160, 70);
        // Native styles can request a palette background. Our material must override it.
        container->setAutoFillBackground(true);
        auto *caption = new QLabel("Transparent caption", container);
        caption->setGeometry(8, 8, 145, 28);
        window.show();
        for (const auto &appearance : {"light", "dark", "light", "dark"}) {
            auto config = defaults();
            config["appearance"] = appearance;
            Design::configure(config);
            Design::configure(config); // Save after live appearance preview.
            window.setProperty("desktopBlur", true);
            QCoreApplication::processEvents();
            container->hide();
            const auto background = window.grab().toImage();
            container->show();
            const auto foreground = window.grab().toImage();
            const QPoint sample = container->geometry().bottomRight() - QPoint(8, 8);
            QCOMPARE(foreground.pixelColor(sample), background.pixelColor(sample));
            QVERIFY(foreground.pixelColor(sample).alpha() < 255);
        }
        Design::configure(defaults());
    }
    void glass_is_opaque_without_blur_or_when_transparency_is_reduced() {
        const auto restore = qScopeGuard([] { Design::configure(defaults()); });
        auto config = defaults();
        config["appearance"] = "light";
        config["reduce_transparency"] = false;
        config["reduce_motion"] = true;
        Design::configure(config);
        GlassWindow window;
        window.resize(360, 260);
        window.show();
        QCoreApplication::processEvents();
        const auto alpha = [&] {
            const auto image = window.grab().toImage();
            return image.pixelColor(QPoint(180, 130) * image.devicePixelRatio()).alpha();
        };
        window.setProperty("desktopBlur", false);
        QCOMPARE(alpha(), 255);
        window.setProperty("desktopBlur", true);
        QVERIFY(alpha() < 255);
        config["reduce_transparency"] = true;
        Design::configure(config);
        window.setProperty("desktopBlur", true);
        QCOMPARE(alpha(), 255);
    }
    void design_preview_draws_the_complete_window_during_an_active_fade() {
        GlassWindow window;
        window.resize(300, 160);
        auto *caption = new QLabel("Synthetic preview", &window);
        caption->setGeometry(40, 60, 220, 40);
        window.show();
        const auto expected = Design::preview(&window);
        for (auto *widget : {static_cast<QWidget *>(&window), static_cast<QWidget *>(caption)}) {
            auto *effect = new QGraphicsOpacityEffect(widget);
            effect->setObjectName("ranslatorFade");
            effect->setOpacity(0);
            widget->setGraphicsEffect(effect);
        }
        QCOMPARE(Design::preview(&window), expected);
        QVERIFY(!window.graphicsEffect());
        QVERIFY(!caption->graphicsEffect());
    }
    void segmented_control_follows_the_active_button_and_respects_reduced_motion() {
        const auto restore = qScopeGuard([] { Design::configure(defaults()); });
        auto config = defaults();
        config["appearance"] = "light";
        config["reduce_motion"] = true;
        Design::configure(config);
        GlassSurface bar;
        bar.setProperty("radius", 25);
        auto *layout = new QHBoxLayout(&bar);
        GlassButton first, second;
        for (auto *button : {&first, &second}) {
            button->setCheckable(true);
            button->setProperty("quiet", true);
            layout->addWidget(button);
        }
        bar.setSegments({&first, &second});
        first.setChecked(true);
        bar.resize(320, 64);
        bar.show();
        QCoreApplication::processEvents();
        const auto highlighted = [&](GlassButton &button) {
            const auto image = bar.grab().toImage();
            return image.pixelColor(button.geometry().center() * image.devicePixelRatio()).alpha();
        };
        QCOMPARE(highlighted(first), 255);
        QVERIFY(highlighted(second) < 255);
        config["reduce_motion"] = false;
        Design::configure(config);
        first.setChecked(false);
        second.setChecked(true);
        QTest::qWait(40);
        config["reduce_motion"] = true;
        Design::configure(config);
        QTest::qWait(30);
        QCOMPARE(highlighted(second), 255);
        QVERIFY(highlighted(first) < 255);
        bar.hide();
        first.setChecked(true);
        second.setChecked(false);
        bar.resize(480, 64);
        bar.show();
        QCoreApplication::processEvents();
        QCOMPARE(highlighted(first), 255);
        QVERIFY(highlighted(second) < 255);
    }
    void a_button_hidden_under_the_pointer_does_not_come_back_hovered() {
        const auto restore = qScopeGuard([] { Design::configure(defaults()); });
        auto config = defaults();
        config["appearance"] = "light";
        config["reduce_motion"] = true;
        Design::configure(config);
        GlassButton button(QStringLiteral("Snapshot"));
        button.setProperty("quiet", true);     // As in the action bar: a fill only when hovered.
        button.setGeometry(400, 400, 160, 40); // Away from the pointer.
        button.show();
        QCoreApplication::processEvents();
        const auto resting = button.grab().toImage();
        QEnterEvent enter(QPointF(10, 10), QPointF(10, 10), QPointF(10, 10));
        QCoreApplication::sendEvent(&button, &enter);
        QVERIFY(button.grab().toImage() != resting);
        // Hidden, as a capture mode hides the translator, with no leave event on the way.
        button.hide();
        button.show();
        QCoreApplication::processEvents();
        QCOMPARE(button.grab().toImage(), resting);
        // Entered when its window came back under the pointer, the button may get no leave
        // event either: the pointer moving elsewhere, over another widget, ends the hover.
        QWidget elsewhere;
        elsewhere.setGeometry(0, 0, 100, 100);
        elsewhere.show();
        QCoreApplication::sendEvent(&button, &enter);
        QVERIFY(button.grab().toImage() != resting);
        const QPoint inside = button.mapToGlobal(QPoint(20, 20));
        QMouseEvent within(QEvent::MouseMove, QPointF(20, 20), inside, Qt::NoButton, Qt::NoButton,
                           Qt::NoModifier);
        QCoreApplication::sendEvent(&button, &within);
        QVERIFY(button.grab().toImage() != resting);
        const QPoint away = elsewhere.mapToGlobal(QPoint(50, 50));
        QMouseEvent moved(QEvent::MouseMove, QPointF(50, 50), away, Qt::NoButton, Qt::NoButton,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(&elsewhere, &moved);
        QCOMPARE(button.grab().toImage(), resting);
    }
#ifndef Q_OS_MACOS
    void a_desktop_accent_change_updates_existing_controls_without_a_theme_switch() {
        const auto original = qApp->palette();
        const auto restore = qScopeGuard([original] {
            qApp->setPalette(original);
            Design::configure(defaults());
        });
        auto config = defaults();
        config["appearance"] = "light";
        Design::configure(config);
        for (const auto &color : {QColor("#ffed33"), QColor("#153060")}) {
            auto palette = original;
            palette.setColor(QPalette::Highlight, color);
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
            palette.setColor(QPalette::Accent, color);
#endif
            qApp->setPalette(palette);
            QTRY_COMPARE(Design::theme().accent, color);
            QVERIFY(qApp->styleSheet().contains("selection-background-color: " + color.name()));
            QCOMPARE(Design::theme().onAccent(),
                     color.lightness() > 128 ? QColor(Qt::black) : QColor(Qt::white));
            QVERIFY(!Design::theme().dark);
        }
    }
#endif
    void desktop_palette_updates_keep_reopened_translator_transparent() {
        auto config = defaults();
        config["appearance"] = "dark";
        Design::configure(config);
        Window window(config, true);
        window.show();
        QTest::qWait(180);
        const auto originalPalette = qApp->palette();
        auto changedPalette = originalPalette;
        for (const auto role : {QPalette::Window, QPalette::Base, QPalette::Button})
            changedPalette.setColor(role, QColor("#181d25"));
        qApp->setPalette(changedPalette); // A desktop theme can update this after startup.
        for (int reopen = 0; reopen < 3; ++reopen) {
            window.hide();
            window.show();
            QCoreApplication::processEvents();
            window.setProperty("desktopBlur", true);
            QList<QWidget *> children;
            children.append(window.findChild<QLabel *>("brand"));
            children.append(window.findChild<QLabel *>("status"));
            for (auto *widget : window.findChildren<QWidget *>())
                if (dynamic_cast<GlassSurface *>(widget))
                    children.append(widget);
            for (auto *child : children) {
                QVERIFY(child);
                if (!child->isVisible())
                    continue;
                const QPoint sample = child->mapTo(&window, QPoint(0, child->height() - 1));
                const auto visible = window.grab().toImage();
                child->hide();
                const auto hidden = window.grab().toImage();
                child->show();
                QCOMPARE(visible.pixelColor(sample), hidden.pixelColor(sample));
            }
        }
        qApp->setPalette(originalPalette);
        Design::configure(defaults());
    }
    void glass_partial_repaint_does_not_accumulate_opacity() {
        auto config = defaults();
        config["appearance"] = "dark";
        Design::configure(config);
        GlassWindow window;
        window.resize(360, 260);
        window.ensurePolished();
        window.setProperty("desktopBlur", true);
        QImage retained(window.size(), QImage::Format_ARGB32_Premultiplied);
        retained.fill(Qt::transparent);
        auto paint = [&](const QRegion &damage) {
            QPainter painter(&retained);
            painter.setClipRegion(damage);
            window.render(&painter, damage.boundingRect().topLeft(), damage, QWidget::DrawChildren);
        };
        paint(window.rect());
        const auto firstFrame = retained.copy();
        const QRect damage(70, 80, 160, 90);
        paint(damage);
        const auto firstPartialFrame = retained.copy();
        for (int update = 0; update < 5; ++update)
            paint(damage);
        firstFrame.save(QString(RANSLATOR_SOURCE_DIR) + "/build/retained-theme-first.png");
        retained.save(QString(RANSLATOR_SOURCE_DIR) + "/build/retained-theme-repaint.png");
        QCOMPARE(retained.pixelColor(damage.center()), firstFrame.pixelColor(damage.center()));
        QCOMPARE(retained, firstPartialFrame);
        for (int y = 0; y < retained.height(); ++y) {
            for (int x = 0; x < retained.width(); ++x) {
                const auto actual = retained.pixelColor(x, y),
                           expected = firstFrame.pixelColor(x, y);
                if (!damage.contains(x, y)) {
                    QCOMPARE(actual, expected);
                } else {
                    // A clipped gradient can round its color channels slightly differently.
                    QVERIFY(qAbs(actual.red() - expected.red()) <= 2);
                    QVERIFY(qAbs(actual.green() - expected.green()) <= 2);
                    QVERIFY(qAbs(actual.blue() - expected.blue()) <= 2);
                    QVERIFY(qAbs(actual.alpha() - expected.alpha()) <= 1);
                }
            }
        }
        Design::configure(defaults());
    }
    void dropdown_container_has_no_opaque_rectangular_corners() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        for (const auto &appearance : {"dark", "light", "dark"}) {
            auto config = defaults();
            config["appearance"] = appearance;
            Design::configure(config);
            provider->setCurrentIndex(provider->findData("auto"));
            provider->showPopup();
            QCoreApplication::processEvents();
            auto *popup = provider->view()->window();
            const auto rendered = popup->grab().toImage();
            rendered.save(QString(RANSLATOR_SOURCE_DIR) + "/build/dropdown-" + appearance + ".png");
            QVERIFY(popup->testAttribute(Qt::WA_TranslucentBackground));
            QCOMPARE(rendered.pixelColor(0, 0).alpha(), 0);
            QCOMPARE(rendered.pixelColor(rendered.width() - 1, rendered.height() - 1).alpha(), 0);
            QTest::keyClick(provider->view(), Qt::Key_Down);
            QTest::keyClick(provider->view(), Qt::Key_Return);
            QCOMPARE(provider->currentData().toString(), QString("ollama"));
        }
        dialog->close();
        Design::configure(defaults());
    }
    void dark_material_stays_dark_over_a_white_background() {
        const auto restore = qScopeGuard([] { Design::configure(defaults()); });
        GlassWindow window;
        window.resize(360, 260);
        window.show();
        auto config = defaults();
        config["appearance"] = "dark";
        Design::configure(config);
        window.setProperty("desktopBlur", true);
        const auto material = window.grab().toImage();
        const QPoint center(material.width() / 2, material.height() / 2);
        QVERIFY(material.pixelColor(center).alpha() < 255);
        QImage composite(material.size(), QImage::Format_ARGB32_Premultiplied);
        composite.fill(Qt::white);
        QPainter painter(&composite);
        painter.drawImage(0, 0, material);
        painter.end();
        QVERIFY(composite.pixelColor(center).lightness() < 100);
        Design::configure(defaults());
    }
    void discovered_runtime_populates_editable_command_and_requests_models() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        provider->setCurrentIndex(provider->findData("cli"));
        window.receive({{"type", "runtimes"},
                        {"runtimes", QJsonArray{QJsonObject{
                                         {"id", "opencode"},
                                         {"name", "OpenCode"},
                                         {"installed", true},
                                         {"path", "/usr/bin/opencode"},
                                         {"args", QJsonArray{"run", "--format", "json"}}}}}});
        auto *runtime = dialog->findChild<QComboBox *>("runtimeSelect");
        runtime->setCurrentIndex(1);
        QMetaObject::invokeMethod(runtime, "activated", Q_ARG(int, 1));
        QCOMPARE(sent["type"].toString(), "list_models");
        QCOMPARE(sent["config"].toObject()["cli_program"].toString(), "/usr/bin/opencode");
        named(dialog, "Save")->click();
        const auto config = sent["config"].toObject();
        QCOMPARE(config["cli_runtime"].toString(), "opencode");
        QCOMPARE(config["cli_args"].toArray(), QJsonArray({"run", "--format", "json"}));
        QVERIFY(config["cli_free_only"].toBool());
        dialog->close();
    }
    void switching_opencode_to_ollama_ignores_stale_results_and_saves_the_selected_model() {
        auto config = defaults();
        config["provider"] = "cli";
        config["cli_runtime"] = "opencode";
        config["cli_program"] = "/custom/opencode";
        config["cli_args"] = QJsonArray{"run", "--custom"};
        config["model"] = "opencode/demo-free";
        config["endpoint"] = "https://previous.example/v1";
        config["timeout_seconds"] = 37;
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        const QJsonValue oldId = sent["id"];
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        auto *model = dialog->findChild<QComboBox *>("providerModel");
        auto *endpoint = dialog->findChild<QLineEdit *>("providerEndpoint");
        provider->setCurrentIndex(provider->findData("ollama"));
        QCOMPARE(sent["type"].toString(), "list_models");
        const QJsonValue ollamaId = sent["id"];
        QVERIFY(ollamaId != oldId);
        QVERIFY(endpoint->text().isEmpty());
        QVERIFY(model->currentText().isEmpty());
        QCOMPARE(sent["config"].toObject()["provider"].toString(), "ollama");
        // CLI discovery must not invalidate the current Ollama lookup.
        window.receive({{"type", "runtimes"}, {"runtimes", QJsonArray{}}});
        window.receive(
            {{"type", "models"}, {"id", oldId}, {"models", QJsonArray{"opencode/wrong-free"}}});
        QCOMPARE(model->count(), 0);
        window.receive({{"type", "models"},
                        {"id", ollamaId},
                        {"models", QJsonArray{"qwen2.5:3b", "llama3.2:3b"}}});
        QCOMPARE(model->currentText(), "qwen2.5:3b");
        named(dialog, "Save")->click();
        const auto saved = sent["config"].toObject();
        QCOMPARE(saved["provider"].toString(), "ollama");
        QCOMPARE(saved["model"].toString(), "qwen2.5:3b");
        QVERIFY(saved["endpoint"].toString().isEmpty());
        window.receive({{"type", "config_saved"}, {"config", saved}});
        dialog->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        // Restore even after saving and reopening, including manually customized command args.
        named(&window, "Open settings")->click();
        dialog = window.findChild<QDialog *>();
        provider = dialog->findChild<QComboBox *>("providerSelect");
        provider->setCurrentIndex(provider->findData("cli"));
        QCOMPARE(dialog->findChild<QComboBox *>("providerModel")->currentText(),
                 "opencode/demo-free");
        QCOMPARE(dialog->findChild<QLineEdit *>("runtimeExecutable")->text(), "/custom/opencode");
        QCOMPARE(dialog->findChild<QSpinBox *>("requestTimeout")->value(), 37);
        named(dialog, "Save")->click();
        QCOMPARE(sent["config"].toObject()["cli_args"].toArray(), QJsonArray({"run", "--custom"}));
        dialog->close();
    }
    void local_model_keep_alive_is_offered_for_ollama_and_automatic() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        auto *keepAlive = dialog->findChild<QComboBox *>("ollamaKeepAlive");
        auto shown = [dialog](QWidget *field) { return field->isVisibleTo(dialog); };
        QVERIFY(keepAlive);
        QCOMPARE(provider->currentData().toString(), QString("auto"));
        QVERIFY(shown(keepAlive));
        QCOMPARE(keepAlive->currentData().toString(), QString("30m"));
        QCOMPARE(keepAlive->count(), 4);
        provider->setCurrentIndex(provider->findData("google"));
        QVERIFY(!shown(keepAlive));
        provider->setCurrentIndex(provider->findData("ollama"));
        QVERIFY(shown(keepAlive));
        keepAlive->setCurrentIndex(keepAlive->findData("quit"));
        named(dialog, "Save")->click();
        const auto saved = sent["config"].toObject();
        QCOMPARE(saved["provider"].toString(), QString("ollama"));
        QCOMPARE(saved["ollama_keep_alive"].toString(), QString("quit"));
        window.receive({{"type", "config_saved"}, {"config", saved}});
        dialog->close();
    }
    void provider_profiles_keep_endpoints_credentials_models_and_timeouts_separate() {
        auto config = defaults();
        config["provider"] = "compatible";
        config["endpoint"] = "https://api.example/v1";
        config["api_key"] = "";
        config["api_key_storage"] = "keyring";
        config["api_key_env"] = "EXAMPLE_TOKEN";
        config["model"] = "private-model";
        config["timeout_seconds"] = 42;
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        auto *endpoint = dialog->findChild<QLineEdit *>("providerEndpoint");
        auto *model = dialog->findChild<QComboBox *>("providerModel");
        auto *key = dialog->findChild<QLineEdit *>("providerKey");
        auto *keyStatus = dialog->findChild<QLabel *>("providerKeyStatus");
        auto *replaceBtn = dialog->findChild<QPushButton *>("providerKeyReplace");
        // Stored secrets are never sent to or shown in the input; status + Replace/Clear appear.
        QVERIFY(key->text().isEmpty());
        QVERIFY(keyStatus->text().contains("keyring", Qt::CaseInsensitive));
        replaceBtn->click();
        key->setText("draft-compat-token");
        provider->setCurrentIndex(provider->findData("ollama"));
        QVERIFY(key->text().isEmpty());
        endpoint->setText("http://127.0.0.1:11435");
        model->setEditText("qwen3:4b");
        provider->setCurrentIndex(provider->findData("compatible"));
        QCOMPARE(endpoint->text(), "https://api.example/v1");
        QCOMPARE(key->text(), "draft-compat-token");
        QCOMPARE(dialog->findChild<QSpinBox *>("requestTimeout")->value(), 42);
        window.receive(
            {{"type", "models"}, {"id", sent["id"]}, {"models", QJsonArray{"public-model"}}});
        QCOMPARE(model->currentText(), "private-model");
        provider->setCurrentIndex(provider->findData("ollama"));
        QCOMPARE(endpoint->text(), "http://127.0.0.1:11435");
        QCOMPARE(model->currentText(), "qwen3:4b");
        QVERIFY(key->text().isEmpty());
        // Discard draft when closing so unsaved-changes confirmation doesn't linger.
        provider->setCurrentIndex(provider->findData("compatible"));
        dialog->findChild<QPushButton *>("providerKeyCancel")->click();
        QVERIFY(key->text().isEmpty());
        dialog->close();
    }
    void online_providers_show_only_their_own_fields() {
        auto config = defaults();
        config["provider"] = "deepl";
        config["api_key"] = "";
        config["api_key_storage"] = "keyring";
        config["formality"] = "prefer_less";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        auto *endpoint = dialog->findChild<QLineEdit *>("providerEndpoint");
        auto *keyField = dialog->findChild<QWidget *>("providerKeyField");
        auto *key = dialog->findChild<QLineEdit *>("providerKey");
        auto *keyStatus = dialog->findChild<QLabel *>("providerKeyStatus");
        auto *formality = dialog->findChild<QComboBox *>("providerFormality");
        auto *email = dialog->findChild<QLineEdit *>("providerEmail");
        auto *model = dialog->findChild<QComboBox *>("providerModel");
        named(dialog, "Translation")->click();
        // Settings rows wrap their fields; a hidden row hides the field from the dialog.
        auto shown = [dialog](QWidget *field) { return field->isVisibleTo(dialog); };
        QCOMPARE(provider->currentData().toString(), QString("deepl"));
        QVERIFY(shown(keyField) && shown(formality) && shown(endpoint) && !shown(email));
        QVERIFY(key->text().isEmpty());
        QVERIFY(keyStatus->text().contains("keyring", Qt::CaseInsensitive));
        QCOMPARE(formality->currentData().toString(), QString("prefer_less"));
        provider->setCurrentIndex(provider->findData("google"));
        QVERIFY(!shown(endpoint) && !shown(keyField) && !shown(formality) && !shown(email) &&
                !shown(model));
        provider->setCurrentIndex(provider->findData("lingva"));
        QVERIFY(shown(endpoint) && !shown(keyField));
        provider->setCurrentIndex(provider->findData("mymemory"));
        QVERIFY(shown(email) && !shown(keyField));
        QVERIFY(email->text().isEmpty());
        email->setText("someone@example.org");
        provider->setCurrentIndex(provider->findData("deepl"));
        QVERIFY(key->text().isEmpty());
        QVERIFY(keyStatus->text().contains("keyring", Qt::CaseInsensitive));
        QCOMPARE(formality->currentData().toString(), QString("prefer_less"));
        // Saving sends secret_updates without leaking stored secrets in config JSON.
        dialog->findChild<QPushButton *>("providerKeyReplace")->click();
        key->setText("replacement-key:fx");
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        QCOMPARE(sent["allow_plaintext"].toBool(), false);
        QCOMPARE(sent["config"].toObject()["api_key"].toString(), QString());
        const auto updates = sent["secret_updates"].toObject();
        QCOMPARE(updates["api_key/deepl"].toObject()["action"].toString(), QString("set"));
        QCOMPARE(updates["api_key/deepl"].toObject()["value"].toString(),
                 QString("replacement-key:fx"));
        // Explicit consent prompt retries save_config with allow_plaintext = true.
        window.receive(
            {{"type", "config_plaintext_prompt"}, {"text", "No system keyring was found."}});
        auto *consent = dialog->findChild<QMessageBox *>("plaintextConsentDialog");
        QVERIFY(consent != nullptr);
        for (auto *btn : consent->buttons())
            if (btn->text().contains("unencrypted", Qt::CaseInsensitive)) {
                btn->click();
                break;
            }
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        QCOMPARE(sent["allow_plaintext"].toBool(), true);
        auto saved = sent["config"].toObject();
        saved["api_key_storage"] = "plaintext";
        window.receive({{"type", "config_saved"}, {"config", saved}});
        QVERIFY(key->text().isEmpty());
        QVERIFY(keyStatus->text().contains("unencrypted", Qt::CaseInsensitive));
        dialog->close();
    }
    void yandex_needs_no_key_or_url() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        auto *provider = dialog->findChild<QComboBox *>("providerSelect");
        auto shown = [dialog](QWidget *field) { return field->isVisibleTo(dialog); };
        // Yandex follows Google and, like it, needs no key or URL.
        QCOMPARE(provider->findData("yandex"), provider->findData("google") + 1);
        provider->setCurrentIndex(provider->findData("yandex"));
        QVERIFY(!shown(dialog->findChild<QLineEdit *>("providerKey")));
        QVERIFY(!shown(dialog->findChild<QLineEdit *>("providerEndpoint")));
        QVERIFY(!shown(dialog->findChild<QComboBox *>("providerModel")));
        named(dialog, "Save")->click();
        const auto saved = sent["config"].toObject();
        QCOMPARE(saved["provider"].toString(), QString("yandex"));
        window.receive({{"type", "config_saved"}, {"config", saved}});
        dialog->close();
    }
    void automatic_fallback_names_the_engine_and_the_reason_in_the_status() {
        Window window(defaults(), true);
        QVERIFY(openForText(window));
        auto *status = window.findChild<QLabel *>("status");
        const auto notice = QString(
            "Google Translate is limiting requests from this network — used Yandex Translate.");
        replaceText(window, "Hello", "Hola");
        QVERIFY(!status->text().contains("Yandex"));
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        const int before = countTranslations();
        source->selectAll();
        source->insertPlainText("Good morning");
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), before + 1, 2000);
        window.receive({{"type", "translation"},
                        {"text", "Buenos días"},
                        {"source", "en"},
                        {"target", "es"},
                        {"provider", "yandex"},
                        {"notice", notice},
                        {"request_id", lastTranslationRequest()["request_id"]}});
        QCOMPARE(status->text(), notice);
        QVERIFY(window.findChild<QLabel *>("provider")->text().startsWith("yandex"));
    }
    void editing_endpoint_or_reopening_settings_invalidates_inflight_model_lists() {
        auto config = defaults();
        config["provider"] = "ollama";
        config["model"] = "removed-model";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        const QJsonValue oldId = sent["id"];
        auto *model = dialog->findChild<QComboBox *>("providerModel");
        dialog->findChild<QLineEdit *>("providerEndpoint")->setText("http://127.0.0.1:11435");
        window.receive({{"type", "models"}, {"id", oldId}, {"models", QJsonArray{"wrong-model"}}});
        QCOMPARE(model->count(), 0);
        named(dialog, "Refresh available models")->click();
        const QJsonValue currentId = sent["id"];
        window.receive({{"type", "models"}, {"id", currentId}, {"models", QJsonArray{"qwen3:4b"}}});
        QCOMPARE(model->currentText(), "qwen3:4b");
        named(dialog, "Refresh available models")->click();
        const QJsonValue closingId = sent["id"];
        dialog->close();
        // The endpoint was edited, so closing asks first; Discard closes.
        auto *unsaved = dialog->findChild<QMessageBox *>("unsavedSettings");
        QVERIFY(unsaved);
        unsaved->button(QMessageBox::Discard)->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        named(&window, "Open settings")->click();
        dialog = window.findChild<QDialog *>();
        named(dialog, "Translation")->click();
        model = dialog->findChild<QComboBox *>("providerModel");
        window.receive(
            {{"type", "models"}, {"id", closingId}, {"models", QJsonArray{"wrong-model"}}});
        QCOMPARE(model->count(), 0);
        window.receive(
            {{"type", "models"}, {"id", sent["id"]}, {"models", QJsonArray{"qwen2.5:3b"}}});
        QCOMPARE(model->currentText(), "qwen2.5:3b");
        dialog->close();
    }
    void installed_ocr_picker_filters_refreshes_and_preserves_language_priority() {
        auto config = defaults();
        config["ocr_engine"] = "tesseract";
        config["ocr_languages"] = "rus+eng";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "Text recognition")->click();
        named(settings, "Choose installed languages…")->click();
        auto *picker = settings->findChild<QDialog *>();
        QVERIFY(picker);
        const auto id = sent["id"];
        QJsonArray catalog;
        for (const auto &code : {"eng", "rus", "ukr", "private_model", "fra"})
            catalog.append(QJsonObject{{"code", code},
                                       {"name", code},
                                       {"installed", QString(code) != "fra"},
                                       {"downloadable", QString(code) != "private_model"},
                                       {"bytes", 1000}});
        window.receive({{"type", "packs_list"}, {"id", id}, {"packs", catalog}});
        auto checks = picker->findChild<QScrollArea *>("ocrModelList")->findChildren<QCheckBox *>();
        QCOMPARE(checks.size(), 5);
        QVERIFY(picker->findChild<QCheckBox *>("ocrInstalledOnly")->isChecked());
        QVERIFY(checks[4]->isHidden());
        QVERIFY(checks[0]->isChecked());
        QVERIFY(checks[1]->isChecked());
        auto *search = picker->findChild<QLineEdit *>("ocrLanguageSearch");
        search->setText("ukr");
        QVERIFY(checks[0]->isHidden());
        QVERIFY(!checks[2]->isHidden());
        checks[2]->setChecked(true);
        search->clear();
        checks[3]->setChecked(true);
        named(picker, "Refresh installed models")->click();
        QCOMPARE(sent["type"].toString(), "list_packs");
        window.receive({{"type", "packs_list"}, {"id", id}, {"packs", catalog}});
        messages.clear();
        named(picker, "Use selected")->click();
        QCOMPARE(dynamic_cast<OcrLanguagesField *>(settings->findChild<QWidget *>("ocrLanguages"))
                     ->codes()
                     .join(QLatin1Char('+')),
                 "rus+eng+ukr+private_model");
        for (const auto &message : messages)
            QVERIFY(message["type"] != "install_packs");
        named(settings, "Save")->click();
        QCOMPARE(sent["config"].toObject()["ocr_languages"].toString(),
                 "rus+eng+ukr+private_model");
        settings->close();
    }
    void installed_ocr_picker_selects_all_and_preserves_missing_preferences_on_cancel() {
        auto config = defaults();
        config["ocr_engine"] = "tesseract";
        config["ocr_languages"] = "missing_custom";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "Text recognition")->click();
        named(settings, "Choose installed languages…")->click();
        auto *picker = settings->findChild<QDialog *>();
        QJsonArray catalog;
        for (int i = 0; i < 25; ++i)
            catalog.append(QJsonObject{{"code", QString("lang%1").arg(i)},
                                       {"name", QString("Language %1").arg(i)},
                                       {"installed", true}});
        window.receive({{"type", "packs_list"}, {"id", sent["id"]}, {"packs", catalog}});
        auto checks = picker->findChild<QScrollArea *>("ocrModelList")->findChildren<QCheckBox *>();
        QCOMPARE(checks.size(), 26);
        QVERIFY(checks.last()->isChecked());
        QVERIFY(!named(picker, "Use selected")->isEnabled());
        checks.last()->setChecked(false);
        auto *all = named(picker, "Select all");
        QVERIFY(all && !all->isHidden());
        all->click();
        for (int i = 0; i < 25; ++i)
            QVERIFY(checks[i]->isChecked());
        QVERIFY(!checks.last()->isChecked());
        QVERIFY(named(picker, "Use selected")->isEnabled());
        picker->reject();
        QCOMPARE(dynamic_cast<OcrLanguagesField *>(settings->findChild<QWidget *>("ocrLanguages"))
                     ->codes()
                     .join(QLatin1Char('+')),
                 "missing_custom");
        settings->close();
    }
    void installed_ocr_select_all_saves_all_models_and_respects_search() {
        auto config = defaults();
        config["ocr_engine"] = "tesseract";
        config["ocr_languages"] = "lang2+lang1";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "Text recognition")->click();
        named(settings, "Choose installed languages…")->click();
        auto *picker = settings->findChild<QDialog *>();
        QJsonArray catalog;
        for (int i = 0; i < 26; ++i)
            catalog.append(QJsonObject{{"code", QString("lang%1").arg(i)},
                                       {"name", QString("Language %1").arg(i)},
                                       {"installed", i < 25},
                                       {"bytes", 1000}});
        window.receive({{"type", "packs_list"}, {"id", sent["id"]}, {"packs", catalog}});
        auto checks = picker->findChild<QScrollArea *>("ocrModelList")->findChildren<QCheckBox *>();
        auto *search = picker->findChild<QLineEdit *>("ocrLanguageSearch");
        search->setText("lang24");
        named(picker, "Select all")->click();
        QCOMPARE(
            std::count_if(checks.begin(), checks.end(), [](auto *c) { return c->isChecked(); }), 3);
        search->clear();
        named(picker, "Select all")->click();
        QVERIFY(!checks.last()->isChecked());
        messages.clear();
        named(picker, "Use selected")->click();
        named(settings, "Save")->click();
        const auto selected = sent["config"].toObject()["ocr_languages"].toString().split('+');
        QCOMPARE(selected.size(), 25);
        QCOMPARE(selected.first(), "lang2");
        QCOMPARE(selected[1], "lang1");
        for (const auto &message : messages)
            QVERIFY(message["type"] != "install_packs");
        settings->close();
    }
    void ocr_language_names_follow_tesseract_codes() {
        QCOMPARE(ocrLanguageName("deu"), QString("German"));
        QCOMPARE(ocrLanguageName("rus", "Russian"), QString("Russian"));
        QCOMPARE(ocrLanguageName("chi_sim"), QString("Chinese (Simplified)"));
        QCOMPARE(ocrLanguageName("chi_tra_vert"), QString("Chinese (Traditional) (vertical)"));
        QCOMPARE(ocrLanguageName("srp_latn"), QString("Serbian (Latin)"));
        QCOMPARE(ocrLanguageName("frk"), QString("German (Fraktur)"));
        QCOMPARE(ocrLanguageName("equ"), QString("Math equations"));
        // Codes Ranslator cannot name keep the catalog's name, or the code itself.
        QCOMPARE(ocrLanguageName("private_model"), QString("private_model"));
        QCOMPARE(ocrLanguageName("xyz_custom", "Custom script"), QString("Custom script"));
        QFile release("/etc/os-release");
        if (release.open(QIODevice::ReadOnly) && release.readAll().contains("ID=arch") &&
            qEnvironmentVariableIsEmpty("FLATPAK_ID"))
            QVERIFY(ocrInstallHint({"lat"}).contains("sudo pacman -S tesseract-data-lat"));
        QVERIFY(!ocrInstallHint({"lat"}).isEmpty());
    }
    // Sizes (history usage, language packs) read as people write them: "1 byte", "2 bytes",
    // "1.5 kB", one decimal only while it matters. Russian takes the plural form each number
    // needs ("21 байт", "22 байта") and its own units and decimal comma.
    void data_sizes_read_naturally_in_each_language() {
        const QLocale locale;
        const auto restore = qScopeGuard([locale] { QLocale::setDefault(locale); });
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        const QList<std::pair<qint64, QString>> english{
            {0, "0 bytes"},          {1, "1 byte"},
            {2, "2 bytes"},          {5, "5 bytes"},
            {21, "21 bytes"},        {999, "999 bytes"},
            {1000, "1 kB"},          {1500, "1.5 kB"},
            {820'000, "820 kB"},     {1'400'000, "1.4 MB"},
            {9'960'000, "10 MB"},    {15'000'000, "15 MB"},
            {100'000'000, "100 MB"}, {2'500'000'000, "2.5 GB"}};
        for (const auto &[bytes, text] : english)
            QCOMPARE(I18n::dataSize(bytes), text);
#ifdef RANSLATOR_BUNDLED_TRANSLATIONS
        QTranslator russian;
        QVERIFY(russian.load(":/i18n/ranslator_ru.qm"));
        QCoreApplication::installTranslator(&russian);
        const auto uninstall =
            qScopeGuard([&russian] { QCoreApplication::removeTranslator(&russian); });
        QLocale::setDefault(QLocale(QLocale::Russian, QLocale::Russia));
        const QList<std::pair<qint64, QString>> russianSizes{
            {0, "0 байт"},    {1, "1 байт"},         {2, "2 байта"},       {4, "4 байта"},
            {5, "5 байт"},    {11, "11 байт"},       {12, "12 байт"},      {21, "21 байт"},
            {22, "22 байта"}, {25, "25 байт"},       {111, "111 байт"},    {122, "122 байта"},
            {1500, "1,5 кБ"}, {1'400'000, "1,4 МБ"}, {15'000'000, "15 МБ"}};
        for (const auto &[bytes, text] : russianSizes)
            QCOMPARE(I18n::dataSize(bytes), text);
#endif
    }
    // OCR languages are a list of named languages, not a "deu+chi_sim" text field: in recognition
    // order, with each missing model flagged and a way to get it.
    void ocr_languages_field_orders_names_and_flags_missing_models() {
        auto config = defaults();
        config["ocr_engine"] = "tesseract";
        config["ocr_languages"] = "deu+chi_sim+lat";
        Window window(config, true);
        messages.clear();
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "Text recognition")->click();
        auto *field =
            dynamic_cast<OcrLanguagesField *>(settings->findChild<QWidget *>("ocrLanguages"));
        QVERIFY(field);
        QCOMPARE(field->codes(), (QStringList{"deu", "chi_sim", "lat"}));
        // Settings asks which models are installed.
        QVERIFY(std::any_of(messages.begin(), messages.end(),
                            [](const QJsonObject &m) { return m["type"] == "list_packs"; }));
        QJsonArray packs{QJsonObject{{"code", "deu"}, {"name", "German"}, {"installed", true}},
                         QJsonObject{{"code", "chi_sim"},
                                     {"name", "Chinese (Simplified)"},
                                     {"installed", false},
                                     {"downloadable", true},
                                     {"bytes", 1000}},
                         QJsonObject{{"code", "eng"}, {"name", "English"}, {"installed", true}}};
        window.receive({{"type", "packs_list"}, {"id", 99999}, {"packs", packs}});
        const auto settle = [] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };
        settle();
        const auto rowText = [field](const QString &code) {
            QStringList texts;
            for (auto *label :
                 field->findChild<QWidget *>("ocrLanguage_" + code)->findChildren<QLabel *>())
                texts << label->text();
            return texts.join(' ');
        };
        QVERIFY2(rowText("deu").contains("German · deu"), qPrintable(rowText("deu")));
        QVERIFY(rowText("deu").contains("Installed"));
        QVERIFY(rowText("chi_sim").contains("Not installed"));
        QVERIFY(field->findChild<QLabel *>("ocrMissing_chi_sim"));
        QVERIFY(field->findChild<QLabel *>("ocrMissing_lat"));
        // One notice under the list names every missing language and offers the download and,
        // folded away, how to install the one Ranslator cannot download.
        auto *notice = field->findChild<QWidget *>("ocrMissingNotice");
        QVERIFY(notice && !notice->isHidden());
        QVERIFY(field->findChild<QLabel *>("ocrLanguagesNote")->isHidden());
        QCOMPARE(notice->accessibleName(), QString("Not installed: Chinese (Simplified), Latin"));
        QVERIFY(notice->accessibleDescription().contains("Text recognition reports an error"));
        auto *downloadMissing = notice->findChild<QPushButton *>("ocrDownloadMissing");
        auto *guide = notice->findChild<QPushButton *>("ocrInstallGuide");
        auto *installHint = notice->findChild<QLabel *>("ocrInstallHint");
        QVERIFY(downloadMissing && !downloadMissing->isHidden());
        QCOMPARE(downloadMissing->accessibleName(), QString("Download Chinese (Simplified)"));
        QVERIFY(guide && !guide->isHidden() && !guide->isChecked());
        QVERIFY(installHint && installHint->isHidden());
        QCOMPARE(installHint->text(), ocrInstallHint({"lat"}));
        guide->click();
        QVERIFY(!installHint->isHidden());
        guide->click();
        QVERIFY(installHint->isHidden());
        // The order is the recognition priority.
        named(field, "Recognize Chinese (Simplified) earlier")->click();
        settle();
        QCOMPARE(field->codes(), (QStringList{"chi_sim", "deu", "lat"}));
        named(field, "Remove Latin")->click();
        settle();
        QCOMPARE(field->codes(), (QStringList{"chi_sim", "deu"}));
        QVERIFY(!field->findChild<QLabel *>("ocrMissing_lat"));
        // After a change the page lays the list out again: rows keep their height, none overlaps.
        settings->show();
        for (int round = 0; round < 5; ++round)
            QCoreApplication::processEvents();
        auto *first = field->findChild<QWidget *>("ocrLanguage_chi_sim");
        auto *second = field->findChild<QWidget *>("ocrLanguage_deu");
        QVERIFY2(first->height() >= 38 && second->y() >= first->geometry().bottom(),
                 qPrintable(QString("%1 %2").arg(first->height()).arg(second->y())));
        QVERIFY(second->geometry().bottom() < notice->geometry().top());
        QVERIFY(field->height() >= field->sizeHint().height());
        // Only the downloadable language is left: no install guide, and the notice stays one or
        // two short lines at the dialog's smallest size.
        QVERIFY(guide->isHidden());
        QCOMPARE(notice->accessibleName(), QString("Not installed: Chinese (Simplified)"));
        settings->resize(settings->minimumSize());
        for (int round = 0; round < 5; ++round)
            QCoreApplication::processEvents();
        const int line = notice->findChild<QLabel *>("ocrMissingSummary")->fontMetrics().height();
        QVERIFY2(notice->height() <= 2 * line + downloadMissing->height(),
                 qPrintable(QString::number(notice->height())));
        named(settings, "Save")->click();
        QCOMPARE(sent["config"].toObject()["ocr_languages"].toString(), QString("chi_sim+deu"));
        // Download opens the language packs with the missing language already selected.
        downloadMissing->click();
        auto *packsDialog = settings->findChild<QDialog *>();
        QVERIFY(packsDialog);
        window.receive({{"type", "packs_list"}, {"id", sent["id"]}, {"packs", packs}});
        QVERIFY(!packsDialog->findChild<QCheckBox *>("ocrInstalledOnly")->isChecked());
        QVERIFY(named(packsDialog, "Download and use"));
        // The list names languages in the interface language and finds them by name.
        auto *search = packsDialog->findChild<QLineEdit *>("ocrLanguageSearch");
        search->setText("chinese");
        auto checks =
            packsDialog->findChild<QScrollArea *>("ocrModelList")->findChildren<QCheckBox *>();
        QCOMPARE(std::count_if(checks.begin(), checks.end(),
                               [](auto *check) { return !check->isHidden(); }),
                 1);
        packsDialog->reject();
        // The last language cannot be removed: Tesseract needs one.
        named(field, "Remove Chinese (Simplified)")->click();
        settle();
        QVERIFY(!named(field, "Remove German")->isEnabled());
        settings->close();
        if (auto *box = settings->findChild<QMessageBox *>("unsavedSettings"))
            box->button(QMessageBox::Discard)->click();
    }
    // Scrolling a settings page with the pointer over a combo box, spin box or slider scrolls
    // the page; the value changes only after a click or Tab focused the control.
    void wheel_over_an_unfocused_control_scrolls_the_page_instead() {
        QScrollArea area;
        auto *content = new QWidget;
        auto *layout = new QVBoxLayout(content);
        auto *combo = new GlassComboBox;
        combo->addItems({"One", "Two", "Three"});
        auto *spin = new QSpinBox;
        spin->setRange(0, 10);
        spin->setValue(5);
        auto *slider = new QSlider(Qt::Horizontal);
        slider->setRange(0, 10);
        slider->setValue(5);
        auto *language = new LanguagePicker(false);
        layout->addWidget(combo);
        layout->addWidget(spin);
        layout->addWidget(slider);
        layout->addWidget(language);
        layout->addSpacing(2000);
        area.setWidget(content);
        area.setWidgetResizable(true);
        area.resize(320, 240);
        area.show();
        QVERIFY(QTest::qWaitForWindowExposed(&area));
        area.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&area));
        // Qt would focus a WheelFocus control on the wheel itself.
        QCOMPARE(combo->focusPolicy(), Qt::StrongFocus);
        QCOMPARE(spin->focusPolicy(), Qt::StrongFocus);
        const auto wheel = [](QWidget *target) {
            const QPoint local = target->rect().center();
            QWheelEvent event(local, target->mapToGlobal(local), {}, {0, -120}, Qt::NoButton,
                              Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(target, &event);
        };
        auto *bar = area.verticalScrollBar();
        const auto languageBefore = language->currentIndex();
        for (QWidget *control : std::initializer_list<QWidget *>{
                 combo, spin, spin->findChild<QLineEdit *>(), slider, language}) {
            bar->setValue(0);
            wheel(control);
            QVERIFY2(bar->value() > 0, control->metaObject()->className());
        }
        QCOMPARE(combo->currentIndex(), 0);
        QCOMPARE(spin->value(), 5);
        QCOMPARE(slider->value(), 5);
        QCOMPARE(language->currentIndex(), languageBefore);
        // Focus the window gave on its own does not count.
        combo->setFocus(Qt::ActiveWindowFocusReason);
        wheel(combo);
        QCOMPARE(combo->currentIndex(), 0);
        // After a click or Tab, the wheel changes the control as usual.
        spin->setFocus(Qt::TabFocusReason);
        bar->setValue(0);
        wheel(spin);
        QCOMPARE(spin->value(), 4);
        QCOMPARE(bar->value(), 0);
        QTest::mouseClick(combo, Qt::LeftButton);
        if (combo->view()->isVisible())
            combo->hidePopup();
        QTRY_VERIFY(combo->hasFocus());
        wheel(combo);
        QCOMPARE(combo->currentIndex(), 1);
        // Outside a scrolling page (a translator's own pickers), the wheel works as before.
        GlassComboBox alone;
        alone.addItems({"One", "Two"});
        alone.show();
        wheel(&alone);
        QCOMPARE(alone.currentIndex(), 1);
        // Settings pages: scrolling over a control leaves it unchanged.
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "History")->click();
        auto *age = settings->findChild<QComboBox *>("historyKeepDays");
        auto *entries = settings->findChild<QSpinBox *>("historyMaxEntries");
        QVERIFY(age && entries);
        const auto ageBefore = age->currentIndex();
        const auto entriesBefore = entries->value();
        wheel(age);
        wheel(entries);
        QCOMPARE(age->currentIndex(), ageBefore);
        QCOMPARE(entries->value(), entriesBefore);
        settings->close();
        QVERIFY(!settings->findChild<QMessageBox *>("unsavedSettings"));
    }
    // Recognized words stay marked away from the pointer, quietly, so a page does not turn into
    // a grid of boxes; the pointer brings full outlines to the words near it.
    void snapshot_words_are_quiet_away_from_the_pointer_and_outlined_near_it() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(20);
        QTest::mouseMove(view, QPoint(4, 4));
        const auto before = view->grab().toImage();
        view->setWords({QJsonObject{{"x", 250},
                                    {"y", 400},
                                    {"width", 100},
                                    {"height", 30},
                                    {"line", "1"},
                                    {"text", "Selectable"}}});
        const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
        const QPoint origin((view->width() - 800 * scale) / 2, (view->height() - 600 * scale) / 2);
        const auto changedPixels = [&](const QImage &after) {
            const auto dpr = after.devicePixelRatio();
            const QRect region((origin + QPoint(245 * scale, 395 * scale)) * dpr,
                               QSize(110 * scale * dpr, 40 * scale * dpr));
            int changed = 0;
            for (int y = region.top(); y <= region.bottom(); ++y)
                for (int x = region.left(); x <= region.right(); ++x)
                    changed += before.pixel(x, y) != after.pixel(x, y);
            return changed;
        };
        const int away = changedPixels(view->grab().toImage());
        QVERIFY2(away > 60, "Recognized text stays marked even without pointer hover");
        QTest::mouseMove(view, origin + QPoint(300 * scale, 415 * scale));
        const int near = changedPixels(view->grab().toImage());
        QVERIFY2(near > away * 2, "The word under the pointer is outlined in full");
        view->close();
    }
    // A light shade marks the frozen screen; the text under it stays readable, and the area
    // being dragged shows at full brightness.
    void snapshot_shades_the_screen_lightly_except_the_dragged_area() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(20);
        const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
        const QPoint origin((view->width() - 800 * scale) / 2, (view->height() - 600 * scale) / 2);
        const auto at = [&](const QImage &shot, QPoint point) {
            return qGray(shot.pixel((origin + point * scale) * shot.devicePixelRatio()));
        };
        const auto idle = view->grab().toImage();
        QVERIFY2(at(idle, {700, 100}) < 245, "The frozen screen is shaded");
        QVERIFY2(at(idle, {700, 100}) > 200, "The shade is light enough to read under");
        QTest::mousePress(view, Qt::LeftButton, {}, origin + QPoint(100 * scale, 100 * scale));
        QTest::mouseMove(view, origin + QPoint(400 * scale, 300 * scale));
        const auto dragging = view->grab().toImage();
        QVERIFY2(at(dragging, {250, 200}) > at(dragging, {700, 500}),
                 "The dragged area is brighter than the rest");
        QTest::mouseRelease(view, Qt::LeftButton, {}, origin + QPoint(400 * scale, 300 * scale));
        view->close();
    }
    void snapshot_keep_open_applies_to_another_output_before_ocr_finishes() {
        auto session = std::make_shared<SnapshotSession>();
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        bool replacedFullScreenOcr = false;
        auto *first = new SnapshotView(image, false, {}, nullptr, session);
        auto *second = new SnapshotView(
            image, false, [&](QImage, QPoint) { replacedFullScreenOcr = true; }, nullptr, session);
        first->setWords({QJsonObject{{"x", 100},
                                     {"y", 300},
                                     {"width", 100},
                                     {"height", 30},
                                     {"line", "1"},
                                     {"text", "First"}}});
        QTest::keyClick(first, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(first, Qt::Key_Return, Qt::ShiftModifier);
        QTest::keyRelease(first, Qt::Key_Shift);
        QTest::keyRelease(first, Qt::Key_Control);
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        QTest::mousePress(second, Qt::LeftButton, Qt::NoModifier, QPoint(200, 300));
        QTest::mouseMove(second, QPoint(350, 340));
        QTest::mouseRelease(second, Qt::LeftButton, Qt::NoModifier, QPoint(350, 340));
        QVERIFY(!replacedFullScreenOcr);
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        QCOMPARE(sent["session"].toString(), session->id);
        QVERIFY(!sent["path"].toString().isEmpty());
        QVERIFY(first->isVisible() && second->isVisible());
        first->close();
        second->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    void desktop_snapshot_opens_one_view_per_output_and_routes_results() {
        if (qEnvironmentVariable("RANSLATOR_TEST_DESKTOP_LAYOUT") != "1")
            QSKIP("Run on a private compositor with two synthetic outputs");
        const auto screens = QGuiApplication::screens();
        QVERIFY(screens.size() >= 2);
        QTemporaryDir temporary;
        const auto imagePath = temporary.filePath("desktop.png");
        QRect bounds;
        for (auto *screen : screens)
            bounds |= screen->geometry();
        QImage image(bounds.size() * 2, QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter painter(&image);
        QFont fixtureFont("DejaVu Sans");
        fixtureFont.setPixelSize(72);
        painter.setFont(fixtureFont);
        int index = 0;
        for (auto *screen : screens) {
            const auto rectangle = screen->geometry().translated(-bounds.topLeft());
            painter.fillRect(QRect(rectangle.topLeft() * 2, rectangle.size() * 2),
                             index % 2 ? QColor("#c4e4ff") : QColor("#ffe4c4"));
            painter.setPen(Qt::black);
            painter.drawText(rectangle.topLeft() * 2 + QPoint(120, 550),
                             index++ == 0 ? "Alpha" : "Beta");
        }
        painter.end();
        QVERIFY(image.save(imagePath));
        QFile script(temporary.filePath("spectacle"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(
            "#!/bin/sh\nwhile [ \"$#\" -gt 0 ]; do if [ \"$1\" = --output ]; then shift; exec cp "
            "-- \"$RANSLATOR_TEST_DESKTOP_IMAGE\" \"$1\"; fi; shift; done\nexit 1\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto oldPath = qgetenv("PATH"), oldDesktop = qgetenv("XDG_CURRENT_DESKTOP");
        qputenv("PATH", temporary.path().toUtf8() + ":" + oldPath);
        qputenv("XDG_CURRENT_DESKTOP", "KDE");
        qputenv("RANSLATOR_TEST_DESKTOP_IMAGE", imagePath.toUtf8());
        const auto restore = qScopeGuard([=] {
            qputenv("PATH", oldPath);
            qputenv("XDG_CURRENT_DESKTOP", oldDesktop);
            qunsetenv("RANSLATOR_TEST_DESKTOP_IMAGE");
        });
        auto config = defaults();
        config["capture_mode"] = "desktop";
        Window window(config, true);
        messages.clear();
        window.receive({{"type", "capture"}});
        QTRY_COMPARE_WITH_TIMEOUT(sent["type"].toString(), QString("ocr"), 8000);
        QList<SnapshotView *> views;
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *view = dynamic_cast<SnapshotView *>(widget); view && view->isVisible())
                views.append(view);
        QCOMPARE(views.size(), screens.size());
        QJsonArray words;
        index = 0;
        for (auto *screen : screens) {
            const auto origin = (screen->geometry().topLeft() - bounds.topLeft()) * 2;
            words.append(QJsonObject{{"x", origin.x() + 100},
                                     {"y", origin.y() + 100},
                                     {"width", 100},
                                     {"height", 30},
                                     {"line", "1"},
                                     {"text", index++ == 0 ? "Alpha" : "Beta"}});
        }
        const auto binary = qEnvironmentVariable("RANSLATOR_TEST_OCR_BINARY");
        if (!binary.isEmpty()) {
            const auto profilePath = temporary.filePath("ocr.json");
            QFile profile(profilePath);
            QVERIFY(profile.open(QIODevice::WriteOnly));
            config["ocr_languages"] = "eng";
            config["ocr_engine"] = "tesseract";
            profile.write(QJsonDocument(config).toJson());
            profile.close();
            QProcess recognizer;
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert("RANSLATOR_CONFIG", profilePath);
            recognizer.setProcessEnvironment(environment);
            recognizer.start(binary, {"--ocr", imagePath});
            QVERIFY(recognizer.waitForFinished(30000));
            QVERIFY2(recognizer.exitCode() == 0, recognizer.readAllStandardError().constData());
            words = QJsonDocument::fromJson(recognizer.readAllStandardOutput()).array();
            QVERIFY(words.size() >= 2);
        }
        window.receive({{"type", "ocr"}, {"path", sent["path"]}, {"words", words}});
        QString session;
        QSet<int> ids;
        for (auto *view : views) {
            QVERIFY(QTest::qWaitForWindowExposed(view));
            QCOMPARE(view->size(), view->screen()->size());
            QCOMPARE(view->windowHandle()->visibility(), QWindow::FullScreen);
            const auto text =
                screens.indexOf(view->screen()) == 0 ? QString("Alpha") : QString("Beta");
            QCOMPARE(view->accessibleDescription(), text);
            QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
            QTest::keyClick(view, Qt::Key_Return,
                            session.isEmpty() ? Qt::ShiftModifier : Qt::NoModifier);
            QCOMPARE(sent["type"].toString(), "snapshot_request");
            QCOMPARE(sent["text"].toString(), text);
            QVERIFY(!ids.contains(sent["id"].toInt()));
            ids.insert(sent["id"].toInt());
            if (session.isEmpty())
                session = sent["session"].toString();
            QCOMPARE(sent["session"].toString(), session);
            auto result = sent;
            result["type"] = "snapshot_region";
            result["phase"] = "translation";
            result["text"] = "Translated " + text;
            window.receive(result);
            auto *editor = view->findChild<QPlainTextEdit *>();
            QVERIFY(editor);
            QCOMPARE(editor->toPlainText(), "Translated " + text);
        }
        views.first()->close();
        for (auto *view : views)
            QVERIFY(!view->isVisible());
        QCOMPARE(sent["type"].toString(), "snapshot_end");
    }
    void material_probe_on_isolated_compositor() {
        const auto directory = qEnvironmentVariable("RANSLATOR_MATERIAL_PROBE_DIR");
        if (directory.isEmpty())
            QSKIP("Synthetic compositor fixture; run only on an isolated display");
        class Backdrop final : public QWidget {
          public:
            QColor color;
            void paintEvent(QPaintEvent *) override {
                QPainter p(this);
                p.fillRect(rect(), color);
                for (int x = 0; x < width(); x += 8)
                    p.fillRect(x, 0, 4, height(), QColor(255, 255, 255, 75));
            }
        } background;
        background.color = QColor("#dc3020");
        background.showFullScreen();
        QVERIFY(QTest::qWaitForWindowExposed(&background));
        GlassWindow foreground;
        foreground.setWindowTitle("Synthetic Ranslator material probe");
        foreground.resize(600, 440);
        foreground.show();
        QVERIFY(QTest::qWaitForWindowExposed(&foreground));
        for (int stage = 0; stage < 4; ++stage) {
            auto config = defaults();
            config["appearance"] = stage < 2 ? "dark" : "light";
            Design::configure(config);
            background.color = stage % 2 ? QColor("#2040dc") : QColor("#dc3020");
            background.update();
            QTest::qWait(1200);
            foreground.grab().save(directory + QString("/surface-%1.png").arg(stage));
            QFile ready(directory + QString("/ready-%1").arg(stage));
            QVERIFY(ready.open(QIODevice::WriteOnly));
            ready.close();
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(directory + QString("/ack-%1").arg(stage)),
                                     15000);
        }
        foreground.close();
        auto config = defaults();
        config["appearance"] = "light";
        config["ocr_engine"] = "tesseract";
        config["ocr_languages"] = "eng+rus+ukr";
        Design::configure(config);
        background.color = QColor("#708997");
        background.update();
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "Appearance")->click();
        for (int stage = 4; stage < 6; ++stage) {
            if (stage == 5) {
                named(settings, "Text recognition")->click();
                named(settings, "Choose installed languages…")->click();
                QFile catalog(QString(RANSLATOR_SOURCE_DIR) + "/assets/ocr-packs.json");
                QVERIFY(catalog.open(QIODevice::ReadOnly));
                QJsonArray installed;
                for (const auto &entry :
                     QJsonDocument::fromJson(catalog.readAll()).object()["packs"].toArray()) {
                    auto pack = entry.toObject();
                    pack["installed"] = true;
                    installed.append(pack);
                }
                window.receive({{"type", "packs_list"}, {"id", sent["id"]}, {"packs", installed}});
            }
            QTest::qWait(800);
            QFile ready(directory + QString("/ready-%1").arg(stage));
            QVERIFY(ready.open(QIODevice::WriteOnly));
            ready.close();
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(directory + QString("/ack-%1").arg(stage)),
                                     15000);
        }
        settings->close();
        background.close();
        Design::configure(defaults());
    }
    void desktop_crops_preserve_offsets_gaps_and_fractional_scale() {
        const QList<QRect> layout{QRect(-1920, 200, 1920, 1080), QRect(0, 0, 2560, 1440)};
        const auto crops = Capture::desktopCrops(QSize(6720, 2160), layout);
        QCOMPARE(crops, (QList<QRect>{QRect(0, 300, 2880, 1620), QRect(2880, 0, 3840, 2160)}));
        QVERIFY(Capture::desktopCrops(QSize(1920, 1080), layout).isEmpty());
        QVERIFY(Capture::desktopCrops({}, layout).isEmpty());
    }
    void snapshot_views_share_a_session_without_reusing_region_requests() {
        auto session = std::make_shared<SnapshotSession>();
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        messages.clear();
        auto *first = new SnapshotView(image, false, {}, nullptr, session);
        auto *second = new SnapshotView(image, false, {}, nullptr, session);
        QJsonArray words{QJsonObject{{"x", 100},
                                     {"y", 100},
                                     {"width", 100},
                                     {"height", 20},
                                     {"line", "1"},
                                     {"text", "Synthetic"}}};
        QJsonObject requests[2];
        int index = 0;
        for (auto *view : {first, second}) {
            view->setWords(words, {});
            QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
            QTest::keyClick(view, Qt::Key_Return, index == 0 ? Qt::ShiftModifier : Qt::NoModifier);
            QCOMPARE(sent["type"].toString(), "snapshot_request");
            requests[index++] = sent;
            // Creating a card changes focus during keyPress; explicitly release modifiers
            // so Qt's offscreen keyboard state does not leak into the next test.
            QTest::keyRelease(view, Qt::Key_Shift);
            QTest::keyRelease(view, Qt::Key_Control);
        }
        QCOMPARE(requests[0]["session"].toString(), session->id);
        QCOMPARE(requests[1]["session"].toString(), session->id);
        QVERIFY(requests[0]["id"] != requests[1]["id"]);
        first->close();
        second->close();
        for (const auto &message : messages)
            QVERIFY(message["type"] != "snapshot_start" && message["type"] != "snapshot_end");
    }
    void packs_can_download_the_entire_catalog() {
        // Language packs belong to Tesseract; macOS defaults to Apple Vision, which needs none.
        auto config = defaults();
        config["ocr_engine"] = "tesseract";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *settings = window.findChild<QDialog *>();
        named(settings, "Text recognition")->click();
        named(settings, "Language packs…")->click();
        auto *packs = settings->findChild<QDialog *>();
        QVERIFY(packs);
        const auto id = sent["id"];
        QJsonArray catalog;
        for (int i = 0; i < 24; ++i)
            catalog.append(QJsonObject{{"code", QString("lang%1").arg(i)},
                                       {"name", QString("Language %1").arg(i)},
                                       {"bytes", 1000},
                                       {"installed", false}});
        window.receive({{"type", "packs_list"}, {"id", id}, {"packs", catalog}});
        named(packs, "Select all")->click();
        for (auto *check :
             packs->findChild<QScrollArea *>("ocrModelList")->findChildren<QCheckBox *>())
            QVERIFY(check->isChecked());
        named(packs, "Download all packs")->click();
        QCOMPARE(sent["type"].toString(), "install_packs");
        QCOMPARE(sent["codes"].toArray().size(), 24);
        packs->close();
        settings->close();
    }
    void capture_modes_are_saved_and_select_distinct_capture_commands() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Text recognition")->click();
        auto *mode = dialog->findChild<QComboBox *>("captureMode");
        QVERIFY(mode);
#ifdef Q_OS_MACOS
        // macOS has no desktop screenshot service to delegate the picker mode to.
        QCOMPARE(mode->findData("picker"), -1);
        for (const auto &value : {"auto", "desktop", "region"}) {
#else
        for (const auto &value : {"auto", "desktop", "region", "picker"}) {
#endif
            mode->setCurrentIndex(mode->findData(value));
            named(dialog, "Save")->click();
            QCOMPARE(sent["config"].toObject()["capture_mode"].toString(), value);
            QVERIFY(dialog->isVisible());
        }
        auto args = Capture::spectacleArguments("auto", "/tmp/snapshot.png");
        QVERIFY(args.contains("--current"));
        QVERIFY(!args.contains("--fullscreen"));
        QVERIFY(Capture::spectacleArguments("desktop", "a").contains("--fullscreen"));
        QVERIFY(Capture::spectacleArguments("region", "a").contains("--region"));
        // A resident Spectacle must not take over the request and exit before the file exists.
        QVERIFY(args.contains("--new-instance"));
        QCOMPARE(args.last(), "/tmp/snapshot.png");
        QCOMPARE(args[args.indexOf("--delay") + 1], "0");
        dialog->close();
    }
    void shortcut_labels_use_platform_symbols_and_keep_saved_text_portable() {
#ifdef Q_OS_MACOS
        QCOMPARE(shortcutLabel("Alt+Shift+C"), QString("⌥⇧C"));
        // Apple's modifier order, whatever order the sequence was saved in.
        QCOMPARE(shortcutLabel("Meta+Shift+Ctrl+Alt+Return"), QString("⌃⌥⇧⌘↩"));
        QCOMPARE(shortcutLabel("Shift"), QString("⇧"));
        QCOMPARE(shortcutLabel("Ctrl++"), QString("⌃+"));
#else
        QCOMPARE(shortcutLabel("Alt+Shift+C"), QString("Alt+Shift+C"));
#endif
        QCOMPARE(shortcutLabel(""), QString());
        ShortcutRecorder recorder("Alt+Shift+C", {});
        QCOMPARE(recorder.sequence(), QString("Alt+Shift+C"));
        QCOMPARE(recorder.text(), shortcutLabel("Alt+Shift+C"));
    }
    void translate_selection_comes_first_can_be_turned_off_and_needs_its_own_chord() {
        Window window(defaults(), true);
        QVERIFY(
            window.findChild<QLabel *>("status")->text().contains(shortcutLabel("Alt+Shift+C")));
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Shortcuts")->click();
        // ShortcutRecorder has no Q_OBJECT, so look it up as the button it is.
        auto *translate = dynamic_cast<ShortcutRecorder *>(
            dialog->findChild<QPushButton *>("shortcut_translate_selection"));
        auto *once =
            dynamic_cast<ShortcutRecorder *>(dialog->findChild<QPushButton *>("shortcut_once"));
        QVERIFY(translate && once);
        QCOMPARE(translate->sequence(), QString("Alt+Shift+C"));
        // Select-then-press is listed before the listening modes.
        QTRY_VERIFY(translate->mapTo(dialog, QPoint()).y() < once->mapTo(dialog, QPoint()).y());
        const auto saves = [] {
            return std::count_if(messages.begin(), messages.end(), [](const QJsonObject &message) {
                return message["type"].toString() == "save_config";
            });
        };
        const auto before = saves();
        translate->begin();
        translate->acceptRegisteredShortcut(once->sequence());
        QTRY_VERIFY(!translate->isRecording());
        named(dialog, "Save")->click();
        QCOMPARE(saves(), before); // Each action needs its own chord.
        auto *turnOff = dialog->findChild<QPushButton *>("shortcutClear_translate_selection");
        QVERIFY(turnOff->isEnabled());
        turnOff->click();
        QCOMPARE(translate->text(), QString("Not set"));
        // Nothing left to turn off; every row keeps the column, so the recorders line up.
        QVERIFY(!turnOff->isEnabled());
        named(dialog, "Shortcuts")->click();
        QTRY_COMPARE(translate->width(), once->width());
        named(dialog, "Save")->click();
        QCOMPARE(saves(), before + 1);
        const auto saved = sent["config"].toObject();
        QCOMPARE(saved["translate_selection"].toObject()["sequence"].toString(), QString());
        QCOMPARE(saved["once"].toObject()["sequence"].toString(), once->sequence());
        dialog->close();
    }
    void ocr_engine_setting_saves_and_disables_model_controls_vision_does_not_use() {
        auto config = defaults();
        config["ocr_engine"] = "auto";
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Text recognition")->click();
        auto *engine = dialog->findChild<QComboBox *>("ocrEngine");
        auto *packs = dialog->findChild<QPushButton *>("ocrLanguagePacks");
        auto *models = dialog->findChild<QLineEdit *>("ocrModelDirectory");
        QVERIFY(engine && packs && models);
#ifdef Q_OS_MACOS
        QCOMPARE(engine->currentData().toString(), "vision");
        QVERIFY(engine->isVisible());
        QVERIFY(!packs->isEnabled() && !models->isEnabled());
        engine->setCurrentIndex(engine->findData("tesseract"));
        QVERIFY(packs->isEnabled() && models->isEnabled());
        named(dialog, "Save")->click();
        QCOMPARE(sent["config"].toObject()["ocr_engine"].toString(), "tesseract");
        engine->setCurrentIndex(engine->findData("vision"));
        named(dialog, "Save")->click();
        QCOMPARE(sent["config"].toObject()["ocr_engine"].toString(), "vision");
#else
        // Tesseract is the only engine here; a value copied from a Mac is preserved, not shown.
        QVERIFY(!engine->isVisible());
        QVERIFY(packs->isEnabled() && models->isEnabled());
        named(dialog, "Save")->click();
        QCOMPARE(sent["config"].toObject()["ocr_engine"].toString(), "auto");
#endif
        dialog->close();
    }
#ifdef Q_OS_MACOS
    void vision_reads_small_mixed_script_screen_text_in_reading_order() {
        // A synthetic Retina screen: light and dark rows, Cyrillic and Latin, 9–14 pt at 2x.
        struct Row {
            QString text;
            int points;
            QColor color, background;
        };
        const QList<Row> rows{
            {"File Edit View History Bookmarks Window Help", 13, Qt::black, Qt::white},
            {"Settings and privacy controls for your account", 11, QColor(70, 70, 70), Qt::white},
            {"Настройки конфиденциальности и безопасности", 12, Qt::black, Qt::white},
            {"Последнее обновление было вчера в 18:42", 10, QColor(120, 120, 120), Qt::white},
            {"Нажмите кнопку, чтобы продолжить установку", 13, Qt::white, QColor(40, 40, 46)},
            {"Small caption text under a thumbnail image", 9, QColor(120, 120, 120), Qt::white},
        };
        QImage image(1800, 760, QImage::Format_RGB32);
        image.fill(Qt::white);
        QList<QRect> expected;
        {
            QPainter painter(&image);
            int top = 40;
            for (const auto &row : rows) {
                QFont font;
                font.setPixelSize(row.points * 2);
                painter.setFont(font);
                const QFontMetrics metrics(font);
                const QRect box(60, top, metrics.horizontalAdvance(row.text), metrics.height());
                painter.fillRect(box.adjusted(-20, -12, 20, 12), row.background);
                painter.setPen(row.color);
                painter.drawText(box, Qt::AlignLeft | Qt::AlignVCenter, row.text);
                expected << box;
                top += metrics.height() + 72;
            }
        }
        QTemporaryDir directory;
        const auto path = directory.filePath("screen.png");
        QVERIFY(image.save(path));
        QString error;
        const auto tsv = NativeMac::recognizeText(path, "eng+rus", &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QStringList lines;
        QString current;
        int row = -1;
        for (const auto &record : tsv.split('\n', Qt::SkipEmptyParts).mid(1)) {
            const auto fields = record.split('\t');
            QCOMPARE(fields.size(), 12);
            const QRect box(fields[6].toInt(), fields[7].toInt(), fields[8].toInt(),
                            fields[9].toInt());
            // Each word lies on the row it was drawn on, and rows are read top to bottom.
            int match = -1;
            for (int i = 0; i < expected.size(); ++i)
                if (expected[i].adjusted(-8, -8, 8, 8).intersects(box))
                    match = i;
            QVERIFY2(match >= row, qPrintable(record));
            if (match != row) {
                if (row >= 0)
                    lines << current;
                current.clear();
                row = match;
            }
            current += (current.isEmpty() ? "" : " ") + fields[11];
        }
        lines << current;
        QStringList drawn;
        for (const auto &item : rows)
            drawn << item.text;
        QCOMPARE(lines, drawn);
    }
#endif
    void image_output_metadata_is_used_only_for_single_monitor_capture() {
        auto *first = QGuiApplication::screens().first();
        auto *last = QGuiApplication::screens().last();
        QImage image(100, 100, QImage::Format_RGB32);
        image.setText("screen", last->name());
        QCOMPARE(Capture::imageScreen(image, first, true), last);
        QCOMPARE(Capture::imageScreen(image, first, false), first);
        image.setText("screen", "disconnected-output");
        QCOMPARE(Capture::imageScreen(image, first, true), first);
        QCOMPARE(Capture::imageScreen(image, nullptr, true), QGuiApplication::primaryScreen());
    }
    void snapshot_binds_the_native_surface_to_each_monitor() {
        if (qEnvironmentVariable("RANSLATOR_LIVE_MONITOR_TEST") != "1")
            QSKIP("Opt-in test: briefly displays synthetic snapshots on each physical monitor");
        QVERIFY(QGuiApplication::screens().size() >= 2);
        for (auto *target : QGuiApplication::screens()) {
            QImage image(800, 600, QImage::Format_RGB32);
            image.fill(QColor("#e5efff"));
            auto *view = new SnapshotView(image, false, {}, target);
            QVERIFY(QTest::qWaitForWindowExposed(view));
            QTest::qWait(200);
            QCOMPARE(view->windowHandle()->screen(), target);
            QCOMPARE(view->size(), target->geometry().size());
            QCOMPARE(view->windowHandle()->visibility(), QWindow::FullScreen);
            qInfo() << "PASS fullscreen output" << target->name() << view->size();
            view->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
    }
    void snapshot_accepts_selection_before_ocr_and_copies_source() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        QPoint offset;
        bool requested = false;
        auto *view = new SnapshotView(image, true, [&](QImage crop, QPoint origin) {
            requested = !crop.isNull();
            offset = origin;
        });
        QTest::qWait(30);
        QCOMPARE(view->windowType(), Qt::Tool);
        const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
        const QPoint origin((view->width() - 800 * scale) / 2, (view->height() - 600 * scale) / 2);
        QTest::mousePress(view, Qt::LeftButton, Qt::NoModifier,
                          origin + QPoint(75 * scale, 95 * scale));
        QTest::mouseMove(view, origin + QPoint(190 * scale, 130 * scale));
        QTest::mouseRelease(view, Qt::LeftButton, Qt::NoModifier,
                            origin + QPoint(190 * scale, 130 * scale));
        QVERIFY(requested);
        view->setWords({QJsonObject{{"x", 80 - offset.x()},
                                    {"y", 100 - offset.y()},
                                    {"width", 100},
                                    {"height", 20},
                                    {"line", "1"},
                                    {"text", "Snapshot"}}},
                       offset);
        QCOMPARE(sent["type"].toString(), "ocr_selected");
        QCOMPARE(sent["text"].toString(), "Snapshot");
        QCOMPARE(QApplication::clipboard()->text(), "Snapshot");
        QVERIFY(view->isVisible()); // Controller switches directly to the quick card.
        view->close();
    }
    // A drag with no height (along a line of text) or no width (down a column) takes the words
    // it crosses; before the screen is read, enough around it is read for whole lines, and a
    // line that crosses no words ends "Reading selected area…" with what to do instead. With
    // Shift the card says so when nothing could be read.
    void snapshot_flat_drags_select_the_words_they_cross() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        const QJsonArray words{QJsonObject{{"x", 100},
                                           {"y", 100},
                                           {"width", 120},
                                           {"height", 24},
                                           {"line", "1"},
                                           {"text", "Wide"}},
                               QJsonObject{{"x", 400},
                                           {"y", 300},
                                           {"width", 30},
                                           {"height", 120},
                                           {"line", "2"},
                                           {"text", "Tall"}}};
        const auto at = [](QWidget *view, QPointF point) {
            const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
            const QPointF origin((view->width() - 800 * scale) / 2,
                                 (view->height() - 600 * scale) / 2);
            return (origin + point * scale).toPoint();
        };
        const auto flat = [&](QWidget *view, QPointF from, QPointF to,
                              Qt::KeyboardModifiers modifiers = {}) {
            QTest::mousePress(view, Qt::LeftButton, modifiers, at(view, from));
            QTest::mouseMove(view, at(view, (from + to) / 2));
            QTest::mouseMove(view, at(view, to));
            QTest::mouseRelease(view, Qt::LeftButton, modifiers, at(view, to));
        };
        for (const bool horizontal : {true, false}) {
            int reads = 0;
            auto *view = new SnapshotView(image, false, [&](QImage, QPoint) { ++reads; });
            view->setWords(words);
            sent = {};
            if (horizontal)
                flat(view, {60, 112}, {300, 112});
            else
                flat(view, {415, 260}, {415, 460});
            QCOMPARE(reads, 0);
            QCOMPARE(sent["type"].toString(), "ocr_selected");
            QCOMPARE(sent["text"].toString(), horizontal ? "Wide" : "Tall");
            view->close();
        }
        {
            // A line beside the words is read on its own. When that read (or a translation)
            // fails, the words read before can still be chosen: the next line across them is
            // not read again as a thin strip.
            int reads = 0;
            auto *view = new SnapshotView(image, false, [&](QImage, QPoint) { ++reads; });
            view->setWords(words);
            flat(view, {60, 500}, {300, 500});
            QCOMPARE(reads, 1);
            view->showError("No readable text found.");
            sent = {};
            flat(view, {415, 260}, {415, 460});
            QCOMPARE(reads, 1);
            QCOMPARE(sent["type"].toString(), "ocr_selected");
            QCOMPARE(sent["text"].toString(), "Tall");
            view->close();
        }
        for (const bool horizontal : {true, false}) {
            QList<QImage> crops;
            QList<QPoint> offsets;
            auto *view = new SnapshotView(image, false, [&](QImage crop, QPoint origin) {
                crops << crop;
                offsets << origin;
            });
            auto *toast = childOf<SnapshotToast>(view);
            QVERIFY(toast);
            // Not read yet: the flat line is read with room around it.
            if (horizontal)
                flat(view, {60, 500}, {300, 500});
            else
                flat(view, {650, 100}, {650, 400});
            QCOMPARE(crops.size(), 1);
            QVERIFY2(qMin(crops[0].width(), crops[0].height()) >= 48,
                     qPrintable(QString("%1x%2").arg(crops[0].width()).arg(crops[0].height())));
            QCOMPARE(toast->text(), UiText::tr("Reading selected area…"));
            // What was read lies beside the line, not under it.
            view->setWords({QJsonObject{{"x", 0},
                                        {"y", 0},
                                        {"width", 10},
                                        {"height", 10},
                                        {"line", "1"},
                                        {"text", "Beside"}}},
                           offsets[0]);
            QVERIFY(toast->text() != UiText::tr("Reading selected area…"));
            QCOMPARE(toast->text(), UiText::tr("No text in the selected area. Drag across the "
                                               "words to translate."));
            QVERIFY(toast->isVisible());
            view->close();
        }
        // Cards: the flat line is read with room around it; a failed read leaves no "Reading…".
        auto *view = new SnapshotView(image, false, {});
        sent = {};
        flat(view, {60, 500}, {300, 500}, Qt::ShiftModifier);
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        const QImage read(sent["path"].toString());
        QVERIFY(read.height() >= 48);
        const auto rect = sent["rect"].toArray();
        QCOMPARE(rect.size(), 4);
        QVERIFY(qAbs(rect[1].toDouble() - 500) <= 1);
        auto *card = view->findChild<QWidget *>("snapshotCard1");
        QVERIFY(card);
        const auto excerpt = [card] {
            QStringList texts;
            for (auto *label : card->findChildren<QLabel *>())
                texts << label->text();
            return texts;
        };
        QVERIFY(excerpt().contains(UiText::tr("Reading selected area…")));
        view->receiveRegion({{"session", sent["session"]},
                             {"id", sent["id"]},
                             {"phase", "error"},
                             {"text", "No text found in this region."}});
        QVERIFY(!excerpt().contains(UiText::tr("Reading selected area…")));
        QVERIFY(excerpt().contains(UiText::tr("No text read in this area")));
        view->close();
    }
    void multiple_snapshot_cards_data() {
        QTest::addColumn<int>("modifier");
        QTest::newRow("shift") << int(Qt::ShiftModifier);
        QTest::newRow("control") << int(Qt::ControlModifier);
    }
    void multiple_snapshot_cards() {
        QFETCH(int, modifier);
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(30);
        const QString session = sent["session"].toString();
        QJsonArray words;
        for (int i = 0; i < 3; ++i)
            words.append(QJsonObject{{"x", 90},
                                     {"y", 150 + 100 * i},
                                     {"width", 100},
                                     {"height", 22},
                                     {"line", QString::number(i)},
                                     {"text", QString("Phrase %1").arg(i + 1)}});
        view->setWords(words);
        const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
        const QPoint origin((view->width() - 800 * scale) / 2, (view->height() - 600 * scale) / 2);
        QList<QJsonObject> requests;
        for (int i = 0; i < 3; ++i) {
            auto mods = i == 0 ? Qt::KeyboardModifiers(modifier) : Qt::NoModifier;
            QTest::mousePress(view, Qt::LeftButton, mods,
                              origin + QPoint(85 * scale, (145 + i * 100) * scale));
            QTest::mouseMove(view, origin + QPoint(195 * scale, (175 + i * 100) * scale));
            // Releasing the modifier before the mouse must not lose the keep-open gesture.
            QTest::mouseRelease(view, Qt::LeftButton, Qt::NoModifier,
                                origin + QPoint(195 * scale, (175 + i * 100) * scale));
            QCOMPARE(sent["type"].toString(), "snapshot_request");
            QCOMPARE(sent["text"].toString(), QString("Phrase %1").arg(i + 1));
            requests.append(sent);
        }
        QVERIFY(view->isVisible());
        // Deliberately deliver translations in a different order than selections.
        for (int i : {2, 0, 1}) {
            auto value = requests[i];
            value["phase"] = "translation";
            value["text"] = QString("Result %1").arg(i + 1);
            value["source"] = "en";
            value["target"] = "ru";
            view->receiveRegion(value);
        }
        QWidget *cards[3];
        for (int i = 0; i < 3; ++i) {
            cards[i] = view->findChild<QWidget *>(QString("snapshotCard%1").arg(i + 1));
            QVERIFY(cards[i]);
            QVERIFY(!cards[i]->isWindow());
            QCOMPARE(cards[i]->findChild<QPlainTextEdit *>()->toPlainText(),
                     QString("Result %1").arg(i + 1));
        }
        // Overlap and click the text viewport: the whole card, not just its header, raises.
        cards[0]->move(180, 180);
        cards[1]->move(200, 200);
        auto *editor = cards[0]->findChild<QPlainTextEdit *>();
        QTest::mouseClick(editor->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
        QWidget *top = view->childAt(QPoint(220, 220));
        QVERIFY(top == cards[0] || cards[0]->isAncestorOf(top));
        auto *handle = cards[0]->findChild<QWidget *>("cardDragHandle");
        const QPoint previous = cards[0]->pos();
        QTest::mousePress(handle, Qt::LeftButton, Qt::NoModifier, QPoint(75, 10));
        QTest::mouseMove(handle, QPoint(125, 45));
        QTest::mouseRelease(handle, Qt::LeftButton, Qt::NoModifier, QPoint(125, 45));
        QVERIFY(cards[0]->pos() != previous);
        QVERIFY(view->rect().contains(cards[0]->geometry()));
        // A stale result from another screenshot may never change a visible card.
        auto stale = requests[0];
        stale["session"] = "previous-screenshot";
        stale["phase"] = "translation";
        stale["text"] = "STALE";
        view->receiveRegion(stale);
        QCOMPARE(editor->toPlainText(), "Result 1");
        // Changing one target creates a new request and ignores its old response.
        auto *target = cards[0]->findChild<QComboBox *>("snapshotTargetLanguage");
        target->setCurrentIndex(target->findData("de"));
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        QCOMPARE(sent["target"].toString(), "de");
        QVERIFY(sent["id"].toInt() != requests[0]["id"].toInt());
        stale = requests[0];
        stale["phase"] = "translation";
        stale["text"] = "OLD TARGET";
        view->receiveRegion(stale);
        QVERIFY(editor->toPlainText().isEmpty());
        named(cards[1], "Close this translation")->click();
        QCOMPARE(sent["type"].toString(), "snapshot_cancel_region");
        QCOMPARE(sent["id"], requests[1]["id"]);
        QVERIFY(cards[0]->isVisible());
        QVERIFY(cards[2]->isVisible());
        // Escape must work even when an embedded text editor has focus.
        editor->setFocus();
        messages.clear();
        QTest::keyClick(editor, Qt::Key_Escape);
        QVERIFY(!view->isVisible());
        QVERIFY(std::any_of(messages.begin(), messages.end(), [session](auto v) {
            return v["type"] == "snapshot_end" && v["session"] == session;
        }));
    }
    void multiple_regions_before_ocr_keep_independent_crops_and_errors() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, true, [](QImage, QPoint) {
            QFAIL("Multiple selections must not replace the full-screen OCR request");
        });
        QTest::qWait(30);
        QList<QJsonObject> requests;
        QStringList files;
        for (int i = 0; i < 3; ++i) {
            QTest::mousePress(view, Qt::LeftButton, Qt::ShiftModifier, QPoint(90, 160 + i * 100));
            QTest::mouseRelease(view, Qt::LeftButton, Qt::ShiftModifier,
                                QPoint(190, 180 + i * 100));
            QCOMPARE(sent["type"].toString(), "snapshot_request");
            requests.append(sent);
            files.append(sent["path"].toString());
            QVERIFY(QFile::exists(files.last()));
        }
        QCOMPARE(QSet<QString>(files.begin(), files.end()).size(), 3);
        auto source = requests[1];
        source["phase"] = "source";
        source["text"] = "Second region";
        source["words"] =
            QJsonArray{QJsonObject{{"x", 90}, {"y", 260}, {"width", 100}, {"height", 20}}};
        view->receiveRegion(source);
        QCOMPARE(QApplication::clipboard()->text(), "Second region");
        auto *second = view->findChild<QWidget *>("snapshotCard2");
        QCOMPARE(second->accessibleDescription(), "Second region");
        auto error = requests[0];
        error["phase"] = "error";
        error["text"] = "Provider is offline";
        view->receiveRegion(error);
        auto *first = view->findChild<QWidget *>("snapshotCard1");
        QVERIFY(named(first, "Retry")->isVisible());
        QVERIFY(second->findChild<QPlainTextEdit *>()->toPlainText().isEmpty());
        named(first, "Retry")->click();
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        QCOMPARE(sent["path"], requests[0]["path"]);
        // A late full-screen OCR result must neither close the scene nor submit a fourth card.
        view->setWords({QJsonObject{
            {"x", 90}, {"y", 160}, {"width", 100}, {"height", 20}, {"text", "Full screen"}}});
        QVERIFY(view->isVisible());
        QVERIFY(!view->findChild<QWidget *>("snapshotCard4"));
        view->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        for (const auto &path : files)
            QVERIFY(!QFile::exists(path));
    }
    void quick_translation_dismisses_when_another_window_is_activated() {
        bool dismissed = false;
        QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [&] { dismissed = true; });
        popup.begin(defaults());
        QTest::qWait(160);
        QWidget other;
        other.show();
        other.activateWindow();
        QTRY_VERIFY_WITH_TIMEOUT(dismissed, 1000);
        QVERIFY(!popup.isVisible());
    }
    void quick_translation_uses_tool_window_and_expands_explicitly() {
        QWidget owner;
        bool expanded = false, dismissed = false;
        QuickPopup popup(
            &owner, [&] { expanded = true; }, [](QString, QString) {}, [&] { dismissed = true; });
        popup.begin(defaults());
        popup.display({{"text", "Hola"}, {"source", "en"}, {"target", "es"}});
        QCOMPARE(popup.windowType(), Qt::Tool);
        QVERIFY(!owner.isVisible());
        named(&popup, "Open full translator")->click();
        QVERIFY(expanded);
        QVERIFY(!popup.isVisible());
        QVERIFY(!dismissed);
        popup.begin(defaults());
        named(&popup, "Dismiss translation")->click();
        QVERIFY(dismissed);
        QVERIFY(!popup.isVisible());
    }
    static QJsonObject lastSent(const QString &type) {
        for (auto it = messages.crbegin(); it != messages.crend(); ++it)
            if ((*it)["type"].toString() == type)
                return *it;
        return {};
    }
    // Look up a word: the popup opens with a field. The transcription follows the typing; the
    // word is sent for translation, and said, only with Enter. Another word clears the answer
    // for the one before, and a late answer for it is ignored.
    void look_up_a_word_types_hears_and_translates_it_in_the_popup() {
        auto config = defaults();
        config["popup_mode"] = true;
        Window window(config, true);
        window.receive({{"type", "pronounce_engines"}, {"available", true}});
        window.receive({{"type", "look_up_word"}});
        auto *field = window.findChild<QLineEdit *>("quickLookup");
        auto *answer = window.findChild<QPlainTextEdit *>("quickTranslation");
        QVERIFY(field && answer);
        QVERIFY(field->isVisible());
        QVERIFY(!window.isVisible());
        QVERIFY(QTest::qWaitForWindowExposed(field->window()));
        // The place of the word row is kept free, so typing and deleting move nothing.
        const auto answerPlace = answer->geometry();
        const auto popupSize = field->window()->size();
        messages.clear();
        QTest::keyClicks(field, "u");
        QCOMPARE(answer->geometry(), answerPlace);
        QTest::keyClick(field, Qt::Key_Backspace);
        QCOMPARE(answer->geometry(), answerPlace);
        QTest::keyClicks(field, "ubiquitous");
        QCOMPARE(answer->geometry(), answerPlace);
        QCOMPARE(field->window()->size(), popupSize);
        QTRY_COMPARE(lastSent("pronounce_describe")["text"].toString(), QString("ubiquitous"));
        QVERIFY(lastSent("translate").isEmpty());
        QTest::keyClick(field, Qt::Key_Return);
        const auto request = lastSent("translate");
        QCOMPARE(request["text"].toString(), QString("ubiquitous"));
        QVERIFY(request["request_id"].toString().startsWith("lookup-"));
        QCOMPARE(lastSent("pronounce_speak")["text"].toString(), QString("ubiquitous"));
        const QJsonObject translation{{"type", "translation"},
                                      {"request_id", request["request_id"]},
                                      {"text", "omnipresente"},
                                      {"source", "en"},
                                      {"target", "es"}};
        window.receive(translation);
        QCOMPARE(answer->toPlainText(), QString("omnipresente"));
        // Enter again says the word once more, without a second request.
        messages.clear();
        QTest::keyClick(field, Qt::Key_Return);
        QVERIFY(lastSent("translate").isEmpty());
        QVERIFY(!lastSent("pronounce_speak").isEmpty());
        QTest::keyClicks(field, "x");
        QVERIFY(answer->toPlainText().isEmpty());
        window.receive(translation);
        QVERIFY(answer->toPlainText().isEmpty());
        // The shortcut pressed again is ready for the next word.
        window.receive({{"type", "look_up_word"}});
        QCOMPARE(field->selectedText(), QString("ubiquitousx"));
        // A changed language before Enter sends nothing.
        messages.clear();
        auto *target = window.findChild<QComboBox *>("quickTargetLanguage");
        target->setCurrentIndex(target->findData("de"));
        emit target->activated(target->currentIndex());
        QVERIFY(lastSent("translate").isEmpty());
        // When no speech engine is available, Enter still translates without trying to speak.
        window.receive({{"type", "pronounce_engines"}, {"available", false}});
        messages.clear();
        QTest::keyClick(field, Qt::Key_Return);
        QCOMPARE(lastSent("translate")["text"].toString(), QString("ubiquitousx"));
        QVERIFY(lastSent("pronounce_speak").isEmpty());
        // Closing the popup stops the sound.
        named(field->window(), "Dismiss translation")->click();
        QVERIFY(!field->window()->isVisible());
    }
    void look_up_a_word_takes_one_from_the_command_line_and_uses_an_open_translator() {
        auto config = defaults();
        config["popup_mode"] = true;
        Window window(config, true);
        messages.clear();
        window.launch({{"_action", "look_up_word"}, {"_word", " take  off "}});
        QCOMPARE(lastSent("translate")["text"].toString(), QString("take off"));
        auto *field = window.findChild<QLineEdit *>("quickLookup");
        QCOMPARE(field->text(), QString("take off"));
        QVERIFY(field->isVisible());
        // A selection afterwards opens the popup without the field, with the row about it.
        window.receive(
            {{"type", "selected"}, {"text", "ubiquitous"}, {"request_id", "selection-1"}});
        QVERIFY(!field->isVisible());
        QVERIFY(field->window()->isVisible());
        QCOMPARE(lastSent("pronounce_describe")["text"].toString(), QString("ubiquitous"));
        // Nothing is kept free for the field any more.
        auto *popup = static_cast<QuickPopup *>(field->window());
        QuickPopup fresh(nullptr, [] {}, [](QString, QString) {}, [] {});
        fresh.begin(config, {"ubiquitous"}, nullptr, false);
        QCOMPARE(popup->height(), fresh.height());
        // The open translator has a field already.
        window.launch({{"_window", true}});
        QVERIFY(window.isVisible());
        messages.clear();
        window.receive({{"type", "look_up_word"}});
        QVERIFY(!field->window()->isVisible());
        QVERIFY(lastSent("translate").isEmpty());
        window.launch({{"_action", "look_up_word"}, {"_word", "thorough"}});
        QCOMPARE(lastSent("translate")["text"].toString(), QString("thorough"));
        QCOMPARE(window.findChild<QPlainTextEdit *>("sourceText")->toPlainText(),
                 QString("thorough"));
    }
    // Selecting a word inside a longer text turns the translator's word row to it, together with
    // the sentence it stands in.
    void a_word_selected_in_the_translator_keeps_its_sentence() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        const QString text = "It rains. Plastic is ubiquitous in the sea. It rains again.";
        source->setPlainText(text);
        messages.clear();
        auto cursor = source->textCursor();
        cursor.setPosition(int(text.indexOf("ubiquitous")));
        cursor.movePosition(QTextCursor::EndOfWord, QTextCursor::KeepAnchor);
        source->setTextCursor(cursor);
        QTRY_COMPARE(lastSent("pronounce_describe")["text"].toString(), QString("ubiquitous"));
        auto *save = [&]() -> QPushButton * {
            for (auto *button : window.findChildren<QPushButton *>("wordSave"))
                if (button->isVisible())
                    return button;
            return nullptr;
        }();
        QVERIFY(save);
        save->click();
        const auto word = lastSent("vocab_save")["word"].toObject();
        QCOMPARE(word["term"].toString(), QString("ubiquitous"));
        QCOMPARE(word["context"].toString(), QString("Plastic is ubiquitous in the sea."));
    }
    // The Save button that can be seen, and what it keeps when it is pressed.
    static QPushButton *visibleSave(QWidget *root) {
        for (auto *button : root->findChildren<QPushButton *>("wordSave"))
            if (button->isVisible())
                return button;
        return nullptr;
    }
    static QJsonObject savedWord(QWidget *root) {
        auto *save = visibleSave(root);
        if (!save)
            return {};
        messages.clear();
        save->click();
        return lastSent("vocab_save")["word"].toObject();
    }
    // An answer that arrives after the text was changed belongs to the word before. When that word
    // comes back, so does its translation.
    void a_word_is_not_saved_with_the_translation_of_another() {
        auto config = defaults();
        config["translate_as_you_type"] = false;
        Window window(config, true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QTRY_VERIFY(source->hasFocus());
        QTest::keyClicks(source, "run");
        named(&window, "Translate")->click();
        const auto request = lastSent("translate");
        QCOMPARE(request["text"].toString(), QString("run"));
        QTest::keyClicks(source, "ning");
        window.receive({{"type", "translation"},
                        {"request_id", request["request_id"]},
                        {"text", "correr"},
                        {"source", "en"},
                        {"target", "es"}});
        QTRY_VERIFY(visibleSave(&window));
        auto word = savedWord(&window);
        QCOMPARE(word["term"].toString(), QString("running"));
        QCOMPARE(word["translation"].toString(), QString());
        for (int i = 0; i < 4; ++i)
            QTest::keyClick(source, Qt::Key_Backspace);
        QTRY_VERIFY(visibleSave(&window));
        word = savedWord(&window);
        QCOMPARE(word["term"].toString(), QString("run"));
        QCOMPARE(word["translation"].toString(), QString("correr"));
        QCOMPARE(word["target"].toString(), QString("es"));
    }
    // Save, and the popup closes before the translation is there: closing it stops the request,
    // so the core is asked to bring the translation to the word.
    void a_word_saved_in_a_closing_popup_gets_its_translation() {
        auto config = defaults();
        config["popup_mode"] = true;
        config["last_target"] = "de";
        Window window(config, true);
        window.receive({{"type", "selected"}, {"text", "queue"}, {"request_id", "selection-1"}});
        auto *popup = window.findChild<QWidget *>("quickLookup")->window();
        QVERIFY(QTest::qWaitForWindowExposed(popup));
        QCOMPARE(savedWord(popup)["translation"].toString(), QString());
        window.receive({{"type", "vocab_word"},
                        {"id", lastSent("vocab_save")["id"]},
                        {"saved", true},
                        {"word_id", "queue"},
                        {"press", "queue"}});
        named(popup, "Dismiss translation")->click();
        QVERIFY(!popup->isVisible());
        QVERIFY(!lastSent("dismiss_popup").isEmpty());
        const auto asked = lastSent("vocab_complete");
        QCOMPARE(asked["word_id"].toString(), QString("queue"));
        QCOMPARE(asked["target"].toString(), QString("de"));
        // A word that was typed and never looked up is nobody's business but its owner's.
        window.receive({{"type", "look_up_word"}});
        QTest::keyClicks(window.findChild<QLineEdit *>("quickLookup"), "sea");
        QTRY_VERIFY(visibleSave(popup));
        QCOMPARE(savedWord(popup)["term"].toString(), QString("sea"));
        window.receive({{"type", "vocab_word"},
                        {"id", lastSent("vocab_save")["id"]},
                        {"saved", true},
                        {"word_id", "sea"},
                        {"press", "sea"}});
        named(popup, "Dismiss translation")->click();
        QVERIFY(lastSent("vocab_complete").isEmpty());
    }
    // The automatic target has one name in every picker: "Auto ·" and the language it resolves
    // to, in the interface language. The saved value stays "auto".
    void automatic_target_has_one_name_in_every_picker() {
        QCOMPARE(Languages::automaticTarget("en"), QString("Auto · English"));
        QCOMPARE(Languages::automaticTarget("ru"), QString("Auto · Russian"));
        // A tag the list does not name keeps its code; before the language is known, the
        // generic entry stands in.
        QCOMPARE(Languages::automaticTarget("pt-BR"), QString("Auto · PT-BR"));
        QCOMPARE(Languages::automaticTarget("auto"), QString("Auto · preferred language"));
        QCOMPARE(Languages::automaticTarget({}), QString("Auto · preferred language"));
        LanguagePicker picker(false);
        QCOMPARE(picker.itemText(0), Languages::automaticTarget({}));
        QCOMPARE(picker.itemData(0).toString(), QString("auto"));
        QCOMPARE(picker.value(), QString("auto"));
        // The translator names the preferred language from the start.
        auto config = defaults();
        config["preferred_language"] = "de";
        Window window(config, true);
        auto *target = window.findChildren<QComboBox *>("language").value(1);
        QVERIFY(target);
        QCOMPARE(target->itemText(0), QString("Auto · German"));
        QCOMPARE(languageValue(target), QString("auto"));
#ifdef RANSLATOR_BUNDLED_TRANSLATIONS
        QTranslator russian;
        QVERIFY(russian.load(":/i18n/ranslator_ru.qm"));
        QCoreApplication::installTranslator(&russian);
        const auto restore =
            qScopeGuard([&russian] { QCoreApplication::removeTranslator(&russian); });
        QCOMPARE(Languages::automaticTarget("en"), QString("Авто · Английский"));
        QCOMPARE(Languages::automaticTarget({}), QString("Авто · основной язык"));
#endif
    }
    // The popup states the route once, in its footer, with both languages whole, and its header
    // buttons look like what they do: arrows out to the corners read the translation full
    // screen, an application window opens the translator. RANSLATOR_TEST_QM runs it in another
    // interface language.
    void quick_popup_states_the_route_once_with_clear_buttons() {
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const auto restore =
            qScopeGuard([&catalog] { QCoreApplication::removeTranslator(&catalog); });
        auto config = defaults();
        config["preferred_language"] = "en";
        config["fallback_language"] = "zh";
        bool expanded = false;
        QuickPopup popup(nullptr, [&] { expanded = true; }, [](QString, QString) {}, [] {});
        popup.begin(config);
        QVERIFY(QTest::qWaitForWindowExposed(&popup));
        auto *caption = popup.findChild<QLabel *>("eyebrow");
        auto *source = popup.findChild<QComboBox *>("quickSourceLanguage");
        auto *target = popup.findChild<QComboBox *>("quickTargetLanguage");
        QVERIFY(caption && source && target);
        QCOMPARE(target->currentText(), Languages::automaticTarget("en"));
        // Into the preferred language, then text already in it into the fallback, whose name
        // is the longest here.
        const QList<QPair<QString, QString>> routes{{"zh", "en"}, {"en", "zh"}};
        for (const auto &[from, to] : routes) {
            popup.display({{"text", "Hello"}, {"source", from}, {"target", to}});
            QCoreApplication::processEvents();
            QCOMPARE(caption->text(), UiText::tr("TRANSLATION"));
            QVERIFY(caption->toolTip().isEmpty());
            QCOMPARE(source->currentText(), UiText::tr("Auto · %1").arg(from.toUpper()));
            QCOMPARE(target->currentText(), Languages::automaticTarget(to));
            QCOMPARE(languageValue(target), QString("auto"));
            for (auto *box : {source, target})
                QVERIFY2(showsWholeText(box), qPrintable(box->currentText()));
        }
        auto *reader = popup.findChild<QPushButton *>("quickReader");
        auto *open = popup.findChild<QPushButton *>("quickOpenTranslator");
        QVERIFY(reader && open);
        QCOMPARE(reader->property("glyph").toString(), QString("expand"));
        QCOMPARE(reader->accessibleName(), UiText::tr("Read translation full screen"));
        QCOMPARE(reader->toolTip(), reader->accessibleName());
        QCOMPARE(open->property("glyph").toString(), QString("window"));
        QCOMPARE(open->accessibleName(), UiText::tr("Open full translator"));
        QCOMPARE(open->toolTip(), open->accessibleName());
        reader->click();
        QVERIFY(popup.isReading());
        QCOMPARE(reader->property("glyph").toString(), QString("collapse"));
        QCOMPARE(reader->accessibleName(), UiText::tr("Return to translation widget"));
        QCOMPARE(reader->toolTip(), reader->accessibleName());
        reader->click();
        QVERIFY(!popup.isReading());
        QCOMPARE(reader->property("glyph").toString(), QString("expand"));
        open->click();
        QVERIFY(expanded);
        QVERIFY(!popup.isVisible());
    }
    // A Snapshot card's pickers show whole names as well: "Auto · DE → Auto · English".
    // RANSLATOR_TEST_QM runs it in another interface language.
    void snapshot_card_route_shows_whole_names() {
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        auto config = defaults();
        config["preferred_language"] = "en";
        Modes::Host host;
        host.config = [&config] { return config; };
        Modes::setHost(host);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Modes::setHost({});
        });
        QWidget surface;
        surface.resize(700, 500);
        SnapshotCard card(&surface, 1, QColor("#477edb"));
        surface.show();
        card.show();
        QVERIFY(QTest::qWaitForWindowExposed(&surface));
        auto *source = card.findChild<QComboBox *>("snapshotSourceLanguage");
        auto *target = card.findChild<QComboBox *>("snapshotTargetLanguage");
        QVERIFY(source && target);
        QCOMPARE(target->currentText(), Languages::automaticTarget("en"));
        card.display(
            {{"phase", "translation"}, {"text", "Hello"}, {"source", "de"}, {"target", "en"}});
        QCoreApplication::processEvents();
        QCOMPARE(source->currentText(), UiText::tr("Auto · %1").arg("DE"));
        QCOMPARE(target->currentText(), Languages::automaticTarget("en"));
        for (auto *box : {source, target})
            QVERIFY2(showsWholeText(box), qPrintable(box->currentText()));
    }
    void quick_popup_opens_beside_the_pointer_and_inside_the_screen() {
        const QRect area(0, 0, 1920, 1080);
        const QSize size(490, 280);
        // Room below: below and right of the pointer.
        auto position = Placement::popupPosition(area, size, {400, 300});
        QVERIFY(position.x() > 400 && position.y() > 300);
        // Near the bottom: above the pointer, so the selection stays visible.
        position = Placement::popupPosition(area, size, {400, 1000});
        QVERIFY(position.y() + size.height() <= 1000);
        // Near the right edge and on a second output: clamped to that output.
        const QRect second(1920, 0, 1280, 1024);
        position = Placement::popupPosition(second, size, {3190, 10});
        QVERIFY(second.contains(QRect(position, size)));
        position = Placement::fallbackPosition(second, size);
        QVERIFY(second.contains(QRect(position, size)));
        // The KWin script reports the pointer and output to this process's bus name.
        const auto script = Placement::pointerScript(":1.42", 7);
        QVERIFY(script.startsWith("callDBus(\":1.42\", \"/io/github/ranslator/Pointer\""));
        QVERIFY(script.contains("\"position\", 7, workspace.cursorPos.x, workspace.cursorPos.y"));
        QVERIFY(script.contains("workspace.activeScreen.name"));
        // Outside Plasma Wayland nothing is queried and the answer comes at once.
        bool answered = false, found = true;
        Placement::queryPointer(qApp, [&](bool ok, QPoint, QString) {
            answered = true;
            found = ok;
        });
        QVERIFY(answered);
        QVERIFY(!found);
        QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [] {});
        QVERIFY(!Placement::isLayerShell(&popup));
        // The popup asks for a layer surface only when it is about to be shown, not when the
        // translator builds it at startup; a child widget is refused and stays non-native,
        // because a native child would become a Wayland subsurface.
        QVERIFY(!popup.property("layerShellCandidate").toBool());
        QVERIFY(!popup.testAttribute(Qt::WA_WState_Created));
        popup.prepareLayerShell();
        QVERIFY(popup.property("layerShellCandidate").toBool());
        QWidget parent;
        auto *child = new QWidget(&parent);
        QVERIFY(!Placement::useLayerShell(child));
        QVERIFY(!child->property("layerShellCandidate").toBool());
        QVERIFY(!child->testAttribute(Qt::WA_NativeWindow));
    }
    // On Wayland a native child widget draws as its own opaque rectangle over the translucent
    // translator. Giving the popup its native window (as showing it at the pointer does) must
    // leave the translator's own widgets alone.
    void showing_the_popup_keeps_the_translator_widgets_non_native() {
        auto config = defaults();
        config["popup_mode"] = true;
        Window window(config, true);
        auto *popup = window.findChild<QPlainTextEdit *>("quickTranslation")->window();
        QVERIFY(popup != &window);
        popup->winId();
        QVERIFY(popup->testAttribute(Qt::WA_NativeWindow));
        const auto children = window.findChildren<QWidget *>(Qt::FindDirectChildrenOnly);
        QVERIFY(!children.isEmpty());
        for (auto *child : children)
            if (!child->isWindow())
                QVERIFY2(!child->testAttribute(Qt::WA_NativeWindow),
                         qPrintable(child->metaObject()->className()));
    }
    void quick_popup_grows_away_from_the_pointer_and_stays_on_screen() {
        const QRect area(0, 0, 1600, 1000);
        const QSize small(450, 220), large(450, 440);
        // Opened above the pointer: the bottom edge stays put, so it grows upward.
        QPoint pointer(800, 900);
        auto placed = Placement::popupPosition(area, small, pointer);
        auto grown = Placement::grownPosition(area, QRect(placed, small), large, pointer, true);
        QCOMPARE(grown.y() + large.height(), placed.y() + small.height());
        QVERIFY(grown.y() + large.height() <= pointer.y());
        // Shrinking keeps that edge too.
        auto shrunk = Placement::grownPosition(area, QRect(grown, large), small, pointer, true);
        QCOMPARE(shrunk, placed);
        // Below the pointer with room to grow: the top edge stays put.
        pointer = {300, 120};
        placed = Placement::popupPosition(area, small, pointer);
        QCOMPARE(Placement::grownPosition(area, QRect(placed, small), large, pointer, true),
                 placed);
        // Below it without room: above the pointer instead of covering the selection.
        pointer = {300, 640};
        placed = Placement::popupPosition(area, small, pointer);
        QVERIFY(placed.y() > pointer.y());
        grown = Placement::grownPosition(area, QRect(placed, small), large, pointer, true);
        QVERIFY(grown.y() + large.height() <= pointer.y());
        // No room either way, or no pointer: kept inside the screen.
        const QSize huge(450, 990);
        grown = Placement::grownPosition(area, QRect(placed, small), huge, pointer, true);
        QVERIFY(area.contains(QRect(grown, huge)));
        grown = Placement::grownPosition(area, QRect({1300, 900}, small), large, {}, false);
        QVERIFY(area.contains(QRect(grown, large)));
        QCOMPARE(grown.x(), 1150);

        // The popup applies it when a long translation arrives after it was placed (X11 and
        // other platforms where it can be moved).
        QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [] {});
        auto *screen = QGuiApplication::primaryScreen();
        const auto available = screen->availableGeometry();
        pointer = {available.left() + 100, available.bottom() - 20};
        popup.showPrepared(screen, pointer);
        QVERIFY(popup.geometry().bottom() < pointer.y());
        const int bottom = popup.geometry().bottom(), before = popup.height();
        popup.display({{"text", QString("A long synthetic line of text. ").repeated(40)},
                       {"source", "en"},
                       {"target", "es"}});
        QVERIFY(popup.height() > before);
        QCOMPARE(popup.geometry().bottom(), bottom);
        QVERIFY(available.contains(popup.geometry()));
    }
    void tray_click_toggles_the_translator_and_middle_click_starts_snapshot() {
        Window window(defaults(), true);
        QVERIFY(!window.isVisible());
        window.trayActivated(QSystemTrayIcon::Trigger);
        QVERIFY(window.isVisible());
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        QTRY_VERIFY(window.isActiveWindow());
        window.trayActivated(QSystemTrayIcon::Trigger);
        QVERIFY(!window.isVisible());
        window.trayActivated(QSystemTrayIcon::Trigger);
        QVERIFY(window.isVisible());
        window.trayActivated(QSystemTrayIcon::MiddleClick);
        QCOMPARE(sent["type"].toString(), QString("action"));
        QCOMPARE(sent["action"].toString(), QString("snapshot"));
        // The tray menu offers the clipboard and every enabled mode.
        auto *tray = window.findChild<QSystemTrayIcon *>();
        QVERIFY(tray && tray->contextMenu());
        QVERIFY(tray->contextMenu()->findChild<QAction *>("trayClipboard"));
        QVERIFY(tray->contextMenu()->findChild<QAction *>("trayMode_dictate"));
        // The tray lists the capture modes first, each with its shortcut.
        auto config = defaults();
        config["screen_translate"] = QJsonObject{{"sequence", "Ctrl+Alt+E"}, {"taps", 1}};
        config["visual_search"] = QJsonObject{{"sequence", "Ctrl+Alt+F"}, {"taps", 1}};
        window.receive({{"type", "config_saved"}, {"config", config}});
        emit tray->contextMenu()->aboutToShow();
        QList<QAction *> entries;
        for (auto *entry : tray->contextMenu()->actions())
            if (!entry->isSeparator())
                entries << entry;
        QCOMPARE(entries.at(1)->objectName(), QString("trayHistory"));
        QCOMPARE(entries.at(2)->objectName(), QString("trayMode_snapshot"));
        QCOMPARE(entries.at(3)->objectName(), QString("trayMode_screen_translate"));
        QCOMPARE(entries.at(4)->objectName(), QString("trayMode_visual_search"));
        // Back to search results shows only while Search area results stepped aside.
        QVERIFY(!tray->contextMenu()->findChild<QAction *>("trayResumeSearch")->isVisible());
        QVERIFY(entries.at(3)->text().startsWith("Translate screen\t"));
        QVERIFY(entries.at(3)->text().endsWith("Ctrl+Alt+E"));
        QVERIFY(entries.at(2)->text().endsWith("Ctrl+Alt+O"));
        QVERIFY(!entries.at(3)->icon().isNull());
        // The action bar shows the capture modes as labeled buttons; ⋯ keeps the rest.
        auto *more = window.findChild<QPushButton *>("moreActions");
        QVERIFY(more);
        auto *menu = more->findChild<QMenu *>("moreActionsMenu");
        QVERIFY(menu);
        QVERIFY(!menu->findChild<QAction *>("moreMode_screen_translate"));
        QVERIFY(!menu->findChild<QAction *>("moreMode_visual_search"));
        QVERIFY(menu->findChild<QAction *>("moreMode_dictate"));
        QVERIFY(menu->findChild<QAction *>("moreClipboard"));
        window.resize(760, 640);
        QCoreApplication::processEvents();
        const QList<std::tuple<QString, QString, QString>> buttons{
            {"actionSnapshot", "snapshot", "Ctrl+Alt+O"},
            {"actionScreenTranslate", "screen_translate", "Ctrl+Alt+E"},
            {"actionVisualSearch", "visual_search", "Ctrl+Alt+F"}};
        for (const auto &[name, mode, keys] : buttons) {
            auto *button = window.findChild<QPushButton *>(name);
            QVERIFY2(button && button->isVisible(), qPrintable(name));
            QVERIFY2(!button->text().isEmpty(), qPrintable(name));
            QVERIFY2(button->toolTip().endsWith(keys), qPrintable(button->toolTip()));
            button->click();
            QCOMPARE(sent["action"].toString(), mode);
        }
        QCOMPARE(window.findChild<QPushButton *>("actionScreenTranslate")->text(),
                 QString("Translate screen"));
        QVERIFY(window.findChild<QPushButton *>("actionScreenTranslate")
                    ->toolTip()
                    .contains("Ctrl+Alt+E"));
        // Narrow windows keep every action, as a glyph with its tooltip.
        window.resize(380, 640);
        QCoreApplication::processEvents();
        auto *bar = window.findChild<QWidget *>("actionBar");
        QVERIFY(bar);
        for (auto *button : bar->findChildren<QPushButton *>()) {
            QVERIFY2(button->isVisible(), qPrintable(button->accessibleName()));
            QVERIFY2(button->geometry().right() <= bar->width(),
                     qPrintable(button->accessibleName()));
            QVERIFY(!button->toolTip().isEmpty());
        }
        QVERIFY(named(&window, "Translate next selection")->text().isEmpty());
        window.resize(760, 640);
        QCoreApplication::processEvents();
        // Turned-off modes leave the bar and the tray.
        auto modes = config["modes"].toObject();
        modes["visual_search"] = QJsonObject{{"enabled", false}};
        config["modes"] = modes;
        window.receive({{"type", "config_saved"}, {"config", config}});
        QVERIFY(window.findChild<QPushButton *>("actionScreenTranslate")->isVisible());
        QVERIFY(!window.findChild<QPushButton *>("actionVisualSearch")->isVisible());
        emit tray->contextMenu()->aboutToShow();
        QVERIFY(!tray->contextMenu()->findChild<QAction *>("trayMode_visual_search")->isVisible());
        QVERIFY(!tray->contextMenu()->findChild<QAction *>("trayMode_scan_qr")->isVisible());
        QVERIFY(
            tray->contextMenu()->findChild<QAction *>("trayMode_screen_translate")->isVisible());
        auto *snapshot = named(&window, "Snapshot");
        QVERIFY(snapshot && !snapshot->property("segment").toBool());
        if (const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
            !directory.isEmpty()) {
            modes["visual_search"] = QJsonObject{{"enabled", true}};
            config["modes"] = modes;
            window.receive({{"type", "config_saved"}, {"config", config}});
            for (const int width : {564, 760, 420}) {
                window.resize(width, 640);
                QCoreApplication::processEvents();
                Design::preview(&window).save(
                    QString("%1/action-bar-%2.png").arg(directory).arg(width));
            }
        }
    }
    void window_and_clipboard_shortcuts_can_be_recorded_and_act_like_the_tray() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Shortcuts")->click();
        for (const auto *id : {"show_window", "translate_clipboard"}) {
            auto *recorder = dynamic_cast<ShortcutRecorder *>(
                dialog->findChild<QPushButton *>(QString("shortcut_%1").arg(id)));
            QVERIFY(recorder);
            // Unbound until chosen, and can be turned off again once set.
            QCOMPARE(recorder->sequence(), QString());
            auto *turnOff = dialog->findChild<QPushButton *>(QString("shortcutClear_%1").arg(id));
            QVERIFY(turnOff && !turnOff->isEnabled());
        }
        auto *show = dynamic_cast<ShortcutRecorder *>(
            dialog->findChild<QPushButton *>("shortcut_show_window"));
        show->setSequence("Meta+Alt+T");
        // Every action can be turned off, including the original three.
        for (const auto *id : {"once", "continuous", "snapshot"}) {
            auto *turnOff = dialog->findChild<QPushButton *>(QString("shortcutClear_%1").arg(id));
            QVERIFY(turnOff && turnOff->isVisibleTo(dialog) && turnOff->isEnabled());
            turnOff->click();
        }
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        auto saved = sent["config"].toObject();
        QCOMPARE(saved["show_window"].toObject()["sequence"].toString(), QString("Meta+Alt+T"));
        QCOMPARE(saved["translate_clipboard"].toObject()["sequence"].toString(), QString());
        for (const auto *id : {"once", "continuous", "snapshot"})
            QCOMPARE(saved[id].toObject()["sequence"].toString(), QString());
        // Reset to defaults restores every default chord and a single press.
        auto *taps = dialog->findChild<QSpinBox *>("shortcutTaps_snapshot");
        taps->setValue(3);
        dialog->findChild<QPushButton *>("shortcutsReset")->click();
        QCOMPARE(show->sequence(), QString());
        QCOMPARE(taps->value(), 1);
        QVERIFY(dialog->findChild<QPushButton *>("shortcutClear_once")->isEnabled());
        QVERIFY(!dialog->findChild<QPushButton *>("shortcutClear_show_window")->isEnabled());
        named(dialog, "Save")->click();
        saved = sent["config"].toObject();
        for (const auto &id : shortcutActions)
            QCOMPARE(saved[id].toObject()["sequence"].toString(), defaultShortcut(id));
        QCOMPARE(saved["once"].toObject()["sequence"].toString(), QString("Ctrl+Alt+R"));
        QCOMPARE(saved["scan_qr"].toObject()["sequence"].toString(), QString("Ctrl+Alt+Q"));
        dialog->close();
        // With both selection shortcuts off, the status line names no missing key.
        auto unbound = defaults();
        unbound["translate_selection"] = QJsonObject{{"sequence", ""}, {"taps", 1}};
        unbound["once"] = QJsonObject{{"sequence", ""}, {"taps", 1}};
        QCOMPARE(Window(unbound, true).findChild<QLabel *>("status")->text(), QString("Ready"));
        // The backend answers a pressed shortcut with the action; it toggles like a tray click.
        window.hide();
        window.receive({{"type", "show_window"}});
        QVERIFY(window.isVisible());
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        QTRY_VERIFY(window.isActiveWindow());
        QTRY_VERIFY(QApplication::focusWidget() &&
                    QApplication::focusWidget()->objectName() == "sourceText");
        window.receive({{"type", "show_window"}});
        QVERIFY(!window.isVisible());
        // Translate clipboard sends the same request as the menu item.
        QApplication::clipboard()->setText("Clipboard words");
        auto *more = window.findChild<QPushButton *>("moreActions");
        auto *menu = more->findChild<QMenu *>("moreActionsMenu");
        emit menu->aboutToShow();
        messages.clear();
        menu->findChild<QAction *>("moreClipboard")->trigger();
        QTRY_VERIFY(!messages.isEmpty());
        const auto fromMenu = messages;
        window.hide();
        messages.clear();
        window.receive({{"type", "translate_clipboard"}});
        QVERIFY(window.isVisible());
        QTRY_COMPARE(messages.size(), fromMenu.size());
        for (int i = 0; i < messages.size(); ++i) {
            auto expected = fromMenu[i], actual = messages[i];
            // Each request carries its own ID.
            expected.remove("request_id");
            actual.remove("request_id");
            QCOMPARE(actual, expected);
        }
        QCOMPARE(messages.last()["text"].toString(), QString("Clipboard words"));
    }
    void welcome_card_lists_shortcuts_and_is_remembered_once_dismissed() {
        auto config = defaults();
        // A settings file without the flag belongs to an existing user.
        QVERIFY(!Window(config, true).welcomeDue());
        config["welcome_shown"] = false;
        config["snapshot"] = QJsonObject{{"sequence", "Ctrl+Alt+O"}, {"taps", 1}};
        config["dictate"] = QJsonObject{{"sequence", ""}, {"taps", 1}};
        config["provider"] = "auto";
        Window window(config, true);
        QVERIFY(window.welcomeDue());
        window.showWelcome();
        auto *card = window.findChild<QDialog *>("welcome");
        QVERIFY(card);
        QStringList keys;
        for (auto *keycap : card->findChildren<QLabel *>("keycap"))
            keys.append(keycap->text());
        QVERIFY(keys.contains(shortcutLabel("Ctrl+Alt+O")));
        // Rows without a shortcut (Dictate has no default) offer to set one instead.
        const auto unset = card->findChildren<QPushButton *>("welcomeSetShortcut");
        QVERIFY(!unset.isEmpty());
        QCOMPARE(keys.size() + unset.size(), 6);
        auto *privacy = card->findChild<QLabel *>("welcomePrivacy");
        QVERIFY(privacy && privacy->text().contains("MyMemory"));
        const auto start = messages.size();
        named(card, "Got it")->click();
        QVERIFY(!window.welcomeDue());
        bool remembered = false;
        for (const auto &message : messages.mid(start))
            remembered |= message["type"] == "ui_state" && message["welcome_shown"].toBool();
        QVERIFY(remembered);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!window.findChild<QDialog *>("welcome"));
        // "Translation settings" opens Settings on the Translation page.
        config["welcome_shown"] = false;
        Window other(config, true);
        other.showWelcome();
        named(other.findChild<QDialog *>("welcome"), "Translation settings")->click();
        auto *pages = other.findChild<QStackedWidget *>("settingsPages");
        QVERIFY(pages);
        QCOMPARE(pages->currentIndex(), 1);
        // "Set shortcut…" opens Settings on the Shortcuts page.
        config["welcome_shown"] = false;
        Window third(config, true);
        third.showWelcome();
        third.findChild<QDialog *>("welcome")
            ->findChild<QPushButton *>("welcomeSetShortcut")
            ->click();
        pages = third.findChild<QStackedWidget *>("settingsPages");
        QVERIFY(pages);
        QCOMPARE(pages->currentIndex(), 2);
    }
    void hand_picked_target_is_remembered_for_selections_and_offered_as_chips() {
        auto config = defaults();
        config["preferred_language"] = "en";
        config["fallback_language"] = "es";
        Window window(config, true);
        auto *target = window.findChildren<QComboBox *>("language").value(1);
        QVERIFY(target);
        QCOMPARE(languageValue(target), QString("auto"));
        auto chipCodes = [&] {
            QStringList codes;
            for (auto *chip : window.findChildren<QPushButton *>("targetChip"))
                if (chip->isVisible() || !window.isVisible())
                    codes.append(chip->property("language").toString());
            return codes;
        };
        QCOMPARE(chipCodes(), QStringList({"en", "es"}));
        // Choosing in the picker is remembered, sent to the controller and offered as a chip.
        auto *picker = qobject_cast<LanguagePicker *>(target);
        picker->setValue("de");
        emit picker->activated(picker->currentIndex());
        QCOMPARE(sent["type"].toString(), QString("ui_state"));
        QCOMPARE(sent["last_target"].toString(), QString("de"));
        QCOMPARE(sent["recent_targets"].toArray().first().toString(), QString("de"));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(chipCodes(), QStringList({"de", "en", "es"}));
        // A new selection keeps the chosen target instead of resetting to Auto.
        window.receive({{"type", "selected"}, {"text", "Synthetic"}, {"request_id", "s1"}});
        QCOMPARE(languageValue(target), QString("de"));
        // A chip translates into its language at once and stays in place.
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        source->setPlainText("Synthetic text");
        QPushButton *spanish = nullptr;
        for (auto *chip : window.findChildren<QPushButton *>("targetChip"))
            if (chip->property("language") == "es")
                spanish = chip;
        QVERIFY(spanish);
        spanish->click();
        QCOMPARE(languageValue(target), QString("es"));
        QCOMPARE(sent["type"].toString(), QString("translate"));
        QCOMPARE(sent["target"].toString(), QString("es"));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(chipCodes(), QStringList({"de", "en", "es"}));
        // After a restart the remembered target and chips come back from the settings.
        config["last_target"] = "es";
        config["recent_targets"] = QJsonArray{"de", "fr"};
        Window restarted(config, true);
        QCOMPARE(languageValue(restarted.findChildren<QComboBox *>("language").value(1)),
                 QString("es"));
        QStringList restored;
        for (auto *chip : restarted.findChildren<QPushButton *>("targetChip"))
            restored.append(chip->property("language").toString());
        QCOMPARE(restored, QStringList({"de", "fr", "en"}));
        // The quick popup opens with the remembered target too.
        QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [] {});
        popup.begin(config, {}, nullptr, false);
        QCOMPARE(languageValue(popup.findChild<QComboBox *>("quickTargetLanguage")), QString("es"));
    }
    // German text selected while German is the remembered target is translated into the
    // automatic target. The pickers then show that target, so the next edit does not ask for
    // German into German; the remembered target itself stays for later selections.
    // BEGIN window size tests
    void translator_window_maximizes_from_its_button_and_header() {
        Window window(defaults(), true);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *button = window.findChild<QPushButton *>("maximizeWindow");
        QVERIFY(button);
        QCOMPARE(button->accessibleName(), QString("Maximize window"));
        QCOMPARE(button->property("glyph").toString(), QString("maximize"));
        QCOMPARE(window.layout()->contentsMargins().top(), 42);
        button->click();
        QTRY_VERIFY(window.isMaximized());
        QCOMPARE(button->property("glyph").toString(), QString("restore"));
        QCOMPARE(button->accessibleName(), QString("Restore window size"));
        // Edge-to-edge glass: no shadow canvas around the content.
        QCOMPARE(window.layout()->contentsMargins().top(), 22);
        button->click();
        QTRY_VERIFY(!window.isMaximized());
        QCOMPARE(button->property("glyph").toString(), QString("maximize"));
        QCOMPARE(window.layout()->contentsMargins().top(), 42);
        // A double click on the header toggles too; one on the language bar does not.
        const auto header = [&] { return QPoint(window.width() / 3, 56); };
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QTest::mouseDClick(&window, Qt::LeftButton, {}, header());
        QTRY_VERIFY(window.isMaximized());
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QTest::mouseDClick(&window, Qt::LeftButton, {}, header());
        QTRY_VERIFY(!window.isMaximized());
        QTRY_COMPARE(window.layout()->contentsMargins().top(), 42);
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        window.layout()->activate();
        auto *language = window.findChildren<QComboBox *>("language").value(0);
        QVERIFY(language);
        const auto bar = language->parentWidget()->geometry();
        QTest::mouseDClick(&window, Qt::LeftButton, {}, QPoint(bar.left() + 4, bar.center().y()));
        QTest::qWait(30);
        QVERIFY(!window.isMaximized());
    }
    static QString longParagraph() {
        QString paragraph;
        for (int i = 0; i < 24; ++i)
            paragraph += "A long sentence that keeps going and wraps across the pane. ";
        return paragraph;
    }
    static QJsonObject lastTranslationRequest() {
        for (auto message = messages.crbegin(); message != messages.crend(); ++message)
            if ((*message)["type"] == "translate")
                return *message;
        return {};
    }
    // Answers the translator's latest request as the backend would.
    static void answer(Window &window, const QString &text, const QString &target = "es") {
        window.receive({{"type", "translation"},
                        {"text", text},
                        {"source", "en"},
                        {"target", target},
                        {"request_id", lastTranslationRequest()["request_id"]}});
    }
    // A translator on a stand-in 1920×1080 screen with its text field focused, as after a
    // shortcut opened it.
    static bool openForText(Window &window) {
        window.setProperty("availableArea", QRect(0, 0, 1920, 1080));
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        if (!QTest::qWaitForWindowExposed(&window))
            return false;
        window.move(100, 100);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        return QTest::qWaitFor([source] { return source->hasFocus(); });
    }
    // Replaces the whole text field in one edit, as a paste over a selection does, and answers
    // the translation that starts.
    static void replaceText(Window &window, const QString &text, const QString &translation) {
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        source->setFocus();
        QTRY_VERIFY(source->hasFocus());
        const int before = countTranslations();
        source->selectAll();
        source->insertPlainText(text);
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), before + 1, 2000);
        answer(window, translation);
    }
    void long_text_grows_the_translator_within_the_screen() {
        // Never shorter than now, never past 85% of the free height.
        QCOMPARE(Window::grownHeight(720, 600, 1000), 720);
        QCOMPARE(Window::grownHeight(720, 800, 1000), 800);
        QCOMPARE(Window::grownHeight(720, 2000, 1000), 850);
        QCOMPARE(Window::grownHeight(900, 1200, 1000), 900);
        Window window(defaults(), true);
        const QRect screen(0, 0, 1920, 1080);
        window.setProperty("availableArea", screen);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.move(100, 500);
        const int before = window.height();
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *result = window.findChild<QPlainTextEdit *>("translation");
        QVERIFY(source && result);
        const auto paragraph = longParagraph();
        source->setPlainText(paragraph);
        result->setPlainText(paragraph);
        // A long result reads in the smaller face; the window grows, inside the screen.
        QVERIFY(result->property("long").toBool());
        QTRY_VERIFY(window.height() > before);
        QCOMPARE(window.height(), screen.height() * 85 / 100);
        // The platform reports the move a little later than the resize.
        QTRY_VERIFY(window.geometry().bottom() <= screen.bottom());
        QVERIFY(window.geometry().top() >= screen.top());
        // Clear returns to the earlier height at once.
        named(&window, "Clear text")->click();
        QCOMPARE(window.height(), before);
        // A maximized window is not resized by its text.
        window.showMaximized();
        QTRY_VERIFY(window.isMaximized());
        QTest::qWait(50);
        const auto maximized = window.size();
        result->setPlainText(paragraph);
        QTest::qWait(250);
        QCOMPARE(window.size(), maximized);
        source->setPlainText("Short");
        result->setPlainText("Corto");
        QTest::qWait(250);
        QCOMPARE(window.size(), maximized);
        window.showNormal();
    }
    void shorter_text_returns_the_translator_to_its_earlier_height() {
        // What the text needs, never below the base; small steps wait unless they reach it.
        QCOMPARE(Window::shrunkHeight(918, 500, 720), 720);
        QCOMPARE(Window::shrunkHeight(918, 800, 720), 800);
        QCOMPARE(Window::shrunkHeight(918, 880, 720), 918);
        QCOMPARE(Window::shrunkHeight(750, 600, 720), 720);
        QCOMPARE(Window::shrunkHeight(720, 600, 720), 720);
        auto config = defaults();
        config["popup_mode"] = false;
        Window window(config, true);
        QVERIFY(openForText(window));
        const int base = window.height();
        messages.clear();
        // A long text pasted in translates at once; its long result makes the window taller.
        replaceText(window, longParagraph(), longParagraph());
        QTRY_VERIFY(window.height() > base);
        const int grown = window.height();
        // A new selection replaces it with a short text. While its translation is on the way
        // the window keeps its height, so it does not shrink and then grow back.
        window.receive(
            {{"type", "selected"}, {"text", "Good morning"}, {"request_id", "selection-short"}});
        QTest::qWait(400);
        QCOMPARE(window.height(), grown);
        window.receive({{"type", "translation"},
                        {"text", "Buenos días"},
                        {"source", "en"},
                        {"target", "es"},
                        {"request_id", "selection-short"}});
        QTRY_COMPARE(window.height(), base);
        // A short text pasted over a long one, too; until its translation arrives the long
        // result is still shown, and the window still holds it.
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        replaceText(window, longParagraph(), longParagraph());
        QTRY_VERIFY(window.height() > base);
        const int regrown = window.height();
        source->selectAll();
        source->insertPlainText("Hello");
        QTRY_COMPARE_WITH_TIMEOUT(lastTranslationRequest()["text"].toString(), QString("Hello"),
                                  2000);
        QTest::qWait(300);
        QCOMPARE(window.height(), regrown);
        answer(window, "Hola");
        QTRY_COMPARE(window.height(), base);
        // Text replaced while the window is hidden, as a selection shown in the popup is, fits
        // once the window opens again.
        replaceText(window, longParagraph(), longParagraph());
        QTRY_VERIFY(window.height() > base);
        const int hidden = window.height();
        window.hide();
        source->clearFocus();
        source->setPlainText("Good night");
        window.findChild<QPlainTextEdit *>("translation")->setPlainText("Buenas noches");
        QTest::qWait(300);
        QCOMPARE(window.height(), hidden);
        window.show();
        QTRY_COMPARE(window.height(), base);
    }
    void translator_height_set_by_hand_is_the_new_floor() {
        Window window(defaults(), true);
        QVERIFY(openForText(window));
        const int base = window.height();
        messages.clear();
        replaceText(window, longParagraph(), longParagraph());
        QTRY_VERIFY(window.height() > base);
        // Dragged shorter, but still taller than it was: that height is the new base.
        const int byHand = base + 100;
        window.resize(window.width(), byHand);
        QCOMPARE(window.height(), byHand);
        replaceText(window, "Hello", "Hola");
        QTest::qWait(400);
        QCOMPARE(window.height(), byHand);
        // A long text grows it again; a short one returns to the height set by hand.
        replaceText(window, longParagraph(), longParagraph());
        QTRY_VERIFY(window.height() > byHand);
        replaceText(window, "Hello", "Hola");
        QTRY_COMPARE(window.height(), byHand);
        // Dragged below the old base while grown: never shrunk below that, nor back up to it.
        replaceText(window, longParagraph(), longParagraph());
        QTRY_VERIFY(window.height() > byHand);
        const int lower = base - 60;
        window.resize(window.width(), lower);
        QCOMPARE(window.height(), lower);
        replaceText(window, "Hello", "Hola");
        QTest::qWait(400);
        QCOMPARE(window.height(), lower);
        // Clear has nothing to return to after a height set by hand.
        named(&window, "Clear text")->click();
        QCOMPARE(window.height(), lower);
    }
    void typing_does_not_resize_the_translator_on_each_keystroke() {
        Window window(defaults(), true);
        QVERIFY(openForText(window));
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        const int base = window.height();
        messages.clear();
        // A long original with a short result: the original alone makes the window taller.
        replaceText(window, longParagraph(), "Hola");
        QTRY_VERIFY(window.height() > base);
        const int grown = window.height();
        // Delete it piece by piece, a key at a time, quicker than the typing pause. Neither
        // the keys nor a result arriving meanwhile change the height.
        const int requests = countTranslations();
        for (int step = 0; source->toPlainText().size() > 100; ++step) {
            auto cursor = source->textCursor();
            cursor.movePosition(QTextCursor::End);
            cursor.movePosition(QTextCursor::Left, QTextCursor::KeepAnchor, 150);
            source->setTextCursor(cursor);
            QTest::keyClick(source, Qt::Key_Backspace);
            if (step == 3)
                answer(window, "Hola otra vez");
            QTest::qWait(200);
            QCOMPARE(window.height(), grown);
        }
        // Once typing pauses, its translation goes out and the window waits for it, then
        // returns to the earlier height.
        QCOMPARE(countTranslations(), requests);
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), requests + 1, 2000);
        QTest::qWait(300);
        QCOMPARE(window.height(), grown);
        answer(window, "Hola");
        QTRY_COMPARE(window.height(), base);
        // Typing more stays where it is, and so does typing it away again.
        for (const auto key : {Qt::Key_A, Qt::Key_B, Qt::Key_Backspace, Qt::Key_Backspace}) {
            QTest::keyClick(source, key);
            QTest::qWait(200);
            QCOMPARE(window.height(), base);
        }
    }
    // END window size tests
    // Renders the translator with a long text at common sizes into RANSLATOR_TEST_RENDER_DIR;
    // RANSLATOR_TEST_QM loads a compiled catalog (such as Russian) first.
    void translator_window_sizes_for_review() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        if (directory.isEmpty())
            QSKIP("Set RANSLATOR_TEST_RENDER_DIR to render the translator at common sizes.");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Design::configure(defaults());
        });
        const QString language = qm.isEmpty() ? "en" : QFileInfo(qm).completeBaseName();
        QString source, result;
        for (int i = 0; i < 6; ++i) {
            source += "Every translation is a small act of trust: the reader believes that the "
                      "words on the page carry the meaning the author intended, and the "
                      "translator works quietly to deserve that belief. ";
            result += "Каждый перевод — это маленький акт доверия: читатель верит, что слова на "
                      "странице несут тот смысл, который вложил автор, а переводчик тихо "
                      "старается заслужить это доверие. ";
        }
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_motion"] = true;
            Design::configure(config);
            const QList<QPair<QString, QSize>> sizes{{"default", {}},
                                                     {"1366x768", {1366, 768}},
                                                     {"1920x1080", {1920, 1080}},
                                                     {"2560x1440", {2560, 1440}}};
            for (const auto &[name, size] : sizes) {
                Window window(config, true);
                window.setProperty("availableArea", QRect(0, 0, 1920, 1080));
                window.show();
                QVERIFY(QTest::qWaitForWindowExposed(&window));
                const int base = window.height();
                if (size.isValid()) {
                    // The offscreen screen is small: stand in a maximized window of this size.
                    window.setProperty("edgeToEdge", true);
                    window.setMaximumSize(size);
                    window.resize(size);
                    if (auto *button = window.findChild<QPushButton *>("maximizeWindow"))
                        button->setProperty("glyph", "restore");
                }
                auto *sourceText = window.findChild<QPlainTextEdit *>("sourceText");
                auto *translated = window.findChild<QPlainTextEdit *>("translation");
                sourceText->setPlainText(source);
                translated->setPlainText(result);
                QTest::qWait(300);
                Design::preview(&window).save(
                    QString("%1/translator-%2-%3-%4.png")
                        .arg(directory, language, name, dark ? "dark" : "light"));
                if (!size.isValid()) {
                    // A short text translated in its place: the window returns to its height.
                    sourceText->setPlainText("Good morning");
                    QTest::keyClick(sourceText, Qt::Key_Return, Qt::ControlModifier);
                    answer(window, "Доброе утро", "ru");
                    QTRY_COMPARE(window.height(), base);
                    Design::preview(&window).save(
                        QString("%1/translator-%2-short-%3.png")
                            .arg(directory, language, dark ? "dark" : "light"));
                }
            }
        }
    }
    // Renders the quick popup into RANSLATOR_TEST_RENDER_DIR: a translation into the automatic
    // target, text already in the preferred language (which goes to the fallback), an error
    // and reading full screen. RANSLATOR_TEST_QM loads a compiled catalog (such as Russian).
    void quick_popup_renders_for_review() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        if (directory.isEmpty())
            QSKIP("Set RANSLATOR_TEST_RENDER_DIR to render the quick popup for review.");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Design::configure(defaults());
        });
        const QString language = qm.isEmpty() ? "en" : QFileInfo(qm).completeBaseName();
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_motion"] = true;
            config["preferred_language"] = "en";
            config["fallback_language"] = "zh";
            Design::configure(config);
            const QString prefix =
                QString("%1/quick-popup-%2-%3-").arg(directory, language, dark ? "dark" : "light");
            QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [] {});
            popup.begin(config);
            QVERIFY(QTest::qWaitForWindowExposed(&popup));
            popup.display({{"text", "Before there was time, before there was anything, there "
                                    "was nothing."},
                           {"source", "zh"},
                           {"target", "en"}});
            QCoreApplication::processEvents();
            Design::preview(&popup).save(prefix + "translated.png");
            popup.display(
                {{"text", "在时间存在之前，什么都没有。"}, {"source", "en"}, {"target", "zh"}});
            QCoreApplication::processEvents();
            Design::preview(&popup).save(prefix + "fallback.png");
            popup.error(BackendMessages::translate(
                QStringLiteral("Google Translate returned no translation. Retry, or choose "
                               "another provider in Settings → Translation.")));
            QCoreApplication::processEvents();
            Design::preview(&popup).save(prefix + "error.png");
            // Reading full screen: the button turns into arrows back in.
            popup.display({{"text", "Before there was time, before there was anything, there "
                                    "was nothing."},
                           {"source", "zh"},
                           {"target", "en"}});
            popup.setReading(true);
            QCoreApplication::processEvents();
            Design::preview(&popup).save(prefix + "reading.png");
            popup.setReading(false);
            popup.hide();
        }
    }
    void rerouted_selection_shows_the_automatic_target() {
        auto config = defaults();
        config["preferred_language"] = "en";
        config["fallback_language"] = "es";
        config["last_target"] = "de";
        Window window(config, true);
        auto *target = window.findChildren<QComboBox *>("language").value(1);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *quickSource = window.findChild<QComboBox *>("quickSourceLanguage");
        auto *quickTarget = window.findChild<QComboBox *>("quickTargetLanguage");
        QVERIFY(target && source && quickSource && quickTarget);
        window.receive(
            {{"type", "selected"}, {"text", "Guten Morgen"}, {"request_id", "selection-3"}});
        QCOMPARE(languageValue(target), QString("de"));
        QCOMPARE(languageValue(quickTarget), QString("de"));
        window.receive({{"type", "translation"},
                        {"text", "Good morning"},
                        {"source", "de"},
                        {"target", "en"},
                        {"request_id", "selection-3"}});
        QCOMPARE(languageValue(target), QString("auto"));
        QCOMPARE(target->itemText(0), QString("Auto · English"));
        QCOMPARE(languageValue(quickTarget), QString("auto"));
        QCOMPARE(quickTarget->itemText(0), QString("Auto · English"));
        // Another source in the popup asks for the automatic target and remembers nothing.
        messages.clear();
        quickSource->setCurrentIndex(quickSource->findData("fr"));
        emit quickSource->activated(quickSource->currentIndex());
        QCOMPARE(sent["type"].toString(), QString("translate"));
        QCOMPARE(sent["target"].toString(), QString("auto"));
        for (const auto &message : std::as_const(messages))
            QVERIFY(message["type"].toString() != "ui_state");
        // An edit in the window too.
        source->setPlainText("Guten Morgen, Welt");
        named(&window, "Translate")->click();
        QCOMPARE(sent["target"].toString(), QString("auto"));
        // A target chosen in the window is kept whatever language the reply is in.
        auto *picker = qobject_cast<LanguagePicker *>(target);
        picker->setValue("fr");
        named(&window, "Translate")->click();
        QCOMPARE(sent["target"].toString(), QString("fr"));
        window.receive({{"type", "translation"},
                        {"text", "Good morning, world"},
                        {"source", "de"},
                        {"target", "en"},
                        {"request_id", sent["request_id"]}});
        QCOMPARE(languageValue(target), QString("fr"));
        // A selection answered in a variant of the remembered language is not rerouted.
        config["last_target"] = "zh";
        Window regional(config, true);
        auto *regionalTarget = regional.findChildren<QComboBox *>("language").value(1);
        regional.receive({{"type", "selected"}, {"text", "Hello"}, {"request_id", "selection-4"}});
        regional.receive({{"type", "translation"},
                          {"text", "你好"},
                          {"source", "en"},
                          {"target", "zh-CN"},
                          {"request_id", "selection-4"}});
        QCOMPARE(languageValue(regionalTarget), QString("zh"));
    }
    void escape_leaves_the_text_field_before_hiding_the_translator() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QTRY_VERIFY(source->hasFocus());
        source->setPlainText("Unsent synthetic text");
        QTest::keyClick(source, Qt::Key_Escape);
        QVERIFY(window.isVisible());
        QVERIFY(!source->hasFocus());
        QCOMPARE(source->toPlainText(), QString("Unsent synthetic text"));
        QTest::keyClick(&window, Qt::Key_Escape);
        QVERIFY(!window.isVisible());
        // An empty editor has nothing to lose: Esc hides at once.
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        source->clear();
        QTRY_VERIFY(source->hasFocus());
        QTest::keyClick(source, Qt::Key_Escape);
        QVERIFY(!window.isVisible());
    }
    void settings_close_asks_before_discarding_unsaved_changes() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        QPointer<QDialog> dialog = window.findChild<QDialog *>();
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->isVisible());
        // A free top-level: raising Settings must not raise the translator with it.
        QVERIFY(dialog->windowHandle() && !dialog->windowHandle()->transientParent());
        auto answer = [&dialog](QMessageBox::StandardButton choice) {
            auto *box = dialog->findChild<QMessageBox *>("unsavedSettings");
            QVERIFY(box);
            box->button(choice)->click();
        };
        auto *typing = dialog->findChild<QCheckBox *>("translateAsYouType");
        QVERIFY(typing);
        // Unchanged: closes without asking.
        typing->toggle();
        typing->toggle();
        dialog->reject();
        QTRY_VERIFY(!dialog);
        named(&window, "Open settings")->click();
        dialog = window.findChild<QDialog *>();
        QVERIFY(dialog);
        typing = dialog->findChild<QCheckBox *>("translateAsYouType");
        typing->toggle();
        dialog->reject();
        {
            // The question is an opaque window in the theme's colours, not see-through black.
            auto *box = dialog->findChild<QMessageBox *>("unsavedSettings");
            QVERIFY(box && !box->testAttribute(Qt::WA_TranslucentBackground));
            const QColor corner = box->grab().toImage().pixelColor(3, 3);
            QCOMPARE(corner.alpha(), 255);
            QCOMPARE(corner.lightness() > 128, !Design::theme().dark);
        }
        answer(QMessageBox::Cancel);
        QVERIFY(dialog && dialog->isVisible());
        const auto start = messages.size();
        dialog->reject();
        answer(QMessageBox::Save);
        QVERIFY(dialog && dialog->isVisible());
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        QVERIFY(messages.size() > start);
        window.receive({{"type", "config_saved"}, {"config", sent["config"]}});
        QTRY_VERIFY(!dialog || !dialog->isVisible());
        named(&window, "Open settings")->click();
        dialog = window.findChild<QDialog *>();
        typing = dialog->findChild<QCheckBox *>("translateAsYouType");
        typing->toggle();
        const auto beforeDiscard = messages.size();
        dialog->reject();
        answer(QMessageBox::Discard);
        QTRY_VERIFY(!dialog || !dialog->isVisible());
        for (const auto &message : messages.mid(beforeDiscard))
            QVERIFY(message["type"] != "save_config");
    }
    // A server shows its key once. One that is still in its field is an unsaved change, and the
    // dialog's own Save hands it to the core. It is never part of the settings.
    void settings_do_not_lose_a_key_that_was_typed() {
        Window window(defaults(), true);
        named(&window, "Open settings")->click();
        QPointer<QDialog> dialog = window.findChild<QDialog *>();
        QVERIFY(dialog);
        auto *speech = dialog->findChild<QLineEdit *>("pronunciationKey");
        auto *voice = dialog->findChild<QComboBox *>("pronunciationEngine");
#if RANSLATOR_ULTIMATE
        auto *study = dialog->findChild<QLineEdit *>("vocabularyKey");
        QVERIFY(study && speech && voice);
        messages.clear();
        study->setText("synthetic lines");
        dialog->reject();
        auto *box = dialog->findChild<QMessageBox *>("unsavedSettings");
        QVERIFY(box && dialog->isVisible());
        box->button(QMessageBox::Cancel)->click();
        QCOMPARE(study->text(), QString("synthetic lines"));
        QVERIFY(lastSent("vocab_connect").isEmpty());
        named(dialog, "Save")->click();
        QCOMPARE(lastSent("vocab_connect")["text"].toString(), QString("synthetic lines"));
        QVERIFY(!QJsonDocument(lastSent("save_config")).toJson().contains("synthetic lines"));
        QVERIFY(study->text().isEmpty());
#else
        QVERIFY(!dialog->findChild<QLineEdit *>("vocabularyKey"));
        QVERIFY(speech && voice);
#endif

        // The key of a speech server counts while the speech server is chosen.
        messages.clear();
        speech->setText("synthetic key");
        named(dialog, "Save")->click();
        QVERIFY(lastSent("pronounce_key").isEmpty());
        voice->setCurrentIndex(voice->findData("server"));
        dialog->findChild<QLineEdit *>("pronunciationServer")->setText("http://127.0.0.1:8880/v1");
        named(dialog, "Save")->click();
        QCOMPARE(lastSent("pronounce_key")["key"].toString(), QString("synthetic key"));
        QVERIFY(!QJsonDocument(lastSent("save_config")).toJson().contains("synthetic key"));
        window.receive({{"type", "config_saved"}, {"config", lastSent("save_config")["config"]}});
        // Nothing is left to ask about.
        dialog->reject();
        QTRY_VERIFY(!dialog || !dialog->isVisible());
    }

  private:
    // Restart state shared with ranslator_ui_run(); each test sets what it needs.
    struct RestartScope {
        QList<Desktop::Relaunch> started;
        bool startResult = true;
        Desktop::Launcher previous = Desktop::launcher;
        const QStringList arguments = startupArguments;
        const int timeout = restartReportTimeout;
        RestartScope() {
            Desktop::launcher.startDetached = [this](const QString &program,
                                                     const QStringList &arguments,
                                                     const QProcessEnvironment &environment) {
                started.append({program, arguments, environment});
                return startResult;
            };
        }
        ~RestartScope() {
            Desktop::launcher = previous;
            startupArguments = arguments;
            restartReportTimeout = timeout;
            interfaceLanguageFromEnvironment = false;
            interfaceLanguageFromSettings = false;
            quitting = false;
            qunsetenv("RANSLATOR_UI_LANGUAGE");
        }
    };
    // Opens Settings through the window's own action, whatever the interface language.
    static QDialog *openSettingsDialog(Window &window) {
        if (Modes::host().window != &window)
            return nullptr;
        Modes::host().openSettings();
        QDialog *dialog = nullptr;
        for (auto *child : window.findChildren<QDialog *>())
            if (child->findChild<QStackedWidget *>("settingsPages"))
                dialog = child;
        if (dialog) {
            dialog->show();
            if (!QTest::qWaitForWindowExposed(dialog))
                return nullptr;
        }
        return dialog;
    }

  private slots:
    // Settings → Languages: Restart now appears once another interface language is chosen,
    // saves exactly like Save, starts the new process and quits only when it reports.
    void restart_now_saves_then_hands_over_to_the_new_process() {
        RestartScope scope;
        startupArguments = {"--toggle-window", "--background"};
        // The saved language was applied through RANSLATOR_UI_LANGUAGE at startup.
        auto config = defaults();
        config["ui_language"] = "en";
        interfaceLanguageFromSettings = true;
        qputenv("RANSLATOR_UI_LANGUAGE", "en");
        Window window(config, true);
        // A report while no restart was asked for changes nothing.
        const auto unasked = messages.size();
        window.launch({{"_restarted", true}});
        QCOMPARE(messages.size(), unasked);
        QVERIFY(!quitting);
        QPointer<QDialog> dialog = openSettingsDialog(window);
        QVERIFY(dialog);
        auto *language = dialog->findChild<QComboBox *>("interfaceLanguage");
        auto *restartNow = dialog->findChild<QPushButton *>("restartForInterfaceLanguage");
        QVERIFY(language && restartNow);
        QVERIFY(restartNow->isHidden());
        language->setCurrentIndex(language->findData("ru"));
        QVERIFY(!restartNow->isHidden());
        QCOMPARE(restartNow->text(), UiText::tr("Restart now"));
        language->setCurrentIndex(language->findData("en"));
        QVERIFY(restartNow->isHidden());
        language->setCurrentIndex(language->findData("ru"));
        // Another unsaved edit is saved with it, exactly as Save would.
        dialog->findChild<QCheckBox *>("translateAsYouType")->toggle();
        restartNow->click();
        QCOMPARE(sent["type"].toString(), "save_config");
        const auto saved = sent["config"].toObject();
        QCOMPARE(saved["ui_language"].toString(), "ru");
        QCOMPARE(saved["translate_as_you_type"].toBool(),
                 !config["translate_as_you_type"].toBool(true));
        QVERIFY(scope.started.isEmpty()); // Nothing starts before the settings are saved.
        window.receive({{"type", "config_saved"}, {"config", saved}});
        QCOMPARE(scope.started.size(), 1);
        const auto next = scope.started.first();
        QCOMPARE(next.program,
                 QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath());
        // Settings opens again; --background is kept, the one-shot --toggle-window is not.
        QCOMPARE(next.arguments, (QStringList{"--settings", "--background"}));
        QCOMPARE(next.environment.value("RANSLATOR_RESTART_AFTER"),
                 QString::number(QCoreApplication::applicationPid()));
        // The old language came from the settings, so the new process reads the new setting.
        QVERIFY(!next.environment.contains("RANSLATOR_UI_LANGUAGE"));
        auto *message = dialog->findChild<QLabel *>("error");
        QCOMPARE(message->text(), UiText::tr("Restarting Ranslator…"));
        QVERIFY(!restartNow->isEnabled());
        QVERIFY(!quitting);
        // The new process's report quits, so it can take over once this process has exited.
        const auto before = messages.size();
        window.launch({{"_restarted", true}});
        QCOMPARE(messages.size(), before + 1);
        QCOMPARE(sent["type"].toString(), "quit");
        QVERIFY(quitting);
        quitting = false;
        // A second report does nothing.
        window.launch({{"_restarted", true}});
        QCOMPARE(messages.size(), before + 1);
        QVERIFY(dialog);
        dialog->close();
    }
    void restart_now_keeps_running_when_the_new_process_fails() {
        RestartScope scope;
        Window window(defaults(), true);
        QPointer<QDialog> dialog = openSettingsDialog(window);
        auto *language = dialog->findChild<QComboBox *>("interfaceLanguage");
        auto *restartNow = dialog->findChild<QPushButton *>("restartForInterfaceLanguage");
        auto *message = dialog->findChild<QLabel *>("error");
        language->setCurrentIndex(language->findData("ru"));
        const auto failure = UiText::tr("Could not restart Ranslator. Quit it and start it again "
                                        "to use the new interface language.");
        // Settings that cannot be saved: nothing starts.
        restartNow->click();
        window.receive({{"type", "config_error"}, {"text", "Synthetic save error."}});
        QVERIFY(scope.started.isEmpty());
        QCOMPARE(message->text(), "Synthetic save error.");
        // The program cannot be started.
        scope.startResult = false;
        restartNow->click();
        window.receive({{"type", "config_saved"}, {"config", sent["config"]}});
        QCOMPARE(scope.started.size(), 1);
        QCOMPARE(message->text(), failure);
        QVERIFY(restartNow->isEnabled());
        QVERIFY(!quitting);
        // It started but never reported: this instance keeps running, and a late report from it
        // is ignored (the new process then hands its launch to this one).
        scope.startResult = true;
        restartReportTimeout = 50;
        restartNow->click();
        window.receive({{"type", "config_saved"}, {"config", sent["config"]}});
        QCOMPARE(scope.started.size(), 2);
        QCOMPARE(message->text(), UiText::tr("Restarting Ranslator…"));
        QTRY_COMPARE(message->text(), failure);
        QVERIFY(restartNow->isEnabled());
        const auto before = messages.size();
        window.launch({{"_restarted", true}});
        QCOMPARE(messages.size(), before);
        QVERIFY(!quitting);
        dialog->close();
    }
    // RANSLATOR_UI_LANGUAGE from the user's environment wins over the setting, so a restart
    // would not change the language; Restart now is not offered.
    void restart_now_is_not_offered_when_the_environment_sets_the_language() {
        RestartScope scope;
        interfaceLanguageFromEnvironment = true;
        Window window(defaults(), true);
        QPointer<QDialog> dialog = openSettingsDialog(window);
        auto *language = dialog->findChild<QComboBox *>("interfaceLanguage");
        language->setCurrentIndex(language->findData("ru"));
        QVERIFY(dialog->findChild<QPushButton *>("restartForInterfaceLanguage")->isHidden());
        dialog->close();
    }
    void snapshot_source_override_is_per_card_and_ignores_old_results() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(30);
        view->setWords({QJsonObject{{"x", 70},
                                    {"y", 160},
                                    {"width", 110},
                                    {"height", 25},
                                    {"line", "1"},
                                    {"text", "repository"}},
                        QJsonObject{{"x", 70},
                                    {"y", 300},
                                    {"width", 110},
                                    {"height", 25},
                                    {"line", "2"},
                                    {"text", "second"}}});
        const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
        const QPoint origin((view->width() - 800 * scale) / 2, (view->height() - 600 * scale) / 2);
        QList<QJsonObject> requests;
        for (int y : {160, 300}) {
            QTest::mousePress(view, Qt::LeftButton, Qt::ShiftModifier,
                              origin + QPoint(65 * scale, (y - 5) * scale));
            QTest::mouseRelease(view, Qt::LeftButton, Qt::ShiftModifier,
                                origin + QPoint(185 * scale, (y + 30) * scale));
            requests.append(sent);
        }
        auto *first = view->findChild<QWidget *>("snapshotCard1");
        auto *second = view->findChild<QWidget *>("snapshotCard2");
        QVERIFY(first && second);
        auto initial = requests[0];
        initial["phase"] = "translation";
        initial["source"] = "ro";
        initial["target"] = "en";
        initial["text"] = "Incorrect guess";
        view->receiveRegion(initial);
        auto *source = first->findChild<QComboBox *>("snapshotSourceLanguage");
        auto *target = first->findChild<QComboBox *>("snapshotTargetLanguage");
        QCOMPARE(languageValue(source), "auto");
        QCOMPARE(source->currentText(), "Auto · RO");
        setLanguage(target, "de");
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        setLanguage(source, "en");
        QMetaObject::invokeMethod(source, "activated", Q_ARG(int, source->currentIndex()));
        const auto corrected = sent;
        QCOMPARE(corrected["source"].toString(), "en");
        QCOMPARE(corrected["target"].toString(), "de");
        QCOMPARE(corrected["text"].toString(), "repository");
        QVERIFY(corrected["id"] != requests[0]["id"]);
        QCOMPARE(languageValue(second->findChild<QComboBox *>("snapshotSourceLanguage")), "auto");
        view->receiveRegion(initial);
        QVERIFY(first->findChild<QPlainTextEdit *>()->toPlainText().isEmpty());
        auto failure = corrected;
        failure["phase"] = "error";
        failure["text"] = "Offline";
        view->receiveRegion(failure);
        named(first, "Retry")->click();
        QCOMPARE(sent["source"].toString(), "en");
        QCOMPARE(sent["target"].toString(), "de");
        QCOMPARE(sent["text"].toString(), "repository");
        // Free-form source codes use the same request path, with no duplicate submit on blur.
        source->setEditText("eo");
        QTest::keyClick(source->lineEdit(), Qt::Key_Return);
        QCOMPARE(sent["source"].toString(), "eo");
        QVERIFY(!view->findChild<QWidget *>("snapshotCard3"));
        const auto count = messages.size();
        QMetaObject::invokeMethod(source->lineEdit(), "editingFinished");
        QCOMPARE(messages.size(), count);
        view->close();
    }
    void quick_source_override_retries_original_text_and_rejects_stale_reply() {
        Window window(defaults(), true);
        window.receive(
            {{"type", "selected"}, {"text", "repository"}, {"request_id", "initial-selection"}});
        window.receive({{"type", "translation"},
                        {"text", "Wrong guess"},
                        {"source", "ro"},
                        {"target", "en"},
                        {"request_id", "initial-selection"}});
        auto *source = window.findChild<QComboBox *>("quickSourceLanguage");
        auto *target = window.findChild<QComboBox *>("quickTargetLanguage");
        auto *result = window.findChild<QPlainTextEdit *>("quickTranslation");
        QVERIFY(source && target && result);
        QCOMPARE(source->currentText(), "Auto · RO");
        setLanguage(target, "ru");
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        const auto previous = sent;
        setLanguage(source, "en");
        QMetaObject::invokeMethod(source, "activated", Q_ARG(int, source->currentIndex()));
        auto corrected = sent;
        QCOMPARE(corrected["type"].toString(), "translate");
        QCOMPARE(corrected["source"].toString(), "en");
        QCOMPARE(corrected["target"].toString(), "ru");
        QCOMPARE(corrected["text"].toString(), "repository");
        QVERIFY(corrected["request_id"] != previous["request_id"]);
        window.receive({{"type", "translation"},
                        {"text", "Stale"},
                        {"source", "ro"},
                        {"target", "ru"},
                        {"request_id", previous["request_id"]}});
        QVERIFY(result->toPlainText().isEmpty());
        window.receive(
            {{"type", "error"}, {"text", "Old failure"}, {"request_id", previous["request_id"]}});
        QVERIFY(result->toPlainText().isEmpty());
        window.receive(
            {{"type", "error"}, {"text", "Offline"}, {"request_id", corrected["request_id"]}});
        named(&window, "Retry quick translation")->click();
        QVERIFY(sent["request_id"] != corrected["request_id"]);
        corrected = sent;
        QCOMPARE(corrected["source"].toString(), "en");
        QCOMPARE(corrected["target"].toString(), "ru");
        QCOMPARE(corrected["text"].toString(), "repository");
        window.receive({{"type", "translation"},
                        {"text", "Репозиторий"},
                        {"source", "en"},
                        {"target", "ru"},
                        {"request_id", corrected["request_id"]}});
        QCOMPARE(result->toPlainText(), QString("Репозиторий"));
        QCOMPARE(languageValue(source), "en");
        // A new independent selection detects its source again but keeps the target chosen
        // by hand.
        window.receive(
            {{"type", "selected"}, {"text", "Another phrase"}, {"request_id", "next-selection"}});
        QCOMPARE(languageValue(source), "auto");
        QCOMPARE(languageValue(target), "ru");
        window.receive({{"type", "translation"},
                        {"text", "Old selection"},
                        {"source", "en"},
                        {"target", "ru"},
                        {"request_id", corrected["request_id"]}});
        QVERIFY(result->toPlainText().isEmpty());
    }
    static int countTranslations() {
        int count = 0;
        for (const auto &message : messages)
            count += message["type"] == "translate";
        return count;
    }
    static LanguagePicker *picker(QWidget *root, const QString &accessibleName) {
        for (auto *candidate : root->findChildren<LanguagePicker *>())
            if (candidate->accessibleName() == accessibleName)
                return candidate;
        return nullptr;
    }
    void translation_errors_offer_retry_and_another_provider() {
        {
            auto config = defaults();
            config["popup_mode"] = false;
            Window window(config, true);
            window.launch({{"_window", true}});
            auto *source = window.findChild<QPlainTextEdit *>("sourceText");
            auto *translation = window.findChild<QPlainTextEdit *>("translation");
            auto *row = window.findChild<QWidget *>("translationSurface")
                            ->findChild<QWidget *>("translationErrorRow");
            QVERIFY(source && translation && row);
            QVERIFY(row->isHidden());
            source->setPlainText("repository");
            named(&window, "Translate")->click();
            const auto request = sent;
            QCOMPARE(request["type"].toString(), QString("translate"));
            const QString detail = "Ollama is not running. Start it with ollama serve.\n"
                                   "connection refused (os error 111)";
            window.receive(
                {{"type", "error"}, {"text", detail}, {"request_id", request["request_id"]}});
            // One plain sentence in the error colour, the raw detail in the tooltip, and no grey
            // placeholder standing in for the result.
            QVERIFY(!row->isHidden());
            auto *message = row->findChild<QLabel *>("translationError");
            QCOMPARE(message->text(), QString("Ollama is not running."));
            QCOMPARE(message->toolTip(), detail);
            QVERIFY(translation->toPlainText().isEmpty());
            QVERIFY(translation->placeholderText().isEmpty());
            // Retry sends the same request again, under a new identity.
            named(row, "Retry translation")->click();
            QCOMPARE(sent["type"].toString(), QString("translate"));
            QCOMPARE(sent["text"], request["text"]);
            QCOMPARE(sent["source"], request["source"]);
            QCOMPARE(sent["target"], request["target"]);
            QVERIFY(sent["request_id"] != request["request_id"]);
            QVERIFY(row->isHidden());
            const auto retried = sent;
            window.receive({{"type", "error"},
                            {"text", "Old failure."},
                            {"request_id", request["request_id"]}});
            QVERIFY(row->isHidden());
            window.receive(
                {{"type", "error"}, {"text", "Offline."}, {"request_id", retried["request_id"]}});
            QVERIFY(!row->isHidden());
            // Change provider… opens Settings on the Translation page.
            named(row, "Change provider…")->click();
            SettingsDialog *settings = nullptr;
            for (auto *dialog : window.findChildren<QDialog *>())
                if (auto *candidate = dynamic_cast<SettingsDialog *>(dialog))
                    settings = candidate;
            QVERIFY(settings);
            QCOMPARE(settings->findChild<QStackedWidget *>("settingsPages")->currentIndex(), 1);
            settings->reject();
            // A selection retried from the error row stays a selection in history.
            window.receive(
                {{"type", "selected"}, {"text", "Bonjour"}, {"request_id", "selection-7"}});
            QVERIFY(row->isHidden());
            window.receive(
                {{"type", "error"}, {"text", "Offline."}, {"request_id", "selection-7"}});
            named(row, "Retry translation")->click();
            QVERIFY(sent["request_id"].toString().startsWith("selection-retry-"));
            QCOMPARE(sent["text"].toString(), QString("Bonjour"));
            QCOMPARE(sent["source"].toString(), QString("auto"));
            window.receive({{"type", "translation"},
                            {"text", "Hello"},
                            {"source", "fr"},
                            {"target", "en"},
                            {"request_id", sent["request_id"]}});
            QVERIFY(row->isHidden());
            QCOMPARE(translation->toPlainText(), QString("Hello"));
        }
        {
            // The quick popup shows the same row instead of the failure as result text.
            Window window(defaults(), true);
            window.receive({{"type", "selected"}, {"text", "Hola"}, {"request_id", "selection-9"}});
            window.receive({{"type", "error"},
                            {"text", "Google Translate returned no translation. Retry, or choose "
                                     "another provider in Settings → Translation."},
                            {"request_id", "selection-9"}});
            auto *quick = window.findChild<QPlainTextEdit *>("quickTranslation")->window();
            auto *row = quick->findChild<QWidget *>("translationErrorRow");
            QVERIFY(row && !row->isHidden());
            QCOMPARE(row->findChild<QLabel *>("translationError")->text(),
                     QString("Google Translate returned no translation."));
            QVERIFY(
                quick->findChild<QPlainTextEdit *>("quickTranslation")->toPlainText().isEmpty());
            named(row, "Retry quick translation")->click();
            QVERIFY(sent["request_id"].toString().startsWith("selection-retry-"));
            QCOMPARE(sent["text"].toString(), QString("Hola"));
            QVERIFY(row->isHidden());
        }
    }
    // A failure of a request typed in the open translator stays in the translator: no quick
    // popup covers it. The error row shows its buttons whole.
    void translator_errors_stay_in_the_translator() {
        auto config = defaults();
        config["popup_mode"] = true;
        Window window(config, true);
        window.launch({{"_window", true}});
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *surface = window.findChild<QWidget *>("translationSurface");
        auto *row = surface->findChild<QWidget *>("translationErrorRow");
        auto *quick = window.findChild<QPlainTextEdit *>("quickTranslation")->window();
        source->setPlainText("repository");
        named(&window, "Translate")->click();
        window.receive({{"type", "error"},
                        {"text", "Process exited with exit status: 1. Check the executable, "
                                 "model, and OCR language data."},
                        {"request_id", sent["request_id"]}});
        QVERIFY(!quick->isVisible());
        QVERIFY(window.isVisible());
        QVERIFY(!row->isHidden());
        QCoreApplication::sendPostedEvents();
        window.layout()->activate();
        for (auto *button : {named(row, "Retry translation"), named(row, "Change provider…")}) {
            QVERIFY(button);
            const QRect inSurface(button->mapTo(surface, QPoint()), button->size());
            QVERIFY2(surface->rect().contains(inSurface) &&
                         button->visibleRegion().boundingRect() == button->rect(),
                     qPrintable(QString("%1: %2 visible of %3")
                                    .arg(button->text())
                                    .arg(button->visibleRegion().boundingRect().height())
                                    .arg(button->height())));
        }
    }
    // Retry after editing translates the text now in the editor, and the pending as-you-type
    // request does not repeat it; unchanged text is sent again once.
    void retry_translates_the_current_text_once() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *row = window.findChild<QWidget *>("translationSurface")
                        ->findChild<QWidget *>("translationErrorRow");
        QTRY_VERIFY(source->hasFocus());
        messages.clear();
        QTest::keyClicks(source, "Hello");
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), 1, 2000);
        window.receive(
            {{"type", "error"}, {"text", "Offline."}, {"request_id", sent["request_id"]}});
        QVERIFY(!row->isHidden());
        // Edited, then retried before the typing pause ends.
        messages.clear();
        QTest::keyClicks(source, " world");
        named(row, "Retry translation")->click();
        QCOMPARE(countTranslations(), 1);
        QCOMPARE(sent["text"].toString(), QString("Hello world"));
        QTest::qWait(900);
        QCOMPARE(countTranslations(), 1);
        window.receive(
            {{"type", "error"}, {"text", "Offline."}, {"request_id", sent["request_id"]}});
        // Unchanged: the same request again, and no as-you-type repeat.
        messages.clear();
        const auto failed = sent;
        QTest::keyClick(source, Qt::Key_Space);
        QTest::keyClick(source, Qt::Key_Backspace);
        named(row, "Retry translation")->click();
        QCOMPARE(countTranslations(), 1);
        QCOMPARE(sent["text"], failed["text"]);
        QVERIFY(sent["request_id"] != failed["request_id"]);
        QTest::qWait(900);
        QCOMPARE(countTranslations(), 1);
    }
    void language_catalog_matches_names_codes_and_aliases() {
        QVERIFY(Languages::catalog().size() > 100);
        for (const auto code : {"en", "es", "ru", "de", "zh", "zh-TW", "nb", "he", "uk", "fa"})
            QVERIFY2(Languages::find(code), code);
        QCOMPARE(Languages::resolve("ger"), QString("de"));
        QCOMPARE(Languages::resolve("deu"), QString("de"));
        QCOMPARE(Languages::resolve("Deutsch"), QString("de"));
        QCOMPARE(Languages::resolve("german"), QString("de"));
        QCOMPARE(Languages::search("espanol").value(0).second->code, QString("es"));
        QVERIFY(Languages::resolve("blah").isEmpty());
        QCOMPARE(Languages::search("немец").value(0).second->code, QString("de"));
        QCOMPARE(Languages::search("ger").value(0).second->code, QString("de"));
        QCOMPARE(Languages::search("Deu").value(0).second->code, QString("de"));
        QVERIFY(LanguagePicker::plausibleTag("pt-BR"));
        QVERIFY(LanguagePicker::plausibleTag("eo"));
        QVERIFY(!LanguagePicker::plausibleTag("blah blah"));
    }
    void language_picker_filters_navigates_and_never_keeps_invalid_text() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *target = picker(&window, "Translation language");
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QVERIFY(target && source);
        auto *edit = target->lineEdit();
        edit->setFocus();
        QTRY_VERIFY(edit->hasFocus());
        edit->selectAll();
        QTest::keyClicks(target, "ger");
        QVERIFY(target->isListVisible());
        QCOMPARE(target->listView()->currentIndex().data().toString(), QString("German"));
        // Typing never replaces the text with a guess while the list is open.
        QCOMPARE(edit->text(), QString("ger"));
        QTest::keyClick(target, Qt::Key_Return);
        QVERIFY(!target->isListVisible());
        QCOMPARE(languageValue(target), QString("de"));
        QCOMPARE(edit->text(), QString("German"));
        // Unknown text reverts on focus loss, before anyone reads the value.
        edit->selectAll();
        QTest::keyClicks(target, "zzqx");
        QVERIFY(target->isListVisible());
        source->setFocus();
        QTRY_VERIFY(!edit->hasFocus());
        QVERIFY(!target->isListVisible());
        QCOMPARE(languageValue(target), QString("de"));
        QCOMPARE(edit->text(), QString("German"));
        // Escape restores the previous language.
        edit->setFocus();
        edit->selectAll();
        QTest::keyClicks(target, "fren");
        QCOMPARE(target->listView()->currentIndex().data().toString(), QString("French"));
        QTest::keyClick(target, Qt::Key_Escape);
        QVERIFY(!target->isListVisible());
        QCOMPARE(languageValue(target), QString("de"));
        // Arrow keys move through the list; the detect/auto entry is first.
        QTest::keyClick(target, Qt::Key_Down);
        QVERIFY(target->isListVisible());
        QTest::keyClick(target, Qt::Key_Up);
        QTest::keyClick(target, Qt::Key_Up);
        QTest::keyClick(target, Qt::Key_Up);
        QTest::keyClick(target, Qt::Key_Up);
        QTest::keyClick(target, Qt::Key_Up);
        QTest::keyClick(target, Qt::Key_Return);
        QCOMPARE(languageValue(target), QString("auto"));
        // A provider-specific tag is kept as typed.
        edit->selectAll();
        QTest::keyClicks(target, "pt-BR");
        QTest::keyClick(target, Qt::Key_Return);
        QCOMPARE(languageValue(target), QString("pt-BR"));
        // Chosen languages come first next time.
        QVERIFY(Languages::recent().contains("de"));
        // The source picker offers detection by name.
        auto *sourcePicker = picker(&window, "Source language");
        sourcePicker->showPopup();
        QVERIFY(sourcePicker->isListVisible());
        QCOMPARE(sourcePicker->listView()->model()->index(0, 0).data().toString(),
                 QString("Detect language"));
        // "de" is German, not the "Detect language" entry whose name starts the same way.
        sourcePicker->lineEdit()->selectAll();
        QTest::keyClicks(sourcePicker, "de");
        QTest::keyClick(sourcePicker, Qt::Key_Return);
        QCOMPARE(languageValue(sourcePicker), QString("de"));
        sourcePicker->showPopup();
        QTest::keyClick(sourcePicker->lineEdit(), Qt::Key_Escape);
        QVERIFY(!sourcePicker->isListVisible());
        QVERIFY(window.isVisible());
    }
    // Real clicks and wheel turns reach the window (a QWindow) before the widget under the
    // pointer. The open list must not take that for a click outside: it scrolls with the wheel
    // and a click on a language chooses it.
    void language_picker_list_takes_clicks_and_wheel_turns_through_the_window() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *target = picker(&window, "Translation language");
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QVERIFY(target && source);
        // Opening the translator focuses its text, then again once events run: let that happen
        // first.
        QTRY_VERIFY(source->hasFocus());
        QTest::qWait(20);
        auto *top = target->window();
        QVERIFY(top->windowHandle());
        target->showPopup();
        QVERIFY(target->isListVisible());
        auto *view = target->listView();
        auto *viewport = view->viewport();
        QTRY_VERIFY(viewport->isVisible());
        auto *bar = view->verticalScrollBar();
        QVERIFY(bar->maximum() > bar->minimum());
        const QPoint inList = viewport->mapTo(top, viewport->rect().center());
        // Through the window system, as from the desktop: the window, then the list's viewport,
        // which hands the turn on to its scroll bar.
        const auto turn = [&](int delta) {
            QTest::wheelEvent(top->windowHandle(), QPointF(inList), QPoint(0, delta));
            QCoreApplication::processEvents();
        };
        // At the top the list cannot scroll up: the turn goes on to the window around it.
        QCOMPARE(bar->value(), bar->minimum());
        turn(120);
        QVERIFY(target->isListVisible());
        const int before = bar->value();
        for (int down = 0; down < 3; ++down) {
            turn(-120);
            QVERIFY(target->isListVisible());
        }
        QTRY_VERIFY(bar->value() > before);
        const auto found = view->model()->match(view->model()->index(0, 0), Qt::DisplayRole,
                                                QString("German"), 1, Qt::MatchExactly);
        QCOMPARE(found.size(), 1);
        view->scrollTo(found.first());
        const QPoint onGerman = viewport->mapTo(top, view->visualRect(found.first()).center());
        QTest::mouseClick(top->windowHandle(), Qt::LeftButton, {}, onGerman);
        QTRY_VERIFY(!target->isListVisible());
        QCOMPARE(languageValue(target), QString("de"));
        // A click outside the list, through the window too, closes it and keeps the language.
        target->showPopup();
        QVERIFY(target->isListVisible());
        const QPoint onSource =
            source->mapTo(top, QPoint(source->width() / 4, source->height() - 8));
        QVERIFY(!target->listView()->viewport()->rect().contains(
            target->listView()->viewport()->mapFrom(top, onSource)));
        QTest::mouseClick(top->windowHandle(), Qt::LeftButton, {}, onSource);
        QTRY_VERIFY(!target->isListVisible());
        QCOMPARE(languageValue(target), QString("de"));
    }
    void translate_as_you_type_waits_for_a_pause_and_skips_unchanged_text() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *result = window.findChild<QPlainTextEdit *>("translation");
        QTRY_VERIFY(source->hasFocus());
        messages.clear();
        QTest::keyClicks(source, "Hello");
        QCOMPARE(countTranslations(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), 1, 2000);
        QCOMPARE(sent["text"].toString(), QString("Hello"));
        const auto first = sent;
        QTest::qWait(900);
        QCOMPARE(countTranslations(), 1);
        // A newer request supersedes the older one; its late reply is ignored.
        QTest::keyClicks(source, " world");
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), 2, 2000);
        const auto second = sent;
        QCOMPARE(second["text"].toString(), QString("Hello world"));
        window.receive({{"type", "translation"},
                        {"text", "Hola"},
                        {"source", "en"},
                        {"target", "es"},
                        {"request_id", first["request_id"]}});
        QVERIFY(result->toPlainText().isEmpty());
        window.receive({{"type", "translation"},
                        {"text", "Hola mundo"},
                        {"source", "en"},
                        {"target", "es"},
                        {"request_id", second["request_id"]}});
        QCOMPARE(result->toPlainText(), QString("Hola mundo"));
        // Pasting translates without waiting, and keeps the old result until the new one.
        source->moveCursor(QTextCursor::End);
        source->insertPlainText(". A pasted sentence.");
        QTRY_COMPARE_WITH_TIMEOUT(countTranslations(), 3, 300);
        QCOMPARE(result->toPlainText(), QString("Hola mundo"));
        QVERIFY(result->property("stale").toBool());
        // A language change translates again; choosing the same pair does not repeat it.
        auto *target = picker(&window, "Translation language");
        setLanguage(target, "de");
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        QCOMPARE(countTranslations(), 4);
        QCOMPARE(sent["target"].toString(), QString("de"));
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        QCOMPARE(countTranslations(), 4);
        // Ctrl+Enter always translates.
        QTest::keyClick(source, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(countTranslations(), 5);
    }
    void translate_as_you_type_can_be_turned_off() {
        auto config = defaults();
        config["translate_as_you_type"] = false;
        Window window(config, true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QTRY_VERIFY(source->hasFocus());
        messages.clear();
        QTest::keyClicks(source, "Hello");
        QTest::qWait(900);
        QCOMPARE(countTranslations(), 0);
        named(&window, "Translate")->click();
        QCOMPARE(countTranslations(), 1);
    }
    void full_translator_focuses_a_visible_editor_every_time_it_opens() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *surface = window.findChild<QWidget *>("sourceEditorSurface");
        QVERIFY(source && surface);
        QTRY_VERIFY(source->hasFocus());
        QVERIFY(source->height() >= 96);
        QVERIFY(surface->rect().contains(QRect(source->mapTo(surface, QPoint()), source->size())));
        QTest::keyClicks(QApplication::focusWidget(), "Text entered immediately");
        QCOMPARE(source->toPlainText(), QString("Text entered immediately"));
        named(&window, "Translate")->setFocus();
        QTest::mouseClick(surface, Qt::LeftButton, Qt::NoModifier, QPoint(5, 70));
        QTRY_VERIFY(source->hasFocus());
        named(&window, "Translate")->setFocus();
        window.hide();
        QTest::qWait(30);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        QTRY_VERIFY(source->hasFocus());
        QCOMPARE(source->toPlainText(), QString("Text entered immediately"));
    }
    void listening_keeps_the_translator_and_a_hidden_one_clears_stale_focus() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QTRY_VERIFY(source->hasFocus());
        auto focus = [] {
            for (auto it = messages.crbegin(); it != messages.crend(); ++it)
                if ((*it)["type"] == "focus")
                    return (*it)["active"].toBool();
            return false;
        };
        QTRY_VERIFY(focus());
        named(&window, "Auto translate")->click();
        QCOMPARE(sent["type"].toString(), QString("action"));
        QCOMPARE(sent["action"].toString(), QString("continuous"));
        window.receive({{"type", "listening"}, {"mode", "continuous"}, {"generation", 1}});
        // Listening leaves the translator open; the user may still hide it.
        QVERIFY(window.isVisible());
        window.hide();
        QTRY_VERIFY(!focus());
        // Some Wayland compositors retain application activation after the last surface hides.
        QMetaObject::invokeMethod(qApp, "applicationStateChanged", Qt::DirectConnection,
                                  Q_ARG(Qt::ApplicationState, Qt::ApplicationActive));
        QVERIFY(!focus());
        auto *listen = named(&window, "Auto translate");
        QVERIFY(listen->isChecked());
        // Its name stays (as a label, or as the tooltip in a narrow bar).
        QCOMPARE(listen->property("label").toString(), QString("Auto translate"));
        QVERIFY(listen->text().isEmpty() || listen->text() == "Auto translate");
        QTest::qWait(30);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        QTRY_VERIFY(source->hasFocus());
        QTRY_VERIFY(focus());
        listen->click();
        QCOMPARE(sent["action"].toString(), QString("continuous"));
        window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 2}});
        QVERIFY(!listen->isChecked());
        QVERIFY(listen->text().isEmpty() || listen->text() == "Auto translate");
    }
    // Translate next selection waits a limited time: the status line counts the time left
    // down and says when it stopped waiting, and Settings sets the limit, in seconds, with a
    // slider whose last step is No limit.
    void translate_next_selection_counts_its_wait_down_and_settings_set_it() {
        Window window(defaults(), true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        auto *once = window.findChild<QPushButton *>("nextSelection");
        auto *status = window.findChild<QLabel *>("status");
        QVERIFY(once && status);
        QVERIFY2(once->toolTip().startsWith(
                     "Translate the next text you select in any app within 5 s, then stop."),
                 qPrintable(once->toolTip()));
        window.receive(
            {{"type", "listening"}, {"mode", "once"}, {"generation", 1}, {"expires_in_ms", 2400}});
        QVERIFY2(status->text().startsWith("Select text in another app within 3 s"),
                 qPrintable(status->text()));
        QVERIFY2(status->text().contains("Esc"), qPrintable(status->text()));
        QVERIFY2(once->toolTip().contains("stops waiting after 5 s"), qPrintable(once->toolTip()));
        QTRY_VERIFY_WITH_TIMEOUT(status->text().contains("within 2 s"), 2000);
        // Other news in the status line stays; the countdown does not write over it.
        status->setText("Something else");
        QTest::qWait(1100);
        QCOMPARE(status->text(), QString("Something else"));
        window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 2}});
        window.receive({{"type", "listen_expired"}, {"seconds", 5}});
        QCOMPARE(status->text(), QString("Stopped waiting: no text was selected within 5 s. "
                                         "Press the shortcut again to translate the next "
                                         "selection."));
        QTest::qWait(300);
        QVERIFY(status->text().startsWith("Stopped waiting"));
        // Without a limit the wait has no countdown.
        window.receive({{"type", "listening"}, {"mode", "once"}, {"generation", 3}});
        QCOMPARE(status->text(),
                 QString("Select text in another app to translate it · Esc stops waiting"));
        window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 4}});

        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Shortcuts")->click();
        auto *slider = dialog->findChild<QSlider *>("selectTimeout");
        auto *value = dialog->findChild<QLabel *>("selectTimeoutValue");
        QVERIFY(slider && value);
        QCOMPARE(slider->value(), 5);
        QCOMPARE(value->text(), QString("5 s"));
        QCOMPARE(slider->accessibleName(), QString("Translate next selection waits"));
        // Every timing on the page says what it changes.
        for (const auto *text : {"waits this long for you to select text", "the longest pause",
                                 "stayed the same this long"}) {
            bool found = false;
            for (const auto *label : dialog->findChildren<QLabel *>())
                found = found || label->text().contains(text);
            QVERIFY2(found, text);
        }
        slider->setValue(slider->maximum());
        QCOMPARE(value->text(), QString("No limit"));
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        QCOMPARE(sent["config"].toObject()["select_timeout_seconds"].toInt(-1), 0);
        slider->setValue(12);
        QCOMPARE(value->text(), QString("12 s"));
        named(dialog, "Save")->click();
        QCOMPARE(sent["config"].toObject()["select_timeout_seconds"].toInt(), 12);
    }
    // Translate next selection and Auto translate never hide the translator. Their buttons, the
    // tray and the status line show the state the controller reports, and the button pressed
    // again or Esc in the translator turns the listener off.
    void listeners_keep_the_translator_and_turn_off_when_pressed_again() {
        auto config = defaults();
        config["popup_mode"] = true;
        Window window(config, true);
        window.launch({{"_window", true}});
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(&window);
        window.resize(1400, 760);
        QCoreApplication::processEvents();
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        QTRY_VERIFY(source->hasFocus());
        source->setPlainText("Keep this text");
        const QSize size = window.size();
        auto *once = window.findChild<QPushButton *>("nextSelection");
        auto *continuous = window.findChild<QPushButton *>("autoTranslate");
        auto *status = window.findChild<QLabel *>("status");
        auto *tray = window.findChild<QSystemTrayIcon *>();
        QVERIFY(once && continuous && status && tray);
        auto *onceEntry = tray->contextMenu()->findChild<QAction *>("trayMode_once");
        auto *autoEntry = tray->contextMenu()->findChild<QAction *>("trayAutoTranslate");
        QVERIFY(onceEntry && onceEntry->isCheckable() && autoEntry);
        QCOMPARE(once->text(), QString("Translate next selection"));
        QCOMPARE(once->accessibleName(), QString("Translate next selection"));
        QVERIFY2(once->toolTip().startsWith("Translate the next text you select in any app"),
                 qPrintable(once->toolTip()));
        const QList<std::pair<QPushButton *, QString>> listeners{{once, "once"},
                                                                 {continuous, "continuous"}};
        for (const auto &[button, mode] : listeners) {
            messages.clear();
            button->click();
            QCOMPARE(sent["type"].toString(), QString("action"));
            QCOMPARE(sent["action"].toString(), mode);
            // Nothing changes before the controller answers.
            QVERIFY(!button->isChecked());
            window.receive({{"type", "listening"}, {"mode", mode}, {"generation", 1}});
            QVERIFY(window.isVisible());
            QCOMPARE(window.size(), size);
            QCOMPARE(source->toPlainText(), QString("Keep this text"));
            QVERIFY(button->isChecked());
            QCOMPARE(onceEntry->isChecked(), mode == "once");
            QCOMPARE(autoEntry->isChecked(), mode == "continuous");
            QVERIFY2(status->text().contains("Esc"), qPrintable(status->text()));
            QVERIFY(tray->toolTip().startsWith("Ranslator — "));
            if (mode == "once") {
                QCOMPARE(once->text(), QString("Waiting for a selection…"));
                QCOMPARE(once->property("glyph").toString(), QString("close"));
                QVERIFY(once->property("toggle").toBool());
                QVERIFY(once->toolTip().contains("press Esc"));
            } else {
                QCOMPARE(continuous->text(), QString("Auto translate"));
                QVERIFY(continuous->toolTip().startsWith("Auto translate is on"));
            }
            // Pressed again: off.
            button->click();
            QCOMPARE(sent["action"].toString(), mode);
            window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 2}});
            QVERIFY(!button->isChecked() && !onceEntry->isChecked() && !autoEntry->isChecked());
            QCOMPARE(once->text(), QString("Translate next selection"));
            QCOMPARE(once->property("glyph").toString(), QString("select"));
            QCOMPARE(status->text(), QString("Ready"));
            // Esc in the translator turns it off before it leaves a field or hides the window.
            window.receive({{"type", "listening"}, {"mode", mode}, {"generation", 3}});
            messages.clear();
            source->setFocus();
            QTest::keyClick(source, Qt::Key_Escape);
            QCOMPARE(sent["type"].toString(), QString("action"));
            QCOMPARE(sent["action"].toString(), mode);
            QVERIFY(window.isVisible());
            QVERIFY(source->hasFocus());
            window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 4}});
        }
        // A selection made while Auto translate runs lands in the open translator, which stays
        // where it is; the compact popup is for a closed translator.
        window.receive({{"type", "listening"}, {"mode", "continuous"}, {"generation", 5}});
        window.receive({{"type", "selected"}, {"text", "Selected text"}, {"request_id", "s-1"}});
        QVERIFY(window.isVisible());
        QCOMPARE(window.size(), size);
        QCOMPARE(source->toPlainText(), QString("Selected text"));
        auto *quickText = window.findChild<QPlainTextEdit *>("quickTranslation");
        QVERIFY(!quickText || !quickText->window()->isVisible());
        window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 6}});
        // Hidden by the user, the translator stays hidden: the popup shows the next result.
        window.hide();
        window.receive({{"type", "listening"}, {"mode", "once"}, {"generation", 7}});
        QVERIFY(!window.isVisible());
        window.receive({{"type", "listening"}, {"mode", "off"}, {"generation", 8}});
        window.receive({{"type", "selected"}, {"text", "Another text"}, {"request_id", "s-2"}});
        QVERIFY(!window.isVisible());
        quickText = window.findChild<QPlainTextEdit *>("quickTranslation");
        QVERIFY(quickText && quickText->window()->isVisible());
        quickText->window()->hide();
    }
    // The bar's names fit whole in a wide translator, in English and in Russian, also while
    // waiting for a selection; a narrower one shows some as glyphs, never clipped names.
    void action_bar_names_fit_in_english_and_russian() {
        const auto renders = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        for (const QString &qm : {QString(), QString(":/i18n/ranslator_ru.qm")}) {
            QTranslator catalog;
            if (!qm.isEmpty()) {
                if (!catalog.load(qm)) {
                    qWarning("No Russian catalog in this build; English only.");
                    continue;
                }
                QCoreApplication::installTranslator(&catalog);
            }
            const auto restore =
                qScopeGuard([&catalog] { QCoreApplication::removeTranslator(&catalog); });
            const QString language = qm.isEmpty() ? "en" : "ru";
            auto config = defaults();
            config["reduce_motion"] = true;
            Window window(config, true);
            window.show();
            auto *bar = window.findChild<QWidget *>("actionBar");
            QVERIFY(bar);
            const auto check = [&](bool wide, const QString &state) {
                QCoreApplication::processEvents();
                QVERIFY(bar->width() <= 1040);
                for (auto *button : bar->findChildren<QPushButton *>()) {
                    if (button->objectName() == "moreActions" || button->isHidden())
                        continue;
                    const auto name = QString("%1 %2 %3: %4 < %5")
                                          .arg(language, state, button->accessibleName())
                                          .arg(button->width())
                                          .arg(button->sizeHint().width());
                    if (wide)
                        QVERIFY2(!button->text().isEmpty(), qPrintable(name));
                    QVERIFY2(button->text().isEmpty() ||
                                 button->width() >= button->sizeHint().width(),
                             qPrintable(name));
                    QVERIFY2(button->geometry().right() <= bar->width(), qPrintable(name));
                }
            };
            for (const int width : {1400, 1000, 564, 420}) {
                window.resize(width, 720);
                for (const QString mode : {"off", "once"}) {
                    window.receive({{"type", "listening"}, {"mode", mode}, {"generation", 1}});
                    // The bar reaches its 1040 px cap in a wide window.
                    check(width >= 1400, mode);
                    // Waiting keeps its name in the default window.
                    if (mode == "once" && width >= 564)
                        QVERIFY2(
                            !window.findChild<QPushButton *>("nextSelection")->text().isEmpty(),
                            qPrintable(language));
                    if (!renders.isEmpty())
                        Design::preview(&window).save(QString("%1/action-bar-%2-%3-%4.png")
                                                          .arg(renders, language)
                                                          .arg(width)
                                                          .arg(mode));
                }
            }
        }
    }
    // A capture mode hides the translator only while it runs. However it ends (done, Esc,
    // pressed again, cancelled, failed or handed over to another mode), the translator comes
    // back as it was: size, text and focus. One that was closed stays closed.
    void capture_modes_bring_the_translator_back_as_it_was() {
#ifdef Q_OS_LINUX
        // A fake Spectacle: "fail" exits with an error, "cancel" leaves without a picture as
        // Esc in its area selector does, anything else writes the picture shortly after.
        QTemporaryDir temporary;
        const auto imagePath = temporary.filePath("screen.png");
        QVERIFY(visualSearchScreen({800, 600}).save(imagePath));
        QFile script(temporary.filePath("spectacle"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n"
                     "if [ \"$RANSLATOR_TEST_SPECTACLE\" = fail ]; then echo 'KWin refused the "
                     "screenshot' >&2; exit 1; fi\n"
                     "[ \"$RANSLATOR_TEST_SPECTACLE\" = cancel ] && exit 0\n"
                     "out=; while [ \"$#\" -gt 0 ]; do [ \"$1\" = --output ] && out=$2; shift; "
                     "done\n(sleep 0.1; cp -- \"$RANSLATOR_TEST_IMAGE\" \"$out\") &\nexit 0\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto oldPath = qgetenv("PATH"), oldDesktop = qgetenv("XDG_CURRENT_DESKTOP");
        qputenv("PATH", temporary.path().toUtf8() + ":" + oldPath);
        qputenv("XDG_CURRENT_DESKTOP", "KDE");
        qputenv("RANSLATOR_TEST_IMAGE", imagePath.toUtf8());
        const auto restore = qScopeGuard([=] {
            qputenv("PATH", oldPath);
            qputenv("XDG_CURRENT_DESKTOP", oldDesktop);
            qunsetenv("RANSLATOR_TEST_IMAGE");
            qunsetenv("RANSLATOR_TEST_SPECTACLE");
            VisualSearch::openUrl = [](const QUrl &url) { return Desktop::openUrl(url); };
        });
        QList<QUrl> opened;
        VisualSearch::openUrl = [&opened](const QUrl &url) {
            opened.append(url);
            return true;
        };
        auto config = defaults();
        config["capture_mode"] = "region";
        config["popup_mode"] = true;
        auto modes = config["modes"].toObject();
        // The browser flow: Search image closes the overlay and opens the results page.
        modes["visual_search"] = QJsonObject{{"enabled", true}, { "results_in_app", false }};
        config["modes"] = modes;
        Window window(config, true);
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        // Focus starts in a language field, not where showing the translator puts it.
        auto *target = window.findChildren<QComboBox *>("language").value(1);
        auto *status = window.findChild<QLabel *>("status");
        QVERIFY(source && target && status);
        const auto snapshotView = []() -> QWidget * {
            for (auto *widget : QApplication::topLevelWidgets())
                if (auto *view = dynamic_cast<SnapshotView *>(widget); view && view->isVisible())
                    return view;
            return nullptr;
        };
        const auto view = [&](const QString &mode) -> QWidget * {
            if (mode == "snapshot")
                return snapshotView();
            for (auto *widget : QApplication::topLevelWidgets())
                if (widget->isVisible() &&
                    widget->objectName() == (mode == "screen_translate" ? "screenTranslateOverlay"
                                                                        : "visualSearchOverlay"))
                    return widget;
            return nullptr;
        };
        const auto press = [&](const QString &mode) {
            window.receive(mode == "snapshot" ? QJsonObject{{"type", "capture"}}
                                              : QJsonObject{{"type", "mode"},
                                                            { "mode",
                                                              mode }});
        };
        const auto settle = [] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QTest::qWait(20);
        };
        // Opens the translator at a remembered size, with text, focus in the target language.
        const auto prepare = [&] {
            window.launch({{ "_window", true }});
            if (QGuiApplication::platformName() == "offscreen")
                QApplication::setActiveWindow(&window);
            window.resize(720, 640);
            source->setPlainText("Text that stays");
            QTRY_VERIFY(source->hasFocus());
            QTest::qWait(10);
            target->lineEdit()->setFocus();
            QTRY_VERIFY(target->lineEdit()->hasFocus());
        };
        const auto returned = [&](const QSize &size, const char *what) {
            QTRY_VERIFY2(window.isVisible(), what);
            // Offscreen windows are not activated by the platform.
            if (QGuiApplication::platformName() == "offscreen")
                QApplication::setActiveWindow(&window);
            QCOMPARE(window.size(), size);
            QCOMPARE(source->toPlainText(), QString("Text that stays"));
            QTRY_VERIFY2(target->lineEdit()->hasFocus(), what);
        };
        for (const QString mode : {"snapshot", "screen_translate", "visual_search"}) {
            const QByteArray name = mode.toUtf8();
            const char *what = name.constData();
            // Esc in the mode's view.
            prepare();
            auto size = window.size();
            press(mode);
            QTRY_VERIFY_WITH_TIMEOUT(view(mode), 5000);
            QVERIFY(!window.isVisible());
            messages.clear();
            QTest::keyClick(view(mode), Qt::Key_Escape);
            settle();
            returned(size, what);
            if (mode == "snapshot") {
                // Leaving Snapshot stops its work and names nothing as stopped when nothing
                // was running.
                QVERIFY(std::any_of(messages.begin(), messages.end(), [](const auto &message) {
                    return message["type"] == "cancel";
                }));
                auto *progress = window.findChild<QProgressBar *>();
                QVERIFY(progress);
                const auto stopped = UiText::tr("Stopped. Your text stays here.");
                // A translation typed before is still running: it is named as stopped.
                window.receive({{"type", "busy"}, {"text", "Working…"}});
                window.receive({{"type", "cancelled"}});
                QCOMPARE(status->text(), stopped);
                QVERIFY(progress->isHidden());
                // Nothing running, as after Snapshot's text was read: the status no longer
                // says "Working…" and names nothing as stopped.
                window.receive({{"type", "listening"}, {"mode", "off"}});
                window.receive({{"type", "busy"}, {"text", "Working…"}});
                window.receive({{"type", "ocr"}, {"path", "/nonexistent.png"}});
                window.receive({{"type", "cancelled"}});
                QCOMPARE(status->text(), UiText::tr("Ready"));
            }
            // The same button, tray entry or shortcut pressed again.
            prepare();
            size = window.size();
            press(mode);
            QTRY_VERIFY_WITH_TIMEOUT(view(mode), 5000);
            press(mode);
            settle();
            QVERIFY2(!view(mode), what);
            returned(size, what);
            // Spectacle's area selector cancelled.
            qputenv("RANSLATOR_TEST_SPECTACLE", "cancel");
            prepare();
            size = window.size();
            press(mode);
            QTRY_VERIFY_WITH_TIMEOUT(window.isVisible(), 5000);
            QVERIFY(!view(mode));
            returned(size, what);
            // The screenshot failed: the translator comes back and says why.
            qputenv("RANSLATOR_TEST_SPECTACLE", "fail");
            prepare();
            size = window.size();
            press(mode);
            QTRY_VERIFY_WITH_TIMEOUT(status->text().contains("KWin refused the screenshot"), 5000);
            returned(size, what);
            auto *quickText = window.findChild<QPlainTextEdit *>("quickTranslation");
            QVERIFY(!quickText || !quickText->window()->isVisible());
            // Stopped while the screenshot is taken.
            qputenv("RANSLATOR_TEST_SPECTACLE", "late");
            prepare();
            size = window.size();
            press(mode);
            QTRY_VERIFY(!window.isVisible());
            window.receive({{"type", "cancelled"}});
            settle();
            returned(size, what);
            QTest::qWait(250); // The late picture is ignored.
            QVERIFY(!view(mode));
            // A translator that was closed stays closed, whatever ends the mode.
            window.hide();
            press(mode);
            QTRY_VERIFY_WITH_TIMEOUT(view(mode), 5000);
            QTest::keyClick(view(mode), Qt::Key_Escape);
            settle();
            QTest::qWait(50);
            QVERIFY2(!window.isVisible(), what);
            qputenv("RANSLATOR_TEST_SPECTACLE", "fail");
            press(mode);
            QTest::qWait(300);
            QVERIFY2(!window.isVisible(), what);
            qputenv("RANSLATOR_TEST_SPECTACLE", "late");
            if (quickText)
                quickText->window()->hide();
        }
        // Done: Search area opens its results and Snapshot hands over to Translate screen; the
        // translator stays away while a mode runs and returns once the last one ends.
        prepare();
        auto size = window.size();
        press("visual_search");
        QTRY_VERIFY_WITH_TIMEOUT(view("visual_search"), 5000);
        auto *search = view("visual_search");
        search->resize(800, 600);
        drag(search, {{100, 100}, {300, 250}});
        QVERIFY(visualAction(search, "search"));
        visualAction(search, "search")->click();
        QCOMPARE(sent["type"].toString(), QString("visual_search_upload"));
        window.receive({{"type", "visual_search_url"},
                        {"id", sent["id"]},
                        {"url", "https://example.invalid/results"}});
        settle();
        QCOMPARE(opened.size(), 1);
        returned(size, "visual_search done");
        prepare();
        size = window.size();
        press("snapshot");
        QTRY_VERIFY_WITH_TIMEOUT(view("snapshot"), 5000);
        auto *toScreen = view("snapshot")->findChild<QPushButton *>("snapshotScreenTranslate");
        QVERIFY(toScreen);
        toScreen->click();
        settle();
        QVERIFY(view("screen_translate"));
        QVERIFY(!window.isVisible());
        QTest::keyClick(view("screen_translate"), Qt::Key_Escape);
        settle();
        returned(size, "snapshot then screen_translate");
#else
        QSKIP("Spectacle is a Linux capture backend.");
#endif
    }
    // Settings open with the translator: a capture mode hides both before the screenshot, and
    // they return in their stacking order, the one that was active last (on top) with its focus.
    // Settings open alone returns alone.
    void capture_modes_hide_settings_and_return_it_on_top() {
#ifdef Q_OS_LINUX
        QTemporaryDir temporary;
        const auto imagePath = temporary.filePath("screen.png");
        QVERIFY(visualSearchScreen({800, 600}).save(imagePath));
        QFile script(temporary.filePath("spectacle"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        // A fake Spectacle that writes the picture shortly after it is asked.
        script.write("#!/bin/sh\n"
                     "out=; while [ \"$#\" -gt 0 ]; do [ \"$1\" = --output ] && out=$2; shift; "
                     "done\n(sleep 0.1; cp -- \"$RANSLATOR_TEST_IMAGE\" \"$out\") &\nexit 0\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto oldPath = qgetenv("PATH"), oldDesktop = qgetenv("XDG_CURRENT_DESKTOP");
        qputenv("PATH", temporary.path().toUtf8() + ":" + oldPath);
        qputenv("XDG_CURRENT_DESKTOP", "KDE");
        qputenv("RANSLATOR_TEST_IMAGE", imagePath.toUtf8());
        const auto restore = qScopeGuard([=] {
            qputenv("PATH", oldPath);
            qputenv("XDG_CURRENT_DESKTOP", oldDesktop);
            qunsetenv("RANSLATOR_TEST_IMAGE");
        });
        auto config = defaults();
        config["capture_mode"] = "region";
        Window window(config, true);
        window.launch({{ "_window", true }});
        QTRY_VERIFY(window.isVisible());
        QPointer<QDialog> dialog = openSettingsDialog(window);
        QVERIFY(dialog);
        auto *typing = dialog->findChild<QCheckBox *>("translateAsYouType");
        QVERIFY(typing);
        // The order in which the windows are shown again.
        struct Watcher : QObject {
            QWidget *translator, *settings;
            QStringList shown;
            Watcher(QWidget *translator, QWidget *settings)
                : translator(translator), settings(settings) {}
            bool eventFilter(QObject *watched, QEvent *event) override {
                if (event->type() == QEvent::Show && watched == translator)
                    shown.append("translator");
                if (event->type() == QEvent::Show && watched == settings)
                    shown.append("settings");
                return false;
            }
        } watcher(&window, dialog);
        window.installEventFilter(&watcher);
        dialog->installEventFilter(&watcher);
        const auto view = []() -> QWidget * {
            for (auto *widget : QApplication::topLevelWidgets())
                if (widget->isVisible() && (dynamic_cast<SnapshotView *>(widget) ||
                                            widget->objectName() == "screenTranslateOverlay" ||
                                            widget->objectName() == "visualSearchOverlay"))
                    return widget;
            return nullptr;
        };
        const auto press = [&](const QString &mode) {
            window.receive(mode == "snapshot" ? QJsonObject{{"type", "capture"}}
                                              : QJsonObject{{"type", "mode"},
                                                            { "mode",
                                                              mode }});
        };
        // Offscreen windows are not activated by the platform: activate them in this order.
        const auto activate = [&](QList<QWidget *> order) {
            for (auto *widget : order) {
                QApplication::setActiveWindow(widget);
                QTRY_COMPARE(QApplication::activeWindow(), widget);
            }
        };
        for (const QString mode : {"snapshot", "screen_translate", "visual_search"}) {
            const QByteArray name = mode.toUtf8();
            const char *what = name.constData();
            // Settings active over the translator, its checkbox focused.
            activate({&window, dialog});
            typing->setFocus();
            QTRY_VERIFY(typing->hasFocus());
            press(mode);
            QTRY_VERIFY2(view(), what);
            QVERIFY2(!window.isVisible() && !dialog->isVisible(), what);
            watcher.shown.clear();
            QTest::keyClick(view(), Qt::Key_Escape);
            QTRY_VERIFY2(window.isVisible() && dialog->isVisible(), what);
            QCOMPARE(watcher.shown, QStringList({"translator", "settings"}));
            QCOMPARE(dialog->focusWidget(), typing);
            // The translator active over Settings comes back last.
            activate({dialog, &window});
            press(mode);
            QTRY_VERIFY2(view(), what);
            QVERIFY2(!window.isVisible() && !dialog->isVisible(), what);
            watcher.shown.clear();
            QTest::keyClick(view(), Qt::Key_Escape);
            QTRY_VERIFY2(window.isVisible() && dialog->isVisible(), what);
            QCOMPARE(watcher.shown, QStringList({"settings", "translator"}));
            // Settings open, the translator closed: only Settings returns.
            window.hide();
            activate({dialog});
            press(mode);
            QTRY_VERIFY2(view(), what);
            QVERIFY2(!dialog->isVisible(), what);
            watcher.shown.clear();
            QTest::keyClick(view(), Qt::Key_Escape);
            QTRY_VERIFY2(dialog->isVisible(), what);
            QTest::qWait(50);
            QVERIFY2(!window.isVisible(), what);
            QCOMPARE(watcher.shown, QStringList({"settings"}));
            window.launch({{ "_window", true }});
            QTRY_VERIFY(window.isVisible());
        }
        // The translator opened while a mode runs (as with a result) stays as it is; Settings
        // returns without taking the activation from it.
        activate({dialog, &window});
        press("snapshot");
        QTRY_VERIFY(view());
        QVERIFY(!window.isVisible() && !dialog->isVisible());
        window.launch({{ "_window", true }});
        QTRY_VERIFY(window.isVisible());
        watcher.shown.clear();
        QTest::keyClick(view(), Qt::Key_Escape);
        QTRY_VERIFY(dialog->isVisible());
        QCOMPARE(watcher.shown, QStringList({"settings"}));
        QVERIFY(window.isVisible());
        dialog->removeEventFilter(&watcher);
        window.removeEventFilter(&watcher);
#else
        QSKIP("Spectacle is a Linux capture backend.");
#endif
    }
    void snapshot_reader_preserves_other_cards_and_shift_selection() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(20);
        view->setWords({QJsonObject{{"x", 60},
                                    {"y", 220},
                                    {"width", 100},
                                    {"height", 24},
                                    {"line", "1"},
                                    {"text", "First"}},
                        QJsonObject{{"x", 60},
                                    {"y", 380},
                                    {"width", 100},
                                    {"height", 24},
                                    {"line", "2"},
                                    {"text", "Second"}}});
        const double scale = qMin(view->width() / 800.0, view->height() / 600.0);
        const QPoint origin((view->width() - 800 * scale) / 2, (view->height() - 600 * scale) / 2);
        QList<QJsonObject> requests;
        for (int y : {220, 380}) {
            QTest::mousePress(view, Qt::LeftButton, Qt::ShiftModifier,
                              origin + QPoint(55 * scale, (y - 5) * scale));
            QTest::mouseRelease(view, Qt::LeftButton, Qt::ShiftModifier,
                                origin + QPoint(165 * scale, (y + 28) * scale));
            requests.append(sent);
        }
        auto *first = static_cast<SnapshotCard *>(view->findChild<QWidget *>("snapshotCard1"));
        auto *second = view->findChild<QWidget *>("snapshotCard2");
        QVERIFY(first && second);
        auto response = requests[0];
        response["phase"] = "translation";
        response["text"] = QString("A long translation for comfortable reading.\n").repeated(120);
        response["source"] = "en";
        response["target"] = "ru";
        view->receiveRegion(response);
        auto *result = first->findChild<QPlainTextEdit *>();
        const QRect compact = first->geometry(), other = second->geometry();
        const auto before = messages.size();
        auto *reader = named(first, "Read this translation full screen");
        // Arrows out to the corners, then back in: full screen, as in the quick popup.
        QCOMPARE(reader->property("glyph").toString(), QString("expand"));
        reader->click();
        QVERIFY(first->isReading());
        QCOMPARE(reader->property("glyph").toString(), QString("collapse"));
        QCOMPARE(reader->accessibleName(), QString("Return to translation card"));
        QCOMPARE(first->geometry(), view->rect().adjusted(16, 16, -16, -16));
        QVERIFY(second->isVisible());
        QVERIFY(!second->isEnabled());
        QCOMPARE(result->toPlainText(), response["text"].toString());
        QVERIFY(result->verticalScrollBar()->maximum() > 0);
        // The overlay's exposed margin cannot create new regions or pan/zoom behind a reader.
        QTest::mouseClick(view, Qt::LeftButton, Qt::NoModifier, QPoint(4, 4));
        QTest::mousePress(view, Qt::RightButton, Qt::NoModifier, QPoint(4, 4));
        QTest::mouseMove(view, QPoint(12, 12));
        QTest::mouseRelease(view, Qt::RightButton, Qt::NoModifier, QPoint(12, 12));
        QWheelEvent wheel(QPointF(4, 4), view->mapToGlobal(QPoint(4, 4)), QPoint(), QPoint(0, 120),
                          Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(view, &wheel);
        QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(view, Qt::Key_Return);
        QVERIFY(first->isReading());
        QCOMPARE(view->findChildren<QWidget *>(QRegularExpression("^snapshotCard[0-9]+$")).size(),
                 2);
        QCOMPARE(first->geometry(), view->rect().adjusted(16, 16, -16, -16));
        // Dropdown navigation takes priority over reader shortcuts.
        auto *source =
            qobject_cast<LanguagePicker *>(first->findChild<QComboBox *>("snapshotSourceLanguage"));
        QVERIFY(source);
        source->showPopup();
        QTRY_VERIFY(source->isListVisible());
        QCOMPARE(LanguagePicker::active(), source);
        QTest::keyClick(result, Qt::Key_Shift);
        QVERIFY(first->isReading());
        QTest::keyClick(source->lineEdit(), Qt::Key_Escape);
        QTRY_VERIFY(!source->isListVisible());
        QVERIFY(first->isReading());
        result->setFocus();
        auto cursor = result->textCursor();
        cursor.movePosition(QTextCursor::Start);
        result->setTextCursor(cursor);
        QTest::keyPress(result, Qt::Key_Shift);
        QTest::keyClick(result, Qt::Key_Right, Qt::ShiftModifier);
        QTest::keyRelease(result, Qt::Key_Shift);
        QVERIFY(first->isReading());
        QVERIFY(result->textCursor().hasSelection());
        QTest::keyPress(result, Qt::Key_Shift);
        QTest::mouseClick(result->viewport(), Qt::LeftButton, Qt::ShiftModifier, QPoint(60, 20));
        QTest::keyRelease(result, Qt::Key_Shift);
        QVERIFY(first->isReading());
        QTest::keyPress(result, Qt::Key_Shift);
        QVERIFY(first->isReading());
        QTest::keyRelease(result, Qt::Key_Shift);
        QVERIFY(!first->isReading());
        QCOMPARE(first->geometry(), compact);
        QCOMPARE(second->geometry(), other);
        QVERIFY(second->isEnabled());
        named(first, "Read this translation full screen")->click();
        QTest::keyClick(result, Qt::Key_Escape);
        QVERIFY(!first->isReading());
        QVERIFY(view->isVisible());
        QCOMPARE(view->findChildren<QWidget *>(QRegularExpression("^snapshotCard[0-9]+$")).size(),
                 2);
        QCOMPARE(result->toPlainText(), response["text"].toString());
        for (const auto &message : messages.mid(before))
            QVERIFY(message["type"] != "snapshot_end" && message["type"] != "snapshot_request");
        view->close();
    }
    void translation_widgets_resize_and_quick_reader_restores_the_widget() {
        auto resizeBy = [](QWidget *widget, QPoint delta) {
            auto *handle = widget->findChild<QWidget *>("translationResizeHandle");
            QVERIFY(handle);
            const QPoint origin = handle->rect().center();
            const QPoint end = handle->mapToGlobal(origin) + delta;
            QTest::mousePress(handle, Qt::LeftButton, Qt::NoModifier, origin);
            QMouseEvent move(QEvent::MouseMove, handle->mapFromGlobal(end), end, Qt::NoButton,
                             Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(handle, &move);
            QMouseEvent release(QEvent::MouseButtonRelease, handle->mapFromGlobal(end), end,
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(handle, &release);
        };
        QWidget surface;
        surface.resize(900, 700);
        SnapshotCard card(&surface, 1, QColor("#477edb"));
        card.move(20, 100);
        surface.show();
        card.show();
        const QSize cardSize = card.size();
        resizeBy(&card, QPoint(65, 50));
        QCOMPARE(card.size(), cardSize + QSize(65, 50));
        surface.hide();
        bool dismissed = false;
        QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [&] { dismissed = true; });
        popup.begin(defaults());
        popup.display({{"text", "Short"}, {"source", "en"}, {"target", "ru"}});
        popup.move(10, 10);
        const QSize compactSize = popup.size();
        resizeBy(&popup, QPoint(60, 45));
        QCOMPARE(popup.size(), compactSize + QSize(60, 45));
        const QRect compact = popup.geometry();
        popup.display({{"text", QString("Long reading text.\n").repeated(100)},
                       {"source", "en"},
                       {"target", "ru"}});
        QCOMPARE(popup.geometry(), compact); // New results retain the user's chosen size.
        auto *result = popup.findChild<QPlainTextEdit *>("quickTranslation");
        named(&popup, "Read translation full screen")->click();
        QVERIFY(popup.isReading());
        QVERIFY(result->verticalScrollBar()->maximum() > 0);
        QTest::keyClick(result, Qt::Key_Escape);
        QVERIFY(!popup.isReading());
        QVERIFY(popup.isVisible());
        QVERIFY(!dismissed);
        QCOMPARE(popup.geometry(), compact);
        named(&popup, "Read translation full screen")->click();
        QTest::keyPress(result, Qt::Key_Shift);
        QVERIFY(popup.isReading());
        QTest::keyRelease(result, Qt::Key_Shift);
        QVERIFY(!popup.isReading());
        QVERIFY(!dismissed);
        QCOMPARE(popup.geometry(), compact);
    }
    void snapshot_all_actions_are_visible_and_translate_without_opening_zoom_controls() {
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        auto *all = named(view, "Select all");
        auto *translateAll = named(view, "Translate all");
        QVERIFY(all && translateAll);
        QVERIFY(all->isVisible() && translateAll->isVisible());
        QVERIFY(!all->isEnabled() && !translateAll->isEnabled());
        view->setWords({QJsonObject{{"x", 80},
                                    {"y", 220},
                                    {"width", 100},
                                    {"height", 24},
                                    {"line", "1"},
                                    {"text", "All text"}}});
        QVERIFY(all->isEnabled() && translateAll->isEnabled());
        translateAll->click();
        QCOMPARE(sent["type"].toString(), QString("ocr_selected"));
        QCOMPARE(sent["text"].toString(), QString("All text"));
        view->close();
    }
    void autostart_tray_and_settings_follow_actual_registration_and_failed_changes() {
#ifdef Q_OS_LINUX
        QTemporaryDir directory;
        Autostart::Environment env;
        env.configHome = directory.path();
        env.executable = QCoreApplication::applicationFilePath();
        Autostart startup(env);
        Window window(defaults(), true, &startup);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        named(dialog, "Startup")->click();
        auto *toggle = dialog->findChild<QCheckBox *>("autostartToggle");
        auto *action = window.findChild<QAction *>("autostartAction");
        QVERIFY(toggle && action);
        QVERIFY(!toggle->isChecked() && !action->isChecked());
        action->trigger();
        QVERIFY(startup.isBusy());
        QVERIFY(!toggle->isEnabled() && !action->isEnabled());
        // Closing/reopening settings during the operation must not update stale widgets.
        dialog->deleteLater();
        QCoreApplication::sendPostedEvents(dialog, QEvent::DeferredDelete);
        named(&window, "Open settings")->click();
        dialog = window.findChild<QDialog *>();
        named(dialog, "Startup")->click();
        toggle = dialog->findChild<QCheckBox *>("autostartToggle");
        QTRY_VERIFY(!startup.isBusy());
        QVERIFY(toggle->isChecked() && action->isChecked());
        QVERIFY(toggle->isEnabled() && action->isEnabled());
        const auto path = directory.path() + "/autostart/io.github.ranslator.Ranslator.desktop";
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("[Desktop Entry]\nHidden=true\n");
        file.close();
        startup.refresh();
        QVERIFY(!toggle->isChecked() && !action->isChecked());
        // Assistive clients can invoke either advertised checkbox action. Both must
        // register the change, rather than only changing the visible check mark.
        auto *accessible = QAccessible::queryAccessibleInterface(toggle);
        QVERIFY(accessible && accessible->actionInterface());
        auto *actions = accessible->actionInterface();
        actions->doAction(QAccessibleActionInterface::toggleAction());
        QVERIFY(startup.isBusy());
        QTRY_VERIFY(!startup.isBusy());
        QVERIFY(toggle->isChecked() && action->isChecked());
        QVERIFY(startup.state().enabled);
        actions->doAction(QAccessibleActionInterface::pressAction());
        QTRY_VERIFY(!toggle->isChecked() && !action->isChecked());
        QTRY_VERIFY(!startup.isBusy());
        QVERIFY(!startup.state().enabled);
        QVERIFY(QFile::remove(path));
        QVERIFY(QDir(directory.path() + "/autostart").removeRecursively());
        QFile obstruction(directory.path() + "/autostart");
        QVERIFY(obstruction.open(QIODevice::WriteOnly));
        obstruction.close();
        toggle->click();
        QTRY_VERIFY(!startup.isBusy());
        QVERIFY(!toggle->isChecked() && !action->isChecked());
        QVERIFY(dialog->findChild<QLabel *>("autostartDetail")->text().contains("Cannot"));
#else
        QSKIP("This fixture writes a private XDG profile; macOS requires its native test machine.");
#endif
    }

  private:
    // Visual search: a synthetic "screen" with shapes and text; never the real desktop.
    static QImage visualSearchScreen(QSize size) {
        QImage image(size, QImage::Format_RGB32);
        QPainter p(&image);
        p.setRenderHint(QPainter::Antialiasing);
        QLinearGradient sky(0, 0, size.width(), size.height());
        sky.setColorAt(0, QColor("#dfe9f7"));
        sky.setColorAt(1, QColor("#f7efe4"));
        p.fillRect(image.rect(), sky);
        const qreal s = size.width() / 1440.0;
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::white);
        p.drawRoundedRect(QRectF(80 * s, 70 * s, 1280 * s, 760 * s), 18 * s, 18 * s);
        p.setBrush(QColor("#d8342c"));
        p.drawEllipse(QPointF(520 * s, 380 * s), 150 * s, 150 * s);
        p.setBrush(QColor("#2f6f4f"));
        p.drawRect(QRectF(380 * s, 560 * s, 280 * s, 24 * s));
        QFont font = p.font();
        font.setPixelSize(int(46 * s));
        font.setBold(true);
        p.setFont(font);
        p.setPen(QColor("#1d1d1f"));
        p.drawText(QPointF(820 * s, 300 * s), "Synthetic poster");
        font.setPixelSize(int(26 * s));
        font.setBold(false);
        p.setFont(font);
        p.setPen(QColor("#4a4a50"));
        p.drawText(QPointF(820 * s, 360 * s), "Red circle on a white card");
        p.drawText(QPointF(820 * s, 400 * s), "Hello Lens - test image");
        return image;
    }
    struct VisualSearchHost {
        QList<QJsonObject> sent;
        QStringList statuses, translated;
        QList<QUrl> opened;
        QTemporaryDir directory;
        explicit VisualSearchHost(QJsonObject options = {}) {
            Modes::Host host;
            host.config = [options] {
                return QJsonObject{{"modes", QJsonObject{{"visual_search", options}}}};
            };
            host.send = [this](QJsonObject message) { sent.append(message); };
            host.status = [this](QString text) { statuses.append(text); };
            host.translateText = [this](QString text) { translated.append(text); };
            host.temporaryDirectory = [this] { return directory.path(); };
            Modes::setHost(host);
            VisualSearch::openUrl = [this](const QUrl &url) {
                opened.append(url);
                return true;
            };
        }
        ~VisualSearchHost() {
            if (auto *overlay = VisualSearch::overlay())
                overlay->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            // Images still being written for a closed overlay are removed when they arrive.
            Background::settle();
            Modes::setHost({});
        }
    };
    static QPushButton *visualAction(QWidget *overlay, const QString &name) {
        for (auto *button : overlay->findChildren<QPushButton *>())
            if (button->property("visualSearchAction").toString() == name)
                return button;
        return nullptr;
    }
    static void drag(QWidget *widget, const QList<QPoint> &points) {
        QTest::mousePress(widget, Qt::LeftButton, {}, points.first());
        for (const auto &point : points.mid(1))
            QTest::mouseMove(widget, point);
        QTest::mouseRelease(widget, Qt::LeftButton, {}, points.last());
    }
    static QWidget *openVisualSearch(QSize image = {800, 600}) {
        VisualSearch::captured(visualSearchScreen(image), nullptr);
        auto *overlay = VisualSearch::overlay();
        if (overlay)
            overlay->resize(800, 600);
        return overlay;
    }
    static void closeVisualSearch() {
        if (auto *overlay = VisualSearch::overlay())
            overlay->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // The results panel inside a Search area overlay (builds with WebEngine, or fake views).
    static SearchPanel::Panel *panelOf(QWidget *overlay) {
        return overlay ? static_cast<SearchPanel::Panel *>(overlay->findChild<QWidget *>(
                             "searchPanel", Qt::FindDirectChildrenOnly))
                       : nullptr;
    }

  private slots:
    void mode_overlays_close_before_a_new_screenshot() {
        VisualSearchHost host({{"results_in_app", false}});
        QVERIFY(!Modes::closeOverlays());
        QImage screen(640, 400, QImage::Format_RGB32);
        screen.fill(Qt::white);
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        QPointer<QWidget> translated;
        for (auto *widget : QApplication::topLevelWidgets())
            if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                translated = widget;
        QVERIFY(translated);
        QPointer<QWidget> search = openVisualSearch();
        QVERIFY(search && search->isVisible());
        drag(search, {{100, 100}, {300, 250}});
        visualAction(search, "search")->click(); // A request in flight is cancelled, too.
        // `Window::capture` calls this first, so neither overlay is in the new screenshot.
        QVERIFY(Modes::closeOverlays());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!translated);
        QVERIFY(!search && !VisualSearch::overlay());
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_cancel");
        QVERIFY(!Modes::closeOverlays());
    }
    void visual_search_drag_and_lasso_select_the_area_in_device_pixels() {
        VisualSearchHost host({{"results_in_app", false}});
        auto *overlay = openVisualSearch({1600, 1200});
        QVERIFY(overlay);
        auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
        QVERIFY(bar && !bar->isVisible());
        drag(overlay, {{100, 100}, {200, 180}, {300, 250}});
        QVERIFY(bar->isVisible());
        QVERIFY(!bar->geometry().intersects(QRect(100, 100, 200, 150)));
        visualAction(overlay, "search")->click();
        QCOMPARE(host.sent.size(), 1);
        const auto upload = host.sent.last();
        QCOMPARE(upload["type"].toString(), "visual_search_upload");
        QCOMPARE(upload["engine"].toString(), "google");
        // The 2x screenshot keeps its device pixels.
        QCOMPARE(QImage(upload["path"].toString()).size(), QSize(400, 300));
        // Closing while the upload runs cancels it.
        closeVisualSearch();
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_cancel");
        QCOMPARE(host.sent.last()["id"], upload["id"]);

        // A scribbled circle selects the stroke's bounds with a little room.
        overlay = openVisualSearch();
        QList<QPoint> circle;
        for (int step = 0; step <= 40; ++step) {
            const double angle = step * 2 * M_PI / 36;
            circle << QPoint(400 + 100 * std::cos(angle), 300 + 60 * std::sin(angle));
        }
        drag(overlay, circle);
        visualAction(overlay, "search")->click();
        const QImage lasso(host.sent.last()["path"].toString());
        QVERIFY2(qAbs(lasso.width() - 220) <= 4 && qAbs(lasso.height() - 140) <= 4,
                 qPrintable(QString("%1x%2").arg(lasso.width()).arg(lasso.height())));
        closeVisualSearch();

        // A click is not a selection.
        overlay = openVisualSearch();
        drag(overlay, {{50, 50}, {52, 51}});
        QVERIFY(!overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        QTest::keyClick(overlay, Qt::Key_Escape);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
    }
    void visual_search_selection_moves_and_resizes_with_handles() {
        VisualSearchHost host;
        auto *overlay = openVisualSearch();
        drag(overlay, {{100, 100}, {300, 250}});
        drag(overlay, {{300, 250}, {350, 300}, {400, 350}}); // bottom-right handle
        drag(overlay, {{250, 225}, {260, 235}, {270, 245}}); // move from the middle
        visualAction(overlay, "copy")->click();
        QCOMPARE(QApplication::clipboard()->image().size(), QSize(300, 250));
        QCOMPARE(host.statuses.last(), UiText::tr("Image copied."));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
    }
    void visual_search_routes_results_errors_and_text_actions() {
        VisualSearchHost host({{"engine", "bing"}, {"results_in_app", false}});
        auto *overlay = openVisualSearch();
        drag(overlay, {{100, 100}, {300, 250}});
        auto *engine = overlay->findChild<QComboBox *>("visualSearchEngineChoice");
        QCOMPARE(engine->currentData().toString(), "bing");
        QTest::keyClick(overlay, Qt::Key_Return);
        const auto upload = host.sent.last();
        QCOMPARE(upload["engine"].toString(), "bing");
        QVERIFY(!visualAction(overlay, "search")->isEnabled());
        // A stale reply is ignored; an error keeps the overlay and offers pasting instead.
        Modes::receive({{"type", "visual_search_url"},
                        {"id", upload["id"].toInt() - 1},
                        {"url", "https://www.bing.com/old"}});
        QVERIFY(host.opened.isEmpty());
        auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
        const QRect place = bar->geometry();
        auto *primary = visualAction(overlay, "search");
        Modes::receive({{"type", "visual_search_error"},
                        {"id", upload["id"]},
                        {"engine", "bing"},
                        {"text", "Bing Visual Search did not answer in time."},
                        {"fallback_url", "https://www.bing.com/images"}});
        auto *status = overlay->findChild<QLabel *>("visualSearchStatus");
        QVERIFY(status->isVisible() && status->text().contains("in time"));
        // The primary action becomes Retry and the bar keeps its size and place; pasting on
        // the engine's page moves into the overflow menu.
        QCOMPARE(primary->text(), UiText::tr("Retry"));
        QVERIFY(primary->isEnabled());
        QCOMPARE(bar->geometry(), place);
        auto *paste = overlay->findChild<QAction *>("visualSearchPaste");
        QVERIFY(paste && paste->isVisible());
        QCOMPARE(paste->text(), UiText::tr("Open %1 and paste").arg("Bing"));
        // Enter retries the same upload; a new engine is a new search, not a retry.
        QTest::keyClick(overlay, Qt::Key_Return);
        const auto retried = host.sent.last();
        QCOMPARE(retried["type"].toString(), "visual_search_upload");
        QCOMPARE(retried["engine"].toString(), "bing");
        QVERIFY(retried["id"].toInt() > upload["id"].toInt());
        QCOMPARE(primary->text(), UiText::tr("Search image"));
        QVERIFY(!paste->isVisible());
        QCOMPARE(bar->geometry(), place);
        Modes::receive({{"type", "visual_search_error"},
                        {"id", retried["id"]},
                        {"engine", "bing"},
                        {"text", "Bing Visual Search did not answer in time."},
                        {"fallback_url", "https://www.bing.com/images"}});
        QCOMPARE(primary->text(), UiText::tr("Retry"));
        QCOMPARE(bar->geometry(), place);
        // Every bar control has an accessible name.
        for (auto *button : bar->findChildren<QPushButton *>())
            QVERIFY2(!button->accessibleName().isEmpty(),
                     qPrintable(button->property("visualSearchAction").toString()));
        paste->trigger();
        QCOMPARE(host.opened.last(), QUrl("https://www.bing.com/images"));
        QCOMPARE(QApplication::clipboard()->image().size(), QSize(200, 150));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());

        // Bing results open in the browser; Google Lens and TinEye get the copied image to
        // paste, so the browser uploads it itself.
        const QList<std::tuple<QString, QString, bool>> results{
            {"bing", "https://www.bing.com/images/search?view=detailV2&insightsToken=x", false},
            {"google", "https://www.google.com/?olud", true},
            {"tineye", "https://tineye.com/", true}};
        for (const auto &[id, url, pasted] : results) {
            overlay = openVisualSearch();
            drag(overlay, {{100, 100}, {300, 250}});
            auto *choice = overlay->findChild<QComboBox *>("visualSearchEngineChoice");
            choice->setCurrentIndex(choice->findData(id));
            QCOMPARE(visualAction(overlay, "search")->toolTip().contains("Ctrl+V"), pasted);
            visualAction(overlay, "search")->click();
            QCOMPARE(host.sent.last()["engine"].toString(), id);
            QApplication::clipboard()->clear();
            Modes::receive({{"type", "visual_search_url"},
                            {"id", host.sent.last()["id"]},
                            {"engine", id},
                            {"url", url},
                            {"paste", pasted}});
            QCOMPARE(host.opened.last(), QUrl(url));
            QCOMPARE(!QApplication::clipboard()->image().isNull(), pasted);
            if (pasted)
                QVERIFY(host.statuses.last().contains(id == "google" ? "Google Lens" : "TinEye") &&
                        host.statuses.last().contains("Ctrl+V"));
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QVERIFY(!VisualSearch::overlay());
        }

        // A failed text request retries as a text request.
        overlay = openVisualSearch();
        drag(overlay, {{100, 100}, {300, 250}});
        visualAction(overlay, "text")->click();
        Modes::receive({{"type", "visual_search_error"},
                        {"id", host.sent.last()["id"]},
                        {"text", "No text found in the selected area."}});
        QVERIFY(!overlay->findChild<QAction *>("visualSearchPaste")->isVisible());
        visualAction(overlay, "search")->click();
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_ocr");
        QCOMPARE(host.sent.last()["purpose"].toString(), "search");
        closeVisualSearch();

        // Text search reads the text first.
        overlay = openVisualSearch();
        drag(overlay, {{100, 100}, {300, 250}});
        visualAction(overlay, "text")->click();
        const auto ocr = host.sent.last();
        QCOMPARE(ocr["type"].toString(), "visual_search_ocr");
        QCOMPARE(ocr["purpose"].toString(), "search");
        Modes::receive({{"type", "visual_search_text"},
                        {"id", ocr["id"]},
                        {"text", "Synthetic poster"},
                        {"url", "https://duckduckgo.com/?q=Synthetic%20poster"},
                        {"purpose", "search"}});
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
        QCOMPARE(host.opened.last(), QUrl("https://duckduckgo.com/?q=Synthetic%20poster"));
        QVERIFY(host.translated.isEmpty());
    }
    // The Rust core's answer to the last scan. `corners` are image pixels of the whole screen;
    // the file it read starts at `origin`.
    static QJsonObject qrCode(const QString &kind, const QString &text, QRect place,
                              QJsonObject more = {}) {
        const auto point = [](int x, int y) { return QJsonArray{x, y}; };
        more["kind"] = kind;
        more["text"] = text;
        more["corners"] = QJsonArray{
            point(place.left(), place.top()), point(place.left() + place.width(), place.top()),
            point(place.left() + place.width(), place.top() + place.height()),
            point(place.left(), place.top() + place.height())};
        if (!more.contains("fields"))
            more["fields"] = QJsonArray{};
        return more;
    }
    static QJsonObject qrField(const QString &name, const QString &value) {
        return {{"name", name}, {"value", value}};
    }
    static QPushButton *qrAction(QWidget *overlay, const QString &name) {
        auto *card = overlay->findChild<QWidget *>("qrCard");
        for (auto *button : card->findChildren<QPushButton *>())
            if (button->property("qrAction").toString() == name && !button->isHidden())
                return button;
        return nullptr;
    }
    static QString qrText(QWidget *overlay, const QString &name) {
        auto *field = overlay->findChild<QTextEdit *>(name);
        return field ? field->toPlainText() : QString();
    }
    // An overlay that keeps 800x600: shown first, as the offscreen platform then gives it the
    // size of its own screen.
    static QWidget *openForCodes(QSize image = {800, 600}) {
        auto *overlay = openVisualSearch(image);
        QCoreApplication::processEvents();
        overlay->resize(800, 600);
        QCoreApplication::processEvents();
        return overlay;
    }
    // Scans the whole screen and answers with `codes`.
    static void answerScan(VisualSearchHost &host, QWidget *overlay, const QJsonArray &codes) {
        visualAction(overlay, "scan-screen")->click();
        Background::settle();
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_qr");
        Modes::receive(
            {{"type", "visual_search_qr_codes"}, {"id", host.sent.last()["id"]}, {"codes", codes}});
    }
    void qr_codes_in_a_selection_show_a_card_without_asking() {
        VisualSearchHost host({{"results_in_app", false}});
        // A 2x screenshot: the selection is 400x300 image pixels at (200, 200).
        auto *overlay = openForCodes({1600, 1200});
        auto *card = overlay->findChild<QWidget *>("qrCard");
        auto *status = overlay->findChild<QLabel *>("visualSearchStatus");
        QVERIFY(card && !card->isVisible());
        drag(overlay, {{100, 100}, {200, 180}, {300, 250}});
        QVERIFY(host.sent.isEmpty());
        QTRY_VERIFY(!host.sent.isEmpty());
        const auto request = host.sent.last();
        QCOMPARE(request["type"].toString(), "visual_search_qr");
        const auto path = request["path"].toString();
        QVERIFY(path.endsWith(".pgm"));
        // The strip around the selection (50 pixels here) completes a code its edge cuts.
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readLine(), QByteArray("P5\n"));
        QCOMPARE(file.readLine(), QByteArray("500 400\n"));
        file.close();
        QVERIFY(status->isHidden() || status->text().isEmpty());

        // Codes are placed by their pixels; one outside the selection is not shown.
        const QString link = "https://example.com/menu?table=12";
        const QString stranger = "https://stranger.example/";
        Modes::receive(
            {{"type", "visual_search_qr_codes"},
             {"id", request["id"]},
             {"codes", QJsonArray{qrCode("url", stranger, {0, 0, 30, 30}, {{"url", stranger}}),
                                  qrCode("url", link, {150, 150, 100, 100}, {{"url", link}})}}});
        QVERIFY(card->isVisible());
        QCOMPARE(qrText(overlay, "qrCardHost"), "example.com");
        QCOMPARE(qrText(overlay, "qrCardText"), link);
        QVERIFY(!overlay->findChild<QWidget *>("qrCardPager")->isVisible());
        // Beside the selection and clear of the toolbar, which works as before.
        auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
        QVERIFY(bar->isVisible() && !card->geometry().intersects(bar->geometry()));
        QVERIFY(!card->geometry().intersects(QRect(100, 100, 200, 150)));
        QVERIFY(overlay->rect().contains(card->geometry()));
        QVERIFY(host.opened.isEmpty());
        // The code's frame is where the code is: image (300, 300)-(400, 400), overlay 150-200.
        const auto picture = overlay->grab().toImage();
        const auto dpr = picture.devicePixelRatio();
        QCOMPARE(picture.pixelColor(QPoint(144, 175) * dpr), Design::theme().accent);

        // Esc closes the card first; the selection stays.
        QTest::keyClick(overlay, Qt::Key_Escape);
        QVERIFY(!card->isVisible() && bar->isVisible());

        // Enter searches the area, also while a card is open beside it.
        const auto scans = [&host] {
            return std::count_if(host.sent.begin(), host.sent.end(), [](const auto &message) {
                return message["type"] == "visual_search_qr";
            });
        };
        const auto before = scans();
        drag(overlay, {{250, 225}, {260, 235}, {270, 245}});
        QTRY_COMPARE(scans(), before + 1);
        Modes::receive(
            {{"type", "visual_search_qr_codes"},
             {"id", host.sent.last()["id"]},
             {"codes", QJsonArray{qrCode("url", link, {150, 150, 100, 100}, {{"url", link}})}}});
        QVERIFY(card->isVisible());
        QTest::keyClick(overlay, Qt::Key_Return);
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_upload");
        QVERIFY(host.opened.isEmpty());
        closeVisualSearch();
    }
    void qr_scans_that_find_nothing_speak_only_when_asked() {
        VisualSearchHost host;
        auto *overlay = openForCodes();
        auto *card = overlay->findChild<QWidget *>("qrCard");
        auto *status = overlay->findChild<QLabel *>("visualSearchStatus");
        auto *scan = overlay->findChild<QWidget *>("visualSearchScan");
        QVERIFY(scan->isVisible());
        QVERIFY(!scan->geometry().intersects(status->geometry()));
        const auto answer = [&host](QJsonArray codes) {
            Modes::receive({{"type", "visual_search_qr_codes"},
                            {"id", host.sent.last()["id"]},
                            {"codes", codes}});
        };
        // The scan of a new selection stays silent.
        drag(overlay, {{100, 100}, {300, 250}});
        QVERIFY(!scan->isVisible());
        QTRY_VERIFY(!host.sent.isEmpty());
        answer({});
        QVERIFY(!card->isVisible());
        QVERIFY(status->isHidden() || status->text().isEmpty());
        // Asked for on the toolbar's menu, it says so calmly.
        overlay->findChild<QAction *>("visualSearchScanArea")->trigger();
        QCOMPARE(status->text(), UiText::tr("Looking for QR codes…"));
        Background::settle();
        answer({});
        QVERIFY(status->isVisible());
        QCOMPARE(status->text(), UiText::tr("No QR code found in this area. Select the whole "
                                            "code, with a little space around it."));
        QVERIFY(!static_cast<OverlayHint *>(status)->isError());
        QVERIFY(overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        // The whole screen: the selection goes, and all of the screen is read.
        overlay->findChild<QAction *>("visualSearchScanScreen")->trigger();
        QVERIFY(!overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        Background::settle();
        QCOMPARE(QImage(host.sent.last()["path"].toString()).size(), QSize(800, 600));
        answer({});
        QCOMPARE(status->text(), UiText::tr("No QR codes found on this screen."));
        QVERIFY(scan->isVisible());
        // A scan that fails is reported; closing the overlay cancels one in flight.
        visualAction(overlay, "scan-screen")->click();
        Background::settle();
        Modes::receive({{"type", "visual_search_error"},
                        {"id", host.sent.last()["id"]},
                        {"text", "Synthetic failure"}});
        QCOMPARE(status->text(), QString("Synthetic failure"));
        visualAction(overlay, "scan-screen")->click();
        Background::settle();
        const auto last = host.sent.last();
        closeVisualSearch();
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_cancel");
        QCOMPARE(host.sent.last()["id"], last["id"]);
        // Closed before the pixels are written: nothing is sent, and no file stays behind.
        overlay = openForCodes();
        const auto sent = host.sent.size();
        const auto files = QDir(host.directory.path()).entryList(QDir::Files);
        visualAction(overlay, "scan-screen")->click();
        closeVisualSearch();
        Background::settle();
        QCOMPARE(host.sent.size(), sent);
        QCOMPARE(QDir(host.directory.path()).entryList(QDir::Files), files);
    }
    void qr_scan_of_the_whole_screen_starts_from_the_tray_and_shortcuts() {
        VisualSearchHost host;
        QStringList captures;
        Modes::Host withCapture = Modes::host();
        withCapture.capture = [&captures](QString purpose) { captures << purpose; };
        Modes::setHost(withCapture);
        Modes::action("scan_qr");
        QCOMPARE(captures, QStringList{"visual_search"});
        auto *overlay = openForCodes();
        Background::settle();
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_qr");
        // Again over the open overlay: the same screenshot is scanned.
        const auto first = host.sent.last()["id"].toString();
        Modes::action("scan_qr");
        Background::settle();
        QCOMPARE(captures.size(), 1);
        QVERIFY(host.sent.last()["id"].toString() != first);
        QCOMPARE(VisualSearch::overlay(), overlay);
        closeVisualSearch();
        // An ordinary Search area after a scan whose screenshot never came does not scan.
        const auto sent = host.sent.size();
        Modes::action("scan_qr");
        Modes::action("visual_search");
        openForCodes();
        Background::settle();
        QCOMPARE(host.sent.size(), sent);
        closeVisualSearch();
    }
    void qr_links_open_only_when_chosen_and_only_on_the_web() {
        for (const QString text :
             {"file:///etc/passwd", "javascript:alert(1)", "data:text/html,x", "sh:rm", "ftp://a/b",
              "https://", "https:///etc/passwd", "https://exa mple.com/",
              "http://example.com\\@evil.example/", "mailto:someone@example.com"})
            QVERIFY2(QrCard::webUrl(text).isEmpty(), qPrintable(text));
        QVERIFY(
            QrCard::webUrl(QString("https://example.com/") + QChar(0x202e) + "gpj.exe").isEmpty());
        QCOMPARE(QrCard::webUrl("HTTPS://EXAMPLE.COM/A"), QUrl("https://example.com/A"));
        // Direction and control characters are spelled out; joiners that scripts need stay.
        QCOMPARE(QrCard::shown(QString("a") + QChar(0x202e) + "b\x01\r\nc"),
                 QString("a[U+202E]b[U+0001]\nc"));

        VisualSearchHost host({{"results_in_app", false}});
        auto *overlay = openForCodes();
        auto *card = overlay->findChild<QWidget *>("qrCard");
        // The core would not send this; the native side does not trust it either.
        answerScan(host, overlay,
                   {qrCode("url", "file:///etc/passwd", {100, 100, 90, 90},
                           {{"url", "file:///etc/passwd"}})});
        QVERIFY(card->isVisible());
        QVERIFY(!qrAction(overlay, "open") && qrAction(overlay, "copy"));
        QTest::keyClick(overlay, Qt::Key_Escape);

        answerScan(host, overlay, {qrCode("uri", "javascript:alert(1)", {100, 100, 90, 90})});
        QVERIFY(!qrAction(overlay, "open") && qrAction(overlay, "copy"));
        QTest::keyClick(overlay, Qt::Key_Escape);

        // A long address and a user name that poses as the site: the real host shows first and
        // the address is complete.
        const QString link = "https://accounts.example.com@login.phishing.example/" +
                             QString("path/").repeated(60) + "end";
        answerScan(host, overlay, {qrCode("url", link, {100, 100, 90, 90}, {{"url", link}})});
        QCOMPARE(qrText(overlay, "qrCardHost"), QString("login.phishing.example"));
        QCOMPARE(qrText(overlay, "qrCardText"), link);
        QVERIFY(overlay->rect().contains(card->geometry()));
        // The keyboard is on Copy, not on Open link: a hasty Enter opens nothing.
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(overlay);
        qrAction(overlay, "copy")->setFocus();
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Return);
        QCOMPARE(QApplication::clipboard()->text(), link);
        QVERIFY(host.opened.isEmpty());
        QTest::keyClick(overlay, Qt::Key_Escape);

        // A name in other letters also shows its registered form.
        const QString imitation = QString::fromUtf8("https://ex\u0430mple.com/");
        answerScan(host, overlay,
                   {qrCode("url", imitation, {100, 100, 90, 90}, {{"url", imitation}})});
        QVERIFY(QString(qrText(overlay, "qrCardHost") + qrText(overlay, "qrCardAsciiHost"))
                    .contains("xn--"));
        QTest::keyClick(overlay, Qt::Key_Escape);

        // No browser: the link is copied and the overlay stays.
        const QString good = "https://example.com/a";
        VisualSearch::openUrl = [](const QUrl &) { return false; };
        answerScan(host, overlay, {qrCode("url", good, {100, 100, 90, 90}, {{"url", good}})});
        qrAction(overlay, "open")->click();
        QCOMPARE(QApplication::clipboard()->text(), good);
        QVERIFY(overlay->isVisible());
        // Open link: the browser gets the address once, then the overlay closes.
        VisualSearch::openUrl = [&host](const QUrl &url) {
            host.opened.append(url);
            return true;
        };
        qrAction(overlay, "open")->click();
        qrAction(overlay, "open")->click();
        QCOMPARE(host.opened, QList<QUrl>{QUrl(good)});
        QTRY_VERIFY(!VisualSearch::overlay());
    }
    void qr_wifi_and_one_time_passwords_stay_masked_until_revealed() {
        VisualSearchHost host;
        auto *overlay = openForCodes();
        auto *card = overlay->findChild<QWidget *>("qrCard");
        const QString raw = "WIFI:T:WPA;S:Cafe;P:hunter2;H:true;;";
        // Nothing on the card, not even an accessible name, tells the secret.
        const auto tells = [card](const QString &secret) {
            QStringList texts{card->accessibleName(), card->toolTip()};
            for (auto *widget : card->findChildren<QWidget *>()) {
                if (!widget->isVisibleTo(card))
                    continue;
                texts << widget->accessibleName() << widget->toolTip()
                      << widget->accessibleDescription();
                if (auto *label = qobject_cast<QLabel *>(widget))
                    texts << label->text();
                if (auto *field = qobject_cast<QTextEdit *>(widget))
                    texts << field->toPlainText();
            }
            return texts.join('\n').contains(secret);
        };
        answerScan(
            host, overlay,
            {qrCode("wifi", raw, {100, 100, 90, 90},
                    {{"password", "hunter2"},
                     {"secret", true},
                     {"fields", QJsonArray{qrField("ssid", "Cafe"), qrField("security", "wpa"),
                                           qrField("hidden", "true")}}})});
        QVERIFY(card->isVisible());
        QCOMPARE(qrText(overlay, "qrCardField_ssid"), "Cafe");
        QCOMPARE(qrText(overlay, "qrCardField_security"), "WPA/WPA2");
        QCOMPARE(qrText(overlay, "qrCardField_hidden"), UiText::tr("Yes"));
        QVERIFY(!tells("hunter2"));
        QVERIFY(!qrAction(overlay, "open") && !qrAction(overlay, "translate"));
        qrAction(overlay, "reveal")->click();
        QCOMPARE(qrText(overlay, "qrCardSecret"), "hunter2");
        qrAction(overlay, "reveal")->click();
        QVERIFY(!tells("hunter2"));
        // Copies are marked, so clipboard managers do not keep them.
        qrAction(overlay, "copy-password")->click();
        const auto *data = QApplication::clipboard()->mimeData();
        QCOMPARE(data->text(), "hunter2");
        QCOMPARE(data->data("x-kde-passwordManagerHint"), QByteArray("secret"));
        qrAction(overlay, "copy")->click();
        QCOMPARE(QApplication::clipboard()->text(), raw);
        QVERIFY(overlay->isVisible());
        QTest::keyClick(overlay, Qt::Key_Escape);

        // An open network has no password to show or copy.
        answerScan(host, overlay,
                   {qrCode("wifi", "WIFI:S:Guests;;", {100, 100, 90, 90},
                           {{"password", ""},
                            {"secret", true},
                            {"fields", QJsonArray{qrField("ssid", "Guests"),
                                                  qrField("security", "open")}}})});
        QCOMPARE(qrText(overlay, "qrCardField_security"), UiText::tr("None (open network)"));
        QVERIFY(!qrAction(overlay, "reveal") && !qrAction(overlay, "copy-password"));
        QTest::keyClick(overlay, Qt::Key_Escape);

        const QString otp = "otpauth://totp/Shop:alice?secret=JBSWY3DPEHPK3PXP";
        answerScan(host, overlay,
                   {qrCode("otp", otp, {100, 100, 90, 90},
                           {{"secret", true},
                            {"fields", QJsonArray{qrField("issuer", "Shop"),
                                                  qrField("account", "alice")}}})});
        QCOMPARE(qrText(overlay, "qrCardField_issuer"), "Shop");
        QVERIFY(!tells("JBSWY3DP") && !qrAction(overlay, "translate"));
        qrAction(overlay, "reveal")->click();
        QCOMPARE(qrText(overlay, "qrCardSecret"), otp);
        qrAction(overlay, "copy")->click();
        QCOMPARE(QApplication::clipboard()->text(), otp);
        QVERIFY(QApplication::clipboard()->mimeData()->hasFormat("x-kde-passwordManagerHint"));
        closeVisualSearch();
        // Neither History nor the status line heard of any of it.
        for (const auto &message : host.sent)
            QVERIFY(message["type"] == "visual_search_qr" ||
                    message["type"] == "visual_search_cancel");
        for (const auto &status : host.statuses)
            QVERIFY(!status.contains("hunter2") && !status.contains("JBSWY3DP"));
    }
    void qr_text_translates_and_structured_codes_copy() {
        VisualSearchHost host;
        auto *overlay = openForCodes();
        answerScan(host, overlay,
                   {qrCode("phone", "tel:+15550100", {100, 100, 90, 90},
                           {{"fields", QJsonArray{qrField("phone", "+15550100")}}})});
        QCOMPARE(qrText(overlay, "qrCardField_phone"), "+15550100");
        QVERIFY(!qrAction(overlay, "translate"));
        qrAction(overlay, "copy")->click();
        QCOMPARE(QApplication::clipboard()->text(), "+15550100");
        QVERIFY(!QApplication::clipboard()->mimeData()->hasFormat("x-kde-passwordManagerHint"));
        QTest::keyClick(overlay, Qt::Key_Escape);

        const QString card = "MECARD:N:Doe,Jane;TEL:+15550100;;";
        answerScan(host, overlay,
                   {qrCode("contact", card, {100, 100, 90, 90},
                           {{"fields", QJsonArray{qrField("name", "Jane Doe"),
                                                  qrField("phone", "+15550100")}}})});
        QCOMPARE(qrText(overlay, "qrCardField_name"), "Jane Doe");
        qrAction(overlay, "copy")->click();
        QCOMPARE(QApplication::clipboard()->text(), card);
        QTest::keyClick(overlay, Qt::Key_Escape);

        const QString text = "Synthetic poster: doors open at 19:00";
        answerScan(host, overlay, {qrCode("text", text, {100, 100, 90, 90})});
        QCOMPARE(qrText(overlay, "qrCardText"), text);
        qrAction(overlay, "translate")->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
        QCOMPARE(host.translated, QStringList{text});
        QVERIFY(host.opened.isEmpty());
    }
    void qr_card_steps_through_several_codes() {
        VisualSearchHost host;
        auto *overlay = openForCodes();
        auto *card = overlay->findChild<QWidget *>("qrCard");
        answerScan(host, overlay,
                   {qrCode("text", "first", {100, 200, 100, 100}),
                    qrCode("text", "second", {350, 200, 100, 100}),
                    qrCode("text", "third", {600, 400, 100, 100})});
        auto *position = overlay->findChild<QLabel *>("qrCardPosition");
        QVERIFY(position->isVisible());
        QCOMPARE(position->text(), UiText::tr("%1 of %2").arg(1).arg(3));
        QVERIFY(!overlay->findChild<QWidget *>("visualSearchScan")->isVisible());
        // The shown code is never under its own card.
        QVERIFY(!card->geometry().intersects(QRect(100, 200, 100, 100)));
        qrAction(overlay, "next")->click();
        QCOMPARE(qrText(overlay, "qrCardText"), "second");
        QVERIFY(!card->geometry().intersects(QRect(350, 200, 100, 100)));
        qrAction(overlay, "previous")->click();
        qrAction(overlay, "previous")->click();
        QCOMPARE(qrText(overlay, "qrCardText"), "third");
        QCOMPARE(position->text(), UiText::tr("%1 of %2").arg(3).arg(3));
        QVERIFY(!card->geometry().contains(QPoint(120, 220)));
        // A click on a code shows it; presses on the card stay on the card.
        QTest::mouseClick(overlay, Qt::LeftButton, {}, {120, 220});
        QCOMPARE(qrText(overlay, "qrCardText"), "first");
        QTest::mouseClick(card, Qt::RightButton, {}, {5, 5});
        QVERIFY(card->isVisible() && VisualSearch::overlay());
        // Drawing an area starts over with that area.
        const auto place = card->geometry();
        const int y = place.bottom() < 480 ? 500 : 60;
        drag(overlay, {{300, y}, {400, y + 40}, {500, y + 80}});
        QVERIFY(!card->isVisible());
        QVERIFY(overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        closeVisualSearch();
    }
    // The card, its actions and the scan button fit an 800x600 screen, with the longest values
    // and in both themes. RANSLATOR_TEST_QM loads a compiled catalog (such as Russian) first;
    // RANSLATOR_TEST_RENDER_DIR keeps the pictures for review.
    void qr_cards_fit_the_smallest_window() {
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Design::configure(defaults());
        });
        const auto renders = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        const QString prefix =
            (renders.isEmpty() ? QString(RANSLATOR_SOURCE_DIR) + "/build" : renders) + "/qr-" +
            (qm.isEmpty() ? "en" : QFileInfo(qm).completeBaseName()) + "-";
        const QString link = "https://a-rather-long-host-name.of-some.example.com/" +
                             QString("menu/").repeated(80) + "end";
        QJsonArray fields;
        for (const QString name : {"name", "organization", "job", "phone", "phone", "email",
                                   "website", "address", "note"})
            fields.append(qrField(name, "A synthetic value that is long enough to need two lines "
                                        "on the card"));
        const QRect at(330, 260, 120, 120);
        const QList<QPair<QString, QJsonObject>> cases{
            {"url", qrCode("url", link, at, {{"url", link}})},
            {"wifi", qrCode("wifi", "WIFI:S:Cafe;;", at,
                            {{"password", "correct horse battery"},
                             {"secret", true},
                             {"fields",
                              QJsonArray{qrField("ssid", "Cafe upstairs"),
                                         qrField("security", "wpa"), qrField("hidden", "true")}}})},
            {"otp", qrCode("otp", "otpauth://totp/a?secret=JBSWY3DPEHPK3PXP", at,
                           {{"secret", true},
                            {"fields", QJsonArray{qrField("issuer", "Example Shop"),
                                                  qrField("account", "alice@example.com")}}})},
            {"contact", qrCode("contact", "MECARD:N:a;;", at, {{"fields", fields}})},
            {"uri", qrCode("uri", "geo:52.5,13.4", at)},
            {"text", qrCode("text", QString("Synthetic text. ").repeated(120), at)}};
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            Design::configure(config);
            VisualSearchHost host({{"results_in_app", false}});
            auto *overlay = openForCodes();
            overlay->setProperty("designPreview", true);
            const QString theme = dark ? "-dark.png" : "-light.png";
            auto *scan = overlay->findChild<QWidget *>("visualSearchScan");
            QCOMPARE(overlay->size(), QSize(800, 600));
            QVERIFY(scan->isVisible() && overlay->rect().contains(scan->geometry()));
            overlay->grab().save(prefix + "idle" + theme);
            for (const auto &[name, code] : cases) {
                answerScan(host, overlay, {code, qrCode("text", "other", {40, 40, 80, 80})});
                auto *card = overlay->findChild<QWidget *>("qrCard");
                QVERIFY2(overlay->rect().contains(card->geometry()), qPrintable(name));
                QVERIFY2(!card->geometry().intersects(at), qPrintable(name));
                for (const bool revealed : {false, true}) {
                    if (revealed) {
                        if (!qrAction(overlay, "reveal"))
                            break;
                        qrAction(overlay, "reveal")->click();
                    }
                    QCoreApplication::processEvents();
                    for (auto *button : card->findChildren<QPushButton *>()) {
                        if (!button->isVisible())
                            continue;
                        const auto what = name + " " + button->property("qrAction").toString();
                        const QRect place(button->mapTo(card, QPoint()), button->size());
                        QVERIFY2(card->rect().contains(place), qPrintable(what));
                        const QFontMetrics metrics(button->font());
                        QVERIFY2(metrics.horizontalAdvance(button->text()) <= button->width() - 20,
                                 qPrintable(what));
                        QVERIFY2(!button->accessibleName().isEmpty(), qPrintable(what));
                    }
                    auto *title = overlay->findChild<QLabel *>("qrCardTitle");
                    QVERIFY2(title->sizeHint().width() <= title->width(), qPrintable(name));
                    // A short card has no empty space around its rows.
                    if (name == "uri")
                        QVERIFY2(card->height() < 160, qPrintable(QString::number(card->height())));
                    // Every value is as high as its text; what does not fit scrolls.
                    for (auto *field : card->findChildren<QTextEdit *>())
                        QVERIFY2(!field->isVisible() || field->verticalScrollBar()->maximum() == 0,
                                 qPrintable(name + " " + field->objectName()));
                    overlay->grab().save(prefix + name + (revealed ? "-revealed" : "") + theme);
                }
                QTest::keyClick(overlay, Qt::Key_Escape);
            }
            // Beside a selection the toolbar keeps its room.
            const auto sent = host.sent.size();
            drag(overlay, {{320, 250}, {400, 330}, {460, 390}});
            QTRY_VERIFY(host.sent.size() > sent);
            QCOMPARE(host.sent.last()["type"].toString(), "visual_search_qr");
            Modes::receive(
                {{"type", "visual_search_qr_codes"},
                 {"id", host.sent.last()["id"]},
                 {"codes", QJsonArray{qrCode("url", link, {40, 40, 100, 100}, {{"url", link}})}}});
            auto *card = overlay->findChild<QWidget *>("qrCard");
            auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
            QVERIFY(card->isVisible() && !card->geometry().intersects(bar->geometry()));
            QVERIFY(overlay->rect().contains(card->geometry()));
            QVERIFY(overlay->rect().contains(bar->geometry()));
            QCOMPARE(overlay->size(), QSize(800, 600));
            overlay->grab().save(prefix + "selection" + theme);
        }
    }
    void visual_search_after_select_option_and_save() {
        VisualSearchHost host({{"action_after_select", "search"}, {"engine", "yandex"}});
        auto *overlay = openVisualSearch();
        drag(overlay, {{100, 100}, {300, 250}});
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_upload");
        QCOMPARE(host.sent.last()["engine"].toString(), "yandex");
        closeVisualSearch();

        overlay = openVisualSearch();
        drag(overlay, {{10, 10}, {90, 70}});
        const auto target = host.directory.filePath("saved.png");
        auto restore = qScopeGuard([] { FileChooser::present = nullptr; });
        FileChooser::present = [target](QWidget *, const FileChooser::Request &request,
                                        FileChooser::Done done) {
            done(request.save && request.name.endsWith(".png") ? target : QString());
        };
        QTest::keySequence(overlay, QKeySequence::Save);
        QCOMPARE(QImage(target).size(), QSize(80, 60));
        QCOMPARE(host.statuses.last(), UiText::tr("Image saved."));
    }
    // Enter on the focused "Search image" button searches, whatever the action after select.
    void visual_search_enter_on_search_image_searches() {
        VisualSearchHost host({{"action_after_select", "translate"}, {"engine", "bing"}});
        auto *overlay = openVisualSearch();
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(overlay);
        drag(overlay, {{100, 100}, {300, 250}});
        // "Translate the text" after selecting translates the area in place, once its OCR
        // images are written.
        Background::settle();
        const auto request = host.sent.last();
        QCOMPARE(request["type"].toString(), "screen_translate_request");
        Modes::receive({{"type", "screen_translate_error"},
                        {"session", request["session"]},
                        {"text", "No readable text found."}});
        auto *result = overlay->findChild<QWidget *>("visualSearchTranslation");
        QVERIFY(result && result->isVisible());
        QCOMPARE(overlay->findChild<QLabel *>("visualSearchTranslationStatus")->text(),
                 QString("No readable text found."));
        // A new selection clears the failure and leaves focus on the primary button.
        drag(overlay, {{450, 350}, {700, 550}});
        QVERIFY(!result->isVisible());
        auto *search = visualAction(overlay, "search");
        QCOMPARE(search->text(), UiText::tr("Search image"));
        search->setFocus();
        QCOMPARE(QApplication::focusWidget(), search);
        QTest::keyClick(overlay, Qt::Key_Return);
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_upload");
        QCOMPARE(host.sent.last()["engine"].toString(), "bing");
    }
    // Translate translates the selection in place on the frozen screen, as Translate screen does
    // for the whole screen. The overlay and its selection stay; a small result bar offers Copy
    // and Open in translator (the text and its translation, without a new request).
    void visual_search_translate_paints_the_area_in_place() {
        VisualSearchHost host;
        QList<QJsonObject> shown;
        Modes::Host withTranslator = Modes::host();
        withTranslator.showTranslation = [&shown](QJsonObject entry) { shown << entry; };
        Modes::setHost(withTranslator);
        QImage screen(800, 600, QImage::Format_RGB32);
        screen.fill(QColor("#f3f1ec"));
        QFont font = Design::textFont(QFont(), "en");
        font.setPixelSize(28);
        QRectF line;
        {
            QPainter painter(&screen);
            painter.setFont(font);
            painter.setPen(QColor("#1d1d1f"));
            painter.drawText(QPointF(130, 180), "Good morning");
            line = QFontMetricsF(font).tightBoundingRect("Good morning").translated(130, 180);
        }
        VisualSearch::captured(screen, nullptr);
        auto *overlay = VisualSearch::overlay();
        overlay->resize(800, 600);
        drag(overlay, {{100, 100}, {400, 250}});
        auto *translate = visualAction(overlay, "translate");
        QCOMPARE(translate->toolTip(), UiText::tr("Translate this area in place"));
        auto *result = overlay->findChild<QWidget *>("visualSearchTranslation");
        auto *status = overlay->findChild<QLabel *>("visualSearchTranslationStatus");
        auto *copy = visualAction(overlay, "copy-translation");
        auto *open = visualAction(overlay, "open-translation");
        QVERIFY(result && status && copy && open && !result->isVisible());
        const auto start = [&] {
            translate->click();
            Background::settle();
            const auto request = host.sent.last();
            [&] { QCOMPARE(request["type"].toString(), "screen_translate_request"); }();
            return request;
        };
        // Only the selected area is read, enlarged for OCR; the overlay stays.
        const auto request = start();
        QCOMPARE(VisualSearch::overlay(), overlay);
        QVERIFY(overlay->isVisible());
        const QImage read(request["path"].toString());
        const double scale = read.width() / 300.0;
        QCOMPARE(read.size(), QSize(qRound(300 * scale), qRound(150 * scale)));
        QVERIFY(result->isVisible());
        QCOMPARE(status->text(), UiText::tr("Reading text…"));
        QVERIFY(!copy->isEnabled() && !open->isEnabled());
        auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
        const QRect selection(100, 100, 300, 150);
        QVERIFY(!result->geometry().intersects(selection));
        QVERIFY(!result->geometry().intersects(bar->geometry()));
        // Blocks are reported in pixels of the area's OCR image.
        const QRectF local((line.topLeft() - QPointF(100, 100)) * scale, line.size() * scale);
        const QJsonArray box{local.x(), local.y(), local.width(), local.height()};
        const auto blocks = [&](const QJsonObject &sent) {
            Modes::receive({{"type", "screen_translate_blocks"},
                            {"session", sent["session"]},
                            {"target", "ru"},
                            {"blocks", QJsonArray{QJsonObject{{"id", 0},
                                                              {"rect", box},
                                                              {"lines", QJsonArray{box}},
                                                              {"text", "Good morning"},
                                                              {"source", "en"},
                                                              {"translate", true}}}}});
        };
        const auto finish = [&](const QJsonObject &sent) {
            Modes::receive({{"type", "screen_translate_block"},
                            {"session", sent["session"]},
                            {"id", 0},
                            {"text", "Доброе утро"},
                            {"source", "en"},
                            {"target", "ru"}});
            Modes::receive({{"type", "screen_translate_done"}, {"session", sent["session"]}});
        };
        blocks(request);
        QCOMPARE(status->text(), UiText::tr("Translating %1 of %2…").arg(0).arg(1));
        const auto before = overlay->grab().toImage();
        finish(request);
        QVERIFY2(status->text().startsWith(UiText::tr("%1 of %2 translated").arg(1).arg(1)) &&
                     status->text().contains("EN → RU"),
                 qPrintable(status->text()));
        QVERIFY(copy->isEnabled() && open->isEnabled());
        // The translation covers the original line.
        const auto after = overlay->grab().toImage();
        const qreal dpr = after.devicePixelRatio();
        int changed = 0;
        const QRect pixels = QRectF(line.topLeft() * dpr, line.size() * dpr).toAlignedRect();
        for (int y = pixels.top(); y <= pixels.bottom(); ++y)
            for (int x = pixels.left(); x <= pixels.right(); ++x)
                changed += qAbs(qGray(before.pixel(x, y)) - qGray(after.pixel(x, y))) > 60;
        QVERIFY2(changed > pixels.width() * pixels.height() / 20,
                 qPrintable(QString::number(changed)));
        copy->click();
        QCOMPARE(QApplication::clipboard()->text(), QString("Доброе утро"));
        // Esc shows the original again; the selection and the overlay stay.
        QTest::keyClick(overlay, Qt::Key_Escape);
        QVERIFY(!result->isVisible());
        QVERIFY(overlay->isVisible() && bar->isVisible());

        // Moving the selection drops a translation in flight, and cancels it.
        const auto moved = start();
        QVERIFY(moved["session"] != request["session"]);
        drag(overlay, {{250, 175}, {255, 180}, {260, 185}});
        QVERIFY(!result->isVisible());
        QCOMPARE(host.sent.last()["type"].toString(), "screen_translate_cancel");
        QCOMPARE(host.sent.last()["session"], moved["session"]);
        drag(overlay, {{260, 185}, {255, 180}, {250, 175}});

        // Open in translator hands over the recognized text and its translation and leaves.
        const auto third = start();
        blocks(third);
        finish(third);
        open->click();
        QCOMPARE(shown.size(), 1);
        QCOMPARE(shown.first()["source_text"].toString(), QString("Good morning"));
        QCOMPARE(shown.first()["text"].toString(), QString("Доброе утро"));
        QCOMPARE(shown.first()["source"].toString(), QString("en"));
        QCOMPARE(shown.first()["target"].toString(), QString("ru"));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
        QVERIFY(!QFile::exists(third["path"].toString()));
        QVERIFY(host.translated.isEmpty());
    }
    void visual_search_settings_write_the_mode_options() {
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        const QJsonObject options{{"engine", "tineye"}, {"enabled", false}};
        Modes::addSettings(rows, QJsonObject{{"modes", QJsonObject{{"visual_search", options}}}});
        auto *engine = page.findChild<QComboBox *>("visualSearchEngine");
        auto *inApp = page.findChild<QCheckBox *>("visualSearchInApp");
        auto *text = page.findChild<QComboBox *>("visualSearchTextEngine");
        auto *custom = page.findChild<QLineEdit *>("visualSearchCustomUrl");
        auto *after = page.findChild<QComboBox *>("visualSearchAfterSelect");
        auto *privacy = page.findChild<QLabel *>("visualSearchPrivacy");
        QVERIFY(engine && inApp && text && custom && after && privacy);
        QCOMPARE(engine->currentData().toString(), "tineye");
        QVERIFY(inApp->isChecked());
        QVERIFY(privacy->text().contains("shows the results in a panel beside it"));
        inApp->setChecked(false);
        QVERIFY(privacy->text().contains("opens TinEye, where you paste it with Ctrl+V"));
        engine->setCurrentIndex(engine->findData("google"));
        QVERIFY(privacy->text().contains("opens Google Lens, where you paste it with Ctrl+V"));
        page.show();
        QVERIFY(!custom->isVisible());
        engine->setCurrentIndex(engine->findData("bing"));
        QVERIFY(privacy->text().contains("uploads the selected area to Bing"));
        text->setCurrentIndex(text->findData("custom"));
        QVERIFY(custom->isVisible());
        custom->setText(" https://search.example/?q={query} ");
        after->setCurrentIndex(after->findData("translate"));
        QJsonObject candidate;
        for (const auto &collect : collectors)
            collect(candidate);
        const auto mode = candidate["modes"].toObject()["visual_search"].toObject();
        QCOMPARE(mode["engine"].toString(), "bing");
        QCOMPARE(mode["text_engine"].toString(), "custom");
        QCOMPARE(mode["custom_text_url"].toString(), "https://search.example/?q={query}");
        QCOMPARE(mode["action_after_select"].toString(), "translate");
        QCOMPARE(mode["enabled"].toBool(), false);
    }
    // The engine picked on the Search area toolbar is Settings → Modes → Image search: one saved
    // value, remembered at once and shown by the next overlay and by Settings, even when open.
    void visual_search_toolbar_engine_is_the_saved_image_search_setting() {
        Window window(defaults(), true);
        const auto previousOpen = VisualSearch::openUrl;
        auto restore = qScopeGuard([previousOpen] { VisualSearch::openUrl = previousOpen; });
        VisualSearch::openUrl = [](const QUrl &) { return true; };
        const auto savedEngine = [](const QJsonObject &config) {
            return config["modes"].toObject()["visual_search"].toObject()["engine"].toString(
                "google");
        };
        auto *overlay = openVisualSearch();
        QVERIFY(overlay);
        auto *choice = overlay->findChild<QComboBox *>("visualSearchEngineChoice");
        QCOMPARE(choice->currentData().toString(), "google");
        messages.clear();
        choice->setCurrentIndex(choice->findData("bing"));
        QCOMPARE(messages.size(), 1);
        QCOMPARE(sent["type"].toString(), "ui_state");
        QCOMPARE(sent["modes"].toObject(),
                 (QJsonObject{{"visual_search", QJsonObject{{"engine", "bing"}}}}));
        QCOMPARE(savedEngine(Modes::host().config()), "bing");
        closeVisualSearch();
        overlay = openVisualSearch();
        choice = overlay->findChild<QComboBox *>("visualSearchEngineChoice");
        QCOMPARE(choice->currentData().toString(), "bing");
        closeVisualSearch();

        QPointer<QDialog> dialog = openSettingsDialog(window);
        auto *setting = dialog->findChild<QComboBox *>("visualSearchEngine");
        QVERIFY(setting);
        QCOMPARE(setting->currentData().toString(), "bing");
        // Chosen on the toolbar while Settings is open: the setting follows, and it is not an
        // unsaved change.
        overlay = openVisualSearch();
        choice = overlay->findChild<QComboBox *>("visualSearchEngineChoice");
        choice->setCurrentIndex(choice->findData("yandex"));
        closeVisualSearch();
        QCOMPARE(setting->currentData().toString(), "yandex");
        QVERIFY(!dialog->findChild<QMessageBox *>("unsavedSettings"));
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), "save_config");
        QCOMPARE(savedEngine(sent["config"].toObject()), "yandex");
        window.receive({{"type", "config_saved"}, {"config", sent["config"]}});
        // A choice changed in Settings is kept there; the toolbar's choice is still saved.
        setting->setCurrentIndex(setting->findData("tineye"));
        overlay = openVisualSearch();
        choice = overlay->findChild<QComboBox *>("visualSearchEngineChoice");
        QCOMPARE(choice->currentData().toString(), "yandex");
        choice->setCurrentIndex(choice->findData("google"));
        closeVisualSearch();
        QCOMPARE(setting->currentData().toString(), "tineye");
        QCOMPARE(savedEngine(Modes::host().config()), "google");
        // Unchanged in Settings: closing does not ask.
        setting->setCurrentIndex(setting->findData("google"));
        dialog->reject();
        QTRY_VERIFY(!dialog);
    }
    // "Show results in Ranslator" is on by default for every engine the panel knows, even in
    // builds without Qt WebEngine (where the panel shows a card offering Open in browser instead
    // of closing the overlay). Turning it off keeps the direct browser flow.
    void search_panel_is_used_with_webengine_when_the_setting_is_on() {
        const QJsonObject unset, on{{"results_in_app", true}}, off{{"results_in_app", false}};
        for (const QString engine : {"google", "bing", "yandex", "tineye"}) {
            for (const bool built : {true, false}) {
                QVERIFY(SearchPanel::shouldUse(built, unset, engine));
                QVERIFY(SearchPanel::shouldUse(built, on, engine));
                QVERIFY(!SearchPanel::shouldUse(built, off, engine));
            }
        }
        QVERIFY(!SearchPanel::shouldUse(true, on, "altavista"));
        QVERIFY(!SearchPanel::shouldUse(true, on, ""));
        QVERIFY(SearchPanel::movable("bing") && SearchPanel::movable("yandex"));
        QVERIFY(!SearchPanel::movable("google") && !SearchPanel::movable("tineye"));
        {
            FakeSearchViews built;
            QVERIFY(SearchPanel::available());
        }
        FakeSearchViews without(false);
        QVERIFY(!SearchPanel::available());
        {
            VisualSearchHost host({{"engine", "bing"}});
            auto *overlay = openVisualSearch();
            auto *panel = panelOf(overlay);
            QVERIFY(panel);
            drag(overlay, {{100, 40}, {300, 180}});
            visualAction(overlay, "search")->click();
            QVERIFY(panel->isVisible());
            QVERIFY(host.opened.isEmpty());
            QCOMPARE(host.sent.last()["type"].toString(), "visual_search_upload");
            QVERIFY(host.sent.last()["id"].isString());
            const QString results =
                "https://www.bing.com/images/search?view=detailV2&insightsToken=no-we";
            Modes::receive({{"type", "visual_search_url"},
                            {"id", host.sent.last()["id"]},
                            {"engine", "bing"},
                            {"url", results}});
            QCOMPARE(panel->state(), SearchPanel::State::NoView);
            auto *browser = panel->findChild<QPushButton *>("searchPanelStateBrowser");
            QVERIFY(browser && browser->isVisible());
            browser->click();
            QCOMPARE(host.opened, QList<QUrl>{QUrl(results)});
            closeVisualSearch();
        }
        {
            VisualSearchHost host({{"engine", "bing"}, {"results_in_app", false}});
            auto *overlay = openVisualSearch();
            drag(overlay, {{100, 40}, {300, 180}});
            visualAction(overlay, "search")->click();
            QCOMPARE(host.sent.last()["type"].toString(), "visual_search_upload");
            QVERIFY(host.sent.last()["id"].isDouble());
            closeVisualSearch();
        }
    }
    void search_panel_ignores_automatic_redirects_and_handles_missing_view_for_all_engines() {
        using SearchPanel::Blocker;
        using SearchPanel::Route;
        using SearchPanel::State;

        // Automatic redirects never hijack the external browser: auxiliary SSO/captcha hosts stay
        // in the panel, unknown external hosts are refused.
        QCOMPARE(
            SearchPanel::navigation("yandex", QUrl("https://sso.dzen.ru/auth?x=1"), true, false)
                .route,
            Route::Stay);
        QCOMPARE(SearchPanel::navigation("yandex", QUrl("https://smartcaptcha.yandexcloud.net/c"),
                                         true, false)
                     .route,
                 Route::Stay);
        QCOMPARE(SearchPanel::blocker("yandex", QUrl("https://smartcaptcha.yandexcloud.net/c")),
                 Blocker::Check);
        QCOMPARE(SearchPanel::navigation("bing", QUrl("https://login.live.com/oauth"), true, false)
                     .route,
                 Route::Stay);
        QCOMPARE(
            SearchPanel::navigation("yandex", QUrl("https://example.com/ad"), true, false).route,
            Route::Refuse);
        QCOMPARE(SearchPanel::navigation("google", QUrl("https://www.google.com/url?q=https://x.y"),
                                         true, false)
                     .route,
                 Route::Refuse);
        // Explicit user clicks still open external links in the browser.
        const auto clicked =
            SearchPanel::navigation("yandex", QUrl("https://example.com/result"), true, true);
        QCOMPARE(clicked.route, Route::Browser);
        QCOMPARE(clicked.url, QUrl("https://example.com/result"));

        // Live panel check: automatic redirect leaves overlay visible and does not call openUrl;
        // user click opens browser and steps aside.
        {
            FakeSearchViews views;
            VisualSearchHost host({{"engine", "yandex"}});
            auto *overlay = openVisualSearch();
            auto *panel = panelOf(overlay);
            drag(overlay, {{100, 40}, {300, 180}});
            visualAction(overlay, "search")->click();
            const auto upload = host.sent.last();
            Modes::receive({{"type", "visual_search_url"},
                            {"id", upload["id"]},
                            {"engine", "yandex"},
                            {"url", "https://yandex.com/images/search?rpt=imageview&cbir_id=r1"}});
            auto *view = views.view();
            QVERIFY(view);
            QVERIFY(view->navigationDecided(QUrl("https://sso.dzen.ru/auth"), true, false));
            QVERIFY(!view->navigationDecided(QUrl("https://evil.example/redirect"), true, false));
            QVERIFY(host.opened.isEmpty());
            QVERIFY(overlay->isVisible() && panel->isVisible());
            QVERIFY(!view->navigationDecided(QUrl("https://example.com/clicked"), true, true));
            QCOMPARE(host.opened, QList<QUrl>{QUrl("https://example.com/clicked")});
            QTRY_VERIFY(!overlay->isVisible());
            closeVisualSearch();
        }

        // Every default engine opens the panel first without calling openUrl, both with WebEngine
        // and when createView fails at runtime (including Bing, which must not crash).
        for (const QString engine : {"google", "bing", "yandex", "tineye"}) {
            {
                FakeSearchViews views;
                VisualSearchHost host({{"engine", engine}});
                auto *overlay = openVisualSearch();
                auto *panel = panelOf(overlay);
                QVERIFY(panel);
                drag(overlay, {{100, 40}, {300, 180}});
                visualAction(overlay, "search")->click();
                QVERIFY2(panel->isVisible(), qPrintable(engine));
                QVERIFY2(overlay->isVisible(), qPrintable(engine));
                QVERIFY2(host.opened.isEmpty(), qPrintable(engine));
                closeVisualSearch();
            }
            {
                FakeSearchViews views;
                SearchPanel::createView = [](QWidget *) -> SearchPanel::View * { return nullptr; };
                VisualSearchHost host({{"engine", engine}});
                auto *overlay = openVisualSearch();
                auto *panel = panelOf(overlay);
                QVERIFY(panel);
                drag(overlay, {{100, 40}, {300, 180}});
                visualAction(overlay, "search")->click();
                if (engine == "yandex") {
                    const auto upload = host.sent.last();
                    Modes::receive(
                        {{"type", "visual_search_url"},
                         {"id", upload["id"]},
                         {"engine", "yandex"},
                         {"url", "https://yandex.com/images/search?rpt=imageview&cbir_id=y0"}});
                }
                QCOMPARE(panel->state(), State::NoView);
                QVERIFY(panel->isVisible() && overlay->isVisible());
                QVERIFY(host.opened.isEmpty());
                auto *browser = panel->findChild<QPushButton *>("searchPanelStateBrowser");
                QVERIFY(browser && browser->isVisible());
                closeVisualSearch();
            }
        }
    }
    void search_panel_keeps_engine_pages_and_sends_other_links_to_the_browser() {
        using SearchPanel::engineHost;
        for (const QString host :
             {"google.com", "www.google.com", "www.google.de", "google.co.uk", "www.google.com.tr",
              "lens.google.com", "consent.google.com", "consent.google.de", "WWW.Google.COM."})
            QVERIFY2(engineHost("google", host), qPrintable(host));
        for (const QString host :
             {"accounts.google.com", "maps.google.com", "lens.google.de", "google.com.evil.example",
              "www.google.com.evil.example", "evilgoogle.com", "google.evil", "example.com", ""})
            QVERIFY2(!engineHost("google", host), qPrintable(host));
        QVERIFY(engineHost("bing", "www.bing.com") && engineHost("bing", "bing.com") &&
                engineHost("bing", "th.bing.com"));
        QVERIFY(!engineHost("bing", "bing.com.evil.example") && !engineHost("bing", "notbing.com"));
        for (const QString host : {"yandex.com", "yandex.ru", "yandex.com.tr", "yandex.kz",
                                   "sso.passport.yandex.ru", "ya.ru", "www.ya.ru"})
            QVERIFY2(engineHost("yandex", host), qPrintable(host));
        for (const QString host : {"yandex.evil.example", "notyandex.ru", "yandex.ru.evil.example"})
            QVERIFY2(!engineHost("yandex", host), qPrintable(host));
        QVERIFY(engineHost("tineye", "tineye.com") && engineHost("tineye", "www.tineye.com"));
        QVERIFY(!engineHost("tineye", "tineye.com.evil.example"));
        QVERIFY(!engineHost("google", "www.bing.com") && !engineHost("altavista", "google.com"));

        using SearchPanel::Route;
        const auto route = [](const QString &engine, const QString &url, bool main = true) {
            return SearchPanel::navigation(engine, QUrl(url), main);
        };
        const QString results = "https://www.google.com/search?vsrid=X&udm=26&lns_mode=un";
        QCOMPARE(route("google", results).route, Route::Stay);
        QCOMPARE(route("google", "https://lens.google.com/upload?ep=ccm").route, Route::Stay);
        QCOMPARE(route("google", "https://consent.google.com/m?continue=x").route, Route::Stay);
        QCOMPARE(route("google", "https://www.google.com/sorry/index").route, Route::Stay);
        QCOMPARE(route("google", "about:blank").route, Route::Stay);
        // Other sites, Google's own other services and sign-in go to the browser.
        for (const QString url : {"https://example.com/flag", "https://accounts.google.com/signin",
                                  "https://support.google.com/", "http://www.bing.com/"}) {
            const auto decision = route("google", url);
            QCOMPARE(decision.route, Route::Browser);
            QCOMPARE(decision.url, QUrl(url));
        }
        // Google's redirector opens its target in the browser.
        auto decision = route(
            "google", "https://www.google.com/url?sa=t&url=https%3A%2F%2Fexample.org%2Fa%3Fb%3D1");
        QCOMPARE(decision.route, Route::Browser);
        QCOMPARE(decision.url, QUrl("https://example.org/a?b=1"));
        decision = route("google", "https://www.google.de/url?q=https://example.net/&sa=U");
        QCOMPARE(decision.url, QUrl("https://example.net/"));
        decision = route("google", "https://www.google.com/url?q=javascript:alert(1)");
        QCOMPARE(decision.route, Route::Browser);
        QCOMPARE(decision.url.host(), "www.google.com");
        // Its /goto redirector carries a token, not a URL: the browser follows it.
        decision = route("google", "https://www.google.com/goto?url=CAESAgoA");
        QCOMPARE(decision.route, Route::Browser);
        QCOMPARE(decision.url, QUrl("https://www.google.com/goto?url=CAESAgoA"));
        // Frames inside the page stay, wherever they come from (a Cloudflare check).
        QCOMPARE(route("tineye", "https://challenges.cloudflare.com/cdn-cgi/x", false).route,
                 Route::Stay);
        QCOMPARE(route("tineye", "https://challenges.cloudflare.com/cdn-cgi/x").route,
                 Route::Browser);
        QCOMPARE(route("tineye", "https://tineye.com/search/abc").route, Route::Stay);
        QCOMPARE(route("bing", "https://www.bing.com/images/search?view=detailV2").route,
                 Route::Stay);
        QCOMPARE(route("bing", "https://www.bing.com/ck/a?!&&p=x&u=a1aHR0cHM").route,
                 Route::Browser);
        QCOMPARE(route("yandex", "https://yandex.ru/images/search?cbir_id=1").route, Route::Stay);
        QCOMPARE(route("yandex", "https://yandex.ru/clck/jsredir?from=x").route, Route::Browser);
        // The phone layouts the panel gets keep their pages and click trackers apart too.
        QCOMPARE(route("yandex", "https://yandex.com/images/touch/search?cbir_id=1").route,
                 Route::Stay);
        QCOMPARE(route("yandex", "https://m.yandex.ru/clck/jsredir?from=x").route, Route::Browser);
        QCOMPARE(route("bing", "https://m.bing.com/search?q=flag").route, Route::Stay);
        QCOMPARE(route("bing", "https://en.m.wikipedia.org/wiki/Flag").route, Route::Browser);
        QCOMPARE(route("yandex", "https://vk.com/photo").route, Route::Browser);
        for (const QString url :
             {"data:text/html,<p>x", "file:///etc/passwd", "javascript:alert(1)",
              "view-source:https://www.google.com/", "chrome://settings"})
            QCOMPARE(route("google", url).route, Route::Refuse);
        QCOMPARE(route("google", "mailto:someone@example.com").route, Route::Browser);
        // New windows (target=_blank, window.open) always go to the browser.
        decision = SearchPanel::newWindow("google", QUrl(results));
        QCOMPARE(decision.route, Route::Browser);
        QCOMPARE(decision.url, QUrl(results));
        decision = SearchPanel::newWindow("google",
                                          QUrl("https://www.google.com/url?q=https://a.example/"));
        QCOMPARE(decision.url, QUrl("https://a.example/"));
        QCOMPARE(SearchPanel::newWindow("google", QUrl("about:blank")).route, Route::Refuse);
        QCOMPARE(SearchPanel::newWindow("bing", QUrl("blob:https://www.bing.com/x")).route,
                 Route::Refuse);
    }
    void search_panel_builds_the_lens_upload_and_reads_blockers() {
        const QByteArray png("\x89PNG\r\n\x1a\nflag", 12);
        const auto request = SearchPanel::lensUpload(png, 1733400000123, "----RanslatorLensB");
        QCOMPARE(request.url,
                 QUrl("https://lens.google.com/upload?ep=ccm&s=&st=1733400000123&hl=en"));
        // Results come in the interface language, not the language of the network's country.
        QCOMPARE(SearchPanel::lensUpload(png, 1, "b", "ru").url,
                 QUrl("https://lens.google.com/upload?ep=ccm&s=&st=1&hl=ru"));
        QCOMPARE(SearchPanel::lensUpload(png, 1, "b", "pt_BR").url,
                 QUrl("https://lens.google.com/upload?ep=ccm&s=&st=1&hl=pt-BR"));
        QCOMPARE(request.contentType,
                 QByteArray("multipart/form-data; boundary=----RanslatorLensB"));
        QCOMPARE(request.body,
                 QByteArray("------RanslatorLensB\r\nContent-Disposition: form-data; "
                            "name=\"encoded_image\"; filename=\"image.png\"\r\nContent-Type: "
                            "image/png\r\n\r\n") +
                     png + QByteArray("\r\n------RanslatorLensB--\r\n"));

        using SearchPanel::Blocker;
        using SearchPanel::blocker;
        QCOMPARE(blocker("google", QUrl("https://consent.google.com/m?continue=x")),
                 Blocker::Consent);
        QCOMPARE(blocker("google", QUrl("https://www.google.com/"), {{"consent", true}}),
                 Blocker::Consent);
        QCOMPARE(blocker("google", QUrl("https://www.google.com/sorry/index?continue=x")),
                 Blocker::Check);
        QCOMPARE(blocker("yandex", QUrl("https://yandex.com/showcaptcha?retpath=x")),
                 Blocker::Check);
        QCOMPARE(blocker("tineye", QUrl("https://tineye.com/"), {{"check", true}}), Blocker::Check);
        QCOMPARE(blocker("google", QUrl("https://www.google.com/search?vsrid=X"), {{"file", true}}),
                 Blocker::None);
        QCOMPARE(blocker("bing", QUrl("https://www.bing.com/sorry/")), Blocker::None);
        // The page scripts only read the page, and the fill script carries the image.
        QVERIFY(SearchPanel::probeScript().contains("input[type=file]"));
        // Google's cookie dialog is read from its buttons, and only while it shows.
        QVERIFY(SearchPanel::probeScript().contains("#W0wltc"));
        QVERIFY(SearchPanel::probeScript().contains("getClientRects"));
        QVERIFY(!SearchPanel::probeScript().contains(".click("));
        const auto fill = SearchPanel::fillScript(png);
        QVERIFY(fill.contains(QString::fromLatin1(png.toBase64())));
        QVERIFY(fill.contains("new Event('change', {bubbles: true})"));
        QVERIFY(!fill.contains(".click("));

        QCOMPARE(SearchPanel::acceptLanguage("en"), "en");
        QCOMPARE(SearchPanel::acceptLanguage("ru"), "ru,en;q=0.9");
        QCOMPARE(SearchPanel::acceptLanguage("pt_BR"), "pt-BR,pt;q=0.9,en;q=0.8");
        QCOMPARE(SearchPanel::acceptLanguage(""), "en");
        QCOMPARE(SearchPanel::browserUserAgent(
                     "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                     "QtWebEngine/6.14.0 Chrome/134.0.6998.208 Safari/537.36"),
                 "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                 "Chrome/134.0.6998.208 Safari/537.36");
        // The panel reads as Chrome on a phone, so engines send pages that fit its width.
        QCOMPARE(SearchPanel::phoneUserAgent(
                     "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                     "QtWebEngine/6.14.0 Chrome/134.0.6998.208 Safari/537.36"),
                 "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) "
                 "Chrome/134.0.6998.208 Mobile Safari/537.36");
        QCOMPARE(SearchPanel::phoneUserAgent(
                     "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/134.0.0.0 Mobile Safari/537.36"),
                 "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) "
                 "Chrome/134.0.0.0 Mobile Safari/537.36");
        // A side panel on wide screens, away from the selection; a bottom sheet on narrow or
        // portrait ones.
        using SearchPanel::placement;
        const auto wide = placement({1600, 1000}, QRectF(100, 100, 300, 200));
        QVERIFY(wide.side);
        QCOMPARE(wide.rect, QRect(948, 12, 640, 976));
        const auto left = placement({1600, 1000}, QRectF(1100, 300, 300, 200));
        QVERIFY(left.side);
        QCOMPARE(left.rect, QRect(12, 12, 640, 976));
        const auto narrow = placement({800, 600}, QRectF(100, 100, 300, 200));
        QVERIFY(!narrow.side);
        QCOMPARE(narrow.rect, QRect(12, 228, 776, 360));
        const auto portrait = placement({1000, 1600}, {});
        QVERIFY(!portrait.side);
        QCOMPARE(portrait.rect, QRect(12, 628, 976, 960));
        QCOMPARE(SearchPanel::pasteUrl("google"), QUrl("https://www.google.com/?olud"));
        QCOMPARE(SearchPanel::pasteUrl("tineye"), QUrl("https://tineye.com/"));
        QCOMPARE(SearchPanel::pasteUrl("bing"), QUrl("https://www.bing.com/images"));
        QCOMPARE(SearchPanel::pasteUrl("yandex"), QUrl("https://yandex.com/images/"));
    }
    // Search image keeps the overlay, its frozen screen and the selection: the results open in a
    // panel inside it. Google's own page uploads; a consent dialog and a robot check are the
    // user's. Another area becomes a second result, each keeps its page, and Esc closes the
    // panel before the overlay.
    void search_panel_opens_inside_the_overlay_with_results_and_esc_order() {
        using SearchPanel::State;
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "google"}});
        auto *overlay = openVisualSearch();
        QVERIFY(overlay);
        auto *panel = panelOf(overlay);
        QVERIFY(panel && !panel->isVisible());
        drag(overlay, {{100, 40}, {300, 180}});
        auto *search = visualAction(overlay, "search");
        QVERIFY(search->toolTip().contains("show the results beside it"));
        search->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(VisualSearch::overlay(), overlay);
        QVERIFY(overlay->isVisible() && panel->isVisible());
        QVERIFY(!panel->isWindow());
        auto *first = views.view();
        QVERIFY(first);
        // No window of its own: the page is part of the overlay.
        QCOMPARE(first->widget()->window(), overlay);
        // A bottom sheet in this narrow overlay; the toolbar stays above it.
        QCOMPARE(panel->geometry().adjusted(14, 14, -14, -14), QRect(12, 228, 776, 360));
        auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
        QVERIFY(bar->isVisible() && bar->geometry().bottom() < 228);
        QCOMPARE(panel->state(), State::Loading);
        auto *title = panel->findChild<QLabel *>("searchPanelStateTitle");
        QVERIFY(title && title->isVisible());
        QCOMPARE(title->text(), UiText::tr("Searching with %1…").arg("Google Lens"));
        QCOMPARE(first->loads, QList<QUrl>{QUrl("https://www.google.com/")});
        QVERIFY(host.sent.isEmpty()); // Google's page uploads; the app sends nothing.

        // Google's cookie dialog: the panel shows the page and names it; it never answers.
        first->arrive(QUrl("https://www.google.com/"), {{"consent", true}});
        QCOMPARE(panel->state(), State::Consent);
        auto *hint = panel->findChild<QLabel *>("searchPanelHint");
        QVERIFY(hint->isVisible() && hint->text().contains("cookie settings"));
        QVERIFY(first->widget()->isVisible());
        QVERIFY(first->posts.isEmpty());
        for (const auto &script : first->scripts)
            QVERIFY(!script.contains(".click("));
        QCOMPARE(first->historyCleared, 1); // Google's page starts this search's history.
        // Answered: the dialog closes without a new page; the panel sees it and posts.
        first->probe = {};
        QTRY_COMPARE(first->posts.size(), 1);
        QCOMPARE(panel->state(), State::Loading);
        const auto posted = first->posts.first();
        QVERIFY(posted.url.toString().startsWith("https://lens.google.com/upload?ep=ccm&s=&st="));
        QVERIFY(posted.contentType.startsWith("multipart/form-data; boundary="));
        QVERIFY(posted.body.contains("name=\"encoded_image\"; filename=\"image.png\""));
        QVERIFY(posted.body.contains("\x89PNG"));
        // A consent page after the upload: once answered the upload goes again, once.
        first->arrive(QUrl("https://consent.google.com/m?continue=https://lens.google.com/upload"));
        QCOMPARE(panel->state(), State::Consent);
        first->arrive(QUrl("https://lens.google.com/upload?ep=ccm"));
        QCOMPARE(first->posts.size(), 2);
        first->arrive(QUrl("https://consent.google.com/m?continue=x"));
        first->arrive(QUrl("https://lens.google.com/upload?ep=ccm"));
        QCOMPARE(first->posts.size(), 2);
        // "Unusual traffic": the page is shown for the user, with Retry and another engine.
        first->arrive(QUrl("https://www.google.com/sorry/index?continue=x"));
        QCOMPARE(panel->state(), State::Check);
        QCOMPARE(hint->text(), UiText::tr("%1 asks to confirm you're not a robot. Complete the "
                                          "check below, or try another engine.")
                                   .arg("Google Lens"));
        QVERIFY(panel->findChild<QPushButton *>("searchPanelHintRetry")->isVisible());
        QVERIFY(panel->findChild<QPushButton *>("searchPanelHintOther")->isVisible());
        first->arrive(QUrl("https://www.google.com/search?vsrid=A&udm=26&lns_mode=un"));
        QCOMPARE(panel->state(), State::Showing);
        QVERIFY(first->widget()->isVisible() && !hint->isVisible());
        // Saved in History: a picture, and no results URL for Google.
        auto saved = host.sent.last();
        QCOMPARE(saved["type"].toString(), "history_search");
        QCOMPARE(saved["engine"].toString(), "google");
        QVERIFY(saved["url"].toString().isEmpty());
        QCOMPARE(QImage(saved["path"].toString()).size(), QSize(200, 140));

        // Another area while the panel is open is searched at once, as a second result.
        drag(overlay, {{420, 30}, {600, 170}});
        QCOMPARE(panel->count(), 2);
        auto *second = views.view();
        QVERIFY(second && second != first);
        QCOMPARE(second->loads, QList<QUrl>{QUrl("https://www.google.com/")});
        second->arrive(QUrl("https://www.google.com/"));
        QCOMPARE(second->posts.size(), 1);
        second->arrive(QUrl("https://www.google.com/search?vsrid=B&udm=26"));
        QVERIFY(second->widget()->isVisible() && !first->widget()->isVisible());
        QCOMPARE(host.sent.last()["type"].toString(), "history_search");
        // The offscreen screen may have resized the overlay meanwhile; the frozen picture
        // scales with it.
        QCOMPARE(QImage(host.sent.last()["path"].toString()).width(), 180);
        // Switching keeps each page: nothing loads again.
        // A link inside the first result's page: a second page of its results.
        first->arrive(QUrl("https://www.google.com/search?vsrid=A&udm=26&start=10"));
        auto *chip = panel->findChild<QAbstractButton *>("searchPanelResult1");
        QVERIFY(chip && chip->isVisible());
        chip->click();
        QVERIFY(chip->isChecked());
        QVERIFY(first->widget()->isVisible() && !second->widget()->isVisible());
        QCOMPARE(first->loads.size(), 1);
        QCOMPARE(first->posts.size(), 2);
        QCOMPARE(views.registry.created, 2);

        // Back goes back in the current result's page.
        if (QGuiApplication::platformName() == "offscreen")
            QApplication::setActiveWindow(overlay);
        auto *back = panel->findChild<QPushButton *>("searchPanelBack");
        QVERIFY(back->isEnabled());
        back->click();
        QCOMPARE(first->url(), QUrl("https://www.google.com/search?vsrid=A&udm=26&lns_mode=un"));
        // The first results page: Back stops here, before Google's upload and consent pages.
        QVERIFY(!back->isEnabled());
        // Esc: the panel first, also from inside the page, then the overlay.
        QTest::keyClick(first->widget(), Qt::Key_Escape);
        QVERIFY(!panel->isVisible());
        QCOMPARE(VisualSearch::overlay(), overlay);
        QVERIFY(overlay->isVisible());
        // Search image opens it again with a new result; the earlier ones stay.
        visualAction(overlay, "search")->click();
        QVERIFY(panel->isVisible());
        QCOMPARE(panel->count(), 3);
        panel->findChild<QPushButton *>("searchPanelClose")->click();
        QVERIFY(!panel->isVisible());
        QTest::keyClick(overlay, Qt::Key_Escape);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
        QCOMPARE(views.registry.destroyed, views.registry.created);
    }
    // No stage loads forever: each ends in a page or a state that names the problem, with
    // Retry and another engine.
    // Dragging the bottom sheet's handle resizes it within 30–90 % of the overlay's height, and
    // a double-click switches between the default and the largest size; a side panel's inner
    // edge does the same with its width (30–70 %). Either leaves room for the toolbar. The size
    // stays for this session.
    void search_panel_resizes_with_its_handle() {
        using SearchPanel::largestShare;
        using SearchPanel::resizedRect;
        // The limits, and the room kept for the toolbar.
        const SearchPanel::Placement wide{QRect(948, 12, 640, 976), true};
        QCOMPARE(resizedRect({1600, 1000}, wide, 0), QRect(948, 12, 640, 976));
        QCOMPARE(resizedRect({1600, 1000}, wide, 0.9), QRect(468, 12, 1120, 976));
        QCOMPARE(resizedRect({1600, 1000}, wide, 0.1), QRect(1108, 12, 480, 976));
        QCOMPARE(resizedRect({1600, 1000}, wide, 0.9, {800, 44}), QRect(824, 12, 764, 976));
        QCOMPARE(resizedRect({1600, 1000}, wide, 0.9, {1400, 44}), QRect(1108, 12, 480, 976));
        const SearchPanel::Placement sheet{QRect(12, 228, 776, 360), false};
        QCOMPARE(resizedRect({800, 600}, sheet, 1), QRect(12, 48, 776, 540));
        QCOMPARE(resizedRect({800, 600}, sheet, 0.1), QRect(12, 408, 776, 180));
        QCOMPARE(resizedRect({800, 600}, sheet, 1, {700, 64}), QRect(12, 88, 776, 500));
        const SearchPanel::Placement left{QRect(12, 12, 640, 976), true};
        QCOMPARE(resizedRect({1600, 1000}, left, 0.5), QRect(12, 12, 800, 976));
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "bing"}});
        const auto reset = qScopeGuard([] {
            SearchPanel::sheetShare = SearchPanel::sideShare = 0;
            closeVisualSearch();
        });
        const auto open = [] {
            auto *overlay = openVisualSearch();
            drag(overlay, {{100, 40}, {300, 180}});
            visualAction(overlay, "search")->click();
            return overlay;
        };
        // The toolbar's room is known before any selection, as for a search reopened from
        // History.
        QVERIFY(panelOf(openVisualSearch())->keepFree().width() > 200);
        closeVisualSearch();
        auto *overlay = open();
        auto *panel = panelOf(overlay);
        QVERIFY(panel && panel->isVisible());
        const auto body = [&panel] { return panel->geometry().adjusted(14, 14, -14, -14); };
        auto *grip = panel->findChild<QWidget *>("searchPanelGrip");
        QVERIFY(grip && grip->isVisible());
        QCOMPARE(grip->cursor().shape(), Qt::SizeVerCursor);
        QVERIFY(!grip->toolTip().isEmpty());
        // Along the sheet's top edge, above its controls.
        auto *engine = panel->findChild<QWidget *>("searchPanelEngine");
        QVERIFY(grip->geometry().bottom() < engine->mapTo(panel, QPoint()).y());
        QCOMPARE(body(), QRect(12, 228, 776, 360));
        QVERIFY(panel->keepFree);
        const QSize keep = panel->keepFree();
        QVERIFY(keep.width() > 200 && keep.height() > 20);
        const int tallest = qRound(600 * largestShare({800, 600}, false, keep));
        const int widest = qRound(1600 * largestShare({1600, 1000}, true, keep));
        QVERIFY(tallest > 480 && widest > 740);
        const auto pull = [&grip](int dx, int dy) {
            const QPoint from = grip->rect().center();
            drag(grip, {from, from + QPoint(dx, dy)});
        };
        // Up by 120 px: taller by as much, the bottom edge stays; the toolbar stays above it.
        pull(0, -120);
        QCOMPARE(body(), QRect(12, 108, 776, 480));
        auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
        QVERIFY(bar->isVisible() && bar->geometry().top() < 108);
        // At most 90 % of the overlay's height with room for the toolbar, at least 30 %.
        pull(0, -300);
        QCOMPARE(body(), QRect(12, 588 - tallest, 776, tallest));
        QVERIFY(bar->geometry().bottom() < 588 - tallest);
        pull(0, 600);
        QCOMPARE(body(), QRect(12, 408, 776, 180));
        // A double-click: the largest size, then the default one.
        QTest::mouseDClick(grip, Qt::LeftButton, {}, grip->rect().center());
        QCOMPARE(body(), QRect(12, 588 - tallest, 776, tallest));
        QTest::mouseDClick(grip, Qt::LeftButton, {}, grip->rect().center());
        QCOMPARE(body(), QRect(12, 228, 776, 360));
        // The next overlay of this session opens with the size chosen last.
        pull(0, -120);
        closeVisualSearch();
        overlay = open();
        panel = panelOf(overlay);
        grip = panel->findChild<QWidget *>("searchPanelGrip");
        bar = overlay->findChild<QWidget *>("visualSearchBar");
        QVERIFY(panel && panel->isVisible() && grip && bar);
        QCOMPARE(body(), QRect(12, 108, 776, 480));
        // On a wide screen the side panel's inner edge changes its width; the outer one stays.
        overlay->resize(1600, 1000);
        QCOMPARE(body(), QRect(948, 12, 640, 976));
        QCOMPARE(grip->cursor().shape(), Qt::SizeHorCursor);
        QVERIFY(grip->geometry().contains(QPoint(14, panel->height() / 2)));
        pull(-100, 0);
        QCOMPARE(body(), QRect(848, 12, 740, 976));
        pull(-600, 0);
        QCOMPARE(body(), QRect(1588 - widest, 12, widest, 976));
        // Wider than half the overlay, it still leaves the part on its left to the toolbar,
        // which fits there.
        QCOMPARE(panel->freeArea(), QRect(0, 0, 1580 - widest, 1000));
        QVERIFY(bar->isVisible() && bar->geometry().left() >= 0 &&
                bar->geometry().right() < 1588 - widest);
        pull(1000, 0);
        QCOMPARE(body(), QRect(1108, 12, 480, 976));
        QTest::mouseDClick(grip, Qt::LeftButton, {}, grip->rect().center());
        QCOMPARE(body(), QRect(1588 - widest, 12, widest, 976));
        QTest::mouseDClick(grip, Qt::LeftButton, {}, grip->rect().center());
        QCOMPARE(body(), QRect(948, 12, 640, 976));
        // The sheet kept its own size.
        overlay->resize(800, 600);
        QCOMPARE(body(), QRect(12, 108, 776, 480));
    }
    // On a short or not very wide screen the panel never covers the toolbar: a side panel leaves
    // the toolbar at its most compact room beside it, also at its default width, or the panel
    // becomes a bottom sheet; a sheet at its largest leaves a row above it. In English and in
    // Russian, whose toolbar is wider.
    void search_panel_never_covers_the_toolbar_on_short_screens() {
        using SearchPanel::placement;
        using SearchPanel::resizedRect;
        // 1100 px are too few for a side panel of 30 % and a 776 px toolbar; 1280 px are enough,
        // and the panel's default 40 % becomes narrower to leave the toolbar its room.
        QVERIFY(placement({1100, 600}, {}).side);
        QVERIFY(!placement({1100, 600}, {}, {776, 44}).side);
        const auto at = placement({1280, 600}, {}, {776, 44});
        QVERIFY(at.side);
        QCOMPARE(at.rect, QRect(756, 12, 512, 576));
        QCOMPARE(resizedRect({1280, 600}, at, 0, {776, 44}), QRect(800, 12, 468, 576));
        QCOMPARE(resizedRect({1280, 600}, at, 0.9, {776, 44}), QRect(800, 12, 468, 576));
        QCOMPARE(resizedRect({1280, 600}, at, 0, {}), at.rect);
        // A sheet's default size leaves the row too, on a screen too short for its 300 px.
        const auto low = placement({900, 300}, {}, {776, 44});
        QVERIFY(!low.side);
        QCOMPARE(resizedRect({900, 300}, low, 0, {776, 44}), QRect(12, 68, 876, 220));
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "bing"}});
        const auto reset = qScopeGuard([] {
            SearchPanel::sheetShare = SearchPanel::sideShare = 0;
            closeVisualSearch();
        });
        for (const QString &qm : {QString(), QString(":/i18n/ranslator_ru.qm")}) {
            QTranslator catalog;
            if (!qm.isEmpty()) {
                if (!catalog.load(qm)) {
                    qWarning("No Russian catalog in this build; English only.");
                    continue;
                }
                QCoreApplication::installTranslator(&catalog);
            }
            const auto restore =
                qScopeGuard([&catalog] { QCoreApplication::removeTranslator(&catalog); });
            for (const QSize size : {QSize(900, 600), QSize(1280, 600), QSize(1100, 600),
                                     QSize(1366, 768), QSize(800, 480), QSize(1280, 400)}) {
                SearchPanel::sheetShare = SearchPanel::sideShare = 0;
                auto *overlay = openVisualSearch();
                overlay->resize(size);
                drag(overlay, {{100, 40}, {300, 180}});
                visualAction(overlay, "search")->click();
                auto *panel = panelOf(overlay);
                QVERIFY(panel && panel->isVisible());
                auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
                auto *grip = panel->findChild<QWidget *>("searchPanelGrip");
                QVERIFY(bar && grip);
                const bool sheet = grip->cursor().shape() == Qt::SizeVerCursor;
                const auto clear = [&](const char *step) {
                    const QRect body = panel->geometry().adjusted(14, 14, -14, -14);
                    const QString where = QString("%1x%2 %3 %4")
                                              .arg(size.width())
                                              .arg(size.height())
                                              .arg(QString(step), qm.isEmpty() ? "en" : "ru");
                    QVERIFY2(bar->isVisible(), qPrintable(where));
                    QVERIFY2(QRect(QPoint(), size).contains(bar->geometry()), qPrintable(where));
                    QVERIFY2(QRect(QPoint(), size).contains(body), qPrintable(where));
                    QVERIFY2(!bar->geometry().intersects(body), qPrintable(where));
                };
                clear("default");
                QTest::mouseDClick(grip, Qt::LeftButton, {}, grip->rect().center());
                clear("double-click");
                const QPoint from = grip->rect().center();
                drag(grip, {from, from + (sheet ? QPoint(0, -2000) : QPoint(-2000, 0))});
                clear("largest");
                drag(grip, {grip->rect().center(),
                            grip->rect().center() + (sheet ? QPoint(0, 2000) : QPoint(2000, 0))});
                clear("smallest");
                closeVisualSearch();
            }
        }
    }
    // A search's thumbnail shows its whole area, letterboxed on a quiet backdrop: a wide area
    // keeps both ends, in the panel's result chips and in History → Searches.
    void search_thumbnails_show_the_whole_area() {
        // Red at the left end, green at the right one, blue between.
        QImage wide(600, 100, QImage::Format_RGB32);
        wide.fill(QColor(0, 0, 255));
        {
            QPainter p(&wide);
            p.fillRect(0, 0, 80, 100, QColor(255, 0, 0));
            p.fillRect(520, 0, 80, 100, QColor(0, 255, 0));
        }
        const auto close = [](QColor seen, QColor wanted) {
            return qAbs(seen.red() - wanted.red()) < 60 &&
                   qAbs(seen.green() - wanted.green()) < 60 &&
                   qAbs(seen.blue() - wanted.blue()) < 60;
        };
        for (const bool dark : {false, true}) {
            const QImage tile = SearchPanel::thumbnail(wide, 40, 1, 10, dark)
                                    .toImage()
                                    .convertToFormat(QImage::Format_ARGB32);
            QCOMPARE(tile.size(), QSize(40, 40));
            QVERIFY(close(tile.pixelColor(2, 20), Qt::red));
            QVERIFY(close(tile.pixelColor(37, 20), Qt::green));
            QVERIFY(close(tile.pixelColor(20, 20), Qt::blue));
            // Above and below the picture: the backdrop, faint but not empty.
            for (const QPoint point : {QPoint(20, 4), QPoint(20, 35)}) {
                const QColor backdrop = tile.pixelColor(point);
                QVERIFY(backdrop.alpha() > 0 && backdrop.alpha() < 60);
            }
        }
        // A tall area keeps its top and bottom.
        const QImage tall =
            SearchPanel::thumbnail(wide.transformed(QTransform().rotate(90)), 40, 2, 10, false)
                .toImage();
        QCOMPARE(tall.size(), QSize(80, 80));
        QVERIFY(close(tall.pixelColor(40, 3), Qt::red));
        QVERIFY(close(tall.pixelColor(40, 76), Qt::green));
        QVERIFY(tall.pixelColor(6, 40).alpha() < 60);
        // The result chip of a wide area in the panel.
        {
            FakeSearchViews views;
            VisualSearchHost host({{"engine", "bing"}});
            QImage screen(800, 600, QImage::Format_RGB32);
            screen.fill(Qt::white);
            {
                QPainter p(&screen);
                p.drawImage(100, 40, wide);
            }
            VisualSearch::captured(screen, nullptr);
            auto *overlay = VisualSearch::overlay();
            QVERIFY(overlay);
            overlay->resize(800, 600);
            drag(overlay, {{100, 40}, {700, 140}});
            visualAction(overlay, "search")->click();
            auto *chip = panelOf(overlay)->findChild<QWidget *>("searchPanelResult1");
            QVERIFY(chip && chip->isVisible());
            const QImage shown = chip->grab().toImage();
            const qreal ratio = shown.devicePixelRatio();
            const auto at = [&shown, ratio](int x, int y) {
                return shown.pixelColor(qRound(x * ratio), qRound(y * ratio));
            };
            // The chip's 40 px picture starts 3 px in; the area is 6 to 7 px tall, centred.
            QVERIFY(close(at(6, 23), Qt::red));
            QVERIFY(close(at(39, 23), Qt::green));
            QVERIFY(close(at(23, 23), Qt::blue));
            QVERIFY(!close(at(23, 10), Qt::blue));
            closeVisualSearch();
        }
        // The same picture in History → Searches.
        Window window(defaults(), true);
        window.resize(564, 720);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        History::toggle(&window);
        auto *panel = History::panel(&window);
        QVERIFY(panel && panel->isVisible());
        panel->findChild<QPushButton *>("historySearchesOnly")->click();
        QTemporaryDir directory;
        const QString picture = directory.filePath("wide.png");
        QVERIFY(wide.save(picture));
        History::receive(
            {{"type", "history_items"},
             {"kind", "searches"},
             {"items", QJsonArray{QJsonObject{{"id", "w"},
                                              {"time", double(QDateTime::currentMSecsSinceEpoch())},
                                              {"engine", "bing"},
                                              {"url", "https://www.bing.com/images/search?q=w"},
                                              {"image", picture}}}},
             {"query", ""},
             {"pinned", false},
             {"total", 1},
             {"enabled", true}});
        auto *list = panel->findChild<QListView *>("historyList");
        QCOMPARE(list->model()->rowCount(), 1);
        const QRect row = list->visualRect(list->model()->index(0, 0));
        const QImage shown = list->viewport()->grab().toImage();
        const qreal ratio = shown.devicePixelRatio();
        // Along the row's middle, through the thumbnail at its left: both ends of the area.
        bool red = false, green = false;
        for (int x = row.left(); x < row.left() + row.height(); ++x) {
            const QColor seen =
                shown.pixelColor(qRound(x * ratio), qRound(row.center().y() * ratio));
            red = red || close(seen, Qt::red);
            green = green || close(seen, Qt::green);
        }
        QVERIFY(red && green);
    }
    void search_panel_ends_every_stage_in_a_page_or_a_named_state() {
        using SearchPanel::State;
        FakeSearchViews views(true, 60);
        VisualSearchHost host({{"engine", "google"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        auto *view = views.view();
        auto *title = panel->findChild<QLabel *>("searchPanelStateTitle");
        auto *detail = panel->findChild<QLabel *>("searchPanelStateDetail");
        auto *retry = panel->findChild<QPushButton *>("searchPanelRetry");
        auto *other = panel->findChild<QPushButton *>("searchPanelOtherEngine");
        QVERIFY(title && detail && retry && other);
        // Google never answers: the load stops and the panel says so.
        QTRY_COMPARE(panel->state(), State::NetworkError);
        QCOMPARE(view->stops, 1);
        QCOMPARE(title->text(), UiText::tr("Could not reach %1").arg("Google Lens"));
        QCOMPARE(detail->text(),
                 UiText::tr("%1 did not answer in time. Check the network and retry.")
                     .arg("Google Lens"));
        QVERIFY(retry->isVisible() && other->isVisible());
        // Retry loads again; a network error is named at once.
        retry->click();
        QCOMPARE(view->loads.size(), 2);
        QCOMPARE(panel->state(), State::Loading);
        view->fail();
        QCOMPARE(panel->state(), State::NetworkError);
        QCOMPARE(detail->text(),
                 UiText::tr("Could not load %1. Check the network connection and retry.")
                     .arg("Google Lens"));
        // The upload went, a page came, but no results: the engine is unavailable.
        retry->click();
        view->arrive(QUrl("https://www.google.com/"));
        QCOMPARE(view->posts.size(), 1);
        view->arrive(QUrl("https://lens.google.com/upload?ep=ccm"));
        QTRY_COMPARE(panel->state(), State::Unavailable);
        QCOMPARE(title->text(), UiText::tr("%1 is not available right now").arg("Google Lens"));
        QCOMPARE(detail->text(),
                 UiText::tr("%1 did not show results for this image.").arg("Google Lens"));
        // A server error after the upload is named at once, without waiting for the timeout.
        retry->click();
        view->arrive(QUrl("https://www.google.com/"));
        view->arrive(QUrl("https://lens.google.com/upload?ep=ccm"), {}, 502);
        QCOMPARE(panel->state(), State::Unavailable);
        QCOMPARE(detail->text(),
                 UiText::tr("%1 answered with a server error (%2).").arg("Google Lens").arg(502));
        // A robot check waits for the user as long as it takes.
        retry->click();
        view->arrive(QUrl("https://www.google.com/"));
        view->arrive(QUrl("https://www.google.com/sorry/index?continue=x"));
        QCOMPARE(panel->state(), State::Check);
        QTest::qWait(200);
        QCOMPARE(panel->state(), State::Check);
        // Try another engine: Yandex, uploaded by the Rust core; the toolbar follows.
        panel->findChild<QPushButton *>("searchPanelHintOther")->click();
        auto *menu = panel->findChild<QMenu *>("searchPanelOtherEngines");
        QTRY_VERIFY(menu && menu->isVisible());
        QStringList offered;
        QAction *yandex = nullptr;
        for (auto *action : menu->actions()) {
            offered << action->text();
            if (action->text() == "Yandex")
                yandex = action;
        }
        QCOMPARE(offered, (QStringList{"Bing", "Yandex", "TinEye"}));
        yandex->trigger();
        menu->hide();
        QCOMPARE(panel->engine(), "yandex");
        QCOMPARE(overlay->findChild<QComboBox *>("visualSearchEngineChoice")->currentData(),
                 QVariant("yandex"));
        auto upload = host.sent.last();
        QCOMPARE(upload["type"].toString(), "visual_search_upload");
        QCOMPARE(upload["engine"].toString(), "yandex");
        QVERIFY(upload["id"].isString());
        // The Rust core does not answer in time: the upload is cancelled.
        QTRY_COMPARE(panel->state(), State::NetworkError);
        QCOMPARE(host.sent.last()["type"].toString(), "visual_search_cancel");
        QCOMPARE(host.sent.last()["id"], upload["id"]);
        // The Rust core's errors keep their kind.
        retry->click();
        upload = host.sent.last();
        Modes::receive({{"type", "visual_search_error"},
                        {"id", upload["id"]},
                        {"kind", "unavailable"},
                        {"text", "Yandex is limiting requests right now."}});
        QCOMPARE(panel->state(), State::Unavailable);
        QCOMPARE(detail->text(), "Yandex is limiting requests right now.");
        retry->click();
        upload = host.sent.last();
        Modes::receive({{"type", "visual_search_error"},
                        {"id", upload["id"]},
                        {"kind", "network"},
                        {"text", "Yandex did not answer in time."}});
        QCOMPARE(panel->state(), State::NetworkError);
        // A results page that stops working.
        retry->click();
        upload = host.sent.last();
        const QString results = "https://yandex.com/images/search?rpt=imageview&cbir_id=X";
        Modes::receive({{"type", "visual_search_url"},
                        {"id", upload["id"]},
                        {"engine", "yandex"},
                        {"url", results}});
        QCOMPARE(view->loads.last(), QUrl(results));
        // Results that are mostly there show before every picture has loaded.
        view->loadProgress(30);
        QCOMPARE(panel->state(), State::Loading);
        view->loadProgress(70);
        QCOMPARE(panel->state(), State::Showing);
        view->arrive(QUrl(results));
        QCOMPARE(panel->state(), State::Showing);
        view->crashed();
        QCOMPARE(panel->state(), State::Unavailable);
        QCOMPARE(detail->text(), UiText::tr("The page stopped working."));
        // TinEye without its upload box.
        auto *engine = panel->findChild<QComboBox *>("searchPanelEngine");
        engine->setCurrentIndex(engine->findData("tineye"));
        QCOMPARE(view->loads.last(), QUrl("https://tineye.com/"));
        view->arrive(QUrl("https://tineye.com/"));
        QTRY_COMPARE(panel->state(), State::Unavailable);
        QCOMPARE(detail->text(), UiText::tr("%1 did not show its upload box.").arg("TinEye"));
        auto *browser = panel->findChild<QPushButton *>("searchPanelStateBrowser");
        QVERIFY(browser && browser->isVisible());
        // Yandex shows its upload page for a results link it no longer knows: the image is
        // uploaded once more, then the panel says so and offers the browser.
        engine->setCurrentIndex(engine->findData("yandex"));
        upload = host.sent.last();
        Modes::receive({{"type", "visual_search_url"},
                        {"id", upload["id"]},
                        {"engine", "yandex"},
                        {"url", results}});
        view->arrive(QUrl("https://yandex.com/images/touch/?lr=100"));
        QCOMPARE(panel->state(), State::Loading);
        const auto again = host.sent.last();
        QCOMPARE(again["type"].toString(), "visual_search_upload");
        QVERIFY(again["id"] != upload["id"]);
        Modes::receive({{"type", "visual_search_url"},
                        {"id", again["id"]},
                        {"engine", "yandex"},
                        {"url", results + "2"}});
        QCOMPARE(view->loads.last(), QUrl(results + "2"));
        view->arrive(QUrl("https://yandex.com/images/touch/"));
        QCOMPARE(panel->state(), State::Unavailable);
        const auto startPageText =
            UiText::tr("%1 showed its start page instead of the results. Open it in your "
                       "browser and paste the image there, retry, or try another engine.");
        QCOMPARE(detail->text(), startPageText.arg("Yandex"));
        QVERIFY(browser->isVisible());
        // The link led nowhere: the browser gets Yandex's page and the image to paste there.
        host.opened.clear();
        QApplication::clipboard()->clear();
        browser->click();
        QCOMPARE(host.opened, QList<QUrl>{SearchPanel::pasteUrl("yandex")});
        QVERIFY(!QApplication::clipboard()->image().isNull());
        closeVisualSearch();
    }
    // Each page is a web renderer process: once nobody has seen the panel for a while, only the
    // current result keeps its page, so coming back shows it at once; the others load again.
    void search_panel_keeps_only_the_current_page_while_nobody_sees_it() {
        using SearchPanel::State;
        FakeSearchViews views;
        const int previousIdle = std::exchange(SearchPanel::idleRelease, 100);
        const auto restoreIdle =
            qScopeGuard([previousIdle] { SearchPanel::idleRelease = previousIdle; });
        VisualSearchHost host({{"engine", "yandex"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        const auto results = [](int n) {
            return QString("https://yandex.com/images/search?rpt=imageview&cbir_id=y%1").arg(n);
        };
        const auto reply = [&host](const QString &url) {
            const auto upload = host.sent.last();
            QCOMPARE(upload["type"].toString(), "visual_search_upload");
            QVERIFY(Modes::receive({{"type", "visual_search_url"},
                                    {"id", upload["id"]},
                                    {"engine", upload["engine"]},
                                    {"url", url}}));
        };
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        reply(results(1));
        views.view()->arrive(QUrl(results(1)));
        int number = 1;
        for (const QRect area : {QRect(420, 30, 150, 120), QRect(20, 20, 60, 60)}) {
            drag(overlay, {area.topLeft(), area.bottomRight()});
            reply(results(++number));
            views.view()->arrive(QUrl(results(number)));
        }
        auto *current = views.view();
        QCOMPARE(views.registry.live.size(), 3);
        // In sight, every page stays.
        QTest::qWait(250);
        QCOMPARE(views.registry.live.size(), 3);
        // The overlay steps aside for the browser: after a while only the current page is left.
        QVERIFY(!current->navigationRequested(QUrl("https://example.com/flag"), true));
        QTRY_VERIFY(!overlay->isVisible());
        QTRY_COMPARE(views.registry.live.size(), 1);
        QCOMPARE(views.registry.live.first(), current);
        VisualSearch::start();
        QVERIFY(overlay->isVisible() && panel->isVisible());
        QCOMPARE(panel->state(), State::Showing);
        QVERIFY(current->widget()->isVisible());
        // An older result loads its results URL again, without a new upload.
        const int created = views.registry.created, sent = host.sent.size();
        panel->findChild<QAbstractButton *>("searchPanelResult1")->click();
        QCOMPARE(views.registry.created, created + 1);
        QCOMPARE(views.view()->loads, QList<QUrl>{QUrl(results(1))});
        QCOMPARE(host.sent.size(), sent);
        views.view()->arrive(QUrl(results(1)));
        QCOMPARE(views.registry.live.size(), 2);
        // Closed and opened again in time: nothing goes.
        panel->dismiss();
        QTest::qWait(30);
        panel->present();
        QTest::qWait(250);
        QCOMPARE(views.registry.live.size(), 2);
        closeVisualSearch();
        QCOMPARE(views.registry.live.size(), 0);
    }
    // A web view that cannot start (its module did not load) ends the search with a state that
    // points to the browser instead of an empty panel.
    void search_panel_without_a_web_view_points_to_the_browser() {
        using SearchPanel::State;
        FakeSearchViews views;
        SearchPanel::createView = [](QWidget *) -> SearchPanel::View * { return nullptr; };
        VisualSearchHost host({{"engine", "google"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        // Not an engine failure: no red mark, no Retry or other engine (neither can help), and
        // Open in browser is the main action.
        QCOMPARE(panel->state(), State::NoView);
#ifdef HAVE_WEBENGINE
        QCOMPARE(panel->findChild<QLabel *>("searchPanelStateTitle")->text(),
                 UiText::tr("The results view could not start"));
        QCOMPARE(panel->findChild<QLabel *>("searchPanelStateDetail")->text(),
                 UiText::tr("Open the results of %1 in your browser instead.").arg("Google Lens"));
#else
        QCOMPARE(panel->findChild<QLabel *>("searchPanelStateTitle")->text(),
                 UiText::tr("%1 opens in your browser").arg("Google Lens"));
        QCOMPARE(panel->findChild<QLabel *>("searchPanelStateDetail")->text(),
                 UiText::tr("This build of Ranslator has no results view. Choose Open in "
                            "browser to see the results."));
#endif
        QVERIFY(!panel->findChild<QPushButton *>("searchPanelRetry")->isVisible());
        QVERIFY(!panel->findChild<QPushButton *>("searchPanelOtherEngine")->isVisible());
        auto *browser = panel->findChild<QPushButton *>("searchPanelStateBrowser");
        QVERIFY(browser->isVisible() && !browser->property("quiet").toBool());
        QVERIFY(panel->findChild<QAbstractButton *>("searchPanelBrowser")->isEnabled());
        // The image goes to the clipboard and Google Lens opens, where it is pasted.
        QApplication::clipboard()->clear();
        browser->click();
        QCOMPARE(host.opened, QList<QUrl>{SearchPanel::pasteUrl("google")});
        QVERIFY(!QApplication::clipboard()->image().isNull());
        closeVisualSearch();
    }
#ifdef HAVE_WEBENGINE
    // A system that does not let Chromium sandbox web pages (an AppImage on Ubuntu 23.10 and
    // later): the web engine does not start, and the panel says why and offers the browser.
    void search_panel_without_the_web_sandbox_says_why_and_offers_the_browser() {
        using SearchPanel::State;
        FakeSearchViews views;
        SearchPanel::createView = [](QWidget *) -> SearchPanel::View * { return nullptr; };
        SearchPanel::sandboxUnavailable = true;
        struct Reset {
            ~Reset() { SearchPanel::sandboxUnavailable = false; }
        } reset;
        VisualSearchHost host({{"engine", "bing"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        QCOMPARE(panel->state(), State::NoView);
        QCOMPARE(panel->findChild<QLabel *>("searchPanelStateTitle")->text(),
                 UiText::tr("%1 opens in your browser").arg("Bing"));
        QCOMPARE(panel->findChild<QLabel *>("searchPanelStateDetail")->text(),
                 UiText::tr("This system does not allow the sandbox Ranslator keeps web pages "
                            "in. Choose Open in browser to see the results."));
        QVERIFY(!panel->findChild<QPushButton *>("searchPanelRetry")->isVisible());
        auto *browser = panel->findChild<QPushButton *>("searchPanelStateBrowser");
        QVERIFY(browser->isVisible() && !browser->property("quiet").toBool());
        closeVisualSearch();
    }
#endif
    // Bing shows results only to the session that uploaded the image, and its start page to
    // any other: the panel's own page uploads, as Bing's upload button does, and keeps the
    // results link it is sent to. A start page instead of results is searched once more, then
    // named, with the browser (Bing's page and the image to paste) offered; shown results that
    // turn into the start page, and a saved link that leads there, are searched again too.
    void search_panel_bing_uploads_from_its_own_page() {
        using SearchPanel::State;
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "bing"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        auto *view = views.view();
        QVERIFY(view);
        QVERIFY(host.sent.isEmpty()); // Nothing for the Rust core.
        QCOMPARE(view->posts.size(), 1);
        const auto request = view->posts.first();
        QCOMPARE(
            request.url,
            QUrl("https://www.bing.com/images/search?view=detailv2&iss=sbiupload&FORM=SBIHMP"));
        QVERIFY(request.contentType.startsWith("multipart/form-data; boundary="));
        const QByteArray boundary = request.contentType.mid(request.contentType.indexOf('=') + 1);
        QVERIFY(request.body.startsWith("--" + boundary + "\r\n"));
        QVERIFY(request.body.contains("Content-Disposition: form-data; name=\"imageBin\"\r\n\r\n"));
        QVERIFY(request.body.endsWith("\r\n--" + boundary + "--\r\n"));
        const int at = request.body.indexOf("\r\n\r\n") + 4;
        const QImage sent = QImage::fromData(
            QByteArray::fromBase64(request.body.mid(at, request.body.indexOf("\r\n", at) - at)));
        QCOMPARE(sent.size(), QSize(200, 140));
        QCOMPARE(panel->state(), State::Loading);
        // Bing redirects to its results, and a phone on to a search for the guessed name.
        const QString results = "https://www.bing.com/images/search?view=detailV2&insightsToken=t1";
        QVERIFY(view->navigationRequested(QUrl(results), true));
        view->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=t1"));
        QCOMPARE(panel->state(), State::Showing);
        QCOMPARE(host.sent.last()["type"].toString(), "history_search");
        QCOMPARE(host.sent.last()["url"].toString(), results);
        host.opened.clear();
        panel->findChild<QPushButton *>("searchPanelBrowser")->click();
        QCOMPARE(host.opened, QList<QUrl>{QUrl(results)});
        QTRY_VERIFY(!overlay->isVisible());
        VisualSearch::resume();
        QVERIFY(overlay->isVisible());

        // The start page instead: searched once more, then named.
        drag(overlay, {{420, 30}, {570, 150}});
        view = views.view();
        QCOMPARE(view->posts.size(), 1);
        view->arrive(QUrl("https://www.bing.com/images?FORM=SBIHMP"));
        QCOMPARE(view->posts.size(), 2);
        QCOMPARE(panel->state(), State::Loading);
        view->arrive(QUrl("https://www.bing.com/images/?FORM=SBIHMP"));
        QCOMPARE(view->posts.size(), 2);
        QCOMPARE(panel->state(), State::Unavailable);
        auto *detail = panel->findChild<QLabel *>("searchPanelStateDetail");
        QCOMPARE(detail->text(),
                 UiText::tr("%1 showed its start page instead of the results. Open it in your "
                            "browser and paste the image there, retry, or try another engine.")
                     .arg("Bing"));
        auto *browser = panel->findChild<QPushButton *>("searchPanelStateBrowser");
        QVERIFY(browser->isVisible());
        QVERIFY(panel->findChild<QPushButton *>("searchPanelRetry")->isVisible());
        QApplication::clipboard()->clear();
        host.opened.clear();
        browser->click();
        QCOMPARE(host.opened, QList<QUrl>{QUrl("https://www.bing.com/images")});
        QVERIFY(!QApplication::clipboard()->image().isNull());
        QTRY_VERIFY(!overlay->isVisible());
        VisualSearch::resume();
        // Retry searches anew, with one more try again.
        panel->findChild<QPushButton *>("searchPanelRetry")->click();
        QCOMPARE(view->posts.size(), 3);
        QCOMPARE(panel->state(), State::Loading);
        QVERIFY(!browser->isVisible());
        // Results shown early that turn into the start page (the same history entry).
        view->navigationRequested(QUrl(results + "2"), true);
        view->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=t2"));
        QCOMPARE(panel->state(), State::Showing);
        view->current = QUrl("https://www.bing.com/images?FORM=SBIHMP");
        view->entries[view->index] = view->current;
        view->loadFinished(true);
        QCOMPARE(view->posts.size(), 4);
        QCOMPARE(panel->state(), State::Loading);
        // Pages the user opens after the results are theirs, Bing's start page too.
        view->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=t3"));
        QCOMPARE(panel->state(), State::Showing);
        view->arrive(QUrl("https://www.bing.com/images?FORM=Z9LH"));
        QCOMPARE(panel->state(), State::Showing);
        QCOMPARE(view->posts.size(), 4);

        // A saved results link that leads to the start page here: the saved image is searched.
        QTemporaryDir directory;
        const QString picture = directory.filePath("s.png");
        QVERIFY(flagImage().save(picture));
        VisualSearch::reopen({{"engine", "bing"}, {"url", results}, {"image", picture}});
        view = views.view();
        QCOMPARE(view->loads, QList<QUrl>{QUrl(results)});
        view->arrive(QUrl("https://www.bing.com/images?FORM=SBIHMP"));
        QCOMPARE(view->posts.size(), 1);
        QCOMPARE(panel->state(), State::Loading);
        view->navigationRequested(QUrl(results + "3"), true);
        view->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=t4"));
        QCOMPARE(panel->state(), State::Showing);
        // Its new results link is the one that opens in the browser now.
        host.opened.clear();
        panel->findChild<QPushButton *>("searchPanelBrowser")->click();
        auto *menu = panel->findChild<QMenu *>("searchPanelBrowserMenu");
        QTRY_VERIFY(menu->isVisible());
        menu->hide();
        menu->findChild<QAction *>("searchPanelOpenThis")->trigger();
        QTRY_COMPARE(host.opened, QList<QUrl>{QUrl(results + "3")});
        closeVisualSearch();
    }
    // Yandex: the Rust core uploads and the panel loads the results URL. At most four pages
    // stay loaded; an older result loads its URL again. Links leave for the browser and the
    // overlay closes.
    void search_panel_keeps_four_pages_and_sends_links_to_the_browser() {
        using SearchPanel::State;
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "yandex"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        const auto results = [](int n) {
            return QString("https://yandex.com/images/search?rpt=imageview&cbir_id=y%1").arg(n);
        };
        const auto reply = [&host](const QString &url) {
            const auto upload = host.sent.last();
            QCOMPARE(upload["type"].toString(), "visual_search_upload");
            QVERIFY(Modes::receive({{"type", "visual_search_url"},
                                    {"id", upload["id"]},
                                    {"engine", upload["engine"]},
                                    {"url", url}}));
        };
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        auto upload = host.sent.last();
        QCOMPARE(upload["engine"].toString(), "yandex");
        QCOMPARE(QImage(upload["path"].toString()).size(), QSize(200, 140));
        // Replies to the overlay's numeric ids are not the panel's.
        Modes::receive({{"type", "visual_search_url"}, {"id", 1}, {"url", results(9)}});
        QVERIFY(!views.view());
        reply(results(1));
        auto *first = views.view();
        QCOMPARE(first->loads, QList<QUrl>{QUrl(results(1))});
        first->arrive(QUrl(results(1)));
        QCOMPARE(panel->state(), State::Showing);
        QCOMPARE(first->historyCleared, 1); // Back stays with this search.
        auto saved = host.sent.last();
        QCOMPARE(saved["type"].toString(), "history_search");
        QCOMPARE(saved["url"].toString(), results(1));

        // Four more areas, four more results.
        const QList<QRect> areas{
            {420, 30, 150, 120}, {20, 20, 60, 60}, {620, 20, 150, 150}, {300, 60, 80, 80}};
        int number = 1;
        for (const auto &area : areas) {
            drag(overlay, {area.topLeft(), area.bottomRight()});
            reply(results(++number));
            views.view()->arrive(QUrl(results(number)));
        }
        QCOMPARE(panel->count(), 5);
        QCOMPARE(views.registry.created, 5);
        QCOMPARE(views.registry.live.size(), SearchPanel::livePages);
        // The first result gave its page up: choosing it loads its URL, without an upload or a
        // second History entry.
        const int sent = host.sent.size();
        panel->findChild<QAbstractButton *>("searchPanelResult1")->click();
        QCOMPARE(views.registry.created, 6);
        QCOMPARE(views.view()->loads, QList<QUrl>{QUrl(results(1))});
        views.view()->arrive(QUrl(results(1)));
        QCOMPARE(panel->state(), State::Showing);
        QCOMPARE(host.sent.size(), sent);
        QCOMPARE(views.registry.live.size(), SearchPanel::livePages);
        // The newest kept its page.
        panel->findChild<QAbstractButton *>("searchPanelResult5")->click();
        QCOMPARE(views.registry.created, 6);
        QCOMPARE(panel->state(), State::Showing);

        // Another engine searches the current image again; the toolbar follows. Bing's own
        // page uploads it, in the result's page.
        auto *engine = panel->findChild<QComboBox *>("searchPanelEngine");
        const int uploads = host.sent.size();
        engine->setCurrentIndex(engine->findData("bing"));
        QCOMPARE(host.sent.size(), uploads);
        QCOMPARE(overlay->findChild<QComboBox *>("visualSearchEngineChoice")->currentData(),
                 QVariant("bing"));
        FakeSearchView *page = nullptr;
        for (auto *live : views.registry.live)
            if (!live->posts.isEmpty())
                page = live;
        QVERIFY(page);
        QCOMPARE(page->posts.size(), 1);
        QCOMPARE(page->posts.last().url, SearchPanel::bingUpload({}, "x").url);
        const QString bing = "https://www.bing.com/images/search?view=detailV2&insightsToken=b1";
        QVERIFY(page->navigationRequested(QUrl(bing), true));
        page->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=b1"));
        QCOMPARE(panel->state(), State::Showing);
        QCOMPARE(host.sent.last()["engine"].toString(), "bing");
        QCOMPARE(host.sent.last()["url"].toString(), bing);

        // Engine pages stay; other sites open in the browser, and the overlay steps aside with
        // its results: the Search area shortcut brings them back as they were.
        host.opened.clear();
        QVERIFY(page->navigationRequested(QUrl("https://www.bing.com/images/search?q=x"), true));
        QVERIFY(!VisualSearch::resumable());
        QVERIFY(!page->navigationRequested(QUrl("https://example.com/flag"), true));
        QCOMPARE(host.opened, QList<QUrl>{QUrl("https://example.com/flag")});
        QTRY_VERIFY(!overlay->isVisible());
        QCOMPARE(VisualSearch::overlay(), overlay);
        QVERIFY(VisualSearch::resumable() && !VisualSearch::open());
        QCOMPARE(views.registry.live.size(), SearchPanel::livePages);
        // Another capture mode's screenshot leaves them for later, too.
        QVERIFY(!Modes::closeOverlays());
        QCOMPARE(VisualSearch::overlay(), overlay);
        VisualSearch::start();
        QVERIFY(overlay->isVisible() && panel->isVisible() && VisualSearch::open());
        QVERIFY(!VisualSearch::resumable());
        QCOMPARE(panel->count(), 5);
        QCOMPARE(panel->engine(), "bing");
        QVERIFY(page->widget()->isVisible());
        closeVisualSearch();
        QCOMPARE(views.registry.live.size(), 0);

        // Open in browser: Yandex's results move to the browser as they are.
        overlay = openVisualSearch();
        panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        reply(results(7));
        views.view()->arrive(QUrl(results(7)));
        host.opened.clear();
        auto *browser = panel->findChild<QPushButton *>("searchPanelBrowser");
        QCOMPARE(browser->toolTip(), UiText::tr("Open these results in your browser"));
        browser->click();
        QCOMPARE(host.opened, QList<QUrl>{QUrl(results(7))});
        QTRY_VERIFY(!overlay->isVisible());

        // Google's results cannot move: the image is copied for Google's own page.
        auto *google = openVisualSearch();
        panel = panelOf(google);
        drag(google, {{100, 40}, {300, 180}});
        auto *choice = google->findChild<QComboBox *>("visualSearchEngineChoice");
        choice->setCurrentIndex(choice->findData("google"));
        visualAction(google, "search")->click();
        QApplication::clipboard()->clear();
        host.opened.clear();
        browser = panel->findChild<QPushButton *>("searchPanelBrowser");
        QVERIFY(browser->toolTip().contains("Ctrl+V"));
        browser->click();
        QCOMPARE(host.opened, QList<QUrl>{QUrl("https://www.google.com/?olud")});
        QCOMPARE(QApplication::clipboard()->image().size(), QSize(200, 140));
        QVERIFY(host.statuses.last().contains("Google Lens") &&
                host.statuses.last().contains("Ctrl+V"));
        QTRY_VERIFY(!google->isVisible());
        // A new Search area ends the results that stepped aside.
        QPointer<QWidget> stepped = google;
        openVisualSearch();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!stepped && VisualSearch::overlay() && !VisualSearch::resumable());
    }
    // The chip row keeps every result of the session (up to 50) in a row that scrolls with
    // the wheel, the touchpad and its arrows; the current chip is always in view, and a chip's
    // close mark (or Delete) removes it.
    void search_panel_chip_row_scrolls_and_closes_results() {
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "yandex"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        const auto image = flagImage();
        const auto area = [](int i) { return QRectF(10 + (i % 7) * 90, 10, 60, 60); };
        for (int i = 0; i < 20; ++i)
            panel->search(image, "yandex", area(i));
        QCOMPARE(panel->count(), 20);
        auto *row = panel->findChild<QScrollArea *>("searchPanelResults");
        auto *bar = row->horizontalScrollBar();
        auto *earlier = panel->findChild<QPushButton *>("searchPanelResultsBack");
        auto *later = panel->findChild<QPushButton *>("searchPanelResultsForward");
        // Overflowing: the arrows show, and the newest (current) chip is in view.
        QTRY_VERIFY(bar->maximum() > 0);
        QTRY_COMPARE(bar->value(), bar->maximum());
        QVERIFY(earlier->isVisible() && earlier->isEnabled());
        QVERIFY(later->isVisible() && !later->isEnabled());
        const auto inView = [row](QWidget *chip) {
            const QRect at(chip->mapTo(row->viewport(), QPoint()), chip->size());
            return row->viewport()->rect().contains(at);
        };
        QVERIFY(inView(panel->findChild<QAbstractButton *>("searchPanelResult20")));
        // A wheel turn scrolls sideways by about a chip; a touchpad's sideways swipe by its
        // pixels.
        const auto wheel = [row](QPoint pixels, QPoint angle) {
            const QPointF at(10, 10);
            QWheelEvent event(at, row->viewport()->mapToGlobal(at), pixels, angle, Qt::NoButton,
                              Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(row->viewport(), &event);
        };
        const int end = bar->value();
        wheel({}, {0, 120});
        QCOMPARE(bar->value(), end - 50);
        QVERIFY(later->isEnabled());
        wheel({30, 0}, {30, 0});
        QCOMPARE(bar->value(), end - 80);
        earlier->click();
        QVERIFY(bar->value() < end - 80);
        while (bar->value() > bar->minimum())
            earlier->click();
        QVERIFY(!earlier->isEnabled() && later->isEnabled());
        later->click();
        QVERIFY(bar->value() > bar->minimum());
        // Choosing a chip scrolls it into view.
        bar->setValue(bar->maximum());
        auto *oldest = panel->findChild<QAbstractButton *>("searchPanelResult1");
        QVERIFY(!inView(oldest));
        oldest->click();
        QVERIFY(oldest->isChecked());
        QTRY_VERIFY(inView(oldest));

        // Delete on a chip, or its close mark, removes it; the next newer one is current then.
        QTest::keyClick(oldest, Qt::Key_Delete);
        QTRY_COMPARE(panel->count(), 19);
        QVERIFY(!panel->findChild<QAbstractButton *>("searchPanelResult1"));
        auto *second = panel->findChild<QAbstractButton *>("searchPanelResult2");
        QVERIFY(second->isChecked());
        auto *third = panel->findChild<QAbstractButton *>("searchPanelResult3");
        QTest::mouseClick(third, Qt::LeftButton, {}, QPoint(37, 8));
        QTRY_COMPARE(panel->count(), 18);
        QVERIFY(second->isChecked());
        // A click beside the mark chooses the chip.
        auto *fourth = panel->findChild<QAbstractButton *>("searchPanelResult4");
        QTest::mouseClick(fourth, Qt::LeftButton, {}, QPoint(20, 30));
        QVERIFY(fourth->isChecked() && !second->isChecked());
        QCOMPARE(panel->count(), 18);

        // All of the session stays up to 50 searches; then the oldest goes, and the panel
        // says so.
        auto *note = panel->findChild<QLabel *>("searchPanelNote");
        QVERIFY(!note->isVisible());
        for (int i = 0; panel->count() < SearchPanel::maxResults; ++i)
            panel->search(image, "yandex", area(i));
        QVERIFY(!note->isVisible());
        QVERIFY(panel->findChild<QAbstractButton *>("searchPanelResult2"));
        panel->search(image, "yandex", area(3));
        QCOMPARE(panel->count(), SearchPanel::maxResults);
        QVERIFY(!panel->findChild<QAbstractButton *>("searchPanelResult2"));
        QVERIFY(note->isVisible() && note->text().contains("50"));
        QCOMPARE(views.registry.live.size(), 0); // No reply yet: no page.

        // Closing the last chip closes the panel.
        closeVisualSearch();
        overlay = openVisualSearch();
        panel = panelOf(overlay);
        panel->search(image, "yandex", area(0));
        QVERIFY(panel->isVisible());
        QTest::keyClick(panel->findChild<QAbstractButton *>("searchPanelResult1"), Qt::Key_Delete);
        QTRY_VERIFY(!panel->isVisible());
        QCOMPARE(panel->count(), 0);
    }
    // Back never leaves the results: it stops at the result's first results page and steps
    // over consent and robot check pages; Forward does the same the other way. Choosing the
    // current chip again goes back to its first results page.
    void search_panel_back_stays_with_the_results() {
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "google"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        auto *page = views.view();
        page->arrive(QUrl("https://www.google.com/"));
        QTRY_COMPARE(page->posts.size(), 1);
        const QUrl results("https://www.google.com/search?vsrid=A&udm=26&lns_mode=un");
        const QUrl next("https://www.google.com/search?vsrid=A&udm=26&start=10");
        page->arrive(results);
        auto *back = panel->findChild<QPushButton *>("searchPanelBack");
        auto *forward = panel->findChild<QPushButton *>("searchPanelForward");
        QVERIFY(!back->isEnabled() && forward->isHidden());
        page->arrive(QUrl("https://www.google.com/sorry/index?continue=x"));
        page->arrive(next);
        QCOMPARE(panel->state(), SearchPanel::State::Showing);
        QVERIFY(back->isEnabled());
        back->click();
        QCOMPARE(page->url(), results);
        QVERIFY(!back->isEnabled());
        QVERIFY(forward->isVisible() && forward->isEnabled());
        forward->click();
        QCOMPARE(page->url(), next);
        QVERIFY(forward->isHidden() && back->isEnabled());
        // The current chip, chosen again: its first results page.
        auto *chip = panel->findChild<QAbstractButton *>("searchPanelResult1");
        chip->click();
        QVERIFY(chip->isChecked());
        QCOMPARE(page->url(), results);
        // The page's own history.back() past it (or a mouse's Back button) comes back.
        page->visits.clear();
        page->goTo(0);
        QCOMPARE(page->visits, (QList<int>{0, 1}));
        QCOMPARE(page->url(), results);
        QVERIFY(!back->isEnabled());
    }
    // The panel docks to the left, the right or the bottom: by dragging its header, with Move
    // (which goes round the edges that fit) or opposite the selection by default; the choice
    // stays for the session. Collapsed, it is a small tab at its edge and the screen under it
    // can be selected; drawing under the open panel collapses it until the new result shows.
    void search_panel_docks_to_an_edge_and_collapses() {
        using SearchPanel::Dock;
        const auto restore = qScopeGuard([] { SearchPanel::dock = Dock::Auto; });
        SearchPanel::dock = Dock::Auto;
        const QSize wide(1600, 1000), narrow(600, 1000);
        QVERIFY(SearchPanel::fits(wide, Dock::Left) && SearchPanel::fits(wide, Dock::Right));
        QVERIFY(!SearchPanel::fits(narrow, Dock::Left) && SearchPanel::fits(narrow, Dock::Bottom));
        QCOMPARE(SearchPanel::placement(wide, {}, {}, Dock::Left).rect.left(), 12);
        QVERIFY(SearchPanel::placement(wide, {}, {}, Dock::Left).side);
        QCOMPARE(SearchPanel::placement(wide, {}, {}, Dock::Right).rect.right(), 1587);
        QVERIFY(!SearchPanel::placement(wide, {}, {}, Dock::Bottom).side);
        QVERIFY(!SearchPanel::placement(narrow, {}, {}, Dock::Left).side);
        QCOMPARE(SearchPanel::nextDock(wide, Dock::Right), Dock::Left);
        QCOMPARE(SearchPanel::nextDock(wide, Dock::Left), Dock::Bottom);
        QCOMPARE(SearchPanel::nextDock(wide, Dock::Bottom), Dock::Right);
        QCOMPARE(SearchPanel::nextDock(narrow, Dock::Bottom), Dock::Bottom);
        QCOMPARE(SearchPanel::dropDock(wide, {100, 500}), Dock::Left);
        QCOMPARE(SearchPanel::dropDock(wide, {1500, 500}), Dock::Right);
        QCOMPARE(SearchPanel::dropDock(wide, {800, 900}), Dock::Bottom);
        QCOMPARE(SearchPanel::dropDock(wide, {100, 900}), Dock::Left);
        QCOMPARE(SearchPanel::dropDock(narrow, {50, 100}), Dock::Bottom);
        QCOMPARE(SearchPanel::tabRect(wide, Dock::Left), QRect(12, 426, 56, 148));
        QCOMPARE(SearchPanel::tabRect(wide, Dock::Right), QRect(1532, 426, 56, 148));
        QCOMPARE(SearchPanel::tabRect(wide, Dock::Bottom), QRect(726, 932, 148, 56));

        FakeSearchViews views;
        VisualSearchHost host({{"engine", "bing"}});
        auto *overlay = openVisualSearch(wide);
        overlay->resize(wide);
        auto *panel = panelOf(overlay);
        const auto body = [panel] { return panel->geometry().adjusted(14, 14, -14, -14); };
        // Opposite the selection by default.
        drag(overlay, {{100, 100}, {300, 300}});
        visualAction(overlay, "search")->click();
        QCOMPARE(panel->edge(), Dock::Right);
        QVERIFY(panel->freeArea().right() < body().left());
        // Move goes round the edges; the tooltip names the next one.
        auto *move = panel->findChild<QPushButton *>("searchPanelMove");
        QCOMPARE(move->toolTip(), UiText::tr("Move to the left"));
        move->click();
        QCOMPARE(panel->edge(), Dock::Left);
        QCOMPARE(SearchPanel::dock, Dock::Left);
        QCOMPARE(body().left(), 12);
        QVERIFY(panel->freeArea().left() > body().right());
        QCOMPARE(move->toolTip(), UiText::tr("Move to the bottom"));
        move->click();
        QCOMPARE(panel->edge(), Dock::Bottom);
        QVERIFY(panel->freeArea().bottom() < body().top());
        // The header drags the panel; an outline shows where it will snap.
        auto *header = panel->findChild<QWidget *>("searchPanelHeader");
        auto *hint = overlay->findChild<QWidget *>("searchPanelDropHint");
        const auto mouse = [header, overlay](QEvent::Type type, QPoint at,
                                             Qt::MouseButtons buttons) {
            const QPointF local = header->mapFrom(overlay, at);
            QMouseEvent event(type, local, header->mapToGlobal(local),
                              type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons,
                              Qt::NoModifier);
            QApplication::sendEvent(header, &event);
        };
        const QPoint grab = header->mapTo(overlay, QPoint(header->width() / 2, 10));
        mouse(QEvent::MouseButtonPress, grab, Qt::LeftButton);
        mouse(QEvent::MouseMove, grab + QPoint(3, 0), Qt::LeftButton);
        QVERIFY(!hint->isVisible()); // A click is not a drag.
        mouse(QEvent::MouseMove, {1500, 500}, Qt::LeftButton);
        QVERIFY(hint->isVisible());
        QCOMPARE(hint->geometry().right(), 1587);
        mouse(QEvent::MouseButtonRelease, {1500, 500}, Qt::NoButton);
        QVERIFY(!hint->isVisible());
        QCOMPARE(panel->edge(), Dock::Right);
        QCOMPARE(SearchPanel::dock, Dock::Right);
        QCOMPARE(body().right(), 1587);
        // A drag whose release went elsewhere ends at the next move.
        const QPoint again = header->mapTo(overlay, QPoint(header->width() / 2, 10));
        mouse(QEvent::MouseButtonPress, again, Qt::LeftButton);
        mouse(QEvent::MouseMove, {100, 500}, Qt::LeftButton);
        QVERIFY(hint->isVisible());
        mouse(QEvent::MouseMove, {120, 500}, Qt::NoButton);
        QVERIFY(!hint->isVisible());
        QCOMPARE(panel->edge(), Dock::Left);
        QCOMPARE(body().left(), 12);

        // Collapsed: a tab at its edge; the rest of the screen is free.
        auto *collapse = panel->findChild<QPushButton *>("searchPanelCollapse");
        collapse->click();
        QVERIFY(panel->isCollapsed());
        QCOMPARE(body(), SearchPanel::tabRect(overlay->size(), Dock::Left));
        QCOMPARE(panel->freeArea().left(),
                 SearchPanel::tabRect(overlay->size(), Dock::Left).right() + 9);
        auto *tab = panel->findChild<QAbstractButton *>("searchPanelTab");
        QVERIFY(tab->isVisible());
        QVERIFY(!panel->findChild<QWidget *>("searchPanelContent")->isVisible());
        tab->click();
        QVERIFY(!panel->isCollapsed());
        QCOMPARE(body().left(), 12);
        // An area selected under the collapsed panel is searched; the panel opens again.
        collapse->click();
        drag(overlay, {{40, 300}, {400, 600}});
        QCOMPARE(panel->count(), 2);
        QVERIFY(!panel->isCollapsed());
        QCOMPARE(panel->edge(), Dock::Left); // The edge the user chose stays.

        // By default, drawing under the panel collapses it while the stroke lasts; the new
        // result opens it again away from the new area.
        SearchPanel::dock = Dock::Auto;
        closeVisualSearch();
        overlay = openVisualSearch(wide);
        overlay->resize(wide);
        panel = panelOf(overlay);
        drag(overlay, {{100, 100}, {300, 300}});
        visualAction(overlay, "search")->click();
        QCOMPARE(panel->edge(), Dock::Right);
        QTest::mousePress(overlay, Qt::LeftButton, {}, {900, 300});
        QTest::mouseMove(overlay, {930, 400});
        QVERIFY(!panel->isCollapsed());
        QTest::mouseMove(overlay, {1400, 600});
        QVERIFY(panel->isCollapsed());
        QTest::mouseRelease(overlay, Qt::LeftButton, {}, {1400, 600});
        QCOMPARE(panel->count(), 2);
        QVERIFY(!panel->isCollapsed());
        QCOMPARE(panel->edge(), Dock::Left);
        // A stroke that selects nothing gives the room back.
        QTest::mousePress(overlay, Qt::LeftButton, {}, {300, 500});
        QTest::mouseMove(overlay, {302, 501});
        QVERIFY(panel->isCollapsed());
        QTest::mouseRelease(overlay, Qt::LeftButton, {}, {302, 501});
        QVERIFY(!panel->isCollapsed());
        QCOMPARE(panel->count(), 2);
        QCOMPARE(panel->edge(), Dock::Left);
    }
    // Open in browser offers this result or all of them when two or more can move; the
    // browser gets the focus (the overlay keeps it until then) and the results step aside,
    // to come back with the Search area shortcut or the tray.
    void search_panel_opens_one_or_all_results_in_the_browser() {
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "yandex"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        const auto results = [](int n) {
            return QString("https://yandex.com/images/search?rpt=imageview&cbir_id=o%1").arg(n);
        };
        const QList<QRect> areas{{100, 40, 200, 140}, {420, 30, 150, 120}, {20, 20, 60, 60}};
        for (int i = 0; i < areas.size(); ++i) {
            drag(overlay, {areas[i].topLeft(), areas[i].bottomRight()});
            if (i == 0)
                visualAction(overlay, "search")->click();
            const auto upload = host.sent.last();
            QVERIFY(Modes::receive({{"type", "visual_search_url"},
                                    {"id", upload["id"]},
                                    {"engine", "yandex"},
                                    {"url", results(i + 1)}}));
            views.view()->arrive(QUrl(results(i + 1)));
        }
        QCOMPARE(panel->count(), 3);
        auto *browser = panel->findChild<QPushButton *>("searchPanelBrowser");
        QCOMPARE(browser->toolTip(), UiText::tr("Open this result or all results in your browser"));
        browser->click();
        auto *menu = panel->findChild<QMenu *>("searchPanelBrowserMenu");
        QTRY_VERIFY(menu->isVisible());
        auto *all = menu->findChild<QAction *>("searchPanelOpenAll");
        QVERIFY(all && all->isEnabled());
        QCOMPARE(all->text(), UiText::tr("Open all results (%1)").arg(3));
        menu->hide();
        host.opened.clear();
        all->trigger();
        QTRY_COMPARE(host.opened.size(), 3);
        QCOMPARE(host.opened, (QList<QUrl>{QUrl(results(1)), QUrl(results(2)), QUrl(results(3))}));
        QTRY_VERIFY(!overlay->isVisible());
        QVERIFY(VisualSearch::resumable());
        VisualSearch::resume();
        QVERIFY(overlay->isVisible() && panel->isVisible());
        QCOMPARE(panel->count(), 3);

        // This one only.
        browser->click();
        QTRY_VERIFY(menu->isVisible());
        menu->hide();
        host.opened.clear();
        menu->findChild<QAction *>("searchPanelOpenThis")->trigger();
        QTRY_COMPARE(host.opened, QList<QUrl>{QUrl(results(3))});
        QTRY_VERIFY(!overlay->isVisible());
        VisualSearch::resume();

        // No browser: the links are copied, and the results stay.
        VisualSearch::openUrl = [](const QUrl &) { return false; };
        browser->click();
        QTRY_VERIFY(menu->isVisible());
        menu->hide();
        menu->findChild<QAction *>("searchPanelOpenAll")->trigger();
        QTRY_VERIFY(QApplication::clipboard()->text().contains(results(2)));
        QVERIFY(overlay->isVisible() && !VisualSearch::resumable());

        // A single result that can move opens at once, without the menu.
        closeVisualSearch();
        host.opened.clear();
        VisualSearch::openUrl = [&host](const QUrl &url) {
            host.opened.append(url);
            return true;
        };
        overlay = openVisualSearch();
        panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        const auto upload = host.sent.last();
        Modes::receive({{"type", "visual_search_url"},
                        {"id", upload["id"]},
                        {"engine", "yandex"},
                        {"url", results(9)}});
        views.view()->arrive(QUrl(results(9)));
        panel->findChild<QPushButton *>("searchPanelBrowser")->click();
        QCOMPARE(host.opened, QList<QUrl>{QUrl(results(9))});
        QVERIFY(!panel->findChild<QMenu *>("searchPanelBrowserMenu")->isVisible());
    }
    // A saved search of a Search area session reopens with the session's other searches as
    // chips, the chosen one current; the panel's own searches are saved with its session.
    void search_panel_reopens_a_whole_session() {
        QTemporaryDir directory;
        const QString picture = directory.filePath("s.png");
        QVERIFY(flagImage().save(picture));
        const QString bing = "https://www.bing.com/images/search?view=detailV2&insightsToken=R";
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "bing"}});
        auto *overlay = openVisualSearch();
        auto *panel = panelOf(overlay);
        drag(overlay, {{100, 40}, {300, 180}});
        visualAction(overlay, "search")->click();
        // Bing's own page uploads; its results link comes with the redirect to them.
        QCOMPARE(views.view()->posts.size(), 1);
        QVERIFY(views.view()->navigationRequested(QUrl(bing), true));
        views.view()->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=R"));
        const QString session = panel->session();
        QVERIFY(!session.isEmpty());
        QCOMPARE(host.sent.last()["type"].toString(), "history_search");
        QCOMPARE(host.sent.last()["session"].toString(), session);
        closeVisualSearch();

        const QJsonArray items{
            QJsonObject{{"id", "a"},
                        {"engine", "bing"},
                        {"url", bing + "1"},
                        {"image", picture},
                        {"session", "S1"}},
            QJsonObject{{"id", "b"}, {"engine", "google"}, {"image", picture}, {"session", "S1"}},
            QJsonObject{{"id", "c"},
                        {"engine", "bing"},
                        {"url", bing + "3"},
                        {"image", picture},
                        {"session", "S1"}}};
        overlay = openVisualSearch();
        panel = panelOf(overlay);
        const int sent = host.sent.size();
        auto chosen = items[2].toObject();
        chosen["session_items"] = items;
        VisualSearch::reopen(chosen);
        QCOMPARE(panel->count(), 3);
        QCOMPARE(panel->session(), QString("S1"));
        QVERIFY(panel->findChild<QAbstractButton *>("searchPanelResult3")->isChecked());
        QCOMPARE(views.view()->loads, QList<QUrl>{QUrl(bing + "3")});
        QCOMPARE(host.sent.size(), sent); // Nothing uploaded, nothing saved again.
        // The others load when chosen: Bing's from its results URL, Google's anew.
        panel->findChild<QAbstractButton *>("searchPanelResult1")->click();
        QCOMPARE(views.view()->loads, QList<QUrl>{QUrl(bing + "1")});
        panel->findChild<QAbstractButton *>("searchPanelResult2")->click();
        QCOMPARE(views.view()->loads, QList<QUrl>{QUrl("https://www.google.com/")});
        QCOMPARE(panel->engine(), "google");
    }
    // Searches are saved only while "Keep translation history" is on; a saved one reopens in
    // the panel (its results URL for Bing and Yandex, otherwise a new search), or in the
    // browser without WebEngine.
    void search_panel_saves_searches_with_history_on_and_reopens_them() {
        using SearchPanel::State;
        QTemporaryDir directory;
        const QString picture = directory.filePath("s1.png");
        QVERIFY(flagImage().save(picture));
        const QString bing = "https://www.bing.com/images/search?view=detailV2&insightsToken=S";
        {
            FakeSearchViews views;
            VisualSearchHost host({{"engine", "bing"}});
            auto current = Modes::host();
            current.config = [] {
                return QJsonObject{
                    {"modes", QJsonObject{{"visual_search", QJsonObject{{"engine", "bing"}}}}},
                    {"history", QJsonObject{{"enabled", false}}}};
            };
            QStringList captures;
            current.capture = [&captures](QString purpose) { captures << purpose; };
            Modes::setHost(current);
            auto *overlay = openVisualSearch();
            auto *panel = panelOf(overlay);
            drag(overlay, {{100, 40}, {300, 180}});
            visualAction(overlay, "search")->click();
            QVERIFY(views.view()->navigationRequested(QUrl(bing + "1"), true));
            views.view()->arrive(QUrl("https://www.bing.com/search?q=Flag&bcid=S1"));
            QCOMPARE(panel->state(), State::Showing);
            for (const auto &message : host.sent)
                QVERIFY(message["type"].toString() != "history_search");
            QVERIFY(QDir(directory.path()).entryList({"visual-search-history-*"}).isEmpty());
            // A saved Bing search loads its results; nothing is uploaded.
            const int sent = host.sent.size();
            VisualSearch::reopen({{"engine", "bing"}, {"url", bing}, {"image", picture}});
            QCOMPARE(panel->count(), 2);
            QCOMPARE(views.view()->loads, QList<QUrl>{QUrl(bing)});
            QCOMPARE(host.sent.size(), sent);
            closeVisualSearch();
            // Without an overlay the screen is captured first, then the search opens over it.
            VisualSearch::reopen({{"engine", "google"}, {"image", picture}});
            QCOMPARE(captures, QStringList{"visual_search"});
            QVERIFY(!VisualSearch::overlay());
            VisualSearch::captured(visualSearchScreen({800, 600}), nullptr);
            overlay = VisualSearch::overlay();
            panel = panelOf(overlay);
            QVERIFY(panel && panel->isVisible());
            QCOMPARE(panel->engine(), "google");
            QCOMPARE(views.view()->loads, QList<QUrl>{QUrl("https://www.google.com/")});
            closeVisualSearch();
        }
        {
            FakeSearchViews without(false);
            VisualSearchHost host({{"results_in_app", false}});
            const QString yandex = "https://yandex.com/images/search?rpt=imageview&cbir_id=2";
            VisualSearch::reopen({{"engine", "yandex"}, {"url", yandex}, {"image", picture}});
            QCOMPARE(host.opened, QList<QUrl>{QUrl(yandex)});
            QVERIFY(!VisualSearch::overlay());
            QApplication::clipboard()->clear();
            VisualSearch::reopen({{"engine", "tineye"}, {"image", picture}});
            QCOMPARE(host.opened.last(), QUrl("https://tineye.com/"));
            QCOMPARE(QApplication::clipboard()->image().size(), QSize(300, 200));
            // A results link that is not the engine's own is never opened.
            VisualSearch::reopen(
                {{"engine", "bing"}, {"url", "https://evil.example/"}, {"image", picture}});
            QCOMPARE(host.opened.last(), QUrl("https://www.bing.com/images"));
        }
        // Without WebEngine, default results_in_app still reopens in the panel rather than
        // launching the external browser directly.
        {
            FakeSearchViews without(false);
            VisualSearchHost host;
            QStringList captures;
            auto current = Modes::host();
            current.capture = [&captures](QString purpose) { captures << purpose; };
            Modes::setHost(current);
            const QString yandex = "https://yandex.com/images/search?rpt=imageview&cbir_id=3";
            VisualSearch::reopen({{"engine", "yandex"}, {"url", yandex}, {"image", picture}});
            QVERIFY(host.opened.isEmpty());
            QCOMPARE(captures, QStringList{"visual_search"});
            VisualSearch::captured(visualSearchScreen({800, 600}), nullptr);
            auto *overlay = VisualSearch::overlay();
            auto *panel = panelOf(overlay);
            QVERIFY(panel && panel->isVisible());
            QCOMPARE(panel->state(), State::NoView);
            closeVisualSearch();
        }
    }
    void search_panel_setting_shows_only_with_webengine() {
        for (const bool built : {true, false}) {
            FakeSearchViews views(built);
            QWidget page;
            auto *form = new QFormLayout(&page);
            QList<std::function<void(QJsonObject &)>> collectors;
            Modes::SettingsPage rows;
            rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
            rows.addField = [form](const QString &title, QWidget *field) {
                form->addRow(title, field);
            };
            rows.setRowVisible = [form](QWidget *field, bool visible) {
                form->setRowVisible(field, visible);
            };
            rows.heading = [](const QString &text) { return new QLabel(text); };
            rows.help = [](const QString &text) { return new QLabel(text); };
            rows.collectors = &collectors;
            const QJsonObject options{{"engine", "tineye"}, {"results_in_app", false}};
            Modes::addSettings(rows,
                               QJsonObject{{"modes", QJsonObject{{"visual_search", options}}}});
            auto *inApp = page.findChild<QCheckBox *>("visualSearchInApp");
            auto *clear = page.findChild<QPushButton *>("visualSearchClearData");
            auto *privacy = page.findChild<QLabel *>("visualSearchPrivacy");
            QJsonObject candidate{
                {"modes", QJsonObject{{"visual_search", QJsonObject{{"results_in_app", false}}}}}};
            QVERIFY(inApp);
            QCOMPARE(bool(clear), built);
            QCOMPARE(inApp->text(), UiText::tr("Show results in Ranslator"));
            QVERIFY(!inApp->isChecked());
            QVERIFY(privacy->text().contains("Ctrl+V"));
            inApp->setChecked(true);
            QVERIFY(privacy->text().contains("shows the results in a panel beside it"));
            QVERIFY(privacy->text().contains("TinEye"));
            for (const auto &collect : collectors)
                collect(candidate);
            QCOMPARE(candidate["modes"].toObject()["visual_search"].toObject()["results_in_app"],
                     QJsonValue(true));
            if (built) {
                clear->click();
                QCOMPARE(views.cleared, 1);
                QCOMPARE(clear->text(), UiText::tr("Search data cleared"));
                QVERIFY(!clear->isEnabled());
            }
        }
        // Unset in the saved settings: on.
        FakeSearchViews views;
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [](QWidget *, bool) {};
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        Modes::addSettings(rows, QJsonObject{});
        QVERIFY(page.findChild<QCheckBox *>("visualSearchInApp")->isChecked());
    }
    void visual_search_overlay_renders_for_review() {
        // Writes build/visual-search-*.png for visual review in both themes.
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            Design::configure(config);
            VisualSearchHost host({{"results_in_app", false}});
            VisualSearch::captured(visualSearchScreen({2880, 1800}), nullptr);
            auto *overlay = VisualSearch::overlay();
            overlay->setProperty("designPreview", true);
            overlay->resize(1440, 900);
            const QString theme = dark ? "dark" : "light";
            const auto renders = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
            const QString prefix =
                (renders.isEmpty() ? QString(RANSLATOR_SOURCE_DIR) + "/build" : renders) +
                "/visual-search-";
            overlay->grab().save(prefix + "idle-" + theme + ".png");
            QList<QPoint> lasso;
            for (int step = 0; step <= 30; ++step) {
                const double angle = step * 2 * M_PI / 36 - M_PI / 2;
                lasso << QPoint(520 + 180 * std::cos(angle), 380 + 175 * std::sin(angle));
            }
            QTest::mousePress(overlay, Qt::LeftButton, {}, lasso.first());
            for (const auto &point : lasso.mid(1))
                QTest::mouseMove(overlay, point);
            overlay->grab().save(prefix + "lasso-" + theme + ".png");
            QTest::mouseRelease(overlay, Qt::LeftButton, {}, lasso.last());
            const auto selected = overlay->grab().toImage();
            selected.save(prefix + "selected-" + theme + ".png");
            // The selection keeps the original pixels; outside is dimmed.
            const auto dpr = selected.devicePixelRatio();
            QVERIFY(selected.pixelColor(QPoint(520, 380) * dpr).red() > 180);
            QVERIFY(selected.pixelColor(QPoint(1300, 820) * dpr).lightness() < 200);
            auto *bar = overlay->findChild<QWidget *>("visualSearchBar");
            const QRect place = bar->geometry();
            QCOMPARE(bar->height(), 44);
            visualAction(overlay, "search")->click();
            overlay->grab().save(prefix + "busy-" + theme + ".png");
            Modes::receive({{"type", "visual_search_error"},
                            {"id", host.sent.last()["id"]},
                            {"engine", "google"},
                            {"text", "Could not reach Google Lens. Check the network "
                                     "connection and retry."},
                            {"fallback_url", "https://www.google.com/?olud"}});
            QCOMPARE(bar->geometry(), place);
            overlay->grab().save(prefix + "error-" + theme + ".png");
        }
        Design::configure(defaults());
    }

    void screen_translate_overlay_paints_translations_over_blocks() {
        const auto config = defaults();
        Window window(config, true);
        // A synthetic screen: a light page in English, a dark card in German and a note in
        // Russian. Line rectangles are the tight glyph bounds, like OCR word boxes.
        QImage screen(1440, 900, QImage::Format_RGB32);
        screen.fill(QColor("#f3f1ec"));
        struct Drawn {
            QString text;
            QList<QRectF> lines;
            double size = 0, baseline = 0, pitch = 0;
        };
        QList<Drawn> drawn;
        QPainter painter(&screen);
        painter.setRenderHint(QPainter::TextAntialiasing);
        auto paragraph = [&](QStringList lines, QPointF origin, int pixels, QColor ink,
                             bool bold = false) {
            QFont font = Design::textFont(QFont(), "en");
            font.setPixelSize(pixels);
            font.setBold(bold);
            painter.setFont(font);
            painter.setPen(ink);
            const QFontMetricsF metrics(font);
            Drawn block{lines.join(' '),
                        {},
                        double(pixels),
                        origin.y() + metrics.ascent(),
                        lines.size() > 1 ? metrics.height() * 1.25 : 0};
            double y = origin.y() + metrics.ascent();
            for (const auto &line : lines) {
                painter.drawText(QPointF(origin.x(), y), line);
                block.lines.append(metrics.tightBoundingRect(line).translated(origin.x(), y));
                y += metrics.height() * 1.25;
            }
            drawn.append(block);
        };
        painter.fillRect(QRect(0, 0, 1440, 64), QColor("#2f6fdb"));
        paragraph({"Daily briefing"}, {40, 16}, 26, Qt::white, true);
        paragraph({"Weather and markets"}, {80, 110}, 40, QColor("#1d1d1f"), true);
        paragraph({"Markets opened higher on Monday as investors welcomed",
                   "new figures showing that inflation slowed for the third", "month in a row."},
                  {80, 180}, 20, QColor("#333333"));
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#1f2a3c"));
        painter.drawRoundedRect(QRectF(800, 110, 560, 230), 18, 18);
        paragraph(
            {"Wettervorhersage:", "Morgen wird es sonnig und warm,", "am Abend ziehen Wolken auf."},
            {840, 140}, 24, QColor("#e9eef7"));
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#fff1a8"));
        painter.drawRect(QRectF(80, 420, 520, 180));
        paragraph({"Не забудьте купить хлеб и молоко", "после работы."}, {110, 450}, 24,
                  QColor("#5b3a12"));
        paragraph({"Settings", "Privacy", "Help"}, {800, 420}, 18, QColor("#2f6fdb"));
        painter.end();
        messages.clear();
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        Background::settle();
        QWidget *overlay = nullptr;
        for (auto *widget : QApplication::topLevelWidgets())
            if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                overlay = widget;
        QVERIFY(overlay);
        auto guard = qScopeGuard([overlay] { overlay->close(); });
        overlay->setWindowState(Qt::WindowNoState);
        overlay->resize(screen.size());
        const auto request = messages.last();
        QCOMPARE(request["type"].toString(), "screen_translate_request");
        QCOMPARE(request["target"].toString(), "auto");
        const auto session = request["session"].toString();
        const auto path = request["path"].toString();
        QImage saved(path);
        QVERIFY(!saved.isNull());
        const double ocrScale = double(saved.width()) / screen.width();
        // Light text on the blue header and the dark card gets its own OCR image: inverted to
        // dark on white there, blank over the light page.
        const auto darkPath = request["dark_path"].toString();
        const QImage dark = QImage(darkPath).convertToFormat(QImage::Format_Grayscale8);
        QCOMPARE(dark.size(), saved.size());
        auto darkest = [&dark, ocrScale](QRectF area) {
            int value = 255;
            const QRect pixels = QRectF(area.topLeft() * ocrScale, area.size() * ocrScale)
                                     .toAlignedRect()
                                     .intersected(dark.rect());
            for (int y = pixels.top(); y <= pixels.bottom(); ++y)
                for (int x = pixels.left(); x <= pixels.right(); ++x)
                    value = std::min(value, qGray(dark.pixel(x, y)));
            return value;
        };
        QVERIFY(darkest(drawn[0].lines[0]) < 80);
        QVERIFY(darkest(drawn[3].lines[1]) < 80);
        QCOMPARE(darkest(drawn[2].lines[0]), 255);
        QJsonArray blocks;
        for (int id = 0; id < drawn.size(); ++id) {
            QRectF bounds;
            QJsonArray lines;
            for (const auto &line : drawn[id].lines) {
                bounds |= line;
                lines.append(QJsonArray{line.x() * ocrScale, line.y() * ocrScale,
                                        line.width() * ocrScale, line.height() * ocrScale});
            }
            blocks.append(QJsonObject{
                {"id", id},
                {"rect", QJsonArray{bounds.x() * ocrScale, bounds.y() * ocrScale,
                                    bounds.width() * ocrScale, bounds.height() * ocrScale}},
                {"lines", lines},
                {"size", drawn[id].size * ocrScale},
                {"baseline", drawn[id].baseline * ocrScale},
                {"pitch", drawn[id].pitch * ocrScale},
                {"text", drawn[id].text},
                {"source", id == 3   ? "de"
                           : id == 4 ? "ru"
                                     : "en"},
                {"align", "left"},
                {"translate", true}});
        }
        auto deliver = [](QJsonObject message) { QVERIFY(Modes::receive(message)); };
        deliver({{"type", "screen_translate_blocks"},
                 {"session", session},
                 {"target", "es"},
                 {"blocks", blocks}});
        // Results of an older request are ignored.
        deliver({{"type", "screen_translate_block"},
                 {"session", "stale"},
                 {"id", 0},
                 {"text", "STALE"}});
        const QStringList translations{
            "Resumen diario",
            "Tiempo y mercados",
            "Los mercados abrieron al alza el lunes porque los inversores celebraron nuevas "
            "cifras que muestran que la inflación se desaceleró por tercer mes consecutivo.",
            "Previsión del tiempo: mañana estará soleado y cálido; por la noche llegarán nubes.",
            "No olvides comprar pan y leche después del trabajo.",
            "Ajustes\nPrivacidad\nAyuda"};
        auto probe = qEnvironmentVariable("RANSLATOR_SCREEN_TRANSLATE_PROBE");
        if (probe.isEmpty())
            probe = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        if (!probe.isEmpty()) {
            screen.save(probe + "/screen-translate-input.png");
            overlay->grab().save(probe + "/screen-translate-pending.png");
        }
        for (int id = 0; id < translations.size(); ++id)
            deliver({{"type", "screen_translate_block"},
                     {"session", session},
                     {"id", id},
                     {"text", translations[id]},
                     {"source", id == 3   ? "de"
                                : id == 4 ? "ru"
                                          : "en"},
                     {"target", "es"}});
        deliver({{"type", "screen_translate_done"}, {"session", session}, {"translated", 6}});
        const QImage painted = overlay->grab().toImage();
        if (!probe.isEmpty())
            painted.save(probe + "/screen-translate-translated.png");
        QVERIFY(!painted.isNull());
        // The patch over the German card keeps the card's dark background.
        const QPoint cardEdge(int(drawn[3].lines[2].right()) - 2,
                              int(drawn[3].lines[2].bottom()) + 1);
        QVERIFY(QColor(painted.pixel(cardEdge)).lightness() < 90);
        // Clicking a block copies its translation and shows the original.
        QTest::mouseClick(overlay, Qt::LeftButton, {}, drawn[4].lines[0].center().toPoint());
        QCOMPARE(QApplication::clipboard()->text(), translations[4]);
        auto *bubble = overlay->findChild<QWidget *>("screenTranslateOriginalBubble");
        QVERIFY(bubble && bubble->isVisible());
        // The bubble names the original's language; the copy is confirmed in its own toast.
        QVERIFY(bubble->findChildren<QLabel *>().first()->text() ==
                UiText::tr("ORIGINAL · %1").arg("RU"));
        auto *toast = overlay->findChild<QLabel *>("screenTranslateHint");
        QVERIFY(toast && toast->isVisible());
        QCOMPARE(toast->text(), UiText::tr("Translation copied"));
        // The summary counts the blocks; every block here was translated.
        auto *summary = overlay->findChild<QLabel *>("screenTranslateStatus");
        QCOMPARE(summary->text(), UiText::tr("%1 of %2 translated").arg(6).arg(6));
        if (!probe.isEmpty())
            overlay->grab().save(probe + "/screen-translate-bubble.png");
        // Show original restores the screenshot's own pixels.
        auto *original = overlay->findChild<QPushButton *>("screenTranslateOriginal");
        original->click();
        QVERIFY(overlay->grab().toImage() != painted);
        original->click();
        auto *copy = overlay->findChild<QPushButton *>("screenTranslateCopy");
        copy->click();
        QVERIFY(QApplication::clipboard()->text().startsWith("Resumen diario\n\nTiempo"));
        // Tab walks the blocks in reading order; Ctrl+C copies the focused one, or everything.
        overlay->activateWindow();
        overlay->setFocus();
        QTRY_VERIFY(overlay->hasFocus());
        QTest::keyClick(overlay, Qt::Key_Tab);
        QTest::keyClick(overlay, Qt::Key_Tab);
        QTest::keyClick(overlay, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->text(), translations[1]);
        QTest::keyClick(overlay, Qt::Key_Backtab, Qt::ShiftModifier);
        QTest::keyClick(overlay, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->text(), translations[0]);
        QTest::keyClick(overlay, Qt::Key_Escape);
        QVERIFY(overlay->isVisible());
        QTest::keyClick(overlay, Qt::Key_C, Qt::ControlModifier);
        QVERIFY(QApplication::clipboard()->text().startsWith("Resumen diario\n\nTiempo"));
        // Right-clicking a block offers its actions instead of closing the overlay.
        QStringList offered;
        QTimer::singleShot(0, [&offered] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            for (auto *action : menu->actions()) {
                if (!action->isSeparator())
                    offered << action->text();
                if (action->text() == "Copy original")
                    action->trigger();
            }
            menu->close();
        });
        QTest::mouseClick(overlay, Qt::RightButton, {}, drawn[4].lines[0].center().toPoint());
        QCOMPARE(offered, (QStringList{"Copy translation", "Copy original", "Open in translator"}));
        QCOMPARE(QApplication::clipboard()->text(), drawn[4].text);
        QVERIFY(overlay->isVisible());
        // The toolbar has the app's grip and stays off the text.
        auto *bar = overlay->findChild<QWidget *>("screenTranslateBar");
        QVERIFY(bar && bar->findChild<QLabel *>("screenTranslateBarGrip"));
        for (const auto &block : drawn)
            for (const auto &line : block.lines)
                QVERIFY(!bar->geometry().intersects(line.toAlignedRect()));
        // Another target asks again with a new session; closing cancels it.
        auto *target = overlay->findChild<QComboBox *>("screenTranslateTarget");
        // The automatic entry has the name it has in every other picker.
        QCOMPARE(target->itemText(0), QString("Auto · English"));
        QCOMPARE(target->itemData(0).toString(), QString("auto"));
        target->setCurrentIndex(target->findData("de"));
        emit target->activated(target->currentIndex());
        QCOMPARE(messages.last()["type"].toString(), "screen_translate_request");
        QCOMPARE(messages.last()["target"].toString(), "de");
        const auto second = messages.last()["session"].toString();
        QVERIFY(second != session);
        guard.dismiss();
        QPointer<QWidget> closing = overlay;
        QTest::keyClick(overlay, Qt::Key_Escape);
        if (closing)
            QTest::keyClick(closing, Qt::Key_Escape);
        QTRY_VERIFY(!closing);
        QVERIFY(!QFile::exists(path));
        QVERIFY(!QFile::exists(darkPath));
        QCOMPARE(messages.last()["type"].toString(), "screen_translate_cancel");
        QCOMPARE(messages.last()["session"].toString(), second);

        // Double-clicking a block hands its original to the translator and leaves.
        const Modes::Host previous = Modes::host();
        auto restore = qScopeGuard([previous] { Modes::setHost(previous); });
        Modes::Host host = previous;
        QStringList handed;
        host.translateText = [&handed](QString text) { handed << text; };
        Modes::setHost(host);
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        Background::settle();
        QPointer<QWidget> reopened;
        for (auto *widget : QApplication::topLevelWidgets())
            if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                reopened = widget;
        QVERIFY(reopened);
        reopened->setWindowState(Qt::WindowNoState);
        reopened->resize(screen.size());
        const auto third = messages.last()["session"].toString();
        deliver({{"type", "screen_translate_blocks"},
                 {"session", third},
                 {"target", "es"},
                 {"blocks", blocks}});
        deliver({{"type", "screen_translate_block"},
                 {"session", third},
                 {"id", 1},
                 {"text", translations[1]},
                 {"target", "es"}});
        QTest::mouseDClick(reopened, Qt::LeftButton, {}, drawn[1].lines[0].center().toPoint());
        QCOMPARE(handed, QStringList{drawn[1].text});
        QTRY_VERIFY(!reopened);
    }
    // The overlay bars switch between the capture modes over the same frozen screenshot, and
    // the selected area goes along: Translate screen translates it in place (Whole screen
    // extends it), Search area selects it again, Snapshot makes it a card.
    void overlay_mode_switcher_reuses_the_screenshot() {
        VisualSearchHost host;
        QStringList captures;
        QList<QPair<QSize, QRect>> snapshots;
        Modes::Host withCapture = Modes::host();
        withCapture.capture = [&captures](QString purpose) { captures << purpose; };
        withCapture.snapshot = [&snapshots](QImage image, QScreen *, QRect selection) {
            snapshots.append({image.size(), selection});
        };
        Modes::setHost(withCapture);
        const auto segment = [](QWidget *overlay, const QString &bar, const QString &id) {
            QPushButton *found = nullptr;
            for (auto *button : overlay->findChild<QWidget *>(bar)->findChildren<QPushButton *>())
                if (button->property("overlayMode") == id) {
                    QVERIFY(!button->accessibleName().isEmpty());
                    found = button;
                }
            QVERIFY(found);
            found->click();
        };
        const auto translateView = [] {
            QPointer<QWidget> found;
            for (auto *widget : QApplication::topLevelWidgets())
                if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                    found = widget;
            return found;
        };
        const auto tip = [](QWidget *overlay, const QString &bar, const QString &id) {
            for (auto *button : overlay->findChild<QWidget *>(bar)->findChildren<QPushButton *>())
                if (button->property("overlayMode") == id)
                    return button->toolTip();
            return QString();
        };
        // A 2x screenshot: the selection (100, 100)-(300, 250) is 400x300 device pixels.
        auto *search = openVisualSearch({1600, 1200});
        QCOMPARE(tip(search, "visualSearchModes", "screen_translate"),
                 Modes::title("screen_translate") + " · " +
                     UiText::tr("Translate the whole screen in place"));
        drag(search, {{100, 100}, {300, 250}});
        QVERIFY(search->findChild<QWidget *>("visualSearchModes")->isVisible());
        QCOMPARE(tip(search, "visualSearchModes", "screen_translate"),
                 Modes::title("screen_translate") + " · " +
                     UiText::tr("Translate this area in place; Whole screen extends it"));
        segment(search, "visualSearchModes", "screen_translate");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        Background::settle();
        QVERIFY(!VisualSearch::overlay());
        QVERIFY(captures.isEmpty());
        QPointer<QWidget> translated = translateView();
        QVERIFY(translated);
        translated->setWindowState(Qt::WindowNoState);
        translated->resize(800, 600);
        // Only the selected area is read (enlarged twice for OCR).
        QCOMPARE(host.sent.last()["type"].toString(), "screen_translate_request");
        QCOMPARE(QImage(host.sent.last()["path"].toString()).size(), QSize(800, 600));
        auto *whole = translated->findChild<QPushButton *>("screenTranslateWholeScreen");
        QVERIFY(whole && whole->isVisible());
        QCOMPARE(whole->toolTip(), UiText::tr("Translate the whole screen"));
        // Its blocks arrive in pixels of that area and land inside it on the screen.
        const auto first = host.sent.last();
        QJsonArray blocks{QJsonObject{{"id", 0},
                                      {"rect", QJsonArray{40, 40, 200, 40}},
                                      {"lines", QJsonArray{QJsonArray{40, 40, 200, 40}}},
                                      {"text", "Poster"},
                                      {"source", "en"},
                                      {"translate", true}}};
        Modes::receive({{"type", "screen_translate_blocks"},
                        {"session", first["session"]},
                        {"target", "ru"},
                        {"blocks", blocks}});
        // Back to Search area: the same area is selected there.
        segment(translated, "screenTranslateModes", "visual_search");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!translated);
        QCOMPARE(host.sent.last()["type"].toString(), "screen_translate_cancel");
        search = VisualSearch::overlay();
        QVERIFY(search);
        QVERIFY(search->findChild<QWidget *>("visualSearchBar")->isVisible());
        QVERIFY(captures.isEmpty());
        // Snapshot opens over the same screenshot with the area as its first card.
        segment(search, "visualSearchModes", "snapshot");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
        QVERIFY(captures.isEmpty());
        QCOMPARE(snapshots.size(), 1);
        QCOMPARE(snapshots.first().first, QSize(1600, 1200));
        QCOMPARE(snapshots.first().second, QRect(200, 200, 400, 300));
        // Without a selection Snapshot still reuses the screenshot.
        search = openVisualSearch({800, 600});
        segment(search, "visualSearchModes", "snapshot");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(snapshots.size(), 2);
        QCOMPARE(snapshots.last().second, QRect());

        // Whole screen leaves the area and reads everything on the frozen screen.
        Modes::captured("screen_translate", visualSearchScreen({800, 600}),
                        QGuiApplication::primaryScreen(), QRect(100, 100, 200, 150));
        Background::settle();
        translated = translateView();
        QVERIFY(translated);
        const auto areaRequest = host.sent.last();
        QCOMPARE(QImage(areaRequest["path"].toString()).size(), QSize(400, 300));
        translated->findChild<QPushButton *>("screenTranslateWholeScreen")->click();
        Background::settle();
        const auto wholeRequest = host.sent.last();
        QCOMPARE(wholeRequest["type"].toString(), "screen_translate_request");
        QVERIFY(wholeRequest["session"] != areaRequest["session"]);
        QCOMPARE(QImage(wholeRequest["path"].toString()).size(), QSize(1600, 1200));
        QVERIFY(!QFile::exists(areaRequest["path"].toString()));
        QVERIFY(!translated->findChild<QPushButton *>("screenTranslateWholeScreen")->isVisible());
        // Without an area, Translate screen hands Search area no selection.
        segment(translated, "screenTranslateModes", "visual_search");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(VisualSearch::overlay());
        QVERIFY(!VisualSearch::overlay()->findChild<QWidget *>("visualSearchBar")->isVisible());
        closeVisualSearch();
    }
    // A selection made in Snapshot (chosen words) carries over to Search area and Translate
    // screen.
    void snapshot_selection_carries_over_to_other_modes() {
        VisualSearchHost host;
        QJsonArray words;
        const auto image = syntheticPage({1024, 640}, false, words);
        QRectF bounds;
        for (const auto &word : words) {
            const auto box = word.toObject();
            bounds |= QRectF(box["x"].toDouble(), box["y"].toDouble(), box["width"].toDouble(),
                             box["height"].toDouble());
        }
        const QRect expected = bounds.adjusted(-8, -8, 8, 8)
                                   .toAlignedRect()
                                   .intersected(QRect(QPoint(), image.size()));
        for (const QString mode : {"visual_search", "screen_translate"}) {
            auto *view = new SnapshotView(image, false, {});
            view->setWindowState(Qt::WindowNoState);
            view->setGeometry(QRect(QPoint(), image.size()));
            view->setWords(words);
            QTest::keySequence(view, QKeySequence::SelectAll);
            auto *segment = view->findChild<QPushButton *>(
                mode == "visual_search" ? "snapshotVisualSearch" : "snapshotScreenTranslate");
            QVERIFY(segment->toolTip().contains(Modes::captureTip(mode, true)));
            segment->click();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            if (mode == "visual_search") {
                auto *search = VisualSearch::overlay();
                QVERIFY(search);
                QVERIFY(search->findChild<QWidget *>("visualSearchBar")->isVisible());
                visualAction(search, "copy")->click();
                const auto copied = QApplication::clipboard()->image().size();
                QVERIFY2(qAbs(copied.width() - expected.width()) <= 2 &&
                             qAbs(copied.height() - expected.height()) <= 2,
                         qPrintable(QString("%1x%2").arg(copied.width()).arg(copied.height())));
            } else {
                Background::settle();
                QCOMPARE(host.sent.last()["type"].toString(), "screen_translate_request");
                const QImage read(host.sent.last()["path"].toString());
                QCOMPARE(read.size(), expected.size() * 2);
                QVERIFY(ScreenTranslate::close());
            }
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
    }
    // Snapshot opened from another mode: no new screenshot, and the area selected there
    // becomes the first card at once.
    void snapshot_from_another_mode_makes_the_selection_a_card() {
        const auto config = defaults();
        Window window(config, true);
        messages.clear();
        VisualSearch::captured(visualSearchScreen({800, 600}), QGuiApplication::primaryScreen());
        auto *search = VisualSearch::overlay();
        QVERIFY(search);
        search->resize(800, 600);
        drag(search, {{100, 100}, {300, 250}});
        for (auto *button :
             search->findChild<QWidget *>("visualSearchModes")->findChildren<QPushButton *>())
            if (button->property("overlayMode") == "snapshot")
                button->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!VisualSearch::overlay());
        SnapshotView *view = nullptr;
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *found = dynamic_cast<SnapshotView *>(widget); found && found->isVisible())
                view = found;
        QVERIFY(view);
        auto guard = qScopeGuard([view] { view->close(); });
        // The screen is written for text recognition off the interface thread.
        Background::settle();
        QStringList types;
        QJsonObject region, ocr;
        for (const auto &message : messages) {
            types << message["type"].toString();
            if (message["type"] == "snapshot_request")
                region = message;
            if (message["type"] == "ocr")
                ocr = message;
        }
        QVERIFY2(!types.contains("capture"), qPrintable(types.join(',')));
        QVERIFY(types.contains("snapshot_start") && types.contains("ocr"));
        QCOMPARE(region["rect"].toArray(), (QJsonArray{100, 100, 200, 150}));
        QVERIFY(QImage(region["path"].toString()).size() == QSize(224, 174));
        QVERIFY(view->findChild<QWidget *>("snapshotCard1"));
        // Tesseract reads the same pixels the view shows, from an uncompressed file.
        const auto path = ocr["path"].toString();
        QVERIFY(path.endsWith(".bmp"));
        QCOMPARE(QImage(path).convertToFormat(QImage::Format_RGB32),
                 visualSearchScreen({800, 600}).convertToFormat(QImage::Format_RGB32));
    }
    // A screenshot taken in memory (KWin, X11, GNOME, another mode) opens at once; the file for
    // text recognition follows, and a Snapshot closed before it is written leaves no file.
    void snapshot_writes_its_text_recognition_image_off_the_interface_thread() {
        Window window(defaults(), true);
        auto openFromSearch = [] {
            VisualSearch::captured(visualSearchScreen({800, 600}),
                                   QGuiApplication::primaryScreen());
            auto *search = VisualSearch::overlay();
            search->resize(800, 600);
            for (auto *button :
                 search->findChild<QWidget *>("visualSearchModes")->findChildren<QPushButton *>())
                if (button->property("overlayMode") == "snapshot")
                    button->click();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            SnapshotView *view = nullptr;
            for (auto *widget : QApplication::topLevelWidgets())
                if (auto *found = dynamic_cast<SnapshotView *>(widget); found && found->isVisible())
                    view = found;
            return view;
        };
        auto ocrRequests = [this] {
            QStringList paths;
            for (const auto &message : messages)
                if (message["type"] == "ocr")
                    paths << message["path"].toString();
            return paths;
        };
        messages.clear();
        auto *view = openFromSearch();
        QVERIFY(view);
        view->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        Background::settle();
        QVERIFY(ocrRequests().isEmpty());
        // Open, written, recognized: the words reach the view and the file goes away.
        messages.clear();
        view = openFromSearch();
        QVERIFY(view);
        auto guard = qScopeGuard([&view] {
            if (view)
                view->close();
        });
        Background::settle();
        const auto paths = ocrRequests();
        QCOMPARE(paths.size(), 1);
        QVERIFY(QFile::exists(paths.first()));
        // The image of the closed Snapshot was deleted once written.
        QCOMPARE(QFileInfo(paths.first()).dir().entryList({"*.bmp"}, QDir::Files).size(), 1);
        window.receive({{"type", "ocr"},
                        {"path", paths.first()},
                        {"words", QJsonArray{QJsonObject{{"x", 10},
                                                         {"y", 10},
                                                         {"width", 80},
                                                         {"height", 20},
                                                         {"line", "1"},
                                                         {"text", "Alpha"}}}}});
        QVERIFY(!QFile::exists(paths.first()));
        QCOMPARE(view->accessibleDescription(), QString("Alpha"));
    }
    // Switching between Search area and Snapshot again and again keeps the selected area to
    // the pixel, also on scaled screens.
    void search_and_snapshot_round_trips_keep_the_area() {
        const auto config = defaults();
        Window window(config, true);
        for (const qreal ratio : {1.0, 1.25, 1.5}) {
            QImage screen = visualSearchScreen(QSize(qRound(800 * ratio), qRound(600 * ratio)));
            screen.setDevicePixelRatio(ratio);
            messages.clear();
            VisualSearch::captured(screen, QGuiApplication::primaryScreen());
            auto *search = VisualSearch::overlay();
            QVERIFY(search);
            search->resize(800, 600);
            drag(search, {{101, 103}, {297, 251}});
            QList<QJsonArray> rects;
            for (int trip = 0; trip < 6; ++trip) {
                for (auto *button : search->findChild<QWidget *>("visualSearchModes")
                                        ->findChildren<QPushButton *>())
                    if (button->property("overlayMode") == "snapshot")
                        button->click();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                QVERIFY(!VisualSearch::overlay());
                SnapshotView *view = nullptr;
                for (auto *widget : QApplication::topLevelWidgets())
                    if (auto *found = dynamic_cast<SnapshotView *>(widget);
                        found && found->isVisible())
                        view = found;
                QVERIFY(view);
                QJsonObject request;
                for (const auto &message : messages)
                    if (message["type"] == "snapshot_request")
                        request = message;
                const auto rect = request["rect"].toArray();
                QCOMPARE(rect.size(), 4);
                rects << rect;
                // The card's text arrives (its words are tighter than the area): the area that
                // goes back is still the one that came.
                view->receiveRegion(
                    {{"session", request["session"]},
                     {"id", request["id"]},
                     {"phase", "source"},
                     {"text", "Synthetic"},
                     {"words", QJsonArray{QJsonObject{{"x", rect[0].toDouble() + 20},
                                                      {"y", rect[1].toDouble() + 20},
                                                      {"width", 40},
                                                      {"height", 12},
                                                      {"line", "1"},
                                                      {"text", "Synthetic"}}}}});
                messages.clear();
                view->findChild<QPushButton *>("snapshotVisualSearch")->click();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                search = VisualSearch::overlay();
                QVERIFY(search);
                QVERIFY(search->findChild<QWidget *>("visualSearchBar")->isVisible());
            }
            for (int trip = 1; trip < rects.size(); ++trip)
                QCOMPARE(rects[trip], rects.first());
            const QSize size(rects.first()[2].toInt(), rects.first()[3].toInt());
            QVERIFY2(
                qAbs(size.width() - qRound(196 * ratio)) <= 1 &&
                    qAbs(size.height() - qRound(148 * ratio)) <= 1,
                qPrintable(QString("%1x%2 at %3").arg(size.width()).arg(size.height()).arg(ratio)));
            // Search area's own crop is that area too.
            visualAction(search, "copy")->click();
            QCOMPARE(QApplication::clipboard()->image().size(), size);
            closeVisualSearch();
        }
    }
    // "Circle or drag over what you want to search" shows exactly while Search area waits for
    // an area: not with a selection, not while results are open, and a message that has faded
    // does not come back when the overlay changes size.
    void search_area_instructions_follow_the_state() {
        FakeSearchViews views;
        VisualSearchHost host({{"engine", "google"}});
        auto *overlay = openVisualSearch();
        auto *status = childOf<OverlayHint>(overlay);
        QVERIFY(status);
        const auto instructions =
            UiText::tr("Circle or drag over what you want to search · Esc to cancel");
        const auto showing = [&] {
            return status->isVisibleTo(overlay) && status->text() == instructions;
        };
        QVERIFY(showing());
        drag(overlay, {{100, 40}, {300, 180}});
        QTRY_VERIFY(!showing());
        // A click beside the selection starts a new area; too small, nothing stays selected.
        drag(overlay, {{600, 500}, {602, 501}});
        QVERIFY(showing());
        QVERIFY(!overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        drag(overlay, {{100, 40}, {300, 180}});
        QTRY_VERIFY(!showing());
        // With results open a stray click keeps the searched area, without instructions.
        visualAction(overlay, "search")->click();
        auto *panel = panelOf(overlay);
        QVERIFY(panel && panel->isVisible());
        drag(overlay, {{700, 20}, {701, 21}});
        QVERIFY(overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        QTRY_VERIFY(!showing());
        // Closing the results leaves the selection: still no instructions.
        panel->dismiss();
        QVERIFY(!showing());
        // A message that faded stays away when the overlay is resized.
        status->showMessage("Synthetic note", 30);
        QTRY_VERIFY(status->isHidden());
        overlay->resize(820, 620);
        QVERIFY(status->isHidden());
        closeVisualSearch();
        // A search reopened from History opens its results over a new screenshot: the
        // instructions go as the results come.
        QTemporaryDir directory;
        const QString picture = directory.filePath("s.png");
        QVERIFY(flagImage().save(picture));
        overlay = openVisualSearch();
        status = childOf<OverlayHint>(overlay);
        QVERIFY(showing());
        VisualSearch::reopen({{"engine", "google"}, {"image", picture}});
        QVERIFY(panelOf(overlay)->isVisible());
        QTRY_VERIFY(!showing());
        // Without a selection, closing the results asks for an area again.
        panelOf(overlay)->dismiss();
        QVERIFY(!overlay->findChild<QWidget *>("visualSearchBar")->isVisible());
        QTRY_VERIFY(showing());
        closeVisualSearch();
    }
    // Each block shows whether it was translated, skipped or failed; the bar sums them up and
    // retries only the failed blocks.
    void screen_translate_shows_block_status_and_retries_failed_blocks() {
        const auto renders = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            Design::configure(config);
            Window window(config, true);
            QImage screen(1280, 800, QImage::Format_RGB32);
            screen.fill(Qt::white);
            QPainter painter(&screen);
            QFont font = Design::textFont(QFont(), "en");
            font.setPixelSize(24);
            painter.setFont(font);
            painter.setPen(QColor("#202124"));
            const QStringList texts{"Delivery information", "Añadir al carrito", "OK",
                                    "Aggiungi al carrello"};
            QJsonArray blocks;
            for (int id = 0; id < texts.size(); ++id) {
                const QPointF origin(120, 200 + id * 90);
                painter.drawText(origin, texts[id]);
                const QRectF line =
                    QFontMetricsF(font).tightBoundingRect(texts[id]).translated(origin);
                const QJsonArray rect{line.x(), line.y(), line.width(), line.height()};
                blocks.append(QJsonObject{{"id", id},
                                          {"rect", rect},
                                          {"lines", QJsonArray{rect}},
                                          {"size", 24},
                                          {"baseline", origin.y()},
                                          {"text", texts[id]},
                                          {"source", id == 1   ? "es"
                                                     : id == 2 ? "auto"
                                                               : "en"},
                                          {"translate", id != 1}});
            }
            painter.end();
            messages.clear();
            ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
            Background::settle();
            QPointer<QWidget> overlay;
            for (auto *widget : QApplication::topLevelWidgets())
                if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                    overlay = widget;
            QVERIFY(overlay);
            auto closing = qScopeGuard([overlay] {
                if (overlay)
                    overlay->close();
            });
            overlay->setWindowState(Qt::WindowNoState);
            overlay->resize(screen.size());
            const auto request = messages.last();
            const auto session = request["session"].toString();
            const double ocrScale = double(QImage(request["path"].toString()).width()) / 1280;
            // OCR coordinates are in the scaled image's pixels.
            for (int i = 0; i < blocks.size(); ++i) {
                auto object = blocks[i].toObject();
                QJsonArray rect;
                for (auto v : object["rect"].toArray())
                    rect.append(v.toDouble() * ocrScale);
                object["rect"] = rect;
                object["lines"] = QJsonArray{rect};
                object["size"] = 24 * ocrScale;
                object["baseline"] = object["baseline"].toDouble() * ocrScale;
                blocks[i] = object;
            }
            Modes::receive({{"type", "screen_translate_blocks"},
                            {"session", session},
                            {"target", "es"},
                            {"blocks", blocks}});
            auto *summary = overlay->findChild<QLabel *>("screenTranslateStatus");
            auto *bar = overlay->findChild<QWidget *>("screenTranslateBar");
            QCOMPARE(summary->text(), UiText::tr("Translating %1 of %2…").arg(1).arg(4));
            // The bar is the Snapshot toolbar's size, at the top centre.
            QCOMPARE(bar->height(), 44);
            QVERIFY(qAbs(bar->geometry().center().x() - 640) <= 1);
            QVERIFY(bar->y() < 40);
            // The modes are named in the bar, which still fits a 1024 px screen.
            for (const auto &mode : {"snapshot", "screen_translate", "visual_search"}) {
                QPushButton *segment = nullptr;
                for (auto *button : bar->findChildren<QPushButton *>())
                    if (button->property("overlayMode") == mode)
                        segment = button;
                QVERIFY2(segment && segment->isVisible() && !segment->text().isEmpty(), mode);
            }
            overlay->resize(1024, 768);
            QTRY_VERIFY(overlay->rect().contains(bar->geometry()));
            QVERIFY(bar->width() <= 1024 - 16);
            if (const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
                !directory.isEmpty())
                overlay->grab().save(directory + "/screen-translate-1024.png");
            overlay->resize(screen.size());
            QTRY_VERIFY(qAbs(bar->geometry().center().x() - 640) <= 1);
            Modes::receive({{"type", "screen_translate_block"},
                            {"session", session},
                            {"id", 0},
                            {"text", "Información de entrega"},
                            {"source", "en"}});
            Modes::receive({{"type", "screen_translate_block"},
                            {"session", session},
                            {"id", 2},
                            {"unchanged", true}});
            Modes::receive({{"type", "screen_translate_block"},
                            {"session", session},
                            {"id", 3},
                            {"error", "The provider did not answer in time."}});
            Modes::receive({{"type", "screen_translate_done"}, {"session", session}});
            QCOMPARE(summary->text(), UiText::tr("%1 of %2 translated").arg(1).arg(4) + " · " +
                                          UiText::tr("%1 skipped").arg(2) + " · " +
                                          UiText::tr("%1 failed").arg(1));
            QVERIFY(summary->font().pixelSize() >= 12 || summary->font().pointSizeF() >= 9);
            QPushButton *retry = nullptr;
            for (auto *button : bar->findChildren<QPushButton *>()) {
                QVERIFY(!button->accessibleName().isEmpty());
                if (button->property("screenTranslateAction") == "retry")
                    retry = button;
            }
            QVERIFY(retry && retry->isVisible());
            // A skipped block explains itself to the keyboard and screen readers.
            overlay->activateWindow();
            overlay->setFocus();
            QTRY_VERIFY(overlay->hasFocus());
            QTest::keyClick(overlay, Qt::Key_Tab);
            QTest::keyClick(overlay, Qt::Key_Tab);
            QVERIFY(overlay->accessibleDescription().contains(
                UiText::tr("Skipped: already in %1").arg("ES")));
            QTest::keyClick(overlay, Qt::Key_Escape);
            if (!renders.isEmpty())
                overlay->grab().save(renders + "/screen-translate-status-" +
                                     (dark ? "dark" : "light") + ".png");
            // Retry failed sends only the failed block, into the same language.
            retry->click();
            const auto again = messages.last();
            QCOMPARE(again["type"].toString(), "screen_translate_request");
            QCOMPARE(again["only"].toArray(), QJsonArray{3});
            QCOMPARE(again["target"].toString(), "es");
            QCOMPARE(again["path"].toString(), request["path"].toString());
            QVERIFY(again["session"].toString() != session);
            QVERIFY(!retry->isVisible());
            QCOMPARE(summary->text(), UiText::tr("Translating %1 of %2…").arg(3).arg(4));
            Modes::receive({{"type", "screen_translate_block"},
                            {"session", again["session"]},
                            {"id", 3},
                            {"text", "Añadir al carrito"},
                            {"source", "it"}});
            Modes::receive({{"type", "screen_translate_done"}, {"session", again["session"]}});
            QCOMPARE(summary->text(), UiText::tr("%1 of %2 translated").arg(2).arg(4) + " · " +
                                          UiText::tr("%1 skipped").arg(2));
            QVERIFY(!retry->isVisible());
            if (!renders.isEmpty())
                overlay->grab().save(renders + "/screen-translate-retried-" +
                                     (dark ? "dark" : "light") + ".png");
        }
        Design::configure(defaults());
    }
    // Replays a session recorded by the Rust test `records_a_session_for_the_native_replay_probe`
    // (real OCR and provider) over its synthetic screen and saves the result for review.
    void screen_translate_replays_a_recorded_session() {
        const auto image = qEnvironmentVariable("RANSLATOR_SCREEN_TRANSLATE_REPLAY_IMAGE");
        const auto recorded = qEnvironmentVariable("RANSLATOR_SCREEN_TRANSLATE_REPLAY");
        const auto probe = qEnvironmentVariable("RANSLATOR_SCREEN_TRANSLATE_PROBE");
        if (image.isEmpty() || recorded.isEmpty() || probe.isEmpty())
            QSKIP("Set RANSLATOR_SCREEN_TRANSLATE_REPLAY(_IMAGE) and _PROBE to replay a session.");
        Window window(defaults(), true);
        const QImage screen(image);
        messages.clear();
        QElapsedTimer preparing;
        preparing.start();
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        qInfo("capture to overlay: %lld ms", preparing.elapsed());
        Background::settle();
        qInfo("capture to request: %lld ms", preparing.elapsed());
        QWidget *overlay = nullptr;
        for (auto *widget : QApplication::topLevelWidgets())
            if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                overlay = widget;
        QVERIFY(overlay);
        auto closing = qScopeGuard([overlay] { overlay->close(); });
        overlay->setWindowState(Qt::WindowNoState);
        overlay->resize(screen.size());
        // The OCR inputs, for recording a session with the Rust probe.
        const auto request = messages.last();
        QFile::remove(probe + "/screen-translate-ocr.png");
        QFile::remove(probe + "/screen-translate-ocr-dark.png");
        QVERIFY(QFile::copy(request["path"].toString(), probe + "/screen-translate-ocr.png"));
        if (request.contains("dark_path"))
            QVERIFY(QFile::copy(request["dark_path"].toString(),
                                probe + "/screen-translate-ocr-dark.png"));
        QFile file(recorded);
        if (!file.exists())
            QSKIP("Saved the OCR inputs; record a session over them and replay it.");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto session = QJsonDocument::fromJson(file.readAll()).array();
        const auto id = request["session"].toString();
        for (int i = 0; i < session.size(); ++i) {
            auto message = session[i].toObject();
            message["session"] = id;
            Modes::receive(message);
            if (i == 0)
                overlay->grab().save(probe + "/screen-translate-replay-pending.png");
        }
        overlay->grab().save(probe + "/screen-translate-replay.png");
    }
    // The OCR images are written off the interface thread: the overlay opens at once over the
    // frozen screen and its request follows. Images that went stale (the overlay closed, Whole
    // screen started over, the Search area translation was dropped) never send a request, and
    // their files are removed; a target chosen meanwhile is the one requested.
    void screen_translate_prepares_its_images_off_the_interface_thread() {
        VisualSearchHost host;
        const auto files = [&host] {
            return QDir(host.directory.path()).entryList({"screen-translate-*"}, QDir::Files);
        };
        const auto requests = [&host] {
            QList<QJsonObject> found;
            for (const auto &message : host.sent)
                if (message["type"].toString() == "screen_translate_request")
                    found << message;
            return found;
        };
        const auto translateView = [] {
            QPointer<QWidget> found;
            for (auto *widget : QApplication::topLevelWidgets())
                if (widget->objectName() == "screenTranslateOverlay" && widget->isVisible())
                    found = widget;
            return found;
        };
        const auto close = [](QPointer<QWidget> overlay) {
            if (overlay)
                overlay->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };
        const QImage screen = visualSearchScreen({800, 600});
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        QPointer<QWidget> overlay = translateView();
        QVERIFY(overlay);
        QCOMPARE(overlay->findChild<QLabel *>("screenTranslateStatus")->text(),
                 UiText::tr("Reading the screen…"));
        QVERIFY(requests().isEmpty());
        Background::settle();
        QCOMPARE(requests().size(), 1);
        // An uncompressed copy, enlarged twice on this 1x screen: the same pixels as before.
        const auto first = requests().last();
        QVERIFY(first["path"].toString().endsWith(".bmp"));
        const QImage expected =
            screen.scaled(screen.size() * 2, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        QCOMPARE(QImage(first["path"].toString()).convertToFormat(QImage::Format_RGB32),
                 expected.convertToFormat(QImage::Format_RGB32));
        close(overlay);
        QVERIFY(files().isEmpty());

        // Closed before its images are there: no request, and no file is left behind.
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        close(translateView());
        Background::settle();
        QCOMPARE(requests().size(), 1);
        QVERIFY(files().isEmpty());

        // A target chosen while the images are written is the one requested, once.
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        overlay = translateView();
        auto *target = overlay->findChild<QComboBox *>("screenTranslateTarget");
        target->setCurrentIndex(target->findData("de"));
        emit target->activated(target->currentIndex());
        QCOMPARE(requests().size(), 1);
        Background::settle();
        QCOMPARE(requests().size(), 2);
        QCOMPARE(requests().last()["target"].toString(), QString("de"));
        close(overlay);

        // Whole screen before the area's images are there: only the whole screen is requested.
        Modes::captured("screen_translate", screen, QGuiApplication::primaryScreen(),
                        QRect(100, 100, 200, 150));
        overlay = translateView();
        QCOMPARE(overlay->findChild<QLabel *>("screenTranslateStatus")->text(),
                 UiText::tr("Reading the selected area…"));
        overlay->findChild<QPushButton *>("screenTranslateWholeScreen")->click();
        Background::settle();
        QCOMPARE(requests().size(), 3);
        QCOMPARE(QImage(requests().last()["path"].toString()).size(), QSize(1600, 1200));
        QCOMPARE(files().size(), requests().last().contains("dark_path") ? 2 : 1);
        close(overlay);
        QVERIFY(files().isEmpty());

        // Images that cannot be written leave the overlay open with the reason.
        const QString missing = host.directory.filePath("missing/folder");
        Modes::Host unwritable = Modes::host();
        unwritable.temporaryDirectory = [missing] { return missing; };
        Modes::setHost(unwritable);
        ScreenTranslate::captured(screen, QGuiApplication::primaryScreen());
        overlay = translateView();
        Background::settle();
        QCOMPARE(requests().size(), 3);
        QVERIFY(overlay && overlay->isVisible());
        QCOMPARE(overlay->findChild<QLabel *>("screenTranslateStatus")->text(),
                 UiText::tr("Could not prepare screenshot."));
        close(overlay);
        Modes::Host writable = Modes::host();
        writable.temporaryDirectory = [&host] { return host.directory.path(); };
        Modes::setHost(writable);

        // Search area's Translate dropped before its images are there sends nothing either.
        auto *search = openVisualSearch();
        drag(search, {{100, 100}, {300, 250}});
        visualAction(search, "translate")->click();
        drag(search, {{400, 300}, {600, 450}});
        Background::settle();
        QCOMPARE(requests().size(), 3);
        QVERIFY(files().isEmpty());
        visualAction(search, "translate")->click();
        Background::settle();
        QCOMPARE(requests().size(), 4);
        closeVisualSearch();
        Background::settle();
        QVERIFY(files().isEmpty());
    }
    void screen_translate_settings_save_target_and_hover() {
        QList<std::function<void(QJsonObject &)>> collectors;
        QWidget page;
        auto *layout = new QFormLayout(&page);
        Modes::SettingsPage rows;
        rows.addWidget = [layout](QWidget *widget) { layout->addRow(widget); };
        rows.addField = [layout](const QString &title, QWidget *field) {
            layout->addRow(title, field);
        };
        rows.setRowVisible = [](QWidget *, bool) {};
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        QJsonObject config{
            {"preferred_language", "de"},
            {"modes", QJsonObject{{"screen_translate", QJsonObject{{"target", "ru"}}}}}};
        Modes::Host host;
        host.config = [&config] { return config; };
        Modes::setHost(host);
        const auto restore = qScopeGuard([] { Modes::setHost({}); });
        Modes::addSettings(rows, config);
        auto *target = page.findChild<QComboBox *>("screenTranslateTargetSetting");
        QVERIFY(target);
        QCOMPARE(target->currentData().toString(), "ru");
        // "auto" is named after the preferred language it translates into.
        QCOMPARE(target->itemText(0), QString("Auto · German"));
        target->setCurrentIndex(0);
        page.findChild<QCheckBox *>("screenTranslateHover")->setChecked(true);
        QJsonObject candidate;
        for (const auto &collect : collectors)
            collect(candidate);
        const auto mode = candidate["modes"].toObject()["screen_translate"].toObject();
        QCOMPARE(mode["target"].toString(), "auto");
        QVERIFY(mode["show_original_on_hover"].toBool());
        QVERIFY(mode["enabled"].toBool());
    }

    void wait_for_image_accepts_only_a_complete_file_that_arrives_late() {
        QTemporaryDir directory;
        const auto path = directory.filePath("late.png");
        QImage image(64, 32, QImage::Format_RGB32);
        image.fill(Qt::red);
        QTimer::singleShot(150, [&] { image.save(path); });
        int result = -1;
        Capture::waitForImage(this, path, 3000, [&](bool ready) { result = ready; });
        QTRY_COMPARE_WITH_TIMEOUT(result, 1, 3000);
        result = -1;
        Capture::waitForImage(this, directory.filePath("missing.png"), 250,
                              [&](bool ready) { result = ready; });
        QTRY_COMPARE_WITH_TIMEOUT(result, 0, 2000);
        QFile broken(directory.filePath("broken.png"));
        QVERIFY(broken.open(QIODevice::WriteOnly));
        broken.write("not an image");
        broken.close();
        result = -1;
        Capture::waitForImage(this, broken.fileName(), 300, [&](bool ready) { result = ready; });
        QTRY_COMPARE_WITH_TIMEOUT(result, 0, 2000);
        // A PNG whose header is readable but whose end is not written yet keeps waiting, even
        // when its size stays the same for a while.
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(image.save(&buffer, "PNG"));
        QFile partial(directory.filePath("partial.png"));
        QVERIFY(partial.open(QIODevice::WriteOnly));
        partial.write(png.left(png.size() - 12));
        partial.flush();
        result = -1;
        Capture::waitForImage(this, partial.fileName(), 3000, [&](bool ready) { result = ready; });
        QTest::qWait(200);
        QCOMPARE(result, -1);
        partial.write(png.right(12));
        partial.close();
        QTRY_COMPARE_WITH_TIMEOUT(result, 1, 1000);
        // A complete file is taken at the first look instead of after a polling interval.
        result = -1;
        Capture::waitForImage(this, path, 3000, [&](bool ready) { result = ready; });
        QCOMPARE(result, -1);
        QCoreApplication::processEvents();
        QCOMPARE(result, 1);
    }
    void spectacle_hand_off_failures_and_repeats_end_visibly_and_reset_the_purpose() {
#ifdef Q_OS_LINUX
        // A fake Spectacle reproduces a hand-off to a resident instance: it exits with code 0
        // before the screenshot exists. Region mode never falls back to the real portal.
        QTemporaryDir temporary;
        const auto imagePath = temporary.filePath("screen.png");
        QImage screen(640, 400, QImage::Format_RGB32);
        screen.fill(Qt::white);
        QVERIFY(screen.save(imagePath));
        const auto log = temporary.filePath("calls.log");
        QFile script(temporary.filePath("spectacle"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\necho \"$@\" >> \"$RANSLATOR_TEST_SPECTACLE_LOG\"\n"
                     "if [ \"$RANSLATOR_TEST_SPECTACLE\" = fail ]; then echo 'KWin refused the "
                     "screenshot' >&2; exit 1; fi\n"
                     "out=; while [ \"$#\" -gt 0 ]; do [ \"$1\" = --output ] && out=$2; shift; "
                     "done\n(sleep 0.2; cp -- \"$RANSLATOR_TEST_IMAGE\" \"$out\") &\nexit 0\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto oldPath = qgetenv("PATH"), oldDesktop = qgetenv("XDG_CURRENT_DESKTOP");
        qputenv("PATH", temporary.path().toUtf8() + ":" + oldPath);
        qputenv("XDG_CURRENT_DESKTOP", "KDE");
        qputenv("RANSLATOR_TEST_IMAGE", imagePath.toUtf8());
        qputenv("RANSLATOR_TEST_SPECTACLE_LOG", log.toUtf8());
        qputenv("RANSLATOR_TEST_SPECTACLE", "late");
        const auto restore = qScopeGuard([=] {
            qputenv("PATH", oldPath);
            qputenv("XDG_CURRENT_DESKTOP", oldDesktop);
            qunsetenv("RANSLATOR_TEST_IMAGE");
            qunsetenv("RANSLATOR_TEST_SPECTACLE_LOG");
            qunsetenv("RANSLATOR_TEST_SPECTACLE");
        });
        auto visibleViews = [] {
            int count = 0;
            for (auto *widget : QApplication::topLevelWidgets())
                if (auto *view = dynamic_cast<SnapshotView *>(widget); view && view->isVisible())
                    ++count;
            return count;
        };
        auto config = defaults();
        config["capture_mode"] = "region";
        config["popup_mode"] = true;
        Window window(config, true);
        messages.clear();
        window.receive({{"type", "capture"}});
        // A second press while the first capture runs must not kill it.
        window.receive({{"type", "capture"}});
        QTRY_COMPARE_WITH_TIMEOUT(visibleViews(), 1, 5000);
        QFile calls(log);
        QVERIFY(calls.open(QIODevice::ReadOnly));
        const auto invocations = QString::fromUtf8(calls.readAll()).trimmed().split('\n');
        calls.close();
        QCOMPARE(invocations.size(), 1);
        QVERIFY(invocations.first().contains("--new-instance"));
        QVERIFY(std::any_of(messages.begin(), messages.end(),
                            [](auto v) { return v["type"] == "ocr"; }));
        // A failure reaches a visible surface with Spectacle's reason, and the next opened image
        // is a Snapshot again even though an optional mode requested the failed capture.
        window.receive({{"type", "cancelled"}});
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *view = dynamic_cast<SnapshotView *>(widget))
                view->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        qputenv("RANSLATOR_TEST_SPECTACLE", "fail");
        Modes::action("screen_translate");
        auto *quickText = window.findChild<QPlainTextEdit *>("quickTranslation");
        QVERIFY(quickText);
        QTRY_VERIFY_WITH_TIMEOUT(quickText->toPlainText().contains("code 1"), 5000);
        QVERIFY(quickText->toPlainText().contains("KWin refused the screenshot"));
        QVERIFY(quickText->window()->isVisible());
        window.launch({{ "_image", imagePath }});
        QTRY_COMPARE_WITH_TIMEOUT(visibleViews(), 1, 3000);
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *view = dynamic_cast<SnapshotView *>(widget))
                view->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
#else
        QSKIP("Spectacle is a Linux capture backend.");
#endif
    }
    void single_instance_lock_and_socket_belong_to_the_graphical_session() {
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
        const QByteArrayList names{"XDG_RUNTIME_DIR", "WAYLAND_DISPLAY", "DISPLAY"};
        QList<QPair<bool, QByteArray>> saved;
        for (const auto &name : names)
            saved.append({qEnvironmentVariableIsSet(name), qgetenv(name)});
        const auto restore = qScopeGuard([&] {
            for (int i = 0; i < names.size(); ++i)
                saved[i].first ? qputenv(names[i], saved[i].second) : qunsetenv(names[i]);
        });
        QTemporaryDir runtime; // 0700, as QStandardPaths requires.
        QVERIFY(runtime.isValid());
        qputenv("XDG_RUNTIME_DIR", runtime.path().toUtf8());
        qputenv("WAYLAND_DISPLAY", "wayland-7");
        qputenv("DISPLAY", ":0");
        QCOMPARE(instancePath("socket"), runtime.filePath("ranslator-wayland-7.socket"));
        QCOMPARE(instancePath("lock"), runtime.filePath("ranslator-wayland-7.lock"));
        // Another compositor of the same user gets its own instance.
        qputenv("WAYLAND_DISPLAY", "wayland-8");
        QCOMPARE(instancePath("socket"), runtime.filePath("ranslator-wayland-8.socket"));
        // An absolute WAYLAND_DISPLAY becomes a short, plain file name.
        qputenv("WAYLAND_DISPLAY",
                "/run/user/1000/nested/compositor/wayland-socket-with-a-long-name");
        const auto hashed = QFileInfo(instancePath("socket"));
        QCOMPARE(hashed.absolutePath(), QFileInfo(runtime.path()).absoluteFilePath());
        QVERIFY(hashed.fileName().size() < 40);
        qunsetenv("WAYLAND_DISPLAY");
        QCOMPARE(instancePath("socket"), runtime.filePath("ranslator-_0.socket"));
        // Without a runtime directory the per-user temporary directory remains the fallback.
        qunsetenv("XDG_RUNTIME_DIR");
        QCOMPARE(QFileInfo(instancePath("lock")).absolutePath(),
                 QFileInfo(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
                     .absoluteFilePath());
        QVERIFY(instancePath("lock").contains(qEnvironmentVariable("USER")));
#else
        QSKIP("The session-scoped runtime directory is a Linux/BSD convention.");
#endif
    }
    void modes_reject_a_desktop_screenshot_that_does_not_match_the_monitors() {
#ifdef Q_OS_LINUX
        // A fake Spectacle saves a fixture as the "All monitors" screenshot.
        QTemporaryDir temporary;
        QFile script(temporary.filePath("spectacle"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\nout=; while [ \"$#\" -gt 0 ]; do [ \"$1\" = --output ] && "
                     "out=$2; shift; done\ncp -- \"$RANSLATOR_TEST_IMAGE\" \"$out\"\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto oldPath = qgetenv("PATH"), oldDesktop = qgetenv("XDG_CURRENT_DESKTOP");
        qputenv("PATH", temporary.path().toUtf8() + ":" + oldPath);
        qputenv("XDG_CURRENT_DESKTOP", "KDE");
        const auto restore = qScopeGuard([=] {
            qputenv("PATH", oldPath);
            qputenv("XDG_CURRENT_DESKTOP", oldDesktop);
            qunsetenv("RANSLATOR_TEST_IMAGE");
            if (auto *overlay = VisualSearch::overlay())
                overlay->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            Modes::setHost({});
        });
        auto config = defaults();
        config["capture_mode"] = "desktop";
        Window window(config, true);
        QRect desktop;
        for (auto *screen : QGuiApplication::screens())
            desktop |= screen->geometry();
        // A region-sized image instead of the whole desktop: Snapshot refuses it, and so must
        // the modes instead of squashing it onto one monitor.
        const auto wrong = temporary.filePath("wrong.png");
        QImage image(desktop.width(), desktop.height() / 3, QImage::Format_RGB32);
        image.fill(Qt::white);
        QVERIFY(image.save(wrong));
        qputenv("RANSLATOR_TEST_IMAGE", wrong.toUtf8());
        auto *status = window.findChild<QLabel *>("status");
        Modes::action("visual_search");
        QTRY_VERIFY_WITH_TIMEOUT(status->text().contains("monitor layout"), 5000);
        QVERIFY(!VisualSearch::overlay());
        // A desktop image that matches the layout opens the mode on its monitor.
        const auto right = temporary.filePath("right.png");
        image = QImage(desktop.size(), QImage::Format_RGB32);
        image.fill(Qt::white);
        QVERIFY(image.save(right));
        qputenv("RANSLATOR_TEST_IMAGE", right.toUtf8());
        Modes::action("visual_search");
        QTRY_VERIFY_WITH_TIMEOUT(VisualSearch::overlay(), 5000);
#else
        QSKIP("The fake capture uses the Linux Spectacle backend.");
#endif
    }
    void mode_temporary_directory_returns_after_tmpfiles_removes_it() {
        Window window(defaults(), true);
        const auto path = Modes::host().temporaryDirectory();
        QVERIFY(!path.isEmpty() && QFileInfo(path).isDir());
        // systemd-tmpfiles deletes an idle directory under /tmp during a long uptime.
        QVERIFY(QDir(path).removeRecursively());
        QCOMPARE(Modes::host().temporaryDirectory(), path);
        QVERIFY(QFileInfo(path).isDir());
        const auto others = QFile::ReadGroup | QFile::WriteGroup | QFile::ExeGroup |
                            QFile::ReadOther | QFile::WriteOther | QFile::ExeOther;
        QVERIFY(!(QFileInfo(path).permissions() & others));
        Modes::setHost({});
    }
    void launcher_activation_token_is_forwarded_and_brings_settings_to_the_front() {
        const auto oldToken = qgetenv("XDG_ACTIVATION_TOKEN");
        const auto restore = qScopeGuard([=] {
            if (oldToken.isEmpty())
                qunsetenv("XDG_ACTIVATION_TOKEN");
            else
                qputenv("XDG_ACTIVATION_TOKEN", oldToken);
        });
        qputenv("XDG_ACTIVATION_TOKEN", "launcher-token");
        QCOMPARE(Activation::launchContext()["_activation_token"].toString(), "launcher-token");
        qunsetenv("XDG_ACTIVATION_TOKEN");
        Window window(defaults(), true);
        window.launch({{"_settings", true}, {"_activation_token", "second-instance-token"}});
        auto *dialog = window.findChild<QDialog *>();
        QVERIFY(dialog && dialog->isVisible());
        // The forwarded token is used once, by the window the launcher asked for.
        QVERIFY(Activation::pendingToken().isEmpty());
        // An existing dialog behind other windows or minimized comes back and is activated.
        QWidget other;
        other.show();
        other.activateWindow();
        QTRY_VERIFY(other.isActiveWindow());
        dialog->showMinimized();
        window.launch({{"_settings", true}, {"_activation_token", "another-token"}});
        QCOMPARE(window.findChild<QDialog *>(), dialog);
        QVERIFY(!(dialog->windowState() & Qt::WindowMinimized));
        QTRY_VERIFY(dialog->isActiveWindow());
        QVERIFY(Activation::pendingToken().isEmpty());
        // Tokens a tray activation stores in the environment are consumed the same way.
        qputenv("XDG_ACTIVATION_TOKEN", "tray-token");
        other.activateWindow();
        QTRY_VERIFY(other.isActiveWindow());
        window.launch({{"_window", true}});
        QTRY_VERIFY(window.isActiveWindow());
        QVERIFY(qEnvironmentVariable("XDG_ACTIVATION_TOKEN").isEmpty());
        dialog->close();
    }
    void snapshot_toolbar_floats_moves_and_offers_session_actions() {
        // Earlier tests leave the Modes host bound to a translator window that no longer exists.
        Modes::setHost({});
        QImage image(1200, 800, QImage::Format_RGB32);
        image.fill(QColor("#f4f1ea"));
        QPainter painter(&image);
        QFont font("DejaVu Sans");
        font.setPixelSize(34);
        painter.setFont(font);
        painter.setPen(Qt::black);
        painter.drawText(QPoint(140, 60), "Synthetic heading near the top");
        painter.drawText(QPoint(140, 420), "Hello world");
        painter.end();
        toolbarFraction = {.5, -1};
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(30);
        auto *bar = view->findChild<QWidget *>("snapshotBar");
        QVERIFY(bar && bar->parentWidget() == view && !view->layout());
        const double scale = qMin(view->width() / 1200.0, view->height() / 800.0);
        const QPoint origin((view->width() - 1200 * scale) / 2, (view->height() - 800 * scale) / 2);
        view->setWords({QJsonObject{{"x", 140},
                                    {"y", 390},
                                    {"width", 90},
                                    {"height", 36},
                                    {"line", "1"},
                                    {"text", "Hello"}},
                        QJsonObject{{"x", 240},
                                    {"y", 390},
                                    {"width", 90},
                                    {"height", 36},
                                    {"line", "1"},
                                    {"text", "world"}}});
        // One primary action translates everything until there is a selection.
        auto *primary = named(view, "Translate all");
        QVERIFY(primary && primary->isEnabled() && !named(view, "Translate selection"));
        QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(primary->accessibleName(), "Translate selection");
        QCOMPARE(primary->text(), "Translate");
        QCOMPARE(primary->width(), named(view, "Translate selection")->width());
        named(view, "Copy text")->click();
        QCOMPARE(QApplication::clipboard()->text(), "Hello world");
        for (const auto &name : {"Select all", "Copy text", "Open in translator", "Keep open"})
            QVERIFY2(named(view, name) && named(view, name)->isVisible(), name);
        // The other modes are named in the bar itself; zoom waits in the overflow menu.
        auto *screenSegment = view->findChild<QPushButton *>("snapshotScreenTranslate");
        auto *searchSegment = view->findChild<QPushButton *>("snapshotVisualSearch");
        QVERIFY(screenSegment && screenSegment->isVisible() && bar->isAncestorOf(screenSegment));
        QVERIFY(searchSegment && searchSegment->isVisible() && bar->isAncestorOf(searchSegment));
        QCOMPARE(screenSegment->property("label").toString(), QString("Translate screen"));
        QCOMPARE(searchSegment->property("label").toString(), QString("Search area"));
        if (view->width() >= 1000)
            QCOMPARE(screenSegment->text(), QString("Translate screen"));
        QVERIFY(screenSegment->property("glyph").toString() != "search-area");
        QVERIFY(!named(view, "Zoom in")->isVisible());
        view->findChild<QPushButton *>("snapshotMore")->click();
        for (const auto &name : {"Zoom in", "Zoom out", "Fit"})
            QVERIFY2(named(view, name) && named(view, name)->isVisible(), name);
        QVERIFY(!view->findChild<QWidget *>("snapshotMoreMenu")->isAncestorOf(screenSegment));
        named(view, "Zoom in")->click();
        QCOMPARE(view->findChild<QLabel *>("zoomLevel")->text(), "140%");
        named(view, "Fit")->click();
        QCOMPARE(view->findChild<QLabel *>("zoomLevel")->text(), "100%");
        if (const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
            !directory.isEmpty())
            view->grab().save(directory + "/snapshot-toolbar.png");
        // A press on the screenshot closes the menu without selecting text.
        QTest::mouseClick(view, Qt::LeftButton, Qt::NoModifier,
                          view->rect().bottomRight() - QPoint(20, 20));
        QVERIFY(!view->findChild<QWidget *>("snapshotMoreMenu")->isVisible());
        // The grip moves the bar; the place is kept for the next snapshot in this session.
        auto *grip = view->findChild<QLabel *>("snapshotBarGrip");
        const QPoint before = bar->pos();
        QTest::mousePress(grip, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
        QTest::mouseMove(grip, QPoint(45, 305));
        QTest::mouseRelease(grip, Qt::LeftButton, Qt::NoModifier, QPoint(45, 305));
        QVERIFY(bar->pos() != before);
        QVERIFY(view->rect().contains(bar->geometry()));
        auto *next = new SnapshotView(image, false, {});
        QTest::qWait(30);
        QCOMPARE(next->findChild<QWidget *>("snapshotBar")->pos(), bar->pos());
        next->close();
        // Keep open and a session target turn selections into cards with that target.
        named(view, "Keep open")->click();
        // The target is the shared searchable picker in the bar itself, naming the language;
        // Escape closes its list before it would leave the snapshot.
        auto *target =
            qobject_cast<LanguagePicker *>(view->findChild<QComboBox *>("snapshotSessionTarget"));
        QVERIFY(target && bar->isAncestorOf(target) && target->isVisible());
        target->setCurrentIndex(target->findData("de"));
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        QCOMPARE(target->currentText(), "German");
        QVERIFY(target->toolTip().contains("German"));
        target->showPopup();
        QTRY_VERIFY(LanguagePicker::active() == target);
        QTest::keyClick(view, Qt::Key_Escape);
        QVERIFY(!LanguagePicker::active() && view->isVisible());
        QTest::mousePress(view, Qt::LeftButton, Qt::NoModifier,
                          origin + QPoint(130 * scale, 385 * scale));
        QTest::mouseMove(view, origin + QPoint(340 * scale, 430 * scale));
        QTest::mouseRelease(view, Qt::LeftButton, Qt::NoModifier,
                            origin + QPoint(340 * scale, 430 * scale));
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        QCOMPARE(sent["target"].toString(), "de");
        auto *card = view->findChild<QWidget *>("snapshotCard1");
        QVERIFY(card && card->isVisible());
        // Cards avoid the bar itself, not the whole band above its bottom edge.
        card->move(bar->pos());
        QMetaObject::invokeMethod(view, [view] { view->resize(view->size()); });
        QTest::mousePress(card->findChild<QWidget *>("cardDragHandle"), Qt::LeftButton,
                          Qt::NoModifier, QPoint(60, 10));
        QTest::mouseRelease(card->findChild<QWidget *>("cardDragHandle"), Qt::LeftButton,
                            Qt::NoModifier, QPoint(60, 10));
        QVERIFY(!card->geometry().intersects(bar->geometry()));
        view->close();
        toolbarFraction = {.5, -1};
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    void snapshot_menu_offers_only_modes_that_are_turned_on() {
        auto config = defaults();
        QJsonObject modes;
        modes["visual_search"] = QJsonObject{{"enabled", false}};
        config["modes"] = modes;
        QStringList statuses;
        Modes::Host host;
        host.config = [&] { return config; };
        host.status = [&](QString text) { statuses.append(text); };
        Modes::setHost(host);
        const auto restore = qScopeGuard([] { Modes::setHost({}); });
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        auto *screenMode = view->findChild<QPushButton *>("snapshotScreenTranslate");
        auto *searchMode = view->findChild<QPushButton *>("snapshotVisualSearch");
        view->show();
        QVERIFY(screenMode->isVisible() && !searchMode->isVisible());
        // The switcher is checked again when the overflow menu opens, after Settings change.
        modes["screen_translate"] = QJsonObject{{"enabled", false}};
        config["modes"] = modes;
        view->findChild<QPushButton *>("snapshotMore")->click();
        QVERIFY(!screenMode->isVisible() && !searchMode->isVisible());
        QVERIFY(!view->findChild<QWidget *>("snapshotModes")->isVisible());
        QVERIFY(view->findChild<QWidget *>("snapshotMoreMenu")->isVisible());
        // A mode turned off after the switcher was shown explains itself in the overlay.
        modes["screen_translate"] = QJsonObject{{"enabled", true}};
        config["modes"] = modes;
        QTest::keyClick(view, Qt::Key_Escape);
        view->findChild<QPushButton *>("snapshotMore")->click();
        modes["screen_translate"] = QJsonObject{{"enabled", false}};
        config["modes"] = modes;
        screenMode->click();
        QVERIFY(view->isVisible());
        auto *status = view->findChild<QLabel *>("snapshotStatus");
        QVERIFY(status->isVisible() && status->text().contains("turned off"));
        QVERIFY(!statuses.isEmpty() && statuses.last().contains("turned off"));
        view->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // The bar is one short pill on small and large monitors in both themes; with
    // RANSLATOR_TEST_RENDER_DIR set, each state is saved for review.
    // The capture modes are named in the main window and the Snapshot toolbar, which fits a
    // 1366 px screen. RANSLATOR_TEST_TRANSLATION (a .qm file) renders another language.
    void capture_modes_are_visible_in_any_language() {
        QTranslator translator;
        const auto catalog = qEnvironmentVariable("RANSLATOR_TEST_TRANSLATION");
        if (!catalog.isEmpty())
            QVERIFY(translator.load(catalog));
        if (!catalog.isEmpty())
            QCoreApplication::installTranslator(&translator);
        const auto restore = qScopeGuard([&translator] {
            QCoreApplication::removeTranslator(&translator);
            Modes::setHost({});
            toolbarFraction = {.5, -1};
        });
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        const QString suffix = catalog.isEmpty() ? "en" : QFileInfo(catalog).baseName();
        auto config = defaults();
        config["screen_translate"] = QJsonObject{{"sequence", "Ctrl+Alt+E"}, {"taps", 1}};
        config["visual_search"] = QJsonObject{{"sequence", "Ctrl+Alt+F"}, {"taps", 1}};
        config["popup_mode"] = false;
        {
            Window window(config, true);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            for (const int width : {564, 760}) {
                window.resize(width, 720);
                QCoreApplication::processEvents();
                auto *screen = window.findChild<QPushButton *>("actionScreenTranslate");
                QVERIFY(screen && screen->isVisible());
                // Translate screen keeps its name the longest.
                QVERIFY(!screen->text().isEmpty());
                if (!directory.isEmpty())
                    Design::preview(&window).save(
                        QString("%1/main-window-%2-%3.png").arg(directory, suffix).arg(width));
            }
        }
        // The window installed its own host; the overlays read this one.
        Modes::Host host;
        host.config = [&config] { return config; };
        Modes::setHost(host);
        for (const QSize size : {QSize(1366, 768), QSize(1024, 640)}) {
            QJsonArray words;
            const auto image = syntheticPage(size, false, words);
            toolbarFraction = {.5, -1};
            auto *view = new SnapshotView(image, false, {});
            view->setWindowState(Qt::WindowNoState);
            view->setGeometry(QRect(QPoint(), size));
            QTest::qWait(20);
            view->setWords(words);
            QCoreApplication::processEvents();
            auto *bar = view->findChild<QWidget *>("snapshotBar");
            QVERIFY(view->rect().contains(bar->geometry()));
            QVERIFY(bar->sizeHint().width() <= size.width() - 16);
            // The instructions point at Translate screen by its shortcut.
            QVERIFY2(bar->toolTip().contains("Ctrl+Alt+E"), qPrintable(bar->toolTip()));
            if (size.width() == 1366)
                QVERIFY(
                    !view->findChild<QPushButton *>("snapshotScreenTranslate")->text().isEmpty());
            if (!directory.isEmpty())
                view->grab().save(
                    QString("%1/snapshot-%2-%3.png").arg(directory, suffix).arg(size.width()));
            view->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
    }
    void snapshot_toolbar_is_one_compact_row_on_every_screen_width() {
        // As in the app, the settings name a preferred language, which the target chip shows.
        const auto settings = defaults();
        Modes::Host host;
        host.config = [&settings] { return settings; };
        Modes::setHost(host);
        const auto restore = qScopeGuard([] {
            Modes::setHost({});
            Design::configure(defaults());
            toolbarFraction = {.5, -1};
        });
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_transparency"] = false;
            config["reduce_motion"] = true;
            Design::configure(config);
            for (const int width : {800, 1280, 1920}) {
                const QSize size(width, width * 10 / 16);
                QJsonArray words;
                const auto image = syntheticPage(size, dark, words);
                toolbarFraction = {.5, -1};
                auto *view = new SnapshotView(image, false, {});
                view->setWindowState(Qt::WindowNoState);
                view->setGeometry(QRect(QPoint(), size));
                QTest::qWait(20);
                QCOMPARE(view->size(), size);
                view->setWords(words);
                QCoreApplication::processEvents();
                const QString name = QString("%1/snapshot-toolbar-%2-%3")
                                         .arg(directory, dark ? "dark" : "light")
                                         .arg(width);
                if (!directory.isEmpty())
                    view->grab().save(name + ".png");
                auto *bar = view->findChild<QWidget *>("snapshotBar");
                QVERIFY(bar && bar->isVisible());
                QVERIFY(view->rect().contains(bar->geometry()));
                QCOMPARE(view->findChild<QComboBox *>("snapshotSessionTarget")->currentText(),
                         Languages::automaticTarget(settings["preferred_language"].toString()));
                // Where the page leaves room, the bar covers none of its recognized words: at
                // 1280 the navigation reaches the top centre, so the bar waits at the bottom.
                if (width >= 1280)
                    for (const auto &value : words) {
                        const auto word = value.toObject();
                        QVERIFY2(!bar->geometry().intersects(
                                     QRect(word["x"].toInt(), word["y"].toInt(),
                                           word["width"].toInt(), word["height"].toInt())),
                                 qPrintable(word["text"].toString()));
                    }
                if (width == 1280)
                    QVERIFY(bar->y() > view->height() / 2);
                QVERIFY2(bar->height() <= 48, "The toolbar is a single short row");
                // With the modes named in it, the bar still fits a 1366 px screen with room to
                // spare.
                QVERIFY2(bar->width() <= 930, "The toolbar leaves the screen to the screenshot");
                for (auto *button : bar->findChildren<QPushButton *>())
                    if (button->isVisible())
                        QVERIFY2(qAbs(button->mapTo(bar, button->rect().center()).y() -
                                      bar->height() / 2) <= 2,
                                 qPrintable(button->accessibleName()));
                // The secondary controls wait in the overflow menu until it is opened.
                QVERIFY(!named(view, "Zoom in")->isVisible());
                auto *more = view->findChild<QPushButton *>("snapshotMore");
                QVERIFY(more);
                more->click();
                QCoreApplication::processEvents();
                for (const auto &control : {"Zoom in", "Zoom out", "Fit"})
                    QVERIFY2(named(view, control)->isVisible(), control);
                auto *menu = view->findChild<QWidget *>("snapshotMoreMenu");
                QVERIFY(menu && menu->isVisible() && view->rect().contains(menu->geometry()));
                if (!directory.isEmpty())
                    view->grab().save(name + "-more.png");
                QTest::keyClick(view, Qt::Key_Escape);
                QVERIFY(!menu->isVisible() && view->isVisible());
                // Keep open on, a selection, and the target picker's list open from the bar.
                named(view, "Keep open")->click();
                QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
                auto *target = qobject_cast<LanguagePicker *>(
                    view->findChild<QComboBox *>("snapshotSessionTarget"));
                QVERIFY(target && bar->isAncestorOf(target));
                target->showPopup();
                QCoreApplication::processEvents();
                QTRY_VERIFY(LanguagePicker::active() == target);
                auto *list = target->listView();
                QVERIFY(view->rect().contains(QRect(list->mapTo(view, QPoint()), list->size())));
                QCOMPARE(bar->height(), bar->sizeHint().height());
                if (!directory.isEmpty())
                    view->grab().save(name + "-target.png");
                QTest::keyClick(view, Qt::Key_Escape);
                QVERIFY(!LanguagePicker::active() && view->isVisible());
                view->close();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            }
        }
    }

    // The instructions capsule must not keep covering the screenshot: it fades on its own, at
    // once on the first selection, and stays available as the toolbar's tooltip.
    void snapshot_hint_fades_after_the_first_selection_and_stays_as_a_tooltip() {
        Modes::setHost({});
        toolbarFraction = {.5, -1};
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        const QJsonArray words{QJsonObject{{"x", 100},
                                           {"y", 300},
                                           {"width", 120},
                                           {"height", 30},
                                           {"line", "1"},
                                           {"text", "Hint"}}};
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(20);
        view->setWords(words);
        auto *status = view->findChild<QLabel *>("snapshotStatus");
        auto *grip = view->findChild<QLabel *>("snapshotBarGrip");
        auto *bar = view->findChild<QWidget *>("snapshotBar");
        QVERIFY(status->isVisible() && status->text().contains("Shift"));
        QVERIFY(grip->toolTip().contains(status->text()) && grip->toolTip().contains("reset"));
        QCOMPARE(bar->toolTip(), status->text());
        QTest::mousePress(view, Qt::LeftButton, Qt::NoModifier, QPoint(5, view->height() - 5));
        QVERIFY(!status->isVisible());
        QTest::mouseRelease(view, Qt::LeftButton, Qt::NoModifier, QPoint(5, view->height() - 5));
        // New instructions (cards mode) update the tooltip without showing the capsule again.
        named(view, "Keep open")->click();
        QVERIFY(!status->isVisible());
        QVERIFY(grip->toolTip().contains("Drag cards") && bar->toolTip().contains("Drag cards"));
        view->close();
        // Without a selection the capsule fades after a few seconds.
        auto *idle = new SnapshotView(image, false, {});
        QTest::qWait(20);
        idle->setWords(words);
        auto *hint = idle->findChild<QLabel *>("snapshotStatus");
        QVERIFY(hint->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!hint->isVisible(), 4500);
        idle->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // The toolbar starts at the top centre unless it would cover recognized text there; then it
    // waits at the bottom centre. A place the user dragged it to wins for the session.
    void snapshot_toolbar_avoids_covering_recognized_text() {
        Modes::setHost({});
        const auto restore = qScopeGuard([] { toolbarFraction = {.5, -1}; });
        toolbarFraction = {.5, -1};
        // As large as the output, so word boxes map one to one onto the overlay.
        const QSize size = QGuiApplication::primaryScreen()->geometry().size();
        QImage image(size, QImage::Format_RGB32);
        image.fill(Qt::white);
        const QJsonArray heading{QJsonObject{{"x", size.width() / 10},
                                             {"y", 10},
                                             {"width", size.width() * 8 / 10},
                                             {"height", 100},
                                             {"line", "1"},
                                             {"text", "Heading"}}};
        const QJsonArray middle{QJsonObject{{"x", 100},
                                            {"y", size.height() / 2 - 20},
                                            {"width", 300},
                                            {"height", 40},
                                            {"line", "1"},
                                            {"text", "Middle"}}};
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(20);
        auto *bar = view->findChild<QWidget *>("snapshotBar");
        QVERIFY(bar->y() < view->height() / 2);
        view->setWords(heading);
        QVERIFY2(bar->y() > view->height() / 2, "Text under the top position moves the bar down");
        QVERIFY(qAbs(bar->geometry().center().x() - view->width() / 2) <= 1);
        QVERIFY(view->rect().contains(bar->geometry()));
        // Double-clicking the grip returns to the default place, which still avoids the text.
        auto *grip = view->findChild<QLabel *>("snapshotBarGrip");
        QTest::mousePress(grip, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
        QTest::mouseMove(grip, QPoint(5, -205));
        QTest::mouseRelease(grip, Qt::LeftButton, Qt::NoModifier, QPoint(5, -205));
        QVERIFY(toolbarFraction.y() >= 0);
        QTest::mouseDClick(grip, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
        QVERIFY(toolbarFraction.y() < 0);
        QVERIFY(bar->y() > view->height() / 2);
        view->close();
        // Text only in the middle leaves the top free.
        auto *free = new SnapshotView(image, false, {});
        QTest::qWait(20);
        free->setWords(middle);
        QVERIFY(free->findChild<QWidget *>("snapshotBar")->y() < free->height() / 2);
        free->close();
        // A place the user chose is kept, even over text.
        toolbarFraction = {.5, 0};
        auto *chosen = new SnapshotView(image, false, {});
        QTest::qWait(20);
        chosen->setWords(heading);
        QVERIFY(chosen->findChild<QWidget *>("snapshotBar")->y() < chosen->height() / 2);
        chosen->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // The target always names a language: the automatic one is the preferred language, and a
    // card states its route once, in the same terms as its language fields.
    void snapshot_target_names_the_language_it_resolves_to() {
        auto config = defaults();
        config["preferred_language"] = "en";
        config["fallback_language"] = "ru";
        Modes::Host host;
        host.config = [&] { return config; };
        Modes::setHost(host);
        const auto restore = qScopeGuard([] {
            Modes::setHost({});
            toolbarFraction = {.5, -1};
        });
        toolbarFraction = {.5, -1};
        QImage image(800, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        auto *view = new SnapshotView(image, false, {});
        QTest::qWait(20);
        auto *target =
            qobject_cast<LanguagePicker *>(view->findChild<QComboBox *>("snapshotSessionTarget"));
        QVERIFY(target);
        QCOMPARE(target->currentText(), "Auto · English");
        QCOMPARE(languageValue(target), "auto");
        QVERIFY(target->toolTip().contains("Auto · English"));
        QCOMPARE(target->accessibleName(), "Target language for new selections");
        view->setWords({QJsonObject{{"x", 100},
                                    {"y", 300},
                                    {"width", 120},
                                    {"height", 30},
                                    {"line", "1"},
                                    {"text", "Hallo"}}});
        QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(view, Qt::Key_Return, Qt::ShiftModifier);
        QTest::keyRelease(view, Qt::Key_Shift);
        QTest::keyRelease(view, Qt::Key_Control);
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        QCOMPARE(sent["target"].toString(), "auto");
        auto *card = view->findChild<QWidget *>("snapshotCard1");
        QVERIFY(card);
        auto *cardSource = card->findChild<QComboBox *>("snapshotSourceLanguage");
        auto *cardTarget = card->findChild<QComboBox *>("snapshotTargetLanguage");
        QCOMPARE(cardTarget->currentText(), "Auto · English");
        auto result = sent;
        result["phase"] = "translation";
        result["text"] = "Hello";
        result["source"] = "de";
        result["target"] = "en";
        view->receiveRegion(result);
        QCOMPARE(card->findChild<QLabel *>("eyebrow")->text(), "DE → EN");
        QCOMPARE(cardSource->currentText(), "Auto · DE");
        QCOMPARE(cardTarget->currentText(), "Auto · English");
        // Text already in the preferred language goes to the fallback; the card says so.
        result["source"] = "en";
        result["target"] = "ru";
        view->receiveRegion(result);
        QCOMPARE(card->findChild<QLabel *>("eyebrow")->text(), "EN → RU");
        QCOMPARE(cardTarget->currentText(), "Auto · Russian");
        // A chosen session target is named in full.
        target->setCurrentIndex(target->findData("de"));
        QMetaObject::invokeMethod(target, "activated", Q_ARG(int, target->currentIndex()));
        QCOMPARE(target->currentText(), "German");
        QVERIFY(target->toolTip().contains("German"));
        view->close();
        // A target remembered from the translator is where quick selections go, so the bar
        // names it; it does not turn selections into cards as a choice made here does.
        config["last_target"] = "fr";
        auto *remembered = new SnapshotView(image, false, {});
        QTest::qWait(20);
        QCOMPARE(remembered->findChild<QComboBox *>("snapshotSessionTarget")->currentText(),
                 "French");
        remembered->setWords({QJsonObject{{"x", 100},
                                          {"y", 300},
                                          {"width", 120},
                                          {"height", 30},
                                          {"line", "1"},
                                          {"text", "Hallo"}}});
        QTest::keyClick(remembered, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(remembered, Qt::Key_Return);
        QCOMPARE(sent["type"].toString(), "ocr_selected");
        QVERIFY(!remembered->findChild<QWidget *>("snapshotCard1"));
        remembered->close();
        // A card for text already in the remembered language comes back in the automatic
        // target, and its picker says so.
        auto *kept = new SnapshotView(image, false, {});
        QTest::qWait(20);
        kept->setWords({QJsonObject{{"x", 100},
                                    {"y", 300},
                                    {"width", 120},
                                    {"height", 30},
                                    {"line", "1"},
                                    {"text", "Bonjour"}}});
        QTest::keyClick(kept, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(kept, Qt::Key_Return, Qt::ShiftModifier);
        QTest::keyRelease(kept, Qt::Key_Shift);
        QTest::keyRelease(kept, Qt::Key_Control);
        QCOMPARE(sent["type"].toString(), "snapshot_request");
        auto *keptCard = kept->findChild<QWidget *>("snapshotCard1");
        QVERIFY(keptCard);
        auto rerouted = sent;
        rerouted["phase"] = "translation";
        rerouted["text"] = "Hello";
        rerouted["source"] = "fr";
        rerouted["target"] = "en";
        kept->receiveRegion(rerouted);
        auto *keptTarget = keptCard->findChild<QComboBox *>("snapshotTargetLanguage");
        QCOMPARE(languageValue(keptTarget), "auto");
        QCOMPARE(keptTarget->currentText(), "Auto · English");
        kept->close();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    // Cards are opaque, so a stacked card never shows the controls of the card beneath, and
    // their minimum size stays compact.
    void snapshot_cards_are_opaque_and_compact() {
        struct Backdrop : QWidget {
            void paintEvent(QPaintEvent *) override { QPainter(this).fillRect(rect(), Qt::red); }
        };
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_transparency"] = false;
            Design::configure(config);
            Backdrop surface;
            surface.resize(700, 500);
            SnapshotCard card(&surface, 1, QColor("#477edb"));
            card.move(40, 40);
            surface.show();
            card.show();
            const auto image = surface.grab().toImage();
            const auto dpr = image.devicePixelRatio();
            for (const QPoint point :
                 {QPoint(5, card.height() / 2), QPoint(card.width() / 2, card.height() / 2 + 16)}) {
                const QColor color = image.pixelColor((card.pos() + point) * dpr);
                QVERIFY2(
                    qAbs(color.red() - color.green()) <= 6,
                    qPrintable(QString("Backdrop shows through the card: %1").arg(color.name())));
            }
            QVERIFY(card.minimumWidth() <= 320 && card.minimumHeight() <= 190);
            // A card is a child of the screenshot: never a layer surface or a native window.
            QVERIFY(!card.property("layerShellCandidate").toBool());
            QVERIFY(!card.testAttribute(Qt::WA_NativeWindow));
        }
        Design::configure(defaults());
    }
    // With RANSLATOR_TEST_RENDER_DIR set, renders a page with quiet word marks, the pointer
    // near a paragraph, and two overlapping cards, in both themes. RANSLATOR_TEST_QM loads a
    // compiled catalog (such as Russian) first.
    void snapshot_cards_render_for_review() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        if (directory.isEmpty())
            QSKIP("Set RANSLATOR_TEST_RENDER_DIR to render snapshot cards for review");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const QString language = qm.isEmpty() ? "" : "-" + QFileInfo(qm).completeBaseName();
        auto config = defaults();
        config["preferred_language"] = "ru";
        config["fallback_language"] = "en";
        Modes::Host host;
        host.config = [&] { return config; };
        Modes::setHost(host);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Modes::setHost({});
            Design::configure(defaults());
            toolbarFraction = {.5, -1};
        });
        for (const bool dark : {false, true}) {
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_transparency"] = false;
            config["reduce_motion"] = true;
            Design::configure(config);
            const QSize size(1280, 800);
            QJsonArray words;
            const auto image = syntheticPage(size, dark, words);
            toolbarFraction = {.5, -1};
            auto *view = new SnapshotView(image, false, {});
            view->setWindowState(Qt::WindowNoState);
            view->setGeometry(QRect(QPoint(), size));
            QTest::qWait(20);
            view->setWords(words);
            const QString theme = (dark ? "dark" : "light") + language;
            const auto wordAt = [&](const QString &text) {
                for (const auto &value : words)
                    if (value.toObject()["text"].toString() == text)
                        return QRect(value.toObject()["x"].toInt(), value.toObject()["y"].toInt(),
                                     value.toObject()["width"].toInt(),
                                     value.toObject()["height"].toInt());
                return QRect();
            };
            // Delivered directly: a synthetic move to a new place, not a remembered test cursor.
            const auto hoverAt = [view](QPoint point) {
                QMouseEvent move(QEvent::MouseMove, point, view->mapToGlobal(point), Qt::NoButton,
                                 Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(view, &move);
            };
            hoverAt(wordAt("reported").center());
            view->grab().save(QString("%1/snapshot-words-%2.png").arg(directory, theme));
            const QList<QPair<QString, QString>> spans{{"Observers", "reported"},
                                                       {"Forecasters", "tonight"}};
            QList<QJsonObject> requests;
            for (const auto &span : spans) {
                const QRect from = wordAt(span.first), to = wordAt(span.second);
                QTest::mousePress(view, Qt::LeftButton, Qt::ShiftModifier,
                                  from.topLeft() + QPoint(2, 2));
                QTest::mouseMove(view, to.bottomRight() - QPoint(2, 2));
                QTest::mouseRelease(view, Qt::LeftButton, Qt::ShiftModifier,
                                    to.bottomRight() - QPoint(2, 2));
                requests.append(sent);
            }
            const QStringList results{"Наблюдатели по всему региону сообщили",
                                      "Синоптики ожидают новых сияний сегодня"};
            for (int i = 0; i < requests.size(); ++i) {
                auto value = requests[i];
                value["phase"] = "translation";
                value["text"] = results[i];
                value["source"] = "en";
                value["target"] = "ru";
                view->receiveRegion(value);
            }
            auto *first = view->findChild<QWidget *>("snapshotCard1");
            auto *second = view->findChild<QWidget *>("snapshotCard2");
            QVERIFY(first && second);
            second->move(first->pos() + QPoint(70, 60));
            hoverAt(wordAt("midnight.").center());
            view->grab().save(QString("%1/snapshot-cards-%2.png").arg(directory, theme));
            view->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
    }

    static QJsonObject historyEntry(const QString &id, qint64 age, const QString &source,
                                    const QString &text, const QString &from, const QString &to,
                                    const QString &origin, bool pinned = false) {
        return {{"id", id},
                {"time", double(QDateTime::currentMSecsSinceEpoch() - age)},
                {"origin", origin},
                {"source_text", source},
                {"text", text},
                {"source", from},
                {"target", to},
                {"requested_source", "auto"},
                {"requested_target", to == "de" ? "de" : "auto"},
                {"provider", "google"},
                {"pinned", pinned}};
    }
    static QJsonArray historyItems() {
        return {historyEntry("e1", 40 * 1000, "Good morning, see you at the station at nine.",
                             "Доброе утро, увидимся на вокзале в девять.", "en", "ru", "selection"),
                historyEntry(
                    "e2", 25 * 60 * 1000, "The repository is configured for reproducible builds.",
                    "Репозиторий настроен для воспроизводимых сборок.", "en", "ru", "window", true),
                historyEntry("e3", 5 * 3600 * 1000, "Wie geht es dir heute?", "How are you today?",
                             "de", "en", "snapshot"),
                historyEntry("e4", 2 * 86400 * 1000, "明日の会議は十時からです。",
                             "Tomorrow's meeting starts at ten.", "ja", "en", "window"),
                historyEntry("e5", 9 * 86400 * 1000, "Merci pour votre aide précieuse.",
                             "Thank you for your valuable help.", "fr", "de", "dictation")};
    }
    static void historyReply(const QJsonArray &items, const QString &query = {},
                             bool enabled = true, bool pinned = false, int total = 5) {
        History::receive({{"type", "history_items"},
                          {"items", items},
                          {"query", query},
                          {"pinned", pinned},
                          {"total", total},
                          {"enabled", enabled}});
    }
    // Centre of a row's hover action: 0 delete, 1 star, 2 copy (right to left).
    static QPoint historyAction(QListView *list, int row, int slot) {
        const QRect rect = list->visualRect(list->model()->index(row, 0)).adjusted(0, 2, 0, -2);
        return {rect.right() - 14 - (slot + 1) * 28 - slot * 2 + 14, rect.top() + 7 + 14};
    }
    void history_relative_times_read_naturally() {
        const qint64 now = QDateTime(QDate(2026, 12, 5), QTime(15, 0)).toMSecsSinceEpoch();
        QCOMPARE(History::relativeTime(now - 20 * 1000, now), "Just now");
        QCOMPARE(History::relativeTime(now - 5 * 60 * 1000, now), "5 min ago");
        QCOMPARE(History::relativeTime(now - 3 * 3600 * 1000, now), "3 h ago");
        QCOMPARE(History::relativeTime(now - 20 * 3600 * 1000, now), "Yesterday");
        QVERIFY(!History::relativeTime(now - 3 * 86400 * 1000, now).isEmpty());
        QVERIFY(History::relativeTime(now - 400LL * 86400 * 1000, now).contains("2025"));
    }
    void history_panel_searches_stars_copies_deletes_and_reopens_without_translating() {
        auto config = defaults();
        Window window(config, true);
        window.resize(564, 720);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *button = window.findChild<QPushButton *>("historyButton");
        QVERIFY(button && button->isVisible());
        messages.clear();
        button->click();
        auto *panel = History::panel(&window);
        QVERIFY(panel && panel->isVisible());
        QCOMPARE(sent["type"].toString(), "history_list");
        QCOMPARE(sent["query"].toString(), "");
        // The panel sits below the header and inside the window.
        QVERIFY(panel->geometry().top() > button->geometry().bottom() - 12);
        QVERIFY(window.rect().contains(panel->geometry()));
        historyReply(historyItems());
        auto *list = panel->findChild<QListView *>("historyList");
        QVERIFY(list && list->isVisible());
        QCOMPARE(list->model()->rowCount(), 5);

        // Search sends the query; a late answer to an older query is ignored.
        auto *search = panel->findChild<QLineEdit *>("historySearch");
        QVERIFY(search && search->hasFocus());
        QTest::keyClicks(search, "station");
        QTRY_COMPARE(sent["query"].toString(), "station");
        historyReply({});
        QCOMPARE(list->model()->rowCount(), 5);
        historyReply({historyItems()[0]}, "station");
        QCOMPARE(list->model()->rowCount(), 1);
        historyReply({}, "station");
        QVERIFY(!list->isVisible());
        auto *emptyTitle = panel->findChild<QLabel *>("historyEmptyTitle");
        QVERIFY(emptyTitle && emptyTitle->isVisible());
        QCOMPARE(emptyTitle->text(), "No matches");
        // Escape clears the search first.
        QTest::keyClick(search, Qt::Key_Escape);
        QVERIFY(search->text().isEmpty() && panel->isVisible());
        QTRY_COMPARE(sent["query"].toString(), "");
        historyReply(historyItems());

        // Hover actions: star, copy, delete.
        QTest::mouseMove(list->viewport(), historyAction(list, 0, 1));
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, historyAction(list, 0, 1));
        QCOMPARE(sent["type"].toString(), "history_pin");
        QCOMPARE(sent["id"].toString(), "e1");
        QCOMPARE(sent["pinned"].toBool(), true);
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, historyAction(list, 1, 1));
        QCOMPARE(sent["id"].toString(), "e2");
        QCOMPARE(sent["pinned"].toBool(), false);
        QGuiApplication::clipboard()->clear();
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, historyAction(list, 2, 2));
        QCOMPARE(QGuiApplication::clipboard()->text(), "How are you today?");
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, historyAction(list, 4, 0));
        QCOMPARE(sent["type"].toString(), "history_delete");
        QCOMPARE(sent["id"].toString(), "e5");
        QCOMPARE(list->model()->rowCount(), 4);
        // A change reported by the controller refreshes the open list.
        History::receive({{"type", "history_changed"}});
        QCOMPARE(sent["type"].toString(), "history_list");

        // Choosing an entry shows it in the translator as it was, without a new request.
        historyReply(historyItems());
        messages.clear();
        const QRect third = list->visualRect(list->model()->index(2, 0));
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, third.center() + QPoint(0, 20));
        QVERIFY(!panel->isVisible());
        for (const auto &message : messages)
            QVERIFY(message["type"].toString() != "translate");
        auto *source = window.findChild<QPlainTextEdit *>("sourceText");
        auto *translation = window.findChild<QPlainTextEdit *>("translation");
        QVERIFY(source && translation);
        QCOMPARE(source->toPlainText(), "Wie geht es dir heute?");
        QCOMPARE(translation->toPlainText(), "How are you today?");
        QCOMPARE(window.findChild<QComboBox *>("language")->currentData().toString(), "auto");

        // Clear all asks first; Escape closes the panel but not the translator.
        History::toggle(&window);
        QVERIFY(panel->isVisible());
        historyReply(historyItems());
        auto *clearAll = panel->findChild<QPushButton *>("historyClearAll");
        auto *confirm = panel->findChild<QWidget *>("historyConfirm");
        QVERIFY(clearAll && confirm && !confirm->isVisible());
        messages.clear();
        clearAll->click();
        QVERIFY(confirm->isVisible());
        QVERIFY(messages.isEmpty());
        // The deleting button is red (destructive), not the accent of a primary action.
        auto *confirmClear = panel->findChild<QPushButton *>("historyConfirmClear");
        QVERIFY(confirmClear && confirmClear->isVisible());
        QCOMPARE(confirmClear->property("role").toString(), QString("destructive"));
        QVERIFY(!panel->findChild<QPushButton *>("primary"));
        // The starred filter is a labelled toggle chip.
        auto *starred = panel->findChild<QPushButton *>("historyStarredOnly");
        QVERIFY(starred && starred->isCheckable());
        QCOMPARE(starred->text(), QString("Starred"));
        named(confirm, "Confirm clearing all history")->click();
        QCOMPARE(sent["type"].toString(), "history_clear");
        QVERIFY(!confirm->isVisible());
        QCOMPARE(list->model()->rowCount(), 0);
        QTest::keyClick(search, Qt::Key_Escape);
        QVERIFY(!panel->isVisible());
        QVERIFY(window.isVisible());

        // Ctrl+H toggles the panel in the active translator window.
        window.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&window));
        QTest::keyClick(&window, Qt::Key_H, Qt::ControlModifier);
        QVERIFY(panel->isVisible());
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_H, Qt::ControlModifier);
        QVERIFY(!panel->isVisible());
    }
    // The Searches filter lists image searches with their pictures; one can be deleted or
    // reopened (here without WebEngine, so in the browser).
    void history_panel_lists_image_searches_with_their_pictures() {
        auto config = defaults();
        Window window(config, true);
        window.resize(564, 720);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        History::toggle(&window);
        auto *panel = History::panel(&window);
        QVERIFY(panel && panel->isVisible());
        auto *filter = panel->findChild<QPushButton *>("historySearchesOnly");
        QVERIFY(filter && filter->isCheckable() && filter->isVisible());
        QCOMPARE(filter->text(), QString("Searches"));
        filter->click();
        QCOMPARE(sent["type"].toString(), "history_list");
        QCOMPARE(sent["kind"].toString(), "searches");
        // A late answer for translations is not shown as searches.
        historyReply(historyItems());
        auto *list = panel->findChild<QListView *>("historyList");
        QCOMPARE(list->model()->rowCount(), 0);
        auto *emptyTitle = panel->findChild<QLabel *>("historyEmptyTitle");
        QTemporaryDir directory;
        const QString picture = directory.filePath("s1.png");
        QVERIFY(flagImage().save(picture));
        const QString bing = "https://www.bing.com/images/search?view=detailV2&insightsToken=S";
        const auto now = QDateTime::currentMSecsSinceEpoch();
        const QJsonArray searches{QJsonObject{{"id", "s1"},
                                              {"time", double(now - 60 * 1000)},
                                              {"engine", "bing"},
                                              {"url", bing},
                                              {"image", picture}},
                                  QJsonObject{{"id", "s2"},
                                              {"time", double(now - 7200 * 1000)},
                                              {"engine", "google"},
                                              {"image", picture}}};
        const auto reply = [](const QJsonArray &items) {
            History::receive({{"type", "history_items"},
                              {"kind", "searches"},
                              {"items", items},
                              {"query", ""},
                              {"pinned", false},
                              {"total", items.size()},
                              {"enabled", true}});
        };
        reply({});
        QVERIFY(emptyTitle->isVisible());
        QCOMPARE(emptyTitle->text(), QString("No image searches yet"));
        reply(searches);
        QCOMPARE(list->model()->rowCount(), 2);
        const auto row = [list](int index) {
            return list->model()->index(index, 0).data(Qt::DisplayRole).toString();
        };
        QVERIFY(row(0).contains("Bing") && row(0).contains("Opens the saved results"));
        QVERIFY(row(1).contains("Google Lens") && row(1).contains("Searches the picture again"));
        // Only Delete is offered.
        QTest::mouseMove(list->viewport(), historyAction(list, 1, 0));
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, historyAction(list, 1, 0));
        QCOMPARE(sent["type"].toString(), "history_delete");
        QCOMPARE(sent["id"].toString(), "s2");
        QCOMPARE(sent["kind"].toString(), "searches");
        QCOMPARE(list->model()->rowCount(), 1);
        // Starred and Searches are one filter at a time.
        auto *starred = panel->findChild<QPushButton *>("historyStarredOnly");
        starred->click();
        QVERIFY(!filter->isChecked());
        QVERIFY(!sent.contains("kind"));
        filter->click();
        QVERIFY(!starred->isChecked());
        reply(searches);
        // Choosing one reopens it: with results_in_app off, its results open in the browser.
        const auto savedHost = Modes::host();
        auto browserHost = savedHost;
        browserHost.config = [] {
            return QJsonObject{
                {"modes", QJsonObject{{"visual_search", QJsonObject{{"results_in_app", false}}}}}};
        };
        Modes::setHost(browserHost);
        QList<QUrl> opened;
        const auto previous = VisualSearch::openUrl;
        VisualSearch::openUrl = [&opened](const QUrl &url) {
            opened << url;
            return true;
        };
        const QRect first = list->visualRect(list->model()->index(0, 0));
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, first.center() + QPoint(-60, 10));
        VisualSearch::openUrl = previous;
        Modes::setHost(savedHost);
        QVERIFY(!panel->isVisible());
        QCOMPARE(opened, QList<QUrl>{QUrl(bing)});

        // With the results panel, a search of a Search area session reopens with the
        // session's other searches, oldest first, the chosen one current.
        FakeSearchViews views;
        const auto previousHost = Modes::host();
        const auto restoreHost = qScopeGuard([&previousHost] { Modes::setHost(previousHost); });
        auto host = previousHost;
        QStringList captures;
        host.capture = [&captures](QString purpose) { captures << purpose; };
        Modes::setHost(host);
        QJsonArray session;
        for (const auto &value : searches) {
            auto item = value.toObject();
            item["session"] = "S";
            session.append(item);
        }
        session.append(QJsonObject{{"id", "s3"},
                                   {"time", double(now - 9000 * 1000)},
                                   {"engine", "yandex"},
                                   {"image", picture}});
        History::toggle(&window);
        QVERIFY(panel->isVisible());
        if (!filter->isChecked())
            filter->click();
        reply(session);
        QCOMPARE(list->model()->rowCount(), 3);
        const QRect newest = list->visualRect(list->model()->index(0, 0));
        QTest::mouseClick(list->viewport(), Qt::LeftButton, {}, newest.center() + QPoint(-60, 10));
        QCOMPARE(captures, QStringList{"visual_search"});
        VisualSearch::captured(visualSearchScreen({800, 600}), nullptr);
        auto *results = panelOf(VisualSearch::overlay());
        QVERIFY(results && results->isVisible());
        QCOMPARE(results->count(), 2);
        QCOMPARE(results->session(), QString("S"));
        QCOMPARE(results->engine(), "bing");
        QVERIFY(results->findChild<QAbstractButton *>("searchPanelResult2")->isChecked());
        closeVisualSearch();
    }
    // The header's names are never clipped: where they do not fit, as in Russian at the
    // window's usual width, the filter chips show only their icons.
    void history_header_names_fit_in_english_and_russian() {
        for (const QString &qm : {QString(), QString(":/i18n/ranslator_ru.qm")}) {
            QTranslator catalog;
            if (!qm.isEmpty()) {
                if (!catalog.load(qm)) {
                    qWarning("No Russian catalog in this build; English only.");
                    continue;
                }
                QCoreApplication::installTranslator(&catalog);
            }
            const auto restore =
                qScopeGuard([&catalog] { QCoreApplication::removeTranslator(&catalog); });
            Window window(defaults(), true);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            History::toggle(&window);
            auto *panel = History::panel(&window);
            QVERIFY(panel && panel->isVisible());
            historyReply(historyItems());
            auto *starred = panel->findChild<QPushButton *>("historyStarredOnly");
            auto *searches = panel->findChild<QPushButton *>("historySearchesOnly");
            auto *clearAll = panel->findChild<QPushButton *>("historyClearAll");
            QVERIFY(starred && searches && clearAll);
            for (const int width : {1000, 564, 524, 420}) {
                window.resize(width, 720);
                QCoreApplication::processEvents();
                for (auto *button : {starred, searches, clearAll}) {
                    const auto name = QString("%1 %2 %3: %4 < %5")
                                          .arg(qm.isEmpty() ? "en" : "ru")
                                          .arg(width)
                                          .arg(button->objectName())
                                          .arg(button->width())
                                          .arg(button->sizeHint().width());
                    QVERIFY2(button->text().isEmpty() ||
                                 button->width() >= button->sizeHint().width(),
                             qPrintable(name));
                }
                if (width == 1000)
                    QVERIFY(!starred->text().isEmpty() && !searches->text().isEmpty());
                // At the usual width Starred keeps its name: a bare star reads as "star this".
                if (width == 524)
                    QVERIFY(!starred->text().isEmpty());
            }
            // Wide again, the chips have their names back.
            window.resize(1000, 720);
            QCoreApplication::processEvents();
            QCOMPARE(searches->text(), UiText::tr("Searches"));
            QCOMPARE(starred->text(), UiText::tr("Starred"));
        }
    }
    void history_settings_switch_and_clear_button() {
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        QList<QJsonObject> sentByPage;
        const auto previous = Modes::host();
        auto restore = qScopeGuard([previous] { Modes::setHost(previous); });
        Modes::Host host;
        host.send = [&sentByPage](QJsonObject message) { sentByPage.append(message); };
        Modes::setHost(host);
        // History has its own Settings page; settings saved before its limits existed show the
        // defaults.
        const QJsonObject saved{{"history", QJsonObject{{"enabled", true}, {"max_entries", 300}}}};
        Modes::addSettings(rows, saved);
        QVERIFY(!page.findChild<QCheckBox *>("historyEnabled"));
        History::addSettings(rows, saved);
        QCOMPARE(sentByPage.size(), 1);
        QCOMPARE(sentByPage.takeFirst()["type"].toString(), "history_usage");
        QCOMPARE(page.findChild<QComboBox *>("historyKeepDays")->currentData().toInt(), 0);
        QCOMPARE(page.findChild<QComboBox *>("historyMaxMegabytes")->currentData().toInt(), 100);
        QCOMPARE(page.findChild<QSpinBox *>("historyMaxEntries")->value(), 300);
        QVERIFY(page.findChild<QCheckBox *>("historySaveTranslations")->isChecked());
        QVERIFY(page.findChild<QCheckBox *>("historySaveSearches")->isChecked());
        // The usage line follows `history_usage`; a change asks for it again.
        History::receive({{"type", "history_usage"},
                          {"entries", 12},
                          {"starred", 2},
                          {"searches", 3},
                          {"bytes", 2'500'000},
                          {"max_bytes", 100'000'000},
                          {"directory", "/tmp/ranslator-history-test"}});
        const auto usage = page.findChild<QLabel *>("historyUsage")->text();
        QVERIFY2(usage.contains("12") &&
                     usage.contains(
                         QLocale().formattedDataSize(2'500'000, 1, QLocale::DataSizeSIFormat)) &&
                     usage.contains(
                         QLocale().formattedDataSize(100'000'000, 0, QLocale::DataSizeSIFormat)),
                 qPrintable(usage));
        History::receive({{"type", "history_changed"}});
        QCOMPARE(sentByPage.size(), 1);
        QCOMPARE(sentByPage.takeFirst()["type"].toString(), "history_usage");
        page.findChild<QComboBox *>("historyKeepDays")
            ->setCurrentIndex(page.findChild<QComboBox *>("historyKeepDays")->findData(30));
        page.findChild<QComboBox *>("historyMaxMegabytes")
            ->setCurrentIndex(page.findChild<QComboBox *>("historyMaxMegabytes")->findData(250));
        page.findChild<QSpinBox *>("historyMaxEntries")->setValue(1000);
        page.findChild<QCheckBox *>("historySaveSearches")->setChecked(false);
        // Each mode has a switch in its heading row, named after the mode, instead of an
        // "Enable %1" sentence; the object names and saved keys stay the same.
        for (const auto &id : {"screen_translate", "visual_search", "dictate"}) {
            auto *toggle = page.findChild<QCheckBox *>(QString("modeEnabled_%1").arg(id));
            QVERIFY2(toggle && toggle->isChecked(), id);
            QVERIFY(dynamic_cast<GlassSwitch *>(toggle));
            QVERIFY(toggle->text().isEmpty());
            QCOMPARE(toggle->accessibleName(), Modes::title(id));
            QVERIFY(
                page.findChild<QWidget *>(QString("modeHeading_%1").arg(id))->isAncestorOf(toggle));
        }
        for (auto *box : page.findChildren<QCheckBox *>())
            QVERIFY2(!box->text().startsWith("Enable"), qPrintable(box->text()));
        page.findChild<QCheckBox *>("modeEnabled_visual_search")->setChecked(false);
        // Automatic dictation needs no setup: the engine-specific fields stay hidden, while
        // what was found is always shown.
        page.show();
        QVERIFY(page.findChild<QComboBox *>("dictateEngine")->isVisible());
        QVERIFY(!page.findChild<QLineEdit *>("dictateModel")->isVisible());
        QVERIFY(!page.findChild<QLineEdit *>("dictateCommand")->isVisible());
        QVERIFY(page.findChild<QPushButton *>("dictateCheck")->isVisible());
        QVERIFY(page.findChild<QLabel *>("dictateEngineStatus")->isVisible());
        auto *engine = page.findChild<QComboBox *>("dictateEngine");
        engine->setCurrentIndex(engine->findData("whisper-cpp"));
        QVERIFY(page.findChild<QLineEdit *>("dictateModel")->isVisible());
        QVERIFY(page.findChild<QPushButton *>("dictateCheck")->isVisible());
        engine->setCurrentIndex(engine->findData("auto"));
        page.hide();
        auto *keep = page.findChild<QCheckBox *>("historyEnabled");
        auto *clear = page.findChild<QPushButton *>("historyClear");
        QVERIFY(keep && clear && keep->isChecked());
        keep->setChecked(false);
        QJsonObject candidate;
        for (const auto &collect : collectors)
            collect(candidate);
        const auto history = candidate["history"].toObject();
        QCOMPARE(history["enabled"].toBool(), false);
        QCOMPARE(history["max_entries"].toInt(), 1000);
        QCOMPARE(history["keep_days"].toInt(), 30);
        QCOMPARE(history["max_megabytes"].toInt(), 250);
        QCOMPARE(history["save_translations"].toBool(), true);
        QCOMPARE(history["save_searches"].toBool(), false);
        // History off: what to keep and the limits wait until it is on again.
        QVERIFY(!page.findChild<QComboBox *>("historyKeepDays")->isEnabled());
        const auto modes = candidate["modes"].toObject();
        QCOMPARE(modes["visual_search"].toObject()["enabled"].toBool(), false);
        QCOMPARE(modes["dictate"].toObject()["enabled"].toBool(), true);
        QCOMPARE(modes["dictate"].toObject()["language"].toString(), QString("auto"));
        // Clearing takes a second, deliberate press; the armed button turns red.
        QVERIFY(clear->property("role").toString().isEmpty());
        clear->click();
        QVERIFY(sentByPage.isEmpty());
        QCOMPARE(clear->property("role").toString(), QString("destructive"));
        clear->click();
        QCOMPARE(sentByPage.size(), 1);
        QCOMPARE(sentByPage[0]["type"].toString(), "history_clear");
    }
    // The pill is a child of the window that owns the dictation, so it is placed the same way
    // on Wayland (which ignores positions of separate windows) as everywhere else.
    void dictation_pill_docks_in_the_window_that_owns_it() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const QString language = qm.isEmpty() ? "" : "-" + QFileInfo(qm).completeBaseName();
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Dictation::setRecorderCommand({});
            Design::configure(defaults());
        });
        // Cancel while listening, Close on a failure: the same button.
        const auto cancel = [] {
            Dictation::pill()->findChild<QPushButton *>("dictationCancel")->click();
            QVERIFY(!Dictation::isBusy());
        };
        // Silence: the recording never stops by itself.
        const QStringList silence{"/bin/sh", "-c",
                                  "while :; do head -c 3200 /dev/zero; sleep 0.1; done"};
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_motion"] = true;
            Design::configure(config);
            const QString theme = QString(dark ? "dark" : "light") + language;
            Window window(config, true);
            window.resize(564, 720);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            Dictation::setRecorderCommand(silence);
            Dictation::start();
            QVERIFY(Dictation::isRecording());
            auto *pill = Dictation::pill();
            QVERIFY(pill && pill->isVisible() && !pill->isWindow());
            QCOMPARE(pill->parentWidget(), &window);
            auto *surface = window.findChild<QWidget *>("sourceEditorSurface");
            const QRect card(surface->mapTo(&window, QPoint()), surface->size());
            const QRect body = pill->geometry().adjusted(20, 20, -20, -20);
            QVERIFY2(card.contains(body), "The pill sits on the source card");
            QVERIFY(body.bottom() > card.center().y());
            QVERIFY(qAbs(body.center().x() - card.center().x()) <= 2);
            if (!directory.isEmpty())
                Design::preview(&window).save(directory + "/dictation-docked-" + theme + ".png");
            cancel();

            // A failure keeps its place and offers recovery, with the raw reason as details.
            Dictation::setRecorderCommand(
                {"/bin/sh", "-c",
                 "echo 'error: pw_context_connect() failed: Host is down' >&2; exit 1"});
            Dictation::start();
            QTRY_VERIFY(pill->findChild<QPushButton *>("dictationRetry")->isVisible());
            QCOMPARE(pill->parentWidget(), &window);
            QVERIFY(card.contains(pill->geometry().adjusted(20, 20, -20, -20)));
            QVERIFY(pill->findChild<QPushButton *>("dictationRetry")->isVisible());
            QVERIFY(pill->findChild<QPushButton *>("dictationSettings")->isVisible());
            if (!directory.isEmpty())
                Design::preview(&window).save(directory + "/dictation-error-" + theme + ".png");
            cancel();

            // Started from the quick popup's microphone, the pill docks in the popup.
            QuickPopup popup(nullptr, [] {}, [](QString, QString) {}, [] {});
            popup.show();
            QVERIFY(QTest::qWaitForWindowExposed(&popup));
            Dictation::setRecorderCommand(silence);
            auto *microphone = popup.findChild<QPushButton *>("dictateButton");
            QVERIFY(microphone);
            microphone->click();
            QVERIFY(Dictation::isRecording());
            QCOMPARE(pill->parentWidget(), &popup);
            QVERIFY(popup.rect()
                        .adjusted(20, 20, -20, -20)
                        .contains(pill->geometry().adjusted(20, 20, -20, -20)));
            if (!directory.isEmpty())
                Design::preview(&popup).save(directory + "/dictation-quick-" + theme + ".png");
            cancel();
            Dictation::setRecorderCommand({"/bin/sh", "-c", "exit 1"});
            microphone->click();
            QTRY_VERIFY(pill->findChild<QPushButton *>("dictationRetry")->isVisible());
            QCOMPARE(pill->parentWidget(), &popup);
            QVERIFY(popup.rect().contains(pill->geometry()));
            if (!directory.isEmpty())
                Design::preview(&popup).save(directory + "/dictation-quick-error-" + theme +
                                             ".png");
            cancel();
            popup.hide();
            window.hide();
        }
    }
    // Dictated text in the translator is translated as a dictation (History names its origin);
    // "show the compact popup" opens the popup as a selection would, without the translator.
    void dictated_text_reaches_the_translator_or_the_compact_popup() {
        auto config = defaults();
        config["popup_mode"] = false;
        Window window(config, true);
        const auto &host = Modes::host();
        QVERIFY(host.translateDictated && host.translateInPopup && host.sourceLanguage);
        host.translateDictated("Guten Morgen");
        QVERIFY(window.isVisible());
        QCOMPARE(window.findChild<QPlainTextEdit *>("sourceText")->toPlainText(),
                 QString("Guten Morgen"));
        QCOMPARE(sent["type"].toString(), QString("translate"));
        QVERIFY(sent["request_id"].toString().startsWith("dictate-"));
        QCOMPARE(host.sourceLanguage(), QString("auto"));
        window.hide();
        QTRY_VERIFY(!window.isVisible());
        // Chosen for dictation even when selections open the full translator.
        QVERIFY(host.translateInPopup("Bonjour", "fr"));
        QCOMPARE(sent["type"].toString(), QString("translate"));
        QCOMPARE(sent["text"].toString(), QString("Bonjour"));
        QCOMPARE(sent["source"].toString(), QString("fr"));
        const auto request = sent["request_id"].toString();
        QVERIFY(request.startsWith("dictate-"));
        QVERIFY(!window.isVisible());
        auto *popup = window.findChild<QPlainTextEdit *>("quickTranslation");
        QTRY_VERIFY(popup->window()->isVisible());
        window.receive({{"type", "translation"},
                        {"request_id", request},
                        {"text", "Hello"},
                        {"source", "fr"},
                        {"target", "en"}});
        QCOMPARE(popup->toPlainText(), QString("Hello"));
        popup->window()->hide();
        // An open translator shows it itself.
        window.show();
        QVERIFY(!host.translateInPopup("Hola", "auto"));
        QVERIFY(!popup->window()->isVisible());
        QCOMPARE(window.findChild<QPlainTextEdit *>("sourceText")->toPlainText(), QString("Hola"));
        window.hide();
    }
    // Settings → Modes: switch rows, aligned headings, the spoken-language picker and Open
    // settings from a failed dictation landing on this page. RANSLATOR_TEST_RENDER_DIR saves
    // the scrolled page; RANSLATOR_TEST_QM loads a compiled catalog (such as Russian) first.
    void modes_settings_page_for_review() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Design::configure(defaults());
        });
        const QString language = qm.isEmpty() ? "en" : QFileInfo(qm).completeBaseName();
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_motion"] = true;
            Design::configure(config);
            Window window(config, true);
            Modes::host().openSettings();
            QDialog *dialog = window.findChild<QDialog *>();
            for (auto *child : window.findChildren<QDialog *>())
                if (child->findChild<QStackedWidget *>("settingsPages"))
                    dialog = child;
            QVERIFY(dialog);
            dialog->show();
            QVERIFY(QTest::qWaitForWindowExposed(dialog));
            auto *section = dialog->findChild<QWidget *>("modeHeading_dictate");
            QVERIFY(section);
            // Headings start at the same left edge as the help text under them.
            auto *page = section->parentWidget();
            for (auto *heading : page->findChildren<QLabel *>("sectionHeading")) {
                QCOMPARE(heading->indent(), 0);
                QCOMPARE(heading->mapTo(page, QPoint()).x(),
                         dialog->findChild<QWidget *>("modeHeading_screen_translate")
                             ->mapTo(page, QPoint())
                             .x());
            }
            QVERIFY(dialog->findChild<LanguagePicker *>("dictateLanguage"));
            // Open settings in a failed dictation turns to this page at the dictation section.
            Dictation::setRecorderCommand({"/bin/sh", "-c", "exit 1"});
            window.show();
            Dictation::start();
            QTRY_VERIFY(Dictation::pill()->findChild<QPushButton *>("dictationRetry")->isVisible());
            Dictation::pill()->findChild<QPushButton *>("dictationSettings")->click();
            Dictation::setRecorderCommand({});
            QVERIFY(!Dictation::isBusy());
            auto *pages = dialog->findChild<QStackedWidget *>("settingsPages");
            QVERIFY(pages->currentWidget()->isAncestorOf(section));
            auto *scroll = qobject_cast<QScrollArea *>(pages->currentWidget());
            QVERIFY(scroll);
            QTRY_VERIFY(scroll->verticalScrollBar()->value() > 0);
            if (directory.isEmpty())
                continue;
            const QString prefix = QString("%1/settings-modes-%2-%3")
                                       .arg(directory, language, dark ? "dark" : "light");
            auto *bar = scroll->verticalScrollBar();
            for (int step = 0; step < 4; ++step) {
                bar->setValue(step * scroll->viewport()->height() * 9 / 10);
                QCoreApplication::processEvents();
                Design::preview(dialog).save(QString("%1-%2.png").arg(prefix).arg(step));
                if (bar->value() >= bar->maximum())
                    break;
            }
        }
    }
    // Settings → Languages with another interface language chosen, so Restart now stands beside
    // its hint. RANSLATOR_TEST_RENDER_DIR saves the page; RANSLATOR_TEST_QM loads a compiled
    // catalog (such as Russian) first.
    void languages_settings_page_for_review() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        if (!qm.isEmpty() && catalog.load(qm))
            QCoreApplication::installTranslator(&catalog);
        const auto restore = qScopeGuard([&catalog] {
            QCoreApplication::removeTranslator(&catalog);
            Design::configure(defaults());
        });
        const QString language = qm.isEmpty() ? "en" : QFileInfo(qm).completeBaseName();
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["reduce_motion"] = true;
            Design::configure(config);
            Window window(config, true);
            QPointer<QDialog> dialog = openSettingsDialog(window);
            QVERIFY(dialog);
            auto *interfaceLanguage = dialog->findChild<QComboBox *>("interfaceLanguage");
            interfaceLanguage->setCurrentIndex(interfaceLanguage->findData("ru"));
            auto *restartNow = dialog->findChild<QPushButton *>("restartForInterfaceLanguage");
            QVERIFY(restartNow && restartNow->isVisible());
            QCoreApplication::processEvents();
            // The whole label fits, beside the hint and inside the page.
            QVERIFY2(restartNow->width() >= restartNow->sizeHint().width(),
                     qPrintable(QString("%1 < %2")
                                    .arg(restartNow->width())
                                    .arg(restartNow->sizeHint().width())));
            auto *row = restartNow->parentWidget();
            for (auto *hint : row->findChildren<QLabel *>()) {
                QVERIFY(!hint->geometry().intersects(restartNow->geometry()));
                QVERIFY(hint->height() >= hint->heightForWidth(hint->width()));
            }
            auto *page = qobject_cast<QScrollArea *>(
                dialog->findChild<QStackedWidget *>("settingsPages")->currentWidget());
            QVERIFY(page && page->isAncestorOf(restartNow));
            QVERIFY(row->mapTo(page->widget(), QPoint(row->width(), 0)).x() <=
                    page->viewport()->width());
            page->ensureWidgetVisible(restartNow);
            QCoreApplication::processEvents();
            if (!directory.isEmpty())
                QVERIFY(Design::preview(dialog).save(
                    QString("%1/settings-languages-%2-%3.png")
                        .arg(directory, language, dark ? "dark" : "light")));
            dialog->close();
        }
    }
    // What is wrong with the layout of a scrolled Settings page: wrapped text shorter than its
    // lines, text cut off at its right edge, controls and text running into each other, or
    // content wider than the page. Empty when it is laid out well.
    static QStringList settingsLayoutProblems(QScrollArea *page) {
        QStringList problems;
        auto *content = page->widget();
        const auto rect = [content](QWidget *widget) {
            return QRect(widget->mapTo(content, QPoint()), widget->size());
        };
        const auto describe = [](QWidget *widget) {
            const auto *text = qobject_cast<QLabel *>(widget);
            const auto *button = qobject_cast<QAbstractButton *>(widget);
            return QString("%1 '%2' %3")
                .arg(widget->metaObject()->className(), widget->objectName(),
                     (text     ? text->text()
                      : button ? button->text()
                               : QString())
                         .left(48));
        };
        if (content->width() > page->viewport()->width()) {
            // Name what keeps it wide: the widgets that need more than the page has.
            QStringList wide;
            for (auto *widget : content->findChildren<QWidget *>()) {
                // The narrowest a layout makes it, as Qt's layouts work it out.
                const bool shrinks =
                    widget->sizePolicy().horizontalPolicy() & QSizePolicy::ShrinkFlag;
                const int least =
                    std::max(widget->minimumWidth(), shrinks ? widget->minimumSizeHint().width()
                                                             : widget->sizeHint().width());
                if (widget->isVisibleTo(content) &&
                    widget->mapTo(content, QPoint()).x() + least > page->viewport()->width())
                    wide << QString("%1 (%2 px)").arg(describe(widget)).arg(least);
            }
            problems << QString("content %1 px wider than the page %2 px: %3")
                            .arg(content->width())
                            .arg(page->viewport()->width())
                            .arg(wide.join(", "));
        }
        // Text and the controls people use; the parts inside a control are the control.
        QList<QWidget *> items;
        for (auto *widget : content->findChildren<QWidget *>()) {
            if (!widget->isVisibleTo(content) || widget->width() <= 0 || widget->height() <= 0)
                continue;
            bool inside = false;
            for (auto *parent = widget->parentWidget(); parent != content && !inside;
                 parent = parent->parentWidget())
                inside = qobject_cast<QComboBox *>(parent) ||
                         qobject_cast<QAbstractSpinBox *>(parent) ||
                         qobject_cast<QAbstractButton *>(parent);
            if (inside)
                continue;
            if (qobject_cast<QLabel *>(widget) || qobject_cast<QAbstractButton *>(widget) ||
                qobject_cast<QComboBox *>(widget) || qobject_cast<QLineEdit *>(widget) ||
                qobject_cast<QAbstractSpinBox *>(widget))
                items << widget;
        }
        for (auto *widget : std::as_const(items)) {
            auto *text = qobject_cast<QLabel *>(widget);
            auto *button = qobject_cast<QAbstractButton *>(widget);
            // Text that wraps needs its height at its width; other text and buttons their width.
            // Icon buttons have a fixed size of their own.
            if (text && text->text().isEmpty())
                continue;
            if ((text || button) && widget->hasHeightForWidth() &&
                widget->height() < widget->heightForWidth(widget->width()))
                problems << QString("%1: %2 px tall, needs %3")
                                .arg(describe(widget))
                                .arg(widget->height())
                                .arg(widget->heightForWidth(widget->width()));
            const bool fixed = widget->minimumWidth() == widget->maximumWidth();
            if ((text || (button && !button->text().isEmpty())) && !fixed &&
                !widget->hasHeightForWidth() && widget->width() < widget->minimumSizeHint().width())
                problems << QString("%1: cut to %2 of %3 px")
                                .arg(describe(widget))
                                .arg(widget->width())
                                .arg(widget->minimumSizeHint().width());
            const auto area = rect(widget);
            if (area.right() > content->width())
                problems << QString("%1 ends beyond the page").arg(describe(widget));
            for (auto *other : std::as_const(items))
                if (other < widget && !widget->isAncestorOf(other) &&
                    !other->isAncestorOf(widget) && area.intersects(rect(other)))
                    problems << QString("%1 overlaps %2").arg(describe(widget), describe(other));
        }
        return problems;
    }
    // Every Settings page at the dialog's smallest and its first size, with each choice that
    // changes a page's text, missing OCR models and the history usage line shown: wrapped text
    // gets its lines, nothing runs into a control, nothing is wider than the page.
    // RANSLATOR_TEST_RENDER_DIR saves each page, scrolled; RANSLATOR_TEST_QM loads a compiled
    // catalog (such as Russian) first, with its locale for numbers and units, as the app does.
    void settings_pages_fit_the_smallest_window() {
        const auto directory = qEnvironmentVariable("RANSLATOR_TEST_RENDER_DIR");
        QTranslator catalog;
        const auto qm = qEnvironmentVariable("RANSLATOR_TEST_QM");
        const QLocale locale;
        if (!qm.isEmpty() && catalog.load(qm)) {
            QCoreApplication::installTranslator(&catalog);
            QLocale::setDefault(QLocale(catalog.language()));
        }
        const auto restore = qScopeGuard([&catalog, locale] {
            QCoreApplication::removeTranslator(&catalog);
            QLocale::setDefault(locale);
            Design::configure(defaults());
        });
        const QString language = qm.isEmpty() ? "en" : QFileInfo(qm).completeBaseName();
        auto config = defaults();
        config["appearance"] = "light";
        config["reduce_motion"] = true;
        config["ocr_engine"] = "tesseract";
        config["ocr_languages"] = "eng+rus+lat+chi_sim";
        Design::configure(config);
        Window window(config, true);
        QPointer<QDialog> dialog = openSettingsDialog(window);
        QVERIFY(dialog);
        window.receive({{"type", "packs_list"},
                        {"id", 99999},
                        {"packs", QJsonArray{QJsonObject{{"code", "eng"}, {"installed", true}},
                                             QJsonObject{{"code", "rus"},
                                                         {"installed", false},
                                                         {"downloadable", true},
                                                         {"bytes", 15'000'000}},
                                             QJsonObject{{"code", "chi_sim"},
                                                         {"installed", false},
                                                         {"downloadable", true},
                                                         {"bytes", 2'500'000}},
                                             QJsonObject{{"code", "lat"}, {"installed", false}}}}});
        window.receive({{"type", "history_usage"},
                        {"entries", 0},
                        {"starred", 0},
                        {"searches", 0},
                        {"bytes", 0},
                        {"max_bytes", 100'000'000},
                        {"directory", "/nonexistent"}});
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        auto *pages = dialog->findChild<QStackedWidget *>("settingsPages");
        QList<QAbstractButton *> navigation;
        for (auto *button : dialog->findChildren<QAbstractButton *>())
            if (button->property("navigation").toBool())
                navigation << button;
        QCOMPARE(navigation.size(), pages->count());
        // Choices that show other rows or other text on their page.
        const QStringList choices{
            "providerSelect",      "runtimeSelect",       "captureMode",           "dictateEngine",
            "dictateLanguageMode", "pronunciationEngine", "visualSearchTextEngine"};
        QStringList problems;
        const auto check = [&](QScrollArea *page, const QString &where) {
            for (int round = 0; round < 4; ++round)
                QCoreApplication::processEvents();
            for (const auto &problem : settingsLayoutProblems(page))
                problems << where + ": " + problem;
        };
        for (const QSize size : {dialog->minimumSize(), QSize(850, 690)}) {
            dialog->resize(size);
            for (int index = 0; index < pages->count(); ++index) {
                navigation[index]->click();
                auto *page = qobject_cast<QScrollArea *>(pages->currentWidget());
                QVERIFY(page);
                const auto where =
                    QString("%1x%2 page %3").arg(size.width()).arg(size.height()).arg(index);
                check(page, where);
                for (auto *box : page->widget()->findChildren<QComboBox *>()) {
                    if (!choices.contains(box->objectName()) || !box->isVisibleTo(page))
                        continue;
                    const int chosen = box->currentIndex();
                    for (int item = 0; item < box->count(); ++item) {
                        box->setCurrentIndex(item);
                        check(page,
                              QString("%1 %2=%3")
                                  .arg(where, box->objectName(), box->itemData(item).toString()));
                    }
                    box->setCurrentIndex(chosen);
                }
                // The missing-models notice is at most two short lines while folded. Unfolded
                // (and left so at the larger size, for review) the install command goes under them.
                if (auto *notice = page->widget()->findChild<QWidget *>("ocrMissingNotice");
                    notice && notice->isVisibleTo(page)) {
                    auto *guide = notice->findChild<QPushButton *>("ocrInstallGuide");
                    guide->setChecked(false);
                    check(page, where + " notice folded");
                    const int line =
                        notice->findChild<QLabel *>("ocrMissingSummary")->fontMetrics().height();
                    if (notice->height() > 2 * line + guide->height())
                        problems << QString("%1: the folded notice is %2 px tall")
                                        .arg(where)
                                        .arg(notice->height());
                    guide->setChecked(true);
                    check(page, where + " notice unfolded");
                    guide->setChecked(size.width() > dialog->minimumWidth());
                    check(page, where);
                }
                if (directory.isEmpty())
                    continue;
                auto *bar = page->verticalScrollBar();
                for (int step = 0; step < 6; ++step) {
                    bar->setValue(step * page->viewport()->height() * 9 / 10);
                    QCoreApplication::processEvents();
                    Design::preview(dialog).save(QString("%1/settings-%2-%3-%4-%5.png")
                                                     .arg(directory, language)
                                                     .arg(size.width())
                                                     .arg(index)
                                                     .arg(step));
                    if (bar->value() >= bar->maximum())
                        break;
                }
                bar->setValue(0);
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
        dialog->close();
        if (auto *box = dialog ? dialog->findChild<QMessageBox *>("unsavedSettings") : nullptr)
            box->button(QMessageBox::Discard)->click();
    }
    void history_panel_renders_for_review() {
        // Writes build/history-*.png for visual review in both themes.
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            Design::configure(config);
            Window window(config, true);
            window.resize(564, 720);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            const QString theme = dark ? "dark" : "light";
            const QString prefix = QString(RANSLATOR_SOURCE_DIR) + "/build/history-";
            History::toggle(&window);
            auto *panel = History::panel(&window);
            QVERIFY(panel);
            historyReply({}, {}, true, false, 0);
            Design::preview(&window).save(prefix + "empty-" + theme + ".png");
            historyReply(historyItems());
            auto *list = panel->findChild<QListView *>("historyList");
            QTest::mouseMove(list->viewport(), historyAction(list, 1, 1));
            const auto image = Design::preview(&window);
            QVERIFY(image.save(prefix + "list-" + theme + ".png"));
            named(panel, "Clear all")->click();
            historyReply(historyItems(), {}, false);
            Design::preview(&window).save(prefix + "confirm-off-" + theme + ".png");
            window.resize(1280, 720);
            QCoreApplication::processEvents();
            // A wide window keeps a readable, centred column.
            QVERIFY2(panel->width() <= 800, qPrintable(QString::number(panel->width())));
            QVERIFY(qAbs(panel->geometry().center().x() - window.rect().center().x()) <= 2);
            Design::preview(&window).save(prefix + "wide-" + theme + ".png");
        }
        // The panel's glyphs, drawn and from the desktop theme, among the others.
        Design::glyphSheet().save(QString(RANSLATOR_SOURCE_DIR) + "/build/history-glyphs.png");
        Design::configure(defaults());
    }
    static QJsonObject dictionaryEntry(const QString &request, bool cyrillic = false) {
        auto entry = QJsonDocument::fromJson(cyrillic ? R"({
            "word": "книга", "source": "ru", "target": "en", "transliteration": "kniga",
            "groups": [
              {"pos": "noun", "terms": [
                {"word": "book", "reverse": ["книга", "книжка", "журнал", "том"], "score": 0.72},
                {"word": "volume", "reverse": ["объем", "том", "книга"], "score": 0.001}]},
              {"pos": "abbreviation", "terms": [
                {"word": "bk", "reverse": ["книга", "назад"], "score": 0.00002}]}],
            "definitions": [
              {"pos": "noun", "text": "Напечатанное и переплетённое произведение из многих страниц.",
               "example": "Новая книга"}]})"
                                                      : R"({
            "word": "bank", "source": "en", "target": "de", "transliteration": "",
            "groups": [
              {"pos": "noun", "terms": [
                {"word": "Bank", "article": "die", "reverse": ["bank", "bench", "seat"], "score": 0.68},
                {"word": "Ufer", "article": "das", "reverse": ["shore", "bank", "edge"], "score": 0.042},
                {"word": "Reihe", "article": "die", "reverse": ["series", "row"], "score": 0.0019},
                {"word": "Böschung", "article": "die", "reverse": ["embankment"], "score": 0.0009},
                {"word": "Damm", "article": "der", "reverse": ["dam", "embankment"], "score": 0.0003}]},
              {"pos": "verb", "terms": [
                {"word": "einzahlen", "reverse": ["deposit", "pay in", "bank"], "score": 0.0021},
                {"word": "sich verlassen", "reverse": ["rely", "count on"], "score": 0.0005}]}],
            "definitions": [
              {"pos": "noun", "text": "the sloping ground beside a river or a lake.",
               "example": "they had a picnic on the bank"},
              {"pos": "verb", "text": "put money into an account.", "example": ""}]})")
                         .object();
        entry["type"] = "dictionary_entry";
        entry["request_id"] = request;
        return entry;
    }
    static void translateWord(Window &window, const QString &request, const QString &word,
                              const QString &text, const QString &from, const QString &to) {
        window.receive({{"type", "selected"}, {"text", word}, {"request_id", request}});
        window.receive({{"type", "translation"},
                        {"text", text},
                        {"source", from},
                        {"target", to},
                        {"provider", "google"},
                        {"request_id", request}});
    }
    static QAbstractButton *chip(QWidget *card, const QString &name) {
        for (auto *button : card->findChildren<QAbstractButton *>())
            if (button->accessibleName() == name)
                return button;
        return nullptr;
    }
    void dictionary_card_follows_its_translation_and_chips_copy_or_replace() {
        QCOMPARE(Dictionary::partOfSpeech("noun"), "noun");
        QCOMPARE(Dictionary::partOfSpeech("auxiliary verb"), "auxiliary verb");
        QCOMPARE(Dictionary::partOfSpeech("gerund"), "gerund");
        auto config = defaults();
        config["popup_mode"] = false;
        Window window(config, true);
        window.resize(564, 720);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *card = window.findChild<QWidget *>("dictionaryCard");
        auto *translation = window.findChild<QPlainTextEdit *>("translation");
        QVERIFY(card && translation && card->isHidden());
        translateWord(window, "word-1", "bank", "Bank", "en", "de");
        // Entries for another request are stale.
        window.receive(dictionaryEntry("word-0"));
        QVERIFY(card->isHidden());
        window.receive(dictionaryEntry("word-1"));
        QVERIFY(card->isVisible());
        // The card sits under the translation, leaves it room and shows the whole entry.
        QTRY_VERIFY(card->geometry().top() >= translation->geometry().bottom());
        QVERIFY(translation->height() >= translation->fontMetrics().lineSpacing());
        QVERIFY(card->height() > translation->height());
        auto *shore = chip(card, "das Ufer");
        auto *current = chip(card, "die Bank");
        QVERIFY(shore && current && chip(card, "sich verlassen"));
        QVERIFY(shore->accessibleDescription().contains("shore, edge"));
        QVERIFY(!shore->accessibleDescription().contains("bank"));
        // A click copies; the translation stays.
        QApplication::clipboard()->clear();
        QTest::mouseClick(shore, Qt::LeftButton);
        QCOMPARE(QApplication::clipboard()->text(), "Ufer");
        QCOMPARE(translation->toPlainText(), "Bank");
        // A double-click (or Return) uses the alternative as the translation.
        QTest::mouseDClick(shore, Qt::LeftButton);
        QCOMPARE(translation->toPlainText(), "Ufer");
        current->setFocus();
        QTest::keyClick(current, Qt::Key_Return);
        QCOMPARE(translation->toPlainText(), "Bank");
        // Copy now copies the chosen word.
        named(&window, "Copy")->click();
        QCOMPARE(QApplication::clipboard()->text(), "Bank");
        // A new request hides the card; its late entry is ignored.
        window.receive({{"type", "busy"}, {"text", "Working…"}});
        QVERIFY(card->isHidden());
        window.receive(dictionaryEntry("word-1"));
        QVERIFY(card->isHidden());
        // A translation without a lookup (such as a reopened history entry) shows no card.
        translateWord(window, "word-2", "книга", "book", "ru", "en");
        QVERIFY(card->isHidden());
        window.receive(dictionaryEntry("word-2", true));
        QVERIFY(card->isVisible());
        auto *reading = card->findChild<QLabel *>("muted");
        QVERIFY(reading && reading->text() == "kniga");
        window.receive({{"type", "cancelled"}});
        QVERIFY(card->isHidden());
        // Without the card, the translation gets its usual room back.
        QCOMPARE(translation->minimumHeight(), 96);
        QCOMPARE(translation->maximumHeight(), QWIDGETSIZE_MAX);
    }
    void dictionary_more_meanings_expands_the_quick_popup() {
        Window window(defaults(), true);
        translateWord(window, "quick-1", "bank", "Bank", "en", "de");
        auto *result = window.findChild<QPlainTextEdit *>("quickTranslation");
        QVERIFY(result && result->toPlainText() == "Bank");
        auto *compact = window.findChild<QWidget *>("dictionaryCompact");
        QVERIFY(compact && compact->isHidden());
        auto *popup = result->window();
        const int before = popup->height();
        window.receive(dictionaryEntry("quick-1"));
        QVERIFY(!compact->isHidden());
        auto *expander = compact->findChild<QAbstractButton *>("dictionaryExpander");
        auto *scroll = compact->findChild<QWidget *>("dictionaryScroll");
        QVERIFY(expander && scroll && scroll->isHidden());
        // The collapsed row takes its own space instead of the translation's.
        const int collapsed = popup->height();
        QVERIFY(collapsed > before);
        expander->click();
        QVERIFY(!scroll->isHidden());
        QVERIFY(popup->height() > collapsed + 60);
        QTest::mouseDClick(chip(compact, "das Ufer"), Qt::LeftButton);
        QCOMPARE(result->toPlainText(), "Ufer");
        expander->click();
        QVERIFY(scroll->isHidden());
        QCOMPARE(popup->height(), collapsed);
    }
    void dictionary_settings_keep_online_lookup_opt_in() {
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        Modes::addSettings(rows, QJsonObject{});
        auto *show = page.findChild<QCheckBox *>("dictionaryEnabled");
        auto *online = page.findChild<QCheckBox *>("dictionaryOnline");
        QVERIFY(show && online && show->isChecked() && !online->isChecked());
        show->setChecked(false);
        QVERIFY(!online->isEnabled());
        show->setChecked(true);
        online->setChecked(true);
        QJsonObject candidate;
        for (const auto &collect : collectors)
            collect(candidate);
        QCOMPARE(candidate["dictionary"].toObject()["enabled"].toBool(), true);
        QCOMPARE(candidate["dictionary"].toObject()["online_lookup"].toBool(), true);
    }
    void dictionary_renders_for_review() {
        // Writes build/dictionary-*.png for visual review in both themes.
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            config["popup_mode"] = false;
            Design::configure(config);
            const QString theme = dark ? "dark" : "light";
            const QString prefix = QString(RANSLATOR_SOURCE_DIR) + "/build/dictionary-";
            {
                Window window(config, true);
                window.resize(564, 720);
                window.show();
                QVERIFY(QTest::qWaitForWindowExposed(&window));
                translateWord(window, "render-1", "bank", "Bank", "en", "de");
                window.receive(dictionaryEntry("render-1"));
                QVERIFY(Design::preview(&window).save(prefix + "window-" + theme + ".png"));
                translateWord(window, "render-2", "книга", "book", "ru", "en");
                window.receive(dictionaryEntry("render-2", true));
                Design::preview(&window).save(prefix + "cyrillic-" + theme + ".png");
                window.resize(980, 640);
                QCoreApplication::processEvents();
                Design::preview(&window).save(prefix + "wide-" + theme + ".png");
            }
            {
                config["popup_mode"] = true;
                Window window(config, true);
                translateWord(window, "render-3", "bank", "Bank", "en", "de");
                window.receive(dictionaryEntry("render-3"));
                auto *popup = window.findChild<QPlainTextEdit *>("quickTranslation")->window();
                QCoreApplication::processEvents();
                Design::preview(popup).save(prefix + "popup-" + theme + ".png");
                popup->findChild<QAbstractButton *>("dictionaryExpander")->click();
                QCoreApplication::processEvents();
                Design::preview(popup).save(prefix + "popup-open-" + theme + ".png");
            }
        }
        Design::configure(defaults());
    }

    // ==== File chooser (native/file_chooser.cpp) ================================================
    // Open image, Save selected area and the whisper.cpp model ask FileChooser. Offscreen it shows
    // Qt's dialog with a style sheet of its own (never a portal); tests of the call sites answer
    // through FileChooser::present instead.
  private:
    static double chooserContrast(const QColor &a, const QColor &b) {
        const auto linear = [](double v) {
            return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
        };
        const auto luminance = [&linear](const QColor &c) {
            return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) +
                   .0722 * linear(c.blueF());
        };
        const auto x = luminance(a), y = luminance(b);
        return (std::max(x, y) + .05) / (std::min(x, y) + .05);
    }
    // The first opaque background behind `widget` (its own, or its ancestors' up to the window).
    static QColor chooserBackground(QWidget *widget) {
        for (auto *w = widget; w; w = w->isWindow() ? nullptr : w->parentWidget()) {
            const auto color = w->palette().color(QPalette::Active, w->backgroundRole());
            if (color.alpha() == 255)
                return color;
        }
        return {};
    }
    struct ChooserRecorder {
        QList<QWidget *> parents;
        QList<FileChooser::Request> requests;
        QList<FileChooser::Done> answers;
        ChooserRecorder() {
            FileChooser::present = [this](QWidget *parent, const FileChooser::Request &request,
                                          FileChooser::Done done) {
                parents.append(parent);
                requests.append(request);
                answers.append(std::move(done));
            };
        }
        ~ChooserRecorder() { FileChooser::present = nullptr; }
    };

  private slots:
    void file_chooser_fallback_dialog_is_opaque_and_readable_in_both_themes() {
        auto restore = qScopeGuard([] { Design::configure(defaults()); });
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            Design::configure(config);
            QCOMPARE(Design::theme().dark, dark);
            QWidget parent;
            parent.resize(320, 200);
            parent.show();
            QVERIFY(QTest::qWaitForWindowExposed(&parent));
            QTemporaryDir folder;
            QVERIFY(folder.isValid());
            FileChooser::Request request;
            request.save = true;
            request.title = "Synthetic save";
            request.filters = {{"Images", {"*.png", "*.jpg"}}, {"All files", {"*"}}};
            // A folder that does not exist yet starts the dialog in the nearest one that does.
            request.folder = folder.filePath("missing/deeper");
            request.name = "synthetic.png";
            auto *dialog = FileChooser::fallbackDialog(&parent, request);
            QVERIFY(dialog->testOption(QFileDialog::DontUseNativeDialog));
            QCOMPARE(dialog->windowTitle(), request.title);
            QCOMPARE(dialog->acceptMode(), QFileDialog::AcceptSave);
            QCOMPARE(dialog->nameFilters(), QStringList({"Images (*.png *.jpg)", "All files (*)"}));
            QCOMPARE(dialog->defaultSuffix(), QString("png"));
            QCOMPARE(dialog->directory().absolutePath(), QDir(folder.path()).absolutePath());
            // Modal for, and kept above, the window that asked, also a Qt::Tool overlay.
            QCOMPARE(dialog->windowHandle()->transientParent(), parent.windowHandle());
            dialog->resize(720, 480);
            dialog->show();
            QVERIFY(QTest::qWaitForWindowExposed(dialog));
            QCOMPARE(dialog->findChild<QLineEdit *>("fileNameEdit")->text(), request.name);

            // Every pixel is opaque, and the window has the interface's brightness.
            const auto image = dialog->grab().toImage().convertToFormat(QImage::Format_ARGB32);
            int translucent = 0;
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    translucent += qAlpha(image.pixel(x, y)) != 255;
            QCOMPARE(translucent, 0);
            const auto window = dialog->palette().color(QPalette::Window);
            QCOMPARE(window.lightness() < 128, dark);
            QCOMPARE(QColor(image.pixel(2, image.height() - 2)), window);

            // Text is readable on every control, against what is drawn behind it.
            int checked = 0;
            for (auto *widget : dialog->findChildren<QWidget *>()) {
                if (!widget->isVisible() ||
                    !(qobject_cast<QAbstractItemView *>(widget) ||
                      qobject_cast<QLineEdit *>(widget) || qobject_cast<QComboBox *>(widget) ||
                      qobject_cast<QPushButton *>(widget) || qobject_cast<QLabel *>(widget) ||
                      qobject_cast<QHeaderView *>(widget)))
                    continue;
                if (auto *button = qobject_cast<QPushButton *>(widget);
                    button && (button->isDefault() || !button->isEnabled()))
                    continue;
                const auto text =
                    widget->palette().color(QPalette::Active, widget->foregroundRole());
                const auto background = chooserBackground(widget);
                QVERIFY2(background.isValid(), widget->metaObject()->className());
                QVERIFY2(
                    chooserContrast(text, background) >= 4.5,
                    qPrintable(QString("%1 %2: %3 on %4")
                                   .arg(widget->metaObject()->className(), widget->objectName(),
                                        text.name(), background.name())));
                ++checked;
            }
            QVERIFY(checked >= 10);
            // Item views draw their own opaque background (not the application's glass).
            for (auto *view : dialog->findChildren<QAbstractItemView *>()) {
                if (!view->isVisible() || view->viewport()->height() < 8)
                    continue;
                const auto pixels = view->viewport()->grab().toImage();
                const QColor empty(pixels.pixel(pixels.width() - 3, pixels.height() - 3));
                QCOMPARE(empty.alpha(), 255);
                QCOMPARE(empty.lightness() < 128, dark);
            }
            // The file name completer's list is a window of its own, styled as the dialog.
            for (auto *edit : dialog->findChildren<QLineEdit *>())
                if (edit->completer() && edit->completer()->popup())
                    QCOMPARE(edit->completer()->popup()->styleSheet(), dialog->styleSheet());
            QVERIFY(!dialog->styleSheet().contains('@'));
            delete dialog;
        }
    }
    void file_chooser_palette_follows_the_interface_brightness_with_readable_colors() {
        auto restore = qScopeGuard([] { Design::configure(defaults()); });
        const auto desktop = QGuiApplication::palette();
        const bool desktopDark = desktop.color(QPalette::Window).lightness() < 128;
        for (const bool dark : {false, true}) {
            auto config = defaults();
            config["appearance"] = dark ? "dark" : "light";
            Design::configure(config);
            const auto palette = FileChooser::dialogPalette(dark);
            QCOMPARE(palette.color(QPalette::Window).lightness() < 128, dark);
            for (const auto &[front, back] :
                 QList<std::pair<QPalette::ColorRole, QPalette::ColorRole>>{
                     {QPalette::WindowText, QPalette::Window},
                     {QPalette::Text, QPalette::Base},
                     {QPalette::Text, QPalette::AlternateBase},
                     {QPalette::ButtonText, QPalette::Button}}) {
                QCOMPARE(palette.color(back).alpha(), 255);
                QVERIFY(chooserContrast(palette.color(front), palette.color(back)) >= 4.5);
            }
            if (dark == desktopDark) {
                // The desktop's own colors when they fit, as its dialogs look.
                QVERIFY(palette == desktop);
            } else {
                QCOMPARE(palette.color(QPalette::Highlight), Design::theme().accent);
                QVERIFY(chooserContrast(palette.color(QPalette::HighlightedText),
                                        palette.color(QPalette::Highlight)) >= 4.5);
            }
        }
    }
    void file_chooser_uses_qt_dialog_when_a_portal_dialog_could_be_covered() {
        QVERIFY(FileChooser::portalCanParent(nullptr, {}));
        QWidget plain;
        QVERIFY(FileChooser::portalCanParent(&plain, {}));
        plain.resize(200, 120);
        plain.show();
        QVERIFY(QTest::qWaitForWindowExposed(&plain));
        auto *field = new QLineEdit(&plain);
        QVERIFY(FileChooser::portalCanParent(field, {}));
        QWidget fullscreen;
        fullscreen.showFullScreen();
        QVERIFY(QTest::qWaitForWindowExposed(&fullscreen));
        QVERIFY(!FileChooser::portalCanParent(&fullscreen, {}));
        QVERIFY(FileChooser::portalCanParent(&fullscreen, "wayland:synthetic"));
        QWidget above(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        above.resize(200, 120);
        above.show();
        QVERIFY(QTest::qWaitForWindowExposed(&above));
        QVERIFY(!FileChooser::portalCanParent(&above, {}));
        QVERIFY(FileChooser::portalCanParent(&above, "x11:1a2b"));
        // The Search area overlay is both.
        VisualSearchHost host;
        auto *overlay = openVisualSearch();
        QVERIFY(overlay);
        QVERIFY(!FileChooser::portalCanParent(overlay, {}));
    }
    void file_chooser_answers_once_and_closes_with_its_parent_or_a_newer_request() {
        QWidget parent;
        parent.resize(320, 200);
        parent.show();
        QVERIFY(QTest::qWaitForWindowExposed(&parent));
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const auto picture = folder.filePath("synthetic.png");
        QVERIFY(flagImage().save(picture));
        FileChooser::Request request;
        request.title = "Synthetic open";
        request.filters = {{"Images", {"*.png"}}};
        request.folder = folder.path();
        QStringList answers;
        const auto dialogOf = [](QWidget *owner) {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            const auto dialogs = owner->findChildren<QFileDialog *>("fileChooserDialog");
            return dialogs.size() == 1 ? dialogs.first() : nullptr;
        };

        // Accepting answers with the chosen path, once; the dialog is modal for the window.
        FileChooser::choose(&parent, request, [&](const QString &path) { answers << path; });
        auto *dialog = dialogOf(&parent);
        QVERIFY(dialog && dialog->isVisible());
        QCOMPARE(dialog->windowModality(), Qt::WindowModal);
        QCOMPARE(dialog->windowTitle(), request.title);
        QCOMPARE(dialog->directory().absolutePath(), QDir(folder.path()).absolutePath());
        dialog->selectFile(picture);
        static_cast<QDialog *>(dialog)->accept(); // QFileDialog::accept() is protected.
        QCOMPARE(answers, QStringList{picture});
        QVERIFY(!dialogOf(&parent));
        QVERIFY(!parent.findChild<QObject *>("fileChooserSession"));

        // Cancelling answers with an empty path.
        FileChooser::choose(&parent, request, [&](const QString &path) { answers << path; });
        dialogOf(&parent)->reject();
        QCOMPARE(answers, QStringList({picture, QString()}));

        // A newer request closes the dialog still open, which never answers.
        int stale = 0;
        FileChooser::choose(&parent, request, [&](const QString &) { ++stale; });
        QPointer<QFileDialog> first = dialogOf(&parent);
        QVERIFY(first);
        FileChooser::choose(&parent, request, [&](const QString &path) { answers << path; });
        auto *second = dialogOf(&parent);
        QVERIFY(!first && second && second->isVisible());
        second->reject();
        QCOMPARE(stale, 0);
        QCOMPARE(answers.size(), 3);

        // An answer may ask again at once.
        FileChooser::choose(&parent, request, [&](const QString &path) {
            answers << path;
            FileChooser::choose(&parent, request,
                                [&](const QString &next) { answers << "again:" + next; });
        });
        dialogOf(&parent)->reject();
        auto *again = dialogOf(&parent);
        QVERIFY(again && again->isVisible());
        again->reject();
        QCOMPARE(answers.last(), QString("again:"));
        QCOMPARE(answers.size(), 5);

        // Closing the window that asked closes its dialog without an answer.
        auto *owner = new QWidget;
        owner->show();
        QVERIFY(QTest::qWaitForWindowExposed(owner));
        bool answered = false;
        FileChooser::choose(owner, request, [&](const QString &) { answered = true; });
        QPointer<QFileDialog> orphan = dialogOf(owner);
        QVERIFY(orphan);
        delete owner;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!orphan);
        QVERIFY(!answered);
    }
    void file_chooser_open_image_asks_for_pictures_and_opens_the_answer() {
        Window window(defaults(), true);
        ChooserRecorder chooser;
        auto *menu =
            window.findChild<QPushButton *>("moreActions")->findChild<QMenu *>("moreActionsMenu");
        QAction *open = nullptr;
        for (auto *action : menu->actions())
            if (action->text() == UiText::tr("Open image…"))
                open = action;
        QVERIFY(open);
        open->trigger();
        QCOMPARE(chooser.requests.size(), 1);
        QCOMPARE(chooser.parents.first(), &window);
        const auto request = chooser.requests.first();
        QVERIFY(!request.save);
        QCOMPARE(request.title, UiText::tr("Translate text in an image"));
        QCOMPARE(request.filters.size(), 1);
        QCOMPARE(request.filters.first().name, UiText::tr("Images"));
        for (const auto &pattern : {"*.png", "*.jpg", "*.jpeg", "*.webp", "*.bmp"})
            QVERIFY2(request.filters.first().patterns.contains(pattern), pattern);
        auto *status = window.findChild<QLabel *>("status");
        const auto before = status->text();
        chooser.answers.first()(QString());
        QCOMPARE(status->text(), before);
        // The newer of two requests is the one that counts.
        open->trigger();
        open->trigger();
        QCOMPARE(chooser.answers.size(), 3);
        QTemporaryDir folder;
        QFile file(folder.filePath("not-a-picture.png"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("synthetic text, not a picture");
        file.close();
        chooser.answers.at(1)(file.fileName());
        QCOMPARE(status->text(), before);
        chooser.answers.at(2)(file.fileName());
        QVERIFY2(status->text().contains(UiText::tr("Image is invalid or exceeds 120 megapixels.")),
                 qPrintable(status->text()));
    }
    void file_chooser_save_area_suggests_a_name_and_saves_when_answered_later() {
        VisualSearchHost host;
        auto *overlay = openVisualSearch();
        drag(overlay, {{10, 10}, {90, 70}});
        ChooserRecorder chooser;
        QTest::keySequence(overlay, QKeySequence::Save);
        QCOMPARE(chooser.requests.size(), 1);
        QCOMPARE(chooser.parents.first(), overlay);
        const auto request = chooser.requests.first();
        QVERIFY(request.save);
        QCOMPARE(request.title, UiText::tr("Save selected area"));
        QCOMPARE(request.folder,
                 QStandardPaths::writableLocation(QStandardPaths::PicturesLocation));
        QVERIFY2(QRegularExpression(R"(^Ranslator \d{4}-\d\d-\d\d \d\d\.\d\d\.\d\d\.png$)")
                     .match(request.name)
                     .hasMatch(),
                 qPrintable(request.name));
        QCOMPARE(request.filters.first().patterns, QStringList({"*.png", "*.jpg", "*.webp"}));
        // Cancelled: the overlay and its selection stay; nothing is written.
        chooser.answers.first()(QString());
        QCOMPARE(VisualSearch::overlay(), overlay);
        QVERIFY(!host.statuses.contains(UiText::tr("Image saved.")));
        // Answered later: the area is saved then.
        QTest::keySequence(overlay, QKeySequence::Save);
        const auto target = host.directory.filePath("later.png");
        chooser.answers.at(1)(target);
        QCOMPARE(QImage(target).size(), QSize(80, 60));
        QCOMPARE(host.statuses.last(), UiText::tr("Image saved."));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        // A name without an extension (from a portal dialog that adds none) is saved as PNG.
        overlay = openVisualSearch();
        drag(overlay, {{10, 10}, {90, 70}});
        QTest::keySequence(overlay, QKeySequence::Save);
        const auto plain = host.directory.filePath("no-extension");
        chooser.answers.last()(plain);
        QCOMPARE(QImageReader(plain).format(), QByteArray("png"));
        QCOMPARE(host.statuses.last(), UiText::tr("Image saved."));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        // An answer that arrives after the overlay closed is dropped.
        overlay = openVisualSearch();
        drag(overlay, {{10, 10}, {90, 70}});
        QTest::keySequence(overlay, QKeySequence::Save);
        const auto pending = chooser.answers.last();
        closeVisualSearch();
        pending(host.directory.filePath("gone.png"));
        QVERIFY(!QFile::exists(host.directory.filePath("gone.png")));
    }
    void file_chooser_model_choice_fills_the_model_field() {
        QWidget page;
        auto *form = new QFormLayout(&page);
        QList<std::function<void(QJsonObject &)>> collectors;
        Modes::SettingsPage rows;
        rows.addWidget = [form](QWidget *widget) { form->addRow(widget); };
        rows.addField = [form](const QString &title, QWidget *field) {
            form->addRow(title, field);
        };
        rows.setRowVisible = [form](QWidget *field, bool visible) {
            form->setRowVisible(field, visible);
        };
        rows.heading = [](const QString &text) { return new QLabel(text); };
        rows.help = [](const QString &text) { return new QLabel(text); };
        rows.collectors = &collectors;
        const auto previous = Modes::host();
        auto restore = qScopeGuard([previous] { Modes::setHost(previous); });
        Modes::Host host;
        host.send = [](QJsonObject) {};
        Modes::setHost(host);
        Modes::addSettings(rows, QJsonObject{});
        page.show();
        auto *engine = page.findChild<QComboBox *>("dictateEngine");
        engine->setCurrentIndex(engine->findData("whisper-cpp"));
        auto *browse = page.findChild<QPushButton *>("dictateModelBrowse");
        auto *model = page.findChild<QLineEdit *>("dictateModel");
        QVERIFY(browse && model && model->text().isEmpty());
        ChooserRecorder chooser;
        browse->click();
        QCOMPARE(chooser.requests.size(), 1);
        QVERIFY(chooser.parents.first()->isAncestorOf(browse));
        const auto request = chooser.requests.first();
        QVERIFY(!request.save);
        QCOMPARE(request.title, UiText::tr("Choose a whisper.cpp model"));
        QCOMPARE(request.filters.size(), 2);
        QCOMPARE(request.filters.at(0).name, UiText::tr("ggml models"));
        QCOMPARE(request.filters.at(0).patterns, QStringList{"*.bin"});
        QCOMPARE(request.filters.at(1).name, UiText::tr("All files"));
        QCOMPARE(request.filters.at(1).patterns, QStringList{"*"});
        QCOMPARE(request.folder, QDir::home().filePath(".local/share/voxtype/models"));
        chooser.answers.first()(QString());
        QVERIFY(model->text().isEmpty());
        browse->click();
        chooser.answers.at(1)("/synthetic/models/ggml-base.bin");
        QCOMPARE(model->text(), QString("/synthetic/models/ggml-base.bin"));
        // The next choice starts next to the chosen model.
        browse->click();
        QCOMPARE(chooser.requests.at(2).folder, QString("/synthetic/models"));
        chooser.answers.at(2)(QString());
        QCOMPARE(model->text(), QString("/synthetic/models/ggml-base.bin"));
    }
    // ==== End of file chooser tests ==============================================================

    void network_settings_page_saves_proxy_and_tests_connection() {
        auto config = defaults();
        Window window(config, true);
        named(&window, "Open settings")->click();
        auto *dialog = window.findChild<QDialog *>();
        QVERIFY(dialog != nullptr);
        named(dialog, "Network")->click();
        auto shown = [dialog](QWidget *w) { return w->isVisibleTo(dialog); };
        auto *mode = dialog->findChild<QComboBox *>("networkProxyMode");
        auto *url = dialog->findChild<QLineEdit *>("networkProxyUrl");
        auto *user = dialog->findChild<QLineEdit *>("networkProxyUser");
        auto *pwField = dialog->findChild<QWidget *>("networkProxyPasswordField");
        auto *pw = dialog->findChild<QLineEdit *>("networkProxyPassword");
        auto *noProxy = dialog->findChild<QLineEdit *>("networkNoProxy");
        auto *testBtn = dialog->findChild<QPushButton *>("networkTestButton");
        auto *testStatus = dialog->findChild<QLabel *>("networkTestStatus");
        QVERIFY(mode && url && user && pwField && pw && noProxy && testBtn && testStatus);
        // Default mode is system: manual fields hidden, bypass list visible.
        QCOMPARE(mode->currentData().toString(), QString("system"));
        QVERIFY(!shown(url) && !shown(user) && !shown(pwField) && shown(noProxy));
        // None mode hides bypass list too.
        mode->setCurrentIndex(mode->findData("none"));
        QVERIFY(!shown(url) && !shown(noProxy));
        // Manual mode shows URL, credentials, and bypass list.
        mode->setCurrentIndex(mode->findData("manual"));
        QVERIFY(shown(url) && shown(user) && shown(pwField) && shown(noProxy));
        url->setText("socks5://127.0.0.1:7891");
        user->setText("proxyuser");
        pw->setText("top-secret-pw");
        QCOMPARE(pw->echoMode(), QLineEdit::Password);

        // Test connection sends network_test with override password and shows results.
        testBtn->click();
        QCOMPARE(sent["type"].toString(), QString("network_test"));
        QCOMPARE(sent["network"].toObject()["proxy_url"].toString(),
                 QString("socks5://127.0.0.1:7891"));
        QCOMPARE(sent["network"].toObject()["proxy_password"].toString(), QString());
        QCOMPARE(sent["proxy_password_override"].toString(), QString("top-secret-pw"));
        window.receive(
            {{"type", "network_test_result"},
             {"id", sent["id"]},
             {"ok", true},
             {"results", QJsonArray{QJsonObject{{"name", "Google Translate"},
                                                {"ok", true},
                                                {"ms", 42},
                                                {"detail", "Reachable via proxy (42 ms)"}}}}});
        QVERIFY(testBtn->isEnabled());
        QVERIFY(testStatus->text().contains("Google Translate"));
        QVERIFY(testStatus->text().contains("42 ms"));

        // Save sends proxy password ONLY in secret_updates, never inside config.network.
        named(dialog, "Save")->click();
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        const auto savedNet = sent["config"].toObject()["network"].toObject();
        QCOMPARE(savedNet["proxy_mode"].toString(), QString("manual"));
        QCOMPARE(savedNet["proxy_url"].toString(), QString("socks5://127.0.0.1:7891"));
        QCOMPARE(savedNet["proxy_password"].toString(), QString());
        const auto updates = sent["secret_updates"].toObject();
        QCOMPARE(updates["network/proxy_password"].toObject()["action"].toString(), QString("set"));
        QCOMPARE(updates["network/proxy_password"].toObject()["value"].toString(),
                 QString("top-secret-pw"));

        auto ack = sent["config"].toObject();
        auto ackNet = ack["network"].toObject();
        ackNet["proxy_password_storage"] = "keyring";
        ack["network"] = ackNet;
        window.receive({{"type", "config_saved"}, {"config", ack}});
        QVERIFY(pw->text().isEmpty());
        QVERIFY(dialog->findChild<QLabel *>("networkProxyPasswordStatus")
                    ->text()
                    .contains("keyring", Qt::CaseInsensitive));
        // Qt application proxy was updated to SOCKS5 on 127.0.0.1:7891.
        QCOMPARE(QNetworkProxy::applicationProxy().type(), QNetworkProxy::Socks5Proxy);
        QCOMPARE(QNetworkProxy::applicationProxy().hostName(), QString("127.0.0.1"));
        QCOMPARE(QNetworkProxy::applicationProxy().port(), quint16(7891));
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::DefaultProxy));
        dialog->close();
    }
    void update_notifications_show_banner_dialog_skip_and_settings_controls() {
        QList<QUrl> opened;
        const auto previousOpen = openExternalUrl;
        const auto restoreOpen = qScopeGuard([previousOpen] { openExternalUrl = previousOpen; });
        openExternalUrl = [&opened](const QUrl &url) {
            opened << url;
            return true;
        };

        auto cfg = defaults();
        cfg["_app_version"] = "0.3.0-beta.1";
        cfg["_install_kind"] = "appimage";
        cfg["check_updates"] = true;
        Window window(cfg, true);
        auto *banner = window.findChild<QPushButton *>("updateBanner");
        QVERIFY(banner && !banner->isVisible());

        // Up to date: no banner on main window.
        window.receive({{"type", "update_status"},
                        {"state", "up_to_date"},
                        {"current", "0.3.0-beta.1"},
                        {"manual", false}});
        QVERIFY(!banner->isVisible());

        // Foreign release URL is rejected by UI too.
        window.receive({{"type", "update_status"},
                        {"state", "available"},
                        {"current", "0.3.0-beta.1"},
                        {"latest", "9.9.9"},
                        {"url", "https://evil.example/releases/v9.9.9"},
                        {"notes", "Bad"},
                        {"manual", false}});
        QVERIFY(!banner->isVisible());

        // Valid update shows quiet pill and opens What's New dialog with plain-text notes.
        const QString releaseUrl =
            "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.1";
        window.receive({{"type", "update_status"},
                        {"state", "available"},
                        {"current", "0.3.0-beta.1"},
                        {"latest", "0.3.1"},
                        {"url", releaseUrl},
                        {"notes", "Added proxy support and secure keyring storage."},
                        {"manual", false}});
        QVERIFY(banner->isVisibleTo(&window));
        QCOMPARE(banner->text(), UiText::tr("Update %1 available").arg("0.3.1"));

        banner->click();
        QPointer<QDialog> dlg = window.findChild<QDialog *>("updateDialog");
        QVERIFY(dlg && dlg->isVisible());
        QCOMPARE(dlg->findChild<QLabel *>("updateDialogHeading")->text(),
                 UiText::tr("Ranslator %1 → %2").arg("0.3.0-beta.1", "0.3.1"));
        QCOMPARE(dlg->findChild<QPlainTextEdit *>("updateDialogNotes")->toPlainText(),
                 QString("Added proxy support and secure keyring storage."));
        QVERIFY(dlg->findChild<QLabel *>("updateDialogInstallHint")->text().contains("GitHub"));

        dlg->findChild<QPushButton *>("updateOpenRelease")->click();
        QCOMPARE(opened, QList<QUrl>{QUrl(releaseUrl)});

        // Skipping suppresses the version and closes the dialog.
        dlg->findChild<QPushButton *>("updateSkipVersion")->click();
        QCOMPARE(sent["type"].toString(), QString("update_skip"));
        QCOMPARE(sent["version"].toString(), QString("0.3.1"));
        QVERIFY(!banner->isVisible());
        QTRY_VERIFY(!dlg);

        // Settings → Startup → Updates controls & manual check.
        QPointer<QDialog> settings = openSettingsDialog(window);
        QVERIFY(settings);
        auto *startupNav = named(settings, UiText::tr("Startup"));
        QVERIFY(startupNav);
        startupNav->click();
        auto *toggle = settings->findChild<QCheckBox *>("checkUpdatesToggle");
        auto *checkBtn = settings->findChild<QPushButton *>("settingsUpdateCheck");
        auto *statusLbl = settings->findChild<QLabel *>("settingsUpdateStatus");
        QVERIFY(toggle && checkBtn && statusLbl);
        QVERIFY(toggle->isChecked());
        QVERIFY(statusLbl->text().contains("0.3.0-beta.1"));

        checkBtn->click();
        QCOMPARE(sent["type"].toString(), QString("update_check"));
        window.receive({{"type", "update_status"},
                        {"state", "error"},
                        {"current", "0.3.0-beta.1"},
                        {"manual", true},
                        {"error", "Could not check for updates right now."}});
        QVERIFY(checkBtn->isEnabled());
        QCOMPARE(statusLbl->text(), QString("Could not check for updates right now."));
        QVERIFY(!banner->isVisible());

        // Turning off automatic update checks saves check_updates = false.
        toggle->setChecked(false);
        named(settings, "Save")->click();
        QCOMPARE(sent["type"].toString(), QString("save_config"));
        QCOMPARE(sent["config"].toObject()["check_updates"].toBool(true), false);
        QVERIFY(!sent["config"].toObject().contains("_app_version"));
        QVERIFY(!sent["config"].toObject().contains("_install_kind"));
        settings->close();

        // Package-manager installation shows package-manager guidance in the update dialog.
        auto pmCfg = defaults();
        pmCfg["_app_version"] = "0.3.0";
        pmCfg["_install_kind"] = "package_manager";
        Window pmWindow(pmCfg, true);
        pmWindow.receive({{"type", "update_status"},
                          {"state", "available"},
                          {"current", "0.3.0"},
                          {"latest", "0.3.1"},
                          {"url", releaseUrl},
                          {"notes", "Bug fixes"},
                          {"manual", false}});
        pmWindow.findChild<QPushButton *>("updateBanner")->click();
        QPointer<QDialog> pmDlg = pmWindow.findChild<QDialog *>("updateDialog");
        QVERIFY(pmDlg);
        QVERIFY(pmDlg->findChild<QLabel *>("updateDialogInstallHint")
                    ->text()
                    .contains("package manager", Qt::CaseInsensitive));
        pmDlg->close();
    }

    // ==== Readable windows ======================================================================
    // Twice a window came out black with dark text: a plain QDialog (the update window, the
    // file chooser) has no background of its own under the app's style sheet, and the
    // compositor shows the pixels it leaves transparent as black. These checks look at what
    // reaches the screen, in both themes.
  private:
    // What the compositor shows of `window`: a glass window over the preview backdrop, any other
    // window as it paints itself on black.
    static QImage onScreen(QWidget *window) {
        if (window->testAttribute(Qt::WA_TranslucentBackground))
            return Design::preview(window).convertToFormat(QImage::Format_ARGB32);
        const auto painted = window->grab().toImage();
        QImage image(painted.size(), QImage::Format_ARGB32);
        image.setDevicePixelRatio(painted.devicePixelRatio());
        image.fill(Qt::black);
        QPainter painter(&image);
        painter.drawImage(QPoint(), painted);
        return image;
    }
    static double relativeLuminance(const QColor &c) {
        const auto linear = [](double v) {
            return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
        };
        return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
    }
    // Every visible label and text view of `window` is readable against what is drawn behind
    // it (the median of its area, which is mostly background), and the window has the theme's
    // brightness. Secondary text may be softer than body text, never faint.
    static void verifyReadable(QWidget *window, bool dark, const QString &name) {
        const auto image = onScreen(window);
        if (qEnvironmentVariableIsSet("RANSLATOR_TEST_SHOTS"))
            image.save(QDir(qEnvironmentVariable("RANSLATOR_TEST_SHOTS"))
                           .filePath(name + (dark ? "-dark.png" : "-light.png")));
        const qreal scale = image.devicePixelRatio();
        const auto backgroundAt = [&](QRect area) {
            QList<double> values;
            const QRect pixels(QPoint(qRound(area.left() * scale), qRound(area.top() * scale)),
                               QPoint(qRound((area.right() + 1) * scale) - 1,
                                      qRound((area.bottom() + 1) * scale) - 1));
            for (int y = qMax(0, pixels.top()); y <= qMin(image.height() - 1, pixels.bottom()); ++y)
                for (int x = qMax(0, pixels.left()); x <= qMin(image.width() - 1, pixels.right());
                     ++x)
                    values << relativeLuminance(QColor(image.pixel(x, y)));
            std::sort(values.begin(), values.end());
            return values.isEmpty() ? -1.0 : values[values.size() / 2];
        };
        // The window body, inside its rounded corners and edge.
        const double body = backgroundAt(window->rect().adjusted(24, 24, -24, -24));
        QVERIFY2(dark ? body < .2 : body > .45,
                 qPrintable(QString("%1: body luminance %2 in the %3 theme")
                                .arg(name)
                                .arg(body)
                                .arg(dark ? "dark" : "light")));
        int checked = 0;
        for (auto *widget : window->findChildren<QWidget *>()) {
            if (!widget->isVisibleTo(window) || widget->window() != window)
                continue;
            QWidget *area = widget;
            auto role = widget->foregroundRole();
            if (auto *text = qobject_cast<QLabel *>(widget)) {
                if (text->text().trimmed().isEmpty() || !text->pixmap().isNull())
                    continue;
            } else if (auto *view = qobject_cast<QPlainTextEdit *>(widget)) {
                if (view->toPlainText().isEmpty())
                    continue;
                area = view->viewport();
                role = QPalette::Text;
            } else {
                continue;
            }
            const auto ink = widget->palette().color(QPalette::Active, role);
            const double behind = backgroundAt(QRect(area->mapTo(window, QPoint()), area->size()));
            const double ratio = (qMax(behind, relativeLuminance(ink)) + .05) /
                                 (qMin(behind, relativeLuminance(ink)) + .05);
            const bool secondary = widget->objectName() == "muted" ||
                                   widget->objectName() == "eyebrow" ||
                                   widget->property("muted").toBool();
            // The theme's secondary text is soft on purpose (2.9:1 on the welcome card's rows in
            // the dark theme); dark text on black is about 1:1.
            QVERIFY2(ratio >= (secondary ? 2.5 : 4.5),
                     qPrintable(QString("%1: \"%2\" (%3) has contrast %4 in the %5 theme")
                                    .arg(name, widget->objectName(),
                                         qobject_cast<QLabel *>(widget)
                                             ? qobject_cast<QLabel *>(widget)->text().left(40)
                                             : QString("text view"))
                                    .arg(ratio, 0, 'f', 2)
                                    .arg(dark ? "dark" : "light")));
            ++checked;
        }
        QVERIFY2(checked >= 2, qPrintable(name + ": no text was checked"));
    }

  private slots:
    // The update window is a glass card like the welcome and Settings, readable in both themes,
    // with Markdown tables and lists already turned into lines by the core.
    void update_window_is_a_readable_glass_card_in_both_themes() {
        auto restore = qScopeGuard([] { Design::configure(defaults()); });
        const QString releaseUrl =
            "https://github.com/ayovu/ranslator-screen-translator/releases/tag/v0.3.0-beta.4";
        const QString notes =
            "Fixes Search screen area in the AppImage: image search results now show in the "
            "panel inside Ranslator.\n\nWhere it was tested\n\nArch Linux, KDE Plasma, Wayland — "
            "Developed and tested here\nmacOS — Not launched\n\nWhat's new\n• Qt WebEngine in "
            "the AppImage\n• Open in browser where Chromium has no sandbox";
        for (const bool dark : {false, true}) {
            auto cfg = defaults();
            cfg["appearance"] = dark ? "dark" : "light";
            cfg["_app_version"] = "0.3.0-beta.3";
            cfg["_install_kind"] = "appimage";
            Design::configure(cfg);
            Window window(cfg, true);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            window.receive({{"type", "update_status"},
                            {"state", "available"},
                            {"current", "0.3.0-beta.3"},
                            {"latest", "0.3.0-beta.4"},
                            {"url", releaseUrl},
                            {"notes", notes},
                            {"manual", false}});
            window.findChild<QPushButton *>("updateBanner")->click();
            QPointer<QDialog> dialog = window.findChild<QDialog *>("updateDialog");
            QVERIFY(dialog);
            QVERIFY(QTest::qWaitForWindowExposed(dialog));
            QVERIFY(dynamic_cast<GlassDialog *>(dialog.data()));
            QVERIFY(dialog->testAttribute(Qt::WA_TranslucentBackground));
            QCOMPARE(dialog->findChild<QPlainTextEdit *>("updateDialogNotes")->toPlainText(),
                     notes);
            QVERIFY(dialog->findChild<QWidget *>("updateDialogNotesCard"));
            verifyReadable(dialog, dark, "update-window");
            if (QTest::currentTestFailed())
                return;
            // The × in the corner closes it, like Close and Escape.
            dialog->findChild<QPushButton *>("updateDialogClose")->click();
            QTRY_VERIFY(!dialog);
        }
    }
    // The welcome card and Settings, the other cards Ranslator opens, in both themes.
    void welcome_and_settings_are_readable_in_both_themes() {
        auto restore = qScopeGuard([] { Design::configure(defaults()); });
        for (const bool dark : {false, true}) {
            auto cfg = defaults();
            cfg["appearance"] = dark ? "dark" : "light";
            cfg["welcome_shown"] = false;
            Design::configure(cfg);
            Window window(cfg, true);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            window.showWelcome();
            auto *welcome = window.findChild<QDialog *>("welcome");
            QVERIFY(welcome);
            welcome->show();
            QVERIFY(QTest::qWaitForWindowExposed(welcome));
            verifyReadable(welcome, dark, "welcome");
            if (QTest::currentTestFailed())
                return;
            welcome->close();
            QPointer<QDialog> settings = openSettingsDialog(window);
            QVERIFY(settings);
            QVERIFY(QTest::qWaitForWindowExposed(settings));
            verifyReadable(settings, dark, "settings");
            if (QTest::currentTestFailed())
                return;
            settings->close();
        }
    }
    // ranslator --update-preview: the window for the latest release opens on demand, even for the
    // running version; the update state (banner, Settings) stays, and Skip only closes it.
    void update_preview_opens_the_window_without_changing_the_update_state() {
        auto cfg = defaults();
        cfg["_app_version"] = "0.3.0-beta.3";
        Window window(cfg, true);
        auto *banner = window.findChild<QPushButton *>("updateBanner");
        QVERIFY(banner && !banner->isVisible());
        sent = {};
        window.receive({{"type", "update_status"},
                        {"preview", true},
                        {"state", "available"},
                        {"current", "0.3.0-beta.3"},
                        {"latest", "0.3.0-beta.3"},
                        {"url", "https://github.com/ayovu/ranslator-screen-translator/releases/"
                                "tag/v0.3.0-beta.3"},
                        {"notes", "Arch — Tested"},
                        {"manual", true}});
        QPointer<QDialog> dialog = window.findChild<QDialog *>("updateDialog");
        QVERIFY(dialog && dialog->isVisible());
        QVERIFY(dialog->property("preview").toBool());
        QVERIFY(!banner->isVisible());
        QCOMPARE(dialog->findChild<QLabel *>("updateDialogHeading")->text(),
                 UiText::tr("Ranslator %1").arg("0.3.0-beta.3"));
        QVERIFY(!dialog->findChildren<QLabel *>("eyebrow").isEmpty());
        QCOMPARE(dialog->findChildren<QLabel *>("eyebrow").first()->text(),
                 UiText::tr("UPDATE WINDOW PREVIEW"));
        dialog->findChild<QPushButton *>("updateSkipVersion")->click();
        QTRY_VERIFY(!dialog);
        QVERIFY(sent.isEmpty());
        QVERIFY(!banner->isVisible());
    }
};
QTEST_MAIN(UiTests)
#include "ui.moc"
