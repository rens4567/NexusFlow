#include "settings_ui.h"
#include "app_support.h"
#include "battery_hub.h"
#include "dynamic_island.h"
#include "festive_fx.h"
#include "liquid_glass.h"
#include "NexusUI.h"
#include "phone_bridge.h"
#include "resource.h"
#include "taskbar_volume.h"
#include "taskbar_widget.h"
#include "weather_service.h"

#include <windowsx.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <psapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

#pragma comment(lib, "comdlg32.lib")

extern std::atomic<int> g_theme; // 1=Windows, 2=AMOLED, 3=Glass, 4=Midnight, 5=Aurora, 6=iOS 26
extern std::atomic<int> g_switchSoundVolume;
extern std::atomic<bool> g_openAboutOnStart;
extern HWND g_overlayWnd;

namespace {

constexpr wchar_t kSettingsClass[] = L"NexusFlowSettingsWindow";
constexpr wchar_t kControlClassName[] = L"NexusFlowControl";
constexpr UINT_PTR kAnimTimerId = 1;
constexpr UINT_PTR kCaretTimerId = 2;
constexpr int kAnimTimerMs = 8;
constexpr int kCaretTimerMs = 450;

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

struct SettingsWindowState {
    HINSTANCE instance = nullptr;
    HWND hwnd = nullptr;
    HWND owner = nullptr;
    int lastTheme = 1;
    bool animTimerOn = false;
    ULONGLONG lastTickMs = 0;
    NexusUI ui;
    NexusSettingsData lastNotifiedData{};
    bool hasLastNotified = false;
};

SettingsWindowState g_state;

std::wstring BoolLbl(bool v) { return v ? L"Вкл" : L"Выкл"; }

bool DescribeChangedSetting(const NexusSettingsData& a, const NexusSettingsData& b,
                            std::wstring& outLabel, std::wstring& outVal) {
    if (a.themeId != b.themeId) { outLabel = L"Тема интерфейса"; outVal = NexusTheme::GetTheme(b.themeId).name; return true; }
    if (a.uiFontMode != b.uiFontMode) { outLabel = L"Шрифт интерфейса"; outVal = NexusTheme::FontModeLabel(b.uiFontMode); return true; }
    if (a.animationStyle != b.animationStyle) { outLabel = L"Стиль Alt+Tab"; outVal = NexusUI::AnimationStyleNameAt(b.animationStyle); return true; }
    if (a.frameFx != b.frameFx) { outLabel = L"3D-эффекты рамки"; outVal = BoolLbl(b.frameFx); return true; }
    if (a.syncWindowsTheme != b.syncWindowsTheme) { outLabel = L"Синхронизация темы Win"; outVal = BoolLbl(b.syncWindowsTheme); return true; }
    if (a.shadows != b.shadows) { outLabel = L"Тени карточек"; outVal = BoolLbl(b.shadows); return true; }
    if (a.backgroundMode != b.backgroundMode) { outLabel = L"Фон Alt+Tab"; outVal = b.backgroundMode; return true; }
    if (a.altTabAccentColor != b.altTabAccentColor) { outLabel = L"Акцент Alt+Tab"; outVal = (b.altTabAccentColor == L"theme") ? L"По теме" : b.altTabAccentColor; return true; }
    if (a.groupWindows != b.groupWindows) { outLabel = L"Группировка окон"; outVal = BoolLbl(b.groupWindows); return true; }
    if (a.wheelVolume != b.wheelVolume) { outLabel = L"Громкость колесом"; outVal = BoolLbl(b.wheelVolume); return true; }
    if (a.closeButton != b.closeButton) { outLabel = L"Крестик в Alt+Tab"; outVal = BoolLbl(b.closeButton); return true; }
    if (a.switchSoundEnabled != b.switchSoundEnabled) { outLabel = L"Звук Alt+Tab"; outVal = BoolLbl(b.switchSoundEnabled); return true; }
    if (a.switchSound != b.switchSound) { outLabel = L"Мелодия Alt+Tab"; outVal = b.switchSound; return true; }
    if (a.switchSoundVolume != b.switchSoundVolume) { outLabel = L"Громкость звука"; outVal = std::to_wstring(b.switchSoundVolume) + L"%"; return true; }
    if (a.showDelayMs != b.showDelayMs) { outLabel = L"Задержка Alt+Tab"; outVal = std::to_wstring(b.showDelayMs) + L" мс"; return true; }

    if (a.taskbarStyle != b.taskbarStyle) { outLabel = L"Стиль панели задач"; outVal = b.taskbarStyle; return true; }
    if (a.taskbarOpacity != b.taskbarOpacity) { outLabel = L"Прозрачность панели"; outVal = std::to_wstring(b.taskbarOpacity) + L"%"; return true; }
    if (a.osdTheme != b.osdTheme) { outLabel = L"Тема OSD громкости"; outVal = (b.osdTheme == 1) ? L"Светлая" : (b.osdTheme == 2 ? L"Тёмная" : L"Авто"); return true; }
    if (a.taskbarDynamic != b.taskbarDynamic) { outLabel = L"Фон при развёрнутых"; outVal = BoolLbl(b.taskbarDynamic); return true; }
    if (a.taskbarFollowTheme != b.taskbarFollowTheme) { outLabel = L"Панель под тему"; outVal = BoolLbl(b.taskbarFollowTheme); return true; }
    if (a.taskbarAutoHide != b.taskbarAutoHide) { outLabel = L"Автоскрытие панели"; outVal = BoolLbl(b.taskbarAutoHide); return true; }
    if (a.taskbarAlignCenter != b.taskbarAlignCenter) { outLabel = L"Иконки панели"; outVal = b.taskbarAlignCenter ? L"По центру" : L"Слева"; return true; }
    if (a.taskbarWidgetEnabled != b.taskbarWidgetEnabled) { outLabel = L"Виджет панели задач"; outVal = BoolLbl(b.taskbarWidgetEnabled); return true; }
    if (a.taskbarWidgetSpecsMode != b.taskbarWidgetSpecsMode) { outLabel = L"Режим виджета панели"; outVal = b.taskbarWidgetSpecsMode ? L"Спеки ПК" : L"Батареи"; return true; }
    if (a.taskbarBatteryNotify != b.taskbarBatteryNotify) { outLabel = L"Уведомл. о заряде"; outVal = BoolLbl(b.taskbarBatteryNotify); return true; }
    if (a.taskbarWidgetAccent != b.taskbarWidgetAccent) { outLabel = L"Акцент виджета панели"; outVal = std::to_wstring(b.taskbarWidgetAccent); return true; }
    if (a.taskbarSpecPreset != b.taskbarSpecPreset) { outLabel = L"Пресет спеков"; outVal = b.taskbarSpecPreset; return true; }
    if (a.taskbarShowCpuPct != b.taskbarShowCpuPct || a.taskbarShowCpuTemp != b.taskbarShowCpuTemp ||
        a.taskbarShowGpuPct != b.taskbarShowGpuPct || a.taskbarShowGpuTemp != b.taskbarShowGpuTemp ||
        a.taskbarShowRam != b.taskbarShowRam || a.taskbarShowMaxTemp != b.taskbarShowMaxTemp ||
        a.taskbarShowBatteriesInSpecs != b.taskbarShowBatteriesInSpecs ||
        a.taskbarRamFormat != b.taskbarRamFormat || a.taskbarSpecsRate != b.taskbarSpecsRate) {
        outLabel = L"Датчики виджета панели"; outVal = L"Обновлено"; return true;
    }

    if (a.islandEnabled != b.islandEnabled) { outLabel = L"Динамический остров"; outVal = BoolLbl(b.islandEnabled); return true; }
    if (a.islandShowMode != b.islandShowMode) { outLabel = L"Показ Острова"; outVal = (b.islandShowMode == 1) ? L"Всегда" : (b.islandShowMode == 2 ? L"Стримы" : L"Умный"); return true; }
    if (a.islandGlassMode != b.islandGlassMode) { outLabel = L"Стекло Острова"; outVal = (b.islandGlassMode == 1) ? L"Liquid" : (b.islandGlassMode == 2 ? L"Acrylic" : L"Авто"); return true; }
    if (a.islandThemeMode != b.islandThemeMode) { outLabel = L"Тема Острова"; outVal = (b.islandThemeMode == 1) ? L"Тёмная" : (b.islandThemeMode == 2 ? L"Светлая" : L"Авто"); return true; }
    if (a.islandSkin != b.islandSkin) { outLabel = L"Скин Острова"; outVal = (b.islandSkin == 1) ? L"Nothing" : (b.islandSkin == 2 ? L"OLED" : (b.islandSkin == 3 ? L"Минимал" : L"Liquid Glass")); return true; }
    if (a.islandAccent != b.islandAccent) { outLabel = L"Акцент Острова"; outVal = std::to_wstring(b.islandAccent); return true; }
    if (a.islandFollowTheme != b.islandFollowTheme) { outLabel = L"Остров под тему"; outVal = BoolLbl(b.islandFollowTheme); return true; }
    if (a.islandBlur != b.islandBlur) { outLabel = L"Размытие Острова"; outVal = std::to_wstring(b.islandBlur); return true; }
    if (a.islandOpacity != b.islandOpacity) { outLabel = L"Прозрачность Острова"; outVal = std::to_wstring(b.islandOpacity) + L"%"; return true; }
    if (a.islandFontScale != b.islandFontScale) { outLabel = L"Масштаб текста Острова"; outVal = std::to_wstring(b.islandFontScale) + L"%"; return true; }
    if (a.islandHotkey != b.islandHotkey) { outLabel = L"Клавиши Острова"; outVal = BoolLbl(b.islandHotkey); return true; }
    if (a.islandInGames != b.islandInGames) { outLabel = L"Остров поверх игр"; outVal = BoolLbl(b.islandInGames); return true; }
    if (a.islandBrowserLine != b.islandBrowserLine) { outLabel = L"В линию в браузере"; outVal = BoolLbl(b.islandBrowserLine); return true; }
    if (a.islandMusic != b.islandMusic) { outLabel = L"Музыка на Острове"; outVal = BoolLbl(b.islandMusic); return true; }
    if (a.islandVolume != b.islandVolume) { outLabel = L"Тост громкости"; outVal = BoolLbl(b.islandVolume); return true; }
    if (a.islandClipboard != b.islandClipboard) { outLabel = L"Тост буфера обмена"; outVal = BoolLbl(b.islandClipboard); return true; }
    if (a.islandLayout != b.islandLayout) { outLabel = L"Индикатор раскладки"; outVal = BoolLbl(b.islandLayout); return true; }
    if (a.islandCaps != b.islandCaps) { outLabel = L"Индикатор Caps Lock"; outVal = BoolLbl(b.islandCaps); return true; }
    if (a.islandAudio != b.islandAudio) { outLabel = L"Тост аудиоустройств"; outVal = BoolLbl(b.islandAudio); return true; }
    if (a.islandNotify != b.islandNotify) { outLabel = L"Уведомления Острова"; outVal = BoolLbl(b.islandNotify); return true; }
    if (a.islandCalls != b.islandCalls) { outLabel = L"Звонки Discord на Острове"; outVal = BoolLbl(b.islandCalls); return true; }
    if (a.islandWeather != b.islandWeather) { outLabel = L"Погода на Острове"; outVal = BoolLbl(b.islandWeather); return true; }
    if (a.islandPetEnabled != b.islandPetEnabled) { outLabel = L"Питомец на Острове"; outVal = BoolLbl(b.islandPetEnabled); return true; }
    if (a.islandPetSkin != b.islandPetSkin) { outLabel = L"Скин питомца"; outVal = (b.islandPetSkin == 1) ? L"Мишка" : (b.islandPetSkin == 2 ? L"Квант-Бот" : L"Кот"); return true; }
    if (a.islandDownloads != b.islandDownloads) { outLabel = L"Загрузки на Острове"; outVal = BoolLbl(b.islandDownloads); return true; }
    if (a.islandGameStats != b.islandGameStats) { outLabel = L"Датчики игр (GPU/Пинг)"; outVal = BoolLbl(b.islandGameStats); return true; }
    if (a.islandTools != b.islandTools) { outLabel = L"Инструменты и заметки"; outVal = BoolLbl(b.islandTools); return true; }

    if (a.pcWidgetEnabled != b.pcWidgetEnabled) { outLabel = L"Виджет ПК"; outVal = BoolLbl(b.pcWidgetEnabled); return true; }
    if (a.batWidgetEnabled != b.batWidgetEnabled) { outLabel = L"Виджет батарей"; outVal = BoolLbl(b.batWidgetEnabled); return true; }
    if (a.mediaWidgetEnabled != b.mediaWidgetEnabled) { outLabel = L"Виджет медиаплеера"; outVal = BoolLbl(b.mediaWidgetEnabled); return true; }
    if (a.clipWidgetEnabled != b.clipWidgetEnabled) { outLabel = L"Виджет буфера"; outVal = BoolLbl(b.clipWidgetEnabled); return true; }
    if (a.clipWidgetMask != b.clipWidgetMask) { outLabel = L"Маска буфера обмена"; outVal = BoolLbl(b.clipWidgetMask); return true; }
    if (a.netWidgetEnabled != b.netWidgetEnabled) { outLabel = L"Виджет графика сети"; outVal = BoolLbl(b.netWidgetEnabled); return true; }
    if (a.weatherWidgetEnabled != b.weatherWidgetEnabled) { outLabel = L"Виджет погоды"; outVal = BoolLbl(b.weatherWidgetEnabled); return true; }
    if (a.sysWidgetEnabled != b.sysWidgetEnabled) { outLabel = L"Системный монитор"; outVal = BoolLbl(b.sysWidgetEnabled); return true; }
    if (a.folderWidgetEnabled != b.folderWidgetEnabled) { outLabel = L"Виджет папок"; outVal = BoolLbl(b.folderWidgetEnabled); return true; }
    if (a.quickWidgetEnabled != b.quickWidgetEnabled) { outLabel = L"Быстрые кнопки"; outVal = BoolLbl(b.quickWidgetEnabled); return true; }
    if (a.widgetJellyFx != b.widgetJellyFx) { outLabel = L"Физика «желе»"; outVal = BoolLbl(b.widgetJellyFx); return true; }
    if (a.widgetWinDVisible != b.widgetWinDVisible) { outLabel = L"Сохранять при Win+D"; outVal = BoolLbl(b.widgetWinDVisible); return true; }
    if (a.folderGridIdx != b.folderGridIdx || a.folderShowLabels != b.folderShowLabels || a.folderTakeFromDesktop != b.folderTakeFromDesktop) {
        outLabel = L"Виджет папок"; outVal = L"Обновлено"; return true;
    }

    if (a.festivePreset != b.festivePreset) { outLabel = L"Зимний пресет"; outVal = b.festivePreset; return true; }
    if (a.snowEnabled != b.snowEnabled) { outLabel = L"Снегопад"; outVal = BoolLbl(b.snowEnabled); return true; }
    if (a.snowDesktopOnly != b.snowDesktopOnly) { outLabel = L"Снег только на столе"; outVal = BoolLbl(b.snowDesktopOnly); return true; }
    if (a.windowSnowEnabled != b.windowSnowEnabled) { outLabel = L"Сугробы на окнах"; outVal = BoolLbl(b.windowSnowEnabled); return true; }
    if (a.taskbarSnowEnabled != b.taskbarSnowEnabled) { outLabel = L"Снег на панели"; outVal = BoolLbl(b.taskbarSnowEnabled); return true; }
    if (a.snowplowEnabled != b.snowplowEnabled) { outLabel = L"Снегоуборщик"; outVal = BoolLbl(b.snowplowEnabled); return true; }
    if (a.snowplowSkin != b.snowplowSkin) { outLabel = L"Скин снегоуборщика"; outVal = (b.snowplowSkin == 1) ? L"Cola" : (b.snowplowSkin == 2 ? L"Fortnite" : L"Дефолт"); return true; }
    if (a.snowDensity != b.snowDensity) { outLabel = L"Плотность снега"; outVal = std::to_wstring(b.snowDensity); return true; }
    if (a.snowSpeedPct != b.snowSpeedPct) { outLabel = L"Скорость снега"; outVal = std::to_wstring(b.snowSpeedPct) + L"%"; return true; }
    if (a.snowFps != b.snowFps) { outLabel = L"FPS снега"; outVal = std::to_wstring(b.snowFps); return true; }
    if (a.garlandMode != b.garlandMode) { outLabel = L"Режим гирлянды"; outVal = std::to_wstring(b.garlandMode); return true; }
    if (a.garlandBrightness != b.garlandBrightness) { outLabel = L"Яркость гирлянды"; outVal = std::to_wstring(b.garlandBrightness); return true; }
    if (a.garlandOverApps != b.garlandOverApps) { outLabel = L"Гирлянда поверх окон"; outVal = BoolLbl(b.garlandOverApps); return true; }
    if (a.treeEnabled != b.treeEnabled || a.treeDecorEnabled != b.treeDecorEnabled ||
        a.treeSide != b.treeSide || a.treeScale != b.treeScale) { outLabel = L"Новогодняя ёлка"; outVal = BoolLbl(b.treeEnabled); return true; }
    if (a.snowmanEnabled != b.snowmanEnabled || a.snowmanCount != b.snowmanCount ||
        a.snowmanScale != b.snowmanScale || a.snowmanWalk != b.snowmanWalk) { outLabel = L"Снеговики"; outVal = BoolLbl(b.snowmanEnabled); return true; }
    if (a.nyWidgetEnabled != b.nyWidgetEnabled || a.nyWidgetContent != b.nyWidgetContent ||
        a.nyWidgetStyle != b.nyWidgetStyle || a.nyWidgetOpacity != b.nyWidgetOpacity ||
        a.nyWidgetScale != b.nyWidgetScale || a.nyWidgetAccent != b.nyWidgetAccent ||
        a.nyWidgetLocked != b.nyWidgetLocked) {
        outLabel = L"Зимний виджет"; outVal = BoolLbl(b.nyWidgetEnabled); return true;
    }

    if (a.autoStart != b.autoStart) { outLabel = L"Автозапуск Windows"; outVal = BoolLbl(b.autoStart); return true; }
    if (a.memoryWatchdog != b.memoryWatchdog) { outLabel = L"Контроль памяти"; outVal = BoolLbl(b.memoryWatchdog); return true; }
    if (a.nyGreetingOnStart != b.nyGreetingOnStart) { outLabel = L"Новогоднее приветствие"; outVal = BoolLbl(b.nyGreetingOnStart); return true; }
    if (a.nyMusicOnStart != b.nyMusicOnStart) { outLabel = L"Музыка при запуске"; outVal = BoolLbl(b.nyMusicOnStart); return true; }
    if (a.glassUiBackdrop != b.glassUiBackdrop) { outLabel = L"Стекло окна настроек"; outVal = BoolLbl(b.glassUiBackdrop); return true; }
    if (a.stretchCompMode != b.stretchCompMode) { outLabel = L"Коррекция 1440×1080"; outVal = std::to_wstring(b.stretchCompMode); return true; }
    if (a.phoneBridgeEnabled != b.phoneBridgeEnabled) { outLabel = L"Связь с телефоном"; outVal = BoolLbl(b.phoneBridgeEnabled); return true; }
    if (a.phoneRemotePower != b.phoneRemotePower) { outLabel = L"Питание ПК с телефона"; outVal = BoolLbl(b.phoneRemotePower); return true; }
    if (a.phoneAutoAcceptFiles != b.phoneAutoAcceptFiles) { outLabel = L"Автоприём файлов"; outVal = BoolLbl(b.phoneAutoAcceptFiles); return true; }
    if (a.phoneReceiveDir != b.phoneReceiveDir) { outLabel = L"Папка файлов"; outVal = L"Изменена"; return true; }
    if (a.selectionColor != b.selectionColor) { outLabel = L"Цвет выделения"; outVal = b.selectionColor; return true; }
    if (a.weatherCity != b.weatherCity) { outLabel = L"Город погоды"; outVal = b.weatherCity; return true; }
    return false;
}

void PollSettingsDiffToIsland(SettingsWindowState& st) {
    if (!st.hasLastNotified) {
        st.lastNotifiedData = st.ui.Settings();
        st.hasLastNotified = true;
        return;
    }
    if (st.ui.IsDraggingSlider()) return;
    std::wstring lbl, val;
    const NexusSettingsData& cur = st.ui.Settings();
    if (DescribeChangedSetting(st.lastNotifiedData, cur, lbl, val)) {
        st.lastNotifiedData = cur;
        NotifyIslandSettingChange(lbl, val, false);
    } else {
        st.lastNotifiedData = cur;
    }
}

void SyncPhoneTransferUi(SettingsWindowState& st) {
    auto pst = GetPhoneBridgeStatus();
    st.ui.SetPhoneBridgeInfo(pst.statusText, pst.connected);
    PhoneTransferUiInfo ti;
    ti.autoAcceptFiles = pst.autoAcceptFiles;
    ti.receiveDir = pst.receiveDir;
    ti.lastReceivedText = pst.lastReceivedText;
    ti.lastReceivedFilePath = pst.lastReceivedFilePath;
    ti.lastTransferStatus = pst.lastTransferStatus;
    ti.hasPendingOffer = pst.pendingOffer.active;
    ti.pendingOfferName = pst.pendingOffer.fileName;
    ti.pendingOfferBytes = pst.pendingOffer.totalBytes;
    ti.xferActive = pst.xferProgress.active;
    ti.xferUpload = pst.xferProgress.upload;
    ti.xferName = pst.xferProgress.fileName;
    ti.xferDone = pst.xferProgress.doneBytes;
    ti.xferTotal = pst.xferProgress.totalBytes;
    ti.xferMbps = pst.xferProgress.mbps;
    st.ui.SetPhoneTransferInfo(ti);
    st.ui.SetIslandRuntimeState(IsDynamicIslandManuallyHidden(), IsDynamicIslandLineCollapsed());

    IslandNotifStatsSnapshot ns = GetIslandNotifStats();
    NotifStatsUiInfo nui;
    nui.dateStr = std::move(ns.dateStr);
    nui.totalToday = ns.totalToday;
    nui.phoneToday = ns.phoneToday;
    nui.pcToday = ns.pcToday;
    nui.topApp = std::move(ns.topApp);
    nui.topAppCount = ns.topAppCount;
    nui.topSender = std::move(ns.topSender);
    nui.topSenderCount = ns.topSenderCount;
    nui.peakHour = ns.peakHour;
    nui.peakHourCount = ns.peakHourCount;
    nui.hourlyCounts = ns.hourlyCounts;
    for (auto& s : ns.sources) {
        nui.sources.push_back({std::move(s.app), std::move(s.origin), s.count, s.color});
    }
    for (auto& r : ns.recent) {
        nui.recent.push_back({std::move(r.timeStr), std::move(r.dateStr), std::move(r.origin),
                              std::move(r.app), std::move(r.sender), std::move(r.body), r.color});
    }
    st.ui.SetNotifStatsInfo(nui);
}

bool CopyWstringToClipboardUi(HWND owner, const std::wstring& txt) {
    if (txt.empty()) return false;
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    size_t bytes = (txt.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* p = GlobalLock(hg);
        if (p) {
            memcpy(p, txt.data(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
    return true;
}

void EnsureAnimTimer(SettingsWindowState& st) {
    if (!st.hwnd || st.animTimerOn) return;
    st.lastTickMs = GetTickCount64();
    timeBeginPeriod(1);
    SetTimer(st.hwnd, kAnimTimerId, kAnimTimerMs, nullptr);
    st.animTimerOn = true;
}

void StopAnimTimer(SettingsWindowState& st) {
    if (!st.animTimerOn) return;
    if (st.hwnd) KillTimer(st.hwnd, kAnimTimerId);
    timeEndPeriod(1);
    st.animTimerOn = false;
}

void ApplySmoothWindowCorners(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    if (IsWindows11OrGreaterOS()) {
        // Hardware DWM rounded corners (never call SetWindowRgn on Win11: avoids GDI software blit & scroll lag!)
        DWM_WINDOW_CORNER_PREFERENCE pref = static_cast<DWM_WINDOW_CORNER_PREFERENCE>(DWMWCP_ROUND);
        DwmSetWindowAttribute(hwnd, static_cast<DWMWINDOWATTRIBUTE>(DWMWA_WINDOW_CORNER_PREFERENCE), &pref, sizeof(pref));
        return;
    }
    RECT rc{};
    GetClientRect(hwnd, &rc);
    if (rc.right > 0 && rc.bottom > 0) {
        HRGN rgn = CreateRoundRectRgn(0, 0, rc.right + 1, rc.bottom + 1, 52, 52);
        if (rgn && !SetWindowRgn(hwnd, rgn, TRUE)) DeleteObject(rgn);
    }
}

std::wstring ToLower(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(towlower(ch));
    return s;
}

std::wstring ReadString(const wchar_t* key) {
    return std::wstring(AppStringSetting::make(key).get());
}

int ReadInt(const wchar_t* key) {
    return AppGetIntSetting(key);
}

void WriteSetting(const wchar_t* key, const std::wstring& value) {
    AppSetStringSetting(key, value);
}

TaskbarWidgetItemsConfig BuildItemsCfgFromData(const NexusSettingsData& d) {
    TaskbarWidgetItemsConfig c;
    c.preset = d.taskbarSpecPreset;
    c.showCpuPct = d.taskbarShowCpuPct;
    c.showCpuTemp = d.taskbarShowCpuTemp;
    c.showGpuPct = d.taskbarShowGpuPct;
    c.showGpuTemp = d.taskbarShowGpuTemp;
    c.showRam = d.taskbarShowRam;
    c.showMaxTemp = d.taskbarShowMaxTemp;
    c.showBatteriesInSpecs = d.taskbarShowBatteriesInSpecs;
    c.ramFormat = (d.taskbarRamFormat == L"used_total") ? 1 : (d.taskbarRamFormat == L"pct" ? 2 : 0);
    c.pollRateMode = std::clamp(d.taskbarSpecsRate, 0, 2);
    return c;
}

FestiveConfig BuildFestiveCfgFromData(const NexusSettingsData& d, const FestiveConfig& prev) {
    FestiveConfig c = prev;
    c.preset = d.festivePreset;
    c.snowEnabled = d.snowEnabled;
    c.snowDesktopOnly = d.snowDesktopOnly;
    c.windowSnowEnabled = d.windowSnowEnabled;
    c.taskbarSnowEnabled = d.taskbarSnowEnabled;
    c.snowplowEnabled = d.snowplowEnabled;
    c.snowplowSkin = std::clamp(d.snowplowSkin, 0, 2);
    c.snowDensity = std::clamp(d.snowDensity, 0, 2);
    c.snowSpeedPct = std::clamp(d.snowSpeedPct, 15, 200);
    c.snowFps = std::clamp(d.snowFps, 10, 120);
    c.garlandMode = std::clamp(d.garlandMode, 0, 6);
    c.garlandBrightness = std::clamp(d.garlandBrightness, 0, 2);
    c.garlandOverApps = d.garlandOverApps;
    c.treeEnabled = d.treeEnabled;
    c.treeDecorEnabled = d.treeDecorEnabled;
    c.treeSide = std::clamp(d.treeSide, 0, 1);
    c.treeScale = std::clamp(d.treeScale, 0, 2);
    c.snowmanEnabled = d.snowmanEnabled;
    c.snowmanCount = std::clamp(d.snowmanCount, 1, 3);
    c.snowmanScale = std::clamp(d.snowmanScale, 0, 2);
    c.snowmanWalk = d.snowmanWalk;
    c.nyWidgetEnabled = d.nyWidgetEnabled;
    c.nyWidgetContent = std::clamp(d.nyWidgetContent, 0, 3);
    c.nyWidgetStyle = std::clamp(d.nyWidgetStyle, 0, 3);
    c.nyWidgetOpacity = std::clamp(d.nyWidgetOpacity, 0, 100);
    c.nyWidgetScale = std::clamp(d.nyWidgetScale, 0, 2);
    c.nyWidgetAccent = std::clamp(d.nyWidgetAccent, 0, 7);
    c.nyWidgetLocked = d.nyWidgetLocked;
    c.pcWidgetEnabled = d.pcWidgetEnabled;
    c.batWidgetEnabled = d.batWidgetEnabled;
    c.mediaWidgetEnabled = d.mediaWidgetEnabled;
    c.widgetJellyFx = d.widgetJellyFx;
    c.widgetWinDVisible = d.widgetWinDVisible;
    c.clipWidgetEnabled = d.clipWidgetEnabled;
    c.clipWidgetMask = d.clipWidgetMask;
    c.netWidgetEnabled = d.netWidgetEnabled;
    c.weatherWidgetEnabled = d.weatherWidgetEnabled;
    c.weatherCity = d.weatherCity;
    c.weatherLat = d.weatherLat;
    c.weatherLon = d.weatherLon;
    c.sysWidgetEnabled = d.sysWidgetEnabled;
    c.folderWidgetEnabled = d.folderWidgetEnabled;
    c.folderGridIdx = std::clamp(d.folderGridIdx, 0, 6);
    c.folderShowLabels = d.folderShowLabels;
    c.folderTakeFromDesktop = d.folderTakeFromDesktop;
    c.folderItems = d.folderItems;
    c.quickWidgetEnabled = d.quickWidgetEnabled;
    return c;
}

DynamicIslandConfig BuildIslandCfgFromData(const NexusSettingsData& d) {
    DynamicIslandConfig c;
    c.enabled = d.islandEnabled;
    c.showMode = std::clamp(d.islandShowMode, 0, 2);
    c.glassMode = std::clamp(d.islandGlassMode, 0, 2);
    c.themeMode = std::clamp(d.islandThemeMode, 0, 2);
    c.blurRadius = std::clamp(d.islandBlur, 0, 10);
    c.opacity = std::clamp(d.islandOpacity, 25, 100);
    c.fontScalePct = std::clamp(d.islandFontScale, 80, 140);
    c.skin = std::clamp(d.islandSkin, 0, 3);
    c.accent = std::clamp(d.islandAccent, 0, 5);
    c.followAppTheme = d.islandFollowTheme;
    c.hotkeyEnabled = d.islandHotkey;
    c.showInGames = d.islandInGames;
    c.autoLineInBrowser = d.islandBrowserLine;
    c.showMusic = d.islandMusic;
    c.showVolume = d.islandVolume;
    c.showClipboard = d.islandClipboard;
    c.showLayout = d.islandLayout;
    c.showCapsLock = d.islandCaps;
    c.showAudioSwitch = d.islandAudio;
    c.showNotifications = d.islandNotify;
    c.showCalls = d.islandCalls;
    c.showWeather = d.islandWeather;
    c.showPet = d.islandPetEnabled;
    c.petSkin = std::clamp(d.islandPetSkin, 0, 2);
    c.showDownloads = d.islandDownloads;
    c.showGameStats = d.islandGameStats;
    c.showQuickTools = d.islandTools;
    return c;
}

std::wstring ReadState(const wchar_t* section, const wchar_t* key, const wchar_t* def = L"") {
    wchar_t buf[2048]{};
    GetPrivateProfileStringW(section, key, def, buf, 2048, AppStatePath().c_str());
    return buf;
}

void WriteState(const wchar_t* section, const wchar_t* key, const std::wstring& val) {
    WritePrivateProfileStringW(section, key, val.c_str(), AppStatePath().c_str());
}

std::wstring CursorsRootDir() {
    std::wstring dir = AppDataDir() + L"\\Cursors";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

bool RunCommandHidden(const std::wstring& cmd) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;
    if (!CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

std::wstring Quote(const std::wstring& s) {
    return L"\"" + s + L"\"";
}

static std::wstring QuotePsSingle(const std::wstring& s) {
    std::wstring out = L"'";
    for (wchar_t c : s) {
        if (c == L'\'') out += L"''";
        else out.push_back(c);
    }
    out += L"'";
    return out;
}

bool UnpackArchive(const std::wstring& archive, const std::wstring& outDir) {
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    std::wstring lower = ToLower(archive);
    if (lower.size() >= 4 && lower.rfind(L".zip") == lower.size() - 4) {
        std::wstring cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath " +
            QuotePsSingle(archive) + L" -DestinationPath " + QuotePsSingle(outDir) + L" -Force\"";
        return RunCommandHidden(cmd);
    }
    std::wstring cmd = L"tar -xf " + Quote(archive) + L" -C " + Quote(outDir);
    if (RunCommandHidden(cmd)) return true;
    std::wstring cmd2 = L"cmd /C where 7z >nul 2>nul && 7z x -y " + Quote(archive) + L" -o" + Quote(outDir);
    return RunCommandHidden(cmd2);
}

const wchar_t* kCursorNames[] = {
    L"Arrow", L"Help", L"AppStarting", L"Wait", L"Crosshair", L"IBeam", L"NWPen", L"No",
    L"SizeNS", L"SizeWE", L"SizeNWSE", L"SizeNESW", L"SizeAll", L"UpArrow", L"Hand", L"Person", L"Pin"
};
const wchar_t* kCursorFiles[] = {
    L"arrow.cur", L"help.cur", L"working.ani", L"busy.ani", L"cross.cur", L"beam.cur", L"pen.cur", L"unavailable.cur",
    L"vert.cur", L"horz.cur", L"d1.cur", L"d2.cur", L"move.cur", L"alt.cur", L"link.cur", L"person.cur", L"pin.cur"
};

void BackupCursorsIfNeeded() {
    if (ReadState(L"Cursors", L"backupDone", L"0") == L"1") return;
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return;
    for (auto name : kCursorNames) {
        wchar_t val[1024]{};
        DWORD size = sizeof(val);
        DWORD type = 0;
        if (RegQueryValueExW(k, name, nullptr, &type, reinterpret_cast<LPBYTE>(val), &size) == ERROR_SUCCESS) {
            WriteState(L"CursorsBackup", name, val);
        }
    }
    RegCloseKey(k);
    WriteState(L"Cursors", L"backupDone", L"1");
}

std::wstring ResolveCursorFolderWithFiles(const std::wstring& rootDir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto countCursors = [](const fs::path& dir) -> int {
        int n = 0;
        std::error_code ec2;
        for (const auto& entry : fs::directory_iterator(dir, ec2)) {
            if (!entry.is_regular_file(ec2)) continue;
            std::wstring ext = ToLower(entry.path().extension().wstring());
            if (ext == L".cur" || ext == L".ani") n++;
        }
        return n;
    };
    if (countCursors(rootDir) > 0) return rootDir;
    for (const auto& entry : fs::directory_iterator(rootDir, ec)) {
        if (entry.is_directory(ec) && countCursors(entry.path()) > 0) {
            return entry.path().wstring();
        }
    }
    return rootDir;
}

int CountCursorFilesRecursive(const std::wstring& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    int count = 0;
    for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::wstring ext = ToLower(entry.path().extension().wstring());
        if (ext == L".cur" || ext == L".ani") count++;
    }
    return count;
}

bool ApplyCursorPackDir(HWND hwnd, const std::wstring& packName, const std::wstring& packDir) {
    std::wstring cursorDir = ResolveCursorFolderWithFiles(packDir);
    BackupCursorsIfNeeded();
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) {
        MessageBoxW(hwnd, L"Не удалось открыть раздел реестра курсоров.", L"NexusFlow", MB_OK | MB_ICONERROR);
        return false;
    }

    std::vector<std::filesystem::path> allFiles;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(cursorDir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::wstring ext = ToLower(e.path().extension().wstring());
        if (ext == L".cur" || ext == L".ani") allFiles.push_back(e.path());
    }

    int applied = 0;
    for (size_t i = 0; i < sizeof(kCursorNames) / sizeof(kCursorNames[0]); i++) {
        std::wstring pth = cursorDir + L"\\" + kCursorFiles[i];
        if (GetFileAttributesW(pth.c_str()) == INVALID_FILE_ATTRIBUTES) {
            pth.clear();
            std::wstring roleLow = ToLower(kCursorNames[i]);
            std::wstring fileStem = ToLower(std::filesystem::path(kCursorFiles[i]).stem().wstring());
            for (const auto& f : allFiles) {
                std::wstring stem = ToLower(f.stem().wstring());
                if (stem.find(fileStem) != std::wstring::npos || stem.find(roleLow) != std::wstring::npos) {
                    pth = f.wstring();
                    break;
                }
            }
        }
        if (!pth.empty() && GetFileAttributesW(pth.c_str()) != INVALID_FILE_ATTRIBUTES) {
            RegSetValueExW(k, kCursorNames[i], 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(pth.c_str()),
                           static_cast<DWORD>((pth.size() + 1) * sizeof(wchar_t)));
            applied++;
        }
    }
    RegCloseKey(k);
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, SPIF_SENDCHANGE | SPIF_UPDATEINIFILE);
    WriteState(L"Cursors", L"activePack", packName);
    WriteState(L"Cursors", L"lastApplied", cursorDir);
    WriteSetting(L"cursorPack", packDir);
    return applied > 0;
}

void RollbackCursors(HWND hwnd) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) {
        MessageBoxW(hwnd, L"Не удалось открыть раздел реестра курсоров.", L"NexusFlow", MB_OK | MB_ICONERROR);
        return;
    }
    int restored = 0;
    for (auto name : kCursorNames) {
        std::wstring v = ReadState(L"CursorsBackup", name, L"");
        if (!v.empty()) {
            RegSetValueExW(k, name, 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(v.c_str()),
                           static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
            restored++;
        }
    }
    RegCloseKey(k);
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, SPIF_SENDCHANGE | SPIF_UPDATEINIFILE);
    WriteState(L"Cursors", L"activePack", L"");
    MessageBoxW(hwnd, (L"Системные курсоры восстановлены (значений: " + std::to_wstring(restored) + L").").c_str(),
                L"NexusFlow — Курсоры", MB_OK | MB_ICONINFORMATION);
}

void RefreshCursorPacks(SettingsWindowState& st) {
    namespace fs = std::filesystem;
    std::vector<CursorPackEntry> packs;
    std::wstring root = CursorsRootDir();
    std::wstring active = ReadState(L"Cursors", L"activePack", L"");
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (!entry.is_directory(ec)) continue;
        CursorPackEntry p;
        p.name = entry.path().filename().wstring();
        p.path = entry.path().wstring();
        p.fileCount = CountCursorFilesRecursive(p.path);
        p.active = (!active.empty() && _wcsicmp(active.c_str(), p.name.c_str()) == 0);
        packs.push_back(std::move(p));
    }
    std::sort(packs.begin(), packs.end(), [](const CursorPackEntry& a, const CursorPackEntry& b) {
        if (a.active != b.active) return a.active > b.active;
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    st.ui.SetCursorPacks(std::move(packs));
}

bool ImportCursorPack(SettingsWindowState& st, const std::wstring& srcPath) {
    namespace fs = std::filesystem;
    DWORD attr = GetFileAttributesW(srcPath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(st.hwnd, L"Файл или папка не найдены.", L"NexusFlow — Курсоры", MB_OK | MB_ICONWARNING);
        return false;
    }

    fs::path p(srcPath);
    std::wstring name = p.stem().wstring();
    if (attr & FILE_ATTRIBUTE_DIRECTORY) name = p.filename().wstring();
    if (name.empty()) name = L"CursorPack";

    std::wstring destDir = CursorsRootDir() + L"\\" + name;
    std::error_code ec;
    fs::remove_all(destDir, ec);
    fs::create_directories(destDir, ec);

    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        fs::copy(srcPath, destDir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (ec) {
            MessageBoxW(st.hwnd, L"Не удалось скопировать папку с курсорами.", L"NexusFlow — Курсоры", MB_OK | MB_ICONWARNING);
            return false;
        }
    } else {
        if (!UnpackArchive(srcPath, destDir)) {
            fs::remove_all(destDir, ec);
            MessageBoxW(st.hwnd, L"Не удалось распаковать архив. Поддерживаются ZIP, RAR и 7Z.",
                        L"NexusFlow — Курсоры", MB_OK | MB_ICONWARNING);
            return false;
        }
    }

    ApplyCursorPackDir(st.hwnd, name, destDir);
    RefreshCursorPacks(st);
    return true;
}

std::wstring ColorToHilight(COLORREF c) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%d %d %d", GetRValue(c), GetGValue(c), GetBValue(c));
    return buf;
}

bool ParseHilight(const std::wstring& v, COLORREF& out) {
    int r = 0, g = 0, b = 0;
    if (swscanf_s(v.c_str(), L"%d %d %d", &r, &g, &b) == 3) {
        out = RGB(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(b, 0, 255));
        return true;
    }
    return false;
}

void BroadcastColorChange() {
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"ImmersiveColorSet"), SMTO_ABORTIFHUNG, 5000, nullptr);
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Colors"), SMTO_ABORTIFHUNG, 5000, nullptr);
    SendMessageTimeoutW(HWND_BROADCAST, WM_THEMECHANGED, 0, 0, SMTO_ABORTIFHUNG, 5000, nullptr);
    SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOLORCHANGE, 0, 0);
}

