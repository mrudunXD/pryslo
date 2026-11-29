#include "../common/Config.h"
#include "../common/JsonConfig.h"
#include "../common/PosterHelper.h"
#include "../common/ResourceIds.h"
#include "../common/SecurityHelper.h"
#include "../common/VideoPicker.h"
#include "../common/WallpaperActions.h"
#include "../common/VirtualDesktopHelper.h"

#include <windows.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl.h>
#include <WebView2.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

// Thread-safe read-only IStream slice for HTTP 206 byte-range video streaming in WebView2
class SlicedStream final : public IStream {
public:
    SlicedStream(ComPtr<IStream> inner, ULONGLONG start, ULONGLONG length,
                 std::shared_ptr<std::mutex> sharedMutex = std::make_shared<std::mutex>())
        : m_ref(1), m_inner(std::move(inner)), m_mutex(std::move(sharedMutex)),
          m_start(start), m_length(length), m_pos(0)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ISequentialStream || riid == IID_IStream) {
            *ppv = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++m_ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG c = static_cast<ULONG>(--m_ref);
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE Read(void* pv, ULONG cb, ULONG* pcbRead) override
    {
        std::lock_guard<std::mutex> lk(*m_mutex);
        if (m_pos >= m_length) {
            if (pcbRead) *pcbRead = 0;
            return S_FALSE;
        }
        LARGE_INTEGER abs{};
        abs.QuadPart = static_cast<LONGLONG>(m_start + m_pos);
        HRESULT seekHr = m_inner->Seek(abs, STREAM_SEEK_SET, nullptr);
        if (FAILED(seekHr)) {
            if (pcbRead) *pcbRead = 0;
            return seekHr;
        }
        ULONGLONG rem = m_length - m_pos;
        ULONG toRead = static_cast<ULONG>(std::min<ULONGLONG>(cb, rem));
        ULONG got = 0;
        HRESULT hr = m_inner->Read(pv, toRead, &got);
        m_pos += got;
        if (pcbRead) *pcbRead = got;
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }

    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER dlibMove, DWORD dwOrigin, ULARGE_INTEGER* plibNewPosition) override
    {
        std::lock_guard<std::mutex> lk(*m_mutex);
        LONGLONG next = static_cast<LONGLONG>(m_pos);
        if (dwOrigin == STREAM_SEEK_SET) next = dlibMove.QuadPart;
        else if (dwOrigin == STREAM_SEEK_CUR) next += dlibMove.QuadPart;
        else if (dwOrigin == STREAM_SEEK_END) next = static_cast<LONGLONG>(m_length) + dlibMove.QuadPart;
        else return STG_E_INVALIDFUNCTION;

        if (next < 0) next = 0;
        m_pos = static_cast<ULONGLONG>(next);
        if (plibNewPosition) plibNewPosition->QuadPart = m_pos;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE Stat(STATSTG* pstatstg, DWORD /*grfStatFlag*/) override
    {
        if (!pstatstg) return E_POINTER;
        ZeroMemory(pstatstg, sizeof(*pstatstg));
        pstatstg->type = STGTY_STREAM;
        pstatstg->cbSize.QuadPart = m_length;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IStream** ppstm) override
    {
        if (!ppstm) return E_POINTER;
        std::lock_guard<std::mutex> lk(*m_mutex);
        auto* s = new SlicedStream(m_inner, m_start, m_length, m_mutex);
        s->m_pos = m_pos;
        *ppstm = s;
        return S_OK;
    }

private:
    std::atomic<LONG> m_ref;
    ComPtr<IStream> m_inner;
    std::shared_ptr<std::mutex> m_mutex;
    ULONGLONG m_start;
    ULONGLONG m_length;
    ULONGLONG m_pos;
};

HWND g_hwnd = nullptr;
ComPtr<ICoreWebView2Environment> g_env;
ComPtr<ICoreWebView2Controller> g_ctrl;
ComPtr<ICoreWebView2> g_wv;

std::string LoadEmbeddedUiHtml()
{
    HRSRC hRes = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_UI_HTML), RT_RCDATA);
    if (hRes) {
        HGLOBAL hMem = LoadResource(nullptr, hRes);
        if (hMem) {
            DWORD sz = SizeofResource(nullptr, hRes);
            const char* data = static_cast<const char*>(LockResource(hMem));
            if (data && sz > 0) {
                return std::string(data, sz);
            }
        }
    }
    return "<html><body style='background:#0b0f19;color:#fff;font-family:sans-serif;padding:24px'>Missing IDR_UI_HTML resource.</body></html>";
}

