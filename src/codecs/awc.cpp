#include "awc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../lzma_raw.h"
#include "awc_buf.h"
#include "awc_crc32c.h"
#include "awc_layout.h"
#include "awc_opus.h"
#include "awc_store.h"

namespace arcthaw {
namespace {

// ---- limits ------------------------------------------------------------------------------------------------------------
constexpr uint64_t kMaxBlock = 1ull << 28;           // largest raw block / dedup output (spec section 4)
constexpr uint64_t kMaxPayload = 1ull << 30;         // largest inner payload accepted (an implementation limit, see below)
constexpr uint64_t kMaxOgg = 1ull << 30;             // largest Ogg stream a solid block may decode to (same)
constexpr uint64_t kBudget = 2ull << 30;             // bytes of block data in flight (about)
constexpr size_t kWriteChunk = 4u << 20;             // largest piece handed to the caller's write function
constexpr unsigned kMaxWorkers = 32;
constexpr uint64_t kMinDefinition = 64;

const uint8_t kSignature[16] = {'O', 'P', 'U', 'S', 'B', 'L', 'R', '3', 0xAB, 0xD7, 0x62, 0x86, 0x2E, 0x92, 0x39, 0xCA};

#ifdef AWC_STATS
// Optional instrumentation for benchmarks (compile with -DAWC_STATS): totals are printed to stderr at the end of a decode.
struct Stats {
    std::atomic<uint64_t> opus_child_us{0}, worker_us{0}, writer_us{0}, write_cb_us{0}, out_bytes{0}, blocks{0};
};
inline uint64_t now_us() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
#define AWC_STAT_ADD(job, field, v) ((job)->stats_.field.fetch_add(uint64_t(v), std::memory_order_relaxed))
#define AWC_T0() const uint64_t t0_ = now_us()
#define AWC_TLAP() (now_us() - t0_)
#else
#define AWC_STAT_ADD(job, field, v) ((void)0)
#define AWC_T0() ((void)0)
#define AWC_TLAP() 0
#endif

// ---- one block ---------------------------------------------------------------------------------------------------------
struct Block {
    enum Type { Raw, Dedup, End, Fail } type = End;
    uint64_t seq = 0;
    uint32_t h[8] = {};
    Buf body;                          // raw: the data; dedup: inner header + payload + entries
    uint64_t A = 0, I = 0, E = 0, P = 0;   // dedup: output size, inner size, entry bytes, payload bytes
    size_t weight = 0;                 // bytes charged against the memory budget
    // Filled by a worker:
    Buf inner_own;                     // the decoded inner block of a solid block
    const uint8_t* inner = nullptr;    // the inner block (inside `body` for a raw one)
    const uint8_t* entries = nullptr;  // the dedup entries (inside `body`)
    bool ok = true;
    bool done = false;
    std::string err;                   // Fail: the reader's message; otherwise the worker's
};

// memcpy that tolerates a null source for an empty copy.
inline void copy_bytes(uint8_t* dst, const uint8_t* src, size_t n) {
    if (n) std::memcpy(dst, src, n);
}

std::string block_error(uint64_t seq, const std::string& what) { return "block " + std::to_string(seq) + ": " + what; }

// ---- the whole job -----------------------------------------------------------------------------------------------------
class Job {
public:
    Job(const std::function<size_t(void*, size_t)>& read, const std::function<bool(const void*, size_t)>& write,
        const std::string& scratch_dir, unsigned threads)
        : read_(read), write_(write), store_(scratch_dir), threads_(threads) {}

    bool run(std::string* err);

private:
    // reader
    size_t read_upto(void* dst, size_t n);
    bool read_more(Buf& b, size_t total);
    bool reserve_budget(size_t w);
    void release_budget(size_t w);
    void push_block(std::shared_ptr<Block> b, bool for_workers);
    void push_terminal(Block::Type t, const std::string& msg);
    void reader_loop();
    // workers
    void worker_loop(unsigned idx);
    void process(Block& b, unsigned worker);
    void process_dedup(Block& b, unsigned worker);
    // writer
    void writer_loop();
    void emit(const uint8_t* p, size_t n);
    void emit_dedup(Block& b);
    // shared
    void set_error(const std::string& msg) noexcept;

