#include "awc_opus.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

// The vendored C library (third_party/balrogg). Only these two entry points are used; they are declared here instead of
// including the library headers (which are C only). The library has many other generic global symbols (crc32c, xmalloc,
// opus_decode, ...): the build must link its objects into one relocatable object that keeps only these two global (see
// third_party/balrogg/README.md; work/tmp/awc_impl/build.sh does it for the tests).
extern "C" {
int opus_unpack_mem(const uint8_t* data, size_t len, size_t expect, uint8_t** out, size_t* outlen, char* err, size_t errcap);
void opus_unpack_free(uint8_t* p);
}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define AWC_SANITIZED 1
#endif

namespace arcthaw {
namespace {

constexpr uint32_t kMagic = 0x4F574331;   // request / answer marker
constexpr uint64_t kMaxArchive = 1ull << 31;
constexpr uint64_t kMaxOgg = 1ull << 31;
constexpr uint64_t kChildHeadroom = 6ull << 30;   // address space a child may add to what it inherited (see child_limit_memory)

struct Req {
    uint32_t magic;
    uint32_t pad;
    uint64_t len;      // archive bytes that follow
    uint64_t expect;   // Ogg stream length the archive must record
};
struct Resp {
    uint32_t magic;
    uint32_t status;   // 0: `len` bytes of Ogg stream follow; otherwise `len` bytes of message follow
    uint64_t len;
    uint64_t us;       // microseconds spent in the decode
};

bool send_all(int fd, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    while (n) {
        ssize_t r = ::send(fd, b, std::min<size_t>(n, 1u << 30), MSG_NOSIGNAL);   // no SIGPIPE if the peer is gone
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        b += r;
        n -= size_t(r);
    }
    return true;
}

// Returns 1 if n bytes were read, 0 at end of file before the first byte, -1 on an error or end of file in the middle.
int recv_all(int fd, void* p, size_t n) {
    uint8_t* b = static_cast<uint8_t*>(p);
    size_t got = 0;
    while (got < n) {
        ssize_t r = ::recv(fd, b + got, std::min<size_t>(n - got, 1u << 30), 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return got == 0 ? 0 : -1;
        got += size_t(r);
    }
    return 1;
}

// ---- the child ---------------------------------------------------------------------------------------------------------
void child_close_other_fds(int keep) {
    // The child must not hold the other children's sockets, the caller's input/output descriptors or anything else: they
    // would keep pipes open (no end of file for their readers) after the parent is done.
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, 3u, unsigned(keep - 1), 0u) == 0 && ::syscall(SYS_close_range, unsigned(keep + 1), ~0u, 0u) == 0)
        return;
#endif
    long maxfd = ::sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 3; fd < maxfd; fd++)
        if (fd != keep) ::close(fd);
}

// A decode that needs far more memory than expected (a hostile size) must fail cleanly instead of exhausting the machine:
// cap the address space at what the child inherited plus a generous allowance.
void child_limit_memory() {
#ifndef AWC_SANITIZED
    // Current address space size from /proc/self/statm (plain system calls: no stdio in a freshly forked child).
    int fd = ::open("/proc/self/statm", O_RDONLY);
    if (fd < 0) return;
    char buf[64];
    ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    unsigned long pages = 0;
    for (const char* q = buf; *q >= '0' && *q <= '9'; q++) pages = pages * 10 + unsigned(*q - '0');
    if (pages == 0) return;
    rlim_t lim = rlim_t(pages) * rlim_t(::sysconf(_SC_PAGESIZE)) + rlim_t(kChildHeadroom);
    struct rlimit rl;
    if (::getrlimit(RLIMIT_AS, &rl) != 0) return;
    if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > lim) {
        rl.rlim_cur = lim;
        ::setrlimit(RLIMIT_AS, &rl);
    }
#endif
}

