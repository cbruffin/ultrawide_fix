#include "log.h"

#include <windows.h>
#include <cstdarg>
#include <cstdio>

namespace ultrawide_fix {
namespace {

FILE*            sFile      = nullptr;
CRITICAL_SECTION sLock      = {};
bool             sLockReady = false;

} // namespace

void LogInit(const char* path)
{
    if (sFile || !path) return;
    if (!sLockReady)
    {
        InitializeCriticalSection(&sLock);
        sLockReady = true;
    }
    fopen_s(&sFile, path, "a");
    if (!sFile) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(sFile,
            "\n=== addon load %04u-%02u-%02u %02u:%02u:%02u.%03u  pid=%lu ===\n",
            st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
            GetCurrentProcessId());
    fflush(sFile);
}

void Log(const char* fmt, ...)
{
    if (!sFile || !sLockReady) return;
    EnterCriticalSection(&sLock);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(sFile, "[%02u:%02u:%02u.%03u] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    va_list args;
    va_start(args, fmt);
    vfprintf(sFile, fmt, args);
    va_end(args);

    fputc('\n', sFile);
    fflush(sFile);

    LeaveCriticalSection(&sLock);
}

} // namespace ultrawide_fix
