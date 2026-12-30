#pragma once

#include <GfxRenderer.h>

#include <string>

#include "components/themes/BaseTheme.h"

// The book card of the Home and Library screens. The caller draws the cover image into r first, if it has one.
namespace book_card {
// The share of an article's card that its picture takes.
inline int pictureHeight(const int cardHeight) { return cardHeight / 2; }
// An article's cover, made of its illustration over its title. False if it has no picture ready, leaving the
// card to finish() as any book without a cover.
bool article(GfxRenderer& renderer, const Rect& r, const std::string& path, const std::string& title,
             const std::string& author);
// Title card when there is no cover, then the frame and the reading progress (none when negative).
void finish(const GfxRenderer& renderer, const Rect& r, bool hasCover, const std::string& title,
            const std::string& author, int progress);
}  // namespace book_card
