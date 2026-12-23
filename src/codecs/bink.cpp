// "bink" stream decoder, see docs/specs/bink.md (section numbers in the comments refer to it).
//
// Structure: the range-coded size stream and header block are decoded first (sections 3 to 6); then, per frame, the
// model half decodes the video chunk into nine byte records (sections 7, 8) and the writer half turns the records into
// the Bink 2 slice bitstreams (section 9). The model owns one flat table of 16-bit probabilities (7.1) that is
// addressed by byte offset; its logical sub-tables overlap, so the flat addressing must be kept as it is.
//
// Probabilities are stored XORed with 0x8000 so that a zero-filled allocation is an all-0x8000 table; untouched
// pages cost nothing.
#include "bink.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>

#if defined(__linux__)
#include <sys/mman.h>
#endif

#include "bink_tables.h"

namespace arcthaw {
namespace {

using namespace bink_tab;

// ---------------------------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------------------------
struct DecodeError {
    const char* msg;
};

[[noreturn]] __attribute__((noinline, cold)) void fail(const char* msg) { throw DecodeError{msg}; }

constexpr uint64_t kMaxOutput = uint64_t(1) << 31;   // R6
constexpr size_t kMaxRecords = size_t(1) << 28;      // R5
constexpr size_t kMbReserve = 8192;                  // bytes reserved in every record before each macroblock
constexpr size_t kMbWords = 16384;                   // output words reserved before each macroblock of the writer
constexpr unsigned kMaxTracks = 8;                   // G4
constexpr unsigned kMaxSkippedList = 4096;           // implementation limit for the header block's skipped list

inline unsigned bitlen(uint32_t v) { return v ? 32u - unsigned(__builtin_clz(v)) : 0u; }

// ---------------------------------------------------------------------------------------------------------------
// Binary range coder (4.1)
// ---------------------------------------------------------------------------------------------------------------
struct Rc {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;
    uint32_t code = 0;
    uint32_t range = 0xFFFFFFFFu;

