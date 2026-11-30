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

class MediaEngineNotify final : public IMFMediaEngineNotify {
public:
    MediaEngineNotify() : m_ref(1) {}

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
        }
        return S_OK;
    }

private:
    LONG m_ref;
};

// ============================================================================
// MonitorVideoHost
// ============================================================================

MonitorVideoHost::MonitorVideoHost(HMONITOR hMon, RECT monRect, std::wstring deviceName, bool isPrimary)
    : m_hMon(hMon), m_monRect(monRect), m_deviceName(std::move(deviceName)), m_isPrimary(isPrimary)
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
    const std::wstring& videoPath)
{
    m_videoPath = videoPath;
    m_stretch = cfg.desktop.stretch;
    m_dimOpacity = std::clamp(cfg.desktop.dimOpacity, 0.0, 0.85);
    m_playbackSpeed = std::clamp(cfg.desktop.playbackSpeed, 0.25, 4.0);
    m_muted = cfg.desktop.muted || (cfg.desktopExtra.audioPrimaryOnly && !m_isPrimary);
    m_volume = std::clamp(cfg.desktop.volume, 0.0, 1.0);
    m_hardwareDecode = cfg.desktop.hardwareDecode;
    const auto& activeSurf = cfg.desktopExtra.syncWithLock ? cfg.lock : cfg.desktop;
    m_trimStartSec.store(std::max(0.0, activeSurf.trimStartSec));
    m_trimEndSec.store(std::max(0.0, activeSurf.trimEndSec));
    m_loopFadeSec.store(std::clamp(cfg.desktop.loopFadeSec, 0.0, 2.0));
    m_parallaxStrength.store(std::clamp(cfg.desktopExtra.parallaxStrength, 0.0, 1.0));
    m_oledPixelShift.store(cfg.desktopExtra.oledPixelShift);

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);
    bool onBattery = (sps.ACLineStatus == 0);
    m_targetFps = cfg.desktop.fpsCap;
    if (onBattery && cfg.power.batteryFpsCap > 0 &&
        (m_targetFps == 0 || cfg.power.batteryFpsCap < m_targetFps))
    {
        m_targetFps = cfg.power.batteryFpsCap;
    }

    if (!CreateHostWindow(host)) return false;
    if (!InitD3DAndDComp(m_hardwareDecode, cfg.desktopExtra.preferIntegratedGpu)) return false;
    if (!CreateSwapChainAndDimLayer(m_dimOpacity)) return false;
    if (!InitMediaEngine(m_videoPath, cfg.desktop)) return false;

    if (m_isPrimary && (cfg.desktopExtra.widgetEnabled || cfg.desktopExtra.visualizerEnabled)) {
        int monW = std::max(1L, m_monRect.right - m_monRect.left);
        int monH = std::max(1L, m_monRect.bottom - m_monRect.top);
        m_overlay = std::make_unique<DesktopOverlayRenderer>();
        if (m_overlay->Initialize(m_d3dDevice.Get(), m_dcompDevice.Get(), m_rootVisual.Get(), monW, monH)) {
            m_overlay->Configure(
                cfg.desktopExtra.widgetEnabled,
                cfg.desktopExtra.widgetShowClock,
                cfg.desktopExtra.widgetShowStats,
                cfg.desktopExtra.visualizerEnabled,
                cfg.desktopExtra.visualizerOpacity);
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

    // Convert virtual screen coordinates into Progman/WorkerW client space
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

    // Place cleanly right behind SHELLDLL_DefView (Win11 24H2 RaisedDesktop) or at top of WorkerW
    SetWindowPos(
        m_hWnd,
        host.insertAfter ? host.insertAfter : HWND_TOP,
        topLeft.x, topLeft.y, w, h,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);

    return true;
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
        // Fallback without VIDEO_SUPPORT flag if driver omits it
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
        dxgiDev1->SetMaximumFrameLatency(1);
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
    m_effectiveDimOpacity = dimOpacity;

    ComPtr<ID3D11Texture2D> surfTex;
    POINT offset{};
    if (SUCCEEDED(m_dimSurface->BeginDraw(nullptr, IID_PPV_ARGS(&surfTex), &offset))) {
        D3D11_BOX box{ static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
                        static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1 };
        UINT32 bgra = (static_cast<UINT32>(alpha) << 24); // Premultiplied black (0,0,0,alpha)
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

// If a 4K/8K video exceeds the monitor's resolution, create a one-time screen-matched cache
// (exact monitor resolution, high-bitrate H.264) to cut decoder/surface RAM by ~4x with zero visual loss.
static std::wstring EnsureScreenMatchedVideo(const std::wstring& srcPath, long monW, long monH)
{
    if (srcPath.empty() || monW <= 0 || monH <= 0) return srcPath;

    // Probe native video dimensions quickly
    UINT32 vidW = 0, vidH = 0;
    UINT32 fpsNum = 30, fpsDen = 1;
    {
        ComPtr<IMFSourceReader> probe;
        if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, &probe))) return srcPath;
        ComPtr<IMFMediaType> nat;
        if (FAILED(probe->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nat))) return srcPath;
        MFGetAttributeSize(nat.Get(), MF_MT_FRAME_SIZE, &vidW, &vidH);
        MFGetAttributeRatio(nat.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen);
        if (fpsNum == 0 || fpsDen == 0) { fpsNum = 30; fpsDen = 1; }
    }

    if (vidW <= static_cast<UINT32>(monW) + 64 && vidH <= static_cast<UINT32>(monH) + 64) {
        return srcPath;
    }

    UINT32 dstW = static_cast<UINT32>((monW + 1) & ~1);
    UINT32 dstH = static_cast<UINT32>((monH + 1) & ~1);

    wchar_t localApp[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) == 0) return srcPath;
    std::wstring cacheDir = std::wstring(localApp) + L"\\Pryslo\\cache";
    CreateDirectoryW((std::wstring(localApp) + L"\\Pryslo").c_str(), nullptr);
    CreateDirectoryW(cacheDir.c_str(), nullptr);

    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : srcPath) { h ^= static_cast<uint64_t>(towlower(c)); h *= 1099511628211ULL; }
    wchar_t dstPath[MAX_PATH]{};
    swprintf_s(dstPath, L"%s\\%016llX_%ux%u.mp4", cacheDir.c_str(), static_cast<unsigned long long>(h), dstW, dstH);

    if (GetFileAttributesW(dstPath) != INVALID_FILE_ATTRIBUTES) {
        return dstPath;
    }

    std::wstring tmpPath = std::wstring(dstPath) + L".tmp.mp4";
    DeleteFileW(tmpPath.c_str());

    ComPtr<IMFAttributes> rAttr;
    MFCreateAttributes(&rAttr, 1);
    rAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), rAttr.Get(), &reader))) return srcPath;

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    ComPtr<IMFMediaType> rType;
    MFCreateMediaType(&rType);
    rType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(rType.Get(), MF_MT_FRAME_SIZE, dstW, dstH);
    rType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rType.Get()))) {
        return srcPath;
    }

    ComPtr<IMFSinkWriter> writer;
    if (FAILED(MFCreateSinkWriterFromURL(tmpPath.c_str(), nullptr, nullptr, &writer))) return srcPath;

    ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, 6000000);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, dstW, dstH);
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, fpsNum, fpsDen);
    MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    DWORD streamIdx = 0;
    if (FAILED(writer->AddStream(outType.Get(), &streamIdx))) { DeleteFileW(tmpPath.c_str()); return srcPath; }

    ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, dstW, dstH);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fpsNum, fpsDen);
    MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (FAILED(writer->SetInputMediaType(streamIdx, inType.Get(), nullptr)) ||
        FAILED(writer->BeginWriting()))
    {
        DeleteFileW(tmpPath.c_str());
        return srcPath;
    }

    bool wrote = false;
    while (true) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample))) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (sample && SUCCEEDED(writer->WriteSample(streamIdx, sample.Get()))) wrote = true;
    }

    if (!wrote || FAILED(writer->Finalize()) || !MoveFileExW(tmpPath.c_str(), dstPath, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpPath.c_str());
        return srcPath;
    }
    CoFreeUnusedLibraries();
    return dstPath;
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

    // Buffer videos <= 64 MB into RAM so looping never causes continuous SSD reads (0 MB/s disk)
    HRESULT hr = E_FAIL;
    HANDLE hFile = CreateFileW(videoPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(hFile, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart <= 64LL * 1024LL * 1024LL) {
            std::vector<BYTE> buf(static_cast<size_t>(fsz.QuadPart));
            DWORD got = 0;
            if (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got == buf.size()) {
                ComPtr<IStream> memStream;
                memStream.Attach(SHCreateMemStream(buf.data(), got));
                if (memStream) {
                    ComPtr<IMFByteStream> mfStream;
                    ComPtr<IMFMediaEngineEx> engineEx;
                    if (SUCCEEDED(MFCreateMFByteStreamOnStream(memStream.Get(), &mfStream)) &&
                        SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engineEx))))
                    {
                        ComPtr<IMFAttributes> bsAttrs;
                        if (SUCCEEDED(mfStream.As(&bsAttrs))) {
                            // Hint MIME/extension so Media Foundation picks the right demuxer immediately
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

bool MonitorVideoHost::InitMediaEngine(const std::wstring& videoPath, const SurfaceSettings& surf)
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
    notify.Attach(new MediaEngineNotify());
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (m_dxgiManager) {
        attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, m_dxgiManager.Get());
    }

    hr = factory->CreateInstance(0, attrs.Get(), &m_mediaEngine);
    if (FAILED(hr)) return false;

    m_mediaEngine->SetLoop(TRUE);
    m_mediaEngine->SetAutoPlay(TRUE);
    m_mediaEngine->SetMuted(surf.muted ? TRUE : FALSE);
    m_mediaEngine->SetVolume(surf.muted ? 0.0 : std::clamp(surf.volume, 0.0, 1.0));
    m_mediaEngine->SetPlaybackRate(std::clamp(surf.playbackSpeed, 0.25, 4.0));

    std::wstring effectivePath = EnsureScreenMatchedVideo(
        videoPath,
        std::max(1L, m_monRect.right - m_monRect.left),
        std::max(1L, m_monRect.bottom - m_monRect.top));
    hr = SetMediaEngineSourceBuffered(m_mediaEngine.Get(), effectivePath);
    if (FAILED(hr)) return false;

    m_mediaEngine->Play();
    return true;
}

void MonitorVideoHost::UpdateSettings(const PrysloConfig& cfg, const std::wstring& videoPath)
{
    m_stretch = cfg.desktop.stretch;
    const auto& activeSurf = cfg.desktopExtra.syncWithLock ? cfg.lock : cfg.desktop;
    m_trimStartSec.store(std::max(0.0, activeSurf.trimStartSec));
    m_trimEndSec.store(std::max(0.0, activeSurf.trimEndSec));
    m_loopFadeSec.store(std::clamp(cfg.desktop.loopFadeSec, 0.0, 2.0));
    m_parallaxStrength.store(std::clamp(cfg.desktopExtra.parallaxStrength, 0.0, 1.0));
    m_oledPixelShift.store(cfg.desktopExtra.oledPixelShift);

    m_muted = cfg.desktop.muted || (cfg.desktopExtra.audioPrimaryOnly && !m_isPrimary);
    m_volume = std::clamp(cfg.desktop.volume, 0.0, 1.0);

    {
        std::lock_guard<std::mutex> lock(m_dcompMtx);
        if (std::abs(m_dimOpacity - cfg.desktop.dimOpacity) > 0.005) {
            m_dimOpacity = std::clamp(cfg.desktop.dimOpacity, 0.0, 0.85);
            if (!m_oledBlackout.load()) {
                UpdateDimLayer(m_dimOpacity);
            }
        }
        if (m_isPrimary && (cfg.desktopExtra.widgetEnabled || cfg.desktopExtra.visualizerEnabled)) {
            if (!m_overlay) {
                int monW = std::max(1L, m_monRect.right - m_monRect.left);
                int monH = std::max(1L, m_monRect.bottom - m_monRect.top);
                m_overlay = std::make_unique<DesktopOverlayRenderer>();
                if (!m_overlay->Initialize(m_d3dDevice.Get(), m_dcompDevice.Get(), m_rootVisual.Get(), monW, monH)) {
                    m_overlay.reset();
                }
            }
            if (m_overlay) {
                m_overlay->Configure(
                    cfg.desktopExtra.widgetEnabled,
                    cfg.desktopExtra.widgetShowClock,
                    cfg.desktopExtra.widgetShowStats,
                    cfg.desktopExtra.visualizerEnabled,
                    cfg.desktopExtra.visualizerOpacity);
            }
        } else if (m_overlay) {
            m_overlay->Shutdown();
            m_overlay.reset();
        }
    }

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);
    bool onBattery = (sps.ACLineStatus == 0);
    m_targetFps = cfg.desktop.fpsCap;
    if (onBattery && cfg.power.batteryFpsCap > 0 &&
        (m_targetFps == 0 || cfg.power.batteryFpsCap < m_targetFps))
    {
        m_targetFps = cfg.power.batteryFpsCap;
    }

    if (m_mediaEngine) {
        bool effMuted = m_muted || m_externalMuted.load();
        m_mediaEngine->SetMuted(effMuted ? TRUE : FALSE);
        m_mediaEngine->SetVolume(effMuted ? 0.0 : m_volume);
        m_mediaEngine->SetPlaybackRate(std::clamp(cfg.desktop.playbackSpeed, 0.25, 4.0));

        if (!videoPath.empty() && _wcsicmp(videoPath.c_str(), m_videoPath.c_str()) != 0) {
            m_videoPath = videoPath;
            std::wstring effectivePath = EnsureScreenMatchedVideo(
                videoPath,
                std::max(1L, m_monRect.right - m_monRect.left),
                std::max(1L, m_monRect.bottom - m_monRect.top));
            SetMediaEngineSourceBuffered(m_mediaEngine.Get(), effectivePath);
            if (!m_paused.load()) m_mediaEngine->Play();
        }
    }
}

