#include "LibrarianAskActivity.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Bitmap.h>
#include <Epub/Page.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <Utf8.h>
#include <WiFi.h>
#include <esp_random.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/ClipSelectionActivity.h"
#include "activities/reader/ReaderUtils.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/ChunkedScrollbar.h"
#include "components/SeparateKey.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/Dictionary.h"
#include "util/GlyphLibrary.h"
#include "util/LibrarianArt.h"

extern HalGPIO gpio;

struct LibrarianPrompt {
  StrId label;
  const char* prompt;  // sent to the server, so not translated
  KeyMark mark;
};

namespace {

constexpr LibrarianPrompt kNonfiction[] = {
    {StrId::STR_ASK_EXPLAIN, "Explain what this passage is saying, in plain terms, and why it matters.", KeyMark::Dot},
    {StrId::STR_ASK_CONTEXTUALIZE,
     "Put this passage in context. Cover the events, ideas and figures that it refers to, or that bear on how and "
     "why the author wrote it. Look to the world around the book more than to where the passage falls within it.",
     KeyMark::Target},
    {StrId::STR_ASK_CONNECT,
     "Find where this turns up elsewhere in this book and in my other books, searching the library. Say which book and "
     "where, and say so plainly if you find nothing.",
     KeyMark::Link},
    {StrId::STR_ASK_CHALLENGE,
     "Make the best case against what this passage claims. Say who has actually made that case, and flag any "
     "attribution you are not sure of.",
     KeyMark::Triangle},
};

constexpr LibrarianPrompt kFiction[] = {
    {StrId::STR_ASK_EXPLAIN,
     "Explain what is happening or being said in this passage, in plain terms. Do not give away anything past what "
     "I have read.",
     KeyMark::Dot},
    {StrId::STR_ASK_CONTEXTUALIZE,
     "Provide historical background for this passage: the events, people and terms it refers to. Do not give away "
     "anything past what I have read.",
     KeyMark::Target},
};

constexpr LibrarianPrompt kFollowUp[] = {
    {StrId::STR_ASK_EXPAND,
     "Expand on your last answer. Go one level deeper without repeating what you already said, and without spoilers.",
     KeyMark::Plus},
    {StrId::STR_ASK_SIMPLIFY, "Say your last answer again more simply. Use short sentences and everyday words.",
     KeyMark::Bar},
    {StrId::STR_ASK_ILLUSTRATE,
     "Give one concrete example that makes your last answer clear. Say how it maps back onto the passage, without "
     "spoilers.",
     KeyMark::Diamond},
};

// "Explain" for a single selected word. It stands in for the passage's own explain key.
constexpr LibrarianPrompt kExplainWord = {
    StrId::STR_ASK_EXPLAIN,
    "Explain the selected word as it is used here. Start with what it means in this sentence, then add only what is "
    "needed to see why it is used, such as an older or technical sense, a reference or a foreign phrase. Two or three "
    "sentences. Do not give away anything past what I have read.",
    KeyMark::Dot};

// The question still waiting for its answer. Kept past the activity, so asking it again
// (Retry, the Wi-Fi fallback, or reopening the sheet) asks the server for the same answer.
std::string unansweredKey;
std::string unansweredId;

constexpr int kSheetGrabberW = 72;  // the reader menu sheet's handle
constexpr int kSheetGrabberH = 5;
constexpr int kSheetHandleBand = 36;
constexpr int kSheetMargin = separate_key::kMargin;
constexpr int kKeyGap = separate_key::kGap;
constexpr int kKeyH = separate_key::kHeight;
constexpr int kKeyPad = separate_key::kPad;
constexpr int kQuoteMaxLines = 4;  // of the highlighted passage, above the answer
constexpr int kQuoteRuleW = 3;
constexpr int kQuoteIndent = 16;
constexpr int kAnswerCueH = 132;                     // the Done / Follow up keys under the text
constexpr int kFlatBarBand = 16;                     // added when the page bar lies over those keys
constexpr int kFollowUpTapH = kKeyH + kSheetMargin;  // a tap this close to the bottom opens the follow-ups

bool isSingleWord(const std::string& s) {
  const size_t first = s.find_first_not_of(" \n\r\t");
  if (first == std::string::npos) return false;
  const size_t last = s.find_last_not_of(" \n\r\t");
  // The length limit keeps unspaced scripts (CJK sentences) out.
  return last - first < 48 && s.find_first_of(" \n\r\t", first) > last;
}

constexpr size_t kMaxResponseBytes = 32 * 1024;
constexpr size_t kMaxHistoryTurns = 6;
// The server may search the book before it answers, which can take about 90 s.
constexpr uint32_t kRequestTimeoutMs = 95000;
constexpr unsigned long kRequestDeadlineMs = 100000;
constexpr int kAnswerMarginX = 28;  // the phone waiting screen
// The companion accepts 32 KB per message; leave room for the envelope.
constexpr size_t kMaxPayloadBytes = 30 * 1024;
constexpr size_t kMaxPreviewBytes = 4096;
constexpr uint32_t kPhoneRepaintMs = 1200;
constexpr uint32_t kPhoneAnswerTimeoutMs = 95000;
constexpr int kPhoneCancelH = 72;  // tap band at the bottom of the waiting screen

// UTF-8-safe head truncation (never splits a multibyte sequence).
std::string utf8Head(const std::string& s, size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  size_t end = maxBytes;
  while (end > 0 && (static_cast<uint8_t>(s[end]) & 0xC0) == 0x80) {
    --end;
  }
  return s.substr(0, end);
}

// UTF-8-safe tail truncation (keeps the last <= maxBytes without splitting a codepoint).
std::string utf8Tail(const std::string& s, size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  size_t start = s.size() - maxBytes;
  while (start < s.size() && (static_cast<uint8_t>(s[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return s.substr(start);
}

bool readSmallFile(const char* path, std::string& out, size_t maxBytes = 4096) {
  HalFile file;
  if (!Storage.openFileForRead("LIB", path, file)) return false;
  out.clear();
  char buf[256];
  while (out.size() < maxBytes) {
    const int n = file.read(buf, std::min(sizeof(buf), maxBytes - out.size()));
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  file.close();
  return !out.empty();
}

}  // namespace

LibrarianAskActivity::LibrarianAskActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                           LibrarianAskContext ctx)
    : Activity("LibrarianAsk", renderer, mappedInput), ctx(std::move(ctx)) {}

bool LibrarianAskActivity::isConfigured() {
  // A connected phone holds its own server credentials.
  return bleCompanion.isConnected() || Storage.exists(CONFIG_PATH);
}

bool LibrarianAskActivity::hasServer() {
  std::string url, token;
  return loadConfig(url, token);
}

LibrarianAskActivity::Sheet LibrarianAskActivity::computeSheet() const {
  Sheet sheet;
  const bool followUp = !turns.empty();
  const auto add = [&sheet](const LibrarianPrompt& prompt) { sheet.prompts[sheet.promptCount++] = &prompt; };
  if (followUp) {
    for (const auto& p : kFollowUp) add(p);
  } else {
    const bool word = isSingleWord(ctx.selection);
    if (word) add(kExplainWord);
    const auto addPassage = [&](const LibrarianPrompt& p) {
      if (!word || p.label != StrId::STR_ASK_EXPLAIN) add(p);
    };
    if (fiction) {
      for (const auto& p : kFiction) addPassage(p);
    } else {
      for (const auto& p : kNonfiction) addPassage(p);
    }
  }
  const Rect area = UITheme::getContentArea(renderer);
  const bool landscape = area.width > area.height;
#ifdef SIMULATOR
  sheet.mic = true;  // no companion there; shown so the layout can be judged
#else
  sheet.mic = BleCompanion::isSupported();
#endif
  sheet.rowH = landscape ? separate_key::kLandscapeHeight : kKeyH;
  const int height = sheet.rows() * sheet.rowH + (sheet.rows() - 1) * kKeyGap + kKeyGap;  // wider gap above "Ask…"
  sheet.grid = Rect{area.x + kSheetMargin, area.y + area.height - height, area.width - 2 * kSheetMargin, height};
  sheet.top = sheet.grid.y - kSheetHandleBand;
  return sheet;
}

// Items are the prompts, then "Ask…". An odd first prompt takes the whole first row.
Rect LibrarianAskActivity::Sheet::cell(const int item) const {
  const int half = (grid.width - kKeyGap) / 2;
  const int pitch = rowH + kKeyGap;
  const int odd = promptCount % 2;
  if (item >= promptCount) {
    // Edge to edge, unlike the keys above it: no box, only the line on top.
    const int width = grid.width + 2 * kSheetMargin;
    const int micW = mic ? rowH + 2 * kSheetMargin : 0;
    const int y = grid.y + grid.height - rowH;
    if (item == promptCount) return Rect{grid.x - kSheetMargin, y, width - micW, rowH};
    return Rect{grid.x - kSheetMargin + width - micW, y, micW, rowH};
  }
  if (odd && item == 0) return Rect{grid.x, grid.y, grid.width, rowH};
  const int slot = item + odd;  // position in the two-column grid
  const bool right = slot % 2;
  return Rect{grid.x + (right ? half + kKeyGap : 0), grid.y + slot / 2 * pitch,
              right ? grid.width - half - kKeyGap : half, rowH};
}

void LibrarianAskActivity::openSheet() {
  selectedPrompt = 0;
  cursorShown = !mappedInput.hasTouch();
}

void LibrarianAskActivity::showFollowUp() {
  {
    RenderLock lock;
    phase = Phase::PickPrompt;
    toastText.clear();
    toastUntilMs = 0;
    openSheet();
  }
  requestUpdate();
}

void LibrarianAskActivity::startPrompt(const std::string& question) {
  setLoadingState(bleCompanion.isConnected()        ? "Asking via iPhone..."
                  : (WiFi.status() == WL_CONNECTED) ? "Asking Librarian..."
                                                    : "Connecting to Wi-Fi...",
                  true, question);
  requestUpdate();
}

void LibrarianAskActivity::activate(const Sheet& sheet, const int item) {
  if (item < sheet.promptCount) {
    startPrompt(sheet.prompts[item]->prompt);
  } else if (item == sheet.promptCount) {
    launchCustomQuestion(turns.empty() ? "Ask Librarian" : "Follow up");
  } else {
    launchVoiceQuestion();
  }
}

// Closes the sheet: back to the book, or to the answer it was raised over.
void LibrarianAskActivity::leaveSheet() {
  if (turns.empty()) {
    finish();
    return;
  }
  {
    RenderLock lock;
    phase = Phase::ShowingAnswer;
  }
  requestUpdate();
}

Rect LibrarianAskActivity::answerArea() const {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  top += SETTINGS.screenMargin;
  left += SETTINGS.screenMargin;
  right += SETTINGS.screenMargin;
  if (!wide()) right = std::max(right, chunked_scrollbar::kWidth + 8);  // clear of the page bar
  return Rect{left, top, renderer.getScreenWidth() - left - right,
              renderer.getScreenHeight() - top - bottom - kAnswerCueH - (wide() ? kFlatBarBand : 0)};
}

// Down the right edge, or on a wide screen across the page just above the keys.
Rect LibrarianAskActivity::answerScrollTrack() const {
  if (wide()) {
    return Rect{kSheetMargin, renderer.getScreenHeight() - kFollowUpTapH - kFlatBarBand,
                renderer.getScreenWidth() - 2 * kSheetMargin, chunked_scrollbar::kWidth};
  }
  const Rect area = answerArea();
  return Rect{renderer.getScreenWidth() - chunked_scrollbar::kWidth - 4, area.y, chunked_scrollbar::kWidth,
              area.height};
}

// Lays the screen out again after the device turns, staying at the same place in the answer.
void LibrarianAskActivity::turn() {
  RenderLock lock;
  const auto linesBefore = [this](const int page) {
    size_t lines = 0;
    for (int i = 0; i < page && i < static_cast<int>(answerPages.size()); ++i) lines += answerPages[i].size();
    return lines;
  };
  const size_t at = linesBefore(currentPage);
  const size_t total = linesBefore(static_cast<int>(answerPages.size()));
  shownOrientation = SETTINGS.orientation;
  ReaderUtils::applyOrientation(renderer, shownOrientation);
  backdrop.reset();  // drawn for the old shape
  selectionPages.clear();
  if (!answerPages.empty()) {
    repaginateAnswer();
    const size_t line = total ? at * linesBefore(static_cast<int>(answerPages.size())) / total : 0;
    currentPage = 0;
    while (currentPage + 1 < static_cast<int>(answerPages.size()) && linesBefore(currentPage + 1) <= line) {
      ++currentPage;
    }
  }
  requestUpdate();
}

int LibrarianAskActivity::answerLineHeight() const {
  return std::max(16, renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression()));  // as the reader
}

int LibrarianAskActivity::quoteHeight() const {
  const int lineH = answerLineHeight();
  return quoteLines.empty() ? 0 : static_cast<int>(quoteLines.size()) * lineH + lineH / 2;
}

markdown::Metrics LibrarianAskActivity::textMetrics(const int font) {
  measureFontId = font;
  return {this,
          [](void* context, const char* text, const uint8_t style) {
            const auto* self = static_cast<const LibrarianAskActivity*>(context);
            return self->renderer.getTextAdvanceX(self->measureFontId, text, static_cast<EpdFontFamily::Style>(style));
          },
          [](void* context, const uint8_t style) {
            const auto* self = static_cast<const LibrarianAskActivity*>(context);
            return self->renderer.getSpaceWidth(self->measureFontId, static_cast<EpdFontFamily::Style>(style));
          }};
}

bool LibrarianAskActivity::loadConfig(std::string& urlOut, std::string& tokenOut) {
  std::string raw;
  if (!readSmallFile(CONFIG_PATH, raw)) return false;
  JsonDocument doc;
  if (deserializeJson(doc, raw) != DeserializationError::Ok) return false;
  const char* u = doc["url"] | "";
  const char* t = doc["token"] | "";
  if (u[0] == '\0' || t[0] == '\0') return false;
  urlOut = u;
  while (!urlOut.empty() && urlOut.back() == '/') urlOut.pop_back();
  if (urlOut.rfind("https://", 0) != 0 && urlOut.rfind("http://", 0) != 0) return false;
  tokenOut = t;
  return true;
}

void LibrarianAskActivity::onEnter() {
  Activity::onEnter();
  fontId = SETTINGS.getReaderFontId();
  wifiWasOffOnEntry = (WiFi.getMode() == WIFI_MODE_NULL);
  prewarmStarted = false;
  prewarmStartedAt = 0;
  prewarmSsid.clear();
  phase = Phase::PickPrompt;
  shownOrientation = SETTINGS.orientation;
  bleWaiting = false;
  wifiOnly = false;
  bleCompanion.setCurrentBook(ctx.bookTitle, ctx.bookAuthor, ctx.progress);
  fiction = glyphGenre(ctx.bookTitle) == "fiction";
  if (artMode()) {
    phase = Phase::Art;
    artStatus.clear();
  } else {
    openSheet();
  }
  // A second framebuffer is only affordable with PSRAM; without it the sheet sits on a blank screen.
  if (!artMode() && HalMemory::getPsramHeap().totalBytes > 0) {
    RenderLock lock;
    backdrop = makeUniqueNoThrow<uint8_t[]>(renderer.getBufferSize());
    if (backdrop) {
      memcpy(backdrop.get(), renderer.getFrameBuffer(), renderer.getBufferSize());
    } else {
      LOG_ERR("LIB", "OOM: page behind the sheet (%zu bytes)", renderer.getBufferSize());
    }
  }
  requestUpdate();

#ifndef SIMULATOR
  // Speculative non-blocking Wi-Fi pre-warm: start associating to the last-known
  // AP in the background while the user picks a preset or types their question.
  // Release BLE advertising first so Wi-Fi gets full DMA heap and WIFI_PS_NONE.
  if (!bleCompanion.isConnected() && WiFi.status() != WL_CONNECTED) {
    WIFI_STORE.loadFromFile();
    std::string targetSsid = WIFI_STORE.getLastConnectedSsid();
    std::optional<WifiCredential> cred;
    if (!targetSsid.empty()) cred = WIFI_STORE.findCredential(targetSsid);
    if (!cred && WIFI_STORE.getCredentialCount() > 0) cred = WIFI_STORE.getCredentialAt(0);
    if (cred && !cred->ssid.empty()) {
      bleCompanion.yieldRadio();
      WiFi.persistent(false);
      WiFi.mode(WIFI_STA);
      WiFi.setSleep(false);
      WiFi.setMinSecurity(WIFI_AUTH_WPA2_PSK);
      WiFi.setScanMethod(WIFI_FAST_SCAN);
      WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
      WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
      prewarmStarted = true;
      prewarmStartedAt = millis();
      prewarmSsid = cred->ssid;
      LOG_INF("LIB", "Pre-warming Wi-Fi in background: %s", prewarmSsid.c_str());
    }
  }
#endif
}

void LibrarianAskActivity::onExit() {
  Activity::onExit();
  // Note: ActivityManager invokes onExit() with RenderLock already held;
  // never acquire RenderLock or call requestUpdateAndWait() here.
  if (bleWaiting) cancelPhoneRequest();
  selectionPages.clear();
  backdrop.reset();
  if (wifiWasOffOnEntry && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
}

void LibrarianAskActivity::setLoadingState(const std::string& status, bool triggerFetch, const std::string& question) {
  RenderLock lock;
  if (!question.empty()) pendingQuestion = question;
  statusText = status;
  phase = Phase::Loading;
  pendingFetch = triggerFetch;
}

void LibrarianAskActivity::setErrorState(const std::string& err) {
  RenderLock lock;
  errorText = err;
  phase = Phase::Error;
  pendingFetch = false;
}

bool LibrarianAskActivity::ensureWifiConnected() {
#ifdef SIMULATOR
  return true;
#else
  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setSleep(false);
    return true;
  }

  // Fast-path: if onEnter() already started associating to the last-known AP,
  // give it up to 2.5 s total to finish DHCP before falling back to a full scan!
  if (prewarmStarted) {
    const unsigned long deadline = std::max(millis() + 1800UL, prewarmStartedAt + 3200UL);
    while (WiFi.status() != WL_CONNECTED && static_cast<int32_t>(millis() - deadline) < 0) {
      gpio.update();
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        prewarmStarted = false;
        return false;
      }
      delay(40);
    }
    prewarmStarted = false;
    if (WiFi.status() == WL_CONNECTED) {
      LOG_INF("LIB", "Wi-Fi pre-warm hit: %s (%s)", prewarmSsid.c_str(), WiFi.localIP().toString().c_str());
      if (!prewarmSsid.empty()) WIFI_STORE.setLastConnectedSsid(prewarmSsid);
      return true;
    }
    LOG_INF("LIB", "Pre-warm miss for %s; scanning saved networks", prewarmSsid.c_str());
  }

  WIFI_STORE.loadFromFile();
  const size_t count = WIFI_STORE.getCredentialCount();
  if (count == 0) return false;

  bleCompanion.yieldRadio();
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setMinSecurity(WIFI_AUTH_WPA2_PSK);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.disconnect(false);
  delay(50);

  // Fast scan and deduplicate by broadcast SSID (strongest RSSI) so multi-AP
  // networks are never retried multiple times.
  struct Candidate {
    std::string ssid;
    std::string password;
    int32_t rssi;
  };
  std::vector<Candidate> candidates;
  const int16_t found = WiFi.scanNetworks(false, false);
  for (int16_t i = 0; i < found; ++i) {
    const std::string apSsid = WiFi.SSID(i).c_str();
    if (apSsid.empty()) continue;
    const auto cred = WIFI_STORE.findCredential(apSsid);
    if (!cred) continue;
    const int32_t rssi = WiFi.RSSI(i);
    auto it =
        std::find_if(candidates.begin(), candidates.end(), [&apSsid](const Candidate& c) { return c.ssid == apSsid; });
    if (it == candidates.end()) {
      candidates.push_back({apSsid, cred->password, rssi});
    } else if (rssi > it->rssi) {
      it->rssi = rssi;
    }
  }
  WiFi.scanDelete();

  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) { return a.rssi > b.rssi; });

