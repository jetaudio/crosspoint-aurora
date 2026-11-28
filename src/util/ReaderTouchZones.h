#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace reader_touch_zones {

// Numeric IDs are stored in settings JSON. Append new actions before Count.
enum class Action : uint8_t { None = 0, Previous, Next, Menu, Home, ControlCenter, Refresh, Count };
inline constexpr int SIDE = 3;
inline constexpr int COUNT = SIDE * SIDE;
using Layout = std::array<Action, COUNT>;
inline constexpr Layout DEFAULTS{Action::Previous, Action::Previous, Action::Previous, Action::Menu, Action::Menu,
                                 Action::Menu,     Action::Next,     Action::Next,     Action::Next};

constexpr bool containsMenu(const Layout& layout) {
  for (const auto action : layout) {
    if (action == Action::Menu) return true;
  }
  return false;
}

constexpr Action fromStored(const unsigned value, const Action fallback) {
  return value < static_cast<unsigned>(Action::Count) ? static_cast<Action>(value) : fallback;
}

constexpr Action at(const Layout& layout, const int x, const int y, const int width, const int height) {
  if (x < 0 || x >= width || y < 0 || y >= height) return Action::None;
  const auto band = [](const int coordinate, const int extent) {
    if (coordinate < extent / SIDE) return 0;
    return coordinate < extent - extent / SIDE ? 1 : 2;
  };
  return layout[band(y, height) * SIDE + band(x, width)];
}

}  // namespace reader_touch_zones