    void init(const uint8_t* d, size_t l) {
        data = d;
        len = l;
        code = 0;
        for (size_t i = 0; i < 4; i++) code = (code << 8) | (i < l ? d[i] : 0u);
        range = 0xFFFFFFFFu;
        pos = 4;
    }
};

__attribute__((noinline, cold)) void rc_overrun() { fail("range coder overrun"); }

inline uint32_t next_byte(Rc& r) {
    uint32_t b = r.pos < r.len ? r.data[r.pos] : 0u;
    r.pos++;
    if (__builtin_expect(r.pos > r.len + 8, 0)) rc_overrun();
    return b;
}

// One binary decision on a probability cell stored as (p ^ 0x8000); p = P(bit = 0) * 65536.
__attribute__((always_inline)) inline int decide(Rc& r, uint16_t* cell) {
    uint32_t range = r.range, code = r.code;
    while (__builtin_expect(range < 0x01000000u, 0)) {
        code = (code << 8) | next_byte(r);
        range <<= 8;
    }
    uint32_t p = uint32_t(*cell) ^ 0x8000u;
    uint32_t bound = uint32_t((uint64_t(range) * p) >> 16);
    int bit;
    if (code < bound) {
        bit = 0;
        range = bound;
        p += (0xFFFFu - p) >> 6;
    } else {
        bit = 1;
        code -= bound;
        range -= bound;
        p -= p >> 6;
    }
    *cell = uint16_t(p ^ 0x8000u);
    r.range = range;
    r.code = code;
    return bit;
}

// The same decision without a data-dependent branch (for decisions whose result is data, not control flow, and is hard
// to predict): the bit selects the new range / code / probability with masks.
__attribute__((always_inline)) inline uint32_t decide_bl(Rc& r, uint16_t* cell) {
    uint32_t range = r.range, code = r.code;
    while (__builtin_expect(range < 0x01000000u, 0)) {
        code = (code << 8) | next_byte(r);
        range <<= 8;
    }
    const uint32_t p = uint32_t(*cell) ^ 0x8000u;
    const uint32_t bound = uint32_t((uint64_t(range) * p) >> 16);
    const uint32_t bit = code >= bound;
    const uint32_t m = 0u - bit;                       // all ones when bit == 1
    const uint32_t up = p + ((0xFFFFu - p) >> 6);      // new p after a 0
    const uint32_t dn = p - (p >> 6);                  // new p after a 1
    const uint32_t np = up + ((dn - up) & m);
    r.code = code - (bound & m);
    r.range = bound + ((range - bound - bound) & m);   // bit ? range - bound : bound
    *cell = uint16_t(np ^ 0x8000u);
    return bit;
}

[[noreturn]] __attribute__((noinline, cold)) void fail_r1() { fail("model index out of range"); }

// Start loading the cell at byte offset `off` (any value: a prefetch never faults, and no pointer is formed).
__attribute__((always_inline)) inline void prefetch(const uint16_t* T, uint64_t off) {
    __builtin_prefetch(reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(T) + static_cast<uintptr_t>(off)));
}

// Decisions on the flat table with a private copy of the range coder state: hot loops work on a local Dec so that the
// compiler can keep code/range/pos in registers (stores to the record buffers would otherwise force reloads).
// kChecked = false skips the R1 range test; it is only used where the offsets are statically known to be in range.
template <bool kChecked>
struct Dec {
    Rc rc;
    uint16_t* T;
    __attribute__((always_inline)) inline unsigned operator()(uint64_t off) {
        if (kChecked && __builtin_expect(off >= kTableBytes, 0)) fail_r1();
        return unsigned(decide(rc, T + (off >> 1)));
    }
    // branch-free variant for data decisions
    __attribute__((always_inline)) inline unsigned bl(uint64_t off) {
        if (kChecked && __builtin_expect(off >= kTableBytes, 0)) fail_r1();
        return unsigned(decide_bl(rc, T + (off >> 1)));
    }
    // k-bit binary tree (4.2): returns 2^k + the k-bit value
    __attribute__((always_inline)) inline uint32_t tree(uint64_t base, unsigned k) {
        uint32_t node = 1;
        for (unsigned i = 0; i < k; i++) node = 2 * node + bl(base + 2 * uint64_t(node));
        return node;
    }
    // number of 0 decisions before the first 1; fails if above zmax
    __attribute__((always_inline)) inline uint32_t unary(uint64_t base, uint32_t zmax) {
        uint32_t z = 0;
        while ((*this)(base + 2 * uint64_t(z)) == 0) {
            z++;
            if (z > zmax) fail("class limit");
        }
        return z;
    }
};

// Number coder (4.3): P points at 69 cells (zero-initialised = probability 0x8000), hist is the 2-bit sign history.
int64_t number(Rc& r, uint16_t* P, uint32_t& hist) {
    if (decide(r, P)) return 0;
    uint32_t s = uint32_t(decide(r, P + 1 + hist));
    hist = ((hist << 1) | s) & 3;
    uint32_t node = 1;
    for (int i = 0; i < 5; i++) node = 2 * node + uint32_t(decide(r, P + 5 + node));
    uint32_t e = node & 31;
    uint64_t m = 0;
    uint32_t ctx = 1;
    for (uint32_t i = 0; i < e; i++) {
        uint32_t b = uint32_t(decide(r, P + 0x25 + ctx));
        m |= uint64_t(b) << i;
        ctx = (ctx < 16) ? 2 * ctx + b : (ctx & 0x1E) + b;
    }
    uint64_t v = (uint64_t(1) << e) + m;
    return s ? -int64_t(v) : int64_t(v);
}

struct NumberCoder {
    uint16_t P[69] = {};
    uint32_t hist = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// Header block (5)
// ---------------------------------------------------------------------------------------------------------------
struct Header {
    uint8_t hdr[48];
    uint32_t g1[kMaxTracks] = {}, g2[kMaxTracks] = {}, g3[kMaxTracks] = {};   // audio descriptor words, one per track
    uint32_t nframes = 0, width = 0, height = 0, flags = 0, ntracks = 0;
    std::vector<uint32_t> raw;         // frame index, nframes + 1 entries
};

inline uint32_t rd32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

void put32(std::vector<uint8_t>& o, uint32_t v) {
    uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
    o.insert(o.end(), b, b + 4);
}

struct Geom;
void check_header_fields(const Header& h);

void decode_header_block(const uint8_t* data, size_t len, Header* h) {
    Rc rc;
    rc.init(data, len);
    std::unique_ptr<uint16_t[]> P(new uint16_t[0x484]());
    uint16_t* const p = P.get();
    auto chain = [&](unsigned nbits, uint32_t& c) {
        uint32_t v = 0;
        for (unsigned i = 0; i < nbits; i++) {
            uint32_t b = uint32_t(decide(rc, p + 0x40 + c));
            c = ((c << 1) | b) & 3;
            v = (v << 1) | b;
        }
        return v;
    };
    // 1. skipped list
    for (unsigned count = 0;; count++) {
        if (count >= kMaxSkippedList) fail("header list too long");
        uint32_t node = 1;
        for (int i = 0; i < 6; i++) node = 2 * node + uint32_t(decide(rc, p + node));
        if ((node & 63) == 0) break;
    }
    // 2. file header: 44 bytes, check, 4 more bytes (one history chain throughout)
    uint32_t c = 0;
    for (int i = 0; i < 44; i++) h->hdr[i] = uint8_t(chain(8, c));
    if (std::memcmp(h->hdr, "KB2", 3) != 0 || (h->hdr[3] != 'j' && h->hdr[3] != 'n')) fail("not a supported Bink 2 file");
    for (int i = 44; i < 48; i++) h->hdr[i] = uint8_t(chain(8, c));
    // 3. fields
    h->nframes = rd32(h->hdr + 8);
    h->width = rd32(h->hdr + 0x14);
    h->height = rd32(h->hdr + 0x18);
    h->flags = rd32(h->hdr + 0x24);
    h->ntracks = rd32(h->hdr + 0x28);
    check_header_fields(*h);
    // 4. audio descriptors: the three groups in order, each for ALL tracks before the next group. The history variable
    // of a group starts at 0 once and carries over from track to track; the probability cells are shared by all tracks.
    {
        uint32_t c0 = 0;
        for (uint32_t t = 0; t < h->ntracks; t++) h->g1[t] = chain(32, c0);
        uint32_t c2 = 0;
        for (uint32_t t = 0; t < h->ntracks; t++) {
            uint32_t lo = 1, hi = 1;
            for (int i = 0; i < 8; i++) lo = 2 * lo + uint32_t(decide(rc, p + 0x44 + lo));
            lo &= 255;
            for (int i = 0; i < 8; i++) hi = 2 * hi + uint32_t(decide(rc, p + 0x144 + hi));
            hi &= 255;
            uint32_t rate = lo | (hi << 8);
            uint32_t flags = chain(16, c2);
            h->g2[t] = rate | (flags << 16);
        }
        uint32_t c4 = 0;
        for (uint32_t t = 0; t < h->ntracks; t++) h->g3[t] = chain(32, c4);
    }
    // 5. frame index
    h->raw.reserve(std::min<size_t>(size_t(h->nframes) + 1, 1u << 16));
    uint32_t prev = 0;
    for (uint64_t k = 0; k <= h->nframes; k++) {
        uint32_t pb = 0, v = 0;
        for (unsigned j = 0; j < 32; j++) {
            uint32_t b = uint32_t(decide(rc, p + 0x444 + 2 * j + pb));
            pb = b;
            v = (v << 1) | b;
        }
        prev += v;
        h->raw.push_back(prev);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Geometry (6)
// ---------------------------------------------------------------------------------------------------------------
struct Geom {
    uint32_t width = 0, height = 0, ph = 0, ncols = 0, nrows = 0, nslices = 0;
    uint32_t nrow_bits = 0, ncol_bits = 0;
    bool alpha = false;
    uint32_t bnd[8] = {};
};

void check_header_fields(const Header& h) {
    if (h.nframes > (1u << 24)) fail("too many frames");
    if (h.width < 1 || h.width > 16384 || h.height < 1 || h.height > 16384) fail("bad frame size");
    if ((h.flags & ~0x00140013u) != 0 || (h.flags & 0x12u) != 0x12u) fail("unsupported header flags");
    if (h.ntracks > kMaxTracks) fail("unsupported audio track count");
    if (((h.height + 31) & ~31u) < 128) fail("frame too small");
}

Geom derive_geometry(const Header& h) {
    Geom g;
    g.width = h.width;
    g.height = h.height;
    g.alpha = (h.flags & 0x100000u) != 0;
    g.nslices = (h.flags & 3) == 2 ? 4 : 8;
    g.ph = (h.height + 31) & ~31u;
    g.ncols = (h.width + 31) >> 5;
    g.nrows = g.ph / 32;
    g.nrow_bits = ((h.height + 15) & ~15u) / 8 - 1;
    g.ncol_bits = ((h.width + 31) & ~31u) / 8 - 1;
    uint32_t acc = 0;
    for (uint32_t j = 0; j + 1 < g.nslices; j++) {
        acc = acc + ((((g.ph - 1 - acc) / (g.nslices - j)) + 32) & ~31u);
        if (acc >= g.ph) fail("bad slice geometry");
        g.bnd[j] = acc;
    }
    g.bnd[g.nslices - 1] = g.ph;
    return g;
}

// ---------------------------------------------------------------------------------------------------------------
// Growable byte buffer for the records. put_* do not check the capacity: the model reserves kMbReserve bytes before
// every macroblock (a macroblock writes far less than that to any record).
// ---------------------------------------------------------------------------------------------------------------
class Buf {
public:
    Buf() = default;
    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;
    ~Buf() { std::free(p_); }
    void clear() { n_ = 0; }
    size_t size() const { return n_; }
    const uint8_t* data() const { return p_; }
    void reserve_more(size_t extra) {
        if (cap_ - n_ < extra) grow(extra);
    }
    uint8_t* wp() { return p_ + n_; }                   // raw write pointer (capacity reserved by the caller)
    void set_wp(uint8_t* p) { n_ = size_t(p - p_); }
    void put_u8(uint32_t v) { p_[n_++] = uint8_t(v); }
    void put_u32(uint32_t v) {
        p_[n_] = uint8_t(v);
        p_[n_ + 1] = uint8_t(v >> 8);
        p_[n_ + 2] = uint8_t(v >> 16);
        p_[n_ + 3] = uint8_t(v >> 24);
        n_ += 4;
    }

private:
    void grow(size_t extra) {
        size_t want = n_ + extra;
        size_t nc = std::max<size_t>(cap_ * 2, std::max<size_t>(want, 65536));
        uint8_t* np = static_cast<uint8_t*>(std::realloc(p_, nc));
        if (!np) throw std::bad_alloc();
        p_ = np;
        cap_ = nc;
    }
    uint8_t* p_ = nullptr;
    size_t n_ = 0, cap_ = 0;
};

// Bounds-checked reader of one record (R4).
struct Cur {
    const uint8_t* p = nullptr;
    const uint8_t* e = nullptr;
    explicit Cur(const Buf& b) : p(b.data()), e(b.data() + b.size()) {}
    uint32_t u8() {
        if (p >= e) fail("record underrun");
        return *p++;
    }
    int32_t s16() {
        if (e - p < 2) fail("record underrun");
        int32_t v = int16_t(uint16_t(p[0] | (p[1] << 8)));
        p += 2;
        return v;
    }
    bool done() const { return p == e; }
};

// ---------------------------------------------------------------------------------------------------------------
// Bit writer (9.1)
// ---------------------------------------------------------------------------------------------------------------
struct BitWriter {
    BitWriter() = default;
    BitWriter(const BitWriter&) = delete;
    BitWriter& operator=(const BitWriter&) = delete;
    ~BitWriter() { std::free(base_); }

    void reset() {
        wp_ = base_;
        acc_ = 0;
        cnt_ = 0;
    }
    size_t words() const { return size_t(wp_ - base_); }
    const uint32_t* data() const { return base_; }
    // makes room for `n` more words (plus one slack word that put() may scribble on)
    void ensure(size_t n) {
        if (size_t(end_ - wp_) >= n + 1) return;
        size_t used = words();
        size_t nc = std::max<size_t>((end_ - base_) * 2, used + n + 1 + 4096);
        uint32_t* nb = static_cast<uint32_t*>(std::realloc(base_, nc * sizeof(uint32_t)));
        if (!nb) throw std::bad_alloc();
        base_ = nb;
        wp_ = nb + used;
        end_ = nb + nc;
    }
    // put(n, v) of 9.1, exactly, for n in 1..32 and ANY v: bits of v above n are not masked, they are added into
    // the accumulator / carried into the next word. (acc + (v << cnt) wraps modulo 2^32; the part of v << cnt that
    // leaves bit 31 becomes the new accumulator.) The caller guarantees room (ensure()).
    __attribute__((always_inline)) inline void put(uint32_t n, uint32_t v) {
        const uint64_t y = uint64_t(v) << cnt_;
        const uint32_t lo = acc_ + uint32_t(y);
        const uint32_t hi = uint32_t(y >> 32);
        *wp_ = lo;                                  // only kept if the word is complete
        const bool full = cnt_ + n > 32;            // a word that is exactly full is flushed by the NEXT put
        wp_ += full;
        acc_ = full ? hi : lo;
        cnt_ = full ? cnt_ + n - 32 : cnt_ + n;
    }
    // Two puts in one: exactly equal to put(n1, v1); put(n2, v2) when v1 < 2^n1, v2 < 2^n2 (1 <= n1, n2).
    __attribute__((always_inline)) inline void put2(uint32_t n1, uint32_t v1, uint32_t n2, uint32_t v2) {
        if (n1 + n2 <= 32) {
            put(n1 + n2, v1 | (v2 << n1));
        } else {
            put(n1, v1);
            put(n2, v2);
        }
    }
    void end_slice() {
        *wp_++ = acc_;
        acc_ = 0;
        cnt_ = 0;
    }

private:
    uint32_t* base_ = nullptr;
    uint32_t* wp_ = nullptr;
    uint32_t* end_ = nullptr;
    uint32_t acc_ = 0;
    uint32_t cnt_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// The flat probability table (7.1): kTableBytes of zero-filled, lazily committed memory, aligned to 2 MiB so that every
// small context tree stays inside one cache line. For big streams the kernel is asked for transparent huge pages (the
// table is accessed at random; this gains about 2.5 %); small streams explicitly keep the 4 KiB pages, so only the
// touched pages are resident (a few MB for the smallest vectors).
// ---------------------------------------------------------------------------------------------------------------
class Table {
public:
    explicit Table(bool huge) {
        constexpr size_t kAlign = size_t(2) << 20;
        const size_t sz = (size_t(kTableBytes) + kAlign - 1) & ~(kAlign - 1);
#if defined(__linux__)
        void* m = mmap(nullptr, sz + kAlign, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m == MAP_FAILED) throw std::bad_alloc();
        map_ = m;
        map_len_ = sz + kAlign;
        p_ = reinterpret_cast<uint16_t*>((reinterpret_cast<uintptr_t>(m) + kAlign - 1) & ~(uintptr_t(kAlign) - 1));
        // Explicit either way: with system-wide "always" huge pages a sparsely touched table of a small stream would
        // otherwise commit 2 MiB per touched region (measured: 40 MB instead of 4 MB resident for a 4.6 KB stream).
#if defined(MADV_HUGEPAGE) && defined(MADV_NOHUGEPAGE)
        madvise(p_, sz, huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
#endif
#else
        (void)huge;
        map_ = std::calloc(sz + kAlign, 1);
        if (!map_) throw std::bad_alloc();
        p_ = reinterpret_cast<uint16_t*>((reinterpret_cast<uintptr_t>(map_) + kAlign - 1) & ~(uintptr_t(kAlign) - 1));
#endif
    }
    ~Table() {
#if defined(__linux__)
        if (map_) munmap(map_, map_len_);
#else
        std::free(map_);
#endif
    }
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;
    uint16_t* data() const { return p_; }

private:
    void* map_ = nullptr;
    size_t map_len_ = 0;
    uint16_t* p_ = nullptr;
};

// ---------------------------------------------------------------------------------------------------------------
// Model constants (7.9)
// ---------------------------------------------------------------------------------------------------------------
constexpr uint64_t S_L = 0xE36260, S_C = 0x1BF6C60, S_A = 0x75860;
constexpr uint64_t S_IL = 0x3798060, S_IC = 0x4558A60, S_IA = 0x29D7660;

// Largest byte offset (plus 1) that any decision of a plane group on set S can reach when the quantiser value q4 is at
// most `q4max` and every other context variable is at its structural maximum (class register <= 13, f <= 2, colx <= 120,
// block class pc <= 6, DC class <= 14, AC class <= 17, ...). Used to run the groups without the per-decision range
// test (R1) whenever q4 is small enough; larger q4 (only on corrupt data) take the checked path.
constexpr uint64_t bitlen_c(uint64_t v) {
    uint64_t n = 0;
    while (v) {
        n++;
        v >>= 1;
    }
    return n;
}
constexpr uint64_t max_plane_offset(uint64_t S, uint64_t q4) {
    const uint64_t qb = bitlen_c(q4);
    uint64_t m = 0;
    auto upd = [&](uint64_t v) {
        if (v > m) m = v;
    };
    upd(S + 2 * (13 * 0x200 + 120 + qb * 0x2000 + 2 * 0x80 + 6));                              // count flag
    upd(S + 0x20000 + (13 * 0x20 + qb * 0x200 + 2 * 8) * 0x10 + 6 * 0x10 + 14);                 // count class tree
    upd(S + 0x30000 + 5 * 0x40 + 2 * 0x200 + 62);                                               // count mantissa tree
    upd(S + 0x30600 + 2 * (14 * 0x800 + 0x7FF + 6 * 0x4000));                                   // DC zero flag
    upd(S + 0x70600 + 2 * (15 * 0x800 + 14 * 0x100 + 0xFF + 6 * 0x8000));                       // DC sign
    upd(S + 0xF0600 + (14 * 0x40 + q4 + 6 * 0x200) * 0x10 + 28);                                // DC class (unary)
    upd(S + 0x100600 + q4 * 0x10 + 14 * 0x400 + 6 * 0x2000 + 26);                               // DC mantissa
    upd(S + 0x110600 + 2 * 0x20000 + 63 * 0x20 + 2 * (62 * 0x400 + 15));                        // AC zero flag
    upd(S + 0x190600 + 2 * (6 * 0x400 + 2 * 0x80000 + 62 * 0x2000 + 0x3FF));                    // AC sign
    upd(S + 0x590600 + q4 * 0x4000 + 6 * 0x20 + 7 * 0x100000 + 62 * 0x100 + 34);                // AC class (unary)
    upd(S + 0xD90600 + 17 * 0x1000 + 6 * 0x200 + 2 * ((uint64_t(1) << 13) - 1));                // AC mantissa tree
    return m + 2;
}
// Largest q4 (searched up to 4096) with max_plane_offset <= kTableBytes.
constexpr uint32_t plane_q4_limit(uint64_t S) {
    uint32_t lim = 0;
    for (uint32_t q = 8; q <= 4096; q++) {
        if (max_plane_offset(S, q) > kTableBytes) break;
        lim = q;
    }
    return lim;
}
constexpr uint32_t kLimL = plane_q4_limit(S_L), kLimC = plane_q4_limit(S_C), kLimA = plane_q4_limit(S_A);
constexpr uint32_t kLimIL = plane_q4_limit(S_IL), kLimIC = plane_q4_limit(S_IC), kLimIA = plane_q4_limit(S_IA);
// the model's quantiser registers reach 251 on valid streams (intra) and 36 (inter)
static_assert(kLimL >= 255 && kLimC >= 255 && kLimA >= 255, "intra groups must run unchecked for every valid q");
static_assert(kLimIL >= 255 && kLimIC >= 150 && kLimIA >= 150, "inter groups must run unchecked for every valid q");

// Motion and block-type decisions use bounded registers only (nbr <= 1023, hsplit <= 15, motion state fields <= 15 / 7 /
// 15, context mc <= 15), so their offsets are always inside the table: no R1 test is needed.
constexpr uint64_t kBlockTypeMax = 1023 * 8 + 2 * 3;
constexpr uint64_t kSplitMax = 0x52F9060 + 2 * (15 * 0x400 + 1023 + 0x4000);
constexpr uint64_t mv_max_offset(uint64_t B) {
    uint64_t m = 0;
    auto upd = [&](uint64_t v) {
        if (v > m) m = v;
    };
    upd(B + 2 * (0x10 + 15 * 0x200 + 15 * 0x2000 + 15 + 15 * 0x20));                    // zero flag
    upd(B + 0x40000 + 2 * (7 + 15 * 8));                                                 // sign
    upd(B + 15 * 0x200 + 1 * 0x2000 + 15 * 0x20 + 15 * 0x4000 + 0x40100 + 30);           // class tree
    upd(B + 15 * 0x20 + 15 * 0x2000 + 15 * 0x200 + 0x80100 + 2 * 14);                    // mantissa bits (class <= 15)
    return m + 2;
}
static_assert(kBlockTypeMax < 0x2000, "block type decisions stay below the frame flag cells");
static_assert(kSplitMax + 2 <= kTableBytes, "split flag in range");
static_assert(mv_max_offset(0x5309060) <= kTableBytes && mv_max_offset(0x53A9160) <= kTableBytes, "motion tables in range");

// Bits of an AC coefficient magnitude a (9.9 value()): `bits` of length `len`; the sign bit follows at bit `len`.
// Tabulated for a < 64; larger magnitudes are computed.
struct ValCode {
    uint32_t bits;
    uint32_t len;
};
constexpr ValCode make_val_code(uint32_t a) {
    if (a < 4) {
        constexpr uint8_t small[4] = {0, 0, 1, 3};
        return ValCode{small[a], a};
    }
    const uint32_t u = a - 2;
    uint32_t n = 0;
    for (uint32_t t = u; t; t >>= 1) n++;
    return ValCode{((2u << n) - 1) | ((u & ((1u << (n - 1)) - 1)) << (n + 2)), 2 * n + 1};
}
struct ValTable {
    ValCode e[64];
    constexpr ValTable() : e() {
        for (uint32_t a = 0; a < 64; a++) e[a] = make_val_code(a);
    }
};
constexpr ValTable kValTable;
static_assert(kAcSmall[2] == 1 && kAcSmall[3] == 3 && kAcSmall[0] == 0 && kAcSmall[1] == 0, "value table assumes the small codes");

inline uint32_t clamp3(uint32_t n) { return std::min<uint32_t>(std::max<uint32_t>(n, 1), 13); }

struct Pair {
    uint8_t qi = 0, qp = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// The decoder state of one stream
// ---------------------------------------------------------------------------------------------------------------
class Decoder {
public:
    Decoder(const Geom& g, bool huge_pages) : g_(g), table_(huge_pages) {
        T_ = table_.data();
        rowbits_.assign((g.nrow_bits + 7) / 8, 0);
        colbits_.assign((g.ncol_bits + 7) / 8, 0);
        qrow_.assign(2 * (size_t(g.ncols) + 1), 0);
        tabove_.assign(size_t(g.ncols) + 3, 0);
        sabove_.assign(size_t(g.ncols) + 3, 0);
        pairs_[0].assign(size_t(g.ncols) + 1, Pair());
        pairs_[1].assign(size_t(g.ncols) + 1, Pair());
        std::memset(prevoff_, 0, sizeof prevoff_);
        std::memset(hoff_, 0, sizeof hoff_);
    }
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    // Decodes one video chunk and writes the frame's bytes (frame header words and slice words) to *out.
    void frame(const uint8_t* chunk, size_t len, bool key, std::vector<uint8_t>* out) {
        model_frame(chunk, len, key);
        write_frame(key, out);
    }

private:
    // ===== model half (7) ==========================================================================================
    struct Regs {
        uint32_t q = 16, q2 = 16;
        uint32_t h3 = 0, h5 = 0, pq = 0, h3b = 0, h5b = 0, pqb = 0;
        uint32_t HL = 0, hL = 0, HA = 0, hA = 0, HU = 0, hU = 0, HV = 0, hV = 0;
        uint32_t HIL = 0, hIL = 0, HIA = 0, hIA = 0, HIU = 0, hIU = 0, HIV = 0, hIV = 0;
        uint32_t hc = 4, nbr = 0, hsplit = 0;
        uint32_t MX[3] = {0, 0, 0}, MY[3] = {0, 0, 0};
    };

    // decision on the flat table at a byte offset (4.2); R1 is the memory-safety guard of the whole model
    inline int dec(uint64_t off) {
        if (__builtin_expect(off >= kTableBytes, 0)) fail_r1();
        return decide(rc_, T_ + (off >> 1));
    }

    inline uint32_t mant_tree(uint64_t base, unsigned k) {
        uint32_t node = 1;
        for (unsigned i = 0; i < k; i++) node = 2 * node + uint32_t(dec(base + 2 * uint64_t(node)));
        return node;
    }

    void model_frame(const uint8_t* chunk, size_t len, bool key) {
        rc_.init(chunk, len);
        for (int i = 1; i <= 9; i++) rec_[i].clear();
        frame_flags_ = 0;
        uint32_t prev = 0;
        for (uint32_t j = 0; j < 32; j++) {
            prev = uint32_t(dec(0x2000 + 4 * uint64_t(j) + 2 * uint64_t(prev)));
            frame_flags_ = (frame_flags_ << 1) | prev;
        }
        if (!(frame_flags_ & 0x40000)) fail("unsupported frame flags");
        rec_[3].reserve_more(4096);
        rec_[3].put_u32(frame_flags_);
        for (uint32_t k = 1; k < g_.nslices; k++) {
            int64_t v = number(rc_, T_ + 0x1040, hoff_[k]);   // cells at byte offset 0x2080
            prevoff_[k] += uint32_t(v);
            rec_[3].put_u32(prevoff_[k]);
        }
        if (frame_flags_ & 0x10000) {
            if (!(frame_flags_ & 0x8000)) flag_array(0x2C5C, 0x2C5E, g_.nrow_bits, rowbits_);
            if (!(frame_flags_ & 0x4000)) flag_array(0x305E, 0x3060, g_.ncol_bits, colbits_);
        }
        std::fill(tabove_.begin(), tabove_.end(), 0);
        std::fill(sabove_.begin(), sabove_.end(), 0);
        for (uint32_t y = 0; y < g_.ph; y += 32) {
            R_ = Regs();
            for (uint32_t col = 0; col < g_.ncols; col++) {
                for (int i = 1; i <= 9; i++) rec_[i].reserve_more(kMbReserve);
                if (key) intra_macroblock(0);
                else inter_frame_macroblock(col);
                macroblock_end(col, y);
                size_t total = 0;
                for (int i = 1; i <= 9; i++) total += rec_[i].size();
                if (total > kMaxRecords) fail("records too large");
            }
        }
    }

    void flag_array(uint64_t first, uint64_t data, uint32_t count, std::vector<uint8_t>& prevbits) {
        uint32_t mode = uint32_t(dec(first));
        rec_[3].put_u8(mode);
        uint32_t hist = 0;
        size_t i = 0;
        uint32_t left = count;
        while (left > 0) {
            uint32_t nb = std::min<uint32_t>(left, 8);
            uint32_t old = prevbits[i], val = 0;
            for (uint32_t t = 0; t < nb; t++) {
                uint32_t b = uint32_t(dec(data + 2 * (256 * uint64_t(old & 1) + hist)));
                old >>= 1;
                hist = ((hist << 1) | b) & 0xFF;
                val |= b << t;
            }
            prevbits[i] = uint8_t(val);
            rec_[3].put_u8(val);
            i++;
            left -= nb;
        }
    }

    // ---- 7.5 inter frame macroblock
    void inter_frame_macroblock(uint32_t col) {
        Regs& R = R_;
        Dec<false> D{rc_, T_};   // all offsets of this part are statically in range (see kBlockTypeMax, kSplitMax, mv_max_offset)
        uint64_t nb8 = uint64_t(R.nbr) * 8;
        uint32_t t1 = D(nb8);
        uint32_t t2 = D(nb8 + 2 * (2 + uint64_t(t1)));
        uint32_t type = 2 * t1 + t2;
        rec_[1].put_u8(type);
        uint32_t a0 = tabove_[col], a1 = tabove_[col + 1], a2 = tabove_[col + 2];
        uint32_t fabove = sabove_[col];
        tabove_[col] = uint8_t(type);
        R.nbr = a2 * 0x10 + a1 * 4 + (R.nbr & 3) * 0x100 + a0 * 0x40 + type;
        uint32_t colx = (R.nbr >> 3) & ~7u;
        if ((type & 2) == 0) {
            rc_ = D.rc;
            R.MX[2] = 0xF;
            R.MY[2] = 0xF;
            sabove_[col] = 1;
            if (type == 0) intra_macroblock(colx);
        } else {
            uint32_t s = D(0x52F9060 + 2 * (uint64_t(R.hsplit) * 0x400 + R.nbr + uint64_t(fabove) * 0x4000));
            R.hsplit = ((R.hsplit << 1) | s) & 15;
            sabove_[col] = uint8_t(s);
            uint32_t nv = s ? 1 : 4;
            uint32_t mc = R.nbr >> 6;
            int32_t xs[4], ys[4];
            for (uint32_t i = 0; i < nv; i++) {
                xs[i] = mv_component(D, 0x5309060, mc, R.MX, s, 0);
                ys[i] = mv_component(D, 0x53A9160, mc, R.MY, s, R.MX[2]);
            }
            rc_ = D.rc;
            uint8_t* r2 = rec_[2].wp();
            *r2++ = uint8_t(s);
            for (uint32_t i = 0; i < nv; i++) {
                r2[0] = uint8_t(xs[i]);
                r2[1] = uint8_t(uint32_t(xs[i]) >> 8);
                r2 += 2;
            }
            for (uint32_t i = 0; i < nv; i++) {
                r2[0] = uint8_t(ys[i]);
                r2[1] = uint8_t(uint32_t(ys[i]) >> 8);
                r2 += 2;
            }
            rec_[2].set_wp(r2);
            if (type == 3) inter_residue(colx, R.nbr);
        }
    }

    template <class D>
    __attribute__((always_inline)) static inline int32_t mv_component(D& d, uint64_t B, uint32_t mc, uint32_t* st, uint32_t s, uint32_t p6) {
        uint32_t z = d(B + 2 * (uint64_t(s) * 0x10 + uint64_t(mc) * 0x200 + uint64_t(p6) * 0x2000 + st[0] + uint64_t(st[2]) * 0x20));
        if (z == 1) {
            st[0] = ((st[0] << 1) | 1) & 15;
            st[2] = 0;
            st[1] = (st[1] << 1) & 7;
            return 0;
        }
        st[0] = (st[0] << 1) & 15;
        uint32_t sg = d.bl(B + 0x40000 + 2 * (uint64_t(st[1]) + uint64_t(mc) * 8));
        st[1] = ((st[1] << 1) | sg) & 7;
        uint32_t cl = d.tree(B + uint64_t(mc) * 0x200 + uint64_t(s) * 0x2000 + uint64_t(st[2]) * 0x20 + uint64_t(p6) * 0x4000 + 0x40100,
                             4) & 15;
        st[2] = cl;
        uint32_t mag;
        if (cl == 0) {
            mag = 1;
        } else {
            uint32_t m = 0;
            const uint64_t mb = B + uint64_t(mc) * 0x20 + uint64_t(p6) * 0x2000 + uint64_t(cl) * 0x200 + 0x80100;
            for (uint32_t i = 0; i < cl; i++) m = 2 * m + d.bl(mb + 2 * uint64_t(i));
            mag = (1u << cl) + m;
        }
        if (mag >= 16384) fail("motion component too large");
        return sg ? -int32_t(mag) : int32_t(mag);
    }

    // ---- 7.6 intra macroblock
    uint32_t luma_prelude(uint64_t S, uint32_t H, uint32_t h, Buf& rec) {
        uint64_t ctx = uint64_t(H) * 0x10 + h;
        if (dec(S - 0x20200 + 2 * ctx) == 1) return 2;
        uint32_t f = uint32_t(dec(S - 0x20400 + 2 * ctx));
        rec.put_u8(f);
        return f;
    }

    // chroma group of the model (intra and inter): b1 decision, optional f, plane group; returns nothing, updates H, h
    template <uint64_t S, uint32_t kLim>
    void chroma_model(uint32_t& H, uint32_t& h, uint32_t qb, uint32_t q4, uint32_t HLc, uint64_t colx, Buf& recDC, Buf& recAC) {
        uint64_t ctx = uint64_t(H) * 0x100 + h + uint64_t(q4) * 4 + uint64_t(HLc) * 0x1000;
        uint32_t b1 = uint32_t(dec(S - 0x20000 + 2 * ctx));
        recDC.put_u8(b1);
        h = ((h << 1) | b1) & 3;
        uint32_t f;
        if (b1 == 0) {
            f = uint32_t(dec(S - 0x20400));
            recDC.put_u8(f);
        } else {
            f = 2;
        }
        uint32_t nz = plane_group<S, 4, kLim>(H, qb, q4, f, colx, recDC, recAC);
        H = clamp3(nz);
    }

    void intra_macroblock(uint64_t colx) {
        Regs& R = R_;
        quant_delta(R.q, R.h3, R.h5, R.pq, colx, 0);
        rec_[4].put_u8(R.q & 255);
        uint32_t q4 = std::max<uint32_t>(R.q, 8);
        uint32_t qb = bitlen(q4);
        Buf& dc = rec_[5];
        Buf& ac = rec_[6];
        uint32_t f = luma_prelude(S_L, R.HL, R.hL, dc);
        R.hL = (f + 4 * R.hL) & 15;
        uint32_t nz = plane_group<S_L, 16, kLimL>(R.HL, qb, q4, f, colx, dc, ac);
        R.HL = clamp3(nz);
        chroma_model<S_C, kLimC>(R.HU, R.hU, qb, q4, R.HL, colx, dc, ac);
        chroma_model<S_C, kLimC>(R.HV, R.hV, qb, q4, R.HL, colx, dc, ac);
        if (g_.alpha) {
            f = luma_prelude(S_A, R.HA, R.hA, dc);
            R.hA = (f + 4 * R.hA) & 15;
            nz = plane_group<S_A, 16, kLimA>(R.HA, qb, q4, f, colx, dc, ac);
            R.HA = clamp3(nz);
        }
    }

    // ---- 7.10 type 3 macroblock residue
    void inter_residue(uint64_t colx, uint32_t nbr) {
        Regs& R = R_;
        quant_delta(R.q2, R.h3b, R.h5b, R.pqb, colx, 0x29000);
        rec_[7].put_u8(R.q2 & 255);
        uint32_t q4 = std::max<uint32_t>(R.q2, 8);
        uint32_t qb = bitlen(q4);
        Buf& dc = rec_[8];
        Buf& ac = rec_[9];
        uint32_t f = luma_prelude(S_IL, R.HIL, R.hIL, dc);
        R.hIL = (f + 4 * R.hIL) & 15;
        uint32_t nz = plane_group<S_IL, 16, kLimIL>(R.HIL, qb, q4, f, colx, dc, ac);
        R.HIL = clamp3(nz);
        uint32_t c = uint32_t(dec(0x2997260 + 2 * (uint64_t((nbr >> 5) & ~7u) + R.hc + uint64_t(R.HIL) * 0x20)));
        rec_[7].put_u8(c);
        R.hc = ((R.hc << 1) | c) & 3;
        if (c == 1) {
            chroma_model<S_IC, kLimIC>(R.HIU, R.hIU, qb, q4, R.HIL, colx, dc, ac);
            chroma_model<S_IC, kLimIC>(R.HIV, R.hIV, qb, q4, R.HIL, colx, dc, ac);
        } else {
            R.HIU = R.hIU = R.HIV = R.hIV = 0;
        }
        if (g_.alpha) {
            f = luma_prelude(S_IA, R.HIA, R.hIA, dc);
            R.hIA = (f + 4 * R.hIA) & 15;
            nz = plane_group<S_IA, 16, kLimIA>(R.HIA, qb, q4, f, colx, dc, ac);
            R.HIA = clamp3(nz);
        }
    }

    // ---- 7.7 quantiser smoothing at the end of every macroblock
    void macroblock_end(uint32_t col, uint32_t y) {
        Regs& R = R_;
        uint8_t* qr = qrow_.data();
        if (y == 0) {
            qr[2 * col] = uint8_t(R.q);
            qr[2 * col + 1] = uint8_t(R.q2);
            return;
        }
        uint32_t a = qr[2 * col + 2], b = qr[2 * col];
        uint32_t lo = std::min(a, b), hi = std::max(a, b);
        qr[2 * col] = uint8_t(R.q);
        if (R.q < lo) R.q = lo;
        if (R.q >= hi) R.q = hi;
        a = qr[2 * col + 3];
        b = qr[2 * col + 1];
        lo = std::min(a, b);
        hi = std::max(a, b);
        qr[2 * col + 1] = uint8_t(R.q2);
        if (R.q2 < lo) R.q2 = lo;
        if (R.q2 >= hi) R.q2 = hi;
    }

    // ---- 7.8 quantiser delta
    void quant_delta(uint32_t& Q, uint32_t& h3, uint32_t& h5, uint32_t& pq, uint64_t colx, uint64_t T0) {
        const uint64_t q0 = Q;
        uint32_t delta;
        if (dec(T0 + 0x3460 + 2 * (q0 * 0x80 + h3 + colx)) == 0) {
            h3 = h3 * 2;
            uint32_t sg = uint32_t(dec(T0 + 0x7460 + 2 * (q0 * 0x20 + h5)));
            h5 = h5 * 2 + sg;
            uint32_t nb = mant_tree(T0 + (uint64_t(pq) + q0 * 8 + uint64_t(h5 & 3) * 0x200) * 0x10 + 0x8460, 3) & 7;
            pq = nb;
            uint32_t mag;
            if (nb == 0) mag = 1;
            else mag = mant_tree(T0 + uint64_t(nb) * 0x100 + uint64_t(sg) * 0x80 + q0 * 0x800 + 0xC460, nb);
            delta = sg ? uint32_t(0) - mag : mag;
        } else {
            h3 = h3 * 2 + 1;
            h5 = h5 * 2;
            pq = 0;
            delta = 0;
        }
        h3 &= 7;
        h5 &= 31;
        Q = Q + delta;
    }

    // ---- 7.9 plane group
    template <uint64_t S, uint32_t kNblk, uint32_t kLim>
    uint32_t plane_group(uint32_t H, uint32_t qb, uint32_t q4, uint32_t f, uint64_t colx, Buf& recDC, Buf& recAC) {
        // every offset of the group is below the table end when q4 <= kLim (see max_plane_offset); else test each one
        if (__builtin_expect(q4 <= kLim, 1)) return plane_group_t<S, kNblk, false>(H, qb, q4, f, colx, recDC, recAC);
        return plane_group_t<S, kNblk, true>(H, qb, q4, f, colx, recDC, recAC);
    }

    template <uint64_t S, uint32_t nblk, bool kChecked>
    uint32_t plane_group_t(uint32_t H, uint32_t qb, uint32_t q4, uint32_t f, uint64_t colx, Buf& recDC, Buf& recAC) {
        Dec<kChecked> D{rc_, T_};
        uint8_t* dcp = recDC.wp();
        uint8_t* acp = recAC.wp();
        uint32_t pc = 0, dcc = 6, dhist = 1, dsign = 0, nz = 0;
        const uint64_t cnt_base = S + 2 * (uint64_t(H) * 0x200 + colx + uint64_t(qb) * 0x2000 + uint64_t(f) * 0x80);
        const uint64_t cls_base = S + 0x20000 + (uint64_t(H) * 0x20 + uint64_t(qb) * 0x200 + uint64_t(f) * 8) * 0x10;
        const uint64_t q4u = q4;
        for (uint32_t b = 0; b < nblk; b++) {
            uint32_t cnt;
            if (D(cnt_base + 2 * uint64_t(pc)) == 1) {
                pc = 6;
                cnt = 0;
            } else {
                nz++;
                uint32_t pn = D.tree(cls_base + uint64_t(pc) * 0x10, 3) & 7;
                if (pn >= 6) fail("block count class");
                cnt = (pn == 0) ? 1 : D.tree(S + 0x30000 + uint64_t(pn) * 0x40 + uint64_t(f) * 0x200, pn);
                pc = pn;
            }
            *acp++ = uint8_t(cnt);
            // The cells of the next block's count flag, of this block's DC decisions and of its first AC zero flag are
            // determined now: start loading them while the DC value is decoded.
            const uint64_t dz = S + 0x30600 + 2 * (uint64_t(dcc) * 0x800 + dhist + uint64_t(pc) * 0x4000);
            const uint64_t ds = S + 0x70600 + 2 * (uint64_t(b) * 0x800 + uint64_t(dcc) * 0x100 + dsign + uint64_t(pc) * 0x8000);
            const uint64_t dk = S + 0xF0600 + (uint64_t(dcc) * 0x40 + q4u + uint64_t(pc) * 0x200) * 0x10;
            prefetch(T_, dz);
            prefetch(T_, ds);
            prefetch(T_, dk);
            prefetch(T_, cnt_base + 2 * uint64_t(pc));
            prefetch(T_, S + 0x110600 + uint64_t(f) * 0x20000 + uint64_t(cnt) * 0x20 + 8);
            // DC value
            uint32_t dcs = 2;
            int32_t value;
            if (D(dz) == 0) {
                dhist = dhist * 2;
                uint32_t sg = D.bl(ds);
                dsign = dsign * 2 + sg;
                uint32_t z = D.unary(dk, 14);
                uint32_t mag;
                if (z == 0) {
                    mag = 1;
                } else {
                    uint32_t m = 0;
                    const uint64_t mb = S + 0x100600 + q4u * 0x10 + uint64_t(z) * 0x400 + uint64_t(pc) * 0x2000;
                    for (uint32_t i = 0; i < z; i++) m = 2 * m + D.bl(mb + 2 * uint64_t(i));
                    mag = (1u << z) + m;
                }
                dcc = z;
                dcs = sg;
                value = sg ? -int32_t(mag) : int32_t(mag);
            } else {
                dhist = dhist * 2 + 1;
                dsign = dsign * 2;
                dcc = 7;
                value = 0;
            }
            if (dhist > 0x7FF) dhist = (dhist & 0x3FF) + 0x400;
            dsign &= 0xFF;
            dcp[0] = uint8_t(value);
            dcp[1] = uint8_t(uint32_t(value) >> 8);
            dcp += 2;
            // AC coefficients
            uint32_t s = 4, sh = 0, pk = 0;
            const uint64_t zb = S + 0x110600 + uint64_t(f) * 0x20000 + uint64_t(cnt) * 0x20;
            const uint64_t sb = S + 0x190600 + 2 * (uint64_t(pc) * 0x400 + uint64_t(dcs) * 0x80000);
            const uint64_t cb = S + 0x590600 + q4u * 0x4000 + uint64_t(pc) * 0x20;
            // First coefficient: its sign and class cells (the zero-flag cell was prefetched above).
            prefetch(T_, sb);
            prefetch(T_, cb);
            for (uint32_t i = 0; i < cnt; i++) {
                int32_t v;
                // Software pipelining: the cells of the NEXT coefficient that do not depend on this decision's outcome
                // (its zero-flag line, the sign line for either sign, and the class cells after a zero coefficient
                // (pk = 7) or after the most common value, 1 (pk = 0)) are requested one coefficient ahead.
                prefetch(T_, zb + 2 * (uint64_t(i + 1) * 0x400));
                prefetch(T_, sb + 2 * (uint64_t(i + 1) * 0x2000 + ((sh * 2) & 0x3FF)));
                prefetch(T_, cb + uint64_t(i + 1) * 0x100 + 7 * 0x100000);
                prefetch(T_, cb + uint64_t(i + 1) * 0x100);
                if (D(zb + 2 * (uint64_t(i) * 0x400 + s)) == 0) {
                    s = (s < 5) ? s - (s != 0) : 4;
                    uint32_t sg = D.bl(sb + 2 * (uint64_t(i) * 0x2000 + sh));
                    sh = sh * 2 + sg;
                    uint32_t z = D.unary(cb + uint64_t(pk) * 0x100000 + uint64_t(i) * 0x100, 17);
                    if (z < 5) {
                        v = int32_t(z) + 1;
                        pk = z;
                    } else {
                        pk = (z < 7) ? z : 6;
                        v = 4 + int32_t(D.tree(S + 0xD90600 + uint64_t(z) * 0x1000 + uint64_t(pc) * 0x200, z - 4));
                    }
                    if (sg) v = -v;
                } else {
                    sh = sh * 2;
                    s = (s < 5) ? 5 : s + (s < 15);
                    pk = 7;
                    v = 0;
                }
                sh &= 0x3FF;
                acp[0] = uint8_t(v);
                acp[1] = uint8_t(uint32_t(v) >> 8);
                acp += 2;
            }
        }
        rc_ = D.rc;
        recDC.set_wp(dcp);
        recAC.set_wp(acp);
        return nz;
    }

    // ===== writer half (9) =========================================================================================
    BitWriter w_;

    inline void put(uint32_t n, uint32_t v) { w_.put(n, v); }

    void write_frame(bool key, std::vector<uint8_t>* out) {
        w_.reset();
        w_.ensure(4096);
        Cur c1(rec_[1]), c2(rec_[2]), c4(rec_[4]), c5(rec_[5]), c6(rec_[6]), c7(rec_[7]), c8(rec_[8]), c9(rec_[9]);
        Cur c3(rec_[3]);
        const size_t head = size_t(4) * g_.nslices;
        if (rec_[3].size() < head) fail("record underrun");
        c3.p += head;
        const uint32_t ff = frame_flags_;
        if (ff & 0x10000) {
            if (!(ff & 0x8000)) flag_array_write(c3, g_.nrow_bits);
            if (!(ff & 0x4000)) flag_array_write(c3, g_.ncol_bits);
        }
        uint32_t y = 0;
        uint32_t states[8];
        for (uint32_t sl = 0; sl < g_.nslices; sl++) {
            Pair* cur = pairs_[0].data();
            Pair* oth = pairs_[1].data();
            cur[0].qi = 0x10;
            cur[0].qp = 0x10;
            bool first = true;
            while (y < g_.bnd[sl]) {
                if (out->size() + 4 * w_.words() > kMaxOutput) fail("output too large");
                std::memset(states, 0, sizeof states);
                uint32_t list[4] = {2, 3, 1, 0};
                for (uint32_t x = 0; x < g_.ncols; x++) {
                    w_.ensure(kMbWords);
                    if (key) {
                        intra_mb(cur[x], states, c4, c5, c6);
                    } else {
                        uint32_t type = c1.u8();
                        put_type(type, list);
                        if (type == 0) {
                            intra_mb(cur[x], states, c4, c5, c6);
                        } else if (type == 1) {
                        } else if (type == 2) {
                            motion_vectors(c2);
                        } else if (type == 3) {
                            motion_vectors(c2);
                            inter_mb(cur[x], states, c7, c8, c9);
                        } else {
                            fail("bad block type");
                        }
                    }
                    if (first) {
                        cur[x + 1] = cur[x];
                    } else {
                        uint32_t a = oth[x].qi, b = oth[x + 1].qi;
                        cur[x + 1].qi = uint8_t(std::min(std::max(std::min(a, b), uint32_t(cur[x].qi)), std::max(a, b)));
                        if (!key) {
                            a = oth[x].qp;
                            b = oth[x + 1].qp;
                            cur[x + 1].qp = uint8_t(std::min(std::max(std::min(a, b), uint32_t(cur[x].qp)), std::max(a, b)));
                        }
                    }
                }
                y += 32;
                oth[0] = cur[0];
                if (y >= g_.bnd[sl]) break;
                first = false;
                std::swap(cur, oth);
            }
            w_.end_slice();
        }
        if (!(c1.done() && c2.done() && c3.done() && c4.done() && c5.done() && c6.done() && c7.done() && c8.done() && c9.done()))
            fail("record not fully consumed");
        // frame header (frame flags and slice offsets, verbatim), then the writer's words (little-endian)
        out->insert(out->end(), rec_[3].data(), rec_[3].data() + head);
        append_words_le(*out, w_.data(), w_.words());
        if (out->size() > kMaxOutput) fail("output too large");
    }

    static void append_words_le(std::vector<uint8_t>& out, const uint32_t* ws, size_t n) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        const uint8_t* b = reinterpret_cast<const uint8_t*>(ws);
        out.insert(out.end(), b, b + n * 4);
#else
        size_t at = out.size();
        out.resize(at + n * 4);
        uint8_t* d = out.data() + at;
        for (size_t i = 0; i < n; i++, d += 4) {
            uint32_t v = ws[i];
            d[0] = uint8_t(v);
            d[1] = uint8_t(v >> 8);
            d[2] = uint8_t(v >> 16);
            d[3] = uint8_t(v >> 24);
        }
#endif
    }

    // 9.4
    void put_type(uint32_t t, uint32_t* list) {
        uint32_t l0 = list[0], l1 = list[1], l2 = list[2], l3 = list[3];
        if (t == l0) {
            put(1, 1);
        } else if (t == l1) {
            put(2, 2);
            list[0] = t; list[1] = l0; list[2] = l2; list[3] = l3;
        } else if (t == l2) {
            put(3, 0);
            list[0] = l0; list[1] = t; list[2] = l1; list[3] = 0;
        } else {
            put(3, 4);
            list[0] = l0; list[1] = l1; list[2] = t; list[3] = l2;
        }
    }

    // 9.5. put(6, 2a-10) overflows its field for a >= 37 (value up to 502): put() adds the extra bits, as specified.
    void put_q(int32_t q, uint32_t prev) {
        int32_t d = q - int32_t(prev);
        uint32_t a = uint32_t(d < 0 ? -d : d);
        if (a < 3) {
            put(a + 1, 1u << a);
        } else {
            put(3, 0);
            if (a < 5) put(2, 2 * a - 5);
            else put(6, 2 * a - 10);
        }
        if (d != 0) put(1, d < 0 ? 1 : 0);
    }

    // 9.6
    void intra_mb(Pair& pair, uint32_t* states, Cur& c4, Cur& dc, Cur& ac) {
        int32_t q = int8_t(uint8_t(c4.u8()));
        put_q(q, pair.qi);
        pair.qi = uint8_t(q);
        luma_group(states[0], dc, ac);
        chroma_group(states[1], dc, ac);
        chroma_group(states[2], dc, ac);
        if (g_.alpha) luma_group(states[3], dc, ac);
    }
    void inter_mb(Pair& pair, uint32_t* states, Cur& c7, Cur& dc, Cur& ac) {
        int32_t q = int8_t(uint8_t(c7.u8()));
        put_q(q, pair.qp);
        pair.qp = uint8_t(q);
        luma_group(states[4], dc, ac);
        uint32_t c = c7.u8();
        put(1, c != 0 ? 1 : 0);
        if (c == 0) {
            states[5] = 0;
            states[6] = 0;
        } else {
            chroma_group(states[5], dc, ac);
            chroma_group(states[6], dc, ac);
        }
        if (g_.alpha) luma_group(states[7], dc, ac);
    }

    // Peek at the counts of the next `nblk` blocks of the AC record without moving the cursor: bit b of the result is
    // set when block b is not empty.
    static uint32_t peek_pattern(const Cur& ac, uint32_t nblk) {
        const uint8_t* p = ac.p;
        uint32_t cbp = 0;
        for (uint32_t b = 0; b < nblk; b++) {
            if (p >= ac.e) fail("record underrun");
            uint32_t n = *p;
            cbp |= uint32_t(n != 0) << b;
            size_t step = 1 + 2 * size_t(n);
            if (size_t(ac.e - p) < step) fail("record underrun");   // the block would be read in full below anyway
            p += step;
        }
        return cbp;
    }

    // 9.7
    void luma_group(uint32_t& st, Cur& dc, Cur& ac) {
        uint32_t cbp = peek_pattern(ac, 16);
        uint32_t pop = uint32_t(__builtin_popcount(st & 0xFFFF));
        uint32_t mask, k;
        if (pop < 8) {
            mask = 0;
            k = pop;
        } else {
            mask = 0xFFFF;
            k = 16 - pop;
        }
        uint32_t x = mask ^ cbp;
        put(1, x == 0 ? 1 : 0);
        if (x != 0) {
            if (k < 4) {
                for (uint32_t i = 0; i < 4; i++) {
                    uint32_t nib = (x >> (4 * i)) & 15;
                    if (nib == 0) put(1, 1);
                    else put(5, 2 * nib);
                }
            } else {
                put(16, x);
            }
        }
        uint32_t newst = cbp;
        if (cbp != 0) {
            uint32_t b = dc.u8();
            put(1, b != 0 ? 1 : 0);
            if (b != 0) newst = cbp + (cbp << 16);
        }
        st = newst;
        dc_group(dc, 16);
        uint32_t s = st;
        for (int k2 = 0; k2 < 4; k2++) {
            ac_group(s, ac);
            s >>= 4;
        }
    }

    // 9.8
    void chroma_group(uint32_t& st, Cur& dc, Cur& ac) {
        uint32_t cb = peek_pattern(ac, 4);
        uint32_t u = kChromaMap[st & 15] + (st & 0xF0000);
        uint32_t flag = dc.u8();
        if (flag == 0) {
            put(5, 2 * cb);
            uint32_t b = dc.u8();
            put(1, b != 0 ? 1 : 0);
            u = cb + (b != 0 ? cb << 16 : 0);
        } else {
            put(1, 1);
        }
        st = u;
        dc_group(dc, 4);
        ac_group(u, ac);
    }

    // 9.9. Reads `cnt` DC values (s16) from the record and writes them: one flag bit "any non-zero", then (if set)
    // every value as a unary-like class, an optional mantissa and a sign bit (the sign only for non-zero values).
    void dc_group(Cur& dc, uint32_t cnt) {
        if (size_t(dc.e - dc.p) < 2 * size_t(cnt)) fail("record underrun");
        int32_t v[16];
        uint32_t any = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            v[i] = int16_t(uint16_t(dc.p[2 * i] | (dc.p[2 * i + 1] << 8)));
            any |= uint32_t(v[i]);
        }
        dc.p += 2 * size_t(cnt);
        if (any == 0) {
            put(1, 0);
            return;
        }
        put(1, 1);
        for (uint32_t i = 0; i < cnt; i++) {
            const int32_t x = v[i];
            const uint32_t a = uint32_t(x < 0 ? -x : x);
            const uint32_t sign = x < 0;
            if (a < 4) {
                // a ones then a zero, then the sign of a non-zero value
                if (a == 0) put(1, 0);
                else put(a + 2, ((1u << a) - 1) | (sign << (a + 1)));
            } else {
                const uint32_t u = a - 2, n = bitlen(u);
                const uint32_t lo = (1u << (n + 2)) - 1, hi = u & ((1u << (n - 1)) - 1);
                if (2 * n + 3 <= 32) {
                    put(2 * n + 3, lo | (hi << (n + 3)) | (sign << (2 * n + 2)));
                } else {
                    put(n + 3, lo);
                    put(n - 1, hi);
                    put(1, sign);
                }
            }
        }
    }

    // value(v) of 9.9 as one field: the magnitude code and the sign bit
    __attribute__((always_inline)) static inline void value_bits(int32_t v, uint32_t* bits, uint32_t* len) {
        const uint32_t a = uint32_t(v < 0 ? -v : v), sign = v < 0;
        ValCode c;
        if (__builtin_expect(a < 64, 1)) c = kValTable.e[a];
        else c = make_val_code(a);
        *bits = c.bits | (sign << c.len);
        *len = c.len + 1;
    }

    // 9.9. ac_group: the AC lists of 4 consecutive blocks. A list is written as a sequence of items; each item is a
    // symbol followed by values: "run of r zeros, then a value", "seven non-zero values" or "one value" (see 9.9;
    // this is the same bit sequence as the symbol-at-a-time description there, with `left` replaced by the item type).
    void ac_group(uint32_t state, Cur& ac) {
        const Code* T = (state & 0xFFFF0000u) != 0 ? kAcCodesHi : kAcCodesLo;
        for (int blk = 0; blk < 4; blk++) {
            const uint32_t n = ac.u8();
            if (n == 0) continue;   // an empty block writes nothing at all
            if (n > 63) fail("block count too large");
            if (size_t(ac.e - ac.p) < 2 * size_t(n)) fail("record underrun");
            // P[1..n] = the coefficients, zero beyond n (P[n+1], P[n+2] are read); nzm bit k <=> P[k] != 0 (1 <= k <= n)
            int32_t P[66];
            uint64_t nzm = 0;
            for (uint32_t k = 1; k <= n; k++) {
                int32_t v = int16_t(uint16_t(ac.p[0] | (ac.p[1] << 8)));
                ac.p += 2;
                P[k] = v;
                nzm |= uint64_t(v != 0) << k;
            }
            P[n + 1] = 0;
            P[n + 2] = 0;
            uint32_t pos = 1;   // position of the next coefficient to write
            for (;;) {
                const int32_t v = P[pos];
                uint32_t sn, sl, vb, vl;
                if (v == 0) {
                    // run of zeros starting at pos, then the first non-zero value after it (0 if the list ends first)
                    const uint64_t rest = (nzm >> pos) >> 1;
                    uint32_t next;
                    if (rest) next = pos + 1 + uint32_t(__builtin_ctzll(rest));
                    else next = pos < n ? n + 1 : n + 2;
                    const uint32_t r = next - pos;
                    if (r > 10) {   // sym(12) then put(6, r)
                        sn = T[12].code | (r << T[12].len);
                        sl = T[12].len + 6;
                    } else {
                        sn = T[r + 1].code;
                        sl = T[r + 1].len;
                    }
                    value_bits(P[next], &vb, &vl);
                    w_.put2(sl, sn, vl, vb);
                    pos = next + 1;
                } else if ((((nzm >> pos) >> 1) & 63) == 63) {
                    // seven non-zero coefficients in a row: marker, then the seven values
                    value_bits(v, &vb, &vl);
                    w_.put2(T[0].len, T[0].code, vl, vb);
                    for (uint32_t k = 1; k <= 6; k++) {
                        value_bits(P[pos + k], &vb, &vl);
                        put(vl, vb);
                    }
                    pos += 7;
                } else {
                    // "no zeros skipped", one value
                    value_bits(v, &vb, &vl);
                    w_.put2(T[1].len, T[1].code, vl, vb);
                    pos += 1;
                }
                if (n < pos) break;
            }
            if (pos < 64) put(T[13].len, T[13].code);   // end of block (not written when the list runs to position 63)
        }
    }

    // 9.10
    void motion_vectors(Cur& c2) {
        uint32_t s = c2.u8();
        put(1, s != 0 ? 1 : 0);
        uint32_t nv = s ? 1 : 4;
        for (int comp = 0; comp < 2; comp++) {
            for (uint32_t i = 0; i < nv; i++) {
                int32_t v = c2.s16();
                uint32_t a = uint32_t(v < 0 ? -v : v);
                if (a < 8) {
                    const Code& c = kMvCodes[v + 7];
                    put(c.len, c.code);
                } else {
                    // put(hb + 2, 2^(hb+1)) then put(hb + 1, (v >= 0) + 2 * (a - 2^hb)); 2*hb + 3 <= 29 bits in all
                    const uint32_t hb = bitlen(a) - 1;
                    put(2 * hb + 3, (1u << (hb + 1)) | (((v >= 0 ? 1u : 0u) + 2 * (a - (1u << hb))) << (hb + 2)));
                }
            }
        }
    }

    // 9.11
    void flag_array_write(Cur& c3, uint32_t N) {
        uint32_t mode = c3.u8();
        uint32_t nbytes = (N + 7) / 8;
        uint8_t bytes[512];
        for (uint32_t i = 0; i < nbytes; i++) bytes[i] = uint8_t(c3.u8());
        put(1, mode != 0 ? 1 : 0);
        if (mode == 0) {
            uint32_t left = N;
            for (uint32_t i = 0; i < nbytes; i++) {
                uint32_t nb = std::min<uint32_t>(8, left);
                put(nb, bytes[i]);
                left -= nb;
            }
            return;
        }
        // unpack the bits (with zero guard bits behind the array)
        uint8_t b[4096 + 16];
        for (uint32_t i = 0; i < N; i++) b[i] = (bytes[i >> 3] >> (i & 7)) & 1;
        for (uint32_t i = N; i < N + 16; i++) b[i] = 0;
        uint32_t p = 0, rem = N, md = 0, cur = 0;
        while (rem != 0) {
            uint32_t k = (rem < 4) ? 2 : (rem < 16 ? 4 : 5);
            uint32_t maxrun = (1u << k) - 1;
            uint32_t wl = (md == 3) ? k : k + 1;
            if (md == 3) cur ^= 1;
            else cur = b[p];
            p += 1;
            uint32_t rest = rem - 1;
            wl = std::min(wl, rest);
            bool same = true;
            for (uint32_t i = 0; i < wl; i++)
                if (b[p + i] != cur) {
                    same = false;
                    break;
                }
            if (same) {
                put(1, 1);
                if (md != 3) put(1, cur);
                p += wl;
                uint32_t rem2 = rest - wl;
                if (rem2 == 0) return;
                uint32_t L = std::min(rem2, maxrun), ext = 0;
                while (ext < L && b[p] == cur) {
                    p++;
                    ext++;
                }
                md = (ext < L) ? 3 : 1;
                put(k, ext);
                rem = rem2 - ext;
            } else {
                put(1, 0);
                if (md != 3) put(1, cur);
                uint32_t nb = std::min<uint32_t>(rest, 4), bits = 0;
                for (uint32_t i = 0; i < nb; i++) bits |= uint32_t(b[p + i]) << i;
                put(nb, bits);
                p += nb;
                rem = rest - nb;
                md = 2;
            }
        }
    }

    // ===== state ===================================================================================================
    Geom g_;
    Table table_;
    uint16_t* T_ = nullptr;
    Rc rc_;
    Regs R_;
    Buf rec_[10];   // rec_[1..9]; rec_[0] unused (audio is handled by the caller)
    uint32_t frame_flags_ = 0;
    uint32_t prevoff_[8];
    uint32_t hoff_[8];
    std::vector<uint8_t> rowbits_, colbits_, qrow_, tabove_, sabove_;
    std::vector<Pair> pairs_[2];
};

// ---------------------------------------------------------------------------------------------------------------
// Top level (3)
// ---------------------------------------------------------------------------------------------------------------
void decode_stream(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    // 3.1 outer layout, 3.2 compressed block
    if (n < 4 || std::memcmp(in, "BPK\x02", 4) != 0) fail("bad magic");
    if (n < 5) fail("no tag byte");
    if ((in[4] & 3) != 2) fail("unsupported block tag");
    size_t pos = 5;
    if (n - pos < 4 || std::memcmp(in + pos, "BPK\x01", 4) != 0) fail("bad block magic");
    pos += 4;
    if (n - pos < 1) fail("truncated");
    size_t N = in[pos++];
    if (n - pos < N) fail("truncated");
    pos += N;   // RC#1: buffer sizes of the original decoder, not needed
    if (n - pos < 3) fail("truncated");
    size_t L = size_t(in[pos]) | size_t(in[pos + 1]) << 8 | size_t(in[pos + 2]) << 16;
    pos += 3;
    if (n - pos < L) fail("truncated");
    Rc rc2;
    rc2.init(in + pos, L);
    pos += L;

    NumberCoder nc0, nc1, nc21;
    int64_t hb = number(rc2, nc21.P, nc21.hist);
    if (hb < 0 || uint64_t(hb) > n - pos) fail("bad header block size");
    Header hdr;
    decode_header_block(in + pos, size_t(hb), &hdr);
    pos += size_t(hb);
    Geom g = derive_geometry(hdr);

    // file header, audio descriptors, frame index
    out.clear();
    {
        uint64_t hbytes = 48 + 12 * uint64_t(hdr.ntracks) + 4 * (uint64_t(hdr.nframes) + 1);
        uint64_t guess = uint64_t(n) + n / 4 + (uint64_t(1) << 20);
        out.reserve(size_t(std::min<uint64_t>(std::max(guess, hbytes), kMaxOutput)));
    }
    out.insert(out.end(), hdr.hdr, hdr.hdr + 48);
    for (uint32_t t = 0; t < hdr.ntracks; t++) put32(out, hdr.g1[t]);
    for (uint32_t t = 0; t < hdr.ntracks; t++) put32(out, hdr.g2[t]);
    for (uint32_t t = 0; t < hdr.ntracks; t++) put32(out, hdr.g3[t]);
    for (uint32_t v : hdr.raw) put32(out, v);

    Decoder dec(g, n >= (size_t(4) << 20));
    int64_t size0 = 0, size1 = 0;
    size_t cp = pos;
    for (uint32_t f = 0; f < hdr.nframes; f++) {
        size0 += number(rc2, nc0.P, nc0.hist);
        size1 += number(rc2, nc1.P, nc1.hist);
        if (size0 < 0 || size1 < 0) fail("bad chunk size");
        uint64_t rest = n - cp;
        if (uint64_t(size0) > rest || uint64_t(size1) > rest - uint64_t(size0)) fail("chunk beyond input");
        const uint8_t* audio = in + cp;
        const uint8_t* video = audio + size0;
        cp += size_t(size0) + size_t(size1);
        // audio packets
        uint64_t p = 0;
        for (uint32_t t = 0; t < hdr.ntracks; t++) {
            if (p + 4 > uint64_t(size0)) fail("bad audio packet");
            uint64_t la = rd32(audio + p);
            if (p + 4 + la > uint64_t(size0)) fail("bad audio packet");
            out.insert(out.end(), audio + p, audio + p + 4 + la);
            p += 4 + la;
        }
        if (p != uint64_t(size0)) fail("audio size mismatch");
        bool key = (hdr.raw[f] & 1) != 0;
        dec.frame(video, size_t(size1), key, &out);
        if (out.size() > kMaxOutput) fail("output too large");
    }
    if (cp >= n || (in[cp] & 3) != 3) fail("no end tag");
}

}  // namespace

bool bink_decode(const uint8_t* in, size_t n, std::vector<uint8_t>* out, std::string* err) {
    std::vector<uint8_t> local;
    std::vector<uint8_t>& o = out ? *out : local;
    const char* msg = nullptr;
    try {
        decode_stream(in, n, o);
        return true;
    } catch (const DecodeError& e) {
        msg = e.msg;
    } catch (const std::bad_alloc&) {
        msg = "out of memory";
    } catch (const std::exception&) {
        msg = "internal error";
    }
    std::vector<uint8_t>().swap(o);
    if (err) *err = msg;
    return false;
}

}  // namespace arcthaw
