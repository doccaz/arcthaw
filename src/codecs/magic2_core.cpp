// Segment-level decoder of the magic2 codec: control block parser, model initialisation and the command decoder
// (literals, matches, typed words). See docs/specs/magic2.md.
#include "magic2_core.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

#include "magic2_typed.h"

namespace arcthaw {
namespace m2 {

[[noreturn]] void throw_fail(const char* msg) { throw Fail{msg}; }

// ===================================================================================================================
// models
// ===================================================================================================================
namespace {

template <int N, class A>
void init_cdfs(A& arr) {
    Cdf<N>* p = reinterpret_cast<Cdf<N>*>(&arr);
    const size_t n = sizeof(A) / (sizeof(Cdf<N>));
    for (size_t i = 0; i < n; i++) p[i].init();
}
template <class A>
void fill16(A& arr, uint16_t v) {
    uint16_t* p = reinterpret_cast<uint16_t*>(&arr);
    const size_t n = sizeof(A) / sizeof(uint16_t);
    for (size_t i = 0; i < n; i++) p[i] = v;
}

void init_dist(DistBlock& d) {
    init_cdfs<16>(d.cdf);
    fill16(d.w, 0x8000);
    init_cdfs<16>(d.st3);
    init_cdfs<16>(d.st4);
    fill16(d.bp, 0x2000);
}

void init_channel(Channel& c) {
    std::memset(c.w1, 0, sizeof c.w1);
    std::memset(c.w2, 0, sizeof c.w2);
    std::memset(c.w3, 0, sizeof c.w3);
    init_cdfs<16>(c.cdf);
}

void init_models(Models& m) {
    std::memset(&m, 0, sizeof m);
    fill16(m.P01, 0x2000);
    init_cdfs<16>(m.Akind);
    init_cdfs<16>(m.Bkind);
    fill16(m.Wkind, 0x8000);
    init_cdfs<8>(m.K1);
    init_cdfs<8>(m.K2);
    fill16(m.C2P, 0x2000);
    init_dist(m.D2);
    init_dist(m.D3);
    init_cdfs<16>(m.N1c);
    init_cdfs<16>(m.N2esc);
    init_cdfs<16>(m.RI);
    init_cdfs<8>(m.RL);
    init_cdfs<16>(m.RLX1);
    init_cdfs<16>(m.RLX2);
    init_cdfs<16>(m.LA1);
    init_cdfs<16>(m.LB1);
    fill16(m.LW1, 0x8000);
    init_cdfs<16>(m.LA2);
    init_cdfs<16>(m.LB2);
    fill16(m.LW2, 0x8000);
    // set A
    init_cdfs<7>(m.t2e0.cls0);
    init_cdfs<8>(m.t2e0.pl0);
    init_cdfs<7>(m.t2e0.cls1);
    init_cdfs<8>(m.t2e0.pl1);
    init_cdfs<32>(m.t2e1.first0);
    init_cdfs<32>(m.t2e1.first1);
    init_cdfs<8>(m.t2e1.ghi);
    init_cdfs<8>(m.t2e1.glo);
    init_cdfs<32>(m.t2e1.last);
    init_cdfs<32>(m.t2e2.first0);
    init_cdfs<32>(m.t2e2.first1);
    init_cdfs<8>(m.t2e2.ghi);
    init_cdfs<8>(m.t2e2.glo);
    init_cdfs<32>(m.t2e2.last);
    init_cdfs<4>(m.t3);
    init_cdfs<16>(m.t4);
    init_cdfs<9>(m.t0e0.cls);
    fill16(m.t0e0.node, 0x2000);
    init_cdfs<16>(m.t0e1.mhi);
    init_cdfs<16>(m.t0e1.mlo);
    fill16(m.t0e1.b, 0x4000);
    init_cdfs<16>(m.t0e1.vhi);
    init_cdfs<16>(m.t0e1.vlo);
    fill16(m.t0e2.b, 0x4000);
    init_cdfs<16>(m.t0e2.vhi);
    init_cdfs<16>(m.t0e2.vlo);
    init_cdfs<16>(m.t0e2.mhi);
    init_cdfs<16>(m.t0e2.mlo);
    init_cdfs<16>(m.t0e3.o0hi);
    init_cdfs<16>(m.t0e3.o0lo);
    init_cdfs<16>(m.t0e3.o1hi);
    init_cdfs<16>(m.t0e3.o1lo);
    init_cdfs<8>(m.t1);
    // set B
    for (Channel& c : m.ch5) init_channel(c);
    for (Channel& c : m.ch6) init_channel(c);
    for (Channel& c : m.ch7) init_channel(c);
    for (Channel& c : m.ch8) init_channel(c);
    m.mode2 = 0x2000;
    m.mode0 = 0x6000;
}

struct Master {
    Models* m;
    Master() : m(models_alloc()) {
        if (m) init_models(*m);
    }
    ~Master() { models_free(m); }
};

const Models* master_models() {
    static const Master master;   // thread-safe initialisation
    return master.m;
}

}  // namespace

Models* models_alloc() {
    return static_cast<Models*>(::operator new(sizeof(Models), std::align_val_t(alignof(Models)), std::nothrow));
}
void models_free(Models* m) {
    if (m) ::operator delete(m, std::align_val_t(alignof(Models)));
}
void models_reset(Models* m) {
    const Models* src = master_models();
    if (!src) throw_fail("out of memory");
    std::memcpy(static_cast<void*>(m), static_cast<const void*>(src), sizeof(Models));
}

// ===================================================================================================================
// control block (spec 6)
// ===================================================================================================================
namespace {

struct NumModel {
    uint16_t zp[4];
    unsigned hist;
    unsigned prevk;
    Cdf<16> cdfA[32], cdfB[32];
    uint16_t mant[32][64];

