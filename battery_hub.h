#pragma once
#include <functional>
#include <string>
#include <vector>

enum class BatteryDeviceKind {
    Unknown = 0,
    Mouse,
    Keyboard,
    Headset,
    Controller,
    Laptop
};

struct BatteryDeviceInfo {
    std::wstring id;
    std::wstring name;
    BatteryDeviceKind kind = BatteryDeviceKind::Unknown;
    int capacity = -1;     // 0..100
    bool charging = false;
    bool online = true;
    std::wstring source;   // PnP / BLE / HID / XInput / System
};

struct PcSpecsInfo {
    int cpuPercent = 0;      // 0..100
    int gpuPercent = -1;     // 0..100 or -1 if unavailable
    float ramUsedGb = 0.0f;  // Used RAM in GB
    float ramTotalGb = 0.0f; // Total RAM in GB
    int cpuTempCelsius = -1; // CPU / thermal zone temp in C (>65C alert)
    int gpuTempCelsius = -1; // GPU temp in C (>70C alert)
    int tempCelsius = -1;    // Combined display temp in C
    float gpuVramUsedGb = -1.0f;
    float gpuVramTotalGb = -1.0f;
    int gpuPowerW = -1;
    int gpuPowerPct = -1;
    int gpuFanRpm = -1;
    int gpuFanPct = -1;
    std::wstring gpuName;
};

using BatteryNotifyCallback = std::function<void(const std::wstring& title, const std::wstring& body, bool isLow)>;

void StartBatteryAndSpecsMonitor();
void StopBatteryAndSpecsMonitor();
void ForceRefreshBatteryDevices();
void SetSpecsFastPolling(bool active);
void SetSpecsPollingConfig(int intervalMs, bool needGpu, bool needTemp, bool needBatteries);
void SetBatteryNotificationsEnabled(bool enabled);
void SetBatteryNotifyCallback(BatteryNotifyCallback cb);
void TriggerAlertDemo(int mode); // 0=off, 1=low battery, 2=CPU/GPU overheat
std::vector<BatteryDeviceInfo> GetBatteryDevicesSnapshot();
PcSpecsInfo GetPcSpecsSnapshot();
