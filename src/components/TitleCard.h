#pragma once

#include <GfxRenderer.h>

#include <string>

#include "components/themes/BaseTheme.h"

// Type set on a book's card when it has no cover: the title at one size, a short rule, and the author on
// one line. Draws inside r, over whatever frame the caller drew.
namespace title_card {
void draw(const GfxRenderer& renderer, const Rect& r, const std::string& title, const std::string& author);
}
