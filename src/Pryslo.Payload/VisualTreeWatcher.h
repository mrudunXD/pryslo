#pragma once

#include "../common/InteractiveSceneRenderer.h"
#include "../common/JsonConfig.h"
#include "../common/SceneCatalog.h"
#include "LockStudioOverlay.h"

#include <unknwn.h>
#include <ocidl.h>
#include <xamlom.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace Pryslo {

static constexpr GUID IID_IXamlDiagnosticsTestHooks =
    { 0x735941a2, 0x3ee3, 0x495a, { 0x8d, 0xa9, 0x97, 0x26, 0x27, 0x00, 0x30, 0x75 } };

struct IXamlDiagnosticsTestHooks : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE UnregisterInstance(InstanceHandle handle) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetDispatcherQueueForObject(InstanceHandle handle, void** dispatcherQueue) = 0;
};

struct FrameServerSurface {
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapChain2;
    std::mutex renderMutex;
    std::atomic<ULONGLONG> lastPresentTick{ 0 };
    std::atomic<int> targetFps{ 0 };
    std::atomic<bool> paused{ false };
    std::atomic<bool> stopped{ false };
    std::atomic<bool> firstFramePresented{ false };
    std::atomic<int> errorCount{ 0 };
    std::atomic<uint32_t> width{ 1920 };
    std::atomic<uint32_t> height{ 1080 };
    float scaleX{ 1.0f };
    float scaleY{ 1.0f };
    std::wstring stretch{ L"fill" };
    winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::SwapChainPanel> panel;
    winrt::event_token scaleToken{};
};

struct LockSceneSurface {
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dContext;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapChain2;
    std::unique_ptr<InteractiveSceneRenderer> renderer;
    std::mutex renderMutex;
    std::atomic<int> sceneId{ 0 };
    std::atomic<float> speed{ 1.0f };
    std::atomic<int> targetFps{ 0 };
    std::atomic<bool> paused{ false };
    std::atomic<bool> stop{ false };
    std::atomic<bool> firstFramePresented{ false };
    std::atomic<bool> deviceLost{ false };
    std::atomic<uint32_t> width{ 1920 };
    std::atomic<uint32_t> height{ 1080 };
    float scaleX{ 1.0f };
    float scaleY{ 1.0f };
    HANDLE wakeEvent{ nullptr };
    std::thread renderThread;
    winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::SwapChainPanel> panel;
    winrt::event_token scaleToken{};

    ~LockSceneSurface()
    {
        stop.store(true);
        paused.store(false);
        if (wakeEvent) SetEvent(wakeEvent);
        if (renderThread.joinable()) renderThread.join();
        if (wakeEvent) CloseHandle(wakeEvent);
        if (renderer) renderer->Shutdown();
    }
};

struct WatchedHost {
    winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::Panel> panel;
    winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::Image> targetImage;
    bool hooksAttached{ false };
};

enum class ActiveLockMode {
    None,
    Scene,
    VideoNative,
    VideoFrameServer
};

class VisualTreeWatcher : public winrt::implements<
    VisualTreeWatcher,
    IVisualTreeServiceCallback2,
    winrt::non_agile>
{
public:
    explicit VisualTreeWatcher(winrt::com_ptr<IUnknown> site);
    ~VisualTreeWatcher();

    VisualTreeWatcher(const VisualTreeWatcher&) = delete;
    VisualTreeWatcher& operator=(const VisualTreeWatcher&) = delete;

    void UnadviseVisualTreeChange();

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation relation,
        VisualElement element,
        VisualMutationType mutationType) override;

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle element,
        VisualElementState elementState,
        LPCWSTR context) override;