std::wstring UrlDecodeUtf8(const std::wstring& in)
{
    std::string raw;
    raw.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == L'%' && i + 2 < in.size()) {
            wchar_t hex[3] = { in[i + 1], in[i + 2], 0 };
            raw.push_back(static_cast<char>(wcstoul(hex, nullptr, 16)));
            i += 2;
        } else if (in[i] == L'+') {
            raw.push_back(' ');
        } else if (in[i] < 0x80) {
            raw.push_back(static_cast<char>(in[i]));
        } else {
            raw += Pryslo::detail::WideToUtf8(std::wstring(1, in[i]));
        }
    }
    return Pryslo::detail::Utf8ToWide(raw);
}

std::wstring ReadLogTail(const wchar_t* path, size_t maxBytes = 8192)
{
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return L"(no log file yet)";

    LARGE_INTEGER sz{};
    GetFileSizeEx(hFile, &sz);
    if (sz.QuadPart <= 0) {
        CloseHandle(hFile);
        return L"(empty)";
    }

    LONGLONG offset = (sz.QuadPart > static_cast<LONGLONG>(maxBytes)) ? (sz.QuadPart - maxBytes) : 0;
    if (offset > 0) {
        LARGE_INTEGER li{};
        li.QuadPart = offset;
        SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN);
    }

    DWORD toRead = static_cast<DWORD>(sz.QuadPart - offset);
    std::string buf(toRead, '\0');
    DWORD got = 0;
    ReadFile(hFile, buf.data(), toRead, &got, nullptr);
    buf.resize(got);
    CloseHandle(hFile);

    if (offset > 0) {
        size_t nl = buf.find('\n');
        if (nl != std::string::npos) buf = buf.substr(nl + 1);
    }
    return Pryslo::detail::Utf8ToWide(buf);
}

std::wstring FirstFolderPreview(const Pryslo::SurfaceSettings& s)
{
    if (s.sourceMode == L"folder" && !s.folderPath.empty()) {
        auto vids = Pryslo::EnumerateFolderVideos(s.folderPath);
        if (!vids.empty()) return vids[0];
    }
    return s.videoPath;
}

double GetProcessWorkingSetMB(DWORD pid)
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

std::vector<std::wstring> DiscoverLibraryVideos(const Pryslo::PrysloConfig& cfg)
{
    std::vector<std::wstring> results;
    auto addUnique = [&](const std::wstring& p) {
        if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        for (auto const& ex : results) {
            if (_wcsicmp(ex.c_str(), p.c_str()) == 0) return;
        }
        results.push_back(p);
    };

    PWSTR vidDir = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &vidDir)) && vidDir) {
        for (auto const& v : Pryslo::EnumerateFolderVideos(vidDir)) addUnique(v);
        CoTaskMemFree(vidDir);
    }
    for (auto const& v : Pryslo::EnumerateFolderVideos(Pryslo::kDataDir)) {
        if (_wcsicmp(v.c_str(), Pryslo::kLockVideoPath) == 0 ||
            _wcsicmp(v.c_str(), Pryslo::kDesktopVideoPath) == 0)
        {
            continue;
        }
        addUnique(v);
    }
    if (!cfg.lock.folderPath.empty()) {
        for (auto const& v : Pryslo::EnumerateFolderVideos(cfg.lock.folderPath)) addUnique(v);
    }
    if (!cfg.desktop.folderPath.empty()) {
        for (auto const& v : Pryslo::EnumerateFolderVideos(cfg.desktop.folderPath)) addUnique(v);
    }
    addUnique(cfg.lock.videoPath);
    addUnique(cfg.desktop.videoPath);
    return results;
}

