#include <Arduino.h>
#include <AsciiText.h>
#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <Preferences.h>
#include <SPI.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#ifdef CROSSPOINT_PACKED_BUILTIN_FONTS
#include <BuiltinFontsShared.generated.h>
#else
// Builds and runs, but without the shared tables and compact glyph records.
#warning "share_builtin_tables.py did not run; built-in fonts are unpacked and use more flash"
#include <builtinFonts/all.h>
#endif
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
#include <esp_sleep.h>
#include <esp_system.h>
#endif
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#if FREEINK_DEVICE_PICCO
#include "activities/boot_sleep/LockPeek.h"
#endif
#include "KOReaderCredentialStore.h"
#include "LcpPassphraseStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "OpdsTokenStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#include "components/icons/hiResIcons.h"
#include "fontIds.h"
#include "network/BleCompanion.h"
#include "network/CrossPointWebServer.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "sync/SyncEngine.h"
#include "util/ButtonNavigator.h"
#include "util/DictionaryRegistry.h"
#include "util/Gray16Tuning.h"
#include "util/PluginEvents.h"
#include "util/ScreenshotUtil.h"
#include "util/SlideSwitch.h"
#include "util/TaskWatchdog.h"
#include "util/Timezones.h"

#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) runs on the Arduino loop task.
// The default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font
// parsing. This runtime override applies even with the prebuilt (dio_opi) core,
// where CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored.
// Vector-font boards only: without TTF the stock loop stack has always sufficed,
// and non-PSRAM boards need the 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts(), renderer.getTtfFonts());
static unsigned long allowSleepAt = 0;
static unsigned long lastActivityTime = 0;

// Debug hook: CMD:WIFI:<ssid>:<password> over serial joins WiFi and starts
// the web server directly, bypassing on-device button navigation. Useful for
// exercising the web server (e.g. reproducing network-related bugs) without
// physical access to the device.
static bool debugWifiConnecting = false;
static unsigned long debugWifiStartedAt = 0;
// A join that has not finished by then is a bad network or credentials; the
// hook gives up so the device can return to its normal sleep behavior.
static constexpr unsigned long kWifiDebugConnectTimeoutMs = 30000;
static std::unique_ptr<CrossPointWebServer> debugWebServer;

// Fonts
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFont notosans14BoldItalicFont(&notosans_14_bolditalic);
EpdFontFamily notosans14FontFamily(14, &notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   &notosans14BoldItalicFont);
#ifndef OMIT_FONTS
EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFont notosans12BoldItalicFont(&notosans_12_bolditalic);
EpdFontFamily notosans12FontFamily(12, &notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   &notosans12BoldItalicFont);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFont notosans16BoldItalicFont(&notosans_16_bolditalic);
EpdFontFamily notosans16FontFamily(16, &notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   &notosans16BoldItalicFont);
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFont notosans18BoldItalicFont(&notosans_18_bolditalic);
EpdFontFamily notosans18FontFamily(18, &notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   &notosans18BoldItalicFont);

#endif  // OMIT_FONTS

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
#include <builtinFonts/ubuntu_12_regular_2bit.h>
#include <builtinFonts/ubuntu_15_bold_2bit.h>
#include <builtinFonts/ubuntu_15_regular_2bit.h>
#include <builtinFonts/ubuntu_18_bold_2bit.h>
#include <builtinFonts/ubuntu_18_regular_2bit.h>

EpdFont smallFont(&ubuntu_12_regular_2bit);
EpdFontFamily smallFontFamily(12, &smallFont);

EpdFont ui10RegularFont(&ubuntu_15_regular_2bit);
EpdFont ui10BoldFont(&ubuntu_15_bold_2bit);
EpdFontFamily ui10FontFamily(15, &ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&ubuntu_18_regular_2bit);
EpdFont ui12BoldFont(&ubuntu_18_bold_2bit);
EpdFontFamily ui12FontFamily(18, &ui12RegularFont, &ui12BoldFont);
#else
EpdFont smallFont(&ubuntu_8_regular);
EpdFontFamily smallFontFamily(8, &smallFont);

EpdFont ui10RegularFont(&ubuntu_10_regular);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(10, &ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&ubuntu_12_regular);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(12, &ui12RegularFont, &ui12BoldFont);
#endif

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 2;
constexpr uint32_t SILENT_REBOOT_TARGET_JOIN_NETWORK = 3;
constexpr uint32_t SILENT_REBOOT_TARGET_ARTICLES = 4;
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_ARTICLES;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;
constexpr uint32_t SILENT_REBOOT_SUPPRESS_POWER = 1U << 1;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;
static unsigned long lastInputTime = 0;

// Screens that block auto-sleep can hold one static image for as long as they
// run. Once input stops, power the panel down as sleep does; the next paint wakes it.
// The EEGO A4 does this on every screen, as its stock firmware does: its panel
// fuzzes and shows earlier screens when left powered. Its driver times the
// power-off itself, 500 ms after the last refresh, whatever the input does.
static void idleDisplayWhileAwake() {
  if (!BoardConfig::isEegoA4() && (!activityManager.preventAutoSleep() || millis() - lastInputTime < 30000)) return;
  RenderLock lock(RenderLock::Mode::Try);
  if (lock.ownsLock()) display.controllerIdle();
}

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it. SETTINGS.frontlightOn is the saved preference and
// legitimately diverges from the live state (a wake with Restore Light on Wake
// off leaves the light off while the saved "was on" preference is kept), so
// carry the live state across the reboot instead of re-deriving it from
// settings. Cleared with the magic in setup().
static void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  if (mappedInputManager.suppressPowerAfterRestart()) silentRebootPayload |= SILENT_REBOOT_SUPPRESS_POWER;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

// Returns instead of rebooting when sleep supersedes the reboot; callers keep
// running in that case.
static void silentRestartTo(const uint32_t target, const char* targetName) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(target);
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  // E-ink retains the previous frame until the target's first paint lands
  // (~2-3s). Without an overlay, users don't see the reboot and fire input
  // through to the new activity. On Home, Select on the default
  // selectorIndex=0 opens the most-recent book, looking like a trampoline back
  // to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestart() { silentRestartTo(SILENT_REBOOT_TARGET_HOME, "home"); }

void silentRestartToReader() { silentRestartTo(SILENT_REBOOT_TARGET_READER, "reader"); }

void silentRestartToSettings() { silentRestartTo(SILENT_REBOOT_TARGET_SETTINGS, "settings"); }

void silentRestartToArticles() { silentRestartTo(SILENT_REBOOT_TARGET_ARTICLES, "articles"); }

