#include "DesktopEngine.h"
#include "../common/Config.h"
#include "../common/ResourceIds.h"
#include "../common/SecurityHelper.h"
#include "../common/WallpaperActions.h"

#include <mfapi.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <windows.h>
#include <atomic>
#include <thread>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace {

constexpr UINT_PTR kTimerOcclusion        = 1;
constexpr UINT_PTR kTimerDisplayDebounce  = 2;
constexpr UINT     kTrayId           = 1001;
constexpr UINT     kCmdOpenUi        = 2001;
constexpr UINT     kCmdTogglePause   = 2002;
constexpr UINT     kCmdNextTrack     = 2003;
constexpr UINT     kCmdToggleSync    = 2004;
constexpr UINT     kCmdExitEngine    = 2005;
constexpr UINT     kCmdToggleIcons   = 2006;
constexpr UINT     kCmdTogglePomo    = 2007;

Pryslo::DesktopEngineManager* g_mgr = nullptr;
UINT g_msgTaskbarCreated = 0;
HPOWERNOTIFY g_powDisplay = nullptr;
HPOWERNOTIFY g_powSaver = nullptr;
NOTIFYICONDATAW g_nid{};
bool g_trayAdded = false;
HANDLE g_lockFallbackCancelEvent = nullptr;
std::atomic<bool> g_lockFallbackActive{ false };
std::thread g_lockFallbackThread;
HANDLE g_hDesktopMutex = nullptr;
std::atomic<bool> g_selfRestarting{ false };

void WriteManualStopFlag()
{
    HANDLE hFile = Pryslo::OpenSafeNoReparse(
        Pryslo::kDesktopManualStopFlag,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL);
    if (hFile != INVALID_HANDLE_VALUE) {
        static const char kMarker[] = "stopped\n";
        DWORD written = 0;
        WriteFile(hFile, kMarker, sizeof(kMarker) - 1, &written, nullptr);
        CloseHandle(hFile);
    }
}

void ClearManualStopFlag()
{
    DWORD attr = GetFileAttributesW(Pryslo::kDesktopManualStopFlag);
    if (attr != INVALID_FILE_ATTRIBUTES && !Pryslo::IsReparsePointAttributes(attr)) {
        DeleteFileW(Pryslo::kDesktopManualStopFlag);
    }
}

LONG WINAPI DesktopUnhandledExceptionFilter(EXCEPTION_POINTERS* ep)
{
    DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
    wchar_t buf[128]{};
    wsprintfW(buf, L"Unhandled exception 0x%08X in Pryslo.Desktop -> self-restarting.", code);
    Pryslo::LogToFile(Pryslo::kDesktopLogPath, L"Desktop", buf);
    Pryslo::RequestDesktopSelfRestart();
    return EXCEPTION_EXECUTE_HANDLER;
}

void CancelLockAppFallback()
{
    if (g_lockFallbackCancelEvent) {
        SetEvent(g_lockFallbackCancelEvent);
    }
}

void JoinLockAppFallback()
{
    CancelLockAppFallback();
    if (g_lockFallbackThread.joinable()) {
        g_lockFallbackThread.join();
    }
}

