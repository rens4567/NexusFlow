#include "taskbar_widget.h"
#include "NexusUI.h"
#include "battery_hub.h"
#include "app_support.h"
#include "festive_fx.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <UIAutomation.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kWidgetClass[] = L"NexusFlowTaskbarWidget";
constexpr wchar_t kTooltipClass[] = L"NexusFlowTaskbarTooltip";
constexpr UINT WM_APP_WIDGET_CONFIG = WM_APP + 88;
constexpr UINT WM_APP_DEMO_ALERTS = WM_APP + 89;
constexpr UINT_PTR kTimerLayoutId = 101;
constexpr UINT_PTR kTimerPaintId = 102;
constexpr UINT_PTR kTimerHoverTipId = 103;
constexpr UINT WM_APP_OPEN_SETTINGS_MSG = WM_APP + 40;

std::atomic<bool> g_widgetEnabled{true};
std::atomic<bool> g_specsMode{false};
std::atomic<bool> g_stopping{false};
std::atomic<int> g_widgetAccent{0};

std::mutex g_itemsCfgMtx;
TaskbarWidgetItemsConfig g_itemsCfg;
int g_appliedPaintMs = 950;
float g_widgetFade = 0.0f;
bool g_layoutTimerFast = false;
LONG g_prevTrayTop = -1;

// Cached theme / fullscreen state to eliminate redundant Registry/INI/OpenProcess calls
bool g_cachedLightText = true;
ULONGLONG g_cachedLightTick = 0;
HWND g_cachedFsFg = nullptr;
bool g_cachedFsResult = false;
ULONGLONG g_cachedFsTick = 0;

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

CachedDib g_widgetDib;
CachedDib g_tipDib;

HINSTANCE g_hInst = nullptr;
HWND g_controlHwnd = nullptr;
HWND g_widgetHwnd = nullptr;
HWND g_tipHwnd = nullptr;
HANDLE g_thread = nullptr;
DWORD g_threadId = 0;

bool g_hover = false;
bool g_trackingMouse = false;
bool g_tipVisible = false;
int g_lastX = -10000;
int g_lastY = -10000;
int g_lastWidthPx = 0;
int g_lastHeightPx = 0;
std::wstring g_lastRenderSig;
std::wstring g_lastTipSig;

ComPtr<ID2D1Factory> g_d2dFactory;
ComPtr<IDWriteFactory> g_dwFactory;
ComPtr<ID2D1DCRenderTarget> g_dcRt;
ComPtr<IDWriteTextFormat> g_textFmt;
ComPtr<IDWriteTextFormat> g_tipFmt;
ComPtr<IUIAutomation> g_widgetUia;
ComPtr<ID2D1StrokeStyle> g_roundStroke;

float g_slotPctW = 32.0f;
float g_slotRamW = 50.0f;
float g_slotTempW = 24.0f;
bool g_slotWidthsReady = false;

bool IsLightTaskbarTheme() {
    DWORD val = 0, sz = sizeof(val);
    HKEY key = nullptr;
    bool light = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        if (RegQueryValueExW(key, L"SystemUsesLightTheme", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS) {
            light = (val != 0);
        }
        RegCloseKey(key);
    }
    return light;
}

std::wstring g_cachedTbStyle;

bool ShouldUseLightText(bool forceRefresh = false) {
    const ULONGLONG now = GetTickCount64();
    if (!forceRefresh && g_cachedLightTick != 0 && (now - g_cachedLightTick) < 1000) {
        return g_cachedLightText;
    }
    const int tid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    const auto pal = NexusTheme::ResolveCompactThemePalette(tid);
    const bool followTheme = (AppGetIntSetting(L"taskbarFollowTheme") != 0);
    std::wstring style = AppGetStringSetting(L"taskbarStyle", L"default");
    for (auto& c : style) c = static_cast<wchar_t>(towlower(c));
    g_cachedTbStyle = style;
    if (style == L"nothing" || style == L"docklike" || style == L"tiles" || style == L"bubbles" ||
        (followTheme && style == L"default" && tid == 10)) {
        g_cachedLightText = true;
    } else if (style == L"theme" && pal.hasCustomThemeTint) {
        g_cachedLightText = pal.dark;
    } else if (!style.empty() && style != L"default") {
        g_cachedLightText = !(style == L"opaque" && IsLightTaskbarTheme());
    } else {
        g_cachedLightText = !IsLightTaskbarTheme();
    }
    g_cachedLightTick = now;
    return g_cachedLightText;
}

float MeasureTextDip(IDWriteTextFormat* fmt, const std::wstring& txt) {
    if (!g_dwFactory || !fmt || txt.empty()) return 20.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dwFactory->CreateTextLayout(txt.c_str(), static_cast<UINT32>(txt.size()),
                                             fmt, 420.0f, 32.0f, &layout))) {
        return static_cast<float>(txt.size()) * 7.5f;
    }
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return std::ceil(m.widthIncludingTrailingWhitespace);
}

