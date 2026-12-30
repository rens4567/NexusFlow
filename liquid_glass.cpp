#include "liquid_glass.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwmapi.lib")

namespace {

// HLSL shader ported and tuned for NexusFlow Liquid Glass cards (chromatic edge dispersion,
// SDF anti-aliased shadow, directional bevel + theme rim, cursor highlight & adaptive halo).
constexpr char kLiquidGlassHlsl[] = R"(
Texture2D tex : register(t0);
Texture2D content : register(t1);
SamplerState lin : register(s0);

cbuffer GlassCB : register(b0) {
    float4 win;     // xy: card top-left on monitor (phys px), zw: target size (phys px)
    float4 card;    // xy: inner card size (log px), z: dpi scale, w: darkMode (1 = dark glass)
    float4 desk;    // xy: monitor px size, zw: 1/monitor px size
    float4 mon;     // 0, 0, monW, monH
    float4 tint0;
    float4 tint1;
    float4 rimCol;
    float4 glowCol;
    float4 opt;     // x: haze, y: vivid, z: rimWidth, w: blurSigma
    float4 mouse;   // xy: mouse local (log px), z: mouseLight (0..1), w: blurDir (0=H, 1=V)
    float4 extra;   // x: radius (log px), y: shadowMargin (log px), z: opacity (0..1), w: clearGlass (0/1)
    float4 glowOpt; // x: glowStrength, y: dimFix, z: 0, w: 0
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs(uint i : SV_VertexID) {
    VSOut o;
    o.uv = float2((i << 1) & 2, i & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

static const float SMALL = 4.0;
static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);

float3 sampleDesk(float2 px) {
    return tex.SampleLevel(lin, clamp(px, mon.xy + 2.0, mon.zw - 2.0) * desk.zw, 0).rgb;
}

float4 ps_down(VSOut v) : SV_Target {
    float2 c = floor(v.pos.xy) * SMALL + 2.0;
    float3 s = 0;
    [unroll] for (int i = 0; i < 4; i++) {
        float2 off = float2((i & 1) ? 1.0 : -1.0, (i & 2) ? 1.0 : -1.0);
        s += tex.SampleLevel(lin, clamp(c + off, mon.xy + 0.5, mon.zw - 0.5) * desk.zw, 0).rgb;
    }
    return float4(s * 0.25, 1.0);
}

float4 ps_blur(VSOut v) : SV_Target {
    float sig = opt.w;
    float2 dir = (mouse.w > 0.5 ? float2(0.0, 1.0) : float2(1.0, 0.0)) * SMALL;
    float2 c = v.pos.xy * SMALL;
    float3 s = sampleDesk(c);
    float sum = 1.0;
    if (sig < 0.05) return float4(s, 1.0);
    int n = min(14, (int)ceil(sig * 1.5));
    [loop] for (int i = 1; i <= n; i++) {
        float a = i * 2.0 - 1.0;
        float b = i * 2.0;
        float wa = exp(-a * a / (2.0 * sig * sig));
        float wb = exp(-b * b / (2.0 * sig * sig));
        float w = wa + wb;
        float o = (a * wa + b * wb) / max(w, 1e-6);
        s += (sampleDesk(c + dir * o) + sampleDesk(c - dir * o)) * w;
        sum += 2.0 * w;
    }
    return float4(s / sum, 1.0);
}

float boxSdf(float2 p, float2 size, float r) {
    float2 q = abs(p) - (size * 0.5 - r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float3 toneGlass(float3 c) {
    float k = opt.x;
    float vivid = opt.y;
    float g = (c.r + c.g + c.b) / 3.0;
    if (extra.w > 0.5) return lerp(c, card.w > 0.5 ? float3(0.11, 0.12, 0.15) : float3(0.93, 0.94, 0.96), k);
    if (card.w > 0.5) return lerp((g + (c - g) * (0.55 + 0.55 * vivid)) * (0.78 + 0.14 * vivid), float3(0.10, 0.12, 0.16), k);
    return lerp(g + (c - g) * (1.12 + 0.32 * vivid), float3(0.93, 0.94, 0.96), k);
}

float3 haloText(float3 g, float2 px, float2 at, float dark, float s) {
    float y = dot(g, LUMA) * 2.0;
    float w = 2.0;
    float a = content.Load(int3(px, 0)).a * 2.0;
    uint cw, ch;
    content.GetDimensions(cw, ch);
    float2 cdim = max(float2(cw, ch), float2(1.0, 1.0));
    [unroll] for (int i = 0; i < 16; i++) {
        float r = 1.2 + i * 0.45;
        float ang = i * 2.39996;
        float k = exp(-r * r / 32.0);
        float2 o = float2(cos(ang), sin(ang)) * r * s;
        a += content.SampleLevel(lin, (px + o) / cdim, 0).a * k;
        y += dot(sampleDesk(at + o * 2.0), LUMA) * k;
        w += k;
    }
    a = saturate(a / w * 1.8);
    y /= w;
    return dark > 0.5 ? g * (1.0 - 0.62 * a * smoothstep(0.28, 0.72, y))
                      : lerp(g, float3(1.0, 1.0, 1.0), 0.65 * a * smoothstep(0.58, 0.22, y));
}

float4 overPremul(float4 under, float4 c) {
    return float4(c.rgb * c.a, c.a) + under * (1.0 - c.a);
}

float4 ps_glass(VSOut v) : SV_Target {
    float SHADOW = extra.y;
    float R = min(extra.x, min(card.x, card.y) * 0.5);
    float s = card.z;
    float dark = card.w;
    float2 size = card.xy;
    float2 p = v.pos.xy / s - SHADOW;
    float2 c = p - size * 0.5;
    float d = boxSdf(c, size, R);
    float a = saturate(0.5 - d * s);

    float ds = boxSdf(c - float2(0.0, 5.0), size - 3.0, max(2.0, R - 2.0));
    float4 o = float4(0, 0, 0, (dark > 0.5 ? 0.26 : 0.16) / (1.0 + exp(clamp(ds * 1.7 / 5.0, -30.0, 30.0))));

    if (glowOpt.x > 0.01 && d > 0.0) {
        float fade = saturate((SHADOW - d) / max(SHADOW * 0.6, 1.0));
        float ga = glowCol.a * glowOpt.x * fade * fade * (3.0 - 2.0 * fade);
        o = overPremul(o, float4(glowCol.rgb, ga));
    }

    if (a > 0.0) {
        float2 e = float2(0.5, 0.0);
        float2 n = float2(boxSdf(c + e.xy, size, R) - boxSdf(c - e.xy, size, R),
                          boxSdf(c + e.yx, size, R) - boxSdf(c - e.yx, size, R));
        n /= max(length(n), 1e-4);
        float2 at = win.xy + v.pos.xy;
        float t = saturate(1.0 + d / 16.0);
        t *= t;

        float3 tint = lerp(tint0.rgb, tint1.rgb, clamp((p.x / max(size.x, 1.0) + p.y / max(size.y, 1.0)) * 0.5, 0.0, 1.0)) * tint0.w;
        float3 g = 0;
        [unroll] for (int i = 0; i < 3; i++) {
            float3 q = sampleDesk(at + n * t * 10.0 * s * (1.12 - 0.12 * i));
            g[i] = saturate(toneGlass(q))[i];
        }

        float yn = p.y / max(size.y, 1.0);
        float dn = max(n.y, 0.0);
        float up = max(-n.y, 0.0);
        float spec = 0;
        if (dark > 0.5) {
            float w = saturate(1.0 - yn / 0.35);
            float b = saturate(1.0 + d / 10.0);
            spec = 12.0 * w * w + saturate(1.0 + d / 2.5) * 28.0 * (0.45 + 0.55 * up + 0.45 * dn) + b * b * 8.0;
        } else {
            float w = saturate((yn - 0.45) / 0.55);
            float b = saturate(1.0 + d / 14.0);
            spec = 20.0 * w * w + b * b * 36.0 * dn;
        }
        g = saturate((g + spec / 255.0) * (1.0 - tint0.w) + tint);
        if (extra.w > 0.5) g = haloText(g, v.pos.xy, at, dark, s);
        g = lerp(g, dark > 0.5 ? float3(0.05, 0.06, 0.08) : float3(0.97, 0.98, 0.99), glowOpt.y);

        if (mouse.z > 0.005) {
            float h = distance(p, mouse.xy) / 160.0;
            float m = h < 0.4 ? lerp(1.0, 0.42, h / 0.4) : lerp(0.42, 0.0, saturate((h - 0.4) / 0.6));
            g = lerp(g, float3(1.0, 1.0, 1.0), m * mouse.z);
        }

        float diag = saturate(dot(p, size) / max(dot(size, size), 1.0));
        float dg = diag < 0.4 ? lerp(1.0, 0.22, diag / 0.4) : (diag < 0.6 ? 0.22 : lerp(0.22, 0.78, (diag - 0.6) / 0.4));
        static const float2 BV[6] = {
            float2(15.0, 5.0), float2(11.5, 7.0), float2(8.5, 12.0),
            float2(5.8, 20.0), float2(3.4, 34.0), float2(1.6, 58.0)
        };
        [unroll] for (int j = 0; j < 6; j++) {
            g = lerp(g, float3(1.0, 1.0, 1.0), saturate((BV[j].x * 0.5 + d) * s + 0.5) * (BV[j].y / 255.0) * dg * (dark > 0.5 ? 0.65 : 0.95));
        }

        float rima = rimCol.a * saturate((opt.z + d) * s + 0.5);
        g = lerp(g, rimCol.rgb, rima);
        o = overPremul(o, float4(g, a));
    }

    float4 k = content.Load(int3(v.pos.xy, 0));
    return (k + o * (1.0 - k.a)) * extra.z;
}
)";

struct alignas(16) GlassCBData {
    float win[4];
    float card[4];
    float desk[4];
    float mon[4];
    float tint0[4];
    float tint1[4];
    float rimCol[4];
    float glowCol[4];
    float opt[4];
    float mouse[4];
    float extra[4];
    float glowOpt[4];
};

static_assert(sizeof(GlassCBData) == 192, "cbuffer size mismatch");

// Undocumented-but-standard Win10/11 Accent Policy for frosted Acrylic glass window backdrop
struct ACCENT_POLICY {
    int AccentState;
    int AccentFlags;
    DWORD GradientColor;
    int AnimationId;
};
struct WINDOWCOMPOSITIONATTRIBDATA {
    int Attrib;
    PVOID pvData;
    SIZE_T cbData;
};
using PFN_SetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMSBT_TRANSIENTWINDOW
#define DWMSBT_TRANSIENTWINDOW 3
#endif
#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1
#endif

HWND FindDefViewParentInProgman() {
    HWND prog = FindWindowW(L"Progman", nullptr);
    if (prog && FindWindowExW(prog, nullptr, L"SHELLDLL_DefView", nullptr)) {
        return prog;
    }
    return nullptr;
}

bool ContainsForegroundChildDesktop(HWND hwnd) {
    wchar_t cls[64]{};
    if (!hwnd || !GetClassNameW(hwnd, cls, 64)) return false;
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

} // namespace

LiquidGlassRenderer::~LiquidGlassRenderer() {
    Shutdown();
}

bool LiquidGlassRenderer::EnsureInitialized() {
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    if (initialized_) return true;

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL flOut = D3D_FEATURE_LEVEL_11_0;
    static constexpr D3D_FEATURE_LEVEL kLevels[2] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   kLevels, 2, D3D11_SDK_VERSION, &d3dDev_, &flOut, &d3dCtx_);
    if (FAILED(hr) || !d3dDev_) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                               kLevels, 2, D3D11_SDK_VERSION, &d3dDev_, &flOut, &d3dCtx_);
    }
    if (FAILED(hr) || !d3dDev_ || !d3dCtx_) { Shutdown(); return false; }

    d3dDev_.As(&dxgiDev_);
    if (!dxgiDev_) { Shutdown(); return false; }

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1),
                                 reinterpret_cast<void**>(d2dFactory_.GetAddressOf())))) {
        Shutdown();
        return false;
    }
    DCompositionCreateDevice(dxgiDev_.Get(), __uuidof(IDCompositionDevice),
                             reinterpret_cast<void**>(dcompDev_.GetAddressOf()));

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(d3dDev_->CreateSamplerState(&sd, &sampler_)) || !sampler_) {
        Shutdown();
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(GlassCBData);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(d3dDev_->CreateBuffer(&cbd, nullptr, &cbuf_)) || !cbuf_) {
        Shutdown();
        return false;
    }

    if (!CompileShaders()) {
        Shutdown();
        return false;
    }

    initialized_ = true;
    return true;
}

