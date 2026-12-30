#include "weather_service.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace {

std::mutex g_wxMtx;
WeatherSnapshot g_wx;
std::wstring g_city = L"Москва";
double g_lat = 55.7558;
double g_lon = 37.6173;
std::atomic<bool> g_stop{false};
HANDLE g_thread = nullptr;
HANDLE g_wakeEv = nullptr;
bool g_forceRefresh = false;

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring UrlEncode(const std::wstring& s) {
    std::string u = WideToUtf8(s);
    std::wstring out;
    out.reserve(u.size() * 2);
    for (unsigned char c : u) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            wchar_t hex[8]{};
            _snwprintf_s(hex, _TRUNCATE, L"%%%02X", c);
            out += hex;
        }
    }
    return out;
}

bool HttpGetUtf8(const std::wstring& host, const std::wstring& pathAndQuery, std::string& outBody) {
    outBody.clear();
    HINTERNET hSess = WinHttpOpen(L"NexusFlow/1.4", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) return false;
    WinHttpSetTimeouts(hSess, 5000, 6000, 6000, 8000);
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return false; }
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", pathAndQuery.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    bool ok = false;
    if (hReq) {
        if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            if (status >= 200 && status < 300) {
                DWORD avail = 0;
                char buf[4096];
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                    DWORD toRead = std::min<DWORD>(avail, sizeof(buf));
                    DWORD got = 0;
                    if (WinHttpReadData(hReq, buf, toRead, &got) && got > 0) {
                        outBody.append(buf, buf + got);
                        if (outBody.size() > 512 * 1024) break;
                    } else break;
                }
                ok = !outBody.empty();
            }
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

static double JsonNumOr(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key, double defVal) {
    try {
        if (!obj.HasKey(key)) return defVal;
        auto v = obj.Lookup(key);
        if (v && v.ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) return v.GetNumber();
    } catch (...) {}
    return defVal;
}

static std::wstring JsonStrOr(const winrt::Windows::Data::Json::JsonObject& obj, const wchar_t* key, const wchar_t* defVal = L"") {
    try {
        if (!obj.HasKey(key)) return defVal ? defVal : L"";
        auto v = obj.Lookup(key);
        if (v && v.ValueType() == winrt::Windows::Data::Json::JsonValueType::String) return v.GetString().c_str();
    } catch (...) {}
    return defVal ? defVal : L"";
}

static double JsonArrNumOr(const winrt::Windows::Data::Json::JsonArray& arr, uint32_t idx, double defVal) {
    try {
        if (idx >= arr.Size()) return defVal;
        auto v = arr.GetAt(idx);
        if (v && v.ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) return v.GetNumber();
    } catch (...) {}
    return defVal;
}

static std::wstring JsonArrStrOr(const winrt::Windows::Data::Json::JsonArray& arr, uint32_t idx, const wchar_t* defVal = L"") {
    try {
        if (idx >= arr.Size()) return defVal ? defVal : L"";
        auto v = arr.GetAt(idx);
        if (v && v.ValueType() == winrt::Windows::Data::Json::JsonValueType::String) return v.GetString().c_str();
    } catch (...) {}
    return defVal ? defVal : L"";
}

static int WeekdayMon0FromIso(const wchar_t* isoDate) {
    int y = 0, m = 0, d = 0;
    if (!isoDate || swscanf_s(isoDate, L"%d-%d-%d", &y, &m, &d) != 3) return 0;
    // Tomohiko Sakamoto algorithm: 0=Sun..6=Sat -> convert to 0=Mon..6=Sun
    static constexpr int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int yy = y - (m < 3 ? 1 : 0);
    int sun0 = (yy + yy / 4 - yy / 100 + yy / 400 + t[std::clamp(m - 1, 0, 11)] + d) % 7;
    if (sun0 < 0) sun0 += 7;
    return (sun0 + 6) % 7;
}

static std::wstring ExtractHhMmFromIso(const winrt::Windows::Data::Json::IJsonValue& v) {
    try {
        if (v && v.ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
            std::wstring s = v.GetString().c_str();
            if (s.size() >= 16 && s[10] == L'T') return s.substr(11, 5);
        }
    } catch (...) {}
    return {};
}

