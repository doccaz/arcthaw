// Usage: bink_test <cases dir> [name filter substring] [threads]
//   NAME.in + NAME.out         : decode must succeed and the output must equal NAME.out
//   err-*.in                   : decode must fail (no expected output)
//   robust-*.in                : only termination is required (success or failure are both fine)
// Every case is decoded twice: run A is one bink_decode call on the calling thread, run B is several threads calling
// bink_decode on the same input at the same time (each with its own output vector). All results must agree
// (success flag, error message, output bytes). Inputs and outputs (up to ~400 MB) are read fully into memory.
// The number of threads of run B is 4 by default, but 2 for inputs of 64 MiB or more (the largest streams give ~370 MB
// of output per call and take about 20 s each); the optional third argument sets it for every case (0 = skip run B,
// i.e. only one decode per case). An empty name filter ("") selects all cases.
// The address space is capped at 8 GiB (not under AddressSanitizer, which needs a huge virtual range).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef __unix__
#include <sys/resource.h>
#endif

#include "../src/codecs/bink.h"

namespace fs = std::filesystem;

#if defined(__SANITIZE_ADDRESS__)
#define BINK_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define BINK_TEST_ASAN 1
#endif
#endif

namespace {

struct RunResult {
    bool ok = false;
    std::string err;
    std::vector<uint8_t> out;
    double secs = 0;
};

bool read_file(const fs::path& p, std::vector<uint8_t>* data) {
    FILE* f = std::fopen(p.string().c_str(), "rb");
    if (!f) return false;
    std::error_code ec;
    uintmax_t sz = fs::file_size(p, ec);
    if (ec) {
        std::fclose(f);
        return false;
    }
    data->resize(size_t(sz));
    size_t got = sz ? std::fread(data->data(), 1, size_t(sz), f) : 0;
    std::fclose(f);
    return got == size_t(sz);
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

void run_one(const std::vector<uint8_t>& in, RunResult* r) {
    auto t0 = std::chrono::steady_clock::now();
    r->ok = arcthaw::bink_decode(in.data(), in.size(), &r->out, &r->err);
    r->secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

bool same(const RunResult& a, const RunResult& b) {
    return a.ok == b.ok && a.err == b.err && a.out.size() == b.out.size() &&
           (a.out.empty() || std::memcmp(a.out.data(), b.out.data(), a.out.size()) == 0);
}

size_t first_diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    size_t n = std::min(a.size(), b.size()), i = 0;
    while (i < n && a[i] == b[i]) i++;
    return i;
}

}  // namespace

int main(int argc, char** argv) {
#if defined(__unix__) && !defined(BINK_TEST_ASAN)
    {
        struct rlimit rl{rlim_t(8) << 30, rlim_t(8) << 30};
        ::setrlimit(RLIMIT_AS, &rl);
    }
#endif
    if (argc < 2 || argc > 4) {
        std::fprintf(stderr, "usage: %s <cases dir> [name filter] [threads of run B; 0 = skip it]\n", argv[0]);
        return 2;
    }
    const std::string filter = argc >= 3 ? argv[2] : "";
    int forced_threads = -1;
    if (argc == 4) forced_threads = std::max(0, std::atoi(argv[3]));
    std::vector<std::string> names;
    for (auto& e : fs::directory_iterator(argv[1]))
        if (e.path().extension() == ".in") names.push_back(e.path().stem().string());
    std::sort(names.begin(), names.end());

    constexpr size_t kBigInput = size_t(64) << 20;
    int pass = 0, fail = 0;
    for (const std::string& name : names) {
        if (!filter.empty() && name.find(filter) == std::string::npos) continue;
        const fs::path dir(argv[1]);
        const bool expect_fail = starts_with(name, "err-");
        const bool robust = starts_with(name, "robust-");

        std::vector<uint8_t> in;
        if (!read_file(dir / (name + ".in"), &in)) {
            std::printf("FAIL %s (cannot read input)\n", name.c_str());
            fail++;
            continue;
        }
        std::vector<uint8_t> want;
        if (!expect_fail && !robust && !read_file(dir / (name + ".out"), &want)) {
            std::printf("FAIL %s (cannot read expected output)\n", name.c_str());
            fail++;
            continue;
        }

        // run A: one call on this thread
        RunResult a;
        run_one(in, &a);

        // run B: several threads decode the same input at the same time
        const int kThreads = forced_threads >= 0 ? forced_threads : (in.size() >= kBigInput ? 2 : 4);
        std::vector<RunResult> b(static_cast<size_t>(kThreads));
        std::atomic<bool> go{false};
        std::vector<std::thread> th;
        for (int i = 0; i < kThreads; i++)
            th.emplace_back([&, i] {
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                run_one(in, &b[size_t(i)]);
            });
        auto tb0 = std::chrono::steady_clock::now();
        go.store(true, std::memory_order_release);
        for (auto& t : th) t.join();
        const double wall_b = std::chrono::duration<double>(std::chrono::steady_clock::now() - tb0).count();

        bool agree = true;
        for (int i = 0; i < kThreads; i++) agree = agree && same(a, b[size_t(i)]);
        if (!agree) {
            std::string oks;
            for (int i = 0; i < kThreads; i++) oks += (i ? "/" : "") + std::to_string(b[size_t(i)].ok);
            std::printf("FAIL %s (1 and %d threads differ: ok %d vs %s)\n", name.c_str(), kThreads, a.ok, oks.c_str());
            fail++;
            continue;
        }
        if (!a.ok && !a.out.empty()) {
            std::printf("FAIL %s (failed but left %zu output bytes)\n", name.c_str(), a.out.size());
            fail++;
            continue;
        }
        if (expect_fail) {
            if (!a.ok) {
                std::printf("PASS %s (rejected: %s)\n", name.c_str(), a.err.c_str());
                pass++;
            } else {
                std::printf("FAIL %s (expected failure, decoded OK)\n", name.c_str());
                fail++;
            }
            continue;
        }
        if (robust) {
            if (a.ok) std::printf("PASS %s (decoded ok, %zu bytes)\n", name.c_str(), a.out.size());
            else std::printf("PASS %s (rejected: %s)\n", name.c_str(), a.err.c_str());
            pass++;
            continue;
        }
        if (!a.ok) {
            std::printf("FAIL %s (%s)\n", name.c_str(), a.err.c_str());
            fail++;
        } else if (a.out.size() != want.size() || std::memcmp(a.out.data(), want.data(), want.size()) != 0) {
            std::printf("FAIL %s (output mismatch at offset %zu; got %zu bytes, want %zu)\n", name.c_str(),
                        first_diff(a.out, want), a.out.size(), want.size());
            fail++;
        } else {
            const double m1 = a.secs > 0 ? double(a.out.size()) / a.secs / 1e6 : 0.0;
            const double m4 = wall_b > 0 ? double(a.out.size()) / wall_b / 1e6 : 0.0;
            if (kThreads > 0)
                std::printf("PASS %s (%zu bytes; 1 thread %.3f s %.1f MB/s, %d threads %.3f s %.1f MB/s per call)\n", name.c_str(),
                            a.out.size(), a.secs, m1, kThreads, wall_b, m4);
            else
                std::printf("PASS %s (%zu bytes; 1 call %.3f s %.1f MB/s)\n", name.c_str(), a.out.size(), a.secs, m1);
            pass++;
        }
        std::fflush(stdout);
    }
    std::printf("%d passed, %d failed\n", pass, fail);
#ifdef __unix__
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) std::printf("peak RSS: %.1f MB\n", ru.ru_maxrss / 1024.0);
#endif
    return fail ? 1 : 0;
}
