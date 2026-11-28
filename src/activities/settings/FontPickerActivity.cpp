#include "FontPickerActivity.h"

#include <GfxRenderer.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "ReaderFontSizes.h"
#include "SdCardFontSystem.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

FontPickerActivity::FontPickerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                       const SdCardFontRegistry* registry, const Mode mode)
    : UiListActivity("FontPicker", renderer, mappedInput), registry_(registry), mode_(mode) {}

void FontPickerActivity::onEnter() {
  UiListActivity::onEnter();
#if FREEINK_DEVICE_PICCO
  {
    RenderLock lock(*this);
    sdFontSystem.ensureLoaded(renderer);
  }
#endif

  metrics_ = UITheme::getInstance().getMetrics();
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int safeBottom = safeArea.y + safeArea.height;
  afterHeader = safeArea.y + metrics_.topPadding + metrics_.headerHeight + metrics_.verticalSpacing;
  const int usableHeight = safeBottom - afterHeader - metrics_.verticalSpacing;
  previewHeight = usableHeight * metrics_.previewHeightPercent / 100;

  faces_.clear();
  currentFace_ = 0;
  if (mode_ == Mode::Reading) {
    const int builtins = CrossPointSettings::readerBuiltinFontCount();
    if (builtins) {
      faces_.push_back({I18N.get(StrId::STR_NOTO_SANS), true, static_cast<uint8_t>(CrossPointSettings::NOTOSANS)});
      if (SETTINGS.sdFontFamilyName[0] == '\0' && SETTINGS.fontFamily < builtins) currentFace_ = SETTINGS.fontFamily;
    }
    if (registry_) {
      const auto& families = registry_->getFamilies();
      for (int i = 0; i < static_cast<int>(families.size()); i++) {
        if (families[i].name == SETTINGS.sdFontFamilyName) currentFace_ = static_cast<int>(faces_.size());
        faces_.push_back({families[i].name, false, static_cast<uint8_t>(builtins + i)});
      }
    }
    rebuildSizeList();
  } else {
    faces_.push_back({std::string(), false, 0});  // Default: follows the reading face
    if (registry_) {
      for (const auto& family : registry_->getFamilies()) {
        if (family.name == SETTINGS.dropCapFontName) currentFace_ = static_cast<int>(faces_.size());
        faces_.push_back({family.name, false, 0});
      }
    }
    // Load the face directly (toggle-independent) so the glyphs show even while
    // drop caps are off. onExit() restores the real, toggle-aware state.
    RenderLock lock(*this);
    const char* name = currentFace_ == 0 ? (BoardConfig::isPicco() ? SETTINGS.sdFontFamilyName : "")
                                         : faces_[currentFace_].name.c_str();
    sdFontSystem.previewDropCap(renderer, name);
  }

  rebuildRows();
  // Buttons start on the chosen face; touch opens with no row focused.
  nav.selected = mappedInput.hasTouch() ? -1 : leadingRows() + currentFace_;
}

void FontPickerActivity::onExit() {
  if (mode_ == Mode::DropCap) sdFontSystem.ensureLoaded(renderer);
  UiListActivity::onExit();
}

const char* FontPickerActivity::faceLabel(const Face& face) const {
  return mode_ == Mode::DropCap && face.name.empty() ? tr(STR_DROP_CAP_FONT_DEFAULT) : face.name.c_str();
}

void FontPickerActivity::rebuildRows() {
  rowItems_.assign(leadingRows() + faces_.size(), fui::ListItem{});
  if (mode_ == Mode::Reading) rowItems_[0].label = I18N.get(StrId::STR_SIZE);
  for (size_t i = 0; i < faces_.size(); ++i) {
    fui::ListItem& item = rowItems_[leadingRows() + i];
    item.label = faceLabel(faces_[i]);
    // The faces form their own titled group under the Size row.
    if (i == 0 && mode_ == Mode::Reading) item.sectionHeading = I18N.get(StrId::STR_FONT);
  }
  for (size_t i = 0; i < rowItems_.size(); ++i) rowItems_[i].actionValue = static_cast<int16_t>(i);
}