bool FetchOpenMeteo(double lat, double lon, const std::wstring& cityName, WeatherSnapshot& out) {
    wchar_t path[640]{};
    _snwprintf_s(
        path, _TRUNCATE,
        L"/v1/forecast?latitude=%.4f&longitude=%.4f"
        L"&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,wind_direction_10m,wind_gusts_10m,pressure_msl,visibility,is_day"
        L"&hourly=temperature_2m,precipitation_probability,weather_code,is_day"
        L"&daily=weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset,precipitation_probability_max,uv_index_max&wind_speed_unit=ms&timezone=auto&forecast_days=4",
        lat, lon);
    std::string body;
    if (!HttpGetUtf8(L"api.open-meteo.com", path, body)) return false;

    try {
        auto root = winrt::Windows::Data::Json::JsonObject::Parse(Utf8ToWide(body));
        auto cur = root.GetNamedObject(L"current");
        out.tempC = static_cast<int>(std::lround(JsonNumOr(cur, L"temperature_2m", 0.0)));
        out.feelsLikeC = static_cast<int>(std::lround(JsonNumOr(cur, L"apparent_temperature", out.tempC)));
        out.humidityPct = static_cast<int>(std::lround(JsonNumOr(cur, L"relative_humidity_2m", 0.0)));
        out.windMs = static_cast<float>(JsonNumOr(cur, L"wind_speed_10m", 0.0));
        double wdir = JsonNumOr(cur, L"wind_direction_10m", -1.0);
        out.windDirDeg = (wdir >= 0.0) ? static_cast<int>(std::lround(wdir)) : -1;
        out.windGustMs = static_cast<float>(JsonNumOr(cur, L"wind_gusts_10m", 0.0));
        double pmsl = JsonNumOr(cur, L"pressure_msl", -1.0);
        out.pressureMmHg = (pmsl > 0.0) ? static_cast<int>(std::lround(pmsl * 0.750062)) : -1;
        double visM = JsonNumOr(cur, L"visibility", -1.0);
        out.visibilityKm = (visM > 0.0) ? static_cast<float>(visM / 1000.0) : -1.0f;
        out.wmoCode = static_cast<int>(std::lround(JsonNumOr(cur, L"weather_code", 0.0)));
        out.isDay = JsonNumOr(cur, L"is_day", 1.0) >= 0.5;
        out.conditionText = DescribeWmoCode(out.wmoCode);
        out.city = cityName;
        out.valid = true;
        out.fetching = false;
        out.errorText.clear();

        out.hasHiLo = false;
        out.days.clear();
        if (root.HasKey(L"daily")) {
            auto dl = root.GetNamedObject(L"daily");
            if (dl.HasKey(L"temperature_2m_max") && dl.HasKey(L"temperature_2m_min")) {
                auto mx = dl.GetNamedArray(L"temperature_2m_max");
                auto mn = dl.GetNamedArray(L"temperature_2m_min");
                if (mx.Size() > 0 && mn.Size() > 0) {
                    out.hiC = static_cast<int>(std::lround(JsonArrNumOr(mx, 0, out.tempC)));
                    out.loC = static_cast<int>(std::lround(JsonArrNumOr(mn, 0, out.tempC)));
                    out.hasHiLo = true;
                }
                if (dl.HasKey(L"time") && dl.HasKey(L"weather_code")) {
                    auto tm = dl.GetNamedArray(L"time");
                    auto wc = dl.GetNamedArray(L"weather_code");
                    uint32_t limD = std::min<uint32_t>({4, tm.Size(), wc.Size(), mx.Size(), mn.Size()});
                    for (uint32_t d = 1; d < limD; ++d) {
                        WeatherDayPoint dp;
                        dp.weekdayIdx = WeekdayMon0FromIso(JsonArrStrOr(tm, d).c_str());
                        dp.wmoCode = static_cast<int>(std::lround(JsonArrNumOr(wc, d, 0.0)));
                        dp.hiC = static_cast<int>(std::lround(JsonArrNumOr(mx, d, out.hiC)));
                        dp.loC = static_cast<int>(std::lround(JsonArrNumOr(mn, d, out.loC)));
                        out.days.push_back(dp);
                    }
                }
            }
            if (dl.HasKey(L"sunrise")) {
                auto arr = dl.GetNamedArray(L"sunrise");
                if (arr.Size() > 0) out.sunriseStr = ExtractHhMmFromIso(arr.GetAt(0));
            }
            if (dl.HasKey(L"sunset")) {
                auto arr = dl.GetNamedArray(L"sunset");
                if (arr.Size() > 0) out.sunsetStr = ExtractHhMmFromIso(arr.GetAt(0));
            }
            if (dl.HasKey(L"precipitation_probability_max")) {
                auto arr = dl.GetNamedArray(L"precipitation_probability_max");
                if (arr.Size() > 0 && arr.GetAt(0).ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) {
                    out.precipMaxPct = static_cast<int>(std::lround(arr.GetNumberAt(0)));
                }
            }
            if (dl.HasKey(L"uv_index_max")) {
                auto arr = dl.GetNamedArray(L"uv_index_max");
                if (arr.Size() > 0 && arr.GetAt(0).ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) {
                    out.uvMax = static_cast<int>(std::lround(arr.GetNumberAt(0)));
                }
            }
        }

        // Check upcoming 3-hour precipitation alert + populate next 6 hours strip (+1h and +2h..+12h)
        out.precipProbNext3h = 0;
        out.precipAlert.clear();
        out.precipIsSnow = false;
        out.hours.clear();
        out.hours2h.clear();
        if (root.HasKey(L"hourly")) {
            auto hr = root.GetNamedObject(L"hourly");
            if (hr.HasKey(L"precipitation_probability") && hr.HasKey(L"weather_code")) {
                auto probs = hr.GetNamedArray(L"precipitation_probability");
                auto codes = hr.GetNamedArray(L"weather_code");
                bool hasTemps = hr.HasKey(L"temperature_2m");
                bool hasIsDay = hr.HasKey(L"is_day");
                uint32_t curH = 0;
                bool gotCityHour = false;
                std::wstring curTime = JsonStrOr(cur, L"time");
                int isoY = 0, isoMo = 0, isoD = 0, isoH = 0, isoMin = 0;
                if (swscanf_s(curTime.c_str(), L"%d-%d-%dT%d:%d", &isoY, &isoMo, &isoD, &isoH, &isoMin) >= 4 &&
                    isoH >= 0 && isoH < 24) {
                    curH = static_cast<uint32_t>(isoH);
                    gotCityHour = true;
                }
                if (!gotCityHour) {
                    SYSTEMTIME st{};
                    GetLocalTime(&st);
                    curH = static_cast<uint32_t>(st.wHour);
                }
                uint32_t lim = std::min(probs.Size(), codes.Size());
                for (uint32_t h = curH; h < std::min<uint32_t>(curH + 3, lim); ++h) {
                    int p = static_cast<int>(std::lround(JsonArrNumOr(probs, h, 0.0)));
                    int c = static_cast<int>(std::lround(JsonArrNumOr(codes, h, 0.0)));
                    out.precipProbNext3h = std::max(out.precipProbNext3h, p);
                    if (p >= 55 && c >= 51 && out.precipAlert.empty()) {
                        out.precipIsSnow = (c == 71 || c == 73 || c == 75 || c == 77 || c == 85 || c == 86);
                        wchar_t abuf[96]{};
                        _snwprintf_s(abuf, _TRUNCATE, L"%s в %02u:00 (%d%%)",
                                     out.precipIsSnow ? L"Ожидается снег" : L"Возможен дождь", h % 24U, p);
                        out.precipAlert = abuf;
                    }
                }
                for (uint32_t step = 1; step <= 6; ++step) {
                    uint32_t idx = curH + step;
                    if (idx >= lim) break;
                    WeatherHourPoint hp;
                    wchar_t tb[16]{};
                    _snwprintf_s(tb, _TRUNCATE, L"%02u:00", idx % 24U);
                    hp.timeStr = tb;
                    hp.precipProb = static_cast<int>(std::lround(JsonArrNumOr(probs, idx, 0.0)));
                    hp.wmoCode = static_cast<int>(std::lround(JsonArrNumOr(codes, idx, 0.0)));
                    hp.tempC = hasTemps
                        ? static_cast<int>(std::lround(JsonArrNumOr(hr.GetNamedArray(L"temperature_2m"), idx, out.tempC)))
                        : out.tempC;
                    hp.isDay = hasIsDay
                        ? (JsonArrNumOr(hr.GetNamedArray(L"is_day"), idx, out.isDay ? 1.0 : 0.0) >= 0.5)
                        : out.isDay;
                    out.hours.push_back(std::move(hp));
                }
                for (uint32_t k = 0; k < 6; ++k) {
                    uint32_t idx = curH + 2U + 2U * k;
                    if (idx >= lim) break;
                    WeatherHourPoint hp;
                    wchar_t tb[16]{};
                    _snwprintf_s(tb, _TRUNCATE, L"%02u:00", idx % 24U);
                    hp.timeStr = tb;
                    hp.precipProb = static_cast<int>(std::lround(JsonArrNumOr(probs, idx, 0.0)));
                    hp.wmoCode = static_cast<int>(std::lround(JsonArrNumOr(codes, idx, 0.0)));
                    hp.tempC = hasTemps
                        ? static_cast<int>(std::lround(JsonArrNumOr(hr.GetNamedArray(L"temperature_2m"), idx, out.tempC)))
                        : out.tempC;
                    hp.isDay = hasIsDay
                        ? (JsonArrNumOr(hr.GetNamedArray(L"is_day"), idx, out.isDay ? 1.0 : 0.0) >= 0.5)
                        : out.isDay;
                    out.hours2h.push_back(std::move(hp));
                }
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

DWORD WINAPI WeatherThreadProc(LPVOID) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    ULONGLONG lastFetchMs = 0;
    while (!g_stop.load()) {
        bool want = false;
        std::wstring city;
        double lat = 55.7558, lon = 37.6173;
        {
            std::lock_guard<std::mutex> lock(g_wxMtx);
            want = g_forceRefresh || (lastFetchMs == 0) || ((GetTickCount64() - lastFetchMs) >= 15 * 60 * 1000);
            if (want) {
                g_forceRefresh = false;
                g_wx.fetching = true;
                city = g_city;
                lat = g_lat;
                lon = g_lon;
            }
        }
        if (want) {
            WeatherSnapshot next;
            if (FetchOpenMeteo(lat, lon, city, next)) {
                std::lock_guard<std::mutex> lock(g_wxMtx);
                g_wx = next;
                lastFetchMs = GetTickCount64();
            } else {
                std::lock_guard<std::mutex> lock(g_wxMtx);
                g_wx.fetching = false;
                g_wx.city = city;
                if (!g_wx.valid) g_wx.errorText = L"Нет связи с Open-Meteo";
                lastFetchMs = GetTickCount64() - (14 * 60 * 1000); // Retry in 60s
            }
        }
        if (g_wakeEv) WaitForSingleObject(g_wakeEv, 15000);
        else Sleep(15000);
    }
    winrt::uninit_apartment();
    return 0;
}

} // namespace

std::wstring DescribeWmoCode(int code) {
    switch (code) {
    case 0: return L"Ясно";
    case 1: return L"Почти ясно";
    case 2: return L"Облачно с проясн.";
    case 3: return L"Пасмурно";
    case 45: case 48: return L"Туман";
    case 51: case 53: case 55: return L"Морось";
    case 56: case 57: return L"Ледяная морось";
    case 61: return L"Небольшой дождь";
    case 63: return L"Дождь";
    case 65: return L"Сильный дождь";
    case 66: case 67: return L"Ледяной дождь";
    case 71: return L"Небольшой снег";
    case 73: return L"Снег";
    case 75: return L"Сильный снег";
    case 77: return L"Снежная крупа";
    case 80: case 81: case 82: return L"Ливень";
    case 85: case 86: return L"Снегопад";
    case 95: case 96: case 99: return L"Гроза";
    default: return L"Погода";
    }
}

void StartWeatherService() {
    if (g_thread) return;
    g_stop = false;
    g_wakeEv = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    g_thread = CreateThread(nullptr, 0, WeatherThreadProc, nullptr, 0, nullptr);
}

void StopWeatherService() {
    g_stop = true;
    if (g_wakeEv) SetEvent(g_wakeEv);
    if (g_thread) {
        WaitForSingleObject(g_thread, 2500);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_wakeEv) { CloseHandle(g_wakeEv); g_wakeEv = nullptr; }
}

void SetWeatherLocation(const std::wstring& city, double lat, double lon) {
    {
        std::lock_guard<std::mutex> lock(g_wxMtx);
        g_city = city.empty() ? L"Москва" : city;
        g_lat = lat;
        g_lon = lon;
        g_forceRefresh = true;
    }
    if (g_wakeEv) SetEvent(g_wakeEv);
}

WeatherSnapshot GetWeatherSnapshot() {
    std::lock_guard<std::mutex> lock(g_wxMtx);
    return g_wx;
}

void RefreshWeatherNow() {
    {
        std::lock_guard<std::mutex> lock(g_wxMtx);
        g_forceRefresh = true;
    }
    if (g_wakeEv) SetEvent(g_wakeEv);
}

std::vector<WeatherPlace> SearchWeatherCities(const std::wstring& query) {
    std::vector<WeatherPlace> out;
    if (query.size() < 2) return out;
    std::wstring path = L"/v1/search?name=" + UrlEncode(query) + L"&count=6&language=ru";
    std::string body;
    if (!HttpGetUtf8(L"geocoding-api.open-meteo.com", path, body)) return out;
    try {
        auto root = winrt::Windows::Data::Json::JsonObject::Parse(Utf8ToWide(body));
        if (!root.HasKey(L"results")) return out;
        auto arr = root.GetNamedArray(L"results");
        for (uint32_t i = 0; i < arr.Size(); ++i) {
            auto obj = arr.GetObjectAt(i);
            WeatherPlace wp;
            wp.city = JsonStrOr(obj, L"name");
            wp.lat = JsonNumOr(obj, L"latitude", 0.0);
            wp.lon = JsonNumOr(obj, L"longitude", 0.0);
            std::wstring reg;
            auto appendReg = [&](const wchar_t* k) {
                std::wstring v = JsonStrOr(obj, k);
                if (!v.empty()) {
                    if (!reg.empty()) reg += L", ";
                    reg += v;
                }
            };
            appendReg(L"admin1");
            appendReg(L"country");
            wp.region = reg;
            if (!wp.city.empty()) out.push_back(std::move(wp));
        }
    } catch (...) {}
    return out;
}