bool LiquidGlassRenderer::CompileShaders() {
    HMODULE compMod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compMod) compMod = LoadLibraryExW(L"d3dcompiler_43.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compMod) return false;
    struct ModGuard {
        HMODULE m;
        ~ModGuard() { if (m) FreeLibrary(m); }
    } modGuard{compMod};
    using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto pD3DCompile = reinterpret_cast<PFN_D3DCompile>(GetProcAddress(compMod, "D3DCompile"));
    if (!pD3DCompile) return false;

    auto compileStage = [&](const char* entry, const char* target, Microsoft::WRL::ComPtr<ID3DBlob>& blob) -> bool {
        Microsoft::WRL::ComPtr<ID3DBlob> err;
        HRESULT hr = pD3DCompile(kLiquidGlassHlsl, sizeof(kLiquidGlassHlsl) - 1, "glass.hlsl",
                                 nullptr, nullptr, entry, target, 0, 0, &blob, &err);
        return SUCCEEDED(hr) && blob;
    };

    Microsoft::WRL::ComPtr<ID3DBlob> bVs, bDown, bBlur, bGlass;
    if (!compileStage("vs", "vs_5_0", bVs) ||
        !compileStage("ps_down", "ps_5_0", bDown) ||
        !compileStage("ps_blur", "ps_5_0", bBlur) ||
        !compileStage("ps_glass", "ps_5_0", bGlass)) {
        return false;
    }

    return SUCCEEDED(d3dDev_->CreateVertexShader(bVs->GetBufferPointer(), bVs->GetBufferSize(), nullptr, &vs_)) &&
           SUCCEEDED(d3dDev_->CreatePixelShader(bDown->GetBufferPointer(), bDown->GetBufferSize(), nullptr, &psDown_)) &&
           SUCCEEDED(d3dDev_->CreatePixelShader(bBlur->GetBufferPointer(), bBlur->GetBufferSize(), nullptr, &psBlur_)) &&
           SUCCEEDED(d3dDev_->CreatePixelShader(bGlass->GetBufferPointer(), bGlass->GetBufferSize(), nullptr, &psGlass_));
}

