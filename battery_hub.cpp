#include "battery_hub.h"
#include "app_support.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <setupapi.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
std::wstring LowerStr(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool ContainsI(const std::wstring& hay, const wchar_t* needle) {
    if (!needle || !*needle) return false;
    std::wstring h = LowerStr(hay);
    std::wstring n = LowerStr(needle);
    return h.find(n) != std::wstring::npos;
}

BatteryDeviceKind InferKindFromName(const std::wstring& name, BatteryDeviceKind fallback) {
    if (ContainsI(name, L"mouse") || ContainsI(name, L"deathadder") || ContainsI(name, L"viper") ||
        ContainsI(name, L"basilisk") || ContainsI(name, L"superlight") || ContainsI(name, L"g pro") ||
        ContainsI(name, L"dragonfly") || ContainsI(name, L"attack shark") || ContainsI(name, L"delux") ||
        ContainsI(name, L"vxe") || ContainsI(name, L"kysona") || ContainsI(name, L"aerox") ||
        ContainsI(name, L"rival") || ContainsI(name, L"harpe") || ContainsI(name, L"keris") ||
        ContainsI(name, L"pulsar") || ContainsI(name, L"we ") || ContainsI(name, L"мышь")) {
        return BatteryDeviceKind::Mouse;
    }
    if (ContainsI(name, L"keyboard") || ContainsI(name, L"keychron") || ContainsI(name, L"aula") ||
        ContainsI(name, L"akko") || ContainsI(name, L"azoth") || ContainsI(name, L"falchion") ||
        ContainsI(name, L"k63") || ContainsI(name, L"lingbao") || ContainsI(name, L"k87") ||
        ContainsI(name, L"k98") || ContainsI(name, L"g75") || ContainsI(name, L" клав")) {
        return BatteryDeviceKind::Keyboard;
    }
    if (ContainsI(name, L"headset") || ContainsI(name, L"headphone") || ContainsI(name, L"airpods") ||
        ContainsI(name, L"beats") || ContainsI(name, L"buds") || ContainsI(name, L"arctis") ||
        ContainsI(name, L"barracuda") || ContainsI(name, L"blackshark") || ContainsI(name, L"kraken") ||
        ContainsI(name, L"pulse") || ContainsI(name, L"inzone") || ContainsI(name, L"cloud") ||
        ContainsI(name, L"maxwell") || ContainsI(name, L"penrose") || ContainsI(name, L"misiom") ||
        ContainsI(name, L"g435") || ContainsI(name, L"g535") || ContainsI(name, L"g733") ||
        ContainsI(name, L"pro x") || ContainsI(name, L"науш") || ContainsI(name, L"audio")) {
        return BatteryDeviceKind::Headset;
    }
    if (ContainsI(name, L"controller") || ContainsI(name, L"dualsense") || ContainsI(name, L"dualshock") ||
        ContainsI(name, L"xbox") || ContainsI(name, L"gamepad") || ContainsI(name, L"геймпад") ||
        ContainsI(name, L"flydigi") || ContainsI(name, L"direwolf") || ContainsI(name, L"vader") ||
        ContainsI(name, L"apex") || ContainsI(name, L"8bitdo") || ContainsI(name, L"pro controller") ||
        ContainsI(name, L"joy-con")) {
        return BatteryDeviceKind::Controller;
    }
    return fallback;
}

uint64_t TickNowMs() {
    return GetTickCount64();
}

int InterpolateCurve(int mv, const std::vector<std::pair<int, int>>& pts) {
    if (pts.empty()) return 0;
    if (mv >= pts[0].first) return pts[0].second;
    for (size_t i = 1; i < pts.size(); ++i) {
        if (mv >= pts[i].first) {
            int hiV = pts[i - 1].first, hiP = pts[i - 1].second;
            int loV = pts[i].first, loP = pts[i].second;
            if (hiV == loV) return loP;
            return static_cast<int>(std::lround(loP + ((mv - loV) * double(hiP - loP)) / (hiV - loV)));
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
std::mutex g_batMutex;
std::vector<BatteryDeviceInfo> g_batteries;

std::mutex g_specMutex;
PcSpecsInfo g_specs;

std::atomic<bool> g_stopFlag{false};
std::atomic<bool> g_specsFast{false};
std::atomic<int> g_specsIntervalMs{1000};
std::atomic<bool> g_needGpuSpec{true};
std::atomic<bool> g_needTempSpec{true};
std::atomic<bool> g_needBatteries{true};
std::atomic<bool> g_notifyEnabled{true};
std::atomic<int> g_demoMode{0};
std::atomic<uint64_t> g_demoUntilMs{0};
std::mutex g_notifyCbMtx;
BatteryNotifyCallback g_notifyCb;
HANDLE g_batWakeEvent = nullptr;
HANDLE g_specWakeEvent = nullptr;

void EmitNotification(const std::wstring& title, const std::wstring& body, bool isLow) {
    if (!g_notifyEnabled.load()) return;
    BatteryNotifyCallback cbCopy;
    {
        std::lock_guard<std::mutex> cLock(g_notifyCbMtx);
        cbCopy = g_notifyCb;
    }
    if (cbCopy) cbCopy(title, body, isLow);
}
HANDLE g_batThread = nullptr;
HANDLE g_specThread = nullptr;

// Cache last good HID/wireless readings so momentarily napping mice stay visible while receiver is plugged in
struct CachedReading {
    BatteryDeviceInfo info;
    uint64_t lastSeenAtMs = 0;
};
std::unordered_map<std::wstring, CachedReading> g_hidCache;
std::unordered_map<std::wstring, bool> g_compxMouseCache;

// ---------------------------------------------------------------------------
// 1. PnP Bluetooth & Hands-Free + Container kinds (SystemBatteries.cs port)
// ---------------------------------------------------------------------------
constexpr wchar_t kClassBluetooth[] = L"{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}";
constexpr wchar_t kClassSystem[]    = L"{4d36e97d-e325-11ce-bfc1-08002be10318}";
constexpr wchar_t kClassKeyboard[]  = L"{4d36e96b-e325-11ce-bfc1-08002be10318}";
constexpr wchar_t kClassMouse[]     = L"{4d36e96f-e325-11ce-bfc1-08002be10318}";
constexpr wchar_t kClassHid[]       = L"{745a17a0-74d3-11d0-b6fe-00a0c90f57da}";
constexpr wchar_t kClassXbox[]      = L"{d61ca365-5af4-4486-998b-9db4734c6c3c}";

const DEVPROPKEY kPropBattery = {{0x104EA319, 0x6EE2, 0x4701, {0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5}}, 2};
const DEVPROPKEY kPropConnected = {{0x83DA6326, 0x97A6, 0x4088, {0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29}}, 15};
const DEVPROPKEY kPropName = {{0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}}, 10};
const DEVPROPKEY kPropContainer = {{0x8C7ED206, 0x3F8A, 0x4827, {0xB3, 0xAB, 0xAE, 0x9E, 0x1F, 0xAE, 0xFC, 0x6C}}, 2};

std::vector<std::wstring> CmListIds(const wchar_t* filter, ULONG flags) {
    std::vector<std::wstring> out;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, filter, flags) != CR_SUCCESS || len <= 1) return out;
    std::vector<wchar_t> buf(len, 0);
    if (CM_Get_Device_ID_ListW(filter, buf.data(), len, flags) != CR_SUCCESS) return out;
    const wchar_t* p = buf.data();
    while (*p) {
        out.emplace_back(p);
        p += wcslen(p) + 1;
    }
    return out;
}

bool CmReadProp(DEVINST node, const DEVPROPKEY& key, std::vector<BYTE>& out) {
    DEVPROPTYPE type = 0;
    ULONG sz = 512;
    out.assign(sz, 0);
    CONFIGRET cr = CM_Get_DevNode_PropertyW(node, &key, &type, out.data(), &sz, 0);
    if (cr == CR_BUFFER_SMALL && sz > 0 && sz < 8192) {
        out.assign(sz, 0);
        cr = CM_Get_DevNode_PropertyW(node, &key, &type, out.data(), &sz, 0);
    }
    if (cr != CR_SUCCESS) {
        out.clear();
        return false;
    }
    out.resize(sz);
    return true;
}

std::wstring CmReadText(DEVINST node, const DEVPROPKEY& key) {
    std::vector<BYTE> raw;
    if (!CmReadProp(node, key, raw) || raw.size() < 2) return L"";
    std::wstring s(reinterpret_cast<const wchar_t*>(raw.data()), raw.size() / sizeof(wchar_t));
    while (!s.empty() && s.back() == L'\0') s.pop_back();
    return s;
}

struct GuidLess {
    bool operator()(const GUID& a, const GUID& b) const {
        return memcmp(&a, &b, sizeof(GUID)) < 0;
    }
};

std::map<GUID, int, GuidLess> BuildContainerKinds() {
    std::map<GUID, int, GuidLess> kinds;
    auto scan = [&](const wchar_t* cls, int bit) {
        for (const auto& id : CmListIds(cls, CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT)) {
            DEVINST node = 0;
            if (CM_Locate_DevNodeW(&node, const_cast<wchar_t*>(id.c_str()), 0) != CR_SUCCESS) continue;
            std::vector<BYTE> c;
            if (CmReadProp(node, kPropContainer, c) && c.size() == sizeof(GUID)) {
                GUID g{};
                memcpy(&g, c.data(), sizeof(GUID));
                kinds[g] |= bit;
            }
        }
    };
    scan(kClassKeyboard, 1);
    scan(kClassMouse, 2);
    return kinds;
}

BatteryDeviceKind KindForNode(DEVINST node, const std::map<GUID, int, GuidLess>& kinds, const std::wstring& name) {
    std::vector<BYTE> c;
    if (CmReadProp(node, kPropContainer, c) && c.size() == sizeof(GUID)) {
        GUID g{};
        memcpy(&g, c.data(), sizeof(GUID));
        auto it = kinds.find(g);
        if (it != kinds.end()) {
            if (it->second == 1) return InferKindFromName(name, BatteryDeviceKind::Keyboard);
            if (it->second == 2) return InferKindFromName(name, BatteryDeviceKind::Mouse);
        }
    }
    return InferKindFromName(name, BatteryDeviceKind::Headset);
}

std::wstring ExtractBtMac12(const std::wstring& id) {
    std::wstring up = id;
    for (auto& ch : up) ch = static_cast<wchar_t>(towupper(ch));
    size_t pos = up.find(L"DEV_");
    if (pos == std::wstring::npos) {
        // Also check ...&<12hex>_C...
        size_t amp = up.rfind(L'&');
        if (amp != std::wstring::npos && amp >= 12) {
            std::wstring sub = up.substr(amp - 12, 12);
            bool hex = true;
            for (wchar_t ch : sub) if (!iswxdigit(ch)) { hex = false; break; }
            if (hex) return sub;
        }
        return L"";
    }
    if (pos + 16 > up.size()) return L"";
    std::wstring mac = up.substr(pos + 4, 12);
    for (wchar_t ch : mac) if (!iswxdigit(ch)) return L"";
    return mac;
}

uint64_t Mac12ToU64(const std::wstring& mac) {
    uint64_t val = 0;
    for (wchar_t ch : mac) {
        val <<= 4;
        if (ch >= L'0' && ch <= L'9') val |= (ch - L'0');
        else if (ch >= L'A' && ch <= L'F') val |= (ch - L'A' + 10);
        else if (ch >= L'a' && ch <= L'f') val |= (ch - L'a' + 10);
    }
    return val;
}

void ScanPnPBluetooth(std::vector<BatteryDeviceInfo>& out, std::set<std::wstring>& seenMacs) {
    auto kinds = BuildContainerKinds();
    std::map<std::wstring, DEVINST> btDevByMac;
    std::set<std::wstring> bleNodesWithoutBat;
    std::set<GUID, GuidLess> seenContainers;

    auto recordContainer = [&](DEVINST n) {
        std::vector<BYTE> c;
        if (CmReadProp(n, kPropContainer, c) && c.size() == sizeof(GUID)) {
            GUID g{};
            memcpy(&g, c.data(), sizeof(GUID));
            seenContainers.insert(g);
            return std::pair<bool, GUID>(true, g);
        }
        return std::pair<bool, GUID>(false, GUID{});
    };

    for (const auto& id : CmListIds(kClassBluetooth, CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT)) {
        DEVINST node = 0;
        if (CM_Locate_DevNodeW(&node, const_cast<wchar_t*>(id.c_str()), 0) != CR_SUCCESS) continue;
        std::wstring mac = ExtractBtMac12(id);
        std::vector<BYTE> bat, conn;
        bool hasBat = CmReadProp(node, kPropBattery, bat) && !bat.empty() && bat[0] <= 100;
        bool isConn = !CmReadProp(node, kPropConnected, conn) || conn.empty() || conn[0] != 0;
        if (!mac.empty() && ContainsI(id, L"BTHENUM\\DEV_")) {
            btDevByMac[mac] = node;
        }
        if (hasBat) {
            std::wstring label = CmReadText(node, kPropName);
            if (label.empty()) label = L"Bluetooth Device";
            BatteryDeviceInfo d;
            d.id = L"bt:" + (mac.empty() ? id : mac);
            d.name = label;
            d.kind = KindForNode(node, kinds, label);
            d.capacity = bat[0];
            d.online = isConn;
            d.source = L"PnP";
            if (!mac.empty()) seenMacs.insert(mac);
            recordContainer(node);
            out.push_back(std::move(d));
        } else if (!mac.empty() && (ContainsI(id, L"BTHLE\\DEV_") || ContainsI(id, L"BTHLEDEVICE\\")) &&
                   isConn && !conn.empty() && conn[0] != 0) {
            bleNodesWithoutBat.insert(mac + L"|" + id);
        }
    }

    // Classic Hands-Free service nodes under System class
    for (const auto& id : CmListIds(kClassSystem, CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT)) {
        if (!ContainsI(id, L"BTHENUM\\")) continue;
        DEVINST node = 0;
        if (CM_Locate_DevNodeW(&node, const_cast<wchar_t*>(id.c_str()), 0) != CR_SUCCESS) continue;
        std::vector<BYTE> bat;
        if (!CmReadProp(node, kPropBattery, bat) || bat.empty() || bat[0] > 100) continue;
        std::wstring mac = ExtractBtMac12(id);
        if (mac.empty() || seenMacs.count(mac)) continue;
        auto it = btDevByMac.find(mac);
        if (it == btDevByMac.end()) continue;
        std::vector<BYTE> conn;
        bool isConn = !CmReadProp(it->second, kPropConnected, conn) || conn.empty() || conn[0] != 0;
        std::wstring label = CmReadText(it->second, kPropName);
        if (label.empty()) label = CmReadText(node, kPropName);
        if (label.empty()) label = L"Bluetooth Headset";
        BatteryDeviceInfo d;
        d.id = L"bt:" + mac;
        d.name = label;
        d.kind = KindForNode(it->second, kinds, label);
        d.capacity = bat[0];
        d.online = isConn;
        d.source = L"PnP";
        seenMacs.insert(mac);
        recordContainer(it->second);
        out.push_back(std::move(d));
    }

    // HIDClass / XboxComposite PnP nodes exposing DEVPKEY_Device_BatteryPercentage (e.g., BLE/Xbox/Flydigi controllers)
    for (const wchar_t* cls : {kClassXbox, kClassHid}) {
        for (const auto& id : CmListIds(cls, CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT)) {
            DEVINST node = 0;
            if (CM_Locate_DevNodeW(&node, const_cast<wchar_t*>(id.c_str()), 0) != CR_SUCCESS) continue;
            std::vector<BYTE> bat, conn;
            if (!CmReadProp(node, kPropBattery, bat) || bat.empty() || bat[0] > 100) continue;
            bool isConn = !CmReadProp(node, kPropConnected, conn) || conn.empty() || conn[0] != 0;
            if (!isConn) continue;

            std::wstring mac = ExtractBtMac12(id);
            if (!mac.empty() && seenMacs.count(mac)) continue;

            std::vector<BYTE> cg;
            if (CmReadProp(node, kPropContainer, cg) && cg.size() == sizeof(GUID)) {
                GUID g{};
                memcpy(&g, cg.data(), sizeof(GUID));
                if (seenContainers.count(g)) continue;
            }

            std::wstring label = CmReadText(node, kPropName);
            if (label.empty() || ContainsI(label, L"hid-совместим") || ContainsI(label, L"hid-compliant") ||
                ContainsI(label, L"generic attribute")) {
                DEVINST cur = node;
                for (int up = 0; up < 3; ++up) {
                    DEVINST par = 0;
                    if (CM_Get_Parent(&par, cur, 0) != CR_SUCCESS || !par) break;
                    std::wstring pName = CmReadText(par, kPropName);
                    if (!pName.empty() && !ContainsI(pName, L"hid-совместим") &&
                        !ContainsI(pName, L"hid-compliant") && !ContainsI(pName, L"composite") &&
                        !ContainsI(pName, L"составное usb") && !ContainsI(pName, L"root hub")) {
                        label = pName;
                        break;
                    }
                    cur = par;
                }
            }
            if (label.empty()) label = (cls == kClassXbox) ? L"Wireless Controller" : L"HID Device";

            BatteryDeviceInfo d;
            d.id = !mac.empty() ? (L"bt:" + mac) : (L"pnp:" + id);
            d.name = label;
            BatteryDeviceKind fb = (cls == kClassXbox || ContainsI(id, L"IG_") ||
                                    ContainsI(label, L"игров") || ContainsI(label, L"game"))
                ? BatteryDeviceKind::Controller
                : KindForNode(node, kinds, label);
            d.kind = InferKindFromName(label, fb);
            d.capacity = bat[0];
            d.online = true;
            d.source = L"PnP";
            if (!mac.empty()) seenMacs.insert(mac);
            recordContainer(node);
            out.push_back(std::move(d));
        }
    }

    // BLE GATT Battery Service (0x180F / 0x2A19) via WinRT for paired BLE devices without PnP battery
    for (const auto& entry : bleNodesWithoutBat) {
        size_t sep = entry.find(L'|');
        std::wstring mac = entry.substr(0, sep);
        std::wstring devId = entry.substr(sep + 1);
        if (seenMacs.count(mac)) continue;

        DEVINST node = 0;
        if (CM_Locate_DevNodeW(&node, const_cast<wchar_t*>(devId.c_str()), 0) != CR_SUCCESS) continue;
        std::wstring label = CmReadText(node, kPropName);
        if (label.empty()) label = L"BLE Device";
        BatteryDeviceKind kind = KindForNode(node, kinds, label);

        if (g_stopFlag.load()) break;
        try {
            using namespace winrt::Windows::Devices::Bluetooth;
            using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
            using namespace winrt::Windows::Foundation;
            using namespace winrt::Windows::Storage::Streams;

            auto waitBounded = [](auto const& op, int timeoutMs) -> bool {
                if (!op) return false;
                const int sliceMs = 150;
                for (int elapsed = 0; elapsed < timeoutMs; elapsed += sliceMs) {
                    if (g_stopFlag.load()) {
                        try { op.Cancel(); } catch (...) {}
                        return false;
                    }
                    if (op.wait_for(std::chrono::milliseconds(sliceMs)) != AsyncStatus::Started) {
                        return op.Status() == AsyncStatus::Completed;
                    }
                }
                try { op.Cancel(); } catch (...) {}
                return false;
            };

            uint64_t addr = Mac12ToU64(mac);
            auto devOp = BluetoothLEDevice::FromBluetoothAddressAsync(addr);
            if (!waitBounded(devOp, 1800)) continue;
            auto dev = devOp.GetResults();
            if (!dev) continue;
            struct DevCloser {
                BluetoothLEDevice d;
                ~DevCloser() { try { if (d) d.Close(); } catch (...) {} }
            } devGuard{dev};

            auto svcsOp = dev.GetGattServicesForUuidAsync(GattServiceUuids::Battery(), BluetoothCacheMode::Uncached);
            if (!waitBounded(svcsOp, 1800)) continue;
            auto svcs = svcsOp.GetResults();
            if (svcs.Status() == GattCommunicationStatus::Success) {
                for (auto svc : svcs.Services()) {
                    struct SvcCloser {
                        GattDeviceService s;
                        ~SvcCloser() { try { if (s) s.Close(); } catch (...) {} }
                    } svcGuard{svc};
                    auto charsOp = svc.GetCharacteristicsForUuidAsync(GattCharacteristicUuids::BatteryLevel(), BluetoothCacheMode::Uncached);
                    if (!waitBounded(charsOp, 1500)) continue;
                    auto chars = charsOp.GetResults();
                    if (chars.Status() == GattCommunicationStatus::Success) {
                        for (auto ch : chars.Characteristics()) {
                            auto valOp = ch.ReadValueAsync(BluetoothCacheMode::Uncached);
                            if (!waitBounded(valOp, 1500)) continue;
                            auto val = valOp.GetResults();
                            if (val.Status() == GattCommunicationStatus::Success && val.Value().Length() >= 1) {
                                uint8_t lvl = DataReader::FromBuffer(val.Value()).ReadByte();
                                if (lvl <= 100) {
                                    BatteryDeviceInfo d;
                                    d.id = L"ble:" + mac;
                                    d.name = label;
                                    d.kind = kind;
                                    d.capacity = lvl;
                                    d.online = true;
                                    d.source = L"BLE";
                                    seenMacs.insert(mac);
                                    recordContainer(node);
                                    out.push_back(std::move(d));
                                    break;
                                }
                            }
                        }
                    }
                    if (seenMacs.count(mac)) break;
                }
            }
        } catch (...) {}
    }
}

// ---------------------------------------------------------------------------
// 2. XInput + System Laptop Battery
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct XINPUT_BATTERY_INF {
    BYTE BatteryType;
    BYTE BatteryLevel;
};
#pragma pack(pop)
using PFN_XInputGetBatteryInformation = DWORD(WINAPI*)(DWORD, BYTE, XINPUT_BATTERY_INF*);

void ScanXInput(std::vector<BatteryDeviceInfo>& out) {
    static HMODULE xmod = LoadLibraryW(L"xinput1_4.dll");
    static auto pFn = xmod ? reinterpret_cast<PFN_XInputGetBatteryInformation>(
        GetProcAddress(xmod, "XInputGetBatteryInformation")) : nullptr;
    if (!pFn) return;
    static const int kLevels[4] = {5, 35, 65, 100};
    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_BATTERY_INF inf{};
        if (pFn(i, 0 /*BATTERY_DEVTYPE_GAMEPAD*/, &inf) == ERROR_SUCCESS) {
            if (inf.BatteryType == 2 || inf.BatteryType == 3) {
                BatteryDeviceInfo d;
                d.id = L"xinput:" + std::to_wstring(i);
                d.name = L"Xbox Controller " + std::to_wstring(i + 1);
                d.kind = BatteryDeviceKind::Controller;
                d.capacity = kLevels[std::min<int>(inf.BatteryLevel, 3)];
                d.online = true;
                d.source = L"XInput";
                out.push_back(std::move(d));
            }
        }
    }
}

