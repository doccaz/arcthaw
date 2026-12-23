// Minimal raw LZMA1 decoder (no header; lc/lp/pb come from the FreeArc method string). Used for archive control blocks.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace arcthaw {
// Decodes `in` into exactly `out_size` bytes (an end marker is accepted). Throws std::runtime_error on corrupt data.
std::vector<uint8_t> lzma_raw_decode(const uint8_t* in, size_t in_size, size_t out_size, int lc, int lp, int pb);
}  // namespace arcthaw
