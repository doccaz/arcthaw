// Decoder for the "xtool" container stage, video-recompressor variant, see docs/specs/xtool_bink.md.
//
// The input is a file header (carrying one ignorable resource), a sequence of chunks and an end marker. A chunk carries
// N stream records and the raw bytes in between ("gaps" and a "tail"). A record is restored in three steps:
//   1. the video decoder (`bink_decode`) turns the record's `data` part into a byte string `base`;
//   2. `base` followed by 24 zero bytes is the reference ("prefix") of a zstd patch;
//   3. the record's `diff` part is that patch; decompressing it against the prefix yields the original bytes.
// Gaps and the tail are copied through unchanged.
//
// Layout constraint that shapes everything: inside a chunk all payloads come first and all gaps after them, but the
// output order is gap_0, stream_0, gap_1, stream_1, ..., tail. So nothing of a chunk can be written before its whole
// payload block has been read. The payloads therefore stay in memory (one buffer per stream, freed as soon as the
// stream is restored), and the restoration of the streams runs *while* the payloads are still being read.
//
// Scheduling across chunks: the streams of different chunks are independent, and real files have many chunks that hold
// a single large stream, so the workers must not wait for one chunk to be written before the next one is read. The
// calling thread therefore reads ahead: it parses chunk after chunk, queues every stream for restoration as soon as its
// payload is complete, and buffers the gaps and the tail of a chunk in memory (a single gap or tail above kGapCap is
// not buffered: the output is flushed up to that point and the bytes are copied straight through). What it has read but
// not yet written is an ordered queue of output operations: "bytes" (a gap or the tail) and "stream" (the restored
// bytes of a job). The queue is written strictly in order, whenever its head is ready.
//
// Threading model:
//   calling thread  the only thread that touches the read and write callbacks. It parses and reads (straight-line code
//                   in Engine::run_chunk) and, before each allocation, calls make_room(): write every operation at the
//                   head of the queue that is ready, then, if the memory budget is still exceeded, wait until the head
//                   stream is finished (or memory came free). The queue is flushed completely at the end marker, before
//                   a gap that is copied through, and when a read error ends the parse.
//   workers         claim jobs strictly in stream order, across chunks, and restore them (video decode + patch). A
//                   worker only waits for work or for memory budget, never for the calling thread's I/O.
// Errors: the parse is ahead of the output, so an error found while reading is only a marker at its place in the
// sequence "read the payloads of a chunk, then per stream: gap, stream; then the tail": everything queued before it is
// written first, and a failing step before it (a stream that does not restore, a failing write) wins. The error and
// the bytes written are therefore those of reading and writing strictly one step after the other, whatever the number
// of workers and the budget. The write order and the sizes of the write calls are fixed too (a gap or tail is written
// in steps of kIoBuf bytes; a restored stream in one call).
// Memory: a budget (see xtool_bink_decode) covers, for every stream read but not yet written, its working set (payload,
// reference, output, decoder scratch; reserved when the payload is read, so read-ahead cannot take the room the
// restoration needs), then its output until it has been written, and the buffered gaps. The reader waits while the
// budget is exceeded; the exceptions that guarantee progress are: it never waits when nothing is queued for output (the
// oldest chunk is always read completely), and the oldest unwritten stream is always started.
// Every exit path (errors, exceptions from the callbacks) shuts the pool down and joins its threads before the job
// table goes away; the pool only starts jobs that are still wanted.
#define ZSTD_STATIC_LINKING_ONLY   // only for ZSTD_d_stableOutBuffer; its use is probed at run time
#include <zstd.h>

