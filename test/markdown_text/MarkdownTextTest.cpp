#include <gtest/gtest.h>

#include <cstring>

#include "src/util/MarkdownText.h"

namespace {

// One unit per byte.
const markdown::Metrics kMetrics{nullptr, [](void*, const char* text, uint8_t) { return int(std::strlen(text)); },
                                 [](void*, uint8_t) { return 1; }};

// Marks styles as <b>..., <i>..., <bi>... with "|" between lines.
std::string dump(const std::string& source, const int width = 1000) {
  std::string out;
  bool first = true;
  for (const auto& line : markdown::layout(source, width, kMetrics)) {
    if (!first) out += '|';
    first = false;
    int right = 0;
    for (const auto& span : line.spans) {
      if (span.x > right) out += std::string(span.x - right, ' ');
      const char* tag = span.style == 3 ? "bi" : span.style == 1 ? "b" : span.style == 2 ? "i" : "";
      out += *tag ? "<" + std::string(tag) + ">" + span.text + "</>" : span.text;
      right = span.x + static_cast<int>(span.text.size());
    }
  }
  return out;
}

}  // namespace

TEST(MarkdownText, Emphasis) {
  EXPECT_EQ(dump("a **bold** and *it* and _it_."), "a <b>bold</> and <i>it</> and <i>it</>.");
  EXPECT_EQ(dump("***both*** and **a *b* c**"), "<bi>both</> and <b>a</> <bi>b</> <b>c</>");
  EXPECT_EQ(dump("*Capital*'s (**x**)"), "<i>Capital</>'s (<b>x</>)");
  EXPECT_EQ(dump("word\xE2\x80\x94*it*"), "word\xE2\x80\x94<i>it</>");
}

TEST(MarkdownText, LiteralCharactersSurvive) {
  EXPECT_EQ(markdown::plainText("snake_case_name, 2 * 3, 5*3*2, x**2, a_b"),
            "snake_case_name, 2 * 3, 5*3*2, x**2, a_b");
  EXPECT_EQ(markdown::plainText("\\*not italic\\*"), "*not italic*");
  EXPECT_EQ(markdown::plainText("`__init__` and `a*b`"), "__init__ and a*b");
}

TEST(MarkdownText, BrokenMarkersAreDropped) {
  EXPECT_EQ(markdown::plainText("half a **bold"), "half a bold");
  EXPECT_EQ(markdown::plainText("tail of one** here"), "tail of one here");
  EXPECT_EQ(markdown::plainText("stray ` tick"), "stray  tick");
}

TEST(MarkdownText, Blocks) {
  EXPECT_EQ(dump("## Head\ntext\n\n- one\n- two"), "<b>Head</>||text||\xE2\x80\xA2 one|\xE2\x80\xA2 two");
  EXPECT_EQ(markdown::plainText("see [the *book*](https://e.org/a_(b)) [1]"), "see the book [1]");
  EXPECT_EQ(markdown::plainText("> quoted\n---\n```\n**code**\n```"), "quoted\n\n**code**");
}

TEST(MarkdownText, WrapKeepsStyleAndOffsets) {
  EXPECT_EQ(dump("one **two three** four", 9), "one <b>two</>|<b>three</>|four");
  const auto lines = markdown::layout("ab**cd**ef gh", 100, kMetrics);
  ASSERT_EQ(lines.size(), 1u);
  ASSERT_EQ(lines[0].spans.size(), 1u);  // inside a word "**" is literal
  const auto split = markdown::layout("(**cd**) gh", 100, kMetrics);
  ASSERT_EQ(split[0].spans.size(), 3u);
  EXPECT_EQ(split[0].spans[1].start, 1u);  // touches "(": no space when selected
  EXPECT_EQ(split[0].spans[2].start, 3u);
  EXPECT_EQ(dump("abcdefghij", 4), "abcd|efgh|ij");
}