void silentRestartToJoinNetwork() {
  if (deepSleepInProgress) return;
#if FREEINK_CAP_TOUCH
  // A software reset would cycle touch/frontlight rails; those boards proceed
  // into Join Network without the fresh-heap reboot (return, don't stop WiFi —
  // this runs on the way *in*, unlike the exit-time silentRestart()).
  if (BoardConfig::hasTouch()) return;
#endif
  armSilentReboot(SILENT_REBOOT_TARGET_JOIN_NETWORK);
  LOG_DBG("MAIN", "Silent restart (target=join-network)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void toggleFrontlight() {
  if (!Frontlight.present() || slideSwitchOwnsLight()) return;
  const bool lightOn = !Frontlight.isOn();
  if (lightOn) {
    const uint8_t level = std::max<uint8_t>(1, SETTINGS.frontlightBrightness);
    Frontlight.setBrightness(level);
  }
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
}

// Applies the slide switch's position to the bound function at boot, on each
// change, and when its binding changes; the physical position stays the source
// of truth, as on stock.
void handleSlideSwitch() {
  static int appliedAction = -1;
  static int appliedOn = -1;
  if (!gpio.hasToggleSwitch()) return;
  // Compare the position, not the change edge: transfer loops poll input and
  // clear the edge before this runs.
  const bool on = gpio.isToggleSwitchOn();
  if (appliedAction == SETTINGS.slideSwitchAction && appliedOn == static_cast<int>(on)) return;
  appliedAction = SETTINGS.slideSwitchAction;
  appliedOn = on;
  // Always keep IMU auto-rotate in sync with the active slide-switch binding:
  // Rotation Lock binds auto-rotate to !switch; any other binding re-enables auto-rotate.
  halTiltSensor.setAutoRotateEnabled(
      SETTINGS.slideSwitchAction == CrossPointSettings::SLIDE_SWITCH_ROTATION_LOCK ? !on : true);
  switch (SETTINGS.slideSwitchAction) {
    case CrossPointSettings::SLIDE_SWITCH_NIGHT_MODE:
      if ((SETTINGS.screenInverted != 0) == on) return;
      SETTINGS.screenInverted = on ? 1 : 0;
      break;
    case CrossPointSettings::SLIDE_SWITCH_TOUCH_CONTROLS:
      if ((SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_OFF) == on) return;
      SETTINGS.touchReaderControls = on ? CrossPointSettings::TOUCH_READER_ON : CrossPointSettings::TOUCH_READER_OFF;
      break;
    case CrossPointSettings::SLIDE_SWITCH_ROTATION_LOCK:
      // Switch ON (down / LOW) = Rotation Locked (also puts QMI8658 IMU to 0 uA sleep!);
      // Switch OFF (up / HIGH) = Auto-Rotate Enabled.
      LOG_INF("SWITCH", "Rotation %s", on ? "LOCKED" : "AUTO");
      return;
    default:
      // Also compare the saved state: setup() lit the light from the switch
      // without updating it.
      if (!Frontlight.present() || (Frontlight.isOn() == on && (SETTINGS.frontlightOn != 0) == on)) return;
      Frontlight.setOn(on);
      SETTINGS.frontlightOn = on ? 1 : 0;
      break;
  }
  SETTINGS.saveToFile();
  activityManager.requestUpdate();
  LOG_INF("SWITCH", "Slide switch %s", on ? "on" : "off");
}

// Bluetooth page turner (lib/BlePageTurner): what the module may ask of this firmware. The module
// owns the radio; loop() tells it what is on screen, and the screen changes and sleep ask it to stop.
namespace pageturner {
std::atomic<bool> holdsCpu{false};

bleturner::Heap heap() {
  const auto h = HalMemory::getInternalHeap();
  return {h.freeBytes, h.largestBlockBytes};
}

// Runs on the radio's start task. Only TRIES the render lock: the render task can hold it through a
// chapter build that is waiting for this very radio.
bool releaseCaches() {
  // The phone companion shares NimBLE; it has to be gone before the page turner starts it.
  bleCompanion.yieldRadio();
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return false;
  fontCacheManager.releaseSdFontCaches();
  return true;
}

bool deliver(const bleturner::Action action) {
  switch (action) {
    case bleturner::Action::NextPage:
      return activityManager.remoteTurn(true, false);
    case bleturner::Action::PrevPage:
      return activityManager.remoteTurn(false, false);
    case bleturner::Action::NextChapter:
      return activityManager.remoteTurn(true, true);
    case bleturner::Action::PrevChapter:
      return activityManager.remoteTurn(false, true);
    case bleturner::Action::Confirm:
      return activityManager.remoteClick(RemoteButton::Confirm);
    case bleturner::Action::Back:
      return activityManager.remoteClick(RemoteButton::Back);
    case bleturner::Action::ReaderMenu:
      return activityManager.remoteShortcut(true);
    case bleturner::Action::SaveQuote:
      return activityManager.remoteShortcut(false);
    case bleturner::Action::None:
      return false;
  }
  return false;
}

bool yieldForRadio() { return true; }        // the reader keeps no parser alive between pages
bool fileTransferActive() { return false; }  // file transfer is a screen of its own: the radio is off there
void restartIntoBook() { silentRestartToReader(); }

// The radio needs a steady clock while it is up or changing state.
void holdFullSpeed(const bool hold) {
  holdsCpu.store(hold);
  if (hold) powerManager.setPowerSaving(false);
}

void log(const bool error, const char* format, va_list args) {
#ifdef ENABLE_SERIAL_LOG
  if (!error && LOG_LEVEL < 1) return;
  char line[160];
  vsnprintf(line, sizeof(line), format, args);
  logPrintf(error ? "ERR" : "INF", "BLE", "%s", line);
#else
  (void)error;
  (void)format;
  (void)args;
#endif
}

const bleturner::Host host{heap,          releaseCaches, deliver, yieldForRadio, fileTransferActive, restartIntoBook,
                           holdFullSpeed, log,           nullptr};
}  // namespace pageturner

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// Set while a sleep is in progress once its WiFi join has failed.
static bool sleepJoinFailed = false;

// The saved networks to try at sleep, best first, at most two. One saved
// network is tried directly. With several, a scan finds which are in range:
// the last-used one comes first, then the strongest. The scan costs a few
// seconds but avoids waiting out the join deadline on a network that is not there.
static std::vector<WifiCredential> pickSleepNetworks() {
  std::vector<WifiCredential> picked;
  if (WIFI_STORE.getCredentialCount() <= 1) {
    if (auto only = WIFI_STORE.getCredentialAt(0)) picked.push_back(std::move(*only));
    return picked;
  }
  const std::string last = WIFI_STORE.getLastConnectedSsid();
  std::vector<std::pair<int32_t, WifiCredential>> inRange;
  const int16_t found = WiFi.scanNetworks();
  for (int16_t i = 0; i < found; i++) {
    auto cred = WIFI_STORE.findCredential(WiFi.SSID(i).c_str());
    if (!cred) continue;
    // A network can be listed once per access point; keep its strongest entry.
    const int32_t rssi = cred->ssid == last ? INT32_MAX : WiFi.RSSI(i);
    const auto same = std::find_if(inRange.begin(), inRange.end(),
                                   [&](const auto& entry) { return entry.second.ssid == cred->ssid; });
    if (same == inRange.end()) {
      inRange.emplace_back(rssi, std::move(*cred));
    } else if (rssi > same->first) {
      same->first = rssi;
    }
  }
  WiFi.scanDelete();
  for (size_t i = 0; i < inRange.size() && i < 2; i++) {
    const auto best = std::max_element(inRange.begin(), inRange.end(),
                                       [](const auto& a, const auto& b) { return a.first < b.first; });
    picked.push_back(std::move(best->second));
    best->first = INT32_MIN;  // taken
  }
  return picked;
}

// Joins a saved network for work done on the way into sleep.
// Bounded by a 10-second deadline per network, two networks at most, and
// skipped below 20% battery; every reason
// for not connecting is logged, because sleep itself never reports a failure.
static bool joinWifiForSleep(const bool showPopup) {
  if (WiFi.status() == WL_CONNECTED) return true;
  // Plugin delivery and book sync both call this; a failed join is not repeated in the same sleep.
  if (sleepJoinFailed) return false;
  sleepJoinFailed = true;
  // A failed reading is not a low battery: only a known low level skips the join.
  uint16_t battery = 0;
  if (!powerManager.readBatteryPercentage(battery)) {
    LOG_INF("SLP", "Battery level unreadable; joining WiFi anyway");
  } else if (battery < 20) {
    LOG_INF("SLP", "Sleep WiFi join skipped: battery %u%% is below 20%%", battery);
    return false;
  }
  // Sleep can be the first WiFi use since boot or deep-sleep wake.
  WIFI_STORE.loadFromFile();
  if (showPopup) GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  const std::vector<WifiCredential> networks = pickSleepNetworks();
  if (networks.empty()) {
    LOG_INF("SLP", "Sleep WiFi join skipped: no saved network in range");
    return false;
  }
  // A network can be in range and still refuse the join (changed password, weak
  // signal), so a second saved network gets one attempt.
  // Same preparation as the WiFi screen's connect: no SDK-stored network, a
  // clean station state after the scan, and the strongest access point of a
  // network that has several.
  WiFi.persistent(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  for (const WifiCredential& network : networks) {
    LOG_INF("SLP", "Joining %s", network.ssid.c_str());
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.begin(network.ssid.c_str(), network.password.c_str());
    const unsigned long joinDeadline = millis() + 10000;
    while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) break;
    LOG_INF("SLP", "Join of %s timed out (status %d)", network.ssid.c_str(), static_cast<int>(WiFi.status()));
  }
  if (WiFi.status() != WL_CONNECTED) return false;
  // Modem sleep can stall requests for seconds; the radio is torn down right after this work.
  WiFi.setSleep(false);
  trustedtime::startSync();  // snap the clock floor while the network is up
  sleepJoinFailed = false;
  return true;
}

constexpr pluginevents::DrainLimits SLEEP_DRAIN_LIMITS{4, 15000};

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is skipped on low battery. After joining, the drain runs within
// SLEEP_DRAIN_LIMITS; blocking SDK DNS/TCP connect can exceed its deadline.
// A failed join or delivery keeps the previous image, and queued events retry
// on the next drain (at-least-once). The caller's WiFi shutdown tears the
// radio down either way. Deferrable events already queued (reader.exit) ride
// along in the same drain.
static void deliverSleepPluginEvents(const bool allowNetwork) {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[3];
  size_t varCount = 0;
  char percent[8];
  char endPercent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
    vars[varCount++] = {"end_percent", endPercent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (!allowNetwork) {
    LOG_INF("SLP", "Sleep events not delivered: network not allowed");
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only
  // sleep.enter: reader.session is queued while reading and delivered on this
  // same sleep, and a progress-sync plugin usually subscribes to it alone.
  if (!pluginevents::wantsConnectAny()) {
    LOG_INF("SLP", "Sleep events not delivered: no queued event asks for a connection");
    return;
  }
  if (joinWifiForSleep(true)) pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
}

// Sync On Sleep: syncs the book the reader was showing. Runs after the sleep
// screen is up, so the reader's memory is free and nothing is drawn afterwards.
static void syncBookOnSleep(const bool allowNetwork) {
  if (!syncEngine::sleepSyncPending()) return;
  if (!allowNetwork) {
    LOG_INF("SLP", "Sync on sleep skipped: network not allowed");
    return;
  }
#if FREEINK_DEVICE_PICCO
  // The USB charge strip redraws from the framebuffer, which the sync borrows.
  if (gpio.isUsbConnected()) {
    LOG_INF("SLP", "Sync on sleep skipped on USB power");
    return;
  }
#endif
  if (!joinWifiForSleep(false)) return;
  {
    RenderLock lock;
    GfxRenderer::FrameBufferLoan loan(renderer);
    if (!syncEngine::prepareSleepSync()) return;
  }
  // Other boards run the network without the render lock, as the manual sync does.
#if defined(CONFIG_IDF_TARGET_ESP32C3) && CONFIG_IDF_TARGET_ESP32C3
  RenderLock lock;
  GfxRenderer::FrameBufferLoan loan(renderer);
#endif
  syncEngine::syncOnSleep();
}

#if FREEINK_DEVICE_PICCO
// Holds sleep on USB power without drawing any charging strip over the lock screen.
// Returns true when a long press of the power button ends the hold.
// A quick look at the time leaves the light off; resume and boot turn it on for a real wake.
static bool peekWhileUsbPowered() {
  const bool wake = lockpeek::show(renderer);
  display.powerOffBetweenFrames();
  return wake;
}

static bool holdSleepWhileUsbPowered() {
  if (!gpio.isUsbConnected()) return false;
  return powerManager.holdWhileUsbPowered(gpio, nullptr, peekWhileUsbPowered);
}
#endif

// Enter deep sleep mode
#if FREEINK_DEVICE_PAPERS3
// The side button cuts chip power for an instant instead of reaching a GPIO,
// so a click while running looks like a cold boot. This flash record tells the
// two apart: it stays non-zero unless the last session ended in a clean sleep.
enum class RunState : uint8_t { Asleep = 0, Running = 1, Reading = 2 };

RunState loadRunState() {
  Preferences prefs;
  if (!prefs.begin("cprun", true)) return RunState::Asleep;
  const uint8_t raw = prefs.getUChar("state", 0);
  prefs.end();
  return raw <= static_cast<uint8_t>(RunState::Reading) ? static_cast<RunState>(raw) : RunState::Asleep;
}

// Returns false when the record could not be written; the next call retries.
bool noteRunState(const RunState state) {
  static uint8_t stored = 0xFF;
  if (stored == static_cast<uint8_t>(state)) return true;
  Preferences prefs;
  if (!prefs.begin("cprun", false)) return false;
  const bool written = prefs.putUChar("state", static_cast<uint8_t>(state)) != 0;
  prefs.end();
  if (written) stored = static_cast<uint8_t>(state);
  return written;
}

// Quick Resume and the transparent sleep screens draw over the page on screen.
// A click cuts power and loses the framebuffer, so paint the page again first.
// Outside a book the last screen is not recorded; Home stands in for it.
void repaintForClickSleep() {
  if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME &&
      SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::TRANSPARENT_CUSTOM &&
      SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
    return;
  }
  if (APP_STATE.lastSleepFromReader && !APP_STATE.openEpubPath.empty()) {
    // Cleared in RAM only while the reader opens, so another power cut or a
    // failed paint does not forget the book. The panel shows this page: refresh fast.
    const auto path = std::exchange(APP_STATE.openEpubPath, {});
    activityManager.goToReader(path, true);
    activityManager.requestUpdateAndWait();
    APP_STATE.openEpubPath = path;
  } else {
    activityManager.goHome();
    activityManager.requestUpdateAndWait();
    activityManager.requestUpdateAndWait();  // the first paint can leave the cover-loading popup up
  }
}
#endif

// What the settings file holds. Auto-rotate turns the screen without saving.
static uint8_t orientationOnCard = 0;

void enterDeepSleep(bool fromTimeout = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
#if FREEINK_DEVICE_PAPERS3
  noteRunState(RunState::Asleep);
#endif
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();
  // Waking reads the card, so it must have the way the screen is turned now.
  if (SETTINGS.orientation != orientationOnCard && SETTINGS.saveToFile()) orientationOnCard = SETTINGS.orientation;

  // Light off first: plugin delivery and Sync On Sleep below can hold the device
  // awake for a long time. SETTINGS.frontlightOn keeps the preference for wake.
  Frontlight.setOn(false);

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  // Stop Bluetooth before plugin delivery can start WiFi; a timeout defers delivery.
  deepSleepInProgress = true;
  bleCompanion.stop();
  const bool bluetoothStopped = bleturner::beforeSleep(2000);
  if (!bluetoothStopped) LOG_ERR("SLP", "Bluetooth did not stop; deferring sleep-event delivery");
  sleepJoinFailed = false;
  deliverSleepPluginEvents(bluetoothStopped);

  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();

  const bool canSaveSleepFrame = activityManager.goToSleep(fromTimeout);
#if FREEINK_DEVICE_PICCO
  lockpeek::keepLockScreen(renderer, canSaveSleepFrame);
#endif

  if (canSaveSleepFrame && isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  syncBookOnSleep(bluetoothStopped);

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#if FREEINK_DEVICE_PICCO
  // Drop EPD charge-pump rails before USB light sleep so the panel stays dark
  // and safe while charging.
  display.powerOffBetweenFrames();
  const bool wakeOnHeldButton = holdSleepWhileUsbPowered();
  if (wakeOnHeldButton) {
    // Instant in-place USB-C resume: RAM, SDMMC, touch, and panel init are all
    // still alive — skip the deep-sleep reboot cycle (~300 ms wake!).
    while (gpio.isPowerButtonPhysicallyPressed()) delay(3);
    delay(15);
    // Sync InputManager's edge state with the now-released power key so the
    // wake double-click can never look like a fresh sleep click on the first loop().
    gpio.update();
    gpio.update();
    deepSleepInProgress = false;
    allowSleepAt = millis() + 600;
    lastActivityTime = millis();
    mappedInputManager.resetPowerButtonInput();
    APP_STATE.showBootScreen = true;
    APP_STATE.saveToFile();
    if (Storage.exists(SLEEP_FRAME_FILE)) Storage.remove(SLEEP_FRAME_FILE);
    const bool restoreLightOn = slideSwitchOwnsLight()
                                    ? gpio.isToggleSwitchOn()
                                    : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
    Frontlight.setOn(restoreLightOn);
    bleturner::begin(pageturner::host, SETTINGS.ble);
    bleCompanion.begin();
    // Run our clean 22-frame wake waveform (old = ~fb) on the first resumed
    // frame so the 28 px black lock-screen border clears with zero ghosting.
    display.requestResync();
    if (APP_STATE.lastSleepFromReader && !APP_STATE.openEpubPath.empty()) {
      activityManager.goToReader(APP_STATE.openEpubPath, true);
    } else {
      activityManager.goHome();
    }
    return;
  }
#else
  const bool wakeOnHeldButton = false;
#endif

  halTiltSensor.deepSleep();
  display.deepSleep();
  Storage.prepareForDeepSleep();
  LOG_DBG("MAIN", "Entering deep sleep");

  powerManager.startDeepSleep(gpio, wakeOnHeldButton);
}

#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
#include <driver/rtc_io.h>
#include <ulp_common.h>
#endif

void setupDisplayAndFonts(bool seamless = false) {
#if !FREEINK_MCU_C3
  // C3 resolves its controller in HalGPIO::begin() before SPI claims the
  // display pins. X4 Pro skips that C3-only path, so probe here before
  // display.begin() selects and initializes its panel driver.
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    if (freeink::applyXteinkDisplayController()) {
      LOG_DBG("MAIN", "Panel controller: UltraChip UC81xx variant detected");
    }
  }
#endif

  display.begin(seamless);
  {
    uint8_t levels[4];
    display.imageGrayLevels(levels);
    setPanelGrayLevels(levels);
  }
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif  // OMIT_FONTS
#if CROSSPOINT_HIRES_UI_ICONS
  renderer.setHiResIcons(kHiResIcons, sizeof(kHiResIcons) / sizeof(kHiResIcons[0]));
#endif
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);

  sdFontSystem.begin(renderer, smallFontFamily, ui10FontFamily, ui12FontFamily);

  LOG_DBG("MAIN", "Fonts setup");
}

void setup() {
  BoardConfig::holdPowerRails();
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  // A deep-sleep wake is the power-off fallback (the Plus's only deep sleep),
  // woken by the expander's INT, which any key or the accelerometer can pull.
  // Unless the power key is held, sleep again now: before the rest of setup, so
  // a short press is still down, and without repeating the power-off pulses.
  if (BoardConfig::isMetalioEInk4Plus() && esp_reset_reason() == ESP_RST_DEEPSLEEP &&
      !freeink::metalioplus::powerKeyHeld()) {
    powerManager.sleepOnExpanderKey();
  }
#endif

  // Picco: sample power-button double-click / hold wake BEFORE gpio.begin(),
  // because beginTma525c() blocks ~300-600 ms resetting the touch controller
  // and would swallow the second tap of a crisp double-click!
  bool piccoWakeHeld = true;
#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
  // Always stop the ULP wake timer and hand GPIO2 cleanly back from RTC hold to
  // digital GPIO immediately on boot.
  {
    const auto pwrPin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power);
    ulp_timer_stop();
    if (pwrPin >= 0) {
      rtc_gpio_hold_dis(pwrPin);
      rtc_gpio_deinit(pwrPin);
      pinMode(pwrPin, INPUT_PULLUP);
    }
  }
  // If woken by ULP, the coprocessor already verified the double-click or hold
  // at 100 Hz during deep sleep — boot immediately with zero wait!
  // Fallback EXT1 path kept if ULP fallback was ever used.
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP && (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO ||
                                                  esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1)) {
    const int pwrPin = BoardConfig::ACTIVE.input.power;
    if (pwrPin >= 0) {
      pinMode(pwrPin, INPUT_PULLUP);
      const auto pwrDown = [pwrPin]() { return digitalRead(pwrPin) == LOW; };
      constexpr unsigned long PICCO_WAKE_HOLD_MS = 180;
      constexpr unsigned long PICCO_DOUBLE_TAP_WINDOW_MS = 400;
      const bool downAtEntry = pwrDown();
      if (downAtEntry) {
        const unsigned long checkStart = millis();
        while ((millis() - checkStart) < PICCO_WAKE_HOLD_MS && pwrDown()) {
          delay(2);
        }
      }
      if (downAtEntry && pwrDown()) {
        piccoWakeHeld = true;  // deliberate hold
      } else {
        // If Tap #1 was still down at setup() entry and just released, wait 2
        // consecutive HIGH samples (4 ms) to clear switch bounce. If Tap #1 had
        // ALREADY released during the ~46 ms ROM boot, skip the release wait so
        // an immediate fast Tap #2 is never swallowed!
        piccoWakeHeld = false;
        if (downAtEntry) {
          int highCount = 0;
          const unsigned long relStart = millis();
          while (highCount < 2 && (millis() - relStart) < 60) {
            if (!pwrDown()) {
              ++highCount;
            } else {
              highCount = 0;
            }
            delay(2);
          }
        }
        const unsigned long tapWindowStart = millis();
        int lowCount = 0;
        while ((millis() - tapWindowStart) < PICCO_DOUBLE_TAP_WINDOW_MS) {
          if (pwrDown()) {
            if (++lowCount >= 2) {
              piccoWakeHeld = true;
              break;
            }
          } else {
            lowCount = 0;
          }
          delay(2);
        }
      }
    }
  }
