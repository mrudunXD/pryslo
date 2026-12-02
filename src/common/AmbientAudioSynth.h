#pragma once

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>

namespace Pryslo {

// Procedural WASAPI ambient soundscape synthesizer (0 MB disk streaming, <1 MB RAM, <0.2% CPU)
class AmbientAudioSynth {
public:
    enum class Mode { None = 0, Rain = 1, Brown = 2, Wind = 3 };

    ~AmbientAudioSynth() { Shutdown(); }

    static Mode ParseMode(const std::wstring& s)
    {
        if (s == L"rain") return Mode::Rain;
        if (s == L"brown") return Mode::Brown;
        if (s == L"wind") return Mode::Wind;
        return Mode::None;
    }

    void Configure(const std::wstring& modeStr, double volume, bool paused)
    {
        Mode m = ParseMode(modeStr);
        m_mode.store(static_cast<int>(m));
        m_volume.store(static_cast<float>(std::clamp(volume, 0.0, 1.0)));
        m_paused.store(paused || m == Mode::None);

        bool shouldRun = (m != Mode::None && !paused);
        if (shouldRun && !m_running.load()) {
            Start();
        } else if (!shouldRun && m_running.load()) {
            Shutdown();
        }
    }

    void Shutdown()
    {
        m_stop.store(true);
        if (m_thread.joinable()) m_thread.join();
        m_running.store(false);
    }

private:
    void Start()
    {
        if (m_running.exchange(true)) return;
        m_stop.store(false);
        m_thread = std::thread([this]() { RenderThread(); });
    }

    static float NextRand(uint32_t& state)
    {
        state = state * 1664525u + 1013904223u;
        return (static_cast<float>((state >> 8) & 0xFFFF) / 32768.0f) - 1.0f;
    }

    void RenderThread()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
        Microsoft::WRL::ComPtr<IMMDevice> device;
        Microsoft::WRL::ComPtr<IAudioClient> client;
        Microsoft::WRL::ComPtr<IAudioRenderClient> render;

        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
            FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
            FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))))
        {
            CoUninitialize();
            m_running.store(false);
            return;
        }

        WAVEFORMATEX* pwfx = nullptr;
        if (FAILED(client->GetMixFormat(&pwfx)) || !pwfx) {
            CoUninitialize();
            m_running.store(false);
            return;
        }

        UINT32 sampleRate = pwfx->nSamplesPerSec;
        UINT32 channels = pwfx->nChannels;
        bool isFloat = (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
        if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx);
            isFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        }

        HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000 /* 100ms */, 0, pwfx, nullptr);
        CoTaskMemFree(pwfx);

        if (FAILED(hr) || !isFloat || FAILED(client->GetService(IID_PPV_ARGS(&render)))) {
            CoUninitialize();
            m_running.store(false);
            return;
        }

        UINT32 bufferFrames = 0;
        client->GetBufferSize(&bufferFrames);
        client->Start();

        uint32_t rngL = 0x12345678u, rngR = 0x87654321u;
        float brownL = 0.0f, brownR = 0.0f;
        float b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
        float lpWindL = 0.0f, lpWindR = 0.0f;
        float dropEnv = 0.0f, dropPhase = 0.0f, dropFreq = 900.0f;
        double lfoTime = 0.0;

        while (!m_stop.load()) {
            Sleep(25);
            UINT32 pad = 0;
            if (FAILED(client->GetCurrentPadding(&pad))) break;
            UINT32 avail = (bufferFrames > pad) ? (bufferFrames - pad) : 0;
            if (avail == 0) continue;

            BYTE* data = nullptr;
            if (FAILED(render->GetBuffer(avail, &data)) || !data) continue;

            float* out = reinterpret_cast<float*>(data);
            Mode mode = static_cast<Mode>(m_mode.load());
            float vol = m_paused.load() ? 0.0f : (m_volume.load() * 0.35f);

            for (UINT32 i = 0; i < avail; ++i) {
                float wL = NextRand(rngL);
                float wR = NextRand(rngR);
                float sL = 0.0f, sR = 0.0f;

                if (mode == Mode::Brown) {
                    brownL = (brownL + 0.025f * wL) / 1.025f;
                    brownR = (brownR + 0.025f * wR) / 1.025f;
                    sL = brownL * 2.2f;
                    sR = brownR * 2.2f;
                } else if (mode == Mode::Rain) {
                    // Paul Kellet pink noise + subtle random soft raindrop shimmer
                    b0 = 0.99886f * b0 + wL * 0.0555179f;
                    b1 = 0.99332f * b1 + wL * 0.0750759f;
                    b2 = 0.96900f * b2 + wL * 0.1538520f;
                    b3 = 0.86650f * b3 + wL * 0.3104856f;
                    b4 = 0.55000f * b4 + wL * 0.5329522f;
                    b5 = -0.7616f * b5 - wL * 0.0168980f;
                    float pink = (b0 + b1 + b2 + b3 + b4 + b5 + b6 + wL * 0.5362f) * 0.08f;
                    b6 = wL * 0.115926f;

                    if (dropEnv < 0.001f && ((rngR & 0x7FFu) == 1u)) {
                        dropEnv = 0.06f;
                        dropFreq = 700.0f + static_cast<float>(rngL & 0x3FFu);
                    }
                    dropEnv *= 0.9965f;
                    dropPhase += 6.2831853f * dropFreq / static_cast<float>(std::max(8000u, sampleRate));
                    if (dropPhase > 6.2831853f) dropPhase -= 6.2831853f;
                    float drop = std::sin(dropPhase) * dropEnv;

                    sL = pink + wR * 0.025f + drop * 0.6f;
                    sR = pink + wL * 0.025f + drop * 0.4f;
                } else if (mode == Mode::Wind) {
                    lfoTime += 1.0 / static_cast<double>(std::max(8000u, sampleRate));
                    float gust = 0.35f + 0.65f * (0.5f + 0.5f * static_cast<float>(std::sin(lfoTime * 0.28)));
                    lpWindL += (wL - lpWindL) * (0.015f + 0.03f * gust);
                    lpWindR += (wR - lpWindR) * (0.015f + 0.03f * gust);
                    sL = lpWindL * (0.6f + 0.8f * gust);
                    sR = lpWindR * (0.6f + 0.8f * gust);
                }

                sL = std::clamp(sL * vol, -0.8f, 0.8f);
                sR = std::clamp(sR * vol, -0.8f, 0.8f);
                for (UINT32 c = 0; c < channels; ++c) {
                    out[i * channels + c] = (c % 2 == 0) ? sL : sR;
                }
            }

            render->ReleaseBuffer(avail, 0);
        }

        client->Stop();
        CoUninitialize();
        m_running.store(false);
    }

    std::atomic<int> m_mode{ 0 };
    std::atomic<float> m_volume{ 0.25f };
    std::atomic<bool> m_paused{ true };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;
};

} // namespace Pryslo