    const std::function<size_t(void*, size_t)>& read_;
    const std::function<bool(const void*, size_t)>& write_;
    DefStore store_;
    unsigned threads_;
    OpusPool pool_;

    std::mutex mu_;
    std::condition_variable cv_work_, cv_order_, cv_space_;
    std::deque<std::shared_ptr<Block>> order_;   // every block, in stream order, until the writer has taken it
    std::deque<std::shared_ptr<Block>> work_;    // blocks waiting for a worker
    uint64_t inflight_ = 0;
    bool stop_ = false;                          // workers: exit when the queue is empty
    std::atomic<bool> aborted_{false};           // a failure was found: stop reading and decoding
    std::string error_;

    Buf out_;                                    // the writer's output buffer for dedup blocks (reused)

#ifdef AWC_STATS
public:
    Stats stats_;
#endif
};

// ---- helpers for the reader --------------------------------------------------------------------------------------------
size_t Job::read_upto(void* dst, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < n) {
        size_t r = read_(p + got, n - got);
        if (r == 0) break;
        got += r;
    }
    return got;
}

// Grows b to `total` bytes by reading, allocating geometrically so that a hostile size costs nothing until the bytes
// really arrive. Returns false if the input ends first.
bool Job::read_more(Buf& b, size_t total) {
    while (b.size() < total) {
        const size_t want = total - b.size();
        const size_t target = std::min(total, std::max<size_t>(b.capacity() * 2, size_t(1) << 20));
        if (b.capacity() < target) b.reserve(target);
        const size_t r = read_(b.data() + b.size(), std::min(b.capacity() - b.size(), want));
        if (r == 0) return false;
        b.resize(b.size() + r);
    }
    return true;
}

bool Job::reserve_budget(size_t w) {
    std::unique_lock<std::mutex> lk(mu_);
    // A block is always admitted when nothing is in flight, so a single big block cannot dead-lock the reader.
    cv_space_.wait(lk, [&] { return aborted_.load() || inflight_ == 0 || inflight_ + w <= kBudget; });
    if (aborted_.load()) return false;
    inflight_ += w;
    return true;
}

void Job::release_budget(size_t w) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        inflight_ -= w;
    }
    cv_space_.notify_all();
}

void Job::push_block(std::shared_ptr<Block> b, bool for_workers) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        // The worker queue first: if an allocation fails here or below, the writer must never see a block that no worker owns.
        if (for_workers) work_.push_back(b);
        order_.push_back(std::move(b));
    }
    if (for_workers) cv_work_.notify_one();
    cv_order_.notify_all();
}

void Job::push_terminal(Block::Type t, const std::string& msg) {
    auto b = std::make_shared<Block>();
    b->type = t;
    b->err = msg;
    b->done = true;
    push_block(std::move(b), false);
}

void Job::set_error(const std::string& msg) noexcept {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (error_.empty()) {
            try {
                error_ = msg;
            } catch (...) {
                error_.clear();   // out of memory: run() reports a fixed text
            }
        }
        aborted_.store(true);
    }
    pool_.kill_all();   // wakes up workers that wait for a child
    cv_work_.notify_all();
    cv_order_.notify_all();
    cv_space_.notify_all();
}

