#include "awc_layout.h"

#include <cstring>

#include "awc_buf.h"

namespace arcthaw {
namespace {

constexpr size_t kSector = 2048;
constexpr uint32_t kMaxPacketsPerSector = 682;   // (2048 - 2) / 3: every packet takes at least 2 + 1 bytes
constexpr uint8_t kFlagBos = 0x02, kFlagEos = 0x04;

[[noreturn]] void fail(const char* m) { throw AwcError(m); }

// ---- reading the layout ------------------------------------------------------------------------------------------------
struct LayoutReader {
    const uint8_t* p;
    const uint8_t* end;

    size_t left() const { return size_t(end - p); }

    // Unsigned LEB128, at most 5 bytes, the value must fit 32 bits. Longer, truncated or too large: error.
    // (A non-minimal encoding such as 80 00 is accepted: the format description does not forbid it.)
    uint32_t varint() {
        uint64_t v = 0;
        for (int i = 0; i < 5; i++) {
            if (p == end) fail("layout: truncated varint");
            uint8_t b = *p++;
            v |= uint64_t(b & 0x7F) << (7 * i);
            if (!(b & 0x80)) {
                if (v > 0xFFFFFFFFull) fail("layout: varint exceeds 32 bits");
                return uint32_t(v);
            }
        }
        fail("layout: varint longer than 5 bytes");
    }
    uint8_t byte() {
        if (p == end) fail("layout: truncated");
        return *p++;
    }
    const uint8_t* take(size_t n) {
        if (n > left()) fail("layout: read past the end");
        const uint8_t* q = p;
        p += n;
        return q;
    }
};

// ---- walking the Ogg stream --------------------------------------------------------------------------------------------
// The stream is a sequence of links; a link is a run of pages from one with the begin-of-stream flag to one with the
// end-of-stream flag. The reader hands out the packets of the current link (reassembled across pages, from the lacing
// values) and checks the structure the layout relies on. Page checksums are not verified (the archive layer checks the
// CRC-32C of the whole stream).
struct Page {
    size_t table = 0;      // offset of the segment table
    size_t nseg = 0;
    size_t body = 0;       // offset of the page body
    size_t end = 0;        // offset just after the page
    uint8_t flags = 0;
};

class OggLinks {
public:
    OggLinks(const uint8_t* d, size_t n) : d_(d), n_(n) {}

    bool exhausted() const { return !open_ && pos_ == n_; }

    // Starts the next link: a page with the begin-of-stream flag must follow.
    void begin_link() {
        if (open_) fail("ogg: link already open");
        if (pos_ >= n_) fail("ogg: no link left for the layout");
        parse_page(pos_, &cur_);
        if (!(cur_.flags & kFlagBos)) fail("ogg: a link does not start with a begin-of-stream page");
        seg_ = 0;
        boff_ = 0;
        open_ = true;
    }

    // Reads the next packet of the link. Its first min(len, keep) bytes are copied to dst (dst may be null when keep is 0).
    // Returns false if the link has no further packet (the end-of-stream page is used up). Throws if a packet runs past
    // the last page or the stream has no end-of-stream page.
    bool read_packet(uint8_t* dst, size_t keep, size_t* len) {
        size_t total = 0;
        bool any = false;
        for (;;) {
            while (seg_ == cur_.nseg) {
                if (cur_.flags & kFlagEos) {
                    if (!any) return false;
                    fail("ogg: a packet runs past the end-of-stream page");
                }
                next_page();
            }
            const uint8_t v = d_[cur_.table + seg_];
            if (total < keep) {
                size_t c = keep - total < v ? keep - total : v;
                std::memcpy(dst + total, d_ + cur_.body + boff_, c);
            }
            total += v;
            boff_ += v;
            seg_++;
            any = true;
            if (v < 255) {
                *len = total;
                return true;
            }
        }
    }