void BackupSelectionColorIfNeeded() {
    if (ReadState(L"Colors", L"backupDone", L"0") == L"1") return;
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_QUERY_VALUE, &k) == ERROR_SUCCESS) {
        wchar_t val[128]{};
        DWORD size = sizeof(val);
        if (RegQueryValueExW(k, L"Hilight", nullptr, nullptr, reinterpret_cast<LPBYTE>(val), &size) == ERROR_SUCCESS) {
            WriteState(L"ColorsBackup", L"Hilight", val);
        }
        size = sizeof(val);
        if (RegQueryValueExW(k, L"HilightText", nullptr, nullptr, reinterpret_cast<LPBYTE>(val), &size) == ERROR_SUCCESS) {
            WriteState(L"ColorsBackup", L"HilightText", val);
        }
        RegCloseKey(k);
        WriteState(L"Colors", L"backupDone", L"1");
    }
}

void ApplySelectionColor(HWND hwnd, COLORREF c) {
    BackupSelectionColorIfNeeded();
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) {
        MessageBoxW(hwnd, L"Не удалось открыть раздел реестра цветов.", L"NexusFlow", MB_OK | MB_ICONERROR);
        return;
    }
    std::wstring v = ColorToHilight(c);
    const wchar_t* text = L"255 255 255";
    RegSetValueExW(k, L"Hilight", 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HilightText", 0, REG_SZ, reinterpret_cast<const BYTE*>(text), static_cast<DWORD>((wcslen(text) + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HotTrackingColor", 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);

    int idxs[2] = { COLOR_HIGHLIGHT, COLOR_HOTLIGHT };
    COLORREF cols[2] = { c, c };
    SetSysColors(2, idxs, cols);
    int idxT = COLOR_HIGHLIGHTTEXT;
    COLORREF colT = RGB(255, 255, 255);
    SetSysColors(1, &idxT, &colT);

    BroadcastColorChange();
    WriteState(L"Colors", L"lastApplied", v);
    MessageBoxW(hwnd, L"Цвет выделения применён.", L"NexusFlow", MB_OK | MB_ICONINFORMATION);
}

