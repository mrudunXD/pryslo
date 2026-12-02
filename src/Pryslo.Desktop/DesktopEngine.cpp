#include "DesktopEngine.h"
#include "../common/VideoPicker.h"
#include "../common/VirtualDesktopHelper.h"

#include <dxgi1_6.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <cmath>
#include <algorithm>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shlwapi.lib")

using Microsoft::WRL::ComPtr;

namespace Pryslo {

static void DesktopLog(const wchar_t* msg)
{
    LogToFile(kDesktopLogPath, L"Desktop", msg);
}

static float QueryMonitorDpiScale(HMONITOR hMon)
{
    using PFN_GetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int /* MONITOR_DPI_TYPE */, UINT*, UINT*);
    static PFN_GetDpiForMonitor s_fn = []() -> PFN_GetDpiForMonitor {
        HMODULE hMod = GetModuleHandleW(L"shcore.dll");
        if (!hMod) hMod = LoadLibraryW(L"shcore.dll");
        return hMod ? reinterpret_cast<PFN_GetDpiForMonitor>(GetProcAddress(hMod, "GetDpiForMonitor")) : nullptr;
    }();
    UINT dx = 96, dy = 96;
    if (s_fn && hMon && SUCCEEDED(s_fn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) {
        return std::clamp(static_cast<float>(dx) / 96.0f, 1.0f, 4.0f);
    }
    return 1.0f;
}

class MediaEngineNotify final : public IMFMediaEngineNotify {
public:
    MediaEngineNotify(HWND controlHwnd, bool notifyEnd)
        : m_ref(1), m_controlHwnd(controlHwnd), m_notifyEnd(notifyEnd) {}

    void SetNotifyEnd(bool notify) { m_notifyEnd.store(notify); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG c = InterlockedDecrement(&m_ref);
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1, DWORD /*param2*/) override
    {
        if (event == MF_MEDIA_ENGINE_EVENT_ERROR) {
            wchar_t buf[128]{};
            swprintf_s(buf, L"IMFMediaEngine error event: err=%llu", static_cast<unsigned long long>(param1));
            DesktopLog(buf);
        } else if (event == MF_MEDIA_ENGINE_EVENT_ENDED && m_notifyEnd.load() && m_controlHwnd) {
            PostMessageW(m_controlHwnd, WM_PRYSLO_NEXT_TRACK, 0, 0);
        }
        return S_OK;
    }

private:
    LONG m_ref;
    HWND m_controlHwnd = nullptr;
    std::atomic<bool> m_notifyEnd{ false };
};

// ============================================================================
// Screen-Matched Video Cache Helpers (mtime+size keyed, aspect-preserving)
// ============================================================================

struct ScreenCacheProbe {
    bool needsTranscode = false;
    UINT32 dstW = 0;
    UINT32 dstH = 0;
    UINT32 fpsNum = 30;
    UINT32 fpsDen = 1;
    std::wstring cachePath;
};

static ScreenCacheProbe ProbeScreenMatchedCache(const std::wstring& srcPath, long monW, long monH)
{
    ScreenCacheProbe out;
    if (srcPath.empty() || monW <= 0 || monH <= 0) return out;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(srcPath.c_str(), GetFileExInfoStandard, &fad)) {
        return out;
    }

    UINT32 vidW = 0, vidH = 0;
    {
        ComPtr<IMFSourceReader> probe;
        if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, &probe))) return out;
        ComPtr<IMFMediaType> nat;
        if (FAILED(probe->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nat))) return out;
        MFGetAttributeSize(nat.Get(), MF_MT_FRAME_SIZE, &vidW, &vidH);
        MFGetAttributeRatio(nat.Get(), MF_MT_FRAME_RATE, &out.fpsNum, &out.fpsDen);
        if (out.fpsNum == 0 || out.fpsDen == 0) { out.fpsNum = 30; out.fpsDen = 1; }
    }

    if (vidW == 0 || vidH == 0) return out;
    if (vidW <= static_cast<UINT32>(monW) + 64 && vidH <= static_cast<UINT32>(monH) + 64) {
        return out;
    }

    // Downscale proportionally while preserving the source video's exact aspect ratio
    double scale = std::min(static_cast<double>(monW) / static_cast<double>(vidW),
                            static_cast<double>(monH) / static_cast<double>(vidH));
    scale = std::clamp(scale, 0.1, 1.0);
    UINT32 dstW = std::max(2U, static_cast<UINT32>(std::lround(vidW * scale)) & ~1U);
    UINT32 dstH = std::max(2U, static_cast<UINT32>(std::lround(vidH * scale)) & ~1U);

    wchar_t localApp[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) == 0) return out;
    std::wstring cacheDir = std::wstring(localApp) + L"\\Pryslo\\cache";
    CreateDirectoryW((std::wstring(localApp) + L"\\Pryslo").c_str(), nullptr);
    CreateDirectoryW(cacheDir.c_str(), nullptr);

    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    for (wchar_t c : srcPath) mix(static_cast<uint64_t>(towlower(c)));
    mix(fad.nFileSizeLow);
    mix(fad.nFileSizeHigh);
    mix(fad.ftLastWriteTime.dwLowDateTime);
    mix(fad.ftLastWriteTime.dwHighDateTime);

    wchar_t dstPath[MAX_PATH]{};
    swprintf_s(dstPath, L"%s\\%016llX_%ux%u.mp4", cacheDir.c_str(), static_cast<unsigned long long>(h), dstW, dstH);

    out.needsTranscode = true;
    out.dstW = dstW;
    out.dstH = dstH;
    out.cachePath = dstPath;
    return out;
}

static bool TranscodeScreenMatchedFile(
    const std::wstring& srcPath,
    const ScreenCacheProbe& spec,
    const std::atomic<bool>& cancelFlag)
{
    if (!spec.needsTranscode || spec.cachePath.empty() || spec.dstW < 2 || spec.dstH < 2) return false;
    if (GetFileAttributesW(spec.cachePath.c_str()) != INVALID_FILE_ATTRIBUTES) return true;

    std::wstring tmpPath = spec.cachePath + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L".mp4";
    DeleteFileW(tmpPath.c_str());

    ComPtr<IMFAttributes> rAttr;
    MFCreateAttributes(&rAttr, 1);
    rAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), rAttr.Get(), &reader))) return false;

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    ComPtr<IMFMediaType> rType;
    MFCreateMediaType(&rType);
    rType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(rType.Get(), MF_MT_FRAME_SIZE, spec.dstW, spec.dstH);
    rType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rType.Get()))) {
        return false;
    }

    ComPtr<IMFSinkWriter> writer;
    if (FAILED(MFCreateSinkWriterFromURL(tmpPath.c_str(), nullptr, nullptr, &writer))) return false;

    ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, 6000000);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, spec.dstW, spec.dstH);
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, spec.fpsNum, spec.fpsDen);
    MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    DWORD streamIdx = 0;
    if (FAILED(writer->AddStream(outType.Get(), &streamIdx))) { DeleteFileW(tmpPath.c_str()); return false; }

    ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, spec.dstW, spec.dstH);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, spec.fpsNum, spec.fpsDen);
    MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (FAILED(writer->SetInputMediaType(streamIdx, inType.Get(), nullptr)) ||
        FAILED(writer->BeginWriting()))
    {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    bool wrote = false;
    while (!cancelFlag.load()) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample))) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (sample && SUCCEEDED(writer->WriteSample(streamIdx, sample.Get()))) wrote = true;
    }

    if (cancelFlag.load() || !wrote || FAILED(writer->Finalize()) ||
        !MoveFileExW(tmpPath.c_str(), spec.cachePath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

static HRESULT SetMediaEngineSourceBuffered(IMFMediaEngine* engine, const std::wstring& videoPath)
{
    if (!engine || videoPath.empty()) return E_INVALIDARG;

    wchar_t uriBuf[1024]{};
    DWORD uriLen = ARRAYSIZE(uriBuf);
    BSTR bstrSrc = nullptr;
    if (SUCCEEDED(UrlCreateFromPathW(videoPath.c_str(), uriBuf, &uriLen, 0))) {
        bstrSrc = SysAllocString(uriBuf);
    } else {
        bstrSrc = SysAllocString(videoPath.c_str());
    }

    // Buffer videos <= 32 MB into RAM so looping avoids disk I/O without double-copying huge 4K clips
    HRESULT hr = E_FAIL;
    HANDLE hFile = CreateFileW(videoPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(hFile, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart <= 32LL * 1024LL * 1024LL) {
            std::vector<BYTE> buf(static_cast<size_t>(fsz.QuadPart));
            DWORD got = 0;
            if (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got == buf.size()) {
                ComPtr<IStream> memStream;
                memStream.Attach(SHCreateMemStream(buf.data(), got));
                buf.clear();
                buf.shrink_to_fit();
                if (memStream) {
                    ComPtr<IMFByteStream> mfStream;
                    ComPtr<IMFMediaEngineEx> engineEx;
                    if (SUCCEEDED(MFCreateMFByteStreamOnStream(memStream.Get(), &mfStream)) &&
                        SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engineEx))))
                    {
                        ComPtr<IMFAttributes> bsAttrs;
                        if (SUCCEEDED(mfStream.As(&bsAttrs))) {
                            bsAttrs->SetString(MF_BYTESTREAM_ORIGIN_NAME, videoPath.c_str());
                        }
                        hr = engineEx->SetSourceFromByteStream(mfStream.Get(), bstrSrc);
                    }
                }
            }
        }
        CloseHandle(hFile);
    }

    if (FAILED(hr)) {
        hr = engine->SetSource(bstrSrc);
    }
    SysFreeString(bstrSrc);
    return hr;
}

// ============================================================================
// MonitorVideoHost
// ============================================================================

