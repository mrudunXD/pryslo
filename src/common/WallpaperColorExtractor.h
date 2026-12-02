#pragma once

#include "SceneCatalog.h"
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Pryslo {

// Extracts a vibrant, dark-UI-readable Chameleon accent color from active shader mood or GPU texture
class WallpaperColorExtractor {
public:
    static COLORREF SceneAccentForHour(SceneId id)
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        float hr = st.wHour + st.wMinute / 60.0f;
        switch (id) {
        case SceneId::BlackHole:  return RGB(255, 149, 64);
        case SceneId::Aurora:     return (hr >= 6.0f && hr < 17.5f) ? RGB(56, 189, 248) : RGB(52, 211, 153);
        case SceneId::LiquidSilk: return RGB(167, 139, 250);
        case SceneId::KoiPond:    return RGB(45, 212, 191);
        case SceneId::NeuralMesh: return RGB(96, 165, 250);
        case SceneId::IconRain:   return RGB(56, 189, 248);
        default:                  return RGB(10, 132, 255);
        }
    }

    COLORREF SampleTextureAccent(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex)
    {
        if (!dev || !ctx || !tex) return m_lastColor;

        D3D11_TEXTURE2D_DESC srcDesc{};
        tex->GetDesc(&srcDesc);
        if (srcDesc.Width == 0 || srcDesc.Height == 0) return m_lastColor;

        if (!m_staging) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = 16;
            sd.Height = 16;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateTexture2D(&sd, nullptr, &m_staging))) {
                return m_lastColor;
            }
        }

        // Copy a small centered 16x16 region (zero-alloc GPU->CPU readback)
        UINT sx = srcDesc.Width > 32 ? (srcDesc.Width / 2 - 8) : 0;
        UINT sy = srcDesc.Height > 32 ? (srcDesc.Height / 2 - 8) : 0;
        D3D11_BOX box{ sx, sy, 0, std::min(srcDesc.Width, sx + 16), std::min(srcDesc.Height, sy + 16), 1 };
        if (box.right <= box.left || box.bottom <= box.top) return m_lastColor;

        ctx->CopySubresourceRegion(m_staging.Get(), 0, 0, 0, 0, tex, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return m_lastColor;
        }

        double sumR = 0, sumG = 0, sumB = 0, wtSum = 0;
        const UINT w = box.right - box.left;
        const UINT h = box.bottom - box.top;
        for (UINT y = 0; y < h; ++y) {
            const BYTE* row = static_cast<const BYTE*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            for (UINT x = 0; x < w; ++x) {
                BYTE b = row[x * 4 + 0];
                BYTE g = row[x * 4 + 1];
                BYTE r = row[x * 4 + 2];
                int mx = std::max({ r, g, b });
                int mn = std::min({ r, g, b });
                double sat = (mx > 0) ? static_cast<double>(mx - mn) / mx : 0.0;
                double lum = (r * 0.299 + g * 0.587 + b * 0.114) / 255.0;
                if (lum < 0.08 || lum > 0.94) continue;
                double wt = 0.25 + sat * 2.5;
                sumR += r * wt;
                sumG += g * wt;
                sumB += b * wt;
                wtSum += wt;
            }
        }
        ctx->Unmap(m_staging.Get(), 0);

        if (wtSum > 0.01) {
            int rr = std::clamp(static_cast<int>(sumR / wtSum), 40, 255);
            int gg = std::clamp(static_cast<int>(sumG / wtSum), 40, 255);
            int bb = std::clamp(static_cast<int>(sumB / wtSum), 40, 255);
            int mx = std::max({ rr, gg, bb });
            if (mx < 165 && mx > 0) {
                float lift = 165.0f / static_cast<float>(mx);
                rr = std::min(255, static_cast<int>(rr * lift));
                gg = std::min(255, static_cast<int>(gg * lift));
                bb = std::min(255, static_cast<int>(bb * lift));
            }
            m_lastColor = RGB(rr, gg, bb);
        }
        return m_lastColor;
    }

    void Reset() { m_staging.Reset(); }

private:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_staging;
    COLORREF m_lastColor = RGB(10, 132, 255);
};

} // namespace Pryslo
