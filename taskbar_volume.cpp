#include "taskbar_volume.h"
#include "NexusUI.h"
#include "app_support.h"
#include "dynamic_island.h"
#include "resource.h"

#include <UIAutomation.h>
#include <audiopolicy.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

extern std::atomic<int> g_theme;

namespace {

constexpr wchar_t kOsdClass[] = L"NexusFlowVolumeOSD";
constexpr UINT WM_APP_SHOW_OSD = WM_APP + 77;
constexpr UINT_PTR kOsdHideTimerId = 1;
constexpr int kOsdTimeoutMs = 1400;
constexpr int kOsdWidth = 228;
constexpr int kOsdHeight = 72;

std::atomic<bool> g_enabled{true};
std::atomic<int> g_osdThemeMode{0}; // 0=Auto Win11, 1=Light Win11, 2=Dark Win11
std::atomic<bool> g_stopping{false};
std::mutex g_styleMutex;
std::wstring g_tbStyle = L"default";
int g_tbOpacity = 35;
bool g_tbDynamic = false;
bool g_tbFollowTheme = true;
bool g_tbWasCustomized = false;

HINSTANCE g_instance = nullptr;
HANDLE g_hookThread = nullptr;
DWORD g_hookThreadId = 0;
HHOOK g_mouseHook = nullptr;

HANDLE g_osdThread = nullptr;
DWORD g_osdThreadId = 0;

HANDLE g_workerThread = nullptr;
HANDLE g_appearanceThread = nullptr;
HANDLE g_reqEvent = nullptr;
HANDLE g_styleEvent = nullptr;

std::atomic<LONG> g_pendingX{0};
std::atomic<LONG> g_pendingY{0};
std::atomic<int> g_pendingDelta{0};

std::mutex g_trayRectsMutex;
std::vector<RECT> g_cachedTrayRects;

void RefreshTrayRectCache() {
    std::vector<RECT> rects;
    auto collect = [&](const wchar_t* cls) {
        for (HWND h = FindWindowExW(nullptr, nullptr, cls, nullptr); h;
             h = FindWindowExW(nullptr, h, cls, nullptr)) {
            if (!IsWindowVisible(h)) continue;
            RECT rc{};
            if (GetWindowRect(h, &rc) && (rc.right > rc.left) && (rc.bottom > rc.top)) {
                HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONULL);
                MONITORINFO mi{sizeof(mi)};
                if (mon && GetMonitorInfoW(mon, &mi) && rc.top >= mi.rcMonitor.bottom - 4) {
                    continue; // Skip collapsed auto-hide taskbar so bottom edge scrolling/hover stays untouched
                }
                rects.push_back(rc);
            }
        }
    };
    collect(L"Shell_TrayWnd");
    collect(L"Shell_SecondaryTrayWnd");
    std::lock_guard<std::mutex> lock(g_trayRectsMutex);
    g_cachedTrayRects.swap(rects);
}

bool IsPointInCachedTrayRect(POINT pt) {
    std::lock_guard<std::mutex> lock(g_trayRectsMutex);
    for (const auto& rc : g_cachedTrayRects) {
        if (PtInRect(&rc, pt)) return true;
    }
    return false;
}

std::atomic<HWND> g_osdWnd{nullptr};
std::mutex g_osdMutex;
std::wstring g_osdAppName;
float g_osdVolume = 0.0f;
POINT g_osdAnchorPt{};

void LogVolDiag(const wchar_t* fmt, ...) {
    static std::mutex s_logMtx;
    std::lock_guard<std::mutex> lock(s_logMtx);
    std::wstring path = AppDataDir() + L"\\taskbar_vol.log";
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 16384) {
        CloseHandle(f);
        f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
    }
    wchar_t wbuf[512]{};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(wbuf, _TRUNCATE, fmt, args);
    va_end(args);
    char u8[1024]{};
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, u8, sizeof(u8) - 2, nullptr, nullptr);
    if (n > 1) {
        u8[n - 1] = '\n';
        DWORD written = 0;
        WriteFile(f, u8, static_cast<DWORD>(n), &written, nullptr);
    }
    CloseHandle(f);
}

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring BaseNameNoExt(const std::wstring& pathOrExe) {
    if (pathOrExe.empty()) return L"";
    size_t slash = pathOrExe.find_last_of(L"\\/");
    std::wstring name = (slash == std::wstring::npos) ? pathOrExe : pathOrExe.substr(slash + 1);
    size_t dot = name.rfind(L'.');
    if (dot != std::wstring::npos) name.resize(dot);
    return name;
}

std::wstring GetProcessExeName(DWORD pid) {
    if (!pid) return L"";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    std::wstring res;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
        const wchar_t* slash = wcsrchr(buf, L'\\');
        res = slash ? (slash + 1) : buf;
    }
    CloseHandle(h);
    return res;
}

HWND FindTrayWindowAtPoint(POINT pt) {
    auto checkTray = [&](const wchar_t* cls) -> HWND {
        for (HWND h = FindWindowExW(nullptr, nullptr, cls, nullptr); h;
             h = FindWindowExW(nullptr, h, cls, nullptr)) {
            if (!IsWindowVisible(h)) continue;
            RECT rc{};
            if (GetWindowRect(h, &rc) && PtInRect(&rc, pt)) return h;
        }
        return nullptr;
    };
    if (HWND h = checkTray(L"Shell_TrayWnd")) return h;
    if (HWND h = checkTray(L"Shell_SecondaryTrayWnd")) return h;
    return nullptr;
}

bool IsTaskbarWindow(HWND hwnd, POINT pt) {
    if (!hwnd) return false;
    auto checkClass = [](HWND h) -> bool {
        if (!h) return false;
        wchar_t cls[128]{};
        if (GetClassNameW(h, cls, 128) <= 0) return false;
        return wcscmp(cls, L"Shell_TrayWnd") == 0 ||
               wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
               wcscmp(cls, L"MSTaskListWClass") == 0 ||
               wcscmp(cls, L"MSTaskSwWClass") == 0 ||
               wcscmp(cls, L"TaskListThumbnailWnd") == 0;
    };
    if (checkClass(hwnd)) return true;
    if (checkClass(GetAncestor(hwnd, GA_ROOT))) return true;
    for (HWND cur = hwnd; cur; cur = GetParent(cur)) {
        if (checkClass(cur)) return true;
    }
    if (HWND tray = FindTrayWindowAtPoint(pt)) {
        DWORD hwndPid = 0, trayPid = 0;
        GetWindowThreadProcessId(hwnd, &hwndPid);
        GetWindowThreadProcessId(tray, &trayPid);
        if (hwndPid != 0 && hwndPid == trayPid) return true;
    }
    return false;
}

DWORD GetTaskbarOwnerPid(POINT pt) {
    if (HWND tray = FindTrayWindowAtPoint(pt)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(tray, &pid);
        if (pid) return pid;
    }
    HWND h = WindowFromPoint(pt);
    if (!h) return 0;
    HWND root = GetAncestor(h, GA_ROOT);
    DWORD pid = 0;
    GetWindowThreadProcessId(root ? root : h, &pid);
    return pid;
}

struct AudioSessionEntry {
    DWORD pid = 0;
    DWORD parentPid = 0;
    std::wstring exeLower;
    std::wstring baseLower;
    std::wstring displayLower;
    std::wstring prettyName;
    ComPtr<ISimpleAudioVolume> volume;
};

DWORD LookupParentPid(DWORD pid, const std::vector<std::pair<DWORD, DWORD>>& procPairs) {
    for (const auto& kv : procPairs) {
        if (kv.first == pid) return kv.second;
    }
    return 0;
}

std::vector<std::pair<DWORD, DWORD>> SnapshotParentPids() {
    std::vector<std::pair<DWORD, DWORD>> pairs;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pairs;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            pairs.emplace_back(pe.th32ProcessID, pe.th32ParentProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pairs;
}

bool IsSameOrAncestorPid(DWORD childPid, DWORD targetPid,
                           const std::vector<std::pair<DWORD, DWORD>>& procPairs) {
    if (targetPid == 0) return false;
    DWORD cur = childPid;
    for (int hop = 0; hop < 4 && cur != 0; ++hop) {
        if (cur == targetPid) return true;
        cur = LookupParentPid(cur, procPairs);
    }
    return false;
}

std::vector<AudioSessionEntry> EnumerateAudioSessions(
    IMMDeviceEnumerator* enumerator, std::vector<std::pair<DWORD, DWORD>>& outProcPairs) {
    std::vector<AudioSessionEntry> out;
    if (!enumerator) return out;

    outProcPairs = SnapshotParentPids();

    auto collectRole = [&](ERole role) {
        ComPtr<IMMDevice> device;
        ComPtr<IAudioSessionManager2> manager;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, role, &device))) return;
        if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &manager))) return;
        if (FAILED(manager->GetSessionEnumerator(&sessions)) || !sessions) return;

        int count = 0;
        sessions->GetCount(&count);
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> control;
            ComPtr<IAudioSessionControl2> control2;
            ComPtr<ISimpleAudioVolume> vol;
            if (FAILED(sessions->GetSession(i, &control))) continue;
            if (FAILED(control.As(&control2))) continue;
            DWORD pid = 0;
            if (FAILED(control2->GetProcessId(&pid)) || pid == 0) continue;
            if (FAILED(control.As(&vol))) continue;

            bool dup = false;
            for (const auto& existing : out) {
                if (existing.pid == pid && existing.volume.Get() == vol.Get()) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            LPWSTR dispPtr = nullptr;
            std::wstring disp;
            if (SUCCEEDED(control->GetDisplayName(&dispPtr)) && dispPtr) {
                disp = dispPtr;
                CoTaskMemFree(dispPtr);
            }
            if (!disp.empty() && disp[0] == L'@') disp.clear();

            std::wstring exe = GetProcessExeName(pid);
            std::wstring base = BaseNameNoExt(exe);
            AudioSessionEntry entry;
            entry.pid = pid;
            entry.parentPid = LookupParentPid(pid, outProcPairs);
            entry.exeLower = ToLower(exe);
            entry.baseLower = ToLower(base);
            entry.displayLower = ToLower(disp);
            entry.prettyName = !disp.empty() ? disp : (base.empty() ? L"App" : base);
            if (!entry.prettyName.empty()) {
                entry.prettyName[0] = static_cast<wchar_t>(towupper(entry.prettyName[0]));
            }
            entry.volume = vol;
            out.push_back(std::move(entry));
        }
    };

    collectRole(eMultimedia);
    collectRole(eConsole);
    return out;
}

