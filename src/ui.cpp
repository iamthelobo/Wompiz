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
enum { ID_STARTUP = 100, ID_RESET_ALL, ID_HEADING, ID_NOTE, ID_RESET, ID_MENU_SETTINGS, ID_MENU_QUIT,
       ID_LABEL = 110, ID_CHOICE = 120, ID_TRY = 130, ID_TUNE = 140, ID_NAME = 150, ID_SLIDER = 160, ID_VALUE = 170 };
enum { TIMER_TRY = 1, TIMER_BACK };

HINSTANCE g_inst;
std::thread g_thread;
HWND g_msg, g_settings;
int g_trying;       // category being shown by its "Try it" button
int g_tuned = MINIMIZING;  // category whose effect the sliders belong to
HFONT g_font, g_fontBold;
HBRUSH g_back;

struct Palette { COLORREF back, text, dim, track, thumb, accent; bool dark; } g_colors;

// ---------------------------------------------------------------- saved settings

std::wstring iniPath() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p;
    return s.substr(0, s.find_last_of(L'\\') + 1) + L"genie.ini";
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
    static const wchar_t* format[] = {L"%.2f s", L"%.0f%%", L"%.0f px", L"%.0f", L"%.1f", L"%.1f", L"%.0f\u00b0"};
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
    if (dark) g_colors = {RGB(32, 32, 32), RGB(255, 255, 255), RGB(170, 170, 170), RGB(110, 110, 110), RGB(69, 69, 69), RGB(139, 124, 255), true};
    else g_colors = {RGB(243, 243, 243), RGB(26, 26, 26), RGB(96, 96, 96), RGB(150, 150, 150), RGB(255, 255, 255), RGB(98, 76, 230), false};
    if (g_back) DeleteObject(g_back);
    g_back = CreateSolidBrush(g_colors.back);
}

