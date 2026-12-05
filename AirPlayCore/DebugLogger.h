#pragma once

#include <string>

namespace DebugLogger {
bool Start(const char* commandLine);
bool Enabled();
// The log file's path, as UTF-8 and as UTF-16.
const std::string& Path();
const std::wstring& WidePath();
void Write(const char* category, const char* format, ...);
void Stop();
}
