#pragma once
#include <windows.h>
#include <string>

// Starts the dedicated WH_MOUSE_LL + UIAutomation + WASAPI taskbar volume monitor.
void StartTaskbarVolumeMonitor(HINSTANCE instance);
void StopTaskbarVolumeMonitor();

// Enables/disables taskbar wheel volume at runtime (synced with config.ini).
void SetTaskbarWheelVolumeEnabled(bool enabled);

// Displays a translucent layered OSD indicator for the changed app volume [0..1].
void ShowVolumeOSD(float volume, const std::wstring& appName = L"");
// 0 = Auto (Windows 11), 1 = Light Win 11, 2 = Dark Win 11
void SetVolumeOsdTheme(int mode);

// Taskbar styling & Windows 10/11 integration:
// style: L"default", L"clear", L"blur", L"acrylic", L"opaque", L"newyear", L"nothing", L"theme", L"docklike", L"tiles", L"bubbles"
void SetTaskbarAppearanceConfig(const std::wstring& style, int opacityPct, bool dynamicOnMaximized, bool followTheme = true);
bool GetWindowsTaskbarAutoHide();
void SetWindowsTaskbarAutoHide(bool autoHide);
bool IsWindows11OrGreaterOS();
bool GetWin11TaskbarAlignCenter();
void SetWin11TaskbarAlignCenter(bool center);
