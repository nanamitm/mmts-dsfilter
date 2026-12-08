#include "MmtTlvSplitter.h"
#include "DebugLog.h"
#include "Guids.h"
#include "stream.h"     // MmtTlv::Common::ReadStream
#include "TtmlModel.h"
#include "MmtsEditParser.h"
#include "ttml/drcs.h"
#include "mpt.h"
#include "mhAudioComponentDescriptor.h"
#include "mhStreamIdentificationDescriptor.h"
// The version this build comes from. The Visual Studio project writes the
// header before building (tools/generate-version-header.ps1), the way
// TVTest's TVTestVersionHashGen.bat does; other builds do without it.
#if __has_include("MmtsDsfilterVersion.h")
#include "MmtsDsfilterVersion.h"
#endif
#ifndef MMTS_DSFILTER_VERSION_STRING_W
#define MMTS_DSFILTER_VERSION_STRING_W L"unknown"
#endif
#include <fstream>
#include <strmif.h>
#include <cwchar>
#include <cwctype>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <climits>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

static const WCHAR kFilterName[] = L"MMT/TLV Splitter";
static constexpr double kAssLineHeightRatio = 1.18;
static constexpr double kAssSubtitleMargin = 20.0;
static constexpr uint8_t kDefaultBackgroundRgb = 0x30;
static constexpr long long kMaxMmtsMapSize = 64LL * 1024 * 1024;
static constexpr uint32_t kMaxMmtsMapTracks = 1024;
static constexpr uint32_t kMaxMmtsMapMptChanges = 100000;
static constexpr uint32_t kMaxMmtsMapPoints = 1000000;
static constexpr uint32_t kMaxMmtsMapMptTracks = 1024;
static constexpr uint32_t kMaxMmtsMapTextLines = 2000000;
static constexpr size_t kMaxMmtsMapTextLine = 4096;
static constexpr long long kMaxMmtsMapTimeMs = 24LL * 60 * 60 * 1000;

#define LogMsg MmtTlvLogInfo
#define LogDetail MmtTlvLogDebug

static const WCHAR* PositioningName(DWORD flags)
{
    switch (flags & AM_SEEKING_PositioningBitsMask) {
    case AM_SEEKING_NoPositioning:          return L"none";
    case AM_SEEKING_AbsolutePositioning:    return L"absolute";
    case AM_SEEKING_RelativePositioning:    return L"relative";
    case AM_SEEKING_IncrementalPositioning: return L"incremental";
    default:                                return L"unknown";
    }
}

static REFERENCE_TIME ToSegmentTime(REFERENCE_TIME rt, REFERENCE_TIME segmentStart)
{
    if (rt < 0)
        return rt;
    rt -= segmentStart;
    return rt < 0 ? 0 : rt;
}

static bool IsCaptionComponentTag(int componentTag)
{
    return componentTag >= 0x30 && componentTag <= 0x37;
}

// A superimpose is an overlay the broadcaster puts over the running captions -
// an earthquake bulletin, say - not an alternative to them. It arrives as its
// own stpp asset with its own packet id, which is why it would otherwise get a
// pin, and therefore a subtitle track, of its own.
static bool IsSuperimposeComponentTag(int componentTag)
{
    return componentTag >= 0x38 && componentTag <= 0x3F;
}

// Which subtitle pin a cue belongs on. A merged superimpose goes to the caption
// pin; otherwise the tag identifies the track, and the stream index is the
// fallback for an asset that declared no tag. The index alone cannot identify a
// track across a channel change, because the next channel's assets reuse it.
static bool SubtitleCueMatchesPin(int cueComponentTag, int cueStreamIndex,
                                  int pinComponentTag, int pinStreamIndex,
                                  bool mergeThisCue)
{
    if (mergeThisCue)
        return IsCaptionComponentTag(pinComponentTag);
    if (cueComponentTag >= 0 && pinComponentTag >= 0)
        return pinComponentTag == cueComponentTag;
    return pinStreamIndex == cueStreamIndex;
}

static bool ShouldDecodeLatmToPcm(bool latm, uint32_t channels)
{
    return latm && channels == 24;
}

static std::wstring AudioChannelLabel(uint32_t channels)
{
    switch (channels) {
    case 24: return L"22.2";
    case 6: return L"5.1";
    case 2: return L"2.0";
    case 1: return L"1.0";
    default:
        WCHAR buf[16];
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"%uch", channels);
        return buf;
    }
}

static std::wstring AudioSourceLabel(const CFilterDemuxerHandler::AudioStreamInfo& info)
{
    const std::wstring channels = AudioChannelLabel(info.channels);
    return (info.latm ? L"LATM " : L"AAC ") + channels;
}

static int SubtitlePinPriority(const CFilterDemuxerHandler::SubtitleStreamInfo& info)
{
    if (info.hasData && IsCaptionComponentTag(info.componentTag))
        return 0;
    if (IsCaptionComponentTag(info.componentTag))
        return 1;
    if (info.hasData)
        return 2;
    return 3;
}

static LPWSTR AllocStreamName(const WCHAR* format, int listIndex, const CFilterDemuxerHandler::AudioStreamInfo& info)
{
    WCHAR buf[128];
    StringCchPrintfW(buf, ARRAYSIZE(buf), format, listIndex, info.streamIndex, info.componentTag);
    size_t chars = wcslen(buf) + 1;
    LPWSTR name = static_cast<LPWSTR>(CoTaskMemAlloc(chars * sizeof(WCHAR)));
    if (name)
        StringCchCopyW(name, chars, buf);
    return name;
}

static std::string ExtractTtmlPlainText(const uint8_t* data, size_t size)
{
    if (!data || size == 0)
        return {};

    std::string xml(reinterpret_cast<const char*>(data), size);
    const DsTtml::Document ttml = DsTtml::Parse(xml);
    std::ostringstream text;

    for (const auto& div : ttml.divTags) {
        for (const auto& p : div.pTags) {
            bool wroteLine = false;
            for (const auto& span : p.spanTags) {
                if (!span.text.empty()) {
                    text << span.text;
                    wroteLine = true;
                }
            }
            if (wroteLine)
                text << "\n";
        }
    }

    std::string out = text.str();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}

struct TtmlDebugStats {
    size_t divs = 0;
    size_t paragraphs = 0;
    size_t spans = 0;
    size_t textBytes = 0;
};

struct TtmlTextCue {
    std::string text;
    std::string assText;
    std::vector<std::string> assEvents;
    bool hasBegin = false;
    bool hasEnd = false;
    bool missingGlyph = false;
    REFERENCE_TIME begin = 0;
    REFERENCE_TIME end = 0;
};

struct CMmtTlvSplitter::SubtitleGlyphCache {
    std::mutex glyphMutex;
    std::map<std::pair<int, uint32_t>, arib::ttml::DrcsGlyph> glyphs;
    std::mutex loadMutex;
    std::vector<std::wstring> loadedFiles;

    void Clear() {
        std::lock_guard<std::mutex> loadLock(loadMutex);
        std::lock_guard<std::mutex> glyphLock(glyphMutex);
        glyphs.clear();
        loadedFiles.clear();
    }
};

struct MmtsCaptionSettings {
    int captionAlpha = 0;       // ASS alpha: 0=opaque, 255=fully transparent
    int backgroundAlpha = -1;   // -1=use TTML data, 0-255=fixed override
    bool showBackground = true;
    bool showRubyBackground = true;
    int outlineWidth = 0;
    int delayMs = 0;
    bool dumpSubtitleData = false;
    // Put superimpose cues on the caption track instead of giving them one of
    // their own. Read once per graph when the pins are built: the pin topology
    // cannot change while a graph is running, so a later edit of the ini takes
    // effect on the next playback.
    bool mergeSuperimpose = true;
    int dumpSubtitleMaxFiles = 200;
    std::string fontName = "MS Gothic";
    std::wstring dumpSubtitleDir;
};

static void GetMmtsIniPath(WCHAR* iniPath, DWORD size)
{
    if (!iniPath || size == 0)
        return;
    iniPath[0] = L'\0';
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&GetMmtsIniPath), &hMod) || !hMod) {
        return;
    }
    const DWORD len = GetModuleFileNameW(hMod, iniPath, size);
    if (len == 0 || len >= size) {
        iniPath[0] = L'\0';
        return;
    }

    WCHAR* slash = wcsrchr(iniPath, L'\\');
    WCHAR* fslash = wcsrchr(iniPath, L'/');
    if (fslash && (!slash || fslash > slash))
        slash = fslash;
    WCHAR* dot = wcsrchr(iniPath, L'.');
    if (dot && (!slash || dot > slash)) {
        const DWORD remaining = size - static_cast<DWORD>(dot - iniPath);
        if (remaining >= ARRAYSIZE(L".ini"))
            wcscpy_s(dot, remaining, L".ini");
        else
            iniPath[0] = L'\0';
    } else {
        const DWORD remaining = size - len;
        if (remaining >= ARRAYSIZE(L".ini"))
            wcscpy_s(iniPath + len, remaining, L".ini");
        else
            iniPath[0] = L'\0';
    }
}

static bool ReadIniValue(const WCHAR* iniPath, const WCHAR* section, const WCHAR* key,
                         WCHAR* buf, DWORD size)
{
    return GetPrivateProfileStringW(section, key, L"", buf, size, iniPath) > 0;
}

static bool IsMmtsEditPath(const std::wstring& path)
{
    static constexpr WCHAR kExtension[] = L".mmtsedit";
    if (path.size() < ARRAYSIZE(kExtension) - 1)
        return false;
    return _wcsicmp(path.c_str() + path.size() - (ARRAYSIZE(kExtension) - 1), kExtension) == 0;
}

static std::wstring MediaPathForEditPath(const std::wstring& editPath)
{
    // A .mmtsedit file is named by appending "edit" to its source .mmts path.
    return editPath.substr(0, editPath.size() - 4);
}

static std::wstring SidecarMapPathFor(const std::wstring& mediaPath)
{
    return mediaPath + L"map";
}

static bool ParseKeyValueLine(const std::string& line, std::string& key, std::string& value)
{
    size_t eq = line.find('=');
    if (eq == std::string::npos)
        return false;
    key = line.substr(0, eq);
    value = line.substr(eq + 1);
    while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
        key.pop_back();
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' ||
                              value.back() == ' ' || value.back() == '\t'))
        value.pop_back();
    size_t valueStart = value.find_first_not_of(" \t");
    if (valueStart != std::string::npos)
        value.erase(0, valueStart);
    return !key.empty();
}

static std::map<std::string, std::string> ParseSpaceKeyValues(const std::string& text)
{
    std::map<std::string, std::string> values;
    std::istringstream iss(text);
    std::string token;
    while (iss >> token) {
        std::string key;
        std::string value;
        if (ParseKeyValueLine(token, key, value))
            values[key] = value;
    }
    return values;
}

static std::vector<std::string> SplitString(const std::string& text, char delimiter)
{
    std::vector<std::string> parts;
    std::istringstream iss(text);
    std::string part;
    while (std::getline(iss, part, delimiter))
        parts.push_back(part);
    return parts;
}

static long long ParseInt64Value(const std::string& value, long long fallback = 0)
{
    char* end = nullptr;
    long long parsed = std::strtoll(value.c_str(), &end, 0);
    return end && *end == '\0' ? parsed : fallback;
}

template <typename T>
static bool ReadPod(std::ifstream& ifs, T& value)
{
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(&value), sizeof(value)));
}

static std::string MmtsMapTrackTypeName(uint8_t type)
{
    switch (type) {
    case 1: return "video";
    case 2: return "audio";
    case 3: return "subtitle";
    default: return {};
    }
}

static bool IsValidMmtsMapTimeMs(long long timeMs)
{
    return timeMs >= -1 && timeMs <= kMaxMmtsMapTimeMs;
}

static bool IsValidMmtsMapPtsMs(long long timeMs)
{
    return timeMs >= -1 && timeMs <= LLONG_MAX / 10000LL;
}

static bool IsValidMmtsMapOffset(long long offset, std::streamsize fileSize)
{
    return offset >= 0 && offset < static_cast<long long>(fileSize);
}

static void ConfigureMmtsDebugLoggingFromIni()
{
    WCHAR iniPath[MAX_PATH] = {};
    GetMmtsIniPath(iniPath, MAX_PATH);

    WCHAR path[MAX_PATH] = {};
    WCHAR verbose[32] = {};
    WCHAR traceCenter[32] = {};
    WCHAR traceWindow[32] = {};
    std::wstring debugLogPath;
    bool verboseLog = false;
    long long playbackTraceCenterMs = -1;
    long long playbackTraceWindowMs = 3000;

    if (ReadIniValue(iniPath, L"MMTS", L"DebugLogPath", path, ARRAYSIZE(path)))
        debugLogPath = path;
    if (ReadIniValue(iniPath, L"MMTS", L"VerboseLog", verbose, ARRAYSIZE(verbose)))
        verboseLog = _wtoi(verbose) != 0;
    if (ReadIniValue(iniPath, L"MMTS", L"PlaybackTraceCenterMs", traceCenter, ARRAYSIZE(traceCenter)))
        playbackTraceCenterMs = _wtoi64(traceCenter);
    if (ReadIniValue(iniPath, L"MMTS", L"PlaybackTraceWindowMs", traceWindow, ARRAYSIZE(traceWindow)))
        playbackTraceWindowMs = _wtoi64(traceWindow);

    MmtTlvConfigureDebugLog(debugLogPath, verboseLog, playbackTraceCenterMs, playbackTraceWindowMs);
    MmtTlvLogInfo(L"mmts-dsfilter %s\n", MMTS_DSFILTER_VERSION_STRING_W);
}

static MmtsCaptionSettings GetMmtsCaptionSettings()
{
    static std::mutex s_settingsMutex;
    static MmtsCaptionSettings cached;
    static ULONGLONG lastLoad = 0;
    static bool debugLogInitialized = false;
    static WCHAR lastPath[MAX_PATH] = {};

    WCHAR iniPath[MAX_PATH] = {};
    GetMmtsIniPath(iniPath, MAX_PATH);

    std::lock_guard<std::mutex> lock(s_settingsMutex);
    const ULONGLONG now = GetTickCount64();
    const bool samePath = wcscmp(lastPath, iniPath) == 0;
    if (lastLoad != 0 && now - lastLoad <= 5000 && samePath)
        return cached;

    if (!debugLogInitialized || !samePath) {
        ConfigureMmtsDebugLoggingFromIni();
        debugLogInitialized = true;
    }

    MmtsCaptionSettings s;
    WCHAR buf[MAX_PATH] = {};

    if (ReadIniValue(iniPath, L"MMTS", L"CaptionTransparency", buf, ARRAYSIZE(buf))) {
        int t = (std::max)(0, (std::min)(100, _wtoi(buf)));
        s.captionAlpha = t * 255 / 100;
    }
    if (ReadIniValue(iniPath, L"MMTS", L"BackgroundTransparency", buf, ARRAYSIZE(buf))) {
        int t = (std::max)(0, (std::min)(100, _wtoi(buf)));
        s.backgroundAlpha = t * 255 / 100;
    }
    if (ReadIniValue(iniPath, L"MMTS", L"ShowBackground", buf, ARRAYSIZE(buf)))
        s.showBackground = _wtoi(buf) != 0;
    if (ReadIniValue(iniPath, L"MMTS", L"ShowRubyBackground", buf, ARRAYSIZE(buf)))
        s.showRubyBackground = _wtoi(buf) != 0;
    if (ReadIniValue(iniPath, L"MMTS", L"OutlineWidth", buf, ARRAYSIZE(buf)))
        s.outlineWidth = (std::max)(0, (std::min)(10, _wtoi(buf)));
    if (ReadIniValue(iniPath, L"MMTS", L"DelayMs", buf, ARRAYSIZE(buf)))
        s.delayMs = (std::max)(-30000, (std::min)(30000, _wtoi(buf)));
    if (ReadIniValue(iniPath, L"MMTS", L"MergeSuperimpose", buf, ARRAYSIZE(buf)))
        s.mergeSuperimpose = _wtoi(buf) != 0;
    if (ReadIniValue(iniPath, L"MMTS", L"DumpSubtitleData", buf, ARRAYSIZE(buf)))
        s.dumpSubtitleData = _wtoi(buf) != 0;
    if (ReadIniValue(iniPath, L"MMTS", L"DumpSubtitleMaxFiles", buf, ARRAYSIZE(buf)))
        s.dumpSubtitleMaxFiles = (std::max)(1, (std::min)(10000, _wtoi(buf)));
    if (ReadIniValue(iniPath, L"MMTS", L"DumpSubtitleDir", buf, ARRAYSIZE(buf)))
        s.dumpSubtitleDir = buf;
    if (ReadIniValue(iniPath, L"MMTS", L"FontName", buf, ARRAYSIZE(buf))) {
        int len = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
        if (len > 1) {
            s.fontName.resize(len - 1);
            WideCharToMultiByte(CP_UTF8, 0, buf, -1, &s.fontName[0], len, nullptr, nullptr);
        }
    }

    cached = s;
    lastLoad = now;
    wcscpy_s(lastPath, iniPath);
    return cached;
}

static bool EnsureDirectoryTree(const std::wstring& path)
{
    if (path.empty())
        return false;

    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES)
        return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;

    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2) {
        std::wstring parent = path.substr(0, slash);
        if (!parent.empty() && !EnsureDirectoryTree(parent))
            return false;
    }

    if (CreateDirectoryW(path.c_str(), nullptr))
        return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool WriteFileBytes(const std::wstring& path, const void* data, size_t size)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    bool ok = true;
    while (remaining > 0) {
        DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<size_t>(DWORD_MAX)));
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        p += written;
        remaining -= written;
    }
    CloseHandle(h);
    return ok;
}

static bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& data)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }

    data.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    bool ok = data.empty() ||
              ReadFile(h, data.data(), static_cast<DWORD>(data.size()), &read, nullptr);
    CloseHandle(h);
    return ok && read == data.size();
}

static std::wstring DefaultSubtitleDumpDir()
{
    WCHAR iniPath[MAX_PATH] = {};
    GetMmtsIniPath(iniPath, MAX_PATH);
    WCHAR* slash = wcsrchr(iniPath, L'\\');
    if (slash)
        *(slash + 1) = L'\0';
    else
        iniPath[0] = L'\0';

    std::wstring dir = iniPath;
    dir += L"subtitle_dump";
    return dir;
}

static void DumpSubtitleDataIfEnabled(int streamIndex, LONG callbackNo, REFERENCE_TIME normPts,
                                      const uint8_t* data, size_t size,
                                      const TtmlTextCue& cue, const TtmlDebugStats& stats)
{
    const MmtsCaptionSettings settings = GetMmtsCaptionSettings();
    if (!settings.dumpSubtitleData || !data || size == 0)
        return;

    static volatile LONG s_dumpedSamples = 0;
    LONG dumpNo = InterlockedIncrement(&s_dumpedSamples);
    if (dumpNo > settings.dumpSubtitleMaxFiles)
        return;

    std::wstring dir = settings.dumpSubtitleDir.empty() ? DefaultSubtitleDumpDir() : settings.dumpSubtitleDir;
    if (!EnsureDirectoryTree(dir)) {
        LogMsg(L"MMT/TLV Subtitle dump: cannot create dir \"%s\"\n", dir.c_str());
        return;
    }

    WCHAR baseName[192] = {};
    StringCchPrintfW(baseName, ARRAYSIZE(baseName),
                    L"subtitle_s%d_cb%06ld_pts%I64d", streamIndex, callbackNo, normPts / 10000);

    std::wstring ttmlPath = dir + L"\\" + baseName + L".ttml";
    if (!WriteFileBytes(ttmlPath, data, size)) {
        LogMsg(L"MMT/TLV Subtitle dump: failed to write \"%s\"\n", ttmlPath.c_str());
        return;
    }

    char meta[512] = {};
    std::snprintf(meta, sizeof(meta),
                  "streamIndex=%d\ncallback=%ld\nptsMs=%lld\nsize=%zu\n"
                  "ttmlBeginMs=%lld\nhasBegin=%d\nttmlEndMs=%lld\nhasEnd=%d\n"
                  "divs=%zu\nparagraphs=%zu\nspans=%zu\ntextBytes=%zu\n",
                  streamIndex, callbackNo, static_cast<long long>(normPts / 10000), size,
                  static_cast<long long>(cue.begin / 10000), cue.hasBegin ? 1 : 0,
                  static_cast<long long>(cue.end / 10000), cue.hasEnd ? 1 : 0,
                  stats.divs, stats.paragraphs, stats.spans, stats.textBytes);
    std::wstring metaPath = dir + L"\\" + baseName + L".txt";
    WriteFileBytes(metaPath, meta, strlen(meta));

    if (dumpNo <= 5 || (dumpNo % 50) == 0) {
        LogMsg(L"MMT/TLV Subtitle dump #%ld: \"%s\"\n", dumpNo, ttmlPath.c_str());
    }
}

static const WCHAR* GuessSubtitleResourceExtension(const uint8_t* data, size_t size)
{
    if (!data || size == 0)
        return L".bin";

    const size_t probe = (std::min)(size, static_cast<size_t>(64));
    size_t i = 0;
    while (i < probe && (data[i] == 0xEF || data[i] == 0xBB || data[i] == 0xBF ||
                         data[i] == ' ' || data[i] == '\t' || data[i] == '\r' || data[i] == '\n')) {
        ++i;
    }

    if (i < probe && data[i] == '<') {
        if (i + 4 < size && std::memcmp(data + i, "<svg", 4) == 0)
            return L".svg";
        if (i + 5 < size && std::memcmp(data + i, "<?xml", 5) == 0)
            return L".svg";
    }
    if (size >= 2 && data[0] == 0x1F && data[1] == 0x8B)
        return L".gz";
    return L".bin";
}

static void DumpSubtitleResourceIfEnabled(int streamIndex, LONG callbackNo, REFERENCE_TIME normPts,
                                          int dataType, int subsampleNumber, int lastSubsampleNumber,
                                          const uint8_t* data, size_t size)
{
    const MmtsCaptionSettings settings = GetMmtsCaptionSettings();
    if (!settings.dumpSubtitleData || !data || size == 0)
        return;

    static volatile LONG s_dumpedResources = 0;
    LONG dumpNo = InterlockedIncrement(&s_dumpedResources);
    if (dumpNo > settings.dumpSubtitleMaxFiles)
        return;

    std::wstring dir = settings.dumpSubtitleDir.empty() ? DefaultSubtitleDumpDir() : settings.dumpSubtitleDir;
    if (!EnsureDirectoryTree(dir)) {
        LogMsg(L"MMT/TLV Subtitle resource dump: cannot create dir \"%s\"\n", dir.c_str());
        return;
    }

    WCHAR baseName[224] = {};
    StringCchPrintfW(baseName, ARRAYSIZE(baseName),
                    L"subtitle_resource_s%d_cb%06ld_pts%I64d_type%d_sub%d_of%d",
                    streamIndex, callbackNo, normPts / 10000,
                    dataType, subsampleNumber, lastSubsampleNumber);

    std::wstring dataPath = dir + L"\\" + baseName + GuessSubtitleResourceExtension(data, size);
    if (!WriteFileBytes(dataPath, data, size)) {
        LogMsg(L"MMT/TLV Subtitle resource dump: failed to write \"%s\"\n", dataPath.c_str());
        return;
    }

    char meta[384] = {};
    std::snprintf(meta, sizeof(meta),
                  "streamIndex=%d\ncallback=%ld\nptsMs=%lld\nsize=%zu\n"
                  "dataType=%d\nsubsampleNumber=%d\nlastSubsampleNumber=%d\n",
                  streamIndex, callbackNo, static_cast<long long>(normPts / 10000), size,
                  dataType, subsampleNumber, lastSubsampleNumber);
    std::wstring metaPath = dir + L"\\" + baseName + L".txt";
    WriteFileBytes(metaPath, meta, strlen(meta));

    if (dumpNo <= 5 || (dumpNo % 50) == 0) {
        LogMsg(L"MMT/TLV Subtitle resource dump #%ld: \"%s\"\n", dumpNo, dataPath.c_str());
    }
}

static void RegisterSubtitleGlyphResource(CMmtTlvSplitter::SubtitleGlyphCache* cache,
                                          int streamIndex, const uint8_t* data, size_t size)
{
    if (!cache || !data || size == 0)
        return;

    const std::string payload(reinterpret_cast<const char*>(data), size);
    bool xmlParsed = false;
    const auto glyphs = arib::ttml::parse_svg_glyph_resource(payload, &xmlParsed);

    {
        std::lock_guard<std::mutex> lock(cache->glyphMutex);
        for (const auto& [codepoint, glyph] : glyphs)
            cache->glyphs[{streamIndex, codepoint}] = glyph;
    }

    for (const auto& [codepoint, glyph] : glyphs) {
        LogDetail(L"MMT/TLV Subtitle glyph registered: streamIndex=%d U+%04X units=%d ascent=%d descent=%d\n",
                  streamIndex, codepoint, glyph.unitsPerEm, glyph.ascent, glyph.descent);
    }

    if (glyphs.empty()) {
        if (!xmlParsed) {
            LogDetail(L"MMT/TLV Subtitle glyph resource is not XML: streamIndex=%d bytes=%zu\n",
                      streamIndex, size);
        } else {
            LogDetail(L"MMT/TLV Subtitle glyph resource parsed but no glyph registered: streamIndex=%d\n", streamIndex);
        }
    }
}

static void TryLoadDumpedSubtitleGlyphResources(CMmtTlvSplitter::SubtitleGlyphCache* cache, int streamIndex)
{
    if (!cache || streamIndex < 0)
        return;
    const MmtsCaptionSettings settings = GetMmtsCaptionSettings();
    if (!settings.dumpSubtitleData)
        return;

    std::lock_guard<std::mutex> loadLock(cache->loadMutex);
    std::wstring dir = settings.dumpSubtitleDir.empty() ? DefaultSubtitleDumpDir() : settings.dumpSubtitleDir;
    std::wstring pattern = dir + L"\\subtitle_resource_s" + std::to_wstring(streamIndex) + L"_*.svg";

    WIN32_FIND_DATAW findData = {};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &findData);
    if (hFind == INVALID_HANDLE_VALUE)
        return;

    do {
        if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;

        std::wstring path = dir + L"\\" + findData.cFileName;
        if (std::find(cache->loadedFiles.begin(), cache->loadedFiles.end(), path) !=
            cache->loadedFiles.end()) {
            continue;
        }

        std::vector<uint8_t> data;
        if (ReadFileBytes(path, data)) {
            RegisterSubtitleGlyphResource(cache, streamIndex, data.data(), data.size());
            cache->loadedFiles.push_back(path);
            LogDetail(L"MMT/TLV Subtitle glyph loaded from dump: streamIndex=%d file=\"%s\"\n",
                      streamIndex, path.c_str());
        }
    } while (FindNextFileW(hFind, &findData));

    FindClose(hFind);
}

static std::string EscapeAssText(const std::string& text);

// DsTtml::Parse() already dropped every non-<length> value, so only the unit
// still has to be checked here - matching the old TryGetLength() behaviour.
static bool TryGetLengthPair(const std::optional<DsTtml::LengthPair>& pair, float& first, float& second)
{
    if (!pair.has_value() || pair->first.unit != "px" || pair->second.unit != "px")
        return false;

    first = pair->first.value;
    second = pair->second.value;
    return true;
}

static std::string FormatAssTag(const char* format, int value)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), format, value);
    return std::string(buf);
}

static std::string FormatAssColorTag(const DsTtml::Color& color)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "\\c&H%02X%02X%02X&",
                  color.b, color.g, color.r);
    std::string tag(buf);
    if (color.a != 255) {
        const int assAlpha = 255 - color.a;
        std::snprintf(buf, sizeof(buf), "\\alpha&H%02X&", assAlpha);
        tag += buf;
    }
    return tag;
}

