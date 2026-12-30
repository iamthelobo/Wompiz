#define _WIN32_WINNT 0x0A00
#define NOMINMAX
#include "switcher.h"

#include <dwmapi.h>
#include <objidl.h>
#include <propsys.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <future>
#include <string>
#include <thread>
using std::max;
using std::min;
#include <gdiplus.h>

using Microsoft::WRL::ComPtr;

namespace {

// ---------------------------------------------------------------- keys

std::thread g_keys;
DWORD g_engine;                     // the thread that is told about them
std::atomic<bool> g_active{false};  // from Alt+Tab until Alt is let go
std::atomic<bool> g_altTab{false}, g_open{false};  // see watchKeys
bool g_eaten[256];                  // keys whose release is to be kept from others too

std::wstring classOf(HWND h) {
    wchar_t b[256] = {};
    GetClassNameW(h, b, 256);
    return b;
}

// Every key press waits for this, so it only passes on what it sees.
LRESULT CALLBACK keyProc(int code, WPARAM w, LPARAM l) {
    static DWORD stepped;
    auto next = [&] { return CallNextHookEx(nullptr, code, w, l); };
    auto tell = [](SwitchKey k) { PostThreadMessageW(g_engine, WM_SWITCHKEY, k, 0); };
    auto down = [](int k) { return (GetAsyncKeyState(k) & 0x8000) != 0; };
    if (code != HC_ACTION) return next();
    auto& k = *(KBDLLHOOKSTRUCT*)l;
    int key = k.vkCode & 255;
    bool alt = key == VK_MENU || key == VK_LMENU || key == VK_RMENU;
    if (k.flags & LLKHF_UP) {
        if (alt && g_active.exchange(false)) tell(SWITCH_COMMIT);
        if (!g_eaten[key]) return next();
        g_eaten[key] = false;
        return 1;
    }
    if (alt || key == VK_SHIFT || key == VK_LSHIFT || key == VK_RSHIFT || key == 0xE8) return next();
    bool held = k.flags & LLKHF_ALTDOWN;
    if (!held && g_active.exchange(false)) tell(SWITCH_COMMIT);  // its release went unseen
    if (!g_active) {
        bool more = down(VK_CONTROL) || down(VK_LWIN) || down(VK_RWIN);
        static const int ours[] = {VK_TAB, VK_RIGHT, VK_LEFT, VK_UP, VK_DOWN, VK_RETURN, VK_SPACE, VK_ESCAPE};
        // A game or a video that fills the screen keeps the real Alt+Tab.
        if (held && g_altTab && key == VK_TAB && !more && !leaveAlone(GetForegroundWindow())) g_active = true;
        else if (held || more || !g_open || std::find(std::begin(ours), std::end(ours), key) == std::end(ours)) {
            // Typing goes to the active window, so that should be seen.
            if (g_open.exchange(false)) tell(SWITCH_CANCEL);
            g_eaten[key] = false;
            return next();
        }
    }
    bool again = g_eaten[key];
    g_eaten[key] = true;
    if (again && k.time - stepped < 110) return 1;  // held down: not faster than can be followed
    stepped = k.time;
    switch (key) {
        case VK_TAB: tell(down(VK_SHIFT) ? SWITCH_PREVIOUS : SWITCH_NEXT); break;
        case VK_RIGHT: tell(SWITCH_RIGHT); break;
        case VK_LEFT: tell(SWITCH_LEFT); break;
        case VK_UP: tell(SWITCH_UP); break;
        case VK_DOWN: tell(SWITCH_DOWN); break;
        case VK_RETURN: case VK_SPACE: g_active = g_open = false; tell(SWITCH_COMMIT); break;
        case VK_ESCAPE: g_active = g_open = false; tell(SWITCH_CANCEL); break;
    }
    return 1;
}

// ---------------------------------------------------------------- icons

std::wstring programOf(HWND h) {
    DWORD pid = 0, n = 1024;
    GetWindowThreadProcessId(h, &pid);
    wchar_t path[1024] = {};
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        QueryFullProcessImageNameW(p, 0, path, &n);
        CloseHandle(p);
    }
    return path;
}

// Store apps: the window belongs to a program that hosts them all, so the icon has to come from the app itself.
HBITMAP appIcon(HWND h, int size) {
    static const PROPERTYKEY key = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
    ComPtr<IPropertyStore> store;
    ComPtr<IShellItemImageFactory> item;
    HBITMAP bmp = nullptr;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(SHGetPropertyStoreForWindow(h, IID_PPV_ARGS(&store))) && SUCCEEDED(store->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal &&
        SUCCEEDED(SHCreateItemFromParsingName((std::wstring(L"shell:AppsFolder\\") + v.pwszVal).c_str(), nullptr, IID_PPV_ARGS(&item))))
        item->GetImage({size, size}, SIIGBF_ICONONLY, &bmp);
    PropVariantClear(&v);
    return bmp;
}

