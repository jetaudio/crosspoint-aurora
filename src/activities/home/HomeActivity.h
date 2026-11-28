#pragma once
#include <string>
#include <vector>

#include "./FileBrowserActivity.h"
#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

struct HomeHitLayout;

// The Aurora home screen, per SETTINGS.homeLibraryStyle: a "Now Reading" card over a list
// of recent books, or a cover-flow carousel of them. Either way above the bottom tab bar.
class HomeActivity final : public Activity {
 private:
  ButtonNavigator buttonNavigator;
  // Up/Down browse the content list; Left/Right switch bottom-bar tabs (HomeTabBar).
  // List home: 0 = featured "Now Reading" card, 1.. = library book. Carousel: the centred book.
  int homeListIndex = 0;
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool firstRenderDone = false;
  std::vector<RecentBook> recentBooks;

  // Books on the carousel's strip, as on the cover-flow homes it is modelled on.
  static constexpr size_t CAROUSEL_BOOKS = 7;
  void loadRecentBooks(int maxBooks);
  void fillFromLibrary(size_t maxBooks);
  void loadRecentCovers(int coverHeight);
  // Touch handling for the library zone; true when the tap or swipe was consumed.
  bool handleListTouch(const HomeHitLayout& hit, int listCount);
  bool handleCarouselTouch(const HomeHitLayout& hit, int listCount);

 public:
  // The menu item and refresh arguments belonged to the menu-driven home screens; the
  // tab bar replaced that menu, so they are accepted for the callers' sake and unused.
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem /*initialMenuItem*/ = HomeMenuItem::NONE, bool /*cleanInitialRefresh*/ = false)
      : Activity("Home", renderer, mappedInput) {}
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }
};
