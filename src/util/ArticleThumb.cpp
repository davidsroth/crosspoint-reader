#include "ArticleThumb.h"

#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <ZipFile.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <vector>

namespace articleThumb {
namespace {
constexpr char DIR[] = "/.crosspoint/article_thumbs";

bool endsWith(const std::string& s, const char* tail) {
  const size_t n = std::char_traits<char>::length(tail);
  return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

// The archive entry of the first JPEG the text shows.
std::string firstPicture(const std::string& epubPath) {
  ZipFile zip(epubPath);
  std::vector<std::string> pages, pictures;
  zip.enumerateFilePaths([&](const std::string_view entry) {
    std::string name(entry);
    if (endsWith(name, ".jpg") || endsWith(name, ".jpeg")) {
      pictures.push_back(std::move(name));
    } else if (endsWith(name, ".html") || endsWith(name, ".xhtml")) {
      pages.push_back(std::move(name));
    }
  });
  if (pictures.empty()) return {};
  for (const auto& page : pages) {
    size_t size = 0;
    uint8_t* data = zip.readFileToMemory(page.c_str(), &size, true);
    if (!data) continue;
    const std::string text(reinterpret_cast<const char*>(data), size);
    free(data);
    for (size_t at = text.find("src=\""); at != std::string::npos; at = text.find("src=\"", at + 5)) {
      const size_t end = text.find('"', at + 5);
      if (end == std::string::npos) break;
      const std::string src = text.substr(at + 5, end - at - 5);
      const std::string file = src.substr(src.find_last_of('/') + 1);
      for (const auto& picture : pictures) {
        if (!file.empty() && endsWith(picture, file.c_str())) return picture;
      }
    }
  }
  return {};
}
}  // namespace

bool isArticle(const std::string& path) { return path.rfind("/Readeck/", 0) == 0 || path.rfind("/articles/", 0) == 0; }

std::string path(const std::string& epubPath, const int width, const int height) {
  return std::string(DIR) + "/" + std::to_string(std::hash<std::string>{}(epubPath)) + "_" + std::to_string(width) +
         "x" + std::to_string(height) + ".bmp";
}

void make(const std::string& epubPath, const int width, const int height) {
  Storage.mkdir("/.crosspoint");
  Storage.mkdir(DIR);
  const std::string out = path(epubPath, width, height);
  const std::string temp = std::string(DIR) + "/source.jpg";
  bool made = false;
  const std::string picture = firstPicture(epubPath);
  if (!picture.empty()) {
    HalFile file;
    bool unpacked = false;
    if (Storage.openFileForWrite("ART", temp, file)) {
      unpacked = ZipFile(epubPath).readFileToStream(picture.c_str(), file, 1024);
      file.close();
    }
    HalFile source, bmp;
    if (unpacked && Storage.openFileForRead("ART", temp, source) && Storage.openFileForWrite("ART", out, bmp)) {
      made = JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(source, bmp, width, height);
    }
  }
  Storage.remove(temp.c_str());
  if (made) return;
  LOG_DBG("ART", "no picture for %s", epubPath.c_str());
  HalFile none;
  Storage.openFileForWrite("ART", out, none);  // so it is not tried again
}
}  // namespace articleThumb
