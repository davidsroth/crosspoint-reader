#pragma once

#include <Epub/Page.h>

#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"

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

  PromptCardLayout computePromptLayout() const;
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
  int fontId = 0;
};
