#pragma once

#include <GfxRenderer.h>

#include <string>

#include "components/themes/BaseTheme.h"

// Draws a 1-bit glyph BMP shrunk into a square. Each pixel takes the ink of the area it covers, so fine
// lines survive, which picking every nth pixel would break. False if the file is missing or unreadable.
bool drawGlyphThumb(const GfxRenderer& renderer, const std::string& path, const Rect& r);
