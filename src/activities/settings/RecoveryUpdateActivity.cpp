#include "RecoveryUpdateActivity.h"

#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#ifndef SIMULATOR
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>
#endif

#include "MappedInputManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/LibrarianAskActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/FirmwareFlasher.h"

namespace {
// Fixed by the recovery partition: it installs this file, without asking when the marker is beside it.
constexpr char kDir[] = "/update";
constexpr char kFirmware[] = "/update/firmware.bin";
constexpr char kStaged[] = "/update/firmware.bin.part";
constexpr char kPending[] = "/update/.ota_pending";
constexpr int kTimeoutMs = 30000;

// The public half of the P-256 key the builds are signed with (tools/publish-picco-firmware.sh).
constexpr uint8_t kSigningKey[] = {0x04, 0x97, 0xdc, 0x29, 0xe7, 0x9e, 0x44, 0x72, 0xf8, 0xb8, 0x83, 0xb9, 0xea,
                                   0xb7, 0x63, 0x24, 0x6c, 0x3b, 0x29, 0x6e, 0xa1, 0x80, 0xb9, 0xc7, 0x63, 0x21,
                                   0x24, 0xf1, 0x6f, 0xac, 0xc6, 0x05, 0xfd, 0x5c, 0x28, 0x0e, 0xd2, 0xf9, 0xcc,
                                   0x9a, 0x12, 0x9a, 0x6a, 0xf0, 0x28, 0xbf, 0x56, 0x0c, 0xd9, 0x76, 0x56, 0x47,
                                   0x05, 0xa9, 0xf6, 0xde, 0x0b, 0xaa, 0xbf, 0xbc, 0xf2, 0xb0, 0x84, 0xb5, 0xde};

// True when `signature` (DER) is that key's over the file's SHA-256.
bool signedByUs(const char* path, const std::vector<uint8_t>& signature) {
#ifdef SIMULATOR
  return false;
#else
  uint8_t hash[WC_SHA256_DIGEST_SIZE];
  {
    HalFile file;
    wc_Sha256 sha;
    if (!Storage.openFileForRead("OTA", path, file) || wc_InitSha256(&sha) != 0) return false;
    uint8_t block[1024];
    int got = 0;
    while ((got = file.read(block, sizeof(block))) > 0) wc_Sha256Update(&sha, block, got);
    const bool done = got == 0 && wc_Sha256Final(&sha, hash) == 0;
    wc_Sha256Free(&sha);
    if (!done) return false;
  }
  auto key = makeUniqueNoThrow<ecc_key>();
  if (!key || wc_ecc_init(key.get()) != 0) return false;
  int matches = 0;
  const bool checked =
      wc_ecc_import_x963_ex(kSigningKey, sizeof(kSigningKey), key.get(), ECC_SECP256R1) == 0 &&
      wc_ecc_verify_hash(signature.data(), signature.size(), hash, sizeof(hash), &matches, key.get()) == 0;
  wc_ecc_free(key.get());
  return checked && matches == 1;
#endif
}

// The signature as the server sends it, in hex. Empty when it is not that.
std::vector<uint8_t> fromHex(const char* text) {
  std::vector<uint8_t> out;
  const auto digit = [](const char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
  };
  for (size_t i = 0; text[i] != '\0'; i += 2) {
    const int high = digit(text[i]);
    const int low = high < 0 ? -1 : digit(text[i + 1]);
    if (low < 0 || out.size() >= 80) return {};
    out.push_back(static_cast<uint8_t>(high << 4 | low));
  }
  return out;
}

// One authorised GET from the server, its body handed to `sink` as it arrives. True when all of it did.
template <typename Sink>
bool get(const std::string& url, const std::string& token, Sink&& sink) {
  freeink::SecureHttpClient http;
  http.setInsecure();  // as for every request here; what gets installed is checked against the signing key
  http.setReuse(false);
  http.setTimeout(kTimeoutMs);
  http.setUserAgent("CrossPoint-Picco");
  if (!http.begin(url.c_str())) return false;
  http.addHeader("Authorization", "Bearer " + token);
  const int code = http.sendRequest("GET", nullptr, 0, sink, [] { return false; });
  const bool complete = http.responseComplete();
  http.end();
  if (code != 200 || !complete) LOG_ERR("OTA", "GET failed: HTTP %d, complete %d", code, complete);
  return code == 200 && complete;
}
}  // namespace

void RecoveryUpdateActivity::onEnter() {
  Activity::onEnter();
  wifiWasOffOnEntry = WiFi.getMode() == WIFI_MODE_NULL;
  if (!LibrarianAskActivity::loadConfig(url, token) || url.rfind("https://", 0) != 0) {
    return fail(tr(STR_UPDATE_NO_SERVER));
  }
  if (WiFi.status() == WL_CONNECTED) return show(State::Checking);
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) return fail(tr(STR_UPDATE_FAILED));
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || WiFi.status() != WL_CONNECTED) return finish();
    show(State::Checking);
  });
}

