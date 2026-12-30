#define _WIN32_WINNT 0x0A00
#define NOMINMAX
#include "tools.h"

#include <windows.h>
#include <dwmapi.h>
#include <magnification.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "effects.h"
#include "switcher.h"
#include "ui.h"

namespace {

const wchar_t kClass[] = L"Wompiz.Dim";

enum Tool { ROLL, FADE, ZOOM };
struct Turn { Tool tool; HWND h; float by; };  // by: how far the wheel was turned, away from the user is positive

std::thread g_mouse, g_worker;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_closer{false};  // zoomed in now
std::mutex g_lock;
std::vector<Turn> g_turns;
HANDLE g_wake;

double now() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

float scaleOf(HWND h) { return GetDpiForWindow(h) / 96.f; }

bool frameOf(HWND h, RECT& r) { return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)); }

// ---------------------------------------------------------------- the wheel

bool onTitleBar(HWND h, POINT p) {
    RECT r;
    if (!frameOf(h, r) || p.y - r.top > 60 * scaleOf(h)) return false;
    PhysicalToLogicalPointForPerMonitorDPI(h, &p);
    DWORD_PTR what = 0;
    return SendMessageTimeoutW(h, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y), SMTO_ABORTIFHUNG, 40, &what) && what == HTCAPTION;
}

// True if the wheel was meant for Wompiz, and nobody else is to see it.
bool wheel(POINT p, int delta, bool win, bool alt, bool shift, bool ctrl) {
    if (shift || ctrl || (alt && !win)) return false;
    Turn t = {ZOOM, nullptr, delta / 120.f};
    if (win && !alt) {
        if (!enabled(ZOOMING) || (!g_closer && leaveAlone(GetForegroundWindow()))) return false;
    } else {
        if (!enabled(win ? FADING : ROLLING)) return false;
        t.tool = win ? FADE : ROLL;
        t.h = GetAncestor(WindowFromPoint(p), GA_ROOT);
        if (!t.h || !usable(t.h) || (t.tool == ROLL && (IsZoomed(t.h) || !onTitleBar(t.h, p)))) return false;
    }
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_turns.push_back(t);
    }
    SetEvent(g_wake);
    return true;
}

LRESULT CALLBACK mouseProc(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && w == WM_MOUSEWHEEL) {
        auto& m = *(MSLLHOOKSTRUCT*)l;
        auto down = [](int k) { return (GetAsyncKeyState(k) & 0x8000) != 0; };
        bool win = down(VK_LWIN) || down(VK_RWIN);
        if (wheel(m.pt, (short)HIWORD(m.mouseData), win, down(VK_MENU), down(VK_SHIFT), down(VK_CONTROL))) {
            if (win) {
                // Without another key in between, letting go of the Windows key would open the Start menu.
                INPUT in[2] = {};
                for (auto& i : in) i.type = INPUT_KEYBOARD, i.ki.wVk = 0xE8;  // means nothing to anyone
                in[1].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(2, in, sizeof in[0]);
            }
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// Every move of the mouse waits for the hook, so it is only there while it is needed, and has a thread of its own.
void watchWheel(bool on) {
    if (on == g_mouse.joinable()) return;
    if (!on) {
        PostThreadMessageW(GetThreadId((HANDLE)g_mouse.native_handle()), WM_QUIT, 0, 0);
        g_mouse.join();
        return;
    }
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_mouse = std::thread([ready] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        MSG m;
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);  // from here on it can be told to stop
        HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, mouseProc, GetModuleHandleW(nullptr), 0);
        SetEvent(ready);
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
        if (hook) UnhookWindowsHookEx(hook);
    });
    WaitForSingleObject(ready, INFINITE);
    CloseHandle(ready);
}

// ---------------------------------------------------------------- rolling up

class Roller {
public:
    bool busy() const { return !moving_.empty(); }

