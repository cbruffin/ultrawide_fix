#pragma once

namespace ultrawide_fix {

// Initialize the file logger. Safe to call multiple times -- only the
// first call has effect. If `path` is null or open fails, all subsequent
// Log() calls are no-ops.
void LogInit(const char* path);

// Append a printf-style line to the log, with a millisecond timestamp.
// Thread-safe. No-op until LogInit succeeds.
void Log(const char* fmt, ...);

} // namespace ultrawide_fix
