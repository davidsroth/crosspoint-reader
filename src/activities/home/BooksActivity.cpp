#include "BooksActivity.h"

#include <ArduinoJson.h>
#include <Epub/converters/ImageDecoderFactory.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Logging.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "RecentBooksStore.h"
#include "activities/ActivityManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/LibrarianAskActivity.h"
#include "activities/reader/ReaderUtils.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/BookCard.h"
#include "components/ChunkedScrollbar.h"
#include "components/SeparateKey.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "util/ArticleThumb.h"
#include "util/BookCacheUtils.h"
#include "util/BookProgress.h"
#include "util/FinishedBooks.h"
#include "util/GlyphLibrary.h"
#include "util/JsonFile.h"
#include "util/LibrarianArt.h"
#include "util/OpdsFilename.h"
#include "util/PreferPsram.h"

namespace {
constexpr char SHELF_CACHE[] = "/.crosspoint/librarian_shelf.json";  // so the list shows without Wi-Fi
// Books marked finished by hand (see finished::isDone). The reading place is kept.
using finished::MARKS_FILE;

std::string finishedKey(const std::string& id, const std::string& path) { return id.empty() ? path : id; }

// Where downloads go, made if need be. Ask once for a whole shelf: each call reads the card.
// Normalised here too: the web settings page stores what was typed, and the index spells paths from the root.
std::string destinationFolder() {
  std::string folder = SETTINGS.opdsDownloadFolder;
  while (!folder.empty() && folder.back() == '/') folder.pop_back();
  if (!folder.empty() && folder.front() != '/') folder.insert(folder.begin(), '/');
  if (!folder.empty() && !Storage.exists(folder.c_str()) && !Storage.mkdir(folder.c_str())) folder.clear();
  return folder;
}

std::string destination(const std::string& author, const std::string& title,
                        const std::string& folder = destinationFolder()) {
  std::string path = folder;
  path += '/';
  path += opdsBookFilename(author, title, static_cast<OpdsFilenameFormat>(SETTINGS.opdsFilenameFormat));
  return path;
}

constexpr char COVER_DIR[] = "/.crosspoint/librarian_covers";
constexpr int kCoverW = 125, kCoverH = 188;  // the server's thumbnail size
constexpr int kColumnGap = 26, kRowGap = 12;
constexpr int kTabY = 56, kTabH = 56, kGridY = 126, kKeyH = 64;
constexpr int kRailW = 150;  // sideways

std::string coverPath(const std::string& id) { return std::string(COVER_DIR) + "/" + id + ".jpg"; }

std::string lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}
// FNV-1a of a path, lower case as the card ignores case: a shelf of whole paths would not fit the heap.
uint64_t pathKey(const std::string& path) {
  uint64_t hash = 14695981039346656037ULL;
  for (const char c : path) {
    hash = (hash ^ static_cast<uint8_t>(std::tolower(static_cast<unsigned char>(c)))) * 1099511628211ULL;
  }
  return hash;
}
std::string titleKey(const std::string& title) {
  const std::string key = lower(title);
  for (const char* article : {"the ", "a ", "an "}) {
    if (key.rfind(article, 0) == 0) return key.substr(std::char_traits<char>::length(article));
  }
  return key;
}
// "Last, First" as some files have it, turned round.
std::string displayAuthor(const std::string& author) {
  const size_t comma = author.find(", ");
  if (comma == std::string::npos) {
    // Some catalogues end the name with a full stop; an initial keeps its own.
    const size_t n = author.size();
    return n > 3 && author[n - 1] == '.' && author[n - 3] != ' ' && author[n - 3] != '.' ? author.substr(0, n - 1)
                                                                                         : author;
  }
  return author.substr(comma + 2) + " " + author.substr(0, comma);
}
std::string authorKey(const std::string& author) { return glyphKey(displayAuthor(author)); }

// What makes a file on the card the same book as a server one. Empty, which never matches, without both parts.
std::string matchKey(const std::string& title, const std::string& author) {
  const std::string titlePart = glyphKey(title), authorPart = authorKey(author);
  if (titlePart.empty() || authorPart.empty()) return {};
  return titlePart + '\t' + authorPart;
}

std::string surnameKey(const std::string& author) {
  const size_t space = author.find_last_of(' ');
  return lower(space == std::string::npos ? author : author.substr(space + 1) + author);
}
}  // namespace

void BooksActivity::onEnter() {
  Activity::onEnter();
  wifiWasOffOnEntry = WiFi.getMode() == WIFI_MODE_NULL;
  previousOrientation = renderer.getOrientation();
  shownOrientation = SETTINGS.orientation;
  if (followsRotation()) ReaderUtils::applyOrientation(renderer, shownOrientation);
  pending = Pending::None;
  status.clear();
  page = 0;
  sort = Sort::Recent;
  onDeviceOnly = false;
  query.clear();
  openAuthor.clear();
  menuBook = -1;
  reload();
  requestUpdate();
  if (!Storage.exists(SHELF_CACHE)) {
    start(Pending::Refresh);
  } else if (coversMissing() && WiFi.status() == WL_CONNECTED) {
    pending = Pending::Covers;
  }
}

