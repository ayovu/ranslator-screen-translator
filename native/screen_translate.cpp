// Screen translate: Lens-style translation painted over the captured screen.
//
// The overlay freezes the monitor, asks Rust to read and translate it
// (`screen_translate_request`), and paints each translated block over its original: the block is
// filled with the background colour sampled around it and the translation is drawn in the colour
// sampled from its glyphs, at the largest size that fits. See docs/design/screen-translate.md.
#include "capture.hpp"
#include "design.hpp"
#include "i18n.hpp"
#include "modes.hpp"

#include <QtWidgets>
#include <algorithm>
#include <array>
#include <cstring>
#include <numeric>

namespace {

// Same codes as the translator's language menus; any other code can be typed.
QComboBox *languageBox(const QString &automatic) {
    auto *box = new GlassComboBox;
    box->setEditable(true);
    box->setInsertPolicy(QComboBox::NoInsert);
    box->addItem(automatic, "auto");
    const QList<QPair<QString, QString>> list = {{"English", "en"},
                                                 {"Español", "es"},
                                                 {"Русский", "ru"},
                                                 {"Deutsch", "de"},
                                                 {"Français", "fr"},
                                                 {"Italiano", "it"},
                                                 {"Português", "pt"},
                                                 {"Українська", "uk"},
                                                 {"Polski", "pl"},
                                                 {"中文", "zh"},
                                                 {"日本語", "ja"},
                                                 {"한국어", "ko"},
                                                 {"العربية", "ar"},
                                                 {"हिन्दी", "hi"},
                                                 {"Türkçe", "tr"},
                                                 {"Nederlands", "nl"},
                                                 {"Svenska", "sv"},
                                                 {"Dansk", "da"},
                                                 {"Norsk", "nb"},
                                                 {"Suomi", "fi"},
                                                 {"Čeština", "cs"},
                                                 {"Slovenčina", "sk"},
                                                 {"Română", "ro"},
                                                 {"Magyar", "hu"},
                                                 {"Ελληνικά", "el"},
                                                 {"עברית", "he"},
                                                 {"فارسی", "fa"},
                                                 {"বাংলা", "bn"},
                                                 {"Tiếng Việt", "vi"},
                                                 {"ไทย", "th"},
                                                 {"Bahasa Indonesia", "id"},
                                                 {"Català", "ca"},
                                                 {"Български", "bg"},
                                                 {"Српски", "sr"},
                                                 {"Hrvatski", "hr"}};
    for (const auto &[name, code] : list)
        box->addItem(name, code);
    box->setToolTip(UiText::tr(
        "Choose a language, or type any ISO code / language name supported by your provider."));
    if (auto *edit = box->lineEdit())
        // A name wider than the field shows its beginning, not its scrolled-off end.
        QObject::connect(edit, &QLineEdit::textChanged, edit, [edit] {
            if (!edit->hasFocus())
                edit->setCursorPosition(0);
        });
    return box;
}
QString boxValue(QComboBox *box) {
    return box->currentIndex() >= 0 && box->currentText() == box->itemText(box->currentIndex())
               ? box->currentData().toString()
               : box->currentText().trimmed();
}
void setBoxValue(QComboBox *box, const QString &value) {
    const int index = box->findData(value.isEmpty() ? QString("auto") : value);
    if (index >= 0)
        box->setCurrentIndex(index);
    else
        box->setEditText(value);
}

double luminance(QColor c) {
    auto channel = [](double v) {
        v /= 255.0;
        return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(c.red()) + 0.7152 * channel(c.green()) + 0.0722 * channel(c.blue());
}
double contrast(QColor a, QColor b) {
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}
int distance(QRgb a, QRgb b) {
    return std::abs(qRed(a) - qRed(b)) + std::abs(qGreen(a) - qGreen(b)) +
           std::abs(qBlue(a) - qBlue(b));
}
QColor median(QList<QRgb> pixels) {
    if (pixels.isEmpty())
        return Qt::white;
    auto component = [&pixels](int (*part)(QRgb)) {
        QList<int> values;
        values.reserve(pixels.size());
        for (auto pixel : pixels)
            values.append(part(pixel));
        std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
        return values[values.size() / 2];
    };
    return QColor(component(qRed), component(qGreen), component(qBlue));
}

// Tesseract binarizes the whole screen with one threshold, so light text on a dark header,
// button, card or footer becomes part of a solid blob it does not read. This builds the image
// for a second OCR pass: every large dark region, with the light text it encloses, is inverted
// and stretched to dark text on white; the rest of the screen is blank, which keeps the pass
// fast and free of duplicates. Null when the screen has no such region.
QImage lightTextImage(const QImage &screen) {
    const QImage gray = screen.convertToFormat(QImage::Format_Grayscale8);
    const int w = gray.width(), h = gray.height();
    if (w < 16 || h < 16)
        return {};
    // Backgrounds darker than this count as dark: saturated blue, green, red and orange too.
    constexpr int darkest = 170;
    std::vector<uchar> g(size_t(w) * h);
    for (int y = 0; y < h; ++y)
        std::memcpy(g.data() + size_t(y) * w, gray.constScanLine(y), size_t(w));
    struct Region {
        int area = 0, left = 0, top = 0, right = 0, bottom = 0;
    };
    std::vector<int> label(g.size(), -1);
    std::vector<Region> regions;
    std::vector<int> stack;
    for (int start = 0; start < int(g.size()); ++start) {
        if (g[start] >= darkest || label[start] >= 0)
            continue;
        const int id = int(regions.size());
        Region region{0, w, h, -1, -1};
        label[start] = id;
        stack.push_back(start);
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            const int x = i % w, y = i / w;
            ++region.area;
            region.left = std::min(region.left, x);
            region.right = std::max(region.right, x);
            region.top = std::min(region.top, y);
            region.bottom = std::max(region.bottom, y);
            auto visit = [&](int j) {
                if (g[j] < darkest && label[j] < 0) {
                    label[j] = id;
                    stack.push_back(j);
                }
            };
            if (x > 0)
                visit(i - 1);
            if (x + 1 < w)
                visit(i + 1);
            if (y > 0)
                visit(i - w);
            if (y + 1 < h)
                visit(i + w);
        }
        regions.push_back(region);
    }
    // A background is large and solid; glyphs, rules and frames around light boxes are not.
    std::vector<int> slot(regions.size(), -1);
    int backgrounds = 0;
    for (size_t id = 0; id < regions.size(); ++id) {
        const auto &r = regions[id];
        const int bw = r.right - r.left + 1, bh = r.bottom - r.top + 1;
        if (r.area >= 1200 && bw >= 16 && bh >= 16 && r.area >= 0.3 * bw * bh)
            slot[id] = backgrounds++;
    }
    if (!backgrounds)
        return {};
    auto background = [&](int i) { return label[i] >= 0 && slot[label[i]] >= 0; };
    std::vector<std::array<int, darkest>> histograms(size_t(backgrounds),
                                                     std::array<int, darkest>{});
    for (size_t i = 0; i < g.size(); ++i)
        if (background(int(i)))
            ++histograms[size_t(slot[label[i]])][g[i]];
    std::vector<int> levels;
    for (const auto &histogram : histograms) {
        const int total = std::accumulate(histogram.begin(), histogram.end(), 0);
        int seen = 0, level = 0;
        while (level < darkest - 1 && (seen += histogram[level]) < total / 2)
            ++level;
        levels.push_back(level);
    }
    // Everything reachable from the screen edge without crossing a dark background is outside;
    // the rest is a background or the light text it encloses.
    std::vector<uchar> outside(g.size(), 0);
    auto seed = [&](int i) {
        if (!outside[i] && !background(i)) {
            outside[i] = 1;
            stack.push_back(i);
        }
    };
    for (int x = 0; x < w; ++x) {
        seed(x);
        seed((h - 1) * w + x);
    }
    for (int y = 0; y < h; ++y) {
        seed(y * w);
        seed(y * w + w - 1);
    }
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        const int x = i % w, y = i / w;
        if (x > 0)
            seed(i - 1);
        if (x + 1 < w)
            seed(i + 1);
        if (y > 0)
            seed(i - w);
        if (y + 1 < h)
            seed(i + w);
    }
    QImage out(w, h, QImage::Format_Grayscale8);
    out.fill(255);
    qint64 inside = 0;
    for (int y = 0; y < h; ++y) {
        uchar *row = out.scanLine(y);
        int level = levels.front();
        for (int x = 0; x < w; ++x) {
            const int i = y * w + x;
            if (background(i))
                level = levels[size_t(slot[label[i]])];
            if (outside[i])
                continue;
            ++inside;
            // The region's own colour turns white; lighter text turns dark in proportion.
            const int lighter = g[i] - level;
            row[x] = lighter <= 0
                         ? 255
                         : uchar(255 - std::min(255, lighter * 255 / std::max(48, 255 - level)));
        }
    }
    return inside * 500 >= qint64(w) * h ? out : QImage();
}