// ---- the reader (calling thread): stream layout and block headers (spec sections 3 to 5) --------------------------------
void Job::reader_loop() {
    uint64_t seq = 0;
    try {
        uint8_t sig[16];
        if (read_upto(sig, sizeof sig) != sizeof sig) return push_terminal(Block::Fail, "truncated signature");
        if (std::memcmp(sig, kSignature, 16) != 0) {
            if ((std::memcmp(sig, "OPUSBLR1", 8) == 0 || std::memcmp(sig, "OPUSBLR2", 8) == 0) && std::memcmp(sig + 8, kSignature + 8, 8) == 0)
                return push_terminal(Block::Fail, "unsupported stream version");
            return push_terminal(Block::Fail, "bad signature");
        }
        for (;; seq++) {
            if (aborted_.load()) return;
            uint8_t hb[32];
            const size_t got = read_upto(hb, sizeof hb);
            if (got == 0) return push_terminal(Block::Fail, "stream ends before the end marker");
            if (got != sizeof hb) return push_terminal(Block::Fail, block_error(seq, "truncated block header"));
            uint32_t h[8];
            for (int i = 0; i < 8; i++) h[i] = rd32(hb + 4 * i);
            const uint32_t kind = h[0] & 0xFF;

            if (kind == 0) {   // end marker: all 32 bytes zero
                for (int i = 0; i < 8; i++)
                    if (h[i]) return push_terminal(Block::Fail, block_error(seq, "bad end marker"));
                uint8_t extra;
                if (read_upto(&extra, 1) != 0) return push_terminal(Block::Fail, "data after the end marker");
                return push_terminal(Block::End, "");
            }

            auto b = std::make_shared<Block>();
            b->seq = seq;
            std::memcpy(b->h, h, sizeof h);

            if (kind == 1) {   // raw block
                const uint64_t L = h[1];
                if (h[1] != h[2] || L < 1 || L > kMaxBlock || h[4] || h[5] || h[6] || h[7])
                    return push_terminal(Block::Fail, block_error(seq, "bad raw block header"));
                b->type = Block::Raw;
                b->weight = size_t(L);
                if (!reserve_budget(b->weight)) return;
                if (!read_more(b->body, size_t(L))) {
                    release_budget(b->weight);
                    return push_terminal(Block::Fail, block_error(seq, "truncated block body"));
                }
                push_block(std::move(b), true);
                continue;
            }

            if (kind != 3) return push_terminal(Block::Fail, block_error(seq, "unsupported block kind"));

            // dedup block
            const uint64_t A = h[1], T = h[2], I = h[4], E = h[5];
            if (A < 1 || A > kMaxBlock || h[6] || h[7] || E % 16 != 0 || I > A || E * 4 > A)   // E/16 entries, each >= 64 output bytes
                return push_terminal(Block::Fail, block_error(seq, "bad dedup block header"));
            b->type = Block::Dedup;
            b->A = A;
            b->I = I;
            b->E = E;
            if (I == 0) {
                if (T != E) return push_terminal(Block::Fail, block_error(seq, "bad dedup block header"));
                b->weight = size_t(T + A);
                if (!reserve_budget(b->weight)) return;
                if (!read_more(b->body, size_t(T))) {
                    release_budget(b->weight);
                    return push_terminal(Block::Fail, block_error(seq, "truncated block body"));
                }
            } else {
                if (T < 32 + E) return push_terminal(Block::Fail, block_error(seq, "bad dedup block header"));
                // Learn P from the inner header before committing to read T bytes.
                b->weight = size_t(std::min<uint64_t>(T, kMaxPayload + 32 + E) + 2 * I + A);
                if (!reserve_budget(b->weight)) return;
                if (!read_more(b->body, 32)) {
                    release_budget(b->weight);
                    return push_terminal(Block::Fail, block_error(seq, "truncated block body"));
                }
                const uint32_t i0 = rd32(b->body.data());
                uint64_t P;
                if ((i0 & 0xFF) == 1) P = I;
                else if ((i0 & 0xFF) == 2) P = rd32(b->body.data() + 8);
                else {
                    release_budget(b->weight);
                    return push_terminal(Block::Fail, block_error(seq, "unsupported inner block kind"));
                }
                if (P > kMaxPayload || T != 32 + P + E) {
                    release_budget(b->weight);
                    return push_terminal(Block::Fail, block_error(seq, "bad dedup block header"));
                }
                b->P = P;
                if (!read_more(b->body, size_t(T))) {
                    release_budget(b->weight);
                    return push_terminal(Block::Fail, block_error(seq, "truncated block body"));
                }
            }
            push_block(std::move(b), true);
        }
    } catch (const std::bad_alloc&) {
        push_terminal(Block::Fail, block_error(seq, "out of memory"));
    } catch (const std::exception& e) {
        push_terminal(Block::Fail, block_error(seq, e.what()));
    } catch (...) {
        push_terminal(Block::Fail, block_error(seq, "unexpected failure"));
    }
}

