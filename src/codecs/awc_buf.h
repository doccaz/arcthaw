// Small helpers shared by the "awc" decoder files.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>

namespace arcthaw {

// Every failure inside the decoder is reported by throwing this; the entry point turns it into the error string.
struct AwcError : std::runtime_error {
    explicit AwcError(const std::string& m) : std::runtime_error(m) {}
};

// A malloc'ed byte buffer that is NOT zero-filled: a large capacity costs address space, not memory, until the bytes are
// really written (hostile sizes therefore cannot force a large up-front commit). Growing uses realloc, which moves large
// blocks without copying them on Linux.
class Buf {
public:
    Buf() = default;
    explicit Buf(size_t n) { resize(n); }
    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;
    Buf(Buf&& o) noexcept : p_(o.p_), n_(o.n_), cap_(o.cap_) { o.p_ = nullptr; o.n_ = o.cap_ = 0; }
    Buf& operator=(Buf&& o) noexcept {
        if (this != &o) {
            std::free(p_);
            p_ = o.p_; n_ = o.n_; cap_ = o.cap_;
            o.p_ = nullptr; o.n_ = o.cap_ = 0;
        }
        return *this;
    }
    ~Buf() { std::free(p_); }

    uint8_t* data() { return p_; }
    const uint8_t* data() const { return p_; }
    size_t size() const { return n_; }
    size_t capacity() const { return cap_; }

    // Makes room for at least n bytes (contents up to size() are kept). Throws std::bad_alloc.
    void reserve(size_t n) {
        if (n <= cap_) return;
        void* q = std::realloc(p_, n ? n : 1);
        if (!q) throw std::bad_alloc();
        p_ = static_cast<uint8_t*>(q);
        cap_ = n;
    }
    // Sets the size (the bytes between the old and the new size are uninitialised).
    void resize(size_t n) {
        reserve(n);
        n_ = n;
    }
    // Replaces the buffer by an empty one of capacity >= n, without keeping the old bytes (no copy).
    void reset_capacity(size_t n) {
        if (n <= cap_) { n_ = 0; return; }
        std::free(p_);
        p_ = nullptr; n_ = cap_ = 0;
        reserve(n);
    }
    void clear_and_free() {
        std::free(p_);
        p_ = nullptr; n_ = cap_ = 0;
    }

private:
    uint8_t* p_ = nullptr;
    size_t n_ = 0, cap_ = 0;
};

inline uint32_t rd32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint64_t rd64(const uint8_t* p) { return uint64_t(rd32(p)) | uint64_t(rd32(p + 4)) << 32; }

}  // namespace arcthaw
