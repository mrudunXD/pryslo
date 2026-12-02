#include "VisualTreeWatcher.h"
#include "../common/Config.h"
#include "../common/VideoPicker.h"

#include <shcore.h>
#include <shlwapi.h>
#include <windows.ui.xaml.media.dxinterop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.Power.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.ApplicationModel.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwchar>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "shlwapi.lib")

using namespace winrt;
using winrt::Windows::Foundation::Rect;
using winrt::Windows::Foundation::Uri;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::Media::Core;
using namespace winrt::Windows::Media::Playback;
using namespace winrt::Windows::Storage::Streams;
using namespace winrt::Windows::System::Power;
using namespace winrt::Windows::UI;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Xaml::Media;
using namespace winrt::Windows::UI::Xaml::Media::Animation;
using Microsoft::WRL::ComPtr;

namespace Pryslo {

static void PayloadLog(const wchar_t* msg)
{
    LogToFile(kPayloadLogPath, L"Payload", msg);
}

static Stretch ParseStretch(const std::wstring& s)
{
    if (s == L"fit") return Stretch::Uniform;
    if (s == L"stretch") return Stretch::Fill;
    return Stretch::UniformToFill;
}

static void FadeVisualIn(
    const FrameworkElement& visualPlayer,
    const std::vector<Image>& bgImages,
    const std::wstring& stretchMode)
{
    if (!visualPlayer) return;
    DoubleAnimation fadeAnim;
    fadeAnim.From(0.0);
    fadeAnim.To(1.0);
    fadeAnim.Duration(DurationHelper::FromTimeSpan(std::chrono::milliseconds(280)));

    CubicEase ease;
    ease.EasingMode(EasingMode::EaseOut);
    fadeAnim.EasingFunction(ease);

    Storyboard sb;
    Storyboard::SetTarget(fadeAnim, visualPlayer);
    Storyboard::SetTargetProperty(fadeAnim, L"Opacity");
    sb.Children().Append(fadeAnim);
    if (stretchMode == L"fit") {
        sb.Completed([bgImages](auto const&, auto const&) {
            for (auto const& img : bgImages) {
                if (img) {
                    img.Visibility(Visibility::Collapsed);
                    img.Opacity(0.0);
                }
            }
        });
    }
    sb.Begin();
}

static MediaSource TryOpenStreamSource(const std::wstring& filePath)
{
    if (filePath.empty()) return nullptr;
    ComPtr<IStream> fileStream;
    if (SUCCEEDED(SHCreateStreamOnFileEx(filePath.c_str(), STGM_READ | STGM_SHARE_DENY_NONE,
        FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &fileStream)))
    {
        com_ptr<::IInspectable> rasAbi;
        if (SUCCEEDED(CreateRandomAccessStreamOverStream(fileStream.Get(), BSOS_DEFAULT,
            winrt::guid_of<IRandomAccessStream>(), rasAbi.put_void())))
        {
            if (auto ras = rasAbi.try_as<IRandomAccessStream>()) {
                return MediaSource::CreateFromStream(ras, GetMimeTypeForVideo(filePath));
            }
        }
    }
    return nullptr;
}

VisualTreeWatcher::VisualTreeWatcher(winrt::com_ptr<IUnknown> site)
{
    m_xamlDiagnostics = site.as<IXamlDiagnostics>();
    m_visualTreeService = m_xamlDiagnostics.as<IVisualTreeService3>();
    m_xamlDiagnostics->QueryInterface(IID_IXamlDiagnosticsTestHooks, m_testHooks.put_void());

    m_cfg = LoadConfig();
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(kConfigPath, GetFileExInfoStandard, &fad)) {
        m_lastConfigTime = fad.ftLastWriteTime;
    }

    if (!m_cfg.lock.enabled) {
        PayloadLog(L"Lock screen live wallpaper disabled in config.json.");
    }

    HRESULT hr = m_visualTreeService->AdviseVisualTreeChange(this);
    if (FAILED(hr)) {
        wchar_t buf[128]{};
        swprintf_s(buf, L"AdviseVisualTreeChange failed: 0x%08X", hr);
        PayloadLog(buf);
    } else {
        PayloadLog(L"AdviseVisualTreeChange succeeded.");
    }

    // Also schedule a fallback visual-tree scan on UI thread in case AdviseVisualTreeChange missed deferred elements
    try {
        if (auto cw = CoreWindow::GetForCurrentThread()) {
            HookAppLifecycle(cw.Dispatcher());
            ScheduleTreeScan(cw.Dispatcher());
        } else if (auto app = Application::Current()) {
            // CoreWindow may not be current on MTA callback thread; first visual element will hook lifecycle & scan
        }
    } catch (...) {}
}

VisualTreeWatcher::~VisualTreeWatcher()
{
    UnadviseVisualTreeChange();
    ClearInjectedLayers();
}

void VisualTreeWatcher::UnadviseVisualTreeChange()
{
    if (m_trimTimer) {
        try { m_trimTimer.Stop(); } catch (...) {}
        m_trimTimer = nullptr;
    }
    if (m_treeScanTimer) {
        try { m_treeScanTimer.Stop(); } catch (...) {}
        m_treeScanTimer = nullptr;
    }
    if (m_retryTimer) {
        try { m_retryTimer.Stop(); } catch (...) {}
        m_retryTimer = nullptr;
    }
    if (m_visualTreeService) {
        m_visualTreeService->UnadviseVisualTreeChange(this);
    }
    if (m_lifecycleHooked) {
        try {
            if (auto app = Application::Current()) {
                if (m_suspendingToken) { app.Suspending(m_suspendingToken); m_suspendingToken = {}; }
                if (m_resumingToken) { app.Resuming(m_resumingToken); m_resumingToken = {}; }
            }
            if (m_coreWindow && m_visChangedToken) {
                m_coreWindow.VisibilityChanged(m_visChangedToken);
                m_visChangedToken = {};
            }
            if (m_energyToken) {
                PowerManager::EnergySaverStatusChanged(m_energyToken);
                m_energyToken = {};
            }
        } catch (...) {}
        m_coreWindow = nullptr;
        m_lifecycleHooked = false;
    }
}

void VisualTreeWatcher::ClearInjectedLayers()
{
    if (m_studioOverlay) {
        m_studioOverlay->Shutdown();
        m_studioOverlay.reset();
    }
    if (m_studioVisual) {
        try {
            if (auto parent = VisualTreeHelper::GetParent(m_studioVisual).try_as<Panel>()) {
                uint32_t idx = 0;
                if (parent.Children().IndexOf(m_studioVisual, idx)) {
                    parent.Children().RemoveAt(idx);
                }
            }
        } catch (...) {}
        m_studioVisual = nullptr;
    }

    for (auto& fs : m_frameServers) {
        if (fs) {
            fs->stopped.store(true);
            fs->paused.store(true);
            if (fs->scaleToken.value != 0) {
                try {
                    if (auto p = fs->panel.get()) p.CompositionScaleChanged(fs->scaleToken);
                } catch (...) {}
                fs->scaleToken = {};
            }
        }
    }
    for (auto& ss : m_sceneSurfaces) {
        if (ss) {
            ss->stop.store(true);
            ss->paused.store(false);
            if (ss->wakeEvent) SetEvent(ss->wakeEvent);
            if (ss->scaleToken.value != 0) {
                try {
                    if (auto p = ss->panel.get()) p.CompositionScaleChanged(ss->scaleToken);
                } catch (...) {}
                ss->scaleToken = {};
            }
        }
    }
    m_sceneSurfaces.clear();
    for (auto& mp : m_mediaPlayers) {
        if (mp) {
            try {
                mp.Pause();
                mp.Close();
            } catch (...) {}
        }
    }
    m_mediaPlayers.clear();
    m_frameServers.clear();

    for (auto const& vis : m_playerVisuals) {
        if (!vis) continue;
        try {
            if (auto parent = VisualTreeHelper::GetParent(vis).try_as<Panel>()) {
                uint32_t idx = 0;
                if (parent.Children().IndexOf(vis, idx)) {
                    parent.Children().RemoveAt(idx);
                }
            }
        } catch (...) {}
    }
    m_playerVisuals.clear();

    for (auto const& dim : m_dimLayers) {
        if (!dim) continue;
        try {
            if (auto parent = VisualTreeHelper::GetParent(dim).try_as<Panel>()) {
                uint32_t idx = 0;
                if (parent.Children().IndexOf(dim, idx)) {
                    parent.Children().RemoveAt(idx);
                }
            }
        } catch (...) {}
    }
    m_dimLayers.clear();

    for (auto const& img : m_bgImages) {
        if (img) {
            try {
                img.Visibility(Visibility::Visible);
                img.Opacity(1.0);
            } catch (...) {}
        }
    }
    m_bgImages.clear();
    m_activeMode = ActiveLockMode::None;
}

