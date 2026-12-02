#pragma once

#include "Config.h"
#include <windows.h>
#include <commctrl.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Pryslo {

struct IconNormRect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};

// Polls real Windows desktop icon rectangles on a background thread so the 60fps render loop never stalls on Explorer.
class DesktopIconTracker {
public:
    static constexpr size_t kMaxIcons = 28;

    ~DesktopIconTracker() { Shutdown(); }

    void Shutdown()
    {
        {
            std::lock_guard<std::mutex> lk(m_cvMtx);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_worker.joinable()) m_worker.join();
    }

    void PollIfDue(const RECT& monRect, float cursorNormX, float cursorNormY, bool cursorActive)
    {
        {
            std::lock_guard<std::mutex> lk(m_rectMtx);
            if (!EqualRect(&m_monRect, &monRect)) {
                m_monRect = monRect;
                m_forceRefresh.store(true);
            }
        }

        bool expected = false;
        if (m_started.compare_exchange_strong(expected, true)) {
            m_stop = false;
            m_worker = std::thread([this]() { WorkerLoop(); });
        } else if (m_forceRefresh.load()) {
            m_cv.notify_one();
        }

        {
            std::lock_guard<std::mutex> lk(m_dataMtx);
            m_snapshot = m_icons;
        }

        m_hoverIndex = -1;
        if (cursorActive) {
            constexpr float kPadX = 0.008f;
            constexpr float kPadY = 0.012f;
            for (size_t i = 0; i < m_snapshot.size(); ++i) {
                const auto& r = m_snapshot[i];
                if (cursorNormX >= (r.left - kPadX) && cursorNormX <= (r.right + kPadX) &&
                    cursorNormY >= (r.top - kPadY) && cursorNormY <= (r.bottom + kPadY))
                {
                    m_hoverIndex = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    const std::vector<IconNormRect>& Icons() const { return m_snapshot; }
    int HoverIndex() const { return m_hoverIndex; }

    static bool SetDesktopIconsVisible(bool visible)
    {
        HWND lv = FindDesktopListView();
        if (!lv || !IsWindow(lv)) return false;
        ShowWindowAsync(lv, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        return true;
    }

    static bool AreDesktopIconsVisible()
    {
        HWND lv = FindDesktopListView();
        return lv && IsWindow(lv) && IsWindowVisible(lv);
    }

private:
    static BOOL CALLBACK EnumWorkerProc(HWND hwnd, LPARAM lParam)
    {
        HWND shellView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
        if (shellView) {
            HWND listView = FindWindowExW(shellView, nullptr, L"SysListView32", L"FolderView");
            if (!listView) {
                listView = FindWindowExW(shellView, nullptr, L"SysListView32", nullptr);
            }
            if (listView) {
                *reinterpret_cast<HWND*>(lParam) = listView;
                return FALSE;
            }
        }
        return TRUE;
    }

    static HWND FindDesktopListView()
    {
        HWND progman = FindWindowW(L"Progman", nullptr);
        if (progman) {
            HWND shellView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
            if (shellView) {
                HWND lv = FindWindowExW(shellView, nullptr, L"SysListView32", L"FolderView");
                if (!lv) lv = FindWindowExW(shellView, nullptr, L"SysListView32", nullptr);
                if (lv) return lv;
            }
        }
        HWND found = nullptr;
        EnumWindows(EnumWorkerProc, reinterpret_cast<LPARAM>(&found));
        return found;
    }

    void WorkerLoop()
    {
        while (true) {
            RECT monRect{};
            {
                std::lock_guard<std::mutex> lk(m_rectMtx);
                monRect = m_monRect;
            }
            m_forceRefresh.store(false);
            RefreshDesktopIcons(monRect);

            std::unique_lock<std::mutex> lk(m_cvMtx);
            m_cv.wait_for(lk, std::chrono::milliseconds(750), [this]() {
                return m_stop || m_forceRefresh.load();
            });
            if (m_stop) break;
        }
    }

    void RefreshDesktopIcons(const RECT& monRect)
    {
        std::vector<IconNormRect> result;
        int monW = std::max(1L, monRect.right - monRect.left);
        int monH = std::max(1L, monRect.bottom - monRect.top);

        HWND lv = FindDesktopListView();
        // Skip hidden desktop icons ("View -> Show desktop icons" unchecked)
        if (!lv || !IsWindow(lv) || !IsWindowVisible(lv)) {
            std::lock_guard<std::mutex> lk(m_dataMtx);
            m_icons.clear();
            return;
        }

        int count = static_cast<int>(SendMessageW(lv, LVM_GETITEMCOUNT, 0, 0));
        if (count <= 0) {
            std::lock_guard<std::mutex> lk(m_dataMtx);
            m_icons.clear();
            return;
        }
        int cap = std::min(count, 256);

        DWORD pid = 0;
        GetWindowThreadProcessId(lv, &pid);
        if (pid == 0) return;

        HANDLE hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
        if (!hProc) return;

        LPVOID remoteRect = VirtualAllocEx(hProc, nullptr, sizeof(RECT), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!remoteRect) {
            CloseHandle(hProc);
            return;
        }

        POINT lvOrigin{ 0, 0 };
        ClientToScreen(lv, &lvOrigin);

        for (int i = 0; i < cap && result.size() < kMaxIcons && !m_stop; ++i) {
            RECT req{};
            req.left = LVIR_BOUNDS;
            SIZE_T written = 0;
            if (!WriteProcessMemory(hProc, remoteRect, &req, sizeof(req), &written)) break;

            DWORD_PTR msgRes = 0;
            if (!SendMessageTimeoutW(lv, LVM_GETITEMRECT, static_cast<WPARAM>(i),
                                     reinterpret_cast<LPARAM>(remoteRect),
                                     SMTO_ABORTIFHUNG | SMTO_BLOCK, 25, &msgRes) || msgRes == 0)
            {
                continue;
            }

            RECT itemRc{};
            SIZE_T bytesRead = 0;
            if (!ReadProcessMemory(hProc, remoteRect, &itemRc, sizeof(itemRc), &bytesRead)) continue;

            OffsetRect(&itemRc, lvOrigin.x, lvOrigin.y);
            if (itemRc.right <= monRect.left || itemRc.left >= monRect.right ||
                itemRc.bottom <= monRect.top || itemRc.top >= monRect.bottom)
            {
                continue;
            }

            IconNormRect norm;
            norm.left = std::clamp(static_cast<float>(itemRc.left - monRect.left) / static_cast<float>(monW), 0.0f, 1.0f);
            norm.top = std::clamp(static_cast<float>(itemRc.top - monRect.top) / static_cast<float>(monH), 0.0f, 1.0f);
            norm.right = std::clamp(static_cast<float>(itemRc.right - monRect.left) / static_cast<float>(monW), 0.0f, 1.0f);
            norm.bottom = std::clamp(static_cast<float>(itemRc.bottom - monRect.top) / static_cast<float>(monH), 0.0f, 1.0f);
            if (norm.right > norm.left && norm.bottom > norm.top) {
                result.push_back(norm);
            }
        }

        VirtualFreeEx(hProc, remoteRect, 0, MEM_RELEASE);
        CloseHandle(hProc);

        std::lock_guard<std::mutex> lk(m_dataMtx);
        m_icons = std::move(result);
    }

    std::mutex m_rectMtx;
    RECT m_monRect{};
    std::atomic<bool> m_forceRefresh{ false };

    std::mutex m_dataMtx;
    std::vector<IconNormRect> m_icons;
    std::vector<IconNormRect> m_snapshot;
    int m_hoverIndex = -1;

    std::mutex m_cvMtx;
    std::condition_variable m_cv;
    bool m_stop = false;
    std::atomic<bool> m_started{ false };
    std::thread m_worker;
};

} // namespace Pryslo
