#include "../common/Config.h"
#include "../common/JsonConfig.h"
#include "../common/SecurityHelper.h"

#include <windows.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <tlhelp32.h>
#include <cstdio>
#include <string>

#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

SERVICE_STATUS        g_svcStatus{};
SERVICE_STATUS_HANDLE g_svcHandle = nullptr;
HANDLE                g_stopEvent = nullptr;
CRITICAL_SECTION      g_attachCs{};
INIT_ONCE             g_attachCsInit = INIT_ONCE_STATIC_INIT;

void EnsureAttachLock()
{
    InitOnceExecuteOnce(&g_attachCsInit, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        InitializeCriticalSection(&g_attachCs);
        return TRUE;
    }, nullptr, nullptr);
}

void ServiceLog(const wchar_t* msg)
{
    Pryslo::LogToFile(Pryslo::kServiceLogPath, L"Service", msg);
}

bool IsProcessRunningInSession(const wchar_t* exeName, DWORD targetSessionId)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                DWORD sid = 0;
                if (targetSessionId == 0xFFFFFFFF ||
                    (ProcessIdToSessionId(pe.th32ProcessID, &sid) && sid == targetSessionId))
                {
                    found = true;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool TryAttachLockApp(int maxWaitMs = 6000, DWORD targetSid = 0xFFFFFFFF)
{
    EnsureAttachLock();
    if (targetSid == 0xFFFFFFFF) {
        targetSid = WTSGetActiveConsoleSessionId();
    }

    if (GetFileAttributesW(Pryslo::kPayloadStaged) == INVALID_FILE_ATTRIBUTES) {
        if (!Pryslo::StagePayloadDll()) {
            ServiceLog(L"Cannot attach: failed to stage Pryslo.Payload.dll.");
            return false;
        }
    }

    int tries = maxWaitMs / 15;
    if (tries < 1) tries = 1;

    for (int i = 0; i < tries; ++i) {
        if (!TryEnterCriticalSection(&g_attachCs)) {
            Sleep(15);
            continue;
        }
        bool done = false;
        DWORD pid = Pryslo::FindProcessIdByName(L"LockApp.exe", nullptr, targetSid);
        if (pid != 0) {
            if (Pryslo::IsModuleLoadedInProcess(pid, Pryslo::kPayloadDllName)) {
                done = true;
            } else if (Pryslo::InjectDllIntoProcess(pid, Pryslo::kPayloadStaged)) {
                wchar_t buf[128]{};
                swprintf_s(buf, L"Attached Pryslo.Payload.dll to LockApp.exe (PID %lu, session %lu).", pid, targetSid);
                ServiceLog(buf);
                done = true;
            }
        }
        LeaveCriticalSection(&g_attachCs);
        if (done) return true;
        Sleep(15);
    }
    return false;
}

bool LaunchDesktopEngineInSession(DWORD sessionId, bool asSystemService)
{
    auto cfg = Pryslo::LoadConfig();
    if (!cfg.desktop.enabled && !cfg.desktopExtra.syncWithLock) {
        return false;
    }

    if (IsProcessRunningInSession(Pryslo::kDesktopExeName, sessionId)) {
        // Signal already-running instance to check state/resume
        HWND hMsgWnd = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (hMsgWnd) {
            PostMessageW(hMsgWnd, Pryslo::WM_PRYSLO_RELOAD, 0, 0);
        }
        return true;
    }

    std::wstring desktopExe = Pryslo::GetSiblingPath(Pryslo::kDesktopExeName);
    if (GetFileAttributesW(desktopExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        ServiceLog(L"Missing Pryslo.Desktop.exe alongside service executable.");
        return false;
    }

    std::wstring cmd = L"\"" + desktopExe + L"\"";

    if (!asSystemService) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(desktopExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ServiceLog(L"Launched Pryslo.Desktop.exe in current user session.");
            return true;
        }
        return false;
    }

    HANDLE hUserToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &hUserToken)) {
        wchar_t buf[128]{};
        swprintf_s(buf, L"WTSQueryUserToken(session=%lu) failed: %lu", sessionId, GetLastError());
        ServiceLog(buf);
        return false;
    }

    HANDLE hDupToken = nullptr;
    BOOL dupOk = DuplicateTokenEx(hUserToken, MAXIMUM_ALLOWED, nullptr,
        SecurityIdentification, TokenPrimary, &hDupToken);
    CloseHandle(hUserToken);
    if (!dupOk) {
        return false;
    }

    LPVOID envBlock = nullptr;
    CreateEnvironmentBlock(&envBlock, hDupToken, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");

    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NO_WINDOW | (envBlock ? CREATE_UNICODE_ENVIRONMENT : 0);
    BOOL ok = CreateProcessAsUserW(
        hDupToken,
        desktopExe.c_str(),
        cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        flags,
        envBlock,
        nullptr,
        &si,
        &pi);

    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        wchar_t buf[128]{};
        swprintf_s(buf, L"Launched Pryslo.Desktop.exe in user session %lu.", sessionId);
        ServiceLog(buf);
    } else {
        wchar_t buf[128]{};
        swprintf_s(buf, L"CreateProcessAsUserW failed: %lu", GetLastError());
        ServiceLog(buf);
    }

    if (envBlock) DestroyEnvironmentBlock(envBlock);
    CloseHandle(hDupToken);
    return ok != FALSE;
}

