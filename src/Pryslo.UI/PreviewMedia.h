#pragma once

#include "../common/PosterHelper.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mfmediaengine.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace PrysloUi {

inline std::wstring HashVideoPath(const std::wstring& p)
{
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : p) {
        h ^= static_cast<uint64_t>(towlower(c));
        h *= 1099511628211ULL;
    }
    wchar_t buf[32]{};
    swprintf_s(buf, L"%016llX", static_cast<unsigned long long>(h));
    return buf;
}

class PreviewNotify final : public IMFMediaEngineNotify {
public:
    PreviewNotify() : m_ref(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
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
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = InterlockedDecrement(&m_ref);
        if (c == 0) delete this;
        return c;
    }
    HRESULT STDMETHODCALLTYPE EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }
private:
    LONG m_ref;
};

// Background 384x216 H.264 preview proxy generator so continuous live previews use ~15 MB RAM instead of 400+ MB
class PreviewProxyCache {
public:
    static constexpr UINT kMsgProxyReady = WM_APP + 203;
    static constexpr UINT kProxyW = 384;
    static constexpr UINT kProxyH = 216;

    ~PreviewProxyCache() { Shutdown(); }

    void Init(HWND hwnd)
    {
        m_hwnd = hwnd;
        wchar_t localApp[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0) {
            m_dir = std::wstring(localApp) + L"\\Pryslo\\previews";
            CreateDirectoryW((std::wstring(localApp) + L"\\Pryslo").c_str(), nullptr);
            CreateDirectoryW(m_dir.c_str(), nullptr);
        }
        m_running = true;
        m_worker = std::thread([this]() { WorkerLoop(); });
    }

    // Returns cached 384x216 proxy path if ready, or empty while queued in background
    std::wstring GetOrQueue(const std::wstring& videoPath)
    {
        if (videoPath.empty() || m_dir.empty()) return {};
        std::wstring proxy = m_dir + L"\\" + HashVideoPath(videoPath) + L".mp4";
        if (GetFileAttributesW(proxy.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return proxy;
        }
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (m_failed.find(videoPath) != m_failed.end()) return videoPath; // Fallback to original
            if (m_queued.find(videoPath) == m_queued.end()) {
                m_queued.insert(videoPath);
                m_queue.push_back(videoPath);
                m_cv.notify_one();
            }
        }
        return {};
    }

    void Shutdown()
    {
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_running = false;
        }
        m_cv.notify_all();
        if (m_worker.joinable()) m_worker.join();
    }