MonitorVideoHost::MonitorVideoHost(
    HMONITOR hMon,
    RECT monRect,
    std::wstring deviceName,
    bool isPrimary,
    RECT overlayAnchorRect,
    float dpiScale,
    HWND controlHwnd)
    : m_hMon(hMon)
    , m_monRect(monRect)
    , m_overlayAnchorRect(overlayAnchorRect)
    , m_dpiScale(dpiScale)
    , m_controlHwnd(controlHwnd)
    , m_deviceName(std::move(deviceName))
    , m_isPrimary(isPrimary)
{
    m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

MonitorVideoHost::~MonitorVideoHost()
{
    Shutdown();
    if (m_wakeEvent) {
        CloseHandle(m_wakeEvent);
        m_wakeEvent = nullptr;
    }
}

bool MonitorVideoHost::Initialize(
    const DesktopHost& host,
    const PrysloConfig& cfg,
    const std::wstring& videoPath,
    bool loopVideo)
{
    const auto& activeSurf = cfg.desktopExtra.syncWithLock ? cfg.lock : cfg.desktop;

    m_videoPath = videoPath;
    m_stretch = activeSurf.stretch;
    m_loopVideo = loopVideo;
    double dimOp = std::clamp(activeSurf.dimOpacity, 0.0, 0.85);
    m_dimOpacity.store(dimOp);
    m_playbackSpeed = std::clamp(activeSurf.playbackSpeed, 0.25, 4.0);
    m_muted = activeSurf.muted || (cfg.desktopExtra.audioPrimaryOnly && !m_isPrimary);
    m_volume = std::clamp(activeSurf.volume, 0.0, 1.0);
    m_hardwareDecode = activeSurf.hardwareDecode;
    m_trimStartSec.store(std::max(0.0, activeSurf.trimStartSec));
    m_trimEndSec.store(std::max(0.0, activeSurf.trimEndSec));
    m_loopFadeSec.store(std::clamp(activeSurf.loopFadeSec, 0.0, 2.0));
    m_parallaxStrength.store(std::clamp(cfg.desktopExtra.parallaxStrength, 0.0, 1.0));
    m_oledPixelShift.store(cfg.desktopExtra.oledPixelShift);

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);
    bool onBattery = (sps.ACLineStatus == 0);
    int fps = activeSurf.fpsCap;
    if (onBattery && cfg.power.batteryFpsCap > 0 && (fps == 0 || cfg.power.batteryFpsCap < fps)) {
        fps = cfg.power.batteryFpsCap;
    }
    m_targetFps.store(fps);

    if (!CreateHostWindow(host)) return false;
    if (!InitD3DAndDComp(m_hardwareDecode, cfg.desktopExtra.preferIntegratedGpu)) return false;
    if (!CreateSwapChainAndDimLayer(dimOp)) return false;

    {
        std::lock_guard<std::mutex> lk(m_mediaMtx);
        if (!ApplySource(m_videoPath, activeSurf, m_loopVideo)) return false;
    }

    m_chameleonEnabled.store(cfg.desktopExtra.chameleonAccent);
    const bool wantOverlay = cfg.desktopExtra.widgetEnabled || cfg.desktopExtra.visualizerEnabled ||
                             cfg.desktopExtra.nowPlayingWidget || cfg.desktopExtra.pomodoroEnabled;
    if (m_isPrimary && wantOverlay) {
        int anchorX = m_overlayAnchorRect.left - m_monRect.left;
        int anchorY = m_overlayAnchorRect.top - m_monRect.top;
        int anchorW = std::max(1L, m_overlayAnchorRect.right - m_overlayAnchorRect.left);
        int anchorH = std::max(1L, m_overlayAnchorRect.bottom - m_overlayAnchorRect.top);
        m_overlay = std::make_unique<DesktopOverlayRenderer>();
        if (m_overlay->Initialize(m_d3dDevice.Get(), m_dcompDevice.Get(), m_rootVisual.Get(),
            anchorX, anchorY, anchorW, anchorH, m_dpiScale))
        {
            m_overlay->Configure(
                cfg.desktopExtra.widgetEnabled,
                cfg.desktopExtra.widgetShowClock,
                cfg.desktopExtra.widgetShowStats,
                cfg.desktopExtra.visualizerEnabled,
                cfg.desktopExtra.visualizerOpacity,
                cfg.desktopExtra.nowPlayingWidget,
                cfg.desktopExtra.pomodoroEnabled,
                cfg.desktopExtra.pomodoroWorkMin,
                cfg.desktopExtra.pomodoroBreakMin,
                cfg.desktopExtra.ambientSound,
                cfg.desktopExtra.chameleonAccent);
        } else {
            m_overlay.reset();
        }
    }

    StartRenderThread();
    return true;
}

bool MonitorVideoHost::CreateHostWindow(const DesktopHost& host)
{
    static const wchar_t* kWndClass = L"PrysloDesktopVideoSurface";
    static bool s_reg = false;
    if (!s_reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kWndClass;
        RegisterClassExW(&wc);
        s_reg = true;
    }

    int w = m_monRect.right - m_monRect.left;
    int h = m_monRect.bottom - m_monRect.top;

    POINT topLeft{ m_monRect.left, m_monRect.top };
    if (host.parentWnd) {
        ScreenToClient(host.parentWnd, &topLeft);
    }

    DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    DWORD style = WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS;

    m_hWnd = CreateWindowExW(
        exStyle,
        kWndClass,
        L"PrysloSurface",
        style,
        topLeft.x, topLeft.y, w, h,
        host.parentWnd,
        nullptr,
        GetModuleHandleW(nullptr),
        nullptr);

    if (!m_hWnd) {
        wchar_t buf[128]{};
        swprintf_s(buf, L"CreateWindowExW failed: %lu", GetLastError());
        DesktopLog(buf);
        return false;
    }

    ReassertZOrder(host);
    return true;
}

void MonitorVideoHost::ReassertZOrder(const DesktopHost& host)
{
    if (!m_hWnd || !IsWindow(m_hWnd)) return;
    int w = m_monRect.right - m_monRect.left;
    int h = m_monRect.bottom - m_monRect.top;
    POINT topLeft{ m_monRect.left, m_monRect.top };
    if (host.parentWnd) {
        ScreenToClient(host.parentWnd, &topLeft);
    }
    SetWindowPos(
        m_hWnd,
        host.insertAfter ? host.insertAfter : HWND_TOP,
        topLeft.x, topLeft.y, w, h,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

bool MonitorVideoHost::InitD3DAndDComp(bool hardwareDecode, bool preferIntegratedGpu)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (hardwareDecode) flags |= D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    D3D_FEATURE_LEVEL flOut{};
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1
    };

    ComPtr<IDXGIAdapter1> prefAdapter;
    if (preferIntegratedGpu) {
        ComPtr<IDXGIFactory6> factory6;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory6)))) {
            factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&prefAdapter));
        }
    }

    HRESULT hr = E_FAIL;
    if (prefAdapter) {
        hr = D3D11CreateDevice(
            prefAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_d3dDevice, &flOut, &m_d3dContext);
        if (FAILED(hr) && hardwareDecode) {
            hr = D3D11CreateDevice(
                prefAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                &m_d3dDevice, &flOut, &m_d3dContext);
        }
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_d3dDevice, &flOut, &m_d3dContext);
    }

    if (FAILED(hr) && hardwareDecode) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_d3dDevice, &flOut, &m_d3dContext);
    }
    if (FAILED(hr)) return false;

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_d3dDevice.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    if (hardwareDecode) {
        UINT resetToken = 0;
        if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, &m_dxgiManager))) {
            m_dxgiManager->ResetDevice(m_d3dDevice.Get(), resetToken);
        }
    }

    ComPtr<IDXGIDevice1> dxgiDev1;
    if (SUCCEEDED(m_d3dDevice.As(&dxgiDev1))) {
        dxgiDev1->SetMaximumFrameLatency(2);
    }

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(m_d3dDevice.As(&dxgiDev))) return false;

    if (FAILED(DCompositionCreateDevice(dxgiDev.Get(), IID_PPV_ARGS(&m_dcompDevice)))) {
        return false;
    }

    if (FAILED(m_dcompDevice->CreateTargetForHwnd(m_hWnd, TRUE, &m_dcompTarget))) {
        return false;
    }

    return true;
}

bool MonitorVideoHost::CreateSwapChainAndDimLayer(double dimOpacity)
{
    int w = std::max(1L, m_monRect.right - m_monRect.left);
    int h = std::max(1L, m_monRect.bottom - m_monRect.top);

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(m_d3dDevice.As(&dxgiDev))) return false;
    if (FAILED(dxgiDev->GetAdapter(&adapter))) return false;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = static_cast<UINT>(w);
    scDesc.Height = static_cast<UINT>(h);
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    if (FAILED(factory->CreateSwapChainForComposition(m_d3dDevice.Get(), &scDesc, nullptr, &m_swapChain))) {
        return false;
    }

    if (FAILED(m_dcompDevice->CreateVisual(&m_rootVisual))) return false;
    if (FAILED(m_dcompDevice->CreateVisual(&m_videoVisual))) return false;
    if (FAILED(m_dcompDevice->CreateVisual(&m_dimVisual))) return false;

    m_videoVisual->SetContent(m_swapChain.Get());
    m_rootVisual->AddVisual(m_videoVisual.Get(), FALSE, nullptr);
    m_rootVisual->AddVisual(m_dimVisual.Get(), TRUE, m_videoVisual.Get());

    m_dcompDevice->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &m_dimSurface);
    m_parallaxTransformAttached = false;
    m_dcompDevice->CreateMatrixTransform(&m_parallaxXform);
    UpdateDimLayer(dimOpacity);

    m_dcompTarget->SetRoot(m_rootVisual.Get());
    m_dcompDevice->Commit();
    return true;
}

bool MonitorVideoHost::UpdateDimLayer(double dimOpacity)
{
    if (!m_dimSurface || !m_dimVisual || !m_dcompDevice) return false;

    int w = std::max(1L, m_monRect.right - m_monRect.left);
    int h = std::max(1L, m_monRect.bottom - m_monRect.top);
    BYTE alpha = static_cast<BYTE>(std::clamp(dimOpacity, 0.0, 1.0) * 255.0);
    m_effectiveDimOpacity.store(dimOpacity);

    ComPtr<ID3D11Texture2D> surfTex;
    POINT offset{};
    if (SUCCEEDED(m_dimSurface->BeginDraw(nullptr, IID_PPV_ARGS(&surfTex), &offset))) {
        D3D11_BOX box{ static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
                        static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1 };
        UINT32 bgra = (static_cast<UINT32>(alpha) << 24);
        m_d3dContext->UpdateSubresource(surfTex.Get(), 0, &box, &bgra, 4, 0);
        m_dimSurface->EndDraw();
    }

    ComPtr<IDCompositionScaleTransform> scale;
    if (SUCCEEDED(m_dcompDevice->CreateScaleTransform(&scale))) {
        scale->SetScaleX(static_cast<float>(w));
        scale->SetScaleY(static_cast<float>(h));
        m_dimVisual->SetTransform(scale.Get());
    }
    m_dimVisual->SetContent(m_dimSurface.Get());
    m_dcompDevice->Commit();
    return true;
}

