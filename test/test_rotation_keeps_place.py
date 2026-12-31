"""Run the reader's chapter-open code against saved portrait and landscape layouts (requires a C++20 compiler)."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
reader = (ROOT / "src/activities/reader/EpubReaderActivity.cpp").read_text()
section = (ROOT / "lib/Epub/Epub/Section.cpp").read_text()


def between(source, start, end):
    return start + source.split(start, 1)[1].split(end, 1)[0]


open_chapter = between(
    reader,
    "    const bool cacheLoaded = section->loadSectionFile(renderSpec);",
    "    if (!pendingAnchor.empty()) {\n      auto page = section->findAnchor(pendingAnchor);",
)
remember = (
    between(reader, "void EpubReaderActivity::rememberCurrentContentOffset() {", "\n}\n") + "\n}\n"
).replace("EpubReaderActivity::", "")
section_path = between(section, "static std::string sectionFilePath(", "\n}\n") + "\n}\n"

harness = r"""
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#define LOG_DBG(...) ((void)0)
#define LOG_ERR(...) ((void)0)
#define tr(x) #x
@PATH@
unsigned long millis() { return 0; }
struct { template <class... A> void drawPopup(A&&...) {} } GUI;
struct { void controllerIdle() {} } display;
namespace BoardConfig { bool isEegoA4() { return false; } }
struct FontCache { void releaseSdFontCaches() {} };
struct GfxRenderer {
  struct FrameBufferLoan { explicit FrameBufferLoan(GfxRenderer&) {} void end() {} };
  struct Fonts { int count(int) const { return 0; } };
  Fonts getTtfFonts() const { return {}; }
  FontCache* getFontCacheManager() { return nullptr; }
  bool hasFrameBuffer() const { return true; }
};
struct Spec { int fontId = 0; };
struct FakeEpub { size_t getCumulativeSpineItemSize(int i) const { return (i + 1) * 1000; } };

// A chapter whose pages start at `starts`; the first `saved` of them are on the card.
struct FakeSection {
  std::vector<uint32_t> starts;
  size_t saved = 0;
  size_t built = 0;
  bool building = false;
  int pageCount = 0;
  int currentPage = 0;
  bool loadSectionFile(const Spec&) { pageCount = static_cast<int>(saved); return saved > 0; }
  bool isPartial() const { return saved > 0 && saved < starts.size(); }
  bool isBuildComplete() const { return built == starts.size(); }
  bool hasHtmlCache() const { return true; }
  bool createSectionFile(const Spec&, const std::function<void()>&) { built = starts.size(); return true; }
  bool startBuild(const Spec&, const std::function<void()>&) { building = true; return true; }
  bool buildSomeMore(int pages) {
    built = std::min(starts.size(), built + pages);
    pageCount = static_cast<int>(std::max(saved, built));
    return true;
  }
  std::optional<uint16_t> getPageForAnchor(const std::string&) const { return std::nullopt; }
  std::optional<uint16_t> findAnchor(const std::string&) const { return std::nullopt; }
  std::optional<uint16_t> findAnchorDuringBuild(const std::string&) const { return std::nullopt; }
  std::optional<uint32_t> getVisibleTextOffsetForPage(uint16_t page) const {
    if (page >= std::max(saved, built)) return std::nullopt;
    return starts[page];
  }
  bool buildReachedVisibleTextOffset(uint32_t offset) const { return built > 0 && offset <= starts[built - 1]; }
  std::optional<uint16_t> getPageForVisibleTextOffset(uint32_t offset) const {
    const size_t known = std::max(saved, built);
    if (known == 0 || (known < starts.size() && offset > starts[known - 1])) return std::nullopt;
    uint16_t page = 0;
    for (size_t i = 0; i < known && starts[i] <= offset; ++i) page = static_cast<uint16_t>(i);
    return page;
  }
};

struct Reader {
  static constexpr int PARTIAL_REBUILD_START_MARGIN = 15;
  static constexpr int BUILD_POPUP_PAGE_THRESHOLD = 20;
  static constexpr size_t BUILD_POPUP_BYTE_THRESHOLD = 96 * 1024;
  static constexpr unsigned long BUILD_POPUP_DEADLINE_MS = 1000;
  static constexpr int BUILD_PAGES_PER_CHUNK = 8;
  GfxRenderer renderer;
  Spec renderSpec;
  std::unique_ptr<FakeEpub> epub = std::make_unique<FakeEpub>();
  std::unique_ptr<FakeSection> section;
  int currentSpineIndex = 3, cachedSpineIndex = 3, nextPageNumber = 0, cachedChapterTotalPageCount = 0;
  int pagesUntilFullRefresh = 0;
  std::optional<uint32_t> cachedVisibleTextOffset, pendingOffsetJump, placedOffset;
  int placedPage = 0;
  std::optional<int> pendingPageJump;
  std::string pendingAnchor;
  bool pendingPercentJump = false, buildPopupPending = false;
  void clearDeferredReposition() { cachedChapterTotalPageCount = 0; cachedVisibleTextOffset.reset(); }
  bool makeRoomForChapterBuild() { return true; }
  void showBuildError(const char* = "") { assert(false); }
  void showBuildPopup(GfxRenderer&, int&) {}

@REMEMBER@
  // What applyOrientation() does, then the render that follows it.
  void rotateTo(const std::vector<uint32_t>& starts) {
    rememberCurrentContentOffset();
    cachedChapterTotalPageCount = section->pageCount;
    nextPageNumber = section->currentPage;
    section = std::make_unique<FakeSection>();
    section->starts = starts;
    section->saved = starts.size();
    openChapter();
  }

