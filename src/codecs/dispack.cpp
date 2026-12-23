#include "dispack.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace arcthaw {
namespace {

constexpr uint64_t kMaxSize = 1ull << 30;
constexpr uint32_t kTagStored = 0xC71B3AE1u;
constexpr uint32_t kTagPacked = 0xC71B3AE2u;
constexpr uint32_t kTagBase = 0xC71B3AE1u;
constexpr int kNumStreams = 19;
constexpr uint32_t kHeaderSize = 4u * kNumStreams;  // 76
constexpr size_t kOutSlack = 2048;                   // max overshoot inside one loop iteration is < 1100 bytes
constexpr size_t kChunk = 1u << 20;

// Uninitialised, reusable byte buffer.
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
inline uint32_t be32(const uint8_t* p) {
    return uint32_t(p[3]) | (uint32_t(p[2]) << 8) | (uint32_t(p[1]) << 16) | (uint32_t(p[0]) << 24);
}
inline void put_le32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}

// clang-format off
constexpr uint8_t T1[256] = {
    0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,
    0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,
    0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,
    0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,0x02,0x02,0x02,0x02,0x04,0x0c,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x02,0x02,0x00,0x00,0x00,0x00,0x0c,0x0e,0x04,0x06,0x00,0x00,0x00,0x00,
    0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,
    0x06,0x0e,0x06,0x06,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x05,0x00,0x00,0x00,0x00,0x00,
    0x01,0x01,0x01,0x01,0x00,0x00,0x00,0x00,0x04,0x0c,0x00,0x00,0x00,0x00,0x00,0x00,
    0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x0c,0x0c,0x0c,0x0c,0x0c,0x0c,0x0c,0x0c,
    0x06,0x06,0x08,0x00,0x02,0x02,0x06,0x0e,0x04,0x00,0x08,0x00,0x00,0x04,0x0f,0x00,
    0x02,0x02,0x02,0x02,0x04,0x04,0x00,0x00,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x09,0x09,0x09,0x09,0x04,0x04,0x04,0x04,0x0d,0x0d,0x01,0x09,0x00,0x00,0x00,0x00,
    0x00,0x0f,0x00,0x00,0x00,0x00,0x03,0x03,0x00,0x00,0x00,0x00,0x00,0x00,0x03,0x03,
};
constexpr uint8_t T0F[256] = {
    0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,0x00,0x0f,0x00,0x00,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,
    0x02,0x02,0x02,0x02,0x0f,0x0f,0x0f,0x0f,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x00,0x00,0x00,0x00,0x00,0x00,0x0f,0x00,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x06,0x06,0x06,0x06,0x02,0x02,0x02,0x00,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,0x02,0x02,
    0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x00,0x00,0x00,0x02,0x06,0x02,0x02,0x02,0x0f,0x0f,0x0f,0x02,0x06,0x02,0x0f,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x0f,0x0f,0x0f,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x0f,
};
constexpr uint8_t TA[32] = {
    0x06,0x0f,0x02,0x02,0x02,0x02,0x02,0x02,0x0e,0x0f,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x0f,0x0f,0x0f,0x0f,0x0f,0x0f,0x02,0x02,0x02,0x0f,0x02,0x0f,0x02,0x0f,
};
// clang-format on

// Move-to-front cache of 256 addresses.
struct Cache {
    uint32_t a[256];
    void clear() { std::memset(a, 0, sizeof a); }
    inline void insert(uint32_t v) {
        std::memmove(a + 1, a, 255 * sizeof(uint32_t));
        a[0] = v;
    }
    inline uint32_t use(unsigned code) {  // code in 1..255
        uint32_t v = a[code - 1];
        std::memmove(a + 1, a, (code - 1) * sizeof(uint32_t));
        a[0] = v;
        return v;
    }
};

