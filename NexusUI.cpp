#include "NexusUI.h"
#include <d2d1.h>
#include <dwrite.h>
#include <windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <vector>

namespace {

bool IsWin11NativeRoundCorners() {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    bool is11 = false;
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        using PFN_RtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
        if (auto pRtl = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"))) {
            OSVERSIONINFOW vi{sizeof(vi)};
            if (pRtl(&vi) == 0) {
                is11 = (vi.dwMajorVersion > 10) || (vi.dwMajorVersion == 10 && vi.dwBuildNumber >= 22000);
            }
        }
    }
    cached = is11 ? 1 : 0;
    return is11;
}

constexpr float kCanvasW = 980.0f;
constexpr float kCanvasH = 820.0f;
constexpr float kCornerR = 26.0f;

constexpr float kContentLeft = 36.0f;
constexpr float kContentRight = 944.0f;
constexpr float kContentW = kContentRight - kContentLeft;

constexpr float kHeaderH = 104.0f;
constexpr float kHeaderPillY = 36.0f;
constexpr float kHeaderPillHeight = 32.0f;
constexpr float kHeaderCloseX = 908.0f;
constexpr float kHeaderCloseY = 35.0f;
constexpr float kHeaderCloseSize = 36.0f;

constexpr float kTabY = 118.0f;
constexpr int   kTabCount = 6;
constexpr float kTabWidth = 144.0f;
constexpr float kTabStep = 152.8f;
constexpr float kTabHeight = 36.0f;

constexpr float kViewTop = 166.0f;
constexpr float kViewBottom = 724.0f;

// Appearance layout
constexpr float kStyleCardHeight = 60.0f;
constexpr float kStyleValueWidth = 274.0f;
constexpr float kStyleValueHeight = 36.0f;

constexpr float kStyleDropWidth = 620.0f;
constexpr float kStyleDropX = kContentRight - kStyleDropWidth;
constexpr float kStyleDropPad = 8.0f;
constexpr int kStyleDropRows = 9;
constexpr int kStyleDropCols = 2;
constexpr float kStyleDropItemH = 30.0f;
constexpr float kStyleDropGap = 8.0f;
constexpr float kStyleDropRowGap = 3.0f;

// 7 theme tiles across 908 px: row 0 = 4 tiles centered, row 1 = 3 tiles centered
constexpr int kThemeTileCount = 7;
constexpr float kThemeTileWidth = 172.0f;
constexpr float kThemeTileHeight = 76.0f;
constexpr float kThemeTilePreviewHeight = 54.0f;
constexpr float kThemeTileGapX = 12.0f;
constexpr float kThemeTileGapY = 8.0f;
constexpr int kAppearanceThemeIds[kThemeTileCount] = {1, 10, 2, 5, 6, 4, 7};

// Subpage & Cursors tab layout
constexpr float kSubBackX = 36.0f;
constexpr float kSubBackY = 122.0f;
constexpr float kSubBackW = 154.0f;
constexpr float kSubBackH = 38.0f;
constexpr float kCursorsDropY = 172.0f;
constexpr float kCursorsDropH = 98.0f;
constexpr float kCursorsActionsY = 282.0f;
constexpr float kCursorsActionsH = 38.0f;
constexpr float kCursorsListTop = 332.0f;
constexpr float kCursorsListBottom = 724.0f;
constexpr float kCursorsListItemH = 64.0f;
constexpr float kCursorsListStep = 74.0f;

constexpr float kFooterTop = 734.0f;
constexpr float kFooterButtonY = 755.0f;
constexpr float kFooterButtonWidth = 150.0f;
constexpr float kFooterButtonHeight = 42.0f;
constexpr float kFooterButtonX[4] = {172.0f, 334.0f, 496.0f, 658.0f};

D2D1_RECT_F Rect(float x, float y, float width, float height) {
    return D2D1::RectF(x, y, x + width, y + height);
}

bool HitTest(const D2D1_RECT_F& rect, float x, float y) {
    return x >= rect.left && x <= rect.right && y >= rect.top && y <= rect.bottom;
}

float SmoothStep01(float t) {
    const float c = std::clamp(t, 0.0f, 1.0f);
    return c * c * (3.0f - 2.0f * c);
}

struct AnimationStyleDef {
    const wchar_t* key;
    const wchar_t* name;
};

constexpr AnimationStyleDef kAnimationStyles[] = {
    {L"flip3d",     L"Flip 3D"},
    {L"cube",       L"Куб (Cube)"},
    {L"coverflow",  L"Cover Flow"},
    {L"carousel",   L"Карусель (Carousel)"},
    {L"grid",       L"Сетка (Grid)"},
    {L"helix",      L"Спираль (Helix)"},
    {L"fan",        L"Веер (Fan)"},
    {L"tunnel",     L"Туннель (Tunnel)"},
    {L"panorama",   L"Панорама (Panorama)"},
    {L"rolodex",    L"Ролодекс (Rolodex)"},
    {L"shuffle",    L"Перемешивание (Shuffle)"},
    {L"domino",     L"Домино (Domino)"},
    {L"windows11",  L"Windows 11"},
    {L"thumbnails", L"Миниатюры с названиями"},
    {L"icons",      L"Иконки и названия"},
    {L"list",       L"Вертикальный список"},
    {L"classic",    L"Классический (Windows XP)"},
    {L"radial",     L"Радиальное колесо"},
};
constexpr int kAnimationStyleCount =
    static_cast<int>(sizeof(kAnimationStyles) / sizeof(kAnimationStyles[0]));

struct BgChoiceDef {
    const wchar_t* key;
    const wchar_t* label;
};
constexpr BgChoiceDef kBgChoices[] = {
    {L"blur",        L"Размытие"},
    {L"dim",         L"Затемнение"},
    {L"transparent", L"Прозрачный"},
    {L"wallpaper",   L"Обои"},
    {L"mica",        L"Mica"},
    {L"none",        L"Без фона"},
};
constexpr int kBgChoiceCount = static_cast<int>(sizeof(kBgChoices) / sizeof(kBgChoices[0]));

constexpr BgChoiceDef kTaskbarStyles[] = {
    {L"default", L"Стандартная"},
    {L"clear",   L"Прозрачная"},
    {L"blur",    L"Размытие (Blur)"},
    {L"acrylic", L"Акрил (Acrylic)"},
    {L"opaque",  L"Тонированная"},
    {L"newyear", L"Новогодняя"},
    {L"nothing", L"Nothing (OS)"},
    {L"theme",   L"В цвет темы"},
};
constexpr int kTaskbarStyleCount = static_cast<int>(sizeof(kTaskbarStyles) / sizeof(kTaskbarStyles[0]));

std::wstring TaskbarLabelForKey(const std::wstring& key) {
    for (const auto& s : kTaskbarStyles) {
        if (_wcsicmp(s.key, key.c_str()) == 0) return s.label;
    }
    return kTaskbarStyles[0].label;
}

struct SoundPresetDef {
    const wchar_t* spec;
    const wchar_t* label;
};
constexpr SoundPresetDef kSoundPresets[] = {
    {L"builtin:1", L"Звук 1 (Гонг)"},
    {L"builtin:2", L"Звук 2 (Мягкий)"},
    {L"builtin:3", L"Звук 3 (Дзынь)"},
    {L"builtin:4", L"Звук 4 (Акцент)"},
    {L"builtin:5", L"АЙДА"},
};
constexpr int kSoundPresetCount = static_cast<int>(sizeof(kSoundPresets) / sizeof(kSoundPresets[0]));

struct ColorPresetDef {
    const wchar_t* rgb;
    const wchar_t* name;
};
constexpr ColorPresetDef kColorPresets[] = {
    {L"0 120 215",   L"Синий (Windows)"},
    {L"0 153 188",   L"Бирюзовый"},
    {L"0 120 70",    L"Зелёный"},
    {L"135 100 184", L"Фиолетовый"},
    {L"225 105 0",   L"Оранжевый"},
    {L"232 17 35",   L"Красный"},
    {L"255 105 180", L"Розовый"},
    {L"72 72 72",    L"Графит"},
};
constexpr int kColorPresetCount = static_cast<int>(sizeof(kColorPresets) / sizeof(kColorPresets[0]));

D2D1_COLOR_F ParseRgbColor(const std::wstring& s) {
    int r = 0, g = 120, b = 215;
    if (swscanf_s(s.c_str(), L"%d %d %d", &r, &g, &b) == 3) {
        r = std::clamp(r, 0, 255);
        g = std::clamp(g, 0, 255);
        b = std::clamp(b, 0, 255);
    }
    return NexusTheme::C255(r, g, b);
}

std::wstring BgLabelForKey(const std::wstring& key) {
    for (const auto& c : kBgChoices) {
        if (_wcsicmp(c.key, key.c_str()) == 0) return c.label;
    }
    return kBgChoices[0].label;
}

std::wstring SoundLabelForSpec(const std::wstring& spec) {
    for (const auto& s : kSoundPresets) {
        if (_wcsicmp(s.spec, spec.c_str()) == 0) return s.label;
    }
    if (!spec.empty()) {
        size_t slash = spec.find_last_of(L"\\/");
        return (slash == std::wstring::npos) ? spec : spec.substr(slash + 1);
    }
    return kSoundPresets[1].label;
}

constexpr ColorPresetDef kAltTabAccentPresets[] = {
    {L"theme",       L"По теме (авто)"},
    {L"232 17 35",   L"Красный"},
    {L"0 120 215",   L"Синий (Windows)"},
    {L"0 214 240",   L"Бирюзовый"},
    {L"135 100 184", L"Фиолетовый"},
    {L"52 211 153",  L"Изумруд"},
    {L"250 198 72",  L"Золотой"},
};
constexpr int kAltTabAccentPresetCount = static_cast<int>(sizeof(kAltTabAccentPresets) / sizeof(kAltTabAccentPresets[0]));

std::wstring AltTabAccentLabel(const std::wstring& val) {
    for (const auto& p : kAltTabAccentPresets) {
        if (_wcsicmp(p.rgb, val.c_str()) == 0) return p.name;
    }
    return kAltTabAccentPresets[0].name;
}

inline const wchar_t* WidgetAccentLabel(int accentId) {
    static const wchar_t* kLabels[8] = {
        L"Авто (тема)",
        L"Лёд (Голубой)",
        L"Nothing Красный",
        L"Золотой",
        L"Изумруд",
        L"Неон Розовый",
        L"Фиолетовый",
        L"Белый"
    };
    return kLabels[std::clamp(accentId, 0, 7)];
}

constexpr const wchar_t* kQuickGateCities[8] = {
    L"Москва", L"Санкт-Петербург", L"Алматы", L"Астана",
    L"Киев", L"Минск", L"Новосибирск", L"Екатеринбург"
};

D2D1_RECT_F HeaderAboutRect()    { return Rect(486.0f, kHeaderPillY, 120.0f, kHeaderPillHeight); }
D2D1_RECT_F HeaderDevsRect()     { return Rect(614.0f, kHeaderPillY, 86.0f,  kHeaderPillHeight); }
D2D1_RECT_F HeaderMemoryRect()   { return Rect(708.0f, kHeaderPillY, 80.0f,  kHeaderPillHeight); }
D2D1_RECT_F HeaderExitRect()     { return Rect(796.0f, kHeaderPillY, 100.0f, kHeaderPillHeight); }
D2D1_RECT_F HeaderCloseRect()    { return Rect(kHeaderCloseX, kHeaderCloseY, kHeaderCloseSize, kHeaderCloseSize); }

D2D1_RECT_F IslandPreviewCardRect(float scroll) {
    return Rect(kContentLeft, kViewTop + 4.0f - scroll, kContentW, 142.0f);
}
D2D1_RECT_F IslandPreviewHideBtnRect(const D2D1_RECT_F& card) {
    return Rect(card.right - 260.0f, card.top + 102.0f, 124.0f, 30.0f);
}
D2D1_RECT_F IslandPreviewLineBtnRect(const D2D1_RECT_F& card) {
    return Rect(card.right - 130.0f, card.top + 102.0f, 116.0f, 30.0f);
}
D2D1_RECT_F IslandPreviewStatsBtnRect(const D2D1_RECT_F& card) {
    return Rect(card.left + 26.0f, card.bottom - 42.0f, 186.0f, 26.0f);
}
D2D1_RECT_F IslandCityBarRect(float scroll) {
    return Rect(kContentLeft, kViewTop + 156.0f - scroll, kContentW, 74.0f);
}
D2D1_RECT_F IslandCityInputRect(const D2D1_RECT_F& bar) {
    return D2D1::RectF(bar.left + 20.0f, bar.top + 28.0f, bar.right - 166.0f, bar.bottom - 10.0f);
}
D2D1_RECT_F IslandCitySearchBtnRect(const D2D1_RECT_F& bar) {
    return Rect(bar.right - 154.0f, bar.top + 28.0f, 134.0f, 36.0f);
}

D2D1_RECT_F CityGateModalRect()        { return Rect(140.0f, 178.0f, 700.0f, 464.0f); }
D2D1_RECT_F CityGateInputRect()        { return Rect(176.0f, 304.0f, 628.0f, 44.0f); }
D2D1_RECT_F CityGateQuickCityRect(int i) {
    const int col = i % 4, row = i / 4;
    return Rect(176.0f + col * 159.0f, 376.0f + row * 44.0f, 150.0f, 36.0f);
}
D2D1_RECT_F CityGateConfirmRect()      { return Rect(330.0f, 566.0f, 320.0f, 44.0f); }
D2D1_RECT_F TabRect(int index)   { return Rect(kContentLeft + index * kTabStep, kTabY, kTabWidth, kTabHeight); }
D2D1_RECT_F FooterButtonRect(int index) {
    return Rect(kFooterButtonX[index], kFooterButtonY, kFooterButtonWidth, kFooterButtonHeight);
}

// Subpage back & footer buttons
D2D1_RECT_F SubBackRect() { return Rect(kSubBackX, kSubBackY, kSubBackW, kSubBackH); }
D2D1_RECT_F MemoryClearBtnRect() { return Rect(36.0f, kFooterButtonY, 210.0f, kFooterButtonHeight); }
D2D1_RECT_F SubFooterBackRect()  { return Rect(kContentRight - 170.0f, kFooterButtonY, 170.0f, kFooterButtonHeight); }

// Cursors tab rects
D2D1_RECT_F CursorsDropZoneRect() { return Rect(kContentLeft, kCursorsDropY, kContentW, kCursorsDropH); }
D2D1_RECT_F CursorsPackCardRect(int i, float scroll) {
    return Rect(kContentLeft, kCursorsListTop + 4.0f + i * kCursorsListStep - scroll, kContentW, kCursorsListItemH);
}
D2D1_RECT_F CursorsPackApplyRect(const D2D1_RECT_F& card) {
    return Rect(card.right - 20.0f - 44.0f - 134.0f, card.top + 14.0f, 134.0f, 36.0f);
}
D2D1_RECT_F CursorsPackDeleteRect(const D2D1_RECT_F& card) {
    return Rect(card.right - 20.0f - 36.0f, card.top + 14.0f, 36.0f, 36.0f);
}
D2D1_RECT_F CursorsAddFolderRect()  { return Rect(36.0f, kCursorsActionsY, 196.0f, kCursorsActionsH); }
D2D1_RECT_F CursorsAddArchiveRect() { return Rect(244.0f, kCursorsActionsY, 196.0f, kCursorsActionsH); }
D2D1_RECT_F CursorsResetWinRect()   { return Rect(kContentRight - 224.0f, kCursorsActionsY, 224.0f, kCursorsActionsH); }

// Selection Color subpage rects
D2D1_RECT_F SelectionTileRect(int i) {
    const int col = i % 4;
    const int row = i / 4;
    const float gap = 14.0f;
    const float tileW = (kContentW - gap * 3.0f) / 4.0f;
    const float tileH = 82.0f;
    return Rect(kContentLeft + col * (tileW + gap), 186.0f + row * (tileH + gap), tileW, tileH);
}
D2D1_RECT_F SelectionActionRowRect(int i) {
    return Rect(kContentLeft, 382.0f + i * 72.0f, kContentW, 60.0f);
}
D2D1_RECT_F SelectionTabBtn(int i) {
    if (i == 0) return Rect(36.0f, 464.0f, 210.0f, 42.0f);
    if (i == 1) return Rect(258.0f, 464.0f, 176.0f, 42.0f);
    return Rect(kContentRight - 210.0f, 464.0f, 210.0f, 42.0f);
}

// Appearance scrolled top items (Tab 0)
D2D1_RECT_F StyleCardRect(float scroll) {
    return Rect(kContentLeft, kViewTop + 4.0f - scroll, kContentW, kStyleCardHeight);
}
D2D1_RECT_F StyleValueRect(float scroll) {
    const D2D1_RECT_F sc = StyleCardRect(scroll);
    return Rect(kContentRight - 20.0f - kStyleValueWidth,
                sc.top + (kStyleCardHeight - kStyleValueHeight) * 0.5f,
                kStyleValueWidth, kStyleValueHeight);
}
D2D1_RECT_F StyleDropdownRect(float scroll) {
    const D2D1_RECT_F sc = StyleCardRect(scroll);
    const float height = kStyleDropPad * 2.0f + kStyleDropRows * kStyleDropItemH + (kStyleDropRows - 1) * kStyleDropRowGap;
    return Rect(kStyleDropX, sc.bottom + 6.0f, kStyleDropWidth, height);
}
D2D1_RECT_F StyleDropdownItemRect(int index, float scroll) {
    const D2D1_RECT_F panel = StyleDropdownRect(scroll);
    const float itemW = (kStyleDropWidth - kStyleDropPad * 2.0f - kStyleDropGap * (kStyleDropCols - 1)) / kStyleDropCols;
    const int row = index / kStyleDropCols;
    const int col = index % kStyleDropCols;
    return Rect(panel.left + kStyleDropPad + col * (itemW + kStyleDropGap),
                panel.top + kStyleDropPad + row * (kStyleDropItemH + kStyleDropRowGap),
                itemW, kStyleDropItemH);
}
D2D1_RECT_F ThemeTileRect(int index, float scroll) {
    const int row = (index < 4) ? 0 : 1;
    const int col = (row == 0) ? index : (index - 4);
    const int rowCount = (row == 0) ? 4 : 3;
    const float y0 = StyleCardRect(scroll).bottom + 12.0f;
    const float rowW = rowCount * kThemeTileWidth + (rowCount - 1) * kThemeTileGapX;
    const float rowOffset = (kContentW - rowW) * 0.5f;
    return Rect(kContentLeft + rowOffset + col * (kThemeTileWidth + kThemeTileGapX),
                y0 + row * (kThemeTileHeight + kThemeTileGapY),
                kThemeTileWidth, kThemeTileHeight);
}
D2D1_RECT_F ThemeTilePreviewRect(int index, float scroll) {
    const D2D1_RECT_F t = ThemeTileRect(index, scroll);
    return Rect(t.left, t.top, kThemeTileWidth, kThemeTilePreviewHeight);
}

D2D1_RECT_F RowPillRect(const D2D1_RECT_F& row, float width = 186.0f) {
    const float h = 32.0f;
    const float y = row.top + (row.bottom - row.top - h) * 0.5f;
    return Rect(row.right - 20.0f - width, y, width, h);
}
D2D1_RECT_F SoundBrowseRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 20.0f - 122.0f, row.top + 9.0f, 122.0f, 34.0f);
}
D2D1_RECT_F SoundPlayRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 20.0f - 122.0f - 8.0f - 44.0f, row.top + 9.0f, 44.0f, 34.0f);
}
D2D1_RECT_F SoundCycleRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 20.0f - 122.0f - 8.0f - 44.0f - 8.0f - 196.0f, row.top + 9.0f, 196.0f, 34.0f);
}
D2D1_RECT_F SoundVolTrackRect(const D2D1_RECT_F& row) {
    return D2D1::RectF(row.right - 348.0f, row.top + 13.0f, row.right - 84.0f, row.bottom - 13.0f);
}
D2D1_RECT_F SoundVolHitRect(const D2D1_RECT_F& row) {
    return D2D1::RectF(row.right - 360.0f, row.top + 2.0f, row.right - 14.0f, row.bottom - 2.0f);
}
D2D1_RECT_F SoundVolValueRect(const D2D1_RECT_F& row) {
    return D2D1::RectF(row.right - 74.0f, row.top + 10.0f, row.right - 20.0f, row.bottom - 10.0f);
}
int RangeValueFromSliderX(float px, const D2D1_RECT_F& track, int minVal, int maxVal) {
    const float w = std::max(1.0f, track.right - track.left);
    const float ratio = std::clamp((px - track.left) / w, 0.0f, 1.0f);
    return minVal + static_cast<int>(std::lround(ratio * static_cast<float>(maxVal - minVal)));
}
int VolumeFromSliderX(float px, const D2D1_RECT_F& track) {
    return RangeValueFromSliderX(px, track, 0, 100);
}
D2D1_RECT_F InputBoxInnerRect(const D2D1_RECT_F& card) {
    return D2D1::RectF(card.left + 20.0f, card.top + 31.0f, card.right - 20.0f, card.top + 69.0f);
}
D2D1_RECT_F InputClearRect(const D2D1_RECT_F& inputRect) {
    return D2D1::RectF(inputRect.right - 34.0f, inputRect.top + 5.0f, inputRect.right - 6.0f, inputRect.bottom - 5.0f);
}
D2D1_RECT_F FestivePlowCallBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 332.0f, row.top + 10.0f, 114.0f, 32.0f);
}
D2D1_RECT_F TaskbarOsdThemeBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 264.0f, row.top + 10.0f, 136.0f, 32.0f);
}
D2D1_RECT_F FolderAddFileBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 226.0f, row.top + 10.0f, 98.0f, 32.0f);
}
D2D1_RECT_F FolderOrganizeBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 284.0f, row.top + 10.0f, 134.0f, 32.0f);
}
D2D1_RECT_F FolderRestoreBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 140.0f, row.top + 10.0f, 120.0f, 32.0f);
}
D2D1_RECT_F WeatherSearchBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 284.0f, row.top + 10.0f, 130.0f, 32.0f);
}
D2D1_RECT_F WeatherRefreshBtnRect(const D2D1_RECT_F& row) {
    return Rect(row.right - 144.0f, row.top + 10.0f, 124.0f, 32.0f);
}
D2D1_RECT_F PhoneSendMsgInputRect(const D2D1_RECT_F& card) {
    return D2D1::RectF(card.left + 20.0f, card.top + 31.0f, card.right - 156.0f, card.top + 69.0f);
}
D2D1_RECT_F PhoneSendMsgBtnRect(const D2D1_RECT_F& card) {
    return D2D1::RectF(card.right - 144.0f, card.top + 32.0f, card.right - 20.0f, card.top + 68.0f);
}

D2D1_RECT_F AboutBannerMusicRect(float scrollAbout) {
    return Rect(kContentLeft + 24.0f, 184.0f - scrollAbout + 98.0f, 236.0f, 32.0f);
}
D2D1_RECT_F AboutBannerComboRect(float scrollAbout) {
    return Rect(kContentLeft + 272.0f, 184.0f - scrollAbout + 98.0f, 276.0f, 32.0f);
}
D2D1_RECT_F AboutBannerGoSettingsRect(float scrollAbout) {
    return Rect(kContentRight - 24.0f - 208.0f, 184.0f - scrollAbout + 98.0f, 208.0f, 32.0f);
}

// Taskbar Widget Editor rects
D2D1_RECT_F EditorPreviewRect() { return Rect(kContentLeft, 174.0f, kContentW, 56.0f); }
D2D1_RECT_F EditorPresetRect(int i) {
    return Rect(kContentLeft + i * 184.0f, 242.0f, 172.0f, 40.0f);
}
D2D1_RECT_F EditorItemRect(int i) {
    const int col = i % 2;
    const int row = i / 2;
    return Rect(kContentLeft + col * 461.0f, 296.0f + row * 60.0f, 447.0f, 52.0f);
}
D2D1_RECT_F EditorRateRowRect() { return Rect(kContentLeft, 542.0f, kContentW, 56.0f); }
D2D1_RECT_F EditorHintRowRect() { return Rect(kContentLeft, 610.0f, kContentW, 52.0f); }

D2D1_RECT_F FestivePresetRect(int i, float scroll) {
    return Rect(kContentLeft + i * 230.0f, kViewTop + 4.0f - scroll, 218.0f, 76.0f);
}

struct PresetDef { const wchar_t* key; const wchar_t* title; const wchar_t* sub; };
constexpr PresetDef kSpecPresets[5] = {
    {L"all",       L"Всё",           L"CPU + GPU + RAM + t°"},
    {L"essential", L"Только нужное", L"RAM + CPU °C"},
    {L"gamer",     L"Геймер",        L"CPU + GPU + GPU °C"},
    {L"minimal",   L"Минимал",       L"CPU % + RAM"},
    {L"full",      L"Полный + бат.", L"Спеки + батареи"},
};
constexpr PresetDef kFestivePresets[4] = {
    {L"winter_vibe", L"Зимний вайб",  L"Снег + Сияние + Лёд"},
    {L"holiday",     L"Праздник",     L"Метель + Волна + НГ"},
    {L"quiet_night", L"Тихая ночь",   L"Редкий снег + Стекло"},
    {L"off",         L"Без эффектов", L"Всё отключено"},
};

std::wstring SpecPresetLabel(const std::wstring& k) {
    for (const auto& p : kSpecPresets) {
        if (_wcsicmp(p.key, k.c_str()) == 0) return std::wstring(p.title) + L" (" + p.sub + L")";
    }
    return L"Свой набор";
}

void ApplyTaskbarSpecPreset(NexusSettingsData& d, const std::wstring& key) {
    d.taskbarSpecPreset = key;
    if (key == L"all") {
        d.taskbarShowCpuPct = true; d.taskbarShowCpuTemp = false;
        d.taskbarShowGpuPct = true; d.taskbarShowGpuTemp = false;
        d.taskbarShowRam = true; d.taskbarShowMaxTemp = true;
        d.taskbarShowBatteriesInSpecs = false;
    } else if (key == L"essential") {
        d.taskbarShowCpuPct = false; d.taskbarShowCpuTemp = true;
        d.taskbarShowGpuPct = false; d.taskbarShowGpuTemp = false;
        d.taskbarShowRam = true; d.taskbarShowMaxTemp = false;
        d.taskbarShowBatteriesInSpecs = false;
    } else if (key == L"gamer") {
        d.taskbarShowCpuPct = true; d.taskbarShowCpuTemp = false;
        d.taskbarShowGpuPct = true; d.taskbarShowGpuTemp = true;
        d.taskbarShowRam = false; d.taskbarShowMaxTemp = false;
        d.taskbarShowBatteriesInSpecs = false;
    } else if (key == L"minimal") {
        d.taskbarShowCpuPct = true; d.taskbarShowCpuTemp = false;
        d.taskbarShowGpuPct = false; d.taskbarShowGpuTemp = false;
        d.taskbarShowRam = true; d.taskbarShowMaxTemp = false;
        d.taskbarShowBatteriesInSpecs = false;
    } else if (key == L"full") {
        d.taskbarShowCpuPct = true; d.taskbarShowCpuTemp = true;
        d.taskbarShowGpuPct = true; d.taskbarShowGpuTemp = true;
        d.taskbarShowRam = true; d.taskbarShowMaxTemp = false;
        d.taskbarShowBatteriesInSpecs = true;
    }
}

void ApplyFestiveUiPreset(NexusSettingsData& d, const std::wstring& key) {
    d.festivePreset = key;
    if (key == L"winter_vibe") {
        d.snowEnabled = true; d.snowDesktopOnly = true; d.windowSnowEnabled = true; d.taskbarSnowEnabled = true; d.snowplowEnabled = true;
        d.snowDensity = 1; d.snowSpeedPct = 95; d.snowFps = 60;
        d.garlandMode = 4; d.garlandBrightness = 1; d.garlandOverApps = false;
        d.treeEnabled = true; d.treeDecorEnabled = true; d.treeSide = 0; d.treeScale = 1;
        d.snowmanEnabled = true; d.snowmanCount = 1; d.snowmanScale = 1; d.snowmanWalk = true;
        d.nyWidgetEnabled = true; d.nyWidgetContent = 1; d.nyWidgetStyle = 1;
        d.nyWidgetOpacity = 35; d.nyWidgetScale = 1; d.nyWidgetAccent = 0;
    } else if (key == L"holiday") {
        d.snowEnabled = true; d.snowDesktopOnly = true; d.windowSnowEnabled = true; d.taskbarSnowEnabled = true; d.snowplowEnabled = true;
        d.snowDensity = 2; d.snowSpeedPct = 135; d.snowFps = 60;
        d.garlandMode = 2; d.garlandBrightness = 2; d.garlandOverApps = false;
        d.treeEnabled = true; d.treeDecorEnabled = true; d.treeSide = 0; d.treeScale = 2;
        d.snowmanEnabled = true; d.snowmanCount = 2; d.snowmanScale = 1; d.snowmanWalk = true;
        d.nyWidgetEnabled = true; d.nyWidgetContent = 1; d.nyWidgetStyle = 3;
        d.nyWidgetOpacity = 80; d.nyWidgetScale = 1; d.nyWidgetAccent = 1;
    } else if (key == L"quiet_night") {
        d.snowEnabled = true; d.snowDesktopOnly = true; d.windowSnowEnabled = true; d.taskbarSnowEnabled = true; d.snowplowEnabled = true;
        d.snowDensity = 0; d.snowSpeedPct = 65; d.snowFps = 30;
        d.garlandMode = 1; d.garlandBrightness = 0; d.garlandOverApps = false;
        d.treeEnabled = true; d.treeDecorEnabled = true; d.treeSide = 0; d.treeScale = 0;
        d.snowmanEnabled = false; d.snowmanCount = 1; d.snowmanScale = 0; d.snowmanWalk = false;
        d.nyWidgetEnabled = true; d.nyWidgetContent = 3; d.nyWidgetStyle = 0;
        d.nyWidgetOpacity = 14; d.nyWidgetScale = 0; d.nyWidgetAccent = 0;
    } else if (key == L"off") {
        d.snowEnabled = false;
        d.garlandMode = 0;
        d.treeEnabled = false;
        d.snowmanEnabled = false;
        d.nyWidgetEnabled = false;
    }
}

// ---------------------------------------------------------------------------
// Shared accordion table describing all 14 accordions across 6 tabs
// ---------------------------------------------------------------------------
struct AccSpec {
    int id;
    int tab;
    const wchar_t* title;
    const wchar_t* subtitle;
    int rowCount;
    const float* rowHeights;
};

constexpr float kRowsAcc0[9]  = {52, 52, 52, 52, 52, 52, 52, 52, 52};
constexpr float kRowsAcc1[5]  = {52, 54, 54, 76, 76};
constexpr float kRowsAcc2[7]  = {52, 54, 52, 52, 52, 52, 52};
constexpr float kRowsAcc3[5]  = {52, 52, 52, 52, 54};
constexpr float kRowsAcc4[6]  = {52, 52, 54, 52, 52, 52};
constexpr float kRowsAcc5[7]  = {52, 52, 52, 52, 52, 54, 54};
constexpr float kRowsAcc6[15] = {52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 54};
constexpr float kRowsAcc7[13] = {52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 52, 54, 52};
constexpr float kRowsAcc8[8]  = {52, 54, 52, 52, 52, 52, 52, 54};
constexpr float kRowsAcc9[2]  = {76, 54};
constexpr float kRowsAcc10[6] = {52, 52, 52, 54, 54, 52};
constexpr float kRowsAcc11[5] = {52, 52, 52, 52, 52};
constexpr float kRowsAcc12[2] = {54, 54};
constexpr float kRowsAcc13[9] = {52, 52, 52, 52, 52, 52, 52, 54, 54};
constexpr float kRowsAcc14[4] = {52, 52, 76, 54};
constexpr float kRowsAcc15[6] = {52, 54, 58, 76, 54, 58};

constexpr AccSpec kAccSpecs[16] = {
    { 0, 0, L"Поведение и внешний вид карточек", L"Рамки, выделение Alt+Tab, шрифт (вкл. Ndot57), группировка и задержка", 9, kRowsAcc0},
    { 1, 0, L"Звук переключения и списки программ", L"Мелодии, громкость переключения, скрытие и закрепление программ", 5, kRowsAcc1},
    { 2, 1, L"Оформление, прозрачность и громкость", L"Стиль Панели задач (вкл. Nothing и тема), колесо громкости и автоскрытие", 7, kRowsAcc2},
    { 3, 1, L"Виджет батарей и характеристик ПК", L"Мониторинг CPU/GPU/RAM, заряда мыши/наушников, акцент и редактор", 5, kRowsAcc3},
    { 4, 2, L"Основные настройки Динамического острова", L"Режим показа вверху экрана, размер текста, авто-линия в браузере и клавиши", 6, kRowsAcc4},
    { 5, 2, L"Скин, цветовой акцент, стекло и тема острова", L"Синхронизация с темой (Nothing/OLED/Стекло), акцент, размытие и прозрачность", 7, kRowsAcc5},
    { 6, 2, L"События и модули на острове", L"Музыка, питомец, загрузки, пинг/GPU° в играх, заметки и статистика дня", 15, kRowsAcc6},
    { 7, 3, L"Виджеты на рабочем столе (карточки и автопапки)", L"Включайте нужные карточки · перетаскиваются мышкой по рабочему столу", 13, kRowsAcc7},
    { 8, 3, L"Стиль стекла, физика «желе» и Win+D", L"Прозрачность карточек, Z-Order при сворачивании окон и масштаб", 8, kRowsAcc8},
    { 9, 3, L"Город и обновление погоды", L"Open-Meteo · актуальный прогноз и осадки без ключа API", 2, kRowsAcc9},
    {10, 4, L"Снегопад и сугробы на окнах", L"Физика снежинок, частота кадров до 120 FPS и сугробы", 6, kRowsAcc10},
    {11, 4, L"Снегоуборочная машина и декор", L"Скины грузовиков, гирлянда поверх программ, ёлка и снеговики", 5, kRowsAcc11},
    {12, 5, L"Персонализация: курсоры и цвет выделения", L"Отдельные экраны для наборов курсоров и системного цвета рамок", 2, kRowsAcc12},
    {13, 5, L"Окно настроек, растяг и память", L"Жидкое стекло, коррекция 1440×1080, автозапуск и ОЗУ", 9, kRowsAcc13},
    {14, 2, L"Телефон на Острове и питание ПК (Wi-Fi)", L"Уведомления с телефона + дистанционное выключение/включение ПК", 4, kRowsAcc14},
    {15, 2, L"Обмен текстами и файлами с телефоном (Wi-Fi)", L"Большие тексты ↔ буфер ПК и прямые файлы без сжатия", 6, kRowsAcc15},
};

constexpr float kAccHeaderH = 60.0f;
constexpr float kAccGap = 12.0f;

float AccBodyHeight(int accId) {
    if (accId < 0 || accId >= 16) return 0.0f;
    float sum = 0.0f;
    for (int i = 0; i < kAccSpecs[accId].rowCount; ++i) {
        sum += kAccSpecs[accId].rowHeights[i];
    }
    return sum;
}

float AccTotalHeight(int accId, const std::array<float, 16>& accAnim) {
    if (accId < 0 || accId >= 16) return 0.0f;
    const float ease = SmoothStep01(accAnim[accId]);
    return kAccHeaderH + AccBodyHeight(accId) * ease;
}

