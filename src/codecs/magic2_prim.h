// Entropy-coding primitives of the "magic2" decoder: range-ANS reader, binary decisions and adaptive CDFs
// (spec section 5). Internal header of the magic2 codec.
//
// Every adaptive CDF is stored in "upper bound" form: u[i] = t[i+1] of the spec (the cumulative frequency at the
// END of symbol i), i = 0 .. N-1, with u[N-1] = 0x8000. Lanes beyond N-1 (padding up to 4, 8, 16 or 32 lanes) are
// zero and are never changed. A symbol s has the interval [u[s-1], u[s]) with u[-1] = 0. All updates are the exact
// 16-bit wrapping arithmetic of the spec; the SSE2 and the scalar paths give identical results (build with
// -DMAGIC2_SCALAR to get the scalar paths only).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__) && !defined(MAGIC2_SCALAR)
#define M2_SSE2 1
#include <emmintrin.h>
#else
#define M2_SSE2 0
#endif

#if defined(__GNUC__) || defined(__clang__)
#define M2_INLINE inline __attribute__((always_inline))
#define M2_COLD __attribute__((cold, noinline))
#define M2_LIKELY(x) __builtin_expect(!!(x), 1)
#define M2_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define M2_INLINE inline
#define M2_COLD
#define M2_LIKELY(x) (x)
#define M2_UNLIKELY(x) (x)
#endif

namespace arcthaw {
namespace m2 {

// A decode failure. Thrown from cold paths only, caught at segment level.
struct Fail {
    const char* msg;
};
[[noreturn]] M2_COLD void throw_fail(const char* msg);

M2_INLINE unsigned ctz32(uint32_t v) { return unsigned(__builtin_ctz(v)); }
M2_INLINE unsigned ctz64(uint64_t v) { return unsigned(__builtin_ctzll(v)); }
// Number of significant bits (bitlen(0) = 0).
M2_INLINE unsigned bitlen(uint32_t v) { return v ? 32u - unsigned(__builtin_clz(v)) : 0u; }

// ---------------------------------------------------------------------------------------------------------------
// rANS reader (5.1)
// ---------------------------------------------------------------------------------------------------------------
constexpr uint32_t kRansLow = 0x00800000u;

struct Rans {
    uint32_t x;
    const uint8_t* p;
    const uint8_t* end;

