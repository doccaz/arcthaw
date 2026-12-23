// magic2 stream stage: framing, segment decoding entry point and the multi-threaded pipeline.
// One reader (the calling thread) reads and parses segments, a pool of workers decodes them, one writer thread emits
// the results in stream order. The observable behaviour (bytes written, error message) is the one of a strictly
// sequential decoder: every segment (and every framing error) is an item of an ordered queue and the writer reports
// the first failing item in that order.
#include "magic2.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "magic2_core.h"

namespace arcthaw {

namespace {

using m2::Control;
using m2::Fail;
using m2::Models;

constexpr size_t kHeaderBytes = 11;
constexpr uint32_t kMagicD0 = 0xEE284844u;
constexpr uint32_t kMaxLenA = uint32_t(1) << 26;
constexpr uint32_t kMaxLenB = uint32_t(1) << 30;
constexpr size_t kReadChunk = size_t(1) << 20;    // block data is read incrementally in pieces of at most this size
constexpr size_t kWriteChunk = size_t(4) << 20;   // size of one write call
constexpr unsigned kMaxThreads = 64;
constexpr unsigned kMaxAutoThreads = 8;

inline uint32_t ld32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// Checks the 11 header bytes; returns an error text or nullptr and the block size cap.
const char* check_header(const uint8_t* h, uint64_t* cap_bytes) {
    const uint32_t d0 = ld32(h), d1 = ld32(h + 4);
    if (d0 != kMagicD0 || (d1 & 0xFF0FFFFFu) != 0xFF04001Fu || h[8] != 0) return "unsupported header";
    *cap_bytes = uint64_t(h[9] | h[10] << 8) * 65536u;
    return nullptr;
}

void set_err(std::string* err, const char* msg) {
    if (!err) return;
    try {
        *err = msg ? msg : "unknown error";
    } catch (...) {
    }
}

// Heap block that grows by realloc (never zero-filled, never over-allocated beyond the data announced).
struct Buf {
    uint8_t* p = nullptr;
    size_t n = 0;
    size_t cap = 0;
    Buf() = default;
    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;
    ~Buf() { std::free(p); }
    void release() {
        std::free(p);
        p = nullptr;
        n = cap = 0;
    }
    // Makes room for `extra` more bytes without exceeding `limit` in total when growing geometrically.
    bool reserve_more(size_t extra, size_t limit) {
        if (n + extra <= cap) return true;
        size_t nc = std::max(cap * 2, n + extra);
        nc = std::min(nc, std::max(limit, n + extra));
        uint8_t* np = static_cast<uint8_t*>(std::realloc(p, nc ? nc : 1));
        if (!np) return false;
        p = np;
        cap = nc;
        return true;
    }
};

using ReadFn = std::function<size_t(void*, size_t)>;
using WriteFn = std::function<bool(const void*, size_t)>;

size_t read_full(const ReadFn& read, void* dst, size_t n) {
    uint8_t* d = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < n) {
        const size_t k = read(d + got, n - got);
        if (k == 0) break;
        got += std::min(k, n - got);
    }
    return got;
}

enum class ReadResult { Ok, Truncated, NoMemory };

// Reads exactly `want` bytes into `b`, in pieces, growing the buffer only as data actually arrives.
ReadResult read_block(const ReadFn& read, Buf& b, size_t want) {
    while (b.n < want) {
        const size_t chunk = std::min(want - b.n, kReadChunk);
        if (!b.reserve_more(chunk, want)) return ReadResult::NoMemory;
        const size_t got = read_full(read, b.p + b.n, chunk);
        b.n += got;
        if (got < chunk) return ReadResult::Truncated;
    }
    return ReadResult::Ok;
}

// Output window of one segment: kPrefix zero bytes, the data, kSlack bytes of slack.
struct Window {
    std::unique_ptr<uint8_t[]> mem;
    uint8_t* w = nullptr;   // position 0 of the segment
    bool alloc(uint64_t total) {
        const size_t sz = m2::kPrefix + size_t(total) + m2::kSlack;
        mem.reset(new (std::nothrow) uint8_t[sz]);
        if (!mem) return false;
        std::memset(mem.get(), 0, m2::kPrefix);
        w = mem.get() + m2::kPrefix;
        return true;
    }
};

struct ModelsDeleter {
    void operator()(Models* m) const { m2::models_free(m); }
};
using ModelsPtr = std::unique_ptr<Models, ModelsDeleter>;

// ---------------------------------------------------------------------------------------------------------------
// pipeline
// ---------------------------------------------------------------------------------------------------------------
enum class Kind { Segment, End, Error };

struct Job {
    Kind kind = Kind::Segment;
    bool heap = true;            // false for the preallocated terminal item
    const char* err = nullptr;   // framing error text (Kind::Error) or the segment's own error
    bool done = false;           // guarded by Shared::m
    Buf B;
    Control ctl;
    Window win;
};

// Fixed-capacity FIFO of jobs: allocated once before any thread starts, so queueing a job can never fail.
class Fifo {
public:
    explicit Fifo(size_t cap) : v_(cap) {}
    bool empty() const { return n_ == 0; }
    Job* front() const { return v_[head_]; }
    void pop() {
        head_ = (head_ + 1) % v_.size();
        n_--;
    }
    // Capacity is sized so that this cannot overflow: at most `max_inflight` segments plus one terminal item.
    void push(Job* j) {
        if (n_ == v_.size()) std::abort();   // cannot happen (see Shared)
        v_[(head_ + n_) % v_.size()] = j;
        n_++;
    }
    // Calls f(job) for every queued job.
    template <class F>
    void for_each(F f) const {
        for (size_t i = 0; i < n_; i++) f(v_[(head_ + i) % v_.size()]);
    }

private:
    std::vector<Job*> v_;
    size_t head_ = 0, n_ = 0;
};

struct Shared {
    const ReadFn& read;
    const WriteFn& write;
    std::mutex m;
    std::condition_variable cv_reader, cv_work, cv_writer;
    Fifo order;   // items in stream order (segments, then one terminal item)
    Fifo todo;    // segments waiting for a worker
    Job final_job;   // the terminal item (framing error or normal end), preallocated
    unsigned inflight = 0;
    unsigned max_inflight = 1;
    bool abort = false;
    bool no_more = false;   // the reader is finished: workers leave when todo is empty
    std::atomic<bool> cancel{false};
    bool final_ok = false;
    const char* final_err = nullptr;
    Shared(const ReadFn& r, const WriteFn& w, unsigned n) : read(r), write(w), order(size_t(n) + 2), todo(size_t(n) + 2), max_inflight(n) {
        final_job.heap = false;
    }
    ~Shared() {
        order.for_each([](Job* j) {
            if (j->heap) delete j;
        });
    }
};

void push_item(Shared& S, Job* j, bool needs_work) {
    {
        std::lock_guard<std::mutex> lk(S.m);
        S.order.push(j);
        if (needs_work) S.todo.push(j);
    }
    S.cv_work.notify_one();
    S.cv_writer.notify_one();
}

// Terminal item of the ordered queue: a framing error or the normal end. Cannot fail (no allocation).
void push_final(Shared& S, Kind kind, const char* err) {
    Job* j = &S.final_job;
    j->kind = kind;
    j->err = err;
    j->done = true;
    push_item(S, j, false);
}

void release_slot(Shared& S) {
    {
        std::lock_guard<std::mutex> lk(S.m);
        S.inflight--;
    }
    S.cv_reader.notify_one();
}

// Reads the whole stream; every outcome ends up as an item of S.order (unless the decode was aborted).
void reader_body(Shared& S) {
    uint8_t hdr[kHeaderBytes];
    if (read_full(S.read, hdr, kHeaderBytes) != kHeaderBytes) return push_final(S, Kind::Error, "truncated header");
    uint64_t cap_bytes = 0;
    if (const char* e = check_header(hdr, &cap_bytes)) return push_final(S, Kind::Error, e);

    bool prev_short = false;
    for (;;) {
        uint8_t lb[4];
        if (read_full(S.read, lb, 4) != 4) return push_final(S, Kind::Error, "truncated stream (length or terminator)");
        const uint32_t lenA = ld32(lb);
        if (lenA == 0) {   // terminator: nothing may follow
            uint8_t extra;
            if (read_full(S.read, &extra, 1) != 0) return push_final(S, Kind::Error, "data after the terminator");
            return push_final(S, Kind::End, nullptr);
        }
        if (prev_short) return push_final(S, Kind::Error, "short segment is not the last one");
        if (lenA < 4 || lenA > kMaxLenA) return push_final(S, Kind::Error, "control block length out of range");

        {   // take an in-flight slot before any block is read
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_reader.wait(lk, [&] { return S.abort || S.inflight < S.max_inflight; });
            if (S.abort) return;
            S.inflight++;
        }
        std::unique_ptr<Job> job(new (std::nothrow) Job);
        if (!job) {
            release_slot(S);
            return push_final(S, Kind::Error, "out of memory");
        }
        Buf A;
        ReadResult rr = read_block(S.read, A, lenA);
        if (rr != ReadResult::Ok) {
            release_slot(S);
            return push_final(S, Kind::Error, rr == ReadResult::NoMemory ? "out of memory" : "truncated control block");
        }
        if (read_full(S.read, lb, 4) != 4) {
            release_slot(S);
            return push_final(S, Kind::Error, "truncated block B length");
        }
        const uint32_t lenB = ld32(lb);
        if (lenB > cap_bytes || lenB > kMaxLenB) {
            release_slot(S);
            return push_final(S, Kind::Error, "block B length out of range");
        }
        rr = read_block(S.read, job->B, lenB);
        if (rr != ReadResult::Ok) {
            release_slot(S);
            return push_final(S, Kind::Error, rr == ReadResult::NoMemory ? "out of memory" : "truncated block B");
        }
        {   // control block: a parse error is the error of this segment (reported in order)
            bool bad = false;
            try {
                m2::parse_control(A.p, A.n, job->ctl);
                if (job->ctl.comp_sum != lenB) throw Fail{"block B size mismatch"};
            } catch (const Fail& f) {
                job->err = f.msg;
                bad = true;
            } catch (const std::bad_alloc&) {
                job->err = "out of memory";
                bad = true;
            }
            if (bad) {
                job->done = true;
                push_item(S, job.release(), false);
                return;   // nothing after a failing segment is observable
            }
        }
        prev_short = job->ctl.total < m2::kSegmentSize;
        A.release();
        push_item(S, job.release(), true);
    }
}

void worker_main(Shared* Sp) {
    Shared& S = *Sp;
    ModelsPtr models;
    for (;;) {
        Job* job;
        {
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_work.wait(lk, [&] { return S.abort || !S.todo.empty() || S.no_more; });
            if (S.abort || S.todo.empty()) return;
            job = S.todo.front();
            S.todo.pop();
        }
        const char* err = nullptr;
        try {
            if (!models) {
                models.reset(m2::models_alloc());
                if (!models) throw std::bad_alloc();
            }
            if (!job->win.alloc(job->ctl.total)) throw std::bad_alloc();
            m2::models_reset(models.get());
            m2::decode_commands(job->ctl, job->B.p, job->B.n, job->win.w, *models, &S.cancel);
        } catch (const Fail& f) {
            err = f.msg;
        } catch (const std::bad_alloc&) {
            err = "out of memory";
        } catch (...) {
            err = "internal error";
        }
        job->B.release();
        {
            std::lock_guard<std::mutex> lk(S.m);
            job->err = err;
            job->done = true;
        }
        S.cv_writer.notify_all();
    }
}

void writer_main(Shared* Sp) {
    Shared& S = *Sp;
    bool ok = false;
    const char* err = "internal error";
    for (;;) {
        Job* job;
        {
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_writer.wait(lk, [&] { return S.abort || (!S.order.empty() && S.order.front()->done); });
            if (S.abort) return;   // somebody else decided the outcome (out of memory while queueing)
            job = S.order.front();
        }
        if (job->kind == Kind::End) {
            ok = true;
            err = nullptr;
            break;
        }
        if (job->kind == Kind::Error || job->err) {
            err = job->err;
            break;
        }
        bool wrote = true;
        try {
            const uint8_t* p = job->win.w;
            size_t left = size_t(job->ctl.total);
            while (left) {
                const size_t k = std::min(left, kWriteChunk);
                if (!S.write(p, k)) {
                    wrote = false;
                    break;
                }
                p += k;
                left -= k;
            }
        } catch (...) {
            wrote = false;
        }
        if (!wrote) {
            err = "write failed";
            break;
        }
        {
            std::lock_guard<std::mutex> lk(S.m);
            S.order.pop();
            S.inflight--;
        }
        delete job;   // frees the window
        S.cv_reader.notify_one();
    }
    std::lock_guard<std::mutex> lk(S.m);
    S.final_ok = ok;
    S.final_err = err;
    S.abort = true;
    S.cancel = true;
    S.cv_reader.notify_all();
    S.cv_work.notify_all();
    S.cv_writer.notify_all();
}

unsigned default_threads() {
    unsigned n = std::thread::hardware_concurrency();
    if (n == 0) n = 1;
    n = std::min(n, kMaxAutoThreads);
    // reduce so that n * ~1.2 GiB fits into the available memory
    if (FILE* f = std::fopen("/proc/meminfo", "r")) {
        char line[256];
        unsigned long long kb = 0;
        bool found = false;
        while (std::fgets(line, sizeof line, f)) {
            if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
                found = true;
                break;
            }
        }
        std::fclose(f);
        if (found) {
            const unsigned long long per = 1200ull * 1024;   // kB
            const unsigned long long fit = kb / per;
            if (fit < n) n = unsigned(fit);
        }
    }
    return std::max(n, 1u);
}

}  // namespace

