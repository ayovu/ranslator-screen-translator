#include "design.hpp"
#ifdef Q_OS_LINUX
#include "appearance_linux.hpp"
#endif
#ifdef Q_OS_MACOS
#include "macos.hpp"
#endif
#include <cmath>
#include <cstdio>
#ifdef HAVE_KWINDOWSYSTEM
#include <KWindowEffects>
#endif

static void initializeResources() { Q_INIT_RESOURCE(resources); }
namespace {
// Opt-in rendering diagnostics for compositor-specific regressions. Never record
// widget text, images, configuration, input events, or provider responses.
class RenderTrace : public QObject {
    int remaining = 800;
    void record(QWidget *widget, const char *event) {
        if (remaining-- <= 0)
            return;
        const auto palette = widget->palette();
        const auto *handle = widget->window()->windowHandle();
        QString line;
        QDebug(&line).noquote() << "ranslator-render" << event << widget->metaObject()->className()
                                << widget->objectName() << widget->geometry() << "visible"
                                << widget->isVisible() << "fill" << widget->autoFillBackground()
                                << "styled" << widget->testAttribute(Qt::WA_StyledBackground)
                                << "opaque" << widget->testAttribute(Qt::WA_OpaquePaintEvent)
                                << "no-system" << widget->testAttribute(Qt::WA_NoSystemBackground)
                                << "tinted" << widget->testAttribute(Qt::WA_TintedBackground)
                                << "native" << widget->testAttribute(Qt::WA_NativeWindow)
                                << "window-color"
                                << palette.color(QPalette::Window).name(QColor::HexArgb)
                                << "base-color"
                                << palette.color(QPalette::Base).name(QColor::HexArgb) << "effect"
                                << (widget->graphicsEffect()
                                        ? widget->graphicsEffect()->metaObject()->className()
                                        : "none")
                                << "dpr" << widget->devicePixelRatioF() << "alpha-buffer"
                                << (handle ? handle->format().alphaBufferSize() : -1);
        const auto bytes = line.toUtf8();
        std::fwrite(bytes.constData(), 1, bytes.size(), stderr);
        std::fputc('\n', stderr);
    }
    void tree(QWidget *widget, const char *event) {
        record(widget, event);
        for (auto *child : widget->findChildren<QWidget *>())
            if (child->window() == widget)
                record(child, event);
    }
    bool eventFilter(QObject *object, QEvent *event) override {
        auto *widget = qobject_cast<QWidget *>(object);
        if (remaining <= 0 || !widget || !widget->window()->property("glassWindow").toBool())
            return false;
        if (widget->isWindow() && event->type() == QEvent::Show) {
            QTimer::singleShot(250, widget, [this, widget] {
                if (widget->isVisible())
                    tree(widget, "shown");
            });
        } else if (widget->isWindow() && event->type() == QEvent::Hide) {
            record(widget, "hidden");
        } else if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange) {
            record(widget, event->type() == QEvent::PaletteChange ? "palette" : "style");
        }
        return false;
    }

  public:
    explicit RenderTrace(QObject *parent) : QObject(parent) {
        std::fprintf(stderr, "ranslator-render enabled Qt=%s platform=%s\n", qVersion(),
                     qPrintable(QGuiApplication::platformName()));
    }
};
} // namespace
namespace Design {
static Theme current;
static bool systemDark = false;
static QColor systemAccent{"#487ff2"};
static QString systemFontFamily;
static QJsonObject lastConfig;
static bool configured = false, applyingStyle = false;
#ifdef Q_OS_LINUX
static NativeLinux::AppearanceSettings *desktopSettings = nullptr;
#endif
Theme &theme() { return current; }

QColor Theme::onAccent() const {
    const auto linear = [](double v) {
        return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
    };
    const double luminance = .2126 * linear(accent.redF()) + .7152 * linear(accent.greenF()) +
                             .0722 * linear(accent.blueF());
    // Choose the higher contrast foreground, including very light desktop accent colors.
    return (luminance + .05) / .05 > 1.05 / (luminance + .05) ? QColor(Qt::black)
                                                              : QColor(Qt::white);
}

static QColor paletteAccent(const QPalette &palette) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    auto color = palette.color(QPalette::Active, QPalette::Accent);
#else
    auto color = palette.color(QPalette::Active, QPalette::Highlight);
#endif
    return color.isValid() && color.alpha() > 0 ? color : QColor("#487ff2");
}

static void finishFades(QWidget *root) {
    auto widgets = root->findChildren<QWidget *>();
    widgets.prepend(root);
    for (auto *widget : widgets)
        if (auto *effect = widget->graphicsEffect();
            effect && effect->objectName() == "ranslatorFade")
            widget->setGraphicsEffect(nullptr);
}

class PaletteObserver final : public QObject {
    bool eventFilter(QObject *object, QEvent *event) override {
        if (object == qApp && event->type() == QEvent::ApplicationPaletteChange && !applyingStyle) {
            const auto palette = qApp->palette();
            systemDark = palette.color(QPalette::Window).lightness() < 128;
            systemAccent = paletteAccent(palette);
            if (configured) {
                configure(lastConfig);
                // A new desktop palette can leave opaque Base/Window fills on existing
                // viewports even when our derived theme is unchanged; re-apply the sheet.
                applyingStyle = true;
                qApp->setStyleSheet(qApp->styleSheet());
                applyingStyle = false;
            }
        }
        return false;
    }

  public:
    using QObject::QObject;
};

// Scrolling a long form must not change a combo box, spin box or slider that passes under the
// pointer. Such a control takes the wheel only after a click or Tab gave it keyboard focus;
// until then the wheel scrolls the page around it. Controls outside a scrolling page (the
// translator's own pickers, overlay toolbars) keep the wheel as before.
class WheelGuard final : public QObject {
    // The control that a click or Tab focused, and so may take the wheel.
    QPointer<QWidget> chosen;
    static bool takesWheel(const QWidget *widget) {
        if (qobject_cast<const QScrollBar *>(widget))
            return false;
        return qobject_cast<const QComboBox *>(widget) ||
               qobject_cast<const QAbstractSpinBox *>(widget) ||
               qobject_cast<const QAbstractSlider *>(widget) ||
               qobject_cast<const QTabBar *>(widget);
    }
    // The value control `widget` belongs to (itself, or a part such as a spin box's text),
    // within its own window: a combo box's popup list is not the combo box.
    static QWidget *control(QWidget *widget) {
        for (; widget; widget = widget->parentWidget()) {
            if (takesWheel(widget))
                return widget;
            if (widget->isWindow())
                break;
        }
        return nullptr;
    }
    bool eventFilter(QObject *object, QEvent *event) override {
        auto *widget = qobject_cast<QWidget *>(object);
        if (!widget)
            return false;
        switch (event->type()) {
        case QEvent::Polish:
            // Qt focuses a WheelFocus control on the wheel before any filter sees the event;
            // StrongFocus leaves focusing to a click or Tab.
            if (takesWheel(widget) && widget->focusPolicy() == Qt::WheelFocus)
                widget->setFocusPolicy(Qt::StrongFocus);
            return false;
        case QEvent::FocusIn: {
            const auto reason = static_cast<QFocusEvent *>(event)->reason();
            // A combo box's popup returns focus with PopupFocusReason: it stays chosen.
            if (reason == Qt::PopupFocusReason || widget->window()->windowType() == Qt::Popup)
                return false;
            const bool deliberate =
                reason == Qt::MouseFocusReason || reason == Qt::TabFocusReason ||
                reason == Qt::BacktabFocusReason || reason == Qt::ShortcutFocusReason;
            chosen = deliberate ? control(widget) : nullptr;
            return false;
        }
        case QEvent::Wheel:
            break;
        default:
            return false;
        }
        auto *target = control(widget);
        if (!target)
            return false;
        const auto *focus = QApplication::focusWidget();
        if (chosen == target && focus && (focus == target || target->isAncestorOf(focus)))
            return false;
        // The page: the nearest scroll area around the control that can scroll.
        QAbstractScrollArea *page = nullptr;
        bool inPage = false;
        for (auto *parent = target->parentWidget(); parent && !page;
             parent = parent->isWindow() ? nullptr : parent->parentWidget()) {
            if (auto *area = qobject_cast<QAbstractScrollArea *>(parent)) {
                inPage = true;
                const auto *bar = area->verticalScrollBar();
                if (bar && bar->maximum() > bar->minimum())
                    page = area;
            }
        }
        if (!inPage)
            return false;
        // Inside a page that cannot scroll, the wheel does nothing rather than change a value.
        if (page) {
            const auto *wheel = static_cast<QWheelEvent *>(event);
            auto *viewport = page->viewport();
            QWheelEvent scroll(viewport->mapFromGlobal(wheel->globalPosition()),
                               wheel->globalPosition(), wheel->pixelDelta(), wheel->angleDelta(),
                               wheel->buttons(), wheel->modifiers(), wheel->phase(),
                               wheel->inverted(), wheel->source(), wheel->pointingDevice());
            QCoreApplication::sendEvent(viewport, &scroll);
        }
        return true;
    }

  public:
    using QObject::QObject;
};

QFont textFont(QFont font, const QString &language) {
    const auto code = language.toLower().replace('_', '-');
    if (macStyle) {
        // San Francisco, with the Han variant each language expects; Core Text covers the rest.
        const auto han = code == "ja" || code.startsWith("ja-")   ? "Hiragino Sans"
                         : code == "ko" || code.startsWith("ko-") ? "Apple SD Gothic Neo"
                         : code == "zh-tw" || code == "zh-hk" || code.startsWith("zh-hant")
                             ? "PingFang TC"
                             : "PingFang SC";
        font.setFamilies({QFontDatabase::systemFont(QFontDatabase::GeneralFont).family(), han});
        return font;
    }
    const auto cjk = code == "ja" || code.startsWith("ja-")   ? "Noto Sans CJK JP"
                     : code == "ko" || code.startsWith("ko-") ? "Noto Sans CJK KR"
                     : code == "zh-tw" || code == "zh-hk" || code.startsWith("zh-hant")
                         ? "Noto Sans CJK TC"
                         : "Noto Sans CJK SC";
    QStringList families{
        systemFontFamily,   "Inter Variable",    "Noto Sans Arabic", "Noto Sans Devanagari",
        "Noto Sans Hebrew", "Noto Sans Bengali", "Noto Sans Thai",   cjk};
    families.removeAll(QString());
    families.removeDuplicates();
    font.setFamilies(families);
    return font;
}

void initialize() {
    initializeResources();
    systemDark = qApp->palette().color(QPalette::Window).lightness() < 128;
    systemAccent = paletteAccent(qApp->palette());
    systemFontFamily = QFontDatabase::systemFont(QFontDatabase::GeneralFont).family();
    // These controls are drawn by our own material/style sheet. Keep the underlying style
    // deterministic: desktop theme plugins must not add opaque native control backgrounds.
    qApp->setStyle(QStyleFactory::create("Fusion"));
    if (qEnvironmentVariableIntValue("RANSLATOR_RENDER_TRACE") == 1)
        qApp->installEventFilter(new RenderTrace(qApp));
    QFontDatabase::addApplicationFont(":/design/InterVariable.ttf");
    for (const auto &name : QDir(":/design/fonts").entryList({"*.ttf", "*.ttc"}, QDir::Files))
        QFontDatabase::addApplicationFont(":/design/fonts/" + name);
    QFont font = textFont(QFont("Inter Variable"));
    font.setPixelSize(13);
    qApp->setFont(font);
    qApp->installEventFilter(new PaletteObserver(qApp));
    qApp->installEventFilter(new WheelGuard(qApp));
#ifdef Q_OS_LINUX
    if (QGuiApplication::platformName() != "offscreen" &&
        QGuiApplication::platformName() != "minimal") {
        desktopSettings = new NativeLinux::AppearanceSettings(qApp);
        QObject::connect(desktopSettings, &NativeLinux::AppearanceSettings::changed, qApp, [] {
            if (configured)
                configure(lastConfig);
        });
    }
#endif
}

