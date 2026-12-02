#pragma once

#include "../common/Config.h"
#include "../common/JsonConfig.h"
#include "../common/SceneCatalog.h"
#include "../common/SecurityHelper.h"
#include "../common/ThemePackHelper.h"
#include "../common/VideoPicker.h"
#include "../common/VirtualDesktopHelper.h"
#include "../common/WallpaperActions.h"

#include <windows.h>
#include <psapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <vector>

namespace PrysloUi {

struct MonitorRow {
    std::wstring device;
    long width = 0;
    long height = 0;
    bool primary = false;
};

struct LibraryItem {
    std::wstring name;
    std::wstring path;
    bool isScene = false;
    std::wstring badge;
    std::wstring subtitle;
};

struct StudioState {
    Pryslo::PrysloConfig config;
    bool serviceRunning = false;
    std::wstring serviceState = L"Not Installed";
    DWORD lockPid = 0;
    bool lockAttached = false;
    DWORD desktopPid = 0;
    double desktopMemMB = 0.0;
    bool acPower = true;
    bool batterySaver = false;

    std::vector<MonitorRow> monitors;
    std::vector<Pryslo::VirtualDesktopInfo> virtualDesktops;
    std::vector<LibraryItem> library;

    std::wstring lockPreviewPath;
    std::wstring desktopPreviewPath;

    std::wstring logPayload;
    std::wstring logDesktop;
    std::wstring logService;

    static std::wstring BaseName(const std::wstring& path)
    {
        if (path.empty()) return L"";
        size_t pos = path.find_last_of(L"\\/");
        return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
    }

    static double GetProcessWorkingSetMB(DWORD pid)
    {
        if (pid == 0) return 0.0;
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
        if (!hProc) return 0.0;
        PROCESS_MEMORY_COUNTERS pmc{};
        double mb = 0.0;
        if (GetProcessMemoryInfo(hProc, &pmc, sizeof(pmc))) {
            mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        }
        CloseHandle(hProc);
        return mb;
    }

    static std::wstring ReadLogTail(const wchar_t* path, size_t maxBytes = 16384)
    {
        HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return L"(empty)";
        LARGE_INTEGER sz{};
        GetFileSizeEx(hFile, &sz);
        if (sz.QuadPart <= 0) {
            CloseHandle(hFile);
            return L"(empty)";
        }
        LONGLONG start = (sz.QuadPart > static_cast<LONGLONG>(maxBytes)) ? (sz.QuadPart - static_cast<LONGLONG>(maxBytes)) : 0;
        LARGE_INTEGER li{};
        li.QuadPart = start;
        SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN);
        DWORD toRead = static_cast<DWORD>(sz.QuadPart - start);
        std::string utf8(toRead, '\0');
        DWORD got = 0;
        ReadFile(hFile, utf8.data(), toRead, &got, nullptr);
        CloseHandle(hFile);
        utf8.resize(got);
        std::wstring w = Pryslo::detail::Utf8ToWide(utf8);
        return w.empty() ? L"(empty)" : w;
    }

    static std::wstring FirstFolderPreview(const Pryslo::SurfaceSettings& surf)
    {
        if (surf.sourceMode == L"folder" && !surf.folderPath.empty()) {
            auto files = Pryslo::EnumerateFolderVideos(surf.folderPath);
            if (!files.empty()) return files.front();
        }
        return surf.videoPath;
    }

    void Refresh(bool includeLogsAndLibrary = true)
    {
        config = Pryslo::LoadConfig();
        DWORD mySid = Pryslo::GetCurrentSessionId();
        lockPid = Pryslo::FindProcessIdByName(L"LockApp.exe", nullptr, mySid);
        lockAttached = (lockPid != 0) && Pryslo::IsModuleLoadedInProcess(lockPid, Pryslo::kPayloadDllName);
        desktopPid = Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName, nullptr, mySid);
        desktopMemMB = GetProcessWorkingSetMB(desktopPid);

        serviceRunning = false;
        serviceState = L"Not Installed";
        if (SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
            if (SC_HANDLE hSvc = OpenServiceW(hScm, Pryslo::kServiceName, SERVICE_QUERY_STATUS)) {
                SERVICE_STATUS ss{};
                if (QueryServiceStatus(hSvc, &ss)) {
                    serviceRunning = (ss.dwCurrentState == SERVICE_RUNNING);
                    serviceState = serviceRunning ? L"Running (Boot Auto-Start)" : L"Installed (Stopped)";
                }
                CloseServiceHandle(hSvc);
            }
            CloseServiceHandle(hScm);
        }

