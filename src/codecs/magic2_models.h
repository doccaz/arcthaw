// Adaptive model state of one magic2 segment (spec sections 6.1, 7.2, 9). Internal header of the magic2 codec.
#pragma once
#include <cstddef>
#include <cstdint>

#include "magic2_prim.h"
#include "magic2_tables.h"

namespace arcthaw {
namespace m2 {

// Distance coder block (7.2 / 7.7), two instances (D2, D3).
struct DistBlock {
    Cdf<16> cdf[34];   // [0] first stage A, [1] escape, [2 + bitlen(rep0)] first stage B
    uint16_t w[16];    // first stage weights (by state)
    Cdf<16> st3[32];
    Cdf<16> st4[16][32];
    uint16_t bp[16][32];
};

// ---- typed word models, set A (types 0..4), spec 9.2 -------------------------------------------------------------
struct T2E0 {
    Cdf<7> cls0[7][8][8];
    Cdf<8> pl0[6][8][8];
    Cdf<7> cls1[7][7][8][8];
    Cdf<8> pl1[6][8][8];
};
struct T2E1 {
    Cdf<32> first0[8][8];
    Cdf<32> first1[32];
    Cdf<8> ghi[2][32];
    Cdf<8> glo[2][8][32];
    Cdf<32> last[2][32][64];
};
struct T2E2 {
    Cdf<32> first0[32][16];
    Cdf<32> first1[32];
    Cdf<8> ghi[2][32];
    Cdf<8> glo[2][8][32];
    Cdf<32> last[2][32][64];
};
struct T3Model {
    Cdf<4> in[4][4][4][4];   // [pr][s[p-5]][s[p-4]][s[p-1]]
    Cdf<4> edge[9][4];       // [ctx][sel]
};
struct T0E0 {
    Cdf<9> cls[9][9];
    uint16_t node[9][8][8][4][4];
};
struct T0E1 {
    Cdf<16> mhi[256];
    Cdf<16> mlo[16][256];
    uint16_t b[8][2];
    Cdf<16> vhi[512];
    Cdf<16> vlo[16][512];
};
struct T0E2 {
    uint16_t b[16][2];
    Cdf<16> vhi[256];
    Cdf<16> vlo[16][256];
    Cdf<16> mhi[128];
    Cdf<16> mlo[16][128];
};
struct T0E3 {
    Cdf<16> o0hi[512];
    Cdf<16> o0lo[16][512];
    Cdf<16> o1hi[512];
    Cdf<16> o1lo[16][512];
};
struct T1Model {
    Cdf<8> in[8][8][8][8];
    Cdf<8> edge[17][8];
};

// ---- typed word models, set B (types 5..8): one channel model --------------------------------------------------
struct Channel {
    alignas(16) int16_t w1[8];
    alignas(16) int16_t w2[8];
    alignas(16) int16_t w3[8];
    Cdf<16> cdf[4096];
};

struct alignas(64) Models {
    // ---- core coder (7.2)
    uint16_t P01[kClasses][16][2];
    Cdf<16> Akind[kClasses][16];
    Cdf<16> Bkind[16][32];
    uint16_t Wkind[16][16];
    Cdf<8> K1[kClasses];
    Cdf<8> K2[kClasses][2][8];
    uint16_t C2P[kClasses][8][2];
    DistBlock D2, D3;
    Cdf<16> N1c[kClasses][8][2];
    Cdf<16> N2esc[16];
    Cdf<16> RI[kClasses][16];
    Cdf<8> RL[kClasses][16][2];
    Cdf<16> RLX1[kClasses][2][16];
    Cdf<16> RLX2[2];
    Cdf<16> LA1[kClasses][16];
    Cdf<16> LB1[kClasses][256];
    uint16_t LW1[16][kClasses][16];
    Cdf<16> LA2[kClasses][32];
    Cdf<16> LB2[kClasses][256];
    uint16_t LW2[16][kClasses][16];
    // ---- typed words, set A
    T2E0 t2e0;
    T2E1 t2e1;
    T2E2 t2e2;
    T3Model t3[8][2];
    Cdf<16> t4[16][16][16];
    T0E0 t0e0;
    T0E1 t0e1;
    T0E2 t0e2;
    T0E3 t0e3;
    T1Model t1[8];
    // ---- typed words, set B: CH[t][k] for t = 5..8, k = 0 .. t-5
    Channel ch5[1];
    Channel ch6[2];
    Channel ch7[3];
    Channel ch8[4];
    // ---- expert states (8.1)
    uint16_t mode2;
    uint16_t mode0;
};

// Allocates (64-byte aligned, uninitialised) / frees a model block. alloc returns nullptr when out of memory.
Models* models_alloc();
void models_free(Models* m);
// Sets every model to its initial value (a copy of a lazily built master image).
void models_reset(Models* m);

}  // namespace m2
}  // namespace arcthaw
