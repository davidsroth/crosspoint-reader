#include "MarkdownText.h"

#include <algorithm>

namespace markdown {
namespace {

struct Token {
  std::string text;  // literal text; empty for a delimiter run
  char delimiter = 0;
  int count = 0;  // delimiter characters not yet matched
  bool canOpen = false;
  bool canClose = false;
  uint8_t style = 0;
};

struct Run {
  std::string text;
  uint8_t style;
};

struct Paragraph {
  std::vector<Run> runs;
  std::string marker;  // list bullet or number
  int indent = 0;      // nesting level
  bool blank = false;
};

enum class CharClass : uint8_t { Space, Punctuation, Word };

bool isAsciiPunct(const char c) {
  return (c >= '!' && c <= '/') || (c >= ':' && c <= '@') || (c >= '[' && c <= '`') || (c >= '{' && c <= '~');
}

// Class of the code point starting at `i`.
CharClass classAt(const std::string& s, const size_t i) {
  if (i >= s.size()) return CharClass::Space;
  const auto c = static_cast<uint8_t>(s[i]);
  if (c == ' ' || c == '\t') return CharClass::Space;
  if (c < 0x80) return isAsciiPunct(s[i]) ? CharClass::Punctuation : CharClass::Word;
  // General Punctuation (U+2000..U+206F): curly quotes, dashes, ellipsis.
  if (c == 0xE2 && i + 1 < s.size() && (static_cast<uint8_t>(s[i + 1]) | 1) == 0x81) return CharClass::Punctuation;
  return CharClass::Word;
}

CharClass classBefore(const std::string& s, size_t i) {
  if (i == 0) return CharClass::Space;
  --i;
  while (i > 0 && (static_cast<uint8_t>(s[i]) & 0xC0) == 0x80) --i;
  return classAt(s, i);
}

std::vector<Token> tokenize(const std::string& s) {
  std::vector<Token> tokens;
  std::string text;
  const auto flush = [&tokens, &text] {
    if (text.empty()) return;
    Token token;
    token.text = std::move(text);
    tokens.push_back(std::move(token));
    text.clear();
  };
  size_t linkEnd = std::string::npos;  // the "]" of the open link
  size_t linkResume = 0;
  for (size_t i = 0; i < s.size();) {
    const char c = s[i];
    if (i == linkEnd) {
      i = linkResume;
      linkEnd = std::string::npos;
    } else if (c == '\\' && i + 1 < s.size() && isAsciiPunct(s[i + 1])) {
      text += s[i + 1];
      i += 2;
    } else if (c == '`') {
      size_t n = 1;
      while (i + n < s.size() && s[i + n] == '`') ++n;
      const size_t close = s.find(std::string(n, '`'), i + n);
      if (close == std::string::npos) {
        i += n;  // a stray backtick is dropped
      } else {
        text.append(s, i + n, close - i - n);
        i = close + n;
      }
    } else if (c == '[' || (c == '!' && i + 1 < s.size() && s[i + 1] == '[')) {
      const size_t open = c == '[' ? i : i + 1;
      const size_t close = s.find(']', open + 1);
      size_t end = std::string::npos;
      if (linkEnd == std::string::npos && close != std::string::npos && close + 1 < s.size() && s[close + 1] == '(') {
        int depth = 0;
        for (size_t j = close + 1; j < s.size(); ++j) {
          if (s[j] == '(') ++depth;
          if (s[j] == ')' && --depth == 0) {
            end = j;
            break;
          }
        }
      }
      if (end == std::string::npos) {
        text += c;
        ++i;
      } else {
        linkEnd = close;
        linkResume = end + 1;
        i = open + 1;
      }
    } else if (c == '*' || c == '_') {
      size_t n = 1;
      while (i + n < s.size() && s[i + n] == c) ++n;
      const CharClass before = classBefore(s, i);
      const CharClass after = classAt(s, i + n);
      // Between two letters or digits it is literal: snake_case, 5*3, x**2.
      const bool inWord = before == CharClass::Word && after == CharClass::Word;
      const bool canOpen =
          !inWord && after != CharClass::Space && (after != CharClass::Punctuation || before != CharClass::Word);
      const bool canClose =
          !inWord && before != CharClass::Space && (before != CharClass::Punctuation || after != CharClass::Word);
      if (canOpen || canClose) {
        flush();
        Token token;
        token.delimiter = c;
        token.count = static_cast<int>(n);
        token.canOpen = canOpen;
        token.canClose = canClose;
        tokens.push_back(std::move(token));
      } else {
        text.append(n, c);
      }
      i += n;
    } else {
      text += c;
      ++i;
    }
  }
  flush();
  return tokens;
}

std::vector<Run> parseInline(const std::string& source, const uint8_t baseStyle) {
  std::vector<Token> tokens = tokenize(source);
  std::vector<size_t> openers;
  for (size_t i = 0; i < tokens.size(); ++i) {
    Token& closer = tokens[i];
    if (!closer.delimiter) continue;
    while (closer.canClose && closer.count > 0) {
      size_t o = openers.size();
      while (o > 0 && tokens[openers[o - 1]].delimiter != closer.delimiter) --o;
      if (o == 0) break;
      Token& opener = tokens[openers[o - 1]];
      const int used = opener.count >= 2 && closer.count >= 2 ? 2 : 1;
      for (size_t k = openers[o - 1] + 1; k < i; ++k) tokens[k].style |= used == 2 ? BOLD : ITALIC;
      opener.count -= used;
      closer.count -= used;
      openers.resize(opener.count > 0 ? o : o - 1);
    }
    if (closer.canOpen && closer.count > 0) openers.push_back(i);
  }

  std::vector<Run> runs;
  for (const Token& token : tokens) {
    std::string text = token.text;
    if (token.delimiter) {
      // A leftover "**" at a word edge is a broken or half-streamed marker.
      if (token.count <= 0 || (token.delimiter == '*' && token.count >= 2 && token.canOpen != token.canClose)) continue;
      text.assign(token.count, token.delimiter);
    }
    const uint8_t style = token.style | baseStyle;
    if (!runs.empty() && runs.back().style == style) {
      runs.back().text += text;
    } else {
      runs.push_back({std::move(text), style});
    }
  }
  return runs;
}

bool isRule(const std::string& s) {
  if (s.size() < 3 || (s[0] != '-' && s[0] != '*' && s[0] != '_')) return false;
  return std::all_of(s.begin(), s.end(), [&s](const char c) { return c == s[0] || c == ' '; });
}

std::vector<Paragraph> parse(const std::string& source) {
  std::vector<Paragraph> paragraphs;
  bool fenced = false;
  for (size_t pos = 0; pos < source.size();) {
    size_t end = source.find('\n', pos);
    if (end == std::string::npos) end = source.size();
    std::string line = source.substr(pos, end - pos);
    pos = end + 1;

    while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\t')) line.pop_back();
    size_t lead = 0;
    while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) ++lead;
    line.erase(0, lead);

    Paragraph p;
    if (line.compare(0, 3, "```") == 0) {
      fenced = !fenced;
      continue;
    }
    if (fenced) {
      if (!line.empty()) p.runs.push_back({line, 0});
    } else if (!isRule(line)) {
      uint8_t style = 0;
      while (!line.empty() && line[0] == '>') {
        line.erase(0, line.size() > 1 && line[1] == ' ' ? 2 : 1);
        p.indent = 1;
      }
      size_t hashes = 0;
      while (hashes < line.size() && line[hashes] == '#') ++hashes;
      size_t digits = 0;
      while (digits < line.size() && line[digits] >= '0' && line[digits] <= '9') ++digits;
      if (hashes > 0 && hashes <= 6 && hashes < line.size() && line[hashes] == ' ') {
        line.erase(0, hashes + 1);
        style = BOLD;
      } else if (line.size() > 2 && (line[0] == '-' || line[0] == '*' || line[0] == '+') && line[1] == ' ') {
        line.erase(0, 2);
        p.marker = "\xE2\x80\xA2";  // bullet
        p.indent += static_cast<int>(std::min<size_t>(lead / 2, 3));
      } else if (digits > 0 && digits <= 3 && digits + 2 < line.size() &&
                 (line[digits] == '.' || line[digits] == ')') && line[digits + 1] == ' ') {
        p.marker = line.substr(0, digits + 1);
        line.erase(0, digits + 2);
        p.indent += static_cast<int>(std::min<size_t>(lead / 2, 3));
      }
      p.runs = parseInline(line, style);
    }
    p.blank = p.runs.empty() && p.marker.empty();
    paragraphs.push_back(std::move(p));
  }
  return paragraphs;
}

struct Piece {
  std::string text;
  uint8_t style;
};

// Fills lines one word at a time; a word may change style inside.
class Wrapper {
 public:
  Wrapper(std::vector<Line>& lines, const Metrics& metrics, const int maxWidth)
      : lines(lines), metrics(metrics), maxWidth(maxWidth) {}

