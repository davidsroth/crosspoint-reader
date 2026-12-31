#include "SleepActivity.h"

#include <BitmapHelpers.h>
#include <BmpToBmpConverter.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <Epub/converters/PngToFramebufferConverter.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>
#include <PNGdec.h>
#include <Utf8.h>
#include <Xtc.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "RecentBooksStore.h"
#include "activities/reader/ReaderUtils.h"
#include "components/BookGlyphAssets.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "images/Logo120.h"
#include "images/MoonIcon.h"
#include "util/BookProgress.h"
#include "util/GlyphLibrary.h"
#include "util/Sideways.h"

namespace {
// Metalio: B/W sleep images use the full 0xF7 waveform instead of HALF (two
// 0xFC partials), matching the clean pass before absolute gray below.
#if FREEINK_DEVICE_METALIO_EINK4
constexpr auto kSleepClean = HalDisplay::FULL_REFRESH;
#else
constexpr auto kSleepClean = HalDisplay::HALF_REFRESH;
#endif

// The absolute gray paint has no base pass. On Metalio the prior screen shows
// through it after the panel sits unpowered, so clean with 0xF7 first.
void cleanBeforeAbsoluteGray(GfxRenderer& renderer) {
#if FREEINK_DEVICE_METALIO_EINK4
  renderer.displayBuffer(HalDisplay::FULL_REFRESH);
#else
  (void)renderer;
#endif
}

HalDisplay::GrayscaleMode sleepGrayscaleMode(const GfxRenderer& renderer) {
  return renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Direct).supported()
             ? HalDisplay::GrayscaleMode::Direct
             : HalDisplay::GrayscaleMode::Absolute;
}

// Sleep images dither to the panel's own four gray levels (from its display
// driver, see setPanelGrayLevels), unless a cover filter is set. The legacy
// tuning they replace mapped mid grays, such as colored cover titles, to light
// gray.
bool useOriginalCoverThresholds(const GfxRenderer& renderer) {
  return renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported() &&
         SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;
}

// Kept separate from normal custom sleep sources so alpha-overlay art does not mix with full-screen wallpapers.
constexpr char TRANSPARENT_SLEEP_ROOT_BMP[] = "/sleep-overlay.bmp";
constexpr char TRANSPARENT_SLEEP_ROOT_PNG[] = "/sleep-overlay.png";
constexpr char TRANSPARENT_SLEEP_DIR[] = "/.sleep-overlay";
constexpr char TRANSPARENT_SLEEP_LEGACY_DIR[] = "/sleep-overlay";
constexpr size_t MAX_SLEEP_FILE_NAME_LEN = 256;
constexpr uint8_t MIN_VISIBLE_ALPHA = 8;

struct BitmapPlacement {
  int x = 0;
  int y = 0;
  float cropX = 0.0f;
  float cropY = 0.0f;
};

struct OverlayBmpInfo {
  int width = 0;
  int height = 0;
  bool topDown = false;
  uint32_t dataOffset = 0;
  uint32_t rowBytes = 0;
};

uint16_t readLE16(HalFile& file) {
  const int c0 = file.read();
  const int c1 = file.read();
  const auto b0 = static_cast<uint8_t>(c0 < 0 ? 0 : c0);
  const auto b1 = static_cast<uint8_t>(c1 < 0 ? 0 : c1);
  return static_cast<uint16_t>(b0) | (static_cast<uint16_t>(b1) << 8);
}

uint32_t readLE32(HalFile& file) {
  const int c0 = file.read();
  const int c1 = file.read();
  const int c2 = file.read();
  const int c3 = file.read();
  const auto b0 = static_cast<uint8_t>(c0 < 0 ? 0 : c0);
  const auto b1 = static_cast<uint8_t>(c1 < 0 ? 0 : c1);
  const auto b2 = static_cast<uint8_t>(c2 < 0 ? 0 : c2);
  const auto b3 = static_cast<uint8_t>(c3 < 0 ? 0 : c3);
  return static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) | (static_cast<uint32_t>(b2) << 16) |
         (static_cast<uint32_t>(b3) << 24);
}

uint32_t readBE32(HalFile& file) {
  const int c0 = file.read();
  const int c1 = file.read();
  const int c2 = file.read();
  const int c3 = file.read();
  if (c0 < 0 || c1 < 0 || c2 < 0 || c3 < 0) return 0;
  return (static_cast<uint32_t>(c0) << 24) | (static_cast<uint32_t>(c1) << 16) | (static_cast<uint32_t>(c2) << 8) |
         static_cast<uint32_t>(c3);
}

bool isValidPngHeader(HalFile& file) {
  static constexpr uint8_t PNG_SIGNATURE[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  static constexpr uint32_t MAX_SOURCE_PIXELS = 2048u * 1536u;
  uint8_t signature[8];
  if (!file.seek(0) || file.read(signature, sizeof(signature)) != static_cast<int>(sizeof(signature)) ||
      !std::equal(std::begin(signature), std::end(signature), std::begin(PNG_SIGNATURE))) {
    return false;
  }

  const uint32_t ihdrLength = readBE32(file);
  char chunkType[4];
  if (file.read(reinterpret_cast<uint8_t*>(chunkType), sizeof(chunkType)) != static_cast<int>(sizeof(chunkType)) ||
      ihdrLength != 13 || !std::equal(std::begin(chunkType), std::end(chunkType), "IHDR")) {
    return false;
  }

  const uint32_t width = readBE32(file);
  const uint32_t height = readBE32(file);
  const int bitDepth = file.read();
  const int colorType = file.read();
  const int compression = file.read();
  const int filter = file.read();
  const int interlace = file.read();

  const bool supportedBitDepth =
      bitDepth == 8 || ((colorType == PNG_PIXEL_GRAYSCALE || colorType == PNG_PIXEL_INDEXED) &&
                        (bitDepth == 1 || bitDepth == 2 || bitDepth == 4));
  const bool supportedColorType = colorType == PNG_PIXEL_GRAYSCALE || colorType == PNG_PIXEL_TRUECOLOR ||
                                  colorType == PNG_PIXEL_INDEXED || colorType == PNG_PIXEL_GRAY_ALPHA ||
                                  colorType == PNG_PIXEL_TRUECOLOR_ALPHA;
  return width > 0 && height > 0 && width <= 2048 && height <= 3072 && width * height <= MAX_SOURCE_PIXELS &&
         supportedBitDepth && supportedColorType && compression == 0 && filter == 0 && interlace == 0;
}

BitmapPlacement calculateBitmapPlacement(const int bitmapWidth, const int bitmapHeight, const GfxRenderer& renderer) {
  BitmapPlacement placement;
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  if (bitmapWidth > pageWidth || bitmapHeight > pageHeight) {
    float ratio = static_cast<float>(bitmapWidth) / static_cast<float>(bitmapHeight);
    const float screenRatio = static_cast<float>(pageWidth) / static_cast<float>(pageHeight);

    if (ratio > screenRatio) {
      if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP) {
        placement.cropX = 1.0f - (screenRatio / ratio);
        ratio = (1.0f - placement.cropX) * static_cast<float>(bitmapWidth) / static_cast<float>(bitmapHeight);
      }
      placement.x = 0;
      placement.y = std::round((static_cast<float>(pageHeight) - static_cast<float>(pageWidth) / ratio) / 2);
    } else {
      if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP) {
        placement.cropY = 1.0f - (ratio / screenRatio);
        ratio = static_cast<float>(bitmapWidth) / ((1.0f - placement.cropY) * static_cast<float>(bitmapHeight));
      }
      placement.x = std::round((static_cast<float>(pageWidth) - static_cast<float>(pageHeight) * ratio) / 2);
      placement.y = 0;
    }
  } else {
    placement.x = (pageWidth - bitmapWidth) / 2;
    placement.y = (pageHeight - bitmapHeight) / 2;
  }

  return placement;
}

bool parseOverlayBmpHeader(HalFile& file, OverlayBmpInfo& info, const bool logErrors) {
  if (!file) return false;
  if (!file.seek(0)) return false;

  if (readLE16(file) != 0x4D42) {
    if (logErrors) LOG_ERR("SLP", "Transparent overlay is not a BMP");
    return false;
  }

  file.seekCur(8);
  info.dataOffset = readLE32(file);

  const uint32_t dibSize = readLE32(file);
  if (dibSize < 40) {
    if (logErrors) LOG_ERR("SLP", "Unsupported BMP DIB header: %u", static_cast<unsigned>(dibSize));
    return false;
  }

  info.width = static_cast<int32_t>(readLE32(file));
  const auto rawHeight = static_cast<int32_t>(readLE32(file));
  if (rawHeight == std::numeric_limits<int32_t>::min()) {
    if (logErrors) LOG_ERR("SLP", "Bad transparent overlay dimensions: %dx%d", info.width, rawHeight);
    return false;
  }
  info.topDown = rawHeight < 0;
  info.height = info.topDown ? -rawHeight : rawHeight;

  const uint16_t planes = readLE16(file);
  const uint16_t bpp = readLE16(file);
  const uint32_t compression = readLE32(file);

  // Match Bitmap::parseHeaders(): accept BI_RGB (0) and 32bpp BI_BITFIELDS (3), but keep the same
  // byte-layout assumption as custom sleep BMPs. The renderer below treats pixels as BGRA and does not parse masks.
  if (planes != 1 || bpp != 32 || !(compression == 0 || compression == 3)) {
    if (logErrors) {
      LOG_ERR("SLP", "Transparent overlay must be 32-bit BGRA BMP (planes=%u bpp=%u comp=%u)", planes, bpp,
              static_cast<unsigned>(compression));
    }
    return false;
  }

  constexpr int MAX_IMAGE_WIDTH = 2048;
  constexpr int MAX_IMAGE_HEIGHT = 3072;
  if (info.width <= 0 || info.height <= 0 || info.width > MAX_IMAGE_WIDTH || info.height > MAX_IMAGE_HEIGHT) {
    if (logErrors) LOG_ERR("SLP", "Bad transparent overlay dimensions: %dx%d", info.width, info.height);
    return false;
  }

  info.rowBytes = static_cast<uint32_t>(info.width) * 4u;
  if (!file.seek(info.dataOffset)) {
    if (logErrors) LOG_ERR("SLP", "Failed to seek transparent overlay pixel data");
    return false;
  }

  return true;
}

uint8_t bayerThreshold4x4(const int x, const int y) {
  static constexpr uint8_t BAYER_4X4[16] = {0, 128, 32, 160, 192, 64, 224, 96, 48, 176, 16, 144, 240, 112, 208, 80};
  return BAYER_4X4[((y & 0x03) << 2) | (x & 0x03)];
}

