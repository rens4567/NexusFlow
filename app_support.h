#pragma once
#include <windows.h>
#include <string>

std::wstring AppDataDir();
std::wstring AppConfigPath();
std::wstring AppStatePath();
int AppGetIntSetting(const wchar_t* key);
std::wstring AppGetStringSetting(const wchar_t* key, const wchar_t* def = L"");
void AppSetStringSetting(const wchar_t* key, const std::wstring& value);
void AppPlaySwitchSound(HMODULE mod, const std::wstring& spec, int volumePercent = 100);
void AppPlayMuteSound(int volumePercent = 85);
void AppPlayNewYearMusic(int volumePercent = 45);
void AppStopNewYearMusic();
struct DisplayStretchInfo {
    int pxW = 1920;
    int pxH = 1080;
    float dpiScale = 1.0f;
    float logicalAspect = 16.0f / 9.0f;
    float physicalAspect = 16.0f / 9.0f;
    float stretchX = 1.0f;    // e.g. ~1.333 on 1440x1080 stretched to 16:9
    float compScaleX = 1.0f;  // e.g. 0.75 on 1440x1080 stretched to 16:9
    bool isStretched = false;
    bool isNarrow = false;
};

DisplayStretchInfo GetDisplayStretchInfo(HMONITOR mon = nullptr, int overrideMode = -1);
void InvalidateDisplayStretchCache();
bool ToggleStretched1440Display(HMONITOR mon, bool& outNowStretched, std::wstring& outStatus);

void AppLog(const wchar_t* format, ...);

class AppStringSetting {
    std::wstring value_;
public:
    explicit AppStringSetting(std::wstring value) : value_(std::move(value)) {}
    static AppStringSetting make(const wchar_t* key, int index = -1);
    const wchar_t* get() const { return value_.c_str(); }
    operator const wchar_t*() const { return value_.c_str(); }
};