#endif

#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  HalSystem::begin();
  // checkPanic() clears the watchdog capture marker after a successful SD
  // dump, so retain the boot classification for the later activity route.
  const bool rebootedFromPanic = HalSystem::isRebootFromPanic();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  const bool suppressRestartPower = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_SUPPRESS_POWER) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootPayload = 0;

  const unsigned long tWakeDone = millis();
  // Picco: defer the ~190 ms TMA525C touch controller reset so it overlaps
  // completely with the first non-blocking e-ink wake waveform.
  gpio.begin();
  const unsigned long tGpioDone = millis();
  powerManager.begin();

  // Board TX-power ceiling. It can only be set once WiFi has started, so it is
  // applied on every STA/AP start rather than at each place that brings WiFi up.
  if (BoardConfig::ACTIVE.wifiMaxTxPower != 0) {
    const auto applyTxCap = [](arduino_event_id_t, arduino_event_info_t) {
      const esp_err_t err = esp_wifi_set_max_tx_power(static_cast<int8_t>(BoardConfig::ACTIVE.wifiMaxTxPower));
      if (err != ESP_OK) LOG_ERR("WIFI", "TX power cap failed: %d", err);
    };
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_AP_START);
  }
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  // The AP dropped the S31 for missing ACKs (802.11 reason 34) seconds after
  // joining and NTP replies went missing. Alongside the profile's 15 dBm TX cap:
  // no modem sleep from station start (the web server only turns it off once it
  // starts, after the NTP wait) and 802.11b/g/n only (the S31's 11ax runs on a
  // pre-release driver). Set before the station connects.
  WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t) {
        esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
        if (err != ESP_OK) LOG_ERR("WIFI", "Disabling power save failed: %d", err);
        err = esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
        if (err != ESP_OK) LOG_ERR("WIFI", "Limiting to 802.11b/g/n failed: %d", err);
      },
      ARDUINO_EVENT_WIFI_STA_START);