enum class TransparentOverlayPass : uint8_t { BW, GrayscaleLsb, GrayscaleMsb };

uint8_t quantizeOverlayLum(const uint8_t lum) {
  // Match Bitmap's native-palette path: 0, 85, 170, 255 map directly to levels 0..3.
  return lum >> 6;
}

bool renderTransparentOverlayPass(HalFile& file, const OverlayBmpInfo& info, const BitmapPlacement& placement,
                                  const GfxRenderer& renderer, uint8_t* row, const TransparentOverlayPass pass) {
  if (!file.seek(info.dataOffset)) {
    LOG_ERR("SLP", "Failed to seek transparent overlay pixel data");
    return false;
  }

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const int cropPixX = std::floor(info.width * placement.cropX / 2.0f);
  const int cropPixY = std::floor(info.height * placement.cropY / 2.0f);
  const float croppedWidth = (1.0f - placement.cropX) * static_cast<float>(info.width);
  const float croppedHeight = (1.0f - placement.cropY) * static_cast<float>(info.height);

  float scale = 1.0f;
  if (croppedWidth > 0.0f && croppedHeight > 0.0f) {
    const float widthScale = static_cast<float>(pageWidth) / croppedWidth;
    const float heightScale = static_cast<float>(pageHeight) / croppedHeight;
    scale = std::min(widthScale, heightScale);
    if (scale > 1.0f) scale = 1.0f;
  }
  const bool isScaled = scale < 1.0f;

  for (int bmpY = 0; bmpY < info.height; bmpY++) {
    if (file.read(row, info.rowBytes) != static_cast<int>(info.rowBytes)) {
      LOG_ERR("SLP", "Short read in transparent overlay row %d", bmpY);
      return false;
    }

    int screenY = -cropPixY + (info.topDown ? bmpY : info.height - 1 - bmpY);
    if (isScaled) screenY = std::floor(screenY * scale);
    screenY += placement.y;

    if (screenY >= pageHeight) {
      if (info.topDown) break;
      continue;
    }
    if (screenY < 0) {
      if (!info.topDown) break;
      continue;
    }

    for (int bmpX = cropPixX; bmpX < info.width - cropPixX; bmpX++) {
      int screenX = bmpX - cropPixX;
      if (isScaled) screenX = std::floor(screenX * scale);
      screenX += placement.x;

      if (screenX >= renderer.getScreenWidth()) break;
      if (screenX < 0) continue;

      const uint8_t* pixel = row + (static_cast<size_t>(bmpX) * 4u);
      const uint8_t alpha = pixel[3];
      if (alpha < MIN_VISIBLE_ALPHA || alpha <= bayerThreshold4x4(screenX, screenY)) continue;

      const uint8_t lum = (77u * pixel[2] + 150u * pixel[1] + 29u * pixel[0]) >> 8;
      const uint8_t level = quantizeOverlayLum(lum);

      switch (pass) {
        case TransparentOverlayPass::BW:
          // Same first pass as custom bitmap sleep: all non-white levels are painted black.
          // Transparent overlay's only difference is that opaque white explicitly erases underlying text.
          renderer.drawPixel(screenX, screenY, level < 3);
          break;
        case TransparentOverlayPass::GrayscaleLsb:
        case TransparentOverlayPass::GrayscaleMsb: {
          const auto planePixel =
              grayPlanePixel(level, pass == TransparentOverlayPass::GrayscaleMsb, renderer.grayPlanesAreAbsolute());
          if (planePixel.write) renderer.drawPixel(screenX, screenY, planePixel.black);
          break;
        }
      }
    }
  }

  return true;
}

// Starts a gray plane under an overlay. Absolute planes keep the B/W base; other gray planes carry only
// the overlay's gray. Cover + Transparent redraws a gray cover (set only for absolute planes) to keep its gray levels.
// Overlay gray leaves a mask plane in the framebuffer, so a later B/W update of
// the retained sleep frame (the Picco USB charge strip) needs the B/W frame back.
// Absolute planes must keep the gray baseline: restoring the B/W frame there
// makes the next fast refresh drop the grays (Picco SSD1677).
class BwFrameKeeper {
 public:
  BwFrameKeeper(GfxRenderer& renderer, const bool keep)
      : renderer(renderer), keep(keep), stored(!keep || renderer.storeBwBuffer()) {}
  ~BwFrameKeeper() {
    if (keep && stored) renderer.restoreBwBuffer();
  }
  // False when the B/W frame could not be kept; callers must skip the gray passes.
  bool ready() const { return stored; }
  BwFrameKeeper(const BwFrameKeeper&) = delete;
  BwFrameKeeper& operator=(const BwFrameKeeper&) = delete;

 private:
  GfxRenderer& renderer;
  const bool keep;
  const bool stored;
};

bool beginOverlayGrayPlane(GfxRenderer& renderer, const Bitmap* grayCover, const GfxRenderer::RenderMode plane,
                           const bool absolute) {
  if (grayCover) {
    if (grayCover->rewindToData() != BmpReaderError::Ok) return false;
    renderer.clearScreen();
  } else if (!absolute) {
    renderer.clearScreen(0x00);
  }
  renderer.setRenderMode(plane);
  if (!grayCover) return true;
  const auto placement = calculateBitmapPlacement(grayCover->getWidth(), grayCover->getHeight(), renderer);
  return renderer.drawBitmap(*grayCover, placement.x, placement.y, renderer.getScreenWidth(),
                             renderer.getScreenHeight(), placement.cropX, placement.cropY);
}

enum class AlphaOverlayResult : uint8_t { Rendered, NotAlphaOverlay, Error };
enum class AlphaScanResult : uint8_t { Useful, NotUseful, Error };

AlphaScanResult scanForUsefulAlpha(HalFile& file, const OverlayBmpInfo& info, uint8_t* row) {
  if (!file.seek(info.dataOffset)) {
    LOG_ERR("SLP", "Failed to seek transparent overlay pixel data");
    return AlphaScanResult::Error;
  }

  bool hasVisiblePixel = false;
  bool hasNonOpaquePixel = false;
  for (int bmpY = 0; bmpY < info.height; bmpY++) {
    if (file.read(row, info.rowBytes) != static_cast<int>(info.rowBytes)) {
      LOG_ERR("SLP", "Short read while checking transparent overlay row %d", bmpY);
      return AlphaScanResult::Error;
    }

    for (int bmpX = 0; bmpX < info.width; bmpX++) {
      const uint8_t alpha = row[static_cast<size_t>(bmpX) * 4u + 3u];
      hasVisiblePixel |= alpha >= MIN_VISIBLE_ALPHA;
      hasNonOpaquePixel |= alpha < 255;
      if (hasVisiblePixel && hasNonOpaquePixel) return AlphaScanResult::Useful;
    }
  }

  return AlphaScanResult::NotUseful;
}

AlphaOverlayResult tryRenderTransparentOverlayBmp(HalFile& file, GfxRenderer& renderer, const char* pathForLog,
                                                  const Bitmap* grayCover) {
  [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
  OverlayBmpInfo info;
  if (!parseOverlayBmpHeader(file, info, false)) return AlphaOverlayResult::NotAlphaOverlay;

  const auto placement = calculateBitmapPlacement(info.width, info.height, renderer);
  auto row = makeUniqueNoThrow<uint8_t[]>(info.rowBytes);
  if (!row) {
    LOG_ERR("SLP", "OOM: transparent overlay row (%u bytes)", static_cast<unsigned>(info.rowBytes));
    return AlphaOverlayResult::Error;
  }

  const auto alphaScanResult = scanForUsefulAlpha(file, info, row.get());
  if (alphaScanResult == AlphaScanResult::Error) return AlphaOverlayResult::Error;
  if (alphaScanResult == AlphaScanResult::NotUseful) return AlphaOverlayResult::NotAlphaOverlay;

  LOG_DBG("SLP", "Rendering transparent overlay: %s (%dx%d)", pathForLog, info.width, info.height);

  if (!renderTransparentOverlayPass(file, info, placement, renderer, row.get(), TransparentOverlayPass::BW))
    return AlphaOverlayResult::Error;
  const bool absolute = renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const BwFrameKeeper bwFrame(renderer, !absolute);
  if (!bwFrame.ready()) {
    renderer.displayBuffer(kSleepClean);
    return AlphaOverlayResult::Rendered;
  }
  if (absolute) {
    cleanBeforeAbsoluteGray(renderer);
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer))) return AlphaOverlayResult::Error;
  } else {
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  }

  // Absolute planes retain B/W background bits; each visible overlay pixel is rewritten in both passes.
  if (!beginOverlayGrayPlane(renderer, grayCover, GfxRenderer::GRAYSCALE_LSB, absolute) ||
      !renderTransparentOverlayPass(file, info, placement, renderer, row.get(), TransparentOverlayPass::GrayscaleLsb)) {
    renderer.setRenderMode(GfxRenderer::BW);
    // Keep the current display instead of trying another overlay with a
    // framebuffer that now contains an incomplete gray plane.
    return AlphaOverlayResult::Rendered;
  }
  renderer.copyGrayscaleLsbBuffers();

  if (!beginOverlayGrayPlane(renderer, grayCover, GfxRenderer::GRAYSCALE_MSB, absolute) ||
      !renderTransparentOverlayPass(file, info, placement, renderer, row.get(), TransparentOverlayPass::GrayscaleMsb)) {
    renderer.setRenderMode(GfxRenderer::BW);
    return AlphaOverlayResult::Rendered;
  }
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  return AlphaOverlayResult::Rendered;
}

enum class SleepRecentKind : uint8_t { Standard, Overlay };

void getLCGState(const SleepRecentKind kind, uint32_t& seed, uint32_t& state, uint16_t& indexesLeft,
                 uint16_t& indexesTotal) {
  switch (kind) {
    case SleepRecentKind::Overlay:
      APP_STATE.getSleepOverlayLCG(seed, state, indexesLeft, indexesTotal);
      break;
    case SleepRecentKind::Standard:
      APP_STATE.getSleepLCG(seed, state, indexesLeft, indexesTotal);
      break;
  }
}

void setLCGState(const SleepRecentKind kind, uint32_t seed, uint32_t state, uint16_t indexesLeft,
                 uint16_t indexesTotal) {
  switch (kind) {
    case SleepRecentKind::Overlay:
      APP_STATE.setSleepOverlayLCG(seed, state, indexesLeft, indexesTotal);
      break;
    case SleepRecentKind::Standard:
      APP_STATE.setSleepLCG(seed, state, indexesLeft, indexesTotal);
      break;
  }
}