    // Ends the link: no packet may be left and the end-of-stream page must have been reached.
    void end_link() {
        size_t len;
        if (read_packet(nullptr, 0, &len)) fail("ogg: audio packets left over at the end of a link");
        pos_ = cur_.end;
        open_ = false;
    }

private:
    void parse_page(size_t at, Page* pg) const {
        if (at > n_ || n_ - at < 27) fail("ogg: truncated page header");
        const uint8_t* h = d_ + at;
        if (std::memcmp(h, "OggS", 4) != 0) fail("ogg: missing capture pattern");
        if (h[4] != 0) fail("ogg: unsupported page version");
        pg->flags = h[5];
        pg->nseg = h[26];
        pg->table = at + 27;
        if (n_ - pg->table < pg->nseg) fail("ogg: truncated segment table");
        pg->body = pg->table + pg->nseg;
        size_t blen = 0;
        for (size_t i = 0; i < pg->nseg; i++) blen += d_[pg->table + i];
        if (n_ - pg->body < blen) fail("ogg: truncated page body");
        pg->end = pg->body + blen;
    }

    void next_page() {
        if (cur_.end >= n_) fail("ogg: link without an end-of-stream page");
        Page pg;
        parse_page(cur_.end, &pg);
        if (pg.flags & kFlagBos) fail("ogg: begin-of-stream page inside a link");
        cur_ = pg;
        seg_ = 0;
        boff_ = 0;
    }

    const uint8_t* d_;
    size_t n_;
    size_t pos_ = 0;       // start of the next link
    Page cur_;
    size_t seg_ = 0;       // next segment of cur_
    size_t boff_ = 0;      // body offset of that segment
    bool open_ = false;
};

}  // namespace

void awc_replay_layout(const uint8_t* layout, size_t layout_len, const uint8_t* ogg, size_t ogg_len, uint8_t* out, size_t out_len) {
    LayoutReader L{layout, layout + layout_len};
    OggLinks O(ogg, ogg_len);
    size_t o = 0;   // bytes of `out` produced so far

    for (;;) {
        // Literals.
        const uint32_t n = L.varint();
        if (n > out_len - o) fail("layout: literals exceed the inner block");
        std::memcpy(out + o, L.take(n), n);
        o += n;

        const uint8_t op = L.byte();
        if (op == 0) {
            if (o != out_len) fail("layout: ends before the inner block is complete");
            if (L.left() != 0) fail("layout: data after the end operation");
            if (!O.exhausted()) fail("ogg: links left over at the end of the layout");
            return;
        }
        if (op != 2) fail("layout: unsupported operation");

        // An Opus link.
        const uint32_t sectors = L.varint();
        if (sectors < 1 || sectors > (out_len - o) / kSector) fail("layout: bad sector count");
        O.begin_link();
        uint8_t head[8];
        size_t len = 0;
        if (!O.read_packet(head, sizeof head, &len) || len < 19 || std::memcmp(head, "OpusHead", 8) != 0) fail("ogg: missing OpusHead");
        if (!O.read_packet(head, sizeof head, &len) || len < 16 || std::memcmp(head, "OpusTags", 8) != 0) fail("ogg: missing OpusTags");

        for (uint32_t s = 0; s < sectors; s++) {
            uint8_t* sec = out + o;
            const uint32_t k = L.varint();
            if (k > kMaxPacketsPerSector) fail("layout: too many packets in a sector");
            if (k == 0) {
                std::memcpy(sec, L.take(kSector), kSector);   // a raw sector
            } else {
                size_t used = 0;
                for (uint32_t j = 0; j < k; j++) {
                    // The packet goes straight to its place behind its 2-byte length; at most 2046 - used bytes are kept.
                    if (used + 3 > kSector) fail("layout: sector has no room for another packet");
                    const size_t room = kSector - 2 - used;
                    if (!O.read_packet(sec + used + 2, room, &len)) fail("ogg: out of packets inside a link");
                    if (len < 1 || len > room) fail("ogg: audio packet size out of range");
                    sec[used] = uint8_t(len & 0xFF);
                    sec[used + 1] = uint8_t(len >> 8);
                    used += 2 + len;
                }
                std::memcpy(sec + used, L.take(kSector - used), kSector - used);   // padding
            }
            o += kSector;
        }
        O.end_link();
    }
}

}  // namespace arcthaw