void RollbackSelectionColor(HWND hwnd) {
    std::wstring v = ReadState(L"ColorsBackup", L"Hilight", L"");
    std::wstring t = ReadState(L"ColorsBackup", L"HilightText", L"255 255 255");
    if (v.empty()) {
        MessageBoxW(hwnd, L"Резервная копия цвета выделения не найдена.", L"NexusFlow", MB_OK | MB_ICONINFORMATION);
        return;
    }
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    RegSetValueExW(k, L"Hilight", 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HilightText", 0, REG_SZ, reinterpret_cast<const BYTE*>(t.c_str()), static_cast<DWORD>((t.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HotTrackingColor", 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);

    COLORREF c{};
    if (ParseHilight(v, c)) {
        int idxs[2] = { COLOR_HIGHLIGHT, COLOR_HOTLIGHT };
        COLORREF cols[2] = { c, c };
        SetSysColors(2, idxs, cols);
    }
    COLORREF ct{};
    if (ParseHilight(t, ct)) {
        int idxT = COLOR_HIGHLIGHTTEXT;
        SetSysColors(1, &idxT, &ct);
    }
    BroadcastColorChange();
    MessageBoxW(hwnd, L"Предыдущий цвет выделения восстановлен.", L"NexusFlow", MB_OK | MB_ICONINFORMATION);
}