static int BaseAssFontSizeFromSpan(const DsTtml::Span* span)
{
    if (!span)
        return 64;

    float fontWidth = 0;
    float fontHeight = 0;
    if (TryGetLengthPair(span->style.fontSize, fontWidth, fontHeight) && fontHeight > 0)
        return (std::max)(1, static_cast<int>(std::lround(fontHeight * 1080.0 / 2160.0)));

    return 64;
}

static int ParagraphMaxBaseFontSize(const DsTtml::Paragraph& p)
{
    int maxSize = 0;
    for (const auto& span : p.spanTags) {
        if (!span.text.empty())
            maxSize = (std::max)(maxSize, BaseAssFontSizeFromSpan(&span));
    }
    return maxSize;
}

static int DivMaxBaseFontSize(const DsTtml::Division& div)
{
    int maxSize = 0;
    for (const auto& p : div.pTags)
        maxSize = (std::max)(maxSize, ParagraphMaxBaseFontSize(p));
    return maxSize;
}

static double RubyLikeYOffsetAss(const DsTtml::Paragraph& p, int divMaxFontSize)
{
    const int pFontSize = ParagraphMaxBaseFontSize(p);
    if (divMaxFontSize <= 0 || pFontSize <= 0 || pFontSize * 10 > divMaxFontSize * 6)
        return 0;

    return divMaxFontSize - pFontSize;
}

// arib-tt:ruby states the role of a span outright, which beats inferring it
// from a font size. It is optional though, and the captures on hand never carry
// it, so it is only trusted for a division that actually names a role we know:
// anything else keeps the heuristic above. Values other than "base" and "text"
// are not interpreted.
static bool SpanRubyRoleIs(const DsTtml::Span& span, const char* role)
{
    return span.style.ruby.has_value() && *span.style.ruby == role;
}

static bool ParagraphIsDeclaredRubyText(const DsTtml::Paragraph& p)
{
    for (const auto& span : p.spanTags) {
        if (SpanRubyRoleIs(span, "text"))
            return true;
    }
    return false;
}

static bool DivisionDeclaresRubyRoles(const DsTtml::Division& div)
{
    for (const auto& p : div.pTags) {
        for (const auto& span : p.spanTags) {
            if (SpanRubyRoleIs(span, "text") || SpanRubyRoleIs(span, "base"))
                return true;
        }
    }
    return false;
}

static bool IsRubyLikeParagraph(const DsTtml::Paragraph& p, int divMaxFontSize, bool divDeclaresRubyRoles)
{
    if (divDeclaresRubyRoles)
        return ParagraphIsDeclaredRubyText(p);

    return RubyLikeYOffsetAss(p, divMaxFontSize) > 0;
}

static bool HasRubyLikeParagraph(const DsTtml::Division& div, int divMaxFontSize)
{
    const bool divDeclaresRubyRoles = DivisionDeclaresRubyRoles(div);
    for (const auto& p : div.pTags) {
        if (IsRubyLikeParagraph(p, divMaxFontSize, divDeclaresRubyRoles))
            return true;
    }
    return false;
}

static double B24FontHeightFromSpan(const DsTtml::Span* span)
{
    if (!span)
        return 0;

    float fontWidth = 0;
    float fontHeight = 0;
    if (!TryGetLengthPair(span->style.fontSize, fontWidth, fontHeight))
        return 0;

    return fontHeight;
}

static double B24LineOffsetYFromParagraph(const DsTtml::Paragraph& p)
{
    if (p.spanTags.empty() || !p.region.extent.has_value())
        return 0;

    const DsTtml::Span* firstSpan = &(*p.spanTags.begin());
    if (!firstSpan->style.lineHeight.has_value() || !firstSpan->style.fontSize.has_value())
        return 0;
    if (firstSpan->style.lineHeight->unit != "px" || firstSpan->style.lineHeight->value <= 0)
        return 0;

    const double lineHeight = firstSpan->style.lineHeight->value;
    const double fontHeight = B24FontHeightFromSpan(firstSpan);
    if (fontHeight <= 0)
        return 0;
    return (lineHeight - fontHeight) / 2.0;
}

static int CountAssTextLines(const std::string& text)
{
    if (text.empty())
        return 1;

    int lines = 1;
    for (char c : text) {
        if (c == '\n')
            ++lines;
    }
    return lines;
}

static int CountAssParagraphLines(const DsTtml::Paragraph& p)
{
    int lines = 1;
    for (const auto& span : p.spanTags)
        lines = (std::max)(lines, CountAssTextLines(span.text));
    return lines;
}

static double AssBackgroundCellHeightFromSpan(const DsTtml::Paragraph& p, const DsTtml::Span* span,
                                              double fontScale)
{
    if (span && span->style.lineHeight.has_value()) {
        const DsTtml::Length& lineHeight = *span->style.lineHeight;
        if (lineHeight.unit == "px" && lineHeight.value > 0)
            return lineHeight.value * 1080.0 / 2160.0;
    }

    float extentX = 0;
    float extentY = 0;
    if (TryGetLengthPair(p.region.extent, extentX, extentY) && extentY > 0) {
        const int lines = (std::max)(1, CountAssParagraphLines(p));
        return extentY * 1080.0 / 2160.0 / lines;
    }

    return (std::max)(1.0, BaseAssFontSizeFromSpan(span) * fontScale);
}

static double FitAssFontScale(int baseFontSize, int lineCount, double anchorYAss, bool hasExtent, float extentY)
{
    if (baseFontSize <= 0)
        return 1.0;

    double scale = 1.0;
    const double lines = (std::max)(1, lineCount);

    if (hasExtent && extentY > 0) {
        const double regionHeight = extentY * 1080.0 / 2160.0;
        const double maxFont = regionHeight / (lines * kAssLineHeightRatio);
        if (maxFont > 0)
            scale = (std::min)(scale, maxFont / baseFontSize);
    }

    const double availableDown = (std::max)(0.0, 1080.0 - kAssSubtitleMargin - anchorYAss);
    const double availableUp = (std::max)(0.0, anchorYAss - kAssSubtitleMargin);
    const double verticalBudget = hasExtent ? (std::min)(availableDown, availableUp) * 2.0 : availableDown;
    const double maxFrameFont = verticalBudget / (lines * kAssLineHeightRatio);
    if (maxFrameFont > 0)
        scale = (std::min)(scale, maxFrameFont / baseFontSize);

    if (scale + 0.01 < 1.0) {
        LogDetail(L"MMT/TLV Subtitle ASS font fit: base=%d lines=%d scale=%.3f extent=%s anchorY=%.1f\r\n",
               baseFontSize, lineCount, scale, hasExtent ? L"yes" : L"no", anchorYAss);
    }

    return scale;
}

static int AssFontSizeFromSpan(const DsTtml::Span* span, double fontScale)
{
    return (std::max)(1, static_cast<int>(std::lround(BaseAssFontSizeFromSpan(span) * fontScale)));
}

static int AssFontScaleXPercentFromSpan(const DsTtml::Span* span)
{
    if (!span)
        return 100;

    float fontWidth = 0;
    float fontHeight = 0;
    if (!TryGetLengthPair(span->style.fontSize, fontWidth, fontHeight) || fontWidth <= 0 || fontHeight <= 0)
        return 100;

    return (std::max)(1, static_cast<int>(std::lround(fontWidth * 100.0 / fontHeight)));
}

static std::string BuildAssStyleTags(const DsTtml::Span* span, double fontScale,
                                     const MmtsCaptionSettings& settings)
{
    std::string tags;
    if (!span)
        return tags;

    const int assFontSize = AssFontSizeFromSpan(span, fontScale);
    if (assFontSize > 0) {
        tags += FormatAssTag("\\fs%d", assFontSize);
    }
    const int scaleX = AssFontScaleXPercentFromSpan(span);
    if (scaleX != 100)
        tags += FormatAssTag("\\fscx%d", scaleX);
    tags += "\\fn" + settings.fontName + "\\fsp0";
    if (settings.captionAlpha > 0) {
        char alphaBuf[32];
        std::snprintf(alphaBuf, sizeof(alphaBuf), "\\1a&H%02X&",
                      static_cast<unsigned>(settings.captionAlpha));
        tags += alphaBuf;
    }
    tags += FormatAssTag("\\bord%d", settings.outlineWidth);
    tags += "\\shad0";

    if (span->style.color.has_value())
        tags += FormatAssColorTag(*span->style.color);

    return tags;
}

static std::wstring Utf8ToWide(const std::string& text)
{
    int chars = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                    static_cast<int>(text.size()), nullptr, 0);
    if (chars <= 0)
        return {};

    std::wstring wide(static_cast<size_t>(chars), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        wide.data(), chars);
    return wide;
}

static int CountAssTextChars(const DsTtml::Paragraph& p)
{
    int total = 0;
    for (const auto& span : p.spanTags) {
        std::wstring wide = Utf8ToWide(span.text);
        for (wchar_t ch : wide) {
            if (ch != L'\r' && ch != L'\n')
                ++total;
        }
    }
    return total;
}

static double AssCellWidthFromSpan(const DsTtml::Span* span)
{
    if (!span)
        return 64.0;

    float fontWidth = 0;
    float fontHeight = 0;
    if (TryGetLengthPair(span->style.fontSize, fontWidth, fontHeight) && fontWidth > 0)
        return fontWidth * 1920.0 / 3840.0;

    return BaseAssFontSizeFromSpan(span);
}

static double AssLetterSpacingFromSpan(const DsTtml::Span* span)
{
    if (!span || !span->style.letterSpacing.has_value())
        return 0.0;

    const DsTtml::Length& spacing = *span->style.letterSpacing;
    if (spacing.unit != "px" || spacing.value <= 0)
        return 0.0;

    return spacing.value * 1920.0 / 3840.0;
}

// B24 lays text out on a grid of cells that are one font width plus one
// letter-spacing wide - a region's extent is exactly the cell count times this.
// The glyph itself only fills the font width, so this is the pen advance and
// the width of the cell background, not the size the character is drawn at.
static double AssCellAdvanceFromSpan(const DsTtml::Span* span)
{
    const double cellWidth = AssCellWidthFromSpan(span);
    if (cellWidth <= 0)
        return cellWidth;

    return cellWidth + AssLetterSpacingFromSpan(span);
}

static double ParagraphCellAdvanceAss(const DsTtml::Paragraph& p)
{
    const DsTtml::Span* firstSpan = p.spanTags.empty() ? nullptr : &(*p.spanTags.begin());
    return AssCellAdvanceFromSpan(firstSpan);
}

// The cell grid makes a paragraph's laid-out width exactly its region extent:
// extent = cells * (fontSize + letter-spacing). This recomputes the left side
// of that identity from the spans, so the layout log can check it.
static double ParagraphLaidOutWidthAss(const DsTtml::Paragraph& p)
{
    const double fallbackAdvance = ParagraphCellAdvanceAss(p);
    double widest = 0;
    double lineWidth = 0;

    for (const auto& span : p.spanTags) {
        double advance = AssCellAdvanceFromSpan(&span);
        if (advance <= 0)
            advance = fallbackAdvance > 0 ? fallbackAdvance : 64.0;

        for (wchar_t ch : Utf8ToWide(span.text)) {
            if (ch == L'\r')
                continue;
            if (ch == L'\n') {
                widest = (std::max)(widest, lineWidth);
                lineWidth = 0;
                continue;
            }
            // A surrogate pair is one cell, as it is when the text is laid out.
            if (ch >= 0xDC00 && ch <= 0xDFFF)
                continue;
            lineWidth += advance;
        }
    }

    return (std::max)(widest, lineWidth);
}

static std::string BuildAssPositionTagsFromAss(double xPos, double yPos)
{
    const int x = static_cast<int>(std::floor(xPos));
    const int y = static_cast<int>(std::floor(yPos));
    return std::string("\\an7") +
           FormatAssTag("\\pos(%d", x) + FormatAssTag(",%d)", y);
}

static bool ParagraphBasePositionAss(const DsTtml::Paragraph& p, double extraYAss,
                                     bool hasXOverride, double xOverrideAss,
                                     double& xAss, double& yAss)
{
    float originX = 0;
    float originY = 0;
    if (!TryGetLengthPair(p.region.origin, originX, originY))
        return false;

    xAss = hasXOverride ? xOverrideAss : originX * 1920.0 / 3840.0;
    yAss = (originY + B24LineOffsetYFromParagraph(p)) * 1080.0 / 2160.0 + extraYAss;
    return true;
}

static bool ParagraphBackgroundPositionAss(const DsTtml::Paragraph& p, double extraYAss,
                                           bool hasXOverride, double xOverrideAss,
                                           double& xAss, double& yAss)
{
    float originX = 0;
    float originY = 0;
    if (!TryGetLengthPair(p.region.origin, originX, originY))
        return false;

    xAss = hasXOverride ? xOverrideAss : originX * 1920.0 / 3840.0;
    yAss = originY * 1080.0 / 2160.0 + extraYAss;
    return true;
}

static std::string WideCharSliceToUtf8(const std::wstring& text, size_t pos, size_t& nextPos)
{
    nextPos = pos + 1;
    if (pos >= text.size())
        return {};

    wchar_t chars[2] = { text[pos], 0 };
    int charCount = 1;
    if (chars[0] >= 0xD800 && chars[0] <= 0xDBFF && pos + 1 < text.size() &&
        text[pos + 1] >= 0xDC00 && text[pos + 1] <= 0xDFFF) {
        chars[1] = text[pos + 1];
        charCount = 2;
        nextPos = pos + 2;
    }

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, chars, charCount, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0)
        return {};

    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, chars, charCount, &utf8[0], bytes, nullptr, nullptr);
    return utf8;
}

static void AppendAssDrawingPoint(std::ostringstream& ass, double value)
{
    ass << static_cast<int>(std::lround(value));
}

static bool BuildAssGlyphDrawingPath(const arib::ttml::DrcsGlyph& glyph,
                                     double xPos, double yPos,
                                     double width, double height,
                                     std::string& out)
{
    if (glyph.path.empty() || width <= 0 || height <= 0)
        return false;

    // Only a resource that declares a nonsense units-per-em gets here, and the
    // fallback has to be the one DrcsGlyph uses when the resource declares
    // none - the two renderers would otherwise scale the same glyph differently.
    const double units = glyph.unitsPerEm > 0 ? glyph.unitsPerEm : arib::ttml::DrcsGlyph{}.unitsPerEm;
    const double glyphHeight = glyph.ascent > glyph.descent ? glyph.ascent - glyph.descent : units;
    const double scaleX = width / units;
    const double scaleY = height / glyphHeight;
    auto tx = [&](double v) { return xPos + v * scaleX; };
    auto ty = [&](double v) { return yPos + (glyph.ascent - v) * scaleY; };

    const arib::ttml::SvgPath path = arib::ttml::parse_svg_path(glyph.path);
    if (!path.complete()) {
        LogDetail(L"MMT/TLV Subtitle glyph path unsupported: U+%04X command=%c\n",
                  glyph.codepoint, static_cast<wchar_t>(path.unsupportedCommand));
        return false;
    }

    std::ostringstream ass;
    // A moveto on its own draws nothing, so it deliberately does not set this:
    // a path holding only movetos has to fall back to the text rather than
    // claim a glyph and render an empty drawing over it.
    bool wrote = false;
    for (const auto& command : path.commands) {
        switch (command.type) {
        case arib::ttml::SvgPathCommandType::MoveTo:
            ass << "m ";
            AppendAssDrawingPoint(ass, tx(command.point.x));
            ass << ' ';
            AppendAssDrawingPoint(ass, ty(command.point.y));
            ass << ' ';
            break;
        case arib::ttml::SvgPathCommandType::LineTo:
        case arib::ttml::SvgPathCommandType::ClosePath:
            ass << "l ";
            AppendAssDrawingPoint(ass, tx(command.point.x));
            ass << ' ';
            AppendAssDrawingPoint(ass, ty(command.point.y));
            ass << ' ';
            wrote = true;
            break;
        case arib::ttml::SvgPathCommandType::CubicTo:
            ass << "b ";
            AppendAssDrawingPoint(ass, tx(command.control1.x));
            ass << ' ';
            AppendAssDrawingPoint(ass, ty(command.control1.y));
            ass << ' ';
            AppendAssDrawingPoint(ass, tx(command.control2.x));
            ass << ' ';
            AppendAssDrawingPoint(ass, ty(command.control2.y));
            ass << ' ';
            AppendAssDrawingPoint(ass, tx(command.point.x));
            ass << ' ';
            AppendAssDrawingPoint(ass, ty(command.point.y));
            ass << ' ';
            wrote = true;
            break;
        }
    }

    out = ass.str();
    return wrote && !out.empty();
}

static bool GetSubtitleGlyphResource(CMmtTlvSplitter::SubtitleGlyphCache* cache,
                                     int streamIndex, uint32_t codepoint, arib::ttml::DrcsGlyph& glyph)
{
    if (cache) {
        {
            std::lock_guard<std::mutex> lock(cache->glyphMutex);
            auto it = cache->glyphs.find({streamIndex, codepoint});
            if (it != cache->glyphs.end()) {
                glyph = it->second;
                return true;
            }
        }

        TryLoadDumpedSubtitleGlyphResources(cache, streamIndex);

        std::lock_guard<std::mutex> lock(cache->glyphMutex);
        auto it = cache->glyphs.find({streamIndex, codepoint});
        if (it != cache->glyphs.end()) {
            glyph = it->second;
            return true;
        }
    }

    if (codepoint >= 0xE000 && codepoint <= 0xF8FF) {
        LogDetail(L"MMT/TLV Subtitle glyph missing: streamIndex=%d U+%04X\n", streamIndex, codepoint);
    }
    return false;
}

static std::string BuildAssDrawingStyleTags(const DsTtml::Span* span,
                                            const MmtsCaptionSettings& settings)
{
    std::string tags = "\\bord0\\shad0";
    if (settings.captionAlpha > 0) {
        char alphaBuf[32];
        std::snprintf(alphaBuf, sizeof(alphaBuf), "\\1a&H%02X&",
                      static_cast<unsigned>(settings.captionAlpha));
        tags += alphaBuf;
    }
    if (span && span->style.color.has_value())
        tags += FormatAssColorTag(*span->style.color);

    return tags;
}

static bool GetAssBackgroundColor(const DsTtml::Span& span, const MmtsCaptionSettings& settings,
                                  uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& assAlpha)
{
    r = kDefaultBackgroundRgb;
    g = kDefaultBackgroundRgb;
    b = kDefaultBackgroundRgb;
    bool hasColor = false;

    if (span.style.backgroundColor.has_value()) {
        const DsTtml::Color& color = *span.style.backgroundColor;
        r = color.r;
        g = color.g;
        b = color.b;
        if (settings.backgroundAlpha < 0) {
            if (color.a == 0)
                return false;
            assAlpha = 255 - color.a;
        }
        hasColor = true;
    }

    if (settings.backgroundAlpha >= 0) {
        if (settings.backgroundAlpha >= 255)
            return false;
        assAlpha = static_cast<uint8_t>(settings.backgroundAlpha);
        return true;
    }

    return hasColor;
}

static void AppendAssBackgroundEvent(double xPos, double yPos, double width, double height,
                                     const DsTtml::Span& span, const MmtsCaptionSettings& settings,
                                     std::vector<std::string>& events)
{
    if (!settings.showBackground || width <= 0 || height <= 0)
        return;

    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t assAlpha = 0;
    if (!GetAssBackgroundColor(span, settings, r, g, b, assAlpha))
        return;

    const int x1 = static_cast<int>(std::floor(xPos));
    const int y1 = static_cast<int>(std::floor(yPos));
    const int x2 = static_cast<int>(std::floor(xPos + width));
    const int y2 = static_cast<int>(std::floor(yPos + height));
    if (x1 >= x2 || y1 >= y2)
        return;

    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "%zu,0,Default,,0,0,0,,{\\an7\\pos(0,0)\\p1\\1c&H%02X%02X%02X&\\1a&H%02X&}"
                  "m %d %d l %d %d %d %d %d %d{\\p0}",
                  events.size(), b, g, r, assAlpha, x1, y1, x2, y1, x2, y2, x1, y2);
    events.emplace_back(buf);
}

static void AppendAssCellBackgroundEvents(const DsTtml::Paragraph& p, double fontScale, double extraYAss,
                                          bool hasXOverride, double xOverrideAss,
                                          const MmtsCaptionSettings& settings,
                                          std::vector<std::string>& events)
{
    if (!settings.showBackground)
        return;

    double baseX = 960.0;
    double baseY = 980.0;
    if (!ParagraphBackgroundPositionAss(p, extraYAss, hasXOverride, xOverrideAss, baseX, baseY))
        return;

    const DsTtml::Span* firstSpan = p.spanTags.empty() ? nullptr : &(*p.spanTags.begin());
    const double lineGap = AssBackgroundCellHeightFromSpan(p, firstSpan, fontScale);
    const double fallbackCellAdvance = ParagraphCellAdvanceAss(p);
    double x = baseX;
    double y = baseY;

    // Merged run state: accumulate adjacent cells with identical background
    // color into a single rectangle to avoid dark edge lines from alpha
    // compositing between separately drawn same-color rectangles.
    bool     inRun     = false;
    double   runX      = 0;
    double   runWidth  = 0;
    double   runHeight = 0;
    uint8_t  runR = 0, runG = 0, runB = 0, runA = 0;

    auto flushRun = [&]() {
        if (!inRun || runWidth <= 0) return;
        const int x1 = static_cast<int>(std::floor(runX));
        const int y1 = static_cast<int>(std::floor(y));
        const int x2 = static_cast<int>(std::floor(runX + runWidth));
        const int y2 = static_cast<int>(std::floor(y + runHeight));
        if (x1 < x2 && y1 < y2) {
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "%zu,0,Default,,0,0,0,,{\\an7\\pos(0,0)\\p1"
                          "\\1c&H%02X%02X%02X&\\1a&H%02X&}"
                          "m %d %d l %d %d %d %d %d %d{\\p0}",
                          events.size(), runB, runG, runR, runA,
                          x1, y1, x2, y1, x2, y2, x1, y2);
            events.emplace_back(buf);
        }
        inRun = false;
        runWidth = 0;
    };

    for (const auto& span : p.spanTags) {
        if (span.text.empty())
            continue;

        double cellAdvance = AssCellAdvanceFromSpan(&span);
        if (cellAdvance <= 0)
            cellAdvance = fallbackCellAdvance > 0 ? fallbackCellAdvance : 64.0;

        const double spanBackgroundHeight = AssBackgroundCellHeightFromSpan(p, &span, fontScale);
        const std::wstring wide = Utf8ToWide(span.text);

        uint8_t spanR = 0, spanG = 0, spanB = 0, spanA = 0;
        const bool hasColor = span.visible && GetAssBackgroundColor(span, settings, spanR, spanG, spanB, spanA);

        for (wchar_t ch : wide) {
            if (ch == L'\r')
                continue;
            if (ch >= 0xDC00 && ch <= 0xDFFF)
                continue;
            if (ch == L'\n') {
                flushRun();
                x = baseX;
                y += lineGap;
                continue;
            }

            if (!hasColor) {
                // No background for this cell: flush any active run and skip
                flushRun();
                x += cellAdvance;
                continue;
            }

            // Extend the active run if color and cell height match; otherwise start a new one
            if (inRun && spanR == runR && spanG == runG && spanB == runB && spanA == runA &&
                std::abs(spanBackgroundHeight - runHeight) < 0.5) {
                runWidth += cellAdvance;
            } else {
                flushRun();
                inRun    = true;
                runX     = x;
                runWidth = cellAdvance;
                runHeight = spanBackgroundHeight;
                runR = spanR; runG = spanG; runB = spanB; runA = spanA;
            }
            x += cellAdvance;
        }
    }
    flushRun();
}

static bool AppendAssCellLayoutEvents(int streamIndex, const DsTtml::Paragraph& p, double fontScale, double extraYAss,
                                      bool hasXOverride, double xOverrideAss,
                                      const MmtsCaptionSettings& settings,
                                      std::vector<std::string>& events,
                                      bool showBackground,
                                      bool* missingGlyph = nullptr,
                                      CMmtTlvSplitter::SubtitleGlyphCache* glyphCache = nullptr)
{
    double baseX = 960.0;
    double baseY = 980.0;
    if (!ParagraphBasePositionAss(p, extraYAss, hasXOverride, xOverrideAss, baseX, baseY))
        return false;

    const DsTtml::Span* firstSpan = p.spanTags.empty() ? nullptr : &(*p.spanTags.begin());
    const int lineFontSize = AssFontSizeFromSpan(firstSpan, fontScale);
    const double lineGap = lineFontSize > 0 ? lineFontSize * kAssLineHeightRatio : 85.0;
    const double fallbackCellAdvance = ParagraphCellAdvanceAss(p);
    double x = baseX;
    double y = baseY;
    bool wroteEvent = false;

    if (showBackground)
        AppendAssCellBackgroundEvents(p, fontScale, extraYAss, hasXOverride, xOverrideAss, settings, events);

    for (const auto& span : p.spanTags) {
        if (span.text.empty())
            continue;

        double cellAdvance = AssCellAdvanceFromSpan(&span);
        if (cellAdvance <= 0)
            cellAdvance = fallbackCellAdvance > 0 ? fallbackCellAdvance : 64.0;
        double glyphWidth = AssCellWidthFromSpan(&span);
        if (glyphWidth <= 0)
            glyphWidth = cellAdvance;

        const std::string spanTags = BuildAssStyleTags(&span, fontScale, settings);
        const std::wstring wide = Utf8ToWide(span.text);
        for (size_t i = 0; i < wide.size();) {
            const wchar_t ch = wide[i];
            if (ch == L'\r') {
                ++i;
                continue;
            }
            if (ch == L'\n') {
                x = baseX;
                y += lineGap;
                ++i;
                continue;
            }

            const size_t current = i;
            size_t next = i + 1;
            const std::string utf8 = WideCharSliceToUtf8(wide, current, next);
            i = next;
            if (utf8.empty())
                continue;
            if (!span.visible) {
                x += cellAdvance;
                continue;
            }

            uint32_t codepoint = static_cast<uint32_t>(ch);
            if (ch >= 0xD800 && ch <= 0xDBFF && next <= wide.size() && next > current + 1) {
                const uint32_t hi = static_cast<uint32_t>(ch) - 0xD800;
                const uint32_t lo = static_cast<uint32_t>(wide[current + 1]) - 0xDC00;
                codepoint = 0x10000 + ((hi << 10) | lo);
            }

            arib::ttml::DrcsGlyph glyph;
            std::string glyphPath;
            const int spanFontSize = AssFontSizeFromSpan(&span, fontScale);
            const bool hasGlyph = GetSubtitleGlyphResource(glyphCache, streamIndex, codepoint, glyph);
            if (hasGlyph && BuildAssGlyphDrawingPath(glyph, x, y, glyphWidth, spanFontSize, glyphPath)) {
                std::ostringstream ass;
                ass << events.size() << ",1,Default,,0,0,0,,{\\an7\\pos(0,0)"
                    << BuildAssDrawingStyleTags(&span, settings)
                    << "\\p1}" << glyphPath << "{\\p0}";
                events.push_back(ass.str());
                wroteEvent = true;
                x += cellAdvance;
                continue;
            }
            if (missingGlyph && !hasGlyph && codepoint >= 0xE000 && codepoint <= 0xF8FF)
                *missingGlyph = true;

            std::ostringstream ass;
            ass << events.size() << ",1,Default,,0,0,0,,{"
                << BuildAssPositionTagsFromAss(x, y)
                << spanTags << "}" << EscapeAssText(utf8);
            events.push_back(ass.str());
            wroteEvent = true;
            x += cellAdvance;
        }
    }

    return wroteEvent;
}

