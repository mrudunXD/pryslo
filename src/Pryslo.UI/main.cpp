#include "PreviewMedia.h"
#include "StudioState.h"
#include "../common/ResourceIds.h"

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::ComPtr;
using namespace PrysloUi;

namespace {

constexpr UINT_PTR kTimerPreview       = 1;
constexpr UINT_PTR kTimerSave          = 2;
constexpr UINT_PTR kTimerToast         = 3;
constexpr UINT_PTR kTimerTrim          = 4;
constexpr UINT_PTR kTimerStatusRefresh = 5;
constexpr UINT     kMsgAsyncDone       = WM_APP + 201;
constexpr UINT     kMsgApplyDone       = WM_APP + 204;

enum class TabId { Wallpapers, Customize, Library, Monitors, Power, System, Logs };
enum class FocusField { None, Search, LibFilter, PauseApps, TrimStart, TrimEnd };

struct PreviewZone {
    int id = 0;
    D2D1_RECT_F rect{};
    std::wstring path;
    std::wstring stretch = L"fill";
    double speed = 1.0;
    bool isLock = false;
};

struct HitZone {
    int id = 0;
    D2D1_RECT_F rect{};
    bool isSlider = false;
    bool isText = false;
    std::function<void()> onClick;
    std::function<void(float)> onDrag;
};

struct NavDef {
    bool sep = false;
    TabId id = TabId::Wallpapers;
    const wchar_t* glyph = L"";
    const wchar_t* label = L"";
};

const NavDef kNavDefs[] = {
    { false, TabId::Wallpapers, L"\uEB9F", L"Wallpapers" },
    { false, TabId::Customize,  L"\uE790", L"Customize" },
    { false, TabId::Library,    L"\uE8B7", L"Library" },
    { false, TabId::Monitors,   L"\uE7F4", L"Monitors" },
    { false, TabId::Power,      L"\uE945", L"Power & Pause" },
    { true,  TabId::Wallpapers, L"",       L"" },
    { false, TabId::System,     L"\uE770", L"System" },
    { false, TabId::Logs,       L"\uE9F9", L"Logs" }
};

class StudioApp;
StudioApp* g_app = nullptr;

// OLE IDropTarget for Lively-style 3-zone live drag-and-drop
class StudioDropTarget final : public IDropTarget {
public:
    explicit StudioDropTarget(StudioApp* app) : m_ref(1), m_app(app) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = InterlockedDecrement(&m_ref);
        if (c == 0) delete this;
        return c;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL pt, DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override;
private:
    static bool ExtractDropPath(IDataObject* pDataObj, std::wstring& outPath) {
        if (!pDataObj) return false;
        FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg{};
        if (FAILED(pDataObj->GetData(&fmt, &stg))) return false;
        HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
        bool ok = false;
        if (hDrop) {
            wchar_t buf[MAX_PATH]{};
            if (DragQueryFileW(hDrop, 0, buf, ARRAYSIZE(buf)) > 0) {
                outPath = buf;
                ok = true;
            }
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
        return ok;
    }
    LONG m_ref;
    StudioApp* m_app;
};

class StudioApp {
public:
    bool Init(HINSTANCE hInst)
    {
        m_hInst = hInst;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProcStatic;
        wc.hInstance = hInst;
        wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_PRYSLO_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
        wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_PRYSLO_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = Pryslo::kUiWndClass;
        RegisterClassExW(&wc);

        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        int w = std::min(1140, std::max(940, sw - 160));
        int h = std::min(760, std::max(640, sh - 120));

        m_hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP,
            Pryslo::kUiWndClass,
            L"Pryslo",
            WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN,
            (sw - w) / 2, (sh - h) / 2, w, h,
            nullptr, nullptr, hInst, this);
        if (!m_hwnd) return false;

        if (wc.hIcon) SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
        if (wc.hIconSm) SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));

