#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace Pryslo {

// Lightweight WASAPI loopback audio spectrum analyzer (zero allocations in hot path)
class WasapiSpectrumCapture {
public:
    static constexpr size_t kBands = 24;
    static constexpr size_t kWindow = 1024; // ~21.3 ms at 48 kHz -> 46.8 Hz bin resolution (resolves 60-150 Hz bass)

    ~WasapiSpectrumCapture() { Shutdown(); }

    void SetActive(bool active)
    {
        if (!active) {
            if (m_started && m_audioClient) {
                m_audioClient->Stop();
                m_started = false;
            }
            m_bands.fill(0.0f);
            return;
        }
        if (!m_audioClient) {
            ULONGLONG now = GetTickCount64();
            if (now - m_lastInitAttempt < 1500) return;
            m_lastInitAttempt = now;
            Init();
        }
        if (m_audioClient && !m_started) {
            if (SUCCEEDED(m_audioClient->Start())) {
                m_started = true;
            }
        }
    }

    const std::array<float, kBands>& SampleBands()
    {
        if (!m_started || !m_captureClient) {
            for (float& b : m_bands) b *= 0.85f;
            return m_bands;
        }

        UINT32 packetLen = 0;
        HRESULT hr = m_captureClient->GetNextPacketSize(&packetLen);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            Shutdown();
            return m_bands;
        }

        bool gotSamples = false;
        while (SUCCEEDED(hr) && packetLen > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = m_captureClient->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;

            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) == 0 && data && frames > 0 && m_channels > 0) {
                for (UINT32 i = 0; i < frames; ++i) {
                    float mono = 0.0f;
                    if (m_isFloat) {
                        const float* fdata = reinterpret_cast<const float*>(data);
                        for (UINT32 c = 0; c < m_channels; ++c) mono += fdata[i * m_channels + c];
                    } else if (m_bitsPerSample == 16) {
                        const short* sdata = reinterpret_cast<const short*>(data);
                        for (UINT32 c = 0; c < m_channels; ++c) mono += sdata[i * m_channels + c] / 32768.0f;
                    } else if (m_bitsPerSample == 24) {
                        const BYTE* bdata = data + static_cast<size_t>(i) * m_channels * 3;
                        for (UINT32 c = 0; c < m_channels; ++c) {
                            int32_t v = (static_cast<int32_t>(bdata[c * 3]) << 8) |
                                        (static_cast<int32_t>(bdata[c * 3 + 1]) << 16) |
                                        (static_cast<int32_t>(bdata[c * 3 + 2]) << 24);
                            mono += static_cast<float>(v) / 2147483648.0f;
                        }
                    } else if (m_bitsPerSample == 32) {
                        const int32_t* idata = reinterpret_cast<const int32_t*>(data);
                        for (UINT32 c = 0; c < m_channels; ++c) mono += static_cast<float>(idata[i * m_channels + c]) / 2147483648.0f;
                    }
                    mono /= static_cast<float>(m_channels);
                    m_ring[m_ringPos] = mono;
                    m_ringPos = (m_ringPos + 1) % kWindow;
                }
                gotSamples = true;
            }

            m_captureClient->ReleaseBuffer(frames);
            hr = m_captureClient->GetNextPacketSize(&packetLen);
        }

        if (!gotSamples) {
            for (float& b : m_bands) b *= 0.86f;
            return m_bands;
        }

        // Goertzel 24-band logarithmic frequency energy (~55 Hz .. 10 kHz at 48 kHz)
        constexpr float kPi2 = 6.283185307f;
        float nyquistBins = static_cast<float>(kWindow) * 0.22f; // up to ~10.5 kHz
        for (size_t b = 0; b < kBands; ++b) {
            float binF = 1.2f + std::pow(static_cast<float>(b) / static_cast<float>(kBands - 1), 1.8f) * nyquistBins;
            float omega = kPi2 * binF / static_cast<float>(kWindow);
            float coeff = 2.0f * std::cos(omega);
            float q0 = 0.0f, q1 = 0.0f, q2 = 0.0f;
            for (size_t n = 0; n < kWindow; ++n) {
                float x = m_ring[(m_ringPos + n) % kWindow];
                q0 = coeff * q1 - q2 + x;
                q2 = q1;
                q1 = q0;
            }
            float mag = std::sqrt(std::max(0.0f, q1 * q1 + q2 * q2 - q1 * q2 * coeff)) / static_cast<float>(kWindow * 0.35f);
            float target = std::clamp(std::sqrt(mag) * 1.15f, 0.0f, 1.0f);
            m_bands[b] = (target > m_bands[b]) ? (m_bands[b] * 0.35f + target * 0.65f)
                                               : (m_bands[b] * 0.82f + target * 0.18f);
        }
        return m_bands;
    }

    void Shutdown()
    {
        if (m_started && m_audioClient) {
            m_audioClient->Stop();
        }
        m_started = false;
        m_captureClient.Reset();
        m_audioClient.Reset();
    }