#include "xtool_bink.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace arcthaw {
namespace {

// ---- limits (base spec section 10 where stated, otherwise implementation choices) ------------------------------------
constexpr uint32_t kMaxStreamsPerChunk = 1000000;       // reject more
constexpr int64_t kMaxBlockSize = int64_t(1) << 31;     // reject above 2 GiB
constexpr int32_t kMaxResource = 1 << 20;               // addendum: resource data size 0 .. 1 MiB
constexpr size_t kIoBuf = size_t(1) << 20;              // fixed buffer for gaps, tails, skipping and draining
constexpr size_t kHdrBatch = 256;                       // stream headers parsed per read call
constexpr size_t kHdrSize = 18;
constexpr size_t kEagerPayload = size_t(512) << 20;     // payloads up to this size are allocated at once (real ones
constexpr size_t kFirstGrow = size_t(16) << 20;         //   reach 330 MB); larger ones grow while the bytes arrive
constexpr uint32_t kGapCap = uint32_t(256) << 20;       // a gap or tail above this is copied through, not buffered
constexpr uint64_t kOpSlack = 256;                      // bookkeeping charged to the budget per buffered gap
constexpr size_t kPad = 24;                             // zero bytes appended to the video decoder's output
constexpr size_t kReserveCap = size_t(128) << 20;       // cap on the up-front reservation for the decoder's output
constexpr size_t kReserveSlack = size_t(64) << 10;      // room for the decoder to overshoot `old` without a realloc

constexpr uint8_t kKind = 1;                            // extended records only
constexpr uint8_t kCodec = 4;
constexpr uint32_t kOption = 0xBCBA7B89u;               // patch mode (bit 31) with the one supported parameter set
constexpr int32_t kDedupFlag = -2;

constexpr unsigned kMaxAutoThreads = 32;                // default: hardware threads, at most this many
constexpr unsigned kMaxThreads = 256;                   // sanity cap for an explicit request
constexpr uint64_t kBudgetMin = uint64_t(1) << 30;      // default budget: 40% of MemAvailable, clamped to this range
constexpr uint64_t kBudgetMax = uint64_t(16) << 30;
constexpr uint64_t kBudgetFallback = uint64_t(2) << 30; // when /proc/meminfo cannot be read
constexpr uint64_t kJobSlack = uint64_t(64) << 10;

#ifdef ARCTHAW_XTOOL_BINK_BUDGET_BYTES   // test hook: force the admission path with a tiny budget
constexpr bool kBudgetOverride = true;
constexpr uint64_t kBudgetOverrideBytes = ARCTHAW_XTOOL_BINK_BUDGET_BYTES;
#else
constexpr bool kBudgetOverride = false;
constexpr uint64_t kBudgetOverrideBytes = 0;
#endif

#ifdef ARCTHAW_XTOOL_BINK_NO_STABLE_OUT   // test hook: exercise the path used with a library that lacks the stable-output mode
constexpr bool kTryStableOut = false;
#else
constexpr bool kTryStableOut = true;
#endif

inline uint32_t ld32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t ld64(const uint8_t* p) { return uint64_t(ld32(p)) | (uint64_t(ld32(p + 4)) << 32); }

// ---- I/O of the calling thread ----------------------------------------------------------------------------------------
class Io {
public:
    Io(const std::function<size_t(void*, size_t)>& r, const std::function<bool(const void*, size_t)>& w)
        : read_(r), write_(w) {}

    std::string err;   // first error only

    // Always returns false so callers can `return io.fail(...)`.
    bool fail(const char* msg) {
        if (err.empty()) err = msg;
        return false;
    }
    bool truncated(const char* what) {
        if (err.empty()) err = std::string("truncated input in ") + what;   // a callback fault recorded earlier wins
        return false;
    }

    // Reads up to n bytes (fewer only at end of input). Never reads more than asked for.
    size_t pull(void* dst, size_t n) {
        uint8_t* d = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < n) {
            size_t r = 0;
            try {
                r = read_(d + got, n - got);
            } catch (const std::bad_alloc&) {   // a fault of the input side: ordered like any other read error
                fail("out of memory");
                break;
            } catch (...) {
                fail("internal error");
                break;
            }
            if (r == 0) break;
            if (r > n - got) {
                fail("read callback returned more than requested");
                break;
            }
            got += r;
        }
        return got;
    }
    bool bytes(void* dst, size_t n, const char* what) { return pull(dst, n) == n ? true : truncated(what); }
    bool u8(uint8_t* v, const char* what) { return bytes(v, 1, what); }
    bool u32(uint32_t* v, const char* what) {
        uint8_t b[4];
        if (!bytes(b, 4, what)) return false;
        *v = ld32(b);
        return true;
    }
    bool i32(int32_t* v, const char* what) {
        uint32_t u;
        if (!u32(&u, what)) return false;
        *v = static_cast<int32_t>(u);
        return true;
    }
    bool i64(int64_t* v, const char* what) {
        uint8_t b[8];
        if (!bytes(b, 8, what)) return false;
        *v = static_cast<int64_t>(ld64(b));
        return true;
    }

    bool put(const void* p, size_t n) {
        if (n == 0) return true;
        if (!write_(p, n)) return fail("write callback failed");
        return true;
    }