void VisualTreeWatcher::ReleaseDiagnosticsReference(InstanceHandle handle)
{
    if (m_testHooks) {
        m_testHooks->UnregisterInstance(handle);
    }
}

HRESULT STDMETHODCALLTYPE VisualTreeWatcher::OnVisualTreeChange(
    ParentChildRelation /*relation*/,
    VisualElement element,
    VisualMutationType mutationType)
{
    if (mutationType != VisualMutationType::Add || !element.Type || !element.Name) {
        return S_OK;
    }

    if (std::wcscmp(element.Type, L"Windows.UI.Xaml.Controls.Image") == 0 &&
        (std::wcsstr(element.Name, L"BackgroundImage") != nullptr ||
         std::wcsstr(element.Name, L"PortraitImage") != nullptr))
    {
        try {
            if (auto img = FromHandle<Image>(element.Handle)) {
                QueueInjectForImage(img);
            }
            ReleaseDiagnosticsReference(element.Handle);
        } catch (...) {}
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE VisualTreeWatcher::OnElementStateChanged(
    InstanceHandle /*element*/,
    VisualElementState /*elementState*/,
    LPCWSTR /*context*/)
{
    return S_OK;
}

void VisualTreeWatcher::QueueInjectForImage(const Image& targetImage)
{
    targetImage.Dispatcher().RunAsync(
        CoreDispatcherPriority::High,
        [weakSelf = get_weak(), targetImage]() {
            if (auto self = weakSelf.get()) {
                self->HookAppLifecycle(targetImage.Dispatcher());
                if (auto parentPanel = VisualTreeHelper::GetParent(targetImage).try_as<Panel>()) {
                    self->RegisterCandidateHost(parentPanel, targetImage);
                }
                self->InjectIntoPanel(targetImage);
                if (self->m_playerVisuals.empty() && self->m_cfg.lock.enabled) {
                    self->ScheduleTreeScan(targetImage.Dispatcher());
                }
            }
        });
}

MediaSource VisualTreeWatcher::CreateSourceFromSettings(const PrysloConfig& cfg, FILETIME* outStamp, bool advancePlaylist)
{
    // 1. Folder playlist mode: try up to 5 candidates cleanly; fall back to staged single video if inaccessible
    if (cfg.lock.sourceMode == L"folder" && !cfg.lock.folderPath.empty()) {
        auto files = EnumerateFolderVideos(cfg.lock.folderPath);
        size_t tries = std::min<size_t>(files.size(), 5);
        for (size_t t = 0; t < tries; ++t) {
            std::wstring picked = PickPlaylistVideo(cfg.lock, m_playlistIdx, advancePlaylist || t > 0);
            if (picked.empty()) break;
            if (auto src = TryOpenStreamSource(picked)) {
                wchar_t msg[512]{};
                swprintf_s(msg, L"Loaded folder playlist item: '%s'", picked.c_str());
                PayloadLog(msg);
                return src;
            }
        }
        if (!files.empty()) {
            PayloadLog(L"Folder playlist files inaccessible from LockApp AppContainer; falling back to staged lock video.");
        }
    }

    // 2. Compare timestamps between LocalState\lock_wallpaper.mp4 and ProgramData\Pryslo\lock_wallpaper.mp4
    std::wstring localMp4;
    WIN32_FILE_ATTRIBUTE_DATA localFad{};
    bool hasLocal = false;
    try {
        auto localFolder = winrt::Windows::Storage::ApplicationData::Current().LocalFolder();
        localMp4 = std::wstring(localFolder.Path().c_str()) + L"\\lock_wallpaper.mp4";
        hasLocal = (GetFileAttributesExW(localMp4.c_str(), GetFileExInfoStandard, &localFad) != FALSE);
    } catch (...) {}

    std::wstring cfgPath = cfg.lock.videoPath.empty() ? kLockVideoPath : cfg.lock.videoPath;
    if (IsSceneUri(cfgPath)) cfgPath = kLockVideoPath;
    WIN32_FILE_ATTRIBUTE_DATA cfgFad{};
    bool hasCfgFile = (GetFileAttributesExW(cfgPath.c_str(), GetFileExInfoStandard, &cfgFad) != FALSE);

    bool preferLocal = hasLocal && (!hasCfgFile || CompareFileTime(&localFad.ftLastWriteTime, &cfgFad.ftLastWriteTime) >= 0);

    if (preferLocal) {
        if (outStamp) *outStamp = localFad.ftLastWriteTime;
        return MediaSource::CreateFromUri(Uri(kLockAppUri));
    }

    if (hasCfgFile) {
        if (auto src = TryOpenStreamSource(cfgPath)) {
            if (outStamp) *outStamp = cfgFad.ftLastWriteTime;
            return src;
        }
    }

    if (hasLocal) {
        if (outStamp) *outStamp = localFad.ftLastWriteTime;
        return MediaSource::CreateFromUri(Uri(kLockAppUri));
    }

    WIN32_FILE_ATTRIBUTE_DATA fallbackFad{};
    if (GetFileAttributesExW(kLockVideoPath, GetFileExInfoStandard, &fallbackFad)) {
        if (auto src = TryOpenStreamSource(kLockVideoPath)) {
            if (outStamp) *outStamp = fallbackFad.ftLastWriteTime;
            return src;
        }
        return MediaSource::CreateFromUri(Uri(kLockFileUri));
    }

    return nullptr;
}

static bool CreateCompositionSwapChainForPanel(
    const SwapChainPanel& panel,
    uint32_t panelW,
    uint32_t panelH,
    ComPtr<ID3D11Device>& outDev,
    ComPtr<ID3D11DeviceContext>& outCtx,
    ComPtr<IDXGISwapChain1>& outSwapChain,
    ComPtr<IDXGISwapChain2>& outSwapChain2,
    uint32_t& outW,
    uint32_t& outH,
    float& outSx,
    float& outSy)
{
    float sx = panel.CompositionScaleX();
    float sy = panel.CompositionScaleY();
    if (sx < 0.25f) sx = 1.0f;
    if (sy < 0.25f) sy = 1.0f;

    uint32_t w = static_cast<uint32_t>(std::lround((panelW > 0 ? panelW : 1920) * sx));
    uint32_t h = static_cast<uint32_t>(std::lround((panelH > 0 ? panelH : 1080) * sy));
    if (w < 64) w = 1920;
    if (h < 64) h = 1080;

    D3D_FEATURE_LEVEL flOut{};
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
    };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &outDev, &flOut, &outCtx);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &outDev, &flOut, &outCtx);
        if (SUCCEEDED(hr)) {
            PayloadLog(L"Using WARP fallback D3D11 device for LockApp SwapChain.");
        }
    }
    if (FAILED(hr) || !outDev) {
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(outDev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(outDev.As(&dxgiDev))) return false;
    if (FAILED(dxgiDev->GetAdapter(&adapter))) return false;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = w;
    desc.Height = h;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    if (FAILED(factory->CreateSwapChainForComposition(outDev.Get(), &desc, nullptr, &outSwapChain))) {
        return false;
    }

    auto nativePanel = panel.try_as<ISwapChainPanelNative>();
    if (!nativePanel || FAILED(nativePanel->SetSwapChain(outSwapChain.Get()))) {
        return false;
    }

    outSwapChain.As(&outSwapChain2);
    outW = w;
    outH = h;
    outSx = sx;
    outSy = sy;
    return true;
}