void configure(const QJsonObject &config) {
    lastConfig = config;
    auto preferredDark = systemDark;
    auto accent = systemAccent;
    bool motion = config["reduce_motion"].toBool();
    bool opaque = config["reduce_transparency"].toBool();
    bool highContrast = false;
#ifdef Q_OS_LINUX
    if (desktopSettings) {
        const auto &desktop = desktopSettings->appearance();
        preferredDark = desktop.dark.value_or(systemDark);
        if (desktop.accent.isValid())
            accent = desktop.accent;
        motion = motion || desktop.reducedMotion;
        highContrast = desktop.highContrast;
        opaque = opaque || highContrast;
    }
#endif
    const auto appearance = config["appearance"].toString("system");
    const bool dark = appearance == "dark" || (appearance == "system" && preferredDark);
#ifdef Q_OS_MACOS
    motion = motion || NativeMac::reduceMotion();
    opaque = opaque || NativeMac::reduceTransparency();
    accent = NativeMac::accentColor(dark);
#endif
    if (configured && current.dark == dark && current.reducedMotion == motion &&
        current.reducedTransparency == opaque && current.accent == accent &&
        current.highContrast == highContrast)
        return;
    current.dark = dark;
    current.reducedMotion = motion;
    current.reducedTransparency = opaque;
    current.highContrast = highContrast;
    current.accent = accent;
    configured = true;
    applyingStyle = true;
    const QString ink = current.ink().name(), muted = current.secondary().name();
    const QString field = current.dark ? "rgba(255,255,255,10)" : "rgba(255,255,255,110)";
    const QString edge = current.dark ? "rgba(255,255,255,26)" : "rgba(255,255,255,160)";
    const QString popup = current.dark ? "#1d2431" : "#f3f6fb";
    // Do not combine QApplication::setPalette with style sheets. Reapplying an opaque
    // Window/Base palette to existing translucent children can leave rectangular fills.
    QString sheet = QString(R"(
      QWidget { color: %1; background: transparent; font-size: 14px; selection-color: white; }
      QLabel { background: transparent; border: none; }
      QMessageBox { background: %5; }
      QLabel#heading { font-size: 26px; font-weight: 600; letter-spacing: -0.7px; }
      QLabel#sectionHeading { font-size: 16px; font-weight: 600; letter-spacing: -0.2px; padding-top: 14px; }
      QLabel#updateDialogHeading { font-size: 20px; font-weight: 600; letter-spacing: -0.4px; }
      QLabel#brand { font-size: 17px; font-weight: 600; letter-spacing: -0.4px; }
      QLabel#muted, QLabel#status, QLabel[muted="true"] { color: %2; font-size: 12px; }
      QLabel#rowTitle { font-size: 14px; font-weight: 600; }
      QLabel#keycap { color: %1; background: %3; border: 1px solid %4; border-radius: 7px; padding: 4px 9px; font-size: 12px; font-weight: 600; }
      QLabel#keycap[unset="true"] { color: %2; font-weight: 400; }
      QFrame#welcomeRule { background: %4; border: none; }
      QLabel#eyebrow { color: %2; font-size: 10px; font-weight: 600; letter-spacing: 1.5px; }
      QLabel#error { color: #d65c75; font-size: 12px; }
      QLabel#fieldLabel { font-size: 13px; font-weight: 500; }
      QLabel#provider { color: %2; font-size: 11px; }
      QLabel#characterCount { color: %2; font-size: 11px; }
      QPlainTextEdit { background: transparent; border: none; font-size: 14px; padding: 0; selection-background-color: #487ff2; }
      QPlainTextEdit#quickTranslation { font-size: 18px; }
      QPlainTextEdit#translation { font-size: 23px; }
      QPlainTextEdit#translation[long="true"] { font-size: 16px; }
      QPlainTextEdit[stale="true"] { color: %2; }
      QComboBox, QLineEdit, QSpinBox { background: %3; border: 1px solid %4; border-radius: 10px; padding: 9px 11px; selection-background-color: #487ff2; }
      QSpinBox QLineEdit { background: transparent; border: none; padding: 0 0 0 10px; }
      QSpinBox { min-height: 22px; padding: 8px 40px 8px 12px; }
      QSpinBox::up-button, QSpinBox::down-button { subcontrol-origin: border; width: 30px; height: 18px; background: transparent; border: none; border-radius: 6px; margin-right: 5px; }
      QSpinBox::up-button { subcontrol-position: top right; margin-top: 4px; }
      QSpinBox::down-button { subcontrol-position: bottom right; margin-bottom: 4px; }
      QSpinBox::up-button:hover, QSpinBox::down-button:hover { background: rgba(110,145,205,40); }
      QSpinBox::up-arrow { image: url(:/design/chevron-up.svg); width: 10px; height: 6px; }
      QSpinBox::down-arrow { image: url(:/design/chevron.svg); width: 10px; height: 6px; }
      QSlider::groove:horizontal { height: 4px; background: rgba(125,145,175,50); border-radius: 2px; }
      QSlider::sub-page:horizontal { background: #729afa; border-radius: 2px; }
      QSlider::handle:horizontal { width: 18px; margin: -7px 0; background: #f0f5ff; border: 1px solid rgba(125,145,175,80); border-radius: 9px; }
      QComboBox:focus, QLineEdit:focus, QSpinBox:focus { border: 1px solid #729afa; }
      QComboBox::drop-down { border: none; width: 25px; }
      QComboBox::down-arrow { image: url(:/design/chevron.svg); width: 10px; height: 8px; }
      QComboBox QAbstractItemView, QMenu { background: %5; color: %1; border: 1px solid %4; border-radius: 10px; padding: 6px; selection-background-color: #487ff2; outline: 0; }
      QComboBox QAbstractItemView::item { min-height: 24px; padding: 4px 10px; border-radius: 6px; }
      QComboBox QAbstractItemView::item:selected { background: rgba(70,125,235,105); color: %1; }
      QComboBox#language, QComboBox[compactLanguage="true"] { background: transparent; border: none; padding: 7px 18px 7px 6px; font-size: 13px; font-weight: 500; }
      QComboBox#language QLineEdit, QComboBox[compactLanguage="true"] QLineEdit { background: transparent; border: none; padding: 0; }
      QComboBox#language:focus, QComboBox[compactLanguage="true"]:focus { background: %3; border-radius: 14px; }
      QScrollArea, QScrollArea > QWidget > QWidget, QStackedWidget { background: transparent; border: none; }
      QScrollBar:vertical { background: transparent; width: 5px; margin: 4px 0; }
      QScrollBar::handle:vertical { background: rgba(128,144,170,100); border-radius: 2px; min-height: 24px; }
      QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
      QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
      QCheckBox { background: transparent; spacing: 10px; padding: 6px 0; }
      QCheckBox::indicator { width: 18px; height: 18px; border: 1px solid rgba(125,145,175,150); border-radius: 6px; background: %3; }
      QCheckBox::indicator:checked { background: #487ff2; border-color: #487ff2; image: url(:/design/check.svg); }
      QProgressBar { border: none; background: rgba(100,130,190,25); border-radius: 2px; }
      QProgressBar::chunk { background: #6c99ff; border-radius: 2px; }
      QPushButton { border: 1px solid %4; border-radius: 12px; background: %3; padding: 9px 16px; }
      QPushButton:hover { background: rgba(125,155,215,28); }
      QPushButton:default { background: #487ff2; color: white; border: none; }
      QToolTip { background: %5; color: %1; border: 1px solid %4; padding: 7px; }
    )")
                        .arg(ink, muted, field, edge, popup);
    {
        // Shared type scale and control geometry, with the desktop's accent color.
        const QString accent = current.accent.name();
        const QString controlField = current.dark ? "rgba(255,255,255,14)" : "rgba(255,255,255,96)";
        const QString controlEdge = current.highContrast ? current.ink().name()
                                    : current.dark       ? "rgba(255,255,255,22)"
                                                         : "rgba(0,0,0,26)";
        const QString onAccent = current.onAccent().name();
        const QString check =
            current.onAccent() == QColor(Qt::black) ? "check-dark.svg" : "check.svg";
        const QString menuSurface = current.dark ? "#2a2a2e" : "#fbfbfd";
        sheet += QString(R"(
      QWidget { font-size: 13px; selection-background-color: %1; selection-color: %5; }
      QLabel#heading { font-size: 22px; font-weight: 700; letter-spacing: -0.4px; }
      QLabel#brand { font-size: 15px; font-weight: 600; letter-spacing: -0.2px; }
      QLabel#eyebrow { font-size: 10px; font-weight: 600; letter-spacing: 0.8px; }
      QLabel#fieldLabel { font-size: 13px; font-weight: 500; }
      QPlainTextEdit { font-size: 14px; selection-background-color: %1; }
      QPlainTextEdit#quickTranslation { font-size: 17px; }
      QPlainTextEdit#translation { font-size: 21px; }
      QPlainTextEdit#translation[long="true"] { font-size: 16px; }
      QComboBox, QLineEdit, QSpinBox { background: %2; border: 1px solid %3; border-radius: 8px; padding: 7px 10px; selection-background-color: %1; }
      QSpinBox { padding: 6px 40px 6px 10px; }
      QComboBox:focus, QLineEdit:focus, QSpinBox:focus { border: 1px solid %1; }
      QComboBox QAbstractItemView, QMenu { background: %4; border: 1px solid %3; border-radius: 10px; padding: 5px; selection-background-color: %1; }
      QComboBox QAbstractItemView::item { min-height: 22px; padding: 3px 9px; border-radius: 5px; }
      QComboBox QAbstractItemView::item:selected { background: %1; color: %5; }
      QCheckBox::indicator { width: 16px; height: 16px; border: 1px solid %3; border-radius: 4px; background: %2; }
      QCheckBox::indicator:checked { background: %1; border-color: %1; image: url(:/design/%6); }
      QProgressBar { background: %2; border-radius: 1px; }
      QProgressBar::chunk { background: %1; border-radius: 1px; }
      QSlider::sub-page:horizontal { background: %1; }
      QPushButton:default { background: %1; color: %5; }
      QToolTip { background: %4; border: 1px solid %3; border-radius: 6px; padding: 5px 7px; }
      QComboBox[compactLanguage="true"] { padding: 6px 14px 6px 3px; }
      QPushButton#targetChip { font-size: 12px; padding: 4px 12px; }
      QComboBox[compactLanguage="true"]::drop-down { width: 14px; }
      QLabel#translationError { color: %7; font-size: 14px; }
    )")
                     .arg(accent, controlField, controlEdge, menuSurface, onAccent, check,
                          current.highContrast ? current.ink().name()
                          : current.dark       ? QStringLiteral("#ff8a9b")
                                               : QStringLiteral("#c62f48"));
    }
    qApp->setStyleSheet(sheet);
    for (auto *widget : qApp->topLevelWidgets()) {
        if (motion)
            finishFades(widget);
        if (widget->property("glassWindow").toBool())
            applyBackdrop(widget);
        widget->update();
    }
    applyingStyle = false;
}

static qreal springProgress(qreal t) {
    // Underdamped spring, damping 0.86: settles with a barely visible 1% overshoot.
    constexpr qreal zeta = 0.86, omega = 13;
    const qreal damped = omega * std::sqrt(1 - zeta * zeta);
    const auto at = [&](qreal x) {
        return 1 - std::exp(-zeta * omega * x) *
                       (std::cos(damped * x) + zeta * omega / damped * std::sin(damped * x));
    };
    return at(t) / at(1);
}
QEasingCurve spring() {
    QEasingCurve curve;
    curve.setCustomType(springProgress);
    return curve;
}

static QPainterPath rounded(QRectF rect, double radius) {
    QPainterPath path;
    path.addRoundedRect(rect, radius, radius);
    return path;
}

// A maximized or full-screen window has no shadow canvas and no rounded corners: the glass
// meets the screen edges.
static bool edgeToEdge(const QWidget *widget) {
    return widget->isMaximized() || widget->isFullScreen() ||
           widget->property("edgeToEdge").toBool();
}
static QRectF glassBody(const QWidget *widget) {
    const qreal inset = edgeToEdge(widget) ? 0 : windowInset;
    return QRectF(widget->rect()).adjusted(inset, inset, -inset, -inset);
}
static qreal glassRadius(const QWidget *widget) { return edgeToEdge(widget) ? 0 : windowRadius; }

void applyBackdrop(QWidget *widget) {
    if (!widget->windowHandle())
        return;
    bool available = false;
#ifdef Q_OS_MACOS
    available = NativeMac::applyBackdrop(widget, !current.reducedTransparency, current.dark,
                                         windowInset, windowRadius);
#endif
#ifdef HAVE_KWINDOWSYSTEM
    available = QGuiApplication::platformName() != "offscreen" &&
                KWindowEffects::isEffectAvailable(KWindowEffects::BlurBehind);
    const QRegion region(
        rounded(glassBody(widget), glassRadius(widget)).toFillPolygon().toPolygon());
    KWindowEffects::enableBlurBehind(widget->windowHandle(),
                                     available && !current.reducedTransparency, region);
    if (KWindowEffects::isEffectAvailable(KWindowEffects::BackgroundContrast))
        KWindowEffects::enableBackgroundContrast(widget->windowHandle(), false);
#endif
    current.blur = available;
    widget->setProperty("desktopBlur", available);
    widget->update();
}

// A deterministic, code-drawn backdrop used only by the explicit design preview renderer.
void paintPreviewBackdrop(QPainter &p, QRectF r) {
    QLinearGradient sky(r.topLeft(), r.bottomRight());
    sky.setColorAt(0, QColor("#8bafe0"));
    sky.setColorAt(.47, QColor("#d6b9cf"));
    sky.setColorAt(1, QColor("#f1d3b6"));
    p.fillRect(r, sky);
    for (int i = 0; i < 4; ++i) {
        QPainterPath hill;
        const qreal y = r.top() + r.height() * (.34 + i * .15);
        hill.moveTo(r.left() - 100, r.bottom() + 100);
        hill.lineTo(r.left() - 100, y + 140);
        hill.cubicTo(r.left() + r.width() * .35, y - 260 + i * 30, r.left() + r.width() * .58,
                     y + 240, r.right() + 100, y - 80);
        hill.lineTo(r.right() + 100, r.bottom() + 100);
        hill.closeSubpath();
        QLinearGradient gradient(r.topLeft(), r.bottomLeft());
        gradient.setColorAt(0, QColor(92 + i * 14, 115 + i * 8, 179 + i * 7, 120));
        gradient.setColorAt(1, QColor(48 + i * 21, 78 + i * 15, 137 + i * 17, 220));
        p.fillPath(hill, gradient);
    }
}

// Paints the synthetic blurred backdrop the preview renderer stands in for desktop blur.
static void paintPreviewMaterial(QPainter &p, QRectF body) {
    QImage sample(192, 216, QImage::Format_ARGB32_Premultiplied);
    sample.fill(Qt::transparent);
    QPainter backdrop(&sample);
    paintPreviewBackdrop(backdrop, sample.rect());
    backdrop.end();
    QGraphicsScene scene;
    auto *item = scene.addPixmap(QPixmap::fromImage(sample));
    auto *blur = new QGraphicsBlurEffect;
    blur->setBlurRadius(16);
    blur->setBlurHints(QGraphicsBlurEffect::QualityHint);
    item->setGraphicsEffect(blur);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    scene.render(&p, body, sample.rect(), Qt::IgnoreAspectRatio);
}

// AppKit or the Linux compositor supplies blur; the shared painter adds the tint,
// thin edges and a shadow that follows the visible body. Without blur the tint is opaque.
static void paintGlassWindow(QWidget *widget, QPainter &p) {
    const QRectF body = glassBody(widget);
    const qreal windowRadius = glassRadius(widget);
    const bool preview = widget->property("designPreview").toBool();
    // A soft shadow that follows the rounded body and stays inside the transparent canvas: its
    // widest ring reaches 14 px out plus a 4 px drop, under the 20 px inset on every side. It is
    // clipped to the outside so it never darkens the glass.
    QPainterPath outside;
    outside.addRect(QRectF(widget->rect()));
    outside = outside.subtracted(rounded(body, windowRadius));
    p.save();
    p.setClipPath(outside);
    p.setPen(Qt::NoPen);
    for (int i = 14; i > 0; --i) {
        p.setBrush(QColor(0, 0, 0, current.dark ? 6 : 4));
        p.drawRoundedRect(body.adjusted(-i, -i * .6, i, i).translated(0, 4), windowRadius + i,
                          windowRadius + i);
    }
    p.restore();
    const auto path = rounded(body, windowRadius);
    const bool glass =
        !current.reducedTransparency && (widget->property("desktopBlur").toBool() || preview);
    p.save();
    p.setClipPath(path);
    if (preview && glass)
        paintPreviewMaterial(p, body);
    // Without blur the body is a little darker than the white text panes, so they stay distinct.
    QColor tint = current.dark ? QColor(22, 22, 26)
                  : glass      ? QColor(248, 248, 250)
                               : QColor(238, 238, 242);
    if (glass)
        tint.setAlpha(current.dark ? 182 : (macStyle ? 150 : 196));
    p.fillPath(path, tint);
    p.restore();
    p.setBrush(Qt::NoBrush);
    // Outer hairline separates the window from any background; the inner one catches light from
    // above, as Liquid Glass and vibrant windows do.
    p.setPen(QPen(QColor(0, 0, 0, current.dark ? 140 : 34), 1));
    p.drawPath(path);
    QLinearGradient light(body.topLeft(), body.bottomLeft());
    light.setColorAt(0, QColor(255, 255, 255, current.dark ? 52 : 190));
    light.setColorAt(.35, QColor(255, 255, 255, current.dark ? 14 : 70));
    light.setColorAt(1, QColor(255, 255, 255, current.dark ? 10 : 40));
    p.setPen(QPen(light, 1));
    p.drawPath(rounded(body.adjusted(1, 1, -1, -1), std::max<qreal>(0, windowRadius - 1)));
}

void paintWindow(QWidget *widget) {
    QPainter p(widget);
    // Repaints must replace the old translucent material, including when the platform
    // reuses a populated backing buffer. SourceOver alone darkens each damaged child
    // rectangle on successive paints. Qt's system clip limits this clear to the damage.
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.fillRect(widget->rect(), Qt::transparent);
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);
    p.setRenderHint(QPainter::Antialiasing);
    paintGlassWindow(widget, p);
}

// Two arcs of one circle with arrowheads on the tangent, symmetric under a half turn: the
// "continuous" glyph. `start`/`end` are degrees, counter-clockwise from three o'clock.
static void drawCycleArrow(QPainter &p, QColor color, qreal start, qreal end) {
    const QPointF center(12, 12);
    const qreal radius = 7.5;
    const QRectF circle(center - QPointF(radius, radius), QSizeF(2 * radius, 2 * radius));
    QPainterPath arc;
    arc.arcMoveTo(circle, start);
    arc.arcTo(circle, start, end - start);
    p.drawPath(arc);
    // Clockwise travel on screen (decreasing angle) has tangent (sin θ, cos θ) in y-down space.
    const qreal theta = qDegreesToRadians(end);
    const QPointF tip = center + radius * QPointF(std::cos(theta), -std::sin(theta));
    const QPointF tangent(std::sin(theta), std::cos(theta)),
        normal(std::cos(theta), -std::sin(theta));
    QPainterPath head;
    head.moveTo(tip + tangent * 2.4);
    head.lineTo(tip - tangent * 1.6 + normal * 2.7);
    head.lineTo(tip - tangent * 1.6 - normal * 2.7);
    head.closeSubpath();
    p.save();
    p.setBrush(color);
    p.setPen(QPen(color, 1.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(head);
    p.restore();
}

#ifdef Q_OS_MACOS
// SF Symbols for each glyph name: the native icon language, drawn by AppKit in any color.
static QString symbolName(const QString &glyph) {
    static const QHash<QString, QString> names{{"close", "xmark"},
                                               {"expand", "arrow.up.left.and.arrow.down.right"},
                                               {"collapse", "arrow.down.right.and.arrow.up.left"},
                                               {"maximize", "plus.rectangle"},
                                               {"restore", "rectangle.on.rectangle"},
                                               {"copy", "doc.on.doc"},
                                               {"arrow", "arrow.right"},
                                               {"swap", "arrow.left.arrow.right"},
                                               {"scan", "text.viewfinder"},
                                               {"select", "cursorarrow"},
                                               {"loop", "arrow.triangle.2.circlepath"},
                                               {"settings", "slider.horizontal.3"},
                                               {"spark", "character.bubble"},
                                               {"language", "globe"},
                                               {"keyboard", "keyboard"},
                                               {"appearance", "circle.lefthalf.filled"},
                                               {"pin", "pin"},
                                               {"speak", "speaker.wave.2"},
                                               {"stop", "stop.fill"},
                                               {"check", "checkmark"},
                                               {"power", "power"},
                                               {"select-all", "selection.pin.in.out"},
                                               {"window", "macwindow"},
                                               {"search", "magnifyingglass"},
                                               {"zoom-in", "plus.magnifyingglass"},
                                               {"zoom-out", "minus.magnifyingglass"},
                                               {"screen", "display"},
                                               {"more", "ellipsis"},
                                               {"history", "clock.arrow.circlepath"},
                                               {"star", "star"},
                                               {"starred", "star.fill"},
                                               {"trash", "trash"},
                                               {"back", "chevron.backward"},
                                               {"browser", "arrow.up.forward.square"},
                                               {"network", "network"},
                                               {"notice", "exclamationmark.circle"}};
    return names.value(glyph);
}
static bool drawSymbol(QPainter &p, const QString &glyph, QRectF rect, QColor color) {
    const auto name = symbolName(glyph);
    if (name.isEmpty())
        return false;
    const qreal scale = p.device() ? p.device()->devicePixelRatioF() : 2;
    const qreal points = rect.height() * .78;
    // Hover animations repaint every frame; render each symbol, size and color once.
    static QHash<QString, QImage> cache;
    const auto key = QString("%1|%2|%3|%4").arg(name).arg(points).arg(color.rgba()).arg(scale);
    auto image = cache.value(key);
    if (image.isNull()) {
        image = NativeMac::symbol(name, points, color, scale);
        if (image.isNull())
            return false;
        if (cache.size() > 256)
            cache.clear();
        cache.insert(key, image);
    }
    QSizeF size = image.deviceIndependentSize();
    if (size.width() > rect.width())
        size *= rect.width() / size.width();
    p.save();
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.drawImage(QRectF(rect.center() - QPointF(size.width(), size.height()) / 2, size), image);
    p.restore();
    return true;
}
#endif

#ifdef Q_OS_LINUX
static bool drawDesktopSymbol(QPainter &p, const QString &glyph, QRectF rect, QColor color) {
    // Prefer monochrome desktop symbols, then ordinary theme icons. The drawn glyph below
    // remains available in minimal desktops and portable bundles without an icon theme.
    static const QHash<QString, QStringList> names{
        {"close", {"window-close-symbolic", "window-close"}},
        {"expand", {"view-fullscreen-symbolic", "view-fullscreen"}},
        {"collapse", {"view-restore-symbolic", "view-restore"}},
        {"maximize", {"window-maximize-symbolic", "window-maximize"}},
        {"restore", {"window-restore-symbolic", "window-restore"}},
        {"copy", {"edit-copy-symbolic", "edit-copy"}},
        {"arrow", {"go-next-symbolic", "go-next"}},
        {"swap", {"document-swap-symbolic", "document-swap"}},
        {"select", {"edit-select-symbolic", "edit-select"}},
        {"loop", {"view-refresh-symbolic", "view-refresh"}},
        {"settings", {"preferences-system-symbolic", "configure"}},
        {"spark", {"accessories-dictionary-symbolic", "accessories-dictionary"}},
        {"keyboard", {"input-keyboard-symbolic", "input-keyboard"}},
        {"pin", {"view-pin-symbolic", "window-pin"}},
        {"speak", {"audio-volume-high-symbolic", "audio-volume-high"}},
        {"stop", {"media-playback-stop-symbolic", "media-playback-stop"}},
        {"check", {"object-select-symbolic", "dialog-ok"}},
        {"power", {"system-shutdown-symbolic", "system-shutdown"}},
        {"select-all", {"edit-select-all-symbolic", "edit-select-all"}},
        {"window", {"window-symbolic", "window"}},
        {"search", {"edit-find-symbolic", "edit-find"}},
        {"zoom-in", {"zoom-in-symbolic", "zoom-in"}},
        {"zoom-out", {"zoom-out-symbolic", "zoom-out"}},
        {"history", {"document-open-recent-symbolic", "document-open-recent"}},
        {"star", {"non-starred-symbolic", "non-starred"}},
        {"starred", {"starred-symbolic", "starred"}},
        {"trash", {"user-trash-symbolic", "edit-delete"}},
        {"back", {"go-previous-symbolic", "go-previous"}},
        {"network", {"network-workgroup-symbolic", "preferences-system-network-symbolic"}},
        {"browser", {"external-link-symbolic", "web-browser-symbolic"}}};
    // Keep our language and appearance outlines: KDE can resolve even a "-symbolic"
    // request to a colored tile whose alpha mask loses its detail when tinted.
    for (const auto &name : names.value(glyph)) {
        const auto icon = QIcon::fromTheme(name);
        if (icon.isNull())
            continue;
        const qreal scale = p.device() ? p.device()->devicePixelRatioF() : 1;
        // Request physical pixels explicitly: some theme engines return a low-resolution
        // raster for the device-ratio overload. The painter already scales the destination.
        auto pixmap = icon.pixmap((rect.size() * scale).toSize());
        if (pixmap.isNull())
            continue;
        pixmap.setDevicePixelRatio(1);
        QPainter tint(&pixmap);
        tint.setCompositionMode(QPainter::CompositionMode_SourceIn);
        tint.fillRect(pixmap.rect(), color);
        tint.end();
        p.save();
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawPixmap(rect, pixmap, QRectF(pixmap.rect()));
        p.restore();
        return true;
    }
    return false;
}
#endif

void drawGlyph(QPainter &p, const QString &name, QRectF rect, QColor color, bool native) {
#ifdef Q_OS_MACOS
    if (native && drawSymbol(p, name, rect, color))
        return;
#elif defined(Q_OS_LINUX)
    if (native && drawDesktopSymbol(p, name, rect, color))
        return;
#else
    Q_UNUSED(native);
#endif
    p.save();
    p.translate(rect.topLeft());
    p.scale(rect.width() / 24, rect.height() / 24);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(color, 1.65, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    if (name == "close") {
        p.drawLine(QPointF(7, 7), QPointF(17, 17));
        p.drawLine(QPointF(17, 7), QPointF(7, 17));
    } else if (name == "expand") {
        // Full screen: one arrow out to opposite corners.
        p.drawLine(QPointF(5, 19), QPointF(19, 5));
        p.drawLine(QPointF(11, 5), QPointF(19, 5));
        p.drawLine(QPointF(19, 5), QPointF(19, 13));
        p.drawLine(QPointF(5, 11), QPointF(5, 19));
        p.drawLine(QPointF(5, 19), QPointF(13, 19));
    } else if (name == "collapse") {
        // Back from full screen: two arrows in from the corners.
        p.drawLine(QPointF(19.5, 4.5), QPointF(13.5, 10.5));
        p.drawLine(QPointF(13.5, 5.5), QPointF(13.5, 10.5));
        p.drawLine(QPointF(13.5, 10.5), QPointF(18.5, 10.5));
        p.drawLine(QPointF(4.5, 19.5), QPointF(10.5, 13.5));
        p.drawLine(QPointF(5.5, 13.5), QPointF(10.5, 13.5));
        p.drawLine(QPointF(10.5, 13.5), QPointF(10.5, 18.5));
    } else if (name == "maximize") {
        // One window filling the frame: maximize.
        p.drawRoundedRect(QRectF(5, 5, 14, 14), 2.5, 2.5);
    } else if (name == "restore") {
        // Two overlapping windows: back to the previous size.
        p.drawRoundedRect(QRectF(5, 9, 10, 10), 2.2, 2.2);
        QPainterPath back;
        back.moveTo(9, 6.5);
        back.quadTo(9, 5, 10.5, 5);
        back.lineTo(17.5, 5);
        back.quadTo(19, 5, 19, 6.5);
        back.lineTo(19, 13.5);
        back.quadTo(19, 15, 17.5, 15);
        p.drawPath(back);
    } else if (name == "copy") {
        p.drawRoundedRect(QRectF(8, 8, 12, 13), 3, 3);
        QPainterPath a;
        a.moveTo(15, 4);
        a.lineTo(7, 4);
        a.quadTo(4, 4, 4, 7);
        a.lineTo(4, 15);
        p.drawPath(a);
    } else if (name == "arrow") {
        p.drawLine(QPointF(5, 12), QPointF(19, 12));
        p.drawLine(QPointF(14, 7), QPointF(19, 12));
        p.drawLine(QPointF(14, 17), QPointF(19, 12));
    } else if (name == "swap") {
        p.drawLine(QPointF(4, 8), QPointF(20, 8));
        p.drawLine(QPointF(16, 4), QPointF(20, 8));
        p.drawLine(QPointF(16, 12), QPointF(20, 8));
        p.drawLine(QPointF(20, 16), QPointF(4, 16));
        p.drawLine(QPointF(8, 12), QPointF(4, 16));
        p.drawLine(QPointF(8, 20), QPointF(4, 16));
    } else if (name == "scan") {
        for (int i = 0; i < 4; ++i) {
            p.save();
            p.translate(12, 12);
            p.rotate(i * 90);
            QPainterPath a;
            a.moveTo(-8, -3);
            a.lineTo(-8, -6);
            a.quadTo(-8, -8, -6, -8);
            a.lineTo(-3, -8);
            p.drawPath(a);
            p.restore();
        }
        p.drawLine(QPointF(7, 10), QPointF(17, 10));
        p.drawLine(QPointF(7, 14), QPointF(14, 14));
    } else if (name == "select") {
        QPainterPath a;
        a.moveTo(6, 3);
        a.lineTo(6, 19);
        a.lineTo(10, 15);
        a.lineTo(13, 21);
        a.lineTo(16, 19.5);
        a.lineTo(13, 13.5);
        a.lineTo(19, 13);
        a.closeSubpath();
        p.drawPath(a);
    } else if (name == "loop") {
        // Upper arc runs clockwise from the left over the top; the lower arc is its half turn.
        drawCycleArrow(p, color, 168, 16);
        drawCycleArrow(p, color, 348, 196);
    } else if (name == "power") {
        // A ring open at the top, clockwise from one o'clock to eleven, with the bar through
        // the opening.
        QPainterPath ring;
        const QRectF circle(4.5, 5, 15, 15);
        ring.arcMoveTo(circle, 62);
        ring.arcTo(circle, 62, -304);
        p.drawPath(ring);
        p.drawLine(QPointF(12, 3), QPointF(12, 11.5));
    } else if (name == "settings") {
        p.drawLine(QPointF(4, 7), QPointF(20, 7));
        p.drawLine(QPointF(4, 17), QPointF(20, 17));
        p.setBrush(color);
        p.drawEllipse(QPointF(9, 7), 2.5, 2.5);
        p.drawEllipse(QPointF(15, 17), 2.5, 2.5);
    } else if (name == "spark") {
        QPainterPath a;
        a.moveTo(12, 2);
        a.quadTo(13, 10, 21, 12);
        a.quadTo(13, 14, 12, 22);
        a.quadTo(10, 14, 2, 12);
        a.quadTo(10, 10, 12, 2);
        p.drawPath(a);
    } else if (name == "language") {
        p.drawEllipse(QRectF(3, 3, 18, 18));
        p.drawEllipse(QRectF(8, 3, 8, 18));
        p.drawLine(QPointF(3, 12), QPointF(21, 12));
    } else if (name == "keyboard") {
        p.drawRoundedRect(QRectF(2, 5, 20, 14), 3, 3);
        for (int x = 6; x <= 18; x += 4)
            p.drawPoint(x, 9);
        p.drawLine(QPointF(7, 15), QPointF(17, 15));
    } else if (name == "appearance") {
        p.drawEllipse(QRectF(3, 3, 18, 18));
        QPainterPath a;
        a.moveTo(12, 3);
        a.arcTo(QRectF(3, 3, 18, 18), 90, -180);
        a.closeSubpath();
        p.fillPath(a, color);
    } else if (name == "pin") {
        QPainterPath a;
        a.moveTo(8, 3);
        a.lineTo(16, 3);
        a.lineTo(15, 10);
        a.lineTo(19, 14);
        a.lineTo(5, 14);
        a.lineTo(9, 10);
        a.closeSubpath();
        p.drawPath(a);
        p.drawLine(QPointF(12, 14), QPointF(12, 21));
    } else if (name == "speak") {
        QPainterPath a;
        a.moveTo(4, 9.5);
        a.lineTo(7.5, 9.5);
        a.lineTo(12, 5.5);
        a.lineTo(12, 18.5);
        a.lineTo(7.5, 14.5);
        a.lineTo(4, 14.5);
        a.closeSubpath();
        p.drawPath(a);
        p.drawArc(QRectF(10, 8, 6, 8), -50 * 16, 100 * 16);
        p.drawArc(QRectF(10, 4.5, 10, 15), -50 * 16, 100 * 16);
    } else if (name == "stop") {
        p.drawRoundedRect(QRectF(7, 7, 10, 10), 2.2, 2.2);
    } else if (name == "check") {
        p.drawLine(QPointF(5, 12.5), QPointF(10, 17.5));
        p.drawLine(QPointF(10, 17.5), QPointF(19, 7));
    } else if (name == "select-all") {
        // A dashed selection frame around a solid block of content.
        QPen dashed = p.pen();
        dashed.setCapStyle(Qt::FlatCap);
        dashed.setDashPattern({2.2, 1.6});
        p.setPen(dashed);
        p.drawRoundedRect(QRectF(3.5, 3.5, 17, 17), 3.5, 3.5);
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawRoundedRect(QRectF(8, 8, 8, 8), 1.6, 1.6);
    } else if (name == "window") {
        // Open in the translator: an application window with its title bar.
        p.drawRoundedRect(QRectF(3.5, 4.5, 17, 15), 2.5, 2.5);
        p.drawLine(QPointF(3.5, 9), QPointF(20.5, 9));
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        for (const qreal x : {6.4, 9.2})
            p.drawEllipse(QPointF(x, 6.75), .9, .9);
    } else if (name == "search" || name == "zoom-in" || name == "zoom-out") {
        p.drawEllipse(QPointF(10.5, 10.5), 6.2, 6.2);
        p.drawLine(QPointF(15.2, 15.2), QPointF(20, 20));
        if (name != "search")
            p.drawLine(QPointF(7.8, 10.5), QPointF(13.2, 10.5));
        if (name == "zoom-in")
            p.drawLine(QPointF(10.5, 7.8), QPointF(10.5, 13.2));
    } else if (name == "screen") {
        // Translate screen: a display showing "A 文", the whole screen translated in place.
        p.drawRoundedRect(QRectF(2.5, 3.5, 19, 13.5), 2.5, 2.5);
        p.drawLine(QPointF(12, 17), QPointF(12, 20.5));
        p.drawLine(QPointF(8.5, 20.5), QPointF(15.5, 20.5));
        QPen thin = p.pen();
        thin.setWidthF(1.35);
        p.save();
        p.setPen(thin);
        p.drawPolyline(QPolygonF{QPointF(5.6, 13.6), QPointF(8, 6.6), QPointF(10.4, 13.6)});
        p.drawLine(QPointF(6.5, 11.2), QPointF(9.5, 11.2));
        p.drawLine(QPointF(15.8, 5.9), QPointF(15.8, 6.9));
        p.drawLine(QPointF(13.2, 7.8), QPointF(18.4, 7.8));
        p.drawLine(QPointF(14.1, 8.8), QPointF(18, 13.8));
        p.drawLine(QPointF(17.5, 8.8), QPointF(13.4, 13.8));
        p.restore();
    } else if (name == "snapshot") {
        // Snapshot: a text cursor in a dashed selection, picking text from a frozen screen.
        QPen dashed = p.pen();
        dashed.setCapStyle(Qt::FlatCap);
        dashed.setDashPattern({2.2, 1.6});
        p.save();
        p.setPen(dashed);
        p.drawRoundedRect(QRectF(3.5, 3.5, 17, 17), 3.5, 3.5);
        p.restore();
        p.drawLine(QPointF(12, 8), QPointF(12, 16));
        p.drawLine(QPointF(9.8, 7.5), QPointF(11, 7.5));
        p.drawLine(QPointF(13, 7.5), QPointF(14.2, 7.5));
        p.drawLine(QPointF(9.8, 16.5), QPointF(11, 16.5));
        p.drawLine(QPointF(13, 16.5), QPointF(14.2, 16.5));
    } else if (name == "search-area") {
        // Search screen area: a magnifier over a dashed selection.
        QPen dashed = p.pen();
        dashed.setCapStyle(Qt::FlatCap);
        dashed.setDashPattern({2.2, 1.6});
        p.save();
        p.setPen(dashed);
        p.drawRoundedRect(QRectF(3, 3, 15, 15), 3, 3);
        p.restore();
        p.drawEllipse(QPointF(11, 11), 3.9, 3.9);
        p.drawLine(QPointF(13.9, 13.9), QPointF(20.5, 20.5));
    } else if (name == "translate") {
        // "A" and "文": translation between scripts, the Translation settings page.
        p.drawPolyline(QPolygonF{QPointF(3, 19.5), QPointF(7.5, 6.5), QPointF(12, 19.5)});
        p.drawLine(QPointF(4.6, 15), QPointF(10.4, 15));
        p.drawLine(QPointF(17.25, 3.5), QPointF(17.25, 5.3));
        p.drawLine(QPointF(13, 6.8), QPointF(21.5, 6.8));
        p.drawLine(QPointF(14.6, 8.6), QPointF(21, 16.5));
        p.drawLine(QPointF(19.9, 8.6), QPointF(13.5, 16.5));
    } else if (name == "more" || name == "grip") {
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        if (name == "more")
            for (const qreal x : {6.0, 12.0, 18.0})
                p.drawEllipse(QPointF(x, 12), 1.7, 1.7);
        else
            for (const qreal x : {9.5, 14.5})
                for (const qreal y : {7.0, 12.0, 17.0})
                    p.drawEllipse(QPointF(x, y), 1.45, 1.45);
    } else if (name == "history") {
        // A clock face whose rim is open on the left, with an arrowhead turning it back.
        const QPointF center(12.5, 12);
        const qreal radius = 7.8;
        const QRectF circle(center - QPointF(radius, radius), QSizeF(2 * radius, 2 * radius));
        QPainterPath rim;
        rim.arcMoveTo(circle, 160);
        rim.arcTo(circle, 160, -300);
        p.drawPath(rim);
        const qreal theta = qDegreesToRadians(160.0);
        const QPointF tip = center + radius * QPointF(std::cos(theta), -std::sin(theta));
        // Counter-clockwise travel in y-down space has tangent (-sin θ, -cos θ).
        const QPointF tangent(-std::sin(theta), -std::cos(theta)),
            normal(std::cos(theta), -std::sin(theta));
        QPainterPath head;
        head.moveTo(tip + tangent * 2.4);
        head.lineTo(tip - tangent * 1.6 + normal * 2.7);
        head.lineTo(tip - tangent * 1.6 - normal * 2.7);
        head.closeSubpath();
        p.save();
        p.setBrush(color);
        p.setPen(QPen(color, 1.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(head);
        p.restore();
        p.drawLine(QPointF(12.5, 7.8), QPointF(12.5, 12));
        p.drawLine(QPointF(12.5, 12), QPointF(15.3, 13.8));
    } else if (name == "star" || name == "starred") {
        QPainterPath star;
        for (int i = 0; i < 10; ++i) {
            const qreal angle = qDegreesToRadians(-90 + i * 36.0);
            const qreal radius = i % 2 ? 3.9 : 8.6;
            const QPointF point(12 + radius * std::cos(angle), 12.6 + radius * std::sin(angle));
            i ? star.lineTo(point) : star.moveTo(point);
        }
        star.closeSubpath();
        if (name == "starred")
            p.setBrush(color);
        p.drawPath(star);
    } else if (name == "trash") {
        p.drawLine(QPointF(4.5, 7), QPointF(19.5, 7));
        p.drawLine(QPointF(9.5, 7), QPointF(10, 4.5));
        p.drawLine(QPointF(10, 4.5), QPointF(14, 4.5));
        p.drawLine(QPointF(14, 4.5), QPointF(14.5, 7));
        QPainterPath can;
        can.moveTo(6.5, 7);
        can.lineTo(7.5, 18.5);
        can.quadTo(7.7, 20, 9.2, 20);
        can.lineTo(14.8, 20);
        can.quadTo(16.3, 20, 16.5, 18.5);
        can.lineTo(17.5, 7);
        p.drawPath(can);
        p.drawLine(QPointF(10.3, 10.5), QPointF(10.5, 16.5));
        p.drawLine(QPointF(13.7, 10.5), QPointF(13.5, 16.5));
    } else if (name == "back") {
        p.drawLine(QPointF(19, 12), QPointF(5, 12));
        p.drawLine(QPointF(10.5, 6.5), QPointF(5, 12));
        p.drawLine(QPointF(10.5, 17.5), QPointF(5, 12));
    } else if (name == "browser") {
        // Open elsewhere: a box with an arrow leaving through its corner.
        QPainterPath box;
        box.moveTo(11, 5);
        box.lineTo(7.5, 5);
        box.quadTo(5, 5, 5, 7.5);
        box.lineTo(5, 16.5);
        box.quadTo(5, 19, 7.5, 19);
        box.lineTo(16.5, 19);
        box.quadTo(19, 19, 19, 16.5);
        box.lineTo(19, 13);
        p.drawPath(box);
        p.drawLine(QPointF(11, 13), QPointF(19, 5));
        p.drawLine(QPointF(14, 5), QPointF(19, 5));
        p.drawLine(QPointF(19, 5), QPointF(19, 10));
    } else if (name == "mic") {
        p.drawRoundedRect(QRectF(9, 3, 6, 11), 3, 3);
        p.drawArc(QRectF(5.5, 6, 13, 11), 200 * 16, 140 * 16);
        p.drawLine(QPointF(12, 17), QPointF(12, 21));
        p.drawLine(QPointF(9, 21), QPointF(15, 21));
    } else if (name == "modes") {
        // Four tiles: the optional ways to translate.
        for (const QPointF origin : {QPointF(4, 4), QPointF(13.5, 4), QPointF(4, 13.5)})
            p.drawRoundedRect(QRectF(origin, QSizeF(6.5, 6.5)), 1.8, 1.8);
        p.drawEllipse(QRectF(13.5, 13.5, 6.5, 6.5));
    } else if (name == "network") {
        // Connected globe/nodes: proxy and network routing settings.
        p.drawEllipse(QPointF(12, 12), 8.2, 8.2);
        p.drawEllipse(QPointF(12, 12), 3.6, 8.2);
        p.drawLine(QPointF(4.1, 9.2), QPointF(19.9, 9.2));
        p.drawLine(QPointF(4.1, 14.8), QPointF(19.9, 14.8));
    } else if (name == "qr") {
        // A QR code: its three corner squares and a few modules.
        for (const QPointF corner : {QPointF(4, 4), QPointF(14, 4), QPointF(4, 14)})
            p.drawRoundedRect(QRectF(corner, QSizeF(6, 6)), 1.2, 1.2);
        p.save();
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        for (const QPointF module : {QPointF(13.6, 13.6), QPointF(17.9, 13.6), QPointF(15.8, 15.8),
                                     QPointF(13.6, 18), QPointF(17.9, 18)})
            p.drawRect(QRectF(module, QSizeF(2.4, 2.4)));
        p.restore();
    } else if (name == "eye" || name == "eye-off") {
        // Show or hide a masked value.
        QPainterPath lids;
        lids.moveTo(3, 12);
        lids.quadTo(12, 1.5, 21, 12);
        lids.quadTo(12, 22.5, 3, 12);
        p.drawPath(lids);
        p.drawEllipse(QPointF(12, 12), 2.8, 2.8);
        if (name == "eye-off")
            p.drawLine(QPointF(5, 19.5), QPointF(19, 4.5));
    } else if (name == "notice") {
        // Something to look at: an exclamation mark in a ring.
        p.drawEllipse(QPointF(12, 12), 8.5, 8.5);
        p.drawLine(QPointF(12, 7.5), QPointF(12, 12.8));
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawEllipse(QPointF(12, 16.2), 1.1, 1.1);
    }
    p.restore();
}
QImage glyphSheet() {
    const QStringList names{
        "select",     "loop",     "snapshot", "screen",   "search-area", "mic",      "modes",
        "scan",       "arrow",    "swap",     "copy",     "close",       "expand",   "maximize",
        "restore",    "collapse", "settings", "spark",    "translate",   "language", "keyboard",
        "appearance", "power",    "pin",      "speak",    "stop",        "check",    "select-all",
        "window",     "search",   "zoom-in",  "zoom-out", "more",        "grip",     "history",
        "star",       "starred",  "trash",    "back",     "browser",     "network",  "notice",
        "qr",         "eye",      "eye-off"};
    const QList<int> sizes{16, 20, 24, 48};
    const int cell = 60, label = 96, scale = 2;
    const int columns = sizes.size() * 2;
    QImage sheet((label + columns * cell) * scale, 2 * names.size() * cell * scale,
                 QImage::Format_ARGB32_Premultiplied);
    sheet.setDevicePixelRatio(scale);
    QPainter p(&sheet);
    p.setRenderHint(QPainter::Antialiasing);
    for (int theme = 0; theme < 2; ++theme) {
        const bool dark = theme == 1;
        const QColor ink = dark ? QColor("#f5f5f7") : QColor("#1d1d1f");
        const int top = theme * names.size() * cell;
        p.fillRect(QRect(0, top, label + columns * cell, names.size() * cell),
                   dark ? QColor("#1e1e22") : QColor("#f5f5f7"));
        for (int row = 0; row < names.size(); ++row) {
            const int y = top + row * cell;
            p.setPen(dark ? QColor("#98989f") : QColor("#6e6e73"));
            p.drawText(QRect(10, y, label - 10, cell), Qt::AlignVCenter, names[row]);
            for (int column = 0; column < columns; ++column) {
                const int size = sizes[column % sizes.size()];
                const QRectF box(label + column * cell + (cell - size) / 2.0,
                                 y + (cell - size) / 2.0, size, size);
                drawGlyph(p, names[row], box, ink, column >= sizes.size());
            }
        }
    }
    return sheet;
}

QIcon icon(const QString &name) {
    QPixmap image(48, 48);
    image.fill(Qt::transparent);
    image.setDevicePixelRatio(2);
    QPainter p(&image);
    drawGlyph(p, name, QRectF(0, 0, 24, 24), current.ink());
    return QIcon(image);
}
void fadeIn(QWidget *widget) {
    if (current.reducedMotion || QGuiApplication::platformName() == "offscreen")
        return;
    auto *effect = new QGraphicsOpacityEffect(widget);
    effect->setObjectName("ranslatorFade");
    widget->setGraphicsEffect(effect);
    auto *animation = new QPropertyAnimation(effect, "opacity", effect);
    animation->setDuration(220);
    animation->setStartValue(0.0);
    animation->setEndValue(1.0);
    animation->setEasingCurve(QEasingCurve::OutCubic);
    QObject::connect(animation, &QPropertyAnimation::finished, widget,
                     [widget] { widget->setGraphicsEffect(nullptr); });
    animation->start();
}
QImage preview(QWidget *widget) {
    // Preview a settled surface, even if a visible Wayland window or settings page just faded
    // in. Rendering a widget with an opacity effect can otherwise produce an empty preview.
    finishFades(widget);
    widget->ensurePolished();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    if (widget->layout())
        widget->layout()->activate();
    widget->setProperty("designPreview", true);
    const auto scale = 1.5;
    QImage image(widget->size() * scale, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(scale);
    image.fill(Qt::transparent);
    QPainter p(&image);
    paintPreviewBackdrop(p, widget->rect());
    // paintWindow owns and clears its surface. Composite that surface over the preview
    // backdrop, just as a compositor does, rather than painting into the backdrop itself.
    QImage surface(image.size(), QImage::Format_ARGB32_Premultiplied);
    surface.setDevicePixelRatio(scale);
    surface.fill(Qt::transparent);
    widget->render(&surface);
    p.drawImage(QPoint(), surface);
    p.end();
    widget->setProperty("designPreview", false);
    return image;
}
} // namespace Design

GlassComboBox::GlassComboBox(QWidget *parent) : QComboBox(parent) {
    auto *list = new QListView;
    list->setItemDelegate(new QStyledItemDelegate(list));
    setView(list);
}

void GlassComboBox::fitNarrowSpace() {
    // About a dozen characters always show; the list still shows every choice.
    if (minimumContentsLength() == 0 || minimumContentsLength() > 12)
        setMinimumContentsLength(12);
    setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
}
void GlassComboBox::paintEvent(QPaintEvent *) {
    QStylePainter painter(this);
    painter.setPen(palette().color(QPalette::Text));
    QStyleOptionComboBox option;
    initStyleOption(&option);
    painter.drawComplexControl(QStyle::CC_ComboBox, option);
    if (currentIndex() < 0 && !placeholderText().isEmpty()) {
        option.palette.setBrush(QPalette::ButtonText, option.palette.placeholderText());
        option.currentText = placeholderText();
    }
    if (!option.editable) {
        auto field =
            style()->subControlRect(QStyle::CC_ComboBox, &option, QStyle::SC_ComboBoxEditField, this);
        if (!option.currentIcon.isNull())
            field.setLeft(field.left() + option.iconSize.width() + 4);
        option.currentText =
            fontMetrics().elidedText(option.currentText, Qt::ElideRight, field.width() - 2);
    }
    painter.drawControl(QStyle::CE_ComboBoxLabel, option);
}
void GlassComboBox::showPopup() {
    // The popup container is a separate native window. Styling only the item view
    // leaves its rectangular palette background visible around the rounded list.
    auto *popup = view()->window();
    popup->setAttribute(Qt::WA_TranslucentBackground);
    popup->setAutoFillBackground(false);
    popup->setObjectName("comboPopupContainer");
    popup->setStyleSheet(
        "QFrame#comboPopupContainer { background: transparent; border: none; padding: 0; }");
    view()->viewport()->setAutoFillBackground(false);
    QComboBox::showPopup();
    if (auto *frame = qobject_cast<QFrame *>(popup))
        frame->setFrameShape(QFrame::NoFrame);
}

GlassButton::GlassButton(const QString &text, QWidget *parent) : QPushButton(text, parent) {
    setCursor(Qt::PointingHandCursor);
    setMinimumHeight(36);
    setAttribute(Qt::WA_Hover);
    hoverAnimation.setDuration(150);
    hoverAnimation.setEasingCurve(QEasingCurve::OutCubic);
    connect(&hoverAnimation, &QVariantAnimation::valueChanged, this, [this](QVariant value) {
        hover = Design::theme().reducedMotion ? hoverAnimation.endValue().toReal() : value.toReal();
        if (Design::theme().reducedMotion)
            hoverAnimation.stop();
        update();
    });
    connect(this, &QPushButton::toggled, this, qOverload<>(&QWidget::update));
}
// Where there is no room for its text, a button with a glyph can be reduced to that (the
// "compact" property): it keeps its text for whoever sets it, and its accessible name.
static QString shownText(const QPushButton *button) {
    return button->property("compact").toBool() ? QString() : button->text();
}
QSize GlassButton::sizeHint() const {
    return QSize(fontMetrics().horizontalAdvance(shownText(this)) +
                     (property("glyph").toString().isEmpty() ? 32 : 60) +
                     (property("dropdown").toBool() ? 13 : 0),
                 40);
}
void GlassButton::fadeHover(qreal to) {
    hoverAnimation.stop();
    if (Design::theme().reducedMotion) {
        hover = to;
        update();
        return;
    }
    hoverAnimation.setStartValue(hover);
    hoverAnimation.setEndValue(to);
    hoverAnimation.start();
}
void GlassButton::enterEvent(QEnterEvent *event) {
    QPushButton::enterEvent(event);
    fadeHover(1);
    watchPointer(true);
}
void GlassButton::leaveEvent(QEvent *event) {
    QPushButton::leaveEvent(event);
    fadeHover(0);
    watchPointer(false);
}
void GlassButton::watchPointer(bool watch) {
    if (watch == watchingPointer)
        return;
    watchingPointer = watch;
    if (watch)
        qApp->installEventFilter(this);
    else
        qApp->removeEventFilter(this);
}
// Qt may not send a leave event to a button that a window shown again under the pointer
// entered, as when a capture mode ends: the pointer then moves on and the button would keep
// its hover fill. While hovered, the button checks where the pointer goes itself.
bool GlassButton::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::MouseMove && watchingPointer) {
        const auto *move = static_cast<QMouseEvent *>(event);
        if (!rect().contains(mapFromGlobal(move->globalPosition().toPoint()))) {
            watchPointer(false);
            setAttribute(Qt::WA_UnderMouse, false);
            fadeHover(0);
        }
    }
    return QPushButton::eventFilter(watched, event);
}
// A window hidden under the pointer, as a capture mode hides the translator, gets no leave
// event; without this the button would still look hovered when the window comes back.
void GlassButton::hideEvent(QHideEvent *event) {
    QPushButton::hideEvent(event);
    hoverAnimation.stop();
    hover = 0;
    watchPointer(false);
}
// Shared controls: capsule buttons, accent-filled primary and selected sidebar rows, borderless
// toolbar icons whose glyph brightens on hover, and segments that leave the thumb to the bar.
static void paintGlassButton(GlassButton *button, QPainter &p, qreal hover) {
    const auto &t = Design::theme();
    const auto text = shownText(button);
    const bool primary = button->objectName() == "primary",
               quiet = button->property("quiet").toBool(),
               nav = button->property("navigation").toBool(),
               segment = button->property("segment").toBool();
    const bool selected = button->isChecked() && !segment;
    // An on/off tool (such as Keep open) shows its on state with an accent tint, which stays
    // visible on light and translucent bars where a white "selected" fill would not.
    const bool toggled = selected && button->property("toggle").toBool();
    QRectF r = QRectF(button->rect()).adjusted(1, 1, -1, -1);
    if (!button->isEnabled())
        p.setOpacity(.35);
    if (button->isDown()) {
        // Pressing sinks the control slightly instead of shifting its edges.
        p.translate(r.center());
        p.scale(.97, .97);
        p.translate(-r.center());
    }
    const qreal radius = nav ? 8 : r.height() / 2;
    QColor fill = Qt::transparent, edge = Qt::transparent;
    if (primary) {
        fill = t.accent.lighter(button->isDown() ? 90 : 100 + int(hover * 8));
    } else if (toggled) {
        fill = t.accent;
        fill.setAlpha((t.dark ? 62 : 34) + int(hover * 14));
    } else if (nav && selected) {
        fill = t.accent;
    } else if (selected) {
        fill = QColor(255, 255, 255, t.dark ? 42 : 235);
    } else if (quiet || nav) {
        fill = t.dark ? QColor(255, 255, 255, int(hover * 20)) : QColor(0, 0, 0, int(hover * 12));
    } else {
        fill = t.dark ? QColor(255, 255, 255, 22 + int(hover * 14))
                      : QColor(255, 255, 255, 96 + int(hover * 40));
        edge = t.dark ? QColor(255, 255, 255, 20) : QColor(0, 0, 0, 30);
    }
    p.setBrush(fill);
    p.setPen(edge.alpha() ? QPen(edge, 1) : Qt::NoPen);
    p.drawRoundedRect(r, radius, radius);
    if (primary && Design::macStyle) {
        // A faint top light gives the accent fill the depth of a native default button.
        QLinearGradient light(r.topLeft(), r.bottomLeft());
        light.setColorAt(0, QColor(255, 255, 255, 46));
        light.setColorAt(.55, QColor(255, 255, 255, 0));
        p.setBrush(light);
        p.setPen(Qt::NoPen);
        p.drawRoundedRect(r, radius, radius);
    }
    if (button->hasFocus() && button->window()->testAttribute(Qt::WA_KeyboardFocusChange)) {
        QColor ring = t.accent;
        ring.setAlpha(150);
        p.setPen(QPen(ring, 2));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r.adjusted(1, 1, -1, -1), radius - 1, radius - 1);
    }
    const bool onAccent = primary || (nav && selected);
    QColor ink = onAccent ? t.onAccent() : t.ink();
    if (toggled && !t.highContrast)
        ink = t.dark ? t.accent.lighter(150) : t.accent.darker(115);
    if (quiet && text.isEmpty() && !selected) {
        // Toolbar icons stay quiet until they are hovered.
        QColor muted = t.secondary();
        ink = QColor::fromRgbF(muted.redF() + (ink.redF() - muted.redF()) * hover,
                               muted.greenF() + (ink.greenF() - muted.greenF()) * hover,
                               muted.blueF() + (ink.blueF() - muted.blueF()) * hover);
    }
    const auto glyph = button->property("glyph").toString();
    QFont font = button->font();
    if (primary || segment || nav)
        font.setWeight(QFont::Medium);
    p.setFont(font);
    const QFontMetricsF metrics(font);
    const qreal textWidth = metrics.horizontalAdvance(text);
    const qreal icon = text.isEmpty() ? std::min<qreal>(17, r.height() * .62) : 17;
    const qreal gap = text.isEmpty() || glyph.isEmpty() ? 0 : 7;
    // A chevron after the label marks a control that opens a list, such as a language chip.
    const bool dropdown = button->property("dropdown").toBool();
    // A running action (Auto translate) adds a small accent dot after its label, inside the
    // button's own padding so the bar's other labels keep their width.
    const bool live = button->property("liveDot").toBool() && button->isChecked();
    const qreal content =
        (glyph.isEmpty() ? 0 : icon) + gap + textWidth + (dropdown ? 13 : 0) + (live ? 13 : 0);
    qreal x = nav ? 12 : (button->width() - content) / 2.0;
    if (!glyph.isEmpty()) {
        Design::drawGlyph(p, glyph, QRectF(x, (button->height() - icon) / 2.0, icon, icon),
                          nav && !selected && !t.highContrast ? t.secondary() : ink);
        x += icon + gap;
    }
    p.setPen(ink);
    p.drawText(QRectF(x, 0, button->width() - x - 8, button->height()),
               Qt::AlignVCenter | Qt::AlignLeft, text);
    if (dropdown) {
        const QPointF at(x + textWidth + 6, button->height() / 2.0 + .5);
        QPainterPath chevron(at + QPointF(0, -1.8));
        chevron.lineTo(at + QPointF(3.5, 1.8));
        chevron.lineTo(at + QPointF(7, -1.8));
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(onAccent || t.highContrast ? ink : t.secondary(), 1.5, Qt::SolidLine,
                      Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(chevron);
    }
    if (live) {
        p.setPen(Qt::NoPen);
        p.setBrush(t.highContrast ? ink : t.accent);
        p.drawEllipse(QPointF(x + textWidth + 9, button->height() / 2.0), 3.2, 3.2);
    }
}

void GlassButton::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    paintGlassButton(this, p, hover);
}

GlassSurface::GlassSurface(QWidget *parent) : QWidget(parent) {
    setAttribute(Qt::WA_TranslucentBackground);
    thumbAnimation.setDuration(420);
    thumbAnimation.setEasingCurve(Design::spring());
    thumbAnimation.setStartValue(0.0);
    thumbAnimation.setEndValue(1.0);
    connect(&thumbAnimation, &QVariantAnimation::valueChanged, this, [this](QVariant value) {
        const qreal t = Design::theme().reducedMotion ? 1 : value.toReal();
        if (Design::theme().reducedMotion)
            thumbAnimation.stop();
        thumb = QRectF(thumbFrom.topLeft() + (thumbTo.topLeft() - thumbFrom.topLeft()) * t,
                       thumbFrom.size() + (thumbTo.size() - thumbFrom.size()) * t);
        thumbOpacity = std::clamp(opacityFrom + (opacityTo - opacityFrom) * t, 0.0, 1.0);
        update();
    });
}
void GlassSurface::setSegments(const QList<QAbstractButton *> &buttons) {
    segments.clear();
    for (auto *button : buttons) {
        segments.append(button);
        button->setProperty("segment", true);
        connect(button, &QAbstractButton::toggled, this, [this] { updateThumb(true); });
    }
    updateThumb(false);
}
void GlassSurface::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    if (!segments.isEmpty())
        QTimer::singleShot(0, this, [this] { updateThumb(false); });
}
QRectF GlassSurface::checkedSegment() const {
    for (const auto &button : segments)
        if (button && button->isChecked())
            return QRectF(button->geometry());
    return {};
}
void GlassSurface::updateThumb(bool animate) {
    QRectF target = checkedSegment();
    const qreal opacity = target.isNull() ? 0 : 1;
    if (target.isNull())
        target = thumbOpacity > 0 ? thumbTo : QRectF();
    else if (thumbOpacity == 0)
        thumb = target.adjusted(4, 2, -4, -2); // Appear in place, growing into the segment.
    // Hidden widgets have nothing to animate; they show the final state when they appear.
    if (!animate || !isVisible() || Design::theme().reducedMotion) {
        thumbAnimation.stop();
        thumb = thumbTo = target;
        thumbOpacity = opacity;
        update();
        return;
    }
    thumbFrom = thumb;
    thumbTo = target;
    opacityFrom = thumbOpacity;
    opacityTo = opacity;
    thumbAnimation.stop();
    thumbAnimation.start();
}
void GlassSurface::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const bool dark = Design::theme().dark;
    QRectF r = QRectF(rect()).adjusted(.7, .7, -.7, -.7);
    // Bars with a large radius are capsules; cards share one concentric-looking radius.
    const double requested = property("radius").isValid() ? property("radius").toDouble() : 0;
    const double radius = requested >= 23 ? r.height() / 2 : property("pane").isValid() ? 16 : 14;
    QColor fill, edge = dark ? QColor(255, 255, 255, 20) : QColor(0, 0, 0, 16);
    const QString pane = property("pane").toString();
    if (property("overlayToolbar").toBool())
        fill = dark ? QColor(38, 38, 42, 246) : QColor(250, 250, 252, 246);
    else if (pane == "input")
        // An editable text pane reads as a field: a clearly lighter panel with a defined edge.
        fill = dark ? QColor(255, 255, 255, 22) : QColor(255, 255, 255, 190);
    else if (pane == "output")
        fill = dark ? QColor(255, 255, 255, 8) : QColor(255, 255, 255, 112);
    else
        fill = dark ? QColor(255, 255, 255, 12) : QColor(255, 255, 255, 48);
    if (!pane.isEmpty())
        edge = dark ? QColor(255, 255, 255, 24) : QColor(0, 0, 0, 22);
    p.setBrush(fill);
    p.setPen(QPen(edge, 1));
    p.drawRoundedRect(r, radius, radius);
    if (pane == "input") {
        // Keyboard focus anywhere in the pane draws the accent ring, as a native field does.
        auto *focus = QApplication::focusWidget();
        if (focus && (focus == this || isAncestorOf(focus)) && window()->isActiveWindow()) {
            QColor ring = Design::theme().accent;
            ring.setAlpha(dark ? 200 : 170);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(ring, 1.6));
            p.drawRoundedRect(r.adjusted(.6, .6, -.6, -.6), radius - .6, radius - .6);
        }
    }
    // At rest the thumb follows the checked segment's current geometry; only a running
    // animation uses the interpolated rectangle.
    // Design previews render the settled state; they do not advance animations.
    const bool moving = thumbAnimation.state() == QAbstractAnimation::Running &&
                        !window()->property("designPreview").toBool();
    const QRectF at = moving ? thumb : checkedSegment();
    const qreal opacity = moving ? thumbOpacity : (at.isEmpty() ? 0 : 1);
    if (opacity > 0 && !at.isEmpty()) {
        p.setOpacity(opacity);
        const QRectF knob = at.adjusted(.5, .5, -.5, -.5);
        const qreal round = knob.height() / 2;
        if (!dark) {
            // Light thumbs float on a soft shadow, like a native segmented control.
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 14));
            p.drawRoundedRect(knob.translated(0, 1.2), round, round);
        }
        p.setBrush(dark ? QColor(255, 255, 255, 40) : QColor(255, 255, 255));
        p.setPen(QPen(dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 18), .8));
        p.drawRoundedRect(knob, round, round);
    }
}

static void initializeWindow(QWidget *w) {
    w->setWindowFlags(w->windowFlags() | Qt::FramelessWindowHint);
    w->setAttribute(Qt::WA_TranslucentBackground);
    w->setProperty("glassWindow", true);
}
static void showMaterial(QWidget *w) {
    Design::applyBackdrop(w);
    QTimer::singleShot(150, w, [w] { Design::applyBackdrop(w); });
    if (Design::macStyle && !Design::theme().reducedMotion &&
        QGuiApplication::platformName() == "cocoa") {
        // Windows fade in over a few frames, as AppKit panels do.
        w->setWindowOpacity(0);
        auto *appear = new QPropertyAnimation(w, "windowOpacity", w);
        appear->setDuration(160);
        appear->setStartValue(0.0);
        appear->setEndValue(1.0);
        appear->setEasingCurve(QEasingCurve::OutCubic);
        appear->start(QAbstractAnimation::DeleteWhenStopped);
    }
    // Let the Linux compositor animate the live translucent surface. An offscreen opacity
    // effect on the whole window caches its painting and competes with compositor effects.
}
static void moveMaterial(QWidget *w, QMouseEvent *e) {
    if (e->button() != Qt::LeftButton || !w->windowHandle())
        return;
    const auto pos = e->position();
    Qt::Edges edges;
    // A maximized window has no resize rim; its whole top strip still moves it.
    if (Design::edgeToEdge(w)) {
        if (pos.y() < 90)
            w->windowHandle()->startSystemMove();
        return;
    }
    if (pos.x() < 24)
        edges |= Qt::LeftEdge;
    if (pos.x() > w->width() - 24)
        edges |= Qt::RightEdge;
    if (pos.y() < 24)
        edges |= Qt::TopEdge;
    if (pos.y() > w->height() - 24)
        edges |= Qt::BottomEdge;
    if (edges)
        w->windowHandle()->startSystemResize(edges);
    else if (pos.y() < 90)
        w->windowHandle()->startSystemMove();
}
GlassWindow::GlassWindow(QWidget *parent) : QWidget(parent) { initializeWindow(this); }
void GlassWindow::showEvent(QShowEvent *e) {
    QWidget::showEvent(e);
    showMaterial(this);
}
void GlassWindow::resizeEvent(QResizeEvent *e) {
    QWidget::resizeEvent(e);
    Design::applyBackdrop(this);
}
void GlassWindow::mousePressEvent(QMouseEvent *e) { moveMaterial(this, e); }
GlassDialog::GlassDialog(QWidget *parent) : QDialog(parent) { initializeWindow(this); }
void GlassDialog::showEvent(QShowEvent *e) {
    QDialog::showEvent(e);
    showMaterial(this);
}
void GlassDialog::resizeEvent(QResizeEvent *e) {
    QDialog::resizeEvent(e);
    Design::applyBackdrop(this);
}
void GlassDialog::mousePressEvent(QMouseEvent *e) { moveMaterial(this, e); }

// Overlay toolbars. The values match the Snapshot toolbar, the reference for the family.
namespace Design {
void paintOverlayMaterial(QPainter &p, QRectF r, qreal radius, qreal solidity) {
    const auto &t = theme();
    const bool opaque = t.reducedTransparency || t.highContrast;
    // About 75% opaque at rest so the frozen screen below stays visible.
    const int alpha = opaque ? 255 : int(190 + (248 - 190) * std::clamp(solidity, 0.0, 1.0));
    p.setBrush(t.dark ? QColor(40, 40, 44, alpha) : QColor(251, 251, 253, alpha));
    p.setPen(QPen(t.highContrast ? t.ink()
                  : t.dark       ? QColor(255, 255, 255, 34)
                                 : QColor(0, 0, 0, 30),
                  1));
    p.drawRoundedRect(r.adjusted(.5, .5, -.5, -.5), radius, radius);
}
void addOverlayShadow(QWidget *widget) {
    auto *shadow = new QGraphicsDropShadowEffect(widget);
    shadow->setBlurRadius(24);
    shadow->setOffset(0, 5);
    shadow->setColor(QColor(0, 0, 0, theme().dark ? 95 : 44));
    widget->setGraphicsEffect(shadow);
}
bool animatedOverlay() {
    return !theme().reducedMotion && QGuiApplication::platformName() != "offscreen";
}
QPushButton *overlayTool(const QString &glyph, const QString &name, const QString &tip) {
    auto *button = new GlassButton;
    button->setProperty("glyph", glyph);
    button->setProperty("quiet", true);
    button->setMinimumHeight(overlayControl);
    button->setFixedSize(overlayControl, overlayControl);
    button->setAccessibleName(name);
    button->setToolTip(tip.isEmpty() ? name : tip);
    button->setFocusPolicy(Qt::TabFocus);
    return button;
}
QPushButton *overlayAction(const QString &glyph, const QString &text, const QString &tip) {
    auto *button = new GlassButton(text);
    if (!glyph.isEmpty())
        button->setProperty("glyph", glyph);
    button->setProperty("quiet", true);
    button->setMinimumHeight(overlayControl);
    button->setAccessibleName(text);
    button->setToolTip(tip);
    button->setFocusPolicy(Qt::TabFocus);
    button->ensurePolished();
    const QFontMetrics metrics(button->font());
    button->setFixedSize(metrics.horizontalAdvance(text) + (glyph.isEmpty() ? 26 : 48),
                         overlayControl);
    return button;
}
QPushButton *overlayPrimary(const QString &glyph, const QStringList &labels) {
    auto *button = new GlassButton(labels.value(0));
    button->setObjectName("primary");
    if (!glyph.isEmpty())
        button->setProperty("glyph", glyph);
    button->setFocusPolicy(Qt::TabFocus);
    button->setMinimumHeight(overlayControl);
    button->ensurePolished();
    QFont font = button->font();
    font.setWeight(QFont::Medium);
    const QFontMetrics metrics(font);
    int widest = 0;
    for (const auto &label : labels)
        widest = std::max(widest, metrics.horizontalAdvance(label));
    button->setFixedSize(widest + (glyph.isEmpty() ? 34 : 58), overlayControl);
    return button;
}
namespace {
class OverlayDivider : public QWidget {
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(QRectF(width() / 2.0 - .5, (height() - 18) / 2.0, 1, 18),
                   theme().dark ? QColor(255, 255, 255, 34) : QColor(0, 0, 0, 26));
    }
};
// The six-dot handle that moves an overlay toolbar.
class OverlayGrip : public QLabel {
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const auto &t = theme();
        const qreal size = 18;
        drawGlyph(p, "grip", QRectF((width() - size) / 2, (height() - size) / 2, size, size),
                  underMouse() ? t.ink() : t.secondary(), false);
    }
    void enterEvent(QEnterEvent *event) override {
        QLabel::enterEvent(event);
        update();
    }
    void leaveEvent(QEvent *event) override {
        QLabel::leaveEvent(event);
        update();
    }

  public:
    explicit OverlayGrip(QWidget *parent) : QLabel(parent) { setAttribute(Qt::WA_Hover); }
};
} // namespace
QWidget *overlayDivider() {
    auto *line = new OverlayDivider;
    line->setFixedSize(11, 24);
    return line;
}
QWidget *overlaySegments(const QList<OverlaySegment> &items, const QString &current,
                         const std::function<void(const QString &)> &chosen) {
    auto *surface = new GlassSurface;
    surface->setProperty("radius", 30); // A capsule.
    auto *layout = new QHBoxLayout(surface);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(0);
    auto *group = new QButtonGroup(surface);
    QList<QAbstractButton *> buttons;
    for (const auto &item : items) {
        auto *button = new GlassButton;
        button->setProperty("glyph", item.glyph);
        button->setProperty("quiet", true);
        button->setProperty("overlayMode", item.id);
        button->setCheckable(true);
        button->setChecked(item.id == current);
        // Each mode is named, not only drawn: the switcher is how people find the other modes.
        button->setProperty("label", item.label.isEmpty() ? item.name : item.label);
        button->setAccessibleName(item.name);
        button->setToolTip(item.tip.isEmpty() ? item.name : item.name + " · " + item.tip);
        button->setFocusPolicy(Qt::TabFocus);
        button->setCursor(Qt::PointingHandCursor);
        group->addButton(button);
        layout->addWidget(button);
        buttons << button;
        QObject::connect(button, &QPushButton::clicked, surface, [id = item.id, current, chosen] {
            if (id != current && chosen)
                chosen(id);
        });
    }
    surface->setSegments(buttons);
    labelSegments(surface, 0);
    return surface;
}
void labelSegments(QWidget *segments, int compact) {
    for (auto *button : segments->findChildren<QPushButton *>()) {
        const bool named = compact == 0 || (compact == 1 && button->isChecked());
        button->setText(named ? button->property("label").toString() : QString());
        button->ensurePolished();
        QFont font = button->font();
        font.setWeight(QFont::Medium);
        button->setFixedSize(named ? QFontMetrics(font).horizontalAdvance(button->text()) + 48 : 34,
                             overlayControl - 4);
    }
}
void fitSegments(QWidget *segments, QWidget *bar, int room) {
    if (!segments || !bar)
        return;
    for (int compact = 0; compact <= 2; ++compact) {
        labelSegments(segments, compact);
        // Size hints are cached up the chain; measure the new labels now, not after events.
        if (segments->layout())
            segments->layout()->activate();
        segments->updateGeometry();
        if (bar->layout())
            bar->layout()->activate();
        bar->adjustSize();
        if (bar->sizeHint().width() <= room)
            return;
    }
}
void styleOverlayChip(QComboBox *box) {
    const auto &t = theme();
    // The same fill and hairline as a secondary capsule button.
    const QString fill = t.dark ? "rgba(255,255,255,22)" : "rgba(255,255,255,150)";
    const QString hover = t.dark ? "rgba(255,255,255,36)" : "rgba(255,255,255,220)";
    const QString edge = t.highContrast ? t.ink().name()
                         : t.dark       ? "rgba(255,255,255,30)"
                                        : "rgba(0,0,0,34)";
    box->setFixedHeight(overlayControl - 2);
    box->setStyleSheet(
        QString("QComboBox { background: %1; border: 1px solid %2; border-radius: 15px; "
                "padding: 0 4px 0 12px; font-size: 13px; font-weight: 500; }"
                "QComboBox:hover { background: %3; }"
                "QComboBox:focus { border: 1px solid %4; }"
                "QComboBox::drop-down { border: none; width: 22px; }"
                "QComboBox QLineEdit { background: transparent; border: none; padding: 0; }")
            .arg(fill, edge, hover, t.accent.name()));
}
} // namespace Design

OverlayBar::OverlayBar(QWidget *parent) : GlassSurface(parent) {
    setProperty("overlayToolbar", true);
    setAttribute(Qt::WA_Hover);
    setAttribute(Qt::WA_NoMousePropagation);
    setCursor(Qt::ArrowCursor);
    Design::addOverlayShadow(this);
    grip = new Design::OverlayGrip(this);
    grip->setCursor(Qt::OpenHandCursor);
    grip->setFixedSize(20, Design::overlayControl);
    grip->installEventFilter(this);
    row = new QHBoxLayout(this);
    row->setContentsMargins(6, 6, 8, 6);
    row->setSpacing(2);
    row->addWidget(grip);
    solidAnimation.setDuration(160);
    solidAnimation.setEasingCurve(QEasingCurve::OutCubic);
    connect(&solidAnimation, &QVariantAnimation::valueChanged, this, [this](QVariant value) {
        solidity = value.toReal();
        update();
    });
    connect(qApp, &QApplication::focusChanged, this, [this] { refresh(); });
}
void OverlayBar::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF frame(rect());
    Design::paintOverlayMaterial(p, frame, height() / 2.0, std::max(restSolidity, solidity));
    if (progress >= 0) {
        // Progress runs along the bottom edge, inside the rounded ends.
        const auto &t = Design::theme();
        const qreal inset = height() / 2.0;
        const QRectF track(frame.left() + inset, frame.bottom() - 4, frame.width() - inset * 2, 2);
        p.setPen(Qt::NoPen);
        p.setBrush(t.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 22));
        p.drawRoundedRect(track, 1, 1);
        p.setBrush(t.accent);
        p.drawRoundedRect(
            QRectF(track.topLeft(), QSizeF(std::max(2.0, track.width() * progress), 2)), 1, 1);
    }
}
void OverlayBar::enterEvent(QEnterEvent *event) {
    GlassSurface::enterEvent(event);
    refresh();
}
void OverlayBar::leaveEvent(QEvent *event) {
    GlassSurface::leaveEvent(event);
    refresh();
}
bool OverlayBar::drag(QWidget *handle, QEvent *event) {
    // Only mouse events are cast; this also sees every other event of the handle.
    const auto mouse = [event] { return static_cast<QMouseEvent *>(event); };
    switch (event->type()) {
    case QEvent::MouseButtonPress:
        if (mouse()->button() != Qt::LeftButton)
            return false;
        dragging = true;
        dragOffset = mouse()->globalPosition().toPoint() - pos();
        handle->setCursor(Qt::ClosedHandCursor);
        if (dragStarted)
            dragStarted();
        refresh();
        return true;
    case QEvent::MouseMove:
    case QEvent::MouseButtonRelease:
        if (!dragging)
            return false;
        moveWithin(mouse()->globalPosition().toPoint() - dragOffset);
        if (event->type() == QEvent::MouseButtonRelease) {
            dragging = false;
            handle->setCursor(handle == grip ? Qt::OpenHandCursor : Qt::ArrowCursor);
            refresh();
        }
        if (moved)
            moved();
        return true;
    case QEvent::MouseButtonDblClick:
        // Double-clicking the grip returns the bar to its default place.
        if (handle != grip)
            return false;
        if (reset)
            reset();
        return true;
    default:
        return false;
    }
}
bool OverlayBar::event(QEvent *event) {
    // The bar's background moves it, too.
    if (drag(this, event))
        return true;
    return GlassSurface::event(event);
}
bool OverlayBar::eventFilter(QObject *object, QEvent *event) {
    if (object == grip && drag(grip, event))
        return true;
    return GlassSurface::eventFilter(object, event);
}
void OverlayBar::refresh() {
    const auto *focus = QApplication::focusWidget();
    const qreal target =
        underMouse() || dragging || engaged || (focus && isAncestorOf(focus)) ? 1 : 0;
    if (!Design::animatedOverlay() || !isVisible()) {
        solidAnimation.stop();
        solidity = target;
        update();
        return;
    }
    if (solidAnimation.state() == QAbstractAnimation::Running &&
        solidAnimation.endValue().toReal() == target)
        return;
    solidAnimation.stop();
    solidAnimation.setStartValue(solidity);
    solidAnimation.setEndValue(target);
    solidAnimation.start();
}
void OverlayBar::setProgress(double value) {
    if (progress != value) {
        progress = value;
        update();
    }
}
void OverlayBar::moveWithin(QPoint point) {
    if (!parentWidget())
        return;
    const auto area = parentWidget()->rect().adjusted(8, 8, -8, -8);
    move(std::clamp(point.x(), area.left(), std::max(area.left(), area.right() - width())),
         std::clamp(point.y(), area.top(), std::max(area.top(), area.bottom() - height())));
}