static double BaseAssYFromParagraph(const DsTtml::Paragraph& p)
{
    float originX = 0;
    float originY = 0;
    if (!TryGetLengthPair(p.region.origin, originX, originY))
        return 980.0;
    return (originY + B24LineOffsetYFromParagraph(p)) * 1080.0 / 2160.0;
}

static double AssLineGapForParagraphs(const DsTtml::Paragraph& a, const DsTtml::Paragraph& b)
{
    const int fontSize = (std::max)(ParagraphMaxBaseFontSize(a), ParagraphMaxBaseFontSize(b));
    return fontSize > 0 ? fontSize * 1.18 : 85.0;
}

static double AssLineGapForRubyCluster(const DsTtml::Paragraph& a, const DsTtml::Paragraph& b, int rubyFontSize)
{
    const int mainFontSize = (std::max)(ParagraphMaxBaseFontSize(a), ParagraphMaxBaseFontSize(b));
    if (mainFontSize <= 0 || rubyFontSize <= 0)
        return AssLineGapForParagraphs(a, b);

    const double rubyGap = (std::max)(rubyFontSize * 0.25, 8.0);
    return mainFontSize + rubyFontSize + rubyGap * 2.0;
}

static void LogAssParagraphLayout(const DsTtml::Paragraph& p, size_t eventIndex, double fontScale, double extraYAss)
{
    float originX = 0;
    float originY = 0;
    float extentX = 0;
    float extentY = 0;
    const bool hasOrigin = TryGetLengthPair(p.region.origin, originX, originY);
    const bool hasExtent = TryGetLengthPair(p.region.extent, extentX, extentY);
    const DsTtml::Span* firstSpan = p.spanTags.empty() ? nullptr : &(*p.spanTags.begin());
    const int baseFontSize = BaseAssFontSizeFromSpan(firstSpan);
    const int assFontSize = AssFontSizeFromSpan(firstSpan, fontScale);
    const int lineCount = CountAssParagraphLines(p);

    if (hasOrigin) {
        const double anchorX = hasExtent ? (originX + extentX / 2.0f) : originX;
        const double anchorY = hasExtent ? (originY + extentY / 2.0f) : originY;
        const double assX = anchorX * 1920.0 / 3840.0;
        const double assY = anchorY * 1080.0 / 2160.0;
        const double b24OffsetY = B24LineOffsetYFromParagraph(p);
        const double b24AssX = originX * 1920.0 / 3840.0;
        const double b24AssY = (originY + b24OffsetY) * 1080.0 / 2160.0 + extraYAss;
        LogDetail(L"MMT/TLV Subtitle layout #%zu: pId=%S origin=%.1f,%.1f extent=%s %.1f,%.1f anchor=%.1f,%.1f ass=%.1f,%.1f b24ass=%.1f,%.1f b24offY=%.1f extraY=%.1f baseFs=%d assFs=%d scale=%.3f lines=%d\r\n",
               eventIndex, p.id.c_str(), originX, originY, hasExtent ? L"yes" : L"no",
               extentX, extentY, anchorX, anchorY, assX, assY, b24AssX, b24AssY, b24OffsetY,
               extraYAss, baseFontSize, assFontSize, fontScale, lineCount);

        // The region's extent is the broadcast's own statement of how wide the
        // paragraph is, so a laid-out width that disagrees means the pen advance
        // no longer matches the cell grid - which on screen is ruby sitting off
        // the character it annotates. Report it whether or not verbose logging
        // is on, since it is a defect rather than a detail.
        if (hasExtent && extentX > 0) {
            const double laidOutWidth = ParagraphLaidOutWidthAss(p);
            const double extentWidthAss = extentX * 1920.0 / 3840.0;
            const double delta = laidOutWidth - extentWidthAss;
            if (std::abs(delta) >= 1.0) {
                LogMsg(L"MMT/TLV Subtitle layout extent mismatch #%zu: pId=%S laidOut=%.1f extent=%.1f delta=%+.1f cells=%d\r\n",
                       eventIndex, p.id.c_str(), laidOutWidth, extentWidthAss, delta,
                       CountAssTextChars(p));
            } else {
                LogDetail(L"MMT/TLV Subtitle layout extent check #%zu: pId=%S laidOut=%.1f extent=%.1f cells=%d\r\n",
                       eventIndex, p.id.c_str(), laidOutWidth, extentWidthAss, CountAssTextChars(p));
            }
        }
    } else {
        LogDetail(L"MMT/TLV Subtitle layout #%zu: pId=%S origin=none extraY=%.1f baseFs=%d assFs=%d scale=%.3f lines=%d\r\n",
               eventIndex, p.id.c_str(), extraYAss, baseFontSize, assFontSize, fontScale, lineCount);
    }
}

static double AssFontScaleForParagraph(const DsTtml::Paragraph& p)
{
    const DsTtml::Span* firstSpan = p.spanTags.empty() ? nullptr : &(*p.spanTags.begin());
    const int baseFontSize = BaseAssFontSizeFromSpan(firstSpan);
    float originX = 0;
    float originY = 0;
    if (!TryGetLengthPair(p.region.origin, originX, originY))
        return 1.0;

    float extentX = 0;
    float extentY = 0;
    const bool hasExtent = TryGetLengthPair(p.region.extent, extentX, extentY);
    const double yPos = (originY + B24LineOffsetYFromParagraph(p)) * 1080.0 / 2160.0;
    return FitAssFontScale(baseFontSize, CountAssParagraphLines(p), yPos, hasExtent, extentY);
}

static TtmlTextCue ExtractTtmlPlainText(const DsTtml::Document& ttml, TtmlDebugStats& stats,
                                        int streamIndex = -1,
                                        CMmtTlvSplitter::SubtitleGlyphCache* glyphCache = nullptr)
{
    stats = {};
    TtmlTextCue cue;
    const MmtsCaptionSettings settings = GetMmtsCaptionSettings();
    std::ostringstream text;

    for (const auto& div : ttml.divTags) {
        const int divMaxFontSize = DivMaxBaseFontSize(div);
        const bool divDeclaresRubyRoles = DivisionDeclaresRubyRoles(div);
        const bool splitParagraphs = HasRubyLikeParagraph(div, divMaxFontSize);
        ++stats.divs;
        if (div.begin.has_value()) {
            const REFERENCE_TIME begin = static_cast<REFERENCE_TIME>(*div.begin) * 10000;
            cue.begin = cue.hasBegin ? (std::min)(cue.begin, begin) : begin;
            cue.hasBegin = true;
        }
        if (div.end.has_value()) {
            const REFERENCE_TIME end = static_cast<REFERENCE_TIME>(*div.end) * 10000;
            cue.end = cue.hasEnd ? (std::max)(cue.end, end) : end;
            cue.hasEnd = true;
        }
        if (!splitParagraphs) {
            std::vector<const DsTtml::Paragraph*> paragraphs;
            paragraphs.reserve(div.pTags.size());
            for (const auto& p : div.pTags)
                paragraphs.push_back(&p);

            if (paragraphs.size() <= 1) {
                for (const auto& p : div.pTags) {
                    ++stats.paragraphs;
                    bool wroteLine = false;
                    const double fontScale = AssFontScaleForParagraph(p);
                    LogAssParagraphLayout(p, cue.assEvents.size(), fontScale, 0);
                    for (const auto& span : p.spanTags) {
                        ++stats.spans;
                        if (span.visible && !span.text.empty()) {
                            text << span.text;
                            stats.textBytes += span.text.size();
                            wroteLine = true;
                        }
                    }
                    if (wroteLine) {
                        text << "\n";
                        AppendAssCellLayoutEvents(streamIndex, p, fontScale, 0, false, 0,
                                                  settings, cue.assEvents, true, &cue.missingGlyph, glyphCache);
                    }
                }
            } else {
                std::vector<double> paragraphExtraY(paragraphs.size(), 0);
                std::vector<size_t> order(paragraphs.size());
                for (size_t i = 0; i < order.size(); ++i) order[i] = i;
                std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                    return BaseAssYFromParagraph(*paragraphs[a]) < BaseAssYFromParagraph(*paragraphs[b]);
                });
                for (size_t k = 1; k < order.size(); ++k) {
                    const size_t prevIdx = order[k - 1];
                    const size_t curIdx = order[k];
                    const double prevRawY = BaseAssYFromParagraph(*paragraphs[prevIdx]);
                    const double currentRawY = BaseAssYFromParagraph(*paragraphs[curIdx]);
                    // Paragraphs sharing the same Y origin are side-by-side on the
                    // same row (different X positions): inherit any vertical shift
                    // applied to the row instead of splitting the row apart.
                    if (std::abs(currentRawY - prevRawY) < 1.0) {
                        paragraphExtraY[curIdx] = paragraphExtraY[prevIdx];
                        continue;
                    }
                    const double prevY = prevRawY + paragraphExtraY[prevIdx];
                    const double currentY = currentRawY + paragraphExtraY[curIdx];
                    const double minGap = AssLineGapForParagraphs(*paragraphs[prevIdx], *paragraphs[curIdx]);
                    if (currentY - prevY < minGap) {
                        paragraphExtraY[curIdx] += minGap - (currentY - prevY);
                        LogDetail(L"MMT/TLV Subtitle normal line fit: pId=%S prev=%S extraY=%.1f gap=%.1f\r\n",
                               paragraphs[curIdx]->id.c_str(), paragraphs[prevIdx]->id.c_str(),
                               paragraphExtraY[curIdx], minGap);
                    }
                }

                for (size_t pIndex = 0; pIndex < paragraphs.size(); ++pIndex) {
                    const auto& p = *paragraphs[pIndex];
                    ++stats.paragraphs;
                    bool wroteLine = false;
                    const double fontScale = AssFontScaleForParagraph(p);
                    const double extraYAss = paragraphExtraY[pIndex];
                    LogAssParagraphLayout(p, cue.assEvents.size(), fontScale, extraYAss);
                    for (const auto& span : p.spanTags) {
                        ++stats.spans;
                        if (span.visible && !span.text.empty()) {
                            text << span.text;
                            stats.textBytes += span.text.size();
                            wroteLine = true;
                        }
                    }
                    if (wroteLine) {
                        text << "\n";
                        AppendAssCellLayoutEvents(streamIndex, p, fontScale, extraYAss, false, 0,
                                                  settings, cue.assEvents, true, &cue.missingGlyph, glyphCache);
                    }
                }
            }
        } else {
            std::vector<const DsTtml::Paragraph*> paragraphs;
            paragraphs.reserve(div.pTags.size());
            for (const auto& p : div.pTags)
                paragraphs.push_back(&p);

            std::vector<double> paragraphExtraY(paragraphs.size(), 0);

            for (size_t pIndex = 0; pIndex < paragraphs.size(); ++pIndex) {
                const auto& p = *paragraphs[pIndex];
                ++stats.paragraphs;
                bool wroteLine = false;
                const double fontScale = AssFontScaleForParagraph(p);
                const double extraYAss = paragraphExtraY[pIndex];
                LogAssParagraphLayout(p, cue.assEvents.size(), fontScale, extraYAss);
                for (const auto& span : p.spanTags) {
                    ++stats.spans;
                    if (span.visible && !span.text.empty()) {
                        text << span.text;
                        stats.textBytes += span.text.size();
                        wroteLine = true;
                    }
                }
                if (wroteLine) {
                    text << "\n";
                    AppendAssCellLayoutEvents(streamIndex, p, fontScale, extraYAss,
                                              false,
                                              0,
                                              settings, cue.assEvents,
                                              IsRubyLikeParagraph(p, divMaxFontSize, divDeclaresRubyRoles)
                                                  ? settings.showRubyBackground
                                                  : true,
                                              &cue.missingGlyph,
                                              glyphCache);
                }
            }
        }
    }

    std::string out = text.str();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    cue.text = std::move(out);
    if (!cue.assEvents.empty())
        cue.assText = cue.assEvents.front();
    if (cue.assText.empty() && !cue.text.empty()) {
        cue.assText = "0,0,Default,,0,0,0,,{\\an2\\pos(960,980)}" + EscapeAssText(cue.text);
        cue.assEvents.push_back(cue.assText);
    }
    return cue;
}

static std::wstring Utf8Preview(const std::string& text, size_t maxBytes = 96)
{
    std::string clipped = text.substr(0, maxBytes);
    int chars = MultiByteToWideChar(CP_UTF8, 0, clipped.c_str(), static_cast<int>(clipped.size()), nullptr, 0);
    if (chars <= 0)
        return L"<utf8-convert-failed>";

    std::wstring wide(static_cast<size_t>(chars), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, clipped.c_str(), static_cast<int>(clipped.size()),
                        wide.data(), chars);
    return wide;
}

static std::string EscapeAssText(const std::string& text)
{
    std::string escaped;
    escaped.reserve(text.size() + 16);
    for (char c : text) {
        switch (c) {
        case '\\':
            escaped += "\\\\";
            break;
        case '{':
            escaped += "\\{";
            break;
        case '}':
            escaped += "\\}";
            break;
        case '\r':
            break;
        case '\n':
            escaped += "\\N";
            break;
        default:
            escaped.push_back(c);
            break;
        }
    }
    return escaped;
}

class BitReader {
public:
    explicit BitReader(const std::vector<uint8_t>& data) : m_data(data) {}

    uint32_t ReadBits(int bits)
    {
        uint32_t value = 0;
        for (int i = 0; i < bits; ++i) {
            if (m_bitPos >= m_data.size() * 8)
                throw std::out_of_range("bitstream exhausted");
            value <<= 1;
            value |= (m_data[m_bitPos / 8] >> (7 - (m_bitPos % 8))) & 1;
            ++m_bitPos;
        }
        return value;
    }

    uint32_t ReadBit()
    {
        return ReadBits(1);
    }

    uint32_t ReadUE()
    {
        int zeros = 0;
        while (ReadBit() == 0) {
            ++zeros;
            if (zeros > 31)
                throw std::out_of_range("invalid Exp-Golomb code");
        }
        uint32_t suffix = zeros ? ReadBits(zeros) : 0;
        return (1u << zeros) - 1 + suffix;
    }

private:
    const std::vector<uint8_t>& m_data;
    size_t m_bitPos = 0;
};

static std::vector<uint8_t> RemoveHevcEmulationPrevention(const uint8_t* data, size_t size)
{
    std::vector<uint8_t> rbsp;
    rbsp.reserve(size);
    for (size_t i = 0; i < size; ++i) {
        if (i + 2 < size && data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x03) {
            rbsp.push_back(0x00);
            rbsp.push_back(0x00);
            i += 2;
            continue;
        }
        rbsp.push_back(data[i]);
    }
    return rbsp;
}

static void SkipHevcProfileTierLevel(BitReader& br, int maxSubLayersMinus1)
{
    br.ReadBits(2);   // general_profile_space
    br.ReadBit();     // general_tier_flag
    br.ReadBits(5);   // general_profile_idc
    br.ReadBits(32);  // general_profile_compatibility_flags
    br.ReadBits(4);   // general constraint flags
    br.ReadBits(32);
    br.ReadBits(12);  // remaining constraint flags
    br.ReadBits(8);   // general_level_idc

    bool subLayerProfilePresent[8]{};
    bool subLayerLevelPresent[8]{};
    for (int i = 0; i < maxSubLayersMinus1; ++i) {
        subLayerProfilePresent[i] = br.ReadBit() != 0;
        subLayerLevelPresent[i] = br.ReadBit() != 0;
    }
    if (maxSubLayersMinus1 > 0) {
        for (int i = maxSubLayersMinus1; i < 8; ++i)
            br.ReadBits(2);
    }
    for (int i = 0; i < maxSubLayersMinus1; ++i) {
        if (subLayerProfilePresent[i]) {
            br.ReadBits(2);
            br.ReadBit();
            br.ReadBits(5);
            br.ReadBits(32);
            br.ReadBits(4);
            br.ReadBits(32);
            br.ReadBits(12);
        }
        if (subLayerLevelPresent[i])
            br.ReadBits(8);
    }
}

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------
CUnknown* WINAPI CMmtTlvSplitter::CreateInstance(LPUNKNOWN pUnk, HRESULT* phr)
{
    return new(std::nothrow) CMmtTlvSplitter(pUnk, phr);
}

// ---------------------------------------------------------------------------
// Constructor / Destructor
// ---------------------------------------------------------------------------
CMmtTlvSplitter::CMmtTlvSplitter(LPUNKNOWN pUnk, HRESULT* phr)
    : CBaseFilter(kFilterName, pUnk, &m_pinLock, CLSID_MmtTlvSplitter),
      m_subtitleGlyphCache(std::make_unique<SubtitleGlyphCache>())
{
    m_hStop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!m_hStop && phr)
        *phr = E_OUTOFMEMORY;
}

