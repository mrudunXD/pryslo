#pragma once

#include "Config.h"
#include "JsonConfig.h"
#include "SceneCatalog.h"
#include "SecurityHelper.h"
#include "WallpaperActions.h"

#include <windows.h>
#include <string>
#include <vector>

namespace Pryslo {

namespace detail {

inline bool RunTarSilent(const std::wstring& args)
{
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring tarExe = std::wstring(sysDir) + L"\\tar.exe";
    if (GetFileAttributesW(tarExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    std::wstring cmd = L"\"" + tarExe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tarExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

inline void RemoveTreeRecursive(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring full = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveTreeRecursive(full);
            } else {
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

inline bool HasDisallowedExecutableRecursive(const std::wstring& dir)
{
    static constexpr const wchar_t* kAllowedExts[] = {
        L".json", L".mp4", L".mkv", L".mov", L".webm", L".wmv", L".jpg", L".jpeg", L".png"
    };
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;

    bool bad = false;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (HasDisallowedExecutableRecursive(full)) { bad = true; break; }
        } else {
            const wchar_t* dot = wcsrchr(fd.cFileName, L'.');
            bool allowed = false;
            if (dot) {
                for (const wchar_t* ext : kAllowedExts) {
                    if (_wcsicmp(dot, ext) == 0) { allowed = true; break; }
                }
            }
            if (!allowed) { bad = true; break; }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return bad;
}

} // namespace detail

// Exports current Lock + Desktop + Widgets + Taskbar + Wallpaper setup as a safe single-file .pryslo bundle
inline bool ExportSetupPack(const wchar_t* destZipPath, std::wstring* outMsg = nullptr)
{
    if (!destZipPath || !destZipPath[0]) return false;

    wchar_t tmpBase[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpBase);
    std::wstring stageDir = std::wstring(tmpBase) + L"PrysloPackOut_" + std::to_wstring(GetTickCount64());
    CreateDirectoryW(stageDir.c_str(), nullptr);

    PrysloConfig cfg = LoadConfig();
    if (!IsSceneUri(cfg.lock.videoPath) && cfg.lock.sourceMode == L"file" &&
        GetFileAttributesW(cfg.lock.videoPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        if (CopyFileW(cfg.lock.videoPath.c_str(), (stageDir + L"\\lock_wallpaper.mp4").c_str(), FALSE)) {
            cfg.lock.videoPath = L"pack://lock_wallpaper.mp4";
        }
    }
    if (!cfg.desktopExtra.syncWithLock && !IsSceneUri(cfg.desktop.videoPath) && cfg.desktop.sourceMode == L"file" &&
        GetFileAttributesW(cfg.desktop.videoPath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        if (CopyFileW(cfg.desktop.videoPath.c_str(), (stageDir + L"\\desktop_wallpaper.mp4").c_str(), FALSE)) {
            cfg.desktop.videoPath = L"pack://desktop_wallpaper.mp4";
        }
    }

    SaveConfig(cfg, (stageDir + L"\\setup.json").c_str());
    DeleteFileW(destZipPath);

    std::wstring args = L"-a -cf \"" + std::wstring(destZipPath) + L"\" -C \"" + stageDir + L"\" .";
    bool ok = detail::RunTarSilent(args);
    detail::RemoveTreeRecursive(stageDir);

    if (outMsg) {
        *outMsg = ok ? L"Exported .pryslo setup pack!" : L"Failed to export .pryslo setup pack.";
    }
    return ok;
}

// Safely imports a .pryslo setup bundle (strictly rejects any executable/script payloads)
inline bool ImportSetupPack(const wchar_t* srcPackPath, std::wstring* outMsg = nullptr)
{
    if (!srcPackPath || GetFileAttributesW(srcPackPath) == INVALID_FILE_ATTRIBUTES) {
        if (outMsg) *outMsg = L"Setup pack file not found.";
        return false;
    }

    wchar_t tmpBase[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpBase);
    std::wstring stageDir = std::wstring(tmpBase) + L"PrysloPackIn_" + std::to_wstring(GetTickCount64());
    CreateDirectoryW(stageDir.c_str(), nullptr);

    std::wstring args = L"-xf \"" + std::wstring(srcPackPath) + L"\" -C \"" + stageDir + L"\"";
    if (!detail::RunTarSilent(args)) {
        detail::RemoveTreeRecursive(stageDir);
        if (outMsg) *outMsg = L"Invalid or corrupted .pryslo setup pack.";
        return false;
    }

    if (detail::HasDisallowedExecutableRecursive(stageDir)) {
        detail::RemoveTreeRecursive(stageDir);
        if (outMsg) *outMsg = L"Blocked unsafe file inside .pryslo pack.";
        return false;
    }

    std::wstring setupJson = stageDir + L"\\setup.json";
    if (GetFileAttributesW(setupJson.c_str()) == INVALID_FILE_ATTRIBUTES) {
        detail::RemoveTreeRecursive(stageDir);
        if (outMsg) *outMsg = L"Missing setup.json inside .pryslo pack.";
        return false;
    }

    PrysloConfig cfg = LoadConfig(setupJson.c_str());
    std::wstring lockPackVid = stageDir + L"\\lock_wallpaper.mp4";
    std::wstring deskPackVid = stageDir + L"\\desktop_wallpaper.mp4";

    if (cfg.lock.videoPath == L"pack://lock_wallpaper.mp4" &&
        GetFileAttributesW(lockPackVid.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        ApplyLockWallpaperSource(lockPackVid.c_str(), false);
        auto latest = LoadConfig();
        cfg.lock.videoPath = latest.lock.videoPath;
    } else if (IsSceneUri(cfg.lock.videoPath)) {
        ApplyLockWallpaperSource(cfg.lock.videoPath.c_str(), false);
    }

    if (!cfg.desktopExtra.syncWithLock && cfg.desktop.videoPath == L"pack://desktop_wallpaper.mp4" &&
        GetFileAttributesW(deskPackVid.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        ApplyDesktopWallpaperSource(deskPackVid.c_str(), nullptr, false);
        auto latest = LoadConfig();
        cfg.desktop.videoPath = latest.desktop.videoPath;
    } else if (!cfg.desktopExtra.syncWithLock && IsSceneUri(cfg.desktop.videoPath)) {
        ApplyDesktopWallpaperSource(cfg.desktop.videoPath.c_str(), nullptr, false);
    }

    SaveConfig(cfg);
    NotifyDesktopReload();
    detail::RemoveTreeRecursive(stageDir);

    if (outMsg) *outMsg = L"Imported .pryslo setup pack!";
    return true;
}

} // namespace Pryslo
