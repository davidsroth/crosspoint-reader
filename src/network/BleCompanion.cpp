#include "BleCompanion.h"

#if BLE_COMPANION_ENABLED

#include <Arduino.h>
#include <ArduinoJson.h>
#include <BlePageTurner.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <Logging.h>
#include <NimBLEDevice.h>
#include <TrustedTime.h>
#include <WiFi.h>
#include <esp_bt.h>
#include <esp_wifi.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>

#include "CrossPointSettings.h"
#include "util/HomeWeather.h"

extern HalGPIO gpio;

namespace {

constexpr char kDeviceName[] = "Picco Reader";
constexpr char kServiceUuid[] = "7e4a0001-6c5f-4b92-a311-504943434f01";
constexpr char kRxUuid[] = "7e4a0002-6c5f-4b92-a311-504943434f01";
constexpr char kTxUuid[] = "7e4a0003-6c5f-4b92-a311-504943434f01";
constexpr char kStatusUuid[] = "7e4a0004-6c5f-4b92-a311-504943434f01";

constexpr uint16_t kPreferredMtu = 517;
constexpr size_t kHeaderBytes = 6;
constexpr size_t kMinChunkPayload = 14;
constexpr size_t kMaxMessageBytes = 32 * 1024;
constexpr uint16_t kMaxTxChunks = 512;
// Inbound is bounded by bytes. The chunk cap is what a full message needs at the default ATT
// MTU, so a browser limited to 20-byte writes can still deliver a long answer.
constexpr uint16_t kMaxRxChunks = kMaxMessageBytes / kMinChunkPayload + 1;
constexpr size_t kMaxQueuedMessages = 24;
constexpr size_t kMaxQueuedBytes = 3 * kMaxMessageBytes;
constexpr size_t kMaxAskEvents = 24;
constexpr size_t kMaxKeyboardEvents = 4;

constexpr uint32_t kBootDelayMs = 1500;  // let the first page and input come up first
// Advertising blocks light sleep, so it stops when no phone shows up for this long.
constexpr uint32_t kAdvertiseWindowMs = 5 * 60 * 1000;
constexpr uint32_t kStartRetryMs = 30000;
constexpr size_t kStartFreeBytes = 72 * 1024;
constexpr size_t kStartLargestBlock = 24 * 1024;
constexpr uint32_t kStatusRefreshMs = 60000;
constexpr int64_t kMinEpoch = 1700000000LL;
constexpr int64_t kMaxEpoch = 4102444800LL;  // 2100-01-01
constexpr int64_t kMaxClockLeadSecs = 31536000LL;

// Held over start, stop and send, so yieldRadio() cannot pull the stack from under them.
// NimBLE callbacks must never take it: deinit() waits for the host task.
std::recursive_mutex lifecycleMutex;
std::atomic<bool> running{false};
std::atomic<bool> wanted{false};
bool idleOff = false;
uint32_t windowStartMs = 0;
uint32_t startNotBeforeMs = 0;

NimBLEServer* server = nullptr;
NimBLECharacteristic* txChar = nullptr;
NimBLECharacteristic* statusChar = nullptr;
std::atomic<uint16_t> connHandle{BLE_HS_CONN_HANDLE_NONE};
std::atomic<bool> subscribed{false};

// Shared with the NimBLE host task.
std::mutex rxMutex;
std::string partial;
uint16_t partialMsgId = 0;
uint16_t partialTotal = 0;
uint16_t partialNext = 0;
std::deque<std::string> rxQueue;
size_t rxQueuedBytes = 0;

// Main loop only.
std::deque<BleAskEvent> askEvents;
std::deque<BleKeyboardEvent> keyboardEvents;
std::string bookTitle;
std::string bookAuthor;
float bookProgress = 0.0f;
bool statusDirty = true;
uint32_t statusRefreshedMs = 0;
uint16_t txMsgId = 0;
uint32_t requestCounter = 0;
bool weatherUpdated = false;

std::string utf8Truncate(const std::string& s, size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  size_t end = maxBytes;
  while (end > 0 && (static_cast<uint8_t>(s[end]) & 0xC0) == 0x80) --end;
  return s.substr(0, end);
}

void resetPartialLocked() {
  partialTotal = 0;
  partialNext = 0;
  std::string().swap(partial);
}

void clearRx() {
  std::lock_guard<std::mutex> lock(rxMutex);
  resetPartialLocked();
  rxQueue.clear();
  rxQueuedBytes = 0;
}

void ingestChunk(const uint8_t* data, const size_t len) {
  if (len <= kHeaderBytes) return;
  const uint16_t msgId = static_cast<uint16_t>(data[0] | (data[1] << 8));
  const uint16_t seq = static_cast<uint16_t>(data[2] | (data[3] << 8));
  const uint16_t total = static_cast<uint16_t>(data[4] | (data[5] << 8));
  const size_t n = len - kHeaderBytes;

  std::lock_guard<std::mutex> lock(rxMutex);
  if (seq == 0) {
    resetPartialLocked();
    if (msgId == 0 || total == 0 || total > kMaxRxChunks) return;
    partialMsgId = msgId;
    partialTotal = total;
  }
  if (partialTotal == 0 || msgId != partialMsgId || total != partialTotal || seq != partialNext ||
      partial.size() + n > kMaxMessageBytes) {
    resetPartialLocked();
    return;
  }
  partial.append(reinterpret_cast<const char*>(data + kHeaderBytes), n);
  if (++partialNext < partialTotal) return;

  while (!rxQueue.empty() &&
         (rxQueue.size() >= kMaxQueuedMessages || rxQueuedBytes + partial.size() > kMaxQueuedBytes)) {
    rxQueuedBytes -= rxQueue.front().size();
    rxQueue.pop_front();
  }
  rxQueuedBytes += partial.size();
  rxQueue.push_back(std::move(partial));
  resetPartialLocked();
}

class ServerCallbacks final : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& connInfo) override {
    subscribed.store(false);
    connHandle.store(connInfo.getConnHandle());
    LOG_INF("COMP", "Phone connected");
  }

  void onDisconnect(NimBLEServer*, NimBLEConnInfo& connInfo, int reason) override {
    if (connInfo.getConnHandle() != connHandle.load()) return;
    subscribed.store(false);
    connHandle.store(BLE_HS_CONN_HANDLE_NONE);
    std::lock_guard<std::mutex> lock(rxMutex);
    resetPartialLocked();
    LOG_INF("COMP", "Phone disconnected (reason %d)", reason);
  }

  void onMTUChange(uint16_t mtu, NimBLEConnInfo&) override { LOG_INF("COMP", "ATT MTU %u", mtu); }
};

