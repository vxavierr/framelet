#include "fast-bridge.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStringList>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <unistd.h>

namespace FastBridge {
namespace {

using VersionFn = std::uint32_t (*)();
using ScoreBatchFn = int (*)(const std::uint8_t *, const std::uint8_t *, int,
                             int, const std::int64_t *, std::size_t, int, int,
                             int, double *);
using ScoreSingleFn = double (*)(const std::uint8_t *, const std::uint8_t *,
                                 int, int, std::int64_t, int, int, int);
using DownsampleFn = int (*)(const std::uint8_t *, int, int, int, int, int, int,
                             std::uint8_t *, int, int);
using ShadowBlurFn = int (*)(std::uint8_t *, int, int, int, int);
using BlurBoxFn = int (*)(std::uint8_t *, int, int, int, int, int, int);
using EncodePngFn = int (*)(const std::uint8_t *, int, int, int, int, int, int,
                            std::uint8_t **, std::size_t *);
using FreeBufFn = void (*)(std::uint8_t *, std::size_t);

struct Api {
  bool loaded = false;
  ScoreBatchFn scoreBatch = nullptr;
  ScoreSingleFn scoreSingle = nullptr;
  DownsampleFn downsample = nullptr;
  ShadowBlurFn shadowBlur = nullptr;
  BlurBoxFn blurBox = nullptr;
  EncodePngFn encodePng = nullptr;
  FreeBufFn freeBuf = nullptr;
};

QString executableDirectory() {
  char buf[4096];
  const ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len <= 0)
    return {};
  buf[len] = '\0';
  return QFileInfo(QString::fromLocal8Bit(buf)).absolutePath();
}

bool disabledByEnv() {
  const char *env = std::getenv("FAST_ANYTHING_DISABLE");
  return env && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

const Api &api() {
  static Api instance;
  static std::once_flag once;
  std::call_once(once, [] {
    if (disabledByEnv())
      return;
    QStringList candidates;
    if (const char *overridePath = std::getenv("FRAMELET_FAST_LIB");
        overridePath && overridePath[0] != '\0')
      candidates << QString::fromLocal8Bit(overridePath);
    const QString exeDir = executableDirectory();
    if (!exeDir.isEmpty()) {
      candidates << exeDir + QStringLiteral("/lib/libfa_framelet.so");
      candidates << exeDir + QStringLiteral("/../native/lib/libfa_framelet.so");
    }
    const QString home = QDir::homePath();
    if (!home.isEmpty()) {
      candidates << home + QStringLiteral("/.local/lib/fast-anything/fa_framelet.so");
      candidates << home + QStringLiteral(
                        "/.config/omarchy/plugins/vxavierr.framelet/native/lib/libfa_framelet.so");
    }
    candidates << QStringLiteral("libfa_framelet.so");

    void *handle = nullptr;
    for (const QString &path : candidates) {
      const QByteArray encoded = QFile::encodeName(path);
      handle = ::dlopen(encoded.constData(), RTLD_NOW | RTLD_LOCAL);
      if (handle)
        break;
    }
    if (!handle)
      return;

    auto versionFn = reinterpret_cast<VersionFn>(::dlsym(handle, "fa_framelet_version"));
    if (!versionFn || versionFn() != 1) {
      ::dlclose(handle);
      return;
    }
    instance.scoreBatch = reinterpret_cast<ScoreBatchFn>(
        ::dlsym(handle, "fa_score_shift_vertical_batch"));
    instance.scoreSingle = reinterpret_cast<ScoreSingleFn>(
        ::dlsym(handle, "fa_score_shift_vertical"));
    instance.downsample = reinterpret_cast<DownsampleFn>(
        ::dlsym(handle, "fa_downsample_to_gray"));
    instance.shadowBlur = reinterpret_cast<ShadowBlurFn>(
        ::dlsym(handle, "fa_shadow_box_blur_argb32"));
    instance.blurBox = reinterpret_cast<BlurBoxFn>(
        ::dlsym(handle, "fa_blur_argb32_box"));
    instance.encodePng = reinterpret_cast<EncodePngFn>(
        ::dlsym(handle, "fa_encode_png"));
    instance.freeBuf = reinterpret_cast<FreeBufFn>(
        ::dlsym(handle, "fa_free_buffer"));
    instance.loaded = instance.scoreBatch && instance.scoreSingle &&
                      instance.downsample && instance.shadowBlur &&
                      instance.blurBox && instance.encodePng &&
                      instance.freeBuf;
  });
  return instance;
}

int mapImageFormat(QImage::Format fmt) {
  switch (fmt) {
  case QImage::Format_ARGB32_Premultiplied:
    return 0;
  case QImage::Format_ARGB32:
    return 1;
  case QImage::Format_RGB32:
    return 2;
  case QImage::Format_RGBA8888:
    return 3;
  case QImage::Format_RGBA8888_Premultiplied:
    return 4;
  case QImage::Format_RGBX8888:
    return 5;
  default:
    return -1;
  }
}

} // namespace

bool active() { return !disabledByEnv() && api().loaded; }

bool scoreShiftVerticalBatch(const std::uint8_t *prev, const std::uint8_t *cur,
                             int width, int height, const std::int64_t *shifts,
                             std::size_t count, int maxShift, int axisStep,
                             int crossStep, double *outErrors) {
  if (disabledByEnv())
    return false;
  const Api &a = api();
  if (!a.loaded)
    return false;
  return a.scoreBatch(prev, cur, width, height, shifts, count, maxShift,
                      axisStep, crossStep, outErrors) != 0;
}

bool scoreShiftVertical(const std::uint8_t *prev, const std::uint8_t *cur,
                        int width, int height, std::int64_t shift, int maxShift,
                        int axisStep, int crossStep, double &outError) {
  if (disabledByEnv())
    return false;
  const Api &a = api();
  if (!a.loaded)
    return false;
  outError = a.scoreSingle(prev, cur, width, height, shift, maxShift, axisStep,
                           crossStep);
  return true;
}

bool downsampleToGray(const std::uint8_t *srcBits, int srcStride, int srcW,
                      int srcH, bool vertical, int downsampleCross,
                      bool rgbaOrder, std::uint8_t *dstBits, int dstW, int dstH) {
  if (disabledByEnv())
    return false;
  const Api &a = api();
  if (!a.loaded)
    return false;
  return a.downsample(srcBits, srcStride, srcW, srcH, vertical ? 1 : 0,
                      downsampleCross, rgbaOrder ? 1 : 0, dstBits, dstW,
                      dstH) != 0;
}

bool shadowBoxBlurArgb32(std::uint8_t *bits, int stride, int width, int height,
                         int blur) {
  if (disabledByEnv())
    return false;
  const Api &a = api();
  if (!a.loaded)
    return false;
  return a.shadowBlur(bits, stride, width, height, blur) != 0;
}

bool blurArgb32Box(std::uint8_t *bits, int stride, int rx, int ry, int rw,
                   int rh, int radius) {
  if (disabledByEnv())
    return false;
  const Api &a = api();
  if (!a.loaded)
    return false;
  return a.blurBox(bits, stride, rx, ry, rw, rh, radius) != 0;
}

bool encodePng(const QImage &image, QByteArray &outPng, int level,
               int filterMode) {
  if (disabledByEnv() || image.isNull())
    return false;
  const Api &a = api();
  if (!a.loaded)
    return false;
  int fmt = mapImageFormat(image.format());
  QImage owned;
  const QImage *src = &image;
  if (fmt < 0) {
    owned = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    if (owned.isNull())
      return false;
    src = &owned;
    fmt = 0;
  }
  std::uint8_t *raw = nullptr;
  std::size_t len = 0;
  if (!a.encodePng(src->constBits(), static_cast<int>(src->bytesPerLine()),
                   src->width(), src->height(), fmt, level, filterMode, &raw,
                   &len) ||
      !raw || len == 0) {
    return false;
  }
  outPng = QByteArray(reinterpret_cast<const char *>(raw),
                      static_cast<qsizetype>(len));
  a.freeBuf(raw, len);
  return true;
}

} // namespace FastBridge
