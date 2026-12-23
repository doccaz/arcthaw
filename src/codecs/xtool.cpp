// Decoder for the "xtool" container stage (subset), see docs/specs/xtool.md.
//
// The input is a sequence of chunks. A chunk carries N "stream" records (a precompressed deflate stream is replaced
// by its inflated bytes plus a little correction data) and the raw bytes in between ("gaps" and a "tail"). Decoding
// copies the raw bytes through unchanged and re-creates the exact original deflate bytes of every record, either by
// re-running zlib with the recorded parameters or by the preflate re-encoder. A "nested" record carries a complete
// chunk stream of its own whose output is the (data, diff) pair that the codec then consumes.
//
// Memory model: per chunk only the stream headers and the payload block are held; the raw gaps and the tail (which
// can be hundreds of MB) are streamed through a fixed 1 MiB buffer.
#include "xtool.h"

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <vector>

#include "preflate_reencoder.h"

namespace arcthaw {
namespace {

// ---- limits (spec section 10 where stated, otherwise implementation choices) -----------------------------------
constexpr uint32_t kMaxStreamsPerChunk = 1000000;        // spec: reject more
constexpr int64_t kMaxBlockSize = int64_t(1) << 31;      // spec: reject above 2 GiB
constexpr size_t kIoBuf = size_t(1) << 20;               // fixed buffer for gaps, tails and draining
constexpr size_t kReadStep = size_t(1) << 20;            // payload blocks are read (and grown) in steps of this size
constexpr size_t kZOutBuf = size_t(256) << 10;           // zlib output buffer
constexpr size_t kHdrBatch = 256;                        // stream headers parsed per read call
constexpr size_t kHdrSize = 18;
constexpr int kMaxLevels = 16;                           // hard cap on nesting (recursion depth), whatever the header says
constexpr size_t kMaxNestedResult = size_t(256) << 20;   // cap on the in-memory result of one nested stream

constexpr uint8_t kCodecIndex = 7;                       // the only supported codec index
constexpr int32_t kDedupFlag = -2;

enum Kind : uint8_t { kPlain = 0, kExtended = 1, kNested = 2 };

inline uint32_t ld32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t ld64(const uint8_t* p) { return uint64_t(ld32(p)) | (uint64_t(ld32(p + 4)) << 32); }

// ---- shared decoder state ---------------------------------------------------------------------------------------
struct Ctx {
    const std::function<size_t(void*, size_t)>& read;
    const std::function<bool(const void*, size_t)>& write;
    std::string err;
    int64_t depth = 0;             // file header "depth": chunk streams are allowed at levels < depth
    std::vector<uint8_t> iobuf;    // lazily allocated copy buffer (kIoBuf)
    std::vector<uint8_t> zout;     // lazily allocated zlib output buffer (kZOutBuf)

    Ctx(const std::function<size_t(void*, size_t)>& r, const std::function<bool(const void*, size_t)>& w)
        : read(r), write(w) {}

    // Records the first error only; always returns false so callers can `return c.fail(...)`.
    bool fail(const char* msg) {
        if (err.empty()) err = msg;
        return false;
    }
    uint8_t* io() {
        if (iobuf.empty()) iobuf.resize(kIoBuf);
        return iobuf.data();
    }
};

// Growable byte buffer that is *not* zero-filled and grows geometrically as data actually arrives, so a hostile
// header that claims a huge block cannot make us allocate it up front.
struct Buf {
    std::unique_ptr<uint8_t[]> p;
    size_t cap = 0;
    // Ensures capacity >= want, preserving the first `keep` bytes; never allocates more than `limit` unless want
    // itself is larger. Returns false on allocation failure.
    bool grow(size_t want, size_t keep, size_t limit) {
        if (want <= cap) return true;
        size_t dbl = cap > limit / 2 ? limit : cap * 2;
        size_t ncap = std::max(want, dbl);
        std::unique_ptr<uint8_t[]> q(new (std::nothrow) uint8_t[ncap]);
        if (!q) return false;
        if (keep) std::memcpy(q.get(), p.get(), keep);
        p = std::move(q);
        cap = ncap;
        return true;
    }
};

// ---- output side: the user's write callback, or an in-memory vector (result of a nested stream) ---------------------
class Sink {
public:
    explicit Sink(Ctx& c) : c_(c) {}
    Sink(Ctx& c, std::vector<uint8_t>* vec, size_t cap) : c_(c), vec_(vec), cap_(cap) {}

