#include "TextSettingsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "FontPickerActivity.h"
#include "MappedInputManager.h"
#include "ReaderFontSizes.h"
#include "ReaderLineSpacing.h"
#include "SdCardFontSystem.h"
#include "TextSettingsPreview.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
constexpr StrId STROKE_WEIGHT_IDS[] = {StrId::STR_WEIGHT_THINNEST, StrId::STR_WEIGHT_THIN, StrId::STR_WEIGHT_NORMAL,
                                       StrId::STR_WEIGHT_THICK, StrId::STR_WEIGHT_THICKEST};

constexpr StrId WORD_SPACING_IDS[] = {StrId::STR_SPACING_50_PERCENT,  StrId::STR_SPACING_75_PERCENT,
                                      StrId::STR_SPACING_100_PERCENT, StrId::STR_SPACING_125_PERCENT,
                                      StrId::STR_SPACING_150_PERCENT, StrId::STR_SPACING_175_PERCENT,
                                      StrId::STR_SPACING_200_PERCENT};
constexpr StrId CHARACTER_SPACING_IDS[] = {StrId::STR_SPACING_MINUS_2, StrId::STR_SPACING_MINUS_1,
                                           StrId::STR_SPACING_ZERO, StrId::STR_SPACING_PLUS_1,
                                           StrId::STR_SPACING_PLUS_2};
constexpr StrId ALIGNMENT_IDS[] = {StrId::STR_JUSTIFY, StrId::STR_ALIGN_LEFT, StrId::STR_CENTER, StrId::STR_ALIGN_RIGHT,
                                   StrId::STR_BOOK_S_STYLE};
constexpr int MARGIN_MIN = CrossPointSettings::SCREEN_MARGIN_MIN;
constexpr int MARGIN_MAX = CrossPointSettings::SCREEN_MARGIN_MAX;
constexpr int MARGIN_STEP = CrossPointSettings::SCREEN_MARGIN_STEP;
constexpr int WORD_SPACING_MIN = CrossPointSettings::WORD_SPACING_MIN;
constexpr int WORD_SPACING_MAX = CrossPointSettings::WORD_SPACING_MAX;
constexpr int WORD_SPACING_STEP = CrossPointSettings::WORD_SPACING_STEP;
static_assert(std::size(WORD_SPACING_IDS) == (WORD_SPACING_MAX - WORD_SPACING_MIN) / WORD_SPACING_STEP + 1);
}  // namespace

TextSettingsActivity::TextSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                           const SdCardFontRegistry* registry)
    : UiListActivity("TextSettings", renderer, mappedInput), registry_(registry) {}

void TextSettingsActivity::onEnter() {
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

  rebuildRows();
  // Touch boards open with no row focused: the inverted cursor only means
  // something once a button has moved it.
  if (mappedInput.hasTouch()) nav.selected = -1;
}

StrId TextSettingsActivity::rowLabel(const Row row) {
  switch (row) {
    case Row::Font:
      return StrId::STR_FONT;
    case Row::StrokeWeight:
      return StrId::STR_STROKE_WEIGHT;
    case Row::AntiAliasing:
      return StrId::STR_TEXT_AA;
    case Row::LineSpacing:
      return StrId::STR_LINE_SPACING;
    case Row::ScreenMargin:
      return StrId::STR_SCREEN_MARGIN;
    case Row::Alignment:
      return StrId::STR_ALIGNMENT;
    case Row::ParaIndentation:
      return StrId::STR_PARAGRAPH_INDENTATION;
    case Row::ParaSpacing:
      return StrId::STR_EXTRA_SPACING;
    case Row::Hyphenation:
      return StrId::STR_HYPHENATION;
    case Row::WordSpacing:
      return StrId::STR_WORD_SPACING;
    case Row::CharacterSpacing:
      return StrId::STR_CHARACTER_SPACING;
    case Row::Count:
      break;
  }
  return StrId::STR_TEXT_SETTINGS;
}

StrId TextSettingsActivity::rowSection(const Row row) {
  switch (row) {
    case Row::Font:
    case Row::StrokeWeight:
    case Row::AntiAliasing:
      return StrId::STR_SEC_TEXT;
    default:
      return StrId::STR_LAYOUT;
  }
}

