#include "../common/Config.h"
#include "../common/JsonConfig.h"
#include "../common/SecurityHelper.h"

#include <windows.h>
#include <sddl.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>

#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

static constexpr GUID kGuidConsoleDisplayState =
    { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
static constexpr GUID kGuidSessionDisplayStatus =
    { 0x2b84c20e, 0xad23, 0x4ddf, { 0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5 } };

struct PidAttachInfo {
    ULONGLONG firstSeenTick = 0;
    ULONGLONG lastAttemptTick = 0;
    int failCount = 0;
    bool attachedLogged = false;
    bool failLogged = false;
};

SERVICE_STATUS        g_svcStatus{};
SERVICE_STATUS_HANDLE g_svcHandle = nullptr;
HANDLE                g_stopEvent = nullptr;
HANDLE                g_supervisorWakeEvent = nullptr;
HANDLE                g_activeSvcEvent = nullptr;
HPOWERNOTIFY          g_powDisplay = nullptr;
HPOWERNOTIFY          g_powSessionDisp = nullptr;
CRITICAL_SECTION      g_attachCs{};
CRITICAL_SECTION      g_launchCs{};
CRITICAL_SECTION      g_stateCs{};
INIT_ONCE             g_locksInit = INIT_ONCE_STATIC_INIT;

std::atomic<ULONGLONG> g_lastTriggerTick{ 0 };
std::unordered_map<DWORD, bool> g_sessionLockHint;
std::unordered_map<DWORD, PidAttachInfo> g_pidInfo;
std::unordered_set<DWORD> g_desktopLaunchNeeded;
std::unordered_set<DWORD> g_bootDesktopChecked;

void EnsureServiceLocks()
{
    InitOnceExecuteOnce(&g_locksInit, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        InitializeCriticalSection(&g_attachCs);
        InitializeCriticalSection(&g_launchCs);
        InitializeCriticalSection(&g_stateCs);
        return TRUE;
    }, nullptr, nullptr);
}

void ServiceLog(const wchar_t* msg)
{
    Pryslo::LogToFile(Pryslo::kServiceLogPath, L"Service", msg);
}

void WakeSupervisor(bool bumpTriggerWindow = false)
{
    if (bumpTriggerWindow) {
        g_lastTriggerTick.store(GetTickCount64());
    }
    if (g_supervisorWakeEvent) {
        SetEvent(g_supervisorWakeEvent);
    }
}

bool IsProcessRunningInSession(const wchar_t* exeName, DWORD targetSessionId)
{
    return !Pryslo::FindAllProcessesByName(exeName, targetSessionId).empty();
}

bool SessionHasLoggedInUser(DWORD sessionId)
{
    LPWSTR userName = nullptr;
    DWORD bytes = 0;
    bool hasUser = false;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessionId, WTSUserName, &userName, &bytes)) {
        hasUser = (userName && userName[0] != L'\0');
        WTSFreeMemory(userName);
    }
    return hasUser;
}

bool QuerySessionStateFlags(DWORD sessionId, WTS_CONNECTSTATE_CLASS& outState, DWORD& outFlags)
{
    outState = WTSDisconnected;
    outFlags = WTS_SESSIONSTATE_UNKNOWN;
    WTSINFOEXW* infoEx = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessionId, WTSSessionInfoEx,
        reinterpret_cast<LPWSTR*>(&infoEx), &bytes))
    {
        bool ok = false;
        if (infoEx && infoEx->Level == 1) {
            outState = infoEx->Data.WTSInfoExLevel1.SessionState;
            outFlags = infoEx->Data.WTSInfoExLevel1.SessionFlags;
            ok = true;
        }
        WTSFreeMemory(infoEx);
        return ok;
    }
    return false;
}