OverlayHint::OverlayHint(QWidget *parent) : QLabel(parent) {
    setTextFormat(Qt::PlainText);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, this, [this] { animate(0); });
    fade.setDuration(180);
    fade.setEasingCurve(QEasingCurve::OutCubic);
    connect(&fade, &QVariantAnimation::valueChanged, this, [this](QVariant value) {
        shown = value.toReal();
        update();
    });
    connect(&fade, &QVariantAnimation::finished, this, [this] {
        if (shown <= 0)
            hide();
    });
    hide();
}
void OverlayHint::animate(qreal to) {
    fade.stop();
    if (!Design::animatedOverlay()) {
        shown = to;
        setVisible(to > 0);
        update();
        return;
    }
    fade.setStartValue(shown);
    fade.setEndValue(to);
    fade.start();
}
void OverlayHint::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setOpacity(shown);
    Design::paintOverlayMaterial(p, rect(), std::min(15.0, height() / 2.0), 1);
    const auto &t = Design::theme();
    p.setPen(error && !t.highContrast ? QColor(t.dark ? "#ff6b70" : "#d1343a") : t.ink());
    p.setFont(font());
    p.drawText(QRectF(rect()).adjusted(16, 5, -16, -5), Qt::AlignCenter | Qt::TextWordWrap, text());
}
void OverlayHint::showMessage(const QString &message, int timeout, bool failure) {
    timer.stop();
    error = failure && !message.isEmpty();
    setText(message);
    if (message.isEmpty()) {
        dismiss();
        return;
    }
    refit();
    if (timeout > 0 && !failure)
        timer.start(timeout);
    show();
    raise();
    animate(1);
}
void OverlayHint::refit() {
    if (text().isEmpty() || !parentWidget())
        return;
    ensurePolished();
    const int widest = std::max(160, std::min(parentWidget()->width() - 32, 560));
    const QRect bounds = QFontMetrics(font()).boundingRect(
        QRect(0, 0, widest - 32, 400), Qt::AlignCenter | Qt::TextWordWrap, text());
    resize(bounds.width() + 32, std::max(30, bounds.height() + 12));
}
void OverlayHint::dismiss() {
    timer.stop();
    if (isVisible()) {
        animate(0);
    } else {
        // Shown in a window that is not on screen yet: it must not appear with it.
        fade.stop();
        shown = 0;
        hide();
    }
}
void OverlayHint::place(QRect bar) {
    auto *view = parentWidget();
    if (!view)
        return;
    int x = (view->width() - width()) / 2, y = 22;
    if (!bar.isNull()) {
        const bool below = bar.center().y() < view->height() / 2;
        x = bar.center().x() - width() / 2;
        y = below ? bar.bottom() + 10 : bar.top() - 10 - height();
    }
    move(std::clamp(x, 8, std::max(8, view->width() - width() - 8)),
         std::clamp(y, 8, std::max(8, view->height() - height() - 8)));
}

