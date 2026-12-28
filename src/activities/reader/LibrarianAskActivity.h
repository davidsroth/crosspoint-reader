#pragma once

#include <Epub/Page.h>

#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "network/BleCompanion.h"

struct LibrarianAskContext {
  std::string bookTitle;
  std::string bookAuthor;
  std::string chapterTitle;
  std::string selection;
  std::string contextBefore;
  std::string contextAfter;
  float progress = 0.0f;
};

// On-highlight AI reading companion backed by the user's Librarian server
// (POST /v1/ask?format=json with Bearer token from /.crosspoint/librarian.json).
// With a phone companion connected over BLE the phone asks the server instead, without Wi-Fi,
// and can take the question by voice.
// Supports nested Ask AI and offline Wiktionary definitions by long-pressing
// any word or phrase inside an answer page.
class LibrarianAskActivity final : public Activity {
 public:
  static constexpr const char* CONFIG_PATH = "/.crosspoint/librarian.json";

  LibrarianAskActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, LibrarianAskContext ctx);

  static bool isConfigured();

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isReaderActivity() const override { return true; }
  bool preventAutoSleep() override { return bleWaiting; }

 private:
  enum class Phase : uint8_t { PickPrompt, Loading, ShowingAnswer, Error };

  struct Turn {
    std::string question;
    std::string answer;
  };

  struct PromptCardLayout {
    int cardX = 0;
    int cardY = 0;
    int cardW = 0;
    int cardH = 0;
    int rowH = 56;
    int listTop = 0;
    int snippetLines = 2;
  };

  // A request the phone is working on.
  struct PhoneRequest {
    std::string id;
    std::string question;  // empty for voice
    std::string transcript;
    std::string preview;  // streamed answer so far
    bool voice = false;
    bool submitted = false;  // voice: the recording has ended
    bool transcriptFinal = false;
    uint32_t lastEventMs = 0;
  };

  PromptCardLayout computePromptLayout() const;
  std::string buildAskPayload(const std::string& question) const;
  bool startPhoneAsk(const std::string& question);
  void startPhoneVoice();
  void beginPhoneWait(PhoneRequest request, const char* status);
  void loopPhoneWait();
  // True when the event ended the request.
  bool handlePhoneEvent(const BleAskEvent& event);
  void stopPhoneRecording();
  void cancelPhoneRequest();
  void phoneRequestFailed(const std::string& reason);
  void leavePhoneWait();
  void showAnswer(const std::string& question, const std::string& text);

  bool loadConfig(std::string& urlOut, std::string& tokenOut) const;
  bool ensureWifiConnected();
  void askQuestion(const std::string& question);
  void launchCustomQuestion(const char* title);
  void startAnswerSelection(int touchX, int touchY);
  void launchNestedLookup(const std::string& word);
  void launchNestedAsk(const std::string& selection);
  void repaginateAnswer();
  void setLoadingState(const std::string& status, bool triggerFetch, const std::string& question = {});
  void setErrorState(const std::string& err);

  void renderPromptPicker();
  void renderLoading();
  void renderPhoneWait();
  void renderAnswer();
  void renderError();

  LibrarianAskContext ctx;
  Phase phase = Phase::PickPrompt;
  int selectedPrompt = 0;
  std::string pendingQuestion;
  std::string statusText = "Connecting to Wi-Fi...";
  std::string errorText;
  std::string toastText;
  unsigned long toastUntilMs = 0;
  std::string answerText;
  std::vector<Turn> turns;
  std::vector<std::vector<std::string>> answerPages;
  std::vector<std::unique_ptr<Page>> selectionPages;
  std::string pendingNestedLookup;
  std::string pendingNestedAsk;
  int currentPage = 0;
  bool wifiWasOffOnEntry = false;
  bool prewarmStarted = false;
  unsigned long prewarmStartedAt = 0;
  std::string prewarmSsid;
  bool pendingFetch = false;
  PhoneRequest phone;
  bool bleWaiting = false;
  bool phoneRepaintPending = false;
  uint32_t phonePaintedMs = 0;
  bool shownPhoneConnected = false;  // what the prompt picker last drew
  bool wifiOnly = false;             // the next question skips the phone
  int fontId = 0;
};
