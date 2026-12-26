#include "SdCardFontSystem.h"

#include <EmbeddedFont.h>
#include <Fnv1a.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <TtfEpdFont.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

#include "CrossPointSettings.h"
#include "ReaderFontSizes.h"
#include "fontIds.h"

namespace {

#if FREEINK_DEVICE_PICCO
// Reader family used until the user picks one: linked into the firmware in
// private builds (EmbeddedFont.h), otherwise used when it is on the card.
constexpr char DEFAULT_READER_FAMILY[] = "Bookerly";
#endif

#if CROSSPOINT_VECTOR_FONTS
// Stable, non-zero renderer font id for a vector face. Page caches are keyed by
// it and store shaped glyph IDs, so it covers the files' content as well as the
// family name: another build of the same family must not reuse cached pages.
int computeTtfFontId(const char* familyName, const uint32_t contentKey, const uint8_t pointSize,
                     const bool uiFallback = false) {
  static constexpr char VERSION_SALT[] = "TTF-content-v1";
  const char* name = familyName ? familyName : "";
  uint32_t hash = fnv1a::hash(VERSION_SALT, sizeof(VERSION_SALT));
  hash = fnv1a::hash(name, strlen(name) + 1, hash);
  const uint8_t fields[] = {static_cast<uint8_t>(contentKey >> 24),
                            static_cast<uint8_t>(contentKey >> 16),
                            static_cast<uint8_t>(contentKey >> 8),
                            static_cast<uint8_t>(contentKey),
                            pointSize,
                            static_cast<uint8_t>(uiFallback)};
  hash = fnv1a::hash(fields, sizeof(fields), hash);
  const int id = static_cast<int>(hash);
  return id != 0 ? id : 1;
}
#endif  // CROSSPOINT_VECTOR_FONTS

}  // namespace

// Out-of-line ctor/dtor: TtfEpdFont is complete here, so unique_ptr<TtfEpdFont>
// can be constructed/destroyed. (Declared in the header where it is only
// forward-declared.)
SdCardFontSystem::SdCardFontSystem() = default;
SdCardFontSystem::~SdCardFontSystem() = default;

namespace {

// Point the reader font size at a size the given family actually ships, and
// persist the change so the settings UI and the loaded font never disagree.
// Guarded by the value-change check: a no-op snap must not write SPIFFS.
void snapFontPointSizeTo(const uint8_t availablePointSize) {
  if (availablePointSize == 0 || availablePointSize == SETTINGS.fontPointSize) return;
  LOG_DBG("SDFS", "Font size %u unavailable, snapping to %u", SETTINGS.fontPointSize, availablePointSize);
  SETTINGS.fontPointSize = availablePointSize;
  SETTINGS.saveToFile();
}

// Built-in UI fonts and their physical point sizes (at 150 DPI). Each is
// paired with a same-size SD fallback so UI text in scripts the built-ins lack
// (CJK, Greek, Cyrillic, ...) matches the surrounding Latin. See
// SdCardFontSystem::setupTtfUiFallbacks.
struct UiFontSize {
  int fontId;
  uint8_t pointSize;
};
constexpr UiFontSize kUiFontSizes[] = {
    {SMALL_FONT_ID, 8},
    {UI_10_FONT_ID, 10},
    {UI_12_FONT_ID, 12},
};

}  // namespace

void SdCardFontSystem::begin(GfxRenderer& renderer) {
#if FREEINK_DEVICE_PICCO
  // Give a blank card somewhere obvious to copy fonts to -- unless the fonts
  // already live in the hidden folder.
  if (Storage.ready() && !Storage.exists(SdCardFontRegistry::FONTS_DIR_VISIBLE) &&
      !Storage.exists(SdCardFontRegistry::FONTS_DIR_HIDDEN)) {
    Storage.mkdir(SdCardFontRegistry::FONTS_DIR_VISIBLE);
  }
#endif
  scanFonts();
  renderer_ = &renderer;
#if CROSSPOINT_VECTOR_FONTS
  ttfVariants_.reserve(MAX_TTF_VARIANTS);
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->setReleaseCallback(
        [](void* ctx) {
          auto* self = static_cast<SdCardFontSystem*>(ctx);
          if (self->renderer_) self->clearTtfVariants(*self->renderer_);
        },
        this);
  }
