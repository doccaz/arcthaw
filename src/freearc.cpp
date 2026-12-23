#include "freearc.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <stdexcept>

#include "lzma_raw.h"

namespace arcthaw {

uint32_t crc32_poly(uint32_t poly, const void* data, size_t n) {
    static thread_local uint32_t cached_poly = 0; static thread_local std::array<uint32_t, 256> tab;
    if (cached_poly != poly) {
        for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int j = 0; j < 8; j++) c = (c & 1) ? (c >> 1) ^ poly : c >> 1; tab[i] = c; }
        cached_poly = poly;
    }
    uint32_t c = 0xFFFFFFFFu; auto* p = static_cast<const uint8_t*>(data);
    while (n--) c = tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

Crc32::Crc32(uint32_t poly) {
    for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int j = 0; j < 8; j++) c = (c & 1) ? (c >> 1) ^ poly : c >> 1; tab_[0][i] = c; }
    for (uint32_t i = 0; i < 256; i++) for (int t = 1; t < 8; t++) tab_[t][i] = (tab_[t - 1][i] >> 8) ^ tab_[0][tab_[t - 1][i] & 0xFF];
}

void Crc32::update(const void* data, size_t n) {
    auto* p = static_cast<const uint8_t*>(data); uint32_t c = crc_;
    while (n >= 8) {
        uint32_t a, b; std::memcpy(&a, p, 4); std::memcpy(&b, p + 4, 4); a ^= c;
        c = tab_[7][a & 0xFF] ^ tab_[6][(a >> 8) & 0xFF] ^ tab_[5][(a >> 16) & 0xFF] ^ tab_[4][a >> 24] ^
            tab_[3][b & 0xFF] ^ tab_[2][(b >> 8) & 0xFF] ^ tab_[1][(b >> 16) & 0xFF] ^ tab_[0][b >> 24];
        p += 8; n -= 8;
    }
    while (n--) c = tab_[0][(c ^ *p++) & 0xFF] ^ (c >> 8);
    crc_ = c;
}

namespace {
[[noreturn]] void fail(const std::string& m) { throw std::runtime_error(m); }

// An entry name comes from the archive, so it must stay inside the output directory: no absolute path, no drive letter, no ".." component
// (either separator style).
bool safe_relative(const std::string& n) {
    if (n.empty() || n[0] == '/' || n[0] == '\\' || (n.size() > 1 && n[1] == ':')) return false;
    size_t i = 0;
    while (i <= n.size()) {
        size_t j = n.find_first_of("/\\", i); if (j == std::string::npos) j = n.size();
        if (n.compare(i, j - i, "..") == 0 && j - i == 2) return false;
        if (n.find('\0') != std::string::npos) return false;
        i = j + 1;
    }
    return true;
}

struct File {
    int fd; uint64_t size;
    explicit File(const std::string& p) : fd(::open(p.c_str(), O_RDONLY | O_CLOEXEC)) {
        if (fd < 0) fail("open " + p + ": " + std::strerror(errno));
        struct stat st{}; ::fstat(fd, &st); size = uint64_t(st.st_size);
    }
    ~File() { if (fd >= 0) ::close(fd); }
    std::vector<uint8_t> read(uint64_t off, uint64_t n) const {
        if (off > size || n > size - off) fail("read past end of file");   // overflow-safe: n is bounded by the file size
        std::vector<uint8_t> b(n); uint8_t* p = b.data(); uint64_t left = n;
        while (left) {
            ssize_t r = ::pread(fd, p, left, off_t(off));
            if (r <= 0) fail("pread failed");
            p += r; left -= uint64_t(r); off += uint64_t(r);
        }
        return b;
    }
};

struct Buf {   // bounds-checked reader with FreeArc's variable-length integers
    const uint8_t* p; const uint8_t* end;
    Buf(const uint8_t* b, size_t n) : p(b), end(b + n) {}
    bool eof() const { return p >= end; }
    void need(size_t n) { if (size_t(end - p) < n) fail("malformed archive: a field runs past the end of its block"); }
    uint64_t integer() {
        need(1);
        uint8_t b0 = *p; int len;
        int t = 0; while (t < 8 && ((b0 >> t) & 1)) t++;
        if (t == 8) { need(9); uint64_t v = 0; std::memcpy(&v, p + 1, 8); p += 9; return v; }
        len = t + 1; need(len);
        uint64_t v = 0; std::memcpy(&v, p, len); p += len;
        return v >> len;
    }
    // A count of items that each take at least one byte can never exceed the bytes that are left: rejects absurd sizes before they allocate.
    uint64_t count() { uint64_t n = integer(); if (n > uint64_t(end - p)) fail("malformed archive: implausible item count"); return n; }
    uint32_t u32() { need(4); uint32_t v; std::memcpy(&v, p, 4); p += 4; return v; }
    uint8_t u8() { need(1); return *p++; }
    std::string str() {
        const uint8_t* e = static_cast<const uint8_t*>(std::memchr(p, 0, size_t(end - p)));
        if (!e) fail("malformed archive: unterminated string");
        std::string s(reinterpret_cast<const char*>(p), size_t(e - p)); p = e + 1; return s;
    }
    Block block() {
        Block b; b.type = int(integer()); b.compressor = str(); b.pos = integer(); b.origsize = integer(); b.compsize = integer(); b.crc = u32();
        return b;
    }
};

int param(const std::string& method, const char* key, int def) {   // ":lc4" style parameters
    std::string k = std::string(":") + key; size_t i = method.find(k);
    if (i == std::string::npos) return def;
    return std::atoi(method.c_str() + i + k.size());
}

// Reads a compressed control block and verifies its CRC with the given polynomial.
std::vector<uint8_t> load_control(const File& f, const Block& b, uint32_t poly) {
    auto comp = f.read(b.pos, b.compsize);
    if (b.compressor.rfind("lzma", 0) != 0 || b.compressor.find('+') != std::string::npos)
        fail("unsupported control block compressor \"" + b.compressor + "\"");
    auto out = lzma_raw_decode(comp.data(), comp.size(), b.origsize, param(b.compressor, "lc", 3), param(b.compressor, "lp", 0), param(b.compressor, "pb", 2));
    if (crc32_poly(poly, out.data(), out.size()) != b.crc) fail("malformed archive: control block checksum mismatch");
    return out;
}

constexpr uint32_t kSig = 'A' | ('r' << 8) | ('C' << 16) | (1u << 24);
constexpr uint32_t kPolys[] = {0x0895171Bu, 0xEDB88320u};
}  // namespace

