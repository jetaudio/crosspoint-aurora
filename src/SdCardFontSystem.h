#pragma once

#include <BoardConfig.h>
#include <Epub/blocks/TextBlock.h>
#include <HalStorage.h>  // HalFile (kept open for streamed TTFs)
#include <SdCardFontRegistry.h>
#include <VectorFontSupport.h>

#if CROSSPOINT_VECTOR_FONTS
#include <FontPsram.h>  // PsramVector for resident TTF bytes
#endif

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GfxRenderer;
class TtfEpdFont;

/// Facade that owns the SD card font registry, the loaded TrueType faces, and
/// the resolver logic. SD fonts are TrueType/OpenType only.
/// Hides implementation details behind a single begin() + ensureLoaded() API.
class SdCardFontSystem {
 public:
  // Constructor and destructor are out-of-line (defined in the .cpp where
  // TtfEpdFont is a complete type) so the std::unique_ptr<TtfEpdFont> member
  // can be constructed/destroyed with only a forward declaration visible here.
  SdCardFontSystem();
  ~SdCardFontSystem();
  SdCardFontSystem(const SdCardFontSystem&) = delete;
  SdCardFontSystem& operator=(const SdCardFontSystem&) = delete;
  /// Discover SD card fonts and load user's saved selection. Call once during setup.
  void begin(GfxRenderer& renderer);

  /// Ensure the correct SD font family is loaded for the current settings.
  /// Call before entering the reader or after settings change.
  /// Also re-discovers if the registry has been marked dirty (e.g. by web upload).
  void ensureLoaded(GfxRenderer& renderer);

  /// Resolve an SD card font ID from family name + reader point size.
  /// Returns 0 if not found. Used by CrossPointSettings::getReaderFontId().
  int resolveFontId(const char* familyName, uint8_t pointSize) const;

  /// Non-const access to the registry (for FontInstaller).
  SdCardFontRegistry& registry() { return registry_; }

  /// Families a drop cap can be drawn from: every installed family (for the
  /// settings UI).
  const SdCardFontRegistry& dropCapRegistry() const { return registry_; }

  /// Drop every loaded SD font before another route (web server, USB drive)
  /// can replace or delete the files they stream from. ensureLoaded() reloads.
  void releaseForStorage(GfxRenderer& renderer);

#if FREEINK_DEVICE_PICCO
  bool hasReaderTtf() const { return ttfFontId_ != 0; }
  void releaseForUsbDrive(GfxRenderer& renderer);
#endif

  /// Load a specific drop-cap family for live preview, ignoring the saved
  /// selection and the dropCapsEnabled toggle so the font-picker can show the
  /// glyphs even with drop caps off. Returns the font id (0 for empty/not found).
  /// Call ensureLoaded() afterwards to restore the real, toggle-aware state.
  int previewDropCap(GfxRenderer& renderer, const char* familyName) { return loadDropCapFamily(renderer, familyName); }

  /// Mark the registry as needing re-discovery.
  /// Thread-safe: can be called from the web server task.
  void markRegistryDirty() { registryDirty_.store(true, std::memory_order_release); }

  /// If the registry is dirty, re-scan the SD card now and clear the flag.
  /// Used by the web UI so uploaded/deleted fonts appear in the list
  /// without waiting for the reader activity to run ensureLoaded().
  void refreshIfDirty() {
    if (registryDirty_.exchange(false, std::memory_order_acquire)) {
      scanFonts();
      fontSourcesDirty_.store(true, std::memory_order_release);
    }
  }

 private:
  // Re-scan the card, noting whether the saved reader family could not be read.
  void scanFonts();
  bool readerUnavailable_ = false;

  // Keep the selected drop-cap face loaded in step with the reader's size
  // setting. The face is chosen by SETTINGS.dropCapFontName (independent of the
  // body-font selection) and loaded as its own TrueType face so the enlarged
  // chapter initial renders from a real large glyph instead of an integer-scaled
  // body glyph. No-op when drop caps are disabled or the font isn't on the card.
  void ensureDropCapLoaded(GfxRenderer& renderer);