void EnsureD2d() {
    if (!g_d2dFactory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&g_d2dFactory));
    }
    if (!g_dwFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(g_dwFactory.GetAddressOf()));
    }
    if (!g_dcRt && g_d2dFactory) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f,
            D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
        g_d2dFactory->CreateDCRenderTarget(&props, &g_dcRt);
        if (g_dcRt) {
            g_dcRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            if (g_dwFactory) {
                ComPtr<IDWriteRenderingParams> rp;
                if (SUCCEEDED(g_dwFactory->CreateCustomRenderingParams(
                        1.8f, 0.35f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                        DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, rp.GetAddressOf())) && rp) {
                    g_dcRt->SetTextRenderingParams(rp.Get());
                }
            }
        }
    }
    static int s_lastTextTid = -1;
    static int s_lastTextFm = -1;
    const int curTid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    const int curFm = NexusTheme::g_uiFontMode.load(std::memory_order_relaxed);
    if (g_textFmt && (s_lastTextTid != curTid || s_lastTextFm != curFm)) {
        g_textFmt.Reset();
        g_slotWidthsReady = false;
    }
    if (!g_textFmt && g_dwFactory) {
        s_lastTextTid = curTid;
        s_lastTextFm = curFm;
        IDWriteFontCollection* col = nullptr;
        const wchar_t* face = NexusTheme::ResolveUiFontFace(
            curFm, curTid, g_dwFactory.Get(), L"Segoe UI Variable Text", &col);
        const float sz = (col != nullptr) ? 11.4f : 12.5f;
        HRESULT hrFmt = g_dwFactory->CreateTextFormat(
            face, col, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, sz, L"ru-RU", &g_textFmt);
        if (FAILED(hrFmt) || !g_textFmt) {
            g_dwFactory->CreateTextFormat(
                L"Segoe UI", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.5f, L"ru-RU", &g_textFmt);
        }
        if (g_textFmt) {
            g_textFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g_textFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            g_textFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
    if (!g_tipFmt && g_dwFactory) {
        g_dwFactory->CreateTextFormat(
            L"Segoe UI Variable Text", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            12.5f, L"ru-RU", &g_tipFmt);
        if (!g_tipFmt) {
            g_dwFactory->CreateTextFormat(
                L"Segoe UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.5f, L"ru-RU", &g_tipFmt);
        }
        if (g_tipFmt) {
            g_tipFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g_tipFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            g_tipFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
    if (!g_roundStroke && g_d2dFactory) {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND, 4.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
        g_d2dFactory->CreateStrokeStyle(&sp, nullptr, 0, &g_roundStroke);
    }
    if (!g_slotWidthsReady && g_textFmt && g_dwFactory) {
        g_slotPctW = MeasureTextDip(g_textFmt.Get(), L"100%") + 1.0f;
        g_slotRamW = MeasureTextDip(g_textFmt.Get(), L"99.9 GB") + 1.0f;
        g_slotTempW = MeasureTextDip(g_textFmt.Get(), L"99°") + 1.0f;
        g_slotWidthsReady = true;
    }
}

void ReleaseD2d() {
    g_roundStroke.Reset();
    g_tipFmt.Reset();
    g_textFmt.Reset();
    g_dcRt.Reset();
    g_dwFactory.Reset();
    g_d2dFactory.Reset();
    g_slotWidthsReady = false;
}

bool IsTrayAboveWidget(HWND hTray, HWND hWid) {
    if (!hTray || !hWid) return false;
    HWND cur = hWid;
    for (int i = 0; i < 48 && cur; ++i) {
        cur = GetWindow(cur, GW_HWNDPREV);
        if (cur == hTray) return true;
    }
    return false;
}

bool IsFullscreenAppCoveringMonitor(HMONITOR targetMon) {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        g_cachedFsFg = fg;
        g_cachedFsResult = false;
        return false;
    }
    const ULONGLONG now = GetTickCount64();
    if (fg == g_cachedFsFg && (now - g_cachedFsTick) < 250) {
        return g_cachedFsResult;
    }
    g_cachedFsFg = fg;
    g_cachedFsTick = now;
    g_cachedFsResult = false;

    wchar_t cls[64]{};
    if (GetClassNameW(fg, cls, 64) > 0) {
        if (wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, kWidgetClass) == 0 || wcscmp(cls, kTooltipClass) == 0) {
            return false;
        }
    }
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) != targetMon) return false;
    RECT rcW{};
    MONITORINFO mi{sizeof(mi)};
    if (!GetWindowRect(fg, &rcW) || !GetMonitorInfoW(targetMon, &mi)) return false;
    const LONG style = GetWindowLongW(fg, GWL_STYLE);
    if ((style & WS_CAPTION) != 0) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid) {
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            wchar_t exePath[MAX_PATH]{};
            DWORD cch = MAX_PATH;
            if (QueryFullProcessImageNameW(hProc, 0, exePath, &cch)) {
                const wchar_t* slash = wcsrchr(exePath, L'\\');
                const wchar_t* base = slash ? slash + 1 : exePath;
                if (_wcsicmp(base, L"StartMenuExperienceHost.exe") == 0 ||
                    _wcsicmp(base, L"SearchHost.exe") == 0 ||
                    _wcsicmp(base, L"SearchApp.exe") == 0 ||
                    _wcsicmp(base, L"ShellExperienceHost.exe") == 0 ||
                    _wcsicmp(base, L"LockApp.exe") == 0) {
                    CloseHandle(hProc);
                    return false;
                }
            }
            CloseHandle(hProc);
        }
    }
    g_cachedFsResult = rcW.left <= mi.rcMonitor.left && rcW.top <= mi.rcMonitor.top &&
                       rcW.right >= mi.rcMonitor.right && rcW.bottom >= mi.rcMonitor.bottom;
    return g_cachedFsResult;
}

int GetTaskbarButtonsRightEdge(HWND hTray, const RECT& rcTray, const RECT& rcNotify) {
    static ULONGLONG s_lastScanMs = 0;
    static int s_cachedRight = 0;
    static HWND s_cachedTray = nullptr;
    const ULONGLONG now = GetTickCount64();
    if (hTray == s_cachedTray && (now - s_lastScanMs) < 550 && s_cachedRight >= rcTray.left) {
        return std::min<int>(s_cachedRight, rcNotify.left);
    }
    s_lastScanMs = now;
    s_cachedTray = hTray;
    int maxRight = static_cast<int>(rcTray.left) + 80;

    // On Windows 10, MSTaskListWClass child rect directly bounds the running app buttons
    HWND taskList = FindWindowExW(FindWindowExW(FindWindowExW(hTray, nullptr, L"ReBarWindow32", nullptr),
                                                nullptr, L"MSTaskSwWClass", nullptr),
                                  nullptr, L"MSTaskListWClass", nullptr);
    if (taskList) {
        RECT r{};
        if (GetWindowRect(taskList, &r) && r.right > maxRight && r.right <= rcNotify.left) {
            maxRight = r.right;
        }
    }

    // On Windows 11 XAML taskbar, query UIA for the rightmost taskbar app/system button before TrayNotifyWnd
    if (!g_widgetUia) {
        CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                         __uuidof(IUIAutomation), reinterpret_cast<void**>(g_widgetUia.GetAddressOf()));
    }
    if (g_widgetUia) {
        ComPtr<IUIAutomationElement> root;
        if (SUCCEEDED(g_widgetUia->ElementFromHandle(hTray, &root)) && root) {
            VARIANT vBtn{}; vBtn.vt = VT_I4; vBtn.lVal = UIA_ButtonControlTypeId;
            ComPtr<IUIAutomationCondition> cond;
            g_widgetUia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, &cond);
            ComPtr<IUIAutomationElementArray> arr;
            if (cond && SUCCEEDED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) && arr) {
                int len = 0; arr->get_Length(&len);
                for (int i = 0; i < std::min(len, 64); ++i) {
                    ComPtr<IUIAutomationElement> el;
                    if (FAILED(arr->GetElement(i, &el)) || !el) continue;
                    RECT br{};
                    if (SUCCEEDED(el->get_CurrentBoundingRectangle(&br))) {
                        if (br.right > br.left && br.right <= rcNotify.left - 2 && br.left >= rcTray.left) {
                            BSTR aid = nullptr;
                            bool isTrayChild = false;
                            if (SUCCEEDED(el->get_CurrentAutomationId(&aid)) && aid) {
                                if (wcsstr(aid, L"SystemTray") || wcsstr(aid, L"Notification")) isTrayChild = true;
                                SysFreeString(aid);
                            }
                            if (!isTrayChild && br.right > maxRight) maxRight = br.right;
                        }
                    }
                }
            }
        }
    }
    s_cachedRight = maxRight;
    return std::min<int>(maxRight, rcNotify.left);
}

bool ShouldShowWidgetAt(HWND& outTray, RECT& outTrayRc, RECT& outNotifyRc, HMONITOR& outMon, bool* outEdgeVisible = nullptr) {
    if (outEdgeVisible) *outEdgeVisible = false;
    if (!g_widgetEnabled.load()) return false;
    outTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!outTray || !IsWindowVisible(outTray)) return false;
    if (!GetWindowRect(outTray, &outTrayRc)) return false;
    outMon = MonitorFromWindow(outTray, MONITOR_DEFAULTTONULL);
    if (!outMon) return false;
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(outMon, &mi)) return false;
    if (IsFullscreenAppCoveringMonitor(outMon)) return false;
    const bool edgeVisible = (outTrayRc.top < mi.rcMonitor.bottom - 2 && outTrayRc.bottom <= mi.rcMonitor.bottom + 44);
    if (outEdgeVisible) *outEdgeVisible = edgeVisible;
    if (!edgeVisible && g_widgetFade <= 0.02f) return false;
    HWND hNotify = FindWindowExW(outTray, nullptr, L"TrayNotifyWnd", nullptr);
    if (!hNotify || !GetWindowRect(hNotify, &outNotifyRc)) return false;
    return true;
}

