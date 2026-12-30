#pragma once

#include <BoardConfig.h>

#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"

// Home "Articles": downloaded articles newest first, each beside its glyph, a page at a time. Refresh
// downloads new unread Readeck articles; the Readeck key browses all of it.
class ArticlesActivity final : public Activity {
 public:
  ArticlesActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Articles", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  bool followsRotation() const override { return BoardConfig::isPicco(); }
  void loop() override;
  void render(RenderLock&&) override;

 private:
  struct Article {
    std::string title, author, path, detail;
  };
  static constexpr size_t MAX_ARTICLES = 60;

  void loadArticles();
  // Sideways there are two tighter columns, so a page holds twice as many.
  bool sideways() const;
  int columns() const { return sideways() ? 2 : 1; }
  int rowHeight() const;
  int rows() const;
  int perPage() const { return columns() * rows(); }
  int pageCount() const;
  Rect cell(int slot) const;
  int thumbSize() const { return sideways() ? 60 : 76; }
  Rect refreshKey() const;
  Rect readeckKey() const;
  Rect scrollTrack() const;
  void showPage(int next);

  std::vector<Article> articles;
  int page = 0;
  GfxRenderer::Orientation previousOrientation = GfxRenderer::Orientation::Portrait;
  uint8_t shownOrientation = 0;  // the setting the screen is laid out for
  void turn();
};