void BooksActivity::onExit() {
  Activity::onExit();
  renderer.setOrientation(previousOrientation);
  if (wifiWasOffOnEntry && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
}

void BooksActivity::loadShelf() {
  books.clear();
  JsonDocument doc;
  if (!Storage.exists(SHELF_CACHE) || !parseJsonFile(SHELF_CACHE, doc)) return;
  const JsonArrayConst shelf = doc.as<JsonArrayConst>();
  books.reserve(std::min(shelf.size(), MAX_BOOKS));
  for (const JsonObjectConst entry : shelf) {
    if (books.size() >= MAX_BOOKS) break;
    Book book;
    book.id = entry["id"] | "";
    book.title = entry["title"] | "";
    book.author = entry["author"] | "";
    book.art = entry["art"] | 0U;
    book.cover = (entry["cover"] | 0) != 0;
    book.aside = (entry["aside"] | 0) != 0;
    if (!book.id.empty() && !book.title.empty()) books.push_back(std::move(book));
  }
}

// Without the index, ask the card about each download.
void BooksActivity::markDownloads() {
  const std::string folder = destinationFolder();
  for (auto& book : books) {
    const std::string dest = destination(book.author, book.title, folder);
    book.ownFile = Storage.exists(dest.c_str());
    book.path = book.ownFile ? dest : "";
    book.progress = -1;
  }
}

// Matches server books to files by download path, then by title and author.
void BooksActivity::findOnCard() {
  std::vector<std::string> keys;  // one per server book
  keys.reserve(books.size());
  std::vector<std::pair<uint64_t, uint16_t>> downloads;  // download path, server book
  downloads.reserve(books.size());
  const std::string folder = destinationFolder();
  for (size_t i = 0; i < books.size(); ++i) {
    Book& book = books[i];
    book.ownFile = false;
    book.path.clear();
    keys.push_back(matchKey(book.title, book.author));
    downloads.emplace_back(pathKey(destination(book.author, book.title, folder)), static_cast<uint16_t>(i));
  }
  std::sort(downloads.begin(), downloads.end());

  struct Reader {
    library::LibraryIndexFile index;
    library::ClixRecord record;
  };
  auto reader = makeUniqueNoThrow<Reader>();
  if (!reader) {
    LOG_ERR("BOOKS", "OOM: library index");
    return markDownloads();
  }
  auto& index = reader->index;
  if (library::isLibraryIndexDirty() || !index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("BOOKS", "Cannot read the library");
      return markDownloads();
    }
  }
  std::vector<uint16_t> unclaimed;  // index rows that are not a download
  unclaimed.reserve(index.bookCount());
  std::string path, title, author;
  const std::string folderPrefix = lower(folder + "/");
  bool folderIndexed = false;
  // Downloads are claimed by path first, so another copy's title match cannot take one. A download needs no title.
  for (uint16_t row = 0; row < index.bookCount(); ++row) {
    const uint16_t ordinal = index.ordinalForRow(library::SortOrder::RecentDesc, row);
    if (!index.readRecord(ordinal, reader->record) || !index.readPath(reader->record, path)) continue;
    folderIndexed = folderIndexed || lower(path.substr(0, folderPrefix.size())) == folderPrefix;
    const uint64_t wanted = pathKey(path);
    auto found = std::lower_bound(downloads.begin(), downloads.end(), std::make_pair(wanted, uint16_t{0}));
    if (found == downloads.end() || found->first != wanted) {
      unclaimed.push_back(ordinal);
      continue;
    }
    for (; found != downloads.end() && found->first == wanted; ++found) {
      Book& book = books[found->second];
      // The path download() opened, not the card's spelling: the reading position is filed under it.
      book.path = destination(book.author, book.title, folder);
      book.ownFile = true;
    }
  }
  // A download folder the library does not walk: only the card can say.
  if (!folderIndexed) markDownloads();
  // The rest match a server book by title and author, or stand on their own.
  std::vector<Book> local;
  for (const uint16_t ordinal : unclaimed) {
    if (!index.readRecord(ordinal, reader->record) || !index.readPath(reader->record, path) ||
        !index.readTitle(reader->record, title))
      continue;
    if (!index.readAuthor(reader->record, author)) author.clear();
    if (std::any_of(books.begin(), books.end(), [&path](const Book& book) { return book.path == path; })) continue;
    const std::string key = matchKey(title, author);
    // A second copy of a set-aside book is hidden with it.
    bool aside = false;
    for (size_t j = 0; !key.empty() && !aside && j < keys.size(); ++j) aside = books[j].aside && keys[j] == key;
    if (aside) continue;
    size_t i = 0;
    while (i < keys.size() && (key.empty() || !books[i].path.empty() || keys[i] != key)) ++i;
    if (i < keys.size()) {
      books[i].path = path;
      continue;
    }
    // Articles have their own screen.
    if (articleThumb::isArticle(path) || books.size() + local.size() >= MAX_BOOKS) continue;
    Book book;
    book.title = title;
    book.author = author;
    book.path = path;
    local.push_back(std::move(book));
  }
  for (auto& book : local) books.push_back(std::move(book));

  JsonDocument marked;
  const String raw = Storage.readFile(MARKS_FILE);
  if (!raw.isEmpty() && deserializeJson(marked, raw.c_str()) != DeserializationError::Ok) marked.clear();
  // Progress is read as a book comes on screen: for a whole shelf it took seconds.
  std::vector<std::string> unfiled;  // marked by id before the path was kept too
  const auto has = [&marked](const std::string& wanted) {
    for (const JsonVariantConst key : marked.as<JsonArrayConst>()) {
      if (wanted == (key | "")) return true;
    }
    return false;
  };
  for (auto& book : books) {
    book.progress = PROGRESS_UNREAD;
    book.finished = has(finishedKey(book.id, book.path));
    if (book.finished && !book.path.empty() && !has(book.path)) unfiled.push_back(book.path);
  }
  if (!unfiled.empty()) {
    for (const auto& path : unfiled) marked.as<JsonArray>().add(path);
    String out;
    serializeJson(marked, out);
    Storage.writeFile(MARKS_FILE, out);
  }
}