void ScanLaptopBattery(std::vector<BatteryDeviceInfo>& out) {
    SYSTEM_POWER_STATUS sps{};
    if (!GetSystemPowerStatus(&sps)) return;
    if (sps.BatteryFlag == 128 || sps.BatteryFlag == 255) return; // no system battery
    if (sps.BatteryLifePercent > 100) return;
    BatteryDeviceInfo d;
    d.id = L"sys:laptop";
    d.name = L"Батарея ноутбука";
    d.kind = BatteryDeviceKind::Laptop;
    d.capacity = sps.BatteryLifePercent;
    d.charging = (sps.ACLineStatus == 1) || ((sps.BatteryFlag & 8) != 0);
    d.online = true;
    d.source = L"System";
    out.push_back(std::move(d));
}

// ---------------------------------------------------------------------------
// 3. Native C++ HID Device Enumeration & Drivers (battery-hub-2.1.0 port)
// ---------------------------------------------------------------------------
struct HidChannel {
    std::wstring path;
    USHORT usagePage = 0;
    USHORT usage = 0;
    USHORT inputLen = 0;
    USHORT outputLen = 0;
    USHORT featureLen = 0;
};

struct HidLogicalDevice {
    std::wstring key;
    USHORT vid = 0;
    USHORT pid = 0;
    std::wstring product;
    std::wstring serial;
    std::vector<HidChannel> channels;

    const HidChannel* FindChannel(USHORT page, int usage = -1) const {
        for (const auto& c : channels) {
            if (c.usagePage == page && (usage < 0 || c.usage == static_cast<USHORT>(usage))) return &c;
        }
        return nullptr;
    }
};

std::vector<HidLogicalDevice> EnumerateHidLogicalDevices() {
    std::vector<HidLogicalDevice> result;
    GUID hidGuid{};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO devs = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) return result;

    std::unordered_map<std::wstring, size_t> indexMap;
    SP_DEVICE_INTERFACE_DATA ifData{sizeof(ifData)};
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(devs, nullptr, &hidGuid, idx, &ifData); ++idx) {
        DWORD reqSz = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &ifData, nullptr, 0, &reqSz, nullptr);
        if (reqSz == 0) continue;
        std::vector<BYTE> detBuf(reqSz, 0);
        auto* det = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detBuf.data());
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devs, &ifData, det, reqSz, nullptr, nullptr)) continue;

        std::wstring path = det->DevicePath;
        HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attrs{sizeof(attrs)};
        if (!HidD_GetAttributes(h, &attrs)) {
            CloseHandle(h);
            continue;
        }

        PHIDP_PREPARSED_DATA prep = nullptr;
        HIDP_CAPS caps{};
        bool hasCaps = HidD_GetPreparsedData(h, &prep) && (HidP_GetCaps(prep, &caps) == HIDP_STATUS_SUCCESS);
        if (prep) HidD_FreePreparsedData(prep);

        wchar_t prodBuf[128]{};
        wchar_t serBuf[128]{};
        HidD_GetProductString(h, prodBuf, sizeof(prodBuf));
        HidD_GetSerialNumberString(h, serBuf, sizeof(serBuf));
        CloseHandle(h);

        if (!hasCaps) continue;
        wchar_t keyBuf[256]{};
        _snwprintf_s(keyBuf, _TRUNCATE, L"%04X:%04X:%s", attrs.VendorID, attrs.ProductID, serBuf);
        std::wstring key = keyBuf;

        auto it = indexMap.find(key);
        if (it == indexMap.end()) {
            HidLogicalDevice ld;
            ld.key = key;
            ld.vid = attrs.VendorID;
            ld.pid = attrs.ProductID;
            ld.product = prodBuf;
            for (auto& ch : ld.product) if (ch == L'_') ch = L' ';
            ld.serial = serBuf;
            indexMap[key] = result.size();
            result.push_back(std::move(ld));
            it = indexMap.find(key);
        }
        HidChannel hc;
        hc.path = path;
        hc.usagePage = caps.UsagePage;
        hc.usage = caps.Usage;
        hc.inputLen = caps.InputReportByteLength;
        hc.outputLen = caps.OutputReportByteLength;
        hc.featureLen = caps.FeatureReportByteLength;
        result[it->second].channels.push_back(std::move(hc));
    }
    SetupDiDestroyDeviceInfoList(devs);
    return result;
}

class HidIoHandle {
public:
    ~HidIoHandle() { Close(); }

    bool Open(const std::wstring& path, bool needWrite) {
        Close();
        DWORD access = needWrite ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
        h_ = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h_ == INVALID_HANDLE_VALUE && needWrite) {
            // Fallback read-only in case vendor software holds exclusive write
            h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        }
        if (h_ != INVALID_HANDLE_VALUE) {
            readEv_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            writeEv_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            return true;
        }
        return false;
    }

    void Close() {
        if (h_ != INVALID_HANDLE_VALUE) {
            CancelIoEx(h_, nullptr);
            CloseHandle(h_);
            h_ = INVALID_HANDLE_VALUE;
        }
        if (readEv_) { CloseHandle(readEv_); readEv_ = nullptr; }
        if (writeEv_) { CloseHandle(writeEv_); writeEv_ = nullptr; }
    }

    bool WriteOutput(const std::vector<BYTE>& data, USHORT padTo = 0) {
        if (h_ == INVALID_HANDLE_VALUE) return false;
        std::vector<BYTE> buf = data;
        if (padTo > buf.size()) buf.resize(padTo, 0);
        ResetEvent(writeEv_);
        OVERLAPPED ov{};
        ov.hEvent = writeEv_;
        DWORD written = 0;
        BOOL ok = WriteFile(h_, buf.data(), static_cast<DWORD>(buf.size()), &written, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) return false;
            if (WaitForSingleObject(writeEv_, 350) != WAIT_OBJECT_0) {
                CancelIoEx(h_, &ov);
                DWORD tmp = 0;
                GetOverlappedResult(h_, &ov, &tmp, TRUE);
                return false;
            }
            if (!GetOverlappedResult(h_, &ov, &written, FALSE)) return false;
        }
        return written > 0;
    }

    bool SendOutputControl(const std::vector<BYTE>& data, USHORT padTo = 0) {
        if (h_ == INVALID_HANDLE_VALUE) return false;
        std::vector<BYTE> buf = data;
        if (padTo > buf.size()) buf.resize(padTo, 0);
        return HidD_SetOutputReport(h_, buf.data(), static_cast<ULONG>(buf.size())) != FALSE;
    }

    bool ReadInput(std::vector<BYTE>& out, DWORD bufLen, DWORD timeoutMs) {
        out.clear();
        if (h_ == INVALID_HANDLE_VALUE || bufLen == 0) return false;
        std::vector<BYTE> buf(bufLen, 0);
        ResetEvent(readEv_);
        OVERLAPPED ov{};
        ov.hEvent = readEv_;
        DWORD got = 0;
        BOOL ok = ReadFile(h_, buf.data(), bufLen, &got, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) return false;
            if (WaitForSingleObject(readEv_, timeoutMs) != WAIT_OBJECT_0) {
                CancelIoEx(h_, &ov);
                DWORD tmp = 0;
                if (GetOverlappedResult(h_, &ov, &tmp, TRUE) && tmp > 0) {
                    buf.resize(tmp);
                    out = std::move(buf);
                    return true;
                }
                return false;
            }
            if (!GetOverlappedResult(h_, &ov, &got, FALSE)) return false;
        }
        if (got == 0) return false;
        buf.resize(got);
        out = std::move(buf);
        return true;
    }

    void DrainQueued(DWORD /*bufLen*/) {
        if (h_ != INVALID_HANDLE_VALUE) {
            HidD_FlushQueue(h_);
        }
    }

    bool SetFeature(const std::vector<BYTE>& data) {
        if (h_ == INVALID_HANDLE_VALUE || data.empty()) return false;
        return HidD_SetFeature(h_, const_cast<BYTE*>(data.data()), static_cast<ULONG>(data.size())) != FALSE;
    }

    bool GetFeature(BYTE reportId, std::vector<BYTE>& out, DWORD len) {
        if (h_ == INVALID_HANDLE_VALUE || len == 0) return false;
        out.assign(len, 0);
        out[0] = reportId;
        return HidD_GetFeature(h_, out.data(), len) != FALSE;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    HANDLE readEv_ = nullptr;
    HANDLE writeEv_ = nullptr;
};

