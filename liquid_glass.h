#pragma once
#include <d2d1.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <mutex>
#include <string>

struct LiquidGlassParams {
    float cardW = 280.0f;
    float cardH = 102.0f;
    float cornerRadius = 22.0f;
    float shadowMargin = 16.0f;
    float dpiScale = 1.0f;
    float winScreenX = 0.0f;
    float winScreenY = 0.0f;

    // Appearance tuning
    bool darkText = false;       // true = light glass (dark text), false = dark glass (white text)
    bool autoContrast = true;    // adapt to underlying wallpaper luminance
    bool clearGlass = false;     // clear refractive liquid style (preserves background colors + text halo)
    float blurRadius = 4.5f;     // 0..10
    float haze = 0.14f;          // 0..1 tint haze
    float vivid = 0.55f;         // 0..1 saturation boost
    float rimWidth = 1.25f;
    float opacity = 1.0f;        // 0..1 card visibility
    D2D1_COLOR_F tint0{0.08f, 0.11f, 0.16f, 0.42f};
    D2D1_COLOR_F tint1{0.10f, 0.14f, 0.21f, 0.36f};
    D2D1_COLOR_F rimColor{0.48f, 0.78f, 1.0f, 0.65f};
    D2D1_COLOR_F glowColor{0.35f, 0.70f, 1.0f, 0.28f};
    float glowStrength = 0.35f;

    // Interactive cursor light & jelly transform
    float mouseLocalX = -999.0f;
    float mouseLocalY = -999.0f;
    float mouseLight = 0.0f;     // 0..1
};

// Shared GPU backdrop capture + HLSL shader glass renderer for widgets & Dynamic Island.
class LiquidGlassRenderer {
public:
    LiquidGlassRenderer() = default;
    ~LiquidGlassRenderer();

    bool EnsureInitialized();
    void Shutdown();

    ID3D11Device* D3DDevice() const { return d3dDev_.Get(); }
    ID3D11DeviceContext* D3DContext() const { return d3dCtx_.Get(); }
    IDXGIDevice* DxgiDevice() const { return dxgiDev_.Get(); }
    ID2D1Factory1* D2DFactory() const { return d2dFactory_.Get(); }
    IDCompositionDevice* DCompDevice() const { return dcompDev_.Get(); }

    // Captures primary monitor wallpaper/desktop backdrop on demand (throttled internally).
    void UpdateDesktopBackdrop(bool forceNow = false);

    // Samples average luminance (0..1) behind a screen rect for adaptive dark/light glass contrast.
    float SampleBackdropLuminance(int scrX, int scrY, int w, int h) const;

    // Renders HLSL refractive glass + composited D2D content texture into `targetRtv`.
    bool CompositeGlassCard(ID3D11RenderTargetView* targetRtv,
                            ID3D11ShaderResourceView* contentSrv,
                            const LiquidGlassParams& params,
                            int targetPxW, int targetPxH);

private:
    bool CompileShaders();
    bool EnsureDesktopCaptureTargets(int monW, int monH);
    bool EnsureBlurTargets(int w, int h);

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dCtx_;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev_;
    Microsoft::WRL::ComPtr<ID2D1Factory1> d2dFactory_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcompDev_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psDown_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psBlur_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psGlass_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbuf_;

    // Fullscreen monitor backdrop + 1/4 res blur chain
    Microsoft::WRL::ComPtr<ID3D11Texture2D> deskTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> deskSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> smallTex_[2];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> smallRtv_[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> smallSrv_[2];

    RECT monRc_{0, 0, 1920, 1080};
    int smallW_ = 0;
    int smallH_ = 0;
    ULONGLONG lastCaptureMs_ = 0;
    float lastAvgLuma_ = 0.25f;
    bool initialized_ = false;
    mutable std::recursive_mutex mtx_;
};

LiquidGlassRenderer& SharedLiquidGlass();

// Enable real frosted translucent glass backdrop on Settings or popup windows (Win 10 & 11).
void ApplyWindowGlassBackdrop(HWND hwnd, bool enabled, COLORREF tintRgb, BYTE alpha = 195);

// Smart Z-order & Win+D helper for desktop widgets.
HWND FindDesktopShellWindow();
HWND FindDesktopBackdropWindow();
void MaintainDesktopWidgetsZOrder(const HWND* hwnds, int count, bool respectWinD);
