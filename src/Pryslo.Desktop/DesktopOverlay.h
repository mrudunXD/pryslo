#pragma once

#include "../common/SmtcHelper.h"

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
#include <string>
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

// Native Direct2D DeviceContext + DirectWrite overlay renderer (lazy surfaces, cached brushes, zero per-frame allocations)
class DesktopOverlayRenderer {
public:
    static constexpr int kHudW   = 252;
    static constexpr int kHudH   = 104;
    static constexpr int kMediaW = 318;
    static constexpr int kMediaH = 74;
    static constexpr int kPomoW  = 236;
    static constexpr int kPomoH  = 64;
    static constexpr int kVisW   = 680;
    static constexpr int kVisH   = 88;

    ~DesktopOverlayRenderer() { Shutdown(); }

    bool Initialize(ID3D11Device* d3dDevice, IDCompositionDevice* dcomp, IDCompositionVisual* rootVisual,
                    int anchorX, int anchorY, int anchorW, int anchorH, float dpiScale = 1.0f)
    {
        if (!d3dDevice || !dcomp || !rootVisual) return false;
        m_dcomp = dcomp;
        m_monW = std::max(1, anchorW);
        m_monH = std::max(1, anchorH);
        m_dpiScale = std::clamp(dpiScale, 1.0f, 4.0f);

        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, IID_PPV_ARGS(&m_d2dFactory)))) {
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) return false;
        if (FAILED(m_d2dFactory->CreateDevice(dxgiDev.Get(), &m_d2dDevice))) return false;
        if (FAILED(m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dCtx))) return false;
        m_d2dCtx->SetDpi(96.0f * m_dpiScale, 96.0f * m_dpiScale);

        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.07f, 0.10f, 0.68f), &m_brBg);
        {
            D2D1_GRADIENT_STOP stops[2] = {
                { 0.0f, D2D1::ColorF(0.16f, 0.18f, 0.24f, 0.74f) },
                { 1.0f, D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.80f) }
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(m_d2dCtx->CreateGradientStopCollection(stops, 2, &sc))) {
                m_d2dCtx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, 110.0f)),
                    sc.Get(), &m_brGlassGrad);
            }
        }
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f), &m_brShadow);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &m_brBorder);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f), &m_brSpecular);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f), &m_brTrackBg);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f), &m_brFg);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.66f), &m_brFgDim);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.52f, 1.0f, 0.95f), &m_brAccent);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.52f, 1.0f, 0.95f), &m_brMediaAccent);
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
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"en-US", &m_fmtTitle);
        m_dwrite->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 22.0f, L"en-US", &m_fmtPomo);

        for (auto* fmt : { m_fmtTitle.Get(), m_fmtSub.Get() }) {
            if (fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                Microsoft::WRL::ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(m_dwrite->CreateEllipsisTrimmingSign(fmt, &ell))) {
                    fmt->SetTrimming(&trim, ell.Get());
                }
            }
        }

        if (FAILED(dcomp->CreateVisual(&m_hudVisual))) return false;
        if (FAILED(dcomp->CreateVisual(&m_mediaVisual))) return false;
        if (FAILED(dcomp->CreateVisual(&m_pomoVisual))) return false;
        if (FAILED(dcomp->CreateVisual(&m_visVisual))) return false;

        int hudPxW   = static_cast<int>(std::lround(kHudW * m_dpiScale));
        int mediaPxH = static_cast<int>(std::lround(kMediaH * m_dpiScale));
        int visPxW   = static_cast<int>(std::lround(kVisW * m_dpiScale));
        int visPxH   = static_cast<int>(std::lround(kVisH * m_dpiScale));
        float marginPx = 28.0f * m_dpiScale;
        float bottomMarginPx = 68.0f * m_dpiScale;

        m_hudVisual->SetOffsetX(static_cast<float>(anchorX) + std::max(16.0f, static_cast<float>(m_monW - hudPxW) - marginPx));
        m_hudVisual->SetOffsetY(static_cast<float>(anchorY) + marginPx);

        m_pomoVisual->SetOffsetX(static_cast<float>(anchorX) + marginPx);
        m_pomoVisual->SetOffsetY(static_cast<float>(anchorY) + marginPx);

        m_mediaVisual->SetOffsetX(static_cast<float>(anchorX) + marginPx);
        m_mediaVisual->SetOffsetY(static_cast<float>(anchorY) + std::max(16.0f, static_cast<float>(m_monH - mediaPxH) - bottomMarginPx));

        m_visVisual->SetOffsetX(static_cast<float>(anchorX) + std::max(0.0f, static_cast<float>(m_monW - visPxW) * 0.5f));
        m_visVisual->SetOffsetY(static_cast<float>(anchorY) + std::max(0.0f, static_cast<float>(m_monH - visPxH) - bottomMarginPx));

        rootVisual->AddVisual(m_visVisual.Get(), FALSE, nullptr);
        rootVisual->AddVisual(m_mediaVisual.Get(), FALSE, nullptr);
        rootVisual->AddVisual(m_pomoVisual.Get(), FALSE, nullptr);
        rootVisual->AddVisual(m_hudVisual.Get(), FALSE, nullptr);
        return true;
    }

    void SetAccentColor(COLORREF rgb)
    {
        if (rgb == m_accentRgb) return;
        m_accentRgb = rgb;
        float r = GetRValue(rgb) / 255.0f;
        float g = GetGValue(rgb) / 255.0f;
        float b = GetBValue(rgb) / 255.0f;
        if (m_brAccent) m_brAccent->SetColor(D2D1::ColorF(r, g, b, 0.96f));
        if (m_chameleonActive && m_brBar) m_brBar->SetColor(D2D1::ColorF(r, g, b, m_visOpacity));
        m_lastHudTick = 0;
    }

    void Configure(
        bool widgetEnabled,
        bool showClock,
        bool showStats,
        bool visEnabled,
        double visOpacity,
        bool nowPlayingEnabled = false,
        bool pomodoroEnabled = false,
        int pomoWorkMin = 25,
        int pomoBreakMin = 5,
        const std::wstring& ambientName = L"none",
        bool chameleon = false)
    {
        bool changed = (m_widgetEnabled != widgetEnabled) || (m_visEnabled != visEnabled) ||
                       (m_showClock != showClock) || (m_showStats != showStats) ||
                       (m_nowPlayingEnabled != nowPlayingEnabled) || (m_pomodoroEnabled != pomodoroEnabled) ||
                       (m_ambientName != ambientName) || (m_chameleonActive != chameleon);
        m_widgetEnabled = widgetEnabled;
        m_showClock = showClock;
        m_showStats = showStats;
        m_visEnabled = visEnabled;
        m_nowPlayingEnabled = nowPlayingEnabled;
        m_pomodoroEnabled = pomodoroEnabled;
        m_pomoWorkSec = std::clamp(pomoWorkMin, 1, 120) * 60;
        m_pomoBreakSec = std::clamp(pomoBreakMin, 1, 60) * 60;
        if (m_pomoRemainingSec <= 0) {
            m_pomoRemainingSec = m_pomoWorkSec;
        }
        m_ambientName = ambientName;
        m_chameleonActive = chameleon;

        float nextOp = static_cast<float>(std::clamp(visOpacity, 0.1, 1.0));
        if (std::abs(nextOp - m_visOpacity) > 0.005f || changed) {
            m_visOpacity = nextOp;
            if (m_brBar) {
                if (m_chameleonActive) {
                    m_brBar->SetColor(D2D1::ColorF(GetRValue(m_accentRgb) / 255.0f, GetGValue(m_accentRgb) / 255.0f, GetBValue(m_accentRgb) / 255.0f, m_visOpacity));
                } else {
                    m_brBar->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, m_visOpacity));
                }
            }
        }

        if (!m_dcomp) return;
        EnsureSurface(m_widgetEnabled && (m_showClock || m_showStats), kHudW, kHudH, m_hudSurface, m_hudVisual);
        EnsureSurface(m_visEnabled, kVisW, kVisH, m_visSurface, m_visVisual);
        EnsureSurface(m_pomodoroEnabled, kPomoW, kPomoH, m_pomoSurface, m_pomoVisual);
        if (!m_nowPlayingEnabled && m_mediaSurface) {
            m_mediaVisual->SetContent(nullptr);
            m_mediaSurface.Reset();
            m_artBmp.Reset();
            m_cachedArtGen = 0;
        }

        m_smtc.SetEnabled(m_nowPlayingEnabled);
        m_spectrum.SetActive(m_visEnabled);
        if (changed) {
            m_lastHudTick = 0;
            m_lastPomoTick = 0;
            m_lastMediaTick = 0;
            m_dcomp->Commit();
        }
    }

    void TogglePomodoro()
    {
        m_pomoPaused = !m_pomoPaused;
        m_lastPomoTick = 0;
    }

    void Tick(bool paused)
    {
        m_spectrum.SetActive(m_visEnabled && !paused);
        m_smtc.SetEnabled(m_nowPlayingEnabled && !paused);
        if (paused) return;

        bool needCommit = false;
        ULONGLONG now = GetTickCount64();

        if (m_widgetEnabled && m_hudSurface && (now - m_lastHudTick >= 1000)) {
            m_lastHudTick = now;
            DrawHud();
            needCommit = true;
        }

        if (m_pomodoroEnabled && m_pomoSurface && (now - m_lastPomoTick >= 1000)) {
            if (m_lastPomoTick != 0 && !m_pomoPaused) {
                --m_pomoRemainingSec;
                if (m_pomoRemainingSec <= 0) {
                    m_pomoIsBreak = !m_pomoIsBreak;
                    m_pomoRemainingSec = m_pomoIsBreak ? m_pomoBreakSec : m_pomoWorkSec;
                }
            }
            m_lastPomoTick = now;
            DrawPomodoro();
            needCommit = true;
        }

        if (m_nowPlayingEnabled && (now - m_lastMediaTick >= 500)) {
            m_lastMediaTick = now;
            NowPlayingInfo info = m_smtc.Snapshot();
            if (info.active) {
                if (!m_mediaSurface) {
                    EnsureSurface(true, kMediaW, kMediaH, m_mediaSurface, m_mediaVisual);
                }
                if (m_mediaSurface) {
                    DrawMedia(info);
                    needCommit = true;
                }
            } else if (m_mediaSurface) {
                m_mediaVisual->SetContent(nullptr);
                m_mediaSurface.Reset();
                needCommit = true;
            }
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
        m_smtc.Shutdown();
        m_artBmp.Reset();
        m_artBrush.Reset();
        m_hudSurface.Reset();
        m_mediaSurface.Reset();
        m_pomoSurface.Reset();
        m_visSurface.Reset();
        m_hudVisual.Reset();
        m_mediaVisual.Reset();
        m_pomoVisual.Reset();
        m_visVisual.Reset();
        m_brBg.Reset();
        m_brGlassGrad.Reset();
        m_brShadow.Reset();
        m_brBorder.Reset();
        m_brSpecular.Reset();
        m_brTrackBg.Reset();
        m_brFg.Reset();
        m_brFgDim.Reset();
        m_brAccent.Reset();
        m_brMediaAccent.Reset();
        m_brBar.Reset();
        m_fmtClock.Reset();
        m_fmtSub.Reset();
        m_fmtStats.Reset();
        m_fmtTitle.Reset();
        m_fmtPomo.Reset();
        m_dwrite.Reset();
        m_d2dCtx.Reset();
        m_d2dDevice.Reset();
        m_d2dFactory.Reset();
        m_dcomp = nullptr;
    }

private:
    void EnsureSurface(
        bool want,
        int dipW,
        int dipH,
        Microsoft::WRL::ComPtr<IDCompositionSurface>& surf,
        Microsoft::WRL::ComPtr<IDCompositionVisual>& vis)
    {
        if (want && !surf && vis && m_dcomp) {
            UINT pxW = static_cast<UINT>(std::max(1L, std::lround(dipW * m_dpiScale)));
            UINT pxH = static_cast<UINT>(std::max(1L, std::lround(dipH * m_dpiScale)));
            m_dcomp->CreateSurface(pxW, pxH, DXGI_FORMAT_B8G8R8A8_UNORM,
                DXGI_ALPHA_MODE_PREMULTIPLIED, &surf);
            vis->SetContent(surf.Get());
        } else if (!want && surf) {
            if (vis) vis->SetContent(nullptr);
            surf.Reset();
        }
    }

    void DrawGlassCard(float w, float h, float radius = 14.0f)
    {
        if (m_brShadow) {
            D2D1_ROUNDED_RECT sh{ D2D1::RectF(1.0f, 2.5f, w - 1.0f, h - 0.5f), radius, radius };
            m_d2dCtx->FillRoundedRectangle(sh, m_brShadow.Get());
        }
        D2D1_ROUNDED_RECT pill{ D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 2.0f), radius, radius };
        if (m_brGlassGrad) {
            m_brGlassGrad->SetEndPoint(D2D1::Point2F(0.0f, h));
            m_d2dCtx->FillRoundedRectangle(pill, m_brGlassGrad.Get());
        } else {
            m_d2dCtx->FillRoundedRectangle(pill, m_brBg.Get());
        }
        m_d2dCtx->DrawRoundedRectangle(pill, m_brBorder.Get(), 1.0f);
        m_d2dCtx->DrawLine(D2D1::Point2F(radius, 1.3f), D2D1::Point2F(w - radius, 1.3f), m_brSpecular.Get(), 0.9f);
    }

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
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f * m_dpiScale, 96.0f * m_dpiScale);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> targetBmp;
        if (FAILED(m_d2dCtx->CreateBitmapFromDxgiSurface(dxgiSurf.Get(), &bp, &targetBmp))) {
            surface->EndDraw();
            return false;
        }
        m_d2dCtx->SetTarget(targetBmp.Get());
        m_d2dCtx->BeginDraw();
        m_d2dCtx->SetTransform(D2D1::Matrix3x2F::Translation(
            static_cast<float>(outOffset.x) / m_dpiScale,
            static_cast<float>(outOffset.y) / m_dpiScale));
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

        DrawGlassCard(static_cast<float>(kHudW), static_cast<float>(kHudH));

        float y = 11.0f;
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
                D2D1::RectF(16.0f, y + 36.0f, kHudW - 16.0f, y + 54.0f), m_brFgDim.Get());
            y += 58.0f;
        } else {
            y = 32.0f;
        }

        if (m_showStats && m_fmtStats) {
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            float cpu = SampleCpuPercent();
            wchar_t statBuf[64]{};
            swprintf_s(statBuf, L"CPU %.0f%%   ·   RAM %lu%%", cpu, ms.dwMemoryLoad);
            m_d2dCtx->DrawText(statBuf, static_cast<UINT32>(wcslen(statBuf)), m_fmtStats.Get(),
                D2D1::RectF(16.0f, y, kHudW - 16.0f, y + 18.0f), m_brAccent.Get());

            // Sleek thin CPU & RAM progress bars
            float barW = (kHudW - 40.0f) * 0.5f;
            float by = y + 21.0f;
            D2D1_ROUNDED_RECT bg1{ D2D1::RectF(16.0f, by, 16.0f + barW, by + 3.0f), 1.5f, 1.5f };
            D2D1_ROUNDED_RECT bg2{ D2D1::RectF(24.0f + barW, by, 24.0f + barW * 2.0f, by + 3.0f), 1.5f, 1.5f };
            m_d2dCtx->FillRoundedRectangle(bg1, m_brTrackBg.Get());
            m_d2dCtx->FillRoundedRectangle(bg2, m_brTrackBg.Get());

            float cFill = std::max(3.0f, barW * std::clamp(cpu / 100.0f, 0.0f, 1.0f));
            float rFill = std::max(3.0f, barW * std::clamp(ms.dwMemoryLoad / 100.0f, 0.0f, 1.0f));
            m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(16.0f, by, 16.0f + cFill, by + 3.0f), 1.5f, 1.5f), m_brAccent.Get());
            m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(24.0f + barW, by, 24.0f + barW + rFill, by + 3.0f), 1.5f, 1.5f), m_brFgDim.Get());
        }

        EndSurfaceDraw(m_hudSurface.Get());
    }

    void DrawMedia(const NowPlayingInfo& media)
    {
        if (media.artGeneration != m_cachedArtGen) {
            m_cachedArtGen = media.artGeneration;
            m_artBmp.Reset();
            m_artBrush.Reset();
            if (!media.artBgra.empty() && media.artWidth > 0 && media.artHeight > 0 && m_d2dCtx) {
                D2D1_BITMAP_PROPERTIES1 abp = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(m_d2dCtx->CreateBitmap(D2D1::SizeU(media.artWidth, media.artHeight),
                    media.artBgra.data(), media.artWidth * 4, &abp, &m_artBmp)))
                {
                    m_d2dCtx->CreateBitmapBrush(
                        m_artBmp.Get(),
                        D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR),
                        &m_artBrush);
                }
            }
            if (m_brMediaAccent) {
                uint32_t argb = media.accentArgb;
                m_brMediaAccent->SetColor(D2D1::ColorF(
                    ((argb >> 16) & 0xFF) / 255.0f,
                    ((argb >> 8) & 0xFF) / 255.0f,
                    (argb & 0xFF) / 255.0f, 0.96f));
            }
        }

        POINT off{};
        if (!BeginSurfaceDraw(m_mediaSurface.Get(), off)) return;

        DrawGlassCard(static_cast<float>(kMediaW), static_cast<float>(kMediaH), 16.0f);

        D2D1_RECT_F artRect{ 12.0f, 12.0f, 62.0f, 62.0f };
        if (m_artBrush && m_artBmp) {
            auto bsz = m_artBmp->GetSize();
            float sx = 50.0f / std::max(1.0f, bsz.width);
            float sy = 50.0f / std::max(1.0f, bsz.height);
            m_artBrush->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(artRect.left, artRect.top));
            m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(artRect, 9.0f, 9.0f), m_artBrush.Get());
        } else {
            m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(artRect, 8.0f, 8.0f), m_brTrackBg.Get());
            m_d2dCtx->DrawText(L"\u266B", 1, m_fmtPomo.Get(), D2D1::RectF(24.0f, 20.0f, 56.0f, 54.0f), m_brMediaAccent.Get());
        }

        m_d2dCtx->DrawText(media.title.c_str(), static_cast<UINT32>(media.title.size()), m_fmtTitle.Get(),
            D2D1::RectF(74.0f, 12.0f, kMediaW - 14.0f, 32.0f), m_brFg.Get());
        m_d2dCtx->DrawText(media.artist.c_str(), static_cast<UINT32>(media.artist.size()), m_fmtSub.Get(),
            D2D1::RectF(74.0f, 32.0f, kMediaW - 14.0f, 50.0f), m_brFgDim.Get());

        float frac = (media.durationSec > 1.0)
            ? static_cast<float>(std::clamp(media.positionSec / media.durationSec, 0.0, 1.0))
            : (media.playing ? 0.45f : 0.0f);
        D2D1_ROUNDED_RECT trackBg{ D2D1::RectF(74.0f, 57.0f, kMediaW - 16.0f, 60.5f), 1.75f, 1.75f };
        m_d2dCtx->FillRoundedRectangle(trackBg, m_brTrackBg.Get());
        if (frac > 0.01f) {
            float fillR = 74.0f + (kMediaW - 90.0f) * frac;
            m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(74.0f, 57.0f, fillR, 60.5f), 1.75f, 1.75f),
                m_brMediaAccent.Get());
        }

        EndSurfaceDraw(m_mediaSurface.Get());
    }

    void DrawPomodoro()
    {
        POINT off{};
        if (!BeginSurfaceDraw(m_pomoSurface.Get(), off)) return;

        DrawGlassCard(static_cast<float>(kPomoW), static_cast<float>(kPomoH), 14.0f);

        int mins = m_pomoRemainingSec / 60;
        int secs = m_pomoRemainingSec % 60;
        wchar_t tBuf[32]{};
        swprintf_s(tBuf, L"%02d:%02d", mins, secs);
        m_d2dCtx->DrawText(tBuf, static_cast<UINT32>(wcslen(tBuf)), m_fmtPomo.Get(),
            D2D1::RectF(16.0f, 11.0f, 112.0f, 44.0f), m_brFg.Get());

        const wchar_t* badge = m_pomoPaused ? L"PAUSED" : (m_pomoIsBreak ? L"BREAK" : L"FOCUS");
        m_d2dCtx->DrawText(badge, static_cast<UINT32>(wcslen(badge)), m_fmtStats.Get(),
            D2D1::RectF(112.0f, 13.0f, kPomoW - 14.0f, 30.0f), m_brAccent.Get());

        const wchar_t* ambLabel = L"Quiet Mode";
        if (m_ambientName == L"rain") ambLabel = L"Soft Rain";
        else if (m_ambientName == L"brown") ambLabel = L"Brown Noise";
        else if (m_ambientName == L"wind") ambLabel = L"Alpine Wind";
        m_d2dCtx->DrawText(ambLabel, static_cast<UINT32>(wcslen(ambLabel)), m_fmtSub.Get(),
            D2D1::RectF(112.0f, 30.0f, kPomoW - 14.0f, 48.0f), m_brFgDim.Get());

        int total = std::max(1, m_pomoIsBreak ? m_pomoBreakSec : m_pomoWorkSec);
        float frac = 1.0f - static_cast<float>(m_pomoRemainingSec) / static_cast<float>(total);
        D2D1_ROUNDED_RECT bg{ D2D1::RectF(16.0f, 52.0f, kPomoW - 16.0f, 55.5f), 1.75f, 1.75f };
        m_d2dCtx->FillRoundedRectangle(bg, m_brTrackBg.Get());
        if (frac > 0.01f) {
            float fillR = 16.0f + (kPomoW - 32.0f) * std::clamp(frac, 0.0f, 1.0f);
            m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(16.0f, 52.0f, fillR, 55.5f), 1.75f, 1.75f), m_brAccent.Get());
        }

        EndSurfaceDraw(m_pomoSurface.Get());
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
    float m_dpiScale = 1.0f;
    bool m_widgetEnabled = false;
    bool m_showClock = true;
    bool m_showStats = true;
    bool m_visEnabled = false;
    bool m_nowPlayingEnabled = false;
    bool m_pomodoroEnabled = false;
    bool m_chameleonActive = false;
    float m_visOpacity = 0.75f;
    COLORREF m_accentRgb = RGB(10, 132, 255);
    std::wstring m_ambientName = L"none";

    int m_pomoWorkSec = 25 * 60;
    int m_pomoBreakSec = 5 * 60;
    int m_pomoRemainingSec = 25 * 60;
    bool m_pomoIsBreak = false;
    bool m_pomoPaused = false;

    ULONGLONG m_lastHudTick = 0;
    ULONGLONG m_lastPomoTick = 0;
    ULONGLONG m_lastMediaTick = 0;
    uint32_t m_cachedArtGen = 0;

    ULONGLONG m_prevIdle = 0, m_prevKernel = 0, m_prevUser = 0;
    bool m_hasPrevCpu = false;
    float m_lastCpu = 0.0f;

    WasapiSpectrumCapture m_spectrum;
    SmtcMonitor m_smtc;
    Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory;
    Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dCtx;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_artBmp;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush> m_artBrush;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> m_brGlassGrad;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brBg, m_brShadow, m_brBorder, m_brSpecular, m_brTrackBg;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brFg, m_brFgDim, m_brAccent, m_brMediaAccent, m_brBar;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwrite;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtClock, m_fmtSub, m_fmtStats, m_fmtTitle, m_fmtPomo;
    Microsoft::WRL::ComPtr<IDCompositionVisual> m_hudVisual, m_mediaVisual, m_pomoVisual, m_visVisual;
    Microsoft::WRL::ComPtr<IDCompositionSurface> m_hudSurface, m_mediaSurface, m_pomoSurface, m_visSurface;
};

} // namespace Pryslo
