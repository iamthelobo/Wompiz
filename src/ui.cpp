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
// Controls that come in sets have one number each per category, or per slider.
enum { ID_STARTUP = 100, ID_RESET_ALL, ID_LABEL, ID_CHOICE, ID_TRY, ID_HINT, ID_NOTE, ID_RESET, ID_MENU_SETTINGS, ID_MENU_QUIT,
       ID_TAB = 120, ID_NAME = 150, ID_SLIDER = 160, ID_VALUE = 170 };
enum { TIMER_TRY = 1, TIMER_BACK };

HINSTANCE g_inst;
std::thread g_thread;
HWND g_msg, g_settings;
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

// Next to genie.exe or, where that is not allowed (as in Program Files), in the user's own folder.
const std::wstring& iniPath() {
    static const std::wstring path = [] {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(nullptr, p, MAX_PATH);
        std::wstring s = p, own;
        s = s.substr(0, s.find_last_of(L'\\') + 1) + L"genie.ini";
        if (canWrite(s) || !GetEnvironmentVariableW(L"APPDATA", p, MAX_PATH)) return s;
        own = std::wstring(p) + L"\\Genie";
        CreateDirectoryW(own.c_str(), nullptr);
        own += L"\\genie.ini";
        CopyFileW(s.c_str(), own.c_str(), TRUE);  // start from the settings that came with it, if any
        return own;
    }();
    return path;
}

std::wstring section(int c, int e) { return std::wstring(g_effects[c].key) + L"." + g_effects[c].effects[e].key; }

void saveChoices() {
    for (int c = 0; c < CATEGORIES; ++c)
        WritePrivateProfileStringW(L"Genie", g_effects[c].key, chosen(c).key, iniPath().c_str());
}

// Only what differs from the default is written.
void saveEffect(int c, int e) {
    auto& params = g_effects[c].effects[e].params;
    for (size_t i = 0; i < params.size(); ++i) {
        float v = g_value[c][e][i];
        wchar_t t[32];
        swprintf(t, 32, L"%g", v);
        WritePrivateProfileStringW(section(c, e).c_str(), params[i].key, v == params[i].def ? nullptr : t, iniPath().c_str());
    }
}

