#pragma once
#include <string>
#include <vector>

struct WeatherPlace {
    std::wstring city;
    std::wstring region;
    double lat = 55.7558;
    double lon = 37.6173;
};

struct WeatherHourPoint {
    std::wstring timeStr;
    int tempC = 0;
    int wmoCode = 0;
    bool isDay = true;
    int precipProb = 0;
};

struct WeatherDayPoint {
    int weekdayIdx = 0; // 0=Пн .. 6=Вс
    int wmoCode = 0;
    int hiC = 0;
    int loC = 0;
};

struct WeatherSnapshot {
    bool valid = false;
    bool fetching = false;
    std::wstring city;
    int tempC = 0;
    int feelsLikeC = 0;
    int hiC = 0;
    int loC = 0;
    bool hasHiLo = false;
    int humidityPct = 0;
    float windMs = 0.0f;
    int windDirDeg = -1;
    float windGustMs = 0.0f;
    int pressureMmHg = -1;
    float visibilityKm = -1.0f;
    int precipMaxPct = -1;
    int uvMax = -1;
    std::wstring sunriseStr;
    std::wstring sunsetStr;
    int wmoCode = 0;
    bool isDay = true;
    std::wstring conditionText;
    int precipProbNext3h = 0;
    std::wstring precipAlert; // Empty when no upcoming rain/snow alert
    bool precipIsSnow = false;
    std::vector<WeatherHourPoint> hours;
    std::vector<WeatherHourPoint> hours2h; // +2h, +4h, +6h, +8h, +10h, +12h
    std::vector<WeatherDayPoint> days;     // Next 3 days forecast
    std::wstring errorText;
};

void StartWeatherService();
void StopWeatherService();
void SetWeatherLocation(const std::wstring& city, double lat, double lon);
WeatherSnapshot GetWeatherSnapshot();
void RefreshWeatherNow();
std::vector<WeatherPlace> SearchWeatherCities(const std::wstring& query);
std::wstring DescribeWmoCode(int code);
