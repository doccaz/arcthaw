#include "magic2_stream.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <stdexcept>

namespace arcthaw {

namespace {
struct Fd {
    int fd;
    explicit Fd(const std::string& p) : fd(::open(p.c_str(), O_RDONLY | O_CLOEXEC)) {
        if (fd < 0) throw std::runtime_error("open " + p + ": " + std::strerror(errno));
    }
    ~Fd() { if (fd >= 0) ::close(fd); }
    void pread_all(void* buf, size_t n, uint64_t off) const {
        auto* p = static_cast<uint8_t*>(buf);
        while (n) {
            ssize_t r = ::pread(fd, p, n, static_cast<off_t>(off));
            if (r < 0) throw std::runtime_error(std::string("pread: ") + std::strerror(errno));
            if (r == 0) throw std::runtime_error("unexpected end of file");
            p += r; n -= static_cast<size_t>(r); off += static_cast<uint64_t>(r);
        }
    }
};
}  // namespace

Magic2Layout scan_magic2(const std::string& path, uint64_t start) {
    Fd f(path);
    struct stat st{};
    if (::fstat(f.fd, &st) != 0) throw std::runtime_error("fstat failed");
    const auto fsize = static_cast<uint64_t>(st.st_size);

    Magic2Layout out;
    out.header.resize(kMagic2HeaderSize);
    f.pread_all(out.header.data(), out.header.size(), start);
    uint64_t pos = start + kMagic2HeaderSize;
    for (;;) {
        uint8_t b[4];
        f.pread_all(b, 4, pos);
        uint32_t sz = b[0] | (b[1] << 8) | (b[2] << 16) | (uint32_t(b[3]) << 24);   // little endian
        if (sz == 0) { out.terminated = true; pos += 4; break; }
        if (pos + 4 + sz > fsize) throw std::runtime_error("block at " + std::to_string(pos) + " runs past end of file");
        out.blocks.push_back({pos, sz});
        pos += 4 + sz;
    }
    out.end_offset = pos;
    return out;
}

}  // namespace arcthaw
