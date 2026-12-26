#include "TextSettingsPreview.h"

#include <EpdFontFamily.h>
#include <Epub/ParsedText.h>
#include <Epub/blocks/BlockStyle.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Utf8.h>

#include <algorithm>
#include <string>
#include <utility>

#include "CrossPointSettings.h"
#include "fontIds.h"

namespace textsettings {

PreviewLayout::PreviewLayout() = default;
PreviewLayout::~PreviewLayout() = default;

namespace {

// Map the paragraph-alignment setting to the engine's CssTextAlign (BOOK_STYLE = justified)
CssTextAlign toCssAlign(uint8_t align) {
  if (align == CrossPointSettings::BOOK_STYLE) return CssTextAlign::Justify;
  return static_cast<CssTextAlign>(align);
}

// Lay the sample text out through the reader engine into layout.lines
void relayout(PreviewLayout& layout, const GfxRenderer& renderer, int fontId, int textWidth,
              const bool chapterOpening) {
  layout.lines.clear();

  BlockStyle style;
  style.alignment = toCssAlign(SETTINGS.paragraphAlignment);
  style.textAlignDefined = true;  // honor the user's choice; RTL auto-detected from text

  ParsedText parsed(SETTINGS.hyphenationEnabled != 0, SETTINGS.focusReadingEnabled != 0, style,
                    SETTINGS.paragraphIndentSpaces);

  // Feed one space-separated word at a time; addWord handles NFC/CJK/RTL/focus splitting
  const char* text = I18N.get(StrId::STR_FONT_PREVIEW_TEXT);
  std::string word;
  for (const char* p = text;; p++) {
    if (*p == ' ' || *p == '\0') {
      if (!word.empty()) {
        parsed.addWord(word, EpdFontFamily::REGULAR);
        word.clear();
      }
      if (*p == '\0') break;
    } else {
      word.push_back(*p);
    }
  }

  // The chapter-opening cap, sized the way ChapterHtmlSlimParser sizes it: the
  // dedicated face at native size (scale 1), else the body glyph enlarged by an
  // integer factor that spans the configured number of lines.
  DropCapSpec cap;
  const DropCapSpec* capPtr = nullptr;
  if (chapterOpening) {
    const auto* first = reinterpret_cast<const unsigned char*>(text);
    const uint32_t letter = utf8NextCodepoint(&first);
    const int capFontId = renderer.getDropCapFontId();
    int gw = 0, gh = 0, gtop = 0, gadv = 0;
    const bool useFace = capFontId != 0 && letter != 0 &&
                         renderer.getGlyphBox(capFontId, letter, EpdFontFamily::REGULAR, gw, gh, gtop, gadv) &&
                         gh > 0 && gadv > 0;
    if (letter != 0 && (useFace || (renderer.getGlyphBox(fontId, letter, EpdFontFamily::REGULAR, gw, gh, gtop, gadv) &&
                                    gh > 0 && gadv > 0))) {
      const uint8_t lines = SETTINGS.getDropCapLines();
      const int lineHeight = std::max(1, renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression()));
      const int scale = useFace ? 1 : std::clamp((lines * lineHeight + gh / 2) / gh, 2, 4);
      utf8AppendCodepoint(letter, cap.text);
      cap.style = EpdFontFamily::REGULAR;
      cap.scale = static_cast<uint8_t>(scale);
      cap.lineSpan = lines;
      cap.insetWidth = static_cast<uint16_t>(gadv * scale + renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR));
      capPtr = &cap;
    }
  }

  parsed.layoutAndExtractLines(
      renderer, fontId, static_cast<uint16_t>(textWidth),
      [&layout](std::unique_ptr<TextBlock> line, uint32_t) { layout.lines.push_back(std::move(line)); }, true,
      SETTINGS.getCharacterSpacing(), SETTINGS.wordSpacing, SIZE_MAX, nullptr, capPtr,
      chapterOpening && SETTINGS.smallCapsFirstLine != 0);
}

}  // namespace