// Rebuilds the background under a text block from the pixels around `area` (image pixels):
// each side's colours are sampled in a band just outside it, smoothed against glyphs that
// cross the band, and the inside is the Coons patch between the four sides. That reproduces
// flat fills and linear gradients exactly and blends smoothly over photos; the band's own
// grain is added back so a patch on a photo does not look like plastic.
QImage backgroundPatch(const QImage &image, const QRect &area, quint32 seed) {
    const int w = area.width(), h = area.height();
    if (w < 2 || h < 2 || image.isNull())
        return {};
    struct Rgb {
        float r = 0, g = 0, b = 0;
    };
    auto pixel = [&image](int x, int y) {
        return image.pixel(std::clamp(x, 0, image.width() - 1),
                           std::clamp(y, 0, image.height() - 1));
    };
    QList<float> residuals;
    // Samples one side: `length` positions along (dx, dy) from `origin`, `outward` per band row.
    auto side = [&](QPoint origin, QPoint along, QPoint outward, int length) {
        std::vector<Rgb> curve(static_cast<size_t>(length));
        QList<int> r, g, b;
        for (int i = 0; i < length; ++i) {
            r.clear();
            g.clear();
            b.clear();
            for (int band = 1; band <= 3; ++band)
                for (int k = -3; k <= 3; ++k) {
                    const QPoint at = origin + along * (i + k) + outward * band;
                    const QRgb c = pixel(at.x(), at.y());
                    r << qRed(c);
                    g << qGreen(c);
                    b << qBlue(c);
                }
            auto mid = [](QList<int> &v) {
                std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                return float(v[v.size() / 2]);
            };
            curve[size_t(i)] = {mid(r), mid(g), mid(b)};
        }
        // A running median removes glyphs and thin rules; a box filter smooths what remains.
        auto smooth = [length](std::vector<Rgb> values, int radius, bool medianFilter) {
            std::vector<Rgb> result(values.size());
            for (int i = 0; i < length; ++i) {
                QList<float> r, g, b;
                for (int k = std::max(0, i - radius); k <= std::min(length - 1, i + radius); ++k) {
                    r << values[size_t(k)].r;
                    g << values[size_t(k)].g;
                    b << values[size_t(k)].b;
                }
                auto reduce = [medianFilter](QList<float> &v) {
                    if (!medianFilter)
                        return std::accumulate(v.begin(), v.end(), 0.0f) / float(v.size());
                    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                    return v[v.size() / 2];
                };
                result[size_t(i)] = {reduce(r), reduce(g), reduce(b)};
            }
            return result;
        };
        const auto smoothed = smooth(smooth(curve, 7, true), 4, false);
        for (int i = 0; i < length; i += 2) {
            const QRgb c =
                pixel((origin + along * i + outward).x(), (origin + along * i + outward).y());
            residuals << std::abs(0.3f * (qRed(c) - smoothed[size_t(i)].r) +
                                  0.59f * (qGreen(c) - smoothed[size_t(i)].g) +
                                  0.11f * (qBlue(c) - smoothed[size_t(i)].b));
        }
        return smoothed;
    };
    const auto top = side(area.topLeft(), {1, 0}, {0, -1}, w);
    const auto bottom = side(area.bottomLeft(), {1, 0}, {0, 1}, w);
    auto left = side(area.topLeft(), {0, 1}, {-1, 0}, h);
    auto right = side(area.topRight(), {0, 1}, {1, 0}, h);
    // A side that runs through neighbouring text (words OCR missed, a label right next to the
    // block) is all glyphs; where it strays from the line between the top and bottom bands'
    // ends, which cross the line gaps instead, that line is used.
    auto settle = [h](std::vector<Rgb> &edge, Rgb from, Rgb to) {
        for (int i = 0; i < h; ++i) {
            const float v = h > 1 ? float(i) / float(h - 1) : 0;
            const Rgb expected{from.r + (to.r - from.r) * v, from.g + (to.g - from.g) * v,
                               from.b + (to.b - from.b) * v};
            auto &c = edge[size_t(i)];
            if (std::abs(c.r - expected.r) + std::abs(c.g - expected.g) +
                    std::abs(c.b - expected.b) >
                60)
                c = expected;
        }
    };
    settle(left, top.front(), bottom.front());
    settle(right, top.back(), bottom.back());
    // Grain: the typical deviation around the smoothed border (median absolute deviation),
    // capped so a busy photo does not turn into static.
    std::nth_element(residuals.begin(), residuals.begin() + residuals.size() / 2, residuals.end());
    const float grain =
        residuals.isEmpty() ? 0 : std::min(14.0f, residuals[residuals.size() / 2] * 1.48f);
    QRandomGenerator random(seed);
    QImage patch(w, h, QImage::Format_RGB32);
    const Rgb c00 = top.front(), c10 = top.back(), c01 = bottom.front(), c11 = bottom.back();
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<QRgb *>(patch.scanLine(y));
        const float v = h > 1 ? float(y) / float(h - 1) : 0;
        for (int x = 0; x < w; ++x) {
            const float u = w > 1 ? float(x) / float(w - 1) : 0;
            auto channel = [&](float Rgb::*part) {
                return (1 - v) * top[size_t(x)].*part + v * bottom[size_t(x)].*part +
                       (1 - u) * left[size_t(y)].*part + u * right[size_t(y)].*part -
                       ((1 - u) * (1 - v) * c00.*part + u * (1 - v) * c10.*part +
                        (1 - u) * v * c01.*part + u * v * c11.*part);
            };
            float noise = 0;
            if (grain > 0.5f) {
                // Two uniforms approximate a soft, zero-mean grain.
                noise = (float(random.generateDouble() + random.generateDouble()) - 1.0f) * grain *
                        1.2f;
            }
            auto byte = [noise](float value) {
                return std::clamp(int(value + noise + 0.5f), 0, 255);
            };
            row[x] = qRgb(byte(channel(&Rgb::r)), byte(channel(&Rgb::g)), byte(channel(&Rgb::b)));
        }
    }
    return patch;
}

