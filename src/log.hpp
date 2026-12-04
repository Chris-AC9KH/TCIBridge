#pragma once
// Tiny thread-safe logger: "2026-11-22 14:03:11 [INFO] message" on stderr.
// (stderr goes to the journal under systemd, and to the log file in the Mac .app.)

enum class LogLevel { Info, Warn, Error };

#if defined(__GNUC__)
#define TCI_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define TCI_PRINTF(a, b)
#endif

void tci_log(LogLevel level, const char* fmt, ...) TCI_PRINTF(2, 3);

#define LOG_INFO(...)  tci_log(LogLevel::Info, __VA_ARGS__)
#define LOG_WARN(...)  tci_log(LogLevel::Warn, __VA_ARGS__)
#define LOG_ERROR(...) tci_log(LogLevel::Error, __VA_ARGS__)