// Portable / non-admin fallback: when PrysloService isn't running, try same-session LockApp attach on lock/resume
void TriggerLockAppFallbackIfNoService()
{
    if (HANDLE hSvc = OpenEventW(SYNCHRONIZE, FALSE, Pryslo::kServiceActiveEvent)) {
        CloseHandle(hSvc);
        return; // System service handles LockApp cleanly
    }

    auto cfg = Pryslo::LoadConfig();
    if (!cfg.lock.enabled) return;

    if (g_lockFallbackActive.exchange(true)) return;
    if (g_lockFallbackThread.joinable()) {
        g_lockFallbackThread.join();
    }
    if (g_lockFallbackCancelEvent) ResetEvent(g_lockFallbackCancelEvent);

    g_lockFallbackThread = std::thread([]() {
        DWORD mySid = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &mySid);

        if (GetFileAttributesW(Pryslo::kPayloadStaged) == INVALID_FILE_ATTRIBUTES) {
            Pryslo::StagePayloadDll();
        }
        std::wstring dllPath = (GetFileAttributesW(Pryslo::kPayloadStaged) != INVALID_FILE_ATTRIBUTES)
            ? std::wstring(Pryslo::kPayloadStaged)
            : Pryslo::GetSiblingPath(Pryslo::kPayloadDllName);

        bool loggedDenied = false;
        ULONGLONG start = GetTickCount64();
        while ((GetTickCount64() - start) < 45000ULL) {
            if (g_lockFallbackCancelEvent &&
                WaitForSingleObject(g_lockFallbackCancelEvent, 0) == WAIT_OBJECT_0)
            {
                break;
            }
            if (HANDLE hSvc = OpenEventW(SYNCHRONIZE, FALSE, Pryslo::kServiceActiveEvent)) {
                CloseHandle(hSvc);
                break; // Service came up
            }

            for (auto const& m : Pryslo::FindAllProcessesByName(L"LockApp.exe", mySid)) {
                if (Pryslo::IsModuleLoadedInProcess(m.pid, Pryslo::kPayloadDllName)) {
                    g_lockFallbackActive.store(false);
                    return;
                }
                if (!Pryslo::IsModuleLoadedInProcess(m.pid, L"kernel32.dll")) {
                    continue;
                }
                auto act = Pryslo::GetProcessActivityState(m.pid);
                if (act == Pryslo::ProcessActivityState::AllSuspended ||
                    act == Pryslo::ProcessActivityState::NotFound)
                {
                    continue;
                }
                DWORD winErr = 0;
                if (Pryslo::InjectDllIntoProcess(m.pid, dllPath, &winErr)) {
                    Pryslo::LogToFile(Pryslo::kDesktopLogPath, L"Desktop", L"Fallback attach succeeded on LockApp.exe.");
                    g_lockFallbackActive.store(false);
                    return;
                }
                if (winErr == ERROR_ACCESS_DENIED && !loggedDenied) {
                    loggedDenied = true;
                    Pryslo::LogToFile(Pryslo::kDesktopLogPath, L"Desktop",
                        L"LockApp fallback attach requires PrysloService (ACCESS_DENIED).");
                    g_lockFallbackActive.store(false);
                    return;
                }
            }

            if (g_lockFallbackCancelEvent) {
                if (WaitForSingleObject(g_lockFallbackCancelEvent, 100) == WAIT_OBJECT_0) break;
            } else {
                Sleep(100);
            }
        }
        g_lockFallbackActive.store(false);
    });
}

void AddTrayIcon(HWND hwnd, HINSTANCE hInst)
{
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = kTrayId;
    // Remove any orphaned icon left over from an abnormal termination first
    Shell_NotifyIconW(NIM_DELETE, &g_nid);

    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = Pryslo::WM_PRYSLO_TRAY_ICON;
    g_nid.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_PRYSLO_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!g_nid.hIcon) {
        g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    wcscpy_s(g_nid.szTip, L"Pryslo Live Wallpaper");
    g_trayAdded = (Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE);
    if (g_trayAdded) {
        g_nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    }
}

void RemoveTrayIcon()
{
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_trayAdded = false;
    }
}

void OpenStudioUi()
{
    Pryslo::LaunchSiblingDetached(Pryslo::kUiExeName, L"", true);
}

