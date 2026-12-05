#include "include/process.h"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <thread>

extern char** environ;

namespace {
std::vector<char*> make_argv(const std::vector<std::string>& args) {
    std::vector<char*> v;
    for (const std::string& a : args) v.push_back(const_cast<char*>(a.c_str()));
    v.push_back(nullptr);
    return v;
}
}  // namespace

Process::~Process() {
    terminate();
    if (err_fd_ >= 0) ::close(err_fd_);
}

bool Process::start(const std::vector<std::string>& args, bool capture_stderr) {
    terminate();
    if (err_fd_ >= 0) { ::close(err_fd_); err_fd_ = -1; }
    if (args.empty()) return false;

    int ep[2] = {-1, -1};
    if (capture_stderr && ::pipe(ep) != 0) return false;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (capture_stderr) {
        posix_spawn_file_actions_adddup2(&fa, ep[1], STDERR_FILENO);
        posix_spawn_file_actions_addclose(&fa, ep[0]);
        posix_spawn_file_actions_addclose(&fa, ep[1]);
    } else {
        posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    auto argv = make_argv(args);
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, args[0].c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (capture_stderr) {
        ::close(ep[1]);
        if (rc == 0) {
            err_fd_ = ep[0];
            ::fcntl(err_fd_, F_SETFL, ::fcntl(err_fd_, F_GETFL, 0) | O_NONBLOCK);
            ::fcntl(err_fd_, F_SETFD, FD_CLOEXEC);
        } else {
            ::close(ep[0]);
        }
    }
    if (rc != 0) return false;
    pid_ = pid;
    return true;
}

std::string Process::read_stderr() {
    std::string out;
    if (err_fd_ < 0) return out;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(err_fd_, buf, sizeof buf);
        if (n > 0) { out.append(buf, static_cast<size_t>(n)); if (out.size() > 65536) break; }
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    return out;
}

bool Process::running() {
    if (pid_ <= 0) return false;
    int status = 0;
    pid_t r = ::waitpid(pid_, &status, WNOHANG);
    if (r == 0) return true;
    pid_ = -1;   // exited (or already gone)
    return false;
}

void Process::terminate() {
    if (pid_ <= 0) return;
    ::kill(pid_, SIGTERM);
    for (int i = 0; i < 40; ++i) {
        int status = 0;
        if (::waitpid(pid_, &status, WNOHANG) != 0) { pid_ = -1; return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(pid_, SIGKILL);
    int status = 0;
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
}

std::optional<std::string> run_capture(const std::vector<std::string>& args) {
    if (args.empty()) return std::nullopt;
    int fds[2];
    if (::pipe(fds) != 0) return std::nullopt;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    auto argv = make_argv(args);
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, args[0].c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(fds[1]);
    if (rc != 0) { ::close(fds[0]); return std::nullopt; }

    std::string out;
    char buf[8192];
    for (;;) {
        ssize_t n = ::read(fds[0], buf, sizeof buf);
        if (n > 0) { out.append(buf, static_cast<size_t>(n)); if (out.size() > (16u << 20)) break; }
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return out;
}
