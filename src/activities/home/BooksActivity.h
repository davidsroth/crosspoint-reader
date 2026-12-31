#pragma once

#include <BoardConfig.h>

#include <optional>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"

// Home "Library" when a Librarian server is set up: the server library and the card's own books as a grid of
// covers. A cover opens the book, downloading it first if needed; a long press offers to manage it.
class BooksActivity final : public Activity {
 public:
  BooksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput) : Activity("Books", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  bool followsRotation() const override { return BoardConfig::isPicco(); }
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return pending != Pending::None; }

 private:
  struct Book {
    std::string id, title, author, path;  // id is empty for a book only on the card, path until it is on it
    uint32_t art = 0;
    bool cover = false;     // the server has a thumbnail
    bool aside = false;     // set aside on the server: hidden, along with any copy on the card
    int progress = -1;      // PROGRESS_UNREAD until the book has been on screen
    bool ownFile = false;   // path is where this server book downloads to, not a title and author match
    bool finished = false;  // marked by hand, or read to the end
  };
  enum class Sort : uint8_t { Recent, Title, Author };
  enum class Pending : uint8_t { None, Refresh, Download, Covers, Delete };
  enum class Action : uint8_t { Finish, Remove, Art, Delete };
  static constexpr size_t MAX_BOOKS = 600;
  static constexpr int PROGRESS_UNREAD = -2;

  struct Folder {
    std::string key, name;
    int count = 0;
  };

  void loadShelf();
  bool showingFolders() const { return sort == Sort::Author && openAuthor.empty() && query.empty(); }
  // Upright: three by three with keys above and below. Sideways: four by two with the keys in a rail on the right.
  bool sideways() const { return renderer.getScreenWidth() > renderer.getScreenHeight(); }
  int columns() const { return sideways() ? 4 : 3; }
  int perPage() const { return columns() * (sideways() ? 2 : 3); }
  Rect scrollTrack() const;
  int gridTop() const;
  int gridBottom() const;
  Rect railKey(int i) const;
  Rect backArea() const;
  int itemCount() const { return static_cast<int>(showingFolders() ? folders.size() : order.size()); }
  void buildFolders();
  void drawFolder(const Folder& folder, const Rect& r) const;
  void closeFolder();
  void findOnCard();
  void markDownloads();
  void loadProgress(Book& book);
  void applySort();
  void showPage(int page);
  void start(Pending what);
  void runPending();
  void refresh();
  void download(int index);
  void fetchCovers();
  bool coversMissing() const;
  void activate(int index);
  void popup(const char* message);
  void drawCover(const Book& book, const Rect& r) const;
  Rect cell(int slot) const;
  Rect tab(int i) const;
  Rect key(int i) const;  // the bottom row: previous, page count, next
  Rect deviceKey() const;
  Rect searchKey() const;
  Rect refreshKey() const;
  bool inFolder() const { return sort == Sort::Author && !openAuthor.empty(); }
  void launchSearch();
  void refilter();
  int menuActions(Action* out) const;  // the sheet's keys for menuBook, at most four
  Rect menuKey(int i, int count) const;
  void runAction(Action action);
  void drawMenu() const;
  void removeFromCard(Book& book);
  void deleteFromLibrary(int index);
  void reload();
  void toggleFinished(Book& book);
  int pageCount() const;

  std::vector<Book> books;
  std::vector<uint16_t> order;  // books in the chosen sort
  std::vector<Folder> folders;  // the author view's first level
  std::string openAuthor, openAuthorName;
  int folderPage = 0;  // where to return to
  Sort sort = Sort::Recent;
  bool onDeviceOnly = false;
  std::string query;
  int menuBook = -1;                 // the book whose actions are showing
  std::optional<Action> confirming;  // the destructive key that has been tapped once
  int page = 0;
  Pending pending = Pending::None;
  int pendingBook = -1;
  std::string status;
  bool wifiWasOffOnEntry = false;
  GfxRenderer::Orientation previousOrientation = GfxRenderer::Orientation::Portrait;
  uint8_t shownOrientation = 0;  // the setting the screen is laid out for
  void turn();
};
