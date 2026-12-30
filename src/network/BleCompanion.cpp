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
#include <Preferences.h>
#include <TrustedTime.h>
#include <WiFi.h>
#include <esp_bt.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>

#include "CrossPointSettings.h"
#include "util/HomeWeather.h"

extern HalGPIO gpio;
// Added to NimBLE by scripts/patch_nimble_pairing.py: 0 = take all Pair Requests, 1 = none,
// 2 = passkey entry only.
extern "C" volatile uint8_t ble_sm_pair_req_gate;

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

constexpr uint32_t kPairingWindowMs = 2 * 60 * 1000;
constexpr uint32_t kSecureTimeoutMs = 10000;     // connect to encrypted, outside pairing
constexpr uint32_t kAuthTimeoutMs = 10000;       // subscribe to authenticated
constexpr uint32_t kSubscribeTimeoutMs = 30000;  // secured but never subscribed
constexpr size_t kMaxKeyboardBytes = 1024;
constexpr size_t kKeyBytes = 32;
constexpr size_t kNonceBytes = 16;
constexpr char kNvsSpace[] = "picco_ble";
constexpr char kNvsPeer[] = "peer";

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
struct Inbound {
  std::string json;
  uint32_t gen = 0;       // connection it arrived on
  uint32_t keyboard = 0;  // keyboard open when it arrived, 0 = none
};
std::deque<Inbound> rxQueue;
size_t rxQueuedBytes = 0;

// Changes on every connect and disconnect, so no session state outlives its link.
std::atomic<uint32_t> connGen{1};
std::atomic<uint32_t> authedGen{0};
std::atomic<uint32_t> connectedMs{0};
std::atomic<uint32_t> subscribedMs{0};
std::atomic<uint32_t> openKeyboard{0};
std::atomic<bool> pairing{false};
std::atomic<uint32_t> shownPasskey{0};
std::atomic<bool> passkeyShown{false};
std::atomic<uint32_t> passkeyGen{0};  // connection a passkey was shown on
std::atomic<uint32_t> pairedGen{0};   // connection that finished pairing with it

struct Peer {
  ble_addr_t id;  // identity address of the bonded phone
  uint8_t key[kKeyBytes];
};

// Main loop only.
Peer peer{};
bool peerValid = false;
bool peerLoaded = false;
uint32_t pairingStartMs = 0;
bool keyIssued = false;  // in this pairing window
uint32_t confirmCode = 0;
BlePairStatus::State pairResult = BlePairStatus::State::Off;
struct Session {
  uint32_t gen = 0;
  bool secured = false;  // encrypted and authenticated, since secureMs
  uint32_t secureMs = 0;
  std::string nc;  // set by auth_hello
  std::string np;
};
Session session;
uint32_t keyboardCounter = 0;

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
    rxQueuedBytes -= rxQueue.front().json.size();
    rxQueue.pop_front();
  }
  rxQueuedBytes += partial.size();
  rxQueue.push_back({std::move(partial), connGen.load(), openKeyboard.load()});
  resetPartialLocked();
}

void clearStatusValue() {
  if (statusChar) statusChar->setValue(reinterpret_cast<const uint8_t*>("{}"), 2);
}

