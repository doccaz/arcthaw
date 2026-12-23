// Decoder for the "xtool" container stage, video-recompressor variant (see docs/specs/xtool_bink.md and, for the
// shared container framing, docs/specs/xtool.md).
//
// Every stream record carries the compressed video bytes plus a zstd "patch": the video decoder's output (followed by
// 24 zero bytes) is the reference ("prefix") against which the patch was made, and the patched result is the
// original file. Raw bytes between the records (gaps, tail) are copied through unchanged.
//
// Streaming filter. All input and output happens on the calling thread: the read and the write callback are only ever
// called from it, one call at a time, never concurrently. The streams are restored by a pool of worker threads and
// written strictly in input order.
//
// Read-ahead: the filter does not wait for one chunk to be written before it reads the next. It reads (and queues the
// streams of) later chunks while earlier streams are still being restored, so the read callback can be several chunks
// (hundreds of MB) ahead of the write callback; how far is bounded by a memory budget (payloads read but not yet
// restored, restoration working sets, restored output not yet written, buffered gaps). The default budget is 40% of
// the memory the system reports as available, clamped to 1 .. 16 GiB (2 GiB if that cannot be read); the oldest chunk
// is always read completely, whatever the budget. Nothing observable depends on the read-ahead depth or on `threads`:
// output order, the sizes of the write calls (raw bytes go out in steps of at most 1 MiB, a restored stream in one
// call), the error message and the bytes written before an error are those of reading and writing one step after the
// other. An error found while reading ahead is reported only after everything before it has been written; the
// first failing step in input order wins. When the function returns, success or not, every worker thread has been
// joined; after an error the restorations already running are waited for (they cannot be interrupted), the others are
// dropped.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace arcthaw {

// Provided elsewhere (the video decoder); must be thread safe. Decodes the compressed stream in[0..n) and stores the
// result in *out (replacing its contents); returns false with a message in *err on a malformed stream.
bool bink_decode(const uint8_t* in, size_t n, std::vector<uint8_t>* out, std::string* err);

// Returns true on success; on failure returns false and sets *err (bytes already written stay written).
// `threads` = number of restoring workers; 0 = one per hardware thread, at most 32.
// After a successful end marker the remaining input is read and discarded until it ends.
bool xtool_bink_decode(const std::function<size_t(void*, size_t)>& read,         // fill up to n bytes, return count;
                                                                                 // fewer than n only at end of input
                       const std::function<bool(const void*, size_t)>& write,    // return false to abort
                       std::string* err, unsigned threads = 0);

}  // namespace arcthaw