struct WidgetItem {
    enum class IconType {
        Headset, Mouse, Keyboard, Controller, Laptop,
        Cpu, Gpu, Ram, Temp
    };
    IconType icon = IconType::Mouse;
    std::wstring text;
    float fixedSlotDipW = 32.0f;
    bool charging = false;
    bool low = false;
};

std::vector<WidgetItem> BuildCurrentItems() {
    EnsureD2d();
    std::vector<WidgetItem> items;
    if (g_specsMode.load()) {
        TaskbarWidgetItemsConfig cfg;
        {
            std::lock_guard<std::mutex> lock(g_itemsCfgMtx);
            cfg = g_itemsCfg;
        }
        if (!cfg.showCpuPct && !cfg.showCpuTemp && !cfg.showGpuPct && !cfg.showGpuTemp &&
            !cfg.showRam && !cfg.showMaxTemp && !cfg.showBatteriesInSpecs) {
            cfg.showRam = true;
            cfg.showCpuTemp = true;
        }

        PcSpecsInfo sp = GetPcSpecsSnapshot();
        const bool cpuHot = (sp.cpuTempCelsius > 65);
        const bool gpuHot = (sp.gpuTempCelsius > 70);

        if (cfg.showCpuPct) {
            WidgetItem it;
            it.icon = WidgetItem::IconType::Cpu;
            it.text = std::to_wstring(sp.cpuPercent) + L"%";
            it.fixedSlotDipW = g_slotPctW;
            it.low = cpuHot;
            items.push_back(std::move(it));
        }
        if (cfg.showCpuTemp) {
            int ct = sp.cpuTempCelsius;
            if (ct > 0) {
                WidgetItem it;
                it.icon = (cfg.showGpuTemp && !cfg.showCpuPct) ? WidgetItem::IconType::Cpu : WidgetItem::IconType::Temp;
                it.text = std::to_wstring(ct) + L"°";
                it.fixedSlotDipW = g_slotTempW;
                it.low = (ct > 65);
                items.push_back(std::move(it));
            }
        }
        if (cfg.showGpuPct && sp.gpuPercent >= 0) {
            WidgetItem it;
            it.icon = WidgetItem::IconType::Gpu;
            it.text = std::to_wstring(sp.gpuPercent) + L"%";
            it.fixedSlotDipW = g_slotPctW;
            it.low = gpuHot;
            items.push_back(std::move(it));
        }
        if (cfg.showGpuTemp && sp.gpuTempCelsius > 0) {
            WidgetItem it;
            it.icon = (cfg.showCpuTemp && !cfg.showGpuPct) ? WidgetItem::IconType::Gpu : WidgetItem::IconType::Temp;
            it.text = std::to_wstring(sp.gpuTempCelsius) + L"°";
            it.fixedSlotDipW = g_slotTempW;
            it.low = gpuHot;
            items.push_back(std::move(it));
        }
        if (cfg.showRam) {
            WidgetItem it;
            it.icon = WidgetItem::IconType::Ram;
            wchar_t buf[32]{};
            if (cfg.ramFormat == 1 && sp.ramTotalGb > 0.5f) {
                _snwprintf_s(buf, _TRUNCATE, L"%.1f/%.0f GB", sp.ramUsedGb, sp.ramTotalGb);
            } else if (cfg.ramFormat == 2 && sp.ramTotalGb > 0.5f) {
                int pct = std::clamp(static_cast<int>(std::lround((sp.ramUsedGb / sp.ramTotalGb) * 100.0f)), 0, 100);
                _snwprintf_s(buf, _TRUNCATE, L"%d%%", pct);
            } else {
                _snwprintf_s(buf, _TRUNCATE, L"%.1f GB", sp.ramUsedGb);
            }
            it.text = buf;
            it.fixedSlotDipW = (cfg.ramFormat == 2) ? g_slotPctW
                                                    : std::max(g_slotRamW, MeasureTextDip(g_textFmt.Get(), it.text));
            items.push_back(std::move(it));
        }
        if (cfg.showMaxTemp && !cfg.showCpuTemp && !cfg.showGpuTemp && sp.tempCelsius > 0) {
            WidgetItem it;
            it.icon = WidgetItem::IconType::Temp;
            it.text = std::to_wstring(sp.tempCelsius) + L"°";
            it.fixedSlotDipW = g_slotTempW;
            it.low = (cpuHot || gpuHot);
            items.push_back(std::move(it));
        }
        if (cfg.showBatteriesInSpecs) {
            auto devs = GetBatteryDevicesSnapshot();
            for (size_t i = 0; i < devs.size() && i < 2; ++i) {
                const auto& d = devs[i];
                WidgetItem it;
                switch (d.kind) {
                case BatteryDeviceKind::Headset:    it.icon = WidgetItem::IconType::Headset; break;
                case BatteryDeviceKind::Keyboard:   it.icon = WidgetItem::IconType::Keyboard; break;
                case BatteryDeviceKind::Controller: it.icon = WidgetItem::IconType::Controller; break;
                case BatteryDeviceKind::Laptop:     it.icon = WidgetItem::IconType::Laptop; break;
                default:                            it.icon = WidgetItem::IconType::Mouse; break;
                }
                it.text = std::to_wstring(d.capacity) + L"%";
                it.fixedSlotDipW = g_slotPctW;
                it.charging = d.charging;
                it.low = (!d.charging && d.capacity <= 20);
                items.push_back(std::move(it));
            }
        }
        if (items.empty()) {
            WidgetItem it;
            it.icon = WidgetItem::IconType::Cpu;
            it.text = std::to_wstring(sp.cpuPercent) + L"%";
            it.fixedSlotDipW = g_slotPctW;
            items.push_back(std::move(it));
        }
        return items;
    }

    auto devs = GetBatteryDevicesSnapshot();
    const size_t maxShown = 4;
    for (size_t i = 0; i < devs.size() && items.size() < maxShown; ++i) {
        const auto& d = devs[i];
        WidgetItem it;
        switch (d.kind) {
        case BatteryDeviceKind::Headset:    it.icon = WidgetItem::IconType::Headset; break;
        case BatteryDeviceKind::Keyboard:   it.icon = WidgetItem::IconType::Keyboard; break;
        case BatteryDeviceKind::Controller: it.icon = WidgetItem::IconType::Controller; break;
        case BatteryDeviceKind::Laptop:     it.icon = WidgetItem::IconType::Laptop; break;
        default:                            it.icon = WidgetItem::IconType::Mouse; break;
        }
        it.text = std::to_wstring(d.capacity) + L"%";
        it.fixedSlotDipW = g_slotPctW;
        it.charging = d.charging;
        it.low = (!d.charging && d.capacity <= 20);
        items.push_back(std::move(it));
    }

    if (items.empty()) {
        WidgetItem it;
        it.icon = WidgetItem::IconType::Laptop;
        it.text = L"—";
        it.fixedSlotDipW = 16.0f;
        items.push_back(std::move(it));
    }
    return items;
}

void DrawVectorIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* strokeBrush,
                    ID2D1SolidColorBrush* boltBrush, WidgetItem::IconType type,
                    float cx, float cy, bool charging) {
    const float sw = 1.45f;
    ID2D1StrokeStyle* ss = g_roundStroke.Get();

    switch (type) {
    case WidgetItem::IconType::Headset: {
        if (g_d2dFactory) {
            ComPtr<ID2D1PathGeometry> pg;
            if (SUCCEEDED(g_d2dFactory->CreatePathGeometry(&pg))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(pg->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(cx - 5.8f, cy + 1.5f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 5.8f, cy + 1.5f),
                                 D2D1::SizeF(5.8f, 6.4f), 0.0f,
                                 D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    rt->DrawGeometry(pg.Get(), strokeBrush, sw, ss);
                }
            }
        }
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.8f, cy + 0.5f, cx - 3.6f, cy + 5.8f), 1.5f, 1.5f), strokeBrush, sw, ss);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 3.6f, cy + 0.5f, cx + 6.8f, cy + 5.8f), 1.5f, 1.5f), strokeBrush, sw, ss);
        break;
    }
    case WidgetItem::IconType::Mouse: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.6f, cy - 6.5f, cx + 4.6f, cy + 6.5f), 4.4f, 4.4f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx, cy - 3.8f), D2D1::Point2F(cx, cy - 1.2f), strokeBrush, sw, ss);
        break;
    }
    case WidgetItem::IconType::Keyboard: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, cy - 4.5f, cx + 7.0f, cy + 4.5f), 1.8f, 1.8f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy - 1.5f), D2D1::Point2F(cx - 2.4f, cy - 1.5f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx - 0.8f, cy - 1.5f), D2D1::Point2F(cx + 1.0f, cy - 1.5f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx + 2.6f, cy - 1.5f), D2D1::Point2F(cx + 4.4f, cy - 1.5f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx - 3.4f, cy + 1.6f), D2D1::Point2F(cx + 3.4f, cy + 1.6f), strokeBrush, sw, ss);
        break;
    }
    case WidgetItem::IconType::Controller: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, cy - 4.2f, cx + 7.0f, cy + 4.2f), 3.4f, 3.4f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy), D2D1::Point2F(cx - 2.1f, cy), strokeBrush, 1.3f, ss);
        rt->DrawLine(D2D1::Point2F(cx - 3.3f, cy - 1.2f), D2D1::Point2F(cx - 3.3f, cy + 1.2f), strokeBrush, 1.3f, ss);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 3.5f, cy - 1.1f), 0.9f, 0.9f), strokeBrush);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.4f, cy + 1.1f), 0.9f, 0.9f), strokeBrush);
        break;
    }
    case WidgetItem::IconType::Laptop: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.6f, cy - 4.0f, cx + 5.2f, cy + 4.0f), 1.6f, 1.6f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx + 6.7f, cy - 1.6f), D2D1::Point2F(cx + 6.7f, cy + 1.6f), strokeBrush, sw, ss);
        break;
    }
    case WidgetItem::IconType::Cpu: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.4f, cy - 4.4f, cx + 4.4f, cy + 4.4f), 1.3f, 1.3f), strokeBrush, sw, ss);
        rt->DrawRectangle(D2D1::RectF(cx - 1.8f, cy - 1.8f, cx + 1.8f, cy + 1.8f), strokeBrush, 1.1f, ss);
        for (float d : {-2.0f, 2.0f}) {
            rt->DrawLine(D2D1::Point2F(cx + d, cy - 4.6f), D2D1::Point2F(cx + d, cy - 6.8f), strokeBrush, 1.25f, ss);
            rt->DrawLine(D2D1::Point2F(cx + d, cy + 4.6f), D2D1::Point2F(cx + d, cy + 6.8f), strokeBrush, 1.25f, ss);
            rt->DrawLine(D2D1::Point2F(cx - 4.6f, cy + d), D2D1::Point2F(cx - 6.8f, cy + d), strokeBrush, 1.25f, ss);
            rt->DrawLine(D2D1::Point2F(cx + 4.6f, cy + d), D2D1::Point2F(cx + 6.8f, cy + d), strokeBrush, 1.25f, ss);
        }
        break;
    }
    case WidgetItem::IconType::Gpu: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.8f, cy - 4.2f, cx + 6.8f, cy + 4.2f), 1.6f, 1.6f), strokeBrush, sw, ss);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 2.3f, cy), 2.1f, 2.1f), strokeBrush, 1.2f, ss);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.8f, cy), 2.1f, 2.1f), strokeBrush, 1.2f, ss);
        rt->DrawLine(D2D1::Point2F(cx - 6.8f, cy - 5.5f), D2D1::Point2F(cx - 6.8f, cy + 5.8f), strokeBrush, sw, ss);
        break;
    }
    case WidgetItem::IconType::Ram: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, cy - 3.6f, cx + 7.0f, cy + 2.6f), 1.4f, 1.4f), strokeBrush, sw, ss);
        rt->DrawLine(D2D1::Point2F(cx - 3.5f, cy - 0.5f), D2D1::Point2F(cx + 3.5f, cy - 0.5f), strokeBrush, 1.15f, ss);
        for (float px : {-4.5f, -1.5f, 1.5f, 4.5f}) {
            rt->DrawLine(D2D1::Point2F(cx + px, cy + 2.8f), D2D1::Point2F(cx + px, cy + 5.2f), strokeBrush, 1.25f, ss);
        }
        break;
    }
    case WidgetItem::IconType::Temp: {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 2.0f, cy - 6.5f, cx + 2.0f, cy + 2.4f), 2.0f, 2.0f), strokeBrush, sw, ss);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 4.0f), 2.8f, 2.8f), strokeBrush, sw, ss);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 4.0f), 1.2f, 1.2f), strokeBrush);
        rt->DrawLine(D2D1::Point2F(cx + 3.6f, cy - 4.2f), D2D1::Point2F(cx + 5.4f, cy - 4.2f), strokeBrush, 1.2f, ss);
        rt->DrawLine(D2D1::Point2F(cx + 3.6f, cy - 1.4f), D2D1::Point2F(cx + 5.0f, cy - 1.4f), strokeBrush, 1.2f, ss);
        break;
    }
    }

    if (charging && boltBrush) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 6.5f, cy - 5.2f), 2.2f, 2.2f), boltBrush);
    }
}

void HideTooltipWindow() {
    g_tipVisible = false;
    g_lastTipSig.clear();
    if (g_tipHwnd && IsWindowVisible(g_tipHwnd)) {
        ShowWindow(g_tipHwnd, SW_HIDE);
    }
}

struct TipLine {
    std::wstring text;
    bool isLow = false;
    bool isCharging = false;
};