std::vector<std::wstring> TokenizeQuery(const std::wstring& s) {
    std::vector<std::wstring> tokens;
    std::wstring cur;
    for (wchar_t ch : s) {
        if (iswalnum(ch)) {
            cur.push_back(static_cast<wchar_t>(towlower(ch)));
        } else if (!cur.empty()) {
            if (cur.size() >= 3) tokens.push_back(cur);
            cur.clear();
        }
    }
    if (cur.size() >= 3) tokens.push_back(cur);
    return tokens;
}

DWORD ExtractRealWindowPid(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return 0;
    std::wstring exe = ToLower(GetProcessExeName(pid));
    if (exe == L"applicationframehost.exe") {
        HWND core = FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        if (core) {
            DWORD corePid = 0;
            GetWindowThreadProcessId(core, &corePid);
            if (corePid && corePid != pid) return corePid;
        }
    }
    return pid;
}

struct WindowMatchCtx {
    std::wstring queryLower;
    std::vector<std::wstring> tokens;
    DWORD skipPid = 0;
    DWORD matchedPid = 0;
};

BOOL CALLBACK MatchWindowByTitleProc(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE;
    }
    auto* ctx = reinterpret_cast<WindowMatchCtx*>(lp);
    DWORD ownerPid = 0;
    GetWindowThreadProcessId(hwnd, &ownerPid);
    if (ownerPid == 0 || ownerPid == ctx->skipPid) return TRUE;

    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return TRUE;
    std::wstring title(len + 1, L'\0');
    GetWindowTextW(hwnd, title.data(), len + 1);
    title.resize(len);
    std::wstring low = ToLower(title);

    bool matched = (!ctx->queryLower.empty() &&
                    (ctx->queryLower.find(low) != std::wstring::npos ||
                     low.find(ctx->queryLower) != std::wstring::npos));
    if (!matched && !ctx->tokens.empty()) {
        int hits = 0;
        for (const auto& tok : ctx->tokens) {
            if (low.find(tok) != std::wstring::npos) ++hits;
        }
        if (hits >= 1 && (ctx->tokens.size() == 1 || hits * 2 >= static_cast<int>(ctx->tokens.size()))) {
            matched = true;
        }
    }
    if (matched) {
        DWORD pid = ExtractRealWindowPid(hwnd);
        if (pid && pid != ctx->skipPid) {
            ctx->matchedPid = pid;
            return FALSE;
        }
    }
    return TRUE;
}

bool LooksLikeVolumeTrayControl(const std::wstring& nameLow, const std::wstring& autoLow) {
    if (autoLow == L"systemtrayicon" ||
        autoLow.find(L"volume") != std::wstring::npos ||
        autoLow.find(L"audio") != std::wstring::npos ||
        autoLow.find(L"quicksettings") != std::wstring::npos) {
        return nameLow.find(L"volume") != std::wstring::npos ||
               nameLow.find(L"speaker") != std::wstring::npos ||
               nameLow.find(L"audio") != std::wstring::npos ||
               nameLow.find(L"громк") != std::wstring::npos ||
               nameLow.find(L"звук") != std::wstring::npos ||
               nameLow.find(L"динамик") != std::wstring::npos;
    }
    return false;
}

bool IsIgnoredTaskbarControl(const std::wstring& autoLow) {
    return autoLow == L"startbutton" || autoLow == L"searchbutton" ||
           autoLow == L"taskviewbutton" || autoLow == L"widgetsbutton" ||
           autoLow == L"systemtrayicon" || autoLow == L"notificationcenter" ||
           autoLow == L"showdesktopbutton";
}

bool ResolveTaskbarTargetByRect(IUIAutomation* uia, POINT pt, DWORD taskbarPid,
                                bool& outMasterVolume, DWORD& outPid,
                                std::wstring& outName, std::wstring& outAutoId) {
    HWND tray = FindTrayWindowAtPoint(pt);
    if (!tray) return false;
    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(tray, &root)) || !root) return false;

    ComPtr<IUIAutomationCondition> condBtn;
    ComPtr<IUIAutomationCondition> condList;
    ComPtr<IUIAutomationCondition> condAnyBtn;
    VARIANT vBtn{}, vList{};
    vBtn.vt = VT_I4; vBtn.lVal = UIA_ButtonControlTypeId;
    vList.vt = VT_I4; vList.lVal = UIA_ListItemControlTypeId;
    uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, &condBtn);
    uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vList, &condList);
    if (!condBtn || !condList) return false;
    uia->CreateOrCondition(condBtn.Get(), condList.Get(), &condAnyBtn);
    if (!condAnyBtn) return false;

    ComPtr<IUIAutomationElementArray> items;
    if (FAILED(root->FindAll(TreeScope_Descendants, condAnyBtn.Get(), &items)) || !items) return false;
    int len = 0;
    items->get_Length(&len);
    for (int i = 0; i < len; ++i) {
        ComPtr<IUIAutomationElement> item;
        if (FAILED(items->GetElement(i, &item)) || !item) continue;
        RECT r{};
        if (FAILED(item->get_CurrentBoundingRectangle(&r))) continue;
        if (!PtInRect(&r, pt)) continue;

        BSTR bName = nullptr, bAuto = nullptr;
        item->get_CurrentName(&bName);
        item->get_CurrentAutomationId(&bAuto);
        std::wstring name = bName ? std::wstring(bName) : L"";
        std::wstring autoId = bAuto ? std::wstring(bAuto) : L"";
        if (bName) SysFreeString(bName);
        if (bAuto) SysFreeString(bAuto);

        std::wstring nameLow = ToLower(name);
        std::wstring autoLow = ToLower(autoId);
        if (LooksLikeVolumeTrayControl(nameLow, autoLow)) {
            outMasterVolume = true;
            return true;
        }
        if (IsIgnoredTaskbarControl(autoLow)) continue;
        if (name.empty() && autoLow.find(L"appid:") == std::wstring::npos) continue;

        int pid = 0;
        item->get_CurrentProcessId(&pid);
        if (pid != 0 && static_cast<DWORD>(pid) != taskbarPid) outPid = static_cast<DWORD>(pid);
        outName = std::move(name);
        outAutoId = std::move(autoId);
        return true;
    }
    return false;
}

// Extracts target ProcessId (or exe/title hint if hosted in explorer.exe) from UIA element.
bool ResolveTaskbarTarget(IUIAutomation* uia, POINT pt, DWORD taskbarPid,
                          bool& outMasterVolume, DWORD& outPid,
                          std::wstring& outName, std::wstring& outAutoId) {
    outMasterVolume = false;
    outPid = 0;
    outName.clear();
    outAutoId.clear();
    if (!uia) return false;

    ComPtr<IUIAutomationElement> el;
    if (SUCCEEDED(uia->ElementFromPoint(pt, &el)) && el) {
        ComPtr<IUIAutomationTreeWalker> walker;
        uia->get_RawViewWalker(&walker);

        ComPtr<IUIAutomationElement> cur = el;
        std::wstring fallbackName;
        std::wstring fallbackAutoId;
        bool verifiedTaskbarHost = false;
        for (int depth = 0; depth < 12 && cur; ++depth) {
            CONTROLTYPEID ctype = 0;
            cur->get_CurrentControlType(&ctype);

            BSTR bName = nullptr;
            BSTR bAuto = nullptr;
            cur->get_CurrentName(&bName);
            cur->get_CurrentAutomationId(&bAuto);
            std::wstring name = bName ? std::wstring(bName) : L"";
            std::wstring autoId = bAuto ? std::wstring(bAuto) : L"";
            if (bName) SysFreeString(bName);
            if (bAuto) SysFreeString(bAuto);

            int pid = 0;
            cur->get_CurrentProcessId(&pid);
            if (pid != 0 && static_cast<DWORD>(pid) == taskbarPid) {
                verifiedTaskbarHost = true;
            }
            // If ElementFromPoint hit an external topmost overlay (e.g. NVIDIA Overlay) at depth 0, abort & query tray handle directly!
            if (depth == 0 && pid != 0 && static_cast<DWORD>(pid) != taskbarPid) {
                break;
            }

            std::wstring nameLow = ToLower(name);
            std::wstring autoLow = ToLower(autoId);
            if (LooksLikeVolumeTrayControl(nameLow, autoLow)) {
                outMasterVolume = true;
                return true;
            }
            if (IsIgnoredTaskbarControl(autoLow)) {
                return false;
            }
            if (autoLow == L"taskbarframe") {
                verifiedTaskbarHost = true;
                break;
            }

            if (verifiedTaskbarHost && pid != 0 && static_cast<DWORD>(pid) != taskbarPid) {
                outPid = static_cast<DWORD>(pid);
                outName = name;
                outAutoId = autoId;
                return true;
            }

            const bool hasAppId = (autoLow.find(L"appid:") != std::wstring::npos);
            const bool isTaskControl =
                (ctype == UIA_ButtonControlTypeId || ctype == UIA_ListItemControlTypeId ||
                 ctype == UIA_CustomControlTypeId || ctype == UIA_TabItemControlTypeId);

            if (hasAppId || (verifiedTaskbarHost && isTaskControl && !name.empty())) {
                outName = name;
                outAutoId = autoId;
                return true;
            }
            if (verifiedTaskbarHost && fallbackName.empty() && !name.empty() &&
                ctype != UIA_WindowControlTypeId && ctype != UIA_PaneControlTypeId) {
                fallbackName = name;
                fallbackAutoId = autoId;
            }

            if (!walker) break;
            ComPtr<IUIAutomationElement> parent;
            if (FAILED(walker->GetParentElement(cur.Get(), &parent))) break;
            cur = parent;
        }

        if (verifiedTaskbarHost && (!fallbackName.empty() || !fallbackAutoId.empty())) {
            outName = std::move(fallbackName);
            outAutoId = std::move(fallbackAutoId);
            return true;
        }
    }

    return ResolveTaskbarTargetByRect(uia, pt, taskbarPid, outMasterVolume, outPid, outName, outAutoId);
}