struct AccPlacement {
    int id = 0;
    D2D1_RECT_F header{};
    D2D1_RECT_F container{};
    D2D1_RECT_F bodyClip{};
    float ease = 0.0f;
    float bodyH = 0.0f;
    std::vector<D2D1_RECT_F> rows;
};

float BuildTabAccordions(int tab, float scroll, const std::array<float, 16>& accAnim, std::vector<AccPlacement>& out) {
    out.clear();
    float y = kViewTop + 4.0f;
    if (tab == 0) {
        // Style card (60) + 12 + theme tiles (76+8+76=160) + 12
        y += kStyleCardHeight + 12.0f + (kThemeTileHeight * 2.0f + kThemeTileGapY) + 14.0f;
    } else if (tab == 2) {
        // Live Dynamic Island preview (142) + gap (10) + Weather city bar (74) + 14
        y += 142.0f + 10.0f + 74.0f + 14.0f;
    } else if (tab == 4) {
        // 4 festive presets (76) + 14
        y += 76.0f + 14.0f;
    }

    for (int i = 0; i < 16; ++i) {
        if (kAccSpecs[i].tab != tab) continue;
        AccPlacement ap;
        ap.id = i;
        ap.ease = SmoothStep01(accAnim[i]);
        ap.bodyH = AccBodyHeight(i);
        const float topScreen = y - scroll;
        const float totalH = kAccHeaderH + ap.bodyH * ap.ease;
        ap.header = Rect(kContentLeft, topScreen, kContentW, kAccHeaderH);
        ap.container = Rect(kContentLeft, topScreen, kContentW, totalH);
        ap.bodyClip = Rect(kContentLeft, topScreen + kAccHeaderH, kContentW, ap.bodyH * ap.ease);

        float ry = topScreen + kAccHeaderH;
        for (int r = 0; r < kAccSpecs[i].rowCount; ++r) {
            const float rh = kAccSpecs[i].rowHeights[r];
            ap.rows.push_back(Rect(kContentLeft, ry, kContentW, rh));
            ry += rh;
        }
        out.push_back(std::move(ap));
        y += totalH + kAccGap;
    }
    return std::max(0.0f, (y - kViewTop) - (kViewBottom - kViewTop));
}

int SliderKindForAccRow(int accId, int row) {
    if (accId == 1 && row == 2) return 1; // switchSoundVolume
    if (accId == 2 && row == 1) return 2; // taskbarOpacity
    if (accId == 4 && row == 2) return 6; // islandFontScale
    if (accId == 5 && row == 5) return 7; // islandBlur
    if (accId == 5 && row == 6) return 8; // islandOpacity
    if (accId == 8 && row == 1) return 4; // nyWidgetOpacity
    if (accId == 10 && row == 3) return 3; // snowSpeedPct
    if (accId == 10 && row == 4) return 5; // snowFps
    return 0;
}

} // namespace

namespace NexusTheme {

bool PtIn(const D2D1_RECT_F& r, D2D1_POINT_2F p) {
    return p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom;
}

ThemeColors GetTheme(int themeId) {
    ThemeColors t;
    if (themeId == 2) {
        t.id = L"amoled"; t.name = L"AMOLED"; t.liquidGlass = false;
        t.background = C255(0,0,0);
        t.bgTop = C255(0,0,0); t.bgBottom = C255(0,0,0);
        t.panel = C255(10,10,10); t.panel2 = C255(16,16,18);
        t.row = C255(14,14,16); t.rowHover = C255(26,26,28);
        t.border = C255(255,255,255,30); t.borderStrong = C255(0,214,240);
        t.text = C255(247,248,250); t.muted = C255(146,148,154);
        t.accent = C255(0,214,240); t.accent2 = C255(130,150,255);
        t.accentText = C255(8,12,16);
        t.danger = C255(214,72,82); t.dangerText = C255(255,255,255);
        t.inputBg = C255(8,8,8); t.toggleOff = C255(44,44,48); t.toggleKnob = C255(245,245,245);
        t.glowA = C255(255,255,255,18); t.glowB = C255(0,214,240,16);
        t.scroll = C255(255,255,255,75);
        return t;
    }
    if (themeId == 4) {
        // Nord: calm Nordic slate-steel minimalism
        t.id = L"nord"; t.name = L"Норд"; t.liquidGlass = false;
        t.background = C255(17, 21, 27);
        t.bgTop = C255(21, 26, 34); t.bgBottom = C255(15, 19, 24);
        t.panel = C255(21, 26, 34); t.panel2 = C255(30, 37, 48);
        t.row = C255(24, 30, 39); t.rowHover = C255(32, 40, 52);
        t.border = C255(216, 222, 233, 24); t.borderStrong = C255(136, 192, 208);
        t.text = C255(236, 239, 244); t.muted = C255(140, 154, 172);
        t.accent = C255(136, 192, 208); t.accent2 = C255(129, 161, 193);
        t.accentText = C255(15, 20, 26);
        t.danger = C255(191, 97, 106); t.dangerText = C255(255, 255, 255);
        t.inputBg = C255(15, 19, 25); t.toggleOff = C255(54, 63, 76); t.toggleKnob = C255(236, 239, 244);
        t.glowA = C255(136, 192, 208, 22); t.glowB = C255(129, 161, 193, 18);
        t.scroll = C255(216, 222, 233, 65);
        return t;
    }
    if (themeId == 5) {
        // Светлая: clean minimalist light frosted UI (like Win11 Light / macOS)
        t.id = L"light"; t.name = L"Светлая"; t.liquidGlass = false;
        t.background = C255(243, 245, 248);
        t.bgTop = C255(249, 250, 252); t.bgBottom = C255(235, 239, 245);
        t.panel = C255(255, 255, 255); t.panel2 = C255(235, 239, 246);
        t.row = C255(255, 255, 255); t.rowHover = C255(244, 247, 252);
        t.border = C255(15, 23, 42, 26); t.borderStrong = C255(0, 103, 192);
        t.text = C255(20, 24, 31); t.muted = C255(100, 112, 128);
        t.accent = C255(0, 103, 192); t.accent2 = C255(59, 130, 246);
        t.accentText = C255(255, 255, 255);
        t.danger = C255(212, 58, 68); t.dangerText = C255(255, 255, 255);
        t.inputBg = C255(240, 243, 248); t.toggleOff = C255(184, 192, 204); t.toggleKnob = C255(255, 255, 255);
        t.glowA = C255(0, 103, 192, 16); t.glowB = C255(100, 140, 220, 12);
        t.scroll = C255(15, 23, 42, 68);
        return t;
    }
    if (themeId == 6) {
        // Графит: refined pro monochrome charcoal minimalism
        t.id = L"graphite"; t.name = L"Графит"; t.liquidGlass = false;
        t.background = C255(19, 20, 23);
        t.bgTop = C255(25, 26, 30); t.bgBottom = C255(16, 17, 20);
        t.panel = C255(24, 25, 29); t.panel2 = C255(34, 36, 42);
        t.row = C255(28, 29, 34); t.rowHover = C255(38, 40, 46);
        t.border = C255(255, 255, 255, 24); t.borderStrong = C255(226, 229, 235);
        t.text = C255(242, 243, 245); t.muted = C255(146, 150, 158);
        t.accent = C255(226, 229, 235); t.accent2 = C255(164, 170, 180);
        t.accentText = C255(18, 19, 22);
        t.danger = C255(214, 72, 82); t.dangerText = C255(255, 255, 255);
        t.inputBg = C255(18, 19, 22); t.toggleOff = C255(58, 60, 68); t.toggleKnob = C255(245, 246, 248);
        t.glowA = C255(255, 255, 255, 16); t.glowB = C255(180, 186, 196, 12);
        t.scroll = C255(255, 255, 255, 70);
        return t;
    }
    if (themeId == 7) {
        // Новогодняя: winter midnight spruce + warm holiday gold & frosty ice
        t.id = L"newyear"; t.name = L"Новый год"; t.liquidGlass = false;
        t.background = C255(10, 21, 29);
        t.bgTop = C255(15, 34, 46); t.bgBottom = C255(7, 15, 22);
        t.panel = C255(13, 28, 39); t.panel2 = C255(20, 42, 56);
        t.row = C255(16, 33, 45); t.rowHover = C255(24, 50, 66);
        t.border = C255(250, 210, 110, 44); t.borderStrong = C255(250, 198, 72);
        t.text = C255(244, 248, 252); t.muted = C255(154, 182, 198);
        t.accent = C255(250, 198, 72); t.accent2 = C255(96, 214, 255);
        t.accentText = C255(18, 20, 24);
        t.danger = C255(224, 72, 82); t.dangerText = C255(255, 255, 255);
        t.inputBg = C255(9, 19, 27); t.toggleOff = C255(42, 66, 78); t.toggleKnob = C255(252, 248, 236);
        t.glowA = C255(250, 198, 72, 34); t.glowB = C255(44, 188, 138, 28);
        t.scroll = C255(250, 210, 110, 80);
        return t;
    }
    if (themeId == 10) {
        // Nothing OS: stark matte obsidian + dot-matrix minimal + Nothing Red
        t.id = L"nothing"; t.name = L"Nothing"; t.liquidGlass = false;
        t.background = C255(8, 8, 10);
        t.bgTop = C255(12, 12, 15); t.bgBottom = C255(6, 6, 8);
        t.panel = C255(14, 14, 17); t.panel2 = C255(24, 24, 28);
        t.row = C255(18, 18, 22); t.rowHover = C255(30, 30, 36);
        t.border = C255(255, 255, 255, 42); t.borderStrong = C255(215, 25, 33);
        t.text = C255(246, 246, 248); t.muted = C255(152, 152, 160);
        t.accent = C255(215, 25, 33); t.accent2 = C255(255, 62, 70);
        t.accentText = C255(255, 255, 255);
        t.danger = C255(215, 25, 33); t.dangerText = C255(255, 255, 255);
        t.inputBg = C255(10, 10, 12); t.toggleOff = C255(54, 54, 60); t.toggleKnob = C255(248, 248, 250);
        t.glowA = C255(215, 25, 33, 28); t.glowB = C255(255, 255, 255, 16);
        t.scroll = C255(215, 25, 33, 86);
        return t;
    }
    t.id = L"windows"; t.name = L"Windows"; t.liquidGlass = false;
    t.background = C255(24,24,24);
    t.bgTop = C255(32,32,32); t.bgBottom = C255(20,20,20);
    t.panel = C255(30,30,30); t.panel2 = C255(42,42,42);
    t.row = C255(38,38,38); t.rowHover = C255(52,52,52);
    t.border = C255(255,255,255,34); t.borderStrong = C255(0,120,215);
    t.text = C255(243,243,243); t.muted = C255(166,166,166);
    t.accent = C255(0,120,215); t.accent2 = C255(0,153,188);
    t.accentText = C255(255,255,255);
    t.danger = C255(210,70,78); t.dangerText = C255(255,255,255);
    t.inputBg = C255(24,24,24); t.toggleOff = C255(76,76,76); t.toggleKnob = C255(245,245,245);
    t.glowA = C255(0,120,215,44); t.glowB = C255(0,153,188,32);
    t.scroll = C255(255,255,255,70);
    return t;
}

static void DrawMiniCards(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                          const D2D1_RECT_F& preview, const ThemeColors& theme) {
    const float cardW = (preview.right - preview.left) * 0.26f;
    const float cardH = (preview.bottom - preview.top) * 0.40f;
    const float cy = preview.top + (preview.bottom - preview.top) * 0.53f;
    const float centerX = (preview.left + preview.right) * 0.5f;
    for (int i = -1; i <= 1; i++) {
        const float scale = (i == 0) ? 1.10f : 0.92f;
        const float w = cardW * scale;
        const float h = cardH * scale;
        D2D1_RECT_F r = D2D1::RectF(centerX + i * (cardW * 1.15f) - w / 2.0f, cy - h / 2.0f,
                                     centerX + i * (cardW * 1.15f) + w / 2.0f, cy + h / 2.0f);
        D2D1_COLOR_F fill = theme.row;
        fill.a = 1.0f;
        brush->SetColor(fill);
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f), brush);
        D2D1_COLOR_F border = theme.accent;
        border.a = (i == 0) ? 0.92f : 0.36f;
        brush->SetColor(border);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f), brush, (i == 0) ? 1.5f : 0.95f);
    }
}

static void DrawThemePreviewTile(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                                 const D2D1_RECT_F& preview, const ThemeColors& tileTheme,
                                 bool selected, bool hovered) {
    D2D1_COLOR_F top = tileTheme.bgTop; top.a = 1.0f;
    D2D1_COLOR_F bot = tileTheme.bgBottom; bot.a = 1.0f;
    brush->SetColor(bot);
    rt->FillRoundedRectangle(D2D1::RoundedRect(preview, 10.0f, 10.0f), brush);
    D2D1_RECT_F topHalf = D2D1::RectF(preview.left, preview.top, preview.right,
                                      preview.top + (preview.bottom - preview.top) * 0.55f);
    brush->SetColor(WithA(top, 0.92f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(topHalf, 10.0f, 10.0f), brush);

    brush->SetColor(hovered ? WithA(tileTheme.accent, 0.72f) : tileTheme.border);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(preview, 10.0f, 10.0f), brush, 1.0f);
    DrawMiniCards(rt, brush, preview, tileTheme);

    if (tileTheme.id && wcscmp(tileTheme.id, L"newyear") == 0) {
        const float pw = preview.right - preview.left;
        const float ph = preview.bottom - preview.top;
        brush->SetColor(C255(255, 215, 96, 210));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(preview.left + pw * 0.16f, preview.top + ph * 0.24f), 2.0f, 2.0f), brush);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(preview.left + pw * 0.78f, preview.top + ph * 0.28f), 1.8f, 1.8f), brush);
        brush->SetColor(C255(140, 230, 255, 195));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(preview.left + pw * 0.30f, preview.top + ph * 0.18f), 1.5f, 1.5f), brush);
    } else if (tileTheme.id && wcscmp(tileTheme.id, L"nothing") == 0) {
        const float pw = preview.right - preview.left;
        const float ph = preview.bottom - preview.top;
        brush->SetColor(C255(255, 255, 255, 68));
        for (float gx = preview.left + 10.0f; gx < preview.right - 8.0f; gx += 10.0f) {
            for (float gy = preview.top + 8.0f; gy < preview.bottom - 6.0f; gy += 9.0f) {
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx, gy), 0.9f, 0.9f), brush);
            }
        }
        brush->SetColor(C255(215, 25, 33, 240));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(preview.left + pw * 0.14f, preview.top + ph * 0.24f), 2.6f, 2.6f), brush);
        // Dot-matrix letter 'N' emblem at bottom-left
        brush->SetColor(C255(246, 246, 248, 220));
        const float nx = preview.left + 12.0f, ny = preview.bottom - 14.0f;
        for (int r = 0; r < 4; ++r) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx, ny + r * 2.5f), 0.9f, 0.9f), brush);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx + 7.5f, ny + r * 2.5f), 0.9f, 0.9f), brush);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx + r * 2.5f, ny + r * 2.5f), 0.9f, 0.9f), brush);
        }
    }

    if (selected) {
        D2D1_RECT_F ring = D2D1::RectF(preview.left - 1.5f, preview.top - 1.5f,
                                       preview.right + 1.5f, preview.bottom + 1.5f);
        brush->SetColor(tileTheme.accent);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(ring, 11.0f, 11.0f), brush, 2.0f);
        const float cs = 17.0f;
        D2D1_RECT_F check = D2D1::RectF(preview.right - cs - 5.0f, preview.top + 5.0f,
                                        preview.right - 5.0f, preview.top + 5.0f + cs);
        const float cxm = (check.left + check.right) / 2.0f;
        const float cym = (check.top + check.bottom) / 2.0f;
        brush->SetColor(tileTheme.accent);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cxm, cym), cs / 2.0f, cs / 2.0f), brush);
        const float lum = tileTheme.accent.r * 0.299f + tileTheme.accent.g * 0.587f + tileTheme.accent.b * 0.114f;
        brush->SetColor(lum > 0.62f ? C255(18,20,28,255) : C255(255,255,255,255));
        const float x0 = check.left + cs * 0.28f;
        const float y0 = check.top + cs * 0.52f;
        rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x0 + cs * 0.16f, y0 + cs * 0.17f), brush, 2.0f);
        rt->DrawLine(D2D1::Point2F(x0 + cs * 0.16f, y0 + cs * 0.17f), D2D1::Point2F(x0 + cs * 0.44f, y0 - cs * 0.16f), brush, 2.0f);
    }
}

} // namespace NexusTheme

// ---------------------------------------------------------------------------
// NexusUI
// ---------------------------------------------------------------------------

NexusUI::~NexusUI() {
    Shutdown();
}

bool NexusUI::EnsureFactories() {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2dFactory_))) {
            d2dFactory_ = nullptr;
            return false;
        }
    }
    if (!dashStroke_ && d2dFactory_) {
        D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_DASH, 0.0f);
        if (FAILED(d2dFactory_->CreateStrokeStyle(props, nullptr, 0, &dashStroke_))) {
            dashStroke_ = nullptr;
        }
    }
    if (!dwriteFactory_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(&dwriteFactory_)))) {
            dwriteFactory_ = nullptr;
            return false;
        }
    }
    return true;
}

void NexusUI::ReleaseGlowBrushes() {
    if (glowBrushA_) { glowBrushA_->Release(); glowBrushA_ = nullptr; }
    if (glowBrushB_) { glowBrushB_->Release(); glowBrushB_ = nullptr; }
    glowBrushTheme_ = -1;
}

void NexusUI::EnsureGlowBrushes() {
    if (!renderTarget_ || (glowBrushTheme_ == data_.themeId && glowBrushA_ && glowBrushB_)) return;
    ReleaseGlowBrushes();
    glowBrushTheme_ = data_.themeId;

    auto makeGlow = [&](float cx, float cy, float rx, float ry, const D2D1_COLOR_F& col, ID2D1RadialGradientBrush** out) {
        if (col.a <= 0.005f) return;
        ID2D1GradientStopCollection* stops = nullptr;
        D2D1_GRADIENT_STOP gs[2]{};
        gs[0].position = 0.0f; gs[0].color = col;
        gs[1].position = 1.0f; gs[1].color = NexusTheme::WithA(col, 0.0f);
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(gs, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &stops))) {
            D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES props{};
            props.center = D2D1::Point2F(cx, cy);
            props.radiusX = rx;
            props.radiusY = ry;
            renderTarget_->CreateRadialGradientBrush(props, stops, out);
            stops->Release();
        }
    };

    makeGlow(kCanvasW * 0.16f, kCanvasH * 0.18f, 380.0f, 320.0f, theme_.glowA, &glowBrushA_);
    makeGlow(kCanvasW * 0.84f, kCanvasH * 0.80f, 360.0f, 300.0f, theme_.glowB, &glowBrushB_);
}

bool NexusUI::EnsureRenderTarget() {
    const bool wantGlass = data_.glassUiBackdrop && (data_.themeId != 2) && (data_.themeId != 10);
    if (renderTarget_ && renderTargetGlass_ != wantGlass) {
        ReleaseRenderTarget();
    }
    if (renderTarget_) return true;
    if (!hwnd_ || !IsWindow(hwnd_)) return false;
    if (!EnsureFactories()) return false;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    const UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

    // PREMULTIPLIED alpha lets DWM Acrylic/Blur shine through glass themes;
    // opaque themes (Nothing / AMOLED / no-glass) MUST use IGNORE so DWM never renders a hollow frame.
    HRESULT hr = d2dFactory_->CreateHwndRenderTarget(
        D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN,
                              wantGlass ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE)),
        D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(width, height), D2D1_PRESENT_OPTIONS_NONE),
        &renderTarget_);
    if (FAILED(hr)) {
        renderTarget_ = nullptr;
        return false;
    }
    renderTargetGlass_ = wantGlass;
    renderTarget_->SetDpi(96.0f, 96.0f);
    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (!sharpTextParams_ && dwriteFactory_) {
        dwriteFactory_->CreateCustomRenderingParams(
            1.05f, 0.75f, 0.4f, DWRITE_PIXEL_GEOMETRY_FLAT,
            DWRITE_RENDERING_MODE_DEFAULT, &sharpTextParams_);
    }
    if (sharpTextParams_) {
        renderTarget_->SetTextRenderingParams(sharpTextParams_);
    }
    clientW_ = static_cast<float>(width);
    clientH_ = static_cast<float>(height);
    if (FAILED(renderTarget_->CreateSolidColorBrush(theme_.accent, &brush_)) || !brush_) {
        ReleaseRenderTarget();
        return false;
    }
    EnsureGlowBrushes();
    return true;
}

void NexusUI::ReleaseRenderTarget() {
    ReleaseGlowBrushes();
    if (brush_) { brush_->Release(); brush_ = nullptr; }
    if (renderTarget_) { renderTarget_->Release(); renderTarget_ = nullptr; }
}

void NexusUI::DiscardDeviceResources() {
    ReleaseRenderTarget();
}

void NexusUI::Shutdown() {
    ReleaseRenderTarget();
    ReleaseTextFormats();
    if (dashStroke_) { dashStroke_->Release(); dashStroke_ = nullptr; }
    if (sharpTextParams_) { sharpTextParams_->Release(); sharpTextParams_ = nullptr; }
    if (dwriteFactory_) { dwriteFactory_->Release(); dwriteFactory_ = nullptr; }
    if (d2dFactory_) { d2dFactory_->Release(); d2dFactory_ = nullptr; }
    hwnd_ = nullptr;
}

bool NexusUI::Initialize(HWND hwnd) {
    if (!hwnd) return false;
    if (hwnd_ != hwnd) {
        ReleaseRenderTarget();
        hwnd_ = hwnd;
    }
    if (!tabDropInit_) {
        tabDropInit_ = true;
        static const bool kDefaultAccOpen[16] = {
            true,  false, // Tab 0
            true,  true,  // Tab 1
            true,  false, true,  // Tab 2
            true,  false, false, // Tab 3
            true,  true,  // Tab 4
            true,  true,  // Tab 5
            true,  true   // Tab 2 Phone Wi-Fi & Transfer
        };
        for (int i = 0; i < 16; ++i) {
            accOpen_[i] = kDefaultAccOpen[i];
            accAnim_[i] = kDefaultAccOpen[i] ? 1.0f : 0.0f;
        }
        const D2D1_RECT_F tr = TabRect(std::clamp(activeTab_, 0, kTabCount - 1));
        tabDropL_ = tr.left;
        tabDropR_ = tr.right;
        tabDropVelL_ = 0.0f;
        tabDropVelR_ = 0.0f;
    }
    if (!EnsureFactories()) return false;
    EnsureTextFormats();
    return EnsureRenderTarget();
}

void NexusUI::Resize(UINT width, UINT height) {
    width = std::max<UINT>(1, width);
    height = std::max<UINT>(1, height);
    clientW_ = static_cast<float>(width);
    clientH_ = static_cast<float>(height);
    if (!renderTarget_) {
        EnsureRenderTarget();
        return;
    }
    if (FAILED(renderTarget_->Resize(D2D1::SizeU(width, height)))) {
        ReleaseRenderTarget();
    }
}

void NexusUI::SyncToggleTargetsImmediate() {
    toggleAnim_[0] = data_.frameFx ? 1.0f : 0.0f;
    toggleAnim_[1] = data_.shadows ? 1.0f : 0.0f;
    toggleAnim_[2] = data_.syncWindowsTheme ? 1.0f : 0.0f;
    toggleAnim_[3] = data_.groupWindows ? 1.0f : 0.0f;
    toggleAnim_[4] = data_.wheelVolume ? 1.0f : 0.0f;
    toggleAnim_[5] = data_.closeButton ? 1.0f : 0.0f;
    toggleAnim_[6] = data_.switchSoundEnabled ? 1.0f : 0.0f;
    toggleAnim_[7] = data_.autoStart ? 1.0f : 0.0f;
    toggleAnim_[8] = data_.memoryWatchdog ? 1.0f : 0.0f;
    toggleAnim_[9] = data_.taskbarDynamic ? 1.0f : 0.0f;
    toggleAnim_[10] = data_.taskbarAutoHide ? 1.0f : 0.0f;
    toggleAnim_[11] = data_.taskbarWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[12] = data_.taskbarBatteryNotify ? 1.0f : 0.0f;
    toggleAnim_[13] = data_.taskbarShowCpuPct ? 1.0f : 0.0f;
    toggleAnim_[14] = data_.taskbarShowCpuTemp ? 1.0f : 0.0f;
    toggleAnim_[15] = data_.taskbarShowGpuPct ? 1.0f : 0.0f;
    toggleAnim_[16] = data_.taskbarShowGpuTemp ? 1.0f : 0.0f;
    toggleAnim_[17] = data_.taskbarShowRam ? 1.0f : 0.0f;
    toggleAnim_[18] = data_.taskbarShowMaxTemp ? 1.0f : 0.0f;
    toggleAnim_[19] = data_.taskbarShowBatteriesInSpecs ? 1.0f : 0.0f;
    toggleAnim_[20] = data_.snowEnabled ? 1.0f : 0.0f;
    toggleAnim_[21] = (data_.windowSnowEnabled || data_.taskbarSnowEnabled) ? 1.0f : 0.0f;
    toggleAnim_[22] = data_.glassUiBackdrop ? 1.0f : 0.0f;
    toggleAnim_[23] = data_.taskbarAlignCenter ? 1.0f : 0.0f;
    toggleAnim_[24] = data_.nyWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[25] = data_.nyWidgetLocked ? 1.0f : 0.0f;
    toggleAnim_[26] = data_.nyGreetingOnStart ? 1.0f : 0.0f;
    toggleAnim_[27] = data_.nyMusicOnStart ? 1.0f : 0.0f;
    toggleAnim_[28] = data_.pcWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[29] = data_.batWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[30] = data_.mediaWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[31] = data_.snowDesktopOnly ? 1.0f : 0.0f;
    toggleAnim_[32] = data_.taskbarWidgetSpecsMode ? 1.0f : 0.0f;
    toggleAnim_[33] = data_.treeEnabled ? 1.0f : 0.0f;
    toggleAnim_[34] = data_.widgetJellyFx ? 1.0f : 0.0f;
    toggleAnim_[35] = data_.widgetWinDVisible ? 1.0f : 0.0f;
    toggleAnim_[36] = data_.islandEnabled ? 1.0f : 0.0f;
    toggleAnim_[37] = data_.islandMusic ? 1.0f : 0.0f;
    toggleAnim_[38] = data_.islandVolume ? 1.0f : 0.0f;
    toggleAnim_[39] = data_.islandClipboard ? 1.0f : 0.0f;
    toggleAnim_[40] = data_.islandLayout ? 1.0f : 0.0f;
    toggleAnim_[41] = data_.islandCaps ? 1.0f : 0.0f;
    toggleAnim_[42] = data_.islandAudio ? 1.0f : 0.0f;
    toggleAnim_[43] = data_.islandNotify ? 1.0f : 0.0f;
    toggleAnim_[44] = data_.islandCalls ? 1.0f : 0.0f;
    toggleAnim_[45] = data_.islandWeather ? 1.0f : 0.0f;
    toggleAnim_[46] = data_.clipWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[47] = data_.clipWidgetMask ? 1.0f : 0.0f;
    toggleAnim_[48] = data_.netWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[49] = data_.weatherWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[50] = data_.sysWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[51] = data_.folderWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[52] = data_.quickWidgetEnabled ? 1.0f : 0.0f;
    toggleAnim_[53] = data_.islandHotkey ? 1.0f : 0.0f;
    toggleAnim_[54] = data_.islandFollowTheme ? 1.0f : 0.0f;
    toggleAnim_[55] = data_.taskbarFollowTheme ? 1.0f : 0.0f;
    toggleAnim_[56] = data_.phoneBridgeEnabled ? 1.0f : 0.0f;
    toggleAnim_[57] = data_.phoneRemotePower ? 1.0f : 0.0f;
    toggleAnim_[58] = data_.islandPetEnabled ? 1.0f : 0.0f;
    toggleAnim_[59] = data_.islandDownloads ? 1.0f : 0.0f;
    toggleAnim_[60] = data_.islandGameStats ? 1.0f : 0.0f;
    toggleAnim_[61] = data_.islandTools ? 1.0f : 0.0f;
    toggleAnim_[62] = data_.garlandOverApps ? 1.0f : 0.0f;
    toggleAnim_[63] = data_.islandInGames ? 1.0f : 0.0f;
    toggleAnim_[64] = data_.phoneAutoAcceptFiles ? 1.0f : 0.0f;
    toggleAnim_[65] = data_.islandBrowserLine ? 1.0f : 0.0f;
}

static int NormalizeThemeId(int themeId) {
    if (themeId == 3) return 6;
    if (themeId == 8 || themeId == 9) return 1;
    for (int id : kAppearanceThemeIds) {
        if (id == themeId) return themeId;
    }
    return 1;
}

void NexusUI::SetSettings(const NexusSettingsData& data) {
    const int prevTheme = data_.themeId;
    const int prevFont = data_.uiFontMode;
    data_ = data;
    data_.themeId = NormalizeThemeId(data_.themeId);
    data_.uiFontMode = std::clamp(data_.uiFontMode, 0, 2);
    data_.animationStyle = std::clamp(data_.animationStyle, 0, kAnimationStyleCount - 1);
    theme_ = NexusTheme::GetTheme(data_.themeId);
    NexusTheme::g_activeThemeId.store(data_.themeId, std::memory_order_relaxed);
    NexusTheme::g_uiFontMode.store(data_.uiFontMode, std::memory_order_relaxed);
    if (data_.themeId != prevTheme || data_.uiFontMode != prevFont) ReleaseTextFormats();
    if (brush_) brush_->SetColor(theme_.accent);
    ReleaseGlowBrushes();
    SyncToggleTargetsImmediate();
    Repaint();
}

void NexusUI::SetTheme(int themeId) {
    const int prevTheme = data_.themeId;
    data_.themeId = NormalizeThemeId(themeId);
    theme_ = NexusTheme::GetTheme(data_.themeId);
    NexusTheme::g_activeThemeId.store(data_.themeId, std::memory_order_relaxed);
    if (data_.themeId != prevTheme) ReleaseTextFormats();
    if (brush_) brush_->SetColor(theme_.accent);
    ReleaseGlowBrushes();
    Repaint();
}

void NexusUI::SetPage(AppPage page) {
    if (currentPage_ == page) return;
    currentPage_ = page;
    styleDropdownOpen_ = false;
    styleDropdownHover_ = -1;
    focusedInput_ = -1;
    inputAllSelected_ = false;
    lastHoverZone_ = -1;
    ClampScroll();
    Repaint();
}

void NexusUI::SetActiveTab(int tab) {
    currentPage_ = AppPage::Settings;
    activeTab_ = std::clamp(tab, 0, kTabCount - 1);
    styleDropdownOpen_ = false;
    styleDropdownHover_ = -1;
    focusedInput_ = -1;
    inputAllSelected_ = false;
    lastHoverZone_ = -1;
    scrollMain_ = 0.0f;
    scrollMainTarget_ = 0.0f;
    animating_ = true;
    Repaint();
}

void NexusUI::SetCursorPacks(std::vector<CursorPackEntry> packs) {
    cursorPacks_ = std::move(packs);
    ClampScroll();
    Repaint();
}

void NexusUI::SetMemoryStats(double workingMB, double peakMB, double privateMB,
                             unsigned long pid, bool watchdogOn) {
    memWorkingMB_ = workingMB;
    memPeakMB_ = peakMB;
    memPrivateMB_ = privateMB;
    memPid_ = pid;
    memWatchdogOn_ = watchdogOn;
    if (currentPage_ == AppPage::Memory) Repaint();
}

void NexusUI::SetStatusText(const std::wstring& text, bool dirty) {
    statusText_ = text;
    dirty_ = dirty;
    Repaint();
}

void NexusUI::SetTaskbarWidgetSummary(const std::wstring& summary) {
    if (taskbarWidgetSummary_ == summary) return;
    taskbarWidgetSummary_ = summary;
    if (currentPage_ == AppPage::Settings && activeTab_ == 1) Repaint();
}

void NexusUI::SetWeatherSearchInfo(const std::wstring& info) {
    if (weatherSearchInfo_ == info) return;
    weatherSearchInfo_ = info;
    if (currentPage_ == AppPage::Settings && activeTab_ == 3) Repaint();
}

void NexusUI::SetPhoneBridgeInfo(const std::wstring& status, bool connected) {
    if (phoneBridgeStatus_ == status && phoneBridgeConnected_ == connected) return;
    phoneBridgeStatus_ = status;
    phoneBridgeConnected_ = connected;
    if (currentPage_ == AppPage::Settings && activeTab_ == 2) Repaint();
}

void NexusUI::SetPhoneTransferInfo(const PhoneTransferUiInfo& info) {
    if (phoneTransfer_.autoAcceptFiles == info.autoAcceptFiles &&
        phoneTransfer_.receiveDir == info.receiveDir &&
        phoneTransfer_.lastReceivedText == info.lastReceivedText &&
        phoneTransfer_.lastReceivedFilePath == info.lastReceivedFilePath &&
        phoneTransfer_.lastTransferStatus == info.lastTransferStatus &&
        phoneTransfer_.hasPendingOffer == info.hasPendingOffer &&
        phoneTransfer_.pendingOfferName == info.pendingOfferName &&
        phoneTransfer_.pendingOfferBytes == info.pendingOfferBytes &&
        phoneTransfer_.xferActive == info.xferActive &&
        phoneTransfer_.xferDone == info.xferDone &&
        phoneTransfer_.xferTotal == info.xferTotal) {
        return;
    }
    phoneTransfer_ = info;
    if (currentPage_ == AppPage::Settings && activeTab_ == 2) Repaint();
}

void NexusUI::SetIslandRuntimeState(bool manuallyHidden, bool lineCollapsed) {
    if (islandManuallyHidden_ == manuallyHidden && islandLineCollapsed_ == lineCollapsed) return;
    islandManuallyHidden_ = manuallyHidden;
    islandLineCollapsed_ = lineCollapsed;
    if (currentPage_ == AppPage::Settings && activeTab_ == 2) Repaint();
}

void NexusUI::SetNotifStatsInfo(const NotifStatsUiInfo& stats) {
    if (notifStats_.totalToday == stats.totalToday &&
        notifStats_.phoneToday == stats.phoneToday &&
        notifStats_.pcToday == stats.pcToday &&
        notifStats_.recent.size() == stats.recent.size() &&
        notifStats_.dateStr == stats.dateStr) {
        return;
    }
    notifStats_ = stats;
    ClampScroll();
    if (currentPage_ == AppPage::NotifStats || (currentPage_ == AppPage::Settings && activeTab_ == 2)) {
        Repaint();
    }
}