bool VisualTreeWatcher::AttachInteractiveSceneSwapChain(
    const SwapChainPanel& panel,
    const FrameworkElement& visualPlayer,
    SceneId sceneId,
    float speed,
    int targetFps,
    uint32_t panelW,
    uint32_t panelH)
{
    auto surf = std::make_shared<LockSceneSurface>();
    uint32_t w = 1920, h = 1080;
    if (!CreateCompositionSwapChainForPanel(panel, panelW, panelH,
        surf->d3dDevice, surf->d3dContext, surf->swapChain, surf->swapChain2,
        w, h, surf->scaleX, surf->scaleY))
    {
        return false;
    }

    surf->renderer = std::make_unique<InteractiveSceneRenderer>();
    if (!surf->renderer->Initialize(surf->d3dDevice.Get(), surf->d3dContext.Get())) {
        return false;
    }
    surf->sceneId.store(static_cast<int>(sceneId));
    surf->speed.store(speed);
    surf->renderer->SetScene(sceneId);
    surf->renderer->SetSpeed(speed);
    surf->width.store(w);
    surf->height.store(h);
    surf->targetFps.store(targetFps);
    surf->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto applyMatrix = [weakSurf = std::weak_ptr<LockSceneSurface>(surf)]() {
        auto s = weakSurf.lock();
        if (!s || !s->swapChain2) return;
        DXGI_MATRIX_3X2_F m{};
        m._11 = 1.0f / (s->scaleX > 0.25f ? s->scaleX : 1.0f);
        m._22 = 1.0f / (s->scaleY > 0.25f ? s->scaleY : 1.0f);
        s->swapChain2->SetMatrixTransform(&m);
    };
    applyMatrix();

    surf->panel = winrt::make_weak(panel);
    surf->scaleToken = panel.CompositionScaleChanged([weakSurf = std::weak_ptr<LockSceneSurface>(surf), applyMatrix](SwapChainPanel const& p, auto const&) {
        auto s = weakSurf.lock();
        if (!s) return;
        std::lock_guard<std::mutex> lock(s->renderMutex);
        if (s->stop.load()) return;
        s->scaleX = p.CompositionScaleX() > 0.25f ? p.CompositionScaleX() : 1.0f;
        s->scaleY = p.CompositionScaleY() > 0.25f ? p.CompositionScaleY() : 1.0f;
        applyMatrix();
    });

    auto dispatcher = panel.Dispatcher();
    auto weakSelf = get_weak();
    auto weakVis = winrt::make_weak(visualPlayer);

    surf->renderThread = std::thread([surf, dispatcher, weakSelf, weakVis]() {
        HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!hTimer) {
            hTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }

        int consecutiveErrors = 0;
        while (!surf->stop.load()) {
            if (surf->paused.load() || surf->deviceLost.load()) {
                if (surf->wakeEvent) {
                    WaitForSingleObject(surf->wakeEvent, 500);
                } else {
                    Sleep(50);
                }
                continue;
            }

            bool occluded = false;
            bool needRecovery = false;
            {
                std::lock_guard<std::mutex> lock(surf->renderMutex);
                if (surf->stop.load()) break;

                SceneId sid = static_cast<SceneId>(surf->sceneId.load());
                if (sid != surf->renderer->CurrentScene()) {
                    surf->renderer->SetScene(sid);
                }
                surf->renderer->SetSpeed(surf->speed.load());

                float curX = 0.5f, curY = 0.5f;
                bool curActive = false;
                bool leftDown = false;
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    float sw = static_cast<float>(std::max(1, GetSystemMetrics(SM_CXSCREEN)));
                    float sh = static_cast<float>(std::max(1, GetSystemMetrics(SM_CYSCREEN)));
                    curX = std::clamp(pt.x / sw, 0.0f, 1.0f);
                    curY = std::clamp(pt.y / sh, 0.0f, 1.0f);
                    curActive = true;
                    leftDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                }

                ComPtr<ID3D11Texture2D> backBuf;
                HRESULT hrBuf = surf->swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf));
                if (SUCCEEDED(hrBuf) && backBuf) {
                    surf->renderer->UpdateAndRender(
                        backBuf.Get(),
                        surf->width.load(),
                        surf->height.load(),
                        curX, curY, curActive, leftDown);
                    HRESULT hrPres = surf->swapChain->Present(1, 0);
                    if (hrPres == DXGI_STATUS_OCCLUDED) {
                        occluded = true;
                    } else if (hrPres == DXGI_ERROR_DEVICE_REMOVED || hrPres == DXGI_ERROR_DEVICE_RESET) {
                        needRecovery = true;
                    } else if (SUCCEEDED(hrPres)) {
                        consecutiveErrors = 0;
                        if (!surf->firstFramePresented.exchange(true)) {
                            try {
                                dispatcher.RunAsync(CoreDispatcherPriority::High, [weakVis]() {
                                    if (auto vis = weakVis.get()) {
                                        vis.Opacity(1.0);
                                    }
                                });
                            } catch (...) {}
                        }
                    } else if (++consecutiveErrors >= 5) {
                        needRecovery = true;
                    }
                } else if (hrBuf == DXGI_ERROR_DEVICE_REMOVED || hrBuf == DXGI_ERROR_DEVICE_RESET || ++consecutiveErrors >= 5) {
                    needRecovery = true;
                }
            }

            if (needRecovery) {
                surf->deviceLost.store(true);
                PayloadLog(L"Interactive lock scene hit DXGI device loss -> triggering recovery.");
                try {
                    dispatcher.RunAsync(CoreDispatcherPriority::High, [weakSelf, weakVis]() {
                        if (auto vis = weakVis.get()) vis.Opacity(0.0);
                        if (auto self = weakSelf.get()) self->ReinjectAll(L"SceneDeviceLost");
                    });
                } catch (...) {}
                break;
            }

            if (occluded) {
                Sleep(250);
                continue;
            }

            int fps = surf->targetFps.load();
            if (fps <= 0) fps = 60;
            DWORD intervalMs = static_cast<DWORD>(std::clamp(1000 / fps, 8, 66));
            if (hTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(intervalMs) * 10000LL;
                SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE);
                HANDLE waits[2] = { hTimer, surf->wakeEvent };
                WaitForMultipleObjects(surf->wakeEvent ? 2 : 1, waits, FALSE, intervalMs + 5);
            } else {
                Sleep(intervalMs);
            }
        }

        if (hTimer) CloseHandle(hTimer);
    });

    m_sceneSurfaces.push_back(surf);
    return true;
}