void MonitorVideoHost::StopTranscodeThread()
{
    m_transcodeCancel.store(true);
    if (m_transcodeThread.joinable()) {
        m_transcodeThread.join();
    }
}

void MonitorVideoHost::MaybeStartAsyncTranscode(const std::wstring& srcPath)
{
    StopTranscodeThread();
    long monW = std::max(1L, m_monRect.right - m_monRect.left);
    long monH = std::max(1L, m_monRect.bottom - m_monRect.top);
    ScreenCacheProbe spec = ProbeScreenMatchedCache(srcPath, monW, monH);
    if (!spec.needsTranscode || GetFileAttributesW(spec.cachePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return;
    }

    m_transcodeCancel.store(false);
    HWND notifyWnd = m_controlHwnd;
    m_transcodeThread = std::thread([this, srcPath, spec, notifyWnd]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (TranscodeScreenMatchedFile(srcPath, spec, m_transcodeCancel) && !m_transcodeCancel.load()) {
            std::lock_guard<std::mutex> lk(m_mediaMtx);
            if (!m_transcodeCancel.load() &&
                m_activeSceneId == SceneId::None &&
                _wcsicmp(m_videoPath.c_str(), srcPath.c_str()) == 0 &&
                m_mediaEngine &&
                _wcsicmp(m_loadedMediaPath.c_str(), spec.cachePath.c_str()) != 0)
            {
                if (SUCCEEDED(SetMediaEngineSourceBuffered(m_mediaEngine.Get(), spec.cachePath))) {
                    m_loadedMediaPath = spec.cachePath;
                    if (!m_paused.load()) m_mediaEngine->Play();
                }
            }
        }
        CoUninitialize();
        (void)notifyWnd;
    });
}

bool MonitorVideoHost::InitMediaEngine(const std::wstring& videoPath, const SurfaceSettings& surf, bool loopVideo)
{
    if (videoPath.empty() || GetFileAttributesW(videoPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    ComPtr<IMFMediaEngineClassFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return false;

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 4);

    ComPtr<MediaEngineNotify> notify;
    notify.Attach(new MediaEngineNotify(m_controlHwnd, m_isPrimary && !loopVideo));
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (m_dxgiManager) {
        attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, m_dxgiManager.Get());
    }

    hr = factory->CreateInstance(0, attrs.Get(), &m_mediaEngine);
    if (FAILED(hr)) return false;

    m_mediaEngine->SetLoop(loopVideo ? TRUE : FALSE);
    m_mediaEngine->SetAutoPlay(TRUE);
    bool effMuted = m_muted || m_externalMuted.load();
    m_mediaEngine->SetMuted(effMuted ? TRUE : FALSE);
    m_mediaEngine->SetVolume(effMuted ? 0.0 : std::clamp(surf.volume, 0.0, 1.0));
    m_mediaEngine->SetPlaybackRate(std::clamp(surf.playbackSpeed, 0.25, 4.0));

    long monW = std::max(1L, m_monRect.right - m_monRect.left);
    long monH = std::max(1L, m_monRect.bottom - m_monRect.top);
    ScreenCacheProbe spec = ProbeScreenMatchedCache(videoPath, monW, monH);
    std::wstring effectivePath = (spec.needsTranscode && GetFileAttributesW(spec.cachePath.c_str()) != INVALID_FILE_ATTRIBUTES)
        ? spec.cachePath
        : videoPath;

    hr = SetMediaEngineSourceBuffered(m_mediaEngine.Get(), effectivePath);
    if (FAILED(hr)) return false;

    m_loadedMediaPath = effectivePath;
    m_mediaEngine->Play();
    return true;
}

bool MonitorVideoHost::ApplySource(const std::wstring& srcPath, const SurfaceSettings& surf, bool loopVideo)
{
    if (const auto* scene = FindSceneByUri(srcPath)) {
        if (m_mediaEngine) {
            m_mediaEngine->Pause();
            m_mediaEngine->Shutdown();
            m_mediaEngine.Reset();
        }
        m_loadedMediaPath.clear();
        if (!m_sceneRenderer) {
            m_sceneRenderer = std::make_unique<InteractiveSceneRenderer>();
            if (!m_sceneRenderer->Initialize(m_d3dDevice.Get(), m_d3dContext.Get())) {
                m_sceneRenderer.reset();
                return false;
            }
        }
        bool effMuted = m_muted || m_externalMuted.load();
        m_sceneRenderer->SetScene(scene->id);
        m_sceneRenderer->SetSpeed(static_cast<float>(surf.playbackSpeed));
        m_sceneRenderer->SetSynthSoundEnabled(!effMuted && !m_paused.load(), static_cast<float>(m_volume));
        m_activeSceneId = scene->id;
        m_sceneUsesAudio = scene->usesAudio;
        m_sceneUsesIcons = scene->usesIcons;
        m_videoPath = srcPath;

        if (m_sceneUsesIcons && !m_iconTracker) {
            m_iconTracker = std::make_unique<DesktopIconTracker>();
        }
        if (m_sceneUsesAudio && !m_sceneAudio) {
            m_sceneAudio = std::make_unique<WasapiSpectrumCapture>();
        }
        if (m_sceneAudio) {
            m_sceneAudio->SetActive(m_sceneUsesAudio && !m_paused.load());
        }
        {
            std::lock_guard<std::mutex> lock(m_dcompMtx);
            if (!m_oledBlackout.load()) {
                UpdateDimLayer(m_dimOpacity.load());
            }
        }
        return true;
    }

    m_activeSceneId = SceneId::None;
    m_sceneUsesAudio = false;
    m_sceneUsesIcons = false;
    if (m_sceneAudio) {
        m_sceneAudio->SetActive(false);
    }

    if (!m_mediaEngine) {
        if (!InitMediaEngine(srcPath, surf, loopVideo)) return false;
    } else {
        long monW = std::max(1L, m_monRect.right - m_monRect.left);
        long monH = std::max(1L, m_monRect.bottom - m_monRect.top);
        ScreenCacheProbe spec = ProbeScreenMatchedCache(srcPath, monW, monH);
        std::wstring effectivePath = (spec.needsTranscode && GetFileAttributesW(spec.cachePath.c_str()) != INVALID_FILE_ATTRIBUTES)
            ? spec.cachePath
            : srcPath;
        m_mediaEngine->SetLoop(loopVideo ? TRUE : FALSE);
        SetMediaEngineSourceBuffered(m_mediaEngine.Get(), effectivePath);
        m_loadedMediaPath = effectivePath;
    }
    m_videoPath = srcPath;
    if (!m_paused.load() && m_mediaEngine) {
        m_mediaEngine->Play();
    }
    MaybeStartAsyncTranscode(srcPath);
    return true;
}

void MonitorVideoHost::UpdateSettings(const PrysloConfig& cfg, const std::wstring& videoPath, bool loopVideo)
{
    const auto& activeSurf = cfg.desktopExtra.syncWithLock ? cfg.lock : cfg.desktop;

    double newDim = std::clamp(activeSurf.dimOpacity, 0.0, 0.85);
    m_trimStartSec.store(std::max(0.0, activeSurf.trimStartSec));
    m_trimEndSec.store(std::max(0.0, activeSurf.trimEndSec));
    m_loopFadeSec.store(std::clamp(activeSurf.loopFadeSec, 0.0, 2.0));
    m_parallaxStrength.store(std::clamp(cfg.desktopExtra.parallaxStrength, 0.0, 1.0));
    m_oledPixelShift.store(cfg.desktopExtra.oledPixelShift);

    {
        std::lock_guard<std::mutex> lock(m_dcompMtx);
        if (std::abs(m_dimOpacity.load() - newDim) > 0.005) {
            m_dimOpacity.store(newDim);
            if (!m_oledBlackout.load()) {
                UpdateDimLayer(newDim);
            }
        }
        m_chameleonEnabled.store(cfg.desktopExtra.chameleonAccent);
        const bool wantOverlay = cfg.desktopExtra.widgetEnabled || cfg.desktopExtra.visualizerEnabled ||
                                 cfg.desktopExtra.nowPlayingWidget || cfg.desktopExtra.pomodoroEnabled;
        if (m_isPrimary && wantOverlay) {
            if (!m_overlay) {
                int anchorX = m_overlayAnchorRect.left - m_monRect.left;
                int anchorY = m_overlayAnchorRect.top - m_monRect.top;
                int anchorW = std::max(1L, m_overlayAnchorRect.right - m_overlayAnchorRect.left);
                int anchorH = std::max(1L, m_overlayAnchorRect.bottom - m_overlayAnchorRect.top);
                m_overlay = std::make_unique<DesktopOverlayRenderer>();
                if (!m_overlay->Initialize(m_d3dDevice.Get(), m_dcompDevice.Get(), m_rootVisual.Get(),
                    anchorX, anchorY, anchorW, anchorH, m_dpiScale))
                {
                    m_overlay.reset();
                }
            }
            if (m_overlay) {
                m_overlay->Configure(
                    cfg.desktopExtra.widgetEnabled,
                    cfg.desktopExtra.widgetShowClock,
                    cfg.desktopExtra.widgetShowStats,
                    cfg.desktopExtra.visualizerEnabled,
                    cfg.desktopExtra.visualizerOpacity,
                    cfg.desktopExtra.nowPlayingWidget,
                    cfg.desktopExtra.pomodoroEnabled,
                    cfg.desktopExtra.pomodoroWorkMin,
                    cfg.desktopExtra.pomodoroBreakMin,
                    cfg.desktopExtra.ambientSound,
                    cfg.desktopExtra.chameleonAccent);
            }
        } else if (m_overlay) {
            m_overlay->Shutdown();
            m_overlay.reset();
        }
    }

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);
    bool onBattery = (sps.ACLineStatus == 0);
    int fps = activeSurf.fpsCap;
    if (onBattery && cfg.power.batteryFpsCap > 0 && (fps == 0 || cfg.power.batteryFpsCap < fps)) {
        fps = cfg.power.batteryFpsCap;
    }
    m_targetFps.store(fps);

    bool sourceChanged = false;
    {
        std::lock_guard<std::mutex> lk(m_mediaMtx);
        m_stretch = activeSurf.stretch;
        m_loopVideo = loopVideo;
        m_muted = activeSurf.muted || (cfg.desktopExtra.audioPrimaryOnly && !m_isPrimary);
        m_volume = std::clamp(activeSurf.volume, 0.0, 1.0);
        m_playbackSpeed = std::clamp(activeSurf.playbackSpeed, 0.25, 4.0);

        if (!videoPath.empty() && _wcsicmp(videoPath.c_str(), m_videoPath.c_str()) != 0) {
            sourceChanged = true;
            ApplySource(videoPath, activeSurf, loopVideo);
        } else if (m_sceneRenderer && m_activeSceneId != SceneId::None) {
            bool effMuted = m_muted || m_externalMuted.load();
            m_sceneRenderer->SetSpeed(static_cast<float>(m_playbackSpeed));
            m_sceneRenderer->SetSynthSoundEnabled(!effMuted && !m_paused.load(), static_cast<float>(m_volume));
        }

        if (m_mediaEngine) {
            bool effMuted = m_muted || m_externalMuted.load();
            m_mediaEngine->SetLoop(loopVideo ? TRUE : FALSE);
            m_mediaEngine->SetMuted(effMuted ? TRUE : FALSE);
            m_mediaEngine->SetVolume(effMuted ? 0.0 : m_volume);
            m_mediaEngine->SetPlaybackRate(m_playbackSpeed);
        }
    }
    (void)sourceChanged;
}