bool LaunchDesktopEngineInSession(DWORD sessionId, bool asSystemService)
{
    EnsureServiceLocks();
    EnterCriticalSection(&g_launchCs);

    auto cfg = Pryslo::LoadConfig();
    if (!cfg.desktop.enabled && !cfg.desktopExtra.syncWithLock) {
        LeaveCriticalSection(&g_launchCs);
        return false;
    }

    if (asSystemService && !SessionHasLoggedInUser(sessionId)) {
        LeaveCriticalSection(&g_launchCs);
        return false;
    }

    if (IsProcessRunningInSession(Pryslo::kDesktopExeName, sessionId)) {
        HWND hMsgWnd = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (hMsgWnd) {
            PostMessageW(hMsgWnd, Pryslo::WM_PRYSLO_RELOAD, 0, 0);
        }
        LeaveCriticalSection(&g_launchCs);
        return true;
    }

    std::wstring desktopExe = Pryslo::GetSiblingPath(Pryslo::kDesktopExeName);
    if (GetFileAttributesW(desktopExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        ServiceLog(L"Missing Pryslo.Desktop.exe alongside service executable.");
        LeaveCriticalSection(&g_launchCs);
        return false;
    }

    std::wstring cmd = L"\"" + desktopExe + L"\"";

    if (!asSystemService) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(desktopExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ServiceLog(L"Launched Pryslo.Desktop.exe in current user session.");
        }
        LeaveCriticalSection(&g_launchCs);
        return ok != FALSE;
    }

    HANDLE hUserToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &hUserToken)) {
        wchar_t buf[128]{};
        swprintf_s(buf, L"WTSQueryUserToken(session=%lu) failed: %lu", sessionId, GetLastError());
        ServiceLog(buf);
        LeaveCriticalSection(&g_launchCs);
        return false;
    }

    HANDLE hDupToken = nullptr;
    BOOL dupOk = DuplicateTokenEx(hUserToken, MAXIMUM_ALLOWED, nullptr,
        SecurityIdentification, TokenPrimary, &hDupToken);
    CloseHandle(hUserToken);
    if (!dupOk) {
        LeaveCriticalSection(&g_launchCs);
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
    LeaveCriticalSection(&g_launchCs);
    return ok != FALSE;
}

