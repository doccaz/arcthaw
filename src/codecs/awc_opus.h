// Worker processes for the Opus archive decode of the "awc" decoder.
// The vendored balrogg library keeps process-global model state, so two decodes must never overlap in one process. Each
// worker is therefore a forked child process (no exec: it runs the library code that is linked into this program) that
// decodes one archive at a time; the parent talks to it through a unix socket pair. A child that fails or dies is never
// reused: any failure ends the whole decode.
#pragma once
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "awc_buf.h"

namespace arcthaw {

class OpusPool {
public:
    OpusPool() = default;
    ~OpusPool() { stop(); }
    OpusPool(const OpusPool&) = delete;
    OpusPool& operator=(const OpusPool&) = delete;

    // Forks up to n children; returns how many could be started. Call it before the calling program starts threads of
    // its own for this job: a fork in a multi-threaded process is only safe for code that does not need locks held by
    // other threads.
    unsigned start(unsigned n);

    // Decodes the Opus archive archive[0 .. n) with child `worker` into an Ogg stream of exactly `expect` bytes (the
    // archive must record that length). Blocks until done. Different workers may be used from different threads at the
    // same time; one worker from one thread at a time. Throws AwcError on failure (worker dead, library error, bad
    // answer). `cpu_us` receives the time the child spent decoding.
    void decode(unsigned worker, const uint8_t* archive, size_t n, size_t expect, Buf* ogg, uint64_t* cpu_us);

    // Kills all children that are still running (thread-safe, idempotent). Threads blocked in decode() then fail.
    void kill_all();

    // Kills and reaps all children (no zombie is left) and closes the sockets. Call it after the threads that use decode()
    // have finished.
    void stop();

    unsigned size() const { return unsigned(procs_.size()); }

private:
    struct Proc {
        pid_t pid = -1;
        int fd = -1;
        std::atomic<bool> killed{false};
    };
    std::vector<std::unique_ptr<Proc>> procs_;
};

}  // namespace arcthaw
