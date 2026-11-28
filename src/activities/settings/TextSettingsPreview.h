#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "components/themes/BaseTheme.h"

class GfxRenderer;
class TextBlock;

namespace textsettings {

// Settings + geometry that determine the laid-out lines; used to invalidate the cache.
struct PreviewKey {
  int fontId = -1;
  int fontPointSize = -1;
  int screenMargin = -1;
  int textWidth = -1;
  float lineCompression = -1.0f;
  uint8_t alignment = 0xFF;
  bool extraParagraphSpacing = false;
  uint8_t paragraphIndentSpaces = 2;
  int8_t characterSpacing = 0;
  uint8_t wordSpacingPercent = 100;
  bool focusReading = false;
  bool hyphenation = false;
  // Chapter-opening treatment, when the preview shows one.
  bool dropCap = false;
  int dropCapFontId = 0;
  uint8_t dropCapLines = 0;
  bool smallCaps = false;
  bool operator==(const PreviewKey&) const = default;
};

// Cached engine preview lines + the key that produced them
struct PreviewLayout {
  PreviewLayout();
  ~PreviewLayout();

  std::vector<std::unique_ptr<TextBlock>> lines;
  PreviewKey key;
};

// Draws the sample-text pane via the reader engine, reusing layout across redraws.
// The caption is borrowed for this draw; only the sample layout is cached.
// With chapterOpening the sample is set as a chapter's first paragraph: its
// initial becomes a drop cap, drawn from the renderer's drop-cap face when one
// is loaded and from the enlarged body glyph otherwise, exactly as the reader does.
void renderPreview(const GfxRenderer& renderer, PreviewLayout& layout, int previewPadding, int labelGap, Rect bounds,
                   const char* caption, bool chapterOpening = false);

}  // namespace textsettings