    void init(const uint8_t* data, size_t n) {
        if (n < 4) throw_fail("payload shorter than 4 bytes");
        x = uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
        p = data + 4;
        end = data + n;
    }
    // Byte renormalisation. A loop (a hostile state can be 0); reading past the payload is an error.
    M2_INLINE void renorm() {
        while (x < kRansLow) {
            if (M2_UNLIKELY(p == end)) throw_fail("read past the end of the payload");
            x = (x << 8) | *p++;
        }
    }
    // The hard end state of a payload (7.9 / 6.5).
    bool at_end_state() const { return p == end && x == kRansLow; }
};

// 5.2: binary decision. P = probability of a 0 bit on the scale 2^B, S = adaptation shift.
template <int B, int S>
M2_INLINE unsigned bin(Rans& r, uint16_t& P) {
    const uint32_t M = (1u << B) - 1;
    const uint32_t pp = P;
    const uint32_t lo = r.x & M;
    const uint32_t bound = (r.x >> B) * pp;
    unsigned bit;
    if (lo < pp) {
        r.x = lo + bound;
        P = uint16_t(pp + (((1u << B) - pp) >> S));
        bit = 0;
    } else {
        r.x = r.x - bound - pp;
        P = uint16_t(pp - (pp >> S));
        bit = 1;
    }
    r.renorm();
    return bit;
}

// 5.6: raw bits, 1 <= n <= 24
M2_INLINE uint32_t raw_bits(Rans& r, unsigned n) {
    const uint32_t v = r.x & ((1u << n) - 1);
    r.x >>= n;
    r.renorm();
    return v;
}

// ---------------------------------------------------------------------------------------------------------------
// Adaptive CDF
// ---------------------------------------------------------------------------------------------------------------
template <int N>
struct CdfLanes {
    static constexpr int value = N <= 4 ? 4 : (N <= 8 ? 8 : (N <= 16 ? 16 : 32));
};

template <int N>
struct alignas(CdfLanes<N>::value * 2) Cdf {
    static constexpr int NL = CdfLanes<N>::value;
    uint16_t u[NL];
    void init() {
        for (int i = 0; i < NL; i++) u[i] = 0;
        for (int i = 0; i < N - 1; i++) u[i] = uint16_t((32768u * unsigned(i + 1)) / unsigned(N));
        u[N - 1] = 0x8000;
    }
};

// Rows of the update (5.3): R[sym][lane] in upper-bound form. For a lane i (spec index j = i + 1):
// R = c*j if j <= sym, else 0x8000 + c*j - 1. Lane N-1 holds 0x8000 (so that it never changes), padding lanes 0.
template <int N, int C>
struct RowTable {
    static constexpr int NL = CdfLanes<N>::value;
    alignas(16) uint16_t r[N][NL];
    constexpr RowTable() : r{} {
        for (int sym = 0; sym < N; sym++) {
            for (int i = 0; i < NL; i++) {
                unsigned v = 0;
                if (i < N - 1) {
                    const int j = i + 1;
                    v = (j <= sym) ? unsigned(C * j) : unsigned(0x8000 + C * j - 1);
                } else if (i == N - 1) {
                    v = 0x8000;
                }
                r[sym][i] = uint16_t(v);
            }
        }
    }
};
template <int N, int C>
inline constexpr RowTable<N, C> kRows{};

// Search: the first symbol s with u[s] > x15 (x15 in 0 .. 0x7FFF); the last symbol if there is none.
template <int N>
M2_INLINE unsigned cdf_find(const uint16_t* u, uint32_t x15) {
#if M2_SSE2
    constexpr int NL = CdfLanes<N>::value;
    if constexpr (NL == 4) {
        // three independent compares are shorter on the dependency chain than a vector compare + movemask
        return unsigned(u[0] <= x15) + unsigned(u[1] <= x15) + unsigned(u[2] <= x15);
    }
    if constexpr (N == 8) {
        unsigned c = 0;
        for (int i = 0; i < 7; i++) c += unsigned(u[i] <= x15);
        return c;
    }
    const __m128i sv = _mm_set1_epi16(short(x15));
    if constexpr (NL == 8) {
        const __m128i g = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u)), sv);
        const uint32_t m = uint32_t(_mm_movemask_epi8(_mm_packs_epi16(g, g))) | (1u << (N - 1));
        return ctz32(m);
    } else if constexpr (NL == 16) {
        const __m128i g0 = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u)), sv);
        const __m128i g1 = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u + 8)), sv);
        const uint32_t m = uint32_t(_mm_movemask_epi8(_mm_packs_epi16(g0, g1))) | (1u << (N - 1));
        return ctz32(m);
    } else {
        const __m128i g0 = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u)), sv);
        const __m128i g1 = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u + 8)), sv);
        const __m128i g2 = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u + 16)), sv);
        const __m128i g3 = _mm_cmpgt_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(u + 24)), sv);
        const uint32_t m = uint32_t(_mm_movemask_epi8(_mm_packs_epi16(g0, g1))) |
                           (uint32_t(_mm_movemask_epi8(_mm_packs_epi16(g2, g3))) << 16);
        return ctz32(m | (1u << (N - 1)));
    }
#else
    unsigned s = 0;
    while (s < unsigned(N - 1) && u[s] <= x15) s++;
    return s;
#endif
}

// Update (5.3) after decoding or evaluating symbol `sym`, parameters (step C, shift S).
template <int N, int C, int S>
M2_INLINE void cdf_update(uint16_t* u, unsigned sym) {
    const uint16_t* row = kRows<N, C>.r[sym];
#if M2_SSE2
    constexpr int NL = CdfLanes<N>::value;
    if constexpr (NL == 4) {
        const __m128i t = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u));
        const __m128i R = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(row));
        const __m128i d = _mm_srai_epi16(_mm_sub_epi16(R, t), S);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(u), _mm_add_epi16(t, d));
    } else {
        for (int i = 0; i < NL; i += 8) {
            const __m128i t = _mm_load_si128(reinterpret_cast<const __m128i*>(u + i));
            const __m128i R = _mm_load_si128(reinterpret_cast<const __m128i*>(row + i));
            const __m128i d = _mm_srai_epi16(_mm_sub_epi16(R, t), S);
            _mm_store_si128(reinterpret_cast<__m128i*>(u + i), _mm_add_epi16(t, d));
        }
    }