void LiquidGlassRenderer::Shutdown() {
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    for (int i = 0; i < 2; ++i) {
        smallSrv_[i].Reset();
        smallRtv_[i].Reset();
        smallTex_[i].Reset();
    }
    deskSrv_.Reset();
    deskTex_.Reset();
    cbuf_.Reset();
    sampler_.Reset();
    psGlass_.Reset();
    psBlur_.Reset();
    psDown_.Reset();
    vs_.Reset();
    dcompDev_.Reset();
    d2dFactory_.Reset();
    dxgiDev_.Reset();
    d3dCtx_.Reset();
    d3dDev_.Reset();
    initialized_ = false;
}

bool LiquidGlassRenderer::EnsureDesktopCaptureTargets(int monW, int monH) {
    if (monW <= 0 || monH <= 0) return false;
    if (deskTex_ && deskSrv_ && (monRc_.right - monRc_.left) == monW && (monRc_.bottom - monRc_.top) == monH) {
        return true;
    }
    deskSrv_.Reset();
    deskTex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(monW);
    td.Height = static_cast<UINT>(monH);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(d3dDev_->CreateTexture2D(&td, nullptr, &deskTex_)) || !deskTex_) {
        deskTex_.Reset();
        return false;
    }
    if (FAILED(d3dDev_->CreateShaderResourceView(deskTex_.Get(), nullptr, &deskSrv_)) || !deskSrv_) {
        deskSrv_.Reset();
        deskTex_.Reset();
        return false;
    }
    if (!EnsureBlurTargets(monW, monH)) {
        deskSrv_.Reset();
        deskTex_.Reset();
        return false;
    }
    return true;
}

