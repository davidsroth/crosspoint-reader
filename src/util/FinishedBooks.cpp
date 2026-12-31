#include "util/FinishedBooks.h"

#include <ArduinoJson.h>
#include <HalStorage.h>

#include "util/BookProgress.h"

namespace finished {

bool isDone(const std::string& path) {
  const String raw = Storage.readFile(MARKS_FILE);
  JsonDocument marks;
  if (!raw.isEmpty() && deserializeJson(marks, raw.c_str()) == DeserializationError::Ok) {
    for (const JsonVariantConst key : marks.as<JsonArrayConst>()) {
      if (path == (key | "")) return true;
    }
  }
  return loadBookProgress(path) >= 100;
}

}  // namespace finished