HalFile findNextSleepCandidate(HalFile& dir, const SleepRecentKind recentKind, char* name) {
  for (auto dirFile = dir.openNextFile(); dirFile; dirFile = dir.openNextFile()) {
    if (dirFile.isDirectory()) continue;

    dirFile.getName(name, MAX_SLEEP_FILE_NAME_LEN);
    if (name[0] == '\0' || name[0] == '.') continue;

    const bool isBmp = FsHelpers::hasBmpExtension(name);
    const bool isPng = recentKind == SleepRecentKind::Overlay && FsHelpers::hasPngExtension(std::string_view{name});
    if (!isBmp && !isPng) {
      LOG_DBG("SLP", "Skipping unsupported sleep image: %s", name);
      continue;
    }

    return dirFile;
  }
  return {};
}

bool isValidSleepCandidate(HalFile& file, const char* name) {
  if (FsHelpers::hasPngExtension(std::string_view{name})) return isValidPngHeader(file);
  Bitmap bitmap(file);
  return bitmap.parseHeaders() == BmpReaderError::Ok;
}

HalFile openSleepCandidate(const char* dirPath, uint16_t localIndex, SleepRecentKind recentKind, char* name) {
  auto dir = Storage.open(dirPath);
  if (!dir || !dir.isDirectory()) return {};
  for (uint16_t index = 0; index < localIndex; ++index) {
    if (!findNextSleepCandidate(dir, recentKind, name)) return {};
  }
  return findNextSleepCandidate(dir, recentKind, name);
}

bool selectRandomSleepFile(const char* firstDirPath, const char* secondDirPath, const SleepRecentKind recentKind,
                           std::string& selectedPath) {
  selectedPath.clear();
  auto name = makeUniqueNoThrow<char[]>(MAX_SLEEP_FILE_NAME_LEN);
  if (!name) {
    LOG_ERR("SLP", "OOM: sleep filename buffer");
    return false;
  }

  constexpr size_t DIRECTORY_COUNT = 2;
  const char* dirPaths[DIRECTORY_COUNT] = {firstDirPath, secondDirPath};
  uint16_t directoryCounts[DIRECTORY_COUNT] = {};
  uint16_t fileCount = 0;
  for (size_t i = 0; i < DIRECTORY_COUNT; i++) {
    auto dir = Storage.open(dirPaths[i]);
    if (!dir || !dir.isDirectory()) continue;

    const auto remainingCapacity = static_cast<uint16_t>(UINT16_MAX - fileCount);
    while (directoryCounts[i] < remainingCapacity && findNextSleepCandidate(dir, recentKind, name.get())) {
      directoryCounts[i]++;
    }
    fileCount = static_cast<uint16_t>(fileCount + directoryCounts[i]);
  }

  if (fileCount == 0) return false;

  // Hull-Dobell theorem conditions for full period over mod 2^k: odd increment c and multiplier a = 5
  // (a - 1 divisible by 4) give period m for any seed; m = 1 is trivial.
  // https://en.wikipedia.org/wiki/Linear_congruential_generator#Period_length
  // Cycle-walking skips states >= fileCount, visiting every image once per cycle and finding a valid index
  // within at most lcgM steps.
  uint16_t lcgIndexesLeft, lcgIndexesTotal;
  uint32_t lcgSeed, lcgState;
  uint32_t lcgM = 1;

  getLCGState(recentKind, lcgSeed, lcgState, lcgIndexesLeft, lcgIndexesTotal);

  while (lcgM < fileCount) {
    lcgM <<= 1;
  }

  const uint32_t lastShownIndex = lcgIndexesTotal == fileCount ? lcgState : lcgM;
  uint32_t lcgC = (lcgSeed * 2u + 1u) % lcgM;
  const auto advanceIndex = [&]() {
    do {
      lcgState = (5u * lcgState + lcgC) % lcgM;
    } while (lcgState >= fileCount);
  };

  if (lcgIndexesLeft == 0 || lcgIndexesTotal != fileCount || lcgIndexesLeft > fileCount || lcgState >= lcgM) {
    uint16_t previousIndexes[CrossPointState::SLEEP_AVOID_REPEAT_LOOKBACK];
    uint8_t previousCount = 0;
    const uint8_t window =
        static_cast<uint8_t>(std::min<uint16_t>(fileCount / 2, CrossPointState::SLEEP_AVOID_REPEAT_LOOKBACK));
    if (lcgIndexesLeft == 0 && lcgIndexesTotal == fileCount && lcgState < fileCount) {
      // Invert the completed cycle (5 * 0xCCCCCCCD = 1 mod 2^32) to obtain recently visited indexes.
      static constexpr uint32_t LCG_MULTIPLIER_INVERSE = 0xCCCCCCCDu;
      uint32_t previousState = lcgState;
      for (uint32_t step = 0; step < lcgM && previousCount < window; ++step) {
        if (previousState < fileCount) previousIndexes[previousCount++] = static_cast<uint16_t>(previousState);
        previousState = (LCG_MULTIPLIER_INVERSE * (previousState - lcgC)) & (lcgM - 1u);
      }
    }

    lcgIndexesLeft = lcgIndexesTotal = fileCount;
    const auto isPreviousIndex = [&](uint32_t index) {
      return std::find(previousIndexes, previousIndexes + previousCount, index) != previousIndexes + previousCount;
    };

    // Find a new seed that
    // 1. doesn't immediately repeat an image
    // 2. has the fewest overlaps with previousIndexes in the remaining first "window" generations
    // 3. ideally isn't the same seed as the previous one
    uint8_t bestOverlapCount = window + 1;
    const uint32_t prevLcgSeed = lcgSeed;
    static constexpr uint8_t MAX_SEED_ATTEMPTS = 16;
    for (uint8_t attempt = 0; attempt < MAX_SEED_ATTEMPTS; ++attempt) {
      const uint32_t candidateSeed = static_cast<uint32_t>(random(lcgM));
      const uint32_t candidateC = (candidateSeed * 2u + 1u) % lcgM;
      uint32_t candidateState = candidateSeed;
      for (uint32_t step = 0; step < lcgM; ++step) {
        candidateState = (5u * candidateState + candidateC) % lcgM;
        if (candidateState < fileCount && !isPreviousIndex(candidateState)) break;
      }

      const uint32_t firstState = candidateState;
      uint8_t overlapCount = 0;

      if (previousCount > 0 && candidateSeed == prevLcgSeed) {
        // assume some overlaps for the previous seed to penalize it for selection.
        overlapCount = window > 1 ? window / 2 : 1;
      } else {
        uint8_t generatedCount = 1;
        for (uint32_t step = 0; step < lcgM && generatedCount < window && previousCount > 0; ++step) {
          candidateState = (5u * candidateState + candidateC) % lcgM;
          if (candidateState >= fileCount) continue;
          ++generatedCount;
          if (isPreviousIndex(candidateState)) ++overlapCount;
        }
      }

      if (overlapCount < bestOverlapCount) {
        bestOverlapCount = overlapCount;
        lcgSeed = candidateSeed;
        lcgState = firstState;
      }
      if (overlapCount == 0) break;
    }
    lcgC = (lcgSeed * 2u + 1u) % lcgM;
  } else {
    advanceIndex();
  }

  bool wrapped = false;
  std::unique_ptr<uint8_t[]> validCandidates;
  const auto candidateBit = [](uint32_t index) { return 1u << (index % 8); };
  for (uint16_t attempted = 0; attempted < fileCount; ++attempted) {
    if (!validCandidates || (validCandidates[lcgState / 8] & candidateBit(lcgState))) {
      const size_t directoryIndex = lcgState < directoryCounts[0] ? 0 : 1;
      const uint16_t localIndex = directoryIndex == 0 ? lcgState : lcgState - directoryCounts[0];
      const char* dirPath = dirPaths[directoryIndex];
      auto file = openSleepCandidate(dirPath, localIndex, recentKind, name.get());
      if (!file) return !selectedPath.empty();

      if (validCandidates || isValidSleepCandidate(file, name.get())) {
        const bool deferredLast = !selectedPath.empty();
        selectedPath.reserve(strlen(dirPath) + 1 + strlen(name.get()));
        selectedPath = dirPath;
        selectedPath += '/';
        selectedPath += name.get();
        // Repeat the last image only if this search finds no other valid candidate.
        if (lcgState != lastShownIndex) {
          if (wrapped) {
            // Start the next cycle at this pick. Seeds m/2 apart use the same increment.
            if (lcgM > 2) lcgSeed = (lcgSeed + 1u + static_cast<uint32_t>(random(lcgM / 2u - 1u))) % lcgM;
          }
          if (wrapped || deferredLast) {
            // Start at this pick so a deferred image still gets a turn in the cycle.
            lcgIndexesLeft = fileCount;
          }
          setLCGState(recentKind, lcgSeed, lcgState, lcgIndexesLeft - 1, lcgIndexesTotal);
          APP_STATE.saveToFile();
          return true;
        }
      } else {
        // Validate in directory order once, then retry in shuffle order using one bit per candidate.
        file.close();
        const size_t bitmapBytes = (static_cast<size_t>(fileCount) + 7) / 8;
        validCandidates = makeUniqueNoThrow<uint8_t[]>(bitmapBytes);
        if (!validCandidates) {
          LOG_ERR("SLP", "OOM: sleep candidate map (%zu bytes)", bitmapBytes);
          return !selectedPath.empty();
        }
        uint32_t index = 0;
        for (size_t i = 0; i < DIRECTORY_COUNT; ++i) {
          if (directoryCounts[i] == 0) continue;
          auto dir = Storage.open(dirPaths[i]);
          if (!dir || !dir.isDirectory()) return !selectedPath.empty();
          for (uint16_t entry = 0; entry < directoryCounts[i]; ++entry, ++index) {
            auto candidate = findNextSleepCandidate(dir, recentKind, name.get());
            if (!candidate) return !selectedPath.empty();
            if (index != lcgState && isValidSleepCandidate(candidate, name.get())) {
              validCandidates[index / 8] |= candidateBit(index);
            }
          }
        }
      }
    }

    if (attempted + 1 == fileCount) break;
    if (--lcgIndexesLeft == 0) {
      lcgIndexesLeft = fileCount;
      wrapped = true;
    }
    advanceIndex();
  }

  return !selectedPath.empty();
}

