#include <HalStorage.h>
#include <SdCardFontRegistry.h>
#include <gtest/gtest.h>

#include <string>

namespace {
void addFont(const std::string& path) {
  const char bytes[12] = {'\x01', '\x90', '\0'};
  fake::add(path, std::string(bytes, sizeof(bytes)));
}

class EmbeddedFontRegistryTest : public ::testing::Test {
 protected:
  void SetUp() override { fake::reset(); }
  void TearDown() override { fake::reset(); }
  SdCardFontRegistry registry;
};

TEST_F(EmbeddedFontRegistryTest, ListedWithoutFontsOnTheCard) {
  ASSERT_TRUE(registry.discover());
  ASSERT_EQ(registry.getFamilyCount(), 1);
  const auto* family = registry.findFamily("Embedded");
  ASSERT_NE(family, nullptr);
  EXPECT_TRUE(family->embedded);
  EXPECT_TRUE(family->vector);
  EXPECT_TRUE(family->files.empty());
}

TEST_F(EmbeddedFontRegistryTest, KeepsTheListSortedAcrossScans) {
  addFont("/fonts/Zeta.ttf");
  addFont("/fonts/Alpha.ttf");

  for (int scan = 0; scan < 2; ++scan) {
    ASSERT_TRUE(registry.discover());
    ASSERT_EQ(registry.getFamilyCount(), 3);
    EXPECT_EQ(registry.getFamilies()[0].name, "Alpha");
    EXPECT_EQ(registry.getFamilies()[1].name, "Embedded");
    EXPECT_EQ(registry.getFamilies()[2].name, "Zeta");
  }
}

TEST_F(EmbeddedFontRegistryTest, FamilyOnTheCardReplacesIt) {
  addFont("/fonts/Embedded/Embedded-Regular.ttf");

  ASSERT_TRUE(registry.discover());
  ASSERT_EQ(registry.getFamilyCount(), 1);
  EXPECT_FALSE(registry.findFamily("Embedded")->embedded);
  EXPECT_EQ(registry.findFamily("Embedded")->files.size(), 1u);
}

TEST_F(EmbeddedFontRegistryTest, SurvivesTheFamilyCap) {
  for (int i = 0; i < SdCardFontRegistry::MAX_SD_FAMILIES; ++i) addFont("/fonts/A" + std::to_string(i) + ".ttf");

  ASSERT_TRUE(registry.discover());
  EXPECT_NE(registry.findFamily("Embedded"), nullptr);
}
}  // namespace
