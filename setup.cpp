#include "NexusUI.h"
#include "resource.h"

#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kSetupClass[] = L"NexusFlowSetupWnd";
constexpr wchar_t kControlClass[] = L"NexusFlowControl";
constexpr wchar_t kAppVersion[] = L"1.2.0";
constexpr int kWinW = 640;
constexpr int kWinH = 486;
constexpr float kCornerR = 24.0f;

constexpr UINT WM_APP_PROGRESS = WM_APP + 10;
constexpr UINT WM_APP_FINISHED = WM_APP + 11;
constexpr UINT_PTR kAnimTimerId = 1;

enum class SetupMode { Install, Uninstall };
enum class SetupStage { Prompt, Working, Done, Error };

struct SetupState {
    HINSTANCE instance = nullptr;
    HWND hwnd = nullptr;

    SetupMode mode = SetupMode::Install;
    SetupStage stage = SetupStage::Prompt;
    bool alreadyInstalled = false;

    std::wstring installDir;
    bool optDesktopShortcut = true;
    bool optStartMenuShortcut = true;
    bool optAutoStart = false;
    bool optLaunchAfter = true;
    bool autoRunOnOpen = false;

    bool optResetTweaks = true;
    bool optRemoveUserData = false;

    std::atomic<float> progressTarget{0.0f};
    float progressCur = 0.0f;
    std::mutex textMtx;
    std::wstring statusStep;
    std::wstring errorText;

    NexusTheme::ThemeColors theme = NexusTheme::GetTheme(6); // Neon default matching icon

    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fmtLogo;
    ComPtr<IDWriteTextFormat> fmtTitle;
    ComPtr<IDWriteTextFormat> fmtSub;
    ComPtr<IDWriteTextFormat> fmtRow;
    ComPtr<IDWriteTextFormat> fmtBtn;

    float hoverX = -1.0f;
    float hoverY = -1.0f;
    int lastZone = -1;
};

SetupState g_st;

D2D1_RECT_F R(float x, float y, float w, float h) { return D2D1::RectF(x, y, x + w, y + h); }
bool Hit(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom; }

D2D1_RECT_F CloseBtnRect()       { return R(kWinW - 56.0f, 22.0f, 34.0f, 34.0f); }
D2D1_RECT_F PathCardRect()       { return R(28.0f, 96.0f, kWinW - 56.0f, 64.0f); }
D2D1_RECT_F BrowseBtnRect()      { return R(kWinW - 148.0f, 110.0f, 104.0f, 36.0f); }
D2D1_RECT_F OptionRowRect(int i) { return R(28.0f, 174.0f + i * 58.0f, kWinW - 56.0f, 50.0f); }
D2D1_RECT_F FooterLeftBtnRect()  { return R(28.0f, kWinH - 64.0f, 150.0f, 40.0f); }
D2D1_RECT_F FooterPrimBtnRect()  { return R(kWinW - 258.0f, kWinH - 64.0f, 230.0f, 40.0f); }

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring GetFolder(int csidl) {
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, buf))) {
        return buf;
    }
    return L"";
}

std::wstring DefaultInstallDir() {
    std::wstring local = GetFolder(CSIDL_LOCAL_APPDATA);
    if (local.empty()) return L"C:\\NexusFlow";
    return local + L"\\NexusFlow";
}

std::wstring AppDataNexusDir() {
    std::wstring app = GetFolder(CSIDL_APPDATA);
    return app.empty() ? L"" : (app + L"\\NexusFlow");
}

bool IsAutoStartRegPresent() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return false;
    DWORD type = 0, sz = 0;
    LONG r = RegQueryValueExW(k, L"NexusFlow", nullptr, &type, nullptr, &sz);
    if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || sz < sizeof(wchar_t)) {
        RegCloseKey(k);
        return false;
    }
    std::wstring buf(sz / sizeof(wchar_t) + 1, L'\0');
    DWORD rd = sz;
    r = RegQueryValueExW(k, L"NexusFlow", nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &rd);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS) return false;
    buf[rd / sizeof(wchar_t)] = L'\0';
    return !buf.empty() && buf[0] != L'\0';
}

void ApplyAutoStartReg(const std::wstring& exePath, bool enabled) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    if (enabled) {
        std::wstring cmd = L"\"" + exePath + L"\" --background";
        RegSetValueExW(k, L"NexusFlow", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(cmd.c_str()),
                       static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"NexusFlow");
    }
    RegCloseKey(k);
}

void LoadThemeFromExistingConfig() {
    std::wstring app = AppDataNexusDir();
    int tid = 6; // Neon default
    if (!app.empty()) {
        std::wstring cfg = app + L"\\config.ini";
        if (GetFileAttributesW(cfg.c_str()) != INVALID_FILE_ATTRIBUTES) {
            int saved = GetPrivateProfileIntW(L"Switcher", L"theme", 6, cfg.c_str());
            if (saved >= 1 && saved <= 6 && saved != 3) tid = saved;
        }
    }
    g_st.theme = NexusTheme::GetTheme(tid);
}

void StopRunningNexusFlow() {
    if (HWND ctrl = FindWindowW(kControlClass, nullptr)) {
        DWORD_PTR res = 0;
        SendMessageTimeoutW(ctrl, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 600, &res);
        Sleep(250);
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring exe = ToLower(pe.szExeFile);
            if (exe == L"nexusflowsettings.exe") {
                HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (p) {
                    if (WaitForSingleObject(p, 900) != WAIT_OBJECT_0) {
                        TerminateProcess(p, 0);
                        WaitForSingleObject(p, 1500);
                    }
                    CloseHandle(p);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

bool CreateShortcut(const std::wstring& lnkPath, const std::wstring& targetExe,
                    const std::wstring& workDir, const std::wstring& desc) {
    ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        return false;
    }
    link->SetPath(targetExe.c_str());
    link->SetWorkingDirectory(workDir.c_str());
    link->SetDescription(desc.c_str());
    link->SetIconLocation(targetExe.c_str(), 0);
    ComPtr<IPersistFile> pf;
    if (FAILED(link.As(&pf))) return false;
    return SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE));
}

bool ExtractPayloadTo(const std::wstring& destPath, DWORD& outBytes) {
    outBytes = 0;
    HRSRC res = FindResourceW(g_st.instance, MAKEINTRESOURCEW(IDR_SETUP_PAYLOAD), RT_RCDATA);
    if (!res) return false;
    DWORD sz = SizeofResource(g_st.instance, res);
    HGLOBAL loaded = LoadResource(g_st.instance, res);
    if (!loaded || sz == 0) return false;
    const void* data = LockResource(loaded);
    if (!data) return false;

    for (int attempt = 0; attempt < 5; ++attempt) {
        HANDLE f = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            BOOL ok = WriteFile(f, data, sz, &written, nullptr);
            CloseHandle(f);
            if (ok && written == sz) {
                outBytes = sz;
                return true;
            }
        }
        Sleep(200);
    }
    return false;
}