    bool write(const void* p, size_t n) {
        if (n == 0) return true;
        if (!vec_) {
            if (!c_.write(p, n)) return c_.fail("write callback failed");
            return true;
        }
        if (n > cap_ - vec_->size()) return c_.fail("nested result too large");
        const uint8_t* b = static_cast<const uint8_t*>(p);
        vec_->insert(vec_->end(), b, b + n);
        return true;
    }

private:
    Ctx& c_;
    std::vector<uint8_t>* vec_ = nullptr;
    size_t cap_ = 0;
};

// ---- input side: the user's read callback, or a memory span (payload of a nested stream) ---------------------------
class Source {
public:
    explicit Source(Ctx& c) : c_(c) {}
    Source(Ctx& c, const uint8_t* p, size_t n) : c_(c), mem_(p), left_(n), is_mem_(true) {}

    // Exactly n bytes, or failure ("truncated").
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

    // Makes the next n bytes available as a contiguous block: a view into the span for memory sources, otherwise
    // read into `scratch`. The pointer stays valid until `scratch` is used again.
    bool take(size_t n, Buf& scratch, const uint8_t** out, const char* what) {
        if (is_mem_) {
            if (n > left_) return truncated(what);
            *out = mem_;
            mem_ += n;
            left_ -= n;
            return true;
        }
        size_t got = 0;
        while (got < n) {
            size_t step = std::min(n - got, kReadStep);
            if (!scratch.grow(got + step, got, n)) return c_.fail("out of memory");
            if (pull(scratch.p.get() + got, step) != step) return truncated(what);
            got += step;
        }
        *out = scratch.p.get();
        return true;
    }

    // Copies n raw bytes to `sink` through the fixed buffer (never holds the whole run).
    bool copy(Sink& sink, uint64_t n, const char* what) {
        if (is_mem_) {
            if (n > left_) return truncated(what);
            while (n) {
                size_t step = static_cast<size_t>(std::min<uint64_t>(n, kIoBuf));
                if (!sink.write(mem_, step)) return false;
                mem_ += step;
                left_ -= step;
                n -= step;
            }
            return true;
        }
        uint8_t* buf = c_.io();
        while (n) {
            size_t step = static_cast<size_t>(std::min<uint64_t>(n, kIoBuf));
            if (pull(buf, step) != step) return truncated(what);
            if (!sink.write(buf, step)) return false;
            n -= step;
        }
        return true;
    }

    // Reads and discards everything up to the end of the input.
    bool drain() {
        if (is_mem_) return true;
        uint8_t* buf = c_.io();
        for (;;) {
            size_t got = pull(buf, kIoBuf);
            if (!c_.err.empty()) return false;
            if (got < kIoBuf) return true;
        }
    }

private:
    // Reads up to n bytes (fewer only at end of input). Never over-reads: only what the caller asked for.
    size_t pull(void* dst, size_t n) {
        if (is_mem_) {
            n = std::min(n, left_);
            if (n) std::memcpy(dst, mem_, n);
            mem_ += n;
            left_ -= n;
            return n;
        }
        uint8_t* d = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < n) {
            size_t r = c_.read(d + got, n - got);
            if (r == 0) break;
            if (r > n - got) {
                c_.fail("read callback returned more than requested");
                break;
            }
            got += r;
        }
        return got;
    }
    bool truncated(const char* what) {
        // `what` is only used for the message; a read-callback fault recorded earlier takes precedence.
        std::string m = std::string("truncated input in ") + what;
        if (c_.err.empty()) c_.err = m;
        return false;
    }