bool TryAdjustMasterVolume(IMMDeviceEnumerator* enumerator, int wheelDelta) {
    if (!enumerator) return false;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioEndpointVolume> epVol;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device))) return false;
    if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &epVol))) return false;
    float cur = 0.0f;
    if (FAILED(epVol->GetMasterVolumeLevelScalar(&cur))) return false;
    const float step = (wheelDelta > 0 ? 1.0f : -1.0f) * 0.02f;
    float next = std::clamp(cur + step, 0.0f, 1.0f);
    if (FAILED(epVol->SetMasterVolumeLevelScalar(next, nullptr))) return false;
    ShowVolumeOSD(next, L"System");
    return true;
}

struct HotVolCache {
    bool valid = false;
    bool isMaster = false;
    POINT pt{};
    ULONGLONG tickMs = 0;
    std::wstring displayApp;
    ComPtr<IAudioEndpointVolume> epVol;
    std::vector<ComPtr<ISimpleAudioVolume>> appVols;
};
HotVolCache g_hotVolCache;

bool TryAdjustTaskbarAppVolume(IUIAutomation* uia, IMMDeviceEnumerator* enumerator,
                               POINT pt, int wheelDelta) {
    if (!enumerator || wheelDelta == 0) return false;
    const float steps = static_cast<float>(wheelDelta) / 120.0f;
    const float stepDelta = steps * 0.02f;
    const ULONGLONG nowMs = GetTickCount64();

    // Fast path: reuse resolved audio target within 10px & 650ms (0 UIA/snapshot calls!)
    if (g_hotVolCache.valid && (nowMs - g_hotVolCache.tickMs) <= 650 &&
        std::abs(pt.x - g_hotVolCache.pt.x) <= 10 &&
        std::abs(pt.y - g_hotVolCache.pt.y) <= 10) {
        if (g_hotVolCache.isMaster && g_hotVolCache.epVol) {
            float cur = 0.0f;
            if (SUCCEEDED(g_hotVolCache.epVol->GetMasterVolumeLevelScalar(&cur))) {
                float next = std::clamp(cur + stepDelta, 0.0f, 1.0f);
                if (SUCCEEDED(g_hotVolCache.epVol->SetMasterVolumeLevelScalar(next, nullptr))) {
                    g_hotVolCache.tickMs = nowMs;
                    {
                        std::lock_guard<std::mutex> lock(g_osdMutex);
                        g_osdAnchorPt = pt;
                    }
                    ShowVolumeOSD(next, L"System");
                    return true;
                }
            }
        } else if (!g_hotVolCache.isMaster && !g_hotVolCache.appVols.empty()) {
            bool anyOk = false;
            float latest = 0.0f;
            for (const auto& v : g_hotVolCache.appVols) {
                float cur = 0.0f;
                if (SUCCEEDED(v->GetMasterVolume(&cur))) {
                    float next = std::clamp(cur + stepDelta, 0.0f, 1.0f);
                    if (SUCCEEDED(v->SetMasterVolume(next, nullptr))) {
                        anyOk = true;
                        latest = next;
                    }
                }
            }
            if (anyOk) {
                g_hotVolCache.tickMs = nowMs;
                {
                    std::lock_guard<std::mutex> lock(g_osdMutex);
                    g_osdAnchorPt = pt;
                }
                ShowVolumeOSD(latest, g_hotVolCache.displayApp);
                return true;
            }
        }
        g_hotVolCache.valid = false;
    }

    const DWORD taskbarPid = GetTaskbarOwnerPid(pt);
    bool isMasterVolume = false;
    DWORD targetPid = 0;
    std::wstring uiaName;
    std::wstring uiaAutoId;
    if (!ResolveTaskbarTarget(uia, pt, taskbarPid, isMasterVolume, targetPid, uiaName, uiaAutoId)) {
        g_hotVolCache.valid = false;
        LogVolDiag(L"resolve=FAIL pt=(%ld,%ld) tbPid=%lu", pt.x, pt.y, taskbarPid);
        return false;
    }

    if (isMasterVolume) {
        {
            std::lock_guard<std::mutex> lock(g_osdMutex);
            g_osdAnchorPt = pt;
        }
        ComPtr<IMMDevice> device;
        ComPtr<IAudioEndpointVolume> epVol;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &epVol))) {
            float cur = 0.0f;
            if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&cur))) {
                float next = std::clamp(cur + stepDelta, 0.0f, 1.0f);
                if (SUCCEEDED(epVol->SetMasterVolumeLevelScalar(next, nullptr))) {
                    g_hotVolCache = {true, true, pt, nowMs, L"System", epVol, {}};
                    ShowVolumeOSD(next, L"System");
                    return true;
                }
            }
        }
        return false;
    }

    std::vector<std::pair<DWORD, DWORD>> procPairs;
    auto sessions = EnumerateAudioSessions(enumerator, procPairs);
    if (sessions.empty()) {
        LogVolDiag(L"sessions=0 name='%s' auto='%s'", uiaName.c_str(), uiaAutoId.c_str());
        return false;
    }

    std::wstring targetExeLower;
    if (targetPid != 0) {
        targetExeLower = ToLower(GetProcessExeName(targetPid));
    }

    // Windows 10/11 taskbar buttons belong to explorer.exe; match via AutomationId/Name/Windows.
    if (targetPid == 0) {
        std::wstring fullLow = ToLower(uiaName);
        std::wstring nameLow = fullLow;
        std::wstring autoLow = ToLower(uiaAutoId);
        // Strip Windows 11 suffixes like "\u00A0—1 запущенное окно", " - 1 running window", " — 1 окно", " (2)"
        for (const wchar_t* sep : {L"\u00A0\u2014", L"\u2014", L" - ", L" | ", L" (", L" \x2013 "}) {
            size_t pos = nameLow.find(sep);
            if (pos != std::wstring::npos && pos > 1) {
                nameLow = nameLow.substr(0, pos);
                break;
            }
        }
        const std::wstring prefixRu = L"приложение ";
        if (nameLow.rfind(prefixRu, 0) == 0 && nameLow.size() > prefixRu.size() + 2) {
            nameLow = nameLow.substr(prefixRu.size());
        }
        const std::wstring suffixPinned = L" закреплено";
        if (nameLow.size() > suffixPinned.size() + 2 &&
            nameLow.rfind(suffixPinned) == nameLow.size() - suffixPinned.size()) {
            nameLow.resize(nameLow.size() - suffixPinned.size());
        }
        while (!nameLow.empty() && (nameLow.back() == L' ' || nameLow.back() == L'\u00A0')) {
            nameLow.pop_back();
        }
        const auto tokens = TokenizeQuery(nameLow);

        // 1. Direct exe / displayName match against active audio sessions (check both full and stripped names)
        for (const auto& s : sessions) {
            if ((s.baseLower.size() >= 2 &&
                 (autoLow.find(s.baseLower) != std::wstring::npos ||
                  fullLow.find(s.baseLower) != std::wstring::npos)) ||
                (!s.displayLower.empty() &&
                 (fullLow.find(s.displayLower) != std::wstring::npos ||
                  s.displayLower.find(nameLow) != std::wstring::npos))) {
                targetPid = s.pid;
                targetExeLower = s.exeLower;
                break;
            }
        }

        // 2. Fallback: match against visible uncloaked top-level windows -> PID / child audio PID
        if (targetPid == 0 && !nameLow.empty()) {
            WindowMatchCtx ctx{nameLow, tokens, taskbarPid, 0};
            EnumWindows(MatchWindowByTitleProc, reinterpret_cast<LPARAM>(&ctx));
            if (ctx.matchedPid != 0 && ctx.matchedPid != taskbarPid) {
                targetPid = ctx.matchedPid;
                targetExeLower = ToLower(GetProcessExeName(targetPid));
            }
        }
    }

    if (targetPid == 0 && targetExeLower.empty()) {
        LogVolDiag(L"nomatch name='%s' auto='%s' sessions=%zu",
                   uiaName.c_str(), uiaAutoId.c_str(), sessions.size());
        return false;
    }

    const float step = (static_cast<float>(wheelDelta) / 120.0f) * 0.02f;
    bool changed = false;
    float latestVol = 0.0f;
    std::wstring displayApp;
    std::vector<ComPtr<ISimpleAudioVolume>> matchedVols;

    for (const auto& s : sessions) {
        const bool match = (s.pid == targetPid) ||
                           IsSameOrAncestorPid(s.pid, targetPid, procPairs) ||
                           (!targetExeLower.empty() && s.exeLower == targetExeLower);
        if (!match) continue;

        matchedVols.push_back(s.volume);
        float cur = 0.0f;
        if (SUCCEEDED(s.volume->GetMasterVolume(&cur))) {
            float next = std::clamp(cur + step, 0.0f, 1.0f);
            if (SUCCEEDED(s.volume->SetMasterVolume(next, nullptr))) {
                changed = true;
                latestVol = next;
                displayApp = s.prettyName;
            }
        }
    }

    if (changed) {
        g_hotVolCache = {true, false, pt, nowMs, displayApp, nullptr, std::move(matchedVols)};
        {
            std::lock_guard<std::mutex> lock(g_osdMutex);
            g_osdAnchorPt = pt;
        }
        ShowVolumeOSD(latestVol, displayApp);
    } else {
        g_hotVolCache.valid = false;
        LogVolDiag(L"nochange targetPid=%lu exe='%s' name='%s'",
                   targetPid, targetExeLower.c_str(), uiaName.c_str());
    }
    return changed;
}