void WriteUninstallRegistry(const std::wstring& dir, const std::wstring& exePath,
                            const std::wstring& uninstPath, DWORD sizeBytes) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\NexusFlow",
                        0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) {
        return;
    }
    auto setStr = [&](const wchar_t* name, const std::wstring& v) {
        RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()),
                       static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    };
    auto setDword = [&](const wchar_t* name, DWORD v) {
        RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    };

    setStr(L"DisplayName", L"NexusFlow");
    setStr(L"DisplayVersion", kAppVersion);
    setStr(L"Publisher", L"Rens45");
    setStr(L"DisplayIcon", exePath);
    setStr(L"InstallLocation", dir);
    setStr(L"UninstallString", L"\"" + uninstPath + L"\" --uninstall");
    setDword(L"NoModify", 1);
    setDword(L"NoRepair", 1);
    setDword(L"EstimatedSize", std::max<DWORD>(1, sizeBytes / 1024));
    RegCloseKey(k);
}

void RestoreDesktopFoldersEmergency() {
    wchar_t upBuf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"USERPROFILE", upBuf, MAX_PATH) || !upBuf[0]) return;
    std::wstring desk = GetFolder(CSIDL_DESKTOPDIRECTORY);
    if (desk.empty()) desk = std::wstring(upBuf) + L"\\Desktop";
    std::wstring root = std::wstring(upBuf) + L"\\.nexusflow\\desktop_folders";
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) return;

    auto freeTarget = [](const std::wstring& dir, const std::wstring& name) -> std::wstring {
        std::error_code locEc;
        std::filesystem::path p(name);
        std::wstring stem = p.stem().wstring();
        std::wstring ext = p.extension().wstring();
        std::wstring cand = dir + L"\\" + name;
        for (int n = 2; std::filesystem::exists(cand, locEc) && n < 1000; ++n) {
            cand = dir + L"\\" + stem + L" (" + std::to_wstring(n) + L")" + ext;
        }
        return cand;
    };

    bool anyMoveFailed = false;
    // 1. Restore via manifest.txt (preserving original locations)
    std::wstring mfPath = root + L"\\manifest.txt";
    HANDLE h = CreateFileW(mfPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        std::string raw;
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 4 * 1024 * 1024) {
            raw.resize(static_cast<size_t>(sz.QuadPart));
            DWORD rd = 0; ReadFile(h, &raw[0], static_cast<DWORD>(raw.size()), &rd, nullptr);
            raw.resize(rd);
        }
        CloseHandle(h);
        int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), static_cast<int>(raw.size()), nullptr, 0);
        if (wlen > 0) {
            std::wstring w(static_cast<size_t>(wlen), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), static_cast<int>(raw.size()), &w[0], wlen);
            size_t pos = 0;
            while (pos < w.size()) {
                size_t eol = w.find(L'\n', pos);
                std::wstring line = (eol == std::wstring::npos) ? w.substr(pos) : w.substr(pos, eol - pos);
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                size_t bar = line.find(L'|');
                if (bar != std::wstring::npos && bar > 0 && bar + 1 < line.size()) {
                    std::wstring stored = line.substr(0, bar);
                    std::wstring orig = line.substr(bar + 1);
                    if (std::filesystem::exists(stored, ec)) {
                        std::filesystem::path op(orig);
                        std::wstring origDir = op.parent_path().wstring();
                        if (origDir.empty() || !std::filesystem::is_directory(origDir, ec)) origDir = desk;
                        std::wstring dst = freeTarget(origDir, op.filename().wstring());
                        if (!MoveFileExW(stored.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                            anyMoveFailed = true;
                        }
                    }
                }
                if (eol == std::wstring::npos) break;
                pos = eol + 1;
            }
        }
    }

    // 2. Fallback sweep for any remaining files in Games/Social/Tools/Other
    for (const wchar_t* sub : {L"Games", L"Social", L"Tools", L"Other"}) {
        std::wstring dir = root + L"\\" + sub;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (_wcsicmp(entry.path().filename().c_str(), L"desktop.ini") == 0) continue;
            std::wstring dst = freeTarget(desk, entry.path().filename().wstring());
            if (!MoveFileExW(entry.path().c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                anyMoveFailed = true;
            }
        }
    }
    if (!anyMoveFailed) DeleteFileW(mfPath.c_str());
}

