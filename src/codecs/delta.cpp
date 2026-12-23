#include "delta.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace arcthaw {
namespace {

constexpr uint64_t kMaxDataSize = 1ull << 30;   // per-block Data cap
constexpr uint64_t kMaxTableSize = 1ull << 30;  // per-block descriptor array cap (bytes of each array)
constexpr int kMaxN = 30;

// Uninitialised, reusable byte buffer (large untouched allocations stay lazy).
struct Buf {
    std::unique_ptr<uint8_t[]> p;
    size_t cap = 0;
    bool ensure(size_t n) {
        if (n <= cap) return true;
        try { p.reset(new uint8_t[n]); } catch (const std::bad_alloc&) { cap = 0; return false; }
        cap = n;
        return true;
    }
    uint8_t* data() { return p.get(); }
};

// Reads exactly n bytes unless EOF comes first; returns bytes obtained.
size_t read_full(const std::function<size_t(void*, size_t)>& read, void* dst, size_t n) {
    uint8_t* d = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < n) {
        size_t r = read(d + got, n - got);
        if (r == 0) break;
        if (r > n - got) r = n - got;  // misbehaving callback guard
        got += r;
    }
    return got;
}

inline uint32_t le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Rebuild row-major order from [imm group][mut group]. `t` is the table (n*rows bytes), `tmp` scratch of same size.
void unreorder(uint8_t* t, uint64_t rows, int n, uint32_t type, Buf& tmp) {
    int k = 0;
    for (int c = 0; c < n; c++) k += (type >> c) & 1;
    if (k == 0 || k == n) return;
    const size_t total = size_t(rows) * size_t(n);
    std::memcpy(tmp.data(), t, total);
    const uint8_t* imm = tmp.data();
    const uint8_t* mut = tmp.data() + size_t(rows) * size_t(k);
    for (uint64_t r = 0; r < rows; r++) {
        uint8_t* row = t + size_t(r) * size_t(n);
        for (int c = 0; c < n; c++) row[c] = ((type >> c) & 1) ? *imm++ : *mut++;
    }
}

void undiff(uint8_t* t, uint64_t rows, int n, uint32_t type) {
    if (rows < 2) return;
    uint32_t mask[32];
    bool any = false, all = true;
    for (int c = 0; c < n; c++) {
        bool d = !((type >> c) & 1);
        mask[c] = d ? 0xFFFFFFFFu : 0u;
        any |= d;
        all &= d;
    }
    if (!any) return;
    const size_t sn = size_t(n);
    if (n == 1) {  // plain byte-wise running sum
        uint8_t acc = t[0];
        for (uint64_t r = 1; r < rows; r++) { acc = uint8_t(acc + t[r]); t[r] = acc; }
        return;
    }
    for (uint64_t r = 1; r < rows; r++) {
        uint8_t* cur = t + size_t(r) * sn;
        const uint8_t* prev = cur - sn;
        uint32_t carry = 0;
        if (all) {
            for (int c = 0; c < n; c++) {
                uint32_t s = uint32_t(cur[c]) + prev[c] + carry;
                cur[c] = uint8_t(s);
                carry = s >> 8;
            }
        } else {
            for (int c = 0; c < n; c++) {
                uint32_t m = mask[c];
                uint32_t s = uint32_t(cur[c]) + prev[c] + carry;
                cur[c] = uint8_t((s & m) | (cur[c] & ~m));
                carry = (s >> 8) & m;
            }
        }
    }
}

}  // namespace

bool delta_decode(const std::function<size_t(void*, size_t)>& read,
                  const std::function<bool(const void*, size_t)>& write,
                  std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    Buf data, desc, tmp;
    for (;;) {
        uint8_t hdr[8];
        size_t got = read_full(read, hdr, 4);
        if (got == 0) return true;  // clean end of stream
        if (got < 4) return fail("delta: truncated block header");
        if (read_full(read, hdr + 4, 4) < 4) return fail("delta: truncated block header");
        const uint64_t data_size = le32(hdr);
        const uint64_t table_size = le32(hdr + 4);
        if (data_size > kMaxDataSize) return fail("delta: block DataSize exceeds limit");
        if (table_size % 4 != 0) return fail("delta: TableSize is not a multiple of 4");
        if (table_size > kMaxTableSize) return fail("delta: TableSize exceeds limit");
        const size_t T = size_t(table_size / 4);

        // Descriptor arrays: Skip[T], Type[T], Rows[T] (3 * table_size bytes).
        const size_t desc_bytes = size_t(table_size) * 3;
        if (!desc.ensure(desc_bytes ? desc_bytes : 1)) return fail("delta: out of memory");
        if (read_full(read, desc.data(), desc_bytes) < desc_bytes) return fail("delta: truncated table descriptors");

        if (!data.ensure(size_t(data_size) ? size_t(data_size) : 1)) return fail("delta: out of memory");
        if (read_full(read, data.data(), size_t(data_size)) < size_t(data_size)) return fail("delta: truncated block data");

        uint8_t* d = data.data();
        const uint8_t* skip = desc.data();
        const uint8_t* type = desc.data() + table_size;
        const uint8_t* rows = desc.data() + table_size * 2;
        uint64_t pos = 0;
        for (size_t i = 0; i < T; i++) {
            pos += le32(skip + i * 4);
            const uint32_t ty = le32(type + i * 4);
            int n = 0;
            for (int b = 31; b >= 0; b--) {
                if ((ty >> b) & 1) { n = b; break; }
            }
            if (n > kMaxN) return fail("delta: table element width N > 30");
            if (n == 0) continue;
            const uint64_t nrows = le32(rows + i * 4);
            const uint64_t bytes = uint64_t(n) * nrows;
            if (pos > data_size || bytes > data_size - pos) return fail("delta: table extends beyond block data");
            if (bytes == 0) continue;
            uint8_t* t = d + pos;
            const uint32_t flags = ty & ((1u << n) - 1);  // bit c set = column c immutable
            const uint32_t full = (1u << n) - 1;
            if (flags != 0 && flags != full) {
                if (!tmp.ensure(size_t(bytes))) return fail("delta: out of memory");
                unreorder(t, nrows, n, flags, tmp);
            }
            undiff(t, nrows, n, flags);
            pos += bytes;
        }

        if (data_size && !write(d, size_t(data_size))) return fail("delta: write aborted");
    }
}

}  // namespace arcthaw