class ServerCallbacks final : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* gattServer, NimBLEConnInfo& connInfo) override {
    if (connHandle.load() != BLE_HS_CONN_HANDLE_NONE) {
      gattServer->disconnect(connInfo.getConnHandle());
      return;
    }
    subscribed.store(false);
    passkeyShown.store(false);
    connectedMs.store(millis());
    connGen.fetch_add(1);
    connHandle.store(connInfo.getConnHandle());
    clearStatusValue();
    LOG_INF("COMP", "Phone connected");
  }

  void onDisconnect(NimBLEServer*, NimBLEConnInfo& connInfo, int reason) override {
    if (connInfo.getConnHandle() != connHandle.load()) return;
    subscribed.store(false);
    passkeyShown.store(false);
    connGen.fetch_add(1);
    connHandle.store(BLE_HS_CONN_HANDLE_NONE);
    clearStatusValue();
    std::lock_guard<std::mutex> lock(rxMutex);
    resetPartialLocked();
    rxQueue.clear();
    rxQueuedBytes = 0;
    LOG_INF("COMP", "Phone disconnected (reason %d)", reason);
  }

  void onMTUChange(uint16_t mtu, NimBLEConnInfo&) override { LOG_INF("COMP", "ATT MTU %u", mtu); }

  // Only reached for a pairing attempt. Outside the pairing screen nobody sees the code.
  uint32_t onPassKeyDisplay() override {
    const uint32_t passkey = esp_random() % 1000000;
    if (pairing.load()) {
      shownPasskey.store(passkey);
      passkeyGen.store(connGen.load());
      passkeyShown.store(true);
    } else if (server) {
      server->disconnect(connHandle.load());
    }
    return passkey;
  }

  void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
    passkeyShown.store(false);
    if (server && (!connInfo.isEncrypted() || !connInfo.isAuthenticated())) {
      LOG_ERR("COMP", "Link is not authenticated; disconnecting");
      server->disconnect(connInfo.getConnHandle());
    } else if (passkeyGen.load() == connGen.load()) {
      pairedGen.store(connGen.load());
    }
  }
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
    subscribedMs.store(millis());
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
  passkeyShown.store(false);
  connGen.fetch_add(1);
  connHandle.store(BLE_HS_CONN_HANDLE_NONE);
  // NimBLE keeps this across deinit, and the page turner's remotes pair without Secure Connections.
  ble_hs_cfg.sm_sc_only = 0;
  ble_sm_pair_req_gate = 0;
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

bool sameAddress(const ble_addr_t& a, const ble_addr_t& b) {
  return a.type == b.type && memcmp(a.val, b.val, sizeof(a.val)) == 0;
}

void loadPeer() {
  if (peerLoaded) return;
  peerLoaded = true;
  Preferences prefs;
  if (!prefs.begin(kNvsSpace, true)) return;  // nothing stored yet
  peerValid = prefs.getBytes(kNvsPeer, &peer, sizeof(peer)) == sizeof(peer);
  prefs.end();
}

bool savePeer(const Peer& next) {
  Preferences prefs;
  if (!prefs.begin(kNvsSpace, false)) return false;
  const bool ok = prefs.putBytes(kNvsPeer, &next, sizeof(next)) == sizeof(next);
  prefs.end();
  if (!ok) return false;
  peer = next;
  peerValid = true;
  peerLoaded = true;
  return true;
}

// Refuses pairing unless the pairing screen is open and still waiting for a phone.
void setPairingGate() { ble_sm_pair_req_gate = pairing.load() ? 2 : 1; }

// Deletes every phone-style bond but the owner's, so no other peer occupies the small bond store.
// The page turner's remotes pair without Secure Connections and are left alone.
void purgeForeignBonds() {
  // NimBLE refuses to delete a bond with an identity key while advertising (BLE_HS_EBUSY), and a
  // disconnect would restart it. No server yet means radio start, before advertising.
  NimBLEAdvertising* advertising = server ? NimBLEDevice::getAdvertising() : nullptr;
  if (advertising) {
    server->advertiseOnDisconnect(false);
    if (advertising->isAdvertising() && !advertising->stop()) LOG_ERR("COMP", "Could not stop advertising");
  }

  for (int i = NimBLEDevice::getNumBonds() - 1; i >= 0; --i) {
    const NimBLEAddress address = NimBLEDevice::getBondedAddress(i);
    ble_store_key_sec key{};
    key.peer_addr = *address.getBase();
    ble_store_value_sec value{};
    if (ble_store_read_peer_sec(&key, &value) != 0 || !value.sc) continue;
    if (peerValid && sameAddress(key.peer_addr, peer.id)) continue;
    // The next radio start tries again.
    if (!NimBLEDevice::deleteBond(address)) LOG_ERR("COMP", "Could not delete a stale bond");
  }

  if (advertising) {
    server->advertiseOnDisconnect(true);
    if (connHandle.load() == BLE_HS_CONN_HANDLE_NONE && !advertising->start()) {
      LOG_ERR("COMP", "Could not restart advertising");
    }
  }
}