void RollbackWindowsTweaksOnUninstall() {
    // Restore default Windows selection color if needed
    HKEY colKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Colors", 0, KEY_SET_VALUE, &colKey) == ERROR_SUCCESS) {
        const wchar_t defHilight[] = L"0 120 215";
        const wchar_t defHot[] = L"0 102 204";
        RegSetValueExW(colKey, L"Hilight", 0, REG_SZ, reinterpret_cast<const BYTE*>(defHilight), sizeof(defHilight));
        RegSetValueExW(colKey, L"HotTrackingColor", 0, REG_SZ, reinterpret_cast<const BYTE*>(defHot), sizeof(defHot));
        RegCloseKey(colKey);
    }
    int elems[2] = {COLOR_HIGHLIGHT, COLOR_HOTLIGHT};
    COLORREF cols[2] = {RGB(0, 120, 215), RGB(0, 102, 204)};
    SetSysColors(2, elems, cols);

    // Reload default Windows cursor scheme
    HKEY curKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &curKey) == ERROR_SUCCESS) {
        wchar_t scheme[256]{};
        DWORD type = 0;
        DWORD sz = sizeof(scheme) - sizeof(wchar_t);
        if (RegQueryValueExW(curKey, nullptr, nullptr, &type, reinterpret_cast<LPBYTE>(scheme), &sz) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            scheme[std::min<size_t>(sz / sizeof(wchar_t), std::size(scheme) - 1)] = L'\0';
            if (wcsstr(scheme, L"NexusFlow") != nullptr) {
                const wchar_t emptyScheme[] = L"";
                RegSetValueExW(curKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(emptyScheme), sizeof(emptyScheme));
                const wchar_t* names[] = {
                    L"Arrow", L"Help", L"AppStarting", L"Wait", L"Crosshair", L"IBeam",
                    L"NWPen", L"No", L"SizeNS", L"SizeWE", L"SizeNWSE", L"SizeNESW",
                    L"SizeAll", L"UpArrow", L"Hand"
                };
                for (const wchar_t* n : names) RegDeleteValueW(curKey, n);
                SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, SPIF_SENDCHANGE);
            }
        }
        RegCloseKey(curKey);
    }
}

void PostProgress(float pct, const wchar_t* text) {
    g_st.progressTarget.store(pct);
    {
        std::lock_guard<std::mutex> lock(g_st.textMtx);
        g_st.statusStep = text ? text : L"";
    }
    if (g_st.hwnd) PostMessageW(g_st.hwnd, WM_APP_PROGRESS, 0, 0);
}

static void SetSetupError(const wchar_t* text) {
    std::lock_guard<std::mutex> lock(g_st.textMtx);
    g_st.errorText = text ? text : L"";
}

DWORD WINAPI InstallWorkerProc(LPVOID) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    PostProgress(0.15f, L"Остановка запущенной копии NexusFlow...");
    StopRunningNexusFlow();

    std::error_code ec;
    std::filesystem::create_directories(g_st.installDir, ec);
    const std::wstring targetExe = g_st.installDir + L"\\NexusFlowSettings.exe";
    const std::wstring uninstExe = g_st.installDir + L"\\Uninstall.exe";

    PostProgress(0.45f, L"Распаковка файлов приложения...");
    DWORD exeBytes = 0;
    if (!ExtractPayloadTo(targetExe, exeBytes)) {
        SetSetupError(L"Не удалось записать NexusFlowSettings.exe в выбранную папку.");
        if (g_st.hwnd) PostMessageW(g_st.hwnd, WM_APP_FINISHED, 0, 0);
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return 0;
    }

    wchar_t selfExe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfExe, MAX_PATH);
    bool haveUninst = (_wcsicmp(selfExe, uninstExe.c_str()) == 0);
    if (!haveUninst) {
        haveUninst = (CopyFileW(selfExe, uninstExe.c_str(), FALSE) != FALSE);
    }

    PostProgress(0.70f, L"Создание ярлыков...");
    if (g_st.optDesktopShortcut) {
        std::wstring desk = GetFolder(CSIDL_DESKTOPDIRECTORY);
        if (!desk.empty()) {
            CreateShortcut(desk + L"\\NexusFlowSettings.lnk", targetExe, g_st.installDir,
                           L"NexusFlow — 3D Alt+Tab, курсоры и громкость");
        }
    }
    if (g_st.optStartMenuShortcut) {
        std::wstring progs = GetFolder(CSIDL_PROGRAMS);
        if (!progs.empty()) {
            std::wstring smDir = progs + L"\\NexusFlow";
            std::filesystem::create_directories(smDir, ec);
            CreateShortcut(smDir + L"\\NexusFlow.lnk", targetExe, g_st.installDir, L"NexusFlow");
            if (haveUninst) {
                CreateShortcut(smDir + L"\\Удалить NexusFlow.lnk", uninstExe, g_st.installDir, L"Удалить NexusFlow");
            }
        }
    }

    PostProgress(0.88f, L"Настройка автозагрузки и регистрация в Windows...");
    ApplyAutoStartReg(targetExe, g_st.optAutoStart);
    WriteUninstallRegistry(g_st.installDir, targetExe, haveUninst ? uninstExe : L"", exeBytes);

    PostProgress(1.0f, L"Установка завершена!");
    Sleep(250);
    if (g_st.hwnd) PostMessageW(g_st.hwnd, WM_APP_FINISHED, 1, 0);
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

DWORD WINAPI UninstallWorkerProc(LPVOID) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    PostProgress(0.20f, L"Остановка NexusFlow...");
    StopRunningNexusFlow();

    PostProgress(0.32f, L"Возврат ярлыков рабочего стола...");
    RestoreDesktopFoldersEmergency();

    PostProgress(0.45f, L"Удаление ярлыков и записей автозагрузки...");
    ApplyAutoStartReg(L"", false);
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\NexusFlow");

    std::error_code ec;
    std::wstring desk = GetFolder(CSIDL_DESKTOPDIRECTORY);
    if (!desk.empty()) {
        std::filesystem::remove(desk + L"\\NexusFlowSettings.lnk", ec);
    }
    std::wstring progs = GetFolder(CSIDL_PROGRAMS);
    if (!progs.empty()) {
        std::filesystem::remove_all(progs + L"\\NexusFlow", ec);
    }

    if (g_st.optResetTweaks) {
        PostProgress(0.65f, L"Возврат курсоров и цвета выделения Windows...");
        RollbackWindowsTweaksOnUninstall();
    }

    PostProgress(0.85f, L"Удаление файлов...");
    std::filesystem::remove(g_st.installDir + L"\\NexusFlowSettings.exe", ec);
    std::filesystem::remove(g_st.installDir + L"\\config.ini", ec);

    if (g_st.optRemoveUserData) {
        std::wstring app = AppDataNexusDir();
        if (!app.empty()) std::filesystem::remove_all(app, ec);
    }

    wchar_t selfExe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfExe, MAX_PATH);
    std::wstring uninstExe = g_st.installDir + L"\\Uninstall.exe";
    if (_wcsicmp(selfExe, uninstExe.c_str()) == 0) {
        // Schedule self-deletion via environment variables (no command injection) & CWD in TEMP (so rmdir works)
        wchar_t tempDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempDir);
        if (tempDir[0]) SetCurrentDirectoryW(tempDir);
        SetEnvironmentVariableW(L"NX_DEL_EXE", uninstExe.c_str());
        SetEnvironmentVariableW(L"NX_DEL_DIR", g_st.installDir.c_str());
        wchar_t cmdExe[MAX_PATH]{};
        GetSystemDirectoryW(cmdExe, MAX_PATH);
        std::wstring cmdPath = std::wstring(cmdExe) + L"\\cmd.exe";
        std::wstring cmdLine = L"\"cmd.exe\" /d /c \"ping 127.0.0.1 -n 2 > nul & del /f /q \"%NX_DEL_EXE%\" & rmdir \"%NX_DEL_DIR%\"\"";
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(cmdPath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, tempDir[0] ? tempDir : nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    } else {
        std::filesystem::remove(uninstExe, ec);
        std::filesystem::remove(g_st.installDir, ec);
    }

    PostProgress(1.0f, L"NexusFlow полностью удалён.");
    Sleep(200);
    if (g_st.hwnd) PostMessageW(g_st.hwnd, WM_APP_FINISHED, 1, 0);
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

