#pragma once

#include <BoardConfig.h>
#include <CrossPointSettings.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalTiltSensor.h>
#include <Logging.h>
#include <Memory.h>
#include <components/bars/tap-zones.h>

#include <cctype>
#include <cstring>
#include <string_view>

#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "activities/ActivityManager.h"

namespace ReaderUtils {

constexpr unsigned long GO_HOME_MS = 1000;
constexpr unsigned long GO_BACK_OR_HOME_MS = GO_HOME_MS;
constexpr unsigned long SKIP_HOLD_MS = 700;
constexpr unsigned long BOOKMARK_HOLD_MS = 400;
constexpr unsigned long BOOKMARK_MESSAGE_DURATION_MS = 2500;

inline bool isRtlBookLanguage(std::string_view tag) {
  if (tag.size() < 2 || (tag.size() > 2 && tag[2] != '-' && tag[2] != '_')) return false;
  const auto first = std::tolower(static_cast<unsigned char>(tag[0]));
  const auto second = std::tolower(static_cast<unsigned char>(tag[1]));
  return (first == 'h' && second == 'e') || (first == 'i' && second == 'w') || (first == 'a' && second == 'r') ||
         (first == 'f' && second == 'a');
}

inline void applyOrientation(GfxRenderer& renderer, const uint8_t orientation) {
  switch (orientation) {
    case CrossPointSettings::ORIENTATION::PORTRAIT:
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
      break;
    case CrossPointSettings::ORIENTATION::INVERTED:
      renderer.setOrientation(GfxRenderer::Orientation::PortraitInverted);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CCW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
      break;
    default:
      break;
  }
}

struct FrontPageTurnButtons {
  MappedInputManager::Button previous;
  MappedInputManager::Button next;
};

inline FrontPageTurnButtons getFrontPageTurnButtons(const MappedInputManager& input) {
  const bool swapped = input.isNavDirectionSwapped();
  return {swapped ? MappedInputManager::Button::Right : MappedInputManager::Button::Left,
          swapped ? MappedInputManager::Button::Left : MappedInputManager::Button::Right};
}

struct PageTurnResult {
  bool prev;
  bool next;
  bool fromTilt;
};

inline PageTurnResult detectPageTurn(const MappedInputManager& input) {
  const bool usePress = SETTINGS.longPressButtonBehavior == SETTINGS.OFF;
  const bool tiltNext = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedForward();
  const bool tiltPrev = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedBack();
  const auto frontButtons = getFrontPageTurnButtons(input);
  const auto pageButtonTriggered = [&](const MappedInputManager::Button button) {
    if (usePress) return input.wasPressed(button);
    return input.wasLongPressed(button, SKIP_HOLD_MS) || input.wasReleased(button);
  };
  const bool prev = tiltPrev || (pageButtonTriggered(MappedInputManager::Button::PageBack) ||
                                 pageButtonTriggered(frontButtons.previous));
  const bool powerTurn =
      SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN && input.wasPowerSingleClick();
  const bool powerTurnBack =
      SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN_BACK && input.wasPowerSingleClick();
  const bool next = input.homeButtonAction() == HomeButtonAction::NextPage || tiltNext ||
                    pageButtonTriggered(MappedInputManager::Button::PageForward) || powerTurn ||
                    pageButtonTriggered(frontButtons.next);
  // Configurable-button actions (main.cpp's dispatcher) reach the reader as
  // frame-scoped page requests, so any button can be bound to a page turn
  // without pretending to be a specific physical key.
  return {prev || powerTurnBack || MappedInputManager::pagePrevRequested(),
          next || MappedInputManager::pageNextRequested(), tiltPrev || tiltNext};
}

// Action of the tapped grid cell, or None when nothing was tapped. Touch off
// disables every tap, so the menu then needs Confirm or a power-button
// shortcut; the control center can turn touch back on. RTL books mirror the
// grid.
inline tap_zones::Action tappedZoneAction([[maybe_unused]] const GfxRenderer& renderer,
                                          [[maybe_unused]] const MappedInputManager& input,
                                          [[maybe_unused]] const bool rtlBook) {
#if FREEINK_CAP_TOUCH
  if (!SETTINGS.touchReaderControls || !input.hasTouch()) return tap_zones::Action::None;
  int x = 0;
  int y = 0;
  if (!input.wasScreenTapped(x, y)) return tap_zones::Action::None;
  const int cell = tap_zones::hit(x, y, renderer.getScreenWidth(), renderer.getScreenHeight(), rtlBook);
  return static_cast<tap_zones::Action>(SETTINGS.tapZones[cell]);
#else
  return tap_zones::Action::None;
#endif
}

struct TouchPageTurn {
  bool prev;
  bool next;
  unsigned long heldMs;
};

inline TouchPageTurn detectTouchPageTurn(const GfxRenderer& renderer, const MappedInputManager& input,
                                         const bool rtlBook = false) {
  TouchPageTurn result{false, false, 0};
  if (!SETTINGS.touchReaderControls || !input.hasTouch()) {
    return result;
  }

  // A slow swipe never becomes a long-press chapter skip.
  const auto dir = input.wasSwipe();
  if (dir != MappedInputManager::SwipeDir::None) {
    result.next = dir == (rtlBook ? MappedInputManager::SwipeDir::Right : MappedInputManager::SwipeDir::Left) &&
                  SETTINGS.nextPageSwipe;
    result.prev = dir == (rtlBook ? MappedInputManager::SwipeDir::Left : MappedInputManager::SwipeDir::Right) &&
                  SETTINGS.prevPageSwipe;
    return result;
  }

  const auto action = tappedZoneAction(renderer, input, rtlBook);
  result.next = action == tap_zones::Action::Next;
  result.prev = action == tap_zones::Action::Prev;
  if (result.next || result.prev) result.heldMs = gpio.lastTouchHeldMs();
  return result;
}

// Tap on a tap-zone cell set to Reader Menu (the center cell by default), the
// tap path into the reader menu on every touch board.
inline bool isTouchMenuTap(const GfxRenderer& renderer, const MappedInputManager& input, const bool rtlBook = false) {
  return tappedZoneAction(renderer, input, rtlBook) == tap_zones::Action::Menu;
}

// Reader menu opens on the menu edge-swipe or a Reader Menu cell tap. Home-key
// actions are configured separately from screen gestures.
// ActivityManager takes the top-edge swipe for the control center first.
// Swipe Up still opens the menu with touch off; the tap does not.
inline bool isTouchMenuGesture(const GfxRenderer& renderer, const MappedInputManager& input,
                               const bool rtlBook = false) {
  if (!input.hasTouch()) return false;
  if (input.wasMenuGesture()) return true;
  // Bottom-edge up-swipe variant: only selectable on home-key boards, where
  // Home is the capacitive key and the bottom edge is otherwise unused.
  if (SETTINGS.menuSwipeUp && input.wasReaderMenuSwipeUp()) return true;
  return isTouchMenuTap(renderer, input, rtlBook);
}

// One helper, blocking or deferred: the async form starts the refresh and
// returns so the caller can overlap CPU work with the panel's refresh time.
// Async callers must not touch the framebuffer until
// renderer.waitRefreshComplete() and must rebuild the differential baseline
// before the next page turn (the tiled grayscale cleanup does).
inline void displayWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh, bool async = false) {
  const auto mode = (pagesUntilFullRefresh <= 1) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
  if (async) {
    renderer.displayBufferAsync(mode);
  } else {
    renderer.displayBuffer(mode);
  }
  if (pagesUntilFullRefresh <= 1) {
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    pagesUntilFullRefresh--;
  }
}