namespace {

// Owns the threads of one decode. The destructor makes sure that no std::thread is ever destroyed while joinable
// (that would terminate the process), whatever path magic2_decode leaves by.
struct Pool {
    explicit Pool(Shared& s) : S(s) {}
    ~Pool() { stop_all(); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    // Tells everybody to leave and joins everything. Safe to call more than once.
    void stop_all() noexcept {
        try {
            {
                std::lock_guard<std::mutex> lk(S.m);
                S.abort = true;
                S.cancel = true;
            }
            S.cv_writer.notify_all();
            S.cv_work.notify_all();
            S.cv_reader.notify_all();
        } catch (...) {
        }
        if (writer.joinable()) writer.join();
        for (std::thread& t : workers)
            if (t.joinable()) t.join();
    }

    Shared& S;
    std::thread writer;
    std::vector<std::thread> workers;
};

}  // namespace

bool magic2_decode(const std::function<size_t(void*, size_t)>& read,
                   const std::function<bool(const void*, size_t)>& write,
                   std::string* err, unsigned threads) {
    unsigned n = threads ? threads : default_threads();
    n = std::min(std::max(n, 1u), kMaxThreads);
    try {
        Shared S(read, write, n);   // all queues are allocated here, before any thread exists
        Pool pool(S);               // declared after S: destroyed (and joined) before S
        try {
            pool.workers.reserve(n);
            pool.writer = std::thread(writer_main, &S);
            for (unsigned i = 0; i < n; i++) pool.workers.emplace_back(worker_main, &S);
        } catch (...) {
            pool.stop_all();
            set_err(err, "cannot start threads");
            return false;
        }

        try {
            reader_body(S);
        } catch (const std::bad_alloc&) {
            push_final(S, Kind::Error, "out of memory");
        } catch (...) {
            push_final(S, Kind::Error, "internal error while reading");
        }
        {
            std::lock_guard<std::mutex> lk(S.m);
            S.no_more = true;
        }
        S.cv_work.notify_all();
        if (pool.writer.joinable()) pool.writer.join();   // ends once the outcome is known
        pool.stop_all();
        if (!S.final_ok) {
            set_err(err, S.final_err);
            return false;
        }
        return true;
    } catch (const std::bad_alloc&) {
        set_err(err, "out of memory");
    } catch (...) {
        set_err(err, "internal error");
    }
    return false;
}

bool magic2_decode_segment(const uint8_t* A, size_t lenA, const uint8_t* B, size_t lenB,
                           const uint8_t header[11], uint8_t* out, size_t out_cap, size_t* out_len, std::string* err) {
    if (out_len) *out_len = 0;
    try {
        uint64_t cap_bytes = 0;
        if (const char* e = check_header(header, &cap_bytes)) throw Fail{e};
        if (lenA < 4 || lenA > kMaxLenA || !A) throw Fail{"control block length out of range"};
        if (lenB > cap_bytes || lenB > kMaxLenB || (lenB && !B)) throw Fail{"block B length out of range"};
        Control ctl;
        m2::parse_control(A, lenA, ctl);
        if (ctl.comp_sum != lenB) throw Fail{"block B size mismatch"};
        if (uint64_t(out_cap) < ctl.total) throw Fail{"output buffer too small"};
        Window win;
        if (!win.alloc(ctl.total)) throw std::bad_alloc();
        ModelsPtr models(m2::models_alloc());
        if (!models) throw std::bad_alloc();
        m2::models_reset(models.get());
        m2::decode_commands(ctl, B, lenB, win.w, *models, nullptr);
        if (ctl.total) std::memcpy(out, win.w, size_t(ctl.total));
        if (out_len) *out_len = size_t(ctl.total);
        return true;
    } catch (const Fail& f) {
        set_err(err, f.msg);
    } catch (const std::bad_alloc&) {
        set_err(err, "out of memory");
    } catch (...) {
        set_err(err, "internal error");
    }
    return false;
}

}  // namespace arcthaw
