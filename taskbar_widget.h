#pragma once
#include <windows.h>
#include <string>

struct TaskbarWidgetItemsConfig {
    bool showCpuPct = true;
    bool showCpuTemp = false;
    bool showGpuPct = true;
    bool showGpuTemp = false;
    bool showRam = true;
    bool showMaxTemp = true;
    bool showBatteriesInSpecs = false;
    int ramFormat = 0;    // 0=used (5.5 GB), 1=used/total (5.5/16 GB), 2=percent
    int pollRateMode = 1; // 0=2000ms (Эконом), 1=1000ms (Обычный), 2=500ms (Быстрый)
    std::wstring preset = L"all";
};

void StartTaskbarWidget(HINSTANCE instance, HWND controlHwnd);
void StopTaskbarWidget();
void SetTaskbarWidgetConfig(bool enabled, bool specsMode, int accentId = -1);
void SetTaskbarWidgetItemsConfig(const TaskbarWidgetItemsConfig& cfg);
bool IsTaskbarWidgetSpecsMode();
