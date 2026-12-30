#pragma once
#include <windows.h>

// Opens (or focuses) the NexusFlow settings window. Safe to call from the tray/control thread.
void ShowSettingsWindow(HINSTANCE instance, HWND owner, int initialTab = -1, bool openTaskbarEditor = false);

// Notifies the settings window that theme changed (optional; window also polls).
void NotifySettingsThemeChanged();
