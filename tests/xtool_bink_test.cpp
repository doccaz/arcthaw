// Usage: xtool_bink_test <cases dir> <stand-in manifest (.tsv)> [name filter substring]
//
//   g++ -std=c++17 -O2 tests/xtool_bink_test.cpp src/codecs/xtool_bink.cpp -lzstd -lpthread -o xtool_bink_test
//   ./xtool_bink_test work/vec-xtool-bink/cases work/vec-xtool-bink/bink_stub.tsv [filter]
//
//   NAME.in + NAME.out         : decode must succeed, the output must equal NAME.out and the input must be fully
//                                consumed (the decoder drains whatever follows the end marker)
//   err-*.in, unsup-*.in       : decode must fail (no expected output)
// Every case is decoded with 1, 2, 4 and 32 worker threads; all runs must agree on everything observable (outcome,
// error text, number of bytes written, and for failing cases a hash of those bytes).
// Inputs are streamed and outputs are compared in chunks (cases can be hundreds of MB).
//
// Then the "mem-*" cases: inputs assembled in memory from the chunks of the valid cases (several chunks behind one file
// header) with the failures of the err-* / unsup-* cases and with cuts, failing callbacks and slow decoding. They check
// that the chunks come out in order, that a failure (or a cut, a failing write, a throwing callback) at any place gives
// exactly the error and the bytes of the same situation in a single-chunk input regardless of how far the decoder has
// read ahead, and (unless the build forces a tiny budget with -DARCTHAW_XTOOL_BINK_BUDGET_BYTES=...) that later chunks are
// read and restored while earlier streams are still being restored.
//
// The video decoder is a stand-in defined here: the manifest has one line per real compressed stream, tab separated:
// the ordinary CRC-32 (8 hex digits) of the stream bytes, their length in decimal, and the path of a file holding the
// decoder's real output for them. The stand-in looks the stream up and loads that file on demand.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef __unix__
#include <sys/resource.h>
#endif

#include "../src/codecs/xtool_bink.h"

namespace fs = std::filesystem;

namespace {

// ---- CRC-32 (the ordinary one: reflected polynomial 0xEDB88320), slicing-by-8 --------------------------------------
struct CrcTables {
    uint32_t t[8][256];
    CrcTables() {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; i++)
            for (int s = 1; s < 8; s++) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
    }
};

uint32_t crc32_of(const uint8_t* p, size_t n) {
    static const CrcTables T;
    uint32_t c = 0xFFFFFFFFu;
    while (n >= 8) {
        uint32_t a, b;
        std::memcpy(&a, p, 4);   // little-endian host assumed (x86-64 / aarch64 Linux)
        std::memcpy(&b, p + 4, 4);
        a ^= c;
        c = T.t[7][a & 0xFF] ^ T.t[6][(a >> 8) & 0xFF] ^ T.t[5][(a >> 16) & 0xFF] ^ T.t[4][a >> 24] ^
            T.t[3][b & 0xFF] ^ T.t[2][(b >> 8) & 0xFF] ^ T.t[1][(b >> 16) & 0xFF] ^ T.t[0][b >> 24];
        p += 8;
        n -= 8;
    }
    while (n--) c = (c >> 8) ^ T.t[0][(c ^ *p++) & 0xFF];
    return ~c;
}

// ---- the stand-in's manifest ---------------------------------------------------------------------------------------
std::map<std::pair<uint32_t, uint64_t>, std::string> g_manifest;

// For the scheduling tests: an artificial delay per decoded stream and a count of decodes running at the same time.
std::atomic<int> g_decode_delay_ms{0};
std::atomic<int> g_fail_delay_ms{0};   // extra delay before a decode that is not in the manifest fails
std::atomic<int> g_decodes_active{0};
std::atomic<int> g_decodes_max{0};

bool load_manifest(const char* path, std::string* err) {
    std::ifstream f(path);
    if (!f) {
        *err = "cannot open manifest";
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        const size_t t1 = line.find('\t');
        const size_t t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
        if (t2 == std::string::npos) {
            *err = "bad manifest line: " + line;
            return false;
        }
        const uint32_t crc = static_cast<uint32_t>(std::stoul(line.substr(0, t1), nullptr, 16));
        const uint64_t len = std::stoull(line.substr(t1 + 1, t2 - t1 - 1));
        g_manifest.emplace(std::make_pair(crc, len), line.substr(t2 + 1));
    }
    return true;
}

}  // namespace

namespace arcthaw {
// The stand-in for the video decoder: looks the input up by (CRC-32, length) and returns the file's bytes in place.
bool bink_decode(const uint8_t* in, size_t n, std::vector<uint8_t>* out, std::string* err) {
    struct Active {
        Active() {
            const int a = ++g_decodes_active;
            int m = g_decodes_max.load();
            while (a > m && !g_decodes_max.compare_exchange_weak(m, a)) {
            }
        }
        ~Active() { --g_decodes_active; }
    } active;
    if (const int ms = g_decode_delay_ms.load()) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    const auto it = g_manifest.find({crc32_of(in, n), uint64_t(n)});
    if (it == g_manifest.end()) {
        if (const int ms = g_fail_delay_ms.load()) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        *err = "stand-in: stream not in the manifest";
        return false;
    }
    FILE* f = std::fopen(it->second.c_str(), "rb");
    if (!f) {
        *err = "stand-in: cannot open " + it->second;
        return false;
    }
    std::error_code ec;
    const uint64_t sz = fs::file_size(it->second, ec);
    bool ok = !ec;
    if (ok) {
        out->resize(static_cast<size_t>(sz));
        ok = std::fread(out->data(), 1, out->size(), f) == out->size();
    }
    std::fclose(f);
    if (!ok) *err = "stand-in: cannot read " + it->second;
    return ok;
}
}  // namespace arcthaw

