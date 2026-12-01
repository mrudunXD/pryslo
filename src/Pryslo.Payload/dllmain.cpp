#include "VisualTreeWatcher.h"
#include "../common/Config.h"

#include <windows.h>
#include <xamlom.h>
#include <atomic>
#include <cstdio>

HMODULE g_hModule = nullptr;
static std::atomic<ULONG> g_refCount{ 0 };

class TapClassFactory : public winrt::implements<TapClassFactory, IClassFactory>
{
public:
    HRESULT STDMETHODCALLTYPE CreateInstance(
        IUnknown* pUnkOuter,
        REFIID riid,
        void** ppvObject) override
    {
        if (pUnkOuter) {
            return CLASS_E_NOAGGREGATION;
        }
        auto site = winrt::make_self<Pryslo::TapSite>();
        return site->QueryInterface(riid, ppvObject);
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override
    {
        if (fLock) ++g_refCount;
        else --g_refCount;
        return S_OK;
    }
};

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(
    REFCLSID rclsid,
    REFIID riid,
    LPVOID* ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    if (!IsEqualCLSID(rclsid, Pryslo::CLSID_PrysloTap)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    auto factory = winrt::make_self<TapClassFactory>();
    return factory->QueryInterface(riid, ppv);
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow()
{
    return (g_refCount.load() == 0 && winrt::get_module_lock() == 0) ? S_OK : S_FALSE;
}

using PFN_INITIALIZE_XAML_DIAGNOSTICS_EX = decltype(&InitializeXamlDiagnosticsEx);

static bool s_loggedInitErr = false;

static bool IsCurrentProcessLockApp()
{
    wchar_t exePath[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH)) return false;
    const wchar_t* base = wcsrchr(exePath, L'\\');
    if (const wchar_t* slash = wcsrchr(base ? base : exePath, L'/')) base = slash;
    base = base ? (base + 1) : exePath;
    return _wcsicmp(base, L"LockApp.exe") == 0;
}

extern "C" HRESULT WINAPI InitializePrysloTap()
{
    HMODULE hWux = GetModuleHandleW(L"Windows.UI.Xaml.dll");
    if (!hWux) {
        hWux = LoadLibraryW(L"Windows.UI.Xaml.dll");
    }
    if (!hWux) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    auto pfnInit = reinterpret_cast<PFN_INITIALIZE_XAML_DIAGNOSTICS_EX>(
        GetProcAddress(hWux, "InitializeXamlDiagnosticsEx"));
    if (!pfnInit) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    wchar_t dllPath[MAX_PATH]{};
    if (!GetModuleFileNameW(g_hModule, dllPath, MAX_PATH)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    static constexpr const wchar_t* kConnNames[] = {
        L"VisualDiagConnection1",
        L"VisualDiagConnection2",
        L"VisualDiagConnection3",
        L"VisualDiagConnection4"
    };

    HRESULT lastHr = E_FAIL;
    for (const wchar_t* conn : kConnNames) {
        HRESULT hr = pfnInit(
            conn,
            GetCurrentProcessId(),
            L"",
            dllPath,
            Pryslo::CLSID_PrysloTap,
            nullptr);
        if (SUCCEEDED(hr)) {
            Pryslo::LogToFile(Pryslo::kPayloadLogPath, L"Payload", L"InitializeXamlDiagnosticsEx succeeded.");
            return hr;
        }
        lastHr = hr;
        // 0x80070490 (ERROR_NOT_FOUND): UI XAML diagnostics endpoint not yet created -> wait and retry Connection1
        if (hr == static_cast<HRESULT>(0x80070490L)) {
            break;
        }
    }

    if (!s_loggedInitErr) {
        s_loggedInitErr = true;
        wchar_t buf[128]{};
        swprintf_s(buf, L"InitializeXamlDiagnosticsEx waiting/retrying: 0x%08X", lastHr);
        Pryslo::LogToFile(Pryslo::kPayloadLogPath, L"Payload", buf);
    }
    return lastHr;
}

static std::atomic<bool> s_initStarted{ false };
static std::atomic<bool> s_attached{ false };

static DWORD WINAPI InitThreadProc(LPVOID /*param*/)
{
    if (s_initStarted.exchange(true)) {
        return 0;
    }

    // Wait up to ~60s across slow HDDs / cold boots / Defender scans for Windows.UI.Xaml.dll & UI thread readiness
    for (int i = 0; i < 420; ++i) {
        if (GetModuleHandleW(L"Windows.UI.Xaml.dll") != nullptr) {
            if (SUCCEEDED(InitializePrysloTap())) {
                return 0;
            }
        }
        Sleep(i < 120 ? 25 : (i < 240 ? 100 : 250));
    }
    Pryslo::LogToFile(Pryslo::kPayloadLogPath, L"Payload", L"Timed out waiting for XAML Diagnostics endpoint (60s).");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        if (s_attached.exchange(true)) {
            return TRUE;
        }
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);

        if (IsCurrentProcessLockApp()) {
            HANDLE hThread = CreateThread(nullptr, 0, InitThreadProc, nullptr, 0, nullptr);
            if (hThread) CloseHandle(hThread);
        }
    }
    return TRUE;
}
