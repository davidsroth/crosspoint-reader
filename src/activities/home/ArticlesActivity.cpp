#include "ArticlesActivity.h"

#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cctype>

#include "CrossPointSettings.h"
#include "activities/ActivityManager.h"
#include "activities/reader/ReaderUtils.h"
#include "components/ChunkedScrollbar.h"
#include "components/GlyphThumb.h"
#include "components/SeparateKey.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ArticleThumb.h"
#include "util/BookProgress.h"
#include "util/GlyphLibrary.h"

namespace {
constexpr char READECK_DIR[] = "/Readeck/";  // where the Readeck plugin downloads
constexpr int kTop = 60, kKeyW = 104;
constexpr int kRowH = 102, kSidewaysRowH = 80;

// Readeck names the site as the author, sometimes only as its address.
std::string sourceName(const std::string& author) {
  const std::string host = author.rfind("www.", 0) == 0 ? author.substr(4) : author;
  if (host == "foreignaffairs.com") return "Foreign Affairs";
  return host;
}
}  // namespace

void ArticlesActivity::onEnter() {
  Activity::onEnter();
  previousOrientation = renderer.getOrientation();
  shownOrientation = SETTINGS.orientation;
  if (followsRotation()) ReaderUtils::applyOrientation(renderer, shownOrientation);
  page = 0;
  loadArticles();
  requestUpdate();
}

void ArticlesActivity::onExit() {
  Activity::onExit();
  renderer.setOrientation(previousOrientation);
}

void ArticlesActivity::loadArticles() {
  articles.clear();
  // Kept off the task stack; reused for every row.
  struct Reader {
    library::LibraryIndexFile index;
    library::ClixRecord record;
  };
  auto reader = makeUniqueNoThrow<Reader>();
  if (!reader) {
    LOG_ERR("ART", "OOM: library index");
    return;
  }
  auto& index = reader->index;
  if (library::isLibraryIndexDirty() || !index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("ART", "Cannot read the library");
      return;
    }
  }
  std::string path;
  for (uint16_t row = 0; row < index.bookCount() && articles.size() < MAX_ARTICLES; ++row) {
    if (!index.readRecord(index.ordinalForRow(library::SortOrder::RecentDesc, row), reader->record) ||
        !index.readPath(reader->record, path))
      continue;
    if (!articleThumb::isArticle(path)) continue;
    const bool readeck = path.rfind(READECK_DIR, 0) == 0;
    Article article;
    if (!index.readTitle(reader->record, article.title) && !index.readName(reader->record, article.title)) continue;
    const int progress = loadBookProgress(path);
    index.readAuthor(reader->record, article.author);
    article.detail = !article.author.empty() ? sourceName(article.author)
                     : readeck               ? "Readeck"
                                             : tr(STR_ARTICLE_DOWNLOADS);
    article.detail += " - ";
    if (progress < 0) {
      article.detail += tr(STR_ARTICLE_NEW);
    } else if (progress >= 100) {
      article.detail += tr(STR_ARTICLE_READ);
    } else {
      article.detail += std::to_string(progress) + "%";
    }
    article.path = path;
    articles.push_back(std::move(article));
  }
}

bool ArticlesActivity::sideways() const { return renderer.getScreenWidth() > renderer.getScreenHeight(); }

int ArticlesActivity::rowHeight() const { return sideways() ? kSidewaysRowH : kRowH; }

int ArticlesActivity::rows() const { return (renderer.getScreenHeight() - kTop) / rowHeight(); }

int ArticlesActivity::pageCount() const {
  return std::max(1, (static_cast<int>(articles.size()) + perPage() - 1) / perPage());
}

Rect ArticlesActivity::scrollTrack() const {
  return Rect{renderer.getScreenWidth() - chunked_scrollbar::kWidth - 6, kTop, chunked_scrollbar::kWidth,
              rows() * rowHeight() - 6};
}

// Filled down each column in turn.
Rect ArticlesActivity::cell(const int slot) const {
  const int width = (scrollTrack().x - 12 - separate_key::kMargin) / columns();
  return Rect{separate_key::kMargin + (slot / rows()) * width, kTop + (slot % rows()) * rowHeight(), width,
              rowHeight()};
}

Rect ArticlesActivity::readeckKey() const {
  return Rect{renderer.getScreenWidth() - separate_key::kMargin - kKeyW, 8, kKeyW, 40};
}

Rect ArticlesActivity::refreshKey() const {
  const Rect r = readeckKey();
  return Rect{r.x - separate_key::kGap - kKeyW, r.y, kKeyW, r.height};
}

// Past either end comes round again, as in the library.
void ArticlesActivity::showPage(const int next) {
  if (pageCount() < 2) return;
  page = (next + pageCount()) % pageCount();
  requestUpdate();
}