private:
    bool TranscodeProxy(const std::wstring& srcPath, const std::wstring& dstMp4)
    {
        Microsoft::WRL::ComPtr<IMFAttributes> rAttr;
        MFCreateAttributes(&rAttr, 1);
        rAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

        Microsoft::WRL::ComPtr<IMFSourceReader> reader;
        if (FAILED(MFCreateSourceReaderFromURL(srcPath.c_str(), rAttr.Get(), &reader))) return false;

        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        Microsoft::WRL::ComPtr<IMFMediaType> rType;
        MFCreateMediaType(&rType);
        rType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        rType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(rType.Get(), MF_MT_FRAME_SIZE, kProxyW, kProxyH);
        rType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rType.Get()))) {
            return false;
        }

        std::wstring tmpMp4 = dstMp4 + L".tmp.mp4";
        DeleteFileW(tmpMp4.c_str());

        Microsoft::WRL::ComPtr<IMFSinkWriter> writer;
        if (FAILED(MFCreateSinkWriterFromURL(tmpMp4.c_str(), nullptr, nullptr, &writer))) return false;

        Microsoft::WRL::ComPtr<IMFMediaType> outType;
        MFCreateMediaType(&outType);
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outType->SetUINT32(MF_MT_AVG_BITRATE, 600000);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, kProxyW, kProxyH);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, 24, 1);
        MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        DWORD streamIdx = 0;
        if (FAILED(writer->AddStream(outType.Get(), &streamIdx))) {
            DeleteFileW(tmpMp4.c_str());
            return false;
        }

        Microsoft::WRL::ComPtr<IMFMediaType> inType;
        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, kProxyW, kProxyH);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, 24, 1);
        MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        if (FAILED(writer->SetInputMediaType(streamIdx, inType.Get(), nullptr)) ||
            FAILED(writer->BeginWriting()))
        {
            DeleteFileW(tmpMp4.c_str());
            return false;
        }

        // Cap preview proxy at 20 seconds so even long movies encode in ~1 second
        constexpr LONGLONG kMaxDurationHns = 20LL * 10000000LL;
        bool wroteAny = false;
        while (true) {
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                if (!m_running) break;
            }
            DWORD flags = 0;
            LONGLONG ts = 0;
            Microsoft::WRL::ComPtr<IMFSample> sample;
            if (FAILED(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample))) break;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (ts > kMaxDurationHns) break;
            if (sample) {
                if (SUCCEEDED(writer->WriteSample(streamIdx, sample.Get()))) wroteAny = true;
            }
        }

        if (!wroteAny || FAILED(writer->Finalize())) {
            DeleteFileW(tmpMp4.c_str());
            return false;
        }
        if (!MoveFileExW(tmpMp4.c_str(), dstMp4.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmpMp4.c_str());
            return false;
        }
        return true;
    }

    void WorkerLoop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (true) {
            std::wstring vid;
            {
                std::unique_lock<std::mutex> lk(m_mtx);
                m_cv.wait(lk, [&]() { return !m_running || !m_queue.empty(); });
                if (!m_running) break;
                vid = m_queue.front();
                m_queue.pop_front();
            }
            std::wstring dst = m_dir + L"\\" + HashVideoPath(vid) + L".mp4";
            if (GetFileAttributesW(dst.c_str()) == INVALID_FILE_ATTRIBUTES) {
                if (!TranscodeProxy(vid, dst)) {
                    std::lock_guard<std::mutex> lk(m_mtx);
                    m_failed.insert(vid);
                }
            }
            if (m_hwnd) PostMessageW(m_hwnd, kMsgProxyReady, 0, 0);
        }
        CoUninitialize();
    }

    HWND m_hwnd = nullptr;
    std::wstring m_dir;
    std::mutex m_mtx;
    std::condition_variable m_cv;
    std::deque<std::wstring> m_queue;
    std::unordered_set<std::wstring> m_queued;
    std::unordered_set<std::wstring> m_failed;
    std::thread m_worker;
    bool m_running = false;
};

// Lightweight 384x216 GPU-backed IMFMediaEngine live preview player (~330 KB VRAM)
class VideoPreviewPlayer {
public:
    static constexpr UINT kWidth = 384;
    static constexpr UINT kHeight = 216;

    ~VideoPreviewPlayer() { Shutdown(); }

