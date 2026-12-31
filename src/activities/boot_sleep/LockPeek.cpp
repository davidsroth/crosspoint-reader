#include "activities/boot_sleep/LockPeek.h"

#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <Logging.h>

#include <cstdio>
#include <ctime>

#include "activities/reader/ReaderUtils.h"
#include "components/BookGlyphAssets.h"
#include "components/HomeClockAssets.h"
#include "util/HomeWeather.h"
#include "util/Sideways.h"

namespace {
constexpr char kFramePath[] = "/.crosspoint/lock_frame.bin";
constexpr unsigned long kShownMs = 5000;

// Waking from here takes what it takes while asleep: a double click or a hold.
constexpr unsigned long kDoubleClickMs = 500;  // press to press
constexpr unsigned long kHoldMs = 250;
constexpr unsigned long kBounceMs = 30;

int powerPin = -1;
volatile bool doubleClicked = false;
volatile unsigned long pressedAt = 0;
volatile unsigned long releasedAt = 0;

void IRAM_ATTR onPowerEdge() {
  const unsigned long now = millis();
  if (digitalRead(powerPin) != LOW) {
    releasedAt = now;
    return;
  }
  if (now - releasedAt < kBounceMs) return;
  if (pressedAt != 0 && now - pressedAt <= kDoubleClickMs) doubleClicked = true;
  pressedAt = now;
}

// The frame, then how it was shown: night polarity (Quick Resume) and the orientation. Auto-rotate
// changes the orientation without saving it, so the settings file may say otherwise.
bool readLockScreen(uint8_t* orientation = nullptr) {
  HalFile file;
  if (!Storage.openFileForRead("PEEK", kFramePath, file)) return false;
  const size_t size = display.getBufferSize();
  uint8_t shown[2] = {};
  if (file.read(display.getFrameBuffer(), size) != static_cast<int>(size) || file.read(shown, 2) != 2) return false;
  display.setInverted(shown[0] != 0);
  if (orientation) *orientation = shown[1];
  return true;
}
// Everything flips the pixels under it, as the progress percentage does when the fill
// reaches it, so the corner reads on white and on black alike.
void flipBitmap(const GfxRenderer& renderer, const uint8_t* bitmap, const int x, const int y, const int width,
                const int height) {
  const int rowBytes = (width + 7) / 8;
  for (int row = 0; row < height; ++row) {
    for (int col = 0; col < width; ++col) {
      if (bitmap[row * rowBytes + col / 8] & (0x80 >> (col & 7))) renderer.invertRect(x + col, y + row, 1, 1);
    }
  }
}

const BookGlyphAssets::StampGlyph* stampDigit(const char ch) {
  for (const auto& glyph : BookGlyphAssets::kStampGlyphs) {
    if (glyph.ch == ch) return &glyph;
  }
  return nullptr;
}

// The percentage's lettering has digits only: ':', '-' and '*' (degrees) are drawn to match.
int stampAdvance(const char ch) {
  if (ch == ':') return 10;
  if (ch == '-' || ch == '*') return 13;
  const auto* glyph = stampDigit(ch);
  return glyph ? glyph->advance + 1 : 0;
}

int stampWidth(const char* text) {
  int width = 0;
  for (; *text; ++text) width += stampAdvance(*text);
  return width;
}

// top is the digits' cap line.
void drawStamp(const GfxRenderer& renderer, const char* text, int x, const int top) {
  constexpr int kCapOffset = 8;  // the digits' yOffset in the stamp font
  for (; *text; ++text) {
    if (*text == ':') {
      renderer.invertRect(x + 1, top + 4, 6, 6);
      renderer.invertRect(x + 1, top + 15, 6, 6);
    } else if (*text == '-') {
      renderer.invertRect(x + 1, top + 9, 10, 5);
    } else if (*text == '*') {
      renderer.invertRect(x + 3, top, 6, 3);
      renderer.invertRect(x + 3, top + 9, 6, 3);
      renderer.invertRect(x + 1, top + 2, 3, 8);
      renderer.invertRect(x + 8, top + 2, 3, 8);
    } else if (const auto* glyph = stampDigit(*text)) {
      flipBitmap(renderer, glyph->bitmap, x + glyph->xOffset, top + glyph->yOffset - kCapOffset, glyph->width,
                 glyph->height);
    }
    x += stampAdvance(*text);
  }
}

// The author line's lettering, which has capitals and digits, for the date.
const BookGlyphAssets::StampGlyph* smallGlyph(const char ch) {
  for (const auto& glyph : BookGlyphAssets::kAuthorGlyphs) {
    if (glyph.ch == ch) return &glyph;
  }
  return nullptr;
}

int smallWidth(const char* text) {
  int width = 0;
  for (; *text; ++text) {
    const auto* glyph = smallGlyph(*text);
    width += glyph ? glyph->advance + 1 : 0;
  }
  return width;
}

// top is the capitals' cap line.
void drawSmall(const GfxRenderer& renderer, const char* text, int x, const int top) {
  const auto* zero = smallGlyph('0');
  const int capOffset = zero ? zero->yOffset : 0;
  for (; *text; ++text) {
    const auto* glyph = smallGlyph(*text);
    if (!glyph) continue;
    if (glyph->bitmap) {
      flipBitmap(renderer, glyph->bitmap, x + glyph->xOffset, top + glyph->yOffset - capOffset, glyph->width,
                 glyph->height);
    }
    x += glyph->advance + 1;
  }
}

// Upright: time, weather and date stacked in the top right corner. Sideways: time and weather
// on one line at the bottom right, level with the author, where the art leaves room.
void drawCorner(const GfxRenderer& renderer) {
  constexpr int kBorder = 28;
  constexpr int kDigitHeight = 23;
  constexpr int kIcon = HomeClockAssets::kWeatherIconSize;
  const int right = renderer.getScreenWidth() - kBorder - 24;
  const bool sideways = renderer.getScreenWidth() > renderer.getScreenHeight();

  struct tm now{};
  if (!halClock.localTime(now)) return;
  HomeWeatherStore store;
  store.loadConfig();
  store.loadCache();
  const HomeWeatherDisplay weather = store.currentForTime(static_cast<int64_t>(std::time(nullptr)));

  char time[8];
  const int hour = store.config().clock12h ? (now.tm_hour + 11) % 12 + 1 : now.tm_hour;
  std::snprintf(time, sizeof(time), "%d:%02d", hour, now.tm_min);
  char temp[8] = "";  // stays empty without a reading recent enough to show
  if (weather.valid) std::snprintf(temp, sizeof(temp), "%d*", weather.temp);
  const int tempX = right - stampWidth(temp);
  const uint8_t* icon = weather.valid ? HomeWeatherStore::conditionIcon(weather.wmoCode, weather.isDay) : nullptr;

  if (sideways) {
    const int top = renderer.getScreenHeight() - kBorder - 22 - kDigitHeight;
    int timeRight = right;
    if (icon) {
      drawStamp(renderer, temp, tempX, top);
      flipBitmap(renderer, icon, tempX - 46, top - 9, kIcon, kIcon);
      timeRight = tempX - 46 - 18;
    }
    drawStamp(renderer, time, timeRight - stampWidth(time), top);
    return;
  }

  constexpr int kTop = kBorder + 24;
  drawStamp(renderer, time, right - stampWidth(time), kTop);
  if (icon) {
    drawStamp(renderer, temp, tempX, kTop + 43);
    flipBitmap(renderer, icon, tempX - 48, kTop + 34, kIcon, kIcon);
  }
  static const char* const kDays[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
  static const char* const kMonths[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                        "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
  char date[16];
  std::snprintf(date, sizeof(date), "%s %s %d", kDays[now.tm_wday % 7], kMonths[now.tm_mon % 12], now.tm_mday);
  drawSmall(renderer, date, right - smallWidth(date), kTop + (icon ? 78 : 36));
}
}  // namespace

namespace lockpeek {

void keepLockScreen(const GfxRenderer& renderer, const bool restorable) {
  if (!restorable) {
    Storage.remove(kFramePath);
    return;
  }
  HalFile file;
  if (!Storage.openFileForWrite("PEEK", kFramePath, file)) return;
  const size_t size = renderer.getBufferSize();
  const uint8_t shown[2] = {static_cast<uint8_t>(display.isInverted() ? 1 : 0), SETTINGS.orientation};
  if (file.write(renderer.getFrameBuffer(), size) != size || file.write(shown, 2) != 2) {
    LOG_ERR("PEEK", "Could not keep the lock screen");
  }
}

bool show(GfxRenderer& renderer) {
  // Without the frame there is nothing to draw on or go back to, so leave the panel alone.
  uint8_t orientation = 0;
  if (!readLockScreen(&orientation)) return false;
  SETTINGS.orientation = orientation;               // as it was when the lock screen was drawn
  display.setGlassFrame(display.getFrameBuffer());  // what is on the panel now

  powerPin = BoardConfig::ACTIVE.input.power;
  doubleClicked = false;
  pressedAt = releasedAt = 0;
  attachInterrupt(digitalPinToInterrupt(powerPin), onPowerEdge, CHANGE);

  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  if (piccoSideways()) ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  drawCorner(renderer);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  LOG_INF("PEEK", "shown %lu ms after start", millis());
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  const unsigned long since = millis();
  unsigned long downSince = 0;
  bool wake = false;
  while (!wake && millis() - since < kShownMs) {
    if (digitalRead(powerPin) != LOW) {
      downSince = 0;
    } else if (downSince == 0) {
      downSince = millis();
    }
    wake = doubleClicked || (downSince != 0 && millis() - downSince >= kHoldMs);
    delay(10);
  }
  // A fast refresh takes the corner away without flashing.
  if (!wake && readLockScreen()) renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  detachInterrupt(digitalPinToInterrupt(powerPin));
  return wake || doubleClicked;
}

}  // namespace lockpeek
