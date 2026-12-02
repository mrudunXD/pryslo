#pragma once

#include "../common/AmbientAudioSynth.h"
#include "../common/Config.h"
#include "../common/InteractiveSceneRenderer.h"
#include "../common/JsonConfig.h"
#include "../common/SceneCatalog.h"
#include "../common/TaskbarStyler.h"
#include "../common/WallpaperColorExtractor.h"
#include "DesktopEnvironment.h"
#include "DesktopOverlay.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Pryslo {

struct DesktopHost {
    HWND parentWnd = nullptr;
    HWND insertAfter = nullptr;
    bool isRaisedDesktop = false;
};

class MonitorVideoHost {
public:
    MonitorVideoHost(HMONITOR hMon, RECT monRect, std::wstring deviceName, bool isPrimary,
                     RECT overlayAnchorRect, float dpiScale, HWND controlHwnd);
    ~MonitorVideoHost();

    MonitorVideoHost(const MonitorVideoHost&) = delete;
    MonitorVideoHost& operator=(const MonitorVideoHost&) = delete;

    bool Initialize(
        const DesktopHost& host,
        const PrysloConfig& cfg,
        const std::wstring& videoPath,
        bool loopVideo);

    void UpdateSettings(const PrysloConfig& cfg, const std::wstring& videoPath, bool loopVideo);
    void ReassertZOrder(const DesktopHost& host);
    void SetPaused(bool paused);
    void SetOledBlackout(bool blackout);
    void SetExternalMute(bool extMute);
    void Shutdown();

    HMONITOR Monitor() const { return m_hMon; }
    RECT Rect() const { return m_monRect; }
    const std::wstring& DeviceName() const { return m_deviceName; }
    bool IsPaused() const { return m_paused.load(); }
    ULONGLONG LastRenderHeartbeatMs() const { return m_lastRenderHeartbeatMs.load(); }
    COLORREF LatestAccent() const { return m_latestAccent.load(); }
    void TogglePomodoro() { if (m_overlay) m_overlay->TogglePomodoro(); }

private:
    bool CreateHostWindow(const DesktopHost& host);
    bool InitD3DAndDComp(bool hardwareDecode, bool preferIntegratedGpu);
    bool CreateSwapChainAndDimLayer(double dimOpacity);
    bool UpdateDimLayer(double dimOpacity);
    bool InitMediaEngine(const std::wstring& videoPath, const SurfaceSettings& surf, bool loopVideo);
    bool ApplySource(const std::wstring& srcPath, const SurfaceSettings& surf, bool loopVideo);
    void MaybeStartAsyncTranscode(const std::wstring& srcPath);
    void StopTranscodeThread();
    void ComputeVideoRects(UINT vidW, UINT vidH, const std::wstring& stretch, MFVideoNormalizedRect& outNormSrc, RECT& outDstRect) const;
    void StartRenderThread();
    void StopRenderThread();
    static DWORD WINAPI RenderThreadEntry(LPVOID param);
    void RenderLoop();

    HMONITOR m_hMon = nullptr;
    RECT m_monRect{};
    RECT m_overlayAnchorRect{};
    float m_dpiScale = 1.0f;
    HWND m_controlHwnd = nullptr;
    std::wstring m_deviceName;
    bool m_isPrimary = false;

    std::wstring m_videoPath;
    std::wstring m_loadedMediaPath;
    std::wstring m_stretch = L"fill";
    bool m_loopVideo = true;
    bool m_muted = true;
    double m_volume = 0.0;
    double m_playbackSpeed = 1.0;
    bool m_hardwareDecode = true;

    std::atomic<double> m_dimOpacity{ 0.0 };
    std::atomic<double> m_effectiveDimOpacity{ -1.0 };
    std::atomic<int> m_targetFps{ 0 };
    std::atomic<double> m_trimStartSec{ 0.0 };
    std::atomic<double> m_trimEndSec{ 0.0 };
    std::atomic<double> m_loopFadeSec{ 0.0 };
    std::atomic<double> m_parallaxStrength{ 0.0 };
    std::atomic<bool> m_oledBlackout{ false };
    std::atomic<bool> m_oledPixelShift{ false };
    std::atomic<bool> m_externalMuted{ false };
    std::atomic<bool> m_chameleonEnabled{ false };
    std::atomic<COLORREF> m_latestAccent{ RGB(10, 132, 255) };
    WallpaperColorExtractor m_colorExtractor;

