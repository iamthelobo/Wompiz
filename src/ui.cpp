#define _WIN32_WINNT 0x0A00
#define NOMINMAX
#include "effects.h"
#include "ui.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <objidl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <future>
#include <string>
#include <thread>
#include <vector>
using std::max;
using std::min;
#include <gdiplus.h>

namespace {

const UINT WM_TRAY = WM_APP + 1;
const wchar_t kPickerClass[] = L"Wompiz.Picker";
// Controls that come in sets have one number each per category, or per slider.
enum { ID_STARTUP = 100, ID_RESET_ALL, ID_LABEL, ID_CHOICE, ID_TRY, ID_HINT, ID_NOTE, ID_RESET, ID_MENU_SETTINGS, ID_MENU_QUIT,
       ID_TAB = 120, ID_NAME = 150, ID_SLIDER = 160, ID_VALUE = 170, ID_SWATCH = 180, ID_CODE,
       ID_CORNER = 190, ID_CORNER_NAME = 200, ID_CORNERS = 210 };
enum { TIMER_TRY = 1, TIMER_BACK };

HINSTANCE g_inst;
std::thread g_thread;
HWND g_msg, g_settings, g_picker;
int g_trying;              // category being shown by the "Try it" button
int g_tuned = MINIMIZING;  // category whose tab is open
float g_grab;              // where on its thumb a slider is being held, from the middle
HFONT g_font, g_fontBold;
HBRUSH g_back;

struct Palette { COLORREF back, card, line, text, dim, track, thumb, accent; bool dark; } g_colors;

// ---------------------------------------------------------------- saved settings

bool canWrite(const std::wstring& file) {
    bool exists = GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES;
    HANDLE f = exists ? CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr)
                      : CreateFileW((file + L".tmp").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE) return exists && GetLastError() == ERROR_SHARING_VIOLATION;  // only in use just now
    CloseHandle(f);
    return true;
}

// It was called Genie at first. What was set then is copied, once, and the old file stays as it was.
void takeOver(const std::wstring& ini, std::initializer_list<std::wstring> from) {
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    for (auto& f : from)
        if (CopyFileW(f.c_str(), ini.c_str(), TRUE)) break;
    wchar_t chosen[4096];
    if (!GetPrivateProfileSectionW(L"Genie", chosen, 4096, ini.c_str())) return;
    WritePrivateProfileSectionW(L"Wompiz", chosen, ini.c_str());
    WritePrivateProfileStringW(L"Genie", nullptr, nullptr, ini.c_str());
}

// Next to wompiz.exe or, where that is not allowed (as in Program Files), in the user's own folder.
const std::wstring& iniPath() {
    static const std::wstring path = [] {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(nullptr, p, MAX_PATH);
        std::wstring s = p, own, old;
        s.resize(s.find_last_of(L'\\') + 1);
        old = s + L"genie.ini";
        s += L"wompiz.ini";
        if (canWrite(s) || !GetEnvironmentVariableW(L"APPDATA", p, MAX_PATH)) {
            takeOver(s, {old});
            return s;
        }
        own = std::wstring(p) + L"\\Wompiz";
        CreateDirectoryW(own.c_str(), nullptr);
        own += L"\\wompiz.ini";
        takeOver(own, {std::wstring(p) + L"\\Genie\\genie.ini", s, old});  // or start from the settings that came with it, if any
        return own;
    }();
    return path;
}

std::wstring section(int c, int e) { return std::wstring(g_effects[c].key) + L"." + g_effects[c].effects[e].key; }

void saveChoices() {
    for (int c = 0; c < CATEGORIES; ++c)
        WritePrivateProfileStringW(L"Wompiz", g_effects[c].key, chosen(c).key, iniPath().c_str());
}

const wchar_t* const kCornerKeys[] = {L"TopLeft", L"TopRight", L"BottomLeft", L"BottomRight"};
const wchar_t* const kCornerNames[] = {L"Top left", L"Top right", L"Bottom left", L"Bottom right"};

void saveCorners() {
    for (int i = 0; i < 4; ++i)
        WritePrivateProfileStringW(L"Corners", kCornerKeys[i], g_corner[i] ? g_cornerChoices[g_corner[i]].key : nullptr, iniPath().c_str());
}

const wchar_t* const kTintKeys[] = {L"ColourSaturation", L"ColourBrightness"};

// Only what differs from the default is written.
void saveEffect(int c, int e) {
    auto& params = g_effects[c].effects[e].params;
    for (size_t i = 0; i < params.size(); ++i) {
        float v = g_value[c][e][i];
        wchar_t t[32];
        swprintf(t, 32, L"%g", v);
        WritePrivateProfileStringW(section(c, e).c_str(), params[i].key, v == params[i].def ? nullptr : t, iniPath().c_str());
        if (params[i].unit != AS_HUE) continue;
        for (int n : {0, 1}) {
            float part = g_tint[c][e][n];
            swprintf(t, 32, L"%g", part * 100);
            WritePrivateProfileStringW(section(c, e).c_str(), kTintKeys[n], part == 1 ? nullptr : t, iniPath().c_str());
        }
    }
}

void resetEffect(int c, int e) {
    auto& params = g_effects[c].effects[e].params;
    for (size_t i = 0; i < params.size(); ++i) g_value[c][e][i] = params[i].def;
    g_tint[c][e][0] = g_tint[c][e][1] = 1;
    saveEffect(c, e);
}

// Times go up by equal proportions along the slider, so that the short end is not cramped.
const int kSteps = 200;
int toSlider(const Param& p, float v) {
    double f = p.unit == AS_SECONDS ? std::log(v / p.lo) / std::log(p.hi / p.lo) : (v - p.lo) / (p.hi - p.lo);
    return std::clamp((int)std::lround(f * kSteps), 0, kSteps);
}
float fromSlider(const Param& p, int pos) {
    if (pos == toSlider(p, p.def)) return p.def;
    double f = (double)pos / kSteps, v = p.unit == AS_SECONDS ? p.lo * std::pow(p.hi / p.lo, f) : p.lo + f * (p.hi - p.lo);
    return std::clamp((float)(std::lround(v / p.step) * (double)p.step), p.lo, p.hi);
}

std::wstring valueText(const Param& p, float v) {
    static const wchar_t* format[] = {L"%.2f s", L"%.0f%%", L"%.0f px", L"%.0f", L"%.1f", L"%.1f", L"%.0f\u00b0", L"%.0f\u00b0", L"%.0f%%", L"%.1f\u00d7"};
    if (p.unit == AS_PERCENT_OR_OFF && v == 0) return L"Off";
    wchar_t t[32];
    swprintf(t, 32, format[p.unit], v == 0 ? 0.0 : (double)v);
    return t;
}

// ---------------------------------------------------------------- look

DWORD readDword(const wchar_t* key, const wchar_t* name, DWORD fallback) {
    DWORD v = fallback, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v;
}

int px(HWND h, int v) { return MulDiv(v, GetDpiForWindow(h), 96); }

void pickColors() {
    bool dark = !readDword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", 1);
    if (dark) g_colors = {RGB(32, 32, 32), RGB(45, 45, 45), RGB(62, 62, 62), RGB(255, 255, 255), RGB(170, 170, 170), RGB(110, 110, 110), RGB(69, 69, 69), RGB(139, 124, 255), true};
    else g_colors = {RGB(243, 243, 243), RGB(255, 255, 255), RGB(216, 216, 216), RGB(26, 26, 26), RGB(96, 96, 96), RGB(150, 150, 150), RGB(255, 255, 255), RGB(98, 76, 230), false};
    if (g_back) DeleteObject(g_back);
    g_back = CreateSolidBrush(g_colors.back);
}