void BooksActivity::loadProgress(Book& book) {
  if (book.progress != PROGRESS_UNREAD) return;
  book.progress = book.path.empty() ? -1 : loadBookProgress(book.path);
  if (book.progress >= 100) book.finished = true;
}

// Recent: opened books first, then the server's order, which is newest added first.
void BooksActivity::applySort() {
  order.clear();
  order.reserve(books.size());
  const std::string wanted = lower(query);
  for (size_t i = 0; i < books.size(); ++i) {
    if (onDeviceOnly && books[i].path.empty()) continue;
    if (!wanted.empty() && lower(books[i].title + " " + books[i].author).find(wanted) == std::string::npos) continue;
    if (sort == Sort::Author && !openAuthor.empty() && authorKey(books[i].author) != openAuthor) continue;
    order.push_back(static_cast<uint16_t>(i));
  }
  if (sort == Sort::Recent) {
    const auto& recent = RECENT_BOOKS.getBooks();
    const auto rank = [this, &recent](const uint16_t i) {
      for (size_t r = 0; r < recent.size(); ++r) {
        if (!books[i].path.empty() && recent[r].path == books[i].path) return r;
      }
      return recent.size();
    };
    std::stable_sort(order.begin(), order.end(), [&rank](uint16_t a, uint16_t b) { return rank(a) < rank(b); });
  } else {
    std::vector<std::string> keys;
    keys.reserve(books.size());
    for (const auto& book : books) {
      // Within one author's folder the titles are what differ.
      keys.push_back(sort == Sort::Title || !openAuthor.empty() ? titleKey(book.title)
                                                                : surnameKey(displayAuthor(book.author)));
    }
    std::stable_sort(order.begin(), order.end(), [&keys](uint16_t a, uint16_t b) { return keys[a] < keys[b]; });
  }
  buildFolders();
  page = std::min(page, pageCount() - 1);
}

// `order` is already by surname, so each author's books sit together.
void BooksActivity::buildFolders() {
  folders.clear();
  if (!showingFolders()) return;
  for (const uint16_t i : order) {
    const std::string key = authorKey(books[i].author);
    if (folders.empty() || folders.back().key != key) {
      const std::string name = displayAuthor(books[i].author);
      folders.push_back({key, name.empty() ? "Unknown" : name, 0});
    }
    ++folders.back().count;
  }
}

void BooksActivity::closeFolder() {
  {
    RenderLock lock;
    openAuthor.clear();
    applySort();
    page = std::min(folderPage, pageCount() - 1);
  }
  showPage(page);
}

// The author's glyph when there is one, else their initials set large; the name below either.
void BooksActivity::drawFolder(const Folder& folder, const Rect& r) const {
  // Smaller than a cover so two name lines and the count fit above the next row.
  const Rect art{r.x + 7, r.y, r.width - 14, r.width - 14};
  bool drawn = false;
  HalFile file;
  if (Storage.openFileForRead("BOOKS", std::string(GLYPH_DIR) + "author/" + folder.key + ".bmp", file)) {
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      drawn = renderer.drawBitmap1Bit(bitmap, art.x + 6, art.y + 6, art.width - 12, art.height - 12);
    }
  }
  if (!drawn) {
    std::string initials;
    bool atStart = true;
    for (const char c : folder.name) {
      if (atStart && c >= 'A' && c <= 'Z') initials += c;
      atStart = c == ' ' || c == '.';
    }
    if (initials.size() > 2) initials = std::string{initials.front(), initials.back()};
    renderer.drawText(
        UI_12_FONT_ID,
        art.x + (art.width - renderer.getTextWidth(UI_12_FONT_ID, initials.c_str(), EpdFontFamily::BOLD)) / 2,
        art.y + (art.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, initials.c_str(), true, EpdFontFamily::BOLD);
  }
  renderer.drawRoundedRect(art.x, art.y, art.width, art.height, separate_key::kBorder, separate_key::kRadius, true);
  int y = art.y + art.height + 6;
  for (const auto& line : renderer.wrappedText(UI_10_FONT_ID, folder.name.c_str(), r.width, 2, EpdFontFamily::BOLD)) {
    renderer.drawText(UI_10_FONT_ID, r.x, y, line.c_str(), true, EpdFontFamily::BOLD);
    y += renderer.getLineHeight(UI_10_FONT_ID);
  }
  char count[16];
  std::snprintf(count, sizeof(count), folder.count == 1 ? "%d book" : "%d books", folder.count);
  renderer.drawText(SMALL_FONT_ID, r.x, y, count, true);
}