struct Block {
    int id = 0;
    QRectF rect;         // image pixels
    QList<QRectF> lines; // image pixels
    QString original, translation, source, target, error, align;
    enum State { Pending, Translated, Unchanged, Failed } state = Pending;
    bool translate = true, bold = false;
    QColor background, ink;
    // Typography of the original in image pixels: font size, first baseline, line pitch, and
    // the share of glyph pixels (heavier type covers more of its box).
    double size = 0, baseline = 0, pitch = 0, coverage = 0;
    // Mean horizontal run of glyph pixels relative to the font size: about 0.11-0.13 for
    // regular text and 0.19-0.21 for bold (Noto Sans, 13-40 px).
    double stroke = 0;
    // Layout in widget coordinates, recomputed when the text or size changes.
    QRectF box;
    // The rebuilt background under `box` and where it is drawn (box aligned to image pixels).
    QImage patch;
    QRectF patchBox;
    QList<std::shared_ptr<QTextLayout>> layouts;
    bool laidOut = false;
    QString display() const { return state == Translated ? translation : original; }
};

// Where the user left the toolbar, as fractions of the free space (for the session).
QPointF barFraction{.5, -1};

// The overlay's controls, in the snapshot toolbar's style: translucent at rest so the screen
// below stays readable, solid under the pointer, while dragged or holding focus; moved by its
// grip or background; a thin line shows translation progress.
class ScreenTranslateBar : public GlassSurface {
    bool dragging = false;
    QPoint dragOffset;
    double progress = -1;
    bool drag(QWidget *handle, QEvent *event) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        switch (event->type()) {
        case QEvent::MouseButtonPress:
            if (mouse->button() != Qt::LeftButton)
                return false;
            dragging = true;
            dragOffset = mouse->globalPosition().toPoint() - pos();
            handle->setCursor(Qt::ClosedHandCursor);
            update();
            return true;
        case QEvent::MouseMove:
        case QEvent::MouseButtonRelease:
            if (!dragging)
                return false;
            moveWithin(mouse->globalPosition().toPoint() - dragOffset);
            if (event->type() == QEvent::MouseButtonRelease) {
                dragging = false;
                handle->setCursor(Qt::OpenHandCursor);
                update();
                if (moved)
                    moved();
            }
            return true;
        case QEvent::MouseButtonDblClick:
            // Double-clicking the grip returns the bar to its default place.
            barFraction = {.5, -1};
            if (reset)
                reset();
            return true;
        default:
            return false;
        }
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto &theme = Design::theme();
        const bool solid = theme.reducedTransparency || theme.highContrast || underMouse() ||
                           dragging || isAncestorOf(QApplication::focusWidget());
        const int alpha = solid ? 246 : 188;
        const QRectF frame = QRectF(rect()).adjusted(.7, .7, -.7, -.7);
        p.setBrush(theme.dark ? QColor(38, 38, 42, alpha) : QColor(250, 250, 252, alpha));
        p.setPen(QPen(theme.dark ? QColor(255, 255, 255, 28) : QColor(0, 0, 0, 22), 1));
        p.drawRoundedRect(frame, 16, 16);
        if (progress >= 0) {
            // Progress runs along the bottom edge, inside the rounded corners.
            const QRectF track(frame.left() + 16, frame.bottom() - 4, frame.width() - 32, 2.5);
            p.setPen(Qt::NoPen);
            p.setBrush(theme.dark ? QColor(255, 255, 255, 30) : QColor(0, 0, 0, 22));
            p.drawRoundedRect(track, 1.25, 1.25);
            p.setBrush(theme.accent);
            p.drawRoundedRect(
                QRectF(track.topLeft(),
                       QSizeF(std::max(2.5, track.width() * progress), track.height())),
                1.25, 1.25);
        }
    }
    void enterEvent(QEnterEvent *event) override {
        GlassSurface::enterEvent(event);
        update();
    }
    void leaveEvent(QEvent *event) override {
        GlassSurface::leaveEvent(event);
        update();
    }
    bool event(QEvent *event) override {
        if (drag(this, event))
            return true;
        return GlassSurface::event(event);
    }
    bool eventFilter(QObject *object, QEvent *event) override {
        if (object == grip && drag(grip, event))
            return true;
        return GlassSurface::eventFilter(object, event);
    }

  public:
    QLabel *grip;
    std::function<void()> moved, reset;
    explicit ScreenTranslateBar(QWidget *parent) : GlassSurface(parent) {
        setObjectName("screenTranslateBar");
        setProperty("overlayToolbar", true);
        setAttribute(Qt::WA_Hover);
        setAttribute(Qt::WA_NoMousePropagation);
        setCursor(Qt::OpenHandCursor);
        grip = new QLabel("⋮⋮", this);
        grip->setObjectName("screenTranslateBarGrip");
        grip->setAccessibleName(UiText::tr("Move the toolbar"));
        grip->setToolTip(UiText::tr("Drag to move · Double-click to reset"));
        grip->setCursor(Qt::OpenHandCursor);
        grip->setAlignment(Qt::AlignCenter);
        grip->setFixedSize(22, 30);
        grip->installEventFilter(this);
    }
    void setProgress(double value) {
        if (progress != value) {
            progress = value;
            update();
        }
    }
    void moveWithin(QPoint point) {
        if (!parentWidget())
            return;
        const auto area = parentWidget()->rect().adjusted(8, 8, -8, -8);
        move(std::clamp(point.x(), area.left(), std::max(area.left(), area.right() - width())),
             std::clamp(point.y(), area.top(), std::max(area.top(), area.bottom() - height())));
    }
    bool isDragging() const { return dragging; }
};

