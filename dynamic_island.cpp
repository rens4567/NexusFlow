#include "dynamic_island.h"
#include "NexusUI.h"
#include "app_support.h"
#include "audio_spectrum.h"
#include "battery_hub.h"
#include "liquid_glass.h"
#include "phone_bridge.h"
#include "weather_service.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <UIAutomation.h>
#include <audiopolicy.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <endpointvolume.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <mmdeviceapi.h>
#include <shellapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "uiautomationcore.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "iphlpapi.lib")

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kIslandClass[] = L"NexusFlowDynamicIsland";
constexpr UINT WM_APP_ISLAND_CFG = WM_APP + 150;
constexpr UINT WM_APP_ISLAND_VOL = WM_APP + 151;
constexpr UINT WM_APP_ISLAND_TOGGLE = WM_APP + 152;
constexpr UINT WM_APP_ISLAND_PHONE = WM_APP + 153;
constexpr UINT WM_APP_ISLAND_TR = WM_APP + 154;
constexpr UINT WM_APP_ISLAND_SETTING = WM_APP + 155;
constexpr UINT WM_APP_ISLAND_LINE = WM_APP + 156;
constexpr UINT WM_APP_OPEN_SETTINGS = WM_APP + 40;
constexpr int kHotkeyId = 0x4E46;
constexpr int kHotkeyStretchId = 0x4E47;
constexpr int kHotkeyLineId = 0x4E48;
constexpr int kHotkeyTranslateId = 0x4E49;
constexpr int kHotkeyNoteId = 0x4E4A;

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// Canvas & capsule metrics (1:1 proportions)
constexpr float kWinW = 1100.0f;
constexpr float kWinH = 280.0f;
constexpr float kTop = 20.0f;
constexpr float kH = 36.0f;
constexpr float kGap = 8.0f;
constexpr float kLineW = 110.0f;
constexpr float kLineH = 5.0f;
constexpr float kSwapT = 0.50f;
constexpr float kWpill = 74.0f;
constexpr float kPi = 3.1415926535f;

// Colors
inline D2D1_COLOR_F HexCol(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(((rgb >> 16) & 0xFF) / 255.0f,
                        ((rgb >> 8) & 0xFF) / 255.0f,
                        (rgb & 0xFF) / 255.0f,
                        std::clamp(a, 0.0f, 1.0f));
}
inline D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) {
    c.a = std::clamp(a, 0.0f, 1.0f);
    return c;
}
inline float EaseOutCubic(float t) {
    float c = std::clamp(t, 0.0f, 1.0f);
    float inv = 1.0f - c;
    return 1.0f - inv * inv * inv;
}

constexpr uint32_t kColOrange = 0xff9f0a;
constexpr uint32_t kColRed = 0xff453a;
constexpr uint32_t kColGreen = 0x30d158;
constexpr uint32_t kColYellow = 0xffd60a;
constexpr uint32_t kColTomato = 0xff6b5a;
constexpr uint32_t kColGold = 0xffcf5a;
constexpr uint32_t kColHangup = 0xff3b30;
constexpr uint32_t kColBlue = 0x4c8dff;
constexpr uint32_t kColSky = 0x5ab8ff;

struct HlsColor { float h, l, s; };
HlsColor RgbToHls(float r, float g, float b) {
    float mx = std::max({r, g, b}), mn = std::min({r, g, b});
    float l = (mx + mn) * 0.5f;
    if (std::fabs(mx - mn) < 1e-5f) return {0.0f, l, 0.0f};
    float d = mx - mn;
    float s = (l > 0.5f) ? d / (2.0f - mx - mn) : d / (mx + mn);
    float h = 0.0f;
    if (mx == r) h = (g - b) / d + (g < b ? 6.0f : 0.0f);
    else if (mx == g) h = (b - r) / d + 2.0f;
    else h = (r - g) / d + 4.0f;
    return {h / 6.0f, l, s};
}
D2D1_COLOR_F HlsToRgb(float h, float l, float s, float a = 1.0f) {
    if (s <= 1e-5f) return D2D1::ColorF(l, l, l, a);
    auto hue2rgb = [](float p, float q, float t) {
        if (t < 0.0f) t += 1.0f;
        if (t > 1.0f) t -= 1.0f;
        if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
        if (t < 0.5f) return q;
        if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
        return p;
    };
    float q = (l < 0.5f) ? l * (1.0f + s) : l + s - l * s;
    float p = 2.0f * l - q;
    return D2D1::ColorF(hue2rgb(p, q, h + 1.0f / 3.0f), hue2rgb(p, q, h), hue2rgb(p, q, h - 1.0f / 3.0f), a);
}
D2D1_COLOR_F AdjustLightness(D2D1_COLOR_F c, float mul) {
    HlsColor hls = RgbToHls(c.r, c.g, c.b);
    return HlsToRgb(hls.h, std::clamp(hls.l * mul, 0.0f, 1.0f), hls.s, c.a);
}

std::wstring FormatMmSs(double sec) {
    int64_t s = std::max<int64_t>(0, static_cast<int64_t>(std::ceil(sec)));
    wchar_t buf[32]{};
    if (s >= 3600) _snwprintf_s(buf, _TRUNCATE, L"%lld:%02lld:%02lld", s / 3600, (s / 60) % 60, s % 60);
    else _snwprintf_s(buf, _TRUNCATE, L"%lld:%02lld", s / 60, s % 60);
    return buf;
}

std::wstring FormatHhMm(bool allow12h) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    bool twelve = false;
    if (allow12h) {
        wchar_t fmt[64]{};
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SSHORTTIME, fmt, 64) > 0) {
            for (wchar_t c : fmt) { if (c == L't') { twelve = true; break; } }
        }
    }
    wchar_t buf[32]{};
    if (twelve) {
        int h = (st.wHour + 11) % 12 + 1;
        _snwprintf_s(buf, _TRUNCATE, L"%d:%02d %s", h, st.wMinute, st.wHour < 12 ? L"AM" : L"PM");
    } else {
        _snwprintf_s(buf, _TRUNCATE, L"%02d:%02d", st.wHour, st.wMinute);
    }
    return buf;
}

std::wstring FormatDateRu() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    static const wchar_t* kWday[7] = {L"вс", L"пн", L"вт", L"ср", L"чт", L"пт", L"сб"};
    static const wchar_t* kMon[12] = {L"янв.", L"февр.", L"мар.", L"апр.", L"мая", L"июн.", L"июл.", L"авг.", L"сент.", L"окт.", L"нояб.", L"дек."};
    wchar_t buf[48]{};
    _snwprintf_s(buf, _TRUNCATE, L"%s, %d %s", kWday[st.wDayOfWeek % 7], st.wDay, kMon[(st.wMonth - 1) % 12]);
    return buf;
}

// ---------------------------------------------------------------------------
// Global Coordination
// ---------------------------------------------------------------------------
std::mutex g_cfgMtx;
DynamicIslandConfig g_cfg;
HINSTANCE g_hInst = nullptr;
HWND g_ctrlHwnd = nullptr;
HWND g_islandHwnd = nullptr;
HANDLE g_thread = nullptr;
DWORD g_threadId = 0;
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_manualHidden{false};
std::atomic<bool> g_lineCollapsed{false};
std::atomic<ULONGLONG> g_revealUntilMs{0};

std::mutex g_volMtx;
float g_volScalar = 0.0f;
std::wstring g_volApp;

HHOOK g_kbdHook = nullptr;
std::atomic<bool> g_winMoved{false};
std::mutex g_areaMtx;
RECT g_islandScreenArea{0, 0, 1100, 200};

inline RECT GetIslandScreenArea() {
    std::lock_guard<std::mutex> lock(g_areaMtx);
    return g_islandScreenArea;
}

inline void SetIslandScreenArea(const RECT& rc) {
    std::lock_guard<std::mutex> lock(g_areaMtx);
    g_islandScreenArea = rc;
}

// ---------------------------------------------------------------------------
// Sub-stepped Harmonic Spring (matching stiffness k, damping ratio z)
// ---------------------------------------------------------------------------
struct Spring {
    float x = 0.0f;
    float to = 0.0f;
    float v = 0.0f;
    float k = 300.0f;
    float z = 0.84f;

    void Jump(float val) { x = to = val; v = 0.0f; }
    bool Still() const { return x == to && v == 0.0f; }
    bool Step(float dt) {
        if (x == to && v == 0.0f) return false;
        int n = std::max(1, static_cast<int>(std::ceil(dt / 0.004f)));
        float c = 2.0f * z * std::sqrt(k);
        float h = dt / n;
        for (int i = 0; i < n; ++i) {
            float a = k * (to - x) - c * v;
            v += a * h;
            x += v * h;
        }
        if (std::fabs(to - x) < 0.02f && std::fabs(v) < 0.3f) {
            x = to;
            v = 0.0f;
        }
        return true;
    }
};

// ---------------------------------------------------------------------------
// Screen & Behind-Island Frosted Acrylic Capture + WCAG Contrast (glass.rs)
// ---------------------------------------------------------------------------
struct FrostFrame {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> bgraPremul;
    float luma = 0.25f;
};

struct FrostSmall {
    int w = 0;
    int h = 0;
    std::vector<std::array<float, 3>> px;
    float MaxChan() const {
        float m = 0.0f;
        for (const auto& c : px) m = std::max({m, c[0], c[1], c[2]});
        return m;
    }
};

FrostSmall ShrinkBgra(const uint8_t* bits, int bw, int bh, int x, int y, int w, int h, int sw, int sh) {
    FrostSmall out{sw, sh, {}};
    out.px.reserve(static_cast<size_t>(sw) * sh);
    for (int j = 0; j < sh; ++j) {
        int y0 = j * h / sh;
        int y1 = std::max(y0 + 1, (j + 1) * h / sh);
        for (int i = 0; i < sw; ++i) {
            int x0 = i * w / sw;
            int x1 = std::max(x0 + 1, (i + 1) * w / sw);
            uint32_t sr = 0, sg = 0, sb = 0, n = 0;
            for (int yy = y0; yy < y1; ++yy) {
                int cy = std::clamp(y + yy, 0, bh - 1);
                for (int xx = x0; xx < x1; ++xx) {
                    int cx = std::clamp(x + xx, 0, bw - 1);
                    const uint8_t* p = bits + (static_cast<size_t>(cy) * bw + cx) * 4;
                    sb += p[0]; sg += p[1]; sr += p[2];
                    ++n;
                }
            }
            float fn = std::max(1.0f, static_cast<float>(n));
            out.px.push_back({std::round(sr / fn) / 255.0f, std::round(sg / fn) / 255.0f, std::round(sb / fn) / 255.0f});
        }
    }
    return out;
}

void BoxBlurPass(const std::vector<std::array<float, 3>>& src, std::vector<std::array<float, 3>>& dst, int w, int h, int r, bool down) {
    int n = down ? h : w;
    int m = down ? w : h;
    dst.resize(src.size());
    auto at = [&](int i, int j) -> size_t { return down ? (static_cast<size_t>(i) * w + j) : (static_cast<size_t>(j) * w + i); };
    float k = 1.0f / static_cast<float>(2 * r + 1);
    for (int j = 0; j < m; ++j) {
        auto g = [&](int i) { return src[at(std::clamp(i, 0, n - 1), j)]; };
        std::array<float, 3> s{0.0f, 0.0f, 0.0f};
        for (int i = -r; i <= r; ++i) {
            auto v = g(i);
            for (int c = 0; c < 3; ++c) s[c] += v[c];
        }
        for (int i = 0; i < n; ++i) {
            dst[at(i, j)] = {s[0] * k, s[1] * k, s[2] * k};
            auto addV = g(i + r + 1);
            auto subV = g(i - r);
            for (int c = 0; c < 3; ++c) s[c] += addV[c] - subV[c];
        }
    }
}

FrostSmall BoxBlurSmall(const FrostSmall& in, int r) {
    if (r <= 0) return in;
    std::vector<std::array<float, 3>> p = in.px, tmp;
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurPass(p, tmp, in.w, in.h, r, true);
        BoxBlurPass(tmp, p, in.w, in.h, r, false);
    }
    return FrostSmall{in.w, in.h, std::move(p)};
}

void EnforceReadableContrast(std::vector<std::array<float, 3>>& px, bool dark) {
    if (px.empty()) return;
    const float fg = dark ? 0.92f : 0.0123f;
    const float limit = dark ? ((fg + 0.05f) / 3.5f - 0.05f) : (3.5f * (fg + 0.05f) - 0.05f);
    const float target = dark ? 0.05f : 0.97f;
    const float at = static_cast<float>(px.size() - 1) * (dark ? 0.90f : 0.10f);
    std::vector<float> vals(px.size());
    auto isBad = [&](float t) {
        auto lin = [&](float c) {
            c += (target - c) * t;
            return c * c * (0.55f + 0.45f * c);
        };
        for (size_t i = 0; i < px.size(); ++i) {
            vals[i] = lin(px[i][0]) * 0.2126f + lin(px[i][1]) * 0.7152f + lin(px[i][2]) * 0.0722f;
        }
        std::sort(vals.begin(), vals.end());
        size_t idx = std::min(vals.size() - 1, static_cast<size_t>(at));
        float f = at - static_cast<float>(idx);
        float q = vals[idx] + (vals[std::min(vals.size() - 1, idx + 1)] - vals[idx]) * f;
        return dark ? (q > limit) : (q < limit);
    };
    if (!isBad(0.0f)) return;
    float lo = 0.0f, hi = 1.0f;
    for (int it = 0; it < 6; ++it) {
        float m = (lo + hi) * 0.5f;
        if (isBad(m)) lo = m;
        else hi = m;
    }
    for (auto& c : px) {
        for (float& v : c) v += (target - v) * hi;
    }
}

bool CaptureRectBits(HDC srcDc, int srcX, int srcY, int w, int h, std::vector<uint8_t>& outBits) {
    if (!srcDc || w <= 0 || h <= 0) return false;
    HDC mem = CreateCompatibleDC(srcDc);
    if (!mem) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(mem, bmp);
        ok = BitBlt(mem, 0, 0, w, h, srcDc, srcX, srcY, SRCCOPY) != FALSE;
        GdiFlush();
        if (ok) {
            outBits.resize(static_cast<size_t>(w) * h * 4);
            memcpy(outBits.data(), bits, outBits.size());
        }
        SelectObject(mem, old);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(mem);
    return ok;
}

FrostFrame GrabFrostFrame(RECT area, int blurSetting, int glassMode, int themeMode, bool wasDark) {
    FrostFrame out;
    int w = std::max(8, static_cast<int>(area.right - area.left));
    int h = std::max(4, static_cast<int>(area.bottom - area.top));
    int sw = std::max(8, w / 6);
    int sh = std::max(4, h / 6);

    std::vector<uint8_t> raw;
    HDC scr = GetDC(nullptr);
    bool got = scr && CaptureRectBits(scr, area.left, area.top, w, h, raw);
    if (scr) ReleaseDC(nullptr, scr);

    FrostSmall sm;
    if (got && !raw.empty()) {
        sm = ShrinkBgra(raw.data(), w, h, 0, 0, w, h, sw, sh);
    } else {
        sm.w = sw;
        sm.h = sh;
        sm.px.assign(static_cast<size_t>(sw) * sh, {0.09f, 0.10f, 0.13f});
    }

    // Check desktop fallback if totally pitch-black (e.g., protected display/blank)
    if (sm.MaxChan() * 255.0f < 1.5f) {
        HWND progman = FindDesktopShellWindow();
        if (progman) {
            RECT pr{};
            GetWindowRect(progman, &pr);
            int pw = std::max(1, static_cast<int>(pr.right - pr.left));
            int ph = std::max(1, static_cast<int>(pr.bottom - pr.top));
            HDC dc = GetDC(nullptr);
            HDC mem = CreateCompatibleDC(dc);
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = pw;
            bi.bmiHeader.biHeight = -ph;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            void* bits = nullptr;
            HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bmp && bits) {
                HGDIOBJ old = SelectObject(mem, bmp);
                if (PrintWindow(progman, mem, 2 /*PW_RENDERFULLCONTENT*/)) {
                    GdiFlush();
                    FrostSmall deskSm = ShrinkBgra(static_cast<const uint8_t*>(bits), pw, ph,
                                                   area.left - pr.left, area.top - pr.top, w, h, sw, sh);
                    if (deskSm.MaxChan() * 255.0f >= 4.0f) sm = std::move(deskSm);
                }
                SelectObject(mem, old);
            }
            if (bmp) DeleteObject(bmp);
            DeleteDC(mem);
            if (dc) ReleaseDC(nullptr, dc);
        }
    }

    float radius = std::clamp(static_cast<float>(blurSetting), 0.0f, 10.0f) * 2.0f / 3.0f;
    if (radius > 0.05f) {
        int lo = static_cast<int>(radius);
        float frac = radius - static_cast<float>(lo);
        FrostSmall a = (lo > 0) ? BoxBlurSmall(sm, lo) : sm;
        if (frac < 0.02f) {
            sm = std::move(a);
        } else {
            FrostSmall b = BoxBlurSmall(sm, lo + 1);
            for (size_t i = 0; i < a.px.size() && i < b.px.size(); ++i) {
                for (int c = 0; c < 3; ++c) a.px[i][c] = a.px[i][c] * (1.0f - frac) + b.px[i][c] * frac;
            }
            sm = std::move(a);
        }
    }

    float lumSum = 0.0f;
    for (const auto& c : sm.px) lumSum += c[0] * 0.30f + c[1] * 0.59f + c[2] * 0.11f;
    float lum = sm.px.empty() ? 0.2f : (lumSum / static_cast<float>(sm.px.size()));
    bool autoDark = lum < (wasDark ? 0.40f : 0.34f);
    bool dark = (themeMode == 1) ? true : ((themeMode == 2) ? false : autoDark);

    // Clear Glass mode (glassMode == 1) uses softer vivid haze; Frosted modes use crisp obsidian/alabaster frosting
    float haze = (glassMode == 1) ? 26.0f : 52.0f;
    float t = haze / 100.0f;
    float k = dark ? (0.95f * std::pow(t, 0.9f)) : (0.97f * std::sqrt(t));
    float sat = dark ? 0.55f : 1.15f;
    float br = dark ? 0.80f : 1.0f;
    const float to[3] = {dark ? 0.12f : 0.93f, dark ? 0.12f : 0.93f, dark ? 0.14f : 0.95f};

    for (auto& c : sm.px) {
        float g = (c[0] + c[1] + c[2]) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            c[i] = std::clamp((g + (c[i] - g) * sat) * br * (1.0f - k) + to[i] * k, 0.0f, 1.0f);
        }
    }
    EnforceReadableContrast(sm.px, dark);

    out.w = static_cast<uint32_t>(sm.w);
    out.h = static_cast<uint32_t>(sm.h);
    out.luma = lum;
    out.bgraPremul.resize(sm.px.size() * 4);
    for (size_t i = 0; i < sm.px.size(); ++i) {
        out.bgraPremul[i * 4 + 0] = static_cast<uint8_t>(std::clamp(sm.px[i][2], 0.0f, 1.0f) * 255.0f);
        out.bgraPremul[i * 4 + 1] = static_cast<uint8_t>(std::clamp(sm.px[i][1], 0.0f, 1.0f) * 255.0f);
        out.bgraPremul[i * 4 + 2] = static_cast<uint8_t>(std::clamp(sm.px[i][0], 0.0f, 1.0f) * 255.0f);
        out.bgraPremul[i * 4 + 3] = 255;
    }
    return out;
}

// ---------------------------------------------------------------------------
// WIC Decoder + Cover Art + Accent Extraction
// ---------------------------------------------------------------------------
struct DecodedPic {
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> bgraPremul;
};

static std::mutex g_wicMtx;
static ComPtr<IWICImagingFactory> g_wicFactory;

IWICImagingFactory* SharedWicFactory() {
    std::lock_guard<std::mutex> lock(g_wicMtx);
    if (!g_wicFactory) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         __uuidof(IWICImagingFactory), reinterpret_cast<void**>(g_wicFactory.GetAddressOf()));
    }
    return g_wicFactory.Get();
}

static void ReleaseSharedWicFactory() {
    std::lock_guard<std::mutex> lock(g_wicMtx);
    g_wicFactory.Reset();
}

bool DecodeBytesToPbgra(const uint8_t* data, size_t len, uint32_t maxDim, DecodedPic& out) {
    if (!data || len == 0) return false;
    IWICImagingFactory* fac = SharedWicFactory();
    if (!fac) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(len)))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return false;

    uint32_t tw = w, th = h;
    if (std::max(w, h) > maxDim) {
        float sc = static_cast<float>(maxDim) / static_cast<float>(std::max(w, h));
        tw = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(w * sc)));
        th = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(h * sc)));
    }

    ComPtr<IWICBitmapSource> src = frame;
    if (tw != w || th != h) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(frame.Get(), tw, th, WICBitmapInterpolationModeFant))) {
            src = scaler;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out.w = tw;
    out.h = th;
    out.bgraPremul.resize(static_cast<size_t>(tw) * th * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, tw * 4, static_cast<UINT>(out.bgraPremul.size()), out.bgraPremul.data()));
}

bool LooksLikeGenericAppIcon(const DecodedPic& p, bool isBrowser) {
    if (p.w == 0 || p.h == 0 || std::max(p.w, p.h) <= 48) return true;
    int transparent = 0;
    for (int i = 0; i < 144; ++i) {
        uint32_t x = static_cast<uint32_t>((2 * (i % 12) + 1) * p.w / 24);
        uint32_t y = static_cast<uint32_t>((2 * (i / 12) + 1) * p.h / 24);
        size_t idx = (static_cast<size_t>(std::min(y, p.h - 1)) * p.w + std::min(x, p.w - 1)) * 4;
        if (p.bgraPremul[idx + 3] < 40) ++transparent;
    }
    if (transparent > 14) return true;
    if (isBrowser && std::max(p.w, p.h) <= 180) {
        auto pix = [&](uint32_t x, uint32_t y) {
            return &p.bgraPremul[(static_cast<size_t>(std::min(y, p.h - 1)) * p.w + std::min(x, p.w - 1)) * 4];
        };
        const uint8_t* c0 = pix(2, 2);
        const std::pair<uint32_t, uint32_t> pts[] = {
            {p.w - 3, 2}, {2, p.h - 3}, {p.w - 3, p.h - 3}, {p.w / 2, 2}, {p.w / 2, p.h - 3}
        };
        bool flatBorder = true;
        for (auto [x, y] : pts) {
            const uint8_t* q = pix(x, y);
            int diff = std::abs(q[0] - c0[0]) + std::abs(q[1] - c0[1]) + std::abs(q[2] - c0[2]);
            if (diff > 12) { flatBorder = false; break; }
        }
        if (flatBorder) return true;
    }
    return false;
}

D2D1_COLOR_F ExtractPicAccent(const DecodedPic& p) {
    if (p.bgraPremul.empty()) return HexCol(kColGreen);
    float bestScore = -1.0f;
    D2D1_COLOR_F best = HexCol(kColGreen);
    double rs = 0, gs = 0, bs = 0, ws = 0;
    size_t step = std::max<size_t>(1, (static_cast<size_t>(p.w) * p.h) / 400);
    for (size_t i = 0; i < static_cast<size_t>(p.w) * p.h; i += step) {
        const uint8_t* c = &p.bgraPremul[i * 4];
        if (c[3] < 120) continue;
        float r = c[2] / 255.0f, g = c[1] / 255.0f, b = c[0] / 255.0f;
        HlsColor hls = RgbToHls(r, g, b);
        float satW = hls.s * (1.0f - std::fabs(hls.l - 0.5f) * 1.4f);
        if (satW > bestScore) { bestScore = satW; best = D2D1::ColorF(r, g, b, 1.0f); }
        rs += r; gs += g; bs += b; ws += 1.0;
    }
    if (bestScore > 0.18f) return best;
    if (ws > 0.0) return D2D1::ColorF(static_cast<float>(rs / ws), static_cast<float>(gs / ws), static_cast<float>(bs / ws), 1.0f);
    return HexCol(kColGreen);
}

// ---------------------------------------------------------------------------
// Async SMTC Media Engine (media.rs port)
// ---------------------------------------------------------------------------
enum class MediaCmdKind { Play, Next, Prev, Seek, Shuffle, Repeat };
struct MediaCmd { MediaCmdKind kind; double num = 0.0; bool flag = false; int mode = 0; };

struct IslandMediaState {
    bool active = false;
    bool playing = false;
    std::wstring title;
    std::wstring artist;
    std::wstring appName;
    std::wstring source; // "spotify", "yandex", "ytmusic", "soundcloud", "other"
    double position = 0.0;
    double duration = 0.0;
    ULONGLONG readMs = 0;
    bool shuffle = false;
    int repeat = 0; // 0=none, 1=track, 2=list
    bool canShuffle = false;
    bool canRepeat = false;
    bool canSeek = false;
    DecodedPic cover;
    D2D1_COLOR_F accent = HexCol(kColGreen);
    uint32_t coverSeq = 0;

    double NowPos(ULONGLONG nowMs) const {
        double p = position + (playing && nowMs > readMs ? (nowMs - readMs) / 1000.0 : 0.0);
        return (duration > 0.0) ? std::min(std::max(0.0, p), duration) : std::max(0.0, p);
    }
};

std::mutex g_mediaMtx;
IslandMediaState g_mediaState;
std::deque<MediaCmd> g_mediaCmds;
HANDLE g_mediaThread = nullptr;
HANDLE g_mediaEv = nullptr;
bool g_askedPlayHold = false;
bool g_askedPlayVal = false;
ULONGLONG g_askedPlayMs = 0;
bool g_askedSeekHold = false;
double g_askedSeekPos = 0.0;
ULONGLONG g_askedSeekMs = 0;

// ---------------------------------------------------------------------------
// Universal Multi-Source Lyrics Engine (lrclib.net exact/search + lyrics.ovh)
// ---------------------------------------------------------------------------
struct LyricLine {
    double timeSec = -1.0; // >= 0 for synced LRC, < 0 for plain
    std::wstring text;
};

struct TrackLyricsState {
    std::wstring songKey;
    bool loading = false;
    bool found = false;
    bool synced = false;
    std::vector<LyricLine> lines;
};

std::mutex g_lyricsMtx;
TrackLyricsState g_lyricsState;
std::wstring g_lyricsReqKey;
std::wstring g_lyricsReqTitle;
std::wstring g_lyricsReqArtist;
double g_lyricsReqDur = 0.0;
HANDLE g_lyricsThread = nullptr;
HANDLE g_lyricsEv = nullptr;

std::wstring LyricsUtf8ToW(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string LyricsWToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring LyricsUrlEncode(const std::wstring& s) {
    std::string u = LyricsWToUtf8(s);
    std::wstring out;
    out.reserve(u.size() * 2);
    for (unsigned char c : u) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else if (c == ' ') {
            out += L"%20";
        } else {
            wchar_t hex[8]{};
            _snwprintf_s(hex, _TRUNCATE, L"%%%02X", c);
            out += hex;
        }
    }
    return out;
}

bool LyricsHttpGet(const std::wstring& host, const std::wstring& pathAndQuery, std::string& outBody) {
    outBody.clear();
    HINTERNET hSess = WinHttpOpen(L"NexusFlow/1.4", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 3500, 4000, 4000, 6000);
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", pathAndQuery.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    bool ok = false;
    if (hReq) {
        if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            if (status >= 200 && status < 300) {
                DWORD avail = 0;
                char buf[4096];
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                    DWORD toRead = std::min<DWORD>(avail, sizeof(buf));
                    DWORD rd = 0;
                    if (!WinHttpReadData(hReq, buf, toRead, &rd) || rd == 0) break;
                    outBody.append(buf, rd);
                    if (outBody.size() > (1ULL << 20)) break;
                }
                ok = !outBody.empty();
            }
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

std::wstring TrimWs(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

std::wstring CleanTrackSegment(std::wstring s, bool isArtist) {
    // Strip trailing player tags like "| YouTube", "- Topic", "— Яндекс Музыка"
    static constexpr const wchar_t* kTailSep[] = {
        L" | ", L" — Яндекс", L" - Яндекс", L" | YouTube", L" - YouTube", L" - Topic"
    };
    for (const wchar_t* sep : kTailSep) {
        size_t pos = s.find(sep);
        if (pos != std::wstring::npos && pos > 0) s.resize(pos);
    }
    if (!isArtist) {
        // Strip bracketed noise tags: (Official Video), [Lyrics], (feat. ...), (prod. ...), etc.
        auto stripParens = [&](wchar_t openC, wchar_t closeC) {
            size_t pos = 0;
            while ((pos = s.find(openC, pos)) != std::wstring::npos) {
                size_t cl = s.find(closeC, pos + 1);
                if (cl == std::wstring::npos) break;
                std::wstring inside = s.substr(pos + 1, cl - pos - 1);
                std::wstring low;
                low.reserve(inside.size());
                for (wchar_t c : inside) low.push_back(static_cast<wchar_t>(towlower(c)));
                static constexpr const wchar_t* kNoise[] = {
                    L"official", L"video", L"audio", L"lyric", L"visual", L"explicit",
                    L"remaster", L"feat", L"ft.", L"prod", L"hd", L"4k", L"hq",
                    L"slowed", L"reverb", L"bass", L"клип", L"премьера", L"текст",
                    L"слова", L"аудио", L"перевод", L"лирик", L"live", L"версия", L"version"
                };
                bool noise = inside.empty();
                for (const wchar_t* kw : kNoise) {
                    if (low.find(kw) != std::wstring::npos) { noise = true; break; }
                }
                if (noise) {
                    s.erase(pos, cl - pos + 1);
                } else {
                    pos = cl + 1;
                }
            }
        };
        stripParens(L'(', L')');
        stripParens(L'[', L']');

        // Strip inline "feat. ..." / "ft. ..." at end of title
        std::wstring low;
        low.reserve(s.size());
        for (wchar_t c : s) low.push_back(static_cast<wchar_t>(towlower(c)));
        for (const wchar_t* fm : {L" feat.", L" feat ", L" ft.", L" ft "}) {
            size_t p = low.find(fm);
            if (p != std::wstring::npos && p > 1) { s.resize(p); break; }
        }
    } else {
        // Take primary artist if multiple separated by comma or feat.
        for (const wchar_t* sp : {L", ", L" feat.", L" feat ", L" ft.", L" ft ", L" x ", L" × "}) {
            std::wstring low;
            for (wchar_t c : s) low.push_back(static_cast<wchar_t>(towlower(c)));
            size_t p = low.find(sp);
            if (p != std::wstring::npos && p >= 2) { s.resize(p); break; }
        }
    }
    // Collapse double spaces
    std::wstring out;
    out.reserve(s.size());
    bool prevSp = false;
    for (wchar_t c : s) {
        if (iswspace(c)) {
            if (!prevSp) out.push_back(L' ');
            prevSp = true;
        } else {
            out.push_back(c);
            prevSp = false;
        }
    }
    return TrimWs(out);
}

bool TrySplitArtistTitle(const std::wstring& rawTitle, std::wstring& outArtist, std::wstring& outTitle) {
    for (const wchar_t* sep : {L" — ", L" – ", L" - ", L" : "}) {
        size_t pos = rawTitle.find(sep);
        if (pos != std::wstring::npos && pos >= 2 && pos + wcslen(sep) + 1 < rawTitle.size()) {
            outArtist = CleanTrackSegment(rawTitle.substr(0, pos), true);
            outTitle = CleanTrackSegment(rawTitle.substr(pos + wcslen(sep)), false);
            return !outArtist.empty() && !outTitle.empty();
        }
    }
    return false;
}

std::vector<LyricLine> ParseLrcLyrics(const std::wstring& raw) {
    std::vector<LyricLine> out;
    size_t i = 0;
    while (i < raw.size()) {
        size_t nl = raw.find(L'\n', i);
        if (nl == std::wstring::npos) nl = raw.size();
        std::wstring ln = raw.substr(i, nl - i);
        if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
        i = (nl < raw.size()) ? nl + 1 : nl;

        std::vector<double> stamps;
        size_t p = 0;
        while (p < ln.size() && ln[p] == L'[') {
            size_t rb = ln.find(L']', p + 1);
            if (rb == std::wstring::npos) break;
            std::wstring tag = ln.substr(p + 1, rb - (p + 1));
            size_t colon = tag.find(L':');
            if (colon != std::wstring::npos && colon > 0 && iswdigit(tag[0])) {
                int mins = _wtoi(tag.substr(0, colon).c_str());
                double secs = wcstod(tag.substr(colon + 1).c_str(), nullptr);
                if (mins >= 0 && secs >= 0.0 && secs < 65.0) {
                    stamps.push_back(mins * 60.0 + secs);
                }
            }
            p = rb + 1;
        }
        if (stamps.empty()) continue;
        std::wstring text = TrimWs(ln.substr(p));
        if (text.empty()) text = L"♪";
        for (double t : stamps) out.push_back(LyricLine{t, text});
    }
    std::sort(out.begin(), out.end(), [](const LyricLine& a, const LyricLine& b) { return a.timeSec < b.timeSec; });
    return out;
}

std::vector<LyricLine> ParsePlainLyrics(const std::wstring& raw) {
    std::vector<LyricLine> out;
    size_t i = 0;
    bool first = true;
    while (i < raw.size()) {
        size_t nl = raw.find(L'\n', i);
        if (nl == std::wstring::npos) nl = raw.size();
        std::wstring ln = raw.substr(i, nl - i);
        if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
        ln = TrimWs(ln);
        i = (nl < raw.size()) ? nl + 1 : nl;
        if (first && (ln.rfind(L"Paroles de la chanson", 0) == 0)) {
            first = false;
            continue;
        }
        first = false;
        if (ln.empty()) {
            if (!out.empty() && out.back().text != L"♪") continue;
            continue;
        }
        out.push_back(LyricLine{-1.0, std::move(ln)});
    }
    return out;
}

std::wstring NormalizeCmpStr(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) {
        if (iswalnum(c)) o.push_back(static_cast<wchar_t>(towlower(c)));
    }
    return o;
}

bool TryExtractLrclibObj(const winrt::Windows::Data::Json::JsonObject& obj, TrackLyricsState& out) {
    auto readStr = [&](const wchar_t* k) -> std::wstring {
        if (!obj.HasKey(k)) return {};
        auto v = obj.Lookup(k);
        if (!v || v.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) return {};
        return v.GetString().c_str();
    };
    std::wstring synced = readStr(L"syncedLyrics");
    if (!synced.empty()) {
        auto parsed = ParseLrcLyrics(synced);
        if (!parsed.empty()) {
            out.lines = std::move(parsed);
            out.synced = true;
            out.found = true;
            return true;
        }
    }
    std::wstring plain = readStr(L"plainLyrics");
    if (!plain.empty()) {
        auto parsed = ParsePlainLyrics(plain);
        if (!parsed.empty()) {
            out.lines = std::move(parsed);
            out.synced = false;
            out.found = true;
            return true;
        }
    }
    return false;
}

TrackLyricsState FetchTrackLyricsUniversal(const std::wstring& songKey, const std::wstring& rawTitle,
                                           const std::wstring& rawArtist, double durationSec) {
    TrackLyricsState res;
    res.songKey = songKey;
    std::wstring cTitle = CleanTrackSegment(rawTitle, false);
    std::wstring cArtist = CleanTrackSegment(rawArtist, true);
    if (cArtist == L"Браузер" || cArtist == L"Музыка" || cArtist == L"YouTube" || cArtist == L"YouTube Music") {
        cArtist.clear();
    }

    std::wstring spArtist, spTitle;
    bool hasSplit = TrySplitArtistTitle(rawTitle, spArtist, spTitle);

    struct Pair { std::wstring a; std::wstring t; };
    std::vector<Pair> pairs;
    if (!cArtist.empty() && !cTitle.empty()) pairs.push_back({cArtist, cTitle});
    if (hasSplit) pairs.push_back({spArtist, spTitle});
    // Also try clean rawTitle without split in case split dash is part of song title
    if (!rawArtist.empty() && CleanTrackSegment(rawArtist, true) != cArtist) {
        pairs.push_back({TrimWs(rawArtist), cTitle});
    }

    // 1. Exact lrclib /api/get
    for (const auto& p : pairs) {
        if (g_stopping.load()) return res;
        std::wstring q = L"/api/get?artist_name=" + LyricsUrlEncode(p.a) + L"&track_name=" + LyricsUrlEncode(p.t);
        if (durationSec > 10.0) q += L"&duration=" + std::to_wstring(static_cast<int>(std::lround(durationSec)));
        std::string body;
        if (LyricsHttpGet(L"lrclib.net", q, body)) {
            try {
                auto obj = winrt::Windows::Data::Json::JsonObject::Parse(LyricsUtf8ToW(body));
                if (TryExtractLrclibObj(obj, res)) return res;
            } catch (...) {}
        }
    }

    // 2. Fuzzy lrclib /api/search?q=...
    std::vector<std::wstring> queries;
    for (const auto& p : pairs) {
        std::wstring q = TrimWs(p.a + L" " + p.t);
        if (!q.empty() && std::find(queries.begin(), queries.end(), q) == queries.end()) queries.push_back(q);
    }
    if (!cTitle.empty() && std::find(queries.begin(), queries.end(), cTitle) == queries.end()) queries.push_back(cTitle);
    if (hasSplit && std::find(queries.begin(), queries.end(), spTitle) == queries.end()) queries.push_back(spTitle);

    const std::wstring cmpTitle = NormalizeCmpStr(hasSplit ? spTitle : cTitle);
    const std::wstring cmpArtist = NormalizeCmpStr(!cArtist.empty() ? cArtist : spArtist);

    for (const auto& qStr : queries) {
        if (g_stopping.load()) return res;
        std::string body;
        if (!LyricsHttpGet(L"lrclib.net", L"/api/search?q=" + LyricsUrlEncode(qStr), body)) continue;
        try {
            auto arr = winrt::Windows::Data::Json::JsonArray::Parse(LyricsUtf8ToW(body));
            int bestScore = -10000;
            TrackLyricsState bestCand;
            bestCand.songKey = songKey;
            for (uint32_t i = 0; i < arr.Size() && i < 15; ++i) {
                auto val = arr.GetAt(i);
                if (val.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                auto obj = val.GetObject();
                TrackLyricsState cand;
                cand.songKey = songKey;
                if (!TryExtractLrclibObj(obj, cand)) continue;

                int score = cand.synced ? 60 : 15;
                if (obj.HasKey(L"duration") && obj.Lookup(L"duration").ValueType() == winrt::Windows::Data::Json::JsonValueType::Number && durationSec > 10.0) {
                    double d = obj.Lookup(L"duration").GetNumber();
                    double diff = std::abs(d - durationSec);
                    if (diff < 4.0) score += 35;
                    else if (diff < 10.0) score += 20;
                    else if (diff > 35.0) score -= 20;
                }
                if (obj.HasKey(L"trackName") && obj.Lookup(L"trackName").ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
                    std::wstring nt = NormalizeCmpStr(obj.Lookup(L"trackName").GetString().c_str());
                    if (!cmpTitle.empty()) {
                        if (nt == cmpTitle) score += 40;
                        else if (nt.find(cmpTitle) != std::wstring::npos || cmpTitle.find(nt) != std::wstring::npos) score += 20;
                    }
                }
                if (obj.HasKey(L"artistName") && obj.Lookup(L"artistName").ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
                    std::wstring na = NormalizeCmpStr(obj.Lookup(L"artistName").GetString().c_str());
                    if (!cmpArtist.empty()) {
                        if (na == cmpArtist) score += 35;
                        else if (na.find(cmpArtist) != std::wstring::npos || cmpArtist.find(na) != std::wstring::npos) score += 18;
                    }
                }
                if (score > bestScore) {
                    bestScore = score;
                    bestCand = std::move(cand);
                }
            }
            if (bestCand.found) return bestCand;
        } catch (...) {}
    }

    // 3. Fallback api.lyrics.ovh/v1/<artist>/<title>
    for (const auto& p : pairs) {
        if (g_stopping.load() || p.a.empty() || p.t.empty()) continue;
        std::string body;
        std::wstring path = L"/v1/" + LyricsUrlEncode(p.a) + L"/" + LyricsUrlEncode(p.t);
        if (LyricsHttpGet(L"api.lyrics.ovh", path, body)) {
            try {
                auto obj = winrt::Windows::Data::Json::JsonObject::Parse(LyricsUtf8ToW(body));
                if (obj.HasKey(L"lyrics") && obj.Lookup(L"lyrics").ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
                    auto parsed = ParsePlainLyrics(obj.Lookup(L"lyrics").GetString().c_str());
                    if (!parsed.empty()) {
                        res.lines = std::move(parsed);
                        res.synced = false;
                        res.found = true;
                        return res;
                    }
                }
            } catch (...) {}
        }
    }
    return res;
}

DWORD WINAPI LyricsWorkerProc(LPVOID) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    std::unordered_map<std::wstring, TrackLyricsState> cache;
    std::deque<std::wstring> cacheOrder;
    std::wstring lastProcessedKey;

    while (!g_stopping.load()) {
        std::wstring key, title, artist;
        double dur = 0.0;
        {
            std::lock_guard<std::mutex> lock(g_lyricsMtx);
            if (!g_lyricsReqKey.empty() && g_lyricsReqKey != lastProcessedKey) {
                key = g_lyricsReqKey;
                title = g_lyricsReqTitle;
                artist = g_lyricsReqArtist;
                dur = g_lyricsReqDur;
            }
        }
        if (key.empty()) {
            WaitForSingleObject(g_lyricsEv, 1500);
            continue;
        }
        lastProcessedKey = key;

        auto cit = cache.find(key);
        if (cit != cache.end()) {
            std::lock_guard<std::mutex> lock(g_lyricsMtx);
            if (g_lyricsReqKey == key) g_lyricsState = cit->second;
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(g_lyricsMtx);
            if (g_lyricsReqKey == key) {
                g_lyricsState = TrackLyricsState{key, true, false, false, {}};
            }
        }

        TrackLyricsState fetched = FetchTrackLyricsUniversal(key, title, artist, dur);
        if (g_stopping.load()) break;

        if (cache.size() >= 48 && !cacheOrder.empty()) {
            cache.erase(cacheOrder.front());
            cacheOrder.pop_front();
        }
        cache[key] = fetched;
        cacheOrder.push_back(key);

        std::lock_guard<std::mutex> lock(g_lyricsMtx);
        if (g_lyricsReqKey == key) {
            g_lyricsState = std::move(fetched);
        }
    }
    winrt::uninit_apartment();
    return 0;
}

void RequestTrackLyricsAsync(const std::wstring& key, const std::wstring& title, const std::wstring& artist, double dur) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(g_lyricsMtx);
        if (g_lyricsReqKey != key) {
            g_lyricsReqKey = key;
            g_lyricsReqTitle = title;
            g_lyricsReqArtist = artist;
            g_lyricsReqDur = dur;
            if (key.empty()) {
                g_lyricsState = TrackLyricsState{};
            } else if (g_lyricsState.songKey != key) {
                g_lyricsState = TrackLyricsState{key, true, false, false, {}};
                notify = true;
            }
        }
    }
    if (notify && g_lyricsEv) SetEvent(g_lyricsEv);
}

std::wstring LowerStr(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool IsBrowserAppId(const std::wstring& low) {
    static const wchar_t* kBrowsers[] = {L"chrome", L"msedge", L"firefox", L"opera", L"brave", L"vivaldi", L"browser"};
    for (auto* b : kBrowsers) if (low.find(b) != std::wstring::npos) return true;
    return false;
}

bool AnyWindowTitleContains(const wchar_t* pat) {
    struct Ctx { const wchar_t* pat; bool found; } ctx{pat, false};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(h)) return TRUE;
        wchar_t buf[256]{};
        if (GetWindowTextW(h, buf, 256) > 0) {
            if (LowerStr(buf).find(c->pat) != std::wstring::npos) { c->found = true; return FALSE; }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

void QueueMediaCmd(MediaCmd cmd) {
    {
        std::lock_guard<std::mutex> lock(g_mediaMtx);
        if (cmd.kind == MediaCmdKind::Play) {
            ULONGLONG now = GetTickCount64();
            g_mediaState.position = g_mediaState.NowPos(now);
            g_mediaState.readMs = now;
            g_mediaState.playing = !g_mediaState.playing;
            g_askedPlayHold = true;
            g_askedPlayVal = g_mediaState.playing;
            g_askedPlayMs = now;
        } else if (cmd.kind == MediaCmdKind::Seek) {
            ULONGLONG now = GetTickCount64();
            g_mediaState.position = cmd.num;
            g_mediaState.readMs = now;
            g_askedSeekHold = true;
            g_askedSeekPos = cmd.num;
            g_askedSeekMs = now;
        } else if (cmd.kind == MediaCmdKind::Next || cmd.kind == MediaCmdKind::Prev) {
            g_askedSeekHold = false;
        } else if (cmd.kind == MediaCmdKind::Shuffle) {
            g_mediaState.shuffle = cmd.flag;
        } else if (cmd.kind == MediaCmdKind::Repeat) {
            g_mediaState.repeat = cmd.mode;
        }
        g_mediaCmds.push_back(cmd);
    }
    if (g_mediaEv) SetEvent(g_mediaEv);
}

void OpenPlayerSource(const std::wstring& source) {
    const wchar_t* url = L"spotify:";
    if (source == L"ytmusic") url = L"https://music.youtube.com";
    else if (source == L"soundcloud") url = L"https://soundcloud.com";
    else if (source == L"yandex") {
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"yandexmusic", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            RegCloseKey(k);
            url = L"yandexmusic://";
        } else {
            url = L"https://music.yandex.ru";
        }
    }
    ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
}

DWORD WINAPI MediaWorkerProc(LPVOID) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    std::wstring chosenId, lastTitle, lastArtist, lastCoverKey;
    DecodedPic cachedCover;
    D2D1_COLOR_F cachedAccent = HexCol(kColGreen);
    uint32_t coverSeq = 0;
    int coverTries = 0;

    while (!g_stopping.load()) {
        // Process pending commands first
        std::deque<MediaCmd> cmds;
        {
            std::lock_guard<std::mutex> lock(g_mediaMtx);
            cmds.swap(g_mediaCmds);
        }
        try {
            if (!mgr) {
                mgr = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            }
            if (mgr) {
                auto sessions = mgr.GetSessions();
                winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession bestSess{nullptr};
                std::wstring bestId;
                bool bestPlaying = false;
                uint32_t sc = sessions ? sessions.Size() : 0;

                winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession curSess = mgr.GetCurrentSession();
                std::wstring curId = curSess ? curSess.SourceAppUserModelId().c_str() : L"";

                for (uint32_t i = 0; i < sc; ++i) {
                    auto s = sessions.GetAt(i);
                    std::wstring id = s.SourceAppUserModelId().c_str();
                    auto pb = s.GetPlaybackInfo();
                    bool on = pb && pb.PlaybackStatus() == winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    if (!bestSess) { bestSess = s; bestId = id; bestPlaying = on; }
                    else if (on && !bestPlaying) { bestSess = s; bestId = id; bestPlaying = true; }
                    else if (on == bestPlaying) {
                        if (id == chosenId) { bestSess = s; bestId = id; }
                        else if (bestId != chosenId && id == curId) { bestSess = s; bestId = id; }
                    }
                }

                auto sendHardwareMediaKey = [](WORD vk) {
                    INPUT inp[2]{};
                    inp[0].type = INPUT_KEYBOARD; inp[0].ki.wVk = vk; inp[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
                    inp[1].type = INPUT_KEYBOARD; inp[1].ki.wVk = vk; inp[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
                    SendInput(2, inp, sizeof(INPUT));
                };

                bool hadNav = false;
                if (bestSess && !cmds.empty()) {
                    int64_t baseStartTicks = 0, baseEndTicks = 0;
                    try {
                        if (auto btl = bestSess.GetTimelineProperties()) {
                            baseStartTicks = btl.StartTime().count();
                            baseEndTicks = btl.EndTime().count();
                        }
                    } catch (...) {}
                    for (const auto& cmd : cmds) {
                        if (cmd.kind == MediaCmdKind::Play) {
                            bool ok = false;
                            try { ok = bestSess.TryTogglePlayPauseAsync().get(); } catch (...) {}
                            if (!ok) sendHardwareMediaKey(VK_MEDIA_PLAY_PAUSE);
                        } else if (cmd.kind == MediaCmdKind::Next) {
                            hadNav = true;
                            bool ok = false;
                            try { ok = bestSess.TrySkipNextAsync().get(); } catch (...) {}
                            if (!ok) sendHardwareMediaKey(VK_MEDIA_NEXT_TRACK);
                        } else if (cmd.kind == MediaCmdKind::Prev) {
                            hadNav = true;
                            bool ok = false;
                            try { ok = bestSess.TrySkipPreviousAsync().get(); } catch (...) {}
                            if (!ok) sendHardwareMediaKey(VK_MEDIA_PREV_TRACK);
                        } else if (cmd.kind == MediaCmdKind::Seek) {
                            int64_t targetTicks = baseStartTicks + static_cast<int64_t>(cmd.num * 1e7);
                            if (baseEndTicks > baseStartTicks) {
                                targetTicks = std::clamp(targetTicks, baseStartTicks, baseEndTicks);
                            }
                            try { bestSess.TryChangePlaybackPositionAsync(targetTicks).get(); } catch (...) {}
                        } else if (cmd.kind == MediaCmdKind::Shuffle) {
                            try { bestSess.TryChangeShuffleActiveAsync(cmd.flag).get(); } catch (...) {}
                        } else if (cmd.kind == MediaCmdKind::Repeat) {
                            try {
                                bestSess.TryChangeAutoRepeatModeAsync(static_cast<winrt::Windows::Media::MediaPlaybackAutoRepeatMode>(cmd.mode)).get();
                            } catch (...) {}
                        }
                    }
                    Sleep(hadNav ? 240 : 140);
                }

                if (bestSess) {
                    chosenId = bestId;
                    auto props = bestSess.TryGetMediaPropertiesAsync().get();
                    auto pb = bestSess.GetPlaybackInfo();
                    auto tl = bestSess.GetTimelineProperties();

                    IslandMediaState next;
                    if (props) {
                        next.title = props.Title().c_str();
                        next.artist = props.Artist().c_str();
                        if (next.artist.size() > 8 && next.artist.rfind(L" - Topic") == next.artist.size() - 8) {
                            next.artist.resize(next.artist.size() - 8);
                        }
                    }
                    next.active = !next.title.empty();
                    if (pb) {
                        next.playing = pb.PlaybackStatus() ==
                            winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                        if (auto ctrls = pb.Controls()) {
                            next.canShuffle = ctrls.IsShuffleEnabled();
                            next.canRepeat = ctrls.IsRepeatEnabled();
                            next.canSeek = ctrls.IsPlaybackPositionEnabled();
                        }
                        if (auto shuf = pb.IsShuffleActive()) next.shuffle = shuf.Value();
                        if (auto rep = pb.AutoRepeatMode()) next.repeat = static_cast<int>(rep.Value());
                    }
                    if (tl) {
                        const int64_t stTicks = tl.StartTime().count();
                        const int64_t enTicks = tl.EndTime().count();
                        next.duration = std::max(0.0, static_cast<double>(enTicks - stTicks) / 1e7);
                        double pos = std::max(0.0, static_cast<double>(tl.Position().count() - stTicks) / 1e7);
                        if (next.playing) {
                            FILETIME ft{};
                            GetSystemTimeAsFileTime(&ft);
                            ULARGE_INTEGER ui{};
                            ui.LowPart = ft.dwLowDateTime;
                            ui.HighPart = ft.dwHighDateTime;
                            int64_t lut = tl.LastUpdatedTime().time_since_epoch().count();
                            // FILETIME and WinRT DateTime share 1601-01-01 epoch in 100ns ticks
                            double passed = static_cast<double>(static_cast<int64_t>(ui.QuadPart) - lut) / 1e7;
                            if (passed > 0.0 && passed <= next.duration + 5.0) pos += passed;
                        }
                        next.position = (next.duration > 0.0) ? std::min(pos, next.duration) : pos;
                    }
                    next.readMs = GetTickCount64();

                    std::wstring low = LowerStr(bestId);
                    if (low.find(L"spotify") != std::wstring::npos) { next.source = L"spotify"; next.appName = L"Spotify"; }
                    else if (low.find(L"yandex") != std::wstring::npos) { next.source = L"yandex"; next.appName = L"Яндекс Музыка"; }
                    else if (low.find(L"youtube") != std::wstring::npos) { next.source = L"ytmusic"; next.appName = L"YouTube Music"; }
                    else if (IsBrowserAppId(low)) {
                        if (AnyWindowTitleContains(L"youtube music")) next.source = L"ytmusic";
                        else if (AnyWindowTitleContains(L"яндекс музыка") || AnyWindowTitleContains(L"yandex music")) next.source = L"yandex";
                        else if (AnyWindowTitleContains(L"soundcloud")) next.source = L"soundcloud";
                        else next.source = L"other";
                        next.appName = L"Браузер";
                    } else {
                        next.source = L"other";
                        next.appName = L"Музыка";
                    }

                    std::wstring songKey = next.title + L"\x1F" + next.artist;
                    if (songKey != lastCoverKey) {
                        lastCoverKey = songKey;
                        cachedCover = DecodedPic{};
                        cachedAccent = HexCol(kColGreen);
                        coverTries = 0;
                        ++coverSeq;
                        if (next.active) RequestTrackLyricsAsync(songKey, next.title, next.artist, next.duration);
                        else RequestTrackLyricsAsync(L"", L"", L"", 0.0);
                    }
                    if (cachedCover.bgraPremul.empty() && coverTries < 3 && props) {
                        ++coverTries;
                        try {
                            if (auto thumb = props.Thumbnail()) {
                                auto strm = thumb.OpenReadAsync().get();
                                uint64_t sz = strm.Size();
                                if (sz > 0 && sz <= (16ULL << 20)) {
                                    auto reader = winrt::Windows::Storage::Streams::DataReader(strm.GetInputStreamAt(0));
                                    uint32_t loaded = reader.LoadAsync(static_cast<uint32_t>(sz)).get();
                                    std::vector<uint8_t> raw(loaded);
                                    reader.ReadBytes(raw);
                                    DecodedPic pic;
                                    if (DecodeBytesToPbgra(raw.data(), raw.size(), 160, pic) &&
                                        !LooksLikeGenericAppIcon(pic, IsBrowserAppId(low))) {
                                        cachedCover = std::move(pic);
                                        cachedAccent = ExtractPicAccent(cachedCover);
                                        ++coverSeq;
                                    }
                                }
                            }
                        } catch (...) {}
                    }
                    next.cover = cachedCover;
                    next.accent = cachedAccent;
                    next.coverSeq = coverSeq;

                    std::lock_guard<std::mutex> lock(g_mediaMtx);
                    if (g_askedPlayHold && (GetTickCount64() - g_askedPlayMs) < 1800 &&
                        next.title == lastTitle && next.artist == lastArtist && next.playing != g_askedPlayVal) {
                        next.playing = g_askedPlayVal;
                    } else {
                        g_askedPlayHold = false;
                    }
                    if (g_askedSeekHold && (GetTickCount64() - g_askedSeekMs) < 1800 &&
                        next.title == lastTitle && next.artist == lastArtist &&
                        std::abs(next.position - g_askedSeekPos) > 1.8) {
                        next.position = g_askedSeekPos;
                    } else {
                        g_askedSeekHold = false;
                    }
                    lastTitle = next.title;
                    lastArtist = next.artist;
                    g_mediaState = std::move(next);
                } else {
                    lastCoverKey.clear();
                    RequestTrackLyricsAsync(L"", L"", L"", 0.0);
                    std::lock_guard<std::mutex> lock(g_mediaMtx);
                    g_mediaState = IslandMediaState{};
                }
            }
        } catch (...) {
            mgr = nullptr;
        }
        WaitForSingleObject(g_mediaEv, 850);
    }
    winrt::uninit_apartment();
    return 0;
}

// ---------------------------------------------------------------------------
// Active Calls, Privacy (mic/cam), Voice Levels & UIA Hangup
// ---------------------------------------------------------------------------
struct DownloadInfo {
    bool active = false;
    bool hasPct = false;
    float pct = 0.0f;
    double mbPerSec = 0.0;
    std::wstring label;
};

struct GameStatsInfo {
    int gpuTemp = -1;
    int cpuPct = 0;
    int pingMs = -1;
};

struct CallInfo {
    bool active = false;
    std::wstring appName;
    std::wstring exeBase;
    std::wstring launchUri;
    std::wstring myName;
    std::wstring otherName;
    bool micMuted = false;
    uint32_t accent = kColGreen;
    double sinceUnix = 0.0;
    float peakThem = 0.0f;
    float peakMe = 0.0f;
};

struct PrivacyState {
    std::vector<std::wstring> micApps;
    CallInfo call;
    DownloadInfo dl;
    GameStatsInfo stats;
};

double NowUnixSec() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return static_cast<double>(ui.QuadPart) / 1e7 - 11644473600.0;
}

std::wstring ExeBaseOfPid(DWORD pid) {
    if (!pid) return {};
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return {};
    wchar_t buf[MAX_PATH]{};
    DWORD n = MAX_PATH;
    std::wstring out;
    if (QueryFullProcessImageNameW(hp, 0, buf, &n)) {
        const wchar_t* sl = wcsrchr(buf, L'\\');
        out = sl ? (sl + 1) : buf;
        out = LowerStr(out);
        if (out.size() > 4 && out.rfind(L".exe") == out.size() - 4) out.resize(out.size() - 4);
    }
    CloseHandle(hp);
    return out;
}

std::vector<HWND> FindAppWindows(const std::wstring& exeBase, bool includeHidden) {
    struct EnumData {
        std::wstring exe;
        bool includeHidden;
        std::vector<std::pair<int, HWND>> found;
    } ed{exeBase, includeHidden, {}};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* d = reinterpret_cast<EnumData*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (!pid || ExeBaseOfPid(pid) != d->exe) return TRUE;
        if (GetWindow(h, GW_OWNER) != nullptr) return TRUE;
        const bool vis = IsWindowVisible(h) != FALSE;
        const int tlen = GetWindowTextLengthW(h);
        if (!d->includeHidden && !vis && tlen == 0) return TRUE;
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        wchar_t ttl[128]{};
        GetWindowTextW(h, ttl, 128);
        RECT rc{};
        GetWindowRect(h, &rc);
        int area = std::max(0, static_cast<int>(rc.right - rc.left)) * std::max(0, static_cast<int>(rc.bottom - rc.top));
        if (!vis && tlen == 0 && area < 40000 && wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
        int score = 0;
        if (vis && !IsIconic(h)) score += 1000;
        if (tlen > 0) score += 200;
        if (wcscmp(cls, L"Chrome_WidgetWin_1") == 0) score += 50;
        if (area >= 40000) score += 25;
        if (_wcsicmp(ttl, L"Discord Overlay") == 0 || _wcsicmp(ttl, L"Discord Updater") == 0) score -= 2000;
        d->found.push_back({score, h});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ed));
    std::sort(ed.found.begin(), ed.found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<HWND> out;
    out.reserve(ed.found.size());
    for (const auto& p : ed.found) out.push_back(p.second);
    return out;
}

void FocusOrLaunchCallApp(const std::wstring& exeBase, const std::wstring& launchUri) {
    auto hwnds = FindAppWindows(exeBase, true);
    for (HWND hw : hwnds) {
        if (GetWindowTextLengthW(hw) > 0 || IsWindowVisible(hw)) {
            if (!IsWindowVisible(hw)) ShowWindow(hw, SW_SHOW);
            if (IsIconic(hw)) ShowWindow(hw, SW_RESTORE);
            SetForegroundWindow(hw);
            return;
        }
    }
    if (!hwnds.empty()) {
        HWND hw = hwnds[0];
        ShowWindow(hw, SW_SHOW);
        ShowWindow(hw, SW_RESTORE);
        SetForegroundWindow(hw);
        return;
    }
    if (!launchUri.empty()) {
        ShellExecuteW(nullptr, L"open", launchUri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

std::wstring ReadDiscordLocalUsername(const std::wstring& exeBase) {
    if (exeBase.rfind(L"discord", 0) != 0) return {};
    wchar_t appData[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring path = std::wstring(appData) + L"\\" + exeBase + L"\\sentry\\scope_v3.json";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string raw;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 2 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(sz.QuadPart));
        DWORD rd = 0;
        ReadFile(h, &raw[0], static_cast<DWORD>(raw.size()), &rd, nullptr);
        raw.resize(rd);
    }
    CloseHandle(h);
    if (raw.empty()) return {};
    size_t uPos = raw.find("\"user\"");
    if (uPos == std::string::npos) return {};
    size_t kPos = raw.find("\"username\"", uPos);
    if (kPos == std::string::npos || kPos - uPos > 512) return {};
    size_t col = raw.find(':', kPos + 10);
    if (col == std::string::npos) return {};
    size_t q1 = raw.find('"', col + 1);
    if (q1 == std::string::npos) return {};
    size_t q2 = q1 + 1;
    while (q2 < raw.size()) {
        if (raw[q2] == '\\') { q2 += 2; continue; }
        if (raw[q2] == '"') break;
        ++q2;
    }
    if (q2 >= raw.size() || q2 <= q1 + 1) return {};
    std::string utf8 = raw.substr(q1 + 1, q2 - (q1 + 1));
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) return {};
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &out[0], wlen);
    return out;
}

std::wstring ExtractDiscordCallTitleName(const std::wstring& exeBase) {
    if (exeBase.rfind(L"discord", 0) != 0) return {};
    for (HWND hw : FindAppWindows(exeBase, true)) {
        wchar_t buf[256]{};
        if (GetWindowTextW(hw, buf, 256) <= 0) continue;
        std::wstring t(buf);
        if (_wcsicmp(t.c_str(), L"Discord") == 0 || _wcsicmp(t.c_str(), L"Discord Updater") == 0 ||
            _wcsicmp(t.c_str(), L"Discord Overlay") == 0) continue;
        if (t.rfind(L"• ", 0) == 0) t.erase(0, 2);
        if (t.rfind(L"Discord | ", 0) == 0) t.erase(0, 10);
        const std::wstring suf = L" - Discord";
        if (t.size() > suf.size() && _wcsicmp(t.c_str() + t.size() - suf.size(), suf.c_str()) == 0) {
            t.resize(t.size() - suf.size());
        }
        if (!t.empty() && t[0] == L'@') t.erase(0, 1);
        size_t pipe = t.find(L" | ");
        if (pipe != std::wstring::npos && pipe > 0) t.resize(pipe);
        if (!t.empty() && _wcsicmp(t.c_str(), L"Друзья") != 0 && _wcsicmp(t.c_str(), L"Friends") != 0 &&
            _wcsicmp(t.c_str(), L"Discord") != 0) {
            return t;
        }
    }
    return {};
}

bool GetDefaultCaptureEndpointMute(IMMDeviceEnumerator* en, bool& outMuted) {
    outMuted = false;
    if (!en) return false;
    bool got = false;
    for (ERole role : {eMultimedia, eCommunications}) {
        ComPtr<IMMDevice> dev;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, role, &dev)) && dev) {
            ComPtr<IAudioEndpointVolume> ep;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(ep.GetAddressOf()))) && ep) {
                BOOL m = FALSE;
                if (SUCCEEDED(ep->GetMute(&m))) {
                    got = true;
                    if (m) outMuted = true;
                }
            }
        }
    }
    return got;
}

bool TrySetWindowsMicMute(bool mute) {
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(en.GetAddressOf()))) || !en) return false;
    bool any = false;
    ComPtr<IMMDeviceCollection> caps;
    if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)) && caps) {
        UINT cnt = 0;
        caps->GetCount(&cnt);
        for (UINT i = 0; i < cnt; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(caps->Item(i, &dev)) || !dev) continue;
            ComPtr<IAudioEndpointVolume> ep;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(ep.GetAddressOf()))) && ep) {
                if (SUCCEEDED(ep->SetMute(mute ? TRUE : FALSE, nullptr))) any = true;
            }
        }
    }
    if (!any) {
        for (ERole role : {eMultimedia, eCommunications}) {
            ComPtr<IMMDevice> dev;
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, role, &dev)) && dev) {
                ComPtr<IAudioEndpointVolume> ep;
                if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void**>(ep.GetAddressOf()))) && ep) {
                    if (SUCCEEDED(ep->SetMute(mute ? TRUE : FALSE, nullptr))) any = true;
                }
            }
        }
    }
    return any;
}

bool TrySetAppCaptureMute(const std::wstring& exeBase, bool mute) {
    if (exeBase.empty()) return false;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(en.GetAddressOf()))) || !en) return false;
    bool any = false;
    ComPtr<IMMDeviceCollection> caps;
    if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)) && caps) {
        UINT cnt = 0;
        caps->GetCount(&cnt);
        for (UINT i = 0; i < cnt; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(caps->Item(i, &dev)) || !dev) continue;
            ComPtr<IAudioSessionManager2> mgr;
            if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) continue;
            ComPtr<IAudioSessionEnumerator> se;
            if (FAILED(mgr->GetSessionEnumerator(&se)) || !se) continue;
            int nSess = 0;
            se->GetCount(&nSess);
            for (int j = 0; j < nSess; ++j) {
                ComPtr<IAudioSessionControl> ctrl;
                if (FAILED(se->GetSession(j, &ctrl)) || !ctrl) continue;
                ComPtr<IAudioSessionControl2> c2;
                if (FAILED(ctrl.As(&c2)) || !c2) continue;
                DWORD pid = 0;
                if (FAILED(c2->GetProcessId(&pid)) || !pid) continue;
                if (ExeBaseOfPid(pid) == exeBase) {
                    ComPtr<ISimpleAudioVolume> sav;
                    if (SUCCEEDED(ctrl.As(&sav)) && sav) {
                        if (SUCCEEDED(sav->SetMute(mute ? TRUE : FALSE, nullptr))) any = true;
                    }
                }
            }
        }
    }
    return any;
}

bool GetAppCaptureMute(IMMDeviceEnumerator* en, const std::wstring& exeBase, bool& outMuted) {
    outMuted = false;
    if (!en || exeBase.empty()) return false;
    bool found = false;
    ComPtr<IMMDeviceCollection> caps;
    if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)) && caps) {
        UINT cnt = 0;
        caps->GetCount(&cnt);
        for (UINT i = 0; i < cnt; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(caps->Item(i, &dev)) || !dev) continue;
            ComPtr<IAudioSessionManager2> mgr;
            if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) continue;
            ComPtr<IAudioSessionEnumerator> se;
            if (FAILED(mgr->GetSessionEnumerator(&se)) || !se) continue;
            int nSess = 0;
            se->GetCount(&nSess);
            for (int j = 0; j < nSess; ++j) {
                ComPtr<IAudioSessionControl> ctrl;
                if (FAILED(se->GetSession(j, &ctrl)) || !ctrl) continue;
                ComPtr<IAudioSessionControl2> c2;
                if (FAILED(ctrl.As(&c2)) || !c2) continue;
                DWORD pid = 0;
                if (FAILED(c2->GetProcessId(&pid)) || !pid) continue;
                if (ExeBaseOfPid(pid) == exeBase) {
                    AudioSessionState st = AudioSessionStateInactive;
                    if (FAILED(ctrl->GetState(&st)) || st != AudioSessionStateActive) continue;
                    ComPtr<ISimpleAudioVolume> sav;
                    if (SUCCEEDED(ctrl.As(&sav)) && sav) {
                        BOOL m = FALSE;
                        if (SUCCEEDED(sav->GetMute(&m))) {
                            found = true;
                            if (m) outMuted = true;
                        }
                    }
                }
            }
        }
    }
    return found;
}

void WakeDiscordAccessibility(HWND hw) {
    if (!hw) return;
    DWORD_PTR res = 0;
    SendMessageTimeoutW(hw, WM_GETOBJECT, 0, OBJID_CLIENT, SMTO_ABORTIFHUNG, 45, &res);
    EnumChildWindows(hw, [](HWND ch, LPARAM) -> BOOL {
        wchar_t cls[64]{};
        GetClassNameW(ch, cls, 64);
        if (wcsstr(cls, L"Chrome") || wcsstr(cls, L"Intermediate")) {
            DWORD_PTR r2 = 0;
            SendMessageTimeoutW(ch, WM_GETOBJECT, 0, OBJID_CLIENT, SMTO_ABORTIFHUNG, 35, &r2);
        }
        return TRUE;
    }, 0);
}

bool InvokeUiaElement(IUIAutomationElement* el) {
    if (!el) return false;
    ComPtr<IUIAutomationTogglePattern> tog;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, __uuidof(IUIAutomationTogglePattern),
                                          reinterpret_cast<void**>(tog.GetAddressOf()))) && tog) {
        if (SUCCEEDED(tog->Toggle())) return true;
    }
    ComPtr<IUIAutomationInvokePattern> inv;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern),
                                          reinterpret_cast<void**>(inv.GetAddressOf()))) && inv) {
        if (SUCCEEDED(inv->Invoke())) return true;
    }
    ComPtr<IUIAutomationLegacyIAccessiblePattern> leg;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, __uuidof(IUIAutomationLegacyIAccessiblePattern),
                                          reinterpret_cast<void**>(leg.GetAddressOf()))) && leg) {
        if (SUCCEEDED(leg->DoDefaultAction())) return true;
    }
    return false;
}

bool IsDiscordMicMuteButtonLabel(const std::wstring& low, bool& outKnownMuted, bool& outIsMuted, int* outScore = nullptr) {
    outKnownMuted = false;
    outIsMuted = false;
    if (outScore) *outScore = 0;
    if (low.empty()) return false;

    static constexpr const wchar_t* kAlwaysReject[] = {
        L"наушник", L"deafen", L"настройк", L"setting", L"громк",
        L"устройств", L"сервер", L"server", L"участник", L"параметр", L"опци",
        L"выбор", L"меню", L"профил", L"чувств", L"option", L"menu",
        L"dropdown", L"select", L"more", L"раци", L"push to talk", L"soundboard"
    };
    for (const wchar_t* bad : kAlwaysReject) {
        if (low.find(bad) != std::wstring::npos) return false;
    }

    const bool hasMicRu = (low.find(L"микрофон") != std::wstring::npos) ||
                          (low.find(L"микр.") != std::wstring::npos);
    // Reject deafen/output sound strings ("Откл. звук" etc.) unless they explicitly mention microphone or заглушить
    if (low.find(L"звук") != std::wstring::npos && !hasMicRu && low.find(L"заглуш") == std::wstring::npos) {
        return false;
    }
    if (low.find(L"ввод") != std::wstring::npos && low.find(L"заглуш") == std::wstring::npos) {
        return false;
    }

    const bool hasUnmuteRu = (low.find(L"разглуш") != std::wstring::npos) ||
                             (low.find(L"снять заглуш") != std::wstring::npos) ||
                             (low.find(L"убрать заглуш") != std::wstring::npos) ||
                             (low.find(L"заглушён") != std::wstring::npos) ||
                             (low.find(L"заглушен") != std::wstring::npos) ||
                             (hasMicRu && (low.find(L"вкл") != std::wstring::npos));
    const bool hasMuteRu = (!hasUnmuteRu && (low == L"заглушить" || low.rfind(L"заглушить ", 0) == 0 ||
                            low.rfind(L"заглушить,", 0) == 0 || low.rfind(L"заглушить(", 0) == 0 ||
                            low.find(L"заглушить микрофон") != std::wstring::npos)) ||
                           (hasMicRu && (low.find(L"откл") != std::wstring::npos || low.find(L"выкл") != std::wstring::npos));
    const bool isUnmuteEn = (low.find(L"unmute") != std::wstring::npos);
    const bool isMuteEn = (!isUnmuteEn && (low == L"mute" || low.rfind(L"mute ", 0) == 0 ||
                           low.rfind(L"mute,", 0) == 0 || low.rfind(L"mute(", 0) == 0 ||
                           low.find(L"mute microphone") != std::wstring::npos));

    if (hasUnmuteRu || isUnmuteEn) {
        outKnownMuted = true;
        outIsMuted = true;
        if (outScore) *outScore = 100;
        return true;
    }
    if (hasMuteRu || isMuteEn) {
        outKnownMuted = true;
        outIsMuted = false;
        if (outScore) *outScore = 100;
        return true;
    }
    if (low == L"микрофон" || low == L"microphone") {
        if (outScore) *outScore = 20;
        return true;
    }
    return false;
}

bool ElementHasExpandCollapse(IUIAutomationElement* el) {
    if (!el) return false;
    ComPtr<IUIAutomationExpandCollapsePattern> ec;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, __uuidof(IUIAutomationExpandCollapsePattern),
                                          reinterpret_cast<void**>(ec.GetAddressOf()))) && ec) {
        return true;
    }
    ComPtr<IUIAutomationLegacyIAccessiblePattern> leg;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, __uuidof(IUIAutomationLegacyIAccessiblePattern),
                                          reinterpret_cast<void**>(leg.GetAddressOf()))) && leg) {
        DWORD st = 0;
        if (SUCCEEDED(leg->get_CurrentState(&st)) && ((st & 0x40000000U /*STATE_SYSTEM_HASPOPUP*/) != 0)) {
            return true;
        }
    }
    return false;
}

bool IsDiscordMicDropdownChevron(const std::wstring& low, IUIAutomationElement* el) {
    if (low.find(L"наушник") != std::wstring::npos || low.find(L"deafen") != std::wstring::npos) return false;
    const bool hasMic = (low.find(L"микрофон") != std::wstring::npos) ||
                        (low.find(L"ввод") != std::wstring::npos) ||
                        (low.find(L"input") != std::wstring::npos) ||
                        (low.find(L"mic") != std::wstring::npos);
    if (!hasMic) return false;
    const bool isDrop = ElementHasExpandCollapse(el) ||
                        (low.find(L"параметр") != std::wstring::npos) ||
                        (low.find(L"опци") != std::wstring::npos) ||
                        (low.find(L"настройк") != std::wstring::npos) ||
                        (low.find(L"выбор") != std::wstring::npos) ||
                        (low.find(L"устройств") != std::wstring::npos) ||
                        (low.find(L"option") != std::wstring::npos) ||
                        (low.find(L"setting") != std::wstring::npos) ||
                        (low.find(L"device") != std::wstring::npos);
    return isDrop;
}

ComPtr<IUIAutomationElement> FindLeftSiblingOfChevron(IUIAutomation* uia, IUIAutomationElement* chevron) {
    if (!uia || !chevron) return {};
    RECT chevRc{};
    if (FAILED(chevron->get_CurrentBoundingRectangle(&chevRc)) || chevRc.right <= chevRc.left) return {};
    int chevCy = (chevRc.top + chevRc.bottom) / 2;

    ComPtr<IUIAutomationTreeWalker> walker;
    if (FAILED(uia->get_RawViewWalker(&walker)) || !walker) return {};
    ComPtr<IUIAutomationElement> cur = chevron;
    for (int hop = 0; hop < 3; ++hop) {
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(cur.Get(), &parent)) || !parent) break;
        ComPtr<IUIAutomationCondition> trueCond;
        uia->CreateTrueCondition(&trueCond);
        ComPtr<IUIAutomationElementArray> kids;
        if (trueCond && SUCCEEDED(parent->FindAll(TreeScope_Descendants, trueCond.Get(), &kids)) && kids) {
            int klen = 0;
            kids->get_Length(&klen);
            ComPtr<IUIAutomationElement> best;
            int bestRight = -1000000;
            for (int k = 0; k < klen && k < 24; ++k) {
                ComPtr<IUIAutomationElement> kid;
                if (FAILED(kids->GetElement(k, &kid)) || !kid) continue;
                RECT krc{};
                if (FAILED(kid->get_CurrentBoundingRectangle(&krc)) || krc.right <= krc.left || krc.bottom <= krc.top) continue;
                int kw = krc.right - krc.left;
                if (kw < 14 || kw > 68) continue;
                int kcy = (krc.top + krc.bottom) / 2;
                if (std::abs(kcy - chevCy) > 14) continue;
                if (krc.right <= chevRc.left + 6 && krc.left >= chevRc.left - 76 && krc.right > bestRight) {
                    ComPtr<IUIAutomationInvokePattern> inv;
                    ComPtr<IUIAutomationTogglePattern> tog;
                    ComPtr<IUIAutomationLegacyIAccessiblePattern> leg;
                    bool clickable =
                        (SUCCEEDED(kid->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&inv))) && inv) ||
                        (SUCCEEDED(kid->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(&tog))) && tog) ||
                        (SUCCEEDED(kid->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_PPV_ARGS(&leg))) && leg);
                    if (clickable) {
                        bestRight = krc.right;
                        best = kid;
                    }
                }
            }
            if (best) return best;
        }
        cur = parent;
    }
    return {};
}

ComPtr<IUIAutomationCondition> BuildClickableUiaCondition(IUIAutomation* uia) {
    static constexpr CONTROLTYPEID kTypes[4] = {
        UIA_ButtonControlTypeId,
        UIA_CheckBoxControlTypeId,
        UIA_SplitButtonControlTypeId,
        UIA_MenuItemControlTypeId
    };
    ComPtr<IUIAutomationCondition> acc;
    for (CONTROLTYPEID ct : kTypes) {
        VARIANT v{}; v.vt = VT_I4; v.lVal = ct;
        ComPtr<IUIAutomationCondition> c;
        if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &c)) && c) {
            if (!acc) acc = c;
            else {
                ComPtr<IUIAutomationCondition> next;
                if (SUCCEEDED(uia->CreateOrCondition(acc.Get(), c.Get(), &next)) && next) acc = next;
            }
        }
    }
    return acc;
}

void QueryDiscordUiaLiveInfo(const std::wstring& exeBase, const std::wstring& myName,
                             std::wstring& outSpeaker, bool& outFoundMute, bool& outUiaMuted) {
    outSpeaker.clear();
    outFoundMute = false;
    outUiaMuted = false;
    if (exeBase.rfind(L"discord", 0) != 0) return;

    auto hwnds = FindAppWindows(exeBase, false);
    if (hwnds.empty()) return;

    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                __uuidof(IUIAutomation), reinterpret_cast<void**>(uia.GetAddressOf()))) || !uia) return;

    ComPtr<IUIAutomationCondition> clickableCond = BuildClickableUiaCondition(uia.Get());
    VARIANT vLst{}; vLst.vt = VT_I4; vLst.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> cLst, cond;
    uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vLst, &cLst);
    if (clickableCond && cLst) uia->CreateOrCondition(clickableCond.Get(), cLst.Get(), &cond);
    if (!cond) cond = clickableCond;
    if (!cond) return;

    for (HWND hw : hwnds) {
        WakeDiscordAccessibility(hw);
        ComPtr<IUIAutomationElement> root;
        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(uia->ElementFromHandle(hw, &root)) || !root) continue;
        if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) || !arr) continue;
        int len = 0;
        arr->get_Length(&len);
        if (len <= 0) continue;

        int bestScore = -1;
        ComPtr<IUIAutomationElement> chevEl;
        for (int i = 0; i < len && i < 3000; ++i) {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(arr->GetElement(i, &el)) || !el) continue;
            BSTR nm = nullptr;
            if (FAILED(el->get_CurrentName(&nm)) || !nm) continue;
            std::wstring s(nm);
            SysFreeString(nm);
            if (s.empty()) continue;
            std::wstring low = LowerStr(s);

            if (!chevEl && IsDiscordMicDropdownChevron(low, el.Get())) chevEl = el;

            bool knownMuted = false, labelMuted = false;
            int sc = 0;
            if (IsDiscordMicMuteButtonLabel(low, knownMuted, labelMuted, &sc) &&
                (sc >= 100 || !ElementHasExpandCollapse(el.Get()))) {
                RECT rc{};
                if (SUCCEEDED(el->get_CurrentBoundingRectangle(&rc)) && (rc.right - rc.left) >= 16 && (rc.right - rc.left) <= 64) {
                    sc += 20;
                }
                if (sc > bestScore) {
                    bestScore = sc;
                    outFoundMute = true;
                    if (knownMuted) {
                        outUiaMuted = labelMuted;
                    } else {
                        ComPtr<IUIAutomationTogglePattern> tog;
                        ToggleState ts = ToggleState_Off;
                        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, __uuidof(IUIAutomationTogglePattern),
                                                              reinterpret_cast<void**>(tog.GetAddressOf()))) && tog &&
                            SUCCEEDED(tog->get_CurrentToggleState(&ts))) {
                            outUiaMuted = (ts == ToggleState_On);
                        }
                    }
                }
            }

            if (outSpeaker.empty()) {
                static constexpr const wchar_t* kSpeakMarks[] = {
                    L", говорит", L" (говорит)", L" говорит",
                    L", speaking", L" (speaking)", L" speaking"
                };
                for (const wchar_t* mk : kSpeakMarks) {
                    size_t pos = low.find(mk);
                    if (pos != std::wstring::npos && pos > 0) {
                        std::wstring cand = s.substr(0, pos);
                        if (!cand.empty() && cand.size() < 48 &&
                            (myName.empty() || _wcsicmp(cand.c_str(), myName.c_str()) != 0)) {
                            outSpeaker = std::move(cand);
                            break;
                        }
                    }
                }
            }
        }
        if (bestScore < 100 && chevEl) {
            if (auto sib = FindLeftSiblingOfChevron(uia.Get(), chevEl.Get())) {
                ComPtr<IUIAutomationTogglePattern> tog;
                ToggleState ts = ToggleState_Off;
                if (SUCCEEDED(sib->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(&tog))) && tog &&
                    SUCCEEDED(tog->get_CurrentToggleState(&ts))) {
                    outFoundMute = true;
                    outUiaMuted = (ts == ToggleState_On);
                }
            }
        }
        if (outFoundMute || !outSpeaker.empty()) break;
    }
}

void ToggleCallMuteThread(std::wstring exeBase, bool nextMuted) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Apply real capture mute immediately (both Windows capture endpoints and app capture session).
    // Never unhide or restore hidden/minimized Discord windows (prevents black Electron popup flash).
    TrySetWindowsMicMute(nextMuted);
    TrySetAppCaptureMute(exeBase, nextMuted);

    bool verifiedDiscordUiTransition = false;
    std::wstring dummySpk;
    bool beforeOk = false, beforeMuted = false;
    QueryDiscordUiaLiveInfo(exeBase, L"", dummySpk, beforeOk, beforeMuted);

    // Only attempt Discord UIA click if Discord already has a visible non-minimized window
    // and its UI mute state actually needs to transition to nextMuted.
    if (beforeOk && beforeMuted != nextMuted) {
        ComPtr<IUIAutomation> uia;
        if (SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                       __uuidof(IUIAutomation), reinterpret_cast<void**>(uia.GetAddressOf()))) && uia) {
            ComPtr<IUIAutomationCondition> cond = BuildClickableUiaCondition(uia.Get());

            for (HWND hw : FindAppWindows(exeBase, false)) {
                if (!IsWindowVisible(hw) || IsIconic(hw)) continue;

                bool clickedAny = false;
                ComPtr<IUIAutomationElement> root;
                ComPtr<IUIAutomationElementArray> arr;
                ComPtr<IUIAutomationElement> bestEl;
                ComPtr<IUIAutomationElement> chevEl;
                int bestScore = -1;
                int len = 0;
                if (cond && SUCCEEDED(uia->ElementFromHandle(hw, &root)) && root &&
                    SUCCEEDED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) && arr) {
                    arr->get_Length(&len);
                    for (int i = 0; i < len && i < 3000; ++i) {
                        ComPtr<IUIAutomationElement> el;
                        if (FAILED(arr->GetElement(i, &el)) || !el) continue;
                        RECT rc{};
                        if (FAILED(el->get_CurrentBoundingRectangle(&rc)) || rc.right <= rc.left || rc.bottom <= rc.top) continue;
                        BOOL offscreen = FALSE;
                        if (SUCCEEDED(el->get_CurrentIsOffscreen(&offscreen)) && offscreen) continue;
                        BSTR nm = nullptr;
                        if (FAILED(el->get_CurrentName(&nm)) || !nm) continue;
                        std::wstring low = LowerStr(nm);
                        SysFreeString(nm);
                        if (!chevEl && IsDiscordMicDropdownChevron(low, el.Get())) chevEl = el;
                        bool knownMuted = false, labelMuted = false;
                        int sc = 0;
                        if (IsDiscordMicMuteButtonLabel(low, knownMuted, labelMuted, &sc) &&
                            (sc >= 100 || !ElementHasExpandCollapse(el.Get()))) {
                            if ((rc.right - rc.left) >= 16 && (rc.right - rc.left) <= 64) sc += 20;
                            if (sc > bestScore) {
                                bestScore = sc;
                                bestEl = el;
                            }
                        }
                    }
                    if (chevEl && bestScore < 120) {
                        if (auto sib = FindLeftSiblingOfChevron(uia.Get(), chevEl.Get())) {
                            bestEl = sib;
                        }
                    }
                    if (bestEl && InvokeUiaElement(bestEl.Get())) {
                        clickedAny = true;
                        Sleep(160);
                        std::wstring spk2;
                        bool afterOk = false, afterMuted = false;
                        QueryDiscordUiaLiveInfo(exeBase, L"", spk2, afterOk, afterMuted);
                        if (afterOk && afterMuted == nextMuted && afterMuted != beforeMuted) {
                            verifiedDiscordUiTransition = true;
                        }
                    }
                }
                if (clickedAny) break;
            }
        }
    }

    // Clear OS/session capture mute ONLY when we verified Discord UI itself transitioned !nextMuted -> nextMuted,
    // or when explicitly unmuting (already cleared above). Otherwise keep OS/session capture mute active!
    if (nextMuted && verifiedDiscordUiTransition) {
        TrySetWindowsMicMute(false);
        TrySetAppCaptureMute(exeBase, false);
    }
    if (SUCCEEDED(hrCom)) CoUninitialize();
}

void HangupCallThread(std::wstring exeBase) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<IUIAutomation> uia;
        if (SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                       __uuidof(IUIAutomation), reinterpret_cast<void**>(uia.GetAddressOf()))) && uia) {
            static const wchar_t* kHangupLabels[] = {
                L"Отключиться", L"Disconnect", L"Покинуть звонок", L"Leave Call",
                L"Завершить звонок", L"End Call", L"End call", L"Положить трубку",
                L"Hang up", L"Выйти из конференции", L"Leave meeting", L"Покинуть", L"Leave"
            };
            VARIANT vBtn{}; vBtn.vt = VT_I4; vBtn.lVal = UIA_ButtonControlTypeId;
            VARIANT vChk{}; vChk.vt = VT_I4; vChk.lVal = UIA_CheckBoxControlTypeId;
            ComPtr<IUIAutomationCondition> cBtn, cChk, cond;
            uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, &cBtn);
            uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vChk, &cChk);
            if (cBtn && cChk) uia->CreateOrCondition(cBtn.Get(), cChk.Get(), &cond);
            if (!cond) cond = cBtn;

            for (HWND hw : FindAppWindows(exeBase, true)) {
                bool wasHidden = !IsWindowVisible(hw);
                bool wasMin = IsIconic(hw) != FALSE;
                if (wasHidden || wasMin) ShowWindow(hw, SW_SHOWNOACTIVATE);

                WakeDiscordAccessibility(hw);

                ComPtr<IUIAutomationElement> root;
                ComPtr<IUIAutomationElementArray> arr;
                bool pressed = false;
                if (cond && SUCCEEDED(uia->ElementFromHandle(hw, &root)) && root &&
                    SUCCEEDED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) && arr) {
                    int len = 0;
                    arr->get_Length(&len);
                    for (int i = 0; i < len && !pressed; ++i) {
                        ComPtr<IUIAutomationElement> el;
                        if (FAILED(arr->GetElement(i, &el)) || !el) continue;
                        BSTR nm = nullptr;
                        if (SUCCEEDED(el->get_CurrentName(&nm)) && nm) {
                            std::wstring low = LowerStr(nm);
                            SysFreeString(nm);
                            for (const wchar_t* lbl : kHangupLabels) {
                                std::wstring llow = LowerStr(lbl);
                                if (low == llow || (low.size() > llow.size() && low.rfind(llow, 0) == 0 &&
                                                    (low[llow.size()] == L' ' || low[llow.size()] == L'(' || low[llow.size()] == L','))) {
                                    pressed = InvokeUiaElement(el.Get());
                                    break;
                                }
                            }
                        }
                    }
                }
                if (wasHidden) ShowWindow(hw, SW_HIDE);
                else if (wasMin) ShowWindow(hw, SW_SHOWMINNOACTIVE);
                if (pressed) break;
            }
        }
    }
    if (SUCCEEDED(hrCom)) CoUninitialize();
}

// Background Sense Thread (Mic/Calls/Voice Levels + wpndatabase.db notifications)
void LogNotifDiag(const std::wstring& line) {
    static std::mutex s_logMtx;
    std::lock_guard<std::mutex> lock(s_logMtx);
    std::wstring path = AppDataDir() + L"\\notif_diag.log";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 24576) {
        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
    } else {
        SetFilePointer(h, 0, nullptr, FILE_END);
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t hdr[48]{};
    _snwprintf_s(hdr, _TRUNCATE, L"%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::wstring full = std::wstring(hdr) + line + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()), nullptr, 0, nullptr, nullptr);
    if (n > 0) {
        std::string u8(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()), u8.data(), n, nullptr, nullptr);
        DWORD wr = 0;
        WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &wr, nullptr);
    }
    CloseHandle(h);
}

struct NoteToast {
    std::wstring app;
    std::wstring title;
    std::wstring body;
    std::wstring link;
    std::wstring replyId;
    std::wstring copyText;
    uint32_t color = kColBlue;
};

struct PendingSettingToast {
    std::wstring label;
    std::wstring valueText;
    bool isSaved = false;
    bool pending = false;
};
std::mutex g_settingMtx;
PendingSettingToast g_settingToast;

struct TranslateToastResult {
    std::wstring src;
    std::wstring dst;
    bool isMath = false;
};

std::mutex g_trMtx;
TranslateToastResult g_trPending;
bool g_hasTrPending = false;

bool TryEvalSimpleMath(const std::wstring& exprRaw, std::wstring& outRes) {
    // Reject letters; allow digits, whitespace, + - * / ( ) . , ^
    std::string s;
    bool hasOp = false, hasDigit = false;
    for (wchar_t ch : exprRaw) {
        if (iswspace(ch)) continue;
        if (ch == L',') ch = L'.';
        if (ch == L'×') ch = L'*';
        if (ch == L'÷') ch = L'/';
        if (ch >= L'0' && ch <= L'9') { hasDigit = true; s.push_back(static_cast<char>(ch)); }
        else if (ch == L'+' || ch == L'-' || ch == L'*' || ch == L'/') { hasOp = true; s.push_back(static_cast<char>(ch)); }
        else if (ch == L'(' || ch == L')' || ch == L'.') { s.push_back(static_cast<char>(ch)); }
        else return false;
    }
    if (!hasOp || !hasDigit || s.size() > 64) return false;
    size_t pos = 0;
    bool ok = true;
    auto skip = [&]() { while (pos < s.size() && s[pos] == ' ') ++pos; };
    std::function<double()> parseExpr;
    std::function<double()> parseTerm;
    std::function<double()> parseFactor = [&]() -> double {
        skip();
        if (pos < s.size() && s[pos] == '(') {
            ++pos;
            double v = parseExpr();
            if (pos < s.size() && s[pos] == ')') ++pos; else ok = false;
            return v;
        }
        bool neg = false;
        if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) { neg = (s[pos] == '-'); ++pos; }
        size_t start = pos;
        while (pos < s.size() && ((s[pos] >= '0' && s[pos] <= '9') || s[pos] == '.')) ++pos;
        if (pos == start) { ok = false; return 0.0; }
        double v = strtod(s.substr(start, pos - start).c_str(), nullptr);
        return neg ? -v : v;
    };
    parseTerm = [&]() -> double {
        double v = parseFactor();
        while (ok && pos < s.size() && (s[pos] == '*' || s[pos] == '/')) {
            char op = s[pos++];
            double r = parseFactor();
            if (op == '*') v *= r;
            else if (std::abs(r) > 1e-12) v /= r;
            else { ok = false; return 0.0; }
        }
        return v;
    };
    parseExpr = [&]() -> double {
        double v = parseTerm();
        while (ok && pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
            char op = s[pos++];
            double r = parseTerm();
            v = (op == '+') ? (v + r) : (v - r);
        }
        return v;
    };
    double val = parseExpr();
    if (!ok || pos != s.size() || !std::isfinite(val)) return false;
    wchar_t buf[64]{};
    if (std::abs(val - std::round(val)) < 1e-7 && std::abs(val) < 1e14) {
        _snwprintf_s(buf, _TRUNCATE, L"%lld", static_cast<long long>(std::llround(val)));
    } else {
        _snwprintf_s(buf, _TRUNCATE, L"%.4f", val);
        std::wstring w = buf;
        while (!w.empty() && w.back() == L'0') w.pop_back();
        if (!w.empty() && w.back() == L'.') w.pop_back();
        outRes = w;
        return true;
    }
    outRes = buf;
    return true;
}

int MeasurePing1111Ms() {
    HANDLE hIcmp = IcmpCreateFile();
    if (hIcmp == INVALID_HANDLE_VALUE) return -1;
    char sendData[16] = "NexusFlowPing!";
    BYTE replyBuf[sizeof(ICMP_ECHO_REPLY) + 32]{};
    IPAddr dst = 0x01010101; // 1.1.1.1 in network byte order (symmetric)
    DWORD cnt = IcmpSendEcho(hIcmp, dst, sendData, sizeof(sendData), nullptr, replyBuf, sizeof(replyBuf), 350);
    int ms = -1;
    if (cnt > 0) {
        const auto* rep = reinterpret_cast<const ICMP_ECHO_REPLY*>(replyBuf);
        if (rep->Status == IP_SUCCESS) ms = static_cast<int>(rep->RoundTripTime);
    }
    IcmpCloseHandle(hIcmp);
    return ms;
}

DownloadInfo PollActiveDownloads(uint64_t& prevBytes, ULONGLONG& prevTimeMs, std::wstring& prevName) {
    DownloadInfo info;
    ULONGLONG nowMs = GetTickCount64();

    // 1. Check Steam active download via registry + appmanifest
    HKEY hSteamApps = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\Apps", 0, KEY_READ, &hSteamApps) == ERROR_SUCCESS) {
        wchar_t sub[64]{};
        DWORD idx = 0, subLen = 64;
        while (RegEnumKeyExW(hSteamApps, idx++, sub, &subLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            subLen = 64;
            HKEY hApp = nullptr;
            if (RegOpenKeyExW(hSteamApps, sub, 0, KEY_READ, &hApp) == ERROR_SUCCESS) {
                DWORD upd = 0, sz = sizeof(upd);
                if (RegQueryValueExW(hApp, L"Updating", nullptr, nullptr, reinterpret_cast<LPBYTE>(&upd), &sz) == ERROR_SUCCESS && upd != 0) {
                    wchar_t nm[128]{};
                    DWORD nsz = sizeof(nm);
                    RegQueryValueExW(hApp, L"Name", nullptr, nullptr, reinterpret_cast<LPBYTE>(nm), &nsz);
                    info.active = true;
                    info.label = nm[0] ? nm : (std::wstring(L"Steam #") + sub);
                    // Try default SteamPath manifest for exact progress
                    HKEY hSt = nullptr;
                    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &hSt) == ERROR_SUCCESS) {
                        wchar_t sp[MAX_PATH]{}; DWORD ssz = sizeof(sp);
                        if (RegQueryValueExW(hSt, L"SteamPath", nullptr, nullptr, reinterpret_cast<LPBYTE>(sp), &ssz) == ERROR_SUCCESS) {
                            std::wstring mf = std::wstring(sp) + L"\\steamapps\\appmanifest_" + sub + L".acf";
                            HANDLE hf = CreateFileW(mf.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                            if (hf != INVALID_HANDLE_VALUE) {
                                char fbuf[4096]{}; DWORD rd = 0;
                                if (ReadFile(hf, fbuf, sizeof(fbuf) - 1, &rd, nullptr) && rd > 0) {
                                    std::string acf(fbuf, rd);
                                    auto readNum = [&](const char* k) -> double {
                                        size_t p = acf.find(k);
                                        if (p == std::string::npos) return 0.0;
                                        p = acf.find('"', p + strlen(k));
                                        if (p == std::string::npos) return 0.0;
                                        size_t q1 = acf.find('"', p + 1);
                                        if (q1 == std::string::npos) return 0.0;
                                        return strtod(acf.substr(p + 1, q1 - p - 1).c_str(), nullptr);
                                    };
                                    double dl = readNum("\"BytesDownloaded\"");
                                    double tot = readNum("\"BytesToDownload\"");
                                    if (tot > 1024.0 && dl >= 0.0) {
                                        info.hasPct = true;
                                        info.pct = static_cast<float>(std::clamp(dl / tot, 0.0, 1.0));
                                    }
                                }
                                CloseHandle(hf);
                            }
                        }
                        RegCloseKey(hSt);
                    }
                    RegCloseKey(hApp);
                    break;
                }
                RegCloseKey(hApp);
            }
        }
        RegCloseKey(hSteamApps);
    }
    if (info.active) return info;

    // 2. Check browser partial downloads in %USERPROFILE%\Downloads
    wchar_t prof[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) {
        std::wstring dlDir = std::wstring(prof) + L"\\Downloads\\*";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(dlDir.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            FILETIME nowFt{};
            GetSystemTimeAsFileTime(&nowFt);
            ULARGE_INTEGER nowUi{ {nowFt.dwLowDateTime, nowFt.dwHighDateTime} };
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring fn = fd.cFileName;
                std::wstring low = LowerStr(fn);
                bool isPart = (low.size() > 11 && low.rfind(L".crdownload") == low.size() - 11) ||
                              (low.size() > 5 && low.rfind(L".part") == low.size() - 5) ||
                              (low.size() > 11 && low.rfind(L".opdownload") == low.size() - 11);
                if (!isPart) continue;
                ULARGE_INTEGER wrUi{ {fd.ftLastWriteTime.dwLowDateTime, fd.ftLastWriteTime.dwHighDateTime} };
                if (nowUi.QuadPart >= wrUi.QuadPart && (nowUi.QuadPart - wrUi.QuadPart) <= 70000000ULL) { // 7 sec
                    uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    info.active = true;
                    size_t dot = fn.rfind(L'.');
                    info.label = (dot != std::wstring::npos && dot > 0) ? fn.substr(0, dot) : fn;
                    if (prevName == fn && nowMs > prevTimeMs && sz >= prevBytes) {
                        double dt = static_cast<double>(nowMs - prevTimeMs) / 1000.0;
                        info.mbPerSec = static_cast<double>(sz - prevBytes) / (1024.0 * 1024.0 * std::max(0.2, dt));
                    }
                    prevName = fn;
                    prevBytes = sz;
                    prevTimeMs = nowMs;
                    break;
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }
    return info;
}

void RunTranslateOrMathAsync(std::wstring text) {
    text = TrimWs(text);
    if (text.empty()) return;
    if (text.size() > 400) text.resize(400);

    std::wstring mathRes;
    if (TryEvalSimpleMath(text, mathRes)) {
        {
            std::lock_guard<std::mutex> lock(g_trMtx);
            g_trPending = TranslateToastResult{text, mathRes, true};
            g_hasTrPending = true;
        }
        if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_TR, 0, 0);
        return;
    }

    std::thread([text]() {
        bool hasCyr = false;
        for (wchar_t c : text) {
            if ((c >= 0x0400 && c <= 0x04FF) || c == 0x0401 || c == 0x0451) { hasCyr = true; break; }
        }
        const wchar_t* tl = hasCyr ? L"en" : L"ru";
        std::wstring q = L"/translate_a/single?client=gtx&sl=auto&tl=" + std::wstring(tl) + L"&dt=t&q=" + LyricsUrlEncode(text);
        std::string body;
        std::wstring translated;
        if (LyricsHttpGet(L"translate.googleapis.com", q, body)) {
            try {
                auto arr = winrt::Windows::Data::Json::JsonArray::Parse(LyricsUtf8ToW(body));
                if (arr.Size() > 0 && arr.GetAt(0).ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
                    auto segs = arr.GetAt(0).GetArray();
                    for (uint32_t i = 0; i < segs.Size(); ++i) {
                        if (segs.GetAt(i).ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
                            auto part = segs.GetAt(i).GetArray();
                            if (part.Size() > 0 && part.GetAt(0).ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
                                translated += part.GetAt(0).GetString().c_str();
                            }
                        }
                    }
                }
            } catch (...) {}
        }
        if (translated.empty()) translated = L"Не удалось перевести";
        {
            std::lock_guard<std::mutex> lock(g_trMtx);
            g_trPending = TranslateToastResult{text, translated, false};
            g_hasTrPending = true;
        }
        if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_TR, 0, 0);
    }).detach();
}

struct WinSqliteNotes {
    using sqlite3_ptr = void*;
    using stmt_ptr = void*;
    using fn_open = int(__stdcall*)(const char*, sqlite3_ptr*, int, const char*);
    using fn_busy_timeout = int(__stdcall*)(sqlite3_ptr, int);
    using fn_prepare = int(__stdcall*)(sqlite3_ptr, const char*, int, stmt_ptr*, const char**);
    using fn_bind64 = int(__stdcall*)(stmt_ptr, int, int64_t);
    using fn_step = int(__stdcall*)(stmt_ptr);
    using fn_int64 = int64_t(__stdcall*)(stmt_ptr, int);
    using fn_blob = const void*(__stdcall*)(stmt_ptr, int);
    using fn_bytes = int(__stdcall*)(stmt_ptr, int);
    using fn_finalize = int(__stdcall*)(stmt_ptr);
    using fn_close = int(__stdcall*)(sqlite3_ptr);

    HMODULE mod = nullptr;
    fn_open open = nullptr; fn_busy_timeout busyTimeout = nullptr;
    fn_prepare prepare = nullptr; fn_bind64 bind64 = nullptr;
    fn_step step = nullptr; fn_int64 colInt64 = nullptr; fn_blob colBlob = nullptr;
    fn_bytes colBytes = nullptr; fn_finalize finalize = nullptr; fn_close close = nullptr;
    int64_t lastId = -1;
    bool initLogged = false;
    std::string dbPathUtf8;

    void Init() {
        if (!mod) mod = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return;
        open = reinterpret_cast<fn_open>(GetProcAddress(mod, "sqlite3_open_v2"));
        busyTimeout = reinterpret_cast<fn_busy_timeout>(GetProcAddress(mod, "sqlite3_busy_timeout"));
        prepare = reinterpret_cast<fn_prepare>(GetProcAddress(mod, "sqlite3_prepare_v2"));
        bind64 = reinterpret_cast<fn_bind64>(GetProcAddress(mod, "sqlite3_bind_int64"));
        step = reinterpret_cast<fn_step>(GetProcAddress(mod, "sqlite3_step"));
        colInt64 = reinterpret_cast<fn_int64>(GetProcAddress(mod, "sqlite3_column_int64"));
        colBlob = reinterpret_cast<fn_blob>(GetProcAddress(mod, "sqlite3_column_blob"));
        colBytes = reinterpret_cast<fn_bytes>(GetProcAddress(mod, "sqlite3_column_bytes"));
        finalize = reinterpret_cast<fn_finalize>(GetProcAddress(mod, "sqlite3_finalize"));
        close = reinterpret_cast<fn_close>(GetProcAddress(mod, "sqlite3_close_v2"));
        if (!close) close = reinterpret_cast<fn_close>(GetProcAddress(mod, "sqlite3_close"));

        if (dbPathUtf8.empty()) {
            wchar_t localApp[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH)) {
                std::wstring p = std::wstring(localApp) + L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
                int n = WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (n > 1) {
                    dbPathUtf8.resize(n - 1);
                    WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, &dbPathUtf8[0], n, nullptr, nullptr);
                }
            }
        }
        if (!initLogged && open && !dbPathUtf8.empty()) {
            initLogged = true;
            LogNotifDiag(L"[WPN] Init OK path=" + Utf8ToW(dbPathUtf8.c_str(), static_cast<int>(dbPathUtf8.size())));
        }
    }

    static std::wstring Utf8ToW(const char* p, int len) {
        if (!p || len <= 0) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, p, len, nullptr, 0);
        if (n <= 0) return {};
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, p, len, &w[0], n);
        return w;
    }

    static std::wstring DecodeXmlText(std::wstring s) {
        auto rep = [&](const wchar_t* from, const wchar_t* to) {
            size_t fl = wcslen(from), tl = wcslen(to), pos = 0;
            while ((pos = s.find(from, pos)) != std::wstring::npos) { s.replace(pos, fl, to); pos += tl; }
        };
        rep(L"&amp;", L"&"); rep(L"&lt;", L"<"); rep(L"&gt;", L">"); rep(L"&quot;", L"\""); rep(L"&apos;", L"'");
        size_t pos = 0;
        while ((pos = s.find(L"&#", pos)) != std::wstring::npos) {
            size_t semi = s.find(L';', pos + 2);
            if (semi == std::wstring::npos || (semi - pos) > 10) { ++pos; continue; }
            std::wstring num = s.substr(pos + 2, semi - (pos + 2));
            wchar_t* endP = nullptr;
            unsigned long cp = 0;
            if (!num.empty() && (num[0] == L'x' || num[0] == L'X')) {
                cp = wcstoul(num.c_str() + 1, &endP, 16);
            } else {
                cp = wcstoul(num.c_str(), &endP, 10);
            }
            if (endP && *endP == L'\0' && cp > 0 && cp < 0x10000UL) {
                wchar_t ch[2]{static_cast<wchar_t>(cp), 0};
                s.replace(pos, (semi - pos) + 1, ch);
                ++pos;
            } else {
                pos = semi + 1;
            }
        }
        return s;
    }

    std::vector<NoteToast> Poll() {
        std::vector<NoteToast> out;
        if (!mod || !open || !prepare || !bind64 || !step || !colInt64 || !colBlob || !colBytes ||
            !finalize || !close || dbPathUtf8.empty()) {
            Init();
            if (!mod || !open || !prepare || !bind64 || !step || !colInt64 || !colBlob || !colBytes ||
                !finalize || !close || dbPathUtf8.empty()) return out;
        }
        sqlite3_ptr db = nullptr;
        if (open(dbPathUtf8.c_str(), &db, 1, nullptr) != 0 || !db) return out;
        if (busyTimeout) busyTimeout(db, 150);

        if (lastId < 0) {
            stmt_ptr st = nullptr;
            if (prepare(db, "SELECT COALESCE(MAX(Id), 0) FROM Notification", -1, &st, nullptr) == 0 && st) {
                if (step(st) == 100) {
                    lastId = colInt64(st, 0);
                    LogNotifDiag(L"[WPN] Baseline lastId=" + std::to_wstring(lastId));
                }
                finalize(st);
            }
            close(db);
            return out;
        }

        const char* q =
            "SELECT n.Id, COALESCE(h.PrimaryId, ''), n.Payload FROM Notification n "
            "LEFT JOIN NotificationHandler h ON h.RecordId = n.HandlerId "
            "WHERE n.Id > ? AND (n.Type IS NULL OR LOWER(n.Type) LIKE 'toast%') ORDER BY n.Id";
        stmt_ptr st = nullptr;
        if (prepare(db, q, -1, &st, nullptr) == 0 && st) {
            bind64(st, 1, lastId);
            while (step(st) == 100) {
                int64_t nid = colInt64(st, 0);
                if (nid > lastId) lastId = nid;
                const void* pHid = colBlob(st, 1);
                int hidLen = colBytes(st, 1);
                std::wstring hid = Utf8ToW(static_cast<const char*>(pHid), hidLen);
                std::wstring low = LowerStr(hid);
                if (low.find(L"nexusflow") != std::wstring::npos ||
                    low.find(L"immersivecontrolpanel") != std::wstring::npos ||
                    low.find(L"securityandmaintenance") != std::wstring::npos) continue;

                const void* pPay = colBlob(st, 2);
                int payLen = colBytes(st, 2);
                std::wstring xml = Utf8ToW(static_cast<const char*>(pPay), payLen);
                std::vector<std::wstring> texts;
                size_t pos = 0;
                while ((pos = xml.find(L"<text", pos)) != std::wstring::npos) {
                    size_t gt = xml.find(L'>', pos);
                    if (gt == std::wstring::npos) break;
                    if (gt > pos && xml[gt - 1] == L'/') { pos = gt + 1; continue; }
                    size_t endTag = xml.find(L"</text>", gt + 1);
                    if (endTag == std::wstring::npos) break;
                    std::wstring inner = xml.substr(gt + 1, endTag - (gt + 1));
                    if (inner.rfind(L"<![CDATA[", 0) == 0 && inner.size() >= 12) inner = inner.substr(9, inner.size() - 12);
                    inner = DecodeXmlText(inner);
                    while (!inner.empty() && (inner.back() == L' ' || inner.back() == L'\r' || inner.back() == L'\n')) inner.pop_back();
                    if (!inner.empty()) texts.push_back(inner);
                    pos = endTag + 7;
                    if (texts.size() >= 3) break;
                }
                if (texts.empty()) continue;

                NoteToast ti;
                struct AppDef { const wchar_t* pat; const wchar_t* name; uint32_t col; const wchar_t* uri; };
                static constexpr AppDef kApps[] = {
                    {L"discord", L"Discord", 0x5865F2, L"discord://"},
                    {L"telegram", L"Telegram", 0x2AABEE, L"tg://"},
                    {L"ayugram", L"AyuGram", 0x2AABEE, L"tg://"},
                    {L"whatsapp", L"WhatsApp", 0x25D366, L"whatsapp:"},
                    {L"viber", L"Viber", 0x7360F2, L"viber:"},
                    {L"teams", L"Teams", 0x6264A7, L"msteams:"},
                    {L"outlook", L"Outlook", 0x0F6CBD, L"outlookmail:"},
                    {L"steam", L"Steam", 0x66C0F4, L"steam://open/main"},
                    {L"spotify", L"Spotify", 0x1DB954, L"spotify:"},
                    {L"chrome", L"Chrome", 0x4285F4, L""},
                    {L"msedge", L"Edge", 0x0C59A4, L""},
                    {L"yandex", L"Яндекс", 0xFFCC00, L""},
                    {L"firefox", L"Firefox", 0xFF7139, L""},
                    {L"opera", L"Opera", 0xFF1B2D, L""},
                    {L"antigravity", L"Antigravity", 0x4285F4, L""},
                    {L"opencode", L"OpenCode", 0x38BDF8, L""},
                    {L"screensketch", L"Ножницы", 0x0A84FF, L""},
                    {L"nvidia", L"NVIDIA", 0x76B900, L""},
                    {L"explorer", L"Проводник", 0xF59E0B, L""},
                    {L"powershell", L"PowerShell", 0x3B82F6, L""},
                };
                bool matched = false;
                for (const auto& a : kApps) {
                    if (low.find(a.pat) != std::wstring::npos) {
                        ti.app = a.name; ti.color = a.col; ti.link = a.uri; matched = true; break;
                    }
                }
                if (!matched) { ti.app = L"Windows"; ti.color = 0x4A9EFF; }

                if (texts.size() >= 2 && _wcsicmp(texts[0].c_str(), ti.app.c_str()) == 0) {
                    ti.title = texts[1];
                    if (texts.size() >= 3) ti.body = texts[2];
                } else {
                    ti.title = texts[0];
                    if (texts.size() >= 2) {
                        ti.body = texts[1];
                        if (texts.size() >= 3) ti.body += L" · " + texts[2];
                    }
                }
                LogNotifDiag(L"[WPN] Queued id=" + std::to_wstring(nid) + L" app=" + ti.app + L" title=" + ti.title);
                out.push_back(std::move(ti));
            }
            finalize(st);
        }
        close(db);
        if (out.size() > 5) out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(out.size() - 5));
        return out;
    }

    void Cleanup() { if (mod) { FreeLibrary(mod); mod = nullptr; } }
};

std::mutex g_senseMtx;
PrivacyState g_senseState;
std::deque<NoteToast> g_senseNotes;
HANDLE g_senseThread = nullptr;
std::atomic<ULONGLONG> g_mutePendingUntilMs{0};
std::atomic<int> g_overrideMute{-1};

// ---------------------------------------------------------------------------
// Daily Notification Statistics & History (%APPDATA%\NexusFlow\notif_stats.dat)
// ---------------------------------------------------------------------------
struct StoredNotifStat {
    SYSTEMTIME st{};
    std::wstring dateIso;   // YYYY-MM-DD
    std::wstring timeHmS;   // HH:MM:SS
    std::wstring origin;    // L"Телефон" or L"ПК"
    std::wstring app;
    std::wstring sender;
    std::wstring body;
    uint32_t color = 0x38BDF8;
};

std::mutex g_notifStatMtx;
bool g_notifStatLoaded = false;
std::wstring g_notifStatDateIso;
std::vector<StoredNotifStat> g_notifStatLog;

std::wstring CurrentDateIsoLocal(SYSTEMTIME* outSt = nullptr) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    if (outSt) *outSt = st;
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

std::wstring NotifStatsFilePath() {
    return AppDataDir() + L"\\notif_stats.dat";
}

std::string EncodeNotifFieldU8(std::wstring s) {
    for (wchar_t& c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
    }
    if (s.size() > 360) {
        s.resize(357);
        s += L"...";
    }
    if (s.empty()) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), need, nullptr, nullptr);
    return out;
}

std::wstring DecodeNotifFieldU8(const std::string& u8) {
    if (u8.empty()) return {};
    int need = MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(need, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), out.data(), need);
    return out;
}

void EnsureNotifStatsLoadedLocked(const std::wstring& todayIso) {
    if (g_notifStatLoaded && g_notifStatDateIso == todayIso) return;
    g_notifStatLoaded = true;
    g_notifStatDateIso = todayIso;
    g_notifStatLog.clear();

    HANDLE hf = CreateFileW(NotifStatsFilePath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER fsz{};
    GetFileSizeEx(hf, &fsz);
    if (fsz.QuadPart > 0 && fsz.QuadPart < 2 * 1024 * 1024) {
        std::string raw(static_cast<size_t>(fsz.QuadPart), '\0');
        DWORD rd = 0;
        if (ReadFile(hf, raw.data(), static_cast<DWORD>(raw.size()), &rd, nullptr)) {
            raw.resize(rd);
            size_t pos = 0;
            while (pos < raw.size()) {
                size_t nl = raw.find('\n', pos);
                if (nl == std::string::npos) nl = raw.size();
                std::string line = raw.substr(pos, nl - pos);
                pos = nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                std::vector<std::string> cols;
                size_t c0 = 0;
                for (int k = 0; k < 6; ++k) {
                    size_t tb = line.find('\t', c0);
                    if (tb == std::string::npos) break;
                    cols.push_back(line.substr(c0, tb - c0));
                    c0 = tb + 1;
                }
                cols.push_back(c0 <= line.size() ? line.substr(c0) : "");
                if (cols.size() < 7) continue;
                std::wstring d = DecodeNotifFieldU8(cols[0]);
                if (d != todayIso) continue;
                StoredNotifStat e;
                e.dateIso = std::move(d);
                e.timeHmS = DecodeNotifFieldU8(cols[1]);
                if (e.timeHmS.size() >= 2) {
                    e.st.wHour = static_cast<WORD>(std::clamp(_wtoi(e.timeHmS.substr(0, 2).c_str()), 0, 23));
                }
                e.origin = DecodeNotifFieldU8(cols[2]);
                e.app = DecodeNotifFieldU8(cols[3]);
                e.sender = DecodeNotifFieldU8(cols[4]);
                e.body = DecodeNotifFieldU8(cols[5]);
                e.color = static_cast<uint32_t>(strtoul(cols[6].c_str(), nullptr, 16));
                if (e.color == 0) e.color = 0x38BDF8;
                g_notifStatLog.push_back(std::move(e));
            }
        }
    }
    CloseHandle(hf);
    if (g_notifStatLog.size() > 240) {
        g_notifStatLog.erase(g_notifStatLog.begin(),
                             g_notifStatLog.begin() + static_cast<ptrdiff_t>(g_notifStatLog.size() - 240));
    }
}

void SaveNotifStatsLocked() {
    std::string out;
    out.reserve(g_notifStatLog.size() * 140);
    for (const auto& e : g_notifStatLog) {
        char colHex[16]{};
        sprintf_s(colHex, "%06X", static_cast<unsigned>(e.color & 0xFFFFFFu));
        out += EncodeNotifFieldU8(e.dateIso) + "\t"
             + EncodeNotifFieldU8(e.timeHmS) + "\t"
             + EncodeNotifFieldU8(e.origin) + "\t"
             + EncodeNotifFieldU8(e.app) + "\t"
             + EncodeNotifFieldU8(e.sender) + "\t"
             + EncodeNotifFieldU8(e.body) + "\t"
             + colHex + "\n";
    }
    HANDLE hf = CreateFileW(NotifStatsFilePath().c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        if (!out.empty()) WriteFile(hf, out.data(), static_cast<DWORD>(out.size()), &wr, nullptr);
        CloseHandle(hf);
    }
}

void RecordNotifStat(const std::wstring& origin, const std::wstring& app,
                     const std::wstring& sender, const std::wstring& body, uint32_t color) {
    SYSTEMTIME st{};
    std::wstring dateIso = CurrentDateIsoLocal(&st);
    wchar_t tbuf[16]{};
    swprintf_s(tbuf, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);

    StoredNotifStat item;
    item.st = st;
    item.dateIso = dateIso;
    item.timeHmS = tbuf;
    item.origin = origin.empty() ? L"ПК" : origin;
    item.app = app.empty() ? item.origin : app;
    item.sender = sender.empty() ? item.app : sender;
    item.body = body;
    item.color = color ? color : 0x38BDF8;

    std::lock_guard<std::mutex> lock(g_notifStatMtx);
    EnsureNotifStatsLoadedLocked(dateIso);
    g_notifStatLog.push_back(std::move(item));
    if (g_notifStatLog.size() > 240) {
        g_notifStatLog.erase(g_notifStatLog.begin());
    }
    SaveNotifStatsLocked();
}

DWORD WINAPI SenseWorkerProc(LPVOID) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    WinSqliteNotes notes;
    notes.Init();

    static constexpr struct { const wchar_t* exe; const wchar_t* name; uint32_t col; const wchar_t* uri; } kCallApps[] = {
        {L"discord", L"Discord", 0x5865F2, L"discord://"},
        {L"discordptb", L"Discord", 0x5865F2, L"discordptb://"},
        {L"discordcanary", L"Discord", 0x5865F2, L"discordcanary://"},
        {L"telegram", L"Telegram", 0x2AABEE, L"tg://"},
        {L"ayugram", L"Telegram", 0x2AABEE, L"tg://"},
        {L"zoom", L"Zoom", 0x2D8CFF, L""},
        {L"ms-teams", L"Teams", 0x6264A7, L"msteams:"},
        {L"teams", L"Teams", 0x6264A7, L"msteams:"},
        {L"skype", L"Skype", 0x00AFF0, L"skype:"},
        {L"whatsapp", L"WhatsApp", 0x25D366, L"whatsapp:"},
        {L"viber", L"Viber", 0x7360F2, L"viber:"},
    };

    std::unordered_map<std::wstring, std::pair<double, double>> micSince; // exe -> (start, lastSeen)
    std::unordered_map<DWORD, std::wstring> pidNames;
    std::wstring cachedDiscordExe, cachedMyName, cachedSpeakerName;
    ULONGLONG lastMicPoll = 0, lastNotePoll = 0, lastNickPoll = 0, lastUiaPoll = 0;
    ULONGLONG lastDlPoll = 0, lastStatsPoll = 0, lastPingPoll = 0, prevDlTimeMs = 0;
    uint64_t prevDlBytes = 0;
    std::wstring prevDlName;
    int cachedPingMs = -1;
    bool cachedUiaMuted = false, hasCachedUiaMute = false;

    while (!g_stopping.load()) {
        ULONGLONG nowMs = GetTickCount64();
        double nowU = NowUnixSec();
        ComPtr<IMMDeviceEnumerator> en;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                         __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(en.GetAddressOf()));

        if ((nowMs - lastMicPoll) >= 900 && en) {
            lastMicPoll = nowMs;
            std::vector<std::wstring> activeExes;
            ComPtr<IMMDeviceCollection> caps;
            if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)) && caps) {
                UINT cnt = 0; caps->GetCount(&cnt);
                for (UINT i = 0; i < cnt; ++i) {
                    ComPtr<IMMDevice> micDev;
                    if (FAILED(caps->Item(i, &micDev)) || !micDev) continue;
                    ComPtr<IAudioSessionManager2> mgr;
                    if (FAILED(micDev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                                reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) continue;
                    ComPtr<IAudioSessionEnumerator> se;
                    if (FAILED(mgr->GetSessionEnumerator(&se)) || !se) continue;
                    int sc = 0; se->GetCount(&sc);
                    for (int j = 0; j < sc; ++j) {
                        ComPtr<IAudioSessionControl> ctrl;
                        if (FAILED(se->GetSession(j, &ctrl)) || !ctrl) continue;
                        AudioSessionState st = AudioSessionStateInactive;
                        if (FAILED(ctrl->GetState(&st)) || st != AudioSessionStateActive) continue;
                        ComPtr<IAudioSessionControl2> c2;
                        if (FAILED(ctrl.As(&c2)) || !c2) continue;
                        DWORD pid = 0; c2->GetProcessId(&pid);
                        if (!pid || pid == GetCurrentProcessId()) continue;
                        if (pidNames.size() > 400) pidNames.clear();
                        std::wstring& ex = pidNames[pid];
                        if (ex.empty()) ex = ExeBaseOfPid(pid);
                        if (!ex.empty() && std::find(activeExes.begin(), activeExes.end(), ex) == activeExes.end()) {
                            activeExes.push_back(ex);
                        }
                    }
                }
            }
            for (const auto& ex : activeExes) {
                auto it = micSince.find(ex);
                double st = (it != micSince.end()) ? it->second.first : nowU;
                micSince[ex] = {st, nowU};
            }
            for (auto it = micSince.begin(); it != micSince.end();) {
                if ((nowU - it->second.second) > 4.0) it = micSince.erase(it);
                else ++it;
            }

            std::vector<std::wstring> niceMics;
            CallInfo nextCall;
            for (const auto& [ex, times] : micSince) {
                bool isCall = false;
                for (const auto& ca : kCallApps) {
                    if (ex == ca.exe) {
                        isCall = true;
                        niceMics.push_back(ca.name);
                        if (!nextCall.active) {
                            nextCall.active = true;
                            nextCall.appName = ca.name;
                            nextCall.exeBase = ex;
                            nextCall.accent = ca.col;
                            nextCall.launchUri = ca.uri;
                            nextCall.sinceUnix = times.first;
                        }
                        break;
                    }
                }
                if (!isCall) {
                    std::wstring disp = ex;
                    if (!disp.empty()) disp[0] = static_cast<wchar_t>(towupper(disp[0]));
                    if (std::find(niceMics.begin(), niceMics.end(), disp) == niceMics.end()) niceMics.push_back(disp);
                }
            }
            std::lock_guard<std::mutex> lock(g_senseMtx);
            g_senseState.micApps = std::move(niceMics);
            if (!nextCall.active) {
                g_senseState.call = CallInfo{};
                cachedSpeakerName.clear();
                hasCachedUiaMute = false;
                cachedUiaMuted = false;
                g_overrideMute.store(-1, std::memory_order_relaxed);
            } else {
                nextCall.peakMe = g_senseState.call.peakMe;
                nextCall.peakThem = g_senseState.call.peakThem;
                nextCall.myName = g_senseState.call.myName;
                nextCall.otherName = g_senseState.call.otherName;
                nextCall.micMuted = g_senseState.call.micMuted;
                g_senseState.call = nextCall;
            }
        }

        // Sample voice peaks rapidly (100ms) while in active call
        CallInfo activeC;
        { std::lock_guard<std::mutex> lock(g_senseMtx); activeC = g_senseState.call; }
        if (activeC.active && en) {
            float me = 0.0f, them = 0.0f;
            ComPtr<IMMDevice> defMic;
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eMultimedia, &defMic)) && defMic) {
                ComPtr<IAudioMeterInformation> mi;
                if (SUCCEEDED(defMic->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(mi.GetAddressOf()))) && mi) {
                    mi->GetPeakValue(&me);
                }
            }
            ComPtr<IMMDevice> defRen;
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &defRen)) && defRen) {
                ComPtr<IAudioSessionManager2> rmgr;
                if (SUCCEEDED(defRen->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(rmgr.GetAddressOf()))) && rmgr) {
                    ComPtr<IAudioSessionEnumerator> se;
                    if (SUCCEEDED(rmgr->GetSessionEnumerator(&se)) && se) {
                        int sc = 0; se->GetCount(&sc);
                        for (int j = 0; j < sc; ++j) {
                            ComPtr<IAudioSessionControl> ctrl;
                            if (FAILED(se->GetSession(j, &ctrl)) || !ctrl) continue;
                            ComPtr<IAudioSessionControl2> c2;
                            if (FAILED(ctrl.As(&c2)) || !c2) continue;
                            DWORD pid = 0; c2->GetProcessId(&pid);
                            if (!pid) continue;
                            auto& ex = pidNames[pid];
                            if (ex.empty()) ex = ExeBaseOfPid(pid);
                            if (ex == activeC.exeBase) {
                                ComPtr<IAudioMeterInformation> rmi;
                                if (SUCCEEDED(ctrl.As(&rmi)) && rmi) {
                                    float v = 0.0f;
                                    if (SUCCEEDED(rmi->GetPeakValue(&v))) them = std::max(them, v);
                                }
                            }
                        }
                    }
                }
            }
            if (activeC.exeBase != cachedDiscordExe || (nowMs - lastNickPoll) >= 10000) {
                cachedDiscordExe = activeC.exeBase;
                lastNickPoll = nowMs;
                std::wstring localU = ReadDiscordLocalUsername(activeC.exeBase);
                if (!localU.empty()) cachedMyName = std::move(localU);
                else cachedMyName.clear();
            }
            if ((nowMs - lastUiaPoll) >= 650) {
                lastUiaPoll = nowMs;
                std::wstring spk;
                bool fMute = false, uMuted = false;
                QueryDiscordUiaLiveInfo(activeC.exeBase, cachedMyName, spk, fMute, uMuted);
                if (fMute && nowMs >= g_mutePendingUntilMs.load(std::memory_order_relaxed)) {
                    hasCachedUiaMute = true;
                    cachedUiaMuted = uMuted;
                    g_overrideMute.store(-1, std::memory_order_relaxed);
                }
                if (!spk.empty()) {
                    cachedSpeakerName = std::move(spk);
                } else {
                    std::wstring fromTitle = ExtractDiscordCallTitleName(activeC.exeBase);
                    if (!fromTitle.empty()) cachedSpeakerName = std::move(fromTitle);
                }
            }
            bool osMuted = false;
            GetDefaultCaptureEndpointMute(en.Get(), osMuted);
            bool appCapMuted = false;
            if (GetAppCaptureMute(en.Get(), activeC.exeBase, appCapMuted) && appCapMuted) osMuted = true;
            const int ov = g_overrideMute.load(std::memory_order_relaxed);
            const bool effMuted = (ov >= 0) ? ((ov != 0) || osMuted) : ((hasCachedUiaMute ? cachedUiaMuted : false) || osMuted);
            std::lock_guard<std::mutex> lock(g_senseMtx);
            if (g_senseState.call.active) {
                g_senseState.call.peakMe = effMuted ? 0.0f : me;
                g_senseState.call.peakThem = them;
                g_senseState.call.myName = cachedMyName;
                g_senseState.call.otherName = cachedSpeakerName;
                g_senseState.call.micMuted = effMuted;
            }
        }

        if ((nowMs - lastNotePoll) >= 1500) {
            lastNotePoll = nowMs;
            auto polled = notes.Poll();
            if (!polled.empty()) {
                for (const auto& n : polled) {
                    RecordNotifStat(L"ПК", n.app, n.title, n.body, n.color);
                }
                std::lock_guard<std::mutex> lock(g_senseMtx);
                for (auto& n : polled) g_senseNotes.push_back(std::move(n));
            }
        }

        const DynamicIslandConfig sCfg = GetDynamicIslandConfigSnapshot();
        if (sCfg.showDownloads && (nowMs - lastDlPoll) >= 1400) {
            lastDlPoll = nowMs;
            DownloadInfo dli = PollActiveDownloads(prevDlBytes, prevDlTimeMs, prevDlName);
            std::lock_guard<std::mutex> lock(g_senseMtx);
            g_senseState.dl = std::move(dli);
        } else if (!sCfg.showDownloads) {
            std::lock_guard<std::mutex> lock(g_senseMtx);
            g_senseState.dl = DownloadInfo{};
        }

        if (sCfg.showGameStats && (nowMs - lastStatsPoll) >= 1500) {
            lastStatsPoll = nowMs;
            PcSpecsInfo specs = GetPcSpecsSnapshot();
            if ((nowMs - lastPingPoll) >= 4000) {
                lastPingPoll = nowMs;
                cachedPingMs = MeasurePing1111Ms();
            }
            GameStatsInfo gs;
            gs.gpuTemp = (specs.gpuTempCelsius > 0) ? specs.gpuTempCelsius : specs.tempCelsius;
            gs.cpuPct = specs.cpuPercent;
            gs.pingMs = cachedPingMs;
            std::lock_guard<std::mutex> lock(g_senseMtx);
            g_senseState.stats = gs;
        }

        Sleep(activeC.active ? 100 : 400);
    }

    notes.Cleanup();
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

// Background Frosted Acrylic Grabber Thread
std::mutex g_frostMtx;
FrostFrame g_latestFrost;
bool g_hasNewFrost = false;
HANDLE g_frostThread = nullptr;
HANDLE g_frostEv = nullptr;

DWORD WINAPI FrostWorkerProc(LPVOID) {
    while (!g_stopping.load()) {
        WaitForSingleObject(g_frostEv, 650);
        if (g_stopping.load()) break;
        DynamicIslandConfig cfg = GetDynamicIslandConfigSnapshot();
        if (!cfg.enabled || g_manualHidden.load()) continue;
        RECT area = GetIslandScreenArea();
        if (area.right <= area.left || area.bottom <= area.top) continue;
        bool wasDark = true;
        {
            std::lock_guard<std::mutex> lock(g_frostMtx);
            wasDark = (g_latestFrost.luma < 0.37f);
        }
        const int tid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
        const auto pal = NexusTheme::ResolveCompactThemePalette(tid);
        const int effThemeMode = (cfg.followAppTheme && pal.hasCustomThemeTint) ? (pal.dark ? 1 : 2) : cfg.themeMode;
        FrostFrame f = GrabFrostFrame(area, cfg.blurRadius, cfg.glassMode, effThemeMode, wasDark);
        {
            std::lock_guard<std::mutex> lock(g_frostMtx);
            g_latestFrost = std::move(f);
            g_hasNewFrost = true;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Island Runtime View State & Shapes
// ---------------------------------------------------------------------------
enum class ViewKind { None, Line, Toast, NewYear, Clock, Music, Call, Privacy, Weather, Stats, Note, Download };
enum class ToastKind { None, Volume, Clip, Shot, Caps, Layout, Device, Weather, Notif, IslandOn, Translate, Input, Setting };
enum class InlineMode { None, Reply, Note };

struct ActiveToast {
    ToastKind kind = ToastKind::None;
    ULONGLONG untilMs = 0;
    std::wstring title;
    std::wstring body;
    std::wstring app;
    std::wstring link;
    std::wstring replyId;
    std::wstring copyText;
    std::wstring code;
    float value01 = 0.0f;
    bool flag = false;
    bool muted = false;
    int tempC = 0;
    bool isSnow = false;
    uint32_t color = kColBlue;
    DecodedPic thumb;
    std::vector<uint8_t> shotBmpBytes;
    uint32_t shotW = 0, shotH = 0;
    uint32_t thumbSeq = 0;
};

struct IslandButton {
    const char* id;
    D2D1_RECT_F rc;
};

struct Ripple {
    bool hasAt = false;
    float x = 0.0f, y = 0.0f;
    ULONGLONG startMs = 0;
    D2D1_COLOR_F col{1, 1, 1, 1};
};

struct IslandShape {
    D2D1_RECT_F pill{};
    bool hasBub = false; D2D1_RECT_F bub{};
    bool hasWp = false;  D2D1_RECT_F wp{};
    bool hasBub2 = false; D2D1_RECT_F bub2{};
    bool hasBlob = false; D2D1_RECT_F blob{};
    D2D1_RECT_F bounds{};
    ComPtr<ID2D1Geometry> geo;
};

struct IslandSim {
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> d2dCtx;
    ComPtr<ID2D1Bitmap1> targetBmp;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<IDWriteFactory> dwFactory;
    ComPtr<IDWriteTextFormat> fmtReg11, fmtUi12, fmtSemi13, fmtSemi15, fmtNum13, fmtNum17, fmtNum34;
    ComPtr<ID2D1Bitmap1> bgBmp;
    ComPtr<ID2D1Bitmap1> coverBmp;
    uint32_t uploadedCoverSeq = 0;
    ComPtr<ID2D1Bitmap1> toastThumbBmp;
    uint32_t uploadedToastThumbSeq = 0;
    bool gpuReady = false;

    int winPxW = 0, winPxH = 0;
    int monLeft = 0, monTop = 0, monW = 1920, monH = 1080;
    float dpiScale = 1.0f;

    // Springs matching island_mod.rs
    Spring spW{kH, 300.0f, 0.84f};
    Spring spH{kH, 240.0f, 0.86f};
    Spring spBub{0.0f, 220.0f, 0.72f};
    Spring spBub2{0.0f, 220.0f, 0.72f};
    Spring spWbub{0.0f, 220.0f, 0.72f};
    Spring spAlpha{0.0f, 200.0f, 1.0f};
    Spring spGlow{0.0f, 120.0f, 1.0f};

    bool shown = false;
    bool dark = true;
    bool autoDark = true;
    float fontK = 1.0f;
    float bgLuma = 0.20f;
    bool through = true;
    bool captureExcluded = true;

    ViewKind viewKind = ViewKind::None;
    int viewBig = 0; // 0=compact, 1=expanded, 2=music track banner
    ViewKind oldKind = ViewKind::None;
    int oldBig = 0;
    float fade = 1.0f;

    ViewKind secondKind = ViewKind::None;
    ViewKind thirdKind = ViewKind::None;
    ViewKind pinnedKind = ViewKind::None;
    ViewKind peekKind = ViewKind::None;
    ULONGLONG peekUntilMs = 0;
    ULONGLONG miniMusicUntilMs = 0;
    ULONGLONG browserLineSuppressUntilMs = 0;
    float bubW = kH, bub2W = kH;
    bool wantBub = false, wantBub2 = false, wantWp = false;

    // Swap blob transition
    bool swapActive = false;
    ULONGLONG swapStartMs = 0;
    D2D1_RECT_F swapSrcRc{};
    ViewKind swapKind = ViewKind::None;

    // Hover & drag state
    bool hover = false;
    ULONGLONG enterAtMs = 0;
    ULONGLONG leaveAtMs = 0;
    std::string dragBarId;
    float dragBarFrac = 0.0f;
    bool swiping = false;
    POINT swipeStart{};
    ULONGLONG lastWaveMs = 0;
    ULONGLONG hangupCooldownMs = 0;
    ULONGLONG muteCooldownMs = 0;

    // Data snapshots
    IslandMediaState media;
    TrackLyricsState lyrics;
    bool lyricsOpen = false;
    float lyricsScrollY = 0.0f;
    float lyricsManualOff = 0.0f;
    std::array<double, 8> lyricSeekSecs{};
    ULONGLONG seekUnsupportedUntilMs = 0;
    std::wstring lastSongKey;
    bool lastSongWasPlaying = false;
    PrivacyState sense;
    DownloadInfo dl;
    GameStatsInfo stats;
    float lvlThem = 0.0f, lvlMe = 0.0f;
    bool callWasActive = false;
    ActiveToast toast;
    uint32_t nextThumbSeq = 1;
    std::vector<float> eqSmooth = {0.1f, 0.2f, 0.15f, 0.25f};
    bool specAcquired = false;

    HKL lastLayout = nullptr;
    HWND lastLayoutFg = nullptr;
    int lastCaps = -1;
    std::wstring lastAudioDevId;
    float lastPolledVol = -1.0f;
    bool lastPolledMute = false;
    ULONGLONG lastAudioPollMs = 0;
    ULONGLONG lastShotKeyMs = 0;
    DWORD lastClipSeq = 0;
    std::wstring lastWxAlert;
    std::deque<Ripple> ripples;

    std::wstring pinnedNote;
    bool hasPetRc = false;
    D2D1_RECT_F petRc{};
    ULONGLONG petHappyUntilMs = 0;
    InlineMode inlineMode = InlineMode::None;
    std::wstring inlineText;
    std::wstring inlineReplyId;
    std::wstring inlineTargetLabel;

    IslandShape curShape;
    std::vector<IslandButton> buttons;
    std::vector<IslandButton> bars;
    bool hasSmall[3]{};
    D2D1_RECT_F smallRc[3]{};
    std::vector<HWINEVENTHOOK> winHooks;

    D2D1_COLOR_F Fg() const { return dark ? HexCol(0xf4f4f7) : HexCol(0x151517); }
    D2D1_COLOR_F Dim() const { return dark ? HexCol(0xf4f4f7, 135.0f / 255.0f) : HexCol(0x151517, 140.0f / 255.0f); }
    D2D1_COLOR_F Inv() const { return dark ? HexCol(0x0a0a0e) : HexCol(0xf6f6f8); }
    D2D1_COLOR_F Soft(float a255) const {
        return dark ? D2D1::ColorF(1, 1, 1, a255 / 255.0f)
                    : D2D1::ColorF(0, 0, 0, (a255 * 0.8f) / 255.0f);
    }

    void ReleaseGpu() {
        bgBmp.Reset(); coverBmp.Reset(); toastThumbBmp.Reset();
        uploadedCoverSeq = 0; uploadedToastThumbSeq = 0;
        fmtReg11.Reset(); fmtUi12.Reset(); fmtSemi13.Reset(); fmtSemi15.Reset();
        fmtNum13.Reset(); fmtNum17.Reset(); fmtNum34.Reset();
        dwFactory.Reset(); targetBmp.Reset(); d2dCtx.Reset(); d2dDevice.Reset();
        dcompVisual.Reset(); dcompTarget.Reset(); swapChain.Reset();
        gpuReady = false;
    }
};

IslandSim g_is;

void AddRipple(bool hasAt, float x, float y, D2D1_COLOR_F col) {
    g_is.ripples.push_back(Ripple{hasAt, x, y, GetTickCount64(), col});
    if (g_is.ripples.size() > 6) g_is.ripples.pop_front();
}

void CALLBACK WinEventMoved(HWINEVENTHOOK, DWORD ev, HWND h, LONG idObj, LONG idChild, DWORD, DWORD) {
    if (!h || idObj != 0 || idChild != 0 || GetAncestor(h, GA_ROOT) != h) return;
    RECT r{};
    if (!GetWindowRect(h, &r)) return;
    const RECT a = GetIslandScreenArea();
    if (ev == EVENT_SYSTEM_FOREGROUND || !(r.right <= a.left || r.left >= a.right || r.bottom <= a.top || r.top >= a.bottom)) {
        g_winMoved.store(true, std::memory_order_relaxed);
    }
}

LRESULT CALLBACK IslandKbdHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
        if (kb->vkCode == VK_SNAPSHOT ||
            (kb->vkCode == 'S' && (GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
             ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)))) {
            if (g_islandHwnd) SetWindowDisplayAffinity(g_islandHwnd, WDA_NONE);
            g_revealUntilMs.store(GetTickCount64() + 3000ULL, std::memory_order_relaxed);
            g_is.lastShotKeyMs = GetTickCount64();
        }
    }
    return CallNextHookEx(g_kbdHook, code, wp, lp);
}

bool IsForegroundTrueFullscreen(const RECT& monRc) {
    HWND h = GetForegroundWindow();
    if (!h) return false;
    wchar_t cls[64]{};
    GetClassNameW(h, cls, 64);
    if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
        _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        return false;
    }
    // Any maximized window (including borderless/CSD browsers without WS_CAPTION) is not a fullscreen game
    if (IsZoomed(h)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid) {
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp) {
            wchar_t path[MAX_PATH]{};
            DWORD cch = MAX_PATH;
            bool isNonGameApp = false;
            if (QueryFullProcessImageNameW(hp, 0, path, &cch)) {
                const wchar_t* sl = wcsrchr(path, L'\\');
                const wchar_t* base = sl ? sl + 1 : path;
                static constexpr const wchar_t* kNonGameExes[] = {
                    L"firefox.exe", L"chrome.exe", L"msedge.exe", L"opera.exe",
                    L"brave.exe", L"vivaldi.exe", L"browser.exe", L"zen.exe",
                    L"floorp.exe", L"waterfox.exe", L"librewolf.exe", L"yandex.exe",
                    L"discord.exe", L"telegram.exe", L"spotify.exe", L"vlc.exe",
                    L"mpv.exe", L"mpc-hc64.exe", L"mpc-be64.exe", L"potplayermini64.exe",
                    L"explorer.exe", L"code.exe", L"NexusFlowSettings.exe"
                };
                for (const wchar_t* ex : kNonGameExes) {
                    if (_wcsicmp(base, ex) == 0) { isNonGameApp = true; break; }
                }
            }
            CloseHandle(hp);
            if (isNonGameApp) return false;
        }
    }

    RECT wr{};
    GetWindowRect(h, &wr);
    return wr.left == monRc.left && wr.top == monRc.top && wr.right == monRc.right && wr.bottom == monRc.bottom;
}

bool IsForegroundBrowserWindow() {
    HWND h = GetForegroundWindow();
    if (!h) return false;
    static HWND s_lastHwnd = nullptr;
    static ULONGLONG s_lastAt = 0;
    static bool s_lastBrowser = false;
    ULONGLONG now = GetTickCount64();
    if (h == s_lastHwnd && (now - s_lastAt) < 250ULL) return s_lastBrowser;

    bool isBr = false;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid) {
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp) {
            wchar_t path[MAX_PATH]{};
            DWORD cch = MAX_PATH;
            if (QueryFullProcessImageNameW(hp, 0, path, &cch)) {
                const wchar_t* sl = wcsrchr(path, L'\\');
                const wchar_t* base = sl ? sl + 1 : path;
                static constexpr const wchar_t* kBrowserExes[] = {
                    L"chrome.exe", L"msedge.exe", L"firefox.exe", L"opera.exe", L"opera_gx.exe",
                    L"brave.exe", L"vivaldi.exe", L"browser.exe", L"zen.exe", L"floorp.exe",
                    L"waterfox.exe", L"librewolf.exe", L"arc.exe", L"tor.exe"
                };
                for (const wchar_t* ex : kBrowserExes) {
                    if (_wcsicmp(base, ex) == 0) { isBr = true; break; }
                }
            }
            CloseHandle(hp);
        }
    }
    s_lastHwnd = h;
    s_lastAt = now;
    s_lastBrowser = isBr;
    return isBr;
}

std::pair<float, float> BaseViewSize(ViewKind k, int big, ToastKind tk) {
    if (k == ViewKind::Line) return {kLineW, kLineH};
    if (k == ViewKind::Toast) {
        switch (tk) {
        case ToastKind::Volume: return {270.0f, kH};
        case ToastKind::Clip: return {300.0f, kH};
        case ToastKind::Caps: return {196.0f, kH};
        case ToastKind::Device: return {290.0f, kH};
        case ToastKind::IslandOn: return {260.0f, kH};
        case ToastKind::Weather: return {300.0f, kH};
        case ToastKind::Layout: return {196.0f, kH};
        case ToastKind::Shot: return {356.0f, 94.0f};
        case ToastKind::Notif: return {416.0f, 84.0f};
        case ToastKind::Translate: return {404.0f, 88.0f};
        case ToastKind::Input: return {408.0f, 92.0f};
        case ToastKind::Setting: return {336.0f, kH};
        default: return {240.0f, kH};
        }
    }
    switch (k) {
    case ViewKind::Music:
        if (big == 0) return {236.0f, kH};
        if (big == 1) return g_is.lyricsOpen ? std::make_pair(404.0f, 232.0f) : std::make_pair(384.0f, 168.0f);
        return {372.0f, kH};
    case ViewKind::Call:
        return (big == 1) ? std::make_pair(432.0f, 100.0f) : std::make_pair(204.0f, kH);
    case ViewKind::Weather:
        return (big == 1) ? std::make_pair(384.0f, 164.0f) : std::make_pair(116.0f, kH);
    case ViewKind::Clock:
        return (big == 1) ? std::make_pair(236.0f, kH) : std::make_pair(116.0f, kH);
    case ViewKind::NewYear:
        return (big == 1) ? std::make_pair(384.0f, 132.0f) : std::make_pair(150.0f, kH);
    case ViewKind::Privacy:
        return {236.0f, kH};
    case ViewKind::Stats:
        return (big == 1) ? std::make_pair(240.0f, kH) : std::make_pair(136.0f, kH);
    case ViewKind::Note:
        return (big == 1) ? std::make_pair(340.0f, 64.0f) : std::make_pair(172.0f, kH);
    case ViewKind::Download:
        return (big == 1) ? std::make_pair(300.0f, 56.0f) : std::make_pair(148.0f, kH);
    default:
        return {236.0f, kH};
    }
}

std::pair<float, float> ScaledViewSize(ViewKind k, int big, ToastKind tk, float fontK) {
    auto [w, h] = BaseViewSize(k, big, tk);
    if (k == ViewKind::Line || (k == ViewKind::Music && big == 0)) return {w, h};
    float grow = (fontK - 1.0f) * ((h > kH) ? 0.5f : 0.9f);
    return {std::round(w * (1.0f + grow)), h};
}

float SideBubbleWidth(ViewKind k) {
    if (k == ViewKind::Call) return 92.0f;
    if (k == ViewKind::Clock) return 64.0f;
    if (k == ViewKind::Stats) return 86.0f;
    if (k == ViewKind::Download) return 76.0f;
    if (k == ViewKind::Note) return 88.0f;
    return kH;
}

struct IslandEffectiveVisuals {
    int skin = 0;         // 0=Liquid Glass, 1=Nothing, 2=Neon OLED, 3=Minimal
    int themeMode = 0;    // 0=Auto, 1=Dark, 2=Light
    bool hasThemeTint = false;
    D2D1_COLOR_F themeBase{};
    D2D1_COLOR_F themeAccent{};
};

IslandEffectiveVisuals ResolveEffectiveIslandTheme(const DynamicIslandConfig& cfg) {
    IslandEffectiveVisuals v;
    v.skin = std::clamp(cfg.skin, 0, 3);
    v.themeMode = std::clamp(cfg.themeMode, 0, 2);
    if (!cfg.followAppTheme) return v;

    const int tid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    const auto pal = NexusTheme::ResolveCompactThemePalette(tid);
    if (pal.hasCustomThemeTint) {
        v.skin = pal.dotStyle ? 1 : (pal.oledStyle ? 2 : (pal.minimalStyle ? 3 : 0));
        v.themeMode = pal.dark ? 1 : 2;
        v.hasThemeTint = true;
        v.themeBase = HexCol(pal.bgRgb);
        v.themeAccent = HexCol(pal.accentRgb);
    }
    return v;
}

D2D1_COLOR_F SelectedIslandAccent(const DynamicIslandConfig& cfg, const IslandEffectiveVisuals* optVis = nullptr) {
    if (cfg.followAppTheme) {
        IslandEffectiveVisuals localVis;
        const IslandEffectiveVisuals& vis = optVis ? *optVis : (localVis = ResolveEffectiveIslandTheme(cfg), localVis);
        if (vis.hasThemeTint) return vis.themeAccent;
    }
    switch (cfg.accent) {
    case 1: return HexCol(0xD71921);
    case 2: return HexCol(0x00D6F0);
    case 3: return HexCol(kColGreen);
    case 4: return HexCol(kColGold);
    case 5: return g_is.Fg();
    default: break;
    }
    return D2D1::ColorF(0, 0, 0, -1.0f);
}

D2D1_COLOR_F ViewAccentColor(ViewKind k) {
    DynamicIslandConfig cfg = GetDynamicIslandConfigSnapshot();
    IslandEffectiveVisuals vis = ResolveEffectiveIslandTheme(cfg);
    D2D1_COLOR_F custom = SelectedIslandAccent(cfg, &vis);
    if (custom.a >= 0.0f && k != ViewKind::Call && k != ViewKind::Privacy) return custom;
    if (vis.skin == 1 && k != ViewKind::Call && k != ViewKind::Privacy) return HexCol(0xD71921);
    switch (k) {
    case ViewKind::Music: {
        D2D1_COLOR_F c = g_is.media.active ? g_is.media.accent : HexCol(kColGreen);
        HlsColor hls = RgbToHls(c.r, c.g, c.b);
        float l255 = hls.l * 255.0f;
        if (g_is.dark && l255 < 120.0f) return AdjustLightness(c, 1.7f);
        if (!g_is.dark && l255 > 150.0f) return AdjustLightness(c, 0.55f);
        return c;
    }
    case ViewKind::Call: return HexCol(g_is.sense.call.active ? g_is.sense.call.accent : kColGreen);
    case ViewKind::Privacy: return HexCol(kColOrange);
    case ViewKind::Weather: return HexCol(kColSky);
    case ViewKind::NewYear: return HexCol(kColGold);
    case ViewKind::Stats: return HexCol(kColGreen);
    case ViewKind::Note: return HexCol(kColGold);
    case ViewKind::Download: return HexCol(kColSky);
    case ViewKind::Toast:
        if (g_is.toast.kind == ToastKind::Notif) return HexCol(g_is.toast.color);
        if (g_is.toast.kind == ToastKind::Translate) return HexCol(kColSky);
        if (g_is.toast.kind == ToastKind::Input) return HexCol(kColGold);
        if (g_is.toast.kind == ToastKind::Clip || g_is.toast.kind == ToastKind::Device) return HexCol(kColBlue);
        if (g_is.toast.kind == ToastKind::Setting) return HexCol(g_is.toast.flag ? kColGreen : kColSky);
        return g_is.Fg();
    default: return g_is.Fg();
    }
}

void ReadAudioState(float& outVol, bool& outMuted, std::wstring* outDevId) {
    outVol = -1.0f;
    outMuted = false;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(en.GetAddressOf()))) || !en) return;
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) || !dev) return;
    if (outDevId) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id) { *outDevId = id; CoTaskMemFree(id); }
    }
    ComPtr<IAudioEndpointVolume> ep;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(ep.GetAddressOf()))) && ep) {
        ep->GetMasterVolumeLevelScalar(&outVol);
        BOOL m = FALSE;
        if (SUCCEEDED(ep->GetMute(&m))) outMuted = (m != FALSE);
    }
}

void SetMasterVolumeScalar(float v) {
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(en.GetAddressOf()))) || !en) return;
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) || !dev) return;
    ComPtr<IAudioEndpointVolume> ep;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(ep.GetAddressOf()))) && ep) {
        v = std::clamp(v, 0.0f, 1.0f);
        ep->SetMasterVolumeLevelScalar(v, nullptr);
        if (v > 0.0f) ep->SetMute(FALSE, nullptr);
    }
}

// ---------------------------------------------------------------------------
// Direct2D 1.1 SwapChain & Composition Initialization
// ---------------------------------------------------------------------------
bool EnsureIslandGpuTargets(HWND hwnd, int w, int h) {
    auto& lg = SharedLiquidGlass();
    if (!lg.EnsureInitialized()) return false;
    if (g_is.gpuReady && g_is.winPxW == w && g_is.winPxH == h) return true;

    g_is.ReleaseGpu();
    g_is.winPxW = w;
    g_is.winPxH = h;

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = static_cast<UINT>(w);
    scd.Height = static_cast<UINT>(h);
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    ComPtr<IDXGIFactory2> fac;
    ComPtr<IDXGIAdapter> adp;
    if (FAILED(lg.DxgiDevice()->GetAdapter(&adp)) || !adp ||
        FAILED(adp->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(fac.GetAddressOf()))) || !fac) return false;
    if (FAILED(fac->CreateSwapChainForComposition(lg.D3DDevice(), &scd, nullptr, &g_is.swapChain)) || !g_is.swapChain) return false;

    if (FAILED(lg.D2DFactory()->CreateDevice(lg.DxgiDevice(), &g_is.d2dDevice)) ||
        FAILED(g_is.d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g_is.d2dCtx))) return false;

    ComPtr<IDXGISurface> surf;
    if (FAILED(g_is.swapChain->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(surf.GetAddressOf()))) || !surf) return false;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(g_is.d2dCtx->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &g_is.targetBmp))) return false;
    g_is.d2dCtx->SetTarget(g_is.targetBmp.Get());
    g_is.d2dCtx->SetDpi(96.0f * g_is.dpiScale, 96.0f * g_is.dpiScale);
    g_is.d2dCtx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(g_is.dwFactory.GetAddressOf()));

    // Formats are lazily built/rebuilt in RebuildIslandTextFormatsForSkinAndMode() on first draw.

    if (lg.DCompDevice()) {
        lg.DCompDevice()->CreateTargetForHwnd(hwnd, TRUE, &g_is.dcompTarget);
        lg.DCompDevice()->CreateVisual(&g_is.dcompVisual);
        if (g_is.dcompTarget && g_is.dcompVisual) {
            g_is.dcompVisual->SetContent(g_is.swapChain.Get());
            g_is.dcompTarget->SetRoot(g_is.dcompVisual.Get());
            lg.DCompDevice()->Commit();
        }
    }
    g_is.gpuReady = true;
    return true;
}

void UploadFrostBitmapIfReady() {
    FrostFrame f;
    {
        std::lock_guard<std::mutex> lock(g_frostMtx);
        if (!g_hasNewFrost || g_latestFrost.bgraPremul.empty()) return;
        g_hasNewFrost = false;
        f = g_latestFrost;
    }
    g_is.bgLuma = f.luma;
    g_is.autoDark = f.luma < (g_is.autoDark ? 0.40f : 0.34f);
    DynamicIslandConfig cfg = GetDynamicIslandConfigSnapshot();
    const IslandEffectiveVisuals vis = ResolveEffectiveIslandTheme(cfg);
    if (vis.themeMode == 1) g_is.dark = true;
    else if (vis.themeMode == 2) g_is.dark = false;
    else g_is.dark = g_is.autoDark;

    if (!g_is.d2dCtx) return;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> bmp;
    if (SUCCEEDED(g_is.d2dCtx->CreateBitmap(D2D1::SizeU(f.w, f.h), f.bgraPremul.data(), f.w * 4, &bp, &bmp))) {
        g_is.bgBmp = bmp;
    }
}

void SyncCoverAndToastBitmaps() {
    if (!g_is.d2dCtx) return;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    if (g_is.media.coverSeq != g_is.uploadedCoverSeq) {
        g_is.uploadedCoverSeq = g_is.media.coverSeq;
        g_is.coverBmp.Reset();
        if (!g_is.media.cover.bgraPremul.empty()) {
            g_is.d2dCtx->CreateBitmap(D2D1::SizeU(g_is.media.cover.w, g_is.media.cover.h),
                                      g_is.media.cover.bgraPremul.data(),
                                      g_is.media.cover.w * 4, &bp, &g_is.coverBmp);
        }
    }
    if (g_is.toast.thumbSeq != g_is.uploadedToastThumbSeq) {
        g_is.uploadedToastThumbSeq = g_is.toast.thumbSeq;
        g_is.toastThumbBmp.Reset();
        if (!g_is.toast.thumb.bgraPremul.empty()) {
            g_is.d2dCtx->CreateBitmap(D2D1::SizeU(g_is.toast.thumb.w, g_is.toast.thumb.h),
                                      g_is.toast.thumb.bgraPremul.data(),
                                      g_is.toast.thumb.w * 4, &bp, &g_is.toastThumbBmp);
        }
    }
}

// ---------------------------------------------------------------------------
// Metaball Shapes Builder (shapes() in island_draw.rs)
// ---------------------------------------------------------------------------
ComPtr<ID2D1Geometry> MakeRoundRectGeo(ID2D1Factory1* fac, const D2D1_RECT_F& rc, float r) {
    ComPtr<ID2D1RoundedRectangleGeometry> g;
    float rr = std::min({r, (rc.right - rc.left) * 0.5f, (rc.bottom - rc.top) * 0.5f});
    fac->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rc, rr, rr), &g);
    return g;
}

ComPtr<ID2D1Geometry> UnionGeo(ID2D1Factory1* fac, ID2D1Geometry* a, ID2D1Geometry* b) {
    if (!a) return b;
    if (!b) return a;
    ComPtr<ID2D1PathGeometry> out;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(fac->CreatePathGeometry(&out)) && SUCCEEDED(out->Open(&sink))) {
        a->CombineWithGeometry(b, D2D1_COMBINE_MODE_UNION, nullptr, 0.25f, sink.Get());
        sink->Close();
    }
    return out;
}

ComPtr<ID2D1Geometry> MakeMetaballNeck(ID2D1Factory1* fac, float x1, float x2, float d, float gap) {
    float n = kH * 0.5f * std::max(0.0f, 1.0f - gap / 7.0f) * 0.75f;
    if (n <= 0.6f) return nullptr;
    float cy = kTop + kH * 0.5f;
    float m = (x1 + x2) * 0.5f;
    auto quad = [](float ax, float ay, float cx, float cy2, float bx, float by,
                   D2D1_POINT_2F& c1, D2D1_POINT_2F& c2) {
        c1 = D2D1::Point2F(ax + (cx - ax) / 1.5f, ay + (cy2 - ay) / 1.5f);
        c2 = D2D1::Point2F(bx + (cx - bx) / 1.5f, by + (cy2 - by) / 1.5f);
    };
    D2D1_POINT_2F a{x1, cy - kH * 0.5f * 0.86f};
    D2D1_POINT_2F b{x2, cy - d * 0.5f * 0.86f};
    D2D1_POINT_2F c{x2, cy + d * 0.5f * 0.86f};
    D2D1_POINT_2F e{x1, cy + kH * 0.5f * 0.86f};

    ComPtr<ID2D1PathGeometry> pg;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(fac->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sink))) return nullptr;
    sink->BeginFigure(a, D2D1_FIGURE_BEGIN_FILLED);
    D2D1_POINT_2F c1, c2;
    quad(a.x, a.y, m, cy - n, b.x, b.y, c1, c2);
    sink->AddBezier(D2D1::BezierSegment(c1, c2, b));
    sink->AddLine(c);
    quad(c.x, c.y, m, cy + n, e.x, e.y, c1, c2);
    sink->AddBezier(D2D1::BezierSegment(c1, c2, e));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    return pg;
}

IslandShape BuildIslandShape(ULONGLONG nowMs, bool alwaysClock) {
    IslandShape s;
    float w = g_is.spW.x, h = g_is.spH.x;
    float b = std::max(0.0f, g_is.spBub.x);
    float wb = std::max(0.0f, g_is.spWbub.x);
    float b2 = std::max(0.0f, g_is.spBub2.x);
    if (h < kH * 0.95f) {
        float f = std::clamp((h - kH * 0.7f) / (kH * 0.25f), 0.0f, 1.0f);
        f *= f;
        b *= f; wb *= f; b2 *= f;
    }
    if (h > kH + 4.0f) { b = wb = b2 = 0.0f; }

    auto grow = [](float x) { return (x > 0.02f) ? std::min(1.0f, 0.3f + 0.7f * x) : 0.0f; };
    float k1 = grow(b), k2 = (b > 0.02f) ? grow(b2) : 0.0f, kw = grow(wb);
    float gap = kGap * b, gap2 = kGap * b2, gapw = kGap * wb;
    float side = (kw > 0.0f) ? (gapw + kWpill * kw) : 0.0f;
    float total = w + (k1 > 0.0f ? gap + g_is.bubW * k1 : 0.0f) + (k2 > 0.0f ? gap2 + g_is.bub2W * k2 : 0.0f) + side;
    float left = alwaysClock ? ((kWinW - w) * 0.5f) : ((kWinW - total) * 0.5f + side);
    float lift = std::clamp((kH * 0.6f - h) / (kH * 0.6f - kLineH), 0.0f, 1.0f) * (kTop - 2.0f);

    s.pill = D2D1::RectF(left, kTop - lift, left + w, kTop - lift + h);
    auto midRect = [](float x, float ww, float kk) {
        float y = kTop + (kH - kH * kk) * 0.5f;
        return D2D1::RectF(x, y, x + ww * kk, y + kH * kk);
    };
    if (k1 > 0.0f) { s.hasBub = true; s.bub = midRect(s.pill.right + gap, g_is.bubW, k1); }
    if (kw > 0.0f) { s.hasWp = true; s.wp = midRect(s.pill.left - gapw - kWpill * kw, kWpill, kw); }
    if (k2 > 0.0f && s.hasBub) { s.hasBub2 = true; s.bub2 = midRect(s.bub.right + gap2, g_is.bub2W, k2); }

    if (g_is.swapActive) {
        float u = static_cast<float>(nowMs - g_is.swapStartMs) / (kSwapT * 1000.0f);
        if (u >= 1.0f) {
            g_is.swapActive = false;
        } else {
            float e = EaseOutCubic(u);
            float stretch = 1.0f + 0.22f * std::sin(kPi * std::min(1.0f, u * 1.2f));
            bool card = (g_is.swapKind == ViewKind::Weather) || ((s.pill.bottom - s.pill.top) > kH + 4.0f);
            float sw = g_is.swapSrcRc.right - g_is.swapSrcRc.left;
            float sh = g_is.swapSrcRc.bottom - g_is.swapSrcRc.top;
            float pw = s.pill.right - s.pill.left;
            float ph = s.pill.bottom - s.pill.top;
            float tw = card ? std::min(pw, std::max(sw * 1.6f, 2.0f * kH)) : pw;
            float th = card ? std::min(ph, kH) : ph;
            float bw = std::min(std::max(sw + (tw - sw) * e, tw), (sw + (tw - sw) * e) * stretch);
            float bh = sh + (th - sh) * e;
            float scx = (g_is.swapSrcRc.left + g_is.swapSrcRc.right) * 0.5f;
            float scy = (g_is.swapSrcRc.top + g_is.swapSrcRc.bottom) * 0.5f;
            float pcx = (s.pill.left + s.pill.right) * 0.5f;
            float cx = scx + (pcx - scx) * e;
            float cy = scy + ((s.pill.top + th * 0.5f) - scy) * e;
            if (card) cx = std::max(cx, s.pill.left + bw * 0.5f);
            s.hasBlob = true;
            s.blob = D2D1::RectF(cx - bw * 0.5f, cy - bh * 0.5f, cx + bw * 0.5f, cy + bh * 0.5f);
        }
    }

    ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
    s.bounds = s.pill;
    if (!fac) return s;

    s.geo = MakeRoundRectGeo(fac, s.pill, std::min(h * 0.5f, 30.0f));
    auto mergeRect = [&](const D2D1_RECT_F& rc, float rad) {
        auto g2 = MakeRoundRectGeo(fac, rc, rad);
        s.geo = UnionGeo(fac, s.geo.Get(), g2.Get());
        s.bounds.left = std::min(s.bounds.left, rc.left);
        s.bounds.top = std::min(s.bounds.top, rc.top);
        s.bounds.right = std::max(s.bounds.right, rc.right);
        s.bounds.bottom = std::max(s.bounds.bottom, rc.bottom);
    };
    if (s.hasBub) {
        mergeRect(s.bub, (s.bub.bottom - s.bub.top) * 0.5f);
        if (auto n = MakeMetaballNeck(fac, s.pill.right - 8.0f, s.bub.left + 6.0f, s.bub.bottom - s.bub.top, gap)) {
            s.geo = UnionGeo(fac, s.geo.Get(), n.Get());
        }
    }
    if (s.hasWp) {
        mergeRect(s.wp, (s.wp.bottom - s.wp.top) * 0.5f);
        if (auto n = MakeMetaballNeck(fac, s.pill.left + 8.0f, s.wp.right - 6.0f, s.wp.bottom - s.wp.top, gapw)) {
            s.geo = UnionGeo(fac, s.geo.Get(), n.Get());
        }
    }
    if (s.hasBub2) {
        mergeRect(s.bub2, (s.bub2.bottom - s.bub2.top) * 0.5f);
        if (auto n = MakeMetaballNeck(fac, s.bub.right - 8.0f, s.bub2.left + 6.0f, s.bub2.bottom - s.bub2.top, gap2)) {
            s.geo = UnionGeo(fac, s.geo.Get(), n.Get());
        }
    }
    if (s.hasBlob) {
        mergeRect(s.blob, std::min((s.blob.bottom - s.blob.top) * 0.5f, 30.0f));
    }
    return s;
}

// ---------------------------------------------------------------------------
// Vector Glyphs & Views Drawing (1:1 island_draw.rs)
// ---------------------------------------------------------------------------
void DrawTextBox(ID2D1DeviceContext* dc, IDWriteTextFormat* fmt, const std::wstring& s, const D2D1_RECT_F& rc,
                 D2D1_COLOR_F col, DWRITE_TEXT_ALIGNMENT al = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (!dc || !fmt || s.empty() || rc.right <= rc.left + 1.0f) return;
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(dc->CreateSolidColorBrush(col, &br))) return;
    fmt->SetTextAlignment(al);
    dc->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fmt, rc, br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float MeasureWidth(IDWriteTextFormat* fmt, const std::wstring& s) {
    if (!g_is.dwFactory || !fmt || s.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_is.dwFactory->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, 2000.0f, 100.0f, &lay))) return 0.0f;
    DWRITE_TEXT_METRICS m{};
    lay->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

void DrawArcDeg(ID2D1DeviceContext* dc, float cx, float cy, float rx, float ry, float startDeg, float sweepDeg,
                D2D1_COLOR_F col, float width) {
    ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
    if (!fac || !dc) return;
    ComPtr<ID2D1PathGeometry> pg;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(fac->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sink))) return;
    float a0 = startDeg * kPi / 180.0f;
    float a1 = (startDeg + sweepDeg) * kPi / 180.0f;
    D2D1_POINT_2F p0{cx + rx * std::cos(a0), cy + ry * std::sin(a0)};
    D2D1_POINT_2F p1{cx + rx * std::cos(a1), cy + ry * std::sin(a1)};
    sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(rx, ry), 0.0f,
                                  (sweepDeg >= 0.0f) ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                  (std::fabs(sweepDeg) > 180.0f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();

    ComPtr<ID2D1StrokeStyle> ss;
    fac->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &ss);
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(col, &br);
    if (br) dc->DrawGeometry(pg.Get(), br.Get(), width, ss.Get());
}

void DrawRingProgress(ID2D1DeviceContext* dc, float cx, float cy, float rad, float width, float frac, D2D1_COLOR_F col) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(WithAlpha(col, 0.22f), &br);
    if (br) dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), br.Get(), width);
    if (frac >= 0.999f) {
        if (br) { br->SetColor(col); dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), br.Get(), width); }
    } else if (frac > 0.005f) {
        DrawArcDeg(dc, cx, cy, rad, rad, -90.0f, 360.0f * frac, col, width);
    }
}

void DrawWeatherIcon(ID2D1DeviceContext* dc, int wmoCode, bool isDay, float x, float y, float sz) {
    float cx = x + sz * 0.5f, cy = y + sz * 0.5f;
    float s = sz / 24.0f;
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);
    if (!br) return;

    bool hasRain = (wmoCode >= 51 && wmoCode <= 67) || (wmoCode >= 80 && wmoCode <= 82);
    bool hasSnow = (wmoCode >= 71 && wmoCode <= 77) || wmoCode == 85 || wmoCode == 86;
    bool hasStorm = (wmoCode >= 95);
    bool clear = (wmoCode == 0 || wmoCode == 1);
    bool partly = (wmoCode == 2);

    if (clear) {
        if (isDay) {
            br->SetColor(HexCol(kColYellow));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.2f * s, 5.2f * s), br.Get());
            for (int i = 0; i < 8; ++i) {
                float ang = i * kPi * 0.25f;
                dc->DrawLine(D2D1::Point2F(cx + std::cos(ang) * 7.2f * s, cy + std::sin(ang) * 7.2f * s),
                             D2D1::Point2F(cx + std::cos(ang) * 9.5f * s, cy + std::sin(ang) * 9.5f * s), br.Get(), 1.6f * s);
            }
        } else {
            br->SetColor(HexCol(0xd4e2ff));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.2f * s, 6.2f * s), br.Get());
        }
        return;
    }

    if (partly) {
        br->SetColor(HexCol(isDay ? kColYellow : 0xd4e2ff));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 3.5f * s, cy - 3.2f * s), 4.0f * s, 4.0f * s), br.Get());
    }
    D2D1_COLOR_F cloudC = g_is.dark ? D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.95f) : D2D1::ColorF(0.28f, 0.34f, 0.44f, 0.92f);
    float dy = (hasRain || hasSnow || hasStorm) ? -1.5f * s : 0.8f * s;
    br->SetColor(cloudC);
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 3.2f * s, cy + dy), 4.2f * s, 4.2f * s), br.Get());
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.2f * s, cy - 2.0f * s + dy), 5.2f * s, 5.2f * s), br.Get());
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.5f * s, cy + dy, cx + 8.0f * s, cy + 4.8f * s + dy), 2.4f * s, 2.4f * s), br.Get());

    if (hasRain) {
        br->SetColor(HexCol(kColSky));
        for (float dx : {-4.0f, 0.0f, 4.0f}) {
            dc->DrawLine(D2D1::Point2F(cx + dx * s, cy + 5.8f * s), D2D1::Point2F(cx + (dx - 1.2f) * s, cy + 9.2f * s), br.Get(), 1.5f * s);
        }
    } else if (hasSnow) {
        br->SetColor(HexCol(0xbbe5ff));
        for (float dx : {-4.2f, 0.0f, 4.2f}) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + dx * s, cy + 7.2f * s), 1.4f * s, 1.4f * s), br.Get());
        }
    } else if (hasStorm) {
        br->SetColor(HexCol(kColYellow));
        dc->DrawLine(D2D1::Point2F(cx + 1.0f * s, cy + 3.8f * s), D2D1::Point2F(cx - 2.2f * s, cy + 7.5f * s), br.Get(), 1.8f * s);
        dc->DrawLine(D2D1::Point2F(cx - 2.2f * s, cy + 7.5f * s), D2D1::Point2F(cx + 1.5f * s, cy + 9.8f * s), br.Get(), 1.8f * s);
    }
}

void DrawPhoneGlyph(ID2D1DeviceContext* dc, float cx, float cy, D2D1_COLOR_F col, float k, float turnDeg) {
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    dc->SetTransform(D2D1::Matrix3x2F::Rotation(turnDeg) * D2D1::Matrix3x2F::Scale(k, k) *
                     D2D1::Matrix3x2F::Translation(cx, cy) * old);
    DrawArcDeg(dc, 0.0f, 2.6f, 7.2f, 5.0f, -155.0f, 130.0f, col, 3.0f);
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(col, &br);
    if (br) {
        for (float s : {-1.0f, 1.0f}) {
            D2D1_MATRIX_3X2_F cur;
            dc->GetTransform(&cur);
            dc->SetTransform(D2D1::Matrix3x2F::Rotation(-s * 22.0f) * D2D1::Matrix3x2F::Translation(s * 6.6f, 0.9f) * cur);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(-2.5f, -1.6f, 2.5f, 2.2f), 1.5f, 1.5f), br.Get());
            dc->SetTransform(cur);
        }
    }
    dc->SetTransform(old);
}

void DrawDiscordGlyph(ID2D1DeviceContext* dc, float cx, float cy, D2D1_COLOR_F bodyCol, D2D1_COLOR_F eyeCol, float k) {
    ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
    if (!fac || !dc) return;
    ComPtr<ID2D1PathGeometry> pg;
    ComPtr<ID2D1GeometrySink> sk;
    if (FAILED(fac->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return;
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(cx, cy) * old);

    sk->BeginFigure({-3.4f, -6.5f}, D2D1_FIGURE_BEGIN_FILLED);
    sk->AddBezier(D2D1::BezierSegment({-1.2f, -5.6f}, {1.2f, -5.6f}, {3.4f, -6.5f}));
    sk->AddBezier(D2D1::BezierSegment({5.2f, -6.2f}, {6.8f, -5.5f}, {7.6f, -4.8f}));
    sk->AddBezier(D2D1::BezierSegment({9.4f, -1.6f}, {10.3f, 1.9f}, {10.0f, 4.9f}));
    sk->AddBezier(D2D1::BezierSegment({8.4f, 6.2f}, {6.3f, 7.0f}, {4.6f, 7.3f}));
    sk->AddBezier(D2D1::BezierSegment({3.7f, 6.1f}, {3.4f, 5.4f}, {3.1f, 4.9f}));
    sk->AddBezier(D2D1::BezierSegment({1.1f, 5.5f}, {-1.1f, 5.5f}, {-3.1f, 4.9f}));
    sk->AddBezier(D2D1::BezierSegment({-3.4f, 5.4f}, {-3.7f, 6.1f}, {-4.6f, 7.3f}));
    sk->AddBezier(D2D1::BezierSegment({-6.3f, 7.0f}, {-8.4f, 6.2f}, {-10.0f, 4.9f}));
    sk->AddBezier(D2D1::BezierSegment({-10.3f, 1.9f}, {-9.4f, -1.6f}, {-7.6f, -4.8f}));
    sk->AddBezier(D2D1::BezierSegment({-6.8f, -5.5f}, {-5.2f, -6.2f}, {-3.4f, -6.5f}));
    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    sk->Close();

    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(bodyCol, &br);
    if (br) {
        dc->FillGeometry(pg.Get(), br.Get());
        br->SetColor(eyeCol);
        dc->FillEllipse(D2D1::Ellipse({-3.6f, 0.3f}, 2.0f, 2.3f), br.Get());
        dc->FillEllipse(D2D1::Ellipse({3.6f, 0.3f}, 2.0f, 2.3f), br.Get());
    }
    dc->SetTransform(old);
}

void DrawMicGlyph(ID2D1DeviceContext* dc, float cx, float cy, D2D1_COLOR_F col, bool muted) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(col, &br);
    if (!br) return;
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 2.8f, cy - 7.0f, cx + 2.8f, cy + 2.0f), 2.8f, 2.8f), br.Get());
    DrawArcDeg(dc, cx, cy - 0.8f, 5.5f, 4.8f, 15.0f, 150.0f, col, 1.7f);
    dc->DrawLine({cx, cy + 4.0f}, {cx, cy + 7.0f}, br.Get(), 1.7f);
    dc->DrawLine({cx - 3.0f, cy + 7.0f}, {cx + 3.0f, cy + 7.0f}, br.Get(), 1.7f);
    if (muted) {
        dc->DrawLine({cx - 6.5f, cy - 6.5f}, {cx + 6.5f, cy + 6.5f}, br.Get(), 2.0f);
    }
}

void DrawMediaGlyph(ID2D1DeviceContext* dc, const char* kind, float cx, float cy, D2D1_COLOR_F col, bool playing) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(col, &br);
    if (!br) return;
    ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
    auto fillPoly = [&](std::initializer_list<D2D1_POINT_2F> pts) {
        if (!fac || pts.size() < 3) return;
        ComPtr<ID2D1PathGeometry> pg; ComPtr<ID2D1GeometrySink> sk;
        if (FAILED(fac->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return;
        auto it = pts.begin();
        sk->BeginFigure(*it++, D2D1_FIGURE_BEGIN_FILLED);
        for (; it != pts.end(); ++it) sk->AddLine(*it);
        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
        sk->Close();
        dc->FillGeometry(pg.Get(), br.Get());
    };
    if (strcmp(kind, "play") == 0) {
        if (playing) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy - 6.5f, cx - 1.5f, cy + 6.5f), 1.4f, 1.4f), br.Get());
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.5f, cy - 6.5f, cx + 5.5f, cy + 6.5f), 1.4f, 1.4f), br.Get());
        } else {
            fillPoly({{cx - 4.0f, cy - 7.5f}, {cx + 7.5f, cy}, {cx - 4.0f, cy + 7.5f}});
        }
    } else {
        float d = (strcmp(kind, "next") == 0) ? 1.0f : -1.0f;
        fillPoly({{cx - 5.5f * d, cy - 6.2f}, {cx + 3.5f * d, cy}, {cx - 5.5f * d, cy + 6.2f}});
        float bx = cx + 3.5f * d - (d > 0 ? 0.0f : 2.8f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, cy - 6.2f, bx + 2.8f, cy + 6.2f), 1.0f, 1.0f), br.Get());
    }
}

void DrawModeGlyph(ID2D1DeviceContext* dc, const char* kind, float cx, float cy, D2D1_COLOR_F col, bool one) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(col, &br);
    if (!br) return;
    if (strcmp(kind, "shuffle") == 0) {
        for (auto [y0, y1] : std::initializer_list<std::pair<float, float>>{{-4.0f, 4.0f}, {4.0f, -4.0f}}) {
            dc->DrawLine({cx - 6.5f, cy + y0}, {cx - 1.5f, cy + y0}, br.Get(), 1.6f);
            dc->DrawLine({cx - 1.5f, cy + y0}, {cx + 1.5f, cy + y1}, br.Get(), 1.6f);
            dc->DrawLine({cx + 1.5f, cy + y1}, {cx + 6.2f, cy + y1}, br.Get(), 1.6f);
            dc->DrawLine({cx + 3.5f, cy + y1 - 2.3f}, {cx + 6.3f, cy + y1}, br.Get(), 1.6f);
            dc->DrawLine({cx + 6.3f, cy + y1}, {cx + 3.5f, cy + y1 + 2.3f}, br.Get(), 1.6f);
        }
        return;
    }
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, cy - 5.0f, cx + 7.0f, cy + 5.0f), 3.5f, 3.5f), br.Get(), 1.6f);
    dc->DrawLine({cx + 0.5f, cy - 7.3f}, {cx + 3.0f, cy - 5.0f}, br.Get(), 1.6f);
    dc->DrawLine({cx + 3.0f, cy - 5.0f}, {cx + 0.5f, cy - 2.7f}, br.Get(), 1.6f);
    if (one) {
        dc->FillEllipse(D2D1::Ellipse({cx, cy + 0.5f}, 3.6f, 3.6f), br.Get());
        DrawTextBox(dc, g_is.fmtReg11.Get(), L"1", D2D1::RectF(cx - 4.0f, cy - 5.0f, cx + 4.0f, cy + 6.0f),
                    HexCol(0x0b2615), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void DrawCoverArt(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc, float rad, ID2D1Bitmap1* bmp) {
    if (bmp) {
        ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
        ComPtr<ID2D1RoundedRectangleGeometry> g;
        if (fac) fac->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rc, rad, rad), &g);
        ComPtr<ID2D1Layer> layer;
        if (g && SUCCEEDED(dc->CreateLayer(&layer))) {
            dc->PushLayer(D2D1::LayerParameters(rc, g.Get()), layer.Get());
            dc->DrawBitmap(bmp, rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            dc->PopLayer();
        } else {
            dc->DrawBitmap(bmp, rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(g_is.Soft(40.0f), &br);
        if (br) dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), br.Get(), 1.0f);
        return;
    }
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(g_is.Soft(40.0f), &br);
    if (!br) return;
    dc->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), br.Get());
    float x = (rc.left + rc.right) * 0.5f, y = (rc.top + rc.bottom) * 0.5f;
    float k = (rc.right - rc.left) / 24.0f;
    br->SetColor(g_is.Fg());
    dc->FillEllipse(D2D1::Ellipse({x - 3.0f * k, y + 4.0f * k}, 3.0f * k, 2.4f * k), br.Get());
    dc->FillRectangle(D2D1::RectF(x - 0.6f * k, y - 7.0f * k, x + 1.0f * k, y + 4.0f * k), br.Get());
    dc->FillRectangle(D2D1::RectF(x - 0.6f * k, y - 7.0f * k, x + 4.9f * k, y - 5.2f * k), br.Get());
}

void DrawEqBars(ID2D1DeviceContext* dc, float x, float cy, bool playing, float h, float w, ULONGLONG nowMs) {
    D2D1_COLOR_F c = ViewAccentColor(ViewKind::Music);
    float t = static_cast<float>(nowMs % 600000ULL) / 1000.0f;
    static const float sp[4] = {7.0f, 9.5f, 6.2f, 8.3f};
    static const float ph[4] = {0.0f, 1.3f, 2.1f, 0.7f};
    std::vector<float> spec;
    if (playing && g_is.specAcquired) GetAudioSpectrumBands(4, 80.0f, 8000.0f, spec);
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(c, &br);
    if (!br) return;
    for (int i = 0; i < 4; ++i) {
        float osc = std::pow(std::fabs(std::sin(t * sp[i] + ph[i])), 1.4f);
        float amp = (i < static_cast<int>(spec.size()) && spec[i] > 0.04f) ? std::max(osc * 0.45f, spec[i]) : osc;
        g_is.eqSmooth[i] += (amp - g_is.eqSmooth[i]) * 0.35f;
        float barH = playing ? (4.0f + (h - 2.0f) * std::clamp(g_is.eqSmooth[i], 0.0f, 1.0f)) : 4.0f;
        float bx = x + i * (w + 3.0f);
        D2D1_RECT_F rc = D2D1::RectF(bx, cy - barH * 0.5f, bx + w + 0.5f, cy + barH * 0.5f);
        br->SetColor(WithAlpha(c, 0.28f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.left - 1.5f, rc.top - 1.5f, rc.right + 1.5f, rc.bottom + 1.5f),
                                                   w * 0.5f + 1.5f, w * 0.5f + 1.5f), br.Get());
        br->SetColor(c);
        dc->FillRoundedRectangle(D2D1::RoundedRect(rc, w * 0.5f, w * 0.5f), br.Get());
    }
}

void DrawVoiceBars(ID2D1DeviceContext* dc, float x, float cy, float lvl, D2D1_COLOR_F col, int count, float maxH, ULONGLONG nowMs) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(lvl > 0.04f ? col : WithAlpha(col, 0.45f), &br);
    if (!br) return;
    float t = static_cast<float>(nowMs % 600000ULL) / 1000.0f;
    for (int i = 0; i < count; ++i) {
        float g = 3.0f + (maxH - 3.0f) * std::clamp(lvl, 0.0f, 1.0f) *
                  (0.45f + 0.55f * std::fabs(std::sin(t * (7.0f + i * 1.7f) + i * 1.1f)));
        D2D1_RECT_F r = D2D1::RectF(x + i * 5.5f, cy - g * 0.5f, x + i * 5.5f + 3.0f, cy + g * 0.5f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 1.5f, 1.5f), br.Get());
    }
}

void DrawCometSeekBar(ID2D1DeviceContext* dc, const D2D1_RECT_F& bar, float frac, D2D1_COLOR_F fg, bool dragging) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(g_is.Soft(38.0f), &br);
    if (!br) return;
    float r = (bar.bottom - bar.top) * 0.5f;
    dc->FillRoundedRectangle(D2D1::RoundedRect(bar, r, r), br.Get());
    float f = std::clamp(frac, 0.0f, 1.0f);
    if (f > 0.002f) {
        float endX = bar.left + (bar.right - bar.left) * f;
        D2D1_RECT_F fillRc = D2D1::RectF(bar.left, bar.top, std::max(bar.left + r * 2.0f, endX), bar.bottom);
        br->SetColor(WithAlpha(fg, 0.85f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(fillRc, r, r), br.Get());
        float cy = (bar.top + bar.bottom) * 0.5f;
        float kr = dragging ? 6.5f : 4.2f;
        br->SetColor(WithAlpha(fg, 0.35f));
        dc->FillEllipse(D2D1::Ellipse({endX, cy}, kr + 3.0f, kr + 3.0f), br.Get());
        br->SetColor(fg);
        dc->FillEllipse(D2D1::Ellipse({endX, cy}, kr, kr), br.Get());
    }
}

void DrawMiniChip(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc, const std::wstring& label,
                  D2D1_COLOR_F fill, D2D1_COLOR_F border, D2D1_COLOR_F textCol) {
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(fill, &br);
    if (!br) return;
    float rad = (rc.bottom - rc.top) * 0.5f;
    dc->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), br.Get());
    br->SetColor(border);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), br.Get(), 0.9f);
    DrawTextBox(dc, g_is.fmtReg11.Get(), label, rc, textCol, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DrawViewContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& q, ViewKind kind, int big, bool interactive, ULONGLONG nowMs) {
    D2D1_COLOR_F fg = g_is.Fg(), dim = g_is.Dim();
    float cx = (q.left + q.right) * 0.5f, cy = (q.top + q.bottom) * 0.5f;
    float w = q.right - q.left, h = q.bottom - q.top;

    if (kind == ViewKind::Music) {
        if (!g_is.media.active) return;
        if (big != 1) {
            DrawCoverArt(dc, D2D1::RectF(q.left + 6.0f, q.top + 6.0f, q.left + 30.0f, q.top + 30.0f), 8.0f, g_is.coverBmp.Get());
            const std::pair<const char*, float> keys[3] = {{"prev", -84.0f}, {"play", -52.0f}, {"next", -20.0f}};
            for (auto [n, dx] : keys) {
                float kx = q.right + dx;
                if (interactive) g_is.buttons.push_back({n, D2D1::RectF(kx - 15.0f, q.top, kx + 15.0f, q.bottom)});
                DrawMediaGlyph(dc, n, kx, cy, fg, g_is.media.playing);
            }
            if (big == 0) {
                DrawEqBars(dc, q.left + 40.0f, cy, g_is.media.playing, 12.0f, 3.0f, nowMs);
            } else {
                float x = q.left + 40.0f, avail = w - 40.0f - 46.0f - 96.0f;
                float tw = std::min(avail, MeasureWidth(g_is.fmtSemi13.Get(), g_is.media.title));
                DrawTextBox(dc, g_is.fmtSemi13.Get(), g_is.media.title, D2D1::RectF(x, q.top, x + tw + 2.0f, q.bottom), fg);
                if (!g_is.media.artist.empty() && avail - tw > 30.0f) {
                    DrawTextBox(dc, g_is.fmtUi12.Get(), g_is.media.artist, D2D1::RectF(x + tw + 6.0f, q.top, x + avail, q.bottom), dim);
                }
                DrawEqBars(dc, q.right - 132.0f, cy, g_is.media.playing, 12.0f, 3.0f, nowMs);
            }
            return;
        }
        // Expanded Music Player (384 x 168 normal, or 404 x 232 Karaoke Lyrics)
        double dur = g_is.media.duration;
        double pos = g_is.media.NowPos(nowMs);
        D2D1_COLOR_F accentCol = ViewAccentColor(ViewKind::Music);
        int activeLyricIdx = -1;
        if (g_is.lyrics.found && !g_is.lyrics.lines.empty()) {
            if (g_is.lyrics.synced) {
                const double targetT = pos + 0.35;
                for (int li = 0; li < static_cast<int>(g_is.lyrics.lines.size()); ++li) {
                    if (g_is.lyrics.lines[li].timeSec <= targetT) activeLyricIdx = li;
                    else break;
                }
                if (activeLyricIdx < 0) activeLyricIdx = 0;
            } else if (dur > 10.0) {
                double frac = std::clamp(pos / dur, 0.0, 1.0);
                activeLyricIdx = static_cast<int>(std::floor(frac * static_cast<double>(g_is.lyrics.lines.size() - 1)));
            } else {
                activeLyricIdx = 0;
            }
        }

        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(fg, &br);

        if (g_is.lyricsOpen) {
            // Compact top header + full karaoke lyrics panel + bottom mini controls
            DrawCoverArt(dc, D2D1::RectF(q.left + 14.0f, q.top + 12.0f, q.left + 52.0f, q.top + 50.0f), 10.0f, g_is.coverBmp.Get());
            float tx = q.left + 62.0f;
            float tw = q.right - 98.0f - tx;
            DrawTextBox(dc, g_is.fmtSemi13.Get(), g_is.media.title, D2D1::RectF(tx, q.top + 12.0f, tx + tw, q.top + 31.0f), fg);
            DrawTextBox(dc, g_is.fmtReg11.Get(), g_is.media.artist, D2D1::RectF(tx, q.top + 31.0f, tx + tw, q.top + 48.0f), dim);

            D2D1_RECT_F lyrBtn = D2D1::RectF(q.right - 88.0f, q.top + 18.0f, q.right - 14.0f, q.top + 42.0f);
            if (interactive) g_is.buttons.push_back({"lyrics", lyrBtn});
            if (br) {
                br->SetColor(WithAlpha(accentCol, 0.28f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(lyrBtn, 12.0f, 12.0f), br.Get());
                br->SetColor(accentCol);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(lyrBtn, 12.0f, 12.0f), br.Get(), 1.1f);
            }
            DrawTextBox(dc, g_is.fmtReg11.Get(), L"Текст ×", lyrBtn, fg, DWRITE_TEXT_ALIGNMENT_CENTER);

            D2D1_RECT_F box = D2D1::RectF(q.left + 12.0f, q.top + 58.0f, q.right - 12.0f, q.bottom - 44.0f);
            if (br) {
                br->SetColor(g_is.Soft(18.0f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(box, 14.0f, 14.0f), br.Get());
            }

            if (g_is.lyrics.loading) {
                DrawTextBox(dc, g_is.fmtUi12.Get(), L"Поиск текста песни…", box, dim, DWRITE_TEXT_ALIGNMENT_CENTER);
            } else if (!g_is.lyrics.found || g_is.lyrics.lines.empty()) {
                DrawTextBox(dc, g_is.fmtUi12.Get(), L"Текст для этого трека не найден", box, dim, DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                const float lineH = 24.0f;
                const int nLines = static_cast<int>(g_is.lyrics.lines.size());
                const float targetIdx = (activeLyricIdx >= 0) ? static_cast<float>(activeLyricIdx) : 0.0f;
                const float targetY = std::clamp(targetIdx * lineH + g_is.lyricsManualOff, 0.0f, std::max(0.0f, (nLines - 1) * lineH));
                g_is.lyricsScrollY += (targetY - g_is.lyricsScrollY) * 0.18f;

                ComPtr<ID2D1Layer> lLayer;
                if (SUCCEEDED(dc->CreateLayer(&lLayer))) {
                    dc->PushLayer(D2D1::LayerParameters(box), lLayer.Get());
                    const float midY = (box.top + box.bottom) * 0.5f;
                    int clickSlot = 0;
                    static constexpr const char* kLyrSeekIds[8] = {
                        "lseek_0", "lseek_1", "lseek_2", "lseek_3", "lseek_4", "lseek_5", "lseek_6", "lseek_7"
                    };
                    for (int li = 0; li < nLines; ++li) {
                        const float ly = midY + li * lineH - g_is.lyricsScrollY - lineH * 0.5f;
                        if (ly + lineH < box.top - 4.0f || ly > box.bottom + 4.0f) continue;
                        D2D1_RECT_F lr = D2D1::RectF(box.left + 8.0f, ly, box.right - 8.0f, ly + lineH);
                        const bool isAct = (li == activeLyricIdx);
                        if (isAct && br) {
                            br->SetColor(WithAlpha(accentCol, 0.18f));
                            dc->FillRoundedRectangle(D2D1::RoundedRect(lr, 8.0f, 8.0f), br.Get());
                        }
                        if (interactive && g_is.lyrics.synced && g_is.media.canSeek && clickSlot < 8 &&
                            lr.top >= box.top && lr.bottom <= box.bottom) {
                            g_is.lyricSeekSecs[clickSlot] = std::max(0.0, g_is.lyrics.lines[li].timeSec);
                            g_is.buttons.push_back({kLyrSeekIds[clickSlot], lr});
                            ++clickSlot;
                        }
                        D2D1_COLOR_F lcol = isAct ? fg : WithAlpha(fg, 0.44f);
                        DrawTextBox(dc, isAct ? g_is.fmtSemi13.Get() : g_is.fmtUi12.Get(),
                                    g_is.lyrics.lines[li].text,
                                    D2D1::RectF(lr.left + 6.0f, lr.top, lr.right - 6.0f, lr.bottom),
                                    lcol, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                    dc->PopLayer();
                }
            }

            // Bottom mini controls + seekbar
            const float by = q.bottom - 22.0f;
            struct MiniBtn { const char* name; float bx; float rad; };
            static constexpr MiniBtn kMini[3] = {{"prev", 28.0f, 13.0f}, {"play", 60.0f, 15.0f}, {"next", 92.0f, 13.0f}};
            for (const auto& mb : kMini) {
                float bx = q.left + mb.bx;
                if (interactive) g_is.buttons.push_back({mb.name, D2D1::RectF(bx - mb.rad, by - mb.rad, bx + mb.rad, by + mb.rad)});
                if (strcmp(mb.name, "play") == 0) {
                    if (br) { br->SetColor(fg); dc->FillEllipse(D2D1::Ellipse({bx, by}, mb.rad, mb.rad), br.Get()); }
                    DrawMediaGlyph(dc, "play", bx, by, g_is.Inv(), g_is.media.playing);
                } else {
                    DrawMediaGlyph(dc, mb.name, bx, by, fg, false);
                }
            }
            D2D1_RECT_F bar = D2D1::RectF(q.left + 120.0f, by - 2.5f, q.right - 56.0f, by + 2.5f);
            bool draggingSeek = (g_is.dragBarId == "seek");
            if (dur > 0.0 && g_is.media.canSeek) {
                if (interactive) {
                    g_is.buttons.push_back({"seek", D2D1::RectF(bar.left - 8.0f, bar.top - 12.0f, bar.right + 8.0f, bar.bottom + 12.0f)});
                    g_is.bars.push_back({"seek", bar});
                }
                if (draggingSeek) pos = g_is.dragBarFrac * dur;
            } else if (dur > 0.0 && interactive) {
                g_is.buttons.push_back({"seek_nosupp", D2D1::RectF(bar.left - 6.0f, bar.top - 10.0f, bar.right + 6.0f, bar.bottom + 10.0f)});
            }
            DrawCometSeekBar(dc, bar, (dur > 0.0) ? static_cast<float>(pos / dur) : 0.0f, fg, draggingSeek);
            if (nowMs < g_is.seekUnsupportedUntilMs && !g_is.media.canSeek) {
                DrawTextBox(dc, g_is.fmtReg11.Get(), L"Нет перемотки", D2D1::RectF(bar.left, by - 17.0f, bar.right, by - 4.0f), dim, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            DrawTextBox(dc, g_is.fmtReg11.Get(), FormatMmSs(pos), D2D1::RectF(bar.right + 6.0f, by - 8.0f, q.right - 10.0f, by + 8.0f), dim);
            return;
        }

        DrawCoverArt(dc, D2D1::RectF(q.left + 16.0f, q.top + 16.0f, q.left + 82.0f, q.top + 82.0f), 16.0f, g_is.coverBmp.Get());
        float tx = q.left + 98.0f, tw = w - 98.0f - 54.0f;
        DrawTextBox(dc, g_is.fmtSemi15.Get(), g_is.media.title, D2D1::RectF(tx, q.top + 18.0f, tx + tw, q.top + 40.0f), fg);
        DrawTextBox(dc, g_is.fmtUi12.Get(), g_is.media.artist, D2D1::RectF(tx, q.top + 42.0f, q.right - 98.0f, q.top + 60.0f), dim);
        DrawEqBars(dc, q.right - 40.0f, q.top + 31.0f, g_is.media.playing, 16.0f, 3.5f, nowMs);

        // "Текст" pill toggle button + live single-line lyric ticker
        D2D1_RECT_F lyrBtn = D2D1::RectF(q.right - 88.0f, q.top + 52.0f, q.right - 14.0f, q.top + 74.0f);
        if (interactive) g_is.buttons.push_back({"lyrics", lyrBtn});
        if (br) {
            br->SetColor(g_is.lyrics.found ? WithAlpha(accentCol, 0.22f) : g_is.Soft(28.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(lyrBtn, 11.0f, 11.0f), br.Get());
            if (g_is.lyrics.found) {
                br->SetColor(WithAlpha(accentCol, 0.65f));
                dc->FillEllipse(D2D1::Ellipse({lyrBtn.left + 12.0f, (lyrBtn.top + lyrBtn.bottom) * 0.5f}, 2.5f, 2.5f), br.Get());
            }
        }
        DrawTextBox(dc, g_is.fmtReg11.Get(), g_is.lyrics.loading ? L"…" : L"Текст",
                    D2D1::RectF(lyrBtn.left + (g_is.lyrics.found ? 12.0f : 0.0f), lyrBtn.top, lyrBtn.right, lyrBtn.bottom),
                    g_is.lyrics.found ? fg : dim, DWRITE_TEXT_ALIGNMENT_CENTER);

        if (activeLyricIdx >= 0 && activeLyricIdx < static_cast<int>(g_is.lyrics.lines.size())) {
            DrawTextBox(dc, g_is.fmtReg11.Get(), L"♪ " + g_is.lyrics.lines[activeLyricIdx].text,
                        D2D1::RectF(tx, q.top + 66.0f, q.right - 96.0f, q.top + 86.0f),
                        WithAlpha(accentCol, 0.92f));
        }

        D2D1_RECT_F bar = D2D1::RectF(q.left + 58.0f, q.top + 104.0f, q.right - 58.0f, q.top + 109.0f);
        bool draggingSeek = (g_is.dragBarId == "seek");
        if (dur > 0.0 && g_is.media.canSeek) {
            if (interactive) {
                g_is.buttons.push_back({"seek", D2D1::RectF(bar.left - 10.0f, bar.top - 13.0f, bar.right + 10.0f, bar.bottom + 13.0f)});
                g_is.bars.push_back({"seek", bar});
            }
            if (draggingSeek) pos = g_is.dragBarFrac * dur;
        } else if (dur > 0.0 && interactive) {
            g_is.buttons.push_back({"seek_nosupp", D2D1::RectF(bar.left - 8.0f, bar.top - 12.0f, bar.right + 8.0f, bar.bottom + 12.0f)});
        }
        DrawCometSeekBar(dc, bar, (dur > 0.0) ? static_cast<float>(pos / dur) : 0.0f, fg, draggingSeek);
        if (nowMs < g_is.seekUnsupportedUntilMs && !g_is.media.canSeek) {
            DrawTextBox(dc, g_is.fmtReg11.Get(), L"Плеер не поддерживает перемотку по API",
                        D2D1::RectF(bar.left, bar.top - 16.0f, bar.right, bar.top - 2.0f),
                        HexCol(kColOrange), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        float barCy = (bar.top + bar.bottom) * 0.5f;
        DrawTextBox(dc, g_is.fmtReg11.Get(), FormatMmSs(pos), D2D1::RectF(q.left + 12.0f, barCy - 8.0f, q.left + 52.0f, barCy + 8.0f), dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawTextBox(dc, g_is.fmtReg11.Get(), FormatMmSs(dur), D2D1::RectF(bar.right + 6.0f, barCy - 8.0f, bar.right + 46.0f, barCy + 8.0f), dim);

        float by = q.bottom - 26.0f;
        struct BtnSpec { const char* name; float dx; float rad; };
        static constexpr BtnSpec kBtns[5] = {{"shuffle", -118.0f, 15.0f}, {"prev", -60.0f, 19.0f}, {"play", 0.0f, 22.0f}, {"next", 60.0f, 19.0f}, {"repeat", 118.0f, 15.0f}};
        for (const auto& b : kBtns) {
            if ((strcmp(b.name, "shuffle") == 0 && !g_is.media.canShuffle) ||
                (strcmp(b.name, "repeat") == 0 && !g_is.media.canRepeat)) continue;
            float bx = cx + b.dx;
            if (interactive) g_is.buttons.push_back({b.name, D2D1::RectF(bx - b.rad, by - b.rad, bx + b.rad, by + b.rad)});
            if (strcmp(b.name, "play") == 0) {
                if (br) { br->SetColor(fg); dc->FillEllipse(D2D1::Ellipse({bx, by}, b.rad, b.rad), br.Get()); }
                DrawMediaGlyph(dc, "play", bx, by, g_is.Inv(), g_is.media.playing);
            } else if (strcmp(b.name, "shuffle") == 0 || strcmp(b.name, "repeat") == 0) {
                bool on = (strcmp(b.name, "shuffle") == 0) ? g_is.media.shuffle : (g_is.media.repeat > 0);
                D2D1_COLOR_F col = on ? HexCol(kColGreen) : dim;
                DrawModeGlyph(dc, b.name, bx, by, col, (strcmp(b.name, "repeat") == 0 && g_is.media.repeat == 1));
                if (on && br) { br->SetColor(HexCol(kColGreen)); dc->FillEllipse(D2D1::Ellipse({bx, by + 11.0f}, 1.6f, 1.6f), br.Get()); }
            } else {
                DrawMediaGlyph(dc, b.name, bx, by, fg, false);
            }
        }
        return;
    }

    if (kind == ViewKind::Call) {
        if (!g_is.sense.call.active) return;
        D2D1_COLOR_F ac = HexCol(g_is.sense.call.accent);
        const bool isDiscord = (g_is.sense.call.exeBase.rfind(L"discord", 0) == 0);
        const bool micMuted = g_is.sense.call.micMuted;
        float me = micMuted ? 0.0f : g_is.lvlMe;
        float them = g_is.lvlThem;
        D2D1_COLOR_F bars = g_is.dark ? AdjustLightness(ac, 1.3f) : ac;
        D2D1_COLOR_F meBars = micMuted ? HexCol(kColHangup, 0.55f) : bars;
        std::wstring timeStr = FormatMmSs(std::max(0.0, NowUnixSec() - g_is.sense.call.sinceUnix));
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(ac, &br);

        if (big != 1) {
            float mx = q.left + 20.0f;
            if (me > 0.05f && br) {
                br->SetColor(WithAlpha(ac, 0.35f * me));
                dc->FillEllipse(D2D1::Ellipse({mx, cy}, 11.0f + 3.5f * me, 11.0f + 3.5f * me), br.Get());
            }
            if (br) { br->SetColor(ac); dc->FillEllipse(D2D1::Ellipse({mx, cy}, 11.0f, 11.0f), br.Get()); }
            if (isDiscord) DrawDiscordGlyph(dc, mx, cy, D2D1::ColorF(1, 1, 1, 1), ac, 0.58f);
            else DrawPhoneGlyph(dc, mx, cy, D2D1::ColorF(1, 1, 1, 1), 0.72f, -135.0f);
            DrawTextBox(dc, g_is.fmtNum13.Get(), timeStr, D2D1::RectF(q.left + 40.0f, q.top, q.left + 130.0f, q.bottom), fg);
            DrawVoiceBars(dc, q.right - 38.0f, cy, them, bars, 4, 14.0f, nowMs);
            return;
        }
        float mx = q.left + 44.0f;
        if (me > 0.05f && br) {
            br->SetColor(WithAlpha(ac, 0.30f * me));
            dc->FillEllipse(D2D1::Ellipse({mx, cy}, 24.0f + 6.5f * me, 24.0f + 6.5f * me), br.Get());
        }
        if (br) { br->SetColor(ac); dc->FillEllipse(D2D1::Ellipse({mx, cy}, 24.0f, 24.0f), br.Get()); }
        if (isDiscord) DrawDiscordGlyph(dc, mx, cy, D2D1::ColorF(1, 1, 1, 1), ac, 1.25f);
        else DrawPhoneGlyph(dc, mx, cy, D2D1::ColorF(1, 1, 1, 1), 1.55f, -135.0f);

        DrawTextBox(dc, g_is.fmtUi12.Get(), L"Звонок · " + g_is.sense.call.appName,
                    D2D1::RectF(q.left + 78.0f, q.top + 18.0f, q.left + 184.0f, q.top + 36.0f), dim);
        DrawTextBox(dc, (timeStr.size() <= 5) ? g_is.fmtNum34.Get() : g_is.fmtNum17.Get(), timeStr,
                    D2D1::RectF(q.left + 76.0f, q.top + 36.0f, q.left + 182.0f, q.top + 82.0f), fg);

        std::wstring myNick = g_is.sense.call.myName.empty() ? L"Вы" : g_is.sense.call.myName;
        std::wstring otherNick = g_is.sense.call.otherName.empty() ? L"Собеседник" : g_is.sense.call.otherName;
        DrawTextBox(dc, g_is.fmtReg11.Get(), myNick,
                    D2D1::RectF(q.left + 178.0f, q.top + 30.0f, q.right - 172.0f, q.top + 46.0f),
                    micMuted ? HexCol(kColHangup, 0.9f) : dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawVoiceBars(dc, q.right - 166.0f, q.top + 38.0f, me, meBars, 5, 16.0f, nowMs);
        DrawTextBox(dc, g_is.fmtReg11.Get(), otherNick,
                    D2D1::RectF(q.left + 178.0f, q.top + 54.0f, q.right - 172.0f, q.top + 70.0f),
                    (them > 0.04f) ? fg : dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawVoiceBars(dc, q.right - 166.0f, q.top + 62.0f, them, bars, 5, 16.0f, nowMs);

        D2D1_RECT_F endBtn = D2D1::RectF(q.right - 52.0f, cy - 18.0f, q.right - 16.0f, cy + 18.0f);
        if (interactive) g_is.buttons.push_back({"c_end", endBtn});
        if (br) {
            bool cd = (nowMs < g_is.hangupCooldownMs);
            br->SetColor(HexCol(kColHangup, cd ? 0.45f : 1.0f));
            dc->FillEllipse(D2D1::Ellipse({endBtn.left + 18.0f, cy}, 18.0f, 18.0f), br.Get());
        }
        DrawPhoneGlyph(dc, endBtn.left + 18.0f, cy, D2D1::ColorF(1, 1, 1, 1), 0.92f, 0.0f);

        D2D1_RECT_F muteBtn = D2D1::RectF(q.right - 92.0f, cy - 17.0f, q.right - 58.0f, cy + 17.0f);
        if (interactive) g_is.buttons.push_back({"c_mute", muteBtn});
        if (br) {
            br->SetColor(micMuted ? HexCol(kColHangup, 0.90f) : g_is.Soft(34.0f));
            dc->FillEllipse(D2D1::Ellipse({muteBtn.left + 17.0f, cy}, 17.0f, 17.0f), br.Get());
        }
        DrawMicGlyph(dc, muteBtn.left + 17.0f, cy, micMuted ? D2D1::ColorF(1, 1, 1, 1) : fg, micMuted);

        if (!g_is.sense.call.launchUri.empty()) {
            D2D1_RECT_F openBtn = D2D1::RectF(q.right - 130.0f, cy - 16.0f, q.right - 98.0f, cy + 16.0f);
            if (interactive) g_is.buttons.push_back({"c_open", openBtn});
            float ox = openBtn.left + 16.0f;
            if (br) {
                br->SetColor(g_is.Soft(34.0f));
                dc->FillEllipse(D2D1::Ellipse({ox, cy}, 16.0f, 16.0f), br.Get());
                br->SetColor(fg);
                dc->DrawLine({ox - 4.0f, cy + 4.0f}, {ox + 4.0f, cy - 4.0f}, br.Get(), 2.0f);
                dc->DrawLine({ox - 1.5f, cy - 4.0f}, {ox + 4.0f, cy - 4.0f}, br.Get(), 2.0f);
                dc->DrawLine({ox + 4.0f, cy - 4.0f}, {ox + 4.0f, cy + 1.5f}, br.Get(), 2.0f);
            }
        }
        return;
    }

    if (kind == ViewKind::Privacy) {
        std::wstring who = L"Микрофон";
        if (!g_is.sense.micApps.empty()) {
            who += L" · " + g_is.sense.micApps[0];
            if (g_is.sense.micApps.size() > 1) who += L", +" + std::to_wstring(g_is.sense.micApps.size() - 1);
        }
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(HexCol(kColOrange), &br);
        if (br) {
            float mx = q.left + 22.0f;
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(mx - 3.2f, cy - 8.0f, mx + 3.2f, cy + 3.0f), 3.2f, 3.2f), br.Get());
            DrawArcDeg(dc, mx, cy - 0.5f, 6.0f, 5.5f, 20.0f, 140.0f, HexCol(kColOrange), 1.7f);
            dc->DrawLine({mx, cy + 5.0f}, {mx, cy + 8.0f}, br.Get(), 1.7f);
        }
        DrawTextBox(dc, g_is.fmtSemi13.Get(), who, D2D1::RectF(q.left + 42.0f, q.top, q.right - 16.0f, q.bottom), fg);
        return;
    }

    if (kind == ViewKind::Clock) {
        std::wstring s = FormatHhMm(true);
        if (big != 1) {
            DrawTextBox(dc, g_is.fmtNum17.Get(), s, q, fg, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            float tw = MeasureWidth(g_is.fmtNum17.Get(), s);
            DrawTextBox(dc, g_is.fmtNum17.Get(), s, D2D1::RectF(q.left + 20.0f, q.top, q.left + 24.0f + tw, q.bottom), fg);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), FormatDateRu(), D2D1::RectF(q.left + 30.0f + tw, q.top, q.right - 20.0f, q.bottom), dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        return;
    }

    if (kind == ViewKind::Weather) {
        WeatherSnapshot wx = GetWeatherSnapshot();
        if (!wx.valid) return;
        wchar_t tbuf[16]{}; _snwprintf_s(tbuf, _TRUNCATE, L"%+d°", wx.tempC);
        if (big != 1) {
            DrawWeatherIcon(dc, wx.wmoCode, wx.isDay, q.left + 10.0f, cy - 12.0f, 24.0f);
            DrawTextBox(dc, g_is.fmtSemi15.Get(), tbuf, D2D1::RectF(q.left + 38.0f, q.top, q.right - 10.0f, q.bottom), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
            return;
        }
        float x0 = q.left + 22.0f, top = q.top + 14.0f;
        DrawWeatherIcon(dc, wx.wmoCode, wx.isDay, x0, top + 2.0f, 50.0f);
        float tw = MeasureWidth(g_is.fmtNum34.Get(), tbuf);
        DrawTextBox(dc, g_is.fmtNum34.Get(), tbuf, D2D1::RectF(x0 + 60.0f, top, x0 + 68.0f + tw, top + 54.0f), fg);
        float tx = x0 + 74.0f + tw, ww = q.right - 22.0f - tx;
        DrawTextBox(dc, g_is.fmtSemi13.Get(), wx.conditionText, D2D1::RectF(tx, top + 6.0f, tx + ww, top + 26.0f), fg);
        wchar_t line2[96]{};
        if (wx.hasHiLo) _snwprintf_s(line2, _TRUNCATE, L"↑%+d° ↓%+d° · ощущается %+d°", wx.hiC, wx.loC, wx.feelsLikeC);
        else _snwprintf_s(line2, _TRUNCATE, L"ощущается %+d° · ветер %.1f м/с", wx.feelsLikeC, wx.windMs);
        DrawTextBox(dc, g_is.fmtReg11.Get(), line2, D2D1::RectF(tx, top + 28.0f, tx + ww, top + 46.0f), dim);
        DrawTextBox(dc, g_is.fmtReg11.Get(), wx.city, D2D1::RectF(tx, top + 44.0f, tx + ww, top + 60.0f), dim);

        if (!wx.hours.empty()) {
            float sy = q.top + 82.0f;
            D2D1_RECT_F strip = D2D1::RectF(q.left + 14.0f, sy - 6.0f, q.right - 14.0f, q.bottom - 6.0f);
            ComPtr<ID2D1SolidColorBrush> br;
            dc->CreateSolidColorBrush(g_is.Soft(16.0f), &br);
            if (br) dc->FillRoundedRectangle(D2D1::RoundedRect(strip, 18.0f, 18.0f), br.Get());
            size_t cnt = std::min<size_t>(6, wx.hours.size());
            float step = (strip.right - strip.left) / static_cast<float>(cnt);
            for (size_t i = 0; i < cnt; ++i) {
                const auto& hp = wx.hours[i];
                float hcx = strip.left + step * (static_cast<float>(i) + 0.5f);
                DrawTextBox(dc, g_is.fmtReg11.Get(), hp.timeStr, D2D1::RectF(hcx - 28.0f, sy, hcx + 28.0f, sy + 14.0f), dim, DWRITE_TEXT_ALIGNMENT_CENTER);
                DrawWeatherIcon(dc, hp.wmoCode, hp.isDay, hcx - 11.0f, sy + 16.0f, 22.0f);
                wchar_t hb[16]{}; _snwprintf_s(hb, _TRUNCATE, L"%+d°", hp.tempC);
                DrawTextBox(dc, g_is.fmtNum13.Get(), hb, D2D1::RectF(hcx - 28.0f, sy + 40.0f, hcx + 28.0f, sy + 56.0f), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
                if (hp.precipProb > 0) {
                    wchar_t pb[16]{}; _snwprintf_s(pb, _TRUNCATE, L"%d%%", hp.precipProb);
                    DrawTextBox(dc, g_is.fmtReg11.Get(), pb, D2D1::RectF(hcx - 28.0f, sy + 56.0f, hcx + 28.0f, sy + 68.0f), HexCol(kColSky), DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            }
        }
        return;
    }

    if (kind == ViewKind::Stats) {
        D2D1_COLOR_F stCol = (g_is.stats.gpuTemp >= 75) ? HexCol(kColHangup)
                           : ((g_is.stats.gpuTemp >= 65) ? HexCol(kColOrange) : HexCol(kColGreen));
        wchar_t s1[48]{}, s2[48]{};
        if (g_is.stats.gpuTemp > 0 && g_is.stats.pingMs >= 0) {
            _snwprintf_s(s1, _TRUNCATE, L"%d° · %dms", g_is.stats.gpuTemp, g_is.stats.pingMs);
        } else if (g_is.stats.gpuTemp > 0) {
            _snwprintf_s(s1, _TRUNCATE, L"GPU %d°", g_is.stats.gpuTemp);
        } else if (g_is.stats.pingMs >= 0) {
            _snwprintf_s(s1, _TRUNCATE, L"%d ms", g_is.stats.pingMs);
        } else {
            _snwprintf_s(s1, _TRUNCATE, L"CPU %d%%", g_is.stats.cpuPct);
        }
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(stCol, &br);
        if (br) dc->FillEllipse(D2D1::Ellipse({q.left + 16.0f, cy}, 3.5f, 3.5f), br.Get());
        if (big != 1) {
            DrawTextBox(dc, g_is.fmtNum13.Get(), s1, D2D1::RectF(q.left + 26.0f, q.top, q.right - 10.0f, q.bottom), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            _snwprintf_s(s2, _TRUNCATE, L"CPU %d%% · GPU %s · %s",
                         g_is.stats.cpuPct,
                         g_is.stats.gpuTemp > 0 ? (std::to_wstring(g_is.stats.gpuTemp) + L"°").c_str() : L"—",
                         g_is.stats.pingMs >= 0 ? (std::to_wstring(g_is.stats.pingMs) + L"ms").c_str() : L"—");
            DrawTextBox(dc, g_is.fmtNum13.Get(), s2, D2D1::RectF(q.left + 26.0f, q.top, q.right - 12.0f, q.bottom), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        return;
    }

    if (kind == ViewKind::Note) {
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(HexCol(kColGold), &br);
        if (br) dc->FillEllipse(D2D1::Ellipse({q.left + 16.0f, cy}, 4.0f, 4.0f), br.Get());
        if (big != 1) {
            DrawTextBox(dc, g_is.fmtSemi13.Get(), g_is.pinnedNote, D2D1::RectF(q.left + 26.0f, q.top, q.right - 12.0f, q.bottom), fg);
        } else {
            DrawTextBox(dc, g_is.fmtSemi13.Get(), g_is.pinnedNote, D2D1::RectF(q.left + 28.0f, q.top, q.right - 118.0f, q.bottom), fg);
            D2D1_RECT_F editBtn = D2D1::RectF(q.right - 110.0f, cy - 11.0f, q.right - 46.0f, cy + 11.0f);
            D2D1_RECT_F clrBtn = D2D1::RectF(q.right - 40.0f, cy - 11.0f, q.right - 12.0f, cy + 11.0f);
            if (interactive) {
                g_is.buttons.push_back({"note_edit", editBtn});
                g_is.buttons.push_back({"note_clear", clrBtn});
            }
            DrawMiniChip(dc, editBtn, L"Изм.", g_is.Soft(28.0f), g_is.Soft(55.0f), fg);
            DrawMiniChip(dc, clrBtn, L"×", g_is.Soft(28.0f), g_is.Soft(55.0f), dim);
        }
        return;
    }

    if (kind == ViewKind::Download) {
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(HexCol(kColSky), &br);
        float dx = q.left + 18.0f;
        if (br) {
            dc->DrawLine({dx, cy - 6.0f}, {dx, cy + 4.0f}, br.Get(), 1.8f);
            dc->DrawLine({dx - 4.0f, cy + 0.5f}, {dx, cy + 5.0f}, br.Get(), 1.8f);
            dc->DrawLine({dx + 4.0f, cy + 0.5f}, {dx, cy + 5.0f}, br.Get(), 1.8f);
        }
        wchar_t val[32]{};
        if (g_is.dl.hasPct) _snwprintf_s(val, _TRUNCATE, L"%d%%", static_cast<int>(std::lround(g_is.dl.pct * 100.0f)));
        else if (g_is.dl.mbPerSec > 0.05) _snwprintf_s(val, _TRUNCATE, L"%.1f MB/s", g_is.dl.mbPerSec);
        else wcscpy_s(val, L"Загрузка");
        if (big != 1) {
            DrawTextBox(dc, g_is.fmtNum13.Get(), val, D2D1::RectF(q.left + 32.0f, q.top, q.right - 10.0f, q.bottom), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            DrawTextBox(dc, g_is.fmtSemi13.Get(), g_is.dl.label.empty() ? L"Загрузка файла" : g_is.dl.label,
                        D2D1::RectF(q.left + 34.0f, q.top, q.right - 84.0f, q.bottom), fg);
            DrawTextBox(dc, g_is.fmtNum13.Get(), val, D2D1::RectF(q.right - 80.0f, q.top, q.right - 12.0f, q.bottom), HexCol(kColSky), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        return;
    }

    if (kind == ViewKind::Toast) {
        const auto& t = g_is.toast;
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(fg, &br);
        if (!br) return;

        if (t.kind == ToastKind::Volume) {
            // Vector speaker icon
            float sx = q.left + 22.0f;
            ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
            if (fac) {
                ComPtr<ID2D1PathGeometry> pg; ComPtr<ID2D1GeometrySink> sk;
                if (SUCCEEDED(fac->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
                    sk->BeginFigure({sx - 8.0f, cy - 3.0f}, D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine({sx - 4.5f, cy - 3.0f}); sk->AddLine({sx + 0.5f, cy - 7.5f});
                    sk->AddLine({sx + 0.5f, cy + 7.5f}); sk->AddLine({sx - 4.5f, cy + 3.0f});
                    sk->AddLine({sx - 8.0f, cy + 3.0f}); sk->EndFigure(D2D1_FIGURE_END_CLOSED); sk->Close();
                    br->SetColor(fg); dc->FillGeometry(pg.Get(), br.Get());
                }
            }
            if (t.muted || t.value01 <= 0.005f) {
                br->SetColor(fg);
                dc->DrawLine({sx + 4.0f, cy - 3.5f}, {sx + 11.0f, cy + 3.5f}, br.Get(), 1.8f);
                dc->DrawLine({sx + 4.0f, cy + 3.5f}, {sx + 11.0f, cy - 3.5f}, br.Get(), 1.8f);
            } else {
                if (t.value01 > 0.02f) DrawArcDeg(dc, sx + 0.5f, cy, 4.5f, 4.5f, -50.0f, 100.0f, fg, 1.7f);
                if (t.value01 > 0.50f) DrawArcDeg(dc, sx + 0.5f, cy, 8.5f, 8.5f, -50.0f, 100.0f, fg, 1.7f);
            }

            D2D1_RECT_F b = D2D1::RectF(q.left + 46.0f, cy - 3.0f, q.right - 56.0f, cy + 3.0f);
            if (interactive) {
                g_is.buttons.push_back({"vol", D2D1::RectF(b.left - 6.0f, b.top - 12.0f, b.right + 6.0f, b.bottom + 12.0f)});
                g_is.bars.push_back({"vol", b});
            }
            br->SetColor(g_is.Soft(46.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(b, 3.0f, 3.0f), br.Get());
            float curVal = (g_is.dragBarId == "vol") ? g_is.dragBarFrac : t.value01;
            if (!t.muted && curVal > 0.005f) {
                float fw = std::max(6.0f, (b.right - b.left) * std::clamp(curVal, 0.0f, 1.0f));
                br->SetColor(fg);
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left, b.top, b.left + fw, b.bottom), 3.0f, 3.0f), br.Get());
            }
            wchar_t pb[16]{};
            if (t.muted) wcscpy_s(pb, L"—");
            else _snwprintf_s(pb, _TRUNCATE, L"%d", static_cast<int>(std::lround(curVal * 100.0f)));
            DrawTextBox(dc, g_is.fmtNum13.Get(), pb, D2D1::RectF(q.right - 52.0f, q.top, q.right - 14.0f, q.bottom),
                        t.muted ? dim : fg, DWRITE_TEXT_ALIGNMENT_TRAILING);
            return;
        }
        if (t.kind == ToastKind::Clip) {
            D2D1_COLOR_F bl = HexCol(kColBlue);
            if (g_is.toastThumbBmp) {
                DrawCoverArt(dc, D2D1::RectF(q.left + 6.0f, q.top + 6.0f, q.left + 30.0f, q.top + 30.0f), 7.0f, g_is.toastThumbBmp.Get());
            } else {
                float cx0 = q.left + 20.0f;
                br->SetColor(bl);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx0 - 6.5f, cy - 7.0f, cx0 + 6.5f, cy + 8.0f), 2.5f, 2.5f), br.Get(), 1.7f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx0 - 3.5f, cy - 9.0f, cx0 + 3.5f, cy - 5.0f), 1.5f, 1.5f), br.Get());
                dc->DrawLine({cx0 - 3.0f, cy + 0.5f}, {cx0 - 0.5f, cy + 3.0f}, br.Get(), 1.7f);
                dc->DrawLine({cx0 - 0.5f, cy + 3.0f}, {cx0 + 3.5f, cy - 2.0f}, br.Get(), 1.7f);
            }
            std::wstring head = L"Скопировано";
            float hw = MeasureWidth(g_is.fmtSemi13.Get(), head);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), head, D2D1::RectF(q.left + 42.0f, q.top, q.left + 45.0f + hw, q.bottom), fg);
            if (!t.body.empty()) {
                DrawTextBox(dc, g_is.fmtUi12.Get(), t.body, D2D1::RectF(q.left + 52.0f + hw, q.top, q.right - 14.0f, q.bottom), dim);
            }
            return;
        }
        if (t.kind == ToastKind::Shot) {
            float th = h - 20.0f;
            float tw = (t.shotH > 0) ? std::min(126.0f, th * static_cast<float>(t.shotW) / static_cast<float>(t.shotH)) : th;
            D2D1_RECT_F picRc = D2D1::RectF(q.left + 12.0f, q.top + 10.0f, q.left + 12.0f + tw, q.top + 10.0f + th);
            DrawCoverArt(dc, picRc, 12.0f, g_is.toastThumbBmp.Get());
            float tx = picRc.right + 14.0f;
            DrawTextBox(dc, g_is.fmtSemi13.Get(), L"Снимок экрана", D2D1::RectF(tx, q.top + 10.0f, q.right - 16.0f, q.top + 30.0f), fg);
            wchar_t dims[32]{}; _snwprintf_s(dims, _TRUNCATE, L"%u × %u · в буфере", t.shotW, t.shotH);
            DrawTextBox(dc, g_is.fmtReg11.Get(), dims, D2D1::RectF(tx, q.top + 32.0f, q.right - 16.0f, q.top + 48.0f), dim);
            D2D1_RECT_F openB = D2D1::RectF(tx, q.bottom - 30.0f, tx + 76.0f, q.bottom - 10.0f);
            D2D1_RECT_F closeB = D2D1::RectF(openB.right + 8.0f, q.bottom - 30.0f, openB.right + 34.0f, q.bottom - 10.0f);
            if (interactive) {
                g_is.buttons.push_back({"shot_open", openB});
                g_is.buttons.push_back({"toast_close", closeB});
            }
            DrawMiniChip(dc, openB, L"Открыть", g_is.Soft(34.0f), g_is.Soft(64.0f), fg);
            DrawMiniChip(dc, closeB, L"×", g_is.Soft(24.0f), g_is.Soft(48.0f), dim);
            return;
        }
        if (t.kind == ToastKind::Caps) {
            D2D1_COLOR_F col = t.flag ? HexCol(kColBlue) : fg;
            float kx = q.left + 22.0f;
            br->SetColor(col);
            dc->DrawLine({kx, cy - 8.0f}, {kx + 6.5f, cy - 1.5f}, br.Get(), 1.7f);
            dc->DrawLine({kx, cy - 8.0f}, {kx - 6.5f, cy - 1.5f}, br.Get(), 1.7f);
            dc->DrawLine({kx - 3.0f, cy - 1.5f}, {kx - 3.0f, cy + 3.0f}, br.Get(), 1.7f);
            dc->DrawLine({kx + 3.0f, cy - 1.5f}, {kx + 3.0f, cy + 3.0f}, br.Get(), 1.7f);
            dc->DrawLine({kx - 3.0f, cy + 3.0f}, {kx + 3.0f, cy + 3.0f}, br.Get(), 1.7f);
            dc->DrawLine({kx - 3.5f, cy + 7.0f}, {kx + 3.5f, cy + 7.0f}, br.Get(), 1.7f);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), L"Caps Lock", D2D1::RectF(q.left + 44.0f, q.top, q.left + 136.0f, q.bottom), fg);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.flag ? L"вкл" : L"выкл", D2D1::RectF(q.right - 64.0f, q.top, q.right - 14.0f, q.bottom), t.flag ? HexCol(kColBlue) : dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
            return;
        }
        if (t.kind == ToastKind::Layout) {
            D2D1_RECT_F badge = D2D1::RectF(q.left + 10.0f, cy - 11.0f, q.left + 52.0f, cy + 11.0f);
            br->SetColor(g_is.Soft(40.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(badge, 8.0f, 8.0f), br.Get());
            DrawTextBox(dc, g_is.fmtNum13.Get(), t.code, badge, fg, DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.body, D2D1::RectF(badge.right + 12.0f, q.top, q.right - 14.0f, q.bottom), fg);
            return;
        }
        if (t.kind == ToastKind::Device) {
            float hx = q.left + 22.0f;
            DrawArcDeg(dc, hx, cy, 8.0f, 8.0f, 180.0f, 180.0f, HexCol(kColBlue), 1.8f);
            br->SetColor(HexCol(kColBlue));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hx - 9.0f, cy - 1.0f, hx - 4.5f, cy + 7.0f), 2.0f, 2.0f), br.Get());
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hx + 4.5f, cy - 1.0f, hx + 9.0f, cy + 7.0f), 2.0f, 2.0f), br.Get());
            DrawTextBox(dc, g_is.fmtSemi13.Get(), L"Звук: " + t.body, D2D1::RectF(q.left + 44.0f, q.top, q.right - 14.0f, q.bottom), fg);
            return;
        }
        if (t.kind == ToastKind::Weather) {
            DrawWeatherIcon(dc, t.isSnow ? 73 : 63, false, q.left + 10.0f, cy - 11.0f, 22.0f);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.body, D2D1::RectF(q.left + 44.0f, q.top, q.right - 48.0f, q.bottom), fg);
            wchar_t tb[16]{}; _snwprintf_s(tb, _TRUNCATE, L"%+d°", t.tempC);
            DrawTextBox(dc, g_is.fmtNum13.Get(), tb, D2D1::RectF(q.right - 56.0f, q.top, q.right - 14.0f, q.bottom), dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
            return;
        }
        if (t.kind == ToastKind::Setting) {
            D2D1_COLOR_F col = t.flag ? HexCol(kColGreen) : HexCol(kColSky);
            float ix = q.left + 20.0f;
            br->SetColor(WithAlpha(col, 0.22f));
            dc->FillEllipse(D2D1::Ellipse({ix, cy}, 10.5f, 10.5f), br.Get());
            br->SetColor(col);
            if (t.flag) {
                dc->DrawLine({ix - 4.2f, cy + 0.2f}, {ix - 1.2f, cy + 3.4f}, br.Get(), 1.9f);
                dc->DrawLine({ix - 1.2f, cy + 3.4f}, {ix + 4.8f, cy - 3.4f}, br.Get(), 1.9f);
            } else {
                dc->DrawEllipse(D2D1::Ellipse({ix, cy}, 3.6f, 3.6f), br.Get(), 1.7f);
                for (int k = 0; k < 6; ++k) {
                    float a = k * 1.0471975f;
                    dc->DrawLine({ix + cosf(a) * 4.8f, cy + sinf(a) * 4.8f},
                                 {ix + cosf(a) * 6.8f, cy + sinf(a) * 6.8f}, br.Get(), 1.5f);
                }
            }
            float valW = std::min(126.0f, MeasureWidth(g_is.fmtSemi13.Get(), t.body) + 8.0f);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.title, D2D1::RectF(q.left + 38.0f, q.top, q.right - valW - 18.0f, q.bottom), fg);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.body, D2D1::RectF(q.right - valW - 14.0f, q.top, q.right - 14.0f, q.bottom), col, DWRITE_TEXT_ALIGNMENT_TRAILING);
            return;
        }
        if (t.kind == ToastKind::Notif) {
            D2D1_COLOR_F col = HexCol(t.color);
            float acy = q.top + 36.0f;
            float acx = q.left + 36.0f;
            br->SetColor(col);
            dc->FillEllipse(D2D1::Ellipse({acx, acy}, 21.0f, 21.0f), br.Get());
            std::wstring ini = t.title.empty() ? L"?" : std::wstring(1, static_cast<wchar_t>(towupper(t.title[0])));
            DrawTextBox(dc, g_is.fmtNum17.Get(), ini, D2D1::RectF(acx - 21.0f, acy - 21.0f, acx + 21.0f, acy + 21.0f), D2D1::ColorF(1, 1, 1, 1), DWRITE_TEXT_ALIGNMENT_CENTER);
            dc->FillEllipse(D2D1::Ellipse({acx + 15.0f, acy + 15.0f}, 5.5f, 5.5f), br.Get());
            br->SetColor(D2D1::ColorF(0, 0, 0, 140.0f / 255.0f));
            dc->DrawEllipse(D2D1::Ellipse({acx + 15.0f, acy + 15.0f}, 5.5f, 5.5f), br.Get(), 2.0f);

            float x = q.left + 68.0f;
            float aw = MeasureWidth(g_is.fmtReg11.Get(), t.app) + 4.0f;
            DrawTextBox(dc, g_is.fmtReg11.Get(), t.app, D2D1::RectF(q.right - 16.0f - aw, q.top + 11.0f, q.right - 16.0f, q.top + 29.0f), dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.title, D2D1::RectF(x, q.top + 11.0f, q.right - 22.0f - aw, q.top + 31.0f), fg);
            DrawTextBox(dc, g_is.fmtUi12.Get(), t.body, D2D1::RectF(x, q.top + 32.0f, q.right - 16.0f, q.top + 52.0f), dim);

            float cx0 = x;
            if (!t.replyId.empty()) {
                D2D1_RECT_F repB = D2D1::RectF(cx0, q.bottom - 26.0f, cx0 + 76.0f, q.bottom - 6.0f);
                D2D1_RECT_F rdB = D2D1::RectF(repB.right + 6.0f, q.bottom - 26.0f, repB.right + 74.0f, q.bottom - 6.0f);
                D2D1_RECT_F clsB = D2D1::RectF(rdB.right + 6.0f, q.bottom - 26.0f, rdB.right + 74.0f, q.bottom - 6.0f);
                if (interactive) {
                    g_is.buttons.push_back({"n_reply", repB});
                    g_is.buttons.push_back({"n_read", rdB});
                    g_is.buttons.push_back({"toast_close", clsB});
                }
                DrawMiniChip(dc, repB, L"Ответить", WithAlpha(col, 0.28f), col, fg);
                DrawMiniChip(dc, rdB, L"Прочит.", g_is.Soft(26.0f), g_is.Soft(52.0f), fg);
                DrawMiniChip(dc, clsB, L"× Скрыть", g_is.Soft(22.0f), g_is.Soft(48.0f), dim);
            } else if (!t.copyText.empty()) {
                D2D1_RECT_F cpB = D2D1::RectF(cx0, q.bottom - 26.0f, cx0 + 90.0f, q.bottom - 6.0f);
                D2D1_RECT_F opB = D2D1::RectF(cpB.right + 6.0f, q.bottom - 26.0f, cpB.right + 78.0f, q.bottom - 6.0f);
                D2D1_RECT_F clsB = D2D1::RectF(opB.right + 6.0f, q.bottom - 26.0f, opB.right + 74.0f, q.bottom - 6.0f);
                if (interactive) {
                    g_is.buttons.push_back({"n_copy", cpB});
                    g_is.buttons.push_back({"n_open", opB});
                    g_is.buttons.push_back({"toast_close", clsB});
                }
                DrawMiniChip(dc, cpB, L"Копировать", WithAlpha(col, 0.28f), col, fg);
                DrawMiniChip(dc, opB, L"Открыть", g_is.Soft(30.0f), g_is.Soft(58.0f), fg);
                DrawMiniChip(dc, clsB, L"× Скрыть", g_is.Soft(22.0f), g_is.Soft(48.0f), dim);
            } else if (!t.link.empty()) {
                D2D1_RECT_F opB = D2D1::RectF(cx0, q.bottom - 26.0f, cx0 + 80.0f, q.bottom - 6.0f);
                D2D1_RECT_F clsB = D2D1::RectF(opB.right + 6.0f, q.bottom - 26.0f, opB.right + 80.0f, q.bottom - 6.0f);
                if (interactive) {
                    g_is.buttons.push_back({"n_open", opB});
                    g_is.buttons.push_back({"toast_close", clsB});
                }
                DrawMiniChip(dc, opB, L"Открыть", WithAlpha(col, 0.25f), col, fg);
                DrawMiniChip(dc, clsB, L"× Скрыть", g_is.Soft(24.0f), g_is.Soft(48.0f), fg);
            } else {
                D2D1_RECT_F clsB = D2D1::RectF(cx0, q.bottom - 26.0f, cx0 + 132.0f, q.bottom - 6.0f);
                if (interactive) {
                    g_is.buttons.push_back({"toast_close", clsB});
                }
                DrawMiniChip(dc, clsB, L"× Скрыть уведомление", g_is.Soft(26.0f), g_is.Soft(52.0f), fg);
            }
            return;
        }
        if (t.kind == ToastKind::Translate) {
            D2D1_COLOR_F sk = HexCol(kColSky);
            DrawTextBox(dc, g_is.fmtReg11.Get(), t.app.empty() ? L"Перевод" : t.app, D2D1::RectF(q.left + 16.0f, q.top + 10.0f, q.right - 16.0f, q.top + 26.0f), sk);
            DrawTextBox(dc, g_is.fmtSemi13.Get(), t.body, D2D1::RectF(q.left + 16.0f, q.top + 28.0f, q.right - 16.0f, q.top + 54.0f), fg);
            D2D1_RECT_F cpB = D2D1::RectF(q.left + 16.0f, q.bottom - 27.0f, q.left + 106.0f, q.bottom - 7.0f);
            D2D1_RECT_F pinB = D2D1::RectF(cpB.right + 8.0f, q.bottom - 27.0f, cpB.right + 96.0f, q.bottom - 7.0f);
            D2D1_RECT_F clsB = D2D1::RectF(pinB.right + 8.0f, q.bottom - 27.0f, pinB.right + 32.0f, q.bottom - 7.0f);
            if (interactive) {
                g_is.buttons.push_back({"tr_copy", cpB});
                g_is.buttons.push_back({"tr_pin", pinB});
                g_is.buttons.push_back({"toast_close", clsB});
            }
            DrawMiniChip(dc, cpB, L"Копировать", WithAlpha(sk, 0.25f), sk, fg);
            DrawMiniChip(dc, pinB, L"В заметку", g_is.Soft(26.0f), g_is.Soft(52.0f), fg);
            DrawMiniChip(dc, clsB, L"×", g_is.Soft(22.0f), g_is.Soft(44.0f), dim);
            return;
        }
        if (t.kind == ToastKind::Input) {
            D2D1_COLOR_F ac = (g_is.inlineMode == InlineMode::Reply) ? HexCol(0x32D74B) : HexCol(kColGold);
            std::wstring hdr = (g_is.inlineMode == InlineMode::Reply)
                ? (L"Ответ: " + g_is.inlineTargetLabel)
                : L"Заметка на Остров (Enter — закрепить)";
            DrawTextBox(dc, g_is.fmtReg11.Get(), hdr, D2D1::RectF(q.left + 16.0f, q.top + 8.0f, q.right - 46.0f, q.top + 26.0f), ac);
            D2D1_RECT_F clsB = D2D1::RectF(q.right - 38.0f, q.top + 8.0f, q.right - 14.0f, q.top + 26.0f);
            if (interactive) g_is.buttons.push_back({"input_cancel", clsB});
            DrawMiniChip(dc, clsB, L"×", g_is.Soft(24.0f), g_is.Soft(48.0f), dim);

            D2D1_RECT_F box = D2D1::RectF(q.left + 14.0f, q.top + 30.0f, q.right - 14.0f, q.bottom - 26.0f);
            br->SetColor(g_is.Soft(22.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(box, 10.0f, 10.0f), br.Get());
            br->SetColor(WithAlpha(ac, 0.70f));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 10.0f, 10.0f), br.Get(), 1.1f);
            bool blink = ((nowMs / 480ULL) % 2ULL) == 0ULL;
            std::wstring showTxt = g_is.inlineText + (blink ? L"|" : L"");
            DrawTextBox(dc, g_is.fmtSemi13.Get(), showTxt.empty() ? L"Введите текст…" : showTxt,
                        D2D1::RectF(box.left + 10.0f, box.top, box.right - 10.0f, box.bottom),
                        showTxt.empty() ? dim : fg);
            DrawTextBox(dc, g_is.fmtReg11.Get(), L"Enter — отправить/сохранить · Esc — отмена",
                        D2D1::RectF(q.left + 16.0f, q.bottom - 22.0f, q.right - 16.0f, q.bottom - 6.0f), dim);
            return;
        }
        if (t.kind == ToastKind::IslandOn) {
            br->SetColor(HexCol(kColGreen));
            dc->FillEllipse(D2D1::Ellipse({q.left + 22.0f, cy}, 4.5f, 4.5f), br.Get());
            DrawTextBox(dc, g_is.fmtSemi13.Get(), L"Остров включён", D2D1::RectF(q.left + 38.0f, q.top, q.right - 90.0f, q.bottom), fg);
            DrawTextBox(dc, g_is.fmtReg11.Get(), L"Ctrl+Alt+I", D2D1::RectF(q.left + 38.0f, q.top, q.right - 16.0f, q.bottom), dim, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }
}

void DrawWeatherPill(ID2D1DeviceContext* dc, const D2D1_RECT_F& q) {
    WeatherSnapshot wx = GetWeatherSnapshot();
    if (!wx.valid) return;
    float cy = (q.top + q.bottom) * 0.5f;
    DrawWeatherIcon(dc, wx.wmoCode, wx.isDay, std::round(q.left + 7.0f), std::round(cy - 11.0f), 22.0f);
    wchar_t tb[16]{}; _snwprintf_s(tb, _TRUNCATE, L"%+d°", wx.tempC);
    DrawTextBox(dc, g_is.fmtNum13.Get(), tb, D2D1::RectF(q.left + 30.0f, q.top, q.right - 6.0f, q.bottom), g_is.Fg(), DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DrawSideMiniBubble(ID2D1DeviceContext* dc, const D2D1_RECT_F& q, ViewKind k) {
    float cx = (q.left + q.right) * 0.5f, cy = (q.top + q.bottom) * 0.5f;
    float w = q.right - q.left, h = q.bottom - q.top;
    if (k == ViewKind::Clock) {
        DrawTextBox(dc, g_is.fmtNum13.Get(), FormatHhMm(false), q, g_is.Fg(), DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (k == ViewKind::Call && g_is.sense.call.active) {
        bool wide = w > h + 8.0f;
        float mx = wide ? (q.left + h * 0.5f) : cx;
        D2D1_COLOR_F ac = HexCol(g_is.sense.call.accent);
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(ac, &br);
        if (br) dc->FillEllipse(D2D1::Ellipse({mx, cy}, 11.0f, 11.0f), br.Get());
        if (g_is.sense.call.exeBase.rfind(L"discord", 0) == 0) {
            DrawDiscordGlyph(dc, mx, cy, D2D1::ColorF(1, 1, 1, 1), ac, 0.58f);
        } else {
            DrawPhoneGlyph(dc, mx, cy, D2D1::ColorF(1, 1, 1, 1), 0.72f, -135.0f);
        }
        if (wide) {
            std::wstring s = FormatMmSs(std::max(0.0, NowUnixSec() - g_is.sense.call.sinceUnix));
            DrawTextBox(dc, g_is.fmtNum13.Get(), s, D2D1::RectF(mx + 14.0f, q.top, q.right - 8.0f, q.bottom), g_is.Fg(), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    } else if (k == ViewKind::Weather) {
        WeatherSnapshot wx = GetWeatherSnapshot();
        DrawWeatherIcon(dc, wx.valid ? wx.wmoCode : 3, wx.valid ? wx.isDay : true, cx - 11.0f, cy - 11.0f, 22.0f);
    } else if (k == ViewKind::Music) {
        D2D1_RECT_F rc = D2D1::RectF(q.left + 5.0f, q.top + 5.0f, q.right - 5.0f, q.bottom - 5.0f);
        DrawCoverArt(dc, rc, (rc.right - rc.left) * 0.5f, g_is.coverBmp.Get());
    } else if (k == ViewKind::Privacy) {
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(HexCol(kColOrange), &br);
        if (br) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.2f, cy - 7.5f, cx + 3.2f, cy + 3.5f), 3.2f, 3.2f), br.Get());
            DrawArcDeg(dc, cx, cy, 6.0f, 5.5f, 20.0f, 140.0f, HexCol(kColOrange), 1.7f);
            dc->DrawLine({cx, cy + 5.5f}, {cx, cy + 8.5f}, br.Get(), 1.7f);
        }
    } else if (k == ViewKind::Stats) {
        D2D1_COLOR_F stCol = (g_is.stats.gpuTemp >= 75) ? HexCol(kColHangup) : ((g_is.stats.gpuTemp >= 65) ? HexCol(kColOrange) : HexCol(kColGreen));
        wchar_t buf[24]{};
        if (g_is.stats.gpuTemp > 0) _snwprintf_s(buf, _TRUNCATE, L"%d°", g_is.stats.gpuTemp);
        else if (g_is.stats.pingMs >= 0) _snwprintf_s(buf, _TRUNCATE, L"%dms", g_is.stats.pingMs);
        else _snwprintf_s(buf, _TRUNCATE, L"%d%%", g_is.stats.cpuPct);
        DrawTextBox(dc, g_is.fmtNum13.Get(), buf, q, stCol, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (k == ViewKind::Note) {
        DrawTextBox(dc, g_is.fmtReg11.Get(), g_is.pinnedNote, D2D1::RectF(q.left + 8.0f, q.top, q.right - 8.0f, q.bottom), HexCol(kColGold), DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (k == ViewKind::Download) {
        wchar_t db[16]{};
        if (g_is.dl.hasPct) _snwprintf_s(db, _TRUNCATE, L"%d%%", static_cast<int>(std::lround(g_is.dl.pct * 100.0f)));
        else wcscpy_s(db, L"↓DL");
        DrawTextBox(dc, g_is.fmtNum13.Get(), db, q, HexCol(kColSky), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

static void RebuildIslandTextFormatsForSkinAndMode(const DynamicIslandConfig& cfg) {
    const IslandEffectiveVisuals vis = ResolveEffectiveIslandTheme(cfg);
    static int s_lastFm = -1, s_lastSkin = -1;
    static IDWriteFactory* s_lastFac = nullptr;
    const int curFm = NexusTheme::g_uiFontMode.load(std::memory_order_relaxed);
    if (!g_is.dwFactory ||
        (s_lastFac == g_is.dwFactory.Get() && s_lastFm == curFm && s_lastSkin == vis.skin && g_is.fmtReg11)) {
        return;
    }
    s_lastFac = g_is.dwFactory.Get();
    s_lastFm = curFm;
    s_lastSkin = vis.skin;
    const int effTheme = (vis.skin == 1) ? 10 : 1;
    auto mkFmt = [&](const wchar_t* defFace, float sz, DWRITE_FONT_WEIGHT wt, ComPtr<IDWriteTextFormat>& out) {
        out.Reset();
        IDWriteFontCollection* col = nullptr;
        const wchar_t* face = NexusTheme::ResolveUiFontFace(curFm, effTheme, g_is.dwFactory.Get(), defFace, &col);
        const float effSz = (col != nullptr) ? std::max(9.5f, sz * 0.90f) : sz;
        g_is.dwFactory->CreateTextFormat(face, col, wt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, effSz, L"ru-RU", &out);
        if (out) {
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(g_is.dwFactory->CreateEllipsisTrimmingSign(out.Get(), &ell))) {
                out->SetTrimming(&tr, ell.Get());
            } else {
                out->SetTrimming(&tr, nullptr);
            }
        }
    };
    mkFmt(L"Segoe UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, g_is.fmtReg11);
    mkFmt(L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, g_is.fmtUi12);
    mkFmt(L"Segoe UI", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, g_is.fmtSemi13);
    mkFmt(L"Segoe UI", 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, g_is.fmtSemi15);
    mkFmt(L"Segoe UI Variable Display", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, g_is.fmtNum13);
    mkFmt(L"Segoe UI Variable Display", 17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, g_is.fmtNum17);
    mkFmt(L"Segoe UI Variable Display", 34.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, g_is.fmtNum34);
}

void DrawIslandChrome(ID2D1DeviceContext* dc, const IslandShape& s, const DynamicIslandConfig& cfg) {
    if (!s.geo) return;
    RebuildIslandTextFormatsForSkinAndMode(cfg);
    const IslandEffectiveVisuals vis = ResolveEffectiveIslandTheme(cfg);

    // 1. Subtle drop shadow below metaball
    D2D1_MATRIX_3X2_F id = D2D1::Matrix3x2F::Identity();
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, g_is.dark ? 0.30f : 0.18f), &br);
    if (br) {
        dc->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, 3.5f));
        dc->FillGeometry(s.geo.Get(), br.Get());
        dc->SetTransform(id);
    }

    // 2. Clipped frosted acrylic behind-island backdrop + fill + glass bevel
    ComPtr<ID2D1Layer> layer;
    D2D1_RECT_F clipRc = D2D1::RectF(s.bounds.left - 2.0f, s.bounds.top - 2.0f, s.bounds.right + 2.0f, s.bounds.bottom + 2.0f);
    if (SUCCEEDED(dc->CreateLayer(&layer))) {
        dc->PushLayer(D2D1::LayerParameters(clipRc, s.geo.Get()), layer.Get());
        float op = std::clamp(cfg.opacity, 25, 100) / 100.0f;
        if (vis.skin == 1) {
            D2D1_COLOR_F nothingBase = g_is.dark ? HexCol(0x0B0B0D, std::max(0.92f, op)) : HexCol(0xECECEF, std::max(0.92f, op));
            if (br) {
                br->SetColor(nothingBase);
                dc->FillRectangle(clipRc, br.Get());
                br->SetColor(g_is.dark ? D2D1::ColorF(1, 1, 1, 0.055f) : D2D1::ColorF(0, 0, 0, 0.055f));
                for (float gx = s.pill.left + 8.0f; gx < s.pill.right - 6.0f; gx += 8.0f) {
                    for (float gy = s.pill.top + 6.0f; gy < s.pill.bottom - 5.0f; gy += 8.0f) {
                        dc->FillEllipse(D2D1::Ellipse({gx, gy}, 0.8f, 0.8f), br.Get());
                    }
                }
            }
        } else if (vis.skin == 2) {
            D2D1_COLOR_F oledBase = HexCol(0x040509, std::max(0.94f, op));
            if (br) { br->SetColor(oledBase); dc->FillRectangle(clipRc, br.Get()); }
        } else if (vis.skin == 0 && g_is.bgBmp && !vis.hasThemeTint) {
            dc->DrawBitmap(g_is.bgBmp.Get(), D2D1::RectF(0, 0, kWinW, kWinH), op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            if (cfg.glassMode == 2 && br) {
                br->SetColor(g_is.dark ? HexCol(0x0e1016, 0.28f) : HexCol(0xf6f6fa, 0.34f));
                dc->FillRectangle(clipRc, br.Get());
            }
        } else {
            D2D1_COLOR_F base = vis.hasThemeTint
                ? WithAlpha(vis.themeBase, std::max(0.88f, op))
                : (g_is.dark ? HexCol(0x0a0a0e, std::max(0.86f, op)) : HexCol(0xf2f2f6, std::max(0.86f, op)));
            if (br) { br->SetColor(base); dc->FillRectangle(clipRc, br.Get()); }
        }
        // Subtle specular sheen tint inside capsule
        if (vis.skin != 1) {
            ID2D1GradientStopCollection* stops = nullptr;
            D2D1_GRADIENT_STOP gs[2]{
                {0.0f, D2D1::ColorF(1, 1, 1, g_is.dark ? 0.08f : 0.24f)},
                {1.0f, D2D1::ColorF(0, 0, 0, g_is.dark ? 0.14f : 0.04f)}
            };
            if (SUCCEEDED(dc->CreateGradientStopCollection(gs, 2, &stops)) && stops) {
                ComPtr<ID2D1LinearGradientBrush> lg;
                dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, s.bounds.top}, {0, s.bounds.bottom}), stops, &lg);
                if (lg) dc->FillRectangle(clipRc, lg.Get());
                stops->Release();
            }
        }
        dc->PopLayer();
    }

    // 3. 4-stop Apple-like specular glass rim highlight around merged geometry (or skin/accent)
    D2D1_COLOR_F customAc = SelectedIslandAccent(cfg, &vis);
    if (vis.skin == 1) {
        if (br) {
            br->SetColor(customAc.a >= 0.0f ? WithAlpha(customAc, 0.72f)
                                            : (g_is.dark ? D2D1::ColorF(1, 1, 1, 0.24f) : D2D1::ColorF(0, 0, 0, 0.22f)));
            dc->DrawGeometry(s.geo.Get(), br.Get(), 1.15f);
        }
    } else if (vis.skin == 2 || customAc.a >= 0.0f) {
        D2D1_COLOR_F rimAc = (customAc.a >= 0.0f) ? customAc : HexCol(0x00D6F0);
        if (br) {
            br->SetColor(WithAlpha(rimAc, vis.skin == 2 ? 0.85f : 0.62f));
            dc->DrawGeometry(s.geo.Get(), br.Get(), vis.skin == 2 ? 1.45f : 1.15f);
        }
    } else {
        ID2D1GradientStopCollection* rStops = nullptr;
        D2D1_GRADIENT_STOP rgs[4] = {
            {0.00f, g_is.dark ? D2D1::ColorF(1, 1, 1, 0.34f) : D2D1::ColorF(1, 1, 1, 0.85f)},
            {0.25f, g_is.dark ? D2D1::ColorF(1, 1, 1, 0.10f) : D2D1::ColorF(1, 1, 1, 0.35f)},
            {0.75f, g_is.dark ? D2D1::ColorF(1, 1, 1, 0.08f) : D2D1::ColorF(0, 0, 0, 0.10f)},
            {1.00f, g_is.dark ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(1, 1, 1, 0.65f)}
        };
        if (SUCCEEDED(dc->CreateGradientStopCollection(rgs, 4, &rStops)) && rStops) {
            ComPtr<ID2D1LinearGradientBrush> rbr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, s.bounds.top}, {0, s.bounds.bottom}), rStops, &rbr)) && rbr) {
                dc->DrawGeometry(s.geo.Get(), rbr.Get(), 1.15f);
            }
            rStops->Release();
        }
    }

    // 4. Live Download Progress rim along bottom of pill
    if (cfg.showDownloads && g_is.dl.active) {
        float pw = s.pill.right - s.pill.left;
        if (pw > 36.0f && br) {
            ComPtr<ID2D1Layer> dlLayer;
            if (SUCCEEDED(dc->CreateLayer(&dlLayer))) {
                dc->PushLayer(D2D1::LayerParameters(s.pill, s.geo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), dlLayer.Get());
                float barH = 3.0f;
                br->SetColor(WithAlpha(HexCol(kColSky), 0.25f));
                dc->FillRectangle(D2D1::RectF(s.pill.left, s.pill.bottom - barH, s.pill.right, s.pill.bottom), br.Get());
                br->SetColor(HexCol(kColSky));
                if (g_is.dl.hasPct) {
                    float f = std::clamp(g_is.dl.pct, 0.03f, 1.0f);
                    dc->FillRectangle(D2D1::RectF(s.pill.left, s.pill.bottom - barH, s.pill.left + pw * f, s.pill.bottom), br.Get());
                } else {
                    float cyc = std::fmod(static_cast<float>(GetTickCount64() % 1400ULL) / 1400.0f, 1.0f);
                    float segW = pw * 0.34f;
                    float sx0 = s.pill.left - segW + (pw + segW) * cyc;
                    dc->FillRectangle(D2D1::RectF(sx0, s.pill.bottom - barH, sx0 + segW, s.pill.bottom), br.Get());
                }
                dc->PopLayer();
            }
        }
    }
}

void DrawIslandPet(ID2D1DeviceContext* dc, const D2D1_RECT_F& pill, const DynamicIslandConfig& cfg,
                   const IslandEffectiveVisuals& vis, ULONGLONG nowMs) {
    g_is.hasPetRc = false;
    if (!cfg.showPet || !g_is.shown || g_is.viewKind == ViewKind::Line || (pill.right - pill.left) < 42.0f) return;

    float sec = static_cast<float>(nowMs % 600000ULL) / 1000.0f;
    float walkSpan = std::max(0.0f, (pill.right - pill.left) * 0.5f - 28.0f);
    float center = (pill.left + pill.right) * 0.5f;
    float wave = std::sin(sec * 0.55f);
    float dir = (std::cos(sec * 0.55f) >= 0.0f) ? 1.0f : -1.0f;
    float px = center + wave * walkSpan;

    bool happy = (nowMs < g_is.petHappyUntilMs);
    bool dancing = (!happy && g_is.media.active && g_is.media.playing);
    bool inCall = g_is.sense.call.active;
    WeatherSnapshot wx = GetWeatherSnapshot();
    bool rainy = wx.valid && wx.wmoCode >= 51;
    SYSTEMTIME st{}; GetLocalTime(&st);
    bool sleepy = !happy && !dancing && !inCall && (st.wHour >= 23 || st.wHour < 6);
    bool blink = (!sleepy && !happy) && ((nowMs % 3800ULL) < 130ULL);

    float hop = happy ? std::abs(std::sin(sec * 16.0f)) * 5.0f
              : (dancing ? std::abs(std::sin(sec * 9.0f)) * 2.2f : std::abs(std::sin(sec * 3.2f)) * 0.8f);
    float by = pill.top + 1.0f - hop;

    // Expand hit/region rect generously so ears, antenna, heart & umbrella stay inside WindowRgn
    g_is.petRc = D2D1::RectF(px - 17.0f, by - 23.0f, px + 17.0f, pill.top + 3.0f);
    g_is.hasPetRc = true;

    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);
    if (!br) return;

    const int skin = std::clamp(cfg.petSkin, 0, 2);
    const D2D1_COLOR_F accentCol = (SelectedIslandAccent(cfg, &vis).a >= 0.0f)
        ? SelectedIslandAccent(cfg, &vis)
        : ((vis.skin == 1) ? HexCol(0xFF2832) : HexCol(0x00D6F0));

    // Umbrella behind pet when rainy
    if (rainy) {
        br->SetColor(HexCol(kColSky));
        dc->DrawLine({px + dir * 4.0f, by - 4.0f}, {px + dir * 4.0f, by - 18.0f}, br.Get(), 1.3f);
        ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
        if (fac) {
            ComPtr<ID2D1PathGeometry> pg; ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(fac->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
                float ux = px + dir * 4.0f, uy = by - 16.5f;
                sk->BeginFigure({ux - 10.0f, uy + 1.5f}, D2D1_FIGURE_BEGIN_FILLED);
                sk->AddArc(D2D1::ArcSegment({ux + 10.0f, uy + 1.5f}, {10.0f, 6.0f}, 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                dc->FillGeometry(pg.Get(), br.Get());
            }
        }
    }

    auto drawEye = [&](float ex, float ey, D2D1_COLOR_F c) {
        br->SetColor(c);
        if (happy) {
            dc->DrawLine({ex - 1.5f, ey + 0.5f}, {ex, ey - 1.0f}, br.Get(), 1.2f);
            dc->DrawLine({ex, ey - 1.0f}, {ex + 1.5f, ey + 0.5f}, br.Get(), 1.2f);
        } else if (sleepy || blink) {
            dc->DrawLine({ex - 1.5f, ey}, {ex + 1.5f, ey}, br.Get(), 1.2f);
        } else {
            dc->FillEllipse(D2D1::Ellipse({ex, ey}, 1.35f, 1.35f), br.Get());
        }
    };

    if (skin == 0) {
        // Skin 0: Классический Кот
        D2D1_COLOR_F fur = g_is.dark ? HexCol(0xE8EAF0) : HexCol(0x282A32);
        D2D1_COLOR_F earIn = HexCol(0xFF8FA3);
        D2D1_COLOR_F eyeC = g_is.dark ? HexCol(0x161820) : HexCol(0xF8F9FA);
        // Wagging curved tail
        float tw = std::sin(sec * (dancing ? 10.0f : 4.5f)) * 2.5f;
        br->SetColor(fur);
        dc->DrawLine({px - dir * 6.5f, by - 2.5f}, {px - dir * 11.5f, by - 7.0f + tw}, br.Get(), 2.4f);
        // Body
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 7.5f, by - 7.5f, px + 7.5f, by + 0.5f), 4.0f, 4.0f), br.Get());
        // Head
        dc->FillEllipse(D2D1::Ellipse({px + dir * 2.5f, by - 9.5f}, 6.2f, 5.2f), br.Get());
        // Ears
        ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
        if (fac) {
            auto drawEar = [&](float ex0, float tipX) {
                ComPtr<ID2D1PathGeometry> ep; ComPtr<ID2D1GeometrySink> es;
                if (SUCCEEDED(fac->CreatePathGeometry(&ep)) && SUCCEEDED(ep->Open(&es))) {
                    es->BeginFigure({ex0 - 2.3f, by - 12.2f}, D2D1_FIGURE_BEGIN_FILLED);
                    es->AddLine({tipX, by - 17.5f});
                    es->AddLine({ex0 + 2.3f, by - 12.5f});
                    es->EndFigure(D2D1_FIGURE_END_CLOSED);
                    es->Close();
                    br->SetColor(fur); dc->FillGeometry(ep.Get(), br.Get());
                }
            };
            float hx = px + dir * 2.5f;
            drawEar(hx - 3.6f, hx - 5.0f);
            drawEar(hx + 3.6f, hx + 5.0f);
        }
        br->SetColor(earIn);
        dc->FillEllipse(D2D1::Ellipse({px + dir * 2.5f + dir * 3.0f, by - 8.2f}, 1.2f, 0.9f), br.Get());
        float hx = px + dir * 2.5f;
        drawEye(hx - 2.1f + dir * 0.8f, by - 9.8f, eyeC);
        drawEye(hx + 2.1f + dir * 0.8f, by - 9.8f, eyeC);
    } else if (skin == 1) {
        // Skin 1: Русский Мишка в ушанке со звёздочкой
        D2D1_COLOR_F fur = HexCol(0x9C6B43);
        D2D1_COLOR_F snout = HexCol(0xDFB895);
        D2D1_COLOR_F hat = HexCol(0x525760);
        // Body + Russian red scarf
        br->SetColor(fur);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 8.0f, by - 8.0f, px + 8.0f, by + 0.5f), 4.5f, 4.5f), br.Get());
        br->SetColor(HexCol(0xD9383A));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 5.5f, by - 7.5f, px + 5.5f, by - 5.0f), 1.5f, 1.5f), br.Get());
        // Head
        br->SetColor(fur);
        dc->FillEllipse(D2D1::Ellipse({px, by - 10.5f}, 6.6f, 5.6f), br.Get());
        // Snout
        br->SetColor(snout);
        dc->FillEllipse(D2D1::Ellipse({px + dir * 0.8f, by - 9.2f}, 2.6f, 1.8f), br.Get());
        br->SetColor(HexCol(0x221610));
        dc->FillEllipse(D2D1::Ellipse({px + dir * 1.2f, by - 9.7f}, 1.0f, 0.7f), br.Get());
        // Ushanka hat + earflaps + red star
        br->SetColor(hat);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 7.2f, by - 16.5f, px + 7.2f, by - 12.2f), 2.5f, 2.5f), br.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 7.5f, by - 13.0f, px - 5.0f, by - 8.5f), 1.5f, 1.5f), br.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 5.0f, by - 13.0f, px + 7.5f, by - 8.5f), 1.5f, 1.5f), br.Get());
        br->SetColor(HexCol(0xFF3B30));
        dc->FillEllipse(D2D1::Ellipse({px, by - 14.3f}, 1.5f, 1.5f), br.Get());
        drawEye(px - 2.3f + dir * 0.5f, by - 11.2f, HexCol(0x18100C));
        drawEye(px + 2.3f + dir * 0.5f, by - 11.2f, HexCol(0x18100C));
    } else {
        // Skin 2: Квант-Бот (Nothing LED креатив)
        br->SetColor(HexCol(0x1E2026));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 8.0f, by - 13.5f, px + 8.0f, by - 0.5f), 4.0f, 4.0f), br.Get());
        br->SetColor(D2D1::ColorF(1, 1, 1, 0.28f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 8.0f, by - 13.5f, px + 8.0f, by - 0.5f), 4.0f, 4.0f), br.Get(), 1.0f);
        // Antenna + glowing beacon
        dc->DrawLine({px, by - 13.5f}, {px, by - 17.5f}, br.Get(), 1.2f);
        br->SetColor(accentCol);
        dc->FillEllipse(D2D1::Ellipse({px, by - 18.2f}, 1.7f, 1.7f), br.Get());
        // LED Visor
        br->SetColor(HexCol(0x0B0C0F));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 5.6f, by - 11.2f, px + 5.6f, by - 4.8f), 2.2f, 2.2f), br.Get());
        D2D1_COLOR_F led = happy ? HexCol(0x32D74B) : accentCol;
        drawEye(px - 2.3f + dir * 0.7f, by - 8.2f, led);
        drawEye(px + 2.3f + dir * 0.7f, by - 8.2f, led);
        if (dancing) {
            // Tiny LED mouth equalizer dots
            br->SetColor(led);
            for (int k = -1; k <= 1; ++k) {
                dc->FillEllipse(D2D1::Ellipse({px + k * 2.0f, by - 5.8f}, 0.7f, 0.7f), br.Get());
            }
        }
    }

    // Call headset indicator
    if (inCall) {
        DrawArcDeg(dc, px, by - 10.5f, 7.6f, 6.2f, 185.0f, 170.0f, HexCol(0x32D74B), 1.4f);
    }
    // Reaction bubbles (heart, music note, Zzz)
    if (happy) {
        br->SetColor(HexCol(0xFF4D79));
        float hy = by - 20.0f - (static_cast<float>(nowMs % 600ULL) / 600.0f) * 3.0f;
        dc->FillEllipse(D2D1::Ellipse({px + 6.5f, hy}, 1.8f, 1.8f), br.Get());
        dc->FillEllipse(D2D1::Ellipse({px + 9.0f, hy}, 1.8f, 1.8f), br.Get());
    } else if (dancing) {
        DrawTextBox(dc, g_is.fmtReg11.Get(), L"♪", D2D1::RectF(px + 7.0f, by - 22.0f, px + 18.0f, by - 10.0f), accentCol);
    } else if (sleepy) {
        DrawTextBox(dc, g_is.fmtReg11.Get(), L"z", D2D1::RectF(px + 7.0f, by - 21.0f, px + 17.0f, by - 10.0f), g_is.Dim());
    }
}

void UpdateIslandWindowRegion(const IslandShape* shape, bool visible) {
    if (!g_islandHwnd || !IsWindow(g_islandHwnd)) return;
    static std::array<int, 20> s_lastSig{};
    static bool s_hasLast = false;

    if (!visible || !shape) {
        std::array<int, 20> emptySig{};
        if (s_hasLast && s_lastSig == emptySig) return;
        s_hasLast = true;
        s_lastSig = emptySig;
        HRGN rgn = CreateRectRgn(0, 0, 0, 0);
        if (rgn && !SetWindowRgn(g_islandHwnd, rgn, FALSE)) DeleteObject(rgn);
        return;
    }

    auto toPxBox = [&](const D2D1_RECT_F& vr, bool active, std::array<int, 4>& out) {
        if (!active || (vr.right - vr.left) < 2.0f || (vr.bottom - vr.top) < 2.0f) {
            out = {0, 0, 0, 0};
            return;
        }
        const float pad = 4.0f;
        out = {
            std::max<int>(0, static_cast<int>(std::floor((vr.left - pad) * g_is.dpiScale))),
            std::max<int>(0, static_cast<int>(std::floor(std::max(0.0f, vr.top - pad) * g_is.dpiScale))),
            std::max<int>(1, static_cast<int>(std::ceil((vr.right + pad) * g_is.dpiScale))),
            std::max<int>(1, static_cast<int>(std::ceil((vr.bottom + pad) * g_is.dpiScale)))
        };
    };

    std::array<int, 20> sig{};
    std::array<int, 4> b0{}, b1{}, b2{}, b3{}, b4{};
    toPxBox(shape->pill, true, b0);
    toPxBox(shape->wp, shape->hasWp, b1);
    toPxBox(shape->bub, shape->hasBub, b2);
    toPxBox(shape->bub2, shape->hasBub2, b3);
    toPxBox(g_is.petRc, g_is.hasPetRc, b4);
    for (int i = 0; i < 4; ++i) {
        sig[i] = b0[i]; sig[4 + i] = b1[i]; sig[8 + i] = b2[i]; sig[12 + i] = b3[i]; sig[16 + i] = b4[i];
    }
    if (s_hasLast && sig == s_lastSig) return;
    s_hasLast = true;
    s_lastSig = sig;

    auto makeBoxRgn = [](const std::array<int, 4>& b) -> HRGN {
        if (b[2] <= b[0] || b[3] <= b[1]) return nullptr;
        int h = b[3] - b[1];
        int rad = std::min(h, 40);
        return CreateRoundRectRgn(b[0], b[1], b[2], b[3], rad, rad);
    };

    HRGN acc = makeBoxRgn(b0);
    for (const auto* bx : {&b1, &b2, &b3, &b4}) {
        HRGN add = makeBoxRgn(*bx);
        if (add) {
            if (!acc) acc = add;
            else {
                CombineRgn(acc, acc, add, RGN_OR);
                DeleteObject(add);
            }
        }
    }
    if (!acc) acc = CreateRectRgn(0, 0, 0, 0);
    if (acc && !SetWindowRgn(g_islandHwnd, acc, FALSE)) DeleteObject(acc);
}

void DrawIslandFrame(ULONGLONG nowMs) {
    if (!g_is.d2dCtx) return;
    UploadFrostBitmapIfReady();
    SyncCoverAndToastBitmaps();
    DynamicIslandConfig cfg = GetDynamicIslandConfigSnapshot();
    const IslandEffectiveVisuals vis = ResolveEffectiveIslandTheme(cfg);

    auto* dc = g_is.d2dCtx.Get();
    g_is.buttons.clear();
    g_is.bars.clear();
    g_is.hasSmall[0] = g_is.hasSmall[1] = g_is.hasSmall[2] = false;

    g_is.curShape = BuildIslandShape(nowMs, cfg.showMode == 1);
    const auto& s = g_is.curShape;

    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));

    float al = std::clamp(g_is.spAlpha.x, 0.0f, 1.0f);
    if (al > 0.01f) {
        ComPtr<ID2D1Layer> alphaLayer;
        bool pushedAlpha = false;
        if (al < 0.995f && SUCCEEDED(dc->CreateLayer(&alphaLayer))) {
            dc->PushLayer(D2D1::LayerParameters(D2D1::RectF(0, 0, kWinW, kWinH), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::Matrix3x2F::Identity(), al), alphaLayer.Get());
            pushedAlpha = true;
        }

        DrawIslandChrome(dc, s, cfg);

        // Collapsed thin notch line
        if (g_is.viewKind == ViewKind::Line && (s.pill.bottom - s.pill.top) < kH * 0.6f) {
            float k = 1.0f - std::clamp(((s.pill.bottom - s.pill.top) - kLineH) / (kH * 0.6f - kLineH), 0.0f, 1.0f);
            ComPtr<ID2D1SolidColorBrush> br;
            dc->CreateSolidColorBrush(WithAlpha(g_is.Fg(), 0.55f * k), &br);
            if (br) {
                float r = (s.pill.bottom - s.pill.top) * 0.5f;
                dc->FillRoundedRectangle(D2D1::RoundedRect(s.pill, r, r), br.Get());
            }
        }

        // Radial ripples inside metaball silhouette
        if (!g_is.ripples.empty() && s.geo) {
            ComPtr<ID2D1Layer> rLayer;
            if (SUCCEEDED(dc->CreateLayer(&rLayer))) {
                dc->PushLayer(D2D1::LayerParameters(s.bounds, s.geo.Get()), rLayer.Get());
                for (const auto& rp : g_is.ripples) {
                    float t = std::min(1.0f, static_cast<float>(nowMs - rp.startMs) / 800.0f);
                    float rx = rp.hasAt ? rp.x : ((s.pill.left + s.pill.right) * 0.5f);
                    float ry = rp.hasAt ? rp.y : (s.pill.top + std::min(60.0f, s.pill.bottom - s.pill.top) * 0.5f);
                    float rad = 12.0f + EaseOutCubic(t) * std::max(120.0f, s.pill.right - s.pill.left) * 0.75f;
                    ID2D1GradientStopCollection* rs = nullptr;
                    D2D1_GRADIENT_STOP stops[3]{
                        {0.0f, WithAlpha(rp.col, 0.0f)},
                        {0.82f, WithAlpha(rp.col, 0.22f * (1.0f - t))},
                        {1.0f, WithAlpha(rp.col, 0.0f)}
                    };
                    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &rs)) && rs) {
                        ComPtr<ID2D1RadialGradientBrush> rgb;
                        dc->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({rx, ry}, {0, 0}, rad, rad), rs, &rgb);
                        if (rgb) dc->FillEllipse(D2D1::Ellipse({rx, ry}, rad, rad), rgb.Get());
                        rs->Release();
                    }
                }
                dc->PopLayer();
            }
        }

        // Cross-fade views clipped to center pill
        ID2D1Factory1* fac = SharedLiquidGlass().D2DFactory();
        float ph = s.pill.bottom - s.pill.top;
        ComPtr<ID2D1Geometry> pillGeo = fac ? MakeRoundRectGeo(fac, s.pill, std::min(ph * 0.5f, 30.0f)) : nullptr;
        float outAlpha = 1.0f - EaseOutCubic(g_is.fade / 0.35f);
        float inAlpha = EaseOutCubic((g_is.fade - 0.25f) / 0.75f);
        struct PassV { ViewKind k; int big; float al; float sc; bool live; };
        PassV passes[2] = {
            {g_is.oldKind, g_is.oldBig, outAlpha, 1.0f - 0.06f * outAlpha, false},
            {g_is.viewKind, g_is.viewBig, inAlpha, 0.94f + 0.06f * inAlpha, true}
        };
        for (const auto& pv : passes) {
            if (pv.k == ViewKind::None || pv.k == ViewKind::Line || pv.al <= 0.01f) continue;
            if (pv.k == ViewKind::Toast && g_is.toast.kind == ToastKind::None) continue;
            auto [vw, vh] = ScaledViewSize(pv.k, pv.big, g_is.toast.kind, g_is.fontK);
            float pcx = (s.pill.left + s.pill.right) * 0.5f;
            D2D1_RECT_F q = D2D1::RectF(pcx - vw * 0.5f, kTop, pcx + vw * 0.5f, kTop + vh);
            ComPtr<ID2D1Layer> vLayer;
            if (SUCCEEDED(dc->CreateLayer(&vLayer))) {
                dc->PushLayer(D2D1::LayerParameters(s.pill, pillGeo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::Matrix3x2F::Identity(), pv.al), vLayer.Get());
                D2D1_MATRIX_3X2_F oldT; dc->GetTransform(&oldT);
                dc->SetTransform(D2D1::Matrix3x2F::Scale(pv.sc, pv.sc, {pcx, kTop}) * oldT);
                DrawViewContent(dc, q, pv.k, pv.big, pv.live, nowMs);
                dc->SetTransform(oldT);
                dc->PopLayer();
            }
        }

        // Privacy dot (orange/green) to the left of pill when mic is active outside call/privacy view
        if (!g_is.sense.micApps.empty() && g_is.viewKind != ViewKind::Call && g_is.viewKind != ViewKind::Privacy &&
            g_is.secondKind != ViewKind::Call && g_is.secondKind != ViewKind::Privacy) {
            ComPtr<ID2D1SolidColorBrush> br;
            float dx = s.pill.left - 11.0f, dy = std::max(7.0f, (s.pill.top + s.pill.bottom) * 0.5f);
            dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 110.0f / 255.0f), &br);
            if (br) {
                dc->FillEllipse(D2D1::Ellipse({dx, dy}, 6.0f, 6.0f), br.Get());
                br->SetColor(HexCol(kColOrange));
                dc->FillEllipse(D2D1::Ellipse({dx, dy}, 4.0f, 4.0f), br.Get());
            }
        }

        // Weather side bubble (left)
        if (s.hasWp && (s.wp.right - s.wp.left) > kWpill * 0.6f && GetWeatherSnapshot().valid) {
            g_is.hasSmall[2] = true; g_is.smallRc[2] = s.wp;
            float wa = std::min(1.0f, (((s.wp.right - s.wp.left) / kWpill) - 0.6f) / 0.4f);
            ComPtr<ID2D1Layer> wl;
            if (SUCCEEDED(dc->CreateLayer(&wl))) {
                dc->PushLayer(D2D1::LayerParameters(s.wp, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::Matrix3x2F::Identity(), wa), wl.Get());
                DrawWeatherPill(dc, s.wp);
                dc->PopLayer();
            }
        }

        // Secondary right bubbles (bub & bub2)
        ViewKind sideKinds[2] = {g_is.secondKind, g_is.thirdKind};
        bool hasRects[2] = {s.hasBub, s.hasBub2};
        D2D1_RECT_F sideRects[2] = {s.bub, s.bub2};
        for (int i = 0; i < 2; ++i) {
            if (!hasRects[i] || sideKinds[i] == ViewKind::None || (sideRects[i].bottom - sideRects[i].top) <= kH * 0.6f) continue;
            g_is.hasSmall[i] = true; g_is.smallRc[i] = sideRects[i];
            float sa = std::min(1.0f, (((sideRects[i].bottom - sideRects[i].top) / kH) - 0.6f) / 0.4f);
            ComPtr<ID2D1Layer> sl;
            if (SUCCEEDED(dc->CreateLayer(&sl))) {
                dc->PushLayer(D2D1::LayerParameters(sideRects[i], nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::Matrix3x2F::Identity(), sa), sl.Get());
                DrawSideMiniBubble(dc, sideRects[i], sideKinds[i]);
                dc->PopLayer();
            }
        }

        DrawIslandPet(dc, s.pill, cfg, vis, nowMs);

        if (pushedAlpha) dc->PopLayer();
    }

    HRESULT hrEnd = dc->EndDraw();
    if (FAILED(hrEnd)) {
        g_is.ReleaseGpu();
        return;
    }
    HRESULT hrPres = g_is.swapChain->Present(0, 0);
    if (hrPres == DXGI_ERROR_DEVICE_REMOVED || hrPres == DXGI_ERROR_DEVICE_RESET) {
        g_is.ReleaseGpu();
        return;
    }
    if (SharedLiquidGlass().DCompDevice()) SharedLiquidGlass().DCompDevice()->Commit();
    if (g_is.shown && al > 0.01f) {
        static ULONGLONG s_lastZCheck = 0;
        if ((nowMs - s_lastZCheck) >= 350ULL) {
            s_lastZCheck = nowMs;
            if (HWND hFest = FindWindowW(L"NexusFlowFestiveOverlay", nullptr)) {
                bool festAboveIsland = false;
                HWND w = GetWindow(g_islandHwnd, GW_HWNDPREV);
                for (int hops = 0; w && hops < 12; ++hops, w = GetWindow(w, GW_HWNDPREV)) {
                    if (w == hFest) { festAboveIsland = true; break; }
                }
                if (festAboveIsland) {
                    SetWindowPos(g_islandHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
            if (cfg.showInGames) {
                RECT monRc{g_is.monLeft, g_is.monTop, g_is.monLeft + g_is.monW, g_is.monTop + g_is.monH};
                if (IsForegroundTrueFullscreen(monRc)) {
                    SetWindowPos(g_islandHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
        }
    }
    UpdateIslandWindowRegion(&s, al > 0.01f);
}

// ---------------------------------------------------------------------------
// Arrangement & State Retargeting (arrange() / retarget() in island_mod.rs)
// ---------------------------------------------------------------------------
void ArrangeAndRetarget(const DynamicIslandConfig& cfg, ULONGLONG nowMs);

void ShowToast(ToastKind tk, ULONGLONG durMs, ActiveToast data, ULONGLONG nowMs) {
    data.kind = tk;
    data.untilMs = nowMs + durMs;
    g_is.toast = std::move(data);
    ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
}

void TriggerSwapBlob(const D2D1_RECT_F& src, ViewKind kind, ULONGLONG nowMs) {
    g_is.swapActive = true;
    g_is.swapStartMs = nowMs;
    g_is.swapSrcRc = src;
    g_is.swapKind = kind;
    g_is.spBub.Jump(0.0f);
    g_is.spBub2.Jump(0.0f);
    if (kind == ViewKind::Weather) g_is.spWbub.Jump(0.0f);
}

void UpdateSideBubblesSprings(ULONGLONG nowMs) {
    bool fly = g_is.swapActive && ((nowMs - g_is.swapStartMs) < static_cast<ULONGLONG>(kSwapT * 600.0f));
    bool wfly = fly && g_is.swapKind == ViewKind::Weather;
    bool low = (g_is.spH.x <= kH + 3.0f);
    float b1 = g_is.spBub.x;
    struct BS { Spring* s; bool want; bool ok; } arr[3] = {
        {&g_is.spBub, g_is.wantBub, !fly && low},
        {&g_is.spBub2, g_is.wantBub2, !fly && low && b1 > 0.5f},
        {&g_is.spWbub, g_is.wantWp, !wfly && low}
    };
    for (auto& e : arr) {
        if (e.want) {
            if (e.ok && e.s->to != 1.0f) { e.s->k = 220.0f; e.s->z = 0.72f; e.s->to = 1.0f; }
        } else if (e.s->to != 0.0f) {
            e.s->k = 900.0f; e.s->z = 1.0f; e.s->to = 0.0f;
        }
    }
}

void ArrangeAndRetarget(const DynamicIslandConfig& cfg, ULONGLONG nowMs) {
    if (g_is.inlineMode != InlineMode::None) {
        g_is.toast.kind = ToastKind::Input;
        g_is.toast.untilMs = std::max(g_is.toast.untilMs, nowMs + 60000ULL);
    } else if (g_is.toast.kind != ToastKind::None) {
        if ((g_is.toast.kind == ToastKind::Shot || g_is.toast.kind == ToastKind::Notif || g_is.toast.kind == ToastKind::Translate) && g_is.hover) {
            g_is.toast.untilMs = std::max(g_is.toast.untilMs, nowMs + 1000ULL);
        }
        if (nowMs >= g_is.toast.untilMs) g_is.toast.kind = ToastKind::None;
    }

    // Priority table
    struct Item { float prio; ViewKind k; };
    std::vector<Item> v;
    if (g_is.inlineMode != InlineMode::None) v.push_back({-2.0f, ViewKind::Toast});
    else if (g_is.toast.kind != ToastKind::None) v.push_back({-1.0f, ViewKind::Toast});
    if (cfg.showCalls && g_is.sense.call.active) v.push_back({4.5f, ViewKind::Call});
    if (cfg.showMusic && g_is.media.active) v.push_back({g_is.media.playing ? 4.0f : 7.0f, ViewKind::Music});
    if (cfg.showDownloads && g_is.dl.active) v.push_back({3.2f, ViewKind::Download});
    if (cfg.showQuickTools && !g_is.pinnedNote.empty()) v.push_back({3.4f, ViewKind::Note});
    if (!g_is.sense.call.active && !g_is.sense.micApps.empty()) v.push_back({8.0f, ViewKind::Privacy});
    WeatherSnapshot wx = cfg.showWeather ? GetWeatherSnapshot() : WeatherSnapshot{};
    if (wx.valid && g_is.peekKind == ViewKind::Weather && nowMs < g_is.peekUntilMs) v.push_back({9.5f, ViewKind::Weather});
    if (cfg.showMode == 1) v.push_back({2.9f, ViewKind::Clock});

    RECT monRc{g_is.monLeft, g_is.monTop, g_is.monLeft + g_is.monW, g_is.monTop + g_is.monH};
    const bool inFullscreen = IsForegroundTrueFullscreen(monRc);
    const bool forceOff = !cfg.enabled || g_manualHidden.load();
    if (forceOff) {
        g_is.hover = false;
        g_is.inlineMode = InlineMode::None;
        g_is.peekKind = ViewKind::None;
        g_is.toast = ActiveToast{};
        g_is.swapActive = false;
        g_is.ripples.clear();
        v.clear();
    } else if (inFullscreen) {
        if (cfg.showInGames) {
            if (cfg.showGameStats && (g_is.stats.gpuTemp > 0 || g_is.stats.pingMs >= 0)) {
                v.push_back({6.5f, ViewKind::Stats});
            }
        } else if (g_is.inlineMode == InlineMode::None) {
            std::vector<Item> fs;
            if (g_is.toast.kind == ToastKind::Notif && nowMs < g_is.toast.untilMs) fs.push_back({-1.0f, ViewKind::Toast});
            if (cfg.showGameStats) {
                if (cfg.showCalls && g_is.sense.call.active) fs.push_back({4.5f, ViewKind::Call});
                fs.push_back({2.0f, ViewKind::Stats});
            }
            v.swap(fs);
        }
    }
    std::sort(v.begin(), v.end(), [](const Item& a, const Item& b) { return a.prio < b.prio; });

    ViewKind first = ViewKind::None, second = ViewKind::None, third = ViewKind::None;
    if (!v.empty()) {
        ViewKind k0 = v[0].k;
        auto hasK = [&](ViewKind target) {
            return std::any_of(v.begin(), v.end(), [&](const Item& it) { return it.k == target; });
        };
        if (k0 == ViewKind::Toast) first = k0;
        else if (g_is.peekKind != ViewKind::None && nowMs < g_is.peekUntilMs && hasK(g_is.peekKind)) first = g_is.peekKind;
        else if (g_is.pinnedKind != ViewKind::None && hasK(g_is.pinnedKind)) first = g_is.pinnedKind;
        else first = k0;

        for (const auto& it : v) {
            if (it.k == first || it.k == ViewKind::Toast) continue;
            if (second == ViewKind::None) second = it.k;
            else if (third == ViewKind::None) { third = it.k; break; }
        }
    }
    g_is.secondKind = second;
    g_is.thirdKind = third;

    bool expanded = g_is.hover || (g_is.peekKind != ViewKind::None && nowMs < g_is.peekUntilMs);
    ViewKind nextKind = ViewKind::None;
    int nextBig = 0;

    if (first != ViewKind::None) {
        if (!g_is.shown) {
            g_is.spW.Jump(kH * 0.6f);
            g_is.spH.Jump(kH * 0.6f);
            g_is.spAlpha.Jump(0.0f);
            g_is.shown = true;
            SetWindowPos(g_islandHwnd, HWND_TOPMOST, g_is.winPxW > 0 ? 0 : 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (g_frostEv) SetEvent(g_frostEv);
        }
        const bool browserLine = cfg.autoLineInBrowser && !inFullscreen &&
                                 (nowMs >= g_is.browserLineSuppressUntilMs) && IsForegroundBrowserWindow();
        bool isLine = (g_lineCollapsed.load() || browserLine) && !expanded &&
                      (g_is.inlineMode == InlineMode::None) &&
                      first != ViewKind::Toast && first != ViewKind::NewYear;
        if (isLine) { nextKind = ViewKind::Line; nextBig = 0; }
        else if (first == ViewKind::Toast) { nextKind = ViewKind::Toast; nextBig = 0; }
        else if (first == ViewKind::Music && !expanded && nowMs < g_is.miniMusicUntilMs) { nextKind = ViewKind::Music; nextBig = 2; }
        else { nextKind = first; nextBig = expanded ? 1 : 0; }

        auto [tw, th] = ScaledViewSize(nextKind, nextBig, g_is.toast.kind, g_is.fontK);
        if (nextKind == ViewKind::Line || g_is.viewKind == ViewKind::Line) { g_is.spW.k = 300.0f; g_is.spH.k = 300.0f; }
        else if (th > g_is.spH.to) { g_is.spW.k = 340.0f; g_is.spH.k = 220.0f; }
        else if (th < g_is.spH.to) { g_is.spW.k = 230.0f; g_is.spH.k = 320.0f; }

        g_is.spAlpha.k = 300.0f; g_is.spAlpha.z = 0.84f;
        g_is.spW.to = tw;
        g_is.spH.to = th;
        g_is.spAlpha.to = 1.0f;

        bool isCompact = (th <= kH && nextKind != ViewKind::Line);
        g_is.bubW = SideBubbleWidth(second);
        g_is.bub2W = SideBubbleWidth(third);
        bool b = (second != ViewKind::None) && isCompact;
        bool dot = !g_is.sense.micApps.empty() && first != ViewKind::Call && second != ViewKind::Call && second != ViewKind::Privacy;
        g_is.wantBub = b;
        g_is.wantBub2 = (third != ViewKind::None) && b;
        g_is.wantWp = wx.valid && cfg.showWeather && (first != ViewKind::Weather) && isCompact && !dot;
        g_is.spGlow.to = (nextBig == 1) ? 1.0f : 0.0f;
    } else {
        g_is.spAlpha.k = 900.0f; g_is.spAlpha.z = 1.0f;
        g_is.spAlpha.to = 0.0f;
        g_is.spW.to = kH;
        g_is.spH.to = kH;
        g_is.wantBub = g_is.wantBub2 = g_is.wantWp = false;
        g_is.spGlow.to = 0.0f;
    }
    UpdateSideBubblesSprings(nowMs);

    if (nextKind != g_is.viewKind || nextBig != g_is.viewBig) {
        if (nextKind != ViewKind::None) {
            if (g_is.viewKind != ViewKind::None && g_is.fade > 0.5f) {
                g_is.oldKind = g_is.viewKind;
                g_is.oldBig = g_is.viewBig;
            } else if (g_is.viewKind == ViewKind::None) {
                g_is.oldKind = ViewKind::None;
            }
            g_is.fade = 0.0f;
        }
        g_is.viewKind = nextKind;
        g_is.viewBig = nextBig;
    }
}

bool PointInRectF(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

bool PointOverIsland(float mx, float my) {
    if (g_is.viewKind == ViewKind::Line) {
        const auto& p = g_is.curShape.pill;
        return mx >= p.left && mx <= p.right && my >= 0.0f && my <= p.bottom + 2.0f;
    }
    BOOL inside = FALSE;
    if (g_is.curShape.geo) {
        g_is.curShape.geo->FillContainsPoint(D2D1::Point2F(mx, my), nullptr, 0.25f, &inside);
    }
    if (inside) return true;
    for (const auto& b : g_is.buttons) if (PointInRectF(mx, my, b.rc)) return true;
    for (int i = 0; i < 3; ++i) if (g_is.hasSmall[i] && PointInRectF(mx, my, g_is.smallRc[i])) return true;
    if (g_is.hasPetRc && PointInRectF(mx, my, g_is.petRc)) return true;
    return false;
}

void UpdatePassThroughAndHover(ULONGLONG nowMs) {
    if (!g_is.shown || !g_islandHwnd || !g_is.dragBarId.empty()) return;
    POINT pt{};
    GetCursorPos(&pt);
    const RECT area = GetIslandScreenArea();
    float mx = static_cast<float>(pt.x - area.left) / std::max(0.5f, g_is.dpiScale);
    float my = static_cast<float>(pt.y - area.top) / std::max(0.5f, g_is.dpiScale);
    bool nearWnd = (mx > -40.0f && my > -40.0f && mx < kWinW + 40.0f && my < kWinH + 40.0f);
    bool over = nearWnd && PointOverIsland(mx, my);
    bool held = (GetAsyncKeyState(VK_LBUTTON) < 0) || (GetAsyncKeyState(VK_RBUTTON) < 0);
    if (over != !g_is.through && !held) {
        g_is.through = !over;
        LONG_PTR ex = GetWindowLongPtrW(g_islandHwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(g_islandHwnd, GWL_EXSTYLE, g_is.through ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT));
    }

    if (!over) {
        g_is.enterAtMs = 0;
        if (g_is.hover && g_is.leaveAtMs == 0) g_is.leaveAtMs = nowMs + 450ULL;
    } else {
        g_is.leaveAtMs = 0;
        bool onMiniArrow = false;
        if (!g_is.hover && g_is.viewKind == ViewKind::Music && g_is.viewBig != 1) {
            if (mx >= g_is.curShape.pill.right - 104.0f && mx <= g_is.curShape.pill.right &&
                my >= g_is.curShape.pill.top && my <= g_is.curShape.pill.bottom) {
                onMiniArrow = true;
            }
            for (const auto& b : g_is.buttons) if (PointInRectF(mx, my, b.rc)) { onMiniArrow = true; break; }
        }
        bool overPill = PointInRectF(mx, my, g_is.curShape.pill) && !onMiniArrow && g_is.viewKind != ViewKind::Line;
        if (!overPill) g_is.enterAtMs = 0;
        else if (!g_is.hover && g_is.enterAtMs == 0) g_is.enterAtMs = nowMs + 220ULL;
    }

    if (g_is.enterAtMs != 0 && nowMs >= g_is.enterAtMs) {
        g_is.enterAtMs = 0;
        g_is.hover = true;
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    }
    if (g_is.leaveAtMs != 0 && nowMs >= g_is.leaveAtMs) {
        g_is.leaveAtMs = 0;
        g_is.hover = false;
        g_is.peekKind = ViewKind::None;
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    }
}

void OpenShotBytesAsync(std::vector<uint8_t> bytes) {
    if (bytes.empty()) return;
    std::thread([bytes = std::move(bytes)]() {
        wchar_t td[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, td)) {
            std::wstring path = std::wstring(td) + L"nexusflow_shot.bmp";
            HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                WriteFile(hf, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr);
                CloseHandle(hf);
                ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
    }).detach();
}

bool CopyWstringToClipboard(HWND owner, const std::wstring& s) {
    if (s.empty() || !OpenClipboard(owner)) return false;
    EmptyClipboard();
    SIZE_T bytes = (s.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        if (void* p = GlobalLock(hg)) {
            memcpy(p, s.c_str(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
            CloseClipboard();
            return true;
        }
        GlobalFree(hg);
    }
    CloseClipboard();
    return false;
}

void BeginInlineInput(InlineMode m, const std::wstring& targetLabel, const std::wstring& replyId,
                      const std::wstring& initialText, ULONGLONG nowMs) {
    g_is.inlineMode = m;
    g_is.inlineTargetLabel = targetLabel;
    g_is.inlineReplyId = replyId;
    g_is.inlineText = initialText;
    g_lineCollapsed = false;
    g_manualHidden = false;
    if (g_islandHwnd) {
        LONG_PTR ex = GetWindowLongPtrW(g_islandHwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(g_islandHwnd, GWL_EXSTYLE, ex & ~(WS_EX_NOACTIVATE | WS_EX_TRANSPARENT));
        g_is.through = false;
        SetForegroundWindow(g_islandHwnd);
        SetFocus(g_islandHwnd);
    }
    ShowToast(ToastKind::Input, 60000ULL, ActiveToast{}, nowMs);
}

void EndInlineInput(bool commit, ULONGLONG nowMs) {
    if (g_is.inlineMode == InlineMode::None) return;
    const InlineMode m = g_is.inlineMode;
    const std::wstring txt = TrimWs(g_is.inlineText);
    const std::wstring rid = g_is.inlineReplyId;
    g_is.inlineMode = InlineMode::None;
    g_is.inlineText.clear();
    g_is.inlineReplyId.clear();
    g_is.inlineTargetLabel.clear();
    if (g_islandHwnd) {
        LONG_PTR ex = GetWindowLongPtrW(g_islandHwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(g_islandHwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
    }
    if (g_is.toast.kind == ToastKind::Input) g_is.toast = ActiveToast{};
    if (commit && m == InlineMode::Reply && !txt.empty() && !rid.empty()) {
        std::thread([rid, txt]() { SendPhoneNotificationReply(rid, txt); }).detach();
    } else if (commit && m == InlineMode::Note) {
        g_is.pinnedNote = txt;
        AppSetStringSetting(L"islandNote", g_is.pinnedNote);
        if (!g_is.pinnedNote.empty()) g_is.pinnedKind = ViewKind::Note;
        else if (g_is.pinnedKind == ViewKind::Note) g_is.pinnedKind = ViewKind::None;
    }
    ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
}

void PressButton(const char* name, float bx, float by, ULONGLONG nowMs) {
    AddRipple(true, bx, by, ViewAccentColor(g_is.viewKind));
    if (strcmp(name, "play") == 0) { g_is.lastWaveMs = nowMs; QueueMediaCmd({MediaCmdKind::Play}); }
    else if (strcmp(name, "prev") == 0) { g_is.lastWaveMs = nowMs; QueueMediaCmd({MediaCmdKind::Prev}); }
    else if (strcmp(name, "next") == 0) { g_is.lastWaveMs = nowMs; QueueMediaCmd({MediaCmdKind::Next}); }
    else if (strcmp(name, "shuffle") == 0) QueueMediaCmd({MediaCmdKind::Shuffle, 0.0, !g_is.media.shuffle});
    else if (strcmp(name, "repeat") == 0) {
        int nxt = (g_is.media.repeat == 0) ? 2 : ((g_is.media.repeat == 2) ? 1 : 0);
        QueueMediaCmd({MediaCmdKind::Repeat, 0.0, false, nxt});
    } else if (strcmp(name, "lyrics") == 0) {
        g_is.lyricsOpen = !g_is.lyricsOpen;
        g_is.lyricsManualOff = 0.0f;
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strncmp(name, "lseek_", 6) == 0 && g_is.media.active && g_is.media.canSeek && g_is.media.duration > 0.0) {
        int idx = name[6] - '0';
        if (idx >= 0 && idx < 8) {
            g_is.lyricsManualOff = 0.0f;
            QueueMediaCmd({MediaCmdKind::Seek, g_is.lyricSeekSecs[idx]});
        }
    } else if (strcmp(name, "seek_nosupp") == 0) {
        g_is.seekUnsupportedUntilMs = nowMs + 2400ULL;
    } else if (strcmp(name, "c_open") == 0 && g_is.sense.call.active) {
        std::thread(FocusOrLaunchCallApp, g_is.sense.call.exeBase, g_is.sense.call.launchUri).detach();
    } else if (strcmp(name, "c_mute") == 0 && g_is.sense.call.active && nowMs >= g_is.muteCooldownMs) {
        g_is.muteCooldownMs = nowMs + 450ULL;
        const bool wasMuted = g_is.sense.call.micMuted;
        const bool nextMuted = !wasMuted;
        g_mutePendingUntilMs.store(nowMs + 950ULL, std::memory_order_relaxed);
        g_overrideMute.store(nextMuted ? 1 : 0, std::memory_order_relaxed);
        g_is.sense.call.micMuted = nextMuted;
        {
            std::lock_guard<std::mutex> lock(g_senseMtx);
            if (g_senseState.call.active) g_senseState.call.micMuted = nextMuted;
        }
        AppPlayMuteSound(90);
        std::thread(ToggleCallMuteThread, g_is.sense.call.exeBase, nextMuted).detach();
    } else if (strcmp(name, "c_end") == 0 && g_is.sense.call.active && nowMs >= g_is.hangupCooldownMs) {
        g_is.hangupCooldownMs = nowMs + 4000ULL;
        std::thread(HangupCallThread, g_is.sense.call.exeBase).detach();
    } else if (strcmp(name, "toast_close") == 0) {
        g_is.toast = ActiveToast{};
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "shot_open") == 0) {
        std::vector<uint8_t> bytes = std::move(g_is.toast.shotBmpBytes);
        g_is.toast = ActiveToast{};
        OpenShotBytesAsync(std::move(bytes));
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "n_copy") == 0) {
        std::wstring cp = g_is.toast.copyText.empty() ? g_is.toast.body : g_is.toast.copyText;
        g_is.toast = ActiveToast{};
        CopyWstringToClipboard(g_islandHwnd, cp);
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "n_open") == 0) {
        std::wstring lnk = g_is.toast.link;
        g_is.toast = ActiveToast{};
        if (lnk == L"nexusflow://phone") {
            if (g_ctrlHwnd) PostMessageW(g_ctrlHwnd, WM_APP_OPEN_SETTINGS, 2, 0);
        } else if (!lnk.empty()) {
            ShellExecuteW(nullptr, L"open", lnk.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "n_read") == 0) {
        std::wstring rid = g_is.toast.replyId;
        g_is.toast = ActiveToast{};
        if (!rid.empty()) std::thread([rid]() { SendPhoneMarkRead(rid); }).detach();
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "n_reply") == 0) {
        std::wstring lbl = g_is.toast.title.empty() ? g_is.toast.app : g_is.toast.title;
        std::wstring rid = g_is.toast.replyId;
        BeginInlineInput(InlineMode::Reply, lbl, rid, L"", nowMs);
    } else if (strcmp(name, "tr_copy") == 0) {
        std::wstring txt = g_is.toast.body;
        g_is.toast = ActiveToast{};
        CopyWstringToClipboard(g_islandHwnd, txt);
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "tr_pin") == 0) {
        g_is.pinnedNote = TrimWs(g_is.toast.body);
        AppSetStringSetting(L"islandNote", g_is.pinnedNote);
        if (!g_is.pinnedNote.empty()) g_is.pinnedKind = ViewKind::Note;
        g_is.toast = ActiveToast{};
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    } else if (strcmp(name, "input_cancel") == 0) {
        EndInlineInput(false, nowMs);
    } else if (strcmp(name, "note_edit") == 0) {
        BeginInlineInput(InlineMode::Note, L"", L"", g_is.pinnedNote, nowMs);
    } else if (strcmp(name, "note_clear") == 0) {
        g_is.pinnedNote.clear();
        AppSetStringSetting(L"islandNote", L"");
        if (g_is.pinnedKind == ViewKind::Note) g_is.pinnedKind = ViewKind::None;
        ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
    }
}

void PlaceIslandWindow();

LRESULT CALLBACK IslandWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ULONGLONG nowMs = GetTickCount64();
    float lx = static_cast<float>(GET_X_LPARAM(lp)) / std::max(0.5f, g_is.dpiScale);
    float ly = static_cast<float>(GET_Y_LPARAM(lp)) / std::max(0.5f, g_is.dpiScale);

    switch (msg) {
    case WM_SETCURSOR: {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        float hx = static_cast<float>(pt.x) / std::max(0.5f, g_is.dpiScale);
        float hy = static_cast<float>(pt.y) / std::max(0.5f, g_is.dpiScale);
        bool overHot = false;
        for (const auto& b : g_is.buttons) if (PointInRectF(hx, hy, b.rc)) { overHot = true; break; }
        if (!overHot) {
            for (int i = 0; i < 3; ++i) if (g_is.hasSmall[i] && PointInRectF(hx, hy, g_is.smallRc[i])) { overHot = true; break; }
        }
        if (!overHot && g_is.hasPetRc && PointInRectF(hx, hy, g_is.petRc)) overHot = true;
        SetCursor(LoadCursorW(nullptr, overHot ? IDC_HAND : IDC_ARROW));
        return TRUE;
    }
    case WM_MOUSEACTIVATE:
        return (g_is.inlineMode != InlineMode::None) ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_KILLFOCUS:
        if (g_is.inlineMode != InlineMode::None) EndInlineInput(false, nowMs);
        return 0;
    case WM_KEYDOWN:
        if (g_is.inlineMode != InlineMode::None) {
            if (wp == VK_RETURN) { EndInlineInput(true, nowMs); return 0; }
            if (wp == VK_ESCAPE) { EndInlineInput(false, nowMs); return 0; }
            if (wp == VK_BACK) { if (!g_is.inlineText.empty()) g_is.inlineText.pop_back(); return 0; }
            if (wp == 'V' && (GetKeyState(VK_CONTROL) < 0)) {
                if (OpenClipboard(hwnd)) {
                    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                        if (const wchar_t* s = static_cast<const wchar_t*>(GlobalLock(h))) {
                            for (const wchar_t* p = s; *p && g_is.inlineText.size() < 220; ++p) {
                                if (*p >= 32) g_is.inlineText.push_back(*p);
                            }
                            GlobalUnlock(h);
                        }
                    }
                    CloseClipboard();
                }
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_CHAR:
        if (g_is.inlineMode != InlineMode::None) {
            wchar_t ch = static_cast<wchar_t>(wp);
            if (ch >= 32 && ch != 127 && g_is.inlineText.size() < 220) {
                g_is.inlineText.push_back(ch);
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN: {
        g_is.swiping = false;
        if (g_is.viewKind == ViewKind::Line) {
            g_lineCollapsed = false;
            g_is.browserLineSuppressUntilMs = nowMs + 8000ULL;
            g_is.hover = false;
            ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
            return 0;
        }
        if (!PointOverIsland(lx, ly)) return 0;
        g_is.swiping = true;
        GetCursorPos(&g_is.swipeStart);

        // Weather bubble click -> launch across into center
        if (g_is.hasSmall[2] && g_is.spWbub.x > 0.5f && PointInRectF(lx, ly, g_is.smallRc[2])) {
            TriggerSwapBlob(g_is.smallRc[2], ViewKind::Weather, nowMs);
            g_is.peekKind = ViewKind::Weather;
            g_is.peekUntilMs = nowMs + 8000ULL;
            g_is.toast.kind = ToastKind::None;
            AddRipple(true, lx, ly, HexCol(kColSky));
            ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
            return 0;
        }
        // Secondary bubble click -> swap & pin
        ViewKind sideKinds[2] = {g_is.secondKind, g_is.thirdKind};
        float sideSpr[2] = {g_is.spBub.x, g_is.spBub2.x};
        for (int i : {1, 0}) {
            if (g_is.hasSmall[i] && sideKinds[i] != ViewKind::None && sideSpr[i] > 0.5f && PointInRectF(lx, ly, g_is.smallRc[i])) {
                TriggerSwapBlob(g_is.smallRc[i], sideKinds[i], nowMs);
                g_is.pinnedKind = sideKinds[i];
                g_is.toast.kind = ToastKind::None;
                AddRipple(true, lx, ly, ViewAccentColor(sideKinds[i]));
                ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
                return 0;
            }
        }
        // Button / slider click (checked BEFORE pet hit-rect so buttons never get shadowed)
        for (const auto& b : g_is.buttons) {
            if (!PointInRectF(lx, ly, b.rc)) continue;
            for (const auto& bar : g_is.bars) {
                if (strcmp(bar.id, b.id) == 0) {
                    g_is.dragBarId = b.id;
                    g_is.dragBarFrac = std::clamp((lx - bar.rc.left) / std::max(1.0f, bar.rc.right - bar.rc.left), 0.0f, 1.0f);
                    if (g_is.dragBarId == "vol") {
                        SetMasterVolumeScalar(g_is.dragBarFrac);
                        g_is.toast.value01 = g_is.dragBarFrac;
                        g_is.toast.muted = false;
                        g_is.toast.untilMs = nowMs + 1800ULL;
                    }
                    SetCapture(hwnd);
                    return 0;
                }
            }
            PressButton(b.id, (b.rc.left + b.rc.right) * 0.5f, (b.rc.top + b.rc.bottom) * 0.5f, nowMs);
            return 0;
        }
        if (g_is.hasPetRc && PointInRectF(lx, ly, g_is.petRc)) {
            g_is.petHappyUntilMs = nowMs + 2400ULL;
            AddRipple(true, lx, ly, HexCol(0xFF5C8A));
            return 0;
        }

        AddRipple(true, lx, ly, ViewAccentColor(g_is.viewKind));
        if (g_is.viewKind == ViewKind::Toast) {
            if (g_is.toast.kind == ToastKind::Input || g_is.toast.kind == ToastKind::Translate) {
                return 0;
            }
            ActiveToast clicked = std::move(g_is.toast);
            g_is.toast = ActiveToast{};
            if (clicked.kind == ToastKind::Shot && !clicked.shotBmpBytes.empty()) {
                OpenShotBytesAsync(std::move(clicked.shotBmpBytes));
            } else if (clicked.kind == ToastKind::Notif && !clicked.link.empty()) {
                if (clicked.link == L"nexusflow://phone") {
                    if (g_ctrlHwnd) PostMessageW(g_ctrlHwnd, WM_APP_OPEN_SETTINGS, 2, 0);
                } else {
                    ShellExecuteW(nullptr, L"open", clicked.link.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            }
            ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
        } else if (g_is.viewKind == ViewKind::Note && g_is.hover && GetDynamicIslandConfigSnapshot().showQuickTools) {
            BeginInlineInput(InlineMode::Note, L"", L"", g_is.pinnedNote, nowMs);
        } else if (!g_is.hover) {
            g_is.hover = true;
            ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        if (g_is.viewKind == ViewKind::Toast || g_is.viewKind == ViewKind::Line) return 0;
        for (const auto& b : g_is.buttons) if (PointInRectF(lx, ly, b.rc)) return 0;
        if (g_is.viewKind == ViewKind::Music) OpenPlayerSource(g_is.media.source);
        else if (g_is.viewKind == ViewKind::Weather) {
            ShellExecuteW(nullptr, L"open", L"https://open-meteo.com", nullptr, nullptr, SW_SHOWNORMAL);
        } else if (g_is.viewKind == ViewKind::Call && g_is.sense.call.active) {
            std::thread(FocusOrLaunchCallApp, g_is.sense.call.exeBase, g_is.sense.call.launchUri).detach();
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (!g_is.dragBarId.empty()) {
            for (const auto& bar : g_is.bars) {
                if (g_is.dragBarId == bar.id) {
                    g_is.dragBarFrac = std::clamp((lx - bar.rc.left) / std::max(1.0f, bar.rc.right - bar.rc.left), 0.0f, 1.0f);
                    if (g_is.dragBarId == "vol") {
                        SetMasterVolumeScalar(g_is.dragBarFrac);
                        g_is.toast.value01 = g_is.dragBarFrac;
                        g_is.toast.muted = false;
                        g_is.toast.untilMs = nowMs + 1800ULL;
                    }
                    break;
                }
            }
        } else if (g_is.swiping && (wp & MK_LBUTTON)) {
            POINT pt{}; GetCursorPos(&pt);
            int dy = pt.y - g_is.swipeStart.y, dx = pt.x - g_is.swipeStart.x;
            if (g_is.viewKind == ViewKind::Toast && g_is.inlineMode == InlineMode::None &&
                ((dy < -16 && std::abs(dy) > std::abs(dx)) || std::abs(dx) > 34)) {
                g_is.swiping = false;
                g_is.toast = ActiveToast{};
                AddRipple(true, lx, ly, HexCol(0x94A3B8));
                ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
            } else if (dy < -18 && std::abs(dy) > std::abs(dx)) {
                g_is.swiping = false;
                g_lineCollapsed = true;
                g_is.browserLineSuppressUntilMs = 0;
                g_is.hover = false;
                g_is.peekKind = ViewKind::None;
                ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        g_is.swiping = false;
        g_is.leaveAtMs = 0;
        if (!g_is.dragBarId.empty()) {
            if (g_is.dragBarId == "seek" && g_is.media.active && g_is.media.duration > 0.0) {
                const double sec = g_is.dragBarFrac * g_is.media.duration;
                g_is.media.position = sec;
                g_is.media.readMs = nowMs;
                QueueMediaCmd({MediaCmdKind::Seek, sec});
            }
            g_is.dragBarId.clear();
            ReleaseCapture();
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (g_is.dragBarId == "seek" && g_is.media.active && g_is.media.duration > 0.0) {
            const double sec = g_is.dragBarFrac * g_is.media.duration;
            g_is.media.position = sec;
            g_is.media.readMs = nowMs;
            QueueMediaCmd({MediaCmdKind::Seek, sec});
        }
        g_is.dragBarId.clear();
        return 0;
    case WM_RBUTTONUP: {
        HMENU menu = CreatePopupMenu();
        if (menu) {
            bool line = g_lineCollapsed.load();
            AppendMenuW(menu, MF_STRING, 1, L"Настройки Острова…");
            AppendMenuW(menu, MF_STRING, 2, line ? L"Развернуть из линии (Ctrl+Alt+L)" : L"Свернуть в линию (Ctrl+Alt+L)");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 21, L"Перевести / посчитать (Ctrl+Alt+T)");
            AppendMenuW(menu, MF_STRING, 22, L"Заметка на Остров (Ctrl+Alt+N)");
            if (!g_is.pinnedNote.empty()) AppendMenuW(menu, MF_STRING, 23, L"Убрать заметку");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 20, L"Растяг 1440×1080 ↔ 16:9 (Ctrl+Alt+R)");
            AppendMenuW(menu, MF_STRING, 3, L"Скрыть Остров (Ctrl+Alt+I)");
            POINT pt{}; GetCursorPos(&pt);
            SetForegroundWindow(hwnd);
            int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(menu);
            if (cmd == 1 && g_ctrlHwnd) PostMessageW(g_ctrlHwnd, WM_APP_OPEN_SETTINGS, 2, 0);
            else if (cmd == 2) { g_lineCollapsed = !line; g_is.browserLineSuppressUntilMs = 0; g_is.hover = false; ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs); }
            else if (cmd == 3) { g_manualHidden = true; g_is.hover = false; g_is.inlineMode = InlineMode::None; ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs); }
            else if (cmd == 21) { PostMessageW(hwnd, WM_HOTKEY, kHotkeyTranslateId, 0); }
            else if (cmd == 22) { BeginInlineInput(InlineMode::Note, L"", L"", g_is.pinnedNote, nowMs); }
            else if (cmd == 23) {
                g_is.pinnedNote.clear();
                AppSetStringSetting(L"islandNote", L"");
                if (g_is.pinnedKind == ViewKind::Note) g_is.pinnedKind = ViewKind::None;
                ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
            }
            else if (cmd == 20) {
                std::wstring st;
                bool stretched = false;
                ToggleStretched1440Display(nullptr, stretched, st);
                InvalidateDisplayStretchCache();
                PlaceIslandWindow();
                ActiveToast t; t.code = stretched ? L"4:3" : L"16:9"; t.body = stretched ? L"1440×1080" : L"Родное 16:9";
                ShowToast(ToastKind::Layout, 2000ULL, std::move(t), nowMs);
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int d = GET_WHEEL_DELTA_WPARAM(wp);
        if (g_is.viewKind == ViewKind::Music && g_is.viewBig == 1 && g_is.lyricsOpen && g_is.lyrics.found) {
            g_is.lyricsManualOff += (d > 0 ? -36.0f : 36.0f);
            float maxOff = std::max(0.0f, static_cast<float>(g_is.lyrics.lines.size()) * 24.0f);
            g_is.lyricsManualOff = std::clamp(g_is.lyricsManualOff, -maxOff, maxOff);
            return 0;
        }
        float v = 0.0f; bool muted = false;
        ReadAudioState(v, muted, nullptr);
        if (v >= 0.0f) {
            v = std::clamp(v + (d > 0 ? 0.02f : -0.02f), 0.0f, 1.0f);
            SetMasterVolumeScalar(v);
            g_is.lastPolledVol = v;
            g_is.lastPolledMute = false;
            if (GetDynamicIslandConfigSnapshot().showVolume) {
                ActiveToast t; t.value01 = v; t.muted = false;
                ShowToast(ToastKind::Volume, 1800ULL, std::move(t), nowMs);
            }
        }
        return 0;
    }
    case WM_CLIPBOARDUPDATE:
        if (GetDynamicIslandConfigSnapshot().showClipboard) {
            DWORD seq = GetClipboardSequenceNumber();
            if (seq != g_is.lastClipSeq && nowMs > 2500ULL) {
                g_is.lastClipSeq = seq;
                if (OpenClipboard(hwnd)) {
                    UINT excl1 = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
                    UINT excl2 = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
                    bool secret = (excl1 && IsClipboardFormatAvailable(excl1));
                    if (!secret && excl2 && IsClipboardFormatAvailable(excl2)) {
                        if (HANDLE hEx = GetClipboardData(excl2)) {
                            const void* ep = GlobalLock(hEx);
                            if (ep && GlobalSize(hEx) >= sizeof(DWORD) &&
                                *reinterpret_cast<const DWORD*>(ep) == 0) {
                                secret = true;
                            }
                            if (ep) GlobalUnlock(hEx);
                        }
                    }
                    ActiveToast t;
                    bool fire = false;
                    if (IsClipboardFormatAvailable(CF_DIB)) {
                        if (secret) {
                            t.body = L"Скрытое содержимое";
                            fire = true;
                        } else if (HANDLE h = GetClipboardData(CF_DIB)) {
                            SIZE_T sz = GlobalSize(h);
                            const uint8_t* ptr = static_cast<const uint8_t*>(GlobalLock(h));
                            if (ptr && sz >= 40 && sz <= (64ULL * 1024ULL * 1024ULL)) {
                                auto r32 = [&](size_t off) { return static_cast<uint32_t>(ptr[off]) | (ptr[off + 1] << 8) | (ptr[off + 2] << 16) | (ptr[off + 3] << 24); };
                                uint32_t hdrSz = r32(0), bits = r32(12) >> 16, comp = r32(16), used = r32(32);
                                uint32_t bw = r32(4), bh = static_cast<uint32_t>(std::abs(static_cast<int32_t>(r32(8))));
                                uint64_t extra = ((hdrSz == 40 && comp == 3) ? 12ULL : 0ULL) +
                                                 4ULL * (used > 0 ? used : (bits <= 8 ? (1U << bits) : 0U));
                                if (hdrSz >= 40 && hdrSz <= sz && bw > 0 && bh > 0 && bw <= 16384 && bh <= 16384 &&
                                    (14ULL + hdrSz + extra) <= (14ULL + sz)) {
                                    std::vector<uint8_t> bmp(14 + sz, 0);
                                    bmp[0] = 'B'; bmp[1] = 'M';
                                    uint32_t fsz = 14U + static_cast<uint32_t>(sz);
                                    uint32_t offBits = static_cast<uint32_t>(14ULL + hdrSz + extra);
                                    memcpy(&bmp[2], &fsz, 4); memcpy(&bmp[10], &offBits, 4); memcpy(&bmp[14], ptr, sz);
                                    if (DecodeBytesToPbgra(bmp.data(), bmp.size(), 240, t.thumb)) {
                                        t.thumbSeq = g_is.nextThumbSeq++;
                                        bool isRecentShot = (g_is.lastShotKeyMs > 0) && ((nowMs - g_is.lastShotKeyMs) < 90000ULL);
                                        if (isRecentShot) {
                                            g_is.lastShotKeyMs = 0;
                                            t.shotBmpBytes = std::move(bmp);
                                            t.shotW = bw; t.shotH = bh;
                                            GlobalUnlock(h);
                                            CloseClipboard();
                                            ShowToast(ToastKind::Shot, 4800ULL, std::move(t), nowMs);
                                            return 0;
                                        }
                                        t.body = L"Картинка";
                                        fire = true;
                                    }
                                }
                            }
                            if (ptr) GlobalUnlock(h);
                        }
                    } else if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                        const wchar_t* s = static_cast<const wchar_t*>(GlobalLock(h));
                        if (s) {
                            if (!secret) {
                                std::wstring txt = s;
                                for (auto& c : txt) if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
                                if (txt.size() > 64) txt = txt.substr(0, 62) + L"…";
                                t.body = txt;
                            }
                            GlobalUnlock(h);
                            fire = true;
                        }
                    }
                    CloseClipboard();
                    if (fire) ShowToast(ToastKind::Clip, 2200ULL, std::move(t), nowMs);
                }
            }
        }
        return 0;
    case WM_HOTKEY:
        if (wp == kHotkeyId) {
            bool wasHidden = g_manualHidden.load();
            g_manualHidden = !wasHidden;
            if (wasHidden) {
                ActiveToast t;
                ShowToast(ToastKind::IslandOn, 1500ULL, std::move(t), nowMs);
            }
        } else if (wp == kHotkeyLineId) {
            if (g_manualHidden.load()) g_manualHidden = false;
            g_lineCollapsed = !g_lineCollapsed.load();
            g_is.hover = false;
            g_is.peekKind = ViewKind::None;
            ArrangeAndRetarget(GetDynamicIslandConfigSnapshot(), nowMs);
        } else if (wp == kHotkeyStretchId) {
            std::wstring st;
            bool stretched = false;
            ToggleStretched1440Display(nullptr, stretched, st);
            InvalidateDisplayStretchCache();
            PlaceIslandWindow();
            ActiveToast t; t.code = stretched ? L"4:3" : L"16:9"; t.body = stretched ? L"1440×1080" : L"Родное 16:9";
            ShowToast(ToastKind::Layout, 2000ULL, std::move(t), nowMs);
        } else if (wp == kHotkeyTranslateId && GetDynamicIslandConfigSnapshot().showQuickTools) {
            std::thread([]() {
                // Wait briefly for Alt key release so Ctrl+C copies highlighted text cleanly
                for (int i = 0; i < 16 && ((GetAsyncKeyState(VK_MENU) < 0) || (GetAsyncKeyState(VK_CONTROL) < 0)); ++i) {
                    Sleep(15);
                }
                INPUT inp[4]{};
                inp[0].type = INPUT_KEYBOARD; inp[0].ki.wVk = VK_CONTROL;
                inp[1].type = INPUT_KEYBOARD; inp[1].ki.wVk = 'C';
                inp[2].type = INPUT_KEYBOARD; inp[2].ki.wVk = 'C'; inp[2].ki.dwFlags = KEYEVENTF_KEYUP;
                inp[3].type = INPUT_KEYBOARD; inp[3].ki.wVk = VK_CONTROL; inp[3].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(4, inp, sizeof(INPUT));
                Sleep(60);
                std::wstring txt;
                if (OpenClipboard(nullptr)) {
                    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                        if (const wchar_t* s = static_cast<const wchar_t*>(GlobalLock(h))) {
                            txt = s;
                            GlobalUnlock(h);
                        }
                    }
                    CloseClipboard();
                }
                if (!TrimWs(txt).empty()) RunTranslateOrMathAsync(txt);
            }).detach();
        } else if (wp == kHotkeyNoteId && GetDynamicIslandConfigSnapshot().showQuickTools) {
            BeginInlineInput(InlineMode::Note, L"", L"", g_is.pinnedNote, nowMs);
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        g_is.ReleaseGpu();
        g_is.winPxW = 0;
        g_is.winPxH = 0;
        return DefWindowProcW(hwnd, msg, wp, lp);
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void PollIslandSensors(const DynamicIslandConfig& cfg, ULONGLONG nowMs) {
    // 1. Async Media & Lyrics Sync + track-change banner & ripple
    {
        std::lock_guard<std::mutex> lock(g_mediaMtx);
        g_is.media = g_mediaState;
    }
    {
        std::lock_guard<std::mutex> lock(g_lyricsMtx);
        g_is.lyrics = g_lyricsState;
    }
    if (g_is.media.active) {
        std::wstring key = g_is.media.title + L"\x1F" + g_is.media.artist;
        bool songChanged = (key != g_is.lastSongKey);
        bool hadSong = !g_is.lastSongKey.empty();
        if (songChanged) {
            g_is.lastSongKey = key;
            g_is.lyricsManualOff = 0.0f;
            g_is.lyricsScrollY = 0.0f;
            if (hadSong && g_is.media.playing) {
                g_is.miniMusicUntilMs = nowMs + 3500ULL;
                if ((nowMs - g_is.lastWaveMs) > 2500ULL) {
                    g_is.lastWaveMs = nowMs;
                    AddRipple(false, 0, 0, g_is.media.accent);
                }
            }
        }
        if (g_is.lastSongWasPlaying != g_is.media.playing && g_is.viewKind == ViewKind::Music) {
            if ((nowMs - g_is.lastWaveMs) > 2500ULL) {
                g_is.lastWaveMs = nowMs;
                AddRipple(false, 0, 0, g_is.media.accent);
            }
        }
        g_is.lastSongWasPlaying = g_is.media.playing;
    } else {
        g_is.lastSongWasPlaying = false;
    }

    // 2. Async Privacy / Call / Notifications / Downloads / GameStats sync
    {
        std::lock_guard<std::mutex> lock(g_senseMtx);
        g_is.sense = g_senseState;
        g_is.dl = g_is.sense.dl;
        g_is.stats = g_is.sense.stats;
        const bool activeNotifBusy = (g_is.toast.kind == ToastKind::Notif && nowMs < g_is.toast.untilMs);
        if (cfg.showNotifications && !g_senseNotes.empty() && !activeNotifBusy && g_is.inlineMode == InlineMode::None) {
            NoteToast n = std::move(g_senseNotes.front());
            g_senseNotes.pop_front();
            ActiveToast t;
            t.app = n.app; t.title = n.title; t.body = n.body; t.link = n.link; t.replyId = n.replyId; t.copyText = n.copyText; t.color = n.color;
            LogNotifDiag(L"[ISLAND] ShowToast app=" + t.app + L" title=" + t.title);
            ShowToast(ToastKind::Notif, 5500ULL, std::move(t), nowMs);
            AddRipple(false, 0, 0, HexCol(n.color));
        } else if (!cfg.showNotifications) {
            g_senseNotes.clear();
        }
    }
    if (g_is.inlineMode == InlineMode::None) {
        PendingSettingToast stToast;
        bool hasSetting = false;
        {
            std::lock_guard<std::mutex> lock(g_settingMtx);
            if (g_settingToast.pending) {
                stToast = std::move(g_settingToast);
                g_settingToast.pending = false;
                hasSetting = true;
            }
        }
        if (hasSetting && cfg.enabled && !g_manualHidden.load()) {
            ActiveToast t;
            t.title = stToast.label;
            t.body = stToast.valueText;
            t.flag = stToast.isSaved;
            ShowToast(ToastKind::Setting, stToast.isSaved ? 2800ULL : 2100ULL, std::move(t), nowMs);
            AddRipple(false, 0, 0, HexCol(stToast.isSaved ? kColGreen : kColSky));
        }
    }
    if (cfg.showQuickTools && g_is.inlineMode == InlineMode::None) {
        TranslateToastResult trRes;
        bool hasTr = false;
        {
            std::lock_guard<std::mutex> lock(g_trMtx);
            if (g_hasTrPending) {
                trRes = std::move(g_trPending);
                g_hasTrPending = false;
                hasTr = true;
            }
        }
        if (hasTr) {
            ActiveToast t;
            t.app = trRes.isMath ? (L"Калькулятор · " + trRes.src) : L"Перевод RU ↔ EN";
            t.body = trRes.dst;
            ShowToast(ToastKind::Translate, 7500ULL, std::move(t), nowMs);
            AddRipple(false, 0, 0, HexCol(kColSky));
        }
    }
    if (g_is.sense.call.active) {
        g_is.lvlThem = std::max(std::min(1.0f, g_is.sense.call.peakThem * 2.2f), g_is.lvlThem * 0.78f);
        g_is.lvlMe = std::max(std::min(1.0f, g_is.sense.call.peakMe * 2.2f), g_is.lvlMe * 0.78f);
        if (!g_is.callWasActive) {
            g_is.peekKind = ViewKind::Call; g_is.peekUntilMs = nowMs + 4000ULL;
            AddRipple(false, 0, 0, HexCol(g_is.sense.call.accent));
        }
    }
    g_is.callWasActive = g_is.sense.call.active;

    // 3. Layout & CapsLock
    if (cfg.showLayout) {
        HWND fg = GetForegroundWindow();
        if (fg) {
            HKL cur = GetKeyboardLayout(GetWindowThreadProcessId(fg, nullptr));
            if (fg == g_is.lastLayoutFg && g_is.lastLayout != nullptr && cur != g_is.lastLayout) {
                LANGID lid = LOWORD(reinterpret_cast<ULONG_PTR>(cur));
                wchar_t iso[16]{}, full[64]{};
                GetLocaleInfoW(lid, LOCALE_SISO639LANGNAME, iso, 16);
                GetLocaleInfoW(lid, LOCALE_SLOCALIZEDLANGUAGENAME, full, 64);
                for (auto& c : iso) c = static_cast<wchar_t>(towupper(c));
                if (full[0]) full[0] = static_cast<wchar_t>(towupper(full[0]));
                ActiveToast t; t.code = iso[0] ? iso : L"?"; t.body = full[0] ? full : L"Язык";
                ShowToast(ToastKind::Layout, 1400ULL, std::move(t), nowMs);
            }
            g_is.lastLayoutFg = fg;
            g_is.lastLayout = cur;
        }
    }
    if (cfg.showCapsLock) {
        int caps = (GetKeyState(VK_CAPITAL) & 1) ? 1 : 0;
        if (g_is.lastCaps >= 0 && caps != g_is.lastCaps) {
            ActiveToast t; t.flag = (caps != 0);
            ShowToast(ToastKind::Caps, 1500ULL, std::move(t), nowMs);
        }
        g_is.lastCaps = caps;
    }

    // 4. Endpoint volume & device switches (~350ms / 3s)
    if ((nowMs - g_is.lastAudioPollMs) >= 350) {
        bool checkDev = ((nowMs - g_is.lastAudioPollMs) >= 3000) || g_is.lastAudioDevId.empty();
        g_is.lastAudioPollMs = nowMs;
        float v = -1.0f; bool m = false; std::wstring devId;
        ReadAudioState(v, m, checkDev ? &devId : nullptr);
        if (checkDev && !devId.empty()) {
            if (!g_is.lastAudioDevId.empty() && devId != g_is.lastAudioDevId && cfg.showAudioSwitch) {
                ActiveToast t; t.body = L"Переключено";
                ShowToast(ToastKind::Device, 2400ULL, std::move(t), nowMs);
            }
            g_is.lastAudioDevId = devId;
        }
        if (v >= 0.0f && g_is.lastPolledVol >= 0.0f &&
            (static_cast<int>(std::lround(v * 100.0f)) != static_cast<int>(std::lround(g_is.lastPolledVol * 100.0f)) || m != g_is.lastPolledMute)) {
            if (cfg.showVolume && g_is.dragBarId != "vol" &&
                !(g_is.toast.kind == ToastKind::Notif && nowMs < g_is.toast.untilMs)) {
                ActiveToast t; t.value01 = v; t.muted = m;
                ShowToast(ToastKind::Volume, 1800ULL, std::move(t), nowMs);
            }
        }
        if (v >= 0.0f) { g_is.lastPolledVol = v; g_is.lastPolledMute = m; }
    }

    // 5. Weather precipitation alerts
    if (cfg.showWeather && g_is.toast.kind == ToastKind::None) {
        WeatherSnapshot wx = GetWeatherSnapshot();
        if (wx.valid && !wx.precipAlert.empty() && wx.precipAlert != g_is.lastWxAlert) {
            g_is.lastWxAlert = wx.precipAlert;
            ActiveToast t; t.body = wx.precipAlert; t.tempC = wx.tempC; t.isSnow = wx.precipIsSnow;
            ShowToast(ToastKind::Weather, 4800ULL, std::move(t), nowMs);
        }
    }
}

void PlaceIslandWindow() {
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    RECT rc{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (GetMonitorInfoW(mon, &mi)) rc = mi.rcMonitor;
    g_is.monLeft = rc.left;
    g_is.monTop = rc.top;
    g_is.monW = std::max<int>(640, rc.right - rc.left);
    g_is.monH = std::max<int>(480, rc.bottom - rc.top);
    UINT dpi = GetDpiForWindow(g_islandHwnd);
    g_is.dpiScale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;

    int winPxW = std::max(320, static_cast<int>(std::lround(kWinW * g_is.dpiScale)));
    int winPxH = std::max(80, static_cast<int>(std::lround(kWinH * g_is.dpiScale)));
    int winX = g_is.monLeft + (g_is.monW - winPxW) / 2;
    int winY = g_is.monTop;
    SetIslandScreenArea(RECT{winX, winY, winX + winPxW, winY + winPxH});

    RECT cur{}; GetWindowRect(g_islandHwnd, &cur);
    if (!g_is.gpuReady || cur.left != winX || cur.top != winY ||
        (cur.right - cur.left) != winPxW || (cur.bottom - cur.top) != winPxH) {
        SetWindowPos(g_islandHwnd, HWND_TOPMOST, winX, winY, winPxW, winPxH, SWP_NOACTIVATE);
        EnsureIslandGpuTargets(g_islandHwnd, winPxW, winPxH);
        if (g_frostEv) SetEvent(g_frostEv);
    }
}

DWORD WINAPI IslandThreadProc(LPVOID) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = IslandWndProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = kIslandClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    RegisterClassExW(&wc);

    g_islandHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        kIslandClass, L"Динамический остров", WS_POPUP, 0, 0, 1100, 200, nullptr, nullptr, g_hInst, nullptr);

    if (g_islandHwnd) {
        SetPropW(g_islandHwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(1));
        SetLayeredWindowAttributes(g_islandHwnd, 0, 255, LWA_ALPHA);
        SetWindowDisplayAffinity(g_islandHwnd, WDA_EXCLUDEFROMCAPTURE);
        AddClipboardFormatListener(g_islandHwnd);
        g_is.pinnedNote = TrimWs(AppStringSetting::make(L"islandNote").get());
        {
            const DynamicIslandConfig initCfg = GetDynamicIslandConfigSnapshot();
            if (initCfg.hotkeyEnabled) {
                RegisterHotKey(g_islandHwnd, kHotkeyId, MOD_CONTROL | MOD_ALT, 'I');
                RegisterHotKey(g_islandHwnd, kHotkeyLineId, MOD_CONTROL | MOD_ALT, 'L');
                RegisterHotKey(g_islandHwnd, kHotkeyStretchId, MOD_CONTROL | MOD_ALT, 'R');
                if (initCfg.showQuickTools) {
                    RegisterHotKey(g_islandHwnd, kHotkeyTranslateId, MOD_CONTROL | MOD_ALT, 'T');
                    RegisterHotKey(g_islandHwnd, kHotkeyNoteId, MOD_CONTROL | MOD_ALT, 'N');
                }
            }
        }
        PlaceIslandWindow();
    }

    g_kbdHook = SetWindowsHookExW(WH_KEYBOARD_LL, IslandKbdHookProc, g_hInst, 0);
    DWORD hookFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    const DWORD evs[4][2] = {
        {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND},
        {EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND},
        {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE},
        {EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE}
    };
    for (auto& p : evs) {
        if (HWINEVENTHOOK hk = SetWinEventHook(p[0], p[1], nullptr, WinEventMoved, 0, 0, hookFlags)) {
            g_is.winHooks.push_back(hk);
        }
    }

    g_mediaEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_lyricsEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_frostEv = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    g_mediaThread = CreateThread(nullptr, 0, MediaWorkerProc, nullptr, 0, nullptr);
    g_lyricsThread = CreateThread(nullptr, 0, LyricsWorkerProc, nullptr, 0, nullptr);
    g_senseThread = CreateThread(nullptr, 0, SenseWorkerProc, nullptr, 0, nullptr);
    g_frostThread = CreateThread(nullptr, 0, FrostWorkerProc, nullptr, 0, nullptr);

    ULONGLONG lastTick = GetTickCount64();
    ULONGLONG lastPollMs = 0;
    MSG msg{};
    while (!g_stopping.load()) {
        bool forcePoll = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { g_stopping = true; break; }
            if (msg.message == WM_APP_ISLAND_VOL) {
                std::lock_guard<std::mutex> lock(g_volMtx);
                if (GetDynamicIslandConfigSnapshot().showVolume) {
                    ActiveToast t; t.value01 = g_volScalar; t.muted = false;
                    ShowToast(ToastKind::Volume, 1800ULL, std::move(t), GetTickCount64());
                }
            } else if (msg.message == WM_APP_ISLAND_PHONE || msg.message == WM_APP_ISLAND_TR || msg.message == WM_APP_ISLAND_SETTING) {
                forcePoll = true;
            } else if (msg.message == WM_APP_ISLAND_TOGGLE) {
                bool wasHidden = g_manualHidden.load();
                bool nextHidden = (msg.wParam == 1) ? (msg.lParam != 0) : !wasHidden;
                g_manualHidden = nextHidden;
                if (!nextHidden && wasHidden) {
                    ActiveToast t;
                    ShowToast(ToastKind::IslandOn, 1500ULL, std::move(t), GetTickCount64());
                }
                forcePoll = true;
            } else if (msg.message == WM_APP_ISLAND_LINE) {
                if (g_manualHidden.load()) g_manualHidden = false;
                bool nextLine = !g_lineCollapsed.load();
                g_lineCollapsed = nextLine;
                g_is.browserLineSuppressUntilMs = nextLine ? 0 : (GetTickCount64() + 8000ULL);
                g_is.hover = false;
                g_is.peekKind = ViewKind::None;
                forcePoll = true;
            } else if (msg.message == WM_APP_ISLAND_CFG && g_islandHwnd) {
                forcePoll = true;
                UnregisterHotKey(g_islandHwnd, kHotkeyId);
                UnregisterHotKey(g_islandHwnd, kHotkeyLineId);
                UnregisterHotKey(g_islandHwnd, kHotkeyStretchId);
                UnregisterHotKey(g_islandHwnd, kHotkeyTranslateId);
                UnregisterHotKey(g_islandHwnd, kHotkeyNoteId);
                const DynamicIslandConfig hkCfg = GetDynamicIslandConfigSnapshot();
                if (hkCfg.hotkeyEnabled) {
                    RegisterHotKey(g_islandHwnd, kHotkeyId, MOD_CONTROL | MOD_ALT, 'I');
                    RegisterHotKey(g_islandHwnd, kHotkeyLineId, MOD_CONTROL | MOD_ALT, 'L');
                    RegisterHotKey(g_islandHwnd, kHotkeyStretchId, MOD_CONTROL | MOD_ALT, 'R');
                    if (hkCfg.showQuickTools) {
                        RegisterHotKey(g_islandHwnd, kHotkeyTranslateId, MOD_CONTROL | MOD_ALT, 'T');
                        RegisterHotKey(g_islandHwnd, kHotkeyNoteId, MOD_CONTROL | MOD_ALT, 'N');
                    }
                }
                if (g_frostEv) SetEvent(g_frostEv);
            } else {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (g_stopping.load()) break;

        ULONGLONG now = GetTickCount64();
        float dt = std::clamp(static_cast<float>(now - lastTick) / 1000.0f, 0.004f, 0.04f);
        lastTick = now;

        DynamicIslandConfig cfg = GetDynamicIslandConfigSnapshot();
        g_is.fontK = std::clamp(cfg.fontScalePct, 80, 140) / 100.0f;
        const IslandEffectiveVisuals vis = ResolveEffectiveIslandTheme(cfg);
        if (vis.themeMode == 1) g_is.dark = true;
        else if (vis.themeMode == 2) g_is.dark = false;

        if (forcePoll || (now - lastPollMs) >= 120) {
            lastPollMs = now;
            PlaceIslandWindow();
            PollIslandSensors(cfg, now);
            ArrangeAndRetarget(cfg, now);
        }

        if (g_is.shown) {
            bool wantSpec = cfg.showMusic && g_is.media.active && g_is.media.playing && g_is.viewKind == ViewKind::Music;
            if (wantSpec && !g_is.specAcquired) { AcquireAudioSpectrum(); g_is.specAcquired = true; }
            else if (!wantSpec && g_is.specAcquired) { ReleaseAudioSpectrum(); g_is.specAcquired = false; }

            if (g_winMoved.exchange(false) && g_frostEv) SetEvent(g_frostEv);

            bool wantExcl = (cfg.showMode != 2) && (now >= g_revealUntilMs.load(std::memory_order_relaxed));
            if (wantExcl != g_is.captureExcluded && g_islandHwnd) {
                g_is.captureExcluded = wantExcl;
                SetWindowDisplayAffinity(g_islandHwnd, wantExcl ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
            }

            UpdatePassThroughAndHover(now);

            bool anim = false;
            for (Spring* s : {&g_is.spW, &g_is.spH, &g_is.spBub, &g_is.spBub2, &g_is.spWbub, &g_is.spAlpha, &g_is.spGlow}) {
                anim |= s->Step(dt);
            }
            if (g_is.fade < 1.0f) { g_is.fade = std::min(1.0f, g_is.fade + dt / 0.32f); anim = true; }
            while (!g_is.ripples.empty() && (now - g_is.ripples.front().startMs) >= 800ULL) g_is.ripples.pop_front();
            anim |= !g_is.ripples.empty() || g_is.swapActive;
            if (g_is.peekKind != ViewKind::None && now >= g_is.peekUntilMs) { g_is.peekKind = ViewKind::None; ArrangeAndRetarget(cfg, now); anim = true; }
            if (g_is.miniMusicUntilMs > 0 && now >= g_is.miniMusicUntilMs) { g_is.miniMusicUntilMs = 0; ArrangeAndRetarget(cfg, now); anim = true; }

            const bool wantForceOff = !cfg.enabled || g_manualHidden.load();
            if (g_is.viewKind == ViewKind::None &&
                (g_is.spAlpha.x <= 0.025f || (wantForceOff && g_is.spAlpha.x <= 0.06f) || (!anim && g_is.spAlpha.x <= 0.01f))) {
                g_is.spAlpha.Jump(0.0f);
                g_is.shown = false;
                UpdateIslandWindowRegion(nullptr, false);
                if (g_is.specAcquired) { ReleaseAudioSpectrum(); g_is.specAcquired = false; }
                ShowWindow(g_islandHwnd, SW_HIDE);
            } else {
                DrawIslandFrame(now);
            }

            const bool liveFx = wantSpec || !g_is.dragBarId.empty() || g_is.sense.call.active ||
                                cfg.showPet || (cfg.showDownloads && g_is.dl.active) ||
                                (g_is.inlineMode != InlineMode::None);
            DWORD waitMs = anim ? 14U : (liveFx ? 32U : 80U);
            MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
        } else {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 120U, QS_ALLINPUT);
        }
    }

    if (g_is.specAcquired) { ReleaseAudioSpectrum(); g_is.specAcquired = false; }
    for (HWINEVENTHOOK hk : g_is.winHooks) UnhookWinEvent(hk);
    g_is.winHooks.clear();
    if (g_kbdHook) { UnhookWindowsHookEx(g_kbdHook); g_kbdHook = nullptr; }

    if (g_mediaEv) SetEvent(g_mediaEv);
    if (g_lyricsEv) SetEvent(g_lyricsEv);
    if (g_frostEv) SetEvent(g_frostEv);
    if (g_mediaThread) { WaitForSingleObject(g_mediaThread, 2000); CloseHandle(g_mediaThread); g_mediaThread = nullptr; }
    if (g_lyricsThread) { WaitForSingleObject(g_lyricsThread, 2000); CloseHandle(g_lyricsThread); g_lyricsThread = nullptr; }
    if (g_senseThread) { WaitForSingleObject(g_senseThread, 2000); CloseHandle(g_senseThread); g_senseThread = nullptr; }
    if (g_frostThread) { WaitForSingleObject(g_frostThread, 2000); CloseHandle(g_frostThread); g_frostThread = nullptr; }
    if (g_mediaEv) { CloseHandle(g_mediaEv); g_mediaEv = nullptr; }
    if (g_lyricsEv) { CloseHandle(g_lyricsEv); g_lyricsEv = nullptr; }
    if (g_frostEv) { CloseHandle(g_frostEv); g_frostEv = nullptr; }

    ReleaseSharedWicFactory();
    g_is.ReleaseGpu();
    if (g_islandHwnd) {
        RemoveClipboardFormatListener(g_islandHwnd);
        UnregisterHotKey(g_islandHwnd, kHotkeyId);
        UnregisterHotKey(g_islandHwnd, kHotkeyLineId);
        UnregisterHotKey(g_islandHwnd, kHotkeyStretchId);
        UnregisterHotKey(g_islandHwnd, kHotkeyTranslateId);
        UnregisterHotKey(g_islandHwnd, kHotkeyNoteId);
        DestroyWindow(g_islandHwnd);
        g_islandHwnd = nullptr;
    }
    UnregisterClassW(kIslandClass, g_hInst);
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

} // namespace

void StartDynamicIsland(HINSTANCE instance, HWND controlHwnd) {
    if (g_thread) return;
    g_hInst = instance;
    g_ctrlHwnd = controlHwnd;
    g_stopping = false;
    g_thread = CreateThread(nullptr, 0, IslandThreadProc, nullptr, 0, &g_threadId);
}

void StopDynamicIsland() {
    g_stopping = true;
    if (g_threadId) PostThreadMessageW(g_threadId, WM_QUIT, 0, 0);
    if (g_thread) {
        WaitForSingleObject(g_thread, 6500);
        CloseHandle(g_thread);
        g_thread = nullptr;
        g_threadId = 0;
    }
}

void ApplyDynamicIslandConfig(const DynamicIslandConfig& cfg) {
    bool turnedOn = false;
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        turnedOn = (!g_cfg.enabled && cfg.enabled);
        g_cfg = cfg;
    }
    if (turnedOn) g_manualHidden = false;
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_CFG, 0, 0);
}

DynamicIslandConfig GetDynamicIslandConfigSnapshot() {
    std::lock_guard<std::mutex> lock(g_cfgMtx);
    return g_cfg;
}

DynamicIslandConfig LoadDynamicIslandConfigFromApp() {
    DynamicIslandConfig c;
    auto bVal = [&](const wchar_t* k, bool def) {
        std::wstring s = AppStringSetting::make(k).get();
        if (s.empty()) return def;
        return _wtoi(s.c_str()) != 0;
    };
    auto iVal = [&](const wchar_t* k, int lo, int hi, int def) {
        std::wstring s = AppStringSetting::make(k).get();
        if (s.empty()) return def;
        return std::clamp(_wtoi(s.c_str()), lo, hi);
    };
    c.enabled = bVal(L"islandEnabled", true);
    c.showMode = iVal(L"islandShowMode", 0, 2, 1);
    c.glassMode = iVal(L"islandGlassMode", 0, 2, 0);
    c.themeMode = iVal(L"islandThemeMode", 0, 2, 0);
    c.blurRadius = iVal(L"islandBlur", 0, 10, 6);
    c.opacity = iVal(L"islandOpacity", 25, 100, 96);
    c.fontScalePct = iVal(L"islandFontScale", 80, 140, 100);
    c.skin = iVal(L"islandSkin", 0, 3, 0);
    c.accent = iVal(L"islandAccent", 0, 5, 0);
    c.followAppTheme = bVal(L"islandFollowTheme", true);
    c.hotkeyEnabled = bVal(L"islandHotkey", true);
    c.showInGames = bVal(L"islandInGames", false);
    c.autoLineInBrowser = bVal(L"islandBrowserLine", true);
    c.showMusic = bVal(L"islandMusic", true);
    c.showVolume = bVal(L"islandVolume", true);
    c.showClipboard = bVal(L"islandClipboard", true);
    c.showLayout = bVal(L"islandLayout", true);
    c.showCapsLock = bVal(L"islandCaps", true);
    c.showAudioSwitch = bVal(L"islandAudio", true);
    c.showNotifications = bVal(L"islandNotify", true);
    c.showCalls = bVal(L"islandCalls", true);
    c.showWeather = bVal(L"islandWeather", true);
    c.showPet = bVal(L"islandPetEnabled", true);
    c.petSkin = iVal(L"islandPetSkin", 0, 2, 0);
    c.showDownloads = bVal(L"islandDownloads", true);
    c.showGameStats = bVal(L"islandGameStats", true);
    c.showQuickTools = bVal(L"islandTools", true);
    return c;
}

void SaveDynamicIslandConfigToApp(const DynamicIslandConfig& c) {
    AppSetStringSetting(L"islandEnabled", c.enabled ? L"1" : L"0");
    AppSetStringSetting(L"islandShowMode", std::to_wstring(std::clamp(c.showMode, 0, 2)));
    AppSetStringSetting(L"islandGlassMode", std::to_wstring(std::clamp(c.glassMode, 0, 2)));
    AppSetStringSetting(L"islandThemeMode", std::to_wstring(std::clamp(c.themeMode, 0, 2)));
    AppSetStringSetting(L"islandBlur", std::to_wstring(std::clamp(c.blurRadius, 0, 10)));
    AppSetStringSetting(L"islandOpacity", std::to_wstring(std::clamp(c.opacity, 25, 100)));
    AppSetStringSetting(L"islandFontScale", std::to_wstring(std::clamp(c.fontScalePct, 80, 140)));
    AppSetStringSetting(L"islandSkin", std::to_wstring(std::clamp(c.skin, 0, 3)));
    AppSetStringSetting(L"islandAccent", std::to_wstring(std::clamp(c.accent, 0, 5)));
    AppSetStringSetting(L"islandFollowTheme", c.followAppTheme ? L"1" : L"0");
    AppSetStringSetting(L"islandHotkey", c.hotkeyEnabled ? L"1" : L"0");
    AppSetStringSetting(L"islandInGames", c.showInGames ? L"1" : L"0");
    AppSetStringSetting(L"islandBrowserLine", c.autoLineInBrowser ? L"1" : L"0");
    AppSetStringSetting(L"islandMusic", c.showMusic ? L"1" : L"0");
    AppSetStringSetting(L"islandVolume", c.showVolume ? L"1" : L"0");
    AppSetStringSetting(L"islandClipboard", c.showClipboard ? L"1" : L"0");
    AppSetStringSetting(L"islandLayout", c.showLayout ? L"1" : L"0");
    AppSetStringSetting(L"islandCaps", c.showCapsLock ? L"1" : L"0");
    AppSetStringSetting(L"islandAudio", c.showAudioSwitch ? L"1" : L"0");
    AppSetStringSetting(L"islandNotify", c.showNotifications ? L"1" : L"0");
    AppSetStringSetting(L"islandCalls", c.showCalls ? L"1" : L"0");
    AppSetStringSetting(L"islandWeather", c.showWeather ? L"1" : L"0");
    AppSetStringSetting(L"islandPetEnabled", c.showPet ? L"1" : L"0");
    AppSetStringSetting(L"islandPetSkin", std::to_wstring(std::clamp(c.petSkin, 0, 2)));
    AppSetStringSetting(L"islandDownloads", c.showDownloads ? L"1" : L"0");
    AppSetStringSetting(L"islandGameStats", c.showGameStats ? L"1" : L"0");
    AppSetStringSetting(L"islandTools", c.showQuickTools ? L"1" : L"0");
}

void NotifyIslandVolume(float volume01, const std::wstring& appName) {
    {
        std::lock_guard<std::mutex> lock(g_volMtx);
        g_volScalar = std::clamp(volume01, 0.0f, 1.0f);
        g_volApp = appName;
    }
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_VOL, 0, 0);
}

void NotifyIslandPhoneNotification(const std::wstring& app, const std::wstring& title, const std::wstring& body, const std::wstring& replyId, const std::wstring& link, const std::wstring& copyText) {
    LogNotifDiag(L"[ISLAND_PHONE] app=" + app + L" title=" + title + L" reply=" + (replyId.empty() ? L"0" : L"1"));
    const std::wstring effApp = app.empty() ? L"Телефон" : app;
    const std::wstring effTitle = title.empty() ? effApp : title;
    RecordNotifStat(L"Телефон", effApp, effTitle, body, 0x32D74B);
    {
        std::lock_guard<std::mutex> lock(g_senseMtx);
        if (g_senseNotes.size() >= 16) g_senseNotes.pop_front();
        NoteToast nt;
        nt.app = effApp;
        nt.title = effTitle;
        nt.body = body;
        nt.replyId = replyId;
        nt.link = link;
        nt.copyText = copyText;
        nt.color = 0x32D74B; // crisp phone emerald badge
        g_senseNotes.push_back(std::move(nt));
    }
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_PHONE, 0, 0);
}

void NotifyIslandSettingChange(const std::wstring& label, const std::wstring& valueText, bool isSaved) {
    {
        std::lock_guard<std::mutex> lock(g_settingMtx);
        g_settingToast.label = label;
        g_settingToast.valueText = valueText;
        g_settingToast.isSaved = isSaved;
        g_settingToast.pending = true;
    }
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_SETTING, 0, 0);
}

void ToggleDynamicIslandVisibility() {
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_TOGGLE, 0, 0);
}

void SetDynamicIslandManuallyHidden(bool hidden) {
    g_manualHidden = hidden;
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_TOGGLE, 1, hidden ? 1 : 0);
}

bool IsDynamicIslandManuallyHidden() {
    return g_manualHidden.load();
}

bool IsDynamicIslandLineCollapsed() {
    return g_lineCollapsed.load();
}

void ToggleDynamicIslandLineMode() {
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_ISLAND_LINE, 0, 0);
}

IslandNotifStatsSnapshot GetIslandNotifStats() {
    SYSTEMTIME st{};
    std::wstring dateIso = CurrentDateIsoLocal(&st);
    IslandNotifStatsSnapshot snap;
    wchar_t dRu[32]{};
    swprintf_s(dRu, L"%02d.%02d.%04d", st.wDay, st.wMonth, st.wYear);
    snap.dateStr = dRu;

    std::lock_guard<std::mutex> lock(g_notifStatMtx);
    EnsureNotifStatsLoadedLocked(dateIso);

    std::unordered_map<std::wstring, IslandNotifSourceStat> srcMap;
    std::unordered_map<std::wstring, int> senderMap;

    for (const auto& e : g_notifStatLog) {
        if (e.dateIso != dateIso) continue;
        ++snap.totalToday;
        if (e.origin == L"Телефон") ++snap.phoneToday;
        else ++snap.pcToday;

        int hr = std::clamp<int>(e.st.wHour, 0, 23);
        ++snap.hourlyCounts[hr];

        std::wstring skey = e.origin + L"\x1F" + e.app;
        auto& ss = srcMap[skey];
        if (ss.app.empty()) {
            ss.app = e.app;
            ss.origin = e.origin;
            ss.color = e.color;
        }
        ++ss.count;

        if (!e.sender.empty()) {
            ++senderMap[e.sender];
        }
    }

    for (int h = 0; h < 24; ++h) {
        if (snap.hourlyCounts[h] > snap.peakHourCount) {
            snap.peakHourCount = snap.hourlyCounts[h];
            snap.peakHour = h;
        }
    }

    snap.sources.reserve(srcMap.size());
    for (auto& kv : srcMap) snap.sources.push_back(std::move(kv.second));
    std::sort(snap.sources.begin(), snap.sources.end(), [](const IslandNotifSourceStat& a, const IslandNotifSourceStat& b) {
        return a.count > b.count;
    });
    if (!snap.sources.empty()) {
        snap.topApp = snap.sources[0].app + L" (" + snap.sources[0].origin + L")";
        snap.topAppCount = snap.sources[0].count;
    }

    for (const auto& kv : senderMap) {
        if (kv.second > snap.topSenderCount) {
            snap.topSenderCount = kv.second;
            snap.topSender = kv.first;
        }
    }

    snap.recent.reserve(g_notifStatLog.size());
    for (auto it = g_notifStatLog.rbegin(); it != g_notifStatLog.rend(); ++it) {
        IslandNotifEntry out;
        out.timeStr = it->timeHmS;
        out.dateStr = it->dateIso;
        out.origin = it->origin;
        out.app = it->app;
        out.sender = it->sender;
        out.body = it->body;
        out.color = it->color;
        snap.recent.push_back(std::move(out));
    }
    return snap;
}

void ClearIslandNotifStats() {
    std::wstring dateIso = CurrentDateIsoLocal();
    std::lock_guard<std::mutex> lock(g_notifStatMtx);
    g_notifStatLoaded = true;
    g_notifStatDateIso = dateIso;
    g_notifStatLog.clear();
    DeleteFileW(NotifStatsFilePath().c_str());
}