class RxCallbacks final : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo& connInfo) override {
    if (connInfo.getConnHandle() != connHandle.load()) return;
    const NimBLEAttValue value = characteristic->getValue();
    ingestChunk(value.data(), value.length());
  }
};

class TxCallbacks final : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo& connInfo, uint16_t subValue) override {
    if (connInfo.getConnHandle() != connHandle.load()) return;
    subscribed.store((subValue & 1) != 0);
  }
};

ServerCallbacks serverCallbacks;
RxCallbacks rxCallbacks;
TxCallbacks txCallbacks;

bool pageTurnerOwnsRadio() {
  if (SETTINGS.ble.enabled) return true;
  const bleturner::Status st = bleturner::status();
  return st.running || st.starting || st.stopping;
}

void forgetStack() {
  running.store(false);
  subscribed.store(false);
  connHandle.store(BLE_HS_CONN_HANDLE_NONE);
  server = nullptr;
  txChar = nullptr;
  statusChar = nullptr;
  clearRx();
}

// The page turner's host deinitializes a stack it did not start; our objects go with it.
bool stackIsOurs() { return NimBLEDevice::isInitialized() && NimBLEDevice::getServer() == server; }

void stopRadioLocked() {
  if (!running.load()) return;
  if (stackIsOurs()) {
    server->advertiseOnDisconnect(false);
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (adv && adv->isAdvertising()) {
      adv->stop();
    }
    const uint16_t handle = connHandle.load();
    if (handle != BLE_HS_CONN_HANDLE_NONE) {
      server->disconnect(handle);
      for (int i = 0; i < 20 && server->getConnectedCount() > 0; ++i) vTaskDelay(pdMS_TO_TICKS(10));
    }
    // Let Core 0's NimBLE host_task drain the ble_hs_timer event queued by
    // ble_gap_slave_reset_state() during adv->stop(); calling deinit() immediately
    // zeroes ble_hs_timer.ev.fn while it is still queued in g_eventq_dflt -> PC=0 crash.
    vTaskDelay(pdMS_TO_TICKS(60));
    if (!NimBLEDevice::deinit(true)) LOG_ERR("COMP", "NimBLE deinit failed");
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  forgetStack();
  LOG_INF("COMP", "Radio stopped");
}

bool buildServer() {
  server = NimBLEDevice::createServer();
  if (!server) return false;
  server->setCallbacks(&serverCallbacks, false);
  server->advertiseOnDisconnect(true);

  NimBLEService* service = server->createService(kServiceUuid);
  if (!service) return false;
  NimBLECharacteristic* rxChar =
      service->createCharacteristic(kRxUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  txChar = service->createCharacteristic(kTxUuid, NIMBLE_PROPERTY::NOTIFY);
  statusChar = service->createCharacteristic(kStatusUuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  if (!rxChar || !txChar || !statusChar) return false;
  rxChar->setCallbacks(&rxCallbacks);
  txChar->setCallbacks(&txCallbacks);
  if (!server->start()) return false;

  // The 128-bit UUID fills the advertisement; the name goes in the scan response.
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  advertising->enableScanResponse(true);
  advertising->addServiceUUID(kServiceUuid);
  advertising->setName(kDeviceName);
  return advertising->start();
}

bool canStart() {
  // Wi-Fi must be off when the controller comes up; later Wi-Fi use coexists.
  return wanted.load() && !idleOff && !running.load() && !pageTurnerOwnsRadio() && !NimBLEDevice::isInitialized() &&
         WiFi.getMode() == WIFI_MODE_NULL && static_cast<int32_t>(millis() - startNotBeforeMs) >= 0;
}

void startRadioLocked() {
  const auto heap = HalMemory::getInternalHeap();
  if (heap.freeBytes < kStartFreeBytes || heap.largestBlockBytes < kStartLargestBlock) {
    LOG_ERR("COMP", "Not enough heap: free=%zu largest=%zu", heap.freeBytes, heap.largestBlockBytes);
    startNotBeforeMs = millis() + kStartRetryMs;
    return;
  }
  powerManager.setPowerSaving(false);
  if (!NimBLEDevice::init(kDeviceName)) {
    LOG_ERR("COMP", "NimBLE init failed");
    startNotBeforeMs = millis() + kStartRetryMs;
    return;
  }
  NimBLEDevice::setMTU(kPreferredMtu);
  running.store(true);
  windowStartMs = millis();
  statusDirty = true;
  if (!buildServer()) {
    LOG_ERR("COMP", "GATT server or advertising failed");
    stopRadioLocked();
    startNotBeforeMs = millis() + kStartRetryMs;
    return;
  }
  LOG_INF("COMP", "Advertising as %s", kDeviceName);
}

bool linkUp() { return running.load() && connHandle.load() != BLE_HS_CONN_HANDLE_NONE && subscribed.load(); }

bool sendMessage(const std::string& json) {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  if (!linkUp() || !stackIsOurs() || json.empty() || json.size() > kMaxMessageBytes) return false;

  const uint16_t handle = connHandle.load();
  const size_t mtu = std::max<size_t>(server->getPeerMTU(handle), 23);
  const size_t maxChunk = std::max(kMinChunkPayload, std::min<size_t>(mtu - 3, 512) - kHeaderBytes);
  const size_t total = (json.size() + maxChunk - 1) / maxChunk;
  if (total > kMaxTxChunks) {
    LOG_ERR("COMP", "Message of %zu B needs %zu chunks at MTU %zu", json.size(), total, mtu);
    return false;
  }
  if (++txMsgId == 0) txMsgId = 1;

  uint8_t chunk[512];
  for (size_t seq = 0; seq < total; ++seq) {
    const size_t offset = seq * maxChunk;
    const size_t n = std::min(maxChunk, json.size() - offset);
    chunk[0] = static_cast<uint8_t>(txMsgId);
    chunk[1] = static_cast<uint8_t>(txMsgId >> 8);
    chunk[2] = static_cast<uint8_t>(seq);
    chunk[3] = static_cast<uint8_t>(seq >> 8);
    chunk[4] = static_cast<uint8_t>(total);
    chunk[5] = static_cast<uint8_t>(total >> 8);
    memcpy(chunk + kHeaderBytes, json.data() + offset, n);

    // notify() fails while NimBLE is out of buffers; give it up to a second to drain.
    bool sent = false;
    for (int attempt = 0; attempt < 100 && linkUp() && !sent; ++attempt) {
      sent = txChar->notify(chunk, n + kHeaderBytes, handle);
      if (!sent) delay(10);
    }
    if (!sent) {
      LOG_ERR("COMP", "Send failed at chunk %zu/%zu", seq + 1, total);
      return false;
    }
    if (seq + 1 < total) delay(8);
  }
  return true;
}

bool sendDocument(const JsonDocument& doc) {
  std::string out;
  serializeJson(doc, out);
  return sendMessage(out);
}

bool sendWithId(const char* type, const std::string& id) {
  JsonDocument doc;
  doc["type"] = type;
  doc["id"] = id;
  return sendDocument(doc);
}

bool sendWithPayload(const char* type, const std::string& id, const std::string& payloadJson) {
  JsonDocument doc;
  doc["type"] = type;
  doc["id"] = id;
  doc["payload"] = serialized(payloadJson);
  return sendDocument(doc);
}

void refreshStatus() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  statusDirty = false;
  statusRefreshedMs = millis();
  if (!running.load() || !stackIsOurs()) return;
  JsonDocument doc;
  doc["v"] = 1;
  doc["battery"] = powerManager.getBatteryPercentage();
  doc["book"] = utf8Truncate(bookTitle, 80);  // the value must fit 200 B even when escaped
  std::string out;
  serializeJson(doc, out);
  statusChar->setValue(reinterpret_cast<const uint8_t*>(out.data()), out.size());
  if (linkUp()) statusChar->notify();
}

// The phone sends UTC; the display zone stays the user's setting, as with NTP sync.
void applyClock(const int64_t epoch) {
  if (epoch <= kMinEpoch || epoch >= kMaxEpoch) return;
  // Same bound trustedtime::adopt() applies: the persisted floor never lowers again.
  const int64_t trusted = trustedtime::trustedNow();
  if (trusted != 0 && epoch - trusted > kMaxClockLeadSecs) return;
  const bool rtcSet = halClock.setUtc(static_cast<time_t>(epoch));
  trustedtime::adopt(epoch);
  if (rtcSet && !SETTINGS.clockHasBeenSynced) {
    SETTINGS.clockHasBeenSynced = 1;
    SETTINGS.saveToFile();
  }
}

void applyWeather(const JsonObjectConst weather, const int64_t epoch) {
  if (!weather["tempF"].is<float>()) return;
  const int temp = static_cast<int>(lroundf(weather["tempF"].as<float>()));
  const int high = static_cast<int>(lroundf(weather["highF"] | static_cast<float>(temp)));
  const int low = static_cast<int>(lroundf(weather["lowF"] | static_cast<float>(temp)));
  const int code = std::clamp(weather["code"] | 0, 0, 99);
  const time_t now = epoch > kMinEpoch ? static_cast<time_t>(epoch) : time(nullptr);
  struct tm local{};
  localtime_r(&now, &local);

  HomeWeatherStore store;
  store.loadConfig();
  store.loadCache();
  store.applyReading(now > kMinEpoch ? now : 0, temp, high, low, code, local.tm_hour >= 6 && local.tm_hour < 19);
  weatherUpdated = true;
}

void handleHello(const JsonDocument& doc) {
  const int64_t epoch = doc["epoch"] | static_cast<int64_t>(0);
  applyClock(epoch);
  const JsonObjectConst weather = doc["weather"].as<JsonObjectConst>();
  if (!weather.isNull()) applyWeather(weather, epoch);

  JsonDocument ack;
  ack["type"] = "hello_ack";
  ack["device"] = "picco";
  ack["protocol"] = 1;
  ack["batteryPct"] = powerManager.getBatteryPercentage();
  ack["bookTitle"] = bookTitle;
  ack["bookAuthor"] = bookAuthor;
  ack["progress"] = bookProgress;
  sendDocument(ack);
  statusDirty = true;
}

void pushAskEvent(const JsonDocument& doc, const BleAskEvent::Type type, const char* textKey) {
  BleAskEvent event;
  event.type = type;
  event.id = doc["id"] | "";
  event.text = doc[textKey] | "";
  event.isFinal = doc["final"] | false;
  if (event.id.empty()) return;
  if (askEvents.size() >= kMaxAskEvents) askEvents.pop_front();
  askEvents.push_back(std::move(event));
}

void dispatch(const std::string& message) {
  JsonDocument doc;
  if (deserializeJson(doc, message) != DeserializationError::Ok) {
    LOG_ERR("COMP", "Dropping malformed message (%zu B)", message.size());
    return;
  }
  const char* type = doc["type"] | "";
  if (strcmp(type, "hello") == 0) {
    handleHello(doc);
  } else if (strcmp(type, "ask_delta") == 0) {
    pushAskEvent(doc, BleAskEvent::Type::Delta, "text");
  } else if (strcmp(type, "ask_done") == 0) {
    pushAskEvent(doc, BleAskEvent::Type::Done, "text");
  } else if (strcmp(type, "ask_error") == 0) {
    pushAskEvent(doc, BleAskEvent::Type::Error, "message");
  } else if (strcmp(type, "voice_status") == 0) {
    pushAskEvent(doc, BleAskEvent::Type::VoiceStatus, "state");
  } else if (strcmp(type, "voice_transcript") == 0) {
    pushAskEvent(doc, BleAskEvent::Type::VoiceTranscript, "text");
  } else if (strcmp(type, "keyboard_text") == 0) {
    BleKeyboardEvent event;
    event.text = doc["text"] | "";
    event.submit = doc["submit"] | false;
    if (keyboardEvents.size() >= kMaxKeyboardEvents) keyboardEvents.pop_front();
    keyboardEvents.push_back(std::move(event));
  }
}

}  // namespace

void BleCompanion::begin() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  wanted.store(true);
  idleOff = false;
  windowStartMs = millis();
  startNotBeforeMs = millis() + kBootDelayMs;
}