CMmtTlvSplitter::~CMmtTlvSplitter()
{
    StopThread();
    for (auto* p : m_pins) delete p;
    if (m_hStop) CloseHandle(m_hStop);
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------
STDMETHODIMP CMmtTlvSplitter::NonDelegatingQueryInterface(REFIID riid, void** ppv)
{
    if (riid == IID_IFileSourceFilter) {
        LogDetail(L"MMT/TLV Splitter: QI for IFileSourceFilter\n");
        return GetInterface(static_cast<IFileSourceFilter*>(this), ppv);
    }
    if (riid == IID_IAMFilterMiscFlags) {
        LogDetail(L"MMT/TLV Splitter: QI for IAMFilterMiscFlags\n");
        return GetInterface(static_cast<IAMFilterMiscFlags*>(this), ppv);
    }
    if (riid == IID_IMediaSeeking) {
        LogDetail(L"MMT/TLV Splitter: QI for IMediaSeeking\n");
        return GetInterface(static_cast<IMediaSeeking*>(this), ppv);
    }
    if (riid == IID_IAMStreamSelect) {
        LogDetail(L"MMT/TLV Splitter: QI for IAMStreamSelect\n");
        return GetInterface(static_cast<IAMStreamSelect*>(this), ppv);
    }
    return CBaseFilter::NonDelegatingQueryInterface(riid, ppv);
}

// ---------------------------------------------------------------------------
// IFileSourceFilter
// ---------------------------------------------------------------------------
STDMETHODIMP CMmtTlvSplitter::Load(LPCOLESTR pszFileName, const AM_MEDIA_TYPE*)
{
    if (!pszFileName) return E_POINTER;
    CAutoLock streamLock(&m_streamLock);
    CAutoLock lock(&m_pinLock);
    ReapExitedThread();
    // Load replaces the demux state and deletes the old pins. Neither the
    // producer nor a connected downstream may still be using them.
    if (m_State != State_Stopped || m_hThread)
        return VFW_E_NOT_STOPPED;
    for (auto* pin : m_pins)
        if (pin->IsConnected()) return VFW_E_ALREADY_CONNECTED;
    ConfigureMmtsDebugLoggingFromIni();
    LogMsg(L"MMT/TLV Splitter: Load called for %s\n", pszFileName);

    const std::wstring requestedPath = pszFileName;
    const bool loadEdit = IsMmtsEditPath(requestedPath);
    const std::wstring targetFilename = loadEdit ? MediaPathForEditPath(requestedPath) : requestedPath;

    // Validate the target media file before mutating any filter state so a
    // failed Load() leaves the previously loaded state intact.
    std::ifstream tmp(targetFilename, std::ios::binary | std::ios::ate);
    if (!tmp.is_open())
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    const std::streamsize fileSize = static_cast<std::streamsize>(tmp.tellg());
    tmp.close();
    if (fileSize <= 0)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

    m_filename = targetFilename;
    m_fileSize = fileSize;
    m_handler.reset();
    m_handler.resetAudioSelection();
    m_latmPcmDecoders.clear();
    m_hevcExtradata.clear();
    m_firstPts = -1;
    m_duration = 0;
    m_videoWidth = 3840;
    m_videoHeight = 2160;
    m_audioUnsupported = false;
    m_sourceDuration = 0;
    m_virtualStart = 0;
    m_virtualEnd = 0;
    m_refreshHevcExtradata = false;
    m_hevcRefreshAccum.clear();
    m_editSegments.clear();
    m_curSegment = 0;
    m_curSegmentBase = 0;
    m_pendingSegmentJump = -1;
    m_hasSidecarIndex = false;
    m_seekTarget = 0;
    m_stopPos = _I64_MAX;
    m_currentPts = 0;
    m_currentDts = -1;
    m_segmentStart = 0;
    m_segmentTimeOffset.store(0, std::memory_order_release);
    m_demuxByteOffset.store(0, std::memory_order_release);
    m_waitingForVideoRap.store(false, std::memory_order_release);
    ClearDeferredSubtitleDocuments();
    m_subtitleFileIndex.reset();
    if (m_subtitleGlyphCache) m_subtitleGlyphCache->Clear();
    LogMsg(L"MMT/TLV Splitter: File open status = 1, size = %I64d bytes\n", m_fileSize);

    if (loadEdit)
        LoadSidecarEdit(requestedPath);
    LoadSidecarMap();
    PreScanFile();   // sets m_hevcExtradata, m_firstPts, m_duration
    ApplySidecarMap();
    LoadSidecarMapAudioLanguages();
    ApplySidecarIndex();
    CreatePins();
    return S_OK;
}

void CMmtTlvSplitter::LoadSidecarEdit(const std::wstring& editPath)
{
    m_virtualStart = 0;
    m_virtualEnd = 0;
    m_hasSidecarIndex = false;
    m_editSegments.clear();

    std::ifstream ifs(editPath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open())
        return;

    const std::streamoff size = ifs.tellg();
    if (size <= 0 || size > 1024 * 1024) {
        LogMsg(L"MMT/TLV Splitter: mmtsedit ignored, invalid sidecar size: %s size=%I64d\n",
               editPath.c_str(), static_cast<long long>(size));
        return;
    }
    ifs.seekg(0);
    std::string text(static_cast<size_t>(size), '\0');
    if (!ifs.read(text.data(), size)) {
        LogMsg(L"MMT/TLV Splitter: mmtsedit ignored, read failed: %s\n", editPath.c_str());
        return;
    }

    MmtsEdit::Document edit;
    if (!MmtsEdit::Parse(text, edit)) {
        LogMsg(L"MMT/TLV Splitter: mmtsedit ignored, invalid JSON/schema: %s\n", editPath.c_str());
        return;
    }
    const long long version = edit.version;
    const long long sourceSize = edit.sourceSize;

    if (version != 1) {
        LogMsg(L"MMT/TLV Splitter: mmtsedit ignored, version=%I64d\n", version);
        return;
    }
    if (sourceSize < 0 || sourceSize != static_cast<long long>(m_fileSize)) {
        LogMsg(L"MMT/TLV Splitter: mmtsedit ignored, size mismatch: edit=%I64d file=%I64d\n",
               sourceSize, static_cast<long long>(m_fileSize));
        return;
    }

    // Parse every timeline segment (the EDL). The edited program is their
    // concatenation in order. A single segment keeps the original trim path.
    std::vector<EditSeg> segs;
    for (const auto& entry : edit.timeline) {
        const long long startMs = entry.startMs;
        const long long endMs = entry.endMs;
        if (startMs < 0 || startMs > kMaxMmtsMapTimeMs || endMs <= startMs || endMs > kMaxMmtsMapTimeMs) {
            LogMsg(L"MMT/TLV Splitter: mmtsedit skipping invalid segment start=%I64d end=%I64d\n", startMs, endMs);
            continue;
        }
        EditSeg seg;
        seg.start = static_cast<REFERENCE_TIME>(startMs) * 10000LL;
        seg.end = static_cast<REFERENCE_TIME>(endMs) * 10000LL;
        segs.push_back(seg);
    }

    if (segs.empty()) {
        LogMsg(L"MMT/TLV Splitter: mmtsedit ignored, no usable segments: %s\n", editPath.c_str());
        return;
    }

    m_editSegments = segs;
    m_virtualStart = segs.front().start;
    m_virtualEnd = (segs.size() == 1) ? segs.front().end : 0; // multi-seg uses its own path
    m_hasSidecarIndex = true;

    REFERENCE_TIME totalMs = 0;
    for (const auto& s : segs)
        totalMs += (s.end - s.start) / 10000;
    LogMsg(L"MMT/TLV Splitter: mmtsedit loaded: %s segments=%zu totalDuration=%I64d ms\n",
           editPath.c_str(), segs.size(), totalMs);
}

void CMmtTlvSplitter::LoadSidecarMap()
{
    m_hasSidecarMap = false;
    m_mapDuration = 0;
    m_mapFirstVideoPts = -1;
    m_sidecarMapTracks.clear();
    m_sidecarMapMptChanges.clear();
    m_sidecarMapRapPoints.clear();
    m_sidecarMapSeekPoints.clear();

    REFERENCE_TIME mapDuration = 0;
    REFERENCE_TIME mapFirstVideoPts = -1;
    std::vector<SidecarMapTrack> mapTracks;
    std::vector<SidecarMapMptChange> mapMptChanges;
    std::vector<SidecarMapPoint> mapRapPoints;
    std::vector<SidecarMapPoint> mapSeekPoints;

    const std::wstring mapPath = SidecarMapPathFor(m_filename);
    std::ifstream ifs(mapPath, std::ios::binary);
    if (!ifs.is_open())
        return;

    ifs.seekg(0, std::ios::end);
    const std::streamoff mapSize = ifs.tellg();
    if (mapSize < 0 || mapSize > kMaxMmtsMapSize) {
        LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid sidecar size: %s size=%I64d\n",
               mapPath.c_str(), static_cast<long long>(mapSize));
        return;
    }
    ifs.seekg(0);

    auto isValidTrack = [](const SidecarMapTrack& track) {
        if (track.type != "video" && track.type != "audio" && track.type != "subtitle")
            return false;
        if (track.streamIndex < 0 || track.streamIndex > 8192)
            return false;
        if (track.packetId == 0)
            return false;
        if (track.componentTag < 0 || track.componentTag > 255)
            return false;
        if (track.type == "audio" && track.samplingRate > 768000)
            return false;
        if (track.type == "audio" && track.channels > 64)
            return false;
        return true;
    };

    long long sourceSize = -1;
    std::string magic;
    char binaryMagic[8] = {};
    ifs.read(binaryMagic, sizeof(binaryMagic));
    const bool isBinaryMap2 =
        ifs.gcount() == static_cast<std::streamsize>(sizeof(binaryMagic)) &&
        std::memcmp(binaryMagic, "MMTSMAP2", 8) == 0;
    const bool isBinaryMap3 =
        ifs.gcount() == static_cast<std::streamsize>(sizeof(binaryMagic)) &&
        std::memcmp(binaryMagic, "MMTSMAP3", 8) == 0;
    if (isBinaryMap2 || isBinaryMap3) {
        const uint32_t expectedVersion = isBinaryMap3 ? 3 : 2;
        uint32_t version = 0;
        uint32_t flags = 0;
        uint64_t binarySourceSize = 0;
        int64_t durationMs = 0;
        int64_t firstVideoPtsMs = -1;
        int64_t lastVideoPtsMs = -1;
        uint32_t trackCount = 0;
        uint32_t mptCount = 0;
        uint32_t rapCount = 0;
        uint32_t seekCount = 0;
        if (!ReadPod(ifs, version) || !ReadPod(ifs, flags) ||
            !ReadPod(ifs, binarySourceSize) || !ReadPod(ifs, durationMs) ||
            !ReadPod(ifs, firstVideoPtsMs) || !ReadPod(ifs, lastVideoPtsMs) ||
            !ReadPod(ifs, trackCount) || !ReadPod(ifs, mptCount) ||
            !ReadPod(ifs, rapCount) || !ReadPod(ifs, seekCount) ||
            version != expectedVersion) {
            LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, bad binary header: %s\n", mapPath.c_str());
            return;
        }
        if (flags != 0 ||
            binarySourceSize > static_cast<uint64_t>(LLONG_MAX) ||
            !IsValidMmtsMapTimeMs(durationMs) ||
            !IsValidMmtsMapPtsMs(firstVideoPtsMs) ||
            !IsValidMmtsMapPtsMs(lastVideoPtsMs) ||
            trackCount > kMaxMmtsMapTracks ||
            mptCount > kMaxMmtsMapMptChanges ||
            rapCount > kMaxMmtsMapPoints ||
            seekCount > kMaxMmtsMapPoints) {
            LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid binary header values: %s tracks=%u mpt=%u rap=%u seek=%u flags=%u\n",
                   mapPath.c_str(), trackCount, mptCount, rapCount, seekCount, flags);
            return;
        }
        const uint64_t minBinarySize =
            64ULL +
            static_cast<uint64_t>(trackCount) * 20ULL +
            static_cast<uint64_t>(mptCount) * 20ULL +
            (static_cast<uint64_t>(rapCount) + static_cast<uint64_t>(seekCount)) * 16ULL;
        if (minBinarySize > static_cast<uint64_t>(mapSize)) {
            LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, binary table sizes exceed file size: %s min=%I64u size=%I64d\n",
                   mapPath.c_str(), minBinarySize, static_cast<long long>(mapSize));
            return;
        }

        sourceSize = static_cast<long long>(binarySourceSize);
        if (durationMs > 0)
            mapDuration = static_cast<REFERENCE_TIME>(durationMs) * 10000LL;
        if (firstVideoPtsMs >= 0)
            mapFirstVideoPts = static_cast<REFERENCE_TIME>(firstVideoPtsMs) * 10000LL;

        std::vector<SidecarMapTrack> binaryTracks;
        binaryTracks.reserve(trackCount);
        for (uint32_t i = 0; i < trackCount; ++i) {
            uint8_t type = 0;
            uint8_t trackFlags = 0;
            uint8_t audioMode = 0;
            uint8_t channels = 0;
            int32_t streamIndex = -1;
            uint16_t packetId = 0;
            int16_t componentTag = -1;
            uint32_t samplingRate = 0;
            uint32_t reserved2 = 0;
            if (!ReadPod(ifs, type) || !ReadPod(ifs, trackFlags)) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated binary track table: %s\n", mapPath.c_str());
                return;
            }
            if (isBinaryMap3) {
                if (!ReadPod(ifs, audioMode) || !ReadPod(ifs, channels)) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated binary track table: %s\n", mapPath.c_str());
                    return;
                }
            } else {
                uint16_t reserved = 0;
                if (!ReadPod(ifs, reserved)) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated binary track table: %s\n", mapPath.c_str());
                    return;
                }
            }
            if (!ReadPod(ifs, streamIndex) || !ReadPod(ifs, packetId) ||
                !ReadPod(ifs, componentTag) || !ReadPod(ifs, samplingRate) ||
                !ReadPod(ifs, reserved2)) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated binary track table: %s\n", mapPath.c_str());
                return;
            }

            SidecarMapTrack track;
            track.type = MmtsMapTrackTypeName(type);
            track.streamIndex = streamIndex;
            track.packetId = packetId;
            track.componentTag = componentTag;
            track.samplingRate = samplingRate;
            track.latm = (trackFlags & 1) != 0;
            track.audioMode = audioMode;
            track.channels = channels;
            if (!isValidTrack(track)) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid binary track: %s index=%u type=%u streamIndex=%d packetId=0x%04X componentTag=%d\n",
                       mapPath.c_str(), i, type, streamIndex, packetId, componentTag);
                return;
            }
            binaryTracks.push_back(track);
            if ((track.type == "audio" || track.type == "subtitle") &&
                track.streamIndex >= 0 && track.packetId != 0) {
                mapTracks.push_back(track);
            }
        }

        for (uint32_t i = 0; i < mptCount; ++i) {
            int64_t timeMs = -1;
            uint64_t offset = 0;
            uint32_t mptTrackCount = 0;
            if (!ReadPod(ifs, timeMs) || !ReadPod(ifs, offset) || !ReadPod(ifs, mptTrackCount)) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated binary mpt table: %s\n", mapPath.c_str());
                return;
            }
            if (!IsValidMmtsMapPtsMs(timeMs) ||
                !IsValidMmtsMapOffset(static_cast<long long>(offset), m_fileSize) ||
                mptTrackCount > kMaxMmtsMapMptTracks) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid binary mpt: %s index=%u time=%I64d offset=%I64u tracks=%u\n",
                       mapPath.c_str(), i, timeMs, offset, mptTrackCount);
                return;
            }

            SidecarMapMptChange change;
            change.time = static_cast<REFERENCE_TIME>(timeMs) * 10000LL;
            change.offset = static_cast<long long>(offset);
            for (uint32_t j = 0; j < mptTrackCount; ++j) {
                uint32_t trackIndex = UINT32_MAX;
                if (!ReadPod(ifs, trackIndex)) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated binary mpt tracks: %s\n", mapPath.c_str());
                    return;
                }
                if (trackIndex >= binaryTracks.size()) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid binary mpt track reference: %s mpt=%u trackIndex=%u tracks=%zu\n",
                           mapPath.c_str(), i, trackIndex, binaryTracks.size());
                    return;
                }
                change.tracks.push_back(binaryTracks[trackIndex]);
            }
            if (change.offset >= 0 && !change.tracks.empty())
                mapMptChanges.push_back(change);
        }

        const std::streamsize mediaFileSize = m_fileSize;
        auto readPoint = [&ifs, mediaFileSize](SidecarMapPoint& point) {
            int64_t timeMs = -1;
            uint64_t offset = 0;
            if (!ReadPod(ifs, timeMs) || !ReadPod(ifs, offset))
                return false;
            if (timeMs < 0 || !IsValidMmtsMapPtsMs(timeMs) ||
                offset > static_cast<uint64_t>(LLONG_MAX) ||
                !IsValidMmtsMapOffset(static_cast<long long>(offset), mediaFileSize))
                return false;
            point.time = static_cast<REFERENCE_TIME>(timeMs) * 10000LL;
            point.offset = static_cast<long long>(offset);
            return true;
        };
        for (uint32_t i = 0; i < rapCount; ++i) {
            SidecarMapPoint point;
            if (!readPoint(point)) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated or invalid binary rap table: %s\n", mapPath.c_str());
                return;
            }
            if (point.time >= 0 && point.offset >= 0)
                mapRapPoints.push_back(point);
        }
        for (uint32_t i = 0; i < seekCount; ++i) {
            SidecarMapPoint point;
            if (!readPoint(point)) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, truncated or invalid binary seek table: %s\n", mapPath.c_str());
                return;
            }
            if (point.time >= 0 && point.offset >= 0)
                mapSeekPoints.push_back(point);
        }
    } else {
        ifs.clear();
        ifs.seekg(0);
        std::getline(ifs, magic);
        if (!magic.empty() && magic.back() == '\r')
            magic.pop_back();
        if (magic != "MMTSMAP 1") {
        LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, bad magic: %s\n", mapPath.c_str());
        return;
        }

    std::string line;
    auto parseMptTrackList = [&isValidTrack](const std::string& value, const char* type) {
        std::vector<SidecarMapTrack> tracks;
        if (value.empty() || value == "-")
            return tracks;

        for (const auto& spec : SplitString(value, ',')) {
            const auto fields = SplitString(spec, ':');
            const bool isAudio = std::strcmp(type, "audio") == 0;
            if ((isAudio && fields.size() != 5 && fields.size() != 7) || (!isAudio && fields.size() != 3))
                continue;

            SidecarMapTrack track;
            track.type = type;
            const long long streamIndex = ParseInt64Value(fields[0], -1);
            const long long packetId = ParseInt64Value(fields[1], 0);
            const long long componentTag = ParseInt64Value(fields[2], -1);
            if (streamIndex < 0 || streamIndex > INT_MAX ||
                packetId < 0 || packetId > 0xFFFF ||
                componentTag < -1 || componentTag > 0xFFFF)
                continue;
            track.streamIndex = static_cast<int>(streamIndex);
            track.packetId = static_cast<uint16_t>(packetId);
            track.componentTag = static_cast<int>(componentTag);
            if (isAudio) {
                const long long rate = ParseInt64Value(fields[3], -1);
                if (rate < 0 || rate > 768000)
                    continue;
                track.samplingRate = static_cast<uint32_t>(rate);
                track.latm = ParseInt64Value(fields[4], 0) != 0;
                if (fields.size() >= 7) {
                    const long long audioMode = ParseInt64Value(fields[5], -1);
                    const long long channels = ParseInt64Value(fields[6], -1);
                    if (audioMode < 0 || audioMode > 0xFF || channels < 0 || channels > 64)
                        continue;
                    track.audioMode = static_cast<uint8_t>(audioMode);
                    track.channels = static_cast<uint16_t>(channels);
                }
            }
            if (isValidTrack(track))
                tracks.push_back(track);
        }
        return tracks;
    };

    uint32_t textLineCount = 0;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (++textLineCount > kMaxMmtsMapTextLines || line.size() > kMaxMmtsMapTextLine) {
            LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, text sidecar is too large or has an oversized line: %s line=%u size=%zu\n",
                   mapPath.c_str(), textLineCount, line.size());
            return;
        }
        if (line.empty())
            continue;

        if (line.rfind("track ", 0) == 0) {
            auto values = ParseSpaceKeyValues(line.substr(6));
            SidecarMapTrack track;
            auto it = values.find("type");
            if (it != values.end())
                track.type = it->second;
            it = values.find("streamIndex");
            if (it != values.end()) {
                const long long streamIndex = ParseInt64Value(it->second, -1);
                if (streamIndex < 0 || streamIndex > INT_MAX) return;
                track.streamIndex = static_cast<int>(streamIndex);
            }
            it = values.find("packetId");
            if (it != values.end()) {
                const long long packetId = ParseInt64Value(it->second, 0);
                if (packetId < 0 || packetId > 0xFFFF) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid text track packetId: %s value=%S\n",
                           mapPath.c_str(), it->second.c_str());
                    return;
                }
                track.packetId = static_cast<uint16_t>(packetId);
            }
            it = values.find("componentTag");
            if (it != values.end()) {
                const long long componentTag = ParseInt64Value(it->second, -2);
                if (componentTag < -1 || componentTag > 0xFFFF) return;
                track.componentTag = static_cast<int>(componentTag);
            }
            it = values.find("rate");
            if (it != values.end()) {
                const long long rate = ParseInt64Value(it->second, -1);
                if (rate < 0 || rate > 768000) return;
                track.samplingRate = static_cast<uint32_t>(rate);
            }
            it = values.find("latm");
            if (it != values.end())
                track.latm = ParseInt64Value(it->second, 0) != 0;
            it = values.find("audioMode");
            if (it != values.end()) {
                const long long audioMode = ParseInt64Value(it->second, -1);
                if (audioMode < 0 || audioMode > 0xFF) return;
                track.audioMode = static_cast<uint8_t>(audioMode);
            }
            it = values.find("channels");
            if (it != values.end()) {
                const long long channels = ParseInt64Value(it->second, -1);
                if (channels < 0 || channels > 64) return;
                track.channels = static_cast<uint16_t>(channels);
            }

            if ((track.type == "audio" || track.type == "subtitle") &&
                track.streamIndex >= 0 && track.packetId != 0) {
                if (!isValidTrack(track)) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid text track: %s type=%S streamIndex=%d packetId=0x%04X componentTag=%d\n",
                           mapPath.c_str(), track.type.c_str(), track.streamIndex, track.packetId, track.componentTag);
                    return;
                }
                mapTracks.push_back(track);
            }
            continue;
        }

        if (line.rfind("mpt ", 0) == 0) {
            auto values = ParseSpaceKeyValues(line.substr(4));
            auto timeIt = values.find("time_ms");
            auto offsetIt = values.find("offset");
            if (timeIt != values.end() && offsetIt != values.end()) {
                const long long timeMs = ParseInt64Value(timeIt->second, -1);
                const long long offset = ParseInt64Value(offsetIt->second, -1);
                if (!IsValidMmtsMapPtsMs(timeMs) || !IsValidMmtsMapOffset(offset, m_fileSize)) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, invalid text mpt: %s time=%I64d offset=%I64d\n",
                           mapPath.c_str(), timeMs, offset);
                    return;
                }
                SidecarMapMptChange change;
                change.time = static_cast<REFERENCE_TIME>(timeMs) * 10000LL;
                change.offset = offset;

                auto audioIt = values.find("audio");
                if (audioIt != values.end()) {
                    auto tracks = parseMptTrackList(audioIt->second, "audio");
                    change.tracks.insert(change.tracks.end(), tracks.begin(), tracks.end());
                }
                auto subtitleIt = values.find("subtitle");
                if (subtitleIt != values.end()) {
                    auto tracks = parseMptTrackList(subtitleIt->second, "subtitle");
                    change.tracks.insert(change.tracks.end(), tracks.begin(), tracks.end());
                }
                if (change.tracks.size() > kMaxMmtsMapMptTracks) {
                    LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, text mpt has too many tracks: %s tracks=%zu\n",
                           mapPath.c_str(), change.tracks.size());
                    return;
                }

                if (change.offset >= 0 && !change.tracks.empty())
                    mapMptChanges.push_back(change);
            }
            continue;
        }

        if (line.rfind("rap ", 0) == 0 || line.rfind("seek ", 0) == 0) {
            const bool isRap = line.rfind("rap ", 0) == 0;
            auto values = ParseSpaceKeyValues(line.substr(isRap ? 4 : 5));
            auto timeIt = values.find("time_ms");
            auto offsetIt = values.find("offset");
            if (timeIt != values.end() && offsetIt != values.end()) {
                const long long timeMs = ParseInt64Value(timeIt->second, -1);
                const long long offset = ParseInt64Value(offsetIt->second, -1);
                if (timeMs >= 0 && IsValidMmtsMapPtsMs(timeMs) &&
                    IsValidMmtsMapOffset(offset, m_fileSize)) {
                    SidecarMapPoint point;
                    point.time = static_cast<REFERENCE_TIME>(timeMs) * 10000LL;
                    point.offset = offset;
                    if (isRap)
                        mapRapPoints.push_back(point);
                    else
                        mapSeekPoints.push_back(point);
                }
            }
            continue;
        }

        std::string key;
        std::string value;
        if (!ParseKeyValueLine(line, key, value))
            continue;
        if (key == "source_size") {
            sourceSize = ParseInt64Value(value, -1);
        } else if (key == "duration_ms") {
            long long durationMs = ParseInt64Value(value, 0);
            if (durationMs > 0 && IsValidMmtsMapTimeMs(durationMs))
                mapDuration = static_cast<REFERENCE_TIME>(durationMs) * 10000LL;
        } else if (key == "first_video_pts_ms") {
            long long firstMs = ParseInt64Value(value, -1);
            if (firstMs >= 0 && IsValidMmtsMapPtsMs(firstMs))
                mapFirstVideoPts = static_cast<REFERENCE_TIME>(firstMs) * 10000LL;
        }
    }
    }

    if (sourceSize < 0 || sourceSize != static_cast<long long>(m_fileSize)) {
        LogMsg(L"MMT/TLV Splitter: mmtsmap ignored, missing or mismatched size: map=%I64d file=%I64d\n",
               sourceSize, static_cast<long long>(m_fileSize));
        return;
    }

    if (mapFirstVideoPts >= 0) {
        for (auto& change : mapMptChanges) {
            if (change.time >= 0)
                change.time -= mapFirstVideoPts;
            else
                change.time = 0;
        }
        for (auto& point : mapRapPoints)
            point.time -= mapFirstVideoPts;
        for (auto& point : mapSeekPoints)
            point.time -= mapFirstVideoPts;
        mapRapPoints.erase(std::remove_if(mapRapPoints.begin(), mapRapPoints.end(),
            [](const SidecarMapPoint& point) { return point.time < 0; }), mapRapPoints.end());
        mapSeekPoints.erase(std::remove_if(mapSeekPoints.begin(), mapSeekPoints.end(),
            [](const SidecarMapPoint& point) { return point.time < 0; }), mapSeekPoints.end());
    }

    auto byTime = [](const SidecarMapPoint& a, const SidecarMapPoint& b) {
        return a.time < b.time;
    };
    std::sort(mapRapPoints.begin(), mapRapPoints.end(), byTime);
    std::sort(mapSeekPoints.begin(), mapSeekPoints.end(), byTime);
    std::sort(mapMptChanges.begin(), mapMptChanges.end(),
        [](const SidecarMapMptChange& a, const SidecarMapMptChange& b) {
            return a.time != b.time ? a.time < b.time : a.offset < b.offset;
        });

    const bool hasMap = !mapTracks.empty() || !mapMptChanges.empty() ||
                        mapDuration > 0 ||
                        !mapRapPoints.empty() || !mapSeekPoints.empty();
    if (!hasMap)
        return;

    m_mapDuration = mapDuration;
    m_mapFirstVideoPts = mapFirstVideoPts;
    m_sidecarMapTracks = std::move(mapTracks);
    m_sidecarMapMptChanges = std::move(mapMptChanges);
    m_sidecarMapRapPoints = std::move(mapRapPoints);
    m_sidecarMapSeekPoints = std::move(mapSeekPoints);
    m_hasSidecarMap = true;
    if (m_hasSidecarMap) {
        LogMsg(L"MMT/TLV Splitter: mmtsmap loaded: %s tracks=%zu mpt=%zu duration=%I64d ms rap=%zu seek=%zu firstVideoPts=%I64d ms\n",
               mapPath.c_str(), m_sidecarMapTracks.size(), m_sidecarMapMptChanges.size(), m_mapDuration / 10000,
               m_sidecarMapRapPoints.size(), m_sidecarMapSeekPoints.size(),
               m_mapFirstVideoPts / 10000);
        for (size_t i = 0; i < m_sidecarMapMptChanges.size(); ++i) {
            LogMsg(L"MMT/TLV Splitter: mmtsmap mpt[%zu]: time=%I64d ms offset=%I64d tracks=%zu%s\n",
                   i, m_sidecarMapMptChanges[i].time / 10000, m_sidecarMapMptChanges[i].offset,
                   m_sidecarMapMptChanges[i].tracks.size(),
                   i == 0 ? L" (initial)" : L" (channel boundary)");
        }
    }
}

void CMmtTlvSplitter::ApplySidecarMap()
{
    if (!m_hasSidecarMap)
        return;

    if (m_mapDuration > m_duration) {
        LogMsg(L"MMT/TLV Splitter: mmtsmap duration applied: prescan=%I64d ms map=%I64d ms\n",
               m_duration / 10000, m_mapDuration / 10000);
        m_duration = m_mapDuration;
    }

    ApplySidecarMapTracks(0);
}

const CMmtTlvSplitter::SidecarMapMptChange* CMmtTlvSplitter::FindSidecarMapMptChange(REFERENCE_TIME sourceTarget) const
{
    if (!m_hasSidecarMap || m_sidecarMapMptChanges.empty())
        return nullptr;

    const SidecarMapMptChange* best = nullptr;
    if (m_hasSidecarMap)
    for (const auto& change : m_sidecarMapMptChanges) {
        if (change.time > sourceTarget)
            break;
        best = &change;
    }
    return best ? best : &m_sidecarMapMptChanges.front();
}

std::wstring CMmtTlvSplitter::AudioTimelineLabel(const CFilterDemuxerHandler::AudioStreamInfo& info) const
{
    std::vector<std::wstring> labels;
    auto pushLabel = [&labels](bool latm, uint16_t channels) {
        CFilterDemuxerHandler::AudioStreamInfo labelInfo;
        labelInfo.latm = latm;
        labelInfo.channels = channels;
        const std::wstring label = AudioSourceLabel(labelInfo);
        if (labels.empty() || labels.back() != label)
            labels.push_back(label);
    };

    // Match the asset, not its position: the stream index is renumbered on
    // every MPT and can belong to another asset. After a channel change the
    // same logical track comes from another packetId under the same component
    // tag, so fall back to the tag.
    for (const auto& change : m_sidecarMapMptChanges) {
        const SidecarMapTrack* match = nullptr;
        for (const auto& track : change.tracks) {
            if (track.type != "audio" || track.componentTag != info.componentTag)
                continue;
            if (track.packetId == info.packetId) {
                match = &track;
                break;
            }
            if (!match && info.componentTag >= 0)
                match = &track;
        }
        if (match) {
            const uint16_t channels = match->channels > 0 ? match->channels : (match->latm ? 24 : 2);
            pushLabel(match->latm, channels);
        }
    }

    if (labels.empty())
        return AudioSourceLabel(info);

    std::wstring label = labels.front();
    for (size_t i = 1; i < labels.size(); ++i) {
        label += L" -> ";
        label += labels[i];
    }
    return label;
}

std::wstring CMmtTlvSplitter::AudioLanguagePrefix(const CFilterDemuxerHandler::AudioStreamInfo& info) const
{
    std::wstring language = Utf8ToWide(m_handler.getAudioLanguage(info.packetId, info.componentTag));
    language.erase(std::remove_if(language.begin(), language.end(),
                                  [](wchar_t ch) { return iswcntrl(ch) != 0; }),
                   language.end());
    return language.empty() ? std::wstring() : language + L" ";
}

namespace {

// Collects audio languages from whatever MPT a targeted read meets. It feeds
// nothing else: the splitter's own demuxer and handler state stay untouched.
class AudioLanguageScanHandler : public MmtTlv::DemuxerHandler {
public:
    explicit AudioLanguageScanHandler(CFilterDemuxerHandler& target) : m_target(target) {}

    void onMpt(const MmtTlv::Mpt& mpt) override
    {
        for (const auto& asset : mpt.assets) {
            if (asset.assetType != MmtTlv::AssetType::mp4a)
                continue;
            uint16_t packetId = 0;
            bool hasPacket = false;
            for (const auto& location : asset.locationInfos) {
                if (location.locationType == 0) {
                    packetId = location.packetId;
                    hasPacket = true;
                    break;
                }
            }
            if (!hasPacket)
                continue;
            int componentTag = -1;
            std::string text;
            std::string code;
            for (const auto& descriptor : asset.descriptors.list) {
                if (descriptor->getDescriptorTag() == MmtTlv::MhStreamIdentificationDescriptor::kDescriptorTag) {
                    componentTag = static_cast<const MmtTlv::MhStreamIdentificationDescriptor*>(
                        descriptor.get())->componentTag;
                } else if (descriptor->getDescriptorTag() == MmtTlv::MhAudioComponentDescriptor::kDescriptorTag) {
                    const auto* audio = static_cast<const MmtTlv::MhAudioComponentDescriptor*>(descriptor.get());
                    componentTag = audio->componentTag;
                    text = audio->text;
                    code.assign(audio->language1, strnlen(audio->language1, 3));
                }
            }
            m_target.rememberAudioLanguage(packetId, componentTag, text, code);
        }
    }

private:
    CFilterDemuxerHandler& m_target;
};

} // namespace

void CMmtTlvSplitter::LoadSidecarMapAudioLanguages()
{
    if (!m_hasSidecarMap || m_sidecarMapMptChanges.empty())
        return;

    // A recording's MPT repeats every fraction of a second, so a few MB past
    // the change is plenty; the caps bound Load time on a damaged map.
    constexpr size_t kMaxChangesRead = 16;
    constexpr size_t kMaxBytesPerChange = 8 * 1024 * 1024;
    constexpr size_t kChunk = 256 * 1024;

    auto missingLanguage = [this](const SidecarMapMptChange& change) {
        return std::any_of(change.tracks.begin(), change.tracks.end(), [this](const SidecarMapTrack& track) {
            return track.type == "audio" &&
                   m_handler.getAudioLanguage(track.packetId, track.componentTag).empty();
        });
    };

    size_t changesRead = 0;
    for (const auto& change : m_sidecarMapMptChanges) {
        if (!missingLanguage(change))
            continue;
        if (changesRead >= kMaxChangesRead)
            break;
        ++changesRead;
        if (change.offset < 0 || change.offset >= static_cast<long long>(m_fileSize))
            continue;

        std::ifstream ifs(m_filename, std::ios::binary);
        ifs.seekg(change.offset);
        if (!ifs)
            continue;

        AudioLanguageScanHandler handler(m_handler);
        MmtTlv::MmtTlvDemuxer demuxer;
        demuxer.setDemuxerHandler(handler);
        std::vector<uint8_t> buf;
        size_t totalRead = 0;
        while (ifs && totalRead < kMaxBytesPerChange && missingLanguage(change)) {
            const size_t oldSize = buf.size();
            buf.resize(oldSize + kChunk);
            ifs.read(reinterpret_cast<char*>(buf.data() + oldSize), kChunk);
            const size_t got = static_cast<size_t>(ifs.gcount());
            buf.resize(oldSize + got);
            if (got == 0)
                break;
            totalRead += got;
            MmtTlv::Common::ReadStream stream(buf);
            while (!stream.isEof()) {
                if (demuxer.demux(stream) == MmtTlv::DemuxStatus::NotEnoughBuffer)
                    break;
            }
            buf.erase(buf.begin(), buf.begin() + (buf.size() - stream.leftBytes()));
        }
        LogMsg(L"MMT/TLV Splitter: mmtsmap audio language read at offset=%I64d bytes=%zu resolved=%d\n",
               change.offset, totalRead, missingLanguage(change) ? 0 : 1);
    }
}