// Encrypted, authenticated, bonded, Secure Connections, full key size.
bool linkSecure(const uint16_t handle, ble_addr_t* identity = nullptr) {
  if (!server || handle == BLE_HS_CONN_HANDLE_NONE) return false;
  const NimBLEConnInfo info = server->getPeerInfoByHandle(handle);
  if (!info.isEncrypted() || !info.isAuthenticated() || !info.isBonded() || info.getSecKeySize() != 16) return false;
  ble_store_key_sec key{};
  key.peer_addr = *info.getIdAddress().getBase();
  ble_store_value_sec value{};
  if (ble_store_read_peer_sec(&key, &value) != 0 || !value.sc) return false;
  if (identity) *identity = key.peer_addr;
  return true;
}

void dropLink() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  const uint16_t handle = connHandle.load();
  authedGen.store(0);
  if (server && handle != BLE_HS_CONN_HANDLE_NONE) server->disconnect(handle);
}

bool authenticated() { return connHandle.load() != BLE_HS_CONN_HANDLE_NONE && authedGen.load() == connGen.load(); }

bool buildServer() {
  server = NimBLEDevice::createServer();
  if (!server) return false;
  server->setCallbacks(&serverCallbacks, false);
  server->advertiseOnDisconnect(true);

  NimBLEService* service = server->createService(kServiceUuid);
  if (!service) return false;
  NimBLECharacteristic* rxChar =
      service->createCharacteristic(kRxUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR |
                                                 NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN);
  txChar = service->createCharacteristic(kTxUuid, NIMBLE_PROPERTY::NOTIFY);
  statusChar = service->createCharacteristic(kStatusUuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY |
                                                              NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::READ_AUTHEN);
  if (!rxChar || !txChar || !statusChar) return false;
  rxChar->setCallbacks(&rxCallbacks);
  txChar->setCallbacks(&txCallbacks);
  clearStatusValue();
  if (!server->start()) return false;

  // The 128-bit UUID fills the advertisement; the name goes in the scan response.
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  advertising->enableScanResponse(true);
  advertising->addServiceUUID(kServiceUuid);
  advertising->setName(kDeviceName);
  return advertising->start();
}