void BleCompanion::stop() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  wanted.store(false);
  stopRadioLocked();
}

void BleCompanion::yieldRadio() {
  if (!running.load()) return;
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  stopRadioLocked();
}

void BleCompanion::wake() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  if (!wanted.load()) return;
  idleOff = false;
  windowStartMs = millis();
  startNotBeforeMs = millis();
  if (canStart()) startRadioLocked();
}

void BleCompanion::poll(const bool suspendRadio) {
  {
    std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
    if (running.load() && !stackIsOurs()) forgetStack();
    if (!wanted.load()) return;
    if (suspendRadio || pageTurnerOwnsRadio()) {
      stopRadioLocked();
      return;
    }
    if (running.load()) {
      if (connHandle.load() != BLE_HS_CONN_HANDLE_NONE) {
        windowStartMs = millis();
      } else if (!gpio.isUsbConnected() && millis() - windowStartMs >= kAdvertiseWindowMs) {
        LOG_INF("COMP", "No phone for %lu ms", static_cast<unsigned long>(kAdvertiseWindowMs));
        idleOff = true;
        stopRadioLocked();
      }
    } else if (canStart()) {
      startRadioLocked();
    }
  }

  while (true) {
    std::string message;
    {
      std::lock_guard<std::mutex> lock(rxMutex);
      if (rxQueue.empty()) break;
      message = std::move(rxQueue.front());
      rxQueue.pop_front();
      rxQueuedBytes -= message.size();
    }
    dispatch(message);
  }

  if (running.load() && (statusDirty || millis() - statusRefreshedMs >= kStatusRefreshMs)) refreshStatus();
}