QColor Design::errorColor() {
    if (current.highContrast)
        return current.dark ? QColor("#ff8a80") : QColor("#b00020");
    return current.dark ? QColor("#ff6b6b") : QColor("#d70015");
}
QColor Design::warningColor() {
    if (current.highContrast)
        return current.dark ? QColor("#ffd180") : QColor("#7a4100");
    return current.dark ? QColor("#f5b041") : QColor("#a35a00");
}

DestructiveButton::DestructiveButton(const QString &text, QWidget *parent)
    : GlassButton(text, parent) {
    setDestructive(true);
}
void DestructiveButton::setDestructive(bool destructive) {
    setProperty("role", destructive ? QStringLiteral("destructive") : QString());
    update();
}
bool DestructiveButton::isDestructive() const {
    return property("role").toString() == QLatin1String("destructive");
}
void DestructiveButton::paintEvent(QPaintEvent *event) {
    if (!isDestructive()) {
        GlassButton::paintEvent(event);
        return;
    }
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const auto &t = Design::theme();
    const QRectF r = QRectF(rect()).adjusted(1, 1, -1, -1);
    if (!isEnabled())
        p.setOpacity(.35);
    if (isDown()) {
        p.translate(r.center());
        p.scale(.97, .97);
        p.translate(-r.center());
    }
    const qreal radius = r.height() / 2;
    // A solid red fill with white text reads as "this deletes" in both themes.
    QColor fill = t.dark ? QColor("#e5484d") : QColor("#d70015");
    if (underMouse())
        fill = fill.lighter(108);
    if (isDown())
        fill = fill.darker(110);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRoundedRect(r, radius, radius);
    if (hasFocus() && window()->testAttribute(Qt::WA_KeyboardFocusChange)) {
        QColor ring = fill;
        ring.setAlpha(150);
        p.setPen(QPen(ring, 2));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r.adjusted(-1, -1, 1, 1), radius + 1, radius + 1);
    }
    QFont font = this->font();
    font.setWeight(QFont::Medium);
    p.setFont(font);
    p.setPen(Qt::white);
    p.drawText(rect(), Qt::AlignCenter, text());
}

