// Filter factory registration - uses DirectShow BaseClasses mechanism.
#include <streams.h>
#include <string>
#include "Guids.h"
#include "MmtTlvSplitter.h"

// ---------------------------------------------------------------------------
// Filter registration info
// ---------------------------------------------------------------------------
static const WCHAR kFilterName[] = L"MMT/TLV Splitter";

// File extensions handled by this filter
static const REGPINTYPES kVideoTypes[] = {
    { &MEDIATYPE_Video, &MEDIASUBTYPE_HEVC }
};
static const REGPINTYPES kAudioTypes[] = {
    { &MEDIATYPE_Audio, &MEDIASUBTYPE_RAW_AAC1 },
    { &MEDIATYPE_Audio, &MEDIASUBTYPE_MPEG_LOAS },
    { &MEDIATYPE_Audio, &MEDIASUBTYPE_PCM }
};
static const REGPINTYPES kSubtitleTypes[] = {
    { &MEDIATYPE_Subtitle, &MEDIASUBTYPE_ASS }
};
static const REGFILTERPINS kPins[] = {
    // Video output
    { nullptr, FALSE, TRUE, FALSE, FALSE, &CLSID_NULL, nullptr,
      ARRAYSIZE(kVideoTypes), kVideoTypes },
    // Audio output
    { nullptr, FALSE, TRUE, TRUE, TRUE, &CLSID_NULL, nullptr,
      ARRAYSIZE(kAudioTypes), kAudioTypes },
    // Subtitle output
    { nullptr, FALSE, TRUE, TRUE, TRUE, &CLSID_NULL, nullptr,
      ARRAYSIZE(kSubtitleTypes), kSubtitleTypes },
};

// CLSID_LegacyAmFilterCategory = {083863F1-70DE-11d0-BD40-00A0C911CE86}
static const GUID CLSID_LegacyAmFilter = { 0x083863F1, 0x70DE, 0x11d0,
    { 0xBD, 0x40, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86 } };

static const AMOVIESETUP_FILTER kFilterSetup = {
    &CLSID_MmtTlvSplitter,
    kFilterName,
    MERIT_NORMAL,
    ARRAYSIZE(kPins),
    kPins
};

// ---------------------------------------------------------------------------
// BaseClasses template table - one entry per filter in this DLL
// ---------------------------------------------------------------------------
CFactoryTemplate g_Templates[] = {
    {
        kFilterName,
        &CLSID_MmtTlvSplitter,
        CMmtTlvSplitter::CreateInstance,
        nullptr,
        &kFilterSetup
    }
};
int g_cTemplates = ARRAYSIZE(g_Templates);

// ---------------------------------------------------------------------------
// Register/unregister the supported source extensions so DirectShow picks up
// this filter.  .mmtsedit is an edit decision list for the same-named .mmts.
// ---------------------------------------------------------------------------
static const WCHAR* const kExtensions[] = { L".mmts", L".mmtsedit" };
static const WCHAR kSourceFilterValue[] = L"Source Filter";
// {8b7d1a60-3c4e-4f2a-9b8e-1234567890ab}
static const WCHAR kClsidStr[] = L"{8B7D1A60-3C4E-4F2A-9B8E-1234567890AB}";

static HRESULT RegisterExtension(const WCHAR* extension)
{
    const std::wstring keyPath = std::wstring(L"Media Type\\Extensions\\") + extension;
    HKEY hKey = nullptr;
    LONG r = RegCreateKeyExW(HKEY_CLASSES_ROOT, keyPath.c_str(), 0, nullptr,
                             REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
    r = RegSetValueExW(hKey, kSourceFilterValue, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(kClsidStr),
                       static_cast<DWORD>((wcslen(kClsidStr) + 1) * sizeof(WCHAR)));
    RegCloseKey(hKey);
    return HRESULT_FROM_WIN32(r);
}

static HRESULT UnregisterExtension(const WCHAR* extension)
{
    const std::wstring keyPath = std::wstring(L"Media Type\\Extensions\\") + extension;
    HKEY hKey = nullptr;
    LONG r = RegOpenKeyExW(HKEY_CLASSES_ROOT, keyPath.c_str(), 0,
                          KEY_QUERY_VALUE | KEY_SET_VALUE, &hKey);
    if (r == ERROR_FILE_NOT_FOUND || r == ERROR_PATH_NOT_FOUND) return S_OK;
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);

    // One WCHAR of slack so a value stored without its terminator can still be
    // terminated here; the query size stays at our own, so a longer value comes
    // back as ERROR_MORE_DATA instead.
    WCHAR owner[ARRAYSIZE(kClsidStr) + 1] = {};
    DWORD type = 0, bytes = sizeof(owner) - sizeof(WCHAR);
    r = RegQueryValueExW(hKey, kSourceFilterValue, nullptr, &type,
                         reinterpret_cast<BYTE*>(owner), &bytes);
    // A replacement registration (a different CLSID, a longer value or a
    // non-string type) is not ours. Never remove unrelated values or subkeys,
    // even in our key.
    bool ours = false;
    if (r == ERROR_SUCCESS && type == REG_SZ && bytes >= sizeof(WCHAR) &&
        bytes <= sizeof(owner) - sizeof(WCHAR) && bytes % sizeof(WCHAR) == 0) {
        owner[bytes / sizeof(WCHAR)] = L'\0';
        ours = _wcsicmp(owner, kClsidStr) == 0;
    }
    if (ours) {
        r = RegDeleteValueW(hKey, kSourceFilterValue);
    } else if (r == ERROR_SUCCESS || r == ERROR_MORE_DATA) {
        r = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    // Leave an empty extension key in place rather than race with another
    // component adding values between an emptiness check and key deletion.
    return HRESULT_FROM_WIN32(r);
}

// ---------------------------------------------------------------------------
// Standard DLL exports used by regsvr32
// ---------------------------------------------------------------------------
STDAPI DllRegisterServer()
{
    HRESULT hr = AMovieDllRegisterServer2(TRUE);
    if (FAILED(hr)) return hr;
    size_t registeredCount = 0;
    for (const WCHAR* extension : kExtensions) {
        hr = RegisterExtension(extension);
        if (FAILED(hr)) {
            for (size_t i = 0; i < registeredCount; ++i) {
                UnregisterExtension(kExtensions[i]);
            }
            AMovieDllRegisterServer2(FALSE);
            return hr;
        }
        ++registeredCount;
    }
    return S_OK;
}

STDAPI DllUnregisterServer()
{
    HRESULT firstFailure = S_OK;
    for (const WCHAR* extension : kExtensions) {
        HRESULT hr = UnregisterExtension(extension);
        if (FAILED(hr) && SUCCEEDED(firstFailure)) firstFailure = hr;
    }
    HRESULT hr = AMovieDllRegisterServer2(FALSE);
    return FAILED(firstFailure) ? firstFailure : hr;
}

// Wire Windows DllMain → BaseClasses DllEntryPoint (which sets g_hInst).
extern "C" BOOL WINAPI DllEntryPoint(HINSTANCE hInstance, ULONG ulReason, LPVOID pv);

BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD dwReason, LPVOID pv)
{
    return DllEntryPoint(hInstance, dwReason, pv);
}
