#include "LibrarianAskActivity.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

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

// Strip lightweight markdown emphasis (**bold**, *italic*, `code`) into clean prose
// for e-ink paragraph wrapping.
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
  tokenOut = t;
  return true;
}

void LibrarianAskActivity::onEnter() {
  Activity::onEnter();
  fontId = SETTINGS.getReaderFontId();
  phase = Phase::PickPrompt;
  selectedPrompt = 0;
  requestUpdate();
}

void LibrarianAskActivity::onExit() {
  Activity::onExit();
  if (connectedWifiHere) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    connectedWifiHere = false;
  }
}

bool LibrarianAskActivity::ensureWifiConnected() {
#ifdef SIMULATOR
  return true;
#else
  if (WiFi.status() == WL_CONNECTED) return true;
  WIFI_STORE.loadFromFile();
  const size_t count = WIFI_STORE.getCredentialCount();
  if (count == 0) return false;

  auto normQuotes = [](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
      if (i + 2 < s.size() && static_cast<uint8_t>(s[i]) == 0xE2 && static_cast<uint8_t>(s[i + 1]) == 0x80 &&
          (static_cast<uint8_t>(s[i + 2]) == 0x98 || static_cast<uint8_t>(s[i + 2]) == 0x99)) {
        out.push_back('\'');
        i += 2;
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  };

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setMinSecurity(WIFI_AUTH_WPA2_PSK);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.disconnect(false);
  delay(80);

  // Fast scan first (~1.2 s) so we jump straight to the strongest saved network
  // actually in range (home Wi-Fi at home, iPhone hotspot when away!).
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
    const std::string normAp = normQuotes(apSsid);
    for (size_t c = 0; c < count; ++c) {
      const auto cred = WIFI_STORE.getCredentialAt(c);
      if (!cred || cred->ssid.empty()) continue;
      if (normQuotes(cred->ssid) == normAp) {
        candidates.push_back({apSsid, cred->password, WiFi.RSSI(i)});
        break;
      }
    }
  }
  WiFi.scanDelete();

  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) { return a.rssi > b.rssi; });

  // If no saved AP showed up in the quick scan, still try a direct probe for any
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
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) {
      connectedWifiHere = true;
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
    errorText = "Out of memory opening keyboard.";
    phase = Phase::Error;
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(kb), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      if (turns.empty()) {
        phase = Phase::PickPrompt;
      } else {
        phase = Phase::ShowingAnswer;
      }
      requestUpdate();
      return;
    }
    const auto& kr = std::get<KeyboardResult>(result.data);
    if (kr.text.empty()) {
      phase = turns.empty() ? Phase::PickPrompt : Phase::ShowingAnswer;
      requestUpdate();
      return;
    }
    pendingQuestion = kr.text;
    phase = Phase::Loading;
    statusText = (WiFi.status() == WL_CONNECTED) ? "Asking Librarian..." : "Connecting to Wi-Fi...";
    pendingFetch = true;
    requestUpdate();
  });
}