void resetEffect(int c, int e) {
    auto& params = g_effects[c].effects[e].params;
    for (size_t i = 0; i < params.size(); ++i) g_value[c][e][i] = params[i].def;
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
    static const wchar_t* format[] = {L"%.2f s", L"%.0f%%", L"%.0f px", L"%.0f", L"%.1f", L"%.1f", L"%.0f\u00b0", L"%.0f\u00b0"};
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
    HWND box = GetDlgItem(h, ID_CHOICE);
    SetWindowTheme(box, dark ? L"DarkMode_CFD" : L"CFD", nullptr);
    COMBOBOXINFO ci = {sizeof ci};
    if (GetComboBoxInfo(box, &ci)) SetWindowTheme(ci.hwndList, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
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

const int kWidth = 692, kHeight = 446, kLine = 390;  // client area, in 96 dpi units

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
    for (int c = 0; c < CATEGORIES; ++c) place(ID_TAB + c, 20 + 132 * c, 18, 124, 54);
    place(ID_LABEL, 20, 92, 130, 28);
    place(ID_CHOICE, 158, 92, 398, 560);
    place(ID_TRY, 568, 91, 104, 30);
    place(ID_HINT, 568, 92, 104, 28);
    place(ID_NOTE, 20, 142, 652, 80);
    for (int i = 0; i < kMaxParams; ++i) {
        int y = 136 + 40 * i;
        place(ID_NAME + i, 20, y, 134, 36);
        place(ID_SLIDER + i, 158, y, 442, 36);
        place(ID_VALUE + i, 606, y, 66, 36);
    }
    place(ID_RESET, 544, 344, 128, 30);
    place(ID_STARTUP, 20, 404, 320, 28);
    place(ID_RESET_ALL, 544, 403, 128, 30);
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

// The colour an effect gets from its hue setting: the same turn around the colour wheel as hue() in shaders.h.
Gdiplus::Color hueColor(const Param& p, float degrees) {
    const double c[] = {(p.base >> 16 & 255) / 255., (p.base >> 8 & 255) / 255., (p.base & 255) / 255.};
    double a = degrees * 3.14159265358979 / 180, grey = (c[0] + c[1] + c[2]) / 3 * (1 - std::cos(a));
    BYTE out[3];
    for (int i = 0; i < 3; ++i) {
        double v = c[i] * std::cos(a) + (c[(i + 2) % 3] - c[(i + 1) % 3]) * std::sin(a) / std::sqrt(3.) + grey;
        out[i] = (BYTE)std::lround(std::clamp(v, 0., 1.) * 255);
    }
    return Gdiplus::Color(out[0], out[1], out[2]);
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

// What a slider is set to: a number, or for a colour, the colour itself.
void drawValue(const DRAWITEMSTRUCT* d) {
    size_t i = d->CtlID - ID_VALUE;
    auto& params = chosen(g_tuned).params;
    HDC dc;
    HPAINTBUFFER b = BeginBufferedPaint(d->hDC, &d->rcItem, BPBF_COMPATIBLEBITMAP, nullptr, &dc);
    if (!b) return;
    RECT r = d->rcItem;
    FillRect(dc, &r, g_back);
    if (i < params.size() && params[i].unit == AS_HUE) {
        using namespace Gdiplus;
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        float w = (float)px(d->hwndItem, 44), t = (float)px(d->hwndItem, 22);
        GraphicsPath box;
        roundedBox(box, r.right - w - 1, (r.bottom - t) / 2, w, t, (float)px(d->hwndItem, 8));
        SolidBrush fill(hueColor(params[i], g_value[g_tuned][g_chosen[g_tuned]][i]));
        Pen edge(solid(g_colors.track), 1.f);
        g.FillPath(&fill, &box);
        g.DrawPath(&edge, &box);
    } else {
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
    int side = px(b, 14), middle = r.bottom / 2;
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
    EnableWindow(GetDlgItem(h, ID_TRY), !g_preview && g_tuned != DRAGGING && enabled(g_tuned));
}

void showValue(HWND h, int i) {
    const Param& p = chosen(g_tuned).params[i];
    SetDlgItemTextW(h, ID_VALUE + i, valueText(p, g_value[g_tuned][g_chosen[g_tuned]][i]).c_str());
    InvalidateRect(GetDlgItem(h, ID_VALUE + i), nullptr, FALSE);
}

void enableReset(HWND h) {
    auto& params = chosen(g_tuned).params;
    bool changed = false;
    for (size_t i = 0; i < params.size(); ++i) changed |= g_value[g_tuned][g_chosen[g_tuned]][i] != params[i].def;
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
    show(ID_TRY, c != DRAGGING);
    show(ID_HINT, c == DRAGGING && enabled(c));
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
        }
        for (int id : {ID_NAME, ID_SLIDER, ID_VALUE}) show(id + i, used);
    }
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
            add(L"BUTTON", L"&Reset this effect", WS_TABSTOP, ID_RESET);
            add(L"BUTTON", L"&Start Genie when I sign in", WS_TABSTOP | BS_AUTOCHECKBOX, ID_STARTUP);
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
            drawValue((DRAWITEMSTRUCT*)l);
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
            } else if (LOWORD(w) == ID_STARTUP) {
                bool want = IsDlgButtonChecked(h, ID_STARTUP) == BST_CHECKED;
                if (!setStartsWithWindows(want)) {
                    CheckDlgButton(h, ID_STARTUP, want ? BST_UNCHECKED : BST_CHECKED);
                    MessageBoxW(h, L"Windows did not allow the startup setting to be changed.", L"Genie", MB_OK | MB_ICONWARNING);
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
                if (MessageBoxW(h, L"Put every effect and all of its settings back to the defaults?", L"Genie", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return 0;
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
                SetFocus(GetDlgItem(h, g_tuned == DRAGGING ? ID_CHOICE : ID_TRY));
            }
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX: {
            int id = GetDlgCtrlID((HWND)l);
            SetTextColor((HDC)w, id == ID_NOTE || id == ID_HINT || !IsWindowEnabled((HWND)l) ? g_colors.dim : g_colors.text);
            SetBkColor((HDC)w, g_colors.back);
            return (LRESULT)g_back;
        }
        case WM_ERASEBKGND: {
            RECT r;
            GetClientRect(h, &r);
            FillRect((HDC)w, &r, g_back);
            HBRUSH line = CreateSolidBrush(g_colors.line);
            RECT s = {px(h, 20), px(h, kLine), r.right - px(h, 20), px(h, kLine) + 1};
            FillRect((HDC)w, &s, line);
            DeleteObject(line);
            return 1;
        }
        case WM_SETTINGCHANGE:
            if (l && !lstrcmpiW((const wchar_t*)l, L"ImmersiveColorSet")) applyTheme(h);
            return 0;
        case WM_DPICHANGED: {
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
    HWND h = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT, kSettingsClass, L"Genie Settings", style, mi.rcWork.left, mi.rcWork.top,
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
    lstrcpynW(n.szTip, L"Genie", 128);
    Shell_NotifyIconW(op, &n);
    if (n.hIcon) DestroyIcon(n.hIcon);
}

void trayMenu() {
    POINT p;
    GetCursorPos(&p);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_MENU_SETTINGS, L"&Settings");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_MENU_QUIT, L"&Quit Genie");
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
    g_msg = CreateWindowExW(0, kMsgClass, L"Genie", 0, 0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);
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

bool startsWithWindows() {
    wchar_t v[MAX_PATH + 8];
    DWORD n = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"Genie", RRF_RT_REG_SZ, nullptr, v, &n) || lstrcmpiW(v, startupCommand().c_str())) return false;
    BYTE mark[12] = {};
    n = sizeof mark;
    bool marked = !RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, L"Genie", RRF_RT_REG_BINARY, nullptr, mark, &n);
    return !(marked && (mark[0] & 1));  // odd = turned off in Task Manager
}

bool setStartsWithWindows(bool on) {
    std::wstring cmd = startupCommand();
    LSTATUS r = on ? RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Genie", REG_SZ, cmd.c_str(), DWORD((cmd.size() + 1) * sizeof(wchar_t)))
                   : RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Genie");
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kApprovedKey, L"Genie");
    return startsWithWindows() == on && (!r || r == ERROR_FILE_NOT_FOUND);
}