// Display the B/W base of a page whose grayscale pass follows. Panels that
// combine the base (Paper Mono) defer the activation so base + gray planes go
// out as one waveform — displaying the base separately makes the gray pass
// re-drive the whole text body (a visible flash). Other panels display
// normally. Same refresh-cadence bookkeeping as displayWithRefreshCycle.
inline void displayBaseWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  if (renderer.grayscaleCapabilities().base != HalDisplay::GrayscaleBase::Combined) {
    displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
    return;
  }
  const auto mode = (pagesUntilFullRefresh <= 1) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
  renderer.displayGrayscaleBase(mode);
  if (pagesUntilFullRefresh <= 1) {
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    pagesUntilFullRefresh--;
  }
}

// Book page presentation: lets the panel use its reading waveform.
struct ReaderRefreshScope {
  ReaderRefreshScope() { display.setReaderRefresh(true); }
  ~ReaderRefreshScope() { display.setReaderRefresh(false); }
  ReaderRefreshScope(const ReaderRefreshScope&) = delete;
  ReaderRefreshScope& operator=(const ReaderRefreshScope&) = delete;
};

// Single-push anti-aliasing: render the page ONCE with gray capture armed, so
// the same walk yields the B/W frame and both AA planes, then send everything
// to the panel as one waveform. Only valid on a panel whose waveform lands a
// grey from any source state (supportsGrayFrame), and skipped in night mode
// because inversion would invert the planes' meaning.
//
// Returns false without rendering anything when the path does not apply (panel,
// inversion, or plane-buffer OOM); the caller then runs its staged flow.
// Handles the refresh-cadence bookkeeping itself, exactly like
// displayWithRefreshCycle: a page due for its periodic clean goes out under
// HALF (the GC16-style bank, which lands greys exactly and scrubs residue),
// every other page under FAST (the differential bank).
template <typename RenderFn>
bool renderPageGrayFrame(GfxRenderer& renderer, int& pagesUntilFullRefresh, RenderFn&& renderFn) {
  if (!renderer.supportsGrayFrame() || SETTINGS.screenInverted) return false;
  const int gh = renderer.getDisplayHeight();
  const size_t planeBytes = static_cast<size_t>(renderer.getDisplayWidthBytes()) * gh;
  auto lsb = makeUniqueNoThrow<uint8_t[]>(planeBytes);
  auto msb = lsb ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;
  if (!msb) return false;
  memset(lsb.get(), 0, planeBytes);
  memset(msb.get(), 0, planeBytes);

  renderer.beginGrayCapture(lsb.get(), msb.get());
  renderFn();
  renderer.endGrayCapture();

  renderer.writeGrayscalePlaneStrip(true, lsb.get(), 0, gh);
  renderer.writeGrayscalePlaneStrip(false, msb.get(), 0, gh);
  const auto mode = (pagesUntilFullRefresh <= 1) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
  renderer.displayGrayscaleFrame(mode);
  if (pagesUntilFullRefresh <= 1) {
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    pagesUntilFullRefresh--;
  }
  return true;
}