struct HidBatteryReading {
    bool valid = false;
    bool offline = false;
    int capacity = -1;
    bool charging = false;
    BatteryDeviceKind kindOverride = BatteryDeviceKind::Unknown;
    std::wstring nameOverride;
};

// --- Driver 1: Beken 2.4G receivers (1d57:fa60, fa61, fa55, fa65, 2015) ---
HidBatteryReading ParseBekenFrame(const std::vector<BYTE>& f, USHORT pid) {
    HidBatteryReading r;
    if (f.size() < 5 || f[0] != 0x03) return r;
    if (f[1] == 0x00 && f[2] == 0x40) {
        BYTE hi = f[3] >> 4;
        BYTE lo = f[3] & 0x0F;
        if ((lo == 0x03 || lo == 0x07) && (hi == 1 || hi == 3 || hi == 7 || hi == 0xF)) {
            r.valid = true;
            r.capacity = (hi == 1) ? 25 : (hi == 3) ? 50 : (hi == 7) ? 75 : 100;
            return r;
        }
    }
    if ((f[2] != 0x40 && f[2] != 0x41) || f[4] > 100) return r;
    int level = f[4];
    if ((pid == 0xFA60 || pid == 0xFA61) && f[1] == 0x10 && level <= 10) level *= 10;
    if (pid == 0xFA65 && f[3] == 0x02) {
        r.valid = true;
        r.capacity = 100;
        r.charging = false;
        return r;
    }
    if (level < 1) return r;
    r.valid = true;
    r.capacity = level;
    r.charging = (f[3] == 0x03);
    switch (f[1]) {
    case 0x55: r.nameOverride = L"Attack Shark X11"; break;
    case 0x4E: r.nameOverride = L"Attack Shark X3 Max"; break;
    case 0xE5: r.nameOverride = L"Attack Shark V3 Pro"; break;
    case 0x10: r.nameOverride = L"Attack Shark X6 / R1"; break;
    case 0x24: r.nameOverride = L"Delux V6 Wireless"; break;
    case 0x47: r.nameOverride = L"IO Nova SE"; break;
    default: break;
    }
    return r;
}

HidBatteryReading ReadBeken(const HidLogicalDevice& d) {
    if (d.vid != 0x1D57 || (d.pid != 0xFA60 && d.pid != 0xFA61 && d.pid != 0xFA55 && d.pid != 0xFA65 && d.pid != 0x2015)) {
        return {};
    }
    std::vector<const HidChannel*> candidates;
    for (const auto& c : d.channels) {
        if (c.usagePage == 0x000A) candidates.insert(candidates.begin(), &c);
        else if (c.usagePage != 0x01 && c.usagePage != 0x0C && c.inputLen > 0) candidates.push_back(&c);
    }
    for (const auto* ch : candidates) {
        HidIoHandle dev;
        if (!dev.Open(ch->path, false)) continue;
        DWORD inLen = std::max<DWORD>(ch->inputLen, 16);
        std::vector<BYTE> buf;
        std::vector<HidBatteryReading> frames;
        // Drain queued frames first; if mouse is awake, recent frame is often already buffered
        for (int q = 0; q < 12; ++q) {
            if (!dev.ReadInput(buf, inLen, 8)) break;
            auto parsed = ParseBekenFrame(buf, d.pid);
            if (parsed.valid) frames.push_back(parsed);
        }
        if (!frames.empty()) {
            auto r = frames.back();
            r.kindOverride = BatteryDeviceKind::Mouse;
            if (r.nameOverride.empty() && (d.product.empty() || ContainsI(d.product, L"2.4g wireless"))) {
                r.nameOverride = L"Attack Shark / Beken Mouse";
            }
            return r;
        }
        uint64_t deadline = TickNowMs() + 2600;
        while (TickNowMs() < deadline && !g_stopFlag.load()) {
            if (dev.ReadInput(buf, inLen, 100)) {
                auto parsed = ParseBekenFrame(buf, d.pid);
                if (parsed.valid) {
                    frames.push_back(parsed);
                    if (frames.size() >= 2 &&
                        frames.back().capacity == frames[frames.size() - 2].capacity) {
                        auto r = frames.back();
                        r.kindOverride = BatteryDeviceKind::Mouse;
                        return r;
                    }
                    if (!(parsed.capacity == 100 && !parsed.charging) && frames.size() >= 1) {
                        // Also wait briefly for a confirming frame unless near deadline
                    }
                }
            }
        }
        if (!frames.empty()) {
            const auto& last = frames.back();
            if (!(frames.size() == 1 && last.capacity == 100 && !last.charging)) {
                auto r = last;
                r.kindOverride = BatteryDeviceKind::Mouse;
                if (r.nameOverride.empty() && (d.product.empty() || ContainsI(d.product, L"2.4g wireless"))) {
                    r.nameOverride = L"Attack Shark / Beken Mouse";
                }
                return r;
            }
        }
    }
    return {};
}

// --- Driver 2: Kysona / VXE / ATK / Compx mice (0x08 0x04 ... 0x49) ---
HidBatteryReading ParseKysonaFrame(const std::vector<BYTE>& arr, bool tenths) {
    HidBatteryReading r;
    if (arr.size() < 8 || arr[1] != 0x04) return r;
    if (arr[0] == 0x08) {
        int cap = arr[6];
        if (cap <= 0 || cap > 100) return r;
        if (tenths && cap <= 10) cap *= 10;
        r.valid = true;
        r.capacity = cap;
        r.charging = (cap < 100 && arr[7] == 1);
        return r;
    }
    if (arr[0] == 0x09) {
        int cap = arr[6] & 0x7F;
        if ((tenths || arr[5] == 0x01 || arr[4] == 0x0A) && cap <= 10) cap *= 10;
        if (cap <= 0 || cap > 100) return r;
        r.valid = true;
        r.capacity = cap;
        r.charging = (cap < 100 && (arr[7] != 0 || (arr[6] & 0x80) != 0));
        return r;
    }
    return r;
}

HidBatteryReading ReadKysonaMouse(const HidLogicalDevice& d) {
    const HidChannel* cmd = d.FindChannel(0xFF02);
    if (!cmd) return {};
    const HidChannel* ans = d.FindChannel(0xFF01);
    const std::vector<BYTE> req = {0x08, 0x04, 0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0x49};
    const bool tenths = (d.vid == 0x25A7 && (d.pid == 0xFA08 || d.pid == 0xFA67 || d.pid == 0xFA70));

    HidIoHandle dev;
    if (!dev.Open(cmd->path, true)) return {};
    const HidChannel* listenCh = ans ? ans : cmd;
    HidIoHandle ansDev;
    HidIoHandle* listenPtr = &dev;
    if (ans && ans->path != cmd->path && ansDev.Open(ans->path, false)) {
        listenPtr = &ansDev;
    }
    DWORD inLen = std::max<DWORD>(listenPtr == &ansDev ? ans->inputLen : cmd->inputLen, 17);
    listenPtr->DrainQueued(inLen);

    for (int poke = 0; poke < 4 && !g_stopFlag.load(); ++poke) {
        bool sent = dev.WriteOutput(req, cmd->outputLen);
        if (!sent) sent = dev.SendOutputControl(req, cmd->outputLen);
        if (!sent && cmd->featureLen >= 17) dev.SetFeature(req);
        uint64_t waitEnd = TickNowMs() + 450;
        std::vector<BYTE> buf;
        while (TickNowMs() < waitEnd) {
            if (listenPtr->ReadInput(buf, inLen, 80)) {
                auto parsed = ParseKysonaFrame(buf, tenths);
                if (parsed.valid) {
                    parsed.kindOverride = BatteryDeviceKind::Mouse;
                    return parsed;
                }
            }
        }
    }
    return {};
}

// --- Driver 3: Compx 2.4G Keyboard (3554:fa09, etc., report 0x13) ---
std::vector<BYTE> MakeCompxFrame(BYTE cmd, BYTE arg) {
    std::vector<BYTE> f(20, 0);
    f[0] = 0x13; f[1] = cmd; f[2] = arg;
    unsigned sum = 0;
    for (int i = 0; i < 19; ++i) sum += f[i];
    f[19] = static_cast<BYTE>(sum & 0xFF);
    return f;
}

HidBatteryReading ParseCompxFrame(const std::vector<BYTE>& f, bool& gotAck) {
    HidBatteryReading r;
    if (f.size() < 20 || f[0] != 0x13) return r;
    unsigned sum = 0;
    for (int i = 0; i < 19; ++i) sum += f[i];
    if ((sum & 0xFF) != f[19]) return r;
    int level = -1;
    BYTE flags = 0;
    if ((f[1] & 0x7F) == 0x4A && f[2] == 0x01 && f[3] == 0x00 && f[4] == 0x02) {
        level = f[5]; flags = f[6];
    } else if (f[1] == 0x0A && f[2] == 0x01 && f[4] == 0x04 && f[5] == 0x05) {
        level = f[6]; flags = f[7];
    } else if (f[1] == 0x0A && f[2] == 0x01 && f[4] == 0x04 && f[5] == 0x02 && f[6] == 0x00) {
        r.offline = true;
        return r;
    } else if ((f[1] & 0x7F) == 0x05 && f[2] == 0x01 && (f[4] & 0x0F) > 0) {
        gotAck = true;
        return r;
    }
    if (level >= 1 && level <= 100) {
        r.valid = true;
        r.capacity = level;
        r.charging = ((flags & 0xF0) != 0 && (flags & 0x0F) == 0);
    }
    return r;
}

bool MatchesCompxKb(const HidLogicalDevice& d) {
    if (d.vid == 0x3554 && d.pid == 0xFA09) return true;
    if (d.vid == 0x41E4 && (d.pid == 0x2001 || d.pid == 0x2004)) return true;
    if (d.vid == 0x391D && (d.pid == 0x2A01 || d.pid == 0x2A02)) return true;
    if (d.vid == 0x258A && (d.pid == 0x027B || d.pid == 0x024F || d.pid == 0x027F || d.pid == 0x0150)) return true;
    if (d.vid == 0x379A && d.pid == 0xA006) return true;
    return false;
}

HidBatteryReading ReadCompxOrKysona(const HidLogicalDevice& d) {
    if (MatchesCompxKb(d)) {
        const HidChannel* ch = d.FindChannel(0xFF02, 2);
        if (!ch) ch = d.FindChannel(0xFF02);
        if (ch) {
            if (d.vid == 0x3554 && g_compxMouseCache[ch->path]) {
                auto mr = ReadKysonaMouse(d);
                if (mr.valid) {
                    if (mr.nameOverride.empty() && ContainsI(d.product, L"2.4g wireless receiver")) {
                        mr.nameOverride = L"VXE / Compx Wireless Mouse";
                    }
                    return mr;
                }
                g_compxMouseCache[ch->path] = false;
            }
            HidIoHandle dev;
            if (dev.Open(ch->path, true)) {
                DWORD inLen = std::max<DWORD>(ch->inputLen, 20);
                USHORT outLen = std::max<USHORT>(ch->outputLen, 20);
                dev.DrainQueued(inLen);
                const auto fSess = MakeCompxFrame(0x05, 0x01);
                const auto fQ1 = MakeCompxFrame(0x4A, 0x01);
                const auto fQ0 = MakeCompxFrame(0x4A, 0x00);

                bool gotAck = false;
                std::vector<BYTE> buf;
                for (int mode = 0; mode < 2 && !g_stopFlag.load(); ++mode) {
                    bool sent = false;
                    if (mode == 0) {
                        sent = dev.SendOutputControl(fSess, outLen);
                        if (sent) {
                            Sleep(50);
                            dev.SendOutputControl(fQ1, outLen);
                            Sleep(50);
                            dev.SendOutputControl(fQ0, outLen);
                        }
                    } else {
                        sent = dev.WriteOutput(fSess, outLen);
                        if (sent) {
                            Sleep(50);
                            dev.WriteOutput(fQ1, outLen);
                            Sleep(50);
                            dev.WriteOutput(fQ0, outLen);
                        }
                    }
                    if (!sent) continue;
                    uint64_t waitEnd = TickNowMs() + 1100;
                    while (TickNowMs() < waitEnd && !g_stopFlag.load()) {
                        if (dev.ReadInput(buf, inLen, 80)) {
                            auto parsed = ParseCompxFrame(buf, gotAck);
                            if (parsed.valid) {
                                parsed.kindOverride = BatteryDeviceKind::Keyboard;
                                if (parsed.nameOverride.empty() && d.vid == 0x3554 && d.pid == 0xFA09 &&
                                    ContainsI(d.product, L"2.4g wireless")) {
                                    parsed.nameOverride = L"AULA Wireless Keyboard";
                                }
                                return parsed;
                            }
                            if (parsed.offline) {
                                parsed.kindOverride = BatteryDeviceKind::Keyboard;
                                return parsed;
                            }
                        }
                    }
                    if (gotAck) break;
                }
                if (!gotAck && d.vid == 0x3554) {
                    auto mr = ReadKysonaMouse(d);
                    if (mr.valid) {
                        g_compxMouseCache[ch->path] = true;
                        return mr;
                    }
                }
            }
        }
    }
    if (d.vid == 0x3554 || d.vid == 0x373B || d.vid == 0x25A7 || d.vid == 0x260D ||
        d.vid == 0x379A || d.vid == 0x391D || d.vid == 0x3710 || d.vid == 0x33E4 ||
        d.vid == 0x3367 || d.vid == 0x14A5 || (d.vid == 0x35BB && d.pid == 0xD3FB)) {
        if (d.FindChannel(0xFF02)) {
            return ReadKysonaMouse(d);
        }
    }
    return {};
}

