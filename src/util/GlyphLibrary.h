#pragma once

#include <string>
#include <vector>

// Shared lock-screen art and the genre table, copied to the card by tools/sync-picco-glyphs.py. That script is in the
// picco-hacking repository, not this one.
constexpr char GLYPH_DIR[] = "/.crosspoint/glyphs/";

// File-name key for a title or author: ASCII letters and digits lowercased,
// other ASCII dropped, non-ASCII bytes kept. Must match that script.
std::string glyphKey(const std::string& text);

// Genre key assigned to a title in GLYPH_DIR/genres.tsv; empty when unknown.
std::string glyphGenre(const std::string& title);

// The image files that could stand for a book, most specific first: its own sidecar, then the shared
// publication, author, genre and default art. Most of them will not exist.
std::vector<std::string> glyphCandidates(const std::string& bookPath, const std::string& title,
                                         const std::string& author);