  // If no saved AP appeared in the quick scan, try a direct probe for any
  // saved iPhone/Hotspot credential (directed probe can catch a waking hotspot).
  if (candidates.empty()) {
    for (size_t c = 0; c < count; ++c) {
      const auto cred = WIFI_STORE.getCredentialAt(c);
      if (!cred || cred->ssid.empty()) continue;
      std::string lower = cred->ssid;
      std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return std::tolower(ch); });
      if (lower.find("iphone") != std::string::npos || lower.find("hotspot") != std::string::npos) {
        candidates.push_back({cred->ssid, cred->password, -120});
      }
    }
  }

  for (const auto& cand : candidates) {
    LOG_INF("LIB", "Joining saved Wi-Fi: %s (rssi=%d)", cand.ssid.c_str(), static_cast<int>(cand.rssi));
    WiFi.disconnect(false);
    WiFi.begin(cand.ssid.c_str(), cand.password.c_str());
    const unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < 7500) {
      gpio.update();
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        return false;
      }
      delay(50);
    }
    if (WiFi.status() == WL_CONNECTED) {
      WIFI_STORE.setLastConnectedSsid(cand.ssid);
      LOG_INF("LIB", "Wi-Fi connected (%s)", WiFi.localIP().toString().c_str());
      return true;
    }
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  return false;
#endif
}