DWORD WINAPI BootMonitorThread(LPVOID /*param*/)
{
    ServiceLog(L"Boot monitor thread active (checking cold-boot LockApp / active session).");

    bool attachedLock = false;
    bool launchedDesktop = false;

    // Immediately at OS boot (pre-login) attach to LockApp.exe as soon as Winlogon spawns it,
    // NEVER inject if the user session is already unlocked (LockApp is PLM-suspended while unlocked!).
    // Poll 50ms for the first 30s, then 250ms up to ~3 minutes for slower cold boots.
    for (int i = 0; i < 1200; ++i) {
        if (WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) return 0;

        bool isUnlocked = false;
        bool isActive = false;
        DWORD activeSid = WTSGetActiveConsoleSessionId();
        if (activeSid != 0xFFFFFFFF) {
            WTSINFOEXW* infoEx = nullptr;
            DWORD bytes = 0;
            if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, activeSid, WTSSessionInfoEx,
                reinterpret_cast<LPWSTR*>(&infoEx), &bytes))
            {
                if (infoEx && infoEx->Level == 1) {
                    isActive = (infoEx->Data.WTSInfoExLevel1.SessionState == WTSActive);
                    isUnlocked = (infoEx->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK);
                }
                WTSFreeMemory(infoEx);
            }
        }

        if (isUnlocked) {
            attachedLock = true; // Wait for WTS_SESSION_LOCK instead of touching suspended LockApp
            if (!launchedDesktop && isActive) {
                launchedDesktop = LaunchDesktopEngineInSession(activeSid, true);
            }
        } else if (!attachedLock && activeSid != 0xFFFFFFFF) {
            DWORD lockPid = Pryslo::FindProcessIdByName(L"LockApp.exe", nullptr, activeSid);
            if (lockPid != 0) {
                EnsureAttachLock();
                if (TryEnterCriticalSection(&g_attachCs)) {
                    if (Pryslo::IsModuleLoadedInProcess(lockPid, Pryslo::kPayloadDllName)) {
                        attachedLock = true;
                    } else if (Pryslo::InjectDllIntoProcess(lockPid, Pryslo::kPayloadStaged)) {
                        wchar_t buf[128]{};
                        swprintf_s(buf, L"Cold-boot attach succeeded on LockApp.exe (PID %lu).", lockPid);
                        ServiceLog(buf);
                        attachedLock = true;
                    }
                    LeaveCriticalSection(&g_attachCs);
                }
            }
        }

        if (attachedLock && (launchedDesktop || !isUnlocked)) {
            break;
        }
        Sleep(i < 600 ? 50 : 250);
    }
    return 0;
}

