#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// NexusUI
//
// Minimalist C++/Direct2D settings, cursors & selection color shell:
//   * AppPage            - Settings / Devs / Memory
//   * ThemeColors        - 5 themes (Neon, Midnight, Aurora, AMOLED, Windows)
//   * NexusSettingsData  - clean state synced with %APPDATA%\NexusFlow\config.ini
//   * NexusUI            - cached GPU brushes, zero-lag D2D rendering, smooth animations
// ---------------------------------------------------------------------------

enum class AppPage { Settings, TaskbarEditor, CursorsPage, SelectionPage, NotifStats, About, Devs, Memory };

namespace NexusTheme {

struct ThemeColors {
    const wchar_t* id = L"windows";
    const wchar_t* name = L"Windows";
    bool liquidGlass = false;

    D2D1_COLOR_F background{};
    D2D1_COLOR_F panel{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F text{};

    D2D1_COLOR_F bgTop{};
    D2D1_COLOR_F bgBottom{};
    D2D1_COLOR_F panel2{};
    D2D1_COLOR_F row{};
    D2D1_COLOR_F rowHover{};
    D2D1_COLOR_F border{};
    D2D1_COLOR_F borderStrong{};
    D2D1_COLOR_F muted{};
    D2D1_COLOR_F accent2{};
    D2D1_COLOR_F accentText{};
    D2D1_COLOR_F danger{};
    D2D1_COLOR_F dangerText{};
    D2D1_COLOR_F inputBg{};
    D2D1_COLOR_F toggleOff{};
    D2D1_COLOR_F toggleKnob{};
    D2D1_COLOR_F glowA{};
    D2D1_COLOR_F glowB{};
    D2D1_COLOR_F scroll{};
};

inline D2D1_COLOR_F C(float r, float g, float b, float a = 1.0f) {
    return D2D1::ColorF(r, g, b, a);
}

inline D2D1_COLOR_F C255(int r, int g, int b, int a = 255) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}

inline D2D1_COLOR_F Lerp(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return C(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
             a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
}

inline D2D1_COLOR_F WithA(const D2D1_COLOR_F& c, float a) {
    return C(c.r, c.g, c.b, a);
}

// 1 = Windows, 2 = AMOLED, 4 = Midnight, 5 = Aurora, 6 = iOS 26, 7 = NY, 10 = Nothing.
ThemeColors GetTheme(int themeId);
bool PtIn(const D2D1_RECT_F& r, D2D1_POINT_2F p);

// Shared live UI & Alt+Tab font mode:
//   0 = Auto (Ndot57 dot-matrix for Nothing theme, default face otherwise)
//   1 = Standard system font everywhere
//   2 = Ndot57 dot-matrix pixel font everywhere
inline std::atomic<int> g_uiFontMode{0};
inline std::atomic<int> g_activeThemeId{1};

struct CompactThemePalette {
    uint32_t bgRgb = 0x181818;
    uint32_t accentRgb = 0x0078D7;
    bool dark = true;
    bool dotStyle = false;
    bool oledStyle = false;
    bool minimalStyle = false;
    bool hasCustomThemeTint = false;
};

inline CompactThemePalette ResolveCompactThemePalette(int themeId) {
    switch (themeId) {
    case 10: return {0x0B0B0D, 0xD71921, true,  true,  false, false, true};  // Nothing OS
    case 2:  return {0x040509, 0x00D6F0, true,  false, true,  false, true};  // AMOLED
    case 4:  return {0x151A22, 0x88C0D0, true,  false, false, true,  true};  // Nord
    case 5:  return {0xEEF2F7, 0x0067C0, false, false, false, false, true};  // Light
    case 6:  return {0x17181C, 0xE2E5EB, true,  false, false, true,  true};  // Graphite
    case 7:  return {0x0C1B25, 0xFAC648, true,  false, false, true,  true};  // Holiday / New Year
    default: return {0x181818, 0x0078D7, true,  false, false, false, false}; // Windows / Default
    }
}

inline D2D1_COLOR_F ResolveWidgetAccentColor(int accentId, int themeId) {
    auto hex = [](uint32_t rgb) {
        return D2D1::ColorF(((rgb >> 16) & 0xFF) / 255.0f,
                            ((rgb >> 8) & 0xFF) / 255.0f,
                            (rgb & 0xFF) / 255.0f, 1.0f);
    };
    switch (accentId) {
    case 1: return hex(0x75D9FF); // Лёд
    case 2: return hex(0xD71921); // Nothing Красный
    case 3: return hex(0xFFC74D); // Золото
    case 4: return hex(0x52E08F); // Изумруд
    case 5: return hex(0xF25CAD); // Неон Розовый
    case 6: return hex(0xA855F7); // Фиолетовый
    case 7: return hex(0xF2F4F8); // Белый
    default: {
        const auto pal = ResolveCompactThemePalette(themeId);
        return pal.hasCustomThemeTint ? hex(pal.accentRgb) : hex(0x75D9FF);
    }
    }
}

inline const wchar_t* FontModeLabel(int fontMode) {
    switch (std::clamp(fontMode, 0, 2)) {
    case 1: return L"Обычный (текущий)";
    case 2: return L"Nothing Pixel (ndot57)";
    default: return L"Авто (Ndot57 в Nothing)";
    }
}

namespace detail {

class DotMemFontStream : public IDWriteFontFileStream {
    std::atomic<ULONG> ref_{1};
    const uint8_t* data_;
    UINT64 size_;
public:
    DotMemFontStream(const uint8_t* d, UINT64 s) : data_(d), size_(s) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteFontFileStream)) {
            *ppv = static_cast<IDWriteFontFileStream*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE ReadFileFragment(void const** fragStart, UINT64 fileOffset, UINT64 fragSize, void** ctx) override {
        if (!fragStart || !ctx || fragSize > size_ || fileOffset > size_ - fragSize) return E_INVALIDARG;
        *fragStart = data_ + fileOffset;
        *ctx = nullptr;
        return S_OK;
    }
    void STDMETHODCALLTYPE ReleaseFileFragment(void*) override {}
    HRESULT STDMETHODCALLTYPE GetFileSize(UINT64* fileSize) override {
        if (!fileSize) return E_POINTER;
        *fileSize = size_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLastWriteTime(UINT64* lastWriteTime) override {
        if (!lastWriteTime) return E_POINTER;
        *lastWriteTime = 0;
        return S_OK;
    }
};

class DotMemFontFileLoader : public IDWriteFontFileLoader {
    std::atomic<ULONG> ref_{1};
    const uint8_t* data_;
    UINT64 size_;
public:
    DotMemFontFileLoader(const uint8_t* d, UINT64 s) : data_(d), size_(s) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteFontFileLoader)) {
            *ppv = static_cast<IDWriteFontFileLoader*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE CreateStreamFromKey(void const*, UINT32, IDWriteFontFileStream** stream) override {
        if (!stream) return E_POINTER;
        *stream = new DotMemFontStream(data_, size_);
        return S_OK;
    }
};

class DotMemFontEnumerator : public IDWriteFontFileEnumerator {
    std::atomic<ULONG> ref_{1};
    IDWriteFactory* fac_;
    IDWriteFontFileLoader* loader_;
    bool moved_ = false;
public:
    DotMemFontEnumerator(IDWriteFactory* f, IDWriteFontFileLoader* l) : fac_(f), loader_(l) { fac_->AddRef(); loader_->AddRef(); }
    ~DotMemFontEnumerator() { fac_->Release(); loader_->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteFontFileEnumerator)) {
            *ppv = static_cast<IDWriteFontFileEnumerator*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE MoveNext(BOOL* hasCurrentFile) override {
        if (!hasCurrentFile) return E_POINTER;
        if (!moved_) { moved_ = true; *hasCurrentFile = TRUE; }
        else { *hasCurrentFile = FALSE; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentFontFile(IDWriteFontFile** fontFile) override {
        if (!fontFile) return E_POINTER;
        UINT32 key = 305;
        return fac_->CreateCustomFontFileReference(&key, sizeof(key), loader_, fontFile);
    }
};

class DotMemFontCollectionLoader : public IDWriteFontCollectionLoader {
    std::atomic<ULONG> ref_{1};
    IDWriteFontFileLoader* fileLoader_;
public:
    explicit DotMemFontCollectionLoader(IDWriteFontFileLoader* l) : fileLoader_(l) { fileLoader_->AddRef(); }
    ~DotMemFontCollectionLoader() { fileLoader_->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteFontCollectionLoader)) {
            *ppv = static_cast<IDWriteFontCollectionLoader*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE CreateEnumeratorFromKey(IDWriteFactory* fac, void const*, UINT32, IDWriteFontFileEnumerator** enumerator) override {
        if (!enumerator) return E_POINTER;
        *enumerator = new DotMemFontEnumerator(fac, fileLoader_);
        return S_OK;
    }
};

} // namespace detail

inline IDWriteFontCollection* GetEmbeddedDotFontCollection(IDWriteFactory* dwFactory) {
    if (!dwFactory) return nullptr;
    static std::mutex s_mtx;
    struct CacheEntry {
        IDWriteFactory* fac = nullptr;
        IDWriteFontCollection* col = nullptr;
    };
    static std::vector<CacheEntry> s_cache;
    static const uint8_t* s_bytes = nullptr;
    static UINT64 s_size = 0;
    static detail::DotMemFontFileLoader* s_fileLoader = nullptr;
    static detail::DotMemFontCollectionLoader* s_colLoader = nullptr;

    std::lock_guard<std::mutex> lock(s_mtx);
    for (const auto& e : s_cache) {
        if (e.fac == dwFactory && e.col) return e.col;
    }
    if (!s_bytes) {
        HMODULE mod = GetModuleHandleW(nullptr);
        HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(305), RT_RCDATA);
        if (res) {
            DWORD sz = SizeofResource(mod, res);
            HGLOBAL loaded = LoadResource(mod, res);
            if (loaded && sz > 0) {
                s_bytes = static_cast<const uint8_t*>(LockResource(loaded));
                s_size = sz;
            }
        }
        if (!s_bytes || s_size == 0) return nullptr;
        s_fileLoader = new detail::DotMemFontFileLoader(s_bytes, s_size);
        s_colLoader = new detail::DotMemFontCollectionLoader(s_fileLoader);
    }

    dwFactory->RegisterFontFileLoader(s_fileLoader);
    dwFactory->RegisterFontCollectionLoader(s_colLoader);
    UINT32 key = 305;
    IDWriteFontCollection* col = nullptr;
    if (SUCCEEDED(dwFactory->CreateCustomFontCollection(s_colLoader, &key, sizeof(key), &col)) && col) {
        UINT32 idx = 0; BOOL exists = FALSE;
        if (SUCCEEDED(col->FindFamilyName(L"Ndot57", &idx, &exists)) && exists) {
            s_cache.push_back({dwFactory, col});
            return col;
        }
        col->Release();
    }
    return nullptr;
}

inline const wchar_t* ResolveUiFontFace(int fontMode, int themeId, IDWriteFactory* dwFactory,
                                        const wchar_t* defaultFace, IDWriteFontCollection** outCollection) {
    if (outCollection) *outCollection = nullptr;
    const int fm = std::clamp(fontMode, 0, 2);
    const bool wantDot = (fm == 2) || (fm == 0 && themeId == 10);
    if (wantDot && dwFactory) {
        if (IDWriteFontCollection* col = GetEmbeddedDotFontCollection(dwFactory)) {
            if (outCollection) *outCollection = col;
            return L"Ndot57";
        }
    }
    return defaultFace ? defaultFace : L"Segoe UI";
}

} // namespace NexusTheme

struct CursorPackEntry {
    std::wstring name;
    std::wstring path;
    int fileCount = 0;
    bool active = false;
};

struct PhoneTransferUiInfo {
    bool autoAcceptFiles = false;
    std::wstring receiveDir;
    std::wstring lastReceivedText;
    std::wstring lastReceivedFilePath;
    std::wstring lastTransferStatus;
    bool hasPendingOffer = false;
    std::wstring pendingOfferName;
    uint64_t pendingOfferBytes = 0;
    bool xferActive = false;
    bool xferUpload = false;
    std::wstring xferName;
    uint64_t xferDone = 0;
    uint64_t xferTotal = 0;
    double xferMbps = 0.0;
};

struct NotifStatEntryUi {
    std::wstring timeStr;
    std::wstring dateStr;
    std::wstring origin;
    std::wstring app;
    std::wstring sender;
    std::wstring body;
    uint32_t color = 0x38BDF8;
};

struct NotifSourceStatUi {
    std::wstring app;
    std::wstring origin;
    int count = 0;
    uint32_t color = 0x38BDF8;
};

struct NotifStatsUiInfo {
    std::wstring dateStr;
    int totalToday = 0;
    int phoneToday = 0;
    int pcToday = 0;
    std::wstring topApp;
    int topAppCount = 0;
    std::wstring topSender;
    int topSenderCount = 0;
    int peakHour = -1;
    int peakHourCount = 0;
    std::array<int, 24> hourlyCounts{};
    std::vector<NotifSourceStatUi> sources;
    std::vector<NotifStatEntryUi> recent;
};

struct NexusSettingsData {
    // Appearance
    int themeId = 1;
    int uiFontMode = 0; // 0=Auto (Ndot57 in Nothing), 1=Standard, 2=Ndot57 pixel
    int animationStyle = 0;
    bool frameFx = true;
    bool syncWindowsTheme = false;
    bool shadows = true;
    std::wstring backgroundMode = L"blur";
    std::wstring altTabAccentColor = L"theme";