void LibrarianAskActivity::launchVoiceQuestion() {
  launchCustomQuestion(turns.empty() ? "Ask Librarian" : "Follow up", /*byVoice=*/true);
}

void LibrarianAskActivity::launchCustomQuestion(const char* title, const bool byVoice) {
  // The pre-warm join is ours to drop if dictation needs the radio.
  auto kb = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, title, "", 0, InputType::Text,
                                                     /*dictation=*/true, /*speculativeWifi=*/wifiWasOffOnEntry,
                                                     /*askByVoice=*/byVoice);
  if (!kb) {
    setErrorState("Out of memory opening keyboard.");
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(kb), [this](const ActivityResult& result) {
#ifndef SIMULATOR
    if (WiFi.getMode() == WIFI_MODE_NULL) prewarmStarted = false;
#endif
    if (!result.isCancelled) {
      const auto& kr = std::get<KeyboardResult>(result.data);
      if (!kr.text.empty()) {
        startPrompt(kr.text);
        return;
      }
    }
    requestUpdate();
  });
}

void LibrarianAskActivity::beginRequest(const std::string& question) {
  const std::string key = ctx.bookTitle + '\n' + ctx.selection + '\n' + question + '\n' + std::to_string(turns.size());
  if (key != unansweredKey) {
    char id[20];
    std::snprintf(id, sizeof(id), "p%08lx%08lx", static_cast<unsigned long>(esp_random()),
                  static_cast<unsigned long>(esp_random()));
    unansweredKey = key;
    unansweredId = id;
  }
  requestId = unansweredId;
}

void LibrarianAskActivity::retryQuestion() {
  setLoadingState(bleCompanion.isConnected() ? "Asking via iPhone..." : "Connecting to Wi-Fi...", true,
                  pendingQuestion);
  requestUpdate();
}