#endif

  const auto wakeupReason = gpio.getWakeupReason();
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
  constexpr unsigned long WAKE_HOLD_MS = PowerButtonInput::LONG_PRESS_MS;
  const bool wakeHoldVerified =
      wakeupReason != HalGPIO::WakeupReason::PowerButton || gpio.verifyPowerButtonWakeup(WAKE_HOLD_MS);
  // EEGO A4: require a deliberate hold on the lock screen to wake
  // (Picco's double-click / hold check ran at top of setup() before touch init).
  constexpr unsigned long EEGO_WAKE_HOLD_MS = 400;
  bool eegoWakeHeld = true;
  if (BoardConfig::isEegoA4() && wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    while (millis() < EEGO_WAKE_HOLD_MS && gpio.isPowerButtonPhysicallyPressed()) delay(5);
    eegoWakeHeld = gpio.isPowerButtonPhysicallyPressed();
  }

  // X4 Pro and X4 Classic both map BTN_UP to GPIO0 — an ESP32-S3 boot strap — so
  // gate recovery on the non-strap Down key (GPIO7) to avoid a stuck-in-recovery loop.
  const auto recoveryButton = (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? MappedInputManager::Button::Down
                                                                                     : MappedInputManager::Button::Up;
  // The Picco has no second app slot to flash into (partitions_picco.csv).
  const bool recoveryFirmwareMode = wakeupReason == HalGPIO::WakeupReason::PowerButton && !BoardConfig::isPaperMono() &&
                                    !BoardConfig::isPicco() && mappedInputManager.isPressed(recoveryButton);

  halTiltSensor.begin();
  halClock.begin();

#if FREEINK_DEVICE_X4 || FREEINK_DEVICE_X3
  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");
#else
  LOG_INF("MAIN", "Device: %s", BoardConfig::ACTIVE.name);
#endif

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }
  LOG_INF("WAKE", "boot timings: wake=%lu gpio=%lu sd=%lu ms", tWakeDone, tGpioDone, millis());

  HalSystem::checkPanic();

  APP_STATE.loadFromFile();
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const bool isPersistedSleepWake = isSleepWake && !APP_STATE.showBootScreen;

  if (recoveryFirmwareMode) {
    LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
            (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? "DOWN" : "UP");
  }

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  orientationOnCard = SETTINGS.orientation;
  // CrossPointSettings.h already defaults Picco's slideSwitchAction to
  // SLIDE_SWITCH_ROTATION_LOCK when the key is absent; never clobber an explicit
  // user selection of Frontlight on subsequent boots.
  // Re-apply orientation now that SETTINGS is loaded; handleSlideSwitch() below
  // synchronizes IMU auto-rotate with the persisted slideSwitchAction.
  if (SETTINGS.dictionaryName[0] == '\0') {
    std::vector<DictionaryEntry> dicts;
    DictionaryRegistry::discover(dicts);
    if (!dicts.empty()) {
      strncpy(SETTINGS.dictionaryName, dicts[0].name.c_str(), sizeof(SETTINGS.dictionaryName) - 1);
      SETTINGS.dictionaryName[sizeof(SETTINGS.dictionaryName) - 1] = '\0';
      SETTINGS.saveToFile();
      LOG_INF("DICT", "Auto-selected dictionary: %s", SETTINGS.dictionaryName);
    }
  }
  // Push the saved timezone's POSIX rule into the clock (migrating the legacy
  // UTC-offset setting on first boot after the update).
  timezones::applyToClock();
  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  OPDS_TOKENS.loadFromFile();
  LCP_PASSPHRASES.loadFromFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Seed the system clock from the battery-backed RTC: on RTC boards it is the
  // only real clock across power-off, and time() is what plugin event
  // timestamps, TLS and file dates read. Placed before trustedtime::init(),
  // whose floor restore vetoes a lagging RTC and restores the floor instead.
  struct tm rtcLocal;
  if (halClock.localTime(rtcLocal)) {
    // localTime() renders the RTC's UTC epoch under the TZ rule applied above,
    // so mktime() inverts it exactly (tm_isdst included).
    trustedtime::adopt(static_cast<int64_t>(mktime(&rtcLocal)));
    LOG_INF("CLK", "RTC clock read: %04d-%02d-%02d %02d:%02d", rtcLocal.tm_year + 1900, rtcLocal.tm_mon + 1,
            rtcLocal.tm_mday, rtcLocal.tm_hour, rtcLocal.tm_min);
  }
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init();
  bool singleClickWake = false;