class ScreenTranslateView : public QWidget {
    QImage image;
    QString path, session, target;
    QList<Block> blocks;
    bool showOriginal = false, peeking = false, finished = false, hoverBubble = false;
    // `selected` shows its original in the bubble; `focused` is the keyboard's block.
    int hovered = -1, selected = -1, focused = -1;
    int barAnchor = 0;
    QVariantAnimation shimmer;
    ScreenTranslateBar *toolbar = nullptr;
    GlassSurface *bubble = nullptr;
    QLabel *status = nullptr, *bubbleCaption = nullptr, *bubbleText = nullptr;
    QComboBox *language = nullptr;
    QPushButton *original = nullptr, *copyAll = nullptr;

    QRectF imageRect() const {
        if (image.isNull())
            return rect();
        const auto fitted = QSizeF(image.size()).scaled(QSizeF(size()), Qt::KeepAspectRatio);
        return {QPointF((width() - fitted.width()) / 2, (height() - fitted.height()) / 2), fitted};
    }
    double scale() const { return image.isNull() ? 1 : imageRect().width() / image.width(); }
    QRectF map(const QRectF &raw) const {
        const auto area = imageRect();
        return {area.topLeft() + raw.topLeft() * scale(), raw.size() * scale()};
    }
    bool originalVisible() const { return showOriginal || peeking; }

    void sampleColors(Block &block) const {
        const double pad = std::max(2.0, block.size * 0.15);
        const QRect outer =
            block.rect.adjusted(-pad, -pad, pad, pad).toAlignedRect().intersected(image.rect());
        QList<QRgb> border;
        const int step = std::max(1, (outer.width() + outer.height()) / 300);
        for (int x = outer.left(); x <= outer.right(); x += step) {
            border.append(image.pixel(x, outer.top()));
            border.append(image.pixel(x, outer.bottom()));
        }
        for (int y = outer.top(); y <= outer.bottom(); y += step) {
            border.append(image.pixel(outer.left(), y));
            border.append(image.pixel(outer.right(), y));
        }
        block.background = median(border);
        const QRgb background = block.background.rgb();
        QList<QPair<int, QRgb>> glyphs;
        int samples = 0, strongest = 0;
        for (const auto &line : block.lines) {
            const QRect area = line.toAlignedRect().intersected(image.rect());
            const int stride =
                std::max(1, int(std::sqrt(double(area.width()) * area.height() / 1600)));
            for (int y = area.top(); y <= area.bottom(); y += stride)
                for (int x = area.left(); x <= area.right(); x += stride) {
                    const QRgb pixel = image.pixel(x, y);
                    const int d = distance(pixel, background);
                    ++samples;
                    strongest = std::max(strongest, d);
                    if (d > 60)
                        glyphs.append({d, pixel});
                }
        }
        // The most distinct pixels are glyph cores; anti-aliased edges blend into the background.
        std::sort(glyphs.begin(), glyphs.end(),
                  [](const auto &a, const auto &b) { return a.first > b.first; });
        QList<QRgb> core;
        int ink = 0;
        for (int i = 0; i < glyphs.size(); ++i) {
            if (i < std::max<qsizetype>(1, glyphs.size() / 3))
                core.append(glyphs[i].second);
            ink += glyphs[i].first > strongest / 2;
        }
        block.coverage = samples ? double(ink) / samples : 0;
        const int half = std::max(40, strongest / 2);
        qint64 runs = 0, total = 0;
        for (const auto &line : block.lines) {
            const QRect area = line.toAlignedRect().intersected(image.rect());
            const int rowStep = std::max(1, area.height() / 16);
            for (int y = area.top(); y <= area.bottom(); y += rowStep) {
                int run = 0;
                for (int x = area.left(); x <= area.right() + 1; ++x) {
                    if (x <= area.right() && distance(image.pixel(x, y), background) > half) {
                        ++run;
                    } else if (run) {
                        ++runs;
                        total += run;
                        run = 0;
                    }
                }
            }
        }
        block.stroke = runs && block.size > 0 ? double(total) / double(runs) / block.size : 0;
        block.ink = core.isEmpty() ? QColor() : median(core);
        if (!block.ink.isValid() || contrast(block.ink, block.background) < 3.0)
            block.ink =
                contrast(Qt::black, block.background) >= contrast(Qt::white, block.background)
                    ? QColor("#111111")
                    : QColor("#fafafa");
    }

    // Sets the text on the original's baseline grid at `pixels`; returns the bottom of the text.
    double setText(Block &block, double pixels, double width) const {
        QFont font = Design::textFont(this->font(), block.target);
        font.setWeight(block.bold ? QFont::DemiBold : QFont::Normal);
        font.setPixelSize(std::max(1, int(std::round(pixels))));
        const QFontMetricsF metrics(font);
        const double original = block.size * scale();
        // Keep the cap line where the original's was; scale the line pitch with the font.
        const double capTop = map(QRectF(0, block.baseline, 1, 1)).top() - original * 0.73;
        const double ratio = block.pitch > 0 ? block.pitch / block.size : 1.22;
        const double pitch = std::max(metrics.height() * 0.95, pixels * ratio);
        double baseline = capTop + metrics.capHeight();
        const bool centred = block.align == "center";
        const double left = block.box.left() - (centred ? (width - block.box.width()) / 2 : 0);
        block.layouts.clear();
        double bottom = baseline;
        bool first = true;
        QTextOption option(centred ? Qt::AlignHCenter : Qt::AlignLeft);
        option.setWrapMode(QTextOption::WordWrap);
        for (const auto &paragraph : block.display().split('\n')) {
            auto layout = std::make_shared<QTextLayout>(paragraph, font);
            layout->setTextOption(option);
            layout->setCacheEnabled(true);
            layout->beginLayout();
            for (QTextLine line = layout->createLine(); line.isValid();
                 line = layout->createLine()) {
                line.setLineWidth(width);
                if (!first)
                    baseline += pitch;
                first = false;
                line.setPosition(QPointF(left, baseline - line.ascent()));
                bottom = std::max(bottom, baseline + line.descent());
                if (line.naturalTextWidth() > width + 0.5)
                    bottom = 1e9; // A word wider than the block: try a smaller size.
            }
            layout->endLayout();
            block.layouts.append(layout);
        }
        return bottom;
    }