Rect LibrarianAskActivity::errorKey(const bool retry) const {
  const int width = (renderer.getScreenWidth() - 2 * kSheetMargin - kKeyGap) / 2;
  const int y = renderer.getScreenHeight() - kKeyH - kSheetMargin;
  return Rect{retry ? renderer.getScreenWidth() - kSheetMargin - width : kSheetMargin, y, width, kKeyH};
}

void LibrarianAskActivity::askQuestion(const std::string& question) {
  beginRequest(question);
  const bool skipPhone = wifiOnly;
  wifiOnly = false;
  if (!skipPhone && startPhoneAsk(question)) return;

  std::string baseUrl;
  std::string token;
  if (!loadConfig(baseUrl, token)) {
    setErrorState("Missing /.crosspoint/librarian.json (url + token).");
    requestUpdateAndWait();
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    // Only paint "Connecting to Wi-Fi..." if pre-warm didn't already connect.
    setLoadingState("Connecting to Wi-Fi...", false);
    requestUpdateAndWait();
    if (!ensureWifiConnected()) {
      // Fall back to interactive Wi-Fi picker once (autoConnect=false so user
      // immediately sees the network list instead of retrying the same APs).
      startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput, false),
                             [this, question](const ActivityResult& res) {
                               if (res.isCancelled || WiFi.status() != WL_CONNECTED) {
                                 if (wifiWasOffOnEntry && WiFi.getMode() != WIFI_MODE_NULL) {
                                   WiFi.disconnect(true);
                                   WiFi.mode(WIFI_OFF);
                                 }
                                 setErrorState("Could not connect to Wi-Fi.");
                                 requestUpdate();
                                 return;
                               }
                               setLoadingState("Asking Librarian...", true, question);
                               requestUpdate();
                             });
      return;
    }
    setLoadingState("Asking Librarian...", false);
    requestUpdateAndWait();
  } else {
#ifndef SIMULATOR
    WiFi.setSleep(false);
#endif
    // Already connected (via speculative pre-warm!): avoid a second redundant refresh
    // if the screen already shows "Asking Librarian...".
    bool needPaint = false;
    {
      RenderLock lock;
      if (statusText != "Asking Librarian..." || phase != Phase::Loading) {
        statusText = "Asking Librarian...";
        phase = Phase::Loading;
        needPaint = true;
      }
    }
    if (needPaint) requestUpdateAndWait();
  }

  const std::string payload = buildAskPayload(question);

  const std::string endpoint = baseUrl + "/v1/ask?format=json";
  LOG_INF("LIB", "POST %s (%zu B payload)", endpoint.c_str(), payload.size());
  freeink::SecureHttpClient http;
  http.setInsecure();
  http.setReuse(false);
  http.setTimeout(kRequestTimeoutMs);
  http.setUserAgent("CrossPoint-Picco");

  if (!http.begin(endpoint.c_str())) {
    LOG_ERR("LIB", "http.begin failed for %s", endpoint.c_str());
    setErrorState("Failed to initialize HTTPS request.");
    requestUpdateAndWait();
    return;
  }
  http.addHeader("Authorization", "Bearer " + token);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");

  const unsigned long t0 = millis();
  bool userCancelled = false;
  bool deadlineHit = false;
  bool bodyTruncated = false;
  std::string body;
  body.reserve(4096);

  const auto onData = [&body, &bodyTruncated](const uint8_t* data, size_t len) -> bool {
    if (body.size() + len > kMaxResponseBytes) {
      bodyTruncated = true;
      return false;
    }
    body.append(reinterpret_cast<const char*>(data), len);
    return true;
  };
  const auto shouldAbort = [this, t0, &userCancelled, &deadlineHit]() -> bool {
    if ((millis() - t0) >= kRequestDeadlineMs) {
      deadlineHit = true;
      return true;
    }
    gpio.update();
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      userCancelled = true;
      return true;
    }
    return false;
  };

  const int code =
      http.sendRequest("POST", reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), onData, shouldAbort);
  const bool complete = http.responseComplete();
  http.end();

#ifndef SIMULATOR
  // Re-enable Wi-Fi modem sleep while the user reads the answer (saves power
  // while keeping follow-up questions instant without re-associating).
  if (WiFi.status() == WL_CONNECTED) WiFi.setSleep(true);
#endif

  LOG_INF("LIB", "HTTP %d in %lu ms (%zu B body, complete=%d)", code, millis() - t0, body.size(),
          static_cast<int>(complete));

  if (userCancelled) {
    {
      RenderLock lock;
      phase = turns.empty() ? Phase::PickPrompt : Phase::ShowingAnswer;
    }
    requestUpdateAndWait();
    return;
  }
  if (deadlineHit) {
    setErrorState("Librarian timed out. Tap to return.");
    requestUpdateAndWait();
    return;
  }
  if (bodyTruncated) {
    setErrorState("Librarian response exceeded 32 KB limit.");
    requestUpdateAndWait();
    return;
  }
  if (code != 200 || !complete) {
    JsonDocument errDoc;
    std::string serverMsg;
    if (!body.empty() && deserializeJson(errDoc, body) == DeserializationError::Ok) {
      serverMsg = errDoc["message"] | "";
    }
    char buf[160];
    if (!serverMsg.empty()) {
      std::snprintf(buf, sizeof(buf), "Librarian error (%d): %s", code, serverMsg.c_str());
    } else if (code == 200 && !complete) {
      std::snprintf(buf, sizeof(buf), "Incomplete response from Librarian. Retry.");
    } else {
      std::snprintf(buf, sizeof(buf), "Request failed (HTTP %d). Check server/network.", code);
    }
    setErrorState(buf);
    requestUpdateAndWait();
    return;
  }

  JsonDocument respDoc;
  if (deserializeJson(respDoc, body) != DeserializationError::Ok) {
    LOG_ERR("LIB", "JSON parse failed: %.120s", body.c_str());
    setErrorState("Invalid JSON response from Librarian.");
    requestUpdateAndWait();
    return;
  }
  const char* text = respDoc["text"] | "";
  if (text[0] == '\0') {
    setErrorState("Librarian returned an empty response.");
    requestUpdateAndWait();
    return;
  }

  showAnswer(question, text);
  requestUpdateAndWait();
}

void LibrarianAskActivity::showAnswer(const std::string& question, const std::string& text) {
  RenderLock lock;
  turns.push_back({question, text});
  unansweredKey.clear();
  backdrop.reset();  // follow-ups sit over the answer
  answerText = text;
  repaginateAnswer();
  currentPage = 0;
  phase = Phase::ShowingAnswer;
  LOG_INF("LIB", "Answer ready: %zu chars, %zu pages", answerText.size(), answerPages.size());
}

// The exact Librarian POST /v1/ask?format=json body; the phone relays the same object.
std::string LibrarianAskActivity::buildAskPayload(const std::string& question) const {
  std::string payload;
  size_t history = std::min(turns.size(), kMaxHistoryTurns);
  while (true) {
    JsonDocument reqDoc;
    reqDoc["bookTitle"] = ctx.bookTitle;
    reqDoc["bookAuthor"] = ctx.bookAuthor;
    reqDoc["chapterTitle"] = ctx.chapterTitle;
    reqDoc["spoilerGuard"] = true;
    reqDoc["requestId"] = requestId;
    reqDoc["progress"] = ctx.progress;

    JsonArray entries = reqDoc["entries"].to<JsonArray>();
    if (history > 0) {
      JsonObject entry = entries.add<JsonObject>();
      entry["quote"] = utf8Head(ctx.selection, 500);
      entry["at"] = ctx.progress;
      JsonArray msgs = entry["messages"].to<JsonArray>();
      for (size_t i = turns.size() - history; i < turns.size(); ++i) {
        JsonObject u = msgs.add<JsonObject>();
        u["role"] = "user";
        u["content"] = turns[i].question;
        JsonObject a = msgs.add<JsonObject>();
        a["role"] = "assistant";
        a["content"] = turns[i].answer;
      }
    }

    JsonObject cur = reqDoc["current"].to<JsonObject>();
    cur["question"] = question;
    cur["selection"] = utf8Head(ctx.selection, 3000);
    if (!ctx.contextBefore.empty()) cur["contextBefore"] = utf8Tail(ctx.contextBefore, 1600);
    if (!ctx.contextAfter.empty()) cur["contextAfter"] = utf8Head(ctx.contextAfter, 1600);

    payload.clear();
    serializeJson(reqDoc, payload);
    if (payload.size() <= kMaxPayloadBytes || history == 0) return payload;
    --history;  // drop the oldest turn until the body fits a companion message
  }
}