// ---------------------------------------------------------------------------
// Layered Direct2D Volume OSD Window
// ---------------------------------------------------------------------------

ComPtr<ID2D1Factory> g_osdFactory;
ComPtr<IDWriteFactory> g_osdDWrite;
ComPtr<ID2D1DCRenderTarget> g_osdRt;
ComPtr<ID2D1SolidColorBrush> g_osdBrush;
ComPtr<IDWriteTextFormat> g_osdFmtPct;

bool EnsureOsdD2d() {
    if (!g_osdFactory && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_osdFactory.GetAddressOf()))) {
        return false;
    }
    if (!g_osdDWrite && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                    reinterpret_cast<IUnknown**>(g_osdDWrite.GetAddressOf())))) {
        return false;
    }
    if (!g_osdRt) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(g_osdFactory->CreateDCRenderTarget(&props, g_osdRt.GetAddressOf()))) {
            return false;
        }
        g_osdRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        ComPtr<IDWriteRenderingParams> rp;
        if (SUCCEEDED(g_osdDWrite->CreateCustomRenderingParams(
                1.8f, 0.35f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, rp.GetAddressOf())) && rp) {
            g_osdRt->SetTextRenderingParams(rp.Get());
        }
    }
    if (!g_osdBrush && FAILED(g_osdRt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), g_osdBrush.GetAddressOf()))) {
        return false;
    }
    if (!g_osdFmtPct) {
        if (FAILED(g_osdDWrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                    14.0f, L"ru-RU", g_osdFmtPct.GetAddressOf()))) {
            g_osdDWrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          14.0f, L"ru-RU", g_osdFmtPct.GetAddressOf());
        }
        if (g_osdFmtPct) {
            g_osdFmtPct->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            g_osdFmtPct->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return g_osdFactory && g_osdRt && g_osdBrush;
}

HDC g_osdMemDc = nullptr;
HBITMAP g_osdDib = nullptr;
HGDIOBJ g_osdOldBmp = nullptr;

void ReleaseOsdD2d() {
    if (g_osdMemDc && g_osdOldBmp) SelectObject(g_osdMemDc, g_osdOldBmp);
    g_osdOldBmp = nullptr;
    if (g_osdDib) DeleteObject(g_osdDib);
    g_osdDib = nullptr;
    if (g_osdMemDc) DeleteDC(g_osdMemDc);
    g_osdMemDc = nullptr;
    g_osdFmtPct.Reset();
    g_osdBrush.Reset();
    g_osdRt.Reset();
    g_osdDWrite.Reset();
    g_osdFactory.Reset();
}

void RenderOsdWindow(HWND hwnd, int& outPosX, int& outPosY) {
    if (!hwnd) return;

    HDC screenDC = GetDC(nullptr);
    if (!g_osdMemDc || !g_osdDib) {
        g_osdMemDc = CreateCompatibleDC(screenDC);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kOsdWidth;
        bmi.bmiHeader.biHeight = -kOsdHeight;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        g_osdDib = g_osdMemDc ? CreateDIBSection(g_osdMemDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        g_osdOldBmp = (g_osdDib && g_osdMemDc) ? SelectObject(g_osdMemDc, g_osdDib) : nullptr;
    }
    if (!g_osdMemDc || !g_osdDib) {
        ReleaseDC(nullptr, screenDC);
        return;
    }

    // Read Windows theme / accent (cached 2500ms)
    static ULONGLONG s_themeTick = 0;
    static bool s_winLightCached = false;
    static DWORD s_accCached = 0;
    const ULONGLONG nowT = GetTickCount64();
    if (s_themeTick == 0 || (nowT - s_themeTick) >= 2500) {
        s_themeTick = nowT;
        DWORD val = 0, sz = sizeof(val);
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                          0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
            if (RegQueryValueExW(key, L"SystemUsesLightTheme", nullptr, nullptr,
                                 reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS) {
                s_winLightCached = (val != 0);
            }
            RegCloseKey(key);
        }
        DWORD acc = 0, accSz = sizeof(acc);
        HKEY dwmKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM",
                          0, KEY_QUERY_VALUE, &dwmKey) == ERROR_SUCCESS) {
            RegQueryValueExW(dwmKey, L"AccentColor", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(&acc), &accSz);
            s_accCached = acc;
            RegCloseKey(dwmKey);
        }
    }

    const int osdMode = g_osdThemeMode.load();
    const bool useLight = (osdMode == 1) ? true : ((osdMode == 2) ? false : s_winLightCached);

    // 1:1 Stock Windows 11 Light & Dark Volume Flyout palette
    const D2D1_COLOR_F bgCol = useLight
        ? NexusTheme::C255(239, 244, 249, 246)
        : NexusTheme::C255(44, 44, 46, 246);
    const D2D1_COLOR_F borderCol = useLight
        ? NexusTheme::C255(0, 0, 0, 22)
        : NexusTheme::C255(255, 255, 255, 24);
    const D2D1_COLOR_F textCol = useLight
        ? NexusTheme::C255(26, 26, 26, 255)
        : NexusTheme::C255(249, 250, 252, 255);
    const D2D1_COLOR_F trackCol = useLight
        ? NexusTheme::C255(128, 132, 140, 188)
        : NexusTheme::C255(116, 120, 128, 200);
    D2D1_COLOR_F accentCol = useLight
        ? NexusTheme::C255(0, 103, 192, 255)
        : NexusTheme::C255(96, 205, 255, 255);

    if (osdMode == 0 && s_accCached != 0) {
        BYTE r = static_cast<BYTE>(s_accCached & 0xFF);
        BYTE g = static_cast<BYTE>((s_accCached >> 8) & 0xFF);
        BYTE b = static_cast<BYTE>((s_accCached >> 16) & 0xFF);
        float lum = (r * 0.299f + g * 0.587f + b * 0.114f) / 255.0f;
        if ((useLight && lum < 0.72f) || (!useLight && lum > 0.35f)) {
            accentCol = NexusTheme::C255(r, g, b, 255);
        }
    }

    POINT anchor{};
    {
        std::lock_guard<std::mutex> lock(g_osdMutex);
        anchor = g_osdAnchorPt;
    }
    HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    const float aspectX = GetDisplayStretchInfo(mon).compScaleX;

    if (EnsureOsdD2d()) {
        RECT rc{0, 0, kOsdWidth, kOsdHeight};
        g_osdRt->BindDC(g_osdMemDc, &rc);
        g_osdRt->BeginDraw();
        g_osdRt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        g_osdRt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const float osdMid = kOsdWidth * 0.5f;
        g_osdRt->SetTransform(
            D2D1::Matrix3x2F::Translation(-osdMid, 0.0f) *
            D2D1::Matrix3x2F::Scale(aspectX, 1.0f) *
            D2D1::Matrix3x2F::Translation(osdMid, 0.0f));

        auto* rt = g_osdRt.Get();
        auto* brush = g_osdBrush.Get();
        auto* factory = g_osdFactory.Get();

        // Card 204x50 centered inside 228x72 for soft Windows 11 elevation shadow
        const D2D1_RECT_F card = D2D1::RectF(12.0f, 8.0f, kOsdWidth - 12.0f, kOsdHeight - 14.0f);
        for (int sh = 3; sh >= 1; --sh) {
            float ex = static_cast<float>(sh) * 1.4f;
            float dy = static_cast<float>(sh) * 1.6f;
            D2D1_RECT_F sr = D2D1::RectF(card.left - ex * 0.5f, card.top + dy * 0.5f,
                                          card.right + ex * 0.5f, card.bottom + dy);
            brush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, useLight ? 0.045f : 0.09f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(sr, 8.0f + ex * 0.4f, 8.0f + ex * 0.4f), brush);
        }

        brush->SetColor(bgCol);
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, 8.0f, 8.0f), brush);
        brush->SetColor(borderCol);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 8.0f, 8.0f), brush, 1.0f);

        float curVol = 0.0f;
        {
            std::lock_guard<std::mutex> lock(g_osdMutex);
            curVol = std::clamp(g_osdVolume, 0.0f, 1.0f);
        }

        // Left: Crisp 1:1 Windows 11 speaker outline glyph
        const float cy = (card.top + card.bottom) * 0.5f;
        const float spkL = card.left + 17.0f;
        brush->SetColor(textCol);
        ComPtr<ID2D1PathGeometry> spk;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(factory->CreatePathGeometry(spk.GetAddressOf())) &&
            SUCCEEDED(spk->Open(sink.GetAddressOf()))) {
            sink->BeginFigure({spkL, cy - 2.6f}, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine({spkL + 3.8f, cy - 2.6f});
            sink->AddLine({spkL + 8.5f, cy - 6.2f});
            sink->AddLine({spkL + 8.5f, cy + 6.2f});
            sink->AddLine({spkL + 3.8f, cy + 2.6f});
            sink->AddLine({spkL, cy + 2.6f});
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) {
                rt->DrawGeometry(spk.Get(), brush, 1.25f);
            }
        }
        if (curVol > 0.01f) {
            auto drawWave = [&](float rx) {
                ComPtr<ID2D1PathGeometry> arc;
                ComPtr<ID2D1GeometrySink> asink;
                if (SUCCEEDED(factory->CreatePathGeometry(arc.GetAddressOf())) &&
                    SUCCEEDED(arc->Open(asink.GetAddressOf()))) {
                    float ax = spkL + 10.6f + rx * 0.40f;
                    asink->BeginFigure({ax, cy - rx * 0.72f}, D2D1_FIGURE_BEGIN_HOLLOW);
                    asink->AddArc(D2D1::ArcSegment(
                        {ax, cy + rx * 0.72f},
                        D2D1::SizeF(rx, rx), 0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                    asink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(asink->Close())) rt->DrawGeometry(arc.Get(), brush, 1.25f);
                }
            };
            drawWave(3.4f);
            if (curVol >= 0.49f) drawWave(6.4f);
        } else {
            rt->DrawLine({spkL + 11.2f, cy - 2.8f}, {spkL + 16.4f, cy + 2.8f}, brush, 1.3f);
            rt->DrawLine({spkL + 16.4f, cy - 2.8f}, {spkL + 11.2f, cy + 2.8f}, brush, 1.3f);
        }

        // Center: Thin 4px rounded Win11 bar (no knob)
        const float trackL = card.left + 44.0f;
        const float trackR = card.right - 44.0f;
        const D2D1_RECT_F track = D2D1::RectF(trackL, cy - 2.0f, trackR, cy + 2.0f);
        brush->SetColor(trackCol);
        rt->FillRoundedRectangle(D2D1::RoundedRect(track, 2.0f, 2.0f), brush);

        const float fillX = trackL + (trackR - trackL) * curVol;
        if (fillX > trackL + 1.0f) {
            const D2D1_RECT_F fill = D2D1::RectF(trackL, cy - 2.0f, fillX, cy + 2.0f);
            brush->SetColor(accentCol);
            rt->FillRoundedRectangle(D2D1::RoundedRect(fill, 2.0f, 2.0f), brush);
        }

        // Right: Clean integer percentage (e.g. "32")
        const int pct = static_cast<int>(std::lround(curVol * 100.0f));
        wchar_t pctText[16]{};
        swprintf_s(pctText, L"%d", pct);
        if (g_osdFmtPct) {
            brush->SetColor(textCol);
            rt->DrawTextW(pctText, static_cast<UINT32>(wcslen(pctText)), g_osdFmtPct.Get(),
                          D2D1::RectF(card.right - 39.0f, card.top + 4.0f, card.right - 8.0f, card.bottom - 4.0f), brush);
        }

        g_osdRt->SetTransform(D2D1::Matrix3x2F::Identity());
        HRESULT hrEnd = rt->EndDraw();
        if (FAILED(hrEnd)) {
            if (hrEnd == D2DERR_RECREATE_TARGET) ReleaseOsdD2d();
            ReleaseDC(nullptr, screenDC);
            return;
        }
    }
    if (!g_osdMemDc) {
        ReleaseDC(nullptr, screenDC);
        return;
    }

    POINT ptSrc{0, 0};
    SIZE sizeWnd{kOsdWidth, kOsdHeight};
    RECT wa{};
    RECT monRc{};
    MONITORINFO mi{sizeof(mi)};
    if (mon && GetMonitorInfoW(mon, &mi)) {
        wa = mi.rcWork;
        monRc = mi.rcMonitor;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        monRc = wa;
    }

    // Account for BOTH work area AND visible/auto-hidden taskbar so OSD NEVER goes behind Shell_TrayWnd!
    int bottomAnchor = wa.bottom;
    auto clampAgainstTray = [&](HWND hTray) {
        if (!hTray || !IsWindowVisible(hTray)) return;
        if (mon && MonitorFromWindow(hTray, MONITOR_DEFAULTTONULL) != mon) return;
        RECT tr{};
        if (GetWindowRect(hTray, &tr) && tr.top < monRc.bottom - 4 && tr.top > monRc.top + 120) {
            bottomAnchor = std::min<int>(bottomAnchor, static_cast<int>(tr.top));
        }
    };
    clampAgainstTray(FindWindowW(L"Shell_TrayWnd", nullptr));
    for (HWND hSec = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); hSec;
         hSec = FindWindowExW(nullptr, hSec, L"Shell_SecondaryTrayWnd", nullptr)) {
        clampAgainstTray(hSec);
    }

    // Keep card bottom cleanly 14px above taskbar top (card bottom inside window is kOsdHeight - 14)
    int posX = wa.left + (wa.right - wa.left - kOsdWidth) / 2;
    int posY = bottomAnchor - (kOsdHeight - 14) - 14;

    // Avoid overlapping Windows taskbar hover thumbnail preview if currently open
    HWND thumbWnd = FindWindowW(L"TaskListThumbnailWnd", nullptr);
    if (thumbWnd && IsWindowVisible(thumbWnd)) {
        RECT tr{};
        if (GetWindowRect(thumbWnd, &tr) && tr.top > wa.top + 80) {
            posY = std::min(posY, static_cast<int>(tr.top) - (kOsdHeight - 14) - 12);
        }
    }

    // If Windows Start Menu or Search overlay is open over bottom-center, shift OSD cleanly beside it
    struct StartOverlayCtx {
        HMONITOR mon = nullptr;
        bool found = false;
        RECT rc{};
    } soCtx{mon, false, {}};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
            return TRUE;
        }
        auto* ctx = reinterpret_cast<StartOverlayCtx*>(lp);
        if (MonitorFromWindow(h, MONITOR_DEFAULTTONULL) != ctx->mon) return TRUE;
        RECT r{};
        if (!GetWindowRect(h, &r)) return TRUE;
        if ((r.right - r.left) < 280 || (r.bottom - r.top) < 280) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (!pid) return TRUE;
        std::wstring exe = ToLower(GetProcessExeName(pid));
        if (exe == L"startmenuexperiencehost.exe" || exe == L"searchhost.exe" ||
            exe == L"searchapp.exe" || exe == L"shellexperiencehost.exe") {
            ctx->found = true;
            ctx->rc = r;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&soCtx));

    if (soCtx.found) {
        RECT osdRc{posX + 12, posY + 8, posX + kOsdWidth - 12, posY + kOsdHeight - 14};
        RECT inter{};
        if (IntersectRect(&inter, &osdRc, &soCtx.rc)) {
            int tryRight = static_cast<int>(soCtx.rc.right) + 6;
            int tryLeft = static_cast<int>(soCtx.rc.left) - (kOsdWidth - 12) - 6;
            const int midStart = (soCtx.rc.left + soCtx.rc.right) / 2;
            const bool preferLeft = (anchor.x < midStart) && (tryLeft >= wa.left + 8);
            if (preferLeft) {
                posX = tryLeft;
            } else if (tryRight + kOsdWidth <= wa.right - 8) {
                posX = tryRight;
            } else if (tryLeft >= wa.left + 8) {
                posX = tryLeft;
            } else if (soCtx.rc.top - kOsdHeight - 8 >= wa.top + 8) {
                posY = static_cast<int>(soCtx.rc.top) - kOsdHeight - 8;
            }
        }
    }

    outPosX = posX;
    outPosY = posY;
    POINT ptDst{posX, posY};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screenDC, &ptDst, &sizeWnd, g_osdMemDc, &ptSrc, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screenDC);
}