[[noreturn]] void child_main(int sock0) {
    // Move the socket out of the way of the standard descriptors (they are re-pointed below), then drop everything else.
    int sock = ::fcntl(sock0, F_DUPFD_CLOEXEC, 10);
    if (sock < 10) ::_exit(70);
    child_close_other_fds(sock);
    int nul = ::open("/dev/null", O_RDWR);
    if (nul >= 0) {
        ::dup2(nul, 0);
        ::dup2(nul, 1);
        if (nul > 2) ::close(nul);
    }
    // Environment switches of the library that must not influence the decode.
    ::unsetenv("BLR_SIMD");
    ::unsetenv("BLR_REGION");
    ::unsetenv("BLR_MEMCAP");
    child_limit_memory();

    for (;;) {
        Req rq;
        int r = recv_all(sock, &rq, sizeof rq);
        if (r == 0) ::_exit(0);   // the parent closed its end: done
        if (r < 0 || rq.magic != kMagic || rq.len > kMaxArchive || rq.expect > kMaxOgg) ::_exit(70);

        Resp rs{kMagic, 1, 0, 0};
        char msg[256];
        msg[0] = 0;
        uint8_t* ogg = nullptr;
        size_t ogg_len = 0;
        uint8_t* in = static_cast<uint8_t*>(std::malloc(rq.len ? size_t(rq.len) : 1));
        if (!in) {
            std::snprintf(msg, sizeof msg, "out of memory for the archive");
        } else {
            if (recv_all(sock, in, size_t(rq.len)) != 1 && rq.len) ::_exit(70);
            auto t0 = std::chrono::steady_clock::now();
            int rc = opus_unpack_mem(in, size_t(rq.len), size_t(rq.expect), &ogg, &ogg_len, msg, sizeof msg);
            rs.us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
            std::free(in);
            if (rc == 0 && ogg_len == rq.expect) {
                rs.status = 0;
                rs.len = ogg_len;
            } else if (rc == 0) {
                std::snprintf(msg, sizeof msg, "decoded length differs");
            }
        }
        bool ok;
        if (rs.status == 0) {
            ok = send_all(sock, &rs, sizeof rs) && send_all(sock, ogg, ogg_len);
            opus_unpack_free(ogg);
        } else {
            msg[sizeof msg - 1] = 0;
            rs.len = std::strlen(msg);
            ok = send_all(sock, &rs, sizeof rs) && send_all(sock, msg, size_t(rs.len));
            // After a failure the library's global state is unusable: this worker is finished.
            ::_exit(ok ? 0 : 70);
        }
        if (!ok) ::_exit(70);
    }
}

}  // namespace

unsigned OpusPool::start(unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        int sv[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) break;
        int buf = 4 << 20;   // large buffers: the archives and the Ogg streams are megabytes
        ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
        ::setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        ::setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
        ::setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(sv[0]);
            ::close(sv[1]);
            break;
        }
        if (pid == 0) {
            ::close(sv[0]);
            child_main(sv[1]);   // never returns
        }
        ::close(sv[1]);
        auto p = std::make_unique<Proc>();
        p->pid = pid;
        p->fd = sv[0];
        procs_.push_back(std::move(p));
    }
    return unsigned(procs_.size());
}

void OpusPool::decode(unsigned worker, const uint8_t* archive, size_t n, size_t expect, Buf* ogg, uint64_t* cpu_us) {
    Proc& pr = *procs_.at(worker);
    auto die = [&](const std::string& why) {
        if (!pr.killed.exchange(true)) ::kill(pr.pid, SIGKILL);   // never reuse a worker that failed
        throw AwcError(why);
    };
    if (pr.killed.load()) throw AwcError("opus worker is not running");
    Req rq{kMagic, 0, uint64_t(n), uint64_t(expect)};
    if (!send_all(pr.fd, &rq, sizeof rq) || !send_all(pr.fd, archive, n)) die("opus worker died");
    Resp rs;
    if (recv_all(pr.fd, &rs, sizeof rs) != 1) die("opus worker died");
    if (rs.magic != kMagic) die("opus worker sent a bad answer");
    if (rs.status != 0) {
        char msg[257];
        size_t m = size_t(std::min<uint64_t>(rs.len, 256));
        if (recv_all(pr.fd, msg, m) != 1) die("opus worker died");
        msg[m] = 0;
        die(std::string("opus: ") + msg);
    }
    if (rs.len != expect) die("opus worker sent a bad answer");
    ogg->resize(expect);
    if (recv_all(pr.fd, ogg->data(), expect) != 1) die("opus worker died");
    *cpu_us = rs.us;
}

void OpusPool::kill_all() {
    for (auto& p : procs_)
        if (!p->killed.exchange(true)) ::kill(p->pid, SIGKILL);
}

void OpusPool::stop() {
    kill_all();
    for (auto& p : procs_) {
        if (p->fd >= 0) {
            ::close(p->fd);
            p->fd = -1;
        }
        if (p->pid > 0) {
            int st;
            while (::waitpid(p->pid, &st, 0) < 0 && errno == EINTR) {
            }
            p->pid = -1;
        }
    }
    procs_.clear();
}

}  // namespace arcthaw