private:
    bool Init()
    {
        Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            return false;
        }
        Microsoft::WRL::ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
            return false;
        }
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(m_audioClient.GetAddressOf()))))
        {
            return false;
        }

        WAVEFORMATEX* pwfx = nullptr;
        if (FAILED(m_audioClient->GetMixFormat(&pwfx)) || !pwfx) {
            m_audioClient.Reset();
            return false;
        }

        m_channels = pwfx->nChannels;
        m_bitsPerSample = pwfx->wBitsPerSample;
        m_isFloat = (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
        if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx);
            m_isFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        }

        HRESULT hr = m_audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            400000, // 40ms buffer
            0,
            pwfx,
            nullptr);
        CoTaskMemFree(pwfx);

        if (FAILED(hr)) {
            m_audioClient.Reset();
            return false;
        }
        if (FAILED(m_audioClient->GetService(IID_PPV_ARGS(&m_captureClient)))) {
            m_audioClient.Reset();
            return false;
        }
        return true;
    }

    Microsoft::WRL::ComPtr<IAudioClient> m_audioClient;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> m_captureClient;
    UINT32 m_channels = 2;
    UINT16 m_bitsPerSample = 32;
    bool m_isFloat = true;
    bool m_started = false;
    ULONGLONG m_lastInitAttempt = 0;
    std::array<float, kWindow> m_ring{};
    size_t m_ringPos = 0;
    std::array<float, kBands> m_bands{};
};

// Native Direct2D DeviceContext + DirectWrite overlay renderer (cached device & brushes, zero per-frame allocations)
class DesktopOverlayRenderer {
public:
    static constexpr int kHudW = 244;
    static constexpr int kHudH = 98;
    static constexpr int kVisW = 680;
    static constexpr int kVisH = 88;

    ~DesktopOverlayRenderer() { Shutdown(); }