// Single pass across all sessions & LockApp processes: attaches safely only to initialized, non-PLM-suspended LockApp.
// Returns: anyLockSession (should keep watching), anyPendingAttach (needs fast polling).
void EvaluateSessionsAndAttachLockApp(
    const Pryslo::PrysloConfig& cfg,
    bool& outAnyLockSession,
    bool& outAnyPendingAttach)
{
    outAnyLockSession = false;
    outAnyPendingAttach = false;

    std::unordered_set<DWORD> eligibleLockSids;
    std::unordered_set<DWORD> explicitlyUnlockedSids;
    std::vector<DWORD> sessionsToLaunchDesktop;

    PWTS_SESSION_INFOW pSessions = nullptr;
    DWORD sessionCount = 0;
    if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &pSessions, &sessionCount)) {
        EnsureServiceLocks();
        EnterCriticalSection(&g_stateCs);

        for (DWORD i = 0; i < sessionCount; ++i) {
            DWORD sid = pSessions[i].SessionId;
            if (sid == 0 || sid == 65536) continue; // Session 0 services, 65536 listener

            WTS_CONNECTSTATE_CLASS state = pSessions[i].State;
            DWORD flags = WTS_SESSIONSTATE_UNKNOWN;
            QuerySessionStateFlags(sid, state, flags);

            bool hasUser = SessionHasLoggedInUser(sid);
            bool hintLocked = false;
            if (auto it = g_sessionLockHint.find(sid); it != g_sessionLockHint.end()) {
                hintLocked = it->second;
            }
            bool wantDesktop = (g_desktopLaunchNeeded.count(sid) > 0);

            bool isConfirmedUnlocked = (state == WTSActive && hasUser && flags == WTS_SESSIONSTATE_UNLOCK && !hintLocked);
            bool isLockOrPreLogon =
                (flags == WTS_SESSIONSTATE_LOCK) ||
                hintLocked ||
                (!hasUser && (state == WTSActive || state == WTSConnected)) ||
                (flags == WTS_SESSIONSTATE_UNKNOWN && (state == WTSActive || state == WTSConnected));

            if (isConfirmedUnlocked) {
                explicitlyUnlockedSids.insert(sid);
                bool firstSeenUnlocked = g_bootDesktopChecked.insert(sid).second;
                if (wantDesktop || firstSeenUnlocked) {
                    sessionsToLaunchDesktop.push_back(sid);
                }
                g_desktopLaunchNeeded.erase(sid);
            } else if (isLockOrPreLogon) {
                eligibleLockSids.insert(sid);
                outAnyLockSession = true;
            }
        }
        LeaveCriticalSection(&g_stateCs);
        WTSFreeMemory(pSessions);
    }

    for (DWORD sid : sessionsToLaunchDesktop) {
        LaunchDesktopEngineInSession(sid, true);
    }

    if (!cfg.lock.enabled) {
        return;
    }

    auto lockProcs = Pryslo::FindAllProcessesByName(L"LockApp.exe");
    ULONGLONG now = GetTickCount64();

    // Prune exited PIDs from g_pidInfo
    std::unordered_set<DWORD> livePids;
    for (auto const& m : lockProcs) livePids.insert(m.pid);
    for (auto it = g_pidInfo.begin(); it != g_pidInfo.end(); ) {
        if (livePids.count(it->first) == 0) it = g_pidInfo.erase(it);
        else ++it;
    }

    const bool withinTriggerWindow = (now - g_lastTriggerTick.load()) < 90000ULL;

    for (auto const& m : lockProcs) {
        // Never touch LockApp if its session is confirmed unlocked desktop (where Windows keeps it PLM-suspended)
        if (explicitlyUnlockedSids.count(m.sessionId) > 0 && eligibleLockSids.count(m.sessionId) == 0) {
            continue;
        }
        if (eligibleLockSids.count(m.sessionId) == 0 && !withinTriggerWindow) {
            continue;
        }

        auto& info = g_pidInfo[m.pid];
        if (info.firstSeenTick == 0) {
            info.firstSeenTick = now;
        }

        if (Pryslo::IsModuleLoadedInProcess(m.pid, Pryslo::kPayloadDllName)) {
            if (!info.attachedLogged) {
                info.attachedLogged = true;
            }
            continue;
        }

        outAnyPendingAttach = true;

        // Avoid CreateRemoteThread before loader initializes kernel32.dll or while PLM-suspended!
        if (!Pryslo::IsModuleLoadedInProcess(m.pid, L"kernel32.dll")) {
            continue;
        }
        auto actState = Pryslo::GetProcessActivityState(m.pid);
        if (actState == Pryslo::ProcessActivityState::AllSuspended ||
            actState == Pryslo::ProcessActivityState::NotFound)
        {
            continue;
        }

        if (info.failCount > 0) {
            ULONGLONG backoff = std::min(10000ULL, 500ULL << std::min(info.failCount - 1, 4));
            if (now - info.lastAttemptTick < backoff) {
                continue;
            }
        }

        if (GetFileAttributesW(Pryslo::kPayloadStaged) == INVALID_FILE_ATTRIBUTES) {
            Pryslo::StagePayloadDll();
        }

        EnsureServiceLocks();
        EnterCriticalSection(&g_attachCs);
        bool attached = false;
        DWORD winErr = 0;
        DWORD threadExit = 0;
        if (Pryslo::IsModuleLoadedInProcess(m.pid, Pryslo::kPayloadDllName)) {
            attached = true;
        } else {
            attached = Pryslo::InjectDllIntoProcess(m.pid, Pryslo::kPayloadStaged, &winErr, &threadExit);
        }
        LeaveCriticalSection(&g_attachCs);

        info.lastAttemptTick = GetTickCount64();
        if (attached) {
            info.failCount = 0;
            if (!info.attachedLogged) {
                info.attachedLogged = true;
                ULONGLONG triggerDelta = now - g_lastTriggerTick.load();
                wchar_t buf[192]{};
                swprintf_s(buf, L"Attached Pryslo.Payload.dll to LockApp.exe (PID %lu, session %lu, +%llums).",
                    m.pid, m.sessionId, triggerDelta);
                ServiceLog(buf);
            }
        } else {
            ++info.failCount;
            if (!info.failLogged) {
                info.failLogged = true;
                wchar_t buf[192]{};
                swprintf_s(buf, L"Attach retry pending for LockApp.exe (PID %lu, session %lu, err=%lu, exit=%lu).",
                    m.pid, m.sessionId, winErr, threadExit);
                ServiceLog(buf);
            }
        }
    }

    if (outAnyLockSession && lockProcs.empty()) {
        outAnyPendingAttach = true;
    }
}

