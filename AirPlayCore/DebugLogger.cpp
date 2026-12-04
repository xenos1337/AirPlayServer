#include "DebugLogger.h"
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <mutex>
#include <time.h>
#include <string.h>
#include <share.h>

namespace { std::mutex g_mutex; FILE* g_file = NULL; bool g_enabled = false; std::string g_path; LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = NULL; }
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
    char dir[MAX_PATH] = {}; GetEnvironmentVariableA("LOCALAPPDATA", dir, sizeof(dir));
    if (!dir[0]) GetTempPathA(sizeof(dir), dir);
    char folder[MAX_PATH] = {}; _snprintf_s(folder, sizeof(folder), _TRUNCATE, "%s\\AirPlayServer\\logs", dir);
    CreateDirectoryA((std::string(dir) + "\\AirPlayServer").c_str(), NULL); CreateDirectoryA(folder, NULL);
    SYSTEMTIME st; GetLocalTime(&st); char path[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\airplay-%04u%02u%02u-%02u%02u%02u.log", folder, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_file = _fsopen(path, "w", _SH_DENYNO);
    if (!g_file) return false; g_path = path; g_enabled = true;
    g_previousFilter = SetUnhandledExceptionFilter(CrashFilter);
    Write("startup", "debug logging enabled; command line: %s", commandLine); return true;
}
bool Enabled() { return g_enabled; }
const std::string& Path() { return g_path; }
void Write(const char* category, const char* format, ...) {
    if (!g_enabled) return; std::lock_guard<std::mutex> lock(g_mutex);
    va_list ap; va_start(ap, format); WriteV(category, format, ap); va_end(ap);
}
void Stop() {
    std::lock_guard<std::mutex> lock(g_mutex); g_enabled = false;
    if (g_file) { WriteUnlocked("shutdown", "server stopped"); fclose(g_file); g_file = NULL; }
}
}