    void turn(HWND h, bool up, double t) {
        if (IsZoomed(h) || IsIconic(h) || IsHungAppWindow(h)) return;
        RECT r;
        if (!GetWindowRect(h, &r)) return;
        const int tall = r.bottom - r.top;
        int from = rolledFrom(h);
        auto at = moving_.find(h);
        if (from && at == moving_.end() && tall > barOf(h, r) + 12) markRolled(h, from = 0);  // it was made larger since
        if (up == (from != 0)) return;
        if (up) {
            const int bar = barOf(h, r);
            // Noted first, so there is no moment where a crash leaves it small.
            if (tall <= bar + 12 || !markRolled(h, tall)) return;
            moving_[h] = {tall, tall, bar, tall, t, false};
        } else {
            moving_[h] = {tall, tall, from, tall, t, true};
        }
    }

    void step(double t, double length) {
        for (auto i = moving_.begin(); i != moving_.end();) {
            auto& [h, m] = *i;
            RECT r;
            if (!IsWindow(h) || !GetWindowRect(h, &r)) { i = moving_.erase(i); continue; }
            double p = length > 0 ? std::min(1., (t - m.since) / length) : 1;
            p = p * p * (3 - 2 * p);
            int want = (int)std::lround(m.from + (m.to - m.from) * p);
            // One step at a time, so that a slow program does not fall behind.
            bool there = r.bottom - r.top == m.sent || t - m.sentAt > 120;
            if (want != m.sent && (there || p >= 1)) {
                // Without telling the program beforehand. Many would insist on being higher.
                SetWindowPos(h, nullptr, 0, 0, r.right - r.left, want, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS | SWP_NOSENDCHANGING);
                m.sent = want;
                m.sentAt = t;
            }
            if (p < 1) { ++i; continue; }
            if (m.open) markRolled(h, 0);
            i = moving_.erase(i);
        }
    }

private:
    struct Move { int from, sent, to, last; double since; bool open; double sentAt = 0; };

    // The height of its title bar, with the edge above it.
    static int barOf(HWND h, const RECT& r) {
        TITLEBARINFO t = {sizeof t};
        int tall = GetTitleBarInfo(h, &t) && t.rcTitleBar.bottom > r.top ? t.rcTitleBar.bottom - r.top : 0;
        RECT b;  // from its top left corner
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CAPTION_BUTTON_BOUNDS, &b, sizeof b)) && b.bottom > b.top) tall = std::max<int>(tall, b.bottom);
        const UINT dpi = GetDpiForWindow(h);
        return std::clamp(tall + (int)std::lround(dpi / 96.f), GetSystemMetricsForDpi(SM_CYMINTRACK, dpi) - (int)std::lround(7 * dpi / 96.f), (int)std::lround(70 * dpi / 96.f));
    }

    std::map<HWND, Move> moving_;
};

// ---------------------------------------------------------------- see-through windows

class Fader {
public:
    bool busy() const { return !moving_.empty(); }

    void turn(HWND h, float by, float least) {
        auto at = moving_.find(h);
        int is = fadedTo(h);
        if (is < 0) return;
        float to = at != moving_.end() ? at->second.to : (float)is, low = 255 * least;
        to = std::clamp(to + 255 * by, low, 255.f);
        if (std::lround(to) == is && at == moving_.end()) return;
        moving_[h] = {at != moving_.end() ? at->second.is : (float)is, to};
    }

    void step(float ms) {
        for (auto i = moving_.begin(); i != moving_.end();) {
            auto& [h, m] = *i;
            m.is += (m.to - m.is) * (1 - std::exp(-ms / 45));
            bool done = std::abs(m.to - m.is) < 0.7f;
            if (done) m.is = m.to;
            bool ok = fade(h, (int)std::lround(m.is));
            if (done || !ok) i = moving_.erase(i);
            else ++i;
        }
    }

private:
    struct Move { float is, to; };
    std::map<HWND, Move> moving_;
};

// ---------------------------------------------------------------- dimming

// Two black sheets, each right behind a window: one behind the window in use, which gets darker, and one behind the last
// one, which goes away meanwhile.
class Dimmer {
public:
    bool busy() const { return moving_; }