void loadSettings() {
    std::wstring ini = iniPath();
    // Files from before effects had their own settings: one length for all, and numbers for the choices.
    int oldMs = GetPrivateProfileIntW(L"Genie", L"DurationMs", 0, ini.c_str());
    for (int c = 0; c < CATEGORIES; ++c) {
        auto& effects = g_effects[c].effects;
        static const wchar_t* oldKeys[] = {L"MinimizeEffect", L"CloseEffect", nullptr, L"Wobble", nullptr};
        int old = oldKeys[c] ? (int)GetPrivateProfileIntW(L"Genie", oldKeys[c], -1, ini.c_str()) : -1;
        if (c == CLOSING && old == 4) old = (int)effects.size() - 1;  // Random
        g_chosen[c] = old >= 0 && old < (int)effects.size() ? old : g_effects[c].fallback;
        wchar_t name[64], t[64];
        GetPrivateProfileStringW(L"Genie", g_effects[c].key, L"", name, 64, ini.c_str());
        for (size_t e = 0; e < effects.size(); ++e) {
            if (!lstrcmpiW(name, effects[e].key)) g_chosen[c] = (int)e;
            for (size_t i = 0; i < effects[e].params.size(); ++i) {
                const Param& p = effects[e].params[i];
                float v = p.unit == AS_SECONDS && oldMs ? p.def * oldMs / kDefaultMs : p.def;
                GetPrivateProfileStringW(section(c, (int)e).c_str(), p.key, L"", t, 64, ini.c_str());
                swscanf(t, L"%f", &v);
                g_value[c][e][i] = std::isfinite(v) ? std::clamp(v, p.lo, p.hi) : p.def;
            }
        }
        if (old >= 0) {
            for (size_t e = 0; e < effects.size(); ++e) saveEffect(c, (int)e);
            WritePrivateProfileStringW(L"Genie", oldKeys[c], nullptr, ini.c_str());
        }
    }
    if (oldMs) {
        saveChoices();
        WritePrivateProfileStringW(L"Genie", L"DurationMs", nullptr, ini.c_str());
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
