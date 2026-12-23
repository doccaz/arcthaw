// Tiny fork/exec helper with pipe plumbing.
#pragma once
#include <sys/types.h>
#include <string>
#include <vector>

namespace arcthaw {

struct Child {
    pid_t pid = -1;
    int in_fd = -1;     // we write here (child's stdin) if a pipe was requested
    int out_fd = -1;    // we read here (child's stdout) if a pipe was requested
};

// stdin_fd/stdout_fd: >=0 -> use this descriptor for the child (parent keeps ownership of its copy),
//                     -1 -> create a pipe and return our end in Child. stderr is appended to `log_path` (or inherited if empty).
Child spawn(const std::vector<std::string>& argv, int stdin_fd, int stdout_fd, const std::string& log_path, const std::string& cwd = "");
int wait_child(Child& c);   // returns exit status, or 128+signal
void make_pipe(int& rd, int& wr, size_t bufsize = 0);
void close_fd(int& fd);
bool write_all(int fd, const void* buf, size_t n);
}  // namespace arcthaw