void ShowTrayMenu(HWND hwnd)
{
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    auto cfg = Pryslo::LoadConfig();
    bool paused = g_mgr ? g_mgr->IsManualPaused() : false;

    AppendMenuW(menu, MF_STRING, kCmdOpenUi, L"Open Pryslo Studio");
    SetMenuDefaultItem(menu, kCmdOpenUi, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdTogglePause, paused ? L"Resume Desktop Wallpaper" : L"Pause Desktop Wallpaper");
    AppendMenuW(menu, MF_STRING, kCmdNextTrack, L"Next Playlist Video");
    AppendMenuW(menu, MF_STRING | (cfg.desktopExtra.syncWithLock ? MF_CHECKED : 0), kCmdToggleSync, L"Sync Desktop with Lock");
    AppendMenuW(menu, MF_STRING | ((g_mgr && g_mgr->AreIconsHidden()) ? MF_CHECKED : 0), kCmdToggleIcons, L"Hide Desktop Icons");
    if (cfg.desktopExtra.pomodoroEnabled) {
        AppendMenuW(menu, MF_STRING, kCmdTogglePomo, L"Pause / Resume Focus Timer");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExitEngine, L"Exit Desktop Engine");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == g_msgTaskbarCreated && g_msgTaskbarCreated != 0) {
        AddTrayIcon(hwnd, GetModuleHandleW(nullptr));
        if (g_mgr) g_mgr->OnDisplayChanged();
        return 0;
    }

    switch (msg) {
    case Pryslo::WM_PRYSLO_RELOAD:
        if (g_mgr) g_mgr->ReloadConfig();
        return 0;
    case Pryslo::WM_PRYSLO_PAUSE_TOGGLE:
        if (g_mgr) g_mgr->ToggleManualPause();
        return 0;
    case Pryslo::WM_PRYSLO_TOGGLE_ICONS:
        if (g_mgr) g_mgr->ToggleDesktopIcons();
        return 0;
    case Pryslo::WM_PRYSLO_TOGGLE_POMODORO:
        if (g_mgr) g_mgr->TogglePomodoro();
        return 0;
    case Pryslo::WM_PRYSLO_NEXT_TRACK:
        if (g_mgr) g_mgr->NextPlaylistTrack();
        return 0;
    case Pryslo::WM_PRYSLO_REBUILD:
        if (g_mgr) g_mgr->OnDisplayChanged();
        return 0;
    case Pryslo::WM_PRYSLO_QUIT:
        WriteManualStopFlag();
        PostQuitMessage(0);
        return 0;
    case Pryslo::WM_PRYSLO_TRAY_ICON: {
        UINT ev = LOWORD(lParam);
        if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK || ev == NIN_SELECT || ev == NIN_KEYSELECT) {
            OpenStudioUi();
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            ShowTrayMenu(hwnd);
        }
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kCmdOpenUi:
            OpenStudioUi();
            return 0;
        case kCmdTogglePause:
            if (g_mgr) g_mgr->ToggleManualPause();
            return 0;
        case kCmdNextTrack:
            if (g_mgr) g_mgr->NextPlaylistTrack();
            return 0;
        case kCmdToggleSync: {
            auto cfg = Pryslo::LoadConfig();
            cfg.desktopExtra.syncWithLock = !cfg.desktopExtra.syncWithLock;
            Pryslo::SaveConfig(cfg);
            if (g_mgr) g_mgr->ReloadConfig();
            return 0;
        }
        case kCmdToggleIcons:
            if (g_mgr) g_mgr->ToggleDesktopIcons();
            return 0;
        case kCmdTogglePomo:
            if (g_mgr) g_mgr->TogglePomodoro();
            return 0;
        case kCmdExitEngine:
            WriteManualStopFlag();
            PostQuitMessage(0);
            return 0;
        }
        break;
    case WM_DISPLAYCHANGE:
        // Debounce rapid multi-monitor hotplug/resolution storms until display topology settles
        SetTimer(hwnd, kTimerDisplayDebounce, 350, nullptr);
        return 0;
    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETDESKWALLPAPER && g_mgr) {
            g_mgr->OnWallpaperSettingChanged();
        }
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK) {
            if (g_mgr) g_mgr->OnSessionLockChanged(true);
            TriggerLockAppFallbackIfNoService();
        } else if (wParam == WTS_SESSION_UNLOCK) {
            CancelLockAppFallback();
            if (g_mgr) g_mgr->OnSessionLockChanged(false);
        } else if (g_mgr) {
            if (wParam == WTS_REMOTE_CONNECT) g_mgr->OnRemoteSessionChanged(true);
            else if (wParam == WTS_REMOTE_DISCONNECT) g_mgr->OnRemoteSessionChanged(false);
        }
        return 0;
    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            if (g_mgr) g_mgr->OnDisplayChanged();
            TriggerLockAppFallbackIfNoService();
            return TRUE;
        }
        if (wParam == PBT_POWERSETTINGCHANGE && lParam) {
            auto* ps = reinterpret_cast<POWERBROADCAST_SETTING*>(lParam);
            if (IsEqualGUID(ps->PowerSetting, GUID_CONSOLE_DISPLAY_STATE) && ps->DataLength >= sizeof(DWORD)) {
                DWORD state = *reinterpret_cast<DWORD*>(ps->Data);
                if (g_mgr) g_mgr->OnDisplayPowerChanged(state != 0);
            } else if (IsEqualGUID(ps->PowerSetting, GUID_POWER_SAVING_STATUS)) {
                if (g_mgr) g_mgr->EvaluatePauseAndOcclusion();
            }
        }
        return TRUE;
    case WM_TIMER:
        if (wParam == kTimerDisplayDebounce) {
            KillTimer(hwnd, kTimerDisplayDebounce);
            if (g_mgr) g_mgr->OnDisplayChanged();
            return 0;
        }
        if (wParam == kTimerOcclusion && g_mgr) {
            g_mgr->EvaluatePauseAndOcclusion();
            if (g_trayAdded) {
                const wchar_t* tip = g_mgr->IsManualPaused()
                    ? L"Pryslo · Paused (Manual)"
                    : L"Pryslo · Live Wallpaper Active";
                if (wcscmp(g_nid.szTip, tip) != 0) {
                    wcscpy_s(g_nid.szTip, tip);
                    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
                }
            }
        }
        return 0;
    case WM_DESTROY:
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