#else
    for (int i = 0; i < N - 1; i++) {
        const int16_t d = int16_t(uint16_t(row[i] - u[i]));
        u[i] = uint16_t(u[i] + (d >> S));
    }
#endif
}

// Interval of symbol `sym`.
M2_INLINE void cdf_interval(const uint16_t* u, unsigned sym, uint32_t& lo, uint32_t& hi) {
    lo = sym ? u[sym - 1] : 0u;
    hi = u[sym];
}

// 5.3: decode one symbol and update the CDF.
template <int N, int C, int S>
M2_INLINE unsigned cdf_decode(Rans& r, uint16_t* u) {
    const uint32_t s = r.x & 0x7FFF;
    const unsigned sym = cdf_find<N>(u, s);
    uint32_t lo, hi;
    cdf_interval(u, sym, lo, hi);
    r.x = (r.x >> 15) * (hi - lo) + (s - lo);
    cdf_update<N, C, S>(u, sym);
    r.renorm();
    return sym;
}

template <int N, int C, int S>
M2_INLINE unsigned cdf_decode(Rans& r, Cdf<N>& c) {
    return cdf_decode<N, C, S>(r, c.u);
}

// 5.5: mixed 16-ary decode of two CDFs A, B with the weight w.
template <int C, int S>
M2_INLINE unsigned cdf_decode_mixed(Rans& r, Cdf<16>& A, Cdf<16>& B, uint16_t& w) {
    const uint32_t s = r.x & 0x7FFF;
    const uint16_t w16 = w;
    const uint16_t w2 = uint16_t(0x10000u - w16);
    unsigned sym;
    uint32_t lo, hi;
#if M2_SSE2
    {
        const __m128i wv = _mm_set1_epi16(short(w16));
        const __m128i w2v = _mm_set1_epi16(short(w2));
        const __m128i sv = _mm_set1_epi16(short(s));
        __m128i m0 = _mm_add_epi16(_mm_mulhi_epu16(wv, _mm_load_si128(reinterpret_cast<const __m128i*>(A.u))),
                                   _mm_mulhi_epu16(w2v, _mm_load_si128(reinterpret_cast<const __m128i*>(B.u))));
        __m128i m1 = _mm_add_epi16(_mm_mulhi_epu16(wv, _mm_load_si128(reinterpret_cast<const __m128i*>(A.u + 8))),
                                   _mm_mulhi_epu16(w2v, _mm_load_si128(reinterpret_cast<const __m128i*>(B.u + 8))));
        m1 = _mm_insert_epi16(m1, 0x8000, 7);   // entry 16 of the spec: exactly 0x8000
        const __m128i g0 = _mm_cmpgt_epi16(m0, sv);
        const __m128i g1 = _mm_cmpgt_epi16(m1, sv);
        sym = ctz32(uint32_t(_mm_movemask_epi8(_mm_packs_epi16(g0, g1))) | 0x8000u);
        alignas(16) uint16_t m[16];
        _mm_store_si128(reinterpret_cast<__m128i*>(m), m0);
        _mm_store_si128(reinterpret_cast<__m128i*>(m + 8), m1);
        lo = sym ? m[sym - 1] : 0u;
        hi = m[sym];
    }
#else
    {
        uint16_t m[16];
        for (int i = 0; i < 15; i++)
            m[i] = uint16_t(((uint32_t(w16) * A.u[i]) >> 16) + ((uint32_t(w2) * B.u[i]) >> 16));
        m[15] = 0x8000;
        sym = 0;
        while (sym < 15 && m[sym] <= s) sym++;
        lo = sym ? m[sym - 1] : 0u;
        hi = m[sym];
    }
#endif
    r.x = (r.x >> 15) * (hi - lo) + (s - lo);
    // weight update, with the CDFs before their update
    uint32_t alo, ahi, blo, bhi;
    cdf_interval(A.u, sym, alo, ahi);
    cdf_interval(B.u, sym, blo, bhi);
    unsigned nw = uint16_t(w16 - (w16 >> 4));
    if (uint16_t(bhi - blo) <= uint16_t(ahi - alo)) nw = uint16_t(nw + 0xFFF);
    w = uint16_t(nw);
    cdf_update<16, C, S>(A.u, sym);
    cdf_update<16, C, S>(B.u, sym);
    r.renorm();
    return sym;
}

}  // namespace m2
}  // namespace arcthaw