// Decodes one packed block. Returns nullptr on success, else an error message.
// `out` has room for outSize + kOutSlack bytes.
const char* decode_packed(const uint8_t* comp, uint32_t comp_size, uint8_t* out, uint32_t out_size,
                          uint32_t V, Cache& cache) {
    if (comp_size < kHeaderSize) return "dispack: packed block smaller than its header";
    const uint8_t* sp[kNumStreams];
    const uint8_t* se[kNumStreams];
    uint64_t total = kHeaderSize;
    {
        const uint8_t* at = comp + kHeaderSize;
        for (int j = 0; j < kNumStreams; j++) {
            uint32_t sz = le32(comp + 4 * j);
            total += sz;
            if (total > comp_size) return "dispack: sub-stream sizes exceed block size";
            sp[j] = at;
            at += sz;
            se[j] = at;
        }
    }
    if (total != comp_size) return "dispack: sub-stream sizes do not match block size";

    cache.clear();
    uint8_t* o = out;
    uint8_t* const oend = out + out_size;
    bool fnstart = true;

    auto getaddr = [&](uint32_t& v) -> bool {
        if (sp[2] == se[2]) return false;
        unsigned code = *sp[2]++;
        if (code == 0) {
            if (se[17] - sp[17] < 4) return false;
            v = be32(sp[17]);
            sp[17] += 4;
            cache.insert(v);
        } else {
            v = cache.use(code);
        }
        return true;
    };

#define RD8(j, var)                      \
    do {                                 \
        if (sp[j] == se[j]) goto underrun; \
        var = *sp[j]++;                  \
    } while (0)
// Read 32 bits big endian from stream j and write little endian.
#define COPY32(j)                          \
    do {                                   \
        if (se[j] - sp[j] < 4) goto underrun; \
        put_le32(o, be32(sp[j]));          \
        sp[j] += 4;                        \
        o += 4;                            \
    } while (0)
#define COPY16(j)                          \
    do {                                   \
        if (se[j] - sp[j] < 2) goto underrun; \
        o[0] = sp[j][1];                   \
        o[1] = sp[j][0];                   \
        sp[j] += 2;                        \
        o += 2;                            \
    } while (0)

    while (sp[0] != se[0]) {
        uint8_t op = *sp[0]++;
        if (op == 0xCE) {
            unsigned n;
            RD8(0, n);
            n += 1;
            do {
                uint32_t v;
                if (!getaddr(v)) goto underrun;
                put_le32(o, v);
                o += 4;
            } while (--n);
            if (o > oend) goto overrun;
            continue;
        }
        if (fnstart && op != 0xCC) {
            cache.insert(V + uint32_t(o - out));
            fnstart = false;
        }
        if (op == 0xF1) {
            uint8_t x;
            RD8(0, x);
            *o++ = x;
            if (o > oend) goto overrun;
            continue;
        }
        {
            *o++ = op;
            uint8_t opc = op;
            bool has66 = false;
            if (op == 0x66) {
                has66 = true;
                RD8(0, opc);
                *o++ = opc;
            }
            if (opc == 0xC2 || opc == 0xC3 || opc == 0xCC) fnstart = true;
            unsigned flags;
            if (opc == 0x0F) {
                uint8_t b2;
                RD8(0, b2);
                *o++ = b2;
                flags = T0F[b2];
            } else {
                flags = T1[opc];
            }
            if (flags == 0x0F) return "dispack: invalid opcode";

            if (opc == 0x9A || opc == 0xEA || opc == 0xC8) COPY16(13);

            if (flags & 2) {
                uint8_t m;
                RD8(0, m);
                *o++ = m;
                if (flags == 3) flags = TA[((m >> 3) & 7) | ((opc & 1) << 3) | ((opc & 8) << 1)];
                uint8_t sib = 0;
                if (m < 0xC0 && (m & 7) == 4) {
                    RD8(1, sib);
                    *o++ = sib;
                }
                if ((m & 0xC0) == 0x40) {
                    uint8_t d;
                    RD8(3 + (m & 7), d);
                    *o++ = d;
                } else if ((m & 0xC0) == 0x80 || (m & 0xC7) == 5 || (m < 0x40 && (sib & 7) == 5)) {
                    if ((m & 0xC7) == 5) COPY32(0x10);
                    else COPY32(0x0F);
                }
            }

            unsigned f = flags & 0x0C;
            if ((flags & 3) == 1) {
                switch (f) {
                    case 0x04: COPY32(0x12); break;
                    case 0x00: COPY32(0x10); break;
                    case 0x08: {
                        uint8_t b;
                        RD8(0x0B, b);
                        *o++ = b;
                        break;
                    }
                    default: {  // 0x0C
                        uint32_t target;
                        if (opc == 0xE8) {
                            if (!getaddr(target)) goto underrun;
                        } else {
                            if (se[0x12] - sp[0x12] < 4) goto underrun;
                            target = be32(sp[0x12]);
                            sp[0x12] += 4;
                        }
                        put_le32(o, target - (V + uint32_t(o - out)) - 4);
                        o += 4;
                        break;
                    }
                }
            } else {
                switch (f) {
                    case 0x08: COPY16(0x0D); break;
                    case 0x04: {
                        uint8_t b;
                        RD8(0x0C, b);
                        *o++ = b;
                        break;
                    }
                    case 0x0C:
                        if (has66) COPY16(0x0D);
                        else COPY32(0x0E);
                        break;
                    default: break;
                }
            }
            if (o > oend) goto overrun;
        }
    }
#undef RD8
#undef COPY32
#undef COPY16
    if (o != oend) return "dispack: packed block produced fewer bytes than OutSize";
    return nullptr;
underrun:
    return "dispack: read beyond end of sub-stream";
overrun:
    return "dispack: write beyond OutSize";
}

}  // namespace