    // Behavior
    bool groupWindows = true;
    bool wheelVolume = true;
    bool closeButton = true;
    bool switchSoundEnabled = false;
    std::wstring switchSound = L"builtin:2";
    int switchSoundVolume = 20;
    int showDelayMs = 40;
    std::wstring blacklist;
    std::wstring pinnedWindows;

    // Taskbar
    std::wstring taskbarStyle = L"default"; // default, clear, blur, acrylic, opaque, newyear, nothing, theme
    int taskbarOpacity = 35;                // 0..100
    int osdTheme = 0;                       // 0=Auto Win11, 1=Light Win11, 2=Dark Win11
    bool taskbarDynamic = false;
    bool taskbarFollowTheme = true;         // Color taskbar & taskbar widget according to active theme (e.g. Nothing)
    bool taskbarAutoHide = false;
    bool taskbarAlignCenter = true;         // Win 11 Center vs Left
    bool taskbarWidgetEnabled = true;       // Battery Hub + PC Specs widget
    bool taskbarWidgetSpecsMode = false;    // false=Batteries, true=PC Specs
    bool taskbarBatteryNotify = true;       // Low/charging Windows notifications
    int taskbarWidgetAccent = 0;            // 0=Auto (Theme), 1..7 explicit widget accents

    // Taskbar Widget Editor
    std::wstring taskbarSpecPreset = L"all"; // all, essential, gamer, minimal, full, custom
    bool taskbarShowCpuPct = true;
    bool taskbarShowCpuTemp = false;
    bool taskbarShowGpuPct = true;
    bool taskbarShowGpuTemp = false;
    bool taskbarShowRam = true;
    bool taskbarShowMaxTemp = true;
    bool taskbarShowBatteriesInSpecs = false;
    std::wstring taskbarRamFormat = L"used"; // used, used_total, pct
    int taskbarSpecsRate = 1;                // 0=2s, 1=1s, 2=0.5s