#endif
  FontVariantProvider provider;
  provider.ctx = this;
  provider.resolve = [](void* ctx, const int fontId, const float scale) {
    return static_cast<SdCardFontSystem*>(ctx)->resolveVariant(fontId, scale);
  };
  provider.load = [](void* ctx, const int fontId) { return static_cast<SdCardFontSystem*>(ctx)->loadVariant(fontId); };
  renderer.setFontVariantProvider(provider);

  // Register this system as the SD font ID resolver in settings.
  // Uses a static trampoline since CrossPointSettings stores a plain function pointer.
  SETTINGS.sdFontIdResolver = [](void* ctx, const char* familyName, uint8_t pointSize) -> int {
    return static_cast<SdCardFontSystem*>(ctx)->resolveFontId(familyName, pointSize);
  };
  SETTINGS.sdFontResolverCtx = this;

  ensureLoaded(renderer);
  LOG_DBG("SDFS", "SD font system ready (%d families discovered)", registry_.getFamilyCount());
}

void SdCardFontSystem::scanFonts() {
#if CROSSPOINT_VECTOR_FONTS
  SdCardFontRegistry::SavedFamilies saved{SETTINGS.sdFontFamilyName, SETTINGS.dropCapFontName, /*retain=*/true};
  registry_.discover(&saved);
  readerUnavailable_ = SETTINGS.sdFontFamilyName[0] != '\0' && saved.readerUnavailable;
#else
  registry_.discover();
#endif
}

void SdCardFontSystem::ensureDropCapLoaded(GfxRenderer& renderer) {
  // The drop-cap face is the user-selected family (SETTINGS.dropCapFontName),
  // independent of the reader font; without one, the reader family supplies it.
  // When drop caps are off, load nothing (id 0) and the reader integer-scales
  // the body glyph instead.
  const char* name = SETTINGS.dropCapsEnabled ? SETTINGS.dropCapFontName : "";
  if (SETTINGS.dropCapsEnabled && !registry_.findFamily(name)) name = SETTINGS.sdFontFamilyName;
  loadDropCapFamily(renderer, name);
}

int SdCardFontSystem::loadDropCapFamily(GfxRenderer& renderer, const char* name) {
#if CROSSPOINT_VECTOR_FONTS
  return loadTtfDropCap(renderer, name);
#else
  (void)name;
  renderer.setDropCapFontId(0);
  return 0;
#endif
}

