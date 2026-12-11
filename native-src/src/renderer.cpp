#include "renderer.hpp"
#include "fast-bridge.hpp"
#include <QFont>
#include <QFontMetrics>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace Frame {
QStringList styleNames() {
  return {"Paper",   "Slate",  "Deep",    "Aurora", "Adaptive",
          "Outline", "Studio", "Ambient", "Raw"};
}

static QRect pixelRect(QSize size, QPointF from, QPointF to) {
  // Normalized integer edges can land a few ulps either side of a pixel
  // after serialization. Do not enlarge those crops by another pixel.
  const auto pixel = [](double value) {
    const double rounded = std::round(value);
    return std::abs(value - rounded) < 1e-7 ? rounded : value;
  };
  QRectF r(QPointF(pixel(from.x() * size.width()), pixel(from.y() * size.height())),
           QPointF(pixel(to.x() * size.width()), pixel(to.y() * size.height())));
  return r.normalized().toAlignedRect().intersected(QRect(QPoint(), size));
}

QRectF cropBounds(const QVector<Edit> &edits) {
  QRectF crop(0, 0, 1, 1);
  for (const Edit &edit : edits)
    if (edit.type == "crop") {
      const QRectF candidate(edit.from, edit.to);
      const QRectF clipped = candidate.normalized().intersected(QRectF(0, 0, 1, 1));
      if (clipped.width() > 0 && clipped.height() > 0)
        crop = clipped;
    }
  return crop;
}

static double annotationUnit(QSize size) {
  return std::max(2., std::min(size.width(), size.height()) / 240.);
}
static double annotationUnit(const QImage &source) {
  return annotationUnit(source.size());
}
int blurRadius(const Edit &edit, QSize size) {
  return std::clamp(qRound(annotationUnit(size) * 4 * edit.size), 2, 48);
}

double textSizeForPixels(int pixels, const QImage &source) {
  return std::clamp(pixels, 8, 4096) / (annotationUnit(source) * 6.);
}

int textPixelSize(const Edit &edit, const QImage &source) {
  return std::clamp(qRound(annotationUnit(source) * 6. * edit.size), 8, 4096);
}

struct TextLayout {
  QString visibleText;
  QSizeF size;
};

static TextLayout layoutText(const Edit &edit, const QImage &source,
                             const QFont &font) {
  const QFontMetrics metrics(font, &source);
  const double inset = std::max(4., textPixelSize(edit, source) * 0.27);
  const int lineLimit = std::max(1, qFloor((edit.textBox.width() > 0 ? edit.textBox.width() * source.width()
                                                     : source.width() * 0.85) - inset * 2));
  QStringList lines;
  for (const QString &paragraph : edit.text.split('\n')) {
    QString line;
    for (const QString &word : paragraph.split(' ')) {
      const QString candidate = line.isEmpty() ? word : line + ' ' + word;
      if (metrics.horizontalAdvance(candidate) <= lineLimit) {
        line = candidate;
        continue;
      }
      if (!line.isEmpty()) {
        lines.append(line);
        line.clear();
      }
      for (const QChar ch : word) {
        const QString next = line + ch;
        if (!line.isEmpty() && metrics.horizontalAdvance(next) > lineLimit) {
          lines.append(line);
          line.clear();
        }
        line += ch;
      }
    }
    lines.append(line);
  }
  int width = 1;
  for (const QString &line : lines)
    width = std::max(width, metrics.horizontalAdvance(line));
  return {lines.join('\n'),
          QSizeF(std::max(width + inset * 2, edit.textBox.width() * source.width()),
                 std::max(metrics.lineSpacing() * std::max(1, int(lines.size())) + inset * 2,
                          edit.textBox.height() * source.height()))};
}

QRectF annotationBounds(const Edit &edit, const QImage &source) {
  if (source.isNull())
    return {};
  const double unit = annotationUnit(source);
  const double markSize = std::clamp(edit.size, 0.5, 8.0);
  const QPointF anchor(edit.from.x() * source.width(),
                       edit.from.y() * source.height());
  QRectF pixels;
  if (edit.type == "text") {
    QFont font("sans-serif");
    font.setPixelSize(textPixelSize(edit, source));
    font.setWeight(QFont::DemiBold);
    pixels = QRectF(anchor, layoutText(edit, source, font).size);
  } else if (edit.type == "step") {
    pixels = QRectF(anchor - QPointF(unit * 5 * markSize, unit * 5 * markSize),
                    QSizeF(unit * 10 * markSize, unit * 10 * markSize));
  } else if ((edit.type == "pen" || edit.type == "brush") && !edit.points.isEmpty()) {
    double left = 1., right = 0., top = 1., bottom = 0.;
    for (const QPointF &point : edit.points) {
      left = std::min(left, point.x());
      right = std::max(right, point.x());
      top = std::min(top, point.y());
      bottom = std::max(bottom, point.y());
    }
    return QRectF(QPointF(left, top), QPointF(right, bottom)).normalized();
  } else {
    pixels = QRectF(anchor,
                    QPointF(edit.to.x() * source.width(),
                            edit.to.y() * source.height()))
                 .normalized();
  }
  return {pixels.x() / source.width(), pixels.y() / source.height(),
          pixels.width() / source.width(),
          pixels.height() / source.height()};
}

QRect cropPixels(QSize size, const QVector<Edit> &edits) {
  const QRect full(QPoint(), size);
  QRect region = full;
  for (const Edit &edit : edits)
    if (edit.type == "crop")
      region = pixelRect(size, edit.from, edit.to);
  return region.width() >= 2 && region.height() >= 2 ? region : full;
}

QImage cropImage(const QImage &image, const QVector<Edit> &edits) {
  if (image.isNull())
    return image;
  const QRect region = cropPixels(image.size(), edits);
  return region == image.rect() ? image : image.copy(region);
}

