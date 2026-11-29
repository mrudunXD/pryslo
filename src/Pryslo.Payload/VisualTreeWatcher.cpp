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
        return;
    }

    HRESULT hr = m_visualTreeService->AdviseVisualTreeChange(this);
    if (FAILED(hr)) {
        wchar_t buf[128]{};
        swprintf_s(buf, L"AdviseVisualTreeChange failed: 0x%08X", hr);
        PayloadLog(buf);
    } else {
        PayloadLog(L"AdviseVisualTreeChange succeeded.");
    }
}

VisualTreeWatcher::~VisualTreeWatcher()
{
    UnadviseVisualTreeChange();
    for (auto& fs : m_frameServers) {
        if (fs) fs->paused.store(true);
    }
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
}

void VisualTreeWatcher::UnadviseVisualTreeChange()
{
    if (m_trimTimer) {
        try { m_trimTimer.Stop(); } catch (...) {}
        m_trimTimer = nullptr;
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
        std::wcsstr(element.Name, L"BackgroundImage") != nullptr)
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
                self->InjectIntoPanel(targetImage);
            }
        });
}

MediaSource VisualTreeWatcher::CreateSourceFromSettings(const PrysloConfig& cfg, FILETIME* outStamp)
{
    // If folder playlist mode, open directly via Win32 stream wrapper so AppContainer doesn't block arbitrary paths
    if (cfg.lock.sourceMode == L"folder" && !cfg.lock.folderPath.empty()) {
        std::wstring picked = PickPlaylistVideo(cfg.lock, m_playlistIdx);
        if (!picked.empty()) {
            ComPtr<IStream> fileStream;
            if (SUCCEEDED(SHCreateStreamOnFileEx(picked.c_str(), STGM_READ | STGM_SHARE_DENY_NONE,
                FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &fileStream)))
            {
                com_ptr<::IInspectable> rasAbi;
                if (SUCCEEDED(CreateRandomAccessStreamOverStream(fileStream.Get(), BSOS_DEFAULT,
                    winrt::guid_of<IRandomAccessStream>(), rasAbi.put_void())))
                {
                    if (auto ras = rasAbi.try_as<IRandomAccessStream>()) {
                        wchar_t msg[512]{};
                        swprintf_s(msg, L"Loaded folder playlist item: '%s'", picked.c_str());
                        PayloadLog(msg);
                        return MediaSource::CreateFromStream(ras, GetMimeTypeForVideo(picked));
                    }
                }
            }
        }
    }

    // Standard single-file mode: prefer LocalState ms-appdata:///local/lock_wallpaper.mp4
    try {
        auto localFolder = winrt::Windows::Storage::ApplicationData::Current().LocalFolder();
        std::wstring localMp4 = std::wstring(localFolder.Path().c_str()) + L"\\lock_wallpaper.mp4";
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(localMp4.c_str(), GetFileExInfoStandard, &fad)) {
            if (outStamp) *outStamp = fad.ftLastWriteTime;
            return MediaSource::CreateFromUri(Uri(kLockAppUri));
        }
    } catch (...) {}

    // Fallback to staged ProgramData file stream
    std::wstring fallback = cfg.lock.videoPath.empty() ? kLockVideoPath : cfg.lock.videoPath;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(fallback.c_str(), GetFileExInfoStandard, &fad)) {
        if (outStamp) *outStamp = fad.ftLastWriteTime;
        ComPtr<IStream> fileStream;
        if (SUCCEEDED(SHCreateStreamOnFileEx(fallback.c_str(), STGM_READ | STGM_SHARE_DENY_NONE,
            FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &fileStream)))
        {
            com_ptr<::IInspectable> rasAbi;
            if (SUCCEEDED(CreateRandomAccessStreamOverStream(fileStream.Get(), BSOS_DEFAULT,
                winrt::guid_of<IRandomAccessStream>(), rasAbi.put_void())))
            {
                if (auto ras = rasAbi.try_as<IRandomAccessStream>()) {
                    return MediaSource::CreateFromStream(ras, GetMimeTypeForVideo(fallback));
                }
            }
        }
        return MediaSource::CreateFromUri(Uri(kLockFileUri));
    }

    return nullptr;
}