// Keeps the first item on show in view under the new layout.
void ArticlesActivity::turn() {
  RenderLock lock;
  const int first = page * perPage();
  shownOrientation = SETTINGS.orientation;
  ReaderUtils::applyOrientation(renderer, shownOrientation);
  page = first / perPage();
  requestUpdate();
}

void ArticlesActivity::loop() {
  if (followsRotation() && SETTINGS.orientation != shownOrientation) return turn();
  using Button = MappedInputManager::Button;
  if (mappedInput.wasReleased(Button::Back)) {
    activityManager.goHome(HomeMenuItem::ARTICLES);
    return;
  }
  if (mappedInput.wasPressed(Button::PageForward)) return showPage(page + 1);
  if (mappedInput.wasPressed(Button::PageBack)) return showPage(page - 1);
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Left)
    return showPage(page + 1);
  if (swipe == MappedInputManager::SwipeDir::Down || swipe == MappedInputManager::SwipeDir::Right)
    return showPage(page - 1);

  int x = 0, y = 0;
  if (!mappedInput.wasScreenTapped(x, y)) return;
  const auto in = [x, y](const Rect& r) { return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height; };
  if (in(refreshKey())) {
    activityManager.goToPlugins("readeck", /*syncNew=*/true);
    return;
  }
  if (in(readeckKey())) {
    activityManager.goToPlugins("readeck");
    return;
  }
  if (y < kTop && x < refreshKey().x) {
    activityManager.goHome(HomeMenuItem::ARTICLES);
    return;
  }
  const int chunk = chunked_scrollbar::pageAt(scrollTrack(), x, y, pageCount());
  if (chunk >= 0) return showPage(chunk);
  for (int slot = 0; slot < perPage(); ++slot) {
    const size_t position = static_cast<size_t>(page * perPage() + slot);
    if (position < articles.size() && in(cell(slot))) {
      activityManager.goToReader(articles[position].path);
      return;
    }
  }
}

void ArticlesActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto lower = [](std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
  };
  const std::string heading = "< " + lower(tr(STR_ARTICLES));
  const std::string refresh = lower(tr(STR_REFRESH_ARTICLES));
  renderer.drawText(UI_12_FONT_ID, separate_key::kMargin, 16, heading.c_str(), true, EpdFontFamily::BOLD);
  for (const auto& [r, label] :
       {std::pair{refreshKey(), refresh.c_str()}, std::pair{readeckKey(), static_cast<const char*>("readeck")}}) {
    separate_key::drawOutline(renderer, r, false);
    renderer.drawText(SMALL_FONT_ID, r.x + (r.width - renderer.getTextWidth(SMALL_FONT_ID, label)) / 2, r.y + 10, label,
                      true);
  }

  for (int slot = 0; slot < perPage(); ++slot) {
    const size_t position = static_cast<size_t>(page * perPage() + slot);
    if (position >= articles.size()) break;
    const Article& article = articles[position];
    const Rect r = cell(slot);
    const bool tight = sideways();
    const int thumb = thumbSize(), inner = r.height - 1;  // the divider takes the last line
    const Rect art{r.x, r.y + (inner - thumb) / 2, thumb, thumb};
    bool drawn = false;
    for (const auto& path : glyphCandidates(article.path, article.title, article.author)) {
      if ((drawn = drawGlyphThumb(renderer, path, art))) break;
    }
    if (!drawn) renderer.drawRect(art.x, art.y, art.width, art.height, true);
    const int titleFont = tight ? UI_10_FONT_ID : UI_12_FONT_ID, detailFont = tight ? SMALL_FONT_ID : UI_10_FONT_ID;
    const int x = r.x + thumb + (tight ? 10 : 16), width = r.x + r.width - x - 8;
    const auto lines = renderer.wrappedText(titleFont, article.title.c_str(), width, 2, EpdFontFamily::BOLD);
    const int lineHeight = renderer.getLineHeight(titleFont);
    int y = r.y + (inner - static_cast<int>(lines.size()) * lineHeight - renderer.getLineHeight(detailFont)) / 2;
    for (const auto& line : lines) {
      renderer.drawText(titleFont, x, y, line.c_str(), true, EpdFontFamily::BOLD);
      y += lineHeight;
    }
    renderer.drawText(detailFont, x, y, renderer.truncatedText(detailFont, article.detail.c_str(), width).c_str(),
                      true);
    renderer.fillRect(x, r.y + r.height - 1, width, 1, true);
  }
  if (articles.empty()) {
    const char* message = tr(STR_NO_ARTICLES);
    renderer.drawText(UI_10_FONT_ID, (renderer.getScreenWidth() - renderer.getTextWidth(UI_10_FONT_ID, message)) / 2,
                      renderer.getScreenHeight() / 2, message, true);
  }
  chunked_scrollbar::draw(renderer, scrollTrack(), page, pageCount());
  renderer.displayBuffer();
}
