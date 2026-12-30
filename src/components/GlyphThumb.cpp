#include "GlyphThumb.h"

#include <Bitmap.h>
#include <HalStorage.h>
#include <Memory.h>

#include <algorithm>

bool drawGlyphThumb(const GfxRenderer& renderer, const std::string& path, const Rect& r) {
  HalFile file;
  if (!Storage.exists(path.c_str()) || !Storage.openFileForRead("GLY", path, file)) return false;
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
  const int width = bitmap.getWidth(), height = bitmap.getHeight();
  const int side = std::min(r.width, r.height);
  if (side <= 0 || width < side || height < side) return false;

  const size_t packedSize = (width + 3) / 4;
  auto buffer = makeUniqueNoThrow<uint8_t[]>(packedSize + bitmap.getRowBytes());
  auto ink = makeUniqueNoThrow<uint16_t[]>(side);
  if (!buffer || !ink) return false;
  uint8_t* packed = buffer.get();
  uint8_t* raw = buffer.get() + packedSize;

  int rows = 0;
  for (int row = 0; row < height; ++row) {
    if (bitmap.readNextRow(packed, raw) != BmpReaderError::Ok) return false;
    for (int x = 0; x < width; ++x) {
      if (((packed[x / 4] >> (6 - 2 * (x % 4))) & 3) < 2) ++ink[x * side / width];
    }
    ++rows;
    const int out = row * side / height;
    if (row + 1 < height && (row + 1) * side / height == out) continue;
    const int y = r.y + (bitmap.isTopDown() ? out : side - 1 - out);
    const int area = rows * width / side;
    for (int x = 0; x < side; ++x) {
      if (ink[x] * 4 > area) renderer.drawPixel(r.x + x, y, true);
      ink[x] = 0;
    }
    rows = 0;
  }
  return true;
}
