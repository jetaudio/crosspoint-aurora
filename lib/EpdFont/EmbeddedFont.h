#pragma once

// A TrueType family linked into a private build by scripts/embed_font.py, which
// defines CROSSPOINT_EMBEDDED_FONT_FAMILY. Published builds do not have one.

#ifdef CROSSPOINT_EMBEDDED_FONT_FAMILY

#include <cstdint>

extern "C" {
extern const uint8_t embedded_font_0_start[];
extern const uint8_t embedded_font_0_end[];
extern const uint8_t embedded_font_1_start[];
extern const uint8_t embedded_font_1_end[];
extern const uint8_t embedded_font_2_start[];
extern const uint8_t embedded_font_2_end[];
extern const uint8_t embedded_font_3_start[];
extern const uint8_t embedded_font_3_end[];
}

namespace embeddedfont {

struct Face {
  const uint8_t* start;
  const uint8_t* end;
  uint32_t size() const { return static_cast<uint32_t>(end - start); }  // 0: style not supplied
};

// Indexed by TtfEpdFont style role. The bytes stay in mapped flash.
inline const Face FACES[4] = {{embedded_font_0_start, embedded_font_0_end},
                              {embedded_font_1_start, embedded_font_1_end},
                              {embedded_font_2_start, embedded_font_2_end},
                              {embedded_font_3_start, embedded_font_3_end}};

}  // namespace embeddedfont

#endif  // CROSSPOINT_EMBEDDED_FONT_FAMILY