#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
  singleClickWake = HalPowerManager::consumeSingleClickWake();
#endif
  if (!singleClickWake) {
    bleturner::begin(pageturner::host, SETTINGS.ble);
    // Not after a panic: a fault in the radio start must not repeat on every boot.
    if (!rebootedFromPanic && !recoveryFirmwareMode) bleCompanion.begin();
  }

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      // With Short Power Button Press = Sleep, a single click wakes on any
      // device; otherwise the button must remain held for a long press.
      // Picco: plugging in USB pulses the wake line; power on, as stock does.
      if (BoardConfig::isPicco() && !piccoWakeHeld) {
        LOG_DBG("MAIN", "Picco power-button wake: no double-click or hold, sleeping");
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
      // Picco already verified double-click/hold via piccoWakeHeld (ULP-FSM on
      // battery, GPIO check on USB); skip the generic single-hold gate so changing
      // shortPwrBtn away from SLEEP never rejects a valid Picco ULP wake.
      if (!BoardConfig::isPicco() && !wakeHoldVerified &&
          SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP) {
        LOG_DBG("MAIN", "Power-button wake not held for %lu ms, sleeping", WAKE_HOLD_MS);
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
      if (!BoardConfig::isPicco() && !eegoWakeHeld && SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP) {
        LOG_DBG("MAIN", "Power-button wake released before %lu ms, sleeping", EEGO_WAKE_HOLD_MS);
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_PICCO || FREEINK_DEVICE_WS397 || FREEINK_DEVICE_PAPERS3
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono and PaperS3 have no
      // armable GPIO wake (the button is behind the PMIC or power latch).
      // Metalio also needs native USB available
      // after a USB-powered boot, as does the Picco. EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. The Waveshare 3.97 reads the same way (its
      // USB detect is a PMIC register, and charge termination reads as "no USB").
      // Sleeping any of these here would strand the device in a USB-replug boot
      // loop (or sleep right after a flash).
      break;
#else
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Restore the light only after accepting the wake, so rejected wakes stay dark.
  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; silent maintenance
  // reboots replay the live state captured at restart, so they neither go dark
  // nor light up against the user's wake preference. A slide switch bound to
  // the light decides it from its position instead.
  const bool restoreLightOn = isSilentReboot ? silentRebootLightOn
                              : slideSwitchOwnsLight()
                                  ? gpio.isToggleSwitchOn()
                                  : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn && !singleClickWake);
  // No light to toggle: drop the action so single clicks do not wait for a double click.
  if (!Frontlight.present() && SETTINGS.doublePwrBtn == CrossPointSettings::PWR_FRONTLIGHT) {
    SETTINGS.doublePwrBtn = CrossPointSettings::IGNORE;
  }

  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Apply a switch moved during sleep before the first paint, so the wake
  // screen does not draw in the old night mode and then repaint.
  handleSlideSwitch();

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool cleanInitialHome = false;

  setupDisplayAndFonts(resume != BootResume::Splash);

#if FREEINK_DEVICE_PAPERS3
  // A power-on that follows a running session is a button click: show the
  // sleep screen and power off, since the button cannot be read while running.
  // Power lost mid-session reads the same and costs one extra click. The record
  // is cleared first: if that write fails, boot normally instead of sleeping on
  // every power-on.
  if (const RunState lastRun = loadRunState(); lastRun != RunState::Asleep && esp_reset_reason() == ESP_RST_POWERON &&
                                               !recoveryFirmwareMode && noteRunState(RunState::Asleep)) {
    LOG_INF("MAIN", "Power button clicked while running, sleeping");
    APP_STATE.lastSleepFromReader = lastRun == RunState::Reading;
    // The power cut skipped the reader's exit, which clears this load guard.
    // A saved path means the book did open.
    if (APP_STATE.lastSleepFromReader && !APP_STATE.openEpubPath.empty()) APP_STATE.readerActivityLoadCount = 0;
    APP_STATE.saveToFile();
    repaintForClickSleep();
    bleturner::beforeSleep(2000);
    activityManager.goToSleep(false);
    display.deepSleep();
    Storage.prepareForDeepSleep();
    powerManager.startDeepSleep(gpio);
  }
#endif

#if FREEINK_DEVICE_PICCO
  if (singleClickWake) {
    Frontlight.setOn(false);  // the slide switch may have just turned it on
    if (!lockpeek::show(renderer)) {
      halTiltSensor.deepSleep();
      display.deepSleep();
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
    }
    // Double-clicked or held: finish waking. Let go first, or the release reads as a click to sleep.
    while (gpio.isPowerButtonPhysicallyPressed()) delay(3);
    display.requestResync();
    Frontlight.setOn(slideSwitchOwnsLight() ? gpio.isToggleSwitchOn() : restoreLightOn);
    bleturner::begin(pageturner::host, SETTINGS.ble);
    bleCompanion.begin();
  }
#endif

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        } else {
          // The sleep image is still on the glass; drivers that track the
          // glass draw the first frame from it instead of from white. Quick
          // Resume leaves it in night polarity.
          display.setInverted(SETTINGS.screenInverted != 0);
          display.setGlassFrame(display.getFrameBuffer());
        }
      } else {
        // With the fading fix the X3 wake refresh is not promoted to HALF, and
        // controller RAM is white; clean the retained sleep image on the first Home paint.
        cleanInitialHome = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
#if FREEINK_DEVICE_EEGO_A4
      // The A4 splash logo otherwise shows through the first Home selection.
      cleanInitialHome = BoardConfig::isEegoA4();
#endif
      break;
  }

  // Output polarity is resolved per render by ActivityManager (night mode
  // inverts only the reading surfaces), so nothing to restore here.

  const bool isSharedBackPower = (BoardConfig::ACTIVE.input.back == BoardConfig::ACTIVE.input.power &&
                                  BoardConfig::ACTIVE.input.back != BoardConfig::PIN_UNASSIGNED);
  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (rebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_JOIN_NETWORK) {
    // Rebooted on the way *into* File Transfer > Join Network for a fresh heap;
    // resume that flow directly instead of landing on home.
    activityManager.goToJoinNetwork();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Back out of the WiFi rows and the user is where they left off, not on Home.
    activityManager.goToSettings(SettingsSection::Network);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_ARTICLES) {
    activityManager.goToArticles();
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             (!isSharedBackPower && mappedInputManager.isPressed(MappedInputManager::Button::Back)) ||
             APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome(HomeMenuItem::NONE, cleanInitialHome);
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
  }

  if (resume == BootResume::Silent) {
    // Wait for the first paint before dispatching input. A boot-time
    // confirm edge could otherwise open the most recent book before Home is visible.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  mappedInputManager.beginPowerInput(!isSilentReboot || suppressRestartPower, mappedInputManager.isPowerHeld());
  allowSleepAt = millis() + (isSilentReboot ? 0 : 2000);
}