    bool Initialize(ID3D11Device* d3dDevice, IDCompositionDevice* dcomp, IDCompositionVisual* rootVisual, int monW, int monH)
    {
        if (!d3dDevice || !dcomp || !rootVisual) return false;
        m_dcomp = dcomp;
        m_monW = monW;
        m_monH = monH;

        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&m_d2dFactory)))) {
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) return false;
        if (FAILED(m_d2dFactory->CreateDevice(dxgiDev.Get(), &m_d2dDevice))) return false;
        if (FAILED(m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dCtx))) return false;

        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.07f, 0.07f, 0.09f, 0.62f), &m_brBg);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &m_brBorder);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), &m_brFg);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.66f), &m_brFgDim);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.52f, 1.0f, 0.95f), &m_brAccent);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, m_visOpacity), &m_brBar);

        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwrite.GetAddressOf()))))
        {
            return false;
        }

        m_dwrite->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 30.0f, L"en-US", &m_fmtClock);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"en-US", &m_fmtSub);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"en-US", &m_fmtStats);

        if (FAILED(dcomp->CreateVisual(&m_hudVisual))) return false;
        if (FAILED(dcomp->CreateVisual(&m_visVisual))) return false;

        m_hudVisual->SetOffsetX(static_cast<float>(std::max(16, monW - kHudW - 28)));
        m_hudVisual->SetOffsetY(28.0f);
        m_visVisual->SetOffsetX(static_cast<float>(std::max(0, (monW - kVisW) / 2)));
        m_visVisual->SetOffsetY(static_cast<float>(std::max(0, monH - kVisH - 72)));

        rootVisual->AddVisual(m_visVisual.Get(), FALSE, nullptr);
        rootVisual->AddVisual(m_hudVisual.Get(), FALSE, nullptr);
        return true;
    }

    void Configure(bool widgetEnabled, bool showClock, bool showStats, bool visEnabled, double visOpacity)
    {
        bool changed = (m_widgetEnabled != widgetEnabled) || (m_visEnabled != visEnabled);
        m_widgetEnabled = widgetEnabled;
        m_showClock = showClock;
        m_showStats = showStats;
        m_visEnabled = visEnabled;
        float nextOp = static_cast<float>(std::clamp(visOpacity, 0.1, 1.0));
        if (std::abs(nextOp - m_visOpacity) > 0.005f) {
            m_visOpacity = nextOp;
            if (m_brBar) m_brBar->SetOpacity(m_visOpacity);
        }

        if (!m_dcomp) return;
        if (m_widgetEnabled && !m_hudSurface) {
            m_dcomp->CreateSurface(kHudW, kHudH, DXGI_FORMAT_B8G8R8A8_UNORM,
                DXGI_ALPHA_MODE_PREMULTIPLIED, &m_hudSurface);
            m_hudVisual->SetContent(m_hudSurface.Get());
        } else if (!m_widgetEnabled && m_hudSurface) {
            m_hudVisual->SetContent(nullptr);
            m_hudSurface.Reset();
        }

        if (m_visEnabled && !m_visSurface) {
            m_dcomp->CreateSurface(kVisW, kVisH, DXGI_FORMAT_B8G8R8A8_UNORM,
                DXGI_ALPHA_MODE_PREMULTIPLIED, &m_visSurface);
            m_visVisual->SetContent(m_visSurface.Get());
        } else if (!m_visEnabled && m_visSurface) {
            m_visVisual->SetContent(nullptr);
            m_visSurface.Reset();
        }

        m_spectrum.SetActive(m_visEnabled);
        if (changed) {
            m_lastHudTick = 0;
            m_dcomp->Commit();
        }
    }

    void Tick(bool paused)
    {
        m_spectrum.SetActive(m_visEnabled && !paused);
        if (paused) return;

        bool needCommit = false;
        ULONGLONG now = GetTickCount64();

        if (m_widgetEnabled && m_hudSurface && (now - m_lastHudTick >= 1000)) {
            m_lastHudTick = now;
            DrawHud();
            needCommit = true;
        }
        if (m_visEnabled && m_visSurface) {
            DrawVisualizer();
            needCommit = true;
        }
        if (needCommit && m_dcomp) {
            m_dcomp->Commit();
        }
    }

    void Shutdown()
    {
        m_spectrum.Shutdown();
        m_hudSurface.Reset();
        m_visSurface.Reset();
        m_hudVisual.Reset();
        m_visVisual.Reset();
        m_brBg.Reset();
        m_brBorder.Reset();
        m_brFg.Reset();
        m_brFgDim.Reset();
        m_brAccent.Reset();
        m_brBar.Reset();
        m_fmtClock.Reset();
        m_fmtSub.Reset();
        m_fmtStats.Reset();
        m_dwrite.Reset();
        m_d2dCtx.Reset();
        m_d2dDevice.Reset();
        m_d2dFactory.Reset();
        m_dcomp = nullptr;
    }

