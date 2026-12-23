// The layout interpreter of the "awc" decoder: rebuilds a solid inner block from its decoded layout and the Ogg stream that
// the Opus archive decodes to (section 7 of docs/specs/awc.md).
#pragma once
#include <cstddef>
#include <cstdint>

namespace arcthaw {

// Fills out[0 .. out_len) exactly. Throws AwcError (awc_buf.h) on any violation: a read past the end of the layout, of the
// Ogg stream or of the output, a malformed Ogg page, a bad packet size, left-over data, an unknown operation.
void awc_replay_layout(const uint8_t* layout, size_t layout_len, const uint8_t* ogg, size_t ogg_len, uint8_t* out, size_t out_len);

}  // namespace arcthaw