#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
// `end` must be a terminator or point into a terminated buffer: strtol stops at
// the first non-digit, so a token ending at whitespace or '\0' is read bounded.
static bool parseSerialNumber(const char* start, const char* end, long& value) {
  char* next;
  errno = 0;
  value = strtol(start, &next, 10);
  return next != start && next == end && errno != ERANGE && value >= 0;
}

// Takes the next whitespace-separated token out of [cursor, end), leaving cursor
// just after it. The view is empty once only whitespace is left.
static std::string_view nextSerialToken(const char*& cursor, const char* end) {
  while (cursor < end && isspace(static_cast<unsigned char>(*cursor))) ++cursor;
  const char* start = cursor;
  while (cursor < end && !isspace(static_cast<unsigned char>(*cursor))) ++cursor;
  return {start, static_cast<size_t>(cursor - start)};
}

// Parses a whole token as a 0..1 fraction, in decimal or scientific notation.
// NaN and infinity parse but fail the range test, so they are rejected too.
static bool parseSerialFraction(const std::string_view token, float& value) {
  return tryParseNumber(token, value) && value >= 0.0f && value <= 1.0f;
}
#endif

// Tells the phone companion which book is in front, or was last read.
static void updateCompanionBook() {
  static unsigned long lastUpdateMs = 0;
  if (!bleCompanion.isActive() || millis() - lastUpdateMs < 2000) return;
  lastUpdateMs = millis();

  const auto& books = RECENT_BOOKS.getBooks();
  if (books.empty()) return;
  const RecentBook* book = &books.front();
  for (const auto& candidate : books) {
    if (candidate.path == APP_STATE.openEpubPath) book = &candidate;
  }

  static std::string progressPath;
  static float progress = 0.0f;
  if (progressPath != book->path) {
    progressPath = book->path;
    progress = 0.0f;
  }
  if (activityManager.isReaderActivity()) {
    // The reader's position changes on the render task.
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) {
      const ScreenshotInfo info = activityManager.getScreenshotInfo();
      if (info.readerType != ScreenshotInfo::ReaderType::None) progress = info.progressPercent / 100.0f;
    }
  }
  bleCompanion.setCurrentBook(book->title, book->author, progress);
}

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  mappedInputManager.update();

  // Bluetooth page turner, before the USB drive's early return: a card handed to USB stops the radio
  // before anything else.
  bleturner::Scene scene{};
  // Home counts only for builds whose radio may start there (the S3 profile, RadioPolicy.h).
  const bool homeShown = activityManager.isForegroundHomeShown();
  const bool remoteContext = activityManager.isRemoteReaderContext();
  scene.where = remoteContext ? bleturner::Where::Reader
                : homeShown   ? bleturner::Where::Home
                              : bleturner::Where::Elsewhere;
  scene.visit = activityManager.visit();
  scene.pageShown = homeShown || remoteContext;
  scene.storageBusy = activityManager.requiresExclusiveStorageLoop();
  scene.wifiOn = WiFi.getMode() != WIFI_MODE_NULL;
  bool remoteActed = bleturner::tick(scene);
  updateCompanionBook();
  bleCompanion.poll(scene.storageBusy || scene.wifiOn);

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || remoteActed) {
      lastInputTime = millis();
    }
    idleDisplayWhileAwake();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  // After the exclusive-storage return: it saves settings to the SD card.
  handleSlideSwitch();
  const bool turns = activityManager.isReaderActivity() || activityManager.followsRotation();
  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity(),
                       activityManager.followsRotation());
  uint8_t autoOrient = 0;
  if (turns && halTiltSensor.consumeAutoRotateOrientation(autoOrient)) {
    // Boost back to 240 MHz immediately so chapter reflow + render runs at full speed
    // instead of at 80 MHz idle power-saving clock.
    powerManager.setPowerSaving(false);
    lastActivityTime = millis();
    SETTINGS.orientation = autoOrient;
  }

  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }

  renderer.setFadingFix(SETTINGS.fadingFix && CrossPointSettings::fadingFixSupported());

#if FREEINK_DEVICE_PAPERS3
  noteRunState(activityManager.isReaderActivity() ? RunState::Reading : RunState::Running);