void LibrarianAskActivity::beginPhoneWait(PhoneRequest request, const char* status) {
  bleCompanion.clearAskEvents();
  {
    RenderLock lock;
    phone = std::move(request);
    phone.lastEventMs = millis();
    statusText = status;
    phase = Phase::Loading;
    pendingFetch = false;
    bleWaiting = true;
    phoneRepaintPending = false;
  }
  phonePaintedMs = millis();
  requestUpdate(true);  // paint before the send below blocks
}

bool LibrarianAskActivity::startPhoneAsk(const std::string& question) {
  if (!bleCompanion.isConnected()) return false;
  PhoneRequest request;
  request.id = bleCompanion.nextRequestId('a');
  request.question = question;
  const std::string id = request.id;
  const std::string payload = buildAskPayload(question);
  beginPhoneWait(std::move(request), "Asking via iPhone...");
  if (bleCompanion.sendAsk(id, payload)) return true;
  LOG_ERR("LIB", "Phone send failed; using Wi-Fi");
  bleWaiting = false;
  return false;
}

// No RenderLock: onExit() calls this with the lock held.
void LibrarianAskActivity::cancelPhoneRequest() {
  bleCompanion.sendAskCancel(phone.id);
  bleWaiting = false;
}

void LibrarianAskActivity::leavePhoneWait() {
  {
    RenderLock lock;
    phase = turns.empty() ? Phase::PickPrompt : Phase::ShowingAnswer;
  }
  requestUpdate();
}

// The link dropped or the phone went quiet: ask over Wi-Fi.
void LibrarianAskActivity::phoneRequestFailed(const std::string& reason) {
  bleWaiting = false;
  const std::string question = phone.question;
  if (!question.empty() && Storage.exists(CONFIG_PATH)) {
    LOG_INF("LIB", "%s Falling back to Wi-Fi", reason.c_str());
    wifiOnly = true;
    setLoadingState((WiFi.status() == WL_CONNECTED) ? "Asking Librarian..." : "Connecting to Wi-Fi...", true, question);
  } else {
    setErrorState(reason);
  }
  requestUpdate();
}

bool LibrarianAskActivity::handlePhoneEvent(const BleAskEvent& event) {
  if (event.id != phone.id) return false;  // a cancelled or earlier request
  if (event.type == BleAskEvent::Type::Done) {
    if (event.text.empty()) {
      bleWaiting = false;
      setErrorState("Librarian returned an empty response.");
    } else {
      bleWaiting = false;
      showAnswer(phone.question, event.text);
    }
    requestUpdate();
    return true;
  }
  if (event.type == BleAskEvent::Type::Error) {
    bleWaiting = false;
    setErrorState(event.text.empty() ? std::string("The iPhone could not get an answer.") : event.text);
    requestUpdate();
    return true;
  }

  if (event.type != BleAskEvent::Type::Delta) return false;  // voice events are for the keyboard
  RenderLock lock;
  phone.lastEventMs = millis();
  phone.preview += event.text;
  if (phone.preview.size() > kMaxPreviewBytes) phone.preview = utf8Tail(phone.preview, kMaxPreviewBytes / 2);
  statusText = "Answering...";
  phoneRepaintPending = true;
  return false;
}

void LibrarianAskActivity::loopPhoneWait() {
  BleAskEvent event;
  while (bleCompanion.popAskEvent(event)) {
    if (handlePhoneEvent(event)) return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    cancelPhoneRequest();
    leavePhoneWait();
    return;
  }
  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    if (ty >= renderer.getScreenHeight() - kPhoneCancelH) {
      cancelPhoneRequest();
      leavePhoneWait();
    }
    return;
  }

  if (!bleCompanion.isConnected()) {
    phoneRequestFailed("iPhone disconnected.");
    return;
  }
  if (millis() - phone.lastEventMs >= kPhoneAnswerTimeoutMs) {
    cancelPhoneRequest();
    phoneRequestFailed("The iPhone did not answer.");
    return;
  }
  // Coalesce streamed updates: each repaint takes the panel a few hundred ms.
  if (phoneRepaintPending && millis() - phonePaintedMs >= kPhoneRepaintMs) {
    phoneRepaintPending = false;
    phonePaintedMs = millis();
    requestUpdate();
  }
}