void MonitorVideoHost::SetPaused(bool paused)
{
    bool prev = m_paused.exchange(paused);
    if (prev == paused) return;

    if (m_mediaEngine) {
        if (paused) {
            m_mediaEngine->Pause();
        } else {
            m_mediaEngine->Play();
        }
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
    UpdateDimLayer(blackout ? 1.0 : m_dimOpacity);
}

void MonitorVideoHost::SetExternalMute(bool extMute)
{
    bool prev = m_externalMuted.exchange(extMute);
    if (prev == extMute) return;
    if (m_mediaEngine) {
        bool effMuted = m_muted || extMute;
        m_mediaEngine->SetMuted(effMuted ? TRUE : FALSE);
        m_mediaEngine->SetVolume(effMuted ? 0.0 : m_volume);
    }
}

void MonitorVideoHost::ComputeVideoRects(UINT vidW, UINT vidH, MFVideoNormalizedRect& outNormSrc, RECT& outDstRect) const
{
    int dstW = std::max(1L, m_monRect.right - m_monRect.left);
    int dstH = std::max(1L, m_monRect.bottom - m_monRect.top);
    outNormSrc = { 0.0f, 0.0f, 1.0f, 1.0f };
    outDstRect = { 0, 0, dstW, dstH };

    if (vidW == 0 || vidH == 0 || m_stretch == L"stretch") return;

    double vidAspect = static_cast<double>(vidW) / static_cast<double>(vidH);
    double dstAspect = static_cast<double>(dstW) / static_cast<double>(dstH);

    if (m_stretch == L"fit") {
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
        // Default "fill" (UniformToFill): center-crop source cleanly without distortion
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
    m_running.store(true);
    m_renderThread = CreateThread(nullptr, 0, RenderThreadEntry, this, 0, nullptr);
}

void MonitorVideoHost::StopRenderThread()
{
    m_running.store(false);
    if (m_wakeEvent) SetEvent(m_wakeEvent);
    if (m_renderThread) {
        WaitForSingleObject(m_renderThread, 2000);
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

    while (m_running.load()) {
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
            continue;
        }
        didPauseTrim = false;

        if (m_mediaEngine && m_swapChain) {
            // Enforce loop trim points & smooth dip-to-black loop fade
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
                    m_mediaEngine->SetCurrentTime(trimStart);
                    curT = trimStart;
                }
            }

            if (!m_oledBlackout.load()) {
                double targetDim = m_dimOpacity;
                if (fadeSec > 0.05 && endT > trimStart + fadeSec + 0.2) {
                    double half = fadeSec * 0.5;
                    double distEnd = std::max(0.0, endT - curT);
                    double distStart = std::max(0.0, curT - trimStart);
                    double minDist = std::min(distEnd, distStart);
                    if (minDist < half) {
                        double t = 1.0 - (minDist / half); // 0 -> 1 at boundary
                        targetDim = m_dimOpacity + (0.94 - m_dimOpacity) * (t * t);
                    }
                }
                if (std::abs(targetDim - m_effectiveDimOpacity) > 0.01) {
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
                ComputeVideoRects(vw, vh, normSrc, dstRect);

                ComPtr<ID3D11Texture2D> backBuf;
                if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf)))) {
                    HRESULT hr = m_mediaEngine->TransferVideoFrame(backBuf.Get(), &normSrc, &dstRect, &blackBg);
                    if (SUCCEEDED(hr)) {
                        m_swapChain->Present(1, 0);
                    }
                }
            }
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
                    ComPtr<IDCompositionMatrixTransform> xform;
                    if (SUCCEEDED(m_dcompDevice->CreateMatrixTransform(&xform))) {
                        xform->SetMatrix(mat);
                        m_videoVisual->SetTransform(xform.Get());
                        m_dcompDevice->Commit();
                    }
                }
            } else if (m_appliedParallaxStrength > 0.0f && m_dcompDevice && m_videoVisual) {
                m_appliedParallaxStrength = 0.0f;
                std::lock_guard<std::mutex> lock(m_dcompMtx);
                m_videoVisual->SetTransform(nullptr);
                m_dcompDevice->Commit();
            }

            if (m_overlay) {
                std::lock_guard<std::mutex> lock(m_dcompMtx);
                m_overlay->Tick(false);
            }
        }

        if (!didWarmupTrim && (GetTickCount64() - startTick >= 3000)) {
            didWarmupTrim = true;
            trimWorkingSet();
        }

        int fps = m_targetFps > 0 ? m_targetFps : 60;
        // Poll OnVideoStreamTick at 2x target rate (min 8ms) to avoid beat-frequency frame judder
        DWORD intervalMs = static_cast<DWORD>(std::clamp(1000 / (fps * 2), 8, 20));
        if (hTimer) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(intervalMs) * 10000LL;
            SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE);
            HANDLE waits[2] = { hTimer, m_wakeEvent };
            WaitForMultipleObjects(2, waits, FALSE, intervalMs + 5);
        } else {
            Sleep(intervalMs);
        }
    }

    if (hTimer) CloseHandle(hTimer);
}