// --- Driver 4: Logitech HID++ 2.0 (0x046d) ---
HidBatteryReading ReadLogitechHidpp(const HidLogicalDevice& d) {
    if (d.vid != 0x046D) return {};
    const HidChannel* ch = d.FindChannel(0xFF00, 0x02);
    if (!ch) ch = d.FindChannel(0xFF43, 0x0202);
    if (!ch) ch = d.FindChannel(0xFF43, 0x0302);
    if (!ch) return {};

    HidIoHandle dev;
    if (!dev.Open(ch->path, true)) return {};
    DWORD inLen = std::max<DWORD>(ch->inputLen, 20);
    USHORT outLen = std::max<USHORT>(ch->outputLen, 20);
    dev.DrainQueued(inLen);

    auto exchange = [&](BYTE slot, BYTE idx, BYTE fn, BYTE p0, BYTE p1, std::vector<BYTE>& replyParams) -> bool {
        std::vector<BYTE> req(20, 0);
        req[0] = 0x11; req[1] = slot; req[2] = idx;
        req[3] = static_cast<BYTE>((fn << 4) | 0x0B);
        req[4] = p0; req[5] = p1;
        if (!dev.WriteOutput(req, outLen)) return false;
        uint64_t end = TickNowMs() + 320;
        std::vector<BYTE> f;
        while (TickNowMs() < end) {
            if (!dev.ReadInput(f, inLen, 70)) continue;
            if (f.size() < 7 || f[0] != 0x11 || f[1] != slot) continue;
            if (f[2] == 0xFF || f[2] == 0x8F) {
                if (f[3] == idx && f[4] == static_cast<BYTE>((fn << 4) | 0x0B)) return false;
                continue;
            }
            if (f[2] == idx && f[3] == static_cast<BYTE>((fn << 4) | 0x0B)) {
                replyParams.assign(f.begin() + 4, f.end());
                return true;
            }
        }
        return false;
    };

    const bool isReceiver = ContainsI(d.product, L"receiver") || ContainsI(d.product, L"lightspeed") ||
                            ContainsI(d.product, L"unifying") || ContainsI(d.product, L"bolt");
    std::vector<BYTE> slots = isReceiver ? std::vector<BYTE>{1, 2, 3, 4, 5, 6}
                                         : std::vector<BYTE>{0xFF, 1, 2, 3, 4, 5, 6};

    static const std::vector<std::pair<int, int>> kCellCurve = {
        {4190,100},{4060,90},{3980,80},{3920,70},{3870,60},{3830,50},{3790,40},{3760,30},{3730,20},{3690,10},{3500,0}
    };

    for (BYTE slot : slots) {
        std::vector<BYTE> p;
        // Try 0x1004 Unified Battery
        if (exchange(slot, 0x00, 0x00, 0x10, 0x04, p) && !p.empty() && p[0] != 0) {
            if (exchange(slot, p[0], 0x01, 0, 0, p) && p.size() >= 3) {
                int cap = p[0];
                if (cap == 0) {
                    if (p[1] & 8) cap = 100;
                    else if (p[1] & 4) cap = 50;
                    else if (p[1] & 2) cap = 20;
                    else if (p[1] & 1) cap = 5;
                }
                bool full = (p[2] == 3);
                HidBatteryReading r;
                r.valid = true;
                r.capacity = full ? 100 : std::clamp(cap, 1, 100);
                r.charging = (p[2] == 1 || p[2] == 2 || full);
                return r;
            }
        }
        // Try 0x1000 Battery Status
        if (exchange(slot, 0x00, 0x00, 0x10, 0x00, p) && !p.empty() && p[0] != 0) {
            if (exchange(slot, p[0], 0x00, 0, 0, p) && p.size() >= 3) {
                bool full = (p[2] == 3);
                HidBatteryReading r;
                r.valid = true;
                r.capacity = full ? 100 : std::clamp<int>(p[0], 1, 100);
                r.charging = (p[2] == 1 || p[2] == 2 || p[2] == 4 || full);
                return r;
            }
        }
        // Try 0x1001 Battery Voltage
        if (exchange(slot, 0x00, 0x00, 0x10, 0x01, p) && !p.empty() && p[0] != 0) {
            if (exchange(slot, p[0], 0x00, 0, 0, p) && p.size() >= 3) {
                int mv = (static_cast<int>(p[0]) << 8) | p[1];
                bool chg = ((p[2] & 0x80) != 0) && ((p[2] & 0x07) < 2);
                HidBatteryReading r;
                r.valid = true;
                r.capacity = (chg && (p[2] & 0x07) == 1) ? 100 : std::clamp(InterpolateCurve(mv, kCellCurve), 1, 100);
                r.charging = chg;
                return r;
            }
        }
    }
    return {};
}

// --- Driver 5: Razer 90-byte feature report (0x1532) ---
HidBatteryReading ReadRazer(const HidLogicalDevice& d) {
    if (d.vid != 0x1532) return {};
    // Note: Barracuda X 0550/0552 skipped unless feature works
    std::vector<const HidChannel*> cands;
    for (const auto& c : d.channels) {
        if (c.usagePage == 0x01 && c.usage == 0x02) cands.insert(cands.begin(), &c);
        else if (c.featureLen >= 90) cands.push_back(&c);
    }
    if (cands.empty()) {
        for (const auto& c : d.channels) cands.push_back(&c);
    }

    auto buildRazer = [](BYTE tx, BYTE cmd) {
        std::vector<BYTE> r(91, 0);
        r[0] = 0x00; r[2] = tx; r[6] = 0x02; r[7] = 0x07; r[8] = cmd;
        BYTE x = 0;
        for (int i = 3; i < 89; ++i) x ^= r[i];
        r[89] = x;
        return r;
    };

    for (const auto* ch : cands) {
        HidIoHandle dev;
        if (!dev.Open(ch->path, true)) continue;
        for (BYTE tx : std::vector<BYTE>{0x1F, 0x3F, 0xFF}) {
            if (!dev.SetFeature(buildRazer(tx, 0x80))) break;
            std::vector<BYTE> rep;
            bool ok = false;
            for (int t = 0; t < 8; ++t) {
                Sleep(40);
                if (!dev.GetFeature(0x00, rep, 91) || rep.size() < 91) break;
                BYTE status = rep[1];
                if (status == 0x00 || status == 0x01) continue;
                if (status == 0x02 && rep[7] == 0x07 && rep[8] == 0x80) {
                    if (rep[10] == 0) return {}; // off/asleep
                    int cap = static_cast<int>(std::lround((rep[10] * 100.0) / 255.0));
                    bool chg = false;
                    if (dev.SetFeature(buildRazer(tx, 0x84))) {
                        for (int c = 0; c < 6; ++c) {
                            Sleep(35);
                            std::vector<BYTE> cr;
                            if (dev.GetFeature(0x00, cr, 91) && cr.size() >= 91 &&
                                cr[1] == 0x02 && cr[7] == 0x07 && cr[8] == 0x84) {
                                chg = (cr[10] != 0);
                                break;
                            }
                        }
                    }
                    HidBatteryReading res;
                    res.valid = true;
                    res.capacity = std::clamp(cap, 1, 100);
                    res.charging = chg;
                    ok = true;
                    return res;
                }
                break;
            }
            if (!ok && ch->featureLen == 0) break;
        }
    }
    return {};
}

// --- Driver 6: Sony DualSense / DualShock 4 ---
HidBatteryReading ReadSonyController(const HidLogicalDevice& d) {
    if (d.vid != 0x054C) return {};
    const bool ds = (d.pid == 0x0CE6 || d.pid == 0x0DF2);
    const bool ds4 = (d.pid == 0x05C4 || d.pid == 0x09CC || d.pid == 0x0BA0);
    if (!ds && !ds4) return {};
    const HidChannel* ch = d.FindChannel(0x01, 0x05);
    if (!ch) return {};

    const bool bt = ContainsI(ch->path, L"00001124-0000-1000-8000-00805f9b34fb");
    HidIoHandle dev;
    if (!dev.Open(ch->path, true)) return {};
    DWORD inLen = std::max<DWORD>(ch->inputLen, 78);
    dev.DrainQueued(inLen);

    std::vector<BYTE> f;
    bool askedFull = false;
    uint64_t end = TickNowMs() + 900;
    while (TickNowMs() < end) {
        if (!dev.ReadInput(f, inLen, 80)) continue;
        if (ds && f.size() >= 55 && f[0] == (bt ? 0x31 : 0x01)) {
            BYTE st = f[bt ? 54 : 53];
            int units = st & 0x0F;
            int state = st >> 4;
            if (state <= 2) {
                HidBatteryReading r;
                r.valid = true;
                r.capacity = (state == 2) ? 100 : std::min(100, units * 10 + 5);
                r.charging = (state == 1 || state == 2);
                r.kindOverride = BatteryDeviceKind::Controller;
                return r;
            }
        } else if (ds4 && f.size() >= 33 && f[0] == (bt ? 0x11 : 0x01)) {
            if (d.pid == 0x0BA0 && !bt && (f[31] & 0x04)) return {};
            BYTE st = f[bt ? 32 : 30];
            int units = st & 0x0F;
            bool cable = (st & 0x10) != 0;
            HidBatteryReading r;
            r.valid = true;
            r.capacity = (cable && units == 11) ? 100 : std::min(100, units * 10 + 5);
            r.charging = cable;
            r.kindOverride = BatteryDeviceKind::Controller;
            return r;
        }
        if (bt && f[0] == 0x01 && !askedFull) {
            askedFull = true;
            std::vector<BYTE> feat;
            dev.GetFeature(0x05, feat, 41);
        }
    }
    return {};
}

// --- Driver 7: ASUS ROG Omni / Mice (0b05:1ace) ---
HidBatteryReading ReadAsusRogOmni(const HidLogicalDevice& d) {
    if (d.vid != 0x0B05 || d.pid != 0x1ACE) return {};
    auto querySlot = [&](const wchar_t* pathPat, BYTE rid, BYTE b1, BYTE b2, bool isKb) -> HidBatteryReading {
        for (const auto& c : d.channels) {
            if (c.usagePage < 0xFF00) continue;
            if (!ContainsI(c.path, pathPat)) continue;
            HidIoHandle dev;
            if (!dev.Open(c.path, true)) continue;
            std::vector<BYTE> req(64, 0);
            req[0] = rid; req[1] = b1; req[2] = b2;
            dev.DrainQueued(std::max<DWORD>(c.inputLen, 64));
            if (!dev.WriteOutput(req, 64)) continue;
            std::vector<BYTE> f;
            uint64_t end = TickNowMs() + 550;
            while (TickNowMs() < end) {
                if (!dev.ReadInput(f, std::max<DWORD>(c.inputLen, 64), 80)) continue;
                if (f.size() >= 11 && f[0] == rid && f[1] == b1 && f[2] == b2) {
                    if (!isKb && f[5] > 0 && f[5] <= 100) {
                        HidBatteryReading r;
                        r.valid = true; r.capacity = f[5]; r.charging = (f[10] != 0);
                        r.kindOverride = BatteryDeviceKind::Mouse;
                        return r;
                    }
                    if (isKb && f[6] > 0 && f[6] <= 100) {
                        HidBatteryReading r;
                        r.valid = true; r.capacity = f[6]; r.charging = (f[9] == 1);
                        r.kindOverride = BatteryDeviceKind::Keyboard;
                        return r;
                    }
                }
            }
        }
        return {};
    };
    auto rM = querySlot(L"mi_02&col03", 0x03, 0x12, 0x07, false);
    if (rM.valid) return rM;
    return querySlot(L"mi_02&col02", 0x02, 0x12, 0x01, true);
}

// --- Driver 8: Sony PULSE 3D / Gold / Platinum & INZONE Headsets ---
struct PulseState { int cap = -1; bool chg = false; bool conn = false; };
std::unordered_map<std::wstring, PulseState> g_pulseStates;

HidBatteryReading ReadSonyHeadset(const HidLogicalDevice& d) {
    if (d.vid != 0x054C && d.vid != 0x12BA) return {};
    // PULSE 3D (054c:0d5e) or Gold/Platinum (12ba:0035/0050)
    if ((d.vid == 0x054C && d.pid == 0x0D5E) || (d.vid == 0x12BA && (d.pid == 0x0035 || d.pid == 0x0050))) {
        const HidChannel* ch = d.FindChannel(0xFF01, 0x20);
        if (!ch) return {};
        HidIoHandle dev;
        if (!dev.Open(ch->path, false)) return {};
        PulseState st = g_pulseStates[ch->path];
        std::vector<BYTE> buf;
        DWORD len = std::max<DWORD>(ch->inputLen, 8);
        for (int i = 0; i < 8; ++i) {
            if (!dev.ReadInput(buf, len, 10)) break;
            if (buf.size() >= 8 && buf[0] == 0xB0) {
                st.conn = (buf[4] & 0x08) != 0;
                if (buf[3] == 0x80) st.chg = true;
                else if (buf[3] <= 100) { st.cap = buf[3]; st.chg = false; }
            }
        }
        g_pulseStates[ch->path] = st;
        HidBatteryReading r;
        if (st.cap > 0 && st.conn) {
            r.valid = true; r.capacity = st.cap; r.charging = st.chg;
            r.kindOverride = BatteryDeviceKind::Headset;
            r.nameOverride = (d.pid == 0x0D5E) ? L"Sony PULSE 3D" : L"Sony Wireless Headset";
        } else if (st.cap >= 0 && !st.conn) {
            r.offline = true;
        }
        return r;
    }
    // INZONE H5 (0ebf), H9 II (0fa8), Buds (0ec2)
    if (d.vid == 0x054C && (d.pid == 0x0EBF || d.pid == 0x0FA8 || d.pid == 0x0EC2)) {
        const HidChannel* ch = d.FindChannel(0xFF04, 0x01);
        if (!ch) ch = d.FindChannel(0xFF04, 0x02);
        if (!ch) return {};
        HidIoHandle dev;
        if (!dev.Open(ch->path, true)) return {};
        static uint16_t s_tid = 0x4001;
        uint16_t tid = ++s_tid;
        std::vector<BYTE> req(64, 0);
        const BYTE head[11] = {0x02, 0x0C, 0x01, 0x00, 0xFC, 0x08, 0x96, 0xC3, 0x41, 0x04, 0x01};
        memcpy(req.data(), head, 11);
        req[11] = static_cast<BYTE>(tid & 0xFF);
        req[12] = static_cast<BYTE>((tid >> 8) & 0xFF);
        unsigned sum = 0;
        for (int i = 6; i < 13; ++i) sum += req[i];
        req[13] = static_cast<BYTE>(sum & 0xFF);
        dev.DrainQueued(64);
        if (!dev.WriteOutput(req, std::max<USHORT>(ch->outputLen, 64))) return {};
        std::vector<BYTE> f;
        uint64_t end = TickNowMs() + 700;
        while (TickNowMs() < end) {
            if (!dev.ReadInput(f, std::max<DWORD>(ch->inputLen, 20), 80)) continue;
            if (f.size() < 16 || f[0] != 0x02 || f[9] != 0x04 || f[10] != 0x10) continue;
            if (f[11] != (tid & 0xFF) || f[12] != ((tid >> 8) & 0xFF)) continue;
            if (d.pid == 0x0EC2 && f.size() >= 20) {
                int lv = (f[14] <= 100 && f[16] <= 100) ? std::min<int>(f[14], f[16])
                       : (f[14] <= 100 ? f[14] : (f[16] <= 100 ? f[16] : -1));
                if (lv > 0) {
                    HidBatteryReading r;
                    r.valid = true; r.capacity = lv; r.kindOverride = BatteryDeviceKind::Headset;
                    r.nameOverride = L"Sony INZONE Buds";
                    return r;
                }
            } else {
                if (f[14] == 0xFF) { HidBatteryReading o; o.offline = true; return o; }
                if (f[14] <= 100) {
                    HidBatteryReading r;
                    r.valid = true; r.capacity = std::max<int>(1, f[14]); r.charging = (f[13] != 0);
                    r.kindOverride = BatteryDeviceKind::Headset;
                    r.nameOverride = (d.pid == 0x0EBF) ? L"Sony INZONE H5" : L"Sony INZONE H9 II";
                    return r;
                }
            }
        }
    }
    return {};
}