#endif

  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
      } else if (cmd.startsWith("KEY ")) {
        // CMD:KEY CONFIRM|BACK|HOME|NEXT|PREV: one click, as from a page turner.
        String key = cmd.substring(4);
        key.trim();
        key.toUpperCase();
        const RemoteButton button = key == "CONFIRM" ? RemoteButton::Confirm
                                    : key == "BACK"  ? RemoteButton::Back
                                    : key == "HOME"  ? RemoteButton::Home
                                    : key == "NEXT"  ? RemoteButton::Next
                                    : key == "PREV"  ? RemoteButton::Previous
                                                     : RemoteButton::None;
        const bool accepted = mappedInputManager.injectRemoteClick(button);
        remoteActed |= accepted;
        logSerial.print(accepted ? "KEY_OK\n" : "KEY_ERR\n");
      } else if (cmd == "USB") {
        // CMD:USB: open USB Drive so the host can mount the card. Ejecting returns Home.
        logSerial.print("USB_OK\n");
        logSerial.flush();
        activityManager.goToUsbDrive();
      } else if (cmd == "LIGHT" || cmd.startsWith("LIGHT ")) {
        // CMD:LIGHT percent: frontlight brightness, 0 = off. Not saved.
        long percent;
        if (Frontlight.present() && parseSerialNumber(cmd.c_str() + 5, cmd.c_str() + cmd.length(), percent) &&
            percent <= 100) {
          if (percent > 0) Frontlight.setBrightness(static_cast<uint8_t>(percent));
          Frontlight.setOn(percent > 0);
          logSerial.print("LIGHT_OK\n");
        } else {
          logSerial.print("LIGHT_ERR\n");
        }
      } else if (cmd == "TAP" || cmd.startsWith("TAP ")) {
        // CMD:TAP fx fy [ms]: touch at a fraction (0..1) of the screen as it is shown, from the
        // top left, held ms milliseconds (default: lifted on the next loop pass).
        float fx = -1.0f;
        float fy = -1.0f;
        long holdMs = 0;
        const char* cursor = cmd.c_str() + 3;
        const char* const end = cmd.c_str() + cmd.length();
        const std::string_view xToken = nextSerialToken(cursor, end);
        const std::string_view yToken = nextSerialToken(cursor, end);
        const std::string_view holdToken = nextSerialToken(cursor, end);
        const std::string_view extraToken = nextSerialToken(cursor, end);
        if (extraToken.empty() && parseSerialFraction(xToken, fx) && parseSerialFraction(yToken, fy) &&
            (holdToken.empty() || parseSerialNumber(holdToken.data(), holdToken.data() + holdToken.size(), holdMs))) {
          // Inverse of GfxRenderer::tapToLogical's orientation mapping.
          float nx = fx;
          float ny = fy;
          switch (renderer.getOrientation()) {
            case GfxRenderer::Portrait:
              nx = fy;
              ny = 1.0f - fx;
              break;
            case GfxRenderer::PortraitInverted:
              nx = 1.0f - fy;
              ny = fx;
              break;
            case GfxRenderer::LandscapeClockwise:
              nx = 1.0f - fx;
              ny = 1.0f - fy;
              break;
            default:
              break;
          }
          logSerial.print(gpio.injectTap(nx, ny, holdMs) ? "TAP_OK\n" : "TAP_ERR\n");
        } else {
          logSerial.print("TAP_ERR\n");
        }
      } else if (cmd.startsWith("WIFI:")) {
        const String rest = cmd.substring(5);
        const int sep = rest.indexOf(':');
        if (sep < 0) {
          LOG_ERR("DEBUGHOOK", "Usage: CMD:WIFI:<ssid>:<password>");
        } else {
          const String ssid = rest.substring(0, sep);
          const String password = rest.substring(sep + 1);
          LOG_INF("DEBUGHOOK", "Connecting to WiFi SSID '%s'", ssid.c_str());
          powerManager.setPowerSaving(false);  // avoid WiFi init during clock-scaled low-power mode
          WiFi.mode(WIFI_STA);
          WiFi.begin(ssid.c_str(), password.c_str());
          debugWifiConnecting = true;
          debugWifiStartedAt = millis();
        }
#endif
      }
#if CROSSPOINT_GRAY16_TUNING
      else {
        handleGray16Command(cmd);
      }
#endif
    }
  }

  // Debug hook: poll WiFi connection state and start the web server once
  // joined, then pump handleClient() every loop tick.
  if (debugWifiConnecting) {
    if (WiFi.status() == WL_CONNECTED) {
      debugWifiConnecting = false;
      LOG_INF("DEBUGHOOK", "WiFi connected, IP=%s", WiFi.localIP().toString().c_str());
      debugWebServer.reset(new CrossPointWebServer());
      debugWebServer->begin(renderer);
      LOG_INF("DEBUGHOOK", "Web server running: %d", debugWebServer->isRunning());
    } else if (millis() - debugWifiStartedAt > kWifiDebugConnectTimeoutMs) {
      // Invalid credentials must not hold the device awake indefinitely.
      debugWifiConnecting = false;
      WiFi.mode(WIFI_OFF);
      LOG_ERR("DEBUGHOOK", "WiFi connect timed out after %lu ms", kWifiDebugConnectTimeoutMs);
    } else {
      static unsigned long lastWifiLog = 0;
      if (millis() - lastWifiLog > 2000) {
        lastWifiLog = millis();
        LOG_DBG("DEBUGHOOK", "WiFi status: %d", WiFi.status());
      }
    }
  }
  if (debugWebServer && debugWebServer->isRunning()) {
    // Mirror CrossPointWebServerActivity::loop()'s watchdog-safe burst
    // handling so this debug hook doesn't trip the watchdog on its own.
    resetTaskWatchdogIfSubscribed();
    for (int i = 0; i < 500 && debugWebServer->isRunning(); i++) {
      debugWebServer->handleClient();
      if ((i & 0x1F) == 0x1F) resetTaskWatchdogIfSubscribed();
      if ((i & 0x3F) == 0x3F) yield();
    }
  }

  // Check for any user activity (button press or release) or active background work
  if (lastActivityTime == 0) lastActivityTime = millis();
  const bool userInput = gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() ||
                         halTiltSensor.hadActivity() || remoteActed || mappedInputManager.hasRemoteClick();
  if (userInput) lastInputTime = millis();
  idleDisplayWhileAwake();
  if (userInput || activityManager.preventAutoSleep() || debugWifiConnecting ||
      (debugWebServer && debugWebServer->isRunning())) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    mappedInputManager.resetPowerButtonInput();
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      mappedInputManager.consumePowerGesture();
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    mappedInputManager.resetPowerButtonInput();
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  if (mappedInputManager.wasPowerReleaseConsumed()) {
    mappedInputManager.resetPowerButtonInput();
    if (!mappedInputManager.powerSleepRequested()) return;
  }

  if (loopStartTime < allowSleepAt && (BoardConfig::isPaperMono() || BoardConfig::isPicco())) {
    // Drop residual wake-click edges during the brief post-wake guard window.
    mappedInputManager.resetPowerButtonInput();
  } else if (mappedInputManager.powerSleepClick()) {
    enterDeepSleep();
    return;
  }
  const bool powerDoubleClickEnabled =
      CrossPointSettings::hasPowerDoubleClick() && SETTINGS.doublePwrBtn != CrossPointSettings::IGNORE;

#if defined(CROSSPOINT_NO_AUTO_SLEEP) && CROSSPOINT_NO_AUTO_SLEEP
  // CROSSPOINT_NO_AUTO_SLEEP=1 keeps the device awake on a test bench; the power key still sleeps it.
  const unsigned long sleepTimeoutMs = 0;
#else
  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
