#include <windows.h>
#include <ocidl.h>
#include <xamlOM.h>
#include <wrl/client.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wux = winrt::Windows::UI::Xaml;

// {9D06F43A-BE5C-4F71-C345-AF9F8E7D6C5B}
static constexpr CLSID CLSID_NexusTaskbarTAP = {
    0x9D06F43A, 0xBE5C, 0x4F71, {0xC3, 0x45, 0xAF, 0x9F, 0x8E, 0x7D, 0x6C, 0x5B}
};

#pragma pack(push, 1)
struct TaskbarSharedCfg {
    uint32_t magic;       // 0x4E465442 ('NFTB')
    uint32_t seq;
    int32_t style;        // 0=default, 1=clear, 2=blur, 3=acrylic, 4=opaque, 5=newyear, 6=nothing, 7=theme
    int32_t opacity;      // 0..100
    int32_t maximized;    // 1 if effective should revert to default
    int32_t lightTheme;   // 1 if light taskbar
    uint32_t extMagic;    // 0x56324E46 ('FN2V')
    uint32_t themeBgRgb;  // 0x00RRGGBB
    uint32_t themeAccRgb; // 0x00RRGGBB
    int32_t themeFlags;   // bit0=hasCustomTheme, bit1=isDarkTheme
};
#pragma pack(pop)

namespace {

std::atomic<LONG> g_dllRefs{0};

void LogTap(const wchar_t* fmt, ...) {
    wchar_t appData[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring path = std::wstring(appData) + L"\\NexusFlow\\taskbar_tap.log";
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 8192) {
        CloseHandle(f);
        f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
    }
    wchar_t wbuf[512]{};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(wbuf, _TRUNCATE, fmt, args);
    va_end(args);
    char u8[1024]{};
    int nb = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, u8, sizeof(u8) - 2, nullptr, nullptr);
    if (nb > 1) {
        u8[nb - 1] = '\n';
        DWORD written = 0;
        WriteFile(f, u8, static_cast<DWORD>(nb), &written, nullptr);
    }
    CloseHandle(f);
}

struct TrackedRect {
    winrt::weak_ref<wux::Shapes::Shape> shape;
    wux::Media::Brush origFill{nullptr};
    double origOpacity = 1.0;
    bool isStroke = false;
    bool modified = false;
};

bool ReadSharedCfg(TaskbarSharedCfg& out) {
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\NexusFlow_TaskbarCfg_v3");
    if (!map) return false;
    const volatile auto* p = reinterpret_cast<const volatile TaskbarSharedCfg*>(
        MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(TaskbarSharedCfg)));
    bool ok = false;
    if (p) {
        for (int attempt = 0; attempt < 8; ++attempt) {
            uint32_t s1 = p->seq;
            MemoryBarrier();
            if (s1 & 1u) {
                YieldProcessor();
                continue;
            }
            TaskbarSharedCfg tmp{};
            std::memcpy(&tmp, const_cast<const TaskbarSharedCfg*>(reinterpret_cast<const volatile TaskbarSharedCfg*>(p)),
                        sizeof(tmp));
            MemoryBarrier();
            uint32_t s2 = p->seq;
            if (s1 == s2) {
                out = tmp;
                ok = (out.magic == 0x4E465442u);
                if (ok && out.extMagic != 0x56324E46u) {
                    out.themeBgRgb = 0x181818u;
                    out.themeAccRgb = 0xD71921u;
                    out.themeFlags = 0;
                }
                break;
            }
        }
        UnmapViewOfFile(const_cast<const TaskbarSharedCfg*>(reinterpret_cast<const volatile TaskbarSharedCfg*>(p)));
    }
    CloseHandle(map);
    return ok;
}

bool IsNexusHostAlive() {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\NexusFlow_SingleInstance");
    if (!m) return false;
    CloseHandle(m);
    return true;
}

