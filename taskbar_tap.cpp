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
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wux = winrt::Windows::UI::Xaml;

// {8C95E32F-AD4B-4E60-B234-9F8E7D6C5B4A}
static constexpr CLSID CLSID_NexusTaskbarTAP = {
    0x8C95E32F, 0xAD4B, 0x4E60, {0xB2, 0x34, 0x9F, 0x8E, 0x7D, 0x6C, 0x5B, 0x4A}
};

#pragma pack(push, 1)
struct TaskbarSharedCfg {
    uint32_t magic;       // 0x4E465442 ('NFTB')
    uint32_t seq;
    int32_t style;        // 0=default..7=theme, 8=docklike, 9=tiles, 10=bubbles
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

enum class CardRole {
    TaskBtn,
    SearchBtn,
    TrayPill,
    BtnHighlight,
};

struct TrackedRect {
    winrt::weak_ref<wux::Shapes::Shape> shape;
    wux::Media::Brush origFill{nullptr};
    wux::Media::Brush origStroke{nullptr};
    double origStrokeThick = 0.0;
    double origOpacity = 1.0;
    wux::Thickness origMargin{};
    double origRadiusX = 0.0;
    double origRadiusY = 0.0;
    bool hasRectRadius = false;
    bool isStroke = false;
    bool modified = false;
};

struct TrackedCard {
    winrt::weak_ref<wux::FrameworkElement> fe;
    CardRole role = CardRole::TaskBtn;
    wux::Media::Brush origBg{nullptr};
    wux::Media::Brush origBorder{nullptr};
    wux::Thickness origBorderThick{};
    wux::CornerRadius origCorner{};
    wux::Thickness origMargin{};
    wux::Thickness origPadding{};
    bool hasOrigBg = false;
    bool hasOrigBorder = false;
    bool hasOrigCorner = false;
    bool hasOrigPadding = false;
    bool modified = false;
};

bool ReadSharedCfg(TaskbarSharedCfg& out) {
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\NexusFlow_TaskbarCfg_v2");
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
            trackedCards_.clear();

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
            _snwprintf_s(mtxName, _TRUNCATE, L"Local\\NexusFlow_TapAlive_v2_%lu", GetCurrentProcessId());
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
        LogTap(L"SetSite_v2 ok hasDisp=%d hrAdv=0x%08X", hasDisp ? 1 : 0, static_cast<unsigned>(hrAdv));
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
        const wchar_t* elName = element.Name ? element.Name : L"";
        const wchar_t* elType = element.Type ? element.Type : L"";

        const bool isFill = (wcscmp(elName, L"BackgroundFill") == 0 ||
                             wcscmp(elName, L"TaskbarBackground") == 0);
        const bool isStroke = (wcscmp(elName, L"BackgroundStroke") == 0);
        const bool isTaskPanel = (wcscmp(elName, L"TaskListButtonPanel") == 0 ||
                                  wcscmp(elName, L"TaskListLabeledButtonPanel") == 0 ||
                                  wcscmp(elName, L"ExperienceToggleButtonRootPanel") == 0 ||
                                  wcscmp(elName, L"AugmentedEntryPointContentGrid") == 0);
        const bool isSearchPanel = (wcscmp(elName, L"SearchBoxContentGrid") == 0);
        const bool isTrayGrid = (wcscmp(elName, L"SystemTrayFrameGrid") == 0);
        const bool isHighlight = (wcscmp(elName, L"BackgroundBorder") == 0 ||
                                  wcscmp(elName, L"BackgroundControl") == 0);
        const bool isRootScan = (wcsstr(elType, L"TaskbarFrame") != nullptr ||
                                 wcsstr(elType, L"SystemTrayFrame") != nullptr ||
                                 wcscmp(elName, L"RootGrid") == 0);

        if (!isFill && !isStroke && !isTaskPanel && !isSearchPanel &&
            !isTrayGrid && !isHighlight && !isRootScan) {
            return S_OK;
        }

        ComPtr<IInspectable> insp;
        if (FAILED(diag_->GetIInspectableFromHandle(element.Handle, &insp)) || !insp) return S_OK;

        try {
            winrt::Windows::Foundation::IInspectable root;
            winrt::copy_from_abi(root, insp.Get());

            if (isFill || isStroke) {
                auto shape = root.try_as<wux::Shapes::Shape>();
                if (shape) {
                    TrackShapeItem(shape, isStroke, elName, elType);
                }
                if (auto dep = root.try_as<wux::DependencyObject>()) {
                    ScanAncestorTree(dep);
                }
            } else if (isTaskPanel || isSearchPanel || isTrayGrid || isHighlight) {
                if (auto fe = root.try_as<wux::FrameworkElement>()) {
                    CardRole role = isSearchPanel ? CardRole::SearchBtn
                                  : isTrayGrid    ? CardRole::TrayPill
                                  : isHighlight   ? CardRole::BtnHighlight
                                                  : CardRole::TaskBtn;
                    TrackCardItem(fe, role, elName, elType);
                }
            } else if (isRootScan) {
                if (auto dep = root.try_as<wux::DependencyObject>()) {
                    ScanSubtree(dep);
                }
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
    static bool TryReadCardProps(const wux::FrameworkElement& fe, TrackedCard& out) {
        out.origMargin = fe.Margin();
        if (auto b = fe.try_as<wux::Controls::Border>()) {
            out.origBg = b.Background();       out.hasOrigBg = true;
            out.origBorder = b.BorderBrush();  out.origBorderThick = b.BorderThickness(); out.hasOrigBorder = true;
            out.origCorner = b.CornerRadius(); out.hasOrigCorner = true;
            out.origPadding = b.Padding();     out.hasOrigPadding = true;
            return true;
        }
        if (auto g = fe.try_as<wux::Controls::Grid>()) {
            out.origBg = g.Background();       out.hasOrigBg = true;
            out.origBorder = g.BorderBrush();  out.origBorderThick = g.BorderThickness(); out.hasOrigBorder = true;
            out.origCorner = g.CornerRadius(); out.hasOrigCorner = true;
            out.origPadding = g.Padding();     out.hasOrigPadding = true;
            return true;
        }
        if (auto sp = fe.try_as<wux::Controls::StackPanel>()) {
            out.origBg = sp.Background();      out.hasOrigBg = true;
            out.origBorder = sp.BorderBrush(); out.origBorderThick = sp.BorderThickness(); out.hasOrigBorder = true;
            out.origCorner = sp.CornerRadius(); out.hasOrigCorner = true;
            out.origPadding = sp.Padding();    out.hasOrigPadding = true;
            return true;
        }
        if (auto c = fe.try_as<wux::Controls::Control>()) {
            out.origBg = c.Background();       out.hasOrigBg = true;
            out.origBorder = c.BorderBrush();  out.origBorderThick = c.BorderThickness(); out.hasOrigBorder = true;
            out.origCorner = c.CornerRadius(); out.hasOrigCorner = true;
            out.origPadding = c.Padding();     out.hasOrigPadding = true;
            return true;
        }
        if (auto p = fe.try_as<wux::Controls::Panel>()) {
            out.origBg = p.Background();       out.hasOrigBg = true;
            return true;
        }
        return false;
    }

    static void ApplyCardVisual(const wux::FrameworkElement& fe,
                                const wux::Media::Brush& bg,
                                const wux::Media::Brush& border,
                                wux::Thickness borderThick,
                                wux::CornerRadius corner,
                                bool setPad,
                                wux::Thickness pad,
                                wux::Thickness margin) {
        fe.Margin(margin);
        if (auto b = fe.try_as<wux::Controls::Border>()) {
            b.Background(bg);
            b.BorderBrush(border);
            b.BorderThickness(borderThick);
            b.CornerRadius(corner);
            if (setPad) b.Padding(pad);
        } else if (auto g = fe.try_as<wux::Controls::Grid>()) {
            g.Background(bg);
            g.BorderBrush(border);
            g.BorderThickness(borderThick);
            g.CornerRadius(corner);
            if (setPad) g.Padding(pad);
        } else if (auto sp = fe.try_as<wux::Controls::StackPanel>()) {
            sp.Background(bg);
            sp.BorderBrush(border);
            sp.BorderThickness(borderThick);
            sp.CornerRadius(corner);
            if (setPad) sp.Padding(pad);
        } else if (auto c = fe.try_as<wux::Controls::Control>()) {
            c.Background(bg);
            c.BorderBrush(border);
            c.BorderThickness(borderThick);
            c.CornerRadius(corner);
            if (setPad) c.Padding(pad);
        } else if (auto p = fe.try_as<wux::Controls::Panel>()) {
            p.Background(bg);
        }
    }

    static void SetCardCornerOnly(const wux::FrameworkElement& fe, wux::CornerRadius corner) {
        if (auto b = fe.try_as<wux::Controls::Border>()) b.CornerRadius(corner);
        else if (auto g = fe.try_as<wux::Controls::Grid>()) g.CornerRadius(corner);
        else if (auto sp = fe.try_as<wux::Controls::StackPanel>()) sp.CornerRadius(corner);
        else if (auto c = fe.try_as<wux::Controls::Control>()) c.CornerRadius(corner);
    }

    static void RestoreCardVisual(const wux::FrameworkElement& fe, const TrackedCard& orig) {
        if (orig.role == CardRole::BtnHighlight) {
            if (orig.hasOrigCorner) SetCardCornerOnly(fe, orig.origCorner);
            return;
        }
        fe.Margin(orig.origMargin);
        if (auto b = fe.try_as<wux::Controls::Border>()) {
            if (orig.hasOrigBg) b.Background(orig.origBg);
            if (orig.hasOrigBorder) { b.BorderBrush(orig.origBorder); b.BorderThickness(orig.origBorderThick); }
            if (orig.hasOrigCorner) b.CornerRadius(orig.origCorner);
            if (orig.hasOrigPadding) b.Padding(orig.origPadding);
        } else if (auto g = fe.try_as<wux::Controls::Grid>()) {
            if (orig.hasOrigBg) g.Background(orig.origBg);
            if (orig.hasOrigBorder) { g.BorderBrush(orig.origBorder); g.BorderThickness(orig.origBorderThick); }
            if (orig.hasOrigCorner) g.CornerRadius(orig.origCorner);
            if (orig.hasOrigPadding) g.Padding(orig.origPadding);
        } else if (auto sp = fe.try_as<wux::Controls::StackPanel>()) {
            if (orig.hasOrigBg) sp.Background(orig.origBg);
            if (orig.hasOrigBorder) { sp.BorderBrush(orig.origBorder); sp.BorderThickness(orig.origBorderThick); }
            if (orig.hasOrigCorner) sp.CornerRadius(orig.origCorner);
            if (orig.hasOrigPadding) sp.Padding(orig.origPadding);
        } else if (auto c = fe.try_as<wux::Controls::Control>()) {
            if (orig.hasOrigBg) c.Background(orig.origBg);
            if (orig.hasOrigBorder) { c.BorderBrush(orig.origBorder); c.BorderThickness(orig.origBorderThick); }
            if (orig.hasOrigCorner) c.CornerRadius(orig.origCorner);
            if (orig.hasOrigPadding) c.Padding(orig.origPadding);
        } else if (auto p = fe.try_as<wux::Controls::Panel>()) {
            if (orig.hasOrigBg) p.Background(orig.origBg);
        }
    }

    void TrackShapeItem(const wux::Shapes::Shape& shape, bool isStroke, const wchar_t* elName, const wchar_t* elType) {
        TrackedRect item;
        item.shape = winrt::make_weak(shape);
        item.origFill = shape.Fill();
        item.origStroke = shape.Stroke();
        item.origStrokeThick = shape.StrokeThickness();
        item.origOpacity = shape.Opacity();
        item.origMargin = shape.Margin();
        if (auto rc = shape.try_as<wux::Shapes::Rectangle>()) {
            item.hasRectRadius = true;
            item.origRadiusX = rc.RadiusX();
            item.origRadiusY = rc.RadiusY();
        }
        item.isStroke = isStroke;
        item.modified = false;

        std::lock_guard<std::mutex> lock(mtx_);
        tracked_.erase(
            std::remove_if(tracked_.begin(), tracked_.end(),
                           [](const TrackedRect& r) { return r.shape.get() == nullptr; }),
            tracked_.end());
        for (const auto& t : tracked_) {
            if (t.shape.get() == shape) return;
        }
        LogTap(L"TrackedShape %s (type=%s)", elName, elType);
        tracked_.push_back(std::move(item));
    }

    void TrackCardItem(const wux::FrameworkElement& fe, CardRole role, const wchar_t* elName, const wchar_t* elType) {
        TrackedCard item;
        if (!TryReadCardProps(fe, item)) return;
        item.fe = winrt::make_weak(fe);
        item.role = role;
        item.modified = false;

        std::lock_guard<std::mutex> lock(mtx_);
        trackedCards_.erase(
            std::remove_if(trackedCards_.begin(), trackedCards_.end(),
                           [](const TrackedCard& c) { return c.fe.get() == nullptr; }),
            trackedCards_.end());
        for (const auto& c : trackedCards_) {
            if (c.fe.get() == fe) return;
        }
        if (role == CardRole::TrayPill || trackedCards_.size() < 20) {
            LogTap(L"TrackedCard role=%d name=%s type=%s w=%.0f h=%.0f",
                   static_cast<int>(role), elName, elType, fe.ActualWidth(), fe.ActualHeight());
        }
        trackedCards_.push_back(std::move(item));
    }

    void ScanSubtree(const wux::DependencyObject& root, int depth = 0) {
        if (!root || depth > 14) return;
        if (auto fe = root.try_as<wux::FrameworkElement>()) {
            auto name = fe.Name();
            if (!name.empty()) {
                const wchar_t* n = name.c_str();
                const bool isTaskPanel = (wcscmp(n, L"TaskListButtonPanel") == 0 ||
                                          wcscmp(n, L"TaskListLabeledButtonPanel") == 0 ||
                                          wcscmp(n, L"ExperienceToggleButtonRootPanel") == 0 ||
                                          wcscmp(n, L"AugmentedEntryPointContentGrid") == 0);
                const bool isSearchPanel = (wcscmp(n, L"SearchBoxContentGrid") == 0);
                const bool isTrayGrid = (wcscmp(n, L"SystemTrayFrameGrid") == 0);
                const bool isHighlight = (wcscmp(n, L"BackgroundBorder") == 0 ||
                                          wcscmp(n, L"BackgroundControl") == 0);
                if (isTaskPanel || isSearchPanel || isTrayGrid || isHighlight) {
                    CardRole role = isSearchPanel ? CardRole::SearchBtn
                                  : isTrayGrid    ? CardRole::TrayPill
                                  : isHighlight   ? CardRole::BtnHighlight
                                                  : CardRole::TaskBtn;
                    auto cls = winrt::get_class_name(fe);
                    TrackCardItem(fe, role, n, cls.c_str());
                }
            }
        }
        const int count = wux::Media::VisualTreeHelper::GetChildrenCount(root);
        for (int i = 0; i < count; ++i) {
            if (auto child = wux::Media::VisualTreeHelper::GetChild(root, i)) {
                ScanSubtree(child, depth + 1);
            }
        }
    }

    void ScanAncestorTree(const wux::DependencyObject& start) {
        if (!start) return;
        wux::DependencyObject cur = start;
        for (int up = 0; up < 8; ++up) {
            auto p = wux::Media::VisualTreeHelper::GetParent(cur);
            if (!p) break;
            cur = p;
        }
        ScanSubtree(cur, 0);
    }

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
            ++rescanTicks_;
            if (effStyle >= 8 && (rescanTicks_ % 15 == 1)) {
                std::vector<TrackedRect> rectsCopy;
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    rectsCopy = tracked_;
                }
                for (const auto& t : rectsCopy) {
                    if (!t.isStroke) {
                        if (auto s = t.shape.get()) {
                            ScanAncestorTree(s);
                        }
                    }
                }
            }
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
        std::vector<TrackedCard> cardsCopy;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            copy = tracked_;
            cardsCopy = trackedCards_;
        }
        const bool wantAccentStroke = ((effFlags & 1) != 0) && !light;
        for (const auto& t : copy) {
            auto shape = t.shape.get();
            if (!shape) continue;
            if (effStyle == 8) {
                if (t.isStroke) {
                    if (shape.Opacity() > 0.01) { drifted = true; return false; }
                } else {
                    auto lg = shape.Fill().try_as<wux::Media::LinearGradientBrush>();
                    if (!lg || shape.Margin().Left < 4.0) { drifted = true; return false; }
                }
            } else if (effStyle == 9 || effStyle == 10) {
                if (t.isStroke) {
                    if (shape.Opacity() > 0.01) { drifted = true; return false; }
                } else {
                    auto sc = shape.Fill().try_as<wux::Media::SolidColorBrush>();
                    if (!sc || shape.Margin().Left > 1.0) { drifted = true; return false; }
                }
            } else if (effStyle == 5 || effStyle == 6 || effStyle == 7) {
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
        if (effStyle == 9 || effStyle == 10) {
            for (const auto& c : cardsCopy) {
                if (auto fe = c.fe.get()) {
                    if (!c.modified) { drifted = true; return false; }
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
        std::vector<TrackedCard> cardsCopy;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            copy = tracked_;
            cardsCopy = trackedCards_;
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

        auto restoreShapeGeometry = [](const wux::Shapes::Shape& sh, const TrackedRect& orig) {
            sh.Margin(orig.origMargin);
            sh.Stroke(orig.origStroke);
            sh.StrokeThickness(orig.origStrokeThick);
            if (orig.hasRectRadius) {
                if (auto rc = sh.try_as<wux::Shapes::Rectangle>()) {
                    rc.RadiusX(orig.origRadiusX);
                    rc.RadiusY(orig.origRadiusY);
                }
            }
        };

        try {
            for (size_t i = 0; i < copy.size(); ++i) {
                auto shape = copy[i].shape.get();
                if (!shape) continue;

                if (style == 0) {
                    if (copy[i].modified) {
                        shape.Fill(copy[i].origFill);
                        shape.Opacity(copy[i].origOpacity);
                        restoreShapeGeometry(shape, copy[i]);
                        copy[i].modified = false;
                    }
                    continue;
                }

                if (style != 8) {
                    restoreShapeGeometry(shape, copy[i]);
                }

                // Style 8: DockLike — floating glossy rounded dock bar inset from screen edges
                if (style == 8) {
                    if (copy[i].isStroke) {
                        shape.Opacity(0.0);
                        copy[i].modified = true;
                        continue;
                    }
                    shape.Margin(wux::Thickness{8.0, 2.0, 8.0, 3.0});
                    if (auto rc = shape.try_as<wux::Shapes::Rectangle>()) {
                        rc.RadiusX(13.0);
                        rc.RadiusY(13.0);
                    }
                    const uint8_t topA = static_cast<uint8_t>((195 + std::lround((opacityPct / 100.0) * 50.0)) * ease);
                    const uint8_t botA = static_cast<uint8_t>((218 + std::lround((opacityPct / 100.0) * 35.0)) * ease);
                    wux::Media::LinearGradientBrush dockGrad;
                    dockGrad.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
                    dockGrad.EndPoint(winrt::Windows::Foundation::Point{0.0f, 1.0f});
                    wux::Media::GradientStop gs0, gs1, gs2;
                    gs0.Offset(0.0);
                    gs0.Color(winrt::Windows::UI::ColorHelper::FromArgb(topA, 32, 34, 40));
                    gs1.Offset(0.35);
                    gs1.Color(winrt::Windows::UI::ColorHelper::FromArgb(botA, 16, 17, 22));
                    gs2.Offset(1.0);
                    gs2.Color(winrt::Windows::UI::ColorHelper::FromArgb(botA, 10, 11, 15));
                    dockGrad.GradientStops().Append(gs0);
                    dockGrad.GradientStops().Append(gs1);
                    dockGrad.GradientStops().Append(gs2);
                    shape.Fill(dockGrad);
                    shape.Stroke(wux::Media::SolidColorBrush(
                        winrt::Windows::UI::ColorHelper::FromArgb(static_cast<uint8_t>(68 * ease), 255, 255, 255)));
                    shape.StrokeThickness(1.0);
                    shape.Opacity(1.0);
                    copy[i].modified = true;
                    continue;
                }

                // Style 9 (Squircle Tiles) & 10 (Circular Bubbles): crystal-clear bar behind floating pills
                if (style == 9 || style == 10) {
                    if (copy[i].isStroke) {
                        shape.Opacity(0.0);
                    } else {
                        shape.Fill(wux::Media::SolidColorBrush(
                            winrt::Windows::UI::ColorHelper::FromArgb(2, 12, 12, 16)));
                        shape.Opacity(1.0);
                    }
                    copy[i].modified = true;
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

            // Apply or restore per-item tiles / circular bubbles / tray pills
            const uint8_t cardAlpha = static_cast<uint8_t>(std::clamp(198 + std::lround((opacityPct / 100.0) * 52.0), 170L, 248L) * ease);
            const uint8_t cardR = (style == 9) ? 32 : 28;
            const uint8_t cardG = (style == 9) ? 30 : 30;
            const uint8_t cardB = (style == 9) ? 38 : 37;
            wux::Media::SolidColorBrush cardBg(
                winrt::Windows::UI::ColorHelper::FromArgb(cardAlpha, cardR, cardG, cardB));
            wux::Media::SolidColorBrush cardRim(
                winrt::Windows::UI::ColorHelper::FromArgb(static_cast<uint8_t>(52 * ease), 255, 255, 255));
            wux::Thickness border1{1.0, 1.0, 1.0, 1.0};

            for (size_t i = 0; i < cardsCopy.size(); ++i) {
                auto fe = cardsCopy[i].fe.get();
                if (!fe) continue;

                if (style == 9 || style == 10) {
                    const double rad = (style == 9)
                        ? 10.0
                        : (cardsCopy[i].role == CardRole::TaskBtn ? 21.0 : 19.0);
                    wux::CornerRadius cr{rad, rad, rad, rad};
                    if (cardsCopy[i].role == CardRole::BtnHighlight) {
                        SetCardCornerOnly(fe, cr);
                    } else if (cardsCopy[i].role == CardRole::TrayPill) {
                        ApplyCardVisual(fe, cardBg, cardRim, border1, cr,
                                        true, wux::Thickness{8.0, 1.0, 8.0, 1.0},
                                        wux::Thickness{2.0, 4.0, 4.0, 4.0});
                    } else {
                        ApplyCardVisual(fe, cardBg, cardRim, border1, cr,
                                        false, wux::Thickness{},
                                        wux::Thickness{2.0, 3.0, 2.0, 3.0});
                    }
                    cardsCopy[i].modified = true;
                } else if (style == 8 && cardsCopy[i].role == CardRole::BtnHighlight) {
                    SetCardCornerOnly(fe, wux::CornerRadius{8.0, 8.0, 8.0, 8.0});
                    cardsCopy[i].modified = true;
                } else {
                    if (cardsCopy[i].modified) {
                        RestoreCardVisual(fe, cardsCopy[i]);
                        cardsCopy[i].modified = false;
                    }
                }
            }

            std::lock_guard<std::mutex> lock(mtx_);
            for (size_t i = 0; i < tracked_.size() && i < copy.size(); ++i) {
                tracked_[i].modified = copy[i].modified;
            }
            for (size_t i = 0; i < trackedCards_.size() && i < cardsCopy.size(); ++i) {
                trackedCards_[i].modified = cardsCopy[i].modified;
            }
            LogTap(L"ApplyStyle ok style=%d op=%d shapes=%zu cards=%zu",
                   style, opacityPct, copy.size(), cardsCopy.size());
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
    int rescanTicks_ = 0;
    std::vector<TrackedRect> tracked_;
    std::vector<TrackedCard> trackedCards_;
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
