// The definition store of the "awc" decoder: keeps the bytes of every dedup definition of the whole stream so that later
// blocks can reference them (section 8 of docs/specs/awc.md). The bytes are appended to a scratch file that is created in
// a caller-given directory and unlinked right after creation (so it can never be left behind); a small staging buffer
// batches the appends, and the kernel's page cache serves as the read cache. Single-threaded use (the writer thread).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace arcthaw {

class DefStore {
public:
    explicit DefStore(std::string dir) : dir_(std::move(dir)) {}
    ~DefStore();
    DefStore(const DefStore&) = delete;
    DefStore& operator=(const DefStore&) = delete;

    // Number of definitions registered so far (ids are 1 .. count()).
    uint64_t count() const { return defs_.size(); }
    // Size of definition `id` (1 <= id <= count()).
    uint32_t size_of(uint64_t id) const { return defs_[size_t(id - 1)].size; }

    // Registers a new definition holding the n bytes at p (n >= 1). Throws AwcError on I/O failure.
    void add(const uint8_t* p, uint32_t n);
    // Copies the bytes of definition `id` to dst (size_of(id) bytes). Throws AwcError on I/O failure.
    void read(uint64_t id, uint8_t* dst);

private:
    struct Def {
        uint64_t off;
        uint32_t size;
    };
    void open_file();
    void flush_stage();
    void write_at(uint64_t off, const uint8_t* p, size_t n);

    std::string dir_;
    int fd_ = -1;
    uint64_t file_len_ = 0;          // bytes already written to the file
    std::vector<uint8_t> stage_;     // bytes appended after file_len_, not yet written
    std::vector<Def> defs_;
};

}  // namespace arcthaw
