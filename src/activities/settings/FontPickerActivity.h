#pragma once

#include <I18n.h>
#include <SdCardFontRegistry.h>

#include <cstdint>
#include <string>
#include <vector>

#include "TextSettingsPreview.h"
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"
#include "components/themes/BaseTheme.h"

// Touch-first font picker: a live preview above one list of faces.
//
// One tap chooses: the tapped face is applied and saved at once, the preview
// redraws in it and the check mark moves to its row. The screen stays open so
// faces can be compared; the header's "‹" leaves. Rows are the same full-width
// list rows the Settings pages use, so they are finger-sized on every board.
//
// Two uses share the screen:
//   * Reading  -- the face book text is set in. A "Size" row sits above the
//                 faces, because the size is judged against the same preview.
//   * DropCap  -- the face of the enlarged chapter initial. "Default" comes
//                 first and follows the reading face. The preview is the
//                 same sample paragraph, opened with the initial.
class FontPickerActivity final : public UiListActivity {
 public:
  enum class Mode : uint8_t { Reading, DropCap };

  // The "‹" header is a touch Back target (see Activity::hasTouchBackHeader).
  bool hasTouchBackHeader() const override { return true; }

  FontPickerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const SdCardFontRegistry* registry,
                     Mode mode);

  void onEnter() override;
  void onExit() override;
  void render(RenderLock&&) override;

 private:
  // --- UiListActivity contract ---
  int listCount() const override { return static_cast<int>(rowItems_.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void drawChrome() override;
  bool handleCustomInput() override;

  struct Face {
    std::string name;      // family name; empty for the drop-cap "Default"
    bool isBuiltin;        // reading mode: a compiled-in family
    uint8_t settingIndex;  // reading mode: index across built-in + SD families
  };

  // Rows above the faces (the Size row in Reading mode).
  int leadingRows() const { return mode_ == Mode::Reading ? 1 : 0; }
  void rebuildRows();
  void applyReadingFace(int faceIndex);
  void applyDropCapFace(int faceIndex);
  void openSizePicker();
  void rebuildSizeList();
  const char* faceLabel(const Face& face) const;

  void drawReadingPreview(Rect bounds);
  void drawDropCapPreview(Rect bounds);

  const SdCardFontRegistry* registry_;
  const Mode mode_;
  OptionPopup optionPopup_;
  std::vector<Face> faces_;
  int currentFace_ = 0;

  struct SizeEntry {
    std::string name;  // "14 pt"
    uint8_t pointSize;
  };
  std::vector<SizeEntry> sizes_;
  int currentSize_ = 0;

  textsettings::PreviewLayout previewLayout_;  // sample layout; relaid only on a setting/geometry change

  std::vector<freeink::ui::ListItem> rowItems_;
  std::string sizeValue_;

  ThemeMetrics metrics_ = {};
  int afterHeader = 0;
  int previewHeight = 0;
};