DWORD WINAPI ServiceCtrlHandler(DWORD ctrl, DWORD eventType, LPVOID eventData, LPVOID /*ctx*/)
{
    switch (ctrl) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        g_svcStatus.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(g_svcHandle, &g_svcStatus);
        if (g_stopEvent) SetEvent(g_stopEvent);
        return NO_ERROR;

    case SERVICE_CONTROL_SESSIONCHANGE: {
        auto* note = reinterpret_cast<WTSSESSION_NOTIFICATION*>(eventData);
        DWORD sid = note ? note->dwSessionId : WTSGetActiveConsoleSessionId();

        if (eventType == WTS_SESSION_LOCK) {
            ServiceLog(L"SERVICE_CONTROL: WTS_SESSION_LOCK");
            CreateThread(nullptr, 0, [](LPVOID pSid) -> DWORD {
                TryAttachLockApp(15000, static_cast<DWORD>(reinterpret_cast<uintptr_t>(pSid)));
                return 0;
            }, reinterpret_cast<LPVOID>(static_cast<uintptr_t>(sid)), 0, nullptr);
        } else if (eventType == WTS_SESSION_UNLOCK || eventType == WTS_SESSION_LOGON) {
            ServiceLog(L"SERVICE_CONTROL: WTS_SESSION_UNLOCK / LOGON");
            CreateThread(nullptr, 0, [](LPVOID pSid) -> DWORD {
                LaunchDesktopEngineInSession(static_cast<DWORD>(reinterpret_cast<uintptr_t>(pSid)), true);
                return 0;
            }, reinterpret_cast<LPVOID>(static_cast<uintptr_t>(sid)), 0, nullptr);
        }
        return NO_ERROR;
    }

    default:
        return NO_ERROR;
    }
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/)
{
    g_svcHandle = RegisterServiceCtrlHandlerExW(Pryslo::kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_svcHandle) return;

    g_svcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svcStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    g_svcStatus.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_svcHandle, &g_svcStatus);

    Pryslo::StagePayloadDll();
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    g_svcStatus.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(g_svcHandle, &g_svcStatus);

    HANDLE hBoot = CreateThread(nullptr, 0, BootMonitorThread, nullptr, 0, nullptr);
    WaitForSingleObject(g_stopEvent, INFINITE);

    if (hBoot) {
        WaitForSingleObject(hBoot, 2000);
        CloseHandle(hBoot);
    }
    if (g_stopEvent) CloseHandle(g_stopEvent);

    g_svcStatus.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(g_svcHandle, &g_svcStatus);
}

