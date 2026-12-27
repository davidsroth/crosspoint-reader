#include "LibrarianAskActivity.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Epub/Page.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <Utf8.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/ClipSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/Dictionary.h"

extern HalGPIO gpio;

namespace {

struct PromptPreset {
  const char* label;
  const char* prompt;
};

constexpr PromptPreset kPresets[] = {
    {"Explain passage", "Explain this passage clearly in context."},
    {"Context & references", "Explain any historical, literary, or conceptual references here."},
    {"Why it matters", "What is the significance of this passage to the book's argument or story?"},
    {"Critique / counterarguments", "What are the strongest criticisms or counterarguments to this idea?"},
    {"Summarize section", "Briefly summarize the section or chapter surrounding this passage."},
    {"Ask a question...", nullptr},
};
constexpr int kPresetCount = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));
constexpr size_t kMaxResponseBytes = 32 * 1024;
constexpr size_t kMaxHistoryTurns = 6;
constexpr unsigned long kRequestDeadlineMs = 40000;
constexpr int kAnswerMarginX = 28;
constexpr int kAnswerHeaderH = 56;
constexpr int kAnswerBodyTop = 62;
constexpr int kAnswerFooterH = 68;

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

// Strip lightweight markdown emphasis (**bold**, `code`) into clean prose for e-ink.
std::string cleanMarkdown(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '*' && i + 1 < in.size() && in[i + 1] == '*') {
      ++i;
      continue;
    }
    if (in[i] == '`') continue;
    if (in[i] == '\r') continue;
    out.push_back(in[i]);
  }
  return out;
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

bool LibrarianAskActivity::isConfigured() { return Storage.exists(CONFIG_PATH); }

LibrarianAskActivity::PromptCardLayout LibrarianAskActivity::computePromptLayout() const {
  PromptCardLayout l;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const bool compact = screenH <= 520;  // Picco landscape (800x480)
  l.cardW = std::min(compact ? 520 : 420, screenW - 28);
  l.snippetLines = compact ? 1 : 2;
  const int headerH = compact ? 84 : 118;
  const int footerH = compact ? 42 : 56;
  const int maxCardH = screenH - 16;
  l.rowH = std::clamp((maxCardH - headerH - footerH) / kPresetCount, 42, 56);
  l.cardH = headerH + kPresetCount * l.rowH + footerH;
  l.cardX = (screenW - l.cardW) / 2;
  l.cardY = std::max(8, (screenH - l.cardH) / 2);
  l.listTop = l.cardY + headerH;
  return l;
}

bool LibrarianAskActivity::loadConfig(std::string& urlOut, std::string& tokenOut) const {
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
  selectedPrompt = 0;
  requestUpdate();

#ifndef SIMULATOR
  // Speculative non-blocking Wi-Fi pre-warm: start associating to the last-known
  // AP in the background while the user picks a preset or types their question.
  // Eliminates the 3-5 s Wi-Fi join wait on submit!
  if (WiFi.status() != WL_CONNECTED) {
    WIFI_STORE.loadFromFile();
    std::string targetSsid = WIFI_STORE.getLastConnectedSsid();
    std::optional<WifiCredential> cred;
    if (!targetSsid.empty()) cred = WIFI_STORE.findCredential(targetSsid);
    if (!cred && WIFI_STORE.getCredentialCount() > 0) cred = WIFI_STORE.getCredentialAt(0);
    if (cred && !cred->ssid.empty()) {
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
  selectionPages.clear();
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
    auto it = std::find_if(candidates.begin(), candidates.end(),
                           [&apSsid](const Candidate& c) { return c.ssid == apSsid; });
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

void LibrarianAskActivity::launchCustomQuestion(const char* title) {
  auto kb = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, title, "");
  if (!kb) {
    setErrorState("Out of memory opening keyboard.");
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(kb), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      {
        RenderLock lock;
        phase = turns.empty() ? Phase::PickPrompt : Phase::ShowingAnswer;
      }
      requestUpdate();
      return;
    }
    const auto& kr = std::get<KeyboardResult>(result.data);
    if (kr.text.empty()) {
      {
        RenderLock lock;
        phase = turns.empty() ? Phase::PickPrompt : Phase::ShowingAnswer;
      }
      requestUpdate();
      return;
    }
    setLoadingState((WiFi.status() == WL_CONNECTED) ? "Asking Librarian..." : "Connecting to Wi-Fi...", true, kr.text);
    requestUpdate();
  });
}