uint8_t CrossPointSettings::* TextSettingsActivity::rowToggle(const Row row) {
  switch (row) {
    case Row::AntiAliasing:
      return &CrossPointSettings::textAntiAliasing;
    case Row::ParaSpacing:
      return &CrossPointSettings::extraParagraphSpacing;
    case Row::Hyphenation:
      return &CrossPointSettings::hyphenationEnabled;
    default:
      return nullptr;
  }
}

// The face first, then how the page around it is set; the two fine-spacing
// rows close the group because they are touched least.
void TextSettingsActivity::rebuildRows() {
  rows_.assign({Row::Font, Row::StrokeWeight, Row::AntiAliasing, Row::LineSpacing, Row::ScreenMargin,
                Row::Alignment, Row::ParaIndentation, Row::ParaSpacing, Row::Hyphenation, Row::WordSpacing,
                Row::CharacterSpacing});

  rowValues_.assign(rows_.size(), std::string());
  rowItems_.assign(rows_.size(), fui::ListItem{});
  for (size_t i = 0; i < rows_.size(); ++i) {
    fui::ListItem& item = rowItems_[i];
    item.label = I18N.get(rowLabel(rows_[i]));
    item.actionValue = static_cast<int16_t>(i);
    const StrId section = rowSection(rows_[i]);
    if (i == 0 || section != rowSection(rows_[i - 1])) item.sectionHeading = I18N.get(section);
  }
  if (nav.selected >= listCount()) nav.selected = std::max(0, listCount() - 1);
}

std::string TextSettingsActivity::fontSummary() {
  const char* family = SETTINGS.sdFontFamilyName[0] != '\0'
                           ? SETTINGS.sdFontFamilyName
                           : (CrossPointSettings::readerBuiltinFontCount() ? I18N.get(StrId::STR_NOTO_SANS) : "");
  if (family[0] == '\0') return "";
  char summary[64];
  snprintf(summary, sizeof(summary), "%s, %u pt", family, static_cast<unsigned>(SETTINGS.fontPointSize));
  return summary;
}

void TextSettingsActivity::activateIndex(const int index) {
  if (optionPopup_.isActive() || index < 0 || index >= listCount()) return;
  // Most rows repaint a different surface (popup, preview, new value);
  // a lingering tap flash would gray an unrelated element.
  app.clearTapFlash();
  activateRow(rows_[index]);
  // Tap-first: a tapped row is not a cursor position.
  if (mappedInput.hasTouch()) nav.selected = -1;
  requestUpdate();
}

bool TextSettingsActivity::handleCustomInput() {
  return optionPopup_.handleInput(mappedInput, [this] { requestUpdate(); });
}

void TextSettingsActivity::buildScreen(UiScreen& screen) {
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int listTop = afterHeader + previewHeight;
  const int rightInset = renderer.getScreenWidth() - (safeArea.x + safeArea.width);
  const int bottomInset = renderer.getScreenHeight() - (safeArea.y + safeArea.height);
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(listTop), static_cast<int16_t>(rightInset),
                                                static_cast<int16_t>(bottomInset), static_cast<int16_t>(safeArea.x)});

  // Row structure was built by rebuildRows(); only the live values refresh
  // here, assigned into the existing strings.
  for (size_t i = 0; i < rows_.size(); ++i) {
    fui::ListItem& item = rowItems_[i];
    if (const auto toggle = rowToggle(rows_[i])) {
      item.toggle = true;
      item.toggleChecked = SETTINGS.*toggle != 0;
      item.value = nullptr;
      continue;
    }
    // Every other row opens a picker: its value, then the "›" that says so.
    rowValues_[i] = rowValueText(rows_[i]);
    rowValues_[i] += rowValues_[i].empty() ? "›" : "  ›";
    item.value = rowValues_[i].c_str();
  }

  const auto& theme = screen.theme();
  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;               // air between the value and the row edge
  // Labels in the body face, values a size down: the name is what you scan
  // for, the value is secondary. Long labels wrap onto a second line.
  props.labelText = theme.bodyText;
  props.labelText.maxLines = 2;
  props.valueText = theme.smallText;
  syncListViewport(screen, props);
  // The same thumb-sized switch the Settings pages draw. Set after
  // syncListViewport(), whose shared defaults are the small checkbox.
  props.toggleCheckbox = false;
  props.toggleWidth = 48;
  props.toggleHeight = 26;
  props.toggleRadius = theme.capsuleRadius;
  props.toggleKnobRadius = theme.capsuleRadius;
  props.toggleKnobInset = 4;
  props.toggleBorderWidth = 2;
  screen.list(props);
}