void applyTheme(HWND h) {
    pickColors();
    BOOL dark = g_colors.dark;
    DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    auto button = [&](int id) { SetWindowTheme(GetDlgItem(h, id), dark ? L"DarkMode_Explorer" : L"Explorer", nullptr); };
    for (int id : {ID_TRY, ID_RESET, ID_RESET_ALL}) button(id);
    for (int id : {(int)ID_CHOICE, ID_CORNER + 0, ID_CORNER + 1, ID_CORNER + 2, ID_CORNER + 3}) {
        HWND box = GetDlgItem(h, id);
        SetWindowTheme(box, dark ? L"DarkMode_CFD" : L"CFD", nullptr);
        COMBOBOXINFO ci = {sizeof ci};
        if (GetComboBoxInfo(box, &ci)) SetWindowTheme(ci.hwndList, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

HFONT makeFont(HWND h, int size, int weight) {
    return CreateFontW(-px(h, size), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

void setIcons(HWND h) {
    UINT dpi = GetDpiForWindow(h);
    for (auto [which, metric] : {std::pair{ICON_SMALL, SM_CXSMICON}, {ICON_BIG, SM_CXICON}}) {
        int s = GetSystemMetricsForDpi(metric, dpi);
        SendMessageW(h, WM_SETICON, which, (LPARAM)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, s, s, LR_SHARED));
    }
}

// Which of the sliders on show is for a colour, or -1.
int hueRow() {
    auto& params = chosen(g_tuned).params;
    for (size_t i = 0; i < params.size(); ++i)
        if (params[i].unit == AS_HUE) return (int)i;
    return -1;
}

const int kWidth = 836, kHeight = 588, kLine = 452, kLine2 = 532;  // client area, in 96 dpi units
const int kTabs = 6;  // in a row
const int kFirstRow = 198, kRow = 34;  // of the sliders

// The colour itself is a button at the end of its slider, and comes right after it for the Tab key.
void placeSwatch(HWND h) {
    int i = hueRow();
    HWND s = GetDlgItem(h, ID_SWATCH);
    if (i >= 0) SetWindowPos(s, GetDlgItem(h, ID_SLIDER + i), px(h, kWidth - 80), px(h, kFirstRow + kRow * i + 3), px(h, 60), px(h, 28), SWP_NOACTIVATE);
    ShowWindow(s, i >= 0 ? SW_SHOW : SW_HIDE);
}

void layout(HWND h) {
    if (g_font) DeleteObject(g_font);
    if (g_fontBold) DeleteObject(g_fontBold);
    g_font = makeFont(h, 14, FW_NORMAL);
    g_fontBold = makeFont(h, 15, FW_SEMIBOLD);
    auto place = [&](int id, int x, int y, int w, int height) {
        HWND c = GetDlgItem(h, id);
        MoveWindow(c, px(h, x), px(h, y), px(h, w), px(h, height), FALSE);
        SendMessageW(c, WM_SETFONT, (WPARAM)g_font, FALSE);
    };
    for (int c = 0; c < CATEGORIES; ++c) place(ID_TAB + c, 20 + 134 * (c % kTabs), 18 + 62 * (c / kTabs), 126, 54);
    place(ID_LABEL, 20, 154, 130, 28);
    place(ID_CHOICE, 158, 154, kWidth - 294, 560);
    place(ID_TRY, kWidth - 124, 153, 104, 30);
    place(ID_HINT, kWidth - 124, 154, 104, 28);
    place(ID_NOTE, 20, 204, kWidth - 40, 80);
    for (int i = 0; i < kMaxParams; ++i) {
        int y = kFirstRow + kRow * i;
        place(ID_NAME + i, 20, y, 134, kRow);
        place(ID_SLIDER + i, 158, y, kWidth - 250, kRow);
        place(ID_VALUE + i, kWidth - 86, y, 66, kRow);
    }
    placeSwatch(h);
    place(ID_RESET, kWidth - 148, 406, 128, 30);
    place(ID_CORNERS, 20, 486, 134, 28);
    for (int i = 0; i < 4; ++i) {
        place(ID_CORNER_NAME + i, 158 + 166 * i, 462, 160, 22);
        place(ID_CORNER + i, 158 + 166 * i, 486, 160, 200);
    }
    place(ID_STARTUP, 20, 546, 320, 28);
    place(ID_RESET_ALL, kWidth - 148, 545, 128, 30);
    setIcons(h);
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

Gdiplus::Color solid(COLORREF c, BYTE a = 255) { return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); }

void roundedBox(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float corner) {
    path.AddArc(x, y, corner, corner, 180, 90);
    path.AddArc(x + w - corner, y, corner, corner, 270, 90);
    path.AddArc(x + w - corner, y + h - corner, corner, corner, 0, 90);
    path.AddArc(x, y + h - corner, corner, corner, 90, 90);
    path.CloseFigure();
}

struct Rgb { double c[3]; };                 // each from 0 to 1
struct Hsv { double h = 0, s = 0, v = 0; };  // 0 to 360, and 0 to 1

double largest(const Rgb& x) { return std::max({x.c[0], x.c[1], x.c[2]}); }
double smallest(const Rgb& x) { return std::min({x.c[0], x.c[1], x.c[2]}); }
Rgb fromCode(unsigned code) { return {{(code >> 16 & 255) / 255., (code >> 8 & 255) / 255., (code & 255) / 255.}}; }
unsigned toCode(const Rgb& x) {
    unsigned code = 0;
    for (double v : x.c) code = code << 8 | (unsigned)std::lround(std::clamp(v, 0., 1.) * 255);
    return code;
}
Gdiplus::Color opaque(unsigned code) { return Gdiplus::Color(0xFF000000 | code); }

Hsv toHsv(const Rgb& x) {
    double hi = largest(x), d = hi - smallest(x);
    Hsv r = {0, hi > 0 ? d / hi : 0, hi};
    if (d <= 0) return r;
    int i = x.c[0] == hi ? 0 : x.c[1] == hi ? 1 : 2;
    r.h = 60 * (2 * i + (x.c[(i + 1) % 3] - x.c[(i + 2) % 3]) / d);
    if (r.h < 0) r.h += 360;
    return r;
}
Rgb fromHsv(const Hsv& x) {
    Rgb r;
    for (int i = 0; i < 3; ++i) {
        double away = std::abs(std::remainder(x.h - 120 * i, 360));  // from red, green and blue
        r.c[i] = x.v * (1 - x.s * (1 - std::clamp(2 - away / 60, 0., 1.)));
    }
    return r;
}

// The same turn around the colour wheel as hue() in shaders.h, which then does what tinted() does.
Rgb turned(unsigned base, double degrees) {
    Rgb b = fromCode(base), r;
    double a = degrees * 3.14159265358979 / 180, grey = (b.c[0] + b.c[1] + b.c[2]) / 3 * (1 - std::cos(a));
    for (int i = 0; i < 3; ++i)
        r.c[i] = std::max(0., b.c[i] * std::cos(a) + (b.c[(i + 2) % 3] - b.c[(i + 1) % 3]) * std::sin(a) / std::sqrt(3.) + grey);
    return r;
}
Rgb tinted(Rgb x, double saturation, double brightness) {
    double hi = largest(x);
    for (double& v : x.c) v = std::max(0., hi + (v - hi) * saturation) * brightness;
    return x;
}
Gdiplus::Color hueColor(const Param& p, float degrees) { return opaque(toCode(turned(p.base, degrees))); }

// The colour that one of the settings comes to.
unsigned colourOf(int c, int e, int i) {
    return toCode(tinted(turned(g_effects[c].effects[e].params[i].base, g_value[c][e][i]), g_tint[c][e][0], g_tint[c][e][1]));
}

// The other way round: the settings that give a colour. Effects have several shades of it, so it is not kept as such.
void setColour(int c, int e, int i, const Hsv& to) {
    const Param& p = g_effects[c].effects[e].params[i];
    if (toCode(fromHsv(to)) == p.base) {
        g_value[c][e][i] = p.def;
        g_tint[c][e][0] = g_tint[c][e][1] = 1;
        return;
    }
    auto off = [&](double d) { return std::abs(std::remainder(toHsv(turned(p.base, d)).h - to.h, 360)); };
    double best = 0;
    for (int d = 1; d < 360; ++d)
        if (off(d) < off(best)) best = d;
    for (double by = 0.5; by > 0.001; by /= 2)
        for (double d : {best - by, best + by})
            if (d >= p.lo && d <= p.hi && off(d) < off(best)) { best = d; break; }
    Hsv own = toHsv(turned(p.base, best));
    g_value[c][e][i] = (float)best;
    g_tint[c][e][0] = (float)(to.s / own.s);
    g_tint[c][e][1] = (float)(to.v / own.v);
}

// ---------------------------------------------------------------- sliders

// Windows' own slider, for its keyboard and screen reader support, but drawn and dragged by the code here. It is
// always drawn whole: Windows repaints only its own, smaller thumb, which would leave bits of this one behind.

struct Rail { float from, to, y, r; };  // where the middle of the thumb can be, and its radius
Rail railOf(HWND s) {
    RECT c;
    GetClientRect(s, &c);
    float r = (float)px(s, 10);
    return {r + 1, c.right - r - 1, c.bottom / 2.f, r};
}
float thumbAt(HWND s) {
    Rail a = railOf(s);
    return a.from + (a.to - a.from) * SendMessageW(s, TBM_GETPOS, 0, 0) / kSteps;
}

void drawSlider(HWND s, HDC dc) {
    using namespace Gdiplus;
    RECT all;
    GetClientRect(s, &all);
    FillRect(dc, &all, g_back);
    size_t i = GetDlgCtrlID(s) - ID_SLIDER;
    auto& params = chosen(g_tuned).params;
    if (i >= params.size()) return;
    const Param& p = params[i];
    Rail a = railOf(s);
    float cx = thumbAt(s), r = a.r - 0.5f, in = (float)px(s, GetCapture() == s ? 7 : 6);
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    auto line = [&](float from, float to, float width, const Brush& b) {
        Pen pen(&b, width);
        pen.SetStartCap(LineCapRound);
        pen.SetEndCap(LineCapRound);
        g.DrawLine(&pen, from, a.y, to, a.y);
    };
    SolidBrush track(solid(g_colors.track)), accent(solid(g_colors.accent)), ring(solid(g_colors.thumb));
    if (p.unit == AS_HUE) {
        const int n = 25;
        Color colors[n];
        REAL at[n];
        for (int k = 0; k < n; ++k) {
            at[k] = k / (n - 1.f);
            colors[k] = hueColor(p, p.lo + (p.hi - p.lo) * at[k]);
        }
        // Wider than the line, whose round ends would otherwise start the colours over.
        float end = (float)px(s, 8), span = a.to - a.from + 2 * end;
        for (int k = 1; k < n - 1; ++k) at[k] = (end + (a.to - a.from) * at[k]) / span;
        LinearGradientBrush rainbow(PointF(a.from - end, 0), PointF(a.to + end, 0), colors[0], colors[n - 1]);
        rainbow.SetInterpolationColors(colors, at, n);
        line(a.from, a.to, (float)px(s, 10), rainbow);
        accent.SetColor(hueColor(p, fromSlider(p, (int)SendMessageW(s, TBM_GETPOS, 0, 0))));
        in += px(s, 1);
    } else {
        line(a.from, a.to, (float)px(s, 4), track);
        line(a.from, cx, (float)px(s, 4), accent);
    }
    g.FillEllipse(&ring, cx - r, a.y - r, 2 * r, 2 * r);
    // The outline also shows keyboard focus.
    bool focus = GetFocus() == s && !(SendMessageW(s, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
    Pen edge(focus ? solid(g_colors.text) : solid(g_colors.track, 160), focus ? 2.f : 1.f);
    g.DrawEllipse(&edge, cx - r, a.y - r, 2 * r, 2 * r);
    g.FillEllipse(&accent, cx - in, a.y - in, 2 * in, 2 * in);
}

LRESULT CALLBACK sliderProc(HWND s, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    auto tell = [&](int what) { SendMessageW(GetParent(s), WM_HSCROLL, what, (LPARAM)s); };
    auto moveTo = [&](float x) {
        Rail a = railOf(s);
        int pos = std::clamp((int)std::lround((x - a.from) / (a.to - a.from) * kSteps), 0, kSteps);
        if (pos == SendMessageW(s, TBM_GETPOS, 0, 0)) return;
        SendMessageW(s, TBM_SETPOS, TRUE, pos);
        tell(TB_THUMBTRACK);
    };
    switch (m) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(s, &ps), mem;
            RECT r;
            GetClientRect(s, &r);
            if (HPAINTBUFFER b = BeginBufferedPaint(dc, &r, BPBF_COMPATIBLEBITMAP, nullptr, &mem)) {
                drawSlider(s, mem);
                EndBufferedPaint(b, TRUE);
            }
            EndPaint(s, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            drawSlider(s, (HDC)w);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            // Beside the thumb, it jumps to the pointer; either way it can then be dragged.
            float x = (float)GET_X_LPARAM(l), off = x - thumbAt(s);
            g_grab = std::abs(off) <= railOf(s).r ? off : 0;
            SetFocus(s);
            SetCapture(s);
            moveTo(x - g_grab);
            InvalidateRect(s, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (GetCapture() != s) break;
            moveTo(GET_X_LPARAM(l) - g_grab);
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() == s) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            tell(TB_ENDTRACK);
            InvalidateRect(s, nullptr, FALSE);
            return 0;
        case WM_NCDESTROY:
            RemoveWindowSubclass(s, sliderProc, 0);
            break;
    }
    LRESULT result = DefSubclassProc(s, m, w, l);
    switch (m) {
        case TBM_SETPOS: case WM_KEYDOWN: case WM_KEYUP: case WM_MOUSEWHEEL: case WM_SETFOCUS: case WM_KILLFOCUS: case WM_UPDATEUISTATE:
            InvalidateRect(s, nullptr, FALSE);
    }
    return result;
}

// The colour that was chosen, which is also the button that opens the picker.
void drawSwatch(const DRAWITEMSTRUCT* d) {
    using namespace Gdiplus;
    int i = hueRow();
    HDC dc;
    HPAINTBUFFER b = BeginBufferedPaint(d->hDC, &d->rcItem, BPBF_COMPATIBLEBITMAP, nullptr, &dc);
    if (!b) return;
    RECT r = d->rcItem;
    FillRect(dc, &r, g_back);
    if (i >= 0) {
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        POINT p;
        GetCursorPos(&p);
        bool focus = (d->itemState & ODS_FOCUS) && !(d->itemState & ODS_NOFOCUSRECT), hot = WindowFromPoint(p) == d->hwndItem || g_picker;
        float line = focus ? 2.f : 1.f;
        GraphicsPath box;
        roundedBox(box, line / 2 + 1, line / 2 + 1, r.right - line - 3, r.bottom - line - 3, (float)px(d->hwndItem, 10));
        SolidBrush fill(opaque(colourOf(g_tuned, g_chosen[g_tuned], i)));
        Pen edge(solid(focus || hot ? g_colors.text : g_colors.track), line);
        g.FillPath(&fill, &box);
        g.DrawPath(&edge, &box);
    }
    EndBufferedPaint(b, TRUE);
}

LRESULT CALLBACK swatchProc(HWND s, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_SETCURSOR) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
    }
    if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE) {  // its outline shows that it can be clicked
        TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, s, 0};
        if (m == WM_MOUSEMOVE && !GetPropW(s, L"Hot")) {
            TrackMouseEvent(&t);
            SetPropW(s, L"Hot", (HANDLE)1);
            InvalidateRect(s, nullptr, FALSE);
        } else if (m == WM_MOUSELEAVE) {
            RemovePropW(s, L"Hot");
            InvalidateRect(s, nullptr, FALSE);
        }
    }
    if (m == WM_NCDESTROY) RemoveWindowSubclass(s, swatchProc, 0);
    return DefSubclassProc(s, m, w, l);
}

// What a slider is set to.
void drawValue(const DRAWITEMSTRUCT* d) {
    size_t i = d->CtlID - ID_VALUE;
    auto& params = chosen(g_tuned).params;
    HDC dc;
    HPAINTBUFFER b = BeginBufferedPaint(d->hDC, &d->rcItem, BPBF_COMPATIBLEBITMAP, nullptr, &dc);
    if (!b) return;
    RECT r = d->rcItem;
    FillRect(dc, &r, g_back);
    if (i < params.size()) {
        wchar_t t[32];
        GetWindowTextW(d->hwndItem, t, 32);
        HGDIOBJ old = SelectObject(dc, g_font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, g_colors.text);
        DrawTextW(dc, t, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX);
        SelectObject(dc, old);
    }
    EndBufferedPaint(b, TRUE);
}

// ---------------------------------------------------------------- tabs and checkbox

// One tab per category: its name, and below it the effect chosen there.
LRESULT drawTab(NMCUSTOMDRAW* d) {
    using namespace Gdiplus;
    if (d->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND b = d->hdr.hwndFrom;
    RECT r;
    GetClientRect(b, &r);
    FillRect(d->hdc, &r, g_back);
    bool on = SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED, hot = d->uItemState & CDIS_HOT;
    LRESULT ui = SendMessageW(b, WM_QUERYUISTATE, 0, 0);
    bool focus = GetFocus() == b && !(ui & UISF_HIDEFOCUS);
    {
        Graphics g(d->hdc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        float line = on || focus ? (float)px(b, 2) : 1.f;
        GraphicsPath box;
        roundedBox(box, line / 2, line / 2, r.right - line - 1, r.bottom - line - 1, (float)px(b, 14));
        SolidBrush fill(solid(on || hot ? g_colors.card : g_colors.back));
        Pen edge(solid(focus ? g_colors.text : on ? g_colors.accent : g_colors.line), line);
        g.FillPath(&fill, &box);
        g.DrawPath(&edge, &box);
    }
    wchar_t t[80];
    GetWindowTextW(b, t, 80);
    std::wstring text = t, effect;
    if (size_t cut = text.find(L'\n'); cut != text.npos) {
        effect = text.substr(cut + 1);
        text.resize(cut);
    }
    int side = px(b, 10), middle = r.bottom / 2;
    RECT top = {side, px(b, 7), r.right - side, middle + px(b, 1)}, bottom = {side, middle, r.right - side, r.bottom - px(b, 7)};
    SetBkMode(d->hdc, TRANSPARENT);
    HGDIOBJ old = SelectObject(d->hdc, g_fontBold);
    SetTextColor(d->hdc, g_colors.text);
    DrawTextW(d->hdc, text.c_str(), -1, &top, DT_SINGLELINE | DT_VCENTER | (ui & UISF_HIDEACCEL ? DT_HIDEPREFIX : 0));
    SelectObject(d->hdc, g_font);
    SetTextColor(d->hdc, on ? g_colors.accent : g_colors.dim);
    DrawTextW(d->hdc, effect.c_str(), -1, &bottom, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(d->hdc, old);
    return CDRF_SKIPDEFAULT;
}

// A themed checkbox cannot have light text, so it is drawn here, in the slider's style.
LRESULT drawCheckbox(NMCUSTOMDRAW* d) {
    using namespace Gdiplus;
    if (d->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND b = d->hdr.hwndFrom;
    RECT r;
    GetClientRect(b, &r);
    FillRect(d->hdc, &r, g_back);
    bool on = SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED, hot = d->uItemState & CDIS_HOT;
    {
        Graphics g(d->hdc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        float s = (float)px(b, 18), x = 0.5f, y = (r.bottom - s) / 2, c = (float)px(b, 8);
        GraphicsPath box;
        roundedBox(box, x, y, s, s, c);
        if (on) {
            SolidBrush fill(solid(g_colors.accent));
            g.FillPath(&fill, &box);
            Pen tick(g_colors.dark ? Color(20, 20, 20) : Color(255, 255, 255), s / 10);
            tick.SetStartCap(LineCapRound);
            tick.SetEndCap(LineCapRound);
            tick.SetLineJoin(LineJoinRound);
            PointF p[] = {{x + s * .27f, y + s * .52f}, {x + s * .44f, y + s * .68f}, {x + s * .74f, y + s * .35f}};
            g.DrawLines(&tick, p, 3);
        } else {
            Pen edge(solid(hot ? g_colors.text : g_colors.dim), 1.f);
            g.DrawPath(&edge, &box);
        }
    }
    wchar_t t[80];
    GetWindowTextW(b, t, 80);
    LRESULT ui = SendMessageW(b, WM_QUERYUISTATE, 0, 0);
    HGDIOBJ old = SelectObject(d->hdc, g_font);
    SetBkMode(d->hdc, TRANSPARENT);
    SetTextColor(d->hdc, g_colors.text);
    RECT tr = r;
    tr.left = px(b, 28);
    UINT how = DT_SINGLELINE | DT_VCENTER | (ui & UISF_HIDEACCEL ? DT_HIDEPREFIX : 0);
    DrawTextW(d->hdc, t, -1, &tr, how);
    if (GetFocus() == b && !(ui & UISF_HIDEFOCUS)) {
        RECT f = tr;
        DrawTextW(d->hdc, t, -1, &f, DT_SINGLELINE | DT_CALCRECT);
        RECT box = {tr.left - px(b, 4), r.top + 1, tr.left + (f.right - f.left) + px(b, 4), r.bottom - 1};
        HBRUSH line = CreateSolidBrush(g_colors.text);
        FrameRect(d->hdc, &box, line);
        DeleteObject(line);
    }
    SelectObject(d->hdc, old);
    return CDRF_SKIPDEFAULT;
}

// ---------------------------------------------------------------- settings window

void enableTry(HWND h) {
    EnableWindow(GetDlgItem(h, ID_TRY), !g_preview && (g_tuned < DRAGGING || g_tuned == SWITCHING) && enabled(g_tuned));
}

void showValue(HWND h, int i) {
    const Param& p = chosen(g_tuned).params[i];
    SetDlgItemTextW(h, ID_VALUE + i, valueText(p, g_value[g_tuned][g_chosen[g_tuned]][i]).c_str());
    InvalidateRect(GetDlgItem(h, p.unit == AS_HUE ? (int)ID_SWATCH : ID_VALUE + i), nullptr, FALSE);
}

void enableReset(HWND h) {
    auto& params = chosen(g_tuned).params;
    bool changed = false;
    for (size_t i = 0; i < params.size(); ++i) changed |= g_value[g_tuned][g_chosen[g_tuned]][i] != params[i].def;
    for (auto& t : g_tint[g_tuned][g_chosen[g_tuned]]) changed |= hueRow() >= 0 && t != 1;
    EnableWindow(GetDlgItem(h, ID_RESET), changed);
}

// Opens the tab of one category, with the sliders of the effect chosen there.
void showCategory(HWND h, int c) {
    g_tuned = c;
    const Effect& e = chosen(c);
    CheckRadioButton(h, ID_TAB, ID_TAB + (int)CATEGORIES - 1, ID_TAB + c);
    for (int t = 0; t < CATEGORIES; ++t)
        SetDlgItemTextW(h, ID_TAB + t, (std::wstring(g_effects[t].label) + L"\n" + chosen(t).name).c_str());
    HWND box = GetDlgItem(h, ID_CHOICE);
    SendMessageW(box, CB_RESETCONTENT, 0, 0);
    for (auto& each : g_effects[c].effects) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)each.name);
    SendMessageW(box, CB_SETCURSEL, g_chosen[c], 0);
    auto show = [&](int id, bool on) { ShowWindow(GetDlgItem(h, id), on ? SW_SHOW : SW_HIDE); };
    show(ID_TRY, c < DRAGGING || c == SWITCHING);
    const wchar_t* hint = c == DRAGGING ? L"Drag to try" : c == DRAWING ? L"Win+Shift+drag" : c == ROLLING ? L"Scroll title bar" : c == FADING ? L"Win+Alt+scroll" : c == ZOOMING ? L"Win+scroll" : nullptr;
    show(ID_HINT, hint && enabled(c));
    if (hint) SetDlgItemTextW(h, ID_HINT, hint);
    enableTry(h);
    SetDlgItemTextW(h, ID_NOTE, e.note);
    show(ID_NOTE, e.params.empty());
    show(ID_RESET, !e.params.empty());
    enableReset(h);
    for (int i = 0; i < kMaxParams; ++i) {
        bool used = i < (int)e.params.size();
        if (used) {
            SetDlgItemTextW(h, ID_NAME + i, e.params[i].label);
            SetDlgItemTextW(h, ID_SLIDER + i, e.params[i].label);
            SendDlgItemMessageW(h, ID_SLIDER + i, TBM_SETPOS, TRUE, toSlider(e.params[i], g_value[c][g_chosen[c]][i]));
            showValue(h, i);
            if (e.params[i].unit == AS_HUE) SetDlgItemTextW(h, ID_SWATCH, (std::wstring(e.params[i].label) + L", more choices").c_str());
        }
        for (int id : {ID_NAME, ID_SLIDER, ID_VALUE}) show(id + i, used && !(id == ID_VALUE && e.params[i].unit == AS_HUE));
    }
    placeSwatch(h);
}

// ---------------------------------------------------------------- colour picker

// Opens at the swatch, and closes as soon as something else is clicked. What it shows is in use at once; Esc takes it back.
struct Picker {
    int c, e, i;  // the setting it is for
    Hsv at;
    float before[3];
    HWND code = nullptr;
    int part = 0;           // what the arrow keys act on
    bool keys = false;      // show which part that is
    bool typing = false;    // the code is being typed, so leave it alone
    bool telling = false;   // the code is being filled in, not typed
    int dragging = -1;
    HFONT font = nullptr;
    HBRUSH box = nullptr;
} g_pick;
ULONGLONG g_pickerClosed;

enum { PART_SQUARE, PART_STRIP, PART_CODE, PART_PRESETS };
const unsigned kPresets[] = {0xFFFFFF, 0x000000, 0xFF3B30, 0xFF8014, 0xFFD60A, 0x1AF24D, 0x1F73FF, 0x8B7CFF};
const int kPresetCount = (int)std::size(kPresets), kPickerWidth = 268, kPickerHeight = 292;

RECT partRect(HWND h, int part) {  // in 96 dpi units, then scaled
    RECT r = part == PART_SQUARE ? RECT{14, 14, 254, 170} : part == PART_STRIP ? RECT{14, 184, 254, 200} : part == PART_CODE ? RECT{84, 214, 180, 242}
             : RECT{14 + 31 * (part - PART_PRESETS), 256, 14 + 31 * (part - PART_PRESETS) + 23, 279};
    return {px(h, r.left), px(h, r.top), px(h, r.right), px(h, r.bottom)};
}

void showCode() {
    wchar_t t[16];
    swprintf(t, 16, L"#%06X", toCode(fromHsv(g_pick.at)));
    g_pick.telling = true;
    SetWindowTextW(g_pick.code, t);
    g_pick.telling = false;
}

void pickColour(HWND h, const Hsv& to) {
    g_pick.at = to;
    setColour(g_pick.c, g_pick.e, g_pick.i, to);
    if (!g_pick.typing) showCode();
    InvalidateRect(h, nullptr, FALSE);
    HWND s = GetParent(h);
    const Param& p = g_effects[g_pick.c].effects[g_pick.e].params[g_pick.i];
    SendDlgItemMessageW(s, ID_SLIDER + g_pick.i, TBM_SETPOS, TRUE, toSlider(p, g_value[g_pick.c][g_pick.e][g_pick.i]));
    showValue(s, g_pick.i);
    enableReset(s);
}

// A grey has no hue, and black no saturation either, so those stay where they were.
void pickCode(HWND h, unsigned code) {
    Hsv to = toHsv(fromCode(code));
    if (to.s <= 0) to.h = g_pick.at.h;
    if (to.v <= 0) to.s = g_pick.at.s;
    pickColour(h, to);
}

void pickAt(HWND h, int part, int x, int y) {
    RECT r = partRect(h, part);
    double across = std::clamp((x - r.left) / (double)(r.right - r.left), 0., 1.), down = std::clamp((y - r.top) / (double)(r.bottom - r.top), 0., 1.);
    Hsv to = g_pick.at;
    if (part == PART_STRIP) to.h = across * 360;
    else to.s = across, to.v = 1 - down;
    pickColour(h, to);
}

void drawPicker(HWND h, HDC dc) {
    using namespace Gdiplus;
    RECT all;
    GetClientRect(h, &all);
    HBRUSH back = CreateSolidBrush(g_colors.card);
    FillRect(dc, &all, back);
    DeleteObject(back);
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    unsigned now = toCode(fromHsv(g_pick.at));
    auto shape = [&](GraphicsPath& path, const RECT& r, int corner) {
        roundedBox(path, r.left + 0.5f, r.top + 0.5f, r.right - r.left - 1.f, r.bottom - r.top - 1.f, (float)px(h, corner));
    };
    Pen edge(solid(g_colors.track), 1.f), focus(solid(g_colors.text), (float)px(h, 2));
    auto outline = [&](const RECT& r, int corner, int part) {
        GraphicsPath path;
        shape(path, r, corner);
        g.DrawPath(&edge, &path);
        if (!g_pick.keys || part != g_pick.part) return;
        RECT o = r;
        InflateRect(&o, px(h, 4), px(h, 4));
        GraphicsPath ring;
        shape(ring, o, corner + 6);
        g.DrawPath(&focus, &ring);
    };
    auto knob = [&](float x, float y, float r, unsigned colour) {
        SolidBrush fill(opaque(colour)), white(Color(255, 255, 255));
        Pen dark(Color(120, 0, 0, 0), 1.f);
        g.FillEllipse(&white, x - r, y - r, 2 * r, 2 * r);
        g.DrawEllipse(&dark, x - r, y - r, 2 * r, 2 * r);
        g.FillEllipse(&fill, x - r + px(h, 2), y - r + px(h, 2), 2 * (r - px(h, 2)), 2 * (r - px(h, 2)));
    };

    // Saturation from left to right, brightness from the bottom up.
    RECT r = partRect(h, PART_SQUARE);
    {
        GraphicsPath path;
        shape(path, r, 10);
        LinearGradientBrush pale(PointF(r.left - 1.f, 0), PointF(r.right + 1.f, 0), Color(255, 255, 255), opaque(toCode(fromHsv({g_pick.at.h, 1, 1}))));
        LinearGradientBrush dark(PointF(0, r.top - 1.f), PointF(0, r.bottom + 1.f), Color(0, 0, 0, 0), Color(255, 0, 0, 0));
        g.FillPath(&pale, &path);
        g.FillPath(&dark, &path);
        outline(r, 10, PART_SQUARE);
        knob(r.left + (float)g_pick.at.s * (r.right - r.left), r.bottom - (float)g_pick.at.v * (r.bottom - r.top), (float)px(h, 8), now);
    }
    r = partRect(h, PART_STRIP);
    {
        GraphicsPath path;
        shape(path, r, 16);
        Color colors[7];
        REAL at[7];
        for (int k = 0; k < 7; ++k) {
            colors[k] = opaque(toCode(fromHsv({60. * k, 1, 1})));
            at[k] = k / 6.f;
        }
        LinearGradientBrush rainbow(PointF(r.left - 1.f, 0), PointF(r.right + 1.f, 0), colors[0], colors[6]);
        rainbow.SetInterpolationColors(colors, at, 7);
        g.FillPath(&rainbow, &path);
        outline(r, 16, PART_STRIP);
        knob(r.left + (float)(g_pick.at.h / 360) * (r.right - r.left), (r.top + r.bottom) / 2.f, (float)px(h, 10), toCode(fromHsv({g_pick.at.h, 1, 1})));
    }
    // The colour as it is now, next to its code.
    r = partRect(h, PART_CODE);
    {
        RECT s = {px(h, 14), r.top, px(h, 74), r.bottom};
        GraphicsPath path, field;
        shape(path, s, 10);
        SolidBrush fill(opaque(now)), under(solid(g_colors.back));
        g.FillPath(&fill, &path);
        g.DrawPath(&edge, &path);
        shape(field, r, 10);
        g.FillPath(&under, &field);
        outline(r, 10, PART_CODE);
    }
    for (int k = 0; k < kPresetCount; ++k) {
        r = partRect(h, PART_PRESETS + k);
        GraphicsPath path;
        shape(path, r, 23);
        SolidBrush fill(opaque(kPresets[k]));
        g.FillPath(&fill, &path);
        outline(r, 23, PART_PRESETS + k);
    }
}

void focusPart(HWND h, int part) {
    g_pick.part = part;
    g_pick.keys = true;
    if (part == PART_CODE) {
        SetFocus(g_pick.code);
        SendMessageW(g_pick.code, EM_SETSEL, 0, -1);
    } else SetFocus(h);
    InvalidateRect(h, nullptr, FALSE);
}

// Keys that work everywhere in the picker, also while a code is being typed.
bool pickerKey(HWND h, WPARAM key) {
    if (key == VK_ESCAPE) {
        g_value[g_pick.c][g_pick.e][g_pick.i] = g_pick.before[0];
        for (int n : {0, 1}) g_tint[g_pick.c][g_pick.e][n] = g_pick.before[n + 1];
        SendDlgItemMessageW(GetParent(h), ID_SLIDER + g_pick.i, TBM_SETPOS, TRUE,
                            toSlider(g_effects[g_pick.c].effects[g_pick.e].params[g_pick.i], g_pick.before[0]));
    } else if (key == VK_TAB) {
        const int n = PART_PRESETS + kPresetCount;
        focusPart(h, (g_pick.part + (GetKeyState(VK_SHIFT) < 0 ? n - 1 : 1)) % n);
        return true;
    } else if (key != VK_RETURN || (g_pick.part >= PART_PRESETS && g_pick.keys)) return false;
    DestroyWindow(h);
    return true;
}

LRESULT CALLBACK codeProc(HWND s, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_KEYDOWN && pickerKey(GetParent(s), w)) return 0;
    if (m == WM_CHAR && (w == VK_TAB || w == VK_RETURN || w == VK_ESCAPE)) return 0;  // would only beep
    if (m == WM_NCDESTROY) RemoveWindowSubclass(s, codeProc, 0);
    return DefSubclassProc(s, m, w, l);
}

LRESULT CALLBACK pickerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE: {
            g_picker = h;
            g_pick.font = makeFont(h, 14, FW_NORMAL);
            g_pick.box = CreateSolidBrush(g_colors.back);
            RECT r = partRect(h, PART_CODE);
            int side = px(h, 10), line = px(h, 19), top = (r.top + r.bottom - line) / 2;
            HWND e = g_pick.code = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_UPPERCASE | ES_AUTOHSCROLL, r.left + side, top,
                                                   r.right - r.left - 2 * side, line, h, (HMENU)(INT_PTR)ID_CODE, g_inst, nullptr);
            SendMessageW(e, WM_SETFONT, (WPARAM)g_pick.font, FALSE);
            SendMessageW(e, EM_SETLIMITTEXT, 7, 0);
            SetWindowSubclass(e, codeProc, 0, 0);
            showCode();
            DWORD corner = DWMWCP_ROUND;
            DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps), mem;
            RECT r;
            GetClientRect(h, &r);
            if (HPAINTBUFFER b = BeginBufferedPaint(dc, &r, BPBF_COMPATIBLEBITMAP, nullptr, &mem)) {
                drawPicker(h, mem);
                EndBufferedPaint(b, TRUE);
            }
            EndPaint(h, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            drawPicker(h, (HDC)w);
            return 0;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)w, g_colors.text);
            SetBkColor((HDC)w, g_colors.back);
            return (LRESULT)g_pick.box;
        case WM_COMMAND:
            if (LOWORD(w) == ID_CODE && HIWORD(w) == EN_CHANGE && !g_pick.telling) {
                wchar_t t[16];
                GetWindowTextW(g_pick.code, t, 16);
                const wchar_t* digits = *t == L'#' ? t + 1 : t;
                if (wcslen(digits) != 6 || wcsspn(digits, L"0123456789ABCDEFabcdef") != 6) return 0;  // not all there yet
                g_pick.typing = true;
                pickCode(h, wcstoul(digits, nullptr, 16));
                g_pick.typing = false;
            } else if (LOWORD(w) == ID_CODE && HIWORD(w) == EN_SETFOCUS) {
                g_pick.part = PART_CODE;
                InvalidateRect(h, nullptr, FALSE);
            } else if (LOWORD(w) == ID_CODE && HIWORD(w) == EN_KILLFOCUS) {
                showCode();  // in case it was left half typed
            }
            return 0;
        case WM_LBUTTONDOWN: {
            POINT p = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            SetFocus(h);
            g_pick.keys = false;
            for (int part = 0; part < PART_PRESETS + kPresetCount; ++part) {
                RECT r = partRect(h, part), wide = r;
                InflateRect(&wide, px(h, part < PART_CODE ? 6 : 3), px(h, part < PART_CODE ? 6 : 3));
                if (part == PART_CODE || !PtInRect(&wide, p)) continue;
                g_pick.part = part;
                if (part >= PART_PRESETS) pickCode(h, kPresets[part - PART_PRESETS]);
                else {
                    g_pick.dragging = part;
                    SetCapture(h);
                    pickAt(h, part, p.x, p.y);
                }
                break;
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_pick.dragging >= 0) pickAt(h, g_pick.dragging, GET_X_LPARAM(l), GET_Y_LPARAM(l));
            return 0;
        case WM_LBUTTONUP:
            if (g_pick.dragging >= 0) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            g_pick.dragging = -1;
            return 0;
        case WM_KEYDOWN: {
            if (pickerKey(h, w)) return 0;
            int x = (w == VK_RIGHT) - (w == VK_LEFT), y = (w == VK_UP) - (w == VK_DOWN), part = g_pick.part;
            if (part >= PART_PRESETS && (w == VK_SPACE || w == VK_RETURN)) pickCode(h, kPresets[part - PART_PRESETS]);
            if (!x && !y) return 0;
            g_pick.keys = true;
            Hsv to = g_pick.at;
            if (part >= PART_PRESETS) {
                focusPart(h, PART_PRESETS + (part - PART_PRESETS + (x ? x : -y) + kPresetCount) % kPresetCount);
                return 0;
            }
            if (part == PART_STRIP) to.h = std::clamp(to.h + 2. * (x ? x : y), 0., 360.);
            else to.s = std::clamp(to.s + 0.02 * x, 0., 1.), to.v = std::clamp(to.v + 0.02 * y, 0., 1.);
            pickColour(h, to);
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE) PostMessageW(h, WM_CLOSE, 0, 0);
            return 0;
        case WM_DESTROY:
            saveEffect(g_pick.c, g_pick.e);
            DeleteObject(g_pick.font);
            DeleteObject(g_pick.box);
            g_picker = nullptr;
            g_pickerClosed = GetTickCount64();
            if (g_settings) {
                showValue(g_settings, g_pick.i);
                enableReset(g_settings);
            }
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void openPicker(HWND settings) {
    int i = hueRow();
    // The click that asks for it may be the one that has just closed it.
    if (i < 0 || g_picker || GetTickCount64() - g_pickerClosed < 200) return;
    g_pick = {};
    g_pick.c = g_tuned;
    g_pick.e = g_chosen[g_tuned];
    g_pick.i = i;
    g_pick.before[0] = g_value[g_pick.c][g_pick.e][i];
    for (int n : {0, 1}) g_pick.before[n + 1] = g_tint[g_pick.c][g_pick.e][n];
    const Param& p = g_effects[g_pick.c].effects[g_pick.e].params[i];
    g_pick.at = toHsv(fromCode(colourOf(g_pick.c, g_pick.e, i)));
    Hsv full = toHsv(turned(p.base, g_pick.before[0]));
    if (g_pick.at.s < 0.02) g_pick.at.h = full.h;
    if (g_pick.at.v <= 0) g_pick.at.s = std::clamp(full.s * g_pick.before[1], 0., 1.);
    RECT s;
    GetWindowRect(GetDlgItem(settings, ID_SWATCH), &s);
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(MonitorFromRect(&s, MONITOR_DEFAULTTONEAREST), &mi);
    int w = px(settings, kPickerWidth), t = px(settings, kPickerHeight), gap = px(settings, 6);
    int x = std::clamp<int>(s.right - w, mi.rcWork.left, std::max<int>(mi.rcWork.left, mi.rcWork.right - w));
    int y = s.bottom + gap + t <= mi.rcWork.bottom ? s.bottom + gap : std::max<int>(mi.rcWork.top, s.top - gap - t);
    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, kPickerClass, p.label, WS_POPUP | WS_CLIPCHILDREN, x, y, w, t, settings, nullptr, g_inst, nullptr);
    if (h) ShowWindow(h, SW_SHOW);
}

void endPreview(HWND h) {
    KillTimer(h, TIMER_TRY);
    KillTimer(h, TIMER_BACK);
    g_preview = nullptr;
    enableTry(h);
}

LRESULT CALLBACK settingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE: {
            g_settings = h;
            pickColors();
            auto add = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
                return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, h, (HMENU)(INT_PTR)id, g_inst, nullptr);
            };
            for (int c = 0; c < CATEGORIES; ++c) add(L"BUTTON", L"", BS_AUTORADIOBUTTON | BS_PUSHLIKE | (c ? 0 : WS_GROUP), ID_TAB + c);
            add(L"STATIC", L"&Effect", SS_CENTERIMAGE | WS_GROUP, ID_LABEL);  // also names the list for screen readers
            add(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, ID_CHOICE);
            add(L"BUTTON", L"&Try it", WS_TABSTOP, ID_TRY);
            add(L"STATIC", L"Drag to try", SS_CENTERIMAGE, ID_HINT);
            add(L"STATIC", L"", SS_NOPREFIX, ID_NOTE);
            for (int i = 0; i < kMaxParams; ++i) {
                add(L"STATIC", L"", SS_NOPREFIX | SS_CENTERIMAGE, ID_NAME + i);
                HWND s = add(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_BOTH, ID_SLIDER + i);
                SendMessageW(s, TBM_SETRANGE, FALSE, MAKELPARAM(0, kSteps));
                SendMessageW(s, TBM_SETPAGESIZE, 0, 10);
                SetWindowSubclass(s, sliderProc, 0, 0);
                add(L"STATIC", L"", SS_OWNERDRAW, ID_VALUE + i);
            }
            SetWindowSubclass(add(L"BUTTON", L"", WS_TABSTOP | BS_OWNERDRAW, ID_SWATCH), swatchProc, 0, 0);
            add(L"BUTTON", L"&Reset this effect", WS_TABSTOP, ID_RESET);
            add(L"STATIC", L"Hot corners", SS_CENTERIMAGE, ID_CORNERS);
            for (int i = 0; i < 4; ++i) {
                add(L"STATIC", kCornerNames[i], SS_CENTERIMAGE, ID_CORNER_NAME + i);
                HWND box = add(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, ID_CORNER + i);
                for (auto& c : g_cornerChoices) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)c.name);
                SendMessageW(box, CB_SETCURSEL, g_corner[i], 0);
            }
            add(L"BUTTON", L"&Start Wompiz when I sign in", WS_TABSTOP | BS_AUTOCHECKBOX, ID_STARTUP);
            CheckDlgButton(h, ID_STARTUP, startsWithWindows() ? BST_CHECKED : BST_UNCHECKED);
            add(L"BUTTON", L"Reset &all effects", WS_TABSTOP, ID_RESET_ALL);
            layout(h);
            applyTheme(h);
            showCategory(h, g_tuned);
            return 0;
        }
        case WM_HSCROLL: {
            int i = GetDlgCtrlID((HWND)l) - ID_SLIDER, e = g_chosen[g_tuned];
            auto& params = chosen(g_tuned).params;
            if (i < 0 || i >= (int)params.size()) return 0;
            int pos = (int)SendMessageW((HWND)l, TBM_GETPOS, 0, 0);
            if (pos != toSlider(params[i], g_value[g_tuned][e][i])) {
                g_value[g_tuned][e][i] = fromSlider(params[i], pos);
                // On white, black or grey the slider would seem to do nothing, so there it brings the colour back.
                if (Hsv now = toHsv(fromCode(colourOf(g_tuned, e, i))); params[i].unit == AS_HUE && (now.s < 0.05 || now.v < 0.05))
                    g_tint[g_tuned][e][0] = g_tint[g_tuned][e][1] = 1;
                showValue(h, i);
                enableReset(h);
            }
            if (LOWORD(w) == TB_ENDTRACK) saveEffect(g_tuned, e);
            return 0;
        }
        case WM_NOTIFY: {
            auto* n = (NMHDR*)l;
            if (n->idFrom >= ID_TAB && n->idFrom < ID_TAB + (int)CATEGORIES && n->code == NM_CUSTOMDRAW) return drawTab((NMCUSTOMDRAW*)l);
            if (n->idFrom == ID_STARTUP && n->code == NM_CUSTOMDRAW) return drawCheckbox((NMCUSTOMDRAW*)l);
            break;
        }
        case WM_DRAWITEM:
            if (w == ID_SWATCH) drawSwatch((DRAWITEMSTRUCT*)l);
            else drawValue((DRAWITEMSTRUCT*)l);
            return TRUE;
        case WM_ACTIVATE:  // it can also be changed in Task Manager or Windows Settings
            if (LOWORD(w) != WA_INACTIVE) CheckDlgButton(h, ID_STARTUP, startsWithWindows() ? BST_CHECKED : BST_UNCHECKED);
            break;
        case WM_COMMAND:
            if (LOWORD(w) == ID_TRY && g_tuned == SWITCHING) {
                g_trySwitching = true;
                EnableWindow(GetDlgItem(h, ID_TRY), FALSE);
                SetTimer(h, TIMER_BACK, (UINT)tuning(SWITCHING, g_chosen[SWITCHING]).ms * 4 + 1500, nullptr);
            } else if (LOWORD(w) == ID_TRY) {
                // Do it to this very window, after giving the engine a moment to get ready, then bring it back.
                g_trying = g_tuned;
                g_reopening = g_trying == OPENING ? h : nullptr;
                g_preview = h;
                enableTry(h);
                SetTimer(h, TIMER_TRY, 120, nullptr);
            } else if (int c = LOWORD(w) - ID_TAB; c >= 0 && c < CATEGORIES) {
                if (c != g_tuned) showCategory(h, c);
            } else if (int i = LOWORD(w) - ID_CORNER; i >= 0 && i < 4) {
                if (HIWORD(w) != CBN_SELCHANGE) return 0;
                g_corner[i] = std::max(0, (int)SendMessageW((HWND)l, CB_GETCURSEL, 0, 0));
                saveCorners();
            } else if (LOWORD(w) == ID_SWATCH) {
                openPicker(h);
            } else if (LOWORD(w) == ID_STARTUP) {
                bool want = IsDlgButtonChecked(h, ID_STARTUP) == BST_CHECKED;
                if (!setStartsWithWindows(want)) {
                    CheckDlgButton(h, ID_STARTUP, want ? BST_UNCHECKED : BST_CHECKED);
                    MessageBoxW(h, L"Windows did not allow the startup setting to be changed.", L"Wompiz", MB_OK | MB_ICONWARNING);
                }
            } else if (LOWORD(w) == ID_CHOICE) {
                if (HIWORD(w) != CBN_SELCHANGE) return 0;
                int e = (int)SendMessageW((HWND)l, CB_GETCURSEL, 0, 0);
                if (e < 0) return 0;
                g_chosen[g_tuned] = e;
                saveChoices();
                showCategory(h, g_tuned);
            } else if (LOWORD(w) == ID_RESET) {
                resetEffect(g_tuned, g_chosen[g_tuned]);
                showCategory(h, g_tuned);
                SetFocus(GetDlgItem(h, ID_SLIDER));
            } else if (LOWORD(w) == ID_RESET_ALL) {
                if (MessageBoxW(h, L"Put every effect and all of its settings back to the defaults?", L"Wompiz", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return 0;
                for (int c = 0; c < CATEGORIES; ++c) {
                    g_chosen[c] = g_effects[c].fallback;
                    for (size_t e = 0; e < g_effects[c].effects.size(); ++e) resetEffect(c, (int)e);
                }
                saveChoices();
                showCategory(h, g_tuned);
            } else if (LOWORD(w) == IDCANCEL) {
                DestroyWindow(h);
            }
            return 0;
        case WM_TIMER:
            KillTimer(h, w);
            if (w == TIMER_TRY) {
                double ms = tuning(g_trying, g_chosen[g_trying]).ms;
                if (chosen(g_trying).mode == MODE_RANDOM)
                    for (size_t e = 1; e + 1 < g_effects[g_trying].effects.size(); ++e) ms = std::max(ms, tuning(g_trying, (int)e).ms);
                ShowWindow(h, g_trying == MINIMIZING ? SW_MINIMIZE : SW_HIDE);
                g_preview = nullptr;
                SetTimer(h, TIMER_BACK, g_trying == OPENING ? 400 : (UINT)ms + 350, nullptr);
            } else if (w == TIMER_BACK) {
                endPreview(h);
                if (IsIconic(h) || !IsWindowVisible(h)) {
                    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
                    SetForegroundWindow(h);
                }
                SetFocus(GetDlgItem(h, g_tuned < DRAGGING || g_tuned == SWITCHING ? ID_TRY : ID_CHOICE));
            }
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX: {
            int id = GetDlgCtrlID((HWND)l);
            SetTextColor((HDC)w, id == ID_NOTE || id == ID_HINT || (id >= ID_CORNER_NAME && id < ID_CORNER_NAME + 4) || !IsWindowEnabled((HWND)l) ? g_colors.dim : g_colors.text);
            SetBkColor((HDC)w, g_colors.back);
            return (LRESULT)g_back;
        }
        case WM_ERASEBKGND: {
            RECT r;
            GetClientRect(h, &r);
            FillRect((HDC)w, &r, g_back);
            HBRUSH line = CreateSolidBrush(g_colors.line);
            for (int y : {kLine, kLine2}) {
                RECT s = {px(h, 20), px(h, y), r.right - px(h, 20), px(h, y) + 1};
                FillRect((HDC)w, &s, line);
            }
            DeleteObject(line);
            return 1;
        }
        case WM_SETTINGCHANGE:
            if (l && !lstrcmpiW((const wchar_t*)l, L"ImmersiveColorSet")) applyTheme(h);
            return 0;
        case WM_DPICHANGED: {
            if (g_picker) DestroyWindow(g_picker);
            auto* r = (RECT*)l;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout(h);
            return 0;
        }
        case WM_DESTROY:
            endPreview(h);
            g_settings = nullptr;
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void openSettings() {
    if (g_settings) {
        endPreview(g_settings);
        ShowWindow(g_settings, IsIconic(g_settings) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(g_settings);
        return;
    }
    // Centre it on the monitor with the pointer, at that monitor's scale.
    POINT p;
    GetCursorPos(&p);
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    HWND h = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT, kSettingsClass, L"Wompiz Settings", style, mi.rcWork.left, mi.rcWork.top,
                             100, 100, nullptr, nullptr, g_inst, nullptr);
    if (!h) return;
    RECT r = {0, 0, px(h, kWidth), px(h, kHeight)};
    AdjustWindowRectExForDpi(&r, style, FALSE, WS_EX_APPWINDOW, GetDpiForWindow(h));
    int w = r.right - r.left, t = r.bottom - r.top;
    SetWindowPos(h, nullptr, (mi.rcWork.left + mi.rcWork.right - w) / 2, (mi.rcWork.top + mi.rcWork.bottom - t) / 2, w, t, SWP_NOZORDER);
    ShowWindow(h, SW_SHOWNORMAL);
    SetForegroundWindow(h);
    SetFocus(GetDlgItem(h, ID_TAB + g_tuned));
}

// ---------------------------------------------------------------- tray icon

void trayIcon(DWORD op) {
    NOTIFYICONDATAW n = {sizeof n};
    n.hWnd = g_msg;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    n.uCallbackMessage = WM_TRAY;
    LoadIconMetric(g_inst, MAKEINTRESOURCEW(1), LIM_SMALL, &n.hIcon);
    lstrcpynW(n.szTip, L"Wompiz", 128);
    Shell_NotifyIconW(op, &n);
    if (n.hIcon) DestroyIcon(n.hIcon);
}

void trayMenu() {
    POINT p;
    GetCursorPos(&p);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_MENU_SETTINGS, L"&Settings");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_MENU_QUIT, L"&Quit Wompiz");
    SetMenuDefaultItem(menu, ID_MENU_SETTINGS, FALSE);
    SetForegroundWindow(g_msg);  // otherwise the menu would not close when clicking elsewhere
    int c = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, g_msg, nullptr);
    PostMessageW(g_msg, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (c == ID_MENU_SETTINGS) openSettings();
    if (c == ID_MENU_QUIT) g_running = false;
}

