#pragma once

#include "perspective.hpp"
#include <QImage>
#include <QPointF>
#include <QPolygonF>
#include <QSize>
#include <QTransform>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

// Fast software renderer for a *fixed* eight-handle, four-cell projective
// surface. Qt's quadToQuad is used ONCE per geometry change. For animation
// frames we reuse the inverse map per destination pixel and perform bilinear
// sampling of the existing premultiplied ARGB images. No change to how the
// eight calibration handles are stored or where they are drawn.
namespace perspective {

class RasterCache {
public:
    // True only when the output mapping actually needs rebuilding.
    bool prepare(QSize viewport, const Handles &absolute, QPointF origin) {
        if (prepared_ && viewport == viewport_ && absolute == handles_ &&
            origin == origin_)
            return false;
        prepared_ = true;
        viewport_ = viewport;
        handles_ = absolute;
        origin_ = origin;
        samples_.clear();
        offsets_.fill(0);
        previousBase_ = {};
        previousMatrix_ = {};
        lastUpdatedPixels_ = 0;
        ++buildCount_;

        if (viewport.isEmpty()) return true;

        Handles h = absolute;
        for (auto &point : h) point -= origin;
        const QPointF mid = center(h);
        constexpr qreal w = 480, height = 320;
        const QPointF tl(0,0), tr(w,0), br(w,height), bl(0,height);
        const QPointF tm(w/2,0), rm(w,height/2), bm(w/2,height), lm(0,height/2);
        const QPointF c(w/2,height/2);
        const std::array<QPolygonF,4> input{{
            QPolygonF{tl,tm,c,lm}, QPolygonF{tm,tr,rm,c},
            QPolygonF{c,rm,br,bm}, QPolygonF{lm,c,bm,bl}
        }};
        const std::array<QPolygonF,4> output{{
            QPolygonF{h[0],h[4],mid,h[7]},
            QPolygonF{h[4],h[1],h[5],mid},
            QPolygonF{mid,h[5],h[2],h[6]},
            QPolygonF{h[7],mid,h[6],h[3]}
        }};

        // Most mapped widgets occupy only a small portion of a laptop
        // display. Store only destination pixels inside the four quads.
        const int width = viewport.width(), rows = viewport.height();
        // Cells can share an edge pixel. The original painter's last cell
        // wins, so retain a single (last) inverse sample per destination.
        std::vector<int> sampleIndex(static_cast<size_t>(width)*rows, -1);
        for (int cell = 0; cell < 4; ++cell) {
            QTransform forward;
            if (!QTransform::quadToQuad(input[cell], output[cell], forward))
                continue;
            bool invertible = false;
            const QTransform inverse = forward.inverted(&invertible);
            if (!invertible) continue;
            const QRect rect = output[cell].boundingRect().toAlignedRect();
            const int x0 = std::max(0, rect.left());
            const int x1 = std::min(width - 1, rect.right());
            const int y0 = std::max(0, rect.top());
            const int y1 = std::min(rows - 1, rect.bottom());
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    const QPointF middle(x + .5, y + .5);
                    if (!output[cell].containsPoint(middle, Qt::WindingFill))
                        continue;
                    const QPointF uv = inverse.map(middle);
                    const double sx = uv.x() - .5;
                    const double sy = uv.y() - .5;
                    if (!std::isfinite(sx) || !std::isfinite(sy))
                        continue;
                    if (sx < -1.0 || sx > w || sy < -1.0 || sy > height)
                        continue;
                    const int ix = static_cast<int>(std::floor(sx));
                    const int iy = static_cast<int>(std::floor(sy));
                    const int fx = std::clamp(static_cast<int>(std::lround(
                        (sx - ix) * 256.0)), 0, 256);
                    const int fy = std::clamp(static_cast<int>(std::lround(
                        (sy - iy) * 256.0)), 0, 256);
                    const int dst = y * width + x;
                    Sample sample{dst, ix, iy,
                                  static_cast<uint16_t>(fx),
                                  static_cast<uint16_t>(fy)};
                    if (sampleIndex[dst] == -1) {
                        sampleIndex[dst] = static_cast<int>(samples_.size());
                        samples_.push_back(sample);
                    } else {
                        samples_[sampleIndex[dst]] = sample;
                    }
                }
            }
        }
        // Bin only after shared edges have been resolved. Each destination
        // belongs to exactly one bin. Rendering order is now immaterial.
        for (const Sample &s : samples_) ++offsets_[bin(s) + 1];
        for (int i = 0; i < TileCount; ++i) offsets_[i + 1] += offsets_[i];
        auto next = offsets_;
        std::vector<Sample> sorted(samples_.size());
        for (const Sample &s : samples_) sorted[next[bin(s)]++] = s;
        samples_.swap(sorted);
        return true;
    }

    [[nodiscard]] QImage render(const QImage &base, const QImage &matrix = {}) const {
        QImage output(viewport_, QImage::Format_ARGB32_Premultiplied);
        if (output.isNull()) return output;
        output.fill(Qt::transparent);
        if (!prepared_ || base.isNull()) return output;

        const QImage convertedBase = base.format() == QImage::Format_ARGB32_Premultiplied
            ? base : base.convertToFormat(QImage::Format_ARGB32_Premultiplied);
        const bool hasMatrix = !matrix.isNull();
        const QImage convertedMatrix = !hasMatrix ? QImage() :
            matrix.format() == QImage::Format_ARGB32_Premultiplied
                ? matrix : matrix.convertToFormat(QImage::Format_ARGB32_Premultiplied);
        auto *pixels = reinterpret_cast<uint32_t *>(output.bits());
        // viewport_width pixels per row, output generated tightly packed by Qt
        const int destinationStride = output.bytesPerLine() / 4;
        const int width = viewport_.width();

        for (const Sample &sample : samples_) {
            const uint32_t baseColor = bilinear(convertedBase, sample);
            const uint32_t color = hasMatrix ?
                over(bilinear(convertedMatrix, sample), baseColor) : baseColor;
            const int y = sample.dst / width;
            const int x = sample.dst % width;
            pixels[y * destinationStride + x] = color;
        }
        return output;
    }

    // The output is owned by the window: don't allocate or clear it on
    // ordinary animation frames. Only source pixels that changed since
    // the last projection need their corresponding destination samples
    // recalculated. This produces exactly the same image as render().
    void renderInto(QImage &output, const QImage &base,
                    const QImage &matrix = {}) {
        const bool fresh = output.size() != viewport_ ||
                           output.format() != QImage::Format_ARGB32_Premultiplied ||
                           previousBase_.isNull() || output.cacheKey() != lastOutputKey_;
        if (fresh) {
            output = QImage(viewport_, QImage::Format_ARGB32_Premultiplied);
            if (output.isNull()) {
                lastUpdatedPixels_ = 0;
                return;
            }
            output.fill(Qt::transparent);
        }
        if (!prepared_ || base.isNull()) {
            output.fill(Qt::transparent);
            previousBase_ = {};
            previousMatrix_ = {};
            lastUpdatedPixels_ = 0;
            return;
        }

        const QImage currentBase =
            base.format() == QImage::Format_ARGB32_Premultiplied
                ? base : base.convertToFormat(QImage::Format_ARGB32_Premultiplied);
        const QImage currentMatrix = matrix.isNull() ? QImage() :
            matrix.format() == QImage::Format_ARGB32_Premultiplied
                ? matrix : matrix.convertToFormat(QImage::Format_ARGB32_Premultiplied);

        Dirty dirty{};
        if (fresh) dirty.fill(true);
        else {
            markChanges(previousBase_, currentBase, dirty);
            markChanges(previousMatrix_, currentMatrix, dirty);
        }
        lastUpdatedPixels_ = 0;
        if (std::any_of(dirty.begin(), dirty.end(), [](bool x) { return x; })) {
            // The output is allocated above as a 32-bit QImage, so each
            // scanline is exactly viewport_.width() pixels (already aligned).
            auto *pixels = reinterpret_cast<uint32_t *>(output.bits());
            const bool overlay = !currentMatrix.isNull();
            for (int tile = 0; tile < TileCount; ++tile) {
                if (!dirty[tile]) continue;
                const int end = offsets_[tile + 1];
                lastUpdatedPixels_ += end - offsets_[tile];
                for (int i = offsets_[tile]; i < end; ++i) {
                    const Sample &s = samples_[i];
                    const uint32_t color = bilinear(currentBase, s);
                    pixels[s.dst] = overlay ? over(bilinear(currentMatrix, s), color)
                                            : color;
                }
            }
        }
        lastOutputKey_ = output.cacheKey();
        previousBase_ = currentBase;
        previousMatrix_ = currentMatrix;
    }

    [[nodiscard]] quint64 buildCount() const { return buildCount_; }
    [[nodiscard]] qsizetype mappedPixels() const { return samples_.size(); }
    [[nodiscard]] qsizetype lastUpdatedPixels() const { return lastUpdatedPixels_; }

