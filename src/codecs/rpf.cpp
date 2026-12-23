// Decoder for the "rpf" container stage (stream version 2, stage 2), see docs/specs/rpf.md.
//
// The input is a header, a sequence of independent frames and a terminator. A frame carries a "map" of records and
// three lanes of bytes (raw bytes, recipes, plaintexts). Walking the map re-creates the frame's original bytes:
//   raw record   - copied from the raw lane,
//   zero run     - a count of zero bytes,
//   coded record - a deflate-compressed region that was replaced by its plaintext; it is re-created either verbatim
//                  (recipe size 0), by re-compressing with libdeflate level 12 (recipe size 1, the common case) or by
//                  the preflate re-encoder from correction data (recipe size >= 3).
//
// Threading model (the classic ordered pipeline):
//   reader  (the calling thread)  reads a frame, checks its sizes and body CRC, parses the map and the lane layout,
//                                 then queues it;
//   workers (`threads` of them)   re-create the frame's output bytes and verify the expanded-frame CRC;
//   writer  (one extra thread)    hands finished frames to the write callback strictly in input order.
// Memory in flight (queued frame bodies plus outputs not yet written) is bounded: the reader blocks when the budget
// is used up. Frames are linked into two intrusive lists (decode queue, output order) so that queueing a frame can
// never throw: there is no state in which a frame is half-queued and nobody will ever finish it.
//
// Failure handling: a frame that fails is marked failed; the writer writes every frame before it and then stops at
// the failed one, so the written prefix and the error message do not depend on the thread count. Once any frame has
// failed, the reader stops reading and workers skip later frames. The writer's exit sets `abort`, which wakes and
// ends every thread; rpf_decode joins all of them before it returns.
#include "rpf.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "preflate_reencoder.h"

namespace arcthaw {
namespace {

// ---- limits from the specification ------------------------------------------------------------------------------
constexpr uint32_t kMaxMapLen = 0x1000;           // f1
constexpr uint32_t kMaxFrameOut = 0x800000;       // f2
constexpr uint32_t kMaxFramePlain = 0x1000000;    // f5
constexpr uint64_t kBodySlack = 0xA00;            // L <= f1 + f2 + f5 + slack
constexpr size_t kMaxRecords = 512;
constexpr uint32_t kWideOut = 0x80000;            // f2 above this ...
constexpr uint32_t kWidePlain = 0x200000;         // ... or f5 above this makes the frame "wide"
constexpr uint32_t kMaxRecA = 0x800000;           // original size of one record
constexpr uint32_t kMaxRecB = 0x1000000;          // plaintext size of one coded record
constexpr uint32_t kMinCodedA = 8;
constexpr uint32_t kKeyRecord = 0xFFFFFFFFu;
constexpr int kLevel = 12;                        // libdeflate level of recipe size 1

// ---- implementation choices (the specification is silent) -------------------------------------------------------
constexpr unsigned kMaxAutoThreads = 32;          // spec: default is the hardware thread count, at most 32
constexpr unsigned kMaxThreads = 256;             // sanity cap for an explicit request
// Memory in flight is capped at a multiple of the worker count (the reader is much faster than the workers, so the
// cap is what actually gets used): a few frames per worker are enough to hide frame-to-frame jitter.
constexpr size_t kBudgetPerThread = size_t(16) << 20;
constexpr size_t kBudgetMin = size_t(64) << 20;
constexpr size_t kBudgetMax = size_t(1) << 30;    // spec: about 1 GiB of frame data in flight at most
constexpr size_t kMaxJobsInFlight = 4096;         // also bounds the per-frame bookkeeping for tiny frames

constexpr uint8_t kMagic[7] = {0x52, 0x50, 0x46, 0x39, 0x50, 0x43, 0x1A};

inline uint32_t ld32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Thrown only by the read helper when the callback misbehaves (returns more than it was asked for).
struct Fail {
    const char* msg;
};

// ---- parsed frame ---------------------------------------------------------------------------------------------------
struct Rec {
    uint8_t type = 0;          // 0 raw, 1 zero run, 2 coded
    uint32_t a = 0;            // original size
    uint32_t b = 0;            // coded: plaintext size
    uint32_t r = 0;            // coded: recipe size
    uint32_t raw_off = 0;      // raw: offset of the bytes inside the body
    uint32_t plain_off = 0;    // coded: offset of the plaintext (r == 0: of the verbatim original bytes)
    uint32_t recipe_off = 0;   // coded with r >= 3: offset of the recipe
};

// A frame travelling through the pipeline. All fields after the parse are owned by one thread at a time; the
// hand-over points are the queue operations under Shared::m.
struct Job {
    Job* next_order = nullptr;           // writer order (singly linked, oldest first)
    Job* next_todo = nullptr;            // decode queue
    uint64_t seq = 0;
    uint32_t f1 = 0, f2 = 0, f4 = 0;     // map length, output size, expanded-frame CRC
    uint32_t raw_len = 0;                // size of the raw lane
    size_t body_charge = 0, out_charge = 0;
    std::unique_ptr<uint8_t[]> body;     // map, raw lane, recipe sizes, recipes, plaintexts
    std::vector<Rec> recs;
    std::unique_ptr<uint8_t[]> out;      // the frame's output, f2 bytes
    bool done = false;                   // under Shared::m
    const char* err = nullptr;           // set when done and failed; always a string literal
};

struct Shared {
    Shared(const std::function<size_t(void*, size_t)>& r, const std::function<bool(const void*, size_t)>& w)
        : read(r), write(w) {}
    ~Shared() {
        while (order_head) {
            Job* n = order_head->next_order;
            delete order_head;
            order_head = n;
        }
    }
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;