LRESULT CALLBACK msgProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    static UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (m == taskbarCreated) trayIcon(NIM_ADD);
    switch (m) {
        case WM_TRAY:
            if (LOWORD(l) == WM_LBUTTONDBLCLK) openSettings();
            if (LOWORD(l) == WM_RBUTTONUP) trayMenu();
            return 0;
        case WM_OPENSETTINGS:
            openSettings();
            return 0;
        case WM_DISPLAYCHANGE:
            g_displayChanged = true;
            return 0;
        case WM_DPICHANGED:
            trayIcon(NIM_MODIFY);
            return 0;
        case WM_ENDSESSION:
            if (w) repairAll();
            return 0;
        case WM_CLOSE:
            g_running = false;
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void run(std::promise<bool>& ready) {
    Gdiplus::GdiplusStartupInput in;
    ULONG_PTR gdi = 0;
    Gdiplus::GdiplusStartup(&gdi, &in, nullptr);
    INITCOMMONCONTROLSEX cc = {sizeof cc, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&cc);
    BufferedPaintInit();
    WNDCLASSW wc = {};
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = msgProc;
    wc.lpszClassName = kMsgClass;
    RegisterClassW(&wc);
    wc.lpfnWndProc = settingsProc;
    wc.lpszClassName = kSettingsClass;
    RegisterClassW(&wc);
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = pickerProc;
    wc.lpszClassName = kPickerClass;
    RegisterClassW(&wc);
    g_msg = CreateWindowExW(0, kMsgClass, L"Wompiz", 0, 0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);
    if (g_msg) trayIcon(NIM_ADD);
    ready.set_value(g_msg != nullptr);
    MSG m;
    while (g_msg && GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (g_settings && IsDialogMessageW(g_settings, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_settings) DestroyWindow(g_settings);
    if (g_msg) {
        trayIcon(NIM_DELETE);
        DestroyWindow(g_msg);
    }
    BufferedPaintUnInit();
    Gdiplus::GdiplusShutdown(gdi);
}

}  // namespace

// ---------------------------------------------------------------- start with Windows

// The per-user startup list. Task Manager keeps its own on/off mark for each entry in a second key.
static const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t kApprovedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

static std::wstring startupCommand() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return L'"' + std::wstring(p) + L'"';
}

static bool startupEntry(const wchar_t* name, const std::wstring& command) {
    wchar_t v[MAX_PATH + 8];
    DWORD n = sizeof v;
    return !RegGetValueW(HKEY_CURRENT_USER, kRunKey, name, RRF_RT_REG_SZ, nullptr, v, &n) && !lstrcmpiW(v, command.c_str());
}

static bool startupAllowed(const wchar_t* name) {
    BYTE mark[12] = {};
    DWORD n = sizeof mark;
    bool marked = !RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, name, RRF_RT_REG_BINARY, nullptr, mark, &n);
    return !(marked && (mark[0] & 1));  // odd = turned off in Task Manager
}