WrappingCheckBox::WrappingCheckBox(const QString &text, QWidget *parent)
    : QCheckBox(text, parent) {
    auto policy = sizePolicy();
    // Buttons keep their one-line size by default; this one wraps instead, as a word-wrapped
    // label does.
    policy.setHorizontalPolicy(QSizePolicy::Preferred);
    policy.setVerticalPolicy(QSizePolicy::Preferred);
    policy.setHeightForWidth(true);
    setSizePolicy(policy);
}
QStyleOptionButton WrappingCheckBox::line(int width) const {
    QStyleOptionButton option;
    initStyleOption(&option);
    option.rect = QRect(0, 0, width, QCheckBox::sizeHint().height());
    return option;
}
// Where the label goes at `width`: from the style's one-line text area down, as wide as the
// style leaves it.
QRect WrappingCheckBox::labelArea(int width) const {
    const auto option = line(width);
    const auto text = style()->subElementRect(QStyle::SE_CheckBoxContents, &option, this);
    const int top = text.top() + std::max(0, (text.height() - fontMetrics().height()) / 2);
    return QRect(text.left(), top, std::max(1, text.width()), QWIDGETSIZE_MAX / 2);
}
int WrappingCheckBox::heightForWidth(int width) const {
    const int single = QCheckBox::sizeHint().height();
    if (text().isEmpty())
        return single;
    const int lines = fontMetrics().boundingRect(labelArea(width), flags, text()).height();
    return std::max(single, single + lines - fontMetrics().height());
}
QSize WrappingCheckBox::sizeHint() const { return QCheckBox::sizeHint(); }
bool WrappingCheckBox::hitButton(const QPoint &point) const {
    const auto option = line(width());
    const auto box = style()->subElementRect(QStyle::SE_CheckBoxIndicator, &option, this);
    const auto text = fontMetrics().boundingRect(labelArea(width()), flags, this->text());
    // The whole height beside the label counts, as on a one-line check box.
    return QRect(0, 0, std::max(box.right(), text.right()) + 1, height()).contains(point);
}
QSize WrappingCheckBox::minimumSizeHint() const {
    const auto natural = QCheckBox::sizeHint();
    int word = 0;
    for (const auto &part : text().split(' ', Qt::SkipEmptyParts))
        word = std::max(word, fontMetrics().horizontalAdvance(part));
    const int beside = natural.width() - fontMetrics().horizontalAdvance(text());
    return {std::min(natural.width(), beside + word + 2), natural.height()};
}
void WrappingCheckBox::paintEvent(QPaintEvent *) {
    QStylePainter painter(this);
    // The box (and focus ring) centred on the first line, then the label wrapped from there.
    auto option = line(width());
    const auto label = option.text;
    option.text.clear();
    painter.drawControl(QStyle::CE_CheckBox, option);
    auto area = labelArea(width());
    area.setBottom(height());
    style()->drawItemText(&painter, area, flags, option.palette, isEnabled(), label,
                          QPalette::WindowText);
}