// --- Driver 9: Logitech F2 Headsets (G735 046d:0ad8, ASTRO A30 9886:0062) ---
HidBatteryReading ReadLogitechF2(const HidLogicalDevice& d) {
    if (!((d.vid == 0x046D && d.pid == 0x0AD8) || (d.vid == 0x9886 && d.pid == 0x0062))) return {};
    const HidChannel* ch = d.FindChannel(0xFF03, 0x01);
    if (!ch) return {};
    HidIoHandle dev;
    if (!dev.Open(ch->path, true)) return {};
    const BYTE hdr[16] = {0xF2, 0x01, 0x05, 0x1E, 0xFA, 0x82, 0x40, 0xCE, 0,0,0, 0x20, 0,0,0,0};
    auto callF2 = [&](BYTE idx, BYTE fn, const std::vector<BYTE>& params, std::vector<BYTE>& outData) -> bool {
        std::vector<BYTE> req(hdr, hdr + 16);
        req.push_back(idx);
        req.push_back(static_cast<BYTE>((fn << 4) | 0x0B));
        req.insert(req.end(), params.begin(), params.end());
        dev.DrainQueued(std::max<DWORD>(ch->inputLen, 271));
        if (!dev.WriteOutput(req, ch->outputLen)) return false;
        std::vector<BYTE> f;
        uint64_t end = TickNowMs() + 700;
        while (TickNowMs() < end) {
            if (!dev.ReadInput(f, std::max<DWORD>(ch->inputLen, 32), 80)) continue;
            if (f.size() < 20 || f[0] != 0xF2 || f[1] != 0x00) continue;
            if (f[16] == idx && f[17] == static_cast<BYTE>((fn << 4) | 0x0B)) {
                outData.assign(f.begin() + 18, f.end());
                return true;
            }
            if (f[16] == 0xFF && f[17] == idx && f[18] == static_cast<BYTE>((fn << 4) | 0x0B)) return false;
        }
        return false;
    };
    std::vector<BYTE> feat;
    if (!callF2(0x00, 0x00, {0x01, 0x04}, feat) || feat.empty() || feat[0] == 0) return {};
    std::vector<BYTE> bat;
    if (!callF2(feat[0], 0x00, {}, bat) || bat.size() < 3) return {};
    if (bat[0] >= 1 && bat[0] <= 100) {
        HidBatteryReading r;
        r.valid = true; r.capacity = bat[0]; r.charging = (bat[2] == 1 || bat[2] == 2);
        r.kindOverride = BatteryDeviceKind::Headset;
        r.nameOverride = (d.vid == 0x046D) ? L"Logitech G735" : L"ASTRO A30";
        return r;
    }
    return {};
}

// --- Driver 10: SteelSeries Arctis & HyperX Wireless Headsets ---
HidBatteryReading ReadHeadsetsTable(const HidLogicalDevice& d) {
    if (d.vid == 0x1038) {
        // SteelSeries Arctis Nova 3P/5 / 7 / 7+ / Pro Wireless / 1 / 7 / 9
        auto trySteel = [&](const HidChannel* ch, const std::vector<BYTE>& req, auto parseFn, const wchar_t* label) -> HidBatteryReading {
            if (!ch) return {};
            HidIoHandle dev;
            if (!dev.Open(ch->path, true)) return {};
            dev.DrainQueued(std::max<DWORD>(ch->inputLen, 64));
            if (!dev.WriteOutput(req, ch->outputLen)) return {};
            std::vector<BYTE> f;
            uint64_t end = TickNowMs() + 550;
            while (TickNowMs() < end) {
                if (dev.ReadInput(f, std::max<DWORD>(ch->inputLen, 32), 70)) {
                    HidBatteryReading r = parseFn(f);
                    if (r.valid || r.offline) {
                        r.kindOverride = BatteryDeviceKind::Headset;
                        if (r.nameOverride.empty()) r.nameOverride = label;
                        return r;
                    }
                }
            }
            return {};
        };

        const HidChannel* novaCh = d.FindChannel(0xFFC0, 0x01);
        if (!novaCh) novaCh = d.FindChannel(0xFFC0);
        if (novaCh) {
            if (d.pid == 0x12E0 || d.pid == 0x12E5 || d.pid == 0x225D) {
                return trySteel(novaCh, {0x06, 0xB0}, [](const std::vector<BYTE>& f) -> HidBatteryReading {
                    HidBatteryReading r;
                    if (f.size() < 16 || f[0] != 0x06 || f[1] != 0xB0) return r;
                    if (f[15] == 0x01) { r.offline = true; return r; }
                    if (f[6] <= 8) {
                        r.valid = true; r.capacity = std::clamp<int>(f[6] * 100 / 8, 1, 100);
                        r.charging = (f[15] == 0x02);
                    }
                    return r;
                }, L"SteelSeries Arctis Nova Pro");
            }
            if (d.pid == 0x2269 || d.pid == 0x226D || d.pid == 0x2232 || d.pid == 0x2253 || d.pid == 0x2255 || d.pid == 0x2264) {
                return trySteel(novaCh, {0x00, 0xB0}, [](const std::vector<BYTE>& f) -> HidBatteryReading {
                    HidBatteryReading r;
                    if (f.size() < 5) return r;
                    if (f[1] == 0x02) { r.offline = true; return r; }
                    r.valid = true; r.capacity = std::clamp<int>(f[3], 1, 100); r.charging = (f[4] == 0x01);
                    return r;
                }, L"SteelSeries Arctis Nova");
            }
            if (d.pid == 0x220E || d.pid == 0x2212 || d.pid == 0x2216 || d.pid == 0x2236) {
                return trySteel(novaCh, {0x00, 0xB0}, [](const std::vector<BYTE>& f) -> HidBatteryReading {
                    HidBatteryReading r;
                    if (f.size() < 4) return r;
                    if (f[1] == 0x01) { r.offline = true; return r; }
                    r.valid = true; r.capacity = std::clamp<int>(f[2] * 25, 1, 100); r.charging = (f[3] == 0x01);
                    return r;
                }, L"SteelSeries Arctis 7+");
            }
            // Nova 7 family
            if (d.pid == 0x2202 || d.pid == 0x2206 || d.pid == 0x220A || d.pid == 0x223A || d.pid == 0x2258 ||
                d.pid == 0x227A || d.pid == 0x227E || d.pid == 0x229E || d.pid == 0x22A1 || d.pid == 0x22A4 ||
                d.pid == 0x22A5 || d.pid == 0x22A9 || d.pid == 0x22AD || d.pid == 0x22A7 || d.pid == 0x2298) {
                const bool disc = (d.pid == 0x2202 || d.pid == 0x2206 || d.pid == 0x220A ||
                                   d.pid == 0x223A || d.pid == 0x227A || d.pid == 0x22A4);
                return trySteel(novaCh, {0x00, 0xB0}, [disc](const std::vector<BYTE>& f) -> HidBatteryReading {
                    HidBatteryReading r;
                    if (f.size() < 4) return r;
                    if (f[3] == 0x00) { r.offline = true; return r; }
                    r.valid = true;
                    r.capacity = disc ? std::clamp<int>(f[2] * 25, 1, 100) : std::clamp<int>(f[2], 1, 100);
                    r.charging = (f[3] == 0x01 || f[3] == 0x02);
                    return r;
                }, L"SteelSeries Arctis Nova 7");
            }
        }
        const HidChannel* ff43 = d.FindChannel(0xFF43, 0x0202);
        if (ff43 && (d.pid == 0x12B3 || d.pid == 0x12B6 || d.pid == 0x12D5 || d.pid == 0x12D7)) {
            return trySteel(ff43, {0x06, 0x12}, [](const std::vector<BYTE>& f) -> HidBatteryReading {
                HidBatteryReading r;
                if (f.size() < 4) return r;
                if (f[2] == 0x01) { r.offline = true; return r; }
                r.valid = true; r.capacity = std::clamp<int>(f[3], 1, 100);
                return r;
            }, L"SteelSeries Arctis 1");
        }
        if (ff43 && (d.pid == 0x1252 || d.pid == 0x1260 || d.pid == 0x1280 || d.pid == 0x12AD)) {
            return trySteel(ff43, {0x06, 0x18}, [](const std::vector<BYTE>& f) -> HidBatteryReading {
                HidBatteryReading r;
                if (f.size() < 3) return r;
                r.valid = true; r.capacity = std::clamp<int>(f[2], 1, 100);
                return r;
            }, L"SteelSeries Arctis 7");
        }
    }

    // HyperX Cloud Alpha Wireless / Cloud Flight / Cloud Flight S / Cloud II Wireless
    if (d.vid == 0x03F0 || d.vid == 0x0951) {
        if (d.vid == 0x03F0 && d.pid == 0x098D) {
            for (const auto& c : d.channels) {
                if (c.usagePage < 0xFF00) continue;
                HidIoHandle dev;
                if (!dev.Open(c.path, true)) continue;
                dev.DrainQueued(std::max<DWORD>(c.inputLen, 31));
                std::vector<BYTE> req(31, 0);
                req[0] = 0x21; req[1] = 0xBB; req[2] = 0x0B;
                if (!dev.WriteOutput(req, c.outputLen)) continue;
                std::vector<BYTE> f;
                uint64_t end = TickNowMs() + 500;
                while (TickNowMs() < end) {
                    if (dev.ReadInput(f, std::max<DWORD>(c.inputLen, 16), 70) &&
                        f.size() >= 4 && f[0] == 0x21 && f[1] == 0xBB && f[2] == 0x0B && f[3] > 0) {
                        HidBatteryReading r;
                        r.valid = true; r.capacity = std::clamp<int>(f[3], 1, 100);
                        r.kindOverride = BatteryDeviceKind::Headset;
                        r.nameOverride = L"HyperX Cloud Alpha Wireless";
                        return r;
                    }
                }
            }
        }
        if ((d.vid == 0x0951 && (d.pid == 0x16EA || d.pid == 0x16EB || d.pid == 0x1718 || d.pid == 0x0B92))) {
            const HidChannel* ch = d.FindChannel(0xFF13, 0x01);
            if (ch) {
                HidIoHandle dev;
                if (dev.Open(ch->path, true)) {
                    std::vector<BYTE> req(62, 0);
                    const BYTE hdr[16] = {0x06,0x00,0x02,0x00,0x9A,0x00,0x00,0x68,0x4A,0x8E,0x0A,0,0,0,0xBB,0x02};
                    memcpy(req.data(), hdr, 16);
                    dev.DrainQueued(64);
                    if (dev.WriteOutput(req, ch->outputLen)) {
                        std::vector<BYTE> f;
                        uint64_t end = TickNowMs() + 550;
                        while (TickNowMs() < end) {
                            if (dev.ReadInput(f, std::max<DWORD>(ch->inputLen, 20), 70) &&
                                f.size() >= 8 && f[0] != 0x0A && f[2] == 0xBB && f[3] == 0x02) {
                                if (f[7] > 0 && f[7] <= 100) {
                                    HidBatteryReading r;
                                    r.valid = true; r.capacity = f[7];
                                    r.kindOverride = BatteryDeviceKind::Headset;
                                    r.nameOverride = (d.pid == 0x1718) ? L"HyperX Cloud II Wireless" : L"HyperX Cloud Flight S";
                                    return r;
                                }
                            }
                        }
                    }
                }
            }
        }
        if ((d.vid == 0x0951 && (d.pid == 0x16C4 || d.pid == 0x1723 || d.pid == 0x1749)) ||
            (d.vid == 0x03F0 && d.pid == 0x0E90)) {
            static const std::vector<std::pair<int, int>> kFlightCurve = {
                {3975,100},{3900,80},{3800,50},{3700,25},{3648,8},{0,0}
            };
            for (const auto& c : d.channels) {
                if (c.usagePage < 0xFF00) continue;
                HidIoHandle dev;
                if (!dev.Open(c.path, true)) continue;
                std::vector<BYTE> req(20, 0);
                req[0] = 0x21; req[1] = 0xFF; req[2] = 0x05;
                dev.DrainQueued(20);
                if (!dev.WriteOutput(req, c.outputLen)) continue;
                std::vector<BYTE> f;
                uint64_t end = TickNowMs() + 500;
                while (TickNowMs() < end) {
                    if (dev.ReadInput(f, 20, 70) && (f.size() == 15 || f.size() == 20)) {
                        int mv = (static_cast<int>(f[3]) << 8) | f[4];
                        if (mv > 3000) {
                            HidBatteryReading r;
                            r.valid = true;
                            r.capacity = std::clamp(InterpolateCurve(mv, kFlightCurve), 1, 100);
                            r.charging = (mv > 0x100B);
                            r.kindOverride = BatteryDeviceKind::Headset;
                            r.nameOverride = L"HyperX Cloud Flight";
                            return r;
                        }
                    }
                }
            }
        }
    }
    return {};
}

bool IsFlydigiHidDevice(const HidLogicalDevice& d) {
    if (d.vid == 0x37D7) return true;
    if (d.vid == 0x04B4 && d.pid == 0x2412) return true;
    if (d.vid == 0x045E && d.pid == 0x028E) {
        return ContainsI(d.product, L"flydigi") || ContainsI(d.serial, L"flydigi") ||
               ContainsI(d.product, L"direwolf") || ContainsI(d.serial, L"direwolf") ||
               d.FindChannel(0xFFA0) != nullptr;
    }
    return false;
}