        BOOL dark = TRUE;
        DwmSetWindowAttribute(m_hwnd, 20, &dark, sizeof(dark)); // DWMWA_USE_IMMERSIVE_DARK_MODE
        DWORD mica = 2; // DWMSBT_MAINWINDOW
        DwmSetWindowAttribute(m_hwnd, 38, &mica, sizeof(mica)); // DWMWA_SYSTEMBACKDROP_TYPE
        MARGINS m{ -1, -1, -1, -1 };
        DwmExtendFrameIntoClientArea(m_hwnd, &m);
        SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);

        m_dpi = static_cast<float>(GetDpiForWindow(m_hwnd));
        if (!InitGraphics()) return false;

        m_state.Refresh(true);
        SyncTrimFieldsFromConfig();
        m_thumbs.Init(m_hwnd, m_d2dCtx.Get());
        m_proxies.Init(m_hwnd);
        m_lockPreview.Init(m_d3dDev.Get(), m_dxgiMgr.Get(), m_d2dCtx.Get());
        m_deskPreview.Init(m_d3dDev.Get(), m_dxgiMgr.Get(), m_d2dCtx.Get());
        SyncPreviews();

        m_dropTarget.Attach(new StudioDropTarget(this));
        RegisterDragDrop(m_hwnd, m_dropTarget.Get());

        SetTimer(m_hwnd, kTimerTrim, 2000, nullptr);
        ShowWindow(m_hwnd, SW_SHOW);
        UpdateWindow(m_hwnd);
        return true;
    }

    int Run()
    {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

    void OnDragOverPt(POINTL pt, bool active, const std::wstring& path = L"")
    {
        if (!active) {
            if (m_dragActive) {
                m_dragActive = false;
                Invalidate();
            }
            return;
        }
        m_dragActive = true;
        POINT cl{ pt.x, pt.y };
        ScreenToClient(m_hwnd, &cl);
        float dx = cl.x * 96.0f / m_dpi;
        float w = ClientDipW();
        int nextZone = 1; // both
        if (dx < w * 0.36f) nextZone = 0;      // lock
        else if (dx > w * 0.64f) nextZone = 2; // desktop
        if (m_dragZone != nextZone) m_dragZone = nextZone;
        if (!path.empty()) {
            m_dragActive = false;
            const wchar_t* tgt = (m_dragZone == 0) ? L"lock" : (m_dragZone == 2 ? L"desktop" : L"both");
            DWORD attrs = GetFileAttributesW(path.c_str());
            bool isDir = (attrs != INVALID_FILE_ATTRIBUTES) && (attrs & FILE_ATTRIBUTE_DIRECTORY);
            if (isDir || Pryslo::IsSupportedVideoExtension(path)) {
                TriggerApplyTarget(tgt, path);
            } else {
                ShowToast(L"Drop a video (.mp4, .mkv, .webm) or folder.");
            }
        }
        Invalidate();
    }

private:
    float ClientDipW() const { return static_cast<float>(m_pxW) * 96.0f / m_dpi; }
    float ClientDipH() const { return static_cast<float>(m_pxH) * 96.0f / m_dpi; }
    void Invalidate() { if (m_hwnd) InvalidateRect(m_hwnd, nullptr, FALSE); }

    void ShowToast(const std::wstring& text)
    {
        if (text.empty()) return;
        m_toastText = text;
        m_toastVisible = true;
        SetTimer(m_hwnd, kTimerToast, 2600, nullptr);
        Invalidate();
    }

    void QueueSave(bool immediate)
    {
        if (immediate) {
            KillTimer(m_hwnd, kTimerSave);
            m_state.SaveAndNotify();
            SyncPreviews();
            Invalidate();
        } else {
            SetTimer(m_hwnd, kTimerSave, 170, nullptr);
        }
    }

    void TrimMemory(bool trimWorkingSet = false)
    {
        if (m_d3dDev) {
            ComPtr<IDXGIDevice3> dxgi3;
            if (SUCCEEDED(m_d3dDev.As(&dxgi3))) dxgi3->Trim();
        }
        if (trimWorkingSet) {
            SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        }
    }

    void SyncTrimFieldsFromConfig()
    {
        const auto& s = (m_customTarget == 1) ? m_state.config.desktop : m_state.config.lock;
        wchar_t b1[32]{}, b2[32]{};
        swprintf_s(b1, L"%.1f", s.trimStartSec);
        swprintf_s(b2, L"%.1f", s.trimEndSec);
        m_trimStartStr = b1;
        m_trimEndStr = b2;
    }

    void CommitPendingTextFocus()
    {
        if (m_focus == FocusField::TrimStart || m_focus == FocusField::TrimEnd) {
            auto& s = (m_customTarget == 1) ? m_state.config.desktop : m_state.config.lock;
            double newStart = std::max(0.0, _wtof(m_trimStartStr.c_str()));
            double newEnd = std::max(0.0, _wtof(m_trimEndStr.c_str()));
            if (std::abs(newStart - s.trimStartSec) > 0.01 || std::abs(newEnd - s.trimEndSec) > 0.01) {
                s.trimStartSec = newStart;
                s.trimEndSec = newEnd;
                QueueSave(true);
            }
        } else if (m_focus == FocusField::PauseApps) {
            QueueSave(true);
        }
    }

    void TriggerApplyTarget(const std::wstring& target, const std::wstring& path, const std::wstring& keyOrMon = L"")
    {
        ShowToast(L"Applying wallpaper...");
        HWND hwnd = m_hwnd;
        std::thread([target, path, keyOrMon, hwnd]() {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            auto* out = new std::wstring(StudioState::ApplyTargetStatic(target, path, keyOrMon));
            if (!PostMessageW(hwnd, kMsgApplyDone, 0, reinterpret_cast<LPARAM>(out))) {
                delete out;
            }
            CoUninitialize();
        }).detach();
    }

    void UpdatePreviewPointer(float dx, float dy, bool leftDown)
    {
        bool hitLock = false;
        bool hitDesk = false;
        for (auto const& pz : m_previewZones) {
            if (dx >= pz.rect.left && dx <= pz.rect.right && dy >= pz.rect.top && dy <= pz.rect.bottom) {
                float nx = (dx - pz.rect.left) / std::max(1.0f, pz.rect.right - pz.rect.left);
                float ny = (dy - pz.rect.top) / std::max(1.0f, pz.rect.bottom - pz.rect.top);
                bool sharedVideo = !pz.isLock && !pz.path.empty() && !Pryslo::IsSceneUri(pz.path) &&
                    (_wcsicmp(pz.path.c_str(), m_state.lockPreviewPath.c_str()) == 0) &&
                    (m_state.config.lock.stretch == m_state.config.desktop.stretch) &&
                    (std::abs(m_state.config.lock.playbackSpeed - m_state.config.desktop.playbackSpeed) < 0.01);
                if (pz.isLock || sharedVideo) {
                    m_lockPreview.SetPointer(nx, ny, true, leftDown);
                    hitLock = true;
                } else {
                    m_deskPreview.SetPointer(nx, ny, true, leftDown);
                    hitDesk = true;
                }
            }
        }
        if (!hitLock) m_lockPreview.SetPointer(0.5f, 0.5f, false, false);
        if (!hitDesk) m_deskPreview.SetPointer(0.5f, 0.5f, false, false);
    }

    void SyncPreviews()
    {
        bool showLock = m_winActive && m_searchQuery.empty() &&
            ((m_tab == TabId::Wallpapers) || (m_tab == TabId::Customize && m_customTarget == 0));
        bool showDesk = m_winActive && m_searchQuery.empty() &&
            ((m_tab == TabId::Wallpapers) || (m_tab == TabId::Customize && m_customTarget == 1));

        std::wstring lockProxy = showLock ? m_proxies.GetOrQueue(m_state.lockPreviewPath) : L"";
        bool sameSrc = showLock && showDesk && !m_state.lockPreviewPath.empty() &&
            !Pryslo::IsSceneUri(m_state.lockPreviewPath) &&
            (_wcsicmp(m_state.lockPreviewPath.c_str(), m_state.desktopPreviewPath.c_str()) == 0) &&
            (m_state.config.lock.stretch == m_state.config.desktop.stretch) &&
            (std::abs(m_state.config.lock.playbackSpeed - m_state.config.desktop.playbackSpeed) < 0.01);
        std::wstring deskProxy = (showDesk && !sameSrc) ? m_proxies.GetOrQueue(m_state.desktopPreviewPath) : L"";

        m_lockPreview.SetActive(showLock && !lockProxy.empty());
        m_deskPreview.SetActive(showDesk && !sameSrc && !deskProxy.empty());

        if (!lockProxy.empty()) m_lockPreview.SetSource(lockProxy, m_state.config.lock.stretch, m_state.config.lock.playbackSpeed);
        if (!deskProxy.empty()) {
            const auto& dSurf = m_state.config.desktopExtra.syncWithLock ? m_state.config.lock : m_state.config.desktop;
            m_deskPreview.SetSource(deskProxy, dSurf.stretch, dSurf.playbackSpeed);
        }

        if ((showLock && !lockProxy.empty()) || (showDesk && !sameSrc && !deskProxy.empty())) {
            SetTimer(m_hwnd, kTimerPreview, 16, nullptr); // ~60 fps live preview
            if (!m_didWarmupTrim) {
                SetTimer(m_hwnd, kTimerTrim, 3000, nullptr); // 1-shot warmup trim
            }
        } else {
            KillTimer(m_hwnd, kTimerPreview);
            KillTimer(m_hwnd, kTimerTrim);
            TrimMemory(true);
        }
    }

    bool InitGraphics()
    {
        RECT rc{};
        GetClientRect(m_hwnd, &rc);
        m_pxW = std::max(1L, rc.right - rc.left);
        m_pxH = std::max(1L, rc.bottom - rc.top);

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL lvls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL flOut{};

        ComPtr<IDXGIAdapter1> iGpu;
        {
            ComPtr<IDXGIFactory6> fac6;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac6)))) {
                fac6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&iGpu));
            }
        }
        HRESULT hr = E_FAIL;
        if (iGpu) {
            hr = D3D11CreateDevice(iGpu.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                lvls, ARRAYSIZE(lvls), D3D11_SDK_VERSION, &m_d3dDev, &flOut, &m_d3dCtx);
        }
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                lvls, ARRAYSIZE(lvls), D3D11_SDK_VERSION, &m_d3dDev, &flOut, &m_d3dCtx);
        }
        if (FAILED(hr)) {
            if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                lvls, ARRAYSIZE(lvls), D3D11_SDK_VERSION, &m_d3dDev, &flOut, &m_d3dCtx)))
                return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(m_d3dDev.As(&mt))) mt->SetMultithreadProtected(TRUE);

        UINT token = 0;
        if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &m_dxgiMgr))) {
            m_dxgiMgr->ResetDevice(m_d3dDev.Get(), token);
        }

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(m_d3dDev.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Width = static_cast<UINT>(m_pxW);
        sc.Height = static_cast<UINT>(m_pxH);
        sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.BufferCount = 2;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(factory->CreateSwapChainForComposition(m_d3dDev.Get(), &sc, nullptr, &m_swapChain))) return false;

        if (FAILED(DCompositionCreateDevice(dxgiDev.Get(), IID_PPV_ARGS(&m_dcomp)))) return false;
        if (FAILED(m_dcomp->CreateTargetForHwnd(m_hwnd, TRUE, &m_dcompTarget))) return false;
        if (FAILED(m_dcomp->CreateVisual(&m_dcompVisual))) return false;
        m_dcompVisual->SetContent(m_swapChain.Get());
        m_dcompTarget->SetRoot(m_dcompVisual.Get());
        m_dcomp->Commit();

        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&m_d2dFactory)))) return false;
        if (FAILED(m_d2dFactory->CreateDevice(dxgiDev.Get(), &m_d2dDev))) return false;
        if (FAILED(m_d2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dCtx))) return false;
        m_d2dCtx->SetDpi(m_dpi, m_dpi);

        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwrite.GetAddressOf())))) return false;

        m_dwrite->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 24.0f, L"en-US", &m_fTitle);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"en-US", &m_fSec);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"en-US", &m_fBody);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"en-US", &m_fSub);
        m_dwrite->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-US", &m_fIcon);
        m_dwrite->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 10.0f, L"en-US", &m_fCap);
        m_dwrite->CreateTextFormat(L"Cascadia Code", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"en-US", &m_fMono);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 22.0f, L"en-US", &m_fClock);

        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &m_br);
        m_dwrite->CreateEllipsisTrimmingSign(m_fBody.Get(), &m_ellipsisSign);

        // Load custom Pryslo app logo icon into Direct2D bitmap for titlebar
        if (HICON hIco = static_cast<HICON>(LoadImageW(m_hInst, MAKEINTRESOURCEW(IDI_PRYSLO_ICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR))) {
            ComPtr<IWICImagingFactory> wic;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
                ComPtr<IWICBitmap> wicBmp;
                ComPtr<IWICFormatConverter> conv;
                if (SUCCEEDED(wic->CreateBitmapFromHICON(hIco, &wicBmp)) &&
                    SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                    SUCCEEDED(conv->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
                {
                    m_d2dCtx->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &m_logoBmp);
                }
            }
            DestroyIcon(hIco);
        }
        return BindSwapChainTarget();
    }

    void ShutdownGraphics()
    {
        m_logoBmp.Reset();
        m_ellipsisSign.Reset();
        m_fTitle.Reset();
        m_fSec.Reset();
        m_fBody.Reset();
        m_fSub.Reset();
        m_fIcon.Reset();
        m_fCap.Reset();
        m_fMono.Reset();
        m_fClock.Reset();
        m_br.Reset();
        m_targetBmp.Reset();
        m_dwrite.Reset();
        m_d2dCtx.Reset();
        m_d2dDev.Reset();
        m_d2dFactory.Reset();
        m_dcompVisual.Reset();
        m_dcompTarget.Reset();
        m_dcomp.Reset();
        m_swapChain.Reset();
        m_dxgiMgr.Reset();
        m_d3dCtx.Reset();
        m_d3dDev.Reset();
    }

    bool BindSwapChainTarget()
    {
        m_targetBmp.Reset();
        ComPtr<IDXGISurface> surf;
        if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) return false;
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            m_dpi, m_dpi);
        return SUCCEEDED(m_d2dCtx->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &m_targetBmp));
    }

    void ResizeSwapChain(int pxW, int pxH)
    {
        if (!m_swapChain || pxW <= 0 || pxH <= 0) return;
        m_pxW = pxW;
        m_pxH = pxH;
        m_d2dCtx->SetTarget(nullptr);
        m_targetBmp.Reset();
        m_swapChain->ResizeBuffers(0, static_cast<UINT>(pxW), static_cast<UINT>(pxH), DXGI_FORMAT_UNKNOWN, 0);
        BindSwapChainTarget();
        Invalidate();
    }

    // D2D1 Drawing Primitives
    D2D1_COLOR_F C(uint32_t rgb, float a = 1.0f) const {
        return D2D1::ColorF(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a);
    }
    void FillRR(D2D1_RECT_F r, float rad, D2D1_COLOR_F col) {
        m_br->SetColor(col);
        m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), m_br.Get());
    }
    void StrokeRR(D2D1_RECT_F r, float rad, D2D1_COLOR_F col, float w = 1.0f) {
        m_br->SetColor(col);
        m_d2dCtx->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), m_br.Get(), w);
    }
    void DrawTxt(const std::wstring& s, IDWriteTextFormat* fmt, D2D1_RECT_F r, D2D1_COLOR_F col,
        DWRITE_TEXT_ALIGNMENT ha = DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT va = DWRITE_PARAGRAPH_ALIGNMENT_CENTER, bool clip = true)
    {
        if (!fmt || s.empty()) return;
        fmt->SetTextAlignment(ha);
        fmt->SetParagraphAlignment(va);
        DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        if (clip) {
            fmt->SetTrimming(&tr, m_ellipsisSign.Get());
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        } else {
            fmt->SetTrimming(&tr, nullptr);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
        m_br->SetColor(col);
        m_d2dCtx->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fmt, r, m_br.Get(),
            clip ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE);
    }

    int AddHit(D2D1_RECT_F r, std::function<void()> onClick, bool isSlider = false, std::function<void(float)> onDrag = nullptr, bool isText = false)
    {
        int id = m_nextHitId++;
        m_hits.push_back({ id, r, isSlider, isText, std::move(onClick), std::move(onDrag) });
        return id;
    }

    bool DrawButton(D2D1_RECT_F r, const std::wstring& label, bool accent, bool danger, std::function<void()> onClick)
    {
        int id = AddHit(r, std::move(onClick));
        bool hov = (m_hoverHit == id);
        D2D1_COLOR_F bg = accent ? C(hov ? 0x2994FF : 0x0A84FF) : C(0xFFFFFF, hov ? 0.11f : 0.065f);
        D2D1_COLOR_F bd = accent ? C(0x0A84FF) : C(0xFFFFFF, 0.09f);
        D2D1_COLOR_F fg = danger ? C(0xFF8A80) : (accent ? C(0xFFFFFF) : C(0xFFFFFF, 0.94f));
        FillRR(r, 5.0f, bg);
        StrokeRR(r, 5.0f, bd);
        DrawTxt(label, m_fBody.Get(), r, fg, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        return true;
    }

    void DrawSwitch(float x, float y, bool on, std::function<void(bool)> onChange)
    {
        D2D1_RECT_F r{ x, y, x + 40.0f, y + 20.0f };
        AddHit(r, [on, fn = std::move(onChange)]() { fn(!on); });
        FillRR(r, 10.0f, on ? C(0x0A84FF) : C(0xFFFFFF, 0.04f));
        StrokeRR(r, 10.0f, on ? C(0x0A84FF) : C(0xFFFFFF, 0.56f));
        float kx = on ? (x + 23.0f) : (x + 4.0f);
        m_br->SetColor(on ? C(0xFFFFFF) : C(0xFFFFFF, 0.85f));
        m_d2dCtx->FillEllipse(D2D1::Ellipse({ kx + 6.0f, y + 10.0f }, 6.0f, 6.0f), m_br.Get());
    }

    float DrawSeg(float rightX, float y, const std::vector<std::pair<std::wstring, int>>& opts, int cur, std::function<void(int)> onPick)
    {
        float pad = 2.0f, h = 26.0f;
        std::vector<float> widths;
        float totW = pad * 2.0f;
        for (auto const& o : opts) {
            float bw = std::max(44.0f, static_cast<float>(o.first.size()) * 7.2f + 16.0f);
            widths.push_back(bw);
            totW += bw + 2.0f;
        }
        totW -= 2.0f;
        D2D1_RECT_F bg{ rightX - totW, y, rightX, y + h };
        FillRR(bg, 5.0f, C(0xFFFFFF, 0.04f));
        StrokeRR(bg, 5.0f, C(0xFFFFFF, 0.072f));
        float cx = bg.left + pad;
        for (size_t i = 0; i < opts.size(); ++i) {
            D2D1_RECT_F br{ cx, y + pad, cx + widths[i], y + h - pad };
            int val = opts[i].second;
            int id = AddHit(br, [val, onPick]() { onPick(val); });
            bool act = (val == cur);
            bool hov = (m_hoverHit == id);
            if (act) FillRR(br, 4.0f, C(0x0A84FF));
            else if (hov) FillRR(br, 4.0f, C(0xFFFFFF, 0.06f));
            DrawTxt(opts[i].first, m_fSub.Get(), br, act ? C(0xFFFFFF) : C(0xFFFFFF, hov ? 0.94f : 0.62f),
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            cx += widths[i] + 2.0f;
        }
        return totW;
    }

    void DrawSlider(D2D1_RECT_F r, float norm, const std::wstring& valText, std::function<void(float)> onDrag)
    {
        norm = std::clamp(norm, 0.0f, 1.0f);
        D2D1_RECT_F trackHit{ r.left, r.top, r.right - 52.0f, r.bottom };
        AddHit(trackHit, [trackHit, onDrag]() {}, true, [trackHit, onDrag](float mx) {
            float n = std::clamp((mx - trackHit.left) / std::max(1.0f, trackHit.right - trackHit.left), 0.0f, 1.0f);
            onDrag(n);
        });
        float cy = (r.top + r.bottom) * 0.5f;
        float tw = trackHit.right - trackHit.left;
        FillRR({ trackHit.left, cy - 2.0f, trackHit.right, cy + 2.0f }, 2.0f, C(0xFFFFFF, 0.16f));
        FillRR({ trackHit.left, cy - 2.0f, trackHit.left + tw * norm, cy + 2.0f }, 2.0f, C(0x0A84FF));
        float kx = trackHit.left + tw * norm;
        m_br->SetColor(C(0x2B2B2E));
        m_d2dCtx->FillEllipse(D2D1::Ellipse({ kx, cy }, 8.0f, 8.0f), m_br.Get());
        m_br->SetColor(C(0xFFFFFF));
        m_d2dCtx->FillEllipse(D2D1::Ellipse({ kx, cy }, 5.5f, 5.5f), m_br.Get());

        DrawTxt(valText, m_fSub.Get(), { r.right - 48.0f, r.top, r.right, r.bottom }, C(0xFFFFFF, 0.78f),
            DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    void DrawTextBox(D2D1_RECT_F r, const std::wstring& val, const std::wstring& placeholder, FocusField fld, bool showSearchIcon = false)
    {
        bool focused = (m_focus == fld);
        AddHit(r, [this, fld]() { m_focus = fld; Invalidate(); }, false, nullptr, true);
        FillRR(r, 5.0f, C(0xFFFFFF, focused ? 0.075f : 0.05f));
        StrokeRR(r, 5.0f, C(0xFFFFFF, 0.09f));
        if (focused) {
            FillRR({ r.left + 2.0f, r.bottom - 2.0f, r.right - 2.0f, r.bottom }, 1.0f, C(0x0A84FF));
        }
        D2D1_RECT_F tr{ r.left + 10.0f, r.top, r.right - (showSearchIcon ? 28.0f : 10.0f), r.bottom };
        if (val.empty() && !focused) {
            DrawTxt(placeholder, m_fSub.Get(), tr, C(0xFFFFFF, 0.45f));
        } else {
            DrawTxt(focused ? (val + L"|") : val, m_fSub.Get(), tr, C(0xFFFFFF, 0.94f));
        }
        if (showSearchIcon) {
            if (!val.empty()) {
                D2D1_RECT_F clr{ r.right - 26.0f, r.top, r.right - 2.0f, r.bottom };
                AddHit(clr, [this, fld]() {
                    if (fld == FocusField::Search) m_searchQuery.clear();
                    else if (fld == FocusField::LibFilter) m_libFilter.clear();
                    SyncPreviews();
                    Invalidate();
                });
                DrawTxt(L"\uE711", m_fCap.Get(), clr, C(0xFFFFFF, 0.65f), DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                DrawTxt(L"\uE721", m_fCap.Get(), { r.right - 26.0f, r.top, r.right - 4.0f, r.bottom },
                    C(0xFFFFFF, 0.5f), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }

    void DrawSurfaceThumbnail(int previewId, D2D1_RECT_F r, const std::wstring& path, const std::wstring& stretch, double speed, double dimOpacity, bool isLock)
    {
        m_previewZones.push_back({ previewId, r, path, stretch, speed, isLock });
        bool sharedVideo = !isLock && !path.empty() && !Pryslo::IsSceneUri(path) &&
            (_wcsicmp(path.c_str(), m_state.lockPreviewPath.c_str()) == 0) &&
            (m_state.config.lock.stretch == stretch) &&
            (std::abs(m_state.config.lock.playbackSpeed - speed) < 0.01);
        ID2D1Bitmap1* liveBmp = isLock ? m_lockPreview.Bitmap() : (sharedVideo ? m_lockPreview.Bitmap() : m_deskPreview.Bitmap());
        ID2D1Bitmap1* bmp = liveBmp ? liveBmp : m_thumbs.Get(path);

        FillRR(r, 4.0f, C(0x09090C));
        if (bmp) {
            m_d2dCtx->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            m_d2dCtx->DrawBitmap(bmp, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            m_d2dCtx->PopAxisAlignedClip();
        } else {
            DrawTxt(L"\uE8B2", m_fIcon.Get(), { r.left, r.top, r.right, r.bottom - 14.0f }, C(0xFFFFFF, 0.35f),
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTxt(L"No video selected", m_fSub.Get(), { r.left, r.top + 22.0f, r.right, r.bottom }, C(0xFFFFFF, 0.5f),
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (dimOpacity > 0.005) {
            FillRR(r, 4.0f, C(0x000000, static_cast<float>(std::clamp(dimOpacity, 0.0, 0.9))));
        }
        if (isLock) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            wchar_t clk[16]{};
            swprintf_s(clk, L"%02u:%02u", st.wHour, st.wMinute);
            DrawTxt(clk, m_fClock.Get(), { r.left, r.top + 12.0f, r.right, r.top + 42.0f }, C(0xFFFFFF, 0.96f),
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            wchar_t dateBuf[48]{};
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"ddd, MMM d", dateBuf, ARRAYSIZE(dateBuf), nullptr);
            DrawTxt(dateBuf, m_fSub.Get(), { r.left, r.top + 42.0f, r.right, r.top + 58.0f }, C(0xFFFFFF, 0.85f),
                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        } else {
            // 3 translucent Desktop shortcut icon squares on left + taskbar replica at bottom
            for (int i = 0; i < 3; ++i) {
                float ix = r.left + 10.0f;
                float iy = r.top + 10.0f + i * 18.0f;
                FillRR({ ix, iy, ix + 11.0f, iy + 11.0f }, 2.0f, C(0xFFFFFF, 0.28f));
                StrokeRR({ ix, iy, ix + 11.0f, iy + 11.0f }, 2.0f, C(0xFFFFFF, 0.22f), 0.75f);
            }
            D2D1_RECT_F tb{ r.left, r.bottom - 14.0f, r.right, r.bottom };
            FillRR(tb, 0.0f, C(0x101012, 0.78f));
            m_br->SetColor(C(0xFFFFFF, 0.14f));
            m_d2dCtx->DrawLine({ tb.left, tb.top }, { tb.right, tb.top }, m_br.Get(), 0.75f);
            float midX = (tb.left + tb.right) * 0.5f;
            for (int i = 0; i < 4; ++i) {
                float dx = midX - 16.0f + i * 9.0f;
                FillRR({ dx, tb.top + 4.5f, dx + 5.0f, tb.top + 9.5f }, 1.2f, C(0xFFFFFF, 0.58f));
            }
        }
        StrokeRR(r, 4.0f, C(0xFFFFFF, 0.1f));
    }

    // Setting Row Builder
    struct RowSpec {
        const wchar_t* glyph = L"\uE713";
        std::wstring name;
        std::wstring desc;
        std::wstring category;
        std::wstring tags;
        bool full = false;
        bool disabled = false;
        std::function<void(D2D1_RECT_F)> drawRight;
        std::function<void(D2D1_RECT_F)> drawBottom;
        float extraH = 0.0f;
        float rightReserve = 220.0f;
    };

    float DrawRowCard(D2D1_RECT_F r, const RowSpec& spec)
    {
        int id = AddHit(r, nullptr);
        bool hov = (!spec.disabled && m_hoverHit == id);
        FillRR(r, 6.0f, C(0xFFFFFF, hov ? 0.078f : 0.048f));
        StrokeRR(r, 6.0f, C(0xFFFFFF, 0.072f));
        float alpha = spec.disabled ? 0.45f : 1.0f;

        DrawTxt(spec.glyph, m_fIcon.Get(), { r.left + 10.0f, r.top + 12.0f, r.left + 40.0f, r.top + 44.0f },
            C(0xFFFFFF, 0.78f * alpha), DWRITE_TEXT_ALIGNMENT_CENTER);

        float textRight = spec.drawRight ? (r.right - spec.rightReserve) : (r.right - 14.0f);
        std::wstring title = spec.name;
        if (!m_searchQuery.empty() && !spec.category.empty()) title += L"  [" + spec.category + L"]";
        DrawTxt(title, m_fBody.Get(), { r.left + 44.0f, r.top + 9.0f, textRight, r.top + 28.0f }, C(0xFFFFFF, 0.94f * alpha));
        DrawTxt(spec.desc, m_fSub.Get(), { r.left + 44.0f, r.top + 29.0f, textRight, r.top + 48.0f }, C(0xFFFFFF, 0.56f * alpha));

        if (spec.drawRight && !spec.disabled) {
            spec.drawRight({ r.right - std::max(216.0f, spec.rightReserve - 8.0f), r.top + 10.0f, r.right - 12.0f, r.top + 46.0f });
        }
        if (spec.drawBottom && !spec.disabled) {
            spec.drawBottom({ r.left + 46.0f, r.top + 52.0f, r.right - 14.0f, r.bottom - 8.0f });
        }
        return r.bottom - r.top;
    }

    float DrawRowsGrid(float x, float y, float w, const std::vector<RowSpec>& rows, bool singleCol = false)
    {
        float gap = 4.0f;
        float colW = (singleCol || w < 580.0f) ? w : (w - gap) * 0.5f;
        bool twoCol = !singleCol && (w >= 580.0f);
        float cy = y;
        size_t i = 0;
        while (i < rows.size()) {
            const auto& a = rows[i];
            if (a.full || !twoCol) {
                float h = 58.0f + a.extraH;
                DrawRowCard({ x, cy, x + w, cy + h }, a);
                cy += h + gap;
                ++i;
            } else if (i + 1 < rows.size() && !rows[i + 1].full) {
                const auto& b = rows[i + 1];
                float h = std::max(58.0f + a.extraH, 58.0f + b.extraH);
                DrawRowCard({ x, cy, x + colW, cy + h }, a);
                DrawRowCard({ x + colW + gap, cy, x + w, cy + h }, b);
                cy += h + gap;
                i += 2;
            } else {
                float h = 58.0f + a.extraH;
                DrawRowCard({ x, cy, x + colW, cy + h }, a);
                cy += h + gap;
                ++i;
            }
        }
        return cy - y;
    }

    std::vector<RowSpec> BuildCustomizeRows(bool isDesk)
    {
        auto& s = isDesk ? m_state.config.desktop : m_state.config.lock;
        std::wstring cat = isDesk ? L"Desktop" : L"Lock Screen";
        bool isFolder = (s.sourceMode == L"folder");
        std::vector<RowSpec> rows;

        rows.push_back({ L"\uE799", L"Scaling mode", L"How video proportions fit your screen", cat, L"scale fill fit stretch", false, false,
            [this, &s](D2D1_RECT_F rr) {
                int cur = (s.stretch == L"fit") ? 1 : (s.stretch == L"stretch" ? 2 : 0);
                DrawSeg(rr.right, rr.top + 5.0f, {{L"Fill",0},{L"Fit",1},{L"Stretch",2}}, cur, [this, &s](int v) {
                    s.stretch = (v == 1) ? L"fit" : (v == 2 ? L"stretch" : L"fill");
                    QueueSave(true);
                });
            }
        });

        rows.push_back({ L"\uE706", L"Background dimming", isDesk ? L"Darken behind desktop icons" : L"Darken behind lock clock & widgets", cat, L"dim brightness opacity dark", false, false,
            nullptr,
            [this, &s](D2D1_RECT_F br) {
                wchar_t buf[16]{};
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(s.dimOpacity * 100.0)));
                DrawSlider(br, static_cast<float>(s.dimOpacity / 0.8), buf, [this, &s](float n) {
                    s.dimOpacity = std::round(n * 80.0) / 100.0;
                    QueueSave(false);
                });
            }, 30.0f
        });

        rows.push_back({ L"\uEC57", L"Playback speed", L"Slow down or speed up video tempo", cat, L"speed tempo rate", false, false,
            nullptr,
            [this, &s](D2D1_RECT_F br) {
                wchar_t buf[16]{};
                swprintf_s(buf, L"%.2fx", s.playbackSpeed);
                DrawSlider(br, static_cast<float>((s.playbackSpeed - 0.25) / 1.75), buf, [this, &s](float n) {
                    s.playbackSpeed = std::round((0.25 + n * 1.75) * 20.0) / 20.0;
                    QueueSave(false);
                });
            }, 30.0f
        });

        rows.push_back({ L"\uE767", L"Play audio", L"Unmute video audio track (muted by default)", cat, L"sound mute audio volume", false, false,
            [this, &s](D2D1_RECT_F rr) {
                DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, !s.muted, [this, &s](bool on) {
                    s.muted = !on;
                    if (on && s.volume <= 0.01) s.volume = 0.5;
                    QueueSave(true);
                });
            },
            !s.muted ? std::function<void(D2D1_RECT_F)>([this, &s](D2D1_RECT_F br) {
                wchar_t buf[16]{};
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(s.volume * 100.0)));
                DrawSlider(br, static_cast<float>(s.volume), buf, [this, &s](float n) {
                    s.volume = n;
                    QueueSave(false);
                });
            }) : nullptr,
            !s.muted ? 30.0f : 0.0f
        });

        rows.push_back({ L"\uE9D9", L"Frame rate cap", isDesk ? L"Limit GPU frame pacing" : L"Native uses zero-copy compositor", cat, L"fps frame rate 30 60 24 native", false, false,
            [this, &s](D2D1_RECT_F rr) {
                DrawSeg(rr.right, rr.top + 5.0f, {{L"Native",0},{L"60",60},{L"30",30},{L"24",24}}, s.fpsCap, [this, &s](int v) {
                    s.fpsCap = v; QueueSave(true);
                });
            }
        });

        rows.push_back({ L"\uE8B1", L"Playlist order", isFolder ? L"Folder rotation order" : L"Available when source is a folder", cat, L"folder playlist shuffle sequential", false, !isFolder,
            [this, &s](D2D1_RECT_F rr) {
                int cur = (s.playlistOrder == L"shuffle") ? 1 : (s.playlistOrder == L"fixed" ? 2 : 0);
                DrawSeg(rr.right, rr.top + 5.0f, {{L"Seq",0},{L"Shuffle",1},{L"Fixed",2}}, cur, [this, &s](int v) {
                    s.playlistOrder = (v == 1) ? L"shuffle" : (v == 2 ? L"fixed" : L"sequential");
                    QueueSave(true);
                });
            }
        });

        rows.push_back({ L"\uE823", L"Playlist rotation timer", isFolder ? L"Auto-switch folder videos" : L"Available when source is a folder", cat, L"playlist timer interval rotate", false, !isFolder,
            [this, &s](D2D1_RECT_F rr) {
                DrawSeg(rr.right, rr.top + 5.0f, {{L"End",0},{L"1m",60},{L"5m",300},{L"15m",900}}, s.playlistIntervalSec, [this, &s](int v) {
                    s.playlistIntervalSec = v; QueueSave(true);
                });
            }
        });

        rows.push_back({ L"\uE8C6", L"Loop trim points (sec)", L"Start to End seconds (0 = full video)", cat, L"trim loop cut start end", false, false,
            [this, &s](D2D1_RECT_F rr) {
                DrawTextBox({ rr.right - 200.0f, rr.top + 4.0f, rr.right - 134.0f, rr.top + 32.0f }, m_trimStartStr, L"Start", FocusField::TrimStart);
                DrawTextBox({ rr.right - 126.0f, rr.top + 4.0f, rr.right - 60.0f, rr.top + 32.0f }, m_trimEndStr, L"End", FocusField::TrimEnd);
                DrawButton({ rr.right - 54.0f, rr.top + 4.0f, rr.right, rr.top + 32.0f }, L"Reset", false, false, [this, &s]() {
                    s.trimStartSec = 0.0; s.trimEndSec = 0.0;
                    m_trimStartStr = L"0"; m_trimEndStr = L"0";
                    QueueSave(true);
                });
            }
        });

        if (isDesk) {
            auto& ex = m_state.config.desktopExtra;
            rows.push_back({ L"\uE950", L"Hardware video decode", L"Use GPU NVDEC / QuickSync / VCN", cat, L"gpu hardware decode", false, false,
                [this, &s](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, s.hardwareDecode, [this, &s](bool on) { s.hardwareDecode = on; QueueSave(true); }); }
            });
            rows.push_back({ L"\uE895", L"Smooth loop fade", L"Dip-to-black crossfade across loop boundary", cat, L"loop fade crossfade seamless", false, false,
                [this, &s](D2D1_RECT_F rr) {
                    int cur = static_cast<int>(std::lround(s.loopFadeSec * 10.0));
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Off",0},{L"0.4s",4},{L"0.8s",8},{L"1.2s",12}}, cur, [this, &s](int v) {
                        s.loopFadeSec = v / 10.0; QueueSave(true);
                    });
                }
            });
            rows.push_back({ L"\uE7F5", L"Primary display audio only", L"Prevent audio echo across multiple monitors", cat, L"audio primary display monitor echo", false, s.muted,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.audioPrimaryOnly, [this, &ex](bool on) { ex.audioPrimaryOnly = on; QueueSave(true); }); }
            });
            rows.push_back({ L"\uE74F", L"Auto-mute on other audio", L"Mute while Spotify, browser, or Discord plays", cat, L"mute duck audio spotify", false, s.muted,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.autoMuteOnOtherAudio, [this, &ex](bool on) { ex.autoMuteOnOtherAudio = on; QueueSave(true); }); }
            });
            rows.push_back({ L"\uE8B0", L"Cursor 2.5D parallax", L"GPU depth shift following mouse cursor", cat, L"mouse cursor parallax depth", false, false,
                nullptr,
                [this, &ex](D2D1_RECT_F br) {
                    int pct = static_cast<int>(std::lround(ex.parallaxStrength * 100.0));
                    wchar_t buf[16]{};
                    if (pct == 0) wcscpy_s(buf, L"Off"); else swprintf_s(buf, L"%d%%", pct);
                    DrawSlider(br, static_cast<float>(ex.parallaxStrength), buf, [this, &ex](float n) {
                        ex.parallaxStrength = std::round(n * 20.0) / 20.0;
                        QueueSave(false);
                    });
                }, 30.0f
            });
            rows.push_back({ L"\uE8D6", L"Audio spectrum visualizer", L"WASAPI loopback bars reacting to system audio", cat, L"audio visualizer spectrum wasapi", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.visualizerEnabled, [this, &ex](bool on) { ex.visualizerEnabled = on; QueueSave(true); }); },
                ex.visualizerEnabled ? std::function<void(D2D1_RECT_F)>([this, &ex](D2D1_RECT_F br) {
                    wchar_t buf[16]{};
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(ex.visualizerOpacity * 100.0)));
                    DrawSlider(br, static_cast<float>((ex.visualizerOpacity - 0.1) / 0.9), buf, [this, &ex](float n) {
                        ex.visualizerOpacity = 0.1 + n * 0.9;
                        QueueSave(false);
                    });
                }) : nullptr,
                ex.visualizerEnabled ? 30.0f : 0.0f
            });
            rows.push_back({ L"\uE9D2", L"Desktop HUD widget", L"Native Direct2D Clock, Date & Stats pill", cat, L"widget hud clock date cpu ram", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.widgetEnabled, [this, &ex](bool on) { ex.widgetEnabled = on; QueueSave(true); }); }
            });
            rows.push_back({ L"\uE950", L"Widget CPU & RAM stats", L"Show processor & memory % inside HUD", cat, L"widget cpu ram stats", false, !ex.widgetEnabled,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.widgetShowStats, [this, &ex](bool on) { ex.widgetShowStats = on; QueueSave(true); }); }
            });
            rows.push_back({ L"\uE75C", L"Taskbar appearance", L"24H2-safe transparent, blur, or acrylic taskbar", cat, L"taskbar transparent clear blur acrylic", true, false,
                [this, &ex](D2D1_RECT_F rr) {
                    int cur = 0;
                    if (ex.taskbarStyle == L"clear") cur = 1;
                    else if (ex.taskbarStyle == L"blur") cur = 2;
                    else if (ex.taskbarStyle == L"acrylic") cur = 3;
                    else if (ex.taskbarStyle == L"accent") cur = 4;
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Default",0},{L"Clear",1},{L"Blur",2},{L"Acrylic",3},{L"Accent",4}}, cur, [this, &ex](int v) {
                        static constexpr const wchar_t* kModes[] = { L"default", L"clear", L"blur", L"acrylic", L"accent" };
                        ex.taskbarStyle = kModes[std::clamp(v, 0, 4)];
                        QueueSave(true);
                    });
                }, nullptr, 0.0f, 300.0f
            });
            rows.push_back({ L"\uE740", L"Dynamic taskbar on maximize", L"Auto-blur clear taskbar when a window maximizes", cat, L"taskbar dynamic maximize opaque", false, ex.taskbarStyle != L"clear",
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.taskbarDynamicOpaque, [this, &ex](bool on) { ex.taskbarDynamicOpaque = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
            rows.push_back({ L"\uE8A9", L"Clean-Desk icon auto-hide", L"Fade desktop icons after mouse inactivity", cat, L"clean desk hide icons zen", true, false,
                [this, &ex](D2D1_RECT_F rr) {
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Off",0},{L"10s",10},{L"30s",30},{L"60s",60}}, ex.cleanDeskIdleSec, [this, &ex](int v) {
                        ex.cleanDeskIdleSec = v; QueueSave(true);
                    });
                }, nullptr, 0.0f, 220.0f
            });
            rows.push_back({ L"\uE8D6", L"Now Playing media card", L"Frosted Spotify / YT Music card with album art", cat, L"spotify music now playing smtc media", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.nowPlayingWidget, [this, &ex](bool on) { ex.nowPlayingWidget = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
            rows.push_back({ L"\uE916", L"Pomodoro focus timer", L"Minimal 25m focus / 5m break desktop pill", cat, L"pomodoro focus timer productivity", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.pomodoroEnabled, [this, &ex](bool on) { ex.pomodoroEnabled = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
            rows.push_back({ L"\uE7F6", L"Ambient soundscape", L"Zero-disk procedural rain, brown noise, or wind", cat, L"ambient sound rain brown noise wind focus", true, false,
                [this, &ex](D2D1_RECT_F rr) {
                    int cur = 0;
                    if (ex.ambientSound == L"rain") cur = 1;
                    else if (ex.ambientSound == L"brown") cur = 2;
                    else if (ex.ambientSound == L"wind") cur = 3;
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Off",0},{L"Rain",1},{L"Brown",2},{L"Wind",3}}, cur, [this, &ex](int v) {
                        static constexpr const wchar_t* kAmb[] = { L"none", L"rain", L"brown", L"wind" };
                        ex.ambientSound = kAmb[std::clamp(v, 0, 3)];
                        QueueSave(true);
                    });
                },
                ex.ambientSound != L"none" ? std::function<void(D2D1_RECT_F)>([this, &ex](D2D1_RECT_F br) {
                    wchar_t buf[16]{};
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(ex.ambientVolume * 100.0)));
                    DrawSlider(br, static_cast<float>(ex.ambientVolume), buf, [this, &ex](float n) {
                        ex.ambientVolume = n; QueueSave(false);
                    });
                }) : nullptr,
                ex.ambientSound != L"none" ? 30.0f : 0.0f, 220.0f
            });
            rows.push_back({ L"\uE790", L"Chameleon accent sync", L"Tint widgets & taskbar from active wallpaper colors", cat, L"chameleon accent color material you", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.chameleonAccent, [this, &ex](bool on) { ex.chameleonAccent = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
        } else {
            auto& lx = m_state.config.lockExtra;
            rows.push_back({ L"\uE823", L"Lock Screen clock style", L"Replace default clock with curated typography", cat, L"lock clock style minimal editorial dot flip hud", true, false,
                [this, &lx](D2D1_RECT_F rr) {
                    int cur = 0;
                    if (lx.clockStyle == L"minimal") cur = 1;
                    else if (lx.clockStyle == L"editorial") cur = 2;
                    else if (lx.clockStyle == L"dotmatrix") cur = 3;
                    else if (lx.clockStyle == L"flip") cur = 4;
                    else if (lx.clockStyle == L"hud") cur = 5;
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Default",0},{L"Minimal",1},{L"Serif",2},{L"Dots",3},{L"Flip",4},{L"HUD",5}}, cur, [this, &lx](int v) {
                        static constexpr const wchar_t* kStyles[] = { L"default", L"minimal", L"editorial", L"dotmatrix", L"flip", L"hud" };
                        lx.clockStyle = kStyles[std::clamp(v, 0, 5)];
                        QueueSave(true);
                    });
                }, nullptr, 0.0f, 340.0f
            });
            rows.push_back({ L"\uE8B0", L"Lock clock position", L"Vertical alignment on Lock Screen", cat, L"clock position top center bottom", true, lx.clockStyle == L"default",
                [this, &lx](D2D1_RECT_F rr) {
                    int cur = (lx.clockPosition == L"center") ? 1 : (lx.clockPosition == L"bottom" ? 2 : 0);
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Top",0},{L"Center",1},{L"Bottom",2}}, cur, [this, &lx](int v) {
                        lx.clockPosition = (v == 1) ? L"center" : (v == 2 ? L"bottom" : L"top");
                        QueueSave(true);
                    });
                }, nullptr, 0.0f, 180.0f
            });
            rows.push_back({ L"\uE916", L"24-hour clock format", L"Display 24-hour time on custom clock", cat, L"24h clock format time", false, lx.clockStyle == L"default",
                [this, &lx](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, lx.clock24h, [this, &lx](bool on) { lx.clock24h = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
            rows.push_back({ L"\uE74D", L"Debloat Lock Screen", L"Hide Windows MSN weather, tips & promo cards", cat, L"debloat hide msn weather tips ads", false, false,
                [this, &lx](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, lx.debloatLockScreen, [this, &lx](bool on) { lx.debloatLockScreen = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
            rows.push_back({ L"\uE8D6", L"Lock Screen Now Playing", L"Show frosted music card with album art on lock", cat, L"lock now playing music spotify", false, false,
                [this, &lx](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, lx.lockNowPlaying, [this, &lx](bool on) { lx.lockNowPlaying = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
            rows.push_back({ L"\uE83F", L"Lock Screen battery capsule", L"Show charging & battery % pill on lock", cat, L"lock battery charging capsule", false, false,
                [this, &lx](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, lx.lockBatteryCapsule, [this, &lx](bool on) { lx.lockBatteryCapsule = on; QueueSave(true); }); }, nullptr, 0.0f, 64.0f
            });
        }
        return rows;
    }

    std::vector<RowSpec> BuildPowerRows()
    {
        auto& pw = m_state.config.power;
        auto& ex = m_state.config.desktopExtra;
        return {
            { L"\uE7FC", L"Pause for fullscreen apps", L"Suspend playback while games or fullscreen apps run", L"Power", L"fullscreen game pause", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.pauseOnFullscreen, [this, &ex](bool on) { ex.pauseOnFullscreen = on; QueueSave(true); }); } },
            { L"\uE737", L"Pause under maximized windows", L"Per-monitor check pauses covered displays", L"Power", L"maximized occlusion monitor", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.pauseOnMaximized, [this, &ex](bool on) { ex.pauseOnMaximized = on; QueueSave(true); }); } },
            { L"\uE7F8", L"Pause when display turns off", L"Suspend decoding when monitors enter standby", L"Power", L"screen display off sleep", false, false,
                [this, &pw](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, pw.pauseOnDisplayOff, [this, &pw](bool on) { pw.pauseOnDisplayOff = on; QueueSave(true); }); } },
            { L"\uE74C", L"Pause for specific apps", L"Comma-separated .exe names (e.g. obs64.exe)", L"Power", L"pause apps process obs blender", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawTextBox({ rr.right - 205.0f, rr.top + 4.0f, rr.right, rr.top + 32.0f }, ex.pauseApps, L"obs64.exe, blender.exe", FocusField::PauseApps); } },
            { L"\uEBAA", L"Pause on Battery Saver", L"Zero CPU/GPU when Windows Energy Saver turns on", L"Power", L"battery saver energy", false, false,
                [this, &pw](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, pw.pauseOnBatterySaver, [this, &pw](bool on) { pw.pauseOnBatterySaver = on; QueueSave(true); }); } },
            { L"\uE83F", L"Pause whenever unplugged", L"Freeze on static poster when AC charger is unplugged", L"Power", L"battery unplugged laptop", false, false,
                [this, &pw](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, pw.pauseOnBattery, [this, &pw](bool on) { pw.pauseOnBattery = on; QueueSave(true); }); } },
            { L"\uEA68", L"Battery frame rate limit", L"Cap frame rate on battery if not paused", L"Power", L"battery fps cap", false, pw.pauseOnBattery,
                [this, &pw](D2D1_RECT_F rr) {
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Off",0},{L"30",30},{L"24",24},{L"15",15}}, pw.batteryFpsCap, [this, &pw](int v) {
                        pw.batteryFpsCap = v; QueueSave(true);
                    });
                } },
            { L"\uE950", L"Pin to integrated GPU (iGPU)", L"Keep discrete NVIDIA/AMD GPU asleep on laptops", L"Power", L"laptop igpu dgpu optimus", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.preferIntegratedGpu, [this, &ex](bool on) { ex.preferIntegratedGpu = on; QueueSave(true); }); } },
            { L"\uE708", L"OLED true-black idle timeout", L"Fade desktop to #000000 and pause after idle", L"Power", L"oled burn in black idle", false, false,
                [this, &ex](D2D1_RECT_F rr) {
                    DrawSeg(rr.right, rr.top + 5.0f, {{L"Off",0},{L"3m",3},{L"5m",5},{L"10m",10},{L"15m",15}}, ex.oledIdleMinutes, [this, &ex](int v) {
                        ex.oledIdleMinutes = v; QueueSave(true);
                    });
                } },
            { L"\uE7C2", L"Subtle OLED pixel-shift", L"Slowly drift wallpaper by +-3 px", L"Power", L"oled pixel shift drift", false, false,
                [this, &ex](D2D1_RECT_F rr) { DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, ex.oledPixelShift, [this, &ex](bool on) { ex.oledPixelShift = on; QueueSave(true); }); } }
        };
    }

    std::vector<RowSpec> BuildSystemRows()
    {
        wchar_t deskDesc[128]{};
        if (m_state.desktopPid) {
            swprintf_s(deskDesc, L"Running (PID %lu, %.1f MB) with Tray icon", m_state.desktopPid, m_state.desktopMemMB);
        } else {
            wcscpy_s(deskDesc, L"Stopped");
        }
        return {
            { L"\uE770", L"Boot service (PrysloService)", m_state.serviceState + L" — cold-boot Lock Screen", L"System", L"service boot local system uac", false, false,
                [this](D2D1_RECT_F rr) {
                    DrawButton({ rr.right - 186.0f, rr.top + 5.0f, rr.right - 84.0f, rr.top + 31.0f },
                        m_state.serviceRunning ? L"Reinstall" : L"Install", true, false, [this]() { TriggerServiceAction(L"--install"); });
                    DrawButton({ rr.right - 78.0f, rr.top + 5.0f, rr.right, rr.top + 31.0f },
                        L"Uninstall", false, true, [this]() { TriggerServiceAction(L"--uninstall"); });
                } },
            { L"\uE7F4", L"Desktop background engine", deskDesc, L"System", L"desktop engine process tray", false, false,
                [this](D2D1_RECT_F rr) {
                    DrawButton({ rr.right - 196.0f, rr.top + 5.0f, rr.right - 138.0f, rr.top + 31.0f }, L"Start", false, false, [this]() {
                        if (Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName)) {
                            ShowToast(L"Starting Desktop engine...");
                            SetTimer(m_hwnd, kTimerStatusRefresh, 450, nullptr);
                        } else {
                            ShowToast(L"Failed to launch Pryslo.Desktop.exe.");
                        }
                        Invalidate();
                    });
                    DrawButton({ rr.right - 132.0f, rr.top + 5.0f, rr.right - 64.0f, rr.top + 31.0f }, L"Pause", false, false, [this]() {
                        if (HWND h = FindWindowW(Pryslo::kDesktopMsgClass, nullptr)) PostMessageW(h, Pryslo::WM_PRYSLO_PAUSE_TOGGLE, 0, 0);
                        ShowToast(L"Toggled playback.");
                    });
                    DrawButton({ rr.right - 58.0f, rr.top + 5.0f, rr.right, rr.top + 31.0f }, L"Stop", false, true, [this]() {
                        if (HWND h = FindWindowW(Pryslo::kDesktopMsgClass, nullptr)) PostMessageW(h, Pryslo::WM_PRYSLO_QUIT, 0, 0);
                        ShowToast(L"Stopping Desktop engine...");
                        SetTimer(m_hwnd, kTimerStatusRefresh, 350, nullptr);
                        Invalidate();
                    });
                } },
            { L"\uE8A9", L"Desktop & Start Menu shortcuts", L"Add Pryslo Studio shortcuts for quick access", L"System", L"shortcut pin start menu", false, false,
                [this](D2D1_RECT_F rr) {
                    DrawButton({ rr.right - 132.0f, rr.top + 5.0f, rr.right, rr.top + 31.0f }, L"Create shortcuts", true, false, [this]() {
                        ShowToast(StudioState::CreateShortcuts());
                    });
                } }
        };
    }

    void TriggerServiceAction(const std::wstring& flag)
    {
        HWND hwnd = m_hwnd;
        std::thread([flag, hwnd]() {
            auto* out = new std::wstring();
            Pryslo::RunElevatedServiceCommand(flag.c_str(), out);
            if (!PostMessageW(hwnd, kMsgAsyncDone, 0, reinterpret_cast<LPARAM>(out))) delete out;
        }).detach();
    }

    void Render()
    {
        if (!m_d2dCtx || !m_targetBmp) return;
        m_hits.clear();
        m_previewZones.clear();
        m_nextHitId = 1;

        float W = ClientDipW(), H = ClientDipH();
        m_d2dCtx->SetTarget(m_targetBmp.Get());
        m_d2dCtx->BeginDraw();
        m_d2dCtx->Clear(D2D1::ColorF(18.0f / 255.0f, 18.0f / 255.0f, 20.0f / 255.0f, 0.56f));

        // Titlebar (36 DIPs) with new Pryslo logo
        float tbAlpha = m_winActive ? 1.0f : 0.55f;
        if (m_logoBmp) {
            m_d2dCtx->DrawBitmap(m_logoBmp.Get(), { 14.0f, 10.0f, 30.0f, 26.0f }, tbAlpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            DrawTxt(L"\uE768", m_fCap.Get(), { 12.0f, 0.0f, 32.0f, 36.0f }, C(0x0A84FF, tbAlpha), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        DrawTxt(L"Pryslo", m_fSub.Get(), { 36.0f, 0.0f, 180.0f, 36.0f }, C(0xFFFFFF, 0.80f * tbAlpha));

        auto drawCap = [&](float x, const wchar_t* gl, bool isClose, std::function<void()> fn) {
            D2D1_RECT_F r{ x, 0.0f, x + 46.0f, 32.0f };
            int id = AddHit(r, std::move(fn));
            bool hov = (m_hoverHit == id);
            if (hov) {
                m_br->SetColor(isClose ? C(0xC42B1C) : C(0xFFFFFF, 0.08f));
                m_d2dCtx->FillRectangle(r, m_br.Get());
            }
            DrawTxt(gl, m_fCap.Get(), r, C(0xFFFFFF, (hov ? 1.0f : 0.78f) * tbAlpha), DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        drawCap(W - 138.0f, L"\uE921", false, [this]() { ShowWindow(m_hwnd, SW_MINIMIZE); });
        drawCap(W - 92.0f, IsZoomed(m_hwnd) ? L"\uE923" : L"\uE922", false, [this]() {
            ShowWindow(m_hwnd, IsZoomed(m_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        });
        drawCap(W - 46.0f, L"\uE8BB", true, [this]() { PostMessageW(m_hwnd, WM_CLOSE, 0, 0); });

        // Sidebar
        bool compact = (W < 680.0f);
        float sideW = compact ? 58.0f : 238.0f;
        if (!compact) {
            DrawTextBox({ 16.0f, 44.0f, sideW - 12.0f, 76.0f }, m_searchQuery, L"Search settings", FocusField::Search, true);
        }

        float ny = compact ? 44.0f : 90.0f;
        for (auto const& t : kNavDefs) {
            if (t.sep) {
                m_br->SetColor(C(0xFFFFFF, 0.08f));
                m_d2dCtx->FillRectangle({ 18.0f, ny + 6.0f, sideW - 18.0f, ny + 7.0f }, m_br.Get());
                ny += 14.0f;
                continue;
            }
            D2D1_RECT_F nr{ compact ? 6.0f : 12.0f, ny, sideW - 8.0f, ny + 34.0f };
            TabId tid = t.id;
            int id = AddHit(nr, [this, tid]() {
                CommitPendingTextFocus();
                m_focus = FocusField::None;
                m_searchQuery.clear();
                m_tab = tid;
                m_scrollY = 0.0f;
                if (tid == TabId::Logs) {
                    m_state.RefreshLogs();
                    m_pendingScrollBottom = true;
                }
                if (tid == TabId::Library) m_state.RefreshLibrary();
                if (tid == TabId::Customize) SyncTrimFieldsFromConfig();
                SyncPreviews();
                Invalidate();
            });
            bool act = (m_searchQuery.empty() && m_tab == tid);
            bool hov = (m_hoverHit == id);
            if (act) {
                FillRR(nr, 5.0f, C(0xFFFFFF, 0.082f));
                FillRR({ nr.left, nr.top + 9.0f, nr.left + 3.0f, nr.bottom - 9.0f }, 1.5f, C(0x0A84FF));
            } else if (hov) {
                FillRR(nr, 5.0f, C(0xFFFFFF, 0.055f));
            }
            if (compact) {
                DrawTxt(t.glyph, m_fIcon.Get(), nr, C(0xFFFFFF, act ? 1.0f : 0.78f), DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                DrawTxt(t.glyph, m_fIcon.Get(), { nr.left + 8.0f, nr.top, nr.left + 36.0f, nr.bottom },
                    C(0xFFFFFF, act ? 1.0f : 0.78f), DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawTxt(t.label, m_fBody.Get(), { nr.left + 40.0f, nr.top, nr.right - 8.0f, nr.bottom },
                    C(0xFFFFFF, act ? 1.0f : 0.78f));
            }
            ny += 36.0f;
        }

        if (!compact) {
            m_br->SetColor(C(0xFFFFFF, 0.08f));
            m_d2dCtx->FillRectangle({ 18.0f, H - 56.0f, sideW - 18.0f, H - 55.0f }, m_br.Get());
            m_br->SetColor(m_state.serviceRunning ? C(0x30D158) : C(0xFFD60A));
            m_d2dCtx->FillEllipse(D2D1::Ellipse({ 24.0f, H - 39.0f }, 3.0f, 3.0f), m_br.Get());
            DrawTxt(m_state.serviceRunning ? L"Service: Running" : L"Service: User mode", m_fSub.Get(),
                { 34.0f, H - 48.0f, sideW - 12.0f, H - 30.0f }, C(0xFFFFFF, 0.56f));

            m_br->SetColor(m_state.desktopPid ? C(0x30D158) : C(0xFF453A));
            m_d2dCtx->FillEllipse(D2D1::Ellipse({ 24.0f, H - 20.0f }, 3.0f, 3.0f), m_br.Get());
            wchar_t dBuf[64]{};
            if (m_state.desktopPid) swprintf_s(dBuf, L"Desktop: %.1f MB", m_state.desktopMemMB);
            else wcscpy_s(dBuf, L"Desktop: Stopped");
            DrawTxt(dBuf, m_fSub.Get(), { 34.0f, H - 29.0f, sideW - 12.0f, H - 11.0f }, C(0xFFFFFF, 0.56f));
        }

        // Scrollable Content Area
        D2D1_RECT_F view{ sideW + 14.0f, 40.0f, W - 22.0f, H - 12.0f };
        float cw = std::min(1080.0f, view.right - view.left);
        float cx = view.left;
        m_d2dCtx->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        float y = view.top - m_scrollY;
        float startY = y;

        if (!m_searchQuery.empty()) {
            DrawTxt(L"Search results", m_fTitle.Get(), { cx, y, cx + cw, y + 36.0f }, C(0xFFFFFF, 0.94f));
            y += 46.0f;
            std::wstring q = m_searchQuery;
            std::transform(q.begin(), q.end(), q.begin(), ::towlower);
            std::vector<RowSpec> hits;
            auto collect = [&](const std::vector<RowSpec>& list) {
                for (auto const& r : list) {
                    std::wstring hay = r.name + L" " + r.desc + L" " + r.category + L" " + r.tags;
                    std::transform(hay.begin(), hay.end(), hay.begin(), ::towlower);
                    if (hay.find(q) != std::wstring::npos) hits.push_back(r);
                }
            };
            collect(BuildCustomizeRows(false));
            collect(BuildCustomizeRows(true));
            collect(BuildPowerRows());
            collect(BuildSystemRows());
            if (hits.empty()) {
                DrawTxt(L"No settings match your search.", m_fSub.Get(), { cx + 4.0f, y, cx + cw, y + 28.0f }, C(0xFFFFFF, 0.56f));
                y += 34.0f;
            } else {
                y += DrawRowsGrid(cx, y, cw, hits);
            }
        } else {
            const wchar_t* pageTitle = L"Wallpapers";
            for (auto const& t : kNavDefs) if (!t.sep && t.id == m_tab) pageTitle = t.label;
            DrawTxt(pageTitle, m_fTitle.Get(), { cx, y, cx + cw - 200.0f, y + 36.0f }, C(0xFFFFFF, 0.94f));
            if (m_tab == TabId::Customize) {
                DrawSeg(cx + cw, y + 5.0f, {{L"Lock Screen",0},{L"Desktop",1}}, m_customTarget, [this](int v) {
                    CommitPendingTextFocus();
                    m_customTarget = v;
                    SyncTrimFieldsFromConfig();
                    SyncPreviews();
                    Invalidate();
                });
            } else if (m_tab == TabId::Power) {
                const wchar_t* pTxt = m_state.batterySaver ? L"Battery Saver Active" : (m_state.acPower ? L"On AC Power" : L"On Battery");
                D2D1_RECT_F pr{ cx + cw - 130.0f, y + 7.0f, cx + cw, y + 29.0f };
                FillRR(pr, 11.0f, m_state.batterySaver ? C(0xFFD60A, 0.16f) : C(0x30D158, 0.16f));
                DrawTxt(pTxt, m_fSub.Get(), pr, m_state.batterySaver ? C(0xFFD60A) : C(0x30D158), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            y += 46.0f;

            if (m_tab == TabId::Wallpapers) y = RenderWallpapersPage(cx, y, cw);
            else if (m_tab == TabId::Customize) y = RenderCustomizePage(cx, y, cw);
            else if (m_tab == TabId::Library) y = RenderLibraryPage(cx, y, cw);
            else if (m_tab == TabId::Monitors) y = RenderMonitorsPage(cx, y, cw);
            else if (m_tab == TabId::Power) y = RenderPowerPage(cx, y, cw);
            else if (m_tab == TabId::System) y = RenderSystemPage(cx, y, cw);
            else if (m_tab == TabId::Logs) y = RenderLogsPage(cx, y, cw);
        }

        m_maxScrollY = std::max(0.0f, (y - startY) - (view.bottom - view.top) + 24.0f);
        if (m_pendingScrollBottom) {
            m_pendingScrollBottom = false;
            if (m_scrollY < m_maxScrollY) {
                m_scrollY = m_maxScrollY;
                Invalidate();
            }
        }
        m_scrollY = std::clamp(m_scrollY, 0.0f, m_maxScrollY);
        m_d2dCtx->PopAxisAlignedClip();

        // Lively-style Drag & Drop Overlay
        if (m_dragActive) {
            D2D1_RECT_F ov{ 14.0f, 44.0f, W - 14.0f, H - 14.0f };
            FillRR(ov, 12.0f, C(0x0C0E12, 0.88f));
            StrokeRR(ov, 12.0f, C(0x0A84FF, 0.65f), 2.0f);
            float midY = (ov.top + ov.bottom) * 0.5f;
            DrawTxt(L"Drop video or playlist folder", m_fTitle.Get(), { ov.left, midY - 120.0f, ov.right, midY - 84.0f },
                C(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawTxt(L"Supports .mp4, .mkv, .mov, .webm, .wmv or a folder playlist", m_fSub.Get(),
                { ov.left, midY - 82.0f, ov.right, midY - 60.0f }, C(0xFFFFFF, 0.6f), DWRITE_TEXT_ALIGNMENT_CENTER);

            struct Zone { const wchar_t* gl; const wchar_t* t; const wchar_t* d; } zones[3] = {
                { L"\uE72E", L"Lock Screen", L"Play on Windows Lock Screen" },
                { L"\uE8B9", L"Lock + Desktop", L"Apply to both screens" },
                { L"\uE7F4", L"Desktop", L"Play behind Desktop icons" }
            };
            float zw = 185.0f, zg = 14.0f, zx0 = (W - (zw * 3.0f + zg * 2.0f)) * 0.5f;
            for (int zi = 0; zi < 3; ++zi) {
                D2D1_RECT_F zr{ zx0 + zi * (zw + zg), midY - 34.0f, zx0 + zi * (zw + zg) + zw, midY + 94.0f };
                bool hot = (m_dragZone == zi);
                FillRR(zr, 10.0f, hot ? C(0x0A84FF, 0.24f) : C(0xFFFFFF, 0.06f));
                StrokeRR(zr, 10.0f, hot ? C(0x0A84FF) : C(0xFFFFFF, 0.14f));
                DrawTxt(zones[zi].gl, m_fClock.Get(), { zr.left, zr.top + 18.0f, zr.right, zr.top + 48.0f }, C(0x5AB0FF), DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawTxt(zones[zi].t, m_fSec.Get(), { zr.left + 8.0f, zr.top + 56.0f, zr.right - 8.0f, zr.top + 78.0f }, C(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawTxt(zones[zi].d, m_fSub.Get(), { zr.left + 8.0f, zr.top + 80.0f, zr.right - 8.0f, zr.top + 104.0f }, C(0xFFFFFF, 0.6f), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // Toast Notification
        if (m_toastVisible && !m_toastText.empty()) {
            float tw = std::min(460.0f, static_cast<float>(m_toastText.size()) * 7.2f + 32.0f);
            D2D1_RECT_F tr{ W - tw - 20.0f, H - 48.0f, W - 20.0f, H - 16.0f };
            FillRR(tr, 6.0f, C(0x1C1C20, 0.96f));
            StrokeRR(tr, 6.0f, C(0xFFFFFF, 0.16f));
            DrawTxt(m_toastText, m_fBody.Get(), tr, C(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        m_d2dCtx->EndDraw();
        m_swapChain->Present(1, 0);
    }

    float RenderWallpapersPage(float x, float y, float w)
    {
        auto& cfg = m_state.config;
        if (cfg.lock.enabled && !m_state.serviceRunning) {
            D2D1_RECT_F br{ x, y, x + w, y + 54.0f };
            FillRR(br, 6.0f, C(0x0A84FF, 0.12f));
            StrokeRR(br, 6.0f, C(0x0A84FF, 0.30f));
            DrawTxt(L"\uE946", m_fIcon.Get(), { x + 12.0f, y, x + 38.0f, y + 54.0f }, C(0x0A84FF), DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawTxt(L"Install background service for cold-boot Lock Screen", m_fBody.Get(), { x + 44.0f, y + 8.0f, x + w - 130.0f, y + 26.0f }, C(0xFFFFFF));
            DrawTxt(L"PrysloService is not running. Install once (UAC) for live Lock Screen before sign-in.", m_fSub.Get(), { x + 44.0f, y + 27.0f, x + w - 130.0f, y + 46.0f }, C(0xFFFFFF, 0.6f));
            DrawButton({ x + w - 122.0f, y + 14.0f, x + w - 12.0f, y + 40.0f }, L"Install Service", true, false, [this]() { TriggerServiceAction(L"--install"); });
            y += 66.0f;
        } else if ((cfg.desktop.enabled || cfg.desktopExtra.syncWithLock) && !m_state.desktopPid) {
            D2D1_RECT_F br{ x, y, x + w, y + 54.0f };
            FillRR(br, 6.0f, C(0xFFD60A, 0.09f));
            StrokeRR(br, 6.0f, C(0xFFD60A, 0.25f));
            DrawTxt(L"\uE7BA", m_fIcon.Get(), { x + 12.0f, y, x + 38.0f, y + 54.0f }, C(0xFFD60A), DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawTxt(L"Desktop engine is not running", m_fBody.Get(), { x + 44.0f, y + 8.0f, x + w - 130.0f, y + 26.0f }, C(0xFFFFFF));
            DrawTxt(L"Desktop wallpaper is enabled but the background engine is stopped.", m_fSub.Get(), { x + 44.0f, y + 27.0f, x + w - 130.0f, y + 46.0f }, C(0xFFFFFF, 0.6f));
            DrawButton({ x + w - 122.0f, y + 14.0f, x + w - 12.0f, y + 40.0f }, L"Start Engine", true, false, [this]() {
                if (Pryslo::LaunchSiblingDetached(Pryslo::kDesktopExeName)) {
                    ShowToast(L"Starting Desktop engine...");
                    SetTimer(m_hwnd, kTimerStatusRefresh, 450, nullptr);
                } else {
                    ShowToast(L"Failed to launch Pryslo.Desktop.exe.");
                }
                Invalidate();
            });
            y += 66.0f;
        } else if (cfg.lock.enabled) {
            DWORD noLock = 0, sz = sizeof(noLock);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Personalization",
                L"NoLockScreen", RRF_RT_REG_DWORD, nullptr, &noLock, &sz) == ERROR_SUCCESS && noLock == 1)
            {
                D2D1_RECT_F br{ x, y, x + w, y + 54.0f };
                FillRR(br, 6.0f, C(0xFFD60A, 0.09f));
                StrokeRR(br, 6.0f, C(0xFFD60A, 0.25f));
                DrawTxt(L"\uE7BA", m_fIcon.Get(), { x + 12.0f, y, x + 38.0f, y + 54.0f }, C(0xFFD60A), DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawTxt(L"Windows Lock Screen is disabled by policy (NoLockScreen = 1)", m_fBody.Get(), { x + 44.0f, y + 8.0f, x + w - 20.0f, y + 26.0f }, C(0xFFFFFF));
                DrawTxt(L"Windows skips LockApp directly to Sign-In; only your static lock poster can be shown.", m_fSub.Get(), { x + 44.0f, y + 27.0f, x + w - 20.0f, y + 46.0f }, C(0xFFFFFF, 0.6f));
                y += 66.0f;
            }
        }

        // Side-by-side Live Stage Cards
        float gap = 10.0f;
        float cw = (w - gap) * 0.5f;
        float thumbH = cw * 9.0f / 16.0f;
        float cardH = thumbH + 98.0f;

        for (int idx = 0; idx < 2; ++idx) {
            bool isLock = (idx == 0);
            float cx = x + idx * (cw + gap);
            D2D1_RECT_F cr{ cx, y, cx + cw, y + cardH };
            FillRR(cr, 8.0f, C(0xFFFFFF, 0.048f));
            StrokeRR(cr, 8.0f, C(0xFFFFFF, 0.08f));

            D2D1_RECT_F tr{ cx + 1.0f, y + 1.0f, cx + cw - 1.0f, y + thumbH };
            const std::wstring& pPath = isLock ? m_state.lockPreviewPath : m_state.desktopPreviewPath;
            const auto& pSurf = isLock ? cfg.lock : cfg.desktop;
            double dim = pSurf.dimOpacity;
            DrawSurfaceThumbnail(isLock ? 1 : 2, tr, pPath, pSurf.stretch, pSurf.playbackSpeed, dim, isLock);

            float by = y + thumbH + 10.0f;
            DrawTxt(isLock ? L"Lock Screen" : L"Desktop", m_fSec.Get(), { cx + 14.0f, by, cx + 115.0f, by + 22.0f }, C(0xFFFFFF));

            std::wstring pill = isLock
                ? (cfg.lock.enabled ? (m_state.lockAttached ? L"Attached" : L"Armed") : L"Off")
                : (m_state.desktopPid ? L"Playing" : (cfg.desktop.enabled ? L"Stopped" : L"Off"));
            bool pOk = isLock ? cfg.lock.enabled : (m_state.desktopPid != 0);
            FillRR({ cx + 118.0f, by + 2.0f, cx + 184.0f, by + 20.0f }, 9.0f, pOk ? C(0x30D158, 0.16f) : C(0xFFFFFF, 0.07f));
            DrawTxt(pill, m_fSub.Get(), { cx + 118.0f, by + 2.0f, cx + 184.0f, by + 20.0f }, pOk ? C(0x30D158) : C(0xFFFFFF, 0.56f), DWRITE_TEXT_ALIGNMENT_CENTER);

            bool swOn = isLock ? cfg.lock.enabled : (cfg.desktop.enabled || cfg.desktopExtra.syncWithLock);
            DrawSwitch(cx + cw - 54.0f, by + 1.0f, swOn, [this, isLock](bool val) {
                if (isLock) m_state.config.lock.enabled = val;
                else {
                    m_state.config.desktop.enabled = val;
                    if (!val) m_state.config.desktopExtra.syncWithLock = false;
                }
                QueueSave(true);
            });

            std::wstring srcTxt;
            if (isLock) {
                srcTxt = (cfg.lock.sourceMode == L"folder")
                    ? (L"Folder: " + StudioState::BaseName(cfg.lock.folderPath))
                    : (cfg.lock.videoPath.empty() ? L"No wallpaper selected" : Pryslo::GetSourceDisplayName(cfg.lock.videoPath));
            } else if (cfg.desktopExtra.syncWithLock) {
                srcTxt = L"Mirroring Lock Screen";
            } else {
                srcTxt = (cfg.desktop.sourceMode == L"folder")
                    ? (L"Folder: " + StudioState::BaseName(cfg.desktop.folderPath))
                    : (cfg.desktop.videoPath.empty() ? L"No wallpaper selected" : Pryslo::GetSourceDisplayName(cfg.desktop.videoPath));
            }
            DrawTxt(srcTxt, m_fSub.Get(), { cx + 14.0f, by + 26.0f, cx + cw - 14.0f, by + 44.0f }, C(0xFFFFFF, 0.58f));

            float btnY = by + 50.0f;
            const wchar_t* tgt = isLock ? L"lock" : L"desktop";
            if (!isLock && cfg.desktopExtra.syncWithLock) {
                DrawButton({ cx + 14.0f, btnY, cx + 148.0f, btnY + 26.0f }, L"Use separate video", false, false, [this]() {
                    m_state.config.desktopExtra.syncWithLock = false;
                    m_state.config.desktop.enabled = true;
                    QueueSave(true);
                });
            } else {
                DrawButton({ cx + 12.0f, btnY, cx + 68.0f, btnY + 26.0f }, L"Video...", true, false, [this, tgt]() {
                    std::wstring p = StudioState::ShowOpenDialog(m_hwnd, false);
                    if (!p.empty()) TriggerApplyTarget(tgt, p);
                });
                DrawButton({ cx + 72.0f, btnY, cx + 126.0f, btnY + 26.0f }, L"Folder...", false, false, [this, tgt]() {
                    std::wstring p = StudioState::ShowOpenDialog(m_hwnd, true);
                    if (!p.empty()) TriggerApplyTarget(tgt, p);
                });
                bool hasSrc = isLock ? !m_state.lockPreviewPath.empty() : !m_state.desktopPreviewPath.empty();
                if (hasSrc) {
                    DrawButton({ cx + 130.0f, btnY, cx + 172.0f, btnY + 26.0f }, L"Clear", false, true, [this, isLock]() {
                        auto& sf = isLock ? m_state.config.lock : m_state.config.desktop;
                        sf.enabled = false; sf.videoPath.clear(); sf.folderPath.clear();
                        if (!isLock) m_state.config.desktopExtra.syncWithLock = false;
                        QueueSave(true);
                        SyncTrimFieldsFromConfig();
                        ShowToast(isLock ? L"Cleared Lock Screen." : L"Cleared Desktop.");
                    });
                }
            }
            D2D1_RECT_F lnk{ cx + cw - 82.0f, btnY, cx + cw - 10.0f, btnY + 26.0f };
            AddHit(lnk, [this, idx]() {
                CommitPendingTextFocus();
                m_tab = TabId::Customize; m_customTarget = idx; m_scrollY = 0.0f;
                SyncTrimFieldsFromConfig();
                SyncPreviews(); Invalidate();
            });
            DrawTxt(L"Customize ->", m_fSub.Get(), lnk, C(0x5AB0FF), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        y += cardH + 12.0f;

        std::vector<RowSpec> quick = {
            { L"\uE8B9", L"Apply to both screens", L"Pick one video or folder (or drag & drop)", L"", L"", false, false,
                [this](D2D1_RECT_F rr) {
                    DrawButton({ rr.right - 144.0f, rr.top + 5.0f, rr.right - 72.0f, rr.top + 31.0f }, L"Video...", true, false, [this]() {
                        std::wstring p = StudioState::ShowOpenDialog(m_hwnd, false);
                        if (!p.empty()) TriggerApplyTarget(L"both", p);
                    });
                    DrawButton({ rr.right - 66.0f, rr.top + 5.0f, rr.right, rr.top + 31.0f }, L"Folder...", false, false, [this]() {
                        std::wstring p = StudioState::ShowOpenDialog(m_hwnd, true);
                        if (!p.empty()) TriggerApplyTarget(L"both", p);
                    });
                }, nullptr, 0.0f, 160.0f },
            { L"\uE895", L"Mirror Lock Screen", L"Sync Desktop with Lock Screen", L"", L"", false, false,
                [this](D2D1_RECT_F rr) {
                    DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, m_state.config.desktopExtra.syncWithLock, [this](bool on) {
                        m_state.config.desktopExtra.syncWithLock = on;
                        if (on) m_state.config.desktop.enabled = true;
                        QueueSave(true);
                    });
                }, nullptr, 0.0f, 62.0f }
        };
        if (m_state.desktopPid) {
            quick.push_back({ L"\uE768", L"Live playback controls", L"Pause, resume, or skip to next playlist video", L"", L"", true, false,
                [this](D2D1_RECT_F rr) {
                    DrawButton({ rr.right - 196.0f, rr.top + 5.0f, rr.right - 94.0f, rr.top + 31.0f }, L"Pause / Play", false, false, [this]() {
                        if (HWND h = FindWindowW(Pryslo::kDesktopMsgClass, nullptr)) PostMessageW(h, Pryslo::WM_PRYSLO_PAUSE_TOGGLE, 0, 0);
                        ShowToast(L"Toggled playback.");
                    });
                    DrawButton({ rr.right - 88.0f, rr.top + 5.0f, rr.right, rr.top + 31.0f }, L"Next Video", false, false, [this]() {
                        if (HWND h = FindWindowW(Pryslo::kDesktopMsgClass, nullptr)) PostMessageW(h, Pryslo::WM_PRYSLO_NEXT_TRACK, 0, 0);
                        ShowToast(L"Switched to next video.");
                    });
                } });
        }
        quick.push_back({ L"\uE7B8", L"Setup Packs (.pryslo)", L"Export or import complete Lock + Desktop + Widget themes safely", L"", L"", true, false,
            [this](D2D1_RECT_F rr) {
                DrawButton({ rr.right - 168.0f, rr.top + 5.0f, rr.right - 86.0f, rr.top + 31.0f }, L"Export...", false, false, [this]() {
                    std::wstring p = StudioState::ShowPackDialog(m_hwnd, true);
                    if (!p.empty()) {
                        std::wstring msg;
                        Pryslo::ExportSetupPack(p.c_str(), &msg);
                        ShowToast(msg);
                    }
                });
                DrawButton({ rr.right - 80.0f, rr.top + 5.0f, rr.right, rr.top + 31.0f }, L"Import...", true, false, [this]() {
                    std::wstring p = StudioState::ShowPackDialog(m_hwnd, false);
                    if (!p.empty()) {
                        std::wstring msg;
                        if (Pryslo::ImportSetupPack(p.c_str(), &msg)) {
                            m_state.Refresh(true);
                            SyncTrimFieldsFromConfig();
                            SyncPreviews();
                        }
                        ShowToast(msg);
                        Invalidate();
                    }
                });
            }, nullptr, 0.0f, 176.0f });
        y += DrawRowsGrid(x, y, w, quick);

        if (!m_state.library.empty()) {
            y += 10.0f;
            DrawTxt(L"Your Videos", m_fSec.Get(), { x + 4.0f, y, x + 200.0f, y + 24.0f }, C(0xFFFFFF, 0.9f));
            D2D1_RECT_F allLnk{ x + w - 120.0f, y, x + w, y + 24.0f };
            AddHit(allLnk, [this]() { m_tab = TabId::Library; m_scrollY = 0.0f; SyncPreviews(); Invalidate(); });
            DrawTxt(L"View all ->", m_fSub.Get(), allLnk, C(0x5AB0FF), DWRITE_TEXT_ALIGNMENT_TRAILING);
            y += 28.0f;
            y = RenderLibraryGrid(x, y, w, 4);
        }
        return y;
    }

    float RenderCustomizePage(float x, float y, float w)
    {
        bool isDesk = (m_customTarget == 1);
        auto& s = isDesk ? m_state.config.desktop : m_state.config.lock;
        std::wstring src = isDesk ? m_state.desktopPreviewPath : m_state.lockPreviewPath;

        D2D1_RECT_F br{ x, y, x + w, y + 98.0f };
        FillRR(br, 6.0f, C(0xFFFFFF, 0.048f));
        StrokeRR(br, 6.0f, C(0xFFFFFF, 0.072f));
        DrawSurfaceThumbnail(3, { x + 12.0f, y + 10.0f, x + 156.0f, y + 88.0f },
            src, s.stretch, s.playbackSpeed, s.dimOpacity, !isDesk);
        DrawTxt(isDesk ? L"Desktop Appearance" : L"Lock Screen Appearance", m_fSec.Get(), { x + 170.0f, y + 22.0f, x + w - 14.0f, y + 44.0f }, C(0xFFFFFF));
        DrawTxt(src.empty() ? L"No wallpaper selected — choose one on Wallpapers to preview live." : (L"Previewing: " + Pryslo::GetSourceDisplayName(src)),
            m_fSub.Get(), { x + 170.0f, y + 46.0f, x + w - 14.0f, y + 66.0f }, C(0xFFFFFF, 0.56f));
        y += 110.0f;

        auto rows = BuildCustomizeRows(isDesk);
        std::vector<RowSpec> vis(rows.begin(), rows.begin() + 4);
        std::vector<RowSpec> perf(rows.begin() + 4, isDesk ? rows.begin() + 12 : rows.begin() + 8);
        DrawTxt(L"Visuals & Audio", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, vis) + 10.0f;
        DrawTxt(L"Performance & Playback", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, perf) + 10.0f;
        if (isDesk && rows.size() > 12) {
            std::vector<RowSpec> fx(rows.begin() + 12, rows.end());
            DrawTxt(L"Desktop Effects & Widgets", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
            y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, fx);
        } else if (!isDesk && rows.size() > 8) {
            std::vector<RowSpec> ls(rows.begin() + 8, rows.end());
            DrawTxt(L"Lock Screen Studio", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
            y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, ls);
        }
        return y;
    }

    float RenderLibraryGrid(float x, float y, float w, size_t maxItems)
    {
        std::vector<LibraryItem> items;
        std::wstring q = m_libFilter;
        std::transform(q.begin(), q.end(), q.begin(), ::towlower);
        for (auto const& it : m_state.library) {
            if (!q.empty() && maxItems == 0) {
                std::wstring nm = it.name + L" " + it.badge + L" " + it.subtitle;
                std::transform(nm.begin(), nm.end(), nm.begin(), ::towlower);
                if (nm.find(q) == std::wstring::npos) continue;
            }
            items.push_back(it);
            if (maxItems > 0 && items.size() >= maxItems) break;
        }
        if (items.empty()) {
            DrawTxt(L"No wallpapers match your filter.", m_fSub.Get(), { x + 4.0f, y, x + w, y + 26.0f }, C(0xFFFFFF, 0.56f));
            return y + 32.0f;
        }
        int cols = std::max(1, static_cast<int>((w + 8.0f) / 225.0f));
        float gap = 8.0f;
        float cw = (w - gap * (cols - 1)) / static_cast<float>(cols);
        float th = cw * 9.0f / 16.0f;
        float ch = th + 66.0f;
        for (size_t i = 0; i < items.size(); ++i) {
            int col = static_cast<int>(i % cols);
            int row = static_cast<int>(i / cols);
            float cx = x + col * (cw + gap);
            float cy = y + row * (ch + gap);
            FillRR({ cx, cy, cx + cw, cy + ch }, 6.0f, C(0xFFFFFF, 0.048f));
            StrokeRR({ cx, cy, cx + cw, cy + ch }, 6.0f, C(0xFFFFFF, 0.072f));

            D2D1_RECT_F tr{ cx + 1.0f, cy + 1.0f, cx + cw - 1.0f, cy + th };
            FillRR(tr, 4.0f, C(0x09090B));
            if (ID2D1Bitmap1* tb = m_thumbs.Get(items[i].path)) {
                m_d2dCtx->PushAxisAlignedClip(tr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                m_d2dCtx->DrawBitmap(tb, tr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                m_d2dCtx->PopAxisAlignedClip();
            }
            if (!items[i].badge.empty()) {
                float bwBadge = static_cast<float>(items[i].badge.size()) * 6.4f + 16.0f;
                D2D1_RECT_F brBadge{ tr.left + 7.0f, tr.top + 7.0f, tr.left + 7.0f + bwBadge, tr.top + 25.0f };
                FillRR(brBadge, 9.0f, C(0x0D1119, 0.80f));
                StrokeRR(brBadge, 9.0f, C(0x52B6FF, 0.45f), 1.0f);
                DrawTxt(items[i].badge, m_fCap.Get(), brBadge, C(0xD8EEFF, 0.96f),
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
            DrawTxt(items[i].name, m_fSub.Get(), { cx + 8.0f, cy + th + 6.0f, cx + cw - 8.0f, cy + th + 24.0f }, C(0xFFFFFF, 0.92f));

            std::wstring p = items[i].path;
            float by = cy + th + 30.0f;
            float bw = (cw - 26.0f) / 3.0f;
            DrawButton({ cx + 8.0f, by, cx + 8.0f + bw, by + 24.0f }, L"Lock", false, false, [this, p]() { TriggerApplyTarget(L"lock", p); });
            DrawButton({ cx + 13.0f + bw, by, cx + 13.0f + bw * 2.0f, by + 24.0f }, L"Desktop", false, false, [this, p]() { TriggerApplyTarget(L"desktop", p); });
            DrawButton({ cx + 18.0f + bw * 2.0f, by, cx + cw - 8.0f, by + 24.0f }, L"Both", true, false, [this, p]() { TriggerApplyTarget(L"both", p); });
        }
        int totalRows = static_cast<int>((items.size() + cols - 1) / cols);
        return y + totalRows * (ch + gap);
    }

    float RenderLibraryPage(float x, float y, float w)
    {
        DrawTextBox({ x, y, x + 240.0f, y + 30.0f }, m_libFilter, L"Filter scenes & videos...", FocusField::LibFilter, true);
        DrawButton({ x + w - 124.0f, y, x + w, y + 30.0f }, L"Import Video...", true, false, [this]() {
            std::wstring p = StudioState::ShowOpenDialog(m_hwnd, false);
            if (!p.empty()) TriggerApplyTarget(L"both", p);
        });
        return RenderLibraryGrid(x, y + 40.0f, w, 0);
    }

    float RenderMonitorsPage(float x, float y, float w)
    {
        if (m_state.monitors.size() > 1) {
            std::vector<RowSpec> spanRow = {
                { L"\uE7F4", L"Span across all monitors", L"Stretch one desktop video seamlessly across all displays", L"Monitors", L"span ultrawide multi monitor", true, false,
                    [this](D2D1_RECT_F rr) {
                        DrawSwitch(rr.right - 42.0f, rr.top + 8.0f, m_state.config.desktopExtra.spanMonitors, [this](bool on) {
                            m_state.config.desktopExtra.spanMonitors = on; QueueSave(true);
                        });
                    } }
            };
            y += DrawRowsGrid(x, y, w, spanRow, true) + 6.0f;
        }
        for (size_t i = 0; i < m_state.monitors.size(); ++i) {
            auto const& m = m_state.monitors[i];
            auto it = m_state.config.desktopExtra.monitorVideos.find(m.device);
            std::wstring mapped = (it != m_state.config.desktopExtra.monitorVideos.end()) ? it->second : L"";
            std::wstring eff = mapped.empty() ? m_state.desktopPreviewPath : mapped;
            D2D1_RECT_F cr{ x, y, x + w, y + 76.0f };
            FillRR(cr, 6.0f, C(0xFFFFFF, 0.048f));
            StrokeRR(cr, 6.0f, C(0xFFFFFF, 0.072f));
            D2D1_RECT_F tr{ x + 12.0f, y + 8.0f, x + 120.0f, y + 68.0f };
            FillRR(tr, 4.0f, C(0x09090B));
            if (ID2D1Bitmap1* tb = m_thumbs.Get(eff)) m_d2dCtx->DrawBitmap(tb, tr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

            wchar_t nm[128]{};
            swprintf_s(nm, L"Display %zu (%ldx%ld)%s", i + 1, m.width, m.height, m.primary ? L" · Primary" : L"");
            DrawTxt(nm, m_fBody.Get(), { x + 132.0f, y + 16.0f, x + w - 210.0f, y + 36.0f }, C(0xFFFFFF));
            DrawTxt(mapped.empty() ? L"Using shared Desktop wallpaper" : (L"Custom: " + Pryslo::GetSourceDisplayName(mapped)),
                m_fSub.Get(), { x + 132.0f, y + 38.0f, x + w - 210.0f, y + 58.0f }, C(0xFFFFFF, 0.56f));
            std::wstring dev = m.device;
            DrawButton({ x + w - 202.0f, y + 24.0f, x + w - 98.0f, y + 52.0f }, L"Assign Video...", true, false, [this, dev]() {
                std::wstring p = StudioState::ShowOpenDialog(m_hwnd, false);
                if (!p.empty()) TriggerApplyTarget(L"monitor", p, dev);
            });
            DrawButton({ x + w - 92.0f, y + 24.0f, x + w - 12.0f, y + 52.0f }, L"Use Shared", false, false, [this, dev]() {
                m_state.config.desktopExtra.monitorVideos.erase(dev); QueueSave(true); ShowToast(L"Reset display to shared.");
            });
            y += 80.0f;
        }
        DrawTxt(L"Per-monitor overrides take precedence over Virtual Desktop assignments.", m_fSub.Get(), { x + 4.0f, y + 2.0f, x + w, y + 22.0f }, C(0xFFFFFF, 0.56f));
        y += 32.0f;
        DrawTxt(L"Windows Virtual Desktops", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f;
        for (auto const& vd : m_state.virtualDesktops) {
            auto it = m_state.config.desktopExtra.virtualDesktopVideos.find(vd.id);
            std::wstring mapped = (it != m_state.config.desktopExtra.virtualDesktopVideos.end()) ? it->second : L"";
            std::wstring eff = mapped.empty() ? m_state.desktopPreviewPath : mapped;
            D2D1_RECT_F cr{ x, y, x + w, y + 76.0f };
            FillRR(cr, 6.0f, C(0xFFFFFF, 0.048f));
            StrokeRR(cr, 6.0f, C(0xFFFFFF, 0.072f));
            D2D1_RECT_F tr{ x + 12.0f, y + 8.0f, x + 120.0f, y + 68.0f };
            FillRR(tr, 4.0f, C(0x09090B));
            if (ID2D1Bitmap1* tb = m_thumbs.Get(eff)) m_d2dCtx->DrawBitmap(tb, tr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            std::wstring title = vd.name + (vd.active ? L"  [Active]" : L"");
            DrawTxt(title, m_fBody.Get(), { x + 132.0f, y + 16.0f, x + w - 210.0f, y + 36.0f }, C(0xFFFFFF));
            DrawTxt(mapped.empty() ? L"Using shared Desktop wallpaper" : (L"Custom: " + Pryslo::GetSourceDisplayName(mapped)),
                m_fSub.Get(), { x + 132.0f, y + 38.0f, x + w - 210.0f, y + 58.0f }, C(0xFFFFFF, 0.56f));
            std::wstring vdid = vd.id;
            DrawButton({ x + w - 202.0f, y + 24.0f, x + w - 98.0f, y + 52.0f }, L"Assign Video...", true, false, [this, vdid]() {
                std::wstring p = StudioState::ShowOpenDialog(m_hwnd, false);
                if (!p.empty()) TriggerApplyTarget(L"vdesktop", p, vdid);
            });
            DrawButton({ x + w - 92.0f, y + 24.0f, x + w - 12.0f, y + 52.0f }, L"Use Shared", false, false, [this, vdid]() {
                m_state.config.desktopExtra.virtualDesktopVideos.erase(vdid); QueueSave(true); ShowToast(L"Reset Virtual Desktop.");
            });
            y += 80.0f;
        }
        return y;
    }

    float RenderPowerPage(float x, float y, float w)
    {
        auto rows = BuildPowerRows();
        std::vector<RowSpec> occ(rows.begin(), rows.begin() + 4);
        std::vector<RowSpec> bat(rows.begin() + 4, rows.begin() + 8);
        std::vector<RowSpec> oled(rows.begin() + 8, rows.end());
        DrawTxt(L"App & window auto-pause", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, occ) + 10.0f;
        DrawTxt(L"Battery & laptop", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, bat) + 10.0f;
        DrawTxt(L"OLED burn-in protection", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, oled);
        return y;
    }

    float RenderSystemPage(float x, float y, float w)
    {
        DrawTxt(L"Windows service & engine", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        y += 28.0f + DrawRowsGrid(x, y + 28.0f, w, BuildSystemRows()) + 12.0f;
        DrawTxt(L"About Pryslo · v1.0.0 MIT", m_fSec.Get(), { x + 4.0f, y, x + w, y + 24.0f }, C(0xFFFFFF, 0.9f));
        std::vector<RowSpec> about = {
            { L"\uE72E", L"Safe Lock Screen integration", L"Targets LockApp.exe via documented XAML Visual Tree diagnostics without touching LogonUI.exe.", L"", L"", true },
            { L"\uE950", L"Pure native C++20 runtime", L"Direct3D 11, Direct2D, DirectComposition, and IMFMediaEngine with zero WebView2 or Chromium overhead.", L"", L"", true },
            { L"\uE8B7", L"Configuration file", L"C:\\ProgramData\\Pryslo\\config.json", L"", L"", true }
        };
        return y + 28.0f + DrawRowsGrid(x, y + 28.0f, w, about, true);
    }

    float RenderLogsPage(float x, float y, float w)
    {
        DrawSeg(x + 260.0f, y, {{L"payload.log",0},{L"desktop.log",1},{L"service.log",2}}, m_activeLog, [this](int v) {
            m_activeLog = v; Invalidate();
        });
        const std::wstring& txt = (m_activeLog == 0) ? m_state.logPayload : (m_activeLog == 1 ? m_state.logDesktop : m_state.logService);
        DrawButton({ x + w - 134.0f, y, x + w - 72.0f, y + 26.0f }, L"Copy", false, false, [this, &txt]() {
            if (OpenClipboard(m_hwnd)) {
                EmptyClipboard();
                HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (txt.size() + 1) * sizeof(wchar_t));
                if (hg) {
                    memcpy(GlobalLock(hg), txt.c_str(), (txt.size() + 1) * sizeof(wchar_t));
                    GlobalUnlock(hg);
                    SetClipboardData(CF_UNICODETEXT, hg);
                }
                CloseClipboard();
                ShowToast(L"Log copied to clipboard.");
            }
        });
        DrawButton({ x + w - 66.0f, y, x + w, y + 26.0f }, L"Refresh", false, false, [this]() {
            m_state.RefreshLogs(); m_pendingScrollBottom = true; ShowToast(L"Logs refreshed."); Invalidate();
        });
        y += 38.0f;
        float textW = std::max(120.0f, w - 24.0f);
        float logH = 430.0f;
        ComPtr<IDWriteTextLayout> logLayout;
        if (m_dwrite && m_fMono && !txt.empty()) {
            m_fMono->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            if (SUCCEEDED(m_dwrite->CreateTextLayout(txt.c_str(), static_cast<UINT32>(txt.size()),
                m_fMono.Get(), textW, 100000.0f, &logLayout)))
            {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(logLayout->GetMetrics(&tm))) {
                    logH = std::max(430.0f, tm.height + 24.0f);
                }
            }
        }
        D2D1_RECT_F lr{ x, y, x + w, y + logH };
        FillRR(lr, 6.0f, C(0x0A0A0C, 0.65f));
        StrokeRR(lr, 6.0f, C(0xFFFFFF, 0.072f));
        if (logLayout) {
            m_br->SetColor(C(0xFFFFFF, 0.82f));
            m_d2dCtx->DrawTextLayout({ lr.left + 12.0f, lr.top + 10.0f }, logLayout.Get(), m_br.Get());
        } else {
            DrawTxt(txt, m_fMono.Get(), { lr.left + 12.0f, lr.top + 10.0f, lr.right - 12.0f, lr.bottom - 10.0f },
                C(0xFFFFFF, 0.82f), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false);
        }
        return y + logH + 12.0f;
    }

    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            g_app = reinterpret_cast<StudioApp*>(cs->lpCreateParams);
            if (g_app) g_app->m_hwnd = hwnd;
        }
        return g_app ? g_app->WndProc(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg) {
        case WM_NCCALCSIZE:
            if (wParam == TRUE && lParam) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                UINT dpi = GetDpiForWindow(hwnd);
                int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                params->rgrc[0].left += fx;
                params->rgrc[0].right -= fx;
                params->rgrc[0].bottom -= fy;
                if (IsZoomed(hwnd)) params->rgrc[0].top += fy;
                return 0;
            }
            break;
        case WM_NCHITTEST: {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            if (!IsZoomed(hwnd)) {
                int b = 6;
                if (pt.y < b && pt.x < b) return HTTOPLEFT;
                if (pt.y < b && pt.x >= rc.right - b) return HTTOPRIGHT;
                if (pt.y >= rc.bottom - b && pt.x < b) return HTBOTTOMLEFT;
                if (pt.y >= rc.bottom - b && pt.x >= rc.right - b) return HTBOTTOMRIGHT;
                if (pt.y < b) return HTTOP;
                if (pt.y >= rc.bottom - b) return HTBOTTOM;
                if (pt.x < b) return HTLEFT;
                if (pt.x >= rc.right - b) return HTRIGHT;
            }
            float dx = pt.x * 96.0f / m_dpi;
            float dy = pt.y * 96.0f / m_dpi;
            if (dy < 36.0f && dx < ClientDipW() - 138.0f) return HTCAPTION;
            return HTCLIENT;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            Render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            ResizeSwapChain(LOWORD(lParam), HIWORD(lParam));
            return 0;
        case WM_ACTIVATE:
            m_winActive = (LOWORD(wParam) != WA_INACTIVE);
            SyncPreviews();
            if (!m_winActive) TrimMemory(true);
            Invalidate();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
            mmi->ptMinTrackSize.x = MulDiv(860, static_cast<int>(dpi), 96);
            mmi->ptMinTrackSize.y = MulDiv(580, static_cast<int>(dpi), 96);
            return 0;
        }
        case WM_DPICHANGED: {
            m_dpi = static_cast<float>(HIWORD(wParam));
            if (m_d2dCtx) m_d2dCtx->SetDpi(m_dpi, m_dpi);
            if (auto* rc = reinterpret_cast<const RECT*>(lParam)) {
                SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
            Invalidate();
            return 0;
        }
        case WM_MOUSEMOVE: {
            float dx = GET_X_LPARAM(lParam) * 96.0f / m_dpi;
            float dy = GET_Y_LPARAM(lParam) * 96.0f / m_dpi;
            UpdatePreviewPointer(dx, dy, (wParam & MK_LBUTTON) != 0);
            if (m_dragHitId != 0) {
                for (auto const& h : m_hits) {
                    if (h.id == m_dragHitId && h.onDrag) { h.onDrag(dx); Invalidate(); break; }
                }
                return 0;
            }
            int nextHover = 0;
            for (int i = static_cast<int>(m_hits.size()) - 1; i >= 0; --i) {
                auto const& r = m_hits[i].rect;
                if (dx >= r.left && dx <= r.right && dy >= r.top && dy <= r.bottom) {
                    nextHover = m_hits[i].id;
                    break;
                }
            }
            if (nextHover != m_hoverHit) { m_hoverHit = nextHover; Invalidate(); }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            float dx = GET_X_LPARAM(lParam) * 96.0f / m_dpi;
            float dy = GET_Y_LPARAM(lParam) * 96.0f / m_dpi;
            UpdatePreviewPointer(dx, dy, true);
            for (int i = static_cast<int>(m_hits.size()) - 1; i >= 0; --i) {
                auto const& h = m_hits[i];
                if (dx >= h.rect.left && dx <= h.rect.right && dy >= h.rect.top && dy <= h.rect.bottom) {
                    if (h.isSlider && h.onDrag) {
                        int dragId = h.id;
                        auto dragFn = h.onDrag;
                        m_dragHitId = dragId;
                        SetCapture(hwnd);
                        dragFn(dx);
                        Invalidate();
                        return 0;
                    }
                    if (h.onClick) {
                        // Copy callback before invoking so modal dialogs (Render -> m_hits.clear()) cannot UAF it
                        auto clickFn = h.onClick;
                        bool hitText = h.isText;
                        if (!hitText && m_focus != FocusField::None) {
                            CommitPendingTextFocus();
                            m_focus = FocusField::None;
                        }
                        clickFn();
                        if (!hitText) m_focus = FocusField::None;
                        Invalidate();
                        return 0;
                    }
                }
            }
            if (m_focus != FocusField::None) {
                CommitPendingTextFocus();
                m_focus = FocusField::None;
                Invalidate();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            float dx = GET_X_LPARAM(lParam) * 96.0f / m_dpi;
            float dy = GET_Y_LPARAM(lParam) * 96.0f / m_dpi;
            UpdatePreviewPointer(dx, dy, false);
            if (m_dragHitId != 0) {
                m_dragHitId = 0;
                ReleaseCapture();
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            m_scrollY = std::clamp(m_scrollY - static_cast<float>(delta) * 0.45f, 0.0f, m_maxScrollY);
            Invalidate();
            return 0;
        }
        case WM_KEYDOWN: {
            if (m_focus != FocusField::None && wParam == VK_DELETE) {
                std::wstring* targetStr = nullptr;
                if (m_focus == FocusField::Search) targetStr = &m_searchQuery;
                else if (m_focus == FocusField::LibFilter) targetStr = &m_libFilter;
                else if (m_focus == FocusField::PauseApps) targetStr = &m_state.config.desktopExtra.pauseApps;
                else if (m_focus == FocusField::TrimStart) targetStr = &m_trimStartStr;
                else if (m_focus == FocusField::TrimEnd) targetStr = &m_trimEndStr;
                if (targetStr && !targetStr->empty()) {
                    targetStr->clear();
                    if (m_focus == FocusField::PauseApps) QueueSave(false);
                    if (m_focus == FocusField::Search) SyncPreviews();
                    Invalidate();
                }
                return 0;
            }
            break;
        }
        case WM_CHAR: {
            if (m_focus == FocusField::None) return 0;
            wchar_t ch = static_cast<wchar_t>(wParam);
            std::wstring* targetStr = nullptr;
            if (m_focus == FocusField::Search) targetStr = &m_searchQuery;
            else if (m_focus == FocusField::LibFilter) targetStr = &m_libFilter;
            else if (m_focus == FocusField::PauseApps) targetStr = &m_state.config.desktopExtra.pauseApps;
            else if (m_focus == FocusField::TrimStart) targetStr = &m_trimStartStr;
            else if (m_focus == FocusField::TrimEnd) targetStr = &m_trimEndStr;
            if (!targetStr) return 0;

            if (ch == 22 /* Ctrl+V paste */) {
                if (OpenClipboard(hwnd)) {
                    if (HANDLE hd = GetClipboardData(CF_UNICODETEXT)) {
                        if (const wchar_t* pTxt = static_cast<const wchar_t*>(GlobalLock(hd))) {
                            for (const wchar_t* q = pTxt; *q; ++q) {
                                if (*q >= 32) targetStr->push_back(*q);
                            }
                            GlobalUnlock(hd);
                        }
                    }
                    CloseClipboard();
                }
            } else if (ch == 1 /* Ctrl+A -> clear quick */) {
                targetStr->clear();
            } else if (ch == L'\b') {
                if (!targetStr->empty()) targetStr->pop_back();
            } else if (ch == L'\r') {
                CommitPendingTextFocus();
                m_focus = FocusField::None;
            } else if (ch == 27) {
                CommitPendingTextFocus();
                m_focus = FocusField::None;
            } else if (ch >= 32) {
                targetStr->push_back(ch);
            }
            if (m_focus == FocusField::PauseApps) QueueSave(false);
            if (m_focus == FocusField::Search) SyncPreviews();
            Invalidate();
            return 0;
        }
        case WM_TIMER:
            if (wParam == kTimerPreview) {
                if (!m_winActive || IsIconic(hwnd) || (m_tab != TabId::Wallpapers && m_tab != TabId::Customize)) {
                    return 0;
                }
                bool dirty = m_lockPreview.Tick();
                dirty = m_deskPreview.Tick() || dirty;
                if (dirty) Invalidate();
            } else if (wParam == kTimerSave) {
                KillTimer(hwnd, kTimerSave);
                m_state.SaveAndNotify();
                SyncPreviews();
                Invalidate();
            } else if (wParam == kTimerToast) {
                KillTimer(hwnd, kTimerToast);
                m_toastVisible = false;
                Invalidate();
            } else if (wParam == kTimerTrim) {
                KillTimer(hwnd, kTimerTrim);
                m_didWarmupTrim = true;
                TrimMemory(true);
            } else if (wParam == kTimerStatusRefresh) {
                KillTimer(hwnd, kTimerStatusRefresh);
                m_state.Refresh(false);
                ShowToast(m_state.desktopPid ? L"Desktop engine running." : L"Desktop engine stopped.");
                Invalidate();
            }
            return 0;
        case ThumbnailCache::kMsgThumbReady:
            Invalidate();
            return 0;
        case PreviewProxyCache::kMsgProxyReady:
            SyncPreviews();
            Invalidate();
            return 0;
        case kMsgAsyncDone: {
            auto* outMsg = reinterpret_cast<std::wstring*>(lParam);
            m_state.Refresh(false);
            if (outMsg) {
                if (!outMsg->empty()) ShowToast(*outMsg);
                delete outMsg;
            }
            Invalidate();
            return 0;
        }
        case kMsgApplyDone: {
            auto* outMsg = reinterpret_cast<std::wstring*>(lParam);
            m_state.Refresh(true);
            SyncTrimFieldsFromConfig();
            SyncPreviews();
            if (outMsg) {
                if (!outMsg->empty()) ShowToast(*outMsg);
                delete outMsg;
            }
            Invalidate();
            return 0;
        }
        case WM_DESTROY:
            KillTimer(hwnd, kTimerPreview);
            KillTimer(hwnd, kTimerSave);
            KillTimer(hwnd, kTimerToast);
            KillTimer(hwnd, kTimerTrim);
            KillTimer(hwnd, kTimerStatusRefresh);
            RevokeDragDrop(hwnd);
            m_dropTarget.Reset();
            m_lockPreview.Shutdown();
            m_deskPreview.Shutdown();
            m_proxies.Shutdown();
            m_thumbs.Shutdown();
            ShutdownGraphics();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    float m_dpi = 96.0f;
    int m_pxW = 1140, m_pxH = 760;
    bool m_winActive = true;

    ComPtr<ID3D11Device> m_d3dDev;
    ComPtr<ID3D11DeviceContext> m_d3dCtx;
    ComPtr<IMFDXGIDeviceManager> m_dxgiMgr;
    ComPtr<IDXGISwapChain1> m_swapChain;
    ComPtr<IDCompositionDevice> m_dcomp;
    ComPtr<IDCompositionTarget> m_dcompTarget;
    ComPtr<IDCompositionVisual> m_dcompVisual;
    ComPtr<ID2D1Factory1> m_d2dFactory;
    ComPtr<ID2D1Device> m_d2dDev;
    ComPtr<ID2D1DeviceContext> m_d2dCtx;
    ComPtr<ID2D1Bitmap1> m_targetBmp;
    ComPtr<ID2D1SolidColorBrush> m_br;
    ComPtr<IDWriteFactory> m_dwrite;
    ComPtr<IDWriteInlineObject> m_ellipsisSign;
    ComPtr<ID2D1Bitmap1> m_logoBmp;
    ComPtr<IDWriteTextFormat> m_fTitle, m_fSec, m_fBody, m_fSub, m_fIcon, m_fCap, m_fMono, m_fClock;
    ComPtr<StudioDropTarget> m_dropTarget;

    PrysloUi::StudioState m_state;
    PrysloUi::VideoPreviewPlayer m_lockPreview;
    PrysloUi::VideoPreviewPlayer m_deskPreview;
    PrysloUi::PreviewProxyCache m_proxies;
    PrysloUi::ThumbnailCache m_thumbs;
    std::vector<PreviewZone> m_previewZones;

    TabId m_tab = TabId::Wallpapers;
    int m_customTarget = 0;
    int m_activeLog = 0;
    float m_scrollY = 0.0f;
    float m_maxScrollY = 0.0f;
    FocusField m_focus = FocusField::None;
    std::wstring m_searchQuery;
    std::wstring m_libFilter;
    std::wstring m_trimStartStr = L"0.0";
    std::wstring m_trimEndStr = L"0.0";

    bool m_toastVisible = false;
    bool m_didWarmupTrim = false;
    bool m_pendingScrollBottom = false;
    std::wstring m_toastText;
    bool m_dragActive = false;
    int m_dragZone = 1;

    std::vector<HitZone> m_hits;
    int m_nextHitId = 1;
    int m_hoverHit = 0;
    int m_dragHitId = 0;
};

HRESULT STDMETHODCALLTYPE StudioDropTarget::DragEnter(IDataObject*, DWORD, POINTL pt, DWORD* pdwEffect) {
    if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
    if (m_app) m_app->OnDragOverPt(pt, true);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE StudioDropTarget::DragOver(DWORD, POINTL pt, DWORD* pdwEffect) {
    if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
    if (m_app) m_app->OnDragOverPt(pt, true);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE StudioDropTarget::DragLeave() {
    if (m_app) m_app->OnDragOverPt({}, false);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE StudioDropTarget::Drop(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) {
    if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
    std::wstring path;
    if (ExtractDropPath(pDataObj, path) && m_app) {
        m_app->OnDragOverPt(pt, true, path);
    } else if (m_app) {
        m_app->OnDragOverPt(pt, false);
    }
    return S_OK;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);
    MFStartup(MF_VERSION);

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

    StudioApp app;
    int rc = app.Init(hInst) ? app.Run() : 1;

    MFShutdown();
    OleUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return rc;
}