void RenderAndShowTooltip() {
    if (!g_tipHwnd || !g_widgetHwnd || !IsWindowVisible(g_widgetHwnd) || !g_hover) {
        HideTooltipWindow();
        return;
    }
    EnsureD2d();
    if (!g_dcRt || !g_tipFmt) return;

    std::vector<TipLine> lines;
    if (g_specsMode.load()) {
        PcSpecsInfo sp = GetPcSpecsSnapshot();
        const bool cpuHot = (sp.cpuTempCelsius > 65);
        const bool gpuHot = (sp.gpuTempCelsius > 70);
        std::wstring cLine = L"CPU: " + std::to_wstring(sp.cpuPercent) + L"%";
        if (sp.cpuTempCelsius > 0) cLine += L" · " + std::to_wstring(sp.cpuTempCelsius) + L"°C";
        lines.push_back({cLine, cpuHot, false});
        if (sp.gpuPercent >= 0) {
            std::wstring gName = sp.gpuName.empty() ? L"GPU" : sp.gpuName;
            std::wstring s = gName + L": " + std::to_wstring(sp.gpuPercent) + L"%";
            int gT = (sp.gpuTempCelsius > 0) ? sp.gpuTempCelsius : sp.tempCelsius;
            if (gT > 0) s += L" · " + std::to_wstring(gT) + L"°C";
            lines.push_back({s, gpuHot, false});
        } else if (sp.tempCelsius > 0) {
            lines.push_back({L"Температура: " + std::to_wstring(sp.tempCelsius) + L"°C", cpuHot || gpuHot, false});
        }
        wchar_t rbuf[64]{};
        _snwprintf_s(rbuf, _TRUNCATE, L"RAM: %.1f / %.1f GB", sp.ramUsedGb, sp.ramTotalGb);
        lines.push_back({rbuf, false, false});
    } else {
        auto devs = GetBatteryDevicesSnapshot();
        for (const auto& d : devs) {
            std::wstring line = d.name + L": " + std::to_wstring(d.capacity) + L"%";
            if (d.charging) line += L" · заряжается";
            lines.push_back({line, !d.charging && d.capacity <= 20, d.charging});
        }
        if (lines.empty()) {
            lines.push_back({L"Устройства не найдены (клик — спеки ПК)", false, false});
        }
    }

    const bool lightUi = IsLightTaskbarTheme() && !ShouldUseLightText();
    std::wstring sig = lightUi ? L"L|" : L"D|";
    for (const auto& l : lines) sig += l.text + (l.isLow ? L"!" : L"") + L"\n";

    HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    const float dpiScale = hTray ? (static_cast<float>(GetDpiForWindow(hTray)) / 96.0f) : 1.0f;

    RECT rcWid{};
    GetWindowRect(g_widgetHwnd, &rcWid);
    HMONITOR mon = MonitorFromWindow(g_widgetHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const float aspectX = GetDisplayStretchInfo(mon).compScaleX;

    float maxLineW = 80.0f;
    for (const auto& l : lines) {
        maxLineW = std::max(maxLineW, MeasureTextDip(g_tipFmt.Get(), l.text));
    }
    const float padX = 10.0f;
    const float padY = 7.0f;
    const float lineH = 19.0f;
    const float dipW = maxLineW + padX * 2.0f;
    const float dipH = lines.size() * lineH + padY * 2.0f;
    const int wPx = std::max(60, static_cast<int>(std::ceil(dipW * dpiScale * aspectX)));
    const int hPx = std::max(28, static_cast<int>(std::ceil(dipH * dpiScale)));

    int x = rcWid.left + (rcWid.right - rcWid.left - wPx) / 2;
    if (x + wPx > mi.rcMonitor.right - 6) x = mi.rcMonitor.right - 6 - wPx;
    if (x < mi.rcMonitor.left + 6) x = mi.rcMonitor.left + 6;
    int y = rcWid.top - hPx - static_cast<int>(std::lround(4.0f * dpiScale));
    if (y < mi.rcMonitor.top + 6) y = rcWid.bottom + 4;

    if (g_tipVisible && sig == g_lastTipSig) {
        SetWindowPos(g_tipHwnd, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }

    HDC screenDc = GetDC(nullptr);
    if (g_tipDib.Ensure(screenDc, wPx, hPx)) {
        RECT bindRc{0, 0, wPx, hPx};
        g_dcRt->SetDpi(96.0f * dpiScale, 96.0f * dpiScale);
        if (SUCCEEDED(g_dcRt->BindDC(g_tipDib.memDc, &bindRc))) {
            g_dcRt->BeginDraw();
            g_dcRt->SetTransform(D2D1::Matrix3x2F::Scale(aspectX, 1.0f));
            g_dcRt->Clear(D2D1::ColorF(0, 0, 0, 0));

            ComPtr<ID2D1SolidColorBrush> bgBr, brdBr, txtBr, lowBr, chgBr;
            g_dcRt->CreateSolidColorBrush(
                lightUi ? D2D1::ColorF(0.97f, 0.98f, 0.99f, 0.97f)
                        : D2D1::ColorF(0.12f, 0.13f, 0.16f, 0.96f), &bgBr);
            g_dcRt->CreateSolidColorBrush(
                lightUi ? D2D1::ColorF(0.75f, 0.78f, 0.83f, 0.95f)
                        : D2D1::ColorF(0.42f, 0.44f, 0.49f, 0.90f), &brdBr);
            g_dcRt->CreateSolidColorBrush(
                lightUi ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.98f)
                        : D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.98f), &txtBr);
            g_dcRt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.36f, 0.35f, 1.0f), &lowBr);
            g_dcRt->CreateSolidColorBrush(D2D1::ColorF(0.42f, 0.92f, 0.60f, 1.0f), &chgBr);

            D2D1_RECT_F box = D2D1::RectF(0.5f, 0.5f, dipW - 0.5f, dipH - 0.5f);
            if (bgBr) g_dcRt->FillRoundedRectangle(D2D1::RoundedRect(box, 4.0f, 4.0f), bgBr.Get());
            if (brdBr) g_dcRt->DrawRoundedRectangle(D2D1::RoundedRect(box, 4.0f, 4.0f), brdBr.Get(), 1.0f);

            for (size_t i = 0; i < lines.size(); ++i) {
                ID2D1SolidColorBrush* br = lines[i].isLow ? lowBr.Get()
                                         : (lines[i].isCharging ? chgBr.Get() : txtBr.Get());
                if (br) {
                    D2D1_RECT_F tr = D2D1::RectF(padX, padY + i * lineH, dipW - padX + 8.0f, padY + (i + 1) * lineH);
                    g_dcRt->DrawText(lines[i].text.c_str(), static_cast<UINT32>(lines[i].text.size()),
                                     g_tipFmt.Get(), tr, br);
                }
            }
            g_dcRt->SetTransform(D2D1::Matrix3x2F::Identity());
            if (g_dcRt->EndDraw() == D2DERR_RECREATE_TARGET) g_dcRt.Reset();
        }

        POINT ptDst{x, y};
        SIZE szWnd{wPx, hPx};
        POINT ptSrc{0, 0};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(g_tipHwnd, screenDc, &ptDst, &szWnd, g_tipDib.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
        if (!g_tipVisible) {
            SetWindowPos(g_tipHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            g_tipVisible = true;
        }
        g_lastTipSig = sig;
    }

    ReleaseDC(nullptr, screenDc);
}

