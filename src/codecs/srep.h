// Decoder for the "srep" long-range-repeat stage, stream format version 3 (see docs/specs/srep.md).
// Streaming: output is written block by block; only the current block and a store of source bytes whose
// destinations are still in the future are kept in memory.
#pragma once
#include <cstddef>
#include <functional>
#include <string>

namespace arcthaw {
// Returns true on success; on failure returns false and sets *err. On failure, all output produced before
// the failure (complete blocks) has already been passed to `write`.
bool srep_decode(const std::function<size_t(void*, size_t)>& read,   // fill up to n bytes, return count, 0 = EOF
                 const std::function<bool(const void*, size_t)>& write, // return false to abort
                 std::string* err);
}  // namespace arcthaw
