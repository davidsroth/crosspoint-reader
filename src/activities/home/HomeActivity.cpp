#include "HomeActivity.h"

#include <Bitmap.h>
#include <BoardConfig.h>
#include <CoverToBmpConverter.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Memory.h>
#include <Txt.h>
#include <Utf8.h>
#include <WiFi.h>
#include <Xtc.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#if FREEINK_DEVICE_PICCO
#include "activities/demos/DeskClockActivity.h"
#endif
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/LibrarianAskActivity.h"
#include "activities/reader/ReaderUtils.h"
#include "components/BookCard.h"
#include "components/HomeClockAssets.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/BleCompanion.h"
#include "util/ArticleThumb.h"
#include "util/BookProgress.h"
#include "util/FinishedBooks.h"
#include "util/Sideways.h"

namespace {
Rect homeBottomBarRect(const Rect& content, int pageHeight, const ThemeMetrics& metrics) {
  constexpr int kBottomBarHeight = 64;
  constexpr int kBottomBarMargin = 20;
  const int barX = content.x + metrics.contentSidePadding;
  const int barW = content.width - 2 * metrics.contentSidePadding;
  const int barY = pageHeight - metrics.buttonHintsHeight - kBottomBarMargin - kBottomBarHeight;
  return Rect{barX, barY, barW, kBottomBarHeight};
}

Rect homeHeroBounds(const Rect& content, int pageHeight, const ThemeMetrics& metrics) {
  // Keep the Clock/Date/Weather hero pinned at its exact upper position
  // (~y=120..358) regardless of where the Currently Reading card sits below.
  const int topY = metrics.topPadding + metrics.batteryHeight + 14;
  const Rect bar = homeBottomBarRect(content, pageHeight, metrics);
  const int available = std::max(0, bar.y - topY - metrics.homeCoverTileHeight - 20);
  const int heroH = std::max(246, available);
  return Rect{content.x, topY, content.width, heroH};
}

int homeCoverTop(const Rect& content, int pageHeight, const ThemeMetrics& metrics) {
  // Place the Currently Reading card so the gap below the top Clock/Weather
  // widget equals the gap above the bottom icon dock, without moving the hero.
  const Rect hero = homeHeroBounds(content, pageHeight, metrics);
  const Rect bar = homeBottomBarRect(content, pageHeight, metrics);
  constexpr int kHeroHeight = 238;
  const int heroVisualBottom = hero.y + std::max(0, (hero.height - kHeroHeight) / 2) - 4 + kHeroHeight;
  const int gapSpace = bar.y - heroVisualBottom - metrics.homeCoverTileHeight;
  return heroVisualBottom + std::max(0, gapSpace / 2);
}

// Landscape, left to right: the clock, the four latest books in a 2x2 grid, and an icon rail on the right edge. The
// clock is centred in the space left of the grid.
constexpr int kRailW = 80;
constexpr int kStatusBandH = 44;  // ActivityManager opens the light panel on taps up here
constexpr int kBookRailGap = 32;
constexpr int kBookW = 122;
constexpr int kBookH = 204;
constexpr int kBookGap = 20;  // leaves room for the selection ring between cards
constexpr int kGridBooks = 4;
constexpr int kGridW = 2 * kBookW + kBookGap;
constexpr int kGridH = 2 * kBookH + kBookGap;

struct LandscapeHome {
  Rect clock;
  Rect books;
  Rect rail;
};

LandscapeHome landscapeHome(const Rect& content) {
  const int railX = content.x + content.width - kRailW;
  const int bookLeft = railX - kBookRailGap - kGridW;
  return {Rect{content.x, content.y, bookLeft - content.x, content.height},
          Rect{bookLeft, content.y, kGridW, content.height},
          Rect{railX, content.y + kStatusBandH, kRailW, content.height - kStatusBandH}};
}

// Book `index` in reading order: left to right, then down.
Rect landscapeBookRect(const Rect& area, int index) {
  return Rect{area.x + (area.width - kGridW) / 2 + (index % 2) * (kBookW + kBookGap),
              area.y + (area.height - kGridH) / 2 + (index / 2) * (kBookH + kBookGap), kBookW, kBookH};
}

Rect homeWeatherTapRect(const Rect& content, int pageHeight, const ThemeMetrics& metrics) {
  const Rect hero = homeHeroBounds(content, pageHeight, metrics);
  constexpr int kHeroHeight = 238;
  const int startY = hero.y + std::max(0, (hero.height - kHeroHeight) / 2) - 4;
  const int weatherTop = startY + 174;
  return Rect{content.x + metrics.contentSidePadding, weatherTop, content.width - 2 * metrics.contentSidePadding, 86};
}

const HomeClockAssets::MonoGlyph* findMonoGlyph(const HomeClockAssets::MonoGlyph* table, size_t count, char ch) {
  for (size_t i = 0; i < count; ++i) {
    if (table[i].ch == ch) return &table[i];
  }
  return nullptr;
}

void drawMonoBitmap(const GfxRenderer& renderer, const uint8_t* bitmap, int x, int y, int width, int height) {
  if (!bitmap || width <= 0 || height <= 0) return;
  const int rowBytes = (width + 7) / 8;
  for (int row = 0; row < height; ++row) {
    const uint8_t* rowPtr = bitmap + row * rowBytes;
    for (int col = 0; col < width; ++col) {
      if (rowPtr[col >> 3] & (0x80 >> (col & 7))) {
        renderer.drawPixel(x + col, y + row, true);
      }
    }
  }
}

int measureMonoString(const char* text, const HomeClockAssets::MonoGlyph* table, size_t count, int tracking = 0) {
  int total = 0;
  for (size_t i = 0; text[i] != '\0'; ++i) {
    if (const auto* g = findMonoGlyph(table, count, text[i])) {
      total += g->advance;
      if (text[i + 1] != '\0') total += tracking;
    }
  }
  return total;
}

void drawMonoString(const GfxRenderer& renderer, const char* text, int x, int baselineTopY,
                    const HomeClockAssets::MonoGlyph* table, size_t count, int tracking = 0, int colonYOffset = 0) {
  int cursorX = x;
  for (size_t i = 0; text[i] != '\0'; ++i) {
    const char ch = text[i];
    if (const auto* g = findMonoGlyph(table, count, ch)) {
      const int yAdj = (ch == ':') ? colonYOffset : 0;
      drawMonoBitmap(renderer, g->bitmap, cursorX + g->xOffset, baselineTopY + g->yOffset + yAdj, g->width, g->height);
      cursorX += g->advance + tracking;
    }
  }
}

int64_t currentUtcEpoch() {
  const std::time_t now = std::time(nullptr);
  if (now > 1600000000) return static_cast<int64_t>(now);
  struct tm localTm{};
  if (halClock.isAvailable() && halClock.localTime(localTm)) {
    return static_cast<int64_t>(std::mktime(&localTm));
  }
  return 0;
}
}  // namespace

