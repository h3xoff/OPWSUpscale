#pragma once
// Small Win32 helpers.
#include <windows.h>

#include <string>

namespace opws {

// Directory (with trailing separator) of the given module.
std::wstring ModuleDir(HMODULE module);

}  // namespace opws
