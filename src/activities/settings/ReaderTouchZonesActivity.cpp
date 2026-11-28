#include "ReaderTouchZonesActivity.h"

#include <BoardConfig.h>

#if FREEINK_DEVICE_PICCO
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <array>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "components/OptionPopup.h"
#include "components/UITheme.h"
#include "components/UiAppHost.h"
#include "util/ReaderTouchZones.h"

namespace {
namespace fui = freeink::ui;
using namespace reader_touch_zones;

constexpr fui::ActionId ZONE = 1;
constexpr fui::ActionId RESET = 2;
constexpr std::array<StrId, static_cast<size_t>(Action::Count)> LABELS{
    StrId::STR_NONE_OPT,    StrId::STR_PAGE_PREV,      StrId::STR_PAGE_NEXT,    StrId::STR_READER_MENU,
    StrId::STR_ACTION_HOME, StrId::STR_CONTROL_CENTER, StrId::STR_FORCE_REFRESH};

class ReaderTouchZonesActivity final : public Activity, private UiAppHost {
 public:
  ReaderTouchZonesActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("ReaderTouchZones", renderer, mappedInput), UiAppHost(renderer) {}

  bool hasTouchBackHeader() const override { return true; }

  void onEnter() override {
    Activity::onEnter();
    resetUi();
    app.setScreen(
        [](UiScreen& screen, void* user) { static_cast<ReaderTouchZonesActivity*>(user)->buildScreen(screen); }, this);
    requestUpdate();
  }

  void loop() override {
    if (popup.handleInput(mappedInput, [this] { requestUpdate(); })) return;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      finish();
      return;
    }
    const auto tap = routeTouch(mappedInput);
    if (tap.event.action == ZONE && tap.event.value >= 0 && tap.event.value < COUNT) {
      const auto index = static_cast<size_t>(tap.event.value);
      RenderLock lock(*this);
      popup.show(StrId::STR_TOUCH_ZONES, LABELS.data(), static_cast<int>(LABELS.size()),
                 static_cast<int>(SETTINGS.piccoTouchZones[index]), [this, index](const int choice) {
                   auto layout = SETTINGS.piccoTouchZones;
                   layout[index] = static_cast<Action>(choice);
                   saveLayout(layout);
                 });
      requestUpdate();
    } else if (tap.event.action == RESET) {
      constexpr StrId options[] = {StrId::STR_CANCEL, StrId::STR_TOUCH_ZONES_RESET};
      RenderLock lock(*this);
      popup.show(StrId::STR_TOUCH_ZONES_RESET, options, 2, 0, [this](const int choice) {
        if (choice == 1) saveLayout(DEFAULTS);
      });
      requestUpdate();
    }
  }

  void render(RenderLock&&) override {
    renderer.clearScreen();
    const auto& metrics = UITheme::getInstance().getMetrics();
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight},
                   backHeader(StrId::STR_TOUCH_ZONES));
    renderUi();
    if (popup.isActive()) popup.render(renderer);
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }

 private:
  void saveLayout(const Layout& layout) {
    const auto previous = SETTINGS.piccoTouchZones;
    {
      RenderLock lock(*this);
      if (!containsMenu(layout)) {
        status = StrId::STR_TOUCH_ZONES_KEEP_MENU;
        requestUpdate();
        return;
      }
      SETTINGS.piccoTouchZones = layout;
      status = StrId::STR_TOUCH_ZONES_HINT;
    }
    if (layout != previous && !SETTINGS.saveToFile()) {
      RenderLock lock(*this);
      SETTINGS.piccoTouchZones = previous;
      status = StrId::STR_TOUCH_ZONES_SAVE_FAILED;
    }
    requestUpdate();
  }

  void buildScreen(UiScreen& screen) {
    const auto& metrics = UITheme::getInstance().getMetrics();
    const auto& theme = screen.theme();
    screen.setContentMarginFromScreen(
        fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0, 0, 0});
    screen.insetContent(fui::Insets{theme.spaceMd, theme.spaceMd, theme.spaceMd, theme.spaceMd});

    auto note = theme.smallText;
    note.align = fui::TextAlign::Center;
    note.maxLines = 2;
    const auto notice = screen.takeTop(static_cast<int16_t>(2 * screen.target().lineHeight(note.font)), theme.spaceSm);
    screen.target().text(notice, I18N.get(status), note);

    fui::ButtonProps reset;
    reset.action = RESET;
    reset.inputMask = fui::InputTouch;
    reset.label = tr(STR_TOUCH_ZONES_RESET);
    reset.text = theme.smallText;
    fui::button(screen.frame(), screen.takeBottom(theme.minTouchSize, theme.spaceSm), reset);

    for (size_t i = 0; i < tiles.size(); ++i) {
      tiles[i].value = static_cast<int16_t>(i);
      tiles[i].label = I18N.get(LABELS[static_cast<size_t>(SETTINGS.piccoTouchZones[i])]);
    }
    fui::TileGridProps grid;
    grid.items = tiles.data();
    grid.count = COUNT;
    grid.columns = SIDE;
    grid.action = ZONE;
    grid.gap = theme.spaceSm;
    grid.text = theme.smallText;
    grid.text.maxLines = 2;
    grid.tileHeight = static_cast<int16_t>(
        std::min<int>(theme.minTouchSize * 2, (screen.body().height - (SIDE - 1) * grid.gap) / SIDE));
    screen.tileGrid(grid);
  }

  std::array<fui::TileGridItem, COUNT> tiles{};
  OptionPopup popup;
  StrId status = StrId::STR_TOUCH_ZONES_HINT;
};
}  // namespace
#endif

void openReaderTouchZones([[maybe_unused]] GfxRenderer& renderer, [[maybe_unused]] MappedInputManager& mappedInput) {
#if FREEINK_DEVICE_PICCO
  if (!BoardConfig::isPicco()) return;
  if (auto activity = makeUniqueNoThrow<ReaderTouchZonesActivity>(renderer, mappedInput)) {
    activityManager.pushActivity(std::move(activity));
  } else {
    LOG_ERR("SET", "OOM: reader touch zone settings");
  }
#endif
}