int HomeActivity::getMenuItemCount() const {
  int count = BoardConfig::isPicco() ? 5 : 4;  // File Browser, Library, Articles (Picco), File transfer, Settings
  if (!recentBooks.empty()) {
    count += recentBooks.size();
  }
  if (slotItem() != HomeMenuItem::NONE) {
    count++;
  }
  return count;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(coverGridUi ? maxBooks : std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book) || finished::isDone(book.path)) {
      continue;
    }

    // Keep the current file on its card; other recents follow Library eligibility.
    if (!recentBooks.empty() && !library::isLibraryBookFile(book.path)) continue;

    recentBooks.push_back(book);
  }
}

void HomeActivity::fillCoverGridFromLibrary() {
  if (recentBooks.size() >= CoverGridHomeUi::MAX_BOOKS) return;
  // Keep the index and record together off the task stack; reuse for every row.
  struct LibraryReader {
    library::LibraryIndexFile index;
    library::ClixRecord record;
  };
  auto reader = makeUniqueNoThrow<LibraryReader>();
  if (!reader) {
    LOG_ERR("HOME", "OOM: library index");
    return;
  }
  auto& index = reader->index;
  auto& record = reader->record;
  if (!index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("HOME", "Cannot populate cover grid from library");
      return;
    }
  }
  for (uint16_t row = 0; row < index.bookCount() && recentBooks.size() < CoverGridHomeUi::MAX_BOOKS; ++row) {
    RecentBook book;
    if (!index.readRecord(index.ordinalForRow(library::SortOrder::RecentDesc, row), record) ||
        !index.readPath(record, book.path))
      continue;
    if (std::any_of(recentBooks.begin(), recentBooks.end(),
                    [&](const RecentBook& existing) { return existing.path == book.path; }) ||
        finished::isDone(book.path) || RecentBooksStore::isMissing(book))
      continue;
    if (!index.readTitle(record, book.title) && !index.readName(record, book.title)) continue;
    index.readAuthor(record, book.author);
    if (index.ioFailed()) break;
    recentBooks.push_back(std::move(book));
  }
}

// Books whose cover could not be made this boot; not tried again on every
// return to Home.
static std::vector<std::string> gridCoverFailures;

static bool gridCoverFailed(const std::string& path) {
  return std::find(gridCoverFailures.begin(), gridCoverFailures.end(), path) != gridCoverFailures.end();
}

void HomeActivity::resolveGridCoverPaths() {
  for (auto& book : recentBooks) {
    if (gridCoverFailed(book.path)) {
      book.coverBmpPath.clear();
      continue;
    }
    if (!book.coverBmpPath.empty()) continue;
    // Constructors only derive cache paths; no metadata parsing or image generation.
    // Keep these large objects off the task stack and release each before the next book.
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (!epub) {
        LOG_ERR("HOME", "OOM: EPUB thumbnail path");
        continue;
      }
      book.coverBmpPath = epub->getThumbBmpPath();
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (!xtc) {
        LOG_ERR("HOME", "OOM: XTC thumbnail path");
        continue;
      }
      book.coverBmpPath = xtc->getThumbBmpPath();
    }
  }
}

void HomeActivity::loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect) {
  if (gridCoverFailed(book.path)) {
    book.coverBmpPath.clear();
    return;
  }
  if (!book.coverBmpPath.empty() && Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, height).c_str()))
    return;

  const auto showLoadingOnce = [&] {
    if (showingLoading) return;
    showingLoading = true;
    popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
    GUI.fillPopupProgress(renderer, popupRect, 0);
  };

  // Only one parser lives at a time; EPUB/XTC objects exceed the stack budget.
  if (FsHelpers::hasReflowableBookExtension(book.path)) {
    auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
    if (!epub) {
      LOG_ERR("HOME", "OOM: cover EPUB");
      return;
    }
    book.coverBmpPath = epub->getThumbBmpPath();
    const auto thumbPath = epub->getThumbBmpPath(UITheme::coverThumbPixels(height));
    if (Storage.exists(thumbPath.c_str())) return;

    const bool isTextBook = Txt::isTxtOrMd(book.path);
    const auto companionCover = isTextBook ? Txt::findCompanionCoverImage(book.path) : std::string();
    if (isTextBook && companionCover.empty()) {
      gridCoverFailures.push_back(book.path);
      book.coverBmpPath.clear();
      return;
    }

    showLoadingOnce();
    if (isTextBook) {
      epub->setupCacheDir();
      if (CoverToBmpConverter::coverFileToBmpFile(companionCover, thumbPath, UITheme::coverThumbPixels(height))) return;
    } else if (epub->generateThumbBmpFromSource(UITheme::coverThumbPixels(height))) {
      return;
    }
  } else if (FsHelpers::hasXtcExtension(book.path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
    if (!xtc) {
      LOG_ERR("HOME", "OOM: cover XTC");
      return;
    }
    book.coverBmpPath = xtc->getThumbBmpPath();
    if (Storage.exists(xtc->getThumbBmpPath(UITheme::coverThumbPixels(height)).c_str())) return;
    if (xtc->load()) {
      showLoadingOnce();
      if (xtc->generateThumbBmp(UITheme::coverThumbPixels(height))) return;
    }
  }
  gridCoverFailures.push_back(book.path);
  book.coverBmpPath.clear();
}