void LibrarianAskActivity::askQuestion(const std::string& question) {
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

  // Assemble exact Librarian POST /v1/ask?format=json payload
  JsonDocument reqDoc;
  reqDoc["bookTitle"] = ctx.bookTitle;
  reqDoc["bookAuthor"] = ctx.bookAuthor;
  reqDoc["chapterTitle"] = ctx.chapterTitle;
  reqDoc["spoilerGuard"] = true;
  reqDoc["progress"] = ctx.progress;

  JsonArray entries = reqDoc["entries"].to<JsonArray>();
  if (!turns.empty()) {
    JsonObject entry = entries.add<JsonObject>();
    entry["quote"] = utf8Head(ctx.selection, 500);
    entry["at"] = ctx.progress;
    JsonArray msgs = entry["messages"].to<JsonArray>();
    const size_t startTurn = (turns.size() > kMaxHistoryTurns) ? (turns.size() - kMaxHistoryTurns) : 0;
    for (size_t i = startTurn; i < turns.size(); ++i) {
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
  if (turns.empty()) {
    cur["selection"] = utf8Head(ctx.selection, 3000);
    if (!ctx.contextBefore.empty()) cur["contextBefore"] = utf8Tail(ctx.contextBefore, 1600);
    if (!ctx.contextAfter.empty()) cur["contextAfter"] = utf8Head(ctx.contextAfter, 1600);
  }

  std::string payload;
  serializeJson(reqDoc, payload);

  const std::string endpoint = baseUrl + "/v1/ask?format=json";
  LOG_INF("LIB", "POST %s (%zu B payload)", endpoint.c_str(), payload.size());
  freeink::SecureHttpClient http;
  http.setInsecure();
  http.setReuse(false);
  http.setTimeout(35000);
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

  const int code = http.sendRequest("POST", reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), onData,
                                    shouldAbort);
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
    setErrorState("Librarian timed out (40 s). Tap to return.");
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

  {
    RenderLock lock;
    turns.push_back({question, text});
    answerText = cleanMarkdown(text);
    repaginateAnswer();
    currentPage = 0;
    phase = Phase::ShowingAnswer;
  }
  LOG_INF("LIB", "Answer ready: %zu chars, %zu pages", answerText.size(), answerPages.size());
  requestUpdateAndWait();
}

void LibrarianAskActivity::repaginateAnswer() {
  answerPages.clear();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int maxW = screenW - kAnswerMarginX * 2;
  const int bodyH = screenH - kAnswerHeaderH - kAnswerFooterH - 16;
  const int lineH = std::max(20, renderer.getLineHeight(fontId) + 4);
  const int maxLinesPerPage = std::max(4, bodyH / lineH);

  std::vector<std::string> allLines;
  size_t pos = 0;
  while (pos < answerText.size()) {
    size_t nl = answerText.find('\n', pos);
    std::string para = (nl == std::string::npos) ? answerText.substr(pos) : answerText.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? answerText.size() : nl + 1;

    while (!para.empty() && para.front() == ' ') para.erase(para.begin());
    while (!para.empty() && para.back() == ' ') para.pop_back();
    if (para.empty()) {
      if (!allLines.empty() && !allLines.back().empty()) allLines.emplace_back("");
      continue;
    }

    auto wrapped = renderer.wrappedText(fontId, para.c_str(), maxW, 64);
    for (auto& line : wrapped) allLines.push_back(std::move(line));
    allLines.emplace_back("");
  }
  while (!allLines.empty() && allLines.back().empty()) allLines.pop_back();

  std::vector<std::string> page;
  for (const auto& line : allLines) {
    if (page.empty() && line.empty()) continue;
    page.push_back(line);
    if (static_cast<int>(page.size()) >= maxLinesPerPage) {
      answerPages.push_back(std::move(page));
      page.clear();
    }
  }
  if (!page.empty()) answerPages.push_back(std::move(page));
  if (answerPages.empty()) answerPages.push_back({"(No response)"});
}

void LibrarianAskActivity::startAnswerSelection(const int touchX, const int touchY) {
  if (currentPage < 0 || currentPage >= static_cast<int>(answerPages.size())) return;

  {
    RenderLock lock;
    selectionPages.clear();
    auto page = makeUniqueNoThrow<Page>();
    if (!page) return;

    const int lineH = std::max(20, renderer.getLineHeight(fontId) + 4);
    const int spaceW = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);
    const auto& lines = answerPages[currentPage];
    uint32_t offset = 0;

    for (size_t row = 0; row < lines.size(); ++row) {
      const std::string& line = lines[row];
      if (line.empty()) continue;

      std::vector<std::string> words;
      std::vector<int16_t> positions;
      std::vector<EpdFontFamily::Style> styles;
      std::vector<TextBlock::SourceRange> ranges;

      int x = 0;
      size_t i = 0;
      while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= line.size()) break;
        const size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
        std::string w = line.substr(start, i - start);
        if (!words.empty()) x += spaceW;
        positions.push_back(static_cast<int16_t>(x));
        x += renderer.getTextAdvanceX(fontId, w.c_str(), EpdFontFamily::REGULAR);
        words.push_back(std::move(w));
        styles.push_back(EpdFontFamily::REGULAR);
        ranges.push_back({offset + static_cast<uint32_t>(start), offset + static_cast<uint32_t>(i)});
      }
      offset += static_cast<uint32_t>(line.size()) + 1;
      if (words.empty()) continue;

      BlockStyle bs;
      auto block = makeUniqueNoThrow<TextBlock>(words, positions, styles, std::vector<uint8_t>{},
                                                std::vector<uint16_t>{}, bs, std::vector<std::string>{},
                                                std::vector<TextBlock::LinkSpan>{}, ranges);
      if (!block || !block->valid()) continue;
      auto elem = makeUniqueNoThrow<PageLine>(std::move(block), 0, static_cast<int16_t>(row * lineH));
      if (elem) page->elements.push_back(std::move(elem));
    }
    if (page->elements.empty()) return;
    selectionPages.push_back(std::move(page));
  }

  ClipSelectionActivity::Selection emptySel{};
  auto sel = makeUniqueNoThrow<ClipSelectionActivity>(renderer, mappedInput,
                                                      std::span<const std::unique_ptr<Page>>(selectionPages),
                                                      kAnswerMarginX, kAnswerBodyTop, emptySel, touchX, touchY);
  if (!sel) {
    RenderLock lock;
    selectionPages.clear();
    return;
  }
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