bool drawSleepPopupPreservingFrame(GfxRenderer& renderer) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int frameThickness = metrics.popupFrameThickness;
  const int popupY = static_cast<int>(renderer.getScreenHeight() * metrics.popupTopOffsetRatio);
  const int popupHeight = renderer.getLineHeight(UI_12_FONT_ID) + metrics.popupMarginY * 2;
  const int bandTop = std::max(0, popupY - frameThickness);
  const int bandBottom = std::min(renderer.getScreenHeight(), popupY + popupHeight + frameThickness);
  const int bandHeight = bandBottom - bandTop;
  const size_t bandBytes = renderer.getRegionByteSize(0, bandTop, renderer.getScreenWidth(), bandHeight);

  auto savedBand = makeUniqueNoThrow<uint8_t[]>(bandBytes);
  if (!savedBand) {
    LOG_ERR("SLP", "OOM: sleep popup background (%u bytes)", static_cast<unsigned>(bandBytes));
    return false;
  }
  if (!renderer.copyRegionToBuffer(0, bandTop, renderer.getScreenWidth(), bandHeight, savedBand.get(), bandBytes)) {
    LOG_ERR("SLP", "Failed to save sleep popup background");
    return false;
  }

  GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
  if (!renderer.copyBufferToRegion(0, bandTop, renderer.getScreenWidth(), bandHeight, savedBand.get(), bandBytes)) {
    LOG_ERR("SLP", "Failed to restore sleep popup background");
    return false;
  }
  return true;
}

void releaseSdFontCachesForDecode(const GfxRenderer& renderer) {
  if (auto* fcm = renderer.getFontCacheManager()) {
    LOG_DBG("SLP", "Free heap before SD font cache release: %d bytes", ESP.getFreeHeap());
    fcm->releaseSdFontCaches();
    LOG_DBG("SLP", "Free heap before sleep image decode: %d bytes", ESP.getFreeHeap());
  }
}

}  // namespace

void SleepActivity::onEnter() {
  Activity::onEnter();

  const bool renderQuickResume =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);

  if (renderQuickResume) {
    // Quick Resume keeps the current frame as-is, so the driver's inversion
    // state stays too: a night-mode page sleeps in night polarity, and the
    // moon icon inverts with it at transfer like any other draw.
    return renderLastScreenSleepScreen();
  }

  const bool frameWasInverted = display.isInverted();

  // The remaining sleep screens draw fresh content in normal polarity. This
  // activity draws directly from onEnter (outside ActivityManager's
  // per-render polarity resolution), so clear any inversion left over from a
  // night-mode reader render.
  display.setInverted(false);

  const uint8_t sleepScreen = SETTINGS.sleepScreen;
  if (sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::TRANSPARENT_CUSTOM ||
      sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
    // Transparent mode retains the current framebuffer. Materialize any
    // output-level inversion first so the retained content keeps its visible
    // polarity after the display driver returns to normal.
    if (frameWasInverted) renderer.invertScreen();
    if (APP_STATE.lastSleepFromReader) {
      ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    }
    drawSleepPopupPreservingFrame(renderer);
    if (APP_STATE.lastSleepFromReader) {
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
    }
    // Under the popup, before the sleep screen replaces it: the measurement
    // lightens dark areas of whatever is shown. Only on USB power: it adds
    // about 9 s to every sleep.
    if (gpio.isUsbConnected()) display.refreshVcom();
    releaseSdFontCachesForDecode(renderer);
    if (sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
      return renderCoverSleepScreen();
    }
    return renderTransparentCustomSleepScreen();
  }

  // Show popup with reader orientation only when going to sleep from reader
  if (APP_STATE.lastSleepFromReader) {
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  } else {
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
  }
  // Under the popup, before the sleep screen replaces it (see above). Quick
  // Resume keeps its frame, so it never measures.
  if (gpio.isUsbConnected()) display.refreshVcom();

  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::BLANK):
      return renderBlankSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM):
      return renderCustomSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER):
      return renderCoverSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      if (APP_STATE.lastSleepFromReader) {
        return renderCoverSleepScreen();
      } else {
        return renderCustomSleepScreen();
      }
    default:
      return renderDefaultSleepScreen();
  }
}

bool SleepActivity::renderCustomSleepBmp(const std::string& path) const {
  HalFile file;
  if (!Storage.openFileForRead("SLP", path, file)) return false;
  Bitmap source(file);
  if (source.parseHeaders() != BmpReaderError::Ok) return false;
  LOG_DBG("SLP", "Loading: %s", path.c_str());

  const bool thresholds = useOriginalCoverThresholds(renderer);
  bool screenReady;
  {
    // The image is in panel pixels; under UI scale the screen size would be in logical units.
    [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
    screenReady = source.getWidth() == renderer.getScreenWidth() && source.getHeight() == renderer.getScreenHeight() &&
                  source.hasNativePalette();
  }
  if (screenReady) {
    renderBitmapSleepScreen(source);
    return true;
  }

  // Like book covers: scale once into a cached screen-sized BMP (dithered for 2-bit, plain gray for 8-bit).
  const bool crop = SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;
  // Without a cover filter, gray-UI panels draw the sleep image in 16 levels from 8-bit gray data, so
  // the cache is 8-bit and never needs a 2-bit pass. B/W images keep the B/W path.
  const bool gray8 = CROSSPOINT_GRAY_UI && !source.is1Bit() &&
                     SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;
  // Same-sized BMPs share a byte count, so the key includes mtime; |n avoids reusing old dithered caches;
  // |g marks the 8-bit gray cache.
  const std::string key = path + '|' + std::to_string(file.size()) + '|' + std::to_string(file.modificationTime()) +
                          '|' + std::to_string(renderer.getScreenWidth()) + 'x' +
                          std::to_string(renderer.getScreenHeight()) + (crop ? "|c" : "|f") +
                          (thresholds ? std::string("|t") + panelGrayLevelsTag() : "") +
                          (source.hasNativePalette() ? "|n" : "") + (gray8 ? "|g" : "");
  const std::string cachePath = "/.crosspoint/sleep_" + std::to_string(std::hash<std::string>{}(key)) + ".bmp";
  if (!Storage.exists(cachePath.c_str())) {
    const std::string tmpPath = cachePath + ".tmp";
    HalFile out;
    bool ok = Storage.openFileForWrite("SLP", tmpPath, out) &&
              (gray8 ? BmpToBmpConverter::bmpFileToGray8BmpStream(file, out, crop)
                     : BmpToBmpConverter::bmpFileToBmpStream(file, out, crop, thresholds));
    if (out.isOpen()) ok = out.close() && ok;
    ok = ok && Storage.rename(tmpPath.c_str(), cachePath.c_str());
    if (!ok) Storage.remove(tmpPath.c_str());
  }
  HalFile cached;
  if (Storage.openFileForRead("SLP", cachePath, cached)) {
    // Dither at draw time if an 8-bit cache falls back to the four-tone path.
    Bitmap bitmap(cached, gray8, gray8 && thresholds);
    const BmpReaderError err = bitmap.parseHeaders();
    if (err == BmpReaderError::Ok) {
      renderBitmapSleepScreen(bitmap);
      return true;
    }
    cached.close();
    // No memory for the ditherer does not make the cache bad.
    if (err != BmpReaderError::OomDitherer) Storage.remove(cachePath.c_str());
  }
  LOG_ERR("SLP", "Sleep image conversion failed; drawing %s directly", path.c_str());

  Bitmap bitmap(file, true, thresholds);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
  renderBitmapSleepScreen(bitmap);
  return true;
}

void SleepActivity::renderCustomSleepScreen() const {
  // /sleep.bmp on the SD root takes priority over both custom sleep directories.
  if (renderCustomSleepBmp("/sleep.bmp")) return;

  std::string selectedPath;
  selectRandomSleepFile("/.sleep", "/sleep", SleepRecentKind::Standard, selectedPath);
  if (!selectedPath.empty()) {
    delay(100);
    if (renderCustomSleepBmp(selectedPath)) return;
  }

  renderDefaultSleepScreen();
}

// Sleep screens paint with kSleepClean: HALF, not
// the multi-flash GC waveform (0xF7) that FULL_REFRESH selects (#2471's blinking
// complaint), except on Metalio.
const uint8_t* selectBookGlyph(const std::string& bookPath, const std::string& title, const std::string& author) {
  std::string meta = title + " " + author + " " + bookPath;
  for (char& c : meta) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  auto hasAny = [&](std::initializer_list<const char*> terms) {
    for (const char* t : terms) {
      if (meta.find(t) != std::string::npos) return true;
    }
    return false;
  };
  if (hasAny({"history",   "fukuyama",  "republic",  "empire",     "rome",      "roman", "greek",     "athens",
              "democracy", "politics",  "political", "philosophy", "hegel",     "plato", "aristotle", "civilization",
              "state",     "sovereign", "liberal",   "last man",   "leviathan", "prince"})) {
    return BookGlyphAssets::kGlyph_Classical;
  }
  if (hasAny({"dune", "foundation", "mars", "space", "star", "cosmos", "galaxy", "planet", "solar", "robot", "android",
              "hyperion", "neuromancer", "ender", "three-body", "orbit"})) {
    return BookGlyphAssets::kGlyph_Cosmos;
  }
  if (hasAny({"odyssey", "moby", "whale", "ocean", "sea", "voyage", "island", "ship", "sail", "captain", "treasure",
              "mariner", "nautilus"})) {
    return BookGlyphAssets::kGlyph_Voyage;
  }
  if (hasAny({"mountain", "peak", "ring", "hobbit", "tolkien", "dragon", "forest", "walden", "wild", "earthsea",
              "wizard", "quest", "sword", "tower", "snow", "nordic"})) {
    return BookGlyphAssets::kGlyph_Mountains;
  }
  return BookGlyphAssets::kGlyph_OpenBook;
}

void drawCenteredGlyph(const GfxRenderer& renderer, const uint8_t* bitmap, int size, int yOffset = 0, int xOffset = 0) {
  if (!bitmap || size <= 0) return;
  const int startX = (renderer.getScreenWidth() - size) / 2 + xOffset;
  const int startY = (renderer.getScreenHeight() - size) / 2 + yOffset;
  const int rowBytes = (size + 7) / 8;
  for (int row = 0; row < size; ++row) {
    const uint8_t* rowPtr = bitmap + row * rowBytes;
    for (int col = 0; col < size; ++col) {
      if (rowPtr[col >> 3] & (0x80 >> (col & 7))) {
        renderer.drawPixel(startX + col, startY + row, true);
      }
    }
  }
}

void drawStampGlyph(const GfxRenderer& renderer, const BookGlyphAssets::StampGlyph* g, int cursorX, int lineTopY) {
  if (!g || g->width == 0 || g->height == 0) return;
  const int gx0 = cursorX + g->xOffset;
  const int gy0 = lineTopY + g->yOffset;
  const int rowBytes = (g->width + 7) / 8;
  for (int row = 0; row < g->height; ++row) {
    const uint8_t* rowPtr = g->bitmap + row * rowBytes;
    for (int col = 0; col < g->width; ++col) {
      if (rowPtr[col >> 3] & (0x80 >> (col & 7))) {
        renderer.drawPixel(gx0 + col, gy0 + row, true);
      }
    }
  }
}

int drawLockProgressStamp(const GfxRenderer& renderer, int progress, int borderPx, bool atTop = false) {
  if (progress < 0) return 0;
  char text[12];
  std::snprintf(text, sizeof(text), "%d%%", progress);

  constexpr size_t kCount = sizeof(BookGlyphAssets::kStampGlyphs) / sizeof(BookGlyphAssets::kStampGlyphs[0]);
  auto findGlyph = [&](char ch) -> const BookGlyphAssets::StampGlyph* {
    for (size_t i = 0; i < kCount; ++i) {
      if (BookGlyphAssets::kStampGlyphs[i].ch == ch) return &BookGlyphAssets::kStampGlyphs[i];
    }
    return nullptr;
  };

  constexpr int kTracking = 1;
  int totalW = 0;
  int maxInkBottom = 0;
  for (size_t i = 0; text[i] != '\0'; ++i) {
    if (const auto* g = findGlyph(text[i])) {
      totalW += g->advance;
      if (text[i + 1] != '\0') totalW += kTracking;
      maxInkBottom = std::max(maxInkBottom, static_cast<int>(g->yOffset) + static_cast<int>(g->height));
    }
  }
  if (totalW <= 0) return 0;

  constexpr int kRightPad = 24;
  constexpr int kBottomPad = 22;
  // At the top it heads the left-hand column; at the bottom it sits in the right corner.
  int cursorX = atTop ? borderPx + kRightPad : renderer.getScreenWidth() - borderPx - kRightPad - totalW;
  const int lineTopY = atTop ? borderPx + 16 : renderer.getScreenHeight() - borderPx - kBottomPad - maxInkBottom;

  for (size_t i = 0; text[i] != '\0'; ++i) {
    const auto* g = findGlyph(text[i]);
    if (!g) continue;
    drawStampGlyph(renderer, g, cursorX, lineTopY);
    cursorX += g->advance + kTracking;
  }
  return totalW;
}

// The lock-screen stamp fonts are ASCII only. Fold accented letters and typographic
// punctuation so "Númenor" does not print as "NMENOR".
std::string foldForStamp(const std::string& text) {
  // U+00C0..U+00DF; U+00E0..U+00FF repeat it in lower case.
  static constexpr const char* kLatin1[32] = {"A", "A", "A", "A", "A", "A", "AE", "C", "E",  "E", "E",
                                              "E", "I", "I", "I", "I", "D", "N",  "O", "O",  "O", "O",
                                              "O", "",  "O", "U", "U", "U", "U",  "Y", "TH", "SS"};
  // U+0100..U+017F, one base letter each; the two ligatures are handled below.
  static constexpr char kExtendedA[] =
      "AAAAAACCCCCCCCDDDDEEEEEEEEEEGGGGGGGGHHHHIIIIIIIIIIIIJJKKKLLLLLLLLLLNNNNNNNNNOOOOOOOORRRRRRSSSSSSSSTTTTTT"
      "UUUUUUUUUUUUWWYYYZZZZZZS";
  static_assert(sizeof(kExtendedA) == 128 + 1);

  std::string out;
  out.reserve(text.size());
  const auto* p = reinterpret_cast<const unsigned char*>(text.c_str());
  while (const uint32_t cp = utf8NextCodepoint(&p)) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp == 0xFF) {
      out.push_back('Y');
    } else if (cp == 0xF7) {
      continue;  // division sign
    } else if (cp >= 0xC0 && cp <= 0xFF) {
      out += kLatin1[cp & 0x1F];
    } else if (cp == 0x132 || cp == 0x133) {
      out += "IJ";
    } else if (cp == 0x152 || cp == 0x153) {
      out += "OE";
    } else if (cp >= 0x100 && cp <= 0x17F) {
      out.push_back(kExtendedA[cp - 0x100]);
    } else if (cp == 0x218 || cp == 0x219) {
      out.push_back('S');  // Romanian comma-below letters
    } else if (cp == 0x21A || cp == 0x21B) {
      out.push_back('T');
    } else if (cp == 0x2018 || cp == 0x2019) {
      out.push_back('\'');
    } else if (cp == 0x2013 || cp == 0x2014) {
      out.push_back('-');
    } else if (cp == 0x2026) {
      out += "...";
    } else if (cp == 0xA0) {
      out.push_back(' ');
    }
  }
  return out;
}

