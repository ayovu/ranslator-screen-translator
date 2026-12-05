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
    // Layout in widget coordinates, recomputed when the text or size changes.
    QRectF box;
    QList<std::shared_ptr<QTextLayout>> layouts;
    bool laidOut = false;
    QString display() const { return state == Translated ? translation : original; }
};

class ScreenTranslateView : public QWidget {
    QImage image;
    QString path, session, target;
    QList<Block> blocks;
    bool showOriginal = false, peeking = false, finished = false, hoverBubble = false;
    int hovered = -1, selected = -1;
    QVariantAnimation shimmer;
    GlassSurface *toolbar = nullptr, *bubble = nullptr;
    QLabel *status = nullptr, *bubbleCaption = nullptr, *bubbleText = nullptr;
    QComboBox *language = nullptr;
    QPushButton *original = nullptr, *copyAll = nullptr;
    QPoint dragOffset;
    bool draggingBar = false;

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
    }

    void paintBlock(QPainter &p, Block &block) {
        if (!block.laidOut)
            layoutBlock(block);
        const QRectF box = block.box;
        const double radius = std::min(6.0, box.height() / 4);
        // A soft halo blends the flat patch into gradients and anti-aliased surroundings.
        QColor halo = block.background;
        halo.setAlpha(110);
        p.setPen(Qt::NoPen);
        p.setBrush(halo);
        p.drawRoundedRect(box.adjusted(-1.5, -1.5, 1.5, 1.5), radius + 1.5, radius + 1.5);
        p.setBrush(block.background);
        p.drawRoundedRect(box, radius, radius);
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
            setStatus(UiText::tr("Translating %1 of %2 blocks…").arg(done).arg(blocks.size()));
            return;
        }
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
                         : UiText::tr("%1 · Click a block to copy it").arg(route),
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
        Modes::host().send({{"type", "screen_translate_request"},
                            {"session", session},
                            {"path", path},
                            {"target", boxValue(language)}});
        updateAnimation();
        update();
    }
    void cancel() {
        if (!finished && !session.isEmpty())
            Modes::host().send({{"type", "screen_translate_cancel"}, {"session", session}});
        finished = true;
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        // The toolbar can be dragged by its background, out of the way of the text below it.
        if (watched == toolbar) {
            if (event->type() == QEvent::MouseButtonPress) {
                auto *mouse = static_cast<QMouseEvent *>(event);
                draggingBar = mouse->button() == Qt::LeftButton;
                dragOffset = mouse->position().toPoint();
                toolbar->setCursor(Qt::ClosedHandCursor);
                return true;
            }
            if (event->type() == QEvent::MouseMove && draggingBar) {
                auto *mouse = static_cast<QMouseEvent *>(event);
                const QPoint next = toolbar->mapToParent(mouse->position().toPoint()) - dragOffset;
                toolbar->move(std::clamp(next.x(), 0, std::max(0, width() - toolbar->width())),
                              std::clamp(next.y(), 0, std::max(0, height() - toolbar->height())));
                barMoved = true;
                return true;
            }
            if (event->type() == QEvent::MouseButtonRelease) {
                draggingBar = false;
                toolbar->setCursor(Qt::OpenHandCursor);
                return true;
            }
        }
        return QWidget::eventFilter(watched, event);
    }
    bool barMoved = false;
    void placeToolbar() {
        if (language && !language->lineEdit()->hasFocus())
            language->lineEdit()->setCursorPosition(0);
        toolbar->adjustSize();
        if (!barMoved)
            toolbar->move((width() - toolbar->width()) / 2, height() - toolbar->height() - 28);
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
        for (const int index : {hovered, bubble->isVisible() ? selected : -1}) {
            if (index < 0 || index >= blocks.size())
                continue;
            const auto &block = blocks[index];
            const QRectF box = (block.laidOut && !originalVisible() ? block.box : map(block.rect))
                                   .adjusted(-3, -3, 3, 3);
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
        placeToolbar();
    }
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape) {
            if (bubble->isVisible()) {
                bubble->hide();
                selected = -1;
                return;
            }
            close();
        } else if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) {
            peeking = true;
            update();
        } else if (event->matches(QKeySequence::Copy)) {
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
        if (event->button() == Qt::RightButton) {
            close();
            return;
        }
        selected = blockAt(event->position());
        if (selected < 0) {
            bubble->hide();
            return;
        }
        QApplication::clipboard()->setText(blocks[selected].display());
        showBubble(selected, true);
    }
    void closeEvent(QCloseEvent *event) override {
        cancel();
        QFile::remove(path);
        QWidget::closeEvent(event);
    }

  public:
    double ocrScale = 1;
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

        toolbar = new GlassSurface(this);
        toolbar->setObjectName("screenTranslateBar");
        toolbar->setProperty("overlayToolbar", true);
        toolbar->setCursor(Qt::OpenHandCursor);
        toolbar->installEventFilter(this);
        auto *row = new QHBoxLayout(toolbar);
        row->setContentsMargins(18, 10, 12, 10);
        row->setSpacing(8);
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
            QList<double> coverages;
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
                coverages.append(block.coverage);
                blocks.append(block);
            }
            // Heavier strokes than the screen's typical text read as bold.
            std::sort(coverages.begin(), coverages.end());
            const double typical = coverages.isEmpty() ? 0 : coverages[coverages.size() / 2];
            for (auto &block : blocks) {
                block.bold = block.coverage > std::max(typical * 1.3, 0.27);
            }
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
    const QImage ocrImage =
        ocrScale > 1
            ? image.scaled(image.size() * ocrScale, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
            : image;
    if (!ocrImage.save(path)) {
        if (host.status)
            host.status(UiText::tr("Could not prepare screenshot."));
        return;
    }
    auto *view = new ScreenTranslateView(image, path, options);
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