void TextSettingsActivity::drawChrome() {
  const auto pageWidth = renderer.getScreenWidth();

  GUI.drawHeader(renderer, Rect{0, metrics_.topPadding, pageWidth, metrics_.headerHeight},
                 backHeader(StrId::STR_ACTION_BACK));

#if FREEINK_DEVICE_PICCO
  if (!sdFontSystem.hasReaderTtf()) {
    renderer.drawCenteredText(UI_10_FONT_ID, afterHeader + metrics_.verticalSpacing, tr(STR_PICCO_INSTALL_TTF));
    return;
  }
#endif
  char labelBuf[128];
  snprintf(labelBuf, sizeof(labelBuf), "%s \"%s\"", tr(STR_PREVIEW), fontSummary().c_str());
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect previewBounds{safeArea.x, afterHeader, safeArea.width, previewHeight};
  const auto [savedX, savedY, savedWidth, savedHeight] = renderer.getClipRect();
  const int clipLeft = std::max(previewBounds.x, savedX);
  const int clipTop = std::max(previewBounds.y, savedY);
  const int clipRight = std::min(previewBounds.x + previewBounds.width, savedX + savedWidth);
  const int clipBottom = std::min(previewBounds.y + previewBounds.height, savedY + savedHeight);
  renderer.setClipRect(clipLeft, clipTop, std::max(0, clipRight - clipLeft), std::max(0, clipBottom - clipTop));
  textsettings::renderPreview(renderer, previewLayout_, metrics_.previewPadding, metrics_.verticalSpacing,
                              previewBounds, labelBuf);
  renderer.setClipRect(savedX, savedY, savedWidth, savedHeight);
}

void TextSettingsActivity::drawFooter() {
  const int selected = nav.selected;
  const bool onSwitch = selected >= 0 && selected < listCount() && rowToggle(rows_[selected]) != nullptr;
  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), onSwitch ? tr(STR_TOGGLE) : tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void TextSettingsActivity::render(RenderLock&& lock) {
  if (optionPopup_.processRender(renderer, mappedInput)) return;  // picker draws over everything
  UiListActivity::render(std::move(lock));
}