int drawLockAuthorStamp(const GfxRenderer& renderer, const std::string& author, int borderPx, int rightReservedW,
                        int columnW = 0) {
  constexpr int kSidePad = 24;
  constexpr int kBottomPad = 22;
  const int fallbackTopY = renderer.getScreenHeight() - borderPx - kBottomPad;
  // With no author the title sits low enough to hit the percent stamp; lift it.
  if (author.empty()) return rightReservedW > 0 ? fallbackTopY - 24 : fallbackTopY;

  constexpr size_t kCount = sizeof(BookGlyphAssets::kAuthorGlyphs) / sizeof(BookGlyphAssets::kAuthorGlyphs[0]);
  auto findGlyph = [&](char ch) -> const BookGlyphAssets::StampGlyph* {
    for (size_t i = 0; i < kCount; ++i) {
      if (BookGlyphAssets::kAuthorGlyphs[i].ch == ch) return &BookGlyphAssets::kAuthorGlyphs[i];
    }
    return nullptr;
  };

  std::string upper;
  upper.reserve(author.size());
  for (unsigned char c : foldForStamp(author)) {
    const char uc = static_cast<char>(std::toupper(c));
    if (findGlyph(uc) != nullptr) {
      upper.push_back(uc);
    }
  }
  while (!upper.empty() && upper.front() == ' ') upper.erase(upper.begin());
  while (!upper.empty() && upper.back() == ' ') upper.pop_back();
  if (upper.empty()) return fallbackTopY;

  // Stack as: [first + middle names/initials] on line 1, [last name] on line 2.
  std::string line1;
  std::string line2 = upper;
  const size_t lastSpace = upper.rfind(' ');
  if (lastSpace != std::string::npos) {
    line1 = upper.substr(0, lastSpace);
    while (!line1.empty() && line1.back() == ' ') line1.pop_back();
    line2 = upper.substr(lastSpace + 1);
  }

  const int startX = borderPx + kSidePad;
  constexpr int kTracking = 2;
  constexpr int kLineGap = 6;
  const int maxW = (columnW > 0 ? columnW : renderer.getScreenWidth() - 2 * (borderPx + kSidePad)) -
                   (rightReservedW > 0 ? rightReservedW + 24 : 0);
  if (maxW <= 40) return fallbackTopY;

  int capInkBottom = 18;
  int capHeight = 14;
  int capTop = 4;
  if (const auto* gA = findGlyph('A')) {
    capInkBottom = static_cast<int>(gA->yOffset) + static_cast<int>(gA->height);
    capHeight = static_cast<int>(gA->height);
    capTop = static_cast<int>(gA->yOffset);
  }

  const int line2TopY = renderer.getScreenHeight() - borderPx - kBottomPad - capInkBottom;
  const int line1TopY = line2TopY - capHeight - kLineGap;

  auto drawLine = [&](const std::string& s, int lineTopY) {
    int cursorX = startX;
    for (size_t i = 0; i < s.size(); ++i) {
      const auto* g = findGlyph(s[i]);
      if (!g) continue;
      if ((cursorX - startX) + g->advance > maxW) break;
      drawStampGlyph(renderer, g, cursorX, lineTopY);
      cursorX += g->advance + kTracking;
    }
  };

  if (!line1.empty()) drawLine(line1, line1TopY);
  drawLine(line2, line2TopY);
  return (line1.empty() ? line2TopY : line1TopY) + capTop;
}