        SYSTEM_POWER_STATUS sps{};
        GetSystemPowerStatus(&sps);
        acPower = (sps.ACLineStatus == 1);
        batterySaver = (sps.SystemStatusFlag == 1);

        lockPreviewPath = FirstFolderPreview(config.lock);
        desktopPreviewPath = config.desktopExtra.syncWithLock ? lockPreviewPath : FirstFolderPreview(config.desktop);

        monitors.clear();
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hMon, &mi)) {
                auto* list = reinterpret_cast<std::vector<MonitorRow>*>(lp);
                list->push_back({
                    mi.szDevice,
                    mi.rcMonitor.right - mi.rcMonitor.left,
                    mi.rcMonitor.bottom - mi.rcMonitor.top,
                    (mi.dwFlags & MONITORINFOF_PRIMARY) != 0
                });
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&monitors));

        virtualDesktops = Pryslo::EnumerateVirtualDesktops();

        if (includeLogsAndLibrary) {
            RefreshLibrary();
            RefreshLogs();
        }
    }

    void RefreshLibrary()
    {
        library.clear();
        for (const auto& sc : Pryslo::kBuiltInScenes) {
            library.push_back({ sc.title, sc.uri, true, sc.badge, sc.subtitle });
        }

        auto addUnique = [&](const std::wstring& p) {
            if (p.empty() || Pryslo::IsSceneUri(p) || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return;
            for (auto const& ex : library) {
                if (_wcsicmp(ex.path.c_str(), p.c_str()) == 0) return;
            }
            library.push_back({ BaseName(p), p, false, L"", L"" });
        };

        PWSTR vidDir = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &vidDir)) && vidDir) {
            for (auto const& v : Pryslo::EnumerateFolderVideos(vidDir)) addUnique(v);
            CoTaskMemFree(vidDir);
        }
        for (auto const& v : Pryslo::EnumerateFolderVideos(Pryslo::kDataDir)) {
            if (_wcsicmp(v.c_str(), Pryslo::kLockVideoPath) == 0 ||
                _wcsicmp(v.c_str(), Pryslo::kDesktopVideoPath) == 0) continue;
            addUnique(v);
        }
        if (!config.lock.folderPath.empty()) {
            for (auto const& v : Pryslo::EnumerateFolderVideos(config.lock.folderPath)) addUnique(v);
        }
        if (!config.desktop.folderPath.empty()) {
            for (auto const& v : Pryslo::EnumerateFolderVideos(config.desktop.folderPath)) addUnique(v);
        }
        addUnique(config.lock.videoPath);
        addUnique(config.desktop.videoPath);
    }

    void RefreshLogs()
    {
        logPayload = ReadLogTail(Pryslo::kPayloadLogPath);
        logDesktop = ReadLogTail(Pryslo::kDesktopLogPath);
        logService = ReadLogTail(Pryslo::kServiceLogPath);
    }

    void SaveAndNotify()
    {
        Pryslo::SaveConfig(config);
        if (Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName, nullptr, Pryslo::GetCurrentSessionId()) != 0) {
            Pryslo::NotifyDesktopReload();
        } else if (config.desktop.enabled || config.desktopExtra.syncWithLock) {
            Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName);
        }
        lockPreviewPath = FirstFolderPreview(config.lock);
        desktopPreviewPath = config.desktopExtra.syncWithLock ? lockPreviewPath : FirstFolderPreview(config.desktop);
    }

    static std::wstring ApplyTargetStatic(const std::wstring& target, const std::wstring& path, const std::wstring& keyOrMon = L"")
    {
        std::wstring msg;
        if (target == L"lock") {
            Pryslo::ApplyLockWallpaperSource(path.c_str(), false, &msg);
        } else if (target == L"desktop") {
            Pryslo::ApplyDesktopWallpaperSource(path.c_str(), nullptr, false, &msg);
        } else if (target == L"monitor") {
            Pryslo::ApplyDesktopWallpaperSource(path.c_str(), keyOrMon.c_str(), false, &msg);
        } else if (target == L"vdesktop") {
            auto cfg = Pryslo::LoadConfig();
            cfg.desktop.enabled = true;
            cfg.desktopExtra.syncWithLock = false;
            cfg.desktopExtra.virtualDesktopVideos[keyOrMon] = path;
            Pryslo::SaveConfig(cfg);
            if (Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName, nullptr, Pryslo::GetCurrentSessionId()) != 0) {
                Pryslo::NotifyDesktopReload();
            } else {
                Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName);
            }
            msg = L"Assigned wallpaper to Virtual Desktop!";
        } else if (target == L"both") {
            Pryslo::ApplyLockWallpaperSource(path.c_str(), false, &msg);
            Pryslo::ApplyDesktopWallpaperSource(path.c_str(), nullptr, false, &msg);
            msg = L"Applied video to Lock Screen + Desktop!";
        }
        return msg;
    }

    std::wstring ApplyTarget(const std::wstring& target, const std::wstring& path, const std::wstring& keyOrMon = L"")
    {
        std::wstring msg = ApplyTargetStatic(target, path, keyOrMon);
        Refresh(true);
        return msg;
    }

    static std::wstring ShowOpenDialog(HWND owner, bool folderMode)
    {
        Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
            return {};
        }
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        opts |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
        if (folderMode) {
            opts |= FOS_PICKFOLDERS;
            dlg->SetTitle(L"Select Wallpaper Playlist Folder");
        } else {
            opts |= FOS_FILEMUSTEXIST;
            static const COMDLG_FILTERSPEC filters[] = {
                { L"Video Wallpapers (*.mp4;*.mkv;*.mov;*.webm;*.wmv)", L"*.mp4;*.mkv;*.mov;*.webm;*.wmv" },
                { L"All Files (*.*)", L"*.*" }
            };
            dlg->SetFileTypes(ARRAYSIZE(filters), filters);
            dlg->SetTitle(L"Select Live Wallpaper Video");
        }
        dlg->SetOptions(opts);
        if (SUCCEEDED(dlg->Show(owner))) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR pszPath = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                    std::wstring out(pszPath);
                    CoTaskMemFree(pszPath);
                    return out;
                }
            }
        }
        return {};
    }

    static std::wstring ShowPackDialog(HWND owner, bool saveMode)
    {
        if (saveMode) {
            Microsoft::WRL::ComPtr<IFileSaveDialog> dlg;
            if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
            static const COMDLG_FILTERSPEC filters[] = {
                { L"Pryslo Setup Pack (*.pryslo)", L"*.pryslo" }
            };
            dlg->SetFileTypes(ARRAYSIZE(filters), filters);
            dlg->SetDefaultExtension(L"pryslo");
            dlg->SetFileName(L"my-pryslo-setup.pryslo");
            dlg->SetTitle(L"Export Pryslo Setup Pack");
            if (SUCCEEDED(dlg->Show(owner))) {
                Microsoft::WRL::ComPtr<IShellItem> item;
                if (SUCCEEDED(dlg->GetResult(&item))) {
                    PWSTR p = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                        std::wstring out(p);
                        CoTaskMemFree(p);
                        return out;
                    }
                }
            }
            return {};
        }
        Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
        static const COMDLG_FILTERSPEC filters[] = {
            { L"Pryslo Setup Pack (*.pryslo)", L"*.pryslo" }
        };
        dlg->SetFileTypes(ARRAYSIZE(filters), filters);
        dlg->SetTitle(L"Import Pryslo Setup Pack");
        if (SUCCEEDED(dlg->Show(owner))) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    std::wstring out(p);
                    CoTaskMemFree(p);
                    return out;
                }
            }
        }
        return {};
    }

    static bool CreateLnkFile(const std::wstring& lnkPath, const std::wstring& exePath, const std::wstring& workDir)
    {
        Microsoft::WRL::ComPtr<IShellLinkW> link;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
            return false;
        }
        link->SetPath(exePath.c_str());
        link->SetWorkingDirectory(workDir.c_str());
        link->SetDescription(L"Pryslo Studio - Hardware-Accelerated Live Wallpapers");
        link->SetIconLocation(exePath.c_str(), 0);
        Microsoft::WRL::ComPtr<IPersistFile> pf;
        if (FAILED(link.As(&pf))) return false;
        return SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE));
    }

    static std::wstring CreateShortcuts()
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring workDir(exePath);
        size_t sl = workDir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) workDir.resize(sl);

        int okCount = 0;
        wchar_t dir[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, SHGFP_TYPE_CURRENT, dir))) {
            if (CreateLnkFile(std::wstring(dir) + L"\\Pryslo Studio.lnk", exePath, workDir)) ++okCount;
        }
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROGRAMS, nullptr, SHGFP_TYPE_CURRENT, dir))) {
            if (CreateLnkFile(std::wstring(dir) + L"\\Pryslo Studio.lnk", exePath, workDir)) ++okCount;
        }
        return okCount > 0 ? L"Added Pryslo Studio shortcuts to Desktop & Start Menu!" : L"Failed creating shortcuts.";
    }
};

} // namespace PrysloUi
