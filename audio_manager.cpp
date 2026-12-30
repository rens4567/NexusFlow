#include "audio_manager.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <algorithm>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

static std::unordered_map<DWORD, DWORD> BuildParentPidMap() {
    std::unordered_map<DWORD, DWORD> parents;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return parents;
    PROCESSENTRY32W pe{sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
        do {
            parents[pe.th32ProcessID] = pe.th32ParentProcessID;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return parents;
}

static bool IsSameOrDescendantPid(DWORD candidatePid, DWORD rootPid,
                                  const std::unordered_map<DWORD, DWORD>& parents) {
    if (!candidatePid || !rootPid) return false;
    if (candidatePid == rootPid) return true;
    DWORD cur = candidatePid;
    for (int depth = 0; depth < 8; ++depth) {
        auto it = parents.find(cur);
        if (it == parents.end() || it->second == 0 || it->second == cur) break;
        if (it->second == rootPid) return true;
        cur = it->second;
    }
    return false;
}

static bool AdjustSessionsForPidOrTree(IAudioSessionManager2* manager, DWORD rootPid, float delta) {
    if (!manager || !rootPid || delta == 0.0f) return false;
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(manager->GetSessionEnumerator(&sessions)) || !sessions) return false;
    int count = 0;
    sessions->GetCount(&count);

    std::unordered_map<DWORD, DWORD> parents;
    bool builtMap = false;
    bool changed = false;

    for (int pass = 0; pass < 2 && !changed; ++pass) {
        if (pass == 1 && !builtMap) {
            parents = BuildParentPidMap();
            builtMap = true;
        }
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> control;
            ComPtr<IAudioSessionControl2> control2;
            ComPtr<ISimpleAudioVolume> volume;
            DWORD sessionPid = 0;

            if (FAILED(sessions->GetSession(i, &control))) continue;
            if (FAILED(control.As(&control2))) continue;
            if (FAILED(control2->GetProcessId(&sessionPid))) continue;
            const bool match = (pass == 0)
                ? (sessionPid == rootPid)
                : IsSameOrDescendantPid(sessionPid, rootPid, parents);
            if (!match) continue;
            if (FAILED(control.As(&volume))) continue;

            float current = 0.0f;
            if (SUCCEEDED(volume->GetMasterVolume(&current))) {
                float next = std::clamp(current + delta, 0.0f, 1.0f);
                if (SUCCEEDED(volume->SetMasterVolume(next, nullptr))) changed = true;
            }
        }
    }
    return changed;
}

static DWORD ResolveAudioPid(HWND hwnd) {
    if (!hwnd) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return 0;

    wchar_t exeName[MAX_PATH]{};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, exeName, &sz)) {
            wchar_t* base = wcsrchr(exeName, L'\\');
            base = base ? base + 1 : exeName;
            if (_wcsicmp(base, L"ApplicationFrameHost.exe") == 0) {
                struct Ctx { DWORD* out; } ctx{ &pid };
                EnumChildWindows(hwnd, [](HWND child, LPARAM lp) -> BOOL {
                    wchar_t cls[128]{};
                    GetClassNameW(child, cls, 128);
                    if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
                        DWORD childPid = 0;
                        GetWindowThreadProcessId(child, &childPid);
                        if (childPid) { *((Ctx*)lp)->out = childPid; return FALSE; }
                    }
                    return TRUE;
                }, (LPARAM)&ctx);
            }
        }
        CloseHandle(hProc);
    }
    return pid;
}

bool ChangeAppVolume(HWND hwnd, float delta) {
    if (!hwnd || delta == 0.0f) return false;

    HRESULT hrInit = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    // ?????????? ? ??? RPC_E_CHANGED_MODE (COM ??? ??????????????? ? ?????? ??????).

    DWORD pid = ResolveAudioPid(hwnd);
    if (!pid) {
        if (SUCCEEDED(hrInit)) CoUninitialize();
        return false;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioSessionManager2> manager;
    bool changed = false;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &manager);

    if (SUCCEEDED(hr) && manager) {
        changed = AdjustSessionsForPidOrTree(manager.Get(), pid, delta);
    }

    if (SUCCEEDED(hrInit)) CoUninitialize();
    return changed;
}

bool AudioManager::AdjustProcessVolume(DWORD processId, int wheelDelta) {
    if (!processId || !wheelDelta) return false;

    HRESULT hrInit = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioSessionManager2> manager;
    bool changed = false;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &manager);

    if (SUCCEEDED(hr) && manager) {
        changed = AdjustSessionsForPidOrTree(manager.Get(), processId, wheelDelta / 120.0f * 0.05f);
    }

    if (SUCCEEDED(hrInit)) CoUninitialize();
    return changed;
}