    bool Init(ID3D11Device* d3dDev, IMFDXGIDeviceManager* dxgiMgr, ID2D1DeviceContext* d2dCtx)
    {
        if (!d3dDev || !d2dCtx) return false;
        m_d3dDev = d3dDev;
        m_dxgiMgr = dxgiMgr;
        m_d2dCtx = d2dCtx;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = kWidth;
        td.Height = kHeight;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        if (FAILED(d3dDev->CreateTexture2D(&td, nullptr, &m_tex))) return false;

        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (FAILED(m_tex.As(&surf))) return false;

        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        if (FAILED(d2dCtx->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &m_bitmap))) {
            m_tex.Reset();
            return false;
        }
        return true;
    }

    void SetSource(const std::wstring& path, const std::wstring& stretch, double speed)
    {
        m_stretch = stretch.empty() ? L"fill" : stretch;
        m_speed = std::clamp(speed, 0.25, 4.0);

        if (_wcsicmp(path.c_str(), m_path.c_str()) == 0 && (m_engine || path.empty())) {
            if (m_engine) m_engine->SetPlaybackRate(m_speed);
            return;
        }
        m_path = path;
        m_hasFrame = false;

        if (m_engine) {
            m_engine->Shutdown();
            m_engine.Reset();
        }
        if (!m_active || path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return;
        }

        Microsoft::WRL::ComPtr<IMFMediaEngineClassFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            return;
        }
        Microsoft::WRL::ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 4);
        Microsoft::WRL::ComPtr<PreviewNotify> notify;
        notify.Attach(new PreviewNotify());
        attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
        attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
        if (m_dxgiMgr) attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, m_dxgiMgr.Get());

        if (FAILED(factory->CreateInstance(0, attrs.Get(), &m_engine))) return;

        m_engine->SetLoop(TRUE);
        m_engine->SetAutoPlay(TRUE);
        m_engine->SetMuted(TRUE);
        m_engine->SetVolume(0.0);
        m_engine->SetPlaybackRate(m_speed);

        wchar_t uriBuf[1024]{};
        DWORD uriLen = ARRAYSIZE(uriBuf);
        BSTR bstr = nullptr;
        if (SUCCEEDED(UrlCreateFromPathW(path.c_str(), uriBuf, &uriLen, 0))) {
            bstr = SysAllocString(uriBuf);
        } else {
            bstr = SysAllocString(path.c_str());
        }
        m_engine->SetSource(bstr);
        SysFreeString(bstr);
        m_engine->Play();
    }

    void SetActive(bool active)
    {
        if (m_active == active) return;
        m_active = active;
        if (!active) {
            if (m_engine) {
                m_engine->Shutdown();
                m_engine.Reset();
            }
            m_hasFrame = false;
        } else if (!m_path.empty() && !m_engine) {
            std::wstring p = m_path;
            m_path.clear();
            SetSource(p, m_stretch, m_speed);
        }
    }

    bool Tick()
    {
        if (!m_active || !m_engine || !m_tex) return false;
        LONGLONG pts = 0;
        if (m_engine->OnVideoStreamTick(&pts) != S_OK) return false;

        DWORD vw = 0, vh = 0;
        m_engine->GetNativeVideoSize(&vw, &vh);
        MFVideoNormalizedRect normSrc{ 0.0f, 0.0f, 1.0f, 1.0f };
        RECT dstRect{ 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };

        if (vw > 0 && vh > 0 && m_stretch != L"stretch") {
            double va = static_cast<double>(vw) / static_cast<double>(vh);
            double da = static_cast<double>(kWidth) / static_cast<double>(kHeight);
            if (m_stretch == L"fit") {
                if (va > da) {
                    int sh = static_cast<int>(kWidth / va);
                    int py = (static_cast<int>(kHeight) - sh) / 2;
                    dstRect = { 0, py, static_cast<LONG>(kWidth), py + sh };
                } else {
                    int sw = static_cast<int>(kHeight * va);
                    int px = (static_cast<int>(kWidth) - sw) / 2;
                    dstRect = { px, 0, px + sw, static_cast<LONG>(kHeight) };
                }
            } else {
                if (va > da) {
                    float kw = static_cast<float>(da / va);
                    float m = (1.0f - kw) * 0.5f;
                    normSrc = { m, 0.0f, 1.0f - m, 1.0f };
                } else if (va < da) {
                    float kh = static_cast<float>(va / da);
                    float m = (1.0f - kh) * 0.5f;
                    normSrc = { 0.0f, m, 1.0f, 1.0f - m };
                }
            }
        }

        const MFARGB bg{ 0, 0, 0, 255 };
        if (SUCCEEDED(m_engine->TransferVideoFrame(m_tex.Get(), &normSrc, &dstRect, &bg))) {
            m_hasFrame = true;
            return true;
        }
        return false;
    }

    ID2D1Bitmap1* Bitmap() const { return m_hasFrame ? m_bitmap.Get() : nullptr; }
    bool HasSource() const { return !m_path.empty(); }

    void Shutdown()
    {
        if (m_engine) {
            m_engine->Shutdown();
            m_engine.Reset();
        }
        m_bitmap.Reset();
        m_tex.Reset();
        m_d2dCtx.Reset();
        m_dxgiMgr.Reset();
        m_d3dDev.Reset();
        m_path.clear();
        m_hasFrame = false;
    }

private:
    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDev;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> m_dxgiMgr;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dCtx;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_tex;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_bitmap;
    Microsoft::WRL::ComPtr<IMFMediaEngine> m_engine;
    std::wstring m_path;
    std::wstring m_stretch = L"fill";
    double m_speed = 1.0;
    bool m_active = false;
    bool m_hasFrame = false;
};

// Async disk-cached JPEG thumbnail loader for Library & Monitor cards
class ThumbnailCache {
public:
    static constexpr UINT kMsgThumbReady = WM_APP + 202;

