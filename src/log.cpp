#include "log.hpp"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>

void tci_log(LogLevel level, const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    // Messages can contain text received from the network; neutralise control
    // characters so nobody can forge log lines with embedded newlines.
    for (char* p = buf; *p; ++p)
        if (static_cast<unsigned char>(*p) < 0x20) *p = ' ';

    const char* name = level == LogLevel::Info ? "INFO" : level == LogLevel::Warn ? "WARNING" : "ERROR";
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