bool HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool gridChanged = false;
  bool showingLoading = false;
  Rect popupRect;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    // The cover grid shares one slot size; generating at any other height
    // would rescale the dithered thumb at draw time and alias badly.
    const int thumbHeight = coverGridUi ? coverGridUi->thumbHeightFor() : coverHeight;
    if (coverGridUi) {
      const bool hadPath = !book.coverBmpPath.empty();
      loadGridCover(book, thumbHeight, showingLoading, popupRect);
      gridChanged = gridChanged || showingLoading || hadPath != !book.coverBmpPath.empty();
      ++progress;
      if (showingLoading) GUI.fillPopupProgress(renderer, popupRect, progress * 100 / recentBooks.size());
      continue;
    }
    if (!book.coverBmpPath.empty()) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, thumbHeight);
      if (!Storage.exists(coverPath.c_str())) {
        // If epub/txt/md, try to load the metadata for title/author and cover
        if (FsHelpers::hasReflowableBookExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here
          const bool cacheLoaded = epub.load(false, true);

          // Try to generate thumbnail image for Continue Reading card
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
          // Without a book cache (e.g. after "Delete Book Cache") there is no cached metadata,
          // so read the cover location straight from the EPUB.
          bool success = cacheLoaded ? epub.generateThumbBmp(UITheme::coverThumbPixels(thumbHeight))
                                     : epub.generateThumbBmpFromSource(UITheme::coverThumbPixels(thumbHeight));
          // A cache moved from older firmware leaves the stored path stale.
          book.coverBmpPath = success ? epub.getThumbBmpPath() : "";
          RECENT_BOOKS.updateBook(book.path, book.title, book.author, book.coverBmpPath);
          coverRendered = false;
          requestUpdate();
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          if (xtc.load()) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            bool success = xtc.generateThumbBmp(UITheme::coverThumbPixels(thumbHeight));
            if (!success) {
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            coverRendered = false;
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
  return gridChanged;
}

bool HomeActivity::followsRotation() const {
  // Only the Lyra themes have a sideways Home to turn to.
  return BoardConfig::isPicco() &&
         (SETTINGS.uiTheme == CrossPointSettings::LYRA || SETTINGS.uiTheme == CrossPointSettings::LYRA_3_COVERS);
}

void HomeActivity::onEnter() {
  Activity::onEnter();
  picturesTried = 0;

  hasOpdsServers = OPDS_STORE.hasServers();
  // Plugin System is the global opt-in. Once enabled, expose the Plugins entry
  // even when no SD plugins are installed yet so Plugin Hub can be installed
  // from inside the Plugins screen (or users can sideload plugins manually).
  hasPlugins = SETTINGS.pluginsEnabled != 0;

  const auto& metrics = UITheme::getInstance().getMetrics();
  previousOrientation = renderer.getOrientation();
  shownOrientation = SETTINGS.orientation;
  if (followsRotation()) ReaderUtils::applyOrientation(renderer, shownOrientation);
  landscape = followsRotation() && piccoSideways();
  if (UITheme::getInstance().hasCoverGridHome()) {
    // Screen-lifetime interaction tables and component properties exceed the stack budget.
    coverGridUi = makeUniqueNoThrow<CoverGridHomeUi>(renderer);
    if (!coverGridUi) LOG_ERR("HOME", "OOM: cover grid UI; using standard home");
  }
  loadRecentBooks(coverGridUi ? CoverGridHomeUi::MAX_BOOKS : landscape ? kGridBooks : metrics.homeRecentBooksCount);
  hasContinueReading = !recentBooks.empty();
  if (coverGridUi) {
    fillCoverGridFromLibrary();
    resolveGridCoverPaths();
    const HomeMenuItem slot = slotItem();
    coverGridUi->begin(recentBooks,
                       slot == HomeMenuItem::PLUGINS        ? CoverGridHomeUi::SlotTab::PLUGINS
                       : slot == HomeMenuItem::OPDS_BROWSER ? CoverGridHomeUi::SlotTab::OPDS
                                                            : CoverGridHomeUi::SlotTab::NONE,
                       hasContinueReading);
  } else if (hasContinueReading &&
             (SETTINGS.uiTheme == CrossPointSettings::LYRA || SETTINGS.uiTheme == CrossPointSettings::COVER_GRID)) {
    continueReadingProgress = loadBookProgress(recentBooks.front().path);
  }

  const auto base = static_cast<int>(recentBooks.size());
  selectorIndex = initialMenuItem == HomeMenuItem::NONE ? 0 : base + menuItemToIndex(initialMenuItem, slotItem());

  weatherStore.loadConfig();
  weatherStore.loadCache();
  bleCompanion.takeWeatherUpdate();  // already in the cache just loaded
  const int64_t nowUtc = currentUtcEpoch();
#ifdef SIMULATOR
  pendingAutoWeatherFetch = weatherStore.isStale(nowUtc, 1800);
#else
  pendingAutoWeatherFetch = (WiFi.status() == WL_CONNECTED) && weatherStore.isStale(nowUtc, 1800);
#endif
  lastRenderedMinute = -1;
  lastClockCheckMs = millis();

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();
  renderer.setOrientation(previousOrientation);

  coverGridUi.reset();

  // Free the stored cover buffer if any
  freeCoverBuffer();
}

bool HomeActivity::storeCoverBuffer() {
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  freeCoverBuffer();
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;
  coverBuffer = static_cast<uint8_t*>(malloc(needed));
  if (!coverBuffer) {
    LOG_ERR("HOME", "OOM: cover buffer (%u bytes)", (unsigned)needed);
    return false;
  }
  coverBufferSize = needed;
  coverBufferInverted = display.isInverted();
  if (!renderer.copyRegionToBuffer(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize)) {
    free(coverBuffer);
    coverBuffer = nullptr;
    coverBufferSize = 0;
    return false;
  }
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer || coverRectW <= 0 || coverRectH <= 0) return false;
  return renderer.copyBufferToRegion(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize);
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferSize = 0;
  coverBufferStored = false;
}

void HomeActivity::refreshWeatherNow(const bool userRequested) {
  {
    RenderLock lock;
    weatherRefreshing = true;
    weatherFailed = false;
  }
  requestUpdateAndWait();
  const bool ok = weatherStore.fetchAndSave();
  {
    RenderLock lock;
    weatherRefreshing = false;
    weatherFailed = userRequested && !ok;
  }
  requestUpdate();
}

void HomeActivity::onWeatherTapped() {
  haptic_feedback::touchAction();
#ifdef SIMULATOR
  refreshWeatherNow(true);
#else
  if (WiFi.status() == WL_CONNECTED) {
    refreshWeatherNow(true);
    return;
  }
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) {
                           if (!result.isCancelled && WiFi.status() == WL_CONNECTED) {
                             if (halClock.isAvailable()) {
                               halClock.syncFromNTP();
                             }
                             weatherFailed = !weatherStore.fetchAndSave();
                             WiFi.disconnect(true);
                             WiFi.mode(WIFI_OFF);
                           }
                           requestUpdate();
                         });