void MonitorVideoHost::SetPaused(bool paused)
{
    bool prev = m_paused.exchange(paused);
    if (prev == paused) return;

    {
        std::lock_guard<std::mutex> lk(m_mediaMtx);
        if (m_sceneAudio) {
            m_sceneAudio->SetActive(!paused && m_activeSceneId != SceneId::None && m_sceneUsesAudio);
        }
        if (m_sceneRenderer) {
            bool effMuted = m_muted || m_externalMuted.load();
            m_sceneRenderer->SetSynthSoundEnabled(!effMuted && !paused, static_cast<float>(m_volume));
        }
        if (m_mediaEngine) {
            if (paused) {
                m_mediaEngine->Pause();
            } else {
                m_mediaEngine->Play();
            }
        }
    }
    if (!paused) {
        m_lastRenderHeartbeatMs.store(GetTickCount64());
    }
    if (m_wakeEvent) {
        SetEvent(m_wakeEvent);
    }
}

void MonitorVideoHost::SetOledBlackout(bool blackout)
{
    bool prev = m_oledBlackout.exchange(blackout);
    if (prev == blackout) return;
    std::lock_guard<std::mutex> lock(m_dcompMtx);
    UpdateDimLayer(blackout ? 1.0 : m_dimOpacity.load());
}

void MonitorVideoHost::SetExternalMute(bool extMute)
{
    bool prev = m_externalMuted.exchange(extMute);
    if (prev == extMute) return;
    std::lock_guard<std::mutex> lk(m_mediaMtx);
    bool effMuted = m_muted || extMute;
    if (m_sceneRenderer) {
        m_sceneRenderer->SetSynthSoundEnabled(!effMuted && !m_paused.load(), static_cast<float>(m_volume));
    }
    if (m_mediaEngine) {
        m_mediaEngine->SetMuted(effMuted ? TRUE : FALSE);
        m_mediaEngine->SetVolume(effMuted ? 0.0 : m_volume);
    }
}

void MonitorVideoHost::ComputeVideoRects(UINT vidW, UINT vidH, const std::wstring& stretch, MFVideoNormalizedRect& outNormSrc, RECT& outDstRect) const
{
    int dstW = std::max(1L, m_monRect.right - m_monRect.left);
    int dstH = std::max(1L, m_monRect.bottom - m_monRect.top);
    outNormSrc = { 0.0f, 0.0f, 1.0f, 1.0f };
    outDstRect = { 0, 0, dstW, dstH };

    if (vidW == 0 || vidH == 0 || stretch == L"stretch") return;

    double vidAspect = static_cast<double>(vidW) / static_cast<double>(vidH);
    double dstAspect = static_cast<double>(dstW) / static_cast<double>(dstH);

    if (stretch == L"fit") {
        if (vidAspect > dstAspect) {
            int scaledH = static_cast<int>(dstW / vidAspect);
            int padY = (dstH - scaledH) / 2;
            outDstRect = { 0, padY, dstW, padY + scaledH };
        } else {
            int scaledW = static_cast<int>(dstH * vidAspect);
            int padX = (dstW - scaledW) / 2;
            outDstRect = { padX, 0, padX + scaledW, dstH };
        }
    } else {
        if (vidAspect > dstAspect) {
            float keepW = static_cast<float>(dstAspect / vidAspect);
            float margin = (1.0f - keepW) * 0.5f;
            outNormSrc = { margin, 0.0f, 1.0f - margin, 1.0f };
        } else if (vidAspect < dstAspect) {
            float keepH = static_cast<float>(vidAspect / dstAspect);
            float margin = (1.0f - keepH) * 0.5f;
            outNormSrc = { 0.0f, margin, 1.0f, 1.0f - margin };
        }
    }
}

void MonitorVideoHost::StartRenderThread()
{
    m_lastRenderHeartbeatMs.store(GetTickCount64());
    m_running.store(true);
    m_renderThread = CreateThread(nullptr, 0, RenderThreadEntry, this, 0, nullptr);
}

void MonitorVideoHost::StopRenderThread()
{
    m_running.store(false);
    if (m_wakeEvent) SetEvent(m_wakeEvent);
    if (m_renderThread) {
        DWORD wr = WaitForSingleObject(m_renderThread, 3500);
        if (wr == WAIT_TIMEOUT) {
            DesktopLog(L"StopRenderThread timed out (>3500ms); requesting clean self-restart.");
            CloseHandle(m_renderThread);
            m_renderThread = nullptr;
            RequestDesktopSelfRestart();
            return;
        }
        CloseHandle(m_renderThread);
        m_renderThread = nullptr;
    }
}

DWORD WINAPI MonitorVideoHost::RenderThreadEntry(LPVOID param)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    reinterpret_cast<MonitorVideoHost*>(param)->RenderLoop();
    CoUninitialize();
    return 0;
}