std::string BuildStatePayloadJson()
{
    auto cfg = Pryslo::LoadConfig();
    DWORD lockPid = Pryslo::FindProcessIdByName(L"LockApp.exe");
    bool lockAttached = (lockPid != 0) && Pryslo::IsModuleLoadedInProcess(lockPid, Pryslo::kPayloadDllName);
    DWORD deskPid = Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName);
    double deskMb = GetProcessWorkingSetMB(deskPid);

    bool svcRunning = false;
    std::wstring svcState = L"Not Installed";
    if (SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE hSvc = OpenServiceW(hScm, Pryslo::kServiceName, SERVICE_QUERY_STATUS)) {
            SERVICE_STATUS ss{};
            if (QueryServiceStatus(hSvc, &ss)) {
                svcRunning = (ss.dwCurrentState == SERVICE_RUNNING);
                svcState = svcRunning ? L"Running (Boot Auto-Start)" : L"Installed (Stopped)";
            }
            CloseServiceHandle(hSvc);
        }
        CloseServiceHandle(hScm);
    }

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);

    struct MonRow { std::wstring dev; long w; long h; bool primary; };
    std::vector<MonRow> mons;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            auto* list = reinterpret_cast<std::vector<MonRow>*>(lp);
            list->push_back({
                mi.szDevice,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                (mi.dwFlags & MONITORINFOF_PRIMARY) != 0
            });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&mons));

    auto lib = DiscoverLibraryVideos(cfg);
    std::wstring lockPreview = FirstFolderPreview(cfg.lock);
    std::wstring deskPreview = FirstFolderPreview(cfg.desktop);

    using Pryslo::detail::EscapeJson;
    std::ostringstream os;
    os << "{\"type\":\"state\",\"payload\":{";

    // config object
    os << "\"config\":{";
    os << "\"lock\":{";
    Pryslo::detail::WriteSurfaceJson(os, cfg.lock, nullptr);
    os << ",\"previewPath\":\"" << EscapeJson(lockPreview) << "\"},";

    os << "\"desktop\":{";
    Pryslo::detail::WriteSurfaceJson(os, cfg.desktop, &cfg.desktopExtra);
    os << ",\"previewPath\":\"" << EscapeJson(deskPreview) << "\"},";

    os << "\"power\":{"
       << "\"pauseOnBatterySaver\":" << (cfg.power.pauseOnBatterySaver ? "true" : "false") << ","
       << "\"pauseOnBattery\":" << (cfg.power.pauseOnBattery ? "true" : "false") << ","
       << "\"batteryFpsCap\":" << cfg.power.batteryFpsCap << ","
       << "\"pauseOnDisplayOff\":" << (cfg.power.pauseOnDisplayOff ? "true" : "false")
       << "}},";

    // status object
    os << "\"status\":{"
       << "\"serviceRunning\":" << (svcRunning ? "true" : "false") << ","
       << "\"serviceState\":\"" << EscapeJson(svcState) << "\","
       << "\"lockPid\":" << lockPid << ","
       << "\"lockAttached\":" << (lockAttached ? "true" : "false") << ","
       << "\"desktopPid\":" << deskPid << ","
       << "\"desktopMemMB\":" << deskMb << ","
       << "\"acPower\":" << (sps.ACLineStatus == 1 ? "true" : "false") << ","
       << "\"batterySaver\":" << (sps.SystemStatusFlag == 1 ? "true" : "false")
       << "},";

    // monitors array
    os << "\"monitors\":[";
    for (size_t i = 0; i < mons.size(); ++i) {
        if (i) os << ",";
        os << "{\"device\":\"" << EscapeJson(mons[i].dev) << "\","
           << "\"width\":" << mons[i].w << ","
           << "\"height\":" << mons[i].h << ","
           << "\"primary\":" << (mons[i].primary ? "true" : "false") << "}";
    }
    os << "],";

    // virtualDesktops array
    auto vds = Pryslo::EnumerateVirtualDesktops();
    os << "\"virtualDesktops\":[";
    for (size_t i = 0; i < vds.size(); ++i) {
        if (i) os << ",";
        os << "{\"id\":\"" << EscapeJson(vds[i].id) << "\","
           << "\"name\":\"" << EscapeJson(vds[i].name) << "\","
           << "\"active\":" << (vds[i].active ? "true" : "false") << "}";
    }
    os << "],";

    // library array
    os << "\"library\":[";
    for (size_t i = 0; i < lib.size(); ++i) {
        if (i) os << ",";
        const wchar_t* namePart = PathFindFileNameW(lib[i].c_str());
        os << "{\"name\":\"" << EscapeJson(namePart ? namePart : lib[i]) << "\","
           << "\"path\":\"" << EscapeJson(lib[i]) << "\"}";
    }
    os << "],";

    // logs
    os << "\"logs\":{"
       << "\"payload\":\"" << EscapeJson(ReadLogTail(Pryslo::kPayloadLogPath)) << "\","
       << "\"desktop\":\"" << EscapeJson(ReadLogTail(Pryslo::kDesktopLogPath)) << "\","
       << "\"service\":\"" << EscapeJson(ReadLogTail(Pryslo::kServiceLogPath)) << "\""
       << "}";

    os << "}}";
    return os.str();
}

void SendStateToUi()
{
    if (!g_wv) return;
    std::wstring wjson = Pryslo::detail::Utf8ToWide(BuildStatePayloadJson());
    g_wv->PostWebMessageAsJson(wjson.c_str());
}

void SendToastToUi(const std::wstring& text)
{
    if (!g_wv) return;
    std::string j = "{\"type\":\"toast\",\"text\":\"" + Pryslo::detail::EscapeJson(text) + "\"}";
    std::wstring w = Pryslo::detail::Utf8ToWide(j);
    g_wv->PostWebMessageAsJson(w.c_str());
}

