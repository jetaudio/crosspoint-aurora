#include "HomeActivity.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Logging.h>
#include <Memory.h>
#include <Xtc.h>

#include <algorithm>
#include <vector>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "activities/util/HomeTabBar.h"
#include "components/PiccoTapPager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookProgress.h"

namespace {
// "/books" and "/.books" are the same shelf under two names. When the folder
// is renamed on a computer every remembered path goes stale at once; follow the
// book to its other name instead of forgetting it, and take its cache (reading
// position, cover) along.
std::string booksRootAlias(const std::string& path) {
  constexpr char VISIBLE[] = "/books/";
  constexpr char HIDDEN[] = "/.books/";
  if (path.rfind(VISIBLE, 0) == 0) return std::string(HIDDEN) + path.substr(sizeof(VISIBLE) - 1);
  if (path.rfind(HIDDEN, 0) == 0) return std::string(VISIBLE) + path.substr(sizeof(HIDDEN) - 1);
  return {};
}

std::string bookCachePath(const std::string& path) {
  if (FsHelpers::hasReflowableBookExtension(path)) {
    if (auto epub = makeUniqueNoThrow<Epub>(path, "/.crosspoint")) return epub->getCachePath();
  } else if (FsHelpers::hasXtcExtension(path)) {
    if (auto xtc = makeUniqueNoThrow<Xtc>(path, "/.crosspoint")) return xtc->getCachePath();
  }
  return {};
}

void followRenamedBooksRoot() {
  // Copy the paths first: updatePath() rewrites the store while we walk it.
  std::vector<std::string> stale;
  for (const RecentBook& book : RECENT_BOOKS.getBooks()) {
    if (RecentBooksStore::isMissing(book)) stale.push_back(book.path);
  }
  for (const std::string& oldPath : stale) {
    const std::string newPath = booksRootAlias(oldPath);
    if (newPath.empty() || !Storage.exists(newPath.c_str())) continue;
    const std::string oldCache = bookCachePath(oldPath);
    const std::string newCache = bookCachePath(newPath);
    bool cacheMoved = false;
    if (!oldCache.empty() && !newCache.empty() && Storage.exists(oldCache.c_str()) &&
        !Storage.exists(newCache.c_str())) {
      cacheMoved = Storage.rename(oldCache.c_str(), newCache.c_str());
    }
    RECENT_BOOKS.updatePath(oldPath, newPath, oldCache, cacheMoved ? newCache : oldCache);
    LOG_INF("HOME", "Followed %s to %s", oldPath.c_str(), newPath.c_str());
  }
}
}  // namespace

void HomeActivity::loadRecentBooks(int maxBooks) {
  followRenamedBooksRoot();
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    // Keep the current file on its card; other recents follow Library eligibility.
    if (!recentBooks.empty() && !library::isLibraryBookFile(book.path)) continue;

    recentBooks.push_back(book);
  }
}

// The home list is a shelf, not a history: every book on the card belongs on it,
// opened or not. Top the opened books up with the library's most recent ones.
void HomeActivity::fillFromLibrary(const size_t maxBooks) {
  if (recentBooks.size() >= maxBooks) return;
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
  // A stale index (books copied over USB, a folder renamed) is rebuilt here too,
  // so new books reach the shelf without a visit to the Library screen.
  if (library::isLibraryIndexDirty() || !index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("HOME", "Cannot fill the carousel from the library index");
      return;
    }
  }
  for (uint16_t row = 0; row < index.bookCount() && recentBooks.size() < maxBooks; ++row) {
    RecentBook book;
    if (!index.readRecord(index.ordinalForRow(library::SortOrder::RecentDesc, row), record) ||
        !index.readPath(record, book.path))
      continue;
    if (std::any_of(recentBooks.begin(), recentBooks.end(),
                    [&](const RecentBook& existing) { return existing.path == book.path; }) ||
        RecentBooksStore::isMissing(book))
      continue;
    if (!index.readTitle(record, book.title) && !index.readName(record, book.title)) continue;
    index.readAuthor(record, book.author);
    if (index.ioFailed()) break;
    // Constructors only derive cache paths (no parsing, no image work). The objects are
    // too large for the task stack, and only one lives at a time.
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      if (auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint")) book.coverBmpPath = epub->getThumbBmpPath();
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      if (auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint")) book.coverBmpPath = xtc->getThumbBmpPath();
    }
    recentBooks.push_back(std::move(book));
  }
}

void HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool showingLoading = false;
  Rect popupRect;

  // On the list home the first book is the large featured cover and the rest are small
  // card covers; on the carousel every book can be the centred one, so all share its size.
  // Generate each thumbnail at the exact size it is displayed so the theme can blit it
  // ~1:1: downscaling a large 1-bit thumbnail renders it solid black.
  const bool carousel = SETTINGS.homeLibraryStyle == CrossPointSettings::HOME_LIBRARY_CAROUSEL;
  const int themeLibraryHeight = GUI.homeLibraryThumbHeight(renderer);
  const int libraryCoverHeight =
      themeLibraryHeight > 0 ? themeLibraryHeight : UITheme::getInstance().getMetrics().homeCardCoverHeight;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    const int thumbHeight = (libraryCoverHeight > 0 && (progress > 0 || carousel)) ? libraryCoverHeight : coverHeight;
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
          bool success =
              cacheLoaded ? epub.generateThumbBmp(thumbHeight) : epub.generateThumbBmpFromSource(thumbHeight);
          if (!success) {
            RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
            book.coverBmpPath = "";
          }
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
            bool success = xtc.generateThumbBmp(thumbHeight);
            if (!success) {
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
}

void HomeActivity::onEnter() {
  Activity::onEnter();

  // Once per boot: books copied onto the card while it was out of the reader
  // (or the reader was off) should be on the shelf without anyone opening them.
  static bool bookFoldersChecked = false;
  if (!bookFoldersChecked) {
    bookFoldersChecked = true;
    library::detectBookFolderChanges();
  }

  if (SETTINGS.homeLibraryStyle == CrossPointSettings::HOME_LIBRARY_CAROUSEL) {
    loadRecentBooks(CAROUSEL_BOOKS);
    fillFromLibrary(CAROUSEL_BOOKS);
  } else {
    const int shelf = UITheme::getInstance().getMetrics().homeRecentBooksCount;
    loadRecentBooks(shelf);
    fillFromLibrary(static_cast<size_t>(std::max(0, shelf)));
  }

  // The Library tab is always the active content; Up/Down browse the books and the
  // bottom bar always highlights Library.
  homeListIndex = 0;

  // Trigger first update
  requestUpdate();
}

// Card list: tap a card to open its book, swipe up/down (or the Picco pager) to page.
bool HomeActivity::handleListTouch(const HomeHitLayout& hit, const int listCount) {
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty) && ty < hit.barTop) {
    if (BoardConfig::isPicco() && listCount - 1 > hit.pageItems && hit.pageItems > 0) {
      const int padding = UITheme::getInstance().getMetrics().contentSidePadding;
      const Rect bar{padding, hit.barTop - PiccoTapPager::HEIGHT, renderer.getScreenWidth() - 2 * padding,
                     PiccoTapPager::HEIGHT};
      if (const int step = PiccoTapPager::direction(bar, tx, ty)) {
        homeListIndex = std::clamp(std::max(1, homeListIndex) + step * hit.pageItems, 1, listCount - 1);
        requestUpdate();
        return true;
      }
    }
    if (!BoardConfig::isPicco() && listCount > 1 && hit.pageItems > 0 && ty >= hit.listTop &&
        tx >= renderer.getScreenWidth() - 40) {
      const int step = ty >= (hit.listTop + hit.barTop) / 2 ? hit.pageItems : -hit.pageItems;
      homeListIndex = std::clamp(homeListIndex + step, 0, listCount - 1);
      requestUpdate();
      return true;
    }
    if (listCount > 0 && ty >= hit.featuredTop && ty < hit.featuredBottom) {
      onSelectBook(recentBooks[0].path);
      return true;
    }
    // Library cards list books [1..): tapped slot -> the page currently on
    // screen, which is derived from the selection the same way the theme
    // pages the list it draws.
    const int libCount = listCount - 1;
    if (libCount > 0 && hit.pageItems > 0 && ty >= hit.listTop) {
      const int slot = (ty - hit.listTop) / hit.cardStride;
      const bool onCard = (ty - hit.listTop) % hit.cardStride < hit.cardHeight;
      const int librarySelected = homeListIndex >= 1 ? homeListIndex - 1 : 0;
      const int pageStart = librarySelected / hit.pageItems * hit.pageItems;
      const int i = pageStart + slot;
      if (onCard && slot >= 0 && slot < hit.pageItems && i < libCount) {
        homeListIndex = 1 + i;
        onSelectBook(recentBooks[homeListIndex].path);
        return true;
      }
    }
  }
  const auto swipe = mappedInput.wasSwipe();
  if (listCount > 0 && hit.pageItems > 0 &&
      (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down)) {
    const int step = swipe == MappedInputManager::SwipeDir::Up ? hit.pageItems : -hit.pageItems;
    const int next = std::clamp(homeListIndex + step, 0, listCount - 1);
    if (next != homeListIndex) {
      homeListIndex = next;
      requestUpdate();
    }
    return true;
  }
  return false;
}