Archive open_archive(const std::string& path) {
    File f(path);
    Archive a; a.path = path; a.file_size = f.size;

    // Footer descriptor: signature somewhere in the last 4096 bytes, CRC32 in the last 4 bytes of the file.
    uint64_t tail = std::min<uint64_t>(f.size, 4096);
    auto t = f.read(f.size - tail, tail);
    int64_t sig = -1;
    for (int64_t i = int64_t(tail) - 4; i >= 0; i--) { uint32_t v; std::memcpy(&v, &t[size_t(i)], 4); if (v == kSig) { sig = i; break; } }
    if (sig < 0) fail("not a FreeArc archive (footer signature not found)");
    uint64_t descr_pos = f.size - tail + uint64_t(sig);
    size_t dsz = size_t(tail - uint64_t(sig));
    if (dsz < 12) fail("malformed archive: footer descriptor is too short");
    const uint8_t* d = &t[size_t(sig)];
    uint32_t stored; std::memcpy(&stored, d + dsz - 4, 4);
    for (uint32_t poly : kPolys) if (crc32_poly(poly, d, dsz - 4) == stored) { a.crc_poly = poly; break; }
    if (!a.crc_poly) fail("footer descriptor failed CRC check with both known polynomials");

    Buf db(d + 4, dsz - 8);
    Block foot; foot.type = int(db.integer()); foot.compressor = db.str(); foot.origsize = db.integer(); foot.compsize = db.integer(); foot.crc = db.u32();
    if (foot.type != kBlockFooter || !foot.origsize || !foot.compsize || foot.compsize > descr_pos) fail("malformed archive: inconsistent footer descriptor");
    foot.pos = descr_pos - foot.compsize;

    auto fb = load_control(f, foot, a.crc_poly);
    Buf b(fb.data(), fb.size());
    uint64_t n = b.count();
    for (uint64_t i = 0; i < n; i++) {
        Block cb = b.block();
        if (cb.pos > foot.pos) fail("malformed archive: control block offset out of range");
        cb.pos = foot.pos - cb.pos;      // stored relative to the footer block
        a.control_blocks.push_back(cb);
    }

    for (const Block& cb : a.control_blocks) {
        if (cb.type != kBlockDir) continue;
        auto dir = load_control(f, cb, a.crc_poly);
        Buf r(dir.data(), dir.size());
        uint64_t nb = r.count();
        std::vector<uint64_t> nfiles(nb), offs(nb), csz(nb); std::vector<std::string> comp(nb);
        for (auto& v : nfiles) v = r.integer();
        { uint64_t sum = 0; for (auto v : nfiles) { if (v > uint64_t(r.end - r.p) || sum + v > uint64_t(r.end - r.p)) fail("malformed archive: file counts exceed the directory size"); sum += v; } }
        for (auto& v : comp) v = r.str();
        for (auto& v : offs) v = r.integer();
        for (auto& v : csz) v = r.integer();
        size_t first_block = a.data_blocks.size();
        uint64_t total = 0;
        for (uint64_t i = 0; i < nb; i++) {
            if (offs[i] > cb.pos) fail("malformed archive: data block offset out of range");
            Block db2; db2.type = kBlockData; db2.compressor = comp[i]; db2.pos = cb.pos - offs[i]; db2.compsize = csz[i];
            a.data_blocks.push_back(db2); a.block_files.push_back(int(nfiles[i])); total += nfiles[i];
        }
        uint64_t nd = r.count(); std::vector<std::string> dirs(nd);
        for (auto& s : dirs) { s = r.str(); for (auto& c : s) if (c == '\\') c = '/'; }
        std::vector<std::string> names(total); std::vector<uint64_t> dnum(total), sizes(total);
        for (auto& s : names) s = r.str();
        for (auto& v : dnum) v = r.integer();
        for (auto& v : sizes) v = r.integer();
        std::vector<uint32_t> times(total), crcs(total); std::vector<uint8_t> isdir(total);
        for (auto& v : times) v = r.u32();
        for (auto& v : isdir) v = r.u8();
        for (auto& v : crcs) v = r.u32();
        uint64_t fi = 0;
        for (uint64_t bi = 0; bi < nb; bi++)
            for (uint64_t k = 0; k < nfiles[bi]; k++, fi++) {
                FileEntry e; if (dnum[fi] >= nd) fail("malformed archive: file refers to a missing directory");
                e.name = dirs[dnum[fi]].empty() ? names[fi] : dirs[dnum[fi]] + "/" + names[fi];
                if (!safe_relative(e.name)) fail("malformed archive: file name escapes the output directory");
                e.size = sizes[fi]; e.time = times[fi]; e.crc = crcs[fi]; e.is_dir = isdir[fi] != 0; e.block = int(first_block + bi);
                a.files.push_back(std::move(e));
            }
    }
    return a;
}
}  // namespace arcthaw
