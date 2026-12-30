#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

struct FestiveConfig {
    std::wstring preset = L"winter_vibe"; // winter_vibe, holiday, quiet_night, off, custom
    bool snowEnabled = true;
    bool snowDesktopOnly = true; // Не показывать снег поверх окон программ
    bool windowSnowEnabled = true;
    bool taskbarSnowEnabled = true;
    bool snowplowEnabled = true;
    int snowplowSkin = 0;         // 0=Дефолт, 1=Coca-Cola, 2=Fortnite
    int snowDensity = 1;       // 0=Лёгкий, 1=Средний, 2=Метель
    int snowSpeedPct = 95;     // 15..200
    int snowFps = 30;          // 10..120 FPS
    int garlandMode = 1;       // 0=Выкл .. 6=Спокойное свечение
    int garlandBrightness = 1; // 0=Мягкая, 1=Обычная, 2=Яркая
    bool garlandOverApps = false; // Показывать гирлянду поверх программ
    bool treeEnabled = true;      // Новогодняя ёлка на рабочем столе
    bool treeDecorEnabled = true; // Игрушки, гирлянда, звезда и подарки на ёлке
    int treeSide = 0;             // 0=Слева, 1=Справа
    int treeScale = 1;            // 0=Компакт, 1=Обычная, 2=Крупная
    bool snowmanEnabled = true;   // Снеговики на рабочем столе
    int snowmanCount = 1;         // 1..3
    int snowmanScale = 1;         // 0=Компакт, 1=Обычный, 2=Крупный
    bool snowmanWalk = true;      // Прогулки и игра в снежки
    bool nyWidgetEnabled = true;
    int nyWidgetContent = 1;   // 0=До НГ, 1=До НГ + время/дата, 2=До НГ + убрано снега, 3=Компакт
    int nyWidgetStyle = 1;     // 0=Прозрачный, 1=Морозный лёд, 2=Акрил, 3=Плотный
    int nyWidgetOpacity = 35;  // 0..100
    int nyWidgetScale = 1;     // 0=Компакт, 1=Обычный, 2=Крупный
    int nyWidgetAccent = 0;    // 0=Лёд, 1=Золото, 2=Ель, 3=Неон
    bool nyWidgetLocked = false;
    int nyWidgetX = -1;
    int nyWidgetY = -1;
    int countdownShape = 0;    // 0=Полный (2x1), 1=Плитка (1x1)
    std::wstring countdownName;
    std::wstring countdownDate;  // YYYY-MM-DD (empty = Новый год)
    std::wstring countdownStart; // YYYY-MM-DD
    bool pcWidgetEnabled = false;
    int pcWidgetX = -1;
    int pcWidgetY = -1;
    int pcShape = 0;           // 0=Полный (2x1), 1=Кольцо (1x1)
    bool batWidgetEnabled = false;
    int batWidgetX = -1;
    int batWidgetY = -1;
    bool mediaWidgetEnabled = false;
    int mediaWidgetX = -1;
    int mediaWidgetY = -1;

    // Liquid Glass widget enhancements + 6 new desktop widgets
    bool widgetJellyFx = true;
    bool widgetWinDVisible = true;
    bool clipWidgetEnabled = false;
    bool clipWidgetMask = false;
    int clipWidgetX = -1;
    int clipWidgetY = -1;
    int clipShape = 0;         // 0=Полный (2x1), 1=Высокий (2x2)
    bool netWidgetEnabled = false;
    int netWidgetX = -1;
    int netWidgetY = -1;
    int netShape = 0;          // 0=С графиком (2x1), 1=Только цифры (1x1)
    bool weatherWidgetEnabled = false;
    int weatherWidgetX = -1;
    int weatherWidgetY = -1;
    int weatherShape = 0;      // 0=Полный (2x2), 1=Компакт (2x1)
    std::wstring weatherCity = L"Москва";
    double weatherLat = 55.7558;
    double weatherLon = 37.6173;
    bool sysWidgetEnabled = false;
    int sysWidgetX = -1;
    int sysWidgetY = -1;
    bool folderWidgetEnabled = false;
    int folderWidgetX = -1;
    int folderWidgetY = -1;
    int folderExtraX[3] = {-1, -1, -1};
    int folderExtraY[3] = {-1, -1, -1};
    int folderGridIdx = 1;           // 0=(1x1), 1=(2x1), 2=(2x2), 3=(3x1), 4=(3x2), 5=(4x1), 6=(4x2)
    bool folderShowLabels = true;    // Подписи под значками
    bool folderTakeFromDesktop = true; // Со стола — переносить в папку
    std::wstring folderItems;
    bool quickWidgetEnabled = false;
    int quickWidgetX = -1;
    int quickWidgetY = -1;
};

void StartFestiveFx(HINSTANCE instance, HWND controlHwnd);
void StopFestiveFx();
void ApplyFestiveConfig(const FestiveConfig& cfg);
FestiveConfig GetFestiveConfigSnapshot();
void ApplyFestivePreset(FestiveConfig& cfg, const std::wstring& presetKey);
FestiveConfig LoadFestiveConfigFromApp();
void SaveFestiveConfigToApp(const FestiveConfig& cfg);
void TriggerSnowplowNow();
void ClearAllSnowNow();
void ResetDesktopWidgetPosition();
uint64_t GetFestiveSnowSweptCount();
int OrganizeDesktopFoldersNow();
int RestoreDesktopFoldersNow();
int GetOrganizedDesktopCount();