  // Load the named drop-cap family at the drop-cap size and publish its id on
  // the renderer (0 when name is empty/not found).
  // Shared by ensureDropCapLoaded (toggle-aware) and previewDropCap (direct).
  int loadDropCapFamily(GfxRenderer& renderer, const char* familyName);

#if CROSSPOINT_VECTOR_FONTS
  // --- Vector (.ttf/.otf) font path (FreeInkFont via TtfEpdFont) -------------
  // Load/refresh the selected TTF family at the current reader size, register
  // it with the renderer, and track it so ensureSdCardFontReady() rebuilds its
  // glyph set per page. registryWasDirty forces a reload even if unchanged.
  void loadTtfFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, bool registryWasDirty);
  // Unregister + free the active TTF font (and its UI-size fallbacks), if any.
  void unloadTtf(GfxRenderer& renderer);
  // Register the loaded TTF at each built-in UI size as a script fallback, so UI
  // text (book titles, list rows, menus, status bar) in scripts the built-in
  // fonts lack renders in the chosen TTF.
  void setupTtfUiFallbacks(GfxRenderer& renderer);
  // Open one style source file (resident if small, streamed if large) into
  // ttfSources_[style]. Returns false on open/read failure.
  bool openTtfSource(uint8_t style, const std::string& path);
  // Register every present source with `font` (shared bytes / file handles).
  void addTtfSources(TtfEpdFont& font);
  // Point ttfSources_ at the family linked into the firmware, if there is one.
  void useEmbeddedSources();
  // Close/free all style sources.
  void freeTtfSources();
  // ReadFn for streamed sources: serves the PSRAM prefix cache first, SD after.
  static unsigned long prefixRead(void* ctx, unsigned long offset, unsigned char* buffer, unsigned long count);
#endif  // CROSSPOINT_VECTOR_FONTS

  // --- Sized variants of the reader font (CSS font-size, headings, drop caps) ---
  // Served to the renderer through FontVariantProvider. Variant ids derive from the
  // reader font id and point size, so ids cached in section files can be reloaded after
  // eviction or a reboot. Least recently used variants are evicted at the caps below.
  int resolveVariant(int fontId, float scale);
  bool loadVariant(int fontId);
  static int variantFontId(int readerFontId, uint8_t pointSize);

  uint32_t variantClock_ = 0;
  GfxRenderer* renderer_ = nullptr;

  SdCardFontRegistry registry_;
  std::atomic<bool> registryDirty_{false};
  // Set with registryDirty_ when the web UI re-scans first, so the next
  // ensureLoaded() still reopens the (possibly replaced) font files.
  std::atomic<bool> fontSourcesDirty_{false};

#if CROSSPOINT_VECTOR_FONTS
  // One style source file. SMALL files are read fully into `bytes` (resident,
  // PSRAM when present); LARGE files stream from `file` (kept open) so a multi-MB
  // file never sits in RAM. All faces (reader + UI sizes) share these sources.
  struct TtfSource {
    // Resident form: the whole file. Streamed form: a PSRAM prefix cache of the
    // file head (cmap/loca/hmtx) — empty when PSRAM couldn't fund it.
    freeink::font::PsramVector<uint8_t> bytes;
    HalFile file;  // open handle (streamed form)
    bool streamed = false;
    const uint8_t* flash = nullptr;  // family linked into the firmware: `size` bytes in mapped flash
    unsigned long size = 0;
    bool present = false;
  };

  // Active TTF font (at most one reader-size vector family loaded at a time).
  std::unique_ptr<TtfEpdFont> ttf_;
  // Up to 4 style sources: 0=regular (required), 1=bold, 2=italic, 3=bold-italic.
  TtfSource ttfSources_[4];
  // Drop-cap face: one streamed regular file, rendered at drop-cap size.
  int loadTtfDropCap(GfxRenderer& renderer, const char* name);
  HalFile dropCapTtfFile_;
  std::unique_ptr<TtfEpdFont> dropCapTtf_;
  std::string dropCapRequest_;
  int dropCapTtfId_ = 0;
  // Selected family that could not be read; ttf_ stands in for it.
  std::string ttfStandInFor_;
  std::string ttfFamily_;     // loaded vector family name ("" = none)
  int ttfFontId_ = 0;         // renderer font id for ttf_ (0 = none)
  uint8_t ttfPointSize_ = 0;  // size ttf_ was built at
  // UI-size TTF fallbacks (share ttfSources_); parallel to their renderer font ids.
  std::vector<std::unique_ptr<TtfEpdFont>> ttfUi_;
  std::vector<int> ttfUiIds_;

  // Reader-font faces at other sizes (share ttfSources_).
  struct TtfVariant {
    int fontId;
    uint32_t lastUse;
    std::unique_ptr<TtfEpdFont> font;
  };
  static constexpr size_t MAX_TTF_VARIANTS = TextBlock::MAX_WORD_FONTS + 2;
  std::vector<TtfVariant> ttfVariants_;
  bool loadTtfVariant(uint8_t pointSize, int fontId);
  void clearTtfVariants(GfxRenderer& renderer);
#endif  // CROSSPOINT_VECTOR_FONTS
};

// Global SD card font system instance (defined in main.cpp).
extern SdCardFontSystem sdFontSystem;
