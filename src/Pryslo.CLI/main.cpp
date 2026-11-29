#include "../common/Config.h"
#include "../common/JsonConfig.h"
#include "../common/PosterHelper.h"
#include "../common/SecurityHelper.h"
#include "../common/VideoPicker.h"
#include "../common/WallpaperActions.h"

#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

bool ParseBoolVal(const std::wstring& v)
{
    return _wcsicmp(v.c_str(), L"true") == 0 || v == L"1" || _wcsicmp(v.c_str(), L"on") == 0;
}

int ApplyKeyValues(int argc, wchar_t* argv[], int startIdx)
{
    auto cfg = Pryslo::LoadConfig();
    for (int i = startIdx; i < argc; ++i) {
        std::wstring arg(argv[i]);
        size_t eq = arg.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring k = arg.substr(0, eq);
        std::wstring v = arg.substr(eq + 1);

        if      (k == L"lock.enabled")               cfg.lock.enabled = ParseBoolVal(v);
        else if (k == L"lock.fpsCap")                cfg.lock.fpsCap = std::clamp(_wtoi(v.c_str()), 0, 240);
        else if (k == L"lock.dimOpacity")            cfg.lock.dimOpacity = std::clamp(wcstod(v.c_str(), nullptr), 0.0, 0.85);
        else if (k == L"lock.playbackSpeed")         cfg.lock.playbackSpeed = std::clamp(wcstod(v.c_str(), nullptr), 0.25, 4.0);
        else if (k == L"lock.muted")                 cfg.lock.muted = ParseBoolVal(v);
        else if (k == L"lock.volume")                cfg.lock.volume = std::clamp(wcstod(v.c_str(), nullptr), 0.0, 1.0);
        else if (k == L"lock.stretch") {
            if (v != L"fill" && v != L"fit" && v != L"stretch") { wprintf(L"[Pryslo] Invalid stretch '%s'\n", v.c_str()); continue; }
            cfg.lock.stretch = v;
        } else if (k == L"lock.playlistOrder") {
            if (v != L"sequential" && v != L"shuffle" && v != L"fixed") { wprintf(L"[Pryslo] Invalid playlistOrder '%s'\n", v.c_str()); continue; }
            cfg.lock.playlistOrder = v;
        }
        else if (k == L"desktop.enabled")            cfg.desktop.enabled = ParseBoolVal(v);
        else if (k == L"desktop.fpsCap")             cfg.desktop.fpsCap = std::clamp(_wtoi(v.c_str()), 0, 240);
        else if (k == L"desktop.dimOpacity")         cfg.desktop.dimOpacity = std::clamp(wcstod(v.c_str(), nullptr), 0.0, 0.85);
        else if (k == L"desktop.playbackSpeed")      cfg.desktop.playbackSpeed = std::clamp(wcstod(v.c_str(), nullptr), 0.25, 4.0);
        else if (k == L"desktop.muted")              cfg.desktop.muted = ParseBoolVal(v);
        else if (k == L"desktop.volume")             cfg.desktop.volume = std::clamp(wcstod(v.c_str(), nullptr), 0.0, 1.0);
        else if (k == L"desktop.stretch") {
            if (v != L"fill" && v != L"fit" && v != L"stretch") { wprintf(L"[Pryslo] Invalid stretch '%s'\n", v.c_str()); continue; }
            cfg.desktop.stretch = v;
        }
        else if (k == L"desktop.hardwareDecode")     cfg.desktop.hardwareDecode = ParseBoolVal(v);
        else if (k == L"desktop.playlistOrder") {
            if (v != L"sequential" && v != L"shuffle" && v != L"fixed") { wprintf(L"[Pryslo] Invalid playlistOrder '%s'\n", v.c_str()); continue; }
            cfg.desktop.playlistOrder = v;
        }
        else if (k == L"desktop.syncWithLock")       cfg.desktopExtra.syncWithLock = ParseBoolVal(v);
        else if (k == L"desktop.pauseOnFullscreen")  cfg.desktopExtra.pauseOnFullscreen = ParseBoolVal(v);
        else if (k == L"desktop.pauseOnMaximized")   cfg.desktopExtra.pauseOnMaximized = ParseBoolVal(v);
        else if (k == L"power.pauseOnBatterySaver")  cfg.power.pauseOnBatterySaver = ParseBoolVal(v);
        else if (k == L"power.pauseOnBattery")       cfg.power.pauseOnBattery = ParseBoolVal(v);
        else if (k == L"power.batteryFpsCap")        cfg.power.batteryFpsCap = std::clamp(_wtoi(v.c_str()), 0, 240);
        else if (k == L"power.pauseOnDisplayOff")    cfg.power.pauseOnDisplayOff = ParseBoolVal(v);
        else {
            wprintf(L"[Pryslo] Unknown key: %s\n", k.c_str());
            continue;
        }
        wprintf(L"[Pryslo] Set %s = %s\n", k.c_str(), v.c_str());
    }

    Pryslo::SaveConfig(cfg);
    Pryslo::NotifyDesktopReload();
    return 0;
}

