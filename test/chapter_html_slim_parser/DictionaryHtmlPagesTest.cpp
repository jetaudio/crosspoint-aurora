#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <gtest/gtest.h>

#include "src/util/DictHtmlPages.h"
#include "test/ScopedTempDir.h"

namespace {

class DictionaryHtmlPagesTest : public ::testing::Test {
 protected:
  ScopedTempDir tempDir;
  GfxRenderer renderer;
  std::vector<std::unique_ptr<Page>> pages;

  void SetUp() override {
    ESP = {};
    renderer.sdFont = true;
    Storage.dictionaryTempPath = (tempDir.path() / "dicthtml.tmp").string();
  }
  void TearDown() override {
    Storage.dictionaryTempPath.clear();
    ESP = {};
  }

  void expectEarlyStop(uint32_t freeHeap, uint32_t maxAllocHeap) {
    std::string definition;
    for (int i = 0; i < 100; ++i) definition += "<p>one two three four five six seven eight</p>";
    ASSERT_TRUE(buildDictionaryHtmlPages(renderer, definition.substr(0, definition.size() / 10), 160, 16, pages));
    const size_t tenParagraphs = renderer.measurements;
    pages.clear();
    renderer.measurements = 0;
    // The heap runs low while the first paragraph is being laid out.
    renderer.onMeasure = [=] {
      ESP.freeHeap = freeHeap;
      ESP.maxAllocHeap = maxAllocHeap;
    };
    EXPECT_FALSE(buildDictionaryHtmlPages(renderer, definition, 160, 16, pages));
    EXPECT_TRUE(pages.empty());
    EXPECT_LT(renderer.measurements, tenParagraphs);
    EXPECT_FALSE(Storage.exists(Storage.dictionaryTempPath.c_str()));
  }
};

TEST_F(DictionaryHtmlPagesTest, SmallDefinitionKeepsStyledPages) {
  ASSERT_TRUE(buildDictionaryHtmlPages(renderer, "<p>one <b>two</b> three</p>", 160, 64, pages));
  ASSERT_EQ(pages.size(), 1u);
  EXPECT_FALSE(pages.front()->elements.empty());
  EXPECT_FALSE(Storage.exists(Storage.dictionaryTempPath.c_str()));
}

TEST_F(DictionaryHtmlPagesTest, LowHeadroomStopsLayoutEarly) { expectEarlyStop(30 * 1024, UINT32_MAX); }

TEST_F(DictionaryHtmlPagesTest, FragmentationStopsLayoutEarly) { expectEarlyStop(UINT32_MAX, 24 * 1024); }

TEST_F(DictionaryHtmlPagesTest, LowEntryHeapAvoidsStartingParser) {
  ESP.freeHeap = 60 * 1024;
  EXPECT_FALSE(buildDictionaryHtmlPages(renderer, "<p>one two three</p>", 160, 16, pages));
  EXPECT_TRUE(pages.empty());
  EXPECT_EQ(renderer.measurements, 0u);
}

TEST_F(DictionaryHtmlPagesTest, PageCountLimitAlsoStopsParsing) {
  std::string definition;
  for (int i = 0; i < 100; ++i) definition += "<p>one two three four five six seven eight</p>";
  EXPECT_FALSE(buildDictionaryHtmlPages(renderer, definition, 160, 16, pages));
  EXPECT_TRUE(pages.empty());
  EXPECT_GT(renderer.measurements, 0u);
  EXPECT_FALSE(Storage.exists(Storage.dictionaryTempPath.c_str()));
}

}  // namespace