    // Copies n raw bytes input -> output through the fixed buffer.
    bool copy(uint64_t n, const char* what) {
        uint8_t* b = buf();
        if (!b) return fail("out of memory");
        while (n) {
            const size_t step = static_cast<size_t>(std::min<uint64_t>(n, kIoBuf));
            if (pull(b, step) != step) return truncated(what);
            if (!put(b, step)) return false;
            n -= step;
        }
        return true;
    }
    bool skip(uint64_t n, const char* what) {
        uint8_t* b = buf();
        if (!b) return fail("out of memory");
        while (n) {
            const size_t step = static_cast<size_t>(std::min<uint64_t>(n, kIoBuf));
            if (pull(b, step) != step) return truncated(what);
            n -= step;
        }
        return true;
    }
    // Reads and discards everything up to the end of the input.
    bool drain() {
        uint8_t* b = buf();
        if (!b) return fail("out of memory");
        for (;;) {
            const size_t got = pull(b, kIoBuf);
            if (!err.empty()) return false;
            if (got < kIoBuf) return true;
        }
    }

private:
    uint8_t* buf() {
        if (!buf_) buf_.reset(new (std::nothrow) uint8_t[kIoBuf]);
        return buf_.get();
    }
    const std::function<size_t(void*, size_t)>& read_;
    const std::function<bool(const void*, size_t)>& write_;
    std::unique_ptr<uint8_t[]> buf_;
};

// ---- one stream record -------------------------------------------------------------------------------------------------
enum class JobState { Pending, Ok, Failed };

struct Job {
    std::unique_ptr<uint8_t[]> payload;   // `new_size` bytes: data | diff | i32 E; released by the worker when done
    std::unique_ptr<uint8_t[]> out;       // restored bytes (`old_size` of them) until the calling thread wrote them
    uint32_t old_size = 0;
    uint32_t new_size = 0;
    uint32_t data_len = 0;                // length of `data` inside the payload (set after the payload is read)
    uint64_t seq = 0;                     // position in the global stream order (set when published)
    uint64_t charge = 0;                  // budget charge while the job is queued or running (see job_charge)
    JobState state = JobState::Pending;   // guarded by Pool::m_
};

// Estimated working set of one restoration: the payload, the reference (decoder output), the patched output and
// slack for the decoder's scratch. Measured on the largest real streams: payload + 2 x output.
uint64_t job_charge(uint32_t old_size, uint32_t new_size) {
    return 2 * uint64_t(old_size) + std::max(old_size, new_size) + kJobSlack;
}

// What a restored stream keeps in the budget until it has been written: its output, plus the bookkeeping that goes with
// it (so that endless tiny streams behind a slow one cannot be read ahead for free). Never above job_charge().
uint64_t held_output(const Job& j) { return uint64_t(j.old_size) + kOpSlack; }

struct Worker {
    ZSTD_DCtx* dctx = nullptr;
    Worker() = default;
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    ~Worker() {
        if (dctx) ZSTD_freeDCtx(dctx);
    }
};

// Window limit for the patch: floor(log2(len(base))) + 2, kept inside the library's bounds (an empty base counts as 1).
int patch_window_log(size_t base_len) {
    int lg = 0;
    for (size_t v = base_len; v > 1; v >>= 1) lg++;
    int w = lg + 2;
    const ZSTD_bounds b = ZSTD_dParam_getBounds(ZSTD_d_windowLogMax);
    if (!ZSTD_isError(b.error)) w = std::min(std::max(w, b.lowerBound), b.upperBound);
    return w;
}

// Applies the zstd patch `diff` to the reference `prefix` and stores exactly `old` bytes into job.out.
bool apply_patch(Worker& w, const std::vector<uint8_t>& prefix, size_t base_len, const uint8_t* diff, size_t flen,
                 Job& job, std::string* err) {
    const size_t old = job.old_size;

    // One spare byte: a patch that yields more than `old` bytes shows up as pos == old + 1, whatever the library does
    // with internal buffering.
    std::unique_ptr<uint8_t[]> out(new (std::nothrow) uint8_t[old + 1]);
    if (!out) {
        *err = "out of memory";
        return false;
    }

    if (!w.dctx) w.dctx = ZSTD_createDCtx();
    if (!w.dctx) {
        *err = "out of memory";
        return false;
    }
    ZSTD_DCtx* d = w.dctx;
    struct Reset {   // drops the reference to the prefix (about to be freed) whatever way we leave
        ZSTD_DCtx* d;
        ~Reset() { ZSTD_DCtx_reset(d, ZSTD_reset_session_only); }
    } reset{d};
    // A previous stream may have been abandoned in the middle of a frame (it may lack its final block): start clean.
    ZSTD_DCtx_reset(d, ZSTD_reset_session_and_parameters);
    if (ZSTD_isError(ZSTD_DCtx_setParameter(d, ZSTD_d_windowLogMax, patch_window_log(base_len)))) {
        *err = "patch decoder setup failed";
        return false;
    }
    // Decode straight into the destination buffer (no window buffer, no copy) when the library supports it.
    const bool stable = kTryStableOut && !ZSTD_isError(ZSTD_DCtx_setParameter(d, ZSTD_d_stableOutBuffer, 1));
    if (ZSTD_isError(ZSTD_DCtx_refPrefix(d, prefix.data(), prefix.size()))) {
        *err = "patch decoder setup failed";
        return false;
    }

    ZSTD_inBuffer in{diff, flen, 0};
    ZSTD_outBuffer ob{out.get(), old + 1, 0};
    size_t r;
    for (;;) {
        const size_t ip = in.pos, op = ob.pos;
        r = ZSTD_decompressStream(d, &ob, &in);
        if (ZSTD_isError(r)) {
            *err = std::string("patch decode failed: ") + ZSTD_getErrorName(r);
            return false;
        }
        if (r == 0) break;   // frame complete
        if (in.pos == in.size) {
            // All input consumed without the frame being marked complete (it may lack the final empty block). The
            // library may still hold decoded bytes it could not flush yet (only without the stable-output mode).
            while (!stable && ob.pos < ob.size) {
                const size_t before = ob.pos;
                ZSTD_inBuffer none{nullptr, 0, 0};
                r = ZSTD_decompressStream(d, &ob, &none);
                if (ZSTD_isError(r)) {
                    *err = std::string("patch decode failed: ") + ZSTD_getErrorName(r);
                    return false;
                }
                if (r == 0 || ob.pos == before) break;
            }
            break;
        }
        if (in.pos == ip && ob.pos == op) {   // input left but nothing moves: do not spin
            *err = "patch decode stalled";
            return false;
        }
    }
    if (r == 0 && in.pos != in.size) {
        *err = "unexpected bytes after the patch frame";
        return false;
    }
    if (ob.pos != old) {
        *err = "patch length mismatch";
        return false;
    }
    job.out = std::move(out);
    return true;
}