void SdCardFontSystem::ensureLoaded(GfxRenderer& renderer) {
  // If the web server (or another task) installed/deleted fonts, re-discover.
  // Track whether we just re-discovered so we can force a reload below even
  // when the wanted family/size is unchanged — the file contents on disk may
  // have changed (e.g. user re-uploaded a new file).
  const bool registryWasDirty = registryDirty_.exchange(false, std::memory_order_acquire);
  if (registryWasDirty) {
    LOG_DBG("SDFS", "Registry dirty — re-discovering fonts");
    scanFonts();
  }
  const bool fontSourcesDirty = fontSourcesDirty_.exchange(false, std::memory_order_acquire) || registryWasDirty;

#if CROSSPOINT_VECTOR_FONTS
  // The drop-cap face keeps its own file open: drop it before the files change.
  if (fontSourcesDirty) loadTtfDropCap(renderer, "");
  ttfStandInFor_.clear();
  const auto* selected = registry_.findFamily(SETTINGS.sdFontFamilyName);
  if (selected) {
    loadTtfFamily(*selected, renderer, fontSourcesDirty);
  } else {
    unloadTtf(renderer);
  }
#if FREEINK_DEVICE_PICCO
  // The Picco has no built-in reader face: fall back to the default family, then
  // to any other installed one.
  if (!hasReaderTtf()) {
    const auto* preferred = registry_.findFamily(DEFAULT_READER_FAMILY);
    if (preferred && preferred != selected) loadTtfFamily(*preferred, renderer, false);
    for (const auto& family : registry_.getFamilies()) {
      if (hasReaderTtf()) break;
      if (&family != selected && &family != preferred) loadTtfFamily(family, renderer, false);
    }
    if (hasReaderTtf()) {
      // An installed family that could not be read may work next time: keep it selected.
      if (selected || readerUnavailable_) {
        ttfStandInFor_ = SETTINGS.sdFontFamilyName;
      } else {
        snprintf(SETTINGS.sdFontFamilyName, sizeof(SETTINGS.sdFontFamilyName), "%s", ttfFamily_.c_str());
      }
    }
  }
#else
  if (!selected) {
    if (SETTINGS.sdFontFamilyName[0] != '\0' && !readerUnavailable_) {
      LOG_DBG("SDFS", "SD font family not found: %s (clearing)", SETTINGS.sdFontFamilyName);
      SETTINGS.clearSdFontFamily();
    }
    // Back on a built-in family, which exists only at BUILTIN_READER_POINT_SIZES:
    // a size inherited from an SD family has to come back into that set.
    snapFontPointSizeTo(snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES),
                                               SETTINGS.fontPointSize));
  }
#endif
#else
  (void)fontSourcesDirty;
  if (SETTINGS.sdFontFamilyName[0] != '\0') SETTINGS.clearSdFontFamily();
#endif
  ensureDropCapLoaded(renderer);
}

int SdCardFontSystem::variantFontId(const int readerFontId, const uint8_t pointSize) {
  uint32_t hash = fnv1a::hash(&readerFontId, sizeof(readerFontId));
  hash = fnv1a::hash(&pointSize, 1, hash);
  hash ^= 0x56415200u;  // "VAR\0" salt keeps variants apart from reader and UI ids
  const int id = static_cast<int>(hash);
  return id != 0 ? id : 1;
}

int SdCardFontSystem::resolveVariant(const int fontId, const float scale) {
  if (const int builtin = builtinReaderFontVariant(fontId, scale); builtin != 0) {
    return renderer_->getFontMap().count(builtin) ? builtin : 0;
  }
#if CROSSPOINT_VECTOR_FONTS
  if (ttf_ && fontId == ttfFontId_) {
    // Vector faces render at any size.
    const int pointSize = std::clamp(static_cast<int>(ttfPointSize_ * scale + 0.5f), 6, 72);
    if (pointSize == ttfPointSize_) return fontId;
    const int id = variantFontId(fontId, static_cast<uint8_t>(pointSize));
    return loadTtfVariant(static_cast<uint8_t>(pointSize), id) ? id : 0;
  }
#endif
  return 0;
}

bool SdCardFontSystem::loadVariant(const int fontId) {
#if CROSSPOINT_VECTOR_FONTS
  if (ttf_) {
    for (int pointSize = 6; pointSize <= 72; ++pointSize) {
      if (variantFontId(ttfFontId_, static_cast<uint8_t>(pointSize)) == fontId) {
        return loadTtfVariant(static_cast<uint8_t>(pointSize), fontId);
      }
    }
    return false;
  }
#endif
  (void)fontId;
  return false;
}

int SdCardFontSystem::resolveFontId(const char* familyName, uint8_t /*pointSize*/) const {
#if CROSSPOINT_VECTOR_FONTS
  // Exactly one reader-size face is loaded, already at SETTINGS.fontPointSize,
  // so the size argument is implicit. ensureLoaded() must have run for the
  // current settings first.
  if (ttfFontId_ != 0 && familyName && (ttfFamily_ == familyName || ttfStandInFor_ == familyName)) return ttfFontId_;
#else
  (void)familyName;
#endif
  return 0;
}

