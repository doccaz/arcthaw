#include "awc_store.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "awc_buf.h"

namespace arcthaw {
namespace {
constexpr size_t kStage = 4u << 20;   // appends are batched up to this size

std::string errno_text() { return std::strerror(errno); }
}  // namespace

DefStore::~DefStore() {
    if (fd_ >= 0) ::close(fd_);
}

void DefStore::open_file() {
    // A new, private file: mkstemp creates it exclusively (O_EXCL), and it is unlinked at once, so it is removed whenever
    // the process or the call ends, on success and on failure.
    std::string path = (dir_.empty() ? std::string(".") : dir_) + "/awc-scratch-XXXXXX";
    std::vector<char> tmpl(path.begin(), path.end());
    tmpl.push_back('\0');
    int fd = ::mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) throw AwcError("cannot create the scratch file: " + errno_text());
    ::unlink(tmpl.data());
    fd_ = fd;
}

void DefStore::write_at(uint64_t off, const uint8_t* p, size_t n) {
    while (n) {
        ssize_t r = ::pwrite(fd_, p, n, off_t(off));
        if (r < 0) {
            if (errno == EINTR) continue;
            throw AwcError("cannot write the scratch file: " + errno_text());
        }
        p += r;
        off += uint64_t(r);
        n -= size_t(r);
    }
}

void DefStore::flush_stage() {
    if (stage_.empty()) return;
    if (fd_ < 0) open_file();
    write_at(file_len_, stage_.data(), stage_.size());
    file_len_ += stage_.size();
    stage_.clear();
}

void DefStore::add(const uint8_t* p, uint32_t n) {
    const uint64_t off = file_len_ + stage_.size();
    if (n >= kStage) {
        flush_stage();
        if (fd_ < 0) open_file();
        write_at(file_len_, p, n);
        file_len_ += n;
    } else {
        if (stage_.size() + n > kStage) flush_stage();
        if (stage_.capacity() == 0) stage_.reserve(kStage);
        stage_.insert(stage_.end(), p, p + n);
    }
    defs_.push_back(Def{off, n});
}

void DefStore::read(uint64_t id, uint8_t* dst) {
    const Def d = defs_[size_t(id - 1)];
    uint64_t off = d.off;
    size_t n = d.size;
    if (off < file_len_) {   // the part that is in the file
        size_t part = size_t(file_len_ - off < n ? file_len_ - off : n);
        size_t done = 0;
        while (done < part) {
            ssize_t r = ::pread(fd_, dst + done, part - done, off_t(off + done));
            if (r < 0) {
                if (errno == EINTR) continue;
                throw AwcError("cannot read the scratch file: " + errno_text());
            }
            if (r == 0) throw AwcError("the scratch file is shorter than expected");
            done += size_t(r);
        }
        dst += part;
        off += part;
        n -= part;
    }
    if (n) std::memcpy(dst, stage_.data() + (off - file_len_), n);   // the part that is still in the staging buffer
}

}  // namespace arcthaw
