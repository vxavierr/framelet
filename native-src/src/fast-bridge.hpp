#pragma once

#include <QByteArray>
#include <QImage>
#include <cstddef>
#include <cstdint>

namespace FastBridge {

/// Returns true when `libfa_framelet.so` is loaded and not disabled via
/// `FAST_ANYTHING_DISABLE=1`.
bool active();

/// Batch vertical shift scoring (packed AVX2 `vpsadbw`).
/// Returns false if the accelerator is unavailable/disabled.
bool scoreShiftVerticalBatch(const std::uint8_t *prev, const std::uint8_t *cur,
                             int width, int height, const std::int64_t *shifts,
                             std::size_t count, int maxShift, int axisStep,
                             int crossStep, double *outErrors);

/// Single vertical shift scoring (AVX2 `vpsadbw` fast path for `crossStep == 1`).
bool scoreShiftVertical(const std::uint8_t *prev, const std::uint8_t *cur,
                        int width, int height, std::int64_t shift, int maxShift,
                        int axisStep, int crossStep, double &outError);

/// Rec.601 grayscale downsampling.
bool downsampleToGray(const std::uint8_t *srcBits, int srcStride, int srcW,
                      int srcH, bool vertical, int downsampleCross,
                      bool rgbaOrder, std::uint8_t *dstBits, int dstW, int dstH);

/// Three-pass zero-padded separable alpha box blur on ARGB32_Premultiplied.
bool shadowBoxBlurArgb32(std::uint8_t *bits, int stride, int width, int height,
                         int blur);

/// Clamp-to-edge separable 4-channel box blur on a sub-rectangle of ARGB32_Premultiplied.
bool blurArgb32Box(std::uint8_t *bits, int stride, int rx, int ry, int rw,
                   int rh, int radius);

/// Fast lossless PNG encoding (zero text/metadata chunks, RGB24 if opaque else RGBA32).
/// Returns false if the accelerator or `libdeflate` is unavailable.
bool encodePng(const QImage &image, QByteArray &outPng, int level = 1,
               int filterMode = 0);

} // namespace FastBridge
