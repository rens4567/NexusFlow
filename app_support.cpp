#include "app_support.h"
#include <mmsystem.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <shlobj.h>
#include <filesystem>

static std::mutex g_cfgCacheMtx;
static std::unordered_map<std::wstring, std::wstring> g_cfgCache;
static std::atomic<uint64_t> g_cfgWriteGen{0};

static void EnsureDir(const std::wstring& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
}

std::wstring AppDataDir() {
    static std::wstring cachedDir;
    static std::once_flag flag;
    std::call_once(flag, []() {
        wchar_t buf[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, buf))) {
            std::wstring dir = std::wstring(buf) + L"\\NexusFlow";
            EnsureDir(dir);
            cachedDir = dir;
        } else {
            wchar_t path[MAX_PATH]{};
            GetModuleFileNameW(nullptr, path, MAX_PATH);
            std::wstring result(path);
            auto slash = result.find_last_of(L"\\/");
            result.resize(slash == std::wstring::npos ? 0 : slash + 1);
            cachedDir = result;
        }
    });
    return cachedDir;
}

static void MaybeMigrateLegacyConfig(const std::wstring& dest) {
    static std::once_flag once;
    std::call_once(once, [&]() {
        DWORD attr = GetFileAttributesW(dest.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES) return; // already exists
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring exe(path);
        auto slash = exe.find_last_of(L"\\/");
        std::wstring legacy = (slash == std::wstring::npos ? L"" : exe.substr(0, slash + 1)) + L"config.ini";
        if (legacy == dest) return;
        if (GetFileAttributesW(legacy.c_str()) != INVALID_FILE_ATTRIBUTES) {
            CopyFileW(legacy.c_str(), dest.c_str(), TRUE);
        }
    });
}

std::wstring AppConfigPath() {
    std::wstring p = AppDataDir() + L"\\config.ini";
    MaybeMigrateLegacyConfig(p);
    return p;
}

std::wstring AppStatePath() {
    return AppDataDir() + L"\\state.ini";
}

static const std::unordered_map<std::wstring, std::wstring>& Defaults() {
    static const std::unordered_map<std::wstring, std::wstring> values{
        {L"style", L"flip3d"}, {L"winTabStyle", L"same"},
        {L"monitor", L"cursor"}, {L"currentMonitorOnly", L"0"},
        {L"allMonitorsKey", L"leftOf1"}, {L"shortcut", L"altTab"},
        {L"stickyShortcut", L"0"}, {L"animationDuration", L"420"},
        {L"flipSpeed", L"100"}, {L"showDelay", L"40"},
        {L"showOnSecondTab", L"0"}, {L"tiltAngle", L"30"},
        {L"stackSpacing", L"100"}, {L"windowSize", L"100"},
        {L"depth", L"100"}, {L"maxWindows", L"20"},
        {L"background", L"blur"}, {L"blurAmount", L"35"},
        {L"dimOpacity", L"35"}, {L"showTitle", L"1"},
        {L"titlePosition", L"bottom"}, {L"shadows", L"1"},
        {L"includeMinimized", L"1"}, {L"minimizedContent", L"1"},
        {L"virtualDesktops", L"same"}, {L"managerHiddenWindows", L"0"},
        {L"liveContent", L"all"}, {L"frameRate", L"screen"},
        {L"customFrameRate", L"60"}, {L"hdr", L"1"},
        {L"middleClickClose", L"1"}, {L"closeButton", L"1"},
        {L"hideBars", L"1"},
        {L"theme", L"1"}, {L"frameFx", L"1"},
        {L"groupWindows", L"1"}, {L"wheelVolume", L"1"},
        {L"switchSound", L"builtin:2"}, {L"switchSoundVolume", L"20"},
        {L"switchSoundEnabled", L"0"}, {L"memoryWatchdog", L"1"},
        {L"taskbarStyle", L"default"}, {L"taskbarOpacity", L"35"},
        {L"taskbarDynamic", L"0"}, {L"taskbarFollowTheme", L"1"},
        {L"osdTheme", L"0"},
        {L"taskbarWidgetEnabled", L"1"}, {L"taskbarWidgetSpecsMode", L"0"},
        {L"taskbarWidgetAccent", L"0"}, {L"taskbarBatteryNotify", L"1"},
        {L"taskbarSpecPreset", L"all"}, {L"taskbarShowCpuPct", L"1"},
        {L"taskbarShowCpuTemp", L"0"}, {L"taskbarShowGpuPct", L"1"},
        {L"taskbarShowGpuTemp", L"0"}, {L"taskbarShowRam", L"1"},
        {L"taskbarShowMaxTemp", L"1"}, {L"taskbarShowBatteriesInSpecs", L"0"},
        {L"taskbarRamFormat", L"used"}, {L"taskbarSpecsRate", L"1"},
        {L"festivePreset", L"winter_vibe"},
        {L"snowEnabled", L"1"}, {L"snowDesktopOnly", L"1"}, {L"windowSnowEnabled", L"1"},
        {L"taskbarSnowEnabled", L"1"}, {L"snowplowEnabled", L"1"}, {L"snowplowSkin", L"0"},
        {L"snowDensity", L"1"}, {L"snowSpeedPct", L"95"}, {L"snowFps", L"30"},
        {L"garlandMode", L"1"}, {L"garlandBrightness", L"1"}, {L"garlandOverApps", L"0"},
        {L"treeEnabled", L"1"}, {L"treeDecorEnabled", L"1"}, {L"treeSide", L"0"}, {L"treeScale", L"1"},
        {L"snowmanEnabled", L"1"}, {L"snowmanCount", L"1"}, {L"snowmanScale", L"1"}, {L"snowmanWalk", L"1"},
        {L"nyWidgetEnabled", L"1"}, {L"nyWidgetContent", L"1"},
        {L"nyWidgetStyle", L"1"}, {L"nyWidgetOpacity", L"35"},
        {L"nyWidgetScale", L"1"}, {L"nyWidgetAccent", L"0"},
        {L"nyWidgetLocked", L"0"}, {L"nyWidgetX", L"-1"}, {L"nyWidgetY", L"-1"},
        {L"pcWidgetEnabled", L"0"}, {L"pcWidgetX", L"-1"}, {L"pcWidgetY", L"-1"},
        {L"batWidgetEnabled", L"0"}, {L"batWidgetX", L"-1"}, {L"batWidgetY", L"-1"},
        {L"mediaWidgetEnabled", L"0"}, {L"mediaWidgetX", L"-1"}, {L"mediaWidgetY", L"-1"},
        {L"nyGreetingOnStart", L"1"}, {L"nyMusicOnStart", L"1"},
        {L"stretchCompMode", L"0"},
        {L"phoneBridgeEnabled", L"1"}, {L"phoneRemotePower", L"1"},
        {L"phoneAutoAcceptFiles", L"0"}, {L"phoneReceiveDir", L""},
        {L"phonePairCode", L""}, {L"phonePairToken", L""}, {L"phoneDeviceName", L""},
        {L"islandSkin", L"0"}, {L"islandAccent", L"0"}, {L"islandFollowTheme", L"1"},
        {L"islandBrowserLine", L"1"},
        {L"altTabAccentColor", L"theme"}, {L"weatherCityChosen", L"0"},
        {L"syncWindowsTheme", L"0"}, {L"uiFont", L"Segoe UI"},
        {L"uiFontSize", L"14"}, {L"selectionColor", L"0 120 215"}
    };
    return values;
}