// The selectable sizes belong to the active family, so this runs on entry and
// again after every family change (ensureLoaded() may have snapped the size).
void FontPickerActivity::rebuildSizeList() {
  const std::vector<uint8_t> points = readerFontPointSizes(registry_, SETTINGS.sdFontFamilyName);
  const uint8_t selectedPt = snapToNearestPointSize(points, SETTINGS.fontPointSize);
  sizes_.clear();
  sizes_.reserve(points.size());
  currentSize_ = 0;
  for (const uint8_t pt : points) {
    // "pt" is deliberately not translated: it is the typographic unit symbol.
    char label[12];
    snprintf(label, sizeof(label), "%u pt", pt);
    if (pt == selectedPt) currentSize_ = static_cast<int>(sizes_.size());
    sizes_.push_back({label, pt});
  }
}

void FontPickerActivity::buildScreen(UiScreen& screen) {
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int listTop = afterHeader + previewHeight;
  const int rightInset = renderer.getScreenWidth() - (safeArea.x + safeArea.width);
  const int bottomInset = renderer.getScreenHeight() - (safeArea.y + safeArea.height);
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(listTop), static_cast<int16_t>(rightInset),
                                                static_cast<int16_t>(bottomInset), static_cast<int16_t>(safeArea.x)});

  if (mode_ == Mode::Reading) {
    sizeValue_ = currentSize_ >= 0 && currentSize_ < static_cast<int>(sizes_.size()) ? sizes_[currentSize_].name : "";
    sizeValue_ += sizeValue_.empty() ? "›" : "  ›";
    rowItems_[0].value = sizeValue_.c_str();
  }
  // The chosen face carries the check mark; every other face an empty box.
  for (size_t i = 0; i < faces_.size(); ++i) {
    fui::ListItem& item = rowItems_[leadingRows() + i];
    item.toggle = true;
    item.toggleChecked = static_cast<int>(i) == currentFace_;
  }

  const auto& theme = screen.theme();
  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;
  props.labelText = theme.bodyText;
  props.labelText.maxLines = 2;
  props.valueText = theme.smallText;
  syncListViewport(screen, props);
  screen.list(props);
}