void renderPreview(const GfxRenderer& renderer, PreviewLayout& layout, int previewPadding, int labelGap, Rect bounds,
                   const char* caption, const bool chapterOpening) {
  const int top = bounds.y;
  const int height = bounds.height;
  const int left = bounds.x + previewPadding;
  const int width = bounds.width - (previewPadding * 2);
  if (width <= 0 || height <= 0) return;

  const int labelH = renderer.getTextHeight(UI_10_FONT_ID);
  const int labelReserved = labelH + labelGap + previewPadding;

  const int labelY = top + height - previewPadding - labelH;
  renderer.drawText(UI_10_FONT_ID, left, labelY, caption);

  const int fontId = SETTINGS.getReaderFontId();
  if (fontId == 0) return;

  const int lineH = renderer.getTextHeight(fontId);
  if (lineH <= 0) return;

  const int textLeft = left + SETTINGS.screenMargin;
  const int textWidth = width - 2 * SETTINGS.screenMargin;
  if (textWidth <= 0) return;

  const float compression = SETTINGS.getReaderLineCompression();
  const int lineAdvance = std::max(1, renderer.getLineHeight(fontId, compression));
  const int paragraphGap = SETTINGS.extraParagraphSpacing ? lineAdvance / 2 : 0;

  // Re-lay-out (and re-prewarm glyphs) only when a layout-affecting setting or the
  // geometry changed; else reuse the cache. The prewarm inputs are (fontId, constant
  // sample text, styleMask<-focusReading), all of which are key fields, so a matching
  // key means an identical prewarm call. This relies on nothing else evicting the SD
  // glyph cache while this activity is up — true today: the only evictor is
  // FontCacheManager::PrewarmScope, used solely by the reader/dictionary activities.
  const PreviewKey key{.fontId = fontId,
                       .fontPointSize = SETTINGS.fontPointSize,
                       .screenMargin = SETTINGS.screenMargin,
                       .textWidth = textWidth,
                       .lineCompression = compression,
                       .alignment = SETTINGS.paragraphAlignment,
                       .extraParagraphSpacing = SETTINGS.extraParagraphSpacing != 0,
                       .paragraphIndentSpaces = SETTINGS.paragraphIndentSpaces,
                       .characterSpacing = SETTINGS.getCharacterSpacing(),
                       .wordSpacingPercent = SETTINGS.wordSpacing,
                       .focusReading = SETTINGS.focusReadingEnabled != 0,
                       .hyphenation = SETTINGS.hyphenationEnabled != 0,
                       .dropCap = chapterOpening,
                       .dropCapFontId = chapterOpening ? renderer.getDropCapFontId() : 0,
                       .dropCapLines = chapterOpening ? SETTINGS.getDropCapLines() : uint8_t{0},
                       .smallCaps = chapterOpening && SETTINGS.smallCapsFirstLine != 0};
  if (key != layout.key) {
    if (auto* fcm = renderer.getFontCacheManager()) {
      fcm->prewarmCache(fontId, I18N.get(StrId::STR_FONT_PREVIEW_TEXT), SETTINGS.focusReadingEnabled ? 0x03 : 0x01);
    }
    relayout(layout, renderer, fontId, textWidth, chapterOpening);
    layout.key = key;
  }

  // Draw the sample twice so the paragraph gap is visible. A chapter opening is
  // drawn once: its cap belongs to the first paragraph only.
  int y = top + previewPadding;
  const int textBottomLimit = top + height - labelReserved;
  for (int paragraph = 0; paragraph < (chapterOpening ? 1 : 2); paragraph++) {
    for (const auto& line : layout.lines) {
      if (y + lineH > textBottomLimit) return;
      line->render(renderer, fontId, textLeft, y);
      if (SETTINGS.readingGuidelinesEnabled) {
        renderer.fillRect(textLeft, y + line->guidelineOffset(renderer, fontId), textWidth, 1);
      }
      y += lineAdvance;
    }
    y += paragraphGap;
  }
}

}  // namespace textsettings
