#pragma once
#include <windows.h>

bool ChangeAppVolume(HWND hwnd, float delta);

class AudioManager {
public:
    bool AdjustProcessVolume(DWORD processId, int wheelDelta);
};
