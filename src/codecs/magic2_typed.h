// Typed words of the magic2 decoder (spec section 8): texture-block fields and raw pixels. Internal header, included
// by magic2_core.cpp only. All window reads are at indices below `pos` and not below -131072 (the caller guarantees a
// zero prefix of that size, see magic2_core.h).
#pragma once
#include <algorithm>

#include "magic2_models.h"
#include "magic2_prim.h"
#include "magic2_tables.h"

namespace arcthaw {
namespace m2 {
namespace typed {

// ---------------------------------------------------------------------------------------------------------------
// window access and small helpers
// ---------------------------------------------------------------------------------------------------------------
M2_INLINE unsigned rd16(const uint8_t* W, int64_t i) { return unsigned(W[i]) | unsigned(W[i + 1]) << 8; }
M2_INLINE uint32_t rd32(const uint8_t* W, int64_t i) { return uint32_t(rd16(W, i)) | uint32_t(rd16(W, i + 2)) << 16; }
M2_INLINE int absi(int x) { return x < 0 ? -x : x; }
M2_INLINE int abs1c(int x) { return x < 0 ? ~x : x; }

// median predictor (MED / LOCO-I): equal to "c >= max ? min : c > min ? a + b - c : max", written branch-free as
// clamp(a + b - c, min, max) (data-dependent branches here are unpredictable and sit on the decode dependency chain).
M2_INLINE int med3(int a, int b, int c) {
    const int mx = std::max(a, b), mn = std::min(a, b);
    return std::min(std::max(a + b - c, mn), mx);
}

// RGB565 -> unpacked colour (R << 16 | G << 8 | B) and back
M2_INLINE uint32_t unpack565(unsigned v) { return (((v >> 11) & 31) << 16) | (((v >> 5) & 63) << 8) | (v & 31); }
M2_INLINE unsigned pack565(uint32_t c) { return (((c >> 16) & 255) << 11) | (((c >> 8) & 255) << 5) | (c & 255); }
M2_INLINE int cR(uint32_t c) { return int((c >> 16) & 255); }
M2_INLINE int cG(uint32_t c) { return int((c >> 8) & 255); }
M2_INLINE int cB(uint32_t c) { return int(c & 255); }

// zigzag of a residual taken modulo 2^nb, and its inverse added to a prediction (section 2)
M2_INLINE unsigned zigzag(int d, int nb) {
    int e = d & ((1 << nb) - 1);
    if (e >= (1 << (nb - 1))) e -= (1 << nb);
    return unsigned(e >= 0 ? 2 * e : -2 * e - 1);
}
M2_INLINE unsigned unzig(unsigned t, int Q, int nb) {
    const int m = int(t >> 1);
    const int e = (t & 1) ? -m - 1 : m;
    return unsigned(Q + e) & ((1u << nb) - 1);
}

M2_INLINE void put_le(uint8_t* W, int64_t pos, uint64_t v, int n) {
    for (int i = 0; i < n; i++) W[pos + i] = uint8_t(v >> (8 * i));
}

// ---------------------------------------------------------------------------------------------------------------
// costed primitives (8.1): decode mode (DEC) reads the stream, evaluate mode takes the symbol as given. Both update
// the model identically and add the same cost.
// ---------------------------------------------------------------------------------------------------------------
template <bool DEC, int N, int C, int S>
M2_INLINE unsigned code_sym(Rans& r, uint16_t* u, uint64_t& cost, unsigned known) {
    unsigned sym;
    uint32_t lo, hi;
    if constexpr (DEC) {
        const uint32_t s = r.x & 0x7FFF;
        sym = cdf_find<N>(u, s);
        cdf_interval(u, sym, lo, hi);
        r.x = (r.x >> 15) * (hi - lo) + (s - lo);
    } else {
        sym = known;
        cdf_interval(u, sym, lo, hi);
    }
    uint32_t idx = (hi - lo) >> 2;
    if (idx > 8191) idx = 8191;
    cost += kCost[idx];
    cdf_update<N, C, S>(u, sym);
    if constexpr (DEC) r.renorm();
    return sym;
}

template <bool DEC>
M2_INLINE unsigned cs7(Rans& r, Cdf<7>& c, uint64_t& cost, unsigned known) { return code_sym<DEC, 7, 9, 6>(r, c.u, cost, known); }
template <bool DEC>
M2_INLINE unsigned cs8a(Rans& r, Cdf<8>& c, uint64_t& cost, unsigned known) { return code_sym<DEC, 8, 8, 6>(r, c.u, cost, known); }
template <bool DEC>
M2_INLINE unsigned cs9(Rans& r, Cdf<9>& c, uint64_t& cost, unsigned known) { return code_sym<DEC, 9, 7, 6>(r, c.u, cost, known); }
template <bool DEC>
M2_INLINE unsigned cs16c(Rans& r, Cdf<16>& c, uint64_t& cost, unsigned known) { return code_sym<DEC, 16, 8, 7>(r, c.u, cost, known); }
template <bool DEC>
M2_INLINE unsigned cs32(Rans& r, Cdf<32>& c, uint64_t& cost, unsigned known) { return code_sym<DEC, 32, 4, 7>(r, c.u, cost, known); }

// probability of bit 0 on the scale 2^14, shift 4
template <bool DEC>
M2_INLINE unsigned b14(Rans& r, uint16_t& P, uint64_t& cost, unsigned known) {
    const uint32_t pp = P;
    unsigned bit;
    if constexpr (DEC) {
        const uint32_t lo = r.x & 0x3FFF;
        const uint32_t bound = (r.x >> 14) * pp;
        if (lo < pp) {
            r.x = lo + bound;
            bit = 0;
        } else {
            r.x = r.x - bound - pp;
            bit = 1;
        }
    } else {
        bit = known;
    }
    cost += (bit == 0) ? kCost[(pp >> 1) & 8191] : kCost[((0x4000 - pp) >> 1) & 8191];
    P = uint16_t(bit == 0 ? pp + ((0x4000 - pp) >> 4) : pp - (pp >> 4));
    if constexpr (DEC) r.renorm();
    return bit;
}
// scale 2^15, shift 6
template <bool DEC>
M2_INLINE unsigned b15(Rans& r, uint16_t& P, uint64_t& cost, unsigned known) {
    const uint32_t pp = P;
    unsigned bit;
    if constexpr (DEC) {
        const uint32_t lo = r.x & 0x7FFF;
        const uint32_t bound = (r.x >> 15) * pp;
        if (lo < pp) {
            r.x = lo + bound;
            bit = 0;
        } else {
            r.x = r.x - bound - pp;
            bit = 1;
        }
    } else {
        bit = known;
    }
    cost += (bit == 0) ? kCost[(pp >> 2) & 8191] : kCost[((0x8000 - pp) >> 2) & 8191];
    P = uint16_t(bit == 0 ? pp + ((0x8000 - pp) >> 6) : pp - (pp >> 6));
    if constexpr (DEC) r.renorm();
    return bit;
}

// ---------------------------------------------------------------------------------------------------------------
// type 2: BC1 colour endpoints (8.2)
// ---------------------------------------------------------------------------------------------------------------
struct T2Ctx {
    uint32_t L0, L1, Q0, Q1;   // unpacked colours
};

// bc1 palette of unpacked colours; entry 3 is 0 in the 3-colour mode
M2_INLINE void bc1_palette(uint32_t c0, uint32_t c1, uint32_t p[4]) {
    p[0] = c0;
    p[1] = c1;
    uint32_t p2 = 0, p3 = 0;
    if (c1 < c0) {
        for (int sh = 0; sh <= 16; sh += 8) {
            const uint32_t a = (c0 >> sh) & 255, b = (c1 >> sh) & 255;
            p2 |= (((b + 2 * a) * 86) >> 8) << sh;
            p3 |= (((a + 2 * b) * 86) >> 8) << sh;
        }
    } else {
        for (int sh = 0; sh <= 16; sh += 8) {
            const uint32_t a = (c0 >> sh) & 255, b = (c1 >> sh) & 255;
            p2 |= ((a + b) >> 1) << sh;
        }
    }
    p[2] = p2;
    p[3] = p3;
}

template <bool DEC>
M2_INLINE uint64_t t2_expert0(Rans& r, T2E0& m, const T2Ctx& c, uint32_t O[2]) {
    uint64_t cost = 0;
    const int bl1 = int(bitlen(unsigned(abs1c(cB(c.L0) - cB(c.L1)) | abs1c(cG(c.L0) - cG(c.L1)) | abs1c(cR(c.L0) - cR(c.L1)))));
    const int bl2 = int(bitlen(unsigned(abs1c(cG(c.Q0) - cG(c.Q1)))));
    const int cc = int(bitlen(unsigned((cG(c.Q0) + cG(c.Q1)) >> 1)));
    unsigned cl0 = 0;
    for (int k = 0; k < 2; k++) {
        const uint32_t Q = k ? c.Q1 : c.Q0;
        unsigned tB = 0, tG = 0, tR = 0, known = 0;
        if constexpr (!DEC) {
            tB = zigzag(cB(O[k]) - cB(Q), 5);
            tG = zigzag(cG(O[k]) - cG(Q), 6);
            tR = zigzag(cR(O[k]) - cR(Q), 5);
            known = bitlen(tB | tG | tR);
        }
        Cdf<7>& cd = (k == 0) ? m.cls0[cc][bl1][bl2] : m.cls1[cl0][cc][bl1][bl2];
        const unsigned cl = cs7<DEC>(r, cd, cost, known);
        if (k == 0) cl0 = cl;
        unsigned accB = 0, accG = 0, accR = 0, prev = 0;
        for (unsigned j = 0; j < cl; j++) {
            const unsigned bit = cl - 1 - j;
            unsigned ks = 0;
            if constexpr (!DEC) ks = 4 * ((tB >> bit) & 1) + 2 * ((tG >> bit) & 1) + ((tR >> bit) & 1);
            Cdf<8>& pc = (k == 0) ? m.pl0[cl - 1][j][prev] : m.pl1[cl - 1][j][prev];
            const unsigned sy = cs8a<DEC>(r, pc, cost, ks);
            accB = 2 * accB + ((sy >> 2) & 1);
            accG = 2 * accG + ((sy >> 1) & 1);
            accR = 2 * accR + (sy & 1);
            prev = sy;
        }
        if constexpr (DEC)
            O[k] = unzig(accB, cB(Q), 5) | unzig(accG, cG(Q), 6) << 8 | unzig(accR, cR(Q), 5) << 16;
    }
    return cost;
}

// experts 1 (channel order B, G, R) and 2 (order R, G, B)
template <bool DEC, int EXP, class Mx>
M2_INLINE uint64_t t2_expert12(Rans& r, Mx& m, const T2Ctx& c, uint32_t O[2]) {
    uint64_t cost = 0;
    for (int k = 0; k < 2; k++) {
        unsigned kB = 0, kG = 0, kR = 0;
        if constexpr (!DEC) {
            kB = unsigned(cB(O[k]));
            kG = unsigned(cG(O[k]));
            kR = unsigned(cR(O[k]));
        }
        Cdf<32>* fc;
        if constexpr (EXP == 1) {
            fc = (k == 0) ? &m.first0[bitlen(unsigned(cB(c.L0)))][bitlen(unsigned((cR(c.Q0) + cR(c.Q1)) >> 1))]
                          : &m.first1[cB(c.L1)];
        } else {
            fc = (k == 0) ? &m.first0[cR(c.L0)][(cR(c.Q0) + cR(c.Q1)) >> 2] : &m.first1[cR(c.L1)];
        }
        const unsigned v1 = cs32<DEC>(r, *fc, cost, EXP == 1 ? kB : kR);
        const unsigned gh = cs8a<DEC>(r, m.ghi[k][v1], cost, kG >> 3);
        const unsigned gl = cs8a<DEC>(r, m.glo[k][gh][v1], cost, kG & 7);
        const unsigned G = 8 * gh + gl;
        const unsigned v3 = cs32<DEC>(r, m.last[k][v1][G], cost, EXP == 1 ? kR : kB);
        if constexpr (DEC) {
            if constexpr (EXP == 1)
                O[k] = v1 | G << 8 | v3 << 16;
            else
                O[k] = v3 | G << 8 | v1 << 16;
        }
    }
    return cost;
}

template <bool DEC>
M2_INLINE uint64_t t2_run(unsigned e, Rans& r, Models& M, const T2Ctx& c, uint32_t O[2]) {
    if (e == 0) return t2_expert0<DEC>(r, M.t2e0, c, O);
    if (e == 1) return t2_expert12<DEC, 1>(r, M.t2e1, c, O);
    return t2_expert12<DEC, 2>(r, M.t2e2, c, O);
}

// `mk` = period mask of the command (7 or 15), P = pitch (0 or negative)
inline void word_t2(Rans& r, Models& M, uint8_t* W, int64_t pos, int64_t P, unsigned mk) {
    const int64_t blk = pos - int64_t(mk + 1);
    T2Ctx c;
    c.L0 = unpack565(rd16(W, blk));
    c.L1 = unpack565(rd16(W, blk + 2));
    if (P == 0) {
        c.Q0 = c.L0;
        c.Q1 = c.L1;
    } else {
        const uint32_t LI = rd32(W, blk + 4);
        const uint32_t a0 = unpack565(rd16(W, pos + P)), a1 = unpack565(rd16(W, pos + P + 2));
        const uint32_t AI = rd32(W, pos + P + 4);
        uint32_t pl[4], pa[4];
        bc1_palette(c.L0, c.L1, pl);
        bc1_palette(a0, a1, pa);
        uint32_t cols[8];
        for (int i = 0; i < 4; i++) cols[i] = pl[(LI >> (2 * (4 * i + 3))) & 3];
        for (int i = 0; i < 4; i++) cols[4 + i] = pa[(AI >> (2 * (12 + i))) & 3];
        uint32_t q0 = cols[0], q1 = cols[0];
        for (int i = 1; i < 8; i++) {
            const uint32_t key = cols[i] & 0xFFFF;
            if (key > (q0 & 0xFFFF)) q0 = cols[i];
            if (key < (q1 & 0xFFFF)) q1 = cols[i];
        }
        c.Q0 = q0;
        c.Q1 = q1;
    }
    uint16_t& mode = M.mode2;
    unsigned u = mode >> 13;
    unsigned cur = mode & 0x1FFF;
    if (u > 2) u = 0;   // cannot happen (u <= 2 by construction)
    uint64_t cost[3] = {0, 0, 0};
    uint32_t O[2] = {0, 0};
    switch (u) {
        case 0: cost[0] = t2_run<true>(0, r, M, c, O); break;
        case 1: cost[1] = t2_run<true>(1, r, M, c, O); break;
        default: cost[2] = t2_run<true>(2, r, M, c, O); break;
    }
    for (unsigned e = 0; e < 3; e++)
        if (e != u) cost[e] = t2_run<false>(e, r, M, c, O);
    unsigned best = 0;
    for (unsigned e = 1; e < 3; e++)
        if (cost[e] < cost[best]) best = e;
    if (best == u) {
        cur >>= 2;
    } else {
        const uint64_t nc = uint64_t(cur) + ((cost[u] - cost[best]) >> 1);
        cur = unsigned(nc > 0x1FFF ? 0x1FFF : nc);
        if (cur > 0x0DAB) {
            u = best;
            cur >>= 3;
        }
    }
    mode = uint16_t(cur + u * 0x2000);
    put_le(W, pos, uint64_t(pack565(O[0])) | uint64_t(pack565(O[1])) << 16, 4);
}

// ---------------------------------------------------------------------------------------------------------------
// type 3: BC1 index word (8.3)
// ---------------------------------------------------------------------------------------------------------------
struct GreenPal {
    int g[4];
    int rank[4];
};
M2_INLINE GreenPal green_palette(unsigned c0, unsigned c1) {
    GreenPal p;
    const int g0 = int((c0 >> 5) & 63), g1 = int((c1 >> 5) & 63);
    p.g[0] = g0;
    p.g[1] = g1;
    const uint8_t* rk;
    if (c0 > c1) {
        p.g[2] = ((g1 + 2 * g0) * 0x56) >> 8;
        p.g[3] = ((g0 + 2 * g1) * 0x56) >> 8;
        rk = (g0 < g1) ? kRank4Gt_Lt : kRank4Gt_Ge;
    } else {
        p.g[2] = (g0 + g1) >> 1;
        p.g[3] = 0;
        rk = (g0 < g1) ? kRank4Le_Lt : kRank4Le_Ge;
    }
    for (int i = 0; i < 4; i++) p.rank[i] = rk[i];
    return p;
}

inline void word_t3(Rans& r, Models& M, uint8_t* W, int64_t pos, int64_t P, unsigned mk) {
    const unsigned c0 = rd16(W, pos - 4), c1 = rd16(W, pos - 2);
    const int64_t lb = pos - int64_t(mk + 1);
    const unsigned lc0 = rd16(W, lb - 4), lc1 = rd16(W, lb - 2);
    const uint32_t LI = rd32(W, lb);
    const GreenPal Pp = green_palette(c0, c1);
    const GreenPal LP = green_palette(lc0, lc1);
    int Lg[4], Ag[4] = {0, 0, 0, 0};
    for (int y = 0; y < 4; y++) Lg[y] = LP.g[(LI >> (2 * (4 * y + 3))) & 3];
    if (P != 0) {
        const GreenPal AP = green_palette(rd16(W, pos + P - 4), rd16(W, pos + P - 2));
        const uint32_t AI = rd32(W, pos + P);
        for (int x = 0; x < 4; x++) Ag[x] = AP.g[(AI >> (2 * (12 + x))) & 3];
    }
    T3Model& tm = M.t3[bitlen(unsigned(absi(Pp.g[0] - Pp.g[1])))][c0 > c1 ? 1 : 0];
    unsigned s[16];
    int G[16], R[16];
    for (int p = 0; p < 16; p++) {
        const int x = p & 3, y = p >> 2;
        if (x == 0 || y == 0) {
            int a, b, cc, ctx;
            if (y == 0) {
                a = (x == 0) ? Lg[0] : G[p - 1];
                b = Ag[x];
                cc = (x == 0) ? Ag[0] : Ag[x - 1];
                ctx = (x == 0) ? 0 : int(s[p - 1]) + 1;
            } else {
                a = Lg[y];
                b = G[p - 4];
                cc = Lg[y - 1];
                ctx = int(s[p - 4]) + 5;
            }
            const int pred = med3(a, b, cc) & 0xFF;
            // palette entry nearest to pred, the first one on ties: minimum of (distance << 2 | index)
            int key = (absi(Pp.g[0] - pred) << 2);
            for (int i = 1; i < 4; i++) key = std::min(key, (absi(Pp.g[i] - pred) << 2) | i);
            const unsigned sel = unsigned(key & 3);
            s[p] = cdf_decode<4, 32, 7>(r, tm.edge[ctx][sel]);
        } else {
            const int pr = med3(R[p - 1], R[p - 4], R[p - 5]);
            s[p] = cdf_decode<4, 32, 7>(r, tm.in[pr][s[p - 5]][s[p - 4]][s[p - 1]]);
        }
        G[p] = Pp.g[s[p]];
        R[p] = Pp.rank[s[p]];
    }
    uint32_t word = 0;
    for (int p = 0; p < 16; p++) word |= s[p] << (2 * p);
    put_le(W, pos, word, 4);
}

// ---------------------------------------------------------------------------------------------------------------
// type 4: BC2 explicit alpha (8.4)
// ---------------------------------------------------------------------------------------------------------------
inline void word_t4(Rans& r, Models& M, uint8_t* W, int64_t pos, int64_t P) {
    const uint32_t llo = rd32(W, pos - 16), lhi = rd32(W, pos - 12);
    unsigned Ln[4] = {(llo >> 12) & 15, (llo >> 28) & 15, (lhi >> 12) & 15, (lhi >> 28) & 15};
    unsigned An[4] = {0, 0, 0, 0};
    if (P != 0) {
        const uint32_t ahi = rd32(W, pos + P + 4);
        for (int x = 0; x < 4; x++) An[x] = (ahi >> (16 + 4 * x)) & 15;
    }
    unsigned s[16];
    for (int p = 0; p < 16; p++) {
        const int x = p & 3, y = p >> 2;
        unsigned a, b, c;
        if (y == 0) {
            a = (x == 0) ? Ln[0] : s[p - 1];
            b = An[x];
            c = (x == 0) ? Ln[0] : An[x - 1];
        } else if (x == 0) {
            a = Ln[y];
            b = s[p - 4];
            c = Ln[y - 1];
        } else {
            a = s[p - 1];
            b = s[p - 4];
            c = s[p - 5];
        }
        s[p] = cdf_decode<16, 4, 6>(r, M.t4[a][b][c]);
    }
    uint64_t word = 0;
    for (int p = 0; p < 16; p++) word |= uint64_t(s[p]) << (4 * p);
    put_le(W, pos, word, 8);
}

// ---------------------------------------------------------------------------------------------------------------
// types 5..8: raw pixels of n = 1..4 bytes (8.5)
// ---------------------------------------------------------------------------------------------------------------
M2_INLINE int ctxval(int v) {
    const int a = v < 0 ? ~v : v;
    return (v < 0 ? 8 : 0) + std::min(7, int(bitlen(unsigned(a))));
}

// w[i] += sign(dd[i]) * sign(r) for the 8 lanes (wrapping s16)
M2_INLINE void lms_update(int16_t* w, const int16_t* dd, int r) {
#if M2_SSE2
    const __m128i d = _mm_load_si128(reinterpret_cast<const __m128i*>(dd));
    const __m128i zero = _mm_setzero_si128();
    const __m128i neg = _mm_cmpgt_epi16(zero, d);   // -1 where dd < 0
    const __m128i pos = _mm_cmpgt_epi16(d, zero);   // -1 where dd > 0
    const __m128i sgn = _mm_sub_epi16(neg, pos);    // sign(dd)
    __m128i wv = _mm_load_si128(reinterpret_cast<const __m128i*>(w));
    wv = (r < 0) ? _mm_sub_epi16(wv, sgn) : _mm_add_epi16(wv, sgn);
    _mm_store_si128(reinterpret_cast<__m128i*>(w), wv);
#else
    for (int i = 0; i < 8; i++)
        if (dd[i] != 0) w[i] = int16_t(uint16_t(w[i]) + uint16_t(((dd[i] < 0) == (r < 0)) ? 1 : 0xFFFF));
#endif
}

// sum of products of 8 s16 lanes, exact in 32 bits
M2_INLINE int dot8(const int16_t* a, const int16_t* b) {
#if M2_SSE2
    __m128i p = _mm_madd_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(a)),
                               _mm_load_si128(reinterpret_cast<const __m128i*>(b)));
    p = _mm_add_epi32(p, _mm_shuffle_epi32(p, 0x4E));
    p = _mm_add_epi32(p, _mm_shuffle_epi32(p, 0xB1));
    return _mm_cvtsi128_si32(p);
#else
    int s = 0;
    for (int i = 0; i < 8; i++) s += int(a[i]) * int(b[i]);
    return s;
#endif
}

template <int T>
inline void word_pixel(Rans& r, Channel* ch, uint8_t* W, int64_t pos, int64_t P) {
    constexpr int n = T - 4;
    alignas(16) int16_t dh[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    alignas(16) int16_t dv[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    alignas(16) int16_t dg[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    auto w = [&](int64_t i) -> int { return int(W[i]); };
    const bool hasP = P != 0;
    if constexpr (T == 5) {
        dh[0] = int16_t(w(pos - 2) - w(pos - 3));
        dh[1] = int16_t(w(pos - 1) - w(pos - 2));
        if (hasP) {
            for (int i = 0; i < 4; i++) dv[i] = int16_t(w(pos + P - 2 + i) - w(pos + P - 1 + i));
            dv[5] = int16_t(w(pos + P - 1) - w(pos - 1));
            dv[6] = int16_t(w(pos + P) - w(pos + 2 * P));
            dv[7] = int16_t(w(pos + P + 1) - w(pos + 2 * P + 1));
        }
    } else if constexpr (T == 6) {
        for (int i = 0; i < 4; i++) dh[i] = int16_t(w(pos - 4 + i) - w(pos - 6 + i));
        if (hasP) {
            int a[10], c[8];
            for (int i = 0; i < 10; i++) a[i] = w(pos + P - 4 + i);
            for (int i = 0; i < 4; i++) {
                c[i] = w(pos - 4 + i);
                c[4 + i] = w(pos + 2 * P + i);
            }
            for (int i = 0; i < 8; i++) {
                dv[i] = int16_t(a[i] - c[i]);
                dg[i] = int16_t(a[i] - a[i + 2]);
            }
        }
    } else if constexpr (T == 7) {
        for (int i = 0; i < 3; i++) dh[i] = int16_t(w(pos - 3 + i) - w(pos - 6 + i));
        if (hasP) {
            int a[9], c[6];
            for (int i = 0; i < 9; i++) a[i] = w(pos + P - 3 + i);
            for (int i = 0; i < 3; i++) {
                c[i] = w(pos - 3 + i);
                c[3 + i] = w(pos + 2 * P + i);
            }
            for (int i = 0; i < 6; i++) {
                dv[i] = int16_t(a[i] - c[i]);
                dg[i] = int16_t(a[i] - a[i + 3]);
            }
        }
    } else {
        for (int i = 0; i < 4; i++) dh[i] = int16_t(w(pos - 4 + i) - w(pos - 8 + i));
        if (hasP) {
            int a[12], c[8];
            for (int i = 0; i < 12; i++) a[i] = w(pos + P - 4 + i);
            for (int i = 0; i < 4; i++) {
                c[i] = w(pos - 4 + i);
                c[4 + i] = w(pos + 2 * P + i);
            }
            for (int i = 0; i < 8; i++) {
                dv[i] = int16_t(a[i] - c[i]);
                dg[i] = int16_t(a[i] - a[i + 4]);
            }
        }
    }

    uint8_t outb[4];
    int delta[4] = {0, 0, 0, 0};
    for (int k = 0; k < n; k++) {
        if (k >= 1) {
            if constexpr (T == 6)
                dh[4] = int16_t(delta[0]);
            else if constexpr (T >= 7)
                dh[3 + k] = int16_t(delta[k - 1]);
        }
        int cb, cc;
        if constexpr (T == 5) {
            cb = dh[1];
            cc = dv[5];
        } else if constexpr (T == 6) {
            cb = dh[2 + k];
            cc = dv[2 + k];
        } else {
            cb = dh[k];
            cc = dv[k];
        }
        Channel& c = ch[k];
        int sum = dot8(dh, c.w1);
        if (hasP) {
            sum += dot8(dv, c.w2);
            if constexpr (T >= 6) sum += dot8(dg, c.w3);
        }
        const int esi = (sum + 0x800) >> 12;
        const unsigned sy = cdf_decode<16, 8, 7>(r, c.cdf[ctxval(esi) * 256 + ctxval(cb) * 16 + ctxval(cc)]);
        unsigned v = kResBase[sy];
        if (kResBits[sy] > 0) v += raw_bits(r, kResBits[sy]);
        const int res = int(int8_t(uint8_t((v >> 1) ^ (0u - (v & 1)))));
        if (res != 0) {
            lms_update(c.w1, dh, res);
            if (hasP) {
                lms_update(c.w2, dv, res);
                if constexpr (T >= 6) lms_update(c.w3, dg, res);
            }
        }
        const unsigned low = unsigned(esi + res) & 0xFF;
        delta[k] = int(int8_t(uint8_t(low)));
        outb[k] = uint8_t(unsigned(W[pos - n + k]) + low);
    }
    for (int k = 0; k < n; k++) W[pos + k] = outb[k];
}

// ---------------------------------------------------------------------------------------------------------------
// BC3 alpha palette (8.6)
// ---------------------------------------------------------------------------------------------------------------
M2_INLINE void alpha_palette(int a0, int a1, int p[8]) {
    p[0] = a0;
    p[1] = a1;
    if (a0 > a1) {
        for (int i = 2; i < 8; i++) p[i] = ((a0 * (8 - i) + a1 * (i - 1)) * 36) >> 8;
    } else {
        for (int i = 2; i < 6; i++) p[i] = ((a0 * (6 - i) + a1 * (i - 1)) * 51) >> 8;
        p[6] = 0;
        p[7] = 255;
    }
}

struct T0Ctx {
    int L0, L1, A0, A1, Qh, Ql, Qs, sumLA, fL;
};

template <bool DEC>
M2_INLINE uint64_t t0_expert0(Rans& r, T0E0& m, const T0Ctx& c, uint32_t O[2]) {
    uint64_t cost = 0;
    unsigned t0 = 0, t1 = 0, known = 0;
    if constexpr (!DEC) {
        t0 = zigzag(int(O[0]) - c.Qh, 8);
        t1 = zigzag(int(O[1]) - c.Ql, 8);
        known = bitlen(t0 | t1);
    }
    const unsigned c1 = bitlen(unsigned(((absi(c.A0 - c.A1) + absi(c.L0 - c.L1)) >> 1) & 0xFF));
    const unsigned c2 = bitlen(unsigned(absi(c.Qh - c.Ql) & 0xFF));
    const unsigned cls = cs9<DEC>(r, m.cls[c1][c2], cost, known);
    unsigned a0 = 0, a1 = 0, prev = 0;
    for (unsigned it = 0; it < cls; it++) {
        const unsigned j = cls - 1 - it;
        uint16_t* nd = m.node[c2][cls - 1][it][prev];
        const unsigned b1 = b14<DEC>(r, nd[0], cost, (t0 >> j) & 1);
        const unsigned b2 = b14<DEC>(r, nd[1 + b1], cost, (t1 >> j) & 1);
        a0 = 2 * a0 + b1;
        a1 = 2 * a1 + b2;
        prev = 2 * b1 + b2;
    }
    if constexpr (DEC) {
        O[0] = unzig(a0, c.Qh, 8);
        O[1] = unzig(a1, c.Ql, 8);
    }
    return cost;
}

// reconstruction of expert 1 / 2 from mean m, magnitude v and sign bit b; fails outside 0..255
M2_INLINE void t0_rebuild(int m, int v, unsigned b, uint32_t O[2]) {
    const int dp = b ? -v : v;
    const int o0 = m + (dp >> 1) + (dp & 1);
    const int o1 = o0 - dp;
    if (o0 < 0 || o0 > 255 || o1 < 0 || o1 > 255) throw_fail("alpha endpoint out of range");
    O[0] = uint32_t(o0);
    O[1] = uint32_t(o1);
}

template <bool DEC>
M2_INLINE uint64_t t0_expert1(Rans& r, T0E1& m, const T0Ctx& c, uint32_t O[2]) {
    uint64_t cost = 0;
    unsigned km = 0, kb = 0, kv = 0;
    if constexpr (!DEC) {
        const int kd = int(O[0]) - int(O[1]);
        km = unsigned((int(O[0]) + int(O[1])) >> 1);
        kb = kd <= 0 ? 1 : 0;
        kv = unsigned(absi(kd));
    }
    const unsigned cx = unsigned((c.Qs >> 3) * 4 + (c.sumLA >> 7));
    const unsigned h = cs16c<DEC>(r, m.mhi[cx], cost, km >> 4);
    const unsigned l = cs16c<DEC>(r, m.mlo[h][cx], cost, km & 15);
    const unsigned mm = 16 * h + l;
    const unsigned b = b15<DEC>(r, m.b[bitlen(unsigned(c.sumLA >> 2))][c.fL], cost, kb);
    const unsigned cy = 2 * mm + b;
    const unsigned h1 = cs16c<DEC>(r, m.vhi[cy], cost, kv >> 4);
    const unsigned l1 = cs16c<DEC>(r, m.vlo[h1][cy], cost, kv & 15);
    if constexpr (DEC) t0_rebuild(int(mm), int(16 * h1 + l1), b, O);
    return cost;
}

template <bool DEC>
M2_INLINE uint64_t t0_expert2(Rans& r, T0E2& m, const T0Ctx& c, uint32_t O[2]) {
    uint64_t cost = 0;
    unsigned km = 0, kb = 0, kv = 0;
    if constexpr (!DEC) {
        const int kd = int(O[0]) - int(O[1]);
        km = unsigned((int(O[0]) + int(O[1])) >> 1);
        kb = kd <= 0 ? 1 : 0;
        kv = unsigned(absi(kd));
    }
    const unsigned bl1 = bitlen(unsigned(absi(c.L0 - c.L1)));
    const unsigned b = b15<DEC>(r, m.b[bl1][c.fL], cost, kb);
    const unsigned bp = bitlen(unsigned((c.A0 + c.A1) >> 2));
    const unsigned cy = 16 * bl1 + b + 2 * bp;
    const unsigned h1 = cs16c<DEC>(r, m.vhi[cy], cost, kv >> 4);
    const unsigned l1 = cs16c<DEC>(r, m.vlo[h1][cy], cost, kv & 15);
    const unsigned cz = unsigned((c.Qs >> 5) * 8) + std::min(7u, bitlen(h1));
    const unsigned h = cs16c<DEC>(r, m.mhi[cz], cost, km >> 4);
    const unsigned l = cs16c<DEC>(r, m.mlo[h][cz], cost, km & 15);
    if constexpr (DEC) t0_rebuild(int(16 * h + l), int(16 * h1 + l1), b, O);
    return cost;
}

template <bool DEC>
M2_INLINE uint64_t t0_expert3(Rans& r, T0E3& m, const T0Ctx& c, uint32_t O[2]) {
    uint64_t cost = 0;
    unsigned k0 = 0, k1 = 0;
    if constexpr (!DEC) {
        k0 = O[0];
        k1 = O[1];
    }
    const unsigned c0 = unsigned((c.Qh >> 2) * 8) + std::min(7u, bitlen(unsigned(c.Ql)));
    const unsigned h = cs16c<DEC>(r, m.o0hi[c0], cost, k0 >> 4);
    const unsigned l = cs16c<DEC>(r, m.o0lo[h][c0], cost, k0 & 15);
    const unsigned o0 = 16 * h + l;
    const unsigned c1 = unsigned((c.Ql >> 2) * 8) + std::min(7u, bitlen(o0));
    const unsigned h1 = cs16c<DEC>(r, m.o1hi[c1], cost, k1 >> 4);
    const unsigned l1 = cs16c<DEC>(r, m.o1lo[h1][c1], cost, k1 & 15);
    if constexpr (DEC) {
        O[0] = o0;
        O[1] = 16 * h1 + l1;
    }
    return cost;
}

template <bool DEC>
M2_INLINE uint64_t t0_run(unsigned e, Rans& r, Models& M, const T0Ctx& c, uint32_t O[2]) {
    switch (e) {
        case 0: return t0_expert0<DEC>(r, M.t0e0, c, O);
        case 1: return t0_expert1<DEC>(r, M.t0e1, c, O);
        case 2: return t0_expert2<DEC>(r, M.t0e2, c, O);
        default: return t0_expert3<DEC>(r, M.t0e3, c, O);
    }
}

inline void word_t0(Rans& r, Models& M, uint8_t* W, int64_t pos, int64_t P) {
    T0Ctx c;
    c.L0 = W[pos - 16];
    c.L1 = W[pos - 15];
    if (P == 0) {
        c.A0 = c.L0;
        c.A1 = c.L1;
        c.Qh = c.L0;
        c.Ql = c.L1;
    } else {
        c.A0 = W[pos + P];
        c.A1 = W[pos + P + 1];
        const uint32_t lo = rd32(W, pos - 14), hi = rd32(W, pos - 11), ai = rd32(W, pos + P + 5);
        int pl[8], pa[8];
        alpha_palette(c.L0, c.L1, pl);
        alpha_palette(c.A0, c.A1, pa);
        const int v[8] = {pl[(hi >> 21) & 7], pl[(lo >> 9) & 7], pl[(lo >> 21) & 7], pl[(hi >> 9) & 7],
                          pa[(ai >> 12) & 7], pa[(ai >> 15) & 7], pa[(ai >> 18) & 7], pa[(ai >> 21) & 7]};
        int mx = v[0], mn = v[0];
        for (int i = 1; i < 8; i++) {
            mx = std::max(mx, v[i]);
            mn = std::min(mn, v[i]);
        }
        c.Qh = mx;
        c.Ql = mn;
    }
    c.sumLA = absi(c.L0 - c.L1) + absi(c.A0 - c.A1);
    c.Qs = c.Qh + c.Ql;
    c.fL = (c.L0 <= c.L1) ? 1 : 0;

    uint16_t& mode = M.mode0;
    unsigned u = mode >> 13;
    unsigned cur = mode & 0x1FFF;
    uint64_t cost[4] = {0, 0, 0, 0};
    uint32_t O[2] = {0, 0};
    cost[u] = t0_run<true>(u, r, M, c, O);   // u <= 3 by construction (mode = cur + u * 0x2000, cur <= 0x1FFF)
    for (unsigned e = 0; e < 4; e++)
        if (e != u) cost[e] = t0_run<false>(e, r, M, c, O);
    unsigned best = 0;
    for (unsigned e = 1; e < 4; e++)
        if (cost[e] < cost[best]) best = e;
    if (best == u) {
        cur >>= 2;
    } else {
        const uint64_t nc = uint64_t(cur) + ((cost[u] - cost[best]) >> 1);
        cur = unsigned(nc > 0x1FFF ? 0x1FFF : nc);
        if (cur >= 0x0FA0) {
            u = best;
            cur >>= 3;
        }
    }
    mode = uint16_t(cur + u * 0x2000);
    W[pos] = uint8_t(O[0]);
    W[pos + 1] = uint8_t(O[1]);
}

// ---------------------------------------------------------------------------------------------------------------
// type 1: BC3 alpha indices (8.7)
// ---------------------------------------------------------------------------------------------------------------
inline void word_t1(Rans& r, Models& M, uint8_t* W, int64_t pos, int64_t P) {
    const int a0 = W[pos - 2], a1 = W[pos - 1];
    const int l0 = W[pos - 18], l1 = W[pos - 17];
    const uint32_t llo = rd32(W, pos - 16), lhi = rd32(W, pos - 13);
    int Pv[8], LPv[8], APv[8];
    alpha_palette(a0, a1, Pv);
    alpha_palette(l0, l1, LPv);
    int Av[4] = {0, 0, 0, 0};
    if (P != 0) {
        alpha_palette(W[pos + P - 2], W[pos + P - 1], APv);
        const uint32_t ai = rd32(W, pos + P + 3);
        for (int x = 0; x < 4; x++) Av[x] = APv[(ai >> (12 + 3 * x)) & 7];
    }
    const uint8_t* rank = (a0 > a1) ? kAlphaRank8 : kAlphaRank6;
    const int Lv[4] = {LPv[(llo >> 9) & 7], LPv[(llo >> 21) & 7], LPv[(lhi >> 9) & 7], LPv[(lhi >> 21) & 7]};
    const unsigned d = unsigned(absi(a0 - a1));
    unsigned ctxD = 0;
    if (d != 0) {
        const unsigned bs = bitlen(d) - 1;
        ctxD = bs + ((bs + 1 < 5) ? 1 : 0);
    }
    T1Model& tm = M.t1[ctxD];
    unsigned s[16];
    int V[16], R[16];
    for (int p = 0; p < 16; p++) {
        const int x = p & 3, y = p >> 2;
        if (x == 0 || y == 0) {
            int pred, ctx;
            if (p == 0) {
                pred = Av[0];
                ctx = 0;
            } else if (y == 0) {
                pred = med3(V[p - 1], Av[x], Av[x - 1]);
                ctx = int(s[p - 1]) + 1;
            } else {
                pred = med3(Lv[y], V[p - 4], Lv[y - 1]);
                ctx = int(s[p - 4]) + 9;
            }
            pred &= 0xFF;
            int key = (absi(Pv[0] - pred) << 3);
            for (int i = 1; i < 8; i++) key = std::min(key, (absi(Pv[i] - pred) << 3) | i);
            const unsigned sel = unsigned(key & 7);
            s[p] = cdf_decode<8, 8, 6>(r, tm.edge[ctx][sel]);
        } else {
            const int pr = med3(R[p - 1], R[p - 4], R[p - 5]);
            s[p] = cdf_decode<8, 8, 6>(r, tm.in[pr][s[p - 5]][s[p - 4]][s[p - 1]]);
        }
        V[p] = Pv[s[p]];
        R[p] = rank[s[p]];
    }
    uint64_t word = 0;
    for (int p = 0; p < 16; p++) word |= uint64_t(s[p]) << (3 * p);
    put_le(W, pos, word, 6);
}

}  // namespace typed
}  // namespace m2
}  // namespace arcthaw