bool restore_impl(Worker& w, Job& job, std::string* err) {
    const uint8_t* p = job.payload.get();
    const size_t dlen = job.data_len;                           // set by the reader: dlen + E + 4 == new_size
    const size_t flen = size_t(job.new_size) - 4 - dlen;
    const uint8_t* diff = p + dlen;

    if (flen == 0) {   // not a zstd frame at all
        *err = "empty patch";
        return false;
    }
    // A frame that declares a content size other than `old` can only end in a length mismatch (the library checks the
    // declared size against what it decodes): say so before spending time on the video and before allocating the
    // output (a hostile `old` would otherwise get its buffer first).
    {
        const unsigned long long cs = ZSTD_getFrameContentSize(diff, flen);
        if (cs != ZSTD_CONTENTSIZE_UNKNOWN && cs != ZSTD_CONTENTSIZE_ERROR && cs != job.old_size) {
            *err = "patch length mismatch";
            return false;
        }
    }

    // Step 1: the video decoder. The reservation lets the 24 pad bytes go on without moving a ~75 MB string.
    std::vector<uint8_t> prefix;
    prefix.reserve(std::min<size_t>(job.old_size, kReserveCap) + kReserveSlack + kPad);
    {
        std::string m;
        if (!bink_decode(p, dlen, &prefix, &m)) {
            *err = "video decode failed: " + m;
            return false;
        }
    }
    // Step 2: prefix = base followed by 24 zero bytes (resize value-initialises the new elements).
    const size_t base_len = prefix.size();
    prefix.resize(base_len + kPad);

    // Step 3: the patch.
    return apply_patch(w, prefix, base_len, diff, flen, job, err);
}

// Never throws.
bool restore(Worker& w, Job& job, std::string* err) noexcept {
    try {
        return restore_impl(w, job, err);
    } catch (const std::bad_alloc&) {
        try {
            *err = "out of memory";
        } catch (...) {
        }
    } catch (...) {
        try {
            *err = "internal error";
        } catch (...) {
        }
    }
    return false;
}