#endif
}

void HomeActivity::drawClockAndWeatherHero(const Rect& content, int topY, int bottomY) {
  constexpr int kHeroHeight = 238;
  const int startY = topY + std::max(0, (bottomY - topY - kHeroHeight) / 2) - 4;
  const int centerX = content.x + content.width / 2;

  // --- 1. Digital Clock (12h) ---
  struct tm nowTm{};
  bool haveTime = halClock.isAvailable() && halClock.localTime(nowTm);
  if (!haveTime) {
    const std::time_t t = std::time(nullptr);
    if (t > 1600000000) {
      localtime_r(&t, &nowTm);
      haveTime = true;
    }
  }

  char timeStr[12] = "--:--";
  const char* ampm = "";
  char dateStr[48] = "";
  if (haveTime) {
    lastRenderedMinute = nowTm.tm_hour * 60 + nowTm.tm_min;
    const bool use12h = weatherStore.config().clock12h;
    if (use12h) {
      int h12 = nowTm.tm_hour % 12;
      if (h12 == 0) h12 = 12;
      ampm = (nowTm.tm_hour >= 12) ? "PM" : "AM";
      std::snprintf(timeStr, sizeof(timeStr), "%d:%02d", h12, nowTm.tm_min);
    } else {
      std::snprintf(timeStr, sizeof(timeStr), "%02d:%02d", nowTm.tm_hour, nowTm.tm_min);
    }

    static const char* kWeekdays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const char* wd = (nowTm.tm_wday >= 0 && nowTm.tm_wday < 7) ? kWeekdays[nowTm.tm_wday] : "";
    const char* mo = (nowTm.tm_mon >= 0 && nowTm.tm_mon < 12) ? kMonths[nowTm.tm_mon] : "";
    std::snprintf(dateStr, sizeof(dateStr), "%s, %s %d", wd, mo, nowTm.tm_mday);
  }

  constexpr size_t kClockGlyphCount = sizeof(HomeClockAssets::kClockGlyphs) / sizeof(HomeClockAssets::kClockGlyphs[0]);
  const int clockW = measureMonoString(timeStr, HomeClockAssets::kClockGlyphs, kClockGlyphCount, -2);
  const int ampmW = (ampm[0] != '\0') ? renderer.getTextWidth(UI_12_FONT_ID, ampm) : 0;
  constexpr int kAmPmGap = 8;
  const int totalClockW = clockW + (ampmW > 0 ? kAmPmGap + ampmW : 0);
  const int clockX = centerX - totalClockW / 2;
  // Digit ink sits at yOffset ~= 31..121 inside the line box (90px tall).
  const int clockLineTopY = startY - 31;
  drawMonoString(renderer, timeStr, clockX, clockLineTopY, HomeClockAssets::kClockGlyphs, kClockGlyphCount, -2, -14);

  if (ampmW > 0) {
    const int ampmLineH = renderer.getLineHeight(UI_12_FONT_ID);
    const int ampmY = startY + 90 - ampmLineH + 2;
    renderer.drawText(UI_12_FONT_ID, clockX + clockW + kAmPmGap, ampmY, ampm, true);
  }

  // --- 2. Date Line ---
  if (dateStr[0] != '\0') {
    const int dateW = renderer.getTextWidth(UI_12_FONT_ID, dateStr);
    renderer.drawText(UI_12_FONT_ID, centerX - dateW / 2, startY + 112, dateStr, true);
  }

  // --- 3. Subtle Divider ---
  constexpr int kRuleW = 64;
  renderer.fillRect(centerX - kRuleW / 2, startY + 162, kRuleW, 1, true);

  // --- 4. Weather Strip ---
  const int weatherY = startY + 188;
  if (weatherRefreshing) {
    const char* msg = "Updating weather...";
    const int w = renderer.getTextWidth(UI_10_FONT_ID, msg);
    renderer.drawText(UI_10_FONT_ID, centerX - w / 2, weatherY + 12, msg, true);
    return;
  }

  const HomeWeatherDisplay weather = weatherStore.currentForTime(currentUtcEpoch());
  if (weatherFailed) {
    const char* msg = "Couldn't update weather";
    const int w = renderer.getTextWidth(SMALL_FONT_ID, msg);
    renderer.drawText(SMALL_FONT_ID, centerX - w / 2, weatherY + 56, msg, true);
  }
  if (!weather.valid) {
    char msg[64];
    std::snprintf(msg, sizeof(msg), "%s  -  Tap for weather", weather.city.c_str());
    const int w = renderer.getTextWidth(UI_10_FONT_ID, msg);
    renderer.drawText(UI_10_FONT_ID, centerX - w / 2, weatherY + 12, msg, true);
    return;
  }

  char tempStr[12];
  std::snprintf(tempStr, sizeof(tempStr), "%dd", weather.temp);
  constexpr size_t kTempGlyphCount = sizeof(HomeClockAssets::kTempGlyphs) / sizeof(HomeClockAssets::kTempGlyphs[0]);
  const int tempW = measureMonoString(tempStr, HomeClockAssets::kTempGlyphs, kTempGlyphCount, -1);

  const char* cond = HomeWeatherStore::conditionLabel(weather.wmoCode);
  char subLine[32];
  std::snprintf(subLine, sizeof(subLine), "H:%d\xC2\xB0  L:%d\xC2\xB0", weather.high, weather.low);
  const int condW = renderer.getTextWidth(UI_12_FONT_ID, cond, EpdFontFamily::BOLD);
  const int subW = renderer.getTextWidth(UI_10_FONT_ID, subLine);
  const int detailsW = std::max(condW, subW);

  constexpr int kIconSize = HomeClockAssets::kWeatherIconSize;
  constexpr int kIconTempGap = 12;
  constexpr int kTempDetailsGap = 18;
  const int clusterW = kIconSize + kIconTempGap + tempW + kTempDetailsGap + detailsW;
  const int clusterX = centerX - clusterW / 2;

  const uint8_t* iconBmp = HomeWeatherStore::conditionIcon(weather.wmoCode, weather.isDay);
  drawMonoBitmap(renderer, iconBmp, clusterX, weatherY + 4, kIconSize, kIconSize);

  // Temp glyphs sit around yOffset ~= 10..42 (32px tall); align optically with 40px icon.
  const int tempX = clusterX + kIconSize + kIconTempGap;
  drawMonoString(renderer, tempStr, tempX, weatherY - 2, HomeClockAssets::kTempGlyphs, kTempGlyphCount, -1, 0);

  const int detailsX = tempX + tempW + kTempDetailsGap;
  const int condH = renderer.getLineHeight(UI_12_FONT_ID);
  renderer.drawText(UI_12_FONT_ID, detailsX, weatherY + 2, cond, true, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, detailsX, weatherY + condH + 2, subLine, true);
}