    Ctx& c_;
    const uint8_t* mem_ = nullptr;
    size_t left_ = 0;
    bool is_mem_ = false;
};

// ---- stream headers ---------------------------------------------------------------------------------------------
struct StreamHdr {
    uint8_t kind;
    uint32_t old_size;   // bytes the stream produces in the output
    uint32_t new_size;   // bytes of its payload in the container
    uint32_t option;
};

struct Codec {
    bool preflate = false;
    int level = 0, memlevel = 0, wbits = 0;   // zlib only
};

// Option bits (bit 0 = least significant): 0..2 codec selector (0 zlib, 2 preflate); for zlib bits 3..9 = lm
// (level = lm / 10, memlevel = lm % 10) and bits 10..12 = w (windowBits = w + 8). Everything else is rejected.
bool parse_option(Ctx& c, uint32_t option, Codec* k) {
    switch (option & 7u) {
        case 0: {
            const uint32_t lm = (option >> 3) & 0x7Fu;
            const uint32_t w = (option >> 10) & 7u;
            k->preflate = false;
            k->level = static_cast<int>(lm / 10);
            k->memlevel = static_cast<int>(lm % 10);
            k->wbits = static_cast<int>(w + 8);
            if (k->level < 1 || k->level > 9) return c.fail("unsupported zlib level");
            if (k->memlevel < 1 || k->memlevel > 9) return c.fail("unsupported zlib memory level");
            if (k->wbits < 9 || k->wbits > 15) return c.fail("unsupported zlib window bits");
            return true;
        }
        case 2:
            k->preflate = true;   // remaining option bits are ignored
            return true;
        default:
            return c.fail("unsupported codec selector");
    }
}

// ---- restoring one stream ---------------------------------------------------------------------------------------

// zlib: compress `data` as one raw deflate stream (negative window bits, default strategy, single Z_FINISH pass).
// The output is streamed to the sink in pieces but never beyond `old` bytes, and must come out at exactly `old`.
bool restore_zlib(Ctx& c, const uint8_t* data, size_t len, const Codec& k, uint32_t old, Sink& sink) {
    if (len > std::numeric_limits<uInt>::max()) return c.fail("zlib input too large");
    z_stream zs;
    std::memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, k.level, Z_DEFLATED, -k.wbits, k.memlevel, Z_DEFAULT_STRATEGY) != Z_OK)
        return c.fail("zlib init failed");
    struct End {
        z_stream* z;
        ~End() { deflateEnd(z); }
    } guard{&zs};
    if (c.zout.empty()) c.zout.resize(kZOutBuf);

    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(len);
    uint64_t produced = 0;
    int stalls = 0;
    for (;;) {
        // A little slack past the expected end, so that an over-long stream is noticed rather than truncated.
        const size_t room = static_cast<size_t>(std::min<uint64_t>(c.zout.size(), uint64_t(old) - produced + 64));
        zs.next_out = c.zout.data();
        zs.avail_out = static_cast<uInt>(room);
        const uInt in_before = zs.avail_in;
        const int rc = deflate(&zs, Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) return c.fail("zlib deflate failed");
        const size_t have = room - zs.avail_out;
        if (have > uint64_t(old) - produced) return c.fail("zlib output longer than expected");
        if (!sink.write(c.zout.data(), have)) return false;
        produced += have;
        if (rc == Z_STREAM_END) break;
        if (have == 0 && zs.avail_in == in_before) {   // no progress: do not spin
            if (++stalls > 2) return c.fail("zlib deflate stalled");
        } else {
            stalls = 0;
        }
    }
    if (produced != old) return c.fail("zlib output length mismatch");
    return true;
}

// preflate: re-create the original deflate bytes from the inflated data and the correction stream.
bool restore_preflate(Ctx& c, const uint8_t* data, size_t dlen, const uint8_t* diff, size_t flen, uint32_t old,
                      Sink& sink) {
    std::vector<unsigned char> in(data, data + dlen), df(diff, diff + flen), out;
    bool ok = false;
    try {
        ok = preflate_reencode(out, df, in);
    } catch (const std::bad_alloc&) {
        return c.fail("out of memory");
    } catch (...) {
        ok = false;
    }
    if (!ok) return c.fail("preflate re-encode failed");
    if (out.size() != old) return c.fail("preflate output length mismatch");
    return sink.write(out.data(), out.size());
}

bool decode_chunks(Ctx& c, Source& src, Sink& sink, int level);

