#include "lzma_raw.h"

#include <stdexcept>

namespace arcthaw {
namespace {

using Prob = uint16_t;
constexpr int kBits = 11, kMove = 5;
constexpr uint32_t kTop = 1u << 24;

struct Rc {
    const uint8_t* p; const uint8_t* end; uint32_t range = 0xFFFFFFFFu, code = 0;
    Rc(const uint8_t* b, size_t n) : p(b), end(b + n) {
        if (n < 5 || b[0] != 0) throw std::runtime_error("lzma: bad stream start");
        for (int i = 1; i < 5; i++) code = (code << 8) | b[i];
        p += 5;
    }
    void norm() {
        if (range < kTop) {
            if (p >= end) throw std::runtime_error("lzma: truncated input");
            range <<= 8; code = (code << 8) | *p++;
        }
    }
    int bit(Prob& pr) {
        norm();
        uint32_t bound = (range >> kBits) * pr;
        if (code < bound) { range = bound; pr += ((1 << kBits) - pr) >> kMove; return 0; }
        range -= bound; code -= bound; pr -= pr >> kMove; return 1;
    }
    uint32_t direct(int n) {
        uint32_t r = 0;
        while (n--) {
            norm(); range >>= 1;
            uint32_t b = code >= range; if (b) code -= range;
            r = (r << 1) | b;
        }
        return r;
    }
    uint32_t tree(Prob* probs, int n) {
        uint32_t m = 1;
        for (int i = 0; i < n; i++) m = (m << 1) | bit(probs[m]);
        return m - (1u << n);
    }
    uint32_t rtree(Prob* probs, int n) {   // probs indexed from 1
        uint32_t m = 1, r = 0;
        for (int i = 0; i < n; i++) { uint32_t b = bit(probs[m]); m = (m << 1) | b; r |= b << i; }
        return r;
    }
};

struct LenCoder {
    Prob choice = 1 << 10, choice2 = 1 << 10;
    Prob low[16][8], mid[16][8], high[256];
    LenCoder() { for (auto& a : low) for (auto& p : a) p = 1 << 10; for (auto& a : mid) for (auto& p : a) p = 1 << 10; for (auto& p : high) p = 1 << 10; }
    uint32_t decode(Rc& rc, uint32_t ps) {
        if (!rc.bit(choice)) return rc.tree(low[ps], 3);
        if (!rc.bit(choice2)) return 8 + rc.tree(mid[ps], 3);
        return 16 + rc.tree(high, 8);
    }
};
}  // namespace

std::vector<uint8_t> lzma_raw_decode(const uint8_t* in, size_t in_size, size_t out_size, int lc, int lp, int pb) {
    if (lc > 8 || lp > 4 || pb > 4) throw std::runtime_error("lzma: bad properties");
    Rc rc(in, in_size);
    std::vector<uint8_t> out; out.reserve(out_size);
    const Prob init = 1 << 10;
    std::vector<Prob> lit(size_t(0x300) << (lc + lp), init);
    Prob isMatch[12][16], isRep[12], g0[12], g1[12], g2[12], rep0Long[12][16], slot[4][64], special[116], align[16];
    for (auto& a : isMatch) for (auto& p : a) p = init;
    for (auto& a : rep0Long) for (auto& p : a) p = init;
    for (auto& a : slot) for (auto& p : a) p = init;
    for (int i = 0; i < 12; i++) isRep[i] = g0[i] = g1[i] = g2[i] = init;
    for (auto& p : special) p = init;
    for (auto& p : align) p = init;
    LenCoder len, replen;
    uint32_t state = 0, rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
    const uint32_t pbMask = (1u << pb) - 1, lpMask = (1u << lp) - 1;

    while (out.size() < out_size) {
        size_t pos = out.size();
        uint32_t ps = pos & pbMask;
        if (!rc.bit(isMatch[state][ps])) {
            uint32_t prev = pos ? out[pos - 1] : 0;
            Prob* probs = &lit[size_t(0x300) * (((pos & lpMask) << lc) + (prev >> (8 - lc)))];
            uint32_t sym = 1;
            if (state >= 7) {
                uint32_t mb = out[pos - rep0 - 1];
                do {
                    uint32_t mbit = (mb >> 7) & 1; mb <<= 1;
                    uint32_t b = rc.bit(probs[((1 + mbit) << 8) + sym]);
                    sym = (sym << 1) | b;
                    if (mbit != b) break;
                } while (sym < 0x100);
            }
            while (sym < 0x100) sym = (sym << 1) | rc.bit(probs[sym]);
            out.push_back(uint8_t(sym));
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        uint32_t l;
        if (rc.bit(isRep[state])) {
            if (pos == 0) throw std::runtime_error("lzma: rep at start");
            if (!rc.bit(g0[state])) {
                if (!rc.bit(rep0Long[state][ps])) {
                    if (rep0 >= pos) throw std::runtime_error("lzma: bad distance");
                    state = state < 7 ? 9 : 11; out.push_back(out[pos - rep0 - 1]); continue;
                }
            } else {
                uint32_t d;
                if (!rc.bit(g1[state])) d = rep1;
                else { if (!rc.bit(g2[state])) d = rep2; else { d = rep3; rep3 = rep2; } rep2 = rep1; }
                rep1 = rep0; rep0 = d;
            }
            l = replen.decode(rc, ps); state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2; rep2 = rep1; rep1 = rep0;
            l = len.decode(rc, ps); state = state < 7 ? 7 : 10;
            uint32_t s = rc.tree(slot[l < 4 ? l : 3], 6);
            if (s < 4) rep0 = s;
            else {
                int nd = int(s >> 1) - 1;
                rep0 = (2 | (s & 1)) << nd;
                if (s < 14) rep0 += rc.rtree(special + rep0 - s, nd);   // special[] is 1-based per tree
                else { rep0 += rc.direct(nd - 4) << 4; rep0 += rc.rtree(align, 4); }
                if (rep0 == 0xFFFFFFFFu) break;   // end marker
            }
        }
        l += 2;
        if (rep0 >= pos) throw std::runtime_error("lzma: bad distance");
        if (out.size() + l > out_size) l = uint32_t(out_size - out.size());
        for (uint32_t i = 0; i < l; i++) out.push_back(out[out.size() - rep0 - 1]);
    }
    if (out.size() != out_size) throw std::runtime_error("lzma: size mismatch");
    return out;
}
}  // namespace arcthaw