    const std::function<size_t(void*, size_t)>& read;
    const std::function<bool(const void*, size_t)>& write;
    size_t budget = kBudgetMin;

    std::mutex m;                        // guards everything below
    std::condition_variable cv_work;     // workers: a job was queued, or the reader has finished, or abort
    std::condition_variable cv_writer;   // writer: a job is done, or the reader has finished, or abort
    std::condition_variable cv_reader;   // reader: budget was released, or a failure / abort happened
    Job* order_head = nullptr;
    Job* order_tail = nullptr;
    Job* todo_head = nullptr;
    Job* todo_tail = nullptr;
    size_t inflight_bytes = 0;           // charged: body from admission until decoded, output until written
    size_t inflight_jobs = 0;
    uint64_t stop_after = std::numeric_limits<uint64_t>::max();   // lowest sequence number known to have failed
    bool reader_end = false;             // the reader has queued everything it will ever queue
    bool reader_ok = false;              //   ... and it ended cleanly (terminator seen, nothing after it)
    const char* reader_err = nullptr;
    bool abort = false;                  // everybody leaves
    bool final_ok = false;               // result, written by the writer just before it sets abort
    const char* final_err = nullptr;
};

// ---- varint (unsigned LEB128, at most 5 bytes, shortest form only) ---------------------------------------------------
// Reads from p[pos..end). Returns nullptr on success, else a message.
const char* get_varint(const uint8_t* p, size_t* pos, size_t end, uint32_t* out) {
    uint64_t v = 0;
    for (int i = 0; i < 5; i++) {
        if (*pos >= end) return "truncated varint";
        const uint8_t b = p[(*pos)++];
        v |= uint64_t(b & 0x7F) << (7 * i);
        if (!(b & 0x80)) {
            if (i > 0 && b == 0) return "varint not in shortest form";   // a trailing zero group adds nothing
            if (v > 0xFFFFFFFFull) return "varint does not fit in 32 bits";
            *out = uint32_t(v);
            return nullptr;
        }
    }
    return "varint longer than 5 bytes";
}

// ---- frame parsing (reader thread) ------------------------------------------------------------------------------------
// Body layout:  map (f1) | raw lane | recipe sizes (one varint per coded record) | recipes (r bytes for each r >= 3)
//               | plaintexts (B bytes for each coded record with r >= 1, A bytes for r == 0)
// The lanes must fill the body exactly. Fills job.recs with the absolute offset of every record's data.
const char* parse_frame(Job& job, uint32_t L, uint32_t f2, uint32_t f5) {
    const uint8_t* body = job.body.get();
    const uint32_t f1 = job.f1;
    if (f1 > L) return "map exceeds frame body";

    // The map: records back to back, exactly f1 bytes.
    size_t pos = 0;
    uint64_t sum_a = 0, sum_b = 0, raw_total = 0;
    while (pos < f1) {
        if (job.recs.size() >= kMaxRecords) return "too many records";
        uint32_t v;
        if (const char* e = get_varint(body, &pos, f1, &v)) return e;
        Rec rec;
        rec.type = uint8_t(v & 3);
        rec.a = v >> 2;
        if (rec.a == 0 || rec.a > kMaxRecA) return "record size out of range";
        if (rec.type == 3) return "unsupported record type";
        if (rec.type == 0) raw_total += rec.a;
        if (rec.type == 2) {
            if (const char* e = get_varint(body, &pos, f1, &rec.b)) return e;
            if (rec.b < 1 || rec.b > kMaxRecB) return "plaintext size out of range";
            if (rec.a < kMinCodedA) return "coded record too small";   // whatever its recipe size
            sum_b += rec.b;
        }
        sum_a += rec.a;
        job.recs.push_back(rec);
    }
    if (sum_a != f2) return "record sizes do not add up to the frame output size";
    if (sum_b != f5) return "plaintext sizes do not add up to the frame plaintext size";
    if ((f2 > kWideOut || f5 > kWidePlain) && (job.recs.size() != 1 || job.recs[0].type != 2))
        return "wide frame must hold exactly one coded record";

    // Raw lane directly after the map.
    const uint64_t raw_end = uint64_t(f1) + raw_total;
    if (raw_end > L) return "raw lane exceeds frame body";
    job.raw_len = uint32_t(raw_total);
    uint64_t raw_cursor = f1;
    for (Rec& rec : job.recs) {
        if (rec.type != 0) continue;
        rec.raw_off = uint32_t(raw_cursor);
        raw_cursor += rec.a;
    }

    // Recipe sizes, one per coded record. Size 2 is not supported; sizes 0 and 1 carry no recipe bytes.
    pos = size_t(raw_end);
    uint64_t recipe_total = 0;
    for (Rec& rec : job.recs) {
        if (rec.type != 2) continue;
        if (const char* e = get_varint(body, &pos, L, &rec.r)) return e;
        if (rec.r == 2) return "unsupported recipe size 2";
        if (rec.r >= 3) recipe_total += rec.r;
    }
    const uint64_t recipe_start = pos;
    const uint64_t plain_start = recipe_start + recipe_total;
    if (plain_start > L) return "recipe lane exceeds frame body";
    uint64_t recipe_cursor = recipe_start, plain_cursor = plain_start;
    for (Rec& rec : job.recs) {
        if (rec.type != 2) continue;
        if (rec.r >= 3) {
            rec.recipe_off = uint32_t(recipe_cursor);
            recipe_cursor += rec.r;
        }
        rec.plain_off = uint32_t(plain_cursor);
        plain_cursor += rec.r >= 1 ? rec.b : rec.a;   // recipe size 0: the original itself is stored
    }
    if (plain_cursor != L) return "lanes do not fill the frame body exactly";
    return nullptr;
}

// ---- frame decoding (worker threads) ------------------------------------------------------------------------------------
std::mutex& preflate_mutex() {
    static std::mutex m;   // process-wide: the re-encoder is not known to be thread safe
    return m;
}

struct Worker {
    libdeflate_compressor* comp = nullptr;   // one per worker, allocated on first use
    Worker() = default;
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    ~Worker() {
        if (comp) libdeflate_free_compressor(comp);
    }
};

// Re-creates the original bytes of one coded record into dst[0..rec.a).
const char* make_coded(const Job& job, const Rec& rec, Worker& w, uint8_t* dst) {
    const uint8_t* plain = job.body.get() + rec.plain_off;
    if (rec.r == 0) {   // stored verbatim; B is not used to read
        std::memcpy(dst, plain, rec.a);
        return nullptr;
    }
    if (rec.r == 1) {
        // zlib container (2-byte header, deflate data, big-endian Adler-32) at the fixed level. Compressing straight
        // into the destination with exactly A bytes available means "too big" shows up as 0 and "too small" as a
        // shorter count; both are a mismatch.
        if (!w.comp) {
            w.comp = libdeflate_alloc_compressor(kLevel);
            if (!w.comp) return "out of memory";
        }
        const size_t n = libdeflate_zlib_compress(w.comp, plain, rec.b, dst, rec.a);
        if (n != rec.a) return "re-compressed record has a different size than recorded";
        return nullptr;
    }
    // r >= 3: zlib header (2 bytes) + preflate correction data (r - 2 bytes).
    const uint8_t* recipe = job.body.get() + rec.recipe_off;
    const uint8_t h0 = recipe[0], h1 = recipe[1];
    if ((h0 & 0x0F) != 8 || (h0 >> 4) > 7 || (h1 & 0x20) != 0 || (unsigned(h0) * 256u + h1) % 31u != 0)
        return "bad zlib header in recipe";
    std::vector<unsigned char> diff(recipe + 2, recipe + rec.r);
    std::vector<unsigned char> input(plain, plain + rec.b);
    std::vector<unsigned char> deflate;
    bool ok;
    {
        std::lock_guard<std::mutex> lk(preflate_mutex());
        ok = preflate_reencode(deflate, diff, input);
    }
    if (!ok) return "preflate re-encoding failed";
    // record = H0 H1 | deflate bytes | Adler-32 of the plaintext, big-endian; A >= 8 so A - 6 cannot underflow
    if (deflate.size() != size_t(rec.a) - 6) return "re-encoded record has a different size than recorded";
    dst[0] = h0;
    dst[1] = h1;
    std::memcpy(dst + 2, deflate.data(), deflate.size());
    const uint32_t ad = uint32_t(adler32(1, plain, rec.b));
    uint8_t* t = dst + rec.a - 4;
    t[0] = uint8_t(ad >> 24);
    t[1] = uint8_t(ad >> 16);
    t[2] = uint8_t(ad >> 8);
    t[3] = uint8_t(ad);
    return nullptr;
}

// Builds the frame output by walking the map and checks the expanded-frame CRC, which covers the map bytes, the raw
// lane (both are the front of the body) and then every re-created coded record in order.
const char* decode_frame_impl(Job& job, Worker& w) {
    job.out.reset(new (std::nothrow) uint8_t[job.f2]);
    if (!job.out) return "out of memory";
    const uint8_t* body = job.body.get();
    uint8_t* out = job.out.get();
    uint32_t crc = uint32_t(crc32(0, body, job.f1 + job.raw_len));   // f1 + raw lane <= body length
    size_t pos = 0;
    for (const Rec& rec : job.recs) {
        uint8_t* dst = out + pos;   // pos + rec.a <= f2 because the record sizes add up to f2
        if (rec.type == 0) {
            std::memcpy(dst, body + rec.raw_off, rec.a);
        } else if (rec.type == 1) {
            std::memset(dst, 0, rec.a);
        } else {
            if (const char* e = make_coded(job, rec, w, dst)) return e;
            crc = uint32_t(crc32(crc, dst, rec.a));
        }
        pos += rec.a;
    }
    if (crc != job.f4) return "expanded frame CRC mismatch";
    return nullptr;
}

const char* decode_frame(Job& job, Worker& w) {
    try {
        return decode_frame_impl(job, w);
    } catch (const std::bad_alloc&) {
        return "out of memory";
    } catch (...) {
        return "internal error while decoding a frame";
    }
}

void worker_main(Shared& S) {
    Worker w;
    for (;;) {
        Job* job;
        bool skip;
        {
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_work.wait(lk, [&] { return S.abort || S.todo_head || S.reader_end; });
            if (S.abort || !S.todo_head) return;   // abort, or the reader is done and the queue is empty
            job = S.todo_head;
            S.todo_head = job->next_todo;
            if (!S.todo_head) S.todo_tail = nullptr;
            skip = job->seq > S.stop_after;   // an earlier frame failed: the writer will never get here
        }
        const char* err = skip ? "skipped" : decode_frame(*job, w);
        job->body.reset();   // not needed any more; only this worker touches the job right now
        {
            std::lock_guard<std::mutex> lk(S.m);
            S.inflight_bytes -= job->body_charge;
            job->body_charge = 0;
            job->err = err;
            job->done = true;
            if (err && !skip) S.stop_after = std::min(S.stop_after, job->seq);
        }
        S.cv_writer.notify_one();
        S.cv_reader.notify_one();
    }
}

// ---- writer thread --------------------------------------------------------------------------------------------------
void writer_main(Shared& S) {
    bool ok = false;
    const char* err = nullptr;
    for (;;) {
        std::unique_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_writer.wait(lk, [&] {
                return S.abort || (S.order_head && S.order_head->done) || (!S.order_head && S.reader_end);
            });
            if (S.abort) {
                err = "aborted";
                break;
            }
            if (!S.order_head) {   // everything written; the reader's verdict is the result
                ok = S.reader_ok;
                err = S.reader_err;
                break;
            }
            job.reset(S.order_head);
            S.order_head = job->next_order;
            if (!S.order_head) S.order_tail = nullptr;
        }
        if (job->err) {   // frames before this one are written; this one failed
            err = job->err;
            break;
        }
        bool wrote = false;
        try {
            wrote = S.write(job->out.get(), job->f2);
        } catch (...) {
        }
        if (!wrote) {
            err = "write callback failed";
            std::lock_guard<std::mutex> lk(S.m);
            S.stop_after = std::min(S.stop_after, job->seq);
            break;
        }
        {
            std::lock_guard<std::mutex> lk(S.m);
            S.inflight_bytes -= job->out_charge;
            S.inflight_jobs--;
        }
        S.cv_reader.notify_one();
    }
    {
        std::lock_guard<std::mutex> lk(S.m);
        S.final_ok = ok;
        S.final_err = err;
        S.abort = true;
    }
    S.cv_work.notify_all();
    S.cv_reader.notify_all();
}

// ---- reader (calling thread) ------------------------------------------------------------------------------------------------
// Reads exactly n bytes unless the input ends first; returns the count.
size_t read_full(Shared& S, void* dst, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t total = 0;
    while (total < n) {
        const size_t g = S.read(p + total, n - total);
        if (g == 0) break;
        if (g > n - total) throw Fail{"read callback returned more than requested"};
        total += g;
    }
    return total;
}

// Returns nullptr when the whole stream was read and queued, otherwise a message.
const char* read_stream(Shared& S) {
    uint8_t hdr[9];
    if (read_full(S, hdr, sizeof hdr) != sizeof hdr) return "truncated stream header";
    if (std::memcmp(hdr, kMagic, sizeof kMagic) != 0) return "bad magic";
    if (hdr[7] != 2) return "unsupported stream version";
    if (hdr[8] != 2) return "unsupported stream stage";

    for (uint64_t seq = 0;; seq++) {
        {
            std::lock_guard<std::mutex> lk(S.m);
            if (S.abort || S.stop_after != std::numeric_limits<uint64_t>::max()) return "stopped";
        }
        uint8_t fh[24];   // L, f1, f2, f3 (body CRC), f4 (expanded CRC), f5
        const size_t got = read_full(S, fh, 4);
        if (got == 0) return "stream ends without terminator";
        if (got != 4) return "truncated frame header";
        const uint32_t L = ld32(fh);
        if (L == 0) {   // terminator: nothing may follow
            uint8_t extra;
            if (read_full(S, &extra, 1) != 0) return "data after terminator";
            return nullptr;
        }
        if (L == kKeyRecord) return "key records are not supported";
        if (read_full(S, fh + 4, 20) != 20) return "truncated frame header";
        const uint32_t f1 = ld32(fh + 4), f2 = ld32(fh + 8), f3 = ld32(fh + 12), f4 = ld32(fh + 16),
                       f5 = ld32(fh + 20);
        if (f1 > kMaxMapLen) return "map length out of range";
        if (f2 > kMaxFrameOut) return "frame output size out of range";
        if (f5 > kMaxFramePlain) return "frame plaintext size out of range";
        if (uint64_t(L) > uint64_t(f1) + f2 + f5 + kBodySlack) return "body length out of range";

        std::unique_ptr<Job> job(new (std::nothrow) Job);
        if (!job) return "out of memory";
        job->seq = seq;
        job->f1 = f1;
        job->f2 = f2;
        job->f4 = f4;
        job->body_charge = L;
        job->out_charge = f2;

        // Admission: wait until the frame fits into the memory budget (a frame is always admitted when nothing else
        // is in flight, so a single large frame cannot deadlock).
        {
            const size_t need = size_t(L) + f2;
            std::unique_lock<std::mutex> lk(S.m);
            S.cv_reader.wait(lk, [&] {
                return S.abort || S.stop_after != std::numeric_limits<uint64_t>::max() || S.inflight_jobs == 0 ||
                       (S.inflight_jobs < kMaxJobsInFlight && S.inflight_bytes + need <= S.budget);
            });
            if (S.abort || S.stop_after != std::numeric_limits<uint64_t>::max()) return "stopped";
            S.inflight_bytes += need;
            S.inflight_jobs++;
        }

        job->body.reset(new (std::nothrow) uint8_t[L]);
        if (!job->body) return "out of memory";
        if (read_full(S, job->body.get(), L) != L) return "truncated frame body";
        if (uint32_t(crc32(0, job->body.get(), L)) != f3) return "frame body CRC mismatch";   // before any use of the body
        if (const char* e = parse_frame(*job, L, f2, f5)) return e;

        {
            std::lock_guard<std::mutex> lk(S.m);
            Job* j = job.release();   // from here on the pipeline owns the frame; nothing below can throw
            if (S.order_tail) S.order_tail->next_order = j; else S.order_head = j;
            S.order_tail = j;
            if (S.todo_tail) S.todo_tail->next_todo = j; else S.todo_head = j;
            S.todo_tail = j;
        }
        S.cv_work.notify_one();
    }
}

void reader_main(Shared& S) {
    const char* err;
    try {
        err = read_stream(S);
    } catch (const Fail& f) {
        err = f.msg;
    } catch (const std::bad_alloc&) {
        err = "out of memory";
    } catch (...) {
        err = "internal error while reading";
    }
    {
        std::lock_guard<std::mutex> lk(S.m);
        S.reader_end = true;
        S.reader_ok = err == nullptr;
        S.reader_err = err;
    }
    S.cv_writer.notify_all();
    S.cv_work.notify_all();
}

// Owns the threads of one decode. The destructor makes sure that no std::thread is ever destroyed while joinable
// (that would terminate the process), whatever path rpf_decode leaves by.
struct Threads {
    explicit Threads(Shared& s) : S(s) {}
    ~Threads() { stop_all(); }
    Threads(const Threads&) = delete;
    Threads& operator=(const Threads&) = delete;

