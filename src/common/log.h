#pragma once
// Tiny thread-safe file logger (flushes every line so a crash still leaves a useful log).
#include <string>

namespace opws::log {

bool Open(const std::wstring& path);
void Write(const char* fmt, ...);

}  // namespace opws::log

#define OPWS_LOG(...) ::opws::log::Write(__VA_ARGS__)
