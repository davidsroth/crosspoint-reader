#include "LibrarianArt.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SecureHttpClient.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "network/HttpDownloader.h"
#include "util/GlyphLibrary.h"
#include "util/JsonFile.h"

namespace librarianArt {
namespace {
// 300x300, one bit per pixel, with its header and palette.
constexpr size_t kGlyphBytes = 12062;
constexpr int kTimeoutMs = 15000;
// Room for a few thousand titles.
constexpr size_t kMaxGenreBytes = 64 * 1024;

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

// One default image: where it goes under GLYPH_DIR, its server stamp and where to fetch it.
struct Default {
  std::string file;
  uint32_t art;
  std::string href;
};

// What earlier syncs fetched, a "file<TAB>stamp" line each.
std::vector<Default> readSynced(const std::string& path) {
  std::vector<Default> out;
  std::string text;
  if (!Storage.readFileToString("ART", path, 16 * 1024, text)) return out;
  for (size_t at = 0; at < text.size();) {
    size_t end = text.find('\n', at);
    if (end == std::string::npos) end = text.size();
    const size_t tab = text.find('\t', at);
    if (tab < end) {
      out.push_back(
          {text.substr(at, tab - at), static_cast<uint32_t>(std::strtoul(text.c_str() + tab + 1, nullptr, 10)), {}});
    }
    at = end + 1;
  }
  return out;
}

const Default* find(const std::vector<Default>& list, const std::string& file) {
  const auto it = std::find_if(list.begin(), list.end(), [&](const Default& d) { return d.file == file; });
  return it == list.end() ? nullptr : &*it;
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

void syncDefaults(const std::string& baseUrl, const std::string& token) {
  const std::string root = GLYPH_DIR;
  if (!Storage.ensureDirectoryExists(root.substr(0, root.size() - 1).c_str())) return;
  const std::vector<HttpDownloader::Header> auth = {{"Authorization", "Bearer " + token}};

  // The server writes the genre table as it is stored here. A failed or empty fetch keeps the old one.
  {
    const std::string table = root + "genres.tsv";
    const std::string staged = table + ".part";
    size_t bytes = 0;
    if (HttpDownloader::downloadToFile(baseUrl + "/v1/sigils/genres.tsv", staged, nullptr, nullptr, "", "", auth, false,
                                       &bytes, kMaxGenreBytes) != HttpDownloader::OK ||
        bytes == 0 || !Storage.replaceFile(staged.c_str(), table.c_str())) {
      Storage.remove(staged.c_str());
    }
  }

  std::vector<Default> wanted;
  {
    const std::string listing = root + "listing.part";
    JsonDocument filter, doc;
    filter["default"]["art"] = true;
    filter["default"]["href"] = true;
    for (const char* kind : {"author", "genre", "publication"}) {
      filter[kind][0]["name"] = true;
      filter[kind][0]["art"] = true;
      filter[kind][0]["href"] = true;
    }
    const bool listed = HttpDownloader::downloadToFile(baseUrl + "/v1/sigils/defaults", listing, nullptr, nullptr, "",
                                                       "", auth) == HttpDownloader::OK &&
                        parseJsonFile(listing.c_str(), doc, DeserializationOption::Filter(filter));
    Storage.remove(listing.c_str());
    if (!listed) return;  // an older server, or no connection: keep what is here

    const auto add = [&](std::string file, const JsonVariantConst entry) {
      const char* href = entry["href"] | "";
      const uint32_t art = entry["art"] | 0U;
      if (art != 0 && std::strncmp(href, "/v1/sigils/", 11) == 0) wanted.push_back({std::move(file), art, href});
    };
    add("default.bmp", doc["default"]);
    for (const char* kind : {"author", "genre", "publication"}) {
      for (const JsonVariantConst entry : doc[kind].as<JsonArrayConst>()) {
        // The key has no path separators, so a name from the server cannot leave the folder.
        const std::string key = glyphKey(entry["name"] | "");
        if (!key.empty()) add(std::string(kind) + "/" + key + ".bmp", entry);
      }
    }
  }

  const std::string record = root + "synced.tsv";
  const std::vector<Default> synced = readSynced(record);
  std::string next;
  bool failed = false, changed = false;
  for (const auto& item : wanted) {
    const std::string dest = root + item.file;
    const Default* old = find(synced, item.file);
    uint32_t have = old ? old->art : 0;
    if (!failed && (have != item.art || !Storage.exists(dest.c_str()))) {
      const size_t slash = dest.find_last_of('/');
      const std::string staged = dest + ".part";
      size_t bytes = 0;
      if (Storage.ensureDirectoryExists(dest.substr(0, slash).c_str()) &&
          HttpDownloader::downloadToFile(baseUrl + item.href, staged, nullptr, nullptr, "", "", auth, false, &bytes,
                                         kGlyphBytes) == HttpDownloader::OK &&
          bytes == kGlyphBytes && Storage.replaceFile(staged.c_str(), dest.c_str())) {
        have = item.art;
        changed = true;
      } else {
        LOG_ERR("ART", "cannot sync %s", item.file.c_str());
        Storage.remove(staged.c_str());
        failed = true;  // the rest wait for the next refresh
      }
    }
    if (have != 0) next += item.file + '\t' + std::to_string(have) + '\n';
  }
  for (const auto& old : synced) {
    if (find(wanted, old.file)) continue;
    Storage.remove((root + old.file).c_str());
    changed = true;
  }
  if (!changed) return;
  const std::string staged = record + ".part";
  bool written = false;
  {
    HalFile file;
    written = Storage.openFileForWrite("ART", staged, file) &&
              file.write(reinterpret_cast<const uint8_t*>(next.data()), next.size()) == next.size();
  }
  if (!written || !Storage.replaceFile(staged.c_str(), record.c_str())) Storage.remove(staged.c_str());
}
}  // namespace librarianArt
