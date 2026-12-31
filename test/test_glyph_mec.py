"""Verify the minimal spanning circle (Welzl) used in SleepActivity::renderDefaultSleepScreen."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sleep_cpp = (ROOT / "src/activities/boot_sleep/SleepActivity.cpp").read_text()

start = "  struct Pt {\n"
end = "    constexpr float kCentroidBlend = 0.55f;\n"
body = sleep_cpp.split(start, 1)[1].split(end, 1)[0]
# Keep the helpers + Welzl loop, substituting a passed-in vector<Pt> pts.
helpers = body.split("  std::vector<Pt> pts;", 1)[0]
welzl = "  if (!pts.empty()) {" + body.split("  if (!pts.empty()) {", 1)[1]

HARNESS = r"""
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

struct Pt { float x, y; };
struct Circle { float cx, cy, r; };

static Circle runMec(std::vector<Pt> pts) {
  auto distSq = [](Pt a, Pt b) { return (a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y); };
  auto inCircle = [](Circle c, Pt p) {
    const float dx = p.x - c.cx, dy = p.y - c.cy;
    return dx * dx + dy * dy <= (c.r + 1e-3f) * (c.r + 1e-3f);
  };
  auto circle2 = [](Pt a, Pt b) -> Circle {
    const float cx = 0.5f * (a.x + b.x), cy = 0.5f * (a.y + b.y);
    return {cx, cy, 0.5f * std::hypot(a.x - b.x, a.y - b.y)};
  };
  auto circle3 = [](Pt a, Pt b, Pt c) -> Circle {
    const float d = 2.0f * (a.x * (b.y - c.y) + b.x * (c.y - a.y) + c.x * (a.y - b.y));
    if (std::fabs(d) < 1e-5f) return {0, 0, -1};
    const float a2 = a.x * a.x + a.y * a.y, b2 = b.x * b.x + b.y * b.y, c2 = c.x * c.x + c.y * c.y;
    const float ux = (a2 * (b.y - c.y) + b2 * (c.y - a.y) + c2 * (a.y - b.y)) / d;
    const float uy = (a2 * (c.x - b.x) + b2 * (a.x - c.x) + c2 * (b.x - a.x)) / d;
    return {ux, uy, std::hypot(a.x - ux, a.y - uy)};
  };
  Circle mec{0, 0, 0};
@WELZL@
  }
  return mec;
}

static Circle bruteMec(const std::vector<Pt>& pts) {
  auto coversAll = [&](Circle c) {
    for (const auto& p : pts) {
      if (std::hypot(p.x - c.cx, p.y - c.cy) > c.r + 1e-3f) return false;
    }
    return true;
  };
  Circle best{0, 0, 1e9f};
  for (size_t i = 0; i < pts.size(); ++i) {
    for (size_t j = i + 1; j < pts.size(); ++j) {
      Circle c{0.5f * (pts[i].x + pts[j].x), 0.5f * (pts[i].y + pts[j].y),
               0.5f * std::hypot(pts[i].x - pts[j].x, pts[i].y - pts[j].y)};
      if (c.r < best.r && coversAll(c)) best = c;
      for (size_t k = j + 1; k < pts.size(); ++k) {
        const float d = 2.0f * (pts[i].x * (pts[j].y - pts[k].y) + pts[j].x * (pts[k].y - pts[i].y) +
                                pts[k].x * (pts[i].y - pts[j].y));
        if (std::fabs(d) < 1e-5f) continue;
        const float a2 = pts[i].x * pts[i].x + pts[i].y * pts[i].y;
        const float b2 = pts[j].x * pts[j].x + pts[j].y * pts[j].y;
        const float c2 = pts[k].x * pts[k].x + pts[k].y * pts[k].y;
        const float ux = (a2 * (pts[j].y - pts[k].y) + b2 * (pts[k].y - pts[i].y) + c2 * (pts[i].y - pts[j].y)) / d;
        const float uy = (a2 * (pts[k].x - pts[j].x) + b2 * (pts[i].x - pts[k].x) + c2 * (pts[j].x - pts[i].x)) / d;
        Circle c3{ux, uy, std::hypot(pts[i].x - ux, pts[i].y - uy)};
        if (c3.r < best.r && coversAll(c3)) best = c3;
      }
    }
  }
  return best;
}

int main() {
  // Collinear
  {
    Circle c = runMec({{0, 0}, {5, 0}, {10, 0}});
    assert(std::fabs(c.cx - 5.0f) < 1e-3f && std::fabs(c.cy) < 1e-3f && std::fabs(c.r - 5.0f) < 1e-3f);
  }
  // Asymmetric off-center rectangle
  {
    Circle c = runMec({{100, 200}, {220, 200}, {100, 260}, {220, 260}});
    assert(std::fabs(c.cx - 160.0f) < 1e-3f && std::fabs(c.cy - 230.0f) < 1e-3f);
    assert(std::fabs(c.r - std::hypot(60.0f, 30.0f)) < 1e-2f);
  }
  // Random point sets vs exact O(n^4) brute force
  std::mt19937 rng(42);
  std::uniform_int_distribution<int> dist(0, 300);
  for (int t = 0; t < 200; ++t) {
    std::vector<Pt> pts;
    for (int i = 0; i < 20; ++i) pts.push_back({float(dist(rng)), float(dist(rng))});
    Circle got = runMec(pts);
    Circle ref = bruteMec(pts);
    for (const auto& p : pts) {
      assert(std::hypot(p.x - got.cx, p.y - got.cy) <= got.r + 1e-2f);
    }
    assert(std::fabs(got.r - ref.r) < 5e-2f);
  }
  return 0;
}
"""

harness = HARNESS.replace("@WELZL@", welzl)
with tempfile.TemporaryDirectory() as tmpdir:
    tmp = Path(tmpdir)
    cpp, exe = tmp / "t.cpp", tmp / "t"
    cpp.write_text(harness)
    subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("Glyph minimal spanning circle matches brute-force MEC across 200 random sets")