bool BleCompanion::isActive() const { return running.load(); }

bool BleCompanion::isConnected() const { return linkUp(); }

void BleCompanion::setCurrentBook(const std::string& title, const std::string& author, const float progress) {
  if (title != bookTitle) statusDirty = true;
  bookTitle = utf8Truncate(title, 200);
  bookAuthor = utf8Truncate(author, 120);
  bookProgress = std::clamp(progress, 0.0f, 1.0f);
}

std::string BleCompanion::nextRequestId(const char prefix) {
  // The boot-random part keeps a late answer from before a restart from matching.
  static const uint32_t bootTag = esp_random() & 0xFFFF;
  char id[20];
  snprintf(id, sizeof(id), "%c%lx-%lu", prefix, static_cast<unsigned long>(bootTag),
           static_cast<unsigned long>(++requestCounter));
  return id;
}

bool BleCompanion::sendAsk(const std::string& id, const std::string& payloadJson) {
  return sendWithPayload("ask", id, payloadJson);
}
bool BleCompanion::sendAskCancel(const std::string& id) { return sendWithId("ask_cancel", id); }
bool BleCompanion::sendVoiceStart(const std::string& id, const std::string& payloadJson) {
  return sendWithPayload("voice_start", id, payloadJson);
}
bool BleCompanion::sendVoiceStop(const std::string& id) { return sendWithId("voice_stop", id); }
bool BleCompanion::sendVoiceCancel(const std::string& id) { return sendWithId("voice_cancel", id); }