    void join_writer() {
        if (writer.joinable()) writer.join();
    }
    // Tells everybody to leave (abort) and joins everything. Safe to call more than once.
    void stop_all() noexcept {
        try {
            {
                std::lock_guard<std::mutex> lk(S.m);
                S.abort = true;
            }
            S.cv_writer.notify_all();
            S.cv_work.notify_all();
            S.cv_reader.notify_all();
        } catch (...) {
        }
        join_writer();
        for (std::thread& t : workers)
            if (t.joinable()) t.join();
    }

    Shared& S;
    std::thread writer;
    std::vector<std::thread> workers;
};

}  // namespace

bool rpf_decode(const std::function<size_t(void*, size_t)>& read,
                const std::function<bool(const void*, size_t)>& write,
                std::string* err, unsigned threads) {
    auto set_err = [&](const char* msg) {
        if (!err) return;
        try {
            *err = msg ? msg : "unknown error";
        } catch (...) {
        }
    };

    unsigned n = threads;
    if (n == 0) {
        n = std::thread::hardware_concurrency();
        if (n == 0) n = 1;
        n = std::min(n, kMaxAutoThreads);
    }
    n = std::min(n, kMaxThreads);

    try {
        Shared S(read, write);
        S.budget = std::min(kBudgetMax, std::max(kBudgetMin, size_t(n) * kBudgetPerThread));
        Threads pool(S);   // declared after S: destroyed (and joined) before S

        try {
            pool.workers.reserve(n);
            pool.writer = std::thread(writer_main, std::ref(S));
            for (unsigned i = 0; i < n; i++) pool.workers.emplace_back(worker_main, std::ref(S));
        } catch (...) {
            pool.stop_all();
            set_err("cannot start threads");
            return false;
        }

        reader_main(S);   // returns once everything is queued, or the reader stopped
        // The writer ends when the stream is complete or a frame failed; it then sets abort, which ends the workers.
        pool.join_writer();
        pool.stop_all();

        if (!S.final_ok) {
            set_err(S.final_err);
            return false;
        }
        return true;
    } catch (const std::bad_alloc&) {
        set_err("out of memory");
    } catch (...) {
        set_err("internal error");
    }
    return false;
}

}  // namespace arcthaw
