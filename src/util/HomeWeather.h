#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct HomeWeatherConfig {
  std::string city = "New York";
  double lat = 40.7128;
  double lon = -74.0060;
  bool fahrenheit = true;
  bool clock12h = true;
};

struct HomeWeatherHour {
  int64_t epoch = 0;
  int16_t temp = 0;
  uint8_t wmoCode = 0;
  uint8_t isDay = 1;
};

struct HomeWeatherDisplay {
  bool valid = false;
  int temp = 0;
  int high = 0;
  int low = 0;
  int wmoCode = 0;
  bool isDay = true;
  int64_t fetchedAt = 0;
  std::string city = "New York";
  bool fahrenheit = true;
};

class HomeWeatherStore {
 public:
  static constexpr const char* CONFIG_PATH = "/.crosspoint/weather.json";
  static constexpr const char* CACHE_PATH = "/.crosspoint/weather-cache.json";

  bool loadConfig();
  bool loadCache();
  bool fetchAndSave();
  // Replaces the current reading with one pushed by a phone (Fahrenheit) and saves the cache.
  // Call loadConfig() and loadCache() first; the cached hourly forecast is kept.
  void applyReading(int64_t nowUtc, int tempF, int highF, int lowF, int wmoCode, bool isDay);

  const HomeWeatherConfig& config() const { return config_; }
  bool hasCache() const { return hasCache_; }
  bool isStale(int64_t nowUtc, int64_t maxAgeSec = 1800) const;

  HomeWeatherDisplay currentForTime(int64_t nowUtc) const;

  static const char* conditionLabel(int wmoCode);
  static const uint8_t* conditionIcon(int wmoCode, bool isDay);

 private:
  HomeWeatherConfig config_;
  bool hasCache_ = false;
  int64_t fetchedAt_ = 0;
  int currentTemp_ = 0;
  int currentCode_ = 0;
  bool currentIsDay_ = true;
  int todayHigh_ = 0;
  int todayLow_ = 0;
  std::vector<HomeWeatherHour> hours_;

  bool saveDefaultConfig() const;
  bool saveCache() const;
  bool parseOpenMeteoResponse(const std::string& body);
};
