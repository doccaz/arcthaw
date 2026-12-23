#include <filesystem>
#include <system_error>
// arcthaw - native extractor for a family of FreeArc-based game repack archives (work in progress).
#include <cstdio>
#include <cstring>
#include <exception>

#include "freearc.h"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <string>
#include <vector>
#include <cstdint>
#include "magic2_stream.h"
#include "pipeline.h"
#include "codecs/delta.h"
#include "codecs/dispack.h"
#include "codecs/srep.h"
#include "codecs/xtool.h"
#include "codecs/xtool_bink.h"
#include "codecs/rpf.h"
#include "codecs/ttpf.h"
#include "codecs/awc.h"
#include <sys/resource.h>
#include <unistd.h>
#include <functional>

static bool parse_long(const char* s, long& out) {   // the whole string must be a decimal number
    char* e = nullptr; errno = 0; long v = std::strtol(s, &e, 10);
    if (errno || e == s || *e) return false;
    out = v; return true;
}

static int usage() {
    std::fprintf(stderr,
        "usage: arcthaw list <archive>    list data blocks (codec chains) and files with CRCs\n"
        "       arcthaw decode <archive> <outdir> [-j N] [--window N] [--max-segments N] [--block I]\n"
        "                  run the codec chain and verify CRCs; env ARCTHAW_WORK/ARCTHAW_ROOT locate the work dir and repo\n"
        "       arcthaw install <dir with the archives> <outdir> [-j N] [--force] [--with-tools]\n"
        "                  decode every archive into one tree (skips complete ones unless --force; the tools archive needs --with-tools)\n"
        "       arcthaw verify <archive> <dir>   re-check size + CRC of an extracted tree\n"
        "       arcthaw scan <archive>    list the magic2 block chain of the first data block (arc-01..03)\n"
        "       arcthaw --version\n");
    return 2;
}

static int cmd_scan(const char* path) {
    auto l = arcthaw::scan_magic2(path);
    uint64_t total = arcthaw::kMagic2HeaderSize;
    for (size_t i = 0; i < l.blocks.size(); i++) {
        total += 4 + l.blocks[i].size;
        if (i < 6 || i + 3 >= l.blocks.size())
            std::printf("block %4zu  @%-14llu %-12u %s\n", i + 1, (unsigned long long)l.blocks[i].file_offset, l.blocks[i].size,
                        (i % 2 == 0) ? "meta" : "data");
        else if (i == 6) std::printf("  ...\n");
    }
    std::printf("%zu blocks (%zu segments), %llu bytes incl. header, terminator %s, ends at %llu\n", l.blocks.size(),
                l.blocks.size() / 2, (unsigned long long)total + 4, l.terminated ? "found" : "MISSING",
                (unsigned long long)l.end_offset);
    return 0;
}

static int cmd_list(const char* path) {
    auto a = arcthaw::open_archive(path);
    std::printf("%s: %llu bytes, CRC polynomial 0x%08X, %zu data blocks, %zu entries\n", path, (unsigned long long)a.file_size, a.crc_poly,
                a.data_blocks.size(), a.files.size());
    for (size_t i = 0; i < a.data_blocks.size(); i++) {
        auto& b = a.data_blocks[i];
        std::printf("block %zu: @%llu comp=%llu files=%d  %s\n", i, (unsigned long long)b.pos, (unsigned long long)b.compsize, a.block_files[i], b.compressor.c_str());
    }
    for (auto& f : a.files)
        std::printf("%10llu %08x  b%d %s%s\n", (unsigned long long)f.size, f.crc, f.block, f.name.c_str(), f.is_dir ? "/" : "");
    return 0;
}

static int cmd_crc(const char* path, uint32_t poly) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) { std::perror(path); return 1; }
    arcthaw::Crc32 c(poly); std::vector<unsigned char> b(8 << 20); size_t n; unsigned long long total = 0;
    while ((n = std::fread(b.data(), 1, b.size(), f)) > 0) { c.update(b.data(), n); total += n; }
    std::fclose(f);
    std::printf("%08x  %llu bytes  (poly 0x%08X)\n", c.value(), total, poly);
    return 0;
}

