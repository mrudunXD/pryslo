#pragma once

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <robuffer.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Pryslo {

struct NowPlayingInfo {
    bool active = false;
    bool playing = false;
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    double positionSec = 0.0;
    double durationSec = 0.0;
    uint32_t artWidth = 0;
    uint32_t artHeight = 0;
    uint32_t artGeneration = 0;
    uint32_t accentArgb = 0xFF0A84FF;
    std::vector<uint8_t> artBgra;
};

// Lightweight background SMTC poller (caches decoded 72x72 BGRA album art once per track change).
class SmtcMonitor {
public:
    ~SmtcMonitor() { Shutdown(); }

    void SetEnabled(bool enabled)
    {
        bool prev = m_enabled.exchange(enabled);
        if (enabled && !m_started.exchange(true)) {
            m_stop.store(false);
            m_worker = std::thread([this]() { WorkerLoop(); });
        } else if (!enabled && prev) {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_info = NowPlayingInfo{};
        }
    }

    void Shutdown()
    {
        m_stop.store(true);
        if (m_worker.joinable()) m_worker.join();
        m_started.store(false);
    }

    NowPlayingInfo Snapshot() const
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        return m_info;
    }

private:
    static uint32_t ExtractDominantAccent(const uint8_t* bgra, uint32_t w, uint32_t h)
    {
        if (!bgra || w == 0 || h == 0) return 0xFF0A84FF;
        double sumR = 0, sumG = 0, sumB = 0, weightSum = 0;
        const size_t total = static_cast<size_t>(w) * h;
        const size_t step = std::max<size_t>(1, total / 256);
        for (size_t i = 0; i < total; i += step) {
            uint8_t b = bgra[i * 4 + 0];
            uint8_t g = bgra[i * 4 + 1];
            uint8_t r = bgra[i * 4 + 2];
            int mx = std::max({ r, g, b });
            int mn = std::min({ r, g, b });
            double sat = (mx > 0) ? static_cast<double>(mx - mn) / mx : 0.0;
            double lum = (r * 0.299 + g * 0.587 + b * 0.114) / 255.0;
            if (lum < 0.12 || lum > 0.92) continue;
            double wt = 0.2 + sat * 2.5;
            sumR += r * wt;
            sumG += g * wt;
            sumB += b * wt;
            weightSum += wt;
        }
        if (weightSum <= 0.01) return 0xFF0A84FF;
        int rr = std::clamp(static_cast<int>(sumR / weightSum), 48, 255);
        int gg = std::clamp(static_cast<int>(sumG / weightSum), 48, 255);
        int bb = std::clamp(static_cast<int>(sumB / weightSum), 48, 255);
        // Lift slightly so accent stays legible on dark frosted glass
        int mx = std::max({ rr, gg, bb });
        if (mx < 160 && mx > 0) {
            float boost = 160.0f / static_cast<float>(mx);
            rr = std::min(255, static_cast<int>(rr * boost));
            gg = std::min(255, static_cast<int>(gg * boost));
            bb = std::min(255, static_cast<int>(bb * boost));
        }
        return 0xFF000000u | (static_cast<uint32_t>(rr) << 16) | (static_cast<uint32_t>(gg) << 8) | static_cast<uint32_t>(bb);
    }

    static bool DecodeThumbnailBgra(
        const winrt::Windows::Storage::Streams::IRandomAccessStreamReference& thumbRef,
        uint32_t targetSize,
        std::vector<uint8_t>& outBgra,
        uint32_t& outW,
        uint32_t& outH)
    {
        if (!thumbRef) return false;
        try {
            auto stream = thumbRef.OpenReadAsync().get();
            if (!stream || stream.Size() == 0 || stream.Size() > 4 * 1024 * 1024) return false;
            uint32_t sz = static_cast<uint32_t>(stream.Size());
            winrt::Windows::Storage::Streams::Buffer buf(sz);
            auto readBuf = stream.ReadAsync(buf, sz, winrt::Windows::Storage::Streams::InputStreamOptions::None).get();
            auto byteAccess = readBuf.try_as<::Windows::Storage::Streams::IBufferByteAccess>();
            if (!byteAccess) return false;
            byte* raw = nullptr;
            if (FAILED(byteAccess->Buffer(&raw)) || !raw) return false;

            Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
                return false;
            }
            Microsoft::WRL::ComPtr<IWICStream> wicStream;
            if (FAILED(wic->CreateStream(&wicStream))) return false;
            if (FAILED(wicStream->InitializeFromMemory(raw, readBuf.Length()))) return false;

            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            if (FAILED(wic->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
                return false;
            }
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (FAILED(decoder->GetFrame(0, &frame))) return false;

            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
            if (FAILED(scaler->Initialize(frame.Get(), targetSize, targetSize, WICBitmapInterpolationModeFant))) {
                return false;
            }

            Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
            if (FAILED(wic->CreateFormatConverter(&conv))) return false;
            if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            {
                return false;
            }

            outW = targetSize;
            outH = targetSize;
            outBgra.resize(static_cast<size_t>(targetSize) * targetSize * 4);
            if (FAILED(conv->CopyPixels(nullptr, targetSize * 4, static_cast<UINT>(outBgra.size()), outBgra.data()))) {
                outBgra.clear();
                return false;
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    void WorkerLoop()
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager mgr{ nullptr };
        std::wstring lastTrackKey;
        std::vector<uint8_t> cachedArt;
        uint32_t cachedW = 0, cachedH = 0, cachedGen = 0, cachedAccent = 0xFF0A84FF;

        while (!m_stop.load()) {
            if (!m_enabled.load()) {
                Sleep(400);
                continue;
            }

            NowPlayingInfo next;
            try {
                if (!mgr) {
                    mgr = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
                }
                if (mgr) {
                    auto sess = mgr.GetCurrentSession();
                    if (sess) {
                        auto pb = sess.GetPlaybackInfo();
                        auto status = pb.PlaybackStatus();
                        bool isPlaying = (status == winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                        bool isPaused  = (status == winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Paused);
                        if (isPlaying || isPaused) {
                            auto props = sess.TryGetMediaPropertiesAsync().get();
                            if (props) {
                                next.title = props.Title().c_str();
                                next.artist = props.Artist().c_str();
                                next.album = props.AlbumTitle().c_str();
                                if (!next.title.empty()) {
                                    next.active = true;
                                    next.playing = isPlaying;

                                    auto tl = sess.GetTimelineProperties();
                                    next.positionSec = std::max(0.0, std::chrono::duration<double>(tl.Position()).count());
                                    next.durationSec = std::max(0.0, std::chrono::duration<double>(tl.EndTime()).count());
                                    if (isPlaying) {
                                        // Extrapolate slightly from LastUpdatedTime for smooth bar
                                        auto nowTp = winrt::clock::now();
                                        double elapsed = std::chrono::duration<double>(nowTp - tl.LastUpdatedTime()).count();
                                        if (elapsed > 0.0 && elapsed < 15.0) {
                                            next.positionSec = std::min(next.durationSec > 0 ? next.durationSec : 99999.0,
                                                next.positionSec + elapsed);
                                        }
                                    }

                                    std::wstring key = next.title + L"|" + next.artist;
                                    if (key != lastTrackKey) {
                                        lastTrackKey = key;
                                        cachedArt.clear();
                                        cachedW = cachedH = 0;
                                        cachedAccent = 0xFF0A84FF;
                                        if (DecodeThumbnailBgra(props.Thumbnail(), 72, cachedArt, cachedW, cachedH)) {
                                            cachedAccent = ExtractDominantAccent(cachedArt.data(), cachedW, cachedH);
                                        }
                                        ++cachedGen;
                                    }
                                    next.artBgra = cachedArt;
                                    next.artWidth = cachedW;
                                    next.artHeight = cachedH;
                                    next.artGeneration = cachedGen;
                                    next.accentArgb = cachedAccent;
                                }
                            }
                        }
                    }
                }
            } catch (...) {
                mgr = nullptr;
            }

            {
                std::lock_guard<std::mutex> lk(m_mtx);
                m_info = std::move(next);
            }
            Sleep(950);
        }
    }

    mutable std::mutex m_mtx;
    NowPlayingInfo m_info;
    std::atomic<bool> m_enabled{ false };
    std::atomic<bool> m_started{ false };
    std::atomic<bool> m_stop{ false };
    std::thread m_worker;
};

} // namespace Pryslo