LRESULT CALLBACK OsdWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_SHOW_OSD: {
        int px = 0, py = 0;
        RenderOsdWindow(hwnd, px, py);
        SetWindowPos(hwnd, HWND_TOPMOST, px, py, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetTimer(hwnd, kOsdHideTimerId, kOsdTimeoutMs, nullptr);
        return 0;
    }
    case WM_TIMER:
        if (wp == kOsdHideTimerId) {
            KillTimer(hwnd, kOsdHideTimerId);
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kOsdHideTimerId);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void EnsureOsdWindowCreated() {
    if (g_osdWnd && IsWindow(g_osdWnd)) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OsdWndProc;
    wc.hInstance = g_instance;
    wc.lpszClassName = kOsdClass;
    RegisterClassExW(&wc);

    g_osdWnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kOsdClass, L"", WS_POPUP,
        0, 0, kOsdWidth, kOsdHeight,
        nullptr, nullptr, g_instance, nullptr);
}

// ---------------------------------------------------------------------------
// Threads: UIA+WASAPI Worker + WH_MOUSE_LL Hook Thread
// ---------------------------------------------------------------------------

struct ACCENT_POLICY_NF {
    int AccentState;
    int AccentFlags;
    DWORD GradientColor;
    int AnimationId;
};

struct WINCOMP_ATTRIB_DATA_NF {
    DWORD Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

using PFN_SetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, WINCOMP_ATTRIB_DATA_NF*);
using PFN_RtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
using PFN_InitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName, DWORD pid, LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName, CLSID tapClsid, LPCWSTR wszInitializationData);

#pragma pack(push, 1)
struct TaskbarSharedCfg {
    uint32_t magic;       // 0x4E465442 ('NFTB')
    uint32_t seq;
    int32_t style;        // 0=default, 1=clear, 2=blur, 3=acrylic, 4=opaque, 5=newyear, 6=nothing, 7=theme
    int32_t opacity;      // 0..100
    int32_t maximized;    // 1 if active window maximized on monitor
    int32_t lightTheme;   // 1 if SystemUsesLightTheme
    uint32_t extMagic;    // 0x56324E46 ('FN2V')
    uint32_t themeBgRgb;  // 0x00RRGGBB
    uint32_t themeAccRgb; // 0x00RRGGBB
    int32_t themeFlags;   // bit0=hasCustomTheme, bit1=isDarkTheme
};
#pragma pack(pop)

constexpr wchar_t kTaskbarCfgMapName[] = L"Local\\NexusFlow_TaskbarCfg_v2";
constexpr uint32_t kTaskbarCfgMagic = 0x4E465442u;
// {8C95E32F-AD4B-4E60-B234-9F8E7D6C5B4A}
constexpr CLSID CLSID_NexusTaskbarTAP = {
    0x8C95E32F, 0xAD4B, 0x4E60, {0xB2, 0x34, 0x9F, 0x8E, 0x7D, 0x6C, 0x5B, 0x4A}
};

HANDLE g_tbCfgMap = nullptr;
TaskbarSharedCfg* g_tbCfgView = nullptr;
uint32_t g_tbCfgSeq = 1;
DWORD g_attachedExplorerPid = 0;
DWORD g_clearedDwmPid = 0;
std::wstring g_extractedTapPath;

int StyleNameToCode(const std::wstring& s) {
    if (s == L"clear") return 1;
    if (s == L"blur") return 2;
    if (s == L"acrylic") return 3;
    if (s == L"opaque") return 4;
    if (s == L"newyear") return 5;
    if (s == L"nothing") return 6;
    if (s == L"theme") return 7;
    if (s == L"docklike") return 8;
    if (s == L"tiles") return 9;
    if (s == L"bubbles") return 10;
    return 0;
}