void LibrarianAskActivity::repaginateAnswer() {
  answerPages.clear();
  const Rect area = answerArea();
  const int maxW = area.width;
  const int maxLinesPerPage = std::max(4, area.height / answerLineHeight());

  std::string passage = ctx.selection;
  std::replace_if(
      passage.begin(), passage.end(), [](const char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
  renderer.ensureSdCardFontReady(fontId, passage.c_str(), 0x0F);
  quoteLines =
      renderer.wrappedText(fontId, passage.c_str(), maxW - kQuoteIndent, kQuoteMaxLines, EpdFontFamily::ITALIC);

  renderer.ensureSdCardFontReady(fontId, answerText.c_str(), 0x0F);
  std::vector<markdown::Line> page;
  for (auto& line : markdown::layout(answerText, maxW, textMetrics(fontId))) {
    if (page.empty() && line.spans.empty()) continue;
    page.push_back(std::move(line));
    // The quote takes room from the first page only.
    const int room =
        answerPages.empty() ? std::max(4, (area.height - quoteHeight()) / answerLineHeight()) : maxLinesPerPage;
    if (static_cast<int>(page.size()) >= room) {
      answerPages.push_back(std::move(page));
      page.clear();
    }
  }
  if (!page.empty()) answerPages.push_back(std::move(page));
  if (answerPages.empty()) answerPages.push_back({markdown::Line{{markdown::Span{"(No response)"}}}});
}

void LibrarianAskActivity::startAnswerSelection(const int touchX, const int touchY) {
  if (currentPage < 0 || currentPage >= static_cast<int>(answerPages.size())) return;

  {
    RenderLock lock;
    selectionPages.clear();
    const int lineH = answerLineHeight();

    // Every page of the answer, so a selection can run across them.
    for (size_t pageIndex = 0; pageIndex < answerPages.size(); ++pageIndex) {
      auto page = makeUniqueNoThrow<Page>();
      if (!page) return;
      const auto& lines = answerPages[pageIndex];
      const int top = pageIndex == 0 ? quoteHeight() : 0;  // the quote sits above the first page

      for (size_t row = 0; row < lines.size(); ++row) {
        std::vector<std::string> words;
        std::vector<int16_t> positions;
        std::vector<EpdFontFamily::Style> styles;
        std::vector<TextBlock::SourceRange> ranges;

        // A style change inside a word makes two boxes with touching ranges,
        // which the selection joins without a space.
        for (const auto& span : lines[row].spans) {
          const auto style = static_cast<EpdFontFamily::Style>(span.style);
          int x = span.x;
          size_t i = 0;
          while (i < span.text.size()) {
            size_t end = span.text.find(' ', i);
            if (end == std::string::npos) end = span.text.size();
            std::string w = span.text.substr(i, end - i);
            if (!w.empty()) {
              positions.push_back(static_cast<int16_t>(x));
              x += renderer.getTextAdvanceX(fontId, w.c_str(), style);
              words.push_back(std::move(w));
              styles.push_back(style);
              ranges.push_back({span.start + static_cast<uint32_t>(i), span.start + static_cast<uint32_t>(end)});
            }
            x += renderer.getSpaceWidth(fontId, style);
            i = end + 1;
          }
        }
        if (words.empty()) continue;

        BlockStyle bs;
        auto block =
            makeUniqueNoThrow<TextBlock>(words, positions, styles, std::vector<uint8_t>{}, std::vector<uint16_t>{}, bs,
                                         std::vector<std::string>{}, std::vector<TextBlock::LinkSpan>{}, ranges);
        if (!block || !block->valid()) continue;
        auto elem = makeUniqueNoThrow<PageLine>(std::move(block), 0, static_cast<int16_t>(top + row * lineH));
        if (elem) page->elements.push_back(std::move(elem));
      }
      selectionPages.push_back(std::move(page));
    }
    if (selectionPages[currentPage]->elements.empty()) return;
  }

  ClipSelectionActivity::Selection emptySel{};
  auto sel = makeUniqueNoThrow<ClipSelectionActivity>(renderer, mappedInput,
                                                      std::span<const std::unique_ptr<Page>>(selectionPages),
                                                      answerArea().x, answerArea().y, emptySel, touchX, touchY);
  if (!sel) {
    RenderLock lock;
    selectionPages.clear();
    return;
  }
  sel->allowAsk();
  const auto page = static_cast<uint16_t>(currentPage);
  sel->setInitialSelection({page, page, 0, 0, true});  // open on the page being read
  startActivityForResult(std::move(sel), [this](const ActivityResult& result) {
    RenderLock lock;
    selectionPages.clear();
    if (result.isCancelled) return;
    const auto& clip = std::get<ClippingResult>(result.data);
    if (clip.text.empty()) return;
    if (clip.action == ClippingResult::Action::Lookup) {
      pendingNestedLookup = clip.text;
    } else {
      pendingNestedAsk = clip.text;
      pendingNestedStart = clip.startOffset;
      pendingNestedEnd = clip.endOffset;
    }
  });
}

void LibrarianAskActivity::launchNestedLookup(const std::string& word) {
  auto dict = makeUniqueNoThrow<Dictionary>();
  if (!dict || !dict->open(SETTINGS.dictionaryName)) {
    {
      RenderLock lock;
      toastText = "Dictionary not available";
      toastUntilMs = millis() + 1800;
    }
    requestUpdate();
    return;
  }
  std::string definition;
  std::string headword;
  Dictionary::LookupResult res = Dictionary::LookupResult::NotFound;
  const bool found = dict->lookup(word.c_str(), definition, headword, &res);
  if (!found) {
    {
      RenderLock lock;
      toastText = "Not found: " + utf8Head(word, 28);
      toastUntilMs = millis() + 1800;
    }
    requestUpdate();
    return;
  }
  const bool isHtml = dict->definitionsAreHtml();
  auto defAct = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInput, std::move(headword),
                                                                std::move(definition), isHtml);
  std::string queryCopy = word;
  if (!defAct || !defAct->enableOwnedLookup(std::move(dict), std::move(queryCopy))) {
    {
      RenderLock lock;
      toastText = "Low memory opening definition";
      toastUntilMs = millis() + 1800;
    }
    requestUpdate();
    return;
  }
  defAct->setAskContext(ctx);
  startActivityForResult(std::move(defAct), [this](const ActivityResult&) { requestUpdate(); });
}

// The answer in the coordinates selections are reported in (markdown::Span::start).
std::string LibrarianAskActivity::laidOutAnswer() const {
  std::string text;
  for (const auto& page : answerPages) {
    for (const auto& line : page) {
      for (const auto& span : line.spans) {
        if (text.size() < span.start + span.text.size()) text.resize(span.start + span.text.size(), ' ');
        text.replace(span.start, span.text.size(), span.text);
      }
    }
  }
  return text;
}

void LibrarianAskActivity::launchNestedAsk(const std::string& selection, const uint32_t start, const uint32_t end) {
  LibrarianAskContext nested = ctx;
  nested.selection = selection;
  const std::string answer = laidOutAnswer();
  const bool placed = start <= end && end <= answer.size();
  // Sent as the text around the highlight, so it must say that this is not the book. The server keeps the last
  // 1600 bytes of contextBefore: the note and the answer text together stay under that.
  nested.contextBefore =
      "(The highlight is from your previous answer, not from the book. That answer was about this "
      "passage of the book: \"" +
      utf8Head(ctx.selection, 300) + "\")\n\nThe answer up to the highlight:\n" +
      utf8Tail(placed ? answer.substr(0, start) : answer, 900);
  nested.contextAfter = placed ? answer.substr(end) : std::string();
  auto ask = makeUniqueNoThrow<LibrarianAskActivity>(renderer, mappedInput, std::move(nested));
  if (!ask) {
    {
      RenderLock lock;
      toastText = "Low memory opening nested Ask AI";
      toastUntilMs = millis() + 1800;
    }
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(ask), [this](const ActivityResult&) { requestUpdate(); });
}

void LibrarianAskActivity::loop() {
  if (!pendingNestedLookup.empty()) {
    std::string w;
    {
      RenderLock lock;
      w = std::move(pendingNestedLookup);
      pendingNestedLookup.clear();
    }
    launchNestedLookup(w);
    return;
  }
  if (!pendingNestedAsk.empty()) {
    std::string s;
    {
      RenderLock lock;
      s = std::move(pendingNestedAsk);
      pendingNestedAsk.clear();
    }
    launchNestedAsk(s, pendingNestedStart, pendingNestedEnd);
    return;
  }
  if (toastUntilMs != 0 && millis() >= toastUntilMs) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) {
      toastUntilMs = 0;
      toastText.clear();
      requestUpdate();
    }
  }

  // The first sheet lies over a picture of the book page, so it waits until there is an answer to turn.
  const bool overBook = phase == Phase::PickPrompt && turns.empty();
  if (SETTINGS.orientation != shownOrientation && !overBook && phase != Phase::Art) return turn();

  if (bleWaiting) {
    loopPhoneWait();
    return;
  }

  if (pendingFetch && phase == Phase::Loading) {
    pendingFetch = false;
    const std::string q = pendingQuestion;
    artMode() ? runArt() : askQuestion(q);
    return;
  }

  if (phase == Phase::Art) {
    loopArt();
    return;
  }

  if (phase == Phase::PickPrompt) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      leaveSheet();
      return;
    }
    const Sheet sheet = computeSheet();
    selectedPrompt = std::min(selectedPrompt, sheet.items() - 1);
    const bool previous = mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                          mappedInput.wasReleased(MappedInputManager::Button::Left);
    const bool next = mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                      mappedInput.wasReleased(MappedInputManager::Button::Right);
    if (previous || next) {
      if (cursorShown) selectedPrompt = (selectedPrompt + (next ? 1 : sheet.items() - 1)) % sheet.items();
      cursorShown = true;
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      if (cursorShown) {
        activate(sheet, selectedPrompt);
      } else {
        cursorShown = true;
        requestUpdate();
      }
      return;
    }
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      if (ty < sheet.top) {
        leaveSheet();
        return;
      }
      for (int item = 0; item < sheet.items(); ++item) {
        const Rect r = sheet.cell(item);
        if (tx >= r.x && tx < r.x + r.width && ty >= r.y && ty < r.y + r.height) {
          activate(sheet, item);
          break;
        }
      }
    }
    return;
  }

  if (phase == Phase::Error) {
    int tx = 0, ty = 0;
    const bool canRetry = !pendingQuestion.empty();
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      canRetry ? retryQuestion() : finish();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      finish();
    } else if (mappedInput.wasScreenTapped(tx, ty)) {
      const Rect r = errorKey(true);
      canRetry&& tx >= r.x&& ty >= r.y ? retryQuestion() : finish();
    }
    return;
  }

  if (phase == Phase::ShowingAnswer) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      finish();
      return;
    }
    // Long-press any word/phrase in the AI answer to open nested Lookup / Ask AI!
    int lx = 0, ly = 0;
    if (SETTINGS.touchReaderControls && mappedInput.wasScreenLongPress(lx, ly)) {
      const int screenH = renderer.getScreenHeight();
      if (ly >= answerArea().y && ly < screenH - kFollowUpTapH) {
        haptic_feedback::touchAction(true);
        startAnswerSelection(lx, ly);
        return;
      }
    }
    const int pageCount = static_cast<int>(answerPages.size());
    const auto swipe = mappedInput.wasSwipe();
    // Respect user's reader side-button layout AND orientation-swap setting so
    // the rightward button in landscape goes forward and the leftward goes back.
    if (mappedInput.wasReleased(MappedInputManager::Button::PageForward) ||
        mappedInput.wasReleased(MappedInputManager::Button::Right) || swipe == MappedInputManager::SwipeDir::Left) {
      if (currentPage + 1 < pageCount) {
        ++currentPage;
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::PageBack) ||
        mappedInput.wasReleased(MappedInputManager::Button::Left) || swipe == MappedInputManager::SwipeDir::Right) {
      if (currentPage > 0) {
        --currentPage;
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      showFollowUp();
      return;
    }
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      const int chunk = chunked_scrollbar::pageAt(answerScrollTrack(), tx, ty, pageCount);
      if (chunk >= 0) {
        currentPage = chunk;
        requestUpdate();
      } else if (ty >= renderer.getScreenHeight() - kFollowUpTapH) {
        if (tx < renderer.getScreenWidth() / 2) {
          finish();
        } else {
          showFollowUp();
        }
      } else if (tx < renderer.getScreenWidth() / 3) {
        if (currentPage > 0) {
          --currentPage;
          requestUpdate();
        }
      } else if (currentPage + 1 < pageCount) {
        ++currentPage;
        requestUpdate();
      }
    }
  }
}