void CMmtTlvSplitter::ApplySidecarMapTracks(REFERENCE_TIME sourceTarget)
{
    if (!m_hasSidecarMap)
        return;

    auto mapTrackChannels = [](const SidecarMapTrack& track) -> uint16_t {
        return track.channels > 0 ? track.channels : (track.latm ? 24 : 2);
    };
    auto isBetterMapAudio = [&](const SidecarMapTrack& track,
                                const CFilterDemuxerHandler::AudioStreamInfo& info) {
        const uint16_t trackChannels = mapTrackChannels(track);
        if (trackChannels > info.channels)
            return true;
        if (trackChannels == info.channels && track.latm && !info.latm)
            return true;
        if (info.samplingRate == 0 && track.samplingRate > 0)
            return true;
        return false;
    };

    auto audioStreams = m_handler.getAudioStreams();
    auto subtitleStreams = m_handler.getSubtitleStreams();
    size_t addedAudio = 0;
    size_t updatedAudio = 0;
    size_t addedSubtitle = 0;

    std::vector<SidecarMapTrack> mapTracks = m_sidecarMapTracks;
    for (const auto& change : m_sidecarMapMptChanges) {
        mapTracks.insert(mapTracks.end(), change.tracks.begin(), change.tracks.end());
    }

    // Map tracks are matched by asset (packetId + component tag). The stream
    // index is only the asset's position in one MPT: the same asset appears
    // under different indices across MPT changes, and one index can belong to
    // different assets, so matching on it would skip or overwrite a track.
    // A track whose component tag is already known is the same logical track
    // from another channel's package (the recording spans a channel change);
    // it shares the existing entry's pin, as the handler routes it by tag.
    //
    // A track added here keeps its map index unless another audio entry
    // already owns it. Audio pins are routed by index, so a shared index would
    // feed one asset's data to both pins; the handler reports audio data under
    // the index of the entry matching its asset, so any unused index works.
    constexpr int kSyntheticAudioStreamIndexBase = 0x1000;
    auto audioIndexInUse = [&audioStreams](int streamIndex) {
        return std::any_of(audioStreams.begin(), audioStreams.end(),
            [streamIndex](const CFilterDemuxerHandler::AudioStreamInfo& info) {
                return info.streamIndex == streamIndex;
            });
    };
    auto freeAudioIndex = [&](int preferred) {
        if (preferred >= 0 && !audioIndexInUse(preferred))
            return preferred;
        int candidate = kSyntheticAudioStreamIndexBase;
        while (audioIndexInUse(candidate))
            ++candidate;
        return candidate;
    };

    for (const auto& track : mapTracks) {
        if (track.type == "audio") {
            auto it = std::find_if(audioStreams.begin(), audioStreams.end(),
                [&track](const CFilterDemuxerHandler::AudioStreamInfo& info) {
                    return info.packetId == track.packetId && info.componentTag == track.componentTag;
                });
            if (it == audioStreams.end() && track.componentTag >= 0) {
                const bool tagKnown = std::any_of(audioStreams.begin(), audioStreams.end(),
                    [&track](const CFilterDemuxerHandler::AudioStreamInfo& info) {
                        return info.componentTag == track.componentTag;
                    });
                if (tagKnown)
                    continue;
            }
            if (it != audioStreams.end()) {
                // Keep the entry's index: pins and decoders may already use it.
                if (isBetterMapAudio(track, *it)) {
                    it->samplingRate = track.samplingRate;
                    it->channels = mapTrackChannels(track);
                    it->latm = track.latm;
                    ++updatedAudio;
                }
                continue;
            }

            CFilterDemuxerHandler::AudioStreamInfo info;
            info.streamIndex = freeAudioIndex(track.streamIndex);
            if (info.streamIndex != track.streamIndex) {
                LogMsg(L"MMT/TLV Splitter: mmtsmap audio track index %d already in use; packetId=0x%04X componentTag=%d uses %d\n",
                       track.streamIndex, track.packetId, track.componentTag, info.streamIndex);
            }
            info.packetId = track.packetId;
            info.componentTag = track.componentTag;
            info.samplingRate = track.samplingRate;
            info.channels = mapTrackChannels(track);
            info.latm = track.latm;
            audioStreams.push_back(info);
            ++addedAudio;
        } else if (track.type == "subtitle") {
            auto it = std::find_if(subtitleStreams.begin(), subtitleStreams.end(),
                [&track](const CFilterDemuxerHandler::SubtitleStreamInfo& info) {
                    return info.packetId == track.packetId ||
                           (track.componentTag >= 0 && info.componentTag == track.componentTag);
                });
            if (it != subtitleStreams.end())
                continue;

            // Subtitles are routed by component tag; the index is only a
            // fallback, so leave it unset rather than share another entry's.
            const bool indexInUse = std::any_of(subtitleStreams.begin(), subtitleStreams.end(),
                [&track](const CFilterDemuxerHandler::SubtitleStreamInfo& info) {
                    return info.streamIndex == track.streamIndex;
                });
            CFilterDemuxerHandler::SubtitleStreamInfo info;
            info.streamIndex = indexInUse ? -1 : track.streamIndex;
            info.packetId = track.packetId;
            info.componentTag = track.componentTag;
            info.hasData = false;
            subtitleStreams.push_back(info);
            ++addedSubtitle;
        }
    }

    if (addedAudio > 0 || updatedAudio > 0) {
        m_handler.setKnownAudioStreams(audioStreams);
        m_handler.setRequireAdtsConvertibleAudio(true);
        m_handler.setAudioStreamListLocked(true);
    }
    if (addedSubtitle > 0) {
        m_handler.setKnownSubtitleStreams(subtitleStreams);
    }

    if (addedAudio > 0 || updatedAudio > 0 || addedSubtitle > 0) {
        LogMsg(L"MMT/TLV Splitter: mmtsmap tracks merged: audio+%zu audio~%zu subtitle+%zu totalAudio=%zu totalSubtitle=%zu\n",
               addedAudio, updatedAudio, addedSubtitle, audioStreams.size(), subtitleStreams.size());
    }

    const auto* active = FindSidecarMapMptChange(sourceTarget);
    if (active) {
        size_t audioCount = 0;
        size_t subtitleCount = 0;
        for (const auto& track : active->tracks) {
            if (track.type == "audio")
                ++audioCount;
            else if (track.type == "subtitle")
                ++subtitleCount;
        }
        LogMsg(L"MMT/TLV Splitter: mmtsmap active mpt: source=%I64d ms mpt=%I64d ms offset=%I64d audio=%zu subtitle=%zu\n",
               sourceTarget / 10000,
               active->time / 10000,
               active->offset,
               audioCount,
               subtitleCount);
    }
}

bool CMmtTlvSplitter::FindSidecarMapSeekOffset(REFERENCE_TIME sourceTarget, long long& byteOffset) const
{
    if (!m_hasSidecarMap || sourceTarget <= 0)
        return false;

    auto findBest = [&](const std::vector<SidecarMapPoint>& points, SidecarMapPoint& best) {
        bool found = false;
        for (const auto& point : points) {
            if (point.time > sourceTarget)
                break;
            if (point.offset >= 0 && point.offset < static_cast<long long>(m_fileSize)) {
                best = point;
                found = true;
            }
        }
        return found;
    };

    SidecarMapPoint best;
    if (!findBest(m_sidecarMapRapPoints, best) &&
        !findBest(m_sidecarMapSeekPoints, best)) {
        return false;
    }

    byteOffset = best.offset;
    return true;
}

REFERENCE_TIME CMmtTlvSplitter::EditTotalDuration() const
{
    REFERENCE_TIME total = 0;
    for (const auto& s : m_editSegments)
        if (s.end > s.start)
            total += s.end - s.start;
    return total;
}

REFERENCE_TIME CMmtTlvSplitter::SegmentBase(int index) const
{
    REFERENCE_TIME base = 0;
    for (int i = 0; i < index && i < static_cast<int>(m_editSegments.size()); ++i)
        base += m_editSegments[i].end - m_editSegments[i].start;
    return base;
}

int CMmtTlvSplitter::SegmentAtProgram(REFERENCE_TIME programRT, REFERENCE_TIME& srcRelOut) const
{
    REFERENCE_TIME base = 0;
    for (int i = 0; i < static_cast<int>(m_editSegments.size()); ++i) {
        const REFERENCE_TIME dur = m_editSegments[i].end - m_editSegments[i].start;
        if (programRT < base + dur || i == static_cast<int>(m_editSegments.size()) - 1) {
            const REFERENCE_TIME within = programRT > base ? programRT - base : 0;
            srcRelOut = m_editSegments[i].start + (within < dur ? within : dur);
            return i;
        }
        base += dur;
    }
    srcRelOut = 0;
    return 0;
}

bool CMmtTlvSplitter::EditMapPts(REFERENCE_TIME absPts, REFERENCE_TIME& programOut,
                                bool video, bool* preroll, REFERENCE_TIME absDts)
{
    if (preroll) *preroll = false;
    if (absPts < 0 || m_origFirstPts < 0) {
        programOut = absPts;
        return true;
    }
    if (m_curSegment < 0 || m_curSegment >= static_cast<int>(m_editSegments.size())) {
        programOut = absPts - m_origFirstPts;
        return true;
    }
    const REFERENCE_TIME srcRel = absPts - m_origFirstPts;
    const EditSeg& seg = m_editSegments[m_curSegment];
    const REFERENCE_TIME decodeRel = (absDts >= 0 ? absDts : absPts) - m_origFirstPts;
    if (video && decodeRel >= seg.end) {
        const int next = m_curSegment + 1;
        m_pendingSegmentJump.store(next < static_cast<int>(m_editSegments.size()) ? next : -2,
                                   std::memory_order_release);
        return false;
    }
    // Audio can lead video, and reference pictures can be shown after the cut
    // while preceding in-range B pictures in decode order. Neither may trigger
    // the source jump before the video decoder has consumed the interval.
    if (!video && srcRel >= seg.end)
        return false;
    if (srcRel < seg.start && !video)
        return false;
    programOut = m_curSegmentBase + (srcRel - seg.start);
    if (!video && programOut < m_segmentStart)
        return false; // audio before the requested seek position must not play at zero
    // A RAP preceding a cut/seek and its dependent frames must reach the
    // decoder, but must not be presented or advance the playback position.
    if (preroll) *preroll = video && (srcRel < seg.start || srcRel >= seg.end || programOut < m_segmentStart);
    return true;
}

REFERENCE_TIME CMmtTlvSplitter::PlaybackStopPosition() const
{
    const REFERENCE_TIME requested = m_stopPos.load(std::memory_order_acquire);
    // An edit is a hard content boundary even when the player never calls
    // SetPositions with a stop time, or later requests a longer interval.
    return m_hasSidecarIndex && m_duration > 0
        ? (std::min)(requested, m_duration) : requested;
}

void CMmtTlvSplitter::ApplySidecarIndex()
{
    m_sourceDuration = m_duration;
    m_origFirstPts = m_firstPts;

    // Multi-segment EDL: the program is the concatenation of the cut segments.
    if (IsMultiSegment()) {
        if (m_firstPts < 0 || m_sourceDuration <= 0) {
            m_editSegments.clear();
            m_hasSidecarIndex = false;
            return;
        }
        // Clamp each segment end to the available source duration; drop empties.
        std::vector<EditSeg> kept;
        for (auto seg : m_editSegments) {
            if (seg.start >= m_sourceDuration)
                continue;
            if (seg.end > m_sourceDuration)
                seg.end = m_sourceDuration;
            if (seg.end > seg.start)
                kept.push_back(seg);
        }
        m_editSegments = kept;
        if (m_editSegments.size() <= 1) {
            // Collapsed to one (or zero) segment: fall through to the single path.
            if (m_editSegments.empty()) {
                m_hasSidecarIndex = false;
                m_virtualStart = 0;
                m_virtualEnd = 0;
                return;
            }
            m_virtualStart = m_editSegments.front().start;
            m_virtualEnd = m_editSegments.front().end;
        } else {
            m_duration = EditTotalDuration();
            m_curSegment = 0;
            m_curSegmentBase = 0;
            m_pendingSegmentJump.store(-1, std::memory_order_release);
            LogMsg(L"MMT/TLV Splitter: EDL applied: segments=%zu programDuration=%I64d ms sourceDuration=%I64d ms\n",
                   m_editSegments.size(), m_duration / 10000, m_sourceDuration / 10000);
            return;
        }
    }

    if (!m_hasSidecarIndex || (m_virtualStart <= 0 && m_virtualEnd <= 0))
        return;

    if (m_duration <= m_virtualStart || m_firstPts < 0) {
        LogMsg(L"MMT/TLV Splitter: sidecar disabled after prescan, start=%I64d ms end=%I64d ms duration=%I64d ms firstPts=%I64d\n",
               m_virtualStart / 10000, m_virtualEnd / 10000, m_duration / 10000, m_firstPts / 10000);
        m_virtualStart = 0;
        m_virtualEnd = 0;
        m_hasSidecarIndex = false;
        m_sourceDuration = m_duration;
        return;
    }

    m_firstPts += m_virtualStart;
    m_duration -= m_virtualStart;
    if (m_virtualEnd > m_virtualStart) {
        const REFERENCE_TIME editDuration = m_virtualEnd - m_virtualStart;
        if (editDuration < m_duration)
            m_duration = editDuration;
    }
    LogMsg(L"MMT/TLV Splitter: sidecar applied: virtualStart=%I64d ms virtualEnd=%I64d ms virtualDuration=%I64d ms\n",
           m_virtualStart / 10000, m_virtualEnd / 10000, m_duration / 10000);
}

// ---------------------------------------------------------------------------
// Pre-scan: two-phase scan using the same demuxer so MPT knowledge is shared.
//
// Phase 1 – read from the beginning until the first complete video AU:
//   • extract VPS+SPS+PPS extradata
//   • capture m_firstPts
//
// Phase 2 – seek to the last ~20 MB and continue with the same demuxer
//   (which already knows the stream IDs from Phase 1's MPT) to find the
//   last video PTS and compute m_duration.
// ---------------------------------------------------------------------------
void CMmtTlvSplitter::PreScanFile()
{
    m_hevcExtradata.clear();
    m_videoWidth = 3840;
    m_videoHeight = 2160;
    m_firstPts  = -1;
    m_duration  = 0;

    LogMsg(L"MMT/TLV Splitter: PreScanFile starting...\n");

    std::ifstream ifs(m_filename, std::ios::binary);
    if (!ifs.is_open()) {
        LogMsg(L"MMT/TLV Splitter: PreScanFile failed to open stream for read!\n");
        return;
    }

    MmtTlv::MmtTlvDemuxer demuxer;
    CFilterDemuxerHandler  handler;

    // ---- Phase 1: beginning of file ----------------------------------------
    bool phase1Done = false;
    std::vector<uint8_t> accumVideo;
    int  accumStreamIndex = -1;
    long long minPts = -1;

    handler.setVideoCallback(
        [&](int streamIndex, bool, long long pts, long long, bool isFirst, bool isLast,
            const uint8_t* data, size_t size)
        {
            if (phase1Done) return;
            // The handler forwards one video asset only, but the very first
            // fragments can arrive before the asset list settles. Never mix two
            // assets into the buffer the parameter sets are parsed from.
            if (streamIndex != accumStreamIndex) {
                accumVideo.clear();
                accumStreamIndex = streamIndex;
            }
            if (isFirst) {
                accumVideo.clear();
            }
            if (pts >= 0) {
                if (minPts < 0 || pts < minPts) {
                    minPts = pts;
                }
            }
            accumVideo.insert(accumVideo.end(), data, data + size);
            if (isLast && !accumVideo.empty()) {
                if (m_hevcExtradata.empty()) {
                    ExtractHevcParamSets(accumVideo, m_hevcExtradata, &m_videoWidth, &m_videoHeight);
                    if (!m_hevcExtradata.empty()) {
                        LogMsg(L"MMT/TLV Splitter: PreScanFile successfully extracted HEVC Extradata, video=%dx%d\n",
                               m_videoWidth, m_videoHeight);
                    }
                }
            }
        });

    handler.setAudioCallback(
        [&](int, bool, long long pts, long long, bool, bool, const uint8_t*, size_t)
        {
            if (phase1Done) return;
            if (pts >= 0) {
                if (minPts < 0 || pts < minPts) {
                    minPts = pts;
                }
            }
        });

    handler.setDemuxer(demuxer);
    demuxer.setDemuxerHandler(handler);

    constexpr size_t kChunk   = 65536;
    constexpr size_t kMaxScan = 20 * 1024 * 1024;
    std::vector<uint8_t> buf;
    buf.reserve(kChunk * 2);
    size_t totalRead = 0;

    while (totalRead < kMaxScan) {
        if (!m_hevcExtradata.empty() && minPts >= 0 && totalRead >= 4 * 1024 * 1024) {
            phase1Done = true;
            break;
        }

        size_t oldSz = buf.size();
        buf.resize(oldSz + kChunk);
        ifs.read(reinterpret_cast<char*>(buf.data() + oldSz), kChunk);
        size_t got = static_cast<size_t>(ifs.gcount());
        buf.resize(oldSz + got);
        if (got == 0) break;
        totalRead += got;

        MmtTlv::Common::ReadStream stream(buf);
        while (!stream.isEof()) {
            auto status = demuxer.demux(stream);
            if (status == MmtTlv::DemuxStatus::NotEnoughBuffer) break;
        }
        size_t consumed = buf.size() - stream.leftBytes();
        if (consumed > 0) buf.erase(buf.begin(), buf.begin() + consumed);
    }

    if (minPts >= 0) {
        m_firstPts = minPts;
    }
    {
        auto discoveredAudioStreams = handler.getAudioStreams();
        auto playableAudioStreams = handler.getPlayableAudioStreams();
        if (!playableAudioStreams.empty()) {
            m_handler.setKnownAudioStreams(playableAudioStreams);
            m_handler.setRequireAdtsConvertibleAudio(true);
        } else if (!discoveredAudioStreams.empty()) {
            m_handler.setKnownAudioStreams(discoveredAudioStreams);
            m_handler.setRequireAdtsConvertibleAudio(true);
            LogMsg(L"MMT/TLV Splitter: audio streams found before ADTS/LATM playback was confirmed; creating candidate audio pins\n");
        } else {
            m_handler.setKnownAudioStreams(discoveredAudioStreams);
            m_handler.setRequireAdtsConvertibleAudio(false);
        }
        m_handler.setAudioStreamListLocked(true);
    }
    m_handler.setKnownVideoStreams(handler.getVideoStreams());
    m_handler.setKnownSubtitleStreams(handler.getSubtitleStreams());
    m_handler.copyServiceSelectionFrom(handler);
    {
        auto streams = m_handler.getAudioStreams();
        LogMsg(L"MMT/TLV Splitter: PreScan audio stream count=%zu\n", streams.size());
        for (size_t i = 0; i < streams.size(); ++i) {
            const auto& info = streams[i];
            LogMsg(L"MMT/TLV Splitter: PreScan audio[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d, samplingRate=%u, format=%s, channels=%u, extra=%zu\n",
                   i, info.streamIndex, info.packetId, info.componentTag, info.samplingRate,
                   info.latm ? L"LATM" : L"ADTS", info.channels, info.extraData.size());
        }
    }
    {
        auto streams = m_handler.getSubtitleStreams();
        LogMsg(L"MMT/TLV Splitter: PreScan subtitle stream count=%zu\n", streams.size());
        for (size_t i = 0; i < streams.size(); ++i) {
            const auto& info = streams[i];
            LogMsg(L"MMT/TLV Splitter: PreScan subtitle[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d\n",
                   i, info.streamIndex, info.packetId, info.componentTag);
        }
    }

    LogMsg(L"MMT/TLV Splitter: Phase 1 finished. minPts=%I64d, phase1Done=%d, totalRead=%d\n",
           m_firstPts, phase1Done, totalRead);

    {
        const auto videoStreams = handler.getVideoStreams();
        const int selected = handler.getSelectedVideoStreamIndex();
        LogMsg(L"MMT/TLV Splitter: PreScanFile found %zu video asset(s), selected streamIndex=%d\n",
               videoStreams.size(), selected);
        for (const auto& info : videoStreams) {
            LogMsg(L"MMT/TLV Splitter: video asset streamIndex=%d packetId=0x%04X componentTag=%d %dx%d%s\n",
                   info.streamIndex, info.packetId, info.componentTag, info.width, info.height,
                   info.streamIndex == selected ? L" (selected)" : L"");
        }

        // The extradata parse is the authority on the coded size, but if it did
        // not produce one, the selected asset's video component descriptor beats
        // the hard-coded 4K default - a 1080p asset would otherwise be announced
        // as 3840x2160.
        if (m_hevcExtradata.empty()) {
            for (const auto& info : videoStreams) {
                if (info.streamIndex == selected && info.width > 0 && info.height > 0) {
                    m_videoWidth = info.width;
                    m_videoHeight = info.height;
                    LogMsg(L"MMT/TLV Splitter: PreScanFile using descriptor video size %dx%d\n",
                           m_videoWidth, m_videoHeight);
                    break;
                }
            }
        }
    }

    if (m_firstPts < 0 || m_fileSize <= 0) {
        LogMsg(L"MMT/TLV Splitter: PreScanFile early abort due to negative firstPts or 0 fileSize!\n");
        return;
    }

    // ---- Phase 2: tail scan (same demuxer – MPT/stream IDs still known) ----
    constexpr std::streamsize kTailSize = 20 * 1024 * 1024;
    std::streamsize tailOffset = m_fileSize - kTailSize;
    if (tailOffset < 0) tailOffset = 0;

    LogMsg(L"MMT/TLV Splitter: PreScanFile Phase 2 starting from tail offset %I64d...\n", tailOffset);

    ifs.clear();
    ifs.seekg(tailOffset);
    if (!ifs.good()) {
        LogMsg(L"MMT/TLV Splitter: PreScanFile Phase 2 seek failed!\n");
        return;
    }

    // Reset per-stream processing state without losing stream registration
    demuxer.resetStreams();

    REFERENCE_TIME lastPts = m_firstPts;

    handler.setVideoCallback(
        [&](int, bool, long long pts, long long, bool, bool isLast,
            const uint8_t*, size_t)
        {
            if (isLast && pts > lastPts) {
                lastPts = pts;
            }
        });

    buf.clear();
    buf.reserve(kChunk * 2);

    while (true) {
        size_t oldSz = buf.size();
        buf.resize(oldSz + kChunk);
        ifs.read(reinterpret_cast<char*>(buf.data() + oldSz), kChunk);
        size_t got = static_cast<size_t>(ifs.gcount());
        buf.resize(oldSz + got);
        if (got == 0) break;

        MmtTlv::Common::ReadStream stream(buf);
        while (!stream.isEof()) {
            auto status = demuxer.demux(stream);
            if (status == MmtTlv::DemuxStatus::NotEnoughBuffer) break;
        }
        size_t consumed = buf.size() - stream.leftBytes();
        if (consumed > 0) buf.erase(buf.begin(), buf.begin() + consumed);
    }

    if (lastPts > m_firstPts) {
        m_duration = lastPts - m_firstPts;
        LogMsg(L"MMT/TLV Splitter: PreScanFile succeeded. firstPts=%I64d ms, lastPts=%I64d ms, duration=%I64d ms\n",
               m_firstPts / 10000, lastPts / 10000, m_duration / 10000);
    } else {
        LogMsg(L"MMT/TLV Splitter: PreScanFile failed or duration is 0. firstPts=%I64d, lastPts=%I64d\n",
               m_firstPts, lastPts);
    }
}

// Extract VPS(32)+SPS(33)+PPS(34) from AnnexB stream and build
// 2-byte length-prefix extradata [len_hi][len_lo][NALU] for each parameter set.
void CMmtTlvSplitter::ExtractHevcParamSets(const std::vector<uint8_t>& annexb,
                                           std::vector<uint8_t>& out,
                                           int* width,
                                           int* height)
{
    const uint8_t* p = annexb.data();
    size_t sz = annexb.size();

    auto nextSC = [&](size_t from) -> size_t {
        for (size_t i = from; i + 3 <= sz; i++) {
            if (p[i] == 0 && p[i+1] == 0) {
                if (p[i+2] == 1) return i;
                if (i + 4 <= sz && p[i+2] == 0 && p[i+3] == 1) return i;
            }
        }
        return sz;
    };

    std::vector<uint8_t> vps, sps, pps;
    size_t pos = 0;
    while (pos < sz) {
        size_t sc = nextSC(pos);
        if (sc >= sz) break;
        int scLen = (p[sc+2] == 0) ? 4 : 3;
        size_t naluStart = sc + scLen;
        if (naluStart >= sz) break;

        uint8_t nalType = (p[naluStart] >> 1) & 0x3F;
        size_t naluEnd = nextSC(naluStart + 2);

        if      (nalType == 32 && vps.empty()) vps.assign(p + naluStart, p + naluEnd);
        else if (nalType == 33 && sps.empty()) sps.assign(p + naluStart, p + naluEnd);
        else if (nalType == 34 && pps.empty()) pps.assign(p + naluStart, p + naluEnd);

        if (!vps.empty() && !sps.empty() && !pps.empty()) break;
        pos = naluEnd;
    }

    if (vps.empty() || sps.empty() || pps.empty()) return;

    int parsedWidth = 0;
    int parsedHeight = 0;
    if (ParseHevcSpsSize(sps, parsedWidth, parsedHeight)) {
        if (width)
            *width = parsedWidth;
        if (height)
            *height = parsedHeight;
    }

    out.clear();
    const uint8_t startCode[] = {0, 0, 0, 1};
    for (auto* nalu : {&vps, &sps, &pps}) {
        out.insert(out.end(), std::begin(startCode), std::end(startCode));
        out.insert(out.end(), nalu->begin(), nalu->end());
    }
}

bool CMmtTlvSplitter::ParseHevcSpsSize(const std::vector<uint8_t>& sps,
                                       int& width, int& height)
{
    if (sps.size() < 4)
        return false;

    try {
        std::vector<uint8_t> rbsp = RemoveHevcEmulationPrevention(sps.data() + 2, sps.size() - 2);
        BitReader br(rbsp);

        br.ReadBits(4); // sps_video_parameter_set_id
        const int maxSubLayersMinus1 = static_cast<int>(br.ReadBits(3));
        br.ReadBit(); // sps_temporal_id_nesting_flag
        SkipHevcProfileTierLevel(br, maxSubLayersMinus1);

        br.ReadUE(); // sps_seq_parameter_set_id
        const uint32_t chromaFormatIdc = br.ReadUE();
        bool separateColourPlane = false;
        if (chromaFormatIdc == 3)
            separateColourPlane = br.ReadBit() != 0;

        uint32_t picWidth = br.ReadUE();
        uint32_t picHeight = br.ReadUE();

        uint32_t confWinLeft = 0;
        uint32_t confWinRight = 0;
        uint32_t confWinTop = 0;
        uint32_t confWinBottom = 0;
        if (br.ReadBit()) {
            confWinLeft = br.ReadUE();
            confWinRight = br.ReadUE();
            confWinTop = br.ReadUE();
            confWinBottom = br.ReadUE();
        }

        uint32_t subWidthC = 1;
        uint32_t subHeightC = 1;
        if (!separateColourPlane) {
            if (chromaFormatIdc == 1) {
                subWidthC = 2;
                subHeightC = 2;
            } else if (chromaFormatIdc == 2) {
                subWidthC = 2;
                subHeightC = 1;
            }
        }

        const uint64_t cropW = static_cast<uint64_t>(subWidthC) *
            (static_cast<uint64_t>(confWinLeft) + static_cast<uint64_t>(confWinRight));
        const uint64_t cropH = static_cast<uint64_t>(subHeightC) *
            (static_cast<uint64_t>(confWinTop) + static_cast<uint64_t>(confWinBottom));
        if (picWidth <= cropW || picHeight <= cropH)
            return false;
        const uint64_t outW = static_cast<uint64_t>(picWidth) - cropW;
        const uint64_t outH = static_cast<uint64_t>(picHeight) - cropH;
        if (outW > static_cast<uint64_t>(INT_MAX) || outH > static_cast<uint64_t>(INT_MAX))
            return false;

        width = static_cast<int>(outW);
        height = static_cast<int>(outH);
        return width > 0 && height > 0;
    } catch (const std::exception&) {
        return false;
    }
}

STDMETHODIMP CMmtTlvSplitter::GetCurFile(LPOLESTR* ppszFileName, AM_MEDIA_TYPE* pmt)
{
    if (!ppszFileName) return E_POINTER;
    *ppszFileName = static_cast<LPOLESTR>(
        CoTaskMemAlloc((m_filename.size() + 1) * sizeof(WCHAR)));
    if (!*ppszFileName) return E_OUTOFMEMORY;
    wcscpy_s(*ppszFileName, m_filename.size() + 1, m_filename.c_str());
    if (pmt) ZeroMemory(pmt, sizeof(*pmt));
    return S_OK;
}

static std::wstring AvErrorString(int err)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof(buf));
    const int len = MultiByteToWideChar(CP_UTF8, 0, buf, -1, nullptr, 0);
    if (len <= 1)
        return L"unknown";
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, buf, -1, out.data(), len);
    return out;
}

struct CMmtTlvSplitter::LatmPcmDecoder {
    struct PcmFrame {
        std::vector<uint8_t> data;
        REFERENCE_TIME pts = -1;
        REFERENCE_TIME duration = 0;
    };

    explicit LatmPcmDecoder(int streamIndex)
        : streamIndex(streamIndex)
    {
    }

    int StreamIndex() const { return streamIndex; }

    ~LatmPcmDecoder()
    {
        av_channel_layout_uninit(&lastInLayout);
        if (swr)
            swr_free(&swr);
        if (frame)
            av_frame_free(&frame);
        if (packet)
            av_packet_free(&packet);
        if (latmCtx)
            avcodec_free_context(&latmCtx);
        if (adtsCtx)
            avcodec_free_context(&adtsCtx);
    }