void applyTheme(HWND h) {
    pickColors();
    BOOL dark = g_colors.dark;
    DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    auto button = [&](int id) { SetWindowTheme(GetDlgItem(h, id), dark ? L"DarkMode_Explorer" : L"Explorer", nullptr); };
    button(ID_RESET);
    button(ID_RESET_ALL);
    for (int c = 0; c < CATEGORIES; ++c) {
        if (c != DRAGGING) button(ID_TRY + c);
        button(ID_TUNE + c);
        HWND box = GetDlgItem(h, ID_CHOICE + c);
        SetWindowTheme(box, dark ? L"DarkMode_CFD" : L"CFD", nullptr);
        COMBOBOXINFO ci = {sizeof ci};
        if (GetComboBoxInfo(box, &ci)) SetWindowTheme(ci.hwndList, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
    for (int i = 0; i < kMaxParams; ++i) SendMessageW(GetDlgItem(h, ID_SLIDER + i), WM_THEMECHANGED, 0, 0);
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

const int kWidth = 470, kHeight = 436, kLine1 = 138, kLine2 = 380;  // client area, in 96 dpi units

void layout(HWND h) {
    if (g_font) DeleteObject(g_font);
    if (g_fontBold) DeleteObject(g_fontBold);
    g_font = makeFont(h, 14, FW_NORMAL);
    g_fontBold = makeFont(h, 16, FW_SEMIBOLD);
    auto place = [&](int id, int x, int y, int w, int height) {
        HWND c = GetDlgItem(h, id);
        MoveWindow(c, px(h, x), px(h, y), px(h, w), px(h, height), FALSE);
        SendMessageW(c, WM_SETFONT, (WPARAM)(id == ID_HEADING ? g_fontBold : g_font), FALSE);
    };
    for (int c = 0; c < CATEGORIES; ++c) {
        int y = 20 + 38 * c;
        place(ID_LABEL + c, 24, y + 4, 92, 22);
        place(ID_CHOICE + c, 118, y, 160, 560);
        place(ID_TRY + c, 290, c == DRAGGING ? y + 4 : y - 1, 74, 28);
        place(ID_TUNE + c, 372, y - 1, 74, 28);
    }
    place(ID_HEADING, 24, 153, 300, 24);
    place(ID_RESET, 336, 150, 110, 28);
    place(ID_NOTE, 24, 192, 420, 80);
    for (int i = 0; i < kMaxParams; ++i) {
        int y = 188 + 37 * i;
        place(ID_NAME + i, 24, y + 6, 142, 22);
        place(ID_SLIDER + i, 164, y + 2, 214, 32);
        place(ID_VALUE + i, 382, y + 6, 64, 22);
        SendDlgItemMessageW(h, ID_SLIDER + i, TBM_SETTHUMBLENGTH, px(h, 22), 0);
    }
    place(ID_STARTUP, 24, 394, 260, 26);
    place(ID_RESET_ALL, 336, 393, 110, 28);
    setIcons(h);
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

// A rounded track, filled up to a round thumb.
LRESULT drawSlider(NMCUSTOMDRAW* d) {
    using namespace Gdiplus;
    auto color = [](COLORREF c, BYTE a = 255) { return Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); };
    HWND s = d->hdr.hwndFrom;
    if (d->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
    if (d->dwDrawStage != CDDS_ITEMPREPAINT) return CDRF_DODEFAULT;
    RECT thumb, track;
    SendMessageW(s, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
    SendMessageW(s, TBM_GETCHANNELRECT, 0, (LPARAM)&track);
    float cx = (thumb.left + thumb.right) / 2.f, cy = (thumb.top + thumb.bottom) / 2.f;
    Graphics g(d->hdc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    if (d->dwItemSpec == TBCD_CHANNEL) {
        auto line = [&](float a, float b, Color c) {
            Pen p(c, (float)px(s, 4));
            p.SetStartCap(LineCapRound);
            p.SetEndCap(LineCapRound);
            g.DrawLine(&p, a, cy, b, cy);
        };
        line((float)track.left, (float)track.right, color(g_colors.track));
        line((float)track.left, cx, color(g_colors.accent));
    } else if (d->dwItemSpec == TBCD_THUMB) {
        bool active = GetCapture() == s;
        float r = px(s, 10) - 0.5f, in = (float)px(s, active ? 5 : 6);
        SolidBrush ring(color(g_colors.thumb)), dot(color(g_colors.accent));
        g.FillEllipse(&ring, cx - r, cy - r, 2 * r, 2 * r);
        // The outline also shows keyboard focus.
        bool focus = GetFocus() == s && !(SendMessageW(s, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
        Pen edge(focus ? color(g_colors.text) : color(g_colors.track, 160), focus ? 2.f : 1.f);
        g.DrawEllipse(&edge, cx - r, cy - r, 2 * r, 2 * r);
        g.FillEllipse(&dot, cx - in, cy - in, 2 * in, 2 * in);
    }
    return CDRF_SKIPDEFAULT;
}

// A themed checkbox cannot have light text, so it is drawn here, in the slider's style.
LRESULT drawCheckbox(NMCUSTOMDRAW* d) {
    using namespace Gdiplus;
    if (d->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    auto color = [](COLORREF c) { return Color(GetRValue(c), GetGValue(c), GetBValue(c)); };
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
        box.AddArc(x, y, c, c, 180, 90);
        box.AddArc(x + s - c, y, c, c, 270, 90);
        box.AddArc(x + s - c, y + s - c, c, c, 0, 90);
        box.AddArc(x, y + s - c, c, c, 90, 90);
        box.CloseFigure();
        if (on) {
            SolidBrush fill(color(g_colors.accent));
            g.FillPath(&fill, &box);
            Pen tick(g_colors.dark ? Color(20, 20, 20) : Color(255, 255, 255), s / 10);
            tick.SetStartCap(LineCapRound);
            tick.SetEndCap(LineCapRound);
            tick.SetLineJoin(LineJoinRound);
            PointF p[] = {{x + s * .27f, y + s * .52f}, {x + s * .44f, y + s * .68f}, {x + s * .74f, y + s * .35f}};
            g.DrawLines(&tick, p, 3);
        } else {
            Pen edge(color(hot ? g_colors.text : g_colors.dim), 1.f);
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

void enableTry(HWND h, bool on = true) {
    for (int c : {MINIMIZING, CLOSING}) EnableWindow(GetDlgItem(h, ID_TRY + c), on && enabled(c));
}

void showChoices(HWND h) {
    for (int c = 0; c < CATEGORIES; ++c) SendDlgItemMessageW(h, ID_CHOICE + c, CB_SETCURSEL, g_chosen[c], 0);
    enableTry(h);
}

void showValue(HWND h, int i) {
    SetDlgItemTextW(h, ID_VALUE + i, valueText(chosen(g_tuned).params[i], g_value[g_tuned][g_chosen[g_tuned]][i]).c_str());
}

// Sets the sliders up for the chosen effect of one category.
void showTuning(HWND h, int c) {
    g_tuned = c;
    const Effect& e = chosen(c);
    SetDlgItemTextW(h, ID_HEADING, (std::wstring(g_effects[c].label + 1) + L": " + e.name).c_str());
    SetDlgItemTextW(h, ID_NOTE, e.note);
    ShowWindow(GetDlgItem(h, ID_NOTE), e.params.empty() ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(h, ID_RESET), e.params.empty() ? SW_HIDE : SW_SHOW);
    for (int i = 0; i < kMaxParams; ++i) {
        int show = i < (int)e.params.size() ? SW_SHOW : SW_HIDE;
        if (show) {
            SetDlgItemTextW(h, ID_NAME + i, e.params[i].label);
            SetDlgItemTextW(h, ID_SLIDER + i, e.params[i].label);
            SendDlgItemMessageW(h, ID_SLIDER + i, TBM_SETPOS, TRUE, toSlider(e.params[i], g_value[c][g_chosen[c]][i]));
            showValue(h, i);
        }
        for (int id : {ID_NAME, ID_SLIDER, ID_VALUE}) ShowWindow(GetDlgItem(h, id + i), show);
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
            for (int c = 0; c < CATEGORIES; ++c) {
                add(L"STATIC", g_effects[c].label, 0, ID_LABEL + c);  // also names the list for screen readers
                HWND box = add(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, ID_CHOICE + c);
                for (auto& e : g_effects[c].effects) SendMessageW(box, CB_ADDSTRING, 0, (LPARAM)e.name);
                if (c == DRAGGING) add(L"STATIC", L"Drag to try", 0, ID_TRY + c);
                else add(L"BUTTON", L"Try it", WS_TABSTOP, ID_TRY + c);
                add(L"BUTTON", L"Tune", WS_TABSTOP, ID_TUNE + c);
            }
            add(L"STATIC", L"", SS_NOPREFIX, ID_HEADING);
            add(L"BUTTON", L"&Reset this", WS_TABSTOP, ID_RESET);
            add(L"STATIC", L"", SS_NOPREFIX, ID_NOTE);
            for (int i = 0; i < kMaxParams; ++i) {
                add(L"STATIC", L"", SS_NOPREFIX, ID_NAME + i);
                HWND s = add(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS | TBS_FIXEDLENGTH | TBS_BOTH, ID_SLIDER + i);
                SendMessageW(s, TBM_SETRANGE, FALSE, MAKELPARAM(0, kSteps));
                SendMessageW(s, TBM_SETPAGESIZE, 0, 10);
                add(L"STATIC", L"", SS_RIGHT | SS_NOPREFIX, ID_VALUE + i);
            }
            add(L"BUTTON", L"&Start Genie when I sign in", WS_TABSTOP | BS_AUTOCHECKBOX, ID_STARTUP);
            CheckDlgButton(h, ID_STARTUP, startsWithWindows() ? BST_CHECKED : BST_UNCHECKED);
            add(L"BUTTON", L"Reset &all", WS_TABSTOP, ID_RESET_ALL);
            layout(h);
            applyTheme(h);
            showChoices(h);
            showTuning(h, g_tuned);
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
            }
            if (LOWORD(w) == TB_ENDTRACK) saveEffect(g_tuned, e);
            return 0;
        }
        case WM_NOTIFY: {
            auto* n = (NMHDR*)l;
            if (n->idFrom >= ID_SLIDER && n->idFrom < ID_SLIDER + kMaxParams && n->code == NM_CUSTOMDRAW) return drawSlider((NMCUSTOMDRAW*)l);
            if (n->idFrom == ID_STARTUP && n->code == NM_CUSTOMDRAW) return drawCheckbox((NMCUSTOMDRAW*)l);
            break;
        }
        case WM_ACTIVATE:  // it can also be changed in Task Manager or Windows Settings
            if (LOWORD(w) != WA_INACTIVE) CheckDlgButton(h, ID_STARTUP, startsWithWindows() ? BST_CHECKED : BST_UNCHECKED);
            break;
        case WM_COMMAND:
            if (int c = LOWORD(w) - ID_TRY; c == MINIMIZING || c == CLOSING) {
                // Do it to this very window, after giving the engine a moment to get ready, then bring it back.
                enableTry(h, false);
                g_trying = c;
                g_preview = h;
                SetTimer(h, TIMER_TRY, 120, nullptr);
            } else if (int c = LOWORD(w) - ID_TUNE; c >= 0 && c < CATEGORIES) {
                showTuning(h, c);
            } else if (LOWORD(w) == ID_STARTUP) {
                bool want = IsDlgButtonChecked(h, ID_STARTUP) == BST_CHECKED;
                if (!setStartsWithWindows(want)) {
                    CheckDlgButton(h, ID_STARTUP, want ? BST_UNCHECKED : BST_CHECKED);
                    MessageBoxW(h, L"Windows did not allow the startup setting to be changed.", L"Genie", MB_OK | MB_ICONWARNING);
                }
            } else if (HIWORD(w) == CBN_SELCHANGE) {
                int c = LOWORD(w) - ID_CHOICE, e = (int)SendMessageW((HWND)l, CB_GETCURSEL, 0, 0);
                if (e >= 0) g_chosen[c] = e;
                enableTry(h);
                saveChoices();
                showTuning(h, c);
            } else if (LOWORD(w) == ID_RESET) {
                resetEffect(g_tuned, g_chosen[g_tuned]);
                showTuning(h, g_tuned);
                SetFocus(GetDlgItem(h, ID_SLIDER));
            } else if (LOWORD(w) == ID_RESET_ALL) {
                if (MessageBoxW(h, L"Put every effect and all of its settings back to the defaults?", L"Genie", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return 0;
                for (int c = 0; c < CATEGORIES; ++c) {
                    g_chosen[c] = g_effects[c].fallback;
                    for (size_t e = 0; e < g_effects[c].effects.size(); ++e) resetEffect(c, (int)e);
                }
                saveChoices();
                showChoices(h);
                showTuning(h, g_tuned);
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
                ShowWindow(h, g_trying == CLOSING ? SW_HIDE : SW_MINIMIZE);
                g_preview = nullptr;
                SetTimer(h, TIMER_BACK, (UINT)ms + 350, nullptr);
            } else if (w == TIMER_BACK) {
                endPreview(h);
                if (IsIconic(h) || !IsWindowVisible(h)) {
                    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
                    SetForegroundWindow(h);
                }
                SetFocus(GetDlgItem(h, ID_TRY + g_trying));
            }
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX: {
            int id = GetDlgCtrlID((HWND)l);
            SetTextColor((HDC)w, id == ID_NOTE || id == ID_TRY + (int)DRAGGING || !IsWindowEnabled((HWND)l) ? g_colors.dim : g_colors.text);
            SetBkColor((HDC)w, g_colors.back);
            return (LRESULT)g_back;
        }
        case WM_ERASEBKGND: {
            RECT r;
            GetClientRect(h, &r);
            FillRect((HDC)w, &r, g_back);
            HBRUSH line = CreateSolidBrush(g_colors.dark ? RGB(60, 60, 60) : RGB(218, 218, 218));
            for (int y : {kLine1, kLine2}) {
                RECT s = {px(h, 24), px(h, y), r.right - px(h, 24), px(h, y) + 1};
                FillRect((HDC)w, &s, line);
            }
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
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    HWND h = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT, kSettingsClass, L"Genie Settings", style, mi.rcWork.left, mi.rcWork.top,
                             100, 100, nullptr, nullptr, g_inst, nullptr);
    if (!h) return;
    RECT r = {0, 0, px(h, kWidth), px(h, kHeight)};
    AdjustWindowRectExForDpi(&r, style, FALSE, WS_EX_APPWINDOW, GetDpiForWindow(h));
    int w = r.right - r.left, t = r.bottom - r.top;
    SetWindowPos(h, nullptr, (mi.rcWork.left + mi.rcWork.right - w) / 2, (mi.rcWork.top + mi.rcWork.bottom - t) / 2, w, t, SWP_NOZORDER);
    ShowWindow(h, SW_SHOWNORMAL);
    SetForegroundWindow(h);
    SetFocus(GetDlgItem(h, ID_CHOICE));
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
            if (LOWORD(l) == WM_LBUTTONUP) openSettings();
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
        static const wchar_t* oldKeys[] = {L"MinimizeEffect", L"CloseEffect", L"Wobble"};
        int old = GetPrivateProfileIntW(L"Genie", oldKeys[c], -1, ini.c_str());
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