void MonitorVideoHost::RenderLoop()
{
    HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!hTimer) {
        hTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    LARGE_INTEGER qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);

    const MFARGB blackBg{ 0, 0, 0, 255 };
    auto trimWorkingSet = [this]() {
        if (m_d3dDevice) {
            ComPtr<IDXGIDevice3> dxgi3;
            if (SUCCEEDED(m_d3dDevice.As(&dxgi3))) {
                dxgi3->Trim();
            }
        }
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    };

    ULONGLONG startTick = GetTickCount64();
    bool didWarmupTrim = false;
    bool didPauseTrim = false;
    int consecutiveErrors = 0;

    while (m_running.load()) {
        m_lastRenderHeartbeatMs.store(GetTickCount64());

        if (m_paused.load()) {
            if (!didPauseTrim) {
                {
                    std::lock_guard<std::mutex> lock(m_dcompMtx);
                    if (m_overlay) m_overlay->Tick(true);
                }
                trimWorkingSet();
                didPauseTrim = true;
            }
            WaitForSingleObject(m_wakeEvent, INFINITE);
            m_lastRenderHeartbeatMs.store(GetTickCount64());
            continue;
        }
        didPauseTrim = false;

        LARGE_INTEGER frameStart{};
        QueryPerformanceCounter(&frameStart);

        bool deviceLost = false;
        bool isSceneFrame = false;
        bool shouldPresent = false;
        ComPtr<IDXGISwapChain1> presentChain;
        {
            std::lock_guard<std::mutex> mediaLk(m_mediaMtx);
            if (!m_running.load()) break;

            if (m_activeSceneId != SceneId::None && m_sceneRenderer && m_swapChain) {
                isSceneFrame = true;
                float monW = static_cast<float>(std::max(1L, m_monRect.right - m_monRect.left));
                float monH = static_cast<float>(std::max(1L, m_monRect.bottom - m_monRect.top));

                POINT pt{};
                GetCursorPos(&pt);
                bool onMonitor = (pt.x >= m_monRect.left && pt.x < m_monRect.right &&
                                  pt.y >= m_monRect.top && pt.y < m_monRect.bottom);
                float curX = std::clamp((pt.x - m_monRect.left) / monW, 0.0f, 1.0f);
                float curY = std::clamp((pt.y - m_monRect.top) / monH, 0.0f, 1.0f);
                bool leftDown = false;
                if (onMonitor && ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0)) {
                    HWND hAt = WindowFromPoint(pt);
                    HWND hRoot = hAt ? GetAncestor(hAt, GA_ROOT) : nullptr;
                    wchar_t cls[64]{};
                    if (hRoot) GetClassNameW(hRoot, cls, ARRAYSIZE(cls));
                    if (!hAt || _wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
                        _wcsicmp(cls, L"PrysloDesktopHost") == 0)
                    {
                        leftDown = true;
                    }
                }

                if (m_sceneUsesIcons && m_iconTracker) {
                    m_iconTracker->PollIfDue(m_monRect, curX, curY, onMonitor);
                    const auto& icons = m_iconTracker->Icons();
                    m_sceneRenderer->SetIcons(
                        icons.empty() ? nullptr : reinterpret_cast<const float*>(icons.data()),
                        static_cast<int>(icons.size()),
                        m_iconTracker->HoverIndex());
                } else {
                    m_sceneRenderer->SetIcons(nullptr, 0, -1);
                }

                if (m_sceneUsesAudio && m_sceneAudio) {
                    const auto& bands = m_sceneAudio->SampleBands();
                    auto avgRange = [&](size_t a, size_t b) {
                        float sum = 0.0f;
                        for (size_t i = a; i < b && i < bands.size(); ++i) sum += bands[i];
                        return (b > a) ? (sum / static_cast<float>(b - a)) : 0.0f;
                    };
                    float bass = avgRange(0, 4);
                    float mid = avgRange(4, 13);
                    float treble = avgRange(13, 24);
                    float energy = bass * 0.50f + mid * 0.35f + treble * 0.15f;
                    m_sceneRenderer->SetAudio(bass, mid, treble, energy);
                } else {
                    m_sceneRenderer->SetAudio(0.0f, 0.0f, 0.0f, 0.0f);
                }

                ComPtr<ID3D11Texture2D> backBuf;
                HRESULT hrBuf = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf));
                if (hrBuf == DXGI_ERROR_DEVICE_REMOVED || hrBuf == DXGI_ERROR_DEVICE_RESET) {
                    deviceLost = true;
                } else if (SUCCEEDED(hrBuf) && backBuf) {
                    m_sceneRenderer->UpdateAndRender(
                        backBuf.Get(),
                        static_cast<UINT>(monW),
                        static_cast<UINT>(monH),
                        curX, curY, onMonitor, leftDown);
                    presentChain = m_swapChain;
                    shouldPresent = true;
                } else if (FAILED(hrBuf)) {
                    if (m_d3dDevice && m_d3dDevice->GetDeviceRemovedReason() != S_OK) {
                        deviceLost = true;
                    } else {
                        ++consecutiveErrors;
                    }
                }
            } else if (m_mediaEngine && m_swapChain) {
                double trimStart = m_trimStartSec.load();
                double trimEnd = m_trimEndSec.load();
                double fadeSec = m_loopFadeSec.load();
                double curT = m_mediaEngine->GetCurrentTime();
                double durT = m_mediaEngine->GetDuration();
                double endT = (trimEnd > trimStart + 0.1 && (durT <= 0.0 || trimEnd < durT)) ? trimEnd : durT;

                if (trimEnd > trimStart + 0.1 || trimStart > 0.05) {
                    if (curT < trimStart - 0.05) {
                        m_mediaEngine->SetCurrentTime(trimStart);
                        curT = trimStart;
                    } else if (trimEnd > trimStart + 0.1 && endT > trimStart + 0.1 && curT >= endT) {
                        if (!m_loopVideo && m_isPrimary && m_controlHwnd) {
                            PostMessageW(m_controlHwnd, WM_PRYSLO_NEXT_TRACK, 0, 0);
                        } else {
                            m_mediaEngine->SetCurrentTime(trimStart);
                            curT = trimStart;
                        }
                    }
                }

                if (!m_oledBlackout.load()) {
                    double baseDim = m_dimOpacity.load();
                    double targetDim = baseDim;
                    if (fadeSec > 0.05 && endT > trimStart + fadeSec + 0.2) {
                        double half = fadeSec * 0.5;
                        double distEnd = std::max(0.0, endT - curT);
                        double distStart = std::max(0.0, curT - trimStart);
                        double minDist = std::min(distEnd, distStart);
                        if (minDist < half) {
                            double t = 1.0 - (minDist / half);
                            targetDim = baseDim + (0.94 - baseDim) * (t * t);
                        }
                    }
                    if (std::abs(targetDim - m_effectiveDimOpacity.load()) > 0.01) {
                        std::lock_guard<std::mutex> lock(m_dcompMtx);
                        UpdateDimLayer(targetDim);
                    }
                }

                LONGLONG pts = 0;
                if (m_mediaEngine->OnVideoStreamTick(&pts) == S_OK) {
                    DWORD vw = 0, vh = 0;
                    m_mediaEngine->GetNativeVideoSize(&vw, &vh);

                    MFVideoNormalizedRect normSrc{};
                    RECT dstRect{};
                    ComputeVideoRects(vw, vh, m_stretch, normSrc, dstRect);

                    ComPtr<ID3D11Texture2D> backBuf;
                    HRESULT hrBuf = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf));
                    if (hrBuf == DXGI_ERROR_DEVICE_REMOVED || hrBuf == DXGI_ERROR_DEVICE_RESET) {
                        deviceLost = true;
                    } else if (SUCCEEDED(hrBuf) && backBuf) {
                        HRESULT hrXfer = m_mediaEngine->TransferVideoFrame(backBuf.Get(), &normSrc, &dstRect, &blackBg);
                        if (SUCCEEDED(hrXfer)) {
                            presentChain = m_swapChain;
                            shouldPresent = true;
                        } else if (hrXfer == DXGI_ERROR_DEVICE_REMOVED || hrXfer == DXGI_ERROR_DEVICE_RESET) {
                            deviceLost = true;
                        } else if (m_d3dDevice && m_d3dDevice->GetDeviceRemovedReason() != S_OK) {
                            deviceLost = true;
                        } else {
                            ++consecutiveErrors;
                        }
                    } else if (FAILED(hrBuf)) {
                        if (m_d3dDevice && m_d3dDevice->GetDeviceRemovedReason() != S_OK) {
                            deviceLost = true;
                        } else {
                            ++consecutiveErrors;
                        }
                    }
                }
            }
        }

        // Present outside m_mediaMtx so UI Pause/Settings/Shutdown never stall behind VSync/DWM
        bool occludedWait = false;
        if (shouldPresent && presentChain && !deviceLost) {
            HRESULT hrPres = presentChain->Present(1, 0);
            if (hrPres == DXGI_STATUS_OCCLUDED) {
                consecutiveErrors = 0;
                occludedWait = true;
            } else if (hrPres == DXGI_ERROR_DEVICE_REMOVED || hrPres == DXGI_ERROR_DEVICE_RESET) {
                deviceLost = true;
            } else if (FAILED(hrPres)) {
                if (m_d3dDevice && m_d3dDevice->GetDeviceRemovedReason() != S_OK) {
                    deviceLost = true;
                } else {
                    ++consecutiveErrors;
                }
            } else {
                consecutiveErrors = 0;
            }
        }

        if (!deviceLost && consecutiveErrors >= 5) {
            DesktopLog(L"RenderLoop hit 5 consecutive DXGI errors -> requesting host rebuild.");
            deviceLost = true;
        }

        m_lastRenderHeartbeatMs.store(GetTickCount64());

        if (deviceLost) {
            DesktopLog(L"DXGI device lost in MonitorVideoHost -> requesting host rebuild.");
            if (m_controlHwnd) PostMessageW(m_controlHwnd, WM_PRYSLO_REBUILD, 0, 0);
            break;
        }

        if (occludedWait) {
            if (m_wakeEvent) WaitForSingleObject(m_wakeEvent, 120);
            else Sleep(120);
            continue;
        }

        // Lightweight GPU-composited cursor parallax, OLED pixel-shift, and optional D2D1 overlay
        {
            float strength = static_cast<float>(m_parallaxStrength.load());
            bool doShift = m_oledPixelShift.load();
            float shiftX = 0.0f, shiftY = 0.0f;
            if (doShift) {
                double sec = static_cast<double>(GetTickCount64()) / 1000.0;
                shiftX = static_cast<float>(std::sin(sec * 0.105) * 3.0);
                shiftY = static_cast<float>(std::cos(sec * 0.082) * 3.0);
            }

            if ((strength > 0.01f || doShift) && m_dcompDevice && m_videoVisual) {
                float monW = static_cast<float>(std::max(1L, m_monRect.right - m_monRect.left));
                float monH = static_cast<float>(std::max(1L, m_monRect.bottom - m_monRect.top));
                if (strength > 0.01f) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    float nx = std::clamp(((pt.x - m_monRect.left) / monW) * 2.0f - 1.0f, -1.0f, 1.0f);
                    float ny = std::clamp(((pt.y - m_monRect.top) / monH) * 2.0f - 1.0f, -1.0f, 1.0f);
                    m_curParallaxX += (nx - m_curParallaxX) * 0.12f;
                    m_curParallaxY += (ny - m_curParallaxY) * 0.12f;
                } else {
                    m_curParallaxX = 0.0f;
                    m_curParallaxY = 0.0f;
                }

                if (doShift ||
                    std::abs(m_curParallaxX - m_appliedParallaxX) > 0.001f ||
                    std::abs(m_curParallaxY - m_appliedParallaxY) > 0.001f ||
                    std::abs(strength - m_appliedParallaxStrength) > 0.005f)
                {
                    m_appliedParallaxX = m_curParallaxX;
                    m_appliedParallaxY = m_curParallaxY;
                    m_appliedParallaxStrength = strength;

                    float sc = 1.0f + 0.06f * strength + (doShift ? 0.004f : 0.0f);
                    float tx = -m_curParallaxX * 0.028f * strength * monW - 0.5f * (sc - 1.0f) * monW + shiftX;
                    float ty = -m_curParallaxY * 0.028f * strength * monH - 0.5f * (sc - 1.0f) * monH + shiftY;
                    D2D_MATRIX_3X2_F mat = { sc, 0.0f, 0.0f, sc, tx, ty };

                    std::lock_guard<std::mutex> lock(m_dcompMtx);
                    if (!m_parallaxXform) {
                        m_dcompDevice->CreateMatrixTransform(&m_parallaxXform);
                    }
                    if (m_parallaxXform) {
                        m_parallaxXform->SetMatrix(mat);
                        if (!m_parallaxTransformAttached) {
                            m_videoVisual->SetTransform(m_parallaxXform.Get());
                            m_parallaxTransformAttached = true;
                        }
                        m_dcompDevice->Commit();
                    }
                }
            } else if (m_appliedParallaxStrength > 0.0f && m_dcompDevice && m_videoVisual) {
                m_appliedParallaxStrength = 0.0f;
                if (m_parallaxTransformAttached) {
                    std::lock_guard<std::mutex> lock(m_dcompMtx);
                    m_videoVisual->SetTransform(nullptr);
                    m_parallaxTransformAttached = false;
                    m_dcompDevice->Commit();
                }
            }

            {
                static ULONGLONG s_lastColorTick = 0;
                ULONGLONG nowC = GetTickCount64();
                if (m_isPrimary && m_chameleonEnabled.load() && (nowC - s_lastColorTick >= 2500)) {
                    s_lastColorTick = nowC;
                    COLORREF nextAcc = RGB(10, 132, 255);
                    if (m_sceneRenderer && m_activeSceneId != SceneId::None) {
                        nextAcc = WallpaperColorExtractor::SceneAccentForHour(m_activeSceneId);
                    } else if (m_swapChain && m_d3dDevice && m_d3dContext) {
                        ComPtr<ID3D11Texture2D> bb;
                        if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
                            nextAcc = m_colorExtractor.SampleTextureAccent(m_d3dDevice.Get(), m_d3dContext.Get(), bb.Get());
                        }
                    }
                    m_latestAccent.store(nextAcc);
                    if (m_overlay) m_overlay->SetAccentColor(nextAcc);
                }

                std::lock_guard<std::mutex> lock(m_dcompMtx);
                if (m_overlay) m_overlay->Tick(false);
            }
        }

        if (!didWarmupTrim && (GetTickCount64() - startTick >= 3000)) {
            didWarmupTrim = true;
            trimWorkingSet();
        }

        int fps = m_targetFps.load();
        if (fps <= 0) fps = 60;
        double targetIntervalMs = isSceneFrame
            ? std::clamp(1000.0 / static_cast<double>(fps), 4.0, 66.0)
            : std::clamp(1000.0 / static_cast<double>(fps * 2), 4.0, 20.0);

        // Account for time already spent (including VSync Present(1,0)) so 60fps scenes stay 60fps instead of halving to 30fps
        LARGE_INTEGER frameEnd{};
        QueryPerformanceCounter(&frameEnd);
        double elapsedMs = static_cast<double>(frameEnd.QuadPart - frameStart.QuadPart) * 1000.0 /
                           static_cast<double>(std::max(1LL, qpcFreq.QuadPart));
        double remainingMs = targetIntervalMs - elapsedMs;
        if (remainingMs >= 1.5) {
            DWORD waitMs = static_cast<DWORD>(remainingMs);
            if (hTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(remainingMs * 10000.0);
                SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE);
                HANDLE waits[2] = { hTimer, m_wakeEvent };
                WaitForMultipleObjects(2, waits, FALSE, waitMs + 5);
            } else {
                Sleep(waitMs);
            }
        }
    }

    if (hTimer) CloseHandle(hTimer);
}