private:
    float SampleCpuPercent()
    {
        FILETIME idle{}, kernel{}, user{};
        if (!GetSystemTimes(&idle, &kernel, &user)) return m_lastCpu;
        auto toU64 = [](const FILETIME& ft) -> ULONGLONG {
            return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        };
        ULONGLONG i = toU64(idle), k = toU64(kernel), u = toU64(user);
        if (m_hasPrevCpu) {
            ULONGLONG di = i - m_prevIdle;
            ULONGLONG dk = k - m_prevKernel;
            ULONGLONG du = u - m_prevUser;
            ULONGLONG tot = dk + du;
            if (tot > 0) {
                m_lastCpu = std::clamp(100.0f * static_cast<float>(tot - di) / static_cast<float>(tot), 0.0f, 100.0f);
            }
        }
        m_prevIdle = i; m_prevKernel = k; m_prevUser = u;
        m_hasPrevCpu = true;
        return m_lastCpu;
    }

    bool BeginSurfaceDraw(IDCompositionSurface* surface, POINT& outOffset)
    {
        if (!surface || !m_d2dCtx) return false;
        Microsoft::WRL::ComPtr<IDXGISurface> dxgiSurf;
        if (FAILED(surface->BeginDraw(nullptr, IID_PPV_ARGS(&dxgiSurf), &outOffset))) return false;

        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> targetBmp;
        if (FAILED(m_d2dCtx->CreateBitmapFromDxgiSurface(dxgiSurf.Get(), &bp, &targetBmp))) {
            surface->EndDraw();
            return false;
        }
        m_d2dCtx->SetTarget(targetBmp.Get());
        m_d2dCtx->BeginDraw();
        m_d2dCtx->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(outOffset.x), static_cast<float>(outOffset.y)));
        m_d2dCtx->Clear(D2D1::ColorF(0, 0, 0, 0));
        return true;
    }

    void EndSurfaceDraw(IDCompositionSurface* surface)
    {
        m_d2dCtx->EndDraw();
        m_d2dCtx->SetTarget(nullptr);
        surface->EndDraw();
    }

    void DrawHud()
    {
        POINT off{};
        if (!BeginSurfaceDraw(m_hudSurface.Get(), off)) return;

        D2D1_ROUNDED_RECT pill{ D2D1::RectF(1.0f, 1.0f, kHudW - 1.0f, kHudH - 1.0f), 12.0f, 12.0f };
        m_d2dCtx->FillRoundedRectangle(pill, m_brBg.Get());
        m_d2dCtx->DrawRoundedRectangle(pill, m_brBorder.Get(), 1.0f);

        float y = 12.0f;
        if (m_showClock && m_fmtClock && m_fmtSub) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            wchar_t timeBuf[32]{};
            swprintf_s(timeBuf, L"%02u:%02u", st.wHour, st.wMinute);
            m_d2dCtx->DrawText(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), m_fmtClock.Get(),
                D2D1::RectF(16.0f, y, kHudW - 16.0f, y + 36.0f), m_brFg.Get());

            wchar_t dateBuf[64]{};
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"ddd, MMM d", dateBuf, ARRAYSIZE(dateBuf), nullptr);
            m_d2dCtx->DrawText(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), m_fmtSub.Get(),
                D2D1::RectF(16.0f, y + 36.0f, kHudW - 16.0f, y + 56.0f), m_brFgDim.Get());
            y += 58.0f;
        } else {
            y = 38.0f;
        }

        if (m_showStats && m_fmtStats) {
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            float cpu = SampleCpuPercent();
            wchar_t statBuf[64]{};
            swprintf_s(statBuf, L"CPU %.0f%%   ·   RAM %lu%%", cpu, ms.dwMemoryLoad);
            m_d2dCtx->DrawText(statBuf, static_cast<UINT32>(wcslen(statBuf)), m_fmtStats.Get(),
                D2D1::RectF(16.0f, y, kHudW - 16.0f, y + 22.0f), m_brAccent.Get());
        }

        EndSurfaceDraw(m_hudSurface.Get());
    }

    void DrawVisualizer()
    {
        const auto& bands = m_spectrum.SampleBands();
        POINT off{};
        if (!BeginSurfaceDraw(m_visSurface.Get(), off)) return;

        constexpr float gap = 10.0f;
        float totalW = static_cast<float>(kVisW);
        float barW = (totalW - gap * (WasapiSpectrumCapture::kBands - 1)) / static_cast<float>(WasapiSpectrumCapture::kBands);
        for (size_t i = 0; i < WasapiSpectrumCapture::kBands; ++i) {
            float h = std::max(4.0f, bands[i] * (kVisH - 8.0f));
            float x = static_cast<float>(i) * (barW + gap);
            float y = static_cast<float>(kVisH) - h;
            D2D1_ROUNDED_RECT rr{ D2D1::RectF(x, y, x + barW, static_cast<float>(kVisH)), barW * 0.45f, barW * 0.45f };
            m_d2dCtx->FillRoundedRectangle(rr, m_brBar.Get());
        }

        EndSurfaceDraw(m_visSurface.Get());
    }

    IDCompositionDevice* m_dcomp = nullptr;
    int m_monW = 1920;
    int m_monH = 1080;
    bool m_widgetEnabled = false;
    bool m_showClock = true;
    bool m_showStats = true;
    bool m_visEnabled = false;
    float m_visOpacity = 0.75f;
    ULONGLONG m_lastHudTick = 0;

    ULONGLONG m_prevIdle = 0, m_prevKernel = 0, m_prevUser = 0;
    bool m_hasPrevCpu = false;
    float m_lastCpu = 0.0f;

    WasapiSpectrumCapture m_spectrum;
    Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory;
    Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dCtx;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brBg, m_brBorder, m_brFg, m_brFgDim, m_brAccent, m_brBar;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwrite;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtClock, m_fmtSub, m_fmtStats;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_hudVisual, m_visVisual;
    Microsoft::WRL::ComPtr<IDCompositionSurface> m_hudSurface, m_visSurface;
};

} // namespace Pryslo