    // Festive / Snow / Garland / New Year Desktop Widget
    std::wstring festivePreset = L"winter_vibe";
    bool snowEnabled = true;
    bool snowDesktopOnly = true;
    bool windowSnowEnabled = true;
    bool taskbarSnowEnabled = true;
    bool snowplowEnabled = true;
    int snowplowSkin = 0;      // 0=Default, 1=Coca-Cola, 2=Fortnite
    int snowDensity = 1;       // 0=Light, 1=Medium, 2=Blizzard
    int snowSpeedPct = 95;     // 15..200
    int snowFps = 30;          // 10..120 FPS
    int garlandMode = 1;       // 0..6
    int garlandBrightness = 1; // 0..2
    bool garlandOverApps = false;
    bool treeEnabled = true;
    bool treeDecorEnabled = true;
    int treeSide = 0;          // 0=Left, 1=Right
    int treeScale = 1;         // 0=Compact, 1=Normal, 2=Large
    bool snowmanEnabled = true;
    int snowmanCount = 1;      // 1..3
    int snowmanScale = 1;      // 0=Compact, 1=Normal, 2=Large
    bool snowmanWalk = true;
    bool nyWidgetEnabled = true;
    int nyWidgetContent = 1;   // 0..3
    int nyWidgetStyle = 1;     // 0..3
    int nyWidgetOpacity = 35;  // 0..100
    int nyWidgetScale = 1;     // 0..2
    int nyWidgetAccent = 0;    // 0..7 (0=Auto Theme, 1..7 colors)
    bool nyWidgetLocked = false;
    bool pcWidgetEnabled = false;
    bool batWidgetEnabled = false;
    bool mediaWidgetEnabled = false;
    bool widgetJellyFx = true;
    bool widgetWinDVisible = true;
    bool clipWidgetEnabled = false;
    bool clipWidgetMask = false;
    bool netWidgetEnabled = false;
    bool weatherWidgetEnabled = false;
    std::wstring weatherCity = L"Москва";
    double weatherLat = 55.7558;
    double weatherLon = 37.6173;
    std::wstring weatherSearchQuery;
    bool sysWidgetEnabled = false;
    bool folderWidgetEnabled = false;
    int folderGridIdx = 1;
    bool folderShowLabels = true;
    bool folderTakeFromDesktop = true;
    std::wstring folderItems;
    bool quickWidgetEnabled = false;