    void layoutBlock(Block &block) {
        block.laidOut = true;
        const double s = scale();
        const double pad = std::max(2.0, block.size * 0.12) * s;
        const QRectF patch = map(block.rect).adjusted(-pad, -pad * 0.7, pad, pad * 0.7);
        block.box = patch;
        // Translations are often longer: shrink to fit, but never below a readable minimum.
        const double original = block.size * s;
        const double smallest = std::max(8.0, original * 0.55);
        const double width = patch.width() * 1.03;
        double chosen = smallest;
        for (double pixels = std::max(8.0, original); pixels >= smallest;
             pixels -= std::max(0.5, pixels * 0.04)) {
            if (setText(block, pixels, width) <= patch.bottom() + patch.height() * 0.06) {
                chosen = pixels;
                break;
            }
        }
        double bottom = setText(block, chosen, width);
        if (bottom > 1e8) {
            // Even the smallest size has an unbreakable word: let it widen the patch.
            double widest = width;
            for (const auto &layout : block.layouts)
                for (int i = 0; i < layout->lineCount(); ++i)
                    widest = std::max(widest, layout->lineAt(i).naturalTextWidth() + 2);
            bottom = setText(block, chosen, widest);
        }
        // Text that still does not fit extends the patch rather than being clipped.
        for (const auto &layout : block.layouts)
            for (int i = 0; i < layout->lineCount(); ++i) {
                block.box |=
                    layout->lineAt(i).naturalTextRect().adjusted(-pad * 0.5, 0, pad * 0.5, 0);
            }
        if (bottom + pad * 0.7 > block.box.bottom())
            block.box.setBottom(bottom + pad * 0.7);
        const auto area = imageRect();
        const QRect source =
            QRectF((block.box.topLeft() - area.topLeft()) / s, block.box.size() / s)
                .toAlignedRect()
                .intersected(image.rect());
        block.patch = backgroundPatch(image, source, quint32(block.id * 7919 + 17));
        block.patchBox = map(QRectF(source));
    }

    void paintBlock(QPainter &p, Block &block) {
        if (!block.laidOut)
            layoutBlock(block);
        const QRectF box = block.box;
        if (!block.patch.isNull()) {
            // The rebuilt background continues the surroundings, so it needs no outline.
            p.drawImage(block.patchBox, block.patch);
        } else {
            const double radius = std::min(6.0, box.height() / 4);
            p.setPen(Qt::NoPen);
            p.setBrush(block.background);
            p.drawRoundedRect(box, radius, radius);
        }
        p.setPen(block.ink);
        for (const auto &layout : block.layouts)
            layout->draw(&p, QPointF());
    }