int BooksActivity::pageCount() const { return std::max(1, (itemCount() + perPage() - 1) / perPage()); }

Rect BooksActivity::cell(const int slot) const {
  const int cols = columns();
  const int width = cols * kCoverW + (cols - 1) * kColumnGap;
  const int area = sideways() ? scrollTrack().x - 8 : renderer.getScreenWidth();
  const int top = sideways() ? gridTop() : kGridY;
  return Rect{(area - width) / 2 + (slot % cols) * (kCoverW + kColumnGap),
              top + (slot / cols) * (kCoverH + (sideways() ? 2 * kRowGap : kRowGap)), kCoverW, kCoverH};
}

Rect BooksActivity::scrollTrack() const {
  if (sideways()) {
    const int x = renderer.getScreenWidth() - kRailW - 2 * separate_key::kMargin - chunked_scrollbar::kWidth;
    return Rect{x, gridTop(), chunked_scrollbar::kWidth, gridBottom() - gridTop()};
  }
  return Rect{renderer.getScreenWidth() - chunked_scrollbar::kWidth - 4, kGridY, chunked_scrollbar::kWidth,
              3 * kCoverH + 2 * kRowGap};
}

int BooksActivity::gridTop() const { return (renderer.getScreenHeight() - 2 * kCoverH - 2 * kRowGap) / 2; }

int BooksActivity::gridBottom() const { return gridTop() + 2 * kCoverH + 2 * kRowGap; }

// Sideways: the three sorts, then search, on device and refresh, under the heading and level with the covers.
Rect BooksActivity::railKey(const int i) const {
  constexpr int kHeading = 44, kGroupGap = 16;
  const int top = gridTop() + kHeading;
  const int height = (gridBottom() - top - 5 * separate_key::kGap - kGroupGap) / 6;
  return Rect{renderer.getScreenWidth() - kRailW - separate_key::kMargin,
              top + i * (height + separate_key::kGap) + (i >= 3 ? kGroupGap : 0), kRailW, height};
}

Rect BooksActivity::tab(const int i) const {
  if (sideways()) return railKey(i);
  const int width = (renderer.getScreenWidth() - 2 * separate_key::kMargin - 2 * separate_key::kGap) / 3;
  return Rect{separate_key::kMargin + i * (width + separate_key::kGap), kTabY, width, kTabH};
}

Rect BooksActivity::key(const int i) const {
  Rect r = tab(i);
  r.y = renderer.getScreenHeight() - kKeyH - separate_key::kGap;
  r.height = kKeyH;
  return r;
}

Rect BooksActivity::deviceKey() const {
  if (sideways()) return railKey(4);
  return Rect{renderer.getScreenWidth() - separate_key::kMargin - 122, 8, 122, 40};
}

Rect BooksActivity::searchKey() const {
  if (sideways()) return railKey(3);
  const Rect device = deviceKey();
  return Rect{device.x - separate_key::kGap - 92, device.y, 92, device.height};
}

Rect BooksActivity::refreshKey() const {
  if (sideways()) return railKey(5);
  const Rect search = searchKey();
  return Rect{search.x - separate_key::kGap - 92, search.y, 92, search.height};
}

// The heading, which also goes back: to the folders from inside one, else Home.
Rect BooksActivity::backArea() const {
  if (sideways()) return Rect{railKey(0).x, 0, kRailW, railKey(0).y - 4};
  return Rect{0, 0, (inFolder() ? searchKey().x : refreshKey().x), kTabY};
}

void BooksActivity::reload() {
  const unsigned long start = millis();
  const PreferPsram psram;
  loadShelf();
  findOnCard();
  // Only now: matching them first keeps their files from showing as books found on the card.
  books.erase(std::remove_if(books.begin(), books.end(), [](const Book& book) { return book.aside; }), books.end());
  applySort();
  // Read over serial to benchmark the Library.
  LOG_INF("BOOKS", "load: %lu ms, %zu books, min free heap %zu", millis() - start, books.size(),
          HalMemory::getInternalHeap().minFreeBytes);
}

void BooksActivity::refilter() {
  {
    RenderLock lock;
    page = 0;
    applySort();
  }
  showPage(0);
}

void BooksActivity::launchSearch() {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, "Search books", query, 48,
                                                           InputType::Text, /*dictation=*/true);
  if (!keyboard) return;
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      query = std::get<KeyboardResult>(result.data).text;
      refilter();
    }
    requestUpdate();
  });
}

// ---- Long-press actions

void BooksActivity::toggleFinished(Book& book) {
  JsonDocument marked;
  const String raw = Storage.readFile(MARKS_FILE);
  if (!raw.isEmpty() && deserializeJson(marked, raw.c_str()) != DeserializationError::Ok) marked.clear();
  const std::string key = finishedKey(book.id, book.path);
  JsonDocument next;
  JsonArray keys = next.to<JsonArray>();
  for (const JsonVariantConst entry : marked.as<JsonArrayConst>()) {
    if (key != (entry | "") && (book.path.empty() || book.path != (entry | ""))) keys.add(entry);
  }
  book.finished = !book.finished;
  if (book.finished) {
    keys.add(key);
    if (!book.path.empty() && book.path != key) keys.add(book.path);
  }
  String out;
  serializeJson(next, out);
  if (!Storage.writeFile(MARKS_FILE, out)) status = "could not save";
}