  void paragraph(const Paragraph& p) {
    const int step = width("\xE2\x80\xA2", 0) + metrics.space(metrics.context, 0);
    indent = std::min(p.indent * step, maxWidth / 2);
    if (!p.marker.empty()) {
      put({p.marker, 0}, false, indent);
      indent += std::max(step, width(p.marker, 0) + metrics.space(metrics.context, 0));
    }
    atStart = true;
    std::vector<Piece> word;
    for (const Run& run : p.runs) {
      for (size_t i = 0; i < run.text.size();) {
        if (run.text[i] == ' ' || run.text[i] == '\t') {
          add(word);
          ++i;
          continue;
        }
        size_t end = run.text.find_first_of(" \t", i);
        if (end == std::string::npos) end = run.text.size();
        word.push_back({run.text.substr(i, end - i), run.style});
        i = end;
      }
    }
    add(word);
    finish();
    ++offset;
  }

  void finish() {
    if (line.spans.empty()) return;
    lines.push_back(std::move(line));
    line.spans.clear();
  }

 private:
  int width(const std::string& text, const uint8_t style) const {
    return metrics.width(metrics.context, text.c_str(), style);
  }

  // Appends a piece at `x`, after a space when `spaced`.
  void put(const Piece& piece, const bool spaced, const int x) {
    if (spaced) ++offset;
    if (!line.spans.empty() && line.spans.back().style == piece.style && spaced) {
      line.spans.back().text += ' ';
      line.spans.back().text += piece.text;
    } else {
      line.spans.push_back({piece.text, piece.style, static_cast<int16_t>(x), offset});
    }
    offset += static_cast<uint32_t>(piece.text.size());
    const Span& span = line.spans.back();
    right = span.x + width(span.text, span.style);
  }