void SdCardFontSystem::releaseForStorage(GfxRenderer& renderer) {
#if CROSSPOINT_VECTOR_FONTS
  loadTtfDropCap(renderer, "");
  unloadTtf(renderer);
#else
  (void)renderer;
#endif
}

#if CROSSPOINT_VECTOR_FONTS

#if FREEINK_DEVICE_PICCO
void SdCardFontSystem::releaseForUsbDrive(GfxRenderer& renderer) {
  loadTtfDropCap(renderer, "");
  unloadTtf(renderer);
}
#endif

int SdCardFontSystem::loadTtfDropCap(GfxRenderer& renderer, const char* name) {
  if (name && !ttfStandInFor_.empty() && ttfStandInFor_ == name) name = ttfFamily_.c_str();
  const auto* family = name && name[0] != '\0' ? registry_.findFamily(name) : nullptr;
  const uint8_t lines = SETTINGS.getDropCapLines();
  // The face fills the spanned lines at 100%; the user's own size setting scales it from
  // there, up to the point size where a glyph would outgrow what a cache entry can describe.
  static constexpr uint16_t MAX_ENLARGED_POINT_SIZE = 144;
  const uint8_t percent = std::clamp(SETTINGS.dropCapFontScale, CrossPointSettings::DROP_CAP_FONT_SCALE_MIN,
                                     CrossPointSettings::DROP_CAP_FONT_SCALE_MAX);
  const uint16_t basePointSize = static_cast<uint16_t>(SETTINGS.fontPointSize * lines);
  uint16_t pointSize = static_cast<uint16_t>((basePointSize * percent + 50) / 100);
  if (percent > 100) pointSize = std::min(pointSize, std::max(basePointSize, MAX_ENLARGED_POINT_SIZE));
  std::string request;
  if (family) {
    request = family->name + "\001dropcap";
    request.push_back(static_cast<char>(lines));
    request.push_back(static_cast<char>(percent));
    request.push_back(static_cast<char>(SETTINGS.fontPointSize));
  }
  if (family && dropCapTtfId_ != 0 && request == dropCapRequest_) {
    renderer.setDropCapFontId(dropCapTtfId_);
    return dropCapTtfId_;
  }

  if (dropCapTtfId_ != 0) {
    renderer.unregisterTtfFont(dropCapTtfId_);
    renderer.removeFont(dropCapTtfId_);
    dropCapTtf_.reset();
    dropCapTtfFile_.close();
    dropCapTtfId_ = 0;
    dropCapRequest_.clear();
  }
  renderer.setDropCapFontId(0);
  if (!family) return 0;

  // Keep one source open for the decorative capitals. Use the regular face;
  // the same FreeType renderer as the body produces outlines at drop-cap size.
  if (!family->embedded) {
    const auto* regular = family->findFile(/*size=*/0, /*style=*/0);  // vector files are size-free
    char path[SdCardFontFamilyInfo::PATH_BUFFER_SIZE];
    if (!regular || !family->filePath(*regular, path, sizeof(path))) return 0;
    dropCapTtfFile_ = Storage.open(path);
    if (!dropCapTtfFile_) return 0;
  }
  auto font = makeUniqueNoThrow<TtfEpdFont>();
  if (font) {
    if (family->embedded) {
#ifdef CROSSPOINT_EMBEDDED_FONT_FAMILY
      font->addResidentSource(0, embeddedfont::FACES[0].start, embeddedfont::FACES[0].size());
#endif
    } else {
      font->addStreamSource(0, &SdCardFontRegistry::halFileRead, &dropCapTtfFile_, dropCapTtfFile_.size());
    }
    // Room for every initial a book is likely to open a chapter with. A framed
    // initial fills its em square, so one glyph costs up to ppem^2 / 4 bytes (2-bit);
    // a flat 24 KB held only a handful, and the ninth distinct letter came out as
    // the missing-glyph box. The arena grows on demand, so this is a ceiling.
    const uint32_t ppem = (static_cast<uint32_t>(pointSize) * 150u + 71u) / 72u;
    const size_t glyphBytes = (static_cast<size_t>(ppem) * ppem + 3) / 4;
    constexpr size_t kCapGlyphs = 96;
    const size_t cacheBytes = std::clamp<size_t>(glyphBytes * kCapGlyphs, 96 * 1024, 1024 * 1024);
    if (font->load(pointSize, true, cacheBytes, kCapGlyphs)) {
      const int id = computeTtfFontId(request.c_str(), font->contentKey(), SETTINGS.fontPointSize);
      renderer.insertFont(id, font->family());
      renderer.registerTtfFont(id, font.get());
      renderer.setDropCapFontId(id);
      dropCapTtf_ = std::move(font);
      dropCapRequest_ = std::move(request);
      dropCapTtfId_ = id;
      return id;
    }
  }
  font.reset();
  dropCapTtfFile_.close();
  return 0;
}