// A filled ribbon avoids dark overlaps and keeps a brush stroke one undoable mark.
static QPainterPath brushRibbon(const Edit &edit, QSize size, double radius) {
  QVector<QPointF> input, curve;
  for (const auto &point : edit.points) {
    const QPointF pixel(point.x()*size.width(),point.y()*size.height());
    if(input.isEmpty() || QLineF(input.last(),pixel).length()>.1) input << pixel;
  }
  if(input.size()<2) return {};
  for (int i=0;i<input.size()-1;++i) {
    const auto a=input[std::max(0,i-1)], b=input[i], c=input[i+1], d=input[std::min(int(input.size())-1,i+2)];
    for (int step=0;step<6;++step) {
      const double t=step/6., t2=t*t, t3=t2*t;
      curve << (b*2+(c-a)*t+(a*2-b*5+c*4-d)*t2+(-a+b*3-c*3+d)*t3)*.5;
    }
  }
  curve << input.last();
  QVector<double> distance(curve.size(),0.);
  for (int i=1;i<curve.size();++i) distance[i]=distance[i-1]+QLineF(curve[i-1],curve[i]).length();
  QVector<QPointF> left,right;
  const double taper=std::min(distance.last()*.22,std::max(12.,radius*4));
  for(int i=0;i<curve.size();++i) {
    auto tangent=curve[std::min(i+1,int(curve.size())-1)]-curve[std::max(0,i-1)];
    const double length=std::hypot(tangent.x(),tangent.y());
    if(length<.0001) tangent={1,0}; else tangent/=length;
    const double ramp=std::clamp(std::min(distance[i],distance.last()-distance[i])/std::max(.01,taper),0.,1.);
    const double weight=radius*(.15+.85*ramp*ramp*(3-2*ramp));
    const QPointF normal(-tangent.y()*weight,tangent.x()*weight);
    left << curve[i]+normal;right << curve[i]-normal;
  }
  QPainterPath path;path.setFillRule(Qt::WindingFill);path.moveTo(left.first());
  for(const auto &point:left)path.lineTo(point);
  for(auto it=right.crbegin();it!=right.crend();++it)path.lineTo(*it);
  path.closeSubpath();return path;
}

static void blurBoxFallback(QImage &img, QRect r, int radius) {
  const int w = r.width(), h = r.height();
  const int count = radius * 2 + 1;
  const std::size_t rowBytes = static_cast<std::size_t>(w) * 4;
  std::vector<std::uint8_t> horiz(rowBytes * static_cast<std::size_t>(h));
  for (int y = 0; y < h; ++y) {
    const auto *src = reinterpret_cast<const std::uint8_t *>(
        img.constScanLine(r.y() + y) + r.x() * 4);
    std::uint8_t *dst = horiz.data() + static_cast<std::size_t>(y) * rowBytes;
    int s0 = src[0] * (radius + 1), s1 = src[1] * (radius + 1),
        s2 = src[2] * (radius + 1), s3 = src[3] * (radius + 1);
    for (int x = 1; x <= radius; ++x) {
      const int cx = std::min(x, w - 1) * 4;
      s0 += src[cx]; s1 += src[cx + 1]; s2 += src[cx + 2]; s3 += src[cx + 3];
    }
    for (int x = 0; x < w; ++x) {
      const int d = x * 4;
      dst[d] = static_cast<std::uint8_t>(s0 / count);
      dst[d + 1] = static_cast<std::uint8_t>(s1 / count);
      dst[d + 2] = static_cast<std::uint8_t>(s2 / count);
      dst[d + 3] = static_cast<std::uint8_t>(s3 / count);
      const int rem = std::clamp(x - radius, 0, w - 1) * 4;
      const int add = std::clamp(x + radius + 1, 0, w - 1) * 4;
      s0 += src[add] - src[rem];
      s1 += src[add + 1] - src[rem + 1];
      s2 += src[add + 2] - src[rem + 2];
      s3 += src[add + 3] - src[rem + 3];
    }
  }
  std::vector<int> colSum(rowBytes, 0);
  {
    const std::uint8_t *r0 = horiz.data();
    for (std::size_t i = 0; i < rowBytes; ++i)
      colSum[i] = r0[i] * (radius + 1);
    for (int y = 1; y <= radius; ++y) {
      const std::uint8_t *sr = horiz.data() + static_cast<std::size_t>(std::min(y, h - 1)) * rowBytes;
      for (std::size_t i = 0; i < rowBytes; ++i)
        colSum[i] += sr[i];
    }
  }
  for (int y = 0; y < h; ++y) {
    auto *dst = reinterpret_cast<std::uint8_t *>(img.scanLine(r.y() + y) + r.x() * 4);
    for (std::size_t i = 0; i < rowBytes; ++i)
      dst[i] = static_cast<std::uint8_t>(colSum[i] / count);
    const int remY = std::clamp(y - radius, 0, h - 1);
    const int addY = std::clamp(y + radius + 1, 0, h - 1);
    if (remY != addY) {
      const std::uint8_t *remR = horiz.data() + static_cast<std::size_t>(remY) * rowBytes;
      const std::uint8_t *addR = horiz.data() + static_cast<std::size_t>(addY) * rowBytes;
      for (std::size_t i = 0; i < rowBytes; ++i)
        colSum[i] += int(addR[i]) - int(remR[i]);
    }
  }
}

