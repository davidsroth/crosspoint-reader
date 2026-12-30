#include "ChunkedScrollbar.h"

#include <algorithm>

namespace chunked_scrollbar {
namespace {
constexpr int kGap = 3, kTouchReach = 14, kMinChunk = 6;
}

void draw(const GfxRenderer& renderer, const Rect& track, const int page, const int pages) {
  if (pages < 2) return;
  if (track.height / pages >= kMinChunk + kGap) {
    for (int i = 0; i < pages; ++i) {
      const int top = track.y + i * (track.height + kGap) / pages;
      const int bottom = track.y + (i + 1) * (track.height + kGap) / pages - kGap;
      if (i == page) {
        renderer.fillRect(track.x, top, track.width, bottom - top, true);
      } else {
        renderer.drawRect(track.x, top, track.width, bottom - top, true);
      }
    }
    return;
  }
  // Too many pages to tell chunks apart: one chunk in an outline, still stepping by page.
  const int chunk = std::max(kMinChunk * 2, track.height / pages);
  renderer.drawRect(track.x, track.y, track.width, track.height, true);
  renderer.fillRect(track.x, track.y + page * (track.height - chunk) / (pages - 1), track.width, chunk, true);
}

int pageAt(const Rect& track, const int x, const int y, const int pages) {
  if (pages < 2 || x < track.x - kTouchReach || x >= track.x + track.width + kTouchReach || y < track.y ||
      y >= track.y + track.height)
    return -1;
  return std::min(pages - 1, (y - track.y) * pages / track.height);
}
}  // namespace chunked_scrollbar