void drawLockTitleStamp(const GfxRenderer& renderer, const std::string& title, int borderPx, int anchorBottomY,
                        int columnW = 0) {
  if (title.empty()) return;

  constexpr size_t kCount = sizeof(BookGlyphAssets::kTitleGlyphs) / sizeof(BookGlyphAssets::kTitleGlyphs[0]);
  auto findGlyph = [&](char ch) -> const BookGlyphAssets::StampGlyph* {
    for (size_t i = 0; i < kCount; ++i) {
      if (BookGlyphAssets::kTitleGlyphs[i].ch == ch) return &BookGlyphAssets::kTitleGlyphs[i];
    }
    return nullptr;
  };

  constexpr int kTracking = 1;
  auto measure = [&](const std::string& s) -> int {
    int w = 0;
    for (size_t i = 0; i < s.size(); ++i) {
      if (const auto* g = findGlyph(s[i])) {
        w += g->advance;
        if (i + 1 < s.size()) w += kTracking;
      }
    }
    return w;
  };

  // Uppercase and filter to supported glyphs, collapsing runs of whitespace.
  std::string upper;
  upper.reserve(title.size());
  bool prevSpace = true;
  for (unsigned char c : foldForStamp(title)) {
    const char uc = static_cast<char>(std::toupper(c));
    if (uc == ' ' || uc == '\t' || uc == '\n' || uc == '\r') {
      if (!prevSpace) {
        upper.push_back(' ');
        prevSpace = true;
      }
    } else if (findGlyph(uc) != nullptr) {
      upper.push_back(uc);
      prevSpace = false;
    }
  }
  while (!upper.empty() && upper.back() == ' ') upper.pop_back();
  if (upper.empty()) return;

  constexpr int kSidePad = 24;
  constexpr int kGapAboveAuthor = 20;
  constexpr int kLineGap = 7;
  constexpr int kMaxLines = 4;
  const int startX = borderPx + kSidePad;
  const int innerW = columnW > 0 ? columnW : renderer.getScreenWidth() - 2 * startX;
  if (innerW * 58 / 100 <= 60) return;

  // Greedy word wrap into left-aligned lines; false if the text does not fit whole.
  std::vector<std::string> lines;
  const auto wrap = [&](const std::string& text, const int maxW) {
    lines.clear();
    std::string cur;
    bool fits = true;
    size_t pos = 0;
    while (pos < text.size()) {
      size_t sp = text.find(' ', pos);
      if (sp == std::string::npos) sp = text.size();
      const std::string word = text.substr(pos, sp - pos);
      pos = sp + 1;
      if (measure(word) > maxW) fits = false;
      const std::string candidate = cur.empty() ? word : (cur + " " + word);
      if (!cur.empty() && measure(candidate) > maxW) {
        lines.push_back(cur);
        if (static_cast<int>(lines.size()) >= kMaxLines) return false;
        cur = word;
      } else {
        cur = candidate;
      }
    }
    if (!cur.empty()) lines.push_back(cur);
    return fits;
  };

  // A narrow column suits short titles. A long one gets the full width, then
  // loses its subtitle, and only then is cut with an ellipsis.
  int maxW = columnW > 0 ? innerW : innerW * 58 / 100;
  if (!wrap(upper, maxW)) {
    maxW = innerW;
    if (!wrap(upper, maxW)) {
      const size_t colon = upper.find(':');
      if (colon == std::string::npos || colon == 0 || !wrap(upper.substr(0, colon), maxW)) {
        wrap(upper, maxW);
        if (!lines.empty()) {
          std::string& last = lines.back();
          while (!last.empty() && measure(last + "...") > maxW) last.pop_back();
          last += "...";
        }
      }
    }
  }
  if (lines.empty()) return;

  int capHeight = 16;
  int capInkBottom = 20;
  if (const auto* gA = findGlyph('A')) {
    capHeight = static_cast<int>(gA->height);
    capInkBottom = static_cast<int>(gA->yOffset) + static_cast<int>(gA->height);
  }

  const int lastLineTopY = anchorBottomY - kGapAboveAuthor - capInkBottom;
  const int firstLineTopY = lastLineTopY - static_cast<int>(lines.size() - 1) * (capHeight + kLineGap);

  int lineTopY = firstLineTopY;
  for (const auto& line : lines) {
    int cursorX = startX;
    for (size_t i = 0; i < line.size(); ++i) {
      const auto* g = findGlyph(line[i]);
      if (!g) continue;
      if ((cursorX - startX) + g->advance > maxW) break;
      drawStampGlyph(renderer, g, cursorX, lineTopY);
      cursorX += g->advance + kTracking;
    }
    lineTopY += capHeight + kLineGap;
  }
}

