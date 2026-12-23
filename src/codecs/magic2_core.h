// Segment-level decoder of the magic2 codec (control block parser and command decoder). Internal header.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "magic2_models.h"

namespace arcthaw {
namespace m2 {

constexpr size_t kPrefix = 131072;   // zero bytes before output position 0
constexpr size_t kSlack = 64;        // bytes of slack after the last output byte (wide copies)
constexpr uint64_t kSegmentSize = uint64_t(1) << 29;   // output size of every segment but the last

struct Cmd {
    uint32_t rawlen;
    uint32_t complen;
    uint32_t aux;
    uint8_t op;
};

// Parsed control block (block A).
struct Control {
    std::vector<Cmd> cmds;
    uint64_t total = 0;      // sum of rawlen, <= 2^29
    uint64_t comp_sum = 0;   // sum of complen
};

// Parses block A completely (spec 6). Throws Fail on any error.
void parse_control(const uint8_t* A, size_t lenA, Control& out);

// Decodes all commands into the window `W` (position 0 of the segment). W[-kPrefix .. -1] must be readable and zero,
// W[0 .. total + kSlack) writable. `m` must be freshly reset (models_reset). Requires ctl.comp_sum == lenB.
// `cancel` (optional) is polled regularly; when set the decode stops with a Fail. Throws Fail on any error.
void decode_commands(const Control& ctl, const uint8_t* B, size_t lenB, uint8_t* W, Models& m,
                     const std::atomic<bool>* cancel);

}  // namespace m2
}  // namespace arcthaw