    // Dynamic Island
    bool islandEnabled = true;
    int islandShowMode = 0;     // 0=Smart, 1=Always, 2=Streams
    int islandGlassMode = 0;    // 0=Follow, 1=Liquid, 2=Acrylic
    int islandThemeMode = 0;    // 0=Auto, 1=Dark, 2=Light
    int islandBlur = 5;         // 0..10
    int islandOpacity = 94;     // 25..100
    int islandFontScale = 100;  // 80..140
    int islandSkin = 0;         // 0=Liquid Glass, 1=Nothing, 2=Neon OLED, 3=Minimal
    int islandAccent = 0;       // 0=Auto, 1=Nothing Red, 2=Cyan, 3=Emerald, 4=Gold, 5=White
    bool islandFollowTheme = true; // Auto-adapt Dynamic Island to app theme
    bool weatherCityChosen = true;
    bool islandHotkey = true;   // Ctrl+Alt+I
    bool islandInGames = false; // Show full Dynamic Island over fullscreen games
    bool islandBrowserLine = true; // Auto-collapse to line in browsers & pop out on notifications
    bool islandMusic = true;
    bool islandVolume = true;
    bool islandClipboard = true;
    bool islandLayout = true;
    bool islandCaps = true;
    bool islandAudio = true;
    bool islandNotify = true;
    bool islandCalls = true;
    bool islandWeather = true;
    bool islandPetEnabled = true;
    int  islandPetSkin = 0;     // 0=Кот, 1=Мишка (рус), 2=Квант-Бот (креатив)
    bool islandDownloads = true;
    bool islandGameStats = true;
    bool islandTools = true;

