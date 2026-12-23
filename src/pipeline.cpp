#include "pipeline.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "freearc.h"
#include "magic2_stream.h"
#include "codecs/magic2.h"
#include "process.h"

namespace fs = std::filesystem;
namespace arcthaw {
namespace {

using Clock = std::chrono::steady_clock;

struct Wine {
    std::string work, repo, scratch;   // scratch: per-run dir for awc dedup spill (--scratch=)
    std::string zpath(const std::string& p) const { return "Z:" + p; }
    // Each concurrently running Wine process needs its own prefix: separate sandboxes mean separate wineservers, and two
    // wineservers sharing one prefix corrupt it. Slot prefixes are copies of work/wine/prefix made on first use.
    std::string prefix(const std::string& slot) const {
        std::string p = work + "/wine/slot-" + slot;
        if (!fs::exists(p)) {
            std::error_code ec; fs::remove_all(p + ".tmp", ec);          // a leftover of an interrupted copy would otherwise get the new copy nested inside it
            pid_t pid = ::fork();
            if (pid == 0) { ::execlp("cp", "cp", "-a", "--reflink=auto", (work + "/wine/prefix").c_str(), (p + ".tmp").c_str(), (char*)nullptr); ::_exit(127); }
            int st = 0; if (pid < 0 || ::waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) throw std::runtime_error("cannot create wine prefix " + p);
            fs::rename(p + ".tmp", p, ec); if (ec) throw std::runtime_error("cannot create wine prefix " + p + ": " + ec.message());
        }
        return p;
    }
    std::vector<std::string> base(const std::vector<std::string>& filesystems, const std::string& slot) const {
        std::string pfx = prefix(slot);
        std::vector<std::string> a = {"flatpak", "run", "--user", "--nofilesystem=host", "--nofilesystem=home", "--unshare=network", "--unshare=ipc",
                                      "--nosocket=pulseaudio", "--nosocket=ssh-auth", "--nodevice=all"};
        for (auto& f : filesystems) a.push_back("--filesystem=" + f);
        a.push_back("--filesystem=" + pfx + ":create");
        a.push_back("--env=WINEPREFIX=" + pfx);
        a.push_back("--env=WINEDEBUG=-all");
        a.push_back("--env=WINEDLLOVERRIDES=mscoree,mshtml=d");
        a.push_back("--command=wine"); a.push_back("org.winehq.Wine");
        return a;
    }
    std::vector<std::string> bridge(const std::string& name, char mode, int idx, const std::string& slot) const {
        auto a = base({work + "/tools", work + "/app", work + "/winpy:ro", repo + "/tools:ro"}, slot);
        for (auto s : {work + "/winpy/python.exe", std::string("-I"), repo + "/tools/clsbridge.py", zpath(work + "/tools"), name, std::string(1, mode),
                       std::to_string(idx), std::string("-"), std::string("-")}) a.push_back(s);
        return a;
    }
    std::vector<std::string> stdio(const std::string& dir, const std::string& exe, const std::vector<std::string>& args, const std::string& slot, const std::vector<std::string>& extra_fs = {}) const {
        std::vector<std::string> fsl = {dir + ":ro", work + "/app"};
        fsl.insert(fsl.end(), extra_fs.begin(), extra_fs.end());
        auto a = base(fsl, slot);
        a.push_back(zpath(dir + "/" + exe));
        for (auto& s : args) a.push_back(s);
        return a;
    }
};

bool ends_with(const std::string& s, const char* suf) { size_t k = std::strlen(suf); return s.size() >= k && s.compare(s.size() - k, k, suf) == 0; }

std::string stage_name(const std::string& s) { return s.substr(0, s.find(':')); }

std::vector<std::string> stage_argv(const Wine& w, const std::string& stage, const std::string& slot) {
    std::string n = stage_name(stage), cod = w.work + "/codecs";
    if (n == "srep" && std::getenv("ARCTHAW_SREP_WINE")) return w.bridge("cls-srep", 'd', 0, slot);   // original helper (fallback)
    if (ends_with(n, "rpf") && std::getenv("ARCTHAW_RPF_WINE")) return w.stdio(cod, "rpf.exe", {"-t100p", "-m4g"}, slot);   // original tool (fallback)
    if (ends_with(n, "ttpf") && std::getenv("ARCTHAW_TTPF_WINE")) return w.stdio(cod, "ttpf.exe", {"-t100p", "-m4g"}, slot);   // original tool (fallback)
    if (ends_with(n, "awc") && std::getenv("ARCTHAW_AWC_WINE")) return w.stdio(cod, "awc.exe", {"-t100p", "-m4g", "--scratch=" + w.zpath(w.scratch)}, slot, {w.scratch});   // original tool (fallback)
    if (n == "xt3azp" && std::getenv("ARCTHAW_XTOOL_WINE")) return w.stdio(cod + "/xt3a", "xtool.exe", {"decode", "-t100p", "-dm50p", "-", "-"}, slot);   // original tool (fallback)
    if (n.rfind("xt3", 0) == 0 && n != "xt3azp" && (n != "xt3bk2" || std::getenv("ARCTHAW_XTOOL_BINK_WINE"))) return w.stdio(cod + "/xt3", "xtool.exe", {"decode", "-t100p", "-", "-"}, slot);   // xt3bk2 is native unless the fallback is requested
    if (n == "rzs") return w.stdio(w.work + "/tools", "rz-1.03.7-stdio.exe", {"e", "-y", "$stdio$"}, slot, {w.work + "/tools"});
    // native stages run as a filter subprocess of this binary (stdin -> stdout)
    if (n == "delta" || n == "dispack070" || n == "srep" || n == "xt3azp" || n == "xt3bk2" || ends_with(n, "rpf") || ends_with(n, "ttpf") || ends_with(n, "awc")) {
        char self[4096]; ssize_t k = ::readlink("/proc/self/exe", self, sizeof self - 1);
        if (k <= 0) throw std::runtime_error("cannot locate own executable");
        self[k] = 0;
        if (ends_with(n, "awc")) return {self, "filter", "awc", w.scratch};      // the dedup history lives in this per-run directory
        return {self, "filter", n == "delta" ? "delta" : n == "srep" ? "srep" : n == "xt3azp" ? "xtool" : n == "xt3bk2" ? "xtool_bink" : ends_with(n, "rpf") ? "rpf" : ends_with(n, "ttpf") ? "ttpf" : "dispack"};
    }
    throw std::runtime_error("no runner for stage \"" + stage + "\"");
}

std::vector<std::string> split_chain(const std::string& s) {
    std::vector<std::string> v; size_t i = 0;
    while (true) { size_t j = s.find('+', i); v.push_back(s.substr(i, j == std::string::npos ? j : j - i)); if (j == std::string::npos) break; i = j + 1; }
    return v;
}

struct Shared {
    std::atomic<bool> abort{false};
    std::mutex m; std::condition_variable cv;
    std::map<size_t, std::vector<uint8_t>> ready;   // decoded magic2 segments
    size_t consumed = 0;                            // next segment the consumer wants
    std::atomic<uint64_t> seg_done{0}, bytes_to_srep{0}, bytes_out{0};
    std::mutex pm; std::vector<pid_t> pids;
    std::string error;
    void fail(const std::string& e) { std::lock_guard<std::mutex> l(m); if (!abort) error = e; abort = true; cv.notify_all(); kill_all(); }
    void kill_all() { std::lock_guard<std::mutex> l(pm); for (pid_t p : pids) ::kill(p, SIGKILL); }
    void add(pid_t p) { std::lock_guard<std::mutex> l(pm); pids.push_back(p); }
};

// Writes the final stream into the archive's files, verifying each CRC.
class Sink {
public:
    Sink(const Archive& a, int block, const std::string& outdir, uint32_t poly) : poly_(poly), crc_(poly) {
        for (auto& f : a.files) if (f.block == block) {
            fs::path p = fs::path(outdir) / f.name;
            if (f.is_dir) { fs::create_directories(p); continue; }
            files_.push_back(&f);
        }
        outdir_ = outdir;
    }
    ~Sink() { if (fd_ >= 0) ::close(fd_); }
    void feed(const uint8_t* p, size_t n) {
        while (n) {
            if (fd_ < 0 && !open_next()) { extra_ += n; return; }
            uint64_t take = std::min<uint64_t>(n, cur_->size - written_);
            if (!write_all(fd_, p, take)) throw std::runtime_error("write failed (disk full?)");
            crc_.update(p, take); written_ += take; p += take; n -= take; total_ += take;
            if (written_ == cur_->size) finish_file();
        }
    }
    // returns number of CRC failures + incomplete files
    int finish(bool verdicts) {
        int bad = 0;
        if (fd_ < 0) while (idx_ < files_.size() && files_[idx_]->size == 0) { touch(*files_[idx_]); idx_++; }   // empty files after the last non-empty one
        if (fd_ >= 0) { std::printf("  incomplete: %s (%llu/%llu bytes)\n", cur_->name.c_str(), (unsigned long long)written_, (unsigned long long)cur_->size); ::close(fd_); fd_ = -1; bad++; }
        if (idx_ < files_.size()) { std::printf("  missing: %zu file(s) never produced\n", files_.size() - idx_); bad += int(files_.size() - idx_); }
        if (extra_) { std::printf("  %llu surplus bytes after the last file\n", (unsigned long long)extra_); bad++; }
        (void)verdicts;
        return bad;
    }
    uint64_t total() const { return total_; }
    int crc_bad = 0;
private:
    bool open_next() {
        while (idx_ < files_.size() && files_[idx_]->size == 0) { touch(*files_[idx_]); idx_++; }
        if (idx_ >= files_.size()) return false;
        cur_ = files_[idx_++];
        fs::path p = fs::path(outdir_) / cur_->name; fs::create_directories(p.parent_path());
        fd_ = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd_ < 0) throw std::runtime_error("cannot create " + p.string());
        written_ = 0; crc_ = Crc32(poly_);
        return true;
    }
    void touch(const FileEntry& f) { fs::path p = fs::path(outdir_) / f.name; fs::create_directories(p.parent_path()); std::FILE* x = std::fopen(p.c_str(), "wb"); if (x) std::fclose(x); }
    void finish_file() {
        ::close(fd_); fd_ = -1;
        uint32_t got = crc_.value();
        bool ok = got == cur_->crc;
        std::printf("  %s  %s  (%llu bytes, crc %08x%s)\n", ok ? "OK      " : "CRC FAIL", cur_->name.c_str(), (unsigned long long)cur_->size, got, ok ? "" : (" expected " + hex(cur_->crc)).c_str());
        std::fflush(stdout);
        if (!ok) crc_bad++;
    }
    static std::string hex(uint32_t v) { char b[16]; std::snprintf(b, sizeof b, "%08x", v); return b; }
    uint32_t poly_; Crc32 crc_;
    std::vector<const FileEntry*> files_; size_t idx_ = 0; const FileEntry* cur_ = nullptr;
    int fd_ = -1; uint64_t written_ = 0, total_ = 0, extra_ = 0; std::string outdir_;
};

}  // namespace