bool TryAttachLockApp(int maxWaitMs = 6000, DWORD targetSid = 0xFFFFFFFF)
{
    if (targetSid == 0xFFFFFFFF) {
        targetSid = WTSGetActiveConsoleSessionId();
    }
    if (GetFileAttributesW(Pryslo::kPayloadStaged) == INVALID_FILE_ATTRIBUTES) {
        Pryslo::StagePayloadDll();
    }

    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start <= static_cast<ULONGLONG>(maxWaitMs)) {
        for (auto const& m : Pryslo::FindAllProcessesByName(L"LockApp.exe", targetSid)) {
            if (Pryslo::IsModuleLoadedInProcess(m.pid, Pryslo::kPayloadDllName)) {
                return true;
            }
            if (!Pryslo::IsModuleLoadedInProcess(m.pid, L"kernel32.dll")) {
                continue;
            }
            auto st = Pryslo::GetProcessActivityState(m.pid);
            if (st == Pryslo::ProcessActivityState::AllSuspended || st == Pryslo::ProcessActivityState::NotFound) {
                continue;
            }
            if (Pryslo::InjectDllIntoProcess(m.pid, Pryslo::kPayloadStaged)) {
                return true;
            }
        }
        Sleep(50);
    }
    return false;
}

DWORD WINAPI LockSupervisorThread(LPVOID /*param*/)
{
    ServiceLog(L"Lock supervisor thread active (boot, sleep/wake, session & crash recovery).");

    Pryslo::PrysloConfig cachedCfg = Pryslo::LoadConfig();
    FILETIME lastCfgWrite{};
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(Pryslo::kConfigPath, GetFileExInfoStandard, &fad)) {
            lastCfgWrite = fad.ftLastWriteTime;
        }
    }

    HANDLE waits[2] = { g_stopEvent, g_supervisorWakeEvent };

    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(Pryslo::kConfigPath, GetFileExInfoStandard, &fad)) {
            if (fad.ftLastWriteTime.dwLowDateTime != lastCfgWrite.dwLowDateTime ||
                fad.ftLastWriteTime.dwHighDateTime != lastCfgWrite.dwHighDateTime)
            {
                lastCfgWrite = fad.ftLastWriteTime;
                cachedCfg = Pryslo::LoadConfig();
            }
        }

        bool anyLockSession = false;
        bool anyPendingAttach = false;
        EvaluateSessionsAndAttachLockApp(cachedCfg, anyLockSession, anyPendingAttach);

        ULONGLONG sinceTrigger = GetTickCount64() - g_lastTriggerTick.load();
        bool inTriggerWindow = sinceTrigger < 90000ULL;

        DWORD sleepMs = INFINITE;
        if (anyLockSession && cachedCfg.lock.enabled) {
            if (anyPendingAttach) {
                sleepMs = (sinceTrigger < 10000ULL) ? 75 : (sinceTrigger < 60000ULL ? 200 : 750);
            } else {
                // Already attached to live LockApp; poll lightly in case Windows recycles/restarts LockApp while locked
                sleepMs = 1500;
            }
        } else if (inTriggerWindow) {
            // Stay alert across Fast Startup / ARSO transitions that briefly report UNLOCKED before LOCK arrives
            sleepMs = (sinceTrigger < 15000ULL) ? 200 : 500;
        }

        DWORD waitRes = WaitForMultipleObjects(g_supervisorWakeEvent ? 2 : 1, waits, FALSE, sleepMs);
        if (waitRes == WAIT_OBJECT_0) {
            break;
        }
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

        EnsureServiceLocks();
        if (eventType == WTS_SESSION_LOCK) {
            ServiceLog(L"SERVICE_CONTROL: WTS_SESSION_LOCK");
            EnterCriticalSection(&g_stateCs);
            g_sessionLockHint[sid] = true;
            LeaveCriticalSection(&g_stateCs);
            WakeSupervisor(true);
        } else if (eventType == WTS_SESSION_UNLOCK || eventType == WTS_SESSION_LOGON) {
            ServiceLog(L"SERVICE_CONTROL: WTS_SESSION_UNLOCK / LOGON");
            EnterCriticalSection(&g_stateCs);
            g_sessionLockHint[sid] = false;
            g_desktopLaunchNeeded.insert(sid);
            LeaveCriticalSection(&g_stateCs);
            WakeSupervisor(false);
        } else if (eventType == WTS_SESSION_LOGOFF) {
            EnterCriticalSection(&g_stateCs);
            g_sessionLockHint.erase(sid);
            g_desktopLaunchNeeded.erase(sid);
            g_bootDesktopChecked.erase(sid);
            LeaveCriticalSection(&g_stateCs);
        } else if (eventType == WTS_CONSOLE_CONNECT || eventType == WTS_REMOTE_CONNECT) {
            WakeSupervisor(true);
        }
        return NO_ERROR;
    }

    case SERVICE_CONTROL_POWEREVENT: {
        if (eventType == PBT_APMRESUMEAUTOMATIC ||
            eventType == PBT_APMRESUMESUSPEND ||
            eventType == PBT_APMRESUMECRITICAL)
        {
            ServiceLog(L"SERVICE_CONTROL: POWER_RESUME -> refreshing LockApp/Desktop state.");
            WakeSupervisor(true);
        } else if (eventType == PBT_POWERSETTINGCHANGE && eventData) {
            auto* ps = reinterpret_cast<POWERBROADCAST_SETTING*>(eventData);
            if ((IsEqualGUID(ps->PowerSetting, kGuidConsoleDisplayState) ||
                 IsEqualGUID(ps->PowerSetting, kGuidSessionDisplayStatus)) &&
                ps->DataLength >= sizeof(DWORD))
            {
                DWORD state = *reinterpret_cast<DWORD*>(ps->Data);
                if (state != 0) {
                    WakeSupervisor(true);
                }
            }
        }
        return NO_ERROR;
    }

    default:
        return NO_ERROR;
    }
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/)
{
    EnsureServiceLocks();
    Pryslo::EnablePrivilege(SE_DEBUG_NAME);

    g_svcHandle = RegisterServiceCtrlHandlerExW(Pryslo::kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_svcHandle) return;

    g_svcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svcStatus.dwControlsAccepted =
        SERVICE_ACCEPT_STOP |
        SERVICE_ACCEPT_SHUTDOWN |
        SERVICE_ACCEPT_SESSIONCHANGE |
        SERVICE_ACCEPT_POWEREVENT;
    g_svcStatus.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_svcHandle, &g_svcStatus);

    Pryslo::StagePayloadDll();
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_supervisorWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_lastTriggerTick.store(GetTickCount64());

    // Advertise service presence to non-admin desktop processes so portable fallback defers cleanly
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        PSECURITY_DESCRIPTOR pSd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;0x001F0003;;;SY)(A;;0x001F0003;;;BA)(A;;0x00100000;;;WD)",
            SDDL_REVISION_1, &pSd, nullptr))
        {
            sa.lpSecurityDescriptor = pSd;
            g_activeSvcEvent = CreateEventW(&sa, TRUE, TRUE, Pryslo::kServiceActiveEvent);
            LocalFree(pSd);
        }
    }

    g_powDisplay = RegisterPowerSettingNotification(g_svcHandle, &kGuidConsoleDisplayState, DEVICE_NOTIFY_SERVICE_HANDLE);
    g_powSessionDisp = RegisterPowerSettingNotification(g_svcHandle, &kGuidSessionDisplayStatus, DEVICE_NOTIFY_SERVICE_HANDLE);

    g_svcStatus.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(g_svcHandle, &g_svcStatus);

    HANDLE hSup = CreateThread(nullptr, 0, LockSupervisorThread, nullptr, 0, nullptr);
    WaitForSingleObject(g_stopEvent, INFINITE);

    if (hSup) {
        WaitForSingleObject(hSup, 3000);
        CloseHandle(hSup);
    }
    if (g_powDisplay) { UnregisterPowerSettingNotification(g_powDisplay); g_powDisplay = nullptr; }
    if (g_powSessionDisp) { UnregisterPowerSettingNotification(g_powSessionDisp); g_powSessionDisp = nullptr; }
    if (g_activeSvcEvent) { CloseHandle(g_activeSvcEvent); g_activeSvcEvent = nullptr; }
    if (g_supervisorWakeEvent) { CloseHandle(g_supervisorWakeEvent); g_supervisorWakeEvent = nullptr; }
    if (g_stopEvent) { CloseHandle(g_stopEvent); g_stopEvent = nullptr; }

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
        // Stop any running previous binary so upgrade/relocation loads the new executable immediately
        SERVICE_STATUS ss{};
        if (QueryServiceStatus(hSvc, &ss) && ss.dwCurrentState != SERVICE_STOPPED) {
            ControlService(hSvc, SERVICE_CONTROL_STOP, &ss);
            for (int i = 0; i < 25; ++i) {
                Sleep(200);
                if (!QueryServiceStatus(hSvc, &ss) || ss.dwCurrentState == SERVICE_STOPPED) break;
            }
        }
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

    Pryslo::StagePayloadDll();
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
            CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
                TryAttachLockApp(15000);
                return 0;
            }, nullptr, 0, nullptr);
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