bool VisualTreeWatcher::AttachFrameServerSwapChain(
    const SwapChainPanel& panel,
    const FrameworkElement& visualPlayer,
    const std::vector<Image>& bgImages,
    const MediaPlayer& mp,
    int targetFps,
    const std::wstring& stretch,
    uint32_t panelW,
    uint32_t panelH)
{
    auto fs = std::make_shared<FrameServerSurface>();
    ComPtr<ID3D11DeviceContext> unusedCtx;
    uint32_t w = 1920, h = 1080;
    if (!CreateCompositionSwapChainForPanel(panel, panelW, panelH,
        fs->d3dDevice, unusedCtx, fs->swapChain, fs->swapChain2,
        w, h, fs->scaleX, fs->scaleY))
    {
        return false;
    }

    fs->width.store(w);
    fs->height.store(h);
    fs->stretch = stretch;
    fs->targetFps.store(targetFps);

    auto applyMatrix = [weakFs = std::weak_ptr<FrameServerSurface>(fs)]() {
        auto f = weakFs.lock();
        if (!f || !f->swapChain2) return;
        DXGI_MATRIX_3X2_F m{};
        m._11 = 1.0f / (f->scaleX > 0.25f ? f->scaleX : 1.0f);
        m._22 = 1.0f / (f->scaleY > 0.25f ? f->scaleY : 1.0f);
        f->swapChain2->SetMatrixTransform(&m);
    };
    applyMatrix();

    fs->panel = winrt::make_weak(panel);
    fs->scaleToken = panel.CompositionScaleChanged([weakFs = std::weak_ptr<FrameServerSurface>(fs), applyMatrix](SwapChainPanel const& p, auto const&) {
        auto f = weakFs.lock();
        if (!f) return;
        std::lock_guard<std::mutex> lock(f->renderMutex);
        if (f->stopped.load()) return;
        f->scaleX = p.CompositionScaleX() > 0.25f ? p.CompositionScaleX() : 1.0f;
        f->scaleY = p.CompositionScaleY() > 0.25f ? p.CompositionScaleY() : 1.0f;
        applyMatrix();
    });

    auto dispatcher = panel.Dispatcher();
    auto weakSelf = get_weak();
    auto weakVis = winrt::make_weak(visualPlayer);

    mp.IsVideoFrameServerEnabled(true);
    mp.VideoFrameAvailable([fs, applyMatrix, dispatcher, weakSelf, weakVis, bgImages, stretch](MediaPlayer const& sender, auto const&) {
        if (fs->stopped.load() || fs->paused.load()) return;

        int fps = fs->targetFps.load();
        if (fps > 0) {
            ULONGLONG now = GetTickCount64();
            ULONGLONG minDelta = static_cast<ULONGLONG>(1000 / fps);
            ULONGLONG prev = fs->lastPresentTick.load();
            if (now - prev < minDelta) {
                return;
            }
            fs->lastPresentTick.store(now);
        }

        std::lock_guard<std::mutex> lock(fs->renderMutex);
        if (fs->stopped.load()) return;

        bool frameOk = false;
        try {
            ComPtr<IDXGISurface> backSurf;
            if (SUCCEEDED(fs->swapChain->GetBuffer(0, IID_PPV_ARGS(&backSurf)))) {
                auto session = sender.PlaybackSession();
                uint32_t vidW = session.NaturalVideoWidth();
                uint32_t vidH = session.NaturalVideoHeight();
                uint32_t curW = fs->width.load();
                uint32_t curH = fs->height.load();
                if (vidW > 0 && vidH > 0 && (vidW != curW || vidH != curH)) {
                    if (SUCCEEDED(fs->swapChain->ResizeBuffers(2, vidW, vidH, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
                        fs->width.store(vidW);
                        fs->height.store(vidH);
                        curW = vidW;
                        curH = vidH;
                        applyMatrix();
                        try {
                            dispatcher.RunAsync(CoreDispatcherPriority::High, [weakPanel = fs->panel, vidW, vidH]() {
                                if (auto p = weakPanel.get()) {
                                    float sx = p.CompositionScaleX();
                                    float sy = p.CompositionScaleY();
                                    if (sx < 0.25f) sx = 1.0f;
                                    if (sy < 0.25f) sy = 1.0f;
                                    p.Width(static_cast<double>(vidW) / sx);
                                    p.Height(static_cast<double>(vidH) / sy);
                                }
                            });
                        } catch (...) {}
                        backSurf.Reset();
                        if (FAILED(fs->swapChain->GetBuffer(0, IID_PPV_ARGS(&backSurf)))) return;
                    }
                }

                com_ptr<::IInspectable> d3dSurfAbi;
                if (SUCCEEDED(CreateDirect3D11SurfaceFromDXGISurface(backSurf.Get(),
                    reinterpret_cast<::IInspectable**>(d3dSurfAbi.put_void()))))
                {
                    if (auto d3dSurf = d3dSurfAbi.try_as<IDirect3DSurface>()) {
                        Rect fullRect{ 0, 0, static_cast<float>(curW), static_cast<float>(curH) };
                        sender.CopyFrameToVideoSurface(d3dSurf, fullRect);
                        HRESULT hrPres = fs->swapChain->Present(0, 0);
                        if (SUCCEEDED(hrPres)) {
                            frameOk = true;
                        }
                    }
                }
            }
        } catch (...) {
            frameOk = false;
        }

        if (frameOk) {
            fs->errorCount.store(0);
            if (!fs->firstFramePresented.exchange(true)) {
                try {
                    dispatcher.RunAsync(CoreDispatcherPriority::High, [weakVis, bgImages, stretch]() {
                        if (auto vis = weakVis.get()) {
                            FadeVisualIn(vis, bgImages, stretch);
                        }
                    });
                } catch (...) {}
            }
        } else if (fs->errorCount.fetch_add(1) + 1 >= 3) {
            fs->stopped.store(true);
            PayloadLog(L"FrameServer failed 3x -> auto-switching to native MediaPlayerElement.");
            try {
                dispatcher.RunAsync(CoreDispatcherPriority::High, [weakSelf, weakVis]() {
                    if (auto vis = weakVis.get()) vis.Opacity(0.0);
                    if (auto self = weakSelf.get()) {
                        self->m_forceNativeVideo = true;
                        self->ReinjectAll(L"FrameServerFallback");
                    }
                });
            } catch (...) {}
        }
    });

    m_frameServers.push_back(fs);
    return true;
}

void VisualTreeWatcher::RegisterCandidateHost(const Panel& panel, const Image& targetImage)
{
    if (!panel || !targetImage) return;

    for (auto const& h : m_watchedHosts) {
        if (auto p = h.panel.get()) {
            if (winrt::get_abi(p) == winrt::get_abi(panel)) {
                return;
            }
        }
    }

    WatchedHost host;
    host.panel = winrt::make_weak(panel);
    host.targetImage = winrt::make_weak(targetImage);
    host.hooksAttached = true;

    auto weakSelf = get_weak();
    auto weakPanel = host.panel;
    auto weakImg = host.targetImage;

    panel.SizeChanged([weakSelf, weakPanel, weakImg](auto const&, SizeChangedEventArgs const& args) {
        auto self = weakSelf.get();
        auto p = weakPanel.get();
        auto img = weakImg.get();
        if (!self || !p || !img) return;

        bool alreadyHasChild = false;
        for (uint32_t i = 0; i < p.Children().Size(); ++i) {
            if (auto fe = p.Children().GetAt(i).try_as<FrameworkElement>()) {
                if (fe.Name() == L"PrysloMediaPlayer") {
                    alreadyHasChild = true;
                    if (auto vb = fe.try_as<Viewbox>()) {
                        if (auto scp = vb.Child().try_as<SwapChainPanel>()) {
                            double nw = args.NewSize().Width;
                            double nh = args.NewSize().Height;
                            if (nw >= 200.0 && nh >= 200.0) {
                                scp.Width(nw);
                                scp.Height(nh);
                            }
                        }
                    }
                    break;
                }
            }
        }

        if (!alreadyHasChild && self->m_cfg.lock.enabled &&
            p.Visibility() == Visibility::Visible &&
            args.NewSize().Width >= 200.0 && args.NewSize().Height >= 200.0)
        {
            self->InjectIntoPanel(img);
        }
    });

    auto layoutToken = std::make_shared<winrt::event_token>();
    *layoutToken = panel.LayoutUpdated([weakSelf, weakPanel, weakImg, layoutToken](auto const&, auto const&) {
        auto self = weakSelf.get();
        auto p = weakPanel.get();
        auto img = weakImg.get();
        if (!self || !p || !img) return;

        if (p.Visibility() == Visibility::Visible &&
            p.ActualWidth() >= 200.0 && p.ActualHeight() >= 200.0)
        {
            if (layoutToken->value != 0) {
                try { p.LayoutUpdated(*layoutToken); } catch (...) {}
                layoutToken->value = 0;
            }
            if (self->m_cfg.lock.enabled) {
                self->InjectIntoPanel(img);
            }
        }
    });

    m_watchedHosts.push_back(std::move(host));
}

static void CollectBackgroundImagesRecursive(
    const DependencyObject& root,
    double winW,
    double winH,
    bool allowFullBleedFallback,
    std::vector<Image>& outNamed,
    std::vector<Image>& outFallback)
{
    if (!root) return;
    if (auto img = root.try_as<Image>()) {
        std::wstring name(img.Name().c_str());
        if (name.find(L"BackgroundImage") != std::wstring::npos ||
            name.find(L"PortraitImage") != std::wstring::npos)
        {
            outNamed.push_back(img);
        } else if (allowFullBleedFallback && winW >= 200.0 && winH >= 200.0) {
            if (img.ActualWidth() >= winW * 0.85 && img.ActualHeight() >= winH * 0.85) {
                outFallback.push_back(img);
            }
        }
    }
    int count = VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < count; ++i) {
        CollectBackgroundImagesRecursive(
            VisualTreeHelper::GetChild(root, i),
            winW, winH, allowFullBleedFallback, outNamed, outFallback);
    }
}

void VisualTreeWatcher::ScanVisualTree(bool allowFallbackFullScreenImage)
{
    if (!m_cfg.lock.enabled) return;
    try {
        auto win = Window::Current();
        if (!win) return;
        auto content = win.Content();
        if (!content) return;

        auto bounds = win.Bounds();
        std::vector<Image> named, fallback;
        CollectBackgroundImagesRecursive(
            content, bounds.Width, bounds.Height, allowFallbackFullScreenImage, named, fallback);

        const auto& targets = !named.empty() ? named : fallback;
        for (auto const& img : targets) {
            if (auto p = VisualTreeHelper::GetParent(img).try_as<Panel>()) {
                RegisterCandidateHost(p, img);
                InjectIntoPanel(img);
            }
        }
    } catch (...) {}
}

void VisualTreeWatcher::ScheduleTreeScan(const CoreDispatcher& dispatcher)
{
    if (m_treeScanTimer || !dispatcher) return;
    try {
        DispatcherTimer timer;
        timer.Interval(std::chrono::milliseconds(300));
        auto weakSelf = get_weak();
        timer.Tick([weakSelf](auto const&, auto const&) {
            auto self = weakSelf.get();
            if (!self) return;
            ++self->m_treeScanCount;
            if (!self->m_playerVisuals.empty() || !self->m_cfg.lock.enabled || self->m_treeScanCount > 10) {
                if (self->m_treeScanTimer) {
                    self->m_treeScanTimer.Stop();
                    self->m_treeScanTimer = nullptr;
                }
                return;
            }
            self->ScanVisualTree(self->m_treeScanCount >= 4);
        });
        timer.Start();
        m_treeScanTimer = timer;
    } catch (...) {}
}

void VisualTreeWatcher::ScheduleMediaRetry(const CoreDispatcher& dispatcher)
{
    if (m_retryTimer || !dispatcher || m_mediaRetryCount >= 2) return;
    ++m_mediaRetryCount;
    try {
        DispatcherTimer timer;
        timer.Interval(std::chrono::milliseconds(600));
        auto weakSelf = get_weak();
        timer.Tick([weakSelf](auto const&, auto const&) {
            if (auto self = weakSelf.get()) {
                if (self->m_retryTimer) {
                    self->m_retryTimer.Stop();
                    self->m_retryTimer = nullptr;
                }
                self->ReinjectAll(L"MediaRetry");
            }
        });
        timer.Start();
        m_retryTimer = timer;
    } catch (...) {}
}

void VisualTreeWatcher::ReinjectAll(const wchar_t* reason)
{
    PayloadLog(reason ? reason : L"Reinjecting LockApp layers.");
    ClearInjectedLayers();
    if (!m_cfg.lock.enabled) return;

    for (auto const& h : m_watchedHosts) {
        if (auto img = h.targetImage.get()) {
            InjectIntoPanel(img);
        }
    }
    if (m_playerVisuals.empty()) {
        ScanVisualTree(true);
    }
}

void VisualTreeWatcher::InjectIntoPanel(const Image& targetImage)
{
    try {
        if (!m_cfg.lock.enabled) return;

        auto parentPanel = VisualTreeHelper::GetParent(targetImage).try_as<Panel>();
        if (!parentPanel) return;

        RegisterCandidateHost(parentPanel, targetImage);

        double pw = parentPanel.ActualWidth();
        double ph = parentPanel.ActualHeight();
        bool pVisible = (parentPanel.Visibility() == Visibility::Visible);

        std::wstring targetName(targetImage.Name().c_str());
        int gRow = Grid::GetRow(targetImage);
        int gCol = Grid::GetColumn(targetImage);
        int gRowSpan = Grid::GetRowSpan(targetImage);
        int gColSpan = Grid::GetColumnSpan(targetImage);

        if (!pVisible || pw < 200.0 || ph < 200.0) {
            return; // Deferred cleanly via SizeChanged / LayoutUpdated on parentPanel
        }

        wchar_t layoutLog[512]{};
        swprintf_s(layoutLog, L"Inspect target='%s' parent='%s' size=%.0fx%.0f vis=%d Grid=(r=%d,c=%d,rs=%d,cs=%d)",
            targetName.c_str(), winrt::get_class_name(parentPanel).c_str(), pw, ph,
            pVisible ? 1 : 0, gRow, gCol, gRowSpan, gColSpan);
        PayloadLog(layoutLog);

        uint32_t insertIndex = 0;
        std::vector<Image> bgImages;
        for (uint32_t i = 0; i < parentPanel.Children().Size(); ++i) {
            auto child = parentPanel.Children().GetAt(i);
            auto fe = child.try_as<FrameworkElement>();
            std::wstring cname = fe ? std::wstring(fe.Name().c_str()) : L"";
            if (cname == L"PrysloMediaPlayer") {
                return;
            }
            if (cname.find(L"BackgroundImage") != std::wstring::npos ||
                cname.find(L"PortraitImage") != std::wstring::npos ||
                (fe && winrt::get_abi(fe) == winrt::get_abi(targetImage)))
            {
                insertIndex = i + 1;
                if (auto img = child.try_as<Image>()) bgImages.push_back(img);
            }
        }

        int effFps = ComputeEffectiveFps(m_cfg);
        auto copyLayoutProps = [&](const FrameworkElement& el) {
            el.Margin(targetImage.Margin());
            Grid::SetRow(el, gRow);
            Grid::SetColumn(el, gCol);
            Grid::SetRowSpan(el, gRowSpan > 0 ? gRowSpan : 1);
            Grid::SetColumnSpan(el, gColSpan > 0 ? gColSpan : 1);
        };

        winrt::Windows::UI::Xaml::Shapes::Rectangle dimOverlay;
        dimOverlay.Name(L"PrysloDimOverlay");
        dimOverlay.Fill(SolidColorBrush(Colors::Black()));
        dimOverlay.Opacity(std::clamp(m_cfg.lock.dimOpacity, 0.0, 0.85));
        dimOverlay.HorizontalAlignment(HorizontalAlignment::Stretch);
        dimOverlay.VerticalAlignment(VerticalAlignment::Stretch);
        dimOverlay.IsHitTestVisible(false);

        const SceneMeta* lockScene = (m_cfg.lock.sourceMode != L"folder") ? FindSceneByUri(m_cfg.lock.videoPath) : nullptr;
        if (lockScene) {
            SwapChainPanel scp;
            scp.Width(pw > 0 ? pw : 1920.0);
            scp.Height(ph > 0 ? ph : 1080.0);

            Viewbox vb;
            vb.Name(L"PrysloMediaPlayer");
            vb.Stretch(Stretch::UniformToFill);
            vb.HorizontalAlignment(HorizontalAlignment::Stretch);
            vb.VerticalAlignment(VerticalAlignment::Stretch);
            vb.IsHitTestVisible(false);
            vb.Opacity(0.0);
            vb.Child(scp);

            if (!AttachInteractiveSceneSwapChain(scp, vb, lockScene->id,
                static_cast<float>(m_cfg.lock.playbackSpeed), effFps,
                static_cast<uint32_t>(pw), static_cast<uint32_t>(ph)))
            {
                PayloadLog(L"AttachInteractiveSceneSwapChain failed.");
                return;
            }

            copyLayoutProps(vb);
            copyLayoutProps(dimOverlay);

            if (insertIndex > parentPanel.Children().Size()) {
                insertIndex = parentPanel.Children().Size();
            }
            parentPanel.Children().InsertAt(insertIndex, vb);
            parentPanel.Children().InsertAt(insertIndex + 1, dimOverlay);

            m_activeMode = ActiveLockMode::Scene;
            m_activeVideoPath = m_cfg.lock.videoPath;
            m_activeSourceMode = m_cfg.lock.sourceMode;
            m_activeFolderPath = m_cfg.lock.folderPath;
            m_activeStretch = m_cfg.lock.stretch;
            m_activeTrimStart = m_cfg.lock.trimStartSec;
            m_activeTrimEnd = m_cfg.lock.trimEndSec;

            m_playerVisuals.push_back(vb);
            m_dimLayers.push_back(dimOverlay);
            for (auto const& img : bgImages) m_bgImages.push_back(img);

            HookAppLifecycle(vb.Dispatcher());
            ApplyLockScreenStudioLayout();
            UpdatePlaybackState(L"SceneInjected");

            wchar_t msg[256]{};
            swprintf_s(msg, L"Pryslo interactive lock scene '%s' injected at idx=%u (fpsCap=%d, dim=%.2f).",
                lockScene->title, insertIndex, effFps, m_cfg.lock.dimOpacity);
            PayloadLog(msg);
            return;
        }

        FILETIME videoTime{};
        MediaSource source = CreateSourceFromSettings(m_cfg, &videoTime);
        if (!source) {
            PayloadLog(L"No lock screen video source found.");
            return;
        }

        MediaPlayer mp;
        mp.IsLoopingEnabled(true);
        mp.IsMuted(m_cfg.lock.muted);
        mp.Volume(m_cfg.lock.muted ? 0.0 : std::clamp(m_cfg.lock.volume, 0.0, 1.0));
        mp.PlaybackRate(std::clamp(m_cfg.lock.playbackSpeed, 0.25, 4.0));
        mp.AutoPlay(false);
        mp.RealTimePlayback(true);
        mp.CommandManager().IsEnabled(false);

        FrameworkElement visualPlayer{ nullptr };
        bool usingFrameServer = false;

        SwapChainPanel frameScp{ nullptr };
        if (effFps > 0 && !m_forceNativeVideo) {
            SwapChainPanel scp;
            scp.Width(pw > 0 ? pw : 1920.0);
            scp.Height(ph > 0 ? ph : 1080.0);

            Viewbox vb;
            vb.Name(L"PrysloMediaPlayer");
            vb.Stretch(ParseStretch(m_cfg.lock.stretch));
            vb.HorizontalAlignment(HorizontalAlignment::Stretch);
            vb.VerticalAlignment(VerticalAlignment::Stretch);
            vb.IsHitTestVisible(false);
            vb.Opacity(0.0);
            vb.Child(scp);

            if (AttachFrameServerSwapChain(scp, vb, bgImages, mp, effFps, m_cfg.lock.stretch,
                static_cast<uint32_t>(pw), static_cast<uint32_t>(ph)))
            {
                visualPlayer = vb;
                frameScp = scp;
                usingFrameServer = true;
                wchar_t fpsBuf[128]{};
                swprintf_s(fpsBuf, L"Attached Viewbox+SwapChainPanel FrameServer paced at %d FPS.", effFps);
                PayloadLog(fpsBuf);
            }
        }

        if (!visualPlayer) {
            MediaPlayerElement mpe;
            mpe.Name(L"PrysloMediaPlayer");
            mpe.Stretch(ParseStretch(m_cfg.lock.stretch));
            mpe.HorizontalAlignment(HorizontalAlignment::Stretch);
            mpe.VerticalAlignment(VerticalAlignment::Stretch);
            mpe.AreTransportControlsEnabled(false);
            mpe.IsHitTestVisible(false);
            mpe.Opacity(0.0);
            mpe.SetMediaPlayer(mp);
            visualPlayer = mpe;
        }

        copyLayoutProps(visualPlayer);
        copyLayoutProps(dimOverlay);

        double trimStart = std::max(0.0, m_cfg.lock.trimStartSec);
        double trimEnd = std::max(0.0, m_cfg.lock.trimEndSec);
        mp.MediaOpened([weakSelf = get_weak(), visualPlayer, frameScp, bgImages, usingFrameServer, stretchMode = m_cfg.lock.stretch, trimStart, trimEnd](MediaPlayer const& sender, auto const&) {
            visualPlayer.Dispatcher().RunAsync(CoreDispatcherPriority::High, [weakSelf, sender, visualPlayer, frameScp, bgImages, usingFrameServer, stretchMode, trimStart, trimEnd]() {
                if (trimStart > 0.05) {
                    sender.PlaybackSession().Position(std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(
                        std::chrono::duration<double>(trimStart)));
                }
                if (auto self = weakSelf.get()) {
                    self->m_mediaRetryCount = 0;
                    if (self->m_trimTimer) {
                        self->m_trimTimer.Stop();
                        self->m_trimTimer = nullptr;
                    }
                    if (trimEnd > trimStart + 0.1) {
                        DispatcherTimer trimTimer;
                        trimTimer.Interval(std::chrono::milliseconds(150));
                        trimTimer.Tick([weakMp = winrt::make_weak(sender), trimStart, trimEnd](auto const&, auto const&) {
                            if (auto mpStrong = weakMp.get()) {
                                auto sess = mpStrong.PlaybackSession();
                                double cur = std::chrono::duration<double>(sess.Position()).count();
                                double dur = std::chrono::duration<double>(sess.NaturalDuration()).count();
                                double endT = (dur > 0.0 && trimEnd < dur) ? trimEnd : dur;
                                if (cur < trimStart - 0.05 || (endT > trimStart + 0.1 && cur >= endT)) {
                                    sess.Position(std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(
                                        std::chrono::duration<double>(trimStart)));
                                }
                            }
                        });
                        trimTimer.Start();
                        self->m_trimTimer = trimTimer;
                    }
                }
                if (frameScp) {
                    auto sess = sender.PlaybackSession();
                    if (sess.NaturalVideoWidth() > 0 && sess.NaturalVideoHeight() > 0) {
                        float sx = frameScp.CompositionScaleX();
                        float sy = frameScp.CompositionScaleY();
                        if (sx < 0.25f) sx = 1.0f;
                        if (sy < 0.25f) sy = 1.0f;
                        frameScp.Width(static_cast<double>(sess.NaturalVideoWidth()) / sx);
                        frameScp.Height(static_cast<double>(sess.NaturalVideoHeight()) / sy);
                    }
                }
                bool pausedForPower = false;
                if (auto self = weakSelf.get()) {
                    if (self->m_coreWindow) self->m_windowVisible = self->m_coreWindow.Visible();
                    pausedForPower = !self->m_windowVisible ||
                        (self->m_cfg.power.pauseOnBatterySaver && self->IsEnergySaverActive()) ||
                        (self->m_cfg.power.pauseOnBattery && self->IsOnBattery());
                }

                if (pausedForPower) {
                    sender.Pause();
                    visualPlayer.Opacity(0.0);
                    return;
                }

                sender.Play();
                // FrameServer fades in only once VideoFrameAvailable confirms a real frame presented (zero black screen)
                if (!usingFrameServer) {
                    FadeVisualIn(visualPlayer, bgImages, stretchMode);
                }
            });
        });

        mp.MediaFailed([weakSelf = get_weak(), visualPlayer, bgImages, usingFrameServer](MediaPlayer const&, MediaPlayerFailedEventArgs const& args) {
            wchar_t fBuf[512]{};
            swprintf_s(fBuf, L"MediaFailed: Err=%d Ext=0x%08X '%s'",
                static_cast<int>(args.Error()), args.ExtendedErrorCode().value, args.ErrorMessage().c_str());
            PayloadLog(fBuf);

            visualPlayer.Dispatcher().RunAsync(CoreDispatcherPriority::High, [weakSelf, visualPlayer, bgImages, usingFrameServer]() {
                visualPlayer.Opacity(0.0);
                for (auto const& img : bgImages) {
                    if (img) {
                        img.Visibility(Visibility::Visible);
                        img.Opacity(1.0);
                    }
                }
                if (auto self = weakSelf.get()) {
                    if (usingFrameServer && !self->m_forceNativeVideo) {
                        self->m_forceNativeVideo = true;
                        self->ReinjectAll(L"MediaFailedFrameServerFallback");
                    } else {
                        self->ScheduleMediaRetry(visualPlayer.Dispatcher());
                    }
                }
            });
        });

        mp.Source(source);

        if (insertIndex > parentPanel.Children().Size()) {
            insertIndex = parentPanel.Children().Size();
        }
        parentPanel.Children().InsertAt(insertIndex, visualPlayer);
        parentPanel.Children().InsertAt(insertIndex + 1, dimOverlay);

        m_lastVideoTime = videoTime;
        m_activeMode = usingFrameServer ? ActiveLockMode::VideoFrameServer : ActiveLockMode::VideoNative;
        m_activeVideoPath = m_cfg.lock.videoPath;
        m_activeSourceMode = m_cfg.lock.sourceMode;
        m_activeFolderPath = m_cfg.lock.folderPath;
        m_activeStretch = m_cfg.lock.stretch;
        m_activeTrimStart = m_cfg.lock.trimStartSec;
        m_activeTrimEnd = m_cfg.lock.trimEndSec;

        m_mediaPlayers.push_back(mp);
        m_playerVisuals.push_back(visualPlayer);
        m_dimLayers.push_back(dimOverlay);
        for (auto const& img : bgImages) m_bgImages.push_back(img);

        HookAppLifecycle(visualPlayer.Dispatcher());
        ApplyLockScreenStudioLayout();

        wchar_t msg[256]{};
        swprintf_s(msg, L"Pryslo lock layer injected at idx=%u (frameServer=%d, fpsCap=%d, dim=%.2f).",
            insertIndex, usingFrameServer ? 1 : 0, effFps, m_cfg.lock.dimOpacity);
        PayloadLog(msg);
    } catch (const winrt::hresult_error& e) {
        wchar_t errBuf[512]{};
        swprintf_s(errBuf, L"InjectIntoPanel failed: 0x%08X %s", e.code().value, e.message().c_str());
        PayloadLog(errBuf);
    } catch (...) {}
}

bool VisualTreeWatcher::IsEnergySaverActive() const
{
    try {
        return PowerManager::EnergySaverStatus() == EnergySaverStatus::On;
    } catch (...) {
        SYSTEM_POWER_STATUS sps{};
        return GetSystemPowerStatus(&sps) && sps.SystemStatusFlag == 1;
    }
}

bool VisualTreeWatcher::IsOnBattery() const
{
    SYSTEM_POWER_STATUS sps{};
    return GetSystemPowerStatus(&sps) && sps.ACLineStatus == 0;
}

int VisualTreeWatcher::ComputeEffectiveFps(const PrysloConfig& cfg) const
{
    int fps = cfg.lock.fpsCap;
    if (IsOnBattery() && cfg.power.batteryFpsCap > 0 && (fps == 0 || cfg.power.batteryFpsCap < fps)) {
        fps = cfg.power.batteryFpsCap;
    }
    return fps;
}

void VisualTreeWatcher::RefreshSettingsIfChanged()
{
    bool needReinject = false;
    WIN32_FILE_ATTRIBUTE_DATA cfgFad{};
    if (GetFileAttributesExW(kConfigPath, GetFileExInfoStandard, &cfgFad)) {
        if (cfgFad.ftLastWriteTime.dwLowDateTime != m_lastConfigTime.dwLowDateTime ||
            cfgFad.ftLastWriteTime.dwHighDateTime != m_lastConfigTime.dwHighDateTime)
        {
            m_lastConfigTime = cfgFad.ftLastWriteTime;
            m_cfg = LoadConfig();
            m_forceNativeVideo = false;
            m_mediaRetryCount = 0;

            if (!m_cfg.lock.enabled) {
                ClearInjectedLayers();
                return;
            }

            const SceneMeta* lockScene = (m_cfg.lock.sourceMode != L"folder") ? FindSceneByUri(m_cfg.lock.videoPath) : nullptr;
            int effFps = ComputeEffectiveFps(m_cfg);
            ActiveLockMode desiredMode = lockScene
                ? ActiveLockMode::Scene
                : (effFps > 0 ? ActiveLockMode::VideoFrameServer : ActiveLockMode::VideoNative);

            if (desiredMode != m_activeMode ||
                m_cfg.lock.sourceMode != m_activeSourceMode ||
                m_cfg.lock.folderPath != m_activeFolderPath ||
                m_cfg.lock.stretch != m_activeStretch ||
                std::abs(m_cfg.lock.trimStartSec - m_activeTrimStart) > 0.05 ||
                std::abs(m_cfg.lock.trimEndSec - m_activeTrimEnd) > 0.05 ||
                (desiredMode != ActiveLockMode::Scene && _wcsicmp(m_cfg.lock.videoPath.c_str(), m_activeVideoPath.c_str()) != 0))
            {
                needReinject = true;
            } else {
                for (auto const& d : m_dimLayers) {
                    if (d) d.Opacity(std::clamp(m_cfg.lock.dimOpacity, 0.0, 0.85));
                }
                for (auto& mp : m_mediaPlayers) {
                    if (!mp) continue;
                    mp.IsMuted(m_cfg.lock.muted);
                    mp.Volume(m_cfg.lock.muted ? 0.0 : std::clamp(m_cfg.lock.volume, 0.0, 1.0));
                    mp.PlaybackRate(std::clamp(m_cfg.lock.playbackSpeed, 0.25, 4.0));
                }
                for (auto& fs : m_frameServers) {
                    if (fs) fs->targetFps.store(effFps);
                }
                for (auto& ss : m_sceneSurfaces) {
                    if (!ss) continue;
                    ss->targetFps.store(effFps);
                    ss->speed.store(static_cast<float>(m_cfg.lock.playbackSpeed));
                    if (lockScene) {
                        ss->sceneId.store(static_cast<int>(lockScene->id));
                    }
                }
                m_activeVideoPath = m_cfg.lock.videoPath;
                ApplyLockScreenStudioLayout();
            }
        }
    }

    if (needReinject || (m_cfg.lock.enabled && m_playerVisuals.empty())) {
        ReinjectAll(L"SettingsChanged");
        return;
    }

    if (m_mediaPlayers.empty()) {
        return;
    }

    // Check if video file updated OR folder playlist should advance on resume
    FILETIME newVidTime{};
    bool reloadSource = (m_cfg.lock.sourceMode == L"folder" && m_cfg.lock.playlistOrder != L"fixed");
    if (!reloadSource) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        std::wstring cfgPath = m_cfg.lock.videoPath.empty() ? kLockVideoPath : m_cfg.lock.videoPath;
        if (GetFileAttributesExW(cfgPath.c_str(), GetFileExInfoStandard, &fad)) {
            if (fad.ftLastWriteTime.dwLowDateTime != m_lastVideoTime.dwLowDateTime ||
                fad.ftLastWriteTime.dwHighDateTime != m_lastVideoTime.dwHighDateTime)
            {
                reloadSource = true;
                newVidTime = fad.ftLastWriteTime;
            }
        }
        if (!reloadSource) {
            try {
                auto localFolder = winrt::Windows::Storage::ApplicationData::Current().LocalFolder();
                std::wstring localMp4 = std::wstring(localFolder.Path().c_str()) + L"\\lock_wallpaper.mp4";
                if (GetFileAttributesExW(localMp4.c_str(), GetFileExInfoStandard, &fad)) {
                    if (fad.ftLastWriteTime.dwLowDateTime != m_lastVideoTime.dwLowDateTime ||
                        fad.ftLastWriteTime.dwHighDateTime != m_lastVideoTime.dwHighDateTime)
                    {
                        reloadSource = true;
                        newVidTime = fad.ftLastWriteTime;
                    }
                }
            } catch (...) {}
        }
    }

    if (reloadSource) {
        bool advanceNow = (m_cfg.lock.sourceMode == L"folder" && m_cfg.lock.playlistOrder != L"fixed");
        MediaSource src = CreateSourceFromSettings(m_cfg, &newVidTime, advanceNow);
        if (src) {
            for (auto& mp : m_mediaPlayers) {
                if (mp) mp.Source(src);
            }
            m_lastVideoTime = newVidTime;
        }
    }
}

