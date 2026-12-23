// Decoder for the "bink" stream: the compressed form of a Bink 2 video file produced by a lossless video
// recompressor (docs/specs/bink.md). The stream carries the file header, the audio packets and the frame index
// verbatim and the video frames as context-modelled symbols; this decoder decodes the symbols and re-writes the
// Bink 2 frame bitstreams. The output is bit-exact with the output of the original decoder (which is not always
// identical to the original file; a later stage patches it).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace arcthaw {

// Decodes the compressed stream in[0..n) and stores the output in *out (replacing its contents).
// Returns false with a short message in *err (if non-null) on a malformed or unsupported stream; *out is then empty.
// Thread-safe, no global mutable state; one call uses one thread and at most about 90 MB of table memory (zero pages
// that are never touched cost nothing) plus the output and a few MB of per-frame working memory.
bool bink_decode(const uint8_t* in, size_t n, std::vector<uint8_t>* out, std::string* err);

}  // namespace arcthaw
