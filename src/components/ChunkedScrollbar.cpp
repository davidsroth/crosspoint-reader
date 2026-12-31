#include "ChunkedScrollbar.h"

#include <algorithm>

namespace chunked_scrollbar {
namespace {
constexpr int kGap = 3, kTouchReach = 14, kMinChunk = 6;
}

void draw(const GfxRenderer& renderer, const Rect& track, const int page, const int pages) {
  if (pages < 2) return;
  const bool flat = track.width > track.height;
  const int length = flat ? track.width : track.height;
  // The part of the track from `at` for `size` along its length.
  const auto piece = [&](const int at, const int size) {
    return flat ? Rect{track.x + at, track.y, size, track.height} : Rect{track.x, track.y + at, track.width, size};
  };
  const auto fill = [&](const Rect& r) { renderer.fillRect(r.x, r.y, r.width, r.height, true); };
  const auto outline = [&](const Rect& r) { renderer.drawRect(r.x, r.y, r.width, r.height, true); };
  if (length / pages >= kMinChunk + kGap) {
    for (int i = 0; i < pages; ++i) {
      const int from = i * (length + kGap) / pages;
      const Rect r = piece(from, (i + 1) * (length + kGap) / pages - kGap - from);
      i == page ? fill(r) : outline(r);
    }
    return;
  }
  // Too many pages to tell chunks apart: one chunk in an outline, still stepping by page.
  const int chunk = std::max(kMinChunk * 2, length / pages);
  outline(track);
  fill(piece(page * (length - chunk) / (pages - 1), chunk));
}

int pageAt(const Rect& track, const int x, const int y, const int pages) {
  const bool flat = track.width > track.height;
  const int along = flat ? x - track.x : y - track.y;
  const int across = flat ? y - track.y : x - track.x;
  const int length = flat ? track.width : track.height;
  const int thickness = flat ? track.height : track.width;
  if (pages < 2 || across < -kTouchReach || across >= thickness + kTouchReach || along < 0 || along >= length)
    return -1;
  return std::min(pages - 1, along * pages / length);
}
}  // namespace chunked_scrollbar
