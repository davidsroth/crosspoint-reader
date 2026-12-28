#include "util/HomeWeather.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "components/HomeClockAssets.h"
#include "network/HttpDownloader.h"

namespace {

bool readFileToString(const char* path, std::string& out, size_t maxBytes = 16384) {
  HalFile file;
  if (!Storage.openFileForRead("WTH", path, file)) return false;
  out.clear();
  char buf[512];
  while (out.size() < maxBytes) {
    const int n = file.read(buf, std::min(sizeof(buf), maxBytes - out.size()));
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  file.close();
  return !out.empty();
}

bool writeStringToFile(const char* path, const std::string& data) {
  Storage.mkdir("/.crosspoint");
  HalFile file;
  if (!Storage.openFileForWrite("WTH", path, file)) return false;
  const size_t written = file.write(reinterpret_cast<const uint8_t*>(data.data()), data.size());
  file.close();
  return written == data.size();
}

bool findJsonString(const std::string& json, const char* key, std::string& out, size_t startPos = 0) {
  std::string needle = std::string("\"") + key + "\"";
  size_t pos = json.find(needle, startPos);
  if (pos == std::string::npos) return false;
  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return false;
  pos = json.find('"', pos + 1);
  if (pos == std::string::npos) return false;
  size_t end = json.find('"', pos + 1);
  if (end == std::string::npos) return false;
  out = json.substr(pos + 1, end - pos - 1);
  return true;
}

bool findJsonNumber(const std::string& json, const char* key, double& out, size_t startPos = 0) {
  std::string needle = std::string("\"") + key + "\"";
  size_t pos = json.find(needle, startPos);
  if (pos == std::string::npos) return false;
  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return false;
  pos++;
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r')) pos++;
  if (pos >= json.size()) return false;
  char* endPtr = nullptr;
  const double v = std::strtod(json.c_str() + pos, &endPtr);
  if (endPtr == json.c_str() + pos) return false;
  out = v;
  return true;
}

bool findJsonBool(const std::string& json, const char* key, bool& out, size_t startPos = 0) {
  std::string needle = std::string("\"") + key + "\"";
  size_t pos = json.find(needle, startPos);
  if (pos == std::string::npos) return false;
  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return false;
  pos++;
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
  if (json.compare(pos, 4, "true") == 0) {
    out = true;
    return true;
  }
  if (json.compare(pos, 5, "false") == 0) {
    out = false;
    return true;
  }
  return false;
}

bool findJsonNumberArray(const std::string& json, const char* key, std::vector<double>& out, size_t startPos = 0) {
  std::string needle = std::string("\"") + key + "\"";
  size_t pos = json.find(needle, startPos);
  if (pos == std::string::npos) return false;
  pos = json.find('[', pos + needle.size());
  if (pos == std::string::npos) return false;
  size_t end = json.find(']', pos + 1);
  if (end == std::string::npos) return false;
  out.clear();
  size_t cur = pos + 1;
  while (cur < end) {
    while (cur < end &&
           (json[cur] == ' ' || json[cur] == ',' || json[cur] == '\n' || json[cur] == '\r' || json[cur] == '\t')) {
      cur++;
    }
    if (cur >= end) break;
    char* endPtr = nullptr;
    const double v = std::strtod(json.c_str() + cur, &endPtr);
    if (endPtr == json.c_str() + cur) {
      cur++;
      continue;
    }
    out.push_back(v);
    cur = static_cast<size_t>(endPtr - json.c_str());
  }
  return !out.empty();
}

}  // namespace

bool HomeWeatherStore::loadConfig() {
  std::string raw;
  if (!readFileToString(CONFIG_PATH, raw)) {
    saveDefaultConfig();
    return true;
  }

  std::string city;
  if (findJsonString(raw, "city", city) && !city.empty()) config_.city = city;
  double lat = config_.lat;
  double lon = config_.lon;
  if (findJsonNumber(raw, "lat", lat)) config_.lat = lat;
  if (findJsonNumber(raw, "lon", lon)) config_.lon = lon;
  std::string unit;
  if (findJsonString(raw, "unit", unit) && !unit.empty()) {
    config_.fahrenheit = (unit[0] != 'C' && unit[0] != 'c');
  }
  bool c12 = config_.clock12h;
  if (findJsonBool(raw, "clock12h", c12)) config_.clock12h = c12;
  return true;
}

bool HomeWeatherStore::saveDefaultConfig() const {
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "{\n"
                "  \"city\": \"%s\",\n"
                "  \"lat\": %.4f,\n"
                "  \"lon\": %.4f,\n"
                "  \"unit\": \"%s\",\n"
                "  \"clock12h\": %s\n"
                "}\n",
                config_.city.c_str(), config_.lat, config_.lon, config_.fahrenheit ? "F" : "C",
                config_.clock12h ? "true" : "false");
  return writeStringToFile(CONFIG_PATH, buf);
}