void ResetSelectionColor(HWND hwnd) {
    BackupSelectionColorIfNeeded();
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    const wchar_t* v = L"0 120 215";
    const wchar_t* t = L"255 255 255";
    RegSetValueExW(k, L"Hilight", 0, REG_SZ, reinterpret_cast<const BYTE*>(v), static_cast<DWORD>((wcslen(v) + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HilightText", 0, REG_SZ, reinterpret_cast<const BYTE*>(t), static_cast<DWORD>((wcslen(t) + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HotTrackingColor", 0, REG_SZ, reinterpret_cast<const BYTE*>(v), static_cast<DWORD>((wcslen(v) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);

    int idxs[2] = { COLOR_HIGHLIGHT, COLOR_HOTLIGHT };
    COLORREF cols[2] = { RGB(0, 120, 215), RGB(0, 120, 215) };
    SetSysColors(2, idxs, cols);
    int idxT = COLOR_HIGHLIGHTTEXT;
    COLORREF colT = RGB(255, 255, 255);
    SetSysColors(1, &idxT, &colT);

    BroadcastColorChange();
    WriteState(L"Colors", L"lastApplied", v);
    MessageBoxW(hwnd, L"Цвет выделения сброшен на стандартный синий Windows.", L"NexusFlow", MB_OK | MB_ICONINFORMATION);
}

bool IsAutoStartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    wchar_t val[MAX_PATH * 2]{};
    DWORD size = sizeof(val);
    DWORD type = 0;
    LONG r = RegQueryValueExW(key, L"NexusFlow", nullptr, &type, reinterpret_cast<LPBYTE>(val), &size);
    RegCloseKey(key);
    return r == ERROR_SUCCESS && val[0] != 0;
}

void SetAutoStartEnabled(bool enabled) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    if (enabled) {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(path) + L"\" --background";
        RegSetValueExW(key, L"NexusFlow", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, L"NexusFlow");
    }
    RegCloseKey(key);
}

int DetectWindowsThemeId() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr, reinterpret_cast<LPBYTE>(&value), &size);
        RegCloseKey(key);
    }
    return (value == 0) ? 2 : 1;
}

void LoadSettingsIntoUI(SettingsWindowState& st) {
    NexusSettingsData d;
    int savedTheme = ReadInt(L"theme");
    if (savedTheme == 3) savedTheme = 6;
    if (savedTheme == 8 || savedTheme == 9) savedTheme = 1;
    if (savedTheme < 1 || savedTheme > 10) savedTheme = g_theme.load();
    if (savedTheme == 8 || savedTheme == 9) savedTheme = 1;
    d.syncWindowsTheme = ReadInt(L"syncWindowsTheme") != 0;
    if (d.syncWindowsTheme) savedTheme = DetectWindowsThemeId();
    d.themeId = std::clamp(savedTheme, 1, 10);
    g_theme.store(d.themeId);
    d.uiFontMode = std::clamp(ReadInt(L"uiFontMode"), 0, 2);
    NexusTheme::g_uiFontMode.store(d.uiFontMode, std::memory_order_relaxed);

    d.animationStyle = NexusUI::AnimationStyleIndexFromKey(ToLower(ReadString(L"style")));
    d.frameFx = ReadInt(L"frameFx") != 0;
    d.backgroundMode = ToLower(ReadString(L"background"));
    if (d.backgroundMode.empty()) d.backgroundMode = L"blur";
    d.altTabAccentColor = ReadString(L"altTabAccentColor");
    if (d.altTabAccentColor.empty()) d.altTabAccentColor = L"theme";
    d.shadows = ReadInt(L"shadows") != 0;
    d.selectionColor = ReadString(L"selectionColor");
    if (d.selectionColor.empty()) d.selectionColor = L"0 120 215";

    d.groupWindows = ReadInt(L"groupWindows") != 0;
    d.wheelVolume = ReadInt(L"wheelVolume") != 0;
    d.closeButton = ReadInt(L"closeButton") != 0;
    d.switchSoundEnabled = ReadInt(L"switchSoundEnabled") != 0;
    d.switchSound = ReadString(L"switchSound");
    if (d.switchSound.empty() || d.switchSound == L"builtin:5") d.switchSound = L"builtin:2";
    d.switchSoundVolume = std::clamp(ReadInt(L"switchSoundVolume"), 0, 100);
    g_switchSoundVolume.store(d.switchSoundVolume);
    d.showDelayMs = std::clamp(ReadInt(L"showDelay"), 0, 500);
    d.blacklist = ReadString(L"blacklist");
    d.pinnedWindows = ReadString(L"pinned");

    d.taskbarStyle = ToLower(ReadString(L"taskbarStyle"));
    if (d.taskbarStyle.empty()) d.taskbarStyle = L"default";
    d.taskbarOpacity = std::clamp(ReadInt(L"taskbarOpacity"), 0, 100);
    d.osdTheme = std::clamp(ReadInt(L"osdTheme"), 0, 2);
    d.taskbarDynamic = ReadInt(L"taskbarDynamic") != 0;
    d.taskbarFollowTheme = ReadInt(L"taskbarFollowTheme") != 0;
    d.taskbarAutoHide = GetWindowsTaskbarAutoHide();
    d.taskbarAlignCenter = GetWin11TaskbarAlignCenter();
    d.taskbarWidgetEnabled = ReadInt(L"taskbarWidgetEnabled") != 0;
    d.taskbarWidgetSpecsMode = ReadInt(L"taskbarWidgetSpecsMode") != 0;
    d.taskbarWidgetAccent = std::clamp(ReadInt(L"taskbarWidgetAccent"), 0, 7);
    d.taskbarBatteryNotify = ReadInt(L"taskbarBatteryNotify") != 0;

    d.taskbarSpecPreset = ToLower(ReadString(L"taskbarSpecPreset"));
    if (d.taskbarSpecPreset.empty()) d.taskbarSpecPreset = L"all";
    d.taskbarShowCpuPct = ReadInt(L"taskbarShowCpuPct") != 0;
    d.taskbarShowCpuTemp = ReadInt(L"taskbarShowCpuTemp") != 0;
    d.taskbarShowGpuPct = ReadInt(L"taskbarShowGpuPct") != 0;
    d.taskbarShowGpuTemp = ReadInt(L"taskbarShowGpuTemp") != 0;
    d.taskbarShowRam = ReadInt(L"taskbarShowRam") != 0;
    d.taskbarShowMaxTemp = ReadInt(L"taskbarShowMaxTemp") != 0;
    d.taskbarShowBatteriesInSpecs = ReadInt(L"taskbarShowBatteriesInSpecs") != 0;
    d.taskbarRamFormat = ToLower(ReadString(L"taskbarRamFormat"));
    if (d.taskbarRamFormat.empty()) d.taskbarRamFormat = L"used";
    d.taskbarSpecsRate = std::clamp(ReadInt(L"taskbarSpecsRate"), 0, 2);

    FestiveConfig fc = LoadFestiveConfigFromApp();
    d.festivePreset = fc.preset;
    d.snowEnabled = fc.snowEnabled;
    d.snowDesktopOnly = fc.snowDesktopOnly;
    d.windowSnowEnabled = fc.windowSnowEnabled;
    d.taskbarSnowEnabled = fc.taskbarSnowEnabled;
    d.snowplowEnabled = fc.snowplowEnabled;
    d.snowplowSkin = fc.snowplowSkin;
    d.snowDensity = fc.snowDensity;
    d.snowSpeedPct = fc.snowSpeedPct;
    d.snowFps = fc.snowFps;
    d.garlandMode = fc.garlandMode;
    d.garlandBrightness = fc.garlandBrightness;
    d.garlandOverApps = fc.garlandOverApps;
    d.treeEnabled = fc.treeEnabled;
    d.treeDecorEnabled = fc.treeDecorEnabled;
    d.treeSide = fc.treeSide;
    d.treeScale = fc.treeScale;
    d.snowmanEnabled = fc.snowmanEnabled;
    d.snowmanCount = fc.snowmanCount;
    d.snowmanScale = fc.snowmanScale;
    d.snowmanWalk = fc.snowmanWalk;
    d.nyWidgetEnabled = fc.nyWidgetEnabled;
    d.nyWidgetContent = fc.nyWidgetContent;
    d.nyWidgetStyle = fc.nyWidgetStyle;
    d.nyWidgetOpacity = fc.nyWidgetOpacity;
    d.nyWidgetScale = fc.nyWidgetScale;
    d.nyWidgetAccent = fc.nyWidgetAccent;
    d.nyWidgetLocked = fc.nyWidgetLocked;
    d.pcWidgetEnabled = fc.pcWidgetEnabled;
    d.batWidgetEnabled = fc.batWidgetEnabled;
    d.mediaWidgetEnabled = fc.mediaWidgetEnabled;
    d.widgetJellyFx = fc.widgetJellyFx;
    d.widgetWinDVisible = fc.widgetWinDVisible;
    d.clipWidgetEnabled = fc.clipWidgetEnabled;
    d.clipWidgetMask = fc.clipWidgetMask;
    d.netWidgetEnabled = fc.netWidgetEnabled;
    d.weatherWidgetEnabled = fc.weatherWidgetEnabled;
    d.weatherCity = fc.weatherCity;
    d.weatherLat = fc.weatherLat;
    d.weatherLon = fc.weatherLon;
    d.weatherSearchQuery = fc.weatherCity;
    d.sysWidgetEnabled = fc.sysWidgetEnabled;
    d.folderWidgetEnabled = fc.folderWidgetEnabled;
    d.folderGridIdx = fc.folderGridIdx;
    d.folderShowLabels = fc.folderShowLabels;
    d.folderTakeFromDesktop = fc.folderTakeFromDesktop;
    d.folderItems = fc.folderItems;
    d.quickWidgetEnabled = fc.quickWidgetEnabled;

    DynamicIslandConfig ic = LoadDynamicIslandConfigFromApp();
    d.islandEnabled = ic.enabled;
    d.islandShowMode = ic.showMode;
    d.islandGlassMode = ic.glassMode;
    d.islandThemeMode = ic.themeMode;
    d.islandBlur = ic.blurRadius;
    d.islandOpacity = ic.opacity;
    d.islandFontScale = ic.fontScalePct;
    d.islandSkin = ic.skin;
    d.islandAccent = ic.accent;
    d.islandFollowTheme = ic.followAppTheme;
    d.weatherCityChosen = ReadInt(L"weatherCityChosen") != 0;
    d.islandHotkey = ic.hotkeyEnabled;
    d.islandInGames = ic.showInGames;
    d.islandBrowserLine = ic.autoLineInBrowser;
    d.islandMusic = ic.showMusic;
    d.islandVolume = ic.showVolume;
    d.islandClipboard = ic.showClipboard;
    d.islandLayout = ic.showLayout;
    d.islandCaps = ic.showCapsLock;
    d.islandAudio = ic.showAudioSwitch;
    d.islandNotify = ic.showNotifications;
    d.islandCalls = ic.showCalls;
    d.islandWeather = ic.showWeather;
    d.islandPetEnabled = ic.showPet;
    d.islandPetSkin = std::clamp(ic.petSkin, 0, 2);
    d.islandDownloads = ic.showDownloads;
    d.islandGameStats = ic.showGameStats;
    d.islandTools = ic.showQuickTools;

    NexusTheme::g_activeThemeId.store(d.themeId, std::memory_order_relaxed);
    SetTaskbarAppearanceConfig(d.taskbarStyle, d.taskbarOpacity, d.taskbarDynamic, d.taskbarFollowTheme);
    SetVolumeOsdTheme(d.osdTheme);
    SetTaskbarWidgetItemsConfig(BuildItemsCfgFromData(d));
    SetTaskbarWidgetConfig(d.taskbarWidgetEnabled, d.taskbarWidgetSpecsMode, d.taskbarWidgetAccent);
    SetBatteryNotificationsEnabled(d.taskbarBatteryNotify);
    SetWeatherLocation(d.weatherCity, d.weatherLat, d.weatherLon);
    ApplyFestiveConfig(fc);
    ApplyDynamicIslandConfig(ic);

    d.autoStart = IsAutoStartEnabled();
    if (d.autoStart) SetAutoStartEnabled(true);
    d.memoryWatchdog = ReadInt(L"memoryWatchdog") != 0;
    d.nyGreetingOnStart = ReadInt(L"nyGreetingOnStart") != 0;
    d.nyMusicOnStart = ReadInt(L"nyMusicOnStart") != 0;
    std::wstring gbk = ReadString(L"glassUiBackdrop");
    d.glassUiBackdrop = gbk.empty() ? true : (_wtoi(gbk.c_str()) != 0);
    d.stretchCompMode = std::clamp(ReadInt(L"stretchCompMode"), 0, 2);

    d.phoneBridgeEnabled = ReadInt(L"phoneBridgeEnabled") != 0;
    d.phoneRemotePower = ReadInt(L"phoneRemotePower") != 0;
    d.phoneAutoAcceptFiles = ReadInt(L"phoneAutoAcceptFiles") != 0;
    d.phoneReceiveDir = ReadString(L"phoneReceiveDir");
    d.phonePairCode = ReadString(L"phonePairCode");
    ApplyPhoneBridgeEnabled(d.phoneBridgeEnabled);
    ApplyPhoneRemotePowerEnabled(d.phoneRemotePower);
    ApplyPhoneFileSettings(d.phoneAutoAcceptFiles, d.phoneReceiveDir);
    SyncPhoneTransferUi(st);

    st.ui.SetSettings(d);
    st.lastNotifiedData = st.ui.Settings();
    st.hasLastNotified = true;
    st.ui.SetStatusText(L"", false);
    RefreshCursorPacks(st);
}

