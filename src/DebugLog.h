#pragma once

#include <windows.h>
#include <strsafe.h>
#include <cstdarg>
#include <cstring>
#include <new>
#include <mutex>
#include <string>

struct MmtTlvDebugLogConfig {
    std::wstring filePath;
    std::wstring openPath;
    HANDLE fileHandle = INVALID_HANDLE_VALUE;
    bool verbose = false;
    long long playbackTraceCenterMs = -1;
    long long playbackTraceWindowMs = 3000;

    ~MmtTlvDebugLogConfig()
    {
        CloseFile();
    }

    void CloseFile()
    {
        if (fileHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(fileHandle);
            fileHandle = INVALID_HANDLE_VALUE;
        }
        openPath.clear();
    }
};

inline MmtTlvDebugLogConfig& MmtTlvDebugLogState()
{
    static MmtTlvDebugLogConfig state;
    return state;
}

inline std::mutex& MmtTlvDebugLogMutex()
{
    static std::mutex mutex;
    return mutex;
}

inline void MmtTlvConfigureDebugLog(const std::wstring& filePath, bool verbose,
                                    long long playbackTraceCenterMs = -1,
                                    long long playbackTraceWindowMs = 3000)
{
    std::lock_guard<std::mutex> lock(MmtTlvDebugLogMutex());
    auto& state = MmtTlvDebugLogState();
    if (state.filePath != filePath) {
        state.CloseFile();
        state.filePath = filePath;
    }
    state.verbose = verbose;
    state.playbackTraceCenterMs = playbackTraceCenterMs;
    state.playbackTraceWindowMs = playbackTraceWindowMs > 0 ? playbackTraceWindowMs : 3000;
}

inline bool MmtTlvIsPlaybackTraceTimeMs(long long timeMs)
{
    std::lock_guard<std::mutex> lock(MmtTlvDebugLogMutex());
    const auto& state = MmtTlvDebugLogState();
    if (state.playbackTraceCenterMs < 0 || timeMs < 0)
        return false;
    const long long delta = timeMs - state.playbackTraceCenterMs;
    return delta >= -state.playbackTraceWindowMs && delta <= state.playbackTraceWindowMs;
}

inline bool MmtTlvIsVerboseLogEnabled()
{
#if defined(_DEBUG) || defined(DEBUG)
    return true;
#else
    std::lock_guard<std::mutex> lock(MmtTlvDebugLogMutex());
    return MmtTlvDebugLogState().verbose;
#endif
}

inline std::wstring MmtTlvDebugLogPath()
{
    std::lock_guard<std::mutex> lock(MmtTlvDebugLogMutex());
    return MmtTlvDebugLogState().filePath;
}

inline bool MmtTlvHasDebugLogFile()
{
    std::lock_guard<std::mutex> lock(MmtTlvDebugLogMutex());
    return !MmtTlvDebugLogState().filePath.empty();
}

// Milliseconds since the first logged line, at microsecond resolution. The
// baseline is per process, so the gap between two lines is the time spent
// between them - the only way to tell where a slow open or a stall went.
inline double MmtTlvElapsedMs()
{
    static const LONGLONG start = []() {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }();
    LARGE_INTEGER frequency{};
    LARGE_INTEGER now{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    if (frequency.QuadPart == 0)
        return 0.0;
    const LONGLONG elapsed = now.QuadPart > start ? (now.QuadPart - start) : 0;
    return static_cast<double>(elapsed) * 1000.0 /
           static_cast<double>(frequency.QuadPart);
}

inline void MmtTlvLogFileLine(const WCHAR* text)
{
    std::lock_guard<std::mutex> lock(MmtTlvDebugLogMutex());
    auto& state = MmtTlvDebugLogState();
    if (state.filePath.empty())
        return;

    if (state.fileHandle == INVALID_HANDLE_VALUE || state.openPath != state.filePath) {
        state.CloseFile();
        state.fileHandle = CreateFileW(
            state.filePath.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (state.fileHandle == INVALID_HANDLE_VALUE)
            return;
        state.openPath = state.filePath;
    }

    // The timestamp joins the line in one buffer under the log mutex so lines
    // remain strictly chronological and never interleave.
    char prefix[32] = {};
    size_t prefixLen = 0;
    if (SUCCEEDED(StringCchPrintfA(prefix, ARRAYSIZE(prefix), "[%11.3f] ", MmtTlvElapsedMs())))
        prefixLen = strlen(prefix);

    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes > 1) {
        char stackBuf[2048];
        char* out = stackBuf;
        const size_t needed = prefixLen + static_cast<size_t>(bytes);
        if (needed > sizeof(stackBuf)) {
            out = new (std::nothrow) char[needed];
        }
        if (out) {
            if (prefixLen)
                memcpy(out, prefix, prefixLen);
            int writtenBytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, out + prefixLen, bytes,
                                                   nullptr, nullptr);
            if (writtenBytes > 1) {
                DWORD ignored = 0;
                WriteFile(state.fileHandle, out, static_cast<DWORD>(prefixLen + writtenBytes - 1),
                          &ignored, nullptr);
            }
            if (out != stackBuf)
                delete[] out;
        }
    }
}

inline void MmtTlvEnsureLogNewline(WCHAR* buf, size_t count, HRESULT hr)
{
    if (hr == STRSAFE_E_INSUFFICIENT_BUFFER && count >= 2) {
        buf[count - 2] = L'\n';
        buf[count - 1] = L'\0';
    }
}

inline void MmtTlvLogInfo(const WCHAR* format, ...)
{
    const bool verbose = MmtTlvIsVerboseLogEnabled();
    const bool hasFile = MmtTlvHasDebugLogFile();
    if (!verbose && !hasFile) {
        UNREFERENCED_PARAMETER(format);
        return;
    }

    WCHAR buf[1024];
    va_list args;
    va_start(args, format);
    const HRESULT hr = StringCchVPrintfW(buf, ARRAYSIZE(buf), format, args);
    va_end(args);
    MmtTlvEnsureLogNewline(buf, ARRAYSIZE(buf), hr);
    if (verbose)
        OutputDebugStringW(buf);
    if (hasFile)
        MmtTlvLogFileLine(buf);
}

inline void MmtTlvLogDebug(const WCHAR* format, ...)
{
    if (!MmtTlvIsVerboseLogEnabled()) {
        UNREFERENCED_PARAMETER(format);
        return;
    }

    WCHAR buf[1024];
    va_list args;
    va_start(args, format);
    const HRESULT hr = StringCchVPrintfW(buf, ARRAYSIZE(buf), format, args);
    va_end(args);
    MmtTlvEnsureLogNewline(buf, ARRAYSIZE(buf), hr);
    OutputDebugStringW(buf);
    MmtTlvLogFileLine(buf);
}
