// Run log and the interim fatal reporter. Task 9 extends fatal() into full
// crash/guest reports.
#pragma once
#include <string>

#define UC2RT_API __attribute__((visibility("default")))

namespace uc2rt {

// Opens (truncating) the run log, creating parent directories. Returns false
// and sets `err` on failure; logging to an unopened log is a no-op.
UC2RT_API bool log_open(const std::string &path, std::string &err);
UC2RT_API void log_close();

// printf-style line, prefixed with seconds since log_open and newline-terminated.
UC2RT_API void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Writes `msg` to stderr and to the log, then exits the process with
// `exit_code` (no atexit handlers, no unwinding).
[[noreturn]] UC2RT_API void fatal(int exit_code, const std::string &msg);

}  // namespace uc2rt