bool IsPersistentAllAppsStyle(const std::wstring& s) {
    return (s == L"docklike" || s == L"tiles" || s == L"bubbles");
}

void EnsureTaskbarSharedMap() {
    // Gracefully silence any legacy v1 TAP if Explorer is still hosting it
    if (HANDLE legacy = OpenFileMappingW(FILE_MAP_WRITE, FALSE, L"Local\\NexusFlow_TaskbarCfg_v1")) {
        if (auto* lv = static_cast<TaskbarSharedCfg*>(MapViewOfFile(legacy, FILE_MAP_WRITE, 0, 0, sizeof(TaskbarSharedCfg)))) {
            lv->style = 0;
            lv->maximized = 0;
            lv->seq += 2;
            UnmapViewOfFile(lv);
        }
        CloseHandle(legacy);
    }
    if (g_tbCfgView) return;
    if (!g_tbCfgMap) {
        g_tbCfgMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        0, sizeof(TaskbarSharedCfg), kTaskbarCfgMapName);
    }
    if (g_tbCfgMap && !g_tbCfgView) {
        g_tbCfgView = static_cast<TaskbarSharedCfg*>(
            MapViewOfFile(g_tbCfgMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TaskbarSharedCfg)));
        if (g_tbCfgView) {
            g_tbCfgView->magic = kTaskbarCfgMagic;
            g_tbCfgView->style = 0;
            g_tbCfgView->opacity = 35;
            g_tbCfgView->maximized = 0;
            g_tbCfgView->lightTheme = 0;
            g_tbCfgView->extMagic = 0x56324E46u;
            g_tbCfgView->themeBgRgb = 0x181818u;
            g_tbCfgView->themeAccRgb = 0xD71921u;
            g_tbCfgView->themeFlags = 0;
            g_tbCfgView->seq = ++g_tbCfgSeq;
        }
    }
}

void CloseTaskbarSharedMap() {
    if (g_tbCfgView) {
        g_tbCfgView->style = 0;
        g_tbCfgView->seq = ++g_tbCfgSeq;
        UnmapViewOfFile(g_tbCfgView);
        g_tbCfgView = nullptr;
    }
    if (g_tbCfgMap) {
        CloseHandle(g_tbCfgMap);
        g_tbCfgMap = nullptr;
    }
}

bool EnsureTapDllExtracted(std::wstring& outPath) {
    if (!g_extractedTapPath.empty() && GetFileAttributesW(g_extractedTapPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        outPath = g_extractedTapPath;
        return true;
    }
    HMODULE mod = g_instance ? g_instance : GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(IDR_TASKBAR_TAP_DLL), RT_RCDATA);
    if (!res) {
        LogVolDiag(L"EnsureTapDllExtracted: FindResourceW(IDR_TASKBAR_TAP_DLL) failed err=%lu", GetLastError());
        return false;
    }
    DWORD sz = SizeofResource(mod, res);
    HGLOBAL loaded = LoadResource(mod, res);
    const void* bytes = loaded ? LockResource(loaded) : nullptr;
    if (!bytes || sz == 0) {
        LogVolDiag(L"EnsureTapDllExtracted: LockResource failed");
        return false;
    }

    // Simple FNV-1a checksum so updated builds never collide with locked Explorer DLL
    uint32_t hash = 2166136261u;
    const auto* p = static_cast<const uint8_t*>(bytes);
    for (DWORD i = 0; i < sz; ++i) {
        hash ^= p[i];
        hash *= 16777619u;
    }

    std::wstring dir = AppDataDir();
    CreateDirectoryW(dir.c_str(), nullptr);

    wchar_t nameBuf[64]{};
    _snwprintf_s(nameBuf, _TRUNCATE, L"\\NexusFlowTaskbar_%08X.dll", hash);
    std::wstring target = dir + nameBuf;

    // Best-effort cleanup of older TAP DLL versions
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dir + L"\\NexusFlowTaskbar*.dll").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            std::wstring candidate = dir + L"\\" + fd.cFileName;
            if (_wcsicmp(candidate.c_str(), target.c_str()) != 0) {
                DeleteFileW(candidate.c_str());
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &fad) &&
        fad.nFileSizeLow == sz && fad.nFileSizeHigh == 0) {
        g_extractedTapPath = target;
        outPath = target;
        return true;
    }

    HANDLE f = CreateFileW(target.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        LogVolDiag(L"EnsureTapDllExtracted: CreateFileW(%s) err=%lu", target.c_str(), GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(f, bytes, sz, &written, nullptr);
    CloseHandle(f);
    if (!ok || written != sz) {
        LogVolDiag(L"EnsureTapDllExtracted: WriteFile failed ok=%d written=%lu", ok, written);
        return false;
    }
    g_extractedTapPath = target;
    outPath = target;
    return true;
}

void ClearLegacyWin11DwmStateOnce(DWORD explorerPid) {
    if (g_clearedDwmPid == explorerPid) return;
    g_clearedDwmPid = explorerPid;
    auto pSetComp = reinterpret_cast<PFN_SetWindowCompositionAttribute>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    auto clearClass = [&](const wchar_t* cls) {
        for (HWND h = FindWindowExW(nullptr, nullptr, cls, nullptr); h;
             h = FindWindowExW(nullptr, h, cls, nullptr)) {
            DWORD autoBackdrop = 0; // DWMSBT_AUTO
            DwmSetWindowAttribute(h, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &autoBackdrop, sizeof(autoBackdrop));
            if (pSetComp) {
                ACCENT_POLICY_NF policy{};
                WINCOMP_ATTRIB_DATA_NF data{19, &policy, sizeof(policy)};
                pSetComp(h, &data);
            }
        }
    };
    clearClass(L"Shell_TrayWnd");
    clearClass(L"Shell_SecondaryTrayWnd");
}

void EnsureWin11XamlTapAttached(DWORD explorerPid) {
    if (!explorerPid) return;
    wchar_t mtxName[64]{};
    _snwprintf_s(mtxName, _TRUNCATE, L"Local\\NexusFlow_TapAlive_v2_%lu", explorerPid);
    if (HANDLE alive = OpenMutexW(SYNCHRONIZE, FALSE, mtxName)) {
        CloseHandle(alive);
        g_attachedExplorerPid = explorerPid;
        return;
    }
    g_attachedExplorerPid = 0;

    std::wstring tapPath;
    if (!EnsureTapDllExtracted(tapPath)) return;

    HMODULE xamlMod = LoadLibraryW(L"Windows.UI.Xaml.dll");
    if (!xamlMod) {
        LogVolDiag(L"EnsureWin11XamlTapAttached: LoadLibrary(Windows.UI.Xaml.dll) err=%lu", GetLastError());
        return;
    }
    auto pInitDiag = reinterpret_cast<PFN_InitializeXamlDiagnosticsEx>(
        GetProcAddress(xamlMod, "InitializeXamlDiagnosticsEx"));
    if (!pInitDiag) {
        LogVolDiag(L"EnsureWin11XamlTapAttached: GetProcAddress(InitializeXamlDiagnosticsEx) failed");
        return;
    }

    HRESULT hr = pInitDiag(L"VisualDiagConnection1", explorerPid, nullptr,
                           tapPath.c_str(), CLSID_NexusTaskbarTAP, nullptr);
    LogVolDiag(L"InitializeXamlDiagnosticsEx(pid=%lu, dll=%s) -> 0x%08X",
               explorerPid, tapPath.c_str(), static_cast<unsigned>(hr));
    if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        g_attachedExplorerPid = explorerPid;
    }
}

bool QueryIsWin11() {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    bool is11 = false;
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        auto rtlVer = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (rtlVer) {
            OSVERSIONINFOW vi{sizeof(vi)};
            if (rtlVer(&vi) == 0) {
                is11 = (vi.dwMajorVersion > 10) ||
                       (vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 22000);
            }
        }
    }
    cached = is11 ? 1 : 0;
    return is11;
}

struct MaxCheckCtx {
    HMONITOR mon = nullptr;
    bool hasMaximized = false;
};

BOOL CALLBACK EnumMaximizedProc(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || !IsZoomed(hwnd)) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return TRUE;
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) > 0) {
        if (wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
            return TRUE;
        }
    }
    auto* ctx = reinterpret_cast<MaxCheckCtx*>(lp);
    if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) == ctx->mon) {
        ctx->hasMaximized = true;
        return FALSE;
    }
    return TRUE;
}

bool IsMonitorMaximized(HWND trayHwnd) {
    HMONITOR mon = MonitorFromWindow(trayHwnd, MONITOR_DEFAULTTONULL);
    if (!mon) return false;
    MaxCheckCtx ctx{mon, false};
    EnumWindows(EnumMaximizedProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.hasMaximized;
}

bool IsSystemLightTaskbar() {
    DWORD val = 0, sz = sizeof(val);
    HKEY key = nullptr;
    bool light = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        if (RegQueryValueExW(key, L"SystemUsesLightTheme", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS) {
            light = (val != 0);
        }
        RegCloseKey(key);
    }
    return light;
}

void EnsureWinTransparencyEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        DWORD val = 1, sz = sizeof(val);
        if (RegQueryValueExW(key, L"EnableTransparency", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS && val == 0) {
            DWORD one = 1;
            RegSetValueExW(key, L"EnableTransparency", 0, REG_DWORD,
                           reinterpret_cast<const BYTE*>(&one), sizeof(one));
        }
        RegCloseKey(key);
    }
}