bool BleCompanion::popAskEvent(BleAskEvent& out) {
  if (askEvents.empty()) return false;
  out = std::move(askEvents.front());
  askEvents.pop_front();
  return true;
}

void BleCompanion::clearAskEvents() { askEvents.clear(); }

bool BleCompanion::popKeyboardEvent(BleKeyboardEvent& out) {
  if (keyboardEvents.empty()) return false;
  out = std::move(keyboardEvents.front());
  keyboardEvents.pop_front();
  return true;
}

void BleCompanion::clearKeyboardEvents() { keyboardEvents.clear(); }

bool BleCompanion::takeWeatherUpdate() {
  const bool updated = weatherUpdated;
  weatherUpdated = false;
  return updated;
}

// Wi-Fi and Bluetooth share the radio, so Wi-Fi modem sleep must stay on while the controller
// runs. Several screens turn it off for throughput; [env:picco] links them through this.
extern "C" esp_err_t __real_esp_wifi_set_ps(wifi_ps_type_t type);
extern "C" esp_err_t __wrap_esp_wifi_set_ps(wifi_ps_type_t type) {
  if (type == WIFI_PS_NONE && esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) {
    type = WIFI_PS_MIN_MODEM;
  }
  return __real_esp_wifi_set_ps(type);
}

#endif  // BLE_COMPANION_ENABLED