void LibrarianAskActivity::launchNestedAsk(const std::string& selection) {
  LibrarianAskContext nested = ctx;
  nested.selection = selection;
  nested.contextBefore = "From Librarian's previous answer:\n" + utf8Head(answerText, 1500);
  nested.contextAfter.clear();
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
    launchNestedAsk(s);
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

  if (pendingFetch && phase == Phase::Loading) {
    pendingFetch = false;
    const std::string q = pendingQuestion;
    askQuestion(q);
    return;
  }

  if (phase == Phase::PickPrompt) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      finish();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
        mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      selectedPrompt = (selectedPrompt + kPresetCount - 1) % kPresetCount;
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
        mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      selectedPrompt = (selectedPrompt + 1) % kPresetCount;
      requestUpdate();
      return;
    }
    auto triggerPreset = [this](int idx) {
      if (idx < 0 || idx >= kPresetCount) return;
      if (kPresets[idx].prompt == nullptr) {
        launchCustomQuestion("Ask Librarian");
      } else {
        setLoadingState((WiFi.status() == WL_CONNECTED) ? "Asking Librarian..." : "Connecting to Wi-Fi...", true,
                        kPresets[idx].prompt);
        requestUpdate();
      }
    };
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      triggerPreset(selectedPrompt);
      return;
    }
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      const auto l = computePromptLayout();
      if (tx < l.cardX || tx > l.cardX + l.cardW || ty < l.cardY || ty > l.cardY + l.cardH) {
        finish();
        return;
      }
      if (ty >= l.listTop && ty < l.listTop + kPresetCount * l.rowH) {
        triggerPreset((ty - l.listTop) / l.rowH);
        return;
      }
      if (ty >= l.listTop + kPresetCount * l.rowH) {
        finish();
        return;
      }
    }
    return;
  }

  if (phase == Phase::Error) {
    int tx = 0, ty = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(tx, ty)) {
      finish();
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
      if (ly >= kAnswerHeaderH && ly < screenH - kAnswerFooterH) {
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
      launchCustomQuestion("Follow up");
      return;
    }
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      const int screenW = renderer.getScreenWidth();
      const int screenH = renderer.getScreenHeight();
      if (ty >= screenH - 72) {
        const int third = screenW / 3;
        if (tx < third) {
          if (currentPage > 0) {
            --currentPage;
            requestUpdate();
          } else {
            finish();
          }
        } else if (tx < third * 2) {
          launchCustomQuestion("Follow up");
        } else {
          if (currentPage + 1 < pageCount) {
            ++currentPage;
            requestUpdate();
          } else {
            finish();
          }
        }
      } else if (tx < screenW / 3 && currentPage > 0) {
        --currentPage;
        requestUpdate();
      } else if (tx > (screenW * 2) / 3 && currentPage + 1 < pageCount) {
        ++currentPage;
        requestUpdate();
      } else if (ty < 60) {
        finish();
      }
    }
  }
}