std::wstring ShowOpenDialog(bool folderMode)
{
    ComPtr<IFileOpenDialog> dlg;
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

    if (SUCCEEDED(dlg->Show(g_hwnd))) {
        ComPtr<IShellItem> item;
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

bool CreateLnkFile(const std::wstring& lnkPath, const std::wstring& exePath, const std::wstring& workDir)
{
    ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        return false;
    }
    link->SetPath(exePath.c_str());
    link->SetWorkingDirectory(workDir.c_str());
    link->SetDescription(L"Pryslo Studio - Hardware-Accelerated Live Wallpapers");
    link->SetIconLocation(exePath.c_str(), 0);

    ComPtr<IPersistFile> pf;
    if (FAILED(link.As(&pf))) return false;
    return SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE));
}

void HandleCreateShortcuts()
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
    SendToastToUi(okCount > 0 ? L"Added Pryslo Studio shortcuts to Desktop & Start Menu!" : L"Failed creating shortcuts.");
}

void HandleApplyTarget(const std::wstring& target, const std::wstring& path, const std::wstring& monitor)
{
    std::wstring msg;
    if (target == L"lock") {
        Pryslo::ApplyLockWallpaperSource(path.c_str(), false, &msg);
    } else if (target == L"desktop") {
        Pryslo::ApplyDesktopWallpaperSource(path.c_str(), nullptr, false, &msg);
    } else if (target == L"monitor") {
        Pryslo::ApplyDesktopWallpaperSource(path.c_str(), monitor.c_str(), false, &msg);
    } else if (target == L"vdesktop") {
        auto cfg = Pryslo::LoadConfig();
        cfg.desktop.enabled = true;
        cfg.desktopExtra.syncWithLock = false;
        cfg.desktopExtra.virtualDesktopVideos[monitor] = path;
        Pryslo::SaveConfig(cfg);
        if (Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName) != 0) Pryslo::NotifyDesktopReload();
        else Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName);
        msg = L"Assigned wallpaper to Virtual Desktop!";
    } else if (target == L"both") {
        Pryslo::ApplyLockWallpaperSource(path.c_str(), false, &msg);
        Pryslo::ApplyDesktopWallpaperSource(path.c_str(), nullptr, false, &msg);
        msg = L"Applied video to Lock Screen + Desktop!";
    }
    SendStateToUi();
    if (!msg.empty()) SendToastToUi(msg);
}

void HandleSaveConfigJson(const std::string& jsonMsg)
{
    std::string cfgObj = Pryslo::detail::ExtractSection(jsonMsg, "config");
    if (cfgObj.empty()) return;

    Pryslo::PrysloConfig next = Pryslo::LoadConfig();
    std::string lockSec = Pryslo::detail::ExtractSection(cfgObj, "lock");
    std::string deskSec = Pryslo::detail::ExtractSection(cfgObj, "desktop");
    std::string powSec  = Pryslo::detail::ExtractSection(cfgObj, "power");

    Pryslo::detail::ParseSurface(lockSec, next.lock);
    Pryslo::detail::ParseSurface(deskSec, next.desktop);
    if (!deskSec.empty()) {
        next.desktopExtra.syncWithLock      = Pryslo::detail::GetJsonBool(deskSec, "syncWithLock", next.desktopExtra.syncWithLock);
        next.desktopExtra.pauseOnFullscreen = Pryslo::detail::GetJsonBool(deskSec, "pauseOnFullscreen", next.desktopExtra.pauseOnFullscreen);
        next.desktopExtra.pauseOnMaximized  = Pryslo::detail::GetJsonBool(deskSec, "pauseOnMaximized", next.desktopExtra.pauseOnMaximized);
        next.desktopExtra.pauseApps            = Pryslo::detail::GetJsonString(deskSec, "pauseApps", next.desktopExtra.pauseApps);
        next.desktopExtra.preferIntegratedGpu  = Pryslo::detail::GetJsonBool(deskSec, "preferIntegratedGpu", next.desktopExtra.preferIntegratedGpu);
        next.desktopExtra.oledIdleMinutes      = Pryslo::detail::GetJsonInt(deskSec, "oledIdleMinutes", next.desktopExtra.oledIdleMinutes);
        next.desktopExtra.oledPixelShift       = Pryslo::detail::GetJsonBool(deskSec, "oledPixelShift", next.desktopExtra.oledPixelShift);
        next.desktopExtra.autoMuteOnOtherAudio = Pryslo::detail::GetJsonBool(deskSec, "autoMuteOnOtherAudio", next.desktopExtra.autoMuteOnOtherAudio);
        next.desktopExtra.parallaxStrength     = Pryslo::detail::GetJsonDouble(deskSec, "parallaxStrength", next.desktopExtra.parallaxStrength);
        next.desktopExtra.visualizerEnabled    = Pryslo::detail::GetJsonBool(deskSec, "visualizerEnabled", next.desktopExtra.visualizerEnabled);
        next.desktopExtra.visualizerOpacity    = Pryslo::detail::GetJsonDouble(deskSec, "visualizerOpacity", next.desktopExtra.visualizerOpacity);
        next.desktopExtra.widgetEnabled        = Pryslo::detail::GetJsonBool(deskSec, "widgetEnabled", next.desktopExtra.widgetEnabled);
        next.desktopExtra.widgetShowClock      = Pryslo::detail::GetJsonBool(deskSec, "widgetShowClock", next.desktopExtra.widgetShowClock);
        next.desktopExtra.widgetShowStats      = Pryslo::detail::GetJsonBool(deskSec, "widgetShowStats", next.desktopExtra.widgetShowStats);
        Pryslo::detail::ParseStringMapSection(deskSec, "monitors", next.desktopExtra.monitorVideos);
        Pryslo::detail::ParseStringMapSection(deskSec, "virtualDesktops", next.desktopExtra.virtualDesktopVideos);
    }
    if (!powSec.empty()) {
        next.power.pauseOnBatterySaver = Pryslo::detail::GetJsonBool(powSec, "pauseOnBatterySaver", next.power.pauseOnBatterySaver);
        next.power.pauseOnBattery      = Pryslo::detail::GetJsonBool(powSec, "pauseOnBattery", next.power.pauseOnBattery);
        next.power.batteryFpsCap       = Pryslo::detail::GetJsonInt(powSec, "batteryFpsCap", next.power.batteryFpsCap);
        next.power.pauseOnDisplayOff   = Pryslo::detail::GetJsonBool(powSec, "pauseOnDisplayOff", next.power.pauseOnDisplayOff);
    }

    Pryslo::SaveConfig(next);
    if (Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName) != 0) {
        Pryslo::NotifyDesktopReload();
    } else if (next.desktop.enabled || next.desktopExtra.syncWithLock) {
        Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName);
    }
}