void MonitorVideoHost::Shutdown()
{
    StopTranscodeThread();
    StopRenderThread();

    {
        std::lock_guard<std::mutex> lk(m_mediaMtx);
        if (m_sceneAudio) {
            m_sceneAudio->SetActive(false);
            m_sceneAudio.reset();
        }
        if (m_sceneRenderer) {
            m_sceneRenderer->Shutdown();
            m_sceneRenderer.reset();
        }
        if (m_iconTracker) {
            m_iconTracker->Shutdown();
            m_iconTracker.reset();
        }
        if (m_mediaEngine) {
            m_mediaEngine->Shutdown();
            m_mediaEngine.Reset();
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_dcompMtx);
        if (m_overlay) {
            m_overlay->Shutdown();
            m_overlay.reset();
        }
        m_dimSurface.Reset();
        m_dimVisual.Reset();
        m_parallaxXform.Reset();
        m_parallaxTransformAttached = false;
        m_videoVisual.Reset();
        m_rootVisual.Reset();
        m_dcompTarget.Reset();
        m_dcompDevice.Reset();
    }
    m_swapChain.Reset();
    m_dxgiManager.Reset();
    m_d3dContext.Reset();
    m_d3dDevice.Reset();

    if (m_hWnd) {
        DestroyWindow(m_hWnd);
        m_hWnd = nullptr;
    }
}

// ============================================================================
// DesktopEngineManager
// ============================================================================

DesktopEngineManager::~DesktopEngineManager()
{
    Stop();
}

DesktopHost DesktopEngineManager::DiscoverDesktopHost()
{
    DesktopHost dh{};
    HWND hProgman = FindWindowW(L"Progman", L"Program Manager");
    if (!hProgman) hProgman = FindWindowW(L"Progman", nullptr);
    if (!hProgman) return dh;

    DWORD_PTR res = 0;
    SendMessageTimeoutW(hProgman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &res);

    HWND hDefView = FindWindowExW(hProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (hDefView) {
        dh.parentWnd = hProgman;
        dh.insertAfter = hDefView;
        dh.isRaisedDesktop = true;
        DesktopLog(L"Detected Windows 11 RaisedDesktop topology (Progman -> SHELLDLL_DefView).");
        return dh;
    }

    SendMessageTimeoutW(hProgman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &res);

    struct SearchCtx { HWND workerTarget = nullptr; } ctx;
    EnumWindows([](HWND hTop, LPARAM lp) -> BOOL {
        if (FindWindowExW(hTop, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) {
            auto* c = reinterpret_cast<SearchCtx*>(lp);
            c->workerTarget = FindWindowExW(nullptr, hTop, L"WorkerW", nullptr);
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.workerTarget) {
        dh.parentWnd = ctx.workerTarget;
        dh.insertAfter = HWND_TOP;
        dh.isRaisedDesktop = false;
        DesktopLog(L"Detected classic WorkerW sibling desktop topology.");
    } else {
        dh.parentWnd = hProgman;
        dh.insertAfter = HWND_BOTTOM;
        DesktopLog(L"Fallback parenting onto Progman.");
    }
    return dh;
}

bool DesktopEngineManager::ShouldLoopDesktopVideo() const
{
    const auto& surf = m_cfg.desktopExtra.syncWithLock ? m_cfg.lock : m_cfg.desktop;
    if (surf.sourceMode != L"folder" || surf.folderPath.empty()) return true;
    if (surf.playlistIntervalSec > 0 || surf.playlistOrder == L"fixed") return true;
    auto files = EnumerateFolderVideos(surf.folderPath);
    return files.size() <= 1;
}

std::wstring DesktopEngineManager::ResolveVideoForMonitor(const std::wstring& devName, size_t idx)
{
    if (m_cfg.desktopExtra.syncWithLock) {
        return PickPlaylistVideo(m_cfg.lock, m_playlistIdx, false);
    }

    auto isValidSource = [](const std::wstring& p) {
        return !p.empty() && (IsSceneUri(p) || GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES);
    };

    auto it = m_cfg.desktopExtra.monitorVideos.find(devName);
    if (it != m_cfg.desktopExtra.monitorVideos.end() && isValidSource(it->second))
    {
        return it->second;
    }

    if (!m_currentVirtualDesktopId.empty()) {
        for (const auto& [vdId, vdPath] : m_cfg.desktopExtra.virtualDesktopVideos) {
            if (_wcsicmp(vdId.c_str(), m_currentVirtualDesktopId.c_str()) == 0 &&
                isValidSource(vdPath))
            {
                return vdPath;
            }
        }
    }

    std::wstring path = PickPlaylistVideo(m_cfg.desktop, m_playlistIdx, false);
    if (path.empty() && GetFileAttributesW(kDesktopVideoPath) != INVALID_FILE_ATTRIBUTES) {
        path = kDesktopVideoPath;
    }
    (void)idx;
    return path;
}

bool DesktopEngineManager::Start()
{
    if (m_inStart) return false;
    struct StartGuard {
        bool& flag;
        explicit StartGuard(bool& f) : flag(f) { flag = true; }
        ~StartGuard() { flag = false; }
    } guard(m_inStart);

    Stop();
    m_cfg = LoadConfig();
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(kConfigPath, GetFileExInfoStandard, &fad)) {
            m_lastConfigWrite = fad.ftLastWriteTime;
        }
    }
    m_currentVirtualDesktopId = GetCurrentVirtualDesktopId();
    if (!m_cfg.desktop.enabled && !m_cfg.desktopExtra.syncWithLock) {
        DesktopLog(L"Desktop engine disabled in config.");
        return true;
    }

    DesktopHost host = DiscoverDesktopHost();
    if (!host.parentWnd) {
        DesktopLog(L"Failed to locate Progman/WorkerW.");
        return false;
    }

    struct MonEntry { HMONITOR hMon; RECT rc; std::wstring dev; bool primary; float dpiScale; };
    std::vector<MonEntry> monitors;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            auto* list = reinterpret_cast<std::vector<MonEntry>*>(lp);
            list->push_back({ hMon, mi.rcMonitor, mi.szDevice, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0,
                              QueryMonitorDpiScale(hMon) });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&monitors));

    bool loopVideo = ShouldLoopDesktopVideo();

    if (m_cfg.desktopExtra.spanMonitors && monitors.size() > 1) {
        RECT unionRc = monitors[0].rc;
        RECT primRc = monitors[0].rc;
        HMONITOR primMon = monitors[0].hMon;
        float primDpi = monitors[0].dpiScale;
        for (size_t i = 0; i < monitors.size(); ++i) {
            if (i > 0) UnionRect(&unionRc, &unionRc, &monitors[i].rc);
            if (monitors[i].primary) {
                primMon = monitors[i].hMon;
                primRc = monitors[i].rc;
                primDpi = monitors[i].dpiScale;
            }
        }
        std::wstring video = ResolveVideoForMonitor(L"SPAN", 0);
        if (!video.empty()) {
            auto player = std::make_unique<MonitorVideoHost>(primMon, unionRc, L"SPAN", true, primRc, primDpi, m_controlHwnd);
            if (player->Initialize(host, m_cfg, video, loopVideo)) {
                m_hosts.push_back(std::move(player));
            }
        }
    } else {
        for (size_t i = 0; i < monitors.size(); ++i) {
            std::wstring video = ResolveVideoForMonitor(monitors[i].dev, i);
            if (video.empty()) continue;

            auto player = std::make_unique<MonitorVideoHost>(
                monitors[i].hMon, monitors[i].rc, monitors[i].dev, monitors[i].primary,
                monitors[i].rc, monitors[i].dpiScale, m_controlHwnd);
            if (player->Initialize(host, m_cfg, video, loopVideo)) {
                wchar_t msg[512]{};
                swprintf_s(msg, L"Monitor '%s' (%ldx%ld) playing '%s'.",
                    monitors[i].dev.c_str(),
                    monitors[i].rc.right - monitors[i].rc.left,
                    monitors[i].rc.bottom - monitors[i].rc.top,
                    video.c_str());
                DesktopLog(msg);
                m_hosts.push_back(std::move(player));
            }
        }
    }

    m_lastTrackSwitchTick = GetTickCount64();
    EvaluatePauseAndOcclusion();
    return true;
}

void DesktopEngineManager::Stop()
{
    m_taskbarStyler.RestoreDefault();
    m_ambientSynth.Shutdown();
    if (m_iconsHiddenByPryslo || m_iconsManualHidden) {
        DesktopIconTracker::SetDesktopIconsVisible(true);
        m_iconsHiddenByPryslo = false;
        m_iconsManualHidden = false;
    }
    m_hosts.clear();
}

void DesktopEngineManager::ToggleDesktopIcons()
{
    bool currentlyVisible = DesktopIconTracker::AreDesktopIconsVisible();
    m_iconsManualHidden = currentlyVisible;
    m_iconsHiddenByPryslo = false;
    DesktopIconTracker::SetDesktopIconsVisible(!currentlyVisible);
}

