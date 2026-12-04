#pragma once
#include <sys/types.h>

#include <optional>
#include <string>
#include <vector>

class Process {
public:
    Process() = default;
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    bool start(const std::vector<std::string>& args, bool capture_stderr = false);
    std::string read_stderr();
    bool running();
    void terminate();

private:
    pid_t pid_ = -1;
    int err_fd_ = -1;
};

std::optional<std::string> run_capture(const std::vector<std::string>& args);