  void breakLine() {
    finish();
    atStart = true;
  }

  void add(std::vector<Piece>& word) {
    if (word.empty()) return;
    int total = 0;
    for (const Piece& piece : word) total += width(piece.text, piece.style);
    int gap = atStart ? 0 : metrics.space(metrics.context, line.spans.back().style);
    if (!atStart && right + gap + total > maxWidth) {
      ++offset;  // the space the break replaces
      breakLine();
      gap = 0;
    }
    bool spaced = !atStart;
    for (const Piece& piece : word) {
      std::string rest = piece.text;
      while (!rest.empty()) {
        const int x = atStart ? indent : right + (spaced ? gap : 0);
        size_t fit = rest.size();
        if (x + width(rest, piece.style) > maxWidth) {
          // Longer than a whole line (or CJK text): split between code points.
          fit = 0;
          while (fit < rest.size()) {
            size_t next = fit + 1;
            while (next < rest.size() && (static_cast<uint8_t>(rest[next]) & 0xC0) == 0x80) ++next;
            if (x + width(rest.substr(0, next), piece.style) > maxWidth && (fit > 0 || !atStart)) break;
            fit = next;
          }
        }
        if (fit > 0) {
          put({rest.substr(0, fit), piece.style}, spaced, x);
          atStart = false;
          spaced = false;
          rest.erase(0, fit);
        }
        if (!rest.empty()) breakLine();
      }
    }
    word.clear();
  }

  std::vector<Line>& lines;
  const Metrics& metrics;
  const int maxWidth;
  Line line;
  int indent = 0;
  int right = 0;
  uint32_t offset = 0;
  bool atStart = true;
};

}  // namespace

std::vector<Line> layout(const std::string& source, const int maxWidth, const Metrics& metrics) {
  std::vector<Line> lines;
  Wrapper wrapper(lines, metrics, maxWidth);
  bool gapPending = false;
  bool previousListed = false;
  for (const Paragraph& p : parse(source)) {
    if (p.blank) {
      gapPending = true;
      previousListed = false;
      continue;
    }
    // A blank line between paragraphs, none between the items of a list.
    const bool listed = !p.marker.empty();
    if (!lines.empty() && (gapPending || !(listed && previousListed))) lines.emplace_back();
    wrapper.paragraph(p);
    gapPending = false;
    previousListed = listed;
  }
  return lines;
}

std::string plainText(const std::string& source) {
  std::string out;
  for (const Paragraph& p : parse(source)) {
    if (!out.empty()) out += '\n';
    if (!p.marker.empty()) out += p.marker + " ";
    for (const Run& run : p.runs) out += run.text;
  }
  return out;
}

}  // namespace markdown