void VisualTreeWatcher::UpdatePlaybackState(const wchar_t* reason)
{
    if (m_coreWindow) {
        try { m_windowVisible = m_coreWindow.Visible(); } catch (...) {}
    } else {
        try {
            if (auto cw = CoreWindow::GetForCurrentThread()) {
                m_coreWindow = cw;
                m_windowVisible = cw.Visible();
                m_visChangedToken = cw.VisibilityChanged([weakSelf = get_weak()](auto const&, VisibilityChangedEventArgs const& args) {
                    if (auto self = weakSelf.get()) {
                        self->m_windowVisible = args.Visible();
                        self->UpdatePlaybackState(args.Visible() ? L"WindowVisible" : L"WindowHidden");
                    }
                });
            }
        } catch (...) {}
    }

    bool saver = m_cfg.power.pauseOnBatterySaver && IsEnergySaverActive();
    bool batt  = m_cfg.power.pauseOnBattery && IsOnBattery();
    bool visOk = !m_cfg.power.pauseOnDisplayOff || m_windowVisible;
    bool shouldPlay = m_cfg.lock.enabled && visOk && !saver && !batt;

    wchar_t buf[256]{};
    swprintf_s(buf, L"Lock playback (%s): vis=%d saver=%d batt=%d -> %s",
        reason, m_windowVisible ? 1 : 0, saver ? 1 : 0, batt ? 1 : 0, shouldPlay ? L"PLAY" : L"PAUSE");
    PayloadLog(buf);

    bool anyFrameReady = false;
    for (auto const& ss : m_sceneSurfaces) {
        if (ss && ss->firstFramePresented.load()) anyFrameReady = true;
    }
    for (auto const& fs : m_frameServers) {
        if (fs && fs->firstFramePresented.load()) anyFrameReady = true;
    }
    if (m_activeMode == ActiveLockMode::VideoNative && !m_mediaPlayers.empty()) {
        anyFrameReady = true;
    }

    bool keepPosterBehind = (m_cfg.lock.stretch != L"fit");
    for (auto const& img : m_bgImages) {
        if (img) {
            bool collapse = shouldPlay && !keepPosterBehind && anyFrameReady;
            img.Visibility(collapse ? Visibility::Collapsed : Visibility::Visible);
            img.Opacity(collapse ? 0.0 : 1.0);
        }
    }
    for (auto const& vis : m_playerVisuals) {
        if (vis) vis.Opacity((shouldPlay && anyFrameReady) ? 1.0 : 0.0);
    }
    for (auto& fs : m_frameServers) {
        if (fs) fs->paused.store(!shouldPlay);
    }
    for (auto& ss : m_sceneSurfaces) {
        if (ss) {
            ss->paused.store(!shouldPlay);
            if (ss->wakeEvent) SetEvent(ss->wakeEvent);
        }
    }
    for (auto& mp : m_mediaPlayers) {
        if (!mp) continue;
        if (shouldPlay) mp.Play();
        else mp.Pause();
    }
    if (m_studioOverlay) {
        m_studioOverlay->SetPaused(!shouldPlay);
    }
}

