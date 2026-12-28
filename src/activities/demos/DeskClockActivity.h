#pragma once
#include "../Activity.h"

// Landscape "flip clock" for a docked Picco. Uses only stock refresh modes: a minute
// change touches one card (<12.5% of pixels), which the SSD2677 driver already
// refreshes with the stock 10-frame waveform; a clean refresh runs once an hour.
class DeskClockActivity final : public Activity {
 public:
  explicit DeskClockActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("DeskClock", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  // Stay awake only on external power; on battery the normal sleep timeout applies.
  bool preventAutoSleep() override;

 private:
  void drawCard(int x, int digit) const;
  GfxRenderer::Orientation previousOrientation = GfxRenderer::Orientation::Portrait;
  int shownMinute = -1;
  int shownHour = -1;
  bool use12Hour = true;
  unsigned long lastCheckMs = 0;
};
