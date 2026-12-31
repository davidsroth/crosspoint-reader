#pragma once

#include <string>

// The lock-screen image of a book, kept on the Librarian server and saved beside the book.
namespace librarianArt {
enum class Result { Updated, Unchanged, None, Failed };

std::string sidecarPath(const std::string& bookPath);

// Both need Wi-Fi to be connected already.
Result fetch(const std::string& baseUrl, const std::string& token, const std::string& bookPath,
             const std::string& title, const std::string& author);
bool requestChange(const std::string& baseUrl, const std::string& token, const std::string& title,
                   const std::string& author, const std::string& note);

// Mirrors the server's genre table and its author, genre, publication and default art into GLYPH_DIR, fetching what
// changed. Art it fetched earlier and the server no longer lists is removed; other files on the card are left alone.
void syncDefaults(const std::string& baseUrl, const std::string& token);
}  // namespace librarianArt