void ApplyStyleToTrayHwnd(HWND h, const std::wstring& style, int opacityPct, bool dynamicMode,
                          const NexusTheme::CompactThemePalette& pal, bool followTheme) {
    if (!h || !IsWindow(h)) return;
    static auto pSetComp = reinterpret_cast<PFN_SetWindowCompositionAttribute>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!pSetComp) return;

    std::wstring effective = style;
    if (dynamicMode && effective != L"default" && !IsPersistentAllAppsStyle(effective) && IsMonitorMaximized(h)) {
        effective = L"default";
    }

    const bool light = IsSystemLightTaskbar();
    auto rgbToBgr = [](uint32_t rgb) -> DWORD {
        const DWORD r = (rgb >> 16) & 0xFFu;
        const DWORD g = (rgb >> 8) & 0xFFu;
        const DWORD b = rgb & 0xFFu;
        return (b << 16) | (g << 8) | r;
    };
    const bool useThemeTint = (effective == L"nothing") ||
                              (effective == L"theme") ||
                              (followTheme && pal.hasCustomThemeTint && !light);
    const DWORD bgr = (effective == L"nothing")
        ? 0x000D0A0Au
        : (useThemeTint ? rgbToBgr(pal.bgRgb) : (light ? 0x00F5F2EEu : 0x00181512u));
    const int clampedOp = std::clamp(opacityPct, 0, 100);
    const BYTE alphaByte = static_cast<BYTE>(std::lround((clampedOp / 100.0f) * 215.0f));

    ACCENT_POLICY_NF policy{};
    // On Windows 11, NEVER apply legacy WCA_ACCENT_POLICY acrylic/blur (AccentState 3/4) on Shell_TrayWnd:
    // DWM stalls Shell_TrayWnd auto-hide slide animations! Let NexusTaskbarTAP drive XAML effects cleanly,
    // and only use ultra-fast AccentState=2 (no backdrop blur) to clear the default window backdrop plate.
    if (QueryIsWin11()) {
        if (effective != L"default") {
            policy.AccentState = 2; // ACCENT_ENABLE_TRANSPARENTGRADIENT (0-alpha = zero DWM blur lag)
            policy.AccentFlags = 2;
            policy.GradientColor = 0x00000000u;
        } else {
            policy.AccentState = 0; // ACCENT_DISABLED
            policy.AccentFlags = 0;
            policy.GradientColor = 0;
        }
        static std::unordered_map<HWND, std::pair<int, DWORD>> s_lastW11Policy;
        auto itP = s_lastW11Policy.find(h);
        if (itP != s_lastW11Policy.end() &&
            itP->second.first == policy.AccentState &&
            itP->second.second == policy.GradientColor) {
            return;
        }
        s_lastW11Policy[h] = {policy.AccentState, policy.GradientColor};
        WINCOMP_ATTRIB_DATA_NF data{19 /*WCA_ACCENT_POLICY*/, &policy, sizeof(policy)};
        pSetComp(h, &data);
        return;
    }

    if (effective == L"clear") {
        policy.AccentState = 2; // ACCENT_ENABLE_TRANSPARENTGRADIENT
        policy.AccentFlags = 2;
        BYTE clearA = (clampedOp == 0) ? 0 : static_cast<BYTE>(std::lround((clampedOp / 100.0f) * 145.0f));
        policy.GradientColor = (static_cast<DWORD>(clearA) << 24) | bgr;
    } else if (effective == L"blur") {
        policy.AccentState = 3; // ACCENT_ENABLE_BLURBEHIND
        policy.AccentFlags = 2;
        policy.GradientColor = (static_cast<DWORD>(std::max<BYTE>(1, alphaByte)) << 24) | bgr;
    } else if (effective == L"acrylic" || effective == L"nothing" || effective == L"theme") {
        policy.AccentState = 4; // ACCENT_ENABLE_ACRYLICBLURBEHIND
        policy.AccentFlags = 2;
        BYTE acA = (effective == L"nothing")
            ? static_cast<BYTE>(130 + std::lround((clampedOp / 100.0f) * 105.0f))
            : static_cast<BYTE>(std::max<BYTE>(24, alphaByte));
        policy.GradientColor = (static_cast<DWORD>(acA) << 24) | bgr;
    } else if (effective == L"opaque") {
        policy.AccentState = 1; // ACCENT_ENABLE_GRADIENT
        policy.AccentFlags = 2;
        BYTE opAlpha = static_cast<BYTE>(180 + std::lround((clampedOp / 100.0f) * 75.0f));
        policy.GradientColor = (static_cast<DWORD>(opAlpha) << 24) | bgr;
    } else if (effective == L"docklike") {
        policy.AccentState = 4; // ACCENT_ENABLE_ACRYLICBLURBEHIND
        policy.AccentFlags = 2;
        BYTE dockA = static_cast<BYTE>(195 + std::lround((clampedOp / 100.0f) * 45.0f));
        policy.GradientColor = (static_cast<DWORD>(dockA) << 24) | 0x00161412u;
    } else if (effective == L"tiles" || effective == L"bubbles") {
        policy.AccentState = 2; // ACCENT_ENABLE_TRANSPARENTGRADIENT
        policy.AccentFlags = 2;
        policy.GradientColor = 0x02121014u;
    } else if (effective == L"newyear") {
        policy.AccentState = 4; // ACCENT_ENABLE_ACRYLICBLURBEHIND with winter pine-sapphire tint
        policy.AccentFlags = 2;
        const DWORD nyBgr = light ? 0x00EAE2C6u : 0x002B240Bu; // ABGR midnight spruce-sapphire
        BYTE nyAlpha = static_cast<BYTE>(115 + std::lround((clampedOp / 100.0f) * 105.0f));
        policy.GradientColor = (static_cast<DWORD>(nyAlpha) << 24) | nyBgr;
    } else {
        policy.AccentState = 0; // ACCENT_DISABLED
        policy.AccentFlags = 0;
        policy.GradientColor = 0;
    }

    static std::unordered_map<HWND, std::pair<int, DWORD>> s_lastW10Policy;
    auto itP = s_lastW10Policy.find(h);
    if (itP != s_lastW10Policy.end() &&
        itP->second.first == policy.AccentState &&
        itP->second.second == policy.GradientColor) {
        return;
    }
    s_lastW10Policy[h] = {policy.AccentState, policy.GradientColor};
    WINCOMP_ATTRIB_DATA_NF data{19 /*WCA_ACCENT_POLICY*/, &policy, sizeof(policy)};
    pSetComp(h, &data);
}

void ApplyTaskbarAppearanceAll(bool forceReset = false) {
    std::wstring style;
    int opacity = 35;
    bool dynamicMode = true;
    bool followTheme = true;
    {
        std::lock_guard<std::mutex> lock(g_styleMutex);
        style = forceReset ? L"default" : g_tbStyle;
        opacity = g_tbOpacity;
        dynamicMode = g_tbDynamic;
        followTheme = g_tbFollowTheme;
    }

    const int tid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    const auto pal = NexusTheme::ResolveCompactThemePalette(tid);
    if (!forceReset && followTheme && style == L"default" && tid == 10) {
        style = L"nothing";
    }

    if (style == L"default" && !g_tbWasCustomized && !forceReset) return;
    if (style != L"default") {
        g_tbWasCustomized = true;
    }

    if (QueryIsWin11()) {
        HWND mainTray = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD explorerPid = 0;
        if (mainTray) GetWindowThreadProcessId(mainTray, &explorerPid);

        EnsureTaskbarSharedMap();
        bool anyMaximized = false;
        if (dynamicMode && style != L"default" && !IsPersistentAllAppsStyle(style)) {
            if (mainTray && IsMonitorMaximized(mainTray)) anyMaximized = true;
            if (!anyMaximized) {
                for (HWND h = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); h;
                     h = FindWindowExW(nullptr, h, L"Shell_SecondaryTrayWnd", nullptr)) {
                    if (IsMonitorMaximized(h)) {
                        anyMaximized = true;
                        break;
                    }
                }
            }
        }

        static bool s_appliedNonDefault = false;
        static bool s_appliedMax = false;
        static HWND s_appliedTray = nullptr;
        static HWND s_appliedBridge = nullptr;

        HWND curBridge = mainTray
            ? FindWindowExW(mainTray, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr)
            : nullptr;

        int styleCode = StyleNameToCode(style);
        int light = IsSystemLightTaskbar() ? 1 : 0;
        int maxFlag = anyMaximized ? 1 : 0;
        int op = std::clamp(opacity, 0, 100);
        int tFlags = ((followTheme && pal.hasCustomThemeTint) ? 1 : 0) | (pal.dark ? 2 : 0);

        const bool bridgeChanged = (curBridge != s_appliedBridge);

        if (g_tbCfgView) {
            if (g_tbCfgView->style != styleCode || g_tbCfgView->opacity != op ||
                g_tbCfgView->maximized != maxFlag || g_tbCfgView->lightTheme != light ||
                g_tbCfgView->themeBgRgb != pal.bgRgb || g_tbCfgView->themeAccRgb != pal.accentRgb ||
                g_tbCfgView->themeFlags != tFlags || bridgeChanged) {
                if (g_tbCfgSeq & 1u) ++g_tbCfgSeq;
                g_tbCfgView->seq = ++g_tbCfgSeq; // odd = write in progress
                MemoryBarrier();
                g_tbCfgView->style = styleCode;
                g_tbCfgView->opacity = op;
                g_tbCfgView->maximized = maxFlag;
                g_tbCfgView->lightTheme = light;
                g_tbCfgView->extMagic = 0x56324E46u;
                g_tbCfgView->themeBgRgb = pal.bgRgb;
                g_tbCfgView->themeAccRgb = pal.accentRgb;
                g_tbCfgView->themeFlags = tFlags;
                MemoryBarrier();
                g_tbCfgView->seq = ++g_tbCfgSeq; // even = committed
            }
        }

        if (style != L"default" && explorerPid) {
            EnsureWin11XamlTapAttached(explorerPid);
        }

        // Keep XAML visual bridge & AccentState=2 fresh only when Explorer bridge/state actually changed (zero periodic DWM stalls).
        const bool wantNonDefault = (style != L"default");
        const bool stateChanged = forceReset || (wantNonDefault != s_appliedNonDefault) ||
                                  (anyMaximized != s_appliedMax) ||
                                  (mainTray != s_appliedTray) || bridgeChanged;
        if (stateChanged) {
            s_appliedNonDefault = wantNonDefault;
            s_appliedMax = anyMaximized;
            s_appliedTray = mainTray;
            s_appliedBridge = curBridge;
            if (wantNonDefault) EnsureWinTransparencyEnabled();
            for (HWND h = FindWindowExW(nullptr, nullptr, L"Shell_TrayWnd", nullptr); h;
                 h = FindWindowExW(nullptr, h, L"Shell_TrayWnd", nullptr)) {
                ApplyStyleToTrayHwnd(h, style, opacity, dynamicMode, pal, followTheme);
            }
            for (HWND h = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); h;
                 h = FindWindowExW(nullptr, h, L"Shell_SecondaryTrayWnd", nullptr)) {
                ApplyStyleToTrayHwnd(h, style, opacity, dynamicMode, pal, followTheme);
            }
        }

        if (style == L"default") {
            g_tbWasCustomized = false;
        }
        return;
    }

    // Windows 10 path: apply SetWindowCompositionAttribute only on change or 1.2s refresh (cached per HWND)
    static std::wstring s_w10Style;
    static int s_w10Op = -1;
    static uint32_t s_w10Bg = 0;
    static ULONGLONG s_w10LastMs = 0;
    const ULONGLONG nowW10 = GetTickCount64();
    if (forceReset || style != s_w10Style || opacity != s_w10Op || pal.bgRgb != s_w10Bg || (nowW10 - s_w10LastMs) >= 1200) {
        s_w10Style = style;
        s_w10Op = opacity;
        s_w10Bg = pal.bgRgb;
        s_w10LastMs = nowW10;
        auto applyClass = [&](const wchar_t* cls) {
            for (HWND h = FindWindowExW(nullptr, nullptr, cls, nullptr); h;
                 h = FindWindowExW(nullptr, h, cls, nullptr)) {
                ApplyStyleToTrayHwnd(h, style, opacity, dynamicMode, pal, followTheme);
                if (style == L"default") {
                    SendNotifyMessageW(h, WM_THEMECHANGED, 0, 0);
                }
            }
        };
        applyClass(L"Shell_TrayWnd");
        applyClass(L"Shell_SecondaryTrayWnd");
    }

    if (style == L"default") {
        g_tbWasCustomized = false;
    }
}