void SdCardFontSystem::freeTtfSources() {
  for (auto& s : ttfSources_) {
    s.bytes.clear();
    freeink::font::PsramVector<uint8_t>().swap(s.bytes);  // actually release
    if (s.file) s.file.close();
    s.streamed = false;
    s.flash = nullptr;
    s.size = 0;
    s.present = false;
  }
}

bool SdCardFontSystem::loadTtfVariant(const uint8_t pointSize, const int fontId) {
  if (!ttf_) return false;
  for (auto& variant : ttfVariants_) {
    if (variant.fontId == fontId) {
      variant.lastUse = ++variantClock_;
      return true;
    }
  }
  if (ttfVariants_.size() >= MAX_TTF_VARIANTS) {
    const auto oldest = std::min_element(ttfVariants_.begin(), ttfVariants_.end(),
                                         [](const auto& a, const auto& b) { return a.lastUse < b.lastUse; });
    renderer_->unregisterTtfFont(oldest->fontId);
    renderer_->removeFont(oldest->fontId);
    ttfVariants_.erase(oldest);
  }
  auto font = makeUniqueNoThrow<TtfEpdFont>();
  if (!font) {
    LOG_ERR("SDFS", "OOM: TtfEpdFont variant @%upt", pointSize);
    return false;
  }
  // Variants carry headings and inline runs, sharing ttf_'s FreeType faces.
  if (!font->loadVariantOf(*ttf_, pointSize, /*twoBit=*/true, /*glyphCacheBytes=*/64 * 1024, /*maxGlyphs=*/512))
    return false;
  font->build(" ");
  renderer_->insertFont(fontId, font->family());
  renderer_->registerTtfFont(fontId, font.get());
  ttfVariants_.push_back({fontId, ++variantClock_, std::move(font)});
  return true;
}

void SdCardFontSystem::clearTtfVariants(GfxRenderer& renderer) {
  for (const auto& variant : ttfVariants_) {
    renderer.unregisterTtfFont(variant.fontId);
    renderer.removeFont(variant.fontId);
  }
  ttfVariants_.clear();
}

void SdCardFontSystem::unloadTtf(GfxRenderer& renderer) {
  clearTtfVariants(renderer);  // they borrow ttfSources_
  if (ttfFamily_.empty() && ttfFontId_ == 0 && ttfUiIds_.empty()) return;
  // UI-size fallbacks first (they borrow ttfSources_).
  for (const int id : ttfUiIds_) {
    renderer.unregisterTtfFont(id);
    renderer.removeFont(id);
  }
  ttfUiIds_.clear();
  ttfUi_.clear();
  renderer.clearFallbackFonts();
  if (ttfFontId_ != 0) {
    renderer.unregisterTtfFont(ttfFontId_);
    renderer.removeFont(ttfFontId_);  // drop from the renderer's fontMap
  }
  ttf_.reset();  // frees the FT faces first (they read ttfSources_)
  freeTtfSources();
  ttfFamily_.clear();
  ttfFontId_ = 0;
  ttfPointSize_ = 0;
}

