#include "Lyra3CoversTheme.h"

#include <GfxRenderer.h>
#include <HalStorage.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "components/BookCard.h"
#include "components/UITheme.h"
#include "util/BookProgress.h"

// Internal constants
namespace {
constexpr int hPaddingInSelection = 8;
}  // namespace

int Lyra3CoversTheme::homeCoverThumbHeight(const GfxRenderer& renderer) const {
  const int tileWidth = (renderer.getScreenWidth() - 2 * Lyra3CoversMetrics::values.contentSidePadding) / 3;
  // Thumbs cover a (0.6*h, h) target box; in landscape the tile is wider than
  // 0.6 aspect, so request a taller thumb and let the draw crop vertically.
  return std::max(Lyra3CoversMetrics::values.homeCoverHeight, (tileWidth - 2 * hPaddingInSelection) * 5 / 3 + 2);
}

void Lyra3CoversTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                           const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                           bool& bufferRestored, std::function<bool()> storeCoverBuffer, int) const {
  const int tileWidth = (rect.width - 2 * Lyra3CoversMetrics::values.contentSidePadding) / 3;
  const int tileY = rect.y;
  const bool hasContinueReading = !recentBooks.empty();

  // Draw book card regardless, fill with message based on `hasContinueReading`
  // Draw cover image as background if available (inside the box)
  // Only load from SD on first render, then use stored buffer
  if (hasContinueReading) {
    if (!coverRendered) {
      for (int i = 0;
           i < std::min(static_cast<int>(recentBooks.size()), Lyra3CoversMetrics::values.homeRecentBooksCount); i++) {
        const int tileX = rect.x + Lyra3CoversMetrics::values.contentSidePadding + tileWidth * i;
        const Rect card{tileX + hPaddingInSelection, tileY + hPaddingInSelection, tileWidth - 2 * hPaddingInSelection,
                        Lyra3CoversMetrics::values.homeCoverHeight};
        bool drawn = false;
        if (!recentBooks[i].coverBmpPath.empty()) {
          const std::string coverBmpPath =
              UITheme::getCoverThumbPath(recentBooks[i].coverBmpPath, homeCoverThumbHeight(renderer));
          HalFile file;
          if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
            Bitmap bitmap(file);
            // Fill the fixed tile 1:1 and crop the overflow.
            if (bitmap.parseHeaders() == BmpReaderError::Ok) drawn = drawCoverThumbFill(renderer, bitmap, card);
          }
        }
        drawn = drawn ||
                book_card::article(renderer, card, recentBooks[i].path, recentBooks[i].title, recentBooks[i].author);
        book_card::finish(renderer, card, drawn, recentBooks[i].title, recentBooks[i].author,
                          loadBookProgress(recentBooks[i].path));
      }

      coverBufferStored = storeCoverBuffer();
      coverRendered = coverBufferStored;  // Only consider it rendered if we successfully stored the buffer
    }

    for (int i = 0; i < std::min(static_cast<int>(recentBooks.size()), Lyra3CoversMetrics::values.homeRecentBooksCount);
         i++) {
      bool bookSelected = (selectorIndex == i);

      int tileX = rect.x + Lyra3CoversMetrics::values.contentSidePadding + tileWidth * i;

      if (bookSelected) {
        renderer.drawRect(tileX + 2, tileY + 2, tileWidth - 4, Lyra3CoversMetrics::values.homeCoverHeight + 12, 4,
                          true);
      }
    }
  } else {
    drawEmptyRecents(renderer, rect);
  }
}