// ---- workers: everything that is independent between blocks (spec sections 5 to 7) ------------------------------------
void Job::worker_loop(unsigned idx) {
    for (;;) {
        std::shared_ptr<Block> b;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_work_.wait(lk, [&] { return stop_ || !work_.empty(); });
            if (work_.empty()) return;   // stopping
            b = std::move(work_.front());
            work_.pop_front();
        }
        if (aborted_.load()) {
            b->ok = false;
            b->err = "aborted";
        } else {
            try {
                AWC_T0();
                process(*b, idx);
                AWC_STAT_ADD(this, worker_us, AWC_TLAP());
            } catch (const std::bad_alloc&) {
                b->ok = false;
                b->err = "out of memory";   // short enough for the small-string buffer: no allocation
            } catch (const std::exception& e) {
                b->ok = false;
                try {
                    b->err = block_error(b->seq, e.what());
                } catch (...) {
                    b->err = "out of memory";
                }
            } catch (...) {
                b->ok = false;
                b->err = "unexpected failure";
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            b->done = true;
        }
        cv_order_.notify_all();
    }
}

void Job::process(Block& b, unsigned worker) {
    if (b.type == Block::Raw) {
        if (awc_crc32c(0, b.body.data(), b.body.size()) != b.h[3]) throw AwcError("raw block checksum mismatch");
        return;
    }
    process_dedup(b, worker);
}

// Brings a dedup block to the point where the writer can resolve its entries: the inner block is decoded and verified.
void Job::process_dedup(Block& b, unsigned worker) {
    const uint8_t* body = b.body.data();
    if (b.I == 0) {   // no inner block, the whole body is entries
        b.entries = body;
        return;
    }
    const uint64_t I = b.I, P = b.P;
    b.entries = body + 32 + P;
    uint32_t i[8];
    for (int k = 0; k < 8; k++) i[k] = rd32(body + 4 * k);
    const uint8_t* payload = body + 32;

    if ((i[0] & 0xFF) == 1) {   // raw inner block
        if (i[0] != 1 || i[1] != I || i[2] != I || i[4] || i[5] || i[6] || i[7]) throw AwcError("bad inner block header");
        if (awc_crc32c(0, payload, size_t(I)) != i[3]) throw AwcError("inner block checksum mismatch");
        b.inner = payload;
        return;
    }

    // Solid inner block.
    if ((i[0] & 0xFF) != 2 || i[1] != I || i[2] != P) throw AwcError("bad inner block header");
    if (awc_crc32c(0, payload, size_t(P)) != i[7]) throw AwcError("inner payload checksum mismatch");
    const uint64_t ogg_len = i[4], lay_len = i[5], lay_packed = i[6];
    if (lay_len == lay_packed) throw AwcError("stored layouts are not supported");
    if (lay_packed < 6 || lay_packed > P) throw AwcError("bad layout size");
    // The decoded layout holds the literals, raw sectors and padding that are copied to the inner block, plus a few bytes
    // of control data per sector, so it cannot be much larger than the inner block (this bound only guards memory).
    if (lay_len < 2 || lay_len > I + I / 64 + 64) throw AwcError("bad layout size");
    if (ogg_len < 1 || ogg_len > kMaxOgg) throw AwcError("bad Ogg stream size");
    const uint8_t* archive = payload + lay_packed;
    const size_t archive_len = size_t(P - lay_packed);
    // BALROGG header: magic, version 0, kind 4 (Opus only, no gaps), configuration, length, CRC-32C.
    if (archive_len < 22 || std::memcmp(archive, "BALROGG", 7) != 0 || archive[7] != 0 || archive[8] != 0x04)
        throw AwcError("not an Opus archive");

    // Layout: LZMA, 5 property bytes (lc/lp/pb byte and the dictionary size, which a one-shot decode does not need).
    uint32_t props = payload[0];
    if (props >= 9 * 5 * 5) throw AwcError("bad layout properties");
    const int lc = int(props % 9);
    props /= 9;
    const int lp = int(props % 5);
    const int pb = int(props / 5);
    std::vector<uint8_t> layout;
    try {
        layout = lzma_raw_decode(payload + 5, size_t(lay_packed - 5), size_t(lay_len), lc, lp, pb);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        throw AwcError(std::string("layout: ") + e.what());
    }

    // Opus archive -> Ogg stream (in the worker's child process).
    Buf ogg;
    uint64_t child_us = 0;
    pool_.decode(worker, archive, archive_len, size_t(ogg_len), &ogg, &child_us);
    AWC_STAT_ADD(this, opus_child_us, child_us);

    // Layout + Ogg stream -> inner block.
    b.inner_own.resize(size_t(I));
    awc_replay_layout(layout.data(), layout.size(), ogg.data(), ogg.size(), b.inner_own.data(), size_t(I));
    if (awc_crc32c(0, b.inner_own.data(), size_t(I)) != i[3]) throw AwcError("inner block checksum mismatch");
    b.inner = b.inner_own.data();
}

