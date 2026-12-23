// Usage: dispack_test <cases dir>. Decodes every NAME.in having NAME.out and compares; every err-*.in must fail.
#include <algorithm>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../src/codecs/dispack.h"

namespace fs = std::filesystem;

static bool slurp(const fs::path& p, std::vector<uint8_t>* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

static bool run(const std::vector<uint8_t>& in, std::vector<uint8_t>* out, std::string* err) {
    size_t ip = 0;
    return arcthaw::dispack_decode(
        [&](void* b, size_t n) {
            size_t m = std::min(n, in.size() - ip);
            std::copy(in.begin() + ip, in.begin() + ip + m, static_cast<uint8_t*>(b));
            ip += m;
            return m;
        },
        [&](const void* b, size_t n) {
            const uint8_t* p = static_cast<const uint8_t*>(b);
            out->insert(out->end(), p, p + n);
            return true;
        },
        err);
}

int main(int argc, char** argv) {
    if (argc != 2) { std::fprintf(stderr, "usage: %s <cases dir>\n", argv[0]); return 2; }
    std::vector<std::string> names;
    for (auto& e : fs::directory_iterator(argv[1]))
        if (e.path().extension() == ".in") names.push_back(e.path().stem().string());
    std::sort(names.begin(), names.end());
    int pass = 0, fail = 0;
    for (auto& name : names) {
        fs::path inp = fs::path(argv[1]) / (name + ".in"), outp = fs::path(argv[1]) / (name + ".out");
        std::vector<uint8_t> in, got, want;
        std::string err;
        if (!slurp(inp, &in)) { std::printf("FAIL %s (cannot read input)\n", name.c_str()); fail++; continue; }
        bool is_err = name.rfind("err-", 0) == 0;
        if (is_err) {
            bool ok = run(in, &got, &err);
            if (!ok) { std::printf("PASS %s (rejected: %s)\n", name.c_str(), err.c_str()); pass++; }
            else { std::printf("FAIL %s (expected failure, decoded OK)\n", name.c_str()); fail++; }
            continue;
        }
        if (!fs::exists(outp) || !slurp(outp, &want)) continue;  // no expected output: skip
        auto t0 = std::chrono::steady_clock::now();
        bool ok = run(in, &got, &err);
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (!ok) { std::printf("FAIL %s (%s)\n", name.c_str(), err.c_str()); fail++; }
        else if (got != want) { std::printf("FAIL %s (output mismatch: %zu vs %zu bytes)\n", name.c_str(), got.size(), want.size()); fail++; }
        else { std::printf("PASS %s (%zu bytes, %.1f MB/s)\n", name.c_str(), got.size(), secs > 0 ? got.size() / secs / 1e6 : 0.0); pass++; }
    }
    std::printf("%d passed, %d failed\n", pass, fail);
    if (pass + fail == 0) { std::fprintf(stderr, "no test cases ran (wrong directory or filter?)\n"); return 1; }
    return fail ? 1 : 0;
}
