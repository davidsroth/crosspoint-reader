#include "BookCard.h"

#include <Bitmap.h>
#include <HalStorage.h>

#include <algorithm>

#include "components/SeparateKey.h"
#include "components/TitleCard.h"
#include "fontIds.h"
#include "util/ArticleThumb.h"

namespace book_card {
namespace {
// Kept free at the foot of every title card, for a progress bar or a download tab, so authors line up
// across a shelf whichever a book has.
constexpr int kFoot = 30;
}  // namespace

bool article(GfxRenderer& renderer, const Rect& r, const std::string& path, const std::string& title,
             const std::string& author) {
  if (!articleThumb::isArticle(path)) return false;
  const int height = pictureHeight(r.height);
  const std::string picture = articleThumb::path(path, r.width, height);
  HalFile file;
  if (!Storage.exists(picture.c_str()) || !Storage.openFileForRead("ART", picture, file)) return false;
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok ||
      !BaseTheme::drawCoverThumbFill(renderer, bitmap, Rect{r.x, r.y, r.width, height}))
    return false;
  renderer.fillRect(r.x, r.y + height, r.width, separate_key::kBorder, true);
  // The title gets all the room there is, over the source whole: a publication's name has no surname to fall
  // back on. The foot stays clear for the progress bar.
  const int font = r.width > 200 ? UI_12_FONT_ID : UI_10_FONT_ID;
  const int x = r.x + 8, width = r.width - 14;
  const int smallHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const auto source = renderer.wrappedText(SMALL_FONT_ID, author.c_str(), width, 2);
  int sourceY = r.y + r.height - 14 - std::max(1, static_cast<int>(source.size())) * smallHeight;
  int y = r.y + height + 6;
  const int lines = std::max(1, (sourceY - y) / renderer.getLineHeight(font));
  for (const auto& line : renderer.wrappedText(font, title.c_str(), width, lines, EpdFontFamily::BOLD)) {
    renderer.drawText(font, x, y, line.c_str(), true, EpdFontFamily::BOLD);
    y += renderer.getLineHeight(font);
  }
  for (const auto& line : source) {
    renderer.drawText(SMALL_FONT_ID, x, sourceY, line.c_str(), true);
    sourceY += smallHeight;
  }
  return true;
}

void finish(const GfxRenderer& renderer, const Rect& r, const bool hasCover, const std::string& title,
            const std::string& author, const int progress) {
  if (!hasCover) {
    title_card::draw(renderer, Rect{r.x + 6, r.y + 8, r.width - 10, r.height - 14 - kFoot}, title, author);
  }
  renderer.drawRect(r.x, r.y, r.width, r.height, separate_key::kBorder, true);
  if (progress < 0) return;
  const int y = r.y + r.height - 10;
  renderer.fillRect(r.x + 2, y - 2, r.width - 4, 10, false);
  renderer.drawRect(r.x + 2, y - 2, r.width - 4, 10, true);
  renderer.fillRect(r.x + 2, y - 2, (r.width - 4) * std::min(progress, 100) / 100, 10, true);
}
}  // namespace book_card