    void init() {
        for (uint16_t& z : zp) z = 0x4000;
        hist = 0;
        prevk = 0;
        for (Cdf<16>& c : cdfA) c.init();
        for (Cdf<16>& c : cdfB) c.init();
        for (auto& row : mant)
            for (uint16_t& v : row) v = 0x4000;
    }
    uint32_t number(Rans& r) {
        const unsigned nz = bin<15, 4>(r, zp[hist]);
        hist = ((hist << 1) | nz) & 3;
        if (nz == 0) {
            prevk = 0;
            return 0;
        }
        const unsigned s1 = cdf_decode<16, 2, 5>(r, cdfA[prevk]);
        const unsigned k = (s1 == 15) ? 15 + cdf_decode<16, 2, 5>(r, cdfB[prevk]) : s1;   // 0 .. 30
        uint32_t v = 1;
        unsigned node = 1;
        for (unsigned i = 0; i < k; i++) {
            const unsigned b = bin<15, 4>(r, mant[k][node]);
            node = ((node << 1) | b) & 63;
            v = (v << 1) | b;
        }
        prevk = k + 1;
        return v;
    }
};

bool op_supported(unsigned op) { return op <= 7 || (op >= 0x0C && op <= 0x0F) || op == 0x3F; }

constexpr uint64_t kMaxCommands = uint64_t(1) << 22;

}  // namespace

void parse_control(const uint8_t* A, size_t lenA, Control& out) {
    out.cmds.clear();
    out.total = 0;
    out.comp_sum = 0;
    Rans r;
    r.init(A, lenA);
    std::unique_ptr<NumModel[]> num(new (std::nothrow) NumModel[3]);
    if (!num) throw_fail("out of memory");
    for (int i = 0; i < 3; i++) num[i].init();
    uint16_t flagP[2] = {0x4000, 0x4000};
    Cdf<16> opA, opB;
    opA.init();
    opB.init();
    unsigned prevflag = 0, prevop = 0;
    for (;;) {
        const unsigned f = bin<15, 5>(r, flagP[prevflag]);
        unsigned op;
        if (f == 0) {
            prevflag = 0;
            const unsigned s = cdf_decode<16, 2, 5>(r, opA);
            if (s < 15) {
                op = kOpMap[s];
            } else {
                cdf_decode<16, 2, 5>(r, opB);
                throw_fail("escaped op");
            }
        } else {
            prevflag = 1;
            op = prevop;
        }
        prevop = op;
        const uint32_t rawlen = num[0].number(r);
        const uint32_t complen = (op == 0x3F) ? rawlen : num[1].number(r);
        const uint32_t aux = (op >= 1 && op <= 0x0B) ? num[2].number(r) : 0;
        if (op == 0x3F && rawlen == 0) break;   // end marker
        if (!op_supported(op)) throw_fail("unsupported op");
        if (rawlen == 0) throw_fail("empty command");
        if (op != 0x3F && complen < 4) throw_fail("modelled payload shorter than 4 bytes");
        if (out.total + rawlen > kSegmentSize) throw_fail("segment output exceeds 512 MiB");
        if (out.cmds.size() >= kMaxCommands) throw_fail("too many commands");
        out.total += rawlen;
        out.comp_sum += complen;
        out.cmds.push_back(Cmd{rawlen, complen, aux, uint8_t(op)});
    }
    if (!r.at_end_state()) throw_fail("control block end state");
}

// ===================================================================================================================
// command decoder
// ===================================================================================================================
namespace {

using namespace typed;

// class of a position: row[(pos - cmd_start) & mask]
struct OpInfo {
    uint8_t row[16];
    unsigned mask;
    bool is_typed;
    unsigned pitch_k;   // multiplier of the pitch formula (0 for core ops)
};

constexpr OpInfo kOpInfo[16] = {
    /* 0x00 */ {{0}, 0, false, 0},
    /* 0x01 */ {{55}, 0, true, 1},
    /* 0x02 */ {{56, 57}, 1, true, 2},
    /* 0x03 */ {{58}, 0, true, 3},
    /* 0x04 */ {{61, 62, 63, 64}, 3, true, 4},
    /* 0x05 */ {{31, 32, 33, 34, 35, 36, 37, 38}, 7, true, 2},
    /* 0x06 */ {{39, 40, 41, 42, 43, 44, 45, 46, 31, 32, 33, 34, 35, 36, 37, 38}, 15, true, 4},
    /* 0x07 */ {{47, 48, 49, 50, 51, 52, 53, 54, 31, 32, 33, 34, 35, 36, 37, 38}, 15, true, 4},
    /* 0x08 */ {{0}, 0, false, 0},   // unsupported (never decoded)
    /* 0x09 */ {{0}, 0, false, 0},
    /* 0x0A */ {{0}, 0, false, 0},
    /* 0x0B */ {{0}, 0, false, 0},
    /* 0x0C */ {{1, 2}, 1, false, 0},
    /* 0x0D */ {{3, 4, 5, 6}, 3, false, 0},
    /* 0x0E */ {{7, 8, 9, 10, 11, 12, 13, 14}, 7, false, 0},
    /* 0x0F */ {{15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30}, 15, false, 0},
};

struct ClassWord {
    uint8_t t[kClasses];
    constexpr ClassWord() : t{} {
        for (unsigned i = 0; i < kClasses; i++) t[i] = kNoWord;
        t[31] = 2;
        t[35] = 3;
        t[39] = 4;
        t[47] = 0;
        t[49] = 1;
        t[55] = 5;
        t[56] = 6;
        t[58] = 7;
        t[61] = 8;
    }
};
constexpr ClassWord kClassWord{};

// ---- distance list (7.1)
M2_INLINE void insert_explicit(uint32_t* rep, uint32_t D) {
    rep[21] = rep[20];
    rep[20] = rep[19];
    rep[19] = rep[18];
    rep[18] = rep[17];
    rep[17] = D;
}
M2_INLINE void use_rep(uint32_t* rep, unsigned idx, uint32_t deflt) {
    if (idx == 0) return;
    const uint32_t v = rep[idx];
    if (idx < 17) {
        for (unsigned i = idx; i > 0; i--) rep[i] = rep[i - 1];
    } else {
        for (unsigned i = 16; i > 0; i--) rep[i] = rep[i - 1];
        for (unsigned i = idx; i < 21; i++) rep[i] = rep[i + 1];
        rep[21] = deflt;
    }
    rep[0] = v;
}

// ---- number coder (7.6)
M2_INLINE uint32_t number_coder(Rans& r, Cdf<16>& c1, Cdf<16>& c2) {
    const unsigned s1 = cdf_decode<16, 4, 6>(r, c1);
    if (s1 <= 7) return s1;
    const unsigned s2 = cdf_decode<16, 4, 6>(r, c2);
    const unsigned e = kNumBits[s2];
    uint32_t v = s1 + kNumBase[s2];
    if (e > 3) v += raw_bits(r, e - 3) << 3;
    return v;
}

// ---- distance coder (7.7)
template <bool D3>
M2_INLINE uint32_t distance_coder(Rans& r, DistBlock& blk, unsigned state, uint32_t rep0) {
    const unsigned nb0 = bitlen(rep0);
    unsigned s = cdf_decode_mixed<2, 5>(r, blk.cdf[0], blk.cdf[2 + nb0], blk.w[state]);
    if (D3 && s == 15) s = 15 + cdf_decode<16, 2, 5>(r, blk.cdf[1]);
    const unsigned e = kDistBits[s];
    uint32_t v = kDistBase[s];
    unsigned s3 = 0;
    if (e > 5) {
        s3 = cdf_decode<16, 4, 6>(r, blk.st3[s]);
        v += s3 << (std::max(e, 9u) - 4);
        if (e >= 10) v += raw_bits(r, e - 9) << 5;
    }
    const unsigned t = cdf_decode<16, 8, 7>(r, blk.st4[s3][s]);
    const unsigned bit = bin<14, 5>(r, blk.bp[s3][s]);
    return v + 2 * t + bit;
}

M2_INLINE unsigned rep_length(Rans& r, Models& M, unsigned cls, unsigned state, unsigned idx) {
    const unsigned b = idx != 0;
    unsigned len = cdf_decode<8, 16, 7>(r, M.RL[cls][state][b]) + 3;
    if (len == 10) len = 10 + number_coder(r, M.RLX1[cls][b][state], M.RLX2[b]);
    return len;
}

// Copies `len` bytes from distance D+1 back, byte-forward semantics (overlapping copies replicate the pattern).
M2_INLINE void copy_match(uint8_t* dst, uint32_t D, unsigned len) {
    const uint8_t* src = dst - 1 - D;
    if (D >= 15) {   // distance >= 16: wide copies; may write up to 15 bytes past dst + len (slack, overwritten later)
#if M2_SSE2
        for (unsigned i = 0; i < len; i += 16)
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
#else
        if (D + 1 >= len) {
            std::memcpy(dst, src, len);
        } else {
            for (unsigned i = 0; i < len; i++) dst[i] = src[i];
        }
#endif
    } else {
        for (unsigned i = 0; i < len; i++) dst[i] = src[i];
    }
}

constexpr int64_t kMaxDistBack = 131071;
constexpr int64_t kPollBytes = int64_t(1) << 22;

template <bool TYPED>
void chunk_loop(Models& M, Rans& r, uint8_t* W, int64_t& pos_io, int64_t end, uint32_t& state_io, uint32_t* rep_io,
                const OpInfo& oi, uint32_t deflt, int64_t pitch, const std::atomic<bool>* cancel) {
    int64_t pos = pos_io;
    unsigned state = state_io;
    uint32_t rep[22];
    std::memcpy(rep, rep_io, sizeof rep);
    const int64_t cmd_start = pos;
    const unsigned mask = oi.mask;
    const uint8_t* row = oi.row;

    while (pos < end) {
        if (cancel && cancel->load(std::memory_order_relaxed)) throw_fail("cancelled");
        const int64_t lim = std::min(end, pos + kPollBytes);
        while (pos < lim) {
            const unsigned cls = row[(unsigned(pos - cmd_start)) & mask];
            const unsigned b0 = bin<14, 5>(r, M.P01[cls][state][0]);
            if constexpr (TYPED) {
                const unsigned wt = kClassWord.t[cls];
                if (b0 == 0 && wt != kNoWord) {
                    if (bin<14, 5>(r, M.P01[cls][state][1]) == 1) {
                        const int64_t wsz = kWordBytes[wt];
                        if (pos + wsz > end) throw_fail("typed word overruns the command");
                        switch (wt) {
                            case 0: word_t0(r, M, W, pos, pitch); break;
                            case 1: word_t1(r, M, W, pos, pitch); break;
                            case 2: word_t2(r, M, W, pos, pitch, mask); break;
                            case 3: word_t3(r, M, W, pos, pitch, mask); break;
                            case 4: word_t4(r, M, W, pos, pitch); break;
                            case 5: word_pixel<5>(r, M.ch5, W, pos, pitch); break;
                            case 6: word_pixel<6>(r, M.ch6, W, pos, pitch); break;
                            case 7: word_pixel<7>(r, M.ch7, W, pos, pitch); break;
                            default: word_pixel<8>(r, M.ch8, W, pos, pitch); break;
                        }
                        pos += wsz;
                        state = kStateAfterWord;
                        continue;
                    }
                }
            }
            const unsigned prev = W[pos - 1];
            const uint32_t rep0 = rep[0];
            const unsigned e = W[pos - 1 - int64_t(rep0)];
            if (b0 == 0) {
                // ---- literal (7.4)
                const unsigned s1 = cdf_decode_mixed<4, 6>(r, M.LA1[cls][e >> 4], M.LB1[cls][prev], M.LW1[prev >> 4][cls][state]);
                const unsigned i2 = (s1 == (e >> 4)) ? 16 + (e & 15) : s1;
                const unsigned s2 = cdf_decode_mixed<8, 7>(r, M.LA2[cls][i2], M.LB2[cls][prev], M.LW2[prev >> 4][cls][state]);
                W[pos] = uint8_t(16 * s1 + s2);
                pos++;
                state = kStateAfterLiteral[state];
            } else {
                // ---- match (7.5)
                const unsigned nb0 = bitlen(rep0);
                const unsigned kind = cdf_decode_mixed<4, 6>(r, M.Akind[cls][state], M.Bkind[e >> 4][nb0], M.Wkind[prev >> 4][state]);
                uint32_t D;
                unsigned len, ns;
                bool expl = false;
                switch (kind) {
                    case 0:
                        D = rep[0];
                        len = 1;
                        ns = kStateAfterShortRep[state];
                        break;
                    case 1: {
                        const unsigned s2 = cdf_decode<8, 8, 6>(r, M.K1[cls]);
                        const unsigned s3 = cdf_decode<8, 16, 7>(r, M.K2[cls][state > 9][s2]);
                        D = 8 * s2 + s3;
                        len = 2;
                        ns = kStateAfterNew[state];
                        expl = true;
                        break;
                    }
                    case 2: {
                        D = distance_coder<false>(r, M.D2, state, rep0);
                        if (int64_t(D) > pos + kMaxDistBack) throw_fail("distance before the window");
                        const unsigned nb = bitlen(D);
                        len = 3 + bin<14, 5>(r, M.C2P[cls][nb >> 2][state == 0]);
                        ns = kStateAfterNew[state];
                        expl = true;
                        break;
                    }
                    case 3: {
                        D = distance_coder<true>(r, M.D3, state, rep0);
                        if (int64_t(D) > pos + kMaxDistBack) throw_fail("distance before the window");
                        const unsigned nb = bitlen(D);
                        len = 5 + number_coder(r, M.N1c[cls][nb >> 2][state == 0], M.N2esc[nb >> 2]);
                        ns = kStateAfterNew[state];
                        expl = true;
                        break;
                    }
                    case 4: case 5: case 6: case 7: case 8: case 9: {
                        const unsigned idx = kRepDirect[kind - 4];
                        D = rep[idx];
                        use_rep(rep, idx, deflt);
                        len = rep_length(r, M, cls, state, idx);
                        ns = kStateAfterRep[state];
                        break;
                    }
                    case 10: {
                        const unsigned k = cdf_decode<16, 4, 6>(r, M.RI[cls][state]);
                        const unsigned idx = kRepCoded[k];
                        D = rep[idx];
                        use_rep(rep, idx, deflt);
                        len = rep_length(r, M, cls, state, idx);
                        ns = kStateAfterRep[state];
                        break;
                    }
                    case 11:
                        throw_fail("unsupported match kind 11");
                    default: {   // 12 .. 15
                        use_rep(rep, kind - 12, deflt);
                        D = rep[0];
                        len = 2;
                        ns = kStateAfterRep[state];
                        break;
                    }
                }
                if (expl) insert_explicit(rep, D);
                if (pos + int64_t(len) > end) throw_fail("match overruns the command");
                if (int64_t(D) > pos + kMaxDistBack) throw_fail("distance before the window");
                copy_match(W + pos, D, len);
                pos += len;
                state = ns;
            }
        }
    }
    pos_io = pos;
    state_io = state;
    std::memcpy(rep_io, rep, sizeof rep);
}

}  // namespace

void decode_commands(const Control& ctl, const uint8_t* B, size_t lenB, uint8_t* W, Models& M,
                     const std::atomic<bool>* cancel) {
    if (ctl.comp_sum != lenB) throw_fail("block B size mismatch");
    int64_t pos = 0;
    size_t boff = 0;
    uint32_t state = 0;
    uint32_t rep[22];
    std::memset(rep, 0, sizeof rep);
    for (const Cmd& c : ctl.cmds) {
        if (cancel && cancel->load(std::memory_order_relaxed)) throw_fail("cancelled");
        const uint8_t* payload = B + boff;   // boff + complen <= lenB (sum check above)
        boff += c.complen;
        if (c.op == 0x3F) {
            std::memcpy(W + pos, payload, c.rawlen);
            pos += c.rawlen;
            continue;
        }
        const OpInfo& oi = kOpInfo[c.op];
        int64_t pitch = 0;
        if (oi.is_typed) {
            const uint32_t pu = uint32_t(uint64_t(c.aux) * oi.pitch_k);   // 32-bit wrapping product
            if (pu != 0 && (pu < 16 || pu > 65536)) throw_fail("invalid pitch");
            pitch = -int64_t(pu);
        }
        Rans r;
        r.init(payload, c.complen);
        const int64_t end = pos + c.rawlen;
        const uint32_t deflt = std::max(oi.mask, 7u);
        if (oi.is_typed)
            chunk_loop<true>(M, r, W, pos, end, state, rep, oi, deflt, pitch, cancel);
        else
            chunk_loop<false>(M, r, W, pos, end, state, rep, oi, deflt, pitch, cancel);
        if (!r.at_end_state()) throw_fail("payload end state");
    }
    if (uint64_t(pos) != ctl.total) throw_fail("output size mismatch");
}

}  // namespace m2
}  // namespace arcthaw