void RecoveryUpdateActivity::onExit() {
  Activity::onExit();
  if (wifiWasOffOnEntry && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
}

void RecoveryUpdateActivity::show(const State next) {
  {
    RenderLock lock(*this);
    state = next;
  }
  requestUpdate(true);
}

void RecoveryUpdateActivity::fail(const char* why) {
  error = why;
  show(State::Failed);
}

// Network and card work runs here, so the screen named by the state is already up.
void RecoveryUpdateActivity::loop() {
  if (state == State::Checking) {
    requestUpdateAndWait();
    return check();
  }
  if (state == State::Downloading) {
    requestUpdateAndWait();
    if (!download()) return fail(tr(STR_DOWNLOAD_FAILED));
    return install();
  }
  if (state == State::Failed) {
    int x = 0, y = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
      finish();
    }
  }
}

void RecoveryUpdateActivity::check() {
  std::string body;
  const bool ok = get(url + "/v1/firmware", token, [&body](const uint8_t* data, const size_t length) {
    if (body.size() + length > 1024) return false;
    body.append(reinterpret_cast<const char*>(data), length);
    return true;
  });
  JsonDocument doc;
  if (!ok || deserializeJson(doc, body) != DeserializationError::Ok) return fail(tr(STR_DOWNLOAD_FAILED));
  total = doc["size"] | 0U;
  builtAt = std::string(doc["builtAt"] | "").substr(0, 16);
#ifdef SIMULATOR
  const esp_partition_t* app = nullptr;
#else
  const esp_partition_t* app = esp_ota_get_running_partition();
#endif
  signature = fromHex(doc["signature"] | "");
  if (total == 0 || signature.empty() || !app || total > app->size) return fail(tr(STR_INVALID_FIRMWARE));
  confirm();
}

void RecoveryUpdateActivity::confirm() {
  show(State::Confirming);
  // The server's time is UTC, in ISO form.
  std::string built = builtAt;
  if (built.size() > 10) built[10] = ' ';
  startActivityForResult(
      std::make_unique<ConfirmationActivity>(renderer, mappedInput, tr(STR_FIRMWARE_UPDATE_PROMPT), built + " UTC"),
      [this](const ActivityResult& result) {
        if (result.isCancelled) return finish();
        show(State::Downloading);
      });
}

bool RecoveryUpdateActivity::download() {
  Storage.ensureDirectoryExists(kDir);
  Storage.remove(kPending);  // a marker left from before must not install a half-written file
  received = 0;
  shownPercent = 0;
  bool ok = false;
  {
    HalFile file;
    if (!Storage.openFileForWrite("OTA", kStaged, file)) return false;
    ok = get(url + "/v1/firmware/file", token, [this, &file](const uint8_t* data, const size_t length) {
      if (received + length > total || file.write(data, length) != length) return false;
      received += length;
      const int percent = static_cast<int>(static_cast<uint64_t>(received) * 100 / total);
      if (percent >= shownPercent + 10) {
        shownPercent = percent;
        requestUpdate(true);
      }
      return true;
    });
  }
  if (!ok || received != total || !Storage.replaceFile(kStaged, kFirmware)) {
    Storage.remove(kStaged);
    return false;
  }
  return true;
}

// Checks the file, leaves the marker and boots the recovery partition.
void RecoveryUpdateActivity::install() {
#ifdef SIMULATOR
  fail(tr(STR_UPDATE_FAILED));
#else
  show(State::Validating);
  requestUpdateAndWait();
  const esp_partition_t* app = esp_ota_get_running_partition();
  const esp_partition_t* recovery =
      esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
  if (!app || !recovery) return fail(tr(STR_UPDATE_FAILED));
  // Header, segments, checksum, SHA-256, chip and board.
  const auto checked = firmware_flash::validateImageFile(kFirmware, app->size);
  if (checked != firmware_flash::Result::OK || !signedByUs(kFirmware, signature)) {
    LOG_ERR("OTA", "image rejected: %s", firmware_flash::resultName(checked));
    Storage.remove(kFirmware);
    return fail(tr(STR_INVALID_FIRMWARE));
  }
  {
    HalFile marker;
    if (!Storage.openFileForWrite("OTA", kPending, marker)) return fail(tr(STR_UPDATE_FAILED));
  }
  const esp_err_t set = esp_ota_set_boot_partition(recovery);
  if (set != ESP_OK) {
    LOG_ERR("OTA", "cannot boot recovery: %s", esp_err_to_name(set));
    Storage.remove(kPending);
    return fail(tr(STR_UPDATE_FAILED));
  }
  LOG_INF("OTA", "starting recovery to install %zu bytes", total);
  show(State::Restarting);
  requestUpdateAndWait();
  ESP.restart();
#endif
}

void RecoveryUpdateActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getScreenWidth();
  const int line = renderer.getLineHeight(UI_10_FONT_ID);
  const int top = (renderer.getScreenHeight() - line) / 2;

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, width, metrics.headerHeight}, tr(STR_INSTALL_UPDATE));
  const char* text = state == State::Downloading  ? tr(STR_DOWNLOADING)
                     : state == State::Validating ? tr(STR_VALIDATING_FIRMWARE)
                     : state == State::Restarting ? tr(STR_UPDATING)
                     : state == State::Failed     ? error.c_str()
                                                  : tr(STR_CHECK_UPDATES);
  renderer.drawCenteredText(UI_10_FONT_ID, top, text);
  if (state == State::Downloading) {
    GUI.drawProgressBar(renderer,
                        Rect{metrics.contentSidePadding, top + line + metrics.verticalSpacing,
                             width - 2 * metrics.contentSidePadding, metrics.progressBarHeight},
                        shownPercent, 100);
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