HICON windowIcon(HWND h) {
    DWORD_PTR icon = 0;
    for (WPARAM which : {ICON_BIG, ICON_SMALL2}) {
        if (!SendMessageTimeoutW(h, WM_GETICON, which, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 60, &icon)) break;  // it does not answer
        if (icon) return CopyIcon((HICON)icon);
    }
    for (int which : {GCLP_HICON, GCLP_HICONSM})
        if (ULONG_PTR i = GetClassLongPtrW(h, which)) return CopyIcon((HICON)i);
    return nullptr;
}

struct Canvas {  // 32 bits per pixel, premultiplied, top row first
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp;
    HGDIOBJ old;
    DWORD* px = nullptr;
    int w, h;
    Canvas(int w, int h) : w(w), h(h) {
        BITMAPINFO bi = {};
        bi.bmiHeader = {sizeof bi.bmiHeader, w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
        old = SelectObject(dc, bmp);
    }
    ~Canvas() {
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
    }
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;
};

void drawIcon(Gdiplus::Graphics& g, HWND h, int x, int y, int size) {
    Canvas c(size, size);
    if (!c.px) return;
    HBITMAP app = classOf(h) == L"ApplicationFrameWindow" ? appIcon(h, size) : nullptr;
    if (app) {
        HDC from = CreateCompatibleDC(nullptr);
        HGDIOBJ old = SelectObject(from, app);
        BITMAP b;
        GetObjectW(app, sizeof b, &b);
        GdiAlphaBlend(c.dc, 0, 0, size, size, from, 0, 0, b.bmWidth, abs(b.bmHeight), {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA});
        SelectObject(from, old);
        DeleteDC(from);
        DeleteObject(app);
    } else {
        // A window's own icon is rarely larger than 32 pixels; the program's file often has a sharper one.
        HICON icon = nullptr;
        std::wstring program;
        if (size <= 40) icon = windowIcon(h);
        if (!icon && !(program = programOf(h)).empty()) PrivateExtractIconsW(program.c_str(), 0, size, size, &icon, nullptr, 1, 0);
        if (!icon) icon = windowIcon(h);
        if (!icon) icon = CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
        DrawIconEx(c.dc, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        if (std::none_of(c.px, c.px + size * size, [](DWORD p) { return p >> 24; })) {
            // An old icon, which says separately what is see-through.
            Canvas mask(size, size);
            if (mask.px) DrawIconEx(mask.dc, 0, 0, icon, size, size, 0, nullptr, DI_MASK);
            GdiFlush();
            for (int i = 0; mask.px && i < size * size; ++i) c.px[i] = mask.px[i] & 0xFFFFFF ? 0 : c.px[i] | 0xFF000000;
        }
        DestroyIcon(icon);
    }
    GdiFlush();
    Gdiplus::Bitmap b(size, size, size * 4, PixelFormat32bppPARGB, (BYTE*)c.px);
    g.DrawImage(&b, x, y, size, size);
}

void roundedBox(Gdiplus::GraphicsPath& path, float w, float h, float corner) {
    path.AddArc(0.f, 0.f, corner, corner, 180, 90);
    path.AddArc(w - corner, 0.f, corner, corner, 270, 90);
    path.AddArc(w - corner, h - corner, corner, corner, 0, 90);
    path.AddArc(0.f, h - corner, corner, corner, 90, 90);
    path.CloseFigure();
}

}  // namespace

// The desktop fills the screen as well.
bool leaveAlone(HWND h) {
    if (!h || !fullscreen(h)) return false;
    std::wstring c = classOf(h);
    return c != L"Progman" && c != L"WorkerW";
}

void watchKeys(bool altTab, bool open) {
    g_altTab = altTab;
    g_open = open;
    bool on = altTab || open;
    if (on == g_keys.joinable()) return;
    if (!on) {
        PostThreadMessageW(GetThreadId((HANDLE)g_keys.native_handle()), WM_QUIT, 0, 0);
        g_keys.join();
        g_active = false;
        return;
    }
    g_engine = GetCurrentThreadId();
    std::fill(std::begin(g_eaten), std::end(g_eaten), false);
    std::promise<void> ready;
    g_keys = std::thread([&ready] {
        // Its own thread, so that typing never has to wait for a frame to be drawn.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        MSG m;
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);  // from here on it can be told to stop
        HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyProc, GetModuleHandleW(nullptr), 0);
        ready.set_value();
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
        if (hook) UnhookWindowsHookEx(hook);
    });
    ready.get_future().wait();
}

void keysDone() { g_active = g_open = false; }

