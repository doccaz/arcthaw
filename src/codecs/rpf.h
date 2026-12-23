// Decoder for the "rpf" container stage (stream version 2, stage 2), see docs/specs/rpf.md.
// A precompressor split the data into frames and replaced deflate-compressed regions by their inflated bytes (plus,
// rarely, correction data). This stage re-creates every original byte, frame after frame.
// Multi-threaded streaming filter: one reader (the calling thread) parses and CRC-checks frames, a pool of workers
// re-creates them, one writer thread emits the results in input order. Memory in flight is bounded.
#pragma once
#include <cstddef>
#include <functional>
#include <string>

namespace arcthaw {
// Returns true on success; on failure returns false and sets *err (bytes already written stay written).
// `read` fills up to n bytes and returns the count (fewer than n only at end of input); it is only called from one
// thread at a time. `write` returns false to abort; it is only called from one thread at a time (not necessarily the
// calling thread). `threads` is the number of decoding workers; 0 means one per hardware thread (at most 32).
// All threads started by the call have finished when it returns.
bool rpf_decode(const std::function<size_t(void*, size_t)>& read,
                const std::function<bool(const void*, size_t)>& write,
                std::string* err, unsigned threads = 0);
}  // namespace arcthaw