void HandleWebMessage(const std::wstring& rawMsgW, const std::wstring& droppedPath = L"")
{
    std::string msg = Pryslo::detail::WideToUtf8(rawMsgW);
    size_t pos = 0;
    Pryslo::detail::SkipWs(msg, pos);
    if (pos < msg.size() && msg[pos] == '"') {
        std::string unwrapped;
        if (Pryslo::detail::ReadJsonStringToken(msg, pos, unwrapped)) {
            msg = std::move(unwrapped);
        }
    }
    std::wstring type = Pryslo::detail::GetJsonString(msg, "type", L"");

    if (type == L"getState") {
        SendStateToUi();
    } else if (type == L"dropApply") {
        std::wstring target = Pryslo::detail::GetJsonString(msg, "target", L"both");
        std::wstring mon = Pryslo::detail::GetJsonString(msg, "monitor", L"");
        std::wstring path = droppedPath.empty() ? Pryslo::detail::GetJsonString(msg, "path", L"") : droppedPath;
        if (path.empty()) {
            SendToastToUi(L"Could not read dropped file path.");
            return;
        }
        DWORD attrs = GetFileAttributesW(path.c_str());
        bool isDir = (attrs != INVALID_FILE_ATTRIBUTES) && (attrs & FILE_ATTRIBUTE_DIRECTORY);
        if (isDir || Pryslo::IsSupportedVideoExtension(path)) {
            HandleApplyTarget(target, path, mon);
        } else {
            SendToastToUi(L"Drop a video (.mp4, .mkv, .webm) or folder.");
        }
    } else if (type == L"browseFile" || type == L"browseFolder") {
        std::wstring target = Pryslo::detail::GetJsonString(msg, "target", L"both");
        std::wstring mon = Pryslo::detail::GetJsonString(msg, "monitor", L"");
        std::wstring picked = ShowOpenDialog(type == L"browseFolder");
        if (!picked.empty()) {
            HandleApplyTarget(target, picked, mon);
        }
    } else if (type == L"applyVideo") {
        std::wstring target = Pryslo::detail::GetJsonString(msg, "target", L"both");
        std::wstring path = Pryslo::detail::GetJsonString(msg, "path", L"");
        std::wstring mon = Pryslo::detail::GetJsonString(msg, "monitor", L"");
        if (!path.empty()) HandleApplyTarget(target, path, mon);
    } else if (type == L"clearMonitor") {
        std::wstring mon = Pryslo::detail::GetJsonString(msg, "monitor", L"");
        auto cfg = Pryslo::LoadConfig();
        cfg.desktopExtra.monitorVideos.erase(mon);
        Pryslo::SaveConfig(cfg);
        Pryslo::NotifyDesktopReload();
        SendStateToUi();
        SendToastToUi(L"Reset display to shared wallpaper.");
    } else if (type == L"clearVirtualDesktop") {
        std::wstring vd = Pryslo::detail::GetJsonString(msg, "vdesktop", L"");
        auto cfg = Pryslo::LoadConfig();
        cfg.desktopExtra.virtualDesktopVideos.erase(vd);
        Pryslo::SaveConfig(cfg);
        Pryslo::NotifyDesktopReload();
        SendStateToUi();
        SendToastToUi(L"Reset Virtual Desktop to shared wallpaper.");
    } else if (type == L"clearSurface") {
        std::wstring target = Pryslo::detail::GetJsonString(msg, "target", L"both");
        auto cfg = Pryslo::LoadConfig();
        if (target == L"lock" || target == L"both") {
            cfg.lock.enabled = false;
            cfg.lock.videoPath.clear();
            cfg.lock.folderPath.clear();
        }
        if (target == L"desktop" || target == L"both") {
            cfg.desktop.enabled = false;
            cfg.desktop.videoPath.clear();
            cfg.desktop.folderPath.clear();
            cfg.desktopExtra.syncWithLock = false;
        }
        Pryslo::SaveConfig(cfg);
        if (Pryslo::FindProcessIdByName(Pryslo::kDesktopExeName) != 0) {
            Pryslo::NotifyDesktopReload();
        }
        SendStateToUi();
        SendToastToUi(target == L"lock" ? L"Cleared Lock Screen wallpaper." :
                      target == L"desktop" ? L"Cleared Desktop wallpaper." :
                      L"Cleared all wallpapers.");
    } else if (type == L"saveConfig") {
        HandleSaveConfigJson(msg);
    } else if (type == L"desktopAction") {
        std::wstring act = Pryslo::detail::GetJsonString(msg, "action", L"");
        HWND hDesk = FindWindowW(Pryslo::kDesktopMsgClass, nullptr);
        if (act == L"start") {
            Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName);
            Sleep(250);
            SendToastToUi(L"Desktop engine started.");
        } else if (act == L"stop") {
            if (hDesk) PostMessageW(hDesk, Pryslo::WM_PRYSLO_QUIT, 0, 0);
            Sleep(250);
            SendToastToUi(L"Desktop engine stopped.");
        } else if (act == L"pause") {
            if (hDesk) PostMessageW(hDesk, Pryslo::WM_PRYSLO_PAUSE_TOGGLE, 0, 0);
            SendToastToUi(L"Toggled wallpaper playback.");
        } else if (act == L"next") {
            if (hDesk) PostMessageW(hDesk, Pryslo::WM_PRYSLO_NEXT_TRACK, 0, 0);
            SendToastToUi(L"Switched to next playlist video.");
        }
        SendStateToUi();
    } else if (type == L"serviceAction") {
        std::wstring act = Pryslo::detail::GetJsonString(msg, "action", L"");
        HWND targetHwnd = g_hwnd;
        std::thread([act, targetHwnd]() {
            std::wstring* outMsg = new std::wstring();
            Pryslo::RunElevatedServiceCommand(act == L"uninstall" ? L"--uninstall" : L"--install", outMsg);
            if (!PostMessageW(targetHwnd, WM_APP + 201, 0, reinterpret_cast<LPARAM>(outMsg))) {
                delete outMsg;
            }
        }).detach();
    } else if (type == L"createShortcuts") {
        HandleCreateShortcuts();
    } else if (type == L"dragWindow") {
        ReleaseCapture();
        SendMessageW(g_hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    } else if (type == L"winMin") {
        ShowWindow(g_hwnd, SW_MINIMIZE);
    } else if (type == L"winMax") {
        ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    } else if (type == L"winClose") {
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    }
}

