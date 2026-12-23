#include "process.h"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace arcthaw {

void make_pipe(int& rd, int& wr, size_t bufsize) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) throw std::runtime_error(std::string("pipe2: ") + std::strerror(errno));
    if (bufsize) ::fcntl(fds[0], F_SETPIPE_SZ, int(bufsize));
    rd = fds[0]; wr = fds[1];
}

void close_fd(int& fd) { if (fd >= 0) { ::close(fd); fd = -1; } }

bool write_all(int fd, const void* buf, size_t n) {
    auto* p = static_cast<const uint8_t*>(buf);
    while (n) {
        ssize_t r = ::write(fd, p, n);
        if (r < 0) { if (errno == EINTR) continue; return false; }
        p += r; n -= size_t(r);
    }
    return true;
}

Child spawn(const std::vector<std::string>& argv, int stdin_fd, int stdout_fd, const std::string& log_path, const std::string& cwd) {
    Child c;
    int in_r = -1, in_w = -1, out_r = -1, out_w = -1;
    if (stdin_fd < 0) { make_pipe(in_r, in_w); stdin_fd = in_r; }
    if (stdout_fd < 0) { make_pipe(out_r, out_w); stdout_fd = out_w; }
    // Python-under-Wine dies at start-up if stderr is a regular file, so stderr is always a pipe drained into the log file.
    int err_r = -1, err_w = -1, logfd = -1;
    make_pipe(err_r, err_w, 1 << 16);
    logfd = err_w;
    std::vector<char*> av; for (auto& s : argv) av.push_back(const_cast<char*>(s.c_str())); av.push_back(nullptr);
    pid_t pid = ::fork();
    if (pid < 0) throw std::runtime_error("fork failed");
    if (pid == 0) {
        ::dup2(stdin_fd, 0); ::dup2(stdout_fd, 1);
        if (logfd >= 0) ::dup2(logfd, 2);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) _exit(126);
        ::execvp(av[0], av.data());
        _exit(127);
    }
    close_fd(err_w);
    std::thread([err_r, log_path] {
        int out = log_path.empty() ? -1 : ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        char b[4096]; ssize_t r;
        while ((r = ::read(err_r, b, sizeof b)) > 0) { if (out >= 0) (void)!::write(out, b, size_t(r)); else (void)!::write(2, b, size_t(r)); }
        ::close(err_r); if (out >= 0) ::close(out);
    }).detach();
    close_fd(in_r); close_fd(out_w);
    c.pid = pid; c.in_fd = in_w; c.out_fd = out_r;
    return c;
}

int wait_child(Child& c) {
    close_fd(c.in_fd);
    int st = 0;
    while (::waitpid(c.pid, &st, 0) < 0) if (errno != EINTR) return -1;
    c.pid = -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
}  // namespace arcthaw