int PrintStatus()
{
    auto cfg = Pryslo::LoadConfig();
    DWORD lockPid = Pryslo::FindProcessIdByName(L"LockApp.exe");
    bool lockAttached = (lockPid != 0) && Pryslo::IsModuleLoadedInProcess(lockPid, Pryslo::kPayloadDllName);
    DWORD deskPid = Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName);

    SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    std::wstring svcState = L"Not Installed";
    if (hScm) {
        SC_HANDLE hSvc = OpenServiceW(hScm, Pryslo::kServiceName, SERVICE_QUERY_STATUS);
        if (hSvc) {
            SERVICE_STATUS ss{};
            if (QueryServiceStatus(hSvc, &ss)) {
                svcState = (ss.dwCurrentState == SERVICE_RUNNING) ? L"Running (Boot Auto-Start)" : L"Installed (Stopped)";
            }
            CloseServiceHandle(hSvc);
        }
        CloseServiceHandle(hScm);
    }

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);

    wprintf(L"=== Pryslo Status ===\n");
    wprintf(L"  Service (%s) : %s\n", Pryslo::kServiceName, svcState.c_str());
    wprintf(L"  Config Path            : %s\n", Pryslo::kConfigPath);
    wprintf(L"  Lock Screen            : enabled=%s | mode=%s | fpsCap=%d | dim=%.0f%% | speed=%.2fx\n",
        cfg.lock.enabled ? L"true" : L"false", cfg.lock.sourceMode.c_str(),
        cfg.lock.fpsCap, cfg.lock.dimOpacity * 100.0, cfg.lock.playbackSpeed);
    wprintf(L"    LockApp.exe          : ");
    if (lockPid != 0) wprintf(L"PID %lu (Payload=%s)\n", lockPid, lockAttached ? L"Attached" : L"Not Attached");
    else wprintf(L"Not running (will attach on lock)\n");

    wprintf(L"  Desktop Engine         : enabled=%s | syncLock=%s | hwDecode=%s | fpsCap=%d | dim=%.0f%%\n",
        cfg.desktop.enabled ? L"true" : L"false",
        cfg.desktopExtra.syncWithLock ? L"true" : L"false",
        cfg.desktop.hardwareDecode ? L"true" : L"false",
        cfg.desktop.fpsCap, cfg.desktop.dimOpacity * 100.0);
    wprintf(L"    Pryslo.Desktop.exe   : ");
    if (deskPid != 0) wprintf(L"Running (PID %lu)\n", deskPid);
    else wprintf(L"Stopped\n");

    wprintf(L"  Auto-Pause / Power     : %s | BatterySaver=%s | batteryFpsCap=%d | pauseFullscreen=%s | pauseMax=%s\n",
        (sps.ACLineStatus == 1) ? L"AC Power" : L"Battery",
        (sps.SystemStatusFlag == 1) ? L"ON" : L"OFF",
        cfg.power.batteryFpsCap,
        cfg.desktopExtra.pauseOnFullscreen ? L"true" : L"false",
        cfg.desktopExtra.pauseOnMaximized ? L"true" : L"false");

    wprintf(L"  Monitors               :\n");
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            wprintf(L"    %s (%ldx%ld)%s\n",
                mi.szDevice,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                (mi.dwFlags & MONITORINFOF_PRIMARY) ? L" [Primary]" : L"");
        }
        return TRUE;
    }, 0);
    return 0;
}

void PrintUsage()
{
    wprintf(
        L"Pryslo v%s - Hardware-Accelerated Live Wallpapers for Windows Lock Screen & Desktop\n\n"
        L"Usage:\n"
        L"  Pryslo.exe --ui                                        Launch Pryslo Studio UI\n"
        L"  Pryslo.exe --apply-both <mp4>                          Apply video to Lock Screen + Desktop\n"
        L"  Pryslo.exe --apply-lock <mp4|folder> [--no-poster]     Configure Lock Screen video/playlist\n"
        L"  Pryslo.exe --apply-desktop <mp4|folder> [--monitor ID] Configure Desktop video/playlist\n"
        L"  Pryslo.exe --set <key=val> ...                         Update config.json & live reload\n"
        L"  Pryslo.exe --start-desktop | --stop-desktop            Control Desktop video engine\n"
        L"  Pryslo.exe --pause | --next                            Toggle pause or skip playlist video\n"
        L"  Pryslo.exe --watch                                     Run interactive Lock + Desktop watcher\n"
        L"  Pryslo.exe --install-service | --uninstall-service     Manage boot-time LocalSystem service\n"
        L"  Pryslo.exe --status                                    Inspect service, engines, & monitors\n",
        Pryslo::kAppVersion
    );
}

} // namespace