void LibrarianAskActivity::renderPromptPicker() {
  renderer.clearScreen();
  const auto l = computePromptLayout();

  renderer.fillRoundedRect(l.cardX + 4, l.cardY + 4, l.cardW, l.cardH, 10, Color::Black);
  renderer.fillRoundedRect(l.cardX, l.cardY, l.cardW, l.cardH, 10, Color::White);
  renderer.drawRoundedRect(l.cardX, l.cardY, l.cardW, l.cardH, 2, 10, true);

  renderer.drawText(UI_12_FONT_ID, l.cardX + 20, l.cardY + 14, "ASK LIBRARIAN", true, EpdFontFamily::BOLD);

  std::string preview = "\"" + utf8Head(ctx.selection, 120) + "\"";
  for (char& c : preview) {
    if (c == '\n' || c == '\r') c = ' ';
  }
  auto snippetLines = renderer.wrappedText(UI_10_FONT_ID, preview.c_str(), l.cardW - 40, l.snippetLines);
  int sy = l.cardY + 44;
  for (const auto& line : snippetLines) {
    renderer.drawText(UI_10_FONT_ID, l.cardX + 20, sy, line.c_str(), true);
    sy += renderer.getLineHeight(UI_10_FONT_ID) + 2;
  }

  renderer.fillRect(l.cardX + 16, l.listTop - 6, l.cardW - 32, 1, true);

  for (int i = 0; i < kPresetCount; ++i) {
    const int ry = l.listTop + i * l.rowH;
    const bool sel = (i == selectedPrompt);
    const int padY = (l.rowH >= 52) ? 4 : 3;
    renderer.fillRoundedRect(l.cardX + 14, ry + padY, l.cardW - 28, l.rowH - padY * 2, 8,
                             sel ? Color::Black : Color::White);
    renderer.drawRoundedRect(l.cardX + 14, ry + padY, l.cardW - 28, l.rowH - padY * 2, 1, 8, true);
    const int textY = ry + (l.rowH - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
    renderer.drawText(UI_12_FONT_ID, l.cardX + 28, textY, kPresets[i].label, !sel);
  }

  const int footerTop = l.listTop + kPresetCount * l.rowH;
  const int footerH = (l.cardY + l.cardH) - footerTop;
  const char* cancelLbl = "Cancel";
  const int cw = renderer.getTextWidth(UI_10_FONT_ID, cancelLbl);
  const int cy = footerTop + (footerH - renderer.getLineHeight(UI_10_FONT_ID)) / 2;
  renderer.drawText(UI_10_FONT_ID, l.cardX + (l.cardW - cw) / 2, cy, cancelLbl, true);

  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void LibrarianAskActivity::renderLoading() {
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int w = renderer.getTextWidth(UI_12_FONT_ID, statusText.c_str());
  renderer.drawText(UI_12_FONT_ID, (screenW - w) / 2, screenH / 2 - 24, statusText.c_str(), true, EpdFontFamily::BOLD);
  const char* sub = "Claude Sonnet 5.6 · whole-book context";
  const int sw = renderer.getTextWidth(UI_10_FONT_ID, sub);
  renderer.drawText(UI_10_FONT_ID, (screenW - sw) / 2, screenH / 2 + 10, sub, true);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void LibrarianAskActivity::renderAnswer() {
  renderer.clearScreen();
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();

  // Header
  renderer.drawText(UI_12_FONT_ID, kAnswerMarginX, 16, "LIBRARIAN", true, EpdFontFamily::BOLD);
  char pg[24];
  std::snprintf(pg, sizeof(pg), "%d / %d", currentPage + 1, static_cast<int>(answerPages.size()));
  const int pgW = renderer.getTextWidth(UI_10_FONT_ID, pg);
  renderer.drawText(UI_10_FONT_ID, screenW - kAnswerMarginX - pgW, 18, pg, true);
  renderer.fillRect(kAnswerMarginX, 48, screenW - kAnswerMarginX * 2, 1, true);

  // Body lines
  const int lineH = std::max(20, renderer.getLineHeight(fontId) + 4);
  int y = kAnswerBodyTop;
  if (currentPage >= 0 && currentPage < static_cast<int>(answerPages.size())) {
    for (const auto& line : answerPages[currentPage]) {
      if (!line.empty()) {
        renderer.drawText(fontId, kAnswerMarginX, y, line.c_str(), true);
      }
      y += lineH;
    }
  }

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

  // Bottom bar
  const int barY = screenH - 64;
  renderer.fillRect(kAnswerMarginX, barY - 6, screenW - kAnswerMarginX * 2, 1, true);
  const int btnW = (screenW - kAnswerMarginX * 2 - 20) / 3;
  const int btnH = 44;
  const char* leftLbl = (currentPage > 0) ? "< Prev" : "Done";
  const char* midLbl = "Follow up";
  const char* rightLbl = (currentPage + 1 < static_cast<int>(answerPages.size())) ? "Next >" : "Done";
  const char* labels[3] = {leftLbl, midLbl, rightLbl};
  for (int i = 0; i < 3; ++i) {
    const int bx = kAnswerMarginX + i * (btnW + 10);
    const bool accent = (i == 1);
    renderer.fillRoundedRect(bx, barY + 4, btnW, btnH, 8, accent ? Color::Black : Color::White);
    renderer.drawRoundedRect(bx, barY + 4, btnW, btnH, 1, 8, true);
    const int tw = renderer.getTextWidth(UI_10_FONT_ID, labels[i]);
    const int ty = barY + 4 + (btnH - renderer.getLineHeight(UI_10_FONT_ID)) / 2;
    renderer.drawText(UI_10_FONT_ID, bx + (btnW - tw) / 2, ty, labels[i], !accent);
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
  const char* hint = "Tap anywhere to return";
  const int hw = renderer.getTextWidth(UI_10_FONT_ID, hint);
  renderer.drawText(UI_10_FONT_ID, (screenW - hw) / 2, screenH - 72, hint, true);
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
  }
}