void DesktopEngineManager::TogglePomodoro()
{
    for (auto& h : m_hosts) {
        h->TogglePomodoro();
    }
}

void DesktopEngineManager::ReloadConfig()
{
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(kConfigPath, GetFileExInfoStandard, &fad)) {
            m_lastConfigWrite = fad.ftLastWriteTime;
        }
    }
    PrysloConfig next = LoadConfig();
    const auto& curSurf = m_cfg.desktopExtra.syncWithLock ? m_cfg.lock : m_cfg.desktop;
    const auto& nxtSurf = next.desktopExtra.syncWithLock ? next.lock : next.desktop;

    bool needRebuild = (next.desktop.enabled != m_cfg.desktop.enabled) ||
                       (next.desktopExtra.syncWithLock != m_cfg.desktopExtra.syncWithLock) ||
                       (nxtSurf.hardwareDecode != curSurf.hardwareDecode) ||
                       (next.desktopExtra.preferIntegratedGpu != m_cfg.desktopExtra.preferIntegratedGpu) ||
                       (next.desktopExtra.spanMonitors != m_cfg.desktopExtra.spanMonitors) ||
                       (m_hosts.empty() && (next.desktop.enabled || next.desktopExtra.syncWithLock));
    m_cfg = next;

    if (needRebuild) {
        if (FindWindowW(L"Progman", nullptr) != nullptr || !m_hosts.empty()) {
            Start();
        }
        return;
    }

    bool loopVideo = ShouldLoopDesktopVideo();
    for (size_t i = 0; i < m_hosts.size(); ++i) {
        std::wstring vid = ResolveVideoForMonitor(m_hosts[i]->DeviceName(), i);
        m_hosts[i]->UpdateSettings(m_cfg, vid, loopVideo);
    }
    EvaluatePauseAndOcclusion();
}

void DesktopEngineManager::OnDisplayChanged()
{
    DesktopLog(L"Display topology changed -> rebuilding monitor hosts.");
    Start();
}

void DesktopEngineManager::OnWallpaperSettingChanged()
{
    if (m_hosts.empty()) return;
    DesktopHost host = DiscoverDesktopHost();
    if (!host.parentWnd) return;
    for (auto& h : m_hosts) {
        h->ReassertZOrder(host);
    }
}

void DesktopEngineManager::OnSessionLockChanged(bool locked)
{
    m_sessionLocked = locked;
    EvaluatePauseAndOcclusion();
}

void DesktopEngineManager::OnRemoteSessionChanged(bool remote)
{
    m_remoteSession = remote;
    EvaluatePauseAndOcclusion();
}

void DesktopEngineManager::OnDisplayPowerChanged(bool displayOn)
{
    m_displayOn = displayOn;
    EvaluatePauseAndOcclusion();
}

void DesktopEngineManager::ToggleManualPause()
{
    m_manualPaused = !m_manualPaused;
    EvaluatePauseAndOcclusion();
}

void DesktopEngineManager::NextPlaylistTrack()
{
    const auto& surf = m_cfg.desktopExtra.syncWithLock ? m_cfg.lock : m_cfg.desktop;
    PickPlaylistVideo(surf, m_playlistIdx, true);
    m_lastTrackSwitchTick = GetTickCount64();
    bool loopVideo = ShouldLoopDesktopVideo();
    for (size_t i = 0; i < m_hosts.size(); ++i) {
        std::wstring vid = ResolveVideoForMonitor(m_hosts[i]->DeviceName(), i);
        m_hosts[i]->UpdateSettings(m_cfg, vid, loopVideo);
    }
    EvaluatePauseAndOcclusion();
}

static bool IsAnyPauseAppRunning(const std::wstring& pauseAppsCsv)
{
    if (pauseAppsCsv.empty()) return false;
    std::vector<std::wstring> targets;
    size_t start = 0;
    while (start < pauseAppsCsv.size()) {
        size_t end = pauseAppsCsv.find_first_of(L",;", start);
        if (end == std::wstring::npos) end = pauseAppsCsv.size();
        std::wstring tok = pauseAppsCsv.substr(start, end - start);
        size_t a = tok.find_first_not_of(L" \t\r\n");
        size_t b = tok.find_last_not_of(L" \t\r\n");
        if (a != std::wstring::npos && b != std::wstring::npos) {
            targets.push_back(tok.substr(a, b - a + 1));
        }
        start = end + 1;
    }
    if (targets.empty()) return false;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool matched = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            for (const auto& t : targets) {
                if (_wcsicmp(pe.szExeFile, t.c_str()) == 0) {
                    matched = true;
                    break;
                }
            }
            if (matched) break;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return matched;
}

static bool IsShellOrOverlayClass(const wchar_t* cls)
{
    return _wcsicmp(cls, L"Progman") == 0 ||
           _wcsicmp(cls, L"WorkerW") == 0 ||
           _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
           _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           _wcsicmp(cls, L"EdgeUiInputWndClass") == 0 ||
           _wcsicmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
           _wcsicmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
           _wcsicmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0 ||
           _wcsicmp(cls, L"PopupHost") == 0 ||
           _wcsicmp(cls, L"ForegroundStaging") == 0 ||
           _wcsicmp(cls, L"Shell_InputSwitchTopLevelWindow") == 0 ||
           _wcsicmp(cls, L"PrysloDesktopVideoSurface") == 0;
}

static bool IsForegroundWindowFullscreen()
{
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) return false;

    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return false;

    LONG_PTR ex = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return false;
    if ((ex & WS_EX_LAYERED) && (ex & WS_EX_NOACTIVATE)) return false;

    wchar_t cls[128]{};
    GetClassNameW(fg, cls, ARRAYSIZE(cls));
    if (IsShellOrOverlayClass(cls)) return false;

    HMONITOR hMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
    if (!hMon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) return false;

    RECT wndRc{};
    if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &wndRc, sizeof(wndRc)))) {
        GetWindowRect(fg, &wndRc);
    }
    RECT inter{};
    if (!IntersectRect(&inter, &wndRc, &mi.rcMonitor)) return false;

    double monArea = static_cast<double>(std::max(1L, mi.rcMonitor.right - mi.rcMonitor.left)) *
                     static_cast<double>(std::max(1L, mi.rcMonitor.bottom - mi.rcMonitor.top));
    double interArea = static_cast<double>(std::max(0L, inter.right - inter.left)) *
                       static_cast<double>(std::max(0L, inter.bottom - inter.top));
    return (interArea / monArea) >= 0.90;
}

static bool IsOtherAudioSessionActive()
{
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        return false;
    }
    ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev))) {
        return false;
    }
    ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(mgr.GetAddressOf()))))
    {
        return false;
    }
    ComPtr<IAudioSessionEnumerator> sesEnum;
    if (FAILED(mgr->GetSessionEnumerator(&sesEnum))) {
        return false;
    }
    int count = 0;
    sesEnum->GetCount(&count);
    DWORD selfPid = GetCurrentProcessId();
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(sesEnum->GetSession(i, &ctrl)) || !ctrl) continue;
        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(ctrl->GetState(&state)) || state != AudioSessionStateActive) continue;

        ComPtr<IAudioSessionControl2> ctrl2;
        if (SUCCEEDED(ctrl.As(&ctrl2))) {
            DWORD pid = 0;
            if (SUCCEEDED(ctrl2->GetProcessId(&pid)) && pid == selfPid) continue;
        }
        ComPtr<IAudioMeterInformation> meter;
        float peak = 0.0f;
        if (SUCCEEDED(ctrl.As(&meter)) && SUCCEEDED(meter->GetPeakValue(&peak)) && peak > 0.002f) {
            return true;
        }
    }
    return false;
}