AppStringSetting AppStringSetting::make(const wchar_t* key, int index) {
    wchar_t actual[256]{};
    if (index >= 0) swprintf_s(actual, key, index);
    else wcscpy_s(actual, key);
    uint64_t genBefore = 0;
    {
        std::lock_guard<std::mutex> lock(g_cfgCacheMtx);
        auto hit = g_cfgCache.find(actual);
        if (hit != g_cfgCache.end()) {
            return AppStringSetting(hit->second);
        }
        genBefore = g_cfgWriteGen.load(std::memory_order_acquire);
    }
    const auto it = Defaults().find(actual);
    const wchar_t* fallback = it == Defaults().end() ? L"" : it->second.c_str();
    wchar_t value[1024]{};
    GetPrivateProfileStringW(L"Switcher", actual, fallback, value,
                             static_cast<DWORD>(std::size(value)), AppConfigPath().c_str());
    {
        std::lock_guard<std::mutex> lock(g_cfgCacheMtx);
        auto hit = g_cfgCache.find(actual);
        if (hit != g_cfgCache.end()) {
            return AppStringSetting(hit->second);
        }
        if (g_cfgWriteGen.load(std::memory_order_acquire) == genBefore) {
            g_cfgCache[actual] = value;
        }
    }
    return AppStringSetting(value);
}

std::wstring AppGetStringSetting(const wchar_t* key, const wchar_t* def) {
    if (!key) return def ? def : L"";
    uint64_t genBefore = 0;
    {
        std::lock_guard<std::mutex> lock(g_cfgCacheMtx);
        auto hit = g_cfgCache.find(key);
        if (hit != g_cfgCache.end() && !hit->second.empty()) {
            return hit->second;
        }
        genBefore = g_cfgWriteGen.load(std::memory_order_acquire);
    }
    static constexpr wchar_t kSentinel[] = L"__NX_MISSING_KEY_9F3A__";
    wchar_t value[1024]{};
    GetPrivateProfileStringW(L"Switcher", key, kSentinel, value,
                             static_cast<DWORD>(std::size(value)), AppConfigPath().c_str());
    if (wcscmp(value, kSentinel) == 0) {
        return def ? def : L"";
    }
    std::wstring res = value;
    if (!res.empty()) {
        std::lock_guard<std::mutex> lock(g_cfgCacheMtx);
        auto hit = g_cfgCache.find(key);
        if (hit != g_cfgCache.end() && !hit->second.empty()) {
            return hit->second;
        }
        if (g_cfgWriteGen.load(std::memory_order_acquire) == genBefore) {
            g_cfgCache[key] = res;
        }
    }
    return res;
}

void AppSetStringSetting(const wchar_t* key, const std::wstring& value) {
    if (!key) return;
    {
        std::lock_guard<std::mutex> lock(g_cfgCacheMtx);
        g_cfgWriteGen.fetch_add(1, std::memory_order_release);
        g_cfgCache[key] = value;
    }
    WritePrivateProfileStringW(L"Switcher", key, value.c_str(), AppConfigPath().c_str());
}

int AppGetIntSetting(const wchar_t* key) {
    auto value = AppStringSetting::make(key);
    if (_wcsicmp(value.get(), L"true") == 0) return 1;
    if (_wcsicmp(value.get(), L"false") == 0) return 0;
    return _wtoi(value.get());
}

namespace {

std::mutex g_soundBufMutex;
std::vector<uint8_t> g_soundPlayBuf;
std::wstring g_cachedAudioPath;
FILETIME g_cachedAudioMtime{};
std::vector<uint8_t> g_cachedDecodedWav;

bool DecodeAudioToWavMF(const std::wstring& path, std::vector<uint8_t>& outWav) {
    outWav.clear();
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    static std::once_flag s_mfInitOnce;
    static HRESULT s_mfHr = E_FAIL;
    std::call_once(s_mfInitOnce, []() { s_mfHr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET); });
    if (FAILED(s_mfHr)) {
        if (hrCom == S_OK || hrCom == S_FALSE) CoUninitialize();
        return false;
    }

