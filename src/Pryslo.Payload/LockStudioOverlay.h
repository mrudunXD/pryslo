#pragma once

#include "../common/JsonConfig.h"
#include "../common/SmtcHelper.h"

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <windows.ui.xaml.media.dxinterop.h>
#include <wrl/client.h>

#include <winrt/Windows.UI.Xaml.Controls.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace Pryslo {

// Transparent Direct2D + DirectWrite SwapChainPanel overlay for LockApp.exe:
// Renders custom editorial/dot-matrix/flip/HUD clocks, SMTC Now Playing frosted pill, and battery capsule.
class LockStudioOverlay {
public:
    ~LockStudioOverlay() { Shutdown(); }

    bool Initialize(
        const winrt::Windows::UI::Xaml::Controls::SwapChainPanel& panel,
        uint32_t dipW,
        uint32_t dipH,
        const LockExtraSettings& settings)
    {
        Shutdown();

        float sx = panel.CompositionScaleX();
        float sy = panel.CompositionScaleY();
        if (sx < 0.25f) sx = 1.0f;
        if (sy < 0.25f) sy = 1.0f;

        uint32_t pxW = static_cast<uint32_t>(std::lround(std::max(200u, dipW) * sx));
        uint32_t pxH = static_cast<uint32_t>(std::lround(std::max(200u, dipH) * sy));

        D3D_FEATURE_LEVEL flOut{};
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_d3dDev, &flOut, &m_d3dCtx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                &m_d3dDev, &flOut, &m_d3dCtx);
        }
        if (FAILED(hr) || !m_d3dDev) return false;

        Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(m_d3dDev.As(&mt))) mt->SetMultithreadProtected(TRUE);

        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
        if (FAILED(m_d3dDev.As(&dxgiDev))) return false;
        if (FAILED(dxgiDev->GetAdapter(&adapter))) return false;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = pxW;
        desc.Height = pxH;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        if (FAILED(factory->CreateSwapChainForComposition(m_d3dDev.Get(), &desc, nullptr, &m_swapChain))) {
            return false;
        }

        auto nativePanel = panel.try_as<ISwapChainPanelNative>();
        if (!nativePanel || FAILED(nativePanel->SetSwapChain(m_swapChain.Get()))) {
            return false;
        }
        m_swapChain.As(&m_swapChain2);

        m_scaleX = sx;
        m_scaleY = sy;
        m_dipW = static_cast<float>(dipW);
        m_dipH = static_cast<float>(dipH);
        m_pxW = pxW;
        m_pxH = pxH;
        ApplyMatrix();

        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, IID_PPV_ARGS(&m_d2dFactory)))) return false;
        if (FAILED(m_d2dFactory->CreateDevice(dxgiDev.Get(), &m_d2dDevice))) return false;
        if (FAILED(m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dCtx))) return false;
        m_d2dCtx->SetDpi(96.0f * m_scaleX, 96.0f * m_scaleY);

        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwrite.GetAddressOf())))) return false;

        CreateResources();

        {
            std::lock_guard<std::mutex> lk(m_cfgMtx);
            m_settings = settings;
        }
        m_smtc.SetEnabled(settings.lockNowPlaying);

        m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_stop.store(false);
        m_paused.store(false);
        m_thread = std::thread([this]() { RenderThread(); });
        return true;
    }

    void UpdateSettings(const LockExtraSettings& settings)
    {
        {
            std::lock_guard<std::mutex> lk(m_cfgMtx);
            m_settings = settings;
        }
        m_smtc.SetEnabled(settings.lockNowPlaying);
        if (m_wakeEvent) SetEvent(m_wakeEvent);
    }

    void SetPaused(bool paused)
    {
        m_paused.store(paused);
        m_smtc.SetEnabled(!paused && m_settings.lockNowPlaying);
        if (m_wakeEvent) SetEvent(m_wakeEvent);
    }

    void Shutdown()
    {
        m_stop.store(true);
        m_paused.store(false);
        if (m_wakeEvent) SetEvent(m_wakeEvent);
        if (m_thread.joinable()) m_thread.join();
        if (m_wakeEvent) { CloseHandle(m_wakeEvent); m_wakeEvent = nullptr; }
        m_smtc.Shutdown();

        m_artBmp.Reset();
        m_artBrush.Reset();
        m_brWhite.Reset();
        m_brDimWhite.Reset();
        m_brShadow.Reset();
        m_brGlassBg.Reset();
        m_brGlassBorder.Reset();
        m_brGlassSpecular.Reset();
        m_brAccent.Reset();
        m_brFlipCard.Reset();
        m_fmtMinClock.Reset();
        m_fmtEditClock.Reset();
        m_fmtHudClock.Reset();
        m_fmtDate.Reset();
        m_fmtTitle.Reset();
        m_fmtSub.Reset();
        m_fmtSmall.Reset();
        m_dwrite.Reset();
        m_d2dCtx.Reset();
        m_d2dDevice.Reset();
        m_d2dFactory.Reset();
        m_swapChain2.Reset();
        m_swapChain.Reset();
        m_d3dCtx.Reset();
        m_d3dDev.Reset();
    }