bool HomeWeatherStore::loadCache() {
  std::string raw;
  if (!readFileToString(CACHE_PATH, raw)) {
    hasCache_ = false;
    return false;
  }

  double v = 0;
  if (!findJsonNumber(raw, "fetchedAt", v)) {
    hasCache_ = false;
    return false;
  }
  fetchedAt_ = static_cast<int64_t>(v);
  if (findJsonNumber(raw, "temp", v)) currentTemp_ = static_cast<int>(std::lround(v));
  if (findJsonNumber(raw, "code", v)) currentCode_ = static_cast<int>(std::lround(v));
  if (findJsonNumber(raw, "isDay", v)) currentIsDay_ = (v >= 0.5);
  if (findJsonNumber(raw, "high", v)) todayHigh_ = static_cast<int>(std::lround(v));
  if (findJsonNumber(raw, "low", v)) todayLow_ = static_cast<int>(std::lround(v));

  std::vector<double> times, temps, codes, isDays;
  hours_.clear();
  if (findJsonNumberArray(raw, "hTime", times) && findJsonNumberArray(raw, "hTemp", temps) &&
      findJsonNumberArray(raw, "hCode", codes)) {
    findJsonNumberArray(raw, "hDay", isDays);
    const size_t n = std::min({times.size(), temps.size(), codes.size(), static_cast<size_t>(48)});
    hours_.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      HomeWeatherHour h;
      h.epoch = static_cast<int64_t>(times[i]);
      h.temp = static_cast<int16_t>(std::lround(temps[i]));
      h.wmoCode = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(codes[i])), 0, 99));
      h.isDay = (i < isDays.size() && isDays[i] < 0.5) ? 0 : 1;
      hours_.push_back(h);
    }
  }

  hasCache_ = true;
  return true;
}

bool HomeWeatherStore::saveCache() const {
  std::string out;
  out.reserve(2048);
  char header[256];
  std::snprintf(
      header, sizeof(header), "{\"fetchedAt\":%lld,\"temp\":%d,\"code\":%d,\"isDay\":%d,\"high\":%d,\"low\":%d",
      static_cast<long long>(fetchedAt_), currentTemp_, currentCode_, currentIsDay_ ? 1 : 0, todayHigh_, todayLow_);
  out += header;

  auto appendArr = [&](const char* name, auto getter) {
    out += ",\"";
    out += name;
    out += "\":[";
    for (size_t i = 0; i < hours_.size(); ++i) {
      if (i > 0) out += ',';
      char num[32];
      std::snprintf(num, sizeof(num), "%lld", static_cast<long long>(getter(hours_[i])));
      out += num;
    }
    out += ']';
  };
  appendArr("hTime", [](const HomeWeatherHour& h) { return h.epoch; });
  appendArr("hTemp", [](const HomeWeatherHour& h) { return h.temp; });
  appendArr("hCode", [](const HomeWeatherHour& h) { return h.wmoCode; });
  appendArr("hDay", [](const HomeWeatherHour& h) { return h.isDay; });
  out += "}\n";
  return writeStringToFile(CACHE_PATH, out);
}