void LibrarianAskActivity::askQuestion(const std::string& question) {
  std::string baseUrl;
  std::string token;
  if (!loadConfig(baseUrl, token)) {
    errorText = "Missing /.crosspoint/librarian.json (url + token).";
    phase = Phase::Error;
    requestUpdate();
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    {
      RenderLock lock;
      statusText = "Connecting to Wi-Fi...";
    }
    requestUpdateAndWait();
    if (!ensureWifiConnected()) {
      // Fall back to interactive Wi-Fi selection once
      startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                             [this, question](const ActivityResult& res) {
                               if (res.isCancelled || WiFi.status() != WL_CONNECTED) {
                                 errorText = "Could not connect to Wi-Fi.";
                                 phase = Phase::Error;
                                 requestUpdate();
                                 return;
                               }
                               connectedWifiHere = true;
                               pendingQuestion = question;
                               phase = Phase::Loading;
                               statusText = "Asking Librarian...";
                               pendingFetch = true;
                               requestUpdate();
                             });
      return;
    }
  }

  {
    RenderLock lock;
    statusText = "Asking Librarian...";
  }
  requestUpdateAndWait();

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
    entry["quote"] = ctx.selection.substr(0, 500);
    entry["at"] = ctx.progress;
    JsonArray msgs = entry["messages"].to<JsonArray>();
    for (const auto& t : turns) {
      JsonObject u = msgs.add<JsonObject>();
      u["role"] = "user";
      u["content"] = t.question;
      JsonObject a = msgs.add<JsonObject>();
      a["role"] = "assistant";
      a["content"] = t.answer;
    }
  }

  JsonObject cur = reqDoc["current"].to<JsonObject>();
  cur["question"] = question;
  if (turns.empty()) {
    cur["selection"] = ctx.selection.substr(0, 3000);
    if (!ctx.contextBefore.empty()) cur["contextBefore"] = ctx.contextBefore.substr(0, 1600);
    if (!ctx.contextAfter.empty()) cur["contextAfter"] = ctx.contextAfter.substr(0, 1600);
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
    {
      RenderLock lock;
      errorText = "Failed to initialize HTTPS request.";
      phase = Phase::Error;
    }
    requestUpdateAndWait();
    return;
  }
  http.addHeader("Authorization", "Bearer " + token);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");

  const unsigned long t0 = millis();
  const int code = http.POST(payload);
  const std::string body = http.getString();
  http.end();
  LOG_INF("LIB", "HTTP %d in %lu ms (%zu B body)", code, millis() - t0, body.size());

  if (code != 200) {
    JsonDocument errDoc;
    std::string serverMsg;
    if (!body.empty() && deserializeJson(errDoc, body) == DeserializationError::Ok) {
      serverMsg = errDoc["message"] | "";
    }
    char buf[160];
    if (!serverMsg.empty()) {
      std::snprintf(buf, sizeof(buf), "Librarian error (%d): %s", code, serverMsg.c_str());
    } else {
      std::snprintf(buf, sizeof(buf), "Request failed (HTTP %d). Check server/network.", code);
    }
    {
      RenderLock lock;
      errorText = buf;
      phase = Phase::Error;
    }
    requestUpdateAndWait();
    return;
  }

  JsonDocument respDoc;
  if (deserializeJson(respDoc, body) != DeserializationError::Ok) {
    LOG_ERR("LIB", "JSON parse failed: %.120s", body.c_str());
    {
      RenderLock lock;
      errorText = "Invalid JSON response from Librarian.";
      phase = Phase::Error;
    }
    requestUpdateAndWait();
    return;
  }
  const char* text = respDoc["text"] | "";
  if (text[0] == '\0') {
    {
      RenderLock lock;
      errorText = "Librarian returned an empty response.";
      phase = Phase::Error;
    }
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
  const int marginX = 28;
  const int headerH = 56;
  const int footerH = 68;
  const int maxW = screenW - marginX * 2;
  const int bodyH = screenH - headerH - footerH - 16;
  const int lineH = std::max(20, renderer.getLineHeight(fontId) + 4);
  const int maxLinesPerPage = std::max(4, bodyH / lineH);

  std::vector<std::string> allLines;
  size_t pos = 0;
  while (pos < answerText.size()) {
    size_t nl = answerText.find('\n', pos);
    std::string para = (nl == std::string::npos) ? answerText.substr(pos) : answerText.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? answerText.size() : nl + 1;

    // Trim leading/trailing spaces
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

void LibrarianAskActivity::loop() {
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
        pendingQuestion = kPresets[idx].prompt;
        phase = Phase::Loading;
        statusText = (WiFi.status() == WL_CONNECTED) ? "Asking Librarian..." : "Connecting to Wi-Fi...";
        pendingFetch = true;
        requestUpdate();
      }
    };
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      triggerPreset(selectedPrompt);
      return;
    }
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      const int screenW = renderer.getScreenWidth();
      const int screenH = renderer.getScreenHeight();
      const int cardW = std::min(420, screenW - 36);
      const int rowH = 56;
      const int cardH = 122 + kPresetCount * rowH + 58;
      const int cardX = (screenW - cardW) / 2;
      const int cardY = (screenH - cardH) / 2;
      if (tx < cardX || tx > cardX + cardW || ty < cardY || ty > cardY + cardH) {
        finish();
        return;
      }
      const int listTop = cardY + 122;
      if (ty >= listTop && ty < listTop + kPresetCount * rowH) {
        triggerPreset((ty - listTop) / rowH);
        return;
      }
      // Cancel button at bottom of card
      if (ty >= listTop + kPresetCount * rowH) {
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
    const int pageCount = static_cast<int>(answerPages.size());
    const auto swipe = mappedInput.wasSwipe();
    if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
        mappedInput.wasReleased(MappedInputManager::Button::Right) ||
        swipe == MappedInputManager::SwipeDir::Left) {
      if (currentPage + 1 < pageCount) {
        ++currentPage;
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
        mappedInput.wasReleased(MappedInputManager::Button::Left) ||
        swipe == MappedInputManager::SwipeDir::Right) {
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
        // Bottom action bar: [ Prev | Follow up | Next ] or [ Done | Follow up ]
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
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int cardW = std::min(420, screenW - 36);
  const int rowH = 56;
  const int cardH = 122 + kPresetCount * rowH + 58;
  const int cardX = (screenW - cardW) / 2;
  const int cardY = (screenH - cardH) / 2;

  renderer.fillRoundedRect(cardX + 4, cardY + 4, cardW, cardH, 10, Color::Black);
  renderer.fillRoundedRect(cardX, cardY, cardW, cardH, 10, Color::White);
  renderer.drawRoundedRect(cardX, cardY, cardW, cardH, 2, 10, true);

  renderer.drawText(UI_12_FONT_ID, cardX + 20, cardY + 18, "ASK LIBRARIAN", true, EpdFontFamily::BOLD);

  // Quoted snippet preview (2 lines max)
  std::string preview = "\"" + ctx.selection.substr(0, 120) + "\"";
  for (char& c : preview) {
    if (c == '\n' || c == '\r') c = ' ';
  }
  auto snippetLines = renderer.wrappedText(UI_10_FONT_ID, preview.c_str(), cardW - 40, 2);
  int sy = cardY + 52;
  for (const auto& l : snippetLines) {
    renderer.drawText(UI_10_FONT_ID, cardX + 20, sy, l.c_str(), true);
    sy += renderer.getLineHeight(UI_10_FONT_ID) + 2;
  }

  renderer.fillRect(cardX + 16, cardY + 114, cardW - 32, 1, true);

  const int listTop = cardY + 122;
  for (int i = 0; i < kPresetCount; ++i) {
    const int ry = listTop + i * rowH;
    const bool sel = (i == selectedPrompt);
    renderer.fillRoundedRect(cardX + 14, ry + 5, cardW - 28, rowH - 10, 8, sel ? Color::Black : Color::White);
    renderer.drawRoundedRect(cardX + 14, ry + 5, cardW - 28, rowH - 10, 1, 8, true);
    const int textY = ry + (rowH - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
    renderer.drawText(UI_12_FONT_ID, cardX + 30, textY, kPresets[i].label, !sel);
  }

  const int cancelY = listTop + kPresetCount * rowH + 14;
  const char* cancelLbl = "Cancel";
  const int cw = renderer.getTextWidth(UI_10_FONT_ID, cancelLbl);
  renderer.drawText(UI_10_FONT_ID, cardX + (cardW - cw) / 2, cancelY, cancelLbl, true);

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
  const int marginX = 28;

  // Header
  renderer.drawText(UI_12_FONT_ID, marginX, 16, "LIBRARIAN", true, EpdFontFamily::BOLD);
  char pg[24];
  std::snprintf(pg, sizeof(pg), "%d / %d", currentPage + 1, static_cast<int>(answerPages.size()));
  const int pgW = renderer.getTextWidth(UI_10_FONT_ID, pg);
  renderer.drawText(UI_10_FONT_ID, screenW - marginX - pgW, 18, pg, true);
  renderer.fillRect(marginX, 48, screenW - marginX * 2, 1, true);

  // Body lines
  const int lineH = std::max(20, renderer.getLineHeight(fontId) + 4);
  int y = 62;
  if (currentPage >= 0 && currentPage < static_cast<int>(answerPages.size())) {
    for (const auto& line : answerPages[currentPage]) {
      if (!line.empty()) {
        renderer.drawText(fontId, marginX, y, line.c_str(), true);
      }
      y += lineH;
    }
  }

  // Bottom bar
  const int barY = screenH - 64;
  renderer.fillRect(marginX, barY - 6, screenW - marginX * 2, 1, true);
  const int btnW = (screenW - marginX * 2 - 20) / 3;
  const int btnH = 44;
  const char* leftLbl = (currentPage > 0) ? "< Prev" : "Done";
  const char* midLbl = "Follow up";
  const char* rightLbl = (currentPage + 1 < static_cast<int>(answerPages.size())) ? "Next >" : "Done";
  const char* labels[3] = {leftLbl, midLbl, rightLbl};
  for (int i = 0; i < 3; ++i) {
    const int bx = marginX + i * (btnW + 10);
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