bool canStart() {
  loadPeer();
  // Wi-Fi must be off when the controller comes up; later Wi-Fi use coexists.
  return (peerValid || pairing.load()) && wanted.load() && !idleOff && !running.load() && !pageTurnerOwnsRadio() &&
         !NimBLEDevice::isInitialized() && WiFi.getMode() == WIFI_MODE_NULL &&
         static_cast<int32_t>(millis() - startNotBeforeMs) >= 0;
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
  NimBLEDevice::setSecurityAuth(true, true, true);  // bonding, MITM, Secure Connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
  NimBLEDevice::setSecurityPasskey(123456);  // NimBLE's "ask onPassKeyDisplay()" value
  NimBLEDevice::setSecurityInitKey(BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID);
  NimBLEDevice::setSecurityRespKey(BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID);
  ble_hs_cfg.sm_sc_only = 1;
  setPairingGate();
  loadPeer();
  purgeForeignBonds();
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
  const uint32_t gen = connGen.load();
  if (!linkSecure(handle)) {
    dropLink();
    return false;
  }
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
    for (int attempt = 0; attempt < 100 && linkUp() && connGen.load() == gen && !sent; ++attempt) {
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
  if (!authenticated()) return false;
  JsonDocument doc;
  doc["type"] = type;
  doc["id"] = id;
  return sendDocument(doc);
}

bool sendWithPayload(const char* type, const std::string& id, const std::string& payloadJson) {
  if (!authenticated()) return false;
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
  if (!running.load() || !stackIsOurs() || !authenticated()) return;
  JsonDocument doc;
  doc["v"] = 1;
  doc["battery"] = powerManager.getBatteryPercentage();
  doc["book"] = utf8Truncate(bookTitle, 80);  // the value must fit 200 B even when escaped
  std::string out;
  serializeJson(doc, out);
  const uint32_t gen = authedGen.load();
  statusChar->setValue(reinterpret_cast<const uint8_t*>(out.data()), out.size());
  // The link may have changed on the host task since the check above; the title must not outlive it.
  if (connGen.load() != gen) return clearStatusValue();
  if (linkUp() && linkSecure(connHandle.load())) statusChar->notify(connHandle.load());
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

std::string toBase64(const uint8_t* data, const size_t len) {
  unsigned char out[64];  // 32 bytes encode to 44 characters
  size_t written = 0;
  if (mbedtls_base64_encode(out, sizeof(out), &written, data, len) != 0) return {};
  return std::string(reinterpret_cast<const char*>(out), written);
}

// Base64 HMAC-SHA256 over "picco-v2|<role>|<nc>|<np>"; empty on failure.
std::string authMac(const char* role) {
  const std::string input = std::string("picco-v2|") + role + "|" + session.nc + "|" + session.np;
  uint8_t mac[32];
  if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), peer.key, sizeof(peer.key),
                      reinterpret_cast<const uint8_t*>(input.data()), input.size(), mac) != 0) {
    return {};
  }
  return toBase64(mac, sizeof(mac));
}

bool equalConstantTime(const std::string& expected, const char* given) {
  if (expected.empty() || strlen(given) != expected.size()) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < expected.size(); ++i) diff |= static_cast<uint8_t>(expected[i] ^ given[i]);
  return diff == 0;
}

// Both screens show this so the user can tell no one sits between them.
uint32_t confirmationCode(const uint8_t (&key)[kKeyBytes]) {
  constexpr char kLabel[] = "picco-v2|sas";
  uint8_t mac[32]{};
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, sizeof(key),
                  reinterpret_cast<const uint8_t*>(kLabel), sizeof(kLabel) - 1, mac);
  const uint32_t head = static_cast<uint32_t>(mac[0]) << 24 | static_cast<uint32_t>(mac[1]) << 16 |
                        static_cast<uint32_t>(mac[2]) << 8 | mac[3];
  return head % 1000000;
}

// Stops pairing; whoever bonded without becoming the phone is removed. The screen stays up.
void closePairing(const BlePairStatus::State result) {
  pairing.store(false);
  passkeyShown.store(false);
  pairResult = result;
  if (running.load() && stackIsOurs()) {
    setPairingGate();
    purgeForeignBonds();
  }
}

// The link is already secure here. Replaces any earlier phone.
void handlePairRequest() {
  ble_addr_t identity{};
  Peer next{};
  // An old bond alone is not enough: the user must have typed the passkey just now.
  if (pairedGen.load() != session.gen || !linkSecure(connHandle.load(), &identity)) return dropLink();
  next.id = identity;
  esp_fill_random(next.key, sizeof(next.key));
  if (!savePeer(next)) {
    LOG_ERR("COMP", "Could not store the pairing key");
    return dropLink();
  }
  keyIssued = true;
  confirmCode = confirmationCode(peer.key);
  JsonDocument reply;
  reply["type"] = "pair_key";
  reply["key"] = toBase64(peer.key, sizeof(peer.key));
  sendDocument(reply);
}

