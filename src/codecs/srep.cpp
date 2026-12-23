#include "srep.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <vector>

#include <unistd.h>

namespace arcthaw {
namespace {

constexpr uint32_t kMagic0 = 0x26351817u;
constexpr uint32_t kMagic1 = 0x50455253u;
constexpr uint64_t kMaxBlockOut = 8ull << 20;      // B limit
constexpr uint64_t kSizeLimit = 0x1000411ull;      // A, C and A+C must be below this

// Memory budget for the pending-source store. The format itself imposes no limit (the encoder decides how
// much a decoder must hold), so the default is a share of physical memory; ARCTHAW_SREP_MAX_PENDING_GB overrides it.
uint64_t pending_budget() {
    if (const char* e = std::getenv("ARCTHAW_SREP_MAX_PENDING_GB")) {
        double g = std::atof(e);
        if (g > 0) return uint64_t(g * double(1ull << 30));
    }
    long pages = ::sysconf(_SC_PHYS_PAGES), psz = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) return uint64_t(double(pages) * double(psz) * 0.75);
    return 16ull << 30;
}

// Uninitialised, reusable byte buffer (large untouched allocations stay lazy).
struct Buf {
    std::unique_ptr<uint8_t[]> p;
    size_t cap = 0;
    uint8_t* ensure(size_t n) {
        if (n > cap) {
            p.reset();
            cap = 0;
            p.reset(new uint8_t[n]);  // may throw bad_alloc: caught by the caller
            cap = n;
        }
        return p.get();
    }
};

size_t read_full(const std::function<size_t(void*, size_t)>& read, void* dst, size_t n) {
    uint8_t* d = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < n) {
        size_t r = read(d + got, n - got);
        if (r == 0) break;
        if (r > n - got) r = n - got;  // misbehaving callback guard
        got += r;
    }
    return got;
}

inline uint32_t le32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap32(v);
#endif
    return v;
}
inline uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | (uint64_t(le32(p + 4)) << 32); }

// A destination range still in the future, whose bytes are saved in the owning run's chunk.
struct Entry {
    uint64_t dest;  // absolute output offset
    uint32_t len;
    uint32_t off;   // offset of the source bytes inside the run's chunk
};

// All pending destinations that originate from one source block, sorted by dest. The chunk holds the
// union of the source ranges of those entries (shared sources are stored once), so it never exceeds the
// block size. Entries are consumed from the front; the whole run is freed when it is exhausted.
struct Run {
    std::unique_ptr<Entry[]> ent;
    size_t n = 0, cur = 0;
    std::unique_ptr<uint8_t[]> chunk;
    uint64_t chunk_bytes = 0;
};

// One destination range inside the block being rebuilt.
struct Item {
    uint32_t pos;          // position inside the block
    uint32_t len;
    uint32_t src;          // in-block source position (when ptr == nullptr)
    const uint8_t* ptr;    // saved source bytes (pending from an earlier block) or nullptr
};

struct Interval {  // a stretch of the block that must be saved, and where it lives in the chunk
    uint32_t s, e, cb;
};

// Copy of a destination whose source starts X >= 1 bytes before it in the same buffer; sequential
// (byte by byte, forward) semantics, done with doubling memcpy.
inline void copy_in_block(uint8_t* dst, const uint8_t* src, size_t len) {
    size_t x = size_t(dst - src);
    if (x >= len) {
        std::memcpy(dst, src, len);
    } else if (x == 1) {
        std::memset(dst, *src, len);
    } else {
        std::memcpy(dst, src, x);  // the first period (does not overlap)
        size_t w = x;              // always a multiple of x until the last step
        while (w < len) {
            size_t c = std::min(w, len - w);
            std::memcpy(dst + w, dst, c);
            w += c;
        }
    }
}

}  // namespace