private:
    static constexpr int Tile = 16, Width = 480, Height = 320;
    static constexpr int Columns = Width / Tile, TileCount = Columns * (Height / Tile);
    using Dirty = std::array<bool, TileCount>;

    // Compare Matrix against transparent rows when it appears or vanishes.
    // Separate changes on opposite sides must not dirty the space between.
    static void markChanges(const QImage &old, const QImage &image, Dirty &dirty) {
        if (old.cacheKey() == image.cacheKey()) return;
        const QSize expected(Width, Height);
        if ((!old.isNull() && old.size() != expected) ||
            (!image.isNull() && image.size() != expected)) {
            dirty.fill(true);
            return;
        }
        static constexpr std::array<uint32_t, Width> clear{};
        for (int y = 0; y < Height; ++y) {
            const auto *a = old.isNull() ? clear.data() :
                reinterpret_cast<const uint32_t *>(old.constScanLine(y));
            const auto *b = image.isNull() ? clear.data() :
                reinterpret_cast<const uint32_t *>(image.constScanLine(y));
            if (std::memcmp(a, b, Width * sizeof(uint32_t)) == 0) continue;
            const int row = (y / Tile) * Columns;
            for (int x = 0; x < Width; x += Tile) {
                const int id = row + x / Tile;
                const bool above = y > 0 && y % Tile == 0;
                // Bilinear sampling reaches one pixel right and down.
                // A left/top edge change therefore also affects the bins
                // to its left/above, including the diagonal at a corner.
                if (x > 0 && a[x] != b[x]) {
                    dirty[id - 1] = true;
                    if (above) dirty[id - Columns - 1] = true;
                }
                if (dirty[id] && (!above || dirty[id - Columns])) continue;
                if (std::memcmp(a + x, b + x, Tile * sizeof(uint32_t)) != 0) {
                    dirty[id] = true;
                    if (above) dirty[id - Columns] = true;
                }
            }
        }
    }

    struct Sample {
        int dst;
        int x;
        int y;
        uint16_t fx;
        uint16_t fy;
    };

    static int bin(const Sample &s) {
        return (std::clamp(s.y, 0, Height - 1) / Tile) * Columns +
               std::clamp(s.x, 0, Width - 1) / Tile;
    }

    static uint32_t at(const QImage &img, int x, int y) {
        if (x < 0 || x >= img.width() || y < 0 || y >= img.height())
            return 0;
        const auto *row = reinterpret_cast<const uint32_t *>(img.constScanLine(y));
        return row[x];
    }

    static uint32_t bilinear(const QImage &img, const Sample &s) {
        if (img.isNull()) return 0;
        const uint32_t c00 = at(img, s.x, s.y);
        const uint32_t c10 = at(img, s.x+1, s.y);
        const uint32_t c01 = at(img, s.x, s.y+1);
        const uint32_t c11 = at(img, s.x+1, s.y+1);
        if (c00 == c10 && c00 == c01 && c00 == c11) return c00;
        const uint32_t wx = s.fx, wy = s.fy;
        const uint32_t w00 = (256-wx)*(256-wy);
        const uint32_t w10 = wx*(256-wy);
        const uint32_t w01 = (256-wx)*wy;
        const uint32_t w11 = wx*wy;
        auto channel = [&](int shift) -> uint32_t {
            const uint32_t value =
                ((c00 >> shift)&255u)*w00 +
                ((c10 >> shift)&255u)*w10 +
                ((c01 >> shift)&255u)*w01 +
                ((c11 >> shift)&255u)*w11;
            return std::min(255u, (value + 32768u) >> 16);
        };
        return (channel(24)<<24) | (channel(16)<<16) |
               (channel(8)<<8) | channel(0);
    }

    // Premultiplied ARGB source-over, matching QPainter's default
    // CompositionMode_SourceOver (before scanlines are applied).
    static uint32_t over(uint32_t top, uint32_t bottom) {
        const uint32_t alpha = top >> 24;
        if (alpha == 0) return bottom;
        if (alpha == 255) return top;
        const uint32_t k = 255-alpha;
        auto blend = [&](int shift) -> uint32_t {
            return std::min(255u, ((top >> shift)&255u) +
                              (((bottom >> shift)&255u)*k+127u)/255u);
        };
        return (blend(24)<<24) | (blend(16)<<16) |
               (blend(8)<<8) | blend(0);
    }

    bool prepared_ = false;
    QSize viewport_;
    Handles handles_{};
    QPointF origin_;
    std::vector<Sample> samples_;
    std::array<int, TileCount + 1> offsets_{};
    qint64 lastOutputKey_ = 0;
    QImage previousBase_;
    QImage previousMatrix_;
    qsizetype lastUpdatedPixels_ = 0;
    quint64 buildCount_ = 0;
};

} // namespace perspective