static void WalkLockStudioElements(
    const DependencyObject& root,
    bool hideNativeClock,
    bool debloatWidgets)
{
    if (!root) return;
    if (auto fe = root.try_as<FrameworkElement>()) {
        std::wstring name(fe.Name().c_str());
        if (!name.empty()) {
            if (name == L"TimePanel" || name == L"TimeAndDatePanel") {
                fe.Visibility(hideNativeClock ? Visibility::Collapsed : Visibility::Visible);
            } else if (debloatWidgets &&
                (name.find(L"Widget") != std::wstring::npos ||
                 name.find(L"Spotlight") != std::wstring::npos ||
                 name.find(L"Tips") != std::wstring::npos ||
                 name.find(L"Creative") != std::wstring::npos ||
                 name.find(L"ContentAboveLock") != std::wstring::npos ||
                 name.find(L"Weather") != std::wstring::npos))
            {
                if (name.find(L"Pryslo") == std::wstring::npos) {
                    fe.Visibility(Visibility::Collapsed);
                }
            }
        }
    }
    int count = VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < count; ++i) {
        WalkLockStudioElements(VisualTreeHelper::GetChild(root, i), hideNativeClock, debloatWidgets);
    }
}

void VisualTreeWatcher::ApplyLockScreenStudioLayout()
{
    try {
        if (auto win = Window::Current()) {
            if (auto content = win.Content()) {
                bool hideClock = (m_cfg.lockExtra.clockStyle != L"default" && !m_cfg.lockExtra.clockStyle.empty());
                WalkLockStudioElements(content, hideClock, m_cfg.lockExtra.debloatLockScreen);
            }
        }
    } catch (...) {}

    bool wantOverlay = m_cfg.lock.enabled &&
        ((m_cfg.lockExtra.clockStyle != L"default" && !m_cfg.lockExtra.clockStyle.empty()) ||
         m_cfg.lockExtra.lockNowPlaying ||
         m_cfg.lockExtra.lockBatteryCapsule);

    if (!wantOverlay) {
        if (m_studioOverlay) {
            m_studioOverlay->Shutdown();
            m_studioOverlay.reset();
        }
        if (m_studioVisual) {
            try {
                if (auto parent = VisualTreeHelper::GetParent(m_studioVisual).try_as<Panel>()) {
                    uint32_t idx = 0;
                    if (parent.Children().IndexOf(m_studioVisual, idx)) {
                        parent.Children().RemoveAt(idx);
                    }
                }
            } catch (...) {}
            m_studioVisual = nullptr;
        }
        return;
    }

    if (m_studioOverlay) {
        m_studioOverlay->UpdateSettings(m_cfg.lockExtra);
        return;
    }

    // Attach above the first active dim layer's parent panel
    Panel hostPanel{ nullptr };
    uint32_t insertAt = 0;
    for (auto const& dim : m_dimLayers) {
        if (!dim) continue;
        if (auto p = VisualTreeHelper::GetParent(dim).try_as<Panel>()) {
            if (p.Visibility() == Visibility::Visible && p.ActualWidth() >= 200.0 && p.ActualHeight() >= 200.0) {
                hostPanel = p;
                uint32_t dimIdx = 0;
                insertAt = p.Children().IndexOf(dim, dimIdx) ? (dimIdx + 1) : p.Children().Size();
                break;
            }
        }
    }
    if (!hostPanel) return;

    try {
        double pw = hostPanel.ActualWidth();
        double ph = hostPanel.ActualHeight();
        SwapChainPanel scp;
        scp.Name(L"PrysloStudioOverlay");
        scp.Width(pw);
        scp.Height(ph);
        scp.HorizontalAlignment(HorizontalAlignment::Stretch);
        scp.VerticalAlignment(VerticalAlignment::Stretch);
        scp.IsHitTestVisible(false);

        auto overlay = std::make_unique<LockStudioOverlay>();
        if (overlay->Initialize(scp, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), m_cfg.lockExtra)) {
            if (insertAt > hostPanel.Children().Size()) insertAt = hostPanel.Children().Size();
            hostPanel.Children().InsertAt(insertAt, scp);
            m_studioVisual = scp;
            m_studioOverlay = std::move(overlay);
        }
    } catch (...) {}
}

