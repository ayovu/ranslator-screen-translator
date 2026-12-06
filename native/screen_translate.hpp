#pragma once
// Translate screen internals shared with Search area: the in-place translation of one area of a
// frozen screen. The mode contract is in modes.hpp.
#include <QImage>
#include <QJsonObject>
#include <QRect>
#include <QString>
#include <functional>
#include <memory>

class QPainter;
class QWidget;

namespace ScreenTranslate {
// Reads the text in one area of a frozen screen and paints each translated block over its
// original, as Translate screen does for the whole screen. The owner widget paints it; closing
// (destroying) it cancels the request.
class AreaTranslation {
  public:
    // Starts with `area` (pixels of `image`) of a screen with device pixel ratio `ratio`, into
    // the Translate screen target language. `canvas` draws `image` into `frame()`. Null without
    // a canvas or an area. The images for OCR are written off the interface thread; when they
    // cannot be written, the translation ends as failed().
    static std::unique_ptr<AreaTranslation> start(QWidget *canvas, const QImage &image,
                                                  double ratio, const QRect &area,
                                                  std::function<QRectF()> frame);
    virtual ~AreaTranslation() = default;
    virtual void paint(QPainter &p) = 0;
    // Lays the translations out again after the canvas changed size.
    virtual void relayout() = 0;
    // While shown, the original text is painted instead of the translation.
    virtual void setOriginal(bool shown) = 0;
    virtual bool finished() const = 0;
    // Finished without a single translated block (an error, or no text).
    virtual bool failed() const = 0;
    // "Translating 1 of 3…", "3 of 3 translated · EN → RU" or the reason it failed.
    virtual QString status() const = 0;
    // The recognized text and its translation, block after block in reading order.
    virtual QString originalText() const = 0;
    virtual QString translatedText() const = 0;
    // The finished translation as a history entry for `Modes::Host::showTranslation`.
    virtual QJsonObject entry() const = 0;
    // Blocks arrived or finished, or the request failed.
    std::function<void()> changed;
};
} // namespace ScreenTranslate
