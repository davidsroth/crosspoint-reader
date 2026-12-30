#pragma once

#include <GfxRenderer.h>

#include <cstdint>

#include "components/themes/BaseTheme.h"

// The separate key of picco-hacking/docs/design-system.md.

// The plain shape on a key, so an action can be found without reading.
enum class KeyMark : uint8_t { Dot, Target, Link, Triangle, Square, Ring, Plus, Bar, Diamond };

namespace separate_key {

constexpr int kMargin = 16;
constexpr int kGap = 8;
constexpr int kRadius = 8;
constexpr int kHeight = 96;
constexpr int kLandscapeHeight = 64;
constexpr int kPad = 14;
constexpr int kBorder = 2;
constexpr int kCursorBorder = 6;  // outline, not a black fill, to limit ghosting

void drawOutline(const GfxRenderer& renderer, const Rect& r, bool selected);
// Lowercased, low and left.
void drawLabel(const GfxRenderer& renderer, const Rect& r, const char* label);
// An 18 px shape in the key's upper right.
void drawMark(const GfxRenderer& renderer, const Rect& r, KeyMark mark);

// A microphone centred in the key, for a key whose icon is its whole label.
void drawMicrophone(const GfxRenderer& renderer, const Rect& r);

}  // namespace separate_key