QImage applyEdits(const QImage &source, const QVector<Edit> &edits,
                  bool applyCrop, QString *error) {
  if (error) error->clear();
  if (source.isNull()) {
    if (error) *error = "Could not allocate the edited image. Try again with a smaller image.";
    return {};
  }
  if (edits.isEmpty()) {
    if (source.format() == QImage::Format_ARGB32_Premultiplied &&
        qFuzzyCompare(source.devicePixelRatio(), 1.0))
      return source;
    QImage converted = source.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    if (converted.isNull() || !converted.bits()) {
      if (error) *error = "Could not allocate the edited image. Try again with a smaller image.";
      return {};
    }
    converted.setDevicePixelRatio(1);
    return converted;
  }
  QImage img = source.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  if (img.isNull() || !img.bits()) {
    if (error) *error = "Could not allocate the edited image. Try again with a smaller image.";
    return {};
  }
  img.setDevicePixelRatio(1);
  QVector<const Edit *> steps;
  for (const Edit &edit : edits)
    if (edit.type == "step") steps.append(&edit);
  std::stable_sort(steps.begin(), steps.end(), [](const Edit *a, const Edit *b) {
    return a->stepOrder < b->stepOrder;
  });
  for (const Edit &edit : edits) {
    if (edit.type == "crop")
      continue;
    QRect r = pixelRect(img.size(), edit.from, edit.to);
    if (edit.type == "blur" && r.width() > 1 && r.height() > 1) {
      const int radius = blurRadius(edit, img.size());
      if (!FastBridge::blurArgb32Box(img.bits(), static_cast<int>(img.bytesPerLine()),
                                     r.x(), r.y(), r.width(), r.height(), radius)) {
        blurBoxFallback(img, r, radius);
      }
      continue;
    }
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    const double unit = annotationUnit(img);
    const double markSize = std::clamp(edit.size, 0.5, 8.0);
    QPointF a(edit.from.x() * img.width(), edit.from.y() * img.height());
    QPointF b(edit.to.x() * img.width(), edit.to.y() * img.height());
    auto stroke = [&](const QPainterPath &path, bool fillHead = false) {
      const double width = unit * markSize;
      if (edit.outline && (edit.type == "arrow" || edit.type == "line" || edit.type == "pen")) {
        const QColor contrast = qGray(edit.color.rgb()) > 150 ? QColor("#151a20") : Qt::white;
        if (fillHead) p.fillPath(path, contrast);
        p.strokePath(path, QPen(contrast, width + std::max(2., width * .7),
                               Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      }
      if (fillHead) p.fillPath(path, edit.color);
      p.strokePath(path, QPen(edit.color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    };
    if (edit.type == "redact") {
      // Opaque fill replaces pixels. No blur, reversible filter, or source
      // metadata in export.
      p.setCompositionMode(QPainter::CompositionMode_Source);
      p.fillRect(r, QColor("#151a20"));
    } else if (edit.type == "highlight") {
      QColor fill = edit.color;
      fill.setAlphaF(std::clamp(edit.opacity, 0., 1.));
      p.fillRect(r, fill);
      if (edit.opacity > 0) {
        p.setPen(QPen(edit.color, unit * 0.5));
        p.drawRect(r);
      }
    } else if (edit.type == "line" || edit.type == "box" ||
               edit.type == "ellipse") {
      QPainterPath path;
      if (edit.type == "line") { path.moveTo(a); path.lineTo(b); }
      else if (edit.type == "box") path.addRect(QRectF(a, b).normalized());
      else path.addEllipse(QRectF(a, b).normalized());
      if (edit.filled && edit.type != "line") {
        QColor fill = edit.background;
        fill.setAlphaF(std::clamp(edit.opacity, 0., 1.));
        p.fillPath(path, fill);
      }
      stroke(path);
    } else if (edit.type == "brush" && edit.points.size() >= 2) {
      QColor pigment=edit.color; pigment.setAlphaF(std::clamp(edit.opacity,0.,1.));
      p.fillPath(brushRibbon(edit,img.size(),unit*markSize*2.4),pigment);
    } else if (edit.type == "pen" && edit.points.size() >= 2) {
      QPainterPath path;
      path.moveTo(edit.points.first().x() * img.width(),
                  edit.points.first().y() * img.height());
      for (qsizetype i = 1; i < edit.points.size(); ++i)
        path.lineTo(edit.points[i].x() * img.width(),
                    edit.points[i].y() * img.height());
      stroke(path);
    } else if (edit.type == "arrow") {
      const double angle = std::atan2(b.y() - a.y(), b.x() - a.x());
      const double head = unit * 5 * markSize;
      const QPointF left = b - QPointF(std::cos(angle - 0.55), std::sin(angle - 0.55)) * head;
      const QPointF right = b - QPointF(std::cos(angle + 0.55), std::sin(angle + 0.55)) * head;
      const bool filled = edit.arrowHead == "filled";
      QPainterPath path;
      path.moveTo(a);
      path.lineTo(filled ? (left + right) / 2 : b);
      path.moveTo(left);
      path.lineTo(b);
      path.lineTo(right);
      if (filled) path.closeSubpath();
      stroke(path, filled);
    } else if (edit.type == "step") {
      const int step = steps.indexOf(&edit) + 1;
      p.setPen(QPen(Qt::white, unit * 0.7));
      p.setBrush(edit.color);
      p.drawEllipse(a, unit * 5 * markSize, unit * 5 * markSize);
      QFont font("sans-serif");
      font.setPixelSize(qRound(unit * 5 * markSize));
      font.setWeight(QFont::DemiBold);
      p.setFont(font);
      p.setPen(edit.numberColor);
      p.drawText(
          QRectF(a - QPointF(unit * 5 * markSize, unit * 5 * markSize),
                 QSizeF(unit * 10 * markSize, unit * 10 * markSize)),
          Qt::AlignCenter, QString::number(edit.number > 0 ? edit.number : step));
    } else if (edit.type == "text") {
      QFont font("sans-serif");
      font.setPixelSize(textPixelSize(edit, img));
      font.setWeight(QFont::DemiBold);
      p.setFont(font);
      const QRectF normalized = annotationBounds(edit, img);
      const QString visibleText = layoutText(edit, img, font).visibleText;
      const QRectF box(normalized.x() * img.width(),
                       normalized.y() * img.height(),
                       normalized.width() * img.width(),
                       normalized.height() * img.height());
      const double inset = std::max(4., textPixelSize(edit, img) * 0.27);
      const QRectF content = box.adjusted(inset, 0, -inset, 0);
      const auto align = Qt::AlignVCenter |
          (edit.textAlign == "left" ? Qt::AlignLeft
           : edit.textAlign == "right" ? Qt::AlignRight : Qt::AlignHCenter);
      if (edit.textStyle == "box") {
        QColor fill = edit.background;
        fill.setAlphaF(std::clamp(edit.backgroundOpacity, 0.0, 1.0));
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawRoundedRect(box, unit * 1.3 * markSize,
                          unit * 1.3 * markSize);
      } else {
        p.setPen(QColor(0, 0, 0, 210));
        p.drawText(content.translated(std::max(1., unit * 0.6),
                                      std::max(1., unit * 0.6)),
                   align, visibleText);
      }
      p.setPen(edit.color);
      p.drawText(content, align, visibleText);
    }
  }
  return applyCrop ? cropImage(img, edits) : img;
}

QSize outputSize(QSize source, const Options &o, QMargins room) {
  if (source.isEmpty() || (o.style == 8 && !o.custom))
    return source;
  if (o.custom) {
    const int inset = qRound(std::min(source.width(),source.height()) * std::clamp(o.inset,0.,0.15));
    source += QSize(inset*2,inset*2+(o.titlebar ? 36 : 0));
  } else source = source.grownBy(room);
  const double rate = std::clamp(o.padding, 0.02, 0.22) *
                      (o.style == 5 ? 0.6 : 1.0);
  // Base the frame on the shorter edge so wide windows do not gain a huge
  // top and bottom matte. Outline deliberately uses a slimmer treatment.
  const int pad = std::clamp(qRound(std::min(source.width(), source.height()) * rate),
                             o.style == 5 ? 8 : 16, o.style == 5 ? 56 : 96);
  int w = source.width() + pad * 2, h = source.height() + pad * 2;
  double aspect = o.aspect == 1   ? 1.
                  : o.aspect == 2 ? 16. / 9.
                  : o.aspect == 3 ? 4. / 3.
                  : o.aspect == 4 ? 9. / 16.
                                  : 0;
  if (aspect > 0) {
    if (double(w) / h < aspect)
      w = std::ceil(h * aspect);
    else
      h = std::ceil(w / aspect);
  }
  return {w, h};
}

static QColor hueColor(const QImage &img) {
  const QImage small =
      img.scaled(96, 96, Qt::KeepAspectRatio, Qt::SmoothTransformation)
         .convertToFormat(QImage::Format_ARGB32);
  std::array<double, 72> votes{};
  double opaquePixels = 0;
  constexpr double kInv255 = 1.0 / 255.0;
  for (int y = 0; y < small.height(); ++y) {
    const QRgb *row = reinterpret_cast<const QRgb *>(small.constScanLine(y));
    for (int x = 0; x < small.width(); ++x) {
      const QRgb px = row[x];
      const int a = qAlpha(px);
      const double alpha = a * kInv255;
      opaquePixels += alpha;
      if (alpha < 0.1)
        continue;
      const double r = qRed(px) * kInv255;
      const double g = qGreen(px) * kInv255;
      const double b = qBlue(px) * kInv255;
      const double maxC = std::max({r, g, b});
      const double minC = std::min({r, g, b});
      const double delta = maxC - minC;
      const double sat = maxC > 0.0 ? delta / maxC : 0.0;
      if (sat < 0.12 || maxC < 0.08)
        continue;
      double h = 0.0;
      if (delta > 0.0) {
        if (maxC == r)
          h = (g - b) / delta;
        else if (maxC == g)
          h = 2.0 + (b - r) / delta;
        else
          h = 4.0 + (r - g) / delta;
        h /= 6.0;
        if (h < 0.0)
          h += 1.0;
      }
      const int bin = std::clamp(int(h * 72), 0, 71);
      votes[bin] += alpha * sat * std::sqrt(maxC);
    }
  }
  int dominant = 0;
  double best = 0;
  for (int bin = 0; bin < 72; ++bin) {
    double total = 0;
    for (int offset = -2; offset <= 2; ++offset)
      total += votes[(bin + offset + 72) % 72];
    if (total > best) {
      best = total;
      dominant = bin;
    }
  }
  if (best < std::max(2., opaquePixels * 0.008))
    return QColor("#888888"); // Neutral images get a neutral finish, not blue.
  double dx = 0, dy = 0;
  for (int offset = -2; offset <= 2; ++offset) {
    const int bin = (dominant + offset + 72) % 72;
    const double angle = (bin + 0.5) / 72 * 2 * M_PI;
    dx += std::cos(angle) * votes[bin];
    dy += std::sin(angle) * votes[bin];
  }
  double hue = std::atan2(dy, dx) / (2 * M_PI);
  if (hue < 0)
    hue += 1;
  return QColor::fromHsvF(hue, 0.6, 0.8);
}

// Three separable box passes approximate a Gaussian shadow at quarter
// resolution.
static QImage shadowMask(QSize size, QRectF rect, double radius, int blur) {
  QImage img(size, QImage::Format_ARGB32_Premultiplied);
  img.fill(Qt::transparent);
  {
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 70));
    p.drawRoundedRect(rect, radius, radius);
  }
  if (blur <= 0 || size.isEmpty())
    return img;
  if (FastBridge::shadowBoxBlurArgb32(img.bits(),
                                      static_cast<int>(img.bytesPerLine()),
                                      size.width(), size.height(), blur)) {
    return img;
  }
  // Contiguous row-major alpha-plane fallback (bit-exact with original).
  const int w = size.width(), h = size.height();
  const int denom = blur * 2 + 1;
  std::vector<std::uint8_t> a(static_cast<std::size_t>(w) * h);
  std::vector<std::uint8_t> tmp(static_cast<std::size_t>(w) * h);
  std::vector<int> colSum(static_cast<std::size_t>(w), 0);
  for (int y = 0; y < h; ++y) {
    const auto *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
    std::uint8_t *dst = a.data() + static_cast<std::size_t>(y) * w;
    for (int x = 0; x < w; ++x)
      dst[x] = static_cast<std::uint8_t>(qAlpha(row[x]));
  }
  for (int pass = 0; pass < 3; ++pass) {
    for (int y = 0; y < h; ++y) {
      const std::uint8_t *sr = a.data() + static_cast<std::size_t>(y) * w;
      std::uint8_t *dr = tmp.data() + static_cast<std::size_t>(y) * w;
      int sum = 0;
      const int initEnd = std::min(blur + 1, w);
      for (int i = 0; i < initEnd; ++i)
        sum += sr[i];
      for (int i = 0; i < w; ++i) {
        dr[i] = static_cast<std::uint8_t>(sum / denom);
        const int add = (i + blur + 1 < w) ? sr[i + blur + 1] : 0;
        const int rem = (i >= blur) ? sr[i - blur] : 0;
        sum += add - rem;
      }
    }
    std::fill(colSum.begin(), colSum.end(), 0);
    const int initEndY = std::min(blur + 1, h);
    for (int y = 0; y < initEndY; ++y) {
      const std::uint8_t *sr = tmp.data() + static_cast<std::size_t>(y) * w;
      for (int x = 0; x < w; ++x)
        colSum[x] += sr[x];
    }
    for (int y = 0; y < h; ++y) {
      std::uint8_t *dr = a.data() + static_cast<std::size_t>(y) * w;
      for (int x = 0; x < w; ++x)
        dr[x] = static_cast<std::uint8_t>(colSum[x] / denom);
      const bool hasAdd = y + blur + 1 < h;
      const bool hasRem = y >= blur;
      if (hasAdd && hasRem) {
        const std::uint8_t *addR = tmp.data() + static_cast<std::size_t>(y + blur + 1) * w;
        const std::uint8_t *remR = tmp.data() + static_cast<std::size_t>(y - blur) * w;
        for (int x = 0; x < w; ++x)
          colSum[x] += int(addR[x]) - int(remR[x]);
      } else if (hasAdd) {
        const std::uint8_t *addR = tmp.data() + static_cast<std::size_t>(y + blur + 1) * w;
        for (int x = 0; x < w; ++x)
          colSum[x] += addR[x];
      } else if (hasRem) {
        const std::uint8_t *remR = tmp.data() + static_cast<std::size_t>(y - blur) * w;
        for (int x = 0; x < w; ++x)
          colSum[x] -= remR[x];
      }
    }
  }
  for (int y = 0; y < h; ++y) {
    auto *row = reinterpret_cast<QRgb *>(img.scanLine(y));
    const std::uint8_t *sr = a.data() + static_cast<std::size_t>(y) * w;
    for (int x = 0; x < w; ++x)
      row[x] = static_cast<QRgb>(static_cast<std::uint32_t>(sr[x]) << 24);
  }
  return img;
}

namespace {
struct EdgePixelReader {
  const std::uint8_t *bits = nullptr;
  qsizetype stride = 0;
  int w = 0, h = 0;
  bool rgbaOrder = false;
  bool opaqueFormat = false;
  QImage owned;

  explicit EdgePixelReader(const QImage &source) {
    const auto fmt = source.format();
    const bool directBgra = fmt == QImage::Format_ARGB32 ||
                            fmt == QImage::Format_ARGB32_Premultiplied ||
                            fmt == QImage::Format_RGB32;
    const bool directRgba = fmt == QImage::Format_RGBA8888 ||
                            fmt == QImage::Format_RGBA8888_Premultiplied ||
                            fmt == QImage::Format_RGBX8888;
    const QImage *img = &source;
    if (!directBgra && !directRgba) {
      owned = source.convertToFormat(QImage::Format_ARGB32);
      img = &owned;
    } else {
      rgbaOrder = directRgba;
      opaqueFormat =
          fmt == QImage::Format_RGB32 || fmt == QImage::Format_RGBX8888;
    }
    bits = img->constBits();
    stride = img->bytesPerLine();
    w = img->width();
    h = img->height();
  }

  inline QRgb at(int x, int y) const {
    const std::uint8_t *p = bits + static_cast<std::size_t>(y) * stride + x * 4;
    if (rgbaOrder) {
      return qRgba(p[0], p[1], p[2], opaqueFormat ? 255 : p[3]);
    }
    QRgb px;
    std::memcpy(&px, p, sizeof(px));
    return opaqueFormat ? (px | 0xff000000u) : px;
  }
};

QRgb edgeMedian(const EdgePixelReader &reader, int edge) {
  const bool across = edge == 0 || edge == 2;
  const int length = across ? reader.w : reader.h;
  const int corner = std::min(16, length / 10);
  const int count = length - 2 * corner;
  if (count <= 0)
    return qRgb(0, 0, 0);
  std::array<std::array<int, 256>, 3> counts{};
  if (across) {
    const int y = edge == 0 ? 0 : reader.h - 1;
    for (int x = corner; x < length - corner; ++x) {
      const QRgb px = reader.at(x, y);
      ++counts[0][qRed(px)];
      ++counts[1][qGreen(px)];
      ++counts[2][qBlue(px)];
    }
  } else {
    const int x = edge == 3 ? 0 : reader.w - 1;
    for (int y = corner; y < length - corner; ++y) {
      const QRgb px = reader.at(x, y);
      ++counts[0][qRed(px)];
      ++counts[1][qGreen(px)];
      ++counts[2][qBlue(px)];
    }
  }
  int channel[3];
  for (int c = 0; c < 3; ++c) {
    int seen = 0, value = 0;
    while (value < 255 && (seen += counts[c][value]) * 2 < count)
      ++value;
    channel[c] = value;
  }
  return qRgb(channel[0], channel[1], channel[2]);
}

bool edgeLineFlat(const EdgePixelReader &reader, int edge, int depth, QRgb color) {
  const bool across = edge == 0 || edge == 2;
  const int length = across ? reader.w : reader.h;
  const int corner = std::min(16, length / 10);
  if (corner >= length - corner)
    return false;
  const int cr = qRed(color), cg = qGreen(color), cb = qBlue(color);
  auto matches = [cr, cg, cb](QRgb px) {
    return qAlpha(px) == 255 &&
           std::abs(qRed(px) - cr) <= 8 &&
           std::abs(qGreen(px) - cg) <= 8 &&
           std::abs(qBlue(px) - cb) <= 8;
  };
  if (across) {
    const int y = edge == 0 ? depth : reader.h - 1 - depth;
    for (int x = corner; x < length - corner; ++x)
      if (!matches(reader.at(x, y)))
        return false;
  } else {
    const int x = edge == 3 ? depth : reader.w - 1 - depth;
    for (int y = corner; y < length - corner; ++y)
      if (!matches(reader.at(x, y)))
        return false;
  }
  return true;
}

struct EdgeAnalysis {
  QMargins room;
  std::array<QRgb, 4> colors{};
};

EdgeAnalysis analyzeEdges(const QImage &source) {
  EdgeAnalysis result;
  if (source.isNull())
    return result;
  const int shortSide = std::min(source.width(), source.height());
  if (shortSide < 120)
    return result;
  const EdgePixelReader reader(source);
  const int room = std::clamp(qRound(shortSide * 0.04), 12, 48);
  int add[4] = {0, 0, 0, 0}; // top, right, bottom, left
  for (int edge = 0; edge < 4; ++edge) {
    const QRgb color = edgeMedian(reader, edge);
    result.colors[edge] = color;
    int depth = 0;
    while (depth < room && edgeLineFlat(reader, edge, depth, color))
      ++depth;
    if (depth >= 3)
      add[edge] = room - depth;
  }
  result.room = {add[3], add[0], add[1], add[2]};
  return result;
}

QImage withEdgeRoom(const QImage &source, const EdgeAnalysis &analysis) {
  const QMargins &room = analysis.room;
  if (room.isNull())
    return source;
  const QImage image = source.format() == QImage::Format_ARGB32_Premultiplied
                           ? source
                           : source.convertToFormat(QImage::Format_ARGB32_Premultiplied);
  QImage result(image.size().grownBy(room), image.format());
  QPainter p(&result);
  const QRect inside(room.left(), room.top(), image.width(), image.height());
  if (room.left())
    p.fillRect(0, 0, room.left(), result.height(), QColor(analysis.colors[3]));
  if (room.right())
    p.fillRect(inside.right() + 1, 0, room.right(), result.height(),
               QColor(analysis.colors[1]));
  if (room.top())
    p.fillRect(0, 0, result.width(), room.top(), QColor(analysis.colors[0]));
  if (room.bottom())
    p.fillRect(0, inside.bottom() + 1, result.width(), room.bottom(),
               QColor(analysis.colors[2]));
  p.setCompositionMode(QPainter::CompositionMode_Source);
  p.drawImage(inside.topLeft(), image);
  return result;
}

QImage paperGrainTile(double paper) {
  const double clamped = std::clamp(paper, 0., 1.);
  const int key = qRound(clamped * 10000.0);
  static std::mutex cacheMutex;
  static int cachedKey = -1;
  static QImage cachedTile;
  {
    std::lock_guard<std::mutex> lock(cacheMutex);
    if (cachedKey == key && !cachedTile.isNull())
      return cachedTile;
  }
  QImage grain(96, 96, QImage::Format_ARGB32_Premultiplied);
  for (int y = 0; y < 96; ++y) {
    auto *row = reinterpret_cast<QRgb *>(grain.scanLine(y));
    for (int x = 0; x < 96; ++x) {
      quint32 hash = quint32(x + y * 96 + 17) * 0x45d9f3b;
      hash = (hash ^ (hash >> 16)) * 0x45d9f3b;
      hash ^= hash >> 16;
      const int alpha = qRound((2 + (hash >> 8) % 15) * clamped);
      const quint32 a = static_cast<quint32>(alpha);
      // In ARGB32_Premultiplied, white with alpha `a` has RGB = a; black has RGB = 0.
      row[x] = (hash & 1) ? ((a << 24) | (a << 16) | (a << 8) | a) : (a << 24);
    }
  }
  {
    std::lock_guard<std::mutex> lock(cacheMutex);
    cachedKey = key;
    cachedTile = grain;
  }
  return grain;
}
} // namespace

QMargins edgeRoom(const QImage &source) {
  return analyzeEdges(source).room;
}

QImage prepareFramedSource(const QImage &capture, QMargins *outRoom) {
  if (capture.isNull()) {
    if (outRoom) *outRoom = {};
    return {};
  }
  const EdgeAnalysis analysis = analyzeEdges(capture);
  if (outRoom)
    *outRoom = analysis.room;
  return withEdgeRoom(capture, analysis);
}

QImage compose(const QImage &capture, const Options &o, int maxEdge,
               qint64 maxPixels) {
  if (capture.isNull())
    return {};
  if (o.style == 8 && !o.custom)
    return composePrepared({}, capture, o, maxEdge, maxPixels);
  if (o.custom)
    return composePrepared(capture, capture, o, maxEdge, maxPixels);
  return composePrepared(prepareFramedSource(capture), capture, o, maxEdge, maxPixels);
}

QImage composePrepared(const QImage &preparedSource, const QImage &capture,
                       const Options &o, int maxEdge, qint64 maxPixels) {
  if (capture.isNull())
    return {};
  const auto bounded = [maxEdge, maxPixels](QSize size) {
    if (maxEdge > 0 && std::max(size.width(), size.height()) > maxEdge)
      size.scale(maxEdge, maxEdge, Qt::KeepAspectRatio);
    const qint64 pixels = qint64(size.width()) * size.height();
    if (maxPixels > 0 && pixels > maxPixels) {
      const double ratio = std::sqrt(double(maxPixels) / pixels);
      size = QSize(std::max(1, int(std::floor(size.width() * ratio))),
                   std::max(1, int(std::floor(size.height() * ratio))));
    }
    return size;
  };
  if (o.style == 8 && !o.custom) {
    const QSize target = bounded(capture.size());
    return target == capture.size()
               ? capture
               : capture.scaled(target, Qt::IgnoreAspectRatio,
                                Qt::SmoothTransformation);
  }
  QImage source = o.custom ? capture
                           : (preparedSource.isNull() ? prepareFramedSource(capture)
                                                      : preparedSource);
  if (o.custom && (o.inset > 0 || o.titlebar)) {
    const int inset = qRound(std::min(source.width(),source.height()) * std::clamp(o.inset,0.,0.15));
    const int header = o.titlebar ? 36 : 0;
    QImage card(source.size()+QSize(inset*2,inset*2+header),QImage::Format_ARGB32_Premultiplied);
    card.fill(source.pixelColor(0,0));
    QPainter painter(&card);
    painter.drawImage(inset,inset+header,source);
    if (header) {
      painter.fillRect(0,0,card.width(),header,QColor("#252a34"));
      painter.setPen(Qt::NoPen);
      for (int i=0;i<3;++i) { painter.setBrush(QColor(i==0?"#f0786b":i==1?"#e8bf62":"#82b980"));painter.drawEllipse(QPointF(18+i*18,18),4.5,4.5); }
      painter.setPen(QColor("#e6e8ed"));QFont font; font.setPixelSize(13);painter.setFont(font);
      painter.drawText(QRect(82,0,card.width()-92,header),Qt::AlignVCenter|Qt::AlignLeft,o.title.left(160));
    }
    painter.end();source=card;
  }
  const QSize full = outputSize(o.custom ? capture.size() : source.size(), o), target = bounded(full);
  const double scale = double(target.width()) / full.width();
  const double w = source.width() * scale, h = source.height() * scale;
  const QRectF card((target.width() - w) / 2, (target.height() - h) / 2, w, h);
  QImage result(target, QImage::Format_ARGB32_Premultiplied);
  if (result.isNull())
    return {};
  QPainter p(&result);
  p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
  QColor first, second;
  switch (o.style) {
  case 0:
    first = QColor("#f2efe9");
    second = QColor("#d9d3c8");
    break;
  case 1:
    first = QColor("#4d5364");
    second = QColor("#252a37");
    break;
  case 2:
    first = QColor("#203d46");
    second = QColor("#0b1727");
    break;
  case 3:
    first = QColor("#fad1bd");
    second = QColor("#8c80c1");
    break;
  case 4: {
    QColor c = hueColor(source);
    if (c.hsvSaturationF() < 0.01) {
      first = QColor("#dededb");
      second = QColor("#a6a6a2");
    } else {
      // Keep both stops in the captured hue family. Only lightness and
      // saturation change; adding a hue offset turned green captures cyan.
      first = QColor::fromHsvF(c.hsvHueF(), 0.38, 0.9);
      second = QColor::fromHsvF(c.hsvHueF(), 0.58, 0.6);
    }
    break;
  }
  case 5:
    first = QColor("#f9faf7");
    second = first;
    break;
  case 6:
    first = QColor("#c6b7a3");
    second = QColor("#f2e8d9");
    break;
  default:
    first = QColor("#8595ed");
    second = QColor("#e8b6d3");
    break;
  }
  if (o.custom) {
    first=o.background;
    second=o.backgroundMode=="solid" ? first : o.backgroundEnd;
    if (o.backgroundMode=="transparent") first=second=Qt::transparent;
  }
  const bool transparentBg = o.custom && o.backgroundMode == "transparent";
  if (transparentBg) {
    result.fill(Qt::transparent);
  } else {
    p.setCompositionMode(QPainter::CompositionMode_Source);
    if (first == second) {
      p.fillRect(result.rect(), first);
    } else {
      QLinearGradient gradient(0, 0, target.width(), target.height());
      gradient.setColorAt(0, first);
      gradient.setColorAt(1, second);
      p.fillRect(result.rect(), gradient);
    }
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);
  }
  if (o.custom && o.paper>0 && o.backgroundMode!="transparent") {
    p.fillRect(result.rect(), QBrush(paperGrainTile(o.paper)));
  }
  if (!o.custom && (o.style == 3 || o.style == 7 || o.style == 2)) {
    QRadialGradient glow(target.width() * 0.8, target.height() * 0.05,
                         target.width() * 0.9);
    glow.setColorAt(0, o.style == 2 ? QColor(65, 133, 131, 100)
                                    : QColor(255, 238, 202, 180));
    glow.setColorAt(1, Qt::transparent);
    p.fillRect(result.rect(), glow);
  }
  if (!o.custom && o.style == 6) {
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(255, 255, 255, 35));
    QPainterPath shape;
    shape.moveTo(0, target.height());
    shape.lineTo(target.width(), target.height() * 0.24);
    shape.lineTo(target.width(), target.height());
    p.drawPath(shape);
  }
  const double radius = std::min(w, h) * (o.custom ? std::clamp(o.corners,0.,0.15) : 0.016);
  if (o.custom ? o.shadow>0 : o.style != 5) {
    const int divisor = 4;
    QSize sz((target.width() + divisor - 1) / divisor,
             (target.height() + divisor - 1) / divisor);
    QRectF sr(card.x() / divisor, (card.y() + h * 0.025) / divisor, w / divisor,
              h / divisor);
    p.save();if(o.custom)p.setOpacity(std::clamp(o.shadow,0.,1.));
    p.drawImage(result.rect(),
                shadowMask(sz, sr, radius / divisor,
                           std::max(1, int(std::min(w, h) * 0.028 / divisor))));
    p.restore();
  }
  QPainterPath clip;
  clip.addRoundedRect(card, radius, radius);
  p.save();
  p.setClipPath(clip);
  if (std::abs(scale - 1.0) < 1e-6 &&
      std::abs(card.x() - std::round(card.x())) < 1e-6 &&
      std::abs(card.y() - std::round(card.y())) < 1e-6) {
    p.setRenderHint(QPainter::SmoothPixmapTransform, false);
    p.drawImage(QPoint(qRound(card.x()), qRound(card.y())), source);
  } else {
    p.drawImage(card, source);
  }
  p.restore();
  p.setBrush(Qt::NoBrush);
  p.setPen(
      QPen(o.custom && o.mat ? QColor("#b7b0a4") : o.style == 5 ? QColor(35, 45, 40, 80) : QColor(255, 255, 255, 80),
           std::max(0.7, scale)));
  p.drawRoundedRect(card, radius, radius);
  return result;
}