    bool EnsureOpen(AVCodecID codecId, AVCodecContext*& targetCtx, const wchar_t* codecName)
    {
        if (targetCtx && packet && frame)
            return true;

        const AVCodec* codec = avcodec_find_decoder(codecId);
        if (!codec) {
            LogMsg(L"MMT/TLV LATM PCM decoder: %s decoder not found for streamIndex=%d\n",
                   codecName, streamIndex);
            return false;
        }

        if (!packet)
            packet = av_packet_alloc();
        if (!frame)
            frame = av_frame_alloc();
        if (!packet || !frame) {
            LogMsg(L"MMT/TLV LATM PCM decoder: packet/frame allocation failed for streamIndex=%d\n",
                   streamIndex);
            return false;
        }

        if (targetCtx)
            return true;

        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        if (!ctx) {
            LogMsg(L"MMT/TLV LATM PCM decoder: context allocation failed for streamIndex=%d\n",
                   streamIndex);
            return false;
        }

        ctx->pkt_timebase = AVRational{1, 10000000};
        const int ret = avcodec_open2(ctx, codec, nullptr);
        if (ret < 0) {
            avcodec_free_context(&ctx);
            LogMsg(L"MMT/TLV LATM PCM decoder: avcodec_open2 failed codec=%s streamIndex=%d err=%s\n",
                   codecName, streamIndex, AvErrorString(ret).c_str());
            return false;
        }

        targetCtx = ctx;
        LogMsg(L"MMT/TLV LATM PCM decoder: opened %s decoder for streamIndex=%d\n",
               codecName, streamIndex);
        return true;
    }

    void Reset(bool preserveLatmContext = false)
    {
        loasBuffer.clear();
        adtsBuffer.clear();
        pendingPts = -1;
        adtsPendingPts = -1;
        nextPts = -1;
        if (latmCtx && !preserveLatmContext)
            avcodec_flush_buffers(latmCtx);
        if (adtsCtx)
            avcodec_flush_buffers(adtsCtx);
        if (swr && !preserveLatmContext)
            swr_free(&swr);
        currentInputKind = InputKind::Unknown;
        LogDetail(L"MMT/TLV LATM PCM decoder: reset streamIndex=%d preserveLatm=%d\n",
                  streamIndex, preserveLatmContext ? 1 : 0);
    }

    void SetInputIsLatm(bool latm)
    {
        hasExplicitInputKind = true;
        explicitInputIsLatm = latm;
    }

    bool Decode(bool, REFERENCE_TIME pts, bool first, bool last,
                const uint8_t* data, size_t size, std::vector<PcmFrame>& outFrames)
    {
        (void)last;
        outFrames.clear();
        if (!data || size == 0)
            return true;

        static volatile LONG s_decodeInputs = 0;
        const LONG inputNo = InterlockedIncrement(&s_decodeInputs);
        if (inputNo <= 80 || (inputNo % 200) == 0) {
            LogMsg(L"MMT/TLV LATM PCM decoder: input #%ld streamIndex=%d size=%zu pts=%I64d ms first=%d last=%d firstBytes=%02X %02X %02X %02X %02X %02X %02X %02X\n",
                   inputNo, streamIndex, size, pts / 10000,
                   first ? 1 : 0, last ? 1 : 0,
                   size > 0 ? data[0] : 0,
                   size > 1 ? data[1] : 0,
                   size > 2 ? data[2] : 0,
                   size > 3 ? data[3] : 0,
                   size > 4 ? data[4] : 0,
                   size > 5 ? data[5] : 0,
                   size > 6 ? data[6] : 0,
                   size > 7 ? data[7] : 0);
        }

        const bool useAdts = hasExplicitInputKind
            ? !explicitInputIsLatm
            : (currentInputKind == InputKind::Adts
                   ? !(first && !IsAdtsFrame(data, size))
                   : (first && IsAdtsFrame(data, size)));
        if (useAdts) {
            loasBuffer.clear();
            pendingPts = -1;
            if (currentInputKind != InputKind::Adts) {
                currentInputKind = InputKind::Adts;
                adtsBuffer.clear();
                adtsPendingPts = pts;
                nextPts = pts;
                LogMsg(L"MMT/TLV LATM PCM decoder: input switched to ADTS streamIndex=%d pts=%I64d ms\n",
                       streamIndex, pts / 10000);
            }
            if (!EnsureOpen(AV_CODEC_ID_AAC, adtsCtx, L"AAC/ADTS"))
                return false;
            return DecodeAdts(pts, data, size, outFrames);
        }

        if (!EnsureOpen(AV_CODEC_ID_AAC_LATM, latmCtx, L"AAC_LATM"))
            return false;
        if (currentInputKind != InputKind::Latm) {
            currentInputKind = InputKind::Latm;
            loasBuffer.clear();
            pendingPts = pts;
            nextPts = pts;
            LogMsg(L"MMT/TLV LATM PCM decoder: input switched to LATM streamIndex=%d pts=%I64d ms\n",
                   streamIndex, pts / 10000);
        }

        if (loasBuffer.empty())
            pendingPts = pts;
        loasBuffer.insert(loasBuffer.end(), data, data + size);

        bool ok = true;
        while (true) {
            const size_t sync = FindLoasSync();
            if (sync == (std::numeric_limits<size_t>::max)()) {
                TrimUnsyncedBuffer();
                break;
            }
            if (sync > 0) {
                if (droppedSyncBytes < 20) {
                    LogMsg(L"MMT/TLV LATM PCM decoder: dropped %zu bytes before LOAS sync streamIndex=%d\n",
                           sync, streamIndex);
                }
                ++droppedSyncBytes;
                loasBuffer.erase(loasBuffer.begin(), loasBuffer.begin() + sync);
                pendingPts = pts;
            }
            if (loasBuffer.size() < 3)
                break;

            const size_t payloadSize =
                (static_cast<size_t>(loasBuffer[1] & 0x1F) << 8) | loasBuffer[2];
            const size_t packetSize = payloadSize + 3;
            if (payloadSize == 0 || payloadSize > 8191) {
                if (badHeaderCount < 20) {
                    LogMsg(L"MMT/TLV LATM PCM decoder: invalid LOAS payload length streamIndex=%d length=%zu firstBytes=%02X %02X %02X\n",
                           streamIndex, payloadSize, loasBuffer[0], loasBuffer[1], loasBuffer[2]);
                }
                ++badHeaderCount;
                loasBuffer.erase(loasBuffer.begin());
                pendingPts = pts;
                continue;
            }
            if (loasBuffer.size() < packetSize)
                break;

            const REFERENCE_TIME packetPts = pendingPts;
            ok = DecodePacket(latmCtx, loasBuffer.data(), packetSize, packetPts, outFrames) && ok;
            loasBuffer.erase(loasBuffer.begin(), loasBuffer.begin() + packetSize);
            pendingPts = nextPts >= 0 ? nextPts : pts;
        }

        if (loasBuffer.size() > 256 * 1024) {
            LogMsg(L"MMT/TLV LATM PCM decoder: clearing oversized LOAS buffer streamIndex=%d size=%zu\n",
                   streamIndex, loasBuffer.size());
            loasBuffer.clear();
            pendingPts = -1;
            return false;
        }
        return ok;
    }

private:
    static bool IsAdtsFrame(const uint8_t* data, size_t size)
    {
        return size >= 7 && data[0] == 0xFF && (data[1] & 0xF0) == 0xF0;
    }

    static size_t AdtsFrameSize(const uint8_t* data, size_t size)
    {
        if (!IsAdtsFrame(data, size))
            return 0;
        return (static_cast<size_t>(data[3] & 0x03) << 11) |
               (static_cast<size_t>(data[4]) << 3) |
               ((data[5] & 0xE0) >> 5);
    }

    bool DecodeAdts(REFERENCE_TIME pts, const uint8_t* data, size_t size,
                    std::vector<PcmFrame>& outFrames)
    {
        if (adtsBuffer.empty())
            adtsPendingPts = pts;
        adtsBuffer.insert(adtsBuffer.end(), data, data + size);

        bool ok = true;
        while (true) {
            size_t sync = (std::numeric_limits<size_t>::max)();
            for (size_t i = 0; i + 1 < adtsBuffer.size(); ++i) {
                if (adtsBuffer[i] == 0xFF && (adtsBuffer[i + 1] & 0xF0) == 0xF0) {
                    sync = i;
                    break;
                }
            }
            if (sync == (std::numeric_limits<size_t>::max)()) {
                if (adtsBuffer.size() > 1) {
                    const uint8_t last = adtsBuffer.back();
                    adtsBuffer.clear();
                    adtsBuffer.push_back(last);
                }
                break;
            }
            if (sync > 0) {
                adtsBuffer.erase(adtsBuffer.begin(), adtsBuffer.begin() + sync);
                adtsPendingPts = pts;
            }
            if (adtsBuffer.size() < 7)
                break;

            const size_t frameSize = AdtsFrameSize(adtsBuffer.data(), adtsBuffer.size());
            if (frameSize < 7 || frameSize > 8191) {
                if (badAdtsHeaderCount < 20) {
                    LogMsg(L"MMT/TLV LATM PCM decoder: invalid ADTS frame length streamIndex=%d length=%zu firstBytes=%02X %02X %02X %02X %02X %02X %02X\n",
                           streamIndex, frameSize,
                           adtsBuffer[0], adtsBuffer[1], adtsBuffer[2], adtsBuffer[3],
                           adtsBuffer[4], adtsBuffer[5], adtsBuffer[6]);
                }
                ++badAdtsHeaderCount;
                adtsBuffer.erase(adtsBuffer.begin());
                adtsPendingPts = pts;
                continue;
            }
            if (adtsBuffer.size() < frameSize)
                break;

            const REFERENCE_TIME packetPts = adtsPendingPts;
            const size_t beforeFrames = outFrames.size();
            const bool decoded = DecodePacket(adtsCtx, adtsBuffer.data(), frameSize, packetPts, outFrames);
            adtsBuffer.erase(adtsBuffer.begin(), adtsBuffer.begin() + frameSize);
            if (outFrames.size() == beforeFrames && packetPts >= 0) {
                const REFERENCE_TIME fallbackDuration = 1024LL * 10000000LL / kOutputSampleRate;
                PcmFrame silence;
                silence.pts = packetPts;
                silence.duration = fallbackDuration;
                silence.data.resize(1024 * kOutputChannels * sizeof(int16_t), 0);
                outFrames.push_back(std::move(silence));
                nextPts = packetPts + fallbackDuration;
            }
            ok = decoded && ok;
            adtsPendingPts = nextPts >= 0 ? nextPts : pts;
        }

        if (adtsBuffer.size() > 256 * 1024) {
            LogMsg(L"MMT/TLV LATM PCM decoder: clearing oversized ADTS buffer streamIndex=%d size=%zu\n",
                   streamIndex, adtsBuffer.size());
            adtsBuffer.clear();
            adtsPendingPts = -1;
            return false;
        }
        return ok;
    }

    size_t FindLoasSync() const
    {
        for (size_t i = 0; i + 1 < loasBuffer.size(); ++i) {
            if (loasBuffer[i] == 0x56 && (loasBuffer[i + 1] & 0xE0) == 0xE0)
                return i;
        }
        return (std::numeric_limits<size_t>::max)();
    }

    void TrimUnsyncedBuffer()
    {
        if (loasBuffer.size() <= 1)
            return;
        const uint8_t last = loasBuffer.back();
        if (droppedSyncBytes < 20) {
            LogMsg(L"MMT/TLV LATM PCM decoder: waiting for LOAS sync, dropped %zu bytes streamIndex=%d\n",
                   loasBuffer.size() - 1, streamIndex);
        }
        ++droppedSyncBytes;
        loasBuffer.clear();
        loasBuffer.push_back(last);
    }

