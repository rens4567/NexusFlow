#pragma once
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct DynamicIslandConfig {
    bool enabled = true;
    int showMode = 0;        // 0=Smart (hide when idle), 1=Always (clock/weather pill), 2=Visible on streams
    int glassMode = 0;       // 0=Follow widgets, 1=Liquid Glass (shader), 2=Frosted Acrylic
    int themeMode = 0;       // 0=Auto, 1=Dark, 2=Light
    int blurRadius = 5;      // 0..10
    int opacity = 94;        // 25..100
    int fontScalePct = 100;  // 80..140
    int skin = 0;            // 0=Liquid Glass, 1=Nothing Matte, 2=Neon OLED, 3=Minimal Matte
    int accent = 0;          // 0=Auto, 1=Nothing Red, 2=Cyan, 3=Emerald, 4=Gold, 5=White
    bool followAppTheme = true; // Auto-adapt Dynamic Island to selected NexusFlow theme
    bool hotkeyEnabled = true; // Ctrl+Alt+I / Ctrl+Alt+L
    bool showInGames = false;  // Keep full Dynamic Island visible over fullscreen games
    bool autoLineInBrowser = true; // Auto-collapse to line in browsers & pop out on notifications

    // Event categories
    bool showMusic = true;
    bool showVolume = true;
    bool showClipboard = true;
    bool showLayout = true;
    bool showCapsLock = true;
    bool showAudioSwitch = true;
    bool showNotifications = true;
    bool showCalls = true;
    bool showWeather = true;

    // Living & interactive modules
    bool showPet = true;
    int  petSkin = 0;        // 0=Cat (Classic), 1=Bear (Russian), 2=Quant-Bot (Creative)
    bool showDownloads = true;
    bool showGameStats = true;
    bool showQuickTools = true;
};

struct IslandNotifEntry {
    std::wstring timeStr;
    std::wstring dateStr;
    std::wstring origin;   // L"Телефон" or L"ПК"
    std::wstring app;
    std::wstring sender;
    std::wstring body;
    uint32_t color = 0x38BDF8;
};

struct IslandNotifSourceStat {
    std::wstring app;
    std::wstring origin;
    int count = 0;
    uint32_t color = 0x38BDF8;
};

struct IslandNotifStatsSnapshot {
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
    std::vector<IslandNotifSourceStat> sources;
    std::vector<IslandNotifEntry> recent;
};

void StartDynamicIsland(HINSTANCE instance, HWND controlHwnd);
void StopDynamicIsland();
void ApplyDynamicIslandConfig(const DynamicIslandConfig& cfg);
DynamicIslandConfig GetDynamicIslandConfigSnapshot();
DynamicIslandConfig LoadDynamicIslandConfigFromApp();
void SaveDynamicIslandConfigToApp(const DynamicIslandConfig& cfg);
void NotifyIslandVolume(float volume01, const std::wstring& appName);
void NotifyIslandPhoneNotification(const std::wstring& app, const std::wstring& title, const std::wstring& body, const std::wstring& replyId = L"", const std::wstring& link = L"", const std::wstring& copyText = L"");
void NotifyIslandSettingChange(const std::wstring& label, const std::wstring& valueText, bool isSaved = false);
void ToggleDynamicIslandVisibility();
void SetDynamicIslandManuallyHidden(bool hidden);
bool IsDynamicIslandManuallyHidden();
bool IsDynamicIslandLineCollapsed();
void ToggleDynamicIslandLineMode();
IslandNotifStatsSnapshot GetIslandNotifStats();
void ClearIslandNotifStats();
