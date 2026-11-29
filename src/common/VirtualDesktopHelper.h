#pragma once

#include <windows.h>
#include <cstdio>
#include <string>
#include <vector>

namespace Pryslo {

struct VirtualDesktopInfo {
    std::wstring id;   // "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}"
    std::wstring name; // Custom name or "Desktop N"
    bool active = false;
};

inline std::wstring FormatGuidBraced(const BYTE* bytes16)
{
    if (!bytes16) return {};
    GUID g{};
    memcpy(&g, bytes16, sizeof(GUID));
    wchar_t buf[64]{};
    swprintf_s(buf, L"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        g.Data1, g.Data2, g.Data3,
        g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
        g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return buf;
}

inline std::wstring GetCurrentVirtualDesktopId()
{
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops",
        0, KEY_READ, &hKey) != ERROR_SUCCESS)
    {
        return {};
    }
    BYTE buf[16]{};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    std::wstring out;
    if (RegQueryValueExW(hKey, L"CurrentVirtualDesktop", nullptr, &type, buf, &cb) == ERROR_SUCCESS &&
        type == REG_BINARY && cb == 16)
    {
        out = FormatGuidBraced(buf);
    }
    RegCloseKey(hKey);
    return out;
}

inline std::vector<VirtualDesktopInfo> EnumerateVirtualDesktops()
{
    std::vector<VirtualDesktopInfo> result;
    std::wstring activeId = GetCurrentVirtualDesktopId();

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops",
        0, KEY_READ, &hKey) != ERROR_SUCCESS)
    {
        return result;
    }

    DWORD cb = 0;
    DWORD type = 0;
    if (RegQueryValueExW(hKey, L"VirtualDesktopIDs", nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
        type == REG_BINARY && cb >= 16 && (cb % 16) == 0 && cb <= 16 * 64)
    {
        std::vector<BYTE> data(cb);
        if (RegQueryValueExW(hKey, L"VirtualDesktopIDs", nullptr, &type, data.data(), &cb) == ERROR_SUCCESS) {
            size_t count = cb / 16;
            for (size_t i = 0; i < count; ++i) {
                std::wstring id = FormatGuidBraced(data.data() + i * 16);
                std::wstring name = L"Desktop " + std::to_wstring(i + 1);

                // Check for user-assigned desktop name
                std::wstring sub = L"Desktops\\" + id;
                HKEY hSub = nullptr;
                if (RegOpenKeyExW(hKey, sub.c_str(), 0, KEY_READ, &hSub) == ERROR_SUCCESS) {
                    wchar_t nameBuf[128]{};
                    DWORD nameCb = sizeof(nameBuf);
                    DWORD nameType = 0;
                    if (RegQueryValueExW(hSub, L"Name", nullptr, &nameType, reinterpret_cast<BYTE*>(nameBuf), &nameCb) == ERROR_SUCCESS &&
                        nameType == REG_SZ && nameBuf[0] != L'\0')
                    {
                        name = nameBuf;
                    }
                    RegCloseKey(hSub);
                }

                bool isAct = (!activeId.empty() && _wcsicmp(id.c_str(), activeId.c_str()) == 0);
                result.push_back({ id, name, isAct });
            }
        }
    }

    RegCloseKey(hKey);
    return result;
}

} // namespace Pryslo
