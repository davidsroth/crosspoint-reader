"""Verify GfxRenderer::invertRect() across all four orientations and progress fill bounds."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
gfx_cpp = (ROOT / "lib/GfxRenderer/GfxRenderer.cpp").read_text()
rot_h = (ROOT / "lib/GfxRenderer/RotateCoordinates.h").read_text()

start = "void GfxRenderer::invertRect(int x, int y, int width, int height) const {"
invert_body = start + gfx_cpp.split(start, 1)[1].split("\nHalDisplay::RefreshMode GfxRenderer::", 1)[0]
rot_fn = "static inline void rotateCoordinates" + rot_h.split("static inline void rotateCoordinates", 1)[1]

HARNESS = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

struct GfxRenderer {
  enum Orientation {
    Portrait,
    LandscapeClockwise,
    PortraitInverted,
    LandscapeCounterClockwise,
  };

  uint16_t panelWidth = 800;
  uint16_t panelHeight = 480;
  uint16_t panelWidthBytes = 100;
  uint32_t frameBufferSize = 48000;
  Orientation orientation = Portrait;
  mutable std::vector<uint8_t> fb;
  mutable int clipLeft_ = 0;
  mutable int clipTop_ = 0;
  mutable int clipRight_ = 32767;
  mutable int clipBottom_ = 32767;
  static constexpr bool uiScaleActive_ = false;
  static constexpr int _stripActive = 0;
  static void spRect(int&, int&, int&, int&) {}
  struct PhysicalScope { explicit PhysicalScope(const GfxRenderer&) {} };

  GfxRenderer() : fb(frameBufferSize, 0xFF) {}
  int getScreenWidth() const { return (orientation == Portrait || orientation == PortraitInverted) ? panelHeight : panelWidth; }
  int getScreenHeight() const { return (orientation == Portrait || orientation == PortraitInverted) ? panelWidth : panelHeight; }
  uint8_t* getWriteTarget() const { return fb.data(); }
  int getWriteOriginY() const { return 0; }
  int getWriteRows() const { return panelHeight; }
  void invertRect(int x, int y, int width, int height) const;
};

@ROT@
@INVERT@

static void refInvert(GfxRenderer& g, int x, int y, int w, int h) {
  for (int ly = y; ly < y + h; ++ly) {
    for (int lx = x; lx < x + w; ++lx) {
      if (lx < 0 || ly < 0 || lx >= g.getScreenWidth() || ly >= g.getScreenHeight()) continue;
      int px = 0, py = 0;
      rotateCoordinates(g.orientation, lx, ly, &px, &py, g.panelWidth, g.panelHeight);
      const size_t idx = static_cast<size_t>(py) * g.panelWidthBytes + static_cast<size_t>(px >> 3);
      g.fb[idx] ^= static_cast<uint8_t>(0x80u >> (px & 7));
    }
  }
}

int main() {
  for (auto o : {GfxRenderer::Portrait, GfxRenderer::LandscapeClockwise,
                 GfxRenderer::PortraitInverted, GfxRenderer::LandscapeCounterClockwise}) {
    GfxRenderer a, b;
    a.orientation = b.orientation = o;
    // Seed a non-uniform pattern so inverting preserves existing artwork inverted.
    for (size_t i = 0; i < a.fb.size(); ++i) a.fb[i] = b.fb[i] = static_cast<uint8_t>((i * 73 + 17) & 0xFF);

    // Narrow (< 8px) rect hitting a single byte + wide progress fill rect inside 28px border.
    a.invertRect(31, 45, 3, 19);
    refInvert(b, 31, 45, 3, 19);
    assert(a.fb == b.fb);

    const int innerW = a.getScreenWidth() - 56;
    const int innerH = a.getScreenHeight() - 56;
    const int fillH = std::clamp((innerH * 42 + 50) / 100, 1, innerH);
    a.invertRect(28, 28 + innerH - fillH, innerW, fillH);
    refInvert(b, 28, 28 + innerH - fillH, innerW, fillH);
    assert(a.fb == b.fb);

    // Out-of-bounds clipping should match.
    a.invertRect(-10, -5, 40, 20);
    refInvert(b, -10, -5, 40, 20);
    assert(a.fb == b.fb);
  }
  return 0;
}
"""

harness = HARNESS.replace("@ROT@", rot_fn).replace("@INVERT@", invert_body)
with tempfile.TemporaryDirectory() as tmpdir:
    tmp = Path(tmpdir)
    cpp, exe = tmp / "t.cpp", tmp / "t"
    cpp.write_text(harness)
    subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("GfxRenderer::invertRect matches reference across all 4 orientations")