bool SdCardFontSystem::openTtfSource(const uint8_t style, const std::string& path) {
  if (style >= 4) return false;
  HalFile f = Storage.open(path.c_str());
  if (!f) {
    LOG_ERR("SDFS", "Failed to open TTF: %s", path.c_str());
    return false;
  }
  const size_t len = f.size();
  if (len == 0) {
    LOG_ERR("SDFS", "Empty TTF: %s", path.c_str());
    f.close();
    return false;
  }
  TtfSource& s = ttfSources_[style];
  s.file = std::move(f);  // kept open; prefixRead() reads it on demand
  s.streamed = true;
  // Cache the file's head in PSRAM: an sfnt's per-glyph-fault tables (cmap,
  // loca, hmtx) sit before the multi-MB glyf table, so serving the first
  // 1 MB from RAM turns each glyph fault's 4-6 scattered SD seeks into one
  // glyf read. Gated per source so a small-PSRAM board takes what fits.
  const size_t kStreamPrefix = BoardConfig::isPicco() ? 64 * 1024 : 1024 * 1024;
  const size_t prefix = len < kStreamPrefix ? len : kStreamPrefix;
  if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > prefix + 256 * 1024) {
    s.bytes.resize(prefix);
    if (s.file.seek(0) && static_cast<size_t>(s.file.read(s.bytes.data(), prefix)) == prefix) {
      LOG_DBG("SDFS", "Cached %u KB TTF prefix in PSRAM", static_cast<unsigned>(prefix / 1024));
    } else {
      s.bytes.clear();  // fall back to pure streaming
    }
  }
  LOG_DBG("SDFS", "Streaming TTF %s (%u KB) from SD", path.c_str(), static_cast<unsigned>(len / 1024));
  s.size = static_cast<unsigned long>(len);
  s.present = true;
  return true;
}

// Streamed-source read: serve from the PSRAM prefix cache when the range is
// there, hit SD only for the tail (glyf outlines). A read straddling the
// boundary splits across both.
unsigned long SdCardFontSystem::prefixRead(void* ctx, const unsigned long offset, unsigned char* buffer,
                                           const unsigned long count) {
  auto* s = static_cast<TtfSource*>(ctx);
  const unsigned long cached = s->bytes.size();
  if (offset < cached) {
    const unsigned long fromCache = (offset + count <= cached) ? count : cached - offset;
    if (count == 0) return 0;  // seek probe
    memcpy(buffer, s->bytes.data() + offset, fromCache);
    if (fromCache == count) return count;
    return fromCache +
           SdCardFontRegistry::halFileRead(&s->file, offset + fromCache, buffer + fromCache, count - fromCache);
  }
  return SdCardFontRegistry::halFileRead(&s->file, offset, buffer, count);
}

void SdCardFontSystem::useEmbeddedSources() {
#ifdef CROSSPOINT_EMBEDDED_FONT_FAMILY
  for (uint8_t style = 0; style < 4; ++style) {
    const auto& face = embeddedfont::FACES[style];
    ttfSources_[style].flash = face.start;
    ttfSources_[style].size = face.size();
    ttfSources_[style].present = face.size() != 0;
  }
#endif
}

void SdCardFontSystem::addTtfSources(TtfEpdFont& font) {
  for (uint8_t st = 0; st < 4; ++st) {
    TtfSource& s = ttfSources_[st];
    if (!s.present) continue;
    if (s.flash) {
      font.addResidentSource(st, s.flash, static_cast<uint32_t>(s.size));
    } else if (s.streamed) {
      font.addStreamSource(st, &SdCardFontSystem::prefixRead, &s, s.size);
    } else {
      font.addResidentSource(st, s.bytes.data(), static_cast<uint32_t>(s.bytes.size()));
    }
  }
}