void SaveSettingsFromUI(NexusUI& ui) {
    const NexusSettingsData& d = ui.Settings();

    WriteSetting(L"theme", std::to_wstring(d.themeId));
    g_theme.store(d.themeId);
    WriteSetting(L"uiFontMode", std::to_wstring(std::clamp(d.uiFontMode, 0, 2)));
    NexusTheme::g_uiFontMode.store(std::clamp(d.uiFontMode, 0, 2), std::memory_order_relaxed);

    WriteSetting(L"style", NexusUI::AnimationStyleKeyAt(d.animationStyle));
    WriteSetting(L"frameFx", d.frameFx ? L"1" : L"0");
    WriteSetting(L"background", d.backgroundMode);
    WriteSetting(L"altTabAccentColor", d.altTabAccentColor);
    WriteSetting(L"weatherCityChosen", d.weatherCityChosen ? L"1" : L"0");
    WriteSetting(L"syncWindowsTheme", d.syncWindowsTheme ? L"1" : L"0");
    WriteSetting(L"shadows", d.shadows ? L"1" : L"0");
    WriteSetting(L"selectionColor", d.selectionColor);

    WriteSetting(L"groupWindows", d.groupWindows ? L"1" : L"0");
    WriteSetting(L"wheelVolume", d.wheelVolume ? L"1" : L"0");
    SetTaskbarWheelVolumeEnabled(d.wheelVolume);
    WriteSetting(L"closeButton", d.closeButton ? L"1" : L"0");
    WriteSetting(L"switchSoundEnabled", d.switchSoundEnabled ? L"1" : L"0");
    WriteSetting(L"switchSound", d.switchSound);
    WriteSetting(L"switchSoundVolume", std::to_wstring(std::clamp(d.switchSoundVolume, 0, 100)));
    g_switchSoundVolume.store(std::clamp(d.switchSoundVolume, 0, 100));
    WriteSetting(L"showDelay", std::to_wstring(std::clamp(d.showDelayMs, 0, 500)));
    WriteSetting(L"blacklist", d.blacklist);
    WriteSetting(L"pinned", d.pinnedWindows);

    WriteSetting(L"taskbarStyle", d.taskbarStyle);
    WriteSetting(L"taskbarOpacity", std::to_wstring(std::clamp(d.taskbarOpacity, 0, 100)));
    WriteSetting(L"osdTheme", std::to_wstring(std::clamp(d.osdTheme, 0, 2)));
    WriteSetting(L"taskbarDynamic", d.taskbarDynamic ? L"1" : L"0");
    WriteSetting(L"taskbarFollowTheme", d.taskbarFollowTheme ? L"1" : L"0");
    WriteSetting(L"taskbarWidgetEnabled", d.taskbarWidgetEnabled ? L"1" : L"0");
    WriteSetting(L"taskbarWidgetSpecsMode", d.taskbarWidgetSpecsMode ? L"1" : L"0");
    WriteSetting(L"taskbarWidgetAccent", std::to_wstring(std::clamp(d.taskbarWidgetAccent, 0, 7)));
    WriteSetting(L"taskbarBatteryNotify", d.taskbarBatteryNotify ? L"1" : L"0");
    WriteSetting(L"taskbarSpecPreset", d.taskbarSpecPreset);
    WriteSetting(L"taskbarShowCpuPct", d.taskbarShowCpuPct ? L"1" : L"0");
    WriteSetting(L"taskbarShowCpuTemp", d.taskbarShowCpuTemp ? L"1" : L"0");
    WriteSetting(L"taskbarShowGpuPct", d.taskbarShowGpuPct ? L"1" : L"0");
    WriteSetting(L"taskbarShowGpuTemp", d.taskbarShowGpuTemp ? L"1" : L"0");
    WriteSetting(L"taskbarShowRam", d.taskbarShowRam ? L"1" : L"0");
    WriteSetting(L"taskbarShowMaxTemp", d.taskbarShowMaxTemp ? L"1" : L"0");
    WriteSetting(L"taskbarShowBatteriesInSpecs", d.taskbarShowBatteriesInSpecs ? L"1" : L"0");
    WriteSetting(L"taskbarRamFormat", d.taskbarRamFormat);
    WriteSetting(L"taskbarSpecsRate", std::to_wstring(std::clamp(d.taskbarSpecsRate, 0, 2)));

    NexusTheme::g_activeThemeId.store(d.themeId, std::memory_order_relaxed);
    SetTaskbarAppearanceConfig(d.taskbarStyle, d.taskbarOpacity, d.taskbarDynamic, d.taskbarFollowTheme);
    SetVolumeOsdTheme(d.osdTheme);
    SetTaskbarWidgetItemsConfig(BuildItemsCfgFromData(d));
    SetTaskbarWidgetConfig(d.taskbarWidgetEnabled, d.taskbarWidgetSpecsMode, d.taskbarWidgetAccent);
    SetBatteryNotificationsEnabled(d.taskbarBatteryNotify);

    FestiveConfig fc = BuildFestiveCfgFromData(d, GetFestiveConfigSnapshot());
    SaveFestiveConfigToApp(fc);
    SetWeatherLocation(fc.weatherCity, fc.weatherLat, fc.weatherLon);
    ApplyFestiveConfig(fc);

    DynamicIslandConfig ic = BuildIslandCfgFromData(d);
    SaveDynamicIslandConfigToApp(ic);
    ApplyDynamicIslandConfig(ic);

    SetAutoStartEnabled(d.autoStart);
    WriteSetting(L"memoryWatchdog", d.memoryWatchdog ? L"1" : L"0");
    WriteSetting(L"nyGreetingOnStart", d.nyGreetingOnStart ? L"1" : L"0");
    WriteSetting(L"nyMusicOnStart", d.nyMusicOnStart ? L"1" : L"0");
    WriteSetting(L"glassUiBackdrop", d.glassUiBackdrop ? L"1" : L"0");
    WriteSetting(L"stretchCompMode", std::to_wstring(std::clamp(d.stretchCompMode, 0, 2)));
    InvalidateDisplayStretchCache();
    WriteSetting(L"phoneBridgeEnabled", d.phoneBridgeEnabled ? L"1" : L"0");
    WriteSetting(L"phoneRemotePower", d.phoneRemotePower ? L"1" : L"0");
    WriteSetting(L"phoneAutoAcceptFiles", d.phoneAutoAcceptFiles ? L"1" : L"0");
    WriteSetting(L"phoneReceiveDir", d.phoneReceiveDir);
    ApplyPhoneBridgeEnabled(d.phoneBridgeEnabled);
    ApplyPhoneRemotePowerEnabled(d.phoneRemotePower);
    ApplyPhoneFileSettings(d.phoneAutoAcceptFiles, d.phoneReceiveDir);

    if (g_overlayWnd) {
        PostMessageW(g_overlayWnd, WM_APP + 30, static_cast<WPARAM>(d.themeId), 0);
        PostMessageW(g_overlayWnd, WM_APP + 6, 0, 0);
    }
    ui.SetStatusText(L"Сохранено ✓", false);
    g_state.lastNotifiedData = d;
    g_state.hasLastNotified = true;
    NotifyIslandSettingChange(L"Настройки сохранены", L"Все параметры записаны ✓", true);
}

void ResetDefaultsToUI(NexusUI& ui) {
    RestoreDesktopFoldersNow();
    NexusSettingsData d;
    d.autoStart = IsAutoStartEnabled();
    d.taskbarAutoHide = GetWindowsTaskbarAutoHide();
    d.taskbarAlignCenter = GetWin11TaskbarAlignCenter();
    g_switchSoundVolume.store(d.switchSoundVolume);
    NexusTheme::g_activeThemeId.store(d.themeId, std::memory_order_relaxed);
    SetTaskbarAppearanceConfig(d.taskbarStyle, d.taskbarOpacity, d.taskbarDynamic, d.taskbarFollowTheme);
    SetVolumeOsdTheme(d.osdTheme);
    SetTaskbarWidgetItemsConfig(BuildItemsCfgFromData(d));
    SetTaskbarWidgetConfig(d.taskbarWidgetEnabled, d.taskbarWidgetSpecsMode, d.taskbarWidgetAccent);
    SetBatteryNotificationsEnabled(d.taskbarBatteryNotify);
    ApplyFestiveConfig(BuildFestiveCfgFromData(d, GetFestiveConfigSnapshot()));
    ApplyDynamicIslandConfig(BuildIslandCfgFromData(d));
    ApplyPhoneBridgeEnabled(d.phoneBridgeEnabled);
    ApplyPhoneRemotePowerEnabled(d.phoneRemotePower);
    ApplyPhoneFileSettings(d.phoneAutoAcceptFiles, d.phoneReceiveDir);
    InvalidateDisplayStretchCache();
    if (ui.Hwnd() && IsWindow(ui.Hwnd())) {
        ApplyWindowGlassBackdrop(ui.Hwnd(), d.glassUiBackdrop && d.themeId != 2 && d.themeId != 10,
                                 RGB(14, 18, 28), d.themeId == 5 ? 165 : 192);
    }
    ui.SetSettings(d);
    g_state.lastNotifiedData = ui.Settings();
    g_state.hasLastNotified = true;
    NotifyIslandSettingChange(L"Сброс настроек", L"По умолчанию", false);
    ui.SetStatusText(L"Сброшено", true);
}

std::wstring BrowseFileDialog(HWND hwnd, const wchar_t* filter, const wchar_t* title) {
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) return fileBuf;
    return L"";
}

std::wstring BrowseFolderDialog(HWND hwnd, const wchar_t* title) {
    std::wstring result;
    Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
        if (title) dlg->SetTitle(title);
        if (SUCCEEDED(dlg->Show(hwnd))) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    result = path;
                    CoTaskMemFree(path);
                }
            }
        }
    }
    return result;
}

void UpdateMemoryStats(SettingsWindowState& st) {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        st.ui.SetMemoryStats(
            pmc.WorkingSetSize / 1048576.0,
            pmc.PeakWorkingSetSize / 1048576.0,
            pmc.PrivateUsage / 1048576.0,
            GetCurrentProcessId(),
            st.ui.Settings().memoryWatchdog);
    }
}