class NexusTaskbarTAP final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    NexusTaskbarTAP() { g_dllRefs.fetch_add(1); }
    ~NexusTaskbarTAP() {
        if (aliveMutex_) { CloseHandle(aliveMutex_); aliveMutex_ = nullptr; }
        g_dllRefs.fetch_sub(1);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IObjectWithSite)) {
            *ppv = static_cast<IObjectWithSite*>(this);
        } else if (riid == __uuidof(IVisualTreeServiceCallback) || riid == __uuidof(IVisualTreeServiceCallback2)) {
            *ppv = static_cast<IVisualTreeServiceCallback2*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return refCount_.fetch_add(1) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = refCount_.fetch_sub(1) - 1;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        ComPtr<IVisualTreeService3> oldVts;
        ComPtr<IVisualTreeService3> newVts;
        ComPtr<IXamlDiagnostics> newDiag;
        wux::DispatcherTimer oldTimer{nullptr};
        winrt::Windows::UI::Core::CoreDispatcher oldDisp{nullptr};
        HRESULT hrRes = S_OK;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            oldTimer = timer_;
            oldDisp = disp_;
            timer_ = nullptr;
            disp_ = nullptr;
            oldVts = vts_;
            vts_.Reset();
            diag_.Reset();
            site_.Reset();
            tracked_.clear();

            if (pUnkSite) {
                site_ = pUnkSite;
                site_.As(&diag_);
                if (FAILED(site_.As(&vts_)) || !vts_) {
                    site_.Reset();
                    diag_.Reset();
                    LogTap(L"SetSite: missing IVisualTreeService3");
                    hrRes = E_FAIL;
                } else {
                    newVts = vts_;
                    newDiag = diag_;
                }
            }
        }

        if (oldTimer) {
            if (oldDisp) {
                try {
                    oldDisp.RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                                     [oldTimer]() { try { oldTimer.Stop(); } catch (...) {} });
                } catch (...) {}
            } else {
                try { oldTimer.Stop(); } catch (...) {}
            }
        }
        if (oldVts) {
            oldVts->UnadviseVisualTreeChange(this);
        }
        if (FAILED(hrRes)) {
            return hrRes;
        }
        if (!newVts) {
            if (aliveMutex_) { CloseHandle(aliveMutex_); aliveMutex_ = nullptr; }
            return S_OK;
        }
        if (!aliveMutex_) {
            wchar_t mtxName[64]{};
            _snwprintf_s(mtxName, _TRUNCATE, L"Local\\NexusFlow_TapAlive_v3_%lu", GetCurrentProcessId());
            aliveMutex_ = CreateMutexW(nullptr, FALSE, mtxName);
        }

        // Advise + start DispatcherTimer directly on the XAML UI thread (outside mtx_)
        bool hasDisp = false;
        ComPtr<IInspectable> dispInsp;
        if (newDiag && SUCCEEDED(newDiag->GetDispatcher(&dispInsp)) && dispInsp) {
            try {
                winrt::Windows::Foundation::IInspectable dispRoot;
                winrt::copy_from_abi(dispRoot, dispInsp.Get());
                auto disp = dispRoot.try_as<winrt::Windows::UI::Core::CoreDispatcher>();
                if (disp) {
                    hasDisp = true;
                    {
                        std::lock_guard<std::mutex> lock(mtx_);
                        disp_ = disp;
                    }
                    ComPtr<NexusTaskbarTAP> self(this);
                    disp.RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [self]() {
                        self->InitOnUiThread();
                    });
                }
            } catch (...) {}
        }
        HRESULT hrAdv = newVts->AdviseVisualTreeChange(this);
        LogTap(L"SetSite ok hasDisp=%d hrAdv=0x%08X", hasDisp ? 1 : 0, static_cast<unsigned>(hrAdv));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!site_) return E_FAIL;
        return site_->QueryInterface(riid, ppv);
    }

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation relation, VisualElement element, VisualMutationType mutationType) override {
        if (mutationType != Add || !diag_) return S_OK;
        if (!element.Name) return S_OK;

        const bool isFill = (wcscmp(element.Name, L"BackgroundFill") == 0 ||
                             wcscmp(element.Name, L"TaskbarBackground") == 0);
        const bool isStroke = (wcscmp(element.Name, L"BackgroundStroke") == 0);
        if (!isFill && !isStroke) return S_OK;

        ComPtr<IInspectable> insp;
        if (FAILED(diag_->GetIInspectableFromHandle(element.Handle, &insp)) || !insp) return S_OK;

        try {
            winrt::Windows::Foundation::IInspectable root;
            winrt::copy_from_abi(root, insp.Get());
            auto shape = root.try_as<wux::Shapes::Shape>();
            if (!shape) {
                LogTap(L"OnVisualTreeChange: %s is NOT Shape (type=%s)",
                       element.Name, element.Type ? element.Type : L"?");
                return S_OK;
            }
            LogTap(L"OnVisualTreeChange: tracked %s (type=%s)",
                   element.Name, element.Type ? element.Type : L"?");

            TrackedRect item;
            item.shape = winrt::make_weak(shape);
            item.origFill = shape.Fill();
            item.origOpacity = shape.Opacity();
            item.isStroke = isStroke;
            item.modified = false;

            {
                std::lock_guard<std::mutex> lock(mtx_);
                // Avoid duplicate weak refs
                tracked_.erase(
                    std::remove_if(tracked_.begin(), tracked_.end(),
                                   [](const TrackedRect& r) { return r.shape.get() == nullptr; }),
                    tracked_.end());
                bool exists = false;
                for (const auto& t : tracked_) {
                    if (t.shape.get() == shape) { exists = true; break; }
                }
                if (!exists) tracked_.push_back(std::move(item));
            }
            ApplyCurrentConfigLockedSafe();
        } catch (...) {}
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle, VisualElementState, LPCWSTR) override {
        return S_OK;
    }

