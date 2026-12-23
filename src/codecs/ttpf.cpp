// Decoder for the "ttpf" container stage (stream header A = 2, B = 2), see docs/specs/ttpf.md.
//
// The input is a header, a sequence of records and a one-byte terminator. Records:
//   tag 1  literal bytes
//   tag 2  a run of zero bytes
//   tag 4  a deflate region that was replaced by its inflated bytes: re-compressed with libdeflate level 12
//   tag 6  a texture region that was replaced by a re-organised form of an entropy-coded format. It is restored in
//          four steps: parse the payload, build static probability models, rANS-encode every chunk of every stream,
//          and merge the resulting per-stream byte strings by replaying a lock-step decoder (the replay decides the
//          order in which the bytes of the streams are interleaved in the output).
//
// Threading model (the classic ordered pipeline):
//   reader  (the calling thread)  parses record headers, reads payloads, queues records in input order;
//   workers (`threads` of them)   restore tag 4 and tag 6 records (literal and zero-run records need no worker);
//   writer  (one extra thread)    hands finished records to the write callback strictly in input order.
// Memory in flight (queued payloads plus outputs not yet written) is bounded: the reader blocks when the budget is
// used up, and always admits one record when nothing is in flight. Records are linked into two intrusive lists
// (decode queue, output order) so that queueing a record can never throw.
//
// Failure handling: a record that fails is marked failed; the writer writes every record before it and then stops at
// the failed one, so the written prefix and the error message do not depend on the thread count. Once any record has
// failed the reader stops reading and workers skip later records. The writer's exit sets `abort`, which wakes and ends
// every thread; ttpf_decode joins all of them before it returns.
#include "ttpf.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace arcthaw {
namespace {

// ---- constant tables from docs/specs/ttpf_tables.json -------------------------------------------------------------
// Static model parameters: kModelParams[g][m] = p[0..10] (see section 7.2 of the specification).
constexpr uint32_t kModelParams[8][16][11] = {
    {   // g = 0 (symbol width 1)
        {32768, 32768, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {38761, 26775, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {44484, 21052, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {49818, 15718, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {54623, 10913, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {58721, 6815, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {61911, 3625, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {64036, 1500, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65121, 415, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65477, 59, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65534, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65535, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65535, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65535, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65535, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {65535, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    },
    {   // g = 1 (symbol width 2)
        {16384, 16384, 16384, 0, 0, 0, 0, 0, 0, 0, 0},
        {21168, 17592, 13388, 0, 0, 0, 0, 0, 0, 0, 0},
        {26354, 18130, 10526, 0, 0, 0, 0, 0, 0, 0, 0},
        {31900, 17918, 7859, 0, 0, 0, 0, 0, 0, 0, 0},
        {37750, 16874, 5456, 0, 0, 0, 0, 0, 0, 0, 0},
        {43800, 14920, 3408, 0, 0, 0, 0, 0, 0, 0, 0},
        {49850, 12062, 1812, 0, 0, 0, 0, 0, 0, 0, 0},
        {55537, 8499, 750, 0, 0, 0, 0, 0, 0, 0, 0},
        {60308, 4812, 208, 0, 0, 0, 0, 0, 0, 0, 0},
        {63575, 1901, 30, 0, 0, 0, 0, 0, 0, 0, 0},
        {65132, 402, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {65511, 23, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {65533, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {65533, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {65533, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {65533, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
    },
    {   // g = 2 (symbol width 3)
        {8192, 8192, 8192, 8192, 0, 0, 0, 0, 0, 0, 0},
        {11073, 10095, 8796, 6694, 0, 0, 0, 0, 0, 0, 0},
        {14406, 11948, 9065, 5263, 0, 0, 0, 0, 0, 0, 0},
        {18234, 13666, 8958, 3930, 0, 0, 0, 0, 0, 0, 0},
        {22624, 15126, 8437, 2728, 0, 0, 0, 0, 0, 0, 0},
        {27657, 16143, 7460, 1704, 0, 0, 0, 0, 0, 0, 0},
        {33414, 16436, 6031, 906, 0, 0, 0, 0, 0, 0, 0},
        {39920, 15616, 4250, 375, 0, 0, 0, 0, 0, 0, 0},
        {47024, 13284, 2406, 104, 0, 0, 0, 0, 0, 0, 0},
        {54201, 9375, 950, 15, 0, 0, 0, 0, 0, 0, 0},
        {60388, 4744, 200, 1, 0, 0, 0, 0, 0, 0, 0},
        {64250, 1262, 10, 1, 0, 0, 0, 0, 0, 0, 0},
        {65456, 74, 1, 1, 0, 0, 0, 0, 0, 0, 0},
        {65529, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
        {65529, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
        {65529, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
    },
    {   // g = 3 (symbol width 4)
        {4096, 4096, 4096, 4096, 4096, 0, 0, 0, 0, 0, 0},
        {5665, 5407, 5048, 4398, 3347, 0, 0, 0, 0, 0, 0},
        {7539, 6867, 5973, 4532, 2632, 0, 0, 0, 0, 0, 0},
        {9773, 8461, 6833, 4479, 1965, 0, 0, 0, 0, 0, 0},
        {12447, 10177, 7564, 4218, 1364, 0, 0, 0, 0, 0, 0},
        {15679, 11977, 8072, 3730, 852, 0, 0, 0, 0, 0, 0},
        {19640, 13774, 8217, 3016, 453, 0, 0, 0, 0, 0, 0},
        {24559, 15361, 7808, 2124, 188, 0, 0, 0, 0, 0, 0},
        {30704, 16320, 6642, 1203, 52, 0, 0, 0, 0, 0, 0},
        {38280, 15920, 4688, 476, 7, 0, 0, 0, 0, 0, 0},
        {47169, 13219, 2372, 99, 1, 0, 0, 0, 0, 0, 0},
        {56354, 7896, 631, 4, 1, 0, 0, 0, 0, 0, 0},
        {63248, 2208, 34, 1, 1, 0, 0, 0, 0, 0, 0},
        {65465, 57, 1, 1, 1, 0, 0, 0, 0, 0, 0},
        {65521, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0},
        {65521, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0},
    },
    {   // g = 4 (symbol width 5)
        {2048, 2048, 2048, 2048, 2048, 2048, 0, 0, 0, 0, 0},
        {2865, 2799, 2704, 2524, 2200, 1673, 0, 0, 0, 0, 0},
        {3858, 3682, 3434, 2986, 2266, 1316, 0, 0, 0, 0, 0},
        {5063, 4709, 4230, 3418, 2240, 982, 0, 0, 0, 0, 0},
        {6536, 5912, 5088, 3782, 2109, 682, 0, 0, 0, 0, 0},
        {8366, 7314, 5988, 4036, 1865, 426, 0, 0, 0, 0, 0},
        {10688, 8952, 6888, 4108, 1507, 227, 0, 0, 0, 0, 0},
        {13713, 10847, 7680, 3904, 1062, 94, 0, 0, 0, 0, 0},
        {17758, 12946, 8160, 3320, 602, 26, 0, 0, 0, 0, 0},
        {23272, 15008, 7960, 2344, 237, 4, 0, 0, 0, 0, 0},
        {30841, 16327, 6610, 1187, 48, 1, 0, 0, 0, 0, 0},
        {41006, 15348, 3947, 316, 1, 1, 0, 0, 0, 0, 0},
        {53291, 9957, 1104, 14, 1, 1, 0, 0, 0, 0, 0},
        {63380, 2084, 22, 1, 1, 1, 0, 0, 0, 0, 0},
        {65505, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
        {65505, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
    },
    {   // g = 5 (symbol width 6)
        {1024, 1024, 1024, 1024, 1024, 1024, 1024, 0, 0, 0, 0},
        {1441, 1423, 1400, 1352, 1262, 1099, 837, 0, 0, 0, 0},
        {1951, 1907, 1841, 1717, 1493, 1133, 658, 0, 0, 0, 0},
        {2577, 2487, 2354, 2115, 1709, 1120, 491, 0, 0, 0, 0},
        {3350, 3186, 2956, 2544, 1890, 1055, 341, 0, 0, 0, 0},
        {4324, 4042, 3657, 2994, 2019, 932, 213, 0, 0, 0, 0},
        {5581, 5107, 4476, 3444, 2055, 754, 113, 0, 0, 0, 0},
        {7258, 6454, 5424, 3840, 1952, 531, 47, 0, 0, 0, 0},
        {9579, 8179, 6473, 4080, 1660, 301, 13, 0, 0, 0, 0},
        {12907, 10365, 7504, 3980, 1171, 119, 2, 0, 0, 0, 0},
        {17852, 12988, 8164, 3304, 594, 23, 1, 0, 0, 0, 0},
        {25441, 15565, 7673, 1974, 155, 1, 1, 0, 0, 0, 0},
        {37208, 16084, 4978, 552, 4, 1, 1, 0, 0, 0, 0},
        {53649, 9731, 1042, 4, 1, 1, 1, 0, 0, 0, 0},
        {65147, 327, 1, 1, 1, 1, 1, 0, 0, 0, 0},
        {65473, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0},
    },
    {   // g = 6 (symbol width 7)
        {512, 512, 512, 512, 512, 512, 512, 512, 0, 0, 0},
        {722, 718, 712, 700, 676, 632, 550, 418, 0, 0, 0},
        {981, 971, 952, 920, 858, 748, 566, 329, 0, 0, 0},
        {1300, 1276, 1244, 1178, 1058, 854, 559, 246, 0, 0, 0},
        {1696, 1654, 1593, 1478, 1272, 946, 526, 171, 0, 0, 0},
        {2198, 2126, 2022, 1828, 1498, 1009, 467, 106, 0, 0, 0},
        {2852, 2728, 2554, 2238, 1721, 1028, 376, 57, 0, 0, 0},
        {3736, 3522, 3227, 2712, 1920, 977, 266, 23, 0, 0, 0},
        {4979, 4601, 4090, 3236, 2040, 831, 151, 6, 0, 0, 0},
        {6807, 6101, 5182, 3752, 1991, 586, 59, 1, 0, 0, 0},
        {9634, 8218, 6494, 4082, 1652, 296, 11, 1, 0, 0, 0},
        {14275, 11165, 7784, 3836, 988, 74, 1, 1, 0, 0, 0},
        {22449, 14759, 8042, 2489, 272, 1, 1, 1, 0, 0, 0},
        {37625, 16023, 4866, 509, 1, 1, 1, 1, 0, 0, 0},
        {60485, 4663, 132, 1, 1, 1, 1, 1, 0, 0, 0},
        {65409, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
    },
    {   // g = 7 (symbol width 8)
        {256, 256, 256, 256, 256, 256, 256, 256, 256, 0, 0},
        {362, 360, 359, 356, 350, 338, 316, 275, 209, 0, 0},
        {492, 488, 486, 476, 460, 429, 374, 284, 164, 0, 0},
        {653, 647, 638, 622, 589, 529, 426, 280, 123, 0, 0},
        {853, 843, 828, 796, 739, 636, 473, 264, 85, 0, 0},
        {1108, 1090, 1063, 1011, 914, 748, 504, 234, 53, 0, 0},
        {1442, 1410, 1364, 1277, 1120, 860, 514, 189, 28, 0, 0},
        {1895, 1841, 1760, 1614, 1356, 961, 488, 132, 12, 0, 0},
        {2538, 2442, 2300, 2045, 1618, 1021, 414, 76, 3, 0, 0},
        {3497, 3311, 3050, 2591, 1875, 996, 292, 29, 1, 0, 0},
        {5008, 4626, 4109, 3247, 2041, 826, 149, 4, 1, 0, 0},
        {7575, 6701, 5582, 3892, 1918, 494, 34, 1, 1, 0, 0},
        {12397, 10051, 7380, 4020, 1245, 129, 1, 1, 1, 0, 0},
        {22767, 14857, 8012, 2432, 240, 1, 1, 1, 1, 0, 0},
        {47343, 13141, 2332, 35, 1, 1, 1, 1, 1, 0, 0},
        {65281, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0},
    },
};

struct ModeInfo {
    uint8_t nstreams;     // 0 = unsupported mode
    uint8_t block_size;
    uint8_t widths[16];   // symbol bit width of every stream
};
constexpr ModeInfo kModes[8] = {
    {0, 0, {0}},   // mode 0: unsupported
    {12, 8, {8, 8, 5, 6, 5, 5, 6, 5, 8, 8, 8, 8, 0, 0, 0, 0}},   // mode 1
    {0, 0, {0}},   // mode 2: unsupported
    {12, 16, {4, 4, 8, 6, 6, 6, 6, 5, 6, 5, 8, 8, 0, 0, 0, 0}},   // mode 3
    {12, 8, {8, 8, 8, 8, 6, 6, 6, 6, 6, 6, 6, 6, 0, 0, 0, 0}},   // mode 4
    {12, 16, {4, 4, 8, 8, 6, 6, 6, 6, 6, 6, 6, 6, 0, 0, 0, 0}},   // mode 5
    {16, 16, {4, 4, 8, 8, 8, 5, 5, 5, 6, 6, 6, 8, 8, 8, 8, 5}},   // mode 6
    {16, 16, {4, 4, 8, 8, 8, 8, 8, 7, 7, 5, 6, 8, 8, 8, 8, 5}},   // mode 7
};

// ---- limits from the specification --------------------------------------------------------------------------------
constexpr uint32_t kMaxLiteral = 0x40000000;   // tag 1: n
constexpr uint32_t kMaxZeroRun = 0x40000;      // tag 2: n
constexpr uint32_t kMaxClen = 0x4000000;       // tags 4, 6
constexpr uint32_t kMaxRawlen = 0x2000000;     // tags 4, 6
constexpr uint32_t kMaxPlen = 0x8000000;       // tag 6
constexpr uint32_t kMaxChunkLen = 0x10100;     // texture chunk body length L
constexpr int kDeflateLevel = 12;

// ---- implementation choices (the specification is silent) -----------------------------------------------------------
constexpr unsigned kMaxAutoThreads = 32;       // spec: default is the hardware thread count, at most 32
constexpr unsigned kMaxThreads = 256;          // sanity cap for an explicit request
// Memory in flight is capped at a multiple of the worker count; spec: about 1 GiB at most.
constexpr size_t kBudgetPerThread = size_t(32) << 20;
constexpr size_t kBudgetMin = size_t(128) << 20;
constexpr size_t kBudgetMax = size_t(1) << 30;
constexpr size_t kMaxJobsInFlight = 4096;      // also bounds the bookkeeping for runs of tiny records
constexpr size_t kLiteralPiece = size_t(1) << 20;   // a large literal is read, queued and written in pieces
constexpr size_t kInputBuffer = size_t(1) << 18;    // read-ahead buffer for the many small header reads
constexpr size_t kDeflateSlack = 64;           // spare output room so that "too big" shows up as a size mismatch
constexpr size_t kWorkerKeepBytes = size_t(8) << 20;   // a worker frees its scratch memory when it grew beyond this

constexpr uint8_t kMagic[7] = {0x54, 0x54, 0x50, 0x46, 0x50, 0x43, 0x1A};   // "TTPFPC", 0x1A

const uint8_t kZeroBlock[kMaxZeroRun] = {0};   // source of every zero-run record

// Thrown only by the read helper when the callback misbehaves (returns more than it was asked for).
struct Fail {
    const char* msg;
};

// ---- static probability models (section 7.2) -----------------------------------------------------------------------
struct Model {
    uint32_t freq[256];       // frequency of every symbol (0 = cannot be coded)
    uint32_t start[256];      // first slot of the symbol in the 65536-slot table
    uint64_t rcp[256];        // encoder: reciprocal of freq, see encode_chunk
    uint32_t bias[256];       // encoder: start (+ 65535 when freq == 1), see encode_chunk
    uint8_t slot2sym[65536];  // reverse map: slot -> symbol
};

// Builds model (g, m): the symbols are 0 .. 2^(g+1)-1; symbol 0 owns slots 1 .. p[0]-1, the 2^j symbols of class j
// own p[j+1] slots each, following one another. Returns false only if the constant row is inconsistent.
bool build_model(unsigned g, unsigned m, Model* mod) {
    const uint32_t* p = kModelParams[g][m];
    uint64_t sum = p[0];
    for (unsigned j = 0; j <= g; j++) sum += uint64_t(p[j + 1]) << j;
    if (sum != 65536 || p[0] < 2) return false;
    std::memset(mod, 0, sizeof *mod);
    uint32_t cum = p[0];
    mod->freq[0] = p[0] - 1;
    mod->start[0] = 1;
    unsigned sym = 1;
    for (unsigned j = 0; j <= g; j++) {
        for (unsigned k = 1; k <= (1u << j); k++) {
            mod->freq[sym] = p[j + 1];
            mod->start[sym] = cum;
            if (p[j + 1] != 0) cum += p[j + 1];
            sym++;
        }
    }
    // slots 0 .. p[0]-1 map to symbol 0 (the memset already did that), then every other symbol's slot range
    for (unsigned s = 1; s < sym; s++) {
        if (mod->freq[s] == 0) continue;
        if (uint64_t(mod->start[s]) + mod->freq[s] > 65536) return false;
        std::memset(mod->slot2sym + mod->start[s], int(s), mod->freq[s]);
    }
    if (mod->start[0] + uint64_t(mod->freq[0]) > 65536) return false;
    // Encoder helpers: x / f for a 32-bit x is the high half of x * ceil(2^64 / f) (exact for every 32-bit x and
    // f >= 2). For f == 1 the constant would be 2^64; 2^64 - 1 gives x - 1 (x >= 1), which bias compensates.
    for (unsigned s = 0; s < sym; s++) {
        const uint32_t f = mod->freq[s];
        if (f == 0) continue;
        if (f == 1) {
            mod->rcp[s] = ~uint64_t(0);
            mod->bias[s] = mod->start[s] + 65535;
        } else {
            mod->rcp[s] = ~uint64_t(0) / f + 1;
            mod->bias[s] = mod->start[s];
        }
    }
    return true;
}

// The 128 models are constants: each is built on first use and then shared read-only between all workers (and all
// calls). Lookup is a single acquire load once the model exists; building is serialised by a mutex.
struct ModelTable {
    std::atomic<const Model*> slot[128];
    std::unique_ptr<Model> owned[128];
    std::mutex build_mutex;
    ModelTable() {
        for (auto& s : slot) s.store(nullptr, std::memory_order_relaxed);
    }
};

ModelTable& model_table() {
    static ModelTable t;   // thread-safe initialisation
    return t;
}

// Returns nullptr only on allocation failure.
const Model* get_model(unsigned g, unsigned m) {
    ModelTable& t = model_table();
    const unsigned idx = g * 16 + m;
    if (const Model* p = t.slot[idx].load(std::memory_order_acquire)) return p;
    std::lock_guard<std::mutex> lk(t.build_mutex);
    if (const Model* p = t.slot[idx].load(std::memory_order_relaxed)) return p;
    std::unique_ptr<Model> mod(new (std::nothrow) Model);
    if (!mod || !build_model(g, m, mod.get())) return nullptr;
    const Model* p = mod.get();
    t.owned[idx] = std::move(mod);
    t.slot[idx].store(p, std::memory_order_release);
    return p;
}

// ---- varint (unsigned LEB128, at most 5 bytes, 32-bit value, shortest form NOT required) -------------------------------
// Reads from [p, end); on success advances p and returns true.
inline bool get_varint(const uint8_t*& p, const uint8_t* end, uint32_t* out) {
    uint32_t v = 0;
    for (int i = 0; i < 5; i++) {
        if (p == end) return false;
        const uint8_t b = *p++;
        if (i == 4 && b > 0x0F) return false;   // would not fit 32 bits (or asks for a 6th byte)
        v |= uint32_t(b & 0x7F) << (7 * i);
        if (!(b & 0x80)) {
            *out = v;
            return true;
        }
    }
    return false;   // not reached: the 5th byte either ends the number or is rejected above
}

inline uint32_t ld32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// ---- records travelling through the pipeline -----------------------------------------------------------------------------
enum JobKind : uint8_t { kLiteral, kZeros, kRecompress, kTexture };

// All fields are owned by one thread at a time; the hand-over points are the queue operations under Shared::m.
struct Job {
    Job* next_order = nullptr;       // writer order (singly linked, oldest first)
    Job* next_todo = nullptr;        // decode queue
    uint64_t seq = 0;
    JobKind kind = kLiteral;
    uint8_t mode = 0;                // tag 6
    uint32_t clen = 0, rawlen = 0, plen = 0, crc = 0;
    size_t in_charge = 0;            // budget charged until the worker is done with the record
    size_t out_charge = 0;           // budget charged until the record is written
    std::unique_ptr<uint8_t[]> in;   // payload (tags 4 and 6)
    std::unique_ptr<uint8_t[]> out;  // output (literal: the bytes themselves; zero run: none)
    size_t out_len = 0;
    bool done = false;               // under Shared::m
    const char* err = nullptr;       // set when done and failed; always a string literal
};

struct Shared {
    Shared(const std::function<size_t(void*, size_t)>& r, const std::function<bool(const void*, size_t)>& w)
        : read(r), write(w) {}
    ~Shared() {
        while (order_head) {
            Job* n = order_head->next_order;
            delete order_head;
            order_head = n;
        }
    }
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;

    const std::function<size_t(void*, size_t)>& read;
    const std::function<bool(const void*, size_t)>& write;
    size_t budget = kBudgetMin;

    std::mutex m;                        // guards everything below
    std::condition_variable cv_work;     // workers: a job was queued, or the reader has finished, or abort
    std::condition_variable cv_writer;   // writer: a job is done, or the reader has finished, or abort
    std::condition_variable cv_reader;   // reader: budget was released, or a failure / abort happened
    Job* order_head = nullptr;
    Job* order_tail = nullptr;
    Job* todo_head = nullptr;
    Job* todo_tail = nullptr;
    size_t inflight_bytes = 0;           // charged: payload from admission until restored, output until written
    size_t inflight_jobs = 0;
    uint64_t stop_after = std::numeric_limits<uint64_t>::max();   // lowest sequence number known to have failed
    bool reader_end = false;             // the reader has queued everything it will ever queue
    bool reader_ok = false;              //   ... and it ended cleanly (terminator seen, nothing after it)
    const char* reader_err = nullptr;
    bool abort = false;                  // everybody leaves
    bool final_ok = false;               // result, written by the writer just before it sets abort
    const char* final_err = nullptr;
};

// ---- texture restoration, step 3: rANS encoding of one chunk (section 7.3) ---------------------------------------------------
constexpr uint32_t kL24 = 1u << 24;
constexpr size_t kChunkTmp = size_t(kMaxChunkLen) + 8 + 16;   // emission buffer: cap = L + E bytes at most

// Encodes the N symbols `sym` with model `mod` (initial state 2^24, symbols taken in reverse order). The chunk is
// `cap = L + E` bytes in "emission order" (renormalisation bytes, then the flushed final state low byte first, then
// zero padding); the first E of them are dropped (they must be zero: the decoder re-creates them as virtual zero
// bytes), the rest is stored reversed after a 2 or 3 byte header. Writes exactly L + 2 (+1) bytes to dst.
const char* encode_chunk(const Model& mod, const uint8_t* sym, uint32_t N, uint8_t flags, uint32_t L, uint32_t E,
                         uint8_t* tmp, uint8_t* dst) {
    const uint32_t cap = L + E;
    uint32_t n = 0;
    uint32_t x = kL24;
    for (uint32_t t = N; t-- > 0;) {
        const uint8_t s = sym[t];
        const uint32_t f = mod.freq[s];
        if (f == 0) return "symbol cannot be coded";
        const uint32_t xmax = f << 16;   // f <= 65535 (a row sums to 65536 and symbol 0 has one slot less)
        while (x >= xmax) {
            if (n == cap) return "chunk body too short for the coded data";
            tmp[n++] = uint8_t(x);
            x >>= 8;
        }
        // x = (x / f) * 65536 + (x % f) + start, i.e. x + start + q * (65536 - f) with q = x / f. The quotient comes from
        // a multiplication by the precomputed reciprocal instead of a (slow, latency-bound) division; arithmetic is
        // mod 2^32 and the true result is below 2^32, so wrap-around cancels.
#ifdef __SIZEOF_INT128__
        const uint32_t q = uint32_t((static_cast<unsigned __int128>(x) * mod.rcp[s]) >> 64);
        x = x + mod.bias[s] + q * (65536 - f);
#else
        x = (x / f) * 65536 + (x % f) + mod.start[s];
#endif
        if (x <= kL24) return "coder state fell to 2^24 or below";
    }
    // Flush the final state, low byte first, while room is left; `left` is what did not fit.
    uint32_t left = x;
    if (x != 0 && n != cap) {
        const uint32_t n0 = n;
        uint32_t k = 0, st = x;
        for (;;) {
            tmp[n++] = uint8_t(st);
            left = st >> 8;
            if (cap - n0 <= k + 1) break;   // buffer full
            st >>= 8;
            k++;
            left = 0;
            if (st == 0) break;
        }
    }
    while (n < cap) tmp[n++] = 0;
    if (left != 0) return "final coder state does not fit the chunk";
    for (uint32_t j = 0; j < E; j++)
        if (tmp[j] != 0) return "dropped bytes are not zero";

    uint8_t* d = dst;
    *d++ = flags;
    if (flags & 0x20) {
        const uint32_t v = L - 0x101;
        *d++ = uint8_t(v);
        *d++ = uint8_t(v >> 8);
    } else {
        *d++ = uint8_t(L - 1);
    }
    for (uint32_t j = cap; j-- > E;) *d++ = tmp[j];   // reverse(out[E..])
    return nullptr;
}

// ---- texture restoration, step 4: lock-step decoder replay (section 7.4) -----------------------------------------------------
enum Kind : uint8_t { kFlags = 0, kLen1 = 1, kLen2 = 2, kDecode = 3 };

constexpr unsigned kFetchBudget = 8;

// Per-stream state of the replayed decoder.
struct Stream {
    const uint8_t* bs = nullptr;   // the stream's byte string
    size_t len = 0;
    size_t pos = 0;                // read position in the byte string
    const Model* model = nullptr;
    uint32_t x = 0, x2 = 0;        // decoder states
    uint32_t rem = 0;              // body bytes of the current chunk not yet consumed
    uint32_t cnt = 0;              // symbols looked up so far, over the whole stream
    uint32_t sym = 0;              // looked-up symbol waiting to be applied
    int width = 0;
    Kind kind = kFlags;
    uint8_t flags = 0;
    uint8_t zc = 0;                // virtual zero bytes shifted in at the end of a chunk
    uint8_t byte = 0;              // one-byte holding register
    bool hasbyte = false;
    bool pend = false;             // a symbol was looked up and waits to be applied
    bool fin = false;
    uint32_t applied_epoch = 0;    // == the current epoch number when already stepped in this epoch
    bool skip = false;
};

class Replay {
public:
    Replay(Stream* st, unsigned ns, const uint8_t* widths, uint32_t nsym, uint64_t limit, uint8_t* out, size_t out_cap)
        : st_(st), ns_(ns), widths_(widths), nsym_(nsym), limit_(limit), out_(out), out_cap_(out_cap) {}

    // Runs the replay to the end. Returns nullptr on success (out_len() bytes were produced) or an error message.
    const char* run() {
        uint64_t rounds = 0;
        for (;;) {
            budget_ = kFetchBudget;
            // `blocking`: some stream is not yet stepped in this epoch although it still has work (is unfinished or has a
            // symbol pending). `fin_pend`: a finished stream with a pending symbol (cannot normally happen).
            bool blocking = false, fin_pend = false;
            for (unsigned i = 0; i < ns_; i++) {
                Stream& s = st_[i];
                if (!stream_round(s, i)) return err_;
                if (s.applied_epoch != epoch_ && (!s.fin || s.pend)) blocking = true;
                if (s.fin && s.pend) fin_pend = true;
            }
            // Epoch barrier: when every stream that still has work has been stepped in this epoch, start a new one
            // (this clears every `applied` flag at once).
            if (!blocking) epoch_++;
            if (fin_pend) {
                for (unsigned i = 0; i < ns_; i++) {
                    Stream& s = st_[i];
                    if (s.fin && s.pend && s.applied_epoch != epoch_) {
                        s.pend = false;
                        s.applied_epoch = epoch_;
                    }
                }
            }
            if (++rounds >= limit_) return "replay did not finish within the round limit";
            if (nfin_ == ns_) {   // end condition: all finished and no stream has applied or pend set
                bool busy = false;
                for (unsigned i = 0; i < ns_; i++)
                    if (st_[i].applied_epoch == epoch_ || st_[i].pend) busy = true;
                if (!busy) return nullptr;
            }
        }
    }
    size_t out_len() const { return out_len_; }

private:
    bool fail(const char* msg) {
        err_ = msg;
        return false;
    }
    int fail_int(const char* msg) {
        err_ = msg;
        return -1;
    }

    // Phase A (fetch / rANS decode step) and phase B (apply) of one round for one stream. The two phases of different
    // streams only interact through the fetch budget and the output order, both of which are decided in phase A in
    // stream order, so running B right after A for each stream is equivalent to running all A's and then all B's.
    bool stream_round(Stream& s, unsigned idx) {
        if (s.fin) {
            s.skip = true;
            return true;
        }
        bool fetch = false, pair = false;
        if (!s.pend) {
            s.skip = false;
            if (s.kind == kDecode) {
                s.x2 = s.x;
                fetch = !s.hasbyte && s.rem != 0;
            } else {
                fetch = !s.hasbyte;
            }
        } else {   // a symbol is waiting
            s.skip = s.applied_epoch == epoch_;
            if (s.skip) return true;   // already stepped this epoch: stall
            if (s.kind == kDecode) {
                const uint32_t f = s.model->freq[s.sym], st = s.model->start[s.sym];
                if (f == 0 || (s.x & 0xFFFF) < st) return fail("corrupt texture data (symbol out of range)");
                s.x2 = (s.x >> 16) * f + (s.x & 0xFFFF) - st;   // rANS decode step, mod 2^32
                if (s.hasbyte) pair = true;
                else if (s.rem != 0) fetch = true;
                else pair = true;
            } else {   // cannot normally happen: no symbol is pending in the header phases
                if (s.hasbyte) pair = true;
                else fetch = true;
            }
        }
        if (fetch) {
            if (budget_ == 0) {   // out of bytes for this round: starve
                s.skip = true;
                return true;
            }
            if (s.pos >= s.len) return fail("replay fetches beyond the end of a stream");
            if (out_len_ >= out_cap_) return fail("replay produces more bytes than the record holds");
            const uint8_t b = s.bs[s.pos++];
            out_[out_len_++] = b;
            budget_--;
            s.byte = b;
            s.hasbyte = true;
            if (s.pend) pair = true;
        }
        if (pair) {
            s.pend = false;
            s.applied_epoch = epoch_;
        }

        // Phase B.
        if (s.skip) return true;
        if (s.kind == kDecode) {
            const int r = decode_step(s);
            if (r < 0) return false;
            nfin_ += unsigned(r);
        } else if (s.hasbyte) {   // a header byte arrived
            s.hasbyte = false;
            if (s.kind == kFlags) {
                s.zc = 0;
                s.kind = kLen1;
                s.flags = s.byte;
                s.width = int(widths_[idx]) - int(s.byte >> 6);
            } else if (s.kind == kLen1) {
                if (s.width < 1 || s.width > 8) return fail("bad symbol width in a chunk header");
                s.model = get_model(unsigned(s.width - 1), s.flags & 15u);
                if (!s.model) return fail("out of memory");
                if (s.flags & 0x20) {
                    s.rem = s.byte;
                    s.kind = kLen2;
                } else {
                    s.rem = uint32_t(s.byte) + 1;
                    s.kind = kDecode;
                }
            } else {   // kLen2
                s.rem = uint32_t(s.byte) * 256 + 0x101 + s.rem;
                s.kind = kDecode;
            }
        }
        return true;
    }

    // LOOKUP: take the symbol of the state's low 16 bits. Returns 0 (continue) or -1 (error).
    int lookup(Stream& s, uint32_t x) {
        if (s.cnt < nsym_) {
            s.sym = s.model->slot2sym[x & 0xFFFF];
            s.cnt++;
            s.pend = true;
            s.x = x;
            return 0;
        }
        s.pend = false;
        s.x = x;
        // All symbols are used up but the decoder wants another one: the state is not 2^24 at the end of the last
        // chunk (and, with body bytes left, the chunk holds more data than the stream has symbols).
        return fail_int("corrupt texture data (extra symbol)");
    }

    // END_CHUNK: returns 1 when the stream is finished, else 0.
    int end_chunk(Stream& s) {
        if (s.cnt >= nsym_) {
            s.fin = true;
            return 1;
        }
        s.kind = kFlags;
        s.x = 0;   // the next chunk starts from a fresh state, read as 4 body bytes
        return 0;
    }

    // Shift up to 3 virtual zero bytes into the state x0 (< 2^24, non zero); zc counts them (at most 8 per chunk).
    int zero_fill_shift(Stream& s, uint32_t x0) {
        const unsigned zc = s.zc;
        const uint32_t x1 = x0 << 8;
        s.zc = uint8_t(zc + 1);
        if (x1 == 0 || x1 >= kL24) {
            if (x1 == kL24) {
                s.pend = false;
                s.x = kL24;
                return end_chunk(s);
            }
            return lookup(s, x1);
        }
        if (zc + 1 == 8) {
            s.pend = false;
            s.x = x1;
            return 0;
        }
        const uint32_t x2 = x0 << 16;
        s.zc = uint8_t(zc + 2);
        if (x2 == 0 || x2 >= kL24) {
            if (x2 == kL24) {
                s.pend = false;
                s.x = kL24;
                return end_chunk(s);
            }
            return lookup(s, x2);
        }
        if (zc + 2 == 8) {
            s.pend = false;
            s.x = x2;
            return 0;
        }
        const uint32_t x3 = x0 << 24;
        s.zc = uint8_t(zc + 3);
        if (x3 != kL24) return lookup(s, x3);
        s.pend = false;
        s.x = kL24;
        return end_chunk(s);
    }

    // decode_step for a stream of kind kDecode. Returns 1 when the stream finishes, 0 to continue, -1 on error.
    int decode_step(Stream& s) {
        uint32_t x = s.x2;
        if (x > 0xFFFFFF) {   // state >= 2^24
            if (x != kL24) return lookup(s, x);
            s.pend = false;
            s.x = kL24;
            if (s.rem != 0) return fail_int("corrupt texture data (chunk ends early)");
            return end_chunk(s);
        }
        if (s.rem == 0) {   // body exhausted, state < 2^24: ZERO_FILL
            if (x == 0 || s.zc > 7) return fail_int("corrupt texture data (state underflow)");
            return zero_fill_shift(s, x);
        }
        if (!s.hasbyte) {   // need a byte, none held
            s.pend = false;
            s.x = x;
            return 0;
        }
        x = (x << 8) | s.byte;   // consume the held byte (x < 2^24 here, no overflow)
        s.hasbyte = false;
        s.rem--;
        if (s.rem != 0) {
            if (x > kL24) return lookup(s, x);
            s.pend = false;
            s.x = x;
            if (x == kL24) return fail_int("corrupt texture data (state reached 2^24 early)");
            return 0;
        }
        // that was the last body byte
        if (x == 0 || x >= kL24) {
            if (x > kL24) return lookup(s, x);
            s.pend = false;
            s.x = x;
            if (x != kL24) return 0;
            return end_chunk(s);
        }
        if (s.zc <= 7) return zero_fill_shift(s, x);
        s.pend = false;
        s.x = x;
        return 0;
    }

    Stream* st_;
    unsigned ns_;
    const uint8_t* widths_;
    uint32_t nsym_;
    uint64_t limit_;
    uint8_t* out_;
    size_t out_cap_;
    size_t out_len_ = 0;
    unsigned budget_ = 0;
    unsigned nfin_ = 0;
    uint32_t epoch_ = 1;   // streams start with applied_epoch 0, i.e. not applied
    const char* err_ = nullptr;
};

// ---- workers ----------------------------------------------------------------------------------------------------------------
struct Worker {
    libdeflate_compressor* comp = nullptr;   // one per worker, allocated on first use
    std::unique_ptr<uint8_t[]> tmp;          // chunk emission buffer
    std::unique_ptr<uint8_t[]> bs;           // the byte strings of all streams of a texture record, back to back
    size_t bs_cap = 0;
    Worker() = default;
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    ~Worker() {
        if (comp) libdeflate_free_compressor(comp);
    }
    bool reserve_bs(size_t n) {
        if (bs_cap >= n) return true;
        bs.reset();
        bs_cap = 0;
        bs.reset(new (std::nothrow) uint8_t[n]);
        if (!bs) return false;
        bs_cap = n;
        return true;
    }
    void trim() {
        if (bs_cap > kWorkerKeepBytes) {
            bs.reset();
            bs_cap = 0;
        }
    }
};

// Tag 4: zlib container (2-byte header, deflate data, big-endian Adler-32) at level 12, exactly clen bytes.
const char* restore_deflate(Job& job, Worker& w) {
    if (!w.comp) {
        w.comp = libdeflate_alloc_compressor(kDeflateLevel);
        if (!w.comp) return "out of memory";
    }
    const size_t cap = size_t(job.clen) + kDeflateSlack;
    job.out.reset(new (std::nothrow) uint8_t[cap]);
    if (!job.out) return "out of memory";
    const size_t n = libdeflate_zlib_compress(w.comp, job.in.get(), job.rawlen, job.out.get(), cap);
    if (n != job.clen) return "re-compressed region has a different size than recorded";
    if (uint32_t(crc32(0, job.out.get(), uInt(job.clen))) != job.crc) return "re-compressed region CRC mismatch";
    job.out_len = job.clen;
    return nullptr;
}

// Parses the descriptors of stream `s` at p (advancing p past them and past the stream's raw symbols) and encodes
// every chunk, appending the chunk bytes at dst. `total` accumulates the size rule of section 7.1. The descriptor
// bytes are walked twice (validate, then encode) so that no per-chunk table is needed whatever the chunk count.
const char* encode_stream(unsigned width, uint32_t nsym, uint32_t clen, uint64_t* total, const uint8_t*& p,
                          const uint8_t* end, uint8_t* tmp, uint8_t* dst, size_t dst_cap, size_t* produced) {
    uint32_t nchunks;
    if (!get_varint(p, end, &nchunks)) return "truncated texture payload";
    if (nchunks < 1) return "texture stream without chunks";
    if (nchunks > size_t(end - p) / 4) return "too many chunks for the payload size";
    if (*total > clen || nchunks > (clen - *total) / 3) return "too many chunks for the record size";

    // Pass 1: validate the descriptors, find the raw symbols.
    const uint8_t* const desc = p;
    uint64_t count = 0;
    for (uint32_t c = 0; c < nchunks; c++) {
        if (p == end) return "truncated texture payload";
        const uint8_t flags = *p++;
        uint32_t L, N;
        if (!get_varint(p, end, &L) || !get_varint(p, end, &N)) return "truncated texture payload";
        if (p == end) return "truncated texture payload";
        const uint8_t E = *p++;
        if (!(flags & 0x10)) return "chunk with an explicit initial state is not supported";
        if (L < 1 || L > kMaxChunkLen) return "chunk length out of range";
        if (((flags & 0x20) != 0) != (L > 0x100)) return "long-header flag does not match the chunk length";
        if (E > 8) return "too many dropped bytes";
        if (N > nsym - count) return "chunk symbol count exceeds the stream";   // count <= nsym
        const int bits = int(width) - int(flags >> 6);
        if (bits < 1 || bits > 8) return "bad symbol width in a chunk descriptor";
        count += N;
        *total += uint64_t(L) + 2 + ((flags & 0x20) ? 1 : 0);
        if (*total > clen) return "chunks exceed the record size";
    }
    if (count != nsym) return "chunk symbol counts do not add up to the stream length";
    if (size_t(end - p) < nsym) return "truncated texture payload";
    const uint8_t* sym = p;
    p += nsym;

    // Pass 2: encode.
    const uint8_t* q = desc;
    size_t pos = 0;
    for (uint32_t c = 0; c < nchunks; c++) {
        const uint8_t flags = *q++;
        uint32_t L = 0, N = 0;
        get_varint(q, end, &L);   // validated in pass 1
        get_varint(q, end, &N);
        const uint32_t E = *q++;
        const unsigned bits = unsigned(int(width) - int(flags >> 6));
        const size_t chunk_bytes = size_t(L) + 2 + ((flags & 0x20) ? 1 : 0);
        if (dst_cap - pos < chunk_bytes) return "internal error: byte string overflow";   // excluded by `total`
        const Model* mod = get_model(bits - 1, flags & 15u);
        if (!mod) return "out of memory";
        uint8_t any = 0;
        for (uint32_t i = 0; i < N; i++) any |= sym[i];
        if (bits < 8 && (any >> bits) != 0) return "symbol does not fit the chunk's symbol width";
        if (const char* e = encode_chunk(*mod, sym, N, flags, L, E, tmp, dst + pos)) return e;
        pos += chunk_bytes;
        sym += N;
    }
    *produced = pos;
    return nullptr;
}

// Tag 6: restore a texture region (section 7).
const char* restore_texture(Job& job, Worker& w) {
    const ModeInfo& mode = kModes[job.mode];
    const unsigned ns = mode.nstreams;
    const uint32_t clen = job.clen;
    const uint32_t nsym = job.rawlen / 8;
    const uint8_t* p = job.in.get();
    const uint8_t* const end = p + job.plen;

    uint32_t v0;
    if (!get_varint(p, end, &v0)) return "truncated texture payload";
    if (v0 >= clen) return "V0 is not smaller than the record size";
    const size_t bs_total = size_t(clen) - v0;   // all byte strings together
    if (!w.reserve_bs(bs_total)) return "out of memory";
    if (!w.tmp) {
        w.tmp.reset(new (std::nothrow) uint8_t[kChunkTmp]);
        if (!w.tmp) return "out of memory";
    }

    Stream streams[16];
    uint64_t total = v0;
    size_t bs_pos = 0;
    for (unsigned s = 0; s < ns; s++) {
        size_t produced = 0;
        if (const char* e = encode_stream(mode.widths[s], nsym, clen, &total, p, end, w.tmp.get(), w.bs.get() + bs_pos,
                                          bs_total - bs_pos, &produced))
            return e;
        streams[s].bs = w.bs.get() + bs_pos;
        streams[s].len = produced;
        bs_pos += produced;
    }
    if (p != end) return "texture payload has trailing bytes";
    if (total != clen) return "chunk sizes do not add up to the record size";

    job.out.reset(new (std::nothrow) uint8_t[clen]);
    if (!job.out) return "out of memory";
    const uint64_t limit = (uint64_t(ns + 1) * nsym + 1 + clen) * 16;
    Replay replay(streams, ns, mode.widths, nsym, limit, job.out.get(), bs_total);
    if (const char* e = replay.run()) return e;
    if (replay.out_len() != bs_total) return "replay did not consume every stream byte";
    std::memset(job.out.get() + bs_total, 0, v0);
    if (uint32_t(crc32(0, job.out.get(), uInt(clen))) != job.crc) return "restored texture region CRC mismatch";
    job.out_len = clen;
    return nullptr;
}

const char* process_job(Job& job, Worker& w) {
    try {
        const char* e = job.kind == kRecompress ? restore_deflate(job, w) : restore_texture(job, w);
        w.trim();
        return e;
    } catch (const std::bad_alloc&) {
        return "out of memory";
    } catch (...) {
        return "internal error while restoring a record";
    }
}

void worker_main(Shared& S) {
    Worker w;
    for (;;) {
        Job* job;
        bool skip;
        {
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_work.wait(lk, [&] { return S.abort || S.todo_head || S.reader_end; });
            if (S.abort || !S.todo_head) return;   // abort, or the reader is done and the queue is empty
            job = S.todo_head;
            S.todo_head = job->next_todo;
            if (!S.todo_head) S.todo_tail = nullptr;
            skip = job->seq > S.stop_after;   // an earlier record failed: the writer will never get here
        }
        const char* err = skip ? "skipped" : process_job(*job, w);
        job->in.reset();   // not needed any more; only this worker touches the job right now
        {
            std::lock_guard<std::mutex> lk(S.m);
            S.inflight_bytes -= job->in_charge;
            job->in_charge = 0;
            job->err = err;
            job->done = true;
            if (err && !skip) S.stop_after = std::min(S.stop_after, job->seq);
        }
        S.cv_writer.notify_one();
        S.cv_reader.notify_one();
    }
}

// ---- writer thread -----------------------------------------------------------------------------------------------------------
void writer_main(Shared& S) {
    bool ok = false;
    const char* err = nullptr;
    for (;;) {
        std::unique_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_writer.wait(lk, [&] {
                return S.abort || (S.order_head && S.order_head->done) || (!S.order_head && S.reader_end);
            });
            if (S.abort) {
                err = "aborted";
                break;
            }
            if (!S.order_head) {   // everything written; the reader's verdict is the result
                ok = S.reader_ok;
                err = S.reader_err;
                break;
            }
            job.reset(S.order_head);
            S.order_head = job->next_order;
            if (!S.order_head) S.order_tail = nullptr;
        }
        if (job->err) {   // records before this one are written; this one failed
            err = job->err;
            break;
        }
        bool wrote = false;
        try {
            wrote = S.write(job->kind == kZeros ? static_cast<const void*>(kZeroBlock) : static_cast<const void*>(job->out.get()),
                            job->out_len);
        } catch (...) {
        }
        if (!wrote) {
            err = "write callback failed";
            std::lock_guard<std::mutex> lk(S.m);
            S.stop_after = std::min(S.stop_after, job->seq);
            break;
        }
        {
            std::lock_guard<std::mutex> lk(S.m);
            S.inflight_bytes -= job->out_charge;
            S.inflight_jobs--;
        }
        S.cv_reader.notify_one();
    }
    {
        std::lock_guard<std::mutex> lk(S.m);
        S.final_ok = ok;
        S.final_err = err;
        S.abort = true;
    }
    S.cv_work.notify_all();
    S.cv_reader.notify_all();
}

// ---- reader (calling thread) ---------------------------------------------------------------------------------------------------
// Buffered access to the input: the many small header reads are served from a read-ahead buffer, big payloads are read
// straight into their destination.
class Input {
public:
    explicit Input(const std::function<size_t(void*, size_t)>& r) : read_(r) {}

    // Reads exactly n bytes unless the input ends first; returns the count.
    size_t get(void* dst, size_t n) {
        uint8_t* d = static_cast<uint8_t*>(dst);
        size_t done = 0;
        while (done < n) {
            if (pos_ < len_) {
                const size_t c = std::min(n - done, len_ - pos_);
                std::memcpy(d + done, buf_.get() + pos_, c);
                pos_ += c;
                done += c;
                continue;
            }
            if (eof_) break;
            const size_t want = n - done;
            if (want >= kInputBuffer) {
                const size_t g = read_(d + done, want);
                if (g > want) throw Fail{"read callback returned more than requested"};
                if (g == 0) {
                    eof_ = true;
                    break;
                }
                done += g;
            } else {
                if (!buf_) {
                    buf_.reset(new (std::nothrow) uint8_t[kInputBuffer]);
                    if (!buf_) throw std::bad_alloc();
                }
                const size_t g = read_(buf_.get(), kInputBuffer);
                if (g > kInputBuffer) throw Fail{"read callback returned more than requested"};
                if (g == 0) {
                    eof_ = true;
                    break;
                }
                pos_ = 0;
                len_ = g;
            }
        }
        return done;
    }

private:
    const std::function<size_t(void*, size_t)>& read_;
    std::unique_ptr<uint8_t[]> buf_;
    size_t pos_ = 0, len_ = 0;
    bool eof_ = false;
};

inline bool stopped(Shared& S) {
    return S.abort || S.stop_after != std::numeric_limits<uint64_t>::max();
}

// Waits until a record of the given charge fits into the budget (a record is always admitted when nothing else is in
// flight, so a single large record cannot deadlock), then charges it. Returns false when the decode is being stopped.
bool admit(Shared& S, size_t in_charge, size_t out_charge) {
    const size_t need = in_charge + out_charge;   // both are bounded by the record limits: no overflow
    std::unique_lock<std::mutex> lk(S.m);
    S.cv_reader.wait(lk, [&] {
        return stopped(S) || S.inflight_jobs == 0 ||
               (S.inflight_jobs < kMaxJobsInFlight && S.inflight_bytes + need <= S.budget);
    });
    if (stopped(S)) return false;
    S.inflight_bytes += need;
    S.inflight_jobs++;
    return true;
}

// Hands a finished-reading record to the pipeline; nothing below can throw. Literal and zero-run records need no
// worker: they are complete when queued.
void enqueue(Shared& S, Job* j, bool needs_worker) {
    {
        std::lock_guard<std::mutex> lk(S.m);
        if (S.order_tail) S.order_tail->next_order = j; else S.order_head = j;
        S.order_tail = j;
        if (needs_worker) {
            if (S.todo_tail) S.todo_tail->next_todo = j; else S.todo_head = j;
            S.todo_tail = j;
        } else {
            j->done = true;
        }
    }
    if (needs_worker) S.cv_work.notify_one();
    else S.cv_writer.notify_one();
}

// Returns nullptr when the whole stream was read and queued, otherwise a message.
const char* read_stream(Shared& S, Input& in) {
    uint8_t hdr[9];
    if (in.get(hdr, sizeof hdr) != sizeof hdr) return "truncated stream header";
    if (std::memcmp(hdr, kMagic, sizeof kMagic) != 0) return "bad magic";
    if (hdr[7] != 2 || hdr[8] != 2) return "unsupported stream version";

    uint64_t seq = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(S.m);
            if (stopped(S)) return "stopped";
        }
        uint8_t tag;
        if (in.get(&tag, 1) != 1) return "stream ends without terminator";
        if (tag == 0) {   // terminator: nothing may follow
            uint8_t extra;
            if (in.get(&extra, 1) != 0) return "data after terminator";
            return nullptr;
        }
        uint8_t h[17];   // record header after the tag (at most 17 bytes: tag 6)
        if (tag == 1) {
            if (in.get(h, 4) != 4) return "truncated record header";
            uint32_t n = ld32(h);
            if (n > kMaxLiteral) return "literal record too long";
            while (n != 0) {   // pieces of at most kLiteralPiece bytes: bounded memory, whatever n is
                const size_t piece = std::min<size_t>(n, kLiteralPiece);
                if (!admit(S, 0, piece)) return "stopped";
                std::unique_ptr<Job> job(new (std::nothrow) Job);
                if (!job) return "out of memory";
                job->seq = seq++;
                job->kind = kLiteral;
                job->out_charge = piece;
                job->out.reset(new (std::nothrow) uint8_t[piece]);
                if (!job->out) return "out of memory";
                if (in.get(job->out.get(), piece) != piece) return "truncated literal record";
                job->out_len = piece;
                n -= uint32_t(piece);
                enqueue(S, job.release(), false);
            }
        } else if (tag == 2) {
            if (in.get(h, 4) != 4) return "truncated record header";
            const uint32_t n = ld32(h);
            if (n > kMaxZeroRun) return "zero run too long";
            if (n == 0) continue;
            if (!admit(S, 0, 0)) return "stopped";
            std::unique_ptr<Job> job(new (std::nothrow) Job);
            if (!job) return "out of memory";
            job->seq = seq++;
            job->kind = kZeros;
            job->out_len = n;
            enqueue(S, job.release(), false);
        } else if (tag == 4) {
            if (in.get(h, 12) != 12) return "truncated record header";
            const uint32_t clen = ld32(h), rawlen = ld32(h + 4), crc = ld32(h + 8);
            if (clen < 1 || clen > kMaxClen) return "region size out of range";
            if (rawlen < 1 || rawlen > kMaxRawlen) return "region payload size out of range";
            const size_t out_charge = size_t(clen) + kDeflateSlack;
            if (!admit(S, rawlen, out_charge)) return "stopped";
            std::unique_ptr<Job> job(new (std::nothrow) Job);
            if (!job) return "out of memory";
            job->seq = seq++;
            job->kind = kRecompress;
            job->clen = clen;
            job->rawlen = rawlen;
            job->crc = crc;
            job->in_charge = rawlen;
            job->out_charge = out_charge;
            job->in.reset(new (std::nothrow) uint8_t[rawlen]);
            if (!job->in) return "out of memory";
            if (in.get(job->in.get(), rawlen) != rawlen) return "truncated record payload";
            enqueue(S, job.release(), true);
        } else if (tag == 6) {
            if (in.get(h, 17) != 17) return "truncated record header";
            const uint32_t clen = ld32(h), rawlen = ld32(h + 4);
            const uint8_t mode = h[8];
            const uint32_t plen = ld32(h + 9), crc = ld32(h + 13);
            if (clen < 1 || clen > kMaxClen) return "texture size out of range";
            if (rawlen < 1 || rawlen > kMaxRawlen) return "texture raw size out of range";
            if (plen < 1 || plen > kMaxPlen) return "texture payload size out of range";
            if (mode >= 8 || kModes[mode].nstreams == 0) return "unsupported texture mode";
            if (rawlen % kModes[mode].block_size != 0) return "texture raw size is not a multiple of the block size";
            // The worker also holds the stream byte strings (about clen bytes) while it restores the record.
            const size_t in_charge = size_t(plen) + clen;
            if (!admit(S, in_charge, clen)) return "stopped";
            std::unique_ptr<Job> job(new (std::nothrow) Job);
            if (!job) return "out of memory";
            job->seq = seq++;
            job->kind = kTexture;
            job->mode = mode;
            job->clen = clen;
            job->rawlen = rawlen;
            job->plen = plen;
            job->crc = crc;
            job->in_charge = in_charge;
            job->out_charge = clen;
            job->in.reset(new (std::nothrow) uint8_t[plen]);
            if (!job->in) return "out of memory";
            if (in.get(job->in.get(), plen) != plen) return "truncated record payload";
            enqueue(S, job.release(), true);
        } else {
            return "unknown record tag";
        }
    }
}

void reader_main(Shared& S) {
    const char* err;
    try {
        Input in(S.read);
        err = read_stream(S, in);
    } catch (const Fail& f) {
        err = f.msg;
    } catch (const std::bad_alloc&) {
        err = "out of memory";
    } catch (...) {
        err = "internal error while reading";
    }
    {
        std::lock_guard<std::mutex> lk(S.m);
        S.reader_end = true;
        S.reader_ok = err == nullptr;
        S.reader_err = err;
    }
    S.cv_writer.notify_all();
    S.cv_work.notify_all();
}

// Owns the threads of one decode. The destructor makes sure that no std::thread is ever destroyed while joinable
// (that would terminate the process), whatever path ttpf_decode leaves by.
struct Threads {
    explicit Threads(Shared& s) : S(s) {}
    ~Threads() { stop_all(); }
    Threads(const Threads&) = delete;
    Threads& operator=(const Threads&) = delete;

    void join_writer() {
        if (writer.joinable()) writer.join();
    }
    // Tells everybody to leave (abort) and joins everything. Safe to call more than once.
    void stop_all() noexcept {
        try {
            {
                std::lock_guard<std::mutex> lk(S.m);
                S.abort = true;
            }
            S.cv_writer.notify_all();
            S.cv_work.notify_all();
            S.cv_reader.notify_all();
        } catch (...) {
        }
        join_writer();
        for (std::thread& t : workers)
            if (t.joinable()) t.join();
    }

    Shared& S;
    std::thread writer;
    std::vector<std::thread> workers;
};

}  // namespace

bool ttpf_decode(const std::function<size_t(void*, size_t)>& read,
                 const std::function<bool(const void*, size_t)>& write,
                 std::string* err, unsigned threads) {
    auto set_err = [&](const char* msg) {
        if (!err) return;
        try {
            *err = msg ? msg : "unknown error";
        } catch (...) {
        }
    };

    unsigned n = threads;
    if (n == 0) {
        n = std::thread::hardware_concurrency();
        if (n == 0) n = 1;
        n = std::min(n, kMaxAutoThreads);
    }
    n = std::min(n, kMaxThreads);

    try {
        Shared S(read, write);
        S.budget = std::min(kBudgetMax, std::max(kBudgetMin, size_t(n) * kBudgetPerThread));
        Threads pool(S);   // declared after S: destroyed (and joined) before S

        try {
            pool.workers.reserve(n);
            pool.writer = std::thread(writer_main, std::ref(S));
            for (unsigned i = 0; i < n; i++) pool.workers.emplace_back(worker_main, std::ref(S));
        } catch (...) {
            pool.stop_all();
            set_err("cannot start threads");
            return false;
        }

        reader_main(S);   // returns once everything is queued, or the reader stopped
        // The writer ends when the stream is complete or a record failed; it then sets abort, which ends the workers.
        pool.join_writer();
        pool.stop_all();

        if (!S.final_ok) {
            set_err(S.final_err);
            return false;
        }
        return true;
    } catch (const std::bad_alloc&) {
        set_err("out of memory");
    } catch (...) {
        set_err("internal error");
    }
    return false;
}

}  // namespace arcthaw