bool srep_decode(const std::function<size_t(void*, size_t)>& read,
                 const std::function<bool(const void*, size_t)>& write,
                 std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    try {
        // ---- file header ----
        uint8_t fh[16];
        if (read_full(read, fh, 16) < 16) return fail("srep: truncated file header");
        if (le32(fh) != kMagic0 || le32(fh + 4) != kMagic1) return fail("srep: bad magic");
        const uint32_t w8 = le32(fh + 8);
        const uint32_t w12 = le32(fh + 12);
        if ((w8 & 0xFF) != 3) return fail("srep: unsupported format version");
        const size_t xlen = (w8 >> 16) & 0xFF;
        const uint32_t hx = w8 >> 24;
        if (xlen) {
            uint8_t skip[255];
            if (read_full(read, skip, xlen) < xlen) return fail("srep: truncated file header");
        }
        const size_t hb = size_t(((hx + 0x10) & 0xFF) + 0x0C);

        Buf recbuf, litbuf, outbuf;
        std::vector<Run> runs;
        std::vector<Item> items;
        std::vector<Entry> fut;
        std::vector<Interval> ivs;
        uint64_t pending_bytes = 0;  // sum of chunk sizes alive
        uint64_t peak_pending = 0;
        const uint64_t kMaxPendingBytes = pending_budget();
        const bool stats = std::getenv("ARCTHAW_SREP_STATS") != nullptr;
        uint64_t doomed = 0;         // destinations that can never be reached (offset overflow)
        uint64_t O = 0;              // absolute offset of the current block
        uint8_t hdr[0x100 + 0x0C];

        for (;;) {
            size_t got = read_full(read, hdr, hb);
            if (got == 0) break;  // end of input right after a block
            if (got < hb) return fail("srep: truncated block header");
            const uint64_t A = le32(hdr), B = le32(hdr + 4), C = le32(hdr + 8);
            if (A == 0 && B == 0) break;  // terminator
            if (B > kMaxBlockOut) return fail("srep: block output size too large");
            if (A >= kSizeLimit || C >= kSizeLimit || A + C >= kSizeLimit) return fail("srep: block area too large");
            if (C % 16) return fail("srep: record area is not a multiple of 16");

            uint8_t* rec = recbuf.ensure(size_t(C) ? size_t(C) : 1);
            if (read_full(read, rec, size_t(C)) < C) return fail("srep: truncated records");
            uint8_t* lit = litbuf.ensure(size_t(A) ? size_t(A) : 1);
            if (read_full(read, lit, size_t(A)) < A) return fail("srep: truncated literals");

            const uint64_t end = O + B;
            items.clear();
            fut.clear();
            ivs.clear();

            // ---- records ----
            {
                uint64_t cur = O;
                bool have_iv = false;
                uint32_t iv_s = 0, iv_e = 0, iv_cb = 0;
                uint64_t total = 0;
                const uint8_t* r = rec;
                for (uint64_t i = 0, nrec = C / 16; i < nrec; i++, r += 16) {
                    const uint64_t s = cur + le32(r);
                    cur = s;
                    const uint64_t X = le64(r + 4);
                    const uint64_t n = uint64_t(w12) + le32(r + 12);
                    if (n < 1) return fail("srep: zero-length record");
                    if (X < 1) return fail("srep: zero distance");
                    if (s < O || s + n > end) return fail("srep: source range outside its block");
                    uint64_t d, de;
                    if (__builtin_add_overflow(s, X, &d) || __builtin_add_overflow(d, n, &de)) {
                        doomed++;  // can never be produced: reported at the end
                        continue;
                    }
                    if (d < end) {
                        if (de > end) return fail("srep: destination crosses a block boundary");
                        items.push_back({uint32_t(d - O), uint32_t(n), uint32_t(s - O), nullptr});
                    } else {
                        const uint32_t sr = uint32_t(s - O), nn = uint32_t(n);
                        uint32_t off;
                        if (!have_iv || sr > iv_e) {
                            if (have_iv) ivs.push_back({iv_s, iv_e, iv_cb});
                            have_iv = true;
                            iv_s = sr;
                            iv_e = sr + nn;
                            iv_cb = uint32_t(total);
                            total += nn;
                            off = iv_cb;
                        } else {
                            if (sr + nn > iv_e) {
                                total += (sr + nn) - iv_e;
                                iv_e = sr + nn;
                            }
                            off = iv_cb + (sr - iv_s);
                        }
                        fut.push_back({d, nn, off});
                    }
                }
                if (have_iv) ivs.push_back({iv_s, iv_e, iv_cb});
                if (total > kMaxPendingBytes || pending_bytes + total > kMaxPendingBytes) {
                    char m[160];
                    std::snprintf(m, sizeof m, "srep: pending store exceeds the memory budget (%.1f GB held, %.1f GB budget; set ARCTHAW_SREP_MAX_PENDING_GB)",
                                  double(pending_bytes + total) / 1e9, double(kMaxPendingBytes) / 1e9);
                    return fail(m);
                }
            }

            // new pending entries: sort by destination, require disjointness among them
            if (fut.size() > 1) {
                std::sort(fut.begin(), fut.end(), [](const Entry& a, const Entry& b) { return a.dest < b.dest; });
                for (size_t i = 1; i < fut.size(); i++)
                    if (fut[i - 1].dest + fut[i - 1].len > fut[i].dest) return fail("srep: overlapping destinations");
            }

            // pending destinations from earlier blocks that fall inside this block
            for (Run& run : runs) {
                while (run.cur < run.n && run.ent[run.cur].dest < end) {
                    const Entry& e = run.ent[run.cur++];
                    if (e.dest + e.len > end) return fail("srep: destination crosses a block boundary");
                    items.push_back({uint32_t(e.dest - O), e.len, 0, run.chunk.get() + e.off});
                }
            }

            // ---- rebuild the block ----
            const uint8_t* blk;
            if (items.empty()) {
                if (A != B) return fail("srep: literal count does not match block");
                blk = lit;  // literal-only block: no copy needed
            } else {
                std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.pos < b.pos; });
                uint8_t* out = outbuf.ensure(size_t(B));
                size_t lp = 0;
                uint32_t pos = 0;
                for (const Item& it : items) {
                    if (it.pos < pos) return fail("srep: overlapping destinations");
                    const size_t gap = it.pos - pos;
                    if (gap > A - lp) return fail("srep: literal count does not match block");
                    std::memcpy(out + pos, lit + lp, gap);
                    lp += gap;
                    if (it.ptr)
                        std::memcpy(out + it.pos, it.ptr, it.len);
                    else
                        copy_in_block(out + it.pos, out + it.src, it.len);
                    pos = it.pos + it.len;
                }
                if (B - pos != A - lp) return fail("srep: literal count does not match block");
                std::memcpy(out + pos, lit + lp, size_t(B - pos));
                blk = out;
            }

            // ---- save sources of future destinations (block is final now) ----
            if (!fut.empty()) {
                Run run;
                uint64_t total = 0;
                for (const Interval& iv : ivs) total = std::max<uint64_t>(total, uint64_t(iv.cb) + (iv.e - iv.s));
                run.chunk.reset(new uint8_t[size_t(total)]);
                for (const Interval& iv : ivs) std::memcpy(run.chunk.get() + iv.cb, blk + iv.s, iv.e - iv.s);
                run.ent.reset(new Entry[fut.size()]);
                std::memcpy(run.ent.get(), fut.data(), fut.size() * sizeof(Entry));
                run.n = fut.size();
                run.chunk_bytes = total;
                pending_bytes += total;
                peak_pending = std::max(peak_pending, pending_bytes);
                runs.push_back(std::move(run));
            }

            // ---- emit ----
            if (!write(blk, size_t(B))) return fail("srep: write aborted");
            O = end;

            // drop exhausted runs
            bool any_done = false;
            for (const Run& run : runs)
                if (run.cur == run.n) { any_done = true; break; }
            if (any_done) {
                runs.erase(std::remove_if(runs.begin(), runs.end(),
                                          [&](Run& run) {
                                              if (run.cur < run.n) return false;
                                              pending_bytes -= run.chunk_bytes;
                                              return true;
                                          }),
                           runs.end());
            }
        }

        if (doomed) return fail("srep: destination beyond end of output");
        for (const Run& run : runs)
            if (run.cur < run.n) return fail("srep: destination beyond end of output");
        if (stats) std::fprintf(stderr, "srep: peak pending store %.2f GB\n", double(peak_pending) / 1e9);
        return true;
    } catch (const std::bad_alloc&) {
        return fail("srep: out of memory");
    } catch (const std::length_error&) {
        return fail("srep: out of memory");
    }
}

}  // namespace arcthaw
