// Decoder for the "xtool" container stage, subset: plain / extended / nested stream records restored with zlib
// re-compression or preflate re-encoding (see docs/specs/xtool.md).
// Streaming: raw gaps and tails are copied through a fixed buffer; only one chunk's stream headers and payload block
// (plus the small in-memory result of a nested stream) are held in memory.
#pragma once
#include <cstddef>
#include <functional>
#include <string>

namespace arcthaw {
// Returns true on success; on failure returns false and sets *err (bytes already written stay written).
// After a successful end marker the remaining input is read and discarded until it ends.
bool xtool_decode(const std::function<size_t(void*, size_t)>& read,         // fill up to n bytes, return count;
                                                                           // fewer than n only at end of input
                  const std::function<bool(const void*, size_t)>& write,   // return false to abort
                  std::string* err);
}  // namespace arcthaw
