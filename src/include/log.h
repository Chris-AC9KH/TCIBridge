#pragma once

enum class LogLevel : int {
    Debug = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3,
};

void tci_set_log_level(LogLevel min_level);
LogLevel tci_get_log_level();

#if defined(__GNUC__)
#define TCI_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define TCI_PRINTF(a, b)
#endif

void tci_log(LogLevel level, const char* fmt, ...) TCI_PRINTF(2, 3);

#define LOG_DEBUG(...) tci_log(LogLevel::Debug, __VA_ARGS__)
#define LOG_INFO(...)  tci_log(LogLevel::Info,  __VA_ARGS__)
#define LOG_WARN(...)  tci_log(LogLevel::Warn,  __VA_ARGS__)
#define LOG_ERROR(...) tci_log(LogLevel::Error, __VA_ARGS__)
