#pragma once
#include <QtWidgets>

namespace Design {
// Platform conventions (keyboard modifiers and Apple font families) stay platform-specific.
// Material geometry, capsule controls and motion are shared across desktop builds.
#ifdef Q_OS_MACOS
constexpr bool macStyle = true;
#else
constexpr bool macStyle = false;
#endif
struct Theme {
    bool dark = false;
    bool reducedMotion = false;
    bool reducedTransparency = false;
    bool highContrast = false;
    bool blur = false;
    QColor accent{"#487ff2"};
    QColor ink() const { return dark ? QColor("#f5f5f7") : QColor("#1d1d1f"); }
    QColor secondary() const {
        return highContrast ? ink() : (dark ? QColor("#98989f") : QColor("#6e6e73"));
    }
    QColor onAccent() const;
};
// Window body geometry inside the transparent shadow canvas.
constexpr qreal windowInset = 20;
constexpr qreal windowRadius = 26;
// A critically damped-ish spring (slight settle, no visible bounce) for interface motion.
QEasingCurve spring();
Theme &theme();
void initialize();
QFont textFont(QFont font, const QString &language = {});
void configure(const QJsonObject &config);
// `native` uses the platform's own symbol when it has one (SF Symbols on macOS).
void drawGlyph(QPainter &p, const QString &name, QRectF rect, QColor color, bool native = true);
// Every glyph at several sizes in both themes, drawn and native side by side, for review.
QImage glyphSheet();
QIcon icon(const QString &name);
void fadeIn(QWidget *widget);
void applyBackdrop(QWidget *widget);
void paintWindow(QWidget *widget);
void paintPreviewBackdrop(QPainter &p, QRectF rect);
QImage preview(QWidget *widget);
} // namespace Design

class GlassComboBox : public QComboBox {
  protected:
    // A choice longer than a narrow field ends in "…" instead of being cut off at the arrow.
    void paintEvent(QPaintEvent *) override;

  public:
    explicit GlassComboBox(QWidget *parent = nullptr);
    void showPopup() override;
    // Lets the field be narrower than its longest choice (which then ends in "…"), so a long
    // translated choice never forces a settings page wider than its window.
    void fitNarrowSpace();
};

class GlassButton : public QPushButton {
    QVariantAnimation hoverAnimation;
    qreal hover = 0;
    // Whether the pointer is watched for leaving the hovered button (see eventFilter()).
    bool watchingPointer = false;
    void fadeHover(qreal to);
    void watchPointer(bool watch);

  protected:
    void paintEvent(QPaintEvent *) override;
    void enterEvent(QEnterEvent *) override;
    void leaveEvent(QEvent *) override;
    void hideEvent(QHideEvent *) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

  public:
    explicit GlassButton(const QString &text = {}, QWidget *parent = nullptr);
    QSize sizeHint() const override;
};

class GlassSurface : public QWidget {
    QList<QPointer<QAbstractButton>> segments;
    QVariantAnimation thumbAnimation;
    QRectF thumb, thumbFrom, thumbTo;
    qreal thumbOpacity = 0, opacityFrom = 0, opacityTo = 0;
    void updateThumb(bool animate);
    QRectF checkedSegment() const;

  protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;

  public:
    explicit GlassSurface(QWidget *parent = nullptr);
    // Segmented-control behaviour: a shared thumb slides to whichever button is checked.
    void setSegments(const QList<QAbstractButton *> &buttons);
};

class GlassWindow : public QWidget {
  protected:
    void paintEvent(QPaintEvent *) override { Design::paintWindow(this); }
    void showEvent(QShowEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void mousePressEvent(QMouseEvent *) override;

  public:
    explicit GlassWindow(QWidget *parent = nullptr);
};

class GlassDialog : public QDialog {
  protected:
    void paintEvent(QPaintEvent *) override { Design::paintWindow(this); }
    void showEvent(QShowEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void mousePressEvent(QMouseEvent *) override;

  public:
    explicit GlassDialog(QWidget *parent = nullptr);
};

// Floating toolbars over a frozen screen (Snapshot, Translate screen, Search area) share one
// material, size, shadow and hint pill, so the capture modes read as one family.
namespace Design {
// Toolbar controls are 32 px tall; with 6 px margins the capsule is 44 px.
constexpr int overlayControl = 32;
// Translucent at rest (solidity 0), nearly opaque in use (1), opaque when transparency is
// reduced or contrast is increased.
void paintOverlayMaterial(QPainter &p, QRectF rect, qreal radius, qreal solidity);
void addOverlayShadow(QWidget *widget);
// Overlay fades and slides are skipped with reduced motion and in offscreen renders.
bool animatedOverlay();
// An icon-only tool. It takes focus with Tab only, so a click leaves the keyboard on the screen.
QPushButton *overlayTool(const QString &glyph, const QString &name, const QString &tip);
// A secondary action: icon and a short label, borderless like the tools.
QPushButton *overlayAction(const QString &glyph, const QString &text, const QString &tip);
// The accent action, wide enough for each of `labels`, so the bar keeps its width when the
// label changes (for example to Retry).
QPushButton *overlayPrimary(const QString &glyph, const QStringList &labels);
// A hairline between groups of toolbar controls.
QWidget *overlayDivider();
// A list choice (target language, search engine) drawn as the Snapshot toolbar's chip.
void styleOverlayChip(QComboBox *box);
// A segmented control of icon buttons, one per {id, glyph, accessible name}. The `current`
// item is checked; choosing another calls `chosen` with its id. Each button carries the
// "overlayMode" property.
struct OverlaySegment {
    // `label` is the short visible text (the name when empty); `tip` adds e.g. the shortcut.
    QString id, glyph, name, label = {}, tip = {};
};
QWidget *overlaySegments(const QList<OverlaySegment> &items, const QString &current,
                         const std::function<void(const QString &)> &chosen);
// 0 names every segment, 1 only the current one, 2 none (glyphs with tooltips).
void labelSegments(QWidget *segments, int compact);
// Names as many segments as `bar` has `room` for: all, then the current one, then none.
void fitSegments(QWidget *segments, QWidget *bar, int room);
} // namespace Design

// The capsule toolbar: a grip to drag it (double-click resets), translucent at rest and solid
// under the pointer, while dragged, holding focus or `engaged` by an open menu. An optional
// progress line runs along its bottom edge.
class OverlayBar : public GlassSurface {
    bool dragging = false;
    QPoint dragOffset;
    QVariantAnimation solidAnimation;
    qreal solidity = 0;
    double progress = -1;
    bool drag(QWidget *handle, QEvent *event);