static int cmd_decode(int argc, char** argv) {
    arcthaw::DecodeOptions o;
    const char* root = std::getenv("ARCTHAW_ROOT"); const char* work = std::getenv("ARCTHAW_WORK");
    o.repo = root ? root : "."; o.work = work ? work : o.repo + "/work";
    o.archive = argv[2]; o.outdir = argv[3];
    {   // flatpak needs absolute paths
        std::error_code ec;
        for (std::string* p : {&o.repo, &o.work, &o.archive, &o.outdir}) {
            auto a = std::filesystem::absolute(*p, ec);
            if (!ec) *p = a.lexically_normal().string();
        }
    }
    for (int i = 4; i < argc; i++) {
        std::string k = argv[i];
        if (i + 1 >= argc) { std::fprintf(stderr, "arcthaw: option %s needs a value\n", k.c_str()); return usage(); }
        const char* val = argv[++i];
        if (k == "--tee-dir") { o.tee_dir = val; continue; }
        long v; if (!parse_long(val, v)) { std::fprintf(stderr, "arcthaw: %s needs a number, got \"%s\"\n", k.c_str(), val); return 2; }
        if (k == "-j") { if (v < 0 || v > 256) { std::fprintf(stderr, "arcthaw: -j must be between 0 (auto) and 256\n"); return 2; } o.jobs = int(v); }
        else if (k == "--window") { if (v < 1 || v > 1024) { std::fprintf(stderr, "arcthaw: --window must be between 1 and 1024\n"); return 2; } o.window = int(v); }
        else if (k == "--max-segments") { if (v < 0) { std::fprintf(stderr, "arcthaw: --max-segments must not be negative\n"); return 2; } o.max_segments = int(v); }
        else if (k == "--block") { if (v < 0) { std::fprintf(stderr, "arcthaw: --block must not be negative\n"); return 2; } o.block = int(v); }
        else { std::fprintf(stderr, "arcthaw: unknown option %s\n", k.c_str()); return usage(); }
    }
    return arcthaw::decode_archive(o);
}

static void absolutize(std::initializer_list<std::string*> ps) {
    std::error_code ec;
    for (std::string* p : ps) { auto a = std::filesystem::absolute(*p, ec); if (!ec) *p = a.lexically_normal().string(); }
}

static int cmd_install(int argc, char** argv) {
    namespace fs = std::filesystem;
    arcthaw::DecodeOptions base;
    const char* root = std::getenv("ARCTHAW_ROOT"); const char* work = std::getenv("ARCTHAW_WORK");
    base.repo = root ? root : "."; base.work = work ? work : base.repo + "/work";
    std::string srcdir = argv[2], outdir = argv[3];
    bool force = false, tools = false;
    for (int i = 4; i < argc; i++) {
        std::string k = argv[i];
        if (k == "-j" && i + 1 < argc) { long v; if (!parse_long(argv[++i], v) || v < 0 || v > 256) { std::fprintf(stderr, "arcthaw: -j must be a number between 0 (auto) and 256\n"); return 2; } base.jobs = int(v); }
        else if (k == "--force") force = true;
        else if (k == "--with-tools") tools = true;
        else return usage();
    }
    absolutize({&base.repo, &base.work, &srcdir, &outdir});
    base.outdir = outdir;
    // Every FreeArc archive in the directory (regular files named *.bin or *.arc, in name order). Anything that is not an
    // archive is skipped; an archive that carries the helper tools (it lists xt3/xtool.ini) is only installed with --with-tools.
    std::vector<fs::path> candidates;
    {
        std::error_code ec;
        for (fs::directory_iterator it(srcdir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2)) continue;
            const std::string x = it->path().extension().string();
            if (x == ".bin" || x == ".arc") candidates.push_back(it->path());
        }
        if (ec) { std::fprintf(stderr, "arcthaw: cannot read %s: %s\n", srcdir.c_str(), ec.message().c_str()); return 1; }
        std::sort(candidates.begin(), candidates.end());
    }
    std::vector<std::string> todo; uint64_t need = 0; int found = 0;
    for (const fs::path& cp : candidates) {
        const std::string p = cp.string(), nm = cp.filename().string();
        arcthaw::Archive a;
        try { a = arcthaw::open_archive(p); }
        catch (const std::exception& e) { std::printf("%s: skipping (%s)\n", nm.c_str(), e.what()); continue; }
        found++;
        bool has_tools = false; for (auto& f : a.files) if (f.name == "xt3/xtool.ini") { has_tools = true; break; }
        if (has_tools && !tools) { std::printf("%s: carries the helper tools, skipping (use --with-tools)\n", nm.c_str()); continue; }
        uint64_t sz = 0; for (auto& f : a.files) if (!f.is_dir) sz += f.size;
        bool done = !force && fs::exists(outdir) && arcthaw::verify_tree(p, outdir, true) == 0;
        std::printf("%s: %zu files, %.2f GB%s\n", nm.c_str(), a.files.size(), sz / 1e9, done ? "  (already complete, skipping)" : "");
        if (!done) { todo.push_back(p); need += sz; }
    }
    if (!found) { std::fprintf(stderr, "arcthaw: no FreeArc archives (*.bin, *.arc) found in %s\n", srcdir.c_str()); return 1; }
    if (todo.empty()) { std::printf("nothing to do\n"); return 0; }
    fs::create_directories(outdir);
    auto space = fs::space(outdir);
    std::printf("need %.1f GB, %.1f GB free in %s\n", need / 1e9, space.available / 1e9, outdir.c_str());
    if (space.available < need + (4ull << 30)) { std::fprintf(stderr, "arcthaw: not enough free space (need %.1f GB plus a 4 GB margin)\n", need / 1e9); return 1; }
    int failed = 0;
    for (auto& p : todo) {
        std::printf("\n=== %s ===\n", fs::path(p).filename().c_str());
        arcthaw::DecodeOptions o = base; o.archive = p;
        int rc = 1;
        try { rc = arcthaw::decode_archive(o); } catch (const std::exception& e) { std::fprintf(stderr, "arcthaw: %s\n", e.what()); }
        if (rc != 0) { std::fprintf(stderr, "arcthaw: %s FAILED\n", fs::path(p).filename().c_str()); failed++; }
    }
    std::printf("\n%s\n", failed ? "INSTALL INCOMPLETE" : "INSTALL COMPLETE: every file verified against its archive CRC");
    return failed ? 1 : 0;
}