int InstallService()
{
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring binPath = L"\"" + std::wstring(exePath) + L"\" --service";

    SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!hScm) {
        wprintf(L"[Pryslo.Service] OpenSCManager failed (err=%lu). Run as Administrator.\n", GetLastError());
        return 1;
    }

    SC_HANDLE hSvc = OpenServiceW(hScm, Pryslo::kServiceName, SERVICE_ALL_ACCESS);
    if (!hSvc) {
        hSvc = CreateServiceW(
            hScm,
            Pryslo::kServiceName,
            Pryslo::kServiceDisplay,
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            binPath.c_str(),
            nullptr, nullptr, nullptr, nullptr, nullptr);
    } else {
        ChangeServiceConfigW(hSvc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL, binPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, Pryslo::kServiceDisplay);
    }

    if (!hSvc) {
        wprintf(L"[Pryslo.Service] CreateService/OpenService failed (err=%lu).\n", GetLastError());
        CloseServiceHandle(hScm);
        return 1;
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<LPWSTR>(
        L"Provides boot-time live wallpaper support for the Windows Lock Screen and Desktop.");
    ChangeServiceConfig2W(hSvc, SERVICE_CONFIG_DESCRIPTION, &desc);

    SC_ACTION actions[3]{
        { SC_ACTION_RESTART, 1000 },
        { SC_ACTION_RESTART, 2000 },
        { SC_ACTION_RESTART, 5000 }
    };
    SERVICE_FAILURE_ACTIONSW sfa{};
    sfa.dwResetPeriod = 86400;
    sfa.cActions = 3;
    sfa.lpsaActions = actions;
    ChangeServiceConfig2W(hSvc, SERVICE_CONFIG_FAILURE_ACTIONS, &sfa);

    if (StartServiceW(hSvc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
        wprintf(L"[Pryslo.Service] PrysloService installed & running (Auto-Start LocalSystem).\n");
    } else {
        wprintf(L"[Pryslo.Service] Service installed, StartService returned err=%lu.\n", GetLastError());
    }

    CloseServiceHandle(hSvc);
    CloseServiceHandle(hScm);
    return 0;
}

int UninstallService()
{
    SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!hScm) {
        wprintf(L"[Pryslo.Service] OpenSCManager failed (err=%lu). Run as Administrator.\n", GetLastError());
        return 1;
    }

    SC_HANDLE hSvc = OpenServiceW(hScm, Pryslo::kServiceName, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
    if (!hSvc) {
        wprintf(L"[Pryslo.Service] Service not found (err=%lu).\n", GetLastError());
        CloseServiceHandle(hScm);
        return 1;
    }

    SERVICE_STATUS ss{};
    ControlService(hSvc, SERVICE_CONTROL_STOP, &ss);
    Sleep(500);
    BOOL deleted = DeleteService(hSvc);
    wprintf(L"[Pryslo.Service] %s\n", deleted ? L"Service uninstalled." : L"DeleteService failed.");

    CloseServiceHandle(hSvc);
    CloseServiceHandle(hScm);
    return deleted ? 0 : 1;
}

LRESULT CALLBACK InteractiveWatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_WTSSESSION_CHANGE) {
        if (wParam == WTS_SESSION_LOCK) {
            wprintf(L"[Pryslo] Session locked -> attaching to LockApp.exe...\n");
            TryAttachLockApp(4000);
        } else if (wParam == WTS_SESSION_UNLOCK) {
            wprintf(L"[Pryslo] Session unlocked -> ensuring Desktop engine is running...\n");
            DWORD sid = 0;
            ProcessIdToSessionId(GetCurrentProcessId(), &sid);
            LaunchDesktopEngineInSession(sid, false);
        }
    } else if (msg == WM_DESTROY) {
        PostQuitMessage(0);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int RunInteractiveWatcher()
{
    Pryslo::StagePayloadDll();

    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    LaunchDesktopEngineInSession(sid, false);

    WNDCLASSW wc{};
    wc.lpfnWndProc = InteractiveWatcherWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PrysloInteractiveWatcher";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Pryslo Watcher", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!hwnd || !WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION)) {
        wprintf(L"[Pryslo] Failed to register session notifications (err=%lu).\n", GetLastError());
        return 1;
    }

    wprintf(L"[Pryslo] Interactive watcher active (Lock Screen + Desktop). Press Ctrl+C to stop.\n");
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    WTSUnRegisterSessionNotification(hwnd);
    return 0;
}

} // namespace

int wmain(int argc, wchar_t* argv[])
{
    setvbuf(stdout, nullptr, _IONBF, 0);

    if (argc >= 2) {
        if (_wcsicmp(argv[1], L"--service") == 0) {
            SERVICE_TABLE_ENTRYW table[] = {
                { const_cast<LPWSTR>(Pryslo::kServiceName), ServiceMain },
                { nullptr, nullptr }
            };
            StartServiceCtrlDispatcherW(table);
            return 0;
        }
        if (_wcsicmp(argv[1], L"--install") == 0) {
            return InstallService();
        }
        if (_wcsicmp(argv[1], L"--uninstall") == 0) {
            return UninstallService();
        }
        if (_wcsicmp(argv[1], L"--watch") == 0) {
            return RunInteractiveWatcher();
        }
    }

    wprintf(L"Usage:\n  Pryslo.Service.exe --install | --uninstall | --service | --watch\n");
    return 0;
}