// ---- the worker pool -----------------------------------------------------------------------------------------------------
// One FIFO of jobs for the whole input (across chunks); the workers claim them in order. Two sums are kept, both in
// bytes of estimated memory, both guarded by m_:
//   reserved_  what the calling thread has read ahead and not yet written: per stream its charge (working set) until
//              it is restored, then its output; plus the buffered gaps. This is what read-ahead is limited by (the
//              queued streams count with the working set they will need, so they cannot starve the workers).
//   active_    the part of it that exists as running work or as unwritten output: what a worker checks before it starts
//              a job. Normally the check passes (reserved_ is below the budget already); it only matters when the
//              oldest chunk, which is always read completely, is larger than the budget.
class Pool {
public:
    Pool(unsigned workers, uint64_t budget) : want_(workers), budget_(budget) {}
    ~Pool() { shutdown(); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    // Starts the threads on first use. True if at least one is running.
    bool start() {
        if (!threads_.empty()) return true;
        try {
            threads_.reserve(want_);
            for (unsigned i = 0; i < want_; i++) threads_.emplace_back(&Pool::worker_main, this);
        } catch (...) {
        }
        return !threads_.empty();
    }

    // ---- calling thread ----
    // The job's payload is complete (seq, charge and sizes are set, the charge is reserved): queue it.
    void publish(Job* j) {
        {
            std::lock_guard<std::mutex> lk(m_);
            pending_.push_back(j);
        }
        cv_work_.notify_one();
    }
    void reserve(uint64_t n) {
        std::lock_guard<std::mutex> lk(m_);
        reserved_ += n;
    }
    void unreserve(uint64_t n) {
        std::lock_guard<std::mutex> lk(m_);
        reserved_ -= n;
    }
    bool fits(uint64_t extra) {
        std::lock_guard<std::mutex> lk(m_);
        return reserved_ + extra <= budget_;
    }
    JobState poll(const Job& j) {
        std::lock_guard<std::mutex> lk(m_);
        return j.state;
    }
    JobState wait_done(const Job& j) {
        std::unique_lock<std::mutex> lk(m_);
        cv_done_.wait(lk, [&] { return j.state != JobState::Pending; });
        return j.state;
    }
    // Blocks until `head` is finished or `extra` more bytes fit into the budget.
    void wait_room(const Job& head, uint64_t extra) {
        std::unique_lock<std::mutex> lk(m_);
        cv_done_.wait(lk, [&] { return head.state != JobState::Pending || reserved_ + extra <= budget_; });
    }
    // The calling thread wrote (and freed) the output of job j; jobs are written in sequence order.
    void release(const Job& j) {
        {
            std::lock_guard<std::mutex> lk(m_);
            reserved_ -= held_output(j);
            active_ -= held_output(j);
            released_ = j.seq + 1;
        }
        cv_work_.notify_all();
    }
    // Jobs with a sequence number >= seq will never be written: do not spend work on them.
    void cancel_from(uint64_t seq) {
        {
            std::lock_guard<std::mutex> lk(m_);
            cancel_seq_ = std::min(cancel_seq_, seq);
        }
        cv_work_.notify_all();
    }
    // The message of the lowest failed job.
    std::string error() {
        std::lock_guard<std::mutex> lk(m_);
        return err_;
    }

private:
    static constexpr uint64_t kNone = std::numeric_limits<uint64_t>::max();

    // Under m_. Will nobody ever look at this job's result?
    bool skipped(const Job& j) const { return (fail_seq_ != kNone && j.seq > fail_seq_) || j.seq >= cancel_seq_; }

    // Under m_. May the job be started now?
    bool admit(const Job& j) const {
        if (j.seq == released_) return true;   // the oldest unwritten stream always may
        return active_ + j.charge <= budget_;
    }

    void worker_main() {
        Worker w;
        std::unique_lock<std::mutex> lk(m_);
        for (;;) {
            cv_work_.wait(lk, [&] {
                return quit_ || (!pending_.empty() && (skipped(*pending_.front()) || admit(*pending_.front())));
            });
            if (quit_) return;
            Job* job = pending_.front();
            pending_.pop_front();
            if (skipped(*job)) {
                reserved_ -= job->charge;
                lk.unlock();
                job->payload.reset();
                lk.lock();
                job->state = JobState::Failed;
                cv_done_.notify_all();
                continue;
            }
            active_ += job->charge;
            lk.unlock();

            std::string msg;
            const bool ok = restore(w, *job, &msg);
            job->payload.reset();

            lk.lock();
            if (ok) {
                reserved_ -= job->charge - held_output(*job);   // the output stays held until it has been written
                active_ -= job->charge - held_output(*job);
                job->state = JobState::Ok;
            } else {
                reserved_ -= job->charge;
                active_ -= job->charge;
                job->state = JobState::Failed;
                if (job->seq < fail_seq_) {
                    fail_seq_ = job->seq;
                    err_ = std::move(msg);
                }
            }
            cv_done_.notify_all();
            cv_work_.notify_all();   // budget was freed
        }
    }

    void shutdown() noexcept {
        try {
            {
                std::lock_guard<std::mutex> lk(m_);
                quit_ = true;
            }
            cv_work_.notify_all();
        } catch (...) {
        }
        for (std::thread& t : threads_)
            if (t.joinable()) t.join();
    }

    const unsigned want_;
    const uint64_t budget_;
    std::vector<std::thread> threads_;

    std::mutex m_;                       // guards everything below and every Job::state
    std::condition_variable cv_work_;    // workers: work or budget became available, or quit
    std::condition_variable cv_done_;    // calling thread: a job finished or budget was freed
    std::deque<Job*> pending_;           // published, not yet claimed, in sequence order
    uint64_t reserved_ = 0;
    uint64_t active_ = 0;
    uint64_t released_ = 0;              // jobs [0, released_) have been written
    uint64_t fail_seq_ = kNone;          // lowest failed job
    uint64_t cancel_seq_ = kNone;        // jobs from here on are not wanted
    std::string err_;                    // message of the job fail_seq_
    bool quit_ = false;
};

// ---- parsing and output, calling thread -----------------------------------------------------------------------------------

// Reads one stream's payload into its own buffer and checks the trailing correction size.
bool read_payload(Io& io, Job& j) {
    const size_t n = j.new_size;   // >= 4, checked with the header
    std::unique_ptr<uint8_t[]> buf;
    if (n <= kEagerPayload) {
        buf.reset(new (std::nothrow) uint8_t[n]);
        if (!buf) return io.fail("out of memory");
        if (io.pull(buf.get(), n) != n) return io.truncated("stream payload");
    } else {
        // Not a size real data has: do not trust the header, let the buffer grow as the bytes arrive.
        size_t cap = 0, got = 0;
        while (got < n) {
            if (got == cap) {
                const size_t ncap = cap ? (cap > n / 2 ? n : cap * 2) : std::min(n, kFirstGrow);
                std::unique_ptr<uint8_t[]> nb(new (std::nothrow) uint8_t[ncap]);
                if (!nb) return io.fail("out of memory");
                if (got) std::memcpy(nb.get(), buf.get(), got);
                buf = std::move(nb);
                cap = ncap;
            }
            const size_t step = cap - got;
            if (io.pull(buf.get() + got, step) != step) return io.truncated("stream payload");
            got += step;
        }
    }
    const int32_t e = static_cast<int32_t>(ld32(buf.get() + n - 4));
    if (e < 0 || uint32_t(e) > n - 4) return io.fail("bad extended correction size");
    j.data_len = static_cast<uint32_t>(n - 4 - size_t(e));
    j.payload = std::move(buf);
    return true;
}

// File header: "XTL0", i32 depth, u8 method length + method text (ignored), i32 resource count (must be 1) and the
// one resource (u8 name length, name, i32 size 0..1 MiB, data; all ignored), i32 dedup flag (-2), u8 compressed flag (0).
bool read_file_header(Io& io) {
    uint8_t magic[4];
    if (!io.bytes(magic, 4, "file header")) return false;
    if (std::memcmp(magic, "XTL0", 4) != 0) return io.fail("bad magic");
    int32_t depth;
    if (!io.i32(&depth, "file header")) return false;
    if (depth < 1) return io.fail("bad depth");
    uint8_t mlen;
    if (!io.u8(&mlen, "file header")) return false;
    if (!io.skip(mlen, "file header")) return false;

    int32_t nres;
    if (!io.i32(&nres, "file header")) return false;
    if (nres != 1) return io.fail("unsupported: resources");   // exactly one is the form this variant has
    {
        uint8_t nlen;
        if (!io.u8(&nlen, "resource")) return false;
        if (!io.skip(nlen, "resource")) return false;
        int32_t size;
        if (!io.i32(&size, "resource")) return false;
        if (size < 0 || size > kMaxResource) return io.fail("bad resource size");
        if (!io.skip(uint32_t(size), "resource")) return false;
    }

    int32_t dedup;
    if (!io.i32(&dedup, "file header")) return false;
    if (dedup != kDedupFlag) return io.fail("unsupported: dedup flag");
    uint8_t comp;
    if (!io.u8(&comp, "file header")) return false;
    if (comp != 0) return io.fail("unsupported: compressed container");
    return true;
}

struct Hdr {
    uint32_t old_size;
    uint32_t new_size;
};

// One output operation, in input order: raw bytes (a gap or the tail) or the restored bytes of a job.
struct Op {
    Job* job = nullptr;                   // set: a stream
    std::unique_ptr<uint8_t[]> data;      // else: `size` raw bytes
    size_t size = 0;
    uint64_t charge = 0;                  // reserved for the raw bytes
};

class Engine {
public:
    Engine(Io& io, unsigned workers, uint64_t budget) : io_(io), pool_(workers, budget) {}