void SleepActivity::renderDefaultSleepScreen() const {
  if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::TRANSPARENT_CUSTOM &&
      SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
    renderBlankSleepScreen();
  }

  // Identify the currently active or most recently read book.
  std::string bookPath = APP_STATE.openEpubPath;
  std::string bookTitle;
  std::string bookAuthor;
  const auto& recents = RECENT_BOOKS.getBooks();
  for (const auto& b : recents) {
    if (!bookPath.empty() && b.path == bookPath) {
      bookTitle = b.title;
      bookAuthor = b.author;
      break;
    }
  }
  if (bookTitle.empty() && !recents.empty()) {
    if (bookPath.empty()) bookPath = recents.front().path;
    bookTitle = recents.front().title;
    bookAuthor = recents.front().author;
  }

  // Held sideways when books are: the words take a column on the left, the glyph the right.
  const bool sideways = piccoSideways();
  if (sideways) ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  constexpr int kColumnW = 292;
  constexpr int kGlyphLeft = 344;  // where the glyph's half begins

  renderer.clearScreen();

  // Thick solid frame flush at the edge of the screen.
  constexpr int kEdgeBorderPx = 28;
  renderer.drawRect(0, 0, renderer.getScreenWidth(), renderer.getScreenHeight(), kEdgeBorderPx, true);

  // Custom art, most specific first: the book's own sidecar, then the shared
  // defaults under GLYPH_DIR (publication, genre, author, default.bmp).
  std::string customPath;
  int glyphX = 0, glyphY = 0, glyphW = 0, glyphH = 0;
  const auto drawGlyphFile = [this, sideways, &glyphX, &glyphY, &glyphW, &glyphH](const std::string& path,
                                                                                   int overrideW = 0,
                                                                                   int overrideH = 0,
                                                                                   int overrideX = 0,
                                                                                   int overrideY = 0) {
    HalFile file;
    if (!Storage.openFileForRead("SLP", path, file)) return false;
    Bitmap bmp(file);
    bool drawn = false;
    if (bmp.parseHeaders() == BmpReaderError::Ok) {
      const int maxSide = std::min(renderer.getScreenWidth(), renderer.getScreenHeight()) * 2 / 3;
      const int drawW = overrideW > 0 ? overrideW : std::min(bmp.getWidth(), maxSide);
      const int drawH = overrideH > 0 ? overrideH : std::min(bmp.getHeight(), maxSide);
      const int left = sideways ? kGlyphLeft : 0;
      const int x = overrideW > 0 ? overrideX : left + (renderer.getScreenWidth() - left - (sideways ? 8 : 0) - drawW) / 2;
      const int y = overrideH > 0 ? overrideY : (renderer.getScreenHeight() - drawH) / 2 - (sideways ? 0 : 42);
      drawn = renderer.drawBitmap(bmp, x, y, drawW, drawH);
      if (drawn) {
        glyphX = x;
        glyphY = y;
        glyphW = drawW;
        glyphH = drawH;
      }
    }
    file.close();
    return drawn;
  };

  bool drewCustom = false;
  if (!bookPath.empty()) {
    for (const auto& path : glyphCandidates(bookPath, bookTitle, bookAuthor)) {
      if ((drewCustom = drawGlyphFile(path))) {
        customPath = path;
        break;
      }
    }
  }

  if (!drewCustom) {
    const uint8_t* glyph = selectBookGlyph(bookPath, bookTitle, bookAuthor);
    const int xOff = sideways ? (kGlyphLeft - 8) / 2 : 0;
    const int yOff = sideways ? 0 : -42;
    drawCenteredGlyph(renderer, glyph, BookGlyphAssets::kGlyphSize, yOff, xOff);
    glyphX = (renderer.getScreenWidth() - BookGlyphAssets::kGlyphSize) / 2 + xOff;
    glyphY = (renderer.getScreenHeight() - BookGlyphAssets::kGlyphSize) / 2 + yOff;
    glyphW = BookGlyphAssets::kGlyphSize;
    glyphH = BookGlyphAssets::kGlyphSize;
  }

  // Minimal spanning circle and ink centroid of the rendered glyph, computed before
  // text stamps are drawn so only glyph pixels are inside the inner frame.
  struct Pt {
    float x, y;
  };
  struct Circle {
    float cx, cy, r;
  };
  auto distSq = [](Pt a, Pt b) { return (a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y); };
  auto inCircle = [](Circle c, Pt p) {
    const float dx = p.x - c.cx, dy = p.y - c.cy;
    return dx * dx + dy * dy <= (c.r + 1e-3f) * (c.r + 1e-3f);
  };
  auto circle2 = [](Pt a, Pt b) -> Circle {
    const float cx = 0.5f * (a.x + b.x), cy = 0.5f * (a.y + b.y);
    return {cx, cy, 0.5f * std::hypot(a.x - b.x, a.y - b.y)};
  };
  auto circle3 = [](Pt a, Pt b, Pt c) -> Circle {
    const float d = 2.0f * (a.x * (b.y - c.y) + b.x * (c.y - a.y) + c.x * (a.y - b.y));
    if (std::fabs(d) < 1e-5f) return {0, 0, -1};
    const float a2 = a.x * a.x + a.y * a.y, b2 = b.x * b.x + b.y * b.y, c2 = c.x * c.x + c.y * c.y;
    const float ux = (a2 * (b.y - c.y) + b2 * (c.y - a.y) + c2 * (a.y - b.y)) / d;
    const float uy = (a2 * (c.x - b.x) + b2 * (a.x - c.x) + c2 * (b.x - a.x)) / d;
    return {ux, uy, std::hypot(a.x - ux, a.y - uy)};
  };

  std::vector<Pt> pts;
  double sumX = 0.0, sumY = 0.0;
  size_t inkCount = 0;
  const int scanX0 = std::max(kEdgeBorderPx, glyphX);
  const int scanY0 = std::max(kEdgeBorderPx, glyphY);
  const int scanX1 = std::min(renderer.getScreenWidth() - kEdgeBorderPx, glyphX + glyphW);
  const int scanY1 = std::min(renderer.getScreenHeight() - kEdgeBorderPx, glyphY + glyphH);
  pts.reserve(static_cast<size_t>(std::max(0, scanY1 - scanY0)) * 2);
  for (int y = scanY0; y < scanY1; ++y) {
    int xmin = scanX1, xmax = -1;
    for (int x = scanX0; x < scanX1; ++x) {
      if (renderer.isPixelBlack(x, y)) {
        if (x < xmin) xmin = x;
        if (x > xmax) xmax = x;
        sumX += x;
        sumY += y;
        ++inkCount;
      }
    }
    if (xmax >= xmin) {
      pts.push_back({static_cast<float>(xmin), static_cast<float>(y)});
      if (xmax != xmin) pts.push_back({static_cast<float>(xmax), static_cast<float>(y)});
    }
  }

  bool hasMedallion = false;
  Circle mec{0, 0, 0};
  if (!pts.empty()) {
    uint32_t rng = 0x9E3779B9u;
    for (size_t i = pts.size(); i > 1; --i) {
      rng = rng * 1664525u + 1013904223u;
      std::swap(pts[i - 1], pts[rng % i]);
    }
    mec = {pts[0].x, pts[0].y, 0.0f};
    for (size_t i = 1; i < pts.size(); ++i) {
      if (inCircle(mec, pts[i])) continue;
      mec = {pts[i].x, pts[i].y, 0.0f};
      for (size_t j = 0; j < i; ++j) {
        if (inCircle(mec, pts[j])) continue;
        mec = circle2(pts[i], pts[j]);
        for (size_t k = 0; k < j; ++k) {
          if (inCircle(mec, pts[k])) continue;
          const Circle c3 = circle3(pts[i], pts[j], pts[k]);
          if (c3.r >= 0.0f) {
            mec = c3;
          } else {
            // Collinear points: largest pairwise circle covers all three.
            Circle best = circle2(pts[i], pts[j]);
            const Circle b2 = circle2(pts[i], pts[k]);
            const Circle b3 = circle2(pts[j], pts[k]);
            if (b2.r > best.r) best = b2;
            if (b3.r > best.r) best = b3;
            if (distSq({best.cx, best.cy}, pts[i]) >= 0) mec = best;
          }
        }
      }
    }
    constexpr float kCentroidBlend = 0.55f;
    const float comX = inkCount > 0 ? static_cast<float>(sumX / inkCount) : mec.cx;
    const float comY = inkCount > 0 ? static_cast<float>(sumY / inkCount) : mec.cy;
    const float anchorX = mec.cx * (1.0f - kCentroidBlend) + comX * kCentroidBlend;
    const float anchorY = mec.cy * (1.0f - kCentroidBlend) + comY * kCentroidBlend;
    const float targetCx = sideways ? kGlyphLeft + (renderer.getScreenWidth() - kGlyphLeft - 8) * 0.5f
                                    : renderer.getScreenWidth() * 0.5f;
    const float targetCy = sideways ? renderer.getScreenHeight() * 0.5f : renderer.getScreenHeight() * 0.5f - 42.0f;
    const int shiftX = static_cast<int>(std::lround(targetCx - anchorX));
    const int shiftY = static_cast<int>(std::lround(targetCy - anchorY));
    if (shiftX != 0 || shiftY != 0) {
      renderer.fillRect(kEdgeBorderPx, kEdgeBorderPx, renderer.getScreenWidth() - 2 * kEdgeBorderPx,
                        renderer.getScreenHeight() - 2 * kEdgeBorderPx, false);
      if (drewCustom) {
        drawGlyphFile(customPath, glyphW, glyphH, glyphX + shiftX, glyphY + shiftY);
      } else {
        const uint8_t* glyph = selectBookGlyph(bookPath, bookTitle, bookAuthor);
        const int xOff = (sideways ? (kGlyphLeft - 8) / 2 : 0) + shiftX;
        const int yOff = (sideways ? 0 : -42) + shiftY;
        drawCenteredGlyph(renderer, glyph, BookGlyphAssets::kGlyphSize, yOff, xOff);
      }
      mec.cx += static_cast<float>(shiftX);
      mec.cy += static_cast<float>(shiftY);
      renderer.drawRect(0, 0, renderer.getScreenWidth(), renderer.getScreenHeight(), kEdgeBorderPx, true);
    }

    constexpr float kCircleMinR = 130.0f;
    constexpr float kCircleMargin = 1.15f;
    constexpr float kEdgeGap = 5.0f;
    const float shortSide = static_cast<float>(std::min(renderer.getScreenWidth(), renderer.getScreenHeight()));
    const float longSide = static_cast<float>(std::max(renderer.getScreenWidth(), renderer.getScreenHeight()));
    const float dx = mec.cx - targetCx;
    const float dy = mec.cy - targetCy;
    const float pCx = shortSide * 0.5f + dx;
    const float pCy = longSide * 0.5f - 42.0f + dy;
    const float maxRPortrait = std::min({pCx - kEdgeBorderPx, shortSide - kEdgeBorderPx - pCx, pCy - kEdgeBorderPx,
                                         longSide - kEdgeBorderPx - pCy}) -
                               kEdgeGap;
    const float sCx = kGlyphLeft + (longSide - kGlyphLeft - 8) * 0.5f + dx;
    const float sCy = shortSide * 0.5f + dy;
    const float maxRSideways =
        std::min({sCx - kGlyphLeft, longSide - kEdgeBorderPx - sCx, sCy - kEdgeBorderPx, shortSide - kEdgeBorderPx - sCy}) -
        kEdgeGap;
    const float maxR = std::max(0.0f, std::min(maxRPortrait, maxRSideways));
    const float wantR = std::max(kCircleMinR, mec.r * kCircleMargin);
    if (wantR <= maxR && wantR > 0.0f) {
      mec.r = wantR;
      hasMedallion = true;
    }
  }

  const int progress = bookPath.empty() ? -1 : loadBookProgress(bookPath);
  const int column = sideways ? kColumnW : 0;
  const int pctWidth = drawLockProgressStamp(renderer, progress, kEdgeBorderPx, sideways);
  const int authorTopY = drawLockAuthorStamp(renderer, bookAuthor, kEdgeBorderPx, sideways ? 0 : pctWidth, column);
  drawLockTitleStamp(renderer, bookTitle, kEdgeBorderPx, authorTopY, column);

  // Fill the framed interior according to reading progress (left-to-right in
  // landscape, bottom-to-top in portrait), keeping the minimal spanning circle
  // (when r_mec <= 165 px) white and un-rimmed.
  if (progress > 0) {
    const int innerW = renderer.getScreenWidth() - 2 * kEdgeBorderPx;
    const int innerH = renderer.getScreenHeight() - 2 * kEdgeBorderPx;
    if (sideways) {
      const int fillW = std::clamp((innerW * progress + 50) / 100, 1, innerW);
      const int fillLeft = kEdgeBorderPx;
      const int fillRight = kEdgeBorderPx + fillW;
      if (!hasMedallion) {
        renderer.invertRect(fillLeft, kEdgeBorderPx, fillW, innerH);
      } else {
        const int circleTop = std::max(kEdgeBorderPx, static_cast<int>(std::floor(mec.cy - mec.r)));
        const int circleBottom = std::min(kEdgeBorderPx + innerH, static_cast<int>(std::ceil(mec.cy + mec.r)) + 1);
        if (kEdgeBorderPx < circleTop) {
          renderer.invertRect(fillLeft, kEdgeBorderPx, fillW, circleTop - kEdgeBorderPx);
        }
        for (int y = circleTop; y < circleBottom; ++y) {
          const float dy = static_cast<float>(y) - mec.cy;
          const float rem = mec.r * mec.r - dy * dy;
          if (rem < 0.0f) {
            renderer.invertRect(fillLeft, y, fillW, 1);
            continue;
          }
          const float dx = std::sqrt(rem);
          const int skipLeft = static_cast<int>(std::ceil(mec.cx - dx));
          const int skipRight = static_cast<int>(std::floor(mec.cx + dx));
          const int leftEnd = std::min(fillRight, skipLeft);
          if (leftEnd > fillLeft) {
            renderer.invertRect(fillLeft, y, leftEnd - fillLeft, 1);
          }
          const int rightStart = std::max(fillLeft, skipRight + 1);
          if (fillRight > rightStart) {
            renderer.invertRect(rightStart, y, fillRight - rightStart, 1);
          }
        }
        if (circleBottom < kEdgeBorderPx + innerH) {
          renderer.invertRect(fillLeft, circleBottom, fillW, (kEdgeBorderPx + innerH) - circleBottom);
        }
      }
    } else {
      const int fillH = std::clamp((innerH * progress + 50) / 100, 1, innerH);
      const int fillTop = kEdgeBorderPx + innerH - fillH;
      const int fillBottom = kEdgeBorderPx + innerH;
      if (!hasMedallion) {
        renderer.invertRect(kEdgeBorderPx, fillTop, innerW, fillH);
      } else {
        const int circleTop = std::max(fillTop, static_cast<int>(std::floor(mec.cy - mec.r)));
        const int circleBottom = std::min(fillBottom, static_cast<int>(std::ceil(mec.cy + mec.r)) + 1);
        if (fillTop < circleTop) {
          renderer.invertRect(kEdgeBorderPx, fillTop, innerW, circleTop - fillTop);
        }
        for (int y = circleTop; y < circleBottom; ++y) {
          const float dy = static_cast<float>(y) - mec.cy;
          const float rem = mec.r * mec.r - dy * dy;
          if (rem < 0.0f) {
            renderer.invertRect(kEdgeBorderPx, y, innerW, 1);
            continue;
          }
          const float dx = std::sqrt(rem);
          const int skipLeft = static_cast<int>(std::ceil(mec.cx - dx));
          const int skipRight = static_cast<int>(std::floor(mec.cx + dx));
          const int leftEnd = std::min(kEdgeBorderPx + innerW, skipLeft);
          if (leftEnd > kEdgeBorderPx) {
            renderer.invertRect(kEdgeBorderPx, y, leftEnd - kEdgeBorderPx, 1);
          }
          const int rightStart = std::max(kEdgeBorderPx, skipRight + 1);
          const int rightEnd = kEdgeBorderPx + innerW;
          if (rightEnd > rightStart) {
            renderer.invertRect(rightStart, y, rightEnd - rightStart, 1);
          }
        }
        if (circleBottom < fillBottom) {
          renderer.invertRect(kEdgeBorderPx, circleBottom, innerW, fillBottom - circleBottom);
        }
      }
    }
  }

  renderer.displayBuffer(kSleepClean);
  if (sideways) renderer.setOrientation(GfxRenderer::Orientation::Portrait);
}

void SleepActivity::renderBitmapSleepScreen(const Bitmap& bitmap, const bool preserveBackground) const {
  [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto placement = calculateBitmapPlacement(bitmap.getWidth(), bitmap.getHeight(), renderer);
  const int x = placement.x;
  const int y = placement.y;
  const float cropX = placement.cropX;
  const float cropY = placement.cropY;

  LOG_DBG("SLP", "bitmap %d x %d, screen %d x %d", bitmap.getWidth(), bitmap.getHeight(), pageWidth, pageHeight);
  LOG_DBG("SLP", "drawing to %d x %d", x, y);
  if (!preserveBackground) {
    // Keep the popup visible through cover generation, then clean to white to prevent ghosting.
    if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
      renderBlankSleepScreen();
    }
    renderer.clearScreen();
  }

  const bool hasGreyscale = (bitmap.hasGreyscale() || (preserveBackground && overlayGrayCover)) &&
                            (preserveBackground || SETTINGS.sleepScreenCoverFilter ==
                                                       CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER);

#if CROSSPOINT_GRAY_UI
  // A plain, unfiltered cover that has real gray data goes up in the panel's
  // 16 levels. Otherwise it is drawn in the four tones below.
  if (!preserveBackground && overlayCover != &bitmap &&
      SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER) {
    if (renderer.displayGray16Bitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY)) {
      drewGray16Image = true;
      return;
    }
    if (bitmap.rewindToData() != BmpReaderError::Ok) {
      renderer.displayBuffer(kSleepClean);
      return;
    }
  }