// Restores stream `h` whose payload is `payload` (h.new_size bytes) and writes its `old_size` bytes to `sink`.
bool restore_stream(Ctx& c, const StreamHdr& h, const uint8_t* payload, Sink& sink, int level) {
    static const uint8_t kEmpty[1] = {0};
    Codec k;
    if (!parse_option(c, h.option, &k)) return false;

    const uint8_t* data = kEmpty;
    const uint8_t* diff = kEmpty;
    size_t dlen = 0, flen = 0;
    std::vector<uint8_t> nested;   // result of the nested decode (kind 2); data/diff point into it

    switch (h.kind) {
        case kPlain:
            // data = whole payload, no correction data
            if (h.new_size) data = payload;
            dlen = h.new_size;
            break;
        case kExtended: {
            // payload = data | diff (E bytes) | i32 E
            if (h.new_size < 4) return c.fail("extended stream shorter than 4 bytes");
            const int32_t e = static_cast<int32_t>(ld32(payload + h.new_size - 4));
            if (e < 0 || uint32_t(e) > h.new_size - 4) return c.fail("bad extended correction size");
            dlen = h.new_size - 4 - size_t(e);
            flen = size_t(e);
            if (dlen) data = payload;
            if (flen) diff = payload + dlen;
            break;
        }
        case kNested: {
            // The payload is a chunk stream one level deeper (no file header, no resource counts). Its output is
            // u32 n, n bytes (data), u32 e, e bytes (diff) with nothing left over.
            const int nl = level + 1;
            if (int64_t(nl) >= c.depth) return c.fail("nested stream deeper than the header allows");
            if (nl >= kMaxLevels) return c.fail("nesting too deep");
            Source ns(c, payload, h.new_size);
            Sink nsink(c, &nested, kMaxNestedResult);
            if (!decode_chunks(c, ns, nsink, nl)) return false;
            const uint64_t total = nested.size();
            if (total < 8) return c.fail("nested result too short");
            const uint64_t n = ld32(nested.data());
            if (4 + n + 4 > total) return c.fail("nested result: bad data size");
            const uint64_t e = ld32(nested.data() + 4 + n);
            if (4 + n + 4 + e != total) return c.fail("nested result: size mismatch");
            data = nested.data() + 4;
            dlen = static_cast<size_t>(n);
            diff = nested.data() + 4 + n + 4;
            flen = static_cast<size_t>(e);
            break;
        }
        default:
            return c.fail("unsupported stream kind");
    }

    return k.preflate ? restore_preflate(c, data, dlen, diff, flen, h.old_size, sink)
                      : restore_zlib(c, data, dlen, k, h.old_size, sink);   // zlib ignores `diff`
}

// ---- chunk streams ----------------------------------------------------------------------------------------------

