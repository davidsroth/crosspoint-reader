#pragma once

#include <Epub/Page.h>

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"
#include "network/BleCompanion.h"
#include "util/MarkdownText.h"

struct LibrarianAskContext {
  std::string bookTitle;
  std::string bookAuthor;
  std::string chapterTitle;
  std::string selection;
  std::string contextBefore;
  std::string contextAfter;
  float progress = 0.0f;
  // Set to open the book's lock-screen art instead of the question sheet.
  std::string artBookPath;
};

struct LibrarianPrompt;  // a row: label and the prompt it sends

// On-highlight AI reading companion backed by the user's Librarian server
// (POST /v1/ask?format=json with Bearer token from /.crosspoint/librarian.json).
// With a phone companion connected over BLE the phone asks the server instead, without Wi-Fi.
// Supports nested Ask AI and offline Wiktionary definitions by long-pressing
// any word or phrase inside an answer page.
class LibrarianAskActivity final : public Activity {
 public:
  static constexpr const char* CONFIG_PATH = "/.crosspoint/librarian.json";

  LibrarianAskActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, LibrarianAskContext ctx);

  static bool isConfigured();
  static bool loadConfig(std::string& urlOut, std::string& tokenOut);
  // A usable librarian.json: what the device needs to reach the server itself.
  static bool hasServer();

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isReaderActivity() const override { return true; }
  bool preventAutoSleep() override { return bleWaiting || artPollUntilMs != 0; }

 private:
  enum class Phase : uint8_t { PickPrompt, Loading, ShowingAnswer, Error, Art };

  struct Turn {
    std::string question;
    std::string answer;
  };

  // The bottom sheet: a two-column grid of prompts over a full-width "Ask…".
  struct Sheet {
    std::array<const LibrarianPrompt*, 5> prompts{};
    int promptCount = 0;
    int top = 0;
    Rect grid;  // prompts and the "Ask…" row
    int rowH = 0;
    bool mic = false;
    int rows() const { return (promptCount + 1) / 2 + 1; }
    int items() const { return promptCount + 1 + (mic ? 1 : 0); }  // prompts, "Ask…", mic
    Rect cell(int item) const;
  };

  // A request the phone is working on.
  struct PhoneRequest {
    std::string id;
    std::string question;
    std::string preview;  // streamed answer so far
    uint32_t lastEventMs = 0;
  };

  Sheet computeSheet() const;
  void openSheet();
  void activate(const Sheet& sheet, int item);
  void leaveSheet();
  void drawSheet();
  void drawAnswerPage();
  Rect answerScrollTrack() const;
  Rect answerArea() const;
  bool wide() const { return renderer.getScreenWidth() > renderer.getScreenHeight(); }
  void turn();
  int answerLineHeight() const;
  int quoteHeight() const;
  void showFollowUp();
  void startPrompt(const std::string& question);
  markdown::Metrics textMetrics(int font);
  void beginRequest(const std::string& question);
  void retryQuestion();
  Rect errorKey(bool retry) const;
  std::string buildAskPayload(const std::string& question) const;
  bool startPhoneAsk(const std::string& question);
  void beginPhoneWait(PhoneRequest request, const char* status);
  void loopPhoneWait();
  // True when the event ended the request.
  bool handlePhoneEvent(const BleAskEvent& event);
  void cancelPhoneRequest();
  void phoneRequestFailed(const std::string& reason);
  void leavePhoneWait();
  void showAnswer(const std::string& question, const std::string& text);

  bool ensureWifiConnected();
  void askQuestion(const std::string& question);
  void launchVoiceQuestion();
  void launchCustomQuestion(const char* title, bool byVoice = false);
  void startAnswerSelection(int touchX, int touchY);
  void launchNestedLookup(const std::string& word);
  void launchNestedAsk(const std::string& selection, uint32_t start, uint32_t end);
  std::string laidOutAnswer() const;
  void repaginateAnswer();
  void setLoadingState(const std::string& status, bool triggerFetch, const std::string& question = {});
  void setErrorState(const std::string& err);

  void renderPromptPicker();
  void renderLoading();
  void renderPhoneWait();
  void renderAnswer();
  void renderError();
  bool artMode() const { return !ctx.artBookPath.empty(); }
  void loopArt();
  void renderArt();
  void runArt();
  void launchArtChange();

  LibrarianAskContext ctx;
  Phase phase = Phase::PickPrompt;
  int selectedPrompt = 0;
  bool cursorShown = false;             // touch boards show the row cursor only after a button moved it
  std::unique_ptr<uint8_t[]> backdrop;  // the page under the first sheet
  bool fiction = false;
  int measureFontId = 0;  // font textMetrics() measures
  std::string pendingQuestion;
  std::string statusText = "Connecting to Wi-Fi...";
  std::string errorText;
  std::string toastText;
  unsigned long toastUntilMs = 0;
  std::string answerText;
  std::vector<Turn> turns;
  std::string requestId;  // sent with the question; see beginRequest()
  std::vector<std::vector<markdown::Line>> answerPages;
  std::vector<std::string> quoteLines;  // the highlighted passage, atop the first answer page
  std::vector<std::unique_ptr<Page>> selectionPages;
  std::string pendingNestedLookup;
  std::string pendingNestedAsk;
  uint32_t pendingNestedStart = 0;  // where that highlight sits in the laid-out answer
  uint32_t pendingNestedEnd = 0;
  int currentPage = 0;
  uint8_t shownOrientation = 0;
  bool wifiWasOffOnEntry = false;
  std::string artStatus;
  std::string artNote;
  bool artChanging = false;     // the next run asks for a change rather than fetching
  uint32_t artPollUntilMs = 0;  // waiting for a requested image until then
  uint32_t artNextPollMs = 0;
  bool prewarmStarted = false;
  unsigned long prewarmStartedAt = 0;
  std::string prewarmSsid;
  bool pendingFetch = false;
  PhoneRequest phone;
  bool bleWaiting = false;
  bool phoneRepaintPending = false;
  uint32_t phonePaintedMs = 0;
  bool wifiOnly = false;  // the next question skips the phone
  int fontId = 0;
};