QImage demoImage(int variant) {
  QImage img(1280, 800, QImage::Format_ARGB32_Premultiplied);
  img.fill(QColor("#f8f9f5"));
  QPainter p(&img);
  p.setRenderHint(QPainter::Antialiasing);
  auto text = [&](int x, int y, QString t, int size,
                  QColor color = QColor("#252d2a"), bool bold = false) {
    QFont f("sans-serif");
    f.setPixelSize(size);
    f.setWeight(bold ? QFont::DemiBold : QFont::Normal);
    p.setFont(f);
    p.setPen(color);
    p.drawText(x, y, t);
  };
  auto box = [&](QRectF r, QColor c, int radius = 12) {
    p.setPen(Qt::NoPen);
    p.setBrush(c);
    p.drawRoundedRect(r, radius, radius);
  };
  if (variant == 1) {
    img.fill(QColor("#19212b"));
    text(42, 52, "~/projects/atlas", 18, QColor("#9faab7"));
    text(1170, 52, "zsh", 17, QColor("#738193"));
    p.setPen(QColor("#303a47"));
    p.drawLine(0, 80, 1280, 80);
    text(46, 143, "❯  git status", 23, QColor("#d0eaae"));
    text(46, 193, "On branch main", 22, QColor("#d6dce4"));
    text(46, 235, "Your branch is up to date with 'origin/main'.", 22,
         QColor("#9faab7"));
    text(46, 315, "❯  pnpm run build", 23, QColor("#d0eaae"));
    text(46, 382, "vite v6.2.0 building for production...", 22,
         QColor("#9faab7"));
    text(46, 438, "✓  142 modules transformed.", 22, QColor("#afdab7"));
    text(46, 488, "dist/index.html                    0.62 kB", 22,
         QColor("#d6dce4"));
    text(46, 532, "dist/assets/index.css             12.48 kB", 22,
         QColor("#d6dce4"));
    text(46, 576, "dist/assets/index.js              48.21 kB", 22,
         QColor("#d6dce4"));
    text(46, 652, "✓  built in 384ms", 22, QColor("#afdab7"));
    text(46, 735, "❯", 24, QColor("#d0eaae"));
    return img;
  }
  box(QRectF(0, 0, 224, 800), QColor("#eef0e9"), 0);
  box(QRectF(28, 27, 29, 29), QColor("#476b4e"), 9);
  text(70, 51, "noon", 28, QColor("#263d2c"), true);
  text(31, 116, "WORKSPACE", 11, QColor("#81897c"), true);
  box(QRectF(16, 134, 190, 43), QColor("#dde5d6"), 8);
  text(36, 162, "Overview", 15, QColor("#35553a"), true);
  text(36, 213, "Projects", 15, QColor("#687062"));
  text(36, 261, "Activity", 15, QColor("#687062"));
  text(36, 309, "Team", 15, QColor("#687062"));
  text(31, 742, "Made room for good work.", 12, QColor("#81897c"));
  text(265, 49, "Workspace  /  Overview", 13, QColor("#8a9285"));
  box(QRectF(1185, 23, 36, 36), QColor("#e0e6d6"), 18);
  text(1193, 47, "JS", 13, QColor("#42613d"), true);
  text(269, 129, "A little progress, every day.", 32, QColor("#26362a"), true);
  text(270, 164, "Your team's work, with a little more breathing room.", 16,
       QColor("#838d7c"));
  box(QRectF(1081, 104, 153, 40), QColor("#3f6044"), 8);
  text(1101, 130, "+  New project", 14, Qt::white, true);
  const QStringList labels = {"Projects in motion", "Tasks completed",
                              "Focus time"},
                    values = {"12", "148", "32.5 h"},
                    deltas = {"3 ready to ship", "↑  18% this week",
                              "↑  6.2 h this week"};
  for (int i = 0; i < 3; ++i) {
    int x = 269 + i * 327;
    box(QRectF(x, 207, 310, 159), Qt::white);
    text(x + 23, 243, labels[i], 14, QColor("#858d7d"));
    text(x + 23, 300, values[i], 39, QColor("#2c3f2d"), true);
    text(x + 23, 340, deltas[i], 12, QColor("#6c8760"));
  }
  box(QRectF(269, 389, 637, 357), Qt::white);
  text(293, 426, "Steady momentum", 18, QColor("#354735"), true);
  text(293, 451, "Completed tasks over the last seven days", 12,
       QColor("#919888"));
  int bars[] = {92, 140, 117, 190, 170, 227, 252};
  for (int i = 0; i < 7; ++i) {
    int x = 314 + i * 80;
    box(QRectF(x, 699 - bars[i], 37, bars[i]),
        QColor(i == 6 ? "#456b46" : "#dae6cc"), 6);
    text(x + 7, 723, QStringList{"M", "T", "W", "T", "F", "S", "S"}[i], 11,
         QColor("#8a9381"));
  }
  box(QRectF(930, 389, 303, 357), QColor("#e6eddd"));
  text(953, 427, "Up next", 18, QColor("#354735"), true);
  QStringList titles = {"A calmer homepage", "Summer collection",
                        "The small details"};
  for (int i = 0; i < 3; ++i) {
    int y = 476 + i * 83;
    box(QRectF(953, y - 13, 18, 18), QColor("#d4dec7"), 5);
    text(983, y + 1, titles[i], 13, QColor("#4b6044"), true);
    text(983, y + 23, i == 0 ? "Design  ·  Today" : "In progress  ·  This week",
         11, QColor("#8a967e"));
  }
  return img;
}
} // namespace Frame