    // True on success. On failure io_.err holds the error of the first failing step in input order.
    bool run() {
        if (decode_file()) return true;
        if (wfail_) return false;   // a write or a restoration failed: nothing after it counts
        // An input error: everything that precedes it in the sequence is still owed to the output, and a failure of
        // one of those steps would have come first.
        std::string rd = std::move(io_.err);
        io_.err.clear();
        if (!flush()) return false;
        io_.err = rd.empty() ? std::string("decode failed") : rd;
        return false;
    }

private:
    bool decode_file() {
        if (!read_file_header(io_)) return false;
        for (;;) {
            int32_t res;
            if (!io_.i32(&res, "chunk header")) return false;
            if (res != 0) return io_.fail("unsupported: resources");
            int32_t n;
            if (!io_.i32(&n, "chunk header")) return false;
            if (n < 0) break;   // end marker
            if (uint32_t(n) > kMaxStreamsPerChunk) return io_.fail("too many streams in chunk");
            if (!run_chunk(uint32_t(n))) return false;
        }
        if (!flush()) return false;
        return io_.drain();   // the producer must not be left blocked on a full pipe
    }

    //   i32 N (already read)  i64 block size  N x 18-byte header  payload block  N x (u32 G, G bytes)  u32 T, T bytes
    bool run_chunk(uint32_t n) {
        int64_t blk;
        if (!io_.i64(&blk, "chunk header")) return false;
        if (blk < 0 || blk > kMaxBlockSize) return io_.fail("bad block size");

        // Stream headers, parsed and validated in small batches (a truncated input fails before we allocate much).
        std::vector<Hdr> hdrs;
        hdrs.reserve(std::min<size_t>(n, kHdrBatch));
        uint64_t sum = 0;
        uint8_t raw[kHdrBatch * kHdrSize];
        for (size_t done = 0; done < n;) {
            const size_t cnt = std::min<size_t>(kHdrBatch, n - done);
            if (!io_.bytes(raw, cnt * kHdrSize, "stream headers")) return false;
            for (size_t i = 0; i < cnt; i++) {
                const uint8_t* r = raw + i * kHdrSize;
                const uint8_t kind = r[0];
                const int32_t old_sz = static_cast<int32_t>(ld32(r + 1));
                const int32_t new_sz = static_cast<int32_t>(ld32(r + 5));
                // r[9..12] = resource: ignored
                const uint8_t codec = r[13];
                const uint32_t option = ld32(r + 14);
                if (kind != kKind) return io_.fail("unsupported stream kind");
                if (old_sz < 0 || new_sz < 0) return io_.fail("negative stream size");
                if (codec != kCodec) return io_.fail("unsupported codec index");
                if (option != kOption) return io_.fail("unsupported stream option");
                if (new_sz < 4) return io_.fail("extended stream shorter than 4 bytes");
                hdrs.push_back(Hdr{uint32_t(old_sz), uint32_t(new_sz)});
                sum += uint32_t(new_sz);   // at most 1e6 * 2^31: no overflow in 64 bits
            }
            done += cnt;
        }
        if (sum != uint64_t(blk)) return io_.fail("block size does not match stream headers");
        if (!hdrs.empty() && !pool_.start()) return io_.fail("cannot start worker threads");

        const uint64_t first_seq = next_seq_;
        size_t pushed = 0;   // streams of this chunk that have their output operation
        if (chunk_body(hdrs, &pushed)) return true;
        // Streams that will never be written (their gap or an earlier payload could not be read) need no work.
        if (!wfail_) pool_.cancel_from(first_seq + pushed);
        return false;
    }