void UpdateWidgetPositionAndRender(bool forceRepaint) {
    if (!g_widgetHwnd || g_stopping.load()) return;

    HWND hTray = nullptr;
    RECT rcTray{}, rcNotify{};
    HMONITOR trayMon = nullptr;
    if (!ShouldShowWidgetAt(hTray, rcTray, rcNotify, trayMon)) {
        HideTooltipWindow();
        if (IsWindowVisible(g_widgetHwnd)) ShowWindow(g_widgetHwnd, SW_HIDE);
        return;
    }

    EnsureD2d();
    if (!g_dcRt || !g_textFmt) return;

    const float dpiScale = static_cast<float>(GetDpiForWindow(hTray)) / 96.0f;
    const float aspectX = GetDisplayStretchInfo(trayMon).compScaleX;
    auto items = BuildCurrentItems();
    const bool lightText = ShouldUseLightText(forceRepaint);

    const int buttonsRight = GetTaskbarButtonsRightEdge(hTray, rcTray, rcNotify);
    const int availPx = std::max(0, static_cast<int>(rcNotify.left) - buttonsRight - 6);

    float padX = 10.0f;
    const float iconSize = 15.0f;
    float iconTextGap = 5.0f;
    float itemGap = 12.0f;
    auto measureW = [&]() {
        float w = padX * 2.0f;
        for (size_t i = 0; i < items.size(); ++i) {
            w += iconSize + iconTextGap + items[i].fixedSlotDipW;
            if (i + 1 < items.size()) w += itemGap;
        }
        return w;
    };
    float contentDipW = measureW();
    int widthPx = std::max(44, static_cast<int>(std::ceil(contentDipW * dpiScale * aspectX)));

    // Prevent overlapping taskbar app icons on narrow screens (e.g. 1440px): first compact gaps, then trim trailing items
    if (availPx > 32 && widthPx > availPx) {
        padX = 6.0f; iconTextGap = 4.0f; itemGap = 7.0f;
        contentDipW = measureW();
        widthPx = std::max(44, static_cast<int>(std::ceil(contentDipW * dpiScale * aspectX)));
        while (items.size() > 1 && widthPx > availPx) {
            items.pop_back();
            contentDipW = measureW();
            widthPx = std::max(44, static_cast<int>(std::ceil(contentDipW * dpiScale * aspectX)));
        }
    }

    const int heightPx = std::max(24, static_cast<int>(rcTray.bottom - rcTray.top));
    const float dipH = static_cast<float>(heightPx) / dpiScale;
    const float dipW = contentDipW;

    int x = rcNotify.left - widthPx - static_cast<int>(std::lround(4.0f * dpiScale));
    int y = rcTray.top;
    if (x < buttonsRight + 4 && availPx >= 48) x = buttonsRight + 4;
    if (x < rcTray.left + 80) x = rcTray.left + 80;

    const int accId = g_widgetAccent.load(std::memory_order_relaxed);
    const int tid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    const int fm = NexusTheme::g_uiFontMode.load(std::memory_order_relaxed);
    const D2D1_COLOR_F accCol = NexusTheme::ResolveWidgetAccentColor(accId, tid);
    const bool useColoredIcons = (accId > 0) || (tid == 10) || (tid == 7) || (tid == 2) || (tid == 4);

    std::wstring sig = (g_hover ? L"H|" : L"N|") + std::wstring(lightText ? L"W|" : L"B|") +
                       std::to_wstring(accId) + L"|" + std::to_wstring(tid) + L"|" + std::to_wstring(fm) + L"|" +
                       std::to_wstring(widthPx) + L"x" + std::to_wstring(heightPx) + L"|" +
                       std::to_wstring(static_cast<int>(std::lround(aspectX * 100.0f))) + L"|";
    for (const auto& it : items) {
        sig += std::to_wstring(static_cast<int>(it.icon)) + L":" + it.text +
               (it.charging ? L"+" : L"") + (it.low ? L"!" : L"") + L";";
    }

    const BYTE fadeByte = static_cast<BYTE>(std::clamp<int>(static_cast<int>(std::lround(g_widgetFade * 255.0f)), 0, 255));
    static BYTE s_lastFadeByte = 255;

    const bool wasVis = IsWindowVisible(g_widgetHwnd) != FALSE;
    if (!forceRepaint && sig == g_lastRenderSig && g_lastWidthPx > 0 && g_lastHeightPx > 0) {
        const bool moved = (x != g_lastX || y != g_lastY);
        const bool alphaChanged = (fadeByte != s_lastFadeByte);
        if (!wasVis || moved || alphaChanged) {
            if (alphaChanged && g_widgetDib.memDc) {
                HDC screenDc = GetDC(nullptr);
                POINT ptDst{x, y};
                SIZE szWnd{g_lastWidthPx, g_lastHeightPx};
                POINT ptSrc{0, 0};
                BLENDFUNCTION bf{AC_SRC_OVER, 0, fadeByte, AC_SRC_ALPHA};
                UpdateLayeredWindow(g_widgetHwnd, screenDc, &ptDst, &szWnd, g_widgetDib.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
                ReleaseDC(nullptr, screenDc);
                s_lastFadeByte = fadeByte;
            }
            if (!wasVis || moved) {
                SetWindowPos(g_widgetHwnd, HWND_TOPMOST, x, y, 0, 0,
                             SWP_NOSIZE | SWP_NOACTIVATE | (wasVis ? SWP_NOZORDER : SWP_SHOWWINDOW) | (moved ? 0 : SWP_NOMOVE));
            }
            g_lastX = x;
            g_lastY = y;
        }
        return;
    }

    HDC screenDc = GetDC(nullptr);
    if (g_widgetDib.Ensure(screenDc, widthPx, heightPx)) {
        RECT bindRc{0, 0, widthPx, heightPx};
        g_dcRt->SetDpi(96.0f * dpiScale, 96.0f * dpiScale);
        if (SUCCEEDED(g_dcRt->BindDC(g_widgetDib.memDc, &bindRc))) {
            g_dcRt->BeginDraw();
            g_dcRt->SetTransform(D2D1::Matrix3x2F::Scale(aspectX, 1.0f));
            g_dcRt->Clear(D2D1::ColorF(0, 0, 0, 0));

            {
                // Alpha >= 1/255 across the pill keeps mouse hover/click/tooltip solid over transparent gaps
                const bool isTiles = (g_cachedTbStyle == L"tiles");
                const bool isBubbles = (g_cachedTbStyle == L"bubbles");
                D2D1_RECT_F pill = D2D1::RectF(1.0f, 4.0f, dipW - 1.0f, dipH - 4.0f);
                ComPtr<ID2D1SolidColorBrush> hovBr, rimBr;
                if (isTiles || isBubbles) {
                    const float rad = isTiles ? 10.0f : std::max(14.0f, (dipH - 8.0f) * 0.5f);
                    const float bgA = g_hover ? 0.96f : 0.90f;
                    g_dcRt->CreateSolidColorBrush(
                        isTiles ? D2D1::ColorF(0.125f, 0.118f, 0.149f, bgA)
                                : D2D1::ColorF(0.110f, 0.118f, 0.145f, bgA), &hovBr);
                    if (hovBr) g_dcRt->FillRoundedRectangle(D2D1::RoundedRect(pill, rad, rad), hovBr.Get());
                    const float rimA = g_hover ? 0.42f : 0.22f;
                    if (accId > 0) {
                        g_dcRt->CreateSolidColorBrush(D2D1::ColorF(accCol.r, accCol.g, accCol.b, rimA), &rimBr);
                    } else {
                        g_dcRt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, rimA), &rimBr);
                    }
                    if (rimBr) g_dcRt->DrawRoundedRectangle(D2D1::RoundedRect(pill, rad, rad), rimBr.Get(), g_hover ? 1.15f : 0.95f);
                } else {
                    const float rad = (g_cachedTbStyle == L"docklike") ? 8.0f : 6.0f;
                    const float bgA = g_hover ? (lightText ? 0.13f : 0.09f) : ((tid == 10) ? 0.16f : 0.005f);
                    const float cVal = (tid == 10 && !g_hover) ? 0.05f : (lightText ? 1.0f : 0.0f);
                    g_dcRt->CreateSolidColorBrush(D2D1::ColorF(cVal, cVal, cVal, bgA), &hovBr);
                    if (hovBr) g_dcRt->FillRoundedRectangle(D2D1::RoundedRect(pill, rad, rad), hovBr.Get());
                    if (g_hover || (accId > 0) || (tid == 10)) {
                        const float rimA = g_hover ? 0.62f : (tid == 10 ? 0.34f : 0.24f);
                        g_dcRt->CreateSolidColorBrush(D2D1::ColorF(accCol.r, accCol.g, accCol.b, rimA), &rimBr);
                        if (rimBr) g_dcRt->DrawRoundedRectangle(D2D1::RoundedRect(pill, rad, rad), rimBr.Get(), g_hover ? 1.1f : 0.85f);
                    }
                }
            }

            ComPtr<ID2D1SolidColorBrush> mainBr, iconAccBr, shadowBr, lowBr, chgBr;
            g_dcRt->CreateSolidColorBrush(
                lightText ? D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.96f)
                          : D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.94f), &mainBr);
            g_dcRt->CreateSolidColorBrush(
                useColoredIcons ? D2D1::ColorF(accCol.r, accCol.g, accCol.b, 0.98f)
                                : (lightText ? D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.96f)
                                             : D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.94f)), &iconAccBr);
            g_dcRt->CreateSolidColorBrush(
                lightText ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f)
                          : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), &shadowBr);
            g_dcRt->CreateSolidColorBrush(
                lightText ? D2D1::ColorF(1.0f, 0.34f, 0.33f, 0.99f)
                          : D2D1::ColorF(0.85f, 0.18f, 0.13f, 0.99f), &lowBr);
            g_dcRt->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.90f, 0.54f, 0.98f), &chgBr);

            float curX = padX;
            const float cy = dipH * 0.5f;
            for (size_t i = 0; i < items.size(); ++i) {
                const auto& it = items[i];
                ID2D1SolidColorBrush* fg = it.low ? lowBr.Get() : mainBr.Get();
                ID2D1SolidColorBrush* icBr = it.low ? lowBr.Get() : iconAccBr.Get();
                float icx = curX + iconSize * 0.5f;

                if (shadowBr) {
                    DrawVectorIcon(g_dcRt.Get(), shadowBr.Get(), nullptr, it.icon, icx + 0.6f, cy + 0.8f, false);
                }
                if (icBr) {
                    DrawVectorIcon(g_dcRt.Get(), icBr, chgBr.Get(), it.icon, icx, cy, it.charging);
                }

                float tx = curX + iconSize + iconTextGap;
                float slotW = it.fixedSlotDipW;
                if (shadowBr) {
                    g_dcRt->DrawText(it.text.c_str(), static_cast<UINT32>(it.text.size()),
                                     g_textFmt.Get(),
                                     D2D1::RectF(tx + 0.6f, 0.8f, tx + slotW + 8.0f, dipH + 0.8f),
                                     shadowBr.Get());
                }
                if (fg) {
                    g_dcRt->DrawText(it.text.c_str(), static_cast<UINT32>(it.text.size()),
                                     g_textFmt.Get(),
                                     D2D1::RectF(tx, 0.0f, tx + slotW + 8.0f, dipH),
                                     fg);
                }

                curX += iconSize + iconTextGap + slotW + itemGap;
            }

            g_dcRt->SetTransform(D2D1::Matrix3x2F::Identity());
            HRESULT hrEnd = g_dcRt->EndDraw();
            if (FAILED(hrEnd)) {
                if (hrEnd == D2DERR_RECREATE_TARGET) g_dcRt.Reset();
                ReleaseDC(nullptr, screenDc);
                return;
            }
        } else {
            ReleaseDC(nullptr, screenDc);
            return;
        }

        // Atomic move + resize + pixel upload BEFORE showing, avoiding any DWM stretch/ghost frame
        POINT ptDst{x, y};
        SIZE szWnd{widthPx, heightPx};
        POINT ptSrc{0, 0};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, fadeByte, AC_SRC_ALPHA};
        UpdateLayeredWindow(g_widgetHwnd, screenDc, &ptDst, &szWnd, g_widgetDib.memDc, &ptSrc, 0, &bf, ULW_ALPHA);
        s_lastFadeByte = fadeByte;
        if (!wasVis || IsTrayAboveWidget(hTray, g_widgetHwnd)) {
            SetWindowPos(g_widgetHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        g_lastX = x;
        g_lastY = y;
        g_lastWidthPx = widthPx;
        g_lastHeightPx = heightPx;
        g_lastRenderSig = sig;
    }

    ReleaseDC(nullptr, screenDc);

    if (g_tipVisible) RenderAndShowTooltip();
}