struct BackNavCallback {
  void* ctx;
  void (*fn)(void*);
};

// Returns true if the back button was consumed (caller should return).
// Long press (>= GO_BACK_OR_HOME_MS):
// - default: go to file browser
// - with backShortToFileBrowser: go home
// Short press (< GO_BACK_OR_HOME_MS):
// - default: go home
// - with backShortToFileBrowser: go to file browser.
inline bool handleBackNavigation(const MappedInputManager& mappedInput, ActivityManager& activityManager,
                                 const char* filePath, BackNavCallback goHome) {
  if (mappedInput.homeButtonAction() == HomeButtonAction::FileBrowser) {
    activityManager.goToFileBrowser(filePath);
    return true;
  }

  // The reading surface deliberately has no left-edge swipe-to-exit path: in
  // swipe page-turn mode a right swipe must page back instead. Home remains
  // available through the board's dedicated Home gesture/key. Back swipes stay
  // available in menus and other activities; only this reader-surface handler
  // ignores them. Physical Back buttons are unaffected: isPressed() is
  // button-only, and this guard skips just the gesture's own release frame.
  if (mappedInput.wasBackGesture()) {
    return false;
  }

  const bool isBackSharedWithPower = (BoardConfig::ACTIVE.input.back == BoardConfig::ACTIVE.input.power &&
                                      BoardConfig::ACTIVE.input.back != BoardConfig::PIN_UNASSIGNED);
  const bool backTriggered =
      (!isBackSharedWithPower && mappedInput.wasLongPressed(MappedInputManager::Button::Back, GO_BACK_OR_HOME_MS)) ||
      (mappedInput.wasReleased(MappedInputManager::Button::Back) &&
       (!isBackSharedWithPower || mappedInput.getHeldTime() < GO_BACK_OR_HOME_MS));
  if (!backTriggered) return false;

  // A synthetic Back (home-key tap bound to Back, or a key bound to it through
  // the dispatcher) has no press duration of its own — getHeldTime() would hand
  // back whatever physical button was held last, which read as a long press and
  // sent a home-key tap to the file browser instead of the library.
  const bool longPress = !mappedInput.wasSyntheticBack() && mappedInput.getHeldTime() >= GO_BACK_OR_HOME_MS;
  if (longPress != SETTINGS.backShortToFileBrowser) {
    activityManager.goToFileBrowser(filePath);
  } else {
    goHome.fn(goHome.ctx);
  }
  return true;
}

}  // namespace ReaderUtils