void SdCardFontSystem::setupTtfUiFallbacks(GfxRenderer& renderer) {
  if (!ttf_ || ttfFamily_.empty()) return;

  const uint32_t contentKey = ttf_->contentKey();
  // Small caches: UI strings (titles/rows) are short. Each UI family is a sized
  // variant of ttf_, sharing its FreeType faces without parsing font files or
  // allocating separate FT_Face objects in DRAM.
  static constexpr size_t kUiFallbackMinInternalHeap = 24 * 1024;
  for (const auto& ui : kUiFontSizes) {
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) == 0) {
      const size_t internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      if (internalFree < kUiFallbackMinInternalHeap) {
        LOG_DBG("SDFS", "Skipping TTF UI fallback @%upt (%u KB internal free)", ui.pointSize,
                static_cast<unsigned>(internalFree / 1024));
        continue;
      }
    }
    auto f = makeUniqueNoThrow<TtfEpdFont>();
    if (!f) {
      LOG_ERR("SDFS", "OOM: TtfEpdFont for UI fallback @%upt", ui.pointSize);
      continue;  // built-in bitmap UI fonts keep covering this size
    }
    const bool ok =
        f->loadVariantOf(*ttf_, ui.pointSize, /*twoBit=*/true, /*glyphCacheBytes=*/16 * 1024, /*maxGlyphs=*/384);
    if (!ok) continue;
    LOG_DBG("SDFS", "TTF UI fallback @%upt loaded (heap free %u)", ui.pointSize, (unsigned)ESP.getFreeHeap());
    // Separate reader and UI identities even when their point sizes match.
    const int id = computeTtfFontId(ttfFamily_.c_str(), contentKey, ui.pointSize, /*uiFallback=*/true);
    renderer.insertFont(id, f->family());
    renderer.registerTtfFont(id, f.get());
    renderer.setFallbackFont(ui.fontId, id);
    ttfUiIds_.push_back(id);
    ttfUi_.push_back(std::move(f));
  }
}