    void step(bool on, float dark, double length, float ms) {
        if (!on && !sheet_[0].h) return;
        if (!sheet_[0].h && !create()) return;
        HWND use = on ? inUse() : nullptr;
        if (use && use != behind_) {
            if (behind_) now_ = 1 - now_;
            behind_ = use;
            place(sheet_[now_].h, use);
        } else if (use && !right(sheet_[now_].h, use)) {
            place(sheet_[now_].h, use);
        }
        if (!use && !keep_) behind_ = nullptr;
        moving_ = false;
        for (int i : {0, 1}) {
            Sheet& s = sheet_[i];
            float to = i == now_ && behind_ && on ? 255 * dark : 0, step = length > 0 ? 255 * std::max(dark, 0.05f) * ms / (float)length : 255;
            float is = s.is < to ? std::min(to, s.is + step) : std::max(to, s.is - step);
            if (is != to) moving_ = true;
            if (std::lround(is) != std::lround(s.is)) SetLayeredWindowAttributes(s.h, 0, (BYTE)std::lround(is), LWA_ALPHA);
            bool show = is >= 0.5f || to > 0;
            if (show != s.shown) {
                show_(s.h, show);
                s.shown = show;
                if (show && i == now_ && behind_) place(s.h, behind_);
            }
            s.is = is;
        }
        if (!on && !moving_) close();
    }

    void close() {
        for (auto& s : sheet_) {
            if (s.h) DestroyWindow(s.h);
            s = {};
        }
        behind_ = nullptr;
        moving_ = false;
    }

    void cover() {
        for (auto& s : sheet_)
            if (s.h) SetWindowPos(s.h, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                                  SWP_NOZORDER | SWP_NOACTIVATE);
    }

private:
    struct Sheet { HWND h = nullptr; float is = 0; bool shown = false; };