int BooksActivity::menuActions(Action* out) const {
  const Book& book = books[menuBook];
  int count = 0;
  if (book.progress < 100) out[count++] = Action::Finish;  // one read to the end stays finished
  if (!book.path.empty()) out[count++] = Action::Remove;
  if (!book.path.empty() && !book.id.empty()) out[count++] = Action::Art;
  if (!book.id.empty()) out[count++] = Action::Delete;
  return count;
}

// Two columns up from the bottom edge; a lone last key spans both.
Rect BooksActivity::menuKey(const int i, const int count) const {
  const int width = (renderer.getScreenWidth() - 2 * separate_key::kMargin - separate_key::kGap) / 2;
  const int rows = (count + 1) / 2;
  const int y = renderer.getScreenHeight() - separate_key::kMargin - (rows - i / 2) * (separate_key::kHeight) -
                (rows - 1 - i / 2) * separate_key::kGap;
  const bool lone = i == count - 1 && count % 2 == 1;
  return Rect{separate_key::kMargin + (i % 2) * (width + separate_key::kGap), y,
              lone ? 2 * width + separate_key::kGap : width, separate_key::kHeight};
}

void BooksActivity::removeFromCard(Book& book) {
  // Only the file goes: the reading position and highlights stay for the next download.
  if (!Storage.remove(book.path.c_str())) {
    LOG_ERR("BOOKS", "cannot remove %s", book.path.c_str());
    status = "could not remove";
    return;
  }
  RECENT_BOOKS.removeByPath(book.path);
  library::markLibraryIndexDirty();
  reload();
}

void BooksActivity::deleteFromLibrary(const int index) {
  popup("Deleting...");
  std::string url, token;
  bool ok = false;
  if (LibrarianAskActivity::loadConfig(url, token)) {
    freeink::SecureHttpClient http;
    http.setInsecure();
    http.setReuse(false);
    http.setTimeout(15000);
    if (http.begin((url + "/v1/books/" + books[index].id).c_str())) {
      http.addHeader("Authorization", "Bearer " + token);
      ok = http.sendRequest(
               "DELETE", nullptr, 0, [](const uint8_t*, size_t) { return true; }, [] { return false; }) == 200;
      http.end();
    }
  }
  if (!ok) {
    status = "could not delete";
    requestUpdate();
    return;
  }
  // The cached list still has it until the next refresh.
  refresh();
}

void BooksActivity::runAction(const Action action) {
  const int index = menuBook;
  // A card-only book has nowhere to come back from, and a title match may not be the server's copy.
  const bool destructive =
      action == Action::Delete || (action == Action::Remove && (books[index].id.empty() || !books[index].ownFile));
  if (destructive && confirming != action) {
    confirming = action;
    requestUpdate();
    return;
  }
  {
    RenderLock lock;
    menuBook = -1;
    confirming.reset();
  }
  requestUpdate();
  Book& book = books[index];
  if (action == Action::Finish) {
    RenderLock lock;
    toggleFinished(book);
  } else if (action == Action::Art) {
    LibrarianAskContext context;
    context.bookTitle = book.title;
    context.bookAuthor = book.author;
    context.artBookPath = book.path;
    auto art = makeUniqueNoThrow<LibrarianAskActivity>(renderer, mappedInput, std::move(context));
    if (art) startActivityForResult(std::move(art), [this](const ActivityResult&) { requestUpdate(); });
  } else if (action == Action::Remove) {
    RenderLock lock;
    removeFromCard(book);
  } else if (action == Action::Delete) {
    pendingBook = index;
    start(Pending::Delete);
  }
}

void BooksActivity::drawMenu() const {
  Action actions[4];
  const int count = menuActions(actions);
  const Book& book = books[menuBook];
  const int top = menuKey(0, count).y - 76;
  renderer.fillRect(0, top, renderer.getScreenWidth(), renderer.getScreenHeight() - top, false);
  renderer.fillRect(0, top, renderer.getScreenWidth(), 4, true);
  const int width = renderer.getScreenWidth() - 2 * separate_key::kMargin;
  renderer.drawText(UI_12_FONT_ID, separate_key::kMargin, top + 16,
                    renderer.truncatedText(UI_12_FONT_ID, book.title.c_str(), width, EpdFontFamily::BOLD).c_str(), true,
                    EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, separate_key::kMargin, top + 46,
                    renderer.truncatedText(UI_10_FONT_ID, book.author.c_str(), width).c_str(), true);
  for (int i = 0; i < count; ++i) {
    const Rect r = menuKey(i, count);
    const char* label = "";
    KeyMark mark = KeyMark::Bar;
    switch (actions[i]) {
      case Action::Finish:
        label = book.finished ? "unfinished" : "finished";
        mark = KeyMark::Diamond;
        break;
      case Action::Art:
        label = "lock art";
        mark = KeyMark::Target;
        break;
      case Action::Remove:
        label = confirming == Action::Remove ? "tap again" : "remove copy";
        mark = KeyMark::Ring;
        break;
      case Action::Delete:
        label = confirming == Action::Delete ? "tap again" : "delete";
        mark = KeyMark::Triangle;
        break;
    }
    separate_key::drawOutline(renderer, r, false);
    separate_key::drawMark(renderer, r, mark);
    separate_key::drawLabel(renderer, r, label);
    if (actions[i] == Action::Delete) {
      renderer.drawText(SMALL_FONT_ID, r.x + separate_key::kPad, r.y + 34, "from librarian", true);
    } else if (actions[i] == Action::Remove) {
      renderer.drawText(SMALL_FONT_ID, r.x + separate_key::kPad, r.y + 34, "from this device", true);
    }
  }
}

