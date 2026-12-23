// Decoder for the "dispack070" x86 code filter (see docs/specs/dispack070.md).
#pragma once
#include <cstddef>
#include <functional>
#include <string>

namespace arcthaw {
// Returns true on success; on failure returns false and sets *err.
bool dispack_decode(const std::function<size_t(void*, size_t)>& read,   // fill up to n bytes, return count, 0 = EOF
                    const std::function<bool(const void*, size_t)>& write, // return false to abort
                    std::string* err);
}  // namespace arcthaw
