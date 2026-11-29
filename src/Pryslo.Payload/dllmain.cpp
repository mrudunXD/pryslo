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

    HRESULT hr = pfnInit(
        L"VisualDiagConnection1",
        GetCurrentProcessId(),
        L"",
        dllPath,
        Pryslo::CLSID_PrysloTap,
        nullptr);

    if (SUCCEEDED(hr)) {
        Pryslo::LogToFile(Pryslo::kPayloadLogPath, L"Payload", L"InitializeXamlDiagnosticsEx succeeded.");
    } else {
        wchar_t buf[128]{};
        swprintf_s(buf, L"InitializeXamlDiagnosticsEx failed: 0x%08X", hr);
        Pryslo::LogToFile(Pryslo::kPayloadLogPath, L"Payload", buf);
    }
    return hr;
}

static std::atomic<bool> s_initStarted{ false };
static std::atomic<bool> s_attached{ false };

static DWORD WINAPI InitThreadProc(LPVOID /*param*/)
{
    if (s_initStarted.exchange(true)) {
        return 0;
    }
    for (int i = 0; i < 120; ++i) {
        if (GetModuleHandleW(L"Windows.UI.Xaml.dll") != nullptr) {
            if (SUCCEEDED(InitializePrysloTap())) {
                return 0;
            }
        }
        Sleep(25);
    }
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

        wchar_t exePath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
            if (wcsstr(exePath, L"LockApp.exe") != nullptr) {
                HANDLE hThread = CreateThread(nullptr, 0, InitThreadProc, nullptr, 0, nullptr);
                if (hThread) CloseHandle(hThread);
            }
        }
    }
    return TRUE;
}