namespace {

struct File {
    FILE* f = nullptr;
    explicit File(const fs::path& p) {
        f = std::fopen(p.string().c_str(), "rb");
        if (f) setvbuf(f, nullptr, _IOFBF, 1 << 20);
    }
    ~File() {
        if (f) std::fclose(f);
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};

struct RunResult {
    bool ok = false;
    std::string err;
    uint64_t produced = 0;
    uint64_t hash = 1469598103934665603ull;   // FNV-1a of the bytes written (only for cases without expected output)
    bool mismatch = false;
    uint64_t mismatch_at = 0;
    bool drained = true;   // after a successful decode: the input is at its end
    double secs = 0;
};

// Decodes `in` with `threads` workers; if `want` is non-null the output is compared against it chunk by chunk.
RunResult run(FILE* in, FILE* want, unsigned threads) {
    RunResult r;
    std::vector<uint8_t> cmp;
    auto t0 = std::chrono::steady_clock::now();
    r.ok = arcthaw::xtool_bink_decode(
        [&](void* b, size_t n) { return std::fread(b, 1, n, in); },
        [&](const void* b, size_t n) {
            const uint8_t* p = static_cast<const uint8_t*>(b);
            if (want) {
                if (cmp.size() < n) cmp.resize(n);
                const size_t got = std::fread(cmp.data(), 1, n, want);
                if (got != n || std::memcmp(cmp.data(), p, n) != 0) {
                    r.mismatch = true;
                    size_t i = 0;
                    while (i < got && cmp[i] == p[i]) i++;
                    r.mismatch_at = r.produced + i;
                    return false;
                }
            } else {
                for (size_t i = 0; i < n; i++) r.hash = (r.hash ^ p[i]) * 1099511628211ull;
            }
            r.produced += n;
            return true;
        },
        &r.err, threads);
    r.secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (r.ok) {
        unsigned char probe;
        r.drained = std::fread(&probe, 1, 1, in) == 0;
    }
    return r;
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

constexpr unsigned kCfg[] = {1, 2, 4, 32};   // worker thread counts every case is decoded with
constexpr int kNCfg = 4;

// ---- the in-memory cases ---------------------------------------------------------------------------------------------

constexpr uint64_t kFnvBasis = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;
void fnv_add(uint64_t& h, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * kFnvPrime;
}
void fnv_add_u64(uint64_t& h, uint64_t v) { fnv_add(h, &v, sizeof v); }

struct MemOpts {
    unsigned threads = 4;
    unsigned fail_write_at = 0;    // 1-based number of the write call that returns false
    unsigned throw_write_at = 0;   // ... that throws
    uint64_t read_limit = ~0ull;   // the input ends (or breaks, see at_limit) at this offset
    int at_limit = 0;              // 0: end of input; 1: the read callback throws; 2: it returns more than it was asked for
    size_t dribble = 0;            // if set, no read call returns more than this many bytes
    bool keep = true;              // keep the written bytes and the sizes of the write calls (else count and hash only)
};

struct MemResult {
    bool ok = false;
    std::string err;
    uint64_t bytes = 0;
    uint64_t hash = kFnvBasis;     // of the written bytes
    uint64_t shash = kFnvBasis;    // of the sizes of the write calls: they are part of the observable behaviour
    std::string written;           // (keep)
    uint64_t pos_first_write = ~0ull;   // input offset reached when the first write call was made
    bool drained = false;          // success only: the whole input was consumed
    uint64_t pos_end = 0;          // input offset reached when the decoder returned
};

bool same_result(const MemResult& a, const MemResult& b) {
    return a.ok == b.ok && a.err == b.err && a.bytes == b.bytes && a.hash == b.hash && a.shash == b.shash &&
           a.drained == b.drained;
}

std::string describe(const MemResult& r) {
    return std::string(r.ok ? "ok" : "failed [" + r.err + "]") + ", " + std::to_string(r.bytes) + " bytes written";
}

MemResult run_mem(const std::string& in, const MemOpts& o) {
    MemResult r;
    uint64_t pos = 0;
    unsigned calls = 0;
    bool over_done = false;
    const uint64_t lim = std::min<uint64_t>(in.size(), o.read_limit);
    auto rd = [&](void* b, size_t n) -> size_t {
        if (pos >= lim) {
            if (o.read_limit < in.size()) {
                if (o.at_limit == 1) throw std::runtime_error("read callback fault");
                if (o.at_limit == 2 && !over_done) {
                    over_done = true;
                    return n + 1;
                }
            }
            return 0;
        }
        const size_t k = static_cast<size_t>(std::min<uint64_t>(std::min<uint64_t>(n, lim - pos), o.dribble ? o.dribble : n));
        std::memcpy(b, in.data() + pos, k);
        pos += k;
        return k;
    };
    auto wr = [&](const void* b, size_t n) -> bool {
        calls++;
        if (calls == 1) r.pos_first_write = pos;
        if (o.throw_write_at == calls) throw std::runtime_error("write callback fault");
        if (o.fail_write_at == calls) return false;
        r.bytes += n;
        fnv_add(r.hash, b, n);
        fnv_add_u64(r.shash, n);
        if (o.keep) r.written.append(static_cast<const char*>(b), n);
        return true;
    };
    r.ok = arcthaw::xtool_bink_decode(rd, wr, &r.err, o.threads);
    r.drained = r.ok && pos == in.size();
    r.pos_end = pos;
    return r;
}

// A case file taken apart: the file header and the chunks, so that chunks of different cases can be put behind one header.
struct PChunk {
    size_t in_off = 0, in_len = 0;       // inside the case's input
    uint64_t out_off = 0, out_len = 0;   // inside the case's expected output
    std::vector<uint32_t> old_sz, gap_len;
    uint32_t tail_len = 0;
    size_t gaps_at = 0;                  // offset (relative to the chunk) of the first gap length
    std::vector<size_t> marks;           // structural offsets (relative to the chunk): field and block boundaries
};

struct PCase {
    std::string in, out;
    bool header_ok = false;
    std::string header;                  // the file header
    std::vector<PChunk> chunks;          // the complete chunks
    size_t end_off = 0;                  // where what is not a complete chunk starts
    bool has_end = false;                // ... and it is exactly an end marker
    std::string chunk(size_t i) const { return in.substr(chunks[i].in_off, chunks[i].in_len); }
    std::string out_of(size_t i) const { return out.substr(chunks[i].out_off, chunks[i].out_len); }
    std::string rest() const { return in.substr(end_off); }
    // The restored bytes of stream k of chunk i.
    std::string stream_out(size_t i, size_t k) const {
        const PChunk& c = chunks[i];
        uint64_t off = c.out_off;
        for (size_t j = 0; j < k; j++) off += uint64_t(c.gap_len[j]) + c.old_sz[j];
        return out.substr(off + c.gap_len[k], c.old_sz[k]);
    }
};

bool slurp(const fs::path& p, std::string* s) {
    std::error_code ec;
    const uint64_t n = fs::file_size(p, ec);
    if (ec) return false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    s->resize(n);
    f.read(&(*s)[0], static_cast<std::streamsize>(n));
    return static_cast<uint64_t>(f.gcount()) == n;
}

uint32_t rd32(const std::string& s, size_t at) {
    uint32_t v;
    std::memcpy(&v, s.data() + at, 4);   // little-endian host assumed
    return v;
}
std::string le32(uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); }

void parse_case(PCase& c) {
    const std::string& s = c.in;
    size_t p = 0;
    auto have = [&](size_t at, uint64_t n) { return at + n <= s.size(); };
    if (!have(0, 9) || s.compare(0, 4, "XTL0") != 0) return;
    p = 8;
    const size_t mlen = static_cast<uint8_t>(s[p++]);
    if (!have(p, mlen + 4)) return;
    p += mlen;
    const int32_t nres = static_cast<int32_t>(rd32(s, p));
    p += 4;
    if (nres != 1) return;
    if (!have(p, 1)) return;
    const size_t nlen = static_cast<uint8_t>(s[p++]);
    if (!have(p, nlen + 4)) return;
    p += nlen;
    const int32_t rsz = static_cast<int32_t>(rd32(s, p));
    p += 4;
    if (rsz < 0 || !have(p, uint64_t(rsz) + 5)) return;
    p += size_t(rsz) + 5;   // resource data, dedup flag, compressed byte
    c.header = s.substr(0, p);
    c.header_ok = true;

    uint64_t out_off = 0;
    for (;;) {
        PChunk ck;
        ck.in_off = p;
        size_t q = p;
        if (!have(q, 8)) break;
        const int32_t res = static_cast<int32_t>(rd32(s, q));
        const int32_t n = static_cast<int32_t>(rd32(s, q + 4));
        if (res != 0) break;
        if (n < 0) {
            c.has_end = (q + 8 == s.size());
            break;
        }
        q += 8;
        ck.marks.push_back(q - p);
        if (!have(q, 8)) break;
        uint64_t blk;
        std::memcpy(&blk, s.data() + q, 8);
        q += 8;
        ck.marks.push_back(q - p);
        if (!have(q, uint64_t(n) * 18)) break;
        std::vector<uint32_t> news;
        for (int i = 0; i < n; i++) {
            ck.old_sz.push_back(rd32(s, q + 1));
            news.push_back(rd32(s, q + 5));
            q += 18;
            ck.marks.push_back(q - p);
        }
        if (!have(q, blk)) break;
        for (uint32_t z : news) {
            q += z;
            ck.marks.push_back(q - p);
        }
        ck.gaps_at = q - p;
        bool bad = false;
        uint64_t out_len = 0;
        for (int i = 0; i < n && !bad; i++) {
            if (!have(q, 4)) { bad = true; break; }
            const uint32_t g = rd32(s, q);
            q += 4;
            ck.marks.push_back(q - p);
            if (!have(q, g)) { bad = true; break; }
            q += g;
            ck.marks.push_back(q - p);
            ck.gap_len.push_back(g);
            out_len += g + ck.old_sz[i];
        }
        if (bad || !have(q, 4)) break;
        ck.tail_len = rd32(s, q);
        q += 4;
        ck.marks.push_back(q - p);
        if (!have(q, ck.tail_len)) break;
        q += ck.tail_len;
        out_len += ck.tail_len;
        ck.in_len = q - p;
        ck.out_off = out_off;
        ck.out_len = out_len;
        out_off += out_len;
        c.chunks.push_back(std::move(ck));
        p = q;
    }
    c.end_off = p;
}

struct Suite {
    std::string filter;
    int pass = 0, fail = 0;
    bool want(const std::string& name) const { return filter.empty() || name.find(filter) != std::string::npos; }
    void report(const std::string& name, const std::string& verdict, const std::string& info) {
        if (verdict.empty()) {
            std::printf("PASS %s (%s)\n", name.c_str(), info.c_str());
            pass++;
        } else {
            std::printf("FAIL %s (%s)\n", name.c_str(), verdict.c_str());
            fail++;
        }
        std::fflush(stdout);
    }
};

using Parts = std::vector<std::pair<const char*, size_t>>;   // the expected output as pieces (for big outputs)

// Decodes `in` with every thread count and checks the outcome against the expectation; "" when all is as expected.
// (With o.keep == false only the number of bytes and their hash are compared; `quick`: with 1 and 4 threads only.)
std::string check_parts(const std::string& in, MemOpts o, bool exp_ok, const std::string& exp_err, const Parts& exp,
                        bool quick, const std::vector<size_t>* exp_sizes = nullptr) {
    uint64_t exp_bytes = 0, exp_hash = kFnvBasis, exp_shash = kFnvBasis;
    if (exp_sizes)
        for (size_t z : *exp_sizes) fnv_add_u64(exp_shash, z);
    for (auto& p : exp) {
        exp_bytes += p.second;
        fnv_add(exp_hash, p.first, p.second);
    }
    MemResult first;
    for (int k = 0; k < kNCfg; k++) {
        if (quick && (k == 1 || k == 3)) continue;
        o.threads = kCfg[k];
        MemResult r = run_mem(in, o);
        if (k == 0) {
            first = std::move(r);
            if (first.ok != exp_ok || (!exp_ok && first.err != exp_err))
                return "1T: " + describe(first) + ", expected " + (exp_ok ? "success" : "failure [" + exp_err + "]");
            if (first.ok && !first.drained) return "1T: decoded OK but the input was not drained";
            if (first.bytes != exp_bytes || first.hash != exp_hash)
                return "1T: written bytes differ from the expected ones (" + std::to_string(first.bytes) + " vs " +
                       std::to_string(exp_bytes) + " bytes)";
            if (exp_sizes && first.shash != exp_shash) return "1T: the write calls have other sizes than expected";
        } else if (!same_result(first, r)) {
            return std::to_string(kCfg[k]) + "T differs from 1T: " + describe(r) + " vs " + describe(first);
        }
    }
    return "";
}

std::string check(const std::string& in, MemOpts o, bool exp_ok, const std::string& exp_err, const std::string& exp_written,
                  bool quick = false) {
    return check_parts(in, o, exp_ok, exp_err, Parts{{exp_written.data(), exp_written.size()}}, quick);
}

std::string cat(const std::vector<std::string>& v) {
    std::string s;
    for (const std::string& x : v) s += x;
    return s;
}

std::string pattern(size_t n, uint32_t seed) {
    std::string s(n, '\0');
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        s[i] = static_cast<char>(x >> 24);
    }
    return s;
}

// Cut offsets inside a chunk: around every structural boundary, at both ends, and with a stride.
std::vector<size_t> cut_offsets(const PChunk& c, size_t stride, size_t max_marks) {
    std::set<size_t> cuts;
    const size_t step = std::max<size_t>(1, c.marks.size() / std::max<size_t>(1, max_marks));
    for (size_t i = 0; i < c.marks.size(); i += step)
        for (int d = -2; d <= 2; d++) {
            const long long v = (long long)c.marks[i] + d;
            if (v >= 0 && v <= (long long)c.in_len) cuts.insert(size_t(v));
        }
    for (size_t i = 0; i <= 40 && i <= c.in_len; i++) cuts.insert(i);
    for (size_t i = 0; i <= 40 && i <= c.in_len; i++) cuts.insert(c.in_len - i);
    for (size_t v = 0; v <= c.in_len; v += stride) cuts.insert(v);
    return std::vector<size_t>(cuts.begin(), cuts.end());
}

void run_mem_tests(const fs::path& dir, Suite& su) {
    std::map<std::string, PCase> cs;
    const char* names[] = {"five-small-with-gaps", "twenty-small", "single-smallest", "single-median", "single-p90", "tail-only",
                           "two-chunks", "err-corrupt-patch", "err-corrupt-data", "err-extsize-too-big", "err-extsize-negative",
                           "err-truncated-patch", "unsup-kind-0", "unsup-kind-2", "unsup-codec-7", "unsup-option-no-patch-bit",
                           "unsup-option-other", "err-trunc-payload", "err-trunc-chunk", "err-no-end-marker",
                           "err-trunc-end-marker"};
    for (const char* n : names) {
        PCase c;
        if (!slurp(dir / (std::string(n) + ".in"), &c.in)) {
            std::printf("FAIL mem-setup (cannot read case %s)\n", n);
            su.fail++;
            return;
        }
        const bool valid = !(starts_with(n, "err-") || starts_with(n, "unsup-"));
        if (valid && !slurp(dir / (std::string(n) + ".out"), &c.out)) {
            std::printf("FAIL mem-setup (cannot read output of case %s)\n", n);
            su.fail++;
            return;
        }
        parse_case(c);
        cs[n] = std::move(c);
    }
    const PCase& five = cs["five-small-with-gaps"];
    const PCase& twenty = cs["twenty-small"];
    const PCase& smallest = cs["single-smallest"];
    const PCase& median = cs["single-median"];
    const PCase& p90 = cs["single-p90"];
    const PCase& tail_only = cs["tail-only"];
    const PCase& two = cs["two-chunks"];
    std::vector<const PCase*> valids = {&five, &twenty, &smallest, &median, &p90, &tail_only, &two};
    for (const PCase* v : valids)
        if (!v->header_ok || !v->has_end || v->chunks.empty()) {
            std::printf("FAIL mem-setup (a valid case does not parse as header + chunks + end marker)\n");
            su.fail++;
            return;
        }
    const std::string& hdr = five.header;
    const std::string end = five.rest();
    // The failing cases whose file header matches (so that their chunks can go behind the common header).
    std::vector<std::pair<std::string, const PCase*>> bad;
    for (auto& kv : cs)
        if ((starts_with(kv.first, "err-") || starts_with(kv.first, "unsup-")) && kv.second.header_ok && kv.second.header == hdr &&
            !kv.second.chunks.empty() == true)
            bad.push_back({kv.first, &kv.second});
    // The same, only those that are complete up to a well formed end marker (the failure is inside a chunk).
    std::vector<std::pair<std::string, const PCase*>> bad_full;
    for (auto& b : bad)
        if (b.second->has_end) bad_full.push_back(b);
    // err-trunc-payload / err-trunc-chunk have no complete chunk: use them through their rest.
    std::vector<std::pair<std::string, const PCase*>> bad_raw;   // cases that are cut: their rest follows the chunks
    for (const char* n : {"err-trunc-payload", "err-trunc-chunk"})
        if (cs[n].header_ok && cs[n].header == hdr) bad_raw.push_back({n, &cs[n]});

    auto all_chunks = [](const PCase& c) {
        std::vector<std::string> v;
        for (size_t i = 0; i < c.chunks.size(); i++) v.push_back(c.chunk(i));
        return v;
    };
    auto all_outs = [](const PCase& c) {
        std::string o;
        for (size_t i = 0; i < c.chunks.size(); i++) o += c.out_of(i);
        return o;
    };
    // header + the chunks of the given cases (in order) + an end marker; and the matching expected output.
    auto build = [&](const std::vector<const PCase*>& v, std::string* expect) {
        std::string in = hdr, out;
        for (const PCase* c : v) {
            in += cat(all_chunks(*c));
            out += all_outs(*c);
        }
        in += end;
        if (expect) *expect = out;
        return in;
    };

    // 1. chunks of several cases behind one header: the output is the chunks' outputs in input order
    if (su.want("mem-order-permutations")) {
        std::string verdict;
        std::vector<const PCase*> three = {&five, &twenty, &median};
        std::sort(three.begin(), three.end());
        int n = 0;
        do {
            std::string expect;
            const std::string in = build(three, &expect);
            verdict = check(in, MemOpts{}, true, "", expect);
            n++;
            if (!verdict.empty()) verdict = "permutation " + std::to_string(n) + ": " + verdict;
        } while (verdict.empty() && std::next_permutation(three.begin(), three.end()));
        su.report("mem-order-permutations", verdict, std::to_string(n) + " orders of 3 inputs, 1/2/4/32 threads");
    }
    if (su.want("mem-order-all-cases")) {
        std::string expect, verdict;
        std::vector<const PCase*> fwd = valids;
        const std::string in = build(fwd, &expect);
        verdict = check(in, MemOpts{}, true, "", expect);
        if (verdict.empty()) {
            std::vector<const PCase*> rev(valids.rbegin(), valids.rend());
            verdict = check(build(rev, &expect), MemOpts{}, true, "", expect);
        }
        su.report("mem-order-all-cases", verdict, "all valid cases, forward and reversed; " + std::to_string(expect.size()) + " bytes");
    }
    // 2. many chunks with one stream each (and a mix with empty and multi-stream chunks)
    if (su.want("mem-many-chunks")) {
        std::vector<const PCase*> v(300, &smallest);
        std::string expect;
        std::string verdict = check(build(v, &expect), MemOpts{}, true, "", expect);
        if (verdict.empty()) {
            v.clear();
            const PCase* cyc[3] = {&tail_only, &smallest, &five};
            for (int i = 0; i < 240; i++) v.push_back(cyc[i % 3]);
            verdict = check(build(v, &expect), MemOpts{}, true, "", expect);
        }
        su.report("mem-many-chunks", verdict, "300 chunks of one stream; 240 mixed chunks");
    }
    // 3. a failure in a later chunk: the earlier chunks are written, then exactly what the failing input alone writes
    if (su.want("mem-fail-later-chunk")) {
        std::string verdict;
        int n = 0;
        std::vector<std::pair<std::string, const PCase*>> xs = bad;
        xs.insert(xs.end(), bad_raw.begin(), bad_raw.end());
        const std::vector<std::vector<const PCase*>> prefixes = {{&five}, {&two, &twenty}};
        for (auto& x : xs) {
            const std::string alone = hdr + x.second->in.substr(x.second->header.size());
            MemResult ref = run_mem(alone, MemOpts{1});
            if (ref.ok) {
                verdict = x.first + ": expected a failure when decoded alone";
                break;
            }
            for (auto& pre : prefixes) {
                std::string expect;
                const std::string head = build(pre, &expect);   // header + chunks + end marker: drop the marker
                const std::string in = head.substr(0, head.size() - end.size()) + alone.substr(hdr.size());
                const std::string v = check(in, MemOpts{}, false, ref.err, expect + ref.written);
                n++;
                if (!v.empty()) {
                    verdict = x.first + " after " + std::to_string(pre.size()) + " input(s): " + v;
                    break;
                }
            }
            if (!verdict.empty()) break;
        }
        su.report("mem-fail-later-chunk", verdict, std::to_string(n) + " combinations; error and bytes as when alone");
    }
    // 4. a failure in an early chunk while later chunks are read ahead: the error and the bytes are those of the input alone
    if (su.want("mem-fail-early-chunk")) {
        std::string verdict;
        int n = 0;
        for (auto& x : bad_full) {
            const std::string alone = hdr + x.second->in.substr(x.second->header.size());
            MemResult ref = run_mem(alone, MemOpts{1});
            if (ref.ok) {
                verdict = x.first + ": expected a failure when decoded alone";
                break;
            }
            const std::string xch = alone.substr(hdr.size(), alone.size() - hdr.size() - end.size());   // its chunks
            const std::string later = cat(all_chunks(twenty)) + cat(all_chunks(median));
            struct V {
                std::string in, expect;
                const char* what;
            };
            std::string pre_out = all_outs(five);
            std::vector<V> vs = {
                {hdr + xch + later + end, ref.written, "followed by two inputs"},
                {hdr + cat(all_chunks(five)) + xch + later + end, pre_out + ref.written, "after one input and before two"},
                // an input error further on does not mask the failing step before it
                {hdr + xch + twenty.chunk(0).substr(0, 777), ref.written, "followed by a cut chunk"},
                {hdr + xch + later, ref.written, "followed by chunks and no end marker"},
            };
            for (auto& v : vs) {
                const std::string r = check(v.in, MemOpts{}, false, ref.err, v.expect);
                n++;
                if (!r.empty()) {
                    verdict = x.first + " " + v.what + ": " + r;
                    break;
                }
            }
            if (!verdict.empty()) break;
#ifndef ARCTHAW_XTOOL_BINK_BUDGET_BYTES
            // The failing stream takes a while to fail (the decode of err-corrupt-data and err-corrupt-patch gets
            // there through the delay): by then the second chunk has been read, so the failure was found with later
            // chunks read ahead. Decoding one chunk after the other would stop before the second chunk.
            if (x.first == "err-corrupt-data" || x.first == "err-corrupt-patch") {
                g_decode_delay_ms = 60;
                for (unsigned threads : {1u, 4u}) {
                    MemOpts o;
                    o.threads = threads;
                    MemResult r = run_mem(vs[0].in, o);
                    const uint64_t second = hdr.size() + xch.size() + 16;
                    if (r.pos_end < second) {
                        verdict = x.first + ": only " + std::to_string(r.pos_end) + " input bytes were read when the failure was reported, the second chunk starts at " +
                                  std::to_string(hdr.size() + xch.size()) + " (" + std::to_string(threads) + "T)";
                        break;
                    }
                }
                g_decode_delay_ms = 0;
                if (!verdict.empty()) break;
            }
#endif
        }
        su.report("mem-fail-early-chunk", verdict, std::to_string(n) + " combinations; error and bytes as when alone");
    }
    // 4b. two failing streams: the first in input order is the one reported, even when the later one fails first in time
    if (su.want("mem-first-failure-wins")) {
        const PCase& cd = cs["err-corrupt-data"];     // fails in the decoder (slowed down below)
        const PCase& cp = cs["err-corrupt-patch"];    // decodes, then fails in the patch
        std::string verdict;
        if (!cd.header_ok || cd.header != hdr || cd.chunks.size() != 1 || !cp.header_ok || cp.header != hdr || cp.chunks.size() != 1) {
            verdict = "the failing cases have an unexpected layout";
        } else {
            const std::string alone_cd = hdr + cd.chunk(0) + end, alone_cp = hdr + cp.chunk(0) + end;
            MemResult r_cd = run_mem(alone_cd, MemOpts{1}), r_cp = run_mem(alone_cp, MemOpts{1});
            if (r_cd.ok || r_cp.ok || r_cd.err == r_cp.err) verdict = "the failing cases do not fail with different errors";
            g_fail_delay_ms = 60;
            if (verdict.empty()) verdict = check(hdr + cd.chunk(0) + cp.chunk(0) + end, MemOpts{}, false, r_cd.err, r_cd.written);
            if (verdict.empty()) verdict = check(hdr + cp.chunk(0) + cd.chunk(0) + end, MemOpts{}, false, r_cp.err, r_cp.written);
            if (verdict.empty())   // and after a valid chunk, with one more behind
                verdict = check(hdr + smallest.chunk(0) + cd.chunk(0) + cp.chunk(0) + five.chunk(0) + end, MemOpts{}, false, r_cd.err,
                                smallest.out_of(0) + r_cd.written);
            g_fail_delay_ms = 0;
        }
        su.report("mem-first-failure-wins", verdict, "the error of the first failing stream in input order, whichever fails first in time");
    }
    // 5. the input is cut inside a later chunk: everything before the cut chunk is written, then what the cut chunk alone writes
    for (int which = 0; which < 2; which++) {
        const PCase& y = which == 0 ? five : twenty;
        const std::string name = which == 0 ? "mem-cut-second-chunk-gaps" : "mem-cut-second-chunk-many";
        if (!su.want(name)) continue;
        const std::vector<size_t> cuts = which == 0 ? cut_offsets(y.chunks[0], 1531, 400) : cut_offsets(y.chunks[0], 300007, 60);
        const std::string a = smallest.chunk(0), ya = y.chunk(0);
        std::string verdict;
        for (size_t c : cuts) {
            const std::string alone = hdr + ya.substr(0, c);
            MemResult ref = run_mem(alone, MemOpts{1});
            const std::string in = hdr + a + ya.substr(0, c);
            verdict = check(in, MemOpts{}, false, ref.err, smallest.out_of(0) + ref.written, which == 1);
            if (!verdict.empty()) {
                verdict = "cut at " + std::to_string(c) + ": " + verdict;
                break;
            }
        }
        su.report(name, verdict, std::to_string(cuts.size()) + " cut points in the second chunk");
    }
    // 6. a failing or throwing write callback while later chunks are read and queued
    if (su.want("mem-write-failure")) {
        std::string expect;
        const std::string in = build({&five, &twenty, &smallest, &tail_only, &two, &five}, &expect);
        g_decode_delay_ms = 2;
        MemResult ref = run_mem(in, MemOpts{1});
        std::string verdict = ref.ok && ref.written == expect ? "" : "reference run failed";
        // sizes of the write calls: recorded through a second run that counts them
        std::vector<size_t> sizes;
        if (verdict.empty()) {
            arcthaw::xtool_bink_decode(
                [&, pos = size_t(0)](void* b, size_t n) mutable {
                    const size_t k = std::min(n, in.size() - pos);
                    std::memcpy(b, in.data() + pos, k);
                    pos += k;
                    return k;
                },
                [&](const void*, size_t n) {
                    sizes.push_back(n);
                    return true;
                },
                &ref.err, 2);
        }
        std::set<size_t> ks;
        for (size_t k = 1; k <= std::min<size_t>(sizes.size(), 40); k++) ks.insert(k);
        for (size_t k : {sizes.size() / 2, sizes.size() * 3 / 4, sizes.size() - 1, sizes.size()})
            if (k >= 1) ks.insert(k);
        int n = 0;
        for (size_t k : ks) {
            if (!verdict.empty()) break;
            size_t before = 0;
            for (size_t i = 0; i + 1 < k; i++) before += sizes[i];
            for (int mode = 0; mode < 2 && verdict.empty(); mode++) {
                MemOpts o;
                (mode == 0 ? o.fail_write_at : o.throw_write_at) = static_cast<unsigned>(k);
                verdict = check(in, o, false, mode == 0 ? "write callback failed" : "internal error", expect.substr(0, before));
                if (!verdict.empty()) verdict = std::string(mode == 0 ? "failing" : "throwing") + " write call " + std::to_string(k) + ": " + verdict;
                n++;
            }
        }
        g_decode_delay_ms = 0;
        su.report("mem-write-failure", verdict,
                  std::to_string(n) + " runs over " + std::to_string(sizes.size()) + " write calls; the bytes written before are kept");
    }
    // 7. the read callback breaks (throws, or returns too much) at some place: as when the input ends there
    if (su.want("mem-read-fault")) {
        const std::string in = build({&smallest, &twenty, &five, &median}, nullptr);
        const size_t base1 = hdr.size() + smallest.chunks[0].in_len;                   // start of the second chunk
        const size_t base2 = base1 + twenty.chunks[0].in_len;                          // start of the third
        std::set<size_t> cuts;
        for (size_t m : twenty.chunks[0].marks) {
            if (cuts.size() > 60) break;
            cuts.insert(base1 + m);
        }
        for (size_t m : five.chunks[0].marks) cuts.insert(base2 + m + 1);
        cuts.insert(base2 + 5000);
        std::string verdict;
        for (size_t c : cuts) {
            MemOpts eof;
            eof.read_limit = c;
            MemResult ref = run_mem(in, eof);
            for (int mode = 1; mode <= 2 && verdict.empty(); mode++) {
                MemOpts o = eof;
                o.at_limit = mode;
                verdict = check(in, o, false, mode == 1 ? "internal error" : "read callback returned more than requested", ref.written);
                if (!verdict.empty()) verdict = std::string(mode == 1 ? "throw" : "overrun") + " at " + std::to_string(c) + ": " + verdict;
            }
            if (!verdict.empty()) break;
        }
        su.report("mem-read-fault", verdict, std::to_string(cuts.size()) + " places, throwing and returning too much");
    }
    // 8. short reads
    if (su.want("mem-short-reads")) {
        std::string expect, expect_small;
        const std::string in = build({&five, &twenty, &median}, &expect);
        const std::string small = build({&five}, &expect_small);
        std::string verdict;
        for (size_t d : {size_t(1), size_t(3), size_t(4093), size_t(1) << 20 | 7}) {
            MemOpts o;
            o.dribble = d;
            if (d < 100)   // a few bytes per call on a big input would take too long
                verdict = check(small, o, true, "", expect_small, true);
            else
                verdict = check(in, o, true, "", expect);
            if (!verdict.empty()) {
                verdict = "reads of at most " + std::to_string(d) + " bytes: " + verdict;
                break;
            }
        }
        su.report("mem-short-reads", verdict, "reads of 1, 3, 4093 and 1 MiB + 7 bytes at most");
    }
    // 9. gaps and tails above the size of one write step: a cut gap writes its whole steps first; a huge gap is copied through
    if (su.want("mem-big-gaps")) {
        const PChunk& sc = smallest.chunks[0];
        if (sc.old_sz.size() != 1) {
            su.report("mem-big-gaps", "the smallest case is not a one-stream chunk", "");
        } else {
            const std::string prefix = smallest.chunk(0).substr(0, sc.gaps_at);   // up to the first gap length
            const std::string s0 = smallest.stream_out(0, 0);
            const std::string a_chunk = five.chunk(0), a_out = five.out_of(0);
            auto chunk_with = [&](const std::string& gap, const std::string& tail) {
                return prefix + le32(uint32_t(gap.size())) + gap + le32(uint32_t(tail.size())) + tail;
            };
            const size_t MiB = size_t(1) << 20;
            const std::string gap = pattern(3 * MiB + MiB / 2, 1), tail = pattern(MiB + 700000, 2);
            const std::string full = chunk_with(gap, tail);
            std::string verdict = check(hdr + a_chunk + full + end, MemOpts{}, true, "", a_out + gap + s0 + tail);
            if (verdict.empty()) {
                // the write calls: a gap or tail goes out in steps of 1 MiB, a restored stream in one call
                const std::vector<size_t> sizes = {MiB, MiB, MiB, MiB / 2, s0.size(), MiB, tail.size() - MiB};
                const std::string expect = gap + s0 + tail;
                verdict = check_parts(hdr + full + end, MemOpts{}, true, "", {{expect.data(), expect.size()}}, false, &sizes);
                if (!verdict.empty()) verdict = "sizes of the write calls: " + verdict;
            }
            struct Cut {
                size_t at;   // offset inside the chunk
                std::string err, written;
            };
            const size_t g0 = prefix.size() + 4, t0 = g0 + gap.size() + 4;   // first byte of the gap, of the tail
            std::vector<Cut> cuts = {
                {prefix.size() + 2, "truncated input in gap length", ""},
                {g0 + 2 * MiB + 300000, "truncated input in gap", gap.substr(0, 2 * MiB)},
                {g0 + 2 * MiB, "truncated input in gap", gap.substr(0, 2 * MiB)},
                {g0 + 2 * MiB - 1, "truncated input in gap", gap.substr(0, MiB)},
                {g0 + 100, "truncated input in gap", ""},
                {g0 + gap.size() - 1, "truncated input in gap", gap.substr(0, 3 * MiB)},
                {t0 - 2, "truncated input in tail length", gap + s0},
                {t0 + MiB + 5, "truncated input in tail", gap + s0 + tail.substr(0, MiB)},
                {t0 + 10, "truncated input in tail", gap + s0},
                {full.size() - 1, "truncated input in tail", gap + s0 + tail.substr(0, MiB)},
            };
            for (size_t i = 0; i < cuts.size() && verdict.empty(); i++) {
                const std::string in = hdr + a_chunk + full.substr(0, cuts[i].at);
                verdict = check(in, MemOpts{}, false, cuts[i].err, a_out + cuts[i].written);
                if (!verdict.empty()) verdict = "cut " + std::to_string(i) + ": " + verdict;
            }
            su.report("mem-big-gaps", verdict, "gap of 3.5 MiB and tail of 1.7 MiB: complete and cut in 10 places");
        }
    }
    if (su.want("mem-huge-gap")) {
        const PChunk& sc = smallest.chunks[0];
        const std::string prefix = smallest.chunk(0).substr(0, sc.gaps_at);
        const std::string s0 = smallest.stream_out(0, 0);
        const size_t MiB = size_t(1) << 20;
        const size_t huge = (size_t(256) << 20) + 5;   // above the buffering limit of one gap: copied through
        std::string gap = pattern(huge, 3);
        const std::string tail = pattern(1000, 4);
        std::string in = hdr + five.chunk(0) + prefix + le32(uint32_t(gap.size()));
        const size_t gap_at = in.size();
        in += gap + le32(uint32_t(tail.size())) + tail + end;
        const std::string a_out = five.out_of(0);
        MemOpts o;
        o.keep = false;
        std::string verdict = check_parts(in, o, true, "",
                                          {{a_out.data(), a_out.size()}, {gap.data(), gap.size()}, {s0.data(), s0.size()},
                                           {tail.data(), tail.size()}}, true);
        if (verdict.empty()) {
            in.resize(gap_at + 100 * MiB + MiB / 2);   // cut inside the gap
            verdict = check_parts(in, o, false, "truncated input in gap",
                                  {{a_out.data(), a_out.size()}, {gap.data(), 100 * MiB}}, true);
        }
        su.report("mem-huge-gap", verdict, "a 256 MiB + 5 gap, complete and cut at 100.5 MiB (1 and 4 threads)");
    }
    // 10. later chunks are read and restored while earlier streams are still being restored (not with a forced tiny budget)
#ifdef ARCTHAW_XTOOL_BINK_BUDGET_BYTES
#if ARCTHAW_XTOOL_BINK_BUDGET_BYTES < 100000
    // with a budget below the charge of one stream there is no read-ahead: a chunk is read only once the output queue is empty
    if (su.want("mem-budget-gate")) {
        std::string verdict, expect;
        std::vector<const PCase*> six(6, &smallest);
        const std::string in = build(six, &expect);
        const size_t third_chunk = hdr.size() + 2 * smallest.chunks[0].in_len;
        for (unsigned threads : {1u, 4u}) {
            MemOpts o;
            o.threads = threads;
            MemResult r = run_mem(in, o);
            if (!r.ok || r.written != expect) verdict = std::to_string(threads) + "T: decode failed or wrong output";
            else if (r.pos_first_write >= third_chunk)
                verdict = std::to_string(threads) + "T: " + std::to_string(r.pos_first_write) +
                          " input bytes were read when the first output was written: reading ahead past the budget";
            if (!verdict.empty()) break;
        }
        su.report("mem-budget-gate", verdict, "no read-ahead beyond the next chunk with a tiny budget");
    }
#endif
#else
    if (su.want("mem-read-ahead")) {
        std::string verdict;
        std::string expect;
        std::vector<const PCase*> six(6, &smallest);
        const std::string in = build(six, &expect);
        const size_t third_chunk = hdr.size() + 2 * smallest.chunks[0].in_len;
        g_decode_delay_ms = 40;
        for (unsigned threads : {1u, 4u}) {
            g_decodes_max = 0;
            MemOpts o;
            o.threads = threads;
            MemResult r = run_mem(in, o);
            if (!r.ok || r.written != expect) verdict = std::to_string(threads) + "T: decode failed or wrong output";
            else if (r.pos_first_write < third_chunk)
                verdict = std::to_string(threads) + "T: only " + std::to_string(r.pos_first_write) +
                          " input bytes were read when the first output was written (the third chunk starts at " +
                          std::to_string(third_chunk) + ")";
            else if (threads > 1 && g_decodes_max.load() < 2)
                verdict = std::to_string(threads) + "T: streams of different chunks were never restored at the same time";
            if (!verdict.empty()) break;
        }
        g_decode_delay_ms = 0;
        su.report("mem-read-ahead", verdict, "6 one-stream chunks, 40 ms per stream: read ahead, overlapping restorations");
    }
#endif
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4) {
        std::fprintf(stderr, "usage: %s <cases dir> <stand-in manifest .tsv> [name filter]\n", argv[0]);
        return 2;
    }
    {
        std::string e;
        if (!load_manifest(argv[2], &e)) {
            std::fprintf(stderr, "%s\n", e.c_str());
            return 2;
        }
    }
    const std::string filter = argc == 4 ? argv[3] : "";
    std::vector<std::string> names;
    for (auto& e : fs::directory_iterator(argv[1]))
        if (e.path().extension() == ".in") names.push_back(e.path().stem().string());
    std::sort(names.begin(), names.end());

