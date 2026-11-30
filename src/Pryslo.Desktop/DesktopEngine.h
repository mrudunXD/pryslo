#pragma once

#include "../common/Config.h"
#include "../common/JsonConfig.h"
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
#include <vector>

namespace Pryslo {

struct DesktopHost {
    HWND parentWnd = nullptr;
    HWND insertAfter = nullptr;
    bool isRaisedDesktop = false;
};

class MonitorVideoHost {
public:
    MonitorVideoHost(HMONITOR hMon, RECT monRect, std::wstring deviceName, bool isPrimary);
    ~MonitorVideoHost();

    MonitorVideoHost(const MonitorVideoHost&) = delete;
    MonitorVideoHost& operator=(const MonitorVideoHost&) = delete;

    bool Initialize(
        const DesktopHost& host,
        const PrysloConfig& cfg,
        const std::wstring& videoPath);

    void UpdateSettings(const PrysloConfig& cfg, const std::wstring& videoPath);
    void SetPaused(bool paused);
    void SetOledBlackout(bool blackout);
    void SetExternalMute(bool extMute);
    void Shutdown();

    HMONITOR Monitor() const { return m_hMon; }
    RECT Rect() const { return m_monRect; }
    const std::wstring& DeviceName() const { return m_deviceName; }
    bool IsPaused() const { return m_paused.load(); }

private:
    bool CreateHostWindow(const DesktopHost& host);
    bool InitD3DAndDComp(bool hardwareDecode, bool preferIntegratedGpu);
    bool CreateSwapChainAndDimLayer(double dimOpacity);
    bool UpdateDimLayer(double dimOpacity);
    bool InitMediaEngine(const std::wstring& videoPath, const SurfaceSettings& surf);
    void ComputeVideoRects(UINT vidW, UINT vidH, MFVideoNormalizedRect& outNormSrc, RECT& outDstRect) const;
    void StartRenderThread();
    void StopRenderThread();
    static DWORD WINAPI RenderThreadEntry(LPVOID param);
    void RenderLoop();

    HMONITOR m_hMon = nullptr;
    RECT m_monRect{};
    std::wstring m_deviceName;
    bool m_isPrimary = false;
    std::wstring m_videoPath;
    std::wstring m_stretch = L"fill";
    double m_dimOpacity = 0.0;
    double m_playbackSpeed = 1.0;
    bool m_muted = true;
    double m_volume = 0.0;
    bool m_hardwareDecode = true;
    int m_targetFps = 0;
    std::atomic<double> m_trimStartSec{ 0.0 };
    std::atomic<double> m_trimEndSec{ 0.0 };
    std::atomic<double> m_loopFadeSec{ 0.0 };
    std::atomic<double> m_parallaxStrength{ 0.0 };
    std::atomic<bool> m_oledBlackout{ false };
    std::atomic<bool> m_oledPixelShift{ false };
    std::atomic<bool> m_externalMuted{ false };
    double m_effectiveDimOpacity = -1.0;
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
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_dimVisual;
    Microsoft::WRL::ComPtr<IDCompositionSurface> m_dimSurface;
    Microsoft::WRL::ComPtr<IMFMediaEngine> m_mediaEngine;
    std::unique_ptr<DesktopOverlayRenderer> m_overlay;
    std::mutex m_dcompMtx;

    HANDLE m_renderThread = nullptr;
    HANDLE m_wakeEvent = nullptr;
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_paused{ false };
};

class DesktopEngineManager {
public:
    DesktopEngineManager() = default;
    ~DesktopEngineManager();

    bool Start();
    void Stop();
    void ReloadConfig();
    void OnDisplayChanged();
    void OnSessionLockChanged(bool locked);
    void OnRemoteSessionChanged(bool remote);
    void OnDisplayPowerChanged(bool displayOn);
    void EvaluatePauseAndOcclusion();
    void ToggleManualPause();
    bool IsManualPaused() const { return m_manualPaused; }
    void NextPlaylistTrack();

private:
    DesktopHost DiscoverDesktopHost();
    std::wstring ResolveVideoForMonitor(const std::wstring& devName, size_t idx);

    PrysloConfig m_cfg;
    std::vector<std::unique_ptr<MonitorVideoHost>> m_hosts;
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
};

} // namespace Pryslo
