#include "audio_spectrum.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr size_t kFftSize = 2048;
constexpr float kTwoPi = 6.28318530718f;

std::mutex g_mtx;
int g_users = 0;
bool g_threadRunning = false;
std::vector<float> g_ring(kFftSize, 0.0f);
float g_sampleRate = 48000.0f;
ULONGLONG g_lastHeardMs = 0;

std::wstring DefaultRenderId(IMMDeviceEnumerator* en) {
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) || !dev) return {};
    LPWSTR id = nullptr;
    std::wstring out;
    if (SUCCEEDED(dev->GetId(&id)) && id) {
        out = id;
        CoTaskMemFree(id);
    }
    return out;
}

bool RunLoopbackSession(IMMDeviceEnumerator* en) {
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) || !dev) return false;
    std::wstring devId = DefaultRenderId(en);

    ComPtr<IAudioClient> client;
    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(client.GetAddressOf()))) || !client) {
        return false;
    }

    WAVEFORMATEX* wf = nullptr;
    if (FAILED(client->GetMixFormat(&wf)) || !wf) return false;
    const int ch = std::max<int>(1, wf->nChannels);
    const float rate = static_cast<float>(std::max<DWORD>(8000, wf->nSamplesPerSec));
    const int bits = wf->wBitsPerSample;
    const WORD tag = wf->wFormatTag;
    bool isFloat = (tag == WAVE_FORMAT_IEEE_FLOAT);
    if (tag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) isFloat = true;
    }

    HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                    2000000, 0, wf, nullptr);
    CoTaskMemFree(wf);
    if (FAILED(hr)) return false;

    ComPtr<IAudioCaptureClient> cap;
    if (FAILED(client->GetService(__uuidof(IAudioCaptureClient),
                                  reinterpret_cast<void**>(cap.GetAddressOf()))) || !cap) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        g_sampleRate = rate;
    }
    if (FAILED(client->Start())) return false;

    ULONGLONG lastCheckMs = GetTickCount64();
    std::vector<float> mono;
    mono.reserve(2048);

    while (true) {
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            if (g_users <= 0) break;
        }
        const ULONGLONG now = GetTickCount64();
        if (now - lastCheckMs >= 4500) {
            lastCheckMs = now;
            if (DefaultRenderId(en) != devId) break;
        }

        mono.clear();
        UINT32 pktLen = 0;
        while (SUCCEEDED(cap->GetNextPacketSize(&pktLen)) && pktLen > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                mono.insert(mono.end(), frames, 0.0f);
            } else if (isFloat && bits == 32) {
                const float* fp = reinterpret_cast<const float*>(data);
                for (UINT32 f = 0; f < frames; ++f) {
                    float sum = 0.0f;
                    for (int c = 0; c < ch; ++c) sum += fp[f * ch + c];
                    mono.push_back(sum / static_cast<float>(ch));
                }
            } else if (!isFloat && bits == 32) {
                const int32_t* ip = reinterpret_cast<const int32_t*>(data);
                for (UINT32 f = 0; f < frames; ++f) {
                    float sum = 0.0f;
                    for (int c = 0; c < ch; ++c) sum += static_cast<float>(ip[f * ch + c]) / 2147483648.0f;
                    mono.push_back(sum / static_cast<float>(ch));
                }
            } else if (!isFloat && bits == 24) {
                for (UINT32 f = 0; f < frames; ++f) {
                    float sum = 0.0f;
                    for (int c = 0; c < ch; ++c) {
                        const BYTE* p = data + (f * ch + c) * 3;
                        int32_t v = static_cast<int32_t>(
                            (static_cast<uint32_t>(p[0]) << 8) |
                            (static_cast<uint32_t>(p[1]) << 16) |
                            (static_cast<uint32_t>(p[2]) << 24)) >> 8;
                        sum += static_cast<float>(v) / 8388608.0f;
                    }
                    mono.push_back(sum / static_cast<float>(ch));
                }
            } else if (bits == 16) {
                const int16_t* ip = reinterpret_cast<const int16_t*>(data);
                for (UINT32 f = 0; f < frames; ++f) {
                    float sum = 0.0f;
                    for (int c = 0; c < ch; ++c) sum += static_cast<float>(ip[f * ch + c]) / 32768.0f;
                    mono.push_back(sum / static_cast<float>(ch));
                }
            }
            cap->ReleaseBuffer(frames);
        }

        if (!mono.empty()) {
            const size_t take = std::min(mono.size(), kFftSize);
            const size_t off = mono.size() - take;
            bool audible = false;
            for (size_t i = off; i < mono.size(); ++i) {
                if (std::fabs(mono[i]) > 1e-4f) { audible = true; break; }
            }
            std::lock_guard<std::mutex> lock(g_mtx);
            std::rotate(g_ring.begin(), g_ring.begin() + static_cast<ptrdiff_t>(take), g_ring.end());
            std::copy(mono.begin() + static_cast<ptrdiff_t>(off), mono.end(),
                      g_ring.end() - static_cast<ptrdiff_t>(take));
            if (audible) g_lastHeardMs = now;
        }
        Sleep(12);
    }

    client->Stop();
    return true;
}

