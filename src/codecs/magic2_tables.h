// Constant tables of the "magic2" stream decoder (see docs/specs/magic2.md).
// Internal header of the magic2 codec; not part of its public interface.
#pragma once
#include <cstdint>

namespace arcthaw {
namespace m2 {

// COST[i] ~ 4096 * (13 - log2(i)), the cost estimate of the adaptive expert choice (spec 8.1). Defined in
// magic2_cost.cpp (generated from the constant data file of the format).
extern const uint16_t kCost[8192];

// State transition tables of the 16-state history machine (spec 7.1).
constexpr uint8_t kStateAfterLiteral[16] = {0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 7, 8, 0};
constexpr uint8_t kStateAfterNew[16] = {10, 10, 10, 10, 10, 10, 10, 10, 10, 10, 13, 13, 13, 13, 13, 10};
constexpr uint8_t kStateAfterRep[16] = {11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 14, 14, 14, 14, 14, 11};
constexpr uint8_t kStateAfterShortRep[16] = {12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 14, 14, 14, 14, 14, 12};
constexpr uint8_t kStateAfterWord = 15;

// Control block op alphabet (spec 6.3): symbol 0..14 -> op.
constexpr uint8_t kOpMap[15] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x0C, 0x0D, 0x0E, 0x0F, 0x3F, 0x3E};

// Number coder buckets (spec 7.6).
constexpr uint8_t kNumBits[16] = {3, 3, 3, 3, 3, 4, 4, 4, 5, 5, 6, 7, 8, 9, 10, 11};
constexpr uint16_t kNumBase[16] = {0, 8, 16, 24, 32, 40, 56, 72, 88, 120, 152, 216, 344, 600, 1112, 2136};

// Distance coder buckets (spec 7.7).
constexpr uint8_t kDistBits[31] = {5, 5, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
                                   5, 6, 7, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30};
constexpr uint32_t kDistBase[31] = {0,        32,        64,        96,        160,       288,       544,       1056,
                                    2080,     4128,      8224,      16416,     32800,     65568,     131104,    262176,
                                    524320,   524352,    524416,    524544,    1048832,   2097408,   4194560,   8388864,
                                    16777472, 33554688,  67109120,  134217984, 268435712, 536871168, 1073742080u};

// Pixel residual buckets (spec 8.5).
constexpr uint8_t kResBits[16] = {0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6};
constexpr uint16_t kResBase[16] = {0, 1, 2, 3, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193};

// Distance-list index of the rep match kinds (spec 7.5).
constexpr uint8_t kRepDirect[6] = {0, 1, 2, 3, 17, 18};                                  // kinds 4..9
constexpr uint8_t kRepCoded[16] = {4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 19, 20, 21};   // kind 10

// Word type of a class (spec 4.3); 0xFF = no typed word. Word sizes in bytes by type.
constexpr uint8_t kNoWord = 0xFF;
constexpr uint8_t kWordBytes[9] = {2, 6, 4, 4, 8, 1, 2, 3, 4};

// BC1 green rank tables (spec 8.3): rank of palette entries 0..3 by ascending green.
constexpr uint8_t kRank4Gt_Lt[4] = {0, 3, 1, 2};   // c0 > c1, g0 < g1
constexpr uint8_t kRank4Gt_Ge[4] = {3, 0, 2, 1};   // c0 > c1, g0 >= g1
constexpr uint8_t kRank4Le_Lt[4] = {1, 3, 2, 0};   // c0 <= c1, g0 < g1
constexpr uint8_t kRank4Le_Ge[4] = {3, 1, 2, 0};   // c0 <= c1, g0 >= g1

// BC3 alpha palette (spec 8.6) and ranks (spec 8.7).
constexpr uint8_t kAlphaRank8[8] = {7, 0, 6, 5, 4, 3, 2, 1};   // a0 > a1
constexpr uint8_t kAlphaRank6[8] = {1, 6, 2, 3, 4, 5, 0, 7};   // a0 <= a1

constexpr unsigned kClasses = 65;   // classes 0..64

}  // namespace m2
}  // namespace arcthaw