void SdCardFontSystem::loadTtfFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                     const bool registryWasDirty) {
  // Keep sizes inherited from other families within the selectable vector range.
  snapFontPointSizeTo(
      snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES), SETTINGS.fontPointSize));
  const uint8_t size = SETTINGS.fontPointSize;

  // Already loaded, same family + size, and disk unchanged → nothing to do.
  if (!registryWasDirty && ttf_ && ttfFamily_ == family.name && ttfPointSize_ == size) return;

  // Reader-face glyph-cache budget (used by both the resize fast path and the
  // full load below): the default 32 KB holds ~90 CJK glyphs, but a CJK page
  // uses 300+, so the cache flush-cycles mid-page and every page turn
  // re-rasterizes the whole page through streamed SD reads (multi-second
  // turns). The arenas are PSRAM-backed (FontPsram); 1 MB / 4096 glyphs holds
  // a whole Japanese novel's working set (~3000 unique kanji+kana at ~350 B
  // each), so the flush-everything ceiling is never hit and warm page turns
  // are pure cache hits. Without PSRAM keep the internal-DRAM-safe default.
  const bool havePsram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > 0;
  const size_t cacheBytes = havePsram ? (BoardConfig::isPicco() ? 256 * 1024 : 1024 * 1024) : 32 * 1024;
  const uint16_t maxGlyphs = havePsram ? (BoardConfig::isPicco() ? 1024 : 4096) : 768;

  // Same family, only the reader size changed (size preview): the open style
  // sources and the size-independent UI fallbacks don't need rebuilding — just
  // re-drive the reader face at the new size, reusing the already-open files
  // instead of reopening all four and rebuilding every UI fallback.
  if (!registryWasDirty && ttf_ && ttfFamily_ == family.name) {
    clearTtfVariants(renderer);  // their ids derive from the old reader size
    renderer.unregisterTtfFont(ttfFontId_);
    renderer.removeFont(ttfFontId_);
    if (ttf_->load(size, /*twoBit=*/true, cacheBytes, maxGlyphs)) {
      ttf_->build(" ");
      ttfFontId_ = computeTtfFontId(family.name.c_str(), ttf_->contentKey(), size);
      renderer.insertFont(ttfFontId_, ttf_->family());
      renderer.registerTtfFont(ttfFontId_, ttf_.get());
      ttfPointSize_ = size;
      return;
    }
    // Resize failed: fall through to a clean full reload.
  }

  unloadTtf(renderer);

  if (family.embedded) {
    useEmbeddedSources();
  } else if (family.files.empty()) {
    LOG_ERR("SDFS", "Vector family %s has no file", family.name.c_str());
    SETTINGS.clearSdFontFamily();
    return;
  }

  // Open each style source the family ships (0=regular, 1=bold, 2=italic,
  // 3=bold-italic). A single-file family (loose .ttf, or a folder with one file)
  // supplies only regular; TtfEpdFont then derives bold/italic from the wght axis
  // or an oblique shear. Extra files upgrade those styles to the real designs.
  char path[SdCardFontFamilyInfo::PATH_BUFFER_SIZE];
  for (const auto& file : family.files) {
    const uint8_t role = file.style < 4 ? file.style : 0;
    if (ttfSources_[role].present) continue;  // registry already deduped by role
    if (!family.filePath(file, path, sizeof(path))) {
      LOG_ERR("SDFS", "Vector font path too long in family %s", family.name.c_str());
      continue;
    }
    openTtfSource(role, path);
  }
  if (!ttfSources_[0].present) {
    // Possibly a transient SD read failure: keep the user's selection so the
    // next ensureLoaded() retries; this session falls back to the built-in.
    LOG_ERR("SDFS", "Vector family %s: regular file failed to open (keeping selection)", family.name.c_str());
    freeTtfSources();
    return;
  }

  ttf_ = makeUniqueNoThrow<TtfEpdFont>();
  if (!ttf_) {
    // Transient OOM: keep the user's selection (unlike a parse failure) so the
    // next ensureLoaded() can retry once heap pressure passes.
    LOG_ERR("SDFS", "OOM: TtfEpdFont for %s", family.name.c_str());
    freeTtfSources();
    return;
  }
  addTtfSources(*ttf_);
  const bool ok = ttf_->load(size, /*twoBit=*/true, cacheBytes, maxGlyphs);
  if (!ok) {
    // init failure is ambiguous (corrupt font vs. transient OOM inside
    // FreeType): keep the selection and retry next ensureLoaded() rather than
    // silently reverting the user to the built-in font. A genuinely broken
    // font costs one failed load per reader entry, visible in the log.
    LOG_ERR("SDFS", "FreeInkFont could not parse %s (keeping selection)", family.name.c_str());
    ttf_.reset();
    freeTtfSources();
    return;
  }
  // Seed the regular face's glyph cache; other styles + glyphs fault on demand.
  ttf_->build(" ");

  ttfFontId_ = computeTtfFontId(family.name.c_str(), ttf_->contentKey(), size);
  renderer.insertFont(ttfFontId_, ttf_->family());
  renderer.registerTtfFont(ttfFontId_, ttf_.get());
  ttfFamily_ = family.name;
  ttfPointSize_ = size;
  LOG_DBG("SDFS", "Reader TTF face loaded (heap free %u, max block %u)", (unsigned)ESP.getFreeHeap(),
          (unsigned)ESP.getMaxAllocHeap());
  setupTtfUiFallbacks(renderer);  // CJK/script UI fallback at the built-in UI sizes
  LOG_DBG("SDFS", "Loaded TTF font: %s @ %upt (id %d)", family.name.c_str(), size, ttfFontId_);
}

#endif  // CROSSPOINT_VECTOR_FONTS
