// Decoder for the "ttpf" container stage (stream header A = 2, B = 2), see docs/specs/ttpf.md.
// A precompressor cut a file into records: literal bytes, zero runs, deflate regions (replaced by their inflated bytes)
// and texture regions (replaced by a re-organised form of a custom entropy-coded texture format). This stage re-creates
// every original byte; each re-created region is checked against a CRC-32 stored in its record header.
// Multi-threaded streaming filter: one reader (the calling thread) parses record headers and reads payloads, a pool of
// workers restores records, one writer thread emits the results in input order. Memory in flight is bounded.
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
bool ttpf_decode(const std::function<size_t(void*, size_t)>& read,
                 const std::function<bool(const void*, size_t)>& write,
                 std::string* err, unsigned threads = 0);
}  // namespace arcthaw
