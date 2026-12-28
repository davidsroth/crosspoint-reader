#include "DeskClockActivity.h"

// The card layout assumes the Picco's 800x480 panel.
#if FREEINK_DEVICE_PICCO

#include <HalClock.h>
#include <HalGPIO.h>

#include <cstdio>
#include <ctime>

#include "DeskClockDigits.h"
#include "MappedInputManager.h"
#include "fontIds.h"
#include "util/HomeWeather.h"

namespace {
constexpr int kCardW = 176;
constexpr int kCardH = 320;
constexpr int kCardY = 56;
constexpr int kCardX[4] = {20, 202, 422, 604};

bool readTime(struct tm& out) {
  if (halClock.localTime(out)) return true;
  const time_t now = time(nullptr);
  return now > 1700000000 && localtime_r(&now, &out) != nullptr;
}
}  // namespace

void DeskClockActivity::onEnter() {
  Activity::onEnter();
  previousOrientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
  shownMinute = shownHour = -1;
  HomeWeatherStore store;
  store.loadConfig();
  use12Hour = store.config().clock12h;
  requestUpdate();
}

void DeskClockActivity::onExit() {
  renderer.setOrientation(previousOrientation);
  Activity::onExit();
}

bool DeskClockActivity::preventAutoSleep() { return gpio.isUsbConnected(); }

void DeskClockActivity::loop() {
  int x = 0, y = 0;
  if (mappedInput.wasScreenTapped(x, y) || mappedInput.wasReleased(MappedInputManager::Button::Back) ||
      mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    finish();
    return;
  }
  if (millis() - lastCheckMs < 1000) return;
  lastCheckMs = millis();
  struct tm now{};
  if (readTime(now) && now.tm_min != shownMinute) requestUpdate();
}

void DeskClockActivity::drawCard(const int x, const int digit) const {
  renderer.fillRoundedRect(x, kCardY, kCardW, kCardH, 18, Color::Black);
  if (digit >= 0) {
    const int ox = x + (kCardW - DeskClockDigits::kWidth) / 2;
    const int oy = kCardY + (kCardH - DeskClockDigits::kHeight) / 2;
    for (int row = 0; row < DeskClockDigits::kHeight; ++row) {
      for (int col = 0; col < DeskClockDigits::kWidth; ++col) {
        if (DeskClockDigits::kBits[digit][row * (DeskClockDigits::kWidth / 8) + col / 8] & (0x80 >> (col % 8))) {
          renderer.drawPixel(ox + col, oy + row, false);
        }
      }
    }
  }
  // The split-flap seam.
  renderer.fillRect(x, kCardY + kCardH / 2 - 2, kCardW, 4, false);
}

void DeskClockActivity::render(RenderLock&&) {
  struct tm now{};
  const bool valid = readTime(now);
  int hour = now.tm_hour;
  if (use12Hour) hour = hour % 12 == 0 ? 12 : hour % 12;

  renderer.clearScreen();
  drawCard(kCardX[0], valid && (hour >= 10 || !use12Hour) ? hour / 10 : -1);
  drawCard(kCardX[1], valid ? hour % 10 : -1);
  drawCard(kCardX[2], valid ? now.tm_min / 10 : -1);
  drawCard(kCardX[3], valid ? now.tm_min % 10 : -1);
  renderer.fillRoundedRect(390, 162, 20, 20, 10, Color::Black);
  renderer.fillRoundedRect(390, 250, 20, 20, 10, Color::Black);

  char line[64] = "Clock not set";
  if (valid) {
    const size_t len = strftime(line, sizeof(line), "%A, %B ", &now);
    snprintf(line + len, sizeof(line) - len, "%d", now.tm_mday);
  }
  renderer.drawCenteredText(UI_12_FONT_ID, 416, line, true, EpdFontFamily::BOLD);

  const bool newHour = valid && shownHour >= 0 && now.tm_hour != shownHour;
  const bool first = shownMinute < 0;
  shownMinute = valid ? now.tm_min : 0;
  shownHour = valid ? now.tm_hour : -1;
  renderer.displayBuffer(first || newHour ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
}
#endif