void TextSettingsActivity::activateRow(const Row row) {
  if (const auto toggle = rowToggle(row)) {
    SETTINGS.*toggle = !(SETTINGS.*toggle);
    SETTINGS.saveToFile();
    return;
  }

  switch (row) {
    case Row::Font:
      // The face and its size are chosen on the font picker, against the same sample.
      startActivityForResult(
          std::make_unique<FontPickerActivity>(renderer, mappedInput, registry_, FontPickerActivity::Mode::Reading),
          [this](const ActivityResult&) { requestUpdate(); });
      break;
    case Row::StrokeWeight:
      optionPopup_.show(StrId::STR_STROKE_WEIGHT, STROKE_WEIGHT_IDS, static_cast<int>(std::size(STROKE_WEIGHT_IDS)),
                        SETTINGS.textStrokeWeight, [this](int idx) {
                          SETTINGS.textStrokeWeight = static_cast<uint8_t>(idx);
                          SETTINGS.saveToFile();
                          renderer.setGlyphWeight(SETTINGS.textStrokeWeight);
                        });
      break;
    case Row::LineSpacing:
      optionPopup_.show(StrId::STR_LINE_SPACING, LINE_SPACING_IDS, static_cast<int>(std::size(LINE_SPACING_IDS)),
                        SETTINGS.lineSpacing, [](int idx) {
                          SETTINGS.lineSpacing = static_cast<uint8_t>(idx);
                          SETTINGS.saveToFile();
                        });
      break;
    case Row::ScreenMargin: {
      std::vector<std::string> options;
      options.reserve((MARGIN_MAX - MARGIN_MIN) / MARGIN_STEP + 1);
      for (int m = MARGIN_MIN; m <= MARGIN_MAX; m += MARGIN_STEP) options.push_back(std::to_string(m));
      const int cur = (std::clamp<int>(SETTINGS.screenMargin, MARGIN_MIN, MARGIN_MAX) - MARGIN_MIN) / MARGIN_STEP;
      optionPopup_.show(StrId::STR_SCREEN_MARGIN, options, cur, [](int idx) {
        SETTINGS.screenMargin = static_cast<uint8_t>(MARGIN_MIN + idx * MARGIN_STEP);
        SETTINGS.saveToFile();
      });
      break;
    }
    case Row::Alignment:
      optionPopup_.show(StrId::STR_ALIGNMENT, ALIGNMENT_IDS, static_cast<int>(std::size(ALIGNMENT_IDS)),
                        SETTINGS.paragraphAlignment, [](int idx) {
                          SETTINGS.paragraphAlignment = static_cast<uint8_t>(idx);
                          SETTINGS.saveToFile();
                        });
      break;
    case Row::ParaIndentation: {
      std::vector<std::string> options;
      options.reserve(6);
      options.push_back(tr(STR_STATE_OFF));
      for (int spaces = 1; spaces <= 5; ++spaces) options.push_back(std::to_string(spaces));
      optionPopup_.show(StrId::STR_PARAGRAPH_INDENTATION, options, SETTINGS.paragraphIndentSpaces, [](int idx) {
        SETTINGS.paragraphIndentSpaces = static_cast<uint8_t>(idx);
        SETTINGS.saveToFile();
      });
      break;
    }
    case Row::WordSpacing: {
      const int cur = (std::clamp<int>(SETTINGS.wordSpacing, WORD_SPACING_MIN, WORD_SPACING_MAX) - WORD_SPACING_MIN) /
                      WORD_SPACING_STEP;
      optionPopup_.show(StrId::STR_WORD_SPACING, WORD_SPACING_IDS, static_cast<int>(std::size(WORD_SPACING_IDS)), cur,
                        [](int idx) {
                          SETTINGS.wordSpacing = static_cast<uint8_t>(WORD_SPACING_MIN + idx * WORD_SPACING_STEP);
                          SETTINGS.saveToFile();
                        });
      break;
    }
    case Row::CharacterSpacing:
      optionPopup_.show(StrId::STR_CHARACTER_SPACING, CHARACTER_SPACING_IDS,
                        static_cast<int>(std::size(CHARACTER_SPACING_IDS)), SETTINGS.characterSpacing, [](int idx) {
                          SETTINGS.characterSpacing = static_cast<uint8_t>(idx);
                          SETTINGS.saveToFile();
                        });
      break;
    default:
      break;
  }
}

std::string TextSettingsActivity::rowValueText(const Row row) const {
  switch (row) {
    case Row::Font:
      return fontSummary();
    case Row::StrokeWeight: {
      const uint8_t v = SETTINGS.textStrokeWeight;
      return v < std::size(STROKE_WEIGHT_IDS) ? I18N.get(STROKE_WEIGHT_IDS[v]) : I18N.get(StrId::STR_WEIGHT_NORMAL);
    }
    case Row::LineSpacing: {
      const uint8_t v = SETTINGS.lineSpacing;
      return I18N.get(LINE_SPACING_IDS[v < std::size(LINE_SPACING_IDS) ? v : CrossPointSettings::LINE_SPACING_120]);
    }
    case Row::ScreenMargin:
      return std::to_string(SETTINGS.screenMargin);
    case Row::Alignment: {
      const uint8_t v = SETTINGS.paragraphAlignment;
      return v < std::size(ALIGNMENT_IDS) ? I18N.get(ALIGNMENT_IDS[v]) : I18N.get(StrId::STR_JUSTIFY);
    }
    case Row::ParaIndentation: {
      const int spaces = std::clamp<int>(SETTINGS.paragraphIndentSpaces, 0, 5);
      return spaces == 0 ? tr(STR_STATE_OFF) : std::to_string(spaces);
    }
    case Row::WordSpacing:
      return std::to_string(SETTINGS.wordSpacing) + "%";
    case Row::CharacterSpacing: {
      const uint8_t v = SETTINGS.characterSpacing;
      return v < std::size(CHARACTER_SPACING_IDS) ? I18N.get(CHARACTER_SPACING_IDS[v])
                                                  : I18N.get(StrId::STR_SPACING_ZERO);
    }
    default:
      return "";
  }
}
