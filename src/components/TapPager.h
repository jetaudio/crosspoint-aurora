#pragma once

#include <BoardConfig.h>
#include <GfxRenderer.h>

#include <array>

#include "components/UiAppHost.h"
#include "components/themes/BaseTheme.h"
#include "fontIds.h"

// Visible previous/next buttons under a list that does not fit: a tap
// equivalent for the swipe on every touch board.
namespace TapPager {
inline bool enabled() {
#if FREEINK_CAP_TOUCH
  return BoardConfig::hasTouch();
#else
  return false;
#endif
}

inline constexpr int16_t HEIGHT = 44;
inline constexpr freeink::ui::ActionId ACTION = 0x7ff0;

inline freeink::ui::BitmapRef arrow(const bool next) {
  // Mask1 uses zero bits for ink. The down arrow flips the up arrow's rows.
  constexpr auto arrowBits = [](const bool down) {
    constexpr uint16_t rows[] = {0x0000, 0x0000, 0x0180, 0x03C0, 0x07E0, 0x0DB0, 0x1998, 0x318C,
                                 0x0180, 0x0180, 0x0180, 0x0180, 0x0180, 0x0180, 0x0000, 0x0000};
    std::array<uint8_t, 32> bitmap{};
    for (size_t y = 0; y < 16; ++y) {
      const uint16_t row = static_cast<uint16_t>(~rows[down ? 15 - y : y]);
      bitmap[y * 2] = static_cast<uint8_t>(row >> 8);
      bitmap[y * 2 + 1] = static_cast<uint8_t>(row);
    }
    return bitmap;
  };
  static constexpr auto up = arrowBits(false);
  static constexpr auto down = arrowBits(true);
  return {(next ? down : up).data(), 16, 16, freeink::ui::BitmapFormat::Mask1};
}

inline int direction(const Rect& bar, const int x, const int y, const bool movable = false) {
  if (x < bar.x || x >= bar.x + bar.width || y < bar.y || y >= bar.y + bar.height) return 0;
  if (movable && x >= bar.x + bar.width / 3 && x < bar.x + bar.width * 2 / 3) return 2;
  return x < bar.x + bar.width / 2 ? -1 : 1;
}

// Used by the legacy font and Home layouts which draw directly to GfxRenderer.
inline void draw(const GfxRenderer& renderer, const Rect& bar, const char* moveLabel = nullptr) {
  const int firstDivider = bar.width / (moveLabel ? 3 : 2);
  const int lastDivider = moveLabel ? bar.width * 2 / 3 : firstDivider;
  renderer.fillRect(bar.x, bar.y, bar.width, bar.height, false);
  renderer.drawRect(bar.x, bar.y, bar.width, bar.height, true);
  renderer.drawLine(bar.x + firstDivider, bar.y, bar.x + firstDivider, bar.y + bar.height - 1);
  if (moveLabel) renderer.drawLine(bar.x + lastDivider, bar.y, bar.x + lastDivider, bar.y + bar.height - 1);
  namespace fui = freeink::ui;
  fui::GfxRendererTarget target(renderer, true);
  target.bitmap(fui::Rect{static_cast<int16_t>(bar.x), static_cast<int16_t>(bar.y), static_cast<int16_t>(firstDivider),
                          static_cast<int16_t>(bar.height)},
                arrow(false), fui::BitmapMode::Center);
  if (moveLabel) {
    renderer.drawText(UI_10_FONT_ID, bar.x + (bar.width - renderer.getTextWidth(UI_10_FONT_ID, moveLabel)) / 2,
                      bar.y + (bar.height - renderer.getTextHeight(UI_10_FONT_ID)) / 2, moveLabel);
  }
  target.bitmap(fui::Rect{static_cast<int16_t>(bar.x + lastDivider), static_cast<int16_t>(bar.y),
                          static_cast<int16_t>(bar.width - lastDivider), static_cast<int16_t>(bar.height)},
                arrow(true), fui::BitmapMode::Center);
}

template <size_t Capacity>
void drawButtons(freeink::ui::Frame<Capacity>& frame, const freeink::ui::Rect& band) {
  namespace fui = freeink::ui;
  const int16_t half = band.width / 2;
  fui::ButtonProps props;
  props.inputMask = fui::InputTouch;
  props.action = ACTION;
  props.iconSize = 16;
  props.value = -1;
  props.icon = arrow(false);
  fui::button(frame, fui::Rect{band.x, band.y, half, band.height}, props);
  props.value = 1;
  props.icon = arrow(true);
  fui::button(
      frame,
      fui::Rect{static_cast<int16_t>(band.x + half), band.y, static_cast<int16_t>(band.width - half), band.height},
      props);
}

inline void reserveForList(UiAppHost::UiScreen& screen, const freeink::ui::ListProps& props) {
  namespace fui = freeink::ui;
  if (!enabled() || props.count < 2) return;
  const auto body = screen.contentRect();
  const auto themed = screen.resolveListProps(props);
  if (body.height <= HEIGHT) return;
  if (themed.items || themed.rowProvider) {
    // Measure one pixel beyond the viewport to distinguish exact fit from overflow.
    auto measure = body;
    ++measure.height;
    if (fui::listContentHeight(screen.target(), screen.frame().assets(), measure, themed) <= body.height) return;
  } else {
    // Windowed lists provide their rows after sizing. Allow one heading per row.
    const int stride = themed.rowHeight + themed.rowGap + themed.sectionGap;
    if (static_cast<int>(themed.count) * stride * 2 <= body.height) return;
  }
  const auto band = screen.takeBottom(HEIGHT, screen.theme().spaceSm);
  drawButtons(screen.frame(), band);
}
}  // namespace TapPager