bool EnsureD2D() {
    if (!g_st.d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_st.d2d.GetAddressOf()))) {
        return false;
    }
    if (!g_st.dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                reinterpret_cast<IUnknown**>(g_st.dw.GetAddressOf())))) {
        return false;
    }
    if (!g_st.rt && g_st.hwnd) {
        RECT rc{};
        GetClientRect(g_st.hwnd, &rc);
        D2D1_SIZE_U sz = D2D1::SizeU(std::max<UINT>(1, rc.right), std::max<UINT>(1, rc.bottom));
        if (FAILED(g_st.d2d->CreateHwndRenderTarget(
                D2D1::RenderTargetProperties(),
                D2D1::HwndRenderTargetProperties(g_st.hwnd, sz, D2D1_PRESENT_OPTIONS_IMMEDIATELY),
                g_st.rt.GetAddressOf()))) {
            return false;
        }
        g_st.rt->SetDpi(96.0f, 96.0f);
        g_st.rt->CreateSolidColorBrush(g_st.theme.accent, g_st.brush.GetAddressOf());
    }
    auto mkFmt = [&](float size, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align, ComPtr<IDWriteTextFormat>& out) {
        if (out) return;
        if (SUCCEEDED(g_st.dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                DWRITE_FONT_STRETCH_NORMAL, size, L"ru-RU", out.GetAddressOf()))) {
            out->SetTextAlignment(align);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };
    mkFmt(21.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, g_st.fmtLogo);
    mkFmt(21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, g_st.fmtTitle);
    mkFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, g_st.fmtSub);
    mkFmt(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, g_st.fmtRow);
    mkFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, g_st.fmtBtn);
    return g_st.rt && g_st.brush;
}

void FillRound(const D2D1_RECT_F& r, float rad, const D2D1_COLOR_F& col) {
    g_st.brush->SetColor(col);
    g_st.rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g_st.brush.Get());
}

void StrokeRound(const D2D1_RECT_F& r, float rad, const D2D1_COLOR_F& col, float w = 1.0f) {
    g_st.brush->SetColor(col);
    g_st.rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g_st.brush.Get(), w);
}