void BooksActivity::showPage(const int next) {
  RenderLock lock;
  page = (next + pageCount()) % pageCount();
  requestUpdate();
  if (coversMissing() && WiFi.status() == WL_CONNECTED) pending = Pending::Covers;
}

bool BooksActivity::coversMissing() const {
  if (showingFolders()) return false;
  for (int i = page * perPage(); i < std::min<int>(order.size(), (page + 1) * perPage()); ++i) {
    const Book& book = books[order[i]];
    if (book.cover && !Storage.exists(coverPath(book.id).c_str())) return true;
  }
  return false;
}

void BooksActivity::fetchCovers() {
  std::string url, token;
  if (!LibrarianAskActivity::loadConfig(url, token)) return;
  if (!Storage.exists(COVER_DIR) && !Storage.mkdir(COVER_DIR)) return;
  for (int i = page * perPage(); i < std::min<int>(order.size(), (page + 1) * perPage()); ++i) {
    const Book& book = books[order[i]];
    const std::string dest = coverPath(book.id);
    if (!book.cover || Storage.exists(dest.c_str())) continue;
    if (HttpDownloader::downloadToFile(url + "/v1/books/" + book.id + "/cover", dest, nullptr, nullptr, "", "",
                                       {{"Authorization", "Bearer " + token}}) != HttpDownloader::OK) {
      break;  // the next page turn tries again
    }
  }
}

void BooksActivity::activate(const int position) {
  if (position < 0 || position >= static_cast<int>(order.size())) return;
  const int index = order[position];
  if (books[index].path.empty()) {
    pendingBook = index;
    start(Pending::Download);
  } else {
    activityManager.goToReader(books[index].path);
  }
}

// Connects first; the work itself runs from loop(), after this screen is back on top.
void BooksActivity::start(const Pending what) {
  pending = what;
  if (WiFi.status() == WL_CONNECTED) return;
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    pending = Pending::None;
    return;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || WiFi.status() != WL_CONNECTED) pending = Pending::None;
    requestUpdate();
  });
}

// Keeps the first item on show in view under the new layout.
void BooksActivity::turn() {
  RenderLock lock;
  const int first = page * perPage();
  menuBook = -1;
  confirming.reset();
  shownOrientation = SETTINGS.orientation;
  ReaderUtils::applyOrientation(renderer, shownOrientation);
  page = first / perPage();
  requestUpdate();
}

void BooksActivity::loop() {
  if (followsRotation() && SETTINGS.orientation != shownOrientation) return turn();
  if (pending != Pending::None && WiFi.status() == WL_CONNECTED) {
    runPending();
    return;
  }
  using Button = MappedInputManager::Button;
  if (menuBook >= 0) {
    int tx = 0, ty = 0;
    Action actions[4];
    const int count = menuActions(actions);
    bool close = mappedInput.wasReleased(Button::Back);
    if (mappedInput.wasScreenTapped(tx, ty)) {
      for (int i = 0; i < count; ++i) {
        const Rect r = menuKey(i, count);
        if (tx < r.x || tx >= r.x + r.width || ty < r.y || ty >= r.y + r.height) continue;
        runAction(actions[i]);
        return;
      }
      // A tap on the grid above the sheet closes it too.
      close = close || ty < menuKey(0, count).y - 76 || ty >= menuKey(count - 1, count).y;
    }
    if (close) {
      RenderLock lock;
      menuBook = -1;
      confirming.reset();
      requestUpdate();
    }
    return;
  }
  int pressX = 0, pressY = 0;
  if (mappedInput.wasScreenLongPress(pressX, pressY)) {
    for (int slot = 0; slot < perPage() && !showingFolders(); ++slot) {
      const Rect r = cell(slot);
      const int position = page * perPage() + slot;
      if (position < static_cast<int>(order.size()) && pressX >= r.x && pressX < r.x + r.width && pressY >= r.y &&
          pressY < r.y + r.height) {
        RenderLock lock;
        menuBook = order[position];
        confirming.reset();
        requestUpdate();
      }
    }
    return;
  }
  if (mappedInput.wasReleased(Button::Back)) {
    if (inFolder()) return closeFolder();
    activityManager.goHome(HomeMenuItem::LIBRARY);
    return;
  }
  // The side buttons turn pages; books are chosen by touch.
  if (mappedInput.wasPressed(Button::PageForward)) return showPage(page + 1);
  if (mappedInput.wasPressed(Button::PageBack)) return showPage(page - 1);
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Left) return showPage(page + 1);
  if (swipe == MappedInputManager::SwipeDir::Right) return showPage(page - 1);

  int x = 0, y = 0;
  if (!mappedInput.wasScreenTapped(x, y)) return;
  const auto in = [x, y](const Rect& r) { return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height; };
  if (in(deviceKey())) {
    onDeviceOnly = !onDeviceOnly;
    refilter();
    return;
  }
  if (in(searchKey())) {
    if (query.empty()) {
      launchSearch();
    } else {
      query.clear();
      refilter();
    }
    return;
  }
  if (!inFolder() && in(refreshKey())) return start(Pending::Refresh);
  if (in(backArea())) {
    if (inFolder()) return closeFolder();
    activityManager.goHome(HomeMenuItem::LIBRARY);
    return;
  }
  for (int i = 0; i < 3; ++i) {
    if (in(tab(i))) {
      {
        RenderLock lock;
        sort = static_cast<Sort>(i);
        openAuthor.clear();
        page = 0;
        applySort();
      }
      showPage(0);
      return;
    }
  }
  if (!sideways() && in(key(0))) return showPage(page - 1);
  if (!sideways() && in(key(2))) return showPage(page + 1);
  const int chunk = chunked_scrollbar::pageAt(scrollTrack(), x, y, pageCount());
  if (chunk >= 0) return showPage(chunk);
  for (int slot = 0; slot < perPage(); ++slot) {
    if (!in(cell(slot))) continue;
    const int position = page * perPage() + slot;
    if (!showingFolders()) return activate(position);
    if (position >= static_cast<int>(folders.size())) return;
    {
      RenderLock lock;
      folderPage = page;
      openAuthor = folders[position].key;
      openAuthorName = folders[position].name;
      page = 0;
      applySort();
    }
    return showPage(0);
  }
}