// Hidden helper used by the pipeline: run a native stage decoder from stdin to stdout.
static int cmd_filter(const char* which, const char* arg) {
    auto rd = [](void* b, size_t n) -> size_t { size_t got = 0; while (got < n) { ssize_t r = ::read(0, static_cast<char*>(b) + got, n - got); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; got += size_t(r); } return got; };
    auto wr = [](const void* b, size_t n) -> bool { const char* c = static_cast<const char*>(b); while (n) { ssize_t r = ::write(1, c, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return false; c += r; n -= size_t(r); } return true; };
    std::string err; bool ok;
    if (!std::strcmp(which, "delta")) ok = arcthaw::delta_decode(rd, wr, &err);
    else if (!std::strcmp(which, "dispack")) ok = arcthaw::dispack_decode(rd, wr, &err);
    else if (!std::strcmp(which, "srep")) ok = arcthaw::srep_decode(rd, wr, &err);
    else if (!std::strcmp(which, "ttpf")) ok = arcthaw::ttpf_decode(rd, wr, &err);
    else if (!std::strcmp(which, "awc")) {
        if (!*arg) return usage();                     // the scratch directory for the dedup history is required
        ok = arcthaw::awc_decode(rd, wr, &err, arg);
    }
    else if (!std::strcmp(which, "rpf")) {
        // multi-threaded; also uses the vendored preflate library for rare records, so cap the address space (see xtool)
        struct rlimit rl{rlim_t(16) << 30, rlim_t(16) << 30};
        ::setrlimit(RLIMIT_AS, &rl);
        ok = arcthaw::rpf_decode(rd, wr, &err);
    }
    else if (!std::strcmp(which, "xtool")) {
        // The vendored preflate library can use tens of GB on a corrupted correction stream; cap the address space so
        // that such input fails cleanly instead of exhausting the machine.
        struct rlimit rl{rlim_t(8) << 30, rlim_t(8) << 30};
        ::setrlimit(RLIMIT_AS, &rl);
        ok = arcthaw::xtool_decode(rd, wr, &err);
    }
    else if (!std::strcmp(which, "xtool_bink")) ok = arcthaw::xtool_bink_decode(rd, wr, &err);   // video archive: decoder workers in-process, one per hardware thread
    else return usage();
    if (!ok) { std::fprintf(stderr, "%s: %s\n", which, err.c_str()); return 1; }
    return 0;
}

int main(int argc, char** argv) try {
    if (argc == 2 && !std::strcmp(argv[1], "--version")) { std::printf("arcthaw %s\n", ARCTHAW_VERSION); return 0; }
    std::signal(SIGPIPE, SIG_IGN);   // a dying child must surface as a write error, not kill us silently
    if (argc >= 3 && !std::strcmp(argv[1], "crc")) return cmd_crc(argv[2], argc > 3 ? uint32_t(std::strtoul(argv[3], nullptr, 0)) : 0x0895171Bu);
    if (argc >= 3 && !std::strcmp(argv[1], "filter")) return cmd_filter(argv[2], argc > 3 ? argv[3] : "");
    if (argc >= 4 && !std::strcmp(argv[1], "install")) return cmd_install(argc, argv);
    if (argc == 4 && !std::strcmp(argv[1], "verify")) return arcthaw::verify_tree(argv[2], argv[3]);
    if (argc >= 4 && !std::strcmp(argv[1], "decode")) return cmd_decode(argc, argv);
    if (argc == 3 && !std::strcmp(argv[1], "list")) return cmd_list(argv[2]);
    if (argc == 3 && !std::strcmp(argv[1], "scan")) return cmd_scan(argv[2]);
    return usage();
} catch (const std::exception& e) {
    std::fprintf(stderr, "arcthaw: %s\n", e.what());
    return 1;
}
