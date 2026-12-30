#include "festive_fx.h"
#include "NexusUI.h"
#include "app_support.h"
#include "audio_spectrum.h"
#include "battery_hub.h"
#include "liquid_glass.h"
#include "taskbar_volume.h"
#include "weather_service.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commoncontrols.h>
#include <commdlg.h>
#include <wincodec.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <d2d1.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <mmsystem.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif
#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

constexpr wchar_t kFestiveOverlayClass[] = L"NexusFlowFestiveOverlay";
constexpr wchar_t kDesktopWidgetClass[]  = L"NexusFlowDesktopWidget";
constexpr wchar_t kFolderPopupClass[]    = L"NexusFlowFolderPopup";

std::atomic<uint32_t> g_pendingCmdFlags{0};
constexpr uint32_t kCmdCfg        = 1u << 0;
constexpr uint32_t kCmdPlow       = 1u << 1;
constexpr uint32_t kCmdClearSnow  = 1u << 2;
constexpr uint32_t kCmdResetPos   = 1u << 3;

constexpr std::pair<int, int> kFolderGridSizes[7] = {
    {1, 1}, {2, 1}, {2, 2}, {3, 1}, {3, 2}, {4, 1}, {4, 2}
};

constexpr UINT WM_APP_FESTIVE_CFG   = WM_APP + 120;
constexpr UINT WM_APP_PLOW_NOW      = WM_APP + 121;
constexpr UINT WM_APP_CLEAR_SNOW    = WM_APP + 122;
constexpr UINT WM_APP_RESET_WIDGET  = WM_APP + 123;
constexpr UINT WM_APP_OPEN_SETTINGS = WM_APP + 40;

constexpr int kColWidthPx = 4;
constexpr float kMaxSnowH = 26.0f;
constexpr float kLedgeSnowH = 14.0f;
constexpr int kMaxWindowCaps = 8;

HINSTANCE g_hInst = nullptr;
HWND g_controlHwnd = nullptr;
HWND g_overlayHwnd = nullptr;
constexpr int kWidgetCount = 13; // 0=NY, 1=PC, 2=Bat, 3=Media, 4=Clip, 5=Net, 6=Weather, 7=Sys, 8=Folder0, 9=Quick, 10=Folder1, 11=Folder2, 12=Folder3
HWND g_widgetHwnds[kWidgetCount]{};
HANDLE g_thread = nullptr;
DWORD g_threadId = 0;
std::atomic<bool> g_stopping{false};
std::atomic<uint64_t> g_sweptSnowCount{0};
std::atomic<uint32_t> g_folderRefreshGen{1};
std::mutex g_folderOpsMtx;

std::mutex g_cfgMtx;
FestiveConfig g_cfg;

// Fast deterministic RNG
uint32_t g_rngState = 0x9E3779B9u;
float Rand01() {
    g_rngState ^= g_rngState << 13;
    g_rngState ^= g_rngState >> 17;
    g_rngState ^= g_rngState << 5;
    return static_cast<float>(g_rngState & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}
float RandRange(float lo, float hi) {
    return lo + (hi - lo) * Rand01();
}

// ---------------------------------------------------------------------------
// Snowflakes, chunks, window snow caps, taskbar snow & snowplow state
// ---------------------------------------------------------------------------
struct Snowflake {
    float x = 0.0f;
    float y = 0.0f;
    float vx = 0.0f;
    float vy = 0.0f;
    float fallSpeed = 40.0f;
    float size = 2.5f;
    float depth = 0.5f;      // 0=far distant, 1=foreground/bokeh
    float alpha = 0.7f;
    float soft = 0.55f;      // 0.3=crisp, 0.95=bokeh, 1.0=powder mote
    float phase = 0.0f;
    float swayRate = 1.0f;
    float swayAmount = 8.0f;
    float lump = 0.0f;       // >0 for tumbling ragged snow chunks
    float age = 0.0f;
    float life = 0.0f;       // >0 for rising expanding powder motes
    bool settles = true;
    bool burst = false;      // falling chunk/grain particle
    bool landOnTray = false;
};

struct VisibleSpan {
    int left = 0;
    int right = 0;
};

struct CachedSnowGeo {
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1PathGeometry> topLineGeo;
    float buildBaseX = 0.0f;
    float buildBaseY = 0.0f;
    float buildPeakH = 8.0f;
    int buildSpanL = 0;
    int buildSpanR = 0;
    int buildRcLeft = 0;
    bool dirty = true;
};

struct WindowSnowState {
    RECT rc{};
    int prevX = 0;
    int prevY = 0;
    int prevDx = 0;
    int prevDy = 0;
    float shakeScore = 0.0f;
    float agitation = 0.0f;
    ULONGLONG lastMoveTick = 0;
    ULONGLONG openSinceTick = 0;
    ULONGLONG lastSeenTick = 0;
    std::vector<float> cols;
    std::vector<VisibleSpan> spans;
    std::vector<CachedSnowGeo> cachedGeos;
    ULONGLONG lastGeoBuildMs = 0;
    bool geoDirty = true;
};

struct SnowplowState {
    bool active = false;
    bool manualTriggered = false;
    float x = -195.0f;
    float dir = 1.0f;
    float wheelAngle = 0.0f;
    float heapAmount = 0.0f;
    ULONGLONG lastPuffTick = 0;
};

// Desktop widget cached DIB + layout
struct CachedDib {
    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    void* bits = nullptr;
    int width = 0;
    int height = 0;

    bool Ensure(HDC screenDc, int w, int h) {
        if (memDc && bmp && bits && width == w && height == h) return true;
        Destroy();
        memDc = CreateCompatibleDC(screenDc);
        if (!memDc) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) { Destroy(); return false; }
        oldBmp = SelectObject(memDc, bmp);
        width = w;
        height = h;
        return true;
    }

    void Destroy() {
        if (memDc && oldBmp) SelectObject(memDc, oldBmp);
        oldBmp = nullptr;
        if (bmp) DeleteObject(bmp);
        bmp = nullptr;
        bits = nullptr;
        if (memDc) DeleteDC(memDc);
        memDc = nullptr;
        width = 0;
        height = 0;
    }
};

// ---------------------------------------------------------------------------
// GPU DirectComposition + Direct2D Renderer for Fullscreen Overlay
// ---------------------------------------------------------------------------
struct OverlayGpu {
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> ctx;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID2D1Bitmap1> targetBmp;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1LinearGradientBrush> snowBrush;
    ComPtr<ID2D1StrokeStyle> roundStroke;
    ComPtr<IDWriteFactory> dwFactory;
    ComPtr<IDWriteTextFormat> colaFmt;
    ComPtr<IDWriteTextFormat> fortFmt;
    ComPtr<ID2D1Bitmap> boughBmps[3];
    ComPtr<ID2D1Bitmap> snowmanBodyBmp;
    ComPtr<ID2D1Bitmap> snowmanArmBmp;
    ComPtr<ID2D1Bitmap> snowmanHatBmp;
    int width = 0;
    int height = 0;
    bool initialized = false;

    bool Init(HWND hwnd, int w, int h) {
        Cleanup();
        if (w <= 0 || h <= 0) return false;

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                       &d3d, &got, nullptr);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                   &d3d, &got, nullptr);
        }
        if (FAILED(hr) || !d3d) return false;

        hr = d3d.As(&dxgi);
        if (FAILED(hr) || !dxgi) return false;

        if (ComPtr<IDXGIDevice1> dxgi1; SUCCEEDED(dxgi.As(&dxgi1))) {
            dxgi1->SetMaximumFrameLatency(1);
        }

        D2D1_FACTORY_OPTIONS fo{};
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                               reinterpret_cast<void**>(d2dFactory.GetAddressOf()));
        if (FAILED(hr) || !d2dFactory) return false;

        hr = d2dFactory->CreateDevice(dxgi.Get(), &d2dDevice);
        if (FAILED(hr) || !d2dDevice) return false;

        hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx);
        if (FAILED(hr) || !ctx) return false;
        ctx->SetDpi(96.0f, 96.0f);
        ctx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);

        hr = ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        if (FAILED(hr) || !brush) return false;

        {
            D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                D2D1_LINE_JOIN_ROUND, 4.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
            d2dFactory->CreateStrokeStyle(&sp, nullptr, 0, &roundStroke);

            D2D1_GRADIENT_STOP stops[3] = {
                {0.0f, D2D1::ColorF(0.975f, 0.984f, 0.996f, 0.96f)}, // Bright backlit snow crust
                {0.35f, D2D1::ColorF(0.905f, 0.930f, 0.965f, 0.95f)},
                {1.0f, D2D1::ColorF(0.720f, 0.780f, 0.880f, 0.94f)},  // Cool drift shadow
            };
            ComPtr<ID2D1GradientStopCollection> gsc;
            if (SUCCEEDED(ctx->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &gsc)) && gsc) {
                ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 24)),
                    gsc.Get(), &snowBrush);
            }
        }

        hr = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp));
        if (FAILED(hr) || !dcomp) return false;

        hr = dcomp->CreateTargetForHwnd(hwnd, TRUE, &dcompTarget);
        if (FAILED(hr)) return false;

        hr = dcomp->CreateVisual(&dcompVisual);
        if (FAILED(hr)) return false;
        dcompTarget->SetRoot(dcompVisual.Get());

        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(dxgi->GetAdapter(&adapter)) || !adapter) return false;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || !factory) return false;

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
        hr = factory->CreateSwapChainForComposition(d3d.Get(), &scd, nullptr, &swapChain);
        if (FAILED(hr) || !swapChain) return false;

        ComPtr<IDXGISurface> surface;
        hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&surface));
        if (FAILED(hr) || !surface) return false;

        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        hr = ctx->CreateBitmapFromDxgiSurface(surface.Get(), &bp, &targetBmp);
        if (FAILED(hr) || !targetBmp) return false;

        ctx->SetTarget(targetBmp.Get());
        dcompVisual->SetContent(swapChain.Get());
        dcomp->Commit();

        width = w;
        height = h;
        initialized = true;
        return true;
    }

    void Cleanup() {
        initialized = false;
        if (ctx) ctx->SetTarget(nullptr);
        for (auto& b : boughBmps) b.Reset();
        snowmanBodyBmp.Reset();
        snowmanArmBmp.Reset();
        snowmanHatBmp.Reset();
        colaFmt.Reset();
        fortFmt.Reset();
        dwFactory.Reset();
        roundStroke.Reset();
        snowBrush.Reset();
        brush.Reset();
        targetBmp.Reset();
        swapChain.Reset();
        dcompVisual.Reset();
        dcompTarget.Reset();
        dcomp.Reset();
        ctx.Reset();
        d2dDevice.Reset();
        d2dFactory.Reset();
        dxgi.Reset();
        d3d.Reset();
        width = 0;
        height = 0;
    }
};

// ---------------------------------------------------------------------------
// Desktop Widget D2D Resources (separate layered window)
// ---------------------------------------------------------------------------
struct MediaNowPlaying {
    bool active = false;
    bool playing = false;
    bool canSeek = false;
    bool canShuffle = false;
    bool shuffle = false;
    bool canRepeat = false;
    int repeat = 0; // 0=none, 1=track, 2=list
    double duration = 0.0;
    double position = 0.0;
    std::wstring title;
    std::wstring artist;
    std::wstring appName;
    std::wstring source; // spotify, ytmusic, yandex, soundcloud, other
    std::wstring songKey;
    uint32_t coverW = 0;
    uint32_t coverH = 0;
    std::vector<uint8_t> coverPbgra;
    D2D1_COLOR_F coverAccent = D2D1::ColorF(0.28f, 0.72f, 0.98f, 1.0f);
    uint32_t coverSeq = 0;
};

struct ClipItem {
    std::wstring text;
    long long epochSec = 0;
};

struct FolderItemEntry {
    std::wstring name;
    std::wstring path;
};

struct WidgetSlotState {
    ComPtr<ID2D1DCRenderTarget> dcRt;
    CachedDib dib;
    std::wstring lastSig;
    bool hover = false;
    bool tracking = false;
    bool dragging = false;
    bool dragMoved = false;
    bool draggingSeek = false;
    float seekPreviewFrac = 0.0f;
    float morphSeek = 0.0f;
    POINT dragStartCursor{};
    POINT dragStartWin{};
    POINT dragPrevCursor{};
    int curX = -1;
    int curY = -1;
    int widthPx = 0;
    int heightPx = 0;
    float hoverLocalX = -999.0f;
    float hoverLocalY = -999.0f;
    float jellyScale = 1.0f;
    float jellyVel = 0.0f;
    float jellyTilt = 0.0f;
    float jellyTiltVel = 0.0f;
    float jellyDragOffX = 0.0f;
    float jellyDragOffY = 0.0f;
    D2D1_RECT_F mediaPrevRc{};
    D2D1_RECT_F mediaPlayRc{};
    D2D1_RECT_F mediaNextRc{};
    D2D1_RECT_F mediaShuffleRc{};
    D2D1_RECT_F mediaRepeatRc{};
    D2D1_RECT_F mediaSeekRc{};
    D2D1_RECT_F mediaAppRc[4]{};
    D2D1_RECT_F mediaBarRc{};
    D2D1_RECT_F clipRowRc[12]{};
    int clipShownCount = 0;
    D2D1_RECT_F quickBtnRc[5]{};
    D2D1_RECT_F folderItemRc[16]{};
    int folderShownIdx[16]{};
    int folderShownCount = 0;
    int folderPressedIdx = -1;
    D2D1_RECT_F folderAddRc{};
    D2D1_RECT_F folderMoreRc{};
    int folderPage = 0;
    uint32_t lastFolderGen = 0;
    bool showingManualFolder = false;
    std::vector<FolderItemEntry> folderItems;
    std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>> folderIcons;
    ID2D1DCRenderTarget* iconRtOwner = nullptr;
    ComPtr<ID2D1Bitmap> coverBmp;
    ID2D1DCRenderTarget* coverRtOwner = nullptr;
    uint32_t coverBmpSeq = 0;
    float dpiScale = 1.0f;
    float aspectX = 1.0f;
};

struct FolderPopupState {
    HWND hwnd = nullptr;
    ComPtr<ID2D1DCRenderTarget> dcRt;
    CachedDib dib;
    std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>> icons;
    int sourceSlot = -1;
    std::wstring title;
    std::vector<FolderItemEntry> items;
    int cols = 4;
    int rows = 2;
    float dipW = 464.0f;
    float dipH = 310.0f;
    float dpiScale = 1.0f;
    float aspectX = 1.0f;
    int scrollPx = 0;
    int maxScrollPx = 0;
    int hoverIdx = -1;
    int downIdx = -1;
    int dragIdx = -1;
    POINT dragStart{};
    bool dragMoved = false;
    D2D1_RECT_F closeRc{};
    D2D1_RECT_F areaRc{};
    void Cleanup() {
        icons.clear();
        dib.Destroy();
        dcRt.Reset();
    }
};

struct NetworkLiveStats {
    static constexpr int kHistN = 60;
    uint64_t prevInBytes = 0;
    uint64_t prevOutBytes = 0;
    ULONGLONG prevTickMs = 0;
    float downMbps = 0.0f;
    float upMbps = 0.0f;
    float downBps[kHistN]{};
    float upBps[kHistN]{};
    int histCount = 0;
};

enum class WFontKind : int {
    Ui = 0,
    Semi,
    Light,
    Num,
    Bold
};

struct DesktopWidgetEngine {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> dwFactory;
    ComPtr<IDWriteTextFormat> titleFmt;
    ComPtr<IDWriteTextFormat> timerFmt;
    ComPtr<IDWriteTextFormat> subFmt;
    std::unordered_map<uint64_t, ComPtr<IDWriteTextFormat>> fmtCache;
    WidgetSlotState slots[kWidgetCount]{};
    MediaNowPlaying media;
    float mediaWave[22]{};
    bool specAcquired = false;
    std::vector<ClipItem> clipEntries;
    DWORD lastClipSeq = 0;
    ULONGLONG clipCopiedUntilMs = 0;
    NetworkLiveStats net;
    std::vector<FolderItemEntry> folderEntries;
    std::wstring parsedFolderRaw;
    FolderPopupState popup;

    IDWriteTextFormat* GetFmt(WFontKind fk, float px) {
        if (!dwFactory) return nullptr;
        uint64_t key = (static_cast<uint64_t>(fk) << 20) | static_cast<uint64_t>(std::lround(px * 4.0f));
        auto it = fmtCache.find(key);
        if (it != fmtCache.end()) return it->second.Get();

        const wchar_t* face = L"Segoe UI";
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        switch (fk) {
        case WFontKind::Ui:    face = L"Segoe UI"; weight = DWRITE_FONT_WEIGHT_NORMAL; break;
        case WFontKind::Semi:  face = L"Segoe UI"; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; break;
        case WFontKind::Light: face = L"Segoe UI"; weight = DWRITE_FONT_WEIGHT_LIGHT; break;
        case WFontKind::Num:   face = L"Bahnschrift"; weight = DWRITE_FONT_WEIGHT_SEMI_BOLD; break;
        case WFontKind::Bold:  face = L"Segoe UI"; weight = DWRITE_FONT_WEIGHT_BOLD; break;
        }
        ComPtr<IDWriteTextFormat> fmt;
        dwFactory->CreateTextFormat(face, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, px, L"ru-RU", &fmt);
        if (!fmt && fk == WFontKind::Num) {
            dwFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"ru-RU", &fmt);
        }
        if (fmt) {
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(dwFactory->CreateEllipsisTrimmingSign(fmt.Get(), &ell))) {
                fmt->SetTrimming(&trim, ell.Get());
            }
            fmtCache[key] = fmt;
        }
        return fmt.Get();
    }

    void Ensure() {
        if (!factory) {
            D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&factory));
        }
        if (!dwFactory) {
            DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                reinterpret_cast<IUnknown**>(dwFactory.GetAddressOf()));
        }
        if (factory) {
            for (int i = 0; i < kWidgetCount; ++i) {
                if (!slots[i].dcRt) {
                    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                        D2D1_RENDER_TARGET_TYPE_DEFAULT,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                        96.0f, 96.0f, D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
                    factory->CreateDCRenderTarget(&props, &slots[i].dcRt);
                    if (slots[i].dcRt) {
                        slots[i].dcRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                        if (dwFactory) {
                            ComPtr<IDWriteRenderingParams> rp;
                            if (SUCCEEDED(dwFactory->CreateCustomRenderingParams(
                                    1.8f, 0.35f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                    DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, rp.GetAddressOf())) && rp) {
                                slots[i].dcRt->SetTextRenderingParams(rp.Get());
                            }
                        }
                    }
                }
            }
        }
        if (!titleFmt && dwFactory) {
            dwFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.5f, L"ru-RU", &titleFmt);
            if (!titleFmt) {
                dwFactory->CreateTextFormat(L"Segoe UI", nullptr,
                    DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    12.5f, L"ru-RU", &titleFmt);
            }
            if (titleFmt) {
                titleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                titleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(dwFactory->CreateEllipsisTrimmingSign(titleFmt.Get(), &ell))) {
                    titleFmt->SetTrimming(&trim, ell.Get());
                }
            }
        }
        if (!timerFmt && dwFactory) {
            dwFactory->CreateTextFormat(L"Segoe UI Variable Display", nullptr,
                DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                21.0f, L"ru-RU", &timerFmt);
            if (!timerFmt) {
                dwFactory->CreateTextFormat(L"Segoe UI", nullptr,
                    DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    21.0f, L"ru-RU", &timerFmt);
            }
            if (timerFmt) {
                timerFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                timerFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(dwFactory->CreateEllipsisTrimmingSign(timerFmt.Get(), &ell))) {
                    timerFmt->SetTrimming(&trim, ell.Get());
                }
            }
        }
        if (!subFmt && dwFactory) {
            dwFactory->CreateTextFormat(L"Segoe UI Variable Text", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                11.5f, L"ru-RU", &subFmt);
            if (!subFmt) {
                dwFactory->CreateTextFormat(L"Segoe UI", nullptr,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    11.5f, L"ru-RU", &subFmt);
            }
            if (subFmt) {
                subFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                subFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(dwFactory->CreateEllipsisTrimmingSign(subFmt.Get(), &ell))) {
                    subFmt->SetTrimming(&trim, ell.Get());
                }
            }
        }
    }

    void Cleanup() {
        if (specAcquired) {
            ReleaseAudioSpectrum();
            specAcquired = false;
        }
        popup.Cleanup();
        for (int i = 0; i < kWidgetCount; ++i) {
            slots[i].folderIcons.clear();
            slots[i].iconRtOwner = nullptr;
            slots[i].coverBmp.Reset();
            slots[i].coverRtOwner = nullptr;
            slots[i].dib.Destroy();
            slots[i].dcRt.Reset();
        }
        fmtCache.clear();
        subFmt.Reset();
        timerFmt.Reset();
        titleFmt.Reset();
        dwFactory.Reset();
        factory.Reset();
    }
};

// ---------------------------------------------------------------------------
// Simulation Runtime
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Christmas Tree & Snowmen Simulation State
// ---------------------------------------------------------------------------
struct TreeBough {
    float rootY = 0.0f;       // Height above trunk foot (Y-up in DIPs)
    float reachX = 0.0f;
    float reachY = 0.0f;
    float length = 20.0f;
    float width = 14.0f;
    float depth = 0.0f;       // -1 (back) .. +1 (front)
    float freq = 2.6f;
    float phase = 0.0f;
    float bend = 0.0f;        // Spring deflection
    float bendVel = 0.0f;
    float curTipX = 0.0f;
    float curTipY = 0.0f;
    float curBaseX = 0.0f;
    float curBaseY = 0.0f;
    float curAngle = 0.0f;
    float snowLoad = 0.0f;    // 0..1 snow settled on top of needles
    int variant = 0;          // 0..2 sprite variant
    bool isLeader = false;
};

struct TreeBauble {
    int boughIdx = 0;
    float along = 0.7f;
    float radius = 4.0f;
    float stringLen = 5.5f;
    float angle = 0.0f;
    float angVel = 0.0f;
    float prevPivotVx = 0.0f;
    float prevPivotX = 0.0f;
    int colorIdx = 0;         // 0=crimson, 1=gold, 2=silver, 3=royal blue
    bool frosted = false;
};

struct TreeBulb {
    int boughIdx = 0;
    float along = 0.65f;
    float depth = 0.0f;
    float rate = 1.2f;
    float phase = 0.0f;
    int colorIdx = 0;         // 0=red, 1=amber, 2=green, 3=blue, 4=magenta
};

struct TreePresent {
    float offsetX = 0.0f;
    float w = 26.0f;
    float h = 20.0f;
    int style = 0;            // 0=red dots/gold, 1=blue sparkles/silver, 2=green stripes/red
    float lidAngle = 0.0f;
    float handProg = 0.0f;    // 0..1 playful wave when cursor hovers
    float handCooldown = 0.0f;
    float snowAmount = 0.0f;  // 0..1 lid snow cap
};

struct TreeState {
    bool built = false;
    float sway = 0.0f;
    float swayVel = 0.0f;
    float prevSwayVel = 0.0f;
    float swayAccel = 0.0f;
    float starGlow = 1.0f;
    float baseX = 128.0f;
    float baseY = 1040.0f;
    float scale = 1.0f;
    std::vector<TreeBough> boughs;
    std::vector<TreeBauble> baubles;
    std::vector<TreeBulb> bulbs;
    std::vector<TreePresent> presents;
};

struct SnowmanUnit {
    float x = 400.0f;         // Screen-local X
    float targetX = 400.0f;
    float facing = 1.0f;      // +1 right, -1 left
    float stride = 0.0f;
    float lean = 0.0f;
    float bounce = 0.0f;
    float armAngle = -0.45f;
    float waitTimer = 1.2f;
    float reelTimer = 0.0f;
    float windupTimer = 0.0f;
    float throwCooldown = 0.0f;
    int queuedThrows = 0;
    int hitsTaken = 0;
    float breakTimer = 0.0f;  // >0 while broken apart
    float melt = 0.0f;        // 1..0 rising from snow on respawn
    // Santa hat physics
    bool hatOff = false;
    float hatX = 0.0f;        // Offset relative to snowman foot when off
    float hatY = 0.0f;
    float hatVx = 0.0f;
    float hatVy = 0.0f;
    float hatRot = 0.0f;
    float hatSpin = 0.0f;
    float hatRestTimer = 0.0f;
    float hatGrow = 1.0f;
    float phase = 0.0f;
};

struct ThrownSnowball {
    float x = 0.0f;
    float y = 0.0f;
    float vx = 0.0f;
    float vy = 0.0f;
    float radius = 6.5f;
    float life = 0.0f;
    bool fromPlayer = false;
};

struct SimRuntime {
    OverlayGpu gpu;
    DesktopWidgetEngine desk;

    RECT monRc{0, 0, 1920, 1080};
    int scrW = 1920;
    int scrH = 1080;

    std::vector<Snowflake> flakes;
    std::vector<Snowflake> burstFlakes;
    std::vector<Snowflake> motes;
    std::vector<HWND> activeWinOrder;
    uint64_t windSeed = 0x51A7BEEF12345678ULL;
    bool relaxFlip = false;
    std::unordered_map<HWND, WindowSnowState> winSnow;

    bool trayPresent = false;
    bool trayVisible = false;
    bool traySliding = false;
    int prevTrayTop = -1;
    int prevTrayBottom = -1;
    ULONGLONG trayLastMotionMs = 0;
    int lastSettledTrayTop = -1;
    float smoothTrayTop = -1.0f;
    RECT trayRc{};
    std::vector<float> trayCols;
    CachedSnowGeo trayGeo;
    ULONGLONG lastTrayGeoMs = 0;
    ComPtr<ID2D1PathGeometry> garlandWireGeo;
    int garlandWireW = 0;
    std::vector<RECT> appWindowRects;
    ComPtr<ID2D1PathGeometry> desktopMaskGeo;
    ComPtr<ID2D1Layer> maskLayer;
    bool maskDirty = true;
    HWND lastTrackedFg = nullptr;
    RECT lastTrackedFgRc{};
    SnowplowState plow;
    bool plowSavedAutoHide = false;
    ULONGLONG plowWaitStartMs = 0;

    TreeState tree;
    std::vector<SnowmanUnit> snowmen;
    std::vector<ThrownSnowball> snowballs;
    bool prevCtrlClick = false;
    float snowballHeat = 0.0f;

    POINT lastCursor{};
    bool hasLastCursor = false;
    float cursorVelX = 0.0f;
    float cursorVelY = 0.0f;
    ULONGLONG lastSweepMs = 0;
    ULONGLONG lastEnumMs = 0;
    ULONGLONG lastFrameMs = 0;
    ULONGLONG lastRenderMs = 0;
    ULONGLONG lastFgCheckMs = 0;
    ULONGLONG lastMediaPollMs = 0;
    ULONGLONG lastFsTick = 0;
    HWND lastFsFg = nullptr;
    bool lastFsBlocked = false;
    bool overlayAboveTray = true;
    float timeAcc = 0.0f;
} g_sim;

bool IsOverlayProcessOrClass(HWND hwnd) {
    if (!hwnd) return true;
    const LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TRANSPARENT) != 0 || (ex & WS_EX_NOACTIVATE) != 0) return true;

    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) > 0) {
        if (wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, kFestiveOverlayClass) == 0 || wcscmp(cls, kDesktopWidgetClass) == 0 ||
            wcscmp(cls, L"NexusFlowTaskbarWidget") == 0 || wcscmp(cls, L"NexusFlowTaskbarTooltip") == 0 ||
            wcscmp(cls, L"NexusFlowVolumeOSD") == 0 || wcscmp(cls, L"NexusFlowSwitcherOverlay") == 0 ||
            wcscmp(cls, L"CEF-OSC-WIDGET") == 0 || wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
            wcscmp(cls, L"ForegroundStaging") == 0 || wcscmp(cls, L"Shell_InputSwitchTopLevelWindow") == 0 ||
            wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0 ||
            wcscmp(cls, L"EdgeUiInputTopWndClass") == 0) {
            return true;
        }
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid) {
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp) {
            wchar_t exe[MAX_PATH]{};
            DWORD cch = MAX_PATH;
            if (QueryFullProcessImageNameW(hp, 0, exe, &cch)) {
                const wchar_t* sl = wcsrchr(exe, L'\\');
                const wchar_t* base = sl ? sl + 1 : exe;
                if (_wcsicmp(base, L"StartMenuExperienceHost.exe") == 0 ||
                    _wcsicmp(base, L"SearchHost.exe") == 0 ||
                    _wcsicmp(base, L"SearchApp.exe") == 0 ||
                    _wcsicmp(base, L"ShellExperienceHost.exe") == 0 ||
                    _wcsicmp(base, L"LockApp.exe") == 0 ||
                    _wcsicmp(base, L"NVIDIA Overlay.exe") == 0 ||
                    _wcsicmp(base, L"nvsphelper64.exe") == 0 ||
                    _wcsicmp(base, L"GameBar.exe") == 0 ||
                    _wcsicmp(base, L"DiscordHook64.exe") == 0 ||
                    _wcsicmp(base, L"DiscordHook.exe") == 0 ||
                    _wcsicmp(base, L"rtss.exe") == 0 ||
                    _wcsicmp(base, L"wallpaper32.exe") == 0 ||
                    _wcsicmp(base, L"wallpaper64.exe") == 0) {
                    CloseHandle(hp);
                    return true;
                }
            }
            CloseHandle(hp);
        }
    }
    return false;
}

bool IsShellDesktopWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) > 0) {
        return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
               wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
    }
    return false;
}

bool HasAppCoveringBottom() {
    for (const RECT& rc : g_sim.appWindowRects) {
        if (rc.bottom >= g_sim.monRc.bottom - 64 && rc.top < g_sim.monRc.bottom - 8) {
            return true;
        }
    }
    return false;
}

bool IsDesktopForPlow(bool allowOwnApp) {
    HWND fg = GetForegroundWindow();
    if (!fg || IsShellDesktopWindow(fg)) {
        return !HasAppCoveringBottom();
    }
    wchar_t cls[64]{};
    if (GetClassNameW(fg, cls, 64) > 0 && wcscmp(cls, kDesktopWidgetClass) == 0) {
        return true;
    }
    if (allowOwnApp) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) return true;
    }
    return false;
}

bool IsGameOverlayProcess(HWND hwnd) {
    if (!hwnd) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return false;
    bool hit = false;
    wchar_t exe[MAX_PATH]{};
    DWORD cch = MAX_PATH;
    if (QueryFullProcessImageNameW(hp, 0, exe, &cch)) {
        const wchar_t* sl = wcsrchr(exe, L'\\');
        const wchar_t* base = sl ? sl + 1 : exe;
        hit = (_wcsicmp(base, L"NVIDIA Overlay.exe") == 0 ||
               _wcsicmp(base, L"nvsphelper64.exe") == 0 ||
               _wcsicmp(base, L"GameBar.exe") == 0 ||
               _wcsicmp(base, L"DiscordHook64.exe") == 0 ||
               _wcsicmp(base, L"DiscordHook.exe") == 0 ||
               _wcsicmp(base, L"rtss.exe") == 0);
    }
    CloseHandle(hp);
    return hit;
}

bool IsFullscreenBlockingFestive(HMONITOR mon) {
    QUERY_USER_NOTIFICATION_STATE qns = QUNS_ACCEPTS_NOTIFICATIONS;
    const bool hasQns = SUCCEEDED(SHQueryUserNotificationState(&qns));
    if (hasQns && qns == QUNS_RUNNING_D3D_FULL_SCREEN) {
        g_sim.lastFsBlocked = true;
        return true;
    }

    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        g_sim.lastFsFg = fg;
        g_sim.lastFsBlocked = false;
        return false;
    }
    ULONGLONG now = GetTickCount64();
    if (fg == g_sim.lastFsFg && (now - g_sim.lastFsTick) < 160) {
        return g_sim.lastFsBlocked;
    }
    g_sim.lastFsFg = fg;
    g_sim.lastFsTick = now;

    if (IsShellDesktopWindow(fg)) {
        g_sim.lastFsBlocked = false;
        return false;
    }
    if (IsGameOverlayProcess(fg)) {
        // Keep fullscreen suppression if a game overlay (NVIDIA / Xbox Game Bar / Discord) activates above a game.
        if (hasQns && (qns == QUNS_BUSY || qns == QUNS_PRESENTATION_MODE)) {
            g_sim.lastFsBlocked = true;
        }
        return g_sim.lastFsBlocked;
    }
    g_sim.lastFsBlocked = false;

    if (IsOverlayProcessOrClass(fg)) return false;
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) != mon) return false;
    RECT rcW{};
    MONITORINFO mi{sizeof(mi)};
    if (!GetWindowRect(fg, &rcW) || !GetMonitorInfoW(mon, &mi)) return false;

    const bool coversMonitor =
        rcW.left <= mi.rcMonitor.left + 1 && rcW.top <= mi.rcMonitor.top + 1 &&
        rcW.right >= mi.rcMonitor.right - 1 && rcW.bottom >= mi.rcMonitor.bottom - 1;
    if (!coversMonitor) return false;

    // Normal maximized desktop windows (Chrome, Discord, Telegram, Settings, Explorer) often omit WS_CAPTION
    // or cover full monitor when taskbar auto-hides — never hide the garland/overlay for them.
    if (IsZoomed(fg)) return false;

    const bool exactMonitor =
        rcW.left == mi.rcMonitor.left && rcW.top == mi.rcMonitor.top &&
        rcW.right == mi.rcMonitor.right && rcW.bottom == mi.rcMonitor.bottom;
    const LONG style = GetWindowLongW(fg, GWL_STYLE);
    const bool captionlessFull = exactMonitor && ((style & WS_CAPTION) != WS_CAPTION);
    const bool presentationMode = hasQns && (qns == QUNS_PRESENTATION_MODE);

    g_sim.lastFsBlocked = captionlessFull || presentationMode;
    return g_sim.lastFsBlocked;
}

HMONITOR GetPrimaryMonitorRect(RECT& outRc) {
    HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    HMONITOR mon = hTray ? MonitorFromWindow(hTray, MONITOR_DEFAULTTOPRIMARY)
                         : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(mon, &mi)) {
        outRc = mi.rcMonitor;
    } else {
        outRc = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    return mon;
}

double WindUnitHash(int64_t k, uint64_t salt, uint64_t seed) {
    uint64_t z = seed + static_cast<uint64_t>(k) * 0x9E3779B97F4A7C15ULL + salt * 0xD1B54A32D192ED03ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= z >> 31;
    return static_cast<double>(z >> 11) / static_cast<double>(1ULL << 53);
}

std::pair<float, float> WanderingWindTarget(int64_t k, uint64_t seed) {
    const double roll = WindUnitHash(k, 0, seed);
    const double spread = WindUnitHash(k, 1, seed);
    const double strength = (roll < 0.2) ? (0.03 + 0.12 * spread)
                          : ((roll < 0.75) ? (0.20 + 0.30 * spread) : (0.55 + 0.30 * spread));
    const int64_t group = (k >= 0) ? (k / 3) : ((k - 2) / 3);
    const double side = (WindUnitHash(group, 2, seed) < 0.5) ? 1.0 : -1.0;
    const double tilt = ((WindUnitHash(k, 3, seed) < 0.8) ? 30.0 : 70.0) * (2.0 * WindUnitHash(k, 4, seed) - 1.0);
    const double angle = (90.0 + tilt) * 0.017453292519943295;
    return {static_cast<float>(side * strength * std::sin(angle)),
            static_cast<float>(strength * std::cos(angle))};
}

void GetAmbientWind(double sec, float& outX, float& outY) {
    constexpr double kPeriod = 45.0;
    const int64_t k = static_cast<int64_t>(std::floor(sec / kPeriod));
    const double into = sec - static_cast<double>(k) * kPeriod;
    const auto [fx, fy] = WanderingWindTarget(k - 1, g_sim.windSeed);
    const auto [tx, ty] = WanderingWindTarget(k, g_sim.windSeed);
    const double dur = 12.0 + 8.0 * WindUnitHash(k, 5, g_sim.windSeed);
    const double t = std::min(into / dur, 1.0);
    const double ease = t * t * t * (t * (6.0 * t - 15.0) + 10.0);
    const double gusts = 1.0 + 0.12 * std::sin(sec * 0.83) * std::sin(sec * 0.29 + 1.3);
    const double wx = (fx + (tx - fx) * ease) * gusts;
    const double wy = (fy + (ty - fy) * ease) * gusts;
    const double len = std::hypot(wx, wy);
    const double sc = (len > 1.0) ? (1.0 / len) : 1.0;
    outX = static_cast<float>(wx * sc);
    outY = static_cast<float>(wy * sc);
}

void SpawnFlake(Snowflake& s, bool topOnly) {
    constexpr float kTwoPi20 = 20.0f * 3.14159265f;
    s.x = RandRange(-30.0f, static_cast<float>(g_sim.scrW + 30));
    s.y = topOnly ? RandRange(-36.0f, -4.0f) : RandRange(0.0f, static_cast<float>(g_sim.scrH));

    // Continuous depth + 2% large soft bokeh foreground flakes
    const bool nearBokeh = (Rand01() < 0.02f);
    s.depth = nearBokeh ? 1.0f : std::pow(Rand01(), 1.6f);
    s.fallSpeed = nearBokeh ? RandRange(75.0f, 100.0f) : (16.0f + s.depth * 50.0f + RandRange(0.0f, 10.0f));
    s.size = nearBokeh ? RandRange(7.2f, 11.8f) : (1.5f + s.depth * 4.3f + RandRange(0.0f, 0.9f));
    s.alpha = nearBokeh ? 0.28f : (0.40f + s.depth * 0.50f);
    s.soft = nearBokeh ? 0.95f : (0.75f - s.depth * 0.45f);
    s.phase = RandRange(0.0f, kTwoPi20);
    s.swayRate = RandRange(0.5f, 1.4f);
    s.swayAmount = nearBokeh ? RandRange(10.0f, 20.0f) : (RandRange(4.0f, 9.0f) + s.depth * 10.0f);
    s.settles = !nearBokeh;
    s.lump = 0.0f;
    s.age = 0.0f;
    s.life = 0.0f;
    s.vx = RandRange(-12.0f, 12.0f);
    s.vy = s.fallSpeed;
    s.burst = false;
    s.landOnTray = false;
}

void SpawnBurstParticle(float x, float y, float vx, float vy, float size = 0.0f, bool landOnTray = false, float lumpSeed = 0.0f) {
    if (g_sim.burstFlakes.size() >= 200) return;
    Snowflake p;
    p.x = x;
    p.y = y;
    p.vx = vx;
    p.vy = vy;
    p.size = (size > 0.1f) ? size : RandRange(2.0f, 4.6f);
    p.alpha = (lumpSeed > 0.0f) ? RandRange(0.84f, 0.98f) : RandRange(0.68f, 0.94f);
    p.soft = (lumpSeed > 0.0f) ? 0.22f : 0.45f;
    p.phase = RandRange(0.0f, 6.283f);
    p.lump = lumpSeed;
    p.burst = true;
    p.landOnTray = landOnTray;
    g_sim.burstFlakes.push_back(p);
}

void SpawnPowderMote(float x, float y, float vx, float vy, float size = 0.0f) {
    if (g_sim.motes.size() >= 110) return;
    Snowflake m;
    m.x = x;
    m.y = y;
    m.vx = vx;
    m.vy = vy;
    m.size = (size > 0.1f) ? size : RandRange(3.5f, 7.5f);
    m.alpha = RandRange(0.12f, 0.24f);
    m.soft = 1.0f;
    m.age = 0.0f;
    m.life = RandRange(0.45f, 0.90f);
    g_sim.motes.push_back(m);
}

void EnsureSnowPool(int density) {
    int want = (density == 0) ? 125 : (density == 2 ? 350 : 230);
    if (static_cast<int>(g_sim.flakes.size()) > want) {
        g_sim.flakes.resize(want);
    }
    while (static_cast<int>(g_sim.flakes.size()) < want) {
        Snowflake s;
        SpawnFlake(s, false);
        g_sim.flakes.push_back(s);
    }
    int wantCols = std::max(1, (g_sim.scrW + kColWidthPx - 1) / kColWidthPx);
    if (static_cast<int>(g_sim.trayCols.size()) != wantCols) {
        g_sim.trayCols.assign(wantCols, 0.0f);
        g_sim.trayGeo.dirty = true;
    }
}

float DriftCapForColumn(size_t col, float minCap, float maxCap) {
    // Dual-harmonic natural drift capacity envelope along the width
    const float x = static_cast<float>(col * kColWidthPx);
    const float drift = 0.16f * sinf(x * 0.0105f + 0.8f) + 0.10f * sinf(x * 0.037f + 2.1f);
    const float mid = (minCap + maxCap) * 0.5f;
    return std::clamp(mid * (0.95f + drift * 1.45f), minCap, maxCap);
}

void SanitizeSnowColumns(std::vector<float>& cols, float maxH) {
    for (float& v : cols) {
        if (!std::isfinite(v) || v < 0.0f) v = 0.0f;
        else if (v > maxH) v = maxH;
    }
}

bool DepositSnowColumn(std::vector<float>& cols, int col, float amount, float maxH) {
    if (cols.empty() || !std::isfinite(amount) || amount <= 0.0f) return false;
    const int n = static_cast<int>(cols.size());
    col = std::clamp(col, 0, n - 1);
    bool changed = false;
    // 5-tap Gaussian deposit kernel: {0.0625, 0.25, 0.375, 0.25, 0.0625}
    static constexpr float kWeights[5] = {0.0625f, 0.25f, 0.375f, 0.25f, 0.0625f};
    for (int k = -2; k <= 2; ++k) {
        int idx = col + k;
        if (idx < 0 || idx >= n) continue;
        if (!std::isfinite(cols[idx]) || cols[idx] < 0.0f) cols[idx] = 0.0f;
        const float cap = DriftCapForColumn(static_cast<size_t>(idx), maxH * 0.38f, maxH);
        const float fill = std::clamp(1.0f - cols[idx] / std::max(1.0f, cap), 0.0f, 1.0f);
        const float nextVal = std::clamp(cols[idx] + amount * fill * kWeights[k + 2], 0.0f, cap);
        if (std::fabs(nextVal - cols[idx]) >= 0.02f) changed = true;
        cols[idx] = nextVal;
    }
    return changed;
}

bool SettleSnowDrifts(std::vector<float>& cols, bool agitated = false, float maxH = kMaxSnowH) {
    // Alternating angle-of-repose relaxation + crest rounding
    const int n = static_cast<int>(cols.size());
    if (n < 4) return false;
    SanitizeSnowColumns(cols, maxH);
    bool changed = false;
    const float repose = (agitated ? 0.35f : 0.85f) * static_cast<float>(kColWidthPx);
    bool forward = g_sim.relaxFlip;
    g_sim.relaxFlip = !g_sim.relaxFlip;
    for (int pass = 0; pass < 2; ++pass) {
        if (forward) {
            for (int i = 0; i + 1 < n; ++i) {
                const float diff = cols[i] - cols[i + 1];
                if (diff > repose + 0.01f) {
                    const float mv = std::min((diff - repose) * 0.45f, cols[i]);
                    cols[i] -= mv;
                    cols[i + 1] += mv;
                    if (mv >= 0.04f) changed = true;
                } else if (-diff > repose + 0.01f) {
                    const float mv = std::min((-diff - repose) * 0.45f, cols[i + 1]);
                    cols[i + 1] -= mv;
                    cols[i] += mv;
                    if (mv >= 0.04f) changed = true;
                }
            }
        } else {
            for (int i = n - 2; i >= 0; --i) {
                const float diff = cols[i] - cols[i + 1];
                if (diff > repose + 0.01f) {
                    const float mv = std::min((diff - repose) * 0.45f, cols[i]);
                    cols[i] -= mv;
                    cols[i + 1] += mv;
                    if (mv >= 0.04f) changed = true;
                } else if (-diff > repose + 0.01f) {
                    const float mv = std::min((-diff - repose) * 0.45f, cols[i + 1]);
                    cols[i + 1] -= mv;
                    cols[i] += mv;
                    if (mv >= 0.04f) changed = true;
                }
            }
        }
        forward = !forward;
    }
    // Gentle crest rounding (ROUNDING = 0.15)
    for (int i = 1; i + 2 < n; ++i) {
        const float d0 = cols[i - 1] - cols[i];
        const float d1 = cols[i] - cols[i + 1];
        const float d2 = cols[i + 1] - cols[i + 2];
        const float kink = d1 - 0.5f * (d0 + d2);
        if (std::fabs(kink) > 0.04f) {
            const float lo = -std::max(0.0f, cols[i] * 0.25f);
            const float hi = std::max(0.0f, cols[i + 1] * 0.25f);
            if (lo <= hi) {
                const float shift = std::clamp(kink * 0.15f, lo, hi);
                cols[i] -= shift;
                cols[i + 1] += shift;
                if (std::fabs(shift) >= 0.04f) changed = true;
            }
        }
    }
    SanitizeSnowColumns(cols, maxH);
    return changed;
}

bool GetAccurateWindowBounds(HWND hwnd, RECT& outRc) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outRc, sizeof(outRc)))) {
        return true;
    }
    return GetWindowRect(hwnd, &outRc) != FALSE;
}

void RestoreAutoHideIfPlowSaved() {
    if (g_sim.plowSavedAutoHide) {
        g_sim.plowSavedAutoHide = false;
        SetWindowsTaskbarAutoHide(true);
    }
}

void BeginPlowArrival(ULONGLONG now, bool manual = false) {
    HMONITOR mon = GetPrimaryMonitorRect(g_sim.monRc);
    const bool canRaise = !IsFullscreenBlockingFestive(mon) && IsDesktopForPlow(manual);
    if (!manual && !canRaise) {
        return;
    }
    g_sim.plow.active = true;
    g_sim.plow.manualTriggered = manual;
    g_sim.plow.x = -195.0f;
    g_sim.plow.dir = 1.0f;
    g_sim.plow.heapAmount = 0.0f;
    g_sim.plowWaitStartMs = now;
    // Never mutate ABS_AUTOHIDE during idle sweeps — Explorer's ABM_SETSTATE jerks the taskbar animation
}

void EndPlowArrival(ULONGLONG now) {
    g_sim.plow.active = false;
    g_sim.plow.manualTriggered = false;
    g_sim.plow.heapAmount = 0.0f;
    g_sim.lastSweepMs = now;
    RestoreAutoHideIfPlowSaved();
}

void SubtractOccluder(std::vector<VisibleSpan>& spans, int occL, int occR) {
    if (occR <= occL || spans.empty()) return;
    std::vector<VisibleSpan> next;
    next.reserve(spans.size() + 2);
    for (const auto& sp : spans) {
        if (occR <= sp.left || occL >= sp.right) {
            next.push_back(sp);
        } else {
            if (occL > sp.left) next.push_back({sp.left, occL});
            if (occR < sp.right) next.push_back({occR, sp.right});
        }
    }
    spans.swap(next);
}

struct EnumCtx {
    RECT monRc;
    int trayTop;
    std::vector<RECT> occluders;
    std::vector<std::pair<HWND, RECT>> candidates;
};

BOOL CALLBACK EnumVisibleWindowsProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    RECT quickRc{};
    if (!GetWindowRect(hwnd, &quickRc)) return TRUE;
    if (quickRc.right - quickRc.left < 140 || quickRc.bottom - quickRc.top < 80) return TRUE;

    RECT inter{};
    if (!IntersectRect(&inter, &quickRc, &ctx->monRc)) return TRUE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    if (IsOverlayProcessOrClass(hwnd)) return TRUE;

    RECT rc{};
    if (!GetAccurateWindowBounds(hwnd, rc)) return TRUE;
    if (rc.right - rc.left < 140 || rc.bottom - rc.top < 80) return TRUE;

    if (!IntersectRect(&inter, &rc, &ctx->monRc)) return TRUE;

    // Ignore borderless non-maximized fullscreen overlays that would blank out the whole screen
    const int monW = ctx->monRc.right - ctx->monRc.left;
    const int monH = ctx->monRc.bottom - ctx->monRc.top;
    const bool borderlessFull = !IsZoomed(hwnd) &&
                                ((GetWindowLongW(hwnd, GWL_STYLE) & WS_CAPTION) == 0) &&
                                ((rc.right - rc.left) >= monW - 12) &&
                                ((rc.bottom - rc.top) >= monH - 12);
    if (borderlessFull) return TRUE;

    // Only keep windows whose top border sits inside visible desktop area
    if (rc.top >= ctx->monRc.top + 4 && rc.top < ctx->trayTop - 16) {
        if (static_cast<int>(ctx->candidates.size()) < kMaxWindowCaps) {
            ctx->candidates.push_back({hwnd, rc});
        }
    }
    ctx->occluders.push_back(rc);
    return ctx->occluders.size() < 40 ? TRUE : FALSE;
}

void ShakeOffWindowSnow(WindowSnowState& ws, float strength) {
    int colCount = static_cast<int>(ws.cols.size());
    for (int i = 0; i < colCount; ++i) {
        float h = ws.cols[i];
        if (h > 0.6f) {
            int count = std::clamp(static_cast<int>(h * 0.38f), 1, 4);
            for (int k = 0; k < count; ++k) {
                float px = static_cast<float>(ws.rc.left - g_sim.monRc.left + i * kColWidthPx) +
                           RandRange(0.0f, static_cast<float>(kColWidthPx));
                float py = static_cast<float>(ws.rc.top - g_sim.monRc.top) - RandRange(0.0f, h * 0.55f);
                SpawnBurstParticle(px, py, RandRange(-55.0f, 55.0f) * strength, RandRange(-20.0f, 55.0f),
                                   RandRange(2.4f, 4.8f), true);
            }
            ws.cols[i] = 0.0f;
            g_sweptSnowCount.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ws.shakeScore = 0.0f;
    ws.openSinceTick = GetTickCount64();
    ws.geoDirty = true;
}

void SyncWindowSnowRectMoved(WindowSnowState& ws, const RECT& rc, int trayTop, ULONGLONG now) {
    const int dx = rc.left - ws.prevX;
    const int dy = rc.top - ws.prevY;
    if (std::abs(dx) > 0 || std::abs(dy) > 0) {
        const bool flippedX = (dx * ws.prevDx < 0) && (std::abs(dx) >= 12 || std::abs(ws.prevDx) >= 12);
        const bool flippedY = (dy * ws.prevDy < 0) && (std::abs(dy) >= 10 || std::abs(ws.prevDy) >= 10);
        const float dist = std::hypot(static_cast<float>(dx), static_cast<float>(dy));
        if (flippedX || flippedY) {
            ws.shakeScore += 1.15f;
            ws.agitation = std::min(12.0f, ws.agitation + 2.8f);
        } else if (dist > 34.0f) {
            ws.shakeScore += 0.55f;
            ws.agitation = std::min(12.0f, ws.agitation + 1.2f);
        }
        ws.prevDx = dx;
        ws.prevDy = dy;
        ws.lastMoveTick = now;
        ws.prevX = rc.left;
        ws.prevY = rc.top;
        const int offX = rc.left - ws.rc.left;
        for (auto& sp : ws.spans) { sp.left += offX; sp.right += offX; }
        ws.rc = rc;
        if (rc.top < g_sim.monRc.top + 4 || rc.top >= trayTop - 16) ws.spans.clear();
        if (ws.shakeScore >= 2.1f) {
            ShakeOffWindowSnow(ws, std::min(1.5f, ws.shakeScore * 0.55f));
        }
    }
    if (now - ws.lastMoveTick > 420) {
        ws.shakeScore = std::max(0.0f, ws.shakeScore - 0.5f);
    }
}

void UpdateWindowTops(ULONGLONG now, float dt, const FestiveConfig& cfg) {
    g_sim.trayPresent = false;
    g_sim.trayVisible = false;
    bool traySlidingNow = false;
    HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (hTray && IsWindowVisible(hTray) && GetWindowRect(hTray, &g_sim.trayRc)) {
        g_sim.trayPresent = true;
        const int curTop = static_cast<int>(g_sim.trayRc.top);
        const int curBot = static_cast<int>(g_sim.trayRc.bottom);
        const bool midSlide = (curTop < g_sim.monRc.bottom) && (curBot > g_sim.monRc.bottom + 1);
        const bool moved = (g_sim.prevTrayTop >= 0) &&
                           (curTop != g_sim.prevTrayTop || curBot != g_sim.prevTrayBottom);
        if (midSlide || moved) {
            traySlidingNow = true;
            g_sim.trayLastMotionMs = now;
        }
        g_sim.prevTrayTop = curTop;
        g_sim.prevTrayBottom = curBot;
        if (curTop < g_sim.monRc.bottom - 6 && curBot <= g_sim.monRc.bottom + 2) {
            g_sim.trayVisible = true;
        }
    } else {
        g_sim.prevTrayTop = -1;
        g_sim.prevTrayBottom = -1;
    }

    g_sim.traySliding = traySlidingNow || (g_sim.trayLastMotionMs != 0 && (now - g_sim.trayLastMotionMs) < 280ULL);
    const int targetTrayTop = g_sim.trayPresent
                                  ? std::clamp(static_cast<int>(g_sim.trayRc.top),
                                               static_cast<int>(g_sim.monRc.bottom - 96),
                                               static_cast<int>(g_sim.monRc.bottom))
                                  : static_cast<int>(g_sim.monRc.bottom);
    if (g_sim.smoothTrayTop < 0.0f) {
        g_sim.smoothTrayTop = static_cast<float>(targetTrayTop);
    } else {
        const float k = g_sim.traySliding ? std::min(1.0f, dt * 28.0f) : std::min(1.0f, dt * 18.0f);
        g_sim.smoothTrayTop += (static_cast<float>(targetTrayTop) - g_sim.smoothTrayTop) * k;
    }
    g_sim.lastSettledTrayTop = static_cast<int>(std::lround(g_sim.smoothTrayTop));
    const int trayTop = (g_sim.lastSettledTrayTop > 0) ? g_sim.lastSettledTrayTop
                                                       : static_cast<int>(g_sim.monRc.bottom);
    if (g_sim.traySliding) return;
    const bool needMask = cfg.snowDesktopOnly || !cfg.garlandOverApps;
    const bool needCaps = cfg.windowSnowEnabled;

    if (!needCaps && !needMask) {
        g_sim.winSnow.clear();
        g_sim.activeWinOrder.clear();
        if (!g_sim.appWindowRects.empty()) {
            g_sim.appWindowRects.clear();
            g_sim.maskDirty = true;
        }
        return;
    }

    if ((now - g_sim.lastFgCheckMs) >= 40) {
        HWND fgNow = GetForegroundWindow();
        if (fgNow != g_sim.lastTrackedFg) {
            g_sim.lastTrackedFg = fgNow;
            if (fgNow) GetAccurateWindowBounds(fgNow, g_sim.lastTrackedFgRc);
            g_sim.lastEnumMs = 0;
        } else if (fgNow) {
            RECT rcNow{};
            if (GetAccurateWindowBounds(fgNow, rcNow) && memcmp(&rcNow, &g_sim.lastTrackedFgRc, sizeof(RECT)) != 0) {
                g_sim.lastTrackedFgRc = rcNow;
                g_sim.lastEnumMs = 0;
            }
        }
    }

    if (g_sim.lastEnumMs == 0 || (now - g_sim.lastEnumMs) >= 280) {
        g_sim.lastEnumMs = now;
        EnumCtx ctx;
        ctx.monRc = g_sim.monRc;
        ctx.trayTop = trayTop;
        EnumWindows(EnumVisibleWindowsProc, reinterpret_cast<LPARAM>(&ctx));

        if (needMask) {
            std::vector<RECT> nextMaskRects;
            nextMaskRects.reserve(ctx.occluders.size());
            for (const auto& rc : ctx.occluders) {
                RECT cl{
                    std::max<LONG>(rc.left, g_sim.monRc.left),
                    std::max<LONG>(rc.top, g_sim.monRc.top),
                    std::min<LONG>(rc.right, g_sim.monRc.right),
                    std::min<LONG>(rc.bottom, trayTop)
                };
                if (cl.right > cl.left && cl.bottom > cl.top) {
                    nextMaskRects.push_back(cl);
                }
            }
            if (nextMaskRects.size() != g_sim.appWindowRects.size() ||
                (!nextMaskRects.empty() && memcmp(nextMaskRects.data(), g_sim.appWindowRects.data(),
                                                  nextMaskRects.size() * sizeof(RECT)) != 0)) {
                g_sim.appWindowRects = std::move(nextMaskRects);
                g_sim.maskDirty = true;
            }
        } else if (!g_sim.appWindowRects.empty()) {
            g_sim.appWindowRects.clear();
            g_sim.maskDirty = true;
        }

        if (!needCaps) {
            g_sim.winSnow.clear();
            g_sim.activeWinOrder.clear();
            g_sim.lastFgCheckMs = now;
            return;
        }

        g_sim.activeWinOrder.clear();
        std::vector<RECT> above;
        above.reserve(ctx.occluders.size());

        size_t occIdx = 0;
        for (const auto& [hwnd, rc] : ctx.candidates) {
            while (occIdx < ctx.occluders.size() &&
                   memcmp(&ctx.occluders[occIdx], &rc, sizeof(RECT)) != 0) {
                above.push_back(ctx.occluders[occIdx]);
                ++occIdx;
            }
            if (occIdx < ctx.occluders.size()) ++occIdx;

            std::vector<VisibleSpan> spans;
            int visL = std::max<int>(rc.left + 14, g_sim.monRc.left);
            int visR = std::min<int>(rc.right - 14, g_sim.monRc.right);
            if (visR > visL) {
                spans.push_back({visL, visR});
                for (const auto& ab : above) {
                    if (ab.top <= rc.top + 4 && ab.bottom >= rc.top - 2) {
                        SubtractOccluder(spans, ab.left, ab.right);
                        if (spans.empty()) break;
                    }
                }
            }
            above.push_back(rc);

            if (spans.empty()) continue;

            auto& ws = g_sim.winSnow[hwnd];
            const int winW = rc.right - rc.left;
            const int wantCols = std::max(1, (winW + kColWidthPx - 1) / kColWidthPx);
            if (ws.lastSeenTick == 0) {
                ws.rc = rc;
                ws.prevX = rc.left;
                ws.prevY = rc.top;
                ws.openSinceTick = now;
                ws.lastMoveTick = now;
                ws.cols.assign(wantCols, 0.0f);
                ws.geoDirty = true;
            } else {
                if (memcmp(&ws.rc, &rc, sizeof(RECT)) != 0) ws.geoDirty = true;
                ws.rc = rc;
                if (static_cast<int>(ws.cols.size()) != wantCols) {
                    ws.cols.resize(wantCols, 0.0f);
                    ws.geoDirty = true;
                }
            }
            if (ws.spans.size() != spans.size() ||
                memcmp(ws.spans.data(), spans.data(), spans.size() * sizeof(VisibleSpan)) != 0) {
                ws.spans = std::move(spans);
                ws.geoDirty = true;
            }
            ws.lastSeenTick = now;
            g_sim.activeWinOrder.push_back(hwnd);
        }

        // Desktop widgets also catch falling snow along their top edge (covered by app occluders if overlapped)
        for (int wi = 0; wi < kWidgetCount; ++wi) {
            HWND wh = g_widgetHwnds[wi];
            if (!wh || !IsWindowVisible(wh) || IsIconic(wh)) continue;
            RECT wrc{};
            if (!GetWindowRect(wh, &wrc)) continue;
            if (wrc.right - wrc.left < 60 || wrc.bottom - wrc.top < 40) continue;
            if (wrc.top < g_sim.monRc.top + 4 || wrc.top >= trayTop - 16) continue;
            RECT inter{};
            if (!IntersectRect(&inter, &wrc, &g_sim.monRc)) continue;

            std::vector<VisibleSpan> spans;
            int visL = std::max<int>(wrc.left + 18, g_sim.monRc.left);
            int visR = std::min<int>(wrc.right - 18, g_sim.monRc.right);
            if (visR > visL) {
                spans.push_back({visL, visR});
                for (const auto& ab : ctx.occluders) {
                    if (ab.top <= wrc.top + 4 && ab.bottom >= wrc.top - 2) {
                        SubtractOccluder(spans, ab.left, ab.right);
                        if (spans.empty()) break;
                    }
                }
            }
            if (spans.empty()) continue;

            auto& ws = g_sim.winSnow[wh];
            const int wW = wrc.right - wrc.left;
            const int wantCols = std::max(1, (wW + kColWidthPx - 1) / kColWidthPx);
            if (ws.lastSeenTick == 0) {
                ws.rc = wrc;
                ws.prevX = wrc.left;
                ws.prevY = wrc.top;
                ws.openSinceTick = now;
                ws.lastMoveTick = now;
                ws.cols.assign(wantCols, 0.0f);
                ws.geoDirty = true;
            } else {
                if (memcmp(&ws.rc, &wrc, sizeof(RECT)) != 0) ws.geoDirty = true;
                ws.rc = wrc;
                if (static_cast<int>(ws.cols.size()) != wantCols) {
                    ws.cols.resize(wantCols, 0.0f);
                    ws.geoDirty = true;
                }
            }
            if (ws.spans.size() != spans.size() ||
                memcmp(ws.spans.data(), spans.data(), spans.size() * sizeof(VisibleSpan)) != 0) {
                ws.spans = std::move(spans);
                ws.geoDirty = true;
            }
            ws.lastSeenTick = now;
            g_sim.activeWinOrder.push_back(wh);
        }

        for (auto it = g_sim.winSnow.begin(); it != g_sim.winSnow.end(); ) {
            if (now - it->second.lastSeenTick > 900) it = g_sim.winSnow.erase(it);
            else ++it;
        }
    }

    // Fast single-HWND foreground tracking every ~40ms using exact DWM bounds (zero shadow jitter!)
    if ((now - g_sim.lastFgCheckMs) >= 40) {
        g_sim.lastFgCheckMs = now;
        HWND fg = GetForegroundWindow();
        if (fg) {
            auto it = g_sim.winSnow.find(fg);
            if (it != g_sim.winSnow.end()) {
                RECT rc{};
                if (GetAccurateWindowBounds(fg, rc)) {
                    SyncWindowSnowRectMoved(it->second, rc, trayTop, now);
                }
            }
        }
        // Track dragged/shaken desktop widgets
        for (int wi = 0; wi < kWidgetCount; ++wi) {
            HWND wh = g_widgetHwnds[wi];
            if (!wh || wh == fg || !IsWindowVisible(wh)) continue;
            auto it = g_sim.winSnow.find(wh);
            if (it == g_sim.winSnow.end()) continue;
            RECT rc{};
            if (GetWindowRect(wh, &rc)) {
                SyncWindowSnowRectMoved(it->second, rc, trayTop, now);
            }
        }
    }

    // Gentle natural window snow pockets & agitation relaxation
    const float speedScale = std::clamp(cfg.snowSpeedPct, 15, 200) / 100.0f;
    const float densScale = (cfg.snowDensity == 0) ? 0.55f : (cfg.snowDensity == 2 ? 1.45f : 1.0f);
    const int pocketDrops = (dt > 0.0f && Rand01() < std::clamp(dt * 12.0f * speedScale * densScale, 0.05f, 0.95f)) ? 1 : 0;
    for (HWND hwnd : g_sim.activeWinOrder) {
        auto it = g_sim.winSnow.find(hwnd);
        if (it == g_sim.winSnow.end()) continue;
        auto& ws = it->second;
        ws.agitation *= std::exp(-dt / 0.30f);
        if (ws.agitation > 2.2f && !ws.cols.empty()) {
            const int n = static_cast<int>(ws.cols.size());
            const int c = std::rand() % n;
            if (ws.cols[c] > 1.2f) {
                const float drop = ws.cols[c] * 0.5f;
                ws.cols[c] -= drop;
                ws.geoDirty = true;
                float wx = static_cast<float>(ws.rc.left - g_sim.monRc.left + c * kColWidthPx);
                float wy = static_cast<float>(ws.rc.top - g_sim.monRc.top) - ws.cols[c];
                SpawnBurstParticle(wx, wy, RandRange(-45.0f, 45.0f), RandRange(-90.0f, -25.0f),
                                   std::clamp(drop * 0.7f, 2.5f, 6.5f), true, Rand01() + 0.05f);
                SpawnPowderMote(wx, wy, RandRange(-20.0f, 20.0f), RandRange(-45.0f, -15.0f));
            }
        }
        if (pocketDrops > 0 && !ws.spans.empty() && !ws.cols.empty()) {
            const auto& sp = ws.spans[static_cast<size_t>(std::rand()) % ws.spans.size()];
            int c0 = std::clamp<int>((sp.left - ws.rc.left) / kColWidthPx, 0, static_cast<int>(ws.cols.size()) - 1);
            int c1 = std::clamp<int>((sp.right - ws.rc.left) / kColWidthPx, 0, static_cast<int>(ws.cols.size()) - 1);
            if (c1 >= c0) {
                int pick = c0 + (std::rand() % (c1 - c0 + 1));
                if (DepositSnowColumn(ws.cols, pick, RandRange(0.55f, 1.35f), kLedgeSnowH)) {
                    ws.geoDirty = true;
                }
            }
        }
        if (SettleSnowDrifts(ws.cols, ws.agitation > 3.0f, kLedgeSnowH)) {
            ws.geoDirty = true;
        }
    }
}

bool SweepColsAtX(std::vector<float>& cols, int baseLeft, int cx, float cy,
                  float moveX, float moveY, float radiusPx, bool countSwept, bool spawnDropTray) {
    if (cols.empty()) return false;
    bool changed = false;
    const int n = static_cast<int>(cols.size());
    const float cursorSpeed = std::hypot(moveX, moveY);
    const float sprayShare = std::clamp((cursorSpeed - 4.0f) / 18.0f, 0.25f, 0.85f);
    int c0 = std::clamp(static_cast<int>((cx - radiusPx - baseLeft) / kColWidthPx), 0, n - 1);
    int c1 = std::clamp(static_cast<int>((cx + radiusPx - baseLeft) / kColWidthPx), 0, n - 1);
    for (int c = c0; c <= c1; ++c) {
        float colX = static_cast<float>(baseLeft - g_sim.monRc.left + c * kColWidthPx + kColWidthPx * 0.5f);
        float dist = std::abs(colX + g_sim.monRc.left - cx);
        if (dist > radiusPx) continue;
        float trough = std::sqrt(std::max(0.0f, radiusPx * radiusPx - dist * dist));
        float carveH = cols[c] - (trough * 0.45f + 1.2f);
        float prev = std::isfinite(cols[c]) ? std::max(0.0f, cols[c]) : 0.0f;
        if (prev > 0.2f) {
            float cut = std::clamp(std::max(0.8f, prev - std::max(0.0f, carveH)), 0.0f, prev);
            cols[c] = std::max(0.0f, prev - cut);
            changed = true;
            // Push un-sprayed snow smoothly to outer rim edges (carve physics)
            const float pushAmt = cut * (1.0f - sprayShare) * 0.45f;
            if (pushAmt > 0.05f) {
                int sideCol = (colX + g_sim.monRc.left >= cx) ? (c1 + 2) : (c0 - 2);
                DepositSnowColumn(cols, std::clamp(sideCol, 0, n - 1), pushAmt,
                                  spawnDropTray ? kLedgeSnowH : kMaxSnowH);
            }
            if (cut > 0.5f && Rand01() > 0.30f) {
                float py = cy - g_sim.monRc.top - prev * 0.45f;
                SpawnBurstParticle(colX, py,
                                   moveX * RandRange(2.2f, 4.8f) + RandRange(-32.0f, 32.0f),
                                   spawnDropTray ? RandRange(-35.0f, 20.0f) : RandRange(-95.0f, -20.0f),
                                   RandRange(2.2f, 4.8f), spawnDropTray, Rand01() * 0.8f + 0.1f);
                SpawnPowderMote(colX, py, moveX * 1.4f + RandRange(-18.0f, 18.0f), RandRange(-45.0f, -15.0f));
                if (countSwept) g_sweptSnowCount.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return changed;
}

void HandleMouseBrush(ULONGLONG now, float dt, const FestiveConfig& cfg) {
    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    if (!g_sim.hasLastCursor) {
        g_sim.lastCursor = pt;
        g_sim.hasLastCursor = true;
        return;
    }
    const float dx = static_cast<float>(pt.x - g_sim.lastCursor.x);
    const float dy = static_cast<float>(pt.y - g_sim.lastCursor.y);
    g_sim.lastCursor = pt;
    const float invDt = (dt > 0.004f) ? (1.0f / dt) : 60.0f;
    const float targetVx = std::clamp(dx * invDt, -500.0f, 500.0f);
    const float targetVy = std::clamp(dy * invDt, -500.0f, 500.0f);
    g_sim.cursorVelX += (targetVx - g_sim.cursorVelX) * 0.5f;
    g_sim.cursorVelY += (targetVy - g_sim.cursorVelY) * 0.5f;
    const float dist = std::hypot(dx, dy);
    if (dist < 1.5f) return;

    if (cfg.taskbarSnowEnabled && g_sim.trayPresent && !g_sim.trayCols.empty()) {
        const int brushTop = (g_sim.lastSettledTrayTop > 0)
                               ? std::min(g_sim.lastSettledTrayTop, static_cast<int>(g_sim.monRc.bottom - 2))
                               : static_cast<int>(g_sim.monRc.bottom - 2);
        if (pt.y >= brushTop - 32 && pt.y <= g_sim.monRc.bottom &&
            pt.x >= g_sim.monRc.left && pt.x <= g_sim.monRc.right) {
            g_sim.lastSweepMs = now;
            if (SweepColsAtX(g_sim.trayCols, g_sim.monRc.left, pt.x, static_cast<float>(brushTop),
                             dx, dy, 18.0f, true, false)) {
                g_sim.trayGeo.dirty = true;
            }
        }
    }

    if (cfg.windowSnowEnabled) {
        for (HWND hwnd : g_sim.activeWinOrder) {
            auto it = g_sim.winSnow.find(hwnd);
            if (it == g_sim.winSnow.end()) continue;
            auto& ws = it->second;
            if (std::abs(pt.y - ws.rc.top) <= 18 && pt.x >= ws.rc.left && pt.x <= ws.rc.right) {
                if (SweepColsAtX(ws.cols, ws.rc.left, pt.x, static_cast<float>(ws.rc.top),
                                 dx, dy, 14.0f, true, true)) {
                    ws.geoDirty = true;
                }
            }
        }
    }
}

void UpdateSnowAndPlow(ULONGLONG now, float dt, const FestiveConfig& cfg) {
    const float speedScale = std::clamp(cfg.snowSpeedPct, 15, 200) / 100.0f;
    const float densScale = (cfg.snowDensity == 0) ? 0.55f : (cfg.snowDensity == 2 ? 1.45f : 1.0f);

    if (cfg.snowEnabled) {
        EnsureSnowPool(cfg.snowDensity);
    } else {
        g_sim.flakes.clear();
    }

    const int effTrayTop = (g_sim.lastSettledTrayTop > 0)
                             ? std::min(g_sim.lastSettledTrayTop, static_cast<int>(g_sim.monRc.bottom - 2))
                             : static_cast<int>(g_sim.monRc.bottom - 2);

    // Organic uneven pockets + relaxation (never flat!)
    if (cfg.snowEnabled && cfg.taskbarSnowEnabled && g_sim.trayPresent && !g_sim.trayCols.empty()) {
        const int nCols = static_cast<int>(g_sim.trayCols.size());
        const float rate = dt * speedScale * densScale * 26.0f;
        int drops = static_cast<int>(rate);
        if (Rand01() < (rate - static_cast<float>(drops))) ++drops;
        for (int k = 0; k < drops; ++k) {
            const int col = std::rand() % nCols;
            if (DepositSnowColumn(g_sim.trayCols, col, RandRange(0.55f, 1.55f), kMaxSnowH)) {
                g_sim.trayGeo.dirty = true;
            }
        }
        if (SettleSnowDrifts(g_sim.trayCols, false)) {
            g_sim.trayGeo.dirty = true;
        }
    } else if (!cfg.taskbarSnowEnabled) {
        std::fill(g_sim.trayCols.begin(), g_sim.trayCols.end(), 0.0f);
        g_sim.trayGeo.dirty = true;
    }

    // Wandering wind + multi-harmonic gentle breeze
    float wX = 0.0f, wY = 0.0f;
    GetAmbientWind(static_cast<double>(g_sim.timeAcc), wX, wY);
    const float breezeX = 10.0f * sinf(g_sim.timeAcc * 0.07f)
                        +  6.0f * sinf(g_sim.timeAcc * 0.19f + 1.7f)
                        +  3.0f * sinf(g_sim.timeAcc * 0.43f + 4.1f)
                        + wX * 95.0f;
    const float lift = (wY > 0.0f) ? (1.0f - 0.55f * wY) : (1.0f - 0.85f * wY);
    const float curLocalX = static_cast<float>(g_sim.lastCursor.x - g_sim.monRc.left) + 4.0f;
    const float curLocalY = static_cast<float>(g_sim.lastCursor.y - g_sim.monRc.top) + 8.0f;
    const float wakeSpeed = std::hypot(g_sim.cursorVelX, g_sim.cursorVelY);
    const bool hasWake = g_sim.hasLastCursor && (wakeSpeed > 20.0f);
    const float followK = std::min(dt * 1.4f, 1.0f);
    const float settleK = std::min(dt * 1.6f, 1.0f);
    constexpr float kTwoPi20 = 20.0f * 3.14159265f;

    for (auto& f : g_sim.flakes) {
        f.vx += (breezeX * (0.35f + 0.65f * f.depth) - f.vx) * followK;
        f.vy += (f.fallSpeed * lift - f.vy) * settleK;
        f.phase += f.swayRate * dt * speedScale;
        if (f.phase > kTwoPi20) f.phase -= kTwoPi20;

        // Dual-harmonic sway & subtle vertical flutter
        const float sway = (cosf(f.phase) + 0.3f * cosf(f.phase * 2.3f)) * f.swayAmount;
        const float flutter = 1.0f + 0.12f * sinf(f.phase * 1.3f);
        f.x += (f.vx + sway) * dt * speedScale;
        f.y += (f.vy * flutter) * dt * speedScale;

        // Aerodynamic wake around moving mouse cursor (80px radius)
        if (hasWake) {
            const float dx = f.x - curLocalX;
            const float dy = f.y - curLocalY;
            const float d2 = dx * dx + dy * dy;
            if (d2 < 6400.0f) { // < 80 px
                const float d = std::sqrt(d2);
                const float falloff = 1.0f - (d / 80.0f);
                const float blend = std::min(falloff * falloff * 4.0f * dt, 1.0f);
                f.vx += (g_sim.cursorVelX - f.vx) * blend;
                f.vy += (g_sim.cursorVelY - f.vy) * blend;
            }
        }

        // Seamless horizontal wrapping (no blank edges when wind blows sideways!)
        if (f.x < -30.0f) f.x += static_cast<float>(g_sim.scrW + 60);
        else if (f.x > static_cast<float>(g_sim.scrW + 30)) f.x -= static_cast<float>(g_sim.scrW + 60);

        bool hit = false;
        const int ixScr = g_sim.monRc.left + static_cast<int>(f.x);
        const int iyScr = g_sim.monRc.top + static_cast<int>(f.y);

        // Exposed window ledges catch settling snow
        if (cfg.windowSnowEnabled && f.settles && f.depth < 0.72f) {
            for (HWND hwnd : g_sim.activeWinOrder) {
                auto it = g_sim.winSnow.find(hwnd);
                if (it == g_sim.winSnow.end()) continue;
                auto& ws = it->second;
                if (iyScr >= ws.rc.top - 4 && iyScr <= ws.rc.top + 8) {
                    for (const auto& sp : ws.spans) {
                        if (ixScr >= sp.left && ixScr <= sp.right) {
                            int col = (ixScr - ws.rc.left) / kColWidthPx;
                            if (DepositSnowColumn(ws.cols, col, f.size * f.size * 0.14f, kLedgeSnowH)) {
                                ws.geoDirty = true;
                            }
                            hit = true;
                            break;
                        }
                    }
                    if (hit) break;
                }
            }
        }

        // Christmas tree boughs & presents catch falling snow
        if (!hit && cfg.treeEnabled && g_sim.tree.built && f.settles && f.depth < 0.78f) {
            const float relX = f.x - g_sim.tree.baseX;
            const float relYUp = g_sim.tree.baseY - f.y; // Y-up in tree space
            if (std::fabs(relX) <= 105.0f * g_sim.tree.scale && relYUp >= -6.0f && relYUp <= 185.0f * g_sim.tree.scale) {
                for (int bi = static_cast<int>(g_sim.tree.boughs.size()) - 1; bi >= 0; --bi) {
                    auto& b = g_sim.tree.boughs[bi];
                    if (b.isLeader || b.depth < -0.2f || b.snowLoad >= 0.96f) continue;
                    const float minX = std::min(b.curBaseX, b.curTipX) - 6.0f;
                    const float maxX = std::max(b.curBaseX, b.curTipX) + 6.0f;
                    const float midY = (b.curBaseY + b.curTipY) * 0.5f;
                    if (f.x >= minX && f.x <= maxX && std::fabs(f.y - midY) <= b.width * g_sim.tree.scale * 0.36f) {
                        if (Rand01() < 0.55f) {
                            b.snowLoad = std::min(1.0f, b.snowLoad + 0.045f * f.size);
                            hit = true;
                        }
                        break;
                    }
                }
                if (!hit && cfg.treeDecorEnabled && relYUp >= 0.0f && relYUp <= 32.0f * g_sim.tree.scale) {
                    for (auto& pr : g_sim.tree.presents) {
                        const float px = g_sim.tree.baseX + pr.offsetX * g_sim.tree.scale;
                        const float pw = pr.w * g_sim.tree.scale * 0.55f;
                        const float pTop = g_sim.tree.baseY - pr.h * g_sim.tree.scale;
                        if (pr.lidAngle < 0.06f && std::fabs(f.x - px) <= pw && std::fabs(f.y - pTop) <= 6.0f) {
                            pr.snowAmount = std::min(1.0f, pr.snowAmount + 0.08f);
                            hit = true;
                            break;
                        }
                    }
                }
            }
        }

        // Settling flakes land on taskbar / ground drift
        if (!hit && cfg.taskbarSnowEnabled && f.settles && g_sim.trayPresent && !g_sim.trayCols.empty()) {
            if (iyScr >= effTrayTop - 3 && ixScr >= g_sim.monRc.left && ixScr < g_sim.monRc.right) {
                int col = (ixScr - g_sim.monRc.left) / kColWidthPx;
                DepositSnowColumn(g_sim.trayCols, col, f.size * f.size * 0.18f, kMaxSnowH);
                hit = true;
            }
        }

        if (hit || f.y > static_cast<float>(g_sim.scrH + 12)) {
            SpawnFlake(f, true);
        }
    }

    // Advance falling chunks/lumps & burst into splashes + powder motes on landing!
    for (size_t i = 0; i < g_sim.burstFlakes.size(); ) {
        auto& b = g_sim.burstFlakes[i];
        b.vy = std::min(580.0f, b.vy + 650.0f * dt * speedScale);
        const float drag = std::exp(-0.8f * dt);
        b.vx *= drag;
        b.x += (b.vx + breezeX * 0.25f) * dt * speedScale;
        b.y += b.vy * dt * speedScale;

        bool landed = false;
        if (b.landOnTray && cfg.taskbarSnowEnabled && g_sim.trayPresent && !g_sim.trayCols.empty()) {
            const int ixScr = g_sim.monRc.left + static_cast<int>(b.x);
            const int iyScr = g_sim.monRc.top + static_cast<int>(b.y);
            if (iyScr >= effTrayTop - 2 && ixScr >= g_sim.monRc.left && ixScr < g_sim.monRc.right) {
                int col = (ixScr - g_sim.monRc.left) / kColWidthPx;
                DepositSnowColumn(g_sim.trayCols, col, std::max(0.9f, b.size * 0.35f), kMaxSnowH);
                g_sim.trayGeo.dirty = true;
                SpawnPowderMote(b.x, static_cast<float>(effTrayTop - g_sim.monRc.top) - 3.0f,
                                b.vx * 0.25f + RandRange(-22.0f, 22.0f), RandRange(-40.0f, -15.0f), b.size * 1.4f);
                landed = true;
            }
        }

        if (!b.landOnTray) b.alpha = std::max(0.0f, b.alpha - 0.55f * dt);
        if (landed || b.y > static_cast<float>(g_sim.scrH + 14) || b.alpha <= 0.02f) {
            g_sim.burstFlakes[i] = g_sim.burstFlakes.back();
            g_sim.burstFlakes.pop_back();
        } else {
            ++i;
        }
    }

    // Advance expanding powder motes (dust puffs)
    for (size_t i = 0; i < g_sim.motes.size(); ) {
        auto& m = g_sim.motes[i];
        m.age += dt * speedScale;
        if (m.age >= m.life) {
            g_sim.motes[i] = g_sim.motes.back();
            g_sim.motes.pop_back();
            continue;
        }
        m.x += (m.vx + breezeX * 0.2f) * dt * speedScale;
        m.y += m.vy * dt * speedScale;
        m.vy += 15.0f * dt;
        ++i;
    }

    // Autonomous or manually-summoned Snowplow: raises auto-hidden taskbar if needed, then clears the whole taskbar edge
    const bool allowAutoPlow = cfg.snowEnabled && cfg.taskbarSnowEnabled && cfg.snowplowEnabled;
    if (g_sim.trayPresent && (allowAutoPlow || (g_sim.plow.active && g_sim.plow.manualTriggered))) {
        if (!g_sim.plow.active && allowAutoPlow && !g_sim.trayCols.empty() && IsDesktopForPlow(false)) {
            const ULONGLONG idleWait = static_cast<ULONGLONG>(std::clamp(32000.0f / std::max(0.6f, speedScale), 18000.0f, 50000.0f));
            if (now - g_sim.lastSweepMs >= idleWait) {
                float sum = 0.0f;
                float peak = 0.0f;
                for (float v : g_sim.trayCols) { sum += v; if (v > peak) peak = v; }
                float avg = sum / static_cast<float>(g_sim.trayCols.size());
                if (avg >= 5.5f || peak >= 11.5f) {
                    BeginPlowArrival(now, false);
                }
            }
        }
        if (g_sim.plow.active) {
            const bool waitingTrayRise = g_sim.plowSavedAutoHide && !g_sim.trayVisible &&
                                         ((now - g_sim.plowWaitStartMs) < 520);
            if (!waitingTrayRise) {
                const float truckSpeed = 145.0f * speedScale;
                g_sim.plow.x += truckSpeed * dt * g_sim.plow.dir;
                g_sim.plow.wheelAngle += truckSpeed * dt * 0.10f;
            }

            if (!g_sim.trayCols.empty()) {
                int bladeL = static_cast<int>(g_sim.plow.x + 42.0f);
                int bladeR = static_cast<int>(g_sim.plow.x + 88.0f);
                int c0 = std::clamp(bladeL / kColWidthPx, 0, static_cast<int>(g_sim.trayCols.size()) - 1);
                int c1 = std::clamp(bladeR / kColWidthPx, 0, static_cast<int>(g_sim.trayCols.size()) - 1);
                for (int c = c0; c <= c1; ++c) {
                    float removed = g_sim.trayCols[c];
                    if (removed > 0.2f) {
                        g_sim.trayCols[c] = 0.0f;
                        g_sim.trayGeo.dirty = true;
                        g_sim.plow.heapAmount = std::min(16.0f, g_sim.plow.heapAmount * 0.96f + removed * 0.35f);
                        if (Rand01() > 0.45f) {
                            float sx = static_cast<float>(c * kColWidthPx + kColWidthPx / 2);
                            float sy = static_cast<float>(effTrayTop - g_sim.monRc.top);
                            SpawnBurstParticle(sx + 6.0f, sy - 4.0f,
                                               RandRange(38.0f, 125.0f), RandRange(-105.0f, -32.0f),
                                               RandRange(2.2f, 4.4f), false, Rand01() * 0.7f + 0.1f);
                            SpawnPowderMote(sx + 8.0f, sy - 6.0f, RandRange(20.0f, 65.0f), RandRange(-55.0f, -18.0f));
                            g_sweptSnowCount.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
            if (g_sim.plow.x > static_cast<float>(g_sim.scrW + 150)) {
                EndPlowArrival(now);
            }
        }
    } else if (g_sim.plow.active) {
        EndPlowArrival(now);
    }
}

D2D1_COLOR_F HsvToColor(float hDeg, float s, float v, float a) {
    float c = v * s;
    float x = c * (1.0f - std::fabs(fmodf(hDeg / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float r = 0, g = 0, b = 0;
    int sector = static_cast<int>(hDeg / 60.0f) % 6;
    switch (sector) {
    case 0: r = c; g = x; b = 0; break;
    case 1: r = x; g = c; b = 0; break;
    case 2: r = 0; g = c; b = x; break;
    case 3: r = 0; g = x; b = c; break;
    case 4: r = x; g = 0; b = c; break;
    default: r = c; g = 0; b = x; break;
    }
    return D2D1::ColorF(r + m, g + m, b + m, a);
}

void BuildSmoothSnowGeometry(ID2D1Factory1* factory, CachedSnowGeo& cache,
                             float baseX, float baseY, int spanL, int spanR,
                             int rcLeft, const std::vector<float>& cols, bool isWindowLedge) {
    cache.geo.Reset();
    cache.topLineGeo.Reset();
    cache.dirty = false;
    cache.buildBaseX = baseX;
    cache.buildBaseY = baseY;
    cache.buildSpanL = spanL;
    cache.buildSpanR = spanR;
    cache.buildRcLeft = rcLeft;

    const float maxAllowedH = isWindowLedge ? kLedgeSnowH : kMaxSnowH;
    cache.buildPeakH = 2.0f;

    if (!factory || cols.empty() || spanR <= spanL) return;
    if (!std::isfinite(baseX) || !std::isfinite(baseY)) return;
    const float maxY = static_cast<float>(std::max(1, g_sim.scrH) + 32);
    if (baseY < 1.0f || baseY > maxY) return;

    const int nCols = static_cast<int>(cols.size());
    const int c0 = std::clamp((spanL - rcLeft) / kColWidthPx, 0, nCols - 1);
    const int c1 = std::clamp((spanR - rcLeft) / kColWidthPx, 0, nCols - 1);

    auto safeCol = [&](int idx) -> float {
        const float v = cols[idx];
        return (std::isfinite(v) && v > 0.0f) ? std::min(v, maxAllowedH) : 0.0f;
    };

    std::vector<D2D1_POINT_2F> pts;
    pts.reserve(static_cast<size_t>(c1 - c0 + 4));
    float peakH = 2.0f;
    const float spanW = static_cast<float>(spanR - spanL);
    for (int c = c0; c <= c1; ++c) {
        // 3-tap smoothing filter (0.25*L + 0.5*C + 0.25*R)
        const float hl = safeCol(std::max(0, c - 1));
        const float hc = safeCol(c);
        const float hr = safeCol(std::min(nCols - 1, c + 1));
        float h = hl * 0.25f + hc * 0.50f + hr * 0.25f;

        float x0 = std::max(static_cast<float>(spanL - rcLeft), static_cast<float>(c * kColWidthPx)) + baseX;
        float x1 = std::min(static_cast<float>(spanR - rcLeft), static_cast<float>((c + 1) * kColWidthPx)) + baseX;
        if (x1 <= x0) continue;
        const float mx = (x0 + x1) * 0.5f;

        // Taper window ledges gently around rounded Win11 corners
        if (isWindowLedge) {
            const float localX = mx - (static_cast<float>(spanL - rcLeft) + baseX);
            const float inset = std::min(localX, spanW - localX);
            if (inset < 10.0f) {
                h *= std::clamp(inset / 10.0f, 0.0f, 1.0f);
            }
        }
        h = std::clamp(h, 0.0f, maxAllowedH);
        if (h > peakH) peakH = h;
        pts.push_back(D2D1::Point2F(mx, baseY - h));
    }
    if (pts.size() < 2) return;
    cache.buildPeakH = std::clamp(peakH, 2.0f, maxAllowedH);

    bool hasAnySnow = false;
    for (const auto& p : pts) {
        if (baseY - p.y >= 0.4f) { hasAnySnow = true; break; }
    }
    if (!hasAnySnow) return;

    const float startX = static_cast<float>(spanL - rcLeft) + baseX;
    const float endX = static_cast<float>(spanR - rcLeft) + baseX;
    if (!std::isfinite(startX) || !std::isfinite(endX) || endX <= startX) return;

    auto boundsValid = [&](ID2D1PathGeometry* g) -> bool {
        if (!g) return false;
        D2D1_RECT_F gb{};
        if (FAILED(g->GetBounds(nullptr, &gb))) return false;
        if (!std::isfinite(gb.left) || !std::isfinite(gb.top) ||
            !std::isfinite(gb.right) || !std::isfinite(gb.bottom)) return false;
        return (gb.bottom - gb.top) <= (maxAllowedH + 8.0f) &&
               gb.top >= (baseY - maxAllowedH - 4.0f) &&
               gb.bottom <= (baseY + 4.0f);
    };

    ComPtr<ID2D1PathGeometry> geo;
    if (SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(geo->Open(&sink)) && sink) {
            sink->BeginFigure(D2D1::Point2F(startX, baseY + 1.2f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(startX, baseY));
            for (size_t i = 0; i + 1 < pts.size(); ++i) {
                D2D1_POINT_2F mid = D2D1::Point2F((pts[i].x + pts[i + 1].x) * 0.5f,
                                                  (pts[i].y + pts[i + 1].y) * 0.5f);
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(pts[i], mid));
            }
            sink->AddLine(pts.back());
            sink->AddLine(D2D1::Point2F(endX, baseY));
            sink->AddLine(D2D1::Point2F(endX, baseY + 1.2f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close()) && boundsValid(geo.Get())) {
                cache.geo = std::move(geo);
            }
        }
    }

    // Crisp open top rim contour for sunlit top crust highlight (never draws a bottom stroke!)
    ComPtr<ID2D1PathGeometry> topGeo;
    if (SUCCEEDED(factory->CreatePathGeometry(&topGeo)) && topGeo) {
        ComPtr<ID2D1GeometrySink> tsink;
        if (SUCCEEDED(topGeo->Open(&tsink)) && tsink) {
            tsink->BeginFigure(pts.front(), D2D1_FIGURE_BEGIN_HOLLOW);
            for (size_t i = 0; i + 1 < pts.size(); ++i) {
                D2D1_POINT_2F mid = D2D1::Point2F((pts[i].x + pts[i + 1].x) * 0.5f,
                                                  (pts[i].y + pts[i + 1].y) * 0.5f);
                tsink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(pts[i], mid));
            }
            tsink->AddLine(pts.back());
            tsink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(tsink->Close()) && boundsValid(topGeo.Get())) {
                cache.topLineGeo = std::move(topGeo);
            }
        }
    }
}

void DrawSnowCapSpan(ID2D1DeviceContext* ctx, ID2D1Factory1* factory, ID2D1SolidColorBrush* br,
                     CachedSnowGeo& cache, float baseX, float baseY, int spanL, int spanR,
                     int rcLeft, const std::vector<float>& cols, bool isWindowLedge) {
    if (cols.empty() || spanR <= spanL) return;
    const int relSpanL = spanL - rcLeft;
    const int relSpanW = spanR - spanL;
    const int cachedRelL = cache.buildSpanL - cache.buildRcLeft;
    const int cachedRelW = cache.buildSpanR - cache.buildSpanL;
    const bool spanLayoutChanged = (relSpanL != cachedRelL) || (relSpanW != cachedRelW);
    if (cache.dirty || spanLayoutChanged || (!cache.geo && !cache.topLineGeo)) {
        BuildSmoothSnowGeometry(factory, cache, baseX, baseY, spanL, spanR, rcLeft, cols, isWindowLedge);
    }
    if (!cache.geo) return;

    const float dx = baseX - cache.buildBaseX;
    const float dy = baseY - cache.buildBaseY;
    const bool useShift = (std::abs(dx) > 0.05f || std::abs(dy) > 0.05f);
    D2D1_MATRIX_3X2_F oldTf{};
    if (useShift) {
        ctx->GetTransform(&oldTf);
        ctx->SetTransform(D2D1::Matrix3x2F::Translation(dx, dy) * oldTf);
    }

    // Subsurface-shaded depth gradient
    if (g_sim.gpu.snowBrush) {
        g_sim.gpu.snowBrush->SetStartPoint(D2D1::Point2F(0.0f, cache.buildBaseY - cache.buildPeakH));
        g_sim.gpu.snowBrush->SetEndPoint(D2D1::Point2F(0.0f, cache.buildBaseY + 1.0f));
        ctx->FillGeometry(cache.geo.Get(), g_sim.gpu.snowBrush.Get());
    } else {
        br->SetColor(D2D1::ColorF(0.92f, 0.94f, 0.97f, 0.94f));
        ctx->FillGeometry(cache.geo.Get(), br);
    }
    // Sunlit top snow crust highlight
    if (cache.topLineGeo) {
        br->SetColor(D2D1::ColorF(0.985f, 0.992f, 1.0f, 0.88f));
        ctx->DrawGeometry(cache.topLineGeo.Get(), br, 1.25f, g_sim.gpu.roundStroke.Get());
    }
    if (useShift) {
        ctx->SetTransform(oldTf);
    }

    // Tiny sparkling crystal glints across snowdrifts
    const int nCols = static_cast<int>(cols.size());
    const int c0 = std::clamp((spanL - rcLeft) / kColWidthPx, 0, nCols - 1);
    const int c1 = std::clamp((spanR - rcLeft) / kColWidthPx, 0, nCols - 1);
    for (int c = c0; c <= c1; c += 10) {
        if (cols[c] < 3.5f) continue;
        const float seed = fmodf(sinf(static_cast<float>(c) * 12.9898f + 31.7f) * 43758.5453f, 1.0f);
        if (std::fabs(seed) < 0.72f) continue;
        const float tw = std::pow(std::max(0.0f, sinf(g_sim.timeAcc * (0.9f + std::fabs(seed) * 1.8f) + std::fabs(seed) * 90.0f)), 18.0f);
        if (tw > 0.28f) {
            const float sx = static_cast<float>(c * kColWidthPx + kColWidthPx * 0.5f - (spanL - rcLeft)) + baseX + (spanL - rcLeft);
            const float sy = baseY - cols[c] * (0.35f + 0.45f * std::fabs(seed));
            br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, tw * 0.90f));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), 1.3f, 1.3f), br);
        }
    }
}

void EnsureTruckTextFormats() {
    if (!g_sim.gpu.dwFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(g_sim.gpu.dwFactory.GetAddressOf()));
    }
    if (g_sim.gpu.dwFactory && !g_sim.gpu.colaFmt) {
        g_sim.gpu.dwFactory->CreateTextFormat(L"Segoe Script", nullptr,
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STRETCH_NORMAL,
            13.5f, L"en-US", &g_sim.gpu.colaFmt);
        if (!g_sim.gpu.colaFmt) {
            g_sim.gpu.dwFactory->CreateTextFormat(L"Georgia", nullptr,
                DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STRETCH_NORMAL,
                13.5f, L"en-US", &g_sim.gpu.colaFmt);
        }
        if (g_sim.gpu.colaFmt) {
            g_sim.gpu.colaFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            g_sim.gpu.colaFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            g_sim.gpu.colaFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }
    if (g_sim.gpu.dwFactory && !g_sim.gpu.fortFmt) {
        g_sim.gpu.dwFactory->CreateTextFormat(L"Impact", nullptr,
            DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_CONDENSED,
            13.5f, L"en-US", &g_sim.gpu.fortFmt);
        if (!g_sim.gpu.fortFmt) {
            g_sim.gpu.dwFactory->CreateTextFormat(L"Segoe UI", nullptr,
                DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.0f, L"en-US", &g_sim.gpu.fortFmt);
        }
        if (g_sim.gpu.fortFmt) {
            g_sim.gpu.fortFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            g_sim.gpu.fortFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            g_sim.gpu.fortFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }
}

void DrawTruckWheel(ID2D1DeviceContext* ctx, ID2D1SolidColorBrush* br, float wx, float trayY,
                    float wheelR, bool chromeRim, D2D1_COLOR_F rimCol) {
    br->SetColor(D2D1::ColorF(0.09f, 0.10f, 0.13f, 0.98f));
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wx, trayY - wheelR + 1.0f), wheelR, wheelR), br);
    br->SetColor(chromeRim ? D2D1::ColorF(0.90f, 0.93f, 0.97f, 0.98f) : rimCol);
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wx, trayY - wheelR + 1.0f), wheelR * 0.48f, wheelR * 0.48f), br);
    br->SetColor(D2D1::ColorF(0.22f, 0.25f, 0.30f, 0.85f));
    const float spX = cosf(g_sim.plow.wheelAngle) * (wheelR * 0.68f);
    const float spY = sinf(g_sim.plow.wheelAngle) * (wheelR * 0.68f);
    ctx->DrawLine(D2D1::Point2F(wx - spX, trayY - wheelR + 1.0f - spY),
                  D2D1::Point2F(wx + spX, trayY - wheelR + 1.0f + spY), br, 1.3f);
}

void DrawSnowplow(ID2D1DeviceContext* ctx, ID2D1SolidColorBrush* br, float px, float trayY, int skin) {
    // Truck sits on trayY (wheels touching trayY), front blade around px+66..75
    const float wheelR = 6.5f;
    const float bodyBottom = trayY - wheelR * 0.9f;

    // Blade heap of collected snow in front (shared across all skins)
    if (g_sim.plow.heapAmount > 0.5f) {
        br->SetColor(D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.95f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 80.0f, trayY - g_sim.plow.heapAmount * 0.4f),
                                       11.0f, g_sim.plow.heapAmount * 0.65f + 2.0f), br);
    }

    if (skin == 1) {
        // ---- Skin 1: Classic Glowing Red Coca-Cola Christmas Semi-Truck ----
        EnsureTruckTextFormats();

        // Warm golden ground glow under truck
        br->SetColor(D2D1::ColorF(1.0f, 0.86f, 0.45f, 0.16f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px - 10.0f, trayY - 2.0f), 92.0f, 8.0f), br);

        // Fifth-wheel chassis bar
        br->SetColor(D2D1::ColorF(0.20f, 0.22f, 0.26f, 0.98f));
        ctx->FillRectangle(D2D1::RectF(px - 88.0f, bodyBottom - 4.0f, px + 60.0f, bodyBottom + 1.0f), br);

        // Long red holiday trailer
        const D2D1_RECT_F trailer = D2D1::RectF(px - 92.0f, bodyBottom - 36.0f, px + 14.0f, bodyBottom - 2.0f);
        br->SetColor(D2D1::ColorF(0.84f, 0.08f, 0.11f, 0.99f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(trailer, 3.0f, 3.0f), br);

        // Warm festive LED fairy-light border around trailer
        br->SetColor(D2D1::ColorF(1.0f, 0.92f, 0.64f, 0.85f));
        ctx->DrawRoundedRectangle(D2D1::RoundedRect(trailer, 3.0f, 3.0f), br, 1.4f);
        const float blinkShift = g_sim.timeAcc * 6.0f;
        for (float lx = trailer.left + 4.0f; lx <= trailer.right - 4.0f; lx += 8.0f) {
            const float tw = 0.55f + 0.45f * sinf(blinkShift + lx * 0.35f);
            br->SetColor(D2D1::ColorF(1.0f, 0.95f, 0.72f, tw));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lx, trailer.top + 1.0f), 1.4f, 1.4f), br);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lx, trailer.bottom - 1.0f), 1.4f, 1.4f), br);
        }

        // Crisp white cursive "Coca-Cola" script + sparkles on trailer
        if (g_sim.gpu.colaFmt) {
            br->SetColor(D2D1::ColorF(0.45f, 0.03f, 0.05f, 0.65f));
            ctx->DrawText(L"Coca-Cola", 9, g_sim.gpu.colaFmt.Get(),
                          D2D1::RectF(trailer.left + 3.0f, trailer.top + 4.0f, trailer.right - 1.0f, trailer.bottom - 2.0f), br);
            br->SetColor(D2D1::ColorF(1.0f, 0.99f, 0.98f, 0.99f));
            ctx->DrawText(L"Coca-Cola", 9, g_sim.gpu.colaFmt.Get(),
                          D2D1::RectF(trailer.left + 2.0f, trailer.top + 3.0f, trailer.right - 2.0f, trailer.bottom - 3.0f), br);
        }

        // Long-nose red tractor cab & sleeper
        br->SetColor(D2D1::ColorF(0.88f, 0.10f, 0.13f, 0.99f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 17.0f, bodyBottom - 31.0f, px + 44.0f, bodyBottom - 1.0f), 3.0f, 3.0f), br);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 41.0f, bodyBottom - 19.0f, px + 63.0f, bodyBottom - 1.0f), 2.5f, 2.5f), br);
        // Chrome vertical exhaust stack & cylindrical fuel tank & front grille
        br->SetColor(D2D1::ColorF(0.86f, 0.90f, 0.95f, 0.98f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 19.0f, bodyBottom - 41.0f, px + 22.5f, bodyBottom - 8.0f), 1.5f, 1.5f), br);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 25.0f, bodyBottom - 8.0f, px + 40.0f, bodyBottom - 1.0f), 3.0f, 3.0f), br);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 58.0f, bodyBottom - 18.0f, px + 64.0f, bodyBottom - 2.0f), 1.5f, 1.5f), br);
        // Cab windshield + roof visor lights
        br->SetColor(D2D1::ColorF(0.14f, 0.22f, 0.34f, 0.95f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 32.0f, bodyBottom - 27.0f, px + 43.0f, bodyBottom - 17.0f), 2.0f, 2.0f), br);
        br->SetColor(D2D1::ColorF(1.0f, 0.92f, 0.62f, 0.96f));
        ctx->DrawLine(D2D1::Point2F(px + 19.0f, bodyBottom - 31.0f), D2D1::Point2F(px + 44.0f, bodyBottom - 31.0f), br, 1.8f);
        ctx->DrawLine(D2D1::Point2F(px + 43.0f, bodyBottom - 19.0f), D2D1::Point2F(px + 62.0f, bodyBottom - 19.0f), br, 1.4f);

        // Bright white headlight cone
        br->SetColor(D2D1::ColorF(0.95f, 0.98f, 1.0f, 0.30f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 74.0f, bodyBottom - 8.0f), 18.0f, 6.0f), br);
        br->SetColor(D2D1::ColorF(1.0f, 1.0f, 0.96f, 0.98f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 64.0f, bodyBottom - 8.0f), 2.6f, 2.6f), br);

        // Chrome & red snowplow blade in front
        br->SetColor(D2D1::ColorF(0.84f, 0.88f, 0.94f, 0.98f));
        ctx->DrawLine(D2D1::Point2F(px + 62.0f, bodyBottom - 6.0f), D2D1::Point2F(px + 68.0f, trayY - 1.0f), br, 2.5f);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 67.0f, trayY - 15.0f, px + 74.5f, trayY), 2.5f, 2.5f), br);
        br->SetColor(D2D1::ColorF(0.88f, 0.10f, 0.13f, 0.98f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 67.0f, trayY - 16.0f, px + 74.5f, trayY - 12.0f), 1.5f, 1.5f), br);

        for (float wx : {px - 76.0f, px - 61.0f, px + 26.0f, px + 52.0f}) {
            DrawTruckWheel(ctx, br, wx, trayY, 6.4f, true, {});
        }
        return;
    }

    if (skin == 2) {
        // ---- Skin 2: Fortnite Winterfest Armored Snow Truck (bold "FORTNITE") ----
        EnsureTruckTextFormats();

        // Cyan Slurp underglow
        br->SetColor(D2D1::ColorF(0.18f, 0.88f, 1.0f, 0.20f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px - 2.0f, trayY - 2.0f), 82.0f, 7.0f), br);

        // Tactical cargo body (Battle Bus royal blue + violet stripe)
        const D2D1_RECT_F body = D2D1::RectF(px - 74.0f, bodyBottom - 34.0f, px + 22.0f, bodyBottom);
        br->SetColor(D2D1::ColorF(0.11f, 0.26f, 0.62f, 0.99f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(body, 3.5f, 3.5f), br);
        // Purple accent stripe + glowing Slurp-cyan trim
        br->SetColor(D2D1::ColorF(0.38f, 0.20f, 0.72f, 0.95f));
        ctx->FillRectangle(D2D1::RectF(body.left + 2.0f, body.bottom - 9.0f, body.right - 2.0f, body.bottom - 3.0f), br);
        br->SetColor(D2D1::ColorF(0.18f, 0.90f, 1.0f, 0.94f));
        ctx->DrawRoundedRectangle(D2D1::RoundedRect(body, 3.5f, 3.5f), br, 1.5f);

        // Bold uppercase "FORTNITE" on body
        if (g_sim.gpu.fortFmt) {
            br->SetColor(D2D1::ColorF(0.05f, 0.12f, 0.30f, 0.85f));
            ctx->DrawText(L"FORTNITE", 8, g_sim.gpu.fortFmt.Get(),
                          D2D1::RectF(body.left + 3.0f, body.top + 3.0f, body.right - 1.0f, body.bottom - 7.0f), br);
            br->SetColor(D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.99f));
            ctx->DrawText(L"FORTNITE", 8, g_sim.gpu.fortFmt.Get(),
                          D2D1::RectF(body.left + 2.0f, body.top + 2.0f, body.right - 2.0f, body.bottom - 8.0f), br);
        }

        // Armored cab (deep battle blue + neon visor + Slurp balloon canister accent)
        br->SetColor(D2D1::ColorF(0.15f, 0.34f, 0.74f, 0.99f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 22.0f, bodyBottom - 27.0f, px + 62.0f, bodyBottom), 4.0f, 4.0f), br);
        br->SetColor(D2D1::ColorF(0.18f, 0.90f, 1.0f, 0.92f));
        ctx->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 22.0f, bodyBottom - 27.0f, px + 62.0f, bodyBottom), 4.0f, 4.0f), br, 1.3f);

        // Windshield (glowing icy cyan)
        br->SetColor(D2D1::ColorF(0.10f, 0.20f, 0.36f, 0.96f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 39.0f, bodyBottom - 22.5f, px + 57.5f, bodyBottom - 12.0f), 2.5f, 2.5f), br);

        // Roof Slurp / Battle light bar
        const float pulse = 0.65f + 0.35f * sinf(g_sim.timeAcc * 7.0f);
        br->SetColor(D2D1::ColorF(0.18f, 0.92f, 1.0f, 0.38f * pulse));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 42.0f, bodyBottom - 30.0f), 13.0f, 8.0f), br);
        br->SetColor(D2D1::ColorF(0.32f, 0.96f, 1.0f, 1.0f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 35.0f, bodyBottom - 31.5f, px + 49.0f, bodyBottom - 27.0f), 2.0f, 2.0f), br);

        // Cyan headlight beam
        br->SetColor(D2D1::ColorF(0.40f, 0.95f, 1.0f, 0.30f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 74.0f, bodyBottom - 7.5f), 17.0f, 5.5f), br);
        br->SetColor(D2D1::ColorF(0.85f, 0.99f, 1.0f, 0.98f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 62.0f, bodyBottom - 7.5f), 2.6f, 2.6f), br);

        // Heavy Slurp-trimmed plow blade
        br->SetColor(D2D1::ColorF(0.24f, 0.32f, 0.48f, 0.98f));
        ctx->DrawLine(D2D1::Point2F(px + 60.0f, bodyBottom - 6.0f), D2D1::Point2F(px + 68.0f, trayY - 1.0f), br, 2.6f);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 66.5f, trayY - 15.5f, px + 74.5f, trayY), 2.5f, 2.5f), br);
        br->SetColor(D2D1::ColorF(0.18f, 0.92f, 1.0f, 0.98f));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 66.5f, trayY - 16.5f, px + 74.5f, trayY - 12.0f), 1.5f, 1.5f), br);

        for (float wx : {px - 56.0f, px - 24.0f, px + 50.0f}) {
            DrawTruckWheel(ctx, br, wx, trayY, 6.7f, false, D2D1::ColorF(0.20f, 0.88f, 1.0f, 0.95f));
        }
        return;
    }

    // ---- Skin 0: Default Amber Snowplow Truck ----
    // Back cargo bed (festive orange-amber)
    br->SetColor(D2D1::ColorF(0.96f, 0.58f, 0.12f, 0.98f));
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(px + 6.0f, bodyBottom - 18.0f, px + 36.0f, bodyBottom), 3.0f, 3.0f), br);

    // Snow salt/snow pile inside truck bed
    br->SetColor(D2D1::ColorF(0.94f, 0.98f, 1.0f, 0.92f));
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(px + 8.0f, bodyBottom - 22.0f, px + 34.0f, bodyBottom - 16.0f), 3.0f, 3.0f), br);

    // Cab (yellow-amber)
    br->SetColor(D2D1::ColorF(1.0f, 0.72f, 0.16f, 0.98f));
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(px + 35.0f, bodyBottom - 25.0f, px + 60.0f, bodyBottom), 4.0f, 4.0f), br);

    // Windshield
    br->SetColor(D2D1::ColorF(0.18f, 0.28f, 0.42f, 0.95f));
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(px + 42.0f, bodyBottom - 21.5f, px + 56.5f, bodyBottom - 11.5f), 2.5f, 2.5f), br);

    // Roof Beacon flashing amber / cyan
    const bool flash = (static_cast<int>(g_sim.timeAcc * 6.0f) % 2) == 0;
    br->SetColor(flash ? D2D1::ColorF(1.0f, 0.48f, 0.08f, 0.35f) : D2D1::ColorF(0.25f, 0.85f, 1.0f, 0.30f));
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 47.0f, bodyBottom - 28.0f), 11.0f, 8.0f), br);
    br->SetColor(flash ? D2D1::ColorF(1.0f, 0.65f, 0.12f, 1.0f) : D2D1::ColorF(0.35f, 0.92f, 1.0f, 1.0f));
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 47.0f, bodyBottom - 28.0f), 3.4f, 3.0f), br);

    // Headlight beam
    br->SetColor(D2D1::ColorF(1.0f, 0.96f, 0.72f, 0.26f));
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 72.0f, bodyBottom - 7.5f), 16.0f, 5.0f), br);
    br->SetColor(D2D1::ColorF(1.0f, 0.97f, 0.82f, 0.98f));
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 60.0f, bodyBottom - 7.5f), 2.5f, 2.5f), br);

    // Front steel plow blade
    br->SetColor(D2D1::ColorF(0.76f, 0.82f, 0.90f, 0.98f));
    ctx->DrawLine(D2D1::Point2F(px + 58.0f, bodyBottom - 6.0f),
                  D2D1::Point2F(px + 67.0f, trayY - 1.0f), br, 2.6f);
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(px + 66.0f, trayY - 15.0f, px + 73.5f, trayY), 2.5f, 2.5f), br);
    br->SetColor(D2D1::ColorF(0.95f, 0.60f, 0.14f, 0.98f));
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(px + 66.0f, trayY - 16.0f, px + 73.5f, trayY - 12.0f), 1.5f, 1.5f), br);

    for (float wx : {px + 18.0f, px + 49.0f}) {
        DrawTruckWheel(ctx, br, wx, trayY, wheelR, false, D2D1::ColorF(0.78f, 0.82f, 0.88f, 0.95f));
    }
}

void DrawGarland(ID2D1DeviceContext* ctx, ID2D1Factory1* factory, ID2D1SolidColorBrush* br,
                 const FestiveConfig& cfg, float w) {
    if (cfg.garlandMode <= 0) return;
    const float bri = (cfg.garlandBrightness == 0) ? 0.62f : (cfg.garlandBrightness == 2 ? 1.28f : 1.0f);
    const float speed = std::clamp(cfg.snowSpeedPct, 15, 200) / 100.0f;
    const float t = g_sim.timeAcc * (0.65f + speed * 0.45f);

    // Cached wire geometry: 1 DrawGeometry call instead of 192 per-frame DrawLine calls
    const float swagW = 112.0f;
    const int intW = static_cast<int>(w);
    if (!g_sim.garlandWireGeo || g_sim.garlandWireW != intW) {
        g_sim.garlandWireGeo.Reset();
        g_sim.garlandWireW = intW;
        if (factory && intW > 0) {
            ComPtr<ID2D1PathGeometry> geo;
            if (SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(geo->Open(&sink)) && sink) {
                    sink->BeginFigure(D2D1::Point2F(0.0f, 3.0f), D2D1_FIGURE_BEGIN_HOLLOW);
                    for (float sx = 12.0f; sx < w + 12.0f; sx += 12.0f) {
                        float x = std::min(w, sx);
                        float ph = fmodf(x, swagW) / swagW;
                        sink->AddLine(D2D1::Point2F(x, 3.0f + 13.0f * sinf(ph * 3.14159f)));
                    }
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) g_sim.garlandWireGeo = std::move(geo);
                }
            }
        }
    }
    if (g_sim.garlandWireGeo) {
        br->SetColor(D2D1::ColorF(0.09f, 0.10f, 0.13f, 0.72f));
        ctx->DrawGeometry(g_sim.garlandWireGeo.Get(), br, 1.8f);
    }

    // Bulbs along the wire
    const float step = 42.0f;
    int idx = 0;
    for (float bx = 18.0f; bx < w - 10.0f; bx += step, ++idx) {
        float ph = fmodf(bx, swagW) / swagW;
        float wireY = 3.0f + 13.0f * sinf(ph * 3.14159f);
        float bulbY = wireY + 7.0f;

        D2D1_COLOR_F col{};
        float glow = 1.0f;
        switch (cfg.garlandMode) {
        case 1: { // Тёплая классика
            glow = 0.65f + 0.35f * sinf(t * 2.1f + idx * 1.15f);
            col = D2D1::ColorF(1.0f, 0.78f, 0.34f, 1.0f);
            break;
        }
        case 2: { // Разноцветная волна
            float hue = fmodf(idx * 28.0f + t * 55.0f, 360.0f);
            glow = 0.85f + 0.15f * sinf(t * 3.0f + idx * 0.7f);
            col = HsvToColor(hue, 0.86f, 1.0f, 1.0f);
            break;
        }
        case 3: { // Мерцание звёзд
            static const D2D1_COLOR_F pal[4] = {
                D2D1::ColorF(1.0f, 0.82f, 0.36f, 1.0f),
                D2D1::ColorF(0.40f, 0.84f, 1.0f, 1.0f),
                D2D1::ColorF(1.0f, 0.36f, 0.44f, 1.0f),
                D2D1::ColorF(0.36f, 0.94f, 0.62f, 1.0f),
            };
            col = pal[idx & 3];
            glow = 0.25f + 0.75f * powf(0.5f + 0.5f * sinf(t * (2.4f + (idx % 5) * 0.45f) + idx * 2.3f), 2.5f);
            break;
        }
        case 4: { // Северное сияние
            float hue = 165.0f + 75.0f * (0.5f + 0.5f * sinf(t * 0.75f + idx * 0.38f));
            glow = 0.65f + 0.35f * sinf(t * 1.8f + idx * 0.6f);
            col = HsvToColor(hue, 0.78f, 1.0f, 1.0f);
            break;
        }
        case 5: { // Огоньки бегут
            int head = static_cast<int>(t * 6.0f) % 4;
            glow = ((idx % 4) == head) ? 1.12f : 0.28f;
            float hue = fmodf(idx * 45.0f, 360.0f);
            col = HsvToColor(hue, 0.88f, 1.0f, 1.0f);
            break;
        }
        default: { // Спокойное свечение
            static const D2D1_COLOR_F cozy[3] = {
                D2D1::ColorF(1.0f, 0.80f, 0.40f, 1.0f),
                D2D1::ColorF(1.0f, 0.64f, 0.32f, 1.0f),
                D2D1::ColorF(0.98f, 0.88f, 0.66f, 1.0f),
            };
            col = cozy[idx % 3];
            glow = 0.88f;
            break;
        }
        }

        const float a = std::clamp(glow * bri, 0.08f, 1.0f);

        // Socket
        br->SetColor(D2D1::ColorF(0.14f, 0.16f, 0.20f, 0.90f));
        ctx->FillRectangle(D2D1::RectF(bx - 2.4f, wireY - 0.5f, bx + 2.4f, wireY + 3.5f), br);

        // Soft halo rings (pure GPU concentric ellipses -> smooth glow without shader overhead)
        br->SetColor(D2D1::ColorF(col.r, col.g, col.b, a * 0.14f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, bulbY + 1.0f), 16.0f * bri, 16.0f * bri), br);
        br->SetColor(D2D1::ColorF(col.r, col.g, col.b, a * 0.28f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, bulbY + 1.0f), 8.5f * bri, 8.5f * bri), br);

        // Bulb glass + bright filament highlight
        br->SetColor(D2D1::ColorF(col.r, col.g, col.b, std::clamp(a * 0.95f, 0.25f, 1.0f)));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, bulbY + 1.0f), 3.6f, 4.8f), br);
        br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, std::clamp(a * 0.82f, 0.15f, 0.95f)));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx - 0.6f, bulbY - 0.4f), 1.4f, 1.8f), br);
    }
}

void InvalidateCachedOverlayGeos() {
    g_sim.garlandWireGeo.Reset();
    g_sim.garlandWireW = 0;
    g_sim.desktopMaskGeo.Reset();
    g_sim.maskLayer.Reset();
    g_sim.maskDirty = true;
    g_sim.trayGeo.geo.Reset();
    g_sim.trayGeo.dirty = true;
    for (auto& kv : g_sim.winSnow) {
        kv.second.cachedGeos.clear();
        kv.second.geoDirty = true;
    }
}

void RebuildDesktopMaskGeo(ID2D1Factory* factory) {
    if (!g_sim.maskDirty) return;
    g_sim.maskDirty = false;
    g_sim.desktopMaskGeo.Reset();
    if (!factory || g_sim.appWindowRects.empty()) return;

    ComPtr<ID2D1RectangleGeometry> scrGeo;
    if (FAILED(factory->CreateRectangleGeometry(
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(g_sim.scrW), static_cast<float>(g_sim.scrH)),
            &scrGeo)) || !scrGeo) {
        return;
    }

    // Build combined occlusion geometry once when windows open/move, then subtract from screen rect.
    std::vector<ComPtr<ID2D1RectangleGeometry>> occGeos;
    occGeos.reserve(g_sim.appWindowRects.size());
    for (const auto& rc : g_sim.appWindowRects) {
        D2D1_RECT_F rf = D2D1::RectF(
            static_cast<float>(rc.left - g_sim.monRc.left),
            static_cast<float>(rc.top - g_sim.monRc.top),
            static_cast<float>(rc.right - g_sim.monRc.left),
            static_cast<float>(rc.bottom - g_sim.monRc.top));
        if (rf.right <= rf.left || rf.bottom <= rf.top) continue;
        ComPtr<ID2D1RectangleGeometry> rGeo;
        if (SUCCEEDED(factory->CreateRectangleGeometry(rf, &rGeo)) && rGeo) {
            occGeos.push_back(rGeo);
        }
    }
    if (occGeos.empty()) return;

    std::vector<ID2D1Geometry*> rawOcc;
    rawOcc.reserve(occGeos.size());
    for (auto& g : occGeos) rawOcc.push_back(g.Get());
    ComPtr<ID2D1GeometryGroup> occGroup;
    if (FAILED(factory->CreateGeometryGroup(D2D1_FILL_MODE_WINDING, rawOcc.data(),
                                            static_cast<UINT32>(rawOcc.size()), &occGroup)) || !occGroup) {
        return;
    }

    ComPtr<ID2D1PathGeometry> outGeo;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(factory->CreatePathGeometry(&outGeo)) && outGeo && SUCCEEDED(outGeo->Open(&sink)) && sink) {
        if (SUCCEEDED(scrGeo->CombineWithGeometry(occGroup.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, 0.5f, sink.Get()))) {
            if (SUCCEEDED(sink->Close())) {
                g_sim.desktopMaskGeo = outGeo;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Christmas Tree & Snowmen: Procedural GPU Sprites, Physics & Rendering
// ---------------------------------------------------------------------------
constexpr float kTreeTrunkH = 168.0f;

float TreeReachAtY(float y) {
    const float u = std::clamp(1.0f - (y - 14.0f) / 134.0f, 0.0f, 1.0f);
    return 10.0f + 62.0f * std::pow(u, 1.1f);
}

void EnsureTreeSprites(ID2D1DeviceContext* ctx) {
    if (!ctx || g_sim.gpu.boughBmps[0]) return;
    constexpr int kW = 256;
    constexpr int kH = 128;

    auto detRand = [](uint32_t& s) -> float {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        return static_cast<float>(s & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
    };

    for (int v = 0; v < 3; ++v) {
        ComPtr<ID2D1BitmapRenderTarget> brt;
        if (FAILED(ctx->CreateCompatibleRenderTarget(
                D2D1::SizeF(static_cast<float>(kW), static_cast<float>(kH)),
                D2D1::SizeU(kW, kH),
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &brt)) || !brt) {
            continue;
        }
        ComPtr<ID2D1SolidColorBrush> br;
        brt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);
        if (!br) continue;

        uint32_t rng = 0x4E58B001u + static_cast<uint32_t>(v) * 0x9E3779B9u;
        const float rShift = -static_cast<float>(v) * 0.022f;
        const float bShift =  static_cast<float>(v) * 0.022f;
        const float cy = kH * 0.5f;

        brt->BeginDraw();
        brt->Clear(D2D1::ColorF(0, 0, 0, 0));
        brt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        // Woody stem spine from root (left) to tip (right)
        br->SetColor(D2D1::ColorF(0.16f, 0.11f, 0.07f, 0.92f));
        brt->DrawLine(D2D1::Point2F(2.0f, cy), D2D1::Point2F(kW - 14.0f, cy), br.Get(), 3.2f, g_sim.gpu.roundStroke.Get());

        // 3 needle shading layers over 13 pairs of angled secondary fir shoots
        for (int pass = 0; pass < 3; ++pass) {
            const float strokeW = (pass == 0) ? 2.8f : (pass == 1 ? 2.0f : 1.55f);
            for (int pair = 0; pair < 14; ++pair) {
                const float s = (static_cast<float>(pair) + 0.35f) / 14.0f;
                const float rise = std::clamp(s / 0.25f, 0.0f, 1.0f);
                const float env = 0.25f + 0.75f * rise * rise * (3.0f - 2.0f * rise) * std::pow(1.0f - s, 0.68f);
                const float sx = 8.0f + s * (kW - 22.0f);
                const float shootLen = (kH * 0.44f) * env * (0.85f + 0.25f * detRand(rng));

                for (int side = -1; side <= 1; side += 2) {
                    const float ang = static_cast<float>(side) * (0.58f + 0.24f * (1.0f - s) + (detRand(rng) - 0.5f) * 0.12f);
                    const float ex = sx + std::cos(ang) * shootLen * 0.72f;
                    const float ey = cy + std::sin(ang) * shootLen;

                    if (pass == 0) {
                        br->SetColor(D2D1::ColorF(
                            std::clamp(0.03f + rShift + 0.02f * detRand(rng), 0.01f, 0.2f),
                            std::clamp(0.09f + 0.07f * detRand(rng), 0.05f, 0.25f),
                            std::clamp(0.06f + bShift + 0.03f * detRand(rng), 0.03f, 0.2f), 0.94f));
                        brt->DrawLine(D2D1::Point2F(sx, cy), D2D1::Point2F(ex, ey), br.Get(), 2.2f, g_sim.gpu.roundStroke.Get());
                    }

                    const int needles = (pass == 2) ? 7 : 9;
                    for (int n = 0; n < needles; ++n) {
                        const float u = static_cast<float>(n) / static_cast<float>(needles);
                        const float nx0 = sx + (ex - sx) * u;
                        const float ny0 = cy + (ey - cy) * u;
                        const float nAng = ang + (n % 2 == 0 ? 0.36f : -0.36f) + (detRand(rng) - 0.5f) * 0.18f;
                        const float nLen = (7.5f + 7.5f * env) * (pass == 0 ? 1.1f : (pass == 1 ? 0.95f : 0.82f));
                        const float nx1 = nx0 + std::cos(nAng) * nLen;
                        const float ny1 = ny0 + std::sin(nAng) * nLen;

                        float cr = 0.04f, cg = 0.13f, cb = 0.07f;
                        if (pass == 0) {
                            cr = 0.03f + 0.025f * detRand(rng);
                            cg = 0.08f + 0.08f * detRand(rng);
                            cb = 0.06f + 0.03f * detRand(rng);
                        } else if (pass == 1) {
                            const bool under = (side > 0);
                            cr = (under ? 0.10f : 0.07f) + 0.06f * detRand(rng);
                            cg = (under ? 0.22f : 0.26f) + 0.09f * detRand(rng);
                            cb = (under ? 0.22f : 0.14f) + 0.06f * detRand(rng);
                        } else {
                            const bool freshTip = (s > 0.68f || u > 0.68f);
                            cr = (freshTip ? 0.22f : 0.11f) + 0.08f * detRand(rng);
                            cg = (freshTip ? 0.44f : 0.31f) + 0.10f * detRand(rng);
                            cb = (freshTip ? 0.18f : 0.15f) + 0.05f * detRand(rng);
                        }
                        br->SetColor(D2D1::ColorF(
                            std::clamp(cr + rShift, 0.01f, 0.65f),
                            std::clamp(cg, 0.03f, 0.72f),
                            std::clamp(cb + bShift, 0.02f, 0.60f), 0.92f));
                        brt->DrawLine(D2D1::Point2F(nx0, ny0), D2D1::Point2F(nx1, ny1), br.Get(), strokeW, g_sim.gpu.roundStroke.Get());
                    }
                }
            }
        }
        if (SUCCEEDED(brt->EndDraw())) {
            brt->GetBitmap(&g_sim.gpu.boughBmps[v]);
        }
    }
}

void EnsureSnowmanSprites(ID2D1DeviceContext* ctx) {
    if (!ctx || g_sim.gpu.snowmanBodyBmp) return;
    auto detRand = [](uint32_t& s) -> float {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        return static_cast<float>(s & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
    };

    // 1. Snowman Body Bitmap (256 x 256, foot at (128, 240), 1.0h = 220px)
    {
        constexpr int kSz = 256;
        constexpr float kH = 220.0f;
        constexpr float kCx = 128.0f;
        constexpr float kFootY = 240.0f;
        auto toX = [&](float nx) { return kCx + nx * kH; };
        auto toY = [&](float ny) { return kFootY - ny * kH; };

        ComPtr<ID2D1BitmapRenderTarget> brt;
        if (SUCCEEDED(ctx->CreateCompatibleRenderTarget(
                D2D1::SizeF(static_cast<float>(kSz), static_cast<float>(kSz)),
                D2D1::SizeU(kSz, kSz),
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &brt)) && brt) {
            ComPtr<ID2D1SolidColorBrush> br;
            brt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);

            brt->BeginDraw();
            brt->Clear(D2D1::ColorF(0, 0, 0, 0));
            brt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            // Left forked twig arm behind torso
            if (br) {
                br->SetColor(D2D1::ColorF(0.33f, 0.21f, 0.12f, 1.0f));
                brt->DrawLine(D2D1::Point2F(toX(-0.12f), toY(0.475f)), D2D1::Point2F(toX(-0.37f), toY(0.595f)),
                              br.Get(), 0.014f * kH, g_sim.gpu.roundStroke.Get());
                brt->DrawLine(D2D1::Point2F(toX(-0.30f), toY(0.56f)), D2D1::Point2F(toX(-0.36f), toY(0.64f)),
                              br.Get(), 0.009f * kH, g_sim.gpu.roundStroke.Get());
                brt->DrawLine(D2D1::Point2F(toX(-0.33f), toY(0.575f)), D2D1::Point2F(toX(-0.42f), toY(0.58f)),
                              br.Get(), 0.008f * kH, g_sim.gpu.roundStroke.Get());
            }

            // 3 shaded snowballs (bottom, middle, head)
            struct BallDef { float cy, r; };
            static constexpr BallDef kBalls[3] = { {0.190f, 0.210f}, {0.448f, 0.155f}, {0.660f, 0.115f} };
            uint32_t rng = 0x5110A911u;
            for (int b = 0; b < 3; ++b) {
                const float bx = kCx;
                const float by = toY(kBalls[b].cy);
                const float rr = kBalls[b].r * kH;
                D2D1_GRADIENT_STOP stops[4] = {
                    {0.0f,  D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)},
                    {0.42f, D2D1::ColorF(0.95f, 0.96f, 0.99f, 1.0f)},
                    {0.78f, D2D1::ColorF(0.80f, 0.85f, 0.94f, 1.0f)},
                    {1.0f,  D2D1::ColorF(0.62f, 0.69f, 0.83f, 1.0f)},
                };
                ComPtr<ID2D1GradientStopCollection> gsc;
                ComPtr<ID2D1RadialGradientBrush> rbr;
                if (SUCCEEDED(brt->CreateGradientStopCollection(stops, 4, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &gsc)) && gsc) {
                    D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES props = D2D1::RadialGradientBrushProperties(
                        D2D1::Point2F(bx - 0.28f * rr, by - 0.30f * rr),
                        D2D1::Point2F(-0.18f * rr, -0.22f * rr), rr * 1.15f, rr * 1.15f);
                    brt->CreateRadialGradientBrush(props, gsc.Get(), &rbr);
                }
                if (rbr) brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), rr, rr), rbr.Get());

                // Subtle snow crumb speckles inside ball
                if (br) {
                    for (int k = 0; k < 28; ++k) {
                        const float ang = detRand(rng) * 6.28318f;
                        const float d = std::sqrt(detRand(rng)) * rr * 0.88f;
                        const float px = bx + std::cos(ang) * d;
                        const float py = by + std::sin(ang) * d;
                        const bool lit = (d < rr * 0.45f) || (detRand(rng) > 0.5f);
                        br->SetColor(lit ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f)
                                         : D2D1::ColorF(0.56f, 0.64f, 0.78f, 0.18f));
                        brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 1.4f, 1.1f), br.Get());
                    }
                    // Contact shadow cast onto ball below
                    if (b < 2) {
                        const float sy = toY(kBalls[b].cy + kBalls[b].r * 0.88f);
                        br->SetColor(D2D1::ColorF(0.48f, 0.56f, 0.72f, 0.26f));
                        brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, sy), rr * 0.52f, rr * 0.16f), br.Get());
                    }
                    br->SetColor(D2D1::ColorF(0.88f, 0.92f, 0.98f, 0.55f));
                    brt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), rr, rr), br.Get(), 0.04f * kBalls[b].r * kH);
                }
            }

            if (br) {
                // Knit red & cream scarf at neck
                const float neckY = 0.448f + 0.155f * 0.86f;
                // Hanging tail on left
                ComPtr<ID2D1Factory> f;
                brt->GetFactory(&f);
                if (f) {
                    ComPtr<ID2D1PathGeometry> tail;
                    ComPtr<ID2D1GeometrySink> sk;
                    if (SUCCEEDED(f->CreatePathGeometry(&tail)) && tail && SUCCEEDED(tail->Open(&sk)) && sk) {
                        sk->BeginFigure(D2D1::Point2F(toX(-0.06f), toY(neckY)), D2D1_FIGURE_BEGIN_FILLED);
                        sk->AddLine(D2D1::Point2F(toX(-0.10f), toY(neckY - 0.13f)));
                        sk->AddLine(D2D1::Point2F(toX(-0.05f), toY(neckY - 0.14f)));
                        sk->AddLine(D2D1::Point2F(toX(-0.02f), toY(neckY - 0.01f)));
                        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                        if (SUCCEEDED(sk->Close())) {
                            br->SetColor(D2D1::ColorF(0.55f, 0.06f, 0.09f, 1.0f));
                            brt->FillGeometry(tail.Get(), br.Get());
                        }
                    }
                    br->SetColor(D2D1::ColorF(0.96f, 0.94f, 0.90f, 0.92f));
                    brt->DrawLine(D2D1::Point2F(toX(-0.088f), toY(neckY - 0.075f)),
                                  D2D1::Point2F(toX(-0.038f), toY(neckY - 0.080f)), br.Get(), 2.8f);
                    brt->DrawLine(D2D1::Point2F(toX(-0.095f), toY(neckY - 0.112f)),
                                  D2D1::Point2F(toX(-0.046f), toY(neckY - 0.118f)), br.Get(), 2.8f);
                }
                D2D1_ROUNDED_RECT neckBand = D2D1::RoundedRect(
                    D2D1::RectF(toX(-0.122f), toY(neckY + 0.026f), toX(0.122f), toY(neckY - 0.022f)),
                    0.022f * kH, 0.022f * kH);
                br->SetColor(D2D1::ColorF(0.78f, 0.10f, 0.12f, 1.0f));
                brt->FillRoundedRectangle(neckBand, br.Get());
                br->SetColor(D2D1::ColorF(0.96f, 0.94f, 0.90f, 0.92f));
                for (int s = 0; s < 4; ++s) {
                    const float sx = toX(-0.072f + s * 0.048f);
                    brt->DrawLine(D2D1::Point2F(sx, toY(neckY + 0.022f)), D2D1::Point2F(sx, toY(neckY - 0.018f)), br.Get(), 2.6f);
                }

                // 3 charcoal buttons on middle ball
                for (int k = 0; k < 3; ++k) {
                    const float bx = toX(0.004f * k);
                    const float by = toY(0.448f + 0.07f - k * 0.058f);
                    const float rBtn = 0.016f * kH;
                    br->SetColor(D2D1::ColorF(0.07f, 0.07f, 0.08f, 1.0f));
                    brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), rBtn, rBtn), br.Get());
                    br->SetColor(D2D1::ColorF(0.60f, 0.62f, 0.70f, 0.55f));
                    brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx - rBtn * 0.35f, by - rBtn * 0.35f), rBtn * 0.32f, rBtn * 0.32f), br.Get());
                }

                // Eyes & 5-coal smile
                br->SetColor(D2D1::ColorF(0.06f, 0.06f, 0.08f, 1.0f));
                const float eyeR = 0.014f * kH;
                brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(toX(-0.036f), toY(0.660f + 0.030f)), eyeR, eyeR), br.Get());
                brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(toX( 0.042f), toY(0.660f + 0.032f)), eyeR, eyeR), br.Get());
                for (int k = 0; k < 5; ++k) {
                    const float ang = 3.14159265f * (1.25f + 0.125f * k);
                    const float sx = toX(std::cos(ang) * 0.056f);
                    const float sy = toY(0.660f - 0.008f + std::sin(ang) * 0.042f);
                    brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), 0.008f * kH, 0.008f * kH), br.Get());
                }

                // Carrot nose pointing +X
                ComPtr<ID2D1Factory> f2;
                brt->GetFactory(&f2);
                if (f2) {
                    ComPtr<ID2D1PathGeometry> nose;
                    ComPtr<ID2D1GeometrySink> sk;
                    if (SUCCEEDED(f2->CreatePathGeometry(&nose)) && nose && SUCCEEDED(nose->Open(&sk)) && sk) {
                        sk->BeginFigure(D2D1::Point2F(toX(0.006f), toY(0.660f + 0.022f)), D2D1_FIGURE_BEGIN_FILLED);
                        sk->AddLine(D2D1::Point2F(toX(0.118f), toY(0.660f - 0.020f)));
                        sk->AddLine(D2D1::Point2F(toX(0.006f), toY(0.660f - 0.012f)));
                        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                        if (SUCCEEDED(sk->Close())) {
                            D2D1_GRADIENT_STOP nstops[3] = {
                                {0.0f, D2D1::ColorF(1.0f, 0.62f, 0.22f, 1.0f)},
                                {0.5f, D2D1::ColorF(0.93f, 0.42f, 0.08f, 1.0f)},
                                {1.0f, D2D1::ColorF(0.70f, 0.27f, 0.05f, 1.0f)},
                            };
                            ComPtr<ID2D1GradientStopCollection> ngsc;
                            ComPtr<ID2D1LinearGradientBrush> nbr;
                            if (SUCCEEDED(brt->CreateGradientStopCollection(nstops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &ngsc)) && ngsc) {
                                brt->CreateLinearGradientBrush(
                                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, toY(0.682f)), D2D1::Point2F(0, toY(0.640f))),
                                    ngsc.Get(), &nbr);
                            }
                            if (nbr) brt->FillGeometry(nose.Get(), nbr.Get());
                        }
                    }
                }
            }
            if (SUCCEEDED(brt->EndDraw())) brt->GetBitmap(&g_sim.gpu.snowmanBodyBmp);
        }
    }

    // 2. Articulated Right Throwing Arm (96 x 64, shoulder pivot at (10, 32))
    {
        ComPtr<ID2D1BitmapRenderTarget> brt;
        if (SUCCEEDED(ctx->CreateCompatibleRenderTarget(
                D2D1::SizeF(96.0f, 64.0f), D2D1::SizeU(96, 64),
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &brt)) && brt) {
            ComPtr<ID2D1SolidColorBrush> br;
            brt->CreateSolidColorBrush(D2D1::ColorF(0.33f, 0.21f, 0.12f, 1.0f), &br);
            brt->BeginDraw();
            brt->Clear(D2D1::ColorF(0, 0, 0, 0));
            brt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            if (br) {
                brt->DrawLine(D2D1::Point2F(10.0f, 32.0f), D2D1::Point2F(74.0f, 16.0f), br.Get(), 3.2f, g_sim.gpu.roundStroke.Get());
                brt->DrawLine(D2D1::Point2F(58.0f, 20.0f), D2D1::Point2F(72.0f, 6.0f), br.Get(), 2.1f, g_sim.gpu.roundStroke.Get());
                brt->DrawLine(D2D1::Point2F(63.0f, 19.0f), D2D1::Point2F(82.0f, 20.0f), br.Get(), 1.8f, g_sim.gpu.roundStroke.Get());
            }
            if (SUCCEEDED(brt->EndDraw())) brt->GetBitmap(&g_sim.gpu.snowmanArmBmp);
        }
    }

    // 3. Santa Hat (96 x 96, brim center at (48, 76))
    {
        ComPtr<ID2D1BitmapRenderTarget> brt;
        if (SUCCEEDED(ctx->CreateCompatibleRenderTarget(
                D2D1::SizeF(96.0f, 96.0f), D2D1::SizeU(96, 96),
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &brt)) && brt) {
            ComPtr<ID2D1SolidColorBrush> br;
            brt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);
            brt->BeginDraw();
            brt->Clear(D2D1::ColorF(0, 0, 0, 0));
            brt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            ComPtr<ID2D1Factory> f;
            brt->GetFactory(&f);
            if (f && br) {
                ComPtr<ID2D1PathGeometry> cone;
                ComPtr<ID2D1GeometrySink> sk;
                if (SUCCEEDED(f->CreatePathGeometry(&cone)) && cone && SUCCEEDED(cone->Open(&sk)) && sk) {
                    sk->BeginFigure(D2D1::Point2F(22.0f, 74.0f), D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(30.0f, 24.0f), D2D1::Point2F(16.0f, 28.0f)));
                    sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(54.0f, 22.0f), D2D1::Point2F(74.0f, 74.0f)));
                    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sk->Close())) {
                        D2D1_GRADIENT_STOP hstops[3] = {
                            {0.0f, D2D1::ColorF(0.90f, 0.18f, 0.18f, 1.0f)},
                            {0.55f, D2D1::ColorF(0.72f, 0.08f, 0.10f, 1.0f)},
                            {1.0f, D2D1::ColorF(0.48f, 0.04f, 0.07f, 1.0f)},
                        };
                        ComPtr<ID2D1GradientStopCollection> hgsc;
                        ComPtr<ID2D1LinearGradientBrush> hbr;
                        if (SUCCEEDED(brt->CreateGradientStopCollection(hstops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &hgsc)) && hgsc) {
                            brt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(30, 26), D2D1::Point2F(62, 74)), hgsc.Get(), &hbr);
                        }
                        if (hbr) brt->FillGeometry(cone.Get(), hbr.Get());
                    }
                }
                // Fluffy fur brim & pompom
                br->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.99f, 1.0f));
                brt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(18.0f, 67.0f, 78.0f, 82.0f), 7.5f, 7.5f), br.Get());
                brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(15.0f, 29.0f), 8.5f, 8.5f), br.Get());
                br->SetColor(D2D1::ColorF(0.80f, 0.85f, 0.94f, 0.55f));
                brt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(17.0f, 31.0f), 6.5f, 5.5f), br.Get());
            }
            if (SUCCEEDED(brt->EndDraw())) brt->GetBitmap(&g_sim.gpu.snowmanHatBmp);
        }
    }
}

void EnsureTreeInitialized() {
    if (g_sim.tree.built) return;
    g_sim.tree.built = true;
    g_sim.tree.boughs.clear();
    g_sim.tree.baubles.clear();
    g_sim.tree.bulbs.clear();
    g_sim.tree.presents.clear();

    uint32_t rng = 0x7AEE2027u;
    auto r01 = [&]() -> float {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return static_cast<float>(rng & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
    };
    auto rRng = [&](float lo, float hi) { return lo + (hi - lo) * r01(); };

    // 13 spiral tiers + 5 top crown shoots + 1 leader
    for (int k = 0; k < 13; ++k) {
        const float t = static_cast<float>(k) / 12.0f;
        const float y = 14.0f + 132.0f * std::pow(t, 0.9f) + rRng(-2.2f, 2.2f);
        const float rBase = TreeReachAtY(y);
        const int count = std::max(4, static_cast<int>(std::lround(10.0f - 5.5f * t)));
        const float turn = static_cast<float>(k) * 2.39996f;
        for (int j = 0; j < count; ++j) {
            const float az = turn + static_cast<float>(j) * 6.28318f / static_cast<float>(count) + rRng(-0.28f, 0.28f);
            const float len = rBase * rRng(0.82f, 1.12f);
            const float droop = 0.42f * (1.0f - t) - 0.32f * t + rRng(-0.08f, 0.08f);
            float rx = len * std::sin(az) * std::cos(droop);
            float ry = -len * std::sin(droop);
            const float rLen = std::hypot(rx, ry);
            if (rLen < 0.5f * len && rLen > 0.001f) {
                const float s = (0.5f * len) / rLen;
                rx *= s;
                ry *= s;
            }
            TreeBough b;
            b.rootY = y;
            b.reachX = rx;
            b.reachY = ry;
            b.length = len;
            b.width = len * rRng(0.62f, 0.74f);
            b.depth = std::cos(az);
            b.freq = std::clamp(2.4f * std::sqrt(45.0f / std::max(6.0f, len)), 1.8f, 4.5f);
            b.phase = rRng(0.0f, 6.28318f);
            b.variant = static_cast<int>(rng % 3);
            g_sim.tree.boughs.push_back(b);
        }
    }
    for (int j = 0; j < 5; ++j) {
        const float az = j * 1.2566f + 0.4f;
        TreeBough b;
        b.rootY = 148.0f + (j % 2) * 2.0f;
        b.length = 11.5f;
        b.reachX = b.length * std::sin(az) * std::cos(0.9f);
        b.reachY = b.length * std::sin(0.9f);
        b.width = 7.0f;
        b.depth = std::cos(az);
        b.freq = 4.4f;
        b.phase = rRng(0.0f, 6.28318f);
        b.variant = j % 3;
        g_sim.tree.boughs.push_back(b);
    }
    TreeBough leader;
    leader.rootY = 144.0f;
    leader.reachX = 0.5f;
    leader.reachY = 30.0f;
    leader.length = 30.0f;
    leader.width = 12.0f;
    leader.depth = 0.05f;
    leader.freq = 3.6f;
    leader.isLeader = true;
    g_sim.tree.boughs.push_back(leader);

    std::sort(g_sim.tree.boughs.begin(), g_sim.tree.boughs.end(),
              [](const TreeBough& a, const TreeBough& b) { return a.depth < b.depth; });

    // 17 glass baubles on front boughs (depth > 0.18) with minimum spacing
    for (int i = static_cast<int>(g_sim.tree.boughs.size()) - 1; i >= 0 && g_sim.tree.baubles.size() < 17; --i) {
        const auto& b = g_sim.tree.boughs[i];
        if (b.isLeader || b.depth < 0.18f || b.rootY > 136.0f) continue;
        const float along = rRng(0.55f, 0.85f);
        const float candX = b.reachX * along;
        const float candY = b.rootY + b.reachY * along;
        bool tooClose = false;
        for (const auto& ex : g_sim.tree.baubles) {
            const auto& eb = g_sim.tree.boughs[ex.boughIdx];
            const float exX = eb.reachX * ex.along;
            const float exY = eb.rootY + eb.reachY * ex.along;
            if (std::hypot(candX - exX, candY - exY) < 15.0f) { tooClose = true; break; }
        }
        if (tooClose) continue;
        TreeBauble ba;
        ba.boughIdx = i;
        ba.along = along;
        ba.radius = 3.0f + 2.0f * (1.0f - b.rootY / kTreeTrunkH) * rRng(0.7f, 1.0f);
        ba.stringLen = rRng(4.0f, 7.5f);
        ba.colorIdx = static_cast<int>(g_sim.tree.baubles.size()) & 3;
        ba.frosted = (r01() > 0.62f);
        g_sim.tree.baubles.push_back(ba);
    }

    // 46 spiral garland bulbs snapped to nearest front/back bough
    for (int i = 0; i < 46; ++i) {
        const float t = static_cast<float>(i) / 45.0f;
        const float ty = 22.0f + 116.0f * t;
        const float az = t * 7.0f * 3.14159265f + 0.6f;
        const float rad = TreeReachAtY(ty) * 0.72f;
        const float tx = rad * std::sin(az);
        const float tz = std::cos(az);
        int bestIdx = 0;
        float bestDist = 1e9f;
        for (int bi = 0; bi < static_cast<int>(g_sim.tree.boughs.size()); ++bi) {
            const auto& b = g_sim.tree.boughs[bi];
            if (b.isLeader) continue;
            if ((b.depth >= 0.0f) != (tz >= 0.0f)) continue;
            const float bx = b.reachX * 0.68f;
            const float by = b.rootY + b.reachY * 0.68f;
            const float d = std::hypot(bx - tx, by - ty);
            if (d < bestDist) { bestDist = d; bestIdx = bi; }
        }
        TreeBulb bl;
        bl.boughIdx = bestIdx;
        bl.along = rRng(0.50f, 0.86f);
        bl.depth = g_sim.tree.boughs[bestIdx].depth;
        bl.rate = rRng(0.75f, 1.9f);
        bl.phase = rRng(0.0f, 6.28318f);
        bl.colorIdx = i % 5;
        g_sim.tree.bulbs.push_back(bl);
    }

    // 3 wrapped presents at trunk foot
    g_sim.tree.presents.push_back({-38.0f, 31.0f, 23.0f, 0});
    g_sim.tree.presents.push_back({ 33.0f, 25.0f, 19.0f, 1});
    g_sim.tree.presents.push_back({  2.0f, 21.0f, 27.0f, 2});
}

void UpdateTreeAndSnowmen(ULONGLONG now, float dt, const FestiveConfig& cfg) {
    const float speedScale = std::clamp(cfg.snowSpeedPct, 15, 200) / 100.0f;
    const int effTrayTop = (g_sim.lastSettledTrayTop > 0)
                             ? std::min(g_sim.lastSettledTrayTop, static_cast<int>(g_sim.monRc.bottom - 2))
                             : static_cast<int>(g_sim.monRc.bottom - 2);
    const float groundY = static_cast<float>(effTrayTop - g_sim.monRc.top);

    float wX = 0.0f, wY = 0.0f;
    GetAmbientWind(static_cast<double>(g_sim.timeAcc), wX, wY);
    const float windPx = wX * 95.0f;
    const float curLocalX = static_cast<float>(g_sim.lastCursor.x - g_sim.monRc.left);
    const float curLocalY = static_cast<float>(g_sim.lastCursor.y - g_sim.monRc.top);
    const float wakeSpeed = std::hypot(g_sim.cursorVelX, g_sim.cursorVelY);

    // ---- 1. Christmas Tree Physics ----
    if (cfg.treeEnabled) {
        EnsureTreeInitialized();
        auto& tr = g_sim.tree;
        tr.scale = (cfg.treeScale == 0) ? 0.82f : (cfg.treeScale == 2 ? 1.24f : 1.0f);
        const float marginX = 124.0f * tr.scale;
        tr.baseX = (cfg.treeSide == 1) ? (static_cast<float>(g_sim.scrW) - marginX) : marginX;
        tr.baseY = groundY;

        const float t = g_sim.timeAcc;
        const float gust = (sinf(1.31f * t) + 0.7f * sinf(2.13f * t + 1.1f) + 0.5f * sinf(3.7f * t + 2.3f)) / 2.2f;
        const float targetSway = std::clamp(windPx * 0.16f, -30.0f, 30.0f) + gust * (1.6f + 0.04f * std::fabs(windPx));
        constexpr float kOmegaTrunk = 2.0f * 3.14159265f * 0.55f;
        tr.swayVel += ((targetSway - tr.sway) * kOmegaTrunk * kOmegaTrunk - 2.0f * 0.10f * kOmegaTrunk * tr.swayVel) * dt;
        tr.sway = std::clamp(tr.sway + tr.swayVel * dt, -36.0f, 36.0f);
        tr.swayAccel = (tr.swayVel - tr.prevSwayVel) / std::max(0.004f, dt);
        tr.prevSwayVel = tr.swayVel;
        tr.starGlow = 0.85f + 0.15f * sinf(1.7f * t);

        for (auto& b : tr.boughs) {
            const float u = b.rootY / kTreeTrunkH;
            const float bendX = tr.sway * u * u;
            const float bx = tr.baseX + bendX * tr.scale;
            const float by = tr.baseY - b.rootY * tr.scale;
            b.curBaseX = bx;
            b.curBaseY = by;

            const float omegaB = 2.0f * 3.14159265f * b.freq;
            const float windFlutter = (sinf(t * 2.1f + b.phase) * 0.6f + cosf(t * 3.4f + b.phase * 1.7f) * 0.4f) * (1.2f + std::fabs(windPx) * 0.04f);
            const float targetDefl = windFlutter - b.snowLoad * b.length * 0.11f - tr.swayAccel * u * u * 0.03f;
            b.bendVel += ((targetDefl - b.bend) * omegaB * omegaB - 2.0f * 0.09f * omegaB * b.bendVel) * dt;
            b.bend = std::clamp(b.bend + b.bendVel * dt, -0.45f * b.length, 0.45f * b.length);

            const float tipLocalX = b.reachX + (b.isLeader ? (tr.swayAccel * 0.02f) : (b.bend * 0.35f));
            const float tipLocalY = b.reachY - (b.isLeader ? 0.0f : b.bend * 0.72f);
            b.curTipX = bx + tipLocalX * tr.scale;
            b.curTipY = by - tipLocalY * tr.scale;
            b.curAngle = std::atan2(b.curTipY - b.curBaseY, b.curTipX - b.curBaseX);

            if (b.snowLoad > 0.0f) {
                b.snowLoad = std::max(0.0f, b.snowLoad - dt / 360.0f);
            }

            // Cursor brushing boughs: deflect + shake off snow + nudge trunk
            if (g_sim.hasLastCursor && wakeSpeed > 25.0f) {
                const float mx = (b.curBaseX + b.curTipX) * 0.5f;
                const float my = (b.curBaseY + b.curTipY) * 0.5f;
                const float hitR = (b.width * 0.42f + 10.0f) * tr.scale;
                if (std::hypot(curLocalX - mx, curLocalY - my) < hitR) {
                    b.bendVel += std::clamp(-g_sim.cursorVelY * 0.08f, -45.0f, 45.0f) * dt * 12.0f;
                    tr.swayVel += std::clamp(g_sim.cursorVelX * 0.018f, -15.0f, 15.0f) * dt * 4.0f;
                    if (b.snowLoad > 0.08f && wakeSpeed > 95.0f) {
                        const float drop = std::min(b.snowLoad, 0.25f);
                        b.snowLoad -= drop;
                        SpawnBurstParticle(mx, my, g_sim.cursorVelX * 0.25f + RandRange(-30.0f, 30.0f),
                                           RandRange(-20.0f, 40.0f), RandRange(2.2f, 4.2f), true);
                        SpawnPowderMote(mx, my, RandRange(-18.0f, 18.0f), RandRange(-30.0f, 5.0f));
                    }
                }
            }
        }

        // Pendulum baubles
        for (auto& ba : tr.baubles) {
            const auto& b = tr.boughs[ba.boughIdx];
            const float px = b.curBaseX + (b.curTipX - b.curBaseX) * ba.along;
            const float py = b.curBaseY + (b.curTipY - b.curBaseY) * ba.along;
            const float pvx = (ba.prevPivotX > 0.0f) ? (px - ba.prevPivotX) / std::max(0.004f, dt) : 0.0f;
            const float pAx = (pvx - ba.prevPivotVx) / std::max(0.004f, dt);
            ba.prevPivotX = px;
            ba.prevPivotVx = pvx;

            const float lenPx = std::max(4.0f, (ba.stringLen + ba.radius) * tr.scale);
            const float accTerm = -(900.0f / lenPx) * std::sin(ba.angle) - (pAx / lenPx) * std::cos(ba.angle) * 0.14f;
            ba.angVel += (accTerm - 1.1f * ba.angVel) * dt;
            ba.angle = std::clamp(ba.angle + ba.angVel * dt, -2.2f, 2.2f);

            if (g_sim.hasLastCursor && wakeSpeed > 30.0f) {
                const float ballX = px + std::sin(ba.angle) * lenPx;
                const float ballY = py + std::cos(ba.angle) * lenPx;
                if (std::hypot(curLocalX - ballX, curLocalY - ballY) < (ba.radius * tr.scale + 8.0f)) {
                    ba.angVel += std::clamp(g_sim.cursorVelX * 0.03f, -8.0f, 8.0f) * dt * 10.0f;
                }
            }
        }

        // Interactive presents: hover near lid wakes surprise wave
        for (auto& pr : tr.presents) {
            if (pr.handCooldown > 0.0f) pr.handCooldown = std::max(0.0f, pr.handCooldown - dt);
            const float px = tr.baseX + pr.offsetX * tr.scale;
            const float py = tr.baseY - pr.h * tr.scale;
            const bool hovered = cfg.treeDecorEnabled && g_sim.hasLastCursor &&
                                 std::fabs(curLocalX - px) <= (pr.w * 0.5f + 26.0f) * tr.scale &&
                                 curLocalY >= py - 78.0f * tr.scale && curLocalY <= py + 10.0f;
            if (hovered && pr.handCooldown <= 0.0f) {
                pr.handProg = std::min(1.0f, pr.handProg + dt * 2.2f);
                pr.lidAngle = std::min(0.62f, pr.lidAngle + dt * 2.6f);
                pr.snowAmount = std::max(0.0f, pr.snowAmount - dt * 1.5f);
            } else {
                if (pr.handProg > 0.0f && !hovered) pr.handCooldown = 0.8f;
                pr.handProg = std::max(0.0f, pr.handProg - dt * 2.0f);
                pr.lidAngle = std::max(0.0f, pr.lidAngle - dt * 2.2f);
            }
        }
    }

    // ---- 2. Snowmen & Snowball Fight Physics ----
    if (!cfg.snowmanEnabled) {
        g_sim.snowmen.clear();
        g_sim.snowballs.clear();
        return;
    }

    const int wantCount = std::clamp(cfg.snowmanCount, 1, 3);
    const float smScaleMul = (cfg.snowmanScale == 0) ? 0.78f : (cfg.snowmanScale == 2 ? 1.28f : 1.0f);
    const float smH = 84.0f * smScaleMul * std::clamp(static_cast<float>(g_sim.scrH) / 1080.0f, 0.7f, 1.8f);
    const float leftSafe = (cfg.treeEnabled && cfg.treeSide == 0) ? std::max(210.0f, g_sim.scrW * 0.18f) : (g_sim.scrW * 0.06f);
    const float rightSafe = (cfg.treeEnabled && cfg.treeSide == 1) ? std::min(static_cast<float>(g_sim.scrW) - 210.0f, g_sim.scrW * 0.82f) : (g_sim.scrW * 0.94f);
    const float minX = std::min(leftSafe, rightSafe - 40.0f);
    const float maxX = std::max(minX + 40.0f, rightSafe);

    if (static_cast<int>(g_sim.snowmen.size()) != wantCount) {
        while (static_cast<int>(g_sim.snowmen.size()) < wantCount) {
            SnowmanUnit s;
            const int idx = static_cast<int>(g_sim.snowmen.size());
            s.x = std::lerp(minX + 40.0f, maxX - 40.0f, (idx + 1.0f) / static_cast<float>(wantCount + 1));
            s.targetX = s.x;
            s.facing = (idx % 2 == 0) ? 1.0f : -1.0f;
            s.waitTimer = RandRange(0.4f, 2.2f);
            s.phase = RandRange(0.0f, 6.28318f);
            g_sim.snowmen.push_back(s);
        }
        if (static_cast<int>(g_sim.snowmen.size()) > wantCount) {
            g_sim.snowmen.resize(wantCount);
        }
    }

    // Ctrl+Click on desktop launches a snowball toward cursor
    g_sim.snowballHeat = g_sim.snowballHeat * std::exp(-dt / 1.5f);
    const HWND fg = GetForegroundWindow();
    const bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool lbtnDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool ctrlClickNow = ctrlDown && lbtnDown && IsShellDesktopWindow(fg);
    if (cfg.snowmanWalk && ctrlClickNow && !g_sim.prevCtrlClick && g_sim.snowballs.size() < 24) {
        const float startX = static_cast<float>(g_sim.scrW) * 0.5f + (curLocalX - static_cast<float>(g_sim.scrW) * 0.5f) * 0.35f;
        const float startY = groundY + 12.0f;
        const float tx = curLocalX + RandRange(-1.0f, 1.0f) * g_sim.snowballHeat * 14.0f;
        const float ty = curLocalY + RandRange(-1.0f, 1.0f) * g_sim.snowballHeat * 10.0f;
        const float flightT = std::clamp(std::hypot(tx - startX, ty - startY) / 900.0f, 0.25f, 0.65f);
        ThrownSnowball sb;
        sb.x = startX;
        sb.y = startY;
        sb.vx = (tx - startX) / flightT;
        sb.vy = (ty - startY - 0.5f * 620.0f * flightT * flightT) / flightT;
        sb.radius = std::clamp(0.085f * smH, 5.0f, 9.0f);
        sb.life = flightT + 0.25f;
        sb.fromPlayer = true;
        g_sim.snowballs.push_back(sb);
        g_sim.snowballHeat = std::min(3.0f, g_sim.snowballHeat + 0.5f);
    }
    g_sim.prevCtrlClick = ctrlClickNow;

    auto knockSnowman = [&](SnowmanUnit& sm, float impactDir) {
        sm.reelTimer = 1.0f;
        if (!sm.hatOff && sm.hatGrow > 0.6f) {
            sm.hatOff = true;
            sm.hatX = sm.facing * (-0.01f * smH);
            sm.hatY = -0.74f * smH;
            sm.hatVx = impactDir * RandRange(0.5f, 1.0f) * smH;
            sm.hatVy = -RandRange(1.4f, 2.0f) * smH;
            sm.hatSpin = -impactDir * RandRange(5.0f, 9.0f);
            sm.hatRot = 0.08f;
            sm.hatRestTimer = 3.2f;
            sm.hatGrow = 0.0f;
        }
        sm.hitsTaken++;
        if (cfg.snowmanWalk && sm.queuedThrows < 3) {
            sm.queuedThrows++;
            if (sm.throwCooldown <= 0.0f) sm.throwCooldown = RandRange(1.1f, 1.9f);
        }
        for (int p = 0; p < 7; ++p) {
            SpawnBurstParticle(sm.x + RandRange(-14.0f, 14.0f), groundY - smH * 0.55f,
                               RandRange(-75.0f, 75.0f), RandRange(-95.0f, -20.0f),
                               RandRange(2.2f, 4.4f), false);
        }
        if (sm.hitsTaken >= 3) {
            sm.hitsTaken = 0;
            sm.breakTimer = 1.4f;
            sm.queuedThrows = 0;
            for (int p = 0; p < 14; ++p) {
                SpawnBurstParticle(sm.x + RandRange(-18.0f, 18.0f), groundY - smH * RandRange(0.15f, 0.7f),
                                   RandRange(-115.0f, 115.0f), RandRange(-140.0f, -30.0f),
                                   RandRange(3.2f, 6.4f), true, 0.6f);
            }
        }
    };

    for (auto& sm : g_sim.snowmen) {
        sm.x = std::clamp(sm.x, minX, maxX);

        // Respawn after breaking apart
        if (sm.breakTimer > 0.0f) {
            sm.breakTimer -= dt;
            if (sm.breakTimer <= 0.0f) {
                sm.breakTimer = 0.0f;
                float nextX = RandRange(minX + 30.0f, maxX - 30.0f);
                if (std::fabs(nextX - sm.x) < (maxX - minX) * 0.3f) {
                    nextX = (sm.x < (minX + maxX) * 0.5f) ? maxX - 50.0f : minX + 50.0f;
                }
                sm.x = std::clamp(nextX, minX, maxX);
                sm.targetX = sm.x;
                sm.melt = 1.0f;
                sm.hatOff = false;
                sm.hatGrow = 1.0f;
                sm.reelTimer = 0.0f;
            }
            continue;
        }
        if (sm.melt > 0.0f) {
            sm.melt = std::max(0.0f, sm.melt - dt * 2.0f);
        }

        // Santa hat flight physics + regrow
        if (sm.hatOff) {
            if (sm.hatY < -0.02f * smH || sm.hatVy < 0.0f) {
                sm.hatVy += 5.5f * smH * dt;
                sm.hatX += sm.hatVx * dt;
                sm.hatY += sm.hatVy * dt;
                sm.hatRot += sm.hatSpin * dt;
                if (sm.hatY >= -0.02f * smH) {
                    sm.hatY = -0.02f * smH;
                    sm.hatVy = 0.0f;
                    sm.hatVx = 0.0f;
                    sm.hatSpin = 0.0f;
                }
            } else {
                sm.hatRestTimer -= dt;
                if (sm.hatRestTimer <= 0.0f) {
                    sm.hatOff = false;
                    sm.hatGrow = 0.0f;
                }
            }
        } else if (sm.hatGrow < 1.0f) {
            sm.hatGrow = std::min(1.0f, sm.hatGrow + dt / 0.35f);
        }

        // Cursor brush interaction (knocks hat / reels playfully)
        if (g_sim.hasLastCursor && wakeSpeed > 180.0f && sm.reelTimer <= 0.0f) {
            if (std::fabs(curLocalX - sm.x) <= smH * 0.28f &&
                curLocalY >= groundY - smH * 0.88f && curLocalY <= groundY) {
                knockSnowman(sm, (g_sim.cursorVelX >= 0.0f) ? 1.0f : -1.0f);
            }
        }

        // Reel / Throw / Walk state machine
        if (sm.reelTimer > 0.0f) {
            sm.reelTimer = std::max(0.0f, sm.reelTimer - dt);
            const float u = 1.0f - sm.reelTimer;
            sm.lean = 0.26f * sinf(17.0f * u) * std::exp(-3.6f * u);
            sm.armAngle = -0.45f + 0.9f * sinf(11.0f * u) * std::exp(-3.0f * u);
            sm.bounce = 0.0f;
        } else if (cfg.snowmanWalk && sm.windupTimer > 0.0f) {
            sm.windupTimer -= dt;
            const float p = std::clamp(1.0f - sm.windupTimer / 0.38f, 0.0f, 1.0f);
            const float sp = p * p * (3.0f - 2.0f * p);
            sm.armAngle = -0.45f + sp * 2.80f;
            sm.lean = -0.07f * sp;
            sm.facing = (curLocalX >= sm.x) ? 1.0f : -1.0f;
            if (sm.windupTimer <= 0.0f && g_sim.snowballs.size() < 24) {
                sm.armAngle = -1.0f;
                sm.lean = 0.16f;
                sm.queuedThrows = std::max(0, sm.queuedThrows - 1);
                sm.throwCooldown = RandRange(0.7f, 1.2f);
                ThrownSnowball sb;
                sb.x = sm.x + sm.facing * 0.24f * smH;
                sb.y = groundY - 0.54f * smH;
                const float flightT = 0.55f;
                const float tx = std::clamp(curLocalX + RandRange(-24.0f, 24.0f), 40.0f, static_cast<float>(g_sim.scrW - 40));
                const float ty = std::clamp(curLocalY + RandRange(-20.0f, 20.0f), 60.0f, groundY - 20.0f);
                sb.vx = (tx - sb.x) / flightT;
                sb.vy = (ty - sb.y - 0.5f * 520.0f * flightT * flightT) / flightT;
                sb.radius = std::clamp(0.085f * smH, 5.0f, 8.5f);
                sb.life = flightT + 0.15f;
                sb.fromPlayer = false;
                g_sim.snowballs.push_back(sb);
            }
        } else {
            if (cfg.snowmanWalk && sm.queuedThrows > 0) {
                sm.throwCooldown -= dt;
                if (sm.throwCooldown <= 0.0f) {
                    sm.windupTimer = 0.38f;
                }
            }
            if (cfg.snowmanWalk) {
                const float dist = sm.targetX - sm.x;
                if (std::fabs(dist) > 4.0f) {
                    const float dir = (dist > 0.0f) ? 1.0f : -1.0f;
                    sm.facing = dir;
                    sm.x += dir * (0.42f * smH * speedScale) * dt;
                    sm.stride += 9.0f * speedScale * dt;
                    sm.lean = sinf(sm.stride) * 0.06f;
                    sm.bounce = std::fabs(sinf(sm.stride)) * 0.022f * smH;
                    sm.armAngle += (-0.45f + sinf(sm.stride) * 0.25f - sm.armAngle) * std::min(1.0f, dt * 8.0f);
                } else {
                    sm.lean *= std::exp(-dt * 8.0f);
                    sm.bounce *= std::exp(-dt * 8.0f);
                    const float idleWave = -0.45f + 0.14f * sinf(g_sim.timeAcc * 2.2f + sm.phase);
                    sm.armAngle += (idleWave - sm.armAngle) * std::min(1.0f, dt * 6.0f);
                    sm.waitTimer -= dt;
                    if (sm.waitTimer <= 0.0f) {
                        sm.waitTimer = RandRange(1.5f, 4.5f);
                        sm.targetX = std::clamp(sm.x + RandRange(-280.0f, 280.0f), minX, maxX);
                    }
                }
            } else {
                sm.lean *= std::exp(-dt * 8.0f);
                sm.bounce *= std::exp(-dt * 8.0f);
                sm.armAngle += (-0.45f + 0.12f * sinf(g_sim.timeAcc * 1.8f + sm.phase) - sm.armAngle) * std::min(1.0f, dt * 6.0f);
            }
        }
    }

    // Update snowballs in flight & hit detection against snowmen
    for (size_t i = 0; i < g_sim.snowballs.size(); ) {
        auto& sb = g_sim.snowballs[i];
        sb.life -= dt;
        sb.vy += (sb.fromPlayer ? 620.0f : 520.0f) * dt;
        sb.x += sb.vx * dt;
        sb.y += sb.vy * dt;

        bool hit = false;
        if (sb.fromPlayer) {
            for (auto& sm : g_sim.snowmen) {
                if (sm.breakTimer > 0.0f) continue;
                const float bodyDist = std::hypot(sb.x - sm.x, sb.y - (groundY - 0.45f * smH));
                if (bodyDist <= 0.34f * smH) {
                    knockSnowman(sm, (sb.vx >= 0.0f) ? 1.0f : -1.0f);
                    hit = true;
                    break;
                }
            }
        }
        if (hit || sb.life <= 0.0f || sb.y > groundY + 18.0f) {
            if (hit || sb.life <= 0.0f) {
                for (int p = 0; p < 5; ++p) {
                    SpawnPowderMote(sb.x, std::min(sb.y, groundY - 2.0f),
                                    RandRange(-36.0f, 36.0f), RandRange(-50.0f, -10.0f), sb.radius * 0.9f);
                }
            }
            g_sim.snowballs[i] = g_sim.snowballs.back();
            g_sim.snowballs.pop_back();
        } else {
            ++i;
        }
    }
}

void DrawFestiveTree(ID2D1DeviceContext* ctx, ID2D1SolidColorBrush* br, const FestiveConfig& cfg) {
    if (!cfg.treeEnabled || !g_sim.tree.built) return;
    EnsureTreeSprites(ctx);
    const auto& tr = g_sim.tree;
    const float sc = tr.scale;
    const float t = g_sim.timeAcc;

    static constexpr D2D1_COLOR_F kBulbCols[5] = {
        {1.0f, 0.22f, 0.16f, 1.0f},
        {1.0f, 0.72f, 0.20f, 1.0f},
        {0.25f, 0.95f, 0.42f, 1.0f},
        {0.30f, 0.52f, 1.0f, 1.0f},
        {1.0f, 0.35f, 0.75f, 1.0f},
    };
    static constexpr D2D1_COLOR_F kBaubleCols[4] = {
        {0.78f, 0.08f, 0.11f, 1.0f},
        {0.93f, 0.68f, 0.20f, 1.0f},
        {0.80f, 0.82f, 0.88f, 1.0f},
        {0.12f, 0.30f, 0.74f, 1.0f},
    };

    auto drawBulb = [&](const TreeBulb& bl, bool backPass) {
        if (!cfg.treeDecorEnabled || bl.boughIdx < 0 || bl.boughIdx >= static_cast<int>(tr.boughs.size())) return;
        const auto& b = tr.boughs[bl.boughIdx];
        const float bx = b.curBaseX + (b.curTipX - b.curBaseX) * bl.along;
        const float by = b.curBaseY + (b.curTipY - b.curBaseY) * bl.along + 2.0f * sc;
        const float tw = 0.45f + 0.55f * std::pow(std::max(0.0f, sinf(bl.rate * t + bl.phase)), 1.5f);
        const D2D1_COLOR_F col = kBulbCols[bl.colorIdx % 5];
        const float sz = 2.0f * sc;
        const float mul = backPass ? 0.45f : 1.0f;

        br->SetColor(D2D1::ColorF(col.r, col.g, col.b, tw * 0.20f * mul));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), sz * 4.2f, sz * 4.2f), br);
        if (!backPass) {
            br->SetColor(D2D1::ColorF(col.r, col.g, col.b, 0.35f + tw * 0.60f));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), sz * 1.15f, sz * 1.45f), br);
            br->SetColor(D2D1::ColorF(1.0f, 0.98f, 0.92f, tw * 0.92f));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), sz * 0.55f, sz * 0.65f), br);
        }
    };

    // 1. Back garland bulbs (depth <= 0)
    for (const auto& bl : tr.bulbs) {
        if (bl.depth <= 0.0f) drawBulb(bl, true);
    }

    // 2. Swaying tapered bark trunk & inner dark evergreen core silhouette
    for (int seg = 0; seg < 10; ++seg) {
        const float s0 = static_cast<float>(seg) / 10.0f;
        const float s1 = static_cast<float>(seg + 1) / 10.0f;
        const float x0 = tr.baseX + tr.sway * s0 * s0 * sc;
        const float y0 = tr.baseY - s0 * 150.0f * sc;
        const float x1 = tr.baseX + tr.sway * s1 * s1 * sc;
        const float y1 = tr.baseY - s1 * 150.0f * sc;
        const float barkW = 9.0f * (1.0f - 0.65f * s0) * sc;
        br->SetColor(D2D1::ColorF(0.28f, 0.18f, 0.11f, 0.98f));
        ctx->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), br, barkW, g_sim.gpu.roundStroke.Get());
        if (s0 >= 0.06f) {
            const float coreR = TreeReachAtY(14.0f + s0 * 134.0f) * 0.44f * sc;
            br->SetColor(D2D1::ColorF(0.03f, 0.08f, 0.05f, 0.94f));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F((x0 + x1) * 0.5f, (y0 + y1) * 0.5f), coreR, coreR * 0.72f), br);
        }
    }

    // 3. Layered fir boughs sorted back-to-front + branch snow caps
    D2D1_MATRIX_3X2_F oldTf;
    ctx->GetTransform(&oldTf);
    for (const auto& b : tr.boughs) {
        ID2D1Bitmap* bmp = g_sim.gpu.boughBmps[b.variant % 3].Get();
        const float lenPx = std::max(8.0f, std::hypot(b.curTipX - b.curBaseX, b.curTipY - b.curBaseY));
        const float wPx = b.width * sc;
        const float deg = b.curAngle * (180.0f / 3.14159265f);
        const float opacity = std::clamp(0.45f + 0.55f * (b.depth * 0.5f + 0.5f), 0.45f, 1.0f);

        if (bmp) {
            D2D1_MATRIX_3X2_F mat =
                D2D1::Matrix3x2F::Rotation(deg, D2D1::Point2F(b.curBaseX, b.curBaseY));
            ctx->SetTransform(mat * oldTf);
            D2D1_RECT_F dst = D2D1::RectF(b.curBaseX - 2.0f, b.curBaseY - wPx * 0.52f,
                                          b.curBaseX + lenPx * 1.08f, b.curBaseY + wPx * 0.52f);
            ctx->DrawBitmap(bmp, dst, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            ctx->SetTransform(oldTf);
        }

        // Snow settled on top of bough
        if (b.snowLoad > 0.04f && !b.isLeader && b.depth > -0.25f) {
            const float midX = b.curBaseX + (b.curTipX - b.curBaseX) * 0.56f;
            const float midY = b.curBaseY + (b.curTipY - b.curBaseY) * 0.56f - wPx * 0.16f;
            const float capRx = lenPx * 0.36f * std::min(1.0f, 0.4f + b.snowLoad * 0.6f);
            const float capRy = std::max(1.8f, wPx * 0.15f * b.snowLoad);
            br->SetColor(D2D1::ColorF(0.76f, 0.83f, 0.94f, 0.82f * b.snowLoad));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(midX, midY + 1.0f), capRx, capRy), br);
            br->SetColor(D2D1::ColorF(0.97f, 0.985f, 1.0f, 0.90f * b.snowLoad));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(midX, midY), capRx * 0.92f, capRy * 0.78f), br);
        }
    }

    // 4. Glass Baubles (pendulums) + Front Garland Bulbs + Star
    if (cfg.treeDecorEnabled) {
        for (const auto& ba : tr.baubles) {
            const auto& b = tr.boughs[ba.boughIdx];
            const float px = b.curBaseX + (b.curTipX - b.curBaseX) * ba.along;
            const float py = b.curBaseY + (b.curTipY - b.curBaseY) * ba.along;
            const float lenPx = (ba.stringLen + ba.radius) * sc;
            const float bx = px + std::sin(ba.angle) * lenPx;
            const float by = py + std::cos(ba.angle) * lenPx;
            const float rad = ba.radius * sc;
            const D2D1_COLOR_F col = kBaubleCols[ba.colorIdx & 3];

            br->SetColor(D2D1::ColorF(0.78f, 0.62f, 0.30f, 0.90f));
            ctx->DrawLine(D2D1::Point2F(px, py), D2D1::Point2F(bx, by - rad * 0.85f), br, 0.75f * sc);
            ctx->FillRectangle(D2D1::RectF(bx - rad * 0.32f, by - rad * 1.15f, bx + rad * 0.32f, by - rad * 0.78f), br);

            br->SetColor(D2D1::ColorF(col.r * 0.55f, col.g * 0.55f, col.b * 0.55f, 0.98f));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), rad, rad), br);
            br->SetColor(col);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx - rad * 0.14f, by - rad * 0.14f), rad * 0.82f, rad * 0.82f), br);
            if (ba.frosted) {
                br->SetColor(D2D1::ColorF(1.0f, 0.98f, 0.92f, 0.42f));
                ctx->DrawLine(D2D1::Point2F(bx - rad * 0.85f, by), D2D1::Point2F(bx + rad * 0.85f, by), br, 1.1f * sc);
            }
            br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.78f));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx - rad * 0.34f, by - rad * 0.36f), rad * 0.25f, rad * 0.22f), br);
        }

        for (const auto& bl : tr.bulbs) {
            if (bl.depth > 0.0f) drawBulb(bl, false);
        }

        // Top 5-pointed faceted gold star (lookup actual leader rather than sorted back())
        const TreeBough* leaderPtr = tr.boughs.empty() ? nullptr : &tr.boughs.back();
        for (const auto& b : tr.boughs) {
            if (b.isLeader) { leaderPtr = &b; break; }
        }
        if (!leaderPtr) return;
        const auto& leader = *leaderPtr;
        const float starX = leader.curTipX + tr.swayAccel * 0.008f;
        const float starY = leader.curTipY - 5.5f * sc;
        const float outerR = 9.0f * sc;
        const float innerR = outerR * 0.42f;
        const float sg = tr.starGlow;

        br->SetColor(D2D1::ColorF(1.0f, 0.86f, 0.42f, 0.18f * sg));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(starX, starY), outerR * 2.2f, outerR * 2.2f), br);
        br->SetColor(D2D1::ColorF(1.0f, 0.92f, 0.58f, 0.34f * sg));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(starX, starY), outerR * 1.25f, outerR * 1.25f), br);

        // Rotating glint rays
        const float spin = t * 0.4f;
        br->SetColor(D2D1::ColorF(1.0f, 0.95f, 0.72f, 0.52f * sg));
        for (int r = 0; r < 4; ++r) {
            const float a = spin + r * 0.785398f;
            const float rLen = outerR * 1.65f;
            ctx->DrawLine(D2D1::Point2F(starX - std::cos(a) * rLen, starY - std::sin(a) * rLen),
                          D2D1::Point2F(starX + std::cos(a) * rLen, starY + std::sin(a) * rLen), br, 1.0f * sc);
        }

        ComPtr<ID2D1Factory> f;
        ctx->GetFactory(&f);
        if (f) {
            ComPtr<ID2D1PathGeometry> starGeo;
            ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(f->CreatePathGeometry(&starGeo)) && starGeo && SUCCEEDED(starGeo->Open(&sk)) && sk) {
                for (int i = 0; i < 10; ++i) {
                    const float a = -3.14159265f * 0.5f + static_cast<float>(i) * (3.14159265f / 5.0f);
                    const float r = (i % 2 == 0) ? outerR : innerR;
                    const D2D1_POINT_2F pt = D2D1::Point2F(starX + std::cos(a) * r, starY + std::sin(a) * r);
                    if (i == 0) sk->BeginFigure(pt, D2D1_FIGURE_BEGIN_FILLED);
                    else sk->AddLine(pt);
                }
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (SUCCEEDED(sk->Close())) {
                    br->SetColor(D2D1::ColorF(0.98f, 0.80f, 0.28f, 0.98f));
                    ctx->FillGeometry(starGeo.Get(), br);
                    br->SetColor(D2D1::ColorF(1.0f, 0.94f, 0.65f, 0.95f));
                    ctx->DrawGeometry(starGeo.Get(), br, 0.9f * sc);
                }
            }
        }
        br->SetColor(D2D1::ColorF(1.0f, 0.98f, 0.88f, 0.95f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(starX, starY), innerR * 0.65f, innerR * 0.65f), br);

        // 5. 3 Presents at trunk foot + surprise gloved hand
        for (const auto& pr : tr.presents) {
            const float px = tr.baseX + pr.offsetX * sc;
            const float pw = pr.w * sc;
            const float ph = pr.h * sc;
            const float left = px - pw * 0.5f;
            const float right = px + pw * 0.5f;
            const float bottom = tr.baseY + 2.0f;
            const float top = bottom - ph;

            D2D1_COLOR_F boxCol = (pr.style == 0) ? D2D1::ColorF(0.72f, 0.08f, 0.11f, 1.0f)
                                : (pr.style == 1 ? D2D1::ColorF(0.10f, 0.24f, 0.58f, 1.0f)
                                                 : D2D1::ColorF(0.08f, 0.38f, 0.22f, 1.0f));
            D2D1_COLOR_F ribCol = (pr.style == 0) ? D2D1::ColorF(0.95f, 0.74f, 0.30f, 1.0f)
                                : (pr.style == 1 ? D2D1::ColorF(0.86f, 0.88f, 0.94f, 1.0f)
                                                 : D2D1::ColorF(0.84f, 0.12f, 0.14f, 1.0f));

            // Optional surprise gloved wave peeking out when hovered
            if (pr.handProg > 0.04f) {
                const float reach = pr.handProg * 28.0f * sc;
                const float hx = px + sinf(t * 7.5f) * 4.0f * sc;
                const float hy = top - reach;
                br->SetColor(D2D1::ColorF(0.78f, 0.10f, 0.12f, 1.0f));
                ctx->DrawLine(D2D1::Point2F(px, top + 4.0f), D2D1::Point2F(hx, hy), br, 6.5f * sc, g_sim.gpu.roundStroke.Get());
                br->SetColor(D2D1::ColorF(0.96f, 0.97f, 1.0f, 1.0f));
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hx, hy + 4.0f * sc), 5.0f * sc, 2.5f * sc), br);
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hx, hy - 1.5f * sc), 4.2f * sc, 4.5f * sc), br);
            }

            br->SetColor(boxCol);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, top, right, bottom), 2.0f, 2.0f), br);
            // Pattern accent
            if (pr.style == 0) {
                br->SetColor(D2D1::ColorF(0.96f, 0.93f, 0.86f, 0.45f));
                for (int d = 0; d < 4; ++d) {
                    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + (0.22f + (d % 2) * 0.56f) * pw,
                                                                top + (0.35f + (d / 2) * 0.40f) * ph), 1.6f * sc, 1.6f * sc), br);
                }
            } else if (pr.style == 2) {
                br->SetColor(D2D1::ColorF(0.95f, 0.74f, 0.30f, 0.32f));
                ctx->DrawLine(D2D1::Point2F(left + 3.0f, bottom - 3.0f), D2D1::Point2F(right - 3.0f, top + 6.0f), br, 1.5f * sc);
            }

            // Vertical & horizontal ribbon
            const float rw = (pr.w * 0.11f + 1.0f) * sc;
            br->SetColor(ribCol);
            ctx->FillRectangle(D2D1::RectF(px - rw * 0.5f, top, px + rw * 0.5f, bottom), br);

            // Hinged lid + bow
            const float lidH = 5.0f * sc;
            const float lidLift = pr.lidAngle * 7.5f * sc;
            D2D1_RECT_F lidRc = D2D1::RectF(left - 1.5f * sc, top - lidLift, right + 1.5f * sc, top + lidH - lidLift);
            br->SetColor(boxCol);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(lidRc, 1.8f, 1.8f), br);
            br->SetColor(ribCol);
            ctx->FillRectangle(D2D1::RectF(px - rw * 0.5f, lidRc.top, px + rw * 0.5f, lidRc.bottom), br);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px - 3.8f * sc, lidRc.top - 1.5f * sc), 3.6f * sc, 2.1f * sc), br);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 3.8f * sc, lidRc.top - 1.5f * sc), 3.6f * sc, 2.1f * sc), br);

            if (pr.snowAmount > 0.05f && pr.lidAngle < 0.06f) {
                br->SetColor(D2D1::ColorF(0.97f, 0.985f, 1.0f, 0.92f * pr.snowAmount));
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, lidRc.top), pw * 0.45f, 2.6f * sc * pr.snowAmount), br);
            }
        }
    }
}

void DrawSnowmenAndBalls(ID2D1DeviceContext* ctx, ID2D1SolidColorBrush* br, const FestiveConfig& cfg) {
    if (!cfg.snowmanEnabled) return;
    EnsureSnowmanSprites(ctx);

    const int effTrayTop = (g_sim.lastSettledTrayTop > 0)
                             ? std::min(g_sim.lastSettledTrayTop, static_cast<int>(g_sim.monRc.bottom - 2))
                             : static_cast<int>(g_sim.monRc.bottom - 2);
    const float groundY = static_cast<float>(effTrayTop - g_sim.monRc.top) + 2.0f;
    const float smScaleMul = (cfg.snowmanScale == 0) ? 0.78f : (cfg.snowmanScale == 2 ? 1.28f : 1.0f);
    const float smH = 84.0f * smScaleMul * std::clamp(static_cast<float>(g_sim.scrH) / 1080.0f, 0.7f, 1.8f);
    const float sprScale = smH / 220.0f;

    D2D1_MATRIX_3X2_F oldTf;
    ctx->GetTransform(&oldTf);

    for (const auto& sm : g_sim.snowmen) {
        if (sm.breakTimer > 0.0f) continue;

        const float footX = sm.x;
        const float sinkY = sm.melt * 0.35f * smH;
        const float footY = groundY - sm.bounce + sinkY;

        // Soft ground shadow beneath snowman feet
        br->SetColor(D2D1::ColorF(0.10f, 0.14f, 0.25f, 0.28f * (1.0f - sm.melt * 0.6f)));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(footX, groundY), 0.27f * smH, 0.06f * smH), br);

        const float sx = sm.facing * sprScale * (1.0f + 0.15f * sm.melt);
        const float sy = sprScale * (1.0f - 0.45f * sm.melt);
        const float rotDeg = sm.lean * (180.0f / 3.14159265f);

        // Articulated throwing arm behind body during wind-up
        auto drawArm = [&]() {
            if (!g_sim.gpu.snowmanArmBmp) return;
            const float shX = footX + sm.facing * 0.125f * smH;
            const float shY = footY - 0.47f * smH;
            D2D1_MATRIX_3X2_F armMat =
                D2D1::Matrix3x2F::Translation(-10.0f, -32.0f) *
                D2D1::Matrix3x2F::Scale(sm.facing * sprScale, sprScale) *
                D2D1::Matrix3x2F::Rotation((-sm.armAngle * sm.facing) * (180.0f / 3.14159265f)) *
                D2D1::Matrix3x2F::Translation(shX, shY);
            ctx->SetTransform(armMat * oldTf);
            ctx->DrawBitmap(g_sim.gpu.snowmanArmBmp.Get(), D2D1::RectF(0, 0, 96, 64), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            ctx->SetTransform(oldTf);
        };

        const bool armBehind = (sm.armAngle > 1.05f);
        if (armBehind) drawArm();

        if (g_sim.gpu.snowmanBodyBmp) {
            D2D1_MATRIX_3X2_F bodyMat =
                D2D1::Matrix3x2F::Translation(-128.0f, -240.0f) *
                D2D1::Matrix3x2F::Scale(sx, sy) *
                D2D1::Matrix3x2F::Rotation(rotDeg) *
                D2D1::Matrix3x2F::Translation(footX, footY);
            ctx->SetTransform(bodyMat * oldTf);
            ctx->DrawBitmap(g_sim.gpu.snowmanBodyBmp.Get(), D2D1::RectF(0, 0, 256, 256), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            ctx->SetTransform(oldTf);
        }

        if (!armBehind) drawArm();

        // Santa Hat (worn on head crown, flying, or regrowing)
        if (g_sim.gpu.snowmanHatBmp) {
            if (sm.hatOff) {
                const float alpha = (sm.hatRestTimer > 0.6f) ? 1.0f : std::clamp(sm.hatRestTimer / 0.6f, 0.0f, 1.0f);
                const float hx = footX + sm.hatX;
                const float hy = groundY + sm.hatY;
                D2D1_MATRIX_3X2_F hatMat =
                    D2D1::Matrix3x2F::Translation(-48.0f, -76.0f) *
                    D2D1::Matrix3x2F::Scale(sm.facing * sprScale, sprScale) *
                    D2D1::Matrix3x2F::Rotation(sm.hatRot * (180.0f / 3.14159265f)) *
                    D2D1::Matrix3x2F::Translation(hx, hy);
                ctx->SetTransform(hatMat * oldTf);
                ctx->DrawBitmap(g_sim.gpu.snowmanHatBmp.Get(), D2D1::RectF(0, 0, 96, 96), alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                ctx->SetTransform(oldTf);
            } else if (sm.hatGrow > 0.02f) {
                const float hx = footX + std::sin(sm.lean) * (0.745f * smH) - sm.facing * 0.005f * smH;
                const float hy = footY - std::cos(sm.lean) * (0.745f * smH);
                const float g = sm.hatGrow;
                D2D1_MATRIX_3X2_F hatMat =
                    D2D1::Matrix3x2F::Translation(-48.0f, -76.0f) *
                    D2D1::Matrix3x2F::Scale(sm.facing * sprScale * g, sprScale * g) *
                    D2D1::Matrix3x2F::Rotation(rotDeg + sm.facing * 4.5f) *
                    D2D1::Matrix3x2F::Translation(hx, hy);
                ctx->SetTransform(hatMat * oldTf);
                ctx->DrawBitmap(g_sim.gpu.snowmanHatBmp.Get(), D2D1::RectF(0, 0, 96, 96), g, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                ctx->SetTransform(oldTf);
            }
        }
    }

    // Thrown snowballs
    for (const auto& sb : g_sim.snowballs) {
        br->SetColor(D2D1::ColorF(0.68f, 0.76f, 0.90f, 0.95f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sb.x + 0.8f, sb.y + 1.0f), sb.radius, sb.radius), br);
        br->SetColor(D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sb.x, sb.y), sb.radius * 0.88f, sb.radius * 0.88f), br);
    }
}

void RenderOverlayFrame(const FestiveConfig& cfg) {
    if (!g_overlayHwnd) return;
    HMONITOR mon = GetPrimaryMonitorRect(g_sim.monRc);
    const int newW = std::max<int>(1, g_sim.monRc.right - g_sim.monRc.left);
    const int newH = std::max<int>(1, g_sim.monRc.bottom - g_sim.monRc.top);

    const bool anyOverlayFx = cfg.snowEnabled || cfg.garlandMode > 0 || cfg.treeEnabled || cfg.snowmanEnabled || g_sim.plow.active;
    const bool blocked = IsFullscreenBlockingFestive(mon);
    if (!anyOverlayFx || blocked) {
        if (IsWindowVisible(g_overlayHwnd)) ShowWindow(g_overlayHwnd, SW_HIDE);
        return;
    }

    const bool wantGarlandTop = (cfg.garlandMode > 0) && cfg.garlandOverApps;
    const bool wantAboveTray = ((g_sim.trayVisible || g_sim.plow.active) && !g_sim.traySliding) || wantGarlandTop;
    HWND hIsland = FindWindowW(L"NexusFlowDynamicIsland", nullptr);
    const bool islandUp = (hIsland && IsWindowVisible(hIsland));
    HWND hTray = wantAboveTray ? nullptr : FindWindowW(L"Shell_TrayWnd", nullptr);
    HWND insertAfter = wantAboveTray
        ? (islandUp ? hIsland : HWND_TOPMOST)
        : (hTray ? hTray : (islandUp ? hIsland : HWND_TOPMOST));

    auto isAboveIsland = [&]() -> bool {
        if (!islandUp) return false;
        HWND w = GetWindow(hIsland, GW_HWNDPREV);
        for (int hops = 0; w && hops < 16; ++hops, w = GetWindow(w, GW_HWNDPREV)) {
            if (w == g_overlayHwnd) return true;
        }
        return false;
    };

    if (newW != g_sim.scrW || newH != g_sim.scrH || !g_sim.gpu.initialized || !IsWindowVisible(g_overlayHwnd)) {
        g_sim.scrW = newW;
        g_sim.scrH = newH;
        g_sim.overlayAboveTray = wantAboveTray;
        SetWindowPos(g_overlayHwnd, insertAfter, g_sim.monRc.left, g_sim.monRc.top,
                     g_sim.scrW, g_sim.scrH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (!g_sim.gpu.initialized || g_sim.gpu.width != g_sim.scrW || g_sim.gpu.height != g_sim.scrH) {
            InvalidateCachedOverlayGeos();
            if (!g_sim.gpu.Init(g_overlayHwnd, g_sim.scrW, g_sim.scrH)) return;
        }
    } else if ((!g_sim.traySliding && wantAboveTray != g_sim.overlayAboveTray &&
                (g_sim.trayLastMotionMs == 0 || (GetTickCount64() - g_sim.trayLastMotionMs) >= 340ULL)) ||
               isAboveIsland()) {
        g_sim.overlayAboveTray = wantAboveTray;
        SetWindowPos(g_overlayHwnd, insertAfter, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (wantGarlandTop && ((GetWindowLongW(g_overlayHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0)) {
        SetWindowPos(g_overlayHwnd, islandUp ? hIsland : HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    auto* ctx = g_sim.gpu.ctx.Get();
    auto* factory = g_sim.gpu.d2dFactory.Get();
    auto* br = g_sim.gpu.brush.Get();
    if (!ctx || !factory || !br) return;

    if (!g_sim.traySliding) RebuildDesktopMaskGeo(factory);
    const bool hasMaskGeo = (g_sim.desktopMaskGeo != nullptr);
    const bool maskMain = (cfg.snowEnabled || cfg.treeEnabled || cfg.snowmanEnabled || g_sim.plow.active) && cfg.snowDesktopOnly && hasMaskGeo;
    const bool maskGarland = (cfg.garlandMode > 0) && !cfg.garlandOverApps && hasMaskGeo;
    if ((maskMain || maskGarland) && !g_sim.maskLayer) {
        ctx->CreateLayer(nullptr, &g_sim.maskLayer);
    } else if (!maskMain && !maskGarland && g_sim.maskLayer) {
        g_sim.maskLayer.Reset();
    }

    const ULONGLONG nowTick = GetTickCount64();
    const float aspectX = GetDisplayStretchInfo(MonitorFromRect(&g_sim.monRc, MONITOR_DEFAULTTOPRIMARY)).compScaleX;
    ctx->BeginDraw();
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    bool layerPushed = false;
    auto pushDesktopMask = [&]() {
        if (!layerPushed && g_sim.desktopMaskGeo) {
            ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), g_sim.desktopMaskGeo.Get()),
                           g_sim.maskLayer.Get());
            layerPushed = true;
        }
    };
    auto popDesktopMask = [&]() {
        if (layerPushed) {
            ctx->PopLayer();
            layerPushed = false;
        }
    };

    if (cfg.snowEnabled || cfg.treeEnabled || cfg.snowmanEnabled || g_sim.plow.active) {
        if (maskMain) pushDesktopMask();

        // 1. Snow caps on open windows (cached single PathGeometry per visible span)
        if (cfg.snowEnabled && cfg.windowSnowEnabled) {
            for (HWND hwnd : g_sim.activeWinOrder) {
                auto it = g_sim.winSnow.find(hwnd);
                if (it == g_sim.winSnow.end()) continue;
                auto& ws = it->second;
                const float wx = static_cast<float>(ws.rc.left - g_sim.monRc.left);
                const float wy = static_cast<float>(ws.rc.top - g_sim.monRc.top);
                if (ws.cachedGeos.size() != ws.spans.size()) {
                    ws.cachedGeos.resize(ws.spans.size());
                    ws.geoDirty = true;
                }
                if (ws.geoDirty) {
                    for (auto& cg : ws.cachedGeos) cg.dirty = true;
                    ws.geoDirty = false;
                    ws.lastGeoBuildMs = nowTick;
                }
                for (size_t si = 0; si < ws.spans.size(); ++si) {
                    DrawSnowCapSpan(ctx, factory, br, ws.cachedGeos[si], wx, wy,
                                    ws.spans[si].left, ws.spans[si].right, ws.rc.left, ws.cols, true);
                }
            }
        }

        // 2. Christmas Tree & Snowmen (behind foreground taskbar snowdrift & falling flakes)
        if (cfg.treeEnabled) DrawFestiveTree(ctx, br, cfg);
        if (cfg.snowmanEnabled) DrawSnowmenAndBalls(ctx, br, cfg);

        // 3. Taskbar snow cap + snowplow truck
        if (g_sim.trayPresent) {
            const int effTop = (g_sim.lastSettledTrayTop > 0)
                                 ? std::min(g_sim.lastSettledTrayTop, static_cast<int>(g_sim.monRc.bottom - 2))
                                 : static_cast<int>(g_sim.monRc.bottom - 2);
            const float ty = static_cast<float>(effTop - g_sim.monRc.top);
            if (cfg.snowEnabled && cfg.taskbarSnowEnabled && !g_sim.trayCols.empty()) {
                if (g_sim.trayGeo.dirty) g_sim.lastTrayGeoMs = nowTick;
                DrawSnowCapSpan(ctx, factory, br, g_sim.trayGeo, 0.0f, ty,
                                g_sim.monRc.left, g_sim.monRc.right, g_sim.monRc.left, g_sim.trayCols, false);
            }
            if (g_sim.plow.active && g_sim.plow.x > -205.0f) {
                D2D1::Matrix3x2F oldPlowTf{};
                ctx->GetTransform(&oldPlowTf);
                const float plowMid = g_sim.plow.x + 40.0f;
                ctx->SetTransform(
                    D2D1::Matrix3x2F::Translation(-plowMid, -ty) *
                    D2D1::Matrix3x2F::Scale(aspectX, 1.0f) *
                    D2D1::Matrix3x2F::Translation(plowMid, ty) * oldPlowTf);
                DrawSnowplow(ctx, br, g_sim.plow.x, ty, cfg.snowplowSkin);
                ctx->SetTransform(oldPlowTf);
            }
        }

        // 4. Soft falling flakes (radial discs + exposure motion streaks + foreground bokeh)
        ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        ID2D1StrokeStyle* rStroke = g_sim.gpu.roundStroke.Get();
        auto drawFlake = [&](const Snowflake& f) {
            const float rad = f.size * 0.5f;
            if (f.size <= 2.4f && f.soft <= 0.45f) {
                br->SetColor(D2D1::ColorF(0.95f, 0.98f, 1.0f, f.alpha * 0.92f));
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(f.x, f.y), rad * aspectX, rad), br);
                return;
            }
            const float tx = f.vx * 0.017f;
            const float ty = f.vy * 0.017f;
            const float tlen = std::hypot(tx, ty);
            const float smear = std::min(tlen, f.size * (f.lump > 0.0f ? 1.2f : 2.0f));
            const float aBase = f.alpha * std::min(f.size * 0.5f, 1.0f) * f.size / std::max(f.size + smear * 0.6f, 0.1f);

            // Cool ice-blue soft halo / bokeh feathering
            if (f.soft > 0.45f || f.size > 3.0f) {
                br->SetColor(D2D1::ColorF(0.62f, 0.67f, 0.77f, aBase * (0.24f + f.soft * 0.22f)));
                if (smear > 0.6f && tlen > 0.01f && rStroke) {
                    const float sx = tx * (smear / tlen);
                    const float sy = ty * (smear / tlen);
                    ctx->DrawLine(D2D1::Point2F(f.x - sx, f.y - sy), D2D1::Point2F(f.x, f.y),
                                  br, rad * aspectX * (2.2f + f.soft * 0.7f), rStroke);
                } else {
                    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(f.x, f.y), rad * aspectX * (1.25f + f.soft * 0.4f), rad * (1.25f + f.soft * 0.4f)), br);
                }
            }

            // Motion-streaked body or soft core
            br->SetColor(D2D1::ColorF(0.955f, 0.970f, 0.992f, aBase));
            if (smear > 0.6f && tlen > 0.01f && rStroke) {
                const float sx = tx * (smear / tlen);
                const float sy = ty * (smear / tlen);
                ctx->DrawLine(D2D1::Point2F(f.x - sx * 0.85f, f.y - sy * 0.85f),
                              D2D1::Point2F(f.x, f.y), br, rad * aspectX * 1.85f, rStroke);
            }
            // Bright leading head core
            br->SetColor(D2D1::ColorF(0.985f, 0.992f, 1.0f, std::min(1.0f, aBase * 1.1f)));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(f.x, f.y), rad * aspectX * 0.92f, rad * 0.92f), br);
        };
        if (cfg.snowEnabled) {
            for (const auto& f : g_sim.flakes) drawFlake(f);
        }
        for (const auto& b : g_sim.burstFlakes) drawFlake(b);

        // Rising expanding powder motes
        for (const auto& m : g_sim.motes) {
            const float prog = std::clamp(m.age / std::max(0.05f, m.life), 0.0f, 1.0f);
            const float fade = std::min(m.age / 0.06f, 1.0f) * std::pow(1.0f - prog, 1.5f);
            const float curR = m.size * (0.5f + 0.5f * prog);
            br->SetColor(D2D1::ColorF(0.92f, 0.95f, 0.99f, m.alpha * fade));
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(m.x, m.y), curR * aspectX, curR), br);
        }
    }

    // 4. Top garland (can stay inside desktop mask or draw above apps depending on garlandOverApps)
    if (cfg.garlandMode > 0) {
        if (maskGarland) pushDesktopMask();
        else popDesktopMask();
        ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DrawGarland(ctx, factory, br, cfg, static_cast<float>(g_sim.scrW));
    }
    popDesktopMask();

    HRESULT hr = ctx->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        InvalidateCachedOverlayGeos();
        g_sim.gpu.Cleanup();
        return;
    }
    hr = g_sim.gpu.swapChain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        InvalidateCachedOverlayGeos();
        g_sim.gpu.Cleanup();
    }
}

// ---------------------------------------------------------------------------
// Desktop New Year Widget Renderer
// ---------------------------------------------------------------------------
const wchar_t* RussianDaysWord(int days) {
    int m100 = days % 100;
    int m10 = days % 10;
    if (m100 >= 11 && m100 <= 14) return L"дней";
    if (m10 == 1) return L"день";
    if (m10 >= 2 && m10 <= 4) return L"дня";
    return L"дней";
}

void ComputeCountdown(int& days, int& hours, int& mins, int& secs, int& targetYear,
                      SYSTEMTIME& nowLocal, bool& isJan1) {
    GetLocalTime(&nowLocal);
    isJan1 = (nowLocal.wMonth == 1 && nowLocal.wDay == 1);
    targetYear = nowLocal.wYear + 1;

    SYSTEMTIME ny{};
    ny.wYear = static_cast<WORD>(targetYear);
    ny.wMonth = 1;
    ny.wDay = 1;

    FILETIME ftNow{}, ftNy{};
    SystemTimeToFileTime(&nowLocal, &ftNow);
    SystemTimeToFileTime(&ny, &ftNy);
    ULARGE_INTEGER uNow{}, uNy{};
    uNow.LowPart = ftNow.dwLowDateTime; uNow.HighPart = ftNow.dwHighDateTime;
    uNy.LowPart = ftNy.dwLowDateTime; uNy.HighPart = ftNy.dwHighDateTime;
    uint64_t diffSec = (uNy.QuadPart > uNow.QuadPart) ? ((uNy.QuadPart - uNow.QuadPart) / 10000000ULL) : 0ULL;

    days = static_cast<int>(diffSec / 86400ULL);
    diffSec %= 86400ULL;
    hours = static_cast<int>(diffSec / 3600ULL);
    diffSec %= 3600ULL;
    mins = static_cast<int>(diffSec / 60ULL);
    secs = static_cast<int>(diffSec % 60ULL);
}

D2D1_COLOR_F AccentForWidget(int accentId) {
    return NexusTheme::ResolveWidgetAccentColor(
        accentId, NexusTheme::g_activeThemeId.load(std::memory_order_relaxed));
}

int SlotIndexForHwnd(HWND hwnd) {
    for (int i = 0; i < kWidgetCount; ++i) {
        if (g_widgetHwnds[i] == hwnd) return i;
    }
    return -1;
}

static bool DecodeCoverBytesPbgra(const uint8_t* data, size_t len, uint32_t maxDim,
                                  uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outPx,
                                  D2D1_COLOR_F& outAccent) {
    outW = 0; outH = 0; outPx.clear();
    if (!data || len == 0 || len > (16ULL << 20)) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(reinterpret_cast<const BYTE*>(data)), static_cast<DWORD>(len)))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || !dec) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return false;

    ComPtr<IWICBitmapSource> src = frame;
    UINT tw = w, th = h;
    if (std::max(w, h) > maxDim && maxDim > 0) {
        double sc = static_cast<double>(maxDim) / std::max(w, h);
        tw = std::max<UINT>(1U, static_cast<UINT>(std::lround(w * sc)));
        th = std::max<UINT>(1U, static_cast<UINT>(std::lround(h * sc)));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(frame.Get(), tw, th, WICBitmapInterpolationModeFant))) {
            src = scaler;
        } else {
            tw = w; th = h;
        }
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    outPx.resize(static_cast<size_t>(tw) * th * 4U);
    if (FAILED(conv->CopyPixels(nullptr, tw * 4U, static_cast<UINT>(outPx.size()), outPx.data()))) return false;
    outW = tw; outH = th;

    // Dominant cover accent color (exact LiquidDesktop 8x8 saturation-weighted average)
    float sR = 0.0f, sG = 0.0f, sB = 0.0f, sumW = 0.0f;
    for (uint32_t by = 0; by < 8; ++by) {
        for (uint32_t bx = 0; bx < 8; ++bx) {
            uint32_t x0 = (bx * tw) / 8, x1 = std::max(x0 + 1, ((bx + 1) * tw) / 8);
            uint32_t y0 = (by * th) / 8, y1 = std::max(y0 + 1, ((by + 1) * th) / 8);
            float aR = 0, aG = 0, aB = 0, k = 0;
            uint32_t sx = std::max<uint32_t>(1, (x1 - x0) / 8), sy = std::max<uint32_t>(1, (y1 - y0) / 8);
            for (uint32_t y = y0; y < y1; y += sy) {
                for (uint32_t x = x0; x < x1; x += sx) {
                    size_t idx = (static_cast<size_t>(std::min(y, th - 1)) * tw + std::min(x, tw - 1)) * 4U;
                    aB += outPx[idx + 0];
                    aG += outPx[idx + 1];
                    aR += outPx[idx + 2];
                    k += 1.0f;
                }
            }
            if (k > 0.0f) {
                aR /= k; aG /= k; aB /= k;
                float hi = std::max({aR, aG, aB}), lo = std::min({aR, aG, aB});
                float wt = std::max(30.0f, (hi > 0.0f) ? ((hi - lo) / hi * 255.0f) : 0.0f);
                sR += aR * wt; sG += aG * wt; sB += aB * wt;
                sumW += wt;
            }
        }
    }
    if (sumW > 0.0f) {
        outAccent = D2D1::ColorF((sR / sumW) / 255.0f, (sG / sumW) / 255.0f, (sB / sumW) / 255.0f, 1.0f);
    }
    return true;
}

static std::wstring IdentifyMediaSource(std::wstring id, std::wstring& outName) {
    for (auto& ch : id) ch = static_cast<wchar_t>(towlower(ch));
    if (id.find(L"spotify") != std::wstring::npos) { outName = L"Spotify"; return L"spotify"; }
    if (id.find(L"yandex") != std::wstring::npos) { outName = L"Яндекс Музыка"; return L"yandex"; }
    if (id.find(L"youtube") != std::wstring::npos) { outName = L"YouTube Music"; return L"ytmusic"; }
    if (id.find(L"soundcloud") != std::wstring::npos) { outName = L"SoundCloud"; return L"soundcloud"; }
    if (id.find(L"chrome") != std::wstring::npos) { outName = L"Chrome"; return L"browser"; }
    if (id.find(L"msedge") != std::wstring::npos || id.find(L"edge") != std::wstring::npos) { outName = L"Edge"; return L"browser"; }
    if (id.find(L"firefox") != std::wstring::npos) { outName = L"Firefox"; return L"browser"; }
    if (id.find(L"opera") != std::wstring::npos) { outName = L"Opera"; return L"browser"; }
    if (id.find(L"telegram") != std::wstring::npos) { outName = L"Telegram"; return L"other"; }
    if (id.find(L"vlc") != std::wstring::npos) { outName = L"VLC"; return L"other"; }
    if (id.find(L"foobar") != std::wstring::npos) { outName = L"foobar2000"; return L"other"; }
    if (id.find(L"aimp") != std::wstring::npos) { outName = L"AIMP"; return L"other"; }
    outName = L"Медиаплеер";
    return L"other";
}

void PollGsmtcMediaSnapshot() {
    MediaNowPlaying next{};
    auto& cur = g_sim.desk.media;
    try {
        using namespace winrt::Windows::Media::Control;
        auto mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        if (mgr) {
            auto sessions = mgr.GetSessions();
            GlobalSystemMediaTransportControlsSession session{nullptr};
            bool bestPlaying = false;
            auto curSess = mgr.GetCurrentSession();
            uint32_t sc = sessions ? sessions.Size() : 0;
            for (uint32_t i = 0; i < sc; ++i) {
                auto s = sessions.GetAt(i);
                auto pb = s.GetPlaybackInfo();
                bool on = pb && pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                if (!session || (on && !bestPlaying) || (on == bestPlaying && curSess && s.SourceAppUserModelId() == curSess.SourceAppUserModelId())) {
                    session = s;
                    bestPlaying = on;
                }
            }
            if (!session) session = curSess;
            if (session) {
                auto pb = session.GetPlaybackInfo();
                auto props = session.TryGetMediaPropertiesAsync().get();
                auto tl = session.GetTimelineProperties();
                next.playing = (pb && pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                if (props) {
                    next.title = props.Title().c_str();
                    next.artist = props.Artist().c_str();
                    if (next.artist.size() > 8 && next.artist.rfind(L" - Topic") == next.artist.size() - 8) {
                        next.artist.resize(next.artist.size() - 8);
                    }
                }
                next.source = IdentifyMediaSource(session.SourceAppUserModelId().c_str(), next.appName);
                next.active = !next.title.empty() || next.playing;
                if (next.title.empty() && next.active) next.title = next.appName;

                if (pb) {
                    if (auto ctrls = pb.Controls()) {
                        next.canSeek = ctrls.IsPlaybackPositionEnabled();
                        next.canShuffle = ctrls.IsShuffleEnabled();
                        next.canRepeat = ctrls.IsRepeatEnabled();
                    }
                    if (auto sh = pb.IsShuffleActive()) next.shuffle = sh.Value();
                    if (auto rp = pb.AutoRepeatMode()) next.repeat = static_cast<int>(rp.Value());
                }
                if (tl) {
                    next.duration = std::max(0.0, static_cast<double>(tl.EndTime().count()) / 1e7);
                    double pos = std::max(0.0, static_cast<double>(tl.Position().count()) / 1e7);
                    if (next.playing) {
                        FILETIME ft{};
                        GetSystemTimeAsFileTime(&ft);
                        ULARGE_INTEGER ui{};
                        ui.LowPart = ft.dwLowDateTime;
                        ui.HighPart = ft.dwHighDateTime;
                        int64_t lut = tl.LastUpdatedTime().time_since_epoch().count();
                        double passed = static_cast<double>(static_cast<int64_t>(ui.QuadPart) - lut) / 1e7;
                        if (passed > 0.0 && passed <= next.duration + 5.0) pos += passed;
                    }
                    next.position = (next.duration > 0.0) ? std::min(pos, next.duration) : pos;
                }

                next.songKey = next.title + L"\x1F" + next.artist;
                static std::wstring s_attemptedCoverKey;
                if (next.songKey == cur.songKey && !cur.coverPbgra.empty()) {
                    next.coverW = cur.coverW;
                    next.coverH = cur.coverH;
                    next.coverPbgra = std::move(cur.coverPbgra);
                    next.coverAccent = cur.coverAccent;
                    next.coverSeq = cur.coverSeq;
                } else if (next.songKey == s_attemptedCoverKey) {
                    next.coverSeq = cur.coverSeq;
                } else {
                    s_attemptedCoverKey = next.songKey;
                    next.coverSeq = cur.coverSeq + 1;
                    if (props) {
                        try {
                            if (auto thumb = props.Thumbnail()) {
                                auto strm = thumb.OpenReadAsync().get();
                                uint64_t sz = strm ? strm.Size() : 0;
                                if (sz > 0 && sz <= (16ULL << 20)) {
                                    auto reader = winrt::Windows::Storage::Streams::DataReader(strm.GetInputStreamAt(0));
                                    uint32_t loaded = reader.LoadAsync(static_cast<uint32_t>(sz)).get();
                                    std::vector<uint8_t> raw(loaded);
                                    reader.ReadBytes(raw);
                                    DecodeCoverBytesPbgra(raw.data(), raw.size(), 160,
                                                          next.coverW, next.coverH, next.coverPbgra, next.coverAccent);
                                }
                            }
                        } catch (...) {}
                    }
                }
            }
        }
    } catch (...) {
        next.active = false;
    }
    g_sim.desk.media = std::move(next);
}

void SendGsmtcCommand(int cmd, double arg = 0.0) {
    try {
        using namespace winrt::Windows::Media::Control;
        auto mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        if (!mgr) return;
        auto sessions = mgr.GetSessions();
        GlobalSystemMediaTransportControlsSession session{nullptr};
        bool bestPlaying = false;
        auto curSess = mgr.GetCurrentSession();
        uint32_t sc = sessions ? sessions.Size() : 0;
        for (uint32_t i = 0; i < sc; ++i) {
            auto s = sessions.GetAt(i);
            auto pb = s.GetPlaybackInfo();
            bool on = pb && pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
            if (!session || (on && !bestPlaying) || (on == bestPlaying && curSess && s.SourceAppUserModelId() == curSess.SourceAppUserModelId())) {
                session = s;
                bestPlaying = on;
            }
        }
        if (!session) session = curSess;
        if (!session) return;
        if (cmd == 0) session.TrySkipPreviousAsync().get();
        else if (cmd == 1) session.TryTogglePlayPauseAsync().get();
        else if (cmd == 2) session.TrySkipNextAsync().get();
        else if (cmd == 3) session.TryChangePlaybackPositionAsync(static_cast<int64_t>(arg * 1e7)).get();
        else if (cmd == 4) session.TryChangeShuffleActiveAsync(arg > 0.5).get();
        else if (cmd == 5) session.TryChangeAutoRepeatModeAsync(static_cast<winrt::Windows::Media::MediaPlaybackAutoRepeatMode>(static_cast<int>(arg))).get();
        PollGsmtcMediaSnapshot();
    } catch (...) {}
}

void SaveWidgetPos(int slot, int x, int y) {
    const wchar_t* kx = L"nyWidgetX";
    const wchar_t* ky = L"nyWidgetY";
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        switch (slot) {
        case 0: g_cfg.nyWidgetX = x; g_cfg.nyWidgetY = y; kx = L"nyWidgetX"; ky = L"nyWidgetY"; break;
        case 1: g_cfg.pcWidgetX = x; g_cfg.pcWidgetY = y; kx = L"pcWidgetX"; ky = L"pcWidgetY"; break;
        case 2: g_cfg.batWidgetX = x; g_cfg.batWidgetY = y; kx = L"batWidgetX"; ky = L"batWidgetY"; break;
        case 3: g_cfg.mediaWidgetX = x; g_cfg.mediaWidgetY = y; kx = L"mediaWidgetX"; ky = L"mediaWidgetY"; break;
        case 4: g_cfg.clipWidgetX = x; g_cfg.clipWidgetY = y; kx = L"clipWidgetX"; ky = L"clipWidgetY"; break;
        case 5: g_cfg.netWidgetX = x; g_cfg.netWidgetY = y; kx = L"netWidgetX"; ky = L"netWidgetY"; break;
        case 6: g_cfg.weatherWidgetX = x; g_cfg.weatherWidgetY = y; kx = L"weatherWidgetX"; ky = L"weatherWidgetY"; break;
        case 7: g_cfg.sysWidgetX = x; g_cfg.sysWidgetY = y; kx = L"sysWidgetX"; ky = L"sysWidgetY"; break;
        case 8: g_cfg.folderWidgetX = x; g_cfg.folderWidgetY = y; kx = L"folderWidgetX"; ky = L"folderWidgetY"; break;
        case 9: g_cfg.quickWidgetX = x; g_cfg.quickWidgetY = y; kx = L"quickWidgetX"; ky = L"quickWidgetY"; break;
        case 10: g_cfg.folderExtraX[0] = x; g_cfg.folderExtraY[0] = y; kx = L"folder1X"; ky = L"folder1Y"; break;
        case 11: g_cfg.folderExtraX[1] = x; g_cfg.folderExtraY[1] = y; kx = L"folder2X"; ky = L"folder2Y"; break;
        case 12: g_cfg.folderExtraX[2] = x; g_cfg.folderExtraY[2] = y; kx = L"folder3X"; ky = L"folder3Y"; break;
        default: break;
        }
    }
    AppSetStringSetting(kx, std::to_wstring(x));
    AppSetStringSetting(ky, std::to_wstring(y));
}

void SampleNetworkSpeed(ULONGLONG nowMs) {
    if (g_sim.desk.net.prevTickMs != 0 && (nowMs - g_sim.desk.net.prevTickMs) < 950) return;
    PMIB_IF_TABLE2 tbl = nullptr;
    if (GetIfTable2(&tbl) != NO_ERROR || !tbl) return;

    bool hasHwUp = false;
    for (ULONG i = 0; i < tbl->NumEntries; ++i) {
        const auto& row = tbl->Table[i];
        if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK || row.Type == IF_TYPE_TUNNEL ||
            row.InterfaceAndOperStatusFlags.FilterInterface || row.OperStatus != IfOperStatusUp) continue;
        if (row.InterfaceAndOperStatusFlags.HardwareInterface) {
            hasHwUp = true;
            break;
        }
    }

    static std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> s_prevByLuid;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> curByLuid;
    uint64_t dIn = 0, dOut = 0;
    bool haveAnyDelta = false;
    for (ULONG i = 0; i < tbl->NumEntries; ++i) {
        const auto& row = tbl->Table[i];
        if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK || row.Type == IF_TYPE_TUNNEL ||
            row.InterfaceAndOperStatusFlags.FilterInterface || row.OperStatus != IfOperStatusUp) continue;
        if (hasHwUp && !row.InterfaceAndOperStatusFlags.HardwareInterface) continue;
        const uint64_t luid = static_cast<uint64_t>(row.InterfaceLuid.Value);
        curByLuid[luid] = {row.InOctets, row.OutOctets};
        auto it = s_prevByLuid.find(luid);
        if (it != s_prevByLuid.end()) {
            haveAnyDelta = true;
            if (row.InOctets >= it->second.first) dIn += (row.InOctets - it->second.first);
            if (row.OutOctets >= it->second.second) dOut += (row.OutOctets - it->second.second);
        }
    }
    FreeMibTable(tbl);
    s_prevByLuid.swap(curByLuid);

    auto& net = g_sim.desk.net;
    if (net.prevTickMs > 0 && nowMs > net.prevTickMs && haveAnyDelta) {
        float dtSec = std::max(0.05f, static_cast<float>(nowMs - net.prevTickMs) / 1000.0f);
        float dBps = static_cast<float>(dIn) / dtSec;
        float uBps = static_cast<float>(dOut) / dtSec;
        net.downMbps = dBps * 8.0f / 1000000.0f;
        net.upMbps = uBps * 8.0f / 1000000.0f;
        for (int k = 0; k < NetworkLiveStats::kHistN - 1; ++k) {
            net.downBps[k] = net.downBps[k + 1];
            net.upBps[k] = net.upBps[k + 1];
        }
        net.downBps[NetworkLiveStats::kHistN - 1] = dBps;
        net.upBps[NetworkLiveStats::kHistN - 1] = uBps;
        if (net.histCount < NetworkLiveStats::kHistN) ++net.histCount;
    }
    net.prevTickMs = nowMs;
}

int FolderCategoryForSlot(int slot) {
    if (slot == 8) return 0;
    if (slot == 10) return 1;
    if (slot == 11) return 2;
    if (slot == 12) return 3;
    return -1;
}

const wchar_t* CategoryFolderSlug(int cat) {
    switch (cat) {
    case 0: return L"Games";
    case 1: return L"Social";
    case 2: return L"Tools";
    default: return L"Other";
    }
}

const wchar_t* CategoryDisplayTitle(int cat) {
    switch (cat) {
    case 0: return L"Игры";
    case 1: return L"Общение и Сеть";
    case 2: return L"Работа и Утилиты";
    default: return L"Прочее";
    }
}

std::wstring ToLowerW(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
    return s;
}

std::wstring StripShortcutExt(std::wstring nm) {
    if (nm.size() > 4 && (_wcsicmp(nm.c_str() + nm.size() - 4, L".lnk") == 0 ||
                          _wcsicmp(nm.c_str() + nm.size() - 4, L".exe") == 0 ||
                          _wcsicmp(nm.c_str() + nm.size() - 4, L".url") == 0)) {
        nm.resize(nm.size() - 4);
    }
    return nm;
}

std::wstring GetUserDesktopDir() {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
        std::wstring out(p);
        CoTaskMemFree(p);
        return out;
    }
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, SHGFP_TYPE_CURRENT, buf)) && buf[0]) {
        return buf;
    }
    return L"";
}

std::wstring GetFolderStoreRoot() {
    wchar_t buf[MAX_PATH]{};
    std::wstring base;
    if (GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH) > 0 && buf[0]) {
        base = buf;
    } else if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, buf)) && buf[0]) {
        base = buf;
    }
    if (base.empty()) return L"";
    return base + L"\\.nexusflow\\desktop_folders";
}

bool HasShortcutExtLower(const std::wstring& lower) {
    const size_t n = lower.size();
    return (n > 4 && (lower.compare(n - 4, 4, L".lnk") == 0 || lower.compare(n - 4, 4, L".url") == 0));
}

bool ShouldSkipDesktopShortcut(const std::wstring& fileName, DWORD attrs) {
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) return true;
    const std::wstring lo = ToLowerW(fileName);
    if (lo == L"desktop.ini") return true;
    if (!HasShortcutExtLower(lo)) return true;
    if (lo.find(L"nexusflow") != std::wstring::npos) return true;
    return false;
}

std::wstring ExtractShortcutTargetLower(const std::wstring& fullPath) {
    const std::wstring lo = ToLowerW(fullPath);
    if (lo.size() > 4 && lo.compare(lo.size() - 4, 4, L".url") == 0) {
        wchar_t urlBuf[1024]{};
        GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", urlBuf, 1024, fullPath.c_str());
        return ToLowerW(urlBuf);
    }
    if (lo.size() > 4 && lo.compare(lo.size() - 4, 4, L".lnk") == 0) {
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool uninit = (hrCo == S_OK || hrCo == S_FALSE);
        std::wstring combined;
        {
            ComPtr<IShellLinkW> sl;
            if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) && sl) {
                ComPtr<IPersistFile> pf;
                if (SUCCEEDED(sl.As(&pf)) && pf && SUCCEEDED(pf->Load(fullPath.c_str(), STGM_READ))) {
                    wchar_t tgt[MAX_PATH]{};
                    wchar_t args[512]{};
                    sl->GetPath(tgt, MAX_PATH, nullptr, SLGP_RAWPATH);
                    sl->GetArguments(args, 512);
                    if (tgt[0]) combined += tgt;
                    if (args[0]) { combined += L" "; combined += args; }
                }
            }
        }
        if (uninit) CoUninitialize();
        return ToLowerW(combined);
    }
    return L"";
}

int ClassifyDesktopShortcut(const std::wstring& fileName, const std::wstring& fullPath) {
    std::wstring hay = ToLowerW(fileName);
    const std::wstring tgt = ExtractShortcutTargetLower(fullPath);
    if (!tgt.empty()) hay += L" " + tgt;

    static constexpr const wchar_t* kGameKw[] = {
        L"steam", L"epicgames", L"epic games", L"uplay", L"ubisoft", L"origin",
        L"ea app", L"ea desktop", L"battle.net", L"blizzard", L"riot", L"valorant",
        L"league of legends", L"minecraft", L"roblox", L"genshin", L"honkai", L"zenless",
        L"cs2", L"csgo", L"counter-strike", L"dota", L"gta", L"cyberpunk", L"witcher",
        L"fortnite", L"faceit", L"gog galaxy", L"rockstar", L"wargaming", L"lesta",
        L"tanks", L"warframe", L"apex", L"pubg", L"overwatch", L"osu", L"tlauncher",
        L"prism", L"curseforge", L"playnite", L"\\games\\", L"steamapps", L"rungameid"
    };
    for (const wchar_t* kw : kGameKw) {
        if (hay.find(kw) != std::wstring::npos) return 0;
    }

    static constexpr const wchar_t* kSocialKw[] = {
        L"discord", L"telegram", L"whatsapp", L"viber", L"skype", L"zoom", L"teams",
        L"slack", L"chrome", L"firefox", L"opera", L"yandex", L"browser", L"edge",
        L"brave", L"vivaldi", L"tor ", L"spotify", L"music", L"itunes", L"twitch",
        L"obs", L"vk", L"mail", L"thunderbird", L"outlook", L"http://", L"https://"
    };
    for (const wchar_t* kw : kSocialKw) {
        if (hay.find(kw) != std::wstring::npos) return 1;
    }

    static constexpr const wchar_t* kToolKw[] = {
        L"code", L"vscode", L"visual studio", L"pycharm", L"intellij", L"clion",
        L"webstorm", L"rider", L"git", L"github", L"terminal", L"powershell", L"cmd",
        L"notepad", L"sublime", L"word", L"excel", L"powerpoint", L"libreoffice",
        L"photoshop", L"illustrator", L"premiere", L"after effects", L"blender", L"figma",
        L"davinci", L"vegas", L"audacity", L"7-zip", L"winrar", L"everything", L"wiztree",
        L"cpuz", L"cpu-z", L"gpuz", L"gpu-z", L"hwinfo", L"afterburner", L"rivatuner",
        L"nvidia", L"geforce", L"amd", L"adrenalin", L"ccleaner", L"rufus",
        L"qbittorrent", L"utorrent", L"torrent", L"vmware", L"virtualbox", L"docker",
        L"postman", L"winscp", L"putty", L"filezilla", L"anydesk", L"teamviewer",
        L"rustdesk", L"antigravity", L"cursor", L"calc", L"paint"
    };
    for (const wchar_t* kw : kToolKw) {
        if (hay.find(kw) != std::wstring::npos) return 2;
    }
    return 3;
}

std::wstring MakeUniqueDestPath(const std::wstring& dir, const std::wstring& fileName) {
    std::wstring cand = dir + L"\\" + fileName;
    if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    size_t dot = fileName.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring::npos) ? fileName.substr(0, dot) : fileName;
    std::wstring ext = (dot != std::wstring::npos) ? fileName.substr(dot) : L"";
    for (int n = 2; n < 1000; ++n) {
        cand = dir + L"\\" + stem + L"_" + std::to_wstring(n) + ext;
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    }
    return cand;
}

struct FolderManifestEntry {
    std::wstring stored;
    std::wstring original;
};

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], len);
    return out;
}

std::vector<FolderManifestEntry> LoadFolderManifest(const std::wstring& manifestPath) {
    std::vector<FolderManifestEntry> out;
    HANDLE h = CreateFileW(manifestPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER sz{};
    std::string raw;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 4 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(sz.QuadPart));
        DWORD rd = 0;
        ReadFile(h, &raw[0], static_cast<DWORD>(raw.size()), &rd, nullptr);
        raw.resize(rd);
    }
    CloseHandle(h);
    std::wstring w = Utf8ToWide(raw);
    size_t pos = 0;
    while (pos < w.size()) {
        size_t eol = w.find(L'\n', pos);
        std::wstring line = (eol == std::wstring::npos) ? w.substr(pos) : w.substr(pos, eol - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        size_t bar = line.find(L'|');
        if (bar != std::wstring::npos && bar > 0 && bar + 1 < line.size()) {
            out.push_back({line.substr(0, bar), line.substr(bar + 1)});
        }
        if (eol == std::wstring::npos) break;
        pos = eol + 1;
    }
    return out;
}

void SaveFolderManifest(const std::wstring& manifestPath, const std::vector<FolderManifestEntry>& entries) {
    std::string raw;
    for (const auto& e : entries) {
        raw += WideToUtf8(e.stored) + "|" + WideToUtf8(e.original) + "\n";
    }
    HANDLE h = CreateFileW(manifestPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        if (!raw.empty()) WriteFile(h, raw.data(), static_cast<DWORD>(raw.size()), &wr, nullptr);
        CloseHandle(h);
    }
}

std::vector<FolderItemEntry> ScanCategoryFolder(int cat) {
    std::vector<FolderItemEntry> out;
    const std::wstring root = GetFolderStoreRoot();
    if (root.empty() || cat < 0 || cat > 3) return out;
    const std::wstring dir = root + L"\\" + CategoryFolderSlug(cat);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        if (_wcsicmp(fd.cFileName, L"desktop.ini") == 0) continue;
        out.push_back({StripShortcutExt(fd.cFileName), dir + L"\\" + fd.cFileName});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const FolderItemEntry& a, const FolderItemEntry& b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return out;
}

bool AnyCategoryHasItems() {
    const std::wstring root = GetFolderStoreRoot();
    if (root.empty()) return false;
    for (int cat = 0; cat < 4; ++cat) {
        const std::wstring dir = root + L"\\" + CategoryFolderSlug(cat);
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        bool found = false;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                _wcsicmp(fd.cFileName, L"desktop.ini") != 0) {
                found = true;
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        if (found) return true;
    }
    return false;
}

bool EnsurePlainFile(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    if ((a & FILE_ATTRIBUTE_ENCRYPTED) != 0) {
        DecryptFileW(path.c_str(), 0);
        a = GetFileAttributesW(path.c_str());
    }
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_ENCRYPTED) == 0;
}

ComPtr<ID2D1Bitmap> CreateBitmapFromHIconWithSpan(ID2D1DCRenderTarget* rt, HICON hIcon, int* outMaxSpan = nullptr) {
    if (outMaxSpan) *outMaxSpan = 0;
    if (!rt || !hIcon) return nullptr;
    ICONINFO ii{};
    if (!GetIconInfo(hIcon, &ii)) return nullptr;
    HBITMAP hBm = ii.hbmColor ? ii.hbmColor : ii.hbmMask;
    BITMAP bm{};
    ComPtr<ID2D1Bitmap> out;
    if (hBm && GetObjectW(hBm, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
        const int w = bm.bmWidth;
        const int h = (ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2);
        if (w > 0 && h > 0) {
            std::vector<uint32_t> px(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
            std::vector<uint32_t> maskPx;
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            HDC hdc = GetDC(nullptr);
            if (hdc) {
                if (ii.hbmColor) {
                    GetDIBits(hdc, ii.hbmColor, 0, static_cast<UINT>(h), px.data(), &bi, DIB_RGB_COLORS);
                }
                bool hasAlpha = false;
                for (uint32_t v : px) {
                    if ((v >> 24) != 0) { hasAlpha = true; break; }
                }
                if (!hasAlpha && ii.hbmMask) {
                    maskPx.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
                    GetDIBits(hdc, ii.hbmMask, 0, static_cast<UINT>(h), maskPx.data(), &bi, DIB_RGB_COLORS);
                    for (size_t i = 0; i < px.size(); ++i) {
                        uint8_t m = static_cast<uint8_t>(maskPx[i] & 0xFF);
                        px[i] = (m == 0) ? (0xFF000000u | (px[i] & 0x00FFFFFFu)) : 0u;
                    }
                }
                ReleaseDC(nullptr, hdc);

                int x0 = w, y0 = h, x1 = -1, y1 = -1;
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        uint32_t& v = px[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
                        uint32_t a = (v >> 24) & 0xFF;
                        if (a > 8) {
                            x0 = std::min(x0, x); y0 = std::min(y0, y);
                            x1 = std::max(x1, x); y1 = std::max(y1, y);
                        }
                        if (a == 0) { v = 0; continue; }
                        if (a == 255) continue;
                        uint32_t r = (((v >> 16) & 0xFF) * a + 127) / 255;
                        uint32_t g = (((v >> 8) & 0xFF) * a + 127) / 255;
                        uint32_t b = ((v & 0xFF) * a + 127) / 255;
                        v = (a << 24) | (r << 16) | (g << 8) | b;
                    }
                }
                if (x1 >= x0 && y1 >= y0) {
                    if (outMaxSpan) *outMaxSpan = std::max(x1 - x0 + 1, y1 - y0 + 1);
                    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                        96.0f, 96.0f);
                    rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)),
                                     px.data(), static_cast<UINT32>(w * 4), props, out.GetAddressOf());
                }
            }
        }
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return out;
}

ComPtr<ID2D1Bitmap> LoadImageFileAsBitmap(ID2D1DCRenderTarget* rt, const std::wstring& path) {
    if (!rt || path.empty()) return nullptr;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) return nullptr;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) || !dec) return nullptr;
    UINT fc = 0;
    dec->GetFrameCount(&fc);
    ComPtr<IWICBitmapFrameDecode> bestFrame;
    UINT bestArea = 0;
    for (UINT i = 0; i < fc; ++i) {
        ComPtr<IWICBitmapFrameDecode> f;
        if (SUCCEEDED(dec->GetFrame(i, &f)) && f) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(f->GetSize(&w, &h)) && w * h > bestArea) {
                bestArea = w * h;
                bestFrame = f;
            }
        }
    }
    if (!bestFrame) return nullptr;
    UINT w = 0, h = 0;
    bestFrame->GetSize(&w, &h);
    if (w == 0 || h == 0) return nullptr;
    UINT tw = w, th = h;
    if (std::max(w, h) > 128) {
        float sc = 128.0f / static_cast<float>(std::max(w, h));
        tw = std::max<UINT>(1, static_cast<UINT>(std::lround(w * sc)));
        th = std::max<UINT>(1, static_cast<UINT>(std::lround(h * sc)));
    }
    ComPtr<IWICBitmapSource> src = bestFrame;
    if (tw != w || th != h) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(bestFrame.Get(), tw, th, WICBitmapInterpolationModeFant))) {
            src = scaler;
        }
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return nullptr;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return nullptr;
    std::vector<uint8_t> px(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4);
    if (FAILED(conv->CopyPixels(nullptr, tw * 4, static_cast<UINT>(px.size()), px.data()))) return nullptr;
    ComPtr<ID2D1Bitmap> bmp;
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    rt->CreateBitmap(D2D1::SizeU(tw, th), px.data(), tw * 4, props, bmp.GetAddressOf());
    return bmp;
}

ComPtr<ID2D1Bitmap> LoadIconFromSpec(ID2D1DCRenderTarget* rt, const std::wstring& file, int idx) {
    if (!rt || file.empty()) return nullptr;
    wchar_t expanded[MAX_PATH]{};
    ExpandEnvironmentStringsW(file.c_str(), expanded, MAX_PATH);
    std::wstring path = expanded[0] ? expanded : file;
    while (!path.empty() && (path.front() == L'"' || path.front() == L' ')) path.erase(path.begin());
    while (!path.empty() && (path.back() == L'"' || path.back() == L' ')) path.pop_back();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;

    std::wstring lo = ToLowerW(path);
    if (lo.size() > 4 && (lo.compare(lo.size() - 4, 4, L".ico") == 0 ||
                          lo.compare(lo.size() - 4, 4, L".png") == 0 ||
                          lo.compare(lo.size() - 4, 4, L".jpg") == 0 ||
                          lo.compare(lo.size() - 4, 4, L".bmp") == 0)) {
        if (auto bmp = LoadImageFileAsBitmap(rt, path)) return bmp;
    }
    HICON hIco = nullptr;
    if (SUCCEEDED(SHDefExtractIconW(path.c_str(), idx, 0, &hIco, nullptr, MAKELONG(128, 32))) && hIco) {
        auto bmp = CreateBitmapFromHIconWithSpan(rt, hIco);
        DestroyIcon(hIco);
        if (bmp) return bmp;
    }
    return nullptr;
}

ComPtr<ID2D1Bitmap> LoadUrlHighResIcon(ID2D1DCRenderTarget* rt, const std::wstring& urlPath) {
    wchar_t iconFile[MAX_PATH]{}, urlBuf[1024]{};
    GetPrivateProfileStringW(L"InternetShortcut", L"IconFile", L"", iconFile, MAX_PATH, urlPath.c_str());
    int iconIdx = GetPrivateProfileIntW(L"InternetShortcut", L"IconIndex", 0, urlPath.c_str());
    GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", urlBuf, 1024, urlPath.c_str());

    std::wstring fLo = ToLowerW(iconFile);
    if (iconFile[0] && fLo.rfind(L"http:", 0) != 0 && fLo.rfind(L"https:", 0) != 0 && fLo.rfind(L"\\\\", 0) != 0) {
        if (auto bmp = LoadIconFromSpec(rt, iconFile, iconIdx)) return bmp;
    }

    std::wstring u(urlBuf);
    size_t col = u.find(L':');
    if (col != std::wstring::npos && col > 0) {
        std::wstring sch = ToLowerW(u.substr(0, col));
        if (sch != L"http" && sch != L"https" && sch != L"file" && sch != L"ftp" && sch != L"mailto") {
            auto regStr = [&](const std::wstring& subKey) -> std::wstring {
                wchar_t val[512]{};
                DWORD sz = sizeof(val);
                if (RegGetValueW(HKEY_CLASSES_ROOT, subKey.c_str(), nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, val, &sz) == ERROR_SUCCESS) {
                    return val;
                }
                return {};
            };
            std::wstring di = regStr(sch + L"\\DefaultIcon");
            if (!di.empty()) {
                size_t comma = di.rfind(L',');
                int ix = 0;
                std::wstring p = di;
                if (comma != std::wstring::npos && comma + 1 < di.size()) {
                    ix = _wtoi(di.c_str() + comma + 1);
                    p = di.substr(0, comma);
                }
                if (auto bmp = LoadIconFromSpec(rt, p, ix)) return bmp;
            }
            std::wstring cmd = regStr(sch + L"\\shell\\open\\command");
            if (!cmd.empty()) {
                std::wstring exe;
                if (cmd.front() == L'"') {
                    size_t q2 = cmd.find(L'"', 1);
                    if (q2 != std::wstring::npos) exe = cmd.substr(1, q2 - 1);
                } else {
                    size_t sp = cmd.find(L' ');
                    exe = (sp != std::wstring::npos) ? cmd.substr(0, sp) : cmd;
                }
                if (auto bmp = LoadIconFromSpec(rt, exe, 0)) return bmp;
            }
        }
    }
    return nullptr;
}

ComPtr<ID2D1Bitmap> LoadHighResShellIcon(ID2D1DCRenderTarget* rt, const std::wstring& path) {
    if (!rt || path.empty()) return nullptr;
    std::wstring lo = ToLowerW(path);
    if (lo.size() > 4 && lo.compare(lo.size() - 4, 4, L".url") == 0) {
        if (auto bmp = LoadUrlHighResIcon(rt, path)) return bmp;
    }

    SHFILEINFOW sfi{};
    bool gotIdx = SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX) != 0;
    if (!gotIdx) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            gotIdx = SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_PIDL) != 0;
            CoTaskMemFree(pidl);
        }
    }

    if (gotIdx) {
        auto tryList = [&](int shilKind, int* outSpan) -> ComPtr<ID2D1Bitmap> {
            ComPtr<IImageList> il;
            if (FAILED(SHGetImageList(shilKind, IID_PPV_ARGS(&il))) || !il) return nullptr;
            HICON hIco = nullptr;
            if (FAILED(il->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hIco)) || !hIco) return nullptr;
            auto bmp = CreateBitmapFromHIconWithSpan(rt, hIco, outSpan);
            DestroyIcon(hIco);
            return bmp;
        };
        int jumboSpan = 0;
        ComPtr<ID2D1Bitmap> jumbo = tryList(SHIL_JUMBO, &jumboSpan);
        if (jumbo && jumboSpan >= 96) return jumbo;
        if (auto xl = tryList(SHIL_EXTRALARGE, nullptr)) return xl;
        if (jumbo) return jumbo;
    }

    if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
        auto bmp = CreateBitmapFromHIconWithSpan(rt, sfi.hIcon);
        DestroyIcon(sfi.hIcon);
        return bmp;
    }
    return nullptr;
}

ID2D1Bitmap* GetCachedShellIcon(std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap>>& cache,
                                ID2D1DCRenderTarget*& owner, ID2D1DCRenderTarget* rt, const std::wstring& path) {
    if (!rt || path.empty()) return nullptr;
    if (owner != rt) {
        cache.clear();
        owner = rt;
    }
    auto it = cache.find(path);
    if (it != cache.end()) return it->second.Get();
    ComPtr<ID2D1Bitmap> bmp = LoadHighResShellIcon(rt, path);
    cache.emplace(path, bmp);
    return bmp.Get();
}

ID2D1Bitmap* GetCachedShellIcon(WidgetSlotState& w, ID2D1DCRenderTarget* rt, const std::wstring& path) {
    return GetCachedShellIcon(w.folderIcons, w.iconRtOwner, rt, path);
}

void AddFilesToFolderSlot(int slot, const std::vector<std::wstring>& files) {
    if (files.empty()) return;
    const int targetCat = FolderCategoryForSlot(slot);
    if (targetCat < 0) return;
    const FestiveConfig cfg = GetFestiveConfigSnapshot();
    const std::wstring desktopDir = ToLowerW(GetUserDesktopDir());
    const std::wstring storeRoot = GetFolderStoreRoot();
    bool organizedAny = false;
    std::wstring added;
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        added = g_cfg.folderItems;
    }
    for (const auto& full : files) {
        if (full.empty()) continue;
        std::wstring fullLo = ToLowerW(full);
        size_t sl = full.find_last_of(L"\\/");
        std::wstring dirLo = (sl != std::wstring::npos) ? fullLo.substr(0, sl) : L"";
        std::wstring fname = (sl != std::wstring::npos && sl + 1 < full.size()) ? full.substr(sl + 1) : full;
        if (cfg.folderTakeFromDesktop && !desktopDir.empty() && dirLo == desktopDir && !storeRoot.empty() &&
            HasShortcutExtLower(fullLo) && fullLo.find(L"nexusflow") == std::wstring::npos) {
            std::lock_guard<std::mutex> fl(g_folderOpsMtx);
            const std::wstring destDir = storeRoot + L"\\" + CategoryFolderSlug(targetCat);
            SHCreateDirectoryExW(nullptr, destDir.c_str(), nullptr);
            std::wstring dest = MakeUniqueDestPath(destDir, fname);
            if (MoveFileExW(full.c_str(), dest.c_str(), MOVEFILE_COPY_ALLOWED)) {
                EnsurePlainFile(dest);
                const std::wstring manifestPath = storeRoot + L"\\manifest.txt";
                auto mf = LoadFolderManifest(manifestPath);
                mf.push_back({dest, full});
                SaveFolderManifest(manifestPath, mf);
                organizedAny = true;
                continue;
            }
        }
        if (added.find(full) == std::wstring::npos) {
            if (!added.empty()) added += L";";
            added += full;
        }
    }
    if (organizedAny) g_folderRefreshGen.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        g_cfg.folderItems = added;
    }
    AppSetStringSetting(L"folderItems", added);
}

void BrowseMultiFilesForSlot(HWND owner, int slot) {
    wchar_t buf[16384]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Программы и ярлыки (*.lnk;*.exe;*.url)\0*.lnk;*.exe;*.url\0Все файлы (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 16384;
    ofn.lpstrTitle = L"Что положить в папку (можно несколько)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    std::vector<std::wstring> picked;
    std::wstring dir = buf;
    const wchar_t* p = buf + dir.size() + 1;
    if (*p == 0) {
        picked.push_back(dir);
    } else {
        while (*p) {
            std::wstring fn(p);
            picked.push_back(dir + L"\\" + fn);
            p += fn.size() + 1;
        }
    }
    AddFilesToFolderSlot(slot, picked);
}

bool RestoreOrRemoveSingleFolderItem(const std::wstring& storedOrPath) {
    const std::wstring storeRoot = GetFolderStoreRoot();
    bool removedFromManifest = false;
    if (!storeRoot.empty()) {
        std::lock_guard<std::mutex> fl(g_folderOpsMtx);
        const std::wstring manifestPath = storeRoot + L"\\manifest.txt";
        auto mf = LoadFolderManifest(manifestPath);
        std::vector<FolderManifestEntry> kept;
        for (const auto& e : mf) {
            if (_wcsicmp(e.stored.c_str(), storedOrPath.c_str()) == 0) {
                removedFromManifest = true;
                if (GetFileAttributesW(e.stored.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    EnsurePlainFile(e.stored);
                    size_t sl = e.original.find_last_of(L"\\/");
                    std::wstring origDir = (sl != std::wstring::npos) ? e.original.substr(0, sl) : GetUserDesktopDir();
                    std::wstring origName = (sl != std::wstring::npos && sl + 1 < e.original.size()) ? e.original.substr(sl + 1) : e.original;
                    std::wstring dst = MakeUniqueDestPath(origDir, origName);
                    if (MoveFileExW(e.stored.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                        EnsurePlainFile(dst);
                    } else {
                        kept.push_back(e);
                    }
                }
            } else {
                kept.push_back(e);
            }
        }
        if (removedFromManifest) {
            if (kept.empty()) DeleteFileW(manifestPath.c_str());
            else SaveFolderManifest(manifestPath, kept);
        } else if (ToLowerW(storedOrPath).find(ToLowerW(storeRoot)) != std::wstring::npos &&
                   GetFileAttributesW(storedOrPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            EnsurePlainFile(storedOrPath);
            size_t sl = storedOrPath.find_last_of(L"\\/");
            std::wstring fn = (sl != std::wstring::npos && sl + 1 < storedOrPath.size()) ? storedOrPath.substr(sl + 1) : storedOrPath;
            std::wstring dst = MakeUniqueDestPath(GetUserDesktopDir(), fn);
            MoveFileExW(storedOrPath.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED);
            removedFromManifest = true;
        }
    }
    if (removedFromManifest) {
        g_folderRefreshGen.fetch_add(1, std::memory_order_relaxed);
    }
    // Also remove from manual folderItems list if present
    std::wstring updated;
    bool changedManual = false;
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        size_t pos = 0;
        const std::wstring& raw = g_cfg.folderItems;
        while (pos <= raw.size()) {
            size_t sep = raw.find(L';', pos);
            std::wstring p = (sep == std::wstring::npos) ? raw.substr(pos) : raw.substr(pos, sep - pos);
            if (!p.empty()) {
                if (_wcsicmp(p.c_str(), storedOrPath.c_str()) == 0) {
                    changedManual = true;
                } else {
                    if (!updated.empty()) updated += L";";
                    updated += p;
                }
            }
            if (sep == std::wstring::npos) break;
            pos = sep + 1;
        }
        if (changedManual) g_cfg.folderItems = updated;
    }
    if (changedManual) AppSetStringSetting(L"folderItems", updated);
    return removedFromManifest || changedManual;
}

void SyncFolderItemsFromConfig(const std::wstring& raw) {
    if (raw == g_sim.desk.parsedFolderRaw) return;
    g_sim.desk.parsedFolderRaw = raw;
    g_sim.desk.folderEntries.clear();
    size_t pos = 0;
    while (pos <= raw.size() && g_sim.desk.folderEntries.size() < 60) {
        size_t sep = raw.find(L';', pos);
        std::wstring p = (sep == std::wstring::npos) ? raw.substr(pos) : raw.substr(pos, sep - pos);
        if (!p.empty()) {
            g_sim.desk.folderEntries.push_back({StripShortcutExt(
                [&]() { size_t sl = p.find_last_of(L"\\/"); return (sl != std::wstring::npos && sl + 1 < p.size()) ? p.substr(sl + 1) : p; }()),
                p});
        }
        if (sep == std::wstring::npos) break;
        pos = sep + 1;
    }
}

void CaptureClipboardEntry(HWND hwnd) {
    DWORD seq = GetClipboardSequenceNumber();
    if (seq == g_sim.desk.lastClipSeq) return;
    if (!OpenClipboard(hwnd)) return;
    g_sim.desk.lastClipSeq = seq;
    UINT exclFmt = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (!exclFmt || !IsClipboardFormatAvailable(exclFmt)) {
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            const wchar_t* s = static_cast<const wchar_t*>(GlobalLock(h));
            if (s && *s) {
                std::wstring item(s);
                bool onlyWs = true;
                for (auto& ch : item) {
                    if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                    else if (ch != L' ') onlyWs = false;
                }
                if (!onlyWs) {
                    if (item.size() > 160) item = item.substr(0, 158) + L"…";
                    auto& v = g_sim.desk.clipEntries;
                    v.erase(std::remove_if(v.begin(), v.end(), [&](const ClipItem& c) { return c.text == item; }), v.end());
                    v.insert(v.begin(), ClipItem{std::move(item), static_cast<long long>(std::time(nullptr))});
                    if (v.size() > 20) v.resize(20);
                }
            }
            if (s) GlobalUnlock(h);
        }
    }
    CloseClipboard();
}

// ---------------------------------------------------------------------------
// 1:1 Liquid Glass Widget Drawing Kit & Per-Widget Renderers
// ---------------------------------------------------------------------------
static constexpr float kGridCell = 170.0f;
static constexpr float kGridGap = 12.0f;
static constexpr float kCardRadius = 26.0f;

static float GridDim(int n) {
    return (n <= 1) ? kGridCell : (n * kGridCell + (n - 1) * kGridGap);
}

static D2D1_COLOR_F HexRgb(uint32_t hex, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((hex >> 16) & 255U) / 255.0f,
        static_cast<float>((hex >> 8) & 255U) / 255.0f,
        static_cast<float>(hex & 255U) / 255.0f,
        a);
}

static D2D1_COLOR_F ColAlpha(D2D1_COLOR_F c, float alpha255) {
    c.a = std::clamp(alpha255 / 255.0f, 0.0f, 1.0f);
    return c;
}

static D2D1_COLOR_F ColLighter(D2D1_COLOR_F c, float k) {
    float m = std::max({c.r, c.g, c.b});
    if (m <= 0.0001f) return D2D1::ColorF(1, 1, 1, c.a);
    float v = m * k;
    if (v <= 1.0f) return D2D1::ColorF(c.r * k, c.g * k, c.b * k, c.a);
    float t = std::min(1.0f, v - 1.0f);
    auto f = [&](float x) { float n = x / m; return n + (1.0f - n) * t; };
    return D2D1::ColorF(f(c.r), f(c.g), f(c.b), c.a);
}

static constexpr D2D1_COLOR_F kWGreen = {0x4a / 255.0f, 0xde / 255.0f, 0x80 / 255.0f, 1.0f};
static constexpr D2D1_COLOR_F kWAmber = {0xff / 255.0f, 0xb5 / 255.0f, 0x47 / 255.0f, 1.0f};
static constexpr D2D1_COLOR_F kWRed   = {0xff / 255.0f, 0x5a / 255.0f, 0x5f / 255.0f, 1.0f};
static constexpr D2D1_COLOR_F kWGray  = {0x9a / 255.0f, 0xa0 / 255.0f, 0xaa / 255.0f, 1.0f};

struct SysDiskEntry {
    std::wstring name;
    float usedPct = 0.0f;
    double freeGb = 0.0;
};

static std::vector<SysDiskEntry> GetCachedSystemDisks() {
    static std::vector<SysDiskEntry> cached;
    static ULONGLONG lastReadMs = 0;
    ULONGLONG now = GetTickCount64();
    if (lastReadMs != 0 && (now - lastReadMs) < 15000ULL && !cached.empty()) return cached;
    lastReadMs = now;
    cached.clear();
    DWORD mask = GetLogicalDrives();
    constexpr double kGb = 1073741824.0;
    for (int i = 0; i < 26; ++i) {
        if (((mask >> i) & 1U) == 0) continue;
        wchar_t root[8] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_REMOVABLE && dt != DRIVE_FIXED) continue;
        ULARGE_INTEGER freeB{}, totalB{};
        if (GetDiskFreeSpaceExW(root, nullptr, &totalB, &freeB) && totalB.QuadPart > 0) {
            SysDiskEntry e;
            e.name = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":";
            e.usedPct = 100.0f * (1.0f - static_cast<float>(freeB.QuadPart) / static_cast<float>(totalB.QuadPart));
            e.freeGb = static_cast<double>(freeB.QuadPart) / kGb;
            cached.push_back(std::move(e));
        }
    }
    return cached;
}

static int DaysFromCivil(int y, int m, int d) {
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = static_cast<unsigned>(y - era * 400);
    unsigned doy = (153U * (m + (m > 2 ? -3 : 9)) + 2U) / 5U + static_cast<unsigned>(d) - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + static_cast<int>(doe) - 719468;
}

static int DayOfWeekMon0(int daysSinceEpoch) {
    int sun0 = (daysSinceEpoch + 4) % 7;
    if (sun0 < 0) sun0 += 7;
    return (sun0 + 6) % 7;
}

static bool ParseIsoYmd(const std::wstring& s, int& y, int& m, int& d) {
    return swscanf_s(s.c_str(), L"%d-%d-%d", &y, &m, &d) == 3 &&
           y >= 1900 && y <= 9999 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

enum class WAlign { Left = 0, Center, Right };

struct WidgetKit {
    ID2D1DCRenderTarget* rt = nullptr;
    ID2D1Factory* factory = nullptr;
    DesktopWidgetEngine* eng = nullptr;
    ComPtr<ID2D1StrokeStyle> roundStroke;
    ComPtr<ID2D1StrokeStyle> flatStroke;
    ComPtr<ID2D1StrokeStyle> dashStroke;
    D2D1_COLOR_F fg = D2D1::ColorF(0.96f, 0.97f, 0.99f, 1.0f);
    D2D1_COLOR_F dim = D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.56f);
    D2D1_COLOR_F track = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f);
    D2D1_COLOR_F accent = D2D1::ColorF(0.35f, 0.68f, 1.0f, 1.0f);
    float cardW = 352.0f;
    float cardH = 170.0f;

    void Init(ID2D1DCRenderTarget* r, ID2D1Factory* f, DesktopWidgetEngine* e,
              D2D1_COLOR_F acc, float w, float h) {
        rt = r; factory = f; eng = e; accent = acc; cardW = w; cardH = h;
        if (factory) {
            D2D1_STROKE_STYLE_PROPERTIES rp{};
            rp.startCap = D2D1_CAP_STYLE_ROUND;
            rp.endCap = D2D1_CAP_STYLE_ROUND;
            rp.dashCap = D2D1_CAP_STYLE_ROUND;
            rp.lineJoin = D2D1_LINE_JOIN_ROUND;
            rp.miterLimit = 10.0f;
            factory->CreateStrokeStyle(rp, nullptr, 0, &roundStroke);

            rp.startCap = D2D1_CAP_STYLE_FLAT;
            rp.endCap = D2D1_CAP_STYLE_FLAT;
            factory->CreateStrokeStyle(rp, nullptr, 0, &flatStroke);

            rp.dashCap = D2D1_CAP_STYLE_FLAT;
            rp.dashStyle = D2D1_DASH_STYLE_CUSTOM;
            float dashes[2] = {1.0f, 2.0f};
            factory->CreateStrokeStyle(rp, dashes, 2, &dashStroke);
        }
    }

    ComPtr<ID2D1SolidColorBrush> Brush(D2D1_COLOR_F c) const {
        ComPtr<ID2D1SolidColorBrush> b;
        rt->CreateSolidColorBrush(c, &b);
        return b;
    }

    ComPtr<ID2D1LinearGradientBrush> Grad(float x0, float y0, float x1, float y1,
                                          const D2D1_GRADIENT_STOP* stops, UINT32 n) const {
        ComPtr<ID2D1GradientStopCollection> col;
        if (FAILED(rt->CreateGradientStopCollection(stops, n, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col)) || !col) return {};
        ComPtr<ID2D1LinearGradientBrush> br;
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({x0, y0}, {x1, y1}), col.Get(), &br);
        return br;
    }

    void Round(const D2D1_RECT_F& rc, float rad, D2D1_COLOR_F c) const {
        if (auto b = Brush(c)) rt->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), b.Get());
    }
    void Frame(const D2D1_RECT_F& rc, float rad, D2D1_COLOR_F c, float w = 1.0f) const {
        if (auto b = Brush(c)) rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), b.Get(), w);
    }
    void Shade(const D2D1_RECT_F& rc, float rad, float x0, float y0, float x1, float y1,
               const D2D1_GRADIENT_STOP* stops, UINT32 n) const {
        if (auto b = Grad(x0, y0, x1, y1, stops, n)) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), b.Get());
        }
    }
    void Dot(float cx, float cy, float r, D2D1_COLOR_F c) const {
        if (auto b = Brush(c)) rt->FillEllipse(D2D1::Ellipse({cx, cy}, r, r), b.Get());
    }
    void Circle(float cx, float cy, float r, D2D1_COLOR_F c, float w) const {
        if (auto b = Brush(c)) rt->DrawEllipse(D2D1::Ellipse({cx, cy}, r, r), b.Get(), w);
    }
    void Line(float x0, float y0, float x1, float y1, D2D1_COLOR_F c, float w, bool dashed = false) const {
        if (auto b = Brush(c)) {
            rt->DrawLine({x0, y0}, {x1, y1}, b.Get(), w, dashed ? dashStroke.Get() : roundStroke.Get());
        }
    }
    void Poly(const D2D1_POINT_2F* pts, size_t n, D2D1_COLOR_F c, bool close = true, float strokeW = 0.0f) const {
        if (!factory || n < 2) return;
        ComPtr<ID2D1PathGeometry> g;
        if (FAILED(factory->CreatePathGeometry(&g)) || !g) return;
        ComPtr<ID2D1GeometrySink> s;
        if (FAILED(g->Open(&s)) || !s) return;
        s->BeginFigure(pts[0], close ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        s->AddLines(pts + 1, static_cast<UINT32>(n - 1));
        s->EndFigure(close ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        s->Close();
        if (auto b = Brush(c)) {
            if (strokeW > 0.0f) rt->DrawGeometry(g.Get(), b.Get(), strokeW, roundStroke.Get());
            else rt->FillGeometry(g.Get(), b.Get());
        }
    }

    void Text(const D2D1_RECT_F& rc, const wchar_t* s, D2D1_COLOR_F c, float px, WFontKind fk,
              WAlign al = WAlign::Left, bool wrap = false) const {
        if (!eng || !eng->dwFactory || !s || !*s) return;
        IDWriteTextFormat* fmt = eng->GetFmt(fk, px);
        if (!fmt) return;
        float rw = std::max(1.0f, rc.right - rc.left);
        float rh = std::max(1.0f, rc.bottom - rc.top);
        ComPtr<IDWriteTextLayout> lay;
        if (FAILED(eng->dwFactory->CreateTextLayout(s, static_cast<UINT32>(wcslen(s)), fmt,
                                                    rw, wrap ? rh : 4000.0f, &lay)) || !lay) return;
        lay->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        if (!wrap) {
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(eng->dwFactory->CreateEllipsisTrimmingSign(fmt, &ell))) lay->SetTrimming(&tr, ell.Get());
        }
        DWRITE_TEXT_ALIGNMENT da = DWRITE_TEXT_ALIGNMENT_LEADING;
        if (al == WAlign::Center) da = DWRITE_TEXT_ALIGNMENT_CENTER;
        else if (al == WAlign::Right) da = DWRITE_TEXT_ALIGNMENT_TRAILING;
        lay->SetTextAlignment(da);

        DWRITE_TEXT_METRICS tm{};
        lay->GetMetrics(&tm);
        float x = rc.left;
        float up = (fk == WFontKind::Num) ? (px * 0.10f) : 0.0f;
        float y = wrap ? rc.top : std::round(rc.top + (rh - tm.height) * 0.5f - up);
        if (auto b = Brush(c)) {
            rt->DrawTextLayout({x, y}, lay.Get(), b.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }

    float TextWidth(const wchar_t* s, WFontKind fk, float px) const {
        if (!eng || !eng->dwFactory || !s || !*s) return 0.0f;
        IDWriteTextFormat* fmt = eng->GetFmt(fk, px);
        if (!fmt) return 0.0f;
        ComPtr<IDWriteTextLayout> lay;
        if (FAILED(eng->dwFactory->CreateTextLayout(s, static_cast<UINT32>(wcslen(s)), fmt, 4000.0f, 100.0f, &lay)) || !lay) return 0.0f;
        DWRITE_TEXT_METRICS tm{};
        lay->GetMetrics(&tm);
        return tm.widthIncludingTrailingWhitespace;
    }

    float Chip(const wchar_t* label, D2D1_COLOR_F c) const {
        float tw = TextWidth(label, WFontKind::Semi, 11.0f);
        float w = tw + 24.0f;
        D2D1_RECT_F q = D2D1::RectF(cardW - 16.0f - w, 15.0f, cardW - 16.0f, 35.0f);
        Round(q, 10.0f, ColAlpha(c, 55.0f));
        Dot(q.left + 11.5f, (q.top + q.bottom) * 0.5f, 3.5f, c);
        Text(D2D1::RectF(q.left + 19.0f, q.top, q.right - 4.0f, q.bottom), label,
             ColLighter(c, 1.3f), 11.0f, WFontKind::Semi, WAlign::Left);
        return w;
    }

    void Title(const wchar_t* label, float chipW) const {
        float maxW = std::max(40.0f, cardW - 36.0f - chipW - 6.0f);
        Text(D2D1::RectF(18.0f, 14.0f, 18.0f + maxW, 36.0f), label, fg, 16.0f, WFontKind::Semi, WAlign::Left);
    }

    void Bar(float x, float y, float w, float h, float frac, D2D1_COLOR_F c) const {
        Round(D2D1::RectF(x, y, x + w, y + h), h * 0.5f, track);
        if (frac > 0.0f) {
            float fw = std::max(h, w * std::clamp(frac, 0.0f, 1.0f));
            Round(D2D1::RectF(x, y, x + fw, y + h), h * 0.5f, c);
        }
    }

    void Gauge(float cx, float cy, float rad, float frac, D2D1_COLOR_F c, float strokeW) const {
        Circle(cx, cy, rad, track, strokeW);
        frac = std::clamp(frac, 0.0f, 1.0f);
        if (frac >= 0.999f) {
            Circle(cx, cy, rad, c, strokeW);
            return;
        }
        if (frac <= 0.002f || !factory) return;
        constexpr float kTwoPi = 6.28318530718f;
        float a0 = 0.0f, a1 = frac * kTwoPi;
        D2D1_POINT_2F p0 = {cx + rad * std::sin(a0), cy - rad * std::cos(a0)};
        D2D1_POINT_2F p1 = {cx + rad * std::sin(a1), cy - rad * std::cos(a1)};
        ComPtr<ID2D1PathGeometry> g;
        if (FAILED(factory->CreatePathGeometry(&g)) || !g) return;
        ComPtr<ID2D1GeometrySink> s;
        if (FAILED(g->Open(&s)) || !s) return;
        s->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
        s->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(rad, rad), 0.0f,
                                   D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                   (frac > 0.5f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        s->EndFigure(D2D1_FIGURE_END_OPEN);
        s->Close();
        if (auto b = Brush(c)) rt->DrawGeometry(g.Get(), b.Get(), strokeW, roundStroke.Get());
    }
};

static D2D1_COLOR_F LevelCol(float pct) {
    if (pct > 85.0f) return kWRed;
    if (pct > 65.0f) return kWAmber;
    return kWGreen;
}

static const wchar_t* WeatherKindForWmo(int code, bool day) {
    switch (code) {
    case 0: return day ? L"sun" : L"moon";
    case 1: case 2: return day ? L"sun_cloud" : L"moon_cloud";
    case 45: case 48: return L"fog";
    case 51: case 53: case 55: case 56: case 57: return L"drizzle";
    case 61: case 63: case 65: case 66: case 67: case 80: case 81: case 82: return L"rain";
    case 71: case 73: case 75: case 77: case 85: case 86: return L"snow";
    case 95: case 96: case 99: return L"storm";
    default: return L"cloud";
    }
}

static void DrawWeatherVectorIcon(const WidgetKit& p, const wchar_t* kind, float x, float y, float size) {
    D2D1::Matrix3x2F prev;
    p.rt->GetTransform(&prev);
    float s = size / 100.0f;
    p.rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(x, y) * prev);

    auto sun = [&](float sx, float sy, float q) {
        D2D1_COLOR_F s0 = HexRgb(0xFFD54A), s1 = HexRgb(0xFFA62B);
        for (int i = 0; i < 8; ++i) {
            float ang = i * 0.78539816f;
            float sn = std::sin(ang), cs = std::cos(ang);
            p.Line(sx + cs * q * 1.35f, sy + sn * q * 1.35f,
                   sx + cs * q * 1.70f, sy + sn * q * 1.70f, s1, q * 0.16f);
        }
        D2D1_GRADIENT_STOP st[2] = {{0.0f, s0}, {1.0f, s1}};
        ComPtr<ID2D1GradientStopCollection> col;
        if (SUCCEEDED(p.rt->CreateGradientStopCollection(st, 2, &col)) && col) {
            ComPtr<ID2D1RadialGradientBrush> rb;
            if (SUCCEEDED(p.rt->CreateRadialGradientBrush(
                    D2D1::RadialGradientBrushProperties({sx - q * 0.3f, sy - q * 0.3f}, {0, 0}, q * 1.3f, q * 1.3f),
                    col.Get(), &rb)) && rb) {
                p.rt->FillEllipse(D2D1::Ellipse({sx, sy}, q, q), rb.Get());
            }
        }
    };

    auto moon = [&](float mx, float my, float q, bool stars) {
        D2D1_COLOR_F m0 = HexRgb(0xFFE38A), m1 = HexRgb(0xF7B733);
        if (p.factory) {
            ComPtr<ID2D1EllipseGeometry> g1, g2;
            ComPtr<ID2D1PathGeometry> out;
            p.factory->CreateEllipseGeometry(D2D1::Ellipse({mx, my}, q, q), &g1);
            p.factory->CreateEllipseGeometry(D2D1::Ellipse({mx + q * 0.55f, my - q * 0.45f}, q * 0.85f, q * 0.85f), &g2);
            p.factory->CreatePathGeometry(&out);
            if (g1 && g2 && out) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(out->Open(&sink)) && sink) {
                    g1->CombineWithGeometry(g2.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
                    sink->Close();
                    D2D1_GRADIENT_STOP st[2] = {{0.0f, m0}, {1.0f, m1}};
                    if (auto gb = p.Grad(mx - q, my - q, mx + q, my + q, st, 2)) {
                        p.rt->FillGeometry(out.Get(), gb.Get());
                    }
                }
            }
        }
        if (stars) {
            float pts[2][3] = {{mx + q * 0.95f, my - q * 0.9f, q * 0.28f}, {mx + q * 1.35f, my - q * 0.2f, q * 0.18f}};
            for (auto& pt : pts) {
                p.Dot(pt[0], pt[1], pt[2], m0);
            }
        }
    };

    auto cloud = [&](float cx, float cy, float w, bool dark) {
        float h = w * 0.5f;
        if (p.factory) {
            ComPtr<ID2D1RoundedRectangleGeometry> base;
            ComPtr<ID2D1EllipseGeometry> d1, d2;
            ComPtr<ID2D1PathGeometry> gA, gB;
            p.factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(D2D1::RectF(cx, cy - h * 0.62f, cx + w, cy), h * 0.31f, h * 0.31f), &base);
            p.factory->CreateEllipseGeometry(D2D1::Ellipse({cx + w * 0.32f, cy - h * 0.62f}, w * 0.2f, w * 0.2f), &d1);
            p.factory->CreateEllipseGeometry(D2D1::Ellipse({cx + w * 0.60f, cy - h * 0.70f}, w * 0.27f, w * 0.27f), &d2);
            p.factory->CreatePathGeometry(&gA);
            p.factory->CreatePathGeometry(&gB);
            if (base && d1 && d2 && gA && gB) {
                ComPtr<ID2D1GeometrySink> s1, s2;
                if (SUCCEEDED(gA->Open(&s1)) && s1) {
                    base->CombineWithGeometry(d1.Get(), D2D1_COMBINE_MODE_UNION, nullptr, s1.Get());
                    s1->Close();
                }
                if (SUCCEEDED(gB->Open(&s2)) && s2) {
                    gA->CombineWithGeometry(d2.Get(), D2D1_COMBINE_MODE_UNION, nullptr, s2.Get());
                    s2->Close();
                }
                D2D1_GRADIENT_STOP st[2] = {
                    {0.0f, dark ? HexRgb(0xB9C2D0) : HexRgb(0xFFFFFF)},
                    {1.0f, dark ? HexRgb(0x7D889B) : HexRgb(0xC9D3E3)}
                };
                if (auto gb = p.Grad(0.0f, cy - h * 1.3f, 0.0f, cy, st, 2)) {
                    p.rt->FillGeometry(gB.Get(), gb.Get());
                }
                if (auto sb = p.Brush(D2D1::ColorF(0, 0, 0, 22.0f / 255.0f))) {
                    p.rt->DrawGeometry(gB.Get(), sb.Get(), w * 0.014f, p.roundStroke.Get());
                }
            }
        }
    };

    if (wcscmp(kind, L"sun") == 0) {
        sun(50.0f, 50.0f, 22.0f);
    } else if (wcscmp(kind, L"moon") == 0) {
        moon(44.0f, 54.0f, 28.0f, true);
    } else if (wcscmp(kind, L"sun_cloud") == 0) {
        sun(38.0f, 38.0f, 17.0f);
        cloud(22.0f, 82.0f, 70.0f, false);
    } else if (wcscmp(kind, L"moon_cloud") == 0) {
        moon(38.0f, 40.0f, 20.0f, false);
        cloud(22.0f, 82.0f, 70.0f, false);
    } else if (wcscmp(kind, L"fog") == 0) {
        cloud(14.0f, 58.0f, 72.0f, false);
        p.Line(18.0f, 70.0f, 70.0f, 70.0f, HexRgb(0xAEB8C8), 6.0f);
        p.Line(28.0f, 83.0f, 84.0f, 83.0f, HexRgb(0xAEB8C8), 6.0f);
    } else if (wcscmp(kind, L"rain") == 0) {
        cloud(12.0f, 62.0f, 76.0f, true);
        for (float rx : {36.0f, 54.0f, 72.0f}) {
            p.Line(rx, 70.0f, rx - 6.3f, 88.0f, HexRgb(0x47A3FF), 6.0f);
        }
    } else if (wcscmp(kind, L"drizzle") == 0) {
        cloud(12.0f, 62.0f, 76.0f, false);
        for (float rx : {40.0f, 62.0f}) {
            p.Line(rx, 70.0f, rx - 3.85f, 81.0f, HexRgb(0x47A3FF), 6.0f);
        }
    } else if (wcscmp(kind, L"snow") == 0) {
        cloud(12.0f, 60.0f, 76.0f, false);
        const float xs[3] = {34.0f, 52.0f, 70.0f};
        for (int i = 0; i < 3; ++i) {
            float sx = xs[i], sy = 76.0f + (i % 2) * 8.4f, sr = 7.0f;
            for (int k = 0; k < 3; ++k) {
                float a = k * 1.04719755f;
                float sn = std::sin(a), cs = std::cos(a);
                p.Line(sx - cs * sr, sy - sn * sr, sx + cs * sr, sy + sn * sr, HexRgb(0x8CC4FF), sr * 0.28f);
            }
        }
    } else if (wcscmp(kind, L"storm") == 0) {
        cloud(12.0f, 60.0f, 76.0f, true);
        D2D1_POINT_2F bolt[7] = {
            {42.0f + 0.15f * 34.0f, 58.0f},
            {42.0f + 0.65f * 34.0f, 58.0f},
            {42.0f + 0.45f * 34.0f, 58.0f + 0.42f * 34.0f},
            {42.0f + 0.80f * 34.0f, 58.0f + 0.42f * 34.0f},
            {42.0f + 0.20f * 34.0f, 58.0f + 1.10f * 34.0f},
            {42.0f + 0.35f * 34.0f, 58.0f + 0.58f * 34.0f},
            {42.0f,                 58.0f + 0.58f * 34.0f}
        };
        p.Poly(bolt, 7, HexRgb(0xFFC93C));
        for (float rx : {30.0f, 76.0f}) {
            p.Line(rx, 70.0f, rx - 4.2f, 82.0f, HexRgb(0x47A3FF), 5.5f);
        }
    } else {
        cloud(10.0f, 76.0f, 80.0f, false);
    }
    p.rt->SetTransform(prev);
}

static void FormatMmSs(double sec, wchar_t* out, size_t n) {
    int s = std::max(0, static_cast<int>(sec));
    _snwprintf_s(out, n, _TRUNCATE, L"%d:%02d", s / 60, s % 60);
}

static void PaintWidgetCountdown(const WidgetKit& p, const FestiveConfig& cfg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int nowDays = DaysFromCivil(st.wYear, st.wMonth, st.wDay);

    int ty = st.wYear + 1, tm = 1, td = 1;
    int sy = st.wYear, sm = 1, sd = 1;
    bool isNy = true;
    std::wstring name = L"Новый год";
    if (!cfg.countdownDate.empty() && ParseIsoYmd(cfg.countdownDate, ty, tm, td)) {
        isNy = false;
        if (!cfg.countdownName.empty()) name = cfg.countdownName;
        else name = L"Событие";
        if (!ParseIsoYmd(cfg.countdownStart, sy, sm, sd)) {
            sy = st.wYear; sm = st.wMonth; sd = st.wDay;
        }
    } else if (st.wMonth == 1 && st.wDay == 1) {
        ty = st.wYear; tm = 1; td = 1; sy = st.wYear - 1;
    }

    int targetDays = DaysFromCivil(ty, tm, td);
    int startDays = DaysFromCivil(sy, sm, sd);
    int left = targetDays - nowDays;
    long long hours = std::max(0LL, static_cast<long long>(left) * 24LL - static_cast<long long>(st.wHour) -
                                      ((st.wMinute > 0 || st.wSecond > 0) ? 1LL : 0LL));

    D2D1_COLOR_F c1 = isNy ? HexRgb(0x22a06b) : HexRgb(0xff8a5c);
    D2D1_COLOR_F c2 = isNy ? HexRgb(0x0b5a55) : HexRgb(0xe5486b);
    D2D1_COLOR_F ac = isNy ? HexRgb(0xffcf5a) : HexRgb(0xff8a5c);

    float tileS = p.cardH - 28.0f;
    D2D1_RECT_F tr = D2D1::RectF(14.0f, 14.0f, 14.0f + tileS, 14.0f + tileS);
    D2D1_GRADIENT_STOP gSt[2] = {{0.0f, c1}, {1.0f, c2}};
    p.Shade(tr, 22.0f, tr.left, tr.top, tr.right, tr.bottom, gSt, 2);

    if (isNy && p.factory) {
        static constexpr float kFlakes[34][4] = {
            {0.3948f,0.0435f,2.51f,172},{0.058f,0.4567f,1.52f,114},{0.4182f,0.2166f,1.05f,99},{0.5655f,0.8527f,1.0f,198},
            {0.3967f,0.8786f,1.88f,105},{0.1332f,0.3772f,1.85f,101},{0.5603f,0.6138f,1.87f,120},{0.6389f,0.3352f,1.89f,116},
            {0.619f,0.4468f,1.86f,106},{0.4656f,0.8311f,2.22f,199},{0.7944f,0.6291f,1.41f,182},{0.3002f,0.4456f,1.04f,152},
            {0.2879f,0.8822f,2.14f,177},{0.165f,0.3079f,1.77f,120},{0.962f,0.0699f,1.62f,215},{0.3502f,0.447f,1.48f,170},
            {0.0936f,0.2429f,1.02f,206},{0.7015f,0.5824f,1.0f,106},{0.3858f,0.6018f,1.38f,204},{0.3555f,0.5498f,2.5f,95},
            {0.7682f,0.1164f,1.0f,216},{0.9168f,0.4469f,1.58f,153},{0.5494f,0.795f,1.66f,132},{0.2784f,0.3738f,2.37f,200},
            {0.3804f,0.2077f,2.06f,181},{0.232f,0.21f,1.2f,111},{0.1823f,0.2537f,2.31f,214},{0.3693f,0.5097f,1.61f,127},
            {0.5155f,0.5558f,2.07f,122},{0.871f,0.8567f,1.68f,103},{0.3941f,0.4334f,1.58f,190},{0.0673f,0.1879f,1.01f,192},
            {0.6007f,0.0921f,1.09f,131},{0.9489f,0.5524f,1.81f,128}
        };
        static constexpr float kStars[5][3] = {
            {0.1563f,0.2089f,5.13f},{0.6075f,0.6724f,5.81f},{0.4793f,0.1515f,5.46f},{0.8823f,0.3778f,4.94f},{0.2153f,0.5448f,6.22f}
        };
        ComPtr<ID2D1RoundedRectangleGeometry> clipG;
        p.factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(tr, 22.0f, 22.0f), &clipG);
        ComPtr<ID2D1Layer> layer;
        if (clipG && SUCCEEDED(p.rt->CreateLayer(nullptr, &layer)) && layer) {
            p.rt->PushLayer(D2D1::LayerParameters(tr, clipG.Get()), layer.Get());
            for (const auto& f : kFlakes) {
                p.Dot(tr.left + f[0] * tileS, tr.top + f[1] * tileS, f[2], D2D1::ColorF(1, 1, 1, f[3] / 255.0f));
            }
            for (const auto& stP : kStars) {
                float sx = tr.left + stP[0] * tileS, syP = tr.top + stP[1] * tileS, sr = stP[2];
                for (int k = 0; k < 3; ++k) {
                    float a = k * 1.04719755f;
                    p.Line(sx - std::cos(a) * sr, syP - std::sin(a) * sr, sx + std::cos(a) * sr, syP + std::sin(a) * sr,
                           D2D1::ColorF(1, 1, 1, 200.0f / 255.0f), 1.3f);
                }
            }
            // Snowdrift wave along bottom of green tile
            float driftY = tr.bottom - tileS * 0.06f, segW = tileS * 0.25f;
            ComPtr<ID2D1PathGeometry> dg;
            if (SUCCEEDED(p.factory->CreatePathGeometry(&dg)) && dg) {
                ComPtr<ID2D1GeometrySink> s;
                if (SUCCEEDED(dg->Open(&s)) && s) {
                    s->BeginFigure({tr.left, driftY}, D2D1_FIGURE_BEGIN_FILLED);
                    for (int i = 0; i < 4; ++i) {
                        float x0 = tr.left + i * segW, up = tileS * ((i % 2 == 1) ? 0.04f : 0.025f);
                        s->AddBezier(D2D1::BezierSegment({x0 + segW * 0.3f, driftY - up},
                                                         {x0 + segW * 0.7f, driftY - up},
                                                         {x0 + segW, driftY}));
                    }
                    D2D1_POINT_2F bot[2] = {{tr.right, tr.bottom}, {tr.left, tr.bottom}};
                    s->AddLines(bot, 2);
                    s->EndFigure(D2D1_FIGURE_END_CLOSED);
                    s->Close();
                    if (auto sb = p.Brush(D2D1::ColorF(1, 1, 1, 235.0f / 255.0f))) p.rt->FillGeometry(dg.Get(), sb.Get());
                }
            }
            p.rt->PopLayer();
        }
    }

    D2D1_COLOR_F white = D2D1::ColorF(1, 1, 1, 1);
    wchar_t numBuf[32]{};
    _snwprintf_s(numBuf, _TRUNCATE, L"%d", std::abs(left));
    float numPx = std::floor(tileS * ((std::abs(left) < 1000) ? 0.44f : 0.32f));
    p.Text(D2D1::RectF(tr.left, tr.top - 12.0f, tr.right, tr.bottom - 12.0f), numBuf, white, numPx, WFontKind::Num, WAlign::Center);
    std::wstring unit = (left == 0) ? L"сегодня!" : std::wstring(RussianDaysWord(std::abs(left))) + (left < 0 ? L" назад" : L"");
    p.Text(D2D1::RectF(tr.left, tr.bottom - 40.0f, tr.right, tr.bottom - 20.0f), unit.c_str(), white, 13.0f, WFontKind::Semi, WAlign::Center);

    if (cfg.countdownShape == 1) {
        p.Text(D2D1::RectF(tr.left + 12.0f, tr.top + 10.0f, tr.right - 12.0f, tr.top + 28.0f),
               name.c_str(), white, 12.0f, WFontKind::Semi, WAlign::Center);
        return;
    }

    float x = tr.right + 16.0f;
    float w = p.cardW - 16.0f - x;
    const wchar_t* chipTxt = (left == 0) ? L"сегодня!" : (left < 0 ? L"прошло" : L"осталось");
    float cw = p.Chip(chipTxt, ac);
    p.Text(D2D1::RectF(x, 14.0f, x + std::max(30.0f, w - cw - 8.0f), 36.0f), name.c_str(), p.fg, 16.0f, WFontKind::Semi, WAlign::Left);

    static const wchar_t* kMonths[] = {L"",L"января",L"февраля",L"марта",L"апреля",L"мая",L"июня",L"июля",L"августа",L"сентября",L"октября",L"ноября",L"декабря"};
    static const wchar_t* kWdays[] = {L"пн",L"вт",L"ср",L"чт",L"пт",L"сб",L"вс"};
    wchar_t dateStr[64]{};
    _snwprintf_s(dateStr, _TRUNCATE, L"%d %s %d, %s", td, kMonths[std::clamp(tm, 1, 12)], ty, kWdays[DayOfWeekMon0(targetDays)]);
    p.Text(D2D1::RectF(x, 38.0f, x + w, 56.0f), dateStr, p.dim, 12.0f, WFontKind::Ui, WAlign::Left);

    float k = std::clamp(static_cast<float>(nowDays - startDays) / static_cast<float>(std::max(1, targetDays - startDays)), 0.0f, 1.0f);
    p.Round(D2D1::RectF(x, 68.0f, x + w, 74.0f), 3.0f, ColAlpha(p.fg, 35.0f));
    float fw = std::max(6.0f, w * k);
    D2D1_GRADIENT_STOP bSt[2] = {{0.0f, c1}, {1.0f, isNy ? ac : c2}};
    p.Shade(D2D1::RectF(x, 68.0f, x + fw, 74.0f), 3.0f, x, 0.0f, x + w, 0.0f, bSt, 2);

    wchar_t pctBuf[48]{};
    _snwprintf_s(pctBuf, _TRUNCATE, L"пройдено %.0f%%", k * 100.0f);
    p.Text(D2D1::RectF(x, 78.0f, x + w, 94.0f), pctBuf, p.dim, 12.0f, WFontKind::Ui, WAlign::Left);

    auto pluralRus = [](long long n, const wchar_t* a, const wchar_t* b, const wchar_t* c) {
        long long m = std::abs(n) % 100;
        if (m >= 11 && m <= 19) return c;
        long long r = m % 10;
        if (r == 1) return a;
        if (r >= 2 && r <= 4) return b;
        return c;
    };
    long long weeks = std::max(0, left) / 7;
    auto fmtSpace = [](long long v, wchar_t* out, size_t n) {
        std::wstring s = std::to_wstring(v);
        std::wstring res;
        int cnt = 0;
        for (int i = static_cast<int>(s.size()) - 1; i >= 0; --i) {
            if (cnt > 0 && cnt % 3 == 0) res.push_back(L' ');
            res.push_back(s[static_cast<size_t>(i)]);
            ++cnt;
        }
        std::reverse(res.begin(), res.end());
        wcsncpy_s(out, n, res.c_str(), _TRUNCATE);
    };
    wchar_t wBuf[32]{}, hBuf[32]{};
    fmtSpace(weeks, wBuf, 32);
    fmtSpace(hours, hBuf, 32);
    p.Text(D2D1::RectF(x, p.cardH - 46.0f, x + w * 0.5f, p.cardH - 24.0f), wBuf, p.fg, 18.0f, WFontKind::Num, WAlign::Left);
    p.Text(D2D1::RectF(x, p.cardH - 26.0f, x + w * 0.5f, p.cardH - 12.0f), pluralRus(weeks, L"неделя", L"недели", L"недель"), p.dim, 12.0f, WFontKind::Ui, WAlign::Left);
    p.Text(D2D1::RectF(x + w * 0.5f, p.cardH - 46.0f, x + w, p.cardH - 24.0f), hBuf, p.fg, 18.0f, WFontKind::Num, WAlign::Left);
    p.Text(D2D1::RectF(x + w * 0.5f, p.cardH - 26.0f, x + w, p.cardH - 12.0f), pluralRus(hours, L"час", L"часа", L"часов"), p.dim, 12.0f, WFontKind::Ui, WAlign::Left);
}

static void PaintWidgetGpu(const WidgetKit& p, const FestiveConfig& cfg, const PcSpecsInfo& specs) {
    bool ring = (cfg.pcShape == 1);
    float side = ring ? (p.cardH - 28.0f) : (p.cardH - 56.0f);
    float tx = 14.0f, ty = (p.cardH - side) * 0.5f;
    float cx = tx + side * 0.5f, cy = ty + side * 0.5f;
    float rad = side * 0.5f - 10.0f;
    float load = static_cast<float>(std::max(0, specs.gpuPercent));

    D2D1_COLOR_F vCol = HexRgb(0x76b900); // NVIDIA green
    if (!specs.gpuName.empty()) {
        std::wstring lo = specs.gpuName;
        for (auto& ch : lo) ch = static_cast<wchar_t>(towlower(ch));
        if (lo.find(L"amd") != std::wstring::npos || lo.find(L"radeon") != std::wstring::npos) vCol = HexRgb(0xed1c24);
        else if (lo.find(L"intel") != std::wstring::npos || lo.find(L"arc") != std::wstring::npos || lo.find(L"uhd") != std::wstring::npos) vCol = HexRgb(0x0f7ddb);
    }

    p.Gauge(cx, cy, rad, load / 100.0f, vCol, 12.0f);
    wchar_t loadStr[16]{};
    _snwprintf_s(loadStr, _TRUNCATE, L"%.0f%%", load);
    p.Text(D2D1::RectF(cx - rad, cy - rad * 0.45f, cx + rad, cy + rad * 0.15f), loadStr, p.fg, std::floor(rad * 0.55f), WFontKind::Num, WAlign::Center);
    wchar_t subRing[24]{};
    if (ring && specs.gpuTempCelsius > 0) _snwprintf_s(subRing, _TRUNCATE, L"%d°", specs.gpuTempCelsius);
    else wcsncpy_s(subRing, L"GPU", _TRUNCATE);
    p.Text(D2D1::RectF(cx - rad, cy + rad * 0.2f, cx + rad, cy + rad * 0.2f + 16.0f), subRing, p.dim, 11.0f, WFontKind::Ui, WAlign::Center);
    if (ring) return;

    float x = tx + side + 16.0f;
    float w = p.cardW - 16.0f - x;
    int temp = std::max(0, specs.gpuTempCelsius);
    const wchar_t* sChip = (temp >= 80) ? L"горячая" : (temp >= 65 ? L"тёплая" : L"холодная");
    D2D1_COLOR_F tCol = (temp >= 80) ? kWRed : (temp >= 65 ? kWAmber : kWGreen);
    float cw = p.Chip(sChip, tCol);
    p.Text(D2D1::RectF(x, 14.0f, x + std::max(30.0f, w - cw - 6.0f), 36.0f), L"Видеокарта", p.fg, 16.0f, WFontKind::Semi, WAlign::Left);
    p.Text(D2D1::RectF(x, 36.0f, x + w, 52.0f), specs.gpuName.empty() ? L"Интегрированная графика" : specs.gpuName.c_str(), p.dim, 11.0f, WFontKind::Ui, WAlign::Left);

    wchar_t b1[48]{}, b2[64]{};
    if (specs.gpuTempCelsius > 0) _snwprintf_s(b1, _TRUNCATE, L"Температура %d°", specs.gpuTempCelsius);
    else wcsncpy_s(b1, L"Температура —", _TRUNCATE);
    p.Text(D2D1::RectF(x, 58.0f, x + w, 74.0f), b1, p.fg, 12.0f, WFontKind::Ui, WAlign::Left);
    p.Bar(x, 77.0f, w, 6.0f, temp / 100.0f, tCol);

    if (specs.gpuVramTotalGb > 0.1f && specs.gpuVramUsedGb >= 0.0f) {
        _snwprintf_s(b2, _TRUNCATE, L"Память %.1f/%.0f ГБ", specs.gpuVramUsedGb, specs.gpuVramTotalGb);
        p.Text(D2D1::RectF(x, 90.0f, x + w, 106.0f), b2, p.fg, 12.0f, WFontKind::Ui, WAlign::Left);
        p.Bar(x, 109.0f, w, 6.0f, specs.gpuVramUsedGb / std::max(0.1f, specs.gpuVramTotalGb), HexRgb(0x60a5fa));
    } else {
        _snwprintf_s(b2, _TRUNCATE, L"ЦП %d%%", specs.cpuPercent);
        p.Text(D2D1::RectF(x, 90.0f, x + w, 106.0f), b2, p.fg, 12.0f, WFontKind::Ui, WAlign::Left);
        p.Bar(x, 109.0f, w, 6.0f, specs.cpuPercent / 100.0f, HexRgb(0x60a5fa));
    }

    wchar_t v1[32]{L"—"}, v2[32]{L"—"};
    const wchar_t* l1 = L"мощность";
    const wchar_t* l2 = L"вентилятор";
    if (specs.gpuPowerW > 0) _snwprintf_s(v1, _TRUNCATE, L"%d Вт", specs.gpuPowerW);
    else if (specs.gpuPowerPct >= 0) _snwprintf_s(v1, _TRUNCATE, L"%d%%", specs.gpuPowerPct);
    else { l1 = L"цп"; _snwprintf_s(v1, _TRUNCATE, L"%d%%", specs.cpuPercent); }

    if (specs.gpuFanRpm > 0) _snwprintf_s(v2, _TRUNCATE, L"%d об/мин", specs.gpuFanRpm);
    else if (specs.gpuFanPct >= 0) _snwprintf_s(v2, _TRUNCATE, L"%d%%", specs.gpuFanPct);
    else if (specs.cpuTempCelsius > 0) { l2 = L"темп. ЦП"; _snwprintf_s(v2, _TRUNCATE, L"%d°", specs.cpuTempCelsius); }

    p.Text(D2D1::RectF(x, p.cardH - 40.0f, x + w * 0.5f, p.cardH - 20.0f), v1, p.fg, 16.0f, WFontKind::Num, WAlign::Left);
    p.Text(D2D1::RectF(x, p.cardH - 22.0f, x + w * 0.5f, p.cardH - 8.0f), l1, p.dim, 11.0f, WFontKind::Ui, WAlign::Left);
    p.Text(D2D1::RectF(x + w * 0.5f, p.cardH - 40.0f, x + w, p.cardH - 20.0f), v2, p.fg, 16.0f, WFontKind::Num, WAlign::Left);
    p.Text(D2D1::RectF(x + w * 0.5f, p.cardH - 22.0f, x + w, p.cardH - 8.0f), l2, p.dim, 11.0f, WFontKind::Ui, WAlign::Left);
}

static void PaintWidgetBattery(const WidgetKit& p, const std::vector<BatteryDeviceInfo>& devs) {
    bool anyLow = false;
    bool anyChg = false;
    for (const auto& d : devs) {
        if (d.capacity >= 0 && d.capacity <= 20 && !d.charging) anyLow = true;
        if (d.charging) anyChg = true;
    }
    const wchar_t* cTxt = devs.empty() ? L"нет устройств" : (anyLow ? L"низкий заряд" : (anyChg ? L"зарядка" : L"в норме"));
    D2D1_COLOR_F cCol = devs.empty() ? kWGray : (anyLow ? kWRed : kWGreen);
    float cw = p.Chip(cTxt, cCol);
    p.Title(L"Батарея", cw);

    if (devs.empty()) {
        p.Text(D2D1::RectF(18.0f, 50.0f, p.cardW - 18.0f, p.cardH - 20.0f),
               L"Нет подключённых беспроводных устройств.\nПодключите мышь, наушники или геймпад.",
               p.dim, 12.0f, WFontKind::Ui, WAlign::Left, true);
        return;
    }

    float x = 14.0f, w = p.cardW - 28.0f;
    size_t lim = std::min<size_t>(devs.size(), 3);
    for (size_t i = 0; i < lim; ++i) {
        const auto& d = devs[i];
        float ry = 46.0f + i * 37.0f;
        p.Round(D2D1::RectF(x, ry, x + w, ry + 31.0f), 10.0f, D2D1::ColorF(1, 1, 1, 16.0f / 255.0f));
        D2D1_COLOR_F bCol = (d.capacity <= 20 && !d.charging) ? kWRed : (d.charging || d.capacity >= 65 ? kWGreen : kWAmber);
        // Compact vector battery glyph on left
        p.Frame(D2D1::RectF(x + 10.0f, ry + 10.5f, x + 24.0f, ry + 20.5f), 2.5f, bCol, 1.3f);
        p.Round(D2D1::RectF(x + 24.5f, ry + 13.5f, x + 26.5f, ry + 17.5f), 1.0f, bCol);
        float fillW = std::max(1.5f, 10.0f * std::clamp(d.capacity / 100.0f, 0.0f, 1.0f));
        p.Round(D2D1::RectF(x + 12.0f, ry + 12.5f, x + 12.0f + fillW, ry + 18.5f), 1.2f, bCol);

        p.Text(D2D1::RectF(x + 33.0f, ry, x + w - 122.0f, ry + 31.0f), d.name.c_str(), p.fg, 12.0f, WFontKind::Ui, WAlign::Left);
        p.Bar(x + w - 114.0f, ry + 12.5f, 62.0f, 6.0f, d.capacity / 100.0f, bCol);
        wchar_t pct[16]{};
        _snwprintf_s(pct, _TRUNCATE, L"%d%%%s", std::max(0, d.capacity), d.charging ? L"⚡" : L"");
        p.Text(D2D1::RectF(x + w - 48.0f, ry, x + w - 8.0f, ry + 31.0f), pct, bCol, 12.0f, WFontKind::Num, WAlign::Right);
    }
}

static void PaintWidgetPlayer(const WidgetKit& p, WidgetSlotState& slotSt, DesktopWidgetEngine& eng,
                              const MediaNowPlaying& m) {
    for (auto& rc : slotSt.mediaAppRc) rc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaPrevRc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaPlayRc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaNextRc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaShuffleRc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaRepeatRc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaSeekRc = D2D1::RectF(0, 0, 0, 0);
    slotSt.mediaBarRc = D2D1::RectF(0, 0, 0, 0);

    if (!m.active) {
        p.Text(D2D1::RectF(0.0f, 18.0f, p.cardW, 38.0f), L"Сейчас ничего не играет", p.fg, 15.0f, WFontKind::Semi, WAlign::Center);
        struct AppPill { const wchar_t* lbl; D2D1_COLOR_F bg; D2D1_COLOR_F fg; };
        AppPill apps[4] = {
            {L"Spotify", HexRgb(0x4ade80), HexRgb(0x0b2615)},
            {L"YouTube Music", HexRgb(0xff0033), HexRgb(0xffffff)},
            {L"Яндекс Музыка", HexRgb(0xffdb4d), HexRgb(0x1c1a00)},
            {L"SoundCloud", HexRgb(0xff5500), HexRgb(0xffffff)}
        };
        float ws[4]{};
        float totalOne = 0.0f;
        for (int i = 0; i < 4; ++i) {
            ws[i] = p.TextWidth(apps[i].lbl, WFontKind::Semi, 12.0f) + 22.0f;
            totalOne += ws[i];
        }
        bool oneRow = (totalOne + 18.0f) <= (p.cardW - 28.0f);
        auto drawRow = [&](int startI, int endI, float y) {
            float rowW = 6.0f * (endI - startI - 1);
            for (int i = startI; i < endI; ++i) rowW += ws[i];
            float x = (p.cardW - rowW) * 0.5f;
            for (int i = startI; i < endI; ++i) {
                D2D1_RECT_F b = D2D1::RectF(x, y, x + ws[i], y + 30.0f);
                slotSt.mediaAppRc[i] = b;
                p.Round(b, 15.0f, apps[i].bg);
                p.Text(b, apps[i].lbl, apps[i].fg, 12.0f, WFontKind::Semi, WAlign::Center);
                x += ws[i] + 6.0f;
            }
        };
        if (oneRow) {
            drawRow(0, 4, p.cardH - 54.0f);
        } else {
            drawRow(0, 2, p.cardH - 84.0f);
            drawRow(2, 4, p.cardH - 46.0f);
        }
        return;
    }

    // Cover bitmap upload / refresh on current render target
    if (!m.coverPbgra.empty() && m.coverW > 0 && m.coverH > 0) {
        if (!slotSt.coverBmp || slotSt.coverRtOwner != p.rt || slotSt.coverBmpSeq != m.coverSeq) {
            slotSt.coverBmp.Reset();
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (SUCCEEDED(p.rt->CreateBitmap(D2D1::SizeU(m.coverW, m.coverH),
                                             m.coverPbgra.data(), m.coverW * 4U, bp, &slotSt.coverBmp))) {
                slotSt.coverRtOwner = p.rt;
                slotSt.coverBmpSeq = m.coverSeq;
            }
        }
    } else {
        slotSt.coverBmp.Reset();
    }

    // Ambient horizontal cover glow across card
    if (slotSt.coverBmp) {
        D2D1_GRADIENT_STOP st[2] = {
            {0.0f, ColAlpha(m.coverAccent, 110.0f)},
            {0.75f, ColAlpha(m.coverAccent, 0.0f)}
        };
        p.Shade(D2D1::RectF(1.0f, 1.0f, p.cardW - 1.0f, p.cardH - 1.0f), kCardRadius, 0.0f, 0.0f, p.cardW, 0.0f, st, 2);
    }

    float side = p.cardH - 32.0f;
    D2D1_RECT_F cr = D2D1::RectF(16.0f, 16.0f, 16.0f + side, 16.0f + side);
    if (slotSt.coverBmp && p.factory) {
        ComPtr<ID2D1RoundedRectangleGeometry> cg;
        p.factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(cr, 14.0f, 14.0f), &cg);
        ComPtr<ID2D1Layer> lay;
        if (cg && SUCCEEDED(p.rt->CreateLayer(nullptr, &lay)) && lay) {
            p.rt->PushLayer(D2D1::LayerParameters(cr, cg.Get()), lay.Get());
            D2D1_SIZE_F bSz = slotSt.coverBmp->GetSize();
            float k = std::min(bSz.width / side, bSz.height / side);
            float sw = side * k, sh = side * k;
            D2D1_RECT_F srcR = D2D1::RectF((bSz.width - sw) * 0.5f, (bSz.height - sh) * 0.5f,
                                            (bSz.width + sw) * 0.5f, (bSz.height + sh) * 0.5f);
            p.rt->DrawBitmap(slotSt.coverBmp.Get(), cr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &srcR);
            p.rt->PopLayer();
        }
        p.Frame(cr, 14.0f, D2D1::ColorF(1, 1, 1, 60.0f / 255.0f), 1.0f);
    } else {
        p.Round(cr, 14.0f, D2D1::ColorF(0.5f, 0.5f, 0.55f, 70.0f / 255.0f));
        p.Text(cr, L"♫", D2D1::ColorF(1, 1, 1, 0.45f), 42.0f, WFontKind::Semi, WAlign::Center);
    }

    float x = cr.right + 16.0f;
    float w = p.cardW - 16.0f - x;
    p.Text(D2D1::RectF(x, 14.0f, x + w, 36.0f), m.title.empty() ? L"—" : m.title.c_str(), p.fg, 15.0f, WFontKind::Semi, WAlign::Left);
    p.Text(D2D1::RectF(x, 36.0f, x + w, 54.0f), m.artist.empty() ? m.appName.c_str() : m.artist.c_str(), p.dim, 12.0f, WFontKind::Ui, WAlign::Left);

    // 22-bar live WASAPI equalizer wave
    constexpr float topW = 58.0f;
    float step = w / 22.0f, half = (86.0f - topW) * 0.5f, mid = (86.0f + topW) * 0.5f;
    float bw = std::max(1.5f, step * 0.5f);
    D2D1_COLOR_F wc = ColAlpha(slotSt.coverBmp ? m.coverAccent : p.fg, 145.0f);
    for (int i = 0; i < 22; ++i) {
        float hBar = eng.mediaWave[i] * half;
        if (hBar >= 0.7f) {
            float bx = x + i * step + (step - bw) * 0.5f;
            p.Round(D2D1::RectF(bx, mid - hBar, bx + bw, mid + hBar), bw * 0.5f, wc);
        }
    }

    // Comet seek bar
    D2D1_RECT_F sBar = D2D1::RectF(x, 90.0f, x + w, 94.0f);
    slotSt.mediaBarRc = sBar;
    if (m.duration > 0.0 && m.canSeek) slotSt.mediaSeekRc = D2D1::RectF(x - 4.0f, 82.0f, x + w + 4.0f, 102.0f);
    double pos = slotSt.draggingSeek ? (slotSt.seekPreviewFrac * m.duration) : m.position;
    float frac = (m.duration > 0.0) ? std::clamp(static_cast<float>(pos / m.duration), 0.0f, 1.0f) : 0.0f;
    float bh = 4.0f, brr = 2.0f, mMorph = std::clamp(slotSt.morphSeek, 0.0f, 1.0f);
    float hx = sBar.left + brr + (w - bh) * frac;
    p.Round(sBar, brr, D2D1::ColorF(p.fg.r, p.fg.g, p.fg.b, 0.18f));
    float fillW = hx + brr - sBar.left;
    if (fillW > 1.0f) {
        float tailL = std::min(56.0f, fillW);
        D2D1_COLOR_F glowC = slotSt.coverBmp ? ColLighter(m.coverAccent, 1.15f) : p.fg;
        if (tailL > 4.0f && mMorph < 0.99f) {
            D2D1_GRADIENT_STOP tSt[2] = {{0.0f, D2D1::ColorF(glowC.r, glowC.g, glowC.b, 0.0f)},
                                          {1.0f, D2D1::ColorF(glowC.r, glowC.g, glowC.b, (1.0f - mMorph) * 0.52f)}};
            p.Shade(D2D1::RectF(hx + brr - tailL, sBar.top - 2.5f, hx + brr, sBar.bottom + 2.5f), 4.0f,
                    hx + brr - tailL, 0.0f, hx + brr, 0.0f, tSt, 2);
        }
        float k0 = std::max(0.0f, 1.0f - 12.0f * bh / std::max(1.0f, fillW));
        float k1 = std::max(k0, 1.0f - 5.0f * bh / std::max(1.0f, fillW));
        D2D1_GRADIENT_STOP cSt[4] = {
            {0.0f, D2D1::ColorF(p.fg.r, p.fg.g, p.fg.b, 0.66f + 0.34f * mMorph)},
            {k0,   D2D1::ColorF(p.fg.r, p.fg.g, p.fg.b, 0.66f + 0.34f * mMorph)},
            {k1,   D2D1::ColorF(p.fg.r, p.fg.g, p.fg.b, 0.90f + 0.10f * mMorph)},
            {1.0f, D2D1::ColorF(p.fg.r, p.fg.g, p.fg.b, 1.0f)}
        };
        p.Shade(D2D1::RectF(sBar.left, sBar.top, sBar.left + fillW, sBar.bottom), brr,
                sBar.left, 0.0f, sBar.left + fillW, 0.0f, cSt, 4);
    }
    if (mMorph > 0.01f) p.Dot(hx, 92.0f, brr + (6.5f - brr) * mMorph, p.fg);

    wchar_t curT[16]{}, durT[16]{};
    FormatMmSs(pos, curT, 16);
    FormatMmSs(m.duration, durT, 16);
    p.Text(D2D1::RectF(x, 98.0f, x + 60.0f, 112.0f), curT, p.dim, 10.0f, WFontKind::Ui, WAlign::Left);
    p.Text(D2D1::RectF(x + w - 60.0f, 98.0f, x + w, 112.0f), durT, p.dim, 10.0f, WFontKind::Ui, WAlign::Right);

    // Transport buttons (crisp vector glyphs: shuffle, prev, play/pause, next, repeat)
    float cyBtn = p.cardH - 26.0f, cxBtn = x + w * 0.5f;
    slotSt.mediaPrevRc = D2D1::RectF(cxBtn - 38.0f - 14.0f, cyBtn - 14.0f, cxBtn - 38.0f + 14.0f, cyBtn + 14.0f);
    slotSt.mediaPlayRc = D2D1::RectF(cxBtn - 19.0f, cyBtn - 19.0f, cxBtn + 19.0f, cyBtn + 19.0f);
    slotSt.mediaNextRc = D2D1::RectF(cxBtn + 38.0f - 14.0f, cyBtn - 14.0f, cxBtn + 38.0f + 14.0f, cyBtn + 14.0f);

    if (m.canShuffle) {
        float sx = cxBtn - 70.0f;
        slotSt.mediaShuffleRc = D2D1::RectF(sx - 11.0f, cyBtn - 11.0f, sx + 11.0f, cyBtn + 11.0f);
        D2D1_COLOR_F sc = m.shuffle ? kWGreen : p.dim;
        p.Line(sx - 6.0f, cyBtn - 4.0f, sx + 6.0f, cyBtn + 4.0f, sc, 1.5f);
        p.Line(sx - 6.0f, cyBtn + 4.0f, sx + 6.0f, cyBtn - 4.0f, sc, 1.5f);
        if (m.shuffle) p.Dot(sx, cyBtn + 13.0f, 1.6f, kWGreen);
    }
    if (m.canRepeat) {
        float rx = cxBtn + 70.0f;
        slotSt.mediaRepeatRc = D2D1::RectF(rx - 11.0f, cyBtn - 11.0f, rx + 11.0f, cyBtn + 11.0f);
        D2D1_COLOR_F rcCol = (m.repeat > 0) ? kWGreen : p.dim;
        p.Frame(D2D1::RectF(rx - 7.8f, cyBtn - 5.8f, rx + 7.8f, cyBtn + 5.8f), 4.3f, rcCol, 1.6f);
        if (m.repeat == 1) {
            p.Dot(rx, cyBtn + 0.5f, 3.6f, rcCol);
            p.Text(D2D1::RectF(rx - 4.0f, cyBtn - 3.5f, rx + 4.0f, cyBtn + 4.5f), L"1", HexRgb(0x0b2615), 7.0f, WFontKind::Semi, WAlign::Center);
        }
        if (m.repeat > 0) p.Dot(rx, cyBtn + 13.0f, 1.6f, kWGreen);
    }

    auto drawSkip = [&](float bx, float dir) {
        D2D1_POINT_2F tri[3] = {{bx - 6.0f * dir, cyBtn - 7.0f}, {bx + 4.0f * dir, cyBtn}, {bx - 6.0f * dir, cyBtn + 7.0f}};
        p.Poly(tri, 3, p.fg);
        float barX = bx + 4.0f * dir - (dir > 0.0f ? 0.0f : 3.0f);
        p.Round(D2D1::RectF(barX, cyBtn - 7.0f, barX + 3.0f, cyBtn + 7.0f), 1.0f, p.fg);
    };
    drawSkip(cxBtn - 38.0f, -1.0f);
    drawSkip(cxBtn + 38.0f, +1.0f);

    p.Dot(cxBtn, cyBtn, 19.0f, p.fg);
    D2D1_COLOR_F playInk = HexRgb(0x151517);
    if (m.playing) {
        p.Round(D2D1::RectF(cxBtn - 6.0f, cyBtn - 7.0f, cxBtn - 1.5f, cyBtn + 7.0f), 1.5f, playInk);
        p.Round(D2D1::RectF(cxBtn + 1.5f, cyBtn - 7.0f, cxBtn + 6.0f, cyBtn + 7.0f), 1.5f, playInk);
    } else {
        D2D1_POINT_2F tri[3] = {{cxBtn - 4.0f, cyBtn - 8.0f}, {cxBtn + 8.0f, cyBtn}, {cxBtn - 4.0f, cyBtn + 8.0f}};
        p.Poly(tri, 3, playInk);
    }
}

static void PaintWidgetClipboard(const WidgetKit& p, WidgetSlotState& slotSt, const DesktopWidgetEngine& eng,
                                 const FestiveConfig& cfg) {
    bool copied = (GetTickCount64() < eng.clipCopiedUntilMs);
    float cw = copied ? p.Chip(L"скопировано", kWGreen) : p.Chip(L"только в памяти", kWGray);
    p.Title(L"Буфер", cw);

    for (auto& rc : slotSt.clipRowRc) rc = D2D1::RectF(0, 0, 0, 0);
    slotSt.clipShownCount = 0;

    if (eng.clipEntries.empty()) {
        p.Text(D2D1::RectF(18.0f, 50.0f, p.cardW - 18.0f, p.cardH - 16.0f),
               L"Скопируй текст — он появится здесь.\nНа диск не сохраняется.",
               p.dim, 12.0f, WFontKind::Ui, WAlign::Left, true);
        return;
    }

    int room = std::clamp(static_cast<int>((p.cardH - 12.0f - 44.0f) / 27.0f), 1, 12);
    long long nowSec = static_cast<long long>(std::time(nullptr));
    float w = p.cardW - 36.0f;
    for (int i = 0; i < room && i < static_cast<int>(eng.clipEntries.size()); ++i) {
        const auto& item = eng.clipEntries[static_cast<size_t>(i)];
        float ry = 44.0f + i * 27.0f;
        D2D1_RECT_F q = D2D1::RectF(12.0f, ry, 24.0f + w, ry + 24.0f);
        slotSt.clipRowRc[i] = q;
        slotSt.clipShownCount = i + 1;
        p.Round(q, 9.0f, D2D1::ColorF(1, 1, 1, 16.0f / 255.0f));

        std::wstring line;
        if (cfg.clipWidgetMask) {
            size_t dots = std::min<size_t>(item.text.size(), 14);
            line = std::wstring(dots, L'•') + L"  " + std::to_wstring(item.text.size()) + L" симв.";
        } else {
            line = item.text;
        }
        p.Text(D2D1::RectF(q.left + 10.0f, q.top, q.right - 68.0f, q.bottom), line.c_str(), p.fg, 12.0f, WFontKind::Ui, WAlign::Left);

        long long ago = std::max(0LL, nowSec - item.epochSec);
        wchar_t agoBuf[24]{};
        if (ago < 10) wcsncpy_s(agoBuf, L"сейчас", _TRUNCATE);
        else if (ago < 60) _snwprintf_s(agoBuf, _TRUNCATE, L"%lld с", ago);
        else if (ago < 3600) _snwprintf_s(agoBuf, _TRUNCATE, L"%lld мин", ago / 60);
        else _snwprintf_s(agoBuf, _TRUNCATE, L"%lld ч", ago / 3600);
        p.Text(D2D1::RectF(q.left, q.top, q.right - 10.0f, q.bottom), agoBuf, p.dim, 11.0f, WFontKind::Ui, WAlign::Right);
    }
}

static void FormatNetSpeed(float bytesPerSec, wchar_t* out, size_t n) {
    double b = std::max(0.0, static_cast<double>(bytesPerSec) * 8.0);
    struct Unit { const wchar_t* name; double scale; };
    static constexpr Unit kU[3] = {{L"Гбит/с", 1e9}, {L"Мбит/с", 1e6}, {L"Кбит/с", 1e3}};
    for (const auto& u : kU) {
        if (b >= u.scale) {
            double q = b / u.scale;
            if (q < 100.0) _snwprintf_s(out, n, _TRUNCATE, L"%.1f %s", q, u.name);
            else _snwprintf_s(out, n, _TRUNCATE, L"%.0f %s", q, u.name);
            return;
        }
    }
    _snwprintf_s(out, n, _TRUNCATE, L"%.0f бит/с", b);
}

static void PaintWidgetNetwork(const WidgetKit& p, const NetworkLiveStats& net, const FestiveConfig& cfg) {
    float x = 18.0f, top = 14.0f, w = p.cardW - 36.0f, bottom = p.cardH - 14.0f;
    p.Text(D2D1::RectF(x, top, x + w, top + 20.0f), L"Сеть", p.fg, 15.0f, WFontKind::Semi, WAlign::Left);
    D2D1_COLOR_F dimC = ColAlpha(p.fg, 130.0f);
    D2D1_COLOR_F upC = HexRgb(0x34c77b);
    D2D1_COLOR_F dnC = p.accent;

    auto arrow = [&](float ax, float ay, bool down, D2D1_COLOR_F col) {
        float s = 6.0f, d = down ? 1.0f : -1.0f;
        p.Line(ax, ay - s * d, ax, ay + s * d, col, 2.4f);
        D2D1_POINT_2F v[3] = {{ax - s * 0.75f, ay + s * d * 0.25f}, {ax, ay + s * d}, {ax + s * 0.75f, ay + s * d * 0.25f}};
        p.Poly(v, 3, col, false, 2.4f);
    };

    float lastDn = net.downBps[NetworkLiveStats::kHistN - 1];
    float lastUp = net.upBps[NetworkLiveStats::kHistN - 1];
    wchar_t sDn[32]{}, sUp[32]{};
    FormatNetSpeed(lastDn, sDn, 32);
    FormatNetSpeed(lastUp, sUp, 32);

    if (cfg.netShape == 1) {
        const wchar_t* names[2] = {L"загрузка", L"отдача"};
        const wchar_t* vals[2] = {sDn, sUp};
        D2D1_COLOR_F cols[2] = {dnC, upC};
        for (int i = 0; i < 2; ++i) {
            float ry = top + 34.0f + i * 50.0f;
            arrow(x + 7.0f, ry + 13.0f, i == 0, cols[i]);
            p.Text(D2D1::RectF(x + 22.0f, ry, x + w, ry + 26.0f), vals[i], p.fg, 20.0f, WFontKind::Semi, WAlign::Left);
            p.Text(D2D1::RectF(x + 22.0f, ry + 25.0f, x + w, ry + 39.0f), names[i], dimC, 11.0f, WFontKind::Ui, WAlign::Left);
        }
        return;
    }

    for (int i = 0; i < 2; ++i) {
        float rx = x + i * w * 0.5f, ry = top + 30.0f;
        arrow(rx + 7.0f, ry + 11.0f, i == 0, (i == 0) ? dnC : upC);
        p.Text(D2D1::RectF(rx + 20.0f, ry, rx + w * 0.5f, ry + 22.0f), (i == 0) ? sDn : sUp, p.fg, 17.0f, WFontKind::Semi, WAlign::Left);
    }

    float gx = x, gy = top + 62.0f, gw = w, gb = bottom, gh = std::max(10.0f, gb - gy);
    float peak = 1.0f;
    for (int i = 0; i < NetworkLiveStats::kHistN; ++i) {
        peak = std::max({peak, net.downBps[i], net.upBps[i]});
    }
    p.Line(gx, gb, gx + gw, gb, dimC, 1.0f, true);

    if (p.factory) {
        auto drawSeries = [&](const float* vals, D2D1_COLOR_F col) {
            D2D1_POINT_2F pts[NetworkLiveStats::kHistN]{};
            for (int i = 0; i < NetworkLiveStats::kHistN; ++i) {
                pts[i] = {gx + gw * (static_cast<float>(i) / (NetworkLiveStats::kHistN - 1)),
                          gb - gh * (vals[i] / peak) * 0.95f};
            }
            ComPtr<ID2D1PathGeometry> fillG, strokeG;
            p.factory->CreatePathGeometry(&fillG);
            p.factory->CreatePathGeometry(&strokeG);
            if (fillG && strokeG) {
                ComPtr<ID2D1GeometrySink> fs, ss;
                if (SUCCEEDED(fillG->Open(&fs)) && SUCCEEDED(strokeG->Open(&ss)) && fs && ss) {
                    fs->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
                    ss->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
                    for (int i = 1; i < NetworkLiveStats::kHistN; ++i) {
                        float mx = (pts[i - 1].x + pts[i].x) * 0.5f;
                        auto bz = D2D1::BezierSegment({mx, pts[i - 1].y}, {mx, pts[i].y}, pts[i]);
                        fs->AddBezier(bz);
                        ss->AddBezier(bz);
                    }
                    D2D1_POINT_2F cls[2] = {{gx + gw, gb}, {gx, gb}};
                    fs->AddLines(cls, 2);
                    fs->EndFigure(D2D1_FIGURE_END_CLOSED);
                    ss->EndFigure(D2D1_FIGURE_END_OPEN);
                    fs->Close();
                    ss->Close();
                    D2D1_GRADIENT_STOP st[2] = {{0.0f, ColAlpha(col, 90.0f)}, {1.0f, ColAlpha(col, 0.0f)}};
                    if (auto gbBrush = p.Grad(0.0f, gy, 0.0f, gb, st, 2)) p.rt->FillGeometry(fillG.Get(), gbBrush.Get());
                    if (auto sb = p.Brush(col)) p.rt->DrawGeometry(strokeG.Get(), sb.Get(), 2.0f, p.roundStroke.Get());
                }
            }
        };
        drawSeries(net.upBps, upC);
        drawSeries(net.downBps, dnC);
    }
}

static void PaintWidgetWeather(const WidgetKit& p, const WeatherSnapshot& wx, const FestiveConfig& cfg) {
    const wchar_t* cTxt = !wx.errorText.empty() ? L"нет сети" : (!wx.valid ? L"загрузка" : L"сейчас");
    D2D1_COLOR_F cCol = !wx.errorText.empty() ? kWRed : (!wx.valid ? kWGray : kWGreen);
    float cw = p.Chip(cTxt, cCol);
    std::wstring city = wx.city.empty() ? cfg.weatherCity : wx.city;
    p.Title(city.c_str(), cw);

    if (!wx.valid) {
        p.Text(D2D1::RectF(18.0f, 52.0f, p.cardW - 18.0f, 84.0f),
               wx.errorText.empty() ? L"загрузка…" : wx.errorText.c_str(),
               p.dim, 13.0f, WFontKind::Semi, WAlign::Right);
        return;
    }

    DrawWeatherVectorIcon(p, WeatherKindForWmo(wx.wmoCode, wx.isDay), 18.0f, 39.0f, 52.0f);
    wchar_t tMain[16]{};
    _snwprintf_s(tMain, _TRUNCATE, L"%+d°", wx.tempC);
    p.Text(D2D1::RectF(72.0f, 43.0f, 172.0f, 91.0f), tMain, p.fg, 36.0f, WFontKind::Light, WAlign::Left);
    p.Text(D2D1::RectF(150.0f, 50.0f, p.cardW - 18.0f, 68.0f), wx.conditionText.c_str(), p.fg, 13.0f, WFontKind::Semi, WAlign::Right);

    if (cfg.weatherShape == 1) {
        wchar_t comp[96]{};
        _snwprintf_s(comp, _TRUNCATE, L"Ощущается %+d° · Ветер %.0f м/с · Влажность %d%%",
                     wx.feelsLikeC, wx.windMs, wx.humidityPct);
        p.Text(D2D1::RectF(18.0f, p.cardH - 42.0f, p.cardW - 18.0f, p.cardH - 18.0f), comp, p.dim, 12.0f, WFontKind::Ui, WAlign::Left);
        return;
    }

    if (!wx.sunriseStr.empty() && !wx.sunsetStr.empty()) {
        wchar_t sunBuf[48]{};
        _snwprintf_s(sunBuf, _TRUNCATE, L"восход %s · закат %s", wx.sunriseStr.c_str(), wx.sunsetStr.c_str());
        p.Text(D2D1::RectF(130.0f, 67.0f, p.cardW - 18.0f, 83.0f), sunBuf, p.dim, 11.0f, WFontKind::Ui, WAlign::Right);
    }

    // 2x3 weather details grid
    struct Metric { std::wstring lbl; std::wstring val; };
    std::vector<Metric> mets;
    {
        wchar_t buf[32]{};
        _snwprintf_s(buf, _TRUNCATE, L"%+d°", wx.feelsLikeC);
        mets.push_back({L"ощущается", buf});
    }
    if (wx.pressureMmHg > 0) {
        wchar_t buf[32]{};
        _snwprintf_s(buf, _TRUNCATE, L"%d мм", wx.pressureMmHg);
        mets.push_back({L"давление", buf});
    }
    {
        static const wchar_t* kDirs[8] = {L"С",L"СВ",L"В",L"ЮВ",L"Ю",L"ЮЗ",L"З",L"СЗ"};
        wchar_t wBuf[48]{};
        if (wx.windMs < 0.5f) wcsncpy_s(wBuf, L"штиль", _TRUNCATE);
        else {
            const wchar_t* d = (wx.windDirDeg >= 0) ? kDirs[static_cast<int>((wx.windDirDeg + 22.5f) / 45.0f) % 8] : L"";
            if (wx.windGustMs >= wx.windMs + 2.0f)
                _snwprintf_s(wBuf, _TRUNCATE, L"%s%s%.0f м/с, до %.0f", d, *d ? L" " : L"", wx.windMs, wx.windGustMs);
            else
                _snwprintf_s(wBuf, _TRUNCATE, L"%s%s%.0f м/с", d, *d ? L" " : L"", wx.windMs);
        }
        mets.push_back({L"ветер", wBuf});
    }
    {
        wchar_t buf[24]{};
        _snwprintf_s(buf, _TRUNCATE, L"%d%%", wx.humidityPct);
        size_t pos = std::min<size_t>(3, mets.size());
        mets.insert(mets.begin() + pos, {L"влажность", buf});
    }
    if (wx.precipMaxPct >= 0) {
        wchar_t buf[24]{};
        _snwprintf_s(buf, _TRUNCATE, L"%d%%", wx.precipMaxPct);
        mets.push_back({L"осадки", buf});
    }
    if (wx.uvMax >= 0) {
        const wchar_t* uLvl = (wx.uvMax < 3) ? L"низкий" : (wx.uvMax < 6 ? L"средний" : L"высокий");
        wchar_t buf[32]{};
        _snwprintf_s(buf, _TRUNCATE, L"%d · %s", wx.uvMax, uLvl);
        mets.push_back({L"УФ", buf});
    }
    for (size_t i = 0; i < std::min<size_t>(mets.size(), 6); ++i) {
        float mx = 18.0f + (i % 3) * 108.7f;
        float my = 98.0f + (i / 3) * 35.0f;
        p.Text(D2D1::RectF(mx, my, mx + 102.0f, my + 14.0f), mets[i].lbl.c_str(), p.dim, 10.0f, WFontKind::Ui, WAlign::Left);
        p.Text(D2D1::RectF(mx, my + 14.0f, mx + 104.0f, my + 32.0f), mets[i].val.c_str(), p.fg, 13.0f, WFontKind::Semi, WAlign::Left);
    }

    // 6-column hourly (+2h..+12h)
    const auto& hrSrc = !wx.hours2h.empty() ? wx.hours2h : wx.hours;
    for (size_t k = 0; k < std::min<size_t>(hrSrc.size(), 6); ++k) {
        const auto& h = hrSrc[k];
        float hx = 18.0f + 53.67f * k;
        bool pop = h.precipProb >= 1;
        float y0 = pop ? 183.0f : 187.0f;
        float y1 = pop ? 200.0f : 210.0f;
        float y2 = pop ? 220.0f : 232.0f;
        p.Text(D2D1::RectF(hx - 3.0f, y0 - 8.0f, hx + 50.67f, y0 + 8.0f), h.timeStr.c_str(), p.dim, 10.0f, WFontKind::Ui, WAlign::Center);
        DrawWeatherVectorIcon(p, WeatherKindForWmo(h.wmoCode, h.isDay), hx + 13.8f, y1 - 10.0f, 20.0f);
        wchar_t tb[16]{};
        _snwprintf_s(tb, _TRUNCATE, L"%+d°", h.tempC);
        p.Text(D2D1::RectF(hx - 3.0f, y2 - 9.0f, hx + 50.67f, y2 + 9.0f), tb, p.fg, 12.0f, WFontKind::Semi, WAlign::Center);
        if (pop) {
            wchar_t pb[16]{};
            _snwprintf_s(pb, _TRUNCATE, L"%d%%", h.precipProb);
            p.Text(D2D1::RectF(hx - 3.0f, 228.0f, hx + 50.67f, 244.0f), pb, HexRgb(0x5ab8ff), 10.0f, WFontKind::Ui, WAlign::Center);
        }
    }

    // 3-column daily forecast
    static const wchar_t* kDays[7] = {L"Пн",L"Вт",L"Ср",L"Чт",L"Пт",L"Сб",L"Вс"};
    for (size_t i = 0; i < std::min<size_t>(wx.days.size(), 3); ++i) {
        const auto& d = wx.days[i];
        float dx = 18.0f + 107.33f * i;
        p.Text(D2D1::RectF(dx, 260.0f, dx + 101.33f, 278.0f), kDays[std::clamp(d.weekdayIdx, 0, 6)], p.dim, 12.0f, WFontKind::Ui, WAlign::Center);
        DrawWeatherVectorIcon(p, WeatherKindForWmo(d.wmoCode, true), dx + 38.67f, 277.0f, 24.0f);
        wchar_t dbuf[32]{};
        _snwprintf_s(dbuf, _TRUNCATE, L"%+d° / %+d°", d.hiC, d.loC);
        p.Text(D2D1::RectF(dx, 301.0f, dx + 101.33f, 319.0f), dbuf, p.dim, 12.0f, WFontKind::Ui, WAlign::Center);
    }
    p.Text(D2D1::RectF(18.0f, 324.0f, p.cardW - 18.0f, 340.0f), L"Open-Meteo", p.dim, 10.0f, WFontKind::Ui, WAlign::Left);
}

static void PaintWidgetSystem(const WidgetKit& p, const PcSpecsInfo& specs, const std::vector<SysDiskEntry>& disks) {
    float cpu = static_cast<float>(specs.cpuPercent);
    float memPct = (specs.ramTotalGb > 0.1f) ? (specs.ramUsedGb / specs.ramTotalGb * 100.0f) : 0.0f;
    const wchar_t* cTxt = (cpu > 85.0f || memPct > 90.0f) ? L"перегрузка" : ((cpu > 65.0f || memPct > 80.0f) ? L"нагрузка" : L"норма");
    D2D1_COLOR_F cCol = (cpu > 85.0f || memPct > 90.0f) ? kWRed : ((cpu > 65.0f || memPct > 80.0f) ? kWAmber : kWGreen);
    float cw = p.Chip(cTxt, cCol);
    p.Title(L"Система", cw);

    struct Row { std::wstring name; float pct; std::wstring val; };
    std::vector<Row> rows;
    wchar_t cBuf[24]{}, mBuf[48]{};
    _snwprintf_s(cBuf, _TRUNCATE, L"%d%%", specs.cpuPercent);
    _snwprintf_s(mBuf, _TRUNCATE, L"%.1f/%.0f ГБ", specs.ramUsedGb, specs.ramTotalGb);
    rows.push_back({L"ЦП", cpu, cBuf});
    rows.push_back({L"Память", memPct, mBuf});
    for (const auto& d : disks) {
        wchar_t dBuf[32]{};
        _snwprintf_s(dBuf, _TRUNCATE, L"своб. %.0f ГБ", d.freeGb);
        rows.push_back({d.name, d.usedPct, dBuf});
    }

    float x = 18.0f, w = p.cardW - 36.0f;
    size_t maxRows = static_cast<size_t>(std::max(2, static_cast<int>((p.cardH - 52.0f) / 26.0f)));
    for (size_t i = 0; i < std::min(rows.size(), maxRows); ++i) {
        float ry = 48.0f + i * 26.0f;
        p.Text(D2D1::RectF(x, ry, x + 62.0f, ry + 18.0f), rows[i].name.c_str(), p.fg, 12.0f, WFontKind::Ui, WAlign::Left);
        p.Bar(x + 62.0f, ry + 6.0f, w - 62.0f - 92.0f - 10.0f, 6.0f, rows[i].pct / 100.0f, LevelCol(rows[i].pct));
        p.Text(D2D1::RectF(x + w - 92.0f, ry, x + w, ry + 18.0f), rows[i].val.c_str(), p.dim, 12.0f, WFontKind::Ui, WAlign::Right);
    }
}

static void PaintWidgetQuick(const WidgetKit& p, WidgetSlotState& slotSt) {
    p.Text(D2D1::RectF(16.0f, 14.0f, p.cardW - 16.0f, 34.0f), L"Быстрые кнопки", p.fg, 15.0f, WFontKind::Semi, WAlign::Left);
    struct QBtn { const wchar_t* key; const wchar_t* lbl; uint32_t hex; };
    static constexpr QBtn kQ[5] = {
        {L"lock",     L"Блок",      0x2f6bff},
        {L"screen",   L"Экран",     0x3c4a63},
        {L"snip",     L"Ножницы",   0xe5486b},
        {L"bin",      L"Корзина",   0x16a3c9},
        {L"settings", L"Параметры", 0x6b7280}
    };
    float col = (p.cardW - 32.0f) / 5.0f;
    for (int i = 0; i < 5; ++i) {
        float qx = 16.0f + col * i + (col - 52.0f) * 0.5f;
        float qy = 60.0f;
        D2D1_RECT_F q = D2D1::RectF(qx, qy, qx + 52.0f, qy + 52.0f);
        slotSt.quickBtnRc[i] = D2D1::RectF(q.left - 4.0f, q.top - 4.0f, q.right + 4.0f, q.bottom + 26.0f);
        p.Round(q, 52.0f * 0.28f, HexRgb(kQ[i].hex));

        // Crisp white vector glyph (exact match to quick.rs)
        float gx = qx + 26.0f, gy = qy + 26.0f, h = 52.0f * 0.21f, w = h * 0.24f;
        D2D1_COLOR_F wc = D2D1::ColorF(1, 1, 1, 1);
        auto ln = [&](float x0, float y0, float x1, float y1) {
            p.Line(gx + x0 * h, gy + y0 * h, gx + x1 * h, gy + y1 * h, wc, w);
        };
        if (i == 0) { // Lock
            p.Circle(gx, gy - h * 0.42f, h * 0.55f, wc, w);
            p.Round(D2D1::RectF(gx - h * 0.85f, gy - h * 0.15f, gx + h * 0.85f, gy + h * 1.0f), h * 0.2f, wc);
        } else if (i == 1) { // Screen off + crescent
            p.Frame(D2D1::RectF(gx - h, gy - h * 0.75f, gx + h, gy + h * 0.55f), h * 0.15f, wc, w);
            ln(-0.4f, 0.9f, 0.4f, 0.9f);
            p.Dot(gx - h * 0.06f, gy - h * 0.10f, h * 0.30f, wc);
            p.Dot(gx + h * 0.14f, gy - h * 0.22f, h * 0.24f, HexRgb(kQ[i].hex));
        } else if (i == 2) { // Snip scissors
            p.Circle(gx - 0.45f * h, gy + 0.55f * h, h * 0.28f, wc, w);
            p.Circle(gx + 0.45f * h, gy + 0.55f * h, h * 0.28f, wc, w);
            ln(-0.25f, 0.35f, 0.55f, -0.9f);
            ln(0.25f, 0.35f, -0.55f, -0.9f);
        } else if (i == 3) { // Recycle bin
            ln(-1.0f, -0.6f, 1.0f, -0.6f);
            ln(-0.3f, -0.85f, 0.3f, -0.85f);
            D2D1_POINT_2F bPts[4] = {
                {gx - 0.75f * h, gy - 0.45f * h},
                {gx - 0.55f * h, gy + 1.0f * h},
                {gx + 0.55f * h, gy + 1.0f * h},
                {gx + 0.75f * h, gy - 0.45f * h}
            };
            p.Poly(bPts, 4, wc, false, w);
            ln(-0.25f, -0.2f, -0.25f, 0.7f);
            ln(0.25f, -0.2f, 0.25f, 0.7f);
        } else { // Settings gear
            for (int k = 0; k < 8; ++k) {
                float a = k * 0.78539816f, cs = std::cos(a), sn = std::sin(a);
                ln(cs * 0.6f, sn * 0.6f, cs * 0.98f, sn * 0.98f);
            }
            p.Circle(gx, gy, h * 0.62f, wc, w);
            p.Circle(gx, gy, h * 0.22f, wc, w);
        }

        p.Text(D2D1::RectF(gx - 31.0f, q.bottom + 4.0f, gx + 31.0f, q.bottom + 20.0f),
               kQ[i].lbl, ColAlpha(p.fg, 150.0f), 10.0f, WFontKind::Ui, WAlign::Center);
    }
}

void RenderDesktopWidgetSlot(int slot, const FestiveConfig& cfg, bool forceRepaint) {
    HWND hwnd = g_widgetHwnds[slot];
    if (!hwnd) return;
    auto& w = g_sim.desk.slots[slot];

    bool enabled = false;
    int cfgX = -1, cfgY = -1;
    const int folderCat = FolderCategoryForSlot(slot);
    switch (slot) {
    case 0: enabled = cfg.nyWidgetEnabled;      cfgX = cfg.nyWidgetX;      cfgY = cfg.nyWidgetY;      break;
    case 1: enabled = cfg.pcWidgetEnabled;      cfgX = cfg.pcWidgetX;      cfgY = cfg.pcWidgetY;      break;
    case 2: enabled = cfg.batWidgetEnabled;     cfgX = cfg.batWidgetX;     cfgY = cfg.batWidgetY;     break;
    case 3: enabled = cfg.mediaWidgetEnabled;   cfgX = cfg.mediaWidgetX;   cfgY = cfg.mediaWidgetY;   break;
    case 4: enabled = cfg.clipWidgetEnabled;    cfgX = cfg.clipWidgetX;    cfgY = cfg.clipWidgetY;    break;
    case 5: enabled = cfg.netWidgetEnabled;     cfgX = cfg.netWidgetX;     cfgY = cfg.netWidgetY;     break;
    case 6: enabled = cfg.weatherWidgetEnabled; cfgX = cfg.weatherWidgetX; cfgY = cfg.weatherWidgetY; break;
    case 7: enabled = cfg.sysWidgetEnabled;     cfgX = cfg.sysWidgetX;     cfgY = cfg.sysWidgetY;     break;
    case 8: enabled = cfg.folderWidgetEnabled;  cfgX = cfg.folderWidgetX;  cfgY = cfg.folderWidgetY;  break;
    case 9: enabled = cfg.quickWidgetEnabled;   cfgX = cfg.quickWidgetX;   cfgY = cfg.quickWidgetY;   break;
    case 10: case 11: case 12:
        enabled = cfg.folderWidgetEnabled;
        cfgX = cfg.folderExtraX[slot - 10];
        cfgY = cfg.folderExtraY[slot - 10];
        break;
    default: break;
    }

    const uint32_t curFolderGen = g_folderRefreshGen.load(std::memory_order_relaxed);
    if (folderCat >= 0 && enabled) {
        if (w.lastFolderGen != curFolderGen) {
            w.folderIcons.clear();
            w.folderItems = ScanCategoryFolder(folderCat);
            w.lastFolderGen = curFolderGen;
            w.showingManualFolder = false;
            if (slot == 8 && w.folderItems.empty() && !AnyCategoryHasItems()) {
                w.showingManualFolder = true;
            }
        }
        if (slot == 8) {
            if (!AnyCategoryHasItems()) {
                SyncFolderItemsFromConfig(cfg.folderItems);
                w.folderItems = g_sim.desk.folderEntries;
                w.showingManualFolder = true;
            } else if (w.folderItems.empty()) {
                enabled = false;
            }
        } else if (w.folderItems.empty()) {
            enabled = false;
        }
    }

    HMONITOR mon = GetPrimaryMonitorRect(g_sim.monRc);
    if (!enabled || IsFullscreenBlockingFestive(mon)) {
        if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
        if (!enabled && (w.dib.memDc || w.dcRt)) {
            w.folderIcons.clear();
            w.iconRtOwner = nullptr;
            w.dib.Destroy();
            w.dcRt.Reset();
            w.lastSig.clear();
        }
        return;
    }

    std::vector<SysDiskEntry> sysDisks;
    if (slot == 7) sysDisks = GetCachedSystemDisks();

    const float scale = (cfg.nyWidgetScale == 0) ? 0.84f : (cfg.nyWidgetScale == 2 ? 1.22f : 1.0f);
    float dipW = GridDim(2);
    float dipH = GridDim(1);
    if (slot == 0) {
        int cols = (cfg.countdownShape == 1) ? 1 : 2;
        dipW = GridDim(cols) * scale;
        dipH = GridDim(1) * scale;
    } else if (slot == 1) {
        int cols = (cfg.pcShape == 1) ? 1 : 2;
        dipW = GridDim(cols) * scale;
        dipH = GridDim(1) * scale;
    } else if (slot == 2 || slot == 3 || slot == 9) {
        dipW = GridDim(2) * scale;
        dipH = GridDim(1) * scale;
    } else if (slot == 4) {
        int rows = (cfg.clipShape == 1) ? 2 : 1;
        dipW = GridDim(2) * scale;
        dipH = GridDim(rows) * scale;
    } else if (slot == 5) {
        int cols = (cfg.netShape == 1) ? 1 : 2;
        dipW = GridDim(cols) * scale;
        dipH = GridDim(1) * scale;
    } else if (slot == 6) {
        int rows = (cfg.weatherShape == 1) ? 1 : 2;
        dipW = GridDim(2) * scale;
        dipH = GridDim(rows) * scale;
    } else if (slot == 7) {
        float needH = 48.0f + static_cast<float>(2 + sysDisks.size()) * 26.0f + 10.0f;
        int rows = std::clamp(static_cast<int>(std::ceil((needH + kGridGap) / (kGridCell + kGridGap))), 1, 2);
        dipW = GridDim(2) * scale;
        dipH = GridDim(rows) * scale;
    } else if (folderCat >= 0) {
        int gIdx = std::clamp(cfg.folderGridIdx, 0, 6);
        auto [fc, fr] = kFolderGridSizes[gIdx];
        dipW = GridDim(fc) * scale;
        dipH = GridDim(fr) * scale;
    }

    HDC screenDc = GetDC(nullptr);
    UINT dpiX = 96;
    if (screenDc) {
        int logPx = GetDeviceCaps(screenDc, LOGPIXELSX);
        if (logPx >= 96) dpiX = static_cast<UINT>(logPx);
    }
    const float dpiScale = static_cast<float>(dpiX) / 96.0f;
    const float aspectX = GetDisplayStretchInfo(mon).compScaleX;
    w.dpiScale = dpiScale * scale;
    w.aspectX = aspectX;
    const int wPx = std::max(80, static_cast<int>(std::ceil(dipW * dpiScale * aspectX)));
    const int hPx = std::max(44, static_cast<int>(std::ceil(dipH * dpiScale)));
    w.widthPx = wPx;
    w.heightPx = hPx;

    static constexpr int kDefaultTopOffsets[kWidgetCount] = { 48, 232, 416, 600, 48, 232, 416, 784, 48, 784, 232, 48, 232 };
    int posX = cfgX;
    int posY = cfgY;
    if (w.dragging && w.curX >= g_sim.monRc.left) {
        posX = w.curX;
        posY = w.curY;
    } else {
        if (posX < g_sim.monRc.left || posX > g_sim.monRc.right - 60) {
            if (folderCat >= 0) {
                posX = g_sim.monRc.left + 28;
                if (folderCat >= 2) posX = g_sim.monRc.left + 28 + wPx + 14;
                if (posX + wPx > g_sim.monRc.right - 16) posX = g_sim.monRc.left + 28;
            } else {
                posX = (slot >= 4 && slot <= 7) ? (g_sim.monRc.right - wPx * 2 - 44) : (g_sim.monRc.right - wPx - 28);
                if (posX < g_sim.monRc.left + 16) posX = g_sim.monRc.right - wPx - 28;
            }
        }
        if (posX + wPx > g_sim.monRc.right - 8) posX = std::max<int>(g_sim.monRc.left + 8, g_sim.monRc.right - wPx - 8);
        if (posY < g_sim.monRc.top || posY > g_sim.monRc.bottom - 60) {
            posY = g_sim.monRc.top + ((folderCat == 0 || folderCat == 2) ? 48 : (folderCat == 1 || folderCat == 3) ? (48 + hPx + 14) : kDefaultTopOffsets[slot]);
        }
        w.curX = posX;
        w.curY = posY;
    }

    // Gather per-slot live data + dirty signature
    SYSTEMTIME st{};
    GetLocalTime(&st);
    PcSpecsInfo specs{};
    std::vector<BatteryDeviceInfo> devs;
    WeatherSnapshot wx{};
    const ULONGLONG nowMs = GetTickCount64();

    const int activeTid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    std::wstring sig = std::to_wstring(slot) + L"|" + std::to_wstring(cfg.nyWidgetStyle) + L"|" +
                       std::to_wstring(cfg.nyWidgetOpacity) + L"|" + std::to_wstring(cfg.nyWidgetScale) + L"|" +
                       std::to_wstring(cfg.nyWidgetAccent) + L"|" + std::to_wstring(activeTid) + L"|" + (w.hover ? L"H" : L"N") + L"|" +
                       (cfg.nyWidgetLocked ? L"L" : L"U") + L"|" +
                       std::to_wstring(static_cast<int>(aspectX * 100.0f)) + L"|" +
                       std::to_wstring(static_cast<int>(w.jellyScale * 100.0f)) + L"|" +
                       std::to_wstring(static_cast<int>(w.jellyTilt * 20.0f)) + L"|" +
                       std::to_wstring(wPx) + L"x" + std::to_wstring(hPx);

    if (slot == 0) {
        sig += L"|" + std::to_wstring(st.wYear) + L"-" + std::to_wstring(st.wMonth) + L"-" +
               std::to_wstring(st.wDay) + L":" + std::to_wstring(st.wHour) + L":" + std::to_wstring(st.wMinute) +
               L"|" + std::to_wstring(cfg.countdownShape) + L"|" + cfg.countdownDate + L"|" + cfg.countdownName;
    } else if (slot == 1) {
        specs = GetPcSpecsSnapshot();
        sig += L"|" + std::to_wstring(cfg.pcShape) + L"|" + std::to_wstring(specs.cpuPercent) + L":" +
               std::to_wstring(specs.gpuPercent) + L":" + std::to_wstring(specs.gpuTempCelsius) + L":" +
               std::to_wstring(static_cast<int>(specs.gpuVramUsedGb * 10)) + L":" +
               std::to_wstring(specs.gpuPowerW) + L":" + std::to_wstring(specs.gpuFanRpm);
    } else if (slot == 7) {
        specs = GetPcSpecsSnapshot();
        sig += L"|" + std::to_wstring(specs.cpuPercent) + L":" + std::to_wstring(static_cast<int>(specs.ramUsedGb * 10)) +
               L":" + std::to_wstring(sysDisks.size());
        for (const auto& d : sysDisks) sig += L"|" + d.name + L":" + std::to_wstring(static_cast<int>(d.freeGb));
    } else if (slot == 2) {
        devs = GetBatteryDevicesSnapshot();
        for (size_t i = 0; i < devs.size() && i < 3; ++i) {
            sig += L"|" + devs[i].name + L":" + std::to_wstring(devs[i].capacity) +
                   (devs[i].charging ? L"+" : L"");
        }
        if (devs.empty()) sig += L"|empty";
    } else if (slot == 3) {
        const auto& m = g_sim.desk.media;
        int posQ = static_cast<int>(m.position * 4.0);
        int waveSum = 0;
        for (int wi = 0; wi < 22; wi += 3) waveSum += static_cast<int>(g_sim.desk.mediaWave[wi] * 40.0f);
        sig += L"|" + std::wstring(m.active ? (m.playing ? L"1" : L"0") : L"x") + L"|" +
               m.songKey + L"|" + std::to_wstring(m.coverSeq) + L"|" + std::to_wstring(posQ) + L"|" +
               std::to_wstring(m.shuffle ? 1 : 0) + std::to_wstring(m.repeat) + L"|" +
               std::to_wstring(w.draggingSeek ? static_cast<int>(w.seekPreviewFrac * 100.0f) : -1) + L"|" +
               std::to_wstring(static_cast<int>(w.morphSeek * 20.0f)) + L"|" + std::to_wstring(waveSum);
    } else if (slot == 4) {
        bool clipFlash = (nowMs < g_sim.desk.clipCopiedUntilMs);
        sig += L"|" + std::to_wstring(cfg.clipShape) + L"|" + std::to_wstring(g_sim.desk.clipEntries.size()) +
               (cfg.clipWidgetMask ? L"M" : L"V") + (clipFlash ? L"C" : L"N");
        if (!g_sim.desk.clipEntries.empty()) {
            sig += L"|" + g_sim.desk.clipEntries[0].text + L"@" + std::to_wstring(std::time(nullptr) / 10);
        }
    } else if (slot == 5) {
        SampleNetworkSpeed(nowMs);
        sig += L"|" + std::to_wstring(cfg.netShape) + L"|" + std::to_wstring(static_cast<int>(g_sim.desk.net.downMbps * 100.0f)) +
               L":" + std::to_wstring(static_cast<int>(g_sim.desk.net.upMbps * 100.0f)) + L":" + std::to_wstring(g_sim.desk.net.histCount);
    } else if (slot == 6) {
        wx = GetWeatherSnapshot();
        sig += L"|" + std::to_wstring(cfg.weatherShape) + L"|" + wx.city + L"|" +
               (wx.valid ? std::to_wstring(wx.tempC) + L":" + std::to_wstring(wx.wmoCode) + L":" +
                           std::to_wstring(wx.humidityPct) + L":" + std::to_wstring(wx.windDirDeg)
                         : (wx.errorText.empty() ? L"wait" : wx.errorText));
    } else if (folderCat >= 0) {
        sig += L"|fg:" + std::to_wstring(curFolderGen) + L"|g:" + std::to_wstring(cfg.folderGridIdx) +
               L"|lb:" + (cfg.folderShowLabels ? L"1" : L"0") + L"|pr:" + std::to_wstring(w.folderPressedIdx) +
               L"|m:" + (w.showingManualFolder ? L"1" : L"0") + L"|n:" + std::to_wstring(w.folderItems.size());
        if (w.showingManualFolder) sig += L"|" + cfg.folderItems;
    } else if (slot == 9) {
        sig += L"|quick";
    }

    const bool wasVis = IsWindowVisible(hwnd) != FALSE;
    if (!forceRepaint && wasVis && sig == w.lastSig) {
        if (screenDc) ReleaseDC(nullptr, screenDc);
        return;
    }

    g_sim.desk.Ensure();
    if (!w.dcRt || !w.dib.Ensure(screenDc, wPx, hPx)) {
        if (screenDc) ReleaseDC(nullptr, screenDc);
        return;
    }

    RECT bindRc{0, 0, wPx, hPx};
    w.dcRt->SetDpi(96.0f * dpiScale, 96.0f * dpiScale);
    if (SUCCEEDED(w.dcRt->BindDC(w.dib.memDc, &bindRc))) {
        auto* rt = w.dcRt.Get();
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Scale(aspectX, 1.0f));
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const D2D1_COLOR_F accent = AccentForWidget(cfg.nyWidgetAccent);
        const float op = std::clamp(cfg.nyWidgetOpacity, 0, 100) / 100.0f;

        D2D1_COLOR_F bgCol{};
        D2D1_COLOR_F borderCol{};
        const int activeTid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
        const bool showAccRim = (cfg.nyWidgetAccent > 0) || (activeTid == 10) || (activeTid == 7) || (activeTid == 2);
        if (cfg.nyWidgetStyle == 0) {
            bgCol = D2D1::ColorF(0.08f, 0.11f, 0.16f, std::max(0.005f, op * 0.42f));
            borderCol = showAccRim
                ? D2D1::ColorF(accent.r, accent.g, accent.b, std::max(0.24f, op * 0.55f + (w.hover ? 0.25f : 0.0f)))
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, std::max(0.02f, op * 0.36f + (w.hover ? 0.25f : 0.0f)));
        } else if (cfg.nyWidgetStyle == 1) {
            bgCol = D2D1::ColorF(0.08f, 0.14f, 0.22f, std::max(0.04f, op * 0.78f));
            borderCol = D2D1::ColorF(accent.r, accent.g, accent.b, 0.32f + op * 0.45f);
        } else if (cfg.nyWidgetStyle == 2) {
            bgCol = D2D1::ColorF(0.11f, 0.12f, 0.16f, std::max(0.08f, op * 0.86f));
            borderCol = showAccRim
                ? D2D1::ColorF(accent.r, accent.g, accent.b, 0.36f + op * 0.36f)
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f + op * 0.24f);
        } else {
            bgCol = D2D1::ColorF(0.07f, 0.09f, 0.12f, std::max(0.18f, 0.20f + op * 0.76f));
            borderCol = D2D1::ColorF(accent.r, accent.g, accent.b, 0.48f + op * 0.45f);
        }
        if (w.hover) bgCol.a = std::min(0.96f, bgCol.a + 0.09f);

        ComPtr<ID2D1SolidColorBrush> bgBr, brdBr, txtBr, mutBr, accBr, shdBr, dangerBr, okBr;
        rt->CreateSolidColorBrush(bgCol, &bgBr);
        rt->CreateSolidColorBrush(borderCol, &brdBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.98f), &txtBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.76f, 0.83f, 0.92f, 0.88f), &mutBr);
        rt->CreateSolidColorBrush(accent, &accBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.55f), &shdBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.34f, 0.38f, 0.98f), &dangerBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.88f, 0.54f, 0.98f), &okBr);

        const float uW = dipW / scale;
        const float uH = dipH / scale;
        const float uPad = 16.0f;

        WidgetKit kit;
        kit.Init(rt, g_sim.desk.factory.Get(), &g_sim.desk, accent, uW, uH);

        // 2D Jelly spring transform (compression + subtle velocity tilt) centered safely inside card
        D2D1::Matrix3x2F sMat = D2D1::Matrix3x2F::Scale(scale * aspectX, scale);
        if (cfg.widgetJellyFx && (std::fabs(w.jellyScale - 1.0f) > 0.001f || std::fabs(w.jellyTilt) > 0.02f)) {
            float jSc = std::clamp(w.jellyScale, 0.94f, 1.0f);
            float cxCard = uW * 0.5f, cyCard = uH * 0.5f;
            D2D1::Matrix3x2F jMat =
                D2D1::Matrix3x2F::Translation(-cxCard, -cyCard) *
                D2D1::Matrix3x2F::Scale(jSc, jSc) *
                D2D1::Matrix3x2F::Rotation(std::clamp(w.jellyTilt, -2.0f, 2.0f)) *
                D2D1::Matrix3x2F::Translation(cxCard, cyCard);
            rt->SetTransform(jMat * sMat);
        } else {
            rt->SetTransform(sMat);
        }

        // Exact LiquidDesktop Liquid Glass card chrome (26px radius, diagonal rim specular bevel)
        const float rad = kCardRadius;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(1.0f, 1.0f, uW - 1.0f, uH - 1.0f), rad, rad);
        if (bgBr) rt->FillRoundedRectangle(rr, bgBr.Get());
        D2D1_GRADIENT_STOP bevSt[4] = {
            {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, w.hover ? 0.36f : 0.22f)},
            {0.4f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f)},
            {0.6f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f)},
            {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, w.hover ? 0.26f : 0.16f)}
        };
        if (auto bevBr = kit.Grad(0.0f, 0.0f, uW, uH, bevSt, 4)) {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(1.6f, 1.6f, uW - 1.6f, uH - 1.6f), rad - 0.6f, rad - 0.6f),
                                     bevBr.Get(), 1.3f);
        }
        if (brdBr) rt->DrawRoundedRectangle(rr, brdBr.Get(), w.hover ? 1.4f : 1.0f);

        auto drawTxt = [&](const wchar_t* s, const D2D1_RECT_F& r, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* br) {
            if (!fmt || !br || !s) return;
            if (shdBr && op < 0.35f) {
                D2D1_RECT_F sr = r;
                sr.left += 1.0f; sr.top += 1.0f; sr.right += 1.0f; sr.bottom += 1.0f;
                rt->DrawText(s, static_cast<UINT32>(wcslen(s)), fmt, sr, shdBr.Get());
            }
            rt->DrawText(s, static_cast<UINT32>(wcslen(s)), fmt, r, br);
        };

        if (slot == 0) {
            PaintWidgetCountdown(kit, cfg);
        } else if (slot == 1) {
            PaintWidgetGpu(kit, cfg, specs);
        } else if (slot == 2) {
            PaintWidgetBattery(kit, devs);
        } else if (slot == 3) {
            PaintWidgetPlayer(kit, w, g_sim.desk, g_sim.desk.media);
        } else if (slot == 4) {
            PaintWidgetClipboard(kit, w, g_sim.desk, cfg);
        } else if (slot == 5) {
            PaintWidgetNetwork(kit, g_sim.desk.net, cfg);
        } else if (slot == 6) {
            PaintWidgetWeather(kit, wx, cfg);
        } else if (slot == 7) {
            PaintWidgetSystem(kit, specs, sysDisks);
        } else if (folderCat >= 0) {
            const auto& items = w.folderItems;
            const int total = static_cast<int>(items.size());
            const int gIdx = std::clamp(cfg.folderGridIdx, 0, 6);
            const auto [fc, fr] = kFolderGridSizes[gIdx];
            const bool isSmall = (fc == 1 && fr == 1);
            const wchar_t* title = w.showingManualFolder ? L"Папка" : CategoryDisplayTitle(folderCat);

            w.folderAddRc = D2D1::RectF(0, 0, 0, 0);
            w.folderMoreRc = D2D1::RectF(0, 0, 0, 0);
            w.folderShownCount = 0;
            for (int i = 0; i < 16; ++i) {
                w.folderItemRc[i] = D2D1::RectF(0, 0, 0, 0);
                w.folderShownIdx[i] = -1;
            }

            if (items.empty()) {
                // Exact LiquidDesktop empty state (draw_add)
                w.folderAddRc = D2D1::RectF(0.0f, 0.0f, uW, uH);
                const float cRad = isSmall ? 20.0f : 24.0f;
                const float cX = uW * 0.5f;
                const float cY = uH * 0.5f - (isSmall ? 16.0f : 22.0f);
                ComPtr<ID2D1SolidColorBrush> haloBr, plusBr;
                rt->CreateSolidColorBrush(D2D1::ColorF(accent.r, accent.g, accent.b, 0.18f), &haloBr);
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), &plusBr);
                if (haloBr) rt->FillEllipse(D2D1::Ellipse({cX, cY}, cRad + 7.0f, cRad + 7.0f), haloBr.Get());
                rt->FillEllipse(D2D1::Ellipse({cX, cY}, cRad, cRad), accBr.Get());
                if (plusBr) {
                    const float pk = cRad * 0.38f;
                    rt->DrawLine({cX - pk, cY}, {cX + pk, cY}, plusBr.Get(), 2.6f);
                    rt->DrawLine({cX, cY - pk}, {cX, cY + pk}, plusBr.Get(), 2.6f);
                }
                const float topY = cY + cRad + 10.0f;
                g_sim.desk.titleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                drawTxt(L"Добавить программы", D2D1::RectF(8.0f, topY, uW - 8.0f, topY + 20.0f), g_sim.desk.titleFmt.Get(), txtBr.Get());
                g_sim.desk.titleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                if (uH - (topY + 22.0f) >= 16.0f) {
                    g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    drawTxt(L"или перетащи сюда ярлыки", D2D1::RectF(12.0f, topY + 21.0f, uW - 12.0f, uH - 6.0f), g_sim.desk.subFmt.Get(), mutBr.Get());
                    g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }
            } else if (isSmall) {
                // Exact LiquidDesktop 1x1 compact folder preview (2x2 icons inside rounded card)
                drawTxt(title, D2D1::RectF(16.0f, 10.0f, uW - 16.0f, 30.0f), g_sim.desk.titleFmt.Get(), txtBr.Get());
                const float ax = 18.0f, ay = 38.0f, aw = uW - 36.0f, ah = uH - ay - 20.0f;
                const float sq = std::min(aw, ah);
                const float sx0 = (uW - sq) * 0.5f;
                const float sub = sq * 0.5f - 10.0f;
                for (int i = 0; i < std::min(4, total); ++i) {
                    const float ix = sx0 + (i % 2) * (sq * 0.5f) + 5.0f;
                    const float iy = ay + (i / 2) * (sq * 0.5f) + 5.0f;
                    D2D1_RECT_F rcIco = D2D1::RectF(ix, iy, ix + sub, iy + sub);
                    ID2D1Bitmap* ico = GetCachedShellIcon(w, rt, items[static_cast<size_t>(i)].path);
                    if (ico) {
                        rt->DrawBitmap(ico, rcIco, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    } else {
                        ComPtr<ID2D1SolidColorBrush> tileBg;
                        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.14f), &tileBg);
                        if (tileBg) rt->FillRoundedRectangle(D2D1::RoundedRect(rcIco, sub * 0.22f, sub * 0.22f), tileBg.Get());
                    }
                }
                w.folderMoreRc = D2D1::RectF(0.0f, 0.0f, uW, uH);
            } else {
                // Exact LiquidDesktop normal grid (CELL = 76 x 84, ICON = 50x50, overflow stack tile "+N / Ещё")
                drawTxt(title, D2D1::RectF(16.0f, 10.0f, uW - 84.0f, 30.0f), g_sim.desk.titleFmt.Get(), txtBr.Get());
                if (w.hover) {
                    w.folderAddRc = D2D1::RectF(uW - 76.0f, 9.0f, uW - 14.0f, 29.0f);
                    ComPtr<ID2D1SolidColorBrush> pillBg;
                    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.12f), &pillBg);
                    if (pillBg) rt->FillRoundedRectangle(D2D1::RoundedRect(w.folderAddRc, 8.0f, 8.0f), pillBg.Get());
                    g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    drawTxt(L"+ Файлы", w.folderAddRc, g_sim.desk.subFmt.Get(), txtBr.Get());
                    g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }

                const float head = 30.0f;
                const float ax = 10.0f, ay = head + 6.0f, aw = uW - 20.0f, ah = uH - head - 12.0f;
                const bool showLabels = cfg.folderShowLabels;
                const float cellH = showLabels ? 84.0f : 66.0f;
                const float iconSz = 50.0f;
                const int gCols = std::max(1, static_cast<int>(aw / 76.0f));
                const int gRows = std::max(1, static_cast<int>(ah / cellH));
                const int cap = std::min(16, gCols * gRows);
                const float cw = aw / static_cast<float>(gCols);
                const float top = ay + (ah - gRows * cellH) * 0.3f;
                const int show = (total <= cap) ? total : std::max(0, cap - 1);

                ComPtr<ID2D1SolidColorBrush> stackBg, badgeTxtBr;
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.13f), &stackBg);
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1.0f), &badgeTxtBr);
                g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

                const int renderCount = std::min(total, cap);
                for (int i = 0; i < renderCount; ++i) {
                    const float cxCell = ax + (i % gCols) * cw;
                    const float cyCell = top + (i / gCols) * cellH;
                    D2D1_RECT_F rcCell = D2D1::RectF(cxCell, cyCell, cxCell + cw, cyCell + cellH);
                    const float icX = (rcCell.left + rcCell.right - iconSz) * 0.5f;
                    const float icY = rcCell.top + 6.0f;
                    D2D1_RECT_F rcIco = D2D1::RectF(icX, icY, icX + iconSz, icY + iconSz);
                    std::wstring lblText;

                    if (i < show) {
                        const float pressK = (w.folderPressedIdx == i) ? 0.88f : 1.0f;
                        const float pW = iconSz * pressK;
                        const float pCx = (rcIco.left + rcIco.right) * 0.5f;
                        const float pCy = (rcIco.top + rcIco.bottom) * 0.5f;
                        D2D1_RECT_F drawIco = D2D1::RectF(pCx - pW * 0.5f, pCy - pW * 0.5f, pCx + pW * 0.5f, pCy + pW * 0.5f);
                        const auto& entry = items[static_cast<size_t>(i)];
                        ID2D1Bitmap* ico = GetCachedShellIcon(w, rt, entry.path);
                        if (ico) {
                            rt->DrawBitmap(ico, drawIco, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        } else if (stackBg) {
                            D2D1_RECT_F ph = D2D1::RectF(drawIco.left + 4.0f, drawIco.top + 4.0f, drawIco.right - 4.0f, drawIco.bottom - 4.0f);
                            rt->FillRoundedRectangle(D2D1::RoundedRect(ph, iconSz * 0.22f, iconSz * 0.22f), stackBg.Get());
                        }
                        if (w.folderShownCount < 16) {
                            w.folderItemRc[w.folderShownCount] = rcCell;
                            w.folderShownIdx[w.folderShownCount] = i;
                            ++w.folderShownCount;
                        }
                        lblText = entry.name;
                    } else {
                        // Overflow stack cell: 2x2 frosted preview of remaining icons + accent badge "+N" + "Ещё"
                        if (stackBg) rt->FillRoundedRectangle(D2D1::RoundedRect(rcIco, iconSz * 0.24f, iconSz * 0.24f), stackBg.Get());
                        const float miniSz = (iconSz - 12.0f) * 0.5f;
                        const int restStart = std::max(0, cap - 1);
                        const int restCount = std::max(0, total - restStart);
                        for (int j = 0; j < std::min(4, restCount); ++j) {
                            float mx = rcIco.left + 4.0f + (j % 2) * (miniSz + 4.0f);
                            float my = rcIco.top + 4.0f + (j / 2) * (miniSz + 4.0f);
                            ID2D1Bitmap* mIco = GetCachedShellIcon(w, rt, items[static_cast<size_t>(restStart + j)].path);
                            if (mIco) {
                                rt->DrawBitmap(mIco, D2D1::RectF(mx, my, mx + miniSz, my + miniSz), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                            }
                        }
                        D2D1_RECT_F badgeRc = D2D1::RectF(rcIco.right - 26.0f, rcIco.bottom - 16.0f, rcIco.right + 4.0f, rcIco.bottom + 2.0f);
                        rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 9.0f, 9.0f), accBr.Get());
                        std::wstring bStr = L"+" + std::to_wstring(restCount);
                        if (badgeTxtBr) drawTxt(bStr.c_str(), badgeRc, g_sim.desk.subFmt.Get(), badgeTxtBr.Get());
                        w.folderMoreRc = rcCell;
                        lblText = L"Ещё";
                    }
                    if (showLabels && !lblText.empty()) {
                        drawTxt(lblText.c_str(),
                                D2D1::RectF(rcCell.left + 3.0f, rcIco.bottom + 4.0f, rcCell.right - 3.0f, rcIco.bottom + 20.0f),
                                g_sim.desk.subFmt.Get(), txtBr.Get());
                    }
                }
                g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        } else if (slot == 9) {
            PaintWidgetQuick(kit, w);
        }

        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) w.dcRt.Reset();
    }

    POINT ptDst{posX, posY};
    SIZE szWnd{wPx, hPx};
    POINT ptSrc{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screenDc, &ptDst, &szWnd, w.dib.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
    if (!wasVis) {
        SetWindowPos(hwnd, HWND_TOP, posX, posY, wPx, hPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    w.lastSig = sig;
    if (screenDc) ReleaseDC(nullptr, screenDc);
}

void RenderAllDesktopWidgets(bool forceRepaint) {
    FestiveConfig cfg = GetFestiveConfigSnapshot();
    for (int i = 0; i < kWidgetCount; ++i) {
        RenderDesktopWidgetSlot(i, cfg, forceRepaint);
    }
}

void CloseFolderPopup() {
    auto& pop = g_sim.desk.popup;
    if (pop.hwnd && IsWindow(pop.hwnd)) {
        ShowWindow(pop.hwnd, SW_HIDE);
    }
    pop.sourceSlot = -1;
    pop.downIdx = -1;
    pop.dragIdx = -1;
    pop.dragMoved = false;
}

void RenderFolderPopup() {
    auto& pop = g_sim.desk.popup;
    if (!pop.hwnd || !IsWindow(pop.hwnd) || pop.sourceSlot < 0) return;

    g_sim.desk.Ensure();
    if (!pop.dcRt && g_sim.desk.factory) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f, D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
        g_sim.desk.factory->CreateDCRenderTarget(&props, &pop.dcRt);
        if (pop.dcRt) pop.dcRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }
    HDC screenDc = GetDC(nullptr);
    UINT dpiX = 96;
    if (screenDc) {
        int lpx = GetDeviceCaps(screenDc, LOGPIXELSX);
        if (lpx >= 96) dpiX = static_cast<UINT>(lpx);
    }
    const float dpiScale = static_cast<float>(dpiX) / 96.0f;
    HMONITOR mon = GetPrimaryMonitorRect(g_sim.monRc);
    const float aspectX = GetDisplayStretchInfo(mon).compScaleX;
    pop.dpiScale = dpiScale;
    pop.aspectX = aspectX;

    const int wPx = std::max(120, static_cast<int>(std::ceil(pop.dipW * dpiScale * aspectX)));
    const int hPx = std::max(120, static_cast<int>(std::ceil(pop.dipH * dpiScale)));
    if (!pop.dcRt || !pop.dib.Ensure(screenDc, wPx, hPx)) {
        if (screenDc) ReleaseDC(nullptr, screenDc);
        return;
    }

    const int n = static_cast<int>(pop.items.size());
    const float bx = 4.0f, by = 4.0f, bw = pop.dipW - 8.0f, bh = pop.dipH - 8.0f;
    pop.areaRc = D2D1::RectF(bx + 20.0f, by + 60.0f, bx + bw - 20.0f, by + bh - 12.0f);
    pop.closeRc = D2D1::RectF(bx + bw - 46.0f, by + 12.0f, bx + bw - 14.0f, by + 44.0f);
    const float areaW = pop.areaRc.right - pop.areaRc.left;
    const float areaH = pop.areaRc.bottom - pop.areaRc.top;
    const int cols = std::max(1, static_cast<int>(std::round(areaW / 104.0f)));
    pop.cols = cols;
    const int totalRows = (n + cols - 1) / cols;
    pop.maxScrollPx = std::max(0, static_cast<int>(std::ceil(totalRows * 112.0f - areaH)));
    pop.scrollPx = std::clamp(pop.scrollPx, 0, pop.maxScrollPx);

    RECT bindRc{0, 0, wPx, hPx};
    pop.dcRt->SetDpi(96.0f * dpiScale, 96.0f * dpiScale);
    if (SUCCEEDED(pop.dcRt->BindDC(pop.dib.memDc, &bindRc))) {
        auto* rt = pop.dcRt.Get();
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Scale(aspectX, 1.0f));
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        ComPtr<ID2D1SolidColorBrush> bgBr, brdBr, txtBr, mutBr;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.10f, 0.14f, 0.93f), &bgBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), &brdBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.98f), &txtBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.80f, 0.88f, 0.85f), &mutBr);

        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(bx, by, bx + bw, by + bh), 30.0f, 30.0f);
        if (bgBr) rt->FillRoundedRectangle(rr, bgBr.Get());
        if (brdBr) rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx + 0.5f, by + 0.5f, bx + bw - 0.5f, by + bh - 0.5f), 30.0f, 30.0f), brdBr.Get(), 1.0f);

        if (g_sim.desk.titleFmt && txtBr) {
            g_sim.desk.titleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            rt->DrawText(pop.title.c_str(), static_cast<UINT32>(pop.title.size()), g_sim.desk.titleFmt.Get(),
                         D2D1::RectF(bx + 24.0f, by + 16.0f, bx + bw - 60.0f, by + 48.0f), txtBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        // Close X button
        {
            ComPtr<ID2D1SolidColorBrush> xBg;
            rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.10f), &xBg);
            if (xBg) rt->FillEllipse(D2D1::Ellipse({(pop.closeRc.left + pop.closeRc.right) * 0.5f, (pop.closeRc.top + pop.closeRc.bottom) * 0.5f}, 14.0f, 14.0f), xBg.Get());
            float cx = (pop.closeRc.left + pop.closeRc.right) * 0.5f, cy = (pop.closeRc.top + pop.closeRc.bottom) * 0.5f;
            if (mutBr) {
                rt->DrawLine({cx - 5.0f, cy - 5.0f}, {cx + 5.0f, cy + 5.0f}, mutBr.Get(), 1.7f);
                rt->DrawLine({cx - 5.0f, cy + 5.0f}, {cx + 5.0f, cy - 5.0f}, mutBr.Get(), 1.7f);
            }
        }

        rt->PushAxisAlignedClip(pop.areaRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        const float cw = areaW / static_cast<float>(cols);
        const float icSz = 64.0f;
        if (g_sim.desk.subFmt) g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        ID2D1DCRenderTarget* dummyOwner = rt;
        for (int i = 0; i < n; ++i) {
            const float cx = pop.areaRc.left + (i % cols) * cw;
            const float cy = pop.areaRc.top + (i / cols) * 112.0f - static_cast<float>(pop.scrollPx);
            if (cy + 112.0f < pop.areaRc.top || cy > pop.areaRc.bottom) continue;
            const float pressK = (pop.downIdx == i) ? 0.88f : 1.0f;
            const float sz = icSz * pressK;
            const float icX = cx + (cw - sz) * 0.5f;
            const float icY = cy + 8.0f + (icSz - sz) * 0.5f;
            D2D1_RECT_F rcIco = D2D1::RectF(icX, icY, icX + sz, icY + sz);
            if (pop.hoverIdx == i) {
                ComPtr<ID2D1SolidColorBrush> hovBr;
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.08f), &hovBr);
                if (hovBr) rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 4.0f, cy + 2.0f, cx + cw - 4.0f, cy + 108.0f), 14.0f, 14.0f), hovBr.Get());
            }
            ID2D1Bitmap* ico = GetCachedShellIcon(pop.icons, dummyOwner, rt, pop.items[static_cast<size_t>(i)].path);
            if (ico) {
                rt->DrawBitmap(ico, rcIco, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                ComPtr<ID2D1SolidColorBrush> ph;
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.14f), &ph);
                if (ph) rt->FillRoundedRectangle(D2D1::RoundedRect(rcIco, 14.0f, 14.0f), ph.Get());
            }
            if (g_sim.desk.subFmt && txtBr) {
                rt->DrawText(pop.items[static_cast<size_t>(i)].name.c_str(),
                             static_cast<UINT32>(pop.items[static_cast<size_t>(i)].name.size()),
                             g_sim.desk.subFmt.Get(),
                             D2D1::RectF(cx + 4.0f, cy + 8.0f + icSz + 7.0f, cx + cw - 4.0f, cy + 8.0f + icSz + 26.0f),
                             txtBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        if (g_sim.desk.subFmt) g_sim.desk.subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        rt->PopAxisAlignedClip();

        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        HRESULT hrEnd = rt->EndDraw();
        if (FAILED(hrEnd)) {
            if (hrEnd == D2DERR_RECREATE_TARGET) {
                pop.icons.clear();
                pop.dcRt.Reset();
            }
            if (screenDc) ReleaseDC(nullptr, screenDc);
            return;
        }
    }

    int pxX = g_sim.monRc.left + std::max(0, (g_sim.scrW - wPx) / 2);
    int pxY = g_sim.monRc.top + std::max(0, (g_sim.scrH - hPx) / 2);
    POINT ptDst{pxX, pxY};
    SIZE szWnd{wPx, hPx};
    POINT ptSrc{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(pop.hwnd, screenDc, &ptDst, &szWnd, pop.dib.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
    if (!IsWindowVisible(pop.hwnd)) {
        SetWindowPos(pop.hwnd, HWND_TOPMOST, pxX, pxY, wPx, hPx, SWP_SHOWWINDOW);
        SetForegroundWindow(pop.hwnd);
    }
    if (screenDc) ReleaseDC(nullptr, screenDc);
}

void OpenFolderPopupForSlot(int slot) {
    if (slot < 0 || slot >= kWidgetCount) return;
    const auto& w = g_sim.desk.slots[slot];
    if (w.folderItems.empty()) return;
    auto& pop = g_sim.desk.popup;
    const int cat = FolderCategoryForSlot(slot);
    pop.sourceSlot = slot;
    pop.title = w.showingManualFolder ? L"Папка" : CategoryDisplayTitle(cat);
    pop.items = w.folderItems;
    pop.icons.clear();
    pop.scrollPx = 0;
    pop.hoverIdx = -1;
    pop.downIdx = -1;
    const int n = std::max(1, static_cast<int>(pop.items.size()));
    const int cols = std::clamp(n, 3, 4);
    const int rows = std::clamp((n + cols - 1) / cols, 1, 4);
    pop.dipW = cols * 104.0f + 48.0f;
    pop.dipH = rows * 112.0f + 86.0f;
    RenderFolderPopup();
}

int PopupHitIndex(float lx, float ly) {
    const auto& pop = g_sim.desk.popup;
    if (lx < pop.areaRc.left || lx > pop.areaRc.right || ly < pop.areaRc.top || ly > pop.areaRc.bottom) return -1;
    const float areaW = pop.areaRc.right - pop.areaRc.left;
    const float cw = areaW / std::max(1, pop.cols);
    int col = std::clamp(static_cast<int>((lx - pop.areaRc.left) / cw), 0, std::max(0, pop.cols - 1));
    int row = static_cast<int>((ly - pop.areaRc.top + static_cast<float>(pop.scrollPx)) / 112.0f);
    int idx = row * pop.cols + col;
    return (idx >= 0 && idx < static_cast<int>(pop.items.size())) ? idx : -1;
}

void ShowFolderItemContextMenu(HWND hwnd, int slot, const std::wstring& itemPath, POINT ptScreen, bool isFromPopup) {
    HMENU m = CreatePopupMenu();
    if (!m) return;
    const bool isOwned = (ToLowerW(itemPath).find(ToLowerW(GetFolderStoreRoot())) != std::wstring::npos);
    AppendMenuW(m, MF_STRING, 100, L"Открыть");
    if (!isOwned) AppendMenuW(m, MF_STRING, 101, L"Показать в Проводнике");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 102, isOwned ? L"Вернуть на рабочий стол" : L"Убрать из папки");
    SetForegroundWindow(hwnd);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, ptScreen.x, ptScreen.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd == 100) {
        if (isFromPopup) CloseFolderPopup();
        ShellExecuteW(nullptr, L"open", itemPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == 101) {
        std::wstring arg = L"/select,\"" + itemPath + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
    } else if (cmd == 102) {
        RestoreOrRemoveSingleFolderItem(itemPath);
        RenderAllDesktopWidgets(true);
        if (isFromPopup && slot >= 0) {
            if (g_sim.desk.slots[slot].folderItems.empty()) CloseFolderPopup();
            else OpenFolderPopupForSlot(slot);
        }
    }
}

void ShowFolderCardContextMenu(HWND hwnd, int slot, POINT ptScreen) {
    FestiveConfig cfg = GetFestiveConfigSnapshot();
    const auto& w = g_sim.desk.slots[slot];
    HMENU m = CreatePopupMenu();
    if (!m) return;
    HMENU szMenu = CreatePopupMenu();
    for (int i = 0; i < 7; ++i) {
        wchar_t lbl[32]{};
        swprintf_s(lbl, L"%d × %d", kFolderGridSizes[i].first, kFolderGridSizes[i].second);
        AppendMenuW(szMenu, MF_STRING | ((cfg.folderGridIdx == i) ? MF_CHECKED : 0), 200 + i, lbl);
    }
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(szMenu), L"Размер по сетке");
    AppendMenuW(m, MF_STRING, 210, L"Добавить программы и файлы…");
    AppendMenuW(m, MF_STRING, 211, L"Разложить ярлыки со стола по папкам");
    if (!w.folderItems.empty()) AppendMenuW(m, MF_STRING, 212, L"Открыть папку целиком");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (cfg.folderShowLabels ? MF_CHECKED : 0), 213, L"Подписи под значками");
    AppendMenuW(m, MF_STRING | (cfg.folderTakeFromDesktop ? MF_CHECKED : 0), 214, L"Со стола — переносить в папку");
    if (AnyCategoryHasItems()) AppendMenuW(m, MF_STRING, 215, L"Вернуть всё на рабочий стол");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 216, L"Настройки виджетов…");

    SetForegroundWindow(hwnd);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, ptScreen.x, ptScreen.y, 0, hwnd, nullptr);
    DestroyMenu(m);

    if (cmd >= 200 && cmd <= 206) {
        cfg.folderGridIdx = static_cast<int>(cmd - 200);
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderAllDesktopWidgets(true);
    } else if (cmd == 210) {
        BrowseMultiFilesForSlot(hwnd, slot);
        RenderAllDesktopWidgets(true);
    } else if (cmd == 211) {
        OrganizeDesktopFoldersNow();
        RenderAllDesktopWidgets(true);
    } else if (cmd == 212) {
        OpenFolderPopupForSlot(slot);
    } else if (cmd == 213) {
        cfg.folderShowLabels = !cfg.folderShowLabels;
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderAllDesktopWidgets(true);
    } else if (cmd == 214) {
        cfg.folderTakeFromDesktop = !cfg.folderTakeFromDesktop;
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
    } else if (cmd == 215) {
        RestoreDesktopFoldersNow();
        RenderAllDesktopWidgets(true);
    } else if (cmd == 216 && g_controlHwnd && IsWindow(g_controlHwnd)) {
        PostMessageW(g_controlHwnd, WM_APP_OPEN_SETTINGS, 3, 0);
    }
}

LRESULT CALLBACK FolderPopupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& pop = g_sim.desk.popup;
    const float lx = static_cast<float>(GET_X_LPARAM(lp)) / std::max(0.4f, pop.dpiScale * pop.aspectX);
    const float ly = static_cast<float>(GET_Y_LPARAM(lp)) / std::max(0.5f, pop.dpiScale);
    switch (msg) {
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) CloseFolderPopup();
        return 0;
    case WM_KILLFOCUS:
        CloseFolderPopup();
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        pop.scrollPx = std::clamp(pop.scrollPx - (delta * 60) / 120, 0, pop.maxScrollPx);
        RenderFolderPopup();
        return 0;
    }
    case WM_MOUSEMOVE: {
        int idx = PopupHitIndex(lx, ly);
        if (idx != pop.hoverIdx) {
            pop.hoverIdx = idx;
            RenderFolderPopup();
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (lx >= pop.closeRc.left && lx <= pop.closeRc.right && ly >= pop.closeRc.top && ly <= pop.closeRc.bottom) {
            CloseFolderPopup();
            return 0;
        }
        pop.downIdx = PopupHitIndex(lx, ly);
        if (pop.downIdx < 0) {
            CloseFolderPopup();
            return 0;
        }
        SetCapture(hwnd);
        RenderFolderPopup();
        return 0;
    case WM_LBUTTONUP: {
        ReleaseCapture();
        int hit = PopupHitIndex(lx, ly);
        int clicked = pop.downIdx;
        pop.downIdx = -1;
        RenderFolderPopup();
        if (clicked >= 0 && clicked == hit && clicked < static_cast<int>(pop.items.size())) {
            std::wstring path = pop.items[static_cast<size_t>(clicked)].path;
            CloseFolderPopup();
            ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        int hit = PopupHitIndex(lx, ly);
        if (hit >= 0 && hit < static_cast<int>(pop.items.size())) {
            POINT pt{}; GetCursorPos(&pt);
            ShowFolderItemContextMenu(hwnd, pop.sourceSlot, pop.items[static_cast<size_t>(hit)].path, pt, true);
        }
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DISPLAYCHANGE) {
        InvalidateDisplayStretchCache();
        g_sim.gpu.Cleanup();
        InvalidateCachedOverlayGeos();
        RenderAllDesktopWidgets(true);
        return 0;
    }
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_SETCURSOR) return FALSE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void OpenMediaSourceUrl(const std::wstring& src) {
    if (src == L"spotify") {
        ShellExecuteW(nullptr, L"open", L"https://open.spotify.com", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (src == L"ytmusic") {
        ShellExecuteW(nullptr, L"open", L"https://music.youtube.com", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (src == L"soundcloud") {
        ShellExecuteW(nullptr, L"open", L"https://soundcloud.com", nullptr, nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", L"https://music.yandex.ru", nullptr, nullptr, SW_SHOWNORMAL);
    }
}

struct SimplePromptState {
    HWND edit = nullptr;
    HWND okBtn = nullptr;
    HWND cancelBtn = nullptr;
    HFONT font = nullptr;
    bool accepted = false;
    std::wstring result;
};

static LRESULT CALLBACK SimplePromptWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<SimplePromptState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK && st) {
            wchar_t buf[256]{};
            if (st->edit) GetWindowTextW(st->edit, buf, 256);
            st->result = buf;
            st->accepted = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool PromptTextModal(HWND owner, const wchar_t* title, const wchar_t* label,
                            const std::wstring& initial, std::wstring& outText) {
    static const wchar_t* kCls = L"NexusFlowWidgetPrompt";
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = SimplePromptWndProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        reg = true;
    }
    SimplePromptState st{};
    RECT mrc{};
    GetPrimaryMonitorRect(mrc);
    int w = 360, h = 154;
    int x = mrc.left + ((mrc.right - mrc.left) - w) / 2;
    int y = mrc.top + ((mrc.bottom - mrc.top) - h) / 2;
    HWND dlg = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kCls, title,
                               WS_POPUPWINDOW | WS_CAPTION, x, y, w, h,
                               owner, nullptr, g_hInst, nullptr);
    if (!dlg) return false;
    SetWindowLongPtrW(dlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
    st.font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HWND lbl = CreateWindowExW(0, L"STATIC", label, WS_CHILD | WS_VISIBLE, 16, 14, w - 36, 22, dlg, nullptr, g_hInst, nullptr);
    st.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", initial.c_str(),
                              WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 16, 40, w - 36, 26,
                              dlg, reinterpret_cast<HMENU>(100), g_hInst, nullptr);
    st.okBtn = CreateWindowExW(0, L"BUTTON", L"ОК", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                               w - 196, 80, 84, 28, dlg, reinterpret_cast<HMENU>(IDOK), g_hInst, nullptr);
    st.cancelBtn = CreateWindowExW(0, L"BUTTON", L"Отмена", WS_CHILD | WS_VISIBLE,
                                   w - 104, 80, 84, 28, dlg, reinterpret_cast<HMENU>(IDCANCEL), g_hInst, nullptr);
    for (HWND c : {lbl, st.edit, st.okBtn, st.cancelBtn}) {
        if (c && st.font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
    }
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    if (st.edit) {
        SetFocus(st.edit);
        SendMessageW(st.edit, EM_SETSEL, 0, -1);
    }
    MSG msg{};
    while (IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            SendMessageW(dlg, WM_COMMAND, IDOK, 0);
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (st.font) DeleteObject(st.font);
    if (st.accepted) {
        outText = st.result;
        while (!outText.empty() && outText.front() == L' ') outText.erase(outText.begin());
        while (!outText.empty() && outText.back() == L' ') outText.pop_back();
    }
    return st.accepted;
}

static void ShowGeneralWidgetContextMenu(HWND hwnd, int slot, POINT ptScreen) {
    FestiveConfig cfg = GetFestiveConfigSnapshot();
    HMENU m = CreatePopupMenu();
    if (!m) return;

    if (slot == 0) {
        HMENU sh = CreatePopupMenu();
        AppendMenuW(sh, MF_STRING | (cfg.countdownShape == 0 ? MF_CHECKED : 0), 300, L"Полный (2×1)");
        AppendMenuW(sh, MF_STRING | (cfg.countdownShape == 1 ? MF_CHECKED : 0), 301, L"Плитка (1×1)");
        AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sh), L"Вид");
        AppendMenuW(m, MF_STRING, 310, L"Своё событие…");
        if (!cfg.countdownDate.empty()) AppendMenuW(m, MF_STRING, 311, L"Вернуть Новый год");
        AppendMenuW(m, MF_STRING, 312, L"Запустить снегоуборщик");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 1) {
        HMENU sh = CreatePopupMenu();
        AppendMenuW(sh, MF_STRING | (cfg.pcShape == 0 ? MF_CHECKED : 0), 300, L"Полный (2×1)");
        AppendMenuW(sh, MF_STRING | (cfg.pcShape == 1 ? MF_CHECKED : 0), 301, L"Кольцо (1×1)");
        AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sh), L"Вид");
        AppendMenuW(m, MF_STRING, 315, L"Диспетчер задач");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 2) {
        AppendMenuW(m, MF_STRING, 316, L"Обновить устройства");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 3) {
        AppendMenuW(m, MF_STRING, 317, L"Открыть плеер");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 4) {
        HMENU sh = CreatePopupMenu();
        AppendMenuW(sh, MF_STRING | (cfg.clipShape == 0 ? MF_CHECKED : 0), 300, L"Полный (2×1)");
        AppendMenuW(sh, MF_STRING | (cfg.clipShape == 1 ? MF_CHECKED : 0), 301, L"Высокий (2×2)");
        AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sh), L"Вид");
        AppendMenuW(m, MF_STRING | (cfg.clipWidgetMask ? MF_CHECKED : 0), 320, L"Скрывать текст");
        AppendMenuW(m, MF_STRING, 321, L"Очистить буфер");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 5) {
        HMENU sh = CreatePopupMenu();
        AppendMenuW(sh, MF_STRING | (cfg.netShape == 0 ? MF_CHECKED : 0), 300, L"С графиком (2×1)");
        AppendMenuW(sh, MF_STRING | (cfg.netShape == 1 ? MF_CHECKED : 0), 301, L"Только цифры (1×1)");
        AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sh), L"Вид");
        AppendMenuW(m, MF_STRING, 325, L"Параметры сети");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 6) {
        HMENU sh = CreatePopupMenu();
        AppendMenuW(sh, MF_STRING | (cfg.weatherShape == 0 ? MF_CHECKED : 0), 300, L"Полный (2×2)");
        AppendMenuW(sh, MF_STRING | (cfg.weatherShape == 1 ? MF_CHECKED : 0), 301, L"Компакт (2×1)");
        AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sh), L"Вид");
        AppendMenuW(m, MF_STRING, 330, L"Обновить погоду");
        AppendMenuW(m, MF_STRING, 331, L"Выбрать город…");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    } else if (slot == 7) {
        AppendMenuW(m, MF_STRING, 315, L"Диспетчер задач");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }

    AppendMenuW(m, MF_STRING | (cfg.nyWidgetLocked ? MF_CHECKED : 0), 390, L"Закрепить виджеты");
    AppendMenuW(m, MF_STRING, 391, L"Скрыть этот виджет");
    AppendMenuW(m, MF_STRING, 392, L"Настройки виджетов…");

    SetForegroundWindow(hwnd);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                              ptScreen.x, ptScreen.y, 0, hwnd, nullptr);
    DestroyMenu(m);

    if (cmd == 300 || cmd == 301) {
        int val = (cmd == 301) ? 1 : 0;
        if (slot == 0) cfg.countdownShape = val;
        else if (slot == 1) cfg.pcShape = val;
        else if (slot == 4) cfg.clipShape = val;
        else if (slot == 5) cfg.netShape = val;
        else if (slot == 6) cfg.weatherShape = val;
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderDesktopWidgetSlot(slot, cfg, true);
    } else if (cmd == 310) {
        std::wstring nm, dt;
        if (PromptTextModal(hwnd, L"Отсчёт", L"Что ждём?",
                            cfg.countdownName.empty() ? L"День рождения" : cfg.countdownName, nm) && !nm.empty()) {
            if (PromptTextModal(hwnd, L"Отсчёт", L"Дата (ДД.ММ.ГГГГ)", L"31.12.2026", dt)) {
                int d = 0, mo = 0, y = 0;
                if (swscanf_s(dt.c_str(), L"%d.%d.%d", &d, &mo, &y) == 3 &&
                    mo >= 1 && mo <= 12 && d >= 1 && d <= 31 && y >= 1900 && y <= 9999) {
                    wchar_t isoT[32]{}, isoS[32]{};
                    _snwprintf_s(isoT, _TRUNCATE, L"%04d-%02d-%02d", y, mo, d);
                    SYSTEMTIME nowSt{}; GetLocalTime(&nowSt);
                    _snwprintf_s(isoS, _TRUNCATE, L"%04d-%02d-%02d", nowSt.wYear, nowSt.wMonth, nowSt.wDay);
                    cfg.countdownName = nm;
                    cfg.countdownDate = isoT;
                    cfg.countdownStart = isoS;
                    ApplyFestiveConfig(cfg);
                    SaveFestiveConfigToApp(cfg);
                    RenderDesktopWidgetSlot(0, cfg, true);
                } else {
                    MessageBoxW(hwnd, L"Укажите дату в формате ДД.ММ.ГГГГ (например 25.12.2026).", L"Отсчёт", MB_OK | MB_ICONINFORMATION);
                }
            }
        }
    } else if (cmd == 311) {
        cfg.countdownName.clear();
        cfg.countdownDate.clear();
        cfg.countdownStart.clear();
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderDesktopWidgetSlot(0, cfg, true);
    } else if (cmd == 312) {
        TriggerSnowplowNow();
    } else if (cmd == 315) {
        ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == 316) {
        ForceRefreshBatteryDevices();
        RenderDesktopWidgetSlot(2, cfg, true);
    } else if (cmd == 317) {
        OpenMediaSourceUrl(g_sim.desk.media.source);
    } else if (cmd == 320) {
        cfg.clipWidgetMask = !cfg.clipWidgetMask;
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderDesktopWidgetSlot(4, cfg, true);
    } else if (cmd == 321) {
        g_sim.desk.clipEntries.clear();
        RenderDesktopWidgetSlot(4, cfg, true);
    } else if (cmd == 325) {
        ShellExecuteW(nullptr, L"open", L"ms-settings:network-status", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == 330) {
        RefreshWeatherNow();
        RenderDesktopWidgetSlot(6, cfg, true);
    } else if (cmd == 331) {
        if (g_controlHwnd && IsWindow(g_controlHwnd)) PostMessageW(g_controlHwnd, WM_APP_OPEN_SETTINGS, 3, 0);
    } else if (cmd == 390) {
        cfg.nyWidgetLocked = !cfg.nyWidgetLocked;
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderAllDesktopWidgets(true);
    } else if (cmd == 391) {
        switch (slot) {
        case 0: cfg.nyWidgetEnabled = false; break;
        case 1: cfg.pcWidgetEnabled = false; break;
        case 2: cfg.batWidgetEnabled = false; break;
        case 3: cfg.mediaWidgetEnabled = false; break;
        case 4: cfg.clipWidgetEnabled = false; break;
        case 5: cfg.netWidgetEnabled = false; break;
        case 6: cfg.weatherWidgetEnabled = false; break;
        case 7: cfg.sysWidgetEnabled = false; break;
        case 9: cfg.quickWidgetEnabled = false; break;
        default: break;
        }
        ApplyFestiveConfig(cfg);
        SaveFestiveConfigToApp(cfg);
        RenderAllDesktopWidgets(true);
    } else if (cmd == 392 && g_controlHwnd && IsWindow(g_controlHwnd)) {
        PostMessageW(g_controlHwnd, WM_APP_OPEN_SETTINGS, 3, 0);
    }
}

LRESULT CALLBACK DesktopWidgetWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const int slot = SlotIndexForHwnd(hwnd);
    if (slot < 0) return DefWindowProcW(hwnd, msg, wp, lp);
    auto& w = g_sim.desk.slots[slot];

    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
    case WM_MOUSEMOVE:
        if (w.draggingSeek) {
            const float lx = static_cast<float>(GET_X_LPARAM(lp)) / std::max(0.4f, w.dpiScale * w.aspectX);
            float bw = std::max(1.0f, w.mediaBarRc.right - w.mediaBarRc.left);
            w.seekPreviewFrac = std::clamp((lx - w.mediaBarRc.left) / bw, 0.0f, 1.0f);
            RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true);
            return 0;
        }
        if (w.dragging) {
            POINT pt{};
            GetCursorPos(&pt);
            int stepDx = pt.x - w.dragPrevCursor.x;
            w.dragPrevCursor = pt;
            w.jellyTilt = std::clamp(w.jellyTilt + stepDx * 0.14f, -2.0f, 2.0f);
            int dx = pt.x - w.dragStartCursor.x;
            int dy = pt.y - w.dragStartCursor.y;
            if (std::abs(dx) > 3 || std::abs(dy) > 3) w.dragMoved = true;
            if (w.dragMoved) {
                HMONITOR curMon = GetPrimaryMonitorRect(g_sim.monRc);
                int trayTop = g_sim.monRc.bottom;
                HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
                if (hTray && IsWindowVisible(hTray) && MonitorFromWindow(hTray, MONITOR_DEFAULTTONULL) == curMon) {
                    RECT tr{};
                    if (GetWindowRect(hTray, &tr) && tr.top > g_sim.monRc.top + 80 && tr.top < g_sim.monRc.bottom - 2) {
                        g_sim.trayVisible = true;
                        g_sim.trayRc = tr;
                        trayTop = tr.top;
                    }
                }
                const int minX = g_sim.monRc.left;
                const int maxX = std::max<int>(minX, g_sim.monRc.right - w.widthPx);
                const int minY = g_sim.monRc.top;
                const int maxY = std::max<int>(minY, trayTop - w.heightPx);
                int nx = std::clamp<int>(w.dragStartWin.x + dx, minX, maxX);
                int ny = std::clamp<int>(w.dragStartWin.y + dy, minY, maxY);
                if (std::abs(nx - (minX + 16)) < 12) nx = minX + 16;
                else if (std::abs(nx - (maxX - 16)) < 12) nx = maxX - 16;
                if (std::abs(ny - (minY + 16)) < 12) ny = minY + 16;
                else if (std::abs(ny - (maxY - 12)) < 12) ny = maxY - 12;
                w.curX = nx;
                w.curY = ny;
                SetWindowPos(hwnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                auto itSnow = g_sim.winSnow.find(hwnd);
                if (itSnow != g_sim.winSnow.end()) {
                    RECT newRc{nx, ny, nx + w.widthPx, ny + w.heightPx};
                    SyncWindowSnowRectMoved(itSnow->second, newRc, trayTop, GetTickCount64());
                }
            }
            return 0;
        }
        if (!w.tracking) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            w.tracking = true;
        }
        if (!w.hover) {
            w.hover = true;
            RenderDesktopWidgetSlot(slot, GetFestiveConfigSnapshot(), true);
        }
        return 0;
    case WM_MOUSELEAVE:
        w.tracking = false;
        if (w.hover) {
            w.hover = false;
            RenderDesktopWidgetSlot(slot, GetFestiveConfigSnapshot(), true);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        {
            const float lx = static_cast<float>(GET_X_LPARAM(lp)) / std::max(0.4f, w.dpiScale * w.aspectX);
            const float ly = static_cast<float>(GET_Y_LPARAM(lp)) / std::max(0.5f, w.dpiScale);
            auto hitR = [&](const D2D1_RECT_F& r) {
                return r.right > r.left && lx >= r.left && lx <= r.right && ly >= r.top && ly <= r.bottom;
            };
            if (slot == 3) {
                const auto& m = g_sim.desk.media;
                if (!m.active) {
                    static constexpr const wchar_t* kUrls[4] = {
                        L"https://open.spotify.com",
                        L"https://music.youtube.com",
                        L"https://music.yandex.ru",
                        L"https://soundcloud.com"
                    };
                    for (int i = 0; i < 4; ++i) {
                        if (hitR(w.mediaAppRc[i])) {
                            ShellExecuteW(nullptr, L"open", kUrls[i], nullptr, nullptr, SW_SHOWNORMAL);
                            return 0;
                        }
                    }
                } else {
                    if (hitR(w.mediaSeekRc) && m.duration > 0.0 && m.canSeek) {
                        w.draggingSeek = true;
                        float bw = std::max(1.0f, w.mediaBarRc.right - w.mediaBarRc.left);
                        w.seekPreviewFrac = std::clamp((lx - w.mediaBarRc.left) / bw, 0.0f, 1.0f);
                        w.morphSeek = 1.0f;
                        SetCapture(hwnd);
                        RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true);
                        return 0;
                    }
                    if (hitR(w.mediaShuffleRc)) { SendGsmtcCommand(4, m.shuffle ? 0.0 : 1.0); RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true); return 0; }
                    if (hitR(w.mediaRepeatRc)) {
                        double nxt = (m.repeat == 0) ? 2.0 : ((m.repeat == 2) ? 1.0 : 0.0);
                        SendGsmtcCommand(5, nxt);
                        RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true);
                        return 0;
                    }
                    if (hitR(w.mediaPrevRc)) { SendGsmtcCommand(0); RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true); return 0; }
                    if (hitR(w.mediaPlayRc)) { SendGsmtcCommand(1); RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true); return 0; }
                    if (hitR(w.mediaNextRc)) { SendGsmtcCommand(2); RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true); return 0; }
                }
            } else if (slot == 4) {
                for (int i = 0; i < w.clipShownCount && i < 12; ++i) {
                    if (hitR(w.clipRowRc[i]) && i < static_cast<int>(g_sim.desk.clipEntries.size())) {
                        const std::wstring& txt = g_sim.desk.clipEntries[static_cast<size_t>(i)].text;
                        if (OpenClipboard(hwnd)) {
                            EmptyClipboard();
                            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (txt.size() + 1) * sizeof(wchar_t));
                            if (hg) {
                                void* dst = GlobalLock(hg);
                                if (dst) {
                                    memcpy(dst, txt.c_str(), (txt.size() + 1) * sizeof(wchar_t));
                                    GlobalUnlock(hg);
                                    SetClipboardData(CF_UNICODETEXT, hg);
                                } else GlobalFree(hg);
                            }
                            CloseClipboard();
                        }
                        g_sim.desk.clipCopiedUntilMs = GetTickCount64() + 1400ULL;
                        RenderDesktopWidgetSlot(4, GetFestiveConfigSnapshot(), true);
                        return 0;
                    }
                }
            } else if (FolderCategoryForSlot(slot) >= 0) {
                if (hitR(w.folderAddRc) && (w.folderItems.empty() || w.hover)) {
                    BrowseMultiFilesForSlot(hwnd, slot);
                    RenderAllDesktopWidgets(true);
                    return 0;
                }
                if (hitR(w.folderMoreRc) && !w.folderItems.empty()) {
                    OpenFolderPopupForSlot(slot);
                    return 0;
                }
                for (int ci = 0; ci < w.folderShownCount; ++ci) {
                    if (hitR(w.folderItemRc[ci])) {
                        w.folderPressedIdx = w.folderShownIdx[ci];
                        RenderDesktopWidgetSlot(slot, GetFestiveConfigSnapshot(), true);
                        break;
                    }
                }
            } else if (slot == 9) {
                for (int i = 0; i < 5; ++i) {
                    if (!hitR(w.quickBtnRc[i])) continue;
                    if (i == 0) LockWorkStation();
                    else if (i == 1) PostMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, 2);
                    else if (i == 2) ShellExecuteW(nullptr, L"open", L"ms-screenclip:", nullptr, nullptr, SW_SHOWNORMAL);
                    else if (i == 3) ShellExecuteW(nullptr, L"open", L"shell:RecycleBinFolder", nullptr, nullptr, SW_SHOWNORMAL);
                    else if (i == 4) ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                }
            }
        }
        FestiveConfig cfg = GetFestiveConfigSnapshot();
        if (!cfg.nyWidgetLocked) {
            w.dragging = true;
            w.dragMoved = false;
            GetCursorPos(&w.dragStartCursor);
            w.dragPrevCursor = w.dragStartCursor;
            RECT rc{};
            GetWindowRect(hwnd, &rc);
            w.dragStartWin = {rc.left, rc.top};
            w.curX = rc.left;
            w.curY = rc.top;
            SetCapture(hwnd);
        } else if (slot == 0) {
            if (HWND hShell = GetShellWindow()) SetForegroundWindow(hShell);
            TriggerSnowplowNow();
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
    case WM_LBUTTONUP: {
        if (w.draggingSeek) {
            w.draggingSeek = false;
            w.morphSeek = 0.0f;
            if (msg == WM_LBUTTONUP) ReleaseCapture();
            if (g_sim.desk.media.duration > 0.0) {
                SendGsmtcCommand(3, static_cast<double>(w.seekPreviewFrac) * g_sim.desk.media.duration);
            }
            RenderDesktopWidgetSlot(3, GetFestiveConfigSnapshot(), true);
            return 0;
        }
        int pressedIdx = w.folderPressedIdx;
        if (pressedIdx >= 0) {
            w.folderPressedIdx = -1;
            RenderDesktopWidgetSlot(slot, GetFestiveConfigSnapshot(), false);
        }
        if (w.dragging) {
            if (msg == WM_LBUTTONUP) ReleaseCapture();
            w.dragging = false;
            if (w.dragMoved) {
                RECT rc{};
                if (GetWindowRect(hwnd, &rc)) {
                    w.curX = rc.left;
                    w.curY = rc.top;
                    SaveWidgetPos(slot, rc.left, rc.top);
                }
            } else if (msg == WM_LBUTTONUP) {
                if (FolderCategoryForSlot(slot) >= 0 && pressedIdx >= 0 &&
                    pressedIdx < static_cast<int>(w.folderItems.size())) {
                    ShellExecuteW(nullptr, L"open", w.folderItems[static_cast<size_t>(pressedIdx)].path.c_str(),
                                  nullptr, nullptr, SW_SHOWNORMAL);
                } else if (slot == 0) {
                    if (HWND hShell = GetShellWindow()) SetForegroundWindow(hShell);
                    TriggerSnowplowNow();
                }
            }
        }
        return 0;
    }
    case WM_CLIPBOARDUPDATE:
        if (slot == 4) {
            CaptureClipboardEntry(hwnd);
            RenderDesktopWidgetSlot(4, GetFestiveConfigSnapshot(), true);
        }
        return 0;
    case WM_DROPFILES:
        if (FolderCategoryForSlot(slot) >= 0) {
            HDROP drop = reinterpret_cast<HDROP>(wp);
            UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> droppedFiles;
            for (UINT i = 0; i < n; ++i) {
                wchar_t p[MAX_PATH]{};
                if (DragQueryFileW(drop, i, p, MAX_PATH) && p[0]) droppedFiles.emplace_back(p);
            }
            DragFinish(drop);
            AddFilesToFolderSlot(slot, droppedFiles);
            RenderAllDesktopWidgets(true);
        }
        return 0;
    case WM_LBUTTONDBLCLK:
        if (FolderCategoryForSlot(slot) >= 0 && !w.folderItems.empty()) {
            OpenFolderPopupForSlot(slot);
            return 0;
        }
        if (slot == 1 || slot == 7) {
            ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (slot == 5) {
            ShellExecuteW(nullptr, L"open", L"ms-settings:network-status", nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (slot == 2) {
            ForceRefreshBatteryDevices();
            ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (slot == 6) {
            ShellExecuteW(nullptr, L"open", L"https://yandex.ru/pogoda", nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (slot == 3 && g_sim.desk.media.active) {
            OpenMediaSourceUrl(g_sim.desk.media.source);
            return 0;
        }
        if (g_controlHwnd && IsWindow(g_controlHwnd)) {
            PostMessageW(g_controlHwnd, WM_APP_OPEN_SETTINGS, 3, 0);
        }
        return 0;
    case WM_RBUTTONUP:
        if (FolderCategoryForSlot(slot) >= 0) {
            const float lx = static_cast<float>(GET_X_LPARAM(lp)) / std::max(0.4f, w.dpiScale * w.aspectX);
            const float ly = static_cast<float>(GET_Y_LPARAM(lp)) / std::max(0.5f, w.dpiScale);
            POINT pt{}; GetCursorPos(&pt);
            int hitIdx = -1;
            for (int ci = 0; ci < w.folderShownCount; ++ci) {
                const auto& r = w.folderItemRc[ci];
                if (lx >= r.left && lx <= r.right && ly >= r.top && ly <= r.bottom) {
                    hitIdx = w.folderShownIdx[ci];
                    break;
                }
            }
            if (hitIdx >= 0 && hitIdx < static_cast<int>(w.folderItems.size())) {
                ShowFolderItemContextMenu(hwnd, slot, w.folderItems[static_cast<size_t>(hitIdx)].path, pt, false);
            } else {
                ShowFolderCardContextMenu(hwnd, slot, pt);
            }
            return 0;
        } else {
            POINT pt{}; GetCursorPos(&pt);
            ShowGeneralWidgetContextMenu(hwnd, slot, pt);
            return 0;
        }
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

DWORD WINAPI FestiveThreadProc(LPVOID startedEv) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    WNDCLASSEXW oc{sizeof(oc)};
    oc.lpfnWndProc = OverlayWndProc;
    oc.hInstance = g_hInst;
    oc.lpszClassName = kFestiveOverlayClass;
    RegisterClassExW(&oc);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = DesktopWidgetWndProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = kDesktopWidgetClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    RegisterClassExW(&wc);

    WNDCLASSEXW pc{sizeof(pc)};
    pc.style = CS_DBLCLKS;
    pc.lpfnWndProc = FolderPopupWndProc;
    pc.hInstance = g_hInst;
    pc.lpszClassName = kFolderPopupClass;
    pc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    RegisterClassExW(&pc);

    GetPrimaryMonitorRect(g_sim.monRc);
    g_sim.scrW = std::max<int>(1, g_sim.monRc.right - g_sim.monRc.left);
    g_sim.scrH = std::max<int>(1, g_sim.monRc.bottom - g_sim.monRc.top);
    g_sim.lastSweepMs = GetTickCount64();
    g_sim.lastFrameMs = g_sim.lastSweepMs;

    g_overlayHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kFestiveOverlayClass, L"", WS_POPUP,
        g_sim.monRc.left, g_sim.monRc.top, g_sim.scrW, g_sim.scrH,
        nullptr, nullptr, g_hInst, nullptr);
    if (g_overlayHwnd) {
        // Prevents Windows 10/11 Shell from treating our fullscreen overlay as a "rude" app blocking auto-hide taskbar!
        SetPropW(g_overlayHwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(1));
    }

    for (int i = 0; i < kWidgetCount; ++i) {
        g_widgetHwnds[i] = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kDesktopWidgetClass, L"", WS_POPUP,
            g_sim.monRc.right - 310, g_sim.monRc.top + 62 + (i % 5) * 116, 280, 102,
            nullptr, nullptr, g_hInst, nullptr);
    }
    if (g_widgetHwnds[4]) AddClipboardFormatListener(g_widgetHwnds[4]);
    for (int fSlot : {8, 10, 11, 12}) {
        if (g_widgetHwnds[fSlot]) DragAcceptFiles(g_widgetHwnds[fSlot], TRUE);
    }
    g_sim.desk.popup.hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kFolderPopupClass, L"", WS_POPUP,
        g_sim.monRc.left + 100, g_sim.monRc.top + 100, 464, 310,
        nullptr, nullptr, g_hInst, nullptr);

    if (startedEv) SetEvent(static_cast<HANDLE>(startedEv));

    MSG msg{};
    ULONGLONG lastWidgetTick = 0;
    bool highResTimer = false;
    auto setHighRes = [&](bool enable) {
        if (enable == highResTimer) return;
        if (enable) timeBeginPeriod(1);
        else timeEndPeriod(1);
        highResTimer = enable;
    };
    while (!g_stopping.load()) {
        uint32_t cmdMask = g_pendingCmdFlags.exchange(0);
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_stopping = true;
                break;
            }
            if (msg.message == WM_APP_FESTIVE_CFG) {
                cmdMask |= kCmdCfg;
            } else if (msg.message == WM_APP_PLOW_NOW) {
                cmdMask |= kCmdPlow;
            } else if (msg.message == WM_APP_CLEAR_SNOW) {
                cmdMask |= kCmdClearSnow;
            } else if (msg.message == WM_APP_RESET_WIDGET) {
                cmdMask |= kCmdResetPos;
            } else {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (g_stopping.load()) break;

        if (cmdMask & kCmdResetPos) {
            for (int i = 0; i < kWidgetCount; ++i) {
                g_sim.desk.slots[i].curX = -1;
                g_sim.desk.slots[i].curY = -1;
            }
            RenderAllDesktopWidgets(true);
        }
        if (cmdMask & kCmdClearSnow) {
            std::fill(g_sim.trayCols.begin(), g_sim.trayCols.end(), 0.0f);
            g_sim.trayGeo.dirty = true;
            for (auto& kv : g_sim.winSnow) {
                std::fill(kv.second.cols.begin(), kv.second.cols.end(), 0.0f);
                kv.second.geoDirty = true;
            }
            g_sim.burstFlakes.clear();
            g_sim.motes.clear();
            for (auto& b : g_sim.tree.boughs) b.snowLoad = 0.0f;
            for (auto& pr : g_sim.tree.presents) pr.snowAmount = 0.0f;
            EndPlowArrival(GetTickCount64());
        }
        if (cmdMask & kCmdPlow) {
            g_sim.trayPresent = false;
            g_sim.trayVisible = false;
            HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (hTray && IsWindowVisible(hTray) && GetWindowRect(hTray, &g_sim.trayRc)) {
                g_sim.trayPresent = true;
                g_sim.trayVisible = (g_sim.trayRc.top < g_sim.monRc.bottom - 6) &&
                                    (g_sim.trayRc.bottom <= g_sim.monRc.bottom + 2);
            }
            if (g_sim.trayPresent) {
                const int clTop = g_sim.trayVisible
                                    ? std::clamp(static_cast<int>(g_sim.trayRc.top),
                                                 static_cast<int>(g_sim.monRc.bottom - 96),
                                                 static_cast<int>(g_sim.monRc.bottom - 2))
                                    : static_cast<int>(g_sim.monRc.bottom);
                g_sim.lastSettledTrayTop = clTop;
            }
            auto applyDec31Rule = [](FestiveConfig& c) {
                SYSTEMTIME st{};
                GetLocalTime(&st);
                if ((st.wMonth == 12 && st.wDay == 31 && st.wHour >= 12) ||
                    (st.wMonth == 1 && st.wDay == 1)) {
                    c.snowEnabled = true;
                }
            };
            FestiveConfig cfgNow = GetFestiveConfigSnapshot();
            applyDec31Rule(cfgNow);
            if (cfgNow.snowEnabled && cfgNow.taskbarSnowEnabled) {
                int cols = std::max(1, (g_sim.scrW + kColWidthPx - 1) / kColWidthPx);
                if (static_cast<int>(g_sim.trayCols.size()) != cols) {
                    g_sim.trayCols.resize(cols, 0.0f);
                }
                for (int c = 0; c < cols; ++c) {
                    const float uneven = DriftCapForColumn(static_cast<size_t>(c), 4.5f, 12.5f);
                    if (g_sim.trayCols[c] < uneven) g_sim.trayCols[c] = uneven;
                }
                g_sim.trayGeo.dirty = true;
            }
            BeginPlowArrival(GetTickCount64(), true);
        }
        if (cmdMask & kCmdCfg) {
            FestiveConfig cfgNow = GetFestiveConfigSnapshot();
            if (cfgNow.mediaWidgetEnabled) PollGsmtcMediaSnapshot();
            RenderAllDesktopWidgets(true);
        }

        FestiveConfig cfg = GetFestiveConfigSnapshot();
        {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            if ((st.wMonth == 12 && st.wDay == 31 && st.wHour >= 12) ||
                (st.wMonth == 1 && st.wDay == 1)) {
                cfg.snowEnabled = true;
            }
        }
        const bool anyOverlay = cfg.snowEnabled || cfg.garlandMode > 0 || cfg.treeEnabled || cfg.snowmanEnabled || g_sim.plow.active;
        const bool anyWidget = cfg.nyWidgetEnabled || cfg.pcWidgetEnabled ||
                               cfg.batWidgetEnabled || cfg.mediaWidgetEnabled ||
                               cfg.clipWidgetEnabled || cfg.netWidgetEnabled ||
                               cfg.weatherWidgetEnabled || cfg.sysWidgetEnabled ||
                               cfg.folderWidgetEnabled || cfg.quickWidgetEnabled;

        if (!anyOverlay && !anyWidget) {
            RestoreAutoHideIfPlowSaved();
    setHighRes(false);
            if (g_overlayHwnd && IsWindowVisible(g_overlayHwnd)) ShowWindow(g_overlayHwnd, SW_HIDE);
            for (HWND hw : g_widgetHwnds) {
                if (hw && IsWindowVisible(hw)) ShowWindow(hw, SW_HIDE);
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 450, QS_ALLINPUT);
            continue;
        }

        const ULONGLONG now = GetTickCount64();
        bool anyWidgetDragging = false;
        for (int i = 0; i < kWidgetCount; ++i) {
            if (g_sim.desk.slots[i].dragging) { anyWidgetDragging = true; break; }
        }
        const int baseFps = std::clamp(cfg.snowFps, 10, 120);
        const int effFps = g_sim.traySliding
                               ? std::min(baseFps, 30)
                               : (anyWidgetDragging ? std::max(baseFps, 60) : baseFps);
        const ULONGLONG targetFrameMs = static_cast<ULONGLONG>(std::max(8, 1000 / effFps));
        setHighRes(anyOverlay);

        if (anyOverlay) {
            if (g_sim.lastRenderMs == 0 || (now - g_sim.lastRenderMs) >= targetFrameMs) {
                float dt = (g_sim.lastRenderMs == 0) ? (static_cast<float>(targetFrameMs) / 1000.0f)
                                                     : static_cast<float>(now - g_sim.lastRenderMs) / 1000.0f;
                g_sim.lastRenderMs = now;
                g_sim.lastFrameMs = now;
                dt = std::clamp(dt, 0.004f, 0.12f);
                g_sim.timeAcc += dt;

                HMONITOR mon = GetPrimaryMonitorRect(g_sim.monRc);
                const bool fsBlocked = IsFullscreenBlockingFestive(mon);
                if (g_sim.plow.active && (fsBlocked || (!IsDesktopForPlow(g_sim.plow.manualTriggered) && (cfg.snowDesktopOnly || g_sim.plowSavedAutoHide)))) {
                    EndPlowArrival(now);
                }
                if (!fsBlocked) {
                    UpdateWindowTops(now, dt, cfg);
                    HandleMouseBrush(now, dt, cfg);
                    UpdateSnowAndPlow(now, dt, cfg);
                    UpdateTreeAndSnowmen(now, dt, cfg);
                }
                RenderOverlayFrame(cfg);
            }
        } else {
            g_sim.lastRenderMs = 0;
            if (g_overlayHwnd && IsWindowVisible(g_overlayHwnd)) {
                ShowWindow(g_overlayHwnd, SW_HIDE);
            }
            if (g_sim.gpu.initialized) {
                InvalidateCachedOverlayGeos();
                g_sim.gpu.Cleanup();
            }
        }

        bool animActive = false;
        if (anyWidget) {
            if (cfg.mediaWidgetEnabled && (now - g_sim.lastMediaPollMs) >= 950) {
                g_sim.lastMediaPollMs = now;
                PollGsmtcMediaSnapshot();
            }
            const bool wantSpec = cfg.mediaWidgetEnabled && g_sim.desk.media.active && g_sim.desk.media.playing;
            if (wantSpec && !g_sim.desk.specAcquired) {
                AcquireAudioSpectrum();
                g_sim.desk.specAcquired = true;
            } else if (!wantSpec && g_sim.desk.specAcquired) {
                ReleaseAudioSpectrum();
                g_sim.desk.specAcquired = false;
                for (float& v : g_sim.desk.mediaWave) v = 0.0f;
            }
            if (g_sim.desk.specAcquired) {
                std::vector<float> rawBands;
                GetAudioSpectrumBands(22, 55.0f, 12000.0f, rawBands);
                for (int i = 0; i < 22; ++i) {
                    float t = (i < static_cast<int>(rawBands.size())) ? std::clamp(rawBands[static_cast<size_t>(i)], 0.0f, 1.0f) : 0.0f;
                    float cur = g_sim.desk.mediaWave[i];
                    g_sim.desk.mediaWave[i] = cur + (t - cur) * (t > cur ? 0.55f : 0.24f);
                }
            }
            bool anySpringMoving = false;
            for (int i = 0; i < kWidgetCount; ++i) {
                auto& sl = g_sim.desk.slots[i];
                float targetJ = !cfg.widgetJellyFx ? 1.0f : (sl.dragging ? 0.968f : 1.0f);
                float f = (targetJ - sl.jellyScale) * 260.0f - sl.jellyVel * 22.0f;
                sl.jellyVel += f * 0.016f;
                sl.jellyScale += sl.jellyVel * 0.016f;
                if (std::fabs(targetJ - sl.jellyScale) < 0.002f && std::fabs(sl.jellyVel) < 0.01f) {
                    sl.jellyScale = targetJ;
                    sl.jellyVel = 0.0f;
                } else {
                    anySpringMoving = true;
                }
                float tf = (0.0f - sl.jellyTilt) * 190.0f - sl.jellyTiltVel * 14.0f;
                sl.jellyTiltVel += tf * 0.016f;
                sl.jellyTilt += sl.jellyTiltVel * 0.016f;
                if (std::fabs(sl.jellyTilt) < 0.02f && std::fabs(sl.jellyTiltVel) < 0.05f) {
                    sl.jellyTilt = 0.0f;
                    sl.jellyTiltVel = 0.0f;
                } else {
                    anySpringMoving = true;
                }
            }
            if (!g_sim.traySliding && !anyWidgetDragging) {
                MaintainDesktopWidgetsZOrder(g_widgetHwnds, kWidgetCount, cfg.widgetWinDVisible);
            }
            animActive = wantSpec || anySpringMoving || (now < g_sim.desk.clipCopiedUntilMs);
            const ULONGLONG wPeriod = animActive ? 33ULL : 220ULL;
            if ((now - lastWidgetTick) >= wPeriod) {
                lastWidgetTick = now;
                RenderAllDesktopWidgets(false);
            }
        } else {
            if (g_sim.desk.specAcquired) {
                ReleaseAudioSpectrum();
                g_sim.desk.specAcquired = false;
            }
            for (HWND hw : g_widgetHwnds) {
                if (hw && IsWindowVisible(hw)) ShowWindow(hw, SW_HIDE);
            }
        }

        DWORD waitMs = animActive ? 33U : 250U;
        if (anyOverlay) {
            const ULONGLONG elapsed = GetTickCount64() - g_sim.lastRenderMs;
            waitMs = (elapsed < targetFrameMs) ? static_cast<DWORD>(targetFrameMs - elapsed) : 1U;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, std::max<DWORD>(1U, waitMs), QS_ALLINPUT);
    }

    RestoreAutoHideIfPlowSaved();
    setHighRes(false);
    if (g_overlayHwnd) { DestroyWindow(g_overlayHwnd); g_overlayHwnd = nullptr; }
    if (g_widgetHwnds[4]) RemoveClipboardFormatListener(g_widgetHwnds[4]);
    for (int i = 0; i < kWidgetCount; ++i) {
        if (g_widgetHwnds[i]) { DestroyWindow(g_widgetHwnds[i]); g_widgetHwnds[i] = nullptr; }
    }
    if (g_sim.desk.popup.hwnd) { DestroyWindow(g_sim.desk.popup.hwnd); g_sim.desk.popup.hwnd = nullptr; }
    InvalidateCachedOverlayGeos();
    g_sim.gpu.Cleanup();
    g_sim.desk.Cleanup();
    UnregisterClassW(kFestiveOverlayClass, g_hInst);
    UnregisterClassW(kDesktopWidgetClass, g_hInst);
    UnregisterClassW(kFolderPopupClass, g_hInst);
    winrt::uninit_apartment();
    return 0;
}

} // namespace

void StartFestiveFx(HINSTANCE instance, HWND controlHwnd) {
    if (g_thread) return;
    g_hInst = instance;
    g_controlHwnd = controlHwnd;
    g_stopping = false;
    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, FestiveThreadProc, started, 0, &g_threadId);
    if (g_thread && started) WaitForSingleObject(started, 3000);
    if (started) CloseHandle(started);
}

void StopFestiveFx() {
    g_stopping = true;
    if (g_threadId) PostThreadMessageW(g_threadId, WM_QUIT, 0, 0);
    if (g_thread) {
        WaitForSingleObject(g_thread, 3500);
        CloseHandle(g_thread);
        g_thread = nullptr;
        g_threadId = 0;
    }
}

void ApplyFestiveConfig(const FestiveConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        g_cfg = cfg;
    }
    g_pendingCmdFlags.fetch_or(kCmdCfg, std::memory_order_release);
    if (g_threadId) {
        PostThreadMessageW(g_threadId, WM_APP_FESTIVE_CFG, 0, 0);
    }
}

FestiveConfig GetFestiveConfigSnapshot() {
    std::lock_guard<std::mutex> lock(g_cfgMtx);
    return g_cfg;
}

void ApplyFestivePreset(FestiveConfig& cfg, const std::wstring& presetKey) {
    cfg.preset = presetKey;
    if (presetKey == L"winter_vibe") {
        cfg.snowEnabled = true;
        cfg.snowDesktopOnly = true;
        cfg.windowSnowEnabled = true;
        cfg.taskbarSnowEnabled = true;
        cfg.snowplowEnabled = true;
        cfg.snowDensity = 1;
        cfg.snowSpeedPct = 95;
        cfg.snowFps = 60;
        cfg.garlandMode = 4;       // Северное сияние
        cfg.garlandBrightness = 1;
        cfg.garlandOverApps = false;
        cfg.treeEnabled = true;
        cfg.treeDecorEnabled = true;
        cfg.treeSide = 0;
        cfg.treeScale = 1;
        cfg.snowmanEnabled = true;
        cfg.snowmanCount = 1;
        cfg.snowmanScale = 1;
        cfg.snowmanWalk = true;
        cfg.nyWidgetEnabled = true;
        cfg.nyWidgetContent = 1;   // До НГ + время
        cfg.nyWidgetStyle = 1;     // Морозный лёд
        cfg.nyWidgetOpacity = 35;
        cfg.nyWidgetScale = 1;
        cfg.nyWidgetAccent = 0;    // Лёд
    } else if (presetKey == L"holiday") {
        cfg.snowEnabled = true;
        cfg.snowDesktopOnly = true;
        cfg.windowSnowEnabled = true;
        cfg.taskbarSnowEnabled = true;
        cfg.snowplowEnabled = true;
        cfg.snowDensity = 2;       // Метель
        cfg.snowSpeedPct = 135;
        cfg.snowFps = 60;
        cfg.garlandMode = 2;       // Разноцветная волна
        cfg.garlandBrightness = 2;
        cfg.garlandOverApps = false;
        cfg.treeEnabled = true;
        cfg.treeDecorEnabled = true;
        cfg.treeSide = 0;
        cfg.treeScale = 2;
        cfg.snowmanEnabled = true;
        cfg.snowmanCount = 2;
        cfg.snowmanScale = 1;
        cfg.snowmanWalk = true;
        cfg.nyWidgetEnabled = true;
        cfg.nyWidgetContent = 1;
        cfg.nyWidgetStyle = 3;     // Плотный новогодний
        cfg.nyWidgetOpacity = 80;
        cfg.nyWidgetScale = 1;
        cfg.nyWidgetAccent = 1;    // Золото
    } else if (presetKey == L"quiet_night") {
        cfg.snowEnabled = true;
        cfg.snowDesktopOnly = true;
        cfg.windowSnowEnabled = true;
        cfg.taskbarSnowEnabled = true;
        cfg.snowplowEnabled = true;
        cfg.snowDensity = 0;       // Лёгкий
        cfg.snowSpeedPct = 65;
        cfg.snowFps = 30;
        cfg.garlandMode = 1;       // Тёплая классика
        cfg.garlandBrightness = 0;
        cfg.garlandOverApps = false;
        cfg.treeEnabled = true;
        cfg.treeDecorEnabled = true;
        cfg.treeSide = 0;
        cfg.treeScale = 0;
        cfg.snowmanEnabled = false;
        cfg.snowmanCount = 1;
        cfg.snowmanScale = 0;
        cfg.snowmanWalk = false;
        cfg.nyWidgetEnabled = true;
        cfg.nyWidgetContent = 3;   // Компакт
        cfg.nyWidgetStyle = 0;     // Прозрачный
        cfg.nyWidgetOpacity = 14;
        cfg.nyWidgetScale = 0;
        cfg.nyWidgetAccent = 0;
    } else if (presetKey == L"off") {
        cfg.snowEnabled = false;
        cfg.garlandMode = 0;
        cfg.treeEnabled = false;
        cfg.snowmanEnabled = false;
        cfg.nyWidgetEnabled = false;
    }
}

FestiveConfig LoadFestiveConfigFromApp() {
    FestiveConfig c;
    c.preset = AppStringSetting::make(L"festivePreset").get();
    if (c.preset.empty()) c.preset = L"winter_vibe";
    c.snowEnabled = AppGetIntSetting(L"snowEnabled") != 0;
    c.snowDesktopOnly = AppGetIntSetting(L"snowDesktopOnly") != 0;
    c.windowSnowEnabled = AppGetIntSetting(L"windowSnowEnabled") != 0;
    c.taskbarSnowEnabled = AppGetIntSetting(L"taskbarSnowEnabled") != 0;
    c.snowplowEnabled = AppGetIntSetting(L"snowplowEnabled") != 0;
    c.snowplowSkin = std::clamp(AppGetIntSetting(L"snowplowSkin"), 0, 2);
    c.snowDensity = std::clamp(AppGetIntSetting(L"snowDensity"), 0, 2);
    c.snowSpeedPct = std::clamp(AppGetIntSetting(L"snowSpeedPct"), 15, 200);
    c.snowFps = std::clamp(AppGetIntSetting(L"snowFps"), 10, 120);
    c.garlandMode = std::clamp(AppGetIntSetting(L"garlandMode"), 0, 6);
    c.garlandBrightness = std::clamp(AppGetIntSetting(L"garlandBrightness"), 0, 2);
    c.garlandOverApps = AppGetIntSetting(L"garlandOverApps") != 0;
    c.treeEnabled = AppGetIntSetting(L"treeEnabled") != 0;
    c.treeDecorEnabled = AppGetIntSetting(L"treeDecorEnabled") != 0;
    c.treeSide = std::clamp(AppGetIntSetting(L"treeSide"), 0, 1);
    c.treeScale = std::clamp(AppGetIntSetting(L"treeScale"), 0, 2);
    c.snowmanEnabled = AppGetIntSetting(L"snowmanEnabled") != 0;
    c.snowmanCount = std::clamp(AppGetIntSetting(L"snowmanCount"), 1, 3);
    c.snowmanScale = std::clamp(AppGetIntSetting(L"snowmanScale"), 0, 2);
    c.snowmanWalk = AppGetIntSetting(L"snowmanWalk") != 0;
    c.nyWidgetEnabled = AppGetIntSetting(L"nyWidgetEnabled") != 0;
    c.nyWidgetContent = std::clamp(AppGetIntSetting(L"nyWidgetContent"), 0, 3);
    c.nyWidgetStyle = std::clamp(AppGetIntSetting(L"nyWidgetStyle"), 0, 3);
    c.nyWidgetOpacity = std::clamp(AppGetIntSetting(L"nyWidgetOpacity"), 0, 100);
    c.nyWidgetScale = std::clamp(AppGetIntSetting(L"nyWidgetScale"), 0, 2);
    c.nyWidgetAccent = std::clamp(AppGetIntSetting(L"nyWidgetAccent"), 0, 7);
    c.nyWidgetLocked = AppGetIntSetting(L"nyWidgetLocked") != 0;
    c.nyWidgetX = AppGetIntSetting(L"nyWidgetX");
    c.nyWidgetY = AppGetIntSetting(L"nyWidgetY");
    c.pcWidgetEnabled = AppGetIntSetting(L"pcWidgetEnabled") != 0;
    c.pcWidgetX = AppGetIntSetting(L"pcWidgetX");
    c.pcWidgetY = AppGetIntSetting(L"pcWidgetY");
    c.batWidgetEnabled = AppGetIntSetting(L"batWidgetEnabled") != 0;
    c.batWidgetX = AppGetIntSetting(L"batWidgetX");
    c.batWidgetY = AppGetIntSetting(L"batWidgetY");
    c.mediaWidgetEnabled = AppGetIntSetting(L"mediaWidgetEnabled") != 0;
    c.mediaWidgetX = AppGetIntSetting(L"mediaWidgetX");
    c.mediaWidgetY = AppGetIntSetting(L"mediaWidgetY");

    auto bDef = [&](const wchar_t* k, bool def) {
        std::wstring s = AppStringSetting::make(k).get();
        return s.empty() ? def : (_wtoi(s.c_str()) != 0);
    };
    c.widgetJellyFx = bDef(L"widgetJellyFx", true);
    c.widgetWinDVisible = bDef(L"widgetWinDVisible", true);
    c.clipWidgetEnabled = bDef(L"clipWidgetEnabled", false);
    c.clipWidgetMask = bDef(L"clipWidgetMask", false);
    c.clipWidgetX = AppGetIntSetting(L"clipWidgetX");
    c.clipWidgetY = AppGetIntSetting(L"clipWidgetY");
    c.netWidgetEnabled = bDef(L"netWidgetEnabled", false);
    c.netWidgetX = AppGetIntSetting(L"netWidgetX");
    c.netWidgetY = AppGetIntSetting(L"netWidgetY");
    c.weatherWidgetEnabled = bDef(L"weatherWidgetEnabled", false);
    c.weatherWidgetX = AppGetIntSetting(L"weatherWidgetX");
    c.weatherWidgetY = AppGetIntSetting(L"weatherWidgetY");
    std::wstring wc = AppStringSetting::make(L"weatherCity").get();
    if (!wc.empty()) c.weatherCity = wc;
    std::wstring wl1 = AppStringSetting::make(L"weatherLat").get();
    std::wstring wl2 = AppStringSetting::make(L"weatherLon").get();
    if (!wl1.empty() && !wl2.empty()) {
        c.weatherLat = _wtof(wl1.c_str());
        c.weatherLon = _wtof(wl2.c_str());
    }
    c.sysWidgetEnabled = bDef(L"sysWidgetEnabled", false);
    c.sysWidgetX = AppGetIntSetting(L"sysWidgetX");
    c.sysWidgetY = AppGetIntSetting(L"sysWidgetY");
    c.folderWidgetEnabled = bDef(L"folderWidgetEnabled", false);
    c.folderWidgetX = AppGetIntSetting(L"folderWidgetX");
    c.folderWidgetY = AppGetIntSetting(L"folderWidgetY");
    c.folderExtraX[0] = AppGetIntSetting(L"folder1X");
    c.folderExtraY[0] = AppGetIntSetting(L"folder1Y");
    c.folderExtraX[1] = AppGetIntSetting(L"folder2X");
    c.folderExtraY[1] = AppGetIntSetting(L"folder2Y");
    c.folderExtraX[2] = AppGetIntSetting(L"folder3X");
    c.folderExtraY[2] = AppGetIntSetting(L"folder3Y");
    {
        std::wstring sG = AppStringSetting::make(L"folderGridIdx").get();
        if (!sG.empty()) c.folderGridIdx = std::clamp(_wtoi(sG.c_str()), 0, 6);
    }
    c.folderShowLabels = bDef(L"folderShowLabels", true);
    c.folderTakeFromDesktop = bDef(L"folderTakeFromDesktop", true);
    c.folderItems = AppStringSetting::make(L"folderItems").get();
    c.quickWidgetEnabled = bDef(L"quickWidgetEnabled", false);
    c.quickWidgetX = AppGetIntSetting(L"quickWidgetX");
    c.quickWidgetY = AppGetIntSetting(L"quickWidgetY");
    auto iDef = [&](const wchar_t* k, int lo, int hi, int def) {
        std::wstring s = AppStringSetting::make(k).get();
        return s.empty() ? def : std::clamp(_wtoi(s.c_str()), lo, hi);
    };
    c.countdownShape = iDef(L"countdownShape", 0, 1, 0);
    c.countdownName = AppStringSetting::make(L"countdownName").get();
    c.countdownDate = AppStringSetting::make(L"countdownDate").get();
    c.countdownStart = AppStringSetting::make(L"countdownStart").get();
    c.pcShape = iDef(L"pcShape", 0, 1, 0);
    c.clipShape = iDef(L"clipShape", 0, 1, 0);
    c.netShape = iDef(L"netShape", 0, 1, 0);
    c.weatherShape = iDef(L"weatherShape", 0, 1, 0);
    return c;
}

void SaveFestiveConfigToApp(const FestiveConfig& c) {
    AppSetStringSetting(L"festivePreset", c.preset);
    AppSetStringSetting(L"snowEnabled", c.snowEnabled ? L"1" : L"0");
    AppSetStringSetting(L"snowDesktopOnly", c.snowDesktopOnly ? L"1" : L"0");
    AppSetStringSetting(L"windowSnowEnabled", c.windowSnowEnabled ? L"1" : L"0");
    AppSetStringSetting(L"taskbarSnowEnabled", c.taskbarSnowEnabled ? L"1" : L"0");
    AppSetStringSetting(L"snowplowEnabled", c.snowplowEnabled ? L"1" : L"0");
    AppSetStringSetting(L"snowplowSkin", std::to_wstring(std::clamp(c.snowplowSkin, 0, 2)));
    AppSetStringSetting(L"snowDensity", std::to_wstring(std::clamp(c.snowDensity, 0, 2)));
    AppSetStringSetting(L"snowSpeedPct", std::to_wstring(std::clamp(c.snowSpeedPct, 15, 200)));
    AppSetStringSetting(L"snowFps", std::to_wstring(std::clamp(c.snowFps, 10, 120)));
    AppSetStringSetting(L"garlandMode", std::to_wstring(std::clamp(c.garlandMode, 0, 6)));
    AppSetStringSetting(L"garlandBrightness", std::to_wstring(std::clamp(c.garlandBrightness, 0, 2)));
    AppSetStringSetting(L"garlandOverApps", c.garlandOverApps ? L"1" : L"0");
    AppSetStringSetting(L"treeEnabled", c.treeEnabled ? L"1" : L"0");
    AppSetStringSetting(L"treeDecorEnabled", c.treeDecorEnabled ? L"1" : L"0");
    AppSetStringSetting(L"treeSide", std::to_wstring(std::clamp(c.treeSide, 0, 1)));
    AppSetStringSetting(L"treeScale", std::to_wstring(std::clamp(c.treeScale, 0, 2)));
    AppSetStringSetting(L"snowmanEnabled", c.snowmanEnabled ? L"1" : L"0");
    AppSetStringSetting(L"snowmanCount", std::to_wstring(std::clamp(c.snowmanCount, 1, 3)));
    AppSetStringSetting(L"snowmanScale", std::to_wstring(std::clamp(c.snowmanScale, 0, 2)));
    AppSetStringSetting(L"snowmanWalk", c.snowmanWalk ? L"1" : L"0");
    AppSetStringSetting(L"nyWidgetEnabled", c.nyWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"nyWidgetContent", std::to_wstring(std::clamp(c.nyWidgetContent, 0, 3)));
    AppSetStringSetting(L"nyWidgetStyle", std::to_wstring(std::clamp(c.nyWidgetStyle, 0, 3)));
    AppSetStringSetting(L"nyWidgetOpacity", std::to_wstring(std::clamp(c.nyWidgetOpacity, 0, 100)));
    AppSetStringSetting(L"nyWidgetScale", std::to_wstring(std::clamp(c.nyWidgetScale, 0, 2)));
    AppSetStringSetting(L"nyWidgetAccent", std::to_wstring(std::clamp(c.nyWidgetAccent, 0, 7)));
    AppSetStringSetting(L"nyWidgetLocked", c.nyWidgetLocked ? L"1" : L"0");
    AppSetStringSetting(L"nyWidgetX", std::to_wstring(c.nyWidgetX));
    AppSetStringSetting(L"nyWidgetY", std::to_wstring(c.nyWidgetY));
    AppSetStringSetting(L"pcWidgetEnabled", c.pcWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"pcWidgetX", std::to_wstring(c.pcWidgetX));
    AppSetStringSetting(L"pcWidgetY", std::to_wstring(c.pcWidgetY));
    AppSetStringSetting(L"batWidgetEnabled", c.batWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"batWidgetX", std::to_wstring(c.batWidgetX));
    AppSetStringSetting(L"batWidgetY", std::to_wstring(c.batWidgetY));
    AppSetStringSetting(L"mediaWidgetEnabled", c.mediaWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"mediaWidgetX", std::to_wstring(c.mediaWidgetX));
    AppSetStringSetting(L"mediaWidgetY", std::to_wstring(c.mediaWidgetY));
    AppSetStringSetting(L"widgetJellyFx", c.widgetJellyFx ? L"1" : L"0");
    AppSetStringSetting(L"widgetWinDVisible", c.widgetWinDVisible ? L"1" : L"0");
    AppSetStringSetting(L"clipWidgetEnabled", c.clipWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"clipWidgetMask", c.clipWidgetMask ? L"1" : L"0");
    AppSetStringSetting(L"clipWidgetX", std::to_wstring(c.clipWidgetX));
    AppSetStringSetting(L"clipWidgetY", std::to_wstring(c.clipWidgetY));
    AppSetStringSetting(L"netWidgetEnabled", c.netWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"netWidgetX", std::to_wstring(c.netWidgetX));
    AppSetStringSetting(L"netWidgetY", std::to_wstring(c.netWidgetY));
    AppSetStringSetting(L"weatherWidgetEnabled", c.weatherWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"weatherWidgetX", std::to_wstring(c.weatherWidgetX));
    AppSetStringSetting(L"weatherWidgetY", std::to_wstring(c.weatherWidgetY));
    AppSetStringSetting(L"weatherCity", c.weatherCity);
    AppSetStringSetting(L"weatherLat", std::to_wstring(c.weatherLat));
    AppSetStringSetting(L"weatherLon", std::to_wstring(c.weatherLon));
    AppSetStringSetting(L"sysWidgetEnabled", c.sysWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"sysWidgetX", std::to_wstring(c.sysWidgetX));
    AppSetStringSetting(L"sysWidgetY", std::to_wstring(c.sysWidgetY));
    AppSetStringSetting(L"folderWidgetEnabled", c.folderWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"folderWidgetX", std::to_wstring(c.folderWidgetX));
    AppSetStringSetting(L"folderWidgetY", std::to_wstring(c.folderWidgetY));
    AppSetStringSetting(L"folder1X", std::to_wstring(c.folderExtraX[0]));
    AppSetStringSetting(L"folder1Y", std::to_wstring(c.folderExtraY[0]));
    AppSetStringSetting(L"folder2X", std::to_wstring(c.folderExtraX[1]));
    AppSetStringSetting(L"folder2Y", std::to_wstring(c.folderExtraY[1]));
    AppSetStringSetting(L"folder3X", std::to_wstring(c.folderExtraX[2]));
    AppSetStringSetting(L"folder3Y", std::to_wstring(c.folderExtraY[2]));
    AppSetStringSetting(L"folderGridIdx", std::to_wstring(std::clamp(c.folderGridIdx, 0, 6)));
    AppSetStringSetting(L"folderShowLabels", c.folderShowLabels ? L"1" : L"0");
    AppSetStringSetting(L"folderTakeFromDesktop", c.folderTakeFromDesktop ? L"1" : L"0");
    AppSetStringSetting(L"folderItems", c.folderItems);
    AppSetStringSetting(L"quickWidgetEnabled", c.quickWidgetEnabled ? L"1" : L"0");
    AppSetStringSetting(L"quickWidgetX", std::to_wstring(c.quickWidgetX));
    AppSetStringSetting(L"quickWidgetY", std::to_wstring(c.quickWidgetY));
    AppSetStringSetting(L"countdownShape", std::to_wstring(std::clamp(c.countdownShape, 0, 1)));
    AppSetStringSetting(L"countdownName", c.countdownName);
    AppSetStringSetting(L"countdownDate", c.countdownDate);
    AppSetStringSetting(L"countdownStart", c.countdownStart);
    AppSetStringSetting(L"pcShape", std::to_wstring(std::clamp(c.pcShape, 0, 1)));
    AppSetStringSetting(L"clipShape", std::to_wstring(std::clamp(c.clipShape, 0, 1)));
    AppSetStringSetting(L"netShape", std::to_wstring(std::clamp(c.netShape, 0, 1)));
    AppSetStringSetting(L"weatherShape", std::to_wstring(std::clamp(c.weatherShape, 0, 1)));
}

void TriggerSnowplowNow() {
    g_pendingCmdFlags.fetch_or(kCmdPlow, std::memory_order_release);
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_PLOW_NOW, 0, 0);
}

void ClearAllSnowNow() {
    g_pendingCmdFlags.fetch_or(kCmdClearSnow, std::memory_order_release);
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_CLEAR_SNOW, 0, 0);
}

void ResetDesktopWidgetPosition() {
    {
        std::lock_guard<std::mutex> lock(g_cfgMtx);
        g_cfg.nyWidgetX = -1; g_cfg.nyWidgetY = -1;
        g_cfg.pcWidgetX = -1; g_cfg.pcWidgetY = -1;
        g_cfg.batWidgetX = -1; g_cfg.batWidgetY = -1;
        g_cfg.mediaWidgetX = -1; g_cfg.mediaWidgetY = -1;
        g_cfg.clipWidgetX = -1; g_cfg.clipWidgetY = -1;
        g_cfg.netWidgetX = -1; g_cfg.netWidgetY = -1;
        g_cfg.weatherWidgetX = -1; g_cfg.weatherWidgetY = -1;
        g_cfg.sysWidgetX = -1; g_cfg.sysWidgetY = -1;
        g_cfg.folderWidgetX = -1; g_cfg.folderWidgetY = -1;
        for (int i = 0; i < 3; ++i) {
            g_cfg.folderExtraX[i] = -1;
            g_cfg.folderExtraY[i] = -1;
        }
        g_cfg.quickWidgetX = -1; g_cfg.quickWidgetY = -1;
    }
    const wchar_t* keys[] = {
        L"nyWidgetX", L"nyWidgetY", L"pcWidgetX", L"pcWidgetY",
        L"batWidgetX", L"batWidgetY", L"mediaWidgetX", L"mediaWidgetY",
        L"clipWidgetX", L"clipWidgetY", L"netWidgetX", L"netWidgetY",
        L"weatherWidgetX", L"weatherWidgetY", L"sysWidgetX", L"sysWidgetY",
        L"folderWidgetX", L"folderWidgetY",
        L"folder1X", L"folder1Y", L"folder2X", L"folder2Y", L"folder3X", L"folder3Y",
        L"quickWidgetX", L"quickWidgetY"
    };
    for (const wchar_t* k : keys) AppSetStringSetting(k, L"-1");
    g_pendingCmdFlags.fetch_or(kCmdResetPos, std::memory_order_release);
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_RESET_WIDGET, 0, 0);
}

uint64_t GetFestiveSnowSweptCount() {
    return g_sweptSnowCount.load(std::memory_order_relaxed);
}

int GetOrganizedDesktopCount() {
    std::lock_guard<std::mutex> lock(g_folderOpsMtx);
    int count = 0;
    for (int cat = 0; cat < 4; ++cat) {
        count += static_cast<int>(ScanCategoryFolder(cat).size());
    }
    return count;
}

int OrganizeDesktopFoldersNow() {
    {
        std::lock_guard<std::mutex> lock(g_folderOpsMtx);
        const std::wstring desktopDir = GetUserDesktopDir();
        const std::wstring storeRoot = GetFolderStoreRoot();
        if (desktopDir.empty() || storeRoot.empty()) return 0;

        SHCreateDirectoryExW(nullptr, storeRoot.c_str(), nullptr);
        for (int cat = 0; cat < 4; ++cat) {
            SHCreateDirectoryExW(nullptr, (storeRoot + L"\\" + CategoryFolderSlug(cat)).c_str(), nullptr);
        }

        const std::wstring manifestPath = storeRoot + L"\\manifest.txt";
        auto mf = LoadFolderManifest(manifestPath);

        std::vector<std::wstring> toMove;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((desktopDir + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!ShouldSkipDesktopShortcut(fd.cFileName, fd.dwFileAttributes)) {
                    toMove.emplace_back(fd.cFileName);
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }

        bool changed = false;
        for (const auto& name : toMove) {
            const std::wstring src = desktopDir + L"\\" + name;
            const int cat = ClassifyDesktopShortcut(name, src);
            const std::wstring destDir = storeRoot + L"\\" + CategoryFolderSlug(cat);
            const std::wstring dest = MakeUniqueDestPath(destDir, name);
            if (MoveFileExW(src.c_str(), dest.c_str(), MOVEFILE_COPY_ALLOWED)) {
                EnsurePlainFile(dest);
                mf.push_back({dest, src});
                changed = true;
            }
        }
        if (changed) SaveFolderManifest(manifestPath, mf);
    }
    g_folderRefreshGen.fetch_add(1, std::memory_order_relaxed);
    g_pendingCmdFlags.fetch_or(kCmdCfg, std::memory_order_release);
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_FESTIVE_CFG, 0, 0);
    return GetOrganizedDesktopCount();
}

int RestoreDesktopFoldersNow() {
    int restored = 0;
    {
        std::lock_guard<std::mutex> lock(g_folderOpsMtx);
        const std::wstring desktopDir = GetUserDesktopDir();
        const std::wstring storeRoot = GetFolderStoreRoot();
        if (desktopDir.empty() || storeRoot.empty()) return 0;

        const std::wstring manifestPath = storeRoot + L"\\manifest.txt";
        auto mf = LoadFolderManifest(manifestPath);
        std::vector<FolderManifestEntry> remaining;
        for (const auto& e : mf) {
            if (GetFileAttributesW(e.stored.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            EnsurePlainFile(e.stored);
            size_t sl = e.original.find_last_of(L"\\/");
            std::wstring origDir = (sl != std::wstring::npos) ? e.original.substr(0, sl) : desktopDir;
            std::wstring origName = (sl != std::wstring::npos && sl + 1 < e.original.size()) ? e.original.substr(sl + 1) : e.original;
            std::wstring dst = MakeUniqueDestPath(origDir, origName);
            if (MoveFileExW(e.stored.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                EnsurePlainFile(dst);
                ++restored;
            } else {
                remaining.push_back(e);
            }
        }

        // Fallback sweep for any remaining files in category folders
        for (int cat = 0; cat < 4; ++cat) {
            const std::wstring dir = storeRoot + L"\\" + CategoryFolderSlug(cat);
            std::vector<std::wstring> names;
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                        _wcsicmp(fd.cFileName, L"desktop.ini") != 0) {
                        names.emplace_back(fd.cFileName);
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            for (const auto& nm : names) {
                std::wstring src = dir + L"\\" + nm;
                EnsurePlainFile(src);
                std::wstring dst = MakeUniqueDestPath(desktopDir, nm);
                if (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                    EnsurePlainFile(dst);
                    ++restored;
                }
            }
        }

        if (remaining.empty()) DeleteFileW(manifestPath.c_str());
        else SaveFolderManifest(manifestPath, remaining);
    }
    if (g_sim.desk.popup.hwnd && IsWindow(g_sim.desk.popup.hwnd)) {
        PostMessageW(g_sim.desk.popup.hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    }
    g_folderRefreshGen.fetch_add(1, std::memory_order_relaxed);
    g_pendingCmdFlags.fetch_or(kCmdCfg, std::memory_order_release);
    if (g_threadId) PostThreadMessageW(g_threadId, WM_APP_FESTIVE_CFG, 0, 0);
    return restored;
}