    bool create() {
        for (auto& s : sheet_) {
            s.h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"Wompiz dim", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!s.h) { close(); return false; }
            SetLayeredWindowAttributes(s.h, 0, 0, LWA_ALPHA);
            SetPropW(s.h, L"NonRudeHWND", (HANDLE)TRUE);  // or the taskbar might take it for a fullscreen program
        }
        cover();
        return true;
    }

    // The window that is to stay bright, together with its dialogs. None on the desktop, or when it fills the screen.
    // While the Start menu or the taskbar is in use, everything stays as it is.
    HWND inUse() {
        HWND h = GetForegroundWindow();
        keep_ = false;
        if (!h || leaveAlone(h)) return nullptr;
        HWND root = GetAncestor(h, GA_ROOTOWNER);
        if (root) h = root;
        wchar_t c[64] = {};
        GetClassNameW(h, c, 64);
        for (auto desktop : {L"Progman", L"WorkerW"}) if (!lstrcmpW(c, desktop)) return nullptr;
        for (auto shell : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"XamlExplorerHostIslandWindow", L"Windows.UI.Core.CoreWindow", L"TopLevelWindowForOverflowXamlIsland"})
            if (!lstrcmpW(c, shell)) { keep_ = true; return nullptr; }
        if (!IsWindowVisible(h) || IsIconic(h)) return nullptr;
        return h;
    }

    static void place(HWND sheet, HWND behind) {
        // Behind a window that is always on top, a sheet would be always on top too.
        bool top = GetWindowLongPtrW(behind, GWL_EXSTYLE) & WS_EX_TOPMOST;
        SetWindowPos(sheet, top ? HWND_TOP : behind, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    // Whether nothing that can be seen has come in between.
    static bool right(HWND sheet, HWND behind) {
        bool top = GetWindowLongPtrW(behind, GWL_EXSTYLE) & WS_EX_TOPMOST;
        for (HWND h = GetWindow(sheet, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV)) {
            if (h == behind) return true;
            if (!IsWindowVisible(h)) continue;
            if (top && GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) return true;
            wchar_t c[64] = {};
            GetClassNameW(h, c, 64);
            if (lstrcmpW(c, kClass)) return false;
        }
        return false;
    }

    static void show_(HWND h, bool on) { ShowWindow(h, on ? SW_SHOWNOACTIVATE : SW_HIDE); }

    Sheet sheet_[2];
    int now_ = 0;
    HWND behind_ = nullptr;
    bool moving_ = false, keep_ = false;
};

// ---------------------------------------------------------------- zooming

class Zoomer {
public:
    bool busy() const { return level_ > 1 || to_ > 1; }

    void turn(float by, float step, float most) {
        // Windows' own Magnifier does the same thing.
        if (FindWindowW(L"MagUIClass", nullptr) || !load()) return;
        to_ = std::clamp(to_ * std::pow(1 + step, by), 1.f, most);
        if (to_ < 1.02f) to_ = 1;
    }

    void step(bool on, double length, float ms) {
        if (!on) to_ = 1;
        if (!busy()) return;
        level_ *= std::pow(to_ / level_, length > 0 ? 1 - std::exp(-3.5f * ms / (float)length) : 1.f);
        if (std::abs(level_ - to_) < 0.004f * to_) level_ = to_;
        POINT p = {};
        GetCursorPos(&p);
        // What is under the pointer stays where it is.
        int x = (int)std::lround(p.x * (1 - 1 / level_)), y = (int)std::lround(p.y * (1 - 1 / level_));
        if (level_ != was_ || x != x_ || y != y_) set_(level_, x, y);
        was_ = level_, x_ = x, y_ = y;
        g_closer = level_ > 1;
    }

    void close() {
        if (level_ > 1) set_(1, 0, 0);
        if (dll_) {
            if (stop_) stop_();
            FreeLibrary(dll_);
        }
        *this = Zoomer();
        g_closer = false;
    }

private:
    bool load() {
        if (set_) return true;
        dll_ = LoadLibraryExW(L"Magnification.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll_) return false;
        auto start = (BOOL(WINAPI*)())(void*)GetProcAddress(dll_, "MagInitialize");
        stop_ = (BOOL(WINAPI*)())(void*)GetProcAddress(dll_, "MagUninitialize");
        auto set = (BOOL(WINAPI*)(float, int, int))(void*)GetProcAddress(dll_, "MagSetFullscreenTransform");
        if (!start || !stop_ || !set || !start()) return false;
        set_ = set;
        return true;
    }
    HMODULE dll_ = nullptr;
    BOOL(WINAPI* stop_)() = nullptr;
    BOOL(WINAPI* set_)(float, int, int) = nullptr;
    float level_ = 1, to_ = 1, was_ = 1;
    int x_ = 0, y_ = 0;
};

// ---------------------------------------------------------------- the thread

LRESULT CALLBACK sheetProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

void run() {
    WNDCLASSW wc = {};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = sheetProc;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    Roller roller;
    Fader fader;
    Dimmer dimmer;
    Zoomer zoomer;
    double last = 0;
    RECT covered = {};
    while (!g_stop) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        watchWheel(enabled(ROLLING) || enabled(FADING) || enabled(ZOOMING));
        std::vector<Turn> turns;
        {
            std::lock_guard<std::mutex> l(g_lock);
            turns.swap(g_turns);
        }
        const double t = now();
        const float ms = last ? (float)std::min(t - last, 60.) : 16;
        last = t;
        const Tuning roll = tuning(ROLLING, g_chosen[ROLLING]), see = tuning(FADING, g_chosen[FADING]), dim = tuning(DIMMING, g_chosen[DIMMING]), zoom = tuning(ZOOMING, g_chosen[ZOOMING]);
        for (auto& w : turns) switch (w.tool) {
            case ROLL: roller.turn(w.h, w.by > 0, t); break;
            case FADE: fader.turn(w.h, w.by * see.k[1], see.k[0]); break;
            case ZOOM: zoomer.turn(w.by, zoom.k[0], zoom.k[1]); break;
        }
        roller.step(t, roll.ms);
        fader.step(ms);
        RECT all = {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)};
        if (!EqualRect(&all, &covered)) dimmer.cover();
        covered = all;
        dimmer.step(enabled(DIMMING), dim.k[0], dim.ms, ms);
        zoomer.step(enabled(ZOOMING), zoom.ms, ms);
        if (roller.busy() || fader.busy() || dimmer.busy() || zoomer.busy()) {
            // Once for every picture on the screen.
            double before = now();
            if (FAILED(DwmFlush()) || now() - before < 1) Sleep(8);
            continue;
        }
        MsgWaitForMultipleObjectsEx(1, &g_wake, enabled(DIMMING) ? 30 : 200, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        last = 0;
    }
    watchWheel(false);
    dimmer.close();
    zoomer.close();
}

}  // namespace

void startTools() {
    g_stop = false;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_worker = std::thread(run);
}

void stopTools() {
    if (!g_worker.joinable()) return;
    g_stop = true;
    SetEvent(g_wake);
    g_worker.join();
    CloseHandle(g_wake);
}
