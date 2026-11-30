// Exercise production DLL unregistration with an in-memory registry only.
#include <streams.h>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <cwctype>

struct Key { std::wstring owner; DWORD type = REG_SZ; bool value = true; bool unrelated = true;
             bool terminated = true; };
static std::map<std::wstring, Key> keys;
static LONG openError = ERROR_SUCCESS, queryError = ERROR_SUCCESS, deleteError = ERROR_SUCCESS;
static HRESULT classResult = S_OK;
static int classCalls = 0, closes = 0, checks = 0;
static LONG WINAPI TestOpen(HKEY, LPCWSTR path, DWORD, REGSAM, PHKEY key) {
    if (openError) return openError;
    auto found = keys.find(path);
    if (found == keys.end()) return ERROR_FILE_NOT_FOUND;
    *key = reinterpret_cast<HKEY>(&found->second);
    return ERROR_SUCCESS;
}
static LONG WINAPI TestQuery(HKEY key, LPCWSTR, LPDWORD, LPDWORD type, LPBYTE data, LPDWORD size) {
    if (queryError) return queryError;
    const auto& entry = *reinterpret_cast<Key*>(key);
    if (!entry.value) return ERROR_FILE_NOT_FOUND;
    *type = entry.type;
    DWORD needed = static_cast<DWORD>((entry.owner.size() + (entry.terminated ? 1 : 0)) * sizeof(WCHAR));
    if (*size < needed) return ERROR_MORE_DATA;
    *size = needed;
    memcpy(data, entry.owner.c_str(), needed);
    return ERROR_SUCCESS;
}
static LONG WINAPI TestDelete(HKEY key, LPCWSTR) {
    if (deleteError) return deleteError;
    reinterpret_cast<Key*>(key)->value = false;
    return ERROR_SUCCESS;
}
static LONG WINAPI TestClose(HKEY) { ++closes; return ERROR_SUCCESS; }
static HRESULT TestClassRegistration(BOOL install) { if (!install) ++classCalls; return classResult; }
#define RegOpenKeyExW TestOpen
#define RegQueryValueExW TestQuery
#define RegDeleteValueW TestDelete
#define RegCloseKey TestClose
#define AMovieDllRegisterServer2 TestClassRegistration
#define DllRegisterServer TestRegisterServer
#define DllUnregisterServer TestUnregisterServer
#define DllMain TestDllMain
#include "../src/FilterFactory.cpp"

static void Check(bool result, const char* message) {
    ++checks;
    if (!result) { std::cerr << "FAIL: " << message << '\n'; exit(1); }
}
static std::wstring Path(const wchar_t* ext) { return std::wstring(L"Media Type\\Extensions\\") + ext; }
static void Reset() {
    keys.clear(); openError = queryError = deleteError = ERROR_SUCCESS;
    classResult = S_OK; classCalls = closes = 0;
}
int main() {
    Reset();
    Check(TestUnregisterServer() == S_OK && classCalls == 1, "missing keys are idempotent");
    Reset();
    for (const auto* ext : kExtensions) keys[Path(ext)].owner = kClsidStr;
    Check(TestUnregisterServer() == S_OK, "owned registrations removed");
    for (const auto& entry : keys) Check(!entry.second.value && entry.second.unrelated, "preserve unrelated values/subkeys");
    Check(closes == 2, "close all opened keys");
    Check(TestUnregisterServer() == S_OK, "missing values are idempotent");
    Reset();
    keys[Path(L".mmts")].owner = L"{AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}";
    keys[Path(L".mmtsedit")].owner = std::wstring(200, L'x');
    Check(TestUnregisterServer() == S_OK && keys[Path(L".mmts")].value && keys[Path(L".mmtsedit")].value, "preserve replacement and oversized registrations");
    Reset();
    keys[Path(L".mmts")].owner = kClsidStr;
    keys[Path(L".mmts")].terminated = false; // written by a tool that omitted it
    keys[Path(L".mmtsedit")].owner = kClsidStr;
    Check(TestUnregisterServer() == S_OK && !keys[Path(L".mmts")].value &&
          !keys[Path(L".mmtsedit")].value, "an unterminated CLSID value is still ours");
    Reset();
    auto lower = std::wstring(kClsidStr);
    for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
    keys[Path(L".mmts")].owner = lower;
    keys[Path(L".mmtsedit")].owner = kClsidStr;
    keys[Path(L".mmtsedit")].type = REG_BINARY;
    Check(TestUnregisterServer() == S_OK && !keys[Path(L".mmts")].value && keys[Path(L".mmtsedit")].value, "case-insensitive CLSID, string type required");
    for (int stage = 0; stage != 3; ++stage) {
        Reset();
        for (const auto* ext : kExtensions) keys[Path(ext)].owner = kClsidStr;
        (stage == 0 ? openError : stage == 1 ? queryError : deleteError) = ERROR_ACCESS_DENIED;
        Check(TestUnregisterServer() == E_ACCESSDENIED, "propagate registry failures");
        Check(classCalls == 1, "attempt COM cleanup despite extension errors");
        Check(keys[Path(L".mmts")].value && keys[Path(L".mmtsedit")].value, "failed removal preserves values");
        Check(closes == (stage == 0 ? 0 : 2), "failure paths close handles");
    }
    Reset(); classResult = E_FAIL;
    Check(TestUnregisterServer() == E_FAIL, "propagate COM cleanup failure");
    Reset(); openError = ERROR_ACCESS_DENIED; classResult = E_FAIL;
    Check(TestUnregisterServer() == E_ACCESSDENIED, "preserve first error");
    std::cout << "Registration: " << checks << " checks passed\n";
}
