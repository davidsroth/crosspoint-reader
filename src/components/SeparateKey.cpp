#include "SeparateKey.h"

#include <string>

#include "fontIds.h"

namespace separate_key {

freeink::ui::StyleSet styles() {
  namespace fui = freeink::ui;
  fui::StyleSet set;
  set.explicitlySet = true;
  set.normal.background = fui::Paint::solid(fui::Color::White);
  set.normal.foreground = fui::Paint::solid(fui::Color::Black);
  set.normal.border = fui::Paint::solid(fui::Color::Black);
  set.normal.borderWidth = kBorder;
  set.normal.radius = kRadius;
  set.disabled = set.active = set.normal;
  set.selected = set.normal;
  set.selected.borderWidth = kCursorBorder;
  set.focused = set.selected;
  return set;
}

void drawOutline(const GfxRenderer& renderer, const Rect& r, const bool selected) {
  renderer.drawRoundedRect(r.x, r.y, r.width, r.height, selected ? kCursorBorder : kBorder, kRadius, true);
}

void drawLabel(const GfxRenderer& renderer, const Rect& r, const char* label) {
  std::string text = label;
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  }
  renderer.drawText(UI_12_FONT_ID, r.x + kPad, r.y + r.height - renderer.getLineHeight(UI_12_FONT_ID) - 8, text.c_str(),
                    true, EpdFontFamily::BOLD);
}

void drawMark(const GfxRenderer& renderer, const Rect& r, const KeyMark mark) {
  const int x = r.x + r.width - 24;
  const int y = r.y + 22;
  const auto disc = [&](const int cx, const int radius) {
    renderer.fillRoundedRect(cx - radius, y - radius, radius * 2, radius * 2, radius, Color::Black);
  };
  const auto ring = [&] { renderer.drawRoundedRect(x - 9, y - 9, 18, 18, 2, 9, true); };
  switch (mark) {
    case KeyMark::Dot:
      disc(x, 9);
      break;
    case KeyMark::Target:
      ring();
      disc(x, 3);
      break;
    case KeyMark::Link:
      renderer.fillRect(x - 12, y - 1, 24, 2, true);
      disc(x - 12, 4);
      disc(x + 8, 4);
      break;
    case KeyMark::Triangle: {
      const int xs[] = {x - 10, x, x + 10};
      const int ys[] = {y + 8, y - 10, y + 8};
      renderer.fillPolygon(xs, ys, 3, true);
      break;
    }
    case KeyMark::Square:
      renderer.fillRect(x - 8, y - 8, 16, 16, true);
      break;
    case KeyMark::Ring:
      ring();
      break;
    case KeyMark::Plus:
      renderer.fillRect(x - 10, y - 2, 20, 4, true);
      renderer.fillRect(x - 2, y - 10, 4, 20, true);
      break;
    case KeyMark::Bar:
      renderer.fillRect(x - 10, y - 3, 20, 6, true);
      break;
    // The reader menu's three: light 3px strokes in a 20px box.
    case KeyMark::Page:
      renderer.drawRect(x - 10, y - 9, 20, 19, 3, true);
      renderer.fillRect(x - 5, y - 4, 10, 3, true);
      renderer.fillRect(x - 5, y + 2, 7, 3, true);
      break;
    case KeyMark::Letter:
      renderer.fillRect(x - 7, y - 8, 15, 3, true);
      renderer.fillRect(x - 1, y - 8, 3, 17, true);
      break;
    case KeyMark::Cross:
      renderer.fillRect(x - 9, y - 1, 19, 3, true);
      renderer.fillRect(x - 1, y - 9, 3, 19, true);
      break;
    case KeyMark::Diamond: {
      const int xs[] = {x, x + 10, x, x - 10};
      const int ys[] = {y - 10, y, y + 10, y};
      renderer.fillPolygon(xs, ys, 4, true);
      break;
    }
  }
}

void drawMicrophone(const GfxRenderer& renderer, const Rect& r) {
  const int x = r.x + r.width / 2;
  const int y = r.y + (r.height - 36) / 2;
  renderer.fillRoundedRect(x - 7, y, 14, 23, 7, Color::Black);  // capsule
  renderer.drawLine(x - 13, y + 13, x - 13, y + 19, 3, true);   // cradle
  renderer.drawLine(x + 11, y + 13, x + 11, y + 19, 3, true);
  renderer.drawLine(x - 13, y + 19, x - 6, y + 27, 3, true);
  renderer.drawLine(x + 11, y + 19, x + 4, y + 27, 3, true);
  renderer.fillRect(x - 6, y + 26, 13, 3, true);
  renderer.fillRect(x - 1, y + 28, 3, 6, true);  // stem and foot
  renderer.fillRect(x - 8, y + 33, 17, 3, true);
}

}  // namespace separate_key