    bool chunk_body(const std::vector<Hdr>& hdrs, size_t* pushed) {
        // Payload block: every payload is read before the first gap; restoration starts as soon as one is complete.
        std::vector<Job*> cj;
        cj.reserve(hdrs.size());
        for (const Hdr& h : hdrs) {
            const uint64_t charge = job_charge(h.old_size, h.new_size);
            if (!make_room(charge)) return false;
            jobs_.emplace_back();
            Job& j = jobs_.back();
            j.old_size = h.old_size;
            j.new_size = h.new_size;
            j.charge = charge;
            pool_.reserve(charge);
            if (!read_payload(io_, j)) {
                jobs_.pop_back();   // never published: no worker knows it
                return false;
            }
            j.seq = next_seq_++;
            pool_.publish(&j);
            cj.push_back(&j);
        }

        // Output order: gap_i, stream i, ..., tail. The gaps follow the payload block in the input, in order.
        for (size_t i = 0; i < cj.size(); i++) {
            uint32_t gap;
            if (!io_.u32(&gap, "gap length")) return false;
            if (!read_gap(gap, "gap")) return false;
            Op op;
            op.job = cj[i];
            ops_.push_back(std::move(op));
            *pushed = i + 1;
        }
        uint32_t tail;
        if (!io_.u32(&tail, "tail length")) return false;
        return read_gap(tail, "tail");
    }

    // Reads `g` raw bytes (a gap or the tail) and queues them for output.
    bool read_gap(uint32_t g, const char* what) {
        if (g == 0) return true;
        if (g > kGapCap) {
            // Not buffered: write everything before it, then copy through (as a plain filter would).
            if (!flush()) return false;
            return io_.copy(g, what);
        }
        if (!make_room(uint64_t(g) + kOpSlack)) return false;
        std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[g]);
        if (!buf) return io_.fail("out of memory");
        size_t got = 0;
        bool ok = true;
        while (got < g) {
            const size_t step = std::min<size_t>(g - got, kIoBuf);
            if (io_.pull(buf.get() + got, step) != step) {
                ok = false;
                break;
            }
            got += step;
        }
        // A short gap: the steps that did arrive complete are still written before the error, as when copying through.
        if (got) push_bytes(std::move(buf), got);
        return ok ? true : io_.truncated(what);
    }