// ---- the writer: dedup, scratch store, checksum, output in stream order (spec section 8) -------------------------------
void Job::emit(const uint8_t* p, size_t n) {
    while (n) {
        const size_t c = std::min(n, kWriteChunk);
        if (!write_(p, c)) throw AwcError("output write failed");
        p += c;
        n -= c;
    }
}

void Job::emit_dedup(Block& b) {
    const uint64_t I = b.I, A = b.A;
    const uint8_t* inner = b.inner;
    out_.reset_capacity(size_t(A));
    uint8_t* out = out_.data();
    uint64_t pos = 0;     // bytes of the block output produced
    uint64_t prev = 0;    // end of the inner bytes already output

    auto need = [&](uint64_t n) {
        if (n > A - pos) throw AwcError("dedup output longer than announced");
    };
    const uint8_t* e = b.entries;
    for (uint64_t k = 0, n = b.E / 16; k < n; k++, e += 16) {
        const uint64_t w = rd64(e), id = rd64(e + 8);
        const uint64_t offset = w & 0xFFFFFFFFull, size = w >> 32;
        if (offset < prev || offset > I) throw AwcError("bad dedup entry offset");
        need(offset - prev);
        copy_bytes(out + pos, inner + prev, size_t(offset - prev));   // literal gap
        pos += offset - prev;
        if (id == 0) {   // definition
            if (size < kMinDefinition || offset + size > I) throw AwcError("bad dedup definition");
            need(size);
            copy_bytes(out + pos, inner + offset, size_t(size));
            pos += size;
            store_.add(inner + offset, uint32_t(size));
            prev = offset + size;
        } else {         // reference
            if (id > store_.count()) throw AwcError("dedup reference to an unknown definition");
            if (store_.size_of(id) != size) throw AwcError("dedup reference has the wrong size");
            need(size);
            store_.read(id, out + pos);
            pos += size;
            prev = offset;
        }
    }
    need(I - prev);
    copy_bytes(out + pos, inner + prev, size_t(I - prev));
    pos += I - prev;
    if (pos != A) throw AwcError("dedup output shorter than announced");
    if (awc_crc32c(0, out, size_t(A)) != b.h[3]) throw AwcError("dedup output checksum mismatch");
    emit(out, size_t(A));
}