    void paintPending(QPainter &p, const Block &block, double phase) {
        const double pad = std::max(2.0, block.size * 0.12) * scale();
        const QRectF box = map(block.rect).adjusted(-pad, -pad * 0.7, pad, pad * 0.7);
        const double radius = std::min(6.0, box.height() / 3);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(72, 127, 242, 34));
        p.drawRoundedRect(box, radius, radius);
        if (!Design::theme().reducedMotion) {
            // One sweep crosses the whole screen, so every block shimmers in step.
            const double x = -width() * 0.3 + phase * width() * 1.6;
            QLinearGradient sweep(x - 160, 0, x + 160, 0);
            sweep.setColorAt(0, QColor(255, 255, 255, 0));
            sweep.setColorAt(0.5, QColor(255, 255, 255, 120));
            sweep.setColorAt(1, QColor(255, 255, 255, 0));
            p.setBrush(sweep);
            p.drawRoundedRect(box, radius, radius);
        }
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(110, 160, 255, 170), 1.2));
        p.drawRoundedRect(box, radius, radius);
    }

    int blockAt(QPointF point) const {
        for (int i = blocks.size() - 1; i >= 0; --i) {
            const auto &block = blocks[i];
            const QRectF box = block.laidOut ? block.box : map(block.rect);
            if (box.adjusted(-4, -4, 4, 4).contains(point))
                return i;
        }
        return -1;
    }
    bool pending() const {
        return std::any_of(blocks.begin(), blocks.end(),
                           [](const Block &b) { return b.state == Block::Pending; });
    }
    void updateAnimation() {
        const bool active = (blocks.isEmpty() && !finished) || pending();
        if (active && shimmer.state() != QAbstractAnimation::Running &&
            !Design::theme().reducedMotion)
            shimmer.start();
        else if (!active)
            shimmer.stop();
    }
    void setStatus(const QString &text, bool error = false) {
        if (status->text() == text && status->objectName() == (error ? "error" : "muted"))
            return;
        status->setObjectName(error ? "error" : "muted");
        status->setText(text);
        status->style()->unpolish(status);
        status->style()->polish(status);
        placeToolbar();
    }
    void updateProgress() {
        int done = 0, failed = 0, translated = 0;
        QStringList sources;
        for (const auto &block : blocks) {
            done += block.state != Block::Pending;
            failed += block.state == Block::Failed;
            translated += block.state == Block::Translated;
            const auto source = block.source.toUpper();
            if (block.state == Block::Translated && source != "AUTO" && !source.isEmpty() &&
                !sources.contains(source))
                sources << source;
        }
        copyAll->setEnabled(!blocks.isEmpty());
        if (done < blocks.size()) {
            toolbar->setProgress(double(done) / blocks.size());
            setStatus(UiText::tr("Translating %1/%2…").arg(done).arg(blocks.size()));
            return;
        }
        toolbar->setProgress(-1);
        if (failed && !translated) {
            setStatus(blocks.first().error.isEmpty() ? UiText::tr("Could not translate the screen.")
                                                     : blocks.first().error,
                      true);
            return;
        }
        const QString route = sources.isEmpty()
                                  ? target.toUpper()
                                  : QString("%1 → %2").arg(sources.join(", "), target.toUpper());
        setStatus(failed ? UiText::tr("%1 · Could not translate %2 of %3 blocks · Click one for "
                                      "details")
                               .arg(route)
                               .arg(failed)
                               .arg(blocks.size())
                         : UiText::tr("%1 · Click to copy · Double-click to open").arg(route),
                  failed > 0);
    }
    void showBubble(int index, bool copied) {
        if (index < 0 || index >= blocks.size()) {
            bubble->hide();
            return;
        }
        const auto &block = blocks[index];
        const QString source = block.source.isEmpty() || block.source == "auto"
                                   ? UiText::tr("ORIGINAL")
                                   : UiText::tr("ORIGINAL · %1").arg(block.source.toUpper());
        bubbleCaption->setText(copied ? UiText::tr("%1 · TRANSLATION COPIED").arg(source) : source);
        bubbleText->setText(block.state == Block::Failed ? block.original + "\n\n" + block.error
                                                         : block.original);
        bubbleText->setFont(Design::textFont(font(), block.source));
        bubble->setFixedWidth(int(std::clamp(block.box.width() + 40, 260.0, 520.0)));
        bubble->adjustSize();
        const QRectF anchor = block.laidOut ? block.box : map(block.rect);
        QPoint position(int(anchor.left()), int(anchor.bottom() + 10));
        if (position.y() + bubble->height() > height() - 8)
            position.setY(int(anchor.top() - bubble->height() - 10));
        position.setX(std::clamp(position.x(), 8, std::max(8, width() - bubble->width() - 8)));
        position.setY(std::clamp(position.y(), 8, std::max(8, height() - bubble->height() - 8)));
        bubble->move(position);
        bubble->show();
        bubble->raise();
        toolbar->raise();
    }
    QString allText(bool originals) const {
        auto order = blocks;
        std::sort(order.begin(), order.end(), [](const Block &a, const Block &b) {
            return std::make_pair(a.rect.top(), a.rect.left()) <
                   std::make_pair(b.rect.top(), b.rect.left());
        });
        QStringList parts;
        for (const auto &block : order)
            parts << (originals ? block.original : block.display());
        return parts.join("\n\n");
    }
    void request() {
        finished = false;
        session = QUuid::createUuid().toString(QUuid::Id128);
        for (auto &block : blocks) {
            block.state = Block::Pending;
            block.laidOut = false;
        }
        bubble->hide();
        setStatus(blocks.isEmpty() ? UiText::tr("Reading the screen…")
                                   : UiText::tr("Translating…"));
        QJsonObject message{{"type", "screen_translate_request"},
                            {"session", session},
                            {"path", path},
                            {"target", boxValue(language)}};
        if (!darkPath.isEmpty())
            message["dark_path"] = darkPath;
        Modes::host().send(message);
        updateAnimation();
        update();
    }
    void cancel() {
        if (!finished && !session.isEmpty())
            Modes::host().send({{"type", "screen_translate_cancel"}, {"session", session}});
        finished = true;
    }
    void placeToolbar() {
        if (language && !language->lineEdit()->hasFocus())
            language->lineEdit()->setCursorPosition(0);
        toolbar->adjustSize();
        if (toolbar->isDragging())
            return;
        const QSize free = size() - toolbar->size();
        if (barFraction.y() < 0)
            toolbar->moveWithin(anchorPoint(barAnchor));
        else
            toolbar->moveWithin({int(std::round(barFraction.x() * free.width())),
                                 int(std::round(barFraction.y() * free.height()))});
    }
    // Default places, best first: bottom centre, top centre, then the four corners.
    QPoint anchorPoint(int anchor) const {
        const int margin = 28, w = toolbar->width(), h = toolbar->height();
        const int x[] = {(width() - w) / 2,    (width() - w) / 2,
                         width() - w - margin, margin,
                         width() - w - margin, margin};
        const int y[] = {height() - h - margin, margin, height() - h - margin,
                         height() - h - margin, margin, margin};
        return {x[anchor], y[anchor]};
    }
    // Until the user moves it, the toolbar sits where it covers the least text.
    void chooseToolbarPlace() {
        toolbar->adjustSize();
        // The status grows while translating; reserve its widest form.
        const QSize bar(std::max(toolbar->width(), toolbar->sizeHint().width() + 160),
                        toolbar->height());
        double least = -1;
        for (int anchor = 0; anchor < 6; ++anchor) {
            QPoint at = anchorPoint(anchor);
            if (anchor < 2)
                at.rx() -= (bar.width() - toolbar->width()) / 2;
            else if (anchor == 2 || anchor == 4)
                at.rx() -= bar.width() - toolbar->width();
            const QRectF area = QRectF(at, QSizeF(bar)).adjusted(-12, -12, 12, 12);
            double covered = 0;
            for (const auto &block : blocks) {
                const QRectF common = map(block.rect).intersected(area);
                covered += common.width() * common.height();
            }
            if (least < 0 || covered < least - 1) {
                least = covered;
                barAnchor = anchor;
            }
        }
        placeToolbar();
    }
    void rememberToolbar() {
        const QSize free = size() - toolbar->size();
        barFraction = {free.width() > 0 ? double(toolbar->x()) / free.width() : .5,
                       free.height() > 0 ? double(toolbar->y()) / free.height() : 1};
    }
    QString copyText(int index) const {
        const auto &block = blocks[index];
        return originalVisible() ? block.original : block.display();
    }
    void copyBlock(int index) {
        QApplication::clipboard()->setText(copyText(index));
        selected = index;
        showBubble(index, true);
        update();
    }
    void openInTranslator(int index) {
        // The translator opens behind a full-screen overlay, so the overlay steps aside.
        const QString text = blocks[index].original;
        close();
        if (Modes::host().translateText)
            Modes::host().translateText(text);
    }
    void showMenu(int index, QPoint global) {
        const auto &block = blocks[index];
        QMenu menu(this);
        menu.setObjectName("screenTranslateMenu");
        auto *translation = menu.addAction(UiText::tr("Copy translation"), this, [this, index] {
            QApplication::clipboard()->setText(blocks[index].translation);
            setStatus(UiText::tr("Copied the translation"));
        });
        translation->setEnabled(block.state == Block::Translated);
        menu.addAction(UiText::tr("Copy original"), this, [this, index] {
            QApplication::clipboard()->setText(blocks[index].original);
            setStatus(UiText::tr("Copied the original text"));
        });
        menu.addSeparator();
        menu.addAction(UiText::tr("Open in translator"), this, [this, index] {
            // After the menu has closed: opening closes the overlay that owns it.
            QTimer::singleShot(0, this, [this, index] {
                if (index < blocks.size())
                    openInTranslator(index);
            });
        });
        hovered = index;
        update();
        menu.exec(global);
    }
    void focusBlock(int index) {
        focused = index;
        selected = index;
        showBubble(index, false);
        if (index >= 0)
            setAccessibleDescription(blocks[index].display());
        update();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setRenderHint(QPainter::TextAntialiasing);
        p.fillRect(rect(), QColor(17, 20, 30));
        p.drawImage(imageRect(), image);
        const double phase = shimmer.currentValue().toDouble();
        if (blocks.isEmpty() && !finished) {
            // Reading: a quiet scan line until the first geometry arrives.
            p.fillRect(rect(), QColor(8, 15, 30, 40));
            if (!Design::theme().reducedMotion) {
                const double y = phase * height();
                QLinearGradient scan(0, y - 80, 0, y + 4);
                scan.setColorAt(0, QColor(110, 160, 255, 0));
                scan.setColorAt(1, QColor(110, 160, 255, 70));
                p.fillRect(QRectF(0, y - 80, width(), 84), scan);
            }
        }
        if (!originalVisible()) {
            for (auto &block : blocks) {
                if (block.state == Block::Pending)
                    paintPending(p, block, phase);
                else if (block.state == Block::Translated)
                    paintBlock(p, block);
                else if (block.state == Block::Failed) {
                    // Untranslated text stays readable; a dashed outline invites a click for why.
                    const double pad = std::max(2.0, block.size * 0.12) * scale();
                    p.setBrush(Qt::NoBrush);
                    p.setPen(QPen(QColor(214, 92, 117, 200), 1.5, Qt::DashLine));
                    p.drawRoundedRect(map(block.rect).adjusted(-pad, -pad * 0.7, pad, pad * 0.7), 5,
                                      5);
                }
            }
        }
        for (const int index : {hovered, bubble->isVisible() ? selected : -1, focused}) {
            if (index < 0 || index >= blocks.size())
                continue;
            const auto &block = blocks[index];
            const QRectF box = (block.laidOut && !originalVisible() ? block.box : map(block.rect))
                                   .adjusted(-3, -3, 3, 3);
            if (index == hovered) {
                QColor wash = Design::theme().accent;
                wash.setAlpha(26);
                p.setPen(Qt::NoPen);
                p.setBrush(wash);
                p.drawRoundedRect(box, 6, 6);
            }
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(10, 25, 45, 120), 3));
            p.drawRoundedRect(box, 6, 6);
            p.setPen(QPen(Design::theme().accent.lighter(130), 1.5));
            p.drawRoundedRect(box, 6, 6);
        }
    }
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        for (auto &block : blocks)
            block.laidOut = false;
        if (blocks.isEmpty())
            placeToolbar();
        else
            chooseToolbarPlace();
    }
    bool focusNextPrevChild(bool next) override {
        // Tab and Shift+Tab walk the blocks in reading order; the toolbar keeps its own focus.
        if (!hasFocus() || blocks.isEmpty())
            return QWidget::focusNextPrevChild(next);
        const int count = int(blocks.size());
        focusBlock(focused < 0 ? (next ? 0 : count - 1)
                               : (focused + (next ? 1 : -1) + count) % count);
        return true;
    }
    void keyPressEvent(QKeyEvent *event) override {
        const bool hasBlock = focused >= 0 && focused < blocks.size();
        if (event->key() == Qt::Key_Escape) {
            if (bubble->isVisible() || focused >= 0) {
                bubble->hide();
                selected = focused = -1;
                update();
                return;
            }
            close();
        } else if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) && hasBlock) {
            openInTranslator(focused);
        } else if ((event->key() == Qt::Key_Menu ||
                    (event->key() == Qt::Key_F10 && event->modifiers() & Qt::ShiftModifier)) &&
                   hasBlock) {
            const auto &block = blocks[focused];
            const QRectF box = block.laidOut ? block.box : map(block.rect);
            showMenu(focused, mapToGlobal(box.bottomLeft().toPoint()));
        } else if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) {
            peeking = true;
            update();
        } else if (event->matches(QKeySequence::Copy)) {
            // The focused block, or everything.
            if (hasBlock) {
                copyBlock(focused);
                return;
            }
            QApplication::clipboard()->setText(allText(originalVisible()));
            setStatus(UiText::tr("Copied all text"));
        } else
            QWidget::keyPressEvent(event);
    }
    void keyReleaseEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) {
            peeking = false;
            update();
        } else
            QWidget::keyReleaseEvent(event);
    }
    void mouseMoveEvent(QMouseEvent *event) override {
        const int next = blockAt(event->position());
        if (next != hovered) {
            hovered = next;
            setCursor(next >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
            if (hoverBubble && selected < 0)
                showBubble(next, false);
            update();
        }
    }
    void leaveEvent(QEvent *) override {
        hovered = -1;
        update();
    }
    void mousePressEvent(QMouseEvent *event) override {
        setFocus();
        const int index = blockAt(event->position());
        if (event->button() == Qt::RightButton) {
            // A block offers its actions; anywhere else right-click leaves, as before.
            if (index >= 0)
                showMenu(index, event->globalPosition().toPoint());
            else
                close();
            return;
        }
        focused = -1;
        selected = index;
        if (selected < 0) {
            bubble->hide();
            update();
            return;
        }
        copyBlock(selected);
    }
    void mouseDoubleClickEvent(QMouseEvent *event) override {
        const int index = blockAt(event->position());
        if (event->button() == Qt::LeftButton && index >= 0)
            openInTranslator(index);
        else
            QWidget::mouseDoubleClickEvent(event);
    }
    void closeEvent(QCloseEvent *event) override {
        cancel();
        QFile::remove(path);
        if (!darkPath.isEmpty())
            QFile::remove(darkPath);
        QWidget::closeEvent(event);
    }

  public:
    double ocrScale = 1;
    QString darkPath;
    ScreenTranslateView(QImage frozen, QString imagePath, const QJsonObject &options)
        : image(std::move(frozen)), path(std::move(imagePath)) {
        setObjectName("screenTranslateOverlay");
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        setWindowTitle(UiText::tr("Ranslator — translate screen"));
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        hoverBubble = options["show_original_on_hover"].toBool(false);
        shimmer.setStartValue(0.0);
        shimmer.setEndValue(1.0);
        shimmer.setDuration(1600);
        shimmer.setLoopCount(-1);
        connect(&shimmer, &QVariantAnimation::valueChanged, this, [this] { update(); });

        toolbar = new ScreenTranslateBar(this);
        toolbar->moved = [this] { rememberToolbar(); };
        toolbar->reset = [this] { placeToolbar(); };
        auto *row = new QHBoxLayout(toolbar);
        row->setContentsMargins(8, 10, 12, 10);
        row->setSpacing(8);
        row->addWidget(toolbar->grip);
        status = new QLabel(UiText::tr("Reading the screen…"));
        status->setObjectName("muted");
        status->setTextFormat(Qt::PlainText);
        status->setMinimumWidth(260);
        status->setMaximumWidth(420);
        row->addWidget(status, 1);
        language = languageBox(UiText::tr("Preferred language"));
        language->setObjectName("screenTranslateTarget");
        language->setAccessibleName(UiText::tr("Translate the screen into"));
        language->setMinimumWidth(170);
        setBoxValue(language, options["target"].toString("auto"));
        row->addWidget(language);
        original = new GlassButton(UiText::tr("Show original"));
        original->setObjectName("screenTranslateOriginal");
        original->setCheckable(true);
        original->setToolTip(UiText::tr("Show the original screen. Hold Space to peek."));
        row->addWidget(original);
        copyAll = new GlassButton(UiText::tr("Copy all"));
        copyAll->setObjectName("screenTranslateCopy");
        copyAll->setEnabled(false);
        copyAll->setToolTip(UiText::tr("Copy all translated text"));
        row->addWidget(copyAll);
        auto *close = new GlassButton;
        close->setProperty("glyph", "close");
        close->setProperty("quiet", true);
        close->setFixedSize(34, 34);
        close->setAccessibleName(UiText::tr("Close (Esc)"));
        close->setToolTip(close->accessibleName());
        row->addWidget(close);
        for (auto *button : toolbar->findChildren<QPushButton *>())
            button->setCursor(Qt::PointingHandCursor);

        bubble = new GlassSurface(this);
        bubble->setObjectName("screenTranslateOriginalBubble");
        bubble->setProperty("overlayToolbar", true);
        auto *bubbleLayout = new QVBoxLayout(bubble);
        bubbleLayout->setContentsMargins(18, 12, 18, 14);
        bubbleLayout->setSpacing(4);
        bubbleCaption = new QLabel;
        bubbleCaption->setObjectName("muted");
        bubbleText = new QLabel;
        bubbleText->setWordWrap(true);
        bubbleText->setTextFormat(Qt::PlainText);
        bubbleText->setTextInteractionFlags(Qt::TextSelectableByMouse);
        bubbleLayout->addWidget(bubbleCaption);
        bubbleLayout->addWidget(bubbleText);
        bubble->hide();

        connect(original, &QPushButton::toggled, this, [this](bool checked) {
            showOriginal = checked;
            update();
        });
        connect(copyAll, &QPushButton::clicked, this, [this] {
            QApplication::clipboard()->setText(allText(originalVisible()));
            setStatus(UiText::tr("Copied all text"));
        });
        connect(close, &QPushButton::clicked, this, &QWidget::close);
        auto retarget = [this] {
            if (boxValue(language) != requestedTarget) {
                requestedTarget = boxValue(language);
                request();
            }
        };
        connect(language, &QComboBox::activated, this, retarget);
        connect(language->lineEdit(), &QLineEdit::editingFinished, this, retarget);
        requestedTarget = boxValue(language);
        placeToolbar();
    }
    QString requestedTarget;
    void start() { request(); }

    bool receive(const QJsonObject &message) {
        if (message["session"].toString() != session)
            return true; // Late results of an earlier target or a closed overlay.
        const auto type = message["type"].toString();
        if (type == "screen_translate_blocks") {
            target = message["target"].toString();
            blocks.clear();
            for (const auto value : message["blocks"].toArray()) {
                const auto object = value.toObject();
                Block block;
                block.id = object["id"].toInt();
                auto rectOf = [this](const QJsonArray &a) {
                    return QRectF(a[0].toDouble() / ocrScale, a[1].toDouble() / ocrScale,
                                  a[2].toDouble() / ocrScale, a[3].toDouble() / ocrScale);
                };
                block.rect = rectOf(object["rect"].toArray());
                for (const auto line : object["lines"].toArray())
                    block.lines.append(rectOf(line.toArray()));
                if (block.lines.isEmpty())
                    block.lines.append(block.rect);
                // Older or partial messages: estimate from the boxes alone.
                block.size =
                    object["size"].toDouble(block.lines.first().height() * ocrScale / 0.8) /
                    ocrScale;
                block.baseline =
                    object["baseline"].toDouble(block.lines.first().bottom() * ocrScale) / ocrScale;
                block.pitch = object["pitch"].toDouble(0) / ocrScale;
                block.original = object["text"].toString();
                block.source = object["source"].toString();
                block.align = object["align"].toString("left");
                block.translate = object["translate"].toBool(true);
                block.target = target;
                block.state = block.translate ? Block::Pending : Block::Unchanged;
                sampleColors(block);
                blocks.append(block);
            }
            // Stroke width relative to the font size separates bold from regular type.
            for (auto &block : blocks)
                block.bold = block.stroke >= 0.16;
            chooseToolbarPlace();
            setAccessibleDescription(allText(true));
            updateProgress();
        } else if (type == "screen_translate_block") {
            for (auto &block : blocks) {
                if (block.id != message["id"].toInt())
                    continue;
                block.laidOut = false;
                if (message.contains("error")) {
                    block.state = Block::Failed;
                    block.error = message["error"].toString();
                } else if (message["unchanged"].toBool()) {
                    block.state = Block::Unchanged;
                } else {
                    block.state = Block::Translated;
                    block.translation = message["text"].toString();
                    if (const auto source = message["source"].toString();
                        !source.isEmpty() && source != "auto")
                        block.source = source;
                }
            }
            updateProgress();
        } else if (type == "screen_translate_done") {
            finished = true;
            updateProgress();
        } else if (type == "screen_translate_error") {
            finished = true;
            for (auto &block : blocks)
                if (block.state == Block::Pending)
                    block.state = Block::Failed;
            setStatus(message["text"].toString(), true);
        }
        updateAnimation();
        update();
        return true;
    }
};