bool VisualTreeWatcher::AttachFrameServerSwapChain(
    const SwapChainPanel& panel,
    const MediaPlayer& mp,
    int targetFps,
    const std::wstring& stretch,
    uint32_t panelW,
    uint32_t panelH)
{
    float sx = panel.CompositionScaleX();
    float sy = panel.CompositionScaleY();
    if (sx < 0.25f) sx = 1.0f;
    if (sy < 0.25f) sy = 1.0f;

    uint32_t w = static_cast<uint32_t>(std::lround((panelW > 0 ? panelW : 1920) * sx));
    uint32_t h = static_cast<uint32_t>(std::lround((panelH > 0 ? panelH : 1080) * sy));
    if (w < 64) w = 1920;
    if (h < 64) h = 1080;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL flOut{};
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &dev, &flOut, &ctx)))
    {
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(dev.As(&dxgiDev))) return false;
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

    ComPtr<IDXGISwapChain1> swapChain;
    if (FAILED(factory->CreateSwapChainForComposition(dev.Get(), &desc, nullptr, &swapChain))) {
        return false;
    }

    auto nativePanel = panel.try_as<ISwapChainPanelNative>();
    if (!nativePanel || FAILED(nativePanel->SetSwapChain(swapChain.Get()))) {
        return false;
    }

    auto fs = std::make_shared<FrameServerSurface>();
    fs->d3dDevice = dev;
    fs->swapChain = swapChain;
    swapChain.As(&fs->swapChain2);
    fs->width.store(w);
    fs->height.store(h);
    fs->scaleX = sx;
    fs->scaleY = sy;
    fs->stretch = stretch;
    fs->targetFps.store(targetFps);

    auto applyMatrix = [fs]() {
        if (!fs->swapChain2) return;
        DXGI_MATRIX_3X2_F m{};
        m._11 = 1.0f / (fs->scaleX > 0.25f ? fs->scaleX : 1.0f);
        m._22 = 1.0f / (fs->scaleY > 0.25f ? fs->scaleY : 1.0f);
        fs->swapChain2->SetMatrixTransform(&m);
    };
    applyMatrix();

    panel.CompositionScaleChanged([fs, applyMatrix](SwapChainPanel const& p, auto const&) {
        std::lock_guard<std::mutex> lock(fs->renderMutex);
        fs->scaleX = p.CompositionScaleX() > 0.25f ? p.CompositionScaleX() : 1.0f;
        fs->scaleY = p.CompositionScaleY() > 0.25f ? p.CompositionScaleY() : 1.0f;
        applyMatrix();
    });

    mp.IsVideoFrameServerEnabled(true);
    mp.VideoFrameAvailable([fs, applyMatrix](MediaPlayer const& sender, auto const&) {
        if (fs->paused.load()) return;

        int fps = fs->targetFps.load();
        if (fps > 0) {
            ULONGLONG now = GetTickCount64();
            ULONGLONG minDelta = static_cast<ULONGLONG>(1000 / fps);
            ULONGLONG prev = fs->lastPresentTick.load();
            if (now - prev < minDelta) {
                return; // Frame-pace skip!
            }
            fs->lastPresentTick.store(now);
        }

        std::lock_guard<std::mutex> lock(fs->renderMutex);
        ComPtr<IDXGISurface> backSurf;
        if (FAILED(fs->swapChain->GetBuffer(0, IID_PPV_ARGS(&backSurf)))) return;

        com_ptr<::IInspectable> d3dSurfAbi;
        if (FAILED(CreateDirect3D11SurfaceFromDXGISurface(backSurf.Get(),
            reinterpret_cast<::IInspectable**>(d3dSurfAbi.put_void()))))
        {
            return;
        }

        auto d3dSurf = d3dSurfAbi.try_as<IDirect3DSurface>();
        if (!d3dSurf) return;

        try {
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
                    // Refresh surface handle after ResizeBuffers
                    backSurf.Reset();
                    if (FAILED(fs->swapChain->GetBuffer(0, IID_PPV_ARGS(&backSurf)))) return;
                    d3dSurfAbi = nullptr;
                    if (FAILED(CreateDirect3D11SurfaceFromDXGISurface(backSurf.Get(),
                        reinterpret_cast<::IInspectable**>(d3dSurfAbi.put_void())))) return;
                    d3dSurf = d3dSurfAbi.try_as<IDirect3DSurface>();
                    if (!d3dSurf) return;
                }
            }
            Rect fullRect{ 0, 0, static_cast<float>(curW), static_cast<float>(curH) };
            sender.CopyFrameToVideoSurface(d3dSurf, fullRect);
            fs->swapChain->Present(0, 0);
        } catch (...) {}
    });

    m_frameServers.push_back(fs);
    return true;
}