void BooksActivity::runPending() {
  const Pending what = pending;
  if (what == Pending::Refresh) {
    refresh();
  } else if (pendingBook >= 0 && pendingBook < static_cast<int>(books.size())) {
    if (what == Pending::Download) download(pendingBook);
    if (what == Pending::Delete) deleteFromLibrary(pendingBook);
  }
  if (coversMissing()) {
    fetchCovers();
    requestUpdate();
  }
  pending = Pending::None;
}

void BooksActivity::popup(const char* message) {
  RenderLock lock;
  GUI.drawPopup(renderer, message);
}

void BooksActivity::refresh() {
  popup(tr(STR_UPDATING));
  std::string url, token;
  const std::string staged = std::string(SHELF_CACHE) + ".part";
  bool fetched = false;
  if (LibrarianAskActivity::loadConfig(url, token)) {
    fetched = HttpDownloader::downloadToFile(url + "/v1/shelf?aside=1", staged, nullptr, nullptr, "", "",
                                             {{"Authorization", "Bearer " + token}}) == HttpDownloader::OK;
  }
  // Art stamps from the last list, to tell which images changed.
  std::vector<std::pair<std::string, uint32_t>> before;
  {
    const PreferPsram psram;
    before.reserve(books.size());
    for (const auto& book : books) before.emplace_back(book.id, book.art);
  }

  if (fetched) {
    const PreferPsram psram;
    // Keep the last good list unless this is a whole JSON array. Only the ids are held while checking.
    JsonDocument filter, ids;
    filter[0]["id"] = true;
    fetched = parseJsonFile(staged.c_str(), ids, DeserializationOption::Filter(filter)) && ids.is<JsonArrayConst>() &&
              Storage.replaceFile(staged.c_str(), SHELF_CACHE);
  }
  Storage.remove(staged.c_str());
  {
    RenderLock lock;
    reload();  // the last good list if this fetch failed
  }
  if (fetched) {
    for (const auto& book : books) {
      if (book.path.empty() || book.art == 0) continue;
      const auto old = std::find_if(before.begin(), before.end(), [&](const auto& e) { return e.first == book.id; });
      const bool same = old != before.end() && old->second == book.art;
      if (same && Storage.exists(librarianArt::sidecarPath(book.path).c_str())) continue;
      if (librarianArt::fetch(url, token, book.path, book.title, book.author) == librarianArt::Result::Failed) break;
    }
    librarianArt::syncDefaults(url, token);
  }
  status = fetched ? "" : "no connection";
  requestUpdate();
}

void BooksActivity::download(const int index) {
  const Book& book = books[index];
  popup(tr(STR_DOWNLOADING));
  std::string url, token;
  const std::string dest = destination(book.author, book.title);
  const bool ok = LibrarianAskActivity::loadConfig(url, token) &&
                  HttpDownloader::downloadToFile(url + "/v1/books/" + book.id + "/file", dest, nullptr, nullptr, "", "",
                                                 {{"Authorization", "Bearer " + token}}) == HttpDownloader::OK;
  if (!ok) {
    status = lower(tr(STR_DOWNLOAD_FAILED));
    requestUpdate();
    return;
  }
  library::markLibraryIndexDirty();
  librarianArt::fetch(url, token, dest, book.title, book.author);  // best effort
  activityManager.goToReader(dest);
}

