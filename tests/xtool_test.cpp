// Usage: xtool_test <cases dir> [name filter substring]
//   NAME.in + NAME.out         : decode must succeed, the output must equal NAME.out and the input must be fully
//                                consumed (the decoder drains whatever follows the end marker)
//   err-*.in, unsup-*.in       : decode must fail (no expected output)
// Inputs are streamed and outputs are compared in chunks (cases can be tens of MB).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef __unix__
#include <sys/resource.h>
#endif

#include "../src/codecs/xtool.h"

namespace fs = std::filesystem;

namespace {

struct File {
    FILE* f = nullptr;
    explicit File(const fs::path& p) { f = std::fopen(p.string().c_str(), "rb"); if (f) setvbuf(f, nullptr, _IOFBF, 1 << 20); }
    ~File() { if (f) std::fclose(f); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};

struct RunResult {
    bool ok = false;
    std::string err;
    uint64_t produced = 0;
    bool mismatch = false;
    uint64_t mismatch_at = 0;
    bool drained = true;   // after a successful decode: the input is at its end
    double secs = 0;
};

// Decodes `in`; if `want` is non-null the output is compared against it chunk by chunk.
RunResult run(FILE* in, FILE* want) {
    RunResult r;
    std::vector<uint8_t> cmp;
    auto t0 = std::chrono::steady_clock::now();
    r.ok = arcthaw::xtool_decode(
        [&](void* b, size_t n) { return std::fread(b, 1, n, in); },
        [&](const void* b, size_t n) {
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
        &r.err);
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

}  // namespace

int main(int argc, char** argv) {
    {   // the preflate library can use tens of GB on a corrupted correction stream: cap the address space
        struct rlimit rl{rlim_t(8) << 30, rlim_t(8) << 30};
        ::setrlimit(RLIMIT_AS, &rl);
    }
    if (argc < 2 || argc > 3) { std::fprintf(stderr, "usage: %s <cases dir> [name filter]\n", argv[0]); return 2; }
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
        File in(inp);
        if (!in.f) { std::printf("FAIL %s (cannot read input)\n", name.c_str()); fail++; continue; }

        if (starts_with(name, "err-") || starts_with(name, "unsup-")) {
            RunResult r = run(in.f, nullptr);
            if (!r.ok) { std::printf("PASS %s (rejected: %s)\n", name.c_str(), r.err.c_str()); pass++; }
            else { std::printf("FAIL %s (expected failure, decoded OK)\n", name.c_str()); fail++; }
            continue;
        }
        if (!fs::exists(outp)) { std::printf("FAIL %s (no expected output file)\n", name.c_str()); fail++; continue; }
        File want(outp);
        uint64_t want_size = 0;
        if (!want.f || !file_size(outp, &want_size)) { std::printf("FAIL %s (cannot read expected output)\n", name.c_str()); fail++; continue; }

        RunResult r = run(in.f, want.f);
        const double mbps = r.secs > 0 ? r.produced / r.secs / 1e6 : 0.0;
        if (r.mismatch) {
            std::printf("FAIL %s (output mismatch at offset %llu)\n", name.c_str(), (unsigned long long)r.mismatch_at);
            fail++;
        } else if (!r.ok) {
            std::printf("FAIL %s (%s; produced %llu of %llu bytes)\n", name.c_str(), r.err.c_str(),
                        (unsigned long long)r.produced, (unsigned long long)want_size);
            fail++;
        } else if (r.produced != want_size) {
            std::printf("FAIL %s (produced %llu bytes, want %llu)\n", name.c_str(), (unsigned long long)r.produced, (unsigned long long)want_size);
            fail++;
        } else if (!r.drained) {
            std::printf("FAIL %s (decoded OK but input not drained to its end)\n", name.c_str());
            fail++;
        } else {
            std::printf("PASS %s (%llu bytes, %.1f MB/s)\n", name.c_str(), (unsigned long long)r.produced, mbps);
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
