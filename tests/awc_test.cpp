// Usage: awc_test <cases dir> [name filter substring]
//   NAME.in + NAME.out         : decode must succeed, the output must equal NAME.out and the input must be fully
//                                consumed
//   err-*.in, unsup-*.in       : decode must fail (no expected output)
// Every case is decoded twice, with 1 worker thread and with 4, each time with a fresh scratch directory under the system
// temp dir, and both runs must give identical results (success, number of bytes produced, checksum of what was written,
// error message). After every decode the scratch directory must be empty again and no child process may be left over
// (the decoder runs its Opus decodes in child processes). Inputs are streamed and outputs are compared in chunks (cases
// can be hundreds of MB).
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../src/codecs/awc.h"
#include "../src/codecs/awc_crc32c.h"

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
    uint32_t out_crc = 0;   // CRC-32C of everything written (also for failing cases: the written prefix must not depend on the thread count)
    bool mismatch = false;
    uint64_t mismatch_at = 0;
    bool drained = true;    // after a successful decode: the input is at its end
    bool scratch_clean = true;
    bool children_gone = true;
    double secs = 0;
};

// A fresh, private scratch directory under the system temp dir.
std::string make_scratch() {
    std::error_code ec;
    fs::path base = fs::temp_directory_path(ec);
    if (ec) base = "/tmp";
    std::string tmpl = (base / "awc_test_XXXXXX").string();
    std::vector<char> b(tmpl.begin(), tmpl.end());
    b.push_back('\0');
    if (!mkdtemp(b.data())) return "";
    return std::string(b.data());
}

// Decodes `in`; if `want` is non-null the output is compared against it chunk by chunk.
RunResult run(FILE* in, FILE* want, unsigned threads) {
    RunResult r;
    std::vector<uint8_t> cmp;
    const std::string scratch = make_scratch();
    if (scratch.empty()) {
        r.err = "cannot create a scratch directory";
        return r;
    }
    auto t0 = std::chrono::steady_clock::now();
    r.ok = arcthaw::awc_decode(
        [&](void* b, size_t n) { return std::fread(b, 1, n, in); },
        [&](const void* b, size_t n) {
            r.out_crc = arcthaw::awc_crc32c(r.out_crc, b, n);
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
        &r.err, scratch, threads);
    r.secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (r.ok) {
        unsigned char probe;
        r.drained = std::fread(&probe, 1, 1, in) == 0;
    }
    std::error_code ec;
    r.scratch_clean = fs::is_empty(scratch, ec) && !ec;
    fs::remove_all(scratch, ec);
    // No child process may remain (not even a zombie): the test process has no other children.
    int st;
    errno = 0;
    pid_t w = ::waitpid(-1, &st, WNOHANG);
    r.children_gone = (w == -1 && errno == ECHILD);
    return r;
}

bool file_size(const fs::path& p, uint64_t* sz) {
    std::error_code ec;
    *sz = fs::file_size(p, ec);
    return !ec;
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool same(const RunResult& a, const RunResult& b) {
    return a.ok == b.ok && a.produced == b.produced && a.out_crc == b.out_crc && a.mismatch == b.mismatch && a.mismatch_at == b.mismatch_at &&
           a.err == b.err && a.drained == b.drained;
}

constexpr unsigned kThreadCounts[2] = {1, 4};

}  // namespace

int main(int argc, char** argv) {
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

        uint64_t want_size = 0;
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

        if (!res[0].scratch_clean || !res[1].scratch_clean) {
            std::printf("FAIL %s (scratch directory not empty after the decode)\n", name.c_str());
            fail++;
            continue;
        }
        if (!res[0].children_gone || !res[1].children_gone) {
            std::printf("FAIL %s (a child process was left behind)\n", name.c_str());
            fail++;
            continue;
        }
        if (!same(res[0], res[1])) {
            std::printf("FAIL %s (1 and 4 threads differ: ok %d/%d, produced %llu/%llu, err '%s' / '%s')\n", name.c_str(), res[0].ok, res[1].ok,
                        (unsigned long long)res[0].produced, (unsigned long long)res[1].produced, res[0].err.c_str(), res[1].err.c_str());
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
            std::printf("FAIL %s (%s; produced %llu of %llu bytes)\n", name.c_str(), r.err.c_str(), (unsigned long long)r.produced,
                        (unsigned long long)want_size);
            fail++;
        } else if (r.produced != want_size) {
            std::printf("FAIL %s (produced %llu bytes, want %llu)\n", name.c_str(), (unsigned long long)r.produced, (unsigned long long)want_size);
            fail++;
        } else if (!r.drained) {
            std::printf("FAIL %s (decoded OK but input not drained to its end)\n", name.c_str());
            fail++;
        } else {
            const double m1 = res[0].secs > 0 ? r.produced / res[0].secs / 1e6 : 0.0;
            const double m4 = res[1].secs > 0 ? r.produced / res[1].secs / 1e6 : 0.0;
            std::printf("PASS %s (%llu bytes; 1 thread %.3f s %.1f MB/s, 4 threads %.3f s %.1f MB/s)\n", name.c_str(), (unsigned long long)r.produced,
                        res[0].secs, m1, res[1].secs, m4);
            pass++;
        }
        std::fflush(stdout);
    }
    std::printf("%d passed, %d failed\n", pass, fail);
    if (pass + fail == 0) { std::fprintf(stderr, "no test cases ran (wrong directory or filter?)\n"); return 1; }
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) std::printf("peak RSS: %.1f MB", ru.ru_maxrss / 1024.0);
    // Children (the Opus worker processes) are reaped by the decoder; this is the largest single one, not a sum.
    if (getrusage(RUSAGE_CHILDREN, &ru) == 0) std::printf(" (largest worker process: %.1f MB)", ru.ru_maxrss / 1024.0);
    std::printf("\n");
    return fail ? 1 : 0;
}