// One picture per pass, so buttons and taps still get through.
bool HomeActivity::makeArticlePicture() {
  if (!followsRotation()) return false;  // only the themes that draw these cards
  const auto& metrics = UITheme::getInstance().getMetrics();
  int width = kBookW, height = kBookH;
  if (!landscape) {
    if (SETTINGS.uiTheme != CrossPointSettings::LYRA_3_COVERS) return false;
    const Rect content = UITheme::getInstance().getContentArea(renderer);
    width = (content.width - 2 * metrics.contentSidePadding) / 3 - 16;  // the theme's card
    height = metrics.homeCoverHeight;
  }
  height = book_card::pictureHeight(height);
  for (size_t i = 0; i < recentBooks.size() && i < 32; ++i) {
    const RecentBook& book = recentBooks[i];
    if ((picturesTried & (1U << i)) != 0 || !articleThumb::isArticle(book.path) ||
        Storage.exists(articleThumb::path(book.path, width, height).c_str()))
      continue;
    picturesTried |= 1U << i;
    articleThumb::make(book.path, width, height);
    {
      RenderLock lock;
      freeCoverBuffer();
      coverRendered = false;
    }
    requestUpdate();
    return true;
  }
  return false;
}

void HomeActivity::loop() {
  // Turned: lay the whole screen out again, as books and their thumbnails differ between the two.
  if (followsRotation() && SETTINGS.orientation != shownOrientation) {
    activityManager.goHome();
    return;
  }
  if (recentsLoaded && makeArticlePicture()) return;
  if (bleCompanion.takeWeatherUpdate()) {
    {
      RenderLock lock;
      weatherStore.loadCache();
      weatherFailed = false;
    }
    requestUpdate();
  }

  const int menuCount = getMenuItemCount();
  const auto& metrics = UITheme::getInstance().getMetrics();

  auto activateSelection = [this] {
    if (selectorIndex < recentBooks.size()) {
      onRecentBookSelected(recentBooks[selectorIndex].path);
      return;
    }
    const int menuIndex = selectorIndex - static_cast<int>(recentBooks.size());
    switch (indexToMenuItem(menuIndex, slotItem())) {
      case HomeMenuItem::FILE_BROWSER:
        onFileBrowserOpen();
        break;
      case HomeMenuItem::LIBRARY:
        onLibraryOpen();
        break;
      case HomeMenuItem::ARTICLES:
        onArticlesOpen();
        break;
      case HomeMenuItem::PLUGINS:
        onPluginsOpen();
        break;
      case HomeMenuItem::OPDS_BROWSER:
        onOpdsBrowserOpen();
        break;
      case HomeMenuItem::FILE_TRANSFER:
        onFileTransferOpen();
        break;
      case HomeMenuItem::SETTINGS_MENU:
        onSettingsOpen();
        break;
      default:
        break;
    }
  };

  // Cover grid home splits navigation by button group (see below); the flat
  // next/previous cycle is for the classic list home only.
  if (!coverGridUi) {
    buttonNavigator.onNext([this, menuCount] {
      selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
      requestUpdate();
    });

    buttonNavigator.onPrevious([this, menuCount] {
      selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
      requestUpdate();
    });
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card).
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && hasContinueReading && !recentBooks.empty()) {
    onRecentBookSelected(recentBooks[0].path);
    return;
  }

  if (coverGridUi) {
    const int touched = coverGridUi->selectedAction(mappedInput);
    if (touched >= 0 && touched < menuCount) {
      selectorIndex = touched;
      activateSelection();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      activateSelection();
      return;
    }
    // Side page buttons walk the covers, front Left/Right walk the tabs
    // (selectorIndex is flat: books first, then the tab items). A press while
    // selection sits in the other band jumps into this band first.
    const int bookCount = static_cast<int>(recentBooks.size());
    const auto cycleBand = [this](const int base, const int count, const int dir) {
      if (count <= 0) return;
      int idx = selectorIndex - base;
      if (idx < 0 || idx >= count) {
        idx = dir > 0 ? 0 : count - 1;
      } else {
        idx = (idx + count + dir) % count;
      }
      selectorIndex = base + idx;
      requestUpdate();
    };
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up},
                                         [&cycleBand, bookCount] { cycleBand(0, bookCount, -1); });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down},
                                         [&cycleBand, bookCount] { cycleBand(0, bookCount, +1); });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this, &cycleBand] {
      const int bookCount = static_cast<int>(recentBooks.size());
      cycleBand(bookCount, getMenuItemCount() - bookCount, -1);
    });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this, &cycleBand] {
      const int bookCount = static_cast<int>(recentBooks.size());
      cycleBand(bookCount, getMenuItemCount() - bookCount, +1);
    });
    return;
  }

  if (!coverGridUi && firstRenderDone) {
    if (pendingAutoWeatherFetch) {
      pendingAutoWeatherFetch = false;
      refreshWeatherNow(false);
      return;
    }

    const unsigned long nowMs = millis();
    if (nowMs - lastClockCheckMs >= 2000) {
      lastClockCheckMs = nowMs;
      struct tm nowTm{};
      bool haveTime = halClock.isAvailable() && halClock.localTime(nowTm);
      if (!haveTime) {
        const std::time_t t = std::time(nullptr);
        if (t > 1600000000) {
          localtime_r(&t, &nowTm);
          haveTime = true;
        }
      }
      if (haveTime) {
        const int curMin = nowTm.tm_hour * 60 + nowTm.tm_min;
        if (lastRenderedMinute >= 0 && curMin != lastRenderedMinute) {
          requestUpdate();
          return;
        }
      }
    }
  }

  // Match the rendered cover grid, which lays tiles inside getContentArea()
  // (origin content.x + contentSidePadding, span content.width). Using
  // screen-relative getScreenWidth()/contentSidePadding here offset the touch
  // targets from the drawn covers by content.x on bezel-inset panels (EEGO A4).
  const Rect content = UITheme::getInstance().getContentArea(renderer);
  const int screenHeight = renderer.getScreenHeight();

  const LandscapeHome side = landscapeHome(content);
