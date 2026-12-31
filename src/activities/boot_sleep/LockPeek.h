#pragma once

class GfxRenderer;

// A single click on the Picco's lock screen shows the time and weather for a few seconds.
namespace lockpeek {

// Keep the lock screen just drawn, to put it back afterwards. A grayscale one cannot be kept.
void keepLockScreen(const GfxRenderer& renderer, bool restorable);

// Shows the time and weather, then restores the lock screen. Returns true on a double click or hold
// meanwhile.
bool show(GfxRenderer& renderer);

}  // namespace lockpeek