bool LiquidGlassRenderer::EnsureBlurTargets(int w, int h) {
    int sw = std::max(1, (w + 3) / 4);
    int sh = std::max(1, (h + 3) / 4);
    if (smallTex_[0] && smallW_ == sw && smallH_ == sh) return true;
    for (int i = 0; i < 2; ++i) {
        smallSrv_[i].Reset();
        smallRtv_[i].Reset();
        smallTex_[i].Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(sw);
        td.Height = static_cast<UINT>(sh);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(d3dDev_->CreateTexture2D(&td, nullptr, &smallTex_[i])) || !smallTex_[i]) return false;
        if (FAILED(d3dDev_->CreateRenderTargetView(smallTex_[i].Get(), nullptr, &smallRtv_[i])) || !smallRtv_[i]) return false;
        if (FAILED(d3dDev_->CreateShaderResourceView(smallTex_[i].Get(), nullptr, &smallSrv_[i])) || !smallSrv_[i]) return false;
    }
    smallW_ = sw;
    smallH_ = sh;
    return true;
}

void LiquidGlassRenderer::UpdateDesktopBackdrop(bool forceNow) {
    if (!EnsureInitialized()) return;
    const ULONGLONG now = GetTickCount64();
    if (!forceNow && deskTex_ && (now - lastCaptureMs_) < 2200) return;
    lastCaptureMs_ = now;

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    RECT rc{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (GetMonitorInfoW(mon, &mi)) rc = mi.rcMonitor;
    const int monW = std::max<int>(1, rc.right - rc.left);
    const int monH = std::max<int>(1, rc.bottom - rc.top);
    if (!EnsureDesktopCaptureTargets(monW, monH)) return;
    monRc_ = rc;

    HDC scrDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(scrDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = monW;
    bmi.bmiHeader.biHeight = -monH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(scrDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool gotPixels = false;
    if (bmp && memDc && bits) {
        HGDIOBJ old = SelectObject(memDc, bmp);
        HWND bd = FindDesktopBackdropWindow();
        if (bd && PrintWindow(bd, memDc, PW_RENDERFULLCONTENT)) {
            gotPixels = true;
        } else if (HWND prog = FindWindowW(L"Progman", nullptr); prog && PrintWindow(prog, memDc, PW_RENDERFULLCONTENT)) {
            gotPixels = true;
        }
        if (!gotPixels) {
            // Solid fallback fill from desktop background color
            COLORREF bgc = GetSysColor(COLOR_BACKGROUND);
            DWORD px = 0xFF000000u | (GetRValue(bgc) << 16) | (GetGValue(bgc) << 8) | GetBValue(bgc);
            auto* dst = static_cast<DWORD*>(bits);
            std::fill(dst, dst + static_cast<size_t>(monW) * static_cast<size_t>(monH), px);
            gotPixels = true;
        }
        if (gotPixels) {
            d3dCtx_->UpdateSubresource(deskTex_.Get(), 0, nullptr, bits, static_cast<UINT>(monW * 4), 0);
            // Sample quick luminance grid for contrast adaptation
            double sumL = 0.0;
            int cnt = 0;
            const uint8_t* p8 = static_cast<const uint8_t*>(bits);
            for (int y = monH / 8; y < monH; y += std::max(1, monH / 6)) {
                for (int x = monW / 8; x < monW; x += std::max(1, monW / 8)) {
                    size_t off = (static_cast<size_t>(y) * monW + x) * 4;
                    float b = p8[off] / 255.0f;
                    float g = p8[off + 1] / 255.0f;
                    float r = p8[off + 2] / 255.0f;
                    sumL += 0.2126f * r + 0.7152f * g + 0.0722f * b;
                    ++cnt;
                }
            }
            if (cnt > 0) lastAvgLuma_ = static_cast<float>(sumL / cnt);
        }
        SelectObject(memDc, old);
    }
    if (bmp) DeleteObject(bmp);
    if (memDc) DeleteDC(memDc);
    if (scrDc) ReleaseDC(nullptr, scrDc);
}

float LiquidGlassRenderer::SampleBackdropLuminance(int, int, int, int) const {
    return lastAvgLuma_;
}

bool LiquidGlassRenderer::CompositeGlassCard(ID3D11RenderTargetView* targetRtv,
                                             ID3D11ShaderResourceView* contentSrv,
                                             const LiquidGlassParams& params,
                                             int targetPxW, int targetPxH) {
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    if (!EnsureInitialized() || !targetRtv || targetPxW <= 0 || targetPxH <= 0) return false;
    UpdateDesktopBackdrop(false);
    if (!deskSrv_ || !smallRtv_[0] || !smallRtv_[1]) return false;

    const float monW = static_cast<float>(std::max<int>(1, monRc_.right - monRc_.left));
    const float monH = static_cast<float>(std::max<int>(1, monRc_.bottom - monRc_.top));

    auto writeCb = [&](const GlassCBData& cb) {
        D3D11_MAPPED_SUBRESOURCE ms{};
        if (SUCCEEDED(d3dCtx_->Map(cbuf_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            memcpy(ms.pData, &cb, sizeof(cb));
            d3dCtx_->Unmap(cbuf_.Get(), 0);
        }
    };

    const bool darkGlass = params.autoContrast ? (lastAvgLuma_ < 0.56f) : !params.darkText;
    const float sig = std::clamp(params.blurRadius, 0.0f, 10.0f) * 0.72f;

    GlassCBData cb{};
    cb.win[0] = params.winScreenX - static_cast<float>(monRc_.left);
    cb.win[1] = params.winScreenY - static_cast<float>(monRc_.top);
    cb.win[2] = static_cast<float>(targetPxW);
    cb.win[3] = static_cast<float>(targetPxH);
    cb.card[0] = params.cardW;
    cb.card[1] = params.cardH;
    cb.card[2] = std::max(0.5f, params.dpiScale);
    cb.card[3] = darkGlass ? 1.0f : 0.0f;
    cb.desk[0] = monW;
    cb.desk[1] = monH;
    cb.desk[2] = 1.0f / monW;
    cb.desk[3] = 1.0f / monH;
    cb.mon[0] = 0.0f;
    cb.mon[1] = 0.0f;
    cb.mon[2] = monW;
    cb.mon[3] = monH;
    cb.tint0[0] = params.tint0.r; cb.tint0[1] = params.tint0.g; cb.tint0[2] = params.tint0.b; cb.tint0[3] = params.tint0.a;
    cb.tint1[0] = params.tint1.r; cb.tint1[1] = params.tint1.g; cb.tint1[2] = params.tint1.b; cb.tint1[3] = params.tint1.a;
    cb.rimCol[0] = params.rimColor.r; cb.rimCol[1] = params.rimColor.g; cb.rimCol[2] = params.rimColor.b; cb.rimCol[3] = params.rimColor.a;
    cb.glowCol[0] = params.glowColor.r; cb.glowCol[1] = params.glowColor.g; cb.glowCol[2] = params.glowColor.b; cb.glowCol[3] = params.glowColor.a;
    cb.opt[0] = std::clamp(params.haze, 0.0f, 1.0f);
    cb.opt[1] = std::clamp(params.vivid, 0.0f, 1.0f);
    cb.opt[2] = std::max(0.5f, params.rimWidth);
    cb.opt[3] = sig;
    cb.mouse[0] = params.mouseLocalX;
    cb.mouse[1] = params.mouseLocalY;
    cb.mouse[2] = std::clamp(params.mouseLight, 0.0f, 1.0f);
    cb.mouse[3] = 0.0f;
    cb.extra[0] = params.cornerRadius;
    cb.extra[1] = params.shadowMargin;
    cb.extra[2] = std::clamp(params.opacity, 0.0f, 1.0f);
    cb.extra[3] = params.clearGlass ? 1.0f : 0.0f;
    cb.glowOpt[0] = std::clamp(params.glowStrength, 0.0f, 1.0f);
    cb.glowOpt[1] = 0.0f;

    d3dCtx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx_->IASetInputLayout(nullptr);
    d3dCtx_->VSSetShader(vs_.Get(), nullptr, 0);
    ID3D11SamplerState* smp = sampler_.Get();
    d3dCtx_->PSSetSamplers(0, 1, &smp);
    ID3D11Buffer* cbArr[1] = {cbuf_.Get()};
    d3dCtx_->PSSetConstantBuffers(0, 1, cbArr);

    // 1. Downsample to 1/4 res
    D3D11_VIEWPORT vpSmall{0, 0, static_cast<float>(smallW_), static_cast<float>(smallH_), 0.0f, 1.0f};
    d3dCtx_->RSSetViewports(1, &vpSmall);
    ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
    d3dCtx_->PSSetShaderResources(0, 2, nullSrvs);
    ID3D11RenderTargetView* r0 = smallRtv_[0].Get();
    d3dCtx_->OMSetRenderTargets(1, &r0, nullptr);
    writeCb(cb);
    ID3D11ShaderResourceView* srvsDown[2] = {deskSrv_.Get(), nullptr};
    d3dCtx_->PSSetShaderResources(0, 2, srvsDown);
    d3dCtx_->PSSetShader(psDown_.Get(), nullptr, 0);
    d3dCtx_->Draw(3, 0);

    // 2. Separable blur H -> small[1], V -> small[0]
    if (sig >= 0.05f) {
        d3dCtx_->PSSetShaderResources(0, 2, nullSrvs);
        ID3D11RenderTargetView* r1 = smallRtv_[1].Get();
        d3dCtx_->OMSetRenderTargets(1, &r1, nullptr);
        cb.mouse[3] = 0.0f;
        writeCb(cb);
        ID3D11ShaderResourceView* srvsH[2] = {smallSrv_[0].Get(), nullptr};
        d3dCtx_->PSSetShaderResources(0, 2, srvsH);
        d3dCtx_->PSSetShader(psBlur_.Get(), nullptr, 0);
        d3dCtx_->Draw(3, 0);

        d3dCtx_->PSSetShaderResources(0, 2, nullSrvs);
        d3dCtx_->OMSetRenderTargets(1, &r0, nullptr);
        cb.mouse[3] = 1.0f;
        writeCb(cb);
        ID3D11ShaderResourceView* srvsV[2] = {smallSrv_[1].Get(), nullptr};
        d3dCtx_->PSSetShaderResources(0, 2, srvsV);
        d3dCtx_->Draw(3, 0);
    }

    // 3. Glass Composite into target swapchain backbuffer
    d3dCtx_->PSSetShaderResources(0, 2, nullSrvs);
    D3D11_VIEWPORT vpOut{0, 0, static_cast<float>(targetPxW), static_cast<float>(targetPxH), 0.0f, 1.0f};
    d3dCtx_->RSSetViewports(1, &vpOut);
    d3dCtx_->OMSetRenderTargets(1, &targetRtv, nullptr);
    const float clearCol[4]{0, 0, 0, 0};
    d3dCtx_->ClearRenderTargetView(targetRtv, clearCol);
    cb.mouse[3] = 0.0f;
    writeCb(cb);
    ID3D11ShaderResourceView* srvsFinal[2] = {smallSrv_[0].Get(), contentSrv};
    d3dCtx_->PSSetShaderResources(0, 2, srvsFinal);
    d3dCtx_->PSSetShader(psGlass_.Get(), nullptr, 0);
    d3dCtx_->Draw(3, 0);
    d3dCtx_->PSSetShaderResources(0, 2, nullSrvs);
    return true;
}

LiquidGlassRenderer& SharedLiquidGlass() {
    static LiquidGlassRenderer instance;
    return instance;
}

void ApplyWindowGlassBackdrop(HWND hwnd, bool enabled, COLORREF tintRgb, BYTE alpha) {
    if (!hwnd || !IsWindow(hwnd)) return;
    bool isWin11 = false;
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        using PFN_RtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
        if (auto pRtl = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"))) {
            OSVERSIONINFOW vi{sizeof(vi)};
            if (pRtl(&vi) == 0) {
                isWin11 = (vi.dwMajorVersion > 10) || (vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 22000);
            }
        }
    }

    MARGINS m = enabled ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, 0, 0};
    DwmExtendFrameIntoClientArea(hwnd, &m);

    int backdrop = enabled ? DWMSBT_TRANSIENTWINDOW : DWMSBT_NONE;
    DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        auto pSetAttr = reinterpret_cast<PFN_SetWindowCompositionAttribute>(
            GetProcAddress(user32, "SetWindowCompositionAttribute"));
        if (pSetAttr) {
            ACCENT_POLICY pol{};
            if (enabled && !isWin11) {
                // Use lightweight hardware blur on Windows 10; Win11 uses native DWMSBT without stalling scroll
                pol.AccentState = 3; // ACCENT_ENABLE_BLURBEHIND
                pol.AccentFlags = 2;
                DWORD bgr = (static_cast<DWORD>(alpha) << 24) |
                            (static_cast<DWORD>(GetBValue(tintRgb)) << 16) |
                            (static_cast<DWORD>(GetGValue(tintRgb)) << 8) |
                            static_cast<DWORD>(GetRValue(tintRgb));
                pol.GradientColor = bgr;
            } else {
                pol.AccentState = 0; // ACCENT_DISABLED
            }
            WINDOWCOMPOSITIONATTRIBDATA data{19 /*WCA_ACCENT_POLICY*/, &pol, sizeof(pol)};
            pSetAttr(hwnd, &data);
        }
    }
}

HWND FindDesktopShellWindow() {
    if (HWND p = FindDefViewParentInProgman()) return p;
    HWND found = nullptr;
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h)) return TRUE;
        wchar_t cls[64]{};
        if (GetClassNameW(h, cls, 64) > 0 && wcscmp(cls, L"WorkerW") == 0) {
            if (FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr)) {
                *reinterpret_cast<HWND*>(lp) = h;
                return FALSE;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found ? found : FindWindowW(L"Progman", nullptr);
}

HWND FindDesktopBackdropWindow() {
    if (FindDefViewParentInProgman()) {
        return FindWindowW(L"Progman", nullptr);
    }
    HWND shell = FindDesktopShellWindow();
    if (!shell) return FindWindowW(L"Progman", nullptr);
    HWND behind = GetWindow(shell, GW_HWNDNEXT);
    while (behind) {
        wchar_t cls[64]{};
        if (GetClassNameW(behind, cls, 64) > 0 &&
            (wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Progman") == 0) &&
            IsWindowVisible(behind)) {
            return behind;
        }
        behind = GetWindow(behind, GW_HWNDNEXT);
    }
    return FindWindowW(L"Progman", nullptr);
}

void MaintainDesktopWidgetsZOrder(const HWND* hwnds, int count, bool respectWinD) {
    if (!hwnds || count <= 0) return;
    static bool s_liftedForWinD = false;

    HWND fg = GetForegroundWindow();
    const bool desktopActive = respectWinD && ContainsForegroundChildDesktop(fg);

    auto isOurWidget = [&](HWND cand) {
        for (int i = 0; i < count; ++i) {
            if (hwnds[i] == cand) return true;
        }
        return false;
    };

    if (desktopActive) {
        if (!s_liftedForWinD) {
            for (int i = 0; i < count; ++i) {
                HWND hw = hwnds[i];
                if (!hw || !IsWindow(hw) || !IsWindowVisible(hw)) continue;
                SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            s_liftedForWinD = true;
        }
        return;
    }

    if (s_liftedForWinD) {
        for (int i = 0; i < count; ++i) {
            HWND hw = hwnds[i];
            if (!hw || !IsWindow(hw) || !IsWindowVisible(hw)) continue;
            SetWindowPos(hw, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            SetWindowPos(hw, HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        s_liftedForWinD = false;
    }

    HWND shell = FindDesktopShellWindow();
    if (!shell) return;
    HWND aboveShell = GetWindow(shell, GW_HWNDPREV);
    for (int i = 0; i < count; ++i) {
        HWND hw = hwnds[i];
        if (!hw || !IsWindow(hw) || !IsWindowVisible(hw)) continue;
        if ((GetWindowLongW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
            SetWindowPos(hw, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        // Only reorder if a non-widget visible window slipped between hw and shell OR hw fell behind shell
        bool misplaced = false;
        bool seenShell = false;
        int hops = 0;
        for (HWND cur = GetWindow(hw, GW_HWNDNEXT); cur && hops < 48; cur = GetWindow(cur, GW_HWNDNEXT), ++hops) {
            if (cur == shell) {
                seenShell = true;
                break;
            }
            if (!isOurWidget(cur) && IsWindowVisible(cur)) {
                misplaced = true;
                break;
            }
        }
        if (!seenShell && !misplaced) {
            // Check whether hw is currently BELOW desktop shell in Z-order
            int shHops = 0;
            for (HWND cur = GetWindow(shell, GW_HWNDNEXT); cur && shHops < 48; cur = GetWindow(cur, GW_HWNDNEXT), ++shHops) {
                if (cur == hw) {
                    misplaced = true;
                    break;
                }
            }
        }
        if (misplaced) {
            HWND target = aboveShell ? aboveShell : HWND_TOP;
            SetWindowPos(hw, target, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            aboveShell = GetWindow(shell, GW_HWNDPREV);
        }
    }
}