void DrawTxt(const wchar_t* s, const D2D1_RECT_F& r, IDWriteTextFormat* fmt, const D2D1_COLOR_F& col) {
    if (!s || !fmt) return;
    g_st.brush->SetColor(col);
    g_st.rt->DrawTextW(s, static_cast<UINT32>(wcslen(s)), fmt, r, g_st.brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void DrawOptionRow(int idx, const wchar_t* title, const wchar_t* desc, bool checked) {
    const D2D1_RECT_F r = OptionRowRect(idx);
    const bool hov = (g_st.stage == SetupStage::Prompt) && Hit(r, g_st.hoverX, g_st.hoverY);
    FillRound(r, 13.0f, hov ? g_st.theme.rowHover : g_st.theme.row);
    StrokeRound(r, 13.0f, hov ? g_st.theme.accent : g_st.theme.border, 1.0f);

    DrawTxt(title, R(r.left + 16.0f, r.top + 5.0f, r.right - r.left - 86.0f, 22.0f), g_st.fmtRow.Get(), g_st.theme.text);
    DrawTxt(desc, R(r.left + 16.0f, r.top + 26.0f, r.right - r.left - 86.0f, 18.0f), g_st.fmtSub.Get(), g_st.theme.muted);

    // Toggle switch
    const D2D1_RECT_F tr = R(r.right - 62.0f, r.top + 12.0f, 44.0f, 26.0f);
    FillRound(tr, 13.0f, checked ? g_st.theme.accent : g_st.theme.toggleOff);
    StrokeRound(tr, 13.0f, checked ? g_st.theme.accent : g_st.theme.border, 1.0f);
    const float kx = checked ? (tr.right - 13.0f) : (tr.left + 13.0f);
    const float ky = (tr.top + tr.bottom) * 0.5f;
    g_st.brush->SetColor(checked ? g_st.theme.accentText : g_st.theme.toggleKnob);
    g_st.rt->FillEllipse(D2D1::Ellipse({kx, ky}, 9.5f, 9.5f), g_st.brush.Get());
}

void RenderSetup() {
    if (!EnsureD2D()) return;
    const auto& th = g_st.theme;

    g_st.rt->BeginDraw();
    g_st.rt->Clear(th.background);

    // Subtle header strip
    g_st.brush->SetColor(th.panel);
    g_st.rt->FillRectangle(R(0.0f, 0.0f, kWinW, 82.0f), g_st.brush.Get());
    g_st.brush->SetColor(th.border);
    g_st.rt->DrawLine({0.0f, 82.0f}, {kWinW, 82.0f}, g_st.brush.Get(), 1.0f);

    FillRound(R(28.0f, 20.0f, 42.0f, 42.0f), 12.0f, th.accent);
    DrawTxt(L"N", R(28.0f, 20.0f, 42.0f, 42.0f), g_st.fmtLogo.Get(), th.accentText);

    const wchar_t* headTitle = (g_st.mode == SetupMode::Uninstall)
        ? L"Удаление NexusFlow"
        : (g_st.alreadyInstalled ? L"Обновление NexusFlow" : L"Установка NexusFlow");
    wchar_t headSub[96]{};
    swprintf_s(headSub, L"Версия %s · %s", kAppVersion,
               (g_st.mode == SetupMode::Uninstall) ? L"Деинсталлятор" : L"3D Alt+Tab, курсоры и громкость");
    DrawTxt(headTitle, R(84.0f, 16.0f, 420.0f, 28.0f), g_st.fmtTitle.Get(), th.text);
    DrawTxt(headSub, R(85.0f, 45.0f, 420.0f, 20.0f), g_st.fmtSub.Get(), th.muted);

    // Close X
    const D2D1_RECT_F closeR = CloseBtnRect();
    const bool hovClose = Hit(closeR, g_st.hoverX, g_st.hoverY);
    FillRound(closeR, 10.0f, hovClose ? th.danger : th.panel2);
    StrokeRound(closeR, 10.0f, hovClose ? th.danger : th.border, 1.0f);
    const float cx = (closeR.left + closeR.right) * 0.5f;
    const float cy = (closeR.top + closeR.bottom) * 0.5f;
    g_st.brush->SetColor(hovClose ? th.dangerText : th.text);
    g_st.rt->DrawLine({cx - 5.5f, cy - 5.5f}, {cx + 5.5f, cy + 5.5f}, g_st.brush.Get(), 1.8f);
    g_st.rt->DrawLine({cx + 5.5f, cy - 5.5f}, {cx - 5.5f, cy + 5.5f}, g_st.brush.Get(), 1.8f);

    if (g_st.stage == SetupStage::Prompt) {
        if (g_st.mode == SetupMode::Install) {
            const D2D1_RECT_F pcard = PathCardRect();
            FillRound(pcard, 13.0f, th.row);
            StrokeRound(pcard, 13.0f, th.border, 1.0f);
            DrawTxt(L"Папка установки", R(pcard.left + 16.0f, pcard.top + 8.0f, 380.0f, 20.0f), g_st.fmtSub.Get(), th.muted);
            DrawTxt(g_st.installDir.c_str(), R(pcard.left + 16.0f, pcard.top + 28.0f, pcard.right - pcard.left - 144.0f, 24.0f),
                    g_st.fmtRow.Get(), th.text);

            const D2D1_RECT_F brw = BrowseBtnRect();
            const bool hovBrw = Hit(brw, g_st.hoverX, g_st.hoverY);
            FillRound(brw, 10.0f, hovBrw ? th.rowHover : th.panel2);
            StrokeRound(brw, 10.0f, hovBrw ? th.accent : th.border, 1.0f);
            DrawTxt(L"Обзор...", brw, g_st.fmtBtn.Get(), th.text);

            DrawOptionRow(0, L"Ярлык на Рабочем столе", L"Создать значок NexusFlowSettings.lnk на рабочем столе", g_st.optDesktopShortcut);
            DrawOptionRow(1, L"Ярлык в меню «Пуск»", L"Добавить папку NexusFlow в список программ Windows", g_st.optStartMenuShortcut);
            DrawOptionRow(2, L"Запускать вместе с Windows", L"Автозагрузка фонового сервиса при входе в систему", g_st.optAutoStart);
            DrawOptionRow(3, L"Запустить сразу после установки", L"Автоматически открыть NexusFlow по завершении", g_st.optLaunchAfter);
        } else {
            const D2D1_RECT_F icard = PathCardRect();
            FillRound(icard, 13.0f, th.row);
            StrokeRound(icard, 13.0f, th.border, 1.0f);
            DrawTxt(L"Папка с установленным NexusFlow", R(icard.left + 16.0f, icard.top + 8.0f, 460.0f, 20.0f), g_st.fmtSub.Get(), th.muted);
            DrawTxt(g_st.installDir.c_str(), R(icard.left + 16.0f, icard.top + 28.0f, kWinW - 88.0f, 24.0f), g_st.fmtRow.Get(), th.text);

            DrawOptionRow(0, L"Откатить курсоры и цвет выделения Windows",
                          L"Вернуть стандартный синий цвет выделения и системную схему курсоров", g_st.optResetTweaks);
            DrawOptionRow(1, L"Удалить конфиг и скачанные наборы курсоров",
                          L"Очистить папку настроек %APPDATA%\\NexusFlow безвозвратно", g_st.optRemoveUserData);
        }
    } else {
        // Working / Done / Error card
        const D2D1_RECT_F card = R(28.0f, 118.0f, kWinW - 56.0f, 246.0f);
        FillRound(card, 16.0f, th.row);
        StrokeRound(card, 16.0f, (g_st.stage == SetupStage::Error) ? th.danger : th.accent, 1.2f);

        const wchar_t* heading = (g_st.stage == SetupStage::Error)
            ? L"Ошибка установки"
            : ((g_st.stage == SetupStage::Done)
                ? (g_st.mode == SetupMode::Uninstall ? L"Удаление завершено" : L"Всё готово!")
                : (g_st.mode == SetupMode::Uninstall ? L"Удаляем NexusFlow..." : L"Устанавливаем NexusFlow..."));
        DrawTxt(heading, R(card.left + 26.0f, card.top + 28.0f, card.right - card.left - 52.0f, 34.0f),
                g_st.fmtTitle.Get(), th.text);

        std::wstring subMsgStr;
        {
            std::lock_guard<std::mutex> lock(g_st.textMtx);
            subMsgStr = (g_st.stage == SetupStage::Error) ? g_st.errorText : g_st.statusStep;
        }
        DrawTxt(subMsgStr.c_str(), R(card.left + 26.0f, card.top + 72.0f, card.right - card.left - 52.0f, 24.0f),
                g_st.fmtSub.Get(), (g_st.stage == SetupStage::Error) ? th.danger : th.muted);

        const float barW = card.right - card.left - 52.0f;
        const D2D1_RECT_F barBg = R(card.left + 26.0f, card.top + 124.0f, barW, 14.0f);
        FillRound(barBg, 7.0f, th.inputBg);
        StrokeRound(barBg, 7.0f, th.border, 1.0f);
        const float fillW = std::max(0.0f, barW * std::clamp(g_st.progressCur, 0.0f, 1.0f));
        if (fillW > 2.0f) {
            FillRound(R(barBg.left, barBg.top, fillW, 14.0f), 7.0f,
                      (g_st.stage == SetupStage::Error) ? th.danger : th.accent);
        }

        wchar_t pctBuf[16]{};
        swprintf_s(pctBuf, L"%d%%", static_cast<int>(std::lround(g_st.progressCur * 100.0f)));
        DrawTxt(pctBuf, R(barBg.left, barBg.bottom + 14.0f, 120.0f, 24.0f), g_st.fmtRow.Get(), th.accent);
    }

    // Bottom footer bar
    g_st.brush->SetColor(th.panel);
    g_st.rt->FillRectangle(R(0.0f, kWinH - 80.0f, kWinW, 80.0f), g_st.brush.Get());
    g_st.brush->SetColor(th.border);
    g_st.rt->DrawLine({0.0f, kWinH - 80.0f}, {kWinW, kWinH - 80.0f}, g_st.brush.Get(), 1.0f);

    if (g_st.stage == SetupStage::Prompt) {
        if (g_st.mode == SetupMode::Install && g_st.alreadyInstalled) {
            const D2D1_RECT_F lb = FooterLeftBtnRect();
            const bool hovL = Hit(lb, g_st.hoverX, g_st.hoverY);
            FillRound(lb, 12.0f, hovL ? th.danger : th.panel2);
            StrokeRound(lb, 12.0f, hovL ? th.danger : th.border, 1.0f);
            DrawTxt(L"Удалить...", lb, g_st.fmtBtn.Get(), hovL ? th.dangerText : th.text);
        } else if (g_st.mode == SetupMode::Uninstall) {
            const D2D1_RECT_F lb = FooterLeftBtnRect();
            const bool hovL = Hit(lb, g_st.hoverX, g_st.hoverY);
            FillRound(lb, 12.0f, hovL ? th.rowHover : th.panel2);
            StrokeRound(lb, 12.0f, hovL ? th.accent : th.border, 1.0f);
            DrawTxt(L"Отмена", lb, g_st.fmtBtn.Get(), th.text);
        }

        const D2D1_RECT_F pb = FooterPrimBtnRect();
        const bool hovP = Hit(pb, g_st.hoverX, g_st.hoverY);
        const bool isUninst = (g_st.mode == SetupMode::Uninstall);
        const D2D1_COLOR_F pBg = isUninst ? th.danger : th.accent;
        const D2D1_COLOR_F pFg = isUninst ? th.dangerText : th.accentText;
        FillRound(pb, 12.0f, pBg);
        StrokeRound(pb, 12.0f, hovP ? D2D1::ColorF(1, 1, 1, 0.7f) : pBg, 1.2f);
        const wchar_t* btnTxt = isUninst
            ? L"Удалить NexusFlow"
            : (g_st.alreadyInstalled ? L"Обновить" : L"Установить");
        DrawTxt(btnTxt, pb, g_st.fmtBtn.Get(), pFg);
    } else if (g_st.stage == SetupStage::Done || g_st.stage == SetupStage::Error) {
        const D2D1_RECT_F pb = FooterPrimBtnRect();
        const bool hovP = Hit(pb, g_st.hoverX, g_st.hoverY);
        FillRound(pb, 12.0f, th.accent);
        StrokeRound(pb, 12.0f, hovP ? D2D1::ColorF(1, 1, 1, 0.7f) : th.accent, 1.2f);
        DrawTxt(L"Готово", pb, g_st.fmtBtn.Get(), th.accentText);
    }

    // Crisp outer border
    StrokeRound(R(0.75f, 0.75f, kWinW - 1.5f, kWinH - 1.5f), kCornerR - 0.75f, th.border, 1.5f);
    if (g_st.rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        g_st.brush.Reset();
        g_st.rt.Reset();
    }
}

std::wstring NormalizeDir(std::wstring s) {
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    if (s.size() == 3 && s[1] == L':' && (s[2] == L'\\' || s[2] == L'/')) {
        s.pop_back();
    }
    return s;
}

bool CanWriteToInstallDir(const std::wstring& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::wstring probe = dir + L"\\.__nf_write_test.tmp";
    HANDLE f = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
        return true;
    }
    return false;
}

std::wstring BrowseInstallFolder(HWND hwnd) {
    std::wstring res;
    ComPtr<IFileOpenDialog> dlg;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        dlg->SetTitle(L"Выберите папку для установки NexusFlow");
        if (!g_st.installDir.empty()) {
            std::wstring seed = g_st.installDir;
            if (GetFileAttributesW(seed.c_str()) == INVALID_FILE_ATTRIBUTES) {
                std::filesystem::path p(seed);
                if (p.has_parent_path()) seed = p.parent_path().wstring();
            }
            ComPtr<IShellItem> initItem;
            if (SUCCEEDED(SHCreateItemFromParsingName(seed.c_str(), nullptr, IID_PPV_ARGS(&initItem)))) {
                dlg->SetFolder(initItem.Get());
            }
        }
        if (SUCCEEDED(dlg->Show(hwnd))) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    res = p;
                    CoTaskMemFree(p);
                }
            }
        }
        return res;
    }

    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"Выберите папку для установки NexusFlow";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t buf[MAX_PATH]{};
        if (SHGetPathFromIDListW(pidl, buf)) res = buf;
        CoTaskMemFree(pidl);
    }
    return res;
}