#endif

  if (!renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY, preserveBackground)) {
    renderer.displayBuffer(kSleepClean);
    return;
  }

  if (!preserveBackground &&
      SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE) {
    renderer.invertScreen();
  }

  // Cover + Transparent: the B/W cover is the overlay's background; the overlay renderers redraw its gray planes.
  if (overlayCover == &bitmap) {
    if (hasGreyscale && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported()) {
      overlayGrayCover = &bitmap;
    }
    renderTransparentCustomSleepScreen();
    overlayGrayCover = nullptr;
    return;
  }

  const bool absolute = hasGreyscale && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const BwFrameKeeper bwFrame(renderer, hasGreyscale && !absolute);
  if (!bwFrame.ready()) {
    renderer.displayBuffer(kSleepClean);
    return;
  }
  if (absolute) {
    // Full-screen modes already cleaned to white above; Cover + Transparent
    // skips that clean, so its plain-cover fallback cleans here.
    if (preserveBackground || SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
      cleanBeforeAbsoluteGray(renderer);
    }
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer))) return;
  } else if (hasGreyscale) {
    // OEM grayscale pipeline base. Must stay HALF: the gray nudge LUT is
    // calibrated against the pixel state the single-pass HALF waveform leaves
    // behind. A FULL (GC) base parks pixels in a different charge state and
    // the differential nudge then lands unevenly (blotchy noise in gray areas).
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  } else {
    renderer.displayBuffer(kSleepClean);
  }

  if (hasGreyscale) {
    bool ready = true;
    for (const auto plane : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
      if (bitmap.rewindToData() != BmpReaderError::Ok) {
        ready = false;
        break;
      }
      if (preserveBackground) {
        if (!beginOverlayGrayPlane(renderer, overlayGrayCover, plane, absolute)) {
          ready = false;
          break;
        }
      } else {
        renderer.clearScreen(absolute ? 0xFF : 0x00);
        renderer.setRenderMode(plane);
      }
      if (!renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY, preserveBackground)) {
        ready = false;
        break;
      }
      if (plane == GfxRenderer::GRAYSCALE_LSB)
        renderer.copyGrayscaleLsbBuffers();
      else
        renderer.copyGrayscaleMsbBuffers();
    }
    if (ready)
      renderer.displayGrayBuffer();
    else
      LOG_ERR("SLP", "Incomplete grayscale image; keeping the current display");
    renderer.setRenderMode(GfxRenderer::BW);
  }
}

bool SleepActivity::renderSleepOverlayFile(HalFile& file, const char* pathForLog) const {
  const auto alphaResult = tryRenderTransparentOverlayBmp(file, renderer, pathForLog, overlayGrayCover);
  if (alphaResult == AlphaOverlayResult::Rendered) return true;
  if (alphaResult == AlphaOverlayResult::Error) return false;

  Bitmap bitmap(file);
  const auto parseResult = bitmap.parseHeaders();
  if (parseResult != BmpReaderError::Ok) {
    LOG_ERR("SLP", "Invalid sleep overlay BMP %s: %s", pathForLog, Bitmap::errorToString(parseResult));
    return false;
  }

  LOG_DBG("SLP", "Rendering regular BMP sleep overlay: %s (%dx%d)", pathForLog, bitmap.getWidth(), bitmap.getHeight());
  // drawBitmap leaves white pixels untouched; skipping the initial clear makes
  // them transparent while retaining the existing grayscale pipeline.
  renderBitmapSleepScreen(bitmap, true);
  return true;
}

bool SleepActivity::renderTransparentOverlayPng(const std::string& path) const {
  [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
  ImageDimensions dimensions;
  if (!PngToFramebufferConverter::getDimensionsStatic(path, dimensions)) return false;

  const auto placement = calculateBitmapPlacement(dimensions.width, dimensions.height, renderer);
  RenderConfig config;
  config.x = placement.x;
  config.y = placement.y;
  config.maxWidth = renderer.getScreenWidth();
  config.maxHeight = renderer.getScreenHeight();
  config.useDithering = false;
  config.sourceCropX = placement.cropX;
  config.sourceCropY = placement.cropY;
  config.useExactDimensions = placement.cropX > 0.0f || placement.cropY > 0.0f;
  config.preserveAlpha = true;

  PngToFramebufferConverter converter;
  LOG_DBG("SLP", "Rendering transparent PNG overlay: %s (%dx%d)", path.c_str(), dimensions.width, dimensions.height);

  if (!converter.decodeToFramebuffer(path, renderer, config)) return false;
  const bool absolute = renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const BwFrameKeeper bwFrame(renderer, !absolute);
  if (!bwFrame.ready()) {
    renderer.displayBuffer(kSleepClean);
    return true;
  }
  if (absolute) {
    // The cover replaces the previous screen, so clean it like the BMP paths do.
    if (overlayCover) cleanBeforeAbsoluteGray(renderer);
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer))) return false;
  } else {
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  }

  // Absolute planes retain B/W background bits; each visible overlay pixel is rewritten in both passes.
  if (!beginOverlayGrayPlane(renderer, overlayGrayCover, GfxRenderer::GRAYSCALE_LSB, absolute) ||
      !converter.decodeToFramebuffer(path, renderer, config)) {
    renderer.setRenderMode(GfxRenderer::BW);
    return true;
  }
  renderer.copyGrayscaleLsbBuffers();

  if (!beginOverlayGrayPlane(renderer, overlayGrayCover, GfxRenderer::GRAYSCALE_MSB, absolute) ||
      !converter.decodeToFramebuffer(path, renderer, config)) {
    renderer.setRenderMode(GfxRenderer::BW);
    return true;
  }
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  return true;
}

bool SleepActivity::renderSleepOverlayPath(const std::string& path) const {
  if (FsHelpers::hasPngExtension(path)) {
    return Storage.exists(path.c_str()) && renderTransparentOverlayPng(path);
  }

  HalFile file;
  return Storage.openFileForRead("SLP", path, file) && renderSleepOverlayFile(file, path.c_str());
}

void SleepActivity::renderTransparentCustomSleepScreen() const {
  if (renderSleepOverlayPath(TRANSPARENT_SLEEP_ROOT_BMP)) return;
  if (renderSleepOverlayPath(TRANSPARENT_SLEEP_ROOT_PNG)) return;

  std::string selectedPath;
  selectRandomSleepFile(TRANSPARENT_SLEEP_DIR, TRANSPARENT_SLEEP_LEGACY_DIR, SleepRecentKind::Overlay, selectedPath);

  if (!selectedPath.empty() && renderSleepOverlayPath(selectedPath)) return;

  LOG_ERR("SLP", "No valid transparent sleep overlay found");
  if (overlayCover) {
    // Show the plain cover.
    const Bitmap& cover = *overlayCover;
    overlayCover = nullptr;
    if (cover.rewindToData() == BmpReaderError::Ok) return renderBitmapSleepScreen(cover);
  }
  renderDefaultSleepScreen();
}

void SleepActivity::renderCoverSleepScreen() const {
  void (SleepActivity::*renderNoCoverSleepScreen)() const;
  bool withOverlay = false;
  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      renderNoCoverSleepScreen = &SleepActivity::renderCustomSleepScreen;
      break;
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT):
      renderNoCoverSleepScreen = &SleepActivity::renderTransparentCustomSleepScreen;
      withOverlay = true;
      break;
    default:
      renderNoCoverSleepScreen = &SleepActivity::renderDefaultSleepScreen;
      break;
  }

  if (APP_STATE.openEpubPath.empty()) {
    return (this->*renderNoCoverSleepScreen)();
  }

  const bool originalThresholds = useOriginalCoverThresholds(renderer);
  std::string coverBmpPath;
  bool cropped = SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;

  // Check if the current book is XTC, TXT, or EPUB
  if (FsHelpers::hasXtcExtension(APP_STATE.openEpubPath)) {
    // Handle XTC file
    Xtc lastXtc(APP_STATE.openEpubPath, "/.crosspoint");
    if (!lastXtc.load()) {
      LOG_ERR("SLP", "Failed to load last XTC");
      return (this->*renderNoCoverSleepScreen)();
    }

    if (!lastXtc.generateCoverBmp()) {
      LOG_ERR("SLP", "Failed to generate XTC cover bmp");
      return (this->*renderNoCoverSleepScreen)();
    }

    coverBmpPath = lastXtc.getCoverBmpPath();
  } else if (FsHelpers::hasReflowableBookExtension(APP_STATE.openEpubPath)) {
    // Handle EPUB, TXT, or Markdown file
    Epub lastEpub(APP_STATE.openEpubPath, "/.crosspoint");
    // Skip loading css since we only need metadata here
    if (!lastEpub.load(true, true)) {
      LOG_ERR("SLP", "Failed to load last book");
      return (this->*renderNoCoverSleepScreen)();
    }

    coverBmpPath = lastEpub.getCoverBmpPath(cropped, originalThresholds);
    if (!lastEpub.generateCoverBmp(cropped, originalThresholds) && !Storage.exists(coverBmpPath.c_str())) {
      LOG_ERR("SLP", "Failed to generate cover bmp");
      return (this->*renderNoCoverSleepScreen)();
    }
  } else {
    return (this->*renderNoCoverSleepScreen)();
  }

  HalFile file;
  if (Storage.openFileForRead("SLP", coverBmpPath, file)) {
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Rendering sleep cover: %s", coverBmpPath.c_str());
      if (withOverlay) overlayCover = &bitmap;
      renderBitmapSleepScreen(bitmap);
      overlayCover = nullptr;
      return;
    }
  }

  return (this->*renderNoCoverSleepScreen)();
}

void SleepActivity::renderLastScreenSleepScreen() const {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  // Clear the rounded bottom corner too: how far its arc cuts in at the icon's bottom row.
  const int radius = BoardConfig::ACTIVE.bottomCornerRadius != 0 ? BoardConfig::ACTIVE.bottomCornerRadius
                                                                 : BoardConfig::ACTIVE.cornerRadius;
  const int d = std::max(0, radius - bottom);
  const int intrusion =
      radius > 0 ? static_cast<int>(std::ceil(radius - std::sqrt(static_cast<float>(radius * radius - d * d)))) : 0;
  renderer.drawImage(MoonIcon, std::max(left, intrusion), renderer.getScreenHeight() - bottom - MOONICON_HEIGHT,
                     MOONICON_WIDTH, MOONICON_HEIGHT);
  // Only the moon differs from the displayed frame, so a differential FAST
  // update adds it without the flashing clean pass (which sweeps the panel
  // through the inverse — a full white flash on a night-mode page).
  if (gpio.deviceIsX3()) {
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
  } else {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

void SleepActivity::renderBlankSleepScreen() const {
  renderer.clearScreen();
  renderer.displayBuffer(kSleepClean);
}