    // System
    bool autoStart = false;
    bool memoryWatchdog = true;
    bool nyGreetingOnStart = true;
    bool nyMusicOnStart = true;
    bool glassUiBackdrop = true;
    int  stretchCompMode = 0; // 0=auto, 1=force 4:3->16:9 (0.75x), 2=off (1:1)

    // Phone Wi-Fi Notifications Bridge & Transfer (Dynamic Island)
    bool phoneBridgeEnabled = true;
    bool phoneRemotePower = true;
    bool phoneAutoAcceptFiles = false;
    std::wstring phonePairCode;
    std::wstring phoneReceiveDir;
    std::wstring phoneSendText;

    // Windows Selection Color (dedicated Selection section)
    std::wstring selectionColor = L"0 120 215";
};

class NexusUI {
public:
    enum class HeaderAction { None, About, Devs, Memory, Exit, Close };
    enum class ActionId {
        None = 0,
        Save,
        Reset,
        Minimize,
        Exit,
        ToggleAutoStartNow,
        PickSelectionColor,
        ApplySelectionColor,
        RollbackSelectionColor,
        ResetSelectionColor,
        PreviewSwitchSound,
        BrowseSwitchSound,
        AddCursorFolder,
        AddCursorArchive,
        ApplyCursorPackItem,
        DeleteCursorPackItem,
        RollbackCursorPack,
        OpenConfigFolder,
        SyncThemeNow,
        TrimMemory,
        ApplyTaskbarNow,
        ApplySwitcherTimingNow,
        ApplyFontModeNow,
        OpenTaskbarWidgetEditor,
        OpenCursorsPage,
        OpenSelectionPage,
        ApplyTaskbarWidgetNow,
        ToggleTaskbarAutoHideNow,
        ToggleTaskbarAlignNow,
        ApplyFestiveNow,
        ApplyIslandNow,
        SearchWeatherCityNow,
        RefreshWeatherNow,
        AddFolderWidgetFile,
        OrganizeDesktopFolders,
        RestoreDesktopFolders,
        TriggerSnowplowNow,
        ClearSnowNow,
        ResetNyWidgetPos,
        PlayNyMusic,
        StopNyMusic,
        ApplyNyCombo,
        RestartExplorer,
        ApplyStretchNow,
        ToggleNvidiaStretchRes,
        PairPhoneNow,
        UnpairPhoneNow,
        ApplyPhoneNow,
        ApplyPhoneFileSettingsNow,
        BrowsePhoneReceiveDirNow,
        OpenPhoneReceiveDirNow,
        SendClipboardTextToPhoneNow,
        SendCustomTextToPhoneNow,
        CopyPhoneReceivedTextNow,
        SendFileToPhoneNow,
        AcceptPhoneFileNow,
        RejectPhoneFileNow,
        OpenLastReceivedFileNow,
        ToggleIslandVisibilityNow,
        ToggleIslandLineNow,
        OpenNotifStatsPage,
        ClearNotifStatsNow
    };