    int pass = 0, fail = 0;
    double total_secs = 0;
    for (auto& name : names) {
        if (!filter.empty() && name.find(filter) == std::string::npos) continue;
        const fs::path dir(argv[1]);
        const fs::path inp = dir / (name + ".in"), outp = dir / (name + ".out");
        const bool must_fail = starts_with(name, "err-") || starts_with(name, "unsup-");

        uint64_t want_size = 0;
        if (!must_fail) {
            std::error_code ec;
            want_size = fs::file_size(outp, ec);
            if (ec) {
                std::printf("FAIL %s (no readable expected output file)\n", name.c_str());
                fail++;
                continue;
            }
        }

        RunResult res[kNCfg];
        bool bad_setup = false;
        for (int k = 0; k < kNCfg && !bad_setup; k++) {
            File in(inp);
            if (!in.f) {
                bad_setup = true;
                break;
            }
            if (must_fail) {
                res[k] = run(in.f, nullptr, kCfg[k]);
            } else {
                File want(outp);
                if (!want.f) {
                    bad_setup = true;
                    break;
                }
                res[k] = run(in.f, want.f, kCfg[k]);
            }
            total_secs += res[k].secs;
        }
        if (bad_setup) {
            std::printf("FAIL %s (cannot read input or expected output)\n", name.c_str());
            fail++;
            continue;
        }

        std::string verdict;   // empty = pass
        if (must_fail) {
            for (int k = 0; k < kNCfg && verdict.empty(); k++)
                if (res[k].ok) verdict = "expected failure, decoded OK with " + std::to_string(kCfg[k]) + " thread(s)";
            for (int k = 1; k < kNCfg && verdict.empty(); k++)
                if (res[0].err != res[k].err || res[0].produced != res[k].produced || res[0].hash != res[k].hash)
                    verdict = "result depends on the thread count: [" + res[0].err + "] after " +
                              std::to_string(res[0].produced) + " bytes vs [" + res[k].err + "] after " +
                              std::to_string(res[k].produced) + " bytes (" + std::to_string(kCfg[k]) + " threads)";
        } else {
            for (int k = 0; k < kNCfg && verdict.empty(); k++) {
                const RunResult& r = res[k];
                const std::string tag = std::to_string(kCfg[k]) + "T: ";
                if (r.mismatch)
                    verdict = tag + "output mismatch at offset " + std::to_string(r.mismatch_at);
                else if (!r.ok)
                    verdict = tag + r.err + "; produced " + std::to_string(r.produced) + " of " + std::to_string(want_size);
                else if (r.produced != want_size)
                    verdict = tag + "produced " + std::to_string(r.produced) + " bytes, want " + std::to_string(want_size);
                else if (!r.drained)
                    verdict = tag + "decoded OK but input not drained to its end";
            }
        }

        if (!verdict.empty()) {
            std::printf("FAIL %s (%s)\n", name.c_str(), verdict.c_str());
            fail++;
        } else if (must_fail) {
            std::printf("PASS %s (rejected after %llu bytes: %s)\n", name.c_str(), (unsigned long long)res[0].produced,
                        res[0].err.c_str());
            pass++;
        } else {
            std::printf("PASS %s (%llu bytes; %uT %.2fs %.0f MB/s; %uT %.2fs %.0f MB/s)\n", name.c_str(),
                        (unsigned long long)res[0].produced, kCfg[0], res[0].secs,
                        res[0].secs > 0 ? res[0].produced / res[0].secs / 1e6 : 0.0, kCfg[2], res[2].secs,
                        res[2].secs > 0 ? res[2].produced / res[2].secs / 1e6 : 0.0);
            pass++;
        }
        std::fflush(stdout);
    }
    {
        Suite su;
        su.filter = filter;
        run_mem_tests(argv[1], su);
        pass += su.pass;
        fail += su.fail;
    }
    std::printf("%d passed, %d failed (decode time %.2fs)\n", pass, fail, total_secs);
    if (pass + fail == 0) { std::fprintf(stderr, "no test cases ran (wrong directory or filter?)\n"); return 1; }
#ifdef __unix__
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) std::printf("peak RSS: %.1f MB\n", ru.ru_maxrss / 1024.0);
#endif
    return fail ? 1 : 0;
}
