// Framing of the first data block of arc-01..03: "magic2" (lolz/ldmf1) container.
//   [9 B + 2 B header] then repeated [u32 size][payload] blocks in (meta,data) pairs, terminated by u32 0.
// Each (meta,data) pair decodes independently to one segment (512 MiB observed), so segments can be decoded in parallel.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace arcthaw {

constexpr uint64_t kDataBlockOffset = 31;   // first data block starts here in every archive of this family
constexpr size_t kMagic2HeaderSize = 11;

struct Magic2Block {
    uint64_t file_offset;   // offset of the u32 size field
    uint32_t size;          // payload bytes
};

struct Magic2Layout {
    std::vector<uint8_t> header;        // 11 bytes
    std::vector<Magic2Block> blocks;    // all blocks up to the zero terminator
    bool terminated = false;
    uint64_t end_offset = 0;            // offset just past the terminator (or last parsed byte)
};

// Walks the block chain with positioned reads (no payload data is read). Throws std::runtime_error on I/O or framing errors.
Magic2Layout scan_magic2(const std::string& path, uint64_t start = kDataBlockOffset);

}  // namespace arcthaw
