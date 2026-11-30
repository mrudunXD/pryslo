#pragma once

#include "../common/PosterHelper.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <mfapi.h>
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

        if (_wcsicmp(path.c_str(), m_path.c_str()) == 0) {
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
        if (m_active) m_engine->Play();
        else m_engine->Pause();
    }

    void SetActive(bool active)
    {
        if (m_active == active) return;
        m_active = active;
        if (!active) {
            // Release Media Foundation decoder & file stream buffers immediately when not previewing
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
            } else { // fill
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
    static std::wstring HashPath(const std::wstring& p)
    {
        uint64_t h = 14695981039346656037ULL;
        for (wchar_t c : p) {
            h ^= static_cast<uint64_t>(towlower(c));
            h *= 1099511628211ULL;
        }
        wchar_t buf[32]{};
        swprintf_s(buf, L"%016llX.jpg", static_cast<unsigned long long>(h));
        return buf;
    }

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
            std::wstring jpg = m_thumbDir + L"\\" + HashPath(vid);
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