DWORD WINAPI AppearanceThreadProc(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    RefreshTrayRectCache();
    while (!g_stopping.load()) {
        bool activeStyle = false;
        {
            std::lock_guard<std::mutex> lock(g_styleMutex);
            activeStyle = (g_tbStyle != L"default");
        }
        WaitForSingleObject(g_styleEvent, activeStyle ? 360 : 600);
        if (g_stopping.load()) break;
        RefreshTrayRectCache();
        ApplyTaskbarAppearanceAll();
    }
    if (g_tbWasCustomized) {
        ApplyTaskbarAppearanceAll(true);
        if (QueryIsWin11()) Sleep(200);
    }
    CloseTaskbarSharedMap();
    CoUninitialize();
    return 0;
}

DWORD WINAPI UiaWorkerThreadProc(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IUIAutomation> uia;
    ComPtr<IMMDeviceEnumerator> enumerator;
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia));
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

    while (!g_stopping.load()) {
        if (g_pendingDelta.load() == 0) {
            WaitForSingleObject(g_reqEvent, INFINITE);
        }
        if (g_stopping.load()) break;
        int delta = g_pendingDelta.exchange(0);
        if (delta != 0) {
            POINT pt{g_pendingX.load(), g_pendingY.load()};
            TryAdjustTaskbarAppVolume(uia.Get(), enumerator.Get(), pt, delta);
        }
    }

    g_hotVolCache = {};
    enumerator.Reset();
    uia.Reset();
    CoUninitialize();
    return 0;
}

LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && wp == WM_MOUSEWHEEL && g_enabled.load() && !g_stopping.load()) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        if (ms && IsPointInCachedTrayRect(ms->pt)) {
            const int delta = GET_WHEEL_DELTA_WPARAM(ms->mouseData);
            if (delta != 0 && g_reqEvent) {
                g_pendingX.store(ms->pt.x);
                g_pendingY.store(ms->pt.y);
                g_pendingDelta.fetch_add(delta);
                SetEvent(g_reqEvent);
                return 1; // Non-blocking: 0 Win32 IPC inside WH_MOUSE_LL!
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

DWORD WINAPI OsdThreadProc(LPVOID startedEvent) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    EnsureOsdWindowCreated();
    if (startedEvent) SetEvent(static_cast<HANDLE>(startedEvent));

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    HWND osd = g_osdWnd.exchange(nullptr);
    if (osd && IsWindow(osd)) {
        DestroyWindow(osd);
    }
    ReleaseOsdD2d();
    CoUninitialize();
    return 0;
}

DWORD WINAPI MouseHookThreadProc(LPVOID startedEvent) {
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, g_instance, 0);
    if (startedEvent) SetEvent(static_cast<HANDLE>(startedEvent));

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_mouseHook) {
        UnhookWindowsHookEx(g_mouseHook);
        g_mouseHook = nullptr;
    }
    return 0;
}

} // namespace

void ShowVolumeOSD(float volume, const std::wstring& appName) {
    {
        std::lock_guard<std::mutex> lock(g_osdMutex);
        g_osdVolume = std::clamp(volume, 0.0f, 1.0f);
        if (!appName.empty()) g_osdAppName = appName;
    }
    HWND osd = g_osdWnd.load();
    if (osd && IsWindow(osd)) {
        PostMessageW(osd, WM_APP_SHOW_OSD, 0, 0);
    }
    NotifyIslandVolume(volume, appName);
}

void SetTaskbarWheelVolumeEnabled(bool enabled) {
    g_enabled.store(enabled);
}

void SetVolumeOsdTheme(int mode) {
    g_osdThemeMode.store(std::clamp(mode, 0, 2));
}

void SetTaskbarAppearanceConfig(const std::wstring& style, int opacityPct, bool dynamicOnMaximized, bool followTheme) {
    std::wstring low = ToLower(style);
    if (low.empty()) low = L"default";
    const int tid = NexusTheme::g_activeThemeId.load(std::memory_order_relaxed);
    if (low != L"default" || (followTheme && tid == 10)) EnsureWinTransparencyEnabled();
    {
        std::lock_guard<std::mutex> lock(g_styleMutex);
        g_tbStyle = low;
        g_tbOpacity = std::clamp(opacityPct, 0, 100);
        g_tbDynamic = dynamicOnMaximized;
        g_tbFollowTheme = followTheme;
    }
    if (g_styleEvent) SetEvent(g_styleEvent);
}

bool GetWindowsTaskbarAutoHide() {
    APPBARDATA abd{sizeof(abd)};
    UINT_PTR state = SHAppBarMessage(ABM_GETSTATE, &abd);
    return (state & ABS_AUTOHIDE) != 0;
}

void SetWindowsTaskbarAutoHide(bool autoHide) {
    APPBARDATA abd{sizeof(abd)};
    abd.lParam = autoHide ? ABS_AUTOHIDE : 0;
    SHAppBarMessage(ABM_SETSTATE, &abd);
}

bool IsWindows11OrGreaterOS() {
    return QueryIsWin11();
}

bool GetWin11TaskbarAlignCenter() {
    HKEY key = nullptr;
    DWORD val = 1, sz = sizeof(val);
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                      0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        RegQueryValueExW(key, L"TaskbarAl", nullptr, nullptr, reinterpret_cast<LPBYTE>(&val), &sz);
        RegCloseKey(key);
    }
    return val != 0;
}

void SetWin11TaskbarAlignCenter(bool center) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                        0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        DWORD val = center ? 1 : 0;
        RegSetValueExW(key, L"TaskbarAl", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(key);
        SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"TraySettings"));
    }
}

void StartTaskbarVolumeMonitor(HINSTANCE instance) {
    if (g_hookThread) return;
    g_instance = instance;
    g_stopping = false;

    g_reqEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_styleEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_workerThread = CreateThread(nullptr, 0, UiaWorkerThreadProc, nullptr, 0, nullptr);
    g_appearanceThread = CreateThread(nullptr, 0, AppearanceThreadProc, nullptr, 0, nullptr);

    HANDLE osdStarted = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_osdThread = CreateThread(nullptr, 0, OsdThreadProc, osdStarted, 0, &g_osdThreadId);
    if (g_osdThread && osdStarted) WaitForSingleObject(osdStarted, 3000);
    if (osdStarted) CloseHandle(osdStarted);

    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hookThread = CreateThread(nullptr, 0, MouseHookThreadProc, started, 0, &g_hookThreadId);
    if (g_hookThread && started) {
        WaitForSingleObject(started, 3000);
    }
    if (started) CloseHandle(started);
}

void StopTaskbarVolumeMonitor() {
    g_stopping = true;
    if (g_hookThread) {
        PostThreadMessageW(g_hookThreadId, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hookThread, 3000);
        CloseHandle(g_hookThread);
        g_hookThread = nullptr;
        g_hookThreadId = 0;
    }
    if (g_osdThread) {
        PostThreadMessageW(g_osdThreadId, WM_QUIT, 0, 0);
        WaitForSingleObject(g_osdThread, 3000);
        CloseHandle(g_osdThread);
        g_osdThread = nullptr;
        g_osdThreadId = 0;
    }
    if (g_reqEvent) SetEvent(g_reqEvent);
    if (g_styleEvent) SetEvent(g_styleEvent);
    if (g_workerThread) {
        WaitForSingleObject(g_workerThread, 3000);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
    if (g_appearanceThread) {
        WaitForSingleObject(g_appearanceThread, 3000);
        CloseHandle(g_appearanceThread);
        g_appearanceThread = nullptr;
    }
    if (g_reqEvent) { CloseHandle(g_reqEvent); g_reqEvent = nullptr; }
    if (g_styleEvent) { CloseHandle(g_styleEvent); g_styleEvent = nullptr; }
}