GlassSwitch::GlassSwitch(QWidget *parent) : QCheckBox(parent) {
    setCursor(Qt::PointingHandCursor);
    setAttribute(Qt::WA_Hover);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    knob.setDuration(180);
    knob.setEasingCurve(QEasingCurve::OutCubic);
    connect(&knob, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
        position = value.toReal();
        update();
    });
    connect(this, &QCheckBox::toggled, this, [this](bool on) {
        knob.stop();
        if (Design::theme().reducedMotion || !isVisible()) {
            position = on ? 1 : 0;
            update();
            return;
        }
        knob.setStartValue(position);
        knob.setEndValue(on ? 1.0 : 0.0);
        knob.start();
    });
}
void GlassSwitch::paintEvent(QPaintEvent *) {
    if (knob.state() != QAbstractAnimation::Running)
        position = isChecked() ? 1 : 0;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const auto &t = Design::theme();
    if (!isEnabled())
        p.setOpacity(.35);
    const QSizeF size(40, 24);
    const QRectF track(QPointF((width() - size.width()) / 2, (height() - size.height()) / 2), size);
    QColor off = t.dark ? QColor(255, 255, 255, 46) : QColor(0, 0, 0, 38);
    if (t.highContrast)
        off = t.secondary();
    const auto mix = [](QColor a, QColor b, qreal k) {
        return QColor::fromRgbF(
            a.redF() + (b.redF() - a.redF()) * k, a.greenF() + (b.greenF() - a.greenF()) * k,
            a.blueF() + (b.blueF() - a.blueF()) * k, a.alphaF() + (b.alphaF() - a.alphaF()) * k);
    };
    QColor fill = mix(off, t.accent, position);
    if (underMouse())
        fill = fill.lighter(106);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRoundedRect(track, track.height() / 2, track.height() / 2);
    const qreal diameter = track.height() - 4;
    const QRectF dot(track.left() + 2 + (track.width() - diameter - 4) * position, track.top() + 2,
                     diameter, diameter);
    p.setBrush(QColor(0, 0, 0, 40));
    p.drawEllipse(dot.translated(0, .8));
    p.setBrush(Qt::white);
    p.drawEllipse(dot);
    if (hasFocus() && window()->testAttribute(Qt::WA_KeyboardFocusChange)) {
        QColor ring = t.accent;
        ring.setAlpha(150);
        p.setPen(QPen(ring, 2));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(track.adjusted(-2, -2, 2, 2), track.height() / 2 + 2,
                          track.height() / 2 + 2);
    }
}
