#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace opws::log {

namespace {
std::mutex g_mutex;
FILE* g_file = nullptr;
}  // namespace

bool Open(const std::wstring& path) {
    std::lock_guard lock(g_mutex);
    if (g_file) return true;
    g_file = _wfopen(path.c_str(), L"w");
    return g_file != nullptr;
}

void Write(const char* fmt, ...) {
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard lock(g_mutex);
    if (!g_file) return;
    fprintf(g_file, "[%02u:%02u:%02u.%03u] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, msg);
    fflush(g_file);
}

}  // namespace opws::log
