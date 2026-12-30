#include "TitleCard.h"

#include <algorithm>

#include "fontIds.h"

namespace title_card {
namespace {
constexpr int kRuleW = 24;

// The title proper: a subtitle or a bracketed series note is what makes a card overflow.
std::string mainTitle(const std::string& title) {
  const size_t cut = title.find_first_of(":(;");
  if (cut == std::string::npos || cut < 3) return title;
  const size_t end = title.find_last_not_of(' ', cut - 1);
  return end == std::string::npos ? title : title.substr(0, end + 1);
}

bool wordsFit(const GfxRenderer& renderer, const int font, const std::string& text, const int width) {
  for (size_t start = 0; start < text.size();) {
    const size_t space = std::min(text.find(' ', start), text.size());
    if (renderer.getTextWidth(font, text.substr(start, space - start).c_str(), EpdFontFamily::BOLD) > width)
      return false;
    start = space + 1;
  }
  return true;
}

std::string hyphenated(const GfxRenderer& renderer, const int font, const std::string& text, const int width) {
  std::string out;
  for (size_t start = 0; start < text.size();) {
    const size_t space = std::min(text.find(' ', start), text.size());
    std::string word = text.substr(start, space - start);
    while (renderer.getTextWidth(font, word.c_str(), EpdFontFamily::BOLD) > width) {
      size_t cut = word.size();
      do {
        do --cut;
        while (cut > 0 && (static_cast<unsigned char>(word[cut]) & 0xC0) == 0x80);
        // Never leave one or two letters to carry over.
      } while (cut > 1 && (word.size() - cut < 3 || renderer.getTextWidth(font, (word.substr(0, cut) + "-").c_str(),
                                                                          EpdFontFamily::BOLD) > width));
      if (cut <= 1) break;
      out += word.substr(0, cut) + "- ";
      word.erase(0, cut);
    }
    out += word;
    out += ' ';
    start = space + 1;
  }
  if (!out.empty()) out.pop_back();
  return out;
}
}  // namespace

void draw(const GfxRenderer& renderer, const Rect& r, const std::string& title, const std::string& author) {
  const int authorH = renderer.getLineHeight(UI_10_FONT_ID);
  const int authorY = r.y + r.height - authorH;
  const int ruleY = authorY - 8;
  const int room = ruleY - 8 - r.y;
  const std::string text = mainTitle(title);

  // One size, except a title holding a word too wide for the card: that one goes a size down rather than be
  // broken, and is hyphenated only if the word is too wide even then.
  const int font = wordsFit(renderer, UI_10_FONT_ID, text, r.width) ? UI_10_FONT_ID : SMALL_FONT_ID;
  const std::string set = wordsFit(renderer, font, text, r.width) ? text : hyphenated(renderer, font, text, r.width);
  const auto lines = renderer.wrappedText(font, set.c_str(), r.width, std::max(1, room / renderer.getLineHeight(font)),
                                          EpdFontFamily::BOLD);

  int y = r.y;
  for (const auto& line : lines) {
    renderer.drawText(font, r.x, y, line.c_str(), true, EpdFontFamily::BOLD);
    y += renderer.getLineHeight(font);
  }
  if (author.empty()) return;
  renderer.fillRect(r.x, ruleY, std::min(kRuleW, r.width), 2, true);
  // The surname alone rather than a name cut off mid-word.
  std::string name = author;
  if (renderer.getTextWidth(UI_10_FONT_ID, name.c_str()) > r.width) {
    const size_t space = name.find_last_of(' ');
    if (space != std::string::npos) name = name.substr(space + 1);
    name = renderer.truncatedText(UI_10_FONT_ID, name.c_str(), r.width);
  }
  renderer.drawText(UI_10_FONT_ID, r.x, authorY, name.c_str(), true);
}
}  // namespace title_card
