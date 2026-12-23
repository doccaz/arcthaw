// Usage: magic2_test <cases dir> [name filter substring]
//   NAME.in + NAME.out : decode must succeed, the output must equal NAME.out and the input must be fully consumed
//   err-*.in           : decode must fail. Everything written before the failure must be the expected prefix:
//                        the whole output of arc01-s309 for the two cases whose only fault is after the segment
//                        (err-trailing-byte, err-no-terminator), nothing for all the others
//   multi-*            : composite streams built in memory from several cases (see below)
//   api-*              : direct tests of magic2_decode_segment
// Every stream case is decoded twice, with 1 worker thread and with 4, and both runs must give identical results
// (success, number of bytes produced, hash of the written bytes, error message). Inputs are streamed and outputs are
// compared in chunks (cases are 512 MiB). Prints PASS/FAIL per case, "N passed, M failed" and the peak RSS.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef __unix__
#include <sys/resource.h>
#endif

#include "../src/codecs/magic2.h"

namespace fs = std::filesystem;

namespace {

constexpr size_t kCmpChunk = size_t(4) << 20;

// ---------------------------------------------------------------------------------------------------------------
// input sources: a sequence of pieces (bytes in memory or a range of a file)
// ---------------------------------------------------------------------------------------------------------------
struct Piece {
    std::vector<uint8_t> mem;   // used when path is empty
    fs::path path;
    uint64_t off = 0, len = 0;
};

class Source {
public:
    explicit Source(const std::vector<Piece>& p) : pieces_(p) {}
    ~Source() { close(); }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    size_t read(void* dst, size_t n) {
        uint8_t* d = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < n && idx_ < pieces_.size()) {
            const Piece& pc = pieces_[idx_];
            const uint64_t len = pc.path.empty() ? pc.mem.size() : pc.len;
            if (done_ >= len) {
                close();
                idx_++;
                done_ = 0;
                continue;
            }
            const size_t want = size_t(std::min<uint64_t>(n - got, len - done_));
            size_t k = 0;
            if (pc.path.empty()) {
                std::memcpy(d + got, pc.mem.data() + done_, want);
                k = want;
            } else {
                if (!f_) {
                    f_ = std::fopen(pc.path.string().c_str(), "rb");
                    if (!f_) return got;
                    setvbuf(f_, nullptr, _IOFBF, 1 << 20);
                    if (std::fseek(f_, long(pc.off), SEEK_SET) != 0) return got;
                }
                k = std::fread(d + got, 1, want, f_);
                if (k == 0) return got;   // file shorter than announced
            }
            got += k;
            done_ += k;
        }
        return got;
    }
    // true if no byte is left
    bool at_end() {
        uint8_t b;
        return read(&b, 1) == 0;
    }

private:
    void close() {
        if (f_) std::fclose(f_);
        f_ = nullptr;
    }
    const std::vector<Piece>& pieces_;
    size_t idx_ = 0;
    uint64_t done_ = 0;
    FILE* f_ = nullptr;
};

// expected output: a sequence of files compared incrementally
class Expected {
public:
    explicit Expected(const std::vector<fs::path>& files) : files_(files), buf_(kCmpChunk) {}
    ~Expected() {
        if (f_) std::fclose(f_);
    }
    Expected(const Expected&) = delete;
    Expected& operator=(const Expected&) = delete;
    // Compares `n` written bytes with the expectation; returns the offset of the first difference or -1.
    int64_t compare(const uint8_t* data, size_t n, uint64_t base) {
        size_t off = 0;
        while (off < n) {
            if (!f_) {
                if (idx_ >= files_.size()) return int64_t(base + off);   // more data than expected
                f_ = std::fopen(files_[idx_].string().c_str(), "rb");
                if (!f_) return int64_t(base + off);
                setvbuf(f_, nullptr, _IOFBF, 1 << 20);
            }
            const size_t want = std::min(n - off, buf_.size());
            const size_t got = std::fread(buf_.data(), 1, want, f_);
            if (got == 0) {   // this file is exhausted: the next one continues
                std::fclose(f_);
                f_ = nullptr;
                idx_++;
                continue;
            }
            if (std::memcmp(buf_.data(), data + off, got) != 0) {
                size_t i = 0;
                while (buf_[i] == data[off + i]) i++;
                return int64_t(base + off + i);
            }
            off += got;
        }
        return -1;
    }
    // true if every expected byte has been seen
    bool complete() {
        if (f_) {
            uint8_t b;
            if (std::fread(&b, 1, 1, f_) != 0) return false;
            std::fclose(f_);
            f_ = nullptr;
            idx_++;
        }
        for (; idx_ < files_.size(); idx_++) {
            std::error_code ec;
            if (fs::file_size(files_[idx_], ec) != 0 || ec) return false;
        }
        return true;
    }

private:
    const std::vector<fs::path>& files_;
    std::vector<uint8_t> buf_;
    size_t idx_ = 0;
    FILE* f_ = nullptr;
};