LRESULT CALLBACK TooltipWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK WidgetWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
    case WM_MOUSEMOVE:
        if (!g_trackingMouse) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            g_trackingMouse = true;
        }
        if (!g_hover) {
            g_hover = true;
            UpdateWidgetPositionAndRender(false);
            SetTimer(hwnd, kTimerHoverTipId, 160, nullptr);
        }
        return 0;
    case WM_MOUSELEAVE:
        g_trackingMouse = false;
        KillTimer(hwnd, kTimerHoverTipId);
        if (g_hover) {
            g_hover = false;
            HideTooltipWindow();
            UpdateWidgetPositionAndRender(false);
        }
        return 0;
    case WM_LBUTTONUP: {
        HideTooltipWindow();
        bool next = !g_specsMode.load();
        g_specsMode.store(next);
        AppSetStringSetting(L"taskbarWidgetSpecsMode", next ? L"1" : L"0");
        if (!next) ForceRefreshBatteryDevices();
        SetTaskbarWidgetConfig(g_widgetEnabled.load(), next);
        UpdateWidgetPositionAndRender(true);
        return 0;
    }
    case WM_RBUTTONUP:
        HideTooltipWindow();
        if (g_controlHwnd && IsWindow(g_controlHwnd)) {
            PostMessageW(g_controlHwnd, WM_APP_OPEN_SETTINGS_MSG, 100, 0);
        }
        return 0;
    case WM_APP_WIDGET_CONFIG: {
        int wantMs = 950;
        {
            std::lock_guard<std::mutex> lock(g_itemsCfgMtx);
            wantMs = (g_itemsCfg.pollRateMode == 0) ? 2000 : (g_itemsCfg.pollRateMode == 2 ? 500 : 950);
        }
        if (wantMs != g_appliedPaintMs) {
            g_appliedPaintMs = wantMs;
            SetTimer(hwnd, kTimerPaintId, static_cast<UINT>(wantMs), nullptr);
        }
        UpdateWidgetPositionAndRender(true);
        return 0;
    }
    case WM_APP_DEMO_ALERTS: {
        int m = static_cast<int>(wp);
        if (m == 1) { g_specsMode.store(false); SetSpecsFastPolling(false); }
        else if (m == 2) { g_specsMode.store(true); SetSpecsFastPolling(true); }
        TriggerAlertDemo(m);
        UpdateWidgetPositionAndRender(true);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerLayoutId) {
            static ULONGLONG s_lastZCheckMs = 0;

            HWND hTray = nullptr;
            RECT rcTray{}, rcNotify{};
            HMONITOR mon = nullptr;
            bool edgeVisible = false;
            if (!ShouldShowWidgetAt(hTray, rcTray, rcNotify, mon, &edgeVisible)) {
                g_widgetFade = 0.0f;
                g_prevTrayTop = -1;
                HideTooltipWindow();
                if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
                if (g_layoutTimerFast) {
                    g_layoutTimerFast = false;
                    SetTimer(hwnd, kTimerLayoutId, 55, nullptr);
                }
            } else {
                const float targetFade = edgeVisible ? 1.0f : 0.0f;
                const float prevFade = g_widgetFade;
                const float step = edgeVisible ? 0.16f : 0.22f;
                if (std::fabs(targetFade - g_widgetFade) <= step) g_widgetFade = targetFade;
                else g_widgetFade += (targetFade > g_widgetFade) ? step : -step;
                const bool trayMoving = (g_prevTrayTop != rcTray.top);
                g_prevTrayTop = rcTray.top;
                const bool wantFast = trayMoving || (std::fabs(targetFade - g_widgetFade) > 0.001f);
                if (wantFast != g_layoutTimerFast) {
                    g_layoutTimerFast = wantFast;
                    SetTimer(hwnd, kTimerLayoutId, wantFast ? 16 : 55, nullptr);
                }
                if (!edgeVisible && g_widgetFade <= 0.02f) {
                    HideTooltipWindow();
                    if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
                } else if (!IsWindowVisible(hwnd) || (std::fabs(g_widgetFade - prevFade) > 0.001f) || trayMoving) {
                    UpdateWidgetPositionAndRender(false);
                } else if (g_lastWidthPx > 0) {
                    const float dpiScale = static_cast<float>(GetDpiForWindow(hTray)) / 96.0f;
                    const int buttonsRight = GetTaskbarButtonsRightEdge(hTray, rcTray, rcNotify);
                    const int availPx = rcNotify.left - buttonsRight - static_cast<int>(std::lround(12.0f * dpiScale));
                    int x = rcNotify.left - g_lastWidthPx - static_cast<int>(std::lround(4.0f * dpiScale));
                    if (x < buttonsRight + 4) {
                        if (availPx >= 48 && g_lastWidthPx > availPx + 4) {
                            UpdateWidgetPositionAndRender(true);
                            return 0;
                        }
                        if (availPx >= 48) x = buttonsRight + 4;
                    }
                    int y = rcTray.top;
                    if (x < rcTray.left + 80) x = rcTray.left + 80;
                    const bool moved = (x != g_lastX || y != g_lastY);
                    const ULONGLONG nowZ = GetTickCount64();
                    bool zFix = false;
                    if ((nowZ - s_lastZCheckMs) >= 500) {
                        s_lastZCheckMs = nowZ;
                        zFix = IsTrayAboveWidget(hTray, hwnd);
                    }
                    if (moved || zFix) {
                        SetWindowPos(hwnd, HWND_TOPMOST, x, y, 0, 0,
                                     SWP_NOSIZE | SWP_NOACTIVATE |
                                     (zFix ? 0 : SWP_NOZORDER) |
                                     (moved ? 0 : SWP_NOMOVE));
                        g_lastX = x;
                        g_lastY = y;
                        if (g_tipVisible) RenderAndShowTooltip();
                    }
                }
            }
        } else if (wp == kTimerPaintId) {
            UpdateWidgetPositionAndRender(false);
        } else if (wp == kTimerHoverTipId) {
            KillTimer(hwnd, kTimerHoverTipId);
            if (g_hover) RenderAndShowTooltip();
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimerLayoutId);
        KillTimer(hwnd, kTimerPaintId);
        KillTimer(hwnd, kTimerHoverTipId);
        if (g_tipHwnd && IsWindow(g_tipHwnd)) {
            DestroyWindow(g_tipHwnd);
            g_tipHwnd = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

DWORD WINAPI WidgetThreadProc(LPVOID startedEv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WidgetWndProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = kWidgetClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    RegisterClassExW(&wc);

    WNDCLASSEXW tc{sizeof(tc)};
    tc.lpfnWndProc = TooltipWndProc;
    tc.hInstance = g_hInst;
    tc.lpszClassName = kTooltipClass;
    RegisterClassExW(&tc);

    g_tipHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        kTooltipClass, L"", WS_POPUP,
        0, 0, 120, 40, nullptr, nullptr, g_hInst, nullptr);
    if (g_tipHwnd) SetPropW(g_tipHwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(1));

    g_widgetHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kWidgetClass, L"", WS_POPUP,
        0, 0, 120, 48, nullptr, nullptr, g_hInst, nullptr);

    if (g_widgetHwnd) {
        SetPropW(g_widgetHwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(1));
        SetTimer(g_widgetHwnd, kTimerLayoutId, 55, nullptr);
        SetTimer(g_widgetHwnd, kTimerPaintId, g_appliedPaintMs, nullptr);
        UpdateWidgetPositionAndRender(true);
    }
    if (startedEv) SetEvent(static_cast<HANDLE>(startedEv));

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_widgetHwnd = nullptr;
    g_tipHwnd = nullptr;
    g_widgetDib.Destroy();
    g_tipDib.Destroy();
    g_widgetUia.Reset();
    ReleaseD2d();
    UnregisterClassW(kWidgetClass, g_hInst);
    UnregisterClassW(kTooltipClass, g_hInst);
    CoUninitialize();
    return 0;
}