bool startsWithWindows() { return startupEntry(L"Wompiz", startupCommand()) && startupAllowed(L"Wompiz"); }

void takeOverStartup() {
    std::wstring old = startupCommand();
    old = old.substr(0, old.find_last_of(L'\\') + 1) + L"genie.exe\"";
    if (!startupEntry(L"Genie", old)) return;  // there is none, or it is for something else
    if (startupAllowed(L"Genie") && !setStartsWithWindows(true)) return;
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Genie");
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kApprovedKey, L"Genie");
}

bool setStartsWithWindows(bool on) {
    std::wstring cmd = startupCommand();
    LSTATUS r = on ? RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Wompiz", REG_SZ, cmd.c_str(), DWORD((cmd.size() + 1) * sizeof(wchar_t)))
                   : RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Wompiz");
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kApprovedKey, L"Wompiz");
    return startsWithWindows() == on && (!r || r == ERROR_FILE_NOT_FOUND);
}

void loadSettings() {
    std::wstring ini = iniPath();
    // Files from before effects had their own settings: one length for all, and numbers for the choices.
    int oldMs = GetPrivateProfileIntW(L"Wompiz", L"DurationMs", 0, ini.c_str());
    for (int c = 0; c < CATEGORIES; ++c) {
        auto& effects = g_effects[c].effects;
        static const wchar_t* oldKeys[CATEGORIES] = {L"MinimizeEffect", L"CloseEffect", nullptr, L"Wobble", nullptr};
        int old = oldKeys[c] ? (int)GetPrivateProfileIntW(L"Wompiz", oldKeys[c], -1, ini.c_str()) : -1;
        if (c == CLOSING && old == 4) old = (int)effects.size() - 1;  // Random
        g_chosen[c] = old >= 0 && old < (int)effects.size() ? old : g_effects[c].fallback;
        wchar_t name[64], t[64];
        GetPrivateProfileStringW(L"Wompiz", g_effects[c].key, L"", name, 64, ini.c_str());
        for (size_t e = 0; e < effects.size(); ++e) {
            if (!lstrcmpiW(name, effects[e].key)) g_chosen[c] = (int)e;
            for (size_t i = 0; i < effects[e].params.size(); ++i) {
                const Param& p = effects[e].params[i];
                float v = p.unit == AS_SECONDS && oldMs ? p.def * oldMs / kDefaultMs : p.def;
                GetPrivateProfileStringW(section(c, (int)e).c_str(), p.key, L"", t, 64, ini.c_str());
                swscanf(t, L"%f", &v);
                g_value[c][e][i] = std::isfinite(v) ? std::clamp(v, p.lo, p.hi) : p.def;
            }
            for (int n : {0, 1}) {
                float v = 100;
                GetPrivateProfileStringW(section(c, (int)e).c_str(), kTintKeys[n], L"", t, 64, ini.c_str());
                swscanf(t, L"%f", &v);
                g_tint[c][e][n] = std::isfinite(v) ? std::clamp(v / 100, 0.f, 4.f) : 1;
            }
        }
        if (old >= 0) {
            for (size_t e = 0; e < effects.size(); ++e) saveEffect(c, (int)e);
            WritePrivateProfileStringW(L"Wompiz", oldKeys[c], nullptr, ini.c_str());
        }
    }
    for (int i = 0; i < 4; ++i) {
        wchar_t name[64];
        GetPrivateProfileStringW(L"Corners", kCornerKeys[i], L"", name, 64, ini.c_str());
        g_corner[i] = CORNER_NOTHING;
        for (int c = 0; c < CORNER_CHOICES; ++c)
            if (!lstrcmpiW(name, g_cornerChoices[c].key)) g_corner[i] = c;
    }
    if (oldMs) {
        saveChoices();
        WritePrivateProfileStringW(L"Wompiz", L"DurationMs", nullptr, ini.c_str());
    }
}

bool startUi(HINSTANCE inst) {
    g_inst = inst;
    std::promise<bool> ready;
    auto ok = ready.get_future();
    g_thread = std::thread([&ready] { run(ready); });
    return ok.get();
}

void stopUi() {
    if (!g_thread.joinable()) return;
    PostThreadMessageW(GetThreadId((HANDLE)g_thread.native_handle()), WM_QUIT, 0, 0);
    g_thread.join();
}