struct RunResult {
    bool ok = false;
    std::string err;
    uint64_t produced = 0;
    uint64_t hash = 0;
    bool mismatch = false;
    uint64_t mismatch_at = 0;
    bool incomplete = false;   // success, but less output than expected
    bool drained = true;       // success: the input is at its end
    double secs = 0;
};

uint64_t hash_update(uint64_t h, const uint8_t* p, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

RunResult run_stream(const std::vector<Piece>& pieces, const std::vector<fs::path>& expect, unsigned threads) {
    RunResult r;
    Source src(pieces);
    Expected exp(expect);
    r.hash = 0xCBF29CE484222325ull;
    const auto t0 = std::chrono::steady_clock::now();
    r.ok = arcthaw::magic2_decode(
        [&](void* b, size_t n) { return src.read(b, n); },
        [&](const void* b, size_t n) {
            const uint8_t* p = static_cast<const uint8_t*>(b);
            for (size_t off = 0; off < n; off += kCmpChunk) {
                const size_t k = std::min(kCmpChunk, n - off);
                const int64_t d = exp.compare(p + off, k, r.produced);
                if (d >= 0) {
                    r.mismatch = true;
                    r.mismatch_at = uint64_t(d);
                    return false;
                }
                r.hash = hash_update(r.hash, p + off, k);
                r.produced += k;
            }
            return true;
        },
        &r.err, threads);
    r.secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (r.ok) {
        r.drained = src.at_end();
        r.incomplete = !exp.complete();
    }
    return r;
}

bool same(const RunResult& a, const RunResult& b) {
    return a.ok == b.ok && a.produced == b.produced && a.hash == b.hash && a.mismatch == b.mismatch &&
           a.mismatch_at == b.mismatch_at && a.err == b.err && a.drained == b.drained && a.incomplete == b.incomplete;
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool file_size(const fs::path& p, uint64_t* sz) {
    std::error_code ec;
    *sz = fs::file_size(p, ec);
    return !ec;
}

Piece file_piece(const fs::path& p, uint64_t off, uint64_t len) {
    Piece pc;
    pc.path = p;
    pc.off = off;
    pc.len = len;
    return pc;
}
Piece mem_piece(std::vector<uint8_t> v) {
    Piece pc;
    pc.mem = std::move(v);
    return pc;
}

int g_pass = 0, g_fail = 0;

// A case: input pieces, expected written bytes, and whether the decode must succeed.
struct Case {
    std::string name;
    std::vector<Piece> in;
    std::vector<fs::path> expect;
    bool must_succeed = true;
};

void run_case(const Case& c) {
    const unsigned counts[2] = {1, 4};
    RunResult res[2];
    for (int i = 0; i < 2; i++) res[i] = run_stream(c.in, c.expect, counts[i]);
    const char* name = c.name.c_str();
    if (!same(res[0], res[1])) {
        std::printf("FAIL %s (1 and 4 threads differ: ok %d/%d, produced %llu/%llu, err '%s' / '%s')\n", name, res[0].ok,
                    res[1].ok, (unsigned long long)res[0].produced, (unsigned long long)res[1].produced,
                    res[0].err.c_str(), res[1].err.c_str());
        g_fail++;
        return;
    }
    const RunResult& r = res[0];
    if (!c.must_succeed) {
        if (r.ok) {
            std::printf("FAIL %s (expected failure, decoded OK)\n", name);
            g_fail++;
        } else if (r.mismatch) {
            std::printf("FAIL %s (rejected '%s', but the written prefix differs from the expectation at offset %llu)\n",
                        name, r.err.c_str(), (unsigned long long)r.mismatch_at);
            g_fail++;
        } else {
            // everything expected must have been written before the failure
            uint64_t want = 0;
            for (const auto& p : c.expect) {
                uint64_t s = 0;
                file_size(p, &s);
                want += s;
            }
            if (r.produced != want) {
                std::printf("FAIL %s (rejected '%s', wrote %llu bytes before the failure, expected %llu)\n", name,
                            r.err.c_str(), (unsigned long long)r.produced, (unsigned long long)want);
                g_fail++;
            } else {
                std::printf("PASS %s (rejected: %s; %llu bytes written before the failure; %.3f s / %.3f s)\n", name,
                            r.err.c_str(), (unsigned long long)r.produced, res[0].secs, res[1].secs);
                g_pass++;
            }
        }
        return;
    }
    if (r.mismatch) {
        std::printf("FAIL %s (output mismatch at offset %llu)\n", name, (unsigned long long)r.mismatch_at);
        g_fail++;
    } else if (!r.ok) {
        std::printf("FAIL %s (%s; produced %llu bytes)\n", name, r.err.c_str(), (unsigned long long)r.produced);
        g_fail++;
    } else if (r.incomplete) {
        std::printf("FAIL %s (produced only %llu bytes)\n", name, (unsigned long long)r.produced);
        g_fail++;
    } else if (!r.drained) {
        std::printf("FAIL %s (decoded OK but input not drained to its end)\n", name);
        g_fail++;
    } else {
        const double m1 = res[0].secs > 0 ? double(r.produced) / res[0].secs / 1e6 : 0.0;
        const double m4 = res[1].secs > 0 ? double(r.produced) / res[1].secs / 1e6 : 0.0;
        std::printf("PASS %s (%llu bytes; 1 thread %.3f s %.1f MB/s, 4 threads %.3f s %.1f MB/s)\n", name,
                    (unsigned long long)r.produced, res[0].secs, m1, res[1].secs, m4);
        g_pass++;
    }
    std::fflush(stdout);
}

// ---------------------------------------------------------------------------------------------------------------
// composite streams (spec section 14): header of the first member, then for every member the bytes [11, size - 4)
// of its .in file (its segment pair), then a zero terminator
// ---------------------------------------------------------------------------------------------------------------
struct Member {
    const char* in_name;   // NAME of NAME.in providing the segment pair
    const char* out_name;  // NAME of the expected NAME.out, or nullptr (none / failing member)
    int64_t pair_bytes;    // -1: the whole pair, otherwise only this many bytes of it
};
struct Composite {
    const char* name;
    std::vector<Member> members;
    bool terminator;
    bool must_succeed;
};

bool build_composite(const fs::path& dir, const Composite& comp, Case* out) {
    out->name = comp.name;
    out->must_succeed = comp.must_succeed;
    bool first = true;
    for (const Member& m : comp.members) {
        const fs::path in = dir / (std::string(m.in_name) + ".in");
        uint64_t sz = 0;
        if (!file_size(in, &sz) || sz < 15) return false;
        if (first) {
            FILE* f = std::fopen(in.string().c_str(), "rb");
            if (!f) return false;
            std::vector<uint8_t> h(11);
            const size_t got = std::fread(h.data(), 1, 11, f);
            std::fclose(f);
            if (got != 11) return false;
            out->in.push_back(mem_piece(std::move(h)));
            first = false;
        }
        const uint64_t pair = sz - 11 - 4;
        out->in.push_back(file_piece(in, 11, m.pair_bytes < 0 ? pair : uint64_t(m.pair_bytes)));
        if (m.out_name) {
            const fs::path o = dir / (std::string(m.out_name) + ".out");
            uint64_t os = 0;
            if (!file_size(o, &os)) return false;
            out->expect.push_back(o);
        }
    }
    if (comp.terminator) out->in.push_back(mem_piece(std::vector<uint8_t>(4, 0)));
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// direct tests of magic2_decode_segment on one stand-alone vector
// ---------------------------------------------------------------------------------------------------------------
bool load_file(const fs::path& p, std::vector<uint8_t>* v) {
    FILE* f = std::fopen(p.string().c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    v->resize(size_t(n));
    const size_t got = n ? std::fread(v->data(), 1, size_t(n), f) : 0;
    std::fclose(f);
    return got == size_t(n);
}

void run_api_case(const fs::path& dir, const std::string& name, const std::string& filter) {
    const std::string tname = "api-segment-" + name;
    if (!filter.empty() && tname.find(filter) == std::string::npos) return;
    std::vector<uint8_t> in, want;
    if (!load_file(dir / (name + ".in"), &in) || !load_file(dir / (name + ".out"), &want) || in.size() < 15 + 4 + 4) {
        std::printf("SKIP %s (vector not available)\n", tname.c_str());
        return;
    }
    const uint8_t* h = in.data();
    const uint32_t lenA = uint32_t(h[11]) | uint32_t(h[12]) << 8 | uint32_t(h[13]) << 16 | uint32_t(h[14]) << 24;
    const uint8_t* A = h + 15;
    const uint8_t* pb = A + lenA;
    const uint32_t lenB = uint32_t(pb[0]) | uint32_t(pb[1]) << 8 | uint32_t(pb[2]) << 16 | uint32_t(pb[3]) << 24;
    const uint8_t* B = pb + 4;
    std::string err;
    size_t out_len = 0;
    bool ok = true;
    std::string why;
    // too small a capacity must fail
    {
        std::vector<uint8_t> small(want.size() - 1);
        if (arcthaw::magic2_decode_segment(A, lenA, B, lenB, h, small.data(), small.size(), &out_len, &err)) {
            ok = false;
            why = "decode with a too small out_cap succeeded";
        }
    }
    if (ok) {
        std::vector<uint8_t> out(want.size());
        if (!arcthaw::magic2_decode_segment(A, lenA, B, lenB, h, out.data(), out.size(), &out_len, &err)) {
            ok = false;
            why = "decode failed: " + err;
        } else if (out_len != want.size() || std::memcmp(out.data(), want.data(), want.size()) != 0) {
            ok = false;
            why = "output differs";
        }
    }
    if (ok) {   // a corrupted block B must fail
        std::vector<uint8_t> bad(B, B + lenB);
        bad[bad.size() / 2] ^= 0x40;
        std::vector<uint8_t> out(want.size());
        if (arcthaw::magic2_decode_segment(A, lenA, bad.data(), bad.size(), h, out.data(), out.size(), &out_len, &err)) {
            ok = false;
            why = "corrupted block B decoded OK";
        }
    }
    if (ok) {
        std::printf("PASS %s\n", tname.c_str());
        g_pass++;
    } else {
        std::printf("FAIL %s (%s)\n", tname.c_str(), why.c_str());
        g_fail++;
    }
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3) {
        std::fprintf(stderr, "usage: %s <cases dir> [name filter]\n", argv[0]);
        return 2;
    }
    const std::string filter = argc == 3 ? argv[2] : "";
    const fs::path dir(argv[1]);
    std::vector<std::string> names;
    for (auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".in") names.push_back(e.path().stem().string());
    std::sort(names.begin(), names.end());

    for (auto& name : names) {
        if (!filter.empty() && name.find(filter) == std::string::npos) continue;
        const fs::path inp = dir / (name + ".in"), outp = dir / (name + ".out");
        const bool expect_fail = starts_with(name, "err-");
        Case c;
        c.name = name;
        uint64_t in_size = 0;
        if (!file_size(inp, &in_size)) {
            std::printf("FAIL %s (cannot read input)\n", name.c_str());
            g_fail++;
            continue;
        }
        c.in.push_back(file_piece(inp, 0, in_size));
        c.must_succeed = !expect_fail;
        if (expect_fail) {
            // the two cases whose segment is intact write it completely before the framing error is seen
            if (name == "err-trailing-byte" || name == "err-no-terminator") {
                const fs::path base = dir / "arc01-s309.out";
                if (fs::exists(base)) c.expect.push_back(base);
            }
        } else {
            uint64_t os = 0;
            if (!fs::exists(outp) || !file_size(outp, &os)) {
                std::printf("FAIL %s (no expected output file)\n", name.c_str());
                g_fail++;
                continue;
            }
            c.expect.push_back(outp);
        }
        run_case(c);
    }

    const std::vector<Composite> composites = {
        {"multi-arc01-3", {{"arc01-s016", "arc01-s016", -1}, {"arc01-s309", "arc01-s309", -1}, {"arc01-s040", "arc01-s040", -1}}, true, true},
        {"multi-arc02-short-last", {{"arc02-s229", "arc02-s229", -1}, {"arc02-s239", "arc02-s239", -1}}, true, true},
        {"multi-arc02-short-first", {{"arc02-s239", "arc02-s239", -1}, {"arc02-s229", nullptr, -1}}, true, false},
        {"multi-ok-then-corrupt", {{"arc01-s016", "arc01-s016", -1}, {"err-corrupt-B", nullptr, -1}}, true, false},
        {"multi-ok-then-trunc", {{"arc01-s016", "arc01-s016", -1}, {"arc01-s309", nullptr, 1000}}, false, false},
    };
    for (const Composite& comp : composites) {
        if (!filter.empty() && std::string(comp.name).find(filter) == std::string::npos) continue;
        Case c;
        if (!build_composite(dir, comp, &c)) {
            std::printf("SKIP %s (member vectors not available)\n", comp.name);
            continue;
        }
        run_case(c);
    }

    run_api_case(dir, "arc02-s239", filter);

    std::printf("%d passed, %d failed\n", g_pass, g_fail);

    if (g_pass + g_fail == 0) { std::fprintf(stderr, "no test cases ran (wrong directory or filter?)\n"); return 1; }
#ifdef __unix__
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) std::printf("peak RSS: %.1f MB\n", double(ru.ru_maxrss) / 1024.0);
#endif
    return g_fail ? 1 : 0;
}