int wmain(int argc, wchar_t* argv[])
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        PrintUsage();
        return 0;
    }

    if (_wcsicmp(argv[1], L"--ui") == 0) {
        if (!Pryslo::LaunchSiblingDetached(Pryslo::kUiExeName, L"", true)) {
            wprintf(L"[Pryslo] Failed to launch %s (err=%lu).\n", Pryslo::kUiExeName, GetLastError());
            return 1;
        }
        return 0;
    }
    if (_wcsicmp(argv[1], L"--apply-lock") == 0 && argc >= 3) {
        bool noPoster = (argc >= 4 && _wcsicmp(argv[3], L"--no-poster") == 0);
        std::wstring msg;
        bool ok = Pryslo::ApplyLockWallpaperSource(argv[2], noPoster, &msg);
        wprintf(L"[Pryslo] %s\n", msg.c_str());
        return ok ? 0 : 1;
    }
    if (_wcsicmp(argv[1], L"--apply-desktop") == 0 && argc >= 3) {
        const wchar_t* mon = nullptr;
        bool noPoster = false;
        for (int i = 3; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--monitor") == 0 && i + 1 < argc) mon = argv[++i];
            else if (_wcsicmp(argv[i], L"--no-poster") == 0) noPoster = true;
        }
        std::wstring msg;
        bool ok = Pryslo::ApplyDesktopWallpaperSource(argv[2], mon, noPoster, &msg);
        wprintf(L"[Pryslo] %s\n", msg.c_str());
        return ok ? 0 : 1;
    }
    if (_wcsicmp(argv[1], L"--apply-both") == 0 && argc >= 3) {
        bool noPoster = (argc >= 4 && _wcsicmp(argv[3], L"--no-poster") == 0);
        std::wstring m1, m2;
        bool r1 = Pryslo::ApplyLockWallpaperSource(argv[2], noPoster, &m1);
        wprintf(L"[Pryslo] %s\n", m1.c_str());
        bool r2 = Pryslo::ApplyDesktopWallpaperSource(argv[2], nullptr, noPoster, &m2);
        wprintf(L"[Pryslo] %s\n", m2.c_str());
        return (r1 && r2) ? 0 : 1;
    }
    if (_wcsicmp(argv[1], L"--set") == 0 && argc >= 3) {
        return ApplyKeyValues(argc, argv, 2);
    }
    if (_wcsicmp(argv[1], L"--start-desktop") == 0) {
        if (!Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName)) {
            wprintf(L"[Pryslo] Failed to start %s (err=%lu).\n", Pryslo::kDesktopExeName, GetLastError());
            return 1;
        }
        wprintf(L"[Pryslo] Desktop engine started.\n");
        return 0;
    }
    if (_wcsicmp(argv[1], L"--stop-desktop") == 0) {
        HWND hMsg = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (hMsg) {
            PostMessageW(hMsg, Pryslo::WM_PRYSLO_QUIT, 0, 0);
            wprintf(L"[Pryslo] Sent quit signal to Desktop engine.\n");
        } else {
            wprintf(L"[Pryslo] Desktop engine is not running.\n");
        }
        return 0;
    }
    if (_wcsicmp(argv[1], L"--pause") == 0) {
        HWND hMsg = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (hMsg) {
            PostMessageW(hMsg, Pryslo::WM_PRYSLO_PAUSE_TOGGLE, 0, 0);
            wprintf(L"[Pryslo] Toggled Desktop engine pause state.\n");
        } else {
            wprintf(L"[Pryslo] Desktop engine is not running.\n");
        }
        return 0;
    }
    if (_wcsicmp(argv[1], L"--next") == 0) {
        HWND hMsg = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (hMsg) {
            PostMessageW(hMsg, Pryslo::WM_PRYSLO_NEXT_TRACK, 0, 0);
            wprintf(L"[Pryslo] Advanced Desktop playlist track.\n");
        } else {
            wprintf(L"[Pryslo] Desktop engine is not running.\n");
        }
        return 0;
    }
    if (_wcsicmp(argv[1], L"--watch") == 0) {
        std::wstring svcExe = Pryslo::GetSiblingPath(Pryslo::kServiceExeName);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + svcExe + L"\" --watch";
        if (!CreateProcessW(svcExe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
            0, nullptr, nullptr, &si, &pi))
        {
            return 1;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    }
    if (_wcsicmp(argv[1], L"--install-service") == 0) {
        std::wstring msg;
        wprintf(L"[Pryslo] Requesting administrator elevation (--install)...\n");
        int rc = Pryslo::RunElevatedServiceCommand(L"--install", &msg);
        wprintf(L"[Pryslo] %s\n", msg.c_str());
        return rc;
    }
    if (_wcsicmp(argv[1], L"--uninstall-service") == 0) {
        std::wstring msg;
        wprintf(L"[Pryslo] Requesting administrator elevation (--uninstall)...\n");
        int rc = Pryslo::RunElevatedServiceCommand(L"--uninstall", &msg);
        wprintf(L"[Pryslo] %s\n", msg.c_str());
        return rc;
    }
    if (_wcsicmp(argv[1], L"--status") == 0) {
        return PrintStatus();
    }

    PrintUsage();
    return 1;
}