// Carousel: the centred cover opens its book; a tap on either side of it, or a sideways
// swipe, turns the strip one book that way. The strip wraps around.
bool HomeActivity::handleCarouselTouch(const HomeHitLayout& hit, const int listCount) {
  if (listCount <= 0) return false;
  const int current = std::clamp(homeListIndex, 0, listCount - 1);
  int step = 0;

  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty) && ty >= hit.listTop && ty < hit.stripBottom) {
    if (tx >= hit.coverLeft && tx < hit.coverLeft + hit.coverWidth) {
      onSelectBook(recentBooks[current].path);
      return true;
    }
    step = tx < hit.coverLeft ? -1 : 1;
  }
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Left) step = 1;
  if (swipe == MappedInputManager::SwipeDir::Right) step = -1;
  if (step == 0) return false;

  homeListIndex = (current + step + listCount) % listCount;
  requestUpdate();
  return true;
}

void HomeActivity::loop() {
  // Two navigation zones. Up/Down (side buttons) browse the content (featured card +
  // library books); Left/Right (front buttons) move within the bottom bar. Confirm opens
  // the selected book. Home is top-level, so Back is inactive here.
  const int listCount = static_cast<int>(recentBooks.size());

  if (HomeTabBar::handleLeftRight(mappedInput, HomeTabBar::Library)) return;
  if (HomeTabBar::handleTap(mappedInput, renderer, HomeTabBar::Library)) return;

  // Geometry mirrors AuroraTheme's draw.
  const auto hit = GUI.homeHitLayout(renderer);
  if (hit.valid && (hit.carousel ? handleCarouselTouch(hit, listCount) : handleListTouch(hit, listCount))) return;

  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [this, listCount] {
    if (listCount > 0) homeListIndex = ButtonNavigator::previousIndex(homeListIndex, listCount);
    requestUpdate();
  });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down}, [this, listCount] {
    if (listCount > 0) homeListIndex = ButtonNavigator::nextIndex(homeListIndex, listCount);
    requestUpdate();
  });

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (homeListIndex >= 0 && homeListIndex < listCount) {
      onSelectBook(recentBooks[homeListIndex].path);
    }
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();

  // Persistent bottom-bar tabs; Library is the active tab on Home.
  const std::vector<std::string> barLabels = HomeTabBar::labels();
  const std::vector<UIIcon> barIcons = HomeTabBar::icons();

  // Reserve space for the front button hint row only when the user shows it.
  const int hintRowHeight = SETTINGS.showFrontButtonHints() ? metrics.buttonHintsHeight : 0;

  GUI.drawHomeScreen(renderer, Rect{0, 0, pageWidth, pageHeight - hintRowHeight}, recentBooks, barLabels, barIcons,
                     homeListIndex, HomeTabBar::Library);

  // Front hints: Back hidden on home (top-level); Select opens, Left/Right switch tabs.
  const auto labels = mappedInput.mapLabels("", tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  // Side hints (2): Up/Down browse the list. Self-guarded (Front + Edge mode only).
  GUI.drawSideButtonHints(renderer, tr(STR_DIR_UP), tr(STR_DIR_DOWN));

  renderer.displayBuffer();

  if (!firstRenderDone) {
    firstRenderDone = true;
    requestUpdate();
  } else if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    loadRecentCovers(metrics.homeCoverHeight);
  }
}
