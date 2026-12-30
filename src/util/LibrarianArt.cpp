#include "LibrarianArt.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SecureHttpClient.h>

#include <cstring>

namespace librarianArt {
namespace {
// 300x300, one bit per pixel, with its header and palette.
constexpr size_t kGlyphBytes = 12062;
constexpr int kTimeoutMs = 15000;

std::string escaped(const std::string& text) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    if (std::isalnum(c) || c == '-' || c == '.' || c == '_') {
      out += ch;
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    }
  }
  return out;
}

bool open(freeink::SecureHttpClient& http, const std::string& url, const std::string& token) {
  http.setInsecure();
  http.setReuse(false);
  http.setTimeout(kTimeoutMs);
  http.setUserAgent("CrossPoint-Picco");
  if (!http.begin(url.c_str())) return false;
  http.addHeader("Authorization", "Bearer " + token);
  return true;
}

bool sameAs(const std::string& path, const std::string& bytes) {
  HalFile file;
  if (!Storage.openFileForRead("ART", path, file) || file.size() != bytes.size()) return false;
  char chunk[256];
  for (size_t at = 0; at < bytes.size();) {
    const int got = file.read(chunk, sizeof(chunk));
    if (got <= 0 || at + got > bytes.size() || std::memcmp(chunk, bytes.data() + at, got) != 0) return false;
    at += got;
  }
  return true;
}
}  // namespace

std::string sidecarPath(const std::string& bookPath) {
  return bookPath.substr(0, bookPath.find_last_of('.')) + ".glyph.bmp";
}

Result fetch(const std::string& baseUrl, const std::string& token, const std::string& bookPath,
             const std::string& title, const std::string& author) {
  freeink::SecureHttpClient http;
  if (!open(http, baseUrl + "/v1/glyph?title=" + escaped(title) + "&author=" + escaped(author), token)) {
    return Result::Failed;
  }
  std::string body;
  body.reserve(kGlyphBytes);
  const int code = http.sendRequest(
      "GET", nullptr, 0,
      [&body](const uint8_t* data, const size_t len) {
        if (body.size() + len > kGlyphBytes) return false;
        body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [] { return false; });
  const bool complete = http.responseComplete();
  http.end();
  if (code == 404) return Result::None;
  if (code != 200 || !complete || body.size() != kGlyphBytes || body.compare(0, 2, "BM") != 0) {
    LOG_ERR("ART", "fetch failed: HTTP %d, %zu bytes", code, body.size());
    return Result::Failed;
  }

  const std::string dest = sidecarPath(bookPath);
  if (sameAs(dest, body)) return Result::Unchanged;
  // Staged, so a failed write keeps the image already there.
  const std::string staged = dest + ".part";
  bool written = false;
  {
    HalFile file;
    written = Storage.openFileForWrite("ART", staged, file) &&
              file.write(reinterpret_cast<const uint8_t*>(body.data()), body.size()) == body.size();
  }
  if (!written || !Storage.replaceFile(staged.c_str(), dest.c_str())) {
    LOG_ERR("ART", "cannot save %s", dest.c_str());
    Storage.remove(staged.c_str());
    return Result::Failed;
  }
  return Result::Updated;
}

bool requestChange(const std::string& baseUrl, const std::string& token, const std::string& title,
                   const std::string& author, const std::string& note) {
  freeink::SecureHttpClient http;
  if (!open(http, baseUrl + "/v1/glyph", token)) return false;
  http.addHeader("Content-Type", "application/json");
  JsonDocument doc;
  doc["title"] = title;
  doc["author"] = author;
  doc["note"] = note;
  std::string payload;
  serializeJson(doc, payload);
  const int code = http.sendRequest(
      "POST", reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
      [](const uint8_t*, size_t) { return true; }, [] { return false; });
  http.end();
  if (code != 202) LOG_ERR("ART", "request failed: HTTP %d", code);
  return code == 202;
}
}  // namespace librarianArt