void VisualTreeWatcher::HookAppLifecycle(const CoreDispatcher& dispatcher)
{
    if (m_lifecycleHooked) return;
    m_lifecycleHooked = true;

    try {
        if (auto app = Application::Current()) {
            m_suspendingToken = app.Suspending([weakSelf = get_weak()](auto const&, auto const&) {
                if (auto self = weakSelf.get()) {
                    for (auto& fs : self->m_frameServers) {
                        if (fs) fs->paused.store(true);
                    }
                    for (auto& ss : self->m_sceneSurfaces) {
                        if (ss) ss->paused.store(true);
                    }
                    for (auto& mp : self->m_mediaPlayers) {
                        if (mp) mp.Pause();
                    }
                    if (self->m_studioOverlay) {
                        self->m_studioOverlay->SetPaused(true);
                    }
                }
                SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
                PayloadLog(L"Suspending -> paused & trimmed working set.");
            });

            m_resumingToken = app.Resuming([weakSelf = get_weak()](auto const&, auto const&) {
                if (auto self = weakSelf.get()) {
                    self->RefreshSettingsIfChanged();
                    self->UpdatePlaybackState(L"Resuming");
                }
            });
        }

        if (auto cw = CoreWindow::GetForCurrentThread()) {
            m_coreWindow = cw;
            m_windowVisible = cw.Visible();
            m_visChangedToken = cw.VisibilityChanged([weakSelf = get_weak()](auto const&, VisibilityChangedEventArgs const& args) {
                if (auto self = weakSelf.get()) {
                    self->m_windowVisible = args.Visible();
                    self->UpdatePlaybackState(args.Visible() ? L"WindowVisible" : L"WindowHidden");
                }
            });
        }

        m_energyToken = PowerManager::EnergySaverStatusChanged([weakSelf = get_weak(), dispatcher](auto const&, auto const&) {
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakSelf]() {
                if (auto self = weakSelf.get()) {
                    self->UpdatePlaybackState(L"EnergySaverChanged");
                }
            });
        });
    } catch (...) {}
}

HRESULT STDMETHODCALLTYPE TapSite::SetSite(IUnknown* pUnkSite)
{
    m_site.copy_from(pUnkSite);
    if (m_site) {
        m_watcher = winrt::make_self<VisualTreeWatcher>(m_site);
    } else if (m_watcher) {
        m_watcher->UnadviseVisualTreeChange();
        m_watcher = nullptr;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TapSite::GetSite(REFIID riid, void** ppvSite)
{
    if (!ppvSite) return E_POINTER;
    if (!m_site) {
        *ppvSite = nullptr;
        return E_FAIL;
    }
    return m_site->QueryInterface(riid, ppvSite);
}

} // namespace Pryslo