#endif
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // With a double-click action and SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated above instead
  // of sleeping on button-down.
  const bool awaitingClickWindow = powerDoubleClickEnabled &&
                                   SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                   gpio.getPowerButtonHeldTime() <= PowerButtonClickInput::MAX_CLICK_HOLD_MS;

  if (!awaitingClickWindow && millis() >= allowSleepAt && mappedInputManager.powerSleepRequested()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    LOG_DBG("MAIN", "Power button held %lums, sleeping", gpio.getPowerButtonHeldTime());
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // A completed long hold stays consumed even when sleep is temporarily blocked.
  if (mappedInputManager.wasPowerReleaseConsumed()) return;

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the default Ignore action, retain the normal
  // power-button meaning and shut down; explicit alternate bindings still win.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      loopStartTime >= allowSleepAt && mappedInputManager.wasPowerSingleClick()) {
    enterDeepSleep();
    return;
  }
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlight();
  }
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
       mappedInputManager.wasPowerSingleClick())) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead.
  if (gpio.wasUsbStateChanged() && !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }

  // Global two-finger gestures ->
  //   - Vertical drag: live frontlight brightness up/down (zero e-ink refresh)
  //   - Double-tap: toggle frontlight on/off (restores last saved brightness)
  // Works in every orientation (Portrait, Inverted, Landscape) and suppresses
  // stray single-finger taps underneath.
  if (Frontlight.present()) {
    static bool twoFingerActive = false;
    static bool twoFingerAdjusted = false;
    static int twoFingerAnchorY = 0;
    static int twoFingerStartBrightness = 0;
    static int twoFingerLastBrightness = 0;
    static unsigned long twoFingerDownMs = 0;
    static unsigned long lastTwoFingerTapMs = 0;

    int tfX = 0;
    int tfY = 0;
    if (mappedInputManager.getScreenTwoFingerCenter(tfX, tfY)) {
      // Suppress underlying single-finger tap/page-turn on any 2-finger contact
      // so quick 2-finger taps or drags never turn a page underneath.
      gpio.suppressTouchContact();
      if (!twoFingerActive) {
        twoFingerActive = true;
        twoFingerAdjusted = false;
        twoFingerAnchorY = tfY;
        twoFingerDownMs = millis();
        twoFingerStartBrightness = Frontlight.isOn() ? static_cast<int>(SETTINGS.frontlightBrightness) : 0;
        twoFingerLastBrightness = twoFingerStartBrightness;
      } else {
        const int dy = twoFingerAnchorY - tfY;  // positive = dragging UP
        constexpr int kDeadzonePx = 14;
        if (twoFingerAdjusted || std::abs(dy) >= kDeadzonePx) {
          twoFingerAdjusted = true;
          lastActivityTime = millis();
          const int spanPx = std::max(160, (renderer.getScreenHeight() * 55) / 100);
          const int effectiveDy = dy > 0 ? (dy - kDeadzonePx) : (dy + kDeadzonePx);
          const int rawTarget = twoFingerStartBrightness + (effectiveDy * 100) / spanPx;
          const int clamped = std::clamp(rawTarget, 0, 100);
          const int stepped = (clamped == 0 || clamped == 100) ? clamped : ((clamped + 1) / 2) * 2;
          if (stepped != twoFingerLastBrightness) {
            twoFingerLastBrightness = stepped;
            const bool switchOwned = slideSwitchOwnsLight();
            if (switchOwned) {
              // When the slide switch owns frontlight on/off, adjust stored
              // brightness only without overriding the physical switch state.
              const uint8_t level = static_cast<uint8_t>(std::max(1, stepped));
              Frontlight.setBrightness(level);
            } else if (stepped == 0) {
              Frontlight.setOn(false);
            } else {
              if (!Frontlight.isOn()) Frontlight.setOn(true);
              Frontlight.setBrightness(static_cast<uint8_t>(stepped));
            }
          }
        }
      }
      return;  // Don't pass two-finger gestures to the active UI
    } else if (twoFingerActive) {
      twoFingerActive = false;
      if (twoFingerAdjusted) {
        twoFingerAdjusted = false;
        lastTwoFingerTapMs = 0;
        const bool switchOwned = slideSwitchOwnsLight();
        bool changed = false;
        const uint8_t savedBrightness =
            static_cast<uint8_t>(switchOwned ? std::max(1, twoFingerLastBrightness) : twoFingerLastBrightness);
        if (savedBrightness > 0 && SETTINGS.frontlightBrightness != savedBrightness) {
          SETTINGS.frontlightBrightness = savedBrightness;
          changed = true;
        }
        if (!switchOwned) {
          const uint8_t wantOn = Frontlight.isOn() ? 1 : 0;
          if (SETTINGS.frontlightOn != wantOn) {
            SETTINGS.frontlightOn = wantOn;
            changed = true;
          }
        }
        if (changed) SETTINGS.saveToFile();
        LOG_INF("LIGHT", "Two-finger brightness -> %d%% (%s)", twoFingerLastBrightness,
                Frontlight.isOn() ? "on" : "off");
      } else {
        const unsigned long now = millis();
        constexpr unsigned long kMaxTapHoldMs = 340;
        constexpr unsigned long kDoubleTapWindowMs = 480;
        if ((now - twoFingerDownMs) <= kMaxTapHoldMs) {
          if (lastTwoFingerTapMs != 0 && (now - lastTwoFingerTapMs) <= kDoubleTapWindowMs) {
            lastTwoFingerTapMs = 0;
            lastActivityTime = now;
            toggleFrontlight();
          } else {
            lastTwoFingerTapMs = now;
          }
        } else {
          lastTwoFingerTapMs = 0;
        }
      }
    }
  }

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;

  // Power down warm EPD charge-pump rails once idle for 1.8 s (keeps rapid page
  // turns ~240 ms faster while protecting the panel and saving battery).
  // Track EPD rail state independently of lastActivityTime (which shifts on
  // activityDuration and is held on preventAutoSleep screens) and acquire
  // RenderLock(Try) so we never race the render task on SPI.
  static unsigned long lastDisplayActivityMs = millis();
  static bool epdRailsOff = false;
  if (gpio.rawInputActive() || RenderLock::peek()) {
    lastDisplayActivityMs = millis();
    epdRailsOff = false;
  }
  constexpr unsigned long kPanelIdlePowerOffMs = 1800;
  if (!epdRailsOff && (millis() - lastDisplayActivityMs) >= kPanelIdlePowerOffMs) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) {
      display.powerOffBetweenFrames();
      epdRailsOff = true;
    }
  }
  // Time blocked in the activity (e.g. a synchronous download) is not idle
  // time, so it is not counted toward auto-sleep.
  lastActivityTime += activityDuration;

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS && !pageturner::holdsCpu.load()) {
      // If we've been inactive for a while, lower CPU frequency and — on Picco
      // battery reading once EPD rails are off — enter true ESP32-S3 light sleep
      // (~1-2 mA vs ~35 mA!) woken in <1 ms by touch INT, any key, or switch!
      powerManager.setPowerSaving(true);
#if FREEINK_DEVICE_PICCO && !defined(SIMULATOR)
      // A manual light sleep would drop the companion's advertising or link.
      if (epdRailsOff && !RenderLock::peek() && !gpio.isUsbConnected() && WiFi.getMode() == WIFI_MODE_NULL &&
          !bleCompanion.isActive() && !activityManager.preventAutoSleep() &&
          !halTiltSensor.isAutoRotateTransitioning() && (millis() - lastDisplayActivityMs) >= 2000) {
        const uint32_t sleepSliceMs = ((activityManager.isReaderActivity() || activityManager.followsRotation()) &&
                                       halTiltSensor.isAutoRotateEnabled())
                                          ? 220
                                          : 450;
        powerManager.lightSleepIdle(gpio, sleepSliceMs);
      } else
#endif
      {
        const unsigned long idleStart = millis();
        while (millis() - idleStart < 50) {
          delay(10);
          if (gpio.rawInputActive() || gpio.consumeTouchEdge()) break;
        }
      }
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}