void MonitorVideoHost::Shutdown()
{
    StopRenderThread();

    if (m_overlay) {
        m_overlay->Shutdown();
        m_overlay.reset();
    }
    if (m_mediaEngine) {
        m_mediaEngine->Shutdown();
        m_mediaEngine.Reset();
    }
    m_dimSurface.Reset();
    m_dimVisual.Reset();
    m_videoVisual.Reset();
    m_rootVisual.Reset();
    m_dcompTarget.Reset();
    m_dcompDevice.Reset();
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

    // Check Windows 11 24H2/26H2 RaisedDesktop topology first: SHELLDLL_DefView inside Progman
    HWND hDefView = FindWindowExW(hProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (hDefView) {
        dh.parentWnd = hProgman;
        dh.insertAfter = hDefView;
        dh.isRaisedDesktop = true;
        DesktopLog(L"Detected Windows 11 RaisedDesktop topology (Progman -> SHELLDLL_DefView).");
        return dh;
    }

    // Fallback to Windows 10 / pre-24H2 top-level WorkerW sibling search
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

std::wstring DesktopEngineManager::ResolveVideoForMonitor(const std::wstring& devName, size_t idx)
{
    if (m_cfg.desktopExtra.syncWithLock) {
        return PickPlaylistVideo(m_cfg.lock, m_playlistIdx, false);
    }

    auto it = m_cfg.desktopExtra.monitorVideos.find(devName);
    if (it != m_cfg.desktopExtra.monitorVideos.end() &&
        GetFileAttributesW(it->second.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        return it->second;
    }

    if (!m_currentVirtualDesktopId.empty()) {
        for (const auto& [vdId, vdPath] : m_cfg.desktopExtra.virtualDesktopVideos) {
            if (_wcsicmp(vdId.c_str(), m_currentVirtualDesktopId.c_str()) == 0 &&
                GetFileAttributesW(vdPath.c_str()) != INVALID_FILE_ATTRIBUTES)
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

    struct MonEntry { HMONITOR hMon; RECT rc; std::wstring dev; bool primary; };
    std::vector<MonEntry> monitors;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            auto* list = reinterpret_cast<std::vector<MonEntry>*>(lp);
            list->push_back({ hMon, mi.rcMonitor, mi.szDevice, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0 });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&monitors));

    if (m_cfg.desktopExtra.spanMonitors && monitors.size() > 1) {
        RECT unionRc = monitors[0].rc;
        HMONITOR primMon = monitors[0].hMon;
        for (size_t i = 1; i < monitors.size(); ++i) {
            UnionRect(&unionRc, &unionRc, &monitors[i].rc);
            if (monitors[i].primary) primMon = monitors[i].hMon;
        }
        std::wstring video = ResolveVideoForMonitor(L"SPAN", 0);
        if (!video.empty()) {
            auto player = std::make_unique<MonitorVideoHost>(primMon, unionRc, L"SPAN", true);
            if (player->Initialize(host, m_cfg, video)) {
                m_hosts.push_back(std::move(player));
            }
        }
    } else {
        for (size_t i = 0; i < monitors.size(); ++i) {
            std::wstring video = ResolveVideoForMonitor(monitors[i].dev, i);
            if (video.empty()) continue;

            auto player = std::make_unique<MonitorVideoHost>(monitors[i].hMon, monitors[i].rc, monitors[i].dev, monitors[i].primary);
            if (player->Initialize(host, m_cfg, video)) {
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
    m_hosts.clear();
}

void DesktopEngineManager::ReloadConfig()
{
    PrysloConfig next = LoadConfig();
    bool needRebuild = (next.desktop.enabled != m_cfg.desktop.enabled) ||
                       (next.desktopExtra.syncWithLock != m_cfg.desktopExtra.syncWithLock) ||
                       (next.desktop.hardwareDecode != m_cfg.desktop.hardwareDecode) ||
                       (next.desktopExtra.preferIntegratedGpu != m_cfg.desktopExtra.preferIntegratedGpu) ||
                       (next.desktopExtra.spanMonitors != m_cfg.desktopExtra.spanMonitors) ||
                       (m_hosts.empty() && (next.desktop.enabled || next.desktopExtra.syncWithLock));
    m_cfg = next;

    if (needRebuild) {
        Start();
        return;
    }

    for (size_t i = 0; i < m_hosts.size(); ++i) {
        std::wstring vid = ResolveVideoForMonitor(m_hosts[i]->DeviceName(), i);
        m_hosts[i]->UpdateSettings(m_cfg, vid);
    }
    EvaluatePauseAndOcclusion();
}

void DesktopEngineManager::OnDisplayChanged()
{
    DesktopLog(L"Display topology changed -> rebuilding monitor hosts.");
    Start();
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
    for (size_t i = 0; i < m_hosts.size(); ++i) {
        std::wstring vid = ResolveVideoForMonitor(m_hosts[i]->DeviceName(), i);
        m_hosts[i]->UpdateSettings(m_cfg, vid);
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

static bool IsShellClass(const wchar_t* cls)
{
    return _wcsicmp(cls, L"Progman") == 0 ||
           _wcsicmp(cls, L"WorkerW") == 0 ||
           _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
           _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           _wcsicmp(cls, L"PrysloDesktopVideoSurface") == 0;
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
    if (m_hosts.empty()) {
        ULONGLONG now = GetTickCount64();
        if ((m_cfg.desktop.enabled || m_cfg.desktopExtra.syncWithLock) &&
            (m_lastRetryTick == 0 || now - m_lastRetryTick >= 2000) &&
            FindWindowW(L"Progman", nullptr) != nullptr)
        {
            m_lastRetryTick = now;
            Start();
        }
        return;
    }

    SYSTEM_POWER_STATUS sps{};
    GetSystemPowerStatus(&sps);
    bool onBattery = (sps.ACLineStatus == 0);
    bool batterySaver = (sps.SystemStatusFlag == 1);

    // Check Virtual Desktop switch (Windows 11 per-desktop live wallpaper)
    if (!m_cfg.desktopExtra.virtualDesktopVideos.empty()) {
        std::wstring curVd = GetCurrentVirtualDesktopId();
        if (!curVd.empty() && _wcsicmp(curVd.c_str(), m_currentVirtualDesktopId.c_str()) != 0) {
            m_currentVirtualDesktopId = curVd;
            for (size_t i = 0; i < m_hosts.size(); ++i) {
                std::wstring vid = ResolveVideoForMonitor(m_hosts[i]->DeviceName(), i);
                m_hosts[i]->UpdateSettings(m_cfg, vid);
            }
        }
    }

    // Check OLED idle blackout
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

    // Throttle process snapshot & WASAPI session enumeration to every 1.5s
    ULONGLONG nowTick = GetTickCount64();
    if (m_lastHeavyCheckTick == 0 || nowTick - m_lastHeavyCheckTick >= 1500) {
        m_lastHeavyCheckTick = nowTick;
        m_cachedAppPause = IsAnyPauseAppRunning(m_cfg.desktopExtra.pauseApps);
        m_cachedExtMute = m_cfg.desktopExtra.autoMuteOnOtherAudio && !m_cfg.desktop.muted && IsOtherAudioSessionActive();
    }

    bool extMute = m_cfg.desktopExtra.autoMuteOnOtherAudio && !m_cfg.desktop.muted && m_cachedExtMute;
    for (auto& h : m_hosts) h->SetExternalMute(extMute);

    bool globalPause =
        oledIdle ||
        m_manualPaused ||
        m_sessionLocked ||
        m_remoteSession ||
        (m_cfg.power.pauseOnDisplayOff && !m_displayOn) ||
        (m_cfg.power.pauseOnBatterySaver && batterySaver) ||
        (m_cfg.power.pauseOnBattery && onBattery);

    if (!globalPause && m_cfg.desktopExtra.pauseOnFullscreen) {
        QUERY_USER_NOTIFICATION_STATE quns{};
        if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
            if (quns == QUNS_BUSY || quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE) {
                globalPause = true;
            }
        }
    }

    if (!globalPause && !m_cfg.desktopExtra.pauseApps.empty() && m_cachedAppPause) {
        globalPause = true;
    }

    if (globalPause) {
        for (auto& h : m_hosts) h->SetPaused(true);
        return;
    }

    // Playlist interval auto-rotation (when folder mode + playlistIntervalSec > 0)
    const auto& activeSurf = m_cfg.desktopExtra.syncWithLock ? m_cfg.lock : m_cfg.desktop;
    if (activeSurf.sourceMode == L"folder" && activeSurf.playlistIntervalSec > 0) {
        ULONGLONG now = GetTickCount64();
        if (now - m_lastTrackSwitchTick >= static_cast<ULONGLONG>(activeSurf.playlistIntervalSec) * 1000ULL) {
            NextPlaylistTrack();
            return;
        }
    }

    // Per-monitor & 8x6 grid multi-window occlusion scan
    struct OccCtx {
        const std::vector<std::unique_ptr<MonitorVideoHost>>* hosts;
        std::vector<bool> occluded;
        std::vector<uint64_t> gridMasks;
        bool checkMax;
    } ctx{ &m_hosts, std::vector<bool>(m_hosts.size(), false), std::vector<uint64_t>(m_hosts.size(), 0), m_cfg.desktopExtra.pauseOnMaximized };

    if (ctx.checkMax) {
        EnumWindows([](HWND hWnd, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) return TRUE;

            LONG_PTR ex = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
            if (ex & WS_EX_TOOLWINDOW) return TRUE;

            BOOL cloaked = FALSE;
            DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            if (cloaked) return TRUE;

            wchar_t cls[128]{};
            GetClassNameW(hWnd, cls, ARRAYSIZE(cls));
            if (IsShellClass(cls)) return TRUE;

            RECT wndRc{};
            if (FAILED(DwmGetWindowAttribute(hWnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wndRc, sizeof(wndRc)))) {
                GetWindowRect(hWnd, &wndRc);
            }

            HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONULL);
            auto* c = reinterpret_cast<OccCtx*>(lp);
            for (size_t i = 0; i < c->hosts->size(); ++i) {
                if (c->occluded[i]) continue;
                bool isSpan = ((*c->hosts)[i]->DeviceName() == L"SPAN");
                if (!isSpan && (*c->hosts)[i]->Monitor() != hMon) continue;

                RECT workRc = (*c->hosts)[i]->Rect();
                if (!isSpan) {
                    MONITORINFO mi{};
                    mi.cbSize = sizeof(mi);
                    if (GetMonitorInfoW(hMon, &mi)) workRc = mi.rcWork;
                }

                RECT inter{};
                if (IntersectRect(&inter, &wndRc, &workRc)) {
                    long rw = std::max(1L, workRc.right - workRc.left);
                    long rh = std::max(1L, workRc.bottom - workRc.top);
                    double workArea = static_cast<double>(rw) * static_cast<double>(rh);
                    double interArea = static_cast<double>(std::max(0L, inter.right - inter.left) * std::max(0L, inter.bottom - inter.top));
                    if (IsZoomed(hWnd) || (interArea / workArea) >= 0.94) {
                        c->occluded[i] = true;
                        continue;
                    }
                    // Mark 8x6 grid cells whose centers fall inside this window
                    for (int gy = 0; gy < 6; ++gy) {
                        long cy = workRc.top + (rh * (gy * 2 + 1)) / 12;
                        if (cy < inter.top || cy >= inter.bottom) continue;
                        for (int gx = 0; gx < 8; ++gx) {
                            long cx = workRc.left + (rw * (gx * 2 + 1)) / 16;
                            if (cx >= inter.left && cx < inter.right) {
                                c->gridMasks[i] |= (1ULL << (gy * 8 + gx));
                            }
                        }
                    }
                    int covered = 0;
                    for (int k = 0; k < 48; ++k) if (c->gridMasks[i] & (1ULL << k)) ++covered;
                    if (covered >= 43) {
                        c->occluded[i] = true;
                    }
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
    }

    for (size_t i = 0; i < m_hosts.size(); ++i) {
        m_hosts[i]->SetPaused(ctx.occluded[i]);
    }
}

} // namespace Pryslo