HWND switchable(HWND h) {
    h = h ? GetAncestor(h, GA_ROOT) : nullptr;
    for (int i = 0; h && i < 16; ++i) {
        LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        HWND owner = GetWindow(h, GW_OWNER);
        if (!(ex & WS_EX_APPWINDOW) && owner && IsWindowVisible(owner)) { h = owner; continue; }
        if (!IsWindowVisible(h) || (!(ex & WS_EX_APPWINDOW) && (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))) || !GetWindowTextLengthW(h)) return nullptr;
        static const wchar_t* shell[] = {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"XamlExplorerHostIslandWindow",
                                         L"Windows.UI.Core.CoreWindow"};
        std::wstring c = classOf(h);
        for (auto s : shell)
            if (c == s) return nullptr;
        DWORD cloaked = 0;  // on another virtual desktop, or a Store app that is not really there
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
        RECT r;
        return cloaked || !GetWindowRect(h, &r) || IsRectEmpty(&r) ? nullptr : h;
    }
    return nullptr;
}

std::vector<HWND> switchableWindows(const std::vector<HWND>& recent) {
    std::vector<HWND> all;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        if (switchable(h) == h) ((std::vector<HWND>*)p)->push_back(h);
        return TRUE;
    }, (LPARAM)&all);
    // Windows not used since Wompiz started keep the order they lie in. Minimized ones come last, as with Windows' own.
    auto rank = [&](HWND h) { return (IsIconic(h) ? recent.size() + 1 : 0) + (std::find(recent.begin(), recent.end(), h) - recent.begin()); };
    std::stable_sort(all.begin(), all.end(), [&](HWND a, HWND b) { return rank(a) < rank(b); });
    return all;
}

void activate(HWND h) {
    // Windows only allows this to a program that has just had input. An empty mouse event counts as that.
    INPUT in = {};
    in.type = INPUT_MOUSE;
    SendInput(1, &in, sizeof in);
    HWND to = GetLastActivePopup(h);  // a dialog it is waiting on
    if (!IsWindowVisible(to)) to = h;
    if (IsIconic(h)) ShowWindowAsync(h, SW_RESTORE);
    SetForegroundWindow(to);
    if (GetForegroundWindow() != to) SwitchToThisWindow(to, TRUE);
}

Picture namePicture(HWND h, float unit, int widest) {
    using namespace Gdiplus;
    wchar_t title[256] = {};
    GetWindowTextW(h, title, 256);  // of another program's window, this is what Windows remembers, so it never waits
    int icon = (int)(28 * unit), side = (int)(16 * unit), gap = (int)(10 * unit), tall = (int)(48 * unit);
    Font font(L"Segoe UI Semibold", 17 * unit, FontStyleRegular, UnitPixel);
    StringFormat f(StringFormat::GenericTypographic());
    f.SetFormatFlags(StringFormatFlagsNoWrap);
    f.SetTrimming(StringTrimmingEllipsisCharacter);
    f.SetLineAlignment(StringAlignmentCenter);
    RectF box, room(0, 0, (float)(widest - 2 * side - icon - gap), (float)tall);
    {
        Bitmap one(1, 1, PixelFormat32bppPARGB);
        Graphics g(&one);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.MeasureString(title, -1, &font, room, &f, &box);
    }
    int text = min((int)box.Width + 2, (int)room.Width);
    Picture p;
    p.w = 2 * side + icon + gap + text;
    p.h = tall;
    p.pixels.resize((size_t)p.w * p.h);
    Bitmap b(p.w, p.h, p.w * 4, PixelFormat32bppPARGB, (BYTE*)p.pixels.data());
    Graphics g(&b);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    GraphicsPath pill;
    roundedBox(pill, p.w - 1.f, p.h - 1.f, 24 * unit);
    SolidBrush back(Color(215, 28, 28, 32)), white(Color(255, 255, 255, 255));
    Pen edge(Color(50, 255, 255, 255), 1.f);
    g.FillPath(&back, &pill);
    g.DrawPath(&edge, &pill);
    drawIcon(g, h, side, (tall - icon) / 2, icon);
    g.DrawString(title, -1, &font, RectF((float)(side + icon + gap), 0, (float)text, (float)tall), &f, &white);
    g.Flush(FlushIntentionSync);
    return p;
}

Picture blankPicture(HWND h, float unit, int w, int height) {
    using namespace Gdiplus;
    Picture p;
    p.w = w;
    p.h = height;
    p.pixels.resize((size_t)w * height);
    Bitmap b(w, height, w * 4, PixelFormat32bppPARGB, (BYTE*)p.pixels.data());
    Graphics g(&b);
    LinearGradientBrush back(PointF(0, -1), PointF(0, height + 1.f), Color(255, 62, 64, 74), Color(255, 34, 35, 42));
    g.FillRectangle(&back, 0, 0, w, height);
    int icon = min((int)(112 * unit), min(w, height) / 2);
    if (icon > 0) drawIcon(g, h, (w - icon) / 2, (height - icon) / 2, icon);
    g.Flush(FlushIntentionSync);
    return p;
}