void SpectrumWorker() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> en;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                     __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(en.GetAddressOf()));

    while (true) {
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            if (g_users <= 0) {
                g_threadRunning = false;
                break;
            }
        }
        if (!en || !RunLoopbackSession(en.Get())) {
            for (int i = 0; i < 24; ++i) {
                {
                    std::lock_guard<std::mutex> lock(g_mtx);
                    if (g_users <= 0) break;
                }
                Sleep(50);
            }
        }
    }
    en.Reset();
    if (SUCCEEDED(hrCom)) CoUninitialize();
}

void InPlaceFft(std::vector<float>& re, std::vector<float>& im) {
    const size_t n = re.size();
    size_t j = 0;
    for (size_t i = 1; i < n; ++i) {
        size_t b = n >> 1;
        while (j & b) { j ^= b; b >>= 1; }
        j |= b;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const float ang = -kTwoPi / static_cast<float>(len);
        const size_t half = len >> 1;
        for (size_t i = 0; i < n; i += len) {
            for (size_t k = 0; k < half; ++k) {
                const float c = cosf(ang * static_cast<float>(k));
                const float s = sinf(ang * static_cast<float>(k));
                const size_t a = i + k;
                const size_t b = a + half;
                const float x = re[b] * c - im[b] * s;
                const float y = re[b] * s + im[b] * c;
                re[b] = re[a] - x;
                im[b] = im[a] - y;
                re[a] += x;
                im[a] += y;
            }
        }
    }
}

} // namespace

void AcquireAudioSpectrum() {
    std::lock_guard<std::mutex> lock(g_mtx);
    ++g_users;
    if (!g_threadRunning) {
        g_threadRunning = true;
        std::fill(g_ring.begin(), g_ring.end(), 0.0f);
        std::thread(SpectrumWorker).detach();
    }
}

void ReleaseAudioSpectrum() {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_users = std::max(0, g_users - 1);
}

bool IsAudioSpectrumSilent() {
    std::lock_guard<std::mutex> lock(g_mtx);
    if (g_lastHeardMs == 0) return true;
    return (GetTickCount64() - g_lastHeardMs) > 260;
}

void GetAudioSpectrumBands(int count, float loHz, float hiHz, std::vector<float>& outBands) {
    if (count <= 0) { outBands.clear(); return; }
    outBands.assign(static_cast<size_t>(count), 0.0f);

    std::vector<float> re;
    float rate = 48000.0f;
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        if (g_lastHeardMs == 0 || (GetTickCount64() - g_lastHeardMs) > 260) return;
        re = g_ring;
        rate = g_sampleRate;
    }

    for (size_t i = 0; i < kFftSize; ++i) {
        re[i] *= 0.5f - 0.5f * cosf(kTwoPi * static_cast<float>(i) / static_cast<float>(kFftSize - 1));
    }
    std::vector<float> im(kFftSize, 0.0f);
    InPlaceFft(re, im);

    const float maxHi = std::min(hiHz, rate * 0.5f - 1.0f);
    const float safeLo = std::clamp(loHz, 20.0f, std::max(40.0f, maxHi * 0.5f));
    const float denom = std::max(1.0f, static_cast<float>(count - 1));

    auto edgeBin = [&](int idx) -> size_t {
        float freq = safeLo * std::pow(maxHi / safeLo, static_cast<float>(idx) / static_cast<float>(count));
        return static_cast<size_t>(std::clamp<int>(static_cast<int>(std::ceil(freq * static_cast<float>(kFftSize) / rate)),
                                                   1, static_cast<int>(kFftSize / 2 - 1)));
    };

    for (int i = 0; i < count; ++i) {
        size_t a = edgeBin(i);
        size_t b = std::max(a + 1, edgeBin(i + 1));
        b = std::min(b, kFftSize / 2);
        float peak = 0.0f;
        for (size_t k = a; k < b; ++k) {
            peak = std::max(peak, std::hypot(re[k], im[k]));
        }
        float mag = peak / static_cast<float>(kFftSize / 4);
        float db = 20.0f * std::log10(mag + 1e-6f) + 10.0f * (static_cast<float>(i) / denom) + 60.0f;
        outBands[static_cast<size_t>(i)] = std::clamp(db / 60.0f, 0.0f, 1.0f);
    }
}