int decode_archive(const DecodeOptions& o) {
    Archive a = open_archive(o.archive);
    int blk = o.block;
    if (blk < 0) for (size_t i = 0; i < a.data_blocks.size(); i++) if (a.data_blocks[i].compsize) { blk = int(i); break; }
    if (blk < 0 || size_t(blk) >= a.data_blocks.size()) throw std::runtime_error("no data block to decode");
    if (o.block < 0) for (auto& f : a.files) if (!f.is_dir && f.size > 0 && f.block != blk) throw std::runtime_error("the archive has files in several data blocks; only one block is decoded at a time (use --block N)");
    const Block& db = a.data_blocks[size_t(blk)];
    auto chain = split_chain(db.compressor);          // encode order; decode runs right to left
    std::printf("block %d: %s  (%llu bytes at %llu)\n", blk, db.compressor.c_str(), (unsigned long long)db.compsize, (unsigned long long)db.pos);

    Wine w{o.work, o.repo, o.work + "/scratch/run-" + std::to_string(::getpid())};
    fs::create_directories(w.scratch);
    fs::create_directories(o.work + "/tmp");     // stage logs
    fs::create_directories(o.work + "/tools");   // working directory of every stage (empty unless bootstrap filled it)
    struct ScratchCleanup { std::string d; ~ScratchCleanup() { std::error_code ec; fs::remove_all(d, ec); } } scratch_cleanup{w.scratch};
    std::vector<std::string> stages(chain.rbegin(), chain.rend());   // decode order
    bool par_magic = stage_name(stages[0]) == "magic2";
    const bool native_magic2 = !std::getenv("ARCTHAW_MAGIC2_WINE");     // native segment decoder unless the original helper is requested
    int jobs = o.jobs > 0 ? o.jobs : (native_magic2 ? 8 : 4);
    if (o.jobs <= 0 && native_magic2) {   // each native worker holds about 2.2 GiB (blocks, window, output); keep the default inside the available memory
        std::FILE* mi = std::fopen("/proc/meminfo", "r"); unsigned long long kb = 0; char line[256];
        while (mi && std::fgets(line, sizeof line, mi)) if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) break;
        if (mi) std::fclose(mi);
        if (kb) { double gib = double(kb) / (1024.0 * 1024.0); int fit = int((gib - 6.0) / 2.2); jobs = std::max(2, std::min(jobs, fit)); }
    }
    std::vector<std::string> seq(stages.begin() + (par_magic ? 1 : 0), stages.end());
    if (seq.empty()) throw std::runtime_error("nothing to run after magic2");

    Shared sh;
    Magic2Layout lay;
    size_t nseg = 0;
    if (par_magic) {
        lay = scan_magic2(o.archive, db.pos);
        if (!lay.terminated || lay.blocks.size() % 2) throw std::runtime_error("unexpected magic2 block layout");
        nseg = lay.blocks.size() / 2;
        if (o.max_segments > 0 && size_t(o.max_segments) < nseg) nseg = size_t(o.max_segments);
        std::printf("magic2: %zu segments to decode, %d parallel (%s), window %d\n", nseg, jobs, native_magic2 ? "native" : "Windows helper", o.window);
    }

    // sequential chain: stdin of stage 0 is ours; stdout of last stage is ours
    std::vector<Child> kids(seq.size());
    std::vector<std::thread> tees;
    int link_r = -1;
    int first_in = -1;
    for (size_t i = 0; i < seq.size(); i++) {
        int in_fd = (i == 0) ? -1 : link_r;
        int out_fd = -1, next_r = -1, next_w = -1;
        if (i + 1 < seq.size()) { make_pipe(next_r, next_w); out_fd = next_w; }
        int relay_rd = -1, relay_wr = -1;   // with --tee-dir the link goes through arcthaw: child_out -> [tee thread] -> next stdin
        if (i + 1 < seq.size() && !o.tee_dir.empty()) { make_pipe(relay_rd, relay_wr); out_fd = relay_wr; }
        kids[i] = spawn(stage_argv(w, seq[i], "s" + std::to_string(i)), in_fd, out_fd, o.work + "/tmp/log-stage" + std::to_string(i) + "-" + stage_name(seq[i]) + ".txt", o.work + "/tools");
        sh.add(kids[i].pid);
        if (i == 0) first_in = kids[i].in_fd;
        if (i > 0) close_fd(link_r);
        if (i + 1 < seq.size()) {
            close_fd(relay_wr);
            if (relay_rd >= 0) {
                fs::create_directories(o.tee_dir);
                std::string tp = o.tee_dir + "/stage" + std::to_string(i) + "-" + stage_name(seq[i]) + ".bin";
                tees.emplace_back([relay_rd, next_w, tp]() mutable {
                    int tf = ::open(tp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                    std::vector<uint8_t> b(1 << 20); ssize_t r; bool live = true;
                    while ((r = ::read(relay_rd, b.data(), b.size())) > 0) { if (tf >= 0) (void)!::write(tf, b.data(), size_t(r)); if (live && !write_all(next_w, b.data(), size_t(r))) live = false; }
                    ::close(relay_rd); ::close(next_w); if (tf >= 0) ::close(tf);
                });
            }
            else close_fd(next_w);
            link_r = next_r;
        }
    }
    int final_out = kids.back().out_fd;

    Sink sink(a, blk, o.outdir, a.crc_poly);
    auto t0 = Clock::now();

    // --- input side ---
    std::vector<std::thread> workers; std::thread consumer, feeder;
    std::atomic<size_t> next_seg{0};
    if (par_magic) {
        for (int k = 0; k < jobs; k++) workers.emplace_back([&, k] {
            try {
                for (;;) {
                    size_t s = next_seg++;
                    if (s >= nseg || sh.abort) return;
                    { std::unique_lock<std::mutex> l(sh.m); sh.cv.wait(l, [&] { return sh.abort || s < sh.consumed + size_t(o.window); }); }
                    if (sh.abort) return;
                    if (native_magic2) {   // decode in-process: read the (control, data) block pair, run the native segment decoder
                        int afd = ::open(o.archive.c_str(), O_RDONLY | O_CLOEXEC);
                        if (afd < 0) { sh.fail("cannot open the archive"); return; }
                        auto rd = [&](const Magic2Block& mb, std::vector<uint8_t>& v) {
                            v.resize(mb.size); uint64_t off = mb.file_offset + 4; size_t got = 0;
                            while (got < v.size()) { ssize_t r = ::pread(afd, v.data() + got, v.size() - got, off_t(off + got)); if (r <= 0) return false; got += size_t(r); }
                            return true;
                        };
                        std::vector<uint8_t> A, B, out;
                        bool ok = rd(lay.blocks[2 * s], A) && rd(lay.blocks[2 * s + 1], B);
                        ::close(afd);
                        std::string err; size_t out_len = 0;
                        if (ok) {
                            out.resize(size_t(512) << 20);
                            ok = magic2_decode_segment(A.data(), A.size(), B.data(), B.size(), lay.header.data(), out.data(), out.size(), &out_len, &err);
                        } else err = "read error";
                        if (!ok || out_len == 0) { sh.fail("magic2 segment " + std::to_string(s) + " failed: " + err); return; }
                        out.resize(out_len); out.shrink_to_fit();
                        { std::lock_guard<std::mutex> l(sh.m); sh.ready[s] = std::move(out); sh.seg_done++; sh.cv.notify_all(); }
                        continue;
                    }
                    Child c = spawn(w.bridge("cls-magic2", 'd', k, "m" + std::to_string(k)), -1, -1, o.work + "/tmp/log-magic2-" + std::to_string(k) + ".txt", o.work + "/tools");
                    sh.add(c.pid);
                    int in_fd = c.in_fd; c.in_fd = -1;
                    std::thread feed([&, s, in_fd] {
                        int fd = ::open(o.archive.c_str(), O_RDONLY | O_CLOEXEC);
                        std::vector<uint8_t> buf(1 << 20);
                        auto put = [&](const void* p, size_t n) { return write_all(in_fd, p, n); };
                        bool ok = put(lay.header.data(), lay.header.size());
                        for (size_t b = 2 * s; b < 2 * s + 2 && ok; b++) {
                            uint32_t sz = lay.blocks[b].size; ok = put(&sz, 4);
                            uint64_t off = lay.blocks[b].file_offset + 4, left = sz;
                            while (left && ok) {
                                size_t n = size_t(std::min<uint64_t>(left, buf.size()));
                                ssize_t r = ::pread(fd, buf.data(), n, off_t(off));
                                if (r <= 0) { ok = false; break; }
                                ok = put(buf.data(), size_t(r)); off += uint64_t(r); left -= uint64_t(r);
                            }
                        }
                        uint32_t z = 0; if (ok) put(&z, 4);
                        ::close(fd); ::close(in_fd);
                    });
                    std::vector<uint8_t> out; out.reserve(size_t(512) << 20);
                    std::vector<uint8_t> rb(1 << 20);
                    for (;;) { ssize_t r = ::read(c.out_fd, rb.data(), rb.size()); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; out.insert(out.end(), rb.begin(), rb.begin() + r); }
                    feed.join();
                    int rc = wait_child(c); close_fd(c.out_fd);
                    if (rc != 0 || out.empty()) { sh.fail("magic2 segment " + std::to_string(s) + " failed (exit " + std::to_string(rc) + ", " + std::to_string(out.size()) + " bytes)"); return; }
                    { std::lock_guard<std::mutex> l(sh.m); sh.ready[s] = std::move(out); sh.seg_done++; sh.cv.notify_all(); }
                }
            } catch (std::exception& e) { sh.fail(e.what()); }
        });
        consumer = std::thread([&] {
            try {
                for (size_t s = 0; s < nseg; s++) {
                    std::vector<uint8_t> seg;
                    { std::unique_lock<std::mutex> l(sh.m); sh.cv.wait(l, [&] { return sh.abort || sh.ready.count(s); }); if (sh.abort) break; seg = std::move(sh.ready[s]); sh.ready.erase(s); }
                    if (!write_all(first_in, seg.data(), seg.size())) { sh.fail("srep input closed early"); break; }
                    sh.bytes_to_srep += seg.size();
                    { std::lock_guard<std::mutex> l(sh.m); sh.consumed = s + 1; sh.cv.notify_all(); }
                }
            } catch (std::exception& e) { sh.fail(e.what()); }
            ::close(first_in);
        });
    } else {
        feeder = std::thread([&] {   // raw block straight from the archive
            int fd = ::open(o.archive.c_str(), O_RDONLY | O_CLOEXEC); std::vector<uint8_t> buf(1 << 20);
            uint64_t off = db.pos, left = db.compsize;
            while (left && !sh.abort) { ssize_t r = ::pread(fd, buf.data(), size_t(std::min<uint64_t>(left, buf.size())), off_t(off)); if (r <= 0) break; if (!write_all(first_in, buf.data(), size_t(r))) break; off += uint64_t(r); left -= uint64_t(r); }
            ::close(fd); ::close(first_in);
        });
    }

    // --- progress ---
    std::atomic<bool> done{false};
    std::thread prog([&] {
        while (!done) {
            for (int i = 0; i < 50 && !done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            double t = std::chrono::duration<double>(Clock::now() - t0).count();
            std::fprintf(stderr, "[%6.0fs] segments %llu/%zu  to-srep %.2f GB  output %.2f GB (%.0f MB/s)\n", t, (unsigned long long)sh.seg_done.load(), nseg,
                         sh.bytes_to_srep / 1e9, sh.bytes_out / 1e9, sh.bytes_out / 1e6 / (t > 0 ? t : 1));
        }
    });

    // --- output side ---
    int bad = 0;
    try {
        std::vector<uint8_t> buf(4 << 20);
        for (;;) {
            ssize_t r = ::read(final_out, buf.data(), buf.size());
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            sink.feed(buf.data(), size_t(r)); sh.bytes_out += uint64_t(r);
        }
    } catch (std::exception& e) { sh.fail(e.what()); }
    close_fd(final_out);
    for (auto& t : workers) t.join();
    for (auto& t : tees) t.join();
    if (consumer.joinable()) consumer.join();
    if (feeder.joinable()) feeder.join();
    std::vector<int> rcs; for (auto& k : kids) rcs.push_back(wait_child(k));
    done = true; prog.join();
    double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    bool truncated_run = o.max_segments > 0;
    bad = sink.finish(!truncated_run) + sink.crc_bad;
    std::printf("stage exit codes:"); for (size_t i = 0; i < rcs.size(); i++) std::printf(" %s=%d", stage_name(seq[i]).c_str(), rcs[i]); std::printf("\n");
    std::printf("%.2f GB written in %.0f s (%.0f MB/s)%s\n", sink.total() / 1e9, secs, sink.total() / 1e6 / secs, truncated_run ? "  [truncated test run: CRC verdicts not meaningful]" : "");
    if (sh.abort) { std::printf("ERROR: %s\n", sh.error.c_str()); return 1; }
    if (truncated_run) return 0;
    for (int rc : rcs) if (rc != 0) bad++;
    std::printf(bad ? "RESULT: FAILED (%d problem(s))\n" : "RESULT: all files verified\n", bad);
    return bad ? 1 : 0;
}


int verify_tree(const std::string& archive, const std::string& dir, bool quiet) {
    Archive a = open_archive(archive);
    size_t n = 0, bad = 0;
    std::vector<uint8_t> buf(8 << 20);
    for (auto& f : a.files) {
        if (f.is_dir) continue;
        n++;
        std::string p = dir + "/" + f.name;
        std::FILE* fp = std::fopen(p.c_str(), "rb");
        if (!fp) { if (!quiet) std::printf("  MISSING   %s\n", f.name.c_str()); bad++; continue; }
        Crc32 c(a.crc_poly); uint64_t total = 0; size_t r;
        while ((r = std::fread(buf.data(), 1, buf.size(), fp)) > 0) { c.update(buf.data(), r); total += r; }
        std::fclose(fp);
        if (total != f.size || c.value() != f.crc) { if (!quiet) std::printf("  CRC FAIL  %s (%llu bytes, crc %08x, want %llu / %08x)\n", f.name.c_str(), (unsigned long long)total, c.value(), (unsigned long long)f.size, f.crc); bad++; }
    }
    if (!quiet) std::printf("verify: %zu files, %zu bad\n", n, bad);
    return bad ? 1 : 0;
}

}  // namespace arcthaw