private:
    template <typename T>
    T FromHandle(InstanceHandle handle)
    {
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(m_xamlDiagnostics->GetIInspectableFromHandle(
            handle, reinterpret_cast<::IInspectable**>(inspectable.put_void())));
        return inspectable.try_as<T>();
    }

    void QueueInjectForImage(const winrt::Windows::UI::Xaml::Controls::Image& targetImage);
    void RegisterCandidateHost(const winrt::Windows::UI::Xaml::Controls::Panel& panel, const winrt::Windows::UI::Xaml::Controls::Image& targetImage);
    void InjectIntoPanel(const winrt::Windows::UI::Xaml::Controls::Image& targetImage);
    void ClearInjectedLayers();
    void ReinjectAll(const wchar_t* reason);
    void ScheduleTreeScan(const winrt::Windows::UI::Core::CoreDispatcher& dispatcher);
    void ScanVisualTree(bool allowFallbackFullScreenImage);
    void ScheduleMediaRetry(const winrt::Windows::UI::Core::CoreDispatcher& dispatcher);
    void HookAppLifecycle(const winrt::Windows::UI::Core::CoreDispatcher& dispatcher);
    void UpdatePlaybackState(const wchar_t* reason);
    void RefreshSettingsIfChanged();
    bool IsEnergySaverActive() const;
    bool IsOnBattery() const;
    int ComputeEffectiveFps(const PrysloConfig& cfg) const;
    winrt::Windows::Media::Core::MediaSource CreateSourceFromSettings(const PrysloConfig& cfg, FILETIME* outStamp, bool advancePlaylist = false);
    bool AttachFrameServerSwapChain(
        const winrt::Windows::UI::Xaml::Controls::SwapChainPanel& panel,
        const winrt::Windows::UI::Xaml::FrameworkElement& visualPlayer,
        const std::vector<winrt::Windows::UI::Xaml::Controls::Image>& bgImages,
        const winrt::Windows::Media::Playback::MediaPlayer& mp,
        int targetFps,
        const std::wstring& stretch,
        uint32_t panelW,
        uint32_t panelH);
    bool AttachInteractiveSceneSwapChain(
        const winrt::Windows::UI::Xaml::Controls::SwapChainPanel& panel,
        const winrt::Windows::UI::Xaml::FrameworkElement& visualPlayer,
        SceneId sceneId,
        float speed,
        int targetFps,
        uint32_t panelW,
        uint32_t panelH);
    void ReleaseDiagnosticsReference(InstanceHandle handle);

    winrt::com_ptr<IXamlDiagnostics> m_xamlDiagnostics;
    winrt::com_ptr<IVisualTreeService3> m_visualTreeService;
    winrt::com_ptr<IXamlDiagnosticsTestHooks> m_testHooks;

    PrysloConfig m_cfg;
    FILETIME m_lastConfigTime{};
    FILETIME m_lastVideoTime{};
    size_t m_playlistIdx{ 0 };

    ActiveLockMode m_activeMode{ ActiveLockMode::None };
    std::wstring m_activeVideoPath;
    std::wstring m_activeSourceMode;
    std::wstring m_activeFolderPath;
    std::wstring m_activeStretch;
    double m_activeTrimStart{ 0.0 };
    double m_activeTrimEnd{ 0.0 };
    bool m_forceNativeVideo{ false };
    int m_mediaRetryCount{ 0 };
    int m_treeScanCount{ 0 };

    std::vector<WatchedHost> m_watchedHosts;
    std::vector<winrt::Windows::Media::Playback::MediaPlayer> m_mediaPlayers;
    std::vector<winrt::Windows::UI::Xaml::FrameworkElement> m_playerVisuals;
    std::vector<winrt::Windows::UI::Xaml::Shapes::Rectangle> m_dimLayers;
    std::vector<winrt::Windows::UI::Xaml::Controls::Image> m_bgImages;
    std::vector<std::shared_ptr<FrameServerSurface>> m_frameServers;
    std::vector<std::shared_ptr<LockSceneSurface>> m_sceneSurfaces;
    std::unique_ptr<LockStudioOverlay> m_studioOverlay;
    winrt::Windows::UI::Xaml::FrameworkElement m_studioVisual{ nullptr };
    void ApplyLockScreenStudioLayout();

    bool m_windowVisible{ true };
    bool m_lifecycleHooked{ false };
    winrt::event_token m_suspendingToken{};
    winrt::event_token m_resumingToken{};
    winrt::event_token m_visChangedToken{};
    winrt::event_token m_energyToken{};
    winrt::Windows::UI::Core::CoreWindow m_coreWindow{ nullptr };
    winrt::Windows::UI::Xaml::DispatcherTimer m_trimTimer{ nullptr };
    winrt::Windows::UI::Xaml::DispatcherTimer m_treeScanTimer{ nullptr };
    winrt::Windows::UI::Xaml::DispatcherTimer m_retryTimer{ nullptr };
};

class TapSite : public winrt::implements<TapSite, IObjectWithSite>
{
public:
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override;
    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override;

private:
    winrt::com_ptr<IUnknown> m_site;
    winrt::com_ptr<VisualTreeWatcher> m_watcher;
};

} // namespace Pryslo
