#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <cstdio>
#include <string>

namespace Pryslo {

inline constexpr wchar_t kServiceName[]       = L"PrysloService";
inline constexpr wchar_t kServiceDisplay[]    = L"Pryslo Live Wallpaper Service";
inline constexpr wchar_t kServiceActiveEvent[] = L"Global\\PrysloServiceActive";

inline constexpr wchar_t kDataDir[]           = L"C:\\ProgramData\\Pryslo";
inline constexpr wchar_t kLogsDir[]           = L"C:\\ProgramData\\Pryslo\\logs";
inline constexpr wchar_t kConfigPath[]        = L"C:\\ProgramData\\Pryslo\\config.json";

inline constexpr wchar_t kLockVideoPath[]     = L"C:\\ProgramData\\Pryslo\\lock_wallpaper.mp4";
inline constexpr wchar_t kLockPosterPath[]    = L"C:\\ProgramData\\Pryslo\\lock_poster.jpg";
inline constexpr wchar_t kLockAppLocalRel[]   = L"\\Packages\\Microsoft.LockApp_cw5n1h2txyewy\\LocalState\\lock_wallpaper.mp4";
inline constexpr wchar_t kLockAppUri[]        = L"ms-appdata:///local/lock_wallpaper.mp4";
inline constexpr wchar_t kLockFileUri[]       = L"file:///C:/ProgramData/Pryslo/lock_wallpaper.mp4";

inline constexpr wchar_t kDesktopVideoPath[]  = L"C:\\ProgramData\\Pryslo\\desktop_wallpaper.mp4";
inline constexpr wchar_t kDesktopPosterPath[] = L"C:\\ProgramData\\Pryslo\\desktop_poster.jpg";
inline constexpr wchar_t kDesktopManualStopFlag[] = L"C:\\ProgramData\\Pryslo\\desktop_stopped.flag";

inline constexpr wchar_t kPayloadDllName[]    = L"Pryslo.Payload.dll";
inline constexpr wchar_t kPayloadStaged[]     = L"C:\\ProgramData\\Pryslo\\Pryslo.Payload.dll";
inline constexpr wchar_t kDesktopExeName[]    = L"Pryslo.Desktop.exe";
inline constexpr wchar_t kServiceExeName[]    = L"Pryslo.Service.exe";
inline constexpr wchar_t kUiExeName[]         = L"Pryslo.UI.exe";

inline constexpr wchar_t kPayloadLogPath[]    = L"C:\\ProgramData\\Pryslo\\logs\\payload.log";
inline constexpr wchar_t kDesktopLogPath[]    = L"C:\\ProgramData\\Pryslo\\logs\\desktop.log";
inline constexpr wchar_t kServiceLogPath[]    = L"C:\\ProgramData\\Pryslo\\logs\\service.log";

inline constexpr wchar_t kDesktopMutex[]      = L"Local\\PrysloDesktopEngineMutex";
inline constexpr wchar_t kDesktopMsgClass[]   = L"PrysloDesktopControlWindow";
inline constexpr wchar_t kUiMutex[]           = L"Local\\PrysloStudioUIMutex";
inline constexpr wchar_t kUiWndClass[]        = L"PrysloStudioWindowClass";
inline constexpr wchar_t kAppVersion[]        = L"1.0.0";

inline constexpr UINT    WM_PRYSLO_RELOAD       = WM_APP + 101;
inline constexpr UINT    WM_PRYSLO_QUIT         = WM_APP + 102;
inline constexpr UINT    WM_PRYSLO_PAUSE_TOGGLE = WM_APP + 103;
inline constexpr UINT    WM_PRYSLO_NEXT_TRACK   = WM_APP + 104;
inline constexpr UINT    WM_PRYSLO_TRAY_ICON       = WM_APP + 105;
inline constexpr UINT    WM_PRYSLO_REBUILD         = WM_APP + 106;
inline constexpr UINT    WM_PRYSLO_TOGGLE_ICONS    = WM_APP + 107;
inline constexpr UINT    WM_PRYSLO_TOGGLE_POMODORO = WM_APP + 108;

// Unique CLSID for Pryslo's XAML Tool Attachment Point (TAP)
// {B7E29C40-5A18-4D72-9F0E-8C3A4E12D961}
inline constexpr GUID CLSID_PrysloTap = {
    0xB7E29C40, 0x5A18, 0x4D72, { 0x9F, 0x0E, 0x8C, 0x3A, 0x4E, 0x12, 0xD9, 0x61 }
};

inline ULONGLONG GetStartTick() {
    static ULONGLONG s_start = GetTickCount64();
    return s_start;
}

inline void LogToFile(const wchar_t* filePath, const wchar_t* tag, const wchar_t* msg) {
    ULONGLONG elapsed = GetTickCount64() - GetStartTick();
    wchar_t prefix[96]{};
    swprintf_s(prefix, L"[%s +%-6llu ms] ", tag ? tag : L"Log", elapsed);

    std::wstring line(prefix);
    if (msg) line += msg;
    line += L"\n";

    OutputDebugStringW(line.c_str());

    HANDLE hFile = CreateFileW(filePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        hFile = CreateFileW(filePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    }
    if (hFile != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION bhfi{};
        if (!GetFileInformationByHandle(hFile, &bhfi) || (bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            CloseHandle(hFile);
            return;
        }
        int needed = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
            nullptr, 0, nullptr, nullptr);
        if (needed > 0) {
            std::string utf8(static_cast<size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
                utf8.data(), needed, nullptr, nullptr);
            DWORD written = 0;
            WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        }
        CloseHandle(hFile);
    }
}

} // namespace Pryslo