// A cover, or the title and author on a plain card. A book still on the server carries a download tab.
void BooksActivity::drawCover(const Book& book, const Rect& r) const {
  bool drawn = false;
  const std::string image = coverPath(book.id);
  if (book.cover && Storage.exists(image.c_str())) {
    if (ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(image)) {
      RenderConfig config{r.x, r.y, r.width, r.height};
      renderer.physicalRect(config.x, config.y, config.maxWidth, config.maxHeight);
      [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
      drawn = decoder->decodeToFramebuffer(image, renderer, config);
    }
  }
  book_card::finish(renderer, r, drawn, book.title, book.author, book.finished ? 100 : book.progress);

  if (book.path.empty()) {
    const Rect tag{r.x + r.width - 34, r.y + r.height - 34, 34, 34};
    renderer.fillRect(tag.x, tag.y, tag.width, tag.height, false);
    renderer.drawRect(tag.x, tag.y, tag.width, tag.height, separate_key::kBorder, true);
    const int cx = tag.x + tag.width / 2;
    renderer.fillRect(cx - 2, tag.y + 7, 4, 12, true);
    for (int row = 0; row < 7; ++row) renderer.fillRect(cx - 7 + row, tag.y + 16 + row, 15 - 2 * row, 1, true);
    renderer.fillRect(cx - 8, tag.y + 26, 17, 2, true);
  }
}

void BooksActivity::render(RenderLock&&) {
  const unsigned long drawStart = millis();
  renderer.clearScreen();
  std::string heading = "< library";
  if (inFolder()) {
    heading = "< " +
              renderer.truncatedText(UI_12_FONT_ID, openAuthorName.c_str(), backArea().width - 40, EpdFontFamily::BOLD);
  }
  renderer.drawText(UI_12_FONT_ID, sideways() ? backArea().x : separate_key::kMargin, sideways() ? gridTop() : 16,
                    heading.c_str(), true, EpdFontFamily::BOLD);
  const auto headerKey = [this](const Rect& r, const char* label, const bool on) {
    separate_key::drawOutline(renderer, r, false);
    if (on) renderer.fillRect(r.x + 8, r.y + 3, r.width - 16, 4, true);
    if (sideways()) {  // one kind of key down the whole rail
      renderer.drawText(UI_12_FONT_ID, r.x + separate_key::kPad,
                        r.y + (r.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, label, true, EpdFontFamily::BOLD);
      return;
    }
    renderer.drawText(SMALL_FONT_ID, r.x + (r.width - renderer.getTextWidth(SMALL_FONT_ID, label)) / 2,
                      r.y + (r.height - renderer.getLineHeight(SMALL_FONT_ID)) / 2, label, true);
  };
  if (!inFolder()) headerKey(refreshKey(), lower(tr(STR_REFRESH_ARTICLES)).c_str(), false);
  headerKey(searchKey(), query.empty() ? lower(tr(STR_SEARCH)).c_str() : "clear", !query.empty());
  headerKey(deviceKey(), "on device", onDeviceOnly);

  const std::string tabLabels[] = {lower(tr(STR_LIBRARY_TAB_RECENT)), lower(tr(STR_LIBRARY_TAB_TITLE)),
                                   lower(tr(STR_LIBRARY_TAB_AUTHOR))};
  for (int i = 0; i < 3; ++i) {
    const Rect r = tab(i);
    separate_key::drawOutline(renderer, r, false);
    if (sideways()) {
      renderer.drawText(UI_12_FONT_ID, r.x + separate_key::kPad,
                        r.y + (r.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, tabLabels[i].c_str(), true,
                        EpdFontFamily::BOLD);
    } else {
      separate_key::drawLabel(renderer, r, tabLabels[i].c_str());
    }
    // The chosen sort carries the square mark and a heavier edge.
    if (static_cast<int>(sort) == i) {
      renderer.fillRect(r.x + 8, r.y + 4, r.width - 16, 4, true);
      separate_key::drawMark(renderer, r, KeyMark::Square);
    }
  }

  for (int slot = 0; slot < perPage(); ++slot) {
    const int position = page * perPage() + slot;
    if (position >= itemCount()) break;
    const Rect r = cell(slot);
    if (showingFolders()) {
      drawFolder(folders[position], r);
      continue;
    }
    loadProgress(books[order[position]]);
    drawCover(books[order[position]], r);
  }
  if (itemCount() == 0) {
    const char* message = books.empty() ? "No books yet. Tap refresh." : "No matching books.";
    renderer.drawText(
        UI_10_FONT_ID,
        ((sideways() ? scrollTrack().x : renderer.getScreenWidth()) - renderer.getTextWidth(UI_10_FONT_ID, message)) /
            2,
        renderer.getScreenHeight() / 2, message, true);
  }

  chunked_scrollbar::draw(renderer, scrollTrack(), page, pageCount());
  if (!sideways()) {
    for (const int i : {0, 2}) {
      const Rect r = key(i);
      separate_key::drawOutline(renderer, r, false);
      separate_key::drawLabel(renderer, r, i == 0 ? "previous" : "next");
    }
    // Status sits between them, as text: it is not a key.
    const Rect middle = key(1);
    renderer.drawText(SMALL_FONT_ID,
                      middle.x + (middle.width - renderer.getTextWidth(SMALL_FONT_ID, status.c_str())) / 2,
                      middle.y + (middle.height - renderer.getLineHeight(SMALL_FONT_ID)) / 2, status.c_str(), true);
  } else if (!status.empty()) {
    renderer.drawText(SMALL_FONT_ID, backArea().x, renderer.getScreenHeight() - 28, status.c_str(), true);
  }
  if (menuBook >= 0) drawMenu();
  const unsigned long drawn = millis();
  renderer.displayBuffer();
  LOG_INF("BOOKS", "page: draw %lu ms, refresh %lu ms", drawn - drawStart, millis() - drawn);
}