    NexusUI() = default;
    ~NexusUI();

    NexusUI(const NexusUI&) = delete;
    NexusUI& operator=(const NexusUI&) = delete;

    bool Initialize(HWND hwnd);
    void DiscardDeviceResources();
    void Shutdown();
    void Resize(UINT width, UINT height);

    void SetSettings(const NexusSettingsData& data);
    const NexusSettingsData& Settings() const noexcept { return data_; }
    NexusSettingsData& MutableSettings() noexcept { return data_; }

    void SetTheme(int themeId);
    int ThemeId() const noexcept { return data_.themeId; }
    const NexusTheme::ThemeColors& Theme() const noexcept { return theme_; }

    AppPage CurrentPage() const noexcept { return currentPage_; }
    void SetPage(AppPage page);

    // 0 = Внешний вид, 1 = Поведение, 2 = Панель задач, 3 = Курсоры, 4 = Выделение, 5 = Система.
    void SetActiveTab(int tab);
    int ActiveTab() const noexcept { return activeTab_; }

    void SetCursorPacks(std::vector<CursorPackEntry> packs);
    int SelectedCursorPackIndex() const noexcept { return selectedPackIndex_; }
    const std::vector<CursorPackEntry>& CursorPacks() const noexcept { return cursorPacks_; }

    void SetMemoryStats(double workingMB, double peakMB, double privateMB,
                        unsigned long pid, bool watchdogOn);

    void SetStatusText(const std::wstring& text, bool dirty);
    void SetNyMusicPlaying(bool playing) noexcept { nyMusicPlaying_ = playing; }
    void SetTaskbarWidgetSummary(const std::wstring& summary);
    void SetWeatherSearchInfo(const std::wstring& info);
    void SetPhoneBridgeInfo(const std::wstring& status, bool connected);
    void SetPhoneTransferInfo(const PhoneTransferUiInfo& info);
    void SetIslandRuntimeState(bool manuallyHidden, bool lineCollapsed);
    void SetNotifStatsInfo(const NotifStatsUiInfo& stats);
    void SetActionCallback(std::function<void(ActionId)> cb) { actionCallback_ = std::move(cb); }

    static int AnimationStyleCount();
    static const wchar_t* AnimationStyleKeyAt(int index);
    static const wchar_t* AnimationStyleNameAt(int index);
    static int AnimationStyleIndexFromKey(const std::wstring& key);

    int AnimationStyleIndex() const noexcept { return data_.animationStyle; }
    const wchar_t* AnimationStyleKey() const { return AnimationStyleKeyAt(data_.animationStyle); }
    const wchar_t* AnimationStyleName() const { return AnimationStyleNameAt(data_.animationStyle); }
    void SetAnimationStyleIndex(int index);

    bool TickAnimations(float dt);
    bool IsAnimating() const noexcept { return animating_; }

    void OnPaint();
    void OnMouseClick(int x, int y);
    void OnMouseMove(int x, int y);
    void OnMouseUp(int x, int y);
    void OnMouseWheel(int delta);
    bool IsDraggingSlider() const noexcept { return draggingSlider_ != 0; }
    int DraggingSliderKind() const noexcept { return draggingSlider_; }
    bool OnChar(wchar_t ch);
    bool OnKeyDown(WPARAM vk);
    void ClearFocus();
    void ReleaseGpuResources() { ReleaseRenderTarget(); }
    HRESULT LastEndDrawHr() const { return lastEndDrawHr_; }

    HeaderAction HitTestHeader(int x, int y) const;
    bool IsPointOverClickable(int x, int y) const;
    bool IsPointOverInput(int x, int y) const;
    bool HasFocusedInput() const noexcept { return focusedInput_ >= 0; }

public:
    HWND Hwnd() const { return hwnd_; }

private:
    bool EnsureFactories();
    bool EnsureRenderTarget();
    void EnsureGlowBrushes();
    void ReleaseGlowBrushes();
    void ReleaseRenderTarget();
    bool EnsureTextFormats();
    void ReleaseTextFormats();