static std::wstring QuoteWin32Arg(const std::wstring& s) {
    std::wstring out = L"\"";
    int slashes = 0;
    for (wchar_t c : s) {
        if (c == L'\\') {
            ++slashes;
        } else if (c == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
            slashes = 0;
        } else {
            out.append(slashes, L'\\');
            out.push_back(c);
            slashes = 0;
        }
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

LRESULT CALLBACK SetupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_st.hwnd = hwnd;
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        RECT rc{};
        GetClientRect(hwnd, &rc);
        HRGN rgn = CreateRoundRectRgn(0, 0, rc.right + 1, rc.bottom + 1, 48, 48);
        if (rgn && !SetWindowRgn(hwnd, rgn, TRUE)) DeleteObject(rgn);
        SetTimer(hwnd, kAnimTimerId, 16, nullptr);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        RenderSetup();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == kAnimTimerId) {
            float tgt = g_st.progressTarget.load();
            float diff = tgt - g_st.progressCur;
            if (std::fabs(diff) > 0.002f) {
                g_st.progressCur += diff * 0.22f;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (g_st.progressCur != tgt) {
                g_st.progressCur = tgt;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_APP_PROGRESS:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_APP_FINISHED:
        g_st.stage = (wp != 0) ? SetupStage::Done : SetupStage::Error;
        if (wp != 0 && g_st.mode == SetupMode::Install && g_st.optLaunchAfter) {
            std::wstring exe = g_st.installDir + L"\\NexusFlowSettings.exe";
            ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, g_st.installDir.c_str(), SW_SHOWNORMAL);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        g_st.hoverX = static_cast<float>(GET_X_LPARAM(lp));
        g_st.hoverY = static_cast<float>(GET_Y_LPARAM(lp));
        int zone = 0;
        if (Hit(CloseBtnRect(), g_st.hoverX, g_st.hoverY)) zone = 1;
        else if (g_st.stage == SetupStage::Prompt) {
            if (g_st.mode == SetupMode::Install &&
                (Hit(BrowseBtnRect(), g_st.hoverX, g_st.hoverY) || Hit(PathCardRect(), g_st.hoverX, g_st.hoverY))) zone = 2;
            else if (Hit(FooterPrimBtnRect(), g_st.hoverX, g_st.hoverY)) zone = 3;
            else if (Hit(FooterLeftBtnRect(), g_st.hoverX, g_st.hoverY)) zone = 4;
            const int maxRows = (g_st.mode == SetupMode::Install) ? 4 : 2;
            for (int i = 0; i < maxRows; ++i) {
                if (Hit(OptionRowRect(i), g_st.hoverX, g_st.hoverY)) zone = 10 + i;
            }
        } else if (Hit(FooterPrimBtnRect(), g_st.hoverX, g_st.hoverY)) {
            zone = 5;
        }
        if (zone != g_st.lastZone) {
            g_st.lastZone = zone;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        g_st.hoverX = -1.0f;
        g_st.hoverY = -1.0f;
        if (g_st.lastZone != 0) {
            g_st.lastZone = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && g_st.lastZone > 0) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_LBUTTONDOWN: {
        const float px = static_cast<float>(GET_X_LPARAM(lp));
        const float py = static_cast<float>(GET_Y_LPARAM(lp));
        if (Hit(CloseBtnRect(), px, py)) {
            if (g_st.stage != SetupStage::Working) PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (py < 82.0f) {
            ReleaseCapture();
            SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }
        if (g_st.stage == SetupStage::Prompt) {
            if (g_st.mode == SetupMode::Install) {
                if (Hit(BrowseBtnRect(), px, py) || Hit(PathCardRect(), px, py)) {
                    std::wstring dir = BrowseInstallFolder(hwnd);
                    if (!dir.empty()) {
                        dir = NormalizeDir(dir);
                        if (ToLower(dir).find(L"nexusflow") == std::wstring::npos) {
                            dir += L"\\NexusFlow";
                        }
                        g_st.installDir = NormalizeDir(dir);
                        g_st.alreadyInstalled =
                            GetFileAttributesW((g_st.installDir + L"\\NexusFlowSettings.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
                if (Hit(OptionRowRect(0), px, py)) { g_st.optDesktopShortcut = !g_st.optDesktopShortcut; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
                if (Hit(OptionRowRect(1), px, py)) { g_st.optStartMenuShortcut = !g_st.optStartMenuShortcut; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
                if (Hit(OptionRowRect(2), px, py)) { g_st.optAutoStart = !g_st.optAutoStart; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
                if (Hit(OptionRowRect(3), px, py)) { g_st.optLaunchAfter = !g_st.optLaunchAfter; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
                if (g_st.alreadyInstalled && Hit(FooterLeftBtnRect(), px, py)) {
                    g_st.mode = SetupMode::Uninstall;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (Hit(FooterPrimBtnRect(), px, py)) {
                    if (!CanWriteToInstallDir(g_st.installDir)) {
                        wchar_t selfExe[MAX_PATH]{};
                        GetModuleFileNameW(nullptr, selfExe, MAX_PATH);
                        std::wstring args = L"--auto-run --install-dir " + QuoteWin32Arg(g_st.installDir) +
                                            L" --desk " + (g_st.optDesktopShortcut ? L"1" : L"0") +
                                            L" --start " + (g_st.optStartMenuShortcut ? L"1" : L"0") +
                                            L" --auto " + (g_st.optAutoStart ? L"1" : L"0") +
                                            L" --launch " + (g_st.optLaunchAfter ? L"1" : L"0");
                        HINSTANCE res = ShellExecuteW(hwnd, L"runas", selfExe, args.c_str(), nullptr, SW_SHOWNORMAL);
                        if (reinterpret_cast<INT_PTR>(res) > 32) {
                            PostMessageW(hwnd, WM_CLOSE, 0, 0);
                        } else {
                            g_st.stage = SetupStage::Error;
                            SetSetupError(L"Нужны права администратора для записи в выбранную папку.");
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }
                    g_st.stage = SetupStage::Working;
                    g_st.progressTarget.store(0.05f);
                    HANDLE th = CreateThread(nullptr, 0, InstallWorkerProc, nullptr, 0, nullptr);
                    if (th) {
                        CloseHandle(th);
                    } else {
                        g_st.stage = SetupStage::Error;
                        SetSetupError(L"Не удалось запустить поток установки.");
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            } else {
                if (Hit(OptionRowRect(0), px, py)) { g_st.optResetTweaks = !g_st.optResetTweaks; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
                if (Hit(OptionRowRect(1), px, py)) { g_st.optRemoveUserData = !g_st.optRemoveUserData; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
                if (Hit(FooterLeftBtnRect(), px, py)) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    return 0;
                }
                if (Hit(FooterPrimBtnRect(), px, py)) {
                    if (!CanWriteToInstallDir(g_st.installDir)) {
                        wchar_t selfExe[MAX_PATH]{};
                        GetModuleFileNameW(nullptr, selfExe, MAX_PATH);
                        std::wstring args = L"--uninstall --auto-run --install-dir " + QuoteWin32Arg(g_st.installDir);
                        HINSTANCE res = ShellExecuteW(hwnd, L"runas", selfExe, args.c_str(), nullptr, SW_SHOWNORMAL);
                        if (reinterpret_cast<INT_PTR>(res) > 32) {
                            PostMessageW(hwnd, WM_CLOSE, 0, 0);
                        } else {
                            g_st.stage = SetupStage::Error;
                            SetSetupError(L"Нужны права администратора для удаления из выбранной папки.");
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }
                    g_st.stage = SetupStage::Working;
                    g_st.progressTarget.store(0.05f);
                    HANDLE th = CreateThread(nullptr, 0, UninstallWorkerProc, nullptr, 0, nullptr);
                    if (th) {
                        CloseHandle(th);
                    } else {
                        g_st.stage = SetupStage::Error;
                        SetSetupError(L"Не удалось запустить поток удаления.");
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
        } else if (g_st.stage == SetupStage::Done || g_st.stage == SetupStage::Error) {
            if (Hit(FooterPrimBtnRect(), px, py)) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
        }
        return 0;
    }
    case WM_CLOSE:
        if (g_st.stage == SetupStage::Working) return 0;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kAnimTimerId);
        g_st.brush.Reset();
        g_st.rt.Reset();
        g_st.dw.Reset();
        g_st.d2d.Reset();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdLine, int) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_st.instance = instance;
    g_st.installDir = DefaultInstallDir();

    // Check existing installation directory from Uninstall registry key if present
    {
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\NexusFlow",
                          0, KEY_QUERY_VALUE, &k) == ERROR_SUCCESS) {
            DWORD type = 0, sz = 0;
            if (RegQueryValueExW(k, L"InstallLocation", nullptr, &type, nullptr, &sz) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ) && sz >= sizeof(wchar_t)) {
                std::wstring loc(sz / sizeof(wchar_t) + 1, L'\0');
                DWORD rd = sz;
                if (RegQueryValueExW(k, L"InstallLocation", nullptr, &type,
                                     reinterpret_cast<LPBYTE>(loc.data()), &rd) == ERROR_SUCCESS) {
                    loc[rd / sizeof(wchar_t)] = L'\0';
                    loc.resize(wcslen(loc.c_str()));
                    if (!loc.empty()) g_st.installDir = loc;
                }
            }
            RegCloseKey(k);
        }
    }

    g_st.alreadyInstalled =
        GetFileAttributesW((g_st.installDir + L"\\NexusFlowSettings.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    g_st.optAutoStart = IsAutoStartRegPresent();
    LoadThemeFromExistingConfig();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring arg = ToLower(argv[i]);
        if (arg == L"--uninstall" || arg == L"/uninstall") {
            g_st.mode = SetupMode::Uninstall;
        } else if (arg == L"--auto-run") {
            g_st.autoRunOnOpen = true;
        } else if (arg == L"--install-dir" && i + 1 < argc) {
            g_st.installDir = NormalizeDir(argv[++i]);
        } else if (arg == L"--desk" && i + 1 < argc) {
            g_st.optDesktopShortcut = (_wtoi(argv[++i]) != 0);
        } else if (arg == L"--start" && i + 1 < argc) {
            g_st.optStartMenuShortcut = (_wtoi(argv[++i]) != 0);
        } else if (arg == L"--auto" && i + 1 < argc) {
            g_st.optAutoStart = (_wtoi(argv[++i]) != 0);
        } else if (arg == L"--launch" && i + 1 < argc) {
            g_st.optLaunchAfter = (_wtoi(argv[++i]) != 0);
        }
    }
    if (argv) LocalFree(argv);

    g_st.alreadyInstalled =
        GetFileAttributesW((g_st.installDir + L"\\NexusFlowSettings.exe").c_str()) != INVALID_FILE_ATTRIBUTES;

    if (g_st.mode == SetupMode::Install) {
        wchar_t selfPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
        std::wstring selfName = ToLower(std::filesystem::path(selfPath).filename().wstring());
        if (selfName == L"uninstall.exe") {
            g_st.mode = SetupMode::Uninstall;
        }
    }

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = SetupWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSetupClass;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&wc);

    const int x = (GetSystemMetrics(SM_CXSCREEN) - kWinW) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - kWinH) / 2;
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, kSetupClass, L"NexusFlow Setup",
                                WS_POPUP | WS_MINIMIZEBOX, x, y, kWinW, kWinH,
                                nullptr, nullptr, instance, nullptr);
    if (!hwnd) {
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    if (g_st.autoRunOnOpen) {
        g_st.stage = SetupStage::Working;
        g_st.progressTarget.store(0.05f);
        LPTHREAD_START_ROUTINE proc = (g_st.mode == SetupMode::Uninstall) ? UninstallWorkerProc : InstallWorkerProc;
        HANDLE th = CreateThread(nullptr, 0, proc, nullptr, 0, nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            g_st.stage = SetupStage::Error;
            SetSetupError(L"Не удалось запустить рабочий поток.");
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}