    float m_curParallaxX = 0.0f;
    float m_curParallaxY = 0.0f;
    float m_appliedParallaxX = 99.0f;
    float m_appliedParallaxY = 99.0f;
    float m_appliedParallaxStrength = -1.0f;

    HWND m_hWnd = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_d3dContext;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<IDCompositionDevice> m_dcompDevice;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_rootVisual;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_videoVisual;
    Microsoft::WRL::ComPtr<IDCompositionMatrixTransform> m_parallaxXform;
    bool m_parallaxTransformAttached = false;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_dimVisual;
    Microsoft::WRL::ComPtr<IDCompositionSurface> m_dimSurface;
    Microsoft::WRL::ComPtr<IMFMediaEngine> m_mediaEngine;
    std::unique_ptr<InteractiveSceneRenderer> m_sceneRenderer;
    std::unique_ptr<DesktopIconTracker> m_iconTracker;
    std::unique_ptr<WasapiSpectrumCapture> m_sceneAudio;
    SceneId m_activeSceneId = SceneId::None;
    bool m_sceneUsesAudio = false;
    bool m_sceneUsesIcons = false;
    std::unique_ptr<DesktopOverlayRenderer> m_overlay;

    std::mutex m_mediaMtx;
    std::mutex m_dcompMtx;

    std::atomic<bool> m_transcodeCancel{ false };
    std::thread m_transcodeThread;

    HANDLE m_renderThread = nullptr;
    HANDLE m_wakeEvent = nullptr;
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_paused{ false };
    std::atomic<ULONGLONG> m_lastRenderHeartbeatMs{ 0 };
};

class DesktopEngineManager {
public:
    DesktopEngineManager() = default;
    ~DesktopEngineManager();

    void SetControlWindow(HWND hwnd) { m_controlHwnd = hwnd; }
    bool Start();
    void Stop();
    void ReloadConfig();
    void OnDisplayChanged();
    void OnWallpaperSettingChanged();
    void OnSessionLockChanged(bool locked);
    void OnRemoteSessionChanged(bool remote);
    void OnDisplayPowerChanged(bool displayOn);
    void EvaluatePauseAndOcclusion();
    void ToggleManualPause();
    bool IsManualPaused() const { return m_manualPaused; }
    void NextPlaylistTrack();
    void ToggleDesktopIcons();
    void TogglePomodoro();
    bool AreIconsHidden() const { return m_iconsManualHidden || m_iconsHiddenByPryslo; }

private:
    DesktopHost DiscoverDesktopHost();
    std::wstring ResolveVideoForMonitor(const std::wstring& devName, size_t idx);
    bool ShouldLoopDesktopVideo() const;

    HWND m_controlHwnd = nullptr;
    PrysloConfig m_cfg;
    FILETIME m_lastConfigWrite{};
    ULONGLONG m_lastConfigCheckTick = 0;
    std::vector<std::unique_ptr<MonitorVideoHost>> m_hosts;
    TaskbarStyler m_taskbarStyler;
    AmbientAudioSynth m_ambientSynth;
    bool m_iconsHiddenByPryslo = false;
    bool m_iconsManualHidden = false;
    bool m_sessionLocked = false;
    bool m_remoteSession = false;
    bool m_displayOn = true;
    bool m_manualPaused = false;
    bool m_inStart = false;
    ULONGLONG m_lastRetryTick = 0;
    ULONGLONG m_lastTrackSwitchTick = 0;
    ULONGLONG m_lastHeavyCheckTick = 0;
    bool m_cachedAppPause = false;
    bool m_cachedExtMute = false;
    size_t m_playlistIdx = 0;
    std::wstring m_currentVirtualDesktopId;
    std::wstring m_lastPauseReason;
};

// Triggered by render watchdog when a D3D11/DXGI/MF driver call refuses to unblock
void RequestDesktopSelfRestart();

} // namespace Pryslo