    Microsoft::WRL::ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)) || !reader) {
        if (hrCom == S_OK || hrCom == S_FALSE) CoUninitialize();
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaType> partial;
    if (SUCCEEDED(MFCreateMediaType(&partial)) && partial) {
        partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        partial->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partial.Get());
    }

    Microsoft::WRL::ComPtr<IMFMediaType> actual;
    if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actual)) || !actual) {
        if (hrCom == S_OK || hrCom == S_FALSE) CoUninitialize();
        return false;
    }

    UINT32 ch = 2, sr = 44100, bps = 16;
    actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
    actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
    if (ch == 0) ch = 2;
    if (sr == 0) sr = 44100;
    if (bps != 8 && bps != 16) {
        if (hrCom == S_OK || hrCom == S_FALSE) CoUninitialize();
        return false;
    }

    std::vector<uint8_t> pcm;
    const size_t kMaxPcmBytes = 16 * 1024 * 1024;
    for (;;) {
        DWORD flags = 0;
        Microsoft::WRL::ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                      0, nullptr, &flags, nullptr, &sample))) {
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;
        Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE* ptr = nullptr;
            DWORD curLen = 0;
            if (SUCCEEDED(buf->Lock(&ptr, nullptr, &curLen)) && ptr && curLen > 0) {
                size_t toCopy = std::min<size_t>(curLen, kMaxPcmBytes - pcm.size());
                if (toCopy > 0) pcm.insert(pcm.end(), ptr, ptr + toCopy);
                buf->Unlock();
            }
        }
        if (pcm.size() >= kMaxPcmBytes) break;
    }

    if (hrCom == S_OK || hrCom == S_FALSE) CoUninitialize();
    if (pcm.empty()) return false;

    const uint32_t dataSz = static_cast<uint32_t>(pcm.size());
    const uint32_t riffSz = 36u + dataSz;
    const uint16_t fmtTag = 1u;
    const uint16_t ch16 = static_cast<uint16_t>(ch);
    const uint32_t sr32 = sr;
    const uint16_t bps16 = static_cast<uint16_t>(bps);
    const uint16_t blkAlign = static_cast<uint16_t>(ch16 * (bps16 / 8));
    const uint32_t byteRate = sr32 * blkAlign;
    const uint32_t fmtSz = 16u;

    outWav.resize(44u + dataSz);
    uint8_t* h = outWav.data();
    std::memcpy(h + 0, "RIFF", 4);
    std::memcpy(h + 4, &riffSz, 4);
    std::memcpy(h + 8, "WAVEfmt ", 8);
    std::memcpy(h + 16, &fmtSz, 4);
    std::memcpy(h + 20, &fmtTag, 2);
    std::memcpy(h + 22, &ch16, 2);
    std::memcpy(h + 24, &sr32, 4);
    std::memcpy(h + 28, &byteRate, 4);
    std::memcpy(h + 32, &blkAlign, 2);
    std::memcpy(h + 34, &bps16, 2);
    std::memcpy(h + 36, "data", 4);
    std::memcpy(h + 40, &dataSz, 4);
    std::memcpy(h + 44, pcm.data(), dataSz);
    return true;
}

bool HasAudioExtCi(const std::wstring& path, const wchar_t* ext) {
    size_t n = wcslen(ext);
    if (path.size() < n) return false;
    return _wcsicmp(path.c_str() + (path.size() - n), ext) == 0;
}

bool ScaleWavBuffer(std::vector<uint8_t>& wav, float gain) {
    if (wav.size() < 44) return false;
    if (std::memcmp(wav.data(), "RIFF", 4) != 0 || std::memcmp(wav.data() + 8, "WAVE", 4) != 0) {
        return false;
    }
    uint16_t formatTag = 0;
    uint16_t bitsPerSample = 0;
    size_t dataOffset = 0;
    size_t dataSize = 0;

    size_t pos = 12;
    while (pos + 8 <= wav.size()) {
        const uint8_t* hdr = wav.data() + pos;
        uint32_t chunkSize = 0;
        std::memcpy(&chunkSize, hdr + 4, 4);
        size_t payload = pos + 8;
        size_t avail = (payload <= wav.size()) ? std::min<size_t>(chunkSize, wav.size() - payload) : 0;
        if (std::memcmp(hdr, "fmt ", 4) == 0 && avail >= 16) {
            std::memcpy(&formatTag, wav.data() + payload, 2);
            std::memcpy(&bitsPerSample, wav.data() + payload + 14, 2);
        } else if (std::memcmp(hdr, "data", 4) == 0) {
            dataOffset = payload;
            dataSize = avail;
        }
        uint64_t step = 8ULL + static_cast<uint64_t>(chunkSize) + (chunkSize & 1u);
        if (step < 8ULL || step > static_cast<uint64_t>(wav.size() - pos)) break;
        pos += static_cast<size_t>(step);
    }

    if (dataOffset == 0 || dataSize == 0) return false;

    if (formatTag == 1 && bitsPerSample == 16) {
        const size_t count = dataSize / 2;
        uint8_t* base = wav.data() + dataOffset;
        for (size_t i = 0; i < count; ++i) {
            int16_t raw = 0;
            std::memcpy(&raw, base + i * 2, sizeof(raw));
            long s = std::lround(static_cast<float>(raw) * gain);
            int16_t out = static_cast<int16_t>(std::clamp<long>(s, -32768L, 32767L));
            std::memcpy(base + i * 2, &out, sizeof(out));
        }
        return true;
    }
    if (formatTag == 1 && bitsPerSample == 8) {
        for (size_t i = 0; i < dataSize; ++i) {
            int centered = static_cast<int>(wav[dataOffset + i]) - 128;
            long s = std::lround(static_cast<float>(centered) * gain) + 128L;
            wav[dataOffset + i] = static_cast<uint8_t>(std::clamp<long>(s, 0L, 255L));
        }
        return true;
    }
    if (formatTag == 3 && bitsPerSample == 32) {
        const size_t count = dataSize / 4;
        uint8_t* base = wav.data() + dataOffset;
        for (size_t i = 0; i < count; ++i) {
            float raw = 0.0f;
            std::memcpy(&raw, base + i * 4, sizeof(raw));
            float out = std::clamp(raw * gain, -1.0f, 1.0f);
            std::memcpy(base + i * 4, &out, sizeof(out));
        }
        return true;
    }
    return false;
}

bool LoadFileBytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 16 * 1024 * 1024) {
        CloseHandle(f);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0;
    BOOL ok = ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &readBytes, nullptr);
    CloseHandle(f);
    if (!ok || readBytes != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

} // namespace