    bool DecodePacket(AVCodecContext* decodeCtx, const uint8_t* packetData, size_t packetSize, REFERENCE_TIME packetPts,
                      std::vector<PcmFrame>& outFrames)
    {
        if (!decodeCtx || !packetData || packetSize == 0)
            return true;

        if (packetSize > static_cast<size_t>(INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE))
            return false;
        av_packet_unref(packet);
        int ret = av_new_packet(packet, static_cast<int>(packetSize));
        if (ret < 0) {
            LogMsg(L"MMT/TLV LATM PCM decoder: av_new_packet failed streamIndex=%d size=%zu err=%s\n",
                   streamIndex, packetSize, AvErrorString(ret).c_str());
            return false;
        }
        memcpy(packet->data, packetData, packetSize);
        packet->pts = packetPts;
        packet->dts = packetPts;

        if (packetPts >= 0)
            nextPts = packetPts;

        ret = avcodec_send_packet(decodeCtx, packet);
        av_packet_unref(packet);
        if (ret < 0) {
            LogMsg(L"MMT/TLV LATM PCM decoder: send failed streamIndex=%d size=%zu pts=%I64d ms firstBytes=%02X %02X %02X err=%s\n",
                   streamIndex, packetSize, packetPts / 10000,
                   packetSize > 0 ? packetData[0] : 0,
                   packetSize > 1 ? packetData[1] : 0,
                   packetSize > 2 ? packetData[2] : 0,
                   AvErrorString(ret).c_str());
            return false;
        }

        while (true) {
            ret = avcodec_receive_frame(decodeCtx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            if (ret < 0) {
                LogMsg(L"MMT/TLV LATM PCM decoder: receive failed streamIndex=%d err=%s\n",
                       streamIndex, AvErrorString(ret).c_str());
                return false;
            }

            PcmFrame pcm;
            if (ConvertFrame(frame, pcm)) {
                outFrames.push_back(std::move(pcm));
                static volatile LONG s_outputFrames = 0;
                const LONG outNo = InterlockedIncrement(&s_outputFrames);
                if (outNo <= 40 || (outNo % 100) == 0) {
                    const auto& last = outFrames.back();
                    LogMsg(L"MMT/TLV LATM PCM decoder: output #%ld streamIndex=%d bytes=%zu pts=%I64d ms duration=%I64d ms\n",
                           outNo, streamIndex, last.data.size(), last.pts / 10000, last.duration / 10000);
                }
            }
            av_frame_unref(frame);
        }
        return true;
    }

    bool EnsureResampler(const AVFrame* in)
    {
        if (!in || in->nb_samples <= 0)
            return false;

        AVChannelLayout inLayout{};
        if (in->ch_layout.nb_channels > 0) {
            av_channel_layout_copy(&inLayout, &in->ch_layout);
        } else {
            av_channel_layout_default(&inLayout, 2);
        }

        const bool unchanged = swr && swr_is_initialized(swr) &&
            inRate == in->sample_rate &&
            inFormat == static_cast<AVSampleFormat>(in->format) &&
            av_channel_layout_compare(&inLayout, &lastInLayout) == 0;
        if (unchanged) {
            av_channel_layout_uninit(&inLayout);
            return true;
        }

        if (swr)
            swr_free(&swr);
        av_channel_layout_uninit(&lastInLayout);
        av_channel_layout_copy(&lastInLayout, &inLayout);
        inRate = in->sample_rate;
        inFormat = static_cast<AVSampleFormat>(in->format);

        AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
        int ret = swr_alloc_set_opts2(&swr,
                                      &outLayout,
                                      AV_SAMPLE_FMT_S16,
                                      kOutputSampleRate,
                                      &inLayout,
                                      inFormat,
                                      inRate,
                                      0,
                                      nullptr);
        av_channel_layout_uninit(&inLayout);
        if (ret < 0 || !swr) {
            LogMsg(L"MMT/TLV LATM PCM decoder: swr_alloc failed streamIndex=%d err=%s\n",
                   streamIndex, AvErrorString(ret).c_str());
            return false;
        }

        ret = swr_init(swr);
        if (ret < 0) {
            LogMsg(L"MMT/TLV LATM PCM decoder: swr_init failed streamIndex=%d err=%s\n",
                   streamIndex, AvErrorString(ret).c_str());
            swr_free(&swr);
            return false;
        }

        LogMsg(L"MMT/TLV LATM PCM decoder: resampler configured streamIndex=%d inputChannels=%d inputRate=%d inputFormat=%d output=stereo s16 %dHz\n",
               streamIndex, lastInLayout.nb_channels, inRate, static_cast<int>(inFormat), kOutputSampleRate);
        return true;
    }

    bool ConvertFrame(const AVFrame* in, PcmFrame& pcm)
    {
        if (!EnsureResampler(in))
            return false;

        const int outSamples = swr_get_out_samples(swr, in->nb_samples);
        if (outSamples <= 0)
            return false;

        const int outBytes = av_samples_get_buffer_size(nullptr, kOutputChannels,
                                                       outSamples, AV_SAMPLE_FMT_S16, 1);
        if (outBytes <= 0)
            return false;

        pcm.data.resize(static_cast<size_t>(outBytes));
        uint8_t* outData[1] = { pcm.data.data() };
        const int converted = swr_convert(swr,
                                          outData,
                                          outSamples,
                                          const_cast<const uint8_t**>(in->extended_data),
                                          in->nb_samples);
        if (converted <= 0)
            return false;

        const int actualBytes = av_samples_get_buffer_size(nullptr, kOutputChannels,
                                                          converted, AV_SAMPLE_FMT_S16, 1);
        if (actualBytes <= 0)
            return false;
        pcm.data.resize(static_cast<size_t>(actualBytes));
        pcm.duration = static_cast<REFERENCE_TIME>(converted) * 10000000LL / kOutputSampleRate;
        const REFERENCE_TIME framePts =
            (in->pts != AV_NOPTS_VALUE) ? static_cast<REFERENCE_TIME>(in->pts) : nextPts;
        pcm.pts = framePts;
        if (nextPts >= 0)
            nextPts = ((framePts >= 0) ? framePts : nextPts) + pcm.duration;
        return !pcm.data.empty();
    }

    static constexpr int kOutputSampleRate = 48000;
    static constexpr int kOutputChannels = 2;
    enum class InputKind {
        Unknown,
        Latm,
        Adts,
    };

    int streamIndex = -1;
    AVCodecContext* latmCtx = nullptr;
    AVCodecContext* adtsCtx = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    SwrContext* swr = nullptr;
    AVChannelLayout lastInLayout{};
    int inRate = 0;
    AVSampleFormat inFormat = AV_SAMPLE_FMT_NONE;
    std::vector<uint8_t> loasBuffer;
    std::vector<uint8_t> adtsBuffer;
    REFERENCE_TIME pendingPts = -1;
    REFERENCE_TIME adtsPendingPts = -1;
    REFERENCE_TIME nextPts = -1;
    InputKind currentInputKind = InputKind::Unknown;
    bool hasExplicitInputKind = false;
    bool explicitInputIsLatm = true;
    unsigned droppedSyncBytes = 0;
    unsigned badHeaderCount = 0;
    unsigned badAdtsHeaderCount = 0;
};

// ---------------------------------------------------------------------------
// Pin management
// ---------------------------------------------------------------------------
void CMmtTlvSplitter::CreatePins()
{
    for (auto* p : m_pins) delete p;
    m_pins.clear();
    m_latmPcmDecoders.clear();
    m_limitAudioToSelected = false;

    HRESULT videoHr = S_OK;
    auto* createdVideoPin = new CMmtTlvOutputPin(true, &videoHr, this, &m_pinLock, L"Video");
    if (FAILED(videoHr)) {
        LogMsg(L"MMT/TLV Splitter: CreatePins failed to create Video pin: hr=0x%08X\n", videoHr);
        delete createdVideoPin;
        return;
    }
    m_pins.push_back(createdVideoPin);
    auto audioStreams = m_handler.getAudioStreams();
    if (audioStreams.empty()) {
        if (!m_audioUnsupported) {
            HRESULT audioHr = S_OK;
            auto* fallbackPin = new CMmtTlvOutputPin(false, &audioHr, this, &m_pinLock, L"Audio", -1);
            if (SUCCEEDED(audioHr)) {
                m_pins.push_back(fallbackPin);
                LogMsg(L"MMT/TLV Splitter: CreatePins created fallback Audio pin\n");
            } else {
                LogMsg(L"MMT/TLV Splitter: CreatePins failed to create fallback Audio pin: hr=0x%08X\n", audioHr);
                delete fallbackPin;
            }
        } else {
            LogMsg(L"MMT/TLV Splitter: CreatePins skipped Audio pins because audio is unsupported\n");
        }
    } else {
        int preferredPcmAudioStreamIndex = -1;
        bool hasLatmPcmAudio = false;
        for (const auto& info : audioStreams) {
            if (ShouldDecodeLatmToPcm(info.latm, info.channels)) {
                hasLatmPcmAudio = true;
                preferredPcmAudioStreamIndex = info.streamIndex;
                break;
            }
        }
        const bool limitToLatmPcm = hasLatmPcmAudio && audioStreams.size() == 1;
        m_limitAudioToSelected = limitToLatmPcm;
        for (size_t i = 0; i < audioStreams.size(); ++i) {
            const bool decodeLatmToPcm =
                ShouldDecodeLatmToPcm(audioStreams[i].latm, audioStreams[i].channels);
            if (limitToLatmPcm && !decodeLatmToPcm)
                continue;

            WCHAR pinName[128];
            const std::wstring sourceLabel = AudioTimelineLabel(audioStreams[i]);
            const std::wstring languagePrefix = AudioLanguagePrefix(audioStreams[i]);
            StringCchPrintfW(pinName, ARRAYSIZE(pinName), L"Audio %zu %s%s",
                             i + 1, languagePrefix.c_str(), sourceLabel.c_str());
            HRESULT pinHr = S_OK;
            auto* pin = new CMmtTlvOutputPin(false, &pinHr, this, &m_pinLock,
                                             pinName, audioStreams[i].streamIndex);
            if (FAILED(pinHr)) {
                LogMsg(L"MMT/TLV Splitter: CreatePins failed to create Audio pin %s: hr=0x%08X\n", pinName, pinHr);
                delete pin;
                continue;
            }
            if (decodeLatmToPcm) {
                pin->SetPcmAudioInfo(48000, 2, 16);
                m_latmPcmDecoders.push_back(
                    std::make_unique<LatmPcmDecoder>(audioStreams[i].streamIndex));
            } else if (audioStreams[i].samplingRate > 0) {
                pin->SetAudioInfo(static_cast<int>(audioStreams[i].samplingRate),
                                  audioStreams[i].channels,
                                  16,
                                  audioStreams[i].latm,
                                  audioStreams[i].extraData);
            }
            WCHAR trackName[128];
            if (decodeLatmToPcm) {
                StringCchPrintfW(trackName, ARRAYSIZE(trackName),
                                 L"%s -> PCM 2.0",
                                 sourceLabel.c_str());
            } else {
                StringCchPrintfW(trackName, ARRAYSIZE(trackName),
                                 L"%s",
                                 sourceLabel.c_str());
            }
            pin->SetTrackName(trackName);
            m_pins.push_back(pin);
            LogMsg(L"MMT/TLV Splitter: CreatePins created %s for streamIndex=%d, packetId=0x%04X, componentTag=%d, format=%s, channels=%u, output=%s, extra=%zu\n",
                   pinName,
                   audioStreams[i].streamIndex,
                   audioStreams[i].packetId,
                   audioStreams[i].componentTag,
                   audioStreams[i].latm ? L"LATM" : L"ADTS",
                   audioStreams[i].channels,
                   decodeLatmToPcm ? L"PCM stereo" : L"passthrough",
                   audioStreams[i].extraData.size());
        }
        if (preferredPcmAudioStreamIndex >= 0)
            m_handler.selectAudioStreamByStreamIndex(preferredPcmAudioStreamIndex);
        if (limitToLatmPcm)
            LogMsg(L"MMT/TLV Splitter: CreatePins limited audio outputs to LATM PCM streamIndex=%d\n",
                   preferredPcmAudioStreamIndex);
        else if (hasLatmPcmAudio)
            LogMsg(L"MMT/TLV Splitter: CreatePins kept non-LATM audio outputs alongside LATM PCM streamIndex=%d\n",
                   preferredPcmAudioStreamIndex);
    }
    constexpr bool kEnableSubtitlePins = true;
    auto subtitleStreams = m_handler.getSubtitleStreams();
    std::stable_sort(subtitleStreams.begin(), subtitleStreams.end(),
        [](const CFilterDemuxerHandler::SubtitleStreamInfo& a,
           const CFilterDemuxerHandler::SubtitleStreamInfo& b) {
            return SubtitlePinPriority(a) < SubtitlePinPriority(b);
        });

    // A recording that spans a channel change carries the same logical track
    // twice, once per channel, as two assets with different packet ids but the
    // same component tag. They are one track to the viewer and cues are routed
    // by component tag, so give them one pin - two pins would both receive
    // every cue. Streams whose tag is unknown keep a pin each, since there is
    // nothing to merge them on. The list is already ordered by pin priority, so
    // the entry kept for a tag is the best one.
    {
        std::vector<int> seenTags;
        auto duplicateTag = [&seenTags](const CFilterDemuxerHandler::SubtitleStreamInfo& info) {
            if (info.componentTag < 0)
                return false;
            if (std::find(seenTags.begin(), seenTags.end(), info.componentTag) != seenTags.end())
                return true;
            seenTags.push_back(info.componentTag);
            return false;
        };
        const size_t before = subtitleStreams.size();
        subtitleStreams.erase(
            std::remove_if(subtitleStreams.begin(), subtitleStreams.end(), duplicateTag),
            subtitleStreams.end());
        if (subtitleStreams.size() != before) {
            LogMsg(L"MMT/TLV Splitter: CreatePins merged %zu subtitle stream(s) sharing a component tag\n",
                   before - subtitleStreams.size());
        }
    }

    // A superimpose rides over the captions rather than replacing them, but a
    // pin of its own becomes a second subtitle track, and a text subtitle track
    // is exclusive downstream - selecting one hides the other, so the overlay
    // never shows. Drop its pin and let DeliverSubtitleCue route its cues to the
    // caption pin instead. Only when a caption pin will exist to carry them:
    // with no caption asset the superimpose keeps its own pin, or it would have
    // nowhere to go.
    const bool mergeSuperimpose = GetMmtsCaptionSettings().mergeSuperimpose;
    if (mergeSuperimpose) {
        const bool haveCaption = std::any_of(subtitleStreams.begin(), subtitleStreams.end(),
            [](const CFilterDemuxerHandler::SubtitleStreamInfo& info) {
                return IsCaptionComponentTag(info.componentTag);
            });
        if (haveCaption) {
            const size_t before = subtitleStreams.size();
            subtitleStreams.erase(
                std::remove_if(subtitleStreams.begin(), subtitleStreams.end(),
                    [](const CFilterDemuxerHandler::SubtitleStreamInfo& info) {
                        return IsSuperimposeComponentTag(info.componentTag);
                    }),
                subtitleStreams.end());
            if (subtitleStreams.size() != before) {
                LogMsg(L"MMT/TLV Splitter: CreatePins merged %zu superimpose stream(s) into the caption pin\n",
                       before - subtitleStreams.size());
            }
        }
    }

    if (kEnableSubtitlePins) {
        const CFilterDemuxerHandler::SubtitleStreamInfo* primarySubtitle = nullptr;
        for (const auto& info : subtitleStreams) {
            if (info.hasData && IsCaptionComponentTag(info.componentTag)) {
                primarySubtitle = &info;
                break;
            }
        }
        if (!primarySubtitle) {
            for (const auto& info : subtitleStreams) {
                if (IsCaptionComponentTag(info.componentTag)) {
                    primarySubtitle = &info;
                    break;
                }
            }
        }
        if (!primarySubtitle) {
            for (const auto& info : subtitleStreams) {
                if (info.hasData) {
                    primarySubtitle = &info;
                    break;
                }
            }
        }
        if (!primarySubtitle && !subtitleStreams.empty())
            primarySubtitle = &subtitleStreams.front();
        for (size_t i = 0; i < subtitleStreams.size(); ++i) {
            WCHAR pinName[64];
            WCHAR trackName[128];
            if (&subtitleStreams[i] == primarySubtitle) {
                StringCchCopyW(trackName, ARRAYSIZE(trackName), L"\x4E3B\x5B57\x5E55");
            } else if (IsSuperimposeComponentTag(subtitleStreams[i].componentTag)) {
                // Only reached with MergeSuperimpose off, or with no caption
                // asset to merge into. Name it for what it is.
                StringCchCopyW(trackName, ARRAYSIZE(trackName), L"\x5B57\x5E55\x30B9\x30FC\x30D1\x30FC");
            } else {
                StringCchPrintfW(trackName, ARRAYSIZE(trackName),
                                 L"Subtitle (componentTag %d)",
                                 subtitleStreams[i].componentTag);
            }
            StringCchCopyW(pinName, ARRAYSIZE(pinName), trackName);
            HRESULT pinHr = S_OK;
            auto* pin = new CMmtTlvOutputPin(MmtTlvPinKind::Subtitle, &pinHr, this, &m_pinLock,
                                             pinName, subtitleStreams[i].streamIndex);
            if (FAILED(pinHr)) {
                LogMsg(L"MMT/TLV Splitter: CreatePins failed to create Subtitle pin %s: hr=0x%08X\n", pinName, pinHr);
                delete pin;
                continue;
            }
            pin->SetTrackName(trackName);
            pin->SetSubtitleComponentTag(subtitleStreams[i].componentTag);
            m_pins.push_back(pin);
            LogMsg(L"MMT/TLV Splitter: CreatePins created %s for streamIndex=%d, packetId=0x%04X, componentTag=%d, data=%d\n",
                   pinName,
                   subtitleStreams[i].streamIndex,
                   subtitleStreams[i].packetId,
                   subtitleStreams[i].componentTag,
                   subtitleStreams[i].hasData ? 1 : 0);
        }
    } else if (!subtitleStreams.empty()) {
        LogMsg(L"MMT/TLV Splitter: subtitle pins disabled for playback timing test, streams=%zu\n",
               subtitleStreams.size());
    }

    auto videoPin = m_pins[0];

    if (const auto info = m_handler.getSelectedVideoStream()) {
        videoPin->SetVideoInfo(m_videoWidth, m_videoHeight, info->frameRateNumerator,
                              info->frameRateDenominator, info->aspectX, info->aspectY);
    } else {
        videoPin->SetVideoInfo(m_videoWidth, m_videoHeight);
    }
    if (!m_hevcExtradata.empty())
        videoPin->SetHevcExtradata(m_hevcExtradata);

    m_handler.setVideoSelectionCallback([this](const auto& selected) {
        // MPT/PLT changes run on the producer. Reset only its partial AU and
        // decoder state: queued samples from the old asset keep their order.
        m_hevcExtradata.clear();
        m_refreshHevcExtradata = true;
        m_hevcRefreshAccum.clear();
        if (selected && selected->width > 0 && selected->height > 0) {
            m_videoWidth = selected->width;
            m_videoHeight = selected->height;
        }
        for (auto* pin : m_pins) {
            if (!pin->IsVideo()) continue;
            pin->ResetForSeek();
            pin->SetHevcExtradata({});
        }
        // Do not start a seek-time rebase here. The new asset's RAP must retain
        // its position in the existing segment timeline.
    });
    m_handler.setVideoCallback(
        [videoPin, this](int, bool key, long long pts, long long dts,
                         bool first, bool last, const uint8_t* d, size_t sz) {
            if (first) {
                if (const auto info = m_handler.getSelectedVideoStream()) {
                    videoPin->SetVideoInfo(m_videoWidth, m_videoHeight, info->frameRateNumerator,
                                          info->frameRateDenominator, info->aspectX, info->aspectY);
                }
            }
            REFERENCE_TIME normPts, normDts;
            bool editPreroll = false;
            if (IsMultiSegment()) {
                if (!EditMapPts(pts, normPts, true, &editPreroll, dts))
                    return; // sample is in a cut gap / past the segment -> drop
                const REFERENCE_TIME off = pts - normPts;
                normDts = (dts >= 0) ? dts - off : dts;
            } else {
                normPts = (pts >= 0 && m_firstPts >= 0) ? pts - m_firstPts : pts;
                normDts = (dts >= 0 && m_firstPts >= 0) ? dts - m_firstPts : dts;
            }
            // Stop in decode order: a reference frame shown after the stop can
            // still precede B-frames shown before it, so it has to be delivered
            // (as preroll, decoded but not shown) for those to decode.
            const REFERENCE_TIME stopPos = PlaybackStopPosition();
            // A known DTS can be negative after subtracting the trim start;
            // it is still the decode clock for preroll/reference pictures.
            const REFERENCE_TIME decodeTime = (dts >= 0) ? normDts : normPts;
            if (decodeTime >= stopPos) {
                m_active = false;
                return;
            }
            const bool preroll = editPreroll || normPts >= stopPos ||
                (pts >= 0 && normPts < m_segmentStart);
            if (!preroll && last && normPts > 0)
                m_currentPts.store(normPts, std::memory_order_relaxed);
            if (!preroll && last && normDts >= 0)
                m_currentDts.store(normDts, std::memory_order_relaxed);
            REFERENCE_TIME samplePts = ToSegmentTime(normPts, m_segmentStart);
            REFERENCE_TIME sampleDts = ToSegmentTime(normDts, m_segmentStart);
            const REFERENCE_TIME subtitleClock = ToSegmentTime(decodeTime, m_segmentStart);

            std::erase_if(m_deferredSubtitleSamples, [&](const auto& sample) {
                return sample.indexed.stop &&
                    ToSegmentTime(SubtitleProgramTime(*sample.indexed.stop), m_segmentStart) <= subtitleClock;
            });
            PumpScheduledSubtitleSamples(subtitleClock);
            // A new asset's parameter sets only arrive in band. Rebuild the
            // extradata from the first access unit that carries them, or the pin
            // would announce a config-less type until the file is opened again.
            // The producer flags keyframes, but a RAP is recognised from the NAL
            // types, so every complete AU is scanned while this is pending.
            if (m_refreshHevcExtradata) {
                constexpr size_t kMaxParamSetScan = 1u << 20;
                if (first) m_hevcRefreshAccum.clear();
                if (m_hevcRefreshAccum.size() + sz <= kMaxParamSetScan)
                    m_hevcRefreshAccum.insert(m_hevcRefreshAccum.end(), d, d + sz);
                else
                    m_hevcRefreshAccum.clear(); // too large to be an AU; wait for the next RAP
                if (last) {
                    std::vector<uint8_t> extra;
                    int spsW = 0, spsH = 0;
                    ExtractHevcParamSets(m_hevcRefreshAccum, extra, &spsW, &spsH);
                    m_hevcRefreshAccum.clear();
                    if (spsW > 0 && spsH > 0 && (spsW != m_videoWidth || spsH != m_videoHeight)) {
                        m_videoWidth = spsW;
                        m_videoHeight = spsH;
                        videoPin->SetVideoInfo(m_videoWidth, m_videoHeight);
                    }
                    if (!extra.empty()) {
                        m_hevcExtradata = extra;
                        m_refreshHevcExtradata = false;
                        videoPin->SetHevcExtradata(extra);
                        LogMsg(L"MMT/TLV Splitter: HEVC extradata rebuilt from in-band parameter sets (%zu bytes)\n",
                               extra.size());
                    }
                }
            }
            videoPin->DeliverSample(key, samplePts, sampleDts, first, last, d, sz, preroll);
        });

    m_handler.setAudioCallback(
        [this](int streamIndex, bool key, long long pts, long long dts,
                         bool first, bool last, const uint8_t* d, size_t sz) {
            const int selectedStreamIndex = m_handler.getSelectedAudioStreamIndex();
            const bool useSelectedAudioOnly = m_limitAudioToSelected;
            if (useSelectedAudioOnly && selectedStreamIndex >= 0 && selectedStreamIndex != streamIndex)
                return;

            REFERENCE_TIME normPts, normDts;
            if (IsMultiSegment()) {
                if (!EditMapPts(pts, normPts))
                    return; // sample is in a cut gap / past the segment -> drop
                const REFERENCE_TIME off = pts - normPts;
                normDts = (dts >= 0) ? dts - off : dts;
            } else {
                normPts = (pts >= 0 && m_firstPts >= 0) ? pts - m_firstPts : pts;
                normDts = (dts >= 0 && m_firstPts >= 0) ? dts - m_firstPts : dts;
            }
            if ((pts >= 0 && normPts < m_segmentStart) || normPts >= PlaybackStopPosition())
                return;
            REFERENCE_TIME samplePts = ToSegmentTime(normPts, m_segmentStart);
            REFERENCE_TIME sampleDts = ToSegmentTime(normDts, m_segmentStart);

            bool delivered = false;
            for (auto* pin : m_pins) {
                if (pin->IsAudio() &&
                    (pin->AudioStreamIndex() == -1 || pin->AudioStreamIndex() == streamIndex)) {
                    // A pin for this stream exists even when it cannot take the
                    // sample, so the "no pin" diagnostic below stays meaningful.
                    delivered = true;
                    // Decoding 22.2ch LATM to PCM costs more than the demux
                    // itself and runs on the thread that feeds the video pin, so
                    // never pay it for a pin whose downstream rejects samples.
                    if (!pin->AcceptsSamples())
                        continue;
                    LatmPcmDecoder* decoder = nullptr;
                    for (const auto& candidate : m_latmPcmDecoders) {
                        if (candidate && candidate->StreamIndex() == streamIndex) {
                            decoder = candidate.get();
                            break;
                        }
                    }
                    if (first) {
                        if (const auto info = m_handler.getAudioStream(streamIndex)) {
                            const bool sourceChanged = pin->SetAudioSourcePacket(info->packetId);
                            if (sourceChanged && decoder) {
                                for (auto& candidate : m_latmPcmDecoders) {
                                    if (candidate.get() != decoder) continue;
                                    // A different service must not inherit the old
                                    // AAC StreamMuxConfig or resampler history.
                                    candidate = std::make_unique<LatmPcmDecoder>(streamIndex);
                                    decoder = candidate.get();
                                    break;
                                }
                            }
                            if (!decoder && ShouldDecodeLatmToPcm(info->latm, info->channels)) {
                                m_latmPcmDecoders.push_back(std::make_unique<LatmPcmDecoder>(streamIndex));
                                decoder = m_latmPcmDecoders.back().get();
                                pin->ResetForSeek();
                            }
                            if (decoder) {
                                decoder->SetInputIsLatm(info->latm);
                                pin->SetPcmAudioInfo(48000, 2, 16);
                            } else if (info->samplingRate > 0 && info->channels > 0) {
                                pin->SetAudioInfo(static_cast<int>(info->samplingRate), info->channels,
                                                  16, info->latm, info->extraData);
                            }
                        }
                    }
                    if (decoder) {
                        std::vector<LatmPcmDecoder::PcmFrame> frames;
                        if (decoder->Decode(key, samplePts, first, last, d, sz, frames)) {
                            for (const auto& frame : frames) {
                                pin->DeliverSample(true, frame.pts, frame.pts, true, true,
                                                   frame.data.data(), frame.data.size());
                            }
                        }
                    } else {
                        pin->DeliverSample(key, samplePts, sampleDts, first, last, d, sz);
                    }
                }
            }
            if (!delivered && last) {
                LogMsg(L"AUDIO CALLBACK: no pin for streamIndex=%d, pts=%I64d ms\n",
                       streamIndex, normPts / 10000);
            }
        });

    m_handler.setSubtitleDocumentCallback(
        [this](const CFilterDemuxerHandler::SubtitleStreamInfo& info, long long, long long,
               const uint8_t* data, size_t size) {
            static volatile LONG callbacks = 0;
            ProcessSubtitleDocument(info, data, size, InterlockedIncrement(&callbacks));
        });
    m_handler.setSubtitleControlCallback([this](const auto& streams) {
        auto stale = [&](const auto& sample) {
            const auto current = std::find_if(streams.begin(), streams.end(), [&](const auto& stream) {
                return stream.packetId == sample.info.packetId;
            });
            return current == streams.end() || current->componentTag != sample.info.componentTag ||
                !DsSubtitle::SameControl(current->control, sample.info.control);
        };
        std::erase_if(m_deferredSubtitleSamples, stale);
        std::erase_if(m_scheduledSubtitleSamples, stale);
    });

    m_handler.setSubtitleResourceCallback(
        [this](int streamIndex, int dataType, int subsampleNumber, int lastSubsampleNumber,
               long long pts, long long, const uint8_t* d, size_t sz) {
            static volatile LONG s_subtitleResourceCallbacks = 0;
            LONG callbackNo = InterlockedIncrement(&s_subtitleResourceCallbacks);
            REFERENCE_TIME normPts = (pts >= 0 && m_firstPts >= 0) ? pts - m_firstPts : pts;
            RegisterSubtitleGlyphResource(m_subtitleGlyphCache.get(), streamIndex, d, sz);
            ProcessDeferredSubtitleSamples();
            DumpSubtitleResourceIfEnabled(streamIndex, callbackNo, normPts,
                                          dataType, subsampleNumber, lastSubsampleNumber,
                                          d, sz);
            if (callbackNo <= 20) {
                LogDetail(L"SUBTITLE RESOURCE CALLBACK #%ld: streamIndex=%d, pts=%I64d ms, dataType=%d, subsample=%d/%d, size=%zu\n",
                          callbackNo, streamIndex, normPts / 10000,
                          dataType, subsampleNumber, lastSubsampleNumber, sz);
            }
        });

    m_handler.setDemuxer(m_demuxer);
    m_demuxer.setDemuxerHandler(m_handler);
}

bool CMmtTlvSplitter::IsWaitingForVideoRap() const
{
    return m_waitingForVideoRap.load(std::memory_order_acquire);
}

void CMmtTlvSplitter::NotifyVideoRap(REFERENCE_TIME segmentTime)
{
    bool expected = true;
    if (m_waitingForVideoRap.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        if (segmentTime < 0)
            segmentTime = 0;
        // EDL samples already include the preceding segments' duration.
        // Rebasing each new RAP would rewind queued audio/video to time zero
        // while the subtitle and graph clocks continue on the program timeline.
        m_segmentTimeOffset.store(IsMultiSegment() ? 0 : segmentTime, std::memory_order_release);
        LogMsg(L"MMT/TLV Splitter: segment RAP time offset=%I64d ms\n", segmentTime / 10000);
    }
}

REFERENCE_TIME CMmtTlvSplitter::GetSegmentTimeOffset() const
{
    return m_segmentTimeOffset.load(std::memory_order_acquire);
}

REFERENCE_TIME CMmtTlvSplitter::SubtitleTimingAnchor() const
{
    REFERENCE_TIME anchor = m_currentDts.load(std::memory_order_acquire);
    if (anchor < 0)
        anchor = m_currentPts.load(std::memory_order_acquire);
    if (anchor < 0)
        anchor = 0;
    return anchor;
}

void CMmtTlvSplitter::ClearDeferredSubtitleDocuments()
{
    m_deferredSubtitleSamples.clear();
    m_scheduledSubtitleSamples.clear();
}

REFERENCE_TIME CMmtTlvSplitter::SubtitleProgramTime(REFERENCE_TIME absoluteTime) const
{
    if (IsMultiSegment())
        return absoluteTime - m_origFirstPts - m_editSegments[m_curSegment].start + m_curSegmentBase;
    return absoluteTime - m_firstPts;
}

bool CMmtTlvSplitter::ProcessSubtitleDocument(
    const CFilterDemuxerHandler::SubtitleStreamInfo& info,
    const uint8_t* data, size_t size, LONG callbackNo,
    const SubtitleFileIndex::Record* indexed)
{
    try {
        if (!m_subtitleFileIndex) return true;
        SubtitleFileIndex::Record record;
        if (indexed) record = *indexed;
        else if (!m_subtitleFileIndex->Resolve(m_demuxByteOffset.load(std::memory_order_acquire),
                                              info.packetId, DsSubtitle::Hash(data, size), record)) {
            LogMsg(L"SUBTITLE cannot establish display interval: packetId=0x%04X callback=%ld\n", info.packetId, callbackNo);
            return true;
        }
        if (record.clear) {
            std::erase_if(m_deferredSubtitleSamples, [&](const auto& sample) {
                return sample.info.packetId == info.packetId;
            });
            return true; // earlier ASS intervals were already clipped by the index
        }
        const auto document = DsTtml::Parse(std::string(reinterpret_cast<const char*>(data), size),
                                           DsSubtitle::Synchronized(record.control));
        if (!indexed) {
            TtmlDebugStats stats;
            const auto preview = ExtractTtmlPlainText(document, stats, info.streamIndex, m_subtitleGlyphCache.get());
            DumpSubtitleDataIfEnabled(info.streamIndex, callbackNo, SubtitleProgramTime(record.arrival),
                                      data, size, preview, stats);
        }
        const auto slices = DsTtml::Slices(document);
        struct Delivery { REFERENCE_TIME start; REFERENCE_TIME stop; TtmlTextCue cue; };
        std::vector<Delivery> deliveries;
        bool missingGlyph = false;
        for (const auto& slice : slices) {
            REFERENCE_TIME start = (std::max)(record.start, record.base + static_cast<REFERENCE_TIME>(slice.begin) * 10000);
            start = (std::max)(start, record.arrival);
            REFERENCE_TIME stop = record.stop.value_or(record.arrival);
            if (slice.end) stop = (std::min)(stop, record.base + static_cast<REFERENCE_TIME>(*slice.end) * 10000);
            if (IsMultiSegment()) {
                const auto& segment = m_editSegments[m_curSegment];
                start = (std::max)(start, m_origFirstPts + segment.start);
                stop = (std::min)(stop, m_origFirstPts + segment.end);
            }
            start = ToSegmentTime(SubtitleProgramTime(start), m_segmentStart);
            stop = ToSegmentTime(SubtitleProgramTime(stop), m_segmentStart);
            // A glyph arriving after a clear/end must never resurrect its cue.
            if (indexed) start = (std::max)(start, ToSegmentTime(SubtitleTimingAnchor(), m_segmentStart));
            if (stop <= start || stop <= 0) continue;
            TtmlDebugStats stats;
            TtmlTextCue cue = ExtractTtmlPlainText(slice.document, stats, info.streamIndex, m_subtitleGlyphCache.get());
            missingGlyph |= cue.missingGlyph;
            if (!cue.text.empty()) deliveries.push_back({start, stop, std::move(cue)});
        }
        if (missingGlyph) {
            if (!indexed) {
                DeferredSubtitleSample sample;
                sample.info = info;
                sample.info.control = record.control;
                sample.indexed = record;
                sample.callbackNo = callbackNo;
                sample.data.assign(data, data + size);
                if (m_deferredSubtitleSamples.size() >= 32) m_deferredSubtitleSamples.erase(m_deferredSubtitleSamples.begin());
                m_deferredSubtitleSamples.push_back(std::move(sample));
            }
            return false;
        }
        for (auto& delivery : deliveries) {
            ScheduledSubtitleSample sample;
            sample.info = info;
            sample.info.control = record.control;
            sample.start = delivery.start;
            sample.stop = delivery.stop;
            sample.assEvents = std::move(delivery.cue.assEvents);
            sample.assText = std::move(delivery.cue.assText);
            m_scheduledSubtitleSamples.push_back(std::move(sample));
        }
        std::stable_sort(m_scheduledSubtitleSamples.begin(), m_scheduledSubtitleSamples.end(),
            [](const auto& a, const auto& b) { return a.start < b.start; });
        PumpScheduledSubtitleSamples(ToSegmentTime(SubtitleTimingAnchor(), m_segmentStart));
    } catch (const std::exception& e) {
        LogMsg(L"SUBTITLE rejected document: packetId=0x%04X callback=%ld error=%S\n", info.packetId, callbackNo, e.what());
    }
    return true;
}

void CMmtTlvSplitter::PumpScheduledSubtitleSamples(REFERENCE_TIME currentTime)
{
    auto end = m_scheduledSubtitleSamples.begin();
    constexpr REFERENCE_TIME lead = 200 * 10000LL;
    while (end != m_scheduledSubtitleSamples.end() && end->start <= currentTime + lead) {
        if (end->stop > currentTime)
            DeliverSubtitleCue(end->info.streamIndex, end->info.componentTag, (std::max)(end->start, REFERENCE_TIME{0}),
                               end->stop, end->assEvents, end->assText);
        ++end;
    }
    m_scheduledSubtitleSamples.erase(m_scheduledSubtitleSamples.begin(), end);
}

void CMmtTlvSplitter::ProcessDeferredSubtitleSamples()
{
    // Move the list aside: delivery can invalidate a sample, and waiting ones
    // are returned explicitly rather than mutating a vector during iteration.
    auto samples = std::move(m_deferredSubtitleSamples);
    m_deferredSubtitleSamples.clear();
    for (auto& sample : samples) {
        if (!sample.indexed.stop || SubtitleProgramTime(*sample.indexed.stop) <= SubtitleTimingAnchor()) continue;
        if (!ProcessSubtitleDocument(sample.info, sample.data.data(), sample.data.size(), sample.callbackNo, &sample.indexed))
            m_deferredSubtitleSamples.push_back(std::move(sample));
    }
}

void CMmtTlvSplitter::DeliverSubtitleCue(int streamIndex, int componentTag,
                                         REFERENCE_TIME start, REFERENCE_TIME stop,
                                         const std::vector<std::string>& assEvents,
                                         const std::string& assText)
{
    const MmtsCaptionSettings settings = GetMmtsCaptionSettings();
    if (settings.delayMs != 0) {
        const REFERENCE_TIME offset = static_cast<REFERENCE_TIME>(settings.delayMs) * 10000LL;
        if (stop + offset <= 0)
            return;
        start = (std::max)(static_cast<REFERENCE_TIME>(0), start + offset);
        stop = (std::max)(start + 1, stop + offset);
    }
    // Cue times are segment-relative; the stop position is program time.
    const REFERENCE_TIME stopPosition = PlaybackStopPosition();
    if (stopPosition != _I64_MAX) {
        const REFERENCE_TIME segmentStop = stopPosition - m_segmentStart;
        if (start >= segmentStop)
            return;
        if (stop > segmentStop)
            stop = segmentStop;
    }

    bool delivered = false;
    size_t deliveredSamples = 0;
    int deliveredPinTag = -1;
    auto deliverToPin = [&](CMmtTlvOutputPin* pin) {
        if (!delivered)
            deliveredPinTag = pin->SubtitleComponentTag();
        if (!assEvents.empty()) {
            for (const auto& sampleText : assEvents) {
                pin->DeliverTextSample(start, stop, sampleText.c_str(), sampleText.size());
                ++deliveredSamples;
            }
        } else {
            pin->DeliverTextSample(start, stop, assText.c_str(), assText.size());
            ++deliveredSamples;
        }
        delivered = true;
    };

    // Route by component tag (0x30-0x37 = caption, 0x38-0x3F = superimpose).
    // The stream index is assigned per asset position and the next channel's
    // assets reuse it, so it stops identifying a track once a recording spans a
    // channel change: the cue would land on whichever pin happens to sit at that
    // index. Fall back to the index when no tag is known.
    //
    // With MergeSuperimpose the superimpose has no pin of its own, so send its
    // cues to the caption pin. Both then play out as ASS events on one track,
    // which is what the broadcaster means: cues carry their own start and stop,
    // nothing clears the screen wholesale, and the TTML region keeps a
    // superimpose off the caption's lines.
    const bool hasCaptionPin = std::any_of(m_pins.begin(), m_pins.end(), [](CMmtTlvOutputPin* pin) {
        return pin->IsSubtitle() && IsCaptionComponentTag(pin->SubtitleComponentTag());
    });
    const bool mergeThisCue = settings.mergeSuperimpose &&
        hasCaptionPin && IsSuperimposeComponentTag(componentTag);
    for (auto* pin : m_pins) {
        if (!pin->IsSubtitle())
            continue;
        const bool matched = SubtitleCueMatchesPin(componentTag, streamIndex,
                                                   pin->SubtitleComponentTag(),
                                                   pin->StreamIndex(), mergeThisCue);
        if (matched)
            deliverToPin(pin);
    }

    int fallbackStreamIndex = -1;
    if (!delivered) {
        for (auto* pin : m_pins) {
            if (pin->IsSubtitle()) {
                fallbackStreamIndex = pin->StreamIndex();
                deliverToPin(pin);
                break;
            }
        }
    }

    static volatile LONG s_subtitleDeliverCueLogs = 0;
    LONG deliverLogNo = InterlockedIncrement(&s_subtitleDeliverCueLogs);
    if (deliverLogNo <= 160 || !delivered) {
        LogMsg(L"SUBTITLE DeliverCue #%ld: streamIndex=%d componentTag=%d pinComponentTag=%d start=%I64d ms stop=%I64d ms assEvents=%zu assTextBytes=%zu delivered=%d samples=%zu pins=%zu fallbackStreamIndex=%d\n",
               deliverLogNo,
               streamIndex,
               componentTag,
               deliveredPinTag,
               start / 10000,
               stop / 10000,
               assEvents.size(),
               assText.size(),
               delivered ? 1 : 0,
               deliveredSamples,
               m_pins.size(),
               fallbackStreamIndex);
    }
    if (!delivered) {
        LogMsg(L"SUBTITLE CALLBACK: no pin for streamIndex=%d, start=%I64d ms\n",
               streamIndex, start / 10000);
    }
}

int CMmtTlvSplitter::GetPinCount()
{
    CAutoLock lock(&m_pinLock);
    return static_cast<int>(m_pins.size());
}

CBasePin* CMmtTlvSplitter::GetPin(int n)
{
    CAutoLock lock(&m_pinLock);
    if (n < 0 || n >= static_cast<int>(m_pins.size())) return nullptr;
    return m_pins[n];
}

// ---------------------------------------------------------------------------
// State transitions
// ---------------------------------------------------------------------------
STDMETHODIMP CMmtTlvSplitter::Run(REFERENCE_TIME tStart)
{
    CAutoLock streamLock(&m_streamLock);
    CAutoLock lock(&m_pinLock);
    ReapExitedThread();
    HRESULT hr = CBaseFilter::Run(tStart);
    if (SUCCEEDED(hr))
        StartThread();
    return hr;
}

STDMETHODIMP CMmtTlvSplitter::Pause()
{
    CAutoLock streamLock(&m_streamLock);
    CAutoLock lock(&m_pinLock);
    ReapExitedThread();
    HRESULT hr = CBaseFilter::Pause();
    if (SUCCEEDED(hr) && m_State == State_Paused && !m_hThread)
        StartThread();
    return hr;
}

STDMETHODIMP CMmtTlvSplitter::Stop()
{
    // Never hold m_pinLock across DeliverBeginFlush/StopThread/DeliverEndFlush:
    // downstream pins or the worker thread may acquire m_pinLock concurrently.
    CAutoLock streamLock(&m_streamLock);
    std::vector<CMmtTlvOutputPin*> pins;
    {
        CAutoLock lock(&m_pinLock);
        pins = m_pins;
    }
    for (auto* pin : pins)
        if (pin->IsConnected()) pin->DeliverBeginFlush();
    StopThread();
    for (auto* pin : pins)
        if (pin->IsConnected()) pin->DeliverEndFlush();
    CAutoLock lock(&m_pinLock);
    return CBaseFilter::Stop();
}

// ---------------------------------------------------------------------------
// Thread
// ---------------------------------------------------------------------------
void CMmtTlvSplitter::ReapExitedThread()
{
    if (m_hThread && WaitForSingleObject(m_hThread, 0) == WAIT_OBJECT_0) {
        CloseHandle(m_hThread);
        m_hThread = NULL;
    }
}

void CMmtTlvSplitter::StartThread()
{
    ReapExitedThread();
    if (m_hThread) return;
    ResetEvent(m_hStop);
    m_active = true;
    m_hThread = CreateThread(nullptr, 0, ThreadProc, this, 0, nullptr);
    LogMsg(L"MMT/TLV Splitter: StartThread target=%I64d ms, handle=%p\n",
           m_seekTarget / 10000, m_hThread);
}

void CMmtTlvSplitter::StopThread()
{
    if (!m_hThread) return;
    LogMsg(L"MMT/TLV Splitter: StopThread begin handle=%p\n", m_hThread);
    m_active = false;
    SetEvent(m_hStop);
    // The worker uses this object and its pins. A timeout cannot make either
    // safe to reset or destroy; wait until the flush has released delivery.
    DWORD wait = WaitForSingleObject(m_hThread, INFINITE);
    LogMsg(L"MMT/TLV Splitter: StopThread wait=%lu\n", wait);
    CloseHandle(m_hThread);
    m_hThread = NULL;
    ResetEvent(m_hStop);
}

void CMmtTlvSplitter::SeekTo(REFERENCE_TIME pos, const std::function<void()>& changeStream)
{
    LogMsg(L"MMT/TLV Splitter: SeekTo begin pos=%I64d ms, state=%d, thread=%p\n",
           pos / 10000, m_State, m_hThread);

    // Flush downstream first so blocked Deliver() calls can return
    for (auto* pin : m_pins)
        if (pin->IsConnected()) pin->DeliverBeginFlush();

    m_isSeeking = true;
    StopThread();
    m_isSeeking = false;
    if (changeStream) changeStream();

    for (auto* pin : m_pins)
        if (pin->IsConnected()) pin->DeliverEndFlush();

    for (auto* pin : m_pins)
        pin->ResetForSeek();
    for (const auto& decoder : m_latmPcmDecoders)
        if (decoder)
            decoder->Reset(true);

    m_seekTarget = pos;
    m_currentPts = pos;   // normalised position (0-based)
    m_currentDts = -1;
    ClearDeferredSubtitleDocuments();

    // Keep stream registration intact across seek so video starts faster.
    m_demuxer.resetStreams();
    m_handler.reset();

    if (m_State != State_Stopped)
        StartThread();

    LogMsg(L"MMT/TLV Splitter: SeekTo end pos=%I64d ms, state=%d, thread=%p\n",
           pos / 10000, m_State, m_hThread);
}

DWORD WINAPI CMmtTlvSplitter::ThreadProc(LPVOID pv)
{
    static_cast<CMmtTlvSplitter*>(pv)->DemuxLoop();
    return 0;
}

void CMmtTlvSplitter::DemuxLoop()
{
    constexpr size_t kChunk = 1024 * 1024;

    std::ifstream ifs(m_filename, std::ios::binary);
    if (!ifs.is_open()) {
        LogMsg(L"MMT/TLV Splitter: DemuxLoop failed to open file\n");
        return;
    }

    if (!m_subtitleFileIndex) {
        m_subtitleFileIndex = std::make_unique<SubtitleFileIndex>(m_filename, m_origFirstPts,
            [this] { return !m_active.load() || WaitForSingleObject(m_hStop, 0) == WAIT_OBJECT_0; });
    }
    REFERENCE_TIME seekTarget = m_seekTarget;
    REFERENCE_TIME sourceSeekTarget;
    if (IsMultiSegment()) {
        // Map the program seek target to the source position inside its segment.
        REFERENCE_TIME srcRel = 0;
        m_curSegment = SegmentAtProgram(seekTarget, srcRel);
        m_curSegmentBase = SegmentBase(m_curSegment);
        m_pendingSegmentJump.store(-1, std::memory_order_release);
        sourceSeekTarget = srcRel;
        LogMsg(L"MMT/TLV Splitter: EDL start program=%I64d ms -> seg=%d base=%I64d ms src=%I64d ms\n",
               seekTarget / 10000, m_curSegment, m_curSegmentBase / 10000, sourceSeekTarget / 10000);
    } else {
        sourceSeekTarget = seekTarget + m_virtualStart;
    }
    m_segmentStart = seekTarget;
    m_segmentTimeOffset.store(0, std::memory_order_release);
    ClearDeferredSubtitleDocuments();
    const bool waitForRap = sourceSeekTarget > 0;
    m_waitingForVideoRap.store(waitForRap, std::memory_order_release);
    for (auto* pin : m_pins) {
        if (pin->IsVideo())
            pin->SetWaitForVideoRap(waitForRap);
    }
    // Clear demuxer state for normal play; seek path already called resetStreams()
    if (sourceSeekTarget == 0) {
        m_demuxer.clear();
        m_handler.reset();
    }
    ApplySidecarMapTracks(sourceSeekTarget);

    if (sourceSeekTarget > 0 && m_fileSize > 0) {
        long long mappedOffset = -1;
        // LoadSidecarMap normalizes all point times to source-relative time.
        bool usedMap = FindSidecarMapSeekOffset(sourceSeekTarget, mappedOffset);
        double ratio = 0.0;
        std::streamoff byteOffset = 0;
        if (usedMap) {
            byteOffset = static_cast<std::streamoff>(mappedOffset);
        } else {
            const REFERENCE_TIME sourceDuration = m_sourceDuration > 0 ? m_sourceDuration : (m_duration + m_virtualStart);
            ratio = (sourceDuration > 0)
                ? static_cast<double>(sourceSeekTarget) / sourceDuration
                : 0.0;
            if (ratio > 1.0) ratio = 1.0;
            byteOffset = static_cast<std::streamoff>(ratio * m_fileSize);
        }
        ifs.seekg(byteOffset);
        m_demuxByteOffset.store(static_cast<long long>(byteOffset), std::memory_order_release);
        LogMsg(L"MMT/TLV Splitter: DemuxLoop seek target=%I64d ms source=%I64d ms method=%s ratio=%.6f byte=%I64d/%I64d ok=%d\n",
               seekTarget / 10000,
               sourceSeekTarget / 10000,
               usedMap ? L"mmtsmap" : L"ratio",
               ratio,
               static_cast<long long>(byteOffset),
               static_cast<long long>(m_fileSize),
               ifs.good() ? 1 : 0);
    } else {
        m_demuxByteOffset.store(0, std::memory_order_release);
        LogMsg(L"MMT/TLV Splitter: DemuxLoop start target=%I64d ms byte=0\n",
               seekTarget / 10000);
    }

    // tStart = seekTarget (relative, 0 = start of content).
    // Sample timestamps are also normalised to 0-based (see CreatePins callbacks),
    // so the segment time and sample times share the same [0, m_duration] range.
    for (auto* pin : m_pins)
        pin->DeliverNewSegment(seekTarget, PlaybackStopPosition(), 1.0);

    std::vector<uint8_t> buf;
    buf.reserve(kChunk * 2);
    long long bufferOffset = m_demuxByteOffset.load(std::memory_order_acquire);

    while (m_active) {
        if (WaitForSingleObject(m_hStop, 0) == WAIT_OBJECT_0) break;

        // Keep buffer supplied with data so demuxer never deadlocks on NotEnoughBuffer
        if (buf.size() < 2 * 1024 * 1024) {
            size_t oldSz = buf.size();
            buf.resize(oldSz + kChunk);
            ifs.read(reinterpret_cast<char*>(buf.data() + oldSz), kChunk);
            std::streamsize got = ifs.gcount();
            buf.resize(oldSz + static_cast<size_t>(got));
            if (got == 0 && buf.empty()) break;
        }

        MmtTlv::Common::ReadStream stream(buf);
        while (!stream.isEof()) {
            if (!m_active) break;
            long long currentOffset = bufferOffset + static_cast<long long>(buf.size() - stream.leftBytes());
            m_demuxByteOffset.store(currentOffset, std::memory_order_release);
            auto status = m_demuxer.demux(stream);
            if (status == MmtTlv::DemuxStatus::NotEnoughBuffer) break;
        }

        size_t consumed = buf.size() - stream.leftBytes();
        if (consumed > 0) {
            buf.erase(buf.begin(), buf.begin() + consumed);
            bufferOffset += static_cast<long long>(consumed);
            m_demuxByteOffset.store(bufferOffset, std::memory_order_release);
        } else {
            // Avoid infinite loop at EOF or when a 2MB+ buffer cannot be parsed
            if (ifs.eof() || !ifs.good()) break;
            if (buf.size() >= 2 * 1024 * 1024) {
                size_t skip = 1;
                while (skip < buf.size() && buf[skip] != 0x7F)
                    ++skip;
                LogMsg(L"MMT/TLV Splitter: DemuxLoop resync skipping %zu unparseable bytes at offset=%I64d\n",
                       skip, bufferOffset);
                buf.erase(buf.begin(), buf.begin() + skip);
                bufferOffset += static_cast<long long>(skip);
                m_demuxByteOffset.store(bufferOffset, std::memory_order_release);
            }
        }

        // EDL: video decode time reached the current segment end. Complete
        // this packet batch before jumping, so buffered in-range audio is kept.
        if (IsMultiSegment()) {
            const int jump = m_pendingSegmentJump.exchange(-1, std::memory_order_acq_rel);
            if (jump == -2) {
                LogMsg(L"MMT/TLV Splitter: EDL reached end of last segment\n");
                break; // -> EOS below
            }
            if (jump >= 0 && jump < static_cast<int>(m_editSegments.size())) {
                ClearDeferredSubtitleDocuments();
                m_curSegment = jump;
                m_curSegmentBase = SegmentBase(jump);
                const REFERENCE_TIME srcRel = m_editSegments[jump].start;
                // Query the normalized source-relative RAP map before falling
                // back to a duration-ratio estimate.
                long long mappedOffset = -1;
                std::streamoff byteOffset = 0;
                if (FindSidecarMapSeekOffset(srcRel, mappedOffset)) {
                    byteOffset = static_cast<std::streamoff>(mappedOffset);
                } else if (m_sourceDuration > 0) {
                    byteOffset = static_cast<std::streamoff>(static_cast<double>(srcRel) / m_sourceDuration * m_fileSize);
                }
                ifs.clear();
                ifs.seekg(byteOffset);
                buf.clear();
                bufferOffset = static_cast<long long>(byteOffset);
                m_demuxByteOffset.store(bufferOffset, std::memory_order_release);
                m_demuxer.resetStreams();
                m_handler.reset();
                for (const auto& decoder : m_latmPcmDecoders)
                    if (decoder)
                        decoder->Reset();
                m_waitingForVideoRap.store(true, std::memory_order_release);
                // The worker owns accumulation here. Reset partial AUs and
                // mark the decoder discontinuity without flushing queued
                // samples from the preceding program segment.
                for (auto* pin : m_pins)
                    pin->ResetForSeek();
                LogMsg(L"MMT/TLV Splitter: EDL jump to seg=%d base=%I64d ms src=%I64d ms byte=%I64d\n",
                       jump, m_curSegmentBase / 10000, srcRel / 10000, static_cast<long long>(byteOffset));
            }
        }
    }

    if (!m_isSeeking) {
        ProcessDeferredSubtitleSamples();
        for (auto* pin : m_pins)
            pin->DeliverEOS();
    }

    LogMsg(L"MMT/TLV Splitter: DemuxLoop exit target=%I64d ms, seeking=%d, active=%d\n",
           seekTarget / 10000, m_isSeeking.load() ? 1 : 0, m_active.load() ? 1 : 0);
}

// ---------------------------------------------------------------------------
// IMediaSeeking
// ---------------------------------------------------------------------------
STDMETHODIMP CMmtTlvSplitter::GetCapabilities(DWORD* pCaps)
{
    if (!pCaps) return E_POINTER;
    *pCaps = AM_SEEKING_CanSeekAbsolute
           | AM_SEEKING_CanSeekForwards
           | AM_SEEKING_CanSeekBackwards
           | AM_SEEKING_CanGetDuration
           | AM_SEEKING_CanGetCurrentPos
           | AM_SEEKING_CanGetStopPos;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::CheckCapabilities(DWORD* pCaps)
{
    if (!pCaps) return E_POINTER;
    DWORD caps;
    GetCapabilities(&caps);
    DWORD have = *pCaps & caps;
    if (have == 0)       return E_FAIL;
    if (have != *pCaps)  return S_FALSE;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::IsFormatSupported(const GUID* pFormat)
{
    if (!pFormat) return E_POINTER;
    return (*pFormat == TIME_FORMAT_MEDIA_TIME) ? S_OK : S_FALSE;
}

STDMETHODIMP CMmtTlvSplitter::QueryPreferredFormat(GUID* pFormat)
{
    if (!pFormat) return E_POINTER;
    *pFormat = TIME_FORMAT_MEDIA_TIME;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::GetTimeFormat(GUID* pFormat)
{
    if (!pFormat) return E_POINTER;
    *pFormat = TIME_FORMAT_MEDIA_TIME;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::IsUsingTimeFormat(const GUID* pFormat)
{
    if (!pFormat) return E_POINTER;
    return (*pFormat == TIME_FORMAT_MEDIA_TIME) ? S_OK : S_FALSE;
}

STDMETHODIMP CMmtTlvSplitter::SetTimeFormat(const GUID* pFormat)
{
    if (!pFormat) return E_POINTER;
    return (*pFormat == TIME_FORMAT_MEDIA_TIME) ? S_OK : E_INVALIDARG;
}

STDMETHODIMP CMmtTlvSplitter::GetDuration(LONGLONG* pDuration)
{
    if (!pDuration) return E_POINTER;
    *pDuration = m_duration;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::GetStopPosition(LONGLONG* pStop)
{
    if (!pStop) return E_POINTER;
    *pStop = (m_stopPos == _I64_MAX) ? m_duration : m_stopPos;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::GetCurrentPosition(LONGLONG* pCurrent)
{
    if (!pCurrent) return E_POINTER;
    // m_currentPts is already normalised (0-based) by CreatePins callback.
    *pCurrent = m_currentPts.load(std::memory_order_relaxed);
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::ConvertTimeFormat(LONGLONG* pTarget,
    const GUID* pTargetFormat, LONGLONG Source, const GUID* pSourceFormat)
{
    if (!pTarget) return E_POINTER;
    const GUID& src = pSourceFormat ? *pSourceFormat : TIME_FORMAT_MEDIA_TIME;
    const GUID& dst = pTargetFormat ? *pTargetFormat : TIME_FORMAT_MEDIA_TIME;
    if (src != TIME_FORMAT_MEDIA_TIME || dst != TIME_FORMAT_MEDIA_TIME)
        return E_INVALIDARG;
    *pTarget = Source;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::SetPositions(
    LONGLONG* pCurrent, DWORD dwCurrentFlags,
    LONGLONG* pStop,    DWORD dwStopFlags)
{
    CAutoLock streamLock(&m_streamLock);
    ReapExitedThread();
    REFERENCE_TIME curBefore = m_currentPts.load(std::memory_order_relaxed);
    LogMsg(L"MMT/TLV Splitter: SetPositions in current=%s %I64d ms flags=0x%08X(%s), stop=%s %I64d ms flags=0x%08X(%s), curBefore=%I64d ms, duration=%I64d ms, thread=%p\n",
           pCurrent ? L"yes" : L"no",
           pCurrent ? (*pCurrent / 10000) : 0,
           dwCurrentFlags,
           PositioningName(dwCurrentFlags),
           pStop ? L"yes" : L"no",
           pStop ? (*pStop / 10000) : 0,
           dwStopFlags,
           PositioningName(dwStopFlags),
           curBefore / 10000,
           m_duration / 10000,
           m_hThread);

    auto addTime = [](REFERENCE_TIME base, REFERENCE_TIME delta) -> REFERENCE_TIME {
        if (delta > 0 && base > LLONG_MAX - delta) return LLONG_MAX;
        if (delta < 0 && base < LLONG_MIN - delta) return LLONG_MIN;
        return base + delta;
    };
    const bool changeCurrent = pCurrent &&
        (dwCurrentFlags & AM_SEEKING_PositioningBitsMask) != AM_SEEKING_NoPositioning;
    REFERENCE_TIME pos = curBefore;
    if (changeCurrent) {
        pos = *pCurrent;
        switch (dwCurrentFlags & AM_SEEKING_PositioningBitsMask) {
        case AM_SEEKING_RelativePositioning:
        case AM_SEEKING_IncrementalPositioning:
            pos = addTime(curBefore, *pCurrent);
            break;
        default:
            break;
        }
        if (pos < 0) pos = 0;
        if (m_duration > 0 && pos > m_duration) pos = m_duration;
    }

    if (pStop && (dwStopFlags & AM_SEEKING_PositioningBitsMask) != AM_SEEKING_NoPositioning) {
        REFERENCE_TIME s = *pStop;
        switch (dwStopFlags & AM_SEEKING_PositioningBitsMask) {
        case AM_SEEKING_RelativePositioning:
            s = addTime((m_stopPos == _I64_MAX) ? m_duration : m_stopPos.load(), *pStop);
            break;
        case AM_SEEKING_IncrementalPositioning:
            s = addTime(pos, *pStop);
            break;
        default:
            break;
        }
        if (s < 0) s = 0;
        if (m_duration > 0 && s > m_duration) s = m_duration;
        if (s > 0) m_stopPos = s;  // ignore stop=0 (MPC-BE sets this when duration is unknown)
        *pStop = (m_stopPos == _I64_MAX) ? m_duration : m_stopPos;
    }

    if (changeCurrent) {
        LogMsg(L"MMT/TLV Splitter: SetPositions resolved current=%I64d ms\n", pos / 10000);
        const bool sameSeekTarget = llabs(pos - m_seekTarget) < 10000;
        const bool alreadyReportedAtTarget = llabs(pos - curBefore) < 10000;
        if (m_hThread && sameSeekTarget && alreadyReportedAtTarget) {
            LogMsg(L"MMT/TLV Splitter: SetPositions duplicate target ignored current=%I64d ms\n",
                   pos / 10000);
            *pCurrent = pos;
            LogMsg(L"MMT/TLV Splitter: SetPositions out current=%I64d ms, stop=%I64d ms, target=%I64d ms\n",
                   m_currentPts.load(std::memory_order_relaxed) / 10000,
                   ((m_stopPos == _I64_MAX) ? m_duration : m_stopPos) / 10000,
                   m_seekTarget / 10000);
            return S_OK;
        }
        if (m_hThread) {
            SeekTo(pos);
        } else {
            m_seekTarget = pos;
            m_currentPts = pos;
            m_currentDts = -1;
        }
        *pCurrent = pos;
    }

    LogMsg(L"MMT/TLV Splitter: SetPositions out current=%I64d ms, stop=%I64d ms, target=%I64d ms\n",
           m_currentPts.load(std::memory_order_relaxed) / 10000,
           ((m_stopPos == _I64_MAX) ? m_duration : m_stopPos) / 10000,
           m_seekTarget / 10000);
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::GetPositions(LONGLONG* pCurrent, LONGLONG* pStop)
{
    if (pCurrent) GetCurrentPosition(pCurrent);
    if (pStop)    GetStopPosition(pStop);
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::GetAvailable(LONGLONG* pEarliest, LONGLONG* pLatest)
{
    if (pEarliest) *pEarliest = 0;
    if (pLatest)   *pLatest   = m_duration;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::SetRate(double dRate)
{
    if (!std::isfinite(dRate) || dRate <= 0.0) return E_INVALIDARG;
    // Samples and segments currently use normal-speed timestamps. Do not
    // acknowledge a rate that the running downstream segment cannot honor.
    return dRate == 1.0 ? S_OK : E_NOTIMPL;
}

STDMETHODIMP CMmtTlvSplitter::GetRate(double* pdRate)
{
    if (!pdRate) return E_POINTER;
    *pdRate = 1.0;
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::GetPreroll(LONGLONG* pllPreroll)
{
    if (!pllPreroll) return E_POINTER;
    *pllPreroll = 0;
    return S_OK;
}

// ---------------------------------------------------------------------------
// IAMStreamSelect
// ---------------------------------------------------------------------------
// The enumeration is video assets first (group 0), then audio assets (group 1).
// Only one video pin exists - a second one would make the graph builder attach
// a second renderer - so switching video means re-pointing that pin at another
// hev1 asset, which is how a player switches video streams anyway.
STDMETHODIMP CMmtTlvSplitter::Count(DWORD* pcStreams)
{
    if (!pcStreams) return E_POINTER;
    auto videoStreams = m_handler.getVideoStreams();
    auto streams = m_handler.getAudioStreams();
    *pcStreams = static_cast<DWORD>(videoStreams.size() + streams.size());
    LogMsg(L"MMT/TLV StreamSelect: Count=%lu (video=%zu, audio=%zu), selectedVideoStreamIndex=%d, selectedStreamIndex=%d\n",
           *pcStreams, videoStreams.size(), streams.size(),
           m_handler.getSelectedVideoStreamIndex(),
           m_handler.getSelectedAudioStreamIndex());
    for (size_t i = 0; i < videoStreams.size(); ++i) {
        const auto& info = videoStreams[i];
        LogDetail(L"MMT/TLV StreamSelect: Count video[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d, %dx%d\n",
               i, info.streamIndex, info.packetId, info.componentTag, info.width, info.height);
    }
    for (size_t i = 0; i < streams.size(); ++i) {
        const auto& info = streams[i];
        LogDetail(L"MMT/TLV StreamSelect: Count stream[%zu]: streamIndex=%d, packetId=0x%04X, componentTag=%d, samplingRate=%u, format=%s, channels=%u\n",
               i, info.streamIndex, info.packetId, info.componentTag, info.samplingRate,
               info.latm ? L"LATM" : L"ADTS", info.channels);
    }
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::Info(long lIndex, AM_MEDIA_TYPE** ppmt, DWORD* pdwFlags,
    LCID* plcid, DWORD* pdwGroup, LPWSTR* ppszName, IUnknown** ppObject, IUnknown** ppUnk)
{
    auto videoStreams = m_handler.getVideoStreams();
    if (lIndex >= 0 && static_cast<size_t>(lIndex) < videoStreams.size()) {
        const size_t listIndex = static_cast<size_t>(lIndex);
        const auto& video = videoStreams[listIndex];
        if (ppmt) *ppmt = nullptr;
        if (pdwFlags) {
            *pdwFlags = AMSTREAMSELECTINFO_EXCLUSIVE;
            if (m_handler.isSelectedVideoStream(listIndex))
                *pdwFlags |= AMSTREAMSELECTINFO_ENABLED;
        }
        if (plcid) *plcid = 0;
        if (pdwGroup) *pdwGroup = 0;
        if (ppszName) {
            WCHAR buf[256];
            if (video.width > 0 && video.height > 0) {
                StringCchPrintfW(buf, ARRAYSIZE(buf),
                                 L"Video %ld %dx%d (stream %d, component %d)",
                                 lIndex + 1, video.width, video.height,
                                 video.streamIndex, video.componentTag);
            } else {
                StringCchPrintfW(buf, ARRAYSIZE(buf),
                                 L"Video %ld (stream %d, component %d)",
                                 lIndex + 1, video.streamIndex, video.componentTag);
            }
            const size_t chars = wcslen(buf) + 1;
            *ppszName = static_cast<LPWSTR>(CoTaskMemAlloc(chars * sizeof(WCHAR)));
            if (!*ppszName)
                return E_OUTOFMEMORY;
            StringCchCopyW(*ppszName, chars, buf);
        }
        if (ppObject) *ppObject = nullptr;
        if (ppUnk) *ppUnk = nullptr;
        LogMsg(L"MMT/TLV StreamSelect: Info index=%ld, video streamIndex=%d, flags=0x%08X, group=0\n",
               lIndex, video.streamIndex, pdwFlags ? *pdwFlags : 0);
        return S_OK;
    }

    auto streams = m_handler.getAudioStreams();
    const long audioIndex = lIndex - static_cast<long>(videoStreams.size());
    if (audioIndex < 0 || static_cast<size_t>(audioIndex) >= streams.size())
        return E_INVALIDARG;
    lIndex = audioIndex;

    const auto& info = streams[static_cast<size_t>(lIndex)];
    if (ppmt) *ppmt = nullptr;
    if (pdwFlags) {
        *pdwFlags = AMSTREAMSELECTINFO_EXCLUSIVE;
        if (m_handler.isSelectedAudioStream(static_cast<size_t>(lIndex)))
            *pdwFlags |= AMSTREAMSELECTINFO_ENABLED;
    }
    if (plcid) *plcid = 0;
    if (pdwGroup) *pdwGroup = 1;
    if (ppszName) {
        const bool pcmOutput = ShouldDecodeLatmToPcm(info.latm, info.channels);
        const std::wstring sourceLabel = AudioTimelineLabel(info);
        const std::wstring languagePrefix = AudioLanguagePrefix(info);
        WCHAR buf[256];
        StringCchPrintfW(buf, ARRAYSIZE(buf),
                         L"Audio %ld %s%s%s (stream %d, component %d)",
                         lIndex + 1, languagePrefix.c_str(), sourceLabel.c_str(),
                         pcmOutput ? L" -> PCM 2.0" : L"",
                         info.streamIndex, info.componentTag);
        const size_t chars = wcslen(buf) + 1;
        *ppszName = static_cast<LPWSTR>(CoTaskMemAlloc(chars * sizeof(WCHAR)));
        if (*ppszName)
            StringCchCopyW(*ppszName, chars, buf);
        if (!*ppszName)
            return E_OUTOFMEMORY;
    }
    if (ppObject) *ppObject = nullptr;
    if (ppUnk) *ppUnk = nullptr;
    LogMsg(L"MMT/TLV StreamSelect: Info index=%ld, streamIndex=%d, flags=0x%08X, group=1\n",
           lIndex,
           info.streamIndex,
           pdwFlags ? *pdwFlags : 0);
    return S_OK;
}

STDMETHODIMP CMmtTlvSplitter::Enable(long lIndex, DWORD dwFlags)
{
    CAutoLock streamLock(&m_streamLock);
    ReapExitedThread();
    if ((dwFlags & AMSTREAMSELECTENABLE_ENABLE) == 0)
        return S_OK;

    const auto videos = m_handler.getVideoStreams();
    const bool video = lIndex >= 0 && static_cast<size_t>(lIndex) < videos.size();
    const long audioIndex = lIndex - static_cast<long>(videos.size());
    if (!video && (audioIndex < 0 || static_cast<size_t>(audioIndex) >= m_handler.getAudioStreams().size()))
        return E_INVALIDARG;

    // Flush every connected branch, join the demux worker, and only then
    // change the selection/accumulators. A downstream flush does not stop
    // the producer from assembling another access unit.
    bool ok = false;
    SeekTo(m_currentPts.load(std::memory_order_acquire), [&] {
        if (video) {
            ok = m_handler.selectVideoStreamByListIndex(static_cast<size_t>(lIndex));
            const auto streams = m_handler.getVideoStreams();
            if (ok && static_cast<size_t>(lIndex) < streams.size()) {
                m_hevcExtradata.clear();
                m_refreshHevcExtradata = true;
                m_hevcRefreshAccum.clear();
                const auto& selected = streams[static_cast<size_t>(lIndex)];
                for (auto* pin : m_pins) {
                    if (!pin->IsVideo()) continue;
                    pin->SetHevcExtradata({});
                    if (selected.width > 0 && selected.height > 0) {
                        m_videoWidth = selected.width;
                        m_videoHeight = selected.height;
                        pin->SetVideoInfo(selected.width, selected.height,
                            selected.frameRateNumerator, selected.frameRateDenominator, selected.aspectX, selected.aspectY);
                    }
                }
            }
        } else {
            ok = m_handler.selectAudioStreamByListIndex(static_cast<size_t>(audioIndex));
        }
    });
    LogMsg(L"MMT/TLV StreamSelect: Enable index=%ld flags=0x%08X ok=%d\n", lIndex, dwFlags, ok ? 1 : 0);
    return ok ? S_OK : E_INVALIDARG;
}