bool HomeWeatherStore::parseOpenMeteoResponse(const std::string& body) {
  const size_t curPos = body.find("\"current\":{");
  if (curPos == std::string::npos) return false;

  double t = 0, temp = 0, code = 0, isDay = 1;
  if (!findJsonNumber(body, "time", t, curPos) || !findJsonNumber(body, "temperature_2m", temp, curPos)) {
    return false;
  }
  findJsonNumber(body, "weather_code", code, curPos);
  findJsonNumber(body, "is_day", isDay, curPos);

  fetchedAt_ = static_cast<int64_t>(t);
  currentTemp_ = static_cast<int>(std::lround(temp));
  currentCode_ = static_cast<int>(std::lround(code));
  currentIsDay_ = (isDay >= 0.5);

  const size_t dailyPos = body.find("\"daily\":{");
  if (dailyPos != std::string::npos) {
    std::vector<double> highs, lows;
    if (findJsonNumberArray(body, "temperature_2m_max", highs, dailyPos) && !highs.empty()) {
      todayHigh_ = static_cast<int>(std::lround(highs[0]));
    }
    if (findJsonNumberArray(body, "temperature_2m_min", lows, dailyPos) && !lows.empty()) {
      todayLow_ = static_cast<int>(std::lround(lows[0]));
    }
  } else {
    todayHigh_ = currentTemp_;
    todayLow_ = currentTemp_;
  }

  hours_.clear();
  const size_t hourlyPos = body.find("\"hourly\":{");
  if (hourlyPos != std::string::npos) {
    std::vector<double> times, temps, codes, isDays;
    if (findJsonNumberArray(body, "time", times, hourlyPos) &&
        findJsonNumberArray(body, "temperature_2m", temps, hourlyPos) &&
        findJsonNumberArray(body, "weather_code", codes, hourlyPos)) {
      findJsonNumberArray(body, "is_day", isDays, hourlyPos);
      const size_t n = std::min({times.size(), temps.size(), codes.size(), static_cast<size_t>(48)});
      hours_.reserve(n);
      for (size_t i = 0; i < n; ++i) {
        HomeWeatherHour h;
        h.epoch = static_cast<int64_t>(times[i]);
        h.temp = static_cast<int16_t>(std::lround(temps[i]));
        h.wmoCode = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(codes[i])), 0, 99));
        h.isDay = (i < isDays.size() && isDays[i] < 0.5) ? 0 : 1;
        hours_.push_back(h);
      }
    }
  }

  hasCache_ = true;
  return true;
}

void HomeWeatherStore::applyReading(const int64_t nowUtc, const int tempF, const int highF, const int lowF,
                                    const int wmoCode, const bool isDay) {
  const auto inUnit = [this](const int f) {
    return config_.fahrenheit ? f : static_cast<int>(std::lround((f - 32) * 5.0 / 9.0));
  };
  fetchedAt_ = nowUtc;
  currentTemp_ = inUnit(tempF);
  todayHigh_ = inUnit(highF);
  todayLow_ = inUnit(lowF);
  currentCode_ = wmoCode;
  currentIsDay_ = isDay;
  hasCache_ = true;
  saveCache();
}

bool HomeWeatherStore::fetchAndSave() {
  char url[384];
  std::snprintf(url, sizeof(url),
                "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
                "&current=temperature_2m,weather_code,is_day"
                "&hourly=temperature_2m,weather_code,is_day"
                "&daily=temperature_2m_max,temperature_2m_min"
                "&temperature_unit=%s&timeformat=unixtime&forecast_days=2&timezone=auto",
                config_.lat, config_.lon, config_.fahrenheit ? "fahrenheit" : "celsius");

  std::string body;
  body.reserve(4096);
  const bool ok = HttpDownloader::fetchUrl(url, [&](const uint8_t* data, size_t len) {
    if (body.size() + len > 16384) return false;
    body.append(reinterpret_cast<const char*>(data), len);
    return true;
  });
  if (!ok || body.empty()) {
    LOG_ERR("WTH", "Weather fetch failed (HTTP %d)", HttpDownloader::lastStatus());
    return false;
  }

  if (!parseOpenMeteoResponse(body)) {
    LOG_ERR("WTH", "Failed to parse Open-Meteo JSON");
    return false;
  }

  saveCache();
  LOG_INF("WTH", "Updated weather for %s: %d°%c (%s) H:%d L:%d (%u hourly)", config_.city.c_str(), currentTemp_,
          config_.fahrenheit ? 'F' : 'C', conditionLabel(currentCode_), todayHigh_, todayLow_,
          static_cast<unsigned>(hours_.size()));
  return true;
}

bool HomeWeatherStore::isStale(int64_t nowUtc, int64_t maxAgeSec) const {
  if (!hasCache_) return true;
  if (nowUtc <= 0 || fetchedAt_ <= 0) return false;
  return (nowUtc - fetchedAt_) > maxAgeSec;
}

