#pragma once

#include "Config.h"
#include "JsonConfig.h"
#include "PosterHelper.h"
#include "SceneCatalog.h"
#include "SecurityHelper.h"
#include "VideoPicker.h"

#include <windows.h>
#include <shellapi.h>
#include <string>

namespace Pryslo {

inline bool IsDirectoryPath(const wchar_t* path)
{
    DWORD attr = GetFileAttributesW(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

inline void NotifyDesktopReload()
{
    HWND hMsg = FindWindowW(kDesktopMsgClass, nullptr);
    if (hMsg) {
        PostMessageW(hMsg, WM_PRYSLO_RELOAD, 0, 0);
    }
}

inline bool LaunchSiblingDetached(const wchar_t* exeName, const wchar_t* args = L"", bool showWindow = false)
{
    std::wstring exePath = GetSiblingPath(exeName);
    if (GetFileAttributesW(exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    std::wstring cmd = L"\"" + exePath + L"\"";
    if (args && args[0]) {
        cmd += L" ";
        cmd += args;
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = showWindow ? SW_SHOWNORMAL : SW_HIDE;
    PROCESS_INFORMATION pi{};
    DWORD flags = showWindow ? 0 : CREATE_NO_WINDOW;
    if (!CreateProcessW(exePath.c_str(), cmd.data(), nullptr, nullptr, FALSE,
        flags, nullptr, nullptr, &si, &pi))
    {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

inline int RunElevatedServiceCommand(const wchar_t* flag, std::wstring* outMsg = nullptr)
{
    std::wstring svcExe = GetSiblingPath(kServiceExeName);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = svcExe.c_str();
    sei.lpParameters = flag;
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        if (outMsg) *outMsg = L"Elevation cancelled or failed (err=" + std::to_wstring(GetLastError()) + L").";
        return 1;
    }
    DWORD code = 0;
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 15000);
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
    }
    if (outMsg) {
        if (code == 0) {
            if (_wcsicmp(flag, L"--install") == 0)
                *outMsg = L"PrysloService installed & running (Boot Auto-Start, LocalSystem).";
            else if (_wcsicmp(flag, L"--uninstall") == 0)
                *outMsg = L"PrysloService uninstalled.";
            else
                *outMsg = L"Service command succeeded.";
        } else {
            *outMsg = L"Service command failed with exit code " + std::to_wstring(code) + L".";
        }
    }
    return static_cast<int>(code);
}

inline bool ApplyLockWallpaperSource(const wchar_t* srcPath, bool noPoster, std::wstring* outMsg = nullptr)
{
    if (!srcPath) {
        if (outMsg) *outMsg = L"Source path not found.";
        return false;
    }

    const SceneMeta* scene = FindSceneByIdOrSlug(srcPath);
    if (!scene && GetFileAttributesW(srcPath) == INVALID_FILE_ATTRIBUTES) {
        if (outMsg) *outMsg = L"Source path not found.";
        return false;
    }

    EnsurePrysloDirectories();
    auto cfg = LoadConfig();
    cfg.lock.enabled = true;

    std::wstring posterSource;
    if (scene) {
        cfg.lock.sourceMode = L"file";
        cfg.lock.videoPath = scene->uri;
        posterSource = scene->uri;
        if (outMsg) *outMsg = std::wstring(L"Lock Screen interactive scene set to ") + scene->title + L".";
    } else if (IsDirectoryPath(srcPath)) {
        auto vids = EnumerateFolderVideos(srcPath);
        if (vids.empty()) {
            if (outMsg) *outMsg = L"No supported videos (.mp4/.mkv/.mov/.webm) found in folder.";
            return false;
        }
        GrantAppContainerAccess(srcPath, true, GENERIC_READ | GENERIC_EXECUTE);
        cfg.lock.sourceMode = L"folder";
        cfg.lock.folderPath = srcPath;
        posterSource = vids[0];
        if (outMsg) {
            *outMsg = L"Configured Lock Screen folder playlist (" + std::to_wstring(vids.size()) + L" videos).";
        }
    } else {
        if (_wcsicmp(srcPath, kLockVideoPath) != 0) {
            bool copied = (CopyFileW(srcPath, kLockVideoPath, FALSE) != FALSE);
            if (!copied) {
                DWORD err = GetLastError();
                if (err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE) {
                    for (auto const& m : FindAllProcessesByName(L"LockApp.exe")) {
                        HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, m.pid);
                        if (hProc) {
                            TerminateProcess(hProc, 0);
                            WaitForSingleObject(hProc, 2000);
                            CloseHandle(hProc);
                        }
                    }
                    copied = (CopyFileW(srcPath, kLockVideoPath, FALSE) != FALSE);
                }
            }
            if (!copied) {
                if (outMsg) *outMsg = L"Failed copying lock video (err=" + std::to_wstring(GetLastError()) + L").";
                return false;
            }
        }
        GrantAppContainerAccess(kLockVideoPath, false, GENERIC_READ | GENERIC_EXECUTE);
        GrantUsersAccess(kLockVideoPath, false, GENERIC_READ | GENERIC_WRITE | DELETE);

        wchar_t localAppData[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
            std::wstring lockAppMp4 = std::wstring(localAppData) + kLockAppLocalRel;
            if (!CopyFileW(srcPath, lockAppMp4.c_str(), FALSE)) {
                DWORD err = GetLastError();
                if (err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE) {
                    for (auto const& m : FindAllProcessesByName(L"LockApp.exe")) {
                        HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, m.pid);
                        if (hProc) {
                            TerminateProcess(hProc, 0);
                            WaitForSingleObject(hProc, 2000);
                            CloseHandle(hProc);
                        }
                    }
                    CopyFileW(srcPath, lockAppMp4.c_str(), FALSE);
                }
            }
        }

        cfg.lock.sourceMode = L"file";
        cfg.lock.videoPath = kLockVideoPath;
        posterSource = kLockVideoPath;
        if (outMsg) *outMsg = L"Lock Screen live wallpaper updated.";
    }

    if (!noPoster && !posterSource.empty()) {
        if (ExtractVideoPosterFrame(posterSource.c_str(), kLockPosterPath)) {
            GrantAppContainerAccess(kLockPosterPath, false, GENERIC_READ);
            GrantUsersAccess(kLockPosterPath, false, GENERIC_READ | GENERIC_WRITE | DELETE);
            SetSystemLockScreenPoster(kLockPosterPath);
        }
    }

    SaveConfig(cfg);
    StagePayloadDll();
    if (cfg.desktopExtra.syncWithLock) {
        NotifyDesktopReload();
    }
    return true;
}

inline bool ApplyDesktopWallpaperSource(const wchar_t* srcPath, const wchar_t* monitorId, bool noPoster, std::wstring* outMsg = nullptr)
{
    if (!srcPath) {
        if (outMsg) *outMsg = L"Source path not found.";
        return false;
    }

    const SceneMeta* scene = FindSceneByIdOrSlug(srcPath);
    if (!scene && GetFileAttributesW(srcPath) == INVALID_FILE_ATTRIBUTES) {
        if (outMsg) *outMsg = L"Source path not found.";
        return false;
    }

    EnsurePrysloDirectories();
    auto cfg = LoadConfig();
    cfg.desktop.enabled = true;
    cfg.desktopExtra.syncWithLock = false;

    std::wstring posterSource;
    if (scene) {
        if (monitorId && monitorId[0]) {
            std::wstring monKey(monitorId);
            if (monKey.rfind(L"\\\\.\\", 0) != 0) {
                monKey = L"\\\\.\\" + monKey;
            }
            cfg.desktopExtra.monitorVideos[monKey] = scene->uri;
            if (outMsg) *outMsg = L"Mapped monitor " + monKey + L" interactive scene (" + scene->title + L").";
        } else {
            cfg.desktop.sourceMode = L"file";
            cfg.desktop.videoPath = scene->uri;
            posterSource = scene->uri;
            if (outMsg) *outMsg = std::wstring(L"Desktop interactive scene set to ") + scene->title + L".";
        }
    } else if (IsDirectoryPath(srcPath)) {
        auto vids = EnumerateFolderVideos(srcPath);
        if (vids.empty()) {
            if (outMsg) *outMsg = L"No supported videos found in folder.";
            return false;
        }
        cfg.desktop.sourceMode = L"folder";
        cfg.desktop.folderPath = srcPath;
        posterSource = vids[0];
        if (outMsg) {
            *outMsg = L"Configured Desktop folder playlist (" + std::to_wstring(vids.size()) + L" videos).";
        }
    } else if (monitorId && monitorId[0]) {
        std::wstring monKey(monitorId);
        if (monKey.rfind(L"\\\\.\\", 0) != 0) {
            monKey = L"\\\\.\\" + monKey;
        }
        cfg.desktopExtra.monitorVideos[monKey] = srcPath;
        posterSource = srcPath;
        if (outMsg) *outMsg = L"Mapped monitor " + monKey + L" live wallpaper.";
    } else {
        if (!CopyFileW(srcPath, kDesktopVideoPath, FALSE)) {
            cfg.desktop.videoPath = srcPath;
        } else {
            cfg.desktop.videoPath = kDesktopVideoPath;
        }
        cfg.desktop.sourceMode = L"file";
        posterSource = srcPath;
        if (outMsg) *outMsg = L"Desktop live wallpaper updated.";
    }

    if (!noPoster && !posterSource.empty()) {
        if (ExtractVideoPosterFrame(posterSource.c_str(), kDesktopPosterPath)) {
            SetSystemDesktopPoster(kDesktopPosterPath);
        }
    }

    SaveConfig(cfg);
    if (FindProcessIdByName(kDesktopExeName) != 0) {
        NotifyDesktopReload();
    } else {
        LaunchSiblingDetached(kDesktopExeName);
    }
    return true;
}

} // namespace Pryslo