void FontPickerActivity::activateIndex(const int index) {
  if (optionPopup_.isActive() || index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  if (index < leadingRows()) {
    openSizePicker();
  } else if (mode_ == Mode::Reading) {
    applyReadingFace(index - leadingRows());
  } else {
    applyDropCapFace(index - leadingRows());
  }
  // Tap-first: a tapped row is not a cursor position.
  if (mappedInput.hasTouch()) nav.selected = -1;
  requestUpdate();
}

bool FontPickerActivity::handleCustomInput() {
  return optionPopup_.handleInput(mappedInput, [this] { requestUpdate(); });
}

// Font switching runs on the main task from loop(), which holds no RenderLock.
// ensureLoaded() frees the resident face before loading the next one, and the
// render task reads that face inside the preview, so the switch takes the lock.
void FontPickerActivity::applyReadingFace(const int faceIndex) {
  if (faceIndex < 0 || faceIndex >= static_cast<int>(faces_.size()) || faceIndex == currentFace_) return;
  const int previous = currentFace_;
  {
    RenderLock lock;
    const Face& face = faces_[faceIndex];
    if (face.isBuiltin) {
      SETTINGS.fontFamily = face.settingIndex;
      SETTINGS.sdFontFamilyName[0] = '\0';
    } else {
      strncpy(SETTINGS.sdFontFamilyName, face.name.c_str(), sizeof(SETTINGS.sdFontFamilyName) - 1);
      SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
    }
    sdFontSystem.ensureLoaded(renderer);
    currentFace_ = faceIndex;
    // The new family ships its own size set, and the size may have been snapped.
    rebuildSizeList();
  }
  // Saved outside the lock: an SD write must not hold up the render task.
  if (currentFace_ != previous) SETTINGS.saveToFile();
}

void FontPickerActivity::applyDropCapFace(const int faceIndex) {
  if (faceIndex < 0 || faceIndex >= static_cast<int>(faces_.size()) || faceIndex == currentFace_) return;
  const Face& face = faces_[faceIndex];
  strncpy(SETTINGS.dropCapFontName, face.name.c_str(), sizeof(SETTINGS.dropCapFontName) - 1);
  SETTINGS.dropCapFontName[sizeof(SETTINGS.dropCapFontName) - 1] = '\0';
  {
    RenderLock lock;
    const char* name = face.name.empty() ? (BoardConfig::isPicco() ? SETTINGS.sdFontFamilyName : "") : face.name.c_str();
    sdFontSystem.previewDropCap(renderer, name);
    currentFace_ = faceIndex;
  }
  SETTINGS.saveToFile();
}

void FontPickerActivity::openSizePicker() {
  std::vector<std::string> options;
  options.reserve(sizes_.size());
  for (const auto& size : sizes_) options.push_back(size.name);
  optionPopup_.show(StrId::STR_SIZE, options, currentSize_, [this](int idx) {
    if (idx < 0 || idx >= static_cast<int>(sizes_.size()) || idx == currentSize_) return;
    {
      RenderLock lock;  // a size change reloads the face the render task may be reading
      currentSize_ = idx;
      SETTINGS.fontPointSize = sizes_[idx].pointSize;
      sdFontSystem.ensureLoaded(renderer);
    }
    SETTINGS.saveToFile();
  });
}

void FontPickerActivity::drawChrome() {
  GUI.drawHeader(renderer, Rect{0, metrics_.topPadding, renderer.getScreenWidth(), metrics_.headerHeight},
                 backHeader(StrId::STR_ACTION_BACK));

  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect bounds{safeArea.x, afterHeader, safeArea.width, previewHeight};
  const auto [savedX, savedY, savedWidth, savedHeight] = renderer.getClipRect();
  const int clipLeft = std::max(bounds.x, savedX);
  const int clipTop = std::max(bounds.y, savedY);
  const int clipRight = std::min(bounds.x + bounds.width, savedX + savedWidth);
  const int clipBottom = std::min(bounds.y + bounds.height, savedY + savedHeight);
  renderer.setClipRect(clipLeft, clipTop, std::max(0, clipRight - clipLeft), std::max(0, clipBottom - clipTop));
  if (mode_ == Mode::Reading) {
    drawReadingPreview(bounds);
  } else {
    drawDropCapPreview(bounds);
  }
  renderer.setClipRect(savedX, savedY, savedWidth, savedHeight);
}

void FontPickerActivity::drawReadingPreview(const Rect bounds) {
#if FREEINK_DEVICE_PICCO
  if (!sdFontSystem.hasReaderTtf()) {
    renderer.drawCenteredText(UI_10_FONT_ID, bounds.y + metrics_.verticalSpacing, tr(STR_PICCO_INSTALL_TTF));
    return;
  }
#endif
  const char* family =
      currentFace_ >= 0 && currentFace_ < static_cast<int>(faces_.size()) ? faces_[currentFace_].name.c_str() : "";
  const char* size =
      currentSize_ >= 0 && currentSize_ < static_cast<int>(sizes_.size()) ? sizes_[currentSize_].name.c_str() : "";
  char label[128];
  snprintf(label, sizeof(label), "%s \"%s, %s\"", tr(STR_PREVIEW), family, size);
  textsettings::renderPreview(renderer, previewLayout_, metrics_.previewPadding, metrics_.verticalSpacing, bounds,
                              label);
}

// The chosen face in place: the sample set as a chapter's opening paragraph,
// its initial drawn by the same engine path the reader uses.
void FontPickerActivity::drawDropCapPreview(const Rect bounds) {
  if (currentFace_ < 0 || currentFace_ >= static_cast<int>(faces_.size())) return;
  char label[128];
  snprintf(label, sizeof(label), "%s \"%s\"", tr(STR_PREVIEW), faceLabel(faces_[currentFace_]));
  textsettings::renderPreview(renderer, previewLayout_, metrics_.previewPadding, metrics_.verticalSpacing, bounds,
                              label, /*chapterOpening=*/true);
}

void FontPickerActivity::render(RenderLock&& lock) {
  if (optionPopup_.processRender(renderer, mappedInput)) return;  // the size picker draws over everything
  UiListActivity::render(std::move(lock));
}