private:
    void ApplyMatrix()
    {
        if (!m_swapChain2) return;
        DXGI_MATRIX_3X2_F m{};
        m._11 = 1.0f / (m_scaleX > 0.25f ? m_scaleX : 1.0f);
        m._22 = 1.0f / (m_scaleY > 0.25f ? m_scaleY : 1.0f);
        m_swapChain2->SetMatrixTransform(&m);
    }

    void CreateResources()
    {
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &m_brWhite);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f), &m_brDimWhite);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.42f), &m_brShadow);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.07f, 0.10f, 0.68f), &m_brGlassBg);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &m_brGlassBorder);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), &m_brGlassSpecular);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.52f, 1.0f, 0.95f), &m_brAccent);
        m_d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.10f, 0.14f, 0.84f), &m_brFlipCard);

        auto mkFmt = [&](const wchar_t* font, DWRITE_FONT_WEIGHT wt, DWRITE_FONT_STYLE st, float sz,
                         DWRITE_TEXT_ALIGNMENT align, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) {
            m_dwrite->CreateTextFormat(font, nullptr, wt, st, DWRITE_FONT_STRETCH_NORMAL, sz, L"en-US", &out);
            if (out) {
                out->SetTextAlignment(align);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        };

        mkFmt(L"Segoe UI Variable Display", DWRITE_FONT_WEIGHT_SEMI_LIGHT, DWRITE_FONT_STYLE_NORMAL, 104.0f, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtMinClock);
        mkFmt(L"Georgia", DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, 108.0f, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtEditClock);
        mkFmt(L"Consolas", DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, 84.0f, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtHudClock);
        mkFmt(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, 17.0f, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtDate);
        mkFmt(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, 14.0f, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtTitle);
        mkFmt(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, 12.0f, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtSub);
        mkFmt(L"Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, 11.5f, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtSmall);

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
    }

    void DrawShadowedText(const wchar_t* text, IDWriteTextFormat* fmt, D2D1_RECT_F rect, ID2D1Brush* fg)
    {
        if (!text || !fmt || !fg) return;
        UINT32 len = static_cast<UINT32>(wcslen(text));
        D2D1_RECT_F sh{ rect.left, rect.top + 2.5f, rect.right, rect.bottom + 2.5f };
        m_d2dCtx->DrawText(text, len, fmt, sh, m_brShadow.Get());
        m_d2dCtx->DrawText(text, len, fmt, rect, fg);
    }

    void DrawDotMatrixClock(const wchar_t* timeStr, float cx, float cy)
    {
        // 5x7 dot matrix glyphs for '0'-'9' and ':'
        static constexpr uint8_t kGlyphs[11][7] = {
            { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, // 0
            { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E }, // 1
            { 0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F }, // 2
            { 0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E }, // 3
            { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, // 4
            { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E }, // 5
            { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, // 6
            { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 }, // 7
            { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, // 8
            { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C }, // 9
            { 0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00 }  // :
        };

        const float dotStep = 11.5f;
        const float dotR = 4.2f;
        size_t n = wcslen(timeStr);
        float totalW = 0.0f;
        for (size_t i = 0; i < n; ++i) {
            totalW += (timeStr[i] == L':') ? (dotStep * 3.0f) : (dotStep * 6.0f);
        }
        float x = cx - totalW * 0.5f;
        float topY = cy - (dotStep * 3.5f);

        for (size_t i = 0; i < n; ++i) {
            wchar_t ch = timeStr[i];
            int idx = (ch >= L'0' && ch <= L'9') ? (ch - L'0') : (ch == L':' ? 10 : -1);
            if (idx >= 0) {
                int cols = (idx == 10) ? 3 : 5;
                for (int r = 0; r < 7; ++r) {
                    uint8_t rowMask = kGlyphs[idx][r];
                    for (int c = 0; c < cols; ++c) {
                        int bit = (idx == 10) ? (2 - c + 1) : (4 - c);
                        if (rowMask & (1 << bit)) {
                            float px = x + c * dotStep;
                            float py = topY + r * dotStep;
                            m_d2dCtx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py + 1.5f), dotR, dotR), m_brShadow.Get());
                            m_d2dCtx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), dotR, dotR), m_brWhite.Get());
                        }
                    }
                }
            }
            x += (ch == L':') ? (dotStep * 3.0f) : (dotStep * 6.0f);
        }
    }

    void DrawFlipClock(const wchar_t* timeStr, float cx, float cy)
    {
        // Two split-flap cards: HH and MM
        wchar_t hh[4]{ timeStr[0], timeStr[1], 0 };
        wchar_t mm[4]{ timeStr[3], timeStr[4], 0 };
        const float cardW = 112.0f, cardH = 112.0f, gap = 22.0f;
        float x1 = cx - cardW - gap * 0.5f;
        float x2 = cx + gap * 0.5f;
        float y = cy - cardH * 0.5f;

        auto drawCard = [&](float x, const wchar_t* digits) {
            D2D1_ROUNDED_RECT rr{ D2D1::RectF(x, y, x + cardW, y + cardH), 16.0f, 16.0f };
            m_d2dCtx->FillRoundedRectangle(rr, m_brFlipCard.Get());
            m_d2dCtx->DrawRoundedRectangle(rr, m_brGlassBorder.Get(), 1.2f);
            m_d2dCtx->DrawLine(D2D1::Point2F(x + 14.0f, y + 1.0f), D2D1::Point2F(x + cardW - 14.0f, y + 1.0f), m_brGlassSpecular.Get(), 1.0f);
            m_d2dCtx->DrawText(digits, 2, m_fmtHudClock.Get(), D2D1::RectF(x, y, x + cardW, y + cardH), m_brWhite.Get());
            // Center hinge line
            m_d2dCtx->DrawLine(D2D1::Point2F(x + 2.0f, cy), D2D1::Point2F(x + cardW - 2.0f, cy), m_brShadow.Get(), 2.2f);
        };
        drawCard(x1, hh);
        drawCard(x2, mm);
    }

    void DrawFrame()
    {
        LockExtraSettings cfg;
        {
            std::lock_guard<std::mutex> lk(m_cfgMtx);
            cfg = m_settings;
        }
        NowPlayingInfo media = cfg.lockNowPlaying ? m_smtc.Snapshot() : NowPlayingInfo{};

        Microsoft::WRL::ComPtr<IDXGISurface> backSurf;
        if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backSurf)))) return;

        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f * m_scaleX, 96.0f * m_scaleY);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> targetBmp;
        if (FAILED(m_d2dCtx->CreateBitmapFromDxgiSurface(backSurf.Get(), &bp, &targetBmp))) return;

        m_d2dCtx->SetTarget(targetBmp.Get());
        m_d2dCtx->BeginDraw();
        m_d2dCtx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        const float cx = m_dipW * 0.5f;

        // 1. Custom Lock Screen Clock
        if (cfg.clockStyle != L"default" && !cfg.clockStyle.empty()) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            WORD hr = st.wHour;
            if (!cfg.clock24h) {
                hr = hr % 12;
                if (hr == 0) hr = 12;
            }
            wchar_t timeBuf[32]{};
            if (cfg.clockShowSeconds && cfg.clockStyle != L"flip") {
                swprintf_s(timeBuf, L"%02u:%02u:%02u", hr, st.wMinute, st.wSecond);
            } else {
                swprintf_s(timeBuf, L"%02u:%02u", hr, st.wMinute);
            }

            wchar_t dateBuf[64]{};
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"dddd, MMMM d", dateBuf, ARRAYSIZE(dateBuf), nullptr);
            _wcsupr_s(dateBuf);

            float anchorY = m_dipH * 0.16f;
            if (cfg.clockPosition == L"center") anchorY = m_dipH * 0.42f;
            else if (cfg.clockPosition == L"bottom") anchorY = m_dipH * 0.68f;

            DrawShadowedText(dateBuf, m_fmtDate.Get(),
                D2D1::RectF(cx - 260.0f, anchorY - 82.0f, cx + 260.0f, anchorY - 54.0f), m_brDimWhite.Get());

            if (cfg.clockStyle == L"dotmatrix") {
                DrawDotMatrixClock(timeBuf, cx, anchorY);
            } else if (cfg.clockStyle == L"flip") {
                wchar_t hmBuf[8]{};
                swprintf_s(hmBuf, L"%02u:%02u", hr, st.wMinute);
                DrawFlipClock(hmBuf, cx, anchorY);
            } else if (cfg.clockStyle == L"editorial") {
                DrawShadowedText(timeBuf, m_fmtEditClock.Get(),
                    D2D1::RectF(cx - 300.0f, anchorY - 62.0f, cx + 300.0f, anchorY + 62.0f), m_brWhite.Get());
                m_d2dCtx->DrawLine(D2D1::Point2F(cx - 64.0f, anchorY + 58.0f),
                    D2D1::Point2F(cx + 64.0f, anchorY + 58.0f), m_brGlassSpecular.Get(), 1.5f);
            } else if (cfg.clockStyle == L"hud") {
                wchar_t hudBuf[48]{};
                swprintf_s(hudBuf, L"[ %s ]", timeBuf);
                DrawShadowedText(hudBuf, m_fmtHudClock.Get(),
                    D2D1::RectF(cx - 320.0f, anchorY - 54.0f, cx + 320.0f, anchorY + 54.0f), m_brWhite.Get());
            } else {
                DrawShadowedText(timeBuf, m_fmtMinClock.Get(),
                    D2D1::RectF(cx - 300.0f, anchorY - 62.0f, cx + 300.0f, anchorY + 62.0f), m_brWhite.Get());
            }
        }

        // 2. Lock Screen SMTC Now Playing Capsule
        float bottomY = m_dipH - 54.0f;
        if (cfg.lockNowPlaying && media.active) {
            if (media.artGeneration != m_cachedArtGen) {
                m_cachedArtGen = media.artGeneration;
                m_artBmp.Reset();
                m_artBrush.Reset();
                if (!media.artBgra.empty() && media.artWidth > 0 && media.artHeight > 0) {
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
                uint32_t argb = media.accentArgb;
                if (m_brAccent) {
                    m_brAccent->SetColor(D2D1::ColorF(
                        ((argb >> 16) & 0xFF) / 255.0f,
                        ((argb >> 8) & 0xFF) / 255.0f,
                        (argb & 0xFF) / 255.0f, 0.96f));
                }
            }

            const float pillW = 344.0f, pillH = 68.0f;
            float px = cx - pillW * 0.5f;
            float py = bottomY - pillH - (cfg.lockBatteryCapsule ? 38.0f : 0.0f);

            D2D1_ROUNDED_RECT shPill{ D2D1::RectF(px, py + 2.0f, px + pillW, py + pillH + 2.0f), 16.0f, 16.0f };
            m_d2dCtx->FillRoundedRectangle(shPill, m_brShadow.Get());
            D2D1_ROUNDED_RECT pill{ D2D1::RectF(px, py, px + pillW, py + pillH), 16.0f, 16.0f };
            m_d2dCtx->FillRoundedRectangle(pill, m_brGlassBg.Get());
            m_d2dCtx->DrawRoundedRectangle(pill, m_brGlassBorder.Get(), 1.0f);
            m_d2dCtx->DrawLine(D2D1::Point2F(px + 14.0f, py + 1.0f), D2D1::Point2F(px + pillW - 14.0f, py + 1.0f),
                m_brGlassSpecular.Get(), 0.9f);

            D2D1_RECT_F artRect{ px + 11.0f, py + 11.0f, px + 57.0f, py + 57.0f };
            if (m_artBrush && m_artBmp) {
                auto bsz = m_artBmp->GetSize();
                float sx = 46.0f / std::max(1.0f, bsz.width);
                float sy = 46.0f / std::max(1.0f, bsz.height);
                m_artBrush->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(artRect.left, artRect.top));
                m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(artRect, 9.0f, 9.0f), m_artBrush.Get());
            } else {
                m_d2dCtx->FillRoundedRectangle(D2D1::RoundedRect(artRect, 8.0f, 8.0f), m_brFlipCard.Get());
                m_d2dCtx->DrawText(L"\u266B", 1, m_fmtTitle.Get(), D2D1::RectF(artRect.left + 15.0f, artRect.top, artRect.right, artRect.bottom), m_brAccent.Get());
            }

            m_d2dCtx->DrawText(media.title.c_str(), static_cast<UINT32>(media.title.size()), m_fmtTitle.Get(),
                D2D1::RectF(px + 68.0f, py + 11.0f, px + pillW - 14.0f, py + 31.0f), m_brWhite.Get());
            m_d2dCtx->DrawText(media.artist.c_str(), static_cast<UINT32>(media.artist.size()), m_fmtSub.Get(),
                D2D1::RectF(px + 68.0f, py + 31.0f, px + pillW - 14.0f, py + 48.0f), m_brDimWhite.Get());

            float frac = (media.durationSec > 1.0)
                ? static_cast<float>(std::clamp(media.positionSec / media.durationSec, 0.0, 1.0))
                : (media.playing ? 0.45f : 0.0f);
            D2D1_ROUNDED_RECT trackBg{ D2D1::RectF(px + 68.0f, py + 54.0f, px + pillW - 16.0f, py + 57.5f), 1.75f, 1.75f };
            m_d2dCtx->FillRoundedRectangle(trackBg, m_brGlassBorder.Get());
            if (frac > 0.01f) {
                float fillR = (px + 68.0f) + (pillW - 84.0f) * frac;
                D2D1_ROUNDED_RECT trackFg{ D2D1::RectF(px + 68.0f, py + 54.0f, fillR, py + 57.5f), 1.75f, 1.75f };
                m_d2dCtx->FillRoundedRectangle(trackFg, m_brAccent.Get());
            }
        }

        // 3. Compact Battery Capsule
        if (cfg.lockBatteryCapsule) {
            SYSTEM_POWER_STATUS sps{};
            if (GetSystemPowerStatus(&sps) && sps.BatteryFlag != 128 && sps.BatteryLifePercent <= 100) {
                wchar_t batBuf[48]{};
                if (sps.ACLineStatus == 1) {
                    swprintf_s(batBuf, L"\u26A1 %u%% · Charging", sps.BatteryLifePercent);
                } else {
                    swprintf_s(batBuf, L"%u%% Battery", sps.BatteryLifePercent);
                }
                const float bw = 136.0f, bh = 26.0f;
                float bx = cx - bw * 0.5f, by = bottomY - bh;
                D2D1_ROUNDED_RECT brr{ D2D1::RectF(bx, by, bx + bw, by + bh), 13.0f, 13.0f };
                m_d2dCtx->FillRoundedRectangle(brr, m_brGlassBg.Get());
                m_d2dCtx->DrawRoundedRectangle(brr, m_brGlassBorder.Get(), 0.8f);
                m_d2dCtx->DrawText(batBuf, static_cast<UINT32>(wcslen(batBuf)), m_fmtSmall.Get(),
                    D2D1::RectF(bx, by, bx + bw, by + bh), m_brDimWhite.Get());
            }
        }

        m_d2dCtx->EndDraw();
        m_d2dCtx->SetTarget(nullptr);
        m_swapChain->Present(1, 0);
    }

    void RenderThread()
    {
        while (!m_stop.load()) {
            if (m_paused.load()) {
                if (m_wakeEvent) WaitForSingleObject(m_wakeEvent, 500);
                else Sleep(100);
                continue;
            }
            DrawFrame();
            bool fast = false;
            {
                std::lock_guard<std::mutex> lk(m_cfgMtx);
                fast = m_settings.clockShowSeconds || m_settings.lockNowPlaying;
            }
            DWORD sleepMs = fast ? 500 : 1000;
            if (m_wakeEvent) WaitForSingleObject(m_wakeEvent, sleepMs);
            else Sleep(sleepMs);
        }
    }

    SmtcMonitor m_smtc;
    std::mutex m_cfgMtx;
    LockExtraSettings m_settings;

    float m_scaleX = 1.0f, m_scaleY = 1.0f;
    float m_dipW = 1920.0f, m_dipH = 1080.0f;
    uint32_t m_pxW = 1920, m_pxH = 1080;
    uint32_t m_cachedArtGen = 0;

    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_paused{ false };
    HANDLE m_wakeEvent = nullptr;
    std::thread m_thread;

    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_d3dCtx;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> m_swapChain2;
    Microsoft::WRL::ComPtr<ID2D1Factory1> m_d2dFactory;
    Microsoft::WRL::ComPtr<ID2D1Device> m_d2dDevice;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dCtx;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_artBmp;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush> m_artBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brWhite, m_brDimWhite, m_brShadow;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brGlassBg, m_brGlassBorder, m_brGlassSpecular, m_brAccent, m_brFlipCard;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwrite;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtMinClock, m_fmtEditClock, m_fmtHudClock, m_fmtDate, m_fmtTitle, m_fmtSub, m_fmtSmall;
};

} // namespace Pryslo