void AppPlaySwitchSound(HMODULE mod, const std::wstring& spec, int volumePercent) {
    if (spec.empty()) return;
    volumePercent = std::clamp(volumePercent, 0, 100);
    if (volumePercent == 0) {
        PlaySoundW(nullptr, nullptr, 0);
        return;
    }

    const float gain = (volumePercent >= 100)
        ? 1.0f
        : std::pow(static_cast<float>(volumePercent) / 100.0f, 1.4f);

    if (spec.rfind(L"builtin:", 0) == 0) {
        int id = _wtoi(spec.c_str() + 8);
        if (id >= 1 && id <= 5) {
            HMODULE hMod = mod ? mod : GetModuleHandleW(nullptr);
            HRSRC res = FindResourceW(hMod, MAKEINTRESOURCEW(200 + id), L"WAVE");
            if (!res && hMod != GetModuleHandleW(nullptr)) {
                hMod = GetModuleHandleW(nullptr);
                res = FindResourceW(hMod, MAKEINTRESOURCEW(200 + id), L"WAVE");
            }
            if (res) {
                DWORD sz = SizeofResource(hMod, res);
                HGLOBAL loaded = LoadResource(hMod, res);
                if (loaded && sz > 0) {
                    const void* data = LockResource(loaded);
                    if (data) {
                        if (volumePercent >= 100) {
                            PlaySoundW(nullptr, nullptr, 0);
                            PlaySoundW(static_cast<LPCWSTR>(data), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
                            return;
                        }
                        std::lock_guard<std::mutex> lock(g_soundBufMutex);
                        PlaySoundW(nullptr, nullptr, 0);
                        const auto* bytes = static_cast<const uint8_t*>(data);
                        g_soundPlayBuf.assign(bytes, bytes + sz);
                        ScaleWavBuffer(g_soundPlayBuf, gain);
                        PlaySoundW(reinterpret_cast<LPCWSTR>(g_soundPlayBuf.data()), nullptr,
                                   SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
                        return;
                    }
                }
            }
            PlaySoundW(MAKEINTRESOURCEW(200 + id), hMod, SND_RESOURCE | SND_ASYNC | SND_NODEFAULT);
            return;
        }
    }

    std::lock_guard<std::mutex> lock(g_soundBufMutex);
    PlaySoundW(nullptr, nullptr, 0);

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool hasFile = GetFileAttributesExW(spec.c_str(), GetFileExInfoStandard, &fad);
    const bool isCompressedOrMp = HasAudioExtCi(spec, L".mp3") || HasAudioExtCi(spec, L".mp4") ||
                                  HasAudioExtCi(spec, L".m4a") || HasAudioExtCi(spec, L".aac") ||
                                  HasAudioExtCi(spec, L".wma");

    if (hasFile) {
        const bool cacheHit = (_wcsicmp(g_cachedAudioPath.c_str(), spec.c_str()) == 0) &&
                              (g_cachedAudioMtime.dwLowDateTime == fad.ftLastWriteTime.dwLowDateTime) &&
                              (g_cachedAudioMtime.dwHighDateTime == fad.ftLastWriteTime.dwHighDateTime) &&
                              !g_cachedDecodedWav.empty();
        if (cacheHit) {
            g_soundPlayBuf = g_cachedDecodedWav;
            if (volumePercent < 100) ScaleWavBuffer(g_soundPlayBuf, gain);
            PlaySoundW(reinterpret_cast<LPCWSTR>(g_soundPlayBuf.data()), nullptr,
                       SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
            return;
        }
    }

    if (!isCompressedOrMp && volumePercent >= 100) {
        PlaySoundW(spec.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
        return;
    }

    if (!isCompressedOrMp && LoadFileBytes(spec, g_soundPlayBuf) && ScaleWavBuffer(g_soundPlayBuf, gain)) {
        PlaySoundW(reinterpret_cast<LPCWSTR>(g_soundPlayBuf.data()), nullptr,
                   SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
        return;
    }

    std::vector<uint8_t> decoded;
    if (DecodeAudioToWavMF(spec, decoded)) {
        g_cachedAudioPath = spec;
        if (hasFile) g_cachedAudioMtime = fad.ftLastWriteTime;
        g_cachedDecodedWav = decoded;
        g_soundPlayBuf = std::move(decoded);
        if (volumePercent < 100) ScaleWavBuffer(g_soundPlayBuf, gain);
        PlaySoundW(reinterpret_cast<LPCWSTR>(g_soundPlayBuf.data()), nullptr,
                   SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
        return;
    }
    PlaySoundW(spec.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
}

void AppStopNewYearMusic() {
    mciSendStringW(L"stop nx_ny_bgm", nullptr, 0, nullptr);
    mciSendStringW(L"close nx_ny_bgm", nullptr, 0, nullptr);
    PlaySoundW(nullptr, nullptr, 0);
}

static bool EnsureMuteSoundExtracted(std::wstring& outPath) {
    static std::mutex s_muteExtractMtx;
    std::lock_guard<std::mutex> lock(s_muteExtractMtx);
    outPath = AppDataDir() + L"\\mute_mic.mp3";
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(304), RT_RCDATA);
    if (!res) return false;
    DWORD sz = SizeofResource(mod, res);
    HGLOBAL loaded = LoadResource(mod, res);
    const void* bytes = (loaded && sz > 0) ? LockResource(loaded) : nullptr;
    if (!bytes || sz == 0) return false;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(outPath.c_str(), GetFileExInfoStandard, &fad) &&
        fad.nFileSizeLow == sz && fad.nFileSizeHigh == 0) {
        return true;
    }

    CreateDirectoryW(AppDataDir().c_str(), nullptr);
    HANDLE f = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(f, bytes, sz, &written, nullptr);
    CloseHandle(f);
    return ok && written == sz;
}

void AppPlayMuteSound(int volumePercent) {
    volumePercent = std::clamp(volumePercent, 5, 100);
    static std::atomic<uint32_t> s_seq{0};
    const uint32_t seq = s_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    std::thread([volumePercent, seq]() {
        std::wstring mp3Path;
        if (!EnsureMuteSoundExtracted(mp3Path)) return;
        wchar_t alias[40]{};
        _snwprintf_s(alias, _TRUNCATE, L"nx_mute_%u", seq);
        std::wstring openCmd = L"open \"" + mp3Path + L"\" type mpegvideo alias " + alias;
        if (mciSendStringW(openCmd.c_str(), nullptr, 0, nullptr) == 0) {
            int mciVol = std::clamp(volumePercent * 10, 50, 1000);
            wchar_t volCmd[96]{};
            _snwprintf_s(volCmd, _TRUNCATE, L"setaudio %s volume to %d", alias, mciVol);
            mciSendStringW(volCmd, nullptr, 0, nullptr);
            std::wstring playCmd = std::wstring(L"play ") + alias + L" wait";
            mciSendStringW(playCmd.c_str(), nullptr, 0, nullptr);
            std::wstring closeCmd = std::wstring(L"close ") + alias;
            mciSendStringW(closeCmd.c_str(), nullptr, 0, nullptr);
        }
    }).detach();
}

static bool EnsureNyMusicExtracted(std::wstring& outPath) {
    outPath = AppDataDir() + L"\\last_christmas.mp3";
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(303), RT_RCDATA);
    if (!res) return false;
    DWORD sz = SizeofResource(mod, res);
    HGLOBAL loaded = LoadResource(mod, res);
    const void* bytes = (loaded && sz > 0) ? LockResource(loaded) : nullptr;
    if (!bytes || sz == 0) return false;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(outPath.c_str(), GetFileExInfoStandard, &fad) &&
        fad.nFileSizeLow == sz && fad.nFileSizeHigh == 0) {
        return true;
    }

    CreateDirectoryW(AppDataDir().c_str(), nullptr);
    HANDLE f = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(f, bytes, sz, &written, nullptr);
    CloseHandle(f);
    return ok && written == sz;
}

void AppPlayNewYearMusic(int volumePercent) {
    volumePercent = std::clamp(volumePercent, 0, 100);
    AppStopNewYearMusic();
    if (volumePercent == 0) return;

    std::wstring mp3Path;
    if (EnsureNyMusicExtracted(mp3Path)) {
        std::wstring openCmd = L"open \"" + mp3Path + L"\" type mpegvideo alias nx_ny_bgm";
        if (mciSendStringW(openCmd.c_str(), nullptr, 0, nullptr) == 0) {
            // Soft ambient volume (MCI accepts 0..1000)
            int mciVol = std::clamp(volumePercent * 10, 0, 1000);
            wchar_t volCmd[96]{};
            _snwprintf_s(volCmd, _TRUNCATE, L"setaudio nx_ny_bgm volume to %d", mciVol);
            mciSendStringW(volCmd, nullptr, 0, nullptr);
            if (mciSendStringW(L"play nx_ny_bgm repeat", nullptr, 0, nullptr) == 0) {
                return;
            }
            mciSendStringW(L"close nx_ny_bgm", nullptr, 0, nullptr);
        }
    }

    // Fallback synthesized chime if resource unavailable (e.g. headless unit test)
    constexpr int kRate = 22050;
    constexpr int kChannels = 2;
    constexpr float kBeatSec = 60.0f / 108.0f; // 108 BPM

    struct Note { float beatStart; float beats; float midi; float amp; bool pad; };
    // MIDI helpers: A4=69 (440 Hz), D5=74, E5=76, F#5=78, G5=79, C#5=73, B4=71, A4=69, D4=62
    static const Note kNotes[] = {
        // Bar 1-2: D major pad (D4, F#4, A4)
        {0.0f, 3.8f, 50.0f, 0.22f, true}, {0.0f, 3.8f, 62.0f, 0.16f, true}, {0.0f, 3.8f, 66.0f, 0.14f, true}, {0.0f, 3.8f, 69.0f, 0.14f, true},
        // "Last Christ-mas, I gave you my heart"
        {0.0f, 0.65f, 78.0f, 0.65f, false}, // F#5
        {0.5f, 1.45f, 78.0f, 0.72f, false}, // F#5
        {2.0f, 0.90f, 76.0f, 0.68f, false}, // E5
        {3.5f, 0.50f, 71.0f, 0.60f, false}, // B4

        // Bar 3-4: B minor pad (B3, D4, F#4)
        {4.0f, 3.8f, 47.0f, 0.22f, true}, {4.0f, 3.8f, 59.0f, 0.16f, true}, {4.0f, 3.8f, 62.0f, 0.14f, true}, {4.0f, 3.8f, 66.0f, 0.14f, true},
        {4.0f, 0.55f, 78.0f, 0.68f, false}, // F#5
        {4.5f, 0.55f, 78.0f, 0.70f, false}, // F#5
        {5.0f, 0.55f, 79.0f, 0.72f, false}, // G5
        {5.5f, 1.65f, 76.0f, 0.74f, false}, // E5
        {7.5f, 0.50f, 73.0f, 0.58f, false}, // C#5

        // Bar 5-6: E minor pad ("But the very next day you gave it away")
        {8.0f, 3.8f, 52.0f, 0.22f, true}, {8.0f, 3.8f, 64.0f, 0.15f, true}, {8.0f, 3.8f, 67.0f, 0.14f, true}, {8.0f, 3.8f, 71.0f, 0.14f, true},
        {8.0f, 0.50f, 74.0f, 0.65f, false},  // D5
        {8.5f, 0.50f, 76.0f, 0.68f, false},  // E5
        {9.0f, 0.50f, 76.0f, 0.68f, false},  // E5
        {9.5f, 0.50f, 78.0f, 0.72f, false},  // F#5
        {10.0f, 1.40f, 74.0f, 0.72f, false}, // D5
        {11.5f, 0.50f, 71.0f, 0.60f, false}, // B4

        // Bar 7-8: A major pad
        {12.0f, 3.8f, 45.0f, 0.22f, true}, {12.0f, 3.8f, 57.0f, 0.16f, true}, {12.0f, 3.8f, 61.0f, 0.14f, true}, {12.0f, 3.8f, 64.0f, 0.14f, true},
        {12.0f, 0.50f, 73.0f, 0.65f, false}, // C#5
        {12.5f, 0.50f, 74.0f, 0.68f, false}, // D5
        {13.0f, 0.50f, 76.0f, 0.70f, false}, // E5
        {13.5f, 1.15f, 73.0f, 0.68f, false}, // C#5
        {14.75f, 1.25f, 69.0f, 0.65f, false},// A4

        // Bar 9-10: D major pad ("This year, to save me from tears...")
        {16.0f, 3.8f, 50.0f, 0.22f, true}, {16.0f, 3.8f, 62.0f, 0.16f, true}, {16.0f, 3.8f, 66.0f, 0.14f, true}, {16.0f, 3.8f, 69.0f, 0.14f, true},
        {16.0f, 0.55f, 78.0f, 0.70f, false}, // F#5
        {16.5f, 1.45f, 76.0f, 0.74f, false}, // E5
        {18.5f, 0.50f, 74.0f, 0.65f, false}, // D5
        {19.0f, 0.50f, 76.0f, 0.68f, false}, // E5
        {19.5f, 0.50f, 78.0f, 0.72f, false}, // F#5

        // Bar 11-12: B minor / A -> D resolve ("I'll give it to someone special")
        {20.0f, 2.0f, 47.0f, 0.20f, true}, {20.0f, 2.0f, 59.0f, 0.15f, true}, {20.0f, 2.0f, 66.0f, 0.14f, true},
        {20.0f, 0.50f, 79.0f, 0.74f, false}, // G5
        {20.5f, 0.50f, 78.0f, 0.70f, false}, // F#5
        {21.0f, 1.00f, 76.0f, 0.68f, false}, // E5
        {22.0f, 2.8f, 50.0f, 0.22f, true}, {22.0f, 2.8f, 62.0f, 0.16f, true}, {22.0f, 2.8f, 66.0f, 0.15f, true}, {22.0f, 2.8f, 69.0f, 0.15f, true},
        {22.0f, 0.50f, 74.0f, 0.66f, false}, // D5
        {22.5f, 0.50f, 76.0f, 0.68f, false}, // E5
        {23.0f, 0.50f, 78.0f, 0.72f, false}, // F#5
        {23.5f, 0.50f, 76.0f, 0.70f, false}, // E5
        {24.0f, 2.60f, 74.0f, 0.80f, false}, // D5 resolve
        {24.0f, 2.60f, 81.0f, 0.40f, false}, // A5 sparkle
    };

    const float totalSec = 27.2f * kBeatSec;
    const size_t numFrames = static_cast<size_t>(totalSec * kRate);
    std::vector<float> mixL(numFrames, 0.0f);
    std::vector<float> mixR(numFrames, 0.0f);

    constexpr float kTwoPi = 6.2831853f;
    for (const auto& n : kNotes) {
        const float freq = 440.0f * std::pow(2.0f, (n.midi - 69.0f) / 12.0f);
        const size_t s0 = static_cast<size_t>(n.beatStart * kBeatSec * kRate);
        const size_t len = static_cast<size_t>(n.beats * kBeatSec * kRate);
        const size_t s1 = std::min(numFrames, s0 + len + (n.pad ? 2200U : 6600U));
        const float pan = n.pad ? 0.5f : std::clamp(0.5f + (n.midi - 74.0f) * 0.025f, 0.25f, 0.75f);
        const float panL = std::cos(pan * 1.570796f);
        const float panR = std::sin(pan * 1.570796f);

        for (size_t i = s0; i < s1; ++i) {
            const float dt = static_cast<float>(i - s0) / kRate;
            float env = 1.0f;
            if (dt < 0.014f) env = dt / 0.014f;
            else env *= n.pad ? std::exp(-dt * 1.1f) : std::exp(-dt * 2.3f);
            if (i > s0 + len) {
                const float rel = static_cast<float>(i - (s0 + len)) / (n.pad ? 2200.0f : 6600.0f);
                env *= std::max(0.0f, 1.0f - rel);
            }
            const float ph = kTwoPi * freq * dt;
            float sample = n.pad
                ? (std::sin(ph) * 0.75f + std::sin(ph * 2.0f) * 0.25f)
                : (std::sin(ph) * 0.72f + std::sin(ph * 2.0f) * 0.28f + std::sin(ph * 3.0f) * 0.12f);
            const float v = sample * env * n.amp;
            mixL[i] += v * panL;
            mixR[i] += v * panR;
        }
    }

    const float gain = std::pow(static_cast<float>(volumePercent) / 100.0f, 1.15f) * 0.52f;
    const uint32_t dataBytes = static_cast<uint32_t>(numFrames * kChannels * sizeof(int16_t));
    std::vector<uint8_t> wav(44 + dataBytes, 0);
    auto write32 = [&](size_t off, uint32_t v) {
        wav[off] = static_cast<uint8_t>(v & 0xFF);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        wav[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        wav[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    };
    auto write16 = [&](size_t off, uint16_t v) {
        wav[off] = static_cast<uint8_t>(v & 0xFF);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    };
    memcpy(&wav[0], "RIFF", 4);
    write32(4, 36 + dataBytes);
    memcpy(&wav[8], "WAVEfmt ", 8);
    write32(16, 16);
    write16(20, 1); // PCM
    write16(22, kChannels);
    write32(24, kRate);
    write32(28, kRate * kChannels * sizeof(int16_t));
    write16(32, kChannels * sizeof(int16_t));
    write16(34, 16);
    memcpy(&wav[36], "data", 4);
    write32(40, dataBytes);

    auto* pcm = reinterpret_cast<int16_t*>(&wav[44]);
    for (size_t i = 0; i < numFrames; ++i) {
        // Global gentle fade out at very end
        float endFade = 1.0f;
        if (numFrames - i < 4000U) endFade = static_cast<float>(numFrames - i) / 4000.0f;
        float l = std::clamp(mixL[i] * gain * endFade, -0.95f, 0.95f);
        float r = std::clamp(mixR[i] * gain * endFade, -0.95f, 0.95f);
        pcm[i * 2]     = static_cast<int16_t>(l * 32767.0f);
        pcm[i * 2 + 1] = static_cast<int16_t>(r * 32767.0f);
    }

    std::lock_guard<std::mutex> lock(g_soundBufMutex);
    PlaySoundW(nullptr, nullptr, 0);
    g_soundPlayBuf = std::move(wav);
    PlaySoundW(reinterpret_cast<LPCWSTR>(g_soundPlayBuf.data()), nullptr,
               SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

void AppLog(const wchar_t* format, ...) {
    wchar_t buffer[2048]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _TRUNCATE, format, args);
    va_end(args);
    OutputDebugStringW(buffer);
    OutputDebugStringW(L"\n");
}

namespace {
struct StretchCacheEntry {
    HMONITOR mon = nullptr;
    ULONGLONG atMs = 0;
    DisplayStretchInfo raw;
};
std::mutex g_stretchMtx;
std::vector<StretchCacheEntry> g_stretchCache;

DisplayStretchInfo ProbeMonitorStretch(HMONITOR mon) {
    DisplayStretchInfo info;
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        info.pxW = std::max<int>(320, mi.rcMonitor.right - mi.rcMonitor.left);
        info.pxH = std::max<int>(240, mi.rcMonitor.bottom - mi.rcMonitor.top);
    } else {
        info.pxW = std::max<int>(320, GetSystemMetrics(SM_CXSCREEN));
        info.pxH = std::max<int>(240, GetSystemMetrics(SM_CYSCREEN));
    }
    info.logicalAspect = static_cast<float>(info.pxW) / static_cast<float>(info.pxH);
    info.isNarrow = (info.pxW <= 1600);

    HDC hdc = nullptr;
    bool createdDc = false;
    if (mi.szDevice[0]) {
        hdc = CreateDCW(L"DISPLAY", mi.szDevice, nullptr, nullptr);
        createdDc = (hdc != nullptr);
    }
    if (!hdc) hdc = GetDC(nullptr);

    float physAspect = 0.0f;
    if (hdc) {
        int logX = GetDeviceCaps(hdc, LOGPIXELSX);
        if (logX >= 96) info.dpiScale = static_cast<float>(logX) / 96.0f;
        int hmm = GetDeviceCaps(hdc, HORZSIZE);
        int vmm = GetDeviceCaps(hdc, VERTSIZE);
        if (hmm > 100 && vmm > 80) {
            float mmRatio = static_cast<float>(hmm) / static_cast<float>(vmm);
            if (mmRatio >= 1.2f && mmRatio <= 3.6f) physAspect = mmRatio;
        }
        if (createdDc) DeleteDC(hdc);
        else ReleaseDC(nullptr, hdc);
    }

    // Cross-check max supported hardware resolution aspect (detects 1440x1080 on 16:9 / 21:9 panels)
    float maxModeAspect = 0.0f;
    uint64_t bestPixels = 0;
    const wchar_t* devName = mi.szDevice[0] ? mi.szDevice : nullptr;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(devName, i, &dm); ++i) {
        uint64_t px = static_cast<uint64_t>(dm.dmPelsWidth) * dm.dmPelsHeight;
        if (px > bestPixels && dm.dmPelsHeight > 0) {
            bestPixels = px;
            maxModeAspect = static_cast<float>(dm.dmPelsWidth) / static_cast<float>(dm.dmPelsHeight);
        }
    }

    if (physAspect <= 0.1f) physAspect = (maxModeAspect > 0.1f) ? maxModeAspect : info.logicalAspect;
    // Prefer standard panel ratio if physical mm & max-mode agree within ~4% (avoids 598x336 rounding drift)
    if (maxModeAspect > 1.2f && std::fabs(physAspect - maxModeAspect) < 0.08f) {
        physAspect = maxModeAspect;
    }
    info.physicalAspect = physAspect;

    float sx = (info.logicalAspect > 0.1f) ? (physAspect / info.logicalAspect) : 1.0f;
    // Never distort mouse/window hitboxes by default; keep 1:1 logical coordinates on every resolution.
    info.compScaleX = 1.0f;
    if (sx >= 1.12f && sx <= 2.25f) {
        info.stretchX = sx;
        info.isStretched = true;
    } else {
        info.stretchX = 1.0f;
        info.isStretched = false;
    }
    return info;
}
} // namespace

void InvalidateDisplayStretchCache() {
    std::lock_guard<std::mutex> lock(g_stretchMtx);
    g_stretchCache.clear();
}

DisplayStretchInfo GetDisplayStretchInfo(HMONITOR mon, int overrideMode) {
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    int mode = (overrideMode >= 0) ? std::clamp(overrideMode, 0, 2)
                                   : std::clamp(AppGetIntSetting(L"stretchCompMode"), 0, 2);

    DisplayStretchInfo info;
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_stretchMtx);
        for (const auto& e : g_stretchCache) {
            if (e.mon == mon && (now - e.atMs) < 1500ULL) {
                info = e.raw;
                goto apply_mode;
            }
        }
    }
    info = ProbeMonitorStretch(mon);
    {
        std::lock_guard<std::mutex> lock(g_stretchMtx);
        bool updated = false;
        for (auto& e : g_stretchCache) {
            if (e.mon == mon) { e.raw = info; e.atMs = now; updated = true; break; }
        }
        if (!updated) g_stretchCache.push_back({mon, now, info});
    }

apply_mode:
    if (mode == 2 || mode == 0) {
        // Default (0=Auto adapt layout) & Off (2): never squish hitboxes with <1.0 compScaleX.
        info.compScaleX = 1.0f;
        if (mode == 2) {
            info.stretchX = 1.0f;
            info.isStretched = false;
        }
    } else if (mode == 1) {
        info.stretchX = (info.logicalAspect < 1.55f) ? (16.0f / 9.0f / std::max(1.0f, info.logicalAspect)) : 1.3333333f;
        info.compScaleX = std::clamp(1.0f / info.stretchX, 0.56f, 0.88f);
        info.isStretched = true;
    }
    return info;
}

bool ToggleStretched1440Display(HMONITOR mon, bool& outNowStretched, std::wstring& outStatus) {
    outNowStretched = false;
    outStatus.clear();
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    const wchar_t* dev = (mon && GetMonitorInfoW(mon, &mi) && mi.szDevice[0]) ? mi.szDevice : nullptr;

    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    if (!EnumDisplaySettingsExW(dev, ENUM_CURRENT_SETTINGS, &cur, 0)) {
        outStatus = L"Не удалось прочитать текущий режим дисплея";
        return false;
    }

    const bool is1440 = (cur.dmPelsWidth == 1440 && cur.dmPelsHeight == 1080);
    const std::wstring stPath = AppStatePath();
    DWORD targetW = 0, targetH = 0, targetHz = 0;

    if (!is1440) {
        // Save exact previous non-1440 resolution before switching so toggle-back NEVER jumps to DSR 4K.
        WritePrivateProfileStringW(L"Display", L"prevW", std::to_wstring(cur.dmPelsWidth).c_str(), stPath.c_str());
        WritePrivateProfileStringW(L"Display", L"prevH", std::to_wstring(cur.dmPelsHeight).c_str(), stPath.c_str());
        WritePrivateProfileStringW(L"Display", L"prevHz", std::to_wstring(cur.dmDisplayFrequency).c_str(), stPath.c_str());

        DWORD sameHz = 0;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        for (DWORD i = 0; EnumDisplaySettingsExW(dev, i, &dm, 0); ++i) {
            if (dm.dmPelsWidth == 1440 && dm.dmPelsHeight == 1080) {
                if (dm.dmDisplayFrequency == cur.dmDisplayFrequency) sameHz = dm.dmDisplayFrequency;
                if (dm.dmDisplayFrequency > targetHz) targetHz = dm.dmDisplayFrequency;
            }
        }
        if (sameHz > 0) targetHz = sameHz;
        else if (targetHz == 0) targetHz = cur.dmDisplayFrequency;
        targetW = 1440;
        targetH = 1080;
    } else {
        DWORD savedW = static_cast<DWORD>(GetPrivateProfileIntW(L"Display", L"prevW", 0, stPath.c_str()));
        DWORD savedH = static_cast<DWORD>(GetPrivateProfileIntW(L"Display", L"prevH", 0, stPath.c_str()));
        DWORD savedHz = static_cast<DWORD>(GetPrivateProfileIntW(L"Display", L"prevHz", 0, stPath.c_str()));

        // Verify saved mode exists cleanly; otherwise pick 1920x1080 (never blind DSR 3840x2160).
        bool savedValid = (savedW >= 1024 && savedH >= 720 && !(savedW == 1440 && savedH == 1080));
        DWORD matchedHz = 0;
        DWORD best1080Hz = 0;
        DWORD bestStdW = 0, bestStdH = 0, bestStdHz = 0;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        DWORD sameSavedHz = 0;
        for (DWORD i = 0; EnumDisplaySettingsExW(dev, i, &dm, 0); ++i) {
            if (savedValid && dm.dmPelsWidth == savedW && dm.dmPelsHeight == savedH) {
                if (dm.dmDisplayFrequency == savedHz) sameSavedHz = dm.dmDisplayFrequency;
                if (dm.dmDisplayFrequency > matchedHz) matchedHz = dm.dmDisplayFrequency;
            }
            if (dm.dmPelsWidth == 1920 && dm.dmPelsHeight == 1080) {
                if (dm.dmDisplayFrequency > best1080Hz) best1080Hz = dm.dmDisplayFrequency;
            }
            if (dm.dmPelsWidth <= 2560 && dm.dmPelsWidth * 9 == dm.dmPelsHeight * 16) {
                if (dm.dmPelsWidth > bestStdW || (dm.dmPelsWidth == bestStdW && dm.dmDisplayFrequency > bestStdHz)) {
                    bestStdW = dm.dmPelsWidth; bestStdH = dm.dmPelsHeight; bestStdHz = dm.dmDisplayFrequency;
                }
            }
        }
        if (sameSavedHz > 0) matchedHz = sameSavedHz;
        if (savedValid && matchedHz > 0) {
            targetW = savedW;
            targetH = savedH;
            targetHz = matchedHz;
        } else if (best1080Hz > 0) {
            targetW = 1920;
            targetH = 1080;
            targetHz = best1080Hz;
        } else if (bestStdW > 0) {
            targetW = bestStdW;
            targetH = bestStdH;
            targetHz = bestStdHz;
        } else {
            targetW = 1920;
            targetH = 1080;
            targetHz = cur.dmDisplayFrequency;
        }
    }

    DEVMODEW next = cur;
    next.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFIXEDOUTPUT | (targetHz > 0 ? DM_DISPLAYFREQUENCY : 0);
    next.dmPelsWidth = targetW;
    next.dmPelsHeight = targetH;
    if (targetHz > 0) next.dmDisplayFrequency = targetHz;
    next.dmDisplayFixedOutput = is1440 ? DMDFO_DEFAULT : DMDFO_STRETCH;

    LONG rc = ChangeDisplaySettingsExW(dev, &next, nullptr, CDS_UPDATEREGISTRY | CDS_GLOBAL, nullptr);
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        next.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | (targetHz > 0 ? DM_DISPLAYFREQUENCY : 0);
        rc = ChangeDisplaySettingsExW(dev, &next, nullptr, CDS_UPDATEREGISTRY | CDS_GLOBAL, nullptr);
    }
    if (rc == DISP_CHANGE_SUCCESSFUL) {
        InvalidateDisplayStretchCache();
        outNowStretched = !is1440;
        outStatus = !is1440
            ? (L"Включён растяг 1440×1080 @ " + std::to_wstring(targetHz) + L" Гц ✓")
            : (L"Возвращено " + std::to_wstring(targetW) + L"×" + std::to_wstring(targetH) +
               L" @ " + std::to_wstring(targetHz) + L" Гц ✓");
        return true;
    }
    outStatus = L"Драйвер дисплея отклонил смену режима (" + std::to_wstring(targetW) + L"×" + std::to_wstring(targetH) + L")";
    return false;
}
