// Native reader for FreeArc ("ArC\1") archive structure: footer, control blocks, directories.
// Handles the repack's modified CRC-32 polynomial (0x0895171B) as well as the standard one (0xEDB88320).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace arcthaw {

uint32_t crc32_poly(uint32_t poly, const void* data, size_t n);   // init 0xFFFFFFFF, final xor, reflected

// Incremental CRC-32 (reflected, init/xorout 0xFFFFFFFF) with an arbitrary polynomial; slice-by-8.
class Crc32 {
public:
    explicit Crc32(uint32_t poly);
    void update(const void* data, size_t n);
    uint32_t value() const { return ~crc_; }
private:
    uint32_t tab_[8][256];
    uint32_t crc_ = 0xFFFFFFFFu;
};

// Block types as stored in the archive (the format also has types 0, 1 and 5, which are never read here).
enum BlockType { kBlockData = 2, kBlockDir = 3, kBlockFooter = 4 };

struct Block {
    int type = 0;
    std::string compressor;
    uint64_t pos = 0, origsize = 0, compsize = 0;
    uint32_t crc = 0;
};

struct FileEntry {
    std::string name;       // full path using '/' separators
    uint64_t size = 0;
    uint32_t time = 0, crc = 0;
    bool is_dir = false;
    int block = -1;         // index into Archive::data_blocks
};

struct Archive {
    std::string path;
    uint64_t file_size = 0;
    uint32_t crc_poly = 0;                  // polynomial that validated the structure
    std::vector<Block> control_blocks;
    std::vector<Block> data_blocks;         // compressor/pos/compsize (origsize unknown)
    std::vector<int> block_files;           // files per data block
    std::vector<FileEntry> files;
};

Archive open_archive(const std::string& path);   // throws std::runtime_error

}  // namespace arcthaw