void Job::writer_loop() {
    try {
        for (;;) {
            std::shared_ptr<Block> b;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_order_.wait(lk, [&] { return aborted_.load() || (!order_.empty() && order_.front()->done); });
                if (aborted_.load()) return;
                b = std::move(order_.front());
                order_.pop_front();
            }
            if (b->type == Block::End) return;
            if (b->type == Block::Fail) return set_error(b->err);
            if (!b->ok) return set_error(b->err);
            try {
                AWC_T0();
                if (b->type == Block::Raw) {
                    emit(b->body.data(), b->body.size());
                } else {
                    emit_dedup(*b);
                }
                AWC_STAT_ADD(this, writer_us, AWC_TLAP());
                AWC_STAT_ADD(this, out_bytes, b->type == Block::Raw ? b->body.size() : b->A);
                AWC_STAT_ADD(this, blocks, 1);
            } catch (const std::bad_alloc&) {
                return set_error("out of memory");
            } catch (const std::exception& e) {
                std::string m;
                try {
                    m = block_error(b->seq, e.what());
                } catch (...) {
                    m = "out of memory";
                }
                return set_error(m);
            }
            release_budget(b->weight);
        }
    } catch (const std::bad_alloc&) {
        set_error("out of memory");
    } catch (const std::exception& e) {
        set_error(e.what());
    } catch (...) {
        set_error("unexpected failure");
    }
}

// ---- run ---------------------------------------------------------------------------------------------------------------
bool Job::run(std::string* err) {
    unsigned n = threads_;
    if (n == 0) n = std::thread::hardware_concurrency();
    if (n == 0) n = 1;
    n = std::min(n, kMaxWorkers);

    std::vector<std::thread> workers;
    std::thread writer;
    try {
        // Child processes first, while this job has no threads (see OpusPool::start).
        n = pool_.start(n);
        if (n == 0) throw AwcError("cannot start the worker processes");
        writer = std::thread([this] { writer_loop(); });
        for (unsigned i = 0; i < n; i++) workers.emplace_back([this, i] { worker_loop(i); });
        reader_loop();   // returns once the stream is read or a failure is queued
    } catch (const std::bad_alloc&) {
        set_error("out of memory");
    } catch (const std::exception& e) {
        set_error(e.what());
    } catch (...) {
        set_error("unexpected failure");
    }
    if (writer.joinable()) writer.join();   // ends after the End/Fail item, or after an abort
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_work_.notify_all();
    for (auto& t : workers) t.join();
    pool_.stop();   // kills and reaps the children

#ifdef AWC_STATS
    std::fprintf(stderr,
                 "awc stats: blocks %llu, out %.1f MB, opus child %.2f s, worker total %.2f s, writer %.2f s\n",
                 (unsigned long long)stats_.blocks.load(), stats_.out_bytes.load() / 1e6, stats_.opus_child_us.load() / 1e6,
                 stats_.worker_us.load() / 1e6, stats_.writer_us.load() / 1e6);
#endif
    std::lock_guard<std::mutex> lk(mu_);
    if (aborted_.load()) {
        try {
            *err = error_.empty() ? std::string("out of memory") : error_;
        } catch (...) {
        }
        return false;
    }
    return true;
}

}  // namespace

bool awc_decode(const std::function<size_t(void*, size_t)>& read, const std::function<bool(const void*, size_t)>& write,
                std::string* err, const std::string& scratch_dir, unsigned threads) {
    std::string local;
    if (!err) err = &local;
    err->clear();
    try {
        Job job(read, write, scratch_dir, threads);
        return job.run(err);
    } catch (const std::bad_alloc&) {
        try {
            *err = "out of memory";
        } catch (...) {
        }
    } catch (const std::exception& e) {
        try {
            *err = e.what();
        } catch (...) {
        }
    } catch (...) {
        try {
            *err = "unexpected failure";
        } catch (...) {
        }
    }
    return false;
}

}  // namespace arcthaw
