#include "include/log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>

namespace {
std::atomic<LogLevel> g_min_level{LogLevel::Info};
}  // namespace

void tci_set_log_level(LogLevel min_level) {
    g_min_level.store(min_level, std::memory_order_relaxed);
}

LogLevel tci_get_log_level() {
    return g_min_level.load(std::memory_order_relaxed);
}

void tci_log(LogLevel level, const char* fmt, ...) {
    if (level < g_min_level.load(std::memory_order_relaxed)) {
        return;
    }

    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    // Messages can contain text received from the network; neutralise control
    // characters so nobody can forge log lines with embedded newlines.
    for (char* p = buf; *p; ++p)
        if (static_cast<unsigned char>(*p) < 0x20) *p = ' ';

    const char* name = "INFO";
    switch (level) {
        case LogLevel::Debug: name = "DEBUG";   break;
        case LogLevel::Info:  name = "INFO";    break;
        case LogLevel::Warn:  name = "WARNING"; break;
        case LogLevel::Error: name = "ERROR";   break;
    }

    std::time_t t = std::time(nullptr);
    std::tm tmv;
    localtime_r(&t, &tmv);
    char ts[32];
    std::strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tmv);

    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    std::fprintf(stderr, "%s [%s] %s\n", ts, name, buf);
    std::fflush(stderr);
}