    void push_bytes(std::unique_ptr<uint8_t[]> data, size_t size) {
        Op op;
        op.data = std::move(data);
        op.size = size;
        op.charge = uint64_t(size) + kOpSlack;
        pool_.reserve(op.charge);
        ops_.push_back(std::move(op));
    }

    bool wfail() {
        wfail_ = true;
        return false;
    }

    // Writes the operations at the head of the queue while they are ready (if `all`, waits for each one). False when a
    // write or a restoration failed (io_.err is set, wfail_ too).
    bool drain_ready(bool all) {
        while (!ops_.empty()) {
            Op& op = ops_.front();
            if (op.job) {
                Job& j = *op.job;
                const JobState st = all ? pool_.wait_done(j) : pool_.poll(j);
                if (st == JobState::Pending) return true;
                if (st == JobState::Failed) {
                    const std::string m = pool_.error();
                    if (io_.err.empty()) io_.err = m.empty() ? std::string("stream restoration failed") : m;
                    return wfail();
                }
                if (!io_.put(j.out.get(), j.old_size)) return wfail();
                j.out.reset();
                pool_.release(j);
                jobs_.pop_front();   // jobs are written in order: this is the oldest one
            } else {
                for (size_t off = 0; off < op.size;) {
                    const size_t step = std::min(op.size - off, kIoBuf);
                    if (!io_.put(op.data.get() + off, step)) return wfail();
                    off += step;
                }
                pool_.unreserve(op.charge);
            }
            ops_.pop_front();
        }
        return true;
    }

    bool flush() { return drain_ready(true); }

    // Called before every allocation of `extra` bytes that is charged to the budget: write what is ready and, while
    // the budget is exceeded and something is still queued, wait for the head. With nothing queued it never waits (the
    // oldest chunk must be read completely before anything of it can be written).
    bool make_room(uint64_t extra) {
        for (;;) {
            if (!drain_ready(false)) return false;
            if (ops_.empty() || pool_.fits(extra)) return true;
            pool_.wait_room(*ops_.front().job, extra);   // the head is a stream that is not finished
        }
    }

    Io& io_;
    std::deque<Job> jobs_;   // published or about to be, not yet written; oldest first; addresses are stable
    std::deque<Op> ops_;
    uint64_t next_seq_ = 0;
    bool wfail_ = false;
    Pool pool_;   // declared last: destroyed (threads joined) before the job table and the queue go away
};

// Default memory budget: 40% of the memory the kernel reports as available, within [kBudgetMin, kBudgetMax]; a fixed
// value when /proc/meminfo cannot be read.
uint64_t default_budget() {
    uint64_t avail = 0;
    if (FILE* f = std::fopen("/proc/meminfo", "r")) {
        char line[256];
        while (std::fgets(line, sizeof line, f)) {
            unsigned long long kb = 0;
            if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
                avail = uint64_t(kb) * 1024;
                break;
            }
        }
        std::fclose(f);
    }
    if (avail == 0) return kBudgetFallback;
    return std::min(kBudgetMax, std::max(kBudgetMin, avail / 5 * 2));
}

}  // namespace

bool xtool_bink_decode(const std::function<size_t(void*, size_t)>& read,
                       const std::function<bool(const void*, size_t)>& write,
                       std::string* err, unsigned threads) {
    unsigned n = threads;
    if (n == 0) {
        n = std::thread::hardware_concurrency();
        if (n == 0) n = 1;
        n = std::min(n, kMaxAutoThreads);
    }
    n = std::min(n, kMaxThreads);
    const uint64_t budget = kBudgetOverride ? kBudgetOverrideBytes : default_budget();

    bool ok = false;
    std::string msg;
    try {
        Io io(read, write);
        {
            Engine engine(io, n, budget);   // its threads are joined when it goes away, before `io` does
            try {
                ok = engine.run();
            } catch (const std::bad_alloc&) {
                io.fail("out of memory");
                ok = false;
            } catch (...) {
                io.fail("internal error");
                ok = false;
            }
        }
        msg = io.err;
    } catch (...) {
        ok = false;
        msg = "internal error";
    }
    if (!ok && err) {
        try {
            *err = msg.empty() ? std::string("decode failed") : msg;
        } catch (...) {
        }
    }
    return ok;
}

}  // namespace arcthaw
