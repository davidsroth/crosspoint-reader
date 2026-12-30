#pragma once

#include <string>

// A 1-bit picture of an article's first illustration, made once and kept on the card.
namespace articleThumb {
// Where it is kept, whether or not it has been made. An empty file there means the article has none.
std::string path(const std::string& epubPath, int width, int height);
// Makes it. Takes a moment: it unpacks and decodes the picture.
void make(const std::string& epubPath, int width, int height);
// Downloads and Readeck saves, which carry no declared cover.
bool isArticle(const std::string& path);
}  // namespace articleThumb