namespace Pryslo {

void RequestDesktopSelfRestart()
{
    if (g_selfRestarting.exchange(true)) {
        TerminateProcess(GetCurrentProcess(), 1);
        return;
    }
    LogToFile(kDesktopLogPath, L"Desktop", L"RequestDesktopSelfRestart: releasing mutex and relaunching Pryslo.Desktop.exe --wait-restart");
    if (g_hDesktopMutex) {
        CloseHandle(g_hDesktopMutex);
        g_hDesktopMutex = nullptr;
    }
    LaunchSiblingDetached(kDesktopExeName, L"--wait-restart");
    TerminateProcess(GetCurrentProcess(), 1);
}

} // namespace Pryslo

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetUnhandledExceptionFilter(DesktopUnhandledExceptionFilter);
    Pryslo::EnsurePrysloDirectories();

    bool waitRestart = (lpCmdLine && wcsstr(lpCmdLine, L"--wait-restart") != nullptr);
    HANDLE hMutex = nullptr;
    for (int attempt = 0; attempt < (waitRestart ? 35 : 1); ++attempt) {
        hMutex = CreateMutexW(nullptr, TRUE, Pryslo::kDesktopMutex);
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            break;
        }
        if (hMutex) {
            CloseHandle(hMutex);
            hMutex = nullptr;
        }
        if (waitRestart) {
            Sleep(100);
        }
    }
    if (!hMutex) {
        // Tell existing instance to reload config cleanly
        HWND existing = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (existing) PostMessageW(existing, Pryslo::WM_PRYSLO_RELOAD, 0, 0);
        return 0;
    }
    g_hDesktopMutex = hMutex;
    ClearManualStopFlag();

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ControlWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = Pryslo::kDesktopMsgClass;
    RegisterClassExW(&wc);

    HWND hMsg = CreateWindowExW(0, Pryslo::kDesktopMsgClass, L"Pryslo Desktop Control",
        WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);

    // Allow unelevated Studio/CLI processes to message an elevated Desktop engine cleanly
    for (UINT m : { Pryslo::WM_PRYSLO_RELOAD, Pryslo::WM_PRYSLO_QUIT,
                    Pryslo::WM_PRYSLO_PAUSE_TOGGLE, Pryslo::WM_PRYSLO_NEXT_TRACK,
                    Pryslo::WM_PRYSLO_REBUILD })
    {
        ChangeWindowMessageFilterEx(hMsg, m, MSGFLT_ALLOW, nullptr);
    }

    AddTrayIcon(hMsg, hInst);
    WTSRegisterSessionNotification(hMsg, NOTIFY_FOR_THIS_SESSION);
    g_lockFallbackCancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_powDisplay = RegisterPowerSettingNotification(hMsg, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    g_powSaver   = RegisterPowerSettingNotification(hMsg, &GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);

    Pryslo::DesktopEngineManager mgr;
    mgr.SetControlWindow(hMsg);
    g_mgr = &mgr;

    // Attach immediately if Progman is ready; otherwise kTimerOcclusion / TaskbarCreated attaches within 250ms
    if (FindWindowW(L"Progman", nullptr) != nullptr) {
        mgr.Start();
    }
    SetTimer(hMsg, kTimerOcclusion, 250, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    JoinLockAppFallback();
    if (g_lockFallbackCancelEvent) {
        CloseHandle(g_lockFallbackCancelEvent);
        g_lockFallbackCancelEvent = nullptr;
    }
    KillTimer(hMsg, kTimerOcclusion);
    KillTimer(hMsg, kTimerDisplayDebounce);
    if (g_powDisplay) UnregisterPowerSettingNotification(g_powDisplay);
    if (g_powSaver) UnregisterPowerSettingNotification(g_powSaver);
    WTSUnRegisterSessionNotification(hMsg);
    RemoveTrayIcon();
    mgr.Stop();
    g_mgr = nullptr;

    MFShutdown();
    CoUninitialize();
    g_hDesktopMutex = nullptr;
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