void HandleAction(SettingsWindowState& st, NexusUI::ActionId action) {
    switch (action) {
    case NexusUI::ActionId::Exit: {
        AppStopNewYearMusic();
        st.ui.SetNyMusicPlaying(false);
        if (st.hwnd && IsWindow(st.hwnd)) {
            ShowWindow(st.hwnd, SW_HIDE);
        }
        HWND ctrl = FindWindowW(kControlClassName, nullptr);
        if (ctrl) PostMessageW(ctrl, WM_CLOSE, 0, 0);
        else if (st.hwnd && IsWindow(st.hwnd)) PostMessageW(st.hwnd, WM_DESTROY, 0, 0);
        else PostQuitMessage(0);
        break;
    }
    case NexusUI::ActionId::Minimize:
        StopAnimTimer(st);
        AppStopNewYearMusic();
        st.ui.SetNyMusicPlaying(false);
        st.ui.ReleaseGpuResources();
        ShowWindow(st.hwnd, SW_MINIMIZE);
        EmptyWorkingSet(GetCurrentProcess());
        break;
    case NexusUI::ActionId::Reset:
        ResetDefaultsToUI(st.ui);
        break;
    case NexusUI::ActionId::Save:
        SaveSettingsFromUI(st.ui);
        break;
    case NexusUI::ActionId::ToggleAutoStartNow:
        SetAutoStartEnabled(st.ui.Settings().autoStart);
        st.ui.SetStatusText(st.ui.Settings().autoStart ? L"Автозагрузка вкл" : L"Автозагрузка выкл", true);
        break;
    case NexusUI::ActionId::SyncThemeNow: {
        int t = DetectWindowsThemeId();
        st.ui.SetTheme(t);
        g_theme.store(t);
        NexusTheme::g_activeThemeId.store(t, std::memory_order_relaxed);
        const auto& s = st.ui.Settings();
        ApplyDynamicIslandConfig(BuildIslandCfgFromData(s));
        SetTaskbarAppearanceConfig(s.taskbarStyle, s.taskbarOpacity, s.taskbarDynamic, s.taskbarFollowTheme);
        SetTaskbarWidgetConfig(s.taskbarWidgetEnabled, s.taskbarWidgetSpecsMode, s.taskbarWidgetAccent);
        ApplyFestiveConfig(BuildFestiveCfgFromData(s, GetFestiveConfigSnapshot()));
        if (g_overlayWnd) PostMessageW(g_overlayWnd, WM_APP + 30, static_cast<WPARAM>(t), 0);
        break;
    }
    case NexusUI::ActionId::PickSelectionColor: {
        CHOOSECOLORW cc{};
        static COLORREF cust[16]{};
        cc.lStructSize = sizeof(cc);
        cc.hwndOwner = st.hwnd;
        cc.lpCustColors = cust;
        cc.Flags = CC_FULLOPEN | CC_RGBINIT;
        COLORREF cur = RGB(0, 120, 215);
        ParseHilight(st.ui.Settings().selectionColor, cur);
        cc.rgbResult = cur;
        if (ChooseColorW(&cc)) {
            st.ui.MutableSettings().selectionColor = ColorToHilight(cc.rgbResult);
            ApplySelectionColor(st.hwnd, cc.rgbResult);
            st.ui.SetStatusText(L"Цвет обновлён", true);
        }
        break;
    }
    case NexusUI::ActionId::ApplySelectionColor: {
        COLORREF cur = RGB(0, 120, 215);
        ParseHilight(st.ui.Settings().selectionColor, cur);
        ApplySelectionColor(st.hwnd, cur);
        break;
    }
    case NexusUI::ActionId::RollbackSelectionColor:
        RollbackSelectionColor(st.hwnd);
        break;
    case NexusUI::ActionId::ResetSelectionColor:
        st.ui.MutableSettings().selectionColor = L"0 120 215";
        ResetSelectionColor(st.hwnd);
        st.ui.SetStatusText(L"Цвет сброшен", true);
        break;
    case NexusUI::ActionId::PreviewSwitchSound:
        AppPlaySwitchSound(st.instance, st.ui.Settings().switchSound, st.ui.Settings().switchSoundVolume);
        break;
    case NexusUI::ActionId::BrowseSwitchSound: {
        std::wstring picked = BrowseFileDialog(
            st.hwnd,
            L"Audio & Video (*.wav;*.mp3;*.mp4)\0*.wav;*.mp3;*.mp4\0All Files (*.*)\0*.*\0",
            L"Выберите звук переключения (.wav, .mp3, .mp4)");
        if (!picked.empty()) {
            st.ui.MutableSettings().switchSound = picked;
            st.ui.MutableSettings().switchSoundEnabled = true;
            st.ui.SetStatusText(L"Звук выбран", true);
            AppPlaySwitchSound(st.instance, picked, st.ui.Settings().switchSoundVolume);
        }
        break;
    }
    case NexusUI::ActionId::AddCursorFolder: {
        std::wstring dir = BrowseFolderDialog(st.hwnd, L"Выберите папку с курсорами (.cur / .ani)");
        if (!dir.empty()) ImportCursorPack(st, dir);
        break;
    }
    case NexusUI::ActionId::AddCursorArchive: {
        std::wstring picked = BrowseFileDialog(
            st.hwnd,
            L"Cursor Archives (*.zip;*.rar;*.7z)\0*.zip;*.rar;*.7z\0All Files (*.*)\0*.*\0",
            L"Выберите архив с курсорами");
        if (!picked.empty()) ImportCursorPack(st, picked);
        break;
    }
    case NexusUI::ActionId::ApplyCursorPackItem: {
        int idx = st.ui.SelectedCursorPackIndex();
        const auto& packs = st.ui.CursorPacks();
        if (idx >= 0 && idx < static_cast<int>(packs.size())) {
            ApplyCursorPackDir(st.hwnd, packs[idx].name, packs[idx].path);
            RefreshCursorPacks(st);
        }
        break;
    }
    case NexusUI::ActionId::DeleteCursorPackItem: {
        int idx = st.ui.SelectedCursorPackIndex();
        const auto& packs = st.ui.CursorPacks();
        if (idx >= 0 && idx < static_cast<int>(packs.size())) {
            std::error_code ec;
            std::filesystem::remove_all(packs[idx].path, ec);
            if (packs[idx].active) WriteState(L"Cursors", L"activePack", L"");
            RefreshCursorPacks(st);
        }
        break;
    }
    case NexusUI::ActionId::RollbackCursorPack:
        RollbackCursors(st.hwnd);
        RefreshCursorPacks(st);
        break;
    case NexusUI::ActionId::OpenConfigFolder:
        ShellExecuteW(st.hwnd, L"open", AppDataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case NexusUI::ActionId::TrimMemory:
        EmptyWorkingSet(GetCurrentProcess());
        UpdateMemoryStats(st);
        st.ui.SetStatusText(L"Память очищена \u2713", false);
        break;
    case NexusUI::ActionId::ApplyTaskbarNow: {
        const auto& s = st.ui.Settings();
        SetTaskbarWheelVolumeEnabled(s.wheelVolume);
        SetTaskbarAppearanceConfig(s.taskbarStyle, s.taskbarOpacity, s.taskbarDynamic, s.taskbarFollowTheme);
        SetVolumeOsdTheme(s.osdTheme);
        SetTaskbarWidgetConfig(s.taskbarWidgetEnabled, s.taskbarWidgetSpecsMode, s.taskbarWidgetAccent);
        SetBatteryNotificationsEnabled(s.taskbarBatteryNotify);
        ForceRefreshBatteryDevices();
        break;
    }
    case NexusUI::ActionId::ApplyPhoneNow: {
        const auto& s = st.ui.Settings();
        WriteSetting(L"phoneBridgeEnabled", s.phoneBridgeEnabled ? L"1" : L"0");
        WriteSetting(L"phoneRemotePower", s.phoneRemotePower ? L"1" : L"0");
        ApplyPhoneBridgeEnabled(s.phoneBridgeEnabled);
        ApplyPhoneRemotePowerEnabled(s.phoneRemotePower);
        auto pst = GetPhoneBridgeStatus();
        st.ui.SetPhoneBridgeInfo(pst.statusText, pst.connected);
        break;
    }
    case NexusUI::ActionId::PairPhoneNow: {
        const auto& s = st.ui.Settings();
        PairPhoneWithCode(s.phonePairCode);
        auto pst = GetPhoneBridgeStatus();
        st.ui.SetPhoneBridgeInfo(pst.statusText, pst.connected);
        st.ui.SetStatusText(pst.statusText, false);
        break;
    }
    case NexusUI::ActionId::UnpairPhoneNow: {
        UnpairPhoneBridge();
        st.ui.MutableSettings().phonePairCode.clear();
        SyncPhoneTransferUi(st);
        st.ui.SetStatusText(L"Телефон отвязан", false);
        break;
    }
    case NexusUI::ActionId::ApplyPhoneFileSettingsNow: {
        const auto& s = st.ui.Settings();
        WriteSetting(L"phoneAutoAcceptFiles", s.phoneAutoAcceptFiles ? L"1" : L"0");
        WriteSetting(L"phoneReceiveDir", s.phoneReceiveDir);
        ApplyPhoneFileSettings(s.phoneAutoAcceptFiles, s.phoneReceiveDir);
        SyncPhoneTransferUi(st);
        break;
    }
    case NexusUI::ActionId::BrowsePhoneReceiveDirNow: {
        std::wstring picked = BrowseFolderDialog(st.hwnd, L"Выберите папку для сохранения файлов с телефона");
        if (!picked.empty()) {
            auto& ms = st.ui.MutableSettings();
            ms.phoneReceiveDir = picked;
            WriteSetting(L"phoneReceiveDir", picked);
            ApplyPhoneFileSettings(ms.phoneAutoAcceptFiles, picked);
            SyncPhoneTransferUi(st);
            st.ui.SetStatusText(L"Папка сохранения выбрана ✓", false);
        }
        break;
    }
    case NexusUI::ActionId::OpenPhoneReceiveDirNow: {
        auto pst = GetPhoneBridgeStatus();
        std::wstring dir = pst.receiveDir.empty() ? GetDefaultPhoneReceiveDir() : pst.receiveDir;
        CreateDirectoryW(dir.c_str(), nullptr);
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    case NexusUI::ActionId::SendClipboardTextToPhoneNow: {
        if (SendClipboardTextToPhone(st.hwnd)) {
            SyncPhoneTransferUi(st);
            st.ui.SetStatusText(L"Текст из буфера отправлен на телефон ✓", false);
        } else {
            st.ui.SetStatusText(L"Буфер пуст или телефон не подключён", false);
        }
        break;
    }
    case NexusUI::ActionId::SendCustomTextToPhoneNow: {
        std::wstring txt = st.ui.Settings().phoneSendText;
        if (txt.empty()) {
            st.ui.SetStatusText(L"Введите текст для отправки", false);
        } else if (SendTextToPhone(txt)) {
            st.ui.MutableSettings().phoneSendText.clear();
            SyncPhoneTransferUi(st);
            st.ui.SetStatusText(L"Сообщение отправлено на телефон ✓", false);
        } else {
            st.ui.SetStatusText(L"Телефон не подключён по Wi-Fi", false);
        }
        break;
    }
    case NexusUI::ActionId::CopyPhoneReceivedTextNow: {
        auto pst = GetPhoneBridgeStatus();
        if (!pst.lastReceivedText.empty() && CopyWstringToClipboardUi(st.hwnd, pst.lastReceivedText)) {
            st.ui.SetStatusText(L"Текст скопирован в буфер ПК ✓", false);
        } else {
            st.ui.SetStatusText(L"Нет принятого текста", false);
        }
        break;
    }
    case NexusUI::ActionId::SendFileToPhoneNow: {
        std::wstring picked = BrowseFileDialog(st.hwnd, L"Все файлы (*.*)\0*.*\0", L"Отправить файл на телефон (без сжатия)");
        if (!picked.empty()) {
            if (SendFileToPhone(picked)) {
                SyncPhoneTransferUi(st);
                st.ui.SetStatusText(L"Файл поставлен в отправку на телефон ✓", false);
            } else {
                st.ui.SetStatusText(L"Не удалось отправить (проверьте связь с телефоном)", false);
            }
        }
        break;
    }
    case NexusUI::ActionId::AcceptPhoneFileNow: {
        if (AcceptPendingPhoneFile()) {
            SyncPhoneTransferUi(st);
            st.ui.SetStatusText(L"Приём файла запущен...", false);
        }
        break;
    }
    case NexusUI::ActionId::RejectPhoneFileNow: {
        RejectPendingPhoneFile();
        SyncPhoneTransferUi(st);
        st.ui.SetStatusText(L"Файл отклонён", false);
        break;
    }
    case NexusUI::ActionId::OpenLastReceivedFileNow: {
        auto pst = GetPhoneBridgeStatus();
        if (!pst.lastReceivedFilePath.empty()) {
            ShellExecuteW(nullptr, L"open", pst.lastReceivedFilePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        break;
    }
    case NexusUI::ActionId::ApplySwitcherTimingNow: {
        const auto& s = st.ui.Settings();
        WriteSetting(L"showDelay", std::to_wstring(std::clamp(s.showDelayMs, 0, 500)));
        WriteSetting(L"altTabAccentColor", s.altTabAccentColor);
        if (g_overlayWnd) PostMessageW(g_overlayWnd, WM_APP + 6, 0, 0);
        break;
    }
    case NexusUI::ActionId::ApplyFontModeNow: {
        const int fm = std::clamp(st.ui.Settings().uiFontMode, 0, 2);
        NexusTheme::g_uiFontMode.store(fm, std::memory_order_relaxed);
        WriteSetting(L"uiFontMode", std::to_wstring(fm));
        if (g_overlayWnd) PostMessageW(g_overlayWnd, WM_APP + 31, static_cast<WPARAM>(fm), 0);
        InvalidateRect(st.hwnd, nullptr, FALSE);
        break;
    }
    case NexusUI::ActionId::OpenTaskbarWidgetEditor:
        st.ui.SetPage(AppPage::TaskbarEditor);
        break;
    case NexusUI::ActionId::OpenCursorsPage:
        st.ui.SetPage(AppPage::CursorsPage);
        break;
    case NexusUI::ActionId::OpenSelectionPage:
        st.ui.SetPage(AppPage::SelectionPage);
        break;
    case NexusUI::ActionId::ApplyTaskbarWidgetNow: {
        const auto& s = st.ui.Settings();
        SetTaskbarWidgetItemsConfig(BuildItemsCfgFromData(s));
        SetTaskbarWidgetConfig(s.taskbarWidgetEnabled, s.taskbarWidgetSpecsMode, s.taskbarWidgetAccent);
        break;
    }
    case NexusUI::ActionId::ApplyFestiveNow: {
        FestiveConfig fc = BuildFestiveCfgFromData(st.ui.Settings(), GetFestiveConfigSnapshot());
        ApplyFestiveConfig(fc);
        const auto& s = st.ui.Settings();
        SetTaskbarWidgetConfig(s.taskbarWidgetEnabled, s.taskbarWidgetSpecsMode, s.taskbarWidgetAccent);
        ApplyWindowGlassBackdrop(st.hwnd, s.glassUiBackdrop && s.themeId != 2 && s.themeId != 10,
                                 RGB(14, 18, 28), s.themeId == 5 ? 165 : 192);
        break;
    }
    case NexusUI::ActionId::ApplyIslandNow: {
        DynamicIslandConfig ic = BuildIslandCfgFromData(st.ui.Settings());
        ApplyDynamicIslandConfig(ic);
        st.ui.SetIslandRuntimeState(IsDynamicIslandManuallyHidden(), IsDynamicIslandLineCollapsed());
        break;
    }
    case NexusUI::ActionId::ToggleIslandVisibilityNow: {
        if (!st.ui.Settings().islandEnabled) {
            st.ui.MutableSettings().islandEnabled = true;
            SetDynamicIslandManuallyHidden(false);
            ApplyDynamicIslandConfig(BuildIslandCfgFromData(st.ui.Settings()));
            st.ui.SetIslandRuntimeState(false, IsDynamicIslandLineCollapsed());
            st.ui.SetStatusText(L"Остров показан", true);
        } else {
            const bool nextHidden = !IsDynamicIslandManuallyHidden();
            SetDynamicIslandManuallyHidden(nextHidden);
            st.ui.SetIslandRuntimeState(nextHidden, IsDynamicIslandLineCollapsed());
            st.ui.SetStatusText(nextHidden ? L"Остров скрыт" : L"Остров показан", false);
        }
        break;
    }
    case NexusUI::ActionId::ToggleIslandLineNow: {
        ToggleDynamicIslandLineMode();
        st.ui.SetIslandRuntimeState(false, !IsDynamicIslandLineCollapsed());
        break;
    }
    case NexusUI::ActionId::OpenNotifStatsPage: {
        SyncPhoneTransferUi(st);
        st.ui.SetPage(AppPage::NotifStats);
        break;
    }
    case NexusUI::ActionId::ClearNotifStatsNow: {
        ClearIslandNotifStats();
        SyncPhoneTransferUi(st);
        st.ui.SetStatusText(L"Статистика уведомлений очищена ✓", false);
        break;
    }
    case NexusUI::ActionId::SearchWeatherCityNow: {
        std::wstring q = st.ui.Settings().weatherSearchQuery;
        if (q.size() < 2) q = st.ui.Settings().weatherCity;
        auto found = SearchWeatherCities(q);
        if (!found.empty()) {
            auto& ms = st.ui.MutableSettings();
            ms.weatherCity = found[0].city;
            ms.weatherLat = found[0].lat;
            ms.weatherLon = found[0].lon;
            ms.weatherSearchQuery = found[0].city;
            ms.weatherCityChosen = true;
            WriteSetting(L"weatherCityChosen", L"1");
            SetWeatherLocation(ms.weatherCity, ms.weatherLat, ms.weatherLon);
            FestiveConfig fc = BuildFestiveCfgFromData(ms, GetFestiveConfigSnapshot());
            SaveFestiveConfigToApp(fc);
            ApplyFestiveConfig(fc);
            ApplyDynamicIslandConfig(BuildIslandCfgFromData(ms));
            std::wstring info = found[0].city + (found[0].region.empty() ? L"" : (L" (" + found[0].region + L")"));
            st.ui.SetWeatherSearchInfo(info);
            st.ui.SetStatusText(L"Город выбран: " + found[0].city + L" ✓", false);
        } else {
            st.ui.SetWeatherSearchInfo(L"Город не найден — уточните название");
            st.ui.SetStatusText(L"Город не найден", true);
        }
        break;
    }
    case NexusUI::ActionId::RefreshWeatherNow:
        SetWeatherLocation(st.ui.Settings().weatherCity, st.ui.Settings().weatherLat, st.ui.Settings().weatherLon);
        RefreshWeatherNow();
        st.ui.SetStatusText(L"Погода обновляется...", false);
        break;
    case NexusUI::ActionId::AddFolderWidgetFile: {
        std::wstring picked = BrowseFileDialog(st.hwnd, L"All Files (*.*)\0*.*\0", L"Добавить файл/ярлык на стол");
        if (!picked.empty()) {
            auto& ms = st.ui.MutableSettings();
            if (!ms.folderItems.empty()) ms.folderItems += L";";
            ms.folderItems += picked;
            ms.folderWidgetEnabled = true;
            ApplyFestiveConfig(BuildFestiveCfgFromData(ms, GetFestiveConfigSnapshot()));
            st.ui.SetStatusText(L"Файл добавлен в папку", true);
        }
        break;
    }
    case NexusUI::ActionId::OrganizeDesktopFolders: {
        int moved = OrganizeDesktopFoldersNow();
        auto& ms = st.ui.MutableSettings();
        ms.folderWidgetEnabled = true;
        ms.widgetWinDVisible = true;
        ApplyFestiveConfig(BuildFestiveCfgFromData(ms, GetFestiveConfigSnapshot()));
        SaveFestiveConfigToApp(GetFestiveConfigSnapshot());
        if (moved > 0) {
            st.ui.SetStatusText(L"Разложено ярлыков: " + std::to_wstring(moved) + L" ✓", true);
        } else {
            int total = GetOrganizedDesktopCount();
            st.ui.SetStatusText(total > 0 ? (L"Уже разложено: " + std::to_wstring(total)) : L"Новых ярлыков не найдено", false);
        }
        break;
    }
    case NexusUI::ActionId::RestoreDesktopFolders: {
        int restored = RestoreDesktopFoldersNow();
        ApplyFestiveConfig(BuildFestiveCfgFromData(st.ui.Settings(), GetFestiveConfigSnapshot()));
        SaveFestiveConfigToApp(GetFestiveConfigSnapshot());
        st.ui.SetStatusText(restored > 0 ? (L"Возвращено на стол: " + std::to_wstring(restored) + L" ✓") : L"Папки уже пусты", false);
        break;
    }
    case NexusUI::ActionId::TriggerSnowplowNow:
        TriggerSnowplowNow();
        break;
    case NexusUI::ActionId::ClearSnowNow:
        ClearAllSnowNow();
        break;
    case NexusUI::ActionId::ResetNyWidgetPos:
        ResetDesktopWidgetPosition();
        break;
    case NexusUI::ActionId::PlayNyMusic:
        AppPlayNewYearMusic(18);
        st.ui.SetNyMusicPlaying(true);
        break;
    case NexusUI::ActionId::StopNyMusic:
        AppStopNewYearMusic();
        st.ui.SetNyMusicPlaying(false);
        break;
    case NexusUI::ActionId::ApplyNyCombo: {
        auto& ms = st.ui.MutableSettings();
        ms.themeId = 7;
        ms.taskbarStyle = L"newyear";
        ms.festivePreset = L"winter_vibe";
        ms.snowEnabled = true;
        ms.windowSnowEnabled = true;
        ms.taskbarSnowEnabled = true;
        ms.snowplowEnabled = true;
        ms.snowDensity = 1;
        ms.snowSpeedPct = 95;
        ms.snowFps = 60;
        ms.garlandMode = 4;
        ms.garlandBrightness = 1;
        ms.nyWidgetEnabled = true;
        ms.nyWidgetContent = 1;
        ms.nyWidgetStyle = 1;
        ms.nyWidgetOpacity = 35;
        ms.nyWidgetScale = 1;
        ms.nyWidgetAccent = 0;

        st.ui.SetTheme(7);
        g_theme.store(7);
        st.lastTheme = 7;
        if (g_overlayWnd) PostMessageW(g_overlayWnd, WM_APP + 30, 7, 0);
        SetTaskbarAppearanceConfig(ms.taskbarStyle, ms.taskbarOpacity, ms.taskbarDynamic, ms.taskbarFollowTheme);
        ApplyFestiveConfig(BuildFestiveCfgFromData(ms, GetFestiveConfigSnapshot()));
        SaveSettingsFromUI(st.ui);
        st.ui.SetStatusText(L"Новогодний режим включён \u2744", false);
        break;
    }
    case NexusUI::ActionId::RestartExplorer:
        RunCommandHidden(L"cmd /c taskkill /f /im explorer.exe >nul 2>&1 & start explorer.exe");
        st.ui.SetStatusText(L"Проводник перезапущен \u2713", false);
        break;
    case NexusUI::ActionId::ToggleTaskbarAutoHideNow:
        SetWindowsTaskbarAutoHide(st.ui.Settings().taskbarAutoHide);
        break;
    case NexusUI::ActionId::ToggleTaskbarAlignNow:
        if (IsWindows11OrGreaterOS()) {
            SetWin11TaskbarAlignCenter(st.ui.Settings().taskbarAlignCenter);
        } else {
            st.ui.SetStatusText(L"Доступно только в Win 11", true);
        }
        break;
    case NexusUI::ActionId::ApplyStretchNow: {
        const int m = std::clamp(st.ui.Settings().stretchCompMode, 0, 2);
        WriteSetting(L"stretchCompMode", std::to_wstring(m));
        InvalidateDisplayStretchCache();
        if (st.hwnd && IsWindow(st.hwnd)) {
            HMONITOR mon = MonitorFromWindow(st.hwnd, MONITOR_DEFAULTTONEAREST);
            DisplayStretchInfo dsi = GetDisplayStretchInfo(mon, m);
            MONITORINFO mi{sizeof(mi)};
            RECT wa{0, 0, dsi.pxW, dsi.pxH};
            if (mon && GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
            const int maxW = std::max<int>(480, (wa.right - wa.left) - 24);
            const int maxH = std::max<int>(420, (wa.bottom - wa.top) - 24);
            float rw = 980.0f * dsi.dpiScale * dsi.compScaleX;
            float rh = 820.0f * dsi.dpiScale;
            float fit = std::min(1.0f, std::min(static_cast<float>(maxW) / rw, static_cast<float>(maxH) / rh));
            const int nw = std::max(460, static_cast<int>(std::lround(rw * fit)));
            const int nh = std::max(400, static_cast<int>(std::lround(rh * fit)));
            const int nx = wa.left + ((wa.right - wa.left) - nw) / 2;
            const int ny = wa.top + ((wa.bottom - wa.top) - nh) / 2;
            SetWindowPos(st.hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(st.hwnd, nullptr, FALSE);
        }
        ApplyDynamicIslandConfig(BuildIslandCfgFromData(st.ui.Settings()));
        SetTaskbarWidgetConfig(st.ui.Settings().taskbarWidgetEnabled, st.ui.Settings().taskbarWidgetSpecsMode, st.ui.Settings().taskbarWidgetAccent);
        ApplyFestiveConfig(BuildFestiveCfgFromData(st.ui.Settings(), GetFestiveConfigSnapshot()));
        break;
    }
    case NexusUI::ActionId::ToggleNvidiaStretchRes: {
        HMONITOR mon = st.hwnd ? MonitorFromWindow(st.hwnd, MONITOR_DEFAULTTONEAREST)
                               : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        bool now1440 = false;
        std::wstring msg;
        const bool ok = ToggleStretched1440Display(mon, now1440, msg);
        if (ok) {
            HandleAction(st, NexusUI::ActionId::ApplyStretchNow);
        }
        st.ui.SetStatusText(msg, !ok);
        break;
    }
    default:
        break;
    }
}

void HandleDropFiles(SettingsWindowState& st, HDROP drop) {
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
    if (st.ui.CurrentPage() == AppPage::Settings && st.ui.ActiveTab() == 2) {
        int queued = 0;
        for (UINT idx = 0; idx < count; ++idx) {
            wchar_t path[MAX_PATH]{};
            if (DragQueryFileW(drop, idx, path, MAX_PATH)) {
                DWORD attr = GetFileAttributesW(path);
                if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    if (SendFileToPhone(path)) ++queued;
                }
            }
        }
        SyncPhoneTransferUi(st);
        st.ui.SetStatusText(queued > 0 ? (L"Отправка на телефон: " + std::to_wstring(queued) + L" файл(ов)") : L"Подключите телефон в Wi-Fi", false);
        DragFinish(drop);
        return;
    }
    wchar_t path[MAX_PATH]{};
    if (DragQueryFileW(drop, 0, path, MAX_PATH)) {
        std::wstring pth = path;
        std::wstring lower = ToLower(pth);
        auto endsWith = [&](const wchar_t* ext) {
            size_t len = wcslen(ext);
            return lower.size() >= len && lower.rfind(ext) == lower.size() - len;
        };
        if (endsWith(L".wav") || endsWith(L".mp3") || endsWith(L".mp4")) {
            st.ui.MutableSettings().switchSound = pth;
            st.ui.MutableSettings().switchSoundEnabled = true;
            st.ui.SetActiveTab(0);
            st.ui.SetStatusText(L"Звук добавлен", true);
        } else {
            DWORD attr = GetFileAttributesW(pth.c_str());
            const bool isDir = (attr != INVALID_FILE_ATTRIBUTES) && (attr & FILE_ATTRIBUTE_DIRECTORY);
            if (isDir || endsWith(L".zip") || endsWith(L".rar") || endsWith(L".7z")) {
                st.ui.SetPage(AppPage::CursorsPage);
                if (ImportCursorPack(st, pth)) {
                    MessageBoxW(st.hwnd,
                                (L"Набор курсоров получен и применён:\n" + pth).c_str(),
                                L"NexusFlow — Курсоры", MB_OK | MB_ICONINFORMATION);
                }
            }
        }
    }
    DragFinish(drop);
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    SettingsWindowState& st = g_state;
    switch (msg) {
    case WM_CREATE:
        st.hwnd = hwnd;
        st.ui.Initialize(hwnd);
        st.ui.SetActionCallback([&st](NexusUI::ActionId id) { HandleAction(st, id); });
        LoadSettingsIntoUI(st);
        if (g_openAboutOnStart.exchange(false)) {
            st.ui.SetPage(AppPage::About);
        }
        if (st.ui.Settings().nyMusicOnStart) {
            AppPlayNewYearMusic(18);
            st.ui.SetNyMusicPlaying(true);
        }
        st.lastTheme = st.ui.ThemeId();
        ApplySmoothWindowCorners(hwnd);
        ApplyWindowGlassBackdrop(hwnd, st.ui.Settings().glassUiBackdrop && st.lastTheme != 2 && st.lastTheme != 10,
                                 RGB(14, 18, 28), st.lastTheme == 5 ? 165 : 192);
        SetTimer(hwnd, kCaretTimerId, kCaretTimerMs, nullptr);
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_TIMER:
        if (wp == kAnimTimerId) {
            ULONGLONG now = GetTickCount64();
            float dt = std::clamp(static_cast<float>(now - st.lastTickMs) / 1000.0f, 0.004f, 0.05f);
            st.lastTickMs = now;
            if (!st.ui.TickAnimations(dt)) {
                StopAnimTimer(st);
            }
            return 0;
        }
        if (wp == kCaretTimerId) {
            int curTheme = g_theme.load();
            if (curTheme != st.lastTheme) {
                st.lastTheme = curTheme;
                st.ui.SetTheme(curTheme);
                ApplyWindowGlassBackdrop(hwnd, st.ui.Settings().glassUiBackdrop && curTheme != 2 && curTheme != 10,
                                         RGB(14, 18, 28), curTheme == 5 ? 165 : 192);
            } else if (st.ui.CurrentPage() == AppPage::Memory) {
                UpdateMemoryStats(st);
            } else if (st.ui.CurrentPage() == AppPage::Settings && st.ui.ActiveTab() == 1) {
                bool liveSpecs = IsTaskbarWidgetSpecsMode();
                if (st.ui.Settings().taskbarWidgetSpecsMode != liveSpecs) {
                    st.ui.MutableSettings().taskbarWidgetSpecsMode = liveSpecs;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                auto devs = GetBatteryDevicesSnapshot();
                auto sp = GetPcSpecsSnapshot();
                std::wstring sum;
                if (devs.empty()) {
                    sum = L"Устройств с батареей не найдено";
                } else {
                    for (size_t i = 0; i < devs.size() && i < 3; ++i) {
                        if (!sum.empty()) sum += L" · ";
                        sum += devs[i].name + L" " + std::to_wstring(devs[i].capacity) + L"%";
                    }
                }
                wchar_t pcBuf[96]{};
                _snwprintf_s(pcBuf, _TRUNCATE, L" · ПК: CPU %d%%, RAM %.1f GB%s",
                             sp.cpuPercent, sp.ramUsedGb,
                             sp.tempCelsius > 0 ? (L", " + std::to_wstring(sp.tempCelsius) + L"°").c_str() : L"");
                sum += pcBuf;
                st.ui.SetTaskbarWidgetSummary(sum);
            } else if ((st.ui.CurrentPage() == AppPage::Settings && st.ui.ActiveTab() == 2) ||
                       st.ui.CurrentPage() == AppPage::NotifStats) {
                SyncPhoneTransferUi(st);
                if (st.ui.HasFocusedInput()) InvalidateRect(hwnd, nullptr, FALSE);
            } else if (st.ui.HasFocusedInput()) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            PollSettingsDiffToIsland(st);
        }
        return 0;

    case WM_DISPLAYCHANGE:
        InvalidateDisplayStretchCache();
        HandleAction(st, NexusUI::ActionId::ApplyStretchNow);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_SHOWWINDOW:
        if (wp) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_SIZE: {
        const UINT w = LOWORD(lp);
        const UINT h = HIWORD(lp);
        if (wp != SIZE_MINIMIZED) {
            st.ui.Resize(w, h);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        st.ui.OnPaint();
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            if (st.ui.IsPointOverInput(pt.x, pt.y)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            if (st.ui.IsPointOverClickable(pt.x, pt.y)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_MOUSEMOVE: {
        st.ui.OnMouseMove(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (st.ui.DraggingSliderKind() == 1) {
            g_switchSoundVolume.store(st.ui.Settings().switchSoundVolume);
        } else if (st.ui.DraggingSliderKind() == 2) {
            const auto& s = st.ui.Settings();
            SetTaskbarAppearanceConfig(s.taskbarStyle, s.taskbarOpacity, s.taskbarDynamic, s.taskbarFollowTheme);
        } else if (st.ui.DraggingSliderKind() == 3 || st.ui.DraggingSliderKind() == 4 || st.ui.DraggingSliderKind() == 5) {
            ApplyFestiveConfig(BuildFestiveCfgFromData(st.ui.Settings(), GetFestiveConfigSnapshot()));
        } else if (st.ui.DraggingSliderKind() >= 6 && st.ui.DraggingSliderKind() <= 8) {
            ApplyDynamicIslandConfig(BuildIslandCfgFromData(st.ui.Settings()));
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        st.ui.OnMouseMove(-1, -1);
        return 0;

    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        const int mx = GET_X_LPARAM(lp);
        const int my = GET_Y_LPARAM(lp);

        switch (st.ui.HitTestHeader(mx, my)) {
        case NexusUI::HeaderAction::Close:
            StopAnimTimer(st);
            KillTimer(hwnd, kCaretTimerId);
            AppStopNewYearMusic();
            st.ui.SetNyMusicPlaying(false);
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case NexusUI::HeaderAction::Exit:
            HandleAction(st, NexusUI::ActionId::Exit);
            return 0;
        case NexusUI::HeaderAction::About:
            st.ui.SetPage(st.ui.CurrentPage() == AppPage::About ? AppPage::Settings : AppPage::About);
            return 0;
        case NexusUI::HeaderAction::Devs:
            st.ui.SetPage(st.ui.CurrentPage() == AppPage::Devs ? AppPage::Settings : AppPage::Devs);
            return 0;
        case NexusUI::HeaderAction::Memory:
            if (st.ui.CurrentPage() == AppPage::Memory) {
                st.ui.SetPage(AppPage::Settings);
            } else {
                UpdateMemoryStats(st);
                st.ui.SetPage(AppPage::Memory);
            }
            return 0;
        default:
            break;
        }

        RECT cl{};
        GetClientRect(hwnd, &cl);
        const float hdrLimit = 104.0f * (static_cast<float>(std::max<LONG>(1, cl.bottom - cl.top)) / 820.0f);
        if (static_cast<float>(my) < hdrLimit) {
            ReleaseCapture();
            SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }

        const int prevTheme = st.ui.ThemeId();
        st.ui.OnMouseClick(mx, my);
        if (st.ui.IsDraggingSlider()) {
            g_switchSoundVolume.store(st.ui.Settings().switchSoundVolume);
            SetCapture(hwnd);
        }
        if (st.ui.IsAnimating()) EnsureAnimTimer(st);

        if (st.ui.ThemeId() != prevTheme) {
            const int themeId = st.ui.ThemeId();
            g_theme.store(themeId);
            NexusTheme::g_activeThemeId.store(themeId, std::memory_order_relaxed);
            st.lastTheme = themeId;
            const auto& s = st.ui.Settings();
            ApplyWindowGlassBackdrop(hwnd, s.glassUiBackdrop && themeId != 2 && themeId != 10,
                                     RGB(14, 18, 28), themeId == 5 ? 165 : 192);
            ApplyDynamicIslandConfig(BuildIslandCfgFromData(s));
            SetTaskbarAppearanceConfig(s.taskbarStyle, s.taskbarOpacity, s.taskbarDynamic, s.taskbarFollowTheme);
            SetTaskbarWidgetConfig(s.taskbarWidgetEnabled, s.taskbarWidgetSpecsMode, s.taskbarWidgetAccent);
            ApplyFestiveConfig(BuildFestiveCfgFromData(s, GetFestiveConfigSnapshot()));
            if (g_overlayWnd) PostMessageW(g_overlayWnd, WM_APP + 30, static_cast<WPARAM>(themeId), 0);
        }
        PollSettingsDiffToIsland(st);
        return 0;
    }

    case WM_LBUTTONUP:
        if (st.ui.IsDraggingSlider()) {
            ReleaseCapture();
            st.ui.OnMouseUp(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            g_switchSoundVolume.store(st.ui.Settings().switchSoundVolume);
            PollSettingsDiffToIsland(st);
        }
        return 0;

    case WM_CAPTURECHANGED:
        if (st.ui.IsDraggingSlider()) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            st.ui.OnMouseUp(pt.x, pt.y);
            g_switchSoundVolume.store(st.ui.Settings().switchSoundVolume);
        }
        return 0;

    case WM_MOUSEWHEEL:
        st.ui.OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wp));
        if (st.ui.IsAnimating()) EnsureAnimTimer(st);
        return 0;

    case WM_CHAR:
        st.ui.OnChar(static_cast<wchar_t>(wp));
        return 0;

    case WM_KEYDOWN:
        if (!st.ui.OnKeyDown(wp) && wp == VK_ESCAPE) {
            StopAnimTimer(st);
            KillTimer(hwnd, kCaretTimerId);
            AppStopNewYearMusic();
            st.ui.SetNyMusicPlaying(false);
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;

    case WM_DROPFILES:
        HandleDropFiles(st, reinterpret_cast<HDROP>(wp));
        return 0;

    case WM_CLOSE:
        StopAnimTimer(st);
        KillTimer(hwnd, kCaretTimerId);
        AppStopNewYearMusic();
        st.ui.SetNyMusicPlaying(false);
        st.ui.ReleaseGpuResources();
        ShowWindow(hwnd, SW_HIDE);
        EmptyWorkingSet(GetCurrentProcess());
        return 0;

    case WM_DESTROY:
        StopAnimTimer(st);
        AppStopNewYearMusic();
        KillTimer(hwnd, kCaretTimerId);
        st.ui.Shutdown();
        st.hwnd = nullptr;
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void EnsureClass(HINSTANCE instance) {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kSettingsClass;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&wc);
    registered = true;
}

} // namespace

void ShowSettingsWindow(HINSTANCE instance, HWND owner, int initialTab, bool openTaskbarEditor) {
    if (g_state.hwnd && IsWindow(g_state.hwnd)) {
        LoadSettingsIntoUI(g_state);
        if (openTaskbarEditor) g_state.ui.SetPage(AppPage::TaskbarEditor);
        else if (initialTab >= 0) g_state.ui.SetActiveTab(initialTab);
        ShowWindow(g_state.hwnd, SW_SHOWNORMAL);
        ShowWindow(g_state.hwnd, SW_RESTORE);
        SetTimer(g_state.hwnd, kCaretTimerId, kCaretTimerMs, nullptr);
        SetForegroundWindow(g_state.hwnd);
        InvalidateRect(g_state.hwnd, nullptr, FALSE);
        UpdateWindow(g_state.hwnd);
        if (g_state.ui.Settings().nyMusicOnStart) {
            AppPlayNewYearMusic(18);
            g_state.ui.SetNyMusicPlaying(true);
        }
        return;
    }
    g_state.instance = instance;
    g_state.owner = owner;
    EnsureClass(instance);

    DWORD style = WS_POPUP | WS_MINIMIZEBOX;
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (owner && IsWindow(owner)) mon = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
    DisplayStretchInfo dsi = GetDisplayStretchInfo(mon);
    MONITORINFO mi{sizeof(mi)};
    RECT wa{0, 0, dsi.pxW, dsi.pxH};
    if (mon && GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
    const int maxW = std::max<int>(480, (wa.right - wa.left) - 24);
    const int maxH = std::max<int>(420, (wa.bottom - wa.top) - 24);
    const float rw = 980.0f * dsi.dpiScale * dsi.compScaleX;
    const float rh = 820.0f * dsi.dpiScale;
    const float fit = std::min(1.0f, std::min(static_cast<float>(maxW) / rw, static_cast<float>(maxH) / rh));
    const int w = std::max(460, static_cast<int>(std::lround(rw * fit)));
    const int h = std::max(400, static_cast<int>(std::lround(rh * fit)));
    const int x = wa.left + ((wa.right - wa.left) - w) / 2;
    const int y = wa.top + ((wa.bottom - wa.top) - h) / 2;

    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_ACCEPTFILES, kSettingsClass,
                                L"NexusFlow Settings", style, x, y, w, h,
                                owner, nullptr, instance, nullptr);
    if (!hwnd) return;
    if (openTaskbarEditor) g_state.ui.SetPage(AppPage::TaskbarEditor);
    else if (initialTab >= 0) g_state.ui.SetActiveTab(initialTab);
    ShowWindow(hwnd, SW_SHOWNORMAL);
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}

void NotifySettingsThemeChanged() {
    if (g_state.hwnd && IsWindow(g_state.hwnd)) {
        InvalidateRect(g_state.hwnd, nullptr, FALSE);
    }
}