bool dispack_decode(const std::function<size_t(void*, size_t)>& read,
                    const std::function<bool(const void*, size_t)>& write,
                    std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };

    uint8_t hdr[12];
    size_t got = read_full(read, hdr, 4);
    if (got == 0) return true;  // empty stream
    if (got < 4) return fail("dispack: truncated stream header");
    const uint64_t block_size = le32(hdr);
    if (block_size == 0 || block_size > kMaxSize) return fail("dispack: BlockSize out of range");

    Buf comp, out, raw;
    Cache cache;
    uint32_t V = 0x40000000u;

    auto advance = [&](uint64_t n) {
        V += uint32_t(n);
        if (V > 0xBFFFFFFFu) V += 0x80000000u;
    };

    for (;;) {
        got = read_full(read, hdr, 4);
        if (got == 0) return true;  // normal end
        if (got < 4) return fail("dispack: truncated item tag");
        const uint32_t tag = le32(hdr);

        if (tag == kTagPacked) {
            if (read_full(read, hdr + 4, 8) < 8) return fail("dispack: truncated packed header");
            const uint64_t out_size = le32(hdr + 4);
            const uint64_t comp_size = le32(hdr + 8);
            if (out_size > kMaxSize) return fail("dispack: OutSize exceeds limit");
            if (comp_size > out_size + out_size / 4 + 0x400) return fail("dispack: CompSize exceeds limit");
            if (comp_size < kHeaderSize) return fail("dispack: CompSize smaller than packed header");
            if (!comp.ensure(size_t(comp_size))) return fail("dispack: out of memory");
            if (read_full(read, comp.data(), size_t(comp_size)) < comp_size) return fail("dispack: truncated packed data");
            if (!out.ensure(size_t(out_size) + kOutSlack)) return fail("dispack: out of memory");
            const char* e = decode_packed(comp.data(), uint32_t(comp_size), out.data(), uint32_t(out_size), V, cache);
            if (e) return fail(e);
            if (out_size && !write(out.data(), size_t(out_size))) return fail("dispack: write aborted");
            advance(out_size);
        } else if (tag == kTagStored) {
            if (read_full(read, hdr + 4, 4) < 4) return fail("dispack: truncated stored header");
            uint64_t len = le32(hdr + 4);
            if (len > kMaxSize) return fail("dispack: stored Len exceeds limit");
            if (!raw.ensure(size_t(std::min<uint64_t>(len, kChunk)) + 1)) return fail("dispack: out of memory");
            uint64_t left = len;
            while (left) {
                size_t n = size_t(std::min<uint64_t>(left, kChunk));
                if (read_full(read, raw.data(), n) < n) return fail("dispack: truncated stored data");
                if (!write(raw.data(), n)) return fail("dispack: write aborted");
                left -= n;
            }
            advance(len);
        } else if ((tag ^ kTagBase) < 16) {
            return fail("dispack: bad item tag");
        } else {
            if (block_size < 4) return fail("dispack: BlockSize too small for a raw block");
            if (!raw.ensure(size_t(block_size))) return fail("dispack: out of memory");
            std::memcpy(raw.data(), hdr, 4);
            const size_t rest = size_t(block_size) - 4;
            if (read_full(read, raw.data() + 4, rest) < rest) return fail("dispack: truncated raw block");
            if (!write(raw.data(), size_t(block_size))) return fail("dispack: write aborted");
            advance(block_size);
        }
    }
}

}  // namespace arcthaw