int NexusUI::AnimationStyleCount() { return kAnimationStyleCount; }
const wchar_t* NexusUI::AnimationStyleKeyAt(int index) {
    if (index < 0 || index >= kAnimationStyleCount) return kAnimationStyles[0].key;
    return kAnimationStyles[index].key;
}
const wchar_t* NexusUI::AnimationStyleNameAt(int index) {
    if (index < 0 || index >= kAnimationStyleCount) return kAnimationStyles[0].name;
    return kAnimationStyles[index].name;
}
int NexusUI::AnimationStyleIndexFromKey(const std::wstring& key) {
    if (!key.empty()) {
        for (int i = 0; i < kAnimationStyleCount; ++i) {
            if (_wcsicmp(kAnimationStyles[i].key, key.c_str()) == 0) return i;
        }
        for (int i = 0; i < kAnimationStyleCount; ++i) {
            if (_wcsicmp(kAnimationStyles[i].name, key.c_str()) == 0) return i;
        }
    }
    return 0;
}
void NexusUI::SetAnimationStyleIndex(int index) {
    data_.animationStyle = std::clamp(index, 0, kAnimationStyleCount - 1);
}

float NexusUI::AccordionHeight(int accIdx) const {
    return AccTotalHeight(accIdx, accAnim_);
}

float NexusUI::MaxScrollForTab(int tab) const {
    std::vector<AccPlacement> tmp;
    return BuildTabAccordions(tab, 0.0f, accAnim_, tmp);
}

bool NexusUI::TickAnimations(float dt) {
    const float clampedDt = std::clamp(dt, 0.001f, 0.033f);
    const float k = std::clamp(clampedDt * 18.0f, 0.12f, 1.0f);
    const float kAcc = std::clamp(clampedDt * 15.0f, 0.10f, 1.0f);
    bool moving = false;

    const float targets[66] = {
        data_.frameFx ? 1.0f : 0.0f,
        data_.shadows ? 1.0f : 0.0f,
        data_.syncWindowsTheme ? 1.0f : 0.0f,
        data_.groupWindows ? 1.0f : 0.0f,
        data_.wheelVolume ? 1.0f : 0.0f,
        data_.closeButton ? 1.0f : 0.0f,
        data_.switchSoundEnabled ? 1.0f : 0.0f,
        data_.autoStart ? 1.0f : 0.0f,
        data_.memoryWatchdog ? 1.0f : 0.0f,
        data_.taskbarDynamic ? 1.0f : 0.0f,
        data_.taskbarAutoHide ? 1.0f : 0.0f,
        data_.taskbarWidgetEnabled ? 1.0f : 0.0f,
        data_.taskbarBatteryNotify ? 1.0f : 0.0f,
        data_.taskbarShowCpuPct ? 1.0f : 0.0f,
        data_.taskbarShowCpuTemp ? 1.0f : 0.0f,
        data_.taskbarShowGpuPct ? 1.0f : 0.0f,
        data_.taskbarShowGpuTemp ? 1.0f : 0.0f,
        data_.taskbarShowRam ? 1.0f : 0.0f,
        data_.taskbarShowMaxTemp ? 1.0f : 0.0f,
        data_.taskbarShowBatteriesInSpecs ? 1.0f : 0.0f,
        data_.snowEnabled ? 1.0f : 0.0f,
        (data_.windowSnowEnabled || data_.taskbarSnowEnabled) ? 1.0f : 0.0f,
        data_.glassUiBackdrop ? 1.0f : 0.0f,
        data_.taskbarAlignCenter ? 1.0f : 0.0f,
        data_.nyWidgetEnabled ? 1.0f : 0.0f,
        data_.nyWidgetLocked ? 1.0f : 0.0f,
        data_.nyGreetingOnStart ? 1.0f : 0.0f,
        data_.nyMusicOnStart ? 1.0f : 0.0f,
        data_.pcWidgetEnabled ? 1.0f : 0.0f,
        data_.batWidgetEnabled ? 1.0f : 0.0f,
        data_.mediaWidgetEnabled ? 1.0f : 0.0f,
        data_.snowDesktopOnly ? 1.0f : 0.0f,
        data_.taskbarWidgetSpecsMode ? 1.0f : 0.0f,
        data_.treeEnabled ? 1.0f : 0.0f,
        data_.widgetJellyFx ? 1.0f : 0.0f,
        data_.widgetWinDVisible ? 1.0f : 0.0f,
        data_.islandEnabled ? 1.0f : 0.0f,
        data_.islandMusic ? 1.0f : 0.0f,
        data_.islandVolume ? 1.0f : 0.0f,
        data_.islandClipboard ? 1.0f : 0.0f,
        data_.islandLayout ? 1.0f : 0.0f,
        data_.islandCaps ? 1.0f : 0.0f,
        data_.islandAudio ? 1.0f : 0.0f,
        data_.islandNotify ? 1.0f : 0.0f,
        data_.islandCalls ? 1.0f : 0.0f,
        data_.islandWeather ? 1.0f : 0.0f,
        data_.clipWidgetEnabled ? 1.0f : 0.0f,
        data_.clipWidgetMask ? 1.0f : 0.0f,
        data_.netWidgetEnabled ? 1.0f : 0.0f,
        data_.weatherWidgetEnabled ? 1.0f : 0.0f,
        data_.sysWidgetEnabled ? 1.0f : 0.0f,
        data_.folderWidgetEnabled ? 1.0f : 0.0f,
        data_.quickWidgetEnabled ? 1.0f : 0.0f,
        data_.islandHotkey ? 1.0f : 0.0f,
        data_.islandFollowTheme ? 1.0f : 0.0f,
        data_.taskbarFollowTheme ? 1.0f : 0.0f,
        data_.phoneBridgeEnabled ? 1.0f : 0.0f,
        data_.phoneRemotePower ? 1.0f : 0.0f,
        data_.islandPetEnabled ? 1.0f : 0.0f,
        data_.islandDownloads ? 1.0f : 0.0f,
        data_.islandGameStats ? 1.0f : 0.0f,
        data_.islandTools ? 1.0f : 0.0f,
        data_.garlandOverApps ? 1.0f : 0.0f,
        data_.islandInGames ? 1.0f : 0.0f,
        data_.phoneAutoAcceptFiles ? 1.0f : 0.0f,
        data_.islandBrowserLine ? 1.0f : 0.0f
    };

    for (int i = 0; i < 66; ++i) {
        const float diff = targets[i] - toggleAnim_[i];
        if (std::fabs(diff) > 0.004f) {
            toggleAnim_[i] += diff * k;
            moving = true;
        } else {
            toggleAnim_[i] = targets[i];
        }
    }

    for (int i = 0; i < 16; ++i) {
        const float tgt = accOpen_[i] ? 1.0f : 0.0f;
        const float diff = tgt - accAnim_[i];
        if (std::fabs(diff) > 0.004f) {
            accAnim_[i] += diff * kAcc;
            moving = true;
        } else {
            accAnim_[i] = tgt;
        }
    }

    // Liquid-drop asymmetric damped spring on tab indicator
    const D2D1_RECT_F targetTab = TabRect(std::clamp(activeTab_, 0, kTabCount - 1));
    if (tabDropR_ <= tabDropL_) {
        tabDropL_ = targetTab.left;
        tabDropR_ = targetTab.right;
        tabDropVelL_ = 0.0f;
        tabDropVelR_ = 0.0f;
    } else {
        float stiffL = 460.0f, dampL = 28.0f;
        float stiffR = 460.0f, dampR = 28.0f;
        if (targetTab.left > tabDropL_ + 1.0f) {
            // Moving right: right edge leads fast, left tail follows smoothly
            stiffR = 680.0f; dampR = 34.0f;
            stiffL = 260.0f; dampL = 24.0f;
        } else if (targetTab.left < tabDropL_ - 1.0f) {
            // Moving left: left edge leads fast, right tail follows smoothly
            stiffL = 680.0f; dampL = 34.0f;
            stiffR = 260.0f; dampR = 24.0f;
        }
        const float accL = (targetTab.left - tabDropL_) * stiffL - tabDropVelL_ * dampL;
        const float accR = (targetTab.right - tabDropR_) * stiffR - tabDropVelR_ * dampR;
        tabDropVelL_ += accL * clampedDt;
        tabDropVelR_ += accR * clampedDt;
        tabDropL_ += tabDropVelL_ * clampedDt;
        tabDropR_ += tabDropVelR_ * clampedDt;
        if (tabDropR_ < tabDropL_ + kTabWidth * 0.4f) {
            tabDropR_ = tabDropL_ + kTabWidth * 0.4f;
        }
        if (std::fabs(targetTab.left - tabDropL_) < 0.35f &&
            std::fabs(targetTab.right - tabDropR_) < 0.35f &&
            std::fabs(tabDropVelL_) < 1.5f && std::fabs(tabDropVelR_) < 1.5f) {
            tabDropL_ = targetTab.left;
            tabDropR_ = targetTab.right;
            tabDropVelL_ = 0.0f;
            tabDropVelR_ = 0.0f;
        } else {
            moving = true;
        }
    }

    ClampScroll();
    const float scrollLerp = std::clamp(clampedDt * 28.0f, 0.22f, 1.0f);
    auto stepScroll = [&](float& cur, float tgt) {
        const float d = tgt - cur;
        if (std::fabs(d) > 0.4f) {
            cur += d * scrollLerp;
            moving = true;
        } else {
            cur = tgt;
        }
    };
    stepScroll(scrollMain_, scrollMainTarget_);
    stepScroll(scrollCursors_, scrollCursorsTarget_);
    stepScroll(scrollAbout_, scrollAboutTarget_);
    stepScroll(scrollNotifStats_, scrollNotifStatsTarget_);

    animating_ = moving;
    if (moving) Repaint();
    return moving;
}

NexusUI::HeaderAction NexusUI::HitTestHeader(int x, int y) const {
    const float px = ToCanvasX(x);
    const float py = ToCanvasY(y);
    if (HitTest(HeaderExitRect(), px, py)) return HeaderAction::Exit;
    if (!data_.weatherCityChosen) return HeaderAction::None;
    if (HitTest(HeaderCloseRect(), px, py)) return HeaderAction::Close;
    if (HitTest(HeaderMemoryRect(), px, py)) return HeaderAction::Memory;
    if (HitTest(HeaderDevsRect(), px, py)) return HeaderAction::Devs;
    if (HitTest(HeaderAboutRect(), px, py)) return HeaderAction::About;
    return HeaderAction::None;
}

