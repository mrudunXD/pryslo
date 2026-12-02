#pragma once

#include <windows.h>
#include <algorithm>
#include <string>

namespace Pryslo {

// 24H2-safe non-destructive Windows Taskbar appearance styler via undocumented DWM AccentPolicy
class TaskbarStyler {
public:
    ~TaskbarStyler() { RestoreDefault(); }

    void Apply(const std::wstring& style, bool dynamicOpaque, bool anyMaximized, COLORREF chameleonColor = RGB(10, 132, 255))
    {
        if (style == L"default" || style.empty()) {
            if (m_applied) RestoreDefault();
            return;
        }

        std::wstring effStyle = style;
        if (dynamicOpaque && anyMaximized && style == L"clear") {
            effStyle = L"acrylic";
        }

        AccentState state = ACCENT_DISABLED;
        DWORD abgr = 0x00000000;
        if (effStyle == L"clear") {
            state = ACCENT_ENABLE_TRANSPARENTGRADIENT;
            abgr = 0x00000000;
        } else if (effStyle == L"blur") {
            state = ACCENT_ENABLE_BLURBEHIND;
            abgr = 0x70101218;
        } else if (effStyle == L"acrylic") {
            state = ACCENT_ENABLE_ACRYLICBLURBEHIND;
            abgr = 0xA812141C;
        } else if (effStyle == L"accent") {
            state = ACCENT_ENABLE_ACRYLICBLURBEHIND;
            BYTE r = GetRValue(chameleonColor);
            BYTE g = GetGValue(chameleonColor);
            BYTE b = GetBValue(chameleonColor);
            abgr = (0x88u << 24) | (static_cast<DWORD>(b) << 16) | (static_cast<DWORD>(g) << 8) | static_cast<DWORD>(r);
        }

        if (m_applied && m_lastState == static_cast<int>(state) && m_lastColor == abgr) {
            // Still re-assert periodically only if Explorer recreated tray
            HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (primary == m_lastPrimaryHwnd) return;
        }

        m_lastState = static_cast<int>(state);
        m_lastColor = abgr;
        m_applied = (state != ACCENT_DISABLED);

        ApplyToAllTrays(state, abgr);
    }

    void RestoreDefault()
    {
        if (!m_applied) return;
        ApplyToAllTrays(ACCENT_DISABLED, 0);
        m_applied = false;
        m_lastState = ACCENT_DISABLED;
        m_lastColor = 0;
    }

private:
    enum AccentState {
        ACCENT_DISABLED = 0,
        ACCENT_ENABLE_GRADIENT = 1,
        ACCENT_ENABLE_TRANSPARENTGRADIENT = 2,
        ACCENT_ENABLE_BLURBEHIND = 3,
        ACCENT_ENABLE_ACRYLICBLURBEHIND = 4
    };

    struct AccentPolicy {
        int AccentState;
        int AccentFlags;
        DWORD GradientColor;
        int AnimationId;
    };

    struct WindowCompositionAttribData {
        int Attrib;
        PVOID pvData;
        SIZE_T cbData;
    };

    using PFN_SET_WCA = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);

    static PFN_SET_WCA GetSetWca()
    {
        static auto pfn = reinterpret_cast<PFN_SET_WCA>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
        return pfn;
    }

    void ApplyToWindow(HWND hwnd, AccentState state, DWORD abgr)
    {
        auto pfn = GetSetWca();
        if (!pfn || !hwnd || !IsWindow(hwnd)) return;

        AccentPolicy policy{};
        policy.AccentState = static_cast<int>(state);
        policy.AccentFlags = (state == ACCENT_DISABLED || state == ACCENT_ENABLE_TRANSPARENTGRADIENT) ? 0 : 2;
        policy.GradientColor = abgr;

        WindowCompositionAttribData data{};
        data.Attrib = 19; // WCA_ACCENT_POLICY
        data.pvData = &policy;
        data.cbData = sizeof(policy);
        pfn(hwnd, &data);
    }

    void ApplyToAllTrays(AccentState state, DWORD abgr)
    {
        HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
        m_lastPrimaryHwnd = primary;
        if (primary) ApplyToWindow(primary, state, abgr);

        HWND sec = nullptr;
        while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            ApplyToWindow(sec, state, abgr);
        }
    }

    bool m_applied = false;
    int m_lastState = 0;
    DWORD m_lastColor = 0;
    HWND m_lastPrimaryHwnd = nullptr;
};

} // namespace Pryslo
