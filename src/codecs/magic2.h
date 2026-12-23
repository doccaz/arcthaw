// Decoder for the "magic2" stream stage, see docs/specs/magic2.md.
// The input is a sequence of independently compressed 512 MiB segments (a short control block and a data block each).
// This stage re-creates every segment and writes their concatenation. Segments are decoded in parallel; a single
// writer emits them in stream order; the number of segments in flight (and so the memory) is bounded by the worker
// count.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace arcthaw {
// Reads a whole stream (11-byte header, segment pairs, u32 0 terminator, nothing after) with `read` (fills up to n bytes and
// returns the count; fewer than n only at end of input; 0 = end), and writes the concatenation of the segment outputs, in order,
// with `write` (returns false on failure). `threads` = 0 means "default" (section 11). Returns false and sets *err on any error.
// `read` and `write` are each only called from one thread at a time (not necessarily the calling thread). All threads
// started by the call have finished when it returns. A segment that fails writes nothing; segments before it have been
// written completely (the result does not depend on `threads`).
bool magic2_decode(const std::function<size_t(void*, size_t)>& read,
                   const std::function<bool(const void*, size_t)>& write,
                   std::string* err, unsigned threads = 0);

// Decodes one segment: block A (control), block B (data) and the 11 header bytes; the output goes to out[0 .. *out_len).
// Fails (false, *err set) if the header is unsupported, if out_cap < the segment's output size, or on any error of section 10.
// Thread-safe, no global mutable state. `out` need not be initialised; its contents are unspecified after a failure.
// (This entry point needs a temporary buffer of the segment size; the streaming decoder does not.)
bool magic2_decode_segment(const uint8_t* A, size_t lenA, const uint8_t* B, size_t lenB,
                           const uint8_t header[11], uint8_t* out, size_t out_cap, size_t* out_len, std::string* err);
}  // namespace arcthaw
