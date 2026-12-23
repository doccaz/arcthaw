// Decoder for the "awc" container stage (stream signature OPUSBLR3), see docs/specs/awc.md.
// A recompressor split game-audio containers into blocks; in each block the Opus audio packets were taken out and entropy
// coded with the public "balrogg" model, the rest (literals, sector padding, packet sizes) was kept as a small layout, and
// byte ranges that repeat later in the stream were replaced by references to earlier ones (dedup). This stage re-creates
// every original byte; every level is protected by CRC-32C.
// Multi-threaded streaming filter: the calling thread reads and parses blocks, a pool of worker threads (each paired with a
// child process that runs the Opus decode of the vendored library, which has global state) restores the inner blocks, one
// writer thread resolves the dedup entries, keeps every definition in a scratch file and emits the blocks in stream order.
// Memory in flight is bounded.
#pragma once
#include <cstddef>
#include <functional>
#include <string>

namespace arcthaw {
// Returns true on success; on failure returns false and sets *err (bytes already written stay written).
// `read` fills up to n bytes and returns the count (fewer than n only at end of input); it is only called from the calling
// thread. `write` returns false to abort; it is only called from one thread at a time (not necessarily the calling thread).
// `scratch_dir` must be an existing writable directory; a scratch file is created in it (and removed at once: it is only a
// private store). `threads` is the number of decoding workers; 0 means one per hardware thread (at most 32).
// All threads and child processes started by the call have finished when it returns.
bool awc_decode(const std::function<size_t(void*, size_t)>& read,
                const std::function<bool(const void*, size_t)>& write,
                std::string* err, const std::string& scratch_dir, unsigned threads = 0);
}  // namespace arcthaw
