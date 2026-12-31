#pragma once

#include <ArduinoJson.h>
#include <HalStorage.h>

// Feeds ArduinoJson from a file, so a large one is never also held as text. Storage.readFile stops at 50,000 bytes.
struct JsonFileReader {
  HalFile& file;
  char buffer[256];
  int at = 0, end = 0;
  int read() {
    if (at >= end) {
      end = file.read(buffer, sizeof(buffer));
      at = 0;
      if (end <= 0) return -1;
    }
    return static_cast<unsigned char>(buffer[at++]);
  }
  size_t readBytes(char* out, const size_t length) {
    size_t done = 0;
    for (int c = 0; done < length && (c = read()) >= 0; ++done) out[done] = static_cast<char>(c);
    return done;
  }
};

template <typename... Options>
inline bool parseJsonFile(const char* path, JsonDocument& doc, Options... options) {
  HalFile file;
  if (!Storage.openFileForRead("BOOKS", path, file)) return false;
  JsonFileReader reader{file, {}};
  return deserializeJson(doc, reader, options...) == DeserializationError::Ok;
}