HidBatteryReading ParseFlydigiFrame(const std::vector<BYTE>& f, USHORT vid, USHORT pid) {
    HidBatteryReading r;
    if (f.size() < 4) return r;
    size_t off = (f[0] == 0x5A && f[1] == 0xA5) ? 0
               : (f.size() >= 5 && f[1] == 0x5A && f[2] == 0xA5 ? 1 : 999);
    if (off >= 2) return r;

    if (f[off + 2] == 0xEF && f.size() >= off + 9) {
        if (f[off + 7] != 1) {
            r.offline = true;
            return r;
        }
        BYTE bars = f[off + 8];
        if (bars >= 1 && bars <= 5) {
            r.valid = true;
            r.capacity = bars * 20;
            r.charging = false;
            r.kindOverride = BatteryDeviceKind::Controller;
            r.nameOverride = L"Flydigi Controller";
            return r;
        }
        if (bars == 6) {
            r.valid = true;
            r.capacity = 50;
            r.charging = true;
            r.kindOverride = BatteryDeviceKind::Controller;
            r.nameOverride = L"Flydigi Controller";
            return r;
        }
        return r;
    }

    if (f[off + 2] == 0x01 && f.size() >= off + 12) {
        int st = f[off + 11] >> 4;
        if (st <= 2) {
            int lo = f[off + 11] & 0x0F;
            int mult = ((vid == 0x37D7 && pid == 0x2502) || lo > 5) ? 10 : 20;
            int cap = (st == 2) ? 100 : lo * mult;
            if (st == 1 && cap == 0) cap = 5;
            if (cap >= 1 && cap <= 100) {
                r.valid = true;
                r.capacity = cap;
                r.charging = (st == 1);
                r.kindOverride = BatteryDeviceKind::Controller;
                return r;
            }
        }
    }
    return r;
}

std::wstring ResolveFlydigiName(const HidLogicalDevice& d) {
    if (ContainsI(d.product, L"direwolf") || ContainsI(d.serial, L"direwolf")) return L"Flydigi Direwolf 3";
    if (!d.product.empty() && !ContainsI(d.product, L"usb")) return d.product;
    return L"Flydigi Controller";
}

// --- Driver 11: Nintendo Switch Pro / Joy-Con (057e) & Flydigi / 8BitDo (controllers.js) ---
HidBatteryReading ReadOtherControllers(const HidLogicalDevice& d) {
    // Nintendo Switch Pro / Joy-Con
    if (d.vid == 0x057E && (d.pid == 0x2009 || d.pid == 0x2006 || d.pid == 0x2007)) {
        const HidChannel* ch = d.FindChannel(0x01, 0x05);
        if (!ch) ch = d.FindChannel(0x01, 0x04);
        if (!ch) return {};
        HidIoHandle dev;
        if (!dev.Open(ch->path, true)) return {};
        static BYTE s_nCounter = 0;
        s_nCounter = (s_nCounter + 1) & 0x0F;
        std::vector<BYTE> req = {0x01, s_nCounter, 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, 0x02};
        dev.DrainQueued(std::max<DWORD>(ch->inputLen, 64));
        if (!dev.WriteOutput(req, ch->outputLen)) return {};
        static const int kLevels[5] = {10, 25, 50, 75, 100};
        std::vector<BYTE> f;
        uint64_t end = TickNowMs() + 700;
        while (TickNowMs() < end) {
            if (dev.ReadInput(f, std::max<DWORD>(ch->inputLen, 16), 80) &&
                f.size() >= 3 && (f[0] == 0x21 || f[0] == 0x30)) {
                int lv = f[2] >> 5;
                if (lv <= 4) {
                    HidBatteryReading r;
                    r.valid = true; r.capacity = kLevels[lv]; r.charging = (f[2] & 0x10) != 0;
                    r.kindOverride = BatteryDeviceKind::Controller;
                    r.nameOverride = (d.pid == 0x2009) ? L"Switch Pro Controller" : L"Nintendo Joy-Con";
                    return r;
                }
            }
        }
    }
    // Flydigi Direwolf / Vader / Apex / Charging Dock (37d7:*, 04b4:2412, Flydigi 045e:028e vendor iface)
    if (IsFlydigiHidDevice(d)) {
        std::vector<const HidChannel*> chs;
        for (const auto& c : d.channels) {
            if (c.usagePage == 0xFFA0 && c.usage == 0x01) chs.insert(chs.begin(), &c);
            else if (c.usagePage == 0xFFA0) chs.push_back(&c);
        }
        for (const auto& c : d.channels) {
            if (c.usagePage >= 0xFF00 && c.usagePage != 0xFFA0) chs.push_back(&c);
        }

        const bool isDock = (d.vid == 0x37D7 && d.pid == 0x6001);
        const std::vector<BYTE> rids = (d.pid == 0x2501) ? std::vector<BYTE>{0x03, 0x00}
                                                         : std::vector<BYTE>{0x00, 0x03};
        for (const auto* ch : chs) {
            if (ch->inputLen == 0) continue;
            HidIoHandle dev;
            if (!dev.Open(ch->path, !isDock) && !dev.Open(ch->path, false)) continue;

            const DWORD inLen = std::max<DWORD>(ch->inputLen, 32);
            std::vector<BYTE> f;
            if (isDock) {
                uint64_t end = TickNowMs() + 900;
                while (TickNowMs() < end && !g_stopFlag.load()) {
                    if (dev.ReadInput(f, inLen, 80)) {
                        auto parsed = ParseFlydigiFrame(f, d.vid, d.pid);
                        if (parsed.valid || parsed.offline) {
                            if (parsed.valid && parsed.nameOverride.empty()) parsed.nameOverride = ResolveFlydigiName(d);
                            return parsed;
                        }
                    }
                }
                continue;
            }

            dev.DrainQueued(inLen);
            bool sentAny = false;
            for (BYTE rid : rids) {
                for (BYTE tail : {BYTE(0x03), BYTE(0x00)}) {
                    std::vector<BYTE> req = {rid, 0x5A, 0xA5, 0x01, 0x02, tail};
                    if (dev.WriteOutput(req, ch->outputLen) || dev.SendOutputControl(req, ch->outputLen)) {
                        sentAny = true;
                        uint64_t end = TickNowMs() + 260;
                        while (TickNowMs() < end && !g_stopFlag.load()) {
                            if (dev.ReadInput(f, inLen, 60)) {
                                auto parsed = ParseFlydigiFrame(f, d.vid, d.pid);
                                if (parsed.valid) {
                                    parsed.nameOverride = ResolveFlydigiName(d);
                                    return parsed;
                                }
                            }
                        }
                    }
                }
            }
            if (!sentAny) {
                // Passive listen in case vendor channel streams 5A A5 status frames on its own
                if (dev.ReadInput(f, inLen, 100)) {
                    auto parsed = ParseFlydigiFrame(f, d.vid, d.pid);
                    if (parsed.valid) {
                        parsed.nameOverride = ResolveFlydigiName(d);
                        return parsed;
                    }
                }
            }
        }
    }
    // 8BitDo Ultimate 2 / 3 in D-input mode
    if (d.vid == 0x2DC8 && (d.pid == 0x6012 || d.pid == 0x6011 || d.pid == 0x202F)) {
        for (const auto& c : d.channels) {
            if (c.usagePage == 0x01 && c.inputLen >= 15) {
                HidIoHandle dev;
                if (!dev.Open(c.path, false)) continue;
                std::vector<BYTE> f;
                if (dev.ReadInput(f, c.inputLen, 150) && f.size() >= 15 &&
                    (f[0] == 0x01 || f[0] == 0x03 || f[0] == 0x04)) {
                    int cap = f[14] & 0x7F;
                    if (cap >= 1 && cap <= 100) {
                        HidBatteryReading r;
                        r.valid = true; r.capacity = cap; r.charging = (cap < 100 && (f[14] & 0x80) != 0);
                        r.kindOverride = BatteryDeviceKind::Controller;
                        return r;
                    }
                }
            }
        }
    }
    return {};
}

void ScanHidDevices(std::vector<BatteryDeviceInfo>& out) {
    auto logicals = EnumerateHidLogicalDevices();
    std::set<std::wstring> activeKeys;

    for (const auto& d : logicals) {
        HidBatteryReading r;
        if (d.vid == 0x1D57) r = ReadBeken(d);
        else if (d.vid == 0x046D) {
            r = ReadLogitechF2(d);
            if (!r.valid && !r.offline) r = ReadLogitechHidpp(d);
        }
        else if (d.vid == 0x9886) r = ReadLogitechF2(d);
        else if (d.vid == 0x1532) r = ReadRazer(d);
        else if (d.vid == 0x054C || d.vid == 0x12BA) {
            r = ReadSonyHeadset(d);
            if (!r.valid && !r.offline) r = ReadSonyController(d);
        }
        else if (d.vid == 0x0B05 && d.pid == 0x1ACE) r = ReadAsusRogOmni(d);
        else if (d.vid == 0x1038 || d.vid == 0x03F0 || d.vid == 0x0951) r = ReadHeadsetsTable(d);
        else if (d.vid == 0x057E || d.vid == 0x2DC8 || IsFlydigiHidDevice(d)) r = ReadOtherControllers(d);
        if (!r.valid && !r.offline) r = ReadCompxOrKysona(d);

        std::wstring cid = L"hid:" + d.key;
        if (r.valid) {
            activeKeys.insert(cid);
            std::wstring devName = !r.nameOverride.empty() ? r.nameOverride : d.product;
            if (devName.empty()) devName = L"Wireless Device";

            BatteryDeviceKind kind = r.kindOverride;
            if (kind == BatteryDeviceKind::Unknown) {
                bool hasMouse = d.FindChannel(0x01, 0x02) != nullptr;
                bool hasKb = d.FindChannel(0x01, 0x06) != nullptr;
                BatteryDeviceKind fallback = hasMouse && !hasKb ? BatteryDeviceKind::Mouse
                    : (hasKb && !hasMouse ? BatteryDeviceKind::Keyboard : BatteryDeviceKind::Mouse);
                kind = InferKindFromName(devName, fallback);
            }

            BatteryDeviceInfo info;
            info.id = cid;
            info.name = devName;
            info.kind = kind;
            info.capacity = std::clamp(r.capacity, 0, 100);
            info.charging = r.charging;
            info.online = true;
            info.source = L"HID";
            g_hidCache[cid] = {info, TickNowMs()};
            out.push_back(std::move(info));
        } else if (!r.offline) {
            // If dongle is still attached but device napped briefly, keep cached reading up to 15 min
            auto it = g_hidCache.find(cid);
            if (it != g_hidCache.end() && (TickNowMs() - it->second.lastSeenAtMs) < 15 * 60 * 1000) {
                BatteryDeviceInfo cached = it->second.info;
                cached.charging = false;
                activeKeys.insert(cid);
                out.push_back(std::move(cached));
            }
        } else {
            g_hidCache.erase(cid);
        }
    }

    // Drop stale cache entries for unplugged receivers
    for (auto it = g_hidCache.begin(); it != g_hidCache.end(); ) {
        bool stillPresent = false;
        for (const auto& d : logicals) {
            if ((L"hid:" + d.key) == it->first) { stillPresent = true; break; }
        }
        if (!stillPresent) it = g_hidCache.erase(it);
        else ++it;
    }
}