void HandleMediaStreamRequest(ICoreWebView2WebResourceRequestedEventArgs* args)
{
    ComPtr<ICoreWebView2WebResourceRequest> req;
    if (FAILED(args->get_Request(&req))) return;

    PWSTR uriRaw = nullptr;
    if (FAILED(req->get_Uri(&uriRaw)) || !uriRaw) return;
    std::wstring uri(uriRaw);
    CoTaskMemFree(uriRaw);

    size_t qPos = uri.find(L"path=");
    if (qPos == std::wstring::npos) return;
    std::wstring filePath = UrlDecodeUtf8(uri.substr(qPos + 5));
    if (filePath.empty() || !Pryslo::IsSupportedVideoExtension(filePath)) return;

    ComPtr<IStream> fileStream;
    if (FAILED(SHCreateStreamOnFileEx(filePath.c_str(), STGM_READ | STGM_SHARE_DENY_NONE,
        FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &fileStream)))
    {
        return;
    }

    STATSTG st{};
    if (FAILED(fileStream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0) return;
    ULONGLONG total = st.cbSize.QuadPart;

    const wchar_t* mime = Pryslo::GetMimeTypeForVideo(filePath);

    ComPtr<ICoreWebView2HttpRequestHeaders> hdrs;
    PWSTR rangeVal = nullptr;
    bool hasRange = false;
    ULONGLONG start = 0;
    ULONGLONG end = total - 1;
    if (SUCCEEDED(req->get_Headers(&hdrs)) && SUCCEEDED(hdrs->GetHeader(L"Range", &rangeVal)) && rangeVal) {
        std::wstring r(rangeVal);
        CoTaskMemFree(rangeVal);
        if (r.rfind(L"bytes=", 0) == 0) {
            std::wstring spec = r.substr(6);
            size_t dash = spec.find(L'-');
            if (dash != std::wstring::npos) {
                std::wstring s1 = spec.substr(0, dash);
                std::wstring s2 = spec.substr(dash + 1);
                if (!s1.empty()) {
                    start = _wcstoui64(s1.c_str(), nullptr, 10);
                    if (!s2.empty()) end = _wcstoui64(s2.c_str(), nullptr, 10);
                    else end = std::min<ULONGLONG>(start + (2ULL * 1024ULL * 1024ULL) - 1, total - 1);
                    if (end >= total) end = total - 1;
                    if (start <= end) hasRange = true;
                }
            }
        }
    }

    ComPtr<ICoreWebView2WebResourceResponse> resp;
    if (hasRange) {
        ULONGLONG sliceLen = (end - start) + 1;
        ComPtr<IStream> sliced;
        sliced.Attach(new SlicedStream(fileStream, start, sliceLen));

        wchar_t respHdrs[512]{};
        swprintf_s(respHdrs,
            L"Content-Type: %s\r\nAccept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\nContent-Length: %llu",
            mime, start, end, total, sliceLen);

        if (SUCCEEDED(g_env->CreateWebResourceResponse(sliced.Get(), 206, L"Partial Content", respHdrs, &resp))) {
            args->put_Response(resp.Get());
        }
    } else {
        wchar_t respHdrs[256]{};
        swprintf_s(respHdrs, L"Content-Type: %s\r\nAccept-Ranges: bytes\r\nContent-Length: %llu", mime, total);
        if (SUCCEEDED(g_env->CreateWebResourceResponse(fileStream.Get(), 200, L"OK", respHdrs, &resp))) {
            args->put_Response(resp.Get());
        }
    }
}

void ResizeWebView()
{
    if (!g_ctrl || !g_hwnd) return;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    if (!IsZoomed(g_hwnd)) {
        rc.top += 2; // Keep thin top-edge native resize border active over Mica
    }
    g_ctrl->put_Bounds(rc);
}

void SendWinStateToUi(bool active)
{
    if (!g_wv || !g_hwnd) return;
    char buf[128]{};
    snprintf(buf, sizeof(buf), "{\"type\":\"winState\",\"maximized\":%s,\"active\":%s}",
        IsZoomed(g_hwnd) ? "true" : "false", active ? "true" : "false");
    std::wstring w = Pryslo::detail::Utf8ToWide(buf);
    g_wv->PostWebMessageAsJson(w.c_str());
}

void InitWebView(HWND hwnd)
{
    wchar_t localAppData[MAX_PATH]{};
    std::wstring userDataDir;
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
        userDataDir = std::wstring(localAppData) + L"\\Pryslo\\WebView2";
    }

    CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        userDataDir.empty() ? nullptr : userDataDir.c_str(),
        nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hwnd](HRESULT envHr, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(envHr) || !env) {
                    MessageBoxW(hwnd, L"Microsoft Edge WebView2 Runtime is required for Pryslo Studio.",
                        L"Pryslo Studio", MB_ICONERROR);
                    return envHr;
                }
                g_env = env;
                env->CreateCoreWebView2Controller(hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [hwnd](HRESULT ctrlHr, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(ctrlHr) || !ctrl) return ctrlHr;
                            g_ctrl = ctrl;
                            ctrl->get_CoreWebView2(&g_wv);

                            ComPtr<ICoreWebView2Controller2> ctrl2;
                            if (SUCCEEDED(ctrl->QueryInterface(IID_PPV_ARGS(&ctrl2)))) {
                                COREWEBVIEW2_COLOR bg{ 0, 0, 0, 0 };
                                ctrl2->put_DefaultBackgroundColor(bg);
                            }
                            ComPtr<ICoreWebView2Controller4> ctrl4;
                            if (SUCCEEDED(ctrl->QueryInterface(IID_PPV_ARGS(&ctrl4)))) {
                                ctrl4->put_AllowExternalDrop(TRUE);
                            }

                            ComPtr<ICoreWebView2Settings> settings;
                            if (SUCCEEDED(g_wv->get_Settings(&settings))) {
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                            }

                            g_wv->AddWebResourceRequestedFilter(
                                L"https://media.pryslo.local/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);

                            EventRegistrationToken reqTok{};
                            g_wv->add_WebResourceRequested(
                                Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                                        HandleMediaStreamRequest(args);
                                        return S_OK;
                                    }).Get(), &reqTok);

                            EventRegistrationToken msgTok{};
                            g_wv->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        std::wstring droppedPath;
                                        ComPtr<ICoreWebView2WebMessageReceivedEventArgs2> args2;
                                        if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2)))) {
                                            ComPtr<ICoreWebView2ObjectCollectionView> coll;
                                            if (SUCCEEDED(args2->get_AdditionalObjects(&coll)) && coll) {
                                                UINT32 count = 0;
                                                if (SUCCEEDED(coll->get_Count(&count)) && count > 0) {
                                                    ComPtr<IUnknown> unk;
                                                    if (SUCCEEDED(coll->GetValueAtIndex(0, &unk)) && unk) {
                                                        PWSTR pRaw = nullptr;
                                                        ComPtr<ICoreWebView2File> wvFile;
                                                        ComPtr<ICoreWebView2FileSystemHandle> fsHandle;
                                                        if (SUCCEEDED(unk.As(&wvFile)) && SUCCEEDED(wvFile->get_Path(&pRaw)) && pRaw) {
                                                            droppedPath = pRaw;
                                                            CoTaskMemFree(pRaw);
                                                        } else if (SUCCEEDED(unk.As(&fsHandle)) && SUCCEEDED(fsHandle->get_Path(&pRaw)) && pRaw) {
                                                            droppedPath = pRaw;
                                                            CoTaskMemFree(pRaw);
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        PWSTR jsonW = nullptr;
                                        if (SUCCEEDED(args->get_WebMessageAsJson(&jsonW)) && jsonW) {
                                            HandleWebMessage(jsonW, droppedPath);
                                            CoTaskMemFree(jsonW);
                                        }
                                        return S_OK;
                                    }).Get(), &msgTok);

                            ResizeWebView();
                            std::wstring html = Pryslo::detail::Utf8ToWide(LoadEmbeddedUiHtml());
                            g_wv->NavigateToString(html.c_str());
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE && lParam) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            UINT dpi = GetDpiForWindow(hwnd);
            int frameX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            int frameY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            params->rgrc[0].left += frameX;
            params->rgrc[0].right -= frameX;
            params->rgrc[0].bottom -= frameY;
            if (IsZoomed(hwnd)) {
                params->rgrc[0].top += frameY;
            }
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        ResizeWebView();
        SendWinStateToUi(GetActiveWindow() == hwnd);
        return 0;
    case WM_ACTIVATE:
        SendWinStateToUi(LOWORD(wParam) != WA_INACTIVE);
        return 0;
    case WM_APP + 201: {
        std::wstring* outMsg = reinterpret_cast<std::wstring*>(lParam);
        SendStateToUi();
        if (outMsg) {
            if (!outMsg->empty()) SendToastToUi(*outMsg);
            delete outMsg;
        }
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = 860;
        mmi->ptMinTrackSize.y = 580;
        return 0;
    }
    case WM_DESTROY:
        if (g_ctrl) {
            g_ctrl->Close();
            g_ctrl.Reset();
        }
        g_wv.Reset();
        g_env.Reset();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, Pryslo::kUiMutex);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(Pryslo::kUiWndClass, nullptr);
        if (existing) {
            if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_PRYSLO_ICON));
    wc.hIconSm = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_PRYSLO_ICON));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = Pryslo::kUiWndClass;
    RegisterClassExW(&wc);

    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int winW = 1080;
    int winH = 720;
    int posX = wa.left + ((wa.right - wa.left) - winW) / 2;
    int posY = wa.top + ((wa.bottom - wa.top) - winH) / 2;

    g_hwnd = CreateWindowExW(
        0,
        Pryslo::kUiWndClass,
        L"Pryslo",
        WS_OVERLAPPEDWINDOW,
        posX, posY, winW, winH,
        nullptr, nullptr, hInst, nullptr);

    if (!g_hwnd) {
        CoUninitialize();
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    MARGINS margins{ -1, -1, -1, -1 };
    DwmExtendFrameIntoClientArea(g_hwnd, &margins);
    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(g_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
    DWM_SYSTEMBACKDROP_TYPE mica = DWMSBT_MAINWINDOW;
    DwmSetWindowAttribute(g_hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &mica, sizeof(mica));
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);

    ShowWindow(g_hwnd, nCmdShow ? nCmdShow : SW_SHOWNORMAL);
    UpdateWindow(g_hwnd);
    InitWebView(g_hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