QPointer<ScreenTranslateView> current;

} // namespace

namespace ScreenTranslate {
void start() { Modes::host().capture("screen_translate"); }
void captured(const QImage &image, QScreen *screen) {
    if (current)
        current->close();
    const auto &host = Modes::host();
    if (image.isNull()) {
        if (host.status)
            host.status(UiText::tr("Could not capture the screen."));
        return;
    }
    const auto options = host.config
                             ? host.config()["modes"].toObject()["screen_translate"].toObject()
                             : QJsonObject();
    // Tesseract reads small low-DPI screen text much better at twice the size.
    const double ocrScale = image.devicePixelRatio() < 1.5 &&
                                    (!screen || screen->devicePixelRatio() < 1.5) &&
                                    image.width() <= 2600
                                ? 2.0
                                : 1.0;
    const QString directory =
        host.temporaryDirectory ? host.temporaryDirectory() : QDir::tempPath();
    const QString path = QDir(directory).filePath(
        "screen-translate-" + QUuid::createUuid().toString(QUuid::Id128) + ".png");
    auto forOcr = [ocrScale](const QImage &source) {
        return ocrScale > 1 ? source.scaled(source.size() * ocrScale, Qt::IgnoreAspectRatio,
                                            Qt::SmoothTransformation)
                            : source;
    };
    // Quality 80 is zlib level 1: the files are read once, right away, and fast saving matters
    // more than size (level 6 takes several times longer on a 4K image).
    if (!forOcr(image).save(path, "PNG", 80)) {
        if (host.status)
            host.status(UiText::tr("Could not prepare screenshot."));
        return;
    }
    // Light text on dark backgrounds gets a second OCR pass on its own image.
    QString darkPath;
    if (const QImage light = lightTextImage(image); !light.isNull()) {
        darkPath = path.chopped(4) + "-dark.png";
        if (!forOcr(light).save(darkPath, "PNG", 80))
            darkPath.clear();
    }
    auto *view = new ScreenTranslateView(image, path, options);
    view->darkPath = darkPath;
    view->ocrScale = ocrScale;
    current = view;
    Capture::showOnScreen(view, screen, true);
    view->raise();
    view->activateWindow();
    view->setFocus();
    view->start();
}
bool close() {
    if (!current)
        return false;
    const bool visible = current->isVisible();
    current->close();
    return visible;
}
bool receive(const QJsonObject &message) {
    if (current)
        return current->receive(message);
    return true;
}
void addSettings(const Modes::SettingsPage &page, const QJsonObject &options) {
    auto *target = languageBox(UiText::tr("Preferred language"));
    target->setObjectName("screenTranslateTargetSetting");
    target->setAccessibleName(UiText::tr("Translate the screen into"));
    setBoxValue(target, options["target"].toString("auto"));
    page.addField(UiText::tr("Translate into"), target);
    page.addWidget(page.help(
        UiText::tr("With the preferred language, text already in it stays as it is; a screen "
                   "entirely in your preferred language is translated into the fallback.")));
    auto *hover = new QCheckBox(UiText::tr("Show the original text when hovering a block"));
    hover->setObjectName("screenTranslateHover");
    hover->setChecked(options["show_original_on_hover"].toBool(false));
    page.addWidget(hover);
    page.collectors->append([target, hover](QJsonObject &candidate) {
        auto modes = candidate["modes"].toObject();
        auto mode = modes["screen_translate"].toObject();
        const auto value = boxValue(target);
        mode["target"] = value.isEmpty() ? QString("auto") : value;
        mode["show_original_on_hover"] = hover->isChecked();
        modes["screen_translate"] = mode;
        candidate["modes"] = modes;
    });
}
} // namespace ScreenTranslate