    ~ThumbnailCache() { Shutdown(); }

    void Init(HWND hwnd, ID2D1DeviceContext* d2dCtx)
    {
        m_hwnd = hwnd;
        m_d2dCtx = d2dCtx;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_wic));

        wchar_t localApp[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0) {
            m_thumbDir = std::wstring(localApp) + L"\\Pryslo\\thumbs";
            CreateDirectoryW((std::wstring(localApp) + L"\\Pryslo").c_str(), nullptr);
            CreateDirectoryW(m_thumbDir.c_str(), nullptr);
        }

        m_running = true;
        m_worker = std::thread([this]() { WorkerLoop(); });
    }

    ID2D1Bitmap1* Get(const std::wstring& videoPath)
    {
        if (videoPath.empty() || !m_d2dCtx || !m_wic) return nullptr;
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            auto it = m_bitmaps.find(videoPath);
            if (it != m_bitmaps.end()) return it->second.Get();

            auto jit = m_readyJpegs.find(videoPath);
            if (jit != m_readyJpegs.end()) {
                auto bmp = DecodeJpegBitmap(jit->second);
                m_readyJpegs.erase(jit);
                if (bmp) {
                    if (m_bitmaps.size() >= 64) m_bitmaps.clear();
                    m_bitmaps[videoPath] = bmp;
                    return bmp.Get();
                }
                return nullptr;
            }

            if (m_queued.find(videoPath) == m_queued.end()) {
                m_queued.insert(videoPath);
                m_queue.push_back(videoPath);
                m_cv.notify_one();
            }
        }
        return nullptr;
    }

    void Shutdown()
    {
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_running = false;
        }
        m_cv.notify_all();
        if (m_worker.joinable()) m_worker.join();
        m_bitmaps.clear();
        m_wic.Reset();
        m_d2dCtx.Reset();
    }

private:
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> DecodeJpegBitmap(const std::wstring& jpgPath)
    {
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
        if (FAILED(m_wic->CreateDecoderFromFilename(jpgPath.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, &dec))) return nullptr;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(dec->GetFrame(0, &frame))) return nullptr;

        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(m_wic->CreateBitmapScaler(&scaler))) return nullptr;
        if (FAILED(scaler->Initialize(frame.Get(), 256, 144, WICBitmapInterpolationModeFant))) return nullptr;

        Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
        if (FAILED(m_wic->CreateFormatConverter(&conv))) return nullptr;
        if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return nullptr;

        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        m_d2dCtx->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp);
        return bmp;
    }

    void WorkerLoop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (true) {
            std::wstring vid;
            {
                std::unique_lock<std::mutex> lk(m_mtx);
                m_cv.wait(lk, [&]() { return !m_running || !m_queue.empty(); });
                if (!m_running) break;
                vid = m_queue.front();
                m_queue.pop_front();
            }
            if (m_thumbDir.empty()) continue;
            std::wstring jpg = m_thumbDir + L"\\" + HashVideoPath(vid) + L".jpg";
            if (GetFileAttributesW(jpg.c_str()) == INVALID_FILE_ATTRIBUTES) {
                Pryslo::ExtractVideoPosterFrame(vid.c_str(), jpg.c_str());
            }
            if (GetFileAttributesW(jpg.c_str()) != INVALID_FILE_ATTRIBUTES) {
                {
                    std::lock_guard<std::mutex> lk(m_mtx);
                    m_readyJpegs[vid] = jpg;
                }
                if (m_hwnd) PostMessageW(m_hwnd, kMsgThumbReady, 0, 0);
            }
        }
        CoUninitialize();
    }

    HWND m_hwnd = nullptr;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dCtx;
    Microsoft::WRL::ComPtr<IWICImagingFactory> m_wic;
    std::wstring m_thumbDir;

    std::mutex m_mtx;
    std::condition_variable m_cv;
    std::deque<std::wstring> m_queue;
    std::unordered_set<std::wstring> m_queued;
    std::unordered_map<std::wstring, std::wstring> m_readyJpegs;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> m_bitmaps;
    std::thread m_worker;
    bool m_running = false;
};

} // namespace PrysloUi