void VisualTreeWatcher::InjectIntoPanel(const Image& targetImage)
{
    try {
        auto parentPanel = VisualTreeHelper::GetParent(targetImage).try_as<Panel>();
        if (!parentPanel) return;

        double pw = parentPanel.ActualWidth();
        double ph = parentPanel.ActualHeight();
        bool pVisible = (parentPanel.Visibility() == Visibility::Visible);

        std::wstring targetName(targetImage.Name().c_str());
        int gRow = Grid::GetRow(targetImage);
        int gCol = Grid::GetColumn(targetImage);
        int gRowSpan = Grid::GetRowSpan(targetImage);
        int gColSpan = Grid::GetColumnSpan(targetImage);

        wchar_t layoutLog[512]{};
        swprintf_s(layoutLog, L"Inspect target='%s' parent='%s' size=%.0fx%.0f vis=%d Grid=(r=%d,c=%d,rs=%d,cs=%d)",
            targetName.c_str(), winrt::get_class_name(parentPanel).c_str(), pw, ph,
            pVisible ? 1 : 0, gRow, gCol, gRowSpan, gColSpan);
        PayloadLog(layoutLog);

        if (!pVisible || pw < 400.0 || ph < 300.0) {
            return;
        }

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
                cname.find(L"PortraitImage") != std::wstring::npos)
            {
                insertIndex = i + 1;
                if (auto img = child.try_as<Image>()) bgImages.push_back(img);
            }
        }

        FILETIME videoTime{};
        MediaSource source = CreateSourceFromSettings(m_cfg, &videoTime);
        if (!source) {
            PayloadLog(L"No lock screen video source found.");
            return;
        }

        int effFps = ComputeEffectiveFps(m_cfg);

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
        if (effFps > 0) {
            SwapChainPanel scp;
            scp.Width(pw > 0 ? pw : 1920.0);
            scp.Height(ph > 0 ? ph : 1080.0);

            if (AttachFrameServerSwapChain(scp, mp, effFps, m_cfg.lock.stretch,
                static_cast<uint32_t>(pw), static_cast<uint32_t>(ph)))
            {
                Viewbox vb;
                vb.Name(L"PrysloMediaPlayer");
                vb.Stretch(ParseStretch(m_cfg.lock.stretch));
                vb.HorizontalAlignment(HorizontalAlignment::Stretch);
                vb.VerticalAlignment(VerticalAlignment::Stretch);
                vb.IsHitTestVisible(false);
                vb.Opacity(0.0);
                vb.Child(scp);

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

        winrt::Windows::UI::Xaml::Shapes::Rectangle dimOverlay;
        dimOverlay.Name(L"PrysloDimOverlay");
        dimOverlay.Fill(SolidColorBrush(Colors::Black()));
        dimOverlay.Opacity(std::clamp(m_cfg.lock.dimOpacity, 0.0, 0.85));
        dimOverlay.HorizontalAlignment(HorizontalAlignment::Stretch);
        dimOverlay.VerticalAlignment(VerticalAlignment::Stretch);
        dimOverlay.IsHitTestVisible(false);

        auto copyLayoutProps = [&](const FrameworkElement& el) {
            el.Margin(targetImage.Margin());
            Grid::SetRow(el, gRow);
            Grid::SetColumn(el, gCol);
            Grid::SetRowSpan(el, gRowSpan > 0 ? gRowSpan : 1);
            Grid::SetColumnSpan(el, gColSpan > 0 ? gColSpan : 1);
        };
        copyLayoutProps(visualPlayer);
        copyLayoutProps(dimOverlay);

        double trimStart = std::max(0.0, m_cfg.lock.trimStartSec);
        double trimEnd = std::max(0.0, m_cfg.lock.trimEndSec);
        mp.MediaOpened([weakSelf = get_weak(), visualPlayer, frameScp, bgImages, stretchMode = m_cfg.lock.stretch, trimStart, trimEnd](MediaPlayer const& sender, auto const&) {
            visualPlayer.Dispatcher().RunAsync(CoreDispatcherPriority::High, [weakSelf, sender, visualPlayer, frameScp, bgImages, stretchMode, trimStart, trimEnd]() {
                if (trimStart > 0.05) {
                    sender.PlaybackSession().Position(std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(
                        std::chrono::duration<double>(trimStart)));
                }
                if (auto self = weakSelf.get()) {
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
            });
        });

        mp.MediaFailed([](MediaPlayer const&, MediaPlayerFailedEventArgs const& args) {
            wchar_t fBuf[512]{};
            swprintf_s(fBuf, L"MediaFailed: Err=%d Ext=0x%08X '%s'",
                static_cast<int>(args.Error()), args.ExtendedErrorCode().value, args.ErrorMessage().c_str());
            PayloadLog(fBuf);
        });

        mp.Source(source);

        if (insertIndex > parentPanel.Children().Size()) {
            insertIndex = parentPanel.Children().Size();
        }
        parentPanel.Children().InsertAt(insertIndex, visualPlayer);
        parentPanel.Children().InsertAt(insertIndex + 1, dimOverlay);

        m_lastVideoTime = videoTime;
        m_mediaPlayers.push_back(mp);
        m_playerVisuals.push_back(visualPlayer);
        m_dimLayers.push_back(dimOverlay);
        for (auto const& img : bgImages) m_bgImages.push_back(img);

        HookAppLifecycle(visualPlayer.Dispatcher());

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
    WIN32_FILE_ATTRIBUTE_DATA cfgFad{};
    if (GetFileAttributesExW(kConfigPath, GetFileExInfoStandard, &cfgFad)) {
        if (cfgFad.ftLastWriteTime.dwLowDateTime != m_lastConfigTime.dwLowDateTime ||
            cfgFad.ftLastWriteTime.dwHighDateTime != m_lastConfigTime.dwHighDateTime)
        {
            m_lastConfigTime = cfgFad.ftLastWriteTime;
            m_cfg = LoadConfig();

            for (auto const& d : m_dimLayers) {
                if (d) d.Opacity(std::clamp(m_cfg.lock.dimOpacity, 0.0, 0.85));
            }
            for (auto& mp : m_mediaPlayers) {
                if (!mp) continue;
                mp.IsMuted(m_cfg.lock.muted);
                mp.Volume(m_cfg.lock.muted ? 0.0 : std::clamp(m_cfg.lock.volume, 0.0, 1.0));
                mp.PlaybackRate(std::clamp(m_cfg.lock.playbackSpeed, 0.25, 4.0));
            }
            int effFps = ComputeEffectiveFps(m_cfg);
            for (auto& fs : m_frameServers) {
                if (fs) fs->targetFps.store(effFps);
            }
        }
    }

    // Check if video updated OR folder playlist should advance on resume
    FILETIME newVidTime{};
    bool reloadSource = (m_cfg.lock.sourceMode == L"folder" && m_cfg.lock.playlistOrder != L"fixed");
    if (!reloadSource) {
        try {
            auto localFolder = winrt::Windows::Storage::ApplicationData::Current().LocalFolder();
            std::wstring localMp4 = std::wstring(localFolder.Path().c_str()) + L"\\lock_wallpaper.mp4";
            WIN32_FILE_ATTRIBUTE_DATA fad{};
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

    if (reloadSource) {
        MediaSource src = CreateSourceFromSettings(m_cfg, &newVidTime);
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
    bool saver = m_cfg.power.pauseOnBatterySaver && IsEnergySaverActive();
    bool batt  = m_cfg.power.pauseOnBattery && IsOnBattery();
    bool visOk = !m_cfg.power.pauseOnDisplayOff || m_windowVisible;
    bool shouldPlay = m_cfg.lock.enabled && visOk && !saver && !batt;

    wchar_t buf[256]{};
    swprintf_s(buf, L"Lock playback (%s): vis=%d saver=%d batt=%d -> %s",
        reason, m_windowVisible ? 1 : 0, saver ? 1 : 0, batt ? 1 : 0, shouldPlay ? L"PLAY" : L"PAUSE");
    PayloadLog(buf);

    bool keepPosterBehind = (m_cfg.lock.stretch != L"fit");
    for (auto const& img : m_bgImages) {
        if (img) {
            bool collapse = shouldPlay && !keepPosterBehind;
            img.Visibility(collapse ? Visibility::Collapsed : Visibility::Visible);
            img.Opacity(collapse ? 0.0 : 1.0);
        }
    }
    for (auto const& vis : m_playerVisuals) {
        if (vis) vis.Opacity(shouldPlay ? 1.0 : 0.0);
    }
    for (auto& fs : m_frameServers) {
        if (fs) fs->paused.store(!shouldPlay);
    }
    for (auto& mp : m_mediaPlayers) {
        if (!mp) continue;
        if (shouldPlay) mp.Play();
        else mp.Pause();
    }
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
                    for (auto& mp : self->m_mediaPlayers) {
                        if (mp) mp.Pause();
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