// Handshake messages. Anything else before authentication drops the link.
void handleUnauthenticated(const JsonDocument& doc, const char* type) {
  if (pairing.load() && strcmp(type, "pair_request") == 0 && session.nc.empty()) return handlePairRequest();

  ble_addr_t identity{};
  // While pairing, the old phone may not take the slot with its old key.
  if (!peerValid || (pairing.load() && !keyIssued) || !linkSecure(connHandle.load(), &identity) ||
      !sameAddress(identity, peer.id)) {
    return dropLink();
  }

  if (strcmp(type, "auth_hello") == 0 && session.nc.empty() && (doc["v"] | 0) == 2) {
    const char* nc = doc["nc"] | "";
    uint8_t raw[kNonceBytes];
    size_t rawLen = 0;
    if (mbedtls_base64_decode(raw, sizeof(raw), &rawLen, reinterpret_cast<const uint8_t*>(nc), strlen(nc)) != 0 ||
        rawLen != kNonceBytes) {
      return dropLink();
    }
    uint8_t nonce[kNonceBytes];
    esp_fill_random(nonce, sizeof(nonce));
    session.nc = nc;
    session.np = toBase64(nonce, sizeof(nonce));
    const std::string mac = authMac("picco");
    if (mac.empty()) return dropLink();
    JsonDocument reply;
    reply["type"] = "auth_challenge";
    reply["np"] = session.np;
    reply["mac"] = mac;
    sendDocument(reply);
    return;
  }

  if (strcmp(type, "auth_proof") != 0 || session.nc.empty() || !equalConstantTime(authMac("phone"), doc["mac"] | "")) {
    LOG_ERR("COMP", "Authentication failed");
    return dropLink();
  }
  authedGen.store(session.gen);
  JsonDocument reply;
  reply["type"] = "auth_ok";
  sendDocument(reply);
  statusDirty = true;
  if (pairing.load()) closePairing(BlePairStatus::State::Paired);
}

void dispatch(const Inbound& message) {
  if (message.gen != connGen.load()) return;  // from an earlier link
  if (session.gen != message.gen) session = Session{message.gen};
  JsonDocument doc;
  if (deserializeJson(doc, message.json) != DeserializationError::Ok) {
    LOG_ERR("COMP", "Dropping malformed message (%zu B)", message.json.size());
    if (!authenticated()) dropLink();
    return;
  }
  const char* type = doc["type"] | "";
  if (!authenticated()) {
    // The handshake reads the server, which yieldRadio() may tear down from another task.
    std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
    if (running.load() && stackIsOurs()) handleUnauthenticated(doc, type);
  } else if (strcmp(type, "auth_hello") == 0) {
    dropLink();
  } else if (strcmp(type, "hello") == 0) {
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
    if (message.keyboard == 0 || message.keyboard != openKeyboard.load()) return;
    BleKeyboardEvent event;
    event.text = doc["text"] | "";
    if (event.text.size() > kMaxKeyboardBytes) return;
    event.id = doc["id"] | "";
    event.submit = event.id.empty() && (doc["submit"] | false);  // dictation never submits
    if (keyboardEvents.size() >= kMaxKeyboardEvents) keyboardEvents.pop_front();
    keyboardEvents.push_back(std::move(event));
  }
}

void endPairing(const BlePairStatus::State result) {
  if (!pairing.load()) return;
  closePairing(result);
  if (!authenticated()) dropLink();
}

