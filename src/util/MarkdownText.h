#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// The small Markdown subset that AI answers use, laid out as styled lines:
// emphasis, headings, lists, quotes, links (text only) and code (no styling).
namespace markdown {

// Span style bits; the values match EpdFontFamily::BOLD and ITALIC.
constexpr uint8_t BOLD = 1;
constexpr uint8_t ITALIC = 2;

struct Span {
  std::string text;  // one style; may contain single spaces
  uint8_t style = 0;
  int16_t x = 0;       // from the left text margin
  uint32_t start = 0;  // offset in the laid-out text; a gap before it means a space
};

struct Line {
  std::vector<Span> spans;  // none for a blank line
};

struct Metrics {
  void* context;
  int (*width)(void* context, const char* text, uint8_t style);
  int (*space)(void* context, uint8_t style);
};

std::vector<Line> layout(const std::string& source, int maxWidth, const Metrics& metrics);

// The text without any markers, one line per source line.
std::string plainText(const std::string& source);

}  // namespace markdown