// Decodes chunks until the end marker. Level 0 (the file's top level) has a resource count in front of every chunk
// and in front of the end marker; nested levels start each chunk directly with the stream count.
//
//   [i32 resources = 0]  i32 N  i64 block size  N x 18-byte header  payload block  N x (u32 G, G bytes)
//   u32 T, T bytes                                  (a negative N instead of a chunk is the end marker)
bool decode_chunks(Ctx& c, Source& src, Sink& sink, int level) {
    const bool top = (level == 0);
    Buf block;                        // payload block (stream-backed sources only)
    std::vector<StreamHdr> hdrs;

    for (;;) {
        if (top) {
            int32_t res;
            if (!src.i32(&res, "chunk header")) return false;
            if (res != 0) return c.fail("unsupported: resources");
        }
        int32_t n;
        if (!src.i32(&n, "chunk header")) return false;
        if (n < 0) return true;   // end marker
        if (uint32_t(n) > kMaxStreamsPerChunk) return c.fail("too many streams in chunk");
        int64_t blk;
        if (!src.i64(&blk, "chunk header")) return false;
        if (blk < 0 || blk > kMaxBlockSize) return c.fail("bad block size");

        // Stream headers, parsed and validated in small batches (a truncated input fails before we allocate much).
        hdrs.clear();
        uint64_t sum = 0;
        uint8_t raw[kHdrBatch * kHdrSize];
        for (size_t done = 0; done < size_t(n);) {
            const size_t cnt = std::min(kHdrBatch, size_t(n) - done);
            if (!src.bytes(raw, cnt * kHdrSize, "stream headers")) return false;
            for (size_t i = 0; i < cnt; i++) {
                const uint8_t* r = raw + i * kHdrSize;
                StreamHdr h;
                h.kind = r[0];
                const int32_t old_sz = static_cast<int32_t>(ld32(r + 1));
                const int32_t new_sz = static_cast<int32_t>(ld32(r + 5));
                // r[9..12] = resource: ignored
                const uint8_t codec = r[13];
                h.option = ld32(r + 14);
                if (h.kind == 4) return c.fail("unsupported: duplicate record");
                if (h.kind > kNested) return c.fail("unsupported stream kind");
                if (old_sz < 0 || new_sz < 0) return c.fail("negative stream size");
                if (codec != kCodecIndex) return c.fail("unsupported codec index");
                Codec k;
                if (!parse_option(c, h.option, &k)) return false;
                h.old_size = uint32_t(old_sz);
                h.new_size = uint32_t(new_sz);
                sum += h.new_size;   // at most 1e6 * 2^31: no overflow in 64 bits
                hdrs.push_back(h);
            }
            done += cnt;
        }
        if (sum != uint64_t(blk)) return c.fail("block size does not match stream headers");

        const uint8_t* payloads = nullptr;
        if (!src.take(static_cast<size_t>(blk), block, &payloads, "payload block")) return false;

        // Output order: gap_i, stream i, ..., tail. The gaps follow the payload block in the input, in order.
        size_t off = 0;
        for (const StreamHdr& h : hdrs) {
            uint32_t gap;
            if (!src.u32(&gap, "gap length")) return false;
            if (!src.copy(sink, gap, "gap")) return false;
            if (!restore_stream(c, h, payloads + off, sink, level)) return false;
            off += h.new_size;
        }
        uint32_t tail;
        if (!src.u32(&tail, "tail length")) return false;
        if (!src.copy(sink, tail, "tail")) return false;
    }
}

bool decode_file(Ctx& c) {
    Source src(c);
    Sink out(c);

    // File header: "XTL0", i32 depth, u8 method length + method text (ignored), i32 resources (0),
    // i32 dedup flag (-2), u8 compressed flag (0).
    uint8_t magic[4];
    if (!src.bytes(magic, 4, "file header")) return false;
    if (std::memcmp(magic, "XTL0", 4) != 0) return c.fail("bad magic");
    int32_t depth;
    if (!src.i32(&depth, "file header")) return false;
    if (depth < 1) return c.fail("bad depth");
    uint8_t mlen;
    if (!src.u8(&mlen, "file header")) return false;
    uint8_t method[255];
    if (!src.bytes(method, mlen, "file header")) return false;
    int32_t nres;
    if (!src.i32(&nres, "file header")) return false;
    if (nres != 0) return c.fail("unsupported: resources");
    int32_t dedup;
    if (!src.i32(&dedup, "file header")) return false;
    if (dedup != kDedupFlag) return c.fail("unsupported: dedup flag");
    uint8_t comp;
    if (!src.u8(&comp, "file header")) return false;
    if (comp != 0) return c.fail("unsupported: compressed container");
    c.depth = depth;

    if (!decode_chunks(c, src, out, 0)) return false;
    return src.drain();   // the producer must not be left blocked on a full pipe
}

}  // namespace

bool xtool_decode(const std::function<size_t(void*, size_t)>& read,
                  const std::function<bool(const void*, size_t)>& write,
                  std::string* err) {
    Ctx c(read, write);
    bool ok = false;
    try {
        ok = decode_file(c);
    } catch (const std::bad_alloc&) {
        c.fail("out of memory");
        ok = false;
    } catch (const std::exception&) {
        c.fail("internal error");
        ok = false;
    } catch (...) {
        c.fail("internal error");
        ok = false;
    }
    if (!ok && err) *err = c.err.empty() ? "decode failed" : c.err;
    return ok;
}

}  // namespace arcthaw