  void openChapter() {
@OPEN@
  }
};

std::vector<uint32_t> pages(int count, uint32_t charsPerPage) {
  std::vector<uint32_t> starts;
  for (int i = 0; i < count; ++i) starts.push_back(i * charsPerPage);
  return starts;
}

// Opens a chapter remembered at `page` (starting at `offset`) of another layout.
Reader open(std::vector<uint32_t> starts, size_t saved, int page, uint32_t offset) {
  Reader r;
  r.section = std::make_unique<FakeSection>();
  r.section->starts = std::move(starts);
  r.section->saved = saved;
  r.nextPageNumber = page;
  r.cachedVisibleTextOffset = offset;
  r.cachedChapterTotalPageCount = 200;
  r.openChapter();
  return r;
}

int main() {
  // The two orientations never share a file.
  assert(sectionFilePath("/c", 7, false) == "/c/sections/7.bin");
  assert(sectionFilePath("/c", 7, true) != sectionFilePath("/c", 7, false));

  // Portrait page 100 starts at 100000. Landscape pages hold 800 characters, so that text is on page 125.
  const auto landscape = pages(250, 800);
  {
    const Reader r = open(landscape, 250, 100, 100000);  // saved in full
    assert(r.section->currentPage == 125);
    assert(!r.section->building);
    assert(!r.cachedVisibleTextOffset);
  }
  {
    const Reader r = open(landscape, 0, 100, 100000);  // first time in this orientation
    assert(r.section->currentPage == 125);
    assert(r.section->built < landscape.size());
  }
  {
    const Reader r = open(landscape, 180, 100, 100000);  // partly saved, well past the place
    assert(r.section->currentPage == 125);
    assert(!r.section->building);
  }
  {
    const Reader r = open(landscape, 130, 100, 100000);  // partly saved, just past: shown now, extended later
    assert(r.section->currentPage == 125);
    assert(r.section->building);
    assert(r.section->built == 0);
  }
  {
    const Reader r = open(landscape, 118, 100, 100000);  // partly saved, but short of the place
    assert(r.section->currentPage == 125);
    assert(r.section->building);
  }
  {
    // Same layout: pages 4 to 6 share an offset (full-page images), so the page number decides.
    std::vector<uint32_t> images = {0, 100, 200, 300, 400, 400, 400, 500};
    const Reader r = open(images, images.size(), 5, 400);
    assert(r.section->currentPage == 5);
  }
  {
    // Turning there and back returns to the same page, however often. A page turn starts from the new page.
    const auto portrait = pages(200, 1000);
    const auto sideways = pages(290, 690);
    Reader r = open(portrait, 200, 100, 100000);
    for (int i = 0; i < 5; ++i) {
      r.rotateTo(sideways);
      assert(r.section->currentPage == 144);  // starts at 99360, before the remembered text
      r.rotateTo(portrait);
      assert(r.section->currentPage == 100);
    }
    r.rotateTo(sideways);
    r.section->currentPage = 142;  // starts at 97980
    r.rotateTo(portrait);
    assert(r.section->currentPage == 97);
  }
  {
    // An explicit page jump still wins over the remembered text.
    Reader r;
    r.section = std::make_unique<FakeSection>();
    r.section->starts = landscape;
    r.section->saved = landscape.size();
    r.cachedVisibleTextOffset = 100000;
    r.pendingPageJump = 9;
    r.openChapter();
    assert(r.section->currentPage == 9);
    assert(!r.cachedVisibleTextOffset);
  }
}
"""
harness = harness.replace("@REMEMBER@", remember).replace("@PATH@", section_path).replace("@OPEN@", open_chapter)

with tempfile.TemporaryDirectory() as tmp:
    cpp, exe = Path(tmp) / "t.cpp", Path(tmp) / "t"
    cpp.write_text(harness)
    subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("Rotation keeps the reading place")