void SyncPollingToBatteryHub() {
    TaskbarWidgetItemsConfig cfg;
    {
        std::lock_guard<std::mutex> lock(g_itemsCfgMtx);
        cfg = g_itemsCfg;
    }
    const bool en = g_widgetEnabled.load();
    const bool sp = g_specsMode.load();
    const FestiveConfig fc = GetFestiveConfigSnapshot();
    const int ms = (cfg.pollRateMode == 0) ? 2000 : (cfg.pollRateMode == 2 ? 500 : 1000);
    const bool needGpu = (en && sp && (cfg.showGpuPct || cfg.showGpuTemp || cfg.showMaxTemp)) || fc.pcWidgetEnabled;
    const bool needTemp = (en && sp && (cfg.showCpuTemp || cfg.showGpuTemp || cfg.showMaxTemp)) || fc.pcWidgetEnabled;
    const bool needBat = (en && (!sp || cfg.showBatteriesInSpecs)) || fc.batWidgetEnabled;
    SetSpecsFastPolling((en && sp) || fc.pcWidgetEnabled);
    SetSpecsPollingConfig(ms, needGpu, needTemp, needBat);
}

} // namespace

void StartTaskbarWidget(HINSTANCE instance, HWND controlHwnd) {
    if (g_thread) return;
    g_hInst = instance;
    g_controlHwnd = controlHwnd;
    g_stopping = false;

    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, WidgetThreadProc, started, 0, &g_threadId);
    if (g_thread && started) WaitForSingleObject(started, 3000);
    if (started) CloseHandle(started);
}

void StopTaskbarWidget() {
    g_stopping = true;
    if (g_widgetHwnd && IsWindow(g_widgetHwnd)) {
        PostMessageW(g_widgetHwnd, WM_CLOSE, 0, 0);
    }
    if (g_thread) {
        WaitForSingleObject(g_thread, 3000);
        CloseHandle(g_thread);
        g_thread = nullptr;
        g_threadId = 0;
    }
}

void SetTaskbarWidgetConfig(bool enabled, bool specsMode, int accentId) {
    g_widgetEnabled.store(enabled);
    g_specsMode.store(specsMode);
    if (accentId >= 0) {
        g_widgetAccent.store(std::clamp(accentId, 0, 7));
    }
    g_cachedLightTick = 0;
    SyncPollingToBatteryHub();
    if (g_widgetHwnd && IsWindow(g_widgetHwnd)) {
        PostMessageW(g_widgetHwnd, WM_APP_WIDGET_CONFIG, 0, 0);
    }
}

void SetTaskbarWidgetItemsConfig(const TaskbarWidgetItemsConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(g_itemsCfgMtx);
        g_itemsCfg = cfg;
    }
    SyncPollingToBatteryHub();
    if (g_widgetHwnd && IsWindow(g_widgetHwnd)) {
        PostMessageW(g_widgetHwnd, WM_APP_WIDGET_CONFIG, 0, 0);
    }
}

bool IsTaskbarWidgetSpecsMode() {
    return g_specsMode.load();
}
