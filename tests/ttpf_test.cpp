// Usage: ttpf_test <cases dir> [name filter substring]
//   NAME.in + NAME.out         : decode must succeed, the output must equal NAME.out and the input must be fully
//                                consumed
//   err-*.in, unsup-*.in       : decode must fail (no expected output)
// Every case is decoded twice, with 1 worker thread and with 4, and both runs must give identical results (success,
// number of bytes produced, CRC of the bytes produced, error message). Inputs are streamed and outputs are compared in
// chunks (cases can be tens of MB). The address space is capped at 8 GiB at start to catch runaway allocations.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <zlib.h>

#ifdef __unix__
#include <sys/resource.h>
#endif

#include "../src/codecs/ttpf.h"

namespace fs = std::filesystem;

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
    uint32_t out_crc = 0;   // CRC-32 of everything written (also for failing cases: the written prefix must not depend on the thread count)
    bool mismatch = false;
    uint64_t mismatch_at = 0;
    bool drained = true;   // after a successful decode: the input is at its end
    double secs = 0;
};

// Decodes `in`; if `want` is non-null the output is compared against it chunk by chunk.
RunResult run(FILE* in, FILE* want, unsigned threads) {
    RunResult r;
    std::vector<uint8_t> cmp;
    auto t0 = std::chrono::steady_clock::now();
    r.ok = arcthaw::ttpf_decode(
        [&](void* b, size_t n) { return std::fread(b, 1, n, in); },
        [&](const void* b, size_t n) {
            r.out_crc = uint32_t(crc32(r.out_crc, static_cast<const Bytef*>(b), uInt(n)));
            if (want) {
                if (cmp.size() < n) cmp.resize(n);
                size_t got = std::fread(cmp.data(), 1, n, want);
                if (got != n || std::memcmp(cmp.data(), b, n) != 0) {
                    r.mismatch = true;
                    size_t i = 0;
                    const uint8_t* p = static_cast<const uint8_t*>(b);
                    while (i < got && cmp[i] == p[i]) i++;
                    r.mismatch_at = r.produced + i;
                    return false;
                }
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

bool file_size(const fs::path& p, uint64_t* sz) {
    std::error_code ec;
    *sz = fs::file_size(p, ec);
    return !ec;
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool same(const RunResult& a, const RunResult& b) {
    return a.ok == b.ok && a.produced == b.produced && a.out_crc == b.out_crc && a.mismatch == b.mismatch &&
           a.mismatch_at == b.mismatch_at && a.err == b.err && a.drained == b.drained;
}

constexpr unsigned kThreadCounts[2] = {1, 4};

}  // namespace

int main(int argc, char** argv) {
#ifdef __unix__
    {   // cap the address space
        struct rlimit rl{rlim_t(8) << 30, rlim_t(8) << 30};
        ::setrlimit(RLIMIT_AS, &rl);
    }
#endif
    if (argc < 2 || argc > 3) {
        std::fprintf(stderr, "usage: %s <cases dir> [name filter]\n", argv[0]);
        return 2;
    }
    const std::string filter = argc == 3 ? argv[2] : "";
    std::vector<std::string> names;
    for (auto& e : fs::directory_iterator(argv[1]))
        if (e.path().extension() == ".in") names.push_back(e.path().stem().string());
    std::sort(names.begin(), names.end());
    int pass = 0, fail = 0;
    for (auto& name : names) {
        if (!filter.empty() && name.find(filter) == std::string::npos) continue;
        fs::path dir(argv[1]);
        fs::path inp = dir / (name + ".in"), outp = dir / (name + ".out");
        const bool expect_fail = starts_with(name, "err-") || starts_with(name, "unsup-");

        uint64_t want_size = 0, in_size = 0;
        if (!file_size(inp, &in_size)) {
            std::printf("FAIL %s (cannot read input)\n", name.c_str());
            fail++;
            continue;
        }
        if (!expect_fail) {
            if (!fs::exists(outp)) {
                std::printf("FAIL %s (no expected output file)\n", name.c_str());
                fail++;
                continue;
            }
            if (!file_size(outp, &want_size)) {
                std::printf("FAIL %s (cannot read expected output)\n", name.c_str());
                fail++;
                continue;
            }
        }

        RunResult res[2];
        bool opened = true;
        for (int i = 0; i < 2 && opened; i++) {
            File in(inp);
            if (!in.f) {
                opened = false;
                break;
            }
            if (expect_fail) {
                res[i] = run(in.f, nullptr, kThreadCounts[i]);
            } else {
                File want(outp);
                if (!want.f) {
                    opened = false;
                    break;
                }
                res[i] = run(in.f, want.f, kThreadCounts[i]);
            }
        }
        if (!opened) {
            std::printf("FAIL %s (cannot read input or expected output)\n", name.c_str());
            fail++;
            continue;
        }

        if (!same(res[0], res[1])) {
            std::printf("FAIL %s (1 and 4 threads differ: ok %d/%d, produced %llu/%llu, err '%s' / '%s')\n", name.c_str(),
                        res[0].ok, res[1].ok, (unsigned long long)res[0].produced, (unsigned long long)res[1].produced,
                        res[0].err.c_str(), res[1].err.c_str());
            fail++;
            continue;
        }
        const RunResult& r = res[0];
        if (expect_fail) {
            if (!r.ok) {
                std::printf("PASS %s (rejected: %s)\n", name.c_str(), r.err.c_str());
                pass++;
            } else {
                std::printf("FAIL %s (expected failure, decoded OK)\n", name.c_str());
                fail++;
            }
            continue;
        }
        if (r.mismatch) {
            std::printf("FAIL %s (output mismatch at offset %llu)\n", name.c_str(), (unsigned long long)r.mismatch_at);
            fail++;
        } else if (!r.ok) {
            std::printf("FAIL %s (%s; produced %llu of %llu bytes)\n", name.c_str(), r.err.c_str(),
                        (unsigned long long)r.produced, (unsigned long long)want_size);
            fail++;
        } else if (r.produced != want_size) {
            std::printf("FAIL %s (produced %llu bytes, want %llu)\n", name.c_str(), (unsigned long long)r.produced,
                        (unsigned long long)want_size);
            fail++;
        } else if (!r.drained) {
            std::printf("FAIL %s (decoded OK but input not drained to its end)\n", name.c_str());
            fail++;
        } else {
            // speeds: output bytes per second (what the stage delivers) and input bytes per second
            const double o1 = res[0].secs > 0 ? r.produced / res[0].secs / 1e6 : 0.0;
            const double o4 = res[1].secs > 0 ? r.produced / res[1].secs / 1e6 : 0.0;
            const double i1 = res[0].secs > 0 ? in_size / res[0].secs / 1e6 : 0.0;
            const double i4 = res[1].secs > 0 ? in_size / res[1].secs / 1e6 : 0.0;
            std::printf("PASS %s (%llu bytes out, %llu in; 1 thread %.3f s %.1f MB/s out %.1f MB/s in, 4 threads %.3f s %.1f MB/s out %.1f MB/s in)\n",
                        name.c_str(), (unsigned long long)r.produced, (unsigned long long)in_size, res[0].secs, o1, i1,
                        res[1].secs, o4, i4);
            pass++;
        }
    }
    std::printf("%d passed, %d failed\n", pass, fail);
    if (pass + fail == 0) { std::fprintf(stderr, "no test cases ran (wrong directory or filter?)\n"); return 1; }
#ifdef __unix__
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) std::printf("peak RSS: %.1f MB\n", ru.ru_maxrss / 1024.0);
#endif
    return fail ? 1 : 0;
}
