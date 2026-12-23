// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78) for the "awc" decoder.
// crc32c(0, p, n) is the usual CRC-32C of the n bytes (initial value and final xor 0xFFFFFFFF); the result of one call
// can be passed as `crc` to the next, so a buffer may be checksummed in pieces. Uses the SSE4.2 instruction when the CPU
// has it (three interleaved lanes), a table (slice-by-8) otherwise. Thread-safe.
#pragma once
#include <cstddef>
#include <cstdint>

namespace arcthaw {
uint32_t awc_crc32c(uint32_t crc, const void* data, size_t n);
}  // namespace arcthaw