    void Repaint();
    void MarkDirty();
    void SyncToggleTargetsImmediate();
    float MaxScrollForCursors() const;
    float MaxScrollForAbout() const;
    float MaxScrollForFestive() const;
    float MaxScrollForNotifStats() const;
    void ClampScroll();

    std::wstring* FocusedStringPtr();
    const std::wstring* FocusedStringPtr() const;
    int HitZoneId(float x, float y) const;

    void FillRound(const D2D1_RECT_F& rect, float radius, const D2D1_COLOR_F& color);
    void StrokeRound(const D2D1_RECT_F& rect, float radius, const D2D1_COLOR_F& color,
                     float width = 1.0f, ID2D1StrokeStyle* style = nullptr);
    void DrawGlassCard(const D2D1_RECT_F& rect, float radius, bool hovered, bool active = false);
    void DrawLabel(const wchar_t* text, const D2D1_RECT_F& rect, IDWriteTextFormat* format,
                   const D2D1_COLOR_F& color,
                   DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_CENTER);

    void DrawToggleControl(const D2D1_RECT_F& rect, bool on, float anim01);
    void DrawToggleRow(const D2D1_RECT_F& card, const wchar_t* title,
                       const wchar_t* description, bool on, float anim01, bool hovered);
    void DrawPillRow(const D2D1_RECT_F& card, const wchar_t* title,
                     const wchar_t* description, const std::wstring& pillText,
                     bool hovered);
    void DrawSoundRow(const D2D1_RECT_F& card, const wchar_t* title,
                      const wchar_t* description, const std::wstring& soundLabel,
                      bool hovered);
    void DrawVolumeSliderRow(const D2D1_RECT_F& card, const wchar_t* title,
                             const wchar_t* description, int volumePct, bool hovered);
    void DrawInputRow(const D2D1_RECT_F& card, const wchar_t* title,
                      const wchar_t* placeholder, const std::wstring& value,
                      bool focused);
    void DrawActionRow(const D2D1_RECT_F& card, const wchar_t* title,
                       const wchar_t* description, const wchar_t* buttonText,
                       bool hovered, bool accent = false);

    void DrawBackgroundGlows();
    void DrawTabContent();
    void DrawIslandPreviewCard(const D2D1_RECT_F& card);
    void DrawCityGateOverlay();
    void DrawAppearanceTab();
    void DrawBehaviorTab();
    void DrawTaskbarTab();
    void DrawIslandTab();
    void DrawWidgetsTab();
    void DrawCursorsTab();
    void DrawSelectionTab();
    void DrawFestiveTab();
    void DrawSystemTab();
    void DrawTaskbarEditorUI();
    void DrawNotifStatsUI();
    void DrawDevsUI();
    void DrawMemoryUI();
    void DrawAboutUI();
    void DrawAnimationStyleBlock();
    void DrawAnimationStyleDropdown();
    void DrawRangeSliderRow(const D2D1_RECT_F& card, const wchar_t* title,
                            const wchar_t* description, int value, int minVal, int maxVal,
                            const wchar_t* suffix, bool hovered);
    void DrawAccordionShell(const D2D1_RECT_F& headerRc, const wchar_t* title,
                            const wchar_t* subtitle, float open01, bool hovered,
                            float bodyH);
    void DrawSubToggleRow(const D2D1_RECT_F& row, const wchar_t* title,
                          const wchar_t* subtitle, bool on, float anim01, bool hovered,
                          bool topHairline = true, float extraRightPad = 0.0f);
    void DrawSubPillRow(const D2D1_RECT_F& row, const wchar_t* title,
                        const wchar_t* subtitle, const std::wstring& pill, bool hovered,
                        bool topHairline = true, float extraRightPad = 0.0f);
    void DrawSubSliderRow(const D2D1_RECT_F& row, const wchar_t* title,
                          const wchar_t* subtitle, int value, int minVal, int maxVal,
                          const wchar_t* suffix, bool hovered, bool topHairline = true);
    float AccordionHeight(int accIdx) const;
    float MaxScrollForTab(int tab) const;
    void DrawScrollbar(float viewTop, float viewBottom, float maxScroll, float scrollPos);
    float MeasureTextWidth(const std::wstring& text, IDWriteTextFormat* format) const;

