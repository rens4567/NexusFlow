#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <initguid.h>

#include <d2d1_3.h>
#include <d2d1effects_2.h>
#include <d3d11_4.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_6.h>
#include <inspectable.h>
#include <propsys.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <windows.graphics.capture.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app_support.h"
#include "NexusUI.h"
#include "audio_manager.h"
#include "battery_hub.h"
#include "festive_fx.h"
#include "resource.h"
#include "settings_ui.h"
#include "taskbar_volume.h"
#include "dynamic_island.h"
#include "festive_fx.h"
#include "phone_bridge.h"
#include "taskbar_widget.h"
#include "weather_service.h"
#include <mmsystem.h>
#include <psapi.h>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;
using winrt::com_ptr;

// Globals shared with settings_ui.cpp (must not be in anonymous namespace).
std::atomic<int> g_theme{1}; // 1=Windows, 2=AMOLED, 3=Glass, 4=Midnight, 5=Aurora.
std::atomic<int> g_switchSoundVolume{100};
std::atomic<bool> g_openAboutOnStart{false};
HWND g_overlayWnd = nullptr;

namespace {

// The llvm-mingw SDK doesn't ship windows.graphics.directx.direct3d11.interop.h,
// so the interop pieces needed here are declared manually.
struct IDirect3DDxgiInterfaceAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** p) = 0;
};
constexpr GUID kIID_IDirect3DDxgiInterfaceAccess = {
    0xa9b3d012,
    0x3df2,
    0x4ee3,
    {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
constexpr GUID kIID_IGraphicsCaptureItemInterop = {
    0x3628e81b,
    0x3cac,
    0x4c60,
    {0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56}};
constexpr GUID kCLSID_DesktopWallpaper = {
    0xc2cf3110,
    0x460e,
    0x4fc1,
    {0xb9, 0xd0, 0x8a, 0x1c, 0x0c, 0x9c, 0xc4, 0xbd}};
constexpr GUID kCLSID_VirtualDesktopManager = {
    0xaa509086,
    0x5ca9,
    0x4c25,
    {0x8f, 0x95, 0x58, 0x9d, 0x3c, 0x07, 0xb4, 0x8a}};
// Used to find the icons of packaged (UWP) apps.
constexpr GUID kFOLDERID_AppsFolder = {
    0x1e87508d,
    0x89c2,
    0x42f0,
    {0x8a, 0x7e, 0x64, 0x5a, 0x0f, 0x50, 0xca, 0x58}};
constexpr PROPERTYKEY kPKEY_AppUserModel_ID = {
    {0x9f4c2855,
     0x9f79,
     0x4b39,
     {0xa8, 0xd0, 0xe1, 0xd4, 0x2d, 0xe1, 0xd5, 0xf3}},
    5};
constexpr PROPERTYKEY kPKEY_FileDescription = {
    {0x0cef7d53,
     0xfa64,
     0x11d1,
     {0xa2, 0x03, 0x00, 0x00, 0xf8, 0x1f, 0xed, 0xee}},
    3};

using CreateDirect3D11DeviceFromDXGIDevice_t = HRESULT(WINAPI*)(IDXGIDevice*,
                                                                ::IInspectable**);

// Effect property values missing from the llvm-mingw d2d1effects.h, as
// documented in the Windows SDK.
constexpr UINT32 kTransform3DPropInterpolationMode = 0;
constexpr UINT32 kTransform3DPropBorderMode = 1;
constexpr UINT32 kTransform3DPropTransformMatrix = 2;
constexpr UINT32 kTransform3DInterpolationAnisotropic = 4;
constexpr UINT32 kShadowOptimizationSpeed = 0;
constexpr UINT32 kGaussianBlurOptimizationQuality = 2;

// Messages posted from the hook thread to the overlay window.
constexpr UINT WM_APP_START = WM_APP + 1;   // wParam: kStart* flags
constexpr UINT WM_APP_STEP = WM_APP + 2;    // wParam: signed step
constexpr UINT WM_APP_WHEEL = WM_APP + 3;   // wParam: signed wheel delta
constexpr UINT WM_APP_THEME = WM_APP + 30;
constexpr UINT WM_APP_FONT = WM_APP + 31;
constexpr UINT WM_APP_COMMIT = WM_APP + 4;  // switch to the front window
constexpr UINT WM_APP_CANCEL = WM_APP + 5;  // go back without switching
constexpr UINT WM_APP_SETTINGS = WM_APP + 6;
constexpr UINT WM_APP_REFRESH_ICONS = WM_APP + 7;  // Posted to itself.
constexpr UINT WM_APP_MOVE_DEVICE = WM_APP + 8;    // Posted to itself.
// Shows the windows of every monitor, or of the switcher's one again (see
// OnToggleMonitors).
constexpr UINT WM_APP_TOGGLE_MONITORS = WM_APP + 9;
// A mouse button was pressed during a session that stays open. wParam,
// lParam: where, in screen coordinates.
constexpr UINT WM_APP_MOUSE_DOWN = WM_APP + 10;

constexpr WPARAM kStartBackwards = 1;
// Started from explorer's own Alt+Tab hotkey: the keyboard hook didn't see
// the keys, usually because an elevated window has the focus.
constexpr WPARAM kStartFromHotkey = 2;
// The hotkey message also carries the shortcut (see Shortcut), above the
// flags.
constexpr int kStartShortcutShift = 8;

// The explorer thread that receives the Alt+Tab hotkey, found by its name.
// Until it's found, it's looked for again, less and less often (see
// ExplorerThreadProc).
constexpr PCWSTR kAltTabThreadName = L"Immersive Shell";
constexpr DWORD kFindAltTabThreadIntervalMs = 2000;
constexpr DWORD kFindAltTabThreadMaxIntervalMs = 60000;
// How often explorer checks whether the taskbar has been created yet.
constexpr DWORD kWaitForTaskbarIntervalMs = 1000;

// Thread messages handled by the hook thread.
// wParam: 1 when the session came as a hotkey (see OnHotkey).
constexpr UINT WM_HOOK_ENGAGE = WM_APP + 20;
constexpr UINT WM_HOOK_DISENGAGE = WM_APP + 21;
// Installs or removes the keyboard hook, following g_takeOver.
constexpr UINT WM_HOOK_UPDATE = WM_APP + 22;
// Installs the keyboard hook anew (see OnHotkey).
constexpr UINT WM_HOOK_REINSTALL = WM_APP + 23;
// Sends the dummy key (see KeyboardProc).
constexpr UINT WM_HOOK_MASK_MODIFIERS = WM_APP + 24;

// Marks input injected by this mod, so the hooks can ignore it.
constexpr ULONG_PTR kInjectedInputTag = 0x46334453;
// Unassigned virtual key, used to stop Alt from activating menu bars.
constexpr WORD kDummyVk = 0xE8;
// The key left of 1 (under Esc), whatever the keyboard layout: the default
// key that shows the windows of every monitor (see allMonitorsKey).
constexpr DWORD kLeftOf1ScanCode = 0x29;

// Closing a window from the switcher: it shrinks and fades out, and the
// others slide to their new places.
constexpr double kCloseAnimationSeconds = 0.22;
constexpr double kSlideAnimationSeconds = 0.32;
// Smaller close buttons (on far-away cards) aren't shown.
constexpr float kMinCloseButtonRadius = 4;
// The size of the large icons (see LoadLargeIcons), at 100% scaling: the
// largest an icon is drawn at (the radial style's selected one).
constexpr float kLargeIconSize = 64;
// Reading large icons waits on files and the shell. A session gives them
// this long (seconds) before it opens; the rest are read during its frames,
// this long in each, and swapped in as they come.
constexpr double kLargeIconOpenBudget = 0.015;
constexpr double kLargeIconFrameBudget = 0.004;

constexpr float kPi = 3.14159265f;

// Overlay window timers.
// Checks that the window switched to is in front and restored (see
// CheckRestored).
constexpr UINT_PTR kRestoreTimerId = 1;
constexpr UINT kRestoreCheckMs = 60;
constexpr int kMaxRestoreTries = 3;
// Tries again to create the graphics device after it was lost and couldn't be
// recreated (e.g. while a graphics driver is being installed).
constexpr UINT_PTR kDeviceRetryTimerId = 2;
constexpr UINT kDeviceRetryMs = 2000;

constexpr WCHAR kOverlayClassName[] = L"WindhawkFlip3DSwitcherOverlay";
constexpr WCHAR kProxyClassName[] = L"WindhawkFlip3DSwitcherProxy";
// The overlay's title tells explorer whether the switcher can take over
// Alt+Tab right now. FindWindow compares titles without sending messages.
constexpr WCHAR kOverlayTitleIdle[] = L"Flip 3D";
constexpr WCHAR kOverlayTitleReady[] = L"Flip 3D (ready)";
// Posted by explorer to the overlay when it receives the Alt+Tab hotkey.
// wParam: kStartBackwards, and the shortcut shifted by kStartShortcutShift.
constexpr WCHAR kHotkeyMessageName[] = L"WindhawkFlip3DSwitcher_Hotkey";

enum class AnimationStyle {
    Flip3D,
    Cascade,
    CoverFlow,
    // Cover Flow on a glossy floor, with reflections and a caption (see
    // IsITabStyle). On a black floor or the background setting, with the
    // app's name under the title or not.
    ITab,
    ITabTitle,
    ITabBackground,
    ITabBackgroundTitle,
    Carousel,
    Grid,
    Helix,
    Fan,
    Panorama,
    Tunnel,
    Rolodex,
    Cube,
    Sphere,
    Shuffle,
    Domino,
    Windows11,
    Thumbnails,
    IconRow,
    List,
    Classic,
    // The windows' icons on the slices of a wheel (see ComputeRadialLayout),
    // picked with Tab or by moving the mouse (see UpdateRadialStick).
    Radial,
    // The mod leaves Alt+Tab alone, and keeps no hooks or graphics devices.
    Native,
};
enum class MonitorMode { Cursor, ActiveWindow };
// Mica and Mica Alt: the materials of Windows 11 apps, made from the
// wallpaper (see UpdateBackground).
enum class BackgroundMode {
    BlurredWallpaper,
    Wallpaper,
    Mica,
    MicaAlt,
    LiveDesktop,
    Dim,
};
enum class TitlePosition { Bottom, BelowWindow };
enum class LiveContent { All, Selected, None };
enum class VirtualDesktops { SameAsWindows, Current, All };

// The shortcuts that can open the switcher. The Alt ones end when Alt is
// released, the Win ones when Win is, and the Ctrl ones stay open.
enum class Shortcut {
    AltTab,
    WinTab,
    CtrlAltTab,
    WinCtrlTab,
};
constexpr int kShortcutCount = 4;
// Items read from the extra shortcuts list.
constexpr int kMaxExtraShortcuts = 20;

struct Settings {
    // The style of the current session: the one of its shortcut.
    AnimationStyle style;
    AnimationStyle altTabStyle;
    // Indexed by Shortcut.
    bool shortcutOn[kShortcutCount];
    AnimationStyle shortcutStyle[kShortcutCount];
    MonitorMode monitor;
    bool currentMonitorOnly;
    // The key that shows every monitor: a virtual key, or a scan code (the
    // key left of 1 has no fixed virtual key), or neither.
    UINT allMonitorsVk;
    DWORD allMonitorsScanCode;
    int animationDurationMs;
    float flipSpeed;
    int showDelayMs;
    bool showOnSecondTab;
    float tiltRadians;
    float stackSpacing;
    float windowSize;
    float depth;
    int maxWindows;
    BackgroundMode background;
    float blurAmount;
    float dimOpacity;
    bool showTitle;
    TitlePosition titlePosition;
    bool shadows;
    bool includeMinimized;
    bool minimizedContent;
    VirtualDesktops virtualDesktops;
    bool managerHiddenWindows;
    LiveContent liveContent;
    // 0: the screen's refresh rate, plus fpsAboveScreen.
    int maxFps;
    int fpsAboveScreen;
    // maxFps is a number of the user's (the "Custom" limit), kept even above
    // the screen's refresh rate.
    bool customFps;
    bool hdr;
    bool middleClickClose;
    bool closeButton;
    bool hideBars;
    // Lowercase process or window class names.
    std::vector<std::wstring> excludedApps;
    std::vector<std::wstring> pinnedApps;
    std::wstring switchSoundPath;
    int switchSoundVolume = 100;
    bool switchSoundEnabled = false;
    bool frameFx = true;
    bool groupWindows = true;
    bool wheelVolume = true;
};

std::wstring ToLower(std::wstring text) {
    if (!text.empty()) {
        CharLowerBuffW(text.data(), (DWORD)text.size());
    }
    return text;
}

Settings LoadSettings() {
    Settings s;

    constexpr struct {
        PCWSTR name;
        AnimationStyle style;
    } kStyles[] = {
        {L"flip3d", AnimationStyle::Flip3D},
        {L"cascade", AnimationStyle::Cascade},
        {L"coverflow", AnimationStyle::CoverFlow},
        {L"itab", AnimationStyle::ITab},
        {L"itabTitle", AnimationStyle::ITabTitle},
        {L"itabBackground", AnimationStyle::ITabBackground},
        {L"itabBackgroundTitle", AnimationStyle::ITabBackgroundTitle},
        {L"carousel", AnimationStyle::Carousel},
        {L"grid", AnimationStyle::Grid},
        {L"helix", AnimationStyle::Helix},
        {L"fan", AnimationStyle::Fan},
        {L"panorama", AnimationStyle::Panorama},
        {L"tunnel", AnimationStyle::Tunnel},
        {L"rolodex", AnimationStyle::Rolodex},
        {L"cube", AnimationStyle::Cube},
        {L"sphere", AnimationStyle::Sphere},
        {L"shuffle", AnimationStyle::Shuffle},
        {L"domino", AnimationStyle::Domino},
        {L"windows11", AnimationStyle::Windows11},
        {L"thumbnails", AnimationStyle::Thumbnails},
        {L"icons", AnimationStyle::IconRow},
        {L"list", AnimationStyle::List},
        {L"classic", AnimationStyle::Classic},
        {L"radial", AnimationStyle::Radial},
        {L"native", AnimationStyle::Native},
    };
    // "same", or a style that can't be used for a shortcut (native), is
    // replaced by the fallback.
    auto styleOf = [&](PCWSTR value, AnimationStyle fallback) {
        AnimationStyle result = fallback;
        for (const auto& entry : kStyles) {
            if (wcscmp(value, entry.name) == 0) {
                result = entry.style;
            }
        }
        return result;
    };
    s.altTabStyle = styleOf(AppStringSetting::make(L"style"),
                            AnimationStyle::Flip3D);
    s.style = s.altTabStyle;
    AnimationStyle winTabStyle = styleOf(
        AppStringSetting::make(L"winTabStyle"), s.altTabStyle);
    if (winTabStyle == AnimationStyle::Native) {
        winTabStyle = s.altTabStyle;
    }

    const auto monitor = AppStringSetting::make(L"monitor");
    s.monitor = wcscmp(monitor, L"activeWindow") == 0
                    ? MonitorMode::ActiveWindow
                    : MonitorMode::Cursor;
    s.currentMonitorOnly = AppGetIntSetting(L"currentMonitorOnly") != 0;
    s.allMonitorsVk = 0;
    s.allMonitorsScanCode = 0;
    const auto allMonitorsKey =
        AppStringSetting::make(L"allMonitorsKey");
    const PCWSTR keyName = allMonitorsKey.get();
    constexpr struct {
        PCWSTR name;
        UINT vk;
    } kNamedKeys[] = {
        {L"backspace", VK_BACK}, {L"insert", VK_INSERT}, {L"delete", VK_DELETE},
        {L"home", VK_HOME},      {L"end", VK_END},       {L"pageUp", VK_PRIOR},
        {L"pageDown", VK_NEXT},
    };
    if (wcsncmp(keyName, L"key", 3) == 0 && keyName[3] >= L'A' &&
        keyName[3] <= L'Z' && !keyName[4]) {
        s.allMonitorsVk = keyName[3];
    } else if (wcsncmp(keyName, L"digit", 5) == 0 && keyName[5] >= L'0' &&
               keyName[5] <= L'9' && !keyName[6]) {
        s.allMonitorsVk = keyName[5];
    } else if (keyName[0] == L'f' && _wtoi(keyName + 1) >= 1 &&
               _wtoi(keyName + 1) <= 12) {
        s.allMonitorsVk = VK_F1 + _wtoi(keyName + 1) - 1;
    } else if (wcscmp(keyName, L"none") != 0) {
        s.allMonitorsScanCode = kLeftOf1ScanCode;
        for (const auto& entry : kNamedKeys) {
            if (wcscmp(keyName, entry.name) == 0) {
                s.allMonitorsVk = entry.vk;
                s.allMonitorsScanCode = 0;
            }
        }
    }

    const auto shortcut = AppStringSetting::make(L"shortcut");
    const bool altTab = wcscmp(shortcut, L"winTab") != 0;
    s.shortcutOn[(int)Shortcut::AltTab] = altTab;
    s.shortcutOn[(int)Shortcut::WinTab] =
        wcscmp(shortcut, L"winTab") == 0 || wcscmp(shortcut, L"both") == 0;
    // Part of the Alt+Tab family: native too when only Win+Tab is taken over.
    s.shortcutOn[(int)Shortcut::CtrlAltTab] =
        altTab && AppGetIntSetting(L"stickyShortcut") != 0;
    // Each shortcut uses the style of Alt+Tab or Win+Tab, the one it shares
    // its key with, unless the extra shortcuts give it one.
    for (int i = 0; i < kShortcutCount; i++) {
        const auto value = (Shortcut)i;
        const bool win =
            value == Shortcut::WinTab || value == Shortcut::WinCtrlTab;
        s.shortcutStyle[i] = win ? winTabStyle : s.altTabStyle;
    }

    constexpr struct {
        PCWSTR name;
        Shortcut shortcut;
    } kExtraShortcuts[] = {
        {L"winCtrlTab", Shortcut::WinCtrlTab},
        {L"ctrlAltTab", Shortcut::CtrlAltTab},
    };
    for (int i = 0; i < kMaxExtraShortcuts; i++) {
        const auto name = AppStringSetting::make(
            L"extraShortcuts[%d].shortcut", i);
        if (!*name.get()) {
            break;
        }
        for (const auto& entry : kExtraShortcuts) {
            if (wcscmp(name, entry.name) != 0) {
                continue;
            }
            const int index = (int)entry.shortcut;
            // Ctrl+Alt+Tab also has a setting of its own: either turns it on.
            s.shortcutOn[index] = true;
            const AnimationStyle style =
                styleOf(AppStringSetting::make(
                            L"extraShortcuts[%d].style", i),
                        s.shortcutStyle[index]);
            if (style != AnimationStyle::Native) {
                s.shortcutStyle[index] = style;
            }
        }
    }

    s.animationDurationMs =
        std::clamp(AppGetIntSetting(L"animationDuration"), 50, 3000);
    s.flipSpeed = std::clamp(AppGetIntSetting(L"flipSpeed"), 25, 400) / 100.0f;
    s.showDelayMs = std::clamp(AppGetIntSetting(L"showDelay"), 0, 1000);
    s.showOnSecondTab = AppGetIntSetting(L"showOnSecondTab") != 0;
    s.tiltRadians =
        std::clamp(AppGetIntSetting(L"tiltAngle"), 0, 70) * kPi / 180.0f;
    s.stackSpacing =
        std::clamp(AppGetIntSetting(L"stackSpacing"), 40, 250) / 100.0f;
    s.windowSize =
        std::clamp(AppGetIntSetting(L"windowSize"), 50, 200) / 100.0f;
    s.depth = std::clamp(AppGetIntSetting(L"depth"), 0, 300) / 100.0f;
    s.maxWindows = std::clamp(AppGetIntSetting(L"maxWindows"), 2, 40);

    const auto background = AppStringSetting::make(L"background");
    bool transparentBg = false;
    bool noBg = false;
    if (wcscmp(background, L"wallpaper") == 0) {
        s.background = BackgroundMode::Wallpaper;
    } else if (wcscmp(background, L"mica") == 0) {
        s.background = BackgroundMode::Mica;
    } else if (wcscmp(background, L"micaAlt") == 0) {
        s.background = BackgroundMode::MicaAlt;
    } else if (wcscmp(background, L"desktop") == 0) {
        s.background = BackgroundMode::LiveDesktop;
    } else if (wcscmp(background, L"dim") == 0) {
        s.background = BackgroundMode::Dim;
    } else if (wcscmp(background, L"transparent") == 0) {
        s.background = BackgroundMode::Dim;
        transparentBg = true;
    } else if (wcscmp(background, L"none") == 0) {
        s.background = BackgroundMode::Dim;
        noBg = true;
    } else {
        s.background = BackgroundMode::BlurredWallpaper;
    }

    s.blurAmount = (float)std::clamp(AppGetIntSetting(L"blurAmount"), 1, 100);
    s.dimOpacity = noBg ? 0.0f
                 : transparentBg ? 0.14f
                 : std::clamp(AppGetIntSetting(L"dimOpacity"), 0, 90) / 100.0f;
    s.showTitle = AppGetIntSetting(L"showTitle") != 0;
    const auto titlePosition =
        AppStringSetting::make(L"titlePosition");
    s.titlePosition = wcscmp(titlePosition, L"belowWindow") == 0
                          ? TitlePosition::BelowWindow
                          : TitlePosition::Bottom;
    s.shadows = AppGetIntSetting(L"shadows") != 0;
    s.includeMinimized = AppGetIntSetting(L"includeMinimized") != 0;
    s.minimizedContent = AppGetIntSetting(L"minimizedContent") != 0;
    const auto virtualDesktops =
        AppStringSetting::make(L"virtualDesktops");
    s.virtualDesktops = wcscmp(virtualDesktops, L"current") == 0
                            ? VirtualDesktops::Current
                        : wcscmp(virtualDesktops, L"all") == 0
                            ? VirtualDesktops::All
                            : VirtualDesktops::SameAsWindows;
    s.managerHiddenWindows = AppGetIntSetting(L"managerHiddenWindows") != 0;
    const auto liveContent = AppStringSetting::make(L"liveContent");
    s.liveContent = wcscmp(liveContent, L"selected") == 0 ? LiveContent::Selected
                    : wcscmp(liveContent, L"none") == 0   ? LiveContent::None
                                                          : LiveContent::All;
    const auto frameRate = AppStringSetting::make(L"frameRate");
    s.customFps = wcscmp(frameRate, L"custom") == 0;
    s.maxFps = s.customFps
                   ? std::clamp(AppGetIntSetting(L"customFrameRate"), 30, 720)
                   : std::clamp(_wtoi(frameRate), 0, 240);
    s.fpsAboveScreen = wcscmp(frameRate, L"screenPlus20") == 0 ? 20 : 0;
    s.hdr = AppGetIntSetting(L"hdr") != 0;
    s.middleClickClose = AppGetIntSetting(L"middleClickClose") != 0;
    s.closeButton = AppGetIntSetting(L"closeButton") != 0;
    s.hideBars = AppGetIntSetting(L"hideBars") != 0;

    for (int i = 0; i < 100; i++) {
        std::wstring name =
            AppStringSetting::make(L"excludedApps[%d]", i).get();
        if (name.empty()) {
            break;
        }
        // Full paths are accepted too: only the file name is compared.
        if (const size_t slash = name.find_last_of(L"\\/");
            slash != std::wstring::npos) {
            name.erase(0, slash + 1);
        }
        name.erase(0, name.find_first_not_of(L" \t\""));
        name.erase(name.find_last_not_of(L" \t\"") + 1);
        if (!name.empty()) {
            s.excludedApps.push_back(ToLower(name));
        }
    }

    // New settings (NexusFlow UI): blacklist/pinned as semicolon-separated names, switch sound.
    auto parseList = [](std::wstring text) {
        std::vector<std::wstring> out;
        size_t start = 0;
        while (start <= text.size()) {
            size_t sep = text.find(L';', start);
            std::wstring name = text.substr(start, sep == std::wstring::npos ? std::wstring::npos : sep - start);
            if (const size_t slash = name.find_last_of(L"\\/");
                slash != std::wstring::npos) {
                name.erase(0, slash + 1);
            }
            while (!name.empty() && (name.front() == L' ' || name.front() == L'\t' || name.front() == L'"')) name.erase(name.begin());
            while (!name.empty() && (name.back() == L' ' || name.back() == L'\t' || name.back() == L'"')) name.pop_back();
            if (!name.empty()) out.push_back(ToLower(name));
            if (sep == std::wstring::npos) break;
            start = sep + 1;
        }
        return out;
    };

    auto blacklist = parseList(AppStringSetting::make(L"blacklist").get());
    for (auto& n : blacklist) s.excludedApps.push_back(std::move(n));
    s.pinnedApps = parseList(AppStringSetting::make(L"pinned").get());
    s.switchSoundPath = AppStringSetting::make(L"switchSound").get();
    if (s.switchSoundPath == L"builtin:5") s.switchSoundPath = L"builtin:2";
    s.switchSoundVolume = std::clamp(AppGetIntSetting(L"switchSoundVolume"), 0, 100);
    g_switchSoundVolume.store(s.switchSoundVolume);
    s.switchSoundEnabled = AppGetIntSetting(L"switchSoundEnabled") != 0;
    s.frameFx = AppGetIntSetting(L"frameFx") != 0;
    s.groupWindows = AppGetIntSetting(L"groupWindows") != 0;
    s.wheelVolume = AppGetIntSetting(L"wheelVolume") != 0;
    SetTaskbarWheelVolumeEnabled(s.wheelVolume);
    SetTaskbarAppearanceConfig(
        AppStringSetting::make(L"taskbarStyle").get(),
        AppGetIntSetting(L"taskbarOpacity"),
        AppGetIntSetting(L"taskbarDynamic") != 0,
        AppGetIntSetting(L"taskbarFollowTheme") != 0);
    return s;
}

HMODULE g_module;
// See kHotkeyMessageName.
UINT g_hotkeyMessage;
HANDLE g_uiThread;
DWORD g_uiThreadId;
HANDLE g_hookThread;
DWORD g_hookThreadId;
HHOOK g_keyboardHook;  // Hook thread only.
HHOOK g_mouseHook;     // Hook thread only.

// The switcher is initialized and can take over Alt+Tab.
std::atomic<bool> g_ready;
// Alt+Tab is taken over (false with the native switcher style).
std::atomic<bool> g_takeOver;
// An Alt+Tab session is in progress (Alt is still held).
std::atomic<bool> g_switching;

// The key whose release ends the session and switches.
enum class HoldKey { Alt, Win, None };
std::atomic<HoldKey> g_holdKey{HoldKey::Alt};

// The shortcuts that open the switcher, one bit per Shortcut, read by the
// keyboard hook (and by explorer's hotkey hook).
std::atomic<unsigned> g_shortcuts{1u << (int)Shortcut::AltTab};
// The key that shows every monitor (see Settings), read by the keyboard hook.
std::atomic<UINT> g_allMonitorsVk;
std::atomic<DWORD> g_allMonitorsScanCode{kLeftOf1ScanCode};
// The shortcut that opened the session in progress.
std::atomic<Shortcut> g_sessionShortcut{Shortcut::AltTab};

// The settings the keyboard hook reads.
void ApplyShortcutSettings(const Settings& settings) {
    unsigned shortcuts = 0;
    for (int i = 0; i < kShortcutCount; i++) {
        if (settings.shortcutOn[i]) {
            shortcuts |= 1u << i;
        }
    }
    g_shortcuts = shortcuts;
    g_allMonitorsVk = settings.allMonitorsVk;
    g_allMonitorsScanCode = settings.allMonitorsScanCode;
}

// The shortcut made by Tab pressed with these modifiers, if it's turned on.
// Exactly one of Alt and Win must be held.
bool MatchShortcut(bool alt, bool ctrl, bool win, Shortcut* shortcut) {
    if (alt == win) {
        return false;
    }
    if (alt) {
        *shortcut = ctrl ? Shortcut::CtrlAltTab : Shortcut::AltTab;
    } else {
        *shortcut = ctrl ? Shortcut::WinCtrlTab : Shortcut::WinTab;
    }
    return (g_shortcuts & (1u << (int)*shortcut)) != 0;
}

HoldKey HoldKeyFor(Shortcut shortcut) {
    switch (shortcut) {
        case Shortcut::AltTab:
            return HoldKey::Alt;
        case Shortcut::WinTab:
            return HoldKey::Win;
        default:
            // The Ctrl shortcuts stay open after the keys are released.
            return HoldKey::None;
    }
}

// The 2D styles. All but the radial one lay out cells in a panel (see
// ComputePanelLayout).
bool IsPanelStyle(AnimationStyle style) {
    return style == AnimationStyle::Windows11 ||
           style == AnimationStyle::Thumbnails ||
           style == AnimationStyle::IconRow || style == AnimationStyle::List ||
           style == AnimationStyle::Classic || style == AnimationStyle::Radial;
}

// 2D styles without thumbnails: the windows are seen only while flying in
// and out.
bool IsIconStyle(AnimationStyle style) {
    return style == AnimationStyle::IconRow || style == AnimationStyle::List ||
           style == AnimationStyle::Classic || style == AnimationStyle::Radial;
}

// Styles whose windows form one solid shape (a cube, a ball). The window size
// setting scales the whole shape, and the depth setting doesn't apply, so it
// keeps its form.
bool IsSolidStyle(AnimationStyle style) {
    return style == AnimationStyle::Cube || style == AnimationStyle::Sphere;
}

// Cover Flow standing on a glossy floor: the windows rest on it and are
// reflected in it, with a caption and a scroll bar under them.
bool IsITabStyle(AnimationStyle style) {
    return style == AnimationStyle::ITab ||
           style == AnimationStyle::ITabTitle ||
           style == AnimationStyle::ITabBackground ||
           style == AnimationStyle::ITabBackgroundTitle;
}

// iTab styles with a black floor of their own instead of the background
// setting.
bool HasBlackFloor(AnimationStyle style) {
    return style == AnimationStyle::ITab || style == AnimationStyle::ITabTitle;
}

// Styles showing the app's name: the iTab styles with it under the title,
// and the radial style, in the middle of the wheel.
bool ShowsAppName(AnimationStyle style) {
    return style == AnimationStyle::ITab ||
           style == AnimationStyle::ITabBackground ||
           style == AnimationStyle::Radial;
}

// Styles drawing icons larger than window icons usually are (32 pixels at
// 100% scaling), which need their large version (see LoadLargeIcons).
bool ShowsLargeIcons(AnimationStyle style) {
    return style == AnimationStyle::Radial || style == AnimationStyle::IconRow;
}

double NowSeconds() {
    static const double frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return (double)f.QuadPart;
    }();
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart / frequency;
}

float Lerp(float a, float b, float t) {
    return a + (b - a) * t;
}

float PositiveMod(float value, float modulus) {
    float result = std::fmod(value, modulus);
    return result < 0 ? result + modulus : result;
}

int PositiveMod(long long value, int modulus) {
    long long result = value % modulus;
    return (int)(result < 0 ? result + modulus : result);
}

// A process's integrity level, or 0 if it can't be read (e.g. it runs as
// administrator and this process doesn't).
DWORD GetIntegrityLevel(HANDLE process) {
    HANDLE token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) {
        return 0;
    }
    DWORD level = 0;
    alignas(TOKEN_MANDATORY_LABEL) BYTE
        buffer[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    if (GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer),
                            &size)) {
        const PSID sid =
            reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
        level = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
    }
    CloseHandle(token);
    return level;
}

// Whether the window belongs to a process whose input low-level hooks of this
// process don't see (UIPI): one at a higher integrity level.
bool IsAboveThisProcess(HWND hwnd) {
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        return true;
    }
    const DWORD level = GetIntegrityLevel(process);
    CloseHandle(process);
    static const DWORD ownLevel = GetIntegrityLevel(GetCurrentProcess());
    return !level || level > ownLevel;
}

bool IsKeyDown(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

// Injects an unassigned key press. Sent right after the swallowed Tab, it stops
// the foreground app from treating the Alt release as a menu activation. It
// also makes this process the source of the last input, which allows it to
// call SetForegroundWindow.
void SendDummyKeyPress() {
    INPUT inputs[2] = {};
    for (INPUT& input : inputs) {
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = kDummyVk;
        input.ki.dwExtraInfo = kInjectedInputTag;
    }
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(ARRAYSIZE(inputs), inputs, sizeof(INPUT));
}

////////////////////////////////////////////////////////////////////////////////
// Low-level hooks (hook thread).

// Ends the session from any thread. Returns false if it was already ended.
bool EndSwitching() {
    if (!g_switching.exchange(false)) {
        return false;
    }
    PostThreadMessageW(g_hookThreadId, WM_HOOK_DISENGAGE, 0, 0);
    return true;
}

// Ctrl and Win keys pressed on the real keyboard, as seen by the hook (hook
// thread only). Input injected by other programs is left out: AutoHotkey
// scripts, for example, tap Ctrl or release and press Alt again to mask their
// own hotkeys, and that must not block or end a session.
constexpr int kLeftCtrlBit = 1;
constexpr int kRightCtrlBit = 2;
constexpr int kLeftWinBit = 4;
constexpr int kRightWinBit = 8;
int g_physicalModifiers;

// Keys whose press the hook swallowed, so that only their release is
// swallowed too (hook thread only). A press that went on to a hotkey (see
// UpdateHotkeys) must be released normally, or the system keeps the key down.
bool g_swallowedPress[256];

int ModifierBit(DWORD vk) {
    switch (vk) {
        case VK_LCONTROL:
            return kLeftCtrlBit;
        case VK_RCONTROL:
            return kRightCtrlBit;
        case VK_LWIN:
            return kLeftWinBit;
        case VK_RWIN:
            return kRightWinBit;
    }
    return 0;
}

void ResetPhysicalModifiers() {
    g_physicalModifiers = 0;
    for (DWORD vk : {VK_LCONTROL, VK_RCONTROL, VK_LWIN, VK_RWIN}) {
        if (IsKeyDown(vk)) {
            g_physicalModifiers |= ModifierBit(vk);
        }
    }
}

// A modifier counts as held only if both the real keyboard and the system
// say so: the system state includes keys injected by other programs, and the
// hook can miss a real release (e.g. while an elevated window has the focus).
bool CtrlHeld() {
    return (g_physicalModifiers & (kLeftCtrlBit | kRightCtrlBit)) &&
           IsKeyDown(VK_CONTROL);
}

bool WinHeld() {
    return (g_physicalModifiers & (kLeftWinBit | kRightWinBit)) &&
           (IsKeyDown(VK_LWIN) || IsKeyDown(VK_RWIN));
}

LRESULT CALLBACK KeyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code != HC_ACTION) {
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
    if (kb->dwExtraInfo == kInjectedInputTag) {
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    const bool keyDown = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
    const bool injected = (kb->flags & LLKHF_INJECTED) != 0;
    const DWORD vk = kb->vkCode;

    if (const int bit = ModifierBit(vk); bit && !injected) {
        if (keyDown) {
            g_physicalModifiers |= bit;
        } else {
            g_physicalModifiers &= ~bit;
        }
    }

    if (!g_switching) {
        Shortcut shortcut;
        // With Ctrl held too, Tab isn't flagged as pressed with Alt (it makes
        // a WM_KEYDOWN, not a WM_SYSKEYDOWN): Alt's own state counts.
        if (keyDown && vk == VK_TAB && g_ready && g_takeOver &&
            MatchShortcut(
                (kb->flags & LLKHF_ALTDOWN) != 0 || IsKeyDown(VK_MENU),
                CtrlHeld(), WinHeld(), &shortcut)) {
            g_sessionShortcut = shortcut;
            g_holdKey = HoldKeyFor(shortcut);
            g_switching = true;
            PostMessageW(g_overlayWnd, WM_APP_START,
                         IsKeyDown(VK_SHIFT) ? kStartBackwards : 0, 0);
            PostThreadMessageW(g_hookThreadId, WM_HOOK_ENGAGE, 0, 0);
            // Keys pressed before the session weren't swallowed by it (a
            // release can be missed, e.g. on the secure desktop).
            std::fill(std::begin(g_swallowedPress), std::end(g_swallowedPress),
                      false);
            if (vk < std::size(g_swallowedPress)) {
                g_swallowedPress[vk] = true;
            }
            return 1;
        }
        if (!keyDown && vk < std::size(g_swallowedPress)) {
            g_swallowedPress[vk] = false;
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    if (keyDown && !injected && vk >= VK_F1 && vk <= VK_F7 &&
        !(g_allMonitorsVk && vk == g_allMonitorsVk)) {
        static constexpr int kHotkeyThemes[7] = {1, 10, 2, 6, 4, 5, 7};
        PostMessageW(g_overlayWnd, WM_APP_THEME, kHotkeyThemes[vk - VK_F1], 0);
        if (vk < std::size(g_swallowedPress)) {
            g_swallowedPress[vk] = true;
        }
        return 1;
    }

    switch (vk) {
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN: {
            // An injected release is left to the UI thread, which switches
            // once the key stays released for a moment (see HoldReleased).
            const HoldKey key = (vk == VK_LWIN || vk == VK_RWIN)
                                    ? HoldKey::Win
                                    : HoldKey::Alt;
            if (!keyDown && !injected && g_holdKey == key && EndSwitching()) {
                PostMessageW(g_overlayWnd, WM_APP_COMMIT, 0, 0);
            }
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }

        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
            return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    if (!keyDown) {
        if (vk >= std::size(g_swallowedPress) || !g_swallowedPress[vk]) {
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }
        g_swallowedPress[vk] = false;
        return 1;
    }

    // While switching, every other key belongs to the switcher. Otherwise the
    // foreground app would receive them as Alt+key accelerators.
    const bool repeat = (vk < std::size(g_swallowedPress)) ? g_swallowedPress[vk] : false;
    if (vk < std::size(g_swallowedPress)) {
        g_swallowedPress[vk] = true;
    }
    // Alt+Shift released with no other key between them switches the keyboard
    // layout, and a swallowed key doesn't count as one (e.g. Shift+Tab to go
    // back). The dummy key does.
    if (IsKeyDown(VK_SHIFT)) {
        PostThreadMessageW(g_hookThreadId, WM_HOOK_MASK_MODIFIERS, 0, 0);
    }
    const UINT allMonitorsVk = g_allMonitorsVk;
    const DWORD allMonitorsScanCode = g_allMonitorsScanCode;
    if (!repeat &&
        ((allMonitorsVk && vk == allMonitorsVk) ||
         (allMonitorsScanCode && kb->scanCode == allMonitorsScanCode &&
          !(kb->flags & LLKHF_EXTENDED)))) {
        PostMessageW(g_overlayWnd, WM_APP_TOGGLE_MONITORS, 0, 0);
    }
    int step = 0;
    switch (vk) {
        case VK_TAB:
            step = IsKeyDown(VK_SHIFT) ? -1 : 1;
            break;
        case VK_RIGHT:
        case VK_DOWN:
            step = 1;
            break;
        case VK_LEFT:
        case VK_UP:
            step = -1;
            break;
        case VK_ESCAPE:
            if (EndSwitching()) {
                PostMessageW(g_overlayWnd, WM_APP_CANCEL, 0, 0);
            }
            break;
        case VK_RETURN:
        case VK_SPACE:
            if (EndSwitching()) {
                PostMessageW(g_overlayWnd, WM_APP_COMMIT, 0, 0);
            }
            break;
    }
    if (step) {
        PostMessageW(g_overlayWnd, WM_APP_STEP, (WPARAM)(INT_PTR)step, 0);
    }
    return 1;
}

LRESULT CALLBACK MouseProc(int code, WPARAM wParam, LPARAM lParam) {
    const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
    if (code == HC_ACTION && g_switching &&
        ms->dwExtraInfo != kInjectedInputTag) {
        if (wParam == WM_MOUSEWHEEL) {
            const short delta = (short)HIWORD(ms->mouseData);
            PostMessageW(g_overlayWnd, WM_APP_WHEEL, (WPARAM)(INT_PTR)delta,
                         MAKELPARAM(ms->pt.x, ms->pt.y));
            return 1;
        }
        // The click goes on to its window (see WM_APP_MOUSE_DOWN).
        if (g_holdKey == HoldKey::None &&
            (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
             wParam == WM_MBUTTONDOWN || wParam == WM_XBUTTONDOWN)) {
            PostMessageW(g_overlayWnd, WM_APP_MOUSE_DOWN,
                         (WPARAM)(INT_PTR)ms->pt.x, (LPARAM)ms->pt.y);
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// The keyboard hook is only installed while Alt+Tab is taken over, so the
// native style leaves no system-wide hook behind.
void UpdateKeyboardHook() {
    if (g_takeOver && !g_keyboardHook) {
        ResetPhysicalModifiers();
        g_keyboardHook =
            SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, g_module, 0);
        if (!g_keyboardHook) {
            AppLog(L"SetWindowsHookEx(WH_KEYBOARD_LL) failed: %u",
                   GetLastError());
        }
    } else if (!g_takeOver && g_keyboardHook) {
        UnhookWindowsHookEx(g_keyboardHook);
        g_keyboardHook = nullptr;
    }
}

DWORD WINAPI HookThreadProc(LPVOID parameter) {
    MSG msg;
    // Create the message queue before the creator continues.
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    UpdateKeyboardHook();
    SetEvent((HANDLE)parameter);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd) {
            DispatchMessageW(&msg);
            continue;
        }

        switch (msg.message) {
            case WM_HOOK_UPDATE:
                UpdateKeyboardHook();
                break;

            case WM_HOOK_REINSTALL: {
                // Windows silently stops calling a hook that took too long
                // to answer (e.g. while the PC was frozen), and the handle
                // looks valid all along.
                if (g_keyboardHook) {
                    UnhookWindowsHookEx(g_keyboardHook);
                    g_keyboardHook = nullptr;
                }
                // The keys known to be pressed on the real keyboard stay
                // known, unless released meanwhile: the system state read
                // when the hook is installed includes injected keys.
                const int modifiers = g_physicalModifiers;
                UpdateKeyboardHook();
                g_physicalModifiers = modifiers;
                for (DWORD vk : {VK_LCONTROL, VK_RCONTROL, VK_LWIN, VK_RWIN}) {
                    if (!IsKeyDown(vk)) {
                        g_physicalModifiers &= ~ModifierBit(vk);
                    }
                }
                break;
            }

            case WM_HOOK_MASK_MODIFIERS:
                SendDummyKeyPress();
                break;

            case WM_HOOK_ENGAGE:
                if (!g_switching) break;
                // A session the hook didn't start (a hotkey): no key of it
                // was swallowed yet.
                if (msg.wParam) {
                    std::fill(std::begin(g_swallowedPress),
                              std::end(g_swallowedPress), false);
                }
                SendDummyKeyPress();
                if (!g_mouseHook) {
                    g_mouseHook =
                        SetWindowsHookExW(WH_MOUSE_LL, MouseProc, g_module, 0);
                }
                break;

            case WM_HOOK_DISENGAGE:
                if (g_mouseHook && !g_switching) {
                    UnhookWindowsHookEx(g_mouseHook);
                    g_mouseHook = nullptr;
                }
                break;
        }
    }

    if (g_mouseHook) {
        UnhookWindowsHookEx(g_mouseHook);
        g_mouseHook = nullptr;
    }
    if (g_keyboardHook) {
        UnhookWindowsHookEx(g_keyboardHook);
        g_keyboardHook = nullptr;
    }
    return 0;
}

////////////////////////////////////////////////////////////////////////////////
// Explorer's Alt+Tab hotkey (explorer.exe).
//
// The native switcher is started by a hotkey that explorer registers for
// itself. Normally the keyboard hook swallows the Tab before hotkeys are
// processed, but low-level hooks don't see the keys when an elevated window
// has the focus, and physical key presses can slip past them. Hotkeys are
// delivered in every case, so explorer's message retrieval is watched too, and
// the hotkey is handed to the switcher instead of opening the native one.
//
// This is the only part of the mod that runs inside explorer. The hotkey
// arrives on explorer's "Immersive Shell" thread (see kAltTabThreadName),
// which is found by its name: only that thread is hooked, with a thread hook
// inside explorer itself.

// Explorer thread only.
HHOOK g_messageHook;
HANDLE g_messageHookThread;  // To know when it ends.
std::atomic<int> g_messageHookCalls;
HANDLE g_explorerStopEvent;
HANDLE g_explorerThread;

// Hands the hotkey to the switcher. Returns false if the switcher isn't running
// or can't take over Alt+Tab right now; the native switcher then opens.
bool ForwardHotkey(WPARAM flags) {
    HWND overlay = FindWindowW(kOverlayClassName, kOverlayTitleReady);
    if (!overlay) {
        return false;
    }

    // Explorer has just received the hotkey, so it may pass the foreground
    // on. The switcher needs it to take the keyboard focus.
    DWORD processId = 0;
    GetWindowThreadProcessId(overlay, &processId);
    AllowSetForegroundWindow(processId);

    return PostMessageW(overlay, g_hotkeyMessage, flags, 0) != FALSE;
}

LRESULT CALLBACK GetMessageProc(int code, WPARAM wParam, LPARAM lParam) {
    g_messageHookCalls++;

    auto* msg = reinterpret_cast<MSG*>(lParam);
    if (code == HC_ACTION && wParam == PM_REMOVE &&
        msg->message == WM_HOTKEY && HIWORD(msg->lParam) == VK_TAB) {
        const UINT modifiers = LOWORD(msg->lParam);
        Shortcut shortcut;
        if (MatchShortcut((modifiers & MOD_ALT) != 0,
                          (modifiers & MOD_CONTROL) != 0,
                          (modifiers & MOD_WIN) != 0, &shortcut) &&
            ForwardHotkey(((modifiers & MOD_SHIFT) ? kStartBackwards : 0) |
                          ((WPARAM)shortcut << kStartShortcutShift))) {
            AppLog(L"Hotkey 0x%X+Tab reached explorer, handing it over",
                   modifiers);
            // Explorer gets an empty message instead of the hotkey.
            msg->message = WM_NULL;
        }
    }

    const LRESULT result = CallNextHookEx(nullptr, code, wParam, lParam);
    g_messageHookCalls--;
    return result;
}

// The ID of explorer's thread that receives the hotkey, or 0 if it doesn't
// exist now.
DWORD FindAltTabThread() {
    DWORD found = 0;
    const DWORD processId = GetCurrentProcessId();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return found;
    }

    THREADENTRY32 entry{sizeof(entry)};
    for (BOOL more = Thread32First(snapshot, &entry); more && !found;
         more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != processId) {
            continue;
        }
        HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                                   entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        PWSTR name = nullptr;
        if (SUCCEEDED(GetThreadDescription(thread, &name)) && name &&
            wcscmp(name, kAltTabThreadName) == 0) {
            found = entry.th32ThreadID;
        }
        if (name) {
            LocalFree(name);
        }
        CloseHandle(thread);
    }

    CloseHandle(snapshot);
    return found;
}

// Hooks the thread that receives the hotkey, if it exists now. Returns true if
// it's hooked.
bool HookAltTabThread() {
    const DWORD threadId = FindAltTabThread();
    if (!threadId) {
        return false;
    }
    HANDLE thread = OpenThread(SYNCHRONIZE, FALSE, threadId);
    if (!thread) {
        return false;
    }
    // A thread of this process: no module (SetWindowsHookEx docs).
    HHOOK hook =
        SetWindowsHookExW(WH_GETMESSAGE, GetMessageProc, nullptr, threadId);
    if (!hook) {
        AppLog(L"SetWindowsHookEx(WH_GETMESSAGE) failed: %u", GetLastError());
        CloseHandle(thread);
        return false;
    }
    AppLog(L"Hooked explorer's thread %u (%s)", threadId, kAltTabThreadName);
    g_messageHook = hook;
    g_messageHookThread = thread;
    return true;
}

void UnhookAltTabThread() {
    if (g_messageHook) {
        UnhookWindowsHookEx(g_messageHook);
        g_messageHook = nullptr;
    }
    if (g_messageHookThread) {
        CloseHandle(g_messageHookThread);
        g_messageHookThread = nullptr;
    }

    // Let calls already running on explorer's thread leave the module before
    // it gets unloaded. No new calls can start after the hook is removed, so
    // this always ends.
    const ULONGLONG start = GetTickCount64();
    bool logged = false;
    while (g_messageHookCalls > 0) {
        if (!logged && GetTickCount64() - start > 1000) {
            AppLog(L"Still waiting for message hook calls to return");
            logged = true;
        }
        Sleep(1);
    }
}

DWORD WINAPI ExplorerThreadProc(LPVOID) {
    // Only the shell process (the one with the taskbar) receives the hotkey.
    // With "Launch folder windows in a separate process", folder windows run
    // in other explorer processes, which have nothing to do.
    for (;;) {
        if (HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            DWORD processId = 0;
            GetWindowThreadProcessId(taskbar, &processId);
            if (processId != GetCurrentProcessId()) {
                AppLog(L"Not the shell process, nothing to do");
                return 0;
            }
            break;
        }
        // Explorer is still starting up.
        if (WaitForSingleObject(g_explorerStopEvent,
                                kWaitForTaskbarIntervalMs) != WAIT_TIMEOUT) {
            return 0;
        }
    }

    // Hooks the thread, and again if it's ever made anew. Until it's hooked,
    // it's looked for again, less and less often.
    DWORD interval = kFindAltTabThreadIntervalMs;
    bool loggedMissing = false;
    for (;;) {
        if (!g_messageHook && !HookAltTabThread() && !loggedMissing) {
            AppLog(L"Explorer's \"%s\" thread wasn't found yet",
                   kAltTabThreadName);
            loggedMissing = true;
        }

        const HANDLE events[] = {g_explorerStopEvent, g_messageHookThread};
        const DWORD result = WaitForMultipleObjects(
            g_messageHook ? 2 : 1, events, FALSE,
            g_messageHook ? INFINITE : interval);
        if (result == WAIT_TIMEOUT) {
            interval = std::min(interval * 2, kFindAltTabThreadMaxIntervalMs);
        } else if (result == WAIT_OBJECT_0 + 1) {
            // The thread ended (its ID can be reused).
            UnhookAltTabThread();
            interval = kFindAltTabThreadIntervalMs;
            loggedMissing = false;
        } else {
            break;
        }
    }

    UnhookAltTabThread();
    return 0;
}

void StopExplorerPart() {
    if (g_explorerThread) {
        SetEvent(g_explorerStopEvent);
        WaitForSingleObject(g_explorerThread, INFINITE);
        CloseHandle(g_explorerThread);
        g_explorerThread = nullptr;
    }
    if (g_explorerStopEvent) {
        CloseHandle(g_explorerStopEvent);
        g_explorerStopEvent = nullptr;
    }
}

// Doesn't wait for anything, so explorer's startup isn't delayed.
void StartExplorerPart() {
    const Settings settings = LoadSettings();
    if (settings.style == AnimationStyle::Native) {
        // Nothing to hand over.
        return;
    }
    // Which hotkeys are handed over. Set before the hook is installed.
    ApplyShortcutSettings(settings);

    g_explorerStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_explorerStopEvent) {
        return;
    }
    g_explorerThread =
        CreateThread(nullptr, 0, ExplorerThreadProc, nullptr, 0, nullptr);
    if (!g_explorerThread) {
        AppLog(L"CreateThread failed: %u", GetLastError());
        StopExplorerPart();
    }
}

////////////////////////////////////////////////////////////////////////////////
// Window list.

// Which hidden (cloaked) windows are shown. Windows hides the windows of the
// other virtual desktops this way, and tiling window managers (komorebi) the
// ones of their other workspaces.
struct WindowFilter {
    // Null when no hidden window is shown.
    IVirtualDesktopManager* desktops = nullptr;
    bool otherDesktops = false;
    bool managerHidden = false;
};

// The "Show all open windows when I press Alt+Tab" setting of Windows
// (Settings > System > Multitasking): 0 for all desktops, 1 (the default) for
// the current one only.
bool WindowsShowsAllDesktops() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                        L"Explorer\\Advanced",
                        L"VirtualDesktopAltTabFilter", RRF_RT_REG_DWORD,
                        nullptr, &value, &size) == ERROR_SUCCESS &&
           value == 0;
}

// Whether a hidden window is shown anyway: it's on another virtual desktop,
// or a window manager hid it on this one. Windows that hid themselves, and
// ones on no desktop at all, stay out.
bool ShowHiddenWindow(HWND hwnd, DWORD cloaked, const WindowFilter& filter) {
    if (!filter.desktops || cloaked != DWM_CLOAKED_SHELL) {
        return false;
    }
    // A packaged app is shown by its frame. Its window leaves the frame when
    // the app is minimized or suspended, and is then a hidden top-level
    // window of its own. (Frames left behind by closed apps are on no
    // desktop, see below.)
    WCHAR className[64];
    if (GetClassNameW(hwnd, className, ARRAYSIZE(className)) &&
        wcscmp(className, L"Windows.UI.Core.CoreWindow") == 0) {
        return false;
    }
    GUID desktop{};
    BOOL current = FALSE;
    if (FAILED(filter.desktops->GetWindowDesktopId(hwnd, &desktop)) ||
        IsEqualGUID(desktop, GUID{}) ||
        FAILED(filter.desktops->IsWindowOnCurrentVirtualDesktop(hwnd,
                                                                &current))) {
        return false;
    }
    return current ? filter.managerHidden : filter.otherDesktops;
}

// Whether the window belongs in the switcher. Also returns whether it's
// hidden (see WindowFilter).
bool IsSwitchableWindow(HWND hwnd, const WindowFilter& filter, bool* hidden) {
    *hidden = false;
    if (hwnd == g_overlayWnd || !IsWindowVisible(hwnd) ||
        hwnd == GetShellWindow()) {
        return false;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(exStyle & WS_EX_APPWINDOW)) {
        if (exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) {
            return false;
        }
        if (GetWindow(hwnd, GW_OWNER)) {
            return false;
        }
    }

    WCHAR className[64];
    if (GetClassNameW(hwnd, className, ARRAYSIZE(className))) {
        for (PCWSTR excluded : {L"Progman", L"WorkerW", L"Shell_TrayWnd",
                                L"Shell_SecondaryTrayWnd"}) {
            if (wcscmp(className, excluded) == 0) {
                return false;
            }
        }
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                        sizeof(cloaked))) &&
        cloaked) {
        if (!ShowHiddenWindow(hwnd, cloaked, filter)) {
            return false;
        }
        *hidden = true;
    }
    return true;
}

// The full path of the window's program, or empty.
std::wstring GetWindowProcessPath(HWND hwnd) {
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        return {};
    }
    WCHAR path[MAX_PATH];
    DWORD size = ARRAYSIZE(path);
    const bool gotPath =
        QueryFullProcessImageNameW(process, 0, path, &size) != FALSE;
    CloseHandle(process);
    return gotPath ? std::wstring(path, size) : std::wstring();
}

// Windhawk 1.7 runs the switcher as a 32-bit program on 64-bit Windows,
// where Windows reads its System32 paths from SysWOW64: 64-bit programs'
// files may be missing there or differ. Their System32 is reached as
// Sysnative then.
std::wstring NativeSystemPath(const std::wstring& path) {
    static const std::wstring windows = [] {
        BOOL wow64 = FALSE;
        WCHAR folder[MAX_PATH];
        if (!IsWow64Process(GetCurrentProcess(), &wow64) || !wow64 ||
            !GetSystemWindowsDirectoryW(folder, ARRAYSIZE(folder))) {
            return std::wstring();
        }
        return std::wstring(folder) + L"\\";
    }();
    constexpr std::wstring_view kSystem32 = L"System32\\";
    const size_t prefix = windows.size() + kSystem32.size();
    if (windows.empty() || path.size() <= prefix ||
        _wcsnicmp(path.c_str(), windows.c_str(), windows.size()) != 0 ||
        _wcsnicmp(path.c_str() + windows.size(), kSystem32.data(),
                  kSystem32.size()) != 0) {
        return path;
    }
    return windows + L"Sysnative\\" + path.substr(prefix);
}

// Whether the window belongs to one of the excluded apps, by process name or
// window class name.
bool IsExcludedApp(HWND hwnd, const std::vector<std::wstring>& excluded) {
    if (excluded.empty()) {
        return false;
    }

    WCHAR className[256];
    if (GetClassNameW(hwnd, className, ARRAYSIZE(className))) {
        const std::wstring name = ToLower(className);
        if (std::find(excluded.begin(), excluded.end(), name) !=
            excluded.end()) {
            return true;
        }
        // Packaged apps are hosted by ApplicationFrameHost.exe; the app's
        // own process owns the CoreWindow inside the frame.
        if (name == L"applicationframewindow") {
            if (HWND core = FindWindowExW(hwnd, nullptr,
                                          L"Windows.UI.Core.CoreWindow",
                                          nullptr)) {
                hwnd = core;
            }
        }
    }

    const std::wstring path = GetWindowProcessPath(hwnd);
    if (path.empty()) {
        return false;
    }
    const size_t slash = path.rfind(L'\\');
    const std::wstring name =
        ToLower(slash == std::wstring::npos ? path : path.substr(slash + 1));
    return std::find(excluded.begin(), excluded.end(), name) != excluded.end();
}

// The AppUserModelID the shell groups the window by, if the window has one
// of its own (packaged apps do).
std::wstring GetWindowAppId(HWND hwnd) {
    com_ptr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(store.put())))) {
        return {};
    }
    std::wstring appId;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(store->GetValue(kPKEY_AppUserModel_ID, &value)) &&
        value.vt == VT_LPWSTR && value.pwszVal) {
        appId = value.pwszVal;
    }
    PropVariantClear(&value);
    return appId;
}

// The app's name, as the Start menu or the file's description shows it.
std::wstring GetAppName(HWND hwnd) {
    const std::wstring appId = GetWindowAppId(hwnd);
    if (!appId.empty()) {
        com_ptr<IShellItem> app;
        LPWSTR name = nullptr;
        if (SUCCEEDED(SHCreateItemInKnownFolder(kFOLDERID_AppsFolder, 0,
                                                appId.c_str(),
                                                IID_PPV_ARGS(app.put()))) &&
            SUCCEEDED(app->GetDisplayName(SIGDN_NORMALDISPLAY, &name))) {
            std::wstring result = name;
            CoTaskMemFree(name);
            return result;
        }
    }

    const std::wstring path = NativeSystemPath(GetWindowProcessPath(hwnd));
    if (path.empty()) {
        return {};
    }
    com_ptr<IShellItem2> file;
    LPWSTR description = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr,
                                              IID_PPV_ARGS(file.put()))) &&
        SUCCEEDED(file->GetString(kPKEY_FileDescription, &description))) {
        std::wstring result = description;
        CoTaskMemFree(description);
        if (!result.empty()) {
            return result;
        }
    }
    // The file name, without the folder and the extension.
    const size_t slash = path.rfind(L'\\');
    std::wstring name =
        slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (const size_t dot = name.rfind(L'.'); dot != std::wstring::npos) {
        name.resize(dot);
    }
    return name;
}

// Bars and docks (YASB, WindowSill and similar) look like normal windows to
// the system. They're long and thin, and stay on top or sit outside the work
// area (the space reserved for app bars).
bool IsBarWindow(HWND hwnd) {
    RECT rect;
    if (IsIconic(hwnd) || !GetWindowRect(hwnd, &rect)) {
        return false;
    }
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST),
                         &info)) {
        return false;
    }
    const RECT& monitor = info.rcMonitor;
    const LONG width = rect.right - rect.left;
    const LONG height = rect.bottom - rect.top;
    const LONG monitorWidth = monitor.right - monitor.left;
    const LONG monitorHeight = monitor.bottom - monitor.top;
    const bool horizontal =
        width * 10 >= monitorWidth * 3 && height * 100 <= monitorHeight * 15;
    const bool vertical =
        height * 10 >= monitorHeight * 3 && width * 100 <= monitorWidth * 15;
    if (!horizontal && !vertical) {
        return false;
    }

    if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) {
        return true;
    }
    RECT inWorkArea;
    if (!IntersectRect(&inWorkArea, &rect, &info.rcWork)) {
        return true;
    }
    // Mostly outside the work area.
    const LONG visible = (inWorkArea.right - inWorkArea.left) *
                         (inWorkArea.bottom - inWorkArea.top);
    return visible * 2 < width * height;
}

// Window bounds in physical pixels. For minimized windows, the restored bounds.
bool GetWindowBounds(HWND hwnd, bool minimized, RECT* rect) {
    if (minimized) {
        WINDOWPLACEMENT placement{sizeof(placement)};
        if (!GetWindowPlacement(hwnd, &placement)) {
            return false;
        }
        // rcNormalPosition is in workspace coordinates.
        *rect = placement.rcNormalPosition;
        HMONITOR monitor = MonitorFromRect(rect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(info)};
        if (GetMonitorInfoW(monitor, &info)) {
            if (placement.flags & WPF_RESTORETOMAXIMIZED) {
                *rect = info.rcWork;
            } else if (!(GetWindowLongPtrW(hwnd, GWL_EXSTYLE) &
                         WS_EX_TOOLWINDOW)) {
                OffsetRect(rect, info.rcWork.left - info.rcMonitor.left,
                           info.rcWork.top - info.rcMonitor.top);
            }
        }
    } else if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                            rect, sizeof(*rect)))) {
        if (!GetWindowRect(hwnd, rect)) {
            return false;
        }
    }
    return rect->right - rect->left > 0 && rect->bottom - rect->top > 0;
}

HICON GetWindowIcon(HWND hwnd) {
    DWORD_PTR result = 0;
    for (WPARAM type : {(WPARAM)ICON_BIG, (WPARAM)ICON_SMALL2}) {
        if (SendMessageTimeoutW(hwnd, WM_GETICON, type, 0,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &result) &&
            result) {
            return (HICON)result;
        }
    }
    if (HICON icon = (HICON)GetClassLongPtrW(hwnd, GCLP_HICON)) {
        return icon;
    }
    return (HICON)GetClassLongPtrW(hwnd, GCLP_HICONSM);
}

////////////////////////////////////////////////////////////////////////////////
// Geometry.

struct Pose {
    float x = 0, y = 0, z = 0;  // Card center, relative to the screen center.
    float scale = 1;
    float angleY = 0;  // Turn around the vertical axis, in radians.
    float angleX = 0;  // Tilt around the horizontal axis, in radians.
    float angleZ = 0;  // Roll in the screen plane, in radians.
    float opacity = 1;
    float brightness = 1;
    float highlight = 0;  // Selection outline, used by the grid.
    float squeeze = 1;    // Height, on top of the scale (cube faces).
};

Pose LerpPose(const Pose& a, const Pose& b, float t) {
    return {Lerp(a.x, b.x, t),
            Lerp(a.y, b.y, t),
            Lerp(a.z, b.z, t),
            Lerp(a.scale, b.scale, t),
            Lerp(a.angleY, b.angleY, t),
            Lerp(a.angleX, b.angleX, t),
            Lerp(a.angleZ, b.angleZ, t),
            Lerp(a.opacity, b.opacity, t),
            Lerp(a.brightness, b.brightness, t),
            Lerp(a.highlight, b.highlight, t),
            Lerp(a.squeeze, b.squeeze, t)};
}

// Corners in order: top-left, top-right, bottom-right, bottom-left.
struct Quad {
    D2D1_POINT_2F p[4];
};

bool QuadContains(const Quad& quad, D2D1_POINT_2F pt) {
    bool hasPositive = false;
    bool hasNegative = false;
    for (int i = 0; i < 4; i++) {
        const D2D1_POINT_2F& a = quad.p[i];
        const D2D1_POINT_2F& b = quad.p[(i + 1) % 4];
        const float cross =
            (b.x - a.x) * (pt.y - a.y) - (b.y - a.y) * (pt.x - a.x);
        hasPositive |= cross > 0;
        hasNegative |= cross < 0;
    }
    return !(hasPositive && hasNegative);
}

// Projective transform mapping the (0,0)-(width,height) rectangle onto a quad
// (Heckbert's square-to-quad mapping), as a row-vector 4x4 matrix for D2D.
D2D1_MATRIX_4X4_F RectToQuadMatrix(float width, float height, const Quad& q) {
    const float x0 = q.p[0].x, y0 = q.p[0].y;
    const float x1 = q.p[1].x, y1 = q.p[1].y;
    const float x2 = q.p[2].x, y2 = q.p[2].y;
    const float x3 = q.p[3].x, y3 = q.p[3].y;

    const float sx = x0 - x1 + x2 - x3;
    const float sy = y0 - y1 + y2 - y3;

    float a, b, d, e, g, h;
    if (std::fabs(sx) < 1e-3f && std::fabs(sy) < 1e-3f) {
        a = x1 - x0;
        b = x3 - x0;
        d = y1 - y0;
        e = y3 - y0;
        g = 0;
        h = 0;
    } else {
        const float dx1 = x1 - x2, dx2 = x3 - x2;
        const float dy1 = y1 - y2, dy2 = y3 - y2;
        float den = dx1 * dy2 - dx2 * dy1;
        if (std::fabs(den) < 1e-6f) {
            den = den < 0 ? -1e-6f : 1e-6f;
        }
        g = (sx * dy2 - dx2 * sy) / den;
        h = (dx1 * sy - sx * dy1) / den;
        a = x1 - x0 + g * x1;
        b = x3 - x0 + h * x3;
        d = y1 - y0 + g * y1;
        e = y3 - y0 + h * y3;
    }

    D2D1_MATRIX_4X4_F m{};
    m._11 = a / width;
    m._12 = d / width;
    m._14 = g / width;
    m._21 = b / height;
    m._22 = e / height;
    m._24 = h / height;
    m._33 = 1;
    m._41 = x0;
    m._42 = y0;
    m._44 = 1;
    return m;
}

float EaseOutQuart(float t) {
    const float u = 1 - t;
    return 1 - u * u * u * u;
}

float EaseInOutCubic(float t) {
    const float u = -2 * t + 2;
    return t < 0.5f ? 4 * t * t * t : 1 - u * u * u / 2;
}

struct Tween {
    float from = 0;
    float to = 0;
    double start = 0;
    double duration = 0;
    bool easeInOut = false;

    float Progress(double now) const {
        if (duration <= 0) {
            return 1;
        }
        return (float)std::clamp((now - start) / duration, 0.0, 1.0);
    }
    float Value(double now) const {
        const float p = Progress(now);
        return Lerp(from, to, easeInOut ? EaseInOutCubic(p) : EaseOutQuart(p));
    }
    bool Done(double now) const { return Progress(now) >= 1; }
};

// The highlight accent color: honors explicit altTabAccentColor preset, otherwise active theme / Windows accent.
D2D1_COLOR_F GetAccentColor() {
    std::wstring custom = AppStringSetting::make(L"altTabAccentColor").get();
    int cr = 0, cg = 0, cb = 0;
    if (!custom.empty() && _wcsicmp(custom.c_str(), L"theme") != 0 &&
        swscanf_s(custom.c_str(), L"%d %d %d", &cr, &cg, &cb) == 3) {
        return D2D1::ColorF(std::clamp(cr, 0, 255) / 255.0f,
                            std::clamp(cg, 0, 255) / 255.0f,
                            std::clamp(cb, 0, 255) / 255.0f);
    }
    if (AppGetIntSetting(L"syncWindowsTheme") == 0) {
        NexusTheme::ThemeColors th = NexusTheme::GetTheme(g_theme.load());
        // If Graphite/Neutral theme, keep crisp clean cobalt/sky tint
        if (g_theme.load() == 6) return D2D1::ColorF(0.32f, 0.72f, 1.0f);
        return th.accent;
    }
    DWORD color = 0;
    BOOL opaque = FALSE;
    if (FAILED(DwmGetColorizationColor(&color, &opaque))) {
        return D2D1::ColorF(0.30f, 0.76f, 1.0f);
    }
    return D2D1::ColorF(((color >> 16) & 0xff) / 255.0f,
                        ((color >> 8) & 0xff) / 255.0f, (color & 0xff) / 255.0f);
}

// The accent color, light enough to stand out on the switcher's dark panels
// and slices: a dark accent is brightened, keeping its hue, and a black or
// gray one (Windows allows a black accent) becomes a light gray.
D2D1_COLOR_F VisibleAccent(D2D1_COLOR_F color) {
    const float luminance =
        0.2126f * color.r + 0.7152f * color.g + 0.0722f * color.b;
    if (luminance >= 0.3f) {
        return color;
    }
    const float high = std::max({color.r, color.g, color.b});
    const float low = std::min({color.r, color.g, color.b});
    if (high - low < 0.12f) {
        // Not white: white icons would get lost on it.
        return D2D1::ColorF(0.74f, 0.74f, 0.76f);
    }
    const float scale = 0.85f / high;
    return D2D1::ColorF(color.r * scale, color.g * scale, color.b * scale);
}

////////////////////////////////////////////////////////////////////////////////
// The switcher (UI thread).

// The GPU the monitor is connected to, and optionally its output for that
// monitor, from the given DXGI factory or a new one. On laptops with two
// GPUs, rendering on the other one means every frame is copied between them.
com_ptr<IDXGIAdapter1> FindMonitorAdapter(
    HMONITOR monitor,
    com_ptr<IDXGIOutput>* monitorOutput = nullptr,
    IDXGIFactory1* factory = nullptr) {
    com_ptr<IDXGIFactory1> newFactory;
    if (!monitor) {
        return nullptr;
    }
    if (!factory) {
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(newFactory.put())))) {
            return nullptr;
        }
        factory = newFactory.get();
    }
    com_ptr<IDXGIAdapter1> adapter;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, adapter.put()));
         i++) {
        com_ptr<IDXGIOutput> output;
        for (UINT j = 0; SUCCEEDED(adapter->EnumOutputs(j, output.put()));
             j++) {
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                if (monitorOutput) {
                    *monitorOutput = output;
                }
                return adapter;
            }
            output = nullptr;
        }
        adapter = nullptr;
    }
    return nullptr;
}

bool GetMonitorAdapterLuid(HMONITOR monitor, LUID* luid) {
    com_ptr<IDXGIAdapter1> adapter = FindMonitorAdapter(monitor);
    DXGI_ADAPTER_DESC1 desc;
    if (!adapter || FAILED(adapter->GetDesc1(&desc))) {
        return false;
    }
    *luid = desc.AdapterLuid;
    return true;
}

// Whether Windows shows the monitor in HDR ("Use HDR" is on for it). The
// factory must be current (see UpdateHdr): one keeps what it saw when made.
bool IsHdrMonitor(HMONITOR monitor, IDXGIFactory1* factory) {
    com_ptr<IDXGIOutput> output;
    if (!FindMonitorAdapter(monitor, &output, factory) || !output) {
        return false;
    }
    auto output6 = output.try_as<IDXGIOutput6>();
    DXGI_OUTPUT_DESC1 desc;
    return output6 && SUCCEEDED(output6->GetDesc1(&desc)) &&
           desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
}

// The brightness Windows gives SDR content on an HDR monitor (its "SDR
// content brightness"), in scRGB: 1 is 80 nits.
float GetSdrWhiteLevel(HMONITOR monitor) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (!GetMonitorInfoW(monitor, &info) ||
        GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount,
                                    &modeCount) != ERROR_SUCCESS) {
        return 1;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                           &modeCount, modes.data(),
                           nullptr) != ERROR_SUCCESS) {
        return 1;
    }
    for (UINT32 i = 0; i < pathCount; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) {
            continue;
        }
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS &&
            white.SDRWhiteLevel > 0) {
            // In thousandths of 80 nits.
            return white.SDRWhiteLevel / 1000.0f;
        }
        break;
    }
    return 1;
}

// Whether the window is full screen like a game or a video: it covers its
// whole monitor, and has no frame and isn't maximized (a maximized window's
// frame goes past its monitor's edges too, e.g. with the taskbar hidden).
// Also which monitor.
bool IsFullScreenWindow(HWND hwnd, HMONITOR* monitor = nullptr) {
    if (!hwnd || IsZoomed(hwnd) ||
        (GetWindowLongPtrW(hwnd, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME))) {
        return false;
    }
    HMONITOR windowMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(info)};
    RECT rect;
    if (!windowMonitor || !GetMonitorInfoW(windowMonitor, &info) ||
        !GetWindowRect(hwnd, &rect) || rect.left > info.rcMonitor.left ||
        rect.top > info.rcMonitor.top || rect.right < info.rcMonitor.right ||
        rect.bottom < info.rcMonitor.bottom) {
        return false;
    }
    if (monitor) {
        *monitor = windowMonitor;
    }
    return true;
}

// Sets a color matrix effect to scale * value + offset on the colors.
void SetColorMatrix(ID2D1Effect* effect, float scale, float offset) {
    effect->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX,
                     D2D1::Matrix5x4F(scale, 0, 0, 0,  //
                                      0, scale, 0, 0,  //
                                      0, 0, scale, 0,  //
                                      0, 0, 0, 1,      //
                                      offset, offset, offset, 0));
}

// Sets a gamma transfer effect to amplitude * value ^ exponent + offset on
// the colors.
void SetGammaTransfer(ID2D1Effect* effect,
                      float amplitude,
                      float exponent,
                      float offset) {
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_RED_AMPLITUDE, amplitude);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_RED_EXPONENT, exponent);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_RED_OFFSET, offset);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_GREEN_AMPLITUDE, amplitude);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_GREEN_EXPONENT, exponent);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_GREEN_OFFSET, offset);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_BLUE_AMPLITUDE, amplitude);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_BLUE_EXPONENT, exponent);
    effect->SetValue(D2D1_GAMMATRANSFER_PROP_BLUE_OFFSET, offset);
}

struct EffectChain {
    com_ptr<ID2D1Effect> transform;
    com_ptr<ID2D1Effect> color;
    com_ptr<ID2D1Effect> shadow;
    ID2D1Image* input = nullptr;
};

struct Item {
    HWND hwnd = nullptr;
    DWORD processId = 0;
    std::wstring exeName;
    std::wstring title;
    RECT rect{};
    bool minimized = false;
    // Not on the screen: on another virtual desktop, or hidden by a window
    // manager (see WindowFilter).
    bool hidden = false;
    com_ptr<ID2D1Bitmap1> icon;
    com_ptr<ID2D1Bitmap1> placeholder;

    // Minimized and hidden windows can't be captured directly. Their DWM
    // thumbnail (the last content, as in the taskbar previews) is shown in a
    // proxy window out of sight (see ProxyPlace), which is captured instead.
    HWND proxy = nullptr;
    HTHUMBNAIL thumbnail = nullptr;

    wgc::GraphicsCaptureItem captureItem{nullptr};
    wgc::Direct3D11CaptureFramePool framePool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::SizeInt32 poolSize{};
    com_ptr<ID3D11Texture2D> texture;
    com_ptr<ID2D1Bitmap1> content;

    // While an item wraps from the front to the back of the stack, it's drawn
    // twice (flying out, and fading in at the back), so it needs two chains.
    EffectChain chains[2];

    // Title for the panel styles.
    com_ptr<IDWriteTextLayout> label;
    float labelWidth = 0;

    // When the window was asked to close (see CloseItem), or 0.
    double closeRequestedAt = 0;

    // The pose it was last drawn with, and the one it slides from after
    // another window closed (see RemoveClosedItems).
    Pose lastPose;
    bool hasLastPose = false;
    Pose slideFrom;
    bool slides = false;

    // Window grouping (Task 2): windows of the same process can be stacked.
    bool isGroup = false;
    bool expandedGroup = false;
    std::vector<std::unique_ptr<Item>> groupMembers; // additional windows in stack

    float Width() const { return (float)(rect.right - rect.left); }
    float Height() const { return (float)(rect.bottom - rect.top); }
};

// Where a proxy window is put. Some PCs refuse to capture it off-screen
// (#6179), so it's then put almost entirely past an outer edge of the
// switcher's monitor, with one row or column of pixels on it, under every
// window (and the taskbar, at the bottom).
enum class ProxyPlace { OffScreen, MonitorEdge };

struct DrawEntry {
    Item* item;
    int chain;
    Pose pose;
    float order;  // Larger is farther away, drawn first.
    Quad quad;
};

struct GroupBadge {
    int itemIndex = -1;
    D2D1_RECT_F rect{};
    float radius = 0;
    int totalCount = 0;
    float alpha = 1.0f;

    bool Contains(D2D1_POINT_2F point) const {
        return radius > 0 && point.x >= rect.left && point.x <= rect.right &&
               point.y >= rect.top && point.y <= rect.bottom;
    }
};

struct CloseButton {
    D2D1_POINT_2F center{};
    float radius = 0;

    bool Contains(D2D1_POINT_2F point) const {
        const float dx = point.x - center.x;
        const float dy = point.y - center.y;
        const float hitR = radius + 4.5f;
        return radius > 0 && dx * dx + dy * dy <= hitR * hitR;
    }
};

class Switcher {
   public:
    bool CreateOverlay();
    void Activate();
    void Run();
    void Shutdown();

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

   private:
    enum class State { Idle, Pending, Open, Closing };

    void Deactivate();
    void PublishState();
    void UpdateHotkeys();
    bool CreateDeviceResources(HMONITOR monitor);
    void ReleaseDeviceResources();
    bool DeviceRemoved() const;
    void RecreateDevice(HMONITOR monitor);
    void MoveDeviceToMonitor();
    void HandleDeviceLost();
    void UpdateFrameRate();
    void UpdateHdr();
    void StopRestoreCheck();
    void CheckRestored();
    bool EnsureSwapChain(UINT width, UINT height);

    void OnHotkey(WPARAM flags);
    void OnStart(WPARAM flags);
    void OnStep(int step);
    void OnCommit(int index);
    bool ExpandGroup(int index);
    void OpenGroupPanel(int index);
    void CloseGroupMember(int groupIndex, int memberSlot);
    void RebuildGroupPanelLayout();
    void DrawGroupBadges(float t);
    void DrawGroupPanel(float t);
    void OnCancel();
    void OnClick(POINT pt);
    void OnMiddleClick(POINT pt);
    int HitTest(D2D1_POINT_2F point, CloseButton* button) const;
    CloseButton CloseButtonForQuad(const Quad& quad) const;
    CloseButton CloseButtonForCell(const D2D1_RECT_F& cell) const;
    void MoveTargetTo(int index);
    void CloseItem(int index);
    void RemoveClosedItems(double now);
    void UpdateHover();
    void DrawCloseButton(float t);

    std::vector<std::pair<HWND, bool>> FindWindows(bool allMonitors) const;
    std::unique_ptr<Item> MakeItem(HWND hwnd, bool hidden);
    void CollectWindows();
    void OnToggleMonitors();
    bool FindEdgeProxyRect(SIZE size, RECT* rect) const;
    bool CreateProxy(Item& item, ProxyPlace place);
    void StartCaptures();
    void StartCaptures(const std::vector<Item*>& items);
    bool FirstFramesReady();
    void StartCapture(Item& item);
    bool TryCapture(Item& item, HWND source);
    wgdx::DirectXPixelFormat CaptureFormat() const;
    void StopCapture(Item& item);
    HRESULT CreateFrameTexture(UINT width,
                               UINT height,
                               com_ptr<ID3D11Texture2D>& texture,
                               com_ptr<ID2D1Bitmap1>& bitmap);
    HRESULT ConvertHdrFrame(Item& item, UINT width, UINT height);
    bool PollFrames(Item& item);
    void Teardown();

    void TakeFocus();
    void ShowOverlay();
    void HideOverlay();
    void ShowBackdrop();
    void SetBackdropOpacity(float opacity);
    void HideBackdrop();
    bool HoldReleased(double now);
    void BeginClose(bool commit);
    void FinishClose();
    void EndSession();
    void ActivateWindow(HWND hwnd);
    HWND CommitTarget() const;

    void ComputeLayout();
    Pose FlatPose(const Item& item) const;
    Pose LayoutPose(const Item& item, int index, float rel) const;
    Quad Project(const Pose& pose, float width, float height) const;
    void BuildDrawList(float t);

    void RenderFrame();
    void DrawCard(const DrawEntry& entry, float t);
    float FloorScreenY() const;
    void DrawFloor(float cover);
    void DrawReflections(float t);
    bool EnsureTitleLayout(int index, float fontSize);
    void DrawTitle(float t);
    void DrawCaption(float t);
    void ComputePanelLayout();
    D2D1_RECT_F SelectionCell(float* opacity) const;
    void DrawPanelBack(float t);
    void DrawPanelFront(float t);
    void ComputeRadialLayout();
    float RadialAngle(int index) const;
    float RadialSelection(int index) const;
    float RingScale() const;
    D2D1::Matrix3x2F SliceTransform(int index) const;
    int RadialSliceAt(D2D1_POINT_2F point) const;
    CloseButton CloseButtonForSlice(int index) const;
    void UpdateRadialStick();
    void WatchRawMouse(bool on);
    void OnRawInput(HRAWINPUT handle);
    void DrawRadialBack(float t);
    void DrawRadialFront(float t);
    bool EnsureRadialTexts(int index);
    bool EnsureLabelFormat();
    void DrawLabel(Item& item,
                   const D2D1_RECT_F& rect,
                   bool centered,
                   D2D1_COLOR_F color);
    bool EnsureChain(EffectChain& chain);

    com_ptr<ID2D1Bitmap1> GetIconBitmap(HWND hwnd);
    void LookUpAppNames(const std::vector<HWND>& windows);
    void RefreshIcons();
    com_ptr<IWICBitmap> ReadIconPixels(HICON icon);
    com_ptr<IWICBitmap> ReadAppIconPixels(HWND hwnd);
    com_ptr<IWICBitmap> ReadIconPixelsAt(HICON icon, int size);
    com_ptr<IWICBitmap> ReadLargeIconPixels(HWND hwnd, HICON icon);
    int LargeIconPixels() const;
    bool LoadLargeIcons(const std::vector<HWND>& windows,
                        double deadline = HUGE_VAL);
    void LoadSessionLargeIcons(double budget);
    bool AnyShortcutStyle(bool (*test)(AnimationStyle)) const;
    com_ptr<ID2D1Bitmap1> CreateIconBitmap(IWICBitmap* pixels);
    com_ptr<ID2D1Bitmap1> CreatePlaceholder(const Item& item);
    com_ptr<ID2D1Bitmap1> CreateTargetBitmap(
        UINT width,
        UINT height,
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM);
    com_ptr<ID2D1Bitmap1> DecodeWallpaper(const std::wstring& path,
                                          UINT width,
                                          UINT height,
                                          DESKTOP_WALLPAPER_POSITION position,
                                          D2D1_RECT_F* rect);
    com_ptr<ID2D1Bitmap1> CreateMica(ID2D1Bitmap1* wallpaper,
                                     UINT width,
                                     UINT height,
                                     bool light);
    void UpdateBackground();

    int SelectedIndex() const;

    Settings m_settings{};
    HWND m_hwnd = nullptr;

    // Device resources.
    com_ptr<ID3D11Device> m_d3dDevice;
    com_ptr<ID3D11DeviceContext> m_d3dContext;
    com_ptr<IDXGIDevice> m_dxgiDevice;
    wgd3d::IDirect3DDevice m_captureDevice{nullptr};
    com_ptr<ID2D1Factory1> m_d2dFactory;
    com_ptr<ID2D1Device> m_d2dDevice;
    com_ptr<ID2D1DeviceContext> m_ctx;
    com_ptr<IDCompositionDevice> m_dcompDevice;
    com_ptr<IDCompositionTarget> m_dcompTarget;
    com_ptr<IDCompositionVisual> m_dcompVisual;
    com_ptr<IDXGISwapChain1> m_swapChain;
    com_ptr<ID2D1Bitmap1> m_targetBitmap;
    com_ptr<ID2D1SolidColorBrush> m_brush;
    com_ptr<IDWriteFactory> m_dwriteFactory;
    com_ptr<IDWriteTextFormat> m_titleFormat;
    com_ptr<IDWriteTextFormat> m_badgeFormat;
    com_ptr<IDWriteTextFormat> m_groupLabelFormat;
    com_ptr<IWICImagingFactory> m_wicFactory;
    UINT m_swapWidth = 0;
    UINT m_swapHeight = 0;
    bool m_borderlessRequested = false;
    // The GPU the device was created on.
    LUID m_adapterLuid{};
    // The monitor whose GPU was last compared with it.
    HMONITOR m_checkedMonitor = nullptr;
    // Signaled when the device is lost (e.g. a graphics driver update), so
    // it's recreated right away instead of at the next Alt+Tab.
    HANDLE m_deviceRemovedEvent = nullptr;
    DWORD m_deviceRemovedCookie = 0;
    // The frame rate limit (see RenderFrame): the time between frames (0 if
    // the refresh rate is unknown), the time between refreshes, and when the
    // next frame is due.
    double m_frameInterval = 0;
    double m_refreshInterval = 1.0 / 60;
    double m_nextFrameAt = 0;
    // Waits for the next frame (see UpdateFrameRate).
    HANDLE m_frameTimer = nullptr;
    // The refresh rate and frame rate last logged, so a change (another
    // monitor, new settings) is logged once.
    double m_loggedRefresh = 0;
    double m_loggedFrameInterval = 0;
    // The last frame's result, so a repeating error is logged once.
    HRESULT m_lastRenderError = S_OK;

    // HDR (see UpdateHdr): the session's monitor shows HDR, and its white for
    // SDR content in scRGB (1 is 80 nits). The swap chain is in scRGB, unless
    // that failed (see m_hdrFailed).
    bool m_hdr = false;
    float m_sdrWhite = 1;
    bool m_swapHdr = false;
    // Set when HDR couldn't be set up; cleared with a new device or new
    // settings, so a device lost at that moment (a driver update) doesn't
    // turn HDR off for good.
    bool m_hdrFailed = false;
    // Tells whether the switcher's monitor shows HDR (see UpdateHdr).
    com_ptr<IDXGIFactory1> m_hdrFactory;
    // HDR: the frame drawn in SDR's terms, the texture every captured frame
    // goes through, and the effects (see UpdateHdr) turning a captured frame
    // (scRGB) into SDR's terms (scaled and clamped, lifted, encoded) and the
    // drawn frame back into scRGB (lifted, decoded).
    com_ptr<ID2D1Bitmap1> m_sceneBitmap;
    com_ptr<ID3D11Texture2D> m_hdrFrameTexture;
    com_ptr<ID2D1Bitmap1> m_hdrFrame;
    com_ptr<ID2D1Effect> m_clampScRgb;
    com_ptr<ID2D1Effect> m_liftScRgb;
    com_ptr<ID2D1Effect> m_fromScRgb;
    com_ptr<ID2D1Effect> m_liftScene;
    com_ptr<ID2D1Effect> m_toScRgb;

    // A minimized window being switched to, checked until it's restored (see
    // CheckRestored).
    HWND m_restoreWnd = nullptr;
    int m_restoreTries = 0;

    // Window icons, kept across sessions (see GetIconBitmap). The pixels are
    // null for windows without an icon. They're kept when the device changes;
    // only the bitmap belongs to the device, and is made again from them.
    struct CachedIcon {
        HICON source = nullptr;  // The window icon it was made from, if any.
        com_ptr<IWICBitmap> pixels;
        com_ptr<ID2D1Bitmap1> bitmap;
        // The size (pixels) its large version was looked for at (see
        // LoadLargeIcons), 0 before; the pixels are that version when it was
        // found.
        int largeSize = 0;
    };
    std::unordered_map<HWND, CachedIcon> m_iconCache;
    // The session's windows still miss large icons (see
    // LoadSessionLargeIcons).
    bool m_largeIconsPending = false;

    // Background.
    com_ptr<ID2D1Bitmap1> m_background;
    std::wstring m_backgroundKey;
    // The live desktop background: a window right under the overlay, showing
    // the desktop's windows through DWM thumbnails (see ShowBackdrop).
    HWND m_backdrop = nullptr;
    std::vector<HTHUMBNAIL> m_desktopThumbnails;
    BYTE m_backdropOpacity = 0;

    // Session.
    State m_state = State::Idle;
    std::vector<std::unique_ptr<Item>> m_items;
    // Closed windows, shrinking and fading out where they were.
    struct ClosingItem {
        std::unique_ptr<Item> item;
        double start;
    };
    std::vector<ClosingItem> m_closingItems;
    // When the remaining windows started sliding to their new places.
    double m_slideStart = 0;
    std::vector<DrawEntry> m_drawList;
    RECT m_monitor{};
    HMONITOR m_monitorHandle = nullptr;
    // The session shows the windows of every monitor, although the setting
    // asks for the switcher's one only (see OnToggleMonitors).
    bool m_allMonitors = false;
    // Monitor DPI / 96, for text sizes.
    float m_dpiScale = 1;
    double m_showAt = 0;
    // Captures start once the show delay has passed. The overlay is shown
    // when their first frames arrived, or at this time at the latest.
    bool m_capturing = false;
    double m_captureDeadline = 0;
    // Proxies were last captured at the monitor's edge only (see ProxyPlace),
    // so that's tried first.
    bool m_edgeProxies = false;
    double m_lastFrame = 0;
    double m_altReleasedAt = 0;
    Tween m_open;
    bool m_commit = false;
    // The chosen window was activated when the closing animation started.
    bool m_activatedEarly = false;
    // The shortcut that opened the session, whose style it uses.
    Shortcut m_sessionShortcut = Shortcut::AltTab;
    // Which hidden windows the session shows, and the virtual desktop
    // manager it asks (only when some are shown).
    WindowFilter m_filter;
    com_ptr<IVirtualDesktopManager> m_desktops;
    bool m_selectedOnTopWhenFlat = false;
    // The switcher took the keyboard focus (sessions started from the hotkey,
    // see TakeFocus).
    HWND m_focusWnd = nullptr;
    bool m_hasFocus = false;
    HWND m_previousForeground = nullptr;
    long long m_target = 0;  // Index of the front item, not wrapped.
    double m_scroll = 0;     // Animated towards m_target.
    double m_velocity = 0;
    int m_wheelRemainder = 0;
    // Win+Ctrl+Tab is registered as a hotkey (see UpdateHotkeys).
    bool m_hotkeysRegistered = false;
    int m_titleIndex = -1;
    com_ptr<IDWriteTextLayout> m_titleLayout;
    // The item under the mouse, which shows a close button (see UpdateHover).
    int m_hoverIndex = -1;
    CloseButton m_hoverButton;
    bool m_hoverOnButton = false;
    int m_hoverBadgeIndex = -1;
    std::vector<GroupBadge> m_groupBadges;
    int m_groupPanelIndex = -1;
    int m_groupPanelHover = -1;
    bool m_groupPanelHoverClose = false;
    D2D1_RECT_F m_groupPanelRect{};
    std::vector<D2D1_RECT_F> m_groupMemberRects;
    std::vector<CloseButton> m_groupMemberCloseBtns;
    HWND m_commitHwnd = nullptr;
    // What the last presented frame showed. A frame that would look the same
    // isn't drawn (see RenderFrame).
    struct FrameKey {
        float t;
        float slide;
        double scroll;
        size_t items;
        int closeRequests;
        int hoverIndex;
        bool hoverOnButton;
        int hoverBadgeIndex;
        int groupPanelIndex;
        int groupPanelHover;
        bool groupPanelHoverClose;
        float stickX;
        float stickY;
        bool operator==(const FrameKey&) const = default;
    };
    FrameKey m_lastFrameKey{};
    // The next frame is drawn even if the key is the same (new layout,
    // settings or swap chain).
    bool m_redraw = true;
    // The accent color, read once per session (see ShowOverlay).
    D2D1_COLOR_F m_accent{};

    // Layout, in pixels.
    float m_width = 0, m_height = 0;
    float m_focal = 0;
    float m_boxWidth = 0, m_boxHeight = 0;
    float m_frontX = 0, m_frontY = 0;
    float m_stepX = 0, m_stepY = 0, m_stepZ = 0;
    int m_gridColumns = 1, m_gridRows = 1;
    // iTab styles: the floor the windows stand on, from the screen center.
    float m_floorY = 0;
    // iTab styles: the fading of the reflections, the light on the black
    // floor, the app names under the titles (kept across sessions, like the
    // icons) and the caption's second line.
    com_ptr<ID2D1LinearGradientBrush> m_reflectionFade;
    com_ptr<ID2D1RadialGradientBrush> m_floorLight;
    std::unordered_map<HWND, std::wstring> m_appNames;
    com_ptr<IDWriteTextFormat> m_appNameFormat;
    com_ptr<IDWriteTextLayout> m_appNameLayout;

    // Panel styles: each window's cell and the parts inside it, the panel
    // around them, and the classic style's title box.
    std::vector<D2D1_RECT_F> m_cells;
    std::vector<D2D1_RECT_F> m_thumbnails;
    std::vector<D2D1_RECT_F> m_iconRects;
    std::vector<D2D1_RECT_F> m_labelRects;
    D2D1_RECT_F m_panel{};
    D2D1_RECT_F m_caption{};
    float m_labelFontSize = 0;
    com_ptr<IDWriteTextFormat> m_labelFormat;

    // Radial style (see ComputeRadialLayout): the wheel's outer and inner
    // radius, the gap between its slices, the angle of each slice, the size
    // of their icons, and the radius of the disk in the middle. One slice's
    // shape, pointing right from the center, is turned into each place; the
    // pointer runs around the disk to the selected slice.
    float m_ringOuter = 0, m_ringInner = 0, m_ringGap = 0;
    float m_ringSpan = 0, m_ringIcon = 0, m_ringDisk = 0;
    com_ptr<ID2D1PathGeometry> m_sliceShape;
    com_ptr<ID2D1PathGeometry> m_pointerShape;
    com_ptr<ID2D1PathGeometry> m_stickShape;
    com_ptr<ID2D1StrokeStyle> m_roundStroke;
    com_ptr<ID2D1RadialGradientBrush> m_diskFill;
    // The opening of the last frame, which turns and grows the wheel.
    float m_ringOpen = 0;
    // The mouse stick (see UpdateRadialStick): the cursor's last position,
    // and the motion since the session opened or Tab was last pressed, as a
    // direction (limited in length) and in full.
    POINT m_stickCursor{};
    bool m_stickCursorKnown = false;
    float m_stickX = 0, m_stickY = 0;
    float m_stickMoveX = 0, m_stickMoveY = 0;
    // The mouse's own motion since the last frame (raw input, see
    // WatchRawMouse), which goes on where the cursor stops at the screen's
    // edges.
    bool m_rawMouse = false;
    float m_rawX = 0, m_rawY = 0;
    // The app's name and the title in the middle of the wheel, laid out for
    // the item at m_ringTextIndex.
    int m_ringTextIndex = -1;
    com_ptr<IDWriteTextFormat> m_ringNameFormat;
    com_ptr<IDWriteTextFormat> m_ringTitleFormat;
    com_ptr<IDWriteTextLayout> m_ringNameLayout;
    com_ptr<IDWriteTextLayout> m_ringTitleLayout;
};

Switcher* g_switcher;

LRESULT CALLBACK OverlayWndProc(HWND hwnd,
                                UINT msg,
                                WPARAM wParam,
                                LPARAM lParam) {
    if (g_switcher) {
        return g_switcher->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// The helper windows (proxies, the backdrop and the focus window) draw
// nothing themselves, and only the switcher destroys them: Alt+F4 while the
// focus window is in front (see TakeFocus) mustn't.
LRESULT CALLBACK HelperWndProc(HWND hwnd,
                               UINT msg,
                               WPARAM wParam,
                               LPARAM lParam) {
    if (msg == WM_CLOSE) {
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Creates the overlay window only. It's quick, so the mod finishes loading
// right away; the graphics devices are created afterwards, in Activate.
bool Switcher::CreateOverlay() {
    m_settings = LoadSettings();
    g_takeOver = m_settings.altTabStyle != AnimationStyle::Native;
    ApplyShortcutSettings(m_settings);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = g_module;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayClassName;
    if (!RegisterClassExW(&wc)) {
        AppLog(L"RegisterClassEx failed: %u", GetLastError());
        return false;
    }

    // The helper windows' class (see HelperWndProc).
    WNDCLASSEXW proxyClass{sizeof(proxyClass)};
    proxyClass.lpfnWndProc = HelperWndProc;
    proxyClass.hInstance = g_module;
    proxyClass.lpszClassName = kProxyClassName;
    if (!RegisterClassExW(&proxyClass)) {
        AppLog(L"RegisterClassEx failed: %u", GetLastError());
    }

    m_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
                                 WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
                             kOverlayClassName, kOverlayTitleIdle, WS_POPUP, 0,
                             0, 0, 0, nullptr, nullptr, g_module, nullptr);
    if (!m_hwnd) {
        AppLog(L"CreateWindowEx failed: %u", GetLastError());
        return false;
    }
    g_overlayWnd = m_hwnd;

    // Explorer posts the hotkey message. Allow it even if this process runs
    // at a higher integrity level than explorer.
    ChangeWindowMessageFilterEx(m_hwnd, g_hotkeyMessage, MSGFLT_ALLOW,
                                nullptr);

    BOOL disableTransitions = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
                          &disableTransitions, sizeof(disableTransitions));
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners,
                          sizeof(corners));

    // Like the proxies, it only hosts DWM thumbnails. Without it, the live
    // desktop background falls back to the wallpaper.
    m_backdrop = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
                                     WS_EX_NOACTIVATE |
                                     WS_EX_NOREDIRECTIONBITMAP,
                                 kProxyClassName, L"", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, g_module, nullptr);
    if (m_backdrop) {
        DwmSetWindowAttribute(m_backdrop, DWMWA_TRANSITIONS_FORCEDISABLED,
                              &disableTransitions, sizeof(disableTransitions));
        DwmSetWindowAttribute(m_backdrop, DWMWA_WINDOW_CORNER_PREFERENCE,
                              &corners, sizeof(corners));
    } else {
        AppLog(L"CreateWindowEx failed for the backdrop: %u", GetLastError());
    }

    // Takes the keyboard focus when needed (see TakeFocus). It draws nothing.
    m_focusWnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP,
                                 kProxyClassName, L"", WS_POPUP, 0, 0, 1, 1,
                                 nullptr, nullptr, g_module, nullptr);
    if (!m_focusWnd) {
        AppLog(L"CreateWindowEx failed for the focus window: %u",
               GetLastError());
    }
    return true;
}

// Gets ready to take over Alt+Tab. With the native style, nothing is created.
void Switcher::Activate() {
    if (!g_takeOver || m_d3dDevice) {
        PublishState();
        return;
    }

    if (!CreateDeviceResources(
            MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY))) {
        // Alt+Tab isn't taken over, so the native switcher keeps working.
        // Tried again regularly (e.g. a graphics driver is being installed).
        ReleaseDeviceResources();
        SetTimer(m_hwnd, kDeviceRetryTimerId, kDeviceRetryMs, nullptr);
        PublishState();
        return;
    }
    KillTimer(m_hwnd, kDeviceRetryTimerId);

    if (!m_borderlessRequested) {
        m_borderlessRequested = true;
        // Unpackaged processes are granted borderless capture without a
        // prompt. Without it, Windows draws a yellow border around captured
        // windows.
        try {
            const auto status =
                wgc::GraphicsCaptureAccess::RequestAccessAsync(
                    wgc::GraphicsCaptureAccessKind::Borderless)
                    .get();
            if (status != winrt::Windows::Security::Authorization::
                              AppCapabilityAccess::AppCapabilityAccessStatus::
                                  Allowed) {
                AppLog(L"Borderless capture not allowed: %d", (int)status);
            }
        } catch (const winrt::hresult_error& e) {
            AppLog(L"RequestAccessAsync failed: 0x%08X", (UINT)e.code());
        }
    }

    g_ready = true;
    PublishState();
}

// Switched to the native style: let go of everything.
void Switcher::Deactivate() {
    EndSwitching();
    HideOverlay();
    Teardown();
    m_state = State::Idle;
    ReleaseDeviceResources();
    m_iconCache.clear();
    PublishState();
}

// Tells explorer, through the overlay's title, whether to hand the Alt+Tab
// hotkey over (see ForwardHotkey).
void Switcher::PublishState() {
    if (m_hwnd) {
        SetWindowTextW(m_hwnd, g_ready && g_takeOver ? kOverlayTitleReady
                                                     : kOverlayTitleIdle);
    }
    UpdateHotkeys();
}

// Registers Win+Ctrl+Tab (and with Shift) as hotkeys while it's turned on.
// Explorer has no hotkey for it, and the keyboard hook doesn't see the keys
// while an elevated window has the focus; hotkeys arrive in every case.
// Whenever the hook sees the keys, it swallows them first.
void Switcher::UpdateHotkeys() {
    const bool wanted = m_hwnd && g_ready && g_takeOver &&
                        (g_shortcuts & (1u << (int)Shortcut::WinCtrlTab));
    if (wanted == m_hotkeysRegistered) {
        return;
    }
    m_hotkeysRegistered = wanted;
    for (int shift = 0; shift < 2; shift++) {
        if (!wanted) {
            UnregisterHotKey(m_hwnd, shift);
        } else if (!RegisterHotKey(m_hwnd, shift,
                                   MOD_WIN | MOD_CONTROL |
                                       (shift ? MOD_SHIFT : 0),
                                   VK_TAB)) {
            AppLog(L"RegisterHotKey failed: %u", GetLastError());
        }
    }
}

bool Switcher::CreateDeviceResources(HMONITOR monitor) {
    // On the monitor's GPU when it's known, else on the default one.
    com_ptr<IDXGIAdapter1> adapter = FindMonitorAdapter(monitor);
    HRESULT hr = D3D11CreateDevice(
        adapter.get(),
        adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        m_d3dDevice.put(), nullptr, m_d3dContext.put());
    if (FAILED(hr) && adapter) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, m_d3dDevice.put(), nullptr,
                               m_d3dContext.put());
    }
    if (FAILED(hr)) {
        AppLog(L"D3D11CreateDevice failed: 0x%08X", (UINT)hr);
        return false;
    }

    if (auto device4 = m_d3dDevice.try_as<ID3D11Device4>()) {
        m_deviceRemovedEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (m_deviceRemovedEvent &&
            FAILED(device4->RegisterDeviceRemovedEvent(
                m_deviceRemovedEvent, &m_deviceRemovedCookie))) {
            CloseHandle(m_deviceRemovedEvent);
            m_deviceRemovedEvent = nullptr;
        }
    }

    // Capture frame pools use the device from their own threads.
    if (auto multithread = m_d3dDevice.try_as<ID3D11Multithread>()) {
        multithread->SetMultithreadProtected(TRUE);
    }

    m_dxgiDevice = m_d3dDevice.as<IDXGIDevice>();
    // At most one frame waits for the screen, so a key press shows on the
    // next one, and the last frames of the closing animation aren't dropped
    // when the overlay is hidden.
    if (auto device1 = m_dxgiDevice.try_as<IDXGIDevice1>()) {
        device1->SetMaximumFrameLatency(1);
    }
    com_ptr<IDXGIAdapter> deviceAdapter;
    DXGI_ADAPTER_DESC adapterDesc;
    if (SUCCEEDED(m_dxgiDevice->GetAdapter(deviceAdapter.put())) &&
        SUCCEEDED(deviceAdapter->GetDesc(&adapterDesc))) {
        m_adapterLuid = adapterDesc.AdapterLuid;
        AppLog(L"Rendering on %s", adapterDesc.Description);
    }

    auto createCaptureDevice =
        (CreateDirect3D11DeviceFromDXGIDevice_t)GetProcAddress(
            GetModuleHandleW(L"d3d11.dll"),
            "CreateDirect3D11DeviceFromDXGIDevice");
    if (!createCaptureDevice) {
        AppLog(L"CreateDirect3D11DeviceFromDXGIDevice not found");
        return false;
    }
    com_ptr<::IInspectable> inspectable;
    hr = createCaptureDevice(m_dxgiDevice.get(), inspectable.put());
    if (FAILED(hr)) {
        AppLog(L"CreateDirect3D11DeviceFromDXGIDevice failed: 0x%08X",
               (UINT)hr);
        return false;
    }
    hr = inspectable->QueryInterface(winrt::guid_of<wgd3d::IDirect3DDevice>(),
                                     winrt::put_abi(m_captureDevice));
    if (FAILED(hr)) {
        return false;
    }

    D2D1_FACTORY_OPTIONS options{};
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED,
                           __uuidof(ID2D1Factory1), &options,
                           m_d2dFactory.put_void());
    if (FAILED(hr)) {
        AppLog(L"D2D1CreateFactory failed: 0x%08X", (UINT)hr);
        return false;
    }
    hr = m_d2dFactory->CreateDevice(m_dxgiDevice.get(), m_d2dDevice.put());
    if (FAILED(hr)) {
        return false;
    }
    hr = m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
                                          m_ctx.put());
    if (FAILED(hr)) {
        return false;
    }
    // Everything is in physical pixels.
    m_ctx->SetDpi(96, 96);
    m_ctx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    m_ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    hr = m_ctx->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White),
                                      m_brush.put());
    if (FAILED(hr)) {
        return false;
    }

    hr = DCompositionCreateDevice(m_dxgiDevice.get(),
                                  IID_PPV_ARGS(m_dcompDevice.put()));
    if (FAILED(hr)) {
        AppLog(L"DCompositionCreateDevice failed: 0x%08X", (UINT)hr);
        return false;
    }
    hr = m_dcompDevice->CreateTargetForHwnd(m_hwnd, TRUE, m_dcompTarget.put());
    if (FAILED(hr)) {
        return false;
    }
    hr = m_dcompDevice->CreateVisual(m_dcompVisual.put());
    if (FAILED(hr)) {
        return false;
    }
    m_dcompTarget->SetRoot(m_dcompVisual.get());

    if (!m_dwriteFactory) {
        hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(m_dwriteFactory.put()));
        if (FAILED(hr)) {
            return false;
        }
    }
    if (m_dwriteFactory) {
        winrt::com_ptr<IDWriteRenderingParams> rp;
        if (SUCCEEDED(m_dwriteFactory->CreateCustomRenderingParams(
                1.8f, 0.35f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, rp.put())) && rp) {
            m_ctx->SetTextRenderingParams(rp.get());
        }
    }
    if (!m_wicFactory) {
        hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                              CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(m_wicFactory.put()));
        if (FAILED(hr)) {
            return false;
        }
    }
    return true;
}

void Switcher::ReleaseDeviceResources() {
    g_ready = false;
    m_titleLayout = nullptr;
    m_titleFormat = nullptr;
    m_badgeFormat = nullptr;
    m_groupLabelFormat = nullptr;
    m_titleIndex = -1;
    m_appNameLayout = nullptr;
    m_appNameFormat = nullptr;
    m_reflectionFade = nullptr;
    m_floorLight = nullptr;
    // The shapes belong to the factory, which goes with the device.
    m_sliceShape = nullptr;
    m_pointerShape = nullptr;
    m_stickShape = nullptr;
    m_roundStroke = nullptr;
    m_diskFill = nullptr;
    m_ringTextIndex = -1;
    m_ringNameLayout = nullptr;
    m_ringTitleLayout = nullptr;
    m_ringNameFormat = nullptr;
    m_ringTitleFormat = nullptr;
    m_background = nullptr;
    m_backgroundKey.clear();
    // The bitmaps belong to the device, the icons' pixels don't.
    for (auto& [hwnd, entry] : m_iconCache) {
        entry.bitmap = nullptr;
    }
    m_clampScRgb = nullptr;
    m_liftScRgb = nullptr;
    m_fromScRgb = nullptr;
    m_liftScene = nullptr;
    m_toScRgb = nullptr;
    m_hdrFrame = nullptr;
    m_hdrFrameTexture = nullptr;
    m_sceneBitmap = nullptr;
    if (m_ctx) {
        m_ctx->SetTarget(nullptr);
    }
    m_targetBitmap = nullptr;
    m_swapChain = nullptr;
    m_swapWidth = m_swapHeight = 0;
    m_swapHdr = false;
    m_dcompVisual = nullptr;
    m_dcompTarget = nullptr;
    m_dcompDevice = nullptr;
    m_brush = nullptr;
    m_ctx = nullptr;
    m_d2dDevice = nullptr;
    m_d2dFactory = nullptr;
    m_captureDevice = nullptr;
    m_dxgiDevice = nullptr;
    m_d3dContext = nullptr;
    if (m_deviceRemovedEvent) {
        if (auto device4 = m_d3dDevice.try_as<ID3D11Device4>()) {
            device4->UnregisterDeviceRemoved(m_deviceRemovedCookie);
        }
        CloseHandle(m_deviceRemovedEvent);
        m_deviceRemovedEvent = nullptr;
    }
    m_d3dDevice = nullptr;
    m_adapterLuid = {};
}

bool Switcher::DeviceRemoved() const {
    return m_d3dDevice && m_d3dDevice->GetDeviceRemovedReason() != S_OK;
}

// Starts over with new graphics devices. If that fails (e.g. while a graphics
// driver is being installed), Alt+Tab is left to Windows meanwhile, and it's
// tried again regularly.
void Switcher::RecreateDevice(HMONITOR monitor) {
    ReleaseDeviceResources();
    m_hdrFailed = false;
    if (CreateDeviceResources(monitor)) {
        g_ready = true;
        KillTimer(m_hwnd, kDeviceRetryTimerId);
    } else {
        ReleaseDeviceResources();
        SetTimer(m_hwnd, kDeviceRetryTimerId, kDeviceRetryMs, nullptr);
    }
    PublishState();
}

// Moves the device to the GPU of the monitor last switched on (or of the
// primary one, if that monitor is gone) when it's on another GPU, so frames
// aren't copied between GPUs. Only while idle, since it takes a moment. The
// monitor's GPU is only looked up again when the monitor or the displays
// change.
void Switcher::MoveDeviceToMonitor() {
    if (m_state != State::Idle || !m_d3dDevice) {
        return;
    }
    HMONITOR monitor = MonitorFromRect(&m_monitor, MONITOR_DEFAULTTOPRIMARY);
    if (monitor == m_checkedMonitor) {
        return;
    }
    m_checkedMonitor = monitor;
    LUID adapter{};
    if (GetMonitorAdapterLuid(monitor, &adapter) &&
        (adapter.LowPart != m_adapterLuid.LowPart ||
         adapter.HighPart != m_adapterLuid.HighPart)) {
        AppLog(L"Moving to the monitor's GPU");
        RecreateDevice(monitor);
    }
}

void Switcher::HandleDeviceLost() {
    AppLog(L"Graphics device lost, recreating");
    // The Alt release will reach the foreground app normally.
    EndSwitching();
    HideOverlay();
    Teardown();
    m_state = State::Idle;
    RecreateDevice(MonitorFromRect(&m_monitor, MONITOR_DEFAULTTOPRIMARY));
}

// Sets up the frame rate limit (see RenderFrame) for the switcher's monitor.
// A limit at or above its refresh rate changes nothing.
void Switcher::UpdateFrameRate() {
    m_frameInterval = 0;
    m_nextFrameAt = 0;
    // The refresh rate of the switcher's monitor, which can differ from the
    // others'. 0 and 1 mean the hardware's default rate.
    double refresh = 0;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (GetMonitorInfoW(MonitorFromRect(&m_monitor, MONITOR_DEFAULTTOPRIMARY),
                        &info) &&
        EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
        mode.dmDisplayFrequency > 1) {
        refresh = mode.dmDisplayFrequency;
    } else {
        DWM_TIMING_INFO timing{sizeof(timing)};
        if (FAILED(DwmGetCompositionTimingInfo(nullptr, &timing)) ||
            !timing.rateRefresh.uiDenominator) {
            return;
        }
        refresh = (double)timing.rateRefresh.uiNumerator /
                  timing.rateRefresh.uiDenominator;
    }
    if (refresh <= 0) {
        return;
    }
    // Without a limit, or with one the screen doesn't reach, the limit is the
    // refresh rate itself. Present normally waits for the refresh, and then
    // this never waits. But some drivers (with vertical sync forced off)
    // return at once, and frames the screen never shows would be drawn. A
    // custom limit is kept as it is, like "+ 20 FPS" above the refresh rate.
    const bool limited =
        m_settings.maxFps > 0 &&
        (m_settings.customFps || m_settings.maxFps < refresh * 0.95);
    m_frameInterval =
        1.0 / (limited ? m_settings.maxFps
                       : refresh + m_settings.fpsAboveScreen);
    m_refreshInterval = 1.0 / refresh;
    if (refresh != m_loggedRefresh ||
        m_frameInterval != m_loggedFrameInterval) {
        m_loggedRefresh = refresh;
        m_loggedFrameInterval = m_frameInterval;
        AppLog(L"Frame rate: up to %.0f FPS, screen at %.0f Hz",
               1 / m_frameInterval, refresh);
    }
    // The time to the next frame is waited with a precise timer. Waiting for
    // the compositor instead is uneven with screens of different refresh
    // rates (two frames on one refresh, none on the next), and can't go
    // above the refresh rate ("+ 20 FPS").
    if (!m_frameTimer) {
        m_frameTimer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS);
        if (!m_frameTimer) {
            // Before Windows 10 1803: the compositor is waited for.
            AppLog(L"CreateWaitableTimerEx failed: %u", GetLastError());
        }
    }
}

// On a monitor with HDR on, windows with HDR content (videos, games, photos)
// keep their brightness, like in the native Alt+Tab. Everything is drawn in
// SDR's terms as usual, in half floats: values from 0 to 1 are SDR's colors,
// gamma-encoded, and brighter parts of the captured windows go above 1. Each
// captured frame (scRGB, linear, SDR white at m_sdrWhite) is divided by the
// SDR white and encoded (see ConvertHdrFrame), and the drawn frame is decoded
// and multiplied back into scRGB (see RenderFrame), so the windows come out
// exactly as they were. Looked up when a session's captures start, since
// Windows' HDR can be switched any time.
//
// The decoding follows the sRGB curve, as Windows shows SDR content on an HDR
// monitor, so the wallpaper and the rest drawn by the switcher look the same
// as on the desktop: ((value + a) / (1 + a)) ^ 2.4, minus its value at 0 (c),
// scaled so 1 stays 1. It goes on above 1, which the sRGB curve itself
// doesn't; it differs from it only in the darkest tones, by less than 0.1% of
// white. Both ways take two effects: a color matrix for what's inside the
// power, and a gamma transfer.
//
// Colors beyond sRGB's are negative in scRGB, and have no power: they're
// clamped to 0 first. The clamp keeps 0 to 1 only, so the frame is scaled
// down by kHdrHeadroom before it, and scaled back by the gamma's amplitude.
void Switcher::UpdateHdr() {
    // The brightest kept, in SDR whites (at least 10000 nits).
    constexpr float kHdrHeadroom = 128;
    constexpr float a = 0.055f;
    constexpr float exponent = 2.4f;
    const float c = std::pow(a / (1 + a), exponent);

    const bool wasHdr = m_hdr;
    const float wasSdrWhite = m_sdrWhite;
    HMONITOR monitor = MonitorFromRect(&m_monitor, MONITOR_DEFAULTTOPRIMARY);
    m_hdr = false;
    if (m_settings.hdr && !m_hdrFailed) {
        // A factory tells when the displays or their HDR state changed since
        // it was made (IsCurrent); only then is it made again.
        if (!m_hdrFactory || !m_hdrFactory->IsCurrent()) {
            m_hdrFactory = nullptr;
            CreateDXGIFactory1(IID_PPV_ARGS(m_hdrFactory.put()));
        }
        m_hdr = m_hdrFactory && IsHdrMonitor(monitor, m_hdrFactory.get());
    }
    m_sdrWhite = m_hdr ? GetSdrWhiteLevel(monitor) : 1;
    if (m_hdr && !m_fromScRgb) {
        if (FAILED(m_ctx->CreateEffect(CLSID_D2D1ColorMatrix,
                                       m_clampScRgb.put())) ||
            FAILED(m_ctx->CreateEffect(CLSID_D2D1ColorMatrix,
                                       m_liftScRgb.put())) ||
            FAILED(m_ctx->CreateEffect(CLSID_D2D1GammaTransfer,
                                       m_fromScRgb.put())) ||
            FAILED(m_ctx->CreateEffect(CLSID_D2D1ColorMatrix,
                                       m_liftScene.put())) ||
            FAILED(m_ctx->CreateEffect(CLSID_D2D1GammaTransfer,
                                       m_toScRgb.put()))) {
            AppLog(L"HDR effects failed, HDR off");
            m_clampScRgb = nullptr;
            m_liftScRgb = nullptr;
            m_fromScRgb = nullptr;
            m_liftScene = nullptr;
            m_toScRgb = nullptr;
            m_hdr = false;
            m_hdrFailed = true;
        } else {
            m_clampScRgb->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT,
                                   (BOOL)TRUE);
            m_liftScRgb->SetInputEffect(0, m_clampScRgb.get());
            m_fromScRgb->SetInputEffect(0, m_liftScRgb.get());
            m_toScRgb->SetInputEffect(0, m_liftScene.get());
        }
    }
    if (m_hdr) {
        // Encoding: y = x / (white * headroom), clamped; then
        // value = (1 + a) * (headroom * ((1 - c) * y + c / headroom))
        //         ^ (1 / 2.4) - a.
        SetColorMatrix(m_clampScRgb.get(), 1 / (m_sdrWhite * kHdrHeadroom), 0);
        SetColorMatrix(m_liftScRgb.get(), 1 - c, c / kHdrHeadroom);
        SetGammaTransfer(m_fromScRgb.get(),
                         (1 + a) * std::pow(kHdrHeadroom, 1 / exponent),
                         1 / exponent, -a);
        // Decoding: x = white * (((value + a) / (1 + a)) ^ 2.4 - c) / (1 - c).
        SetColorMatrix(m_liftScene.get(), 1, a);
        SetGammaTransfer(m_toScRgb.get(),
                         m_sdrWhite / (std::pow(1 + a, exponent) * (1 - c)),
                         exponent, -m_sdrWhite * c / (1 - c));
    }
    // The effects' own buffers (perspective, shadows) keep values above 1.
    // Without HDR, they're left as they come (8 bits).
    D2D1_RENDERING_CONTROLS controls;
    m_ctx->GetRenderingControls(&controls);
    if (m_hdr !=
        (controls.bufferPrecision == D2D1_BUFFER_PRECISION_16BPC_FLOAT)) {
        controls.bufferPrecision = m_hdr ? D2D1_BUFFER_PRECISION_16BPC_FLOAT
                                         : D2D1_BUFFER_PRECISION_8BPC_UNORM;
        m_ctx->SetRenderingControls(&controls);
    }

    if (m_hdr && (!wasHdr || m_sdrWhite != wasSdrWhite)) {
        AppLog(L"HDR on, SDR white at %d nits",
               (int)std::lround(m_sdrWhite * 80));
    } else if (!m_hdr && wasHdr) {
        AppLog(L"HDR off");
    }
}

bool Switcher::EnsureSwapChain(UINT width, UINT height) {
    // HDR: half floats in scRGB, which Windows shows brighter than SDR white
    // where the values go above it.
    const bool hdr = m_hdr && !m_hdrFailed;
    if (m_swapChain && m_swapWidth == width && m_swapHeight == height &&
        m_swapHdr == hdr) {
        return true;
    }

    m_ctx->SetTarget(nullptr);
    m_targetBitmap = nullptr;
    m_sceneBitmap = nullptr;
    m_swapChain = nullptr;
    m_swapWidth = m_swapHeight = 0;
    m_swapHdr = false;
    const DXGI_FORMAT format =
        hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;

    com_ptr<IDXGIAdapter> adapter;
    com_ptr<IDXGIFactory2> factory;
    if (FAILED(m_dxgiDevice->GetAdapter(adapter.put())) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put())))) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    HRESULT hr = factory->CreateSwapChainForComposition(
        m_d3dDevice.get(), &desc, nullptr, m_swapChain.put());
    if (SUCCEEDED(hr) && hdr) {
        com_ptr<IDXGISwapChain3> swapChain3;
        hr = m_swapChain->QueryInterface(IID_PPV_ARGS(swapChain3.put()));
        if (SUCCEEDED(hr)) {
            hr = swapChain3->SetColorSpace1(
                DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        }
        // The frame is drawn here first (see UpdateHdr).
        if (SUCCEEDED(hr)) {
            m_sceneBitmap = CreateTargetBitmap(width, height, format);
            hr = m_sceneBitmap ? S_OK : E_FAIL;
        }
    }
    if (FAILED(hr)) {
        m_sceneBitmap = nullptr;
        m_swapChain = nullptr;
        if (hdr) {
            // Not tried again until there's a new device or new settings.
            // The windows' content, in SDR's terms, is then drawn as is.
            AppLog(L"HDR swap chain failed, HDR off: 0x%08X", (UINT)hr);
            m_hdrFailed = true;
            return EnsureSwapChain(width, height);
        }
        AppLog(L"CreateSwapChainForComposition failed: 0x%08X", (UINT)hr);
        return false;
    }

    com_ptr<IDXGISurface> surface;
    hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(surface.put()));
    if (SUCCEEDED(hr)) {
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(format, D2D1_ALPHA_MODE_PREMULTIPLIED));
        hr = m_ctx->CreateBitmapFromDxgiSurface(surface.get(), &props,
                                                m_targetBitmap.put());
    }
    if (SUCCEEDED(hr)) {
        hr = m_dcompVisual->SetContent(m_swapChain.get());
    }
    if (SUCCEEDED(hr)) {
        hr = m_dcompDevice->Commit();
    }
    if (FAILED(hr)) {
        AppLog(L"Swap chain setup failed: 0x%08X", (UINT)hr);
        m_targetBitmap = nullptr;
        m_sceneBitmap = nullptr;
        m_swapChain = nullptr;
        return false;
    }

    m_swapWidth = width;
    m_swapHeight = height;
    m_swapHdr = hdr;
    return true;
}

void Switcher::Shutdown() {
    g_ready = false;
    UpdateHotkeys();
    EndSwitching();
    if (m_hwnd) {
        HideOverlay();
    }
    Teardown();
    ReleaseDeviceResources();
    m_iconCache.clear();
    m_dwriteFactory = nullptr;
    m_wicFactory = nullptr;
    m_hdrFactory = nullptr;
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    if (m_backdrop) {
        DestroyWindow(m_backdrop);
        m_backdrop = nullptr;
    }
    if (m_focusWnd) {
        DestroyWindow(m_focusWnd);
        m_focusWnd = nullptr;
    }
    UnregisterClassW(kOverlayClassName, g_module);
    UnregisterClassW(kProxyClassName, g_module);
    if (m_frameTimer) {
        CloseHandle(m_frameTimer);
        m_frameTimer = nullptr;
    }
}

void Switcher::Run() {
    MSG msg;
    for (;;) {
        if (m_state == State::Idle || m_state == State::Pending) {
            DWORD timeout = INFINITE;
            if (m_state == State::Pending) {
                // Wake up regularly to watch the Alt key (see AltReleased),
                // and often while waiting for the first frames.
                const double remaining = m_showAt - NowSeconds();
                timeout = m_capturing
                              ? 4
                              : (DWORD)std::clamp(std::ceil(remaining * 1000),
                                                  0.0, 15.0);
            }
            // Also wakes up when the graphics device is lost.
            const DWORD count = m_deviceRemovedEvent ? 1 : 0;
            if (MsgWaitForMultipleObjectsEx(count, &m_deviceRemovedEvent,
                                            timeout, QS_ALLINPUT,
                                            MWMO_INPUTAVAILABLE) ==
                    WAIT_OBJECT_0 &&
                count && DeviceRemoved()) {
                if (m_state == State::Idle) {
                    AppLog(L"Graphics device lost, recreating");
                    RecreateDevice(
                        MonitorFromRect(&m_monitor, MONITOR_DEFAULTTOPRIMARY));
                } else {
                    HandleDeviceLost();
                }
            }
        }

        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                return;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (m_state == State::Pending) {
            const double now = NowSeconds();
            if (HoldReleased(now) && EndSwitching()) {
                OnCommit(-1);
            } else if (now >= m_showAt) {
                // A quick Alt+Tab never gets here, so it doesn't pay for
                // captures it wouldn't show.
                if (!m_capturing) {
                    StartCaptures();
                    m_captureDeadline = now + 0.15;
                }
                if (FirstFramesReady() || now >= m_captureDeadline) {
                    ShowOverlay();
                }
            }
        }

        if (m_state == State::Open || m_state == State::Closing) {
            // Blocks until the next vertical blank.
            RenderFrame();
        }
    }
}

LRESULT Switcher::HandleMessage(HWND hwnd,
                                UINT msg,
                                WPARAM wParam,
                                LPARAM lParam) {
    if (msg == g_hotkeyMessage && g_hotkeyMessage) {
        OnHotkey(wParam);
        return 0;
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_LBUTTONDOWN:
            OnClick({(short)LOWORD(lParam), (short)HIWORD(lParam)});
            return 0;

        case WM_MBUTTONDOWN:
            OnMiddleClick({(short)LOWORD(lParam), (short)HIWORD(lParam)});
            return 0;

        case WM_INPUT:
            OnRawInput((HRAWINPUT)lParam);
            break;  // DefWindowProc frees the input.

        case WM_APP_START:
            OnStart(wParam);
            return 0;

        case WM_HOTKEY:
            // Win+Ctrl+Tab, unseen by the keyboard hook (see UpdateHotkeys).
            if (g_shortcuts & (1u << (int)Shortcut::WinCtrlTab)) {
                OnHotkey(((LOWORD(lParam) & MOD_SHIFT) ? kStartBackwards : 0) |
                         ((WPARAM)Shortcut::WinCtrlTab << kStartShortcutShift));
            }
            return 0;

        case WM_APP_STEP:
            OnStep((int)(INT_PTR)wParam);
            return 0;

        case WM_APP_WHEEL:
            m_wheelRemainder += (int)(INT_PTR)wParam;
            while (std::abs(m_wheelRemainder) >= WHEEL_DELTA) {
                // Wheel up brings the previous window to the front.
                const int direction = m_wheelRemainder > 0 ? 1 : -1;
                m_wheelRemainder -= direction * WHEEL_DELTA;
                OnStep(-direction);
            }
            return 0;

        case WM_APP_THEME: {
            int rawT = static_cast<int>(wParam);
            int t = 1;
            if (rawT == 3) t = 6;
            else if (rawT == 1 || rawT == 2 || rawT == 4 || rawT == 5 || rawT == 6 || rawT == 7 || rawT == 10) t = rawT;
            g_theme = t;
            NexusTheme::g_activeThemeId.store(t, std::memory_order_relaxed);
            AppSetStringSetting(L"theme", std::to_wstring(t));
            NotifySettingsThemeChanged();
            ApplyDynamicIslandConfig(GetDynamicIslandConfigSnapshot());
            SetTaskbarAppearanceConfig(
                AppStringSetting::make(L"taskbarStyle").get(),
                AppGetIntSetting(L"taskbarOpacity"),
                AppGetIntSetting(L"taskbarDynamic") != 0,
                AppGetIntSetting(L"taskbarFollowTheme") != 0);
            SetTaskbarWidgetConfig(
                AppGetIntSetting(L"taskbarWidgetEnabled") != 0,
                AppGetIntSetting(L"taskbarWidgetSpecsMode") != 0,
                std::clamp(AppGetIntSetting(L"taskbarWidgetAccent"), 0, 7));
            m_labelFormat = nullptr;
            m_titleFormat = nullptr;
            m_titleLayout = nullptr;
            m_titleIndex = -1;
            m_appNameFormat = nullptr;
            m_appNameLayout = nullptr;
            m_badgeFormat = nullptr;
            m_groupLabelFormat = nullptr;
            m_ringTextIndex = -1;
            m_ringNameFormat = nullptr;
            m_ringTitleFormat = nullptr;
            m_ringNameLayout = nullptr;
            m_ringTitleLayout = nullptr;
            for (auto& it : m_items) {
                if (it) { it->label = nullptr; it->labelWidth = 0; }
            }
            m_backgroundKey.clear();
            m_redraw = true;
            return 0;
        }

        case WM_APP_FONT: {
            int fm = std::clamp(static_cast<int>(wParam), 0, 2);
            NexusTheme::g_uiFontMode.store(fm, std::memory_order_relaxed);
            AppSetStringSetting(L"uiFontMode", std::to_wstring(fm));
            m_labelFormat = nullptr;
            m_titleFormat = nullptr;
            m_titleLayout = nullptr;
            m_titleIndex = -1;
            m_appNameFormat = nullptr;
            m_appNameLayout = nullptr;
            m_badgeFormat = nullptr;
            m_groupLabelFormat = nullptr;
            m_ringTextIndex = -1;
            m_ringNameFormat = nullptr;
            m_ringTitleFormat = nullptr;
            m_ringNameLayout = nullptr;
            m_ringTitleLayout = nullptr;
            for (auto& it : m_items) {
                if (it) { it->label = nullptr; it->labelWidth = 0; }
            }
            m_redraw = true;
            return 0;
        }

        case WM_APP_COMMIT:
            OnCommit(-1);
            return 0;

        case WM_APP_CANCEL:
            OnCancel();
            return 0;

        case WM_APP_REFRESH_ICONS:
            // Skipped if a new session started meanwhile; it posts this again
            // when it ends.
            if (m_state == State::Idle && m_ctx) {
                RefreshIcons();
            }
            return 0;

        case WM_APP_MOVE_DEVICE:
            MoveDeviceToMonitor();
            return 0;

        case WM_APP_TOGGLE_MONITORS:
            OnToggleMonitors();
            return 0;

        case WM_APP_MOUSE_DOWN: {
            // A session that stays open ends when another monitor is clicked,
            // like the native switcher when it loses the focus. The clicked
            // window keeps the focus: nothing is given back.
            const POINT point{(LONG)(INT_PTR)wParam, (LONG)lParam};
            if (g_holdKey == HoldKey::None && !PtInRect(&m_monitor, point) &&
                EndSwitching()) {
                m_hasFocus = false;
                OnCancel();
            }
            return 0;
        }

        case WM_APP_SETTINGS:
            m_settings = LoadSettings();
            m_hdrFailed = false;
            // A session in progress keeps the style of its shortcut.
            if (m_state != State::Idle) {
                m_settings.style =
                    m_settings.shortcutStyle[(int)m_sessionShortcut];
            }
            g_takeOver = m_settings.altTabStyle != AnimationStyle::Native;
            ApplyShortcutSettings(m_settings);
            PostThreadMessageW(g_hookThreadId, WM_HOOK_UPDATE, 0, 0);
            m_backgroundKey.clear();
            m_titleFormat = nullptr;
            if (!g_takeOver) {
                Deactivate();
            } else if (!m_d3dDevice) {
                Activate();
            } else {
                if (m_state != State::Idle) {
                    ComputeLayout();
                }
                PublishState();
            }
            return 0;

        case WM_TIMER:
            if (wParam == kRestoreTimerId) {
                CheckRestored();
                return 0;
            }
            if (wParam == kDeviceRetryTimerId) {
                if (!g_takeOver || m_d3dDevice) {
                    KillTimer(m_hwnd, kDeviceRetryTimerId);
                } else if (m_state == State::Idle) {
                    if (m_borderlessRequested) {
                        RecreateDevice(MonitorFromRect(
                            &m_monitor, MONITOR_DEFAULTTOPRIMARY));
                    } else {
                        // The first start failed.
                        Activate();
                    }
                }
                return 0;
            }
            break;

        case WM_DISPLAYCHANGE:
            // E.g. an external monitor on the other GPU was unplugged: move
            // the device back, so that GPU can power down.
            InvalidateDisplayStretchCache();
            m_checkedMonitor = nullptr;
            m_backgroundKey.clear();
            PostMessageW(m_hwnd, WM_APP_MOVE_DEVICE, 0, 0);
            break;

        case WM_SETTINGCHANGE:
            m_backgroundKey.clear();
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int Switcher::SelectedIndex() const {
    if (m_items.empty()) {
        return -1;
    }
    return PositiveMod(m_target, (int)m_items.size());
}

// Explorer received the Alt+Tab hotkey and handed it over, or the hotkey of
// an extra shortcut arrived (see UpdateHotkeys): the keyboard hook didn't see
// the keys, usually because an elevated window has the focus.
void Switcher::OnHotkey(WPARAM flags) {
    if (!g_ready || !g_takeOver) {
        return;
    }
    const bool backwards = (flags & kStartBackwards) != 0;
    if (g_switching) {
        // Tab pressed again while Alt is held.
        OnStep(backwards ? -1 : 1);
        return;
    }
    const WPARAM shortcut = flags >> kStartShortcutShift;
    const Shortcut effShortcut =
        shortcut < kShortcutCount ? (Shortcut)shortcut : Shortcut::AltTab;
    if (g_switching.exchange(true)) {
        OnStep(backwards ? -1 : 1);
        return;
    }
    g_sessionShortcut = effShortcut;
    g_holdKey = HoldKeyFor(effShortcut);
    // Usually an elevated window is in front, whose keys the hook can't see.
    // Otherwise the hook should have seen them: Windows may have dropped it
    // (see WM_HOOK_REINSTALL), which would leave every Alt+Tab to this path
    // from now on. It's not installed again needlessly, since a new hook
    // goes ahead of the ones other programs installed after it.
    HWND foreground = GetForegroundWindow();
    const bool reinstall = foreground && !IsAboveThisProcess(foreground);
    AppLog(L"Shortcut %d came as a hotkey, taking it over%s",
           (int)g_sessionShortcut.load(),
           reinstall ? L" (keyboard hook installed again)" : L"");
    if (reinstall) {
        PostThreadMessageW(g_hookThreadId, WM_HOOK_REINSTALL, 0, 0);
    }
    PostThreadMessageW(g_hookThreadId, WM_HOOK_ENGAGE, 1, 0);
    OnStart(kStartFromHotkey | (backwards ? kStartBackwards : 0));
}

void Switcher::OnStart(WPARAM flags) {
    if (!g_ready) {
        EndSwitching();
        return;
    }
    const bool backwards = (flags & kStartBackwards) != 0;
    const bool fromHotkey = (flags & kStartFromHotkey) != 0;

    // A new Alt+Tab while the previous one is still animating out.
    if (m_state == State::Closing) {
        FinishClose();
    } else if (m_state != State::Idle) {
        HideOverlay();
        Teardown();
        m_state = State::Idle;
    }

    m_previousForeground = GetForegroundWindow();

    HMONITOR monitor;
    POINT cursor;
    if (m_settings.monitor == MonitorMode::Cursor && GetCursorPos(&cursor)) {
        monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    } else {
        monitor =
            MonitorFromWindow(m_previousForeground, MONITOR_DEFAULTTOPRIMARY);
    }
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitor, &info)) {
        EndSwitching();
        return;
    }
    m_monitor = info.rcMonitor;
    m_monitorHandle = monitor;

    // A previous window may still be on its way back from minimized.
    StopRestoreCheck();

    // The device is gone (e.g. the graphics driver was updated or reset):
    // start over with a new one. If it's only on another GPU than this
    // monitor's, this session keeps it, and it moves once the session is over
    // (see MoveDeviceToMonitor), so Alt+Tab never waits for that.
    if (DeviceRemoved()) {
        RecreateDevice(monitor);
        if (!g_ready) {
            EndSwitching();
            return;
        }
    }

    m_sessionShortcut = g_sessionShortcut;
    m_settings.style = m_settings.shortcutStyle[(int)m_sessionShortcut];

    UINT dpiX = 96, dpiY = 96;
    if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
        dpiY = 96;
    }
    if (m_dpiScale != dpiY / 96.0f) {
        m_dpiScale = dpiY / 96.0f;
        m_titleFormat = nullptr;
        m_appNameFormat = nullptr;
    }

    CollectWindows();
    if (m_items.empty()) {
        // Nothing to switch to. The rest of the keys go to the apps again.
        AppLog(L"Shortcut %d: no windows to show", (int)m_sessionShortcut);
        Teardown();
        EndSwitching();
        return;
    }

    const int count = (int)m_items.size();
    // The window in front comes first, and Alt+Tab goes to the next one. When
    // it was left out for being on another monitor, the first one is next.
    const bool frontLeftOut =
        m_settings.currentMonitorOnly && !m_allMonitors &&
        m_previousForeground && m_items[0]->hwnd != m_previousForeground &&
        MonitorFromWindow(m_previousForeground, MONITOR_DEFAULTTONEAREST) !=
            m_monitorHandle;
    m_target = count > 1 ? (backwards ? count - 1 : (frontLeftOut ? 0 : 1)) : 0;
    m_scroll = (double)m_target;
    m_velocity = 0;
    m_wheelRemainder = 0;
    m_altReleasedAt = 0;
    m_titleIndex = -1;
    m_hoverIndex = -1;
    m_hoverBadgeIndex = -1;
    m_groupBadges.clear();
    m_groupPanelIndex = -1;
    m_groupPanelHover = -1;
    m_groupPanelHoverClose = false;
    m_commitHwnd = nullptr;
    m_commit = false;
    m_selectedOnTopWhenFlat = false;

    ComputeLayout();

    m_showAt = NowSeconds() + m_settings.showDelayMs / 1000.0;
    m_capturing = false;
    m_state = State::Pending;

    if (fromHotkey) {
        TakeFocus();
    }
}

// Used when the keyboard hook can't see the keys (e.g. an elevated window has
// the focus), and over full-screen games (see ShowOverlay). Like the native
// switcher, the switcher then takes the keyboard focus, so the rest of the
// session goes through the hook again. A tiny window off the screen takes it,
// not the overlay: animated wallpaper apps pause while a full-screen window
// has the focus.
void Switcher::TakeFocus() {
    if (!m_focusWnd) {
        return;
    }
    SetWindowPos(m_focusWnd, HWND_TOP, GetSystemMetrics(SM_XVIRTUALSCREEN) - 100,
                 GetSystemMetrics(SM_YVIRTUALSCREEN), 1, 1,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // Receiving the hotkey, or input, allows this process to change the
    // foreground.
    SendDummyKeyPress();
    m_hasFocus = SetForegroundWindow(m_focusWnd) != FALSE;
    if (!m_hasFocus) {
        AppLog(L"Couldn't take the focus");
    }
}

void Switcher::HideOverlay() {
    ShowWindow(m_hwnd, SW_HIDE);
    if (m_focusWnd) {
        ShowWindow(m_focusWnd, SW_HIDE);
    }
    m_hasFocus = false;
    HideBackdrop();
}

struct DesktopWindowsContext {
    std::vector<HWND> windows;
    DWORD shellProcessId;
    RECT monitor;
};

BOOL CALLBACK DesktopWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* context = reinterpret_cast<DesktopWindowsContext*>(lParam);
    WCHAR className[16];
    DWORD processId = 0;
    RECT rect, part;
    if (IsWindowVisible(hwnd) &&
        GetClassNameW(hwnd, className, ARRAYSIZE(className)) &&
        (wcscmp(className, L"Progman") == 0 ||
         wcscmp(className, L"WorkerW") == 0) &&
        GetWindowThreadProcessId(hwnd, &processId) &&
        processId == context->shellProcessId && GetWindowRect(hwnd, &rect) &&
        IntersectRect(&part, &rect, &context->monitor)) {
        context->windows.push_back(hwnd);
    }
    return TRUE;
}

// Shows the desktop under the overlay, live: its windows (the wallpaper and
// the icons), through DWM thumbnails. Animated wallpaper apps (Wallpaper
// Engine, Lively Wallpaper) draw into these windows, so they keep playing
// behind the switcher. DWM composes the thumbnails, so this costs nothing per
// frame here. If it can't be shown, the background is the wallpaper (see
// UpdateBackground).
void Switcher::ShowBackdrop() {
    HideBackdrop();
    HWND shell = GetShellWindow();
    if (!m_backdrop || !shell) {
        return;
    }
    DesktopWindowsContext context{{}, 0, m_monitor};
    GetWindowThreadProcessId(shell, &context.shellProcessId);
    EnumWindows(DesktopWindowsProc, reinterpret_cast<LPARAM>(&context));

    // EnumWindows starts from the top: register the bottom one first, so the
    // thumbnails are stacked like the windows.
    for (auto it = context.windows.rbegin(); it != context.windows.rend();
         ++it) {
        RECT rect, part;
        HTHUMBNAIL thumbnail = nullptr;
        if (!GetWindowRect(*it, &rect) ||
            !IntersectRect(&part, &rect, &m_monitor) ||
            FAILED(DwmRegisterThumbnail(m_backdrop, *it, &thumbnail))) {
            continue;
        }
        // The part of the window on this monitor, at the same place.
        DWM_THUMBNAIL_PROPERTIES properties{};
        properties.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE |
                             DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                             DWM_TNP_SOURCECLIENTAREAONLY;
        properties.rcSource = {part.left - rect.left, part.top - rect.top,
                               part.right - rect.left, part.bottom - rect.top};
        properties.rcDestination = {
            part.left - m_monitor.left, part.top - m_monitor.top,
            part.right - m_monitor.left, part.bottom - m_monitor.top};
        properties.fVisible = TRUE;
        properties.opacity = 0;
        properties.fSourceClientAreaOnly = FALSE;
        if (FAILED(DwmUpdateThumbnailProperties(thumbnail, &properties))) {
            DwmUnregisterThumbnail(thumbnail);
            continue;
        }
        m_desktopThumbnails.push_back(thumbnail);
    }
    if (m_desktopThumbnails.empty()) {
        AppLog(L"The desktop can't be shown live, using the wallpaper");
        return;
    }
    m_backdropOpacity = 0;

    // The overlay is shown right after it, above it.
    SetWindowPos(m_backdrop, HWND_TOPMOST,
                 m_monitor.left, m_monitor.top,
                 m_monitor.right - m_monitor.left,
                 m_monitor.bottom - m_monitor.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void Switcher::SetBackdropOpacity(float opacity) {
    const BYTE value = (BYTE)std::lround(std::clamp(opacity, 0.0f, 1.0f) * 255);
    if (value == m_backdropOpacity) {
        return;
    }
    m_backdropOpacity = value;
    DWM_THUMBNAIL_PROPERTIES properties{};
    properties.dwFlags = DWM_TNP_OPACITY;
    properties.opacity = value;
    for (HTHUMBNAIL thumbnail : m_desktopThumbnails) {
        DwmUpdateThumbnailProperties(thumbnail, &properties);
    }
}

void Switcher::HideBackdrop() {
    for (HTHUMBNAIL thumbnail : m_desktopThumbnails) {
        DwmUnregisterThumbnail(thumbnail);
    }
    m_desktopThumbnails.clear();
    if (m_backdrop) {
        ShowWindow(m_backdrop, SW_HIDE);
    }
}

// Fallback for a missed Alt (or Win) release (e.g. a secure desktop took the
// input, or the keys never reached the hook), and the way injected releases
// are handled. The hook normally reports a real release first, so this only
// counts once the key stays released for a moment. Sessions opened with
// Ctrl+Alt+Tab don't end here.
bool Switcher::HoldReleased(double now) {
    bool held = true;
    switch (g_holdKey.load()) {
        case HoldKey::Alt:
            held = IsKeyDown(VK_MENU);
            break;
        case HoldKey::Win:
            held = IsKeyDown(VK_LWIN) || IsKeyDown(VK_RWIN);
            break;
        case HoldKey::None:
            break;
    }
    if (!g_switching || held) {
        m_altReleasedAt = 0;
        return false;
    }
    if (!m_altReleasedAt) {
        m_altReleasedAt = now;
    }
    return now - m_altReleasedAt > 0.15;
}

void Switcher::OnStep(int step) {
    if ((m_state != State::Pending && m_state != State::Open) ||
        m_items.size() < 2) {
        return;
    }
    m_target += step;
    // The radial style's mouse stick starts over from here.
    m_stickX = m_stickY = 0;
    m_stickMoveX = m_stickMoveY = 0;
    m_rawX = m_rawY = 0;
    if (m_state == State::Pending) {
        m_scroll = (double)m_target;
        // Looking for a window further away: no need to wait (see Run).
        if (m_settings.showOnSecondTab) {
            m_showAt = std::min(m_showAt, NowSeconds());
        }
    }
}

bool Switcher::ExpandGroup(int index) {
    if (index < 0 || index >= (int)m_items.size()) return false;
    Item* item = m_items[index].get();
    if (!item || !item->isGroup || item->expandedGroup || item->groupMembers.empty()) return false;

    std::vector<std::unique_ptr<Item>> expanded;
    expanded.reserve(1 + item->groupMembers.size());

    // Keep primary as first element.
    std::unique_ptr<Item> primary = std::move(m_items[index]);
    std::vector<std::unique_ptr<Item>> members = std::move(primary->groupMembers);
    primary->isGroup = false;
    primary->expandedGroup = true;
    primary->groupMembers.clear();
    expanded.push_back(std::move(primary));
    for (auto& m : members) {
        if (m) expanded.push_back(std::move(m));
    }

    m_items.erase(m_items.begin() + index);
    m_items.insert(m_items.begin() + index,
                   std::make_move_iterator(expanded.begin()),
                   std::make_move_iterator(expanded.end()));

    // Keep selection on the primary (same index).
    m_target = index;
    m_wheelRemainder = 0;
    m_redraw = true;
    return true;
}

void Switcher::OpenGroupPanel(int index) {
    if (index < 0 || index >= (int)m_items.size()) return;
    Item* item = m_items[index].get();
    if (!item || !item->isGroup || item->groupMembers.empty()) return;
    m_groupPanelIndex = index;
    m_groupPanelHover = -1;
    m_groupPanelHoverClose = false;
    for (auto& m : item->groupMembers) {
        if (!m) continue;
        if (!m->framePool && !m->content && m_capturing) {
            StartCapture(*m);
        }
        if (!m->placeholder && !m->content) {
            m->placeholder = CreatePlaceholder(*m);
        }
    }
    RebuildGroupPanelLayout();
    m_redraw = true;
}

void Switcher::CloseGroupMember(int groupIndex, int memberSlot) {
    if (groupIndex < 0 || groupIndex >= (int)m_items.size()) return;
    Item* primary = m_items[groupIndex].get();
    if (!primary) return;
    Item* target = nullptr;
    if (memberSlot == 0) {
        target = primary;
    } else if (memberSlot >= 1 && memberSlot - 1 < (int)primary->groupMembers.size()) {
        target = primary->groupMembers[memberSlot - 1].get();
    }
    if (!target || target->closeRequestedAt) return;
    target->closeRequestedAt = NowSeconds();
    if (!PostMessageW(target->hwnd, WM_SYSCOMMAND, SC_CLOSE, 0)) {
        target->closeRequestedAt = 0;
    }
    m_redraw = true;
}

void Switcher::OnCommit(int index) {
    if (m_state == State::Idle || m_state == State::Closing) {
        return;
    }

    if (m_groupPanelIndex >= 0 && m_groupPanelIndex < (int)m_items.size()) {
        Item* primary = m_items[m_groupPanelIndex].get();
        if (primary) {
            if (m_groupPanelHover >= 1 &&
                m_groupPanelHover - 1 < (int)primary->groupMembers.size()) {
                m_commitHwnd = primary->groupMembers[m_groupPanelHover - 1]->hwnd;
            } else {
                m_commitHwnd = primary->hwnd;
            }
        }
        m_groupPanelIndex = -1;
    } else if (index >= 0 && !m_items.empty()) {
        MoveTargetTo(index);
    }

    if (m_state == State::Pending) {
        // Quick Alt+Tab: switch right away, without showing anything.
        const int selected = SelectedIndex();
        HWND target = m_commitHwnd ? m_commitHwnd : (selected >= 0 ? m_items[selected]->hwnd : nullptr);
        if (target) {
            ActivateWindow(target);
        }
        EndSession();
        return;
    }

    BeginClose(true);
}

// Brings the item at index to the front (selects it), the shortest way.
void Switcher::MoveTargetTo(int index) {
    const int count = (int)m_items.size();
    int delta = index - SelectedIndex();
    if (delta > count / 2) {
        delta -= count;
    } else if (delta < -count / 2) {
        delta += count;
    }
    m_target += delta;
}

void Switcher::OnCancel() {
    if (m_state == State::Pending) {
        // If the switcher took the focus, give it back.
        if (m_hasFocus && m_previousForeground) {
            ActivateWindow(m_previousForeground);
        }
        EndSession();
    } else if (m_state == State::Open) {
        if (m_groupPanelIndex >= 0) {
            m_groupPanelIndex = -1;
            m_groupPanelHover = -1;
            m_groupPanelHoverClose = false;
            m_redraw = true;
            return;
        }
        BeginClose(false);
    }
}

void Switcher::OnClick(POINT pt) {
    if (m_state != State::Open) {
        return;
    }
    const D2D1_POINT_2F point{(float)pt.x, (float)pt.y};

    if (m_groupPanelIndex >= 0 && m_groupPanelIndex < (int)m_items.size()) {
        Item* primary = m_items[m_groupPanelIndex].get();
        if (primary) {
            for (int j = 0; j < (int)m_groupMemberRects.size(); ++j) {
                if (m_settings.closeButton && j < (int)m_groupMemberCloseBtns.size() &&
                    m_groupMemberCloseBtns[j].Contains(point)) {
                    CloseGroupMember(m_groupPanelIndex, j);
                    return;
                }
                const D2D1_RECT_F& r = m_groupMemberRects[j];
                if (point.x >= r.left && point.x < r.right &&
                    point.y >= r.top && point.y < r.bottom) {
                    HWND chosen = (j == 0) ? primary->hwnd
                        : ((j - 1 < (int)primary->groupMembers.size()) ? primary->groupMembers[j - 1]->hwnd : nullptr);
                    if (chosen) {
                        m_commitHwnd = chosen;
                        m_groupPanelIndex = -1;
                        EndSwitching();
                        BeginClose(true);
                    }
                    return;
                }
            }
        }
        // Clicked outside the group popup panel -> close panel back to switcher
        m_groupPanelIndex = -1;
        m_groupPanelHover = -1;
        m_groupPanelHoverClose = false;
        m_redraw = true;
        return;
    }

    for (const GroupBadge& b : m_groupBadges) {
        if (b.Contains(point)) {
            if (b.itemIndex >= 0 && b.itemIndex < static_cast<int>(m_items.size())) {
                MoveTargetTo(b.itemIndex);
                OpenGroupPanel(b.itemIndex);
            }
            return;
        }
    }

    CloseButton button;
    const int index = HitTest(point, &button);
    if (index < 0) {
        // In a Ctrl+Alt+Tab session, the mouse alone can dismiss it. In the
        // 2D styles, only outside the panel: a click between two thumbnails
        // is just a near miss.
        const bool onPanel = IsPanelStyle(m_settings.style) &&
                             point.x >= m_panel.left &&
                             point.x < m_panel.right &&
                             point.y >= m_panel.top && point.y < m_panel.bottom;
        if (g_holdKey == HoldKey::None && !onPanel && EndSwitching()) {
            OnCancel();
        }
        return;
    }
    if (m_settings.closeButton && button.Contains(point)) {
        CloseItem(index);
        return;
    }
    if (index >= 0 && index < (int)m_items.size()) {
        MoveTargetTo(index);
    }
    EndSwitching();
    OnCommit(index);
}

void Switcher::OnMiddleClick(POINT pt) {
    if (m_state != State::Open || !m_settings.middleClickClose) {
        return;
    }
    const D2D1_POINT_2F point{(float)pt.x, (float)pt.y};
    if (m_groupPanelIndex >= 0) {
        for (int j = 0; j < (int)m_groupMemberRects.size(); ++j) {
            const D2D1_RECT_F& r = m_groupMemberRects[j];
            if (point.x >= r.left && point.x < r.right &&
                point.y >= r.top && point.y < r.bottom) {
                CloseGroupMember(m_groupPanelIndex, j);
                return;
            }
        }
        return;
    }
    CloseButton button;
    const int index = HitTest(point, &button);
    if (index >= 0) {
        CloseItem(index);
    }
}

// The item under a point (overlay coordinates), or -1. Also returns where that
// item's close button is.
int Switcher::HitTest(D2D1_POINT_2F point, CloseButton* button) const {
    if (m_settings.style == AnimationStyle::Radial) {
        const int index = RadialSliceAt(point);
        if (index >= 0) {
            *button = CloseButtonForSlice(index);
        }
        return index;
    }
    if (IsPanelStyle(m_settings.style)) {
        for (size_t i = 0; i < m_cells.size(); i++) {
            const D2D1_RECT_F& cell = m_cells[i];
            if (point.x >= cell.left && point.x < cell.right &&
                point.y >= cell.top && point.y < cell.bottom) {
                *button = CloseButtonForCell(cell);
                return (int)i;
            }
        }
        return -1;
    }
    for (auto it = m_drawList.rbegin(); it != m_drawList.rend(); ++it) {
        if (it->pose.opacity < 0.5f || !QuadContains(it->quad, point)) {
            continue;
        }
        for (size_t i = 0; i < m_items.size(); i++) {
            if (m_items[i].get() == it->item) {
                *button = CloseButtonForQuad(it->quad);
                return (int)i;
            }
        }
    }
    return -1;
}

// Inside the top-right corner of a card, whatever its perspective.
CloseButton Switcher::CloseButtonForQuad(const Quad& quad) const {
    auto length = [](D2D1_POINT_2F a, D2D1_POINT_2F b) {
        return std::hypot(b.x - a.x, b.y - a.y);
    };
    const float shortest = std::min(length(quad.p[0], quad.p[1]),
                                    length(quad.p[1], quad.p[2]));
    CloseButton button;
    button.radius = std::min(std::round(13 * m_dpiScale), shortest * 0.12f);
    if (button.radius < kMinCloseButtonRadius) {
        // Too small to see or hit: no button.
        button.radius = 0;
    }

    const D2D1_POINT_2F corner = quad.p[1];
    const float centerX =
        (quad.p[0].x + quad.p[1].x + quad.p[2].x + quad.p[3].x) / 4;
    const float centerY =
        (quad.p[0].y + quad.p[1].y + quad.p[2].y + quad.p[3].y) / 4;
    const float toCenter =
        std::max(length(corner, {centerX, centerY}), 1.0f);
    const float inset = std::min(button.radius * 1.35f * 1.414f, toCenter);
    button.center = {corner.x + (centerX - corner.x) / toCenter * inset,
                     corner.y + (centerY - corner.y) / toCenter * inset};
    return button;
}

CloseButton Switcher::CloseButtonForCell(const D2D1_RECT_F& cell) const {
    CloseButton button;
    button.radius =
        std::min(std::round(11 * m_dpiScale),
                 std::min(cell.right - cell.left, cell.bottom - cell.top) *
                     0.16f);
    if (button.radius < kMinCloseButtonRadius) {
        button.radius = 0;
    }
    const float inset = std::round(button.radius * 1.3f);
    button.center = {cell.right - inset, cell.top + inset};
    return button;
}

// Asks the window to close, like its own close button. The item goes away
// once the window does (see RemoveClosedItems); if the app asks something
// first (e.g. to save), the window stays in the switcher.
void Switcher::CloseItem(int index) {
    Item& item = *m_items[index];
    if (item.closeRequestedAt) {
        return;
    }
    item.closeRequestedAt = NowSeconds();
    if (!PostMessageW(item.hwnd, WM_SYSCOMMAND, SC_CLOSE, 0)) {
        // E.g. an elevated window, which this process can't post to.
        AppLog(L"Couldn't close %p: %u", item.hwnd, GetLastError());
        item.closeRequestedAt = 0;
    }
}

void Switcher::RemoveClosedItems(double now) {
    if (!m_items.empty()) {
        // m_target isn't wrapped, and the item count may change below: wrap
        // it so that SelectedIndex() keeps pointing to the same item. The
        // shift is a multiple of the count, so nothing moves on screen.
        const int selected = SelectedIndex();
        m_scroll -= (double)(m_target - selected);
        m_target = selected;
    }
    bool removed = false;
    for (size_t i = 0; i < m_items.size();) {
        Item& item = *m_items[i];
        // Clean up any closed secondary windows inside groupMembers too
        for (size_t m = 0; m < item.groupMembers.size(); ) {
            Item& mem = *item.groupMembers[m];
            if (!mem.closeRequestedAt) { ++m; continue; }
            bool h2 = false;
            if (IsWindow(mem.hwnd) && IsSwitchableWindow(mem.hwnd, m_filter, &h2)) {
                if (now - mem.closeRequestedAt > 3) mem.closeRequestedAt = 0;
                ++m;
                continue;
            }
            StopCapture(mem);
            item.groupMembers.erase(item.groupMembers.begin() + m);
            m_redraw = true;
        }
        if (item.groupMembers.empty() && item.isGroup) {
            item.isGroup = false;
            if (m_groupPanelIndex == (int)i) m_groupPanelIndex = -1;
            m_redraw = true;
        }

        if (!item.closeRequestedAt) {
            i++;
            continue;
        }
        bool hidden;
        if (IsWindow(item.hwnd) &&
            IsSwitchableWindow(item.hwnd, m_filter, &hidden)) {
            // Still there after a while: the app kept it open.
            if (now - item.closeRequestedAt > 3) {
                item.closeRequestedAt = 0;
            }
            i++;
            continue;
        }

        // If primary window closed while group still has members, promote first member!
        if (!item.groupMembers.empty()) {
            std::unique_ptr<Item> promoted = std::move(item.groupMembers.front());
            item.groupMembers.erase(item.groupMembers.begin());
            promoted->groupMembers = std::move(item.groupMembers);
            promoted->isGroup = !promoted->groupMembers.empty();
            StopCapture(item);
            if (!promoted->content) StartCapture(*promoted);
            if (!promoted->placeholder) promoted->placeholder = CreatePlaceholder(*promoted);
            m_items[i] = std::move(promoted);
            if (m_groupPanelIndex == (int)i && !m_items[i]->isGroup) {
                m_groupPanelIndex = -1;
            }
            m_redraw = true;
            i++;
            continue;
        }

        // Keep the selected window in front: removing an item before it
        // shifts the indexes.
        if ((int)i < SelectedIndex()) {
            m_target--;
            m_scroll -= 1;
        }
        if (m_groupPanelIndex == (int)i) m_groupPanelIndex = -1;
        else if (m_groupPanelIndex > (int)i) m_groupPanelIndex--;
        // Its last frame stays, for the animation.
        StopCapture(item);
        if (item.hasLastPose) {
            m_closingItems.push_back({std::move(m_items[i]), now});
        }
        m_items.erase(m_items.begin() + i);
        removed = true;
    }
    if (!removed) {
        return;
    }

    // The others slide from where they are now to their new places.
    for (auto& item : m_items) {
        item->slideFrom = item->lastPose;
        item->slides = item->hasLastPose;
    }
    m_slideStart = now;

    // The draw list points to the items.
    m_drawList.clear();
    m_hoverIndex = -1;
    m_titleIndex = -1;
    m_titleLayout = nullptr;
    // With nothing left, this also clears the panel cells.
    ComputeLayout();
    if (m_items.empty()) {
        EndSwitching();
        BeginClose(false);
    }
}

// Finds the item under the mouse, which shows the close button or group badge.
void Switcher::UpdateHover() {
    m_hoverIndex = -1;
    m_hoverOnButton = false;
    m_hoverBadgeIndex = -1;
    m_groupPanelHover = -1;
    m_groupPanelHoverClose = false;
    if (m_state != State::Open) {
        return;
    }
    POINT cursor;
    if (!GetCursorPos(&cursor) || !PtInRect(&m_monitor, cursor)) {
        return;
    }
    const D2D1_POINT_2F point{(float)(cursor.x - m_monitor.left),
                              (float)(cursor.y - m_monitor.top)};

    if (m_groupPanelIndex >= 0 && m_groupPanelIndex < (int)m_items.size()) {
        for (int j = 0; j < (int)m_groupMemberRects.size(); ++j) {
            const D2D1_RECT_F& r = m_groupMemberRects[j];
            if (point.x >= r.left && point.x < r.right &&
                point.y >= r.top && point.y < r.bottom) {
                m_groupPanelHover = j;
                if (m_settings.closeButton && j < (int)m_groupMemberCloseBtns.size() &&
                    m_groupMemberCloseBtns[j].Contains(point)) {
                    m_groupPanelHoverClose = true;
                }
                break;
            }
        }
        return;
    }

    for (const GroupBadge& b : m_groupBadges) {
        if (b.Contains(point)) {
            m_hoverBadgeIndex = b.itemIndex;
            break;
        }
    }

    if (m_settings.closeButton) {
        m_hoverIndex = HitTest(point, &m_hoverButton);
        m_hoverOnButton = m_hoverBadgeIndex < 0 && m_hoverIndex >= 0 && m_hoverButton.Contains(point);
    }
}

void Switcher::DrawCloseButton(float t) {
    if (!m_settings.closeButton || t < 0.01f) {
        return;
    }
    CloseButton button{};
    bool hoveredButton = false;
    float alphaMul = 1.0f;

    if (m_hoverIndex >= 0 && m_hoverIndex < (int)m_items.size()) {
        if (m_items[m_hoverIndex]->closeRequestedAt) return;
        button = m_hoverButton;
        hoveredButton = m_hoverOnButton;
    } else {
        const int sel = SelectedIndex();
        if (sel < 0 || sel >= (int)m_items.size() || m_items[sel]->closeRequestedAt) return;
        const Item* selItem = m_items[sel].get();
        bool found = false;
        if (m_settings.style == AnimationStyle::Radial) {
            button = CloseButtonForSlice(sel);
            found = true;
        } else if (IsPanelStyle(m_settings.style)) {
            if (sel < (int)m_cells.size()) {
                button = CloseButtonForCell(m_cells[sel]);
                found = true;
            }
        } else {
            for (const DrawEntry& entry : m_drawList) {
                if (entry.item == selItem) {
                    button = CloseButtonForQuad(entry.quad);
                    found = true;
                    break;
                }
            }
        }
        if (!found) return;
        alphaMul = 0.78f;
    }

    const float r = button.radius;
    if (r <= 0) {
        return;
    }
    const float a = t * alphaMul;
    const float aspectX = GetDisplayStretchInfo(m_monitorHandle).compScaleX;
    const D2D1_ELLIPSE circle{button.center, r * aspectX, r};
    if (hoveredButton) {
        // Red, like the close buttons of Windows.
        m_brush->SetColor(D2D1::ColorF(0.77f, 0.17f, 0.11f, 0.95f * a));
    } else {
        m_brush->SetColor(D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.86f * a));
    }
    m_ctx->FillEllipse(circle, m_brush.get());
    m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.30f * a));
    m_ctx->DrawEllipse(circle, m_brush.get(), 1);

    const float arm = r * 0.36f;
    const float armX = arm * aspectX;
    const float stroke = std::max(1.5f, r * 0.14f);
    const D2D1_POINT_2F c = button.center;
    m_brush->SetColor(D2D1::ColorF(1, 1, 1, a));
    m_ctx->DrawLine({c.x - armX, c.y - arm}, {c.x + armX, c.y + arm},
                    m_brush.get(), stroke);
    m_ctx->DrawLine({c.x - armX, c.y + arm}, {c.x + armX, c.y - arm},
                    m_brush.get(), stroke);
}

struct EnumWindowsContext {
    // The window, and whether it's hidden (see WindowFilter).
    std::vector<std::pair<HWND, bool>> windows;
    const Settings* settings;
    const WindowFilter* filter;
    // Only the windows on this monitor, or on every one if null.
    HMONITOR monitor;
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* context = reinterpret_cast<EnumWindowsContext*>(lParam);
    const Settings& settings = *context->settings;
    bool hidden;
    // A minimized window counts as being on the monitor it was on.
    if (IsSwitchableWindow(hwnd, *context->filter, &hidden) &&
        (settings.includeMinimized || !IsIconic(hwnd)) &&
        (!context->monitor ||
         MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) ==
             context->monitor) &&
        !(settings.hideBars && IsBarWindow(hwnd)) &&
        !IsExcludedApp(hwnd, settings.excludedApps)) {
        context->windows.push_back({hwnd, hidden});
    }
    return context->windows.size() < (size_t)settings.maxWindows;
}

// The windows to show, in order, and whether each is hidden (see
// WindowFilter): those of every monitor, or of the switcher's one.
std::vector<std::pair<HWND, bool>> Switcher::FindWindows(
    bool allMonitors) const {
    EnumWindowsContext context{{}, &m_settings, &m_filter,
                               allMonitors ? nullptr : m_monitorHandle};
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&context));

    // EnumWindows returns the Z order, which puts topmost windows first. The
    // window that was in front must come first, like in the native switcher.
    auto it = std::find_if(context.windows.begin(), context.windows.end(),
                           [this](const auto& window) {
                               return window.first == m_previousForeground;
                           });
    if (it != context.windows.end()) {
        std::rotate(context.windows.begin(), it, it + 1);
    }
    return std::move(context.windows);
}

// Null if the window has no size.
std::unique_ptr<Item> Switcher::MakeItem(HWND hwnd, bool hidden) {
    auto item = std::make_unique<Item>();
    item->hwnd = hwnd;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    item->processId = pid;
    {
        std::wstring path = GetWindowProcessPath(hwnd);
        size_t sl = path.find_last_of(L"\\/");
        item->exeName = ToLower(sl == std::wstring::npos ? path : path.substr(sl + 1));
        if (item->exeName == L"steamwebhelper.exe") item->exeName = L"steam.exe";
    }
    item->minimized = IsIconic(hwnd);
    item->hidden = hidden;
    if (!GetWindowBounds(hwnd, item->minimized, &item->rect)) {
        return nullptr;
    }

    WCHAR title[256];
    const int length = GetWindowTextW(hwnd, title, ARRAYSIZE(title));
    item->title.assign(title, std::max(length, 0));

    item->icon = GetIconBitmap(hwnd);
    return item;
}

void Switcher::CollectWindows() {
    // The virtual desktop manager is only asked about hidden windows, and
    // only when some of them are shown.
    m_filter = {};
    m_filter.otherDesktops =
        m_settings.virtualDesktops == VirtualDesktops::All ||
        (m_settings.virtualDesktops == VirtualDesktops::SameAsWindows &&
         WindowsShowsAllDesktops());
    m_filter.managerHidden = m_settings.managerHiddenWindows;
    if (m_filter.otherDesktops || m_filter.managerHidden) {
        // Created for each session: the one it talks to lives in explorer,
        // and goes away when explorer restarts.
        HRESULT hr = CoCreateInstance(kCLSID_VirtualDesktopManager, nullptr,
                                      CLSCTX_ALL, IID_PPV_ARGS(m_desktops.put()));
        if (FAILED(hr)) {
            AppLog(L"VirtualDesktopManager failed: 0x%08X", (UINT)hr);
        }
        m_filter.desktops = m_desktops.get();
    }

    // Only the switcher's monitor, if asked; if it has no windows, all.
    m_allMonitors = !m_settings.currentMonitorOnly;
    auto windows = FindWindows(m_allMonitors);
    if (windows.empty() && !m_allMonitors) {
        m_allMonitors = true;
        windows = FindWindows(true);
    }

    m_items.clear();
    std::vector<std::unique_ptr<Item>> flat;
    for (const auto& [hwnd, hidden] : windows) {
        if (auto item = MakeItem(hwnd, hidden)) {
            flat.push_back(std::move(item));
        }
    }

    // Group windows of the same application (by exe name / ProcessId) into a stack.
    std::vector<std::unique_ptr<Item>> grouped;
    if (!m_settings.groupWindows) {
        grouped = std::move(flat);
    } else {
        for (auto& item : flat) {
            if (!item) continue;
            if (item->processId == 0 && item->exeName.empty()) {
                grouped.push_back(std::move(item));
                continue;
            }
            auto it = std::find_if(grouped.begin(), grouped.end(), [&](const std::unique_ptr<Item>& g) {
                if (!g) return false;
                if (!item->exeName.empty() && !g->exeName.empty()) {
                    return g->exeName == item->exeName;
                }
                return item->processId != 0 && g->processId == item->processId;
            });
            if (it == grouped.end()) {
                grouped.push_back(std::move(item));
            } else {
                (*it)->isGroup = true;
                (*it)->groupMembers.push_back(std::move(item));
            }
        }
    }

    // Pinned apps priority (by process exe name).
    if (!m_settings.pinnedApps.empty()) {
        auto isPinned = [&](const std::unique_ptr<Item>& it) {
            if (!it) return false;
            std::wstring path = GetWindowProcessPath(it->hwnd);
            size_t slash = path.find_last_of(L"\\/");
            std::wstring name = ToLower(slash == std::wstring::npos ? path : path.substr(slash + 1));
            return std::find(m_settings.pinnedApps.begin(), m_settings.pinnedApps.end(), name) != m_settings.pinnedApps.end();
        };
        std::stable_partition(grouped.begin(), grouped.end(), isPinned);
    }

    m_items = std::move(grouped);
}

// The allMonitorsKey key, with the currentMonitorOnly setting: shows the
// windows of every monitor, and pressed again, only the switcher's monitor's
// ones.
// The windows that stay slide to their new places, the ones coming in fly
// from where they are, and the ones left out fade away.
void Switcher::OnToggleMonitors() {
    if (!m_settings.currentMonitorOnly || m_items.empty() ||
        (m_state != State::Pending && m_state != State::Open)) {
        return;
    }
    const auto windows = FindWindows(!m_allMonitors);
    if (windows.empty()) {
        // The switcher's monitor has no windows: all of them stay.
        return;
    }
    m_allMonitors = !m_allMonitors;

    auto listed = [&windows](HWND hwnd) {
        return std::any_of(windows.begin(), windows.end(),
                           [hwnd](const auto& window) {
                               return window.first == hwnd;
                           });
    };
    // The selected window stays selected. If it's left out, the next one
    // that stays is.
    const int count = (int)m_items.size();
    const int selected = SelectedIndex();
    HWND selectedWindow = nullptr;
    for (int i = 0; i < count && !selectedWindow; i++) {
        HWND hwnd = m_items[(selected + i) % count]->hwnd;
        if (listed(hwnd)) {
            selectedWindow = hwnd;
        }
    }

    const double now = NowSeconds();
    std::vector<std::unique_ptr<Item>> items;
    std::vector<Item*> added;
    for (const auto& window : windows) {
        HWND hwnd = window.first;
        auto old = std::find_if(m_items.begin(), m_items.end(),
                                [hwnd](const auto& item) {
                                    return item && item->hwnd == hwnd;
                                });
        if (old != m_items.end()) {
            items.push_back(std::move(*old));
        } else if (auto item = MakeItem(hwnd, window.second)) {
            added.push_back(item.get());
            items.push_back(std::move(item));
        }
    }
    for (auto& item : m_items) {
        if (!item) {
            continue;
        }
        // Its last frame stays, for the animation.
        for (auto& m : item->groupMembers) {
            if (m) StopCapture(*m);
        }
        StopCapture(*item);
        if (item->hasLastPose) {
            m_closingItems.push_back({std::move(item), now});
        }
    }
    m_items = std::move(items);
    if (m_items.empty()) {
        // None of them could be shown.
        if (EndSwitching()) {
            OnCancel();
        }
        return;
    }

    int index = 0;
    for (size_t i = 0; i < m_items.size(); i++) {
        if (m_items[i]->hwnd == selectedWindow) {
            index = (int)i;
        }
    }
    // A flip still on its way keeps going.
    m_scroll = index + (m_scroll - (double)m_target);
    m_target = index;

    for (auto& item : m_items) {
        item->slideFrom = item->hasLastPose ? item->lastPose : FlatPose(*item);
        item->slides = m_state == State::Open;
    }
    m_slideStart = now;

    // The draw list points to the items.
    m_drawList.clear();
    m_hoverIndex = -1;
    m_titleIndex = -1;
    m_titleLayout = nullptr;
    ComputeLayout();

    if (m_capturing) {
        StartCaptures(added);
    }
    if (m_state == State::Open) {
        std::vector<HWND> addedWindows;
        for (Item* item : added) {
            if (!item->content && !item->placeholder) {
                item->placeholder = CreatePlaceholder(*item);
            }
            addedWindows.push_back(item->hwnd);
        }
        if (ShowsAppName(m_settings.style)) {
            LookUpAppNames(addedWindows);
        }
    }
}

BOOL CALLBACK CountMonitorsProc(HMONITOR, HDC, LPRECT, LPARAM data) {
    (*(int*)data)++;
    return TRUE;
}

// A place for a proxy of this size with one row or column of pixels on the
// switcher's monitor, and the rest on no monitor: past its bottom edge (under
// the taskbar, usually), or else its right, left or top one.
bool Switcher::FindEdgeProxyRect(SIZE size, RECT* rect) const {
    const RECT& m = m_monitor;
    const RECT candidates[] = {
        {m.left, m.bottom - 1, m.left + size.cx, m.bottom - 1 + size.cy},
        {m.right - 1, m.top, m.right - 1 + size.cx, m.top + size.cy},
        {m.left + 1 - size.cx, m.top, m.left + 1, m.top + size.cy},
        {m.left, m.top + 1 - size.cy, m.left + size.cx, m.top + 1},
    };
    for (const RECT& candidate : candidates) {
        int monitors = 0;
        EnumDisplayMonitors(nullptr, &candidate, CountMonitorsProc,
                            (LPARAM)&monitors);
        if (monitors == 1) {
            *rect = candidate;
            return true;
        }
    }
    return false;
}

bool Switcher::CreateProxy(Item& item, ProxyPlace place) {
    // Off-screen, it doesn't need a surface of its own. At the edge, it has
    // one, like any window, in case that's what the capture is missing.
    const DWORD exStyle =
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
        (place == ProxyPlace::OffScreen ? WS_EX_NOREDIRECTIONBITMAP : 0);
    item.proxy = CreateWindowExW(exStyle, kProxyClassName, L"", WS_POPUP, 0, 0,
                                 1, 1, nullptr, nullptr, g_module, nullptr);
    if (!item.proxy) {
        return false;
    }

    BOOL disableTransitions = TRUE;
    DwmSetWindowAttribute(item.proxy, DWMWA_TRANSITIONS_FORCEDISABLED,
                          &disableTransitions, sizeof(disableTransitions));

    SIZE size{};
    if (FAILED(DwmRegisterThumbnail(item.proxy, item.hwnd, &item.thumbnail)) ||
        FAILED(DwmQueryThumbnailSourceSize(item.thumbnail, &size)) ||
        size.cx <= 0 || size.cy <= 0) {
        return false;
    }

    DWM_THUMBNAIL_PROPERTIES properties{};
    properties.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE |
                         DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    properties.rcDestination = {0, 0, size.cx, size.cy};
    properties.fVisible = TRUE;
    properties.opacity = 255;
    properties.fSourceClientAreaOnly = FALSE;
    if (FAILED(DwmUpdateThumbnailProperties(item.thumbnail, &properties))) {
        return false;
    }

    RECT rect;
    if (place == ProxyPlace::OffScreen) {
        // To the left of all monitors, where nobody can see or click it.
        rect.left = GetSystemMetrics(SM_XVIRTUALSCREEN) - size.cx - 100;
        rect.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    } else if (!FindEdgeProxyRect(size, &rect)) {
        return false;
    }
    return SetWindowPos(item.proxy, HWND_BOTTOM, rect.left, rect.top, size.cx,
                        size.cy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void Switcher::StartCaptures() {
    m_capturing = true;
    UpdateHdr();
    std::vector<Item*> items;
    for (auto& item : m_items) {
        items.push_back(item.get());
    }
    StartCaptures(items);
}

void Switcher::StartCaptures(const std::vector<Item*>& items) {
    for (Item* item : items) {
        StartCapture(*item);
    }
}

// Whether every capture delivered its first frame, so the stack can open with
// the windows' content instead of placeholders.
bool Switcher::FirstFramesReady() {
    bool ready = true;
    for (auto& item : m_items) {
        PollFrames(*item);
        if (item->framePool && !item->content) {
            ready = false;
        }
    }
    return ready;
}

// A window that can't be captured is left with its icon.
void Switcher::StartCapture(Item& item) {
    if (!item.minimized && !item.hidden) {
        if (!TryCapture(item, item.hwnd)) {
            StopCapture(item);
        }
        return;
    }
    if (item.minimized && !m_settings.minimizedContent) {
        return;
    }

    // Where proxies were last captured comes first.
    ProxyPlace places[] = {ProxyPlace::OffScreen, ProxyPlace::MonitorEdge};
    if (m_edgeProxies) {
        std::swap(places[0], places[1]);
    }
    for (ProxyPlace place : places) {
        const bool edge = place == ProxyPlace::MonitorEdge;
        if (!CreateProxy(item, place)) {
            AppLog(L"Proxy failed for %p%s", item.hwnd,
                   edge ? L" at the monitor's edge" : L"");
        } else if (TryCapture(item, item.proxy)) {
            if (edge != m_edgeProxies) {
                AppLog(L"Proxies are captured %s now",
                       edge ? L"at the monitor's edge" : L"off-screen");
                m_edgeProxies = edge;
            }
            return;
        }
        StopCapture(item);
    }
}

// Whether the capture started. If not, the caller stops what's left of it.
bool Switcher::TryCapture(Item& item, HWND source) {
    // Logged with the error, so a report tells which step failed.
    PCWSTR step = L"CreateForWindow";
    try {
        auto factory =
            winrt::get_activation_factory<wgc::GraphicsCaptureItem>();
        com_ptr<IGraphicsCaptureItemInterop> interop;
        winrt::check_hresult(winrt::get_unknown(factory)->QueryInterface(
            kIID_IGraphicsCaptureItemInterop, interop.put_void()));
        winrt::check_hresult(interop->CreateForWindow(
            source, winrt::guid_of<wgc::GraphicsCaptureItem>(),
            winrt::put_abi(item.captureItem)));

        const auto size = item.captureItem.Size();
        if (size.Width <= 0 || size.Height <= 0) {
            return false;
        }

        step = L"CreateFreeThreaded";
        item.framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            m_captureDevice, CaptureFormat(), 2, size);
        item.poolSize = size;
        step = L"CreateCaptureSession";
        item.session = item.framePool.CreateCaptureSession(item.captureItem);

        // Both are optional: older builds lack them, and the border can be
        // enforced by policy.
        try {
            item.session.IsCursorCaptureEnabled(false);
        } catch (...) {
        }
        try {
            item.session.IsBorderRequired(false);
        } catch (...) {
        }

        step = L"StartCapture";
        item.session.StartCapture();
        return true;
    } catch (const winrt::hresult_error& e) {
        AppLog(L"Capture failed for %p%s at %s: 0x%08X", item.hwnd,
               item.proxy ? L" (through its proxy)" : L"", step,
               (UINT)e.code());
        return false;
    }
}

// HDR: half floats in scRGB, which keep what's brighter than SDR white.
wgdx::DirectXPixelFormat Switcher::CaptureFormat() const {
    return m_hdr ? wgdx::DirectXPixelFormat::R16G16B16A16Float
                 : wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
}

void Switcher::StopCapture(Item& item) {
    try {
        if (item.session) {
            item.session.Close();
        }
        if (item.framePool) {
            item.framePool.Close();
        }
    } catch (...) {
    }
    item.session = nullptr;
    item.framePool = nullptr;
    item.captureItem = nullptr;

    if (item.thumbnail) {
        DwmUnregisterThumbnail(item.thumbnail);
        item.thumbnail = nullptr;
    }
    if (item.proxy) {
        DestroyWindow(item.proxy);
        item.proxy = nullptr;
    }
}

// A texture for captured frames, in their format, and a bitmap showing it.
// Both are set only if both could be made.
HRESULT Switcher::CreateFrameTexture(UINT width,
                                     UINT height,
                                     com_ptr<ID3D11Texture2D>& texture,
                                     com_ptr<ID2D1Bitmap1>& bitmap) {
    const DXGI_FORMAT format =
        m_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    com_ptr<ID3D11Texture2D> newTexture;
    com_ptr<ID2D1Bitmap1> newBitmap;
    HRESULT hr = m_d3dDevice->CreateTexture2D(&desc, nullptr, newTexture.put());
    if (SUCCEEDED(hr)) {
        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(format, D2D1_ALPHA_MODE_PREMULTIPLIED));
        hr = m_ctx->CreateBitmapFromDxgiSurface(
            newTexture.as<IDXGISurface>().get(), &props, newBitmap.put());
    }
    if (SUCCEEDED(hr)) {
        texture = newTexture;
        bitmap = newBitmap;
    }
    return hr;
}

// HDR: turns the captured frame (scRGB, in the shared texture) into the
// window's content in SDR's terms (see UpdateHdr).
HRESULT Switcher::ConvertHdrFrame(Item& item, UINT width, UINT height) {
    if (!item.content || item.content->GetPixelSize().width != width ||
        item.content->GetPixelSize().height != height) {
        item.content =
            CreateTargetBitmap(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!item.content) {
            return E_FAIL;
        }
    }

    const D2D1_RECT_F frame{0, 0, (float)width, (float)height};
    m_clampScRgb->SetInput(0, m_hdrFrame.get());
    m_ctx->SetTarget(item.content.get());
    m_ctx->BeginDraw();
    m_ctx->DrawImage(m_fromScRgb.get(), nullptr, &frame,
                     D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                     D2D1_COMPOSITE_MODE_SOURCE_COPY);
    const HRESULT hr = m_ctx->EndDraw();
    m_ctx->SetTarget(nullptr);
    return hr;
}

// Takes the newest frame of the window, if a new one came. Returns whether
// it did.
bool Switcher::PollFrames(Item& item) {
    if (!item.framePool) {
        return false;
    }

    try {
        wgc::Direct3D11CaptureFrame latest{nullptr};
        while (auto frame = item.framePool.TryGetNextFrame()) {
            if (latest) {
                latest.Close();
            }
            latest = frame;
        }
        if (!latest) {
            return false;
        }

        const auto contentSize = latest.ContentSize();
        com_ptr<IDirect3DDxgiInterfaceAccess> access;
        winrt::check_hresult(
            winrt::get_unknown(latest.Surface())
                ->QueryInterface(kIID_IDirect3DDxgiInterfaceAccess,
                                 access.put_void()));
        com_ptr<ID3D11Texture2D> source;
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(source.put())));

        D3D11_TEXTURE2D_DESC sourceDesc;
        source->GetDesc(&sourceDesc);
        const UINT width = std::min((UINT)std::max(contentSize.Width, 1),
                                    sourceDesc.Width);
        const UINT height = std::min((UINT)std::max(contentSize.Height, 1),
                                     sourceDesc.Height);

        // The frame is copied to the window's own texture, which its content
        // shows. With HDR, it goes to a texture shared by every window
        // instead, grown to fit the largest, and is then turned into the
        // window's content.
        D3D11_TEXTURE2D_DESC desc{};
        if (m_hdr) {
            if (m_hdrFrameTexture) {
                m_hdrFrameTexture->GetDesc(&desc);
            }
            if (desc.Width < width || desc.Height < height) {
                winrt::check_hresult(CreateFrameTexture(
                    std::max(width, desc.Width), std::max(height, desc.Height),
                    m_hdrFrameTexture, m_hdrFrame));
            }
        } else {
            if (item.texture) {
                item.texture->GetDesc(&desc);
            }
            if (!item.texture || desc.Width != width || desc.Height != height) {
                winrt::check_hresult(CreateFrameTexture(
                    width, height, item.texture, item.content));
            }
        }

        const D3D11_BOX box{0, 0, 0, width, height, 1};
        m_d3dContext->CopySubresourceRegion(
            m_hdr ? m_hdrFrameTexture.get() : item.texture.get(), 0, 0, 0, 0,
            source.get(), 0, &box);
        latest.Close();
        if (m_hdr) {
            winrt::check_hresult(ConvertHdrFrame(item, width, height));
        }

        if (contentSize.Width > 0 && contentSize.Height > 0 &&
            (contentSize.Width != item.poolSize.Width ||
             contentSize.Height != item.poolSize.Height)) {
            item.framePool.Recreate(m_captureDevice, CaptureFormat(), 2,
                                    contentSize);
            item.poolSize = contentSize;
        }
        return true;
    } catch (const winrt::hresult_error& e) {
        AppLog(L"Frame update failed for %p: 0x%08X", item.hwnd,
               (UINT)e.code());
        StopCapture(item);
        return false;
    }
}

void Switcher::Teardown() {
    for (auto& item : m_items) {
        for (auto& m : item->groupMembers) {
            if (m) StopCapture(*m);
        }
        StopCapture(*item);
    }
    m_drawList.clear();
    m_groupBadges.clear();
    m_groupMemberRects.clear();
    m_groupMemberCloseBtns.clear();
    m_groupPanelIndex = -1;
    m_groupPanelHover = -1;
    m_groupPanelHoverClose = false;
    m_hoverBadgeIndex = -1;
    m_commitHwnd = nullptr;
    m_items.clear();
    m_closingItems.clear();
    m_titleLayout = nullptr;
    m_titleIndex = -1;
    m_capturing = false;
    // As large as the largest window: not kept while idle. The effect holds
    // on to it too.
    if (m_clampScRgb) {
        m_clampScRgb->SetInput(0, nullptr);
    }
    m_hdrFrame = nullptr;
    m_hdrFrameTexture = nullptr;
    m_filter = {};
    m_desktops = nullptr;
    m_largeIconsPending = false;
    WatchRawMouse(false);
}

void Switcher::ShowOverlay() {
    const UINT width = (UINT)(m_monitor.right - m_monitor.left);
    const UINT height = (UINT)(m_monitor.bottom - m_monitor.top);
    // Moved to the session's monitor while still hidden, so nothing is
    // presented while it's on the previous session's monitor: that could
    // keep a session on a faster monitor at the slower one's frame rate
    // (#6934).
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_monitor.left, m_monitor.top, width,
                 height, SWP_NOACTIVATE);
    if (!EnsureSwapChain(width, height)) {
        HandleDeviceLost();
        return;
    }
    // Before the background, which is the wallpaper if this fails. The black
    // floor styles have their own background.
    if (m_settings.background == BackgroundMode::LiveDesktop &&
        !HasBlackFloor(m_settings.style)) {
        ShowBackdrop();
    }
    UpdateBackground();
    UpdateFrameRate();
    if (!m_capturing) {
        StartCaptures();
    }
    // App names and large icons, usually found after an earlier session
    // already. Before the cards below, which show the icons. Large icons
    // that take longer come during the first frames.
    if (ShowsAppName(m_settings.style)) {
        std::vector<HWND> windows;
        for (const auto& item : m_items) {
            windows.push_back(item->hwnd);
        }
        LookUpAppNames(windows);
    }
    m_largeIconsPending = false;
    if (ShowsLargeIcons(m_settings.style)) {
        LoadSessionLargeIcons(kLargeIconOpenBudget);
    }
    // Windows still without a picture show a card with their icon. Made only
    // now, so a quick Alt+Tab, which never shows the stack, doesn't pay for
    // them.
    for (auto& item : m_items) {
        if (!item->content && !item->placeholder) {
            item->placeholder = CreatePlaceholder(*item);
        }
    }
    m_accent = VisibleAccent(GetAccentColor());
    m_redraw = true;
    // The mouse stick counts the motion from here on.
    m_stickCursorKnown = false;
    m_stickX = m_stickY = 0;
    m_stickMoveX = m_stickMoveY = 0;
    m_rawX = m_rawY = 0;
    WatchRawMouse(m_settings.style == AnimationStyle::Radial);
    m_ringOpen = 0;

    m_open = {0, 1, NowSeconds(), m_settings.animationDurationMs / 1000.0,
              false};
    m_lastFrame = NowSeconds();
    m_state = State::Open;

    // Present the first frame (identical to the desktop) before showing the
    // window, so nothing stale ever appears.
    RenderFrame();
    if (m_state != State::Open) {
        return;
    }
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_monitor.left, m_monitor.top, width,
                 height, SWP_NOACTIVATE | SWP_SHOWWINDOW);

    // A full-screen game in front keeps drawing, and Windows gives the GPU to
    // the app with the focus first: the switcher would run at half its frame
    // rate or less (Counter-Strike 2). It takes the focus then, like the
    // native Alt+Tab. Only for a window it lists, not the desktop.
    if (!m_hasFocus && IsFullScreenWindow(m_previousForeground) &&
        std::any_of(m_items.begin(), m_items.end(), [&](const auto& item) {
            return item->hwnd == m_previousForeground;
        })) {
        TakeFocus();
    }
}

void Switcher::BeginClose(bool commit) {
    const double now = NowSeconds();
    const float current = m_open.Value(now);
    m_open = {current, 0, now,
              m_settings.animationDurationMs * 0.85 / 1000.0 * current, true};
    m_commit = commit;
    m_selectedOnTopWhenFlat = commit;
    m_state = State::Closing;

    if (commit && m_settings.switchSoundEnabled && !m_settings.switchSoundPath.empty()) {
        AppPlaySwitchSound(g_module, m_settings.switchSoundPath, g_switchSoundVolume.load());
    }

    // Bring the chosen window up right away, behind the overlay, so the
    // desktop revealed as the switcher fades out already matches where the
    // windows are flying to. Otherwise the old front window shows through
    // while they move (a double image when frames come slowly). Minimized
    // windows wait for the end, so their restore animation stays hidden, and
    // so do always-on-top ones, which would come up above the overlay, and
    // hidden ones, whose virtual desktop or workspace is switched to.
    m_activatedEarly = false;
    HWND target = CommitTarget();
    bool hidden = false;
    if (m_commit && target) {
        for (const auto& it : m_items) {
            if (it->hwnd == target) { hidden = it->hidden; break; }
            for (const auto& gm : it->groupMembers) {
                if (gm && gm->hwnd == target) { hidden = gm->hidden; break; }
            }
        }
    }
    if (target && !hidden && !IsIconic(target) &&
        !(GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        ActivateWindow(target);
        m_activatedEarly = true;
    }
}

// The window to switch to when the session ends, if any.
HWND Switcher::CommitTarget() const {
    if (m_commit) {
        if (m_commitHwnd) return m_commitHwnd;
        const int selected = SelectedIndex();
        return selected >= 0 ? m_items[selected]->hwnd : nullptr;
    }
    // Canceled after the switcher took the focus: give it back.
    return m_hasFocus ? m_previousForeground : nullptr;
}

void Switcher::FinishClose() {
    HWND target = m_activatedEarly ? nullptr : CommitTarget();
    m_activatedEarly = false;
    if (target) {
        ActivateWindow(target);
        // Give DWM a frame to bring the window up before revealing it.
        DwmFlush();
    }
    EndSession();
}

void Switcher::EndSession() {
    HideOverlay();
    Teardown();
    m_state = State::Idle;
    // Nobody is waiting now, so check whether the device should move to this
    // monitor's GPU, and the cached icons (see GetIconBitmap).
    PostMessageW(m_hwnd, WM_APP_MOVE_DEVICE, 0, 0);
    PostMessageW(m_hwnd, WM_APP_REFRESH_ICONS, 0, 0);
}

// The window that gets the focus when switching to a window: its last active
// popup (e.g. an open dialog), if it can take it.
HWND ActivationTarget(HWND hwnd) {
    HWND popup = GetLastActivePopup(hwnd);
    if (!popup || !IsWindowVisible(popup) || !IsWindowEnabled(popup)) {
        popup = hwnd;
    }
    return popup;
}

// A full-screen window that stays always on top while it's in front (SDL's
// full-screen windows do, e.g. Counter-Strike 2's) keeps covering the window
// switched to, which only gets the focus. It's put right under that window,
// which also takes its always-on-top away; SDL sets it again when the game is
// in front again. Only borderless full-screen windows (see
// IsFullScreenWindow), so windows pinned on top by the user keep their pin.
// Asynchronously, so a busy game can't hold the switcher up.
void LowerFullScreenWindow(HWND left, HWND target) {
    HMONITOR monitor;
    if (!left || left == target || !IsWindow(left) ||
        !(GetWindowLongPtrW(left, GWL_EXSTYLE) & WS_EX_TOPMOST) ||
        (GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST) ||
        !IsFullScreenWindow(left, &monitor)) {
        return;
    }
    // A minimized window comes back where it was, which may be this monitor.
    if (!IsIconic(target) &&
        MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST) != monitor) {
        return;
    }
    WCHAR className[64] = L"";
    GetClassNameW(left, className, ARRAYSIZE(className));
    AppLog(L"Full-screen window %p (%s, style %08X) put under %p", left,
           className, (UINT)GetWindowLongPtrW(left, GWL_STYLE), target);
    SetWindowPos(left, target, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                     SWP_ASYNCWINDOWPOS);
}

void Switcher::ActivateWindow(HWND hwnd) {
    if (!IsWindow(hwnd)) {
        return;
    }
    LowerFullScreenWindow(m_previousForeground, hwnd);

    // Input first, which allows this process to change the foreground. A
    // restore asked for before that can leave the window activated but still
    // minimized (console windows do).
    SendDummyKeyPress();
    const bool minimized = IsIconic(hwnd);
    if (minimized) {
        ShowWindowAsync(hwnd, SW_RESTORE);
    }
    // Some windows ignore the restore, and the foreground can be refused
    // (e.g. while a fullscreen game holds on to it): check, and try again.
    if (!SetForegroundWindow(ActivationTarget(hwnd)) || minimized) {
        m_restoreWnd = hwnd;
        m_restoreTries = 0;
        SetTimer(m_hwnd, kRestoreTimerId, kRestoreCheckMs, nullptr);
    }
}

void Switcher::StopRestoreCheck() {
    if (m_restoreWnd) {
        KillTimer(m_hwnd, kRestoreTimerId);
        m_restoreWnd = nullptr;
    }
}

// The window switched to is still minimized or not in front: ask again. A
// restore is asked the way the taskbar does it, then directly (without
// waiting for its app, which may be busy).
void Switcher::CheckRestored() {
    HWND hwnd = m_restoreWnd;
    if (!hwnd || !IsWindow(hwnd)) {
        StopRestoreCheck();
        return;
    }
    HWND popup = ActivationTarget(hwnd);
    const bool minimized = IsIconic(hwnd) != FALSE;
    HWND foreground = GetForegroundWindow();
    if (!minimized && foreground == popup) {
        StopRestoreCheck();
        return;
    }
    if (m_restoreTries >= kMaxRestoreTries) {
        // Names the window that kept the foreground (e.g. a fullscreen game).
        WCHAR className[64] = L"";
        if (foreground) {
            GetClassNameW(foreground, className, ARRAYSIZE(className));
        }
        AppLog(L"Couldn't switch to %p%s (%p, %s, in front)", hwnd,
               minimized ? L", still minimized" : L"", foreground, className);
        StopRestoreCheck();
        return;
    }

    m_restoreTries++;
    SendDummyKeyPress();
    if (minimized) {
        if (m_restoreTries == 1) {
            PostMessageW(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
        } else {
            ShowWindowAsync(hwnd, SW_RESTORE);
        }
    }
    SetForegroundWindow(popup);
}

void Switcher::ComputeLayout() {
    m_redraw = true;
    m_width = (float)(m_monitor.right - m_monitor.left);
    m_height = (float)(m_monitor.bottom - m_monitor.top);
    m_focal = m_width * 0.95f;

    const int count = std::max((int)m_items.size(), 1);
    const float spacing = m_settings.stackSpacing;
    // Long stacks are compressed so that the last window stays on screen.
    const float density = std::min(1.0f, 7.0f / std::max(count - 1, 1)) * spacing;

    switch (m_settings.style) {
        case AnimationStyle::Native:
            // Never laid out: nothing is shown with this style.
            break;

        case AnimationStyle::Flip3D:
            // Like Flip 3D, the stack recedes up and to the left.
            m_boxWidth = m_width * 0.48f;
            m_boxHeight = m_height * 0.50f;
            m_frontX = m_width * 0.12f;
            m_frontY = m_height * 0.05f;
            m_stepX = -m_width * 0.065f * density;
            m_stepY = -m_height * 0.04f * density;
            m_stepZ = m_width * 0.07f * density;
            break;

        case AnimationStyle::Cascade:
            // A deck tilted backwards, receding upwards.
            m_boxWidth = m_width * 0.52f;
            m_boxHeight = m_height * 0.50f;
            m_frontX = 0;
            m_frontY = m_height * 0.10f;
            m_stepX = 0;
            m_stepY = -m_height * 0.075f * density;
            m_stepZ = m_width * 0.09f * density;
            break;

        case AnimationStyle::CoverFlow:
            m_boxWidth = m_width * 0.42f;
            m_boxHeight = m_height * 0.55f;
            m_frontX = m_width * 0.27f;  // Distance of the first side window.
            m_frontY = -m_height * 0.02f;
            m_stepX = m_width * 0.075f * spacing;
            m_stepY = 0;
            m_stepZ = m_width * 0.22f;  // How far back the sides are.
            break;

        case AnimationStyle::ITab:
        case AnimationStyle::ITabTitle:
        case AnimationStyle::ITabBackground:
        case AnimationStyle::ITabBackgroundTitle:
            // Proportions of the selected window's width W: the first side
            // window is 0.8 W from the middle, each next one 0.19 W further,
            // all 0.4 W back, standing on the floor. Close enough that their
            // content stays readable. W leaves room for about five windows on
            // each side.
            m_boxWidth = m_width * 0.30f;
            m_boxHeight = m_height * 0.42f;
            m_floorY = m_height * 0.14f;
            m_frontX = m_boxWidth * 0.80f;  // Distance of the first side window.
            m_frontY = 0;
            m_stepX = m_boxWidth * 0.19f * spacing;
            m_stepY = 0;
            m_stepZ = m_boxWidth * 0.40f;  // How far back the sides are.
            break;

        case AnimationStyle::Carousel:
            m_boxWidth = m_width * 0.38f;
            m_boxHeight = m_height * 0.45f;
            m_frontX = 0;
            m_frontY = m_height * 0.08f;
            m_stepX = m_width * 0.30f * spacing;  // Ring radius.
            m_stepY = 0;
            m_stepZ = 2 * kPi / std::max(count, 5);  // Angle per window.
            break;

        case AnimationStyle::Grid: {
            // As many columns as make the cells closest to a 16:10 window.
            const float areaWidth = m_width * 0.92f;
            const float areaHeight = m_height * 0.78f;
            m_gridColumns = std::clamp(
                (int)std::ceil(std::sqrt(count * areaWidth / areaHeight / 1.6f)),
                1, count);
            m_gridRows = (count + m_gridColumns - 1) / m_gridColumns;
            m_boxWidth = areaWidth / m_gridColumns;
            m_boxHeight = areaHeight / m_gridRows;
            m_frontX = 0;
            m_frontY = m_height * 0.05f - m_height / 2;  // Top of the grid.
            m_stepX = m_stepY = m_stepZ = 0;
            break;
        }

        case AnimationStyle::Helix:
            m_boxWidth = m_width * 0.36f;
            m_boxHeight = m_height * 0.40f;
            m_frontX = 0;
            m_frontY = m_height * 0.02f;
            m_stepX = m_width * 0.28f * spacing;   // Radius.
            m_stepY = m_height * 0.09f * spacing;  // Rise per window.
            m_stepZ = 0.75f;                       // Angle per window.
            break;

        case AnimationStyle::Fan:
            m_boxWidth = m_width * 0.34f;
            m_boxHeight = m_height * 0.42f;
            m_frontX = 0;
            m_frontY = m_height * 0.95f;           // Pivot, below the screen.
            m_stepX = m_height * 0.95f;            // Distance to the pivot.
            m_stepY = 0;
            m_stepZ = 0.16f * spacing;             // Angle per window.
            break;

        case AnimationStyle::Panorama:
            m_boxWidth = m_width * 0.26f;
            m_boxHeight = m_height * 0.36f;
            m_frontX = 0;
            m_frontY = -m_height * 0.02f;
            m_stepX = m_width * 1.4f;              // Wall radius.
            m_stepY = 0;
            m_stepZ = m_width * 0.29f * spacing / m_stepX;  // Angle per window.
            break;

        case AnimationStyle::Tunnel:
            m_boxWidth = m_width * 0.42f;
            m_boxHeight = m_height * 0.44f;
            m_frontX = 0;
            m_frontY = m_height * 0.08f;
            m_stepX = 0;
            m_stepY = -m_height * 0.06f * density;  // Deeper ones peek above.
            m_stepZ = m_width * 0.12f * density;
            break;

        case AnimationStyle::Windows11:
        case AnimationStyle::Thumbnails:
        case AnimationStyle::IconRow:
        case AnimationStyle::List:
        case AnimationStyle::Classic:
            ComputePanelLayout();
            break;

        case AnimationStyle::Radial:
            ComputeRadialLayout();
            break;

        case AnimationStyle::Rolodex:
            m_boxWidth = m_width * 0.36f;
            m_boxHeight = m_height * 0.30f;
            m_frontX = 0;
            m_frontY = -m_height * 0.04f;
            m_stepX = m_height * 0.42f * spacing;  // Wheel radius.
            m_stepY = 0;
            m_stepZ = 0.75f;                       // Angle per window.
            break;

        case AnimationStyle::Cube:
            // Each window is a face of a cube turning around its vertical
            // axis. All faces are as wide as the cube, so the edges meet.
            m_boxWidth = m_width * 0.40f;
            m_boxHeight = m_height * 0.46f;
            m_frontX = 0;
            m_frontY = -m_height * 0.02f;
            m_stepX = m_boxWidth / 2;  // Half the cube's side.
            m_stepY = 0;
            m_stepZ = kPi / 2;  // Angle per window.
            break;

        case AnimationStyle::Sphere: {
            // Windows on a spiral around a ball, from the selected one in
            // the middle of its face. Each window is a step further around
            // and a little lower; one turn later, the windows are a step
            // lower, in the next band. Steps get smaller with more windows,
            // so all of them fit on the ball once, from top to bottom.
            m_boxWidth = m_width * 0.25f;
            m_boxHeight = m_height * 0.30f;
            m_frontX = 0;
            m_frontY = -m_height * 0.01f;
            m_stepX = m_height * 0.40f * spacing;  // Radius.
            // Longitude per window, at most about a window's width. Over
            // count windows, the bands then reach count * step^2 / (4 pi)
            // up and down, which stays within kMaxLatitude.
            constexpr float kMaxLatitude = 1.15f;
            m_stepZ = std::min(
                std::clamp(m_boxWidth * 0.95f / m_stepX, 0.3f, 1.0f),
                2 * std::sqrt(kPi * kMaxLatitude / count));
            // Latitude per window: one step per turn.
            m_stepY = m_stepZ * m_stepZ / (2 * kPi);
            break;
        }

        case AnimationStyle::Shuffle:
            // A deck of cards: the front one is lifted over the deck and
            // slid in at the back.
            m_boxWidth = m_width * 0.46f;
            m_boxHeight = m_height * 0.48f;
            m_frontX = 0;
            m_frontY = m_height * 0.12f;
            m_stepX = 0;
            m_stepY = -m_height * 0.02f * density;
            m_stepZ = m_width * 0.035f * density;
            break;

        case AnimationStyle::Domino:
            // Windows standing in a row: the front one falls over.
            m_boxWidth = m_width * 0.30f;
            m_boxHeight = m_height * 0.42f;
            m_frontX = -m_width * 0.16f;
            m_frontY = m_height * 0.06f;
            m_stepX = m_width * 0.10f * density;
            m_stepY = 0;
            m_stepZ = m_width * 0.15f * density;
            break;
    }
}

Pose Switcher::FlatPose(const Item& item) const {
    Pose pose;
    pose.x = (item.rect.left + item.rect.right) / 2.0f - m_monitor.left -
             m_width / 2;
    pose.y = (item.rect.top + item.rect.bottom) / 2.0f - m_monitor.top -
             m_height / 2;
    // Windows that aren't on the screen fade in and out instead.
    const bool offScreen = item.minimized || item.hidden;
    pose.scale = offScreen ? 0.85f : 1.0f;
    pose.opacity = offScreen ? 0.0f : 1.0f;
    return pose;
}

// The pose of a window in the switcher. For the stacked styles, `rel` is the
// slot (0 is the front, negative is leaving the front). For the others, it's
// the signed distance from the selected window.
Pose Switcher::LayoutPose(const Item& item, int index, float rel) const {
    Pose pose;
    const float fit =
        std::min({m_boxWidth / item.Width(), m_boxHeight / item.Height(), 1.0f});
    pose.scale = fit;
    const float tilt = m_settings.tiltRadians;
    const float distance = std::fabs(rel);
    const float side = rel < 0 ? -1.0f : 1.0f;

    switch (m_settings.style) {
        case AnimationStyle::Native:
            break;

        case AnimationStyle::Flip3D:
        case AnimationStyle::Cascade: {
            const bool flip = m_settings.style != AnimationStyle::Cascade;
            if (flip) {
                pose.angleY = tilt;
            } else {
                pose.angleX = tilt;
            }
            if (rel >= 0) {
                pose.x = m_frontX + rel * m_stepX;
                pose.y = m_frontY + rel * m_stepY;
                pose.z = rel * m_stepZ;
                pose.brightness = 1 - std::min(rel * 0.07f, 0.55f);
            } else if (flip) {
                // Leaving the front: fly towards the viewer and fade out.
                pose.x = m_frontX - rel * m_width * 0.22f;
                pose.y = m_frontY - rel * m_height * 0.10f;
                pose.z = rel * m_focal * 0.45f;
                pose.opacity = (1 + rel) * (1 + rel);
            } else {
                // Leaving the front: drop down and fade out.
                pose.x = m_frontX;
                pose.y = m_frontY - rel * m_height * 0.45f;
                pose.z = rel * m_focal * 0.25f;
                pose.opacity = (1 + rel) * (1 + rel);
            }
            break;
        }

        case AnimationStyle::CoverFlow: {
            // The selected window faces the viewer; the others are turned
            // towards it on both sides.
            const float inner = std::min(distance, 1.0f);
            const float outer = std::max(distance - 1, 0.0f);
            pose.x = side * (inner * m_frontX + outer * m_stepX);
            pose.y = m_frontY;
            pose.z = inner * m_stepZ + outer * m_width * 0.01f;
            pose.angleY =
                std::clamp(rel, -1.0f, 1.0f) * std::min(tilt * 2.2f, 1.3f);
            pose.brightness = 1 - inner * 0.2f - std::min(outer * 0.04f, 0.3f);
            pose.opacity = std::clamp(8 - distance, 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::ITab:
        case AnimationStyle::ITabTitle:
        case AnimationStyle::ITabBackground:
        case AnimationStyle::ITabBackgroundTitle: {
            // The selected window faces the viewer. The others are turned
            // 60 degrees to face the middle (their edge nearer the middle
            // farther away), side by side, each a little further back so the
            // ones nearer the middle cover them. Their bottom edges rest on
            // the floor.
            const float inner = std::min(distance, 1.0f);
            const float outer = std::max(distance - 1, 0.0f);
            pose.x = side * (inner * m_frontX + outer * m_stepX);
            pose.y = m_floorY - item.Height() * fit / 2;
            pose.z = inner * m_stepZ + outer * m_width * 0.012f;
            pose.angleY = -std::clamp(rel, -1.0f, 1.0f) * 1.05f;
            pose.brightness = 1 - inner * 0.1f - std::min(outer * 0.03f, 0.3f);
            pose.opacity = std::clamp(10 - distance, 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Carousel: {
            // A ring seen slightly from above, rotating around its center.
            const float angle = rel * m_stepZ;
            pose.x = m_stepX * std::sin(angle);
            pose.z = m_stepX * (1 - std::cos(angle));
            pose.y = m_frontY - pose.z * 0.18f;
            pose.angleY = angle * 0.55f;
            pose.brightness = 1 - (1 - std::cos(angle)) * 0.22f;
            pose.opacity = std::clamp(3.5f - std::fabs(angle), 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Grid: {
            const int row = index / m_gridColumns;
            const int column = index % m_gridColumns;
            const int inRow = std::min(
                m_gridColumns, (int)m_items.size() - row * m_gridColumns);
            const float selected = std::max(0.0f, 1 - distance);
            // The window size setting only resizes the window inside its
            // cell, so the grid always fits on the screen.
            const float cellFit = std::min(m_boxWidth * 0.88f / item.Width(),
                                           m_boxHeight * 0.84f / item.Height());
            pose.scale = std::min(std::min(cellFit, 1.0f) *
                                      m_settings.windowSize,
                                  cellFit) *
                         (1 + selected * 0.05f);
            pose.x = (column - (inRow - 1) / 2.0f) * m_boxWidth;
            pose.y = m_frontY + (row + 0.5f) * m_boxHeight;
            pose.z = -selected * m_width * 0.02f;
            pose.brightness = 0.72f + selected * 0.28f;
            pose.highlight = selected;
            break;
        }

        case AnimationStyle::Helix: {
            // A spiral around a vertical axis: earlier windows go up and
            // around, later ones down and around.
            const float angle = rel * m_stepZ;
            pose.x = m_stepX * std::sin(angle);
            pose.z = m_stepX * (1 - std::cos(angle));
            pose.y = m_frontY + rel * m_stepY;
            pose.angleY = angle * 0.6f;
            pose.brightness = 1 - (1 - std::cos(angle)) * 0.22f;
            pose.opacity = std::clamp(3.6f - std::fabs(angle), 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Fan: {
            // Like playing cards held in a hand, around a pivot below.
            const float angle = rel * m_stepZ;
            const float selected = std::max(0.0f, 1 - distance);
            pose.x = m_stepX * std::sin(angle);
            pose.y = m_frontY - m_stepX * std::cos(angle) -
                     selected * m_height * 0.05f;
            pose.z = distance * m_width * 0.004f - selected * m_width * 0.02f;
            pose.angleZ = angle;
            pose.brightness = 0.8f + selected * 0.2f;
            pose.opacity = std::clamp((1.45f - std::fabs(angle)) * 3, 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Panorama: {
            // A row of windows on a wall curving around the viewer.
            const float angle = rel * m_stepZ;
            const float selected = std::max(0.0f, 1 - distance);
            pose.x = m_stepX * std::sin(angle);
            pose.y = m_frontY;
            pose.z = -m_stepX * (1 - std::cos(angle)) * 0.25f -
                     selected * m_width * 0.02f;
            pose.angleY = -angle * 0.8f;
            pose.scale = fit * (1 + selected * 0.08f);
            pose.brightness = 0.7f + selected * 0.3f;
            pose.highlight = selected;
            pose.opacity = std::clamp(4.5f - distance, 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Tunnel:
            // Windows sink into a twisting tunnel.
            pose.x = m_frontX;
            pose.y = m_frontY;
            if (rel >= 0) {
                pose.y += rel * m_stepY;
                pose.z = rel * m_stepZ;
                pose.angleZ = rel * 0.3f;
                pose.brightness = 1 - std::min(rel * 0.09f, 0.6f);
            } else {
                // Leaving the front: spin towards the viewer and fade out.
                pose.z = rel * m_focal * 0.4f;
                pose.angleZ = rel * 0.6f;
                pose.opacity = (1 + rel) * (1 + rel);
            }
            break;

        case AnimationStyle::Windows11:
        case AnimationStyle::Thumbnails: {
            // The window shrinks into its thumbnail.
            const D2D1_RECT_F& thumbnail = m_thumbnails[index];
            const float selected = std::max(0.0f, 1 - distance);
            pose.x = (thumbnail.left + thumbnail.right) / 2 - m_width / 2;
            pose.y = (thumbnail.top + thumbnail.bottom) / 2 - m_height / 2;
            pose.z = -selected * m_width * 0.002f;
            pose.scale =
                std::min((thumbnail.right - thumbnail.left) / item.Width(),
                         (thumbnail.bottom - thumbnail.top) / item.Height()) *
                (1 + selected * 0.03f);
            break;
        }

        case AnimationStyle::IconRow:
        case AnimationStyle::List:
        case AnimationStyle::Classic:
            // No thumbnails: the windows fade out where they are.
            pose = FlatPose(item);
            pose.opacity = 0;
            break;

        case AnimationStyle::Radial: {
            // The window shrinks into its slice, where its icon shows up.
            const float angle = RadialAngle(index);
            const float middle = (m_ringOuter + m_ringInner) / 2;
            pose.x = middle * std::cos(angle);
            pose.y = middle * std::sin(angle);
            pose.scale =
                m_ringIcon * 1.5f / std::max(item.Width(), item.Height());
            pose.opacity = 0;
            break;
        }

        case AnimationStyle::Rolodex: {
            // A wheel around a horizontal axis: earlier windows roll over the
            // top, later ones under the bottom.
            const float angle = rel * m_stepZ;
            pose.x = m_frontX;
            pose.y = m_frontY + m_stepX * std::sin(angle);
            pose.z = m_stepX * (1 - std::cos(angle));
            pose.angleX = -angle;
            pose.brightness = 1 - (1 - std::cos(angle)) * 0.45f;
            // Fade out before the back side of the wheel comes around.
            pose.opacity = std::clamp((1.9f - std::fabs(angle)) * 2, 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Cube: {
            // Faces turn around the cube's center; only the front one and,
            // while turning, the one coming in are seen.
            const float angle = rel * m_stepZ;
            const float half = m_stepX;
            // Whatever the window's shape: as wide as the cube, and windows
            // taller than the cube are squeezed to its height.
            pose.scale = 2 * half / item.Width();
            pose.squeeze =
                std::min(1.0f, m_boxHeight / (item.Height() * pose.scale));
            pose.x = half * std::sin(angle);
            pose.y = m_frontY;
            pose.z = half * (1 - std::cos(angle)) + half * 0.35f;
            pose.angleY = angle;
            pose.brightness = 0.45f + 0.55f * std::max(std::cos(angle), 0.0f);
            pose.opacity = std::clamp((1 - distance) * 30, 0.0f, 1.0f);
            break;
        }

        case AnimationStyle::Sphere: {
            // See ComputeLayout. Earlier windows go left and up, later ones
            // right and down. Only the front of the ball is shown.
            const float selected = std::max(0.0f, 1 - distance);
            const float latitude = -rel * m_stepY;
            const float longitude = rel * m_stepZ;
            const float facing = std::cos(longitude) * std::cos(latitude);
            pose.x = m_stepX * std::sin(longitude) * std::cos(latitude);
            pose.y = m_frontY - m_stepX * std::sin(latitude);
            pose.z = m_stepX * (1 - facing) - selected * m_stepX * 0.2f;
            pose.angleY = longitude;
            pose.angleX = latitude;
            // Small enough for a step between neighbours, both along a band
            // and between bands, and smaller towards the top and bottom,
            // where the bands are shorter.
            const float cell = m_stepX * m_stepZ;
            pose.scale = std::min({fit, cell * 0.92f / item.Width(),
                                   cell * 0.85f / item.Height()}) *
                         std::max(std::cos(latitude), 0.5f) *
                         (1 + selected * 0.25f);
            pose.brightness = 0.45f + 0.55f * std::max(facing, 0.0f);
            pose.highlight = selected;
            pose.opacity = std::clamp((facing - 0.3f) * 4, 0.0f, 1.0f);
            // Also faded out at both ends of the spiral, where a window
            // jumps from one end to the other. Not with a few windows: the
            // ends are then next to the selected one.
            if (m_items.size() > 4) {
                const float ends = m_items.size() / 2.0f - distance;
                pose.opacity *= std::clamp(ends * 1.5f, 0.0f, 1.0f);
            }
            break;
        }

        case AnimationStyle::Shuffle: {
            const int count = (int)m_items.size();
            if (rel >= 0) {
                // A slightly untidy deck.
                pose.x = m_frontX;
                pose.y = m_frontY + rel * m_stepY;
                pose.z = rel * m_stepZ;
                pose.angleZ = ((index % 3) - 1) * 0.035f * std::min(rel, 1.0f);
                pose.brightness = 1 - std::min(rel * 0.06f, 0.5f);
            } else {
                // Leaving the front: lifted over the deck in an arc, then
                // slid in at the back.
                const float progress = -rel;
                const float arc = std::sin(progress * kPi);
                const float back = (float)std::max(count - 1, 1);
                pose.x = m_frontX + arc * m_width * 0.16f;
                pose.y = m_frontY + progress * back * m_stepY -
                         arc * m_height * 0.62f;
                pose.z = progress * back * m_stepZ;
                pose.angleX = arc * 0.8f;
                pose.angleZ = -arc * 0.35f;
                pose.brightness = 1 - std::min(progress * back * 0.06f, 0.5f);
            }
            break;
        }

        case AnimationStyle::Domino: {
            const float halfHeight = item.Height() * fit / 2;
            if (rel >= 0) {
                pose.x = m_frontX + rel * m_stepX;
                pose.y = m_frontY;
                pose.z = rel * m_stepZ;
                pose.angleY = -0.35f;
                pose.brightness = 1 - std::min(rel * 0.08f, 0.55f);
            } else {
                // Leaving the front: falls towards the viewer, around its
                // bottom edge, and fades out.
                const float progress = -rel;
                const float fall = progress * 1.45f;
                pose.x = m_frontX;
                pose.y = m_frontY + halfHeight - halfHeight * std::cos(fall);
                // Unlike x and y, z isn't scaled by the window size later.
                pose.z = -halfHeight * m_settings.windowSize * std::sin(fall);
                pose.angleX = -fall;
                pose.angleY = -0.35f * (1 - progress);
                pose.opacity = 1 - progress * progress;
            }
            break;
        }
    }
    return pose;
}

Quad Switcher::Project(const Pose& pose, float width, float height) const {
    const float halfWidth = width * pose.scale / 2;
    const float halfHeight = height * pose.scale * pose.squeeze / 2;
    const float cosY = std::cos(pose.angleY), sinY = std::sin(pose.angleY);
    const float cosX = std::cos(pose.angleX), sinX = std::sin(pose.angleX);
    const float cosZ = std::cos(pose.angleZ), sinZ = std::sin(pose.angleZ);
    const float corners[4][2] = {{-halfWidth, -halfHeight},
                                 {halfWidth, -halfHeight},
                                 {halfWidth, halfHeight},
                                 {-halfWidth, halfHeight}};

    Quad quad;
    for (int i = 0; i < 4; i++) {
        // Roll in the screen plane, turn around the vertical axis, then tilt
        // (positive tilts the top away from the viewer).
        const float localX = corners[i][0] * cosZ - corners[i][1] * sinZ;
        const float localY = corners[i][0] * sinZ + corners[i][1] * cosZ;
        const float turnedZ = localX * sinY;
        const float x = pose.x + localX * cosY;
        const float y = pose.y + localY * cosX + turnedZ * sinX;
        const float z = pose.z + turnedZ * cosX - localY * sinX;
        const float k = m_focal / std::max(m_focal + z, m_focal * 0.05f);
        quad.p[i] = {m_width / 2 + x * k, m_height / 2 + y * k};
    }
    return quad;
}

void Switcher::BuildDrawList(float t) {
    m_drawList.clear();
    const int count = (int)m_items.size();
    const int selected = SelectedIndex();

    const bool panel = IsPanelStyle(m_settings.style);
    const double now = NowSeconds();
    const float slide = (float)std::clamp(
        (now - m_slideStart) / kSlideAnimationSeconds, 0.0, 1.0);
    auto add = [&](int index, int chain, float rel, float fade) {
        Item* item = m_items[index].get();
        Pose layout = LayoutPose(*item, index, rel);
        layout.opacity *= fade;
        if (!panel) {
            // Window size: zoom the whole arrangement around the screen
            // center (the grid does it in LayoutPose). Depth: how far back
            // the windows behind go.
            if (m_settings.style != AnimationStyle::Grid) {
                layout.x *= m_settings.windowSize;
                layout.y *= m_settings.windowSize;
                layout.scale *= m_settings.windowSize;
            }
            if (IsSolidStyle(m_settings.style)) {
                layout.z *= m_settings.windowSize;
            } else if (layout.z > 0) {
                layout.z *= m_settings.depth;
            }
        }

        // Drawing order: the real Z order while flat, depth in the switcher.
        float flatOrder = (float)index;
        if (m_selectedOnTopWhenFlat && index == selected) {
            flatOrder = -1;
        }
        const float depthOrder = layout.z / (m_width * 0.05f);

        DrawEntry entry;
        entry.item = item;
        entry.chain = chain;
        entry.pose = LerpPose(FlatPose(*item), layout, t);
        if (chain == 0) {
            if (item->slides && slide < 1) {
                entry.pose = LerpPose(item->slideFrom, entry.pose,
                                      EaseOutQuart(slide));
            }
            item->lastPose = entry.pose;
            item->hasLastPose = true;
        }
        entry.order = Lerp(flatOrder, depthOrder, t);
        entry.quad = Project(entry.pose, item->Width(), item->Height());
        if (entry.pose.opacity > 0.003f) {
            m_drawList.push_back(entry);
        }
    };

    const bool stacked = m_settings.style == AnimationStyle::Flip3D ||
                         m_settings.style == AnimationStyle::Cascade ||
                         m_settings.style == AnimationStyle::Tunnel ||
                         m_settings.style == AnimationStyle::Shuffle ||
                         m_settings.style == AnimationStyle::Domino;
    for (int i = 0; i < count; i++) {
        if (count == 1) {
            add(i, 0, 0, 1);
            continue;
        }
        const float slot = PositiveMod((float)(i - m_scroll), (float)count);
        if (!stacked) {
            // Signed distance from the selected window, wrapping around.
            add(i, 0, slot >= count / 2.0f ? slot - count : slot, 1);
        } else if (slot <= count - 1) {
            add(i, 0, slot, 1);
        } else if (m_settings.style == AnimationStyle::Shuffle) {
            // The card itself travels to the back of the deck.
            add(i, 0, slot - count, 1);
        } else {
            // Wrapping from the front to the back of the stack.
            const float leaving = slot - count;  // In (-1, 0).
            add(i, 0, leaving, 1);
            add(i, 1, slot, -leaving);
        }
    }

    // Closed windows shrink and fade out where they were.
    std::erase_if(m_closingItems, [now](const ClosingItem& closing) {
        return now - closing.start >= kCloseAnimationSeconds;
    });
    for (ClosingItem& closing : m_closingItems) {
        const float progress = (float)std::clamp(
            (now - closing.start) / kCloseAnimationSeconds, 0.0, 1.0);
        Item* item = closing.item.get();
        DrawEntry entry;
        entry.item = item;
        entry.chain = 0;
        entry.pose = item->lastPose;
        entry.pose.scale *= 1 - 0.25f * EaseOutQuart(progress);
        entry.pose.opacity *= (1 - progress) * (1 - progress);
        entry.pose.highlight = 0;
        entry.order = entry.pose.z / (m_width * 0.05f) - 0.01f;
        entry.quad = Project(entry.pose, item->Width(), item->Height());
        m_drawList.push_back(entry);
    }

    std::stable_sort(m_drawList.begin(), m_drawList.end(),
                     [](const DrawEntry& a, const DrawEntry& b) {
                         return a.order > b.order;
                     });
}

// Lays out the 2D panel styles: every window gets a cell, which may hold a
// thumbnail, an icon and a title, and the cells flow in rows (or, for the
// list, in columns) inside a panel.
void Switcher::ComputePanelLayout() {
    const int count = (int)m_items.size();
    m_cells.assign(count, {});
    m_thumbnails.assign(count, {});
    m_iconRects.assign(count, {});
    m_labelRects.assign(count, {});
    m_caption = {};
    m_labelFormat = nullptr;
    for (auto& item : m_items) {
        item->label = nullptr;
    }
    if (!count) {
        return;
    }

    const AnimationStyle style = m_settings.style;
    const bool vertical = style == AnimationStyle::List;
    const float spacing = m_settings.stackSpacing;
    // Follows the monitor's scaling, like the system's own text.
    const float font = std::round(14 * m_dpiScale);
    m_labelFontSize = font;

    // Cell geometry relative to the cell's top-left corner, for one window.
    struct CellLayout {
        D2D1_SIZE_F size;
        D2D1_RECT_F thumbnail, icon, label;
    };
    auto cellFor = [&](int index, float scale) {
        const Item& item = *m_items[index];
        CellLayout cell{};
        switch (style) {
            case AnimationStyle::Windows11:
            case AnimationStyle::Thumbnails: {
                const float height = std::round(m_height * 0.17f * scale);
                const float width = std::round(
                    std::clamp(height * item.Width() / item.Height(),
                               height * 0.75f, height * 1.9f));
                const float pad = std::round(height * 0.07f);
                const float label = std::round(font * 2.1f);
                const float icon = std::round(font * 1.35f);
                cell.size = {width + 2 * pad, label + height + 2 * pad};
                const float thumbnailTop =
                    style == AnimationStyle::Windows11 ? pad + label : pad;
                const float labelTop =
                    style == AnimationStyle::Windows11 ? pad : pad + height;
                cell.thumbnail = {pad, thumbnailTop, pad + width,
                                  thumbnailTop + height};
                const float iconTop = std::round(labelTop + (label - icon) / 2);
                cell.icon = {pad, iconTop, pad + icon, iconTop + icon};
                cell.label = {pad + icon + std::round(font * 0.55f), labelTop,
                              pad + width, labelTop + label};
                break;
            }

            case AnimationStyle::IconRow: {
                const float icon = std::round(font * 3 * scale);
                const float width = std::round(font * 11 * scale);
                const float pad = std::round(font * 0.9f * scale);
                const float label = std::round(font * 2.1f);
                const float iconLeft = std::round((width - icon) / 2);
                cell.size = {width, pad + icon + font * 0.5f + label + pad};
                cell.icon = {iconLeft, pad, iconLeft + icon, pad + icon};
                cell.label = {pad, pad + icon + font * 0.5f, width - pad,
                              pad + icon + font * 0.5f + label};
                break;
            }

            case AnimationStyle::List: {
                const float height = std::round(font * 2.7f * scale);
                const float width =
                    std::round(std::min(m_width * 0.34f, font * 30));
                const float icon = std::round(font * 1.45f);
                const float pad = std::round(font * 0.8f);
                const float iconTop = std::round((height - icon) / 2);
                cell.size = {width, height};
                cell.icon = {pad, iconTop, pad + icon, iconTop + icon};
                cell.label = {pad + icon + std::round(font * 0.7f), 0,
                              width - pad, height};
                break;
            }

            case AnimationStyle::Classic:
            default: {
                const float size = std::round(font * 3.6f * scale);
                const float icon = std::round(font * 2.4f * scale);
                const float offset = std::round((size - icon) / 2);
                cell.size = {size, size};
                cell.icon = {offset, offset, offset + icon, offset + icon};
                break;
            }
        }
        return cell;
    };

    float gap;
    switch (style) {
        case AnimationStyle::Windows11:
        case AnimationStyle::Thumbnails:
            gap = std::round(m_height * 0.01f * spacing);
            break;
        case AnimationStyle::IconRow:
            gap = std::round(font * 0.4f * spacing);
            break;
        case AnimationStyle::List:
            gap = std::round(font * 0.25f * spacing);
            break;
        default:
            gap = std::round(font * 0.15f * spacing);
            break;
    }
    // The classic switcher shows at most 7 icons per row.
    const int maxPerLine = style == AnimationStyle::Classic ? 7 : count;
    const float maxLine = vertical ? m_height * 0.78f : m_width * 0.86f;
    const float maxAcross = vertical ? m_width * 0.86f : m_height * 0.78f;

    // Flow the cells into lines, shrinking them until everything fits.
    std::vector<CellLayout> cells(count);
    std::vector<int> lineOf(count);
    std::vector<float> lineLengths, lineThickness;
    float scale = 1;
    for (int attempt = 0; attempt < 10; attempt++) {
        lineLengths.clear();
        lineThickness.clear();
        int inLine = 0;
        for (int i = 0; i < count; i++) {
            cells[i] = cellFor(i, scale);
            const float along = vertical ? cells[i].size.height
                                         : cells[i].size.width;
            const float across = vertical ? cells[i].size.width
                                          : cells[i].size.height;
            if (lineLengths.empty() || inLine >= maxPerLine ||
                lineLengths.back() + gap + along > maxLine) {
                lineLengths.push_back(along);
                lineThickness.push_back(across);
                inLine = 1;
            } else {
                lineLengths.back() += gap + along;
                lineThickness.back() = std::max(lineThickness.back(), across);
                inLine++;
            }
            lineOf[i] = (int)lineLengths.size() - 1;
        }
        float total = gap * (lineThickness.size() - 1);
        for (float thickness : lineThickness) {
            total += thickness;
        }
        if (total <= maxAcross) {
            break;
        }
        scale *= 0.85f;
    }

    // Classic and list lines start at the same edge; the others are centered.
    const bool centerLines = style != AnimationStyle::Classic &&
                             style != AnimationStyle::List;
    float totalAcross = gap * (lineThickness.size() - 1);
    for (float thickness : lineThickness) {
        totalAcross += thickness;
    }
    const float longest =
        *std::max_element(lineLengths.begin(), lineLengths.end());

    float lineStart = 0, along = 0;
    float across = std::round(
        ((vertical ? m_width : m_height) - totalAcross) / 2);
    for (int i = 0; i < count; i++) {
        const int line = lineOf[i];
        if (i > 0 && lineOf[i - 1] != line) {
            across += lineThickness[line - 1] + gap;
        }
        if (i == 0 || lineOf[i - 1] != line) {
            const float length = centerLines ? lineLengths[line] : longest;
            lineStart = std::round(
                ((vertical ? m_height : m_width) - length) / 2);
            along = lineStart;
        }

        const CellLayout& cell = cells[i];
        const float x = vertical ? across : along;
        const float y = vertical ? along : across;
        auto offset = [x, y](const D2D1_RECT_F& r) {
            return D2D1_RECT_F{x + r.left, y + r.top, x + r.right,
                               y + r.bottom};
        };
        m_cells[i] = {x, y, x + cell.size.width, y + cell.size.height};
        m_thumbnails[i] = offset(cell.thumbnail);
        m_iconRects[i] = offset(cell.icon);
        m_labelRects[i] = offset(cell.label);
        along += (vertical ? cell.size.height : cell.size.width) + gap;
    }

    m_panel = m_cells[0];
    for (const D2D1_RECT_F& cell : m_cells) {
        m_panel.left = std::min(m_panel.left, cell.left);
        m_panel.top = std::min(m_panel.top, cell.top);
        m_panel.right = std::max(m_panel.right, cell.right);
        m_panel.bottom = std::max(m_panel.bottom, cell.bottom);
    }
    const float margin = std::round(font * (style == AnimationStyle::Classic
                                                ? 0.9f
                                                : 1.1f));
    m_panel = {m_panel.left - margin, m_panel.top - margin,
               m_panel.right + margin, m_panel.bottom + margin};

    if (style == AnimationStyle::Classic) {
        // The title of the selected window goes in a box under the icons.
        const float height = std::round(font * 2.2f);
        m_caption = {m_panel.left + margin, m_panel.bottom,
                     m_panel.right - margin, m_panel.bottom + height};
        m_panel.bottom = m_caption.bottom + margin;
    }
}

// The selection slides between neighboring cells. When it wraps around from
// the last window to the first, it fades instead of crossing the panel.
D2D1_RECT_F Switcher::SelectionCell(float* opacity) const {
    const int count = (int)m_cells.size();
    const double base = std::floor(m_scroll);
    const float fraction = (float)(m_scroll - base);
    const int from = PositiveMod((long long)base, count);
    const int to = PositiveMod((long long)base + 1, count);

    if (to == 0 && count > 2) {
        *opacity = std::fabs(fraction - 0.5f) * 2;
        return m_cells[fraction < 0.5f ? from : to];
    }

    *opacity = 1;
    const D2D1_RECT_F& a = m_cells[from];
    const D2D1_RECT_F& b = m_cells[to];
    return {Lerp(a.left, b.left, fraction), Lerp(a.top, b.top, fraction),
            Lerp(a.right, b.right, fraction),
            Lerp(a.bottom, b.bottom, fraction)};
}

// Panel and selection background, drawn under the thumbnails.
void Switcher::DrawPanelBack(float t) {
    if (m_settings.style == AnimationStyle::Radial) {
        DrawRadialBack(t);
        return;
    }
    if (m_cells.empty()) {
        return;
    }

    if (m_settings.style == AnimationStyle::Classic) {
        // Windows XP: a beige panel with a blue frame.
        m_brush->SetColor(D2D1::ColorF(0.925f, 0.914f, 0.847f, t));
        m_ctx->FillRectangle(m_panel, m_brush.get());
        m_brush->SetColor(D2D1::ColorF(0.0f, 0.24f, 0.65f, t));
        m_ctx->DrawRectangle(m_panel, m_brush.get(), 2);
        return;
    }

    const float radius = m_settings.style == AnimationStyle::Thumbnails
                             ? 0.0f
                             : std::round(m_height / 135);
    const int themeId = g_theme.load();
    const bool isNewYear = (themeId == 7);
    D2D1_COLOR_F panelBg = D2D1::ColorF(0.11f, 0.11f, 0.12f, 0.82f * t);
    D2D1_COLOR_F panelBrd = D2D1::ColorF(1, 1, 1, 0.08f * t);
    D2D1_COLOR_F cellCol = D2D1::ColorF(1, 1, 1, 0.07f * t * 1.0f);
    float brdW = 1.0f;
    if (isNewYear) {
        panelBg = D2D1::ColorF(0.05f, 0.12f, 0.16f, 0.88f * t);
        panelBrd = D2D1::ColorF(0.98f, 0.80f, 0.34f, 0.48f * t);
        cellCol = D2D1::ColorF(0.98f, 0.82f, 0.38f, 0.14f * t);
        brdW = 1.5f;
    } else if (themeId == 10) {
        panelBg = D2D1::ColorF(0.04f, 0.04f, 0.05f, 0.90f * t);
        panelBrd = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * t);
        cellCol = D2D1::ColorF(0.843f, 0.098f, 0.129f, 0.24f * t);
        brdW = 1.2f;
    }
    std::wstring customAcc = AppStringSetting::make(L"altTabAccentColor").get();
    if (!customAcc.empty() && _wcsicmp(customAcc.c_str(), L"theme") != 0) {
        cellCol = D2D1::ColorF(m_accent.r, m_accent.g, m_accent.b, 0.26f * t);
    }
    m_brush->SetColor(panelBg);
    m_ctx->FillRoundedRectangle({m_panel, radius, radius}, m_brush.get());
    m_brush->SetColor(panelBrd);
    m_ctx->DrawRoundedRectangle({m_panel, radius, radius}, m_brush.get(), brdW);

    float opacity;
    const D2D1_RECT_F cell = SelectionCell(&opacity);
    cellCol.a *= opacity;
    m_brush->SetColor(cellCol);
    m_ctx->FillRoundedRectangle({cell, radius, radius}, m_brush.get());
}

bool Switcher::EnsureLabelFormat() {
    if (m_labelFormat) {
        return true;
    }
    const bool classic = m_settings.style == AnimationStyle::Classic;
    IDWriteFontCollection* fontColl = nullptr;
    const wchar_t* face = NexusTheme::ResolveUiFontFace(
        NexusTheme::g_uiFontMode.load(std::memory_order_relaxed), g_theme.load(),
        m_dwriteFactory.get(), classic ? L"Tahoma" : L"Segoe UI Variable Text", &fontColl);
    const bool isDot = (fontColl != nullptr);
    if (FAILED(m_dwriteFactory->CreateTextFormat(
            face, fontColl,
            classic ? DWRITE_FONT_WEIGHT_BOLD : (isDot ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL),
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            isDot ? std::max(10.0f, m_labelFontSize * 0.90f) : m_labelFontSize, L"", m_labelFormat.put()))) {
        return false;
    }
    m_labelFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    m_labelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0,
                                   0};
    com_ptr<IDWriteInlineObject> ellipsis;
    m_dwriteFactory->CreateEllipsisTrimmingSign(m_labelFormat.get(),
                                                ellipsis.put());
    m_labelFormat->SetTrimming(&trimming, ellipsis.get());
    return true;
}

// Draws a window title in a rectangle, vertically centered.
void Switcher::DrawLabel(Item& item,
                         const D2D1_RECT_F& rect,
                         bool centered,
                         D2D1_COLOR_F color) {
    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0 || !EnsureLabelFormat()) {
        return;
    }
    if (!item.label || item.labelWidth != width) {
        item.label = nullptr;
        item.labelWidth = width;
        if (FAILED(m_dwriteFactory->CreateTextLayout(
                item.title.c_str(), (UINT32)item.title.size(),
                m_labelFormat.get(), width, height, item.label.put()))) {
            return;
        }
    }
    item.label->SetTextAlignment(centered ? DWRITE_TEXT_ALIGNMENT_CENTER
                                          : DWRITE_TEXT_ALIGNMENT_LEADING);
    item.label->SetMaxHeight(height);
    m_brush->SetColor(color);
    m_ctx->DrawTextLayout({rect.left, rect.top}, item.label.get(),
                          m_brush.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Icons, titles and the selection border, drawn over the thumbnails.
void Switcher::DrawPanelFront(float t) {
    if (m_settings.style == AnimationStyle::Radial) {
        DrawRadialFront(t);
        return;
    }
    if (m_cells.empty() || m_items.empty()) {
        return;
    }
    const AnimationStyle style = m_settings.style;
    const bool classic = style == AnimationStyle::Classic;

    float opacity;
    const D2D1_RECT_F cell = SelectionCell(&opacity);
    if (classic) {
        m_brush->SetColor(D2D1::ColorF(0.19f, 0.42f, 0.77f, 0.25f * t * opacity));
        m_ctx->FillRectangle(cell, m_brush.get());
        m_brush->SetColor(D2D1::ColorF(0.19f, 0.42f, 0.77f, t * opacity));
        m_ctx->DrawRectangle(cell, m_brush.get(), 2);
    } else {
        const float radius = style == AnimationStyle::Thumbnails
                                 ? 0.0f
                                 : std::round(m_height / 135);
        const float border = std::max(2.0f, std::round(m_height / 360));
        const D2D1_RECT_F rect{cell.left + border / 2, cell.top + border / 2,
                               cell.right - border / 2,
                               cell.bottom - border / 2};
        m_brush->SetColor(
            D2D1::ColorF(m_accent.r, m_accent.g, m_accent.b, t * opacity));
        m_ctx->DrawRoundedRectangle({rect, radius, radius}, m_brush.get(),
                                    border);
    }

    const float labelOpacity = t * t;
    for (size_t i = 0; i < m_items.size(); i++) {
        Item& item = *m_items[i];
        const D2D1_RECT_F& icon = m_iconRects[i];
        if (item.icon && icon.right > icon.left) {
            m_ctx->DrawBitmap(item.icon.get(), icon, t,
                              D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
        if (!classic && labelOpacity > 0.01f) {
            DrawLabel(item, m_labelRects[i], style == AnimationStyle::IconRow,
                      D2D1::ColorF(1, 1, 1, 0.92f * labelOpacity));
        }
    }

    if (classic && labelOpacity > 0.01f) {
        // Sunken box with the title of the window under the selection.
        m_brush->SetColor(D2D1::ColorF(0.98f, 0.98f, 0.96f, t));
        m_ctx->FillRectangle(m_caption, m_brush.get());
        m_brush->SetColor(D2D1::ColorF(0.5f, 0.5f, 0.5f, t));
        m_ctx->DrawRectangle(m_caption, m_brush.get(), 1);

        const int index = PositiveMod((long long)std::round(m_scroll),
                                      (int)m_items.size());
        const float pad = std::round(m_labelFontSize * 0.5f);
        DrawLabel(*m_items[index],
                  {m_caption.left + pad, m_caption.top, m_caption.right - pad,
                   m_caption.bottom},
                  false, D2D1::ColorF(0, 0, 0, labelOpacity));
    }
}

////////////////////////////////////////////////////////////////////////////////
// Radial style.

// The wheel turns this much (radians, clockwise) into place while opening,
// and back while closing.
constexpr float kRingOpeningTurn = 0.45f;
// The mouse stick (see UpdateRadialStick), in pixels at 100% scaling: the
// motion that points at a slice, and the most that's kept, so a turn to
// another direction answers quickly.
constexpr float kStickDeadZone = 22;
constexpr float kStickReach = 80;

// The slot of a wheel with `count` slices of `span` radians, clockwise from
// the top, in the direction (dx, dy) from its center.
int RadialSlot(float dx, float dy, float span, int count) {
    const float turn = std::atan2(dy, dx) + kPi / 2;
    return PositiveMod((long long)std::floor(turn / span + 0.5f), count);
}

// Lays out the radial style: a ring with one slice per window, clockwise
// from the top (the window in front), around a disk with the selected
// window's app name and title. The ring follows the shorter side of the
// monitor, so it fits any screen shape, and grows with more windows, with a
// wider hole, where the slices are narrowest.
void Switcher::ComputeRadialLayout() {
    m_cells.clear();
    m_thumbnails.clear();
    m_iconRects.clear();
    m_labelRects.clear();
    m_caption = {};
    m_ringTextIndex = -1;
    m_ringNameLayout = nullptr;
    m_ringTitleLayout = nullptr;
    m_ringNameFormat = nullptr;
    m_ringTitleFormat = nullptr;
    m_sliceShape = nullptr;
    m_pointerShape = nullptr;
    m_stickShape = nullptr;
    m_diskFill = nullptr;

    const int count = std::max((int)m_items.size(), 1);
    const float side = std::min(m_width, m_height);
    const float more = std::clamp((count - 4) / 16.0f, 0.0f, 1.0f);
    const float outer = std::round(side * Lerp(0.30f, 0.40f, more));
    const float inner = std::round(outer * Lerp(0.43f, 0.52f, more));
    m_ringOuter = outer;
    m_ringInner = inner;
    m_ringGap = std::max(3.0f, std::round(side * 0.0065f));
    m_ringDisk = inner - m_ringGap * 2.2f;
    m_ringSpan = 2 * kPi / count;
    const float middle = (outer + inner) / 2;
    m_ringIcon = std::round(
        std::max(std::min({(outer - inner) * 0.42f,
                           (middle * m_ringSpan - m_ringGap) * 0.5f,
                           52 * m_dpiScale}),
                 10.0f));
    // With room for the selected slice, which moves out a little.
    const float reach = outer * 1.05f + m_ringGap * 1.5f;
    m_panel = {m_width / 2 - reach, m_height / 2 - reach, m_width / 2 + reach,
               m_height / 2 + reach};

    if (!m_d2dFactory) {
        return;
    }
    if (!m_roundStroke) {
        const D2D1_STROKE_STYLE_PROPERTIES properties =
            D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        m_d2dFactory->CreateStrokeStyle(&properties, nullptr, 0,
                                        m_roundStroke.put());
    }

    // One slice, pointing right: two arcs, and two edges, each half a gap
    // from the line between this slice and the next. Its corners are rounded
    // by circles touching an edge and an arc.
    com_ptr<ID2D1GeometrySink> sink;
    if (FAILED(m_d2dFactory->CreatePathGeometry(m_sliceShape.put())) ||
        FAILED(m_sliceShape->Open(sink.put()))) {
        m_sliceShape = nullptr;
        return;
    }
    auto addArc = [&](D2D1_POINT_2F to, float radius,
                      D2D1_SWEEP_DIRECTION sweep) {
        const D2D1_ARC_SEGMENT arc{to, {radius, radius}, 0, sweep,
                                   D2D1_ARC_SIZE_SMALL};
        sink->AddArc(&arc);
    };
    constexpr auto kClockwise = D2D1_SWEEP_DIRECTION_CLOCKWISE;
    if (count == 1) {
        // A whole ring.
        sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
        for (float radius : {outer, inner}) {
            sink->BeginFigure({radius, 0}, D2D1_FIGURE_BEGIN_FILLED);
            addArc({-radius, 0}, radius, kClockwise);
            addArc({radius, 0}, radius, kClockwise);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        }
    } else {
        const float offset = m_ringGap / 2;
        const float corner =
            std::max(0.0f, std::min({side * 0.012f, (outer - inner) * 0.18f,
                                     (inner * m_ringSpan - m_ringGap) * 0.3f}));
        struct Corners {
            D2D1_POINT_2F edgeOuter, arcOuter, edgeInner, arcInner;
        };
        // The edge at -half a slice (sign -1) or +half (sign 1), with its
        // inside towards the slice's middle.
        auto cornersOf = [&](float sign) {
            const float angle = sign * m_ringSpan / 2;
            const D2D1_POINT_2F along{std::cos(angle), std::sin(angle)};
            const D2D1_POINT_2F inside{sign * std::sin(angle),
                                       -sign * std::cos(angle)};
            auto at = [&](float a, float b) {
                return D2D1_POINT_2F{along.x * a + inside.x * b,
                                     along.y * a + inside.y * b};
            };
            const float away = offset + corner;
            const float outerAlong = std::sqrt(std::max(
                0.0f, (outer - corner) * (outer - corner) - away * away));
            const float innerAlong = std::sqrt(std::max(
                0.0f, (inner + corner) * (inner + corner) - away * away));
            const D2D1_POINT_2F outerCenter = at(outerAlong, away);
            const D2D1_POINT_2F innerCenter = at(innerAlong, away);
            const float toOuter = outer / (outer - corner);
            const float toInner = inner / (inner + corner);
            return Corners{at(outerAlong, offset),
                           {outerCenter.x * toOuter, outerCenter.y * toOuter},
                           at(innerAlong, offset),
                           {innerCenter.x * toInner, innerCenter.y * toInner}};
        };
        const Corners first = cornersOf(-1);
        const Corners second = cornersOf(1);
        sink->BeginFigure(first.edgeOuter, D2D1_FIGURE_BEGIN_FILLED);
        addArc(first.arcOuter, corner, kClockwise);
        addArc(second.arcOuter, outer, kClockwise);
        addArc(second.edgeOuter, corner, kClockwise);
        sink->AddLine(second.edgeInner);
        addArc(second.arcInner, corner, kClockwise);
        addArc(first.arcInner, inner, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE);
        addArc(first.edgeInner, corner, kClockwise);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    }
    if (FAILED(sink->Close())) {
        m_sliceShape = nullptr;
    }

    // Arcs centered on the right: the pointer, in the dark lane around the
    // disk, and the mouse stick's mark, inside the disk's edge.
    auto makeArc = [&](com_ptr<ID2D1PathGeometry>& shape, float radius,
                       float half) {
        com_ptr<ID2D1GeometrySink> arcSink;
        if (FAILED(m_d2dFactory->CreatePathGeometry(shape.put())) ||
            FAILED(shape->Open(arcSink.put()))) {
            shape = nullptr;
            return;
        }
        arcSink->BeginFigure(
            {radius * std::cos(half), -radius * std::sin(half)},
            D2D1_FIGURE_BEGIN_HOLLOW);
        const D2D1_ARC_SEGMENT arc{{radius * std::cos(half),
                                    radius * std::sin(half)},
                                   {radius, radius},
                                   0,
                                   kClockwise,
                                   D2D1_ARC_SIZE_SMALL};
        arcSink->AddArc(&arc);
        arcSink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (FAILED(arcSink->Close())) {
            shape = nullptr;
        }
    };
    makeArc(m_pointerShape, inner - m_ringGap * 1.55f,
            std::min(m_ringSpan * 0.38f, 0.6f));
    makeArc(m_stickShape, m_ringDisk - m_ringGap * 0.8f, 0.28f);
}

// The direction of the middle of the slice at index, in radians (0 points
// right, clockwise; the first slice is at the top).
float Switcher::RadialAngle(int index) const {
    return -kPi / 2 + index * m_ringSpan;
}

// How much the item at index is the selected one, from 0 to 1, eased. The
// selection glides from slice to slice with the flip animation.
float Switcher::RadialSelection(int index) const {
    const int count = (int)m_items.size();
    if (count <= 1) {
        return count ? 1.0f : 0.0f;
    }
    float distance = PositiveMod((float)(index - m_scroll), (float)count);
    distance = std::min(distance, count - distance);
    const float s = std::clamp(1 - distance, 0.0f, 1.0f);
    return s * s * (3 - 2 * s);
}

// The wheel grows in while it opens, and again a little after a window
// closed and the slices were made over (see RemoveClosedItems).
float Switcher::RingScale() const {
    const float slide = (float)std::clamp(
        (NowSeconds() - m_slideStart) / kSlideAnimationSeconds, 0.0, 1.0);
    return Lerp(0.86f, 1.0f, m_ringOpen) *
           Lerp(0.96f, 1.0f, EaseOutQuart(slide));
}

// From the slice's shape (pointing right from the center) to the slice at
// index: turned into its place, with the opening turn, and, if selected,
// moved out and made a little larger.
D2D1::Matrix3x2F Switcher::SliceTransform(int index) const {
    const float selected = RadialSelection(index);
    const float angle =
        RadialAngle(index) - (1 - m_ringOpen) * kRingOpeningTurn;
    const float scale = RingScale() * (1 + 0.035f * selected);
    // A single window's slice is the whole ring: it stays centered.
    const float out =
        m_items.size() > 1 ? m_ringGap * 1.3f * selected : 0.0f;
    return D2D1::Matrix3x2F::Scale(scale, scale) *
           D2D1::Matrix3x2F::Rotation(angle * 180 / kPi) *
           D2D1::Matrix3x2F::Translation(m_width / 2 + out * std::cos(angle),
                                         m_height / 2 + out * std::sin(angle));
}

// The slice under a point (overlay coordinates), or -1. A gap belongs to the
// nearest slice, so the mouse never falls between two.
int Switcher::RadialSliceAt(D2D1_POINT_2F point) const {
    const int count = (int)m_items.size();
    const float dx = point.x - m_width / 2;
    const float dy = point.y - m_height / 2;
    const float distance = std::hypot(dx, dy);
    if (!count || distance < m_ringInner - m_ringGap ||
        distance > m_ringOuter + m_ringGap * 2) {
        return -1;
    }
    return RadialSlot(dx, dy, m_ringSpan, count);
}

// In the slice's outer corner on its clockwise side, clear of the icon.
CloseButton Switcher::CloseButtonForSlice(int index) const {
    CloseButton button;
    const float outerArc = m_ringOuter * m_ringSpan - m_ringGap;
    button.radius =
        std::min({std::round(11 * m_dpiScale),
                  (m_ringOuter - m_ringInner) * 0.14f, outerArc * 0.16f});
    if (button.radius < kMinCloseButtonRadius) {
        button.radius = 0;
        return button;
    }
    const float radius = m_ringOuter - button.radius * 1.7f;
    const float angle =
        m_items.size() > 1
            ? std::max(0.0f, m_ringSpan / 2 -
                                 (button.radius * 1.7f + m_ringGap / 2) /
                                     radius)
            : 0.5f;
    button.center = SliceTransform(index).TransformPoint(
        {radius * std::cos(angle), radius * std::sin(angle)});
    return button;
}

// The radial style's mouse stick, like a game's weapon wheel: moving the
// mouse points at a slice, which gets selected, wherever the cursor is, also
// against a screen's edge (raw input, see OnRawInput). Only motion counts: a
// cursor left alone selects nothing, and after Tab the stick starts over
// (see OnStep). Over a slice, once the mouse really moved, the cursor picks
// that one.
void Switcher::UpdateRadialStick() {
    POINT cursor;
    if (m_items.size() < 2 || !GetCursorPos(&cursor)) {
        return;
    }
    if (!m_stickCursorKnown) {
        m_stickCursor = cursor;
        m_stickCursorKnown = true;
        m_rawX = m_rawY = 0;
        return;
    }
    float dx = (float)(cursor.x - m_stickCursor.x);
    float dy = (float)(cursor.y - m_stickCursor.y);
    // The cursor stops at the screen's edges, the mouse doesn't: on an axis
    // the cursor didn't move on, the mouse's own motion counts. Elsewhere the
    // cursor's does, with the pointer speed and acceleration of Windows.
    if (dx == 0) {
        dx = m_rawX;
    }
    if (dy == 0) {
        dy = m_rawY;
    }
    m_rawX = m_rawY = 0;
    if (dx == 0 && dy == 0) {
        return;
    }
    m_stickCursor = cursor;
    m_stickMoveX += dx;
    m_stickMoveY += dy;
    m_stickX += dx;
    m_stickY += dy;
    const float reach = kStickReach * m_dpiScale;
    const float deadZone = kStickDeadZone * m_dpiScale;
    const float length = std::hypot(m_stickX, m_stickY);
    if (length > reach) {
        m_stickX *= reach / length;
        m_stickY *= reach / length;
    }

    // As far as the dead zone, so a hand resting on the mouse picks nothing.
    int index = -1;
    if (std::hypot(m_stickMoveX, m_stickMoveY) >= deadZone &&
        PtInRect(&m_monitor, cursor)) {
        index = RadialSliceAt({(float)(cursor.x - m_monitor.left),
                               (float)(cursor.y - m_monitor.top)});
    }
    if (index >= 0) {
        // Moving on from a slice goes on from its direction.
        const float angle = RadialAngle(index);
        m_stickX = reach * std::cos(angle);
        m_stickY = reach * std::sin(angle);
    } else if (std::hypot(m_stickX, m_stickY) >= deadZone) {
        index = RadialSlot(m_stickX, m_stickY, m_ringSpan,
                           (int)m_items.size());
    }
    if (index >= 0 && index != SelectedIndex()) {
        MoveTargetTo(index);
    }
}

// The mouse's own motion reaches the overlay while the radial style is open
// (see UpdateRadialStick), though it never has the focus.
void Switcher::WatchRawMouse(bool on) {
    if (on == m_rawMouse) {
        return;
    }
    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01;  // Generic desktop controls.
    device.usUsage = 0x02;      // Mouse.
    device.dwFlags = on ? RIDEV_INPUTSINK : RIDEV_REMOVE;
    device.hwndTarget = on ? m_hwnd : nullptr;
    if (RegisterRawInputDevices(&device, 1, sizeof(device)) || !on) {
        m_rawMouse = on;
    }
}

// Relative motion only: for devices that give positions (pen tablets, remote
// desktop), the cursor's motion is the one that counts.
void Switcher::OnRawInput(HRAWINPUT handle) {
    if (!m_rawMouse || m_state != State::Open) {
        return;
    }
    RAWINPUT input;
    UINT size = sizeof(input);
    if (GetRawInputData(handle, RID_INPUT, &input, &size,
                        sizeof(RAWINPUTHEADER)) == (UINT)-1 ||
        input.header.dwType != RIM_TYPEMOUSE ||
        (input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
        return;
    }
    m_rawX += (float)input.data.mouse.lLastX;
    m_rawY += (float)input.data.mouse.lLastY;
}

// The wheel, under the windows flying in and out: the slices, the selected
// one in the accent color and moved out, and the disk in the middle, with
// the pointer running around it to the selected slice.
void Switcher::DrawRadialBack(float t) {
    const int count = (int)m_items.size();
    if (!count || !m_sliceShape || t < 0.003f) {
        return;
    }
    const D2D1_COLOR_F accent = m_accent;
    const D2D1_COLOR_F edge{Lerp(accent.r, 1, 0.45f), Lerp(accent.g, 1, 0.45f),
                            Lerp(accent.b, 1, 0.45f), 1};
    const float edgeWidth = std::max(1.0f, m_ringGap * 0.28f);
    auto drawSlice = [&](int index) {
        const float s = RadialSelection(index);
        const D2D1::Matrix3x2F transform = SliceTransform(index);
        m_ctx->SetTransform(&transform);
        if (s > 0.01f) {
            // A soft glow around the selected slice, under it.
            m_brush->SetColor(
                D2D1::ColorF(accent.r, accent.g, accent.b, 0.10f * s * t));
            m_ctx->DrawGeometry(m_sliceShape.get(), m_brush.get(),
                                m_ringGap * 2.6f, m_roundStroke.get());
            m_brush->SetColor(
                D2D1::ColorF(accent.r, accent.g, accent.b, 0.20f * s * t));
            m_ctx->DrawGeometry(m_sliceShape.get(), m_brush.get(),
                                m_ringGap * 1.4f, m_roundStroke.get());
        }
        // Dimmed while its app is closing it.
        const float dim = m_items[index]->closeRequestedAt ? 0.6f : 1.0f;
        m_brush->SetColor(D2D1::ColorF(Lerp(0.20f, accent.r, s) * dim,
                                       Lerp(0.20f, accent.g, s) * dim,
                                       Lerp(0.21f, accent.b, s) * dim,
                                       Lerp(0.9f, 0.96f, s) * t));
        m_ctx->FillGeometry(m_sliceShape.get(), m_brush.get());
        m_brush->SetColor(D2D1::ColorF(Lerp(1, edge.r, s), Lerp(1, edge.g, s),
                                       Lerp(1, edge.b, s),
                                       Lerp(0.07f, 0.9f, s) * t));
        m_ctx->DrawGeometry(m_sliceShape.get(), m_brush.get(), edgeWidth,
                            m_roundStroke.get());
    };
    // The selected slices (two while the selection moves) last, over their
    // neighbors, the more selected one on top.
    int lit[2] = {-1, -1};
    int litCount = 0;
    for (int i = 0; i < count; i++) {
        if (RadialSelection(i) > 0 && litCount < 2) {
            lit[litCount++] = i;
        } else {
            drawSlice(i);
        }
    }
    if (litCount == 2 && RadialSelection(lit[0]) > RadialSelection(lit[1])) {
        std::swap(lit[0], lit[1]);
    }
    for (int i = 0; i < litCount; i++) {
        drawSlice(lit[i]);
    }

    // The dark lane of the pointer, and the disk inside it, lit from above.
    const float scale = RingScale();
    const D2D1::Matrix3x2F diskTransform =
        D2D1::Matrix3x2F::Scale(scale, scale) *
        D2D1::Matrix3x2F::Translation(m_width / 2, m_height / 2);
    m_ctx->SetTransform(&diskTransform);
    const float lane = m_ringInner - m_ringGap * 0.9f;
    m_brush->SetColor(D2D1::ColorF(0.02f, 0.02f, 0.025f, 0.88f * t));
    m_ctx->FillEllipse(D2D1::Ellipse({0, 0}, lane, lane), m_brush.get());
    if (!m_diskFill) {
        const D2D1_GRADIENT_STOP stops[] = {
            {0, D2D1::ColorF(0.27f, 0.27f, 0.28f, 1)},
            {1, D2D1::ColorF(0.14f, 0.14f, 0.15f, 1)},
        };
        com_ptr<ID2D1GradientStopCollection> collection;
        if (SUCCEEDED(m_ctx->CreateGradientStopCollection(
                stops, ARRAYSIZE(stops), collection.put()))) {
            m_ctx->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    {0, -m_ringDisk * 0.35f}, {0, 0}, m_ringDisk * 1.3f,
                    m_ringDisk * 1.3f),
                D2D1::BrushProperties(), collection.get(), m_diskFill.put());
        }
    }
    const D2D1_ELLIPSE disk = D2D1::Ellipse({0, 0}, m_ringDisk, m_ringDisk);
    if (m_diskFill) {
        m_diskFill->SetOpacity(0.96f * t);
        m_ctx->FillEllipse(disk, m_diskFill.get());
    }
    m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.09f * t));
    m_ctx->DrawEllipse(disk, m_brush.get(), 1);

    if (count > 1 && m_pointerShape) {
        // Follows the selection's animation, so it runs between slices.
        const float angle = -kPi / 2 + (float)m_scroll * m_ringSpan -
                            (1 - m_ringOpen) * kRingOpeningTurn;
        const D2D1::Matrix3x2F pointerTransform =
            D2D1::Matrix3x2F::Rotation(angle * 180 / kPi) * diskTransform;
        m_ctx->SetTransform(&pointerTransform);
        m_brush->SetColor(D2D1::ColorF(accent.r, accent.g, accent.b, t));
        m_ctx->DrawGeometry(m_pointerShape.get(), m_brush.get(),
                            m_ringGap * 0.8f, m_roundStroke.get());
    }
    const D2D1::Matrix3x2F identity = D2D1::Matrix3x2F::Identity();
    m_ctx->SetTransform(&identity);
}

// The app's name and the title of the item at index, laid out to fit the
// disk in the middle of the wheel: up to two lines each, cut with an
// ellipsis. Without an app name, the title takes its place.
bool Switcher::EnsureRadialTexts(int index) {
    if (index == m_ringTextIndex) {
        return m_ringNameLayout || m_ringTitleLayout;
    }
    const float fontSize = std::round(
        std::clamp(m_ringDisk * 0.15f, 13 * m_dpiScale, 22 * m_dpiScale));
    const float titleSize = std::round(fontSize * 0.74f);
    auto makeFormat = [&](com_ptr<IDWriteTextFormat>& format, PCWSTR family,
                          DWRITE_FONT_WEIGHT weight, float size) {
        if (format) {
            return true;
        }
        IDWriteFontCollection* fontColl = nullptr;
        const wchar_t* face = NexusTheme::ResolveUiFontFace(
            NexusTheme::g_uiFontMode.load(std::memory_order_relaxed), g_theme.load(),
            m_dwriteFactory.get(), family, &fontColl);
        const float effSz = (fontColl != nullptr) ? std::max(9.5f, size * 0.90f) : size;
        if (FAILED(m_dwriteFactory->CreateTextFormat(
                face, fontColl, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, effSz, L"", format.put()))) {
            format = nullptr;
            return false;
        }
        format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER,
                                       0, 0};
        com_ptr<IDWriteInlineObject> ellipsis;
        m_dwriteFactory->CreateEllipsisTrimmingSign(format.get(),
                                                    ellipsis.put());
        format->SetTrimming(&trimming, ellipsis.get());
        return true;
    };
    if (!makeFormat(m_ringNameFormat, L"Segoe UI Variable Display",
                    DWRITE_FONT_WEIGHT_SEMI_BOLD, fontSize) ||
        !makeFormat(m_ringTitleFormat, L"Segoe UI Variable Text",
                    DWRITE_FONT_WEIGHT_NORMAL, titleSize)) {
        return false;
    }

    m_ringTextIndex = index;
    m_ringNameLayout = nullptr;
    m_ringTitleLayout = nullptr;
    const Item& item = *m_items[index];
    // Looked up before the session opened (see LookUpAppNames).
    const auto it = m_appNames.find(item.hwnd);
    std::wstring name = it != m_appNames.end() ? it->second : L"";
    std::wstring title = m_settings.showTitle ? item.title : L"";
    if (name.empty()) {
        std::swap(name, title);
    } else if (title == name) {
        title.clear();
    }
    // A line is about 1.33 times the font size: room for two.
    const float width = m_ringDisk * 1.5f;
    if (!name.empty()) {
        m_dwriteFactory->CreateTextLayout(
            name.c_str(), (UINT32)name.size(), m_ringNameFormat.get(), width,
            fontSize * 2.7f, m_ringNameLayout.put());
    }
    if (!title.empty()) {
        m_dwriteFactory->CreateTextLayout(
            title.c_str(), (UINT32)title.size(), m_ringTitleFormat.get(), width,
            titleSize * 2.7f, m_ringTitleLayout.put());
    }
    return m_ringNameLayout || m_ringTitleLayout;
}

// Over the windows flying in and out: the icons on the slices, the mouse
// stick's mark, and the selected window's app name and title in the disk.
void Switcher::DrawRadialFront(float t) {
    const int count = (int)m_items.size();
    if (!count || t < 0.003f) {
        return;
    }
    const float scale = RingScale();
    const float middle = (m_ringOuter + m_ringInner) / 2;
    for (int i = 0; i < count; i++) {
        const Item& item = *m_items[i];
        if (!item.icon) {
            continue;
        }
        const D2D1_POINT_2F center =
            SliceTransform(i).TransformPoint({middle, 0});
        const float half =
            m_ringIcon * scale * (1 + 0.16f * RadialSelection(i)) / 2;
        const D2D1_RECT_F icon{center.x - half, center.y - half,
                               center.x + half, center.y + half};
        m_ctx->DrawBitmap(item.icon.get(), icon,
                          t * (item.closeRequestedAt ? 0.5f : 1.0f),
                          D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }

    const float deadZone = kStickDeadZone * m_dpiScale;
    const float stick = std::hypot(m_stickX, m_stickY);
    if (m_stickShape && stick > deadZone / 2) {
        const float strength =
            std::clamp((stick - deadZone / 2) / deadZone, 0.0f, 1.0f);
        const D2D1::Matrix3x2F transform =
            D2D1::Matrix3x2F::Scale(scale, scale) *
            D2D1::Matrix3x2F::Rotation(std::atan2(m_stickY, m_stickX) * 180 /
                                       kPi) *
            D2D1::Matrix3x2F::Translation(m_width / 2, m_height / 2);
        m_ctx->SetTransform(&transform);
        m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.75f * strength * t));
        m_ctx->DrawGeometry(m_stickShape.get(), m_brush.get(),
                            std::max(2.0f, m_ringGap * 0.45f),
                            m_roundStroke.get());
        const D2D1::Matrix3x2F identity = D2D1::Matrix3x2F::Identity();
        m_ctx->SetTransform(&identity);
    }

    // Visible while settled, faded out while the selection moves.
    const double nearest = std::round(m_scroll);
    const float settle =
        1 - std::clamp((float)std::fabs(m_scroll - nearest) * 3, 0.0f, 1.0f);
    const float opacity = t * t * settle;
    if (opacity < 0.01f ||
        !EnsureRadialTexts(PositiveMod((long long)nearest, count))) {
        return;
    }
    DWRITE_TEXT_METRICS name{}, title{};
    if (m_ringNameLayout) {
        m_ringNameLayout->GetMetrics(&name);
    }
    if (m_ringTitleLayout) {
        m_ringTitleLayout->GetMetrics(&title);
    }
    const float gap = m_ringNameLayout && m_ringTitleLayout
                          ? std::round(m_ringDisk * 0.05f)
                          : 0.0f;
    const float left = std::round(m_width / 2 - m_ringDisk * 0.75f);
    float top =
        std::round(m_height / 2 - (name.height + gap + title.height) / 2);
    if (m_ringNameLayout) {
        m_brush->SetColor(D2D1::ColorF(1, 1, 1, opacity));
        m_ctx->DrawTextLayout({left, top - name.top}, m_ringNameLayout.get(),
                              m_brush.get());
        top += name.height + gap;
    }
    if (m_ringTitleLayout) {
        m_brush->SetColor(D2D1::ColorF(0.78f, 0.78f, 0.80f, opacity));
        m_ctx->DrawTextLayout({left, top - title.top}, m_ringTitleLayout.get(),
                              m_brush.get());
    }
}

bool Switcher::EnsureChain(EffectChain& chain) {
    if (chain.transform) {
        return true;
    }
    if (FAILED(m_ctx->CreateEffect(CLSID_D2D13DTransform,
                                   chain.transform.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1ColorMatrix,
                                   chain.color.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1Shadow, chain.shadow.put()))) {
        chain = {};
        return false;
    }

    chain.transform->SetValue(kTransform3DPropInterpolationMode,
                              kTransform3DInterpolationAnisotropic);
    chain.transform->SetValue(kTransform3DPropBorderMode,
                              (UINT32)D2D1_BORDER_MODE_SOFT);
    chain.color->SetInputEffect(0, chain.transform.get());
    chain.shadow->SetInputEffect(0, chain.color.get());
    chain.shadow->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION,
                           kShadowOptimizationSpeed);
    return true;
}

void Switcher::DrawCard(const DrawEntry& entry, float t) {
    Item& item = *entry.item;
    EffectChain& chain = item.chains[entry.chain];
    if (!EnsureChain(chain)) {
        return;
    }

    ID2D1Bitmap1* bitmap =
        item.content ? item.content.get() : item.placeholder.get();
    if (!bitmap) {
        return;
    }
    if (chain.input != bitmap) {
        chain.transform->SetInput(0, bitmap);
        chain.input = bitmap;
    }

    const D2D1_SIZE_F size = bitmap->GetSize();
    chain.transform->SetValue(
        kTransform3DPropTransformMatrix,
        RectToQuadMatrix(size.width, size.height, entry.quad));

    // Dimmed while its app is closing it.
    const float b =
        entry.pose.brightness * (item.closeRequestedAt ? 0.6f : 1.0f);
    const D2D1_MATRIX_5X4_F colorMatrix =
        D2D1::Matrix5x4F(b, 0, 0, 0,                   //
                         0, b, 0, 0,                   //
                         0, 0, b, 0,                   //
                         0, 0, 0, entry.pose.opacity,  //
                         0, 0, 0, 0);
    chain.color->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, colorMatrix);

    // The iTab styles have reflections instead.
    if (m_settings.shadows && t > 0.01f && !IsITabStyle(m_settings.style)) {
        const float depth =
            m_focal / std::max(m_focal + entry.pose.z, m_focal * 0.05f);
        chain.shadow->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION,
                               14.0f * depth);
        chain.shadow->SetValue(D2D1_SHADOW_PROP_COLOR,
                               D2D1::Vector4F(0, 0, 0, 0.55f * t));
        const D2D1_POINT_2F offset{0, 10.0f * depth * t};
        m_ctx->DrawImage(chain.shadow.get(), &offset);
    }
    m_ctx->DrawImage(chain.color.get());

    // Selection outline.
    const float highlight = entry.pose.highlight * entry.pose.opacity * t;
    if (m_settings.frameFx && highlight > 0.01f) {
        com_ptr<ID2D1PathGeometry> outline;
        com_ptr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(outline.put())) &&
            SUCCEEDED(outline->Open(sink.put()))) {
            sink->BeginFigure(entry.quad.p[0], D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLines(&entry.quad.p[1], 3);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) {
                D2D1_COLOR_F hl = m_accent;
                std::wstring customAcc = AppStringSetting::make(L"altTabAccentColor").get();
                if (customAcc.empty() || _wcsicmp(customAcc.c_str(), L"theme") == 0) {
                    const int theme = g_theme.load();
                    if (theme == 2) hl = D2D1::ColorF(0.0f, 0.9f, 1.0f);
                    else if (theme == 3) hl = D2D1::ColorF(0.37f, 0.92f, 1.0f);
                    else if (theme == 4) hl = D2D1::ColorF(0.53f, 0.75f, 0.82f);
                    else if (theme == 5) hl = D2D1::ColorF(0.0f, 0.40f, 0.75f);
                    else if (theme == 6) hl = D2D1::ColorF(0.89f, 0.90f, 0.92f);
                    else if (theme == 7) hl = D2D1::ColorF(0.98f, 0.78f, 0.28f);
                    else if (theme == 10) hl = D2D1::ColorF(0.843f, 0.098f, 0.129f);
                    else hl = D2D1::ColorF(1, 1, 1, 0.9f);
                }
                hl.a *= highlight;
                m_brush->SetColor(hl);
                m_ctx->DrawGeometry(outline.get(), m_brush.get(),
                                    std::max(2.0f, m_height / 360));
            }
        }
    }
}

// Where the iTab styles' floor is on the screen.
float Switcher::FloorScreenY() const {
    // The window size setting zooms around the screen center (see
    // BuildDrawList), the floor too.
    return m_height / 2 + m_floorY * m_settings.windowSize;
}

// The black floor of the iTab styles, lit a little where the windows stand.
void Switcher::DrawFloor(float cover) {
    const D2D1_RECT_F screen{0, 0, m_width, m_height};
    m_brush->SetColor(D2D1::ColorF(0, 0, 0, cover));
    m_ctx->FillRectangle(screen, m_brush.get());

    if (!m_floorLight) {
        const D2D1_GRADIENT_STOP stops[] = {
            {0, D2D1::ColorF(0.16f, 0.16f, 0.18f, 1)},
            {1, D2D1::ColorF(0, 0, 0, 0)},
        };
        com_ptr<ID2D1GradientStopCollection> collection;
        if (FAILED(m_ctx->CreateGradientStopCollection(stops, ARRAYSIZE(stops),
                                                       collection.put())) ||
            FAILED(m_ctx->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties({0, 0}, {0, 0}, 1, 1),
                D2D1::BrushProperties(), collection.get(),
                m_floorLight.put()))) {
            return;
        }
    }
    m_floorLight->SetCenter({m_width / 2, FloorScreenY()});
    m_floorLight->SetRadiusX(m_width * 0.55f);
    m_floorLight->SetRadiusY(m_height * 0.16f);
    m_floorLight->SetOpacity(cover);
    m_ctx->FillRectangle(screen, m_floorLight.get());
}

// The iTab styles' reflections: each window mirrored under its bottom edge,
// fading out further down the floor. Drawn before the windows, in the same
// order.
void Switcher::DrawReflections(float t) {
    const float opacity = t * t;
    if (opacity < 0.01f) {
        return;
    }
    if (!m_reflectionFade) {
        const D2D1_GRADIENT_STOP stops[] = {
            {0, D2D1::ColorF(1, 1, 1, 0.42f)},
            {1, D2D1::ColorF(1, 1, 1, 0)},
        };
        com_ptr<ID2D1GradientStopCollection> collection;
        if (FAILED(m_ctx->CreateGradientStopCollection(stops, ARRAYSIZE(stops),
                                                       collection.put())) ||
            FAILED(m_ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({0, 0}, {0, 1}),
                D2D1::BrushProperties(), collection.get(),
                m_reflectionFade.put()))) {
            return;
        }
    }
    const float floor = FloorScreenY();
    m_reflectionFade->SetStartPoint({0, floor});
    m_reflectionFade->SetEndPoint({0, floor + m_height * 0.20f});

    m_ctx->PushLayer(
        D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr,
                               D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                               D2D1::IdentityMatrix(), 1.0f,
                               m_reflectionFade.get()),
        nullptr);
    for (const DrawEntry& entry : m_drawList) {
        Item& item = *entry.item;
        // The second chain, used only by the stacked styles.
        EffectChain& chain = item.chains[1];
        ID2D1Bitmap1* bitmap =
            item.content ? item.content.get() : item.placeholder.get();
        if (!bitmap || !EnsureChain(chain)) {
            continue;
        }
        if (chain.input != bitmap) {
            chain.transform->SetInput(0, bitmap);
            chain.input = bitmap;
        }

        // The window turned upside down around its bottom edge: its bottom
        // row touches the floor.
        Pose mirror = entry.pose;
        mirror.y += item.Height() * mirror.scale * mirror.squeeze;
        const Quad quad = Project(mirror, item.Width(), item.Height());
        const Quad flipped{{quad.p[3], quad.p[2], quad.p[1], quad.p[0]}};
        const D2D1_SIZE_F size = bitmap->GetSize();
        chain.transform->SetValue(
            kTransform3DPropTransformMatrix,
            RectToQuadMatrix(size.width, size.height, flipped));

        const float b = entry.pose.brightness * 0.9f;
        const D2D1_MATRIX_5X4_F colorMatrix =
            D2D1::Matrix5x4F(b, 0, 0, 0,                             //
                             0, b, 0, 0,                             //
                             0, 0, b, 0,                             //
                             0, 0, 0, entry.pose.opacity * opacity,  //
                             0, 0, 0, 0);
        chain.color->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, colorMatrix);
        m_ctx->DrawImage(chain.color.get());
    }
    m_ctx->PopLayer();
}

// The iTab styles' caption: a scroll bar showing where the selected window
// is in the list, and above it the title, with the app's name under it.
void Switcher::DrawCaption(float t) {
    const int count = (int)m_items.size();
    const float opacity = t * t;
    if (!count || opacity < 0.01f) {
        return;
    }
    const float fontSize = std::round(21 * m_dpiScale);
    const float barY = std::round(std::min(FloorScreenY() + m_height * 0.29f,
                                           m_height - fontSize * 1.5f));

    if (count > 1) {
        const float barWidth = std::round(m_width * 0.34f);
        const float barHeight = std::round(10 * m_dpiScale);
        const float left = std::round((m_width - barWidth) / 2);
        const float radius = barHeight / 2;
        const D2D1_ROUNDED_RECT track{
            {left, barY - radius, left + barWidth, barY + radius},
            radius,
            radius};
        m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.08f * opacity));
        m_ctx->FillRoundedRectangle(track, m_brush.get());
        m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.28f * opacity));
        m_ctx->DrawRoundedRectangle(track, m_brush.get(),
                                    std::max(1.0f, m_dpiScale));

        const float inset = std::round(2 * m_dpiScale);
        const float room = barWidth - inset * 2;
        const float thumbWidth = std::max(room / count, barHeight * 3);
        const float position = std::min(
            PositiveMod((float)m_scroll, (float)count) / (count - 1), 1.0f);
        const float thumbLeft = left + inset + (room - thumbWidth) * position;
        const D2D1_ROUNDED_RECT thumb{{thumbLeft, barY - radius + inset,
                                       thumbLeft + thumbWidth,
                                       barY + radius - inset},
                                      radius - inset,
                                      radius - inset};
        m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.62f * opacity));
        m_ctx->FillRoundedRectangle(thumb, m_brush.get());
    }

    if (!m_settings.showTitle) {
        return;
    }
    // Visible while settled, faded out while flipping.
    const double nearest = std::round(m_scroll);
    const float settle =
        1 - std::clamp((float)std::fabs(m_scroll - nearest) * 3, 0.0f, 1.0f);
    const float textOpacity = opacity * settle;
    const int index = PositiveMod((long long)nearest, count);
    if (textOpacity < 0.01f || !EnsureTitleLayout(index, fontSize)) {
        return;
    }
    const Item& item = *m_items[index];

    const bool appName = ShowsAppName(m_settings.style);
    if (appName && !m_appNameLayout) {
        if (!m_appNameFormat) {
            IDWriteFontCollection* fontColl = nullptr;
            const wchar_t* face = NexusTheme::ResolveUiFontFace(
                NexusTheme::g_uiFontMode.load(std::memory_order_relaxed), g_theme.load(),
                m_dwriteFactory.get(), L"Segoe UI Variable Text", &fontColl);
            const float effSz = (fontColl != nullptr) ? std::max(10.0f, std::round(fontSize * 0.72f)) : std::round(fontSize * 0.8f);
            if (FAILED(m_dwriteFactory->CreateTextFormat(
                    face, fontColl,
                    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, effSz,
                    L"", m_appNameFormat.put()))) {
                return;
            }
            m_appNameFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            const DWRITE_TRIMMING trimming{
                DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            com_ptr<IDWriteInlineObject> ellipsis;
            m_dwriteFactory->CreateEllipsisTrimmingSign(m_appNameFormat.get(),
                                                        ellipsis.put());
            m_appNameFormat->SetTrimming(&trimming, ellipsis.get());
        }
        // Looked up before the session opened (see LookUpAppNames), never
        // during a frame.
        const auto it = m_appNames.find(item.hwnd);
        const std::wstring name = it != m_appNames.end() ? it->second : L"";
        if (FAILED(m_dwriteFactory->CreateTextLayout(
                name.c_str(), (UINT32)name.size(), m_appNameFormat.get(),
                m_width * 0.6f, fontSize * 2, m_appNameLayout.put()))) {
            m_appNameLayout = nullptr;
        }
    }

    const float lineGap = std::round(fontSize * 1.35f);
    const float titleY =
        barY - std::round(fontSize * 1.6f) - (appName ? lineGap : 0);
    auto drawCentered = [&](IDWriteTextLayout* layout, float centerY,
                            D2D1_COLOR_F color) {
        DWRITE_TEXT_METRICS metrics;
        layout->GetMetrics(&metrics);
        const D2D1_POINT_2F origin{
            std::round(m_width / 2 - metrics.width / 2 - metrics.left),
            std::round(centerY - metrics.height / 2 - metrics.top)};
        m_brush->SetColor(D2D1::ColorF(0, 0, 0, 0.55f * textOpacity));
        m_ctx->DrawTextLayout({origin.x, origin.y + 2}, layout,
                              m_brush.get());
        color.a *= textOpacity;
        m_brush->SetColor(color);
        m_ctx->DrawTextLayout(origin, layout, m_brush.get());
    };
    drawCentered(m_titleLayout.get(), titleY, D2D1::ColorF(1, 1, 1, 1));
    if (appName && m_appNameLayout) {
        drawCentered(m_appNameLayout.get(), titleY + lineGap,
                     D2D1::ColorF(0.72f, 0.72f, 0.74f, 1));
    }
}

// The title of the item at index, laid out for the 3D styles.
bool Switcher::EnsureTitleLayout(int index, float fontSize) {
    if (!m_titleFormat) {
        IDWriteFontCollection* fontColl = nullptr;
        const wchar_t* face = NexusTheme::ResolveUiFontFace(
            NexusTheme::g_uiFontMode.load(std::memory_order_relaxed), g_theme.load(),
            m_dwriteFactory.get(), L"Segoe UI Variable Display", &fontColl);
        const bool isDot = (fontColl != nullptr);
        if (FAILED(m_dwriteFactory->CreateTextFormat(
                face, fontColl,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, isDot ? std::max(11.0f, fontSize * 0.90f) : fontSize, L"",
                m_titleFormat.put()))) {
            return false;
        }
        m_titleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER,
                                       0, 0};
        com_ptr<IDWriteInlineObject> ellipsis;
        m_dwriteFactory->CreateEllipsisTrimmingSign(m_titleFormat.get(),
                                                    ellipsis.put());
        m_titleFormat->SetTrimming(&trimming, ellipsis.get());
        m_titleLayout = nullptr;
    }

    if (index != m_titleIndex || !m_titleLayout) {
        m_titleLayout = nullptr;
        m_appNameLayout = nullptr;
        m_titleIndex = index;
        const std::wstring& title = m_items[index]->title;
        if (FAILED(m_dwriteFactory->CreateTextLayout(
                title.c_str(), (UINT32)title.size(), m_titleFormat.get(),
                m_width * 0.6f, fontSize * 2, m_titleLayout.put()))) {
            return false;
        }
    }
    return true;
}

void Switcher::DrawTitle(float t) {
    if (!m_settings.showTitle || m_items.empty()) {
        return;
    }

    // Visible while settled, faded out while flipping.
    const double nearest = std::round(m_scroll);
    const float settle =
        1 - std::clamp((float)std::fabs(m_scroll - nearest) * 3, 0.0f, 1.0f);
    const float opacity = t * t * settle;
    if (opacity < 0.01f) {
        return;
    }

    const int index = PositiveMod((long long)nearest, (int)m_items.size());
    const Item& item = *m_items[index];

    const float fontSize = std::round(21 * m_dpiScale);
    if (!EnsureTitleLayout(index, fontSize)) {
        return;
    }

    DWRITE_TEXT_METRICS metrics;
    m_titleLayout->GetMetrics(&metrics);
    const float iconSize = item.icon ? std::round(fontSize * 1.6f) : 0;
    const float gap = item.icon ? std::round(fontSize * 0.6f) : 0;
    const float totalWidth = iconSize + gap + metrics.width;

    float centerX = m_width / 2;
    float centerY = std::round(m_height * 0.91f);
    if (m_settings.titlePosition == TitlePosition::BelowWindow) {
        // Under the selected window, following it as it moves.
        const DrawEntry* entry = nullptr;
        for (const DrawEntry& candidate : m_drawList) {
            if (candidate.item == &item &&
                (!entry || candidate.pose.opacity > entry->pose.opacity)) {
                entry = &candidate;
            }
        }
        if (entry) {
            float minX = entry->quad.p[0].x, maxX = minX;
            float bottom = entry->quad.p[0].y;
            for (const D2D1_POINT_2F& corner : entry->quad.p) {
                minX = std::min(minX, corner.x);
                maxX = std::max(maxX, corner.x);
                bottom = std::max(bottom, corner.y);
            }
            centerX = (minX + maxX) / 2;
            centerY = std::round(std::min(bottom + iconSize / 2 + fontSize,
                                          m_height - fontSize * 1.5f));
        }
    }
    const float margin = std::round(fontSize);
    const float left = std::round(std::clamp(
        centerX - totalWidth / 2, margin,
        std::max(margin, m_width - totalWidth - margin)));

    if (item.icon) {
        const D2D1_RECT_F iconRect{left, centerY - iconSize / 2,
                                   left + iconSize, centerY + iconSize / 2};
        m_ctx->DrawBitmap(item.icon.get(), iconRect, opacity,
                          D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }

    const D2D1_POINT_2F origin{left + iconSize + gap - metrics.left,
                               centerY - metrics.height / 2 - metrics.top};
    m_brush->SetColor(D2D1::ColorF(0, 0, 0, 0.55f * opacity));
    m_ctx->DrawTextLayout({origin.x, origin.y + 2}, m_titleLayout.get(),
                          m_brush.get());
    m_brush->SetColor(D2D1::ColorF(1, 1, 1, opacity));
    m_ctx->DrawTextLayout(origin, m_titleLayout.get(), m_brush.get());
}

void Switcher::RebuildGroupPanelLayout() {
    m_groupMemberRects.clear();
    m_groupMemberCloseBtns.clear();
    if (m_groupPanelIndex < 0 || m_groupPanelIndex >= (int)m_items.size()) return;
    const Item* primary = m_items[m_groupPanelIndex].get();
    if (!primary) return;

    const int n = 1 + (int)primary->groupMembers.size();
    const int cols = std::min(n, 4);
    const int rows = (n + cols - 1) / cols;

    const float pad = std::round(18.0f * m_dpiScale);
    const float gap = std::round(14.0f * m_dpiScale);
    const float hdrH = std::round(42.0f * m_dpiScale);
    const float maxPanW = m_width * 0.86f;
    float cardW = std::round(256.0f * m_dpiScale);
    if (cols * cardW + (cols - 1) * gap + pad * 2.0f > maxPanW) {
        cardW = std::floor((maxPanW - pad * 2.0f - (cols - 1) * gap) / cols);
    }
    const float cardH = std::round(cardW * 0.68f);

    const float panW = cols * cardW + (cols - 1) * gap + pad * 2.0f;
    const float panH = hdrH + rows * cardH + (rows - 1) * gap + pad * 2.0f;
    const float panL = std::round((m_width - panW) * 0.5f);
    const float panT = std::round((m_height - panH) * 0.5f);
    m_groupPanelRect = {panL, panT, panL + panW, panT + panH};

    for (int j = 0; j < n; ++j) {
        const int col = j % cols;
        const int row = j / cols;
        const float cx = panL + pad + col * (cardW + gap);
        const float cy = panT + pad + hdrH + row * (cardH + gap);
        const D2D1_RECT_F card{cx, cy, cx + cardW, cy + cardH};
        m_groupMemberRects.push_back(card);
        m_groupMemberCloseBtns.push_back(CloseButtonForCell(card));
    }
}

void Switcher::DrawGroupBadges(float t) {
    m_groupBadges.clear();
    if (t < 0.05f || !m_settings.groupWindows) return;

    if (!m_badgeFormat && m_dwriteFactory) {
        IDWriteFontCollection* fontColl = nullptr;
        const wchar_t* face = NexusTheme::ResolveUiFontFace(
            NexusTheme::g_uiFontMode.load(std::memory_order_relaxed), g_theme.load(),
            m_dwriteFactory.get(), L"Segoe UI Variable Text", &fontColl);
        const float effSz = (fontColl != nullptr) ? std::max(9.5f, std::round(10.5f * m_dpiScale)) : std::round(11.5f * m_dpiScale);
        m_dwriteFactory->CreateTextFormat(
            face, fontColl, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            effSz, L"ru-RU", m_badgeFormat.put());
        if (m_badgeFormat) {
            m_badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_badgeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    auto emitBadge = [&](int idx, D2D1_POINT_2F anchorCenter, float baseR, float dirX, float dirY, float alphaMul) {
        if (idx < 0 || idx >= (int)m_items.size()) return;
        const Item& item = *m_items[idx];
        if (!item.isGroup || item.groupMembers.empty() || item.closeRequestedAt) return;
        const float aspectX = GetDisplayStretchInfo(m_monitorHandle).compScaleX;
        const float r = std::max(baseR, std::round(10.5f * m_dpiScale));
        const float w = std::round(r * 2.8f * aspectX);
        const float h = std::round(r * 2.0f);
        const float shift = m_settings.closeButton ? (r * 2.95f * aspectX) : 0.0f;
        const float shiftY = m_settings.closeButton ? (r * 2.95f) : 0.0f;
        const float bx = anchorCenter.x + dirX * shift;
        const float by = anchorCenter.y + dirY * shiftY;

        GroupBadge b;
        b.itemIndex = idx;
        b.radius = r;
        b.totalCount = 1 + (int)item.groupMembers.size();
        b.alpha = alphaMul;
        b.rect = {bx - w * 0.5f, by - h * 0.5f, bx + w * 0.5f, by + h * 0.5f};

        const bool hov = (m_hoverBadgeIndex == idx) || (m_groupPanelIndex == idx);
        const float a = t * b.alpha;
        const D2D1_ROUNDED_RECT pill{b.rect, r * aspectX, r};
        if (hov) {
            m_brush->SetColor(D2D1::ColorF(0.14f, 0.48f, 0.86f, 0.96f * a));
        } else {
            m_brush->SetColor(D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.88f * a));
        }
        m_ctx->FillRoundedRectangle(pill, m_brush.get());
        m_brush->SetColor(D2D1::ColorF(1, 1, 1, (hov ? 0.65f : 0.32f) * a));
        m_ctx->DrawRoundedRectangle(pill, m_brush.get(), 1.0f);

        if (m_badgeFormat) {
            wchar_t lbl[16]{};
            _snwprintf_s(lbl, _TRUNCATE, L"%dx", b.totalCount);
            m_brush->SetColor(D2D1::ColorF(1, 1, 1, a));
            m_ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_badgeFormat.get(), b.rect, m_brush.get());
        }
        m_groupBadges.push_back(b);
    };

    if (m_settings.style == AnimationStyle::Radial) {
        for (int i = 0; i < (int)m_items.size(); ++i) {
            CloseButton btn = CloseButtonForSlice(i);
            emitBadge(i, btn.center, btn.radius, -1.0f, 0.0f, 0.92f);
        }
    } else if (IsPanelStyle(m_settings.style)) {
        for (int i = 0; i < (int)m_cells.size() && i < (int)m_items.size(); ++i) {
            CloseButton btn = CloseButtonForCell(m_cells[i]);
            emitBadge(i, btn.center, btn.radius, -1.0f, 0.0f, 0.94f);
        }
    } else {
        for (const DrawEntry& entry : m_drawList) {
            if (entry.pose.opacity < 0.45f) continue;
            int idx = -1;
            for (int i = 0; i < (int)m_items.size(); ++i) {
                if (m_items[i].get() == entry.item) { idx = i; break; }
            }
            if (idx < 0) continue;
            CloseButton btn = CloseButtonForQuad(entry.quad);
            float dx = entry.quad.p[0].x - entry.quad.p[1].x;
            float dy = entry.quad.p[0].y - entry.quad.p[1].y;
            float len = std::max(1.0f, std::hypot(dx, dy));
            emitBadge(idx, btn.center, btn.radius, dx / len, dy / len, std::min(1.0f, entry.pose.opacity));
        }
    }
}

void Switcher::DrawGroupPanel(float t) {
    if (m_groupPanelIndex < 0 || m_groupPanelIndex >= (int)m_items.size() || t < 0.02f) return;
    RebuildGroupPanelLayout();
    const Item* primary = m_items[m_groupPanelIndex].get();
    if (!primary || m_groupMemberRects.empty()) return;

    if (!m_groupLabelFormat && m_dwriteFactory) {
        IDWriteFontCollection* fontColl = nullptr;
        const wchar_t* face = NexusTheme::ResolveUiFontFace(
            NexusTheme::g_uiFontMode.load(std::memory_order_relaxed), g_theme.load(),
            m_dwriteFactory.get(), L"Segoe UI Variable Text", &fontColl);
        const float effSz = (fontColl != nullptr) ? std::max(10.0f, std::round(11.8f * m_dpiScale)) : std::round(13.0f * m_dpiScale);
        m_dwriteFactory->CreateTextFormat(
            face, fontColl, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            effSz, L"ru-RU", m_groupLabelFormat.put());
        if (m_groupLabelFormat) {
            m_groupLabelFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            m_groupLabelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            com_ptr<IDWriteInlineObject> el;
            m_dwriteFactory->CreateEllipsisTrimmingSign(m_groupLabelFormat.get(), el.put());
            m_groupLabelFormat->SetTrimming(&tr, el.get());
        }
    }

    // Soft backdrop veil behind the stack panel
    m_brush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f * t));
    m_ctx->FillRectangle({0, 0, m_width, m_height}, m_brush.get());

    const float rad = std::round(18.0f * m_dpiScale);
    const D2D1_ROUNDED_RECT panelR{m_groupPanelRect, rad, rad};
    m_brush->SetColor(D2D1::ColorF(0.09f, 0.10f, 0.13f, 0.94f * t));
    m_ctx->FillRoundedRectangle(panelR, m_brush.get());
    m_brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * t));
    m_ctx->DrawRoundedRectangle(panelR, m_brush.get(), 1.2f);

    const float pad = std::round(18.0f * m_dpiScale);
    const int total = 1 + (int)primary->groupMembers.size();
    const float iconS = std::round(22.0f * m_dpiScale);
    if (primary->icon) {
        m_ctx->DrawBitmap(primary->icon.get(),
            {m_groupPanelRect.left + pad, m_groupPanelRect.top + pad + 4.0f,
             m_groupPanelRect.left + pad + iconS, m_groupPanelRect.top + pad + 4.0f + iconS},
            t, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
    if (m_groupLabelFormat) {
        wchar_t hdr[128]{};
        std::wstring app = primary->exeName.empty() ? L"Окна группы" : primary->exeName;
        if (!app.empty()) app[0] = static_cast<wchar_t>(towupper(app[0]));
        _snwprintf_s(hdr, _TRUNCATE, L"%s · %d окна (выберите нужное)", app.c_str(), total);
        m_groupLabelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        m_brush->SetColor(D2D1::ColorF(0.96f, 0.97f, 0.99f, t));
        m_ctx->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_groupLabelFormat.get(),
            {m_groupPanelRect.left + pad + iconS + 10.0f * m_dpiScale,
             m_groupPanelRect.top + pad,
             m_groupPanelRect.right - pad,
             m_groupPanelRect.top + pad + 30.0f * m_dpiScale},
            m_brush.get());
    }

    for (int j = 0; j < total && j < (int)m_groupMemberRects.size(); ++j) {
        const Item* mem = (j == 0) ? primary : primary->groupMembers[j - 1].get();
        if (!mem) continue;
        const D2D1_RECT_F& card = m_groupMemberRects[j];
        const bool hov = (m_groupPanelHover == j);
        const float cr = std::round(12.0f * m_dpiScale);
        const D2D1_ROUNDED_RECT rr{card, cr, cr};

        m_brush->SetColor(hov ? D2D1::ColorF(0.16f, 0.19f, 0.25f, 0.96f * t)
                              : D2D1::ColorF(0.13f, 0.14f, 0.18f, 0.88f * t));
        m_ctx->FillRoundedRectangle(rr, m_brush.get());
        m_brush->SetColor(hov ? D2D1::ColorF(0.35f, 0.68f, 1.0f, 0.90f * t)
                              : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * t));
        m_ctx->DrawRoundedRectangle(rr, m_brush.get(), hov ? 1.6f : 1.0f);

        // Live preview / placeholder thumbnail inside card
        const float inPad = std::round(8.0f * m_dpiScale);
        const float footH = std::round(30.0f * m_dpiScale);
        const D2D1_RECT_F previewBox{card.left + inPad, card.top + inPad,
                                     card.right - inPad, card.bottom - footH};
        ID2D1Bitmap1* bmp = mem->content ? mem->content.get() : mem->placeholder.get();
        if (bmp) {
            const D2D1_SIZE_F bsz = bmp->GetSize();
            if (bsz.width > 0 && bsz.height > 0) {
                const float bw = previewBox.right - previewBox.left;
                const float bh = previewBox.bottom - previewBox.top;
                const float scale = std::min(bw / bsz.width, bh / bsz.height);
                const float dw = bsz.width * scale;
                const float dh = bsz.height * scale;
                const float dx = previewBox.left + (bw - dw) * 0.5f;
                const float dy = previewBox.top + (bh - dh) * 0.5f;
                m_ctx->DrawBitmap(bmp, {dx, dy, dx + dw, dy + dh}, t,
                                  D2D1_INTERPOLATION_MODE_LINEAR);
            }
        }

        // Bottom icon + title
        const float ic = std::round(16.0f * m_dpiScale);
        const float tyTop = card.bottom - footH;
        if (mem->icon) {
            m_ctx->DrawBitmap(mem->icon.get(),
                {card.left + inPad, tyTop + (footH - ic) * 0.5f,
                 card.left + inPad + ic, tyTop + (footH + ic) * 0.5f},
                t, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
        if (m_groupLabelFormat) {
            m_groupLabelFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_brush->SetColor(D2D1::ColorF(0.94f, 0.95f, 0.98f, t));
            m_ctx->DrawTextW(mem->title.c_str(), static_cast<UINT32>(mem->title.size()),
                m_groupLabelFormat.get(),
                {card.left + inPad + ic + 6.0f * m_dpiScale, tyTop,
                 card.right - inPad, card.bottom - 2.0f},
                m_brush.get());
        }

        // Top-right close '×' button on member card
        if (m_settings.closeButton && j < (int)m_groupMemberCloseBtns.size() && !mem->closeRequestedAt) {
            const CloseButton& cb = m_groupMemberCloseBtns[j];
            if (cb.radius > 0) {
                const bool hovC = hov && m_groupPanelHoverClose;
                const D2D1_ELLIPSE ell{cb.center, cb.radius, cb.radius};
                m_brush->SetColor(hovC ? D2D1::ColorF(0.77f, 0.17f, 0.11f, 0.96f * t)
                                       : D2D1::ColorF(0.12f, 0.12f, 0.14f, 0.86f * t));
                m_ctx->FillEllipse(ell, m_brush.get());
                m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.30f * t));
                m_ctx->DrawEllipse(ell, m_brush.get(), 1.0f);
                const float arm = cb.radius * 0.36f;
                const float st = std::max(1.5f, cb.radius * 0.14f);
                m_brush->SetColor(D2D1::ColorF(1, 1, 1, t));
                m_ctx->DrawLine({cb.center.x - arm, cb.center.y - arm}, {cb.center.x + arm, cb.center.y + arm}, m_brush.get(), st);
                m_ctx->DrawLine({cb.center.x - arm, cb.center.y + arm}, {cb.center.x + arm, cb.center.y - arm}, m_brush.get(), st);
            }
        }
    }
}

void Switcher::RenderFrame() {
    const double now = NowSeconds();
    // Frames are spaced by the frame rate limit (the refresh rate without
    // one, see UpdateFrameRate): until the next one is due, the loop waits on
    // a precise timer, so they come evenly. Without the timer, refreshes are
    // waited for, and frames come on the ones nearest to their time. If the
    // compositor can't be waited on (it's restarting), a moment passes
    // instead, so the loop doesn't spin.
    if (m_frameInterval > 0) {
        const double slack = std::min(m_frameInterval, m_refreshInterval) / 2;
        if (now < m_nextFrameAt - slack) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((m_nextFrameAt - slack - now) * 1e7);
            if (m_frameTimer &&
                SetWaitableTimer(m_frameTimer, &due, 0, nullptr, nullptr,
                                 FALSE)) {
                // Input still wakes it up.
                MsgWaitForMultipleObjects(1, &m_frameTimer, FALSE, INFINITE,
                                          QS_ALLINPUT);
            } else if (FAILED(DwmFlush())) {
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 1, QS_ALLINPUT);
            }
            return;
        }
        // After a long frame, the next one is due right away at the most: the
        // schedule catches up by one frame, not by all the missed ones.
        m_nextFrameAt =
            std::max(m_nextFrameAt, now - m_frameInterval) + m_frameInterval;
    }
    const double dt = std::clamp(now - m_lastFrame, 0.0, 0.05);
    m_lastFrame = now;

    if (m_state == State::Open && HoldReleased(now) && EndSwitching()) {
        BeginClose(true);
    }
    RemoveClosedItems(now);
    const bool radial = m_settings.style == AnimationStyle::Radial;
    if (radial && m_state == State::Open) {
        UpdateRadialStick();
    }
    // Large icons that didn't fit in the time the opening gave them (see
    // ShowOverlay): a frame's share at a time.
    if (m_largeIconsPending && m_state == State::Open) {
        LoadSessionLargeIcons(kLargeIconFrameBudget);
    }

    // Critically damped spring towards the target. The wheel's selection,
    // led by the mouse, answers faster.
    const double omega = 15.0 * m_settings.flipSpeed * (radial ? 1.6 : 1.0);
    constexpr double kStep = 1.0 / 480;
    for (double remaining = dt; remaining > 0; remaining -= kStep) {
        const double h = std::min(remaining, kStep);
        const double acceleration =
            omega * omega * (m_target - m_scroll) - 2 * omega * m_velocity;
        m_velocity += acceleration * h;
        m_scroll += m_velocity * h;
    }
    if (std::fabs(m_target - m_scroll) < 1e-4 &&
        std::fabs(m_velocity) < 1e-3) {
        m_scroll = (double)m_target;
        m_velocity = 0;
    }
    // Keep the numbers small; only their value modulo the count matters.
    if (const int count = (int)m_items.size();
        count && std::llabs(m_target) > count * 1000LL) {
        const long long shift = m_target - PositiveMod(m_target, count);
        m_target -= shift;
        m_scroll -= (double)shift;
    }

    const float t = m_open.Value(now);

    // Without new frames taken from it, a capture stops producing them, so
    // windows that aren't kept live cost nothing once they have a picture.
    const int selected = SelectedIndex();
    // Styles without thumbnails show the windows only while they fly in and
    // out: once open, their frames aren't needed.
    const bool shown = !IsIconStyle(m_settings.style) || t < 1 ||
                       m_state != State::Open;
    bool newContent = false;
    int closeRequests = 0;
    for (int i = 0; i < (int)m_items.size(); i++) {
        Item& item = *m_items[i];
        const bool live =
            shown &&
            (m_settings.liveContent == LiveContent::All ||
             (m_settings.liveContent == LiveContent::Selected &&
              i == selected));
        if (live || !item.content) {
            newContent |= PollFrames(item);
        }
        if (m_groupPanelIndex == i) {
            for (auto& mem : item.groupMembers) {
                if (mem) newContent |= PollFrames(*mem);
            }
        }
        if (item.closeRequestedAt) {
            closeRequests++;
        }
    }
    m_ringOpen = t;
    BuildDrawList(t);
    UpdateHover();

    // At rest (a shortcut that stays open, left alone), nothing is drawn
    // until something changes: an animation, the selection, the mouse over a
    // window, or a new frame of a window. Waiting for the compositor keeps
    // the pace of presented frames.
    const float slide = (float)std::clamp(
        (now - m_slideStart) / kSlideAnimationSeconds, 0.0, 1.0);
    const FrameKey key{t,
                       slide,
                       m_scroll,
                       m_items.size(),
                       closeRequests,
                       m_hoverIndex,
                       m_hoverOnButton,
                       m_hoverBadgeIndex,
                       m_groupPanelIndex,
                       m_groupPanelHover,
                       m_groupPanelHoverClose,
                       m_stickX,
                       m_stickY};
    if (!m_redraw && !newContent && m_closingItems.empty() &&
        key == m_lastFrameKey) {
        if (FAILED(DwmFlush())) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 1, QS_ALLINPUT);
        }
        if (m_state == State::Closing && m_open.Done(now)) {
            FinishClose();
        }
        return;
    }
    m_redraw = false;
    m_lastFrameKey = key;

    // HDR: drawn in SDR's terms first (see UpdateHdr).
    m_ctx->SetTarget(m_swapHdr ? m_sceneBitmap.get() : m_targetBitmap.get());
    m_ctx->BeginDraw();
    m_ctx->Clear(D2D1::ColorF(0, 0, 0, 0));

    const D2D1_RECT_F screen{0, 0, m_width, m_height};
    // The background covers the real windows early while opening, and
    // uncovers them only near the end while closing, when the cards are
    // almost in place.
    const float cover = 1 - (1 - t) * (1 - t) * (1 - t);
    if (HasBlackFloor(m_settings.style)) {
        DrawFloor(cover);
    } else {
        if (m_background) {
            m_ctx->DrawBitmap(m_background.get(), screen, cover,
                              D2D1_INTERPOLATION_MODE_LINEAR);
        }
        if (!m_desktopThumbnails.empty()) {
            SetBackdropOpacity(cover);
        }
        if (m_settings.dimOpacity > 0) {
            m_brush->SetColor(
                D2D1::ColorF(0, 0, 0, m_settings.dimOpacity * t));
            m_ctx->FillRectangle(screen, m_brush.get());
        }
    }

    const int theme = g_theme.load();
    if (theme == 2) {
        m_brush->SetColor(D2D1::ColorF(0, 0, 0, 0.56f * t));
        m_ctx->FillRectangle(screen, m_brush.get());
    } else if (theme == 4) {
        m_brush->SetColor(D2D1::ColorF(0.05f, 0.07f, 0.10f, 0.48f * t));
        m_ctx->FillRectangle(screen, m_brush.get());
    } else if (theme == 5) {
        m_brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.24f * t));
        m_ctx->FillRectangle(screen, m_brush.get());
    } else if (theme == 6) {
        m_brush->SetColor(D2D1::ColorF(0.06f, 0.06f, 0.07f, 0.48f * t));
        m_ctx->FillRectangle(screen, m_brush.get());
    } else if (theme == 7) {
        m_brush->SetColor(D2D1::ColorF(0.03f, 0.09f, 0.13f, 0.52f * t));
        m_ctx->FillRectangle(screen, m_brush.get());
    } else if (theme == 10) {
        m_brush->SetColor(D2D1::ColorF(0.03f, 0.03f, 0.04f, 0.74f * t));
        m_ctx->FillRectangle(screen, m_brush.get());
        m_brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f * t));
        const float step = std::max(20.0f, std::round(m_height / 42.0f));
        for (float gx = step * 0.5f; gx < m_width; gx += step) {
            for (float gy = step * 0.5f; gy < m_height; gy += step) {
                m_ctx->FillEllipse(D2D1::Ellipse({gx, gy}, 1.0f, 1.0f), m_brush.get());
            }
        }
    }

    const bool panel = IsPanelStyle(m_settings.style);
    const bool itab = IsITabStyle(m_settings.style);
    if (panel) {
        DrawPanelBack(t);
    }
    if (itab) {
        DrawReflections(t);
    }
    for (const DrawEntry& entry : m_drawList) {
        DrawCard(entry, t);
    }
    if (panel) {
        DrawPanelFront(t);
    }
    DrawGroupBadges(t);
    if (m_groupPanelIndex < 0) {
        DrawCloseButton(t);
    }
    if (itab) {
        DrawCaption(t);
    } else if (!panel) {
        DrawTitle(t);
    }
    if (m_groupPanelIndex >= 0) {
        DrawGroupPanel(t);
    }

    if (m_swapHdr) {
        m_ctx->SetTarget(m_targetBitmap.get());
        m_liftScene->SetInput(0, m_sceneBitmap.get());
        m_ctx->DrawImage(m_toScRgb.get(),
                         D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                         D2D1_COMPOSITE_MODE_SOURCE_COPY);
    }
    HRESULT hr = m_ctx->EndDraw();
    m_ctx->SetTarget(nullptr);
    if (SUCCEEDED(hr)) {
        hr = m_swapChain->Present(1, 0);
    }
    if (FAILED(hr)) {
        if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED ||
            hr == DXGI_ERROR_DEVICE_RESET || DeviceRemoved()) {
            AppLog(L"Rendering failed: 0x%08X", (UINT)hr);
            HandleDeviceLost();
            return;
        }
        // Anything else only loses this frame; the session goes on.
        if (hr != m_lastRenderError) {
            AppLog(L"Frame dropped: 0x%08X", (UINT)hr);
        }
        m_redraw = true;
    }
    m_lastRenderError = hr;

    if (m_state == State::Closing && m_open.Done(now)) {
        FinishClose();
    }
}

// Looking an icon up can wait on the window's app (WM_GETICON) or the shell,
// which would delay even a quick Alt+Tab. So the icons are kept across
// sessions, and RefreshIcons checks them after a session.
com_ptr<ID2D1Bitmap1> Switcher::GetIconBitmap(HWND hwnd) {
    if (auto it = m_iconCache.find(hwnd); it != m_iconCache.end()) {
        CachedIcon& entry = it->second;
        if (!entry.bitmap && entry.pixels) {
            // The device changed since: only the bitmap is made again.
            entry.bitmap = CreateIconBitmap(entry.pixels.get());
        }
        return entry.bitmap;
    }

    CachedIcon entry;
    if (HICON icon = GetWindowIcon(hwnd)) {
        entry.pixels = ReadIconPixels(icon);
        if (entry.pixels) {
            entry.source = icon;
        }
    }
    if (!entry.pixels) {
        // Already at the large size.
        entry.pixels = ReadAppIconPixels(hwnd);
        entry.largeSize = entry.pixels ? LargeIconPixels() : 0;
    }
    if (entry.pixels) {
        entry.bitmap = CreateIconBitmap(entry.pixels.get());
    }
    m_iconCache[hwnd] = entry;
    return entry.bitmap;
}

// The app names of the windows that don't have one yet, for the iTab
// captions. Asking the shell can take a moment, so it's done outside the
// animation: after a session for the windows it showed (see RefreshIcons),
// and before a session opens for new ones (see ShowOverlay).
void Switcher::LookUpAppNames(const std::vector<HWND>& windows) {
    for (HWND hwnd : windows) {
        if (!m_appNames.contains(hwnd)) {
            m_appNames.emplace(hwnd, GetAppName(hwnd));
        }
    }
}

// Forgets closed windows and picks up icons that changed.
void Switcher::RefreshIcons() {
    std::erase_if(m_iconCache,
                  [](const auto& entry) { return !IsWindow(entry.first); });
    std::erase_if(m_appNames,
                  [](const auto& entry) { return !IsWindow(entry.first); });
    std::vector<HWND> windows;
    for (const auto& [hwnd, entry] : m_iconCache) {
        windows.push_back(hwnd);
    }
    if (AnyShortcutStyle(ShowsAppName)) {
        LookUpAppNames(windows);
    }

    for (auto& [hwnd, entry] : m_iconCache) {
        HICON icon = GetWindowIcon(hwnd);
        if (icon && icon != entry.source) {
            // A new icon: its large version is looked for again below.
            if (auto pixels = ReadIconPixels(icon)) {
                entry = {icon, pixels, CreateIconBitmap(pixels.get())};
            }
        } else if (!icon && !entry.pixels) {
            // Still no window icon; the app may have finished starting.
            entry.pixels = ReadAppIconPixels(hwnd);
            entry.largeSize = entry.pixels ? LargeIconPixels() : 0;
            if (entry.pixels) {
                entry.bitmap = CreateIconBitmap(entry.pixels.get());
            }
        }
    }
    if (AnyShortcutStyle(ShowsLargeIcons)) {
        LoadLargeIcons(windows);
    }
}

// Whether a shortcut that's on uses a style passing the test.
bool Switcher::AnyShortcutStyle(bool (*test)(AnimationStyle)) const {
    for (int i = 0; i < kShortcutCount; i++) {
        if (m_settings.shortcutOn[i] && test(m_settings.shortcutStyle[i])) {
            return true;
        }
    }
    return false;
}

// Copies an image into memory, in the format of the bitmaps. Unlike a bitmap,
// the copy doesn't belong to the device.
com_ptr<IWICBitmap> CopyPixels(IWICImagingFactory* factory,
                               IWICBitmapSource* source) {
    com_ptr<IWICFormatConverter> converter;
    com_ptr<IWICBitmap> pixels;
    if (FAILED(factory->CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeMedianCut)) ||
        FAILED(factory->CreateBitmapFromSource(
            converter.get(), WICBitmapCacheOnLoad, pixels.put()))) {
        return nullptr;
    }
    return pixels;
}

com_ptr<IWICBitmap> Switcher::ReadIconPixels(HICON icon) {
    com_ptr<IWICBitmap> wicBitmap;
    if (FAILED(m_wicFactory->CreateBitmapFromHICON(icon, wicBitmap.put()))) {
        return nullptr;
    }
    return CopyPixels(m_wicFactory.get(), wicBitmap.get());
}

// Packaged (UWP) apps, hosted in an ApplicationFrameWindow, usually have no
// window icon. Their icon comes from the shell, by the app's AppUserModelID.
com_ptr<IWICBitmap> Switcher::ReadAppIconPixels(HWND hwnd) {
    const std::wstring appId = GetWindowAppId(hwnd);
    if (appId.empty()) {
        return nullptr;
    }

    com_ptr<IShellItemImageFactory> imageFactory;
    if (FAILED(SHCreateItemInKnownFolder(kFOLDERID_AppsFolder, 0,
                                         appId.c_str(),
                                         IID_PPV_ARGS(imageFactory.put())))) {
        return nullptr;
    }
    const int size = LargeIconPixels();
    HBITMAP hbitmap = nullptr;
    if (FAILED(imageFactory->GetImage({size, size}, SIIGBF_ICONONLY,
                                      &hbitmap))) {
        return nullptr;
    }

    com_ptr<IWICBitmap> wicBitmap;
    com_ptr<IWICBitmap> pixels;
    if (SUCCEEDED(m_wicFactory->CreateBitmapFromHBITMAP(
            hbitmap, nullptr, WICBitmapUsePremultipliedAlpha,
            wicBitmap.put()))) {
        pixels = CopyPixels(m_wicFactory.get(), wicBitmap.get());
    }
    DeleteObject(hbitmap);
    return pixels;
}

// An icon's pixels, made smaller if it's larger than size (in pixels), with
// a filter that keeps it sharp. Premultiplied first, so the transparent
// pixels around it don't darken its edges.
com_ptr<IWICBitmap> Switcher::ReadIconPixelsAt(HICON icon, int size) {
    com_ptr<IWICBitmap> source;
    UINT width = 0, height = 0;
    if (FAILED(m_wicFactory->CreateBitmapFromHICON(icon, source.put())) ||
        FAILED(source->GetSize(&width, &height)) || !width || !height) {
        return nullptr;
    }
    com_ptr<IWICBitmap> pixels = CopyPixels(m_wicFactory.get(), source.get());
    const UINT longest = std::max(width, height);
    if (!pixels || (int)longest <= size) {
        return pixels;
    }
    com_ptr<IWICBitmapScaler> scaler;
    if (FAILED(m_wicFactory->CreateBitmapScaler(scaler.put())) ||
        FAILED(scaler->Initialize(pixels.get(),
                                  std::max(1u, size * width / longest),
                                  std::max(1u, size * height / longest),
                                  WICBitmapInterpolationModeFant))) {
        return pixels;
    }
    com_ptr<IWICBitmap> scaled = CopyPixels(m_wicFactory.get(), scaler.get());
    return scaled ? scaled : pixels;
}

// Programs that run other programs (scripts, Java, consoles, control panel
// parts, packaged apps): their own icon isn't their windows'.
bool IsHostProgram(const std::wstring& path) {
    static constexpr PCWSTR kHosts[] = {
        L"rundll32.exe",   L"dllhost.exe",     L"mmc.exe",
        L"java.exe",       L"javaw.exe",       L"python.exe",
        L"pythonw.exe",    L"wscript.exe",     L"cscript.exe",
        L"mshta.exe",      L"powershell.exe",  L"pwsh.exe",
        L"conhost.exe",    L"openconsole.exe", L"applicationframehost.exe",
    };
    const size_t slash = path.find_last_of(L'\\');
    const std::wstring name =
        ToLower(slash == std::wstring::npos ? path : path.substr(slash + 1));
    return std::any_of(std::begin(kHosts), std::end(kHosts),
                       [&](PCWSTR host) { return name == host; });
}

// The large version of a window's icon, at the size the largest icons are
// drawn at: the same icon read again from the file it came from, at 256
// pixels (most apps' largest size), made smaller with care; or, for an icon
// the window made itself, its app's icon (by its AppUserModelID, or its
// program's, unless the program runs other ones).
com_ptr<IWICBitmap> Switcher::ReadLargeIconPixels(HWND hwnd, HICON icon) {
    const int size = LargeIconPixels();
    constexpr int kLargestIcon = 256;
    HICON large = nullptr;
    ICONINFOEXW info{};
    info.cbSize = sizeof(info);
    if (icon && GetIconInfoExW(icon, &info)) {
        if (info.hbmColor) {
            DeleteObject(info.hbmColor);
        }
        if (info.hbmMask) {
            DeleteObject(info.hbmMask);
        }
        const PCWSTR resource = info.szResName[0] ? info.szResName
                                : info.wResID ? MAKEINTRESOURCEW(info.wResID)
                                              : nullptr;
        // Only a full path: the file the icon was loaded from.
        if (resource && wcschr(info.szModName, L'\\')) {
            const std::wstring file = NativeSystemPath(info.szModName);
            if (HMODULE module = LoadLibraryExW(
                    file.c_str(), nullptr,
                    LOAD_LIBRARY_AS_DATAFILE |
                        LOAD_LIBRARY_AS_IMAGE_RESOURCE)) {
                large = (HICON)LoadImageW(module, resource, IMAGE_ICON,
                                          kLargestIcon, kLargestIcon,
                                          LR_DEFAULTCOLOR);
                FreeLibrary(module);
            }
        }
    }
    if (!large) {
        if (auto pixels = ReadAppIconPixels(hwnd)) {
            return pixels;
        }
        const std::wstring path =
            NativeSystemPath(GetWindowProcessPath(hwnd));
        if (path.empty() || IsHostProgram(path) ||
            SHDefExtractIconW(path.c_str(), 0, 0, &large, nullptr,
                              kLargestIcon) != S_OK ||
            !large) {
            return nullptr;
        }
    }
    com_ptr<IWICBitmap> pixels = ReadIconPixelsAt(large, size);
    DestroyIcon(large);
    return pixels;
}

// The size the large icons are made at (pixels), for the session's monitor.
int Switcher::LargeIconPixels() const {
    return (int)std::round(kLargeIconSize * m_dpiScale);
}

// Window icons are usually 32 pixels at 100% scaling, blurry where they're
// drawn larger (see ShowsLargeIcons). This looks for the large version of
// these windows' icons where it wasn't looked for at the session monitor's
// size or a larger one yet (one made larger still looks right smaller), until
// `deadline` (in NowSeconds() time). It reads files, so it's
// done after a session (see RefreshIcons), and for a moment when a session
// opens (see LoadSessionLargeIcons). Returns whether none is left.
bool Switcher::LoadLargeIcons(const std::vector<HWND>& windows,
                              double deadline) {
    const int size = LargeIconPixels();
    for (HWND hwnd : windows) {
        const auto it = m_iconCache.find(hwnd);
        if (it == m_iconCache.end() || it->second.largeSize >= size) {
            continue;
        }
        if (NowSeconds() > deadline) {
            return false;
        }
        CachedIcon& entry = it->second;
        entry.largeSize = size;
        com_ptr<IWICBitmap> pixels = ReadLargeIconPixels(hwnd, entry.source);
        com_ptr<ID2D1Bitmap1> bitmap;
        if (pixels) {
            bitmap = CreateIconBitmap(pixels.get());
        }
        if (bitmap) {
            entry.pixels = pixels;
            entry.bitmap = bitmap;
        }
    }
    return true;
}

// The large icons of the session's windows (see LoadLargeIcons), for at most
// `budget` seconds; the items get the ones found. The rest come in the next
// frames (see RenderFrame), or after the session.
void Switcher::LoadSessionLargeIcons(double budget) {
    std::vector<HWND> windows;
    for (const auto& item : m_items) {
        windows.push_back(item->hwnd);
    }
    m_largeIconsPending = !LoadLargeIcons(windows, NowSeconds() + budget);
    for (auto& item : m_items) {
        const auto it = m_iconCache.find(item->hwnd);
        if (it != m_iconCache.end() && it->second.bitmap &&
            it->second.bitmap.get() != item->icon.get()) {
            item->icon = it->second.bitmap;
            m_redraw = true;
        }
    }
}

com_ptr<ID2D1Bitmap1> Switcher::CreateIconBitmap(IWICBitmap* pixels) {
    com_ptr<ID2D1Bitmap1> bitmap;
    if (FAILED(m_ctx->CreateBitmapFromWicBitmap(pixels, nullptr,
                                                bitmap.put()))) {
        return nullptr;
    }
    return bitmap;
}

com_ptr<ID2D1Bitmap1> Switcher::CreateTargetBitmap(UINT width,
                                                   UINT height,
                                                   DXGI_FORMAT format) {
    com_ptr<ID2D1Bitmap1> bitmap;
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(format, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(m_ctx->CreateBitmap({width, height}, nullptr, 0, &props,
                                   bitmap.put()))) {
        return nullptr;
    }
    return bitmap;
}

// Card shown until the first frame arrives, and for minimized windows.
com_ptr<ID2D1Bitmap1> Switcher::CreatePlaceholder(const Item& item) {
    const float scale =
        std::min(1.0f, 640 / std::max(item.Width(), item.Height()));
    const UINT width = (UINT)std::max(std::lround(item.Width() * scale), 1L);
    const UINT height = (UINT)std::max(std::lround(item.Height() * scale), 1L);

    com_ptr<ID2D1Bitmap1> bitmap = CreateTargetBitmap(width, height);
    if (!bitmap) {
        return nullptr;
    }

    m_ctx->SetTarget(bitmap.get());
    m_ctx->BeginDraw();
    m_ctx->Clear(D2D1::ColorF(0, 0, 0, 0));

    const D2D1_ROUNDED_RECT card{{0.5f, 0.5f, width - 0.5f, height - 0.5f},
                                 8,
                                 8};
    m_brush->SetColor(D2D1::ColorF(0.13f, 0.13f, 0.15f, 0.96f));
    m_ctx->FillRoundedRectangle(card, m_brush.get());
    m_brush->SetColor(D2D1::ColorF(1, 1, 1, 0.14f));
    m_ctx->DrawRoundedRectangle(card, m_brush.get(), 1);

    if (item.icon) {
        const float iconSize =
            std::round(std::min({width * 0.3f, height * 0.3f, 96.0f}));
        const float x = std::round((width - iconSize) / 2);
        const float y = std::round((height - iconSize) / 2);
        m_ctx->DrawBitmap(item.icon.get(), {x, y, x + iconSize, y + iconSize},
                          1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }

    const HRESULT hr = m_ctx->EndDraw();
    m_ctx->SetTarget(nullptr);
    return SUCCEEDED(hr) ? bitmap : nullptr;
}

// Decodes a wallpaper image, scaled and placed the way Windows shows it on a
// width x height monitor. Returns null if the file can't be read.
com_ptr<ID2D1Bitmap1> Switcher::DecodeWallpaper(
    const std::wstring& path,
    UINT width,
    UINT height,
    DESKTOP_WALLPAPER_POSITION position,
    D2D1_RECT_F* rect) {
    com_ptr<IWICBitmapDecoder> decoder;
    com_ptr<IWICBitmapFrameDecode> frame;
    UINT imageWidth = 0, imageHeight = 0;
    if (path.empty() ||
        FAILED(m_wicFactory->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, decoder.put())) ||
        FAILED(decoder->GetFrame(0, frame.put())) ||
        FAILED(frame->GetSize(&imageWidth, &imageHeight)) || !imageWidth ||
        !imageHeight) {
        return nullptr;
    }

    float drawWidth = (float)width;
    float drawHeight = (float)height;
    // The part of the picture that is decoded.
    WICRect part{0, 0, (INT)imageWidth, (INT)imageHeight};
    if (position == DWPOS_SPAN) {
        // One picture over all the monitors: it covers the box around them,
        // and this monitor shows its own part of it, which alone is decoded.
        const float left = (float)GetSystemMetrics(SM_XVIRTUALSCREEN);
        const float top = (float)GetSystemMetrics(SM_YVIRTUALSCREEN);
        const float spanWidth = (float)GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const float spanHeight = (float)GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (spanWidth > 0 && spanHeight > 0) {
            const float scale = std::max(spanWidth / imageWidth,
                                         spanHeight / imageHeight);
            const float originX = left + (spanWidth - imageWidth * scale) / 2;
            const float originY = top + (spanHeight - imageHeight * scale) / 2;
            // This monitor in picture pixels, rounded outwards.
            const INT x0 = std::clamp(
                (INT)std::floor((m_monitor.left - originX) / scale), 0,
                (INT)imageWidth);
            const INT y0 = std::clamp(
                (INT)std::floor((m_monitor.top - originY) / scale), 0,
                (INT)imageHeight);
            const INT x1 = std::clamp(
                (INT)std::ceil((m_monitor.right - originX) / scale), x0,
                (INT)imageWidth);
            const INT y1 = std::clamp(
                (INT)std::ceil((m_monitor.bottom - originY) / scale), y0,
                (INT)imageHeight);
            if (x1 == x0 || y1 == y0) {
                return nullptr;
            }
            part = {x0, y0, x1 - x0, y1 - y0};
            drawWidth = part.Width * scale;
            drawHeight = part.Height * scale;
            const float x = originX + x0 * scale - m_monitor.left;
            const float y = originY + y0 * scale - m_monitor.top;
            *rect = {x, y, x + drawWidth, y + drawHeight};
        } else {
            position = DWPOS_FILL;
        }
    }
    const float scaleX = width / (float)imageWidth;
    const float scaleY = height / (float)imageHeight;
    switch (position) {
        case DWPOS_SPAN:
            break;
        case DWPOS_FIT:
            drawWidth = imageWidth * std::min(scaleX, scaleY);
            drawHeight = imageHeight * std::min(scaleX, scaleY);
            break;
        case DWPOS_STRETCH:
            break;
        case DWPOS_CENTER:
            drawWidth = (float)imageWidth;
            drawHeight = (float)imageHeight;
            break;
        default:  // Fill and tile.
            drawWidth = imageWidth * std::max(scaleX, scaleY);
            drawHeight = imageHeight * std::max(scaleX, scaleY);
            break;
    }
    if (position != DWPOS_SPAN) {
        *rect = {(width - drawWidth) / 2, (height - drawHeight) / 2,
                 (width + drawWidth) / 2, (height + drawHeight) / 2};
    }

    com_ptr<IWICBitmapClipper> clipper;
    IWICBitmapSource* source = frame.get();
    if (position == DWPOS_SPAN) {
        if (FAILED(m_wicFactory->CreateBitmapClipper(clipper.put())) ||
            FAILED(clipper->Initialize(frame.get(), &part))) {
            return nullptr;
        }
        source = clipper.get();
    }

    com_ptr<IWICBitmapScaler> scaler;
    com_ptr<IWICFormatConverter> converter;
    com_ptr<ID2D1Bitmap1> image;
    const UINT scaledWidth = (UINT)std::max(std::lround(drawWidth), 1L);
    const UINT scaledHeight = (UINT)std::max(std::lround(drawHeight), 1L);
    if (FAILED(m_wicFactory->CreateBitmapScaler(scaler.put())) ||
        FAILED(scaler->Initialize(source, scaledWidth, scaledHeight,
                                  WICBitmapInterpolationModeFant)) ||
        FAILED(m_wicFactory->CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(scaler.get(),
                                     GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeMedianCut)) ||
        FAILED(m_ctx->CreateBitmapFromWicBitmap(converter.get(), nullptr,
                                                image.put()))) {
        return nullptr;
    }
    return image;
}

ULONGLONG GetFileWriteTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(),
                                              GetFileExInfoStandard,
                                              &attributes)) {
        return 0;
    }
    return ((ULONGLONG)attributes.ftLastWriteTime.dwHighDateTime << 32) |
           attributes.ftLastWriteTime.dwLowDateTime;
}

// The copy of the current wallpaper that Windows keeps, as a JPEG. It exists
// even when the original can't be read here, e.g. a format WIC can't decode
// (HEIC, AVIF, JPEG XL), a deleted file, or some Windows Spotlight images.
std::wstring GetTranscodedWallpaperPath() {
    WCHAR path[MAX_PATH];
    const DWORD length = ExpandEnvironmentStringsW(
        L"%APPDATA%\\Microsoft\\Windows\\Themes\\TranscodedWallpaper",
        path, ARRAYSIZE(path));
    if (!length || length > ARRAYSIZE(path)) {
        return {};
    }
    return path;
}

// Whether Windows is in light mode (Settings > Personalization > Colors),
// which the system's own parts follow, Alt+Tab included.
bool SystemUsesLightTheme() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                        L"Themes\\Personalize",
                        L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr,
                        &value, &size) == ERROR_SUCCESS &&
           value != 0;
}

// Whether the desktop background is a solid color, with no picture.
bool IsSolidColorBackground() {
    DWORD type = 0;
    DWORD size = sizeof(type);
    return RegGetValueW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                        L"Explorer\\Wallpapers",
                        L"BackgroundType", RRF_RT_REG_DWORD, nullptr, &type,
                        &size) == ERROR_SUCCESS &&
           type == 1;
}

// Mica or Mica Alt (see BackgroundMode), made like the backdrop of Windows 11
// apps (WinUI's Mica): the wallpaper blurred until only its colors are left,
// given the brightness of the theme's tint color (a luminosity blend), then
// turned partly to the tint's gray (a color blend, which Mica Alt skips in
// dark mode, keeping more of the wallpaper's color). Made at a quarter of the
// size, which such a blur can't tell apart.
com_ptr<ID2D1Bitmap1> Switcher::CreateMica(ID2D1Bitmap1* wallpaper,
                                           UINT width,
                                           UINT height,
                                           bool light) {
    const bool alt = m_settings.background == BackgroundMode::MicaAlt;
    // The tint's gray and opacity, as in WinUI (Mica Alt: its base colors).
    const float tint = alt ? (light ? 0xDA : 0x0A) / 255.0f
                           : (light ? 0xF3 : 0x20) / 255.0f;
    const float tintOpacity = light ? 0.5f : (alt ? 0.0f : 0.8f);
    const UINT smallWidth = std::max(width / 4, 1u);
    const UINT smallHeight = std::max(height / 4, 1u);

    com_ptr<ID2D1Bitmap1> reduced =
        CreateTargetBitmap(smallWidth, smallHeight);
    com_ptr<ID2D1Bitmap1> tinted = CreateTargetBitmap(smallWidth, smallHeight);
    com_ptr<ID2D1Bitmap1> result = CreateTargetBitmap(width, height);
    com_ptr<ID2D1Effect> border, blur, luminosityColor, luminosity, tintColor,
        color;
    if (!reduced || !tinted || !result ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1Border, border.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1GaussianBlur, blur.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1Flood, luminosityColor.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1Blend, luminosity.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1Flood, tintColor.put())) ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1Blend, color.put()))) {
        return nullptr;
    }
    // Draws into a bitmap of ours; false if that failed.
    auto drawInto = [&](ID2D1Bitmap1* target, auto&& draw) {
        m_ctx->SetTarget(target);
        m_ctx->BeginDraw();
        m_ctx->Clear(D2D1::ColorF(0, 0, 0, 1));
        draw();
        const HRESULT hr = m_ctx->EndDraw();
        m_ctx->SetTarget(nullptr);
        return SUCCEEDED(hr);
    };

    const D2D1_RECT_F smallRect{0, 0, (float)smallWidth, (float)smallHeight};
    if (!drawInto(reduced.get(), [&] {
            m_ctx->DrawBitmap(wallpaper, smallRect, 1,
                              D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        })) {
        return nullptr;
    }

    // Mirrored edges, so the blur doesn't darken them.
    border->SetInput(0, reduced.get());
    border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X,
                     (UINT32)D2D1_BORDER_EDGE_MODE_MIRROR);
    border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y,
                     (UINT32)D2D1_BORDER_EDGE_MODE_MIRROR);
    blur->SetInputEffect(0, border.get());
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION,
                   std::min(smallWidth, smallHeight) * 0.074f);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,
                   (UINT32)D2D1_BORDER_MODE_HARD);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION,
                   kGaussianBlurOptimizationQuality);
    // Input 0 is the one below, input 1 the one blended over it.
    luminosityColor->SetValue(D2D1_FLOOD_PROP_COLOR,
                              D2D1::Vector4F(tint, tint, tint, 1));
    luminosity->SetInputEffect(0, blur.get());
    luminosity->SetInputEffect(1, luminosityColor.get());
    luminosity->SetValue(D2D1_BLEND_PROP_MODE,
                         (UINT32)D2D1_BLEND_MODE_LUMINOSITY);
    tintColor->SetValue(D2D1_FLOOD_PROP_COLOR,
                        D2D1::Vector4F(tint * tintOpacity, tint * tintOpacity,
                                       tint * tintOpacity, tintOpacity));
    color->SetInputEffect(0, luminosity.get());
    color->SetInputEffect(1, tintColor.get());
    color->SetValue(D2D1_BLEND_PROP_MODE, (UINT32)D2D1_BLEND_MODE_COLOR);
    if (!drawInto(tinted.get(), [&] { m_ctx->DrawImage(color.get()); })) {
        return nullptr;
    }

    const D2D1_RECT_F rect{0, 0, (float)width, (float)height};
    if (!drawInto(result.get(), [&] {
            m_ctx->DrawBitmap(tinted.get(), rect, 1,
                              D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        })) {
        return nullptr;
    }
    return result;
}

void Switcher::UpdateBackground() {
    // Not drawn (see RenderFrame); the picture is kept for the next session.
    if (HasBlackFloor(m_settings.style)) {
        return;
    }
    if (m_settings.background == BackgroundMode::Dim ||
        !m_desktopThumbnails.empty()) {
        m_background = nullptr;
        m_backgroundKey.clear();
        return;
    }

    const UINT width = m_swapWidth;
    const UINT height = m_swapHeight;

    std::wstring path;
    COLORREF color = 0;
    DESKTOP_WALLPAPER_POSITION position = DWPOS_FILL;

    com_ptr<IDesktopWallpaper> wallpaper;
    if (SUCCEEDED(CoCreateInstance(kCLSID_DesktopWallpaper, nullptr,
                                   CLSCTX_ALL,
                                   IID_PPV_ARGS(wallpaper.put())))) {
        wallpaper->GetBackgroundColor(&color);
        wallpaper->GetPosition(&position);

        // Use the wallpaper of the monitor closest to ours.
        UINT count = 0;
        wallpaper->GetMonitorDevicePathCount(&count);
        const LONG centerX = (m_monitor.left + m_monitor.right) / 2;
        const LONG centerY = (m_monitor.top + m_monitor.bottom) / 2;
        long long bestDistance = LLONG_MAX;
        for (UINT i = 0; i < count; i++) {
            LPWSTR monitorId = nullptr;
            if (FAILED(wallpaper->GetMonitorDevicePathAt(i, &monitorId))) {
                continue;
            }
            RECT rect;
            LPWSTR monitorPath = nullptr;
            if (SUCCEEDED(wallpaper->GetMonitorRECT(monitorId, &rect)) &&
                SUCCEEDED(wallpaper->GetWallpaper(monitorId, &monitorPath))) {
                const long long dx = (rect.left + rect.right) / 2 - centerX;
                const long long dy = (rect.top + rect.bottom) / 2 - centerY;
                if (dx * dx + dy * dy < bestDistance) {
                    bestDistance = dx * dx + dy * dy;
                    path = monitorPath ? monitorPath : L"";
                }
            }
            CoTaskMemFree(monitorPath);
            CoTaskMemFree(monitorId);
        }
    }

    if (path.empty()) {
        WCHAR desktopPath[MAX_PATH] = L"";
        if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, ARRAYSIZE(desktopPath),
                                  desktopPath, 0)) {
            path = desktopPath;
        }
    }
    // Live wallpaper apps (e.g. Wallpaper Engine) mark the background as a
    // solid color, but still set a picture of their wallpaper for other apps.
    // So a picture, when there's one, wins over the solid color.
    const bool solidColor = path.empty() && IsSolidColorBackground();
    const std::wstring transcoded =
        solidColor ? std::wstring() : GetTranscodedWallpaperPath();
    const bool mica = m_settings.background == BackgroundMode::Mica ||
                      m_settings.background == BackgroundMode::MicaAlt;
    const bool light = mica && SystemUsesLightTheme();

    // The wallpaper files are often replaced in place, so include their time.
    const std::wstring key =
        path + L"|" + std::to_wstring(GetFileWriteTime(path)) + L"|" +
        transcoded + L"|" + std::to_wstring(GetFileWriteTime(transcoded)) +
        L"|" + std::to_wstring(width) + L"x" + std::to_wstring(height) + L"@" +
        std::to_wstring(m_monitor.left) + L"," +
        std::to_wstring(m_monitor.top) + L"|" +
        std::to_wstring(color) + L"|" + std::to_wstring((int)position) + L"|" +
        std::to_wstring((int)m_settings.background) + L"|" +
        std::to_wstring(m_settings.blurAmount) + L"|" +
        std::to_wstring((int)light);
    if (key == m_backgroundKey) {
        return;
    }
    m_background = nullptr;
    m_backgroundKey = key;

    // Decode the image, scaled to the size it's displayed at.
    com_ptr<ID2D1Bitmap1> image;
    D2D1_RECT_F imageRect{};
    if (!solidColor) {
        image = DecodeWallpaper(path, width, height, position, &imageRect);
        if (!image) {
            image = DecodeWallpaper(transcoded, width, height, position,
                                    &imageRect);
            AppLog(L"Wallpaper \"%s\" can't be read, %s", path.c_str(),
                   image ? L"using Windows' copy of it"
                         : L"and Windows' copy can't either");
        }
        if (!image) {
            // Better than a black screen: the desktop shows through, dimmed,
            // like with the "Dim only" background.
            return;
        }
    }

    com_ptr<ID2D1Bitmap1> composed = CreateTargetBitmap(width, height);
    if (!composed) {
        return;
    }
    m_ctx->SetTarget(composed.get());
    m_ctx->BeginDraw();
    m_ctx->Clear(D2D1::ColorF(GetRValue(color) / 255.0f,
                              GetGValue(color) / 255.0f,
                              GetBValue(color) / 255.0f, 1));
    if (image) {
        m_ctx->DrawBitmap(image.get(), imageRect, 1,
                          D2D1_INTERPOLATION_MODE_LINEAR);
    }
    HRESULT hr = m_ctx->EndDraw();
    m_ctx->SetTarget(nullptr);
    if (FAILED(hr)) {
        return;
    }

    if (mica) {
        com_ptr<ID2D1Bitmap1> material =
            CreateMica(composed.get(), width, height, light);
        m_background = material ? material : composed;
        return;
    }
    if (m_settings.background != BackgroundMode::BlurredWallpaper) {
        m_background = composed;
        return;
    }

    com_ptr<ID2D1Effect> blur;
    com_ptr<ID2D1Bitmap1> blurred = CreateTargetBitmap(width, height);
    if (!blurred ||
        FAILED(m_ctx->CreateEffect(CLSID_D2D1GaussianBlur, blur.put()))) {
        m_background = composed;
        return;
    }
    blur->SetInput(0, composed.get());
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION,
                   m_settings.blurAmount);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,
                   (UINT32)D2D1_BORDER_MODE_HARD);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION,
                   kGaussianBlurOptimizationQuality);

    m_ctx->SetTarget(blurred.get());
    m_ctx->BeginDraw();
    m_ctx->Clear(D2D1::ColorF(0, 0, 0, 1));
    m_ctx->DrawImage(blur.get());
    hr = m_ctx->EndDraw();
    m_ctx->SetTarget(nullptr);
    m_background = SUCCEEDED(hr) ? blurred : composed;
}

DWORD WINAPI UiThreadProc(LPVOID parameter) {
    // Work in physical pixels everywhere.
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error& e) {
        AppLog(L"init_apartment failed: 0x%08X", (UINT)e.code());
        SetEvent((HANDLE)parameter);
        return 1;
    }

    {
        Switcher switcher;
        g_switcher = &switcher;
        const bool created = switcher.CreateOverlay();
        // The creator only waits for the window.
        SetEvent((HANDLE)parameter);
        if (created) {
            switcher.Activate();
            switcher.Run();
        }
        switcher.Shutdown();
        g_switcher = nullptr;
    }

    winrt::uninit_apartment();
    return 0;
}

bool StartThread(LPTHREAD_START_ROUTINE proc, HANDLE* thread, DWORD* threadId) {
    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!started) {
        return false;
    }
    *thread = CreateThread(nullptr, 0, proc, started, 0, threadId);
    if (*thread) {
        WaitForSingleObject(started, INFINITE);
    }
    CloseHandle(started);
    return *thread != nullptr;
}

void StopThread(HANDLE* thread, DWORD threadId) {
    if (!*thread) {
        return;
    }
    PostThreadMessageW(threadId, WM_QUIT, 0, 0);
    WaitForSingleObject(*thread, 1500);
    CloseHandle(*thread);
    *thread = nullptr;
}

void InitModuleGlobals() {
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&InitModuleGlobals),
                       &g_module);
    g_hotkeyMessage = RegisterWindowMessageW(kHotkeyMessageName);
}

bool IsExplorerProcess() {
    WCHAR path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!length || length == ARRAYSIZE(path)) {
        return false;
    }
    PCWSTR name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"explorer.exe") == 0;
}

}  // namespace

static void ShowOnboardingIfNeeded();

namespace {
constexpr UINT WM_APP_OPEN_SETTINGS = WM_APP + 40;
constexpr UINT WM_APP_TRAY_ICON = WM_APP + 41;
constexpr UINT WM_APP_TRAY_NOTIFY = WM_APP + 42;
constexpr wchar_t kControlClassName[] = L"NexusFlowControl";
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\NexusFlow_SingleInstance";

struct TrayToastPayload {
    std::wstring title;
    std::wstring body;
    bool isLow = false;
};

NOTIFYICONDATAW g_trayNid{};
bool g_trayAdded = false;

void EnsureTrayIcon(HWND hwnd) {
    if (g_trayAdded || !hwnd) return;
    ZeroMemory(&g_trayNid, sizeof(g_trayNid));
    g_trayNid.cbSize = sizeof(NOTIFYICONDATAW);
    g_trayNid.hWnd = hwnd;
    g_trayNid.uID = 1001;
    g_trayNid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_trayNid.uCallbackMessage = WM_APP_TRAY_ICON;
    g_trayNid.hIcon = LoadIconW(g_module, MAKEINTRESOURCEW(IDI_APP_ICON));
    wcscpy_s(g_trayNid.szTip, L"NexusFlow");
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_trayNid) != FALSE;
}

void RemoveTrayIcon() {
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_trayNid);
        g_trayAdded = false;
    }
}

void PostTrayToast(HWND hwnd, const std::wstring& title, const std::wstring& body, bool isLow = false) {
    if (!hwnd || !IsWindow(hwnd)) return;
    auto* p = new TrayToastPayload{title, body, isLow};
    if (!PostMessageW(hwnd, WM_APP_TRAY_NOTIFY, 0, reinterpret_cast<LPARAM>(p))) {
        delete p;
    }
}

LRESULT CALLBACK ControlProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_CREATE) {
        EnsureTrayIcon(hwnd);
        RegisterHotKey(hwnd, 901, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'R');
        return 0;
    }
    if (message == WM_HOTKEY && wp == 901) {
        int n = RestoreDesktopFoldersNow();
        FestiveConfig fc = GetFestiveConfigSnapshot();
        fc.folderWidgetEnabled = false;
        ApplyFestiveConfig(fc);
        SaveFestiveConfigToApp(fc);
        wchar_t msgBuf[128]{};
        swprintf_s(msgBuf, L"Возвращено ярлыков на рабочий стол: %d", n);
        PostTrayToast(hwnd, L"NexusFlow · Экстренный возврат", msgBuf, false);
        return 0;
    }
    if (message == WM_APP_OPEN_SETTINGS) {
        ::ShowOnboardingIfNeeded();
        if (wp == 100) ShowSettingsWindow(g_module, hwnd, 2, true);
        else if (wp > 0) ShowSettingsWindow(g_module, hwnd, static_cast<int>(wp), false);
        else ShowSettingsWindow(g_module, hwnd);
        return 0;
    }
    if (message == WM_APP_TRAY_ICON) {
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            ::ShowOnboardingIfNeeded();
            ShowSettingsWindow(g_module, hwnd);
        } else if (lp == WM_RBUTTONUP) {
            POINT pt{};
            GetCursorPos(&pt);
            HMENU menu = CreatePopupMenu();
            if (menu) {
                AppendMenuW(menu, MF_STRING, 1001, L"Открыть настройки");
                AppendMenuW(menu, MF_STRING, 1005, IsDynamicIslandManuallyHidden() ? L"Показать Динамический остров" : L"Скрыть Динамический остров");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 1002, L"Разложить ярлыки по папкам");
                AppendMenuW(menu, MF_STRING, 1003, L"Вернуть ярлыки на стол (Ctrl+Alt+Shift+R)");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 1004, L"Выход");
                SetForegroundWindow(hwnd);
                UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(menu);
                if (cmd == 1001) {
                    ::ShowOnboardingIfNeeded();
                    ShowSettingsWindow(g_module, hwnd);
                } else if (cmd == 1005) {
                    ToggleDynamicIslandVisibility();
                } else if (cmd == 1002) {
                    int n = OrganizeDesktopFoldersNow();
                    FestiveConfig fc = GetFestiveConfigSnapshot();
                    fc.folderWidgetEnabled = true;
                    fc.widgetWinDVisible = true;
                    ApplyFestiveConfig(fc);
                    SaveFestiveConfigToApp(fc);
                    wchar_t msgBuf[128]{};
                    swprintf_s(msgBuf, L"Ярлыков в папках: %d", n);
                    PostTrayToast(hwnd, L"NexusFlow · Папки рабочего стола", msgBuf, false);
                } else if (cmd == 1003) {
                    int n = RestoreDesktopFoldersNow();
                    FestiveConfig fc = GetFestiveConfigSnapshot();
                    fc.folderWidgetEnabled = false;
                    ApplyFestiveConfig(fc);
                    SaveFestiveConfigToApp(fc);
                    wchar_t msgBuf[128]{};
                    swprintf_s(msgBuf, L"Возвращено ярлыков на стол: %d", n);
                    PostTrayToast(hwnd, L"NexusFlow · Возврат на стол", msgBuf, false);
                } else if (cmd == 1004) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
        }
        return 0;
    }
    if (message == WM_APP_TRAY_NOTIFY) {
        auto* payload = reinterpret_cast<TrayToastPayload*>(lp);
        if (payload) {
            EnsureTrayIcon(hwnd);
            if (g_trayAdded) {
                g_trayNid.uFlags = NIF_INFO | NIF_ICON | NIF_TIP;
                wcsncpy_s(g_trayNid.szInfoTitle, payload->title.c_str(), _TRUNCATE);
                wcsncpy_s(g_trayNid.szInfo, payload->body.c_str(), _TRUNCATE);
                g_trayNid.dwInfoFlags = payload->isLow ? NIIF_WARNING : NIIF_INFO;
                Shell_NotifyIconW(NIM_MODIFY, &g_trayNid);
                g_trayNid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            }
            delete payload;
        }
        return 0;
    }
    if (message == WM_COMMAND) {
        return 0;
    }
    if (message == WM_DESTROY) {
        UnregisterHotKey(hwnd, 901);
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
}

static DWORD WINAPI MemoryWatchdogProc(LPVOID) {
    Sleep(3500);
    EmptyWorkingSet(GetCurrentProcess());
    int overStreak = 0;
    for (;;) {
        Sleep(4000);
        if (AppGetIntSetting(L"memoryWatchdog") == 0) {
            overStreak = 0;
            continue;
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) {
            continue;
        }
        const SIZE_T wsMB = pmc.WorkingSetSize / (1024 * 1024);
        const SIZE_T privMB = pmc.PrivateUsage / (1024 * 1024);
        auto gracefulExit = []() {
            if (HWND ctrl = FindWindowW(kControlClassName, nullptr)) {
                PostMessageW(ctrl, WM_CLOSE, 0, 0);
                Sleep(2500);
            }
            ExitProcess(1);
        };
        if (wsMB > 300) {
            // Reclaim stale/file-mapped pages before deciding whether a real leak exists
            EmptyWorkingSet(GetCurrentProcess());
            Sleep(400);
            ZeroMemory(&pmc, sizeof(pmc));
            pmc.cb = sizeof(pmc);
            if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) {
                const SIZE_T wsAfterMB = pmc.WorkingSetSize / (1024 * 1024);
                const SIZE_T privAfterMB = pmc.PrivateUsage / (1024 * 1024);
                if (wsAfterMB > 420 && privAfterMB > 380) {
                    if (++overStreak >= 3) {
                        AppLog(L"Memory watchdog: ws=%u MB priv=%u MB, exiting",
                               (UINT)wsAfterMB, (UINT)privAfterMB);
                        MessageBoxW(nullptr,
                            L"NexusFlow обнаружил утечку памяти (>420 МБ) и будет закрыт.\n\n"
                            L"NexusFlow exceeded safe memory limit (>420 MB) and will exit.",
                            L"NexusFlow - Memory Watchdog", MB_OK | MB_ICONWARNING | MB_TOPMOST);
                        gracefulExit();
                    }
                    continue;
                }
            }
        } else if (privMB > 460) {
            if (++overStreak >= 3) {
                AppLog(L"Memory watchdog: priv=%u MB, exiting", (UINT)privMB);
                gracefulExit();
            }
            continue;
        }
        overStreak = 0;
    }
    return 0;
}

static void StartMemoryWatchdog() {
    HANDLE t = CreateThread(nullptr, 0, MemoryWatchdogProc, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

static void InitThemeFromConfig() {
    if (AppGetIntSetting(L"syncWindowsTheme") != 0) {
        DWORD value = 1;
        DWORD size = sizeof(value);
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                          0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
            RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr, (LPBYTE)&value, &size);
            RegCloseKey(key);
        }
        g_theme = (value == 0) ? 2 : 1;
    } else {
        int saved = AppGetIntSetting(L"theme");
        if (saved == 3) saved = 6;
        if (saved >= 1 && saved <= 10) {
            g_theme = saved;
        }
    }
    NexusTheme::g_activeThemeId.store(g_theme.load(std::memory_order_relaxed), std::memory_order_relaxed);
    NexusTheme::g_uiFontMode.store(std::clamp(AppGetIntSetting(L"uiFontMode"), 0, 2),
                                   std::memory_order_relaxed);
}

static void ShowOnboardingIfNeeded() {
    const wchar_t* ver = L"2.5.0";
    wchar_t last[64]{};
    GetPrivateProfileStringW(L"State", L"lastSeenVersion", L"", last, 64, AppStatePath().c_str());
    const bool newVersion = (wcscmp(last, ver) != 0);
    const bool greetOnStart = (AppGetIntSetting(L"nyGreetingOnStart") != 0);
    const bool cityChosen = (AppGetIntSetting(L"weatherCityChosen") != 0);
    if (cityChosen && (newVersion || greetOnStart)) {
        g_openAboutOnStart.store(true);
    }
    if (newVersion) {
        WritePrivateProfileStringW(L"State", L"lastSeenVersion", ver, AppStatePath().c_str());
    }
}

static bool HasSilentStartupFlag() {
    const wchar_t* cmd = GetCommandLineW();
    if (!cmd) return false;
    return wcsstr(cmd, L"--background") != nullptr ||
           wcsstr(cmd, L"-background") != nullptr ||
           wcsstr(cmd, L"--silent") != nullptr ||
           wcsstr(cmd, L"-silent") != nullptr ||
           wcsstr(cmd, L"--autostart") != nullptr;
}

static void UpgradeAutoStartRegIfMissingFlag() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) return;
    wchar_t val[MAX_PATH * 2]{};
    DWORD sz = sizeof(val) - sizeof(wchar_t);
    DWORD type = 0;
    if (RegQueryValueExW(key, L"NexusFlow", nullptr, &type, reinterpret_cast<LPBYTE>(val), &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        val[std::min<size_t>(sz / sizeof(wchar_t), std::size(val) - 1)] = L'\0';
        if (val[0] != 0 && wcsstr(val, L"--background") == nullptr) {
            std::wstring low = val;
            for (auto& c : low) c = static_cast<wchar_t>(towlower(c));
            if (low.find(L"nexusflowsettings.exe") != std::wstring::npos) {
                wchar_t path[MAX_PATH]{};
                GetModuleFileNameW(nullptr, path, MAX_PATH);
                std::wstring cmd = L"\"" + std::wstring(path) + L"\" --background";
                RegSetValueExW(key, L"NexusFlow", 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(cmd.c_str()),
                               static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
            }
        }
    }
    RegCloseKey(key);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    const wchar_t* earlyCmd = GetCommandLineW();
    if (earlyCmd && wcsstr(earlyCmd, L"--restore-folders") != nullptr) {
        RestoreDesktopFoldersNow();
        CoUninitialize();
        return 0;
    }
    InitModuleGlobals();
    InitThemeFromConfig();
    StartMemoryWatchdog();
    UpgradeAutoStartRegIfMissingFlag();
    const bool startSilent = HasSilentStartupFlag();
    const wchar_t* fullCmd = GetCommandLineW();
    const bool testAlerts = fullCmd && (wcsstr(fullCmd, L"--test-alerts") != nullptr);

    HANDLE mutex = CreateMutexW(nullptr, FALSE, kSingleInstanceMutexName);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (testAlerts) {
            if (HWND w = FindWindowW(L"NexusFlowTaskbarWidget", nullptr)) {
                PostMessageW(w, WM_APP + 89, 2, 0);
            }
            CloseHandle(mutex);
            return 0;
        }
        HWND existing = FindWindowW(kControlClassName, nullptr);
        for (int tries = 0; !existing && tries < 18; ++tries) {
            Sleep(100);
            existing = FindWindowW(kControlClassName, nullptr);
        }
        if (existing) {
            if (!startSilent) {
                AllowSetForegroundWindow(ASFW_ANY);
                PostMessageW(existing, WM_APP_OPEN_SETTINGS, 0, 0);
            }
            CloseHandle(mutex);
            return 0;
        }
        // Previous instance lost its control window (e.g. stalled during shutdown) — clear stale process and recover.
        DWORD selfPid = GetCurrentProcessId();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ProcessID != selfPid && _wcsicmp(pe.szExeFile, L"NexusFlowSettings.exe") == 0) {
                        if (HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID)) {
                            TerminateProcess(hp, 0);
                            WaitForSingleObject(hp, 1000);
                            CloseHandle(hp);
                        }
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
        CloseHandle(mutex);
        mutex = CreateMutexW(nullptr, FALSE, kSingleInstanceMutexName);
    }

    if (!startSilent) ShowOnboardingIfNeeded();

    if (!StartThread(UiThreadProc, &g_uiThread, &g_uiThreadId) || !g_overlayWnd) {
        MessageBoxW(nullptr, L"Could not create the switcher overlay.", L"NexusFlow", MB_ICONERROR);
        StopThread(&g_uiThread, g_uiThreadId);
        if (mutex) CloseHandle(mutex);
        return 1;
    }
    if (!StartThread(HookThreadProc, &g_hookThread, &g_hookThreadId)) {
        MessageBoxW(nullptr, L"Could not install the keyboard hook.", L"NexusFlow", MB_ICONERROR);
        StopThread(&g_uiThread, g_uiThreadId);
        if (mutex) CloseHandle(mutex);
        return 1;
    }
    WNDCLASSW cls{};
    cls.lpfnWndProc = ControlProc;
    cls.hInstance = instance;
    cls.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
    cls.lpszClassName = kControlClassName;
    RegisterClassW(&cls);
    HWND control = CreateWindowW(cls.lpszClassName, L"NexusFlow", 0, 0, 0, 0, 0,
                                 nullptr, nullptr, instance, nullptr);
    if (!control) {
        StopThread(&g_hookThread, g_hookThreadId);
        StopThread(&g_uiThread, g_uiThreadId);
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    // Open settings only on manual launch; autostart runs silently in background.
    SetTaskbarWheelVolumeEnabled(AppGetIntSetting(L"wheelVolume") != 0);
    SetVolumeOsdTheme(AppGetIntSetting(L"osdTheme"));
    SetTaskbarAppearanceConfig(
        AppStringSetting::make(L"taskbarStyle").get(),
        AppGetIntSetting(L"taskbarOpacity"),
        AppGetIntSetting(L"taskbarDynamic") != 0,
        AppGetIntSetting(L"taskbarFollowTheme") != 0);
    StartTaskbarVolumeMonitor(instance);
    SetBatteryNotificationsEnabled(AppGetIntSetting(L"taskbarBatteryNotify") != 0);
    SetBatteryNotifyCallback([control](const std::wstring& title, const std::wstring& body, bool isLow) {
        if (control && IsWindow(control)) {
            auto* p = new TrayToastPayload{title, body, isLow};
            if (!PostMessageW(control, WM_APP_TRAY_NOTIFY, 0, reinterpret_cast<LPARAM>(p))) {
                delete p;
            }
        }
    });
    StartBatteryAndSpecsMonitor();
    {
        TaskbarWidgetItemsConfig ic;
        ic.preset = AppStringSetting::make(L"taskbarSpecPreset").get();
        ic.showCpuPct = AppGetIntSetting(L"taskbarShowCpuPct") != 0;
        ic.showCpuTemp = AppGetIntSetting(L"taskbarShowCpuTemp") != 0;
        ic.showGpuPct = AppGetIntSetting(L"taskbarShowGpuPct") != 0;
        ic.showGpuTemp = AppGetIntSetting(L"taskbarShowGpuTemp") != 0;
        ic.showRam = AppGetIntSetting(L"taskbarShowRam") != 0;
        ic.showMaxTemp = AppGetIntSetting(L"taskbarShowMaxTemp") != 0;
        ic.showBatteriesInSpecs = AppGetIntSetting(L"taskbarShowBatteriesInSpecs") != 0;
        std::wstring rf = AppStringSetting::make(L"taskbarRamFormat").get();
        ic.ramFormat = (rf == L"used_total") ? 1 : (rf == L"pct" ? 2 : 0);
        ic.pollRateMode = std::clamp(AppGetIntSetting(L"taskbarSpecsRate"), 0, 2);
        SetTaskbarWidgetItemsConfig(ic);
    }
    SetTaskbarWidgetConfig(
        AppGetIntSetting(L"taskbarWidgetEnabled") != 0,
        AppGetIntSetting(L"taskbarWidgetSpecsMode") != 0,
        std::clamp(AppGetIntSetting(L"taskbarWidgetAccent"), 0, 7));
    StartTaskbarWidget(instance, control);
    {
        FestiveConfig fc = LoadFestiveConfigFromApp();
        SetWeatherLocation(fc.weatherCity, fc.weatherLat, fc.weatherLon);
        StartWeatherService();
        ApplyFestiveConfig(fc);
    }
    StartFestiveFx(instance, control);
    ApplyDynamicIslandConfig(LoadDynamicIslandConfigFromApp());
    StartDynamicIsland(instance, control);
    ApplyPhoneBridgeEnabled(AppGetIntSetting(L"phoneBridgeEnabled") != 0);
    ApplyPhoneRemotePowerEnabled(AppGetIntSetting(L"phoneRemotePower") != 0);
    StartPhoneBridge();
    if (!startSilent || AppGetIntSetting(L"weatherCityChosen") == 0) {
        PostMessageW(control, WM_APP_OPEN_SETTINGS, 0, 0);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // Release single-instance mutex immediately so relaunching never gets blocked by teardown.
    if (mutex) { CloseHandle(mutex); mutex = nullptr; }
    HANDLE exitGuard = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        Sleep(3000);
        ExitProcess(0);
        return 0;
    }, nullptr, 0, nullptr);
    if (exitGuard) CloseHandle(exitGuard);

    StopPhoneBridge();
    StopDynamicIsland();
    StopFestiveFx();
    StopWeatherService();
    StopTaskbarWidget();
    StopBatteryAndSpecsMonitor();
    StopTaskbarVolumeMonitor();
    g_ready = false;
    StopThread(&g_hookThread, g_hookThreadId);
    g_switching = false;
    StopThread(&g_uiThread, g_uiThreadId);
    return 0;
}