  protected:
    void paintEvent(QPaintEvent *) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;
    bool event(QEvent *event) override;
    bool eventFilter(QObject *object, QEvent *event) override;

  public:
    QLabel *grip;
    QHBoxLayout *row;
    std::function<void()> moved, reset, dragStarted;
    bool engaged = false;
    // The least opacity at rest, for bars that carry status text over any content.
    qreal restSolidity = 0;
    explicit OverlayBar(QWidget *parent);
    void refresh();
    void setProgress(double value);
    void moveWithin(QPoint point);
    bool isDragging() const { return dragging; }
};

// A short status in the toolbar's material beside the bar. Errors and `timeout` 0 stay until
// replaced; other messages fade after `timeout` milliseconds.
class OverlayHint : public QLabel {
    QVariantAnimation fade;
    QTimer timer;
    qreal shown = 0;
    bool error = false;
    void animate(qreal to);

  protected:
    void paintEvent(QPaintEvent *) override;

  public:
    explicit OverlayHint(QWidget *parent);
    void showMessage(const QString &message, int timeout = 0, bool failure = false);
    void dismiss();
    // Fits the message on show to its parent's current width; a message that has faded or was
    // dismissed stays away.
    void refit();
    bool isError() const { return error; }
    // Beside `bar` (under it in the top half of the screen, over it in the bottom half), or at
    // the top centre without a bar.
    void place(QRect bar);
};

namespace Design {
// The colour for errors: failed-state dots, destructive actions and error text accents.
QColor errorColor();
// A calm amber for things that need attention but have not failed, such as a missing optional
// download: notice glyphs and short status words, never whole paragraphs.
QColor warningColor();
} // namespace Design

// A button whose action deletes or discards something, such as "Clear all". While destructive
// (the default) it is filled with the error colour; otherwise it is an ordinary GlassButton, so a
// two-step control can arm itself. Its "role" property reads "destructive" while armed.
class DestructiveButton : public GlassButton {
  protected:
    void paintEvent(QPaintEvent *) override;

  public:
    explicit DestructiveButton(const QString &text = {}, QWidget *parent = nullptr);
    void setDestructive(bool destructive);
    bool isDestructive() const;
};

// A check box whose label wraps onto more lines when the page is narrow (a small window, a
// longer translation), with the box beside its first line, instead of widening the page. It
// stays a QCheckBox, and the whole label toggles it. Settings pages use it for every option.
class WrappingCheckBox : public QCheckBox {
    // One line of the label as the style lays it out (padding, box and spacing included).
    QStyleOptionButton line(int width) const;
    QRect labelArea(int width) const;
    static constexpr int flags =
        Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap | Qt::TextShowMnemonic;

  protected:
    void paintEvent(QPaintEvent *) override;
    // The box and the lines of the label, not the empty space after them.
    bool hitButton(const QPoint &point) const override;

  public:
    explicit WrappingCheckBox(const QString &text = {}, QWidget *parent = nullptr);
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override;
    QSize sizeHint() const override;
    // As narrow as its longest word, so a long label never forces a page wider than its window.
    QSize minimumSizeHint() const override;
};

// An on/off switch: a capsule track with a sliding knob, in the accent colour when on. It stays a
// QCheckBox, so `toggled`, `isChecked` and accessibility keep their meaning. Give it an
// accessible name: it draws no text.
class GlassSwitch : public QCheckBox {
    QVariantAnimation knob;
    qreal position = 0;

  protected:
    void paintEvent(QPaintEvent *) override;
    bool hitButton(const QPoint &) const override { return true; }

  public:
    explicit GlassSwitch(QWidget *parent = nullptr);
    QSize sizeHint() const override { return {44, 26}; }
    QSize minimumSizeHint() const override { return sizeHint(); }
};
