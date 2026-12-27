#pragma once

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

  bool loadConfig(std::string& urlOut, std::string& tokenOut) const;
  bool ensureWifiConnected();
  void askQuestion(const std::string& question);
  void launchCustomQuestion(const char* title);
  void repaginateAnswer();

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
  std::string answerText;
  std::vector<Turn> turns;
  std::vector<std::vector<std::string>> answerPages;
  int currentPage = 0;
  bool connectedWifiHere = false;
  bool pendingFetch = false;
  int fontId = 0;
};