private:
    void InitOnUiThread() {
        try {
            lastSeq_ = 0xFFFFFFFFu;
            lastEffStyle_ = -1;
            wux::DispatcherTimer dt;
            dt.Interval(std::chrono::milliseconds(120));
            ComPtr<NexusTaskbarTAP> self(this);
            dt.Tick([self](auto const&, auto const&) {
                self->OnTick();
            });
            dt.Start();
            std::lock_guard<std::mutex> lock(mtx_);
            timer_ = dt;
        } catch (winrt::hresult_error const& e) {
            LogTap(L"InitOnUiThread hresult=0x%08X %s",
                   static_cast<unsigned>(e.code().value), e.message().c_str());
        } catch (...) {}
    }

    void SetTimerFast(bool fast) {
        if (fast == timerFast_) return;
        wux::DispatcherTimer dt{nullptr};
        {
            std::lock_guard<std::mutex> lock(mtx_);
            dt = timer_;
        }
        if (!dt) return;
        timerFast_ = fast;
        try {
            dt.Interval(std::chrono::milliseconds(fast ? 20 : 120));
        } catch (...) {}
    }

    void OnTick() {
        try {
            TaskbarSharedCfg cfg{};
            const bool hasCfg = ReadSharedCfg(cfg) && IsNexusHostAlive();
            int effStyle = 0;
            int effOpacity = 35;
            int effLight = 0;
            uint32_t effBg = 0x181818u;
            uint32_t effAcc = 0xD71921u;
            int effFlags = 0;
            uint32_t seq = 0;
            if (hasCfg) {
                seq = cfg.seq;
                effStyle = (cfg.maximized != 0) ? 0 : cfg.style;
                effOpacity = std::clamp<int>(cfg.opacity, 0, 100);
                effLight = cfg.lightTheme;
                effBg = cfg.themeBgRgb;
                effAcc = cfg.themeAccRgb;
                effFlags = cfg.themeFlags;
            }
            bool drifted = false;
            if (effStyle != 0) {
                NeedsForce(effStyle, effFlags, effLight != 0, drifted);
            }
            const bool cfgChanged = (seq != lastSeq_ || effStyle != lastEffStyle_ ||
                                     effOpacity != lastEffOpacity_ || effLight != lastEffLight_ ||
                                     effBg != lastEffBg_ || effAcc != lastEffAcc_ || effFlags != lastEffFlags_);
            if (cfgChanged) {
                if (effStyle != lastEffStyle_ || lastSeq_ == 0xFFFFFFFFu) {
                    animFactor_ = 0.0;
                    animating_ = true;
                } else {
                    animFactor_ = 1.0;
                    animating_ = false;
                }
            }
            if (cfgChanged || drifted || animating_) {
                if (animating_) {
                    animFactor_ = std::min(1.0, animFactor_ + 0.18);
                } else {
                    animFactor_ = 1.0;
                }
                if (ApplyStyle(effStyle, effOpacity, effLight != 0, effBg, effAcc, effFlags, animFactor_)) {
                    lastSeq_ = seq;
                    lastEffStyle_ = effStyle;
                    lastEffOpacity_ = effOpacity;
                    lastEffLight_ = effLight;
                    lastEffBg_ = effBg;
                    lastEffAcc_ = effAcc;
                    lastEffFlags_ = effFlags;
                }
                if (animating_ && animFactor_ >= 0.999) {
                    animating_ = false;
                }
            }
            SetTimerFast(animating_);
        } catch (...) {}
    }

    bool NeedsForce(int effStyle, int effFlags, bool light, bool& drifted) {
        drifted = false;
        std::vector<TrackedRect> copy;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            copy = tracked_;
        }
        const bool wantAccentStroke = ((effFlags & 1) != 0) && !light;
        for (const auto& t : copy) {
            auto shape = t.shape.get();
            if (!shape) continue;
            if (effStyle == 5 || effStyle == 6 || effStyle == 7) {
                if (t.isStroke) {
                    if (shape.Opacity() < 0.65) { drifted = true; return false; }
                } else if (effStyle == 5) {
                    auto lg = shape.Fill().try_as<wux::Media::LinearGradientBrush>();
                    if (!lg) { drifted = true; return false; }
                } else {
                    auto ac = shape.Fill().try_as<wux::Media::AcrylicBrush>();
                    if (!ac) { drifted = true; return false; }
                }
            } else if (effStyle == 2 || effStyle == 3) {
                if (t.isStroke) {
                    if (wantAccentStroke ? (shape.Opacity() < 0.40) : (shape.Opacity() > 0.01)) {
                        drifted = true;
                        return false;
                    }
                } else {
                    auto ac = shape.Fill().try_as<wux::Media::AcrylicBrush>();
                    if (!ac) { drifted = true; return false; }
                }
            } else {
                if (t.isStroke) {
                    if (wantAccentStroke ? (shape.Opacity() < 0.40) : (shape.Opacity() > 0.01)) {
                        drifted = true;
                        return false;
                    }
                } else {
                    auto sc = shape.Fill().try_as<wux::Media::SolidColorBrush>();
                    if (!sc) { drifted = true; return false; }
                }
            }
        }
        return true;
    }

    void ApplyCurrentConfigLockedSafe() {
        TaskbarSharedCfg cfg{};
        const bool hasCfg = ReadSharedCfg(cfg) && IsNexusHostAlive();
        int effStyle = hasCfg ? ((cfg.maximized != 0) ? 0 : cfg.style) : 0;
        int effOpacity = hasCfg ? std::clamp<int>(cfg.opacity, 0, 100) : 35;
        bool light = hasCfg ? (cfg.lightTheme != 0) : false;
        uint32_t bg = hasCfg ? cfg.themeBgRgb : 0x181818u;
        uint32_t acc = hasCfg ? cfg.themeAccRgb : 0xD71921u;
        int fl = hasCfg ? cfg.themeFlags : 0;
        if (ApplyStyle(effStyle, effOpacity, light, bg, acc, fl, 1.0)) {
            lastSeq_ = cfg.seq;
            lastEffStyle_ = effStyle;
            lastEffOpacity_ = effOpacity;
            lastEffLight_ = light ? 1 : 0;
            lastEffBg_ = bg;
            lastEffAcc_ = acc;
            lastEffFlags_ = fl;
        }
    }

    bool ApplyStyle(int style, int opacityPct, bool light, uint32_t themeBgRgb, uint32_t themeAccRgb, int themeFlags, double easeT) {
        std::vector<TrackedRect> copy;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            copy = tracked_;
        }
        const bool hasCustomTheme = (themeFlags & 1) != 0;
        const bool themeDark = (themeFlags & 2) != 0;
        const uint8_t tR = static_cast<uint8_t>((themeBgRgb >> 16) & 0xFF);
        const uint8_t tG = static_cast<uint8_t>((themeBgRgb >> 8) & 0xFF);
        const uint8_t tB = static_cast<uint8_t>(themeBgRgb & 0xFF);
        const uint8_t aR = static_cast<uint8_t>((themeAccRgb >> 16) & 0xFF);
        const uint8_t aG = static_cast<uint8_t>((themeAccRgb >> 8) & 0xFF);
        const uint8_t aB = static_cast<uint8_t>(themeAccRgb & 0xFF);

        const uint8_t r = (hasCustomTheme && style != 0) ? tR : (light ? 245 : 18);
        const uint8_t g = (hasCustomTheme && style != 0) ? tG : (light ? 247 : 20);
        const uint8_t b = (hasCustomTheme && style != 0) ? tB : (light ? 250 : 25);
        const double ease = std::clamp(easeT, 0.12, 1.0);

        try {
            for (size_t i = 0; i < copy.size(); ++i) {
                auto shape = copy[i].shape.get();
                if (!shape) continue;

                if (style == 0) {
                    if (copy[i].modified) {
                        shape.Fill(copy[i].origFill);
                        shape.Opacity(copy[i].origOpacity);
                        copy[i].modified = false;
                    }
                    continue;
                }

                if (style == 5) {
                    if (copy[i].isStroke) {
                        shape.Fill(wux::Media::SolidColorBrush(
                            winrt::Windows::UI::ColorHelper::FromArgb(220, 248, 202, 82)));
                        shape.Opacity(0.88 * ease);
                        copy[i].modified = true;
                        continue;
                    }
                    wux::Media::LinearGradientBrush lg;
                    lg.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.5f});
                    lg.EndPoint(winrt::Windows::Foundation::Point{1.0f, 0.5f});
                    const uint8_t a = static_cast<uint8_t>((42 + std::lround((opacityPct / 100.0f) * 65.0f)) * ease);
                    wux::Media::GradientStop s0, s1, s2;
                    s0.Offset(0.0);
                    s0.Color(light ? winrt::Windows::UI::ColorHelper::FromArgb(a, 198, 232, 236)
                                   : winrt::Windows::UI::ColorHelper::FromArgb(a, 12, 42, 40));
                    s1.Offset(0.5);
                    s1.Color(light ? winrt::Windows::UI::ColorHelper::FromArgb(a, 212, 224, 245)
                                   : winrt::Windows::UI::ColorHelper::FromArgb(a, 13, 29, 54));
                    s2.Offset(1.0);
                    s2.Color(light ? winrt::Windows::UI::ColorHelper::FromArgb(a, 245, 230, 198)
                                   : winrt::Windows::UI::ColorHelper::FromArgb(a, 20, 48, 38));
                    lg.GradientStops().Append(s0);
                    lg.GradientStops().Append(s1);
                    lg.GradientStops().Append(s2);
                    shape.Fill(lg);
                    shape.Opacity(1.0);
                    copy[i].modified = true;
                    continue;
                }

                if (style == 6 || style == 7) {
                    const bool isNothing = (style == 6) || (hasCustomTheme && themeAccRgb == 0xD71921u);
                    const uint8_t br = isNothing ? 10 : tR;
                    const uint8_t bg = isNothing ? 10 : tG;
                    const uint8_t bb = isNothing ? 13 : tB;
                    const uint8_t sr = isNothing ? 215 : aR;
                    const uint8_t sg = isNothing ? 25  : aG;
                    const uint8_t sb = isNothing ? 33  : aB;
                    if (copy[i].isStroke) {
                        shape.Fill(wux::Media::SolidColorBrush(
                            winrt::Windows::UI::ColorHelper::FromArgb(230, sr, sg, sb)));
                        shape.Opacity((isNothing ? 0.88 : 0.78) * ease);
                        copy[i].modified = true;
                        continue;
                    }
                    wux::Media::AcrylicBrush ac;
                    ac.BackgroundSource(wux::Media::AcrylicBackgroundSource::HostBackdrop);
                    ac.TintColor(winrt::Windows::UI::ColorHelper::FromArgb(255, br, bg, bb));
                    ac.FallbackColor(winrt::Windows::UI::ColorHelper::FromArgb(235, br, bg, bb));
                    const double baseOp = (style == 6)
                        ? std::clamp(0.45 + (opacityPct / 100.0) * 0.47, 0.35, 0.92)
                        : std::clamp(0.24 + (opacityPct / 100.0) * 0.64, 0.22, 0.90);
                    ac.TintOpacity(baseOp * ease);
                    shape.Fill(ac);
                    shape.Opacity(1.0);
                    copy[i].modified = true;
                    continue;
                }

                if (copy[i].isStroke) {
                    if (hasCustomTheme && !light) {
                        shape.Fill(wux::Media::SolidColorBrush(
                            winrt::Windows::UI::ColorHelper::FromArgb(200, aR, aG, aB)));
                        shape.Opacity(0.55 * ease);
                    } else {
                        shape.Opacity(0.0);
                    }
                    copy[i].modified = true;
                    continue;
                }

                // Native Win11 XAML brushes keep Shell_TrayWnd auto-hide animation silky smooth (no DWM WCA acrylic stall).
                if (style == 2 || style == 3) {
                    wux::Media::AcrylicBrush ac;
                    ac.BackgroundSource(wux::Media::AcrylicBackgroundSource::HostBackdrop);
                    const bool useCustom = hasCustomTheme && !(light && themeDark);
                    const uint8_t cr = useCustom ? tR : (light ? 245 : 22);
                    const uint8_t cg = useCustom ? tG : (light ? 247 : 24);
                    const uint8_t cb = useCustom ? tB : (light ? 250 : 30);
                    ac.TintColor(winrt::Windows::UI::ColorHelper::FromArgb(255, cr, cg, cb));
                    ac.FallbackColor(winrt::Windows::UI::ColorHelper::FromArgb(220, cr, cg, cb));
                    const double tintOp = (style == 2)
                        ? std::clamp((opacityPct / 100.0) * 0.45, 0.08, 0.55)
                        : std::clamp(0.18 + (opacityPct / 100.0) * 0.65, 0.18, 0.85);
                    ac.TintOpacity(tintOp * ease);
                    shape.Fill(ac);
                    shape.Opacity(1.0);
                } else if (style == 4) {
                    const uint8_t alpha = static_cast<uint8_t>((175 + std::lround((opacityPct / 100.0) * 80.0)) * ease);
                    shape.Fill(wux::Media::SolidColorBrush(
                        winrt::Windows::UI::ColorHelper::FromArgb(alpha, r, g, b)));
                    shape.Opacity(1.0);
                } else {
                    // Minimum alpha 2 keeps Shell_TrayWnd XAML hit-testable even at 0% opacity
                    const uint8_t alpha = std::max<uint8_t>(
                        2, static_cast<uint8_t>(std::lround((opacityPct / 100.0) * 95.0) * ease));
                    shape.Fill(wux::Media::SolidColorBrush(
                        winrt::Windows::UI::ColorHelper::FromArgb(alpha, r, g, b)));
                    shape.Opacity(1.0);
                }
                copy[i].modified = true;
            }

            std::lock_guard<std::mutex> lock(mtx_);
            for (size_t i = 0; i < tracked_.size() && i < copy.size(); ++i) {
                tracked_[i].modified = copy[i].modified;
            }
            LogTap(L"ApplyStyle ok style=%d op=%d count=%zu", style, opacityPct, copy.size());
            return true;
        } catch (winrt::hresult_error const& e) {
            LogTap(L"ApplyStyle err=0x%08X %s",
                   static_cast<unsigned>(e.code().value), e.message().c_str());
            return false;
        } catch (...) {
            return false;
        }
    }

    std::atomic<ULONG> refCount_{1};
    HANDLE aliveMutex_ = nullptr;
    std::mutex mtx_;
    ComPtr<IUnknown> site_;
    ComPtr<IXamlDiagnostics> diag_;
    ComPtr<IVisualTreeService3> vts_;
    wux::DispatcherTimer timer_{nullptr};
    winrt::Windows::UI::Core::CoreDispatcher disp_{nullptr};
    bool timerFast_ = false;
    bool animating_ = false;
    double animFactor_ = 1.0;
    std::vector<TrackedRect> tracked_;
    uint32_t lastSeq_ = 0xFFFFFFFFu;
    int lastEffStyle_ = -1;
    int lastEffOpacity_ = -1;
    int lastEffLight_ = -1;
    uint32_t lastEffBg_ = 0;
    uint32_t lastEffAcc_ = 0;
    int lastEffFlags_ = -1;
};

class TapFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pOuter, REFIID riid, void** ppv) override {
        if (pOuter) return CLASS_E_NOAGGREGATION;
        auto* obj = new (std::nothrow) NexusTaskbarTAP();
        if (!obj) return E_OUTOFMEMORY;
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_dllRefs.fetch_add(1);
        else g_dllRefs.fetch_sub(1);
        return S_OK;
    }
};

TapFactory g_factory;

} // namespace

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (rclsid == CLSID_NexusTaskbarTAP) {
        return g_factory.QueryInterface(riid, ppv);
    }
    if (ppv) *ppv = nullptr;
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow() {
    return (g_dllRefs.load() == 0) ? S_OK : S_FALSE;
}
