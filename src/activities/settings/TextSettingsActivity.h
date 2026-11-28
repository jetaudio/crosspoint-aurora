#pragma once

#include <I18n.h>
#include <SdCardFontRegistry.h>
#include <VectorFontSupport.h>

#include <cstdint>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "TextSettingsPreview.h"
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"
#include "components/themes/BaseTheme.h"

// How the page of text is set, as one grouped list under a live preview pane.
//
// The page follows the platform-settings idiom rather than tabs: a row either
// flips in place (a switch) or opens a single-choice picker and shows its
// current value beside a "›". It holds only what the preview can show changing:
// the face (one row that opens the font picker), its weight, and the spacing
// and alignment of the page. Chapter openings and the per-book options live on
// the Reader settings page.
class TextSettingsActivity final : public UiListActivity {
 public:
  // The "‹" header is a touch Back target (see Activity::hasTouchBackHeader).
  bool hasTouchBackHeader() const override { return true; }

  TextSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const SdCardFontRegistry* registry);

  void onEnter() override;
  void render(RenderLock&&) override;

 private:
  // The rows, in display order. Grouping comes from rowSection().
  enum class Row : uint8_t {
    Font,
    StrokeWeight,
    AntiAliasing,
    LineSpacing,
    ScreenMargin,
    Alignment,
    ParaIndentation,
    ParaSpacing,
    Hyphenation,
    WordSpacing,
    CharacterSpacing,
    Count
  };

  // --- UiListActivity contract ---
  int listCount() const override { return static_cast<int>(rows_.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void drawChrome() override;
  void drawFooter() override;
  bool handleCustomInput() override;

  // Builds the row labels and group headings.
  void rebuildRows();
  void activateRow(Row row);

  static StrId rowLabel(Row row);
  static StrId rowSection(Row row);
  // The setting a switch row flips, or nullptr for a row that opens a picker.
  static uint8_t CrossPointSettings::* rowToggle(Row row);
  std::string rowValueText(Row row) const;

  // "Bookerly, 16 pt": the face and size the page is set in.
  static std::string fontSummary();

  const SdCardFontRegistry* registry_;
  OptionPopup optionPopup_;
  textsettings::PreviewLayout previewLayout_;  // cached preview line layout; relaid only on setting/geometry change

  // Row storage: rows_/rowItems_ are rebuilt only when the row set changes;
  // rowValues_ holds the live value text, refreshed on every build by assigning
  // into the existing strings, so steady-state rendering allocates nothing.
  std::vector<Row> rows_;
  std::vector<freeink::ui::ListItem> rowItems_;
  std::vector<std::string> rowValues_;

  ThemeMetrics metrics_ = {};
  int afterHeader = 0;
  int previewHeight = 0;
};