    HWND hwnd_ = nullptr;
    ID2D1Factory* d2dFactory_ = nullptr;
    ID2D1HwndRenderTarget* renderTarget_ = nullptr;
    bool renderTargetGlass_ = false;
    bool recreateRetryPending_ = false;
    HRESULT lastEndDrawHr_ = S_OK;
    ID2D1SolidColorBrush* brush_ = nullptr;
    ID2D1RadialGradientBrush* glowBrushA_ = nullptr;
    ID2D1RadialGradientBrush* glowBrushB_ = nullptr;
    int glowBrushTheme_ = -1;
    ID2D1StrokeStyle* dashStroke_ = nullptr;
    IDWriteFactory* dwriteFactory_ = nullptr;

    IDWriteTextFormat* logoFormat_ = nullptr;
    IDWriteTextFormat* titleFormat_ = nullptr;
    IDWriteTextFormat* subtitleFormat_ = nullptr;
    IDWriteTextFormat* pillFormat_ = nullptr;
    IDWriteTextFormat* tabFormat_ = nullptr;
    IDWriteTextFormat* buttonFormat_ = nullptr;
    IDWriteTextFormat* wrapFormat_ = nullptr;

    NexusSettingsData data_{};
    NexusTheme::ThemeColors theme_ = NexusTheme::GetTheme(1);
    std::function<void(ActionId)> actionCallback_;
    std::vector<CursorPackEntry> cursorPacks_;

    AppPage currentPage_ = AppPage::Settings;
    int activeTab_ = 0; // 0 Alt+Tab & Вид, 1 Панель задач, 2 Остров, 3 Виджеты, 4 Зима, 5 Система
    float scrollMain_ = 0.0f;
    float scrollMainTarget_ = 0.0f;
    float scrollCursors_ = 0.0f;
    float scrollCursorsTarget_ = 0.0f;
    float scrollAbout_ = 0.0f;
    float scrollAboutTarget_ = 0.0f;
    float scrollFestive_ = 0.0f;
    float scrollFestiveTarget_ = 0.0f;
    float scrollNotifStats_ = 0.0f;
    float scrollNotifStatsTarget_ = 0.0f;
    float hoverX_ = -1.0f;
    float hoverY_ = -1.0f;
    float clientW_ = 980.0f;
    float clientH_ = 820.0f;
    IDWriteRenderingParams* sharpTextParams_ = nullptr;
    float ToCanvasX(int px) const noexcept { return (clientW_ > 1.0f) ? (static_cast<float>(px) * 980.0f / clientW_) : static_cast<float>(px); }
    float ToCanvasY(int py) const noexcept { return (clientH_ > 1.0f) ? (static_cast<float>(py) * 820.0f / clientH_) : static_cast<float>(py); }
    int lastHoverZone_ = -1;

    // Liquid-drop tab indicator springs (asymmetric stiffness for fluid drop stretch)
    float tabDropL_ = 26.0f;
    float tabDropVelL_ = 0.0f;
    float tabDropR_ = 160.0f;
    float tabDropVelR_ = 0.0f;
    bool tabDropInit_ = false;

    // Windows 11-style smooth expandable accordions (up to 16 sections across tabs)
    std::array<bool, 16> accOpen_{};
    std::array<float, 16> accAnim_{};

    std::array<float, 66> toggleAnim_{};
    bool animating_ = false;
    bool nyMusicPlaying_ = false;
    bool islandManuallyHidden_ = false;
    bool islandLineCollapsed_ = false;
    int notifFilterMode_ = 0;
    NotifStatsUiInfo notifStats_{};

    bool styleDropdownOpen_ = false;
    int styleDropdownHover_ = -1;
    int selectedPackIndex_ = -1;
    int focusedInput_ = -1; // 0=blacklist, 1=pinned, 2=weatherCity, 3=phonePairCode
    bool inputAllSelected_ = false;
    int draggingSlider_ = 0; // 0=none, 1=soundVol, 2=taskbarOpacity, 3=snowSpeed, 4=nyOpacity, 5=snowFps, 6=islandBlur, 7=islandOpacity, 8=islandFontScale
    int activeSliderAcc_ = -1;

    double memWorkingMB_ = 0.0;
    double memPeakMB_ = 0.0;
    double memPrivateMB_ = 0.0;
    unsigned long memPid_ = 0;
    bool memWatchdogOn_ = true;

    std::wstring statusText_;
    std::wstring taskbarWidgetSummary_;
    std::wstring weatherSearchInfo_;
    std::wstring phoneBridgeStatus_ = L"Не подключён (введите код с телефона)";
    bool phoneBridgeConnected_ = false;
    PhoneTransferUiInfo phoneTransfer_;
    bool dirty_ = false;
};