// Timeouts and the link rules, once per pass while the radio is up.
void serviceLink() {
  const uint16_t handle = connHandle.load();
  if (session.gen != connGen.load()) session = Session{connGen.load()};
  if (handle == BLE_HS_CONN_HANDLE_NONE) return;

  ble_addr_t identity{};
  const bool secure = linkSecure(handle, &identity);
  if (authenticated()) {
    if (!secure) dropLink();
    return;
  }
  // Read the host task's timestamps before the clock, so neither can be ahead of it.
  const uint32_t connectedAt = connectedMs.load();
  const uint32_t subscribedAt = subscribedMs.load();
  const uint32_t now = millis();
  if (!secure) {
    // While pairing the user is typing the code; NimBLE and the window bound that.
    if (!pairing.load() && now - connectedAt >= kSecureTimeoutMs) dropLink();
    return;
  }
  if (!session.secured) {
    session.secured = true;
    session.secureMs = now;
  }
  if (!pairing.load() && !(peerValid && sameAddress(identity, peer.id))) return dropLink();
  if (subscribed.load()) {
    const uint32_t since = std::min(now - session.secureMs, now - subscribedAt);
    if (since >= kAuthTimeoutMs) dropLink();
  } else if (now - session.secureMs >= kSubscribeTimeoutMs) {
    dropLink();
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
    if (pairing.load() && millis() - pairingStartMs >= kPairingWindowMs) endPairing(BlePairStatus::State::Expired);
    if (!wanted.load()) return;
    loadPeer();
    if (suspendRadio || pageTurnerOwnsRadio()) {
      stopRadioLocked();
      return;
    }
    if (running.load() && !peerValid && !pairing.load()) {
      stopRadioLocked();
      return;
    }
    if (running.load()) {
      serviceLink();
      if (connHandle.load() != BLE_HS_CONN_HANDLE_NONE || pairing.load()) {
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
    Inbound message;
    {
      std::lock_guard<std::mutex> lock(rxMutex);
      if (rxQueue.empty()) break;
      message = std::move(rxQueue.front());
      rxQueue.pop_front();
      rxQueuedBytes -= message.json.size();
    }
    std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
    if (!running.load() || !stackIsOurs()) break;
    dispatch(message);
  }

  if (running.load() && (statusDirty || millis() - statusRefreshedMs >= kStatusRefreshMs)) refreshStatus();
}

bool BleCompanion::isActive() const { return running.load(); }

bool BleCompanion::isConnected() const { return linkUp() && authenticated(); }

void BleCompanion::startPairing() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  loadPeer();
  pairing.store(true);
  pairingStartMs = millis();
  pairResult = BlePairStatus::State::Off;
  keyIssued = false;
  passkeyShown.store(false);
  if (running.load() && stackIsOurs()) setPairingGate();
  // A connected phone makes room for the one being paired.
  dropLink();
  wanted.store(true);
  idleOff = false;
  windowStartMs = millis();
  startNotBeforeMs = millis();
}

void BleCompanion::stopPairing() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  endPairing(BlePairStatus::State::Off);
  pairResult = BlePairStatus::State::Off;
}

BlePairStatus BleCompanion::pairStatus() const {
  using State = BlePairStatus::State;
  if (!pairing.load()) return {pairResult, 0, confirmCode};
  if (pageTurnerOwnsRadio()) return {State::PageTurner, 0};
  if (!running.load()) return {State::Starting, 0};
  if (passkeyShown.load()) return {State::Passkey, shownPasskey.load()};
  return {keyIssued ? State::Securing : State::Waiting, 0, confirmCode};
}

bool BleCompanion::hasPairedPhone() const {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  loadPeer();
  return peerValid;
}

void BleCompanion::forgetPhone() {
  std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
  loadPeer();
  if (!peerValid) return;
  dropLink();
  Preferences prefs;
  if (!prefs.begin(kNvsSpace, false)) {
    LOG_ERR("COMP", "Could not open NVS to forget the phone");
    return;
  }
  prefs.remove(kNvsPeer);
  prefs.end();
  peer = Peer{};
  peerValid = false;
  // With the radio down the bond goes at the next start.
  if (running.load() && stackIsOurs()) purgeForeignBonds();
}

void BleCompanion::setKeyboardOpen(const bool open) {
  if (open && ++keyboardCounter == 0) keyboardCounter = 1;
  openKeyboard.store(open ? keyboardCounter : 0);
  keyboardEvents.clear();
}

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
bool BleCompanion::sendDictateStart(const std::string& id) { return sendWithId("dictate_start", id); }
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
