// Constant tables of the bink stream format (generated from the format's data files; do not edit by hand).
// AC and motion tables: {len, code}; a code is written with put(len, code), least significant bit first.
#pragma once
#include <cstdint>

namespace arcthaw {
namespace bink_tab {

struct Code { uint8_t len; uint16_t code; };

// index 0 = seven-run marker, 1+s = skip s zeros (s = 0..10), 12 = long skip escape, 13 = end of block
constexpr Code kAcCodesHi[14] = {
    {6, 26}, {1, 1}, {3, 4}, {4, 0}, {4, 8}, {5, 2}, {7, 50}, {5, 10}, {6, 18}, {7, 58}, {8, 122}, {8, 250}, {7, 114}, {3, 6}
};

// index 0 = seven-run marker, 1+s = skip s zeros (s = 0..10), 12 = long skip escape, 13 = end of block
constexpr Code kAcCodesLo[14] = {
    {5, 28}, {1, 1}, {3, 0}, {4, 4}, {9, 44}, {9, 108}, {7, 12}, {7, 76}, {9, 172}, {8, 236}, {9, 300}, {9, 364}, {9, 428}, {2, 2}
};

// AC magnitude a < 4: put(a, kAcSmall[a])
constexpr uint8_t kAcSmall[4] = {0, 0, 1, 3};

// motion vector component v = -7..7 at index v + 7
constexpr Code kMvCodes[15] = {
    {7, 104}, {7, 72}, {7, 40}, {7, 8}, {5, 20}, {5, 4}, {3, 2}, {1, 1}, {3, 6}, {5, 12}, {5, 28}, {7, 24}, {7, 56}, {7, 88}, {7, 120}
};

// chroma pattern map, indexed by (chroma_state & 15)
constexpr uint8_t kChromaMap[16] = {0, 0, 0, 15, 0, 15, 15, 15, 0, 15, 15, 15, 15, 15, 15, 15};

constexpr uint64_t kTableCells = 0x2A24930;
constexpr uint64_t kTableBytes = 0x5449260;

}  // namespace bink_tab
}  // namespace arcthaw