int NexusUI::HitZoneId(float px, float py) const {
    if (HitTest(HeaderExitRect(), px, py)) return 14;
    if (!data_.weatherCityChosen) {
        if (HitTest(CityGateConfirmRect(), px, py)) return 950;
        for (int i = 0; i < 8; ++i) {
            if (HitTest(CityGateQuickCityRect(i), px, py)) return 951 + i;
        }
        return 0;
    }
    if (HitTest(HeaderCloseRect(), px, py)) return 10;
    if (HitTest(HeaderDevsRect(), px, py)) return 11;
    if (HitTest(HeaderAboutRect(), px, py)) return 12;
    if (HitTest(HeaderMemoryRect(), px, py)) return 13;

    if (currentPage_ == AppPage::About) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        if (py >= 180.0f && py <= 724.0f) {
            if (HitTest(AboutBannerMusicRect(scrollAbout_), px, py)) return 27;
            if (HitTest(AboutBannerComboRect(scrollAbout_), px, py)) return 28;
            if (HitTest(AboutBannerGoSettingsRect(scrollAbout_), px, py)) return 29;
        }
        return 0;
    }
    if (currentPage_ == AppPage::Devs) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        return 0;
    }
    if (currentPage_ == AppPage::Memory) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(MemoryClearBtnRect(), px, py)) return 26;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        return 0;
    }
    if (currentPage_ == AppPage::NotifStats) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(MemoryClearBtnRect(), px, py)) return 26;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        for (int i = 0; i < 3; ++i) {
            if (HitTest(Rect(kContentLeft + i * 138.0f, 418.0f, 128.0f, 30.0f), px, py)) return 1310 + i;
        }
        if (py >= 460.0f && py <= kViewBottom && px >= kContentLeft && px <= kContentRight) {
            return 1320;
        }
        return 0;
    }
    if (currentPage_ == AppPage::TaskbarEditor) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(MemoryClearBtnRect(), px, py)) return 901;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        for (int i = 0; i < 5; ++i) if (HitTest(EditorPresetRect(i), px, py)) return 910 + i;
        for (int i = 0; i < 8; ++i) if (HitTest(EditorItemRect(i), px, py)) return 920 + i;
        if (HitTest(EditorRateRowRect(), px, py)) return 930;
        return 0;
    }
    if (currentPage_ == AppPage::CursorsPage) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        if (HitTest(CursorsDropZoneRect(), px, py)) return 701;
        if (HitTest(CursorsAddFolderRect(), px, py)) return 702;
        if (HitTest(CursorsAddArchiveRect(), px, py)) return 703;
        if (HitTest(CursorsResetWinRect(), px, py)) return 704;
        if (py >= kCursorsListTop && py <= kCursorsListBottom) {
            for (int i = 0; i < static_cast<int>(cursorPacks_.size()); ++i) {
                const D2D1_RECT_F card = CursorsPackCardRect(i, scrollCursors_);
                if (HitTest(CursorsPackDeleteRect(card), px, py)) return 1000 + i * 10 + 2;
                if (HitTest(CursorsPackApplyRect(card), px, py)) return 1000 + i * 10 + 1;
                if (HitTest(card, px, py)) return 1000 + i * 10;
            }
        }
        return 0;
    }
    if (currentPage_ == AppPage::SelectionPage) {
        if (HitTest(SubBackRect(), px, py)) return 20;
        if (HitTest(SubFooterBackRect(), px, py)) return 25;
        for (int i = 0; i < kColorPresetCount; ++i) if (HitTest(SelectionTileRect(i), px, py)) return 600 + i;
        if (HitTest(SelectionActionRowRect(0), px, py)) return 620;
        for (int i = 0; i < 3; ++i) if (HitTest(SelectionTabBtn(i), px, py)) return 630 + i;
        return 0;
    }

    for (int i = 0; i < 4; ++i) if (HitTest(FooterButtonRect(i), px, py)) return 30 + i;
    for (int i = 0; i < kTabCount; ++i) if (HitTest(TabRect(i), px, py)) return 40 + i;

    if (styleDropdownOpen_) {
        for (int i = 0; i < kAnimationStyleCount; ++i) {
            if (HitTest(StyleDropdownItemRect(i, scrollMain_), px, py)) return 2000 + i;
        }
        return 2099;
    }

    if (py < kViewTop || py > kViewBottom) return 0;

    if (activeTab_ == 0) {
        if (HitTest(StyleCardRect(scrollMain_), px, py)) return 50;
        for (int i = 0; i < kThemeTileCount; ++i) if (HitTest(ThemeTileRect(i, scrollMain_), px, py)) return 60 + i;
    } else if (activeTab_ == 2) {
        const D2D1_RECT_F prevR = IslandPreviewCardRect(scrollMain_);
        if (HitTest(IslandPreviewHideBtnRect(prevR), px, py)) return 1260;
        if (HitTest(IslandPreviewLineBtnRect(prevR), px, py)) return 1261;
        if (HitTest(IslandPreviewStatsBtnRect(prevR), px, py)) return 1262;
        const D2D1_RECT_F cityBar = IslandCityBarRect(scrollMain_);
        if (HitTest(IslandCitySearchBtnRect(cityBar), px, py)) return 1250;
        const D2D1_RECT_F cin = IslandCityInputRect(cityBar);
        if (HitTest(InputClearRect(cin), px, py)) return 1251;
    } else if (activeTab_ == 4) {
        for (int i = 0; i < 4; ++i) if (HitTest(FestivePresetRect(i, scrollMain_), px, py)) return 1200 + i;
    }

    std::vector<AccPlacement> aps;
    BuildTabAccordions(activeTab_, scrollMain_, accAnim_, aps);
    for (const auto& ap : aps) {
        if (HitTest(ap.header, px, py)) return 2100 + ap.id;
        if (ap.ease > 0.75f && HitTest(ap.bodyClip, px, py)) {
            for (int r = 0; r < static_cast<int>(ap.rows.size()); ++r) {
                const D2D1_RECT_F& rr = ap.rows[r];
                if (!HitTest(rr, px, py)) continue;
                if (ap.id == 1 && r == 1) {
                    if (HitTest(SoundBrowseRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 2;
                    if (HitTest(SoundPlayRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 1 && (r == 3 || r == 4)) {
                    const D2D1_RECT_F inR = InputBoxInnerRect(rr);
                    if (HitTest(InputClearRect(inR), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 2 && r == 3 && HitTest(TaskbarOsdThemeBtnRect(rr), px, py)) {
                    return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 7 && r == 10 && HitTest(FolderAddFileBtnRect(rr), px, py)) {
                    return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 7 && r == 11) {
                    if (HitTest(FolderOrganizeBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                    if (HitTest(FolderRestoreBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 2;
                }
                if (ap.id == 9 && r == 0) {
                    const D2D1_RECT_F inR = InputBoxInnerRect(rr);
                    if (HitTest(InputClearRect(inR), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 9 && r == 1) {
                    if (HitTest(WeatherSearchBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                    if (HitTest(WeatherRefreshBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 2;
                }
                if (ap.id == 11 && r == 0 && HitTest(FestivePlowCallBtnRect(rr), px, py)) {
                    return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 14 && r == 2) {
                    const D2D1_RECT_F inR = InputBoxInnerRect(rr);
                    if (HitTest(InputClearRect(inR), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                }
                if (ap.id == 14 && r == 3) {
                    if (HitTest(WeatherSearchBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                    if (HitTest(WeatherRefreshBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 2;
                }
                if (ap.id == 15) {
                    if (r == 1 || r == 2 || r == 5) {
                        if (HitTest(WeatherSearchBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                        if (HitTest(WeatherRefreshBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 2;
                    } else if (r == 3) {
                        const D2D1_RECT_F inR = PhoneSendMsgInputRect(rr);
                        if (HitTest(InputClearRect(inR), px, py)) return 3000 + ap.id * 100 + r * 10 + 1;
                        if (HitTest(PhoneSendMsgBtnRect(rr), px, py)) return 3000 + ap.id * 100 + r * 10 + 2;
                    }
                }
                return 3000 + ap.id * 100 + r * 10;
            }
        }
    }
    return 0;
}

bool NexusUI::IsPointOverInput(int x, int y) const {
    const float px = ToCanvasX(x);
    const float py = ToCanvasY(y);
    if (!data_.weatherCityChosen) {
        return HitTest(CityGateInputRect(), px, py) && !HitTest(InputClearRect(CityGateInputRect()), px, py);
    }
    if (currentPage_ != AppPage::Settings || styleDropdownOpen_) return false;
    if (py < kViewTop || py > kViewBottom) return false;
    if (activeTab_ == 2) {
        const D2D1_RECT_F cin = IslandCityInputRect(IslandCityBarRect(scrollMain_));
        if (HitTest(cin, px, py) && !HitTest(InputClearRect(cin), px, py)) return true;
    }
    std::vector<AccPlacement> aps;
    BuildTabAccordions(activeTab_, scrollMain_, accAnim_, aps);
    for (const auto& ap : aps) {
        if (ap.ease <= 0.75f || !HitTest(ap.bodyClip, px, py)) continue;
        for (int r = 0; r < static_cast<int>(ap.rows.size()); ++r) {
            const bool isInput = (ap.id == 1 && (r == 3 || r == 4)) || (ap.id == 9 && r == 0) ||
                                 (ap.id == 14 && r == 2) || (ap.id == 15 && r == 3);
            if (!isInput) continue;
            const D2D1_RECT_F inR = (ap.id == 15 && r == 3) ? PhoneSendMsgInputRect(ap.rows[r]) : InputBoxInnerRect(ap.rows[r]);
            if (HitTest(inR, px, py) && !HitTest(InputClearRect(inR), px, py)) return true;
        }
    }
    return false;
}

bool NexusUI::IsPointOverClickable(int x, int y) const {
    if (IsPointOverInput(x, y)) return false;
    return HitZoneId(ToCanvasX(x), ToCanvasY(y)) > 0;
}

void NexusUI::Repaint() {
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void NexusUI::MarkDirty() {
    dirty_ = true;
    statusText_ = L"Есть изменения";
}

float NexusUI::MaxScrollForCursors() const {
    const float listH = kCursorsListBottom - kCursorsListTop;
    const float contentH = 8.0f + static_cast<float>(cursorPacks_.size()) * kCursorsListStep;
    return std::max(0.0f, contentH - listH);
}

float NexusUI::MaxScrollForAbout() const {
    return std::max(0.0f, 1360.0f - (724.0f - 180.0f));
}

float NexusUI::MaxScrollForFestive() const {
    return MaxScrollForTab(4);
}

float NexusUI::MaxScrollForNotifStats() const {
    int count = 0;
    for (const auto& e : notifStats_.recent) {
        if (notifFilterMode_ == 1 && e.origin != L"Телефон") continue;
        if (notifFilterMode_ == 2 && e.origin != L"ПК") continue;
        ++count;
    }
    const float listH = kViewBottom - 462.0f;
    const float contentH = 4.0f + static_cast<float>(count) * 62.0f;
    return std::max(0.0f, contentH - listH);
}

void NexusUI::ClampScroll() {
    const float maxM = MaxScrollForTab(activeTab_);
    scrollMainTarget_ = std::clamp(scrollMainTarget_, 0.0f, maxM);
    scrollMain_ = std::clamp(scrollMain_, 0.0f, maxM);

    const float maxS = MaxScrollForCursors();
    scrollCursorsTarget_ = std::clamp(scrollCursorsTarget_, 0.0f, maxS);
    scrollCursors_ = std::clamp(scrollCursors_, 0.0f, maxS);

    const float maxA = MaxScrollForAbout();
    scrollAboutTarget_ = std::clamp(scrollAboutTarget_, 0.0f, maxA);
    scrollAbout_ = std::clamp(scrollAbout_, 0.0f, maxA);

    const float maxN = MaxScrollForNotifStats();
    scrollNotifStatsTarget_ = std::clamp(scrollNotifStatsTarget_, 0.0f, maxN);
    scrollNotifStats_ = std::clamp(scrollNotifStats_, 0.0f, maxN);
}

void NexusUI::ClearFocus() {
    if (focusedInput_ >= 0) {
        focusedInput_ = -1;
        inputAllSelected_ = false;
        Repaint();
    }
}

std::wstring* NexusUI::FocusedStringPtr() {
    if (focusedInput_ == 0) return &data_.blacklist;
    if (focusedInput_ == 1) return &data_.pinnedWindows;
    if (focusedInput_ == 2) return &data_.weatherSearchQuery;
    if (focusedInput_ == 3) return &data_.phonePairCode;
    if (focusedInput_ == 4) return &data_.phoneSendText;
    return nullptr;
}

const std::wstring* NexusUI::FocusedStringPtr() const {
    if (focusedInput_ == 0) return &data_.blacklist;
    if (focusedInput_ == 1) return &data_.pinnedWindows;
    if (focusedInput_ == 2) return &data_.weatherSearchQuery;
    if (focusedInput_ == 3) return &data_.phonePairCode;
    if (focusedInput_ == 4) return &data_.phoneSendText;
    return nullptr;
}

bool NexusUI::EnsureTextFormats() {
    if (!dwriteFactory_) return false;
    static int s_builtThemeId = -1;
    static int s_builtFontMode = -1;
    const int curFontMode = std::clamp(data_.uiFontMode, 0, 2);
    NexusTheme::g_uiFontMode.store(curFontMode, std::memory_order_relaxed);
    if (s_builtThemeId != data_.themeId || s_builtFontMode != curFontMode) {
        ReleaseTextFormats();
    }
    if (logoFormat_ && titleFormat_ && subtitleFormat_ &&
        pillFormat_ && tabFormat_ && buttonFormat_ && wrapFormat_) {
        return true;
    }

    IDWriteFontCollection* fontColl = nullptr;
    const wchar_t* face = NexusTheme::ResolveUiFontFace(curFontMode, data_.themeId, dwriteFactory_, L"Segoe UI", &fontColl);
    const bool dot = (fontColl != nullptr);
    auto create = [this, face, fontColl](float size, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out,
                                         DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_NO_WRAP) -> bool {
        if (*out) return true;
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            face, fontColl, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"ru-RU", out);
        if (FAILED(hr) || !*out) { *out = nullptr; return false; }
        (*out)->SetTextAlignment(wrap == DWRITE_WORD_WRAPPING_WRAP
                                     ? DWRITE_TEXT_ALIGNMENT_LEADING
                                     : DWRITE_TEXT_ALIGNMENT_CENTER);
        (*out)->SetParagraphAlignment(wrap == DWRITE_WORD_WRAPPING_WRAP
                                          ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR
                                          : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        (*out)->SetWordWrapping(wrap);
        return true;
    };

    const bool ok =
        create(dot ? 20.5f : 24.0f, DWRITE_FONT_WEIGHT_BOLD, &logoFormat_) &&
        create(dot ? 21.5f : 25.0f, DWRITE_FONT_WEIGHT_BOLD, &titleFormat_) &&
        create(dot ? 11.2f : 12.8f, DWRITE_FONT_WEIGHT_MEDIUM, &subtitleFormat_) &&
        create(dot ? 12.2f : 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &pillFormat_) &&
        create(dot ? 13.2f : 15.0f, DWRITE_FONT_WEIGHT_BOLD, &tabFormat_) &&
        create(dot ? 12.8f : 14.5f, DWRITE_FONT_WEIGHT_BOLD, &buttonFormat_) &&
        create(dot ? 11.8f : 13.4f, DWRITE_FONT_WEIGHT_MEDIUM, &wrapFormat_, DWRITE_WORD_WRAPPING_WRAP);

    if (!ok) {
        ReleaseTextFormats();
    } else {
        s_builtThemeId = data_.themeId;
        s_builtFontMode = curFontMode;
    }
    return ok;
}

void NexusUI::ReleaseTextFormats() {
    auto release = [](IDWriteTextFormat*& f) { if (f) { f->Release(); f = nullptr; } };
    release(logoFormat_);
    release(titleFormat_);
    release(subtitleFormat_);
    release(pillFormat_);
    release(tabFormat_);
    release(buttonFormat_);
    release(wrapFormat_);
}

void NexusUI::FillRound(const D2D1_RECT_F& rect, float radius, const D2D1_COLOR_F& color) {
    if (!renderTarget_ || !brush_) return;
    brush_->SetColor(color);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_);
}

void NexusUI::StrokeRound(const D2D1_RECT_F& rect, float radius, const D2D1_COLOR_F& color,
                          float width, ID2D1StrokeStyle* style) {
    if (!renderTarget_ || !brush_) return;
    brush_->SetColor(color);
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_, width, style);
}

void NexusUI::DrawGlassCard(const D2D1_RECT_F& rect, float radius, bool hovered, bool active) {
    const bool glassBg = data_.glassUiBackdrop && (data_.themeId != 2) && (data_.themeId != 10);
    const D2D1_COLOR_F bg = hovered ? theme_.rowHover : theme_.row;
    const float fillA = glassBg ? (hovered ? 0.78f : (active ? 0.74f : 0.64f)) : 0.94f;
    FillRound(rect, radius, NexusTheme::WithA(bg, fillA));

    // Specular liquid glass top highlight sheen
    if (brush_ && rect.right - rect.left > radius * 2.4f && rect.bottom - rect.top > 18.0f) {
        const float rimA = (theme_.id && wcscmp(theme_.id, L"light") == 0) ? 0.55f : (hovered ? 0.22f : 0.13f);
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, rimA));
        renderTarget_->DrawLine(
            D2D1::Point2F(rect.left + radius * 0.75f, rect.top + 1.0f),
            D2D1::Point2F(rect.right - radius * 0.75f, rect.top + 1.0f),
            brush_, 1.0f);
    }

    StrokeRound(rect, radius,
                active ? theme_.accent : (hovered ? NexusTheme::WithA(theme_.accent, 0.52f) : theme_.border),
                active ? 1.4f : 1.0f);
}

void NexusUI::DrawAccordionShell(const D2D1_RECT_F& headerRc, const wchar_t* title,
                                  const wchar_t* subtitle, float open01,
                                  bool hovered, float bodyH) {
    const float ease = SmoothStep01(open01);
    const D2D1_RECT_F shellRc = D2D1::RectF(headerRc.left, headerRc.top,
                                            headerRc.right, headerRc.bottom + bodyH * ease);
    const bool expanded = ease > 0.02f;
    DrawGlassCard(shellRc, 14.0f, hovered && !expanded, false);

    // Header hover highlight band when expanded
    if (expanded && hovered) {
        const D2D1_RECT_F topBand = D2D1::RectF(headerRc.left + 1.0f, headerRc.top + 1.0f,
                                                headerRc.right - 1.0f, headerRc.bottom - 1.0f);
        FillRound(topBand, 13.0f, NexusTheme::WithA(theme_.rowHover, 0.42f));
    }

    DrawLabel(title, D2D1::RectF(headerRc.left + 20.0f, headerRc.top + 9.0f,
                                 headerRc.right - 64.0f, headerRc.top + 33.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (subtitle && *subtitle) {
        DrawLabel(subtitle, D2D1::RectF(headerRc.left + 20.0f, headerRc.top + 32.0f,
                                        headerRc.right - 64.0f, headerRc.bottom - 7.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    // Smoothly rotating chevron (v -> ^) matching Windows 11 Settings style
    const float cx = headerRc.right - 28.0f;
    const float cy = (headerRc.top + headerRc.bottom) * 0.5f;
    const float armY = cy + (-3.0f + 6.0f * ease);
    const float tipY = cy + (3.0f - 6.0f * ease);
    brush_->SetColor(hovered ? theme_.accent : theme_.muted);
    renderTarget_->DrawLine(D2D1::Point2F(cx - 5.5f, armY), D2D1::Point2F(cx, tipY), brush_, 1.7f);
    renderTarget_->DrawLine(D2D1::Point2F(cx, tipY), D2D1::Point2F(cx + 5.5f, armY), brush_, 1.7f);

    if (expanded) {
        brush_->SetColor(NexusTheme::WithA(theme_.border, std::min(1.0f, ease * 1.15f)));
        renderTarget_->DrawLine(D2D1::Point2F(headerRc.left + 1.0f, headerRc.bottom),
                                D2D1::Point2F(headerRc.right - 1.0f, headerRc.bottom), brush_, 1.0f);
    }
}

void NexusUI::DrawSubToggleRow(const D2D1_RECT_F& rowRc, const wchar_t* title,
                               const wchar_t* sub, bool on, float anim01,
                               bool hovered, bool topHairline, float extraRightPad) {
    if (!brush_) return;
    if (topHairline) {
        brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
        renderTarget_->DrawLine(D2D1::Point2F(rowRc.left + 16.0f, rowRc.top),
                                D2D1::Point2F(rowRc.right - 16.0f, rowRc.top), brush_, 1.0f);
    }
    if (hovered) {
        brush_->SetColor(NexusTheme::WithA(theme_.rowHover, 0.52f));
        renderTarget_->FillRectangle(D2D1::RectF(rowRc.left + 2.0f, rowRc.top + 1.0f,
                                                 rowRc.right - 2.0f, rowRc.bottom - 1.0f), brush_);
    }

    const float textRight = rowRc.right - 150.0f - extraRightPad;
    if (sub && *sub) {
        const float mid = rowRc.top + (rowRc.bottom - rowRc.top) * 0.48f;
        DrawLabel(title, D2D1::RectF(rowRc.left + 24.0f, rowRc.top + 5.0f, textRight, mid + 2.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(sub, D2D1::RectF(rowRc.left + 24.0f, mid, textRight, rowRc.bottom - 4.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        DrawLabel(title, D2D1::RectF(rowRc.left + 24.0f, rowRc.top + 3.0f, textRight, rowRc.bottom - 3.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    DrawLabel(on ? L"Вкл." : L"Откл.",
              D2D1::RectF(rowRc.right - 124.0f, rowRc.top, rowRc.right - 74.0f, rowRc.bottom),
              subtitleFormat_, on ? theme_.text : theme_.muted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    const float rowH = rowRc.bottom - rowRc.top;
    const D2D1_RECT_F toggle = D2D1::RectF(rowRc.right - 66.0f, rowRc.top + (rowH - 24.0f) * 0.5f,
                                           rowRc.right - 20.0f, rowRc.top + (rowH - 24.0f) * 0.5f + 24.0f);
    DrawToggleControl(toggle, on, anim01);
}

void NexusUI::DrawSubPillRow(const D2D1_RECT_F& rowRc, const wchar_t* title,
                             const wchar_t* sub, const std::wstring& pillText,
                             bool hovered, bool topHairline, float extraRightPad) {
    if (!brush_) return;
    if (topHairline) {
        brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
        renderTarget_->DrawLine(D2D1::Point2F(rowRc.left + 16.0f, rowRc.top),
                                D2D1::Point2F(rowRc.right - 16.0f, rowRc.top), brush_, 1.0f);
    }
    if (hovered) {
        brush_->SetColor(NexusTheme::WithA(theme_.rowHover, 0.52f));
        renderTarget_->FillRectangle(D2D1::RectF(rowRc.left + 2.0f, rowRc.top + 1.0f,
                                                 rowRc.right - 2.0f, rowRc.bottom - 1.0f), brush_);
    }

    const float textRight = rowRc.right - 226.0f - extraRightPad;
    if (sub && *sub) {
        const float mid = rowRc.top + (rowRc.bottom - rowRc.top) * 0.48f;
        DrawLabel(title, D2D1::RectF(rowRc.left + 24.0f, rowRc.top + 5.0f, textRight, mid + 2.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(sub, D2D1::RectF(rowRc.left + 24.0f, mid, textRight, rowRc.bottom - 4.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        DrawLabel(title, D2D1::RectF(rowRc.left + 24.0f, rowRc.top + 3.0f, textRight, rowRc.bottom - 3.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    const D2D1_RECT_F pill = RowPillRect(rowRc);
    FillRound(pill, 9.0f, theme_.inputBg);
    StrokeRound(pill, 9.0f, hovered ? theme_.accent : theme_.border, 1.0f);
    DrawLabel(pillText.c_str(), pill, subtitleFormat_, theme_.text);
}

void NexusUI::DrawSubSliderRow(const D2D1_RECT_F& rowRc, const wchar_t* title,
                               const wchar_t* sub, int value, int minVal, int maxVal,
                               const wchar_t* suffix, bool hovered, bool topHairline) {
    if (topHairline) {
        brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
        renderTarget_->DrawLine(D2D1::Point2F(rowRc.left + 16.0f, rowRc.top),
                                D2D1::Point2F(rowRc.right - 16.0f, rowRc.top), brush_, 1.0f);
    }
    if (hovered) {
        brush_->SetColor(NexusTheme::WithA(theme_.rowHover, 0.52f));
        renderTarget_->FillRectangle(D2D1::RectF(rowRc.left + 2.0f, rowRc.top + 1.0f,
                                                 rowRc.right - 2.0f, rowRc.bottom - 1.0f), brush_);
    }

    if (sub && *sub) {
        const float mid = rowRc.top + (rowRc.bottom - rowRc.top) * 0.48f;
        DrawLabel(title, D2D1::RectF(rowRc.left + 24.0f, rowRc.top + 5.0f, rowRc.right - 368.0f, mid + 2.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(sub, D2D1::RectF(rowRc.left + 24.0f, mid, rowRc.right - 368.0f, rowRc.bottom - 4.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        DrawLabel(title, D2D1::RectF(rowRc.left + 24.0f, rowRc.top + 3.0f, rowRc.right - 368.0f, rowRc.bottom - 3.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    const int clamped = std::clamp(value, minVal, maxVal);
    const float span = static_cast<float>(std::max(1, maxVal - minVal));
    const float t = static_cast<float>(clamped - minVal) / span;
    const D2D1_RECT_F trackHit = SoundVolTrackRect(rowRc);
    const float trackCy = (trackHit.top + trackHit.bottom) * 0.5f;
    const float trackH = 5.5f;
    const D2D1_RECT_F trackBar = D2D1::RectF(trackHit.left, trackCy - trackH * 0.5f,
                                             trackHit.right, trackCy + trackH * 0.5f);
    const float knobX = trackHit.left + (trackHit.right - trackHit.left) * t;

    FillRound(trackBar, 3.0f, theme_.toggleOff);
    if (t > 0.0f) {
        FillRound(D2D1::RectF(trackBar.left, trackBar.top, knobX, trackBar.bottom), 3.0f, theme_.accent);
    }

    const bool isDrag = (draggingSlider_ != 0);
    const float knobR = (hovered || isDrag) ? 8.5f : 7.0f;
    if (hovered || isDrag) {
        brush_->SetColor(NexusTheme::WithA(theme_.accent, 0.26f));
        renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, trackCy), knobR + 3.5f, knobR + 3.5f), brush_);
    }
    brush_->SetColor(theme_.toggleKnob);
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, trackCy), knobR, knobR), brush_);
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, trackCy), knobR, knobR), brush_, 1.6f);

    const D2D1_RECT_F valRect = SoundVolValueRect(rowRc);
    FillRound(valRect, 8.0f, theme_.inputBg);
    StrokeRound(valRect, 8.0f, (hovered || isDrag) ? theme_.accent : theme_.border, 1.0f);
    wchar_t buf[24]{};
    swprintf_s(buf, L"%d%s", clamped, suffix ? suffix : L"%");
    DrawLabel(buf, valRect, subtitleFormat_, theme_.text);
}

void NexusUI::DrawBackgroundGlows() {
    if (!renderTarget_) return;
    if (theme_.id && wcscmp(theme_.id, L"nothing") == 0 && brush_) {
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.045f));
        for (float gx = 16.0f; gx < kCanvasW; gx += 24.0f) {
            for (float gy = kHeaderH + 14.0f; gy < kCanvasH - 12.0f; gy += 24.0f) {
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx, gy), 1.05f, 1.05f), brush_);
            }
        }
        EnsureGlowBrushes();
        if (glowBrushA_) {
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kCanvasW * 0.86f, kCanvasH * 0.22f), 260.0f, 220.0f), glowBrushA_);
        }
        return;
    }
    EnsureGlowBrushes();
    if (glowBrushA_) {
        renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kCanvasW * 0.16f, kCanvasH * 0.18f), 380.0f, 320.0f), glowBrushA_);
    }
    if (glowBrushB_) {
        renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kCanvasW * 0.84f, kCanvasH * 0.80f), 360.0f, 300.0f), glowBrushB_);
    }
}

void NexusUI::DrawLabel(const wchar_t* text, const D2D1_RECT_F& rect, IDWriteTextFormat* format,
                        const D2D1_COLOR_F& color, DWRITE_TEXT_ALIGNMENT align) {
    if (!renderTarget_ || !brush_ || !format || !text) return;
    format->SetTextAlignment(align);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    brush_->SetColor(color);
    renderTarget_->DrawTextW(text, static_cast<UINT32>(wcslen(text)), format, rect, brush_,
                             D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float NexusUI::MeasureTextWidth(const std::wstring& text, IDWriteTextFormat* format) const {
    if (!dwriteFactory_ || !format || text.empty()) return 0.0f;
    IDWriteTextLayout* layout = nullptr;
    float width = 0.0f;
    if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, 4096.0f, 100.0f, &layout)) && layout) {
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(layout->GetMetrics(&m))) width = m.widthIncludingTrailingWhitespace;
        layout->Release();
    }
    return width;
}

void NexusUI::DrawToggleControl(const D2D1_RECT_F& rect, bool on, float anim01) {
    const float a = std::clamp(anim01, 0.0f, 1.0f);
    const float height = rect.bottom - rect.top;
    const D2D1_COLOR_F track = NexusTheme::Lerp(theme_.toggleOff, theme_.accent, a);
    FillRound(rect, height * 0.5f, track);
    StrokeRound(rect, height * 0.5f,
                on ? NexusTheme::WithA(D2D1::ColorF(1,1,1), 0.25f) : theme_.border, 1.0f);

    const float lum = track.r * 0.299f + track.g * 0.587f + track.b * 0.114f;
    const D2D1_COLOR_F knobColor = (a > 0.5f)
        ? ((lum > 0.58f) ? NexusTheme::C255(16, 18, 22) : NexusTheme::C255(252, 253, 255))
        : theme_.toggleKnob;

    const float pad = 3.0f;
    const float knobD = height - pad * 2.0f;
    const float knobR = knobD * 0.5f;
    const float cx = rect.left + pad + knobR + (rect.right - rect.left - pad * 2.0f - knobD) * a;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    brush_->SetColor(knobColor);
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), knobR, knobR), brush_);
}

void NexusUI::DrawToggleRow(const D2D1_RECT_F& card, const wchar_t* title,
                            const wchar_t* description, bool on, float anim01, bool hovered) {
    DrawGlassCard(card, 14.0f, hovered);

    if (description && *description) {
        const float mid = card.top + (card.bottom - card.top) * 0.46f;
        DrawLabel(title, D2D1::RectF(card.left + 20.0f, card.top + 6.0f, card.right - 135.0f, mid + 3.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(description, D2D1::RectF(card.left + 20.0f, mid, card.right - 135.0f, card.bottom - 5.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        DrawLabel(title, D2D1::RectF(card.left + 20.0f, card.top + 4.0f, card.right - 135.0f, card.bottom - 4.0f),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    const float rowH = card.bottom - card.top;
    const D2D1_RECT_F toggle = D2D1::RectF(card.right - 68.0f, card.top + (rowH - 26.0f) * 0.5f,
                                           card.right - 20.0f, card.top + (rowH - 26.0f) * 0.5f + 26.0f);
    DrawToggleControl(toggle, on, anim01);
}

void NexusUI::DrawPillRow(const D2D1_RECT_F& card, const wchar_t* title,
                          const wchar_t* description, const std::wstring& pillText,
                          bool hovered) {
    DrawGlassCard(card, 14.0f, hovered);

    DrawLabel(title, D2D1::RectF(card.left + 20.0f, card.top + 6.0f, card.right - 230.0f, card.top + 31.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (description && *description) {
        DrawLabel(description, D2D1::RectF(card.left + 20.0f, card.top + 29.0f, card.right - 230.0f, card.bottom - 5.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    const D2D1_RECT_F pill = RowPillRect(card);
    FillRound(pill, 10.0f, theme_.inputBg);
    StrokeRound(pill, 10.0f, hovered ? theme_.accent : theme_.border, 1.0f);
    DrawLabel(pillText.c_str(), pill, subtitleFormat_, theme_.text);
}

void NexusUI::DrawSoundRow(const D2D1_RECT_F& card, const wchar_t* title,
                           const wchar_t* description, const std::wstring& soundLabel,
                           bool hovered) {
    if (hovered) {
        brush_->SetColor(NexusTheme::WithA(theme_.rowHover, 0.52f));
        renderTarget_->FillRectangle(D2D1::RectF(card.left + 2.0f, card.top + 1.0f,
                                                 card.right - 2.0f, card.bottom - 1.0f), brush_);
    }
    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
    renderTarget_->DrawLine(D2D1::Point2F(card.left + 16.0f, card.top),
                            D2D1::Point2F(card.right - 16.0f, card.top), brush_, 1.0f);

    DrawLabel(title, D2D1::RectF(card.left + 24.0f, card.top + 5.0f, card.right - 410.0f, card.top + 29.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (description && *description) {
        DrawLabel(description, D2D1::RectF(card.left + 24.0f, card.top + 27.0f, card.right - 410.0f, card.bottom - 4.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    const D2D1_RECT_F cycR = SoundCycleRect(card);
    const D2D1_RECT_F playR = SoundPlayRect(card);
    const D2D1_RECT_F brwR = SoundBrowseRect(card);

    const bool hovCyc = HitTest(cycR, hoverX_, hoverY_);
    const bool hovPlay = HitTest(playR, hoverX_, hoverY_);
    const bool hovBrw = HitTest(brwR, hoverX_, hoverY_);

    FillRound(cycR, 9.0f, theme_.inputBg);
    StrokeRound(cycR, 9.0f, hovCyc ? theme_.accent : theme_.border, 1.0f);
    DrawLabel((soundLabel + L"  \u25BE").c_str(), cycR, subtitleFormat_, theme_.text);

    FillRound(playR, 9.0f, hovPlay ? theme_.accent : theme_.panel);
    StrokeRound(playR, 9.0f, hovPlay ? theme_.accent : theme_.border, 1.0f);
    DrawLabel(L"\u25B6", playR, pillFormat_, hovPlay ? theme_.accentText : theme_.text);

    FillRound(brwR, 9.0f, hovBrw ? theme_.rowHover : theme_.panel);
    StrokeRound(brwR, 9.0f, hovBrw ? theme_.accent : theme_.border, 1.0f);
    DrawLabel(L"Свой .wav...", brwR, subtitleFormat_, theme_.text);
}

void NexusUI::DrawRangeSliderRow(const D2D1_RECT_F& card, const wchar_t* title,
                                 const wchar_t* description, int value, int minVal, int maxVal,
                                 const wchar_t* suffix, bool hovered) {
    DrawGlassCard(card, 14.0f, hovered || (draggingSlider_ != 0));
    DrawSubSliderRow(card, title, description, value, minVal, maxVal, suffix, hovered, false);
}

void NexusUI::DrawVolumeSliderRow(const D2D1_RECT_F& card, const wchar_t* title,
                                  const wchar_t* description, int volumePct, bool hovered) {
    DrawRangeSliderRow(card, title, description, volumePct, 0, 100, L"%", hovered);
}

void NexusUI::DrawInputRow(const D2D1_RECT_F& card, const wchar_t* title,
                           const wchar_t* placeholder, const std::wstring& value,
                           bool focused) {
    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
    renderTarget_->DrawLine(D2D1::Point2F(card.left + 16.0f, card.top),
                            D2D1::Point2F(card.right - 16.0f, card.top), brush_, 1.0f);

    DrawLabel(title, D2D1::RectF(card.left + 24.0f, card.top + 5.0f, card.right - 24.0f, card.top + 28.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F input = InputBoxInnerRect(card);
    FillRound(input, 9.0f, theme_.inputBg);
    StrokeRound(input, 9.0f, focused ? theme_.accent : theme_.border, focused ? 1.5f : 1.0f);

    const bool empty = value.empty();
    const D2D1_RECT_F clearR = InputClearRect(input);
    const float textRight = empty ? (input.right - 14.0f) : (clearR.left - 6.0f);
    const D2D1_RECT_F textRect = D2D1::RectF(input.left + 14.0f, input.top + 2.0f, textRight, input.bottom - 2.0f);

    if (focused && inputAllSelected_ && !empty) {
        float w = std::min(MeasureTextWidth(value, buttonFormat_), textRect.right - textRect.left);
        FillRound(D2D1::RectF(textRect.left - 2.0f, input.top + 7.0f, textRect.left + w + 2.0f, input.bottom - 7.0f),
                  4.0f, NexusTheme::WithA(theme_.accent, 0.35f));
    }

    const wchar_t* shown = empty ? placeholder : value.c_str();
    DrawLabel(shown, textRect, buttonFormat_, empty ? theme_.muted : theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    if (focused && !inputAllSelected_ && ((GetTickCount64() / 500ULL) % 2ULL) == 0ULL) {
        float textWidth = empty ? 0.0f : MeasureTextWidth(value, buttonFormat_);
        const float maxWidth = (textRect.right - textRect.left);
        if (textWidth > maxWidth) textWidth = maxWidth;
        const float caretX = textRect.left + textWidth;
        brush_->SetColor(theme_.text);
        renderTarget_->FillRectangle(
            D2D1::RectF(caretX, input.top + 9.0f, caretX + 2.0f, input.bottom - 9.0f), brush_);
    }

    if (!empty) {
        const bool hovClr = HitTest(clearR, hoverX_, hoverY_);
        FillRound(clearR, 7.0f, hovClr ? NexusTheme::WithA(theme_.danger, 0.85f) : NexusTheme::WithA(theme_.panel2, 0.85f));
        DrawLabel(L"×", clearR, pillFormat_, hovClr ? theme_.dangerText : theme_.muted);
    }
}

void NexusUI::DrawActionRow(const D2D1_RECT_F& card, const wchar_t* title,
                            const wchar_t* description, const wchar_t* buttonText,
                            bool hovered, bool accent) {
    DrawGlassCard(card, 14.0f, hovered);

    DrawLabel(title, D2D1::RectF(card.left + 20.0f, card.top + 7.0f, card.right - 220.0f, card.top + 32.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (description && *description) {
        DrawLabel(description, D2D1::RectF(card.left + 20.0f, card.top + 30.0f, card.right - 220.0f, card.bottom - 5.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    const D2D1_RECT_F btn = RowPillRect(card, 168.0f);
    const D2D1_COLOR_F btnBg = accent ? theme_.accent : (hovered ? theme_.rowHover : theme_.panel2);
    const D2D1_COLOR_F btnFg = accent ? theme_.accentText : theme_.text;
    FillRound(btn, 10.0f, btnBg);
    StrokeRound(btn, 10.0f, accent ? theme_.accent : (hovered ? theme_.accent : theme_.border), 1.0f);
    DrawLabel(buttonText, btn, subtitleFormat_, btnFg);
}

void NexusUI::DrawAnimationStyleBlock() {
    const D2D1_RECT_F card = StyleCardRect(scrollMain_);
    if (card.bottom < kViewTop || card.top > kViewBottom) return;
    const bool hov = HitTest(card, hoverX_, hoverY_);
    DrawGlassCard(card, 14.0f, hov, styleDropdownOpen_);

    DrawLabel(L"Стиль 3D-анимации Alt+Tab",
              D2D1::RectF(card.left + 20.0f, card.top + 8.0f, card.left + 580.0f, card.top + 32.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Выберите раскладку и 3D-анимацию карточек (18 режимов)",
              D2D1::RectF(card.left + 20.0f, card.top + 30.0f, card.left + 580.0f, card.bottom - 5.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F value = StyleValueRect(scrollMain_);
    FillRound(value, 10.0f, theme_.inputBg);
    StrokeRound(value, 10.0f, styleDropdownOpen_ ? theme_.accent : theme_.border, styleDropdownOpen_ ? 1.5f : 1.0f);

    std::wstring shown = std::wstring(AnimationStyleName()) + L"   \u25BE";
    DrawLabel(shown.c_str(),
              D2D1::RectF(value.left + 14.0f, value.top + 2.0f, value.right - 14.0f, value.bottom - 2.0f),
              buttonFormat_, styleDropdownOpen_ ? theme_.accent : theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
}

void NexusUI::DrawAnimationStyleDropdown() {
    const D2D1_RECT_F panel = StyleDropdownRect(scrollMain_);
    FillRound(panel, 14.0f, NexusTheme::WithA(theme_.liquidGlass ? NexusTheme::C255(28,34,48) : theme_.panel2, 0.98f));
    StrokeRound(panel, 14.0f, NexusTheme::WithA(theme_.accent, 0.65f), 1.0f);

    for (int i = 0; i < kAnimationStyleCount; ++i) {
        const D2D1_RECT_F item = StyleDropdownItemRect(i, scrollMain_);
        const bool selected = (i == data_.animationStyle);
        const bool hovered = (i == styleDropdownHover_);

        if (selected) {
            FillRound(item, 10.0f, NexusTheme::WithA(theme_.accent, 0.22f));
            StrokeRound(item, 10.0f, NexusTheme::WithA(theme_.accent, 0.65f), 1.0f);
        } else if (hovered) {
            FillRound(item, 10.0f, NexusTheme::WithA(theme_.rowHover, 0.85f));
        }

        DrawLabel(AnimationStyleNameAt(i),
                  D2D1::RectF(item.left + 12.0f, item.top + 1.0f, item.right - 8.0f, item.bottom - 1.0f),
                  buttonFormat_, selected ? theme_.accent : theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    }
}

void NexusUI::DrawAppearanceTab() {
    DrawTabContent();
}
void NexusUI::DrawBehaviorTab() {
    DrawTabContent();
}
void NexusUI::DrawTaskbarTab() {
    DrawTabContent();
}

void NexusUI::DrawTaskbarEditorUI() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    FillRound(backR, 12.0f, hovBack ? theme_.rowHover : theme_.panel2);
    StrokeRound(backR, 12.0f, hovBack ? theme_.accent : theme_.border, 1.0f);
    DrawLabel(L"\u2190 Панель задач", backR, pillFormat_, theme_.text);

    DrawLabel(L"Редактор виджета ПК",
              Rect(198.0f, 118.0f, 520.0f, 28.0f), titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Оставьте только нужное (например, RAM и температуру проца) или выберите готовый пресет",
              Rect(198.0f, 145.0f, 730.0f, 20.0f), subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    // 1. Live mock preview of the taskbar widget
    const D2D1_RECT_F prevR = EditorPreviewRect();
    DrawGlassCard(prevR, 14.0f, false, true);
    DrawLabel(L"Предпросмотр:",
              Rect(prevR.left + 20.0f, prevR.top + 8.0f, 130.0f, 40.0f),
              pillFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    std::vector<std::wstring> parts;
    if (data_.taskbarShowCpuPct) parts.push_back(L"CPU 7%");
    if (data_.taskbarShowCpuTemp) parts.push_back(L"CPU 42°");
    if (data_.taskbarShowGpuPct) parts.push_back(L"GPU 0%");
    if (data_.taskbarShowGpuTemp) parts.push_back(L"GPU 48°");
    if (data_.taskbarShowRam) {
        if (data_.taskbarRamFormat == L"used_total") parts.push_back(L"RAM 5.5/16 GB");
        else if (data_.taskbarRamFormat == L"pct") parts.push_back(L"RAM 35%");
        else parts.push_back(L"RAM 5.5 GB");
    }
    if (data_.taskbarShowMaxTemp && !data_.taskbarShowCpuTemp && !data_.taskbarShowGpuTemp) {
        parts.push_back(L"t° 48°");
    }
    if (data_.taskbarShowBatteriesInSpecs) parts.push_back(L"Мышь 66%");
    if (parts.empty()) parts.push_back(L"RAM 5.5 GB   t° 42°");

    float pxCur = prevR.left + 158.0f;
    for (const auto& s : parts) {
        float w = MeasureTextWidth(s, pillFormat_) + 26.0f;
        if (pxCur + w > prevR.right - 16.0f) break;
        const D2D1_RECT_F chip = Rect(pxCur, prevR.top + 11.0f, w, 34.0f);
        FillRound(chip, 10.0f, NexusTheme::WithA(theme_.accent, 0.16f));
        StrokeRound(chip, 10.0f, NexusTheme::WithA(theme_.accent, 0.45f), 1.0f);
        DrawLabel(s.c_str(), chip, pillFormat_, theme_.text);
        pxCur += w + 10.0f;
    }

    // 2. Preset pills
    for (int i = 0; i < 5; ++i) {
        const D2D1_RECT_F pr = EditorPresetRect(i);
        const bool active = (_wcsicmp(kSpecPresets[i].key, data_.taskbarSpecPreset.c_str()) == 0);
        const bool hov = HitTest(pr, hoverX_, hoverY_);
        DrawGlassCard(pr, 12.0f, hov, active);
        DrawLabel(kSpecPresets[i].title, Rect(pr.left + 8.0f, pr.top + 4.0f, pr.right - pr.left - 16.0f, 18.0f),
                  pillFormat_, active ? theme_.accent : theme_.text);
        DrawLabel(kSpecPresets[i].sub, Rect(pr.left + 8.0f, pr.top + 21.0f, pr.right - pr.left - 16.0f, 16.0f),
                  subtitleFormat_, theme_.muted);
    }

    // 3. 2x4 Grid of metric toggles + RAM format
    auto itemHov = [&](int i) { return HitTest(EditorItemRect(i), hoverX_, hoverY_); };
    DrawToggleRow(EditorItemRect(0), L"Загрузка процессора (CPU %)", nullptr, data_.taskbarShowCpuPct, toggleAnim_[13], itemHov(0));
    DrawToggleRow(EditorItemRect(1), L"Оперативная память (RAM)", nullptr, data_.taskbarShowRam, toggleAnim_[17], itemHov(1));
    DrawToggleRow(EditorItemRect(2), L"Температура проца (CPU °C)", nullptr, data_.taskbarShowCpuTemp, toggleAnim_[14], itemHov(2));
    DrawToggleRow(EditorItemRect(3), L"Общая температура (макс. °C)", nullptr, data_.taskbarShowMaxTemp, toggleAnim_[18], itemHov(3));
    DrawToggleRow(EditorItemRect(4), L"Загрузка видеокарты (GPU %)", nullptr, data_.taskbarShowGpuPct, toggleAnim_[15], itemHov(4));
    DrawToggleRow(EditorItemRect(5), L"Батареи устройств рядом", nullptr, data_.taskbarShowBatteriesInSpecs, toggleAnim_[19], itemHov(5));
    DrawToggleRow(EditorItemRect(6), L"Температура видеокарты (GPU °C)", nullptr, data_.taskbarShowGpuTemp, toggleAnim_[16], itemHov(6));

    std::wstring ramLbl = L"5.5 GB";
    if (data_.taskbarRamFormat == L"used_total") ramLbl = L"5.5/16 GB";
    else if (data_.taskbarRamFormat == L"pct") ramLbl = L"Проценты";
    DrawPillRow(EditorItemRect(7), L"Формат памяти (RAM)", nullptr, ramLbl, itemHov(7));

    // 4. Optimization / Polling rate row
    const wchar_t* rateLbl = (data_.taskbarSpecsRate == 0) ? L"Эконом (2.0 с)"
                           : (data_.taskbarSpecsRate == 2 ? L"Быстрый (0.5 с)" : L"Обычный (1.0 с)");
    DrawPillRow(EditorRateRowRect(), L"Оптимизация и частота обновления",
                L"Отключённые датчики (GPU/темп) не опрашиваются лишний раз, экономя CPU и память",
                rateLbl, HitTest(EditorRateRowRect(), hoverX_, hoverY_));

    // 5. Hint strip
    const D2D1_RECT_F hintR = EditorHintRowRect();
    DrawGlassCard(hintR, 14.0f, false);
    DrawLabel(L"Совет: клик ЛКМ по виджету на панели задач переключает Батареи ↔ Спеки ПК, а ПКМ сразу открывает этот редактор.",
              Rect(hintR.left + 20.0f, hintR.top + 4.0f, hintR.right - hintR.left - 40.0f, 44.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
}

void NexusUI::DrawIslandPreviewCard(const D2D1_RECT_F& card) {
    DrawGlassCard(card, 16.0f, false);
    const D2D1_RECT_F stage = D2D1::RectF(card.left + 14.0f, card.top + 12.0f, card.right - 274.0f, card.bottom - 12.0f);
    const auto pal = NexusTheme::ResolveCompactThemePalette(data_.themeId);
    const bool useThemeSync = data_.islandFollowTheme && pal.hasCustomThemeTint;
    const int effSkin = useThemeSync
        ? (pal.dotStyle ? 1 : (pal.oledStyle ? 2 : (pal.minimalStyle ? 3 : 0)))
        : data_.islandSkin;
    const bool isLight = useThemeSync ? !pal.dark : (data_.islandThemeMode == 2);

    D2D1_COLOR_F stBg = isLight ? NexusTheme::C255(222, 232, 245, 220) : NexusTheme::C255(12, 16, 26, 235);
    FillRound(stage, 12.0f, stBg);
    StrokeRound(stage, 12.0f, theme_.border, 1.0f);

    // Subtle wallpaper gradient/stars inside stage
    const float scx = (stage.left + stage.right) * 0.5f;
    const float op = std::clamp(data_.islandOpacity, 25, 100) / 100.0f;
    D2D1_COLOR_F pillBg = useThemeSync
        ? NexusTheme::C255((pal.bgRgb >> 16) & 0xFF, (pal.bgRgb >> 8) & 0xFF, pal.bgRgb & 0xFF, static_cast<int>(std::max(0.88f, op) * 255))
        : (isLight ? NexusTheme::C255(242, 243, 247, static_cast<int>(op * 255))
                   : NexusTheme::C255(10, 11, 15, static_cast<int>(op * 255)));
    if (effSkin == 1) pillBg = NexusTheme::C255(11, 11, 13, 244);
    else if (effSkin == 2) pillBg = NexusTheme::C255(4, 5, 9, 248);

    D2D1_COLOR_F accent = theme_.accent;
    if (useThemeSync) {
        accent = NexusTheme::C255((pal.accentRgb >> 16) & 0xFF, (pal.accentRgb >> 8) & 0xFF, pal.accentRgb & 0xFF);
    } else {
        switch (data_.islandAccent) {
        case 1: accent = NexusTheme::C255(215, 25, 33); break;
        case 2: accent = NexusTheme::C255(0, 214, 240); break;
        case 3: accent = NexusTheme::C255(48, 209, 88); break;
        case 4: accent = NexusTheme::C255(255, 207, 90); break;
        case 5: accent = isLight ? NexusTheme::C255(22, 22, 26) : NexusTheme::C255(244, 244, 247); break;
        default: if (effSkin == 1) accent = NexusTheme::C255(215, 25, 33); else accent = NexusTheme::C255(48, 209, 88); break;
        }
    }

    const float sc = std::clamp(data_.islandFontScale, 80, 140) / 100.0f;
    const float pillW = std::min(stage.right - stage.left - 130.0f, 242.0f * (0.88f + sc * 0.14f));
    const float pillH = 38.0f;
    const D2D1_RECT_F pill = D2D1::RectF(scx - pillW * 0.5f, stage.top + 12.0f, scx + pillW * 0.5f, stage.top + 12.0f + pillH);
    const D2D1_RECT_F wPill = D2D1::RectF(pill.left - 82.0f, pill.top, pill.left - 8.0f, pill.bottom);
    const D2D1_RECT_F rPill = D2D1::RectF(pill.right + 8.0f, pill.top, pill.right + 66.0f, pill.bottom);

    auto drawMockCapsule = [&](const D2D1_RECT_F& r) {
        FillRound(r, pillH * 0.5f, pillBg);
        if (effSkin == 1) {
            brush_->SetColor(NexusTheme::C255(255, 255, 255, 26));
            for (float gx = r.left + 8.0f; gx < r.right - 6.0f; gx += 8.0f) {
                for (float gy = r.top + 7.0f; gy < r.bottom - 5.0f; gy += 8.0f) {
                    renderTarget_->FillEllipse(D2D1::Ellipse({gx, gy}, 0.8f, 0.8f), brush_);
                }
            }
            StrokeRound(r, pillH * 0.5f, (useThemeSync || data_.islandAccent > 0) ? NexusTheme::WithA(accent, 0.72f) : NexusTheme::C255(255, 255, 255, 65), 1.15f);
        } else if (effSkin == 2 || useThemeSync || data_.islandAccent > 0) {
            StrokeRound(r, pillH * 0.5f, NexusTheme::WithA(accent, effSkin == 2 ? 0.88f : 0.62f), effSkin == 2 ? 1.5f : 1.15f);
        } else {
            StrokeRound(r, pillH * 0.5f, isLight ? NexusTheme::C255(255, 255, 255, 210) : NexusTheme::C255(255, 255, 255, 86), 1.15f);
        }
    };

    const D2D1_COLOR_F pillFg = isLight ? NexusTheme::C255(20, 22, 26) : NexusTheme::C255(245, 245, 248);
    if (data_.islandWeather) {
        drawMockCapsule(wPill);
        DrawLabel(L"\u2600 +2°", wPill, pillFormat_, pillFg);
    }
    drawMockCapsule(pill);
    // Album art + equalizer mockup
    FillRound(Rect(pill.left + 7.0f, pill.top + 7.0f, 24.0f, 24.0f), 7.0f, accent);
    for (int i = 0; i < 4; ++i) {
        const float bh = (i == 1 || i == 2) ? 14.0f : 8.0f;
        FillRound(Rect(pill.left + 39.0f + i * 6.0f, pill.top + 19.0f - bh * 0.5f, 3.5f, bh), 1.5f, accent);
    }
    DrawLabel(L"◀   ❚❚   ▶", D2D1::RectF(pill.right - 92.0f, pill.top, pill.right - 10.0f, pill.bottom), subtitleFormat_, pillFg);

    drawMockCapsule(rPill);
    DrawLabel(L"12:45", rPill, subtitleFormat_, pillFg);
    const D2D1_RECT_F statsBtn = IslandPreviewStatsBtnRect(card);
    const bool hovStats = HitTest(statsBtn, hoverX_, hoverY_);
    FillRound(statsBtn, 9.0f, hovStats ? theme_.accent : NexusTheme::WithA(theme_.panel2, 0.82f));
    StrokeRound(statsBtn, 9.0f, hovStats ? theme_.accent : NexusTheme::WithA(accent, 0.55f), 1.0f);
    std::wstring stBtnLbl = L"Статистика (" + std::to_wstring(notifStats_.totalToday) + L") ›";
    DrawLabel(stBtnLbl.c_str(), statsBtn, subtitleFormat_, hovStats ? theme_.accentText : theme_.text);

    DrawLabel((L"Превью · Город: " + data_.weatherCity).c_str(),
              D2D1::RectF(statsBtn.right + 12.0f, pill.bottom + 14.0f, stage.right - 12.0f, stage.bottom - 8.0f),
              subtitleFormat_, isLight ? NexusTheme::C255(48, 56, 72) : NexusTheme::C255(168, 178, 196),
              DWRITE_TEXT_ALIGNMENT_LEADING);

    static const wchar_t* kSkins[4] = {L"Жидкое стекло", L"Nothing", L"Неон OLED", L"Матовый"};
    static const wchar_t* kAccs[6] = {L"Авто", L"Nothing Красный", L"Голубой", L"Изумруд", L"Золото", L"Монохром"};
    const float rx = stage.right + 16.0f;
    DrawLabel(L"Предпросмотр Острова", Rect(rx, card.top + 12.0f, card.right - rx - 14.0f, 22.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel((std::wstring(L"Скин: ") + kSkins[std::clamp(effSkin, 0, 3)]).c_str(),
              Rect(rx, card.top + 36.0f, card.right - rx - 14.0f, 20.0f),
              subtitleFormat_, accent, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel((std::wstring(L"Акцент: ") + (useThemeSync ? theme_.name : kAccs[std::clamp(data_.islandAccent, 0, 5)])).c_str(),
              Rect(rx, card.top + 56.0f, card.right - rx - 14.0f, 20.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    const bool islandOffNow = !data_.islandEnabled || islandManuallyHidden_;
    const wchar_t* stTxt = !data_.islandEnabled ? L"Статус: отключён"
                          : (islandManuallyHidden_ ? L"Статус: скрыт (Ctrl+Alt+I)"
                          : (islandLineCollapsed_ ? L"Статус: в линии" : L"Статус: включён"));
    DrawLabel(stTxt,
              Rect(rx, card.top + 76.0f, card.right - rx - 14.0f, 20.0f),
              subtitleFormat_, islandOffNow ? theme_.danger : theme_.accent, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F hideBtn = IslandPreviewHideBtnRect(card);
    const D2D1_RECT_F lineBtn = IslandPreviewLineBtnRect(card);
    const bool hovHide = HitTest(hideBtn, hoverX_, hoverY_);
    const bool hovLine = HitTest(lineBtn, hoverX_, hoverY_);
    FillRound(hideBtn, 9.0f,
              hovHide ? (islandOffNow ? theme_.accent : theme_.danger)
                      : (islandOffNow ? NexusTheme::WithA(theme_.accent, 0.22f) : theme_.panel2));
    StrokeRound(hideBtn, 9.0f, hovHide ? (islandOffNow ? theme_.accent : theme_.danger) : theme_.borderStrong, 1.0f);
    DrawLabel(islandOffNow ? L"Показать Остров" : L"Скрыть Остров", hideBtn, subtitleFormat_,
              hovHide ? (islandOffNow ? theme_.accentText : theme_.dangerText) : theme_.text);

    FillRound(lineBtn, 9.0f,
              hovLine ? theme_.accent : (islandLineCollapsed_ ? NexusTheme::WithA(theme_.accent, 0.22f) : theme_.panel2));
    StrokeRound(lineBtn, 9.0f, hovLine ? theme_.accent : theme_.borderStrong, 1.0f);
    DrawLabel(islandLineCollapsed_ ? L"Развернуть" : L"В линию", lineBtn, subtitleFormat_,
              hovLine ? theme_.accentText : theme_.text);
}

void NexusUI::DrawCityGateOverlay() {
    FillRound(Rect(0.0f, kHeaderH, kCanvasW, kCanvasH - kHeaderH), 0.0f, NexusTheme::C255(4, 6, 12, 212));
    const D2D1_RECT_F m = CityGateModalRect();
    FillRound(m, 22.0f, NexusTheme::WithA(theme_.panel, 0.98f));
    StrokeRound(m, 22.0f, theme_.accent, 1.8f);

    DrawLabel(L"Обязательная настройка города",
              Rect(m.left + 28.0f, m.top + 24.0f, m.right - m.left - 56.0f, 34.0f),
              titleFormat_, theme_.text);
    DrawLabel(L"Укажите ваш город для погоды на Динамическом острове и виджете. Без этого нельзя продолжить.",
              Rect(m.left + 28.0f, m.top + 62.0f, m.right - m.left - 56.0f, 40.0f),
              wrapFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_CENTER);

    const D2D1_RECT_F inR = CityGateInputRect();
    FillRound(inR, 12.0f, theme_.inputBg);
    StrokeRound(inR, 12.0f, focusedInput_ == 2 ? theme_.accent : theme_.borderStrong, 1.5f);
    std::wstring shown = data_.weatherSearchQuery;
    if (shown.empty()) {
        DrawLabel(L"Например: Москва, Алматы, Минск, Санкт-Петербург...",
                  D2D1::RectF(inR.left + 14.0f, inR.top, inR.right - 40.0f, inR.bottom),
                  pillFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        if (focusedInput_ == 2 && inputAllSelected_) {
            FillRound(D2D1::RectF(inR.left + 10.0f, inR.top + 6.0f, inR.right - 42.0f, inR.bottom - 6.0f),
                      7.0f, NexusTheme::WithA(theme_.accent, 0.28f));
        }
        std::wstring val = shown + ((focusedInput_ == 2 && !inputAllSelected_ && (GetTickCount64() / 520) % 2 == 0) ? L"|" : L"");
        DrawLabel(val.c_str(),
                  D2D1::RectF(inR.left + 14.0f, inR.top, inR.right - 40.0f, inR.bottom),
                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    if (!shown.empty()) {
        const D2D1_RECT_F clr = InputClearRect(inR);
        DrawLabel(L"×", clr, buttonFormat_, HitTest(clr, hoverX_, hoverY_) ? theme_.danger : theme_.muted);
    }

    DrawLabel(L"Быстрый выбор (нажмите на город):",
              Rect(m.left + 36.0f, m.top + 174.0f, m.right - m.left - 72.0f, 20.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    for (int i = 0; i < 8; ++i) {
        const D2D1_RECT_F qr = CityGateQuickCityRect(i);
        const bool hov = HitTest(qr, hoverX_, hoverY_);
        FillRound(qr, 11.0f, hov ? theme_.rowHover : theme_.panel2);
        StrokeRound(qr, 11.0f, hov ? theme_.accent : theme_.border, 1.0f);
        DrawLabel(kQuickGateCities[i], qr, pillFormat_, hov ? theme_.accent : theme_.text);
    }

    if (!weatherSearchInfo_.empty()) {
        DrawLabel(weatherSearchInfo_.c_str(),
                  Rect(m.left + 28.0f, m.top + 356.0f, m.right - m.left - 56.0f, 24.0f),
                  subtitleFormat_, theme_.danger);
    }

    const D2D1_RECT_F btn = CityGateConfirmRect();
    const bool hovBtn = HitTest(btn, hoverX_, hoverY_);
    FillRound(btn, 14.0f, hovBtn ? theme_.accent2 : theme_.accent);
    StrokeRound(btn, 14.0f, theme_.accent, 1.0f);
    DrawLabel(L"Найти и продолжить", btn, buttonFormat_, theme_.accentText);
}

void NexusUI::DrawTabContent() {
    ClampScroll();
    renderTarget_->PushAxisAlignedClip(D2D1::RectF(0.0f, kViewTop, kCanvasW, kViewBottom),
                                       D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    auto rowVis = [](const D2D1_RECT_F& r) {
        return r.bottom >= kViewTop && r.top <= kViewBottom;
    };

    if (activeTab_ == 0) {
        DrawAnimationStyleBlock();
        for (int i = 0; i < kThemeTileCount; ++i) {
            const int themeId = kAppearanceThemeIds[i];
            const D2D1_RECT_F tile = ThemeTileRect(i, scrollMain_);
            if (!rowVis(tile)) continue;
            const D2D1_RECT_F preview = ThemeTilePreviewRect(i, scrollMain_);
            const NexusTheme::ThemeColors tileTheme = NexusTheme::GetTheme(themeId);
            const bool selected = (data_.themeId == themeId);
            const bool hovered = !styleDropdownOpen_ && HitTest(tile, hoverX_, hoverY_);
            NexusTheme::DrawThemePreviewTile(renderTarget_, brush_, preview, tileTheme, selected, hovered);
            const D2D1_RECT_F nameRect = D2D1::RectF(tile.left, preview.bottom + 4.0f, tile.right, tile.bottom - 2.0f);
            DrawLabel(tileTheme.name, nameRect, tabFormat_, selected ? theme_.text : theme_.muted);
        }
    } else if (activeTab_ == 2) {
        const D2D1_RECT_F prevR = IslandPreviewCardRect(scrollMain_);
        if (rowVis(prevR)) DrawIslandPreviewCard(prevR);
        const D2D1_RECT_F cityBar = IslandCityBarRect(scrollMain_);
        if (rowVis(cityBar)) {
            DrawGlassCard(cityBar, 14.0f, false);
            DrawLabel((L"Город для погоды Острова · сейчас: " + data_.weatherCity +
                       (weatherSearchInfo_.empty() ? L"" : (L" (" + weatherSearchInfo_ + L")"))).c_str(),
                      Rect(cityBar.left + 20.0f, cityBar.top + 6.0f, cityBar.right - cityBar.left - 40.0f, 18.0f),
                      subtitleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
            const D2D1_RECT_F cin = IslandCityInputRect(cityBar);
            FillRound(cin, 10.0f, theme_.inputBg);
            StrokeRound(cin, 10.0f, focusedInput_ == 2 ? theme_.accent : theme_.border, focusedInput_ == 2 ? 1.5f : 1.0f);
            if (data_.weatherSearchQuery.empty()) {
                DrawLabel(L"Введите город (например Москва, Алматы, Минск)...",
                          D2D1::RectF(cin.left + 12.0f, cin.top, cin.right - 36.0f, cin.bottom),
                          subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
            } else {
                if (focusedInput_ == 2 && inputAllSelected_) {
                    FillRound(D2D1::RectF(cin.left + 8.0f, cin.top + 4.0f, cin.right - 36.0f, cin.bottom - 4.0f),
                              6.0f, NexusTheme::WithA(theme_.accent, 0.28f));
                }
                std::wstring v = data_.weatherSearchQuery + ((focusedInput_ == 2 && !inputAllSelected_ && (GetTickCount64() / 520) % 2 == 0) ? L"|" : L"");
                DrawLabel(v.c_str(), D2D1::RectF(cin.left + 12.0f, cin.top, cin.right - 36.0f, cin.bottom),
                          pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
            }
            if (!data_.weatherSearchQuery.empty()) {
                const D2D1_RECT_F clr = InputClearRect(cin);
                DrawLabel(L"×", clr, buttonFormat_, HitTest(clr, hoverX_, hoverY_) ? theme_.danger : theme_.muted);
            }
            const D2D1_RECT_F btn = IslandCitySearchBtnRect(cityBar);
            const bool hovBtn = HitTest(btn, hoverX_, hoverY_);
            FillRound(btn, 10.0f, hovBtn ? theme_.accent2 : theme_.accent);
            StrokeRound(btn, 10.0f, theme_.accent, 1.0f);
            DrawLabel(L"Применить", btn, pillFormat_, theme_.accentText);
        }
    } else if (activeTab_ == 4) {
        for (int i = 0; i < 4; ++i) {
            const D2D1_RECT_F pr = FestivePresetRect(i, scrollMain_);
            if (!rowVis(pr)) continue;
            const bool active = (_wcsicmp(kFestivePresets[i].key, data_.festivePreset.c_str()) == 0);
            const bool hov = HitTest(pr, hoverX_, hoverY_);
            DrawGlassCard(pr, 14.0f, hov, active);
            DrawLabel(kFestivePresets[i].title,
                      Rect(pr.left + 12.0f, pr.top + 14.0f, pr.right - pr.left - 24.0f, 24.0f),
                      tabFormat_, active ? theme_.accent : theme_.text);
            DrawLabel(kFestivePresets[i].sub,
                      Rect(pr.left + 12.0f, pr.top + 42.0f, pr.right - pr.left - 24.0f, 20.0f),
                      subtitleFormat_, theme_.muted);
        }
    }

    auto drawSubBtn = [&](const D2D1_RECT_F& btnR, const wchar_t* lbl, bool accent) {
        const bool hovB = !styleDropdownOpen_ && HitTest(btnR, hoverX_, hoverY_);
        FillRound(btnR, 9.0f, accent ? (hovB ? theme_.accent2 : theme_.accent) : (hovB ? theme_.rowHover : theme_.panel2));
        StrokeRound(btnR, 9.0f, (accent || hovB) ? theme_.accent : theme_.border, 1.0f);
        DrawLabel(lbl, btnR, subtitleFormat_, accent ? theme_.accentText : theme_.text);
    };

    auto drawSubAction = [&](const D2D1_RECT_F& r, const wchar_t* title, const wchar_t* sub,
                             const wchar_t* btnLbl, bool hov, bool topHair, bool accent) {
        if (topHair) {
            brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
            renderTarget_->DrawLine(D2D1::Point2F(r.left + 16.0f, r.top),
                                    D2D1::Point2F(r.right - 16.0f, r.top), brush_, 1.0f);
        }
        if (hov) {
            brush_->SetColor(NexusTheme::WithA(theme_.rowHover, 0.52f));
            renderTarget_->FillRectangle(D2D1::RectF(r.left + 2.0f, r.top + 1.0f,
                                                     r.right - 2.0f, r.bottom - 1.0f), brush_);
        }
        if (sub && *sub) {
            const float mid = r.top + (r.bottom - r.top) * 0.48f;
            DrawLabel(title, D2D1::RectF(r.left + 24.0f, r.top + 5.0f, r.right - 210.0f, mid + 2.0f),
                      pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
            DrawLabel(sub, D2D1::RectF(r.left + 24.0f, mid, r.right - 210.0f, r.bottom - 4.0f),
                      subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        } else {
            DrawLabel(title, D2D1::RectF(r.left + 24.0f, r.top + 3.0f, r.right - 210.0f, r.bottom - 3.0f),
                      pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        drawSubBtn(RowPillRect(r, 168.0f), btnLbl, accent);
    };

    std::vector<AccPlacement> aps;
    const float maxScroll = BuildTabAccordions(activeTab_, scrollMain_, accAnim_, aps);

    for (const auto& ap : aps) {
        if (!rowVis(ap.container)) continue;
        const bool hovHdr = !styleDropdownOpen_ && HitTest(ap.header, hoverX_, hoverY_);
        DrawAccordionShell(ap.header, kAccSpecs[ap.id].title, kAccSpecs[ap.id].subtitle,
                           accAnim_[ap.id], hovHdr, ap.bodyH);

        if (ap.ease <= 0.02f) continue;

        const D2D1_RECT_F clipR = D2D1::RectF(
            std::max(0.0f, ap.bodyClip.left),
            std::max(kViewTop, ap.bodyClip.top),
            std::min(kCanvasW, ap.bodyClip.right),
            std::min(kViewBottom, ap.bodyClip.bottom));
        if (clipR.bottom <= clipR.top) continue;

        renderTarget_->PushAxisAlignedClip(clipR, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (int r = 0; r < static_cast<int>(ap.rows.size()); ++r) {
            const D2D1_RECT_F& rr = ap.rows[r];
            if (rr.bottom < clipR.top || rr.top > clipR.bottom) continue;
            const bool hovR = !styleDropdownOpen_ && (ap.ease > 0.75f) && HitTest(rr, hoverX_, hoverY_);
            const bool hair = (r > 0);

            if (ap.id == 0) {
                switch (r) {
                case 0: DrawSubPillRow(rr, L"Фон за карточками", L"Клик меняет стиль подложки в Alt+Tab", BgLabelForKey(data_.backgroundMode), hovR, hair); break;
                case 1: DrawSubToggleRow(rr, L"Рамки и подсветка", L"Светящийся контур вокруг активного окна", data_.frameFx, toggleAnim_[0], hovR, hair); break;
                case 2: DrawSubToggleRow(rr, L"Объёмные тени под карточками", L"Мягкая глубина для 3D-переключателя", data_.shadows, toggleAnim_[1], hovR, hair); break;
                case 3: DrawSubToggleRow(rr, L"Как в Windows (светлая/тёмная)", L"Автоматически подстраивать тему интерфейса", data_.syncWindowsTheme, toggleAnim_[2], hovR, hair); break;
                case 4: DrawSubToggleRow(rr, L"Группировка окон в стопки (2x/3x)", L"Объединять несколько окон одной программы", data_.groupWindows, toggleAnim_[3], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Крестик закрытия (×) в Alt+Tab", L"Закрывать окна прямо с карточек переключателя", data_.closeButton, toggleAnim_[5], hovR, hair); break;
                case 6: DrawSubPillRow(rr, L"Задержка появления Alt+Tab", L"По умолчанию 40 мс · диапазон 10–250 мс", std::to_wstring(data_.showDelayMs) + L" мс", hovR, hair); break;
                case 7: DrawSubPillRow(rr, L"Цвет выделения карточки Alt+Tab", L"Задайте свой цвет рамки/подсветки (например красный)", AltTabAccentLabel(data_.altTabAccentColor), hovR, hair); break;
                case 8: DrawSubPillRow(rr, L"Шрифт интерфейса и Alt+Tab", L"Меняется в реальном времени: Авто, Обычный или Nothing Pixel", NexusTheme::FontModeLabel(data_.uiFontMode), hovR, hair); break;
                }
            } else if (ap.id == 1) {
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Звук при переключении окон", L"Короткий отклик при листании Alt+Tab", data_.switchSoundEnabled, toggleAnim_[6], hovR, hair); break;
                case 1: DrawSoundRow(rr, L"Мелодия переключения", L"5 встроенных звуков (вкл. АЙДА) или свой .wav / .mp3 / .mp4", SoundLabelForSpec(data_.switchSound), hovR); break;
                case 2: DrawSubSliderRow(rr, L"Громкость звука переключения", L"Плавная регулировка (0–100%)", data_.switchSoundVolume, 0, 100, L"%", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 3: DrawInputRow(rr, L"Скрыть программы из Alt+Tab (через ;)", L"discord.exe; telegram.exe", data_.blacklist, focusedInput_ == 0); break;
                case 4: DrawInputRow(rr, L"Закрепить программы сверху (через ;)", L"explorer.exe; code.exe", data_.pinnedWindows, focusedInput_ == 1); break;
                }
            } else if (ap.id == 2) {
                switch (r) {
                case 0: DrawSubPillRow(rr, L"Стиль Панели задач (Win 10 / 11)", L"Прозрачная, Blur, Acrylic, Nothing (OS) или В цвет темы", TaskbarLabelForKey(data_.taskbarStyle), hovR, hair); break;
                case 1: DrawSubSliderRow(rr, L"Прозрачность и плотность тона", L"0% — полностью прозрачная · 100% — плотная", data_.taskbarOpacity, 0, 100, L"%", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 2: DrawSubToggleRow(rr, L"Менять фон при развёрнутых окнах", L"Возвращать системный фон, если окно на весь экран", data_.taskbarDynamic, toggleAnim_[9], hovR, hair); break;
                case 3: {
                    DrawSubToggleRow(rr, L"Громкость колесом над иконками", L"Регулировка звука приложений + стоковый OSD Win 11", data_.wheelVolume, toggleAnim_[4], hovR, hair, 128.0f);
                    const wchar_t* osdLbl = (data_.osdTheme == 1) ? L"OSD: Светлая" : (data_.osdTheme == 2 ? L"OSD: Тёмная" : L"OSD: Авто");
                    drawSubBtn(TaskbarOsdThemeBtnRect(rr), osdLbl, false);
                    break;
                }
                case 4: DrawSubToggleRow(rr, L"Автоскрытие Панели задач", L"Прятать панель, когда курсор не у края экрана", data_.taskbarAutoHide, toggleAnim_[10], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Иконки по центру (Windows 11)", L"Выравнивание значков по центру или слева", data_.taskbarAlignCenter, toggleAnim_[23], hovR, hair); break;
                case 6: DrawSubToggleRow(rr, L"Красить панель задач под тему", L"При теме Nothing автоматически красит в матовый чёрный + красный контур", data_.taskbarFollowTheme, toggleAnim_[55], hovR, hair); break;
                }
            } else if (ap.id == 3) {
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Виджет батарей и ПК на панели",
                                         taskbarWidgetSummary_.empty() ? L"Показывает заряд устройств и показатели рядом с треем" : taskbarWidgetSummary_.c_str(),
                                         data_.taskbarWidgetEnabled, toggleAnim_[11], hovR, hair); break;
                case 1: DrawSubToggleRow(rr, L"Режим по умолчанию: Спеки ПК", L"Переключается также кликом по виджету (Батареи ↔ ПК)", data_.taskbarWidgetSpecsMode, toggleAnim_[32], hovR, hair); break;
                case 2: DrawSubToggleRow(rr, L"Уведомления о заряде и нагреве", L"Предупреждать при заряде ≤20%, CPU >65°C или GPU >70°C", data_.taskbarBatteryNotify, toggleAnim_[12], hovR, hair); break;
                case 3: DrawSubPillRow(rr, L"Цветовой акцент виджета на панели", L"Цвет иконок батарей/ПК и подсветки при наведении", WidgetAccentLabel(data_.taskbarWidgetAccent), hovR, hair); break;
                case 4: drawSubAction(rr, L"Редактор показателей виджета", (L"Пресет: " + SpecPresetLabel(data_.taskbarSpecPreset)).c_str(), L"Редактор...", hovR, hair, true); break;
                }
            } else if (ap.id == 4) {
                static const wchar_t* kShowModes[3] = {L"Умный (по событиям)", L"Всегда виден", L"При потоках"};
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Включить Динамический остров", L"Капсула «жидкого стекла» вверху экрана для музыки, тостов и звонков", data_.islandEnabled, toggleAnim_[36], hovR, hair); break;
                case 1: DrawSubPillRow(rr, L"Режим отображения", L"Появление по событиям, постоянно или при медиа/звонках", kShowModes[std::clamp(data_.islandShowMode, 0, 2)], hovR, hair); break;
                case 2: DrawSubSliderRow(rr, L"Масштаб текста и значков острова", L"Размер контента (80–140%)", data_.islandFontScale, 80, 140, L"%", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 3: DrawSubToggleRow(rr, L"Горячие клавиши (Ctrl+Alt+I / Ctrl+Alt+L)", L"Ctrl+Alt+I — скрыть/показать · Ctrl+Alt+L — свернуть в линию", data_.islandHotkey, toggleAnim_[53], hovR, hair); break;
                case 4: DrawSubToggleRow(rr, L"Показывать Остров поверх игр", L"Полный Остров (музыка, тосты, звонки, заметки) не прячется в полноэкранных играх", data_.islandInGames, toggleAnim_[63], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Сворачивать в линию в браузере", L"В Chrome, Edge, Firefox, Яндекс сам уходит в линию и вылазит при уведомлении", data_.islandBrowserLine, toggleAnim_[65], hovR, hair); break;
                }
            } else if (ap.id == 5) {
                static const wchar_t* kIslandSkins[4] = {L"Жидкое стекло", L"Nothing (точки)", L"Неон OLED", L"Матовый минимал"};
                static const wchar_t* kIslandAccs[6] = {L"Авто (тема)", L"Nothing Красный", L"Неон Голубой", L"Изумруд", L"Золотой", L"Монохром"};
                static const wchar_t* kGlassModes[3] = {L"Как в виджетах", L"Жидкое стекло", L"Морозный акрил"};
                static const wchar_t* kIslandThemes[3] = {L"Авто (Windows)", L"Тёмная", L"Светлая"};
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Менять остров в зависимости от темы", L"Красит под тему приложения (Nothing, OLED, Светлая и др.; можно выкл)", data_.islandFollowTheme, toggleAnim_[54], hovR, hair); break;
                case 1: DrawSubPillRow(rr, L"Скин Динамического острова", L"Ручной стиль (если выключена привязка к теме)", kIslandSkins[std::clamp(data_.islandSkin, 0, 3)], hovR, hair); break;
                case 2: DrawSubPillRow(rr, L"Цветовой акцент острова", L"Акцентный цвет рамки, эквалайзера и индикаторов", kIslandAccs[std::clamp(data_.islandAccent, 0, 5)], hovR, hair); break;
                case 3: DrawSubPillRow(rr, L"Тип жидкого стекла (HLSL)", L"Шейдер преломления, как у виджетов или матовый акрил", kGlassModes[std::clamp(data_.islandGlassMode, 0, 2)], hovR, hair); break;
                case 4: DrawSubPillRow(rr, L"Цветовая тема острова", L"Подстройка под фон или фиксированная (Тёмная / Светлая)", kIslandThemes[std::clamp(data_.islandThemeMode, 0, 2)], hovR, hair); break;
                case 5: DrawSubSliderRow(rr, L"Сила размытия стекла", L"Интенсивность размытия заднего фона (0–10)", data_.islandBlur, 0, 10, L"", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 6: DrawSubSliderRow(rr, L"Непрозрачность подложки", L"От лёгкого стекла до плотной капсулы (25–100%)", data_.islandOpacity, 25, 100, L"%", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                }
            } else if (ap.id == 6) {
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Музыкальный плеер (SMTC + WASAPI спектр)", L"Обложка, прогресс, живой эквалайзер и кнопки управления", data_.islandMusic, toggleAnim_[37], hovR, hair); break;
                case 1: DrawSubToggleRow(rr, L"Тост громкости (колесо и клавиши)", L"Плавный индикатор уровня звука на острове", data_.islandVolume, toggleAnim_[38], hovR, hair); break;
                case 2: DrawSubToggleRow(rr, L"Буфер обмена (уведомление о копировании)", L"Показывает превью скопированного текста по Ctrl+C", data_.islandClipboard, toggleAnim_[39], hovR, hair); break;
                case 3: DrawSubToggleRow(rr, L"Переключение раскладки (RU / EN)", L"Компактный индикатор языка при смене раскладки", data_.islandLayout, toggleAnim_[40], hovR, hair); break;
                case 4: DrawSubToggleRow(rr, L"Индикатор Caps Lock", L"Подсказка состояния Caps Lock при нажатии", data_.islandCaps, toggleAnim_[41], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Смена устройства вывода звука", L"Уведомляет при подключении наушников или колонок", data_.islandAudio, toggleAnim_[42], hovR, hair); break;
                case 6: DrawSubToggleRow(rr, L"Системные уведомления Windows", L"Перехватывает тосты приложений и красиво показывает сверху", data_.islandNotify, toggleAnim_[43], hovR, hair); break;
                case 7: DrawSubToggleRow(rr, L"Активные голосовые звонки", L"Микрофон, уровень речи и кнопка быстрого завершения", data_.islandCalls, toggleAnim_[44], hovR, hair); break;
                case 8: DrawSubToggleRow(rr, L"Предупреждения о погоде", L"Напоминает о начале дождя или снега в ближайшие 3 часа", data_.islandWeather, toggleAnim_[45], hovR, hair); break;
                case 9: DrawSubToggleRow(rr, L"Живой мини-питомец на Острове", L"Сидит сверху на капсуле · реагирует на музыку, звонки, дождь и клики", data_.islandPetEnabled, toggleAnim_[58], hovR, hair); break;
                case 10: {
                    static const wchar_t* kPetSkins[3] = {L"Кот (Классика)", L"Мишка (Русский)", L"Квант-Бот (Креатив)"};
                    DrawSubPillRow(rr, L"Скин мини-питомца", L"Котик с ушками, русский Мишка в ушанке или кибер Квант-Бот", kPetSkins[std::clamp(data_.islandPetSkin, 0, 2)], hovR, hair);
                    break;
                }
                case 11: DrawSubToggleRow(rr, L"Индикатор загрузок (Браузер и Steam)", L"Прогресс-полоса скачивания прямо по нижнему контуру Острова", data_.islandDownloads, toggleAnim_[59], hovR, hair); break;
                case 12: DrawSubToggleRow(rr, L"Монитор GPU° и Пинга (в играх)", L"Показывает температуру GPU и пинг (мс) только поверх полноэкранных игр", data_.islandGameStats, toggleAnim_[60], hovR, hair); break;
                case 13: DrawSubToggleRow(rr, L"Быстрый переводчик RU↔EN и заметки", L"Ctrl+Alt+T — перевод/расчёт · Ctrl+Alt+N — заметка-стикер на Остров", data_.islandTools, toggleAnim_[61], hovR, hair); break;
                case 14: {
                    std::wstring stLbl = L"Сегодня: " + std::to_wstring(notifStats_.totalToday) + L" ›";
                    drawSubAction(rr, L"Статистика и лента уведомлений дня",
                                  L"Кто, когда, откуда писал · графики активности и история сообщений",
                                  stLbl.c_str(), hovR, hair, true);
                    break;
                }
                }
            } else if (ap.id == 7) {
                static const wchar_t* kNyCont[4] = {L"Только дата", L"Обратный отсчёт", L"Дата + отсчёт", L"Компакт"};
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Новый год (отсчёт и клик → машина)", L"Клик по виджету на рабочем столе запускает снегоуборочную машину", data_.nyWidgetEnabled, toggleAnim_[24], hovR, hair); break;
                case 1: DrawSubPillRow(rr, L"Содержимое карточки НГ", L"Что отображать внутри виджета", kNyCont[std::clamp(data_.nyWidgetContent, 0, 3)], hovR, hair); break;
                case 2: DrawSubToggleRow(rr, L"Монитор ПК (CPU, GPU, RAM, t°)", L"Быстрые датчики процессора и видеокарты (NVAPI / D3DKMT)", data_.pcWidgetEnabled, toggleAnim_[28], hovR, hair); break;
                case 3: DrawSubToggleRow(rr, L"Батареи устройств", L"Заряд Bluetooth-наушников, мыши и геймпада", data_.batWidgetEnabled, toggleAnim_[29], hovR, hair); break;
                case 4: DrawSubToggleRow(rr, L"Мини-плеер музыки", L"Управление треками прямо на рабочем столе", data_.mediaWidgetEnabled, toggleAnim_[30], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Буфер обмена (история)", L"Последние скопированные строки · клик копирует обратно", data_.clipWidgetEnabled, toggleAnim_[46], hovR, hair); break;
                case 6: DrawSubToggleRow(rr, L"Скрывать текст в буфере (приватность)", L"Маскировать записи буфера на столе звёздочками", data_.clipWidgetMask, toggleAnim_[47], hovR, hair); break;
                case 7: DrawSubToggleRow(rr, L"Сеть (график Down / Up)", L"Скорость загрузки и отдачи в Мбит/с в реальном времени", data_.netWidgetEnabled, toggleAnim_[48], hovR, hair); break;
                case 8: DrawSubToggleRow(rr, L"Погода (Open-Meteo без ключа API)", L"Температура, ветер, влажность и прогноз осадков", data_.weatherWidgetEnabled, toggleAnim_[49], hovR, hair); break;
                case 9: DrawSubToggleRow(rr, L"Системный монитор (CPU / RAM / GPU / Диск C:)", L"Сводные полосы загрузки и свободного места на диске", data_.sysWidgetEnabled, toggleAnim_[50], hovR, hair); break;
                case 10: {
                    DrawSubToggleRow(rr, L"Папки на рабочем столе (Игры, Сеть, Утилиты)", L"Автоматически создаёт папки с иконками программ · Drag & Drop", data_.folderWidgetEnabled, toggleAnim_[51], hovR, hair, 92.0f);
                    drawSubBtn(FolderAddFileBtnRect(rr), L"+ Файл", false);
                    break;
                }
                case 11: {
                    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                    renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                            D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    DrawLabel(L"Автораскладка ярлыков рабочего стола",
                              D2D1::RectF(rr.left + 24.0f, rr.top + 5.0f, rr.right - 310.0f, rr.top + 28.0f),
                              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                    DrawLabel(L"Собирает ярлыки в папки на столе и безопасно возвращает обратно",
                              D2D1::RectF(rr.left + 24.0f, rr.top + 27.0f, rr.right - 310.0f, rr.bottom - 4.0f),
                              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                    drawSubBtn(FolderOrganizeBtnRect(rr), L"Разложить", true);
                    drawSubBtn(FolderRestoreBtnRect(rr), L"На стол", false);
                    break;
                }
                case 12: DrawSubToggleRow(rr, L"Быстрые кнопки (Сон, Скриншот, Корзина)", L"Панель полезных системных действий в один клик", data_.quickWidgetEnabled, toggleAnim_[52], hovR, hair); break;
                }
            } else if (ap.id == 8) {
                static const wchar_t* kNyStyles[4] = {L"Прозрачное стекло", L"Морозный лёд", L"Акрил", L"Плотный"};
                static const wchar_t* kScales[3] = {L"Компактный", L"Стандартный", L"Крупный"};
                switch (r) {
                case 0: DrawSubPillRow(rr, L"Стиль карточек виджетов", L"Эффект «жидкого стекла» или плотный фон", kNyStyles[std::clamp(data_.nyWidgetStyle, 0, 3)], hovR, hair); break;
                case 1: DrawSubSliderRow(rr, L"Непрозрачность подложки виджетов", L"0% — чистое стекло · 100% — плотная плашка", data_.nyWidgetOpacity, 0, 100, L"%", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 2: DrawSubPillRow(rr, L"Размер виджетов", L"Масштаб карточек на рабочем столе", kScales[std::clamp(data_.nyWidgetScale, 0, 2)], hovR, hair); break;
                case 3: DrawSubPillRow(rr, L"Цветовой акцент виджетов", L"Оттенок подсветки рамок, графиков и иконок всех виджетов", WidgetAccentLabel(data_.nyWidgetAccent), hovR, hair); break;
                case 4: DrawSubToggleRow(rr, L"«Желе»-отклик карточек на курсор", L"Плавное пружинное покачивание при наведении мыши", data_.widgetJellyFx, toggleAnim_[34], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Не скрывать по Win+D (Умный Z-Order)", L"Виджеты остаются над обоями при сворачивании всех окон", data_.widgetWinDVisible, toggleAnim_[35], hovR, hair); break;
                case 6: DrawSubToggleRow(rr, L"Закрепить позиции (блокировка)", L"Запретить случайное перетаскивание виджетов мышкой", data_.nyWidgetLocked, toggleAnim_[25], hovR, hair); break;
                case 7: drawSubAction(rr, L"Сбросить расположение виджетов", L"Вернуть все 10 карточек на позиции по умолчанию", L"Сбросить", hovR, hair, false); break;
                }
            } else if (ap.id == 9) {
                switch (r) {
                case 0: DrawInputRow(rr, L"Поиск города для погоды (Open-Meteo)", L"Москва, Saint Petersburg, London, Tokyo", data_.weatherSearchQuery, focusedInput_ == 2); break;
                case 1: {
                    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                    renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                            D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    const wchar_t* cityShown = weatherSearchInfo_.empty()
                        ? L"Введите название города и нажмите «Найти город»"
                        : weatherSearchInfo_.c_str();
                    DrawLabel(cityShown, D2D1::RectF(rr.left + 24.0f, rr.top + 5.0f, rr.right - 310.0f, rr.top + 28.0f),
                              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                    DrawLabel(L"Open-Meteo · актуальный прогноз и предупреждения без ключа API",
                              D2D1::RectF(rr.left + 24.0f, rr.top + 27.0f, rr.right - 310.0f, rr.bottom - 4.0f),
                              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                    drawSubBtn(WeatherSearchBtnRect(rr), L"Найти город", true);
                    drawSubBtn(WeatherRefreshBtnRect(rr), L"Обновить", false);
                    break;
                }
                }
            } else if (ap.id == 10) {
                static const wchar_t* kDensity[3] = {L"Лёгкий", L"Средний", L"Метель"};
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Включить снегопад на рабочем столе", L"Плавный снег с физикой столкновений (прячется в играх)", data_.snowEnabled, toggleAnim_[20], hovR, hair); break;
                case 1: DrawSubToggleRow(rr, L"Сугробы на окнах и Панели задач", L"Потрясите окно чтобы стряхнуть, на панели — убирается мышкой", data_.windowSnowEnabled || data_.taskbarSnowEnabled, toggleAnim_[21], hovR, hair); break;
                case 2: DrawSubToggleRow(rr, L"Прятать снег в программах", L"Показывать снегопад только на рабочем столе (гирлянда настраивается ниже)", data_.snowDesktopOnly, toggleAnim_[31], hovR, hair); break;
                case 3: DrawSubSliderRow(rr, L"Скорость падения снега", L"Плавная настройка темпа (15–200%)", data_.snowSpeedPct, 15, 200, L"%", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 4: DrawSubSliderRow(rr, L"Кадров в секунду (FPS снега)", L"До 120 FPS для сверхплавной анимации (10–120)", data_.snowFps, 10, 120, L" FPS", HitTest(SoundVolHitRect(rr), hoverX_, hoverY_), hair); break;
                case 5: DrawSubPillRow(rr, L"Количество снежинок", L"Плотность снегопада и нагрузка на CPU", kDensity[std::clamp(data_.snowDensity, 0, 2)], hovR, hair); break;
                }
            } else if (ap.id == 11) {
                static const wchar_t* kSkinNames[3] = {L"Дефолт", L"Coca-Cola", L"Fortnite"};
                static const wchar_t* kGarlandNames[7] = {L"Выкл", L"Тёплая", L"Волна", L"Звёзды", L"Сияние", L"Бегущие", L"Уют"};
                static const wchar_t* kSmLabels[4] = {L"Выкл", L"1 снеговик", L"2 снеговика", L"3 снеговика"};
                switch (r) {
                case 0: {
                    const wchar_t* plowLbl = !data_.snowplowEnabled ? L"Выкл" : kSkinNames[std::clamp(data_.snowplowSkin, 0, 2)];
                    DrawSubPillRow(rr, L"Снегоуборочная машина (3 скина)", L"Скины: Дефолт · Coca-Cola · Fortnite · клик по виджету НГ", plowLbl, hovR, hair, 118.0f);
                    drawSubBtn(FestivePlowCallBtnRect(rr), L"Вызвать!", true);
                    break;
                }
                case 1: DrawSubPillRow(rr, L"Новогодняя гирлянда вверху экрана", L"6 световых режимов + отключение", kGarlandNames[std::clamp(data_.garlandMode, 0, 6)], hovR, hair); break;
                case 2: DrawSubToggleRow(rr, L"Гирлянда поверх программ", L"Показывать гирлянду поверх открытых окон (всегда под Островом)", data_.garlandOverApps, toggleAnim_[62], hovR, hair); break;
                case 3: {
                    std::wstring treeLbl = L"Выкл";
                    if (data_.treeEnabled) {
                        treeLbl = (data_.treeSide == 1)
                            ? (data_.treeScale == 2 ? L"Справа · крупная" : L"Справа")
                            : (data_.treeScale == 2 ? L"Слева · крупная" : L"Слева");
                    }
                    DrawSubPillRow(rr, L"Новогодняя ёлка с гирляндой", L"Мерцает на рабочем столе · перемещается мышкой", treeLbl, hovR, hair);
                    break;
                }
                case 4: {
                    const int smVal = data_.snowmanEnabled ? std::clamp(data_.snowmanCount, 1, 3) : 0;
                    DrawSubPillRow(rr, L"Снеговики на столе", L"Гуляют по низу экрана · снежки по Ctrl+ЛКМ", kSmLabels[smVal], hovR, hair);
                    break;
                }
                }
            } else if (ap.id == 12) {
                switch (r) {
                case 0: drawSubAction(rr, L"Менеджер наборов курсоров", L"Перетаскивание папок, ZIP/RAR/7Z и мгновенное применение", L"Курсоры...", hovR, hair, true); break;
                case 1: drawSubAction(rr, L"Цвет выделения в Windows", L"Пресеты и своя палитра RGB для рамок выделения", L"Выделение...", hovR, hair, false); break;
                }
            } else if (ap.id == 13) {
                static const wchar_t* kStretchModes[3] = {L"Авто (по экрану)", L"4:3 → 16:9 (0.75×)", L"Выкл (1:1)"};
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Эффект «жидкого стекла» окна настроек", L"Полупрозрачное размытие под окном (Windows 10/11 Blur)", data_.glassUiBackdrop, toggleAnim_[22], hovR, hair); break;
                case 1: DrawSubPillRow(rr, L"Коррекция растяга (1440×1080)", L"Компенсация 4:3 растяжения для острова, кругов и шрифтов", kStretchModes[std::clamp(data_.stretchCompMode, 0, 2)], hovR, hair); break;
                case 2: drawSubAction(rr, L"Растяг 1440×1080 через драйвер (в фоне)", L"Переключает 1440×1080 растяг ↔ 16:9 без открытия панели NVIDIA", L"Переключить", hovR, hair, true); break;
                case 3: DrawSubToggleRow(rr, L"Запускать вместе с Windows", L"Фоновая автозагрузка при входе в систему (без окна)", data_.autoStart, toggleAnim_[7], hovR, hair); break;
                case 4: DrawSubToggleRow(rr, L"Контроль памяти (Watchdog)", L"Автоматический перезапуск при утечке (>320 МБ)", data_.memoryWatchdog, toggleAnim_[8], hovR, hair); break;
                case 5: DrawSubToggleRow(rr, L"Экран «Что нового и обучение» при запуске", L"Открывать приветствие при ручном запуске приложения", data_.nyGreetingOnStart, toggleAnim_[26], hovR, hair); break;
                case 6: DrawSubToggleRow(rr, L"Тихая музыка в окне приложения", L"Фоновая новогодняя мелодия при открытых настройках", data_.nyMusicOnStart, toggleAnim_[27], hovR, hair); break;
                case 7: drawSubAction(rr, L"Папка настроек и профилей", L"Открыть %APPDATA%\\NexusFlow в Проводнике Windows", L"Открыть", hovR, hair, false); break;
                case 8: drawSubAction(rr, L"Перезапустить Панель задач (Explorer)", L"Перезапускает explorer.exe при сбоях оболочки Windows", L"Перезапуск", hovR, hair, false); break;
                }
            } else if (ap.id == 14) {
                switch (r) {
                case 0: DrawSubToggleRow(rr, L"Уведомления с телефона на Остров (Wi-Fi)", L"Телефон и ПК должны быть в одной сети Wi-Fi", data_.phoneBridgeEnabled, toggleAnim_[56], hovR, hair); break;
                case 1: DrawSubToggleRow(rr, L"Дистанционное управление питанием ПК", L"Разрешить выключение / сон с телефона и передавать MAC для Wake-on-LAN", data_.phoneRemotePower, toggleAnim_[57], hovR, hair); break;
                case 2: DrawInputRow(rr, L"Код с экрана телефона (6 цифр)", L"Введите 6 цифр из приложения NexusFlow Mobile", data_.phonePairCode, focusedInput_ == 3); break;
                case 3: {
                    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                    renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                            D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    DrawLabel(phoneBridgeStatus_.c_str(),
                              D2D1::RectF(rr.left + 24.0f, rr.top + 5.0f, rr.right - 310.0f, rr.top + 28.0f),
                              pillFormat_, phoneBridgeConnected_ ? NexusTheme::C255(52, 211, 153) : theme_.text,
                              DWRITE_TEXT_ALIGNMENT_LEADING);
                    DrawLabel(L"Включение выключенного ПК требует Wake-on-LAN в BIOS (лучше по кабелю)",
                              D2D1::RectF(rr.left + 24.0f, rr.top + 27.0f, rr.right - 310.0f, rr.bottom - 4.0f),
                              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                    drawSubBtn(WeatherSearchBtnRect(rr), L"Подключить", true);
                    drawSubBtn(WeatherRefreshBtnRect(rr), L"Отвязать", false);
                    break;
                }
                }
            } else if (ap.id == 15) {
                switch (r) {
                case 0:
                    DrawSubToggleRow(rr, L"Автоприём файлов с телефона",
                                     L"Если выкл. — файлы принимаются в этом разделе по кнопке «Принять»",
                                     data_.phoneAutoAcceptFiles, toggleAnim_[64], hovR, hair);
                    break;
                case 1: {
                    if (hair) {
                        brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                        renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                                D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    }
                    std::wstring dirShow = phoneTransfer_.receiveDir.empty() ? L"Загрузки\\NexusFlow" : phoneTransfer_.receiveDir;
                    if (dirShow.size() > 46) dirShow = L"…" + dirShow.substr(dirShow.size() - 45);
                    DrawLabel(L"Папка сохранения файлов",
                              D2D1::RectF(rr.left + 24.0f, rr.top + 5.0f, rr.right - 302.0f, rr.top + 28.0f),
                              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                    DrawLabel(dirShow.c_str(),
                              D2D1::RectF(rr.left + 24.0f, rr.top + 27.0f, rr.right - 302.0f, rr.bottom - 4.0f),
                              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                    drawSubBtn(WeatherSearchBtnRect(rr), L"Выбрать", false);
                    drawSubBtn(WeatherRefreshBtnRect(rr), L"Открыть", false);
                    break;
                }
                case 2: {
                    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                    renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                            D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    std::wstring hdr = phoneTransfer_.lastReceivedText.empty()
                        ? L"Тексты с телефона (пока пусто)"
                        : (L"Принят текст (" + std::to_wstring(phoneTransfer_.lastReceivedText.size()) + L" симв.)");
                    std::wstring snip = phoneTransfer_.lastReceivedText.empty()
                        ? L"Скопируйте/отправьте большой текст в приложении на телефоне"
                        : phoneTransfer_.lastReceivedText;
                    for (auto& ch : snip) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
                    if (snip.size() > 54) snip = snip.substr(0, 53) + L"…";
                    DrawLabel(hdr.c_str(),
                              D2D1::RectF(rr.left + 24.0f, rr.top + 6.0f, rr.right - 302.0f, rr.top + 28.0f),
                              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                    DrawLabel(snip.c_str(),
                              D2D1::RectF(rr.left + 24.0f, rr.top + 29.0f, rr.right - 302.0f, rr.bottom - 4.0f),
                              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                    drawSubBtn(WeatherSearchBtnRect(rr), L"Копировать", false);
                    drawSubBtn(WeatherRefreshBtnRect(rr), L"Буфер → Тел", true);
                    break;
                }
                case 3: {
                    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                    renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                            D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    DrawLabel(L"Отправить сообщение / текст на телефон",
                              D2D1::RectF(rr.left + 24.0f, rr.top + 7.0f, rr.right - 24.0f, rr.top + 27.0f),
                              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                    const D2D1_RECT_F inR = PhoneSendMsgInputRect(rr);
                    const bool foc = (focusedInput_ == 4);
                    FillRound(inR, 10.0f, theme_.inputBg);
                    StrokeRound(inR, 10.0f, foc ? theme_.accent : (foc ? theme_.borderStrong : theme_.border), foc ? 1.5f : 1.0f);
                    std::wstring val = data_.phoneSendText;
                    if (val.size() > 64) val = L"…" + val.substr(val.size() - 63);
                    const bool empty = val.empty();
                    if (empty && !foc) {
                        DrawLabel(L"Введите или вставьте (Ctrl+V) большой текст · Enter",
                                  D2D1::RectF(inR.left + 12.0f, inR.top, inR.right - 36.0f, inR.bottom),
                                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                    } else {
                        std::wstring disp = val + ((foc && !inputAllSelected_ && (GetTickCount64() / 520) % 2 == 0) ? L"|" : L"");
                        DrawLabel(disp.c_str(),
                                  D2D1::RectF(inR.left + 12.0f, inR.top, inR.right - 36.0f, inR.bottom),
                                  subtitleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                    }
                    if (!data_.phoneSendText.empty()) {
                        const D2D1_RECT_F clR = InputClearRect(inR);
                        DrawLabel(L"×", clR, pillFormat_, HitTest(clR, hoverX_, hoverY_) ? theme_.text : theme_.muted);
                    }
                    drawSubBtn(PhoneSendMsgBtnRect(rr), L"Отправить", true);
                    break;
                }
                case 4:
                    drawSubAction(rr, L"Отправить файл на телефон (без сжатия)",
                                  L"Любой размер по Wi-Fi · можно также перетащить файл в это окно",
                                  L"Выбрать файл", hovR, hair, true);
                    break;
                case 5: {
                    brush_->SetColor(NexusTheme::WithA(theme_.border, 0.72f));
                    renderTarget_->DrawLine(D2D1::Point2F(rr.left + 16.0f, rr.top),
                                            D2D1::Point2F(rr.right - 16.0f, rr.top), brush_, 1.0f);
                    if (phoneTransfer_.hasPendingOffer) {
                        wchar_t szb[64]{};
                        double mb = phoneTransfer_.pendingOfferBytes / 1048576.0;
                        if (mb >= 1.0) _snwprintf_s(szb, _TRUNCATE, L"%.1f МБ", mb);
                        else _snwprintf_s(szb, _TRUNCATE, L"%llu КБ", static_cast<unsigned long long>(std::max<uint64_t>(1, phoneTransfer_.pendingOfferBytes / 1024ULL)));
                        std::wstring ttl = L"Входящий файл: " + phoneTransfer_.pendingOfferName + L" (" + szb + L")";
                        DrawLabel(ttl.c_str(),
                                  D2D1::RectF(rr.left + 24.0f, rr.top + 6.0f, rr.right - 302.0f, rr.top + 28.0f),
                                  pillFormat_, NexusTheme::C255(250, 198, 72), DWRITE_TEXT_ALIGNMENT_LEADING);
                        DrawLabel(L"Ожидает подтверждения приёма в приложении",
                                  D2D1::RectF(rr.left + 24.0f, rr.top + 29.0f, rr.right - 302.0f, rr.bottom - 4.0f),
                                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                        drawSubBtn(WeatherSearchBtnRect(rr), L"Принять", true);
                        drawSubBtn(WeatherRefreshBtnRect(rr), L"Отклонить", false);
                    } else if (phoneTransfer_.xferActive) {
                        int pct = (phoneTransfer_.xferTotal > 0)
                            ? static_cast<int>(std::min<uint64_t>(100ULL, (phoneTransfer_.xferDone * 100ULL) / phoneTransfer_.xferTotal))
                            : 0;
                        wchar_t pb[128]{};
                        _snwprintf_s(pb, _TRUNCATE, L"%s %s (%d%% · %.1f МБ/с)",
                                     phoneTransfer_.xferUpload ? L"Отправка:" : L"Приём:",
                                     phoneTransfer_.xferName.c_str(), pct, phoneTransfer_.xferMbps);
                        DrawLabel(pb,
                                  D2D1::RectF(rr.left + 24.0f, rr.top + 6.0f, rr.right - 302.0f, rr.top + 28.0f),
                                  pillFormat_, NexusTheme::C255(52, 211, 153), DWRITE_TEXT_ALIGNMENT_LEADING);
                        DrawLabel(L"Потоковая передача без сжатия по Wi-Fi",
                                  D2D1::RectF(rr.left + 24.0f, rr.top + 29.0f, rr.right - 302.0f, rr.bottom - 4.0f),
                                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                        drawSubBtn(WeatherRefreshBtnRect(rr), L"В папке", false);
                    } else {
                        std::wstring st = phoneTransfer_.lastTransferStatus.empty()
                            ? L"Статус передачи: ожидание файлов"
                            : phoneTransfer_.lastTransferStatus;
                        DrawLabel(st.c_str(),
                                  D2D1::RectF(rr.left + 24.0f, rr.top + 6.0f, rr.right - 302.0f, rr.top + 28.0f),
                                  pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
                        DrawLabel(L"Уведомление приходит на Остров, приём и открытие — здесь",
                                  D2D1::RectF(rr.left + 24.0f, rr.top + 29.0f, rr.right - 302.0f, rr.bottom - 4.0f),
                                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
                        if (!phoneTransfer_.lastReceivedFilePath.empty()) {
                            drawSubBtn(WeatherSearchBtnRect(rr), L"Открыть файл", true);
                        }
                        drawSubBtn(WeatherRefreshBtnRect(rr), L"Папка", false);
                    }
                    break;
                }
                }
            }
        }
        renderTarget_->PopAxisAlignedClip();
    }

    DrawScrollbar(kViewTop, kViewBottom, maxScroll, scrollMain_);
    renderTarget_->PopAxisAlignedClip();
}

void NexusUI::DrawIslandTab() { DrawTabContent(); }
void NexusUI::DrawWidgetsTab() { DrawTabContent(); }
void NexusUI::DrawFestiveTab() { DrawTabContent(); }
void NexusUI::DrawSystemTab() { DrawTabContent(); }

void NexusUI::DrawCursorsTab() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    DrawGlassCard(backR, 12.0f, hovBack);
    DrawLabel(L"<  Система", backR, tabFormat_, hovBack ? theme_.accent : theme_.text);

    DrawLabel(L"Наборы курсоров",
              Rect(204.0f, 114.0f, 440.0f, 32.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Перетащите папку или архив — наборы применяются сразу, без перезагрузки",
              Rect(206.0f, 144.0f, 640.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F dropR = CursorsDropZoneRect();
    const bool hovDrop = HitTest(dropR, hoverX_, hoverY_);
    FillRound(dropR, 16.0f, NexusTheme::WithA(theme_.accent, hovDrop ? 0.14f : 0.07f));
    StrokeRound(dropR, 16.0f,
                hovDrop ? theme_.accent : NexusTheme::WithA(theme_.accent, 0.55f),
                1.8f, dashStroke_);
    DrawLabel(L"Перетащите папку с курсорами или архив",
              Rect(dropR.left + 20.0f, dropR.top + 20.0f, kContentW - 40.0f, 32.0f),
              tabFormat_, theme_.text);
    DrawLabel(L"ZIP, RAR и 7Z поддерживаются · наборы применяются сразу, без перезагрузки",
              Rect(dropR.left + 20.0f, dropR.top + 54.0f, kContentW - 40.0f, 24.0f),
              subtitleFormat_, theme_.muted);

    auto drawSmallAction = [&](const D2D1_RECT_F& r, const wchar_t* label, bool accent) {
        const bool hov = HitTest(r, hoverX_, hoverY_);
        FillRound(r, 12.0f, accent ? theme_.accent : (hov ? theme_.rowHover : theme_.panel2));
        StrokeRound(r, 12.0f, (accent || hov) ? theme_.accent : theme_.border, 1.0f);
        DrawLabel(label, r, pillFormat_, accent ? theme_.accentText : theme_.text);
    };
    drawSmallAction(CursorsAddFolderRect(), L"+ Добавить папку", true);
    drawSmallAction(CursorsAddArchiveRect(), L"+ Добавить архив", false);
    drawSmallAction(CursorsResetWinRect(), L"Сбросить на Windows", false);

    ClampScroll();
    renderTarget_->PushAxisAlignedClip(D2D1::RectF(0.0f, kCursorsListTop, kCanvasW, kCursorsListBottom),
                                       D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (cursorPacks_.empty()) {
        const D2D1_RECT_F emptyR = Rect(kContentLeft, kCursorsListTop + 12.0f, kContentW, 84.0f);
        DrawGlassCard(emptyR, 14.0f, false);
        DrawLabel(L"Наборы курсоров пока не добавлены",
                  Rect(emptyR.left + 20.0f, emptyR.top + 16.0f, kContentW - 40.0f, 28.0f),
                  tabFormat_, theme_.text);
        DrawLabel(L"Перетащите папку или архив выше, либо нажмите «+ Добавить папку» / «+ Добавить архив».",
                  Rect(emptyR.left + 20.0f, emptyR.top + 44.0f, kContentW - 40.0f, 24.0f),
                  subtitleFormat_, theme_.muted);
    } else {
        for (int i = 0; i < static_cast<int>(cursorPacks_.size()); ++i) {
            const auto& pack = cursorPacks_[i];
            const D2D1_RECT_F card = CursorsPackCardRect(i, scrollCursors_);
            if (card.bottom < kCursorsListTop || card.top > kCursorsListBottom) continue;
            const bool hovCard = HitTest(card, hoverX_, hoverY_);
            DrawGlassCard(card, 14.0f, hovCard, pack.active);

            DrawLabel(pack.name.c_str(),
                      D2D1::RectF(card.left + 20.0f, card.top + 8.0f, card.right - 240.0f, card.top + 34.0f),
                      tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

            wchar_t sub[128]{};
            if (pack.active) swprintf_s(sub, L"Активен · файлов курсоров: %d", pack.fileCount);
            else swprintf_s(sub, L"Файлов курсоров: %d", pack.fileCount);
            DrawLabel(sub,
                      D2D1::RectF(card.left + 20.0f, card.top + 32.0f, card.right - 240.0f, card.bottom - 6.0f),
                      subtitleFormat_, pack.active ? theme_.accent : theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

            const D2D1_RECT_F applyR = CursorsPackApplyRect(card);
            const bool hovApply = HitTest(applyR, hoverX_, hoverY_);
            FillRound(applyR, 10.0f, pack.active ? NexusTheme::WithA(theme_.accent, 0.22f) : (hovApply ? theme_.accent : theme_.panel2));
            StrokeRound(applyR, 10.0f, (pack.active || hovApply) ? theme_.accent : theme_.border, 1.0f);
            DrawLabel(pack.active ? L"Активен" : L"Применить", applyR, pillFormat_,
                      pack.active ? theme_.accent : (hovApply ? theme_.accentText : theme_.text));

            const D2D1_RECT_F delR = CursorsPackDeleteRect(card);
            const bool hovDel = HitTest(delR, hoverX_, hoverY_);
            FillRound(delR, 10.0f, hovDel ? theme_.danger : theme_.panel2);
            StrokeRound(delR, 10.0f, hovDel ? theme_.danger : theme_.border, 1.0f);
            DrawLabel(L"×", delR, buttonFormat_, hovDel ? theme_.dangerText : theme_.muted);
        }
    }

    DrawScrollbar(kCursorsListTop, kCursorsListBottom, MaxScrollForCursors(), scrollCursors_);
    renderTarget_->PopAxisAlignedClip();
}

void NexusUI::DrawSelectionTab() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    DrawGlassCard(backR, 12.0f, hovBack);
    DrawLabel(L"<  Система", backR, tabFormat_, hovBack ? theme_.accent : theme_.text);

    DrawLabel(L"Цвет выделения Windows",
              Rect(204.0f, 114.0f, 440.0f, 32.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Меняет системный цвет рамок и выделения текста в Windows",
              Rect(206.0f, 144.0f, 640.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    for (int i = 0; i < kColorPresetCount; ++i) {
        const D2D1_RECT_F tile = SelectionTileRect(i);
        const bool selected = (_wcsicmp(kColorPresets[i].rgb, data_.selectionColor.c_str()) == 0);
        const bool hovered = HitTest(tile, hoverX_, hoverY_);
        DrawGlassCard(tile, 14.0f, hovered, selected);

        const D2D1_RECT_F sw = Rect(tile.left + 14.0f, tile.top + 13.0f, tile.right - tile.left - 28.0f, 30.0f);
        FillRound(sw, 8.0f, ParseRgbColor(kColorPresets[i].rgb));
        StrokeRound(sw, 8.0f, NexusTheme::WithA(D2D1::ColorF(1,1,1), 0.30f), 1.0f);
        DrawLabel(kColorPresets[i].name,
                  Rect(tile.left + 8.0f, sw.bottom + 5.0f, tile.right - tile.left - 16.0f, 26.0f),
                  pillFormat_, selected ? theme_.text : theme_.muted);
    }

    const D2D1_RECT_F pickR = SelectionActionRowRect(0);
    DrawActionRow(pickR, L"Свой цвет выделения из палитры Windows",
                  (L"Меняет системный цвет выделения текста и рамок · RGB: " + data_.selectionColor).c_str(),
                  L"Палитра...", HitTest(pickR, hoverX_, hoverY_), true);

    auto drawSelBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, bool accent) {
        const bool hov = HitTest(r, hoverX_, hoverY_);
        FillRound(r, 12.0f, accent ? theme_.accent : (hov ? theme_.rowHover : theme_.panel2));
        StrokeRound(r, 12.0f, (accent || hov) ? theme_.accent : theme_.border, 1.0f);
        DrawLabel(label, r, buttonFormat_, accent ? theme_.accentText : theme_.text);
    };
    drawSelBtn(SelectionTabBtn(0), L"Применить цвет", true);
    drawSelBtn(SelectionTabBtn(1), L"Откатить", false);
    drawSelBtn(SelectionTabBtn(2), L"Стандартный", false);
}

void NexusUI::DrawDevsUI() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    DrawGlassCard(backR, 12.0f, hovBack);
    DrawLabel(L"<  Настройки", backR, tabFormat_, hovBack ? theme_.accent : theme_.text);

    DrawLabel(L"Разработчики",
              Rect(198.0f, 114.0f, 360.0f, 32.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Команда и вклад в развитие NexusFlow",
              Rect(200.0f, 144.0f, 520.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F card1 = Rect(kContentLeft, 188.0f, kContentW, 114.0f);
    DrawGlassCard(card1, 16.0f, false, true);
    DrawLabel(L"Главный разработчик",
              Rect(card1.left + 26.0f, card1.top + 18.0f, card1.right - 52.0f, 24.0f),
              subtitleFormat_, theme_.accent, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Rens45",
              Rect(card1.left + 26.0f, card1.top + 44.0f, card1.right - 52.0f, 44.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F card2 = Rect(kContentLeft, 320.0f, kContentW, 114.0f);
    DrawGlassCard(card2, 16.0f, false);
    DrawLabel(L"Очень помогли в разработке",
              Rect(card2.left + 26.0f, card2.top + 18.0f, card2.right - 52.0f, 24.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"! wift  •  rotting",
              Rect(card2.left + 26.0f, card2.top + 44.0f, card2.right - 52.0f, 44.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F card3 = Rect(kContentLeft, 452.0f, kContentW, 102.0f);
    DrawGlassCard(card3, 16.0f, false);
    DrawLabel(L"NexusFlow",
              Rect(card3.left + 26.0f, card3.top + 18.0f, card3.right - 52.0f, 30.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Лёгкий 3D Alt+Tab переключатель окон, наборы курсоров и громкость приложений на Панели задач.",
              Rect(card3.left + 26.0f, card3.top + 48.0f, card3.right - 52.0f, 28.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
}

void NexusUI::DrawNotifStatsUI() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    DrawGlassCard(backR, 12.0f, hovBack);
    DrawLabel(L"<  Остров", backR, tabFormat_, hovBack ? theme_.accent : theme_.text);

    std::wstring hdr = L"Статистика уведомлений";
    if (!notifStats_.dateStr.empty()) hdr += L" · " + notifStats_.dateStr;
    DrawLabel(hdr.c_str(),
              Rect(198.0f, 114.0f, 640.0f, 32.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Кто, когда, откуда писал сегодня · активность дня по часам и источникам",
              Rect(200.0f, 144.0f, 700.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    // 4 KPI Cards
    const float gap = 12.0f;
    const float kpiW = (kContentW - gap * 3.0f) / 4.0f;
    const float kpiY = 180.0f;
    const float kpiH = 84.0f;
    auto drawKpi = [&](int idx, const wchar_t* title, const std::wstring& val, const std::wstring& sub, bool accentVal) {
        const D2D1_RECT_F rc = Rect(kContentLeft + idx * (kpiW + gap), kpiY, kpiW, kpiH);
        DrawGlassCard(rc, 14.0f, false, accentVal);
        DrawLabel(title, Rect(rc.left + 14.0f, rc.top + 10.0f, kpiW - 28.0f, 18.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(val.c_str(), Rect(rc.left + 14.0f, rc.top + 30.0f, kpiW - 28.0f, 26.0f),
                  tabFormat_, accentVal ? theme_.accent : theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(sub.c_str(), Rect(rc.left + 14.0f, rc.top + 56.0f, kpiW - 28.0f, 18.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    };

    wchar_t splitBuf[64]{};
    swprintf_s(splitBuf, L"Телефон: %d · ПК: %d", notifStats_.phoneToday, notifStats_.pcToday);
    drawKpi(0, L"Всего за день", std::to_wstring(notifStats_.totalToday), splitBuf, true);

    std::wstring topAppName = notifStats_.topApp.empty() ? L"—" : notifStats_.topApp;
    std::wstring topAppSub = notifStats_.topAppCount > 0 ? (std::to_wstring(notifStats_.topAppCount) + L" сообщ.") : L"Пока нет";
    drawKpi(1, L"Откуда больше", topAppName, topAppSub, false);

    std::wstring topSnd = notifStats_.topSender.empty() ? L"—" : notifStats_.topSender;
    std::wstring topSndSub = notifStats_.topSenderCount > 0 ? (std::to_wstring(notifStats_.topSenderCount) + L" раз") : L"Нет данных";
    drawKpi(2, L"Кто писал чаще", topSnd, topSndSub, false);

    std::wstring peakLbl = L"—";
    std::wstring peakSub = L"Без пика";
    if (notifStats_.peakHour >= 0 && notifStats_.peakHourCount > 0) {
        wchar_t pb[32]{};
        swprintf_s(pb, L"%02d:00–%02d:59", notifStats_.peakHour, notifStats_.peakHour);
        peakLbl = pb;
        peakSub = std::to_wstring(notifStats_.peakHourCount) + L" уведомл.";
    }
    drawKpi(3, L"Пик активности", peakLbl, peakSub, false);

    // 2 Analytics Cards: 24h Hourly Histogram + Top Sources
    const float anaY = 276.0f;
    const float anaH = 132.0f;
    const float leftW = kContentW * 0.49f;
    const float rightW = kContentW - leftW - 12.0f;
    const D2D1_RECT_F hrCard = Rect(kContentLeft, anaY, leftW, anaH);
    const D2D1_RECT_F srcCard = Rect(hrCard.right + 12.0f, anaY, rightW, anaH);

    DrawGlassCard(hrCard, 14.0f, false);
    DrawLabel(L"Активность по часам дня (00–23)",
              Rect(hrCard.left + 16.0f, hrCard.top + 10.0f, leftW - 32.0f, 20.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    int maxHr = 1;
    for (int h = 0; h < 24; ++h) maxHr = std::max(maxHr, notifStats_.hourlyCounts[h]);
    const float plotL = hrCard.left + 16.0f;
    const float plotR = hrCard.right - 16.0f;
    const float plotB = hrCard.bottom - 26.0f;
    const float plotH = 66.0f;
    const float stepW = (plotR - plotL) / 24.0f;
    for (int h = 0; h < 24; ++h) {
        const float bw = std::max(4.0f, stepW - 4.0f);
        const float bx = plotL + h * stepW + 2.0f;
        const int cnt = notifStats_.hourlyCounts[h];
        const float frac = (cnt > 0) ? std::max(0.12f, static_cast<float>(cnt) / static_cast<float>(maxHr)) : 0.05f;
        const float bh = plotH * frac;
        D2D1_COLOR_F bc = (cnt <= 0) ? theme_.toggleOff
                          : (h == notifStats_.peakHour ? theme_.accent : NexusTheme::WithA(theme_.accent, 0.58f));
        FillRound(D2D1::RectF(bx, plotB - bh, bx + bw, plotB), 2.5f, bc);
    }
    DrawLabel(L"00       06       12       18       23",
              Rect(plotL, plotB + 3.0f, plotR - plotL, 18.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_CENTER);

    DrawGlassCard(srcCard, 14.0f, false);
    DrawLabel(L"Откуда больше уведомлений",
              Rect(srcCard.left + 16.0f, srcCard.top + 10.0f, rightW - 32.0f, 20.0f),
              pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (notifStats_.sources.empty()) {
        DrawLabel(L"Уведомления ещё не приходили за сегодня",
                  Rect(srcCard.left + 16.0f, srcCard.top + 48.0f, rightW - 32.0f, 32.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        const int maxSrc = std::max(1, notifStats_.sources[0].count);
        const int showN = std::min<int>(4, static_cast<int>(notifStats_.sources.size()));
        for (int i = 0; i < showN; ++i) {
            const auto& s = notifStats_.sources[i];
            const float sy = srcCard.top + 36.0f + i * 22.0f;
            std::wstring lbl = s.app + L" (" + s.origin + L")";
            DrawLabel(lbl.c_str(), Rect(srcCard.left + 16.0f, sy, 175.0f, 18.0f),
                      subtitleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
            const float barX = srcCard.left + 196.0f;
            const float barMaxW = std::max(40.0f, rightW - 252.0f);
            const float frac = static_cast<float>(s.count) / static_cast<float>(maxSrc);
            FillRound(Rect(barX, sy + 4.0f, barMaxW, 10.0f), 5.0f, theme_.inputBg);
            uint32_t hex = s.color ? s.color : 0x38BDF8;
            D2D1_COLOR_F sc = NexusTheme::C255((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF);
            FillRound(Rect(barX, sy + 4.0f, std::max(8.0f, barMaxW * frac), 10.0f), 5.0f, sc);
            DrawLabel(std::to_wstring(s.count).c_str(),
                      Rect(srcCard.right - 52.0f, sy, 36.0f, 18.0f),
                      subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
    }

    // Filter Strip
    wchar_t f0[40]{}, f1[40]{}, f2[40]{};
    swprintf_s(f0, L"Все (%d)", notifStats_.totalToday);
    swprintf_s(f1, L"Телефон (%d)", notifStats_.phoneToday);
    swprintf_s(f2, L"ПК (%d)", notifStats_.pcToday);
    const wchar_t* fLbls[3] = {f0, f1, f2};
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F fr = Rect(kContentLeft + i * 138.0f, 418.0f, 128.0f, 30.0f);
        const bool active = (notifFilterMode_ == i);
        const bool hov = HitTest(fr, hoverX_, hoverY_);
        FillRound(fr, 10.0f, active ? theme_.accent : (hov ? theme_.rowHover : theme_.panel2));
        StrokeRound(fr, 10.0f, active ? theme_.accent : theme_.border, 1.0f);
        DrawLabel(fLbls[i], fr, subtitleFormat_, active ? theme_.accentText : theme_.text);
    }
    DrawLabel(L"Клик по строке копирует сообщение",
              Rect(kContentRight - 280.0f, 422.0f, 280.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // Scrollable History List
    const float listTop = 460.0f;
    const float listBottom = kViewBottom;
    std::vector<const NotifStatEntryUi*> visible;
    for (const auto& e : notifStats_.recent) {
        if (notifFilterMode_ == 1 && e.origin != L"Телефон") continue;
        if (notifFilterMode_ == 2 && e.origin != L"ПК") continue;
        visible.push_back(&e);
    }

    const D2D1_RECT_F clipR = D2D1::RectF(kContentLeft, listTop, kContentRight, listBottom);
    renderTarget_->PushAxisAlignedClip(clipR, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (visible.empty()) {
        DrawGlassCard(Rect(kContentLeft, listTop + 8.0f, kContentW, 86.0f), 14.0f, false);
        DrawLabel(L"История уведомлений за сегодня пуста — как только придут сообщения с телефона или ПК, они появятся здесь.",
                  Rect(kContentLeft + 24.0f, listTop + 24.0f, kContentW - 48.0f, 46.0f),
                  wrapFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        for (size_t i = 0; i < visible.size(); ++i) {
            const float ry = listTop + 4.0f + static_cast<float>(i) * 62.0f - scrollNotifStats_;
            if (ry + 54.0f < listTop || ry > listBottom) continue;
            const auto& e = *visible[i];
            const D2D1_RECT_F rowR = Rect(kContentLeft, ry, kContentW - 10.0f, 54.0f);
            const bool hov = HitTest(rowR, hoverX_, hoverY_) && hoverY_ >= listTop && hoverY_ <= listBottom;
            DrawGlassCard(rowR, 12.0f, hov);

            uint32_t hex = e.color ? e.color : 0x38BDF8;
            D2D1_COLOR_F dotC = NexusTheme::C255((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF);
            FillRound(Rect(rowR.left + 12.0f, rowR.top + 12.0f, 5.0f, 30.0f), 2.5f, dotC);

            std::wstring meta = e.timeStr + L" · " + e.origin + L" · " + e.app;
            DrawLabel(e.sender.c_str(),
                      Rect(rowR.left + 26.0f, rowR.top + 6.0f, 500.0f, 22.0f),
                      pillFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
            DrawLabel(meta.c_str(),
                      Rect(rowR.right - 340.0f, rowR.top + 6.0f, 326.0f, 20.0f),
                      subtitleFormat_, dotC, DWRITE_TEXT_ALIGNMENT_TRAILING);
            std::wstring msgShow = e.body.empty() ? L"(без текста)" : e.body;
            DrawLabel(msgShow.c_str(),
                      Rect(rowR.left + 26.0f, rowR.top + 28.0f, rowR.right - rowR.left - 42.0f, 20.0f),
                      subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
    renderTarget_->PopAxisAlignedClip();
    DrawScrollbar(listTop, listBottom, MaxScrollForNotifStats(), scrollNotifStats_);
}

void NexusUI::DrawMemoryUI() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    DrawGlassCard(backR, 12.0f, hovBack);
    DrawLabel(L"<  Настройки", backR, tabFormat_, hovBack ? theme_.accent : theme_.text);

    DrawLabel(L"Память и производительность",
              Rect(198.0f, 114.0f, 480.0f, 32.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Состояние процесса в реальном времени и контроль лимита Watchdog",
              Rect(200.0f, 144.0f, 640.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    // Watchdog progress card
    const D2D1_RECT_F gaugeCard = Rect(kContentLeft, 188.0f, kContentW, 134.0f);
    DrawGlassCard(gaugeCard, 16.0f, false, true);

    DrawLabel(L"Рабочий набор RAM (Working Set)",
              Rect(gaugeCard.left + 26.0f, gaugeCard.top + 18.0f, 420.0f, 28.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    wchar_t ratioBuf[96]{};
    swprintf_s(ratioBuf, L"%.1f МБ  /  320 МБ", memWorkingMB_);
    DrawLabel(ratioBuf,
              Rect(gaugeCard.right - 260.0f, gaugeCard.top + 18.0f, 234.0f, 28.0f),
              tabFormat_, theme_.accent, DWRITE_TEXT_ALIGNMENT_TRAILING);

    const float ratio = std::clamp(static_cast<float>(memWorkingMB_ / 320.0), 0.02f, 1.0f);
    const D2D1_RECT_F barBg = Rect(gaugeCard.left + 26.0f, gaugeCard.top + 60.0f, kContentW - 52.0f, 16.0f);
    const D2D1_RECT_F barFill = Rect(barBg.left, barBg.top, (barBg.right - barBg.left) * ratio, 16.0f);
    FillRound(barBg, 8.0f, theme_.inputBg);
    StrokeRound(barBg, 8.0f, theme_.border, 1.0f);
    const D2D1_COLOR_F fillCol = (memWorkingMB_ > 250.0) ? theme_.danger : theme_.accent;
    FillRound(barFill, 8.0f, fillCol);

    const wchar_t* statusStr = (memWorkingMB_ <= 170.0)
        ? L"Оптимально · нормальное потребление памяти"
        : ((memWorkingMB_ <= 265.0) ? L"Умеренная нагрузка" : L"Близко к порогу защиты от утечек (320 МБ)");
    DrawLabel(statusStr,
              Rect(gaugeCard.left + 26.0f, gaugeCard.top + 90.0f, 440.0f, 24.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    wchar_t wdBuf[96]{};
    swprintf_s(wdBuf, L"Watchdog: %s", memWatchdogOn_ ? L"Включён" : L"Выключен");
    DrawLabel(wdBuf,
              Rect(gaugeCard.right - 260.0f, gaugeCard.top + 90.0f, 234.0f, 24.0f),
              subtitleFormat_, memWatchdogOn_ ? theme_.accent : theme_.muted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // 3 metric tiles
    const float gap = 14.0f;
    const float tileW = (kContentW - gap * 2.0f) / 3.0f;
    const float tileY = 340.0f;
    const float tileH = 114.0f;
    auto drawStatTile = [&](int idx, const wchar_t* title, const wchar_t* val, const wchar_t* sub, bool accentVal) {
        const D2D1_RECT_F tile = Rect(kContentLeft + idx * (tileW + gap), tileY, tileW, tileH);
        DrawGlassCard(tile, 16.0f, false);
        DrawLabel(title, Rect(tile.left + 22.0f, tile.top + 16.0f, tileW - 44.0f, 22.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(val, Rect(tile.left + 22.0f, tile.top + 42.0f, tileW - 44.0f, 36.0f),
                  titleFormat_, accentVal ? theme_.accent : theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(sub, Rect(tile.left + 22.0f, tile.top + 80.0f, tileW - 44.0f, 20.0f),
                  subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    };

    wchar_t v1[64]{}, v2[64]{}, v3[64]{}, s3[64]{};
    swprintf_s(v1, L"%.1f МБ", memWorkingMB_);
    swprintf_s(v2, L"%.1f МБ", memPeakMB_);
    swprintf_s(v3, L"%.1f МБ", memPrivateMB_);
    swprintf_s(s3, L"PID процесса: %lu", memPid_);
    drawStatTile(0, L"Текущая RAM", v1, L"Working Set", true);
    drawStatTile(1, L"Пиковая RAM", v2, L"Максимум за сеанс", false);
    drawStatTile(2, L"Приватная память", v3, s3, false);

    const D2D1_RECT_F infoCard = Rect(kContentLeft, 472.0f, kContentW, 92.0f);
    DrawGlassCard(infoCard, 16.0f, false);
    DrawLabel(L"Безопасная очистка рабочего набора",
              Rect(infoCard.left + 26.0f, infoCard.top + 18.0f, kContentW - 52.0f, 26.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Кнопка «Очистить память» ниже освобождает неиспользуемые страницы памяти процесса (EmptyWorkingSet).",
              Rect(infoCard.left + 26.0f, infoCard.top + 46.0f, kContentW - 52.0f, 24.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
}

void NexusUI::DrawAboutUI() {
    const D2D1_RECT_F backR = SubBackRect();
    const bool hovBack = HitTest(backR, hoverX_, hoverY_);
    DrawGlassCard(backR, 12.0f, hovBack);
    DrawLabel(L"<  Настройки", backR, tabFormat_, hovBack ? theme_.accent : theme_.text);

    DrawLabel(L"С Новым годом! · NexusFlow 2.5",
              Rect(198.0f, 114.0f, 460.0f, 32.0f),
              titleFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(L"Версия 2.5.0 · Живой Остров, быстрый ответ телефону, игры и переводчик",
              Rect(200.0f, 144.0f, 640.0f, 22.0f),
              subtitleFormat_, theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);

    const float viewTop = 180.0f;
    const float viewBottom = 724.0f;
    ClampScroll();
    renderTarget_->PushAxisAlignedClip(D2D1::RectF(0.0f, viewTop, kCanvasW, viewBottom),
                                       D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    auto drawWrap = [&](const wchar_t* text, const D2D1_RECT_F& r, const D2D1_COLOR_F& col) {
        if (!wrapFormat_ || !text) return;
        brush_->SetColor(col);
        renderTarget_->DrawTextW(text, static_cast<UINT32>(wcslen(text)), wrapFormat_, r, brush_,
                                 D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    const float yBase = viewTop + 4.0f - scrollAbout_;

    // 1. Festive Greeting & Overview Card
    const D2D1_RECT_F intro = Rect(kContentLeft, yBase, kContentW, 142.0f);
    DrawGlassCard(intro, 16.0f, false, true);
    DrawLabel(L"\u2744 С Новым годом! Добро пожаловать в NexusFlow 2.5.0",
              Rect(intro.left + 24.0f, intro.top + 14.0f, kContentW - 48.0f, 26.0f),
              tabFormat_, theme_.accent, DWRITE_TEXT_ALIGNMENT_LEADING);
    drawWrap(L"Живой Остров 2.5: мини-питомец (Кот, Мишка в ушанке, Квант-Бот), быстрый ответ на уведомления телефона с ПК, "
             L"переводчик и калькулятор (Ctrl+Alt+T), заметки (Ctrl+Alt+N), прогресс загрузок и GPU°/Пинг только в играх.",
             Rect(intro.left + 24.0f, intro.top + 44.0f, kContentW - 48.0f, 46.0f),
             theme_.text);

    auto drawBannerBtn = [&](const D2D1_RECT_F& btnR, const wchar_t* lbl, bool primary) {
        const bool hov = HitTest(btnR, hoverX_, hoverY_);
        FillRound(btnR, 10.0f, primary ? (hov ? theme_.accent2 : theme_.accent)
                                       : (hov ? theme_.rowHover : theme_.panel2));
        StrokeRound(btnR, 10.0f, primary ? theme_.accent : (hov ? theme_.accent : theme_.border), 1.0f);
        DrawLabel(lbl, btnR, pillFormat_, primary ? theme_.accentText : theme_.text);
    };
    drawBannerBtn(AboutBannerMusicRect(scrollAbout_),
                  nyMusicPlaying_ ? L"\u25A0 Остановить Last Christmas" : L"\u266A Включить Last Christmas", false);
    drawBannerBtn(AboutBannerComboRect(scrollAbout_),
                  L"\u2605 Включить весь новогодний стиль", true);
    drawBannerBtn(AboutBannerGoSettingsRect(scrollAbout_),
                  L"К настройкам  \u2192", false);

    // 2. Quick tutorial (2x2 grid)
    DrawLabel(L"Обучение — быстрый старт",
              Rect(kContentLeft + 4.0f, yBase + 158.0f, 400.0f, 24.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    struct TipItem { const wchar_t* title; const wchar_t* body; };
    const TipItem tips[4] = {
        {L"1. Живой питомец, загрузки и GPU° в играх",
         L"Выберите питомца в «Острове» (Кот / Мишка / Квант-Бот) — кликайте по нему! Температура GPU° и пинг (мс) видны только поверх игр, а гирлянда не закрывает Остров."},
        {L"2. Переводчик RU↔EN, калькулятор и заметки",
         L"Ctrl+Alt+T переводит выделенный текст/буфер или считает примеры, Ctrl+Alt+N закрепляет заметку на Острове, а караоке-текст песен доступен по кнопке ♪."},
        {L"3. Телефон на Острове и быстрый ответ",
         L"Подключите NexusFlow Mobile по 6-значному коду в Wi-Fi: на тосте уведомления нажмите «Ответить» для ответа прямо с ПК или «Прочит.»."},
        {L"4. Alt+Tab, растяг 1440×1080 и «Выкл. всё»",
         L"F1–F7 меняют темы в Alt+Tab (F2 — Nothing), Ctrl+Alt+R переключает 1440×1080 ↔ 16:9, а в шапке всегда есть кнопка «Выкл. всё»."},
    };
    const float gap = 14.0f;
    const float tipW = (kContentW - gap) * 0.5f;
    const float tipH = 108.0f;
    for (int i = 0; i < 4; ++i) {
        const int col = i % 2;
        const int row = i / 2;
        const D2D1_RECT_F card = Rect(kContentLeft + col * (tipW + gap),
                                      yBase + 188.0f + row * (tipH + 12.0f), tipW, tipH);
        if (card.bottom < viewTop || card.top > viewBottom) continue;
        DrawGlassCard(card, 14.0f, false);
        DrawLabel(tips[i].title,
                  Rect(card.left + 18.0f, card.top + 12.0f, tipW - 36.0f, 24.0f),
                  pillFormat_, theme_.accent, DWRITE_TEXT_ALIGNMENT_LEADING);
        drawWrap(tips[i].body,
                 Rect(card.left + 18.0f, card.top + 38.0f, tipW - 36.0f, tipH - 46.0f),
                 theme_.muted);
    }

    // 3. Changelog v1.0 -> v2.5.0
    DrawLabel(L"Что нового (история изменений с версии 1.0)",
              Rect(kContentLeft + 4.0f, yBase + 432.0f, 520.0f, 24.0f),
              tabFormat_, theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);

    struct VerItem { const wchar_t* title; const wchar_t* body; float y; float h; bool current; };
    const VerItem vers[5] = {
        {L"Версия 2.5.0 (Живой Остров и Связь · Текущая)",
         L"• Мини-питомец на Острове с 3 скинами (Кот, Мишка в ушанке, Квант-Бот) — реагирует на музыку, звонки, дождь, ночь и клики\n"
         L"• Быстрый переводчик RU↔EN и калькулятор (Ctrl+Alt+T), заметки-стикеры (Ctrl+Alt+N), прогресс загрузок (браузер/Steam) по контуру Острова\n"
         L"• Быстрый ответ «Ответить» / «Прочит.» на уведомления Android с ПК, GPU° и пинг в играх (скрыты на рабочем столе)\n"
         L"• Универсальные тексты песен (karaoke / lrclib + lyrics.ovh), гирлянда поверх программ всегда ниже Острова и Android APK в стиле темы ПК",
         464.0f, 174.0f, true},
        {L"Версия 2.0.0 (Масштабное обновление Nothing и Discord)",
         L"• Стиль и тема Nothing (Settings + Alt+Tab F2 + dot-matrix Остров), живой предпросмотр Острова, выбор города и свой цвет выделения\n"
         L"• Яркая подсветка мьюта + ник спикера Discord, безопасный тумблер 1440×1080 ↔ 16:9 (Ctrl+Alt+R) и кнопка «Выкл. всё»",
         650.0f, 128.0f, false},
        {L"Версия 1.4.0 (Динамический остров и 10 виджетов)",
         L"• «Динамический остров» Liquid Glass, WASAPI спектр, перехват тостов Windows и прямые датчики GPU (NVAPI/D3DKMT)\n"
         L"• 10 перетаскиваемых виджетов рабочего стола с сохранением при Win+D и «желе»-реакцией",
         790.0f, 108.0f, false},
        {L"Версия 1.3.0 (Новогодняя)",
         L"• Тема «Новый год», гирлянда, GPU-снег до 120 FPS с 3 скинами снегоуборщика и группировка Alt+Tab 2x/3x",
         910.0f, 94.0f, false},
        {L"Версия 1.0–1.2 (Старт и база кастомизации)",
         L"• 3D-переключатель Alt+Tab (18 стилей), менеджер курсоров (ZIP/RAR/7Z), 4 встроенных звука и мониторинг батарей",
         1016.0f, 94.0f, false},
    };
    for (const auto& v : vers) {
        const D2D1_RECT_F card = Rect(kContentLeft, yBase + v.y, kContentW, v.h);
        if (card.bottom < viewTop || card.top > viewBottom) continue;
        DrawGlassCard(card, 14.0f, false, v.current);
        DrawLabel(v.title,
                  Rect(card.left + 20.0f, card.top + 12.0f, kContentW - 40.0f, 24.0f),
                  tabFormat_, v.current ? theme_.accent : theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        drawWrap(v.body,
                 Rect(card.left + 20.0f, card.top + 38.0f, kContentW - 40.0f, v.h - 46.0f),
                 theme_.muted);
    }

    DrawScrollbar(viewTop, viewBottom, MaxScrollForAbout(), scrollAbout_);
    renderTarget_->PopAxisAlignedClip();
}

void NexusUI::DrawScrollbar(float viewTop, float viewBottom, float maxScroll, float scrollPos) {
    if (maxScroll <= 1.0f) return;
    const float viewH = viewBottom - viewTop;
    const float totalH = viewH + maxScroll;
    const float thumbH = std::max(36.0f, viewH * (viewH / totalH));
    const float ratio = std::clamp(scrollPos / maxScroll, 0.0f, 1.0f);
    const float thumbY = viewTop + ratio * (viewH - thumbH);

    const D2D1_RECT_F track = D2D1::RectF(kCanvasW - 14.0f, viewTop + 4.0f, kCanvasW - 8.0f, viewBottom - 4.0f);
    const D2D1_RECT_F thumb = D2D1::RectF(kCanvasW - 14.0f, thumbY, kCanvasW - 8.0f, thumbY + thumbH);
    FillRound(track, 3.0f, NexusTheme::WithA(theme_.scroll, 0.12f));
    FillRound(thumb, 3.0f, theme_.scroll);
}

void NexusUI::OnPaint() {
    if (!EnsureRenderTarget()) return;
    EnsureTextFormats();

    const bool glassBg = data_.glassUiBackdrop && (data_.themeId != 2) && (data_.themeId != 10);
    const float bgAlpha = glassBg ? (theme_.liquidGlass ? 0.56f : 0.70f) : 1.0f;

    const D2D1_SIZE_F rtSz = renderTarget_->GetSize();
    if (rtSz.width > 1.0f && rtSz.height > 1.0f) {
        clientW_ = rtSz.width;
        clientH_ = rtSz.height;
    }

    renderTarget_->BeginDraw();
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Scale(
        std::max(0.25f, clientW_ / kCanvasW),
        std::max(0.25f, clientH_ / kCanvasH)));
    renderTarget_->Clear(NexusTheme::WithA(theme_.background, bgAlpha));

    DrawBackgroundGlows();

    const D2D1_COLOR_F white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);

    // ---- Top panel -------------------------------------------------------
    brush_->SetColor(glassBg
                         ? NexusTheme::WithA(theme_.panel, theme_.liquidGlass ? 0.42f : 0.62f)
                         : NexusTheme::WithA(theme_.panel, 0.96f));
    renderTarget_->FillRectangle(Rect(0.0f, 0.0f, kCanvasW, kHeaderH), brush_);
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, kHeaderH), D2D1::Point2F(kCanvasW, kHeaderH), brush_, 1.0f);

    const bool isNothingTheme = (theme_.id && wcscmp(theme_.id, L"nothing") == 0);
    FillRound(Rect(36.0f, 28.0f, 46.0f, 46.0f), 14.0f, theme_.accent);
    if (isNothingTheme) {
        // Dot-matrix "N" glyph in Nothing OS style
        brush_->SetColor(theme_.accentText);
        const float ox = 47.0f, oy = 39.0f;
        for (int r = 0; r < 5; ++r) {
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox, oy + r * 6.0f), 2.1f, 2.1f), brush_);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + 24.0f, oy + r * 6.0f), 2.1f, 2.1f), brush_);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + r * 6.0f, oy + r * 6.0f), 2.1f, 2.1f), brush_);
        }
        DrawLabel(L"NEXUSFLOW // NOTHING", Rect(98.0f, 18.0f, 374.0f, 40.0f), titleFormat_,
                  theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(L"NOTHING OS · МАТОВЫЙ МОНОХРОМ И КРАСНЫЙ АКЦЕНТ",
                  Rect(99.0f, 58.0f, 374.0f, 24.0f), subtitleFormat_,
                  theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    } else {
        DrawLabel(L"N", Rect(36.0f, 28.0f, 46.0f, 46.0f), logoFormat_, theme_.accentText);

        DrawLabel(L"NexusFlow", Rect(98.0f, 18.0f, 374.0f, 40.0f), titleFormat_,
                  theme_.text, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(L"Alt+Tab, Динамический остров, Панель задач и виджеты",
                  Rect(99.0f, 58.0f, 374.0f, 24.0f), subtitleFormat_,
                  theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    auto drawHeaderPill = [&](const wchar_t* label, const D2D1_RECT_F& rect, bool active) {
        const bool hov = HitTest(rect, hoverX_, hoverY_);
        FillRound(rect, 16.0f, active ? theme_.accent : NexusTheme::WithA(hov ? theme_.rowHover : theme_.panel2, glassBg ? 0.72f : 0.92f));
        StrokeRound(rect, 16.0f, active ? theme_.accent : (hov ? theme_.accent : theme_.border), 1.0f);
        DrawLabel(label, rect, pillFormat_, active ? theme_.accentText : theme_.text);
    };
    drawHeaderPill(L"О приложении", HeaderAboutRect(), currentPage_ == AppPage::About);
    drawHeaderPill(L"Разрабы", HeaderDevsRect(), currentPage_ == AppPage::Devs);
    drawHeaderPill(L"Память", HeaderMemoryRect(), currentPage_ == AppPage::Memory);
    {
        const D2D1_RECT_F er = HeaderExitRect();
        const bool hov = HitTest(er, hoverX_, hoverY_);
        FillRound(er, 16.0f, hov ? theme_.danger : NexusTheme::WithA(theme_.danger, 0.24f));
        StrokeRound(er, 16.0f, hov ? theme_.danger : NexusTheme::WithA(theme_.danger, 0.75f), 1.0f);
        DrawLabel(L"Выкл. всё", er, pillFormat_, hov ? theme_.dangerText : theme_.text);
    }

    // Close button ("X") with crisp hover highlight
    const D2D1_RECT_F closeR = HeaderCloseRect();
    const bool hovClose = HitTest(closeR, hoverX_, hoverY_);
    FillRound(closeR, 11.0f, hovClose ? theme_.danger : NexusTheme::WithA(theme_.panel2, glassBg ? 0.72f : 0.92f));
    StrokeRound(closeR, 11.0f,
                hovClose ? NexusTheme::WithA(white, 0.55f) : theme_.border,
                hovClose ? 1.4f : 1.0f);
    const float closeCx = (closeR.left + closeR.right) * 0.5f;
    const float closeCy = (closeR.top + closeR.bottom) * 0.5f;
    const float cross = hovClose ? 6.5f : 6.0f;
    brush_->SetColor(hovClose ? theme_.dangerText : theme_.text);
    renderTarget_->DrawLine(D2D1::Point2F(closeCx - cross, closeCy - cross),
                            D2D1::Point2F(closeCx + cross, closeCy + cross), brush_, hovClose ? 2.1f : 1.8f);
    renderTarget_->DrawLine(D2D1::Point2F(closeCx + cross, closeCy - cross),
                            D2D1::Point2F(closeCx - cross, closeCy + cross), brush_, hovClose ? 2.1f : 1.8f);

    auto drawBottomBtn = [&](const D2D1_RECT_F& r, const wchar_t* text, bool accent, bool danger = false) {
        const bool hov = HitTest(r, hoverX_, hoverY_);
        D2D1_COLOR_F bg = danger ? theme_.danger : (accent ? theme_.accent : theme_.panel2);
        D2D1_COLOR_F fg = danger ? theme_.dangerText : (accent ? theme_.accentText : theme_.text);
        if (hov) {
            bg = NexusTheme::C(std::min(1.0f, bg.r * 1.15f + 0.04f),
                               std::min(1.0f, bg.g * 1.15f + 0.04f),
                               std::min(1.0f, bg.b * 1.15f + 0.04f), bg.a);
        }
        FillRound(r, 13.0f, glassBg && !accent && !danger ? NexusTheme::WithA(bg, 0.78f) : bg);
        StrokeRound(r, 13.0f, hov ? theme_.accent : theme_.border, 1.0f);
        DrawLabel(text, r, buttonFormat_, fg);
    };

    auto drawFooterStrip = [&]() {
        brush_->SetColor(glassBg
                             ? NexusTheme::WithA(theme_.panel, 0.68f)
                             : NexusTheme::WithA(theme_.panel, 0.96f));
        renderTarget_->FillRectangle(Rect(0.0f, kFooterTop, kCanvasW, kCanvasH - kFooterTop), brush_);
        brush_->SetColor(theme_.border);
        renderTarget_->DrawLine(D2D1::Point2F(0.0f, kFooterTop), D2D1::Point2F(kCanvasW, kFooterTop), brush_, 1.0f);
    };

    if (currentPage_ == AppPage::About) {
        DrawAboutUI();
        drawFooterStrip();
        drawBottomBtn(SubFooterBackRect(), L"Начать работу", true);
    } else if (currentPage_ == AppPage::Devs) {
        DrawDevsUI();
        drawFooterStrip();
        drawBottomBtn(SubFooterBackRect(), L"Назад", true);
    } else if (currentPage_ == AppPage::Memory) {
        DrawMemoryUI();
        drawFooterStrip();
        if (!statusText_.empty()) {
            DrawLabel(statusText_.c_str(), Rect(262.0f, kFooterButtonY, 400.0f, kFooterButtonHeight),
                      subtitleFormat_, theme_.accent, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        drawBottomBtn(MemoryClearBtnRect(), L"Очистить память", true);
        drawBottomBtn(SubFooterBackRect(), L"Назад", false);
    } else if (currentPage_ == AppPage::NotifStats) {
        DrawNotifStatsUI();
        drawFooterStrip();
        if (!statusText_.empty()) {
            DrawLabel(statusText_.c_str(), Rect(262.0f, kFooterButtonY, 440.0f, kFooterButtonHeight),
                      subtitleFormat_, theme_.accent, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        drawBottomBtn(MemoryClearBtnRect(), L"Очистить историю", false);
        drawBottomBtn(SubFooterBackRect(), L"Назад", true);
    } else if (currentPage_ == AppPage::TaskbarEditor) {
        DrawTaskbarEditorUI();
        drawFooterStrip();
        drawBottomBtn(MemoryClearBtnRect(),
                      data_.taskbarWidgetSpecsMode ? L"Режим: Спеки ПК" : L"Включить Спеки ПК",
                      !data_.taskbarWidgetSpecsMode);
        drawBottomBtn(SubFooterBackRect(), L"Готово", true);
    } else if (currentPage_ == AppPage::CursorsPage) {
        DrawCursorsTab();
        drawFooterStrip();
        if (!statusText_.empty()) {
            DrawLabel(statusText_.c_str(), Rect(36.0f, kFooterButtonY, 520.0f, kFooterButtonHeight),
                      subtitleFormat_, dirty_ ? theme_.accent : theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        drawBottomBtn(SubFooterBackRect(), L"Готово", true);
    } else if (currentPage_ == AppPage::SelectionPage) {
        DrawSelectionTab();
        drawFooterStrip();
        if (!statusText_.empty()) {
            DrawLabel(statusText_.c_str(), Rect(36.0f, kFooterButtonY, 520.0f, kFooterButtonHeight),
                      subtitleFormat_, dirty_ ? theme_.accent : theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        drawBottomBtn(SubFooterBackRect(), L"Готово", true);
    } else {
        // ---- Liquid-Drop Tab Bar (6 unified logical tabs) ----------------
        const D2D1_RECT_F dockR = Rect(kContentLeft - 4.0f, kTabY - 3.0f, kContentW + 8.0f, kTabHeight + 6.0f);
        FillRound(dockR, 21.0f, NexusTheme::WithA(theme_.panel2, glassBg ? 0.56f : 0.85f));
        StrokeRound(dockR, 21.0f, theme_.border, 1.0f);

        const D2D1_RECT_F dropR = (tabDropR_ > tabDropL_)
            ? D2D1::RectF(tabDropL_, kTabY, tabDropR_, kTabY + kTabHeight)
            : TabRect(std::clamp(activeTab_, 0, kTabCount - 1));
        FillRound(dropR, 18.0f, theme_.accent);
        if (dropR.right - dropR.left > 30.0f) {
            brush_->SetColor(NexusTheme::WithA(white, 0.30f));
            renderTarget_->DrawLine(D2D1::Point2F(dropR.left + 16.0f, dropR.top + 1.5f),
                                    D2D1::Point2F(dropR.right - 16.0f, dropR.top + 1.5f), brush_, 1.2f);
        }

        static const wchar_t* kTabNames[kTabCount] = {
            L"Alt+Tab и Вид",
            L"Панель задач",
            L"Остров",
            L"Виджеты",
            L"Зима",
            L"Система"
        };
        for (int i = 0; i < kTabCount; ++i) {
            const D2D1_RECT_F rect = TabRect(i);
            const float cx = (rect.left + rect.right) * 0.5f;
            const bool underDrop = (cx >= dropR.left + 6.0f && cx <= dropR.right - 6.0f);
            const bool hov = HitTest(rect, hoverX_, hoverY_);
            if (!underDrop && hov) {
                FillRound(rect, 18.0f, NexusTheme::WithA(theme_.rowHover, 0.55f));
            }
            DrawLabel(kTabNames[i], rect, pillFormat_,
                      underDrop ? theme_.accentText : (hov ? theme_.text : theme_.muted));
        }

        DrawTabContent();

        if (activeTab_ == 0 && styleDropdownOpen_) {
            DrawAnimationStyleDropdown();
        }

        drawFooterStrip();

        if (!statusText_.empty()) {
            DrawLabel(statusText_.c_str(), Rect(24.0f, kFooterButtonY, 140.0f, kFooterButtonHeight),
                      subtitleFormat_, dirty_ ? theme_.accent : theme_.muted, DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        drawBottomBtn(FooterButtonRect(0), L"Выход", false, true);
        drawBottomBtn(FooterButtonRect(1), L"Свернуть", false);
        drawBottomBtn(FooterButtonRect(2), L"Сбросить", false);
        drawBottomBtn(FooterButtonRect(3), L"Сохранить", true);
    }

    if (!data_.weatherCityChosen) {
        focusedInput_ = 2;
        DrawCityGateOverlay();
    }

    // Crisp outer anti-aliased rounded window border matching DWM rounded corners on Win11
    const float outerR = IsWin11NativeRoundCorners() ? 9.0f : kCornerR;
    StrokeRound(Rect(0.75f, 0.75f, kCanvasW - 1.5f, kCanvasH - 1.5f), outerR - 0.75f,
                theme_.border, 1.5f);

    HRESULT hr = renderTarget_->EndDraw();
    lastEndDrawHr_ = hr;
    if (hr == D2DERR_RECREATE_TARGET) {
        ReleaseRenderTarget();
        if (!recreateRetryPending_) {
            recreateRetryPending_ = true;
            Repaint();
        }
    } else if (FAILED(hr)) {
        wchar_t buf[96]{};
        _snwprintf_s(buf, _TRUNCATE, L"NexusUI EndDraw failed hr=0x%08X", static_cast<unsigned>(hr));
        OutputDebugStringW(buf);
        ReleaseRenderTarget();
    } else {
        recreateRetryPending_ = false;
    }
}

void NexusUI::OnMouseClick(int x, int y) {
    const float px = ToCanvasX(x);
    const float py = ToCanvasY(y);

    auto emit = [this](ActionId id) {
        if (actionCallback_) actionCallback_(id);
    };

    if (!data_.weatherCityChosen) {
        const D2D1_RECT_F inR = CityGateInputRect();
        if (!data_.weatherSearchQuery.empty() && HitTest(InputClearRect(inR), px, py)) {
            data_.weatherSearchQuery.clear();
            focusedInput_ = 2;
            inputAllSelected_ = false;
            Repaint();
            return;
        }
        if (HitTest(inR, px, py)) {
            focusedInput_ = 2;
            inputAllSelected_ = false;
            Repaint();
            return;
        }
        for (int i = 0; i < 8; ++i) {
            if (HitTest(CityGateQuickCityRect(i), px, py)) {
                data_.weatherSearchQuery = kQuickGateCities[i];
                focusedInput_ = 2;
                inputAllSelected_ = false;
                emit(ActionId::SearchWeatherCityNow);
                Repaint();
                return;
            }
        }
        if (HitTest(CityGateConfirmRect(), px, py)) {
            focusedInput_ = 2;
            inputAllSelected_ = false;
            emit(ActionId::SearchWeatherCityNow);
            Repaint();
            return;
        }
        focusedInput_ = 2;
        Repaint();
        return;
    }

    if (currentPage_ == AppPage::About) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetPage(AppPage::Settings);
            return;
        }
        if (py >= 180.0f && py <= 724.0f) {
            if (HitTest(AboutBannerMusicRect(scrollAbout_), px, py)) {
                emit(nyMusicPlaying_ ? ActionId::StopNyMusic : ActionId::PlayNyMusic);
                Repaint();
                return;
            }
            if (HitTest(AboutBannerComboRect(scrollAbout_), px, py)) {
                emit(ActionId::ApplyNyCombo);
                animating_ = true;
                Repaint();
                return;
            }
            if (HitTest(AboutBannerGoSettingsRect(scrollAbout_), px, py)) {
                SetPage(AppPage::Settings);
                return;
            }
        }
        return;
    }
    if (currentPage_ == AppPage::Devs) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetPage(AppPage::Settings);
        }
        return;
    }
    if (currentPage_ == AppPage::Memory) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetPage(AppPage::Settings);
            return;
        }
        if (HitTest(MemoryClearBtnRect(), px, py)) {
            emit(ActionId::TrimMemory);
            return;
        }
        return;
    }
    if (currentPage_ == AppPage::NotifStats) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetActiveTab(2);
            return;
        }
        if (HitTest(MemoryClearBtnRect(), px, py)) {
            emit(ActionId::ClearNotifStatsNow);
            return;
        }
        for (int i = 0; i < 3; ++i) {
            if (HitTest(Rect(kContentLeft + i * 138.0f, 418.0f, 128.0f, 30.0f), px, py)) {
                notifFilterMode_ = i;
                scrollNotifStats_ = 0.0f;
                scrollNotifStatsTarget_ = 0.0f;
                Repaint();
                return;
            }
        }
        if (py >= 460.0f && py <= kViewBottom && px >= kContentLeft && px <= kContentRight) {
            int visIdx = 0;
            for (const auto& e : notifStats_.recent) {
                if (notifFilterMode_ == 1 && e.origin != L"Телефон") continue;
                if (notifFilterMode_ == 2 && e.origin != L"ПК") continue;
                const float ry = 464.0f + static_cast<float>(visIdx) * 62.0f - scrollNotifStats_;
                if (HitTest(Rect(kContentLeft, ry, kContentW - 10.0f, 54.0f), px, py)) {
                    std::wstring clip = e.sender + L" (" + e.app + L"): " + e.body;
                    if (OpenClipboard(hwnd_)) {
                        EmptyClipboard();
                        SIZE_T bytes = (clip.size() + 1) * sizeof(wchar_t);
                        if (HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                            if (void* p = GlobalLock(hg)) {
                                memcpy(p, clip.c_str(), bytes);
                                GlobalUnlock(hg);
                                SetClipboardData(CF_UNICODETEXT, hg);
                            } else {
                                GlobalFree(hg);
                            }
                        }
                        CloseClipboard();
                        SetStatusText(L"Текст уведомления скопирован ✓", dirty_);
                    }
                    return;
                }
                ++visIdx;
            }
        }
        return;
    }
    if (currentPage_ == AppPage::TaskbarEditor) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetActiveTab(1);
            return;
        }
        if (HitTest(MemoryClearBtnRect(), px, py)) {
            data_.taskbarWidgetEnabled = true;
            data_.taskbarWidgetSpecsMode = !data_.taskbarWidgetSpecsMode;
            emit(ActionId::ApplyTaskbarNow);
            emit(ActionId::ApplyTaskbarWidgetNow);
            animating_ = true;
            MarkDirty();
            Repaint();
            return;
        }
        for (int i = 0; i < 5; ++i) {
            if (HitTest(EditorPresetRect(i), px, py)) {
                ApplyTaskbarSpecPreset(data_, kSpecPresets[i].key);
                data_.taskbarWidgetEnabled = true;
                data_.taskbarWidgetSpecsMode = true;
                emit(ActionId::ApplyTaskbarNow);
                emit(ActionId::ApplyTaskbarWidgetNow);
                animating_ = true;
                MarkDirty();
                Repaint();
                return;
            }
        }
        for (int i = 0; i < 8; ++i) {
            if (HitTest(EditorItemRect(i), px, py)) {
                if (i == 0) data_.taskbarShowCpuPct = !data_.taskbarShowCpuPct;
                else if (i == 1) data_.taskbarShowRam = !data_.taskbarShowRam;
                else if (i == 2) data_.taskbarShowCpuTemp = !data_.taskbarShowCpuTemp;
                else if (i == 3) data_.taskbarShowMaxTemp = !data_.taskbarShowMaxTemp;
                else if (i == 4) data_.taskbarShowGpuPct = !data_.taskbarShowGpuPct;
                else if (i == 5) data_.taskbarShowBatteriesInSpecs = !data_.taskbarShowBatteriesInSpecs;
                else if (i == 6) data_.taskbarShowGpuTemp = !data_.taskbarShowGpuTemp;
                else {
                    if (data_.taskbarRamFormat == L"used") data_.taskbarRamFormat = L"used_total";
                    else if (data_.taskbarRamFormat == L"used_total") data_.taskbarRamFormat = L"pct";
                    else data_.taskbarRamFormat = L"used";
                }
                if (i != 7) data_.taskbarSpecPreset = L"custom";
                emit(ActionId::ApplyTaskbarWidgetNow);
                animating_ = true;
                MarkDirty();
                Repaint();
                return;
            }
        }
        if (HitTest(EditorRateRowRect(), px, py)) {
            data_.taskbarSpecsRate = (data_.taskbarSpecsRate + 1) % 3;
            emit(ActionId::ApplyTaskbarWidgetNow);
            MarkDirty();
            Repaint();
            return;
        }
        return;
    }
    if (currentPage_ == AppPage::CursorsPage) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetActiveTab(5);
            return;
        }
        if (HitTest(CursorsAddFolderRect(), px, py)) { emit(ActionId::AddCursorFolder); return; }
        if (HitTest(CursorsAddArchiveRect(), px, py) || HitTest(CursorsDropZoneRect(), px, py)) {
            emit(ActionId::AddCursorArchive);
            return;
        }
        if (HitTest(CursorsResetWinRect(), px, py)) { emit(ActionId::RollbackCursorPack); return; }
        if (py >= kCursorsListTop && py <= kCursorsListBottom) {
            for (int i = 0; i < static_cast<int>(cursorPacks_.size()); ++i) {
                const D2D1_RECT_F card = CursorsPackCardRect(i, scrollCursors_);
                if (HitTest(CursorsPackDeleteRect(card), px, py)) {
                    selectedPackIndex_ = i;
                    emit(ActionId::DeleteCursorPackItem);
                    return;
                }
                if (HitTest(CursorsPackApplyRect(card), px, py) || HitTest(card, px, py)) {
                    selectedPackIndex_ = i;
                    emit(ActionId::ApplyCursorPackItem);
                    return;
                }
            }
        }
        return;
    }
    if (currentPage_ == AppPage::SelectionPage) {
        if (HitTest(SubBackRect(), px, py) || HitTest(SubFooterBackRect(), px, py)) {
            SetActiveTab(5);
            return;
        }
        for (int i = 0; i < kColorPresetCount; ++i) {
            if (HitTest(SelectionTileRect(i), px, py)) {
                data_.selectionColor = kColorPresets[i].rgb;
                MarkDirty();
                Repaint();
                return;
            }
        }
        if (HitTest(SelectionActionRowRect(0), px, py)) { emit(ActionId::PickSelectionColor); return; }
        if (HitTest(SelectionTabBtn(0), px, py)) { emit(ActionId::ApplySelectionColor); return; }
        if (HitTest(SelectionTabBtn(1), px, py)) { emit(ActionId::RollbackSelectionColor); return; }
        if (HitTest(SelectionTabBtn(2), px, py)) { emit(ActionId::ResetSelectionColor); return; }
        return;
    }

    if (styleDropdownOpen_) {
        for (int i = 0; i < kAnimationStyleCount; ++i) {
            if (HitTest(StyleDropdownItemRect(i, scrollMain_), px, py)) {
                data_.animationStyle = i;
                styleDropdownOpen_ = false;
                styleDropdownHover_ = -1;
                MarkDirty();
                Repaint();
                return;
            }
        }
        styleDropdownOpen_ = false;
        styleDropdownHover_ = -1;
        Repaint();
        if (HitTest(StyleCardRect(scrollMain_), px, py) || HitTest(StyleDropdownRect(scrollMain_), px, py)) return;
    }

    for (int i = 0; i < 4; ++i) {
        if (HitTest(FooterButtonRect(i), px, py)) {
            focusedInput_ = -1;
            inputAllSelected_ = false;
            if (i == 0) emit(ActionId::Exit);
            else if (i == 1) emit(ActionId::Minimize);
            else if (i == 2) emit(ActionId::Reset);
            else if (i == 3) emit(ActionId::Save);
            return;
        }
    }

    for (int i = 0; i < kTabCount; ++i) {
        if (HitTest(TabRect(i), px, py)) {
            if (activeTab_ != i) SetActiveTab(i);
            return;
        }
    }

    focusedInput_ = -1;
    inputAllSelected_ = false;

    if (py < kViewTop || py > kViewBottom) {
        Repaint();
        return;
    }

    if (activeTab_ == 0) {
        if (HitTest(StyleCardRect(scrollMain_), px, py)) {
            styleDropdownOpen_ = true;
            styleDropdownHover_ = -1;
            Repaint();
            return;
        }
        for (int i = 0; i < kThemeTileCount; ++i) {
            if (HitTest(ThemeTileRect(i, scrollMain_), px, py)) {
                data_.syncWindowsTheme = false;
                SetTheme(kAppearanceThemeIds[i]);
                MarkDirty();
                Repaint();
                return;
            }
        }
    } else if (activeTab_ == 2) {
        const D2D1_RECT_F prevR = IslandPreviewCardRect(scrollMain_);
        if (HitTest(IslandPreviewHideBtnRect(prevR), px, py)) {
            emit(ActionId::ToggleIslandVisibilityNow);
            Repaint();
            return;
        }
        if (HitTest(IslandPreviewLineBtnRect(prevR), px, py)) {
            emit(ActionId::ToggleIslandLineNow);
            Repaint();
            return;
        }
        if (HitTest(IslandPreviewStatsBtnRect(prevR), px, py)) {
            emit(ActionId::OpenNotifStatsPage);
            return;
        }
        const D2D1_RECT_F cityBar = IslandCityBarRect(scrollMain_);
        const D2D1_RECT_F cin = IslandCityInputRect(cityBar);
        if (HitTest(IslandCitySearchBtnRect(cityBar), px, py)) {
            emit(ActionId::SearchWeatherCityNow);
            Repaint();
            return;
        }
        if (!data_.weatherSearchQuery.empty() && HitTest(InputClearRect(cin), px, py)) {
            data_.weatherSearchQuery.clear();
            focusedInput_ = 2;
            inputAllSelected_ = false;
            MarkDirty();
            Repaint();
            return;
        }
        if (HitTest(cin, px, py)) {
            focusedInput_ = 2;
            inputAllSelected_ = false;
            Repaint();
            return;
        }
    } else if (activeTab_ == 4) {
        for (int i = 0; i < 4; ++i) {
            if (HitTest(FestivePresetRect(i, scrollMain_), px, py)) {
                ApplyFestiveUiPreset(data_, kFestivePresets[i].key);
                emit(ActionId::ApplyFestiveNow);
                animating_ = true;
                MarkDirty();
                Repaint();
                return;
            }
        }
    }

    std::vector<AccPlacement> aps;
    BuildTabAccordions(activeTab_, scrollMain_, accAnim_, aps);
    for (const auto& ap : aps) {
        if (HitTest(ap.header, px, py)) {
            accOpen_[ap.id] = !accOpen_[ap.id];
            animating_ = true;
            Repaint();
            return;
        }
        if (ap.ease <= 0.75f || !HitTest(ap.bodyClip, px, py)) continue;
        for (int r = 0; r < static_cast<int>(ap.rows.size()); ++r) {
            const D2D1_RECT_F& rr = ap.rows[r];
            if (!HitTest(rr, px, py)) continue;

            // Slider hits
            const int sliderKind = SliderKindForAccRow(ap.id, r);
            if (sliderKind != 0 && HitTest(SoundVolHitRect(rr), px, py)) {
                draggingSlider_ = sliderKind;
                const D2D1_RECT_F track = SoundVolTrackRect(rr);
                if (sliderKind == 1) data_.switchSoundVolume = VolumeFromSliderX(px, track);
                else if (sliderKind == 2) { data_.taskbarOpacity = VolumeFromSliderX(px, track); emit(ActionId::ApplyTaskbarNow); }
                else if (sliderKind == 3) { data_.snowSpeedPct = RangeValueFromSliderX(px, track, 15, 200); data_.festivePreset = L"custom"; emit(ActionId::ApplyFestiveNow); }
                else if (sliderKind == 4) { data_.nyWidgetOpacity = VolumeFromSliderX(px, track); data_.festivePreset = L"custom"; emit(ActionId::ApplyFestiveNow); }
                else if (sliderKind == 5) { data_.snowFps = RangeValueFromSliderX(px, track, 10, 120); data_.festivePreset = L"custom"; emit(ActionId::ApplyFestiveNow); }
                else if (sliderKind == 6) { data_.islandFontScale = RangeValueFromSliderX(px, track, 80, 140); emit(ActionId::ApplyIslandNow); }
                else if (sliderKind == 7) { data_.islandBlur = RangeValueFromSliderX(px, track, 0, 10); emit(ActionId::ApplyIslandNow); }
                else if (sliderKind == 8) { data_.islandOpacity = RangeValueFromSliderX(px, track, 25, 100); emit(ActionId::ApplyIslandNow); }
                MarkDirty();
                Repaint();
                return;
            }

            // Tab 0
            if (ap.id == 0) {
                switch (r) {
                case 0: {
                    int idx = 0;
                    for (int i = 0; i < kBgChoiceCount; ++i) {
                        if (_wcsicmp(kBgChoices[i].key, data_.backgroundMode.c_str()) == 0) { idx = i; break; }
                    }
                    data_.backgroundMode = kBgChoices[(idx + 1) % kBgChoiceCount].key;
                    break;
                }
                case 1: data_.frameFx = !data_.frameFx; break;
                case 2: data_.shadows = !data_.shadows; break;
                case 3:
                    data_.syncWindowsTheme = !data_.syncWindowsTheme;
                    if (data_.syncWindowsTheme) emit(ActionId::SyncThemeNow);
                    break;
                case 4: data_.groupWindows = !data_.groupWindows; break;
                case 5: data_.closeButton = !data_.closeButton; break;
                case 6: {
                    static constexpr int kDelays[7] = {10, 25, 40, 50, 100, 150, 250};
                    int nextIdx = 2;
                    for (int k = 0; k < 7; ++k) {
                        if (data_.showDelayMs <= kDelays[k]) {
                            nextIdx = (data_.showDelayMs == kDelays[k]) ? (k + 1) % 7 : k;
                            break;
                        }
                        if (k == 6) nextIdx = 0;
                    }
                    data_.showDelayMs = kDelays[nextIdx];
                    emit(ActionId::ApplySwitcherTimingNow);
                    break;
                }
                case 7: {
                    int idx = -1;
                    for (int k = 0; k < kAltTabAccentPresetCount; ++k) {
                        if (_wcsicmp(kAltTabAccentPresets[k].rgb, data_.altTabAccentColor.c_str()) == 0) { idx = k; break; }
                    }
                    data_.altTabAccentColor = kAltTabAccentPresets[(idx + 1) % kAltTabAccentPresetCount].rgb;
                    emit(ActionId::ApplySwitcherTimingNow);
                    break;
                }
                case 8: {
                    data_.uiFontMode = (std::clamp(data_.uiFontMode, 0, 2) + 1) % 3;
                    NexusTheme::g_uiFontMode.store(data_.uiFontMode, std::memory_order_relaxed);
                    ReleaseTextFormats();
                    emit(ActionId::ApplyFontModeNow);
                    break;
                }
                }
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 1) {
                if (r == 0) { data_.switchSoundEnabled = !data_.switchSoundEnabled; animating_ = true; MarkDirty(); Repaint(); return; }
                if (r == 1) {
                    if (HitTest(SoundBrowseRect(rr), px, py)) { emit(ActionId::BrowseSwitchSound); return; }
                    if (HitTest(SoundPlayRect(rr), px, py)) { emit(ActionId::PreviewSwitchSound); return; }
                    int idx = -1;
                    for (int i = 0; i < kSoundPresetCount; ++i) {
                        if (_wcsicmp(kSoundPresets[i].spec, data_.switchSound.c_str()) == 0) { idx = i; break; }
                    }
                    data_.switchSound = kSoundPresets[(idx + 1) % kSoundPresetCount].spec;
                    MarkDirty(); Repaint(); emit(ActionId::PreviewSwitchSound); return;
                }
                if (r == 3 || r == 4) {
                    const D2D1_RECT_F inR = InputBoxInnerRect(rr);
                    std::wstring* target = (r == 3) ? &data_.blacklist : &data_.pinnedWindows;
                    const int slot = (r == 3) ? 0 : 1;
                    if (!target->empty() && HitTest(InputClearRect(inR), px, py)) {
                        target->clear();
                        focusedInput_ = slot;
                        inputAllSelected_ = false;
                        MarkDirty(); Repaint(); return;
                    }
                    focusedInput_ = slot;
                    inputAllSelected_ = false;
                    Repaint(); return;
                }
                return;
            }

            // Tab 1 (Taskbar)
            if (ap.id == 2) {
                if (r == 0) {
                    int idx = 0;
                    for (int i = 0; i < kTaskbarStyleCount; ++i) {
                        if (_wcsicmp(kTaskbarStyles[i].key, data_.taskbarStyle.c_str()) == 0) { idx = i; break; }
                    }
                    data_.taskbarStyle = kTaskbarStyles[(idx + 1) % kTaskbarStyleCount].key;
                } else if (r == 2) {
                    data_.taskbarDynamic = !data_.taskbarDynamic;
                } else if (r == 3) {
                    if (HitTest(TaskbarOsdThemeBtnRect(rr), px, py)) {
                        data_.osdTheme = (data_.osdTheme + 1) % 3;
                    } else {
                        data_.wheelVolume = !data_.wheelVolume;
                    }
                } else if (r == 4) {
                    data_.taskbarAutoHide = !data_.taskbarAutoHide;
                    emit(ActionId::ToggleTaskbarAutoHideNow);
                    animating_ = true; MarkDirty(); Repaint(); return;
                } else if (r == 5) {
                    data_.taskbarAlignCenter = !data_.taskbarAlignCenter;
                    emit(ActionId::ToggleTaskbarAlignNow);
                    animating_ = true; MarkDirty(); Repaint(); return;
                } else if (r == 6) {
                    data_.taskbarFollowTheme = !data_.taskbarFollowTheme;
                }
                emit(ActionId::ApplyTaskbarNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 3) {
                if (r == 0) data_.taskbarWidgetEnabled = !data_.taskbarWidgetEnabled;
                else if (r == 1) data_.taskbarWidgetSpecsMode = !data_.taskbarWidgetSpecsMode;
                else if (r == 2) data_.taskbarBatteryNotify = !data_.taskbarBatteryNotify;
                else if (r == 3) data_.taskbarWidgetAccent = (data_.taskbarWidgetAccent + 1) % 8;
                else if (r == 4) { emit(ActionId::OpenTaskbarWidgetEditor); return; }
                emit(ActionId::ApplyTaskbarNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }

            // Tab 2 (Dynamic Island)
            if (ap.id == 4) {
                if (r == 0) data_.islandEnabled = !data_.islandEnabled;
                else if (r == 1) data_.islandShowMode = (data_.islandShowMode + 1) % 3;
                else if (r == 3) data_.islandHotkey = !data_.islandHotkey;
                else if (r == 4) data_.islandInGames = !data_.islandInGames;
                else if (r == 5) data_.islandBrowserLine = !data_.islandBrowserLine;
                emit(ActionId::ApplyIslandNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 5) {
                if (r == 0) data_.islandFollowTheme = !data_.islandFollowTheme;
                else if (r == 1) data_.islandSkin = (data_.islandSkin + 1) % 4;
                else if (r == 2) data_.islandAccent = (data_.islandAccent + 1) % 6;
                else if (r == 3) data_.islandGlassMode = (data_.islandGlassMode + 1) % 3;
                else if (r == 4) data_.islandThemeMode = (data_.islandThemeMode + 1) % 3;
                emit(ActionId::ApplyIslandNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 6) {
                if (r == 14) { emit(ActionId::OpenNotifStatsPage); return; }
                switch (r) {
                case 0: data_.islandMusic = !data_.islandMusic; break;
                case 1: data_.islandVolume = !data_.islandVolume; break;
                case 2: data_.islandClipboard = !data_.islandClipboard; break;
                case 3: data_.islandLayout = !data_.islandLayout; break;
                case 4: data_.islandCaps = !data_.islandCaps; break;
                case 5: data_.islandAudio = !data_.islandAudio; break;
                case 6: data_.islandNotify = !data_.islandNotify; break;
                case 7: data_.islandCalls = !data_.islandCalls; break;
                case 8: data_.islandWeather = !data_.islandWeather; break;
                case 9: data_.islandPetEnabled = !data_.islandPetEnabled; break;
                case 10: data_.islandPetSkin = (data_.islandPetSkin + 1) % 3; break;
                case 11: data_.islandDownloads = !data_.islandDownloads; break;
                case 12: data_.islandGameStats = !data_.islandGameStats; break;
                case 13: data_.islandTools = !data_.islandTools; break;
                }
                emit(ActionId::ApplyIslandNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }

            // Tab 3 (Widgets)
            if (ap.id == 7) {
                if (r == 10 && HitTest(FolderAddFileBtnRect(rr), px, py)) {
                    emit(ActionId::AddFolderWidgetFile);
                    return;
                }
                if (r == 11) {
                    if (HitTest(FolderOrganizeBtnRect(rr), px, py)) { emit(ActionId::OrganizeDesktopFolders); return; }
                    if (HitTest(FolderRestoreBtnRect(rr), px, py)) { emit(ActionId::RestoreDesktopFolders); return; }
                    emit(ActionId::OrganizeDesktopFolders);
                    return;
                }
                switch (r) {
                case 0: data_.nyWidgetEnabled = !data_.nyWidgetEnabled; break;
                case 1: data_.nyWidgetContent = (data_.nyWidgetContent + 1) % 4; break;
                case 2: data_.pcWidgetEnabled = !data_.pcWidgetEnabled; break;
                case 3: data_.batWidgetEnabled = !data_.batWidgetEnabled; break;
                case 4: data_.mediaWidgetEnabled = !data_.mediaWidgetEnabled; break;
                case 5: data_.clipWidgetEnabled = !data_.clipWidgetEnabled; break;
                case 6: data_.clipWidgetMask = !data_.clipWidgetMask; break;
                case 7: data_.netWidgetEnabled = !data_.netWidgetEnabled; break;
                case 8: data_.weatherWidgetEnabled = !data_.weatherWidgetEnabled; break;
                case 9: data_.sysWidgetEnabled = !data_.sysWidgetEnabled; break;
                case 10:
                    data_.folderWidgetEnabled = !data_.folderWidgetEnabled;
                    if (data_.folderWidgetEnabled) {
                        emit(ActionId::OrganizeDesktopFolders);
                        animating_ = true; MarkDirty(); Repaint(); return;
                    } else {
                        emit(ActionId::RestoreDesktopFolders);
                        animating_ = true; MarkDirty(); Repaint(); return;
                    }
                    break;
                case 12: data_.quickWidgetEnabled = !data_.quickWidgetEnabled; break;
                }
                emit(ActionId::ApplyFestiveNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 8) {
                if (r == 7) { emit(ActionId::ResetNyWidgetPos); return; }
                switch (r) {
                case 0: data_.nyWidgetStyle = (data_.nyWidgetStyle + 1) % 4; break;
                case 2: data_.nyWidgetScale = (data_.nyWidgetScale + 1) % 3; break;
                case 3: data_.nyWidgetAccent = (data_.nyWidgetAccent + 1) % 8; break;
                case 4: data_.widgetJellyFx = !data_.widgetJellyFx; break;
                case 5: data_.widgetWinDVisible = !data_.widgetWinDVisible; break;
                case 6: data_.nyWidgetLocked = !data_.nyWidgetLocked; break;
                }
                emit(ActionId::ApplyFestiveNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 9) {
                if (r == 0) {
                    const D2D1_RECT_F inR = InputBoxInnerRect(rr);
                    if (!data_.weatherSearchQuery.empty() && HitTest(InputClearRect(inR), px, py)) {
                        data_.weatherSearchQuery.clear();
                        focusedInput_ = 2;
                        inputAllSelected_ = false;
                        MarkDirty(); Repaint(); return;
                    }
                    focusedInput_ = 2;
                    inputAllSelected_ = false;
                    Repaint(); return;
                }
                if (r == 1) {
                    if (HitTest(WeatherSearchBtnRect(rr), px, py)) { emit(ActionId::SearchWeatherCityNow); return; }
                    if (HitTest(WeatherRefreshBtnRect(rr), px, py)) { emit(ActionId::RefreshWeatherNow); return; }
                }
                return;
            }

            // Tab 4 (Winter)
            if (ap.id == 10) {
                if (r == 0) data_.snowEnabled = !data_.snowEnabled;
                else if (r == 1) {
                    const bool on = !(data_.windowSnowEnabled || data_.taskbarSnowEnabled);
                    data_.windowSnowEnabled = on;
                    data_.taskbarSnowEnabled = on;
                } else if (r == 2) {
                    data_.snowDesktopOnly = !data_.snowDesktopOnly;
                } else if (r == 5) {
                    data_.snowDensity = (data_.snowDensity + 1) % 3;
                }
                data_.festivePreset = L"custom";
                emit(ActionId::ApplyFestiveNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            if (ap.id == 11) {
                if (r == 0) {
                    if (HitTest(FestivePlowCallBtnRect(rr), px, py)) {
                        if (!data_.snowplowEnabled) data_.snowplowEnabled = true;
                        emit(ActionId::ApplyFestiveNow);
                        emit(ActionId::TriggerSnowplowNow);
                        animating_ = true; MarkDirty(); Repaint(); return;
                    }
                    int mode = data_.snowplowEnabled ? (std::clamp(data_.snowplowSkin, 0, 2) + 1) : 0;
                    mode = (mode + 1) % 4;
                    if (mode == 0) data_.snowplowEnabled = false;
                    else { data_.snowplowEnabled = true; data_.snowplowSkin = mode - 1; }
                } else if (r == 1) {
                    data_.garlandMode = (data_.garlandMode + 1) % 7;
                } else if (r == 2) {
                    data_.garlandOverApps = !data_.garlandOverApps;
                } else if (r == 3) {
                    int st = 0;
                    if (data_.treeEnabled) {
                        st = (data_.treeSide == 0) ? (data_.treeScale == 2 ? 2 : 1) : (data_.treeScale == 2 ? 4 : 3);
                    }
                    st = (st + 1) % 5;
                    if (st == 0) data_.treeEnabled = false;
                    else {
                        data_.treeEnabled = true; data_.treeDecorEnabled = true;
                        data_.treeSide = (st >= 3) ? 1 : 0;
                        data_.treeScale = (st == 2 || st == 4) ? 2 : 1;
                    }
                } else if (r == 4) {
                    int sm = data_.snowmanEnabled ? std::clamp(data_.snowmanCount, 1, 3) : 0;
                    sm = (sm + 1) % 4;
                    if (sm == 0) data_.snowmanEnabled = false;
                    else { data_.snowmanEnabled = true; data_.snowmanCount = sm; data_.snowmanWalk = true; }
                }
                data_.festivePreset = L"custom";
                emit(ActionId::ApplyFestiveNow);
                animating_ = true; MarkDirty(); Repaint(); return;
            }

            // Tab 5 (System)
            if (ap.id == 12) {
                if (r == 0) emit(ActionId::OpenCursorsPage);
                else if (r == 1) emit(ActionId::OpenSelectionPage);
                return;
            }
            if (ap.id == 14) {
                if (r == 0) {
                    data_.phoneBridgeEnabled = !data_.phoneBridgeEnabled;
                    emit(ActionId::ApplyPhoneNow);
                    animating_ = true; MarkDirty(); Repaint();
                } else if (r == 1) {
                    data_.phoneRemotePower = !data_.phoneRemotePower;
                    emit(ActionId::ApplyPhoneNow);
                    animating_ = true; MarkDirty(); Repaint();
                } else if (r == 2) {
                    const D2D1_RECT_F inR = InputBoxInnerRect(rr);
                    if (!data_.phonePairCode.empty() && HitTest(InputClearRect(inR), px, py)) {
                        data_.phonePairCode.clear();
                        focusedInput_ = 3;
                        inputAllSelected_ = false;
                        MarkDirty(); Repaint(); return;
                    }
                    focusedInput_ = 3;
                    inputAllSelected_ = false;
                    Repaint();
                } else if (r == 3) {
                    if (HitTest(WeatherSearchBtnRect(rr), px, py)) {
                        emit(ActionId::PairPhoneNow);
                        Repaint();
                    } else if (HitTest(WeatherRefreshBtnRect(rr), px, py)) {
                        emit(ActionId::UnpairPhoneNow);
                        Repaint();
                    }
                }
                return;
            }
            if (ap.id == 15) {
                if (r == 0) {
                    data_.phoneAutoAcceptFiles = !data_.phoneAutoAcceptFiles;
                    emit(ActionId::ApplyPhoneFileSettingsNow);
                    animating_ = true; MarkDirty(); Repaint();
                } else if (r == 1) {
                    if (HitTest(WeatherSearchBtnRect(rr), px, py)) emit(ActionId::BrowsePhoneReceiveDirNow);
                    else if (HitTest(WeatherRefreshBtnRect(rr), px, py)) emit(ActionId::OpenPhoneReceiveDirNow);
                } else if (r == 2) {
                    if (HitTest(WeatherSearchBtnRect(rr), px, py)) emit(ActionId::CopyPhoneReceivedTextNow);
                    else if (HitTest(WeatherRefreshBtnRect(rr), px, py)) emit(ActionId::SendClipboardTextToPhoneNow);
                } else if (r == 3) {
                    const D2D1_RECT_F inR = PhoneSendMsgInputRect(rr);
                    if (!data_.phoneSendText.empty() && HitTest(InputClearRect(inR), px, py)) {
                        data_.phoneSendText.clear();
                        focusedInput_ = 4;
                        inputAllSelected_ = false;
                        Repaint();
                        return;
                    }
                    if (HitTest(PhoneSendMsgBtnRect(rr), px, py)) {
                        focusedInput_ = -1;
                        emit(ActionId::SendCustomTextToPhoneNow);
                        Repaint();
                        return;
                    }
                    focusedInput_ = 4;
                    inputAllSelected_ = false;
                    Repaint();
                } else if (r == 4) {
                    emit(ActionId::SendFileToPhoneNow);
                } else if (r == 5) {
                    if (phoneTransfer_.hasPendingOffer) {
                        if (HitTest(WeatherSearchBtnRect(rr), px, py)) emit(ActionId::AcceptPhoneFileNow);
                        else if (HitTest(WeatherRefreshBtnRect(rr), px, py)) emit(ActionId::RejectPhoneFileNow);
                    } else {
                        if (!phoneTransfer_.lastReceivedFilePath.empty() && HitTest(WeatherSearchBtnRect(rr), px, py)) {
                            emit(ActionId::OpenLastReceivedFileNow);
                        } else if (HitTest(WeatherRefreshBtnRect(rr), px, py)) {
                            emit(ActionId::OpenPhoneReceiveDirNow);
                        }
                    }
                }
                return;
            }
            if (ap.id == 13) {
                if (r == 0) {
                    data_.glassUiBackdrop = !data_.glassUiBackdrop;
                    emit(ActionId::ApplyFestiveNow);
                } else if (r == 1) {
                    data_.stretchCompMode = (data_.stretchCompMode + 1) % 3;
                    emit(ActionId::ApplyStretchNow);
                } else if (r == 2) {
                    emit(ActionId::ToggleNvidiaStretchRes); return;
                } else if (r == 3) {
                    data_.autoStart = !data_.autoStart;
                    emit(ActionId::ToggleAutoStartNow);
                } else if (r == 4) {
                    data_.memoryWatchdog = !data_.memoryWatchdog;
                } else if (r == 5) {
                    data_.nyGreetingOnStart = !data_.nyGreetingOnStart;
                } else if (r == 6) {
                    data_.nyMusicOnStart = !data_.nyMusicOnStart;
                    if (!data_.nyMusicOnStart) emit(ActionId::StopNyMusic);
                } else if (r == 7) {
                    emit(ActionId::OpenConfigFolder); return;
                } else if (r == 8) {
                    emit(ActionId::RestartExplorer); return;
                }
                animating_ = true; MarkDirty(); Repaint(); return;
            }
            return;
        }
    }
    Repaint();
}

void NexusUI::OnMouseMove(int x, int y) {
    hoverX_ = (x < 0) ? -1.0f : ToCanvasX(x);
    hoverY_ = (y < 0) ? -1.0f : ToCanvasY(y);

    if (draggingSlider_ != 0 && currentPage_ == AppPage::Settings) {
        std::vector<AccPlacement> aps;
        BuildTabAccordions(activeTab_, scrollMain_, accAnim_, aps);
        for (const auto& ap : aps) {
            for (int r = 0; r < static_cast<int>(ap.rows.size()); ++r) {
                if (SliderKindForAccRow(ap.id, r) != draggingSlider_) continue;
                const D2D1_RECT_F track = SoundVolTrackRect(ap.rows[r]);
                if (draggingSlider_ == 1) {
                    const int v = VolumeFromSliderX(hoverX_, track);
                    if (v != data_.switchSoundVolume) { data_.switchSoundVolume = v; MarkDirty(); }
                } else if (draggingSlider_ == 2) {
                    const int v = VolumeFromSliderX(hoverX_, track);
                    if (v != data_.taskbarOpacity) { data_.taskbarOpacity = v; MarkDirty(); }
                } else if (draggingSlider_ == 3) {
                    const int v = RangeValueFromSliderX(hoverX_, track, 15, 200);
                    if (v != data_.snowSpeedPct) { data_.snowSpeedPct = v; data_.festivePreset = L"custom"; MarkDirty(); }
                } else if (draggingSlider_ == 4) {
                    const int v = VolumeFromSliderX(hoverX_, track);
                    if (v != data_.nyWidgetOpacity) { data_.nyWidgetOpacity = v; data_.festivePreset = L"custom"; MarkDirty(); }
                } else if (draggingSlider_ == 5) {
                    const int v = RangeValueFromSliderX(hoverX_, track, 10, 120);
                    if (v != data_.snowFps) { data_.snowFps = v; data_.festivePreset = L"custom"; MarkDirty(); }
                } else if (draggingSlider_ == 6) {
                    const int v = RangeValueFromSliderX(hoverX_, track, 80, 140);
                    if (v != data_.islandFontScale) { data_.islandFontScale = v; MarkDirty(); }
                } else if (draggingSlider_ == 7) {
                    const int v = RangeValueFromSliderX(hoverX_, track, 0, 10);
                    if (v != data_.islandBlur) { data_.islandBlur = v; MarkDirty(); }
                } else if (draggingSlider_ == 8) {
                    const int v = RangeValueFromSliderX(hoverX_, track, 25, 100);
                    if (v != data_.islandOpacity) { data_.islandOpacity = v; MarkDirty(); }
                }
                Repaint();
                return;
            }
        }
    }

    int hovered = -1;
    if (currentPage_ == AppPage::Settings && styleDropdownOpen_) {
        for (int i = 0; i < kAnimationStyleCount; ++i) {
            if (HitTest(StyleDropdownItemRect(i, scrollMain_), hoverX_, hoverY_)) {
                hovered = i;
                break;
            }
        }
    }

    const int zone = HitZoneId(hoverX_, hoverY_);
    if (zone != lastHoverZone_ || hovered != styleDropdownHover_) {
        lastHoverZone_ = zone;
        styleDropdownHover_ = hovered;
        Repaint();
    }
}

void NexusUI::OnMouseUp(int x, int y) {
    if (draggingSlider_ == 0) return;
    const int kind = draggingSlider_;
    draggingSlider_ = 0;
    const float fx = ToCanvasX(x);

    std::vector<AccPlacement> aps;
    BuildTabAccordions(activeTab_, scrollMain_, accAnim_, aps);
    for (const auto& ap : aps) {
        for (int r = 0; r < static_cast<int>(ap.rows.size()); ++r) {
            if (SliderKindForAccRow(ap.id, r) != kind) continue;
            const D2D1_RECT_F track = SoundVolTrackRect(ap.rows[r]);
            if (kind == 1) {
                data_.switchSoundVolume = VolumeFromSliderX(fx, track);
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::PreviewSwitchSound);
            } else if (kind == 2) {
                data_.taskbarOpacity = VolumeFromSliderX(fx, track);
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyTaskbarNow);
            } else if (kind == 3) {
                data_.snowSpeedPct = RangeValueFromSliderX(fx, track, 15, 200);
                data_.festivePreset = L"custom";
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyFestiveNow);
            } else if (kind == 4) {
                data_.nyWidgetOpacity = VolumeFromSliderX(fx, track);
                data_.festivePreset = L"custom";
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyFestiveNow);
            } else if (kind == 5) {
                data_.snowFps = RangeValueFromSliderX(fx, track, 10, 120);
                data_.festivePreset = L"custom";
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyFestiveNow);
            } else if (kind == 6) {
                data_.islandFontScale = RangeValueFromSliderX(fx, track, 80, 140);
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyIslandNow);
            } else if (kind == 7) {
                data_.islandBlur = RangeValueFromSliderX(fx, track, 0, 10);
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyIslandNow);
            } else if (kind == 8) {
                data_.islandOpacity = RangeValueFromSliderX(fx, track, 25, 100);
                MarkDirty(); Repaint();
                if (actionCallback_) actionCallback_(ActionId::ApplyIslandNow);
            }
            return;
        }
    }
    Repaint();
}

void NexusUI::OnMouseWheel(int delta) {
    const float wheelDelta = (static_cast<float>(delta) / 120.0f) * 96.0f;
    if (currentPage_ == AppPage::About) {
        const float maxScroll = MaxScrollForAbout();
        if (maxScroll <= 0.0f) return;
        scrollAboutTarget_ = std::clamp(scrollAboutTarget_ - wheelDelta, 0.0f, maxScroll);
        scrollAbout_ = std::clamp(scrollAbout_ + (scrollAboutTarget_ - scrollAbout_) * 0.38f, 0.0f, maxScroll);
        animating_ = true;
        Repaint();
        return;
    }
    if (currentPage_ == AppPage::CursorsPage) {
        const float maxScroll = MaxScrollForCursors();
        if (maxScroll <= 0.0f) return;
        scrollCursorsTarget_ = std::clamp(scrollCursorsTarget_ - wheelDelta, 0.0f, maxScroll);
        scrollCursors_ = std::clamp(scrollCursors_ + (scrollCursorsTarget_ - scrollCursors_) * 0.38f, 0.0f, maxScroll);
        animating_ = true;
        Repaint();
        return;
    }
    if (currentPage_ == AppPage::NotifStats) {
        const float maxScroll = MaxScrollForNotifStats();
        if (maxScroll <= 0.0f) return;
        scrollNotifStatsTarget_ = std::clamp(scrollNotifStatsTarget_ - wheelDelta, 0.0f, maxScroll);
        scrollNotifStats_ = std::clamp(scrollNotifStats_ + (scrollNotifStatsTarget_ - scrollNotifStats_) * 0.38f, 0.0f, maxScroll);
        animating_ = true;
        Repaint();
        return;
    }
    if (currentPage_ == AppPage::Settings) {
        const float maxScroll = MaxScrollForTab(activeTab_);
        if (maxScroll <= 0.0f) return;
        scrollMainTarget_ = std::clamp(scrollMainTarget_ - wheelDelta, 0.0f, maxScroll);
        scrollMain_ = std::clamp(scrollMain_ + (scrollMainTarget_ - scrollMain_) * 0.38f, 0.0f, maxScroll);
        animating_ = true;
        Repaint();
    }
}

bool NexusUI::OnChar(wchar_t ch) {
    if (currentPage_ != AppPage::Settings && data_.weatherCityChosen) return false;
    std::wstring* target = FocusedStringPtr();
    if (!target) return false;

    if (ch == 1) { // Ctrl+A
        inputAllSelected_ = !target->empty();
        Repaint();
        return true;
    }
    if (ch == L'\b') {
        if (inputAllSelected_) {
            target->clear();
            inputAllSelected_ = false;
            MarkDirty();
            Repaint();
        } else if (!target->empty()) {
            target->pop_back();
            MarkDirty();
            Repaint();
        }
        return true;
    }
    if (ch == 22) { // Ctrl+V paste
        if (inputAllSelected_) {
            target->clear();
            inputAllSelected_ = false;
        }
        if (OpenClipboard(hwnd_)) {
            HANDLE hData = GetClipboardData(CF_UNICODETEXT);
            if (hData) {
                const wchar_t* clip = static_cast<const wchar_t*>(GlobalLock(hData));
                if (clip) {
                    for (const wchar_t* p = clip; *p; ++p) {
                        if ((*p >= 32 && *p != 127) || (focusedInput_ == 4 && (*p == L'\n' || *p == L'\t'))) {
                            target->push_back(*p);
                        }
                    }
                    GlobalUnlock(hData);
                    MarkDirty();
                    Repaint();
                }
            }
            CloseClipboard();
        }
        return true;
    }
    if (ch == 127) { // Ctrl+Backspace
        if (!target->empty()) {
            target->clear();
            inputAllSelected_ = false;
            MarkDirty();
            Repaint();
        }
        return true;
    }
    if (ch == L'\r' || ch == L'\n' || ch == L'\t' || ch == 27) return true;
    if (ch >= 32) {
        if (inputAllSelected_) {
            target->clear();
            inputAllSelected_ = false;
        }
        target->push_back(ch);
        MarkDirty();
        Repaint();
        return true;
    }
    return false;
}

bool NexusUI::OnKeyDown(WPARAM vk) {
    if (!data_.weatherCityChosen) {
        if (vk == VK_RETURN && actionCallback_) {
            focusedInput_ = 2;
            actionCallback_(ActionId::SearchWeatherCityNow);
            Repaint();
            return true;
        }
        return false;
    }
    if (vk == VK_ESCAPE) {
        if (currentPage_ == AppPage::CursorsPage || currentPage_ == AppPage::SelectionPage) {
            SetActiveTab(5);
            return true;
        }
        if (currentPage_ == AppPage::TaskbarEditor) {
            SetActiveTab(1);
            return true;
        }
        if (currentPage_ != AppPage::Settings) {
            SetPage(AppPage::Settings);
            return true;
        }
        if (styleDropdownOpen_) {
            styleDropdownOpen_ = false;
            styleDropdownHover_ = -1;
            Repaint();
            return true;
        }
        if (focusedInput_ >= 0) {
            focusedInput_ = -1;
            inputAllSelected_ = false;
            Repaint();
            return true;
        }
        return false;
    }
    if ((vk == VK_RETURN || vk == VK_TAB) && focusedInput_ >= 0) {
        if (vk == VK_RETURN && focusedInput_ == 2 && actionCallback_) {
            actionCallback_(ActionId::SearchWeatherCityNow);
        } else if (vk == VK_RETURN && focusedInput_ == 3 && actionCallback_) {
            actionCallback_(ActionId::PairPhoneNow);
        } else if (vk == VK_RETURN && focusedInput_ == 4 && actionCallback_) {
            actionCallback_(ActionId::SendCustomTextToPhoneNow);
        }
        focusedInput_ = -1;
        inputAllSelected_ = false;
        Repaint();
        return true;
    }
    if (vk == VK_DELETE && focusedInput_ >= 0) {
        if (std::wstring* target = FocusedStringPtr()) {
            if (!target->empty()) {
                target->clear();
                inputAllSelected_ = false;
                MarkDirty();
                Repaint();
            }
        }
        return true;
    }
    if (vk == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) && focusedInput_ >= 0) {
        if (const std::wstring* target = FocusedStringPtr()) {
            inputAllSelected_ = !target->empty();
            Repaint();
        }
        return true;
    }
    return false;
}
