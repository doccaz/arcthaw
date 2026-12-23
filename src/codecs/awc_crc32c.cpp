#include "awc_crc32c.h"

#include <cstring>

#if defined(__x86_64__) && defined(__GNUC__) && !defined(AWC_NO_HW_CRC)   // AWC_NO_HW_CRC: build the table version only (for tests)
#include <nmmintrin.h>
#define AWC_HAVE_HW_CRC 1
#endif

namespace arcthaw {
namespace {

constexpr uint32_t kPoly = 0x82F63B78u;

// ---- portable version: slice-by-8 --------------------------------------------------------------------------------
struct Tables {
    uint32_t t[8][256];
    Tables() {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (kPoly & (0u - (c & 1)));
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; i++)
            for (int j = 1; j < 8; j++) t[j][i] = (t[j - 1][i] >> 8) ^ t[0][t[j - 1][i] & 0xFF];
    }
};

const Tables& tables() {
    static const Tables t;   // thread-safe initialisation
    return t;
}

// Raw register update (no initial/final inversion).
uint32_t crc_sw(uint32_t c, const uint8_t* p, size_t n) {
    const Tables& T = tables();
    for (; n >= 8; n -= 8, p += 8) {
        uint32_t lo, hi;
        std::memcpy(&lo, p, 4);
        std::memcpy(&hi, p + 4, 4);
        lo ^= c;
        c = T.t[7][lo & 0xFF] ^ T.t[6][(lo >> 8) & 0xFF] ^ T.t[5][(lo >> 16) & 0xFF] ^ T.t[4][lo >> 24] ^ T.t[3][hi & 0xFF] ^
            T.t[2][(hi >> 8) & 0xFF] ^ T.t[1][(hi >> 16) & 0xFF] ^ T.t[0][hi >> 24];
    }
    while (n--) c = (c >> 8) ^ T.t[0][(c ^ *p++) & 0xFF];
    return c;
}

#ifdef AWC_HAVE_HW_CRC
// ---- SSE4.2 version: three independent lanes of kLane bytes, merged with a precomputed "append zeros" operator ----------
constexpr size_t kLane = 2048;   // bytes per lane; one block is 3 lanes = 6 KiB

// ZeroShift: multiplies a raw CRC register by x^(8*len) (= feeds `len` zero bytes), by table lookup.
struct ZeroShift {
    uint32_t t[4][256];
    explicit ZeroShift(size_t len) {
        // Image of each unit register after `len` zero bytes (bytewise software update).
        const Tables& T = tables();
        uint32_t col[32];
        for (int bit = 0; bit < 32; bit++) {
            uint32_t c = 1u << bit;
            for (size_t i = 0; i < len; i++) c = (c >> 8) ^ T.t[0][c & 0xFF];
            col[bit] = c;
        }
        for (int b = 0; b < 4; b++)
            for (uint32_t v = 0; v < 256; v++) {
                uint32_t r = 0;
                for (int j = 0; j < 8; j++)
                    if (v >> j & 1) r ^= col[8 * b + j];
                t[b][v] = r;
            }
    }
    uint32_t apply(uint32_t c) const { return t[0][c & 0xFF] ^ t[1][(c >> 8) & 0xFF] ^ t[2][(c >> 16) & 0xFF] ^ t[3][c >> 24]; }
};

struct Shifts {
    ZeroShift one{kLane}, two{2 * kLane};
};

const Shifts& shifts() {
    static const Shifts s;
    return s;
}

inline uint64_t ld64(const uint8_t* p) {
    uint64_t w;
    std::memcpy(&w, p, 8);
    return w;
}

__attribute__((target("sse4.2"))) uint32_t crc_hw(uint32_t c32, const uint8_t* p, size_t n) {
    uint64_t c = c32;
    // Align to 8 bytes.
    while (n && (reinterpret_cast<uintptr_t>(p) & 7)) {
        c = _mm_crc32_u8(uint32_t(c), *p++);
        n--;
    }
    if (n >= 3 * kLane) {
        const Shifts& S = shifts();
        do {
            uint64_t c0 = c, c1 = 0, c2 = 0;
            const uint8_t* q1 = p + kLane;
            const uint8_t* q2 = p + 2 * kLane;
            for (size_t i = 0; i < kLane; i += 8) {
                c0 = _mm_crc32_u64(c0, ld64(p + i));
                c1 = _mm_crc32_u64(c1, ld64(q1 + i));
                c2 = _mm_crc32_u64(c2, ld64(q2 + i));
            }
            c = S.two.apply(uint32_t(c0)) ^ S.one.apply(uint32_t(c1)) ^ uint32_t(c2);
            p += 3 * kLane;
            n -= 3 * kLane;
        } while (n >= 3 * kLane);
    }
    for (; n >= 8; n -= 8, p += 8) c = _mm_crc32_u64(c, ld64(p));
    while (n--) c = _mm_crc32_u8(uint32_t(c), *p++);
    return uint32_t(c);
}

bool have_hw() {
    static const bool v = __builtin_cpu_supports("sse4.2");
    return v;
}
#endif

}  // namespace

uint32_t awc_crc32c(uint32_t crc, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t c = ~crc;
#ifdef AWC_HAVE_HW_CRC
    if (have_hw())
        c = crc_hw(c, p, n);
    else
#endif
        c = crc_sw(c, p, n);
    return ~c;
}

}  // namespace arcthaw
