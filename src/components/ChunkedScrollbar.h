#pragma once

#include <GfxRenderer.h>

#include "components/themes/BaseTheme.h"

// A scrollbar, lying along the longer side of its track, cut into one chunk per page: the filled chunk is the page on
// show, and tapping another goes straight to it. Lists page rather than scroll, which suits e-ink.
namespace chunked_scrollbar {
constexpr int kWidth = 10;
void draw(const GfxRenderer& renderer, const Rect& track, int page, int pages);
// The page at a tap, or -1 away from the bar. The touch target is wider than the bar.
int pageAt(const Rect& track, int x, int y, int pages);
}  // namespace chunked_scrollbar