#if FREEINK_DEVICE_PICCO
  // Tap the big clock for the landscape desk clock.
  Rect clockRect = homeWeatherTapRect(landscape ? side.clock : content, screenHeight, metrics);
  if (landscape) clockRect.y = side.clock.y + (side.clock.height - 238) / 2 - 4 + 174;
  int clockCol = -1;
  if (mappedInput.colTouch(clockCol, clockRect.x, clockRect.width, 1, clockRect.y - 174, clockRect.y - 30,
                           clockRect.width) == MappedInputManager::RowTouch::Tap) {
    startActivityForResult(std::make_unique<DeskClockActivity>(renderer, mappedInput),
                           [this](const ActivityResult&) { requestUpdate(); });
    return;
  }
#endif

  // Tap weather strip to refresh live weather.
  Rect weatherRect = homeWeatherTapRect(landscape ? side.clock : content, screenHeight, metrics);
  if (landscape) weatherRect.y = side.clock.y + (side.clock.height - 238) / 2 - 4 + 174;
  int weatherCol = -1;
  if (mappedInput.colTouch(weatherCol, weatherRect.x, weatherRect.width, 1, weatherRect.y,
                           weatherRect.y + weatherRect.height,
                           weatherRect.width) == MappedInputManager::RowTouch::Tap) {
    onWeatherTapped();
    return;
  }

  if (landscape) {
    const int books = static_cast<int>(recentBooks.size());
    for (int i = 0; i < books; ++i) {
      const Rect r = landscapeBookRect(side.books, i);
      int col = -1;
      const auto touch = mappedInput.colTouch(col, r.x, r.width, 1, r.y, r.y + r.height, r.width);
      if (touch == MappedInputManager::RowTouch::None) continue;
      if (touch == MappedInputManager::RowTouch::Tap) {
        selectorIndex = i;
        haptic_feedback::touchAction();
        activateSelection();
      }
      return;
    }
    const int items = menuCount - books;
    int row = -1;
    const int step = side.rail.height / items;
    const auto touch =
        mappedInput.rowTouch(row, side.rail.y, step, items, side.rail.x, side.rail.x + side.rail.width, step);
    if (touch == MappedInputManager::RowTouch::Tap) {
      selectorIndex = books + row;
      haptic_feedback::touchAction();
      activateSelection();
    }
    if (touch != MappedInputManager::RowTouch::None) return;
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) activateSelection();
    return;
  }

  const int coverColumnCount = std::max(1, metrics.homeRecentBooksCount);
  const int recentCount = std::min(static_cast<int>(recentBooks.size()), coverColumnCount);
  const int coverColumnWidth = (content.width - 2 * metrics.contentSidePadding) / coverColumnCount;
  const int coverY = homeCoverTop(content, screenHeight, metrics);
  int touchedBook = -1;
  const auto coverTouch =
      mappedInput.colTouch(touchedBook, content.x + metrics.contentSidePadding, coverColumnWidth, recentCount, coverY,
                           coverY + metrics.homeCoverTileHeight, coverColumnWidth);
  if (coverTouch != MappedInputManager::RowTouch::None) {
    // No touch-down highlight: repainting it cost a full panel refresh before
    // the tap's own. The tap selects and activates in one refresh.
    if (coverTouch != MappedInputManager::RowTouch::Down) {
      selectorIndex = touchedBook;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  const int renderedMenuCount =
      menuCount - (metrics.homeContinueReadingInMenu ? 0 : static_cast<int>(recentBooks.size()));
  const Rect bar = homeBottomBarRect(content, renderer.getScreenHeight(), metrics);
  const int slotWidth = renderedMenuCount > 0 ? bar.width / renderedMenuCount : 0;
  int menuCol = -1;
  const auto menuTouch =
      mappedInput.colTouch(menuCol, bar.x, slotWidth, renderedMenuCount, bar.y, bar.y + bar.height, slotWidth);
  if (menuTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex =
        metrics.homeContinueReadingInMenu ? menuCol : menuCol + static_cast<int>(recentBooks.size());
    if (menuTouch != MappedInputManager::RowTouch::Down) {  // no touch-down highlight, as above
      selectorIndex = touchedIndex;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelection();
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageHeight = renderer.getScreenHeight();
  // Content columns clear the bezel insets on rounded panels. The header
  // self-insets in drawHeader, so only the cover/menu need it here.
  const Rect content = UITheme::getInstance().getContentArea(renderer);

  renderer.clearScreen();
  if (coverGridUi) {
    const auto drawGrid = [&] {
      renderer.clearScreen();
      coverGridUi->setSelection(selectorIndex);
      UITheme::getInstance().drawCoverGridHome(*coverGridUi);
      // Front Left/Right walk the tabs, so their hints read Left/Right; the
      // side page buttons (unhinted) walk the covers.
      const auto labels = mappedInput.mapLabels(hasContinueReading ? tr(STR_RESUME) : "", tr(STR_SELECT),
                                                tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    };
    drawGrid();
    // Slot heights are recorded during the draw above; a change (first layout
    // pass, orientation switch) means the paths must point at those sizes and
    // any missing thumbs must be generated. Resolve the covers before the
    // panel is touched and redraw into the framebuffer, so Home paints once
    // instead of three e-ink refreshes (placeholder, placeholder, covers).
    const bool heightChanged = coverGridUi->takeThumbHeightChanged();
    if (heightChanged) {
      coverGridUi->refreshCoverPaths();
      recentsLoaded = false;
    }
    // Redraw only when the covers changed: the draw above already used them.
    if (!recentsLoaded && !recentsLoading && (loadRecentCovers(CoverGridHomeUi::THUMB_HEIGHT) || heightChanged)) {
      coverGridUi->refreshCoverPaths();
      drawGrid();
      if (coverGridUi->takeThumbHeightChanged()) {
        coverGridUi->refreshCoverPaths();
        recentsLoaded = false;
        requestUpdate();
      }
    }
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
    firstRenderDone = true;
    return;
  }
  // A cover snapshot from the other output polarity holds the other byte form (night mode keeps images pre-inverted so
  // they stay positive): pasting it back after a theme switch showed the cover as a negative. Redraw it instead.
  if (coverBufferStored && coverBufferInverted != display.isInverted()) {
    freeCoverBuffer();
    coverRendered = false;
  }
  bool bufferRestored = coverRendered && coverBufferStored && restoreCoverBuffer();
#if CROSSPOINT_GRAY_UI
  // A snapshot that cannot be pasted back (taken without the gray levels a
  // gray frame needs) is dropped, so the theme draws the cover from its file.
  if (coverRendered && coverBufferStored && !bufferRestored) {
    freeCoverBuffer();
    coverRendered = false;
  }
#endif

  // Minimal Home top status strip: battery only on top-right (the hero clock
  // below replaces the redundant small header clock).
  {
    const uint16_t pct = powerManager.getBatteryPercentage();
    const std::string pctStr = std::to_string(pct) + "%";
    const int battTotalW = metrics.batteryWidth + 4 + renderer.getTextWidth(SMALL_FONT_ID, pctStr.c_str());
    // In landscape it heads the icon rail, centred on the icons and wholly past the separator.
    const int battX = landscape ? content.x + content.width - kRailW + (kRailW - battTotalW) / 2
                                : content.x + content.width - metrics.contentSidePadding - battTotalW;
    GUI.drawBatteryLeft(renderer, Rect{battX, metrics.topPadding, metrics.batteryWidth, metrics.batteryHeight}, true);
  }

  if (landscape) {
    const LandscapeHome side = landscapeHome(content);
    drawLandscapeBook(side.books);
    drawClockAndWeatherHero(side.clock, side.clock.y, side.clock.y + side.clock.height);
    const std::vector<UIIcon> icons = menuIcons();
    const std::vector<const char*> labels = menuLabels();
    GUI.drawButtonMenu(
        renderer, side.rail, static_cast<int>(labels.size()), selectorIndex - static_cast<int>(recentBooks.size()),
        [&labels](int index) { return std::string(labels[index]); }, [&icons](int index) { return icons[index]; });
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
    firstRenderDone = true;
    if (!recentsLoaded && !recentsLoading) {
      recentsLoading = true;
      loadRecentCovers(kBookH);
    }
    return;
  }

  const int coverY = homeCoverTop(content, pageHeight, metrics);

  // Record the tile rect so storeCoverBuffer (called from the theme) knows
  // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
  // instead of the 48 KB full framebuffer the previous bind captured.
  coverRectX = content.x;
  coverRectY = coverY;
  coverRectW = content.width;
  coverRectH = metrics.homeCoverTileHeight;

  GUI.drawRecentBookCover(renderer, Rect{content.x, coverY, content.width, metrics.homeCoverTileHeight}, recentBooks,
                          selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          std::bind(&HomeActivity::storeCoverBuffer, this), continueReadingProgress);

  // Hero digital clock, date, and weather centered below the book card, above the icon dock.
  const Rect hero = homeHeroBounds(content, pageHeight, metrics);
  drawClockAndWeatherHero(content, hero.y, hero.y + hero.height);

  std::vector<const char*> menuItems = menuLabels();
  std::vector<UIIcon> icons = menuIcons();

  if (metrics.homeContinueReadingInMenu && !recentBooks.empty()) {
    // Insert Continue Reading at the top if enabled in theme
    menuItems.insert(menuItems.begin(), tr(STR_CONTINUE_READING));
    icons.insert(icons.begin(), Book);
  }

  GUI.drawButtonMenu(
      renderer, homeBottomBarRect(content, pageHeight, metrics), static_cast<int>(menuItems.size()),
      metrics.homeContinueReadingInMenu ? selectorIndex : selectorIndex - recentBooks.size(),
      [&menuItems](int index) { return std::string(menuItems[index]); }, [&icons](int index) { return icons[index]; });

  const auto labels = mappedInput.mapLabels(recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT), tr(STR_DIR_UP),
                                            tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  if (!firstRenderDone && BoardConfig::isPicco() && renderer.supportsAsyncRefresh()) {
    renderer.displayBufferAsync(cleanInitialRefresh ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  } else {
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
  }

  firstRenderDone = true;
  if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    const int themeThumbHeight = GUI.homeCoverThumbHeight(renderer);
    loadRecentCovers(themeThumbHeight > 0 ? themeThumbHeight : metrics.homeCoverHeight);
  }
}

std::vector<const char*> HomeActivity::menuLabels() const {
  std::vector<const char*> items = {tr(STR_BROWSE_FILES), tr(STR_LIBRARY), tr(STR_FILE_TRANSFER),
                                    tr(STR_SETTINGS_TITLE)};
  if (slotItem() != HomeMenuItem::NONE) {
    items.insert(items.begin() + 2, hasPlugins ? tr(STR_PLUGINS) : tr(STR_OPDS_BROWSER));
  }
  if (BoardConfig::isPicco()) items.insert(items.begin() + 2, tr(STR_ARTICLES));
  return items;
}

std::vector<UIIcon> HomeActivity::menuIcons() const {
  std::vector<UIIcon> icons = {Folder, Library, Transfer, Settings};
  if (slotItem() != HomeMenuItem::NONE) icons.insert(icons.begin() + 2, hasPlugins ? Plugins : Book);
  if (BoardConfig::isPicco()) icons.insert(icons.begin() + 2, Text);
  return icons;
}

bool HomeActivity::claimsStatusBandTap(const int x, const int y) const {
  if (!landscape) return false;
  const Rect area = landscapeHome(UITheme::getInstance().getContentArea(renderer)).books;
  for (int i = 0; i < static_cast<int>(recentBooks.size()); ++i) {
    const Rect r = landscapeBookRect(area, i);
    if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) return true;
  }
  return false;
}

void HomeActivity::drawLandscapeBook(const Rect& area) {
  if (recentBooks.empty()) {
    const char* message = tr(STR_NO_OPEN_BOOK);
    renderer.drawText(UI_12_FONT_ID, area.x + (area.width - renderer.getTextWidth(UI_12_FONT_ID, message)) / 2,
                      area.y + area.height / 2 - 12, message, true);
    return;
  }
  for (int i = 0; i < static_cast<int>(recentBooks.size()); ++i) {
    const RecentBook& book = recentBooks[i];
    const Rect r = landscapeBookRect(area, i);
    bool drawn = false;
    if (!book.coverBmpPath.empty()) {
      HalFile file;
      if (Storage.openFileForRead("HOME", UITheme::getCoverThumbPath(book.coverBmpPath, kBookH), file)) {
        Bitmap bitmap(file);
        if (bitmap.parseHeaders() == BmpReaderError::Ok) drawn = BaseTheme::drawCoverThumbFill(renderer, bitmap, r);
      }
    }
    drawn = drawn || book_card::article(renderer, r, book.path, book.title, book.author);
    book_card::finish(renderer, r, drawn, book.title, book.author, loadBookProgress(book.path));
    if (selectorIndex == i) renderer.drawRect(r.x - 7, r.y - 7, r.width + 14, r.height + 14, 6, true);
  }
}

void HomeActivity::onRecentBookSelected(const std::string& path) { activityManager.goToReader(path); }

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onLibraryOpen() {
  if (BoardConfig::isPicco() && LibrarianAskActivity::hasServer()) {
    activityManager.goToBooks();
  } else {
    activityManager.goToLibrary();
  }
}

void HomeActivity::onArticlesOpen() { activityManager.goToArticles(); }

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFileTransferOpen() { activityManager.goToFileTransfer(); }

void HomeActivity::onOpdsBrowserOpen() { activityManager.goToBrowser(); }

void HomeActivity::onPluginsOpen() { activityManager.goToPlugins(); }