HomeWeatherDisplay HomeWeatherStore::currentForTime(int64_t nowUtc) const {
  HomeWeatherDisplay d;
  d.city = config_.city;
  d.fahrenheit = config_.fahrenheit;
  if (!hasCache_) return d;

  d.valid = true;
  d.temp = currentTemp_;
  d.high = todayHigh_;
  d.low = todayLow_;
  d.wmoCode = currentCode_;
  d.isDay = currentIsDay_;
  d.fetchedAt = fetchedAt_;

  // Without a clock there is nothing to age the cache against.
  if (nowUtc <= 0 || fetchedAt_ <= 0) return d;

  // Use the cached hourly entry closest to nowUtc when our live fetch is >30m old
  // so offline e-ink display tracks the day's forecast accurately.
  const int64_t age = nowUtc - fetchedAt_;
  if (age > 1800) {
    int64_t bestDiff = 3 * 3600;
    const HomeWeatherHour* best = nullptr;
    for (const auto& h : hours_) {
      const int64_t diff = std::llabs(h.epoch - nowUtc);
      if (diff <= bestDiff) {
        bestDiff = diff;
        best = &h;
      }
    }
    if (best) {
      d.temp = best->temp;
      d.wmoCode = best->wmoCode;
      d.isDay = best->isDay != 0;
    } else if (age > 3 * 3600) {
      d.valid = false;  // an old reading must not pass for the current one
      return d;
    }
  }

  // The fetched high/low belong to the day of the fetch. On a later day take them
  // from that day's forecast hours.
  const auto sameLocalDay = [](int64_t a, int64_t b) {
    const std::time_t ta = static_cast<std::time_t>(a);
    const std::time_t tb = static_cast<std::time_t>(b);
    struct tm x{};
    struct tm y{};
    localtime_r(&ta, &x);
    localtime_r(&tb, &y);
    return x.tm_year == y.tm_year && x.tm_yday == y.tm_yday;
  };
  if (!sameLocalDay(nowUtc, fetchedAt_)) {
    int count = 0;
    for (const auto& h : hours_) {
      if (!sameLocalDay(nowUtc, h.epoch)) continue;
      d.high = count == 0 ? h.temp : std::max<int>(d.high, h.temp);
      d.low = count == 0 ? h.temp : std::min<int>(d.low, h.temp);
      ++count;
    }
    // A partial day would give a wrong high or low.
    if (count < 23) d.valid = false;
  }
  return d;
}

const char* HomeWeatherStore::conditionLabel(int wmoCode) {
  if (wmoCode == 0) return "Clear";
  if (wmoCode == 1) return "Mostly Clear";
  if (wmoCode == 2) return "Partly Cloudy";
  if (wmoCode == 3) return "Cloudy";
  if (wmoCode == 45 || wmoCode == 48) return "Fog";
  if (wmoCode >= 51 && wmoCode <= 57) return "Drizzle";
  if ((wmoCode >= 61 && wmoCode <= 67) || (wmoCode >= 80 && wmoCode <= 82)) return "Rain";
  if ((wmoCode >= 71 && wmoCode <= 77) || wmoCode == 85 || wmoCode == 86) return "Snow";
  if (wmoCode >= 95) return "Storm";
  return "Cloudy";
}

const uint8_t* HomeWeatherStore::conditionIcon(int wmoCode, bool isDay) {
  if (wmoCode == 0 || wmoCode == 1)
    return isDay ? HomeClockAssets::kWeatherIcon_Sun : HomeClockAssets::kWeatherIcon_Moon;
  if (wmoCode == 2) return HomeClockAssets::kWeatherIcon_PartlyCloudy;
  if (wmoCode == 3) return HomeClockAssets::kWeatherIcon_Cloudy;
  if (wmoCode == 45 || wmoCode == 48) return HomeClockAssets::kWeatherIcon_Fog;
  if (wmoCode >= 51 && wmoCode <= 57) return HomeClockAssets::kWeatherIcon_Drizzle;
  if ((wmoCode >= 61 && wmoCode <= 67) || (wmoCode >= 80 && wmoCode <= 82)) return HomeClockAssets::kWeatherIcon_Rain;
  if ((wmoCode >= 71 && wmoCode <= 77) || wmoCode == 85 || wmoCode == 86) return HomeClockAssets::kWeatherIcon_Snow;
  if (wmoCode >= 95) return HomeClockAssets::kWeatherIcon_Storm;
  return HomeClockAssets::kWeatherIcon_Cloudy;
}
