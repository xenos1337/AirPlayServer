#include "DebugLogger.h"
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <atomic>
#include <mutex>
#include <string.h>
#include <share.h>
#include "FgUtf8Utils.h"

namespace {
std::mutex g_mutex;
FILE* g_file = NULL;
std::atomic<bool> g_enabled(false);
std::string g_path;
std::wstring g_widePath;
bool g_filterInstalled = false;
LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = NULL;
}
namespace DebugLogger {
// Callers hold g_mutex, except the crash filter when it cannot get it.
static void WriteV(const char* category, const char* format, va_list ap) {
    if (!g_file) return; SYSTEMTIME st; GetLocalTime(&st);
    fprintf(g_file, "%04u-%02u-%02u %02u:%02u:%02u.%03u [tid=%lu] [%s] ", st.wYear,st.wMonth,st.wDay,st.wHour,st.wMinute,st.wSecond,st.wMilliseconds,GetCurrentThreadId(),category?category:"log");
    vfprintf(g_file, format, ap); fputc('\n', g_file); fflush(g_file);
}
static void WriteUnlocked(const char* category, const char* format, ...) {
    va_list ap; va_start(ap, format); WriteV(category, format, ap); va_end(ap);
}
// Logs an address as module+offset, which maps to a function with that
// module's PDB.
static void WriteAddress(const char* label, const void* address) {
    HMODULE module = NULL;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)address, &module)) {
        GetModuleFileNameA(module, path, MAX_PATH);
    }
    const char* name = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
    unsigned long long offset = module ? (unsigned long long)((const char*)address - (const char*)module)
        : (unsigned long long)address;
    WriteUnlocked("crash", "%s %s+0x%llX", label, name, offset);
}
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* p) {
    const EXCEPTION_RECORD* record = p ? p->ExceptionRecord : NULL;
    // The faulting thread may already hold g_mutex inside Write, so never block on it.
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    WriteUnlocked("crash", "unhandled exception code=0x%08lX", record ? record->ExceptionCode : 0);
    if (record) {
        WriteAddress("at", record->ExceptionAddress);
        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
            WriteUnlocked("crash", "%s address %p", record->ExceptionInformation[0] ? "writing" : "reading",
                (void*)record->ExceptionInformation[1]);
        }
    }
    // The filter runs on the faulting thread, so its stack is still intact.
    void* frames[48];
    USHORT count = CaptureStackBackTrace(0, 48, frames, NULL);
    for (USHORT i = 0; i < count; ++i) {
        WriteAddress("frame", frames[i]);
    }
    if (lock.owns_lock()) lock.unlock();
    return g_previousFilter != NULL ? g_previousFilter(p) : EXCEPTION_CONTINUE_SEARCH;
}
bool Start(const char* commandLine) {
    if (!commandLine || (!strstr(commandLine, "--debug") && !strstr(commandLine, "/debug"))) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) return true;

    wchar_t base[MAX_PATH] = {};
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        length = GetTempPathW(MAX_PATH, base);
        if (length == 0 || length >= MAX_PATH) return false;
    }
    std::wstring folder(base, length);
    while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
    folder += L"\\AirPlayServer"; CreateDirectoryW(folder.c_str(), NULL);
    folder += L"\\logs"; CreateDirectoryW(folder.c_str(), NULL);

    SYSTEMTIME st; GetLocalTime(&st); wchar_t name[64];
    swprintf_s(name, L"\\airplay-%04u%02u%02u-%02u%02u%02u.log", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring path = folder + name;
    g_file = _wfsopen(path.c_str(), L"w", _SH_DENYNO);
    if (!g_file) return false;
    g_widePath = path; g_path = CFgUtf8Utils::UTF16_To_UTF8(path.c_str()); g_enabled = true;
    // A filter left in place by an earlier Stop is still chained; installing
    // it again would make it its own predecessor.
    if (!g_filterInstalled) {
        g_previousFilter = SetUnhandledExceptionFilter(CrashFilter);
        g_filterInstalled = true;
    }
    WriteUnlocked("startup", "debug logging enabled; command line: %s", commandLine); return true;
}
bool Enabled() { return g_enabled; }
const std::string& Path() { return g_path; }
const std::wstring& WidePath() { return g_widePath; }
void Write(const char* category, const char* format, ...) {
    if (!g_enabled) return; std::lock_guard<std::mutex> lock(g_mutex);
    va_list ap; va_start(ap, format); WriteV(category, format, ap); va_end(ap);
}
void Stop() {
    std::lock_guard<std::mutex> lock(g_mutex); g_enabled = false;
    if (g_filterInstalled) {
        // Take the filter out only if nothing was installed on top of it;
        // otherwise that filter still chains to this one.
        LPTOP_LEVEL_EXCEPTION_FILTER current = SetUnhandledExceptionFilter(g_previousFilter);
        if (current == CrashFilter) g_filterInstalled = false;
        else SetUnhandledExceptionFilter(current);
    }
    if (g_file) { WriteUnlocked("shutdown", "server stopped"); fclose(g_file); g_file = NULL; }
}
}