void RunBatteryScanOnce() {
    std::vector<BatteryDeviceInfo> scanned;
    std::set<std::wstring> seenMacs;
    ScanLaptopBattery(scanned);
    ScanPnPBluetooth(scanned, seenMacs);
    ScanXInput(scanned);
    ScanHidDevices(scanned);

    // Deduplicate by id, drop coarse XInput bucket when exact Controller reading exists, & sort consistently
    bool hasExactController = false;
    for (const auto& d : scanned) {
        if (d.kind == BatteryDeviceKind::Controller && d.source != L"XInput") {
            hasExactController = true;
            break;
        }
    }
    std::vector<BatteryDeviceInfo> unique;
    std::set<std::wstring> seenIds;
    for (auto& d : scanned) {
        if (hasExactController && d.source == L"XInput") continue;
        if (seenIds.insert(d.id).second) {
            unique.push_back(std::move(d));
        }
    }
    auto kindRank = [](BatteryDeviceKind k) {
        switch (k) {
        case BatteryDeviceKind::Headset: return 0;
        case BatteryDeviceKind::Mouse: return 1;
        case BatteryDeviceKind::Keyboard: return 2;
        case BatteryDeviceKind::Controller: return 3;
        case BatteryDeviceKind::Laptop: return 4;
        default: return 5;
        }
    };
    std::sort(unique.begin(), unique.end(), [&](const BatteryDeviceInfo& a, const BatteryDeviceInfo& b) {
        int ra = kindRank(a.kind), rb = kindRank(b.kind);
        if (ra != rb) return ra < rb;
        return a.name < b.name;
    });

    {
        std::lock_guard<std::mutex> lock(g_batMutex);
        g_batteries = unique;
    }

    // Threshold / charging notifications (notifier.js port)
    struct NotifyMem {
        bool wasLow = false;
        int wasCharging = -1; // -1 unknown baseline, 0 no, 1 yes
        uint64_t lastChgAlertMs = 0;
        bool wasFullAlerted = false;
    };
    static std::unordered_map<std::wstring, NotifyMem> s_notifyMem;
    if (g_notifyEnabled.load()) {
        BatteryNotifyCallback cbCopy;
        {
            std::lock_guard<std::mutex> cLock(g_notifyCbMtx);
            cbCopy = g_notifyCb;
        }
        if (cbCopy) {
            constexpr int kLowThreshold = 20;
            constexpr int kLowRecover = 5;
            const uint64_t nowMs = TickNowMs();
            for (const auto& dev : unique) {
                if (!dev.online || dev.capacity < 0) continue;
                auto& nm = s_notifyMem[dev.id];
                const bool isLow = (dev.capacity <= kLowThreshold && !dev.charging);
                if (isLow && !nm.wasLow) {
                    cbCopy(L"Низкий заряд батареи",
                           dev.name + L": осталось " + std::to_wstring(dev.capacity) + L"%. Пора зарядить.",
                           true);
                }
                if (isLow) nm.wasLow = true;
                else if (dev.charging || dev.capacity >= kLowThreshold + kLowRecover) nm.wasLow = false;

                if (nm.wasCharging == 0 && dev.charging &&
                    (nm.lastChgAlertMs == 0 || (nowMs - nm.lastChgAlertMs) >= 5 * 60 * 1000)) {
                    nm.lastChgAlertMs = nowMs;
                    cbCopy(L"Зарядка подключена",
                           dev.name + L" заряжается (" + std::to_wstring(dev.capacity) + L"%).",
                           false);
                }
                if (dev.charging && dev.capacity >= 98 && !nm.wasFullAlerted) {
                    nm.wasFullAlerted = true;
                    cbCopy(L"Устройство заряжено",
                           dev.name + L": " + std::to_wstring(dev.capacity) + L"%.",
                           false);
                } else if (!dev.charging || dev.capacity < 95) {
                    nm.wasFullAlerted = false;
                }
                nm.wasCharging = dev.charging ? 1 : 0;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 4. PC Telemetry (CPU / GPU / RAM / Temp)
// ---------------------------------------------------------------------------
struct NvapiDirect {
    using PFN_QueryInterface = void* (__cdecl*)(uint32_t);
    using PFN_Init = int(__cdecl*)();
    using PFN_Call2 = int(__cdecl*)(void*, void*);
    using PFN_Call3 = int(__cdecl*)(void*, uint32_t, void*);

    HMODULE mod = nullptr;
    void* gpu = nullptr;
    PFN_Call2 pstates = nullptr;
    PFN_Call3 thermal = nullptr;
    PFN_Call2 memory = nullptr;
    PFN_Call2 fans = nullptr;
    PFN_Call2 power = nullptr;
    int tdpW = 0;
    std::wstring name;
    bool ready = false;

    static std::wstring CleanGpuName(const char* raw) {
        if (!raw || !*raw) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, raw, -1, nullptr, 0);
        if (n <= 1) return {};
        std::wstring s(n - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, raw, -1, &s[0], n);
        auto eraseAll = [&](const wchar_t* tok) {
            size_t len = wcslen(tok);
            size_t pos = 0;
            while ((pos = s.find(tok, pos)) != std::wstring::npos) s.erase(pos, len);
        };
        eraseAll(L"NVIDIA ");
        eraseAll(L"GeForce ");
        return s;
    }

    void Init() {
        if (mod) return;
        wchar_t winDir[MAX_PATH]{};
        GetWindowsDirectoryW(winDir, MAX_PATH);
        std::wstring path = std::wstring(winDir) + L"\\System32\\nvapi64.dll";
        mod = LoadLibraryW(path.c_str());
        if (!mod) mod = LoadLibraryW(L"nvapi64.dll");
        if (!mod) return;
        auto q = reinterpret_cast<PFN_QueryInterface>(GetProcAddress(mod, "nvapi_QueryInterface"));
        if (!q) { FreeLibrary(mod); mod = nullptr; return; }
        auto init = reinterpret_cast<PFN_Init>(q(0x0150E828));
        auto enumGpus = reinterpret_cast<PFN_Call2>(q(0xE5AC921F));
        auto getName = reinterpret_cast<PFN_Call2>(q(0xCEEE8E9F));
        pstates = reinterpret_cast<PFN_Call2>(q(0x60DED2ED));
        thermal = reinterpret_cast<PFN_Call3>(q(0xE3640A56));
        memory = reinterpret_cast<PFN_Call2>(q(0x07F9B368));
        fans = reinterpret_cast<PFN_Call2>(q(0x35AED5E8));
        power = reinterpret_cast<PFN_Call2>(q(0xEDCF624E));
        if (!init || !enumGpus || !pstates || init() != 0) {
            FreeLibrary(mod); mod = nullptr; return;
        }
        void* gpus[64]{};
        uint32_t cnt = 0;
        if (enumGpus(gpus, &cnt) != 0 || cnt < 1 || !gpus[0]) {
            FreeLibrary(mod); mod = nullptr; return;
        }
        gpu = gpus[0];
        if (getName) {
            char nb[96]{};
            getName(gpu, nb);
            name = CleanGpuName(nb);
        }
        uint32_t pb[18]{};
        pb[0] = (18U * 4U) | (1U << 16);
        if (pstates(gpu, pb) == 0 && pb[2] != 0) {
            ready = true;
        } else {
            gpu = nullptr;
            FreeLibrary(mod); mod = nullptr;
        }
    }

    void Poll(int& gpuPct, int& tempC, float& vramUsedGb, float& vramTotalGb, int& powerW, int& powerPct, int& fanRpm) {
        if (!ready || !gpu || !pstates) return;
        uint32_t pb[18]{};
        pb[0] = (18U * 4U) | (1U << 16);
        if (pstates(gpu, pb) == 0 && pb[2] != 0) {
            gpuPct = std::clamp<int>(static_cast<int>(pb[3]), 0, 100);
        }
        if (thermal) {
            uint32_t tb[17]{};
            tb[0] = (17U * 4U) | (2U << 16);
            if (thermal(gpu, 15, tb) == 0 && tb[1] != 0) {
                int tc = static_cast<int>(static_cast<int32_t>(tb[5]));
                if (tc > 0 && tc < 130) tempC = tc;
            }
        }
        if (memory) {
            uint32_t mb[8]{};
            mb[0] = (8U * 4U) | (3U << 16);
            if (memory(gpu, mb) == 0 && mb[1] > 0) {
                uint32_t avail = std::min(mb[5], mb[1]);
                vramTotalGb = static_cast<float>(mb[1]) / 1048576.0f;
                vramUsedGb = static_cast<float>(mb[1] - avail) / 1048576.0f;
            }
        }
        if (fans) {
            uint32_t fb[426]{};
            fb[0] = (426U * 4U) | (1U << 16);
            if (fans(gpu, fb) == 0 && fb[1] != 0 && fb[11] <= 10000U) {
                fanRpm = static_cast<int>(fb[11]);
            }
        }
        if (power) {
            uint32_t wb[18]{};
            wb[0] = (18U * 4U) | (1U << 16);
            if (power(gpu, wb) == 0 && wb[1] > 0) {
                for (uint32_t i = 0; i < std::min<uint32_t>(wb[1], 4U); ++i) {
                    if (wb[2 + 4 * i] == 0) {
                        int pct = static_cast<int>(wb[4 + 4 * i] / 1000U);
                        if (pct >= 0 && pct <= 300) powerPct = pct;
                        if (tdpW > 0 && pct >= 0) powerW = (pct * tdpW) / 100;
                        break;
                    }
                }
            }
        }
    }

    void Cleanup() {
        ready = false;
        gpu = nullptr;
        if (mod) { FreeLibrary(mod); mod = nullptr; }
    }
};

struct D3dkmtGpuReader {
    struct AdapterInfo { uint32_t handle; uint32_t low; int32_t high; uint32_t sources; int32_t precise; };
    struct EnumArgs { uint32_t count; AdapterInfo* list; };
    struct QueryArgs { uint32_t handle; uint32_t kind; void* data; uint32_t size; };
    struct PerfData { uint32_t index; uint64_t freq[5]; uint32_t fan; uint32_t power; uint32_t temp; uint8_t state; };
    using PFN_Kmt = int(WINAPI*)(void*);

    HMODULE gdi = nullptr;
    PFN_Kmt queryFn = nullptr;
    PFN_Kmt closeFn = nullptr;
    uint32_t handle = 0;
    std::wstring luidSub;
    std::wstring name;
    float vramTotalGb = -1.0f;
    bool ready = false;

    void Init() {
        if (gdi) return;
        gdi = GetModuleHandleW(L"gdi32.dll");
        if (!gdi) return;
        auto enumFn = reinterpret_cast<PFN_Kmt>(GetProcAddress(gdi, "D3DKMTEnumAdapters2"));
        queryFn = reinterpret_cast<PFN_Kmt>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
        closeFn = reinterpret_cast<PFN_Kmt>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
        if (!enumFn || !queryFn || !closeFn) return;
        EnumArgs ea{0, nullptr};
        if (enumFn(&ea) != 0 || ea.count == 0) return;
        std::vector<AdapterInfo> list(ea.count);
        ea.list = list.data();
        if (enumFn(&ea) != 0) return;

        uint64_t bestMem = 0;
        AdapterInfo best{};
        std::wstring bestName;
        std::set<std::pair<int32_t, uint32_t>> seen;
        for (uint32_t i = 0; i < ea.count; ++i) {
            const AdapterInfo& a = list[i];
            auto info = [&](uint32_t k, void* d, uint32_t sz) {
                QueryArgs q{a.handle, k, d, sz};
                return queryFn(&q) == 0;
            };
            uint32_t kind = 0;
            uint64_t seg[3]{};
            std::vector<wchar_t> reg(1040, 0);
            bool dup = !seen.insert({a.high, a.low}).second;
            bool ok = !dup && info(15, &kind, 4) && ((kind & 4U) == 0) && info(8, reg.data(), 2080);
            uint32_t drop = a.handle;
            if (ok && reg[0]) {
                info(3, seg, sizeof(seg));
                if (!handle || seg[0] > bestMem) {
                    if (handle) closeFn(&handle);
                    bestMem = seg[0];
                    best = a;
                    handle = a.handle;
                    bestName = reg.data();
                    drop = 0;
                }
            }
            if (drop) closeFn(&drop);
        }
        if (handle) {
            wchar_t lbuf[64]{};
            _snwprintf_s(lbuf, _TRUNCATE, L"luid_0x%08X_0x%08X_", static_cast<uint32_t>(best.high), best.low);
            luidSub = lbuf;
            name = bestName;
            if (bestMem > 0) vramTotalGb = static_cast<float>(bestMem / (1024.0 * 1024.0 * 1024.0));
            ready = true;
        }
    }

    void PollPerf(int& tempC, int& powerW, int& fanRpm) const {
        if (!ready || !queryFn) return;
        PerfData p{};
        QueryArgs q{handle, 62, &p, static_cast<uint32_t>(sizeof(PerfData))};
        if (queryFn(&q) == 0) {
            if (tempC < 0 && p.temp > 0 && p.temp < 1500) {
                tempC = static_cast<int>(std::lround(p.temp / 10.0));
            }
            if (powerW < 0 && p.power > 0 && p.power <= 5000) {
                powerW = static_cast<int>(std::lround(p.power / 10.0));
            }
            if (fanRpm < 0 && p.fan > 0 && p.fan <= 10000) {
                fanRpm = static_cast<int>(p.fan);
            }
        }
    }

    void Cleanup() {
        if (handle && closeFn) { closeFn(&handle); handle = 0; }
        ready = false;
    }
};

struct NvmlUtilization { unsigned int gpu; unsigned int memory; };
using PFN_nvmlInit_v2 = int(*)();
using PFN_nvmlShutdown = int(*)();
using PFN_nvmlDeviceGetHandleByIndex_v2 = int(*)(unsigned int, void**);
using PFN_nvmlDeviceGetUtilizationRates = int(*)(void*, NvmlUtilization*);
using PFN_nvmlDeviceGetTemperature = int(*)(void*, int, unsigned int*);
using PFN_nvmlDeviceGetName = int(*)(void*, char*, unsigned int);

struct NvmlApi {
    HMODULE mod = nullptr;
    PFN_nvmlInit_v2 init = nullptr;
    PFN_nvmlShutdown shutdown = nullptr;
    PFN_nvmlDeviceGetHandleByIndex_v2 getHandle = nullptr;
    PFN_nvmlDeviceGetUtilizationRates getUtil = nullptr;
    PFN_nvmlDeviceGetTemperature getTemp = nullptr;
    PFN_nvmlDeviceGetName getName = nullptr;
    void* dev = nullptr;
    std::wstring name;
    bool ready = false;

    void Init() {
        if (mod) return;
        mod = LoadLibraryW(L"nvml.dll");
        if (!mod) {
            wchar_t pf[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) {
                std::wstring alt = std::wstring(pf) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
                mod = LoadLibraryW(alt.c_str());
            }
        }
        if (!mod) return;
        init = reinterpret_cast<PFN_nvmlInit_v2>(GetProcAddress(mod, "nvmlInit_v2"));
        shutdown = reinterpret_cast<PFN_nvmlShutdown>(GetProcAddress(mod, "nvmlShutdown"));
        getHandle = reinterpret_cast<PFN_nvmlDeviceGetHandleByIndex_v2>(GetProcAddress(mod, "nvmlDeviceGetHandleByIndex_v2"));
        getUtil = reinterpret_cast<PFN_nvmlDeviceGetUtilizationRates>(GetProcAddress(mod, "nvmlDeviceGetUtilizationRates"));
        getTemp = reinterpret_cast<PFN_nvmlDeviceGetTemperature>(GetProcAddress(mod, "nvmlDeviceGetTemperature"));
        getName = reinterpret_cast<PFN_nvmlDeviceGetName>(GetProcAddress(mod, "nvmlDeviceGetName"));
        if (init && getHandle && init() == 0 && getHandle(0, &dev) == 0 && dev) {
            ready = true;
            if (getName) {
                char buf[128]{};
                if (getName(dev, buf, sizeof(buf)) == 0) {
                    int n = MultiByteToWideChar(CP_UTF8, 0, buf, -1, nullptr, 0);
                    if (n > 1) {
                        name.resize(n - 1);
                        MultiByteToWideChar(CP_UTF8, 0, buf, -1, &name[0], n);
                    }
                }
            }
        }
    }

    void Poll(int& gpuPct, int& tempC) {
        if (!ready || !dev) return;
        if (getUtil) {
            NvmlUtilization u{};
            if (getUtil(dev, &u) == 0) gpuPct = std::clamp<int>(u.gpu, 0, 100);
        }
        if (getTemp) {
            unsigned int tc = 0;
            if (getTemp(dev, 0 /*NVML_TEMPERATURE_GPU*/, &tc) == 0 && tc > 0 && tc < 130) {
                tempC = static_cast<int>(tc);
            }
        }
    }

    void Cleanup() {
        if (ready && shutdown) shutdown();
        ready = false;
        dev = nullptr;
        if (mod) { FreeLibrary(mod); mod = nullptr; }
    }
};

struct PdhFallback {
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER gpuCounter = nullptr;
    PDH_HCOUNTER vramCounter = nullptr;
    PDH_HCOUNTER tempCounter = nullptr;
    std::wstring luidFilter;
    std::vector<BYTE> scratch;
    bool initialized = false;
    bool collectedOnce = false;

    void Init(bool needGpu, bool needTemp, const std::wstring& gpuLuid = {}) {
        if (initialized) return;
        luidFilter = gpuLuid;
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return;
        if (needGpu) {
            PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &gpuCounter);
            PdhAddEnglishCounterW(query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &vramCounter);
        }
        if (needTemp) {
            PdhAddEnglishCounterW(query, L"\\Thermal Zone Information(*)\\Temperature", 0, &tempCounter);
        }
        scratch.reserve(16384);
        PdhCollectQueryData(query);
        initialized = true;
    }

    void Poll(int& gpuPct, float& vramUsedGb, int& tempC, bool wantGpu, bool wantTemp) {
        if (!initialized || !query) return;
        if (!wantGpu && !wantTemp) return;
        if (PdhCollectQueryData(query) != ERROR_SUCCESS) return;
        if (!collectedOnce) { collectedOnce = true; return; }

        if (wantGpu && gpuCounter && gpuPct < 0) {
            DWORD bufSz = 0, cnt = 0;
            if (PdhGetFormattedCounterArrayW(gpuCounter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bufSz, &cnt, nullptr) == PDH_MORE_DATA && bufSz > 0) {
                if (scratch.size() < bufSz) scratch.resize(bufSz);
                auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(scratch.data());
                if (PdhGetFormattedCounterArrayW(gpuCounter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bufSz, &cnt, items) == ERROR_SUCCESS) {
                    std::unordered_map<std::wstring, double> byEngine;
                    for (DWORD i = 0; i < cnt; ++i) {
                        if (items[i].FmtValue.CStatus > 1 || !items[i].szName) continue;
                        std::wstring name(items[i].szName);
                        if (!luidFilter.empty() && name.find(luidFilter) == std::wstring::npos) continue;
                        size_t engPos = name.rfind(L"_eng_");
                        std::wstring eng = (engPos != std::wstring::npos) ? name.substr(engPos) : name;
                        byEngine[eng] += std::max(0.0, items[i].FmtValue.doubleValue);
                    }
                    double maxEng = 0.0;
                    for (const auto& kv : byEngine) maxEng = std::max(maxEng, kv.second);
                    gpuPct = std::clamp(static_cast<int>(std::lround(maxEng)), 0, 100);
                }
            }
        }
        if (wantGpu && vramCounter && vramUsedGb < 0.0f) {
            DWORD bufSz = 0, cnt = 0;
            if (PdhGetFormattedCounterArrayW(vramCounter, PDH_FMT_DOUBLE, &bufSz, &cnt, nullptr) == PDH_MORE_DATA && bufSz > 0) {
                if (scratch.size() < bufSz) scratch.resize(bufSz);
                auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(scratch.data());
                if (PdhGetFormattedCounterArrayW(vramCounter, PDH_FMT_DOUBLE, &bufSz, &cnt, items) == ERROR_SUCCESS) {
                    double totalBytes = 0.0;
                    for (DWORD i = 0; i < cnt; ++i) {
                        if (items[i].FmtValue.CStatus > 1 || !items[i].szName) continue;
                        std::wstring name(items[i].szName);
                        if (!luidFilter.empty() && name.find(luidFilter) == std::wstring::npos) continue;
                        totalBytes += std::max(0.0, items[i].FmtValue.doubleValue);
                    }
                    if (totalBytes > 0.0) vramUsedGb = static_cast<float>(totalBytes / (1024.0 * 1024.0 * 1024.0));
                }
            }
        }
        if (wantTemp && tempCounter && tempC < 0) {
            DWORD bufSz = 0, cnt = 0;
            if (PdhGetFormattedCounterArrayW(tempCounter, PDH_FMT_DOUBLE, &bufSz, &cnt, nullptr) == PDH_MORE_DATA && bufSz > 0) {
                if (scratch.size() < bufSz) scratch.resize(bufSz);
                auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(scratch.data());
                if (PdhGetFormattedCounterArrayW(tempCounter, PDH_FMT_DOUBLE, &bufSz, &cnt, items) == ERROR_SUCCESS) {
                    double maxC = -1.0;
                    for (DWORD i = 0; i < cnt; ++i) {
                        if (items[i].FmtValue.CStatus == ERROR_SUCCESS) {
                            double v = items[i].FmtValue.doubleValue;
                            // Thermal Zone reports Kelvin (e.g. 320.1) or deciKelvin
                            double c = (v > 1000.0) ? (v / 10.0 - 273.15) : (v > 150.0 ? (v - 273.15) : v);
                            if (c > 15.0 && c < 120.0 && c > maxC) maxC = c;
                        }
                    }
                    if (maxC > 0.0) tempC = static_cast<int>(std::lround(maxC));
                }
            }
        }
    }

    void Cleanup() {
        if (query) { PdhCloseQuery(query); query = nullptr; }
        gpuCounter = nullptr;
        vramCounter = nullptr;
        tempCounter = nullptr;
        scratch.clear();
        scratch.shrink_to_fit();
        initialized = false;
    }
};

uint64_t FtToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

DWORD WINAPI BatteryThreadProc(LPVOID) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    bool ranInitial = false;
    while (!g_stopFlag.load()) {
        const bool activeBat = g_needBatteries.load() || g_notifyEnabled.load() || !ranInitial;
        if (activeBat) {
            RunBatteryScanOnce();
            ranInitial = true;
        }
        DWORD waitMs = activeBat ? (g_specsFast.load() ? 10000 : 6000) : 20000;
        if (g_batWakeEvent) WaitForSingleObject(g_batWakeEvent, waitMs);
        else Sleep(waitMs);
    }
    winrt::uninit_apartment();
    return 0;
}

DWORD WINAPI SpecsThreadProc(LPVOID) {
    NvapiDirect nvapi;
    nvapi.Init();
    NvmlApi nvml;
    if (!nvapi.ready) nvml.Init();
    D3dkmtGpuReader kmt;
    if (!nvapi.ready) kmt.Init();
    PdhFallback pdh;
    pdh.Init(!nvapi.ready && !nvml.ready, true, kmt.luidSub);

    FILETIME prevIdle{}, prevKern{}, prevUser{};
    GetSystemTimes(&prevIdle, &prevKern, &prevUser);
    Sleep(180);

    bool wasCpuHot = false;
    bool wasGpuHot = false;
    uint64_t lastCpuAlertMs = 0;
    uint64_t lastGpuAlertMs = 0;

    while (!g_stopFlag.load()) {
        const bool alertsOn = g_notifyEnabled.load();
        const bool wantGpu = g_needGpuSpec.load() || alertsOn;
        const bool wantTemp = g_needTempSpec.load() || alertsOn;

        FILETIME idle{}, kern{}, user{};
        int cpuPct = 0;
        if (GetSystemTimes(&idle, &kern, &user)) {
            uint64_t dIdle = FtToU64(idle) - FtToU64(prevIdle);
            uint64_t dKern = FtToU64(kern) - FtToU64(prevKern);
            uint64_t dUser = FtToU64(user) - FtToU64(prevUser);
            uint64_t dTotal = dKern + dUser;
            if (dTotal > 0 && dTotal >= dIdle) {
                cpuPct = std::clamp(static_cast<int>(std::lround(((dTotal - dIdle) * 100.0) / dTotal)), 0, 100);
            }
            prevIdle = idle; prevKern = kern; prevUser = user;
        }

        MEMORYSTATUSEX ms{sizeof(ms)};
        float ramUsed = 0.0f, ramTotal = 0.0f;
        if (GlobalMemoryStatusEx(&ms)) {
            constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
            ramTotal = static_cast<float>(ms.ullTotalPhys / kGb);
            ramUsed = static_cast<float>((ms.ullTotalPhys - ms.ullAvailPhys) / kGb);
        }

        int gpuPct = -1;
        int gpuTempC = -1;
        float vramUsedGb = -1.0f;
        float vramTotalGb = kmt.vramTotalGb;
        int powerW = -1;
        int powerPct = -1;
        int fanRpm = -1;
        int fanPct = -1;
        if (wantGpu) {
            if (nvapi.ready) nvapi.Poll(gpuPct, gpuTempC, vramUsedGb, vramTotalGb, powerW, powerPct, fanRpm);
            else if (nvml.ready) nvml.Poll(gpuPct, gpuTempC);
            if (!nvapi.ready && kmt.ready) kmt.PollPerf(gpuTempC, powerW, fanRpm);
        }

        int pdhGpuPct = gpuPct;
        int cpuTempC = -1;
        pdh.Poll(pdhGpuPct, vramUsedGb, cpuTempC, wantGpu && !nvapi.ready && !nvml.ready, wantTemp);
        if (gpuPct < 0) gpuPct = pdhGpuPct;
        int dispTempC = (gpuTempC > 0 && cpuTempC > 0) ? std::max(gpuTempC, cpuTempC)
                      : (gpuTempC > 0 ? gpuTempC : cpuTempC);

        {
            std::lock_guard<std::mutex> lock(g_specMutex);
            g_specs.cpuPercent = cpuPct;
            g_specs.gpuPercent = gpuPct;
            g_specs.ramUsedGb = ramUsed;
            g_specs.ramTotalGb = ramTotal;
            g_specs.cpuTempCelsius = cpuTempC;
            g_specs.gpuTempCelsius = gpuTempC;
            g_specs.tempCelsius = dispTempC;
            g_specs.gpuVramUsedGb = vramUsedGb;
            g_specs.gpuVramTotalGb = vramTotalGb;
            g_specs.gpuPowerW = powerW;
            g_specs.gpuPowerPct = powerPct;
            g_specs.gpuFanRpm = fanRpm;
            g_specs.gpuFanPct = fanPct;
            if (!nvapi.name.empty()) g_specs.gpuName = nvapi.name;
            else if (!nvml.name.empty()) g_specs.gpuName = nvml.name;
            else if (!kmt.name.empty()) g_specs.gpuName = kmt.name;
        }

        const uint64_t nowMs = TickNowMs();
        if (cpuTempC > 65) {
            if (!wasCpuHot && (lastCpuAlertMs == 0 || (nowMs - lastCpuAlertMs) >= 180000)) {
                lastCpuAlertMs = nowMs;
                EmitNotification(L"Перегрев процессора",
                                 L"Температура CPU: " + std::to_wstring(cpuTempC) + L"°C (выше 65°C)",
                                 true);
            }
            wasCpuHot = true;
        } else if (cpuTempC > 0 && cpuTempC <= 60) {
            wasCpuHot = false;
        }

        if (gpuTempC > 70) {
            if (!wasGpuHot && (lastGpuAlertMs == 0 || (nowMs - lastGpuAlertMs) >= 180000)) {
                lastGpuAlertMs = nowMs;
                EmitNotification(L"Перегрев видеокарты",
                                 L"Температура GPU: " + std::to_wstring(gpuTempC) + L"°C (выше 70°C)",
                                 true);
            }
            wasGpuHot = true;
        } else if (gpuTempC > 0 && gpuTempC <= 65) {
            wasGpuHot = false;
        }

        DWORD waitMs = g_specsFast.load()
            ? static_cast<DWORD>(std::clamp(g_specsIntervalMs.load(), 450, 3000))
            : (alertsOn ? 2500U : 4500U);
        if (g_specWakeEvent) WaitForSingleObject(g_specWakeEvent, waitMs);
        else Sleep(waitMs);
    }

    pdh.Cleanup();
    kmt.Cleanup();
    nvml.Cleanup();
    nvapi.Cleanup();
    return 0;
}

} // namespace