void LibrarianAskActivity::renderPromptPicker() {
  if (!turns.empty()) {
    renderer.clearScreen();
    drawAnswerPage();
  } else if (backdrop) {
    memcpy(renderer.getFrameBuffer(), backdrop.get(), renderer.getBufferSize());
  } else {
    renderer.clearScreen();
  }
  drawSheet();
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// A rule and a grab handle like the reader menu's sheet, then the prompt keys over the "Ask" band.
void LibrarianAskActivity::drawSheet() {
  const Sheet sheet = computeSheet();
  selectedPrompt = std::min(selectedPrompt, sheet.items() - 1);
  const int screenW = renderer.getScreenWidth();

  renderer.fillRect(0, sheet.top, screenW, renderer.getScreenHeight() - sheet.top, false);
  renderer.fillRect(0, sheet.top, screenW, 4, true);
  renderer.fillRoundedRect((screenW - kSheetGrabberW) / 2, sheet.top + 14, kSheetGrabberW, kSheetGrabberH, 2,
                           Color::Black);

  for (int i = 0; i < sheet.items(); ++i) {
    const Rect r = sheet.cell(i);
    const bool selected = cursorShown && i == selectedPrompt;
    const bool ask = i == sheet.promptCount;
    if (i >= sheet.promptCount) {
      renderer.fillRect(r.x, r.y, r.width, selected ? separate_key::kCursorBorder : separate_key::kBorder, true);
      if (!ask) {
        renderer.fillRect(r.x, r.y, separate_key::kBorder, r.height, true);  // the divider
        separate_key::drawMicrophone(renderer, r);
        continue;
      }
    } else {
      separate_key::drawOutline(renderer, r, selected);
    }
    // The band's furniture lines up with the keys above.
    const Rect inner = ask ? Rect{r.x + kSheetMargin, r.y, r.width - 2 * kSheetMargin, r.height} : r;
    char number[4];
    std::snprintf(number, sizeof(number), "%d", i + 1);
    renderer.drawText(SMALL_FONT_ID, inner.x + kKeyPad, inner.y + 8, number, true);
    separate_key::drawMark(renderer, inner, ask ? KeyMark::Square : sheet.prompts[i]->mark);
    separate_key::drawLabel(renderer, inner, ask ? tr(STR_ASK_OWN) : I18N.get(sheet.prompts[i]->label));
  }
}

void LibrarianAskActivity::renderPhoneWait() {
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int textW = screenW - kAnswerMarginX * 2;
  const int lineH = renderer.getLineHeight(UI_10_FONT_ID) + 4;
  const auto centered = [this, screenW](const int font, const int y, const char* text) {
    renderer.drawText(font, (screenW - renderer.getTextWidth(font, text)) / 2, y, text, true);
  };

  int y = 28;
  centered(UI_12_FONT_ID, y, statusText.c_str());
  y += renderer.getLineHeight(UI_12_FONT_ID) + 12;
  centered(UI_10_FONT_ID, y, "Relayed by iPhone, no Wi-Fi needed");
  y += lineH + 14;

  const std::string& question = phone.question;
  if (!question.empty()) {
    const std::string quoted = "\"" + utf8Head(question, 300) + "\"";
    for (const auto& line : renderer.wrappedText(UI_10_FONT_ID, quoted.c_str(), textW, 3)) {
      renderer.drawText(UI_10_FONT_ID, kAnswerMarginX, y, line.c_str(), true);
      y += lineH;
    }
    y += 10;
  }

  const int bottom = screenH - kPhoneCancelH;
  if (!phone.preview.empty() && bottom - y >= lineH) {
    // The newest text matters: lay out the tail and keep the last lines that fit.
    const std::string tail = utf8Tail(phone.preview, 700);
    renderer.ensureSdCardFontReady(UI_10_FONT_ID, tail.c_str(), 0x0F);
    const auto lines = markdown::layout(tail, textW, textMetrics(UI_10_FONT_ID));
    const size_t fit = static_cast<size_t>((bottom - y) / lineH);
    for (size_t i = lines.size() > fit ? lines.size() - fit : 0; i < lines.size(); ++i) {
      for (const auto& span : lines[i].spans) {
        renderer.drawText(UI_10_FONT_ID, kAnswerMarginX + span.x, y, span.text.c_str(), true,
                          static_cast<EpdFontFamily::Style>(span.style));
      }
      y += lineH;
    }
  }

  const int btnW = 200;
  const int btnH = 44;
  const int bx = (screenW - btnW) / 2;
  const int by = screenH - btnH - 16;
  renderer.drawRoundedRect(bx, by, btnW, btnH, 1, 8, true);
  centered(UI_10_FONT_ID, by + (btnH - renderer.getLineHeight(UI_10_FONT_ID)) / 2, "Cancel");

  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void LibrarianAskActivity::renderLoading() {
  if (bleWaiting) {
    renderPhoneWait();
    return;
  }
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int w = renderer.getTextWidth(UI_12_FONT_ID, statusText.c_str());
  renderer.drawText(UI_12_FONT_ID, (screenW - w) / 2, screenH / 2 - 24, statusText.c_str(), true, EpdFontFamily::BOLD);
  const char* sub = "Claude Sonnet 5.6";
  const int sw = renderer.getTextWidth(UI_10_FONT_ID, sub);
  renderer.drawText(UI_10_FONT_ID, (screenW - sw) / 2, screenH / 2 + 10, sub, true);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// The answer set like a book page, over keys to leave or to follow up.
void LibrarianAskActivity::drawAnswerPage() {
  const Rect area = answerArea();
  const int lineH = answerLineHeight();
  const int screenW = renderer.getScreenWidth();
  int y = area.y;
  if (currentPage == 0 && !quoteLines.empty()) {
    renderer.fillRect(area.x, y, kQuoteRuleW, static_cast<int>(quoteLines.size()) * lineH, true);
    for (const auto& line : quoteLines) {
      renderer.drawText(fontId, area.x + kQuoteIndent, y, line.c_str(), true, EpdFontFamily::ITALIC);
      y += lineH;
    }
    y = area.y + quoteHeight();
  }
  if (currentPage >= 0 && currentPage < static_cast<int>(answerPages.size())) {
    for (const auto& line : answerPages[currentPage]) {
      for (const auto& span : line.spans) {
        renderer.drawText(fontId, area.x + span.x, y, span.text.c_str(), true,
                          static_cast<EpdFontFamily::Style>(span.style));
      }
      y += lineH;
    }
  }

  // Visible ways out and on: the board has no Back button, and gestures are easy to miss.
  const int buttonW = (screenW - 2 * kSheetMargin - kKeyGap) / 2;
  const int buttonY = renderer.getScreenHeight() - kKeyH - kSheetMargin;
  const auto button = [&](const int x, const char* label) {
    separate_key::drawOutline(renderer, Rect{x, buttonY, buttonW, kKeyH}, false);
    separate_key::drawLabel(renderer, Rect{x, buttonY, buttonW, kKeyH}, label);
  };
  button(kSheetMargin, tr(STR_DONE));
  button(screenW - kSheetMargin - buttonW, "Follow up");
  chunked_scrollbar::draw(renderer, answerScrollTrack(), currentPage, static_cast<int>(answerPages.size()));
}

void LibrarianAskActivity::renderAnswer() {
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  drawAnswerPage();

  // Optional transient toast (e.g. dictionary word not found)
  if (!toastText.empty()) {
    const int tw = renderer.getTextWidth(UI_10_FONT_ID, toastText.c_str());
    const int boxW = std::min(screenW - 40, tw + 28);
    const int boxH = 34;
    const int bx = (screenW - boxW) / 2;
    const int by = screenH - 112;
    renderer.fillRoundedRect(bx, by, boxW, boxH, 8, Color::Black);
    renderer.drawText(UI_10_FONT_ID, bx + (boxW - tw) / 2, by + (boxH - renderer.getLineHeight(UI_10_FONT_ID)) / 2,
                      toastText.c_str(), false);
  }

  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void LibrarianAskActivity::renderError() {
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int marginX = 32;
  renderer.drawText(UI_12_FONT_ID, marginX, screenH / 2 - 70, "LIBRARIAN", true, EpdFontFamily::BOLD);
  auto lines = renderer.wrappedText(UI_10_FONT_ID, errorText.c_str(), screenW - marginX * 2, 6);
  int y = screenH / 2 - 30;
  for (const auto& l : lines) {
    renderer.drawText(UI_10_FONT_ID, marginX, y, l.c_str(), true);
    y += renderer.getLineHeight(UI_10_FONT_ID) + 6;
  }
  const auto key = [this](const Rect& r, const char* label) {
    separate_key::drawOutline(renderer, r, false);
    separate_key::drawLabel(renderer, r, label);
  };
  key(errorKey(false), tr(STR_DONE));
  if (!pendingQuestion.empty()) key(errorKey(true), tr(STR_RETRY));
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void LibrarianAskActivity::render(RenderLock&&) {
  switch (phase) {
    case Phase::PickPrompt:
      renderPromptPicker();
      break;
    case Phase::Loading:
      renderLoading();
      break;
    case Phase::ShowingAnswer:
      renderAnswer();
      break;
    case Phase::Error:
      renderError();
      break;
    case Phase::Art:
      renderArt();
      break;
  }
}

// ---- Lock-screen art

namespace {
constexpr uint32_t kArtPollMs = 10000;
constexpr uint32_t kArtWaitMs = 4 * 60 * 1000;
}  // namespace

void LibrarianAskActivity::loopArt() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  int tx = 0, ty = 0;
  const bool tapped = mappedInput.wasScreenTapped(tx, ty);
  const Rect change = errorKey(true);
  const Rect latest = errorKey(false);
  if (tapped && ty >= change.y) {
    if (tx >= change.x) {
      launchArtChange();
    } else if (tx < latest.x + latest.width) {
      artChanging = false;
      setLoadingState("Fetching...", true, "art");
      requestUpdate();
    }
    return;
  }
  if (tapped && ty < 64) {
    finish();
    return;
  }

  if (artPollUntilMs == 0 || static_cast<int32_t>(millis() - artNextPollMs) < 0) return;
  std::string url, token;
  auto result = librarianArt::Result::Failed;
  if (loadConfig(url, token)) {
    result = librarianArt::fetch(url, token, ctx.artBookPath, ctx.bookTitle, ctx.bookAuthor);
  }
  artNextPollMs = millis() + kArtPollMs;
  const bool arrived = result == librarianArt::Result::Updated;
  if (arrived || static_cast<int32_t>(millis() - artPollUntilMs) >= 0) {
    RenderLock lock;
    artPollUntilMs = 0;
    artStatus = arrived ? "Here it is." : "Not ready yet. Try Latest later.";
    requestUpdate();
  }
}

void LibrarianAskActivity::launchArtChange() {
  auto kb = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "What should change?", "", 0,
                                                     InputType::Text, /*dictation=*/true,
                                                     /*speculativeWifi=*/wifiWasOffOnEntry, /*askByVoice=*/false);
  if (!kb) {
    setErrorState("Out of memory opening keyboard.");
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(kb), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      artNote = std::get<KeyboardResult>(result.data).text;  // empty asks for a fresh one
      artChanging = true;
      setLoadingState("Sending...", true, "art");
    }
    requestUpdate();
  });
}

void LibrarianAskActivity::runArt() {
  requestUpdateAndWait();
  const auto back = [this](const char* status) {
    {
      RenderLock lock;
      phase = Phase::Art;
      artStatus = status;
    }
    requestUpdate();
  };
  std::string url, token;
  if (!loadConfig(url, token)) return back("Librarian is not set up.");
  if (WiFi.status() != WL_CONNECTED && !ensureWifiConnected()) return back("Could not connect to Wi-Fi.");

  if (artChanging) {
    if (!librarianArt::requestChange(url, token, ctx.bookTitle, ctx.bookAuthor, artNote)) {
      return back("Request failed. Is this book in your library?");
    }
    // Take what is there now first, so only the redrawn one counts as arriving.
    librarianArt::fetch(url, token, ctx.artBookPath, ctx.bookTitle, ctx.bookAuthor);
    artPollUntilMs = millis() + kArtWaitMs;
    artNextPollMs = millis() + kArtPollMs;
    return back("Drawing. This takes a few minutes.");
  }
  switch (librarianArt::fetch(url, token, ctx.artBookPath, ctx.bookTitle, ctx.bookAuthor)) {
    case librarianArt::Result::Updated:
      return back("Updated.");
    case librarianArt::Result::Unchanged:
      return back("Already the latest.");
    case librarianArt::Result::None:
      return back("None drawn yet.");
    default:
      return back("Could not fetch it.");
  }
}

void LibrarianAskActivity::renderArt() {
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const std::string heading = std::string("< ") + tr(STR_LOCK_ART);
  renderer.drawText(UI_12_FONT_ID, kSheetMargin, 24, heading.c_str(), true, EpdFontFamily::BOLD);

  const int side = std::min(300, std::min(screenW, screenH - 2 * kKeyH));
  const int y = std::max(56, (screenH - side) / 2 - 40);
  bool drawn = false;
  HalFile file;
  if (Storage.openFileForRead("ART", librarianArt::sidecarPath(ctx.artBookPath), file)) {
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      drawn = renderer.drawBitmap1Bit(bitmap, (screenW - side) / 2, y, side, side);
    }
  }
  const auto centered = [this, screenW](const int textY, const char* text) {
    renderer.drawText(UI_10_FONT_ID, (screenW - renderer.getTextWidth(UI_10_FONT_ID, text)) / 2, textY, text, true);
  };
  if (!drawn) centered(y + side / 2, "No art for this book yet");
  if (!artStatus.empty()) centered(std::min(y + side + 16, screenH - kKeyH - kSheetMargin - 32), artStatus.c_str());

  const auto key = [this](const Rect& r, const char* label) {
    separate_key::drawOutline(renderer, r, false);
    separate_key::drawLabel(renderer, r, label);
  };
  key(errorKey(false), "Latest");
  key(errorKey(true), "Change...");
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
