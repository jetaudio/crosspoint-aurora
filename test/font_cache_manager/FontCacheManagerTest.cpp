#include <gtest/gtest.h>

#include <cstdlib>
#include <map>
#include <new>

#include "FontCacheManager.h"
#include "FontDecompressor.h"

namespace {

bool countHeapAllocations = false;
size_t heapAllocationCount = 0;

// TTF fonts are PSRAM-gated and stubbed out on the host (see stubs/TtfEpdFont.h);
// every manager gets an empty map for that slot.
const std::map<int, TtfEpdFont*> kNoTtfFonts;

}  // namespace

void* operator new(const size_t size) {
  if (countHeapAllocations) heapAllocationCount++;
  if (void* allocation = std::malloc(size)) return allocation;
  throw std::bad_alloc();
}

void operator delete(void* allocation) noexcept { std::free(allocation); }

void operator delete(void* allocation, size_t) noexcept { std::free(allocation); }

TEST(FontCacheManagerTest, PrewarmScopeMergesBuiltInStylesThatShareFontData) {
  EpdFontData regularData{reinterpret_cast<const void*>(1)};
  EpdFontData boldData{reinterpret_cast<const void*>(1)};
  const EpdFontFamily family(&regularData, &boldData, &regularData, nullptr);
  const std::map<int, EpdFontFamily> builtinFonts{{5, family}};
  FontDecompressor decompressor;
  FontCacheManager manager(builtinFonts, kNoTtfFonts);
  manager.setFontDecompressor(&decompressor);

  auto scope = manager.createPrewarmScope();
  manager.recordText("A", 5, EpdFontFamily::REGULAR);
  manager.recordText("B", 5, EpdFontFamily::BOLD);
  manager.recordText("C", 5, EpdFontFamily::ITALIC);
  scope.endScanAndPrewarm();

  ASSERT_EQ(2, decompressor.prewarmCallCount);
  const auto& first = decompressor.prewarmCalls[0];
  const auto& second = decompressor.prewarmCalls[1];
  const auto* regularCall = first.fontData == &regularData ? &first : &second;
  const auto* boldCall = first.fontData == &boldData ? &first : &second;
  EXPECT_STREQ("AC", regularCall->text);
  EXPECT_STREQ("B", boldCall->text);
}

TEST(FontCacheManagerTest, PrewarmScopePreservesUniqueMultibyteCodepoints) {
  EpdFontData regularData{reinterpret_cast<const void*>(1)};
  const EpdFontFamily family(&regularData, nullptr, nullptr, nullptr);
  const std::map<int, EpdFontFamily> builtinFonts{{7, family}};
  FontDecompressor decompressor;
  FontCacheManager manager(builtinFonts, kNoTtfFonts);
  manager.setFontDecompressor(&decompressor);

  auto scope = manager.createPrewarmScope();
  manager.recordText("\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80\xC3\xA9", 7, EpdFontFamily::REGULAR);
  scope.endScanAndPrewarm();

  ASSERT_EQ(1, decompressor.prewarmCallCount);
  EXPECT_STREQ("\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80", decompressor.prewarmCalls[0].text);
}

TEST(FontCacheManagerTest, PrewarmScanDoesNotAllocateHeapMemory) {
  EpdFontData regularData{reinterpret_cast<const void*>(1)};
  const EpdFontFamily family(&regularData, nullptr, nullptr, nullptr);
  const std::map<int, EpdFontFamily> builtinFonts{{7, family}};
  FontDecompressor decompressor;
  FontCacheManager manager(builtinFonts, kNoTtfFonts);
  manager.setFontDecompressor(&decompressor);

  heapAllocationCount = 0;
  countHeapAllocations = true;
  auto scope = manager.createPrewarmScope();
  manager.recordText("Repeated text: \xC3\xA9 \xE4\xB8\xAD \xF0\x9F\x98\x80", 7, EpdFontFamily::REGULAR);
  scope.endScanAndPrewarm();
  countHeapAllocations = false;

  EXPECT_EQ(0U, heapAllocationCount);
}

TEST(FontCacheManagerTest, ReleaseCallbackFiresOnReleaseSdFontCaches) {
  const std::map<int, EpdFontFamily> noBuiltinFonts;
  FontCacheManager manager(noBuiltinFonts, kNoTtfFonts);

  int callbackCallCount = 0;
  manager.setReleaseCallback([](void* ctx) { (*static_cast<int*>(ctx))++; }, &callbackCallCount);

  manager.releaseSdFontCaches();
  EXPECT_EQ(1, callbackCallCount);
}

TEST(FontCacheManagerTest, IdleLookaheadDefaultsToOneForNonTtfFonts) {
  const std::map<int, EpdFontFamily> noBuiltinFonts;
  FontCacheManager manager(noBuiltinFonts, kNoTtfFonts);

  EXPECT_EQ(1, manager.getIdleLookaheadPages(7));
}
