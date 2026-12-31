#include "GlyphLibrary.h"

#include <HalStorage.h>

#include <cctype>

#include "LibrarianArt.h"

std::string glyphKey(const std::string& text) {
  std::string key;
  key.reserve(text.size());
  for (const unsigned char c : text) {
    if (c >= 0x80 || std::isdigit(c)) {
      key += static_cast<char>(c);
    } else if (std::isalpha(c)) {
      key += static_cast<char>(std::tolower(c));
    }
  }
  return key;
}

// genres.tsv holds "<title key>\t<genre key>" lines.
std::string glyphGenre(const std::string& title) {
  const std::string wanted = glyphKey(title) + "\t";
  std::string table;
  if (wanted.size() == 1 || !Storage.readFileToString("SLP", std::string(GLYPH_DIR) + "genres.tsv", 64 * 1024, table)) {
    return {};
  }
  for (size_t line = 0; line < table.size();) {
    size_t end = table.find('\n', line);
    if (end == std::string::npos) end = table.size();
    if (table.compare(line, wanted.size(), wanted) == 0) {
      return table.substr(line + wanted.size(), end - line - wanted.size());
    }
    line = end + 1;
  }
  return {};
}

std::vector<std::string> glyphCandidates(const std::string& bookPath, const std::string& title,
                                         const std::string& author) {
  std::vector<std::string> out;
  out.push_back(librarianArt::sidecarPath(bookPath));
  const auto add = [&out](const char* kind, const std::string& key) {
    if (!key.empty()) out.push_back(std::string(GLYPH_DIR) + kind + "/" + key + ".bmp");
  };
  const std::string authorKey = glyphKey(author);
  // Named publications come first: their articles also arrive through Readeck.
  if (authorKey == "foreignaffairs" || authorKey == "wwwforeignaffairscom" || authorKey == "councilonforeignrelations")
    add("publication", "foreignaffairs");
  if (bookPath.rfind("/Readeck/", 0) == 0) add("publication", "readeck");
  add("genre", glyphGenre(title));
  add("author", authorKey);
  out.push_back(std::string(GLYPH_DIR) + "default.bmp");
  return out;
}