void StartBatteryAndSpecsMonitor() {
    if (g_batThread || g_specThread) return;
    g_stopFlag = false;
    g_batWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_specWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_batThread = CreateThread(nullptr, 0, BatteryThreadProc, nullptr, 0, nullptr);
    g_specThread = CreateThread(nullptr, 0, SpecsThreadProc, nullptr, 0, nullptr);
}

void StopBatteryAndSpecsMonitor() {
    g_stopFlag = true;
    if (g_batWakeEvent) SetEvent(g_batWakeEvent);
    if (g_specWakeEvent) SetEvent(g_specWakeEvent);
    bool batExited = true;
    if (g_batThread) {
        batExited = (WaitForSingleObject(g_batThread, 6500) == WAIT_OBJECT_0);
        CloseHandle(g_batThread);
        g_batThread = nullptr;
    }
    bool specExited = true;
    if (g_specThread) {
        specExited = (WaitForSingleObject(g_specThread, 3500) == WAIT_OBJECT_0);
        CloseHandle(g_specThread);
        g_specThread = nullptr;
    }
    if (g_batWakeEvent && batExited) {
        CloseHandle(g_batWakeEvent);
        g_batWakeEvent = nullptr;
    }
    if (g_specWakeEvent && specExited) {
        CloseHandle(g_specWakeEvent);
        g_specWakeEvent = nullptr;
    }
}

void ForceRefreshBatteryDevices() {
    if (g_batWakeEvent) SetEvent(g_batWakeEvent);
}

void SetSpecsFastPolling(bool active) {
    g_specsFast.store(active);
    if (active && g_specWakeEvent) SetEvent(g_specWakeEvent);
}

void SetSpecsPollingConfig(int intervalMs, bool needGpu, bool needTemp, bool needBatteries) {
    g_specsIntervalMs.store(std::clamp(intervalMs, 450, 3000));
    g_needGpuSpec.store(needGpu);
    g_needTempSpec.store(needTemp);
    g_needBatteries.store(needBatteries);
    if (g_specWakeEvent) SetEvent(g_specWakeEvent);
    if (needBatteries && g_batWakeEvent) SetEvent(g_batWakeEvent);
}

void SetBatteryNotificationsEnabled(bool enabled) {
    g_notifyEnabled.store(enabled);
}

void SetBatteryNotifyCallback(BatteryNotifyCallback cb) {
    std::lock_guard<std::mutex> lock(g_notifyCbMtx);
    g_notifyCb = std::move(cb);
}

void TriggerAlertDemo(int mode) {
    if (mode <= 0) {
        g_demoMode.store(0);
        g_demoUntilMs.store(0);
        return;
    }
    g_demoMode.store(mode);
    g_demoUntilMs.store(TickNowMs() + 9000);
    if (mode == 1) {
        EmitNotification(L"Низкий заряд батареи",
                         L"Attack Shark X11: осталось 14%. Пора зарядить.",
                         true);
    } else if (mode == 2) {
        EmitNotification(L"Перегрев ПК",
                         L"CPU: 69°C (>65°C) · GPU: 75°C (>70°C)",
                         true);
    }
}

std::vector<BatteryDeviceInfo> GetBatteryDevicesSnapshot() {
    std::vector<BatteryDeviceInfo> res;
    {
        std::lock_guard<std::mutex> lock(g_batMutex);
        res = g_batteries;
    }
    if (g_demoMode.load() == 1 && TickNowMs() < g_demoUntilMs.load()) {
        if (res.empty()) {
            res.push_back({L"demo:mouse", L"Attack Shark X11", BatteryDeviceKind::Mouse, 14, false, true, L"Demo"});
            res.push_back({L"demo:kb", L"AULA Wireless Keyboard", BatteryDeviceKind::Keyboard, 12, false, true, L"Demo"});
        } else {
            for (size_t i = 0; i < res.size(); ++i) {
                res[i].capacity = (i == 0) ? 14 : 12;
                res[i].charging = false;
            }
        }
    }
    return res;
}

PcSpecsInfo GetPcSpecsSnapshot() {
    PcSpecsInfo res;
    {
        std::lock_guard<std::mutex> lock(g_specMutex);
        res = g_specs;
    }
    if (g_demoMode.load() == 2 && TickNowMs() < g_demoUntilMs.load()) {
        res.cpuPercent = std::max(res.cpuPercent, 64);
        res.gpuPercent = std::max(res.gpuPercent, 78);
        res.cpuTempCelsius = 69;
        res.gpuTempCelsius = 75;
        res.tempCelsius = 75;
    }
    return res;
}