void DesktopEngineManager::EvaluatePauseAndOcclusion()
{
    if (m_inStart) return;

    // Poll config.json timestamp (~1Hz) so updates from Session 0 service or elevated/unelevated callers always apply
    ULONGLONG nowTick = GetTickCount64();
    if (m_lastConfigCheckTick == 0 || nowTick - m_lastConfigCheckTick >= 1000) {
        m_lastConfigCheckTick = nowTick;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(kConfigPath, GetFileExInfoStandard, &fad)) {
            if (fad.ftLastWriteTime.dwLowDateTime != m_lastConfigWrite.dwLowDateTime ||
                fad.ftLastWriteTime.dwHighDateTime != m_lastConfigWrite.dwHighDateTime)
            {
                ReloadConfig();
                return;
            }
        }
    }

    if (m_hosts.empty()) {
        if ((m_cfg.desktop.enabled || m_cfg.desktopExtra.syncWithLock) &&
            (m_lastRetryTick == 0 || nowTick - m_lastRetryTick >= 2000) &&
            FindWindowW(L"Progman", nullptr) != nullptr)
        {
            m_lastRetryTick = nowTick;
            Start();
        }
        return;
    }

    // Watchdog: if any active (unpaused) render thread stopped updating its heartbeat for >= 4.5s, rebuild hosts
    for (const auto& h : m_hosts) {
        if (!h->IsPaused()) {
            ULONGLONG lastHb = h->LastRenderHeartbeatMs();
            if (lastHb > 0 && nowTick > lastHb && (nowTick - lastHb) >= 4500) {
                DesktopLog(L"Render watchdog detected stalled frame loop (>=4500ms); rebuilding hosts.");
                m_lastPauseReason.clear();
                Start();
                return;
            }
        }
    }

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);
    bool onBattery = (sps.ACLineStatus == 0);
    bool batterySaver = (sps.SystemStatusFlag == 1);

    if (!m_cfg.desktopExtra.virtualDesktopVideos.empty()) {
        std::wstring curVd = GetCurrentVirtualDesktopId();
        if (!curVd.empty() && _wcsicmp(curVd.c_str(), m_currentVirtualDesktopId.c_str()) != 0) {
            m_currentVirtualDesktopId = curVd;
            bool loopVideo = ShouldLoopDesktopVideo();
            for (size_t i = 0; i < m_hosts.size(); ++i) {
                std::wstring vid = ResolveVideoForMonitor(m_hosts[i]->DeviceName(), i);
                m_hosts[i]->UpdateSettings(m_cfg, vid, loopVideo);
            }
        }
    }

    bool oledIdle = false;
    if (m_cfg.desktopExtra.oledIdleMinutes > 0) {
        LASTINPUTINFO lii{};
        lii.cbSize = sizeof(lii);
        if (GetLastInputInfo(&lii)) {
            DWORD idleMs = GetTickCount() - lii.dwTime;
            if (idleMs >= static_cast<DWORD>(m_cfg.desktopExtra.oledIdleMinutes) * 60000UL) {
                oledIdle = true;
            }
        }
    }
    for (auto& h : m_hosts) h->SetOledBlackout(oledIdle);

    if (m_lastHeavyCheckTick == 0 || nowTick - m_lastHeavyCheckTick >= 1500) {
        m_lastHeavyCheckTick = nowTick;
        m_cachedAppPause = IsAnyPauseAppRunning(m_cfg.desktopExtra.pauseApps);
        m_cachedExtMute = m_cfg.desktopExtra.autoMuteOnOtherAudio && !m_cfg.desktop.muted && IsOtherAudioSessionActive();
    }

    bool extMute = m_cfg.desktopExtra.autoMuteOnOtherAudio && !m_cfg.desktop.muted && m_cachedExtMute;
    for (auto& h : m_hosts) h->SetExternalMute(extMute);

    std::wstring pauseReason;
    if (oledIdle) pauseReason = L"paused:oled";
    else if (m_manualPaused) pauseReason = L"paused:manual";
    else if (m_sessionLocked) pauseReason = L"paused:locked";
    else if (m_remoteSession) pauseReason = L"paused:remote";
    else if (m_cfg.power.pauseOnDisplayOff && !m_displayOn) pauseReason = L"paused:displayOff";
    else if (m_cfg.power.pauseOnBatterySaver && batterySaver) pauseReason = L"paused:batterySaver";
    else if (m_cfg.power.pauseOnBattery && onBattery) pauseReason = L"paused:battery";

    bool globalPause = !pauseReason.empty();

    if (!globalPause && m_cfg.desktopExtra.pauseOnFullscreen) {
        QUERY_USER_NOTIFICATION_STATE quns{};
        if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
            if (quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE ||
                (quns == QUNS_BUSY && IsForegroundWindowFullscreen()))
            {
                globalPause = true;
                pauseReason = L"paused:fullscreen";
            }
        }
    }

    if (!globalPause && !m_cfg.desktopExtra.pauseApps.empty() && m_cachedAppPause) {
        globalPause = true;
        pauseReason = L"paused:pauseApp";
    }

    if (globalPause) {
        if (pauseReason != m_lastPauseReason) {
            m_lastPauseReason = pauseReason;
            DesktopLog((L"Desktop playback state -> " + pauseReason).c_str());
        }
        for (auto& h : m_hosts) h->SetPaused(true);
        m_ambientSynth.Configure(m_cfg.desktopExtra.ambientSound, m_cfg.desktopExtra.ambientVolume, true);
        COLORREF accent = m_hosts.empty() ? RGB(10, 132, 255) : m_hosts[0]->LatestAccent();
        m_taskbarStyler.Apply(m_cfg.desktopExtra.taskbarStyle, m_cfg.desktopExtra.taskbarDynamicOpaque, true, accent);
        return;
    }

    const auto& activeSurf = m_cfg.desktopExtra.syncWithLock ? m_cfg.lock : m_cfg.desktop;
    if (activeSurf.sourceMode == L"folder" && activeSurf.playlistIntervalSec > 0) {
        if (nowTick - m_lastTrackSwitchTick >= static_cast<ULONGLONG>(activeSurf.playlistIntervalSec) * 1000ULL) {
            NextPlaylistTrack();
            return;
        }
    }

    // Per-monitor & 8x6 grid multi-window occlusion scan (handles cross-monitor windows & SPAN mode)
    struct OccTarget {
        RECT workRc;
        bool occluded = false;
        uint64_t gridMask = 0;
    };
    struct OccCtx {
        std::vector<OccTarget> targets;
        std::vector<size_t> targetToHost;
        bool checkMax;
    } ctx;
    ctx.checkMax = m_cfg.desktopExtra.pauseOnMaximized;

    if (ctx.checkMax) {
        bool hasSpan = (m_hosts.size() == 1 && m_hosts[0]->DeviceName() == L"SPAN");
        if (hasSpan) {
            struct SpanAddCtx { OccCtx* occ; } sc{ &ctx };
            EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hMon, &mi)) {
                    auto* s = reinterpret_cast<SpanAddCtx*>(lp);
                    s->occ->targets.push_back({ mi.rcWork, false, 0 });
                    s->occ->targetToHost.push_back(0);
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&sc));
        } else {
            for (size_t i = 0; i < m_hosts.size(); ++i) {
                RECT workRc = m_hosts[i]->Rect();
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (m_hosts[i]->Monitor() && GetMonitorInfoW(m_hosts[i]->Monitor(), &mi)) {
                    workRc = mi.rcWork;
                }
                ctx.targets.push_back({ workRc, false, 0 });
                ctx.targetToHost.push_back(i);
            }
        }

        EnumWindows([](HWND hWnd, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) return TRUE;

            LONG_PTR ex = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
            if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) return TRUE;
            if ((ex & WS_EX_LAYERED) && (ex & WS_EX_NOACTIVATE)) return TRUE;

            if (ex & WS_EX_LAYERED) {
                BYTE alpha = 255;
                DWORD flags = 0;
                if (GetLayeredWindowAttributes(hWnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha < 25) {
                    return TRUE;
                }
            }

            BOOL cloaked = FALSE;
            DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            if (cloaked) return TRUE;

            wchar_t cls[128]{};
            GetClassNameW(hWnd, cls, ARRAYSIZE(cls));
            if (IsShellOrOverlayClass(cls)) return TRUE;

            RECT wndRc{};
            if (FAILED(DwmGetWindowAttribute(hWnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wndRc, sizeof(wndRc)))) {
                GetWindowRect(hWnd, &wndRc);
            }
            if (wndRc.right <= wndRc.left || wndRc.bottom <= wndRc.top) return TRUE;

            auto* c = reinterpret_cast<OccCtx*>(lp);
            for (size_t i = 0; i < c->targets.size(); ++i) {
                auto& tgt = c->targets[i];
                if (tgt.occluded) continue;

                RECT inter{};
                if (IntersectRect(&inter, &wndRc, &tgt.workRc)) {
                    long rw = std::max(1L, tgt.workRc.right - tgt.workRc.left);
                    long rh = std::max(1L, tgt.workRc.bottom - tgt.workRc.top);
                    double workArea = static_cast<double>(rw) * static_cast<double>(rh);
                    double interArea = static_cast<double>(std::max(0L, inter.right - inter.left)) *
                                       static_cast<double>(std::max(0L, inter.bottom - inter.top));
                    if ((IsZoomed(hWnd) && (interArea / workArea) >= 0.5) || (interArea / workArea) >= 0.94) {
                        tgt.occluded = true;
                        continue;
                    }
                    for (int gy = 0; gy < 6; ++gy) {
                        long cy = tgt.workRc.top + (rh * (gy * 2 + 1)) / 12;
                        if (cy < inter.top || cy >= inter.bottom) continue;
                        for (int gx = 0; gx < 8; ++gx) {
                            long cx = tgt.workRc.left + (rw * (gx * 2 + 1)) / 16;
                            if (cx >= inter.left && cx < inter.right) {
                                tgt.gridMask |= (1ULL << (gy * 8 + gx));
                            }
                        }
                    }
                    int covered = 0;
                    for (int k = 0; k < 48; ++k) if (tgt.gridMask & (1ULL << k)) ++covered;
                    if (covered >= 43) {
                        tgt.occluded = true;
                    }
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
    }

    std::vector<bool> hostOccluded(m_hosts.size(), !ctx.targets.empty());
    if (!ctx.targets.empty()) {
        for (size_t h = 0; h < m_hosts.size(); ++h) {
            bool anyMon = false;
            bool allMonOccluded = true;
            for (size_t t = 0; t < ctx.targets.size(); ++t) {
                if (ctx.targetToHost[t] == h) {
                    anyMon = true;
                    if (!ctx.targets[t].occluded) allMonOccluded = false;
                }
            }
            hostOccluded[h] = anyMon && allMonOccluded;
        }
    } else {
        std::fill(hostOccluded.begin(), hostOccluded.end(), false);
    }

    bool allOccluded = !hostOccluded.empty();
    for (size_t i = 0; i < m_hosts.size(); ++i) {
        if (!hostOccluded[i]) allOccluded = false;
        m_hosts[i]->SetPaused(hostOccluded[i]);
    }

    // Apply taskbar styling, procedural ambient audio, and Clean-Desk icon auto-hide
    COLORREF accent = m_hosts.empty() ? RGB(10, 132, 255) : m_hosts[0]->LatestAccent();
    m_taskbarStyler.Apply(m_cfg.desktopExtra.taskbarStyle, m_cfg.desktopExtra.taskbarDynamicOpaque, allOccluded, accent);
    m_ambientSynth.Configure(m_cfg.desktopExtra.ambientSound, m_cfg.desktopExtra.ambientVolume, allOccluded);

    if (!m_iconsManualHidden) {
        if (m_cfg.desktopExtra.cleanDeskIdleSec > 0 && !allOccluded) {
            LASTINPUTINFO lii{};
            lii.cbSize = sizeof(lii);
            if (GetLastInputInfo(&lii)) {
                DWORD idleMs = GetTickCount() - lii.dwTime;
                if (idleMs >= static_cast<DWORD>(m_cfg.desktopExtra.cleanDeskIdleSec) * 1000UL) {
                    if (!m_iconsHiddenByPryslo) {
                        DesktopIconTracker::SetDesktopIconsVisible(false);
                        m_iconsHiddenByPryslo = true;
                    }
                } else if (m_iconsHiddenByPryslo && idleMs < 1500) {
                    DesktopIconTracker::SetDesktopIconsVisible(true);
                    m_iconsHiddenByPryslo = false;
                }
            }
        } else if (m_iconsHiddenByPryslo) {
            DesktopIconTracker::SetDesktopIconsVisible(true);
            m_iconsHiddenByPryslo = false;
        }
    }

    std::wstring endReason = allOccluded ? L"paused:maximized" : L"active";
    if (endReason != m_lastPauseReason) {
        m_lastPauseReason = endReason;
        DesktopLog((L"Desktop playback state -> " + endReason).c_str());
    }
}

} // namespace Pryslo
