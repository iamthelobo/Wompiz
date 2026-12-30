// Wompiz: Compiz-style window effects for Windows 11: minimize, close, drag and Alt+Tab (prototype).
//
// Nothing is injected into other processes. The flow is:
//   1. Continuously keep a snapshot of the active window (Windows.Graphics.Capture).
//   2. When a minimize looks imminent (a press on the caption buttons or taskbar), cover the
//      window with that snapshot on a click-through overlay. On EVENT_SYSTEM_MINIMIZESTART,
//      warp it into the window's taskbar button.
//   3. While a window is minimized it is "armed": made fully transparent, so that when
//      Windows restores it nothing shows until the reverse animation has finished.
//   4. Closing works like minimizing, from the last snapshot, once the window is gone.
//   5. While a window is dragged it is hidden in the same way, and its snapshot is drawn on a
//      sheet of springs that follows it.
//   6. When a window is created, the spot is covered with a picture of what is on screen there, so
//      that it can appear and be hidden unseen. Its first image then plays a closing effect backwards.
//   7. Alt+Tab is caught by a keyboard hook (switcher.cpp), and the snapshots are laid out on the overlay.
//
// Arming changes other apps' windows, so it must always be undone. Each armed window
// carries a property (kProp) describing how to undo it, and a small guard process
// repairs everything if the main process dies.

#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A00000C
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <propsys.h>
#include <shldisp.h>
#include <appmodel.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <roapi.h>
#include <uiautomation.h>
#include <winstring.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/client.h>

#include "effects.h"
#include "shaders.h"
#include "switcher.h"
#include "tools.h"
#include "ui.h"
#include "weather.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <condition_variable>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace WGC = ABI::Windows::Graphics::Capture;
namespace WGD = ABI::Windows::Graphics::DirectX;
namespace WF = ABI::Windows::Foundation;

static const wchar_t kProp[] = L"Wompiz.Armed";
static const wchar_t kMutex[] = L"Local\\Wompiz.Running";
static const wchar_t kOverlayClass[] = L"Wompiz.Overlay";
static const size_t kMaxSnapshots = 24;

static FILE* g_log = nullptr;
static bool g_userAnimates = true;  // the user's own Windows setting for minimize/maximize animations
static bool g_alwaysReady = false;  // --always-ready
struct Phases { double advance = 0, present = 0, zorder = 0, other = 0; };
static Phases g_worst;  // slowest time spent in each part of a frame, for the log
static POINT g_fixedTarget = {LONG_MIN, 0};  // --target x,y (testing only)

// ---------------------------------------------------------------- utilities

static double nowMs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

void logf(const char* fmt, ...) {
    if (!g_log) return;
    char line[600];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    fprintf(g_log, "%10.1f  %s\n", nowMs(), line);  // all at once, as several threads write to it
    fflush(g_log);
}

static bool check(HRESULT hr, const char* what) {
    if (FAILED(hr)) logf("FAILED %s: 0x%08lx", what, (unsigned long)hr);
    return SUCCEEDED(hr);
}

static std::wstring className(HWND h) {
    wchar_t b[256] = {};
    GetClassNameW(h, b, 256);
    return b;
}

static LONG width(const RECT& r) { return r.right - r.left; }
static LONG height(const RECT& r) { return r.bottom - r.top; }

// Visible bounds, without the invisible resize border.
static bool visibleRect(HWND h, RECT& r) {
    if (IsIconic(h)) return false;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) return false;
    return width(r) > 40 && height(r) > 20 && r.left > -30000 && r.top > -30000;
}

// Borderless and covering its monitor: a game or video, best left alone.
bool fullscreen(HWND h) {
    RECT r;
    MONITORINFO mi = {sizeof mi};
    return (GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) != WS_CAPTION && visibleRect(h, r) &&
           GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi) && EqualRect(&r, &mi.rcMonitor);
}

static bool eligible(HWND h) {
    if (!h || !IsWindowVisible(h) || GetAncestor(h, GA_ROOT) != h) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    // Of our own windows only the settings window takes part; it runs on another thread, like any other app.
    if (pid == GetCurrentProcessId() && className(h) != kSettingsClass) return false;
    LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE), ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) || !(style & WS_MINIMIZEBOX)) return false;
    static const wchar_t* shell[] = {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
                                     L"XamlExplorerHostIslandWindow", L"Windows.UI.Core.CoreWindow"};
    std::wstring c = className(h);
    for (auto s : shell)
        if (c == s) return false;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (cloaked) return false;
    // Windows that forbid capture would only give a black snapshot.
    DWORD affinity = 0;
    if (GetWindowDisplayAffinity(h, &affinity) && affinity != WDA_NONE) return false;
    RECT r;
    if (IsIconic(h)) return true;
    if (!visibleRect(h, r)) return false;
    return !fullscreen(h);
}

// ---------------------------------------------------------------- arming (hide while minimized)

// Property value: bit0 = present, bit1 = window was already layered, bits 8-15 = its old alpha.
// Both wait for the other app to respond, which may take forever, so they never run on the main thread.
// The locks keep an arm and a disarm of the same window from interleaving and recording the wrong state.
static std::timed_mutex& lockOf(HWND h) {
    static std::timed_mutex locks[64];
    return locks[((UINT_PTR)h >> 1) % 64];
}

// Runs something on a thread of its own. Nobody waits for it: a stuck program must not hold up Wompiz.
static std::atomic<int> g_jobs{0};
template <class F> static void aside(F f) {
    ++g_jobs;
    std::thread([f] { f(); --g_jobs; }).detach();
}

static bool answers(HWND h, UINT ms) {
    DWORD_PTR r;
    return SendMessageTimeoutW(h, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, ms, &r) != 0;
}

static std::atomic<HWND> g_wobbling{nullptr};    // window being dragged as jelly
static std::atomic<HWND> g_cannotHide{nullptr};  // set when that window turned out not to allow it

// Needs the window's lock.
static bool hide(HWND h, BYTE to) {
    if (GetPropW(h, kProp)) return true;
    if (IsHungAppWindow(h)) return false;
    LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    UINT_PTR saved = 1 | (255 << 8);
    if (ex & WS_EX_LAYERED) {
        COLORREF key;
        BYTE alpha;
        DWORD flags;
        if (!GetLayeredWindowAttributes(h, &key, &alpha, &flags) || flags != LWA_ALPHA) return false;
        saved = 1 | 2 | ((UINT_PTR)alpha << 8);
    }
    // Record how to undo it first, so there is no moment where a crash strands the window.
    if (!SetPropW(h, kProp, (HANDLE)saved)) return false;
    if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(h, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    if (!SetLayeredWindowAttributes(h, 0, to, LWA_ALPHA)) {
        if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
        RemovePropW(h, kProp);
        return false;
    }
    return true;
}

static bool arm(HWND h) {
    std::lock_guard<std::timed_mutex> l(lockOf(h));
    return IsIconic(h) && hide(h, 0);  // unless restored again in the meantime
}

// An alpha of 1 cannot be seen either, but unlike 0 it leaves the window clickable.
static void hideForDrag(HWND h) {
    std::lock_guard<std::timed_mutex> l(lockOf(h));
    if (g_wobbling == h && !hide(h, 1)) g_cannotHide = h;
}

// Lets a hidden window show through again in part, without waiting for its program. False if that has to wait.
static bool reveal(HWND h, float part) {
    std::unique_lock<std::timed_mutex> l(lockOf(h), std::try_to_lock);
    if (!l) return false;
    UINT_PTR saved = (UINT_PTR)GetPropW(h, kProp);
    COLORREF key;
    BYTE alpha, to = (BYTE)std::clamp(part * (BYTE)(saved >> 8), 1.f, 255.f);
    DWORD flags;
    if (!saved || !GetLayeredWindowAttributes(h, &key, &alpha, &flags) || flags != LWA_ALPHA) return true;
    if (alpha > std::max<BYTE>(1, (BYTE)(saved >> 16))) return true;  // the program has changed it itself
    // Recorded first, so that it is always known to be ours.
    if (SetPropW(h, kProp, (HANDLE)((saved & 0xFFFF) | ((UINT_PTR)to << 16)))) SetLayeredWindowAttributes(h, 0, to, LWA_ALPHA);
    return true;
}

// Without patience, a window whose program does not answer stays layered. That cannot be seen.
static void disarm(HWND h, bool patient = true) {
    std::unique_lock<std::timed_mutex> l(lockOf(h), std::defer_lock);
    if (patient) l.lock();
    else if (!l.try_lock_for(std::chrono::milliseconds(300))) return;  // still being hidden; the guard will see to it
    UINT_PTR saved = (UINT_PTR)GetPropW(h, kProp);
    if (!saved) return;
    // If the program has changed the opacity itself meanwhile, as one that fades in does, then that is how it should be.
    COLORREF key;
    BYTE alpha;
    DWORD flags;
    bool theirs = GetLayeredWindowAttributes(h, &key, &alpha, &flags) && (flags != LWA_ALPHA || alpha > std::max<BYTE>(1, (BYTE)(saved >> 16)));
    if (!theirs) SetLayeredWindowAttributes(h, 0, (BYTE)(saved >> 8), LWA_ALPHA);  // this does not wait
    if (!theirs && !(saved & 2) && (patient || answers(h, 200))) {
        SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) & ~(LONG_PTR)WS_EX_LAYERED);
        RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
    }
    RemovePropW(h, kProp);
}

// ---------------------------------------------------------------- see-through and rolled up windows (see tools.h)

static const wchar_t kFaded[] = L"Wompiz.Faded";    // like kProp, but bits 16-23 are the opacity it was given
static const wchar_t kRolled[] = L"Wompiz.Rolled";  // the height it had

bool usable(HWND h) { return eligible(h) && !IsIconic(h); }

int fadedTo(HWND h) {
    if (!IsWindow(h) || GetPropW(h, kProp)) return -1;  // hidden, as an effect is being shown
    if (UINT_PTR saved = (UINT_PTR)GetPropW(h, kFaded)) return (int)(saved >> 16 & 255);
    COLORREF key;
    BYTE alpha;
    DWORD flags;
    if (!(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_LAYERED)) return 255;
    return GetLayeredWindowAttributes(h, &key, &alpha, &flags) && flags == LWA_ALPHA ? alpha : -1;
}

bool fade(HWND h, int to) {
    std::unique_lock<std::timed_mutex> l(lockOf(h), std::try_to_lock);
    if (!l || !IsWindow(h) || GetPropW(h, kProp)) return false;
    UINT_PTR saved = (UINT_PTR)GetPropW(h, kFaded);
    LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (!saved) {
        if (to >= 255) return true;
        int before = 255;
        if (ex & WS_EX_LAYERED) {
            COLORREF key;
            BYTE alpha;
            DWORD flags;
            if (!GetLayeredWindowAttributes(h, &key, &alpha, &flags) || flags != LWA_ALPHA) return false;
            before = alpha;
        } else if (!answers(h, 200)) {
            return false;
        }
        saved = 1 | (ex & WS_EX_LAYERED ? 2 : 0) | (UINT_PTR)before << 8;
    }
    if (to >= 255) {
        SetLayeredWindowAttributes(h, 0, (BYTE)(saved >> 8), LWA_ALPHA);
        if (!(saved & 2) && answers(h, 200)) {
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex & ~(LONG_PTR)WS_EX_LAYERED);
            RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
        }
        RemovePropW(h, kFaded);
        return true;
    }
    if (!SetPropW(h, kFaded, (HANDLE)((saved & 0xFFFF) | (UINT_PTR)to << 16))) return false;
    if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(h, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    return SetLayeredWindowAttributes(h, 0, (BYTE)to, LWA_ALPHA) != 0;
}

int rolledFrom(HWND h) { return (int)(UINT_PTR)GetPropW(h, kRolled); }

bool markRolled(HWND h, int from) {
    if (from) return SetPropW(h, kRolled, (HANDLE)(UINT_PTR)from) != 0;
    RemovePropW(h, kRolled);
    return true;
}

// Gives it the height it had, unless it has been made larger since.
static void unroll(HWND h) {
    RECT r;
    int from = rolledFrom(h);
    if (IsIconic(h) || IsZoomed(h)) {
        WINDOWPLACEMENT p = {sizeof p};
        if (GetWindowPlacement(h, &p) && p.rcNormalPosition.bottom - p.rcNormalPosition.top < from / 2) {
            p.rcNormalPosition.bottom = p.rcNormalPosition.top + from;
            p.flags |= WPF_ASYNCWINDOWPLACEMENT;
            SetWindowPlacement(h, &p);
        }
    } else if (GetWindowRect(h, &r) && height(r) < from) {
        SetWindowPos(h, nullptr, 0, 0, width(r), from, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    }
    markRolled(h, 0);
}

int repairAll() {
    int n = 0;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        if (GetPropW(h, kProp)) { disarm(h, false); ++*(int*)p; }
        if (GetPropW(h, kFaded)) { fade(h, 255); ++*(int*)p; }
        if (GetPropW(h, kRolled)) { unroll(h); ++*(int*)p; }
        return TRUE;
    }, (LPARAM)&n);
    return n;
}

static int getMinAnimate() {
    ANIMATIONINFO ai = {sizeof ai};
    SystemParametersInfoW(SPI_GETANIMATION, sizeof ai, &ai, 0);
    return ai.iMinAnimate;
}

// Session only (no SPIF_UPDATEINIFILE): signing out always brings the user's setting back.
static void setMinAnimate(int on) {
    ANIMATIONINFO ai = {sizeof ai, on};
    SystemParametersInfoW(SPI_SETANIMATION, sizeof ai, &ai, 0);
}

// ---------------------------------------------------------------- taskbar button lookup (own thread)

class TaskbarLocator {
public:
    void start() { thread_ = std::thread([this] { run(); }); }
    void stop() {
        { std::lock_guard<std::mutex> l(m_); quit_ = true; }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    // Returns a ticket: the lookup is done once stamp(h) >= ticket.
    unsigned request(HWND h) {
        std::lock_guard<std::mutex> l(m_);
        if (std::find(queue_.begin(), queue_.end(), h) == queue_.end()) queue_.push_back(h);
        want_[h] = ++counter_;
        cv_.notify_all();
        return counter_;
    }
    bool get(HWND h, RECT& r, unsigned& stamp) {
        std::lock_guard<std::mutex> l(m_);
        auto it = found_.find(h);
        if (it == found_.end()) return false;
        r = it->second.first;
        stamp = it->second.second;
        return true;
    }
    void forget(HWND h) {
        std::lock_guard<std::mutex> l(m_);
        found_.erase(h);
        want_.erase(h);
    }

private:
    static std::wstring appId(HWND h) {
        std::wstring id;
        ComPtr<IPropertyStore> store;
        static const PROPERTYKEY key = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
        if (SUCCEEDED(SHGetPropertyStoreForWindow(h, IID_PPV_ARGS(&store)))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(store->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal) id = v.pwszVal;
            PropVariantClear(&v);
        }
        if (!id.empty()) return id;
        if (className(h) == L"CabinetWClass") return L"Microsoft.Windows.Explorer";
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!p) return id;
        wchar_t buf[1024];
        UINT32 n = 1024;
        DWORD m = 1024;
        if (GetApplicationUserModelId(p, &n, buf) == ERROR_SUCCESS) id = buf;
        else if (QueryFullProcessImageNameW(p, 0, buf, &m)) {
            id = buf;
            id = id.substr(id.find_last_of(L'\\'));  // "\app.exe": taskbar ids may start with a folder GUID
        }
        CloseHandle(p);
        return id;
    }

    static bool endsWithNoCase(const std::wstring& s, const std::wstring& tail) {
        return !tail.empty() && s.size() >= tail.size() &&
               CompareStringOrdinal(s.c_str() + s.size() - tail.size(), (int)tail.size(), tail.c_str(),
                                    (int)tail.size(), TRUE) == CSTR_EQUAL;
    }

    RECT locate(IUIAutomation* uia, IUIAutomationCondition* cond, IUIAutomationCacheRequest* cache, HWND h,
                const char*& how) {
        std::vector<HWND> trays;
        if (HWND t = FindWindowW(L"Shell_TrayWnd", nullptr)) trays.push_back(t);
        for (HWND t = nullptr; (t = FindWindowExW(nullptr, t, L"Shell_SecondaryTrayWnd", nullptr));) trays.push_back(t);
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        std::stable_sort(trays.begin(), trays.end(), [&](HWND a, HWND b) {
            return (MonitorFromWindow(a, MONITOR_DEFAULTTONEAREST) == mon) > (MonitorFromWindow(b, MONITOR_DEFAULTTONEAREST) == mon);
        });

        wchar_t exact[64];
        swprintf(exact, 64, L"Window: 0x%llx", (unsigned long long)(UINT_PTR)h);
        std::wstring app = appId(h);
        RECT best = {};
        int bestScore = 0;
        for (HWND tray : trays) {
            ComPtr<IUIAutomationElement> root;
            ComPtr<IUIAutomationElementArray> items;
            if (FAILED(uia->ElementFromHandle(tray, &root)) || !root) continue;
            if (FAILED(root->FindAllBuildCache(TreeScope_Descendants, cond, cache, &items)) || !items) continue;
            int n = 0;
            items->get_Length(&n);
            for (int i = 0; i < n; ++i) {
                ComPtr<IUIAutomationElement> e;
                BSTR raw = nullptr;
                RECT r = {};
                if (FAILED(items->GetElement(i, &e)) || FAILED(e->get_CachedAutomationId(&raw)) || !raw) continue;
                std::wstring id = raw;
                SysFreeString(raw);
                e->get_CachedBoundingRectangle(&r);
                if (IsRectEmpty(&r)) continue;
                int score = 0;
                if (CompareStringOrdinal(id.c_str(), -1, exact, -1, TRUE) == CSTR_EQUAL) score = 2;
                else if (id.rfind(L"Appid: ", 0) == 0 && endsWithNoCase(id, app)) score = 1;
                if (score > bestScore) { bestScore = score; best = r; }
            }
            if (bestScore == 2) break;
        }
        if (g_fixedTarget.x != LONG_MIN) {
            how = "fixed";
            return {g_fixedTarget.x - 16, g_fixedTarget.y - 16, g_fixedTarget.x + 16, g_fixedTarget.y + 16};
        }
        how = bestScore == 2 ? "exact" : bestScore == 1 ? "app" : "fallback";
        if (!bestScore) {
            // No button found: aim for the middle of the taskbar, or the bottom of the screen.
            MONITORINFO mi = {sizeof mi};
            GetMonitorInfoW(mon, &mi);
            best = mi.rcMonitor;
            best.top = best.bottom - 48;
            if (!trays.empty() && MonitorFromWindow(trays[0], MONITOR_DEFAULTTONEAREST) == mon) GetWindowRect(trays[0], &best);
            LONG c = (best.left + best.right) / 2;
            best.left = c - 24;
            best.right = c + 24;
        } else if (width(best) > height(best) * 8 / 5) {
            best.right = best.left + height(best);  // labelled button: aim for its icon
        }
        return best;
    }

    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            ComPtr<IUIAutomation> uia;
            ComPtr<IUIAutomationCondition> cond;
            ComPtr<IUIAutomationCacheRequest> cache;
            HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia));
            if (SUCCEEDED(hr)) {
                VARIANT v;
                v.vt = VT_BSTR;
                v.bstrVal = SysAllocString(L"Taskbar.TaskListButtonAutomationPeer");
                hr = uia->CreatePropertyCondition(UIA_ClassNamePropertyId, v, &cond);
                SysFreeString(v.bstrVal);
                uia->CreateCacheRequest(&cache);
                cache->AddProperty(UIA_AutomationIdPropertyId);
                cache->AddProperty(UIA_BoundingRectanglePropertyId);
            }
            check(hr, "UI Automation");
            std::unique_lock<std::mutex> l(m_);
            while (true) {
                cv_.wait(l, [this] { return quit_ || !queue_.empty(); });
                if (quit_) break;
                HWND h = queue_.front();
                queue_.erase(queue_.begin());
                unsigned stamp = want_[h];
                l.unlock();
                double t = nowMs();
                const char* how = "none";
                RECT r = {};
                bool ok = IsWindow(h) && uia && cond;
                if (ok) r = locate(uia.Get(), cond.Get(), cache.Get(), h, how);
                if (ok) logf("target %p: %s [%ld,%ld %ldx%ld] in %.1f ms", (void*)h, how, r.left, r.top, width(r), height(r), nowMs() - t);
                l.lock();
                if (ok) found_[h] = {r, stamp};
            }
        }
        CoUninitialize();
    }

    std::thread thread_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<HWND> queue_;
    std::map<HWND, unsigned> want_;
    std::map<HWND, std::pair<RECT, unsigned>> found_;
    unsigned counter_ = 0;
    bool quit_ = false;
};

// ---------------------------------------------------------------- graphics

class Renderer {
public:
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    struct Item {
        ID3D11ShaderResourceView* srv;
        RECT win, tgt;
        double p = 0;
        Mode mode = MODE_GENIE;
        double time = 0;
        float seed = 0, opacity = 1, shadow = 1;
        float turned = 0;                   // paper plane: 1 = flying away from the taskbar
        float k[4] = {};                    // the effect's own settings
        float tint[2] = {1, 1};
        const float (*nodes)[2] = nullptr;  // wobble: 4 x 4 control points, in screen pixels
        std::array<std::array<float, 3>, 4> quad = {};  // cover: the corners in space, as x * w, y * w, w
    };

    bool init(HINSTANCE inst) {
        // Compiling the shaders takes most of the time Wompiz needs to start, so it is done alongside the rest.
        struct Compiled { HRESULT hr; ComPtr<ID3DBlob> code, err; };
        auto compile = [](const char* entry, const char* model) {
            Compiled c;
            c.hr = D3DCompile(kShader, sizeof kShader - 1, "wompiz", nullptr, nullptr, entry, model,
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &c.code, &c.err);
            return c;
        };
        auto vsJob = std::async(std::launch::async, compile, "vs", "vs_5_0");
        auto psJob = std::async(std::launch::async, compile, "ps", "ps_5_0");

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        if (!check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, want, 2, D3D11_SDK_VERSION, &dev,
                                     nullptr, &ctx), "D3D11CreateDevice")) return false;
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);  // capture uses the device on its own thread

        Compiled v = vsJob.get(), p = psJob.get();
        for (auto* c : {&v, &p}) {
            if (FAILED(c->hr) && c->err) logf("%s", (const char*)c->err->GetBufferPointer());
            if (!check(c->hr, "D3DCompile")) return false;
        }
        dev->CreateVertexShader(v.code->GetBufferPointer(), v.code->GetBufferSize(), nullptr, &vs_);
        dev->CreatePixelShader(p.code->GetBufferPointer(), p.code->GetBufferSize(), nullptr, &ps_);

        D3D11_BUFFER_DESC bd = {sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        dev->CreateBuffer(&bd, nullptr, &cb_);
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = 8;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&sd, &smp_);
        D3D11_BLEND_DESC bl = {};
        bl.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                              D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
        dev->CreateBlendState(&bl, &blend_);
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        dev->CreateRasterizerState(&rd, &raster_);

        dev.As(&dxgi_);
        dxgi_->SetGPUThreadPriority(7);  // keep animating while the restored app is busy repainting
        ComPtr<IDXGIAdapter> adapter;
        dxgi_->GetAdapter(&adapter);
        adapter->GetParent(IID_PPV_ARGS(&factory_));
        ComPtr<IDXGIDevice1> dxgi1;
        if (SUCCEEDED(dev.As(&dxgi1))) dxgi1->SetMaximumFrameLatency(1);
        inst_ = inst;
        return check(DCompositionCreateDevice(dxgi_.Get(), IID_PPV_ARGS(&dcomp_)), "DirectComposition") && build();
    }

    bool displayChanged() {
        std::vector<RECT> now = monitors();
        bool same = now.size() == surfaces_.size();
        for (size_t i = 0; same && i < now.size(); ++i) same = EqualRect(&now[i], &surfaces_[i].rc);
        return same || build();
    }

    // Draws one frame. Each monitor has its own overlay, and only those with something on them are touched.
    bool frame(const std::vector<Item>& items) {
        bool synced = false;
        for (auto& s : surfaces_) {
            bool busy = false;
            for (auto& i : items) busy |= touches(s, i);
            if (!busy && !s.dirty) continue;
            begin(s);
            for (auto& i : items)
                if (touches(s, i)) draw(s, i);
            ID3D11ShaderResourceView* none = nullptr;
            ctx->PSSetShaderResources(0, 1, &none);
            // The first frame goes out at once: every moment it is late, the window is simply missing.
            bool wait = busy && s.dirty && !synced;
            double t0 = nowMs();
            HRESULT hr = s.swap->Present(wait ? 1 : 0, 0);
            double t1 = nowMs();
            synced |= wait;
            s.dirty = busy;
            if (busy) show(s);
            g_worst.present = std::max(g_worst.present, t1 - t0);
            g_worst.zorder = std::max(g_worst.zorder, nowMs() - t1);
            if (!check(hr, "Present")) return false;
        }
        return true;
    }

    // An overlay that is already on screen (but empty) can start an animation a frame sooner.
    void warm(bool on) {
        for (auto& s : surfaces_) {
            if (on) show(s);
            else if (s.shown && !s.dirty) {
                ShowWindow(s.hwnd, SW_HIDE);
                s.shown = false;
            }
        }
    }

    float scaleAt(const RECT& screen) const {
        for (auto& s : surfaces_)
            if (EqualRect(&s.rc, &screen)) return GetDpiForWindow(s.hwnd) / 96.f;
        return 1;
    }

    std::vector<RECT> screens() const {
        std::vector<RECT> v;
        for (auto& s : surfaces_) v.push_back(s.rc);
        return v;
    }

    // Normally the overlays let the mouse through to what is below them.
    void clickable(const RECT& screen, bool on) {
        for (auto& s : surfaces_) {
            if (!EqualRect(&s.rc, &screen)) continue;
            LONG_PTR ex = GetWindowLongPtrW(s.hwnd, GWL_EXSTYLE);
            SetWindowLongPtrW(s.hwnd, GWL_EXSTYLE, on ? ex & ~(LONG_PTR)WS_EX_TRANSPARENT : ex | WS_EX_TRANSPARENT);
        }
    }

    // Minimizing activates another window; an always-on-top one would land above the overlay.
    void raise() {
        for (auto& s : surfaces_)
            if (s.shown) SetWindowPos(s.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

private:
    struct Surface {
        RECT rc = {};
        HWND hwnd = nullptr;
        ComPtr<IDXGISwapChain1> swap;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<IDCompositionTarget> target;
        ComPtr<IDCompositionVisual> visual;
        bool shown = false;
        bool dirty = false;  // has something drawn on it
    };

    static std::vector<RECT> monitors() {
        std::vector<RECT> v;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT r, LPARAM p) -> BOOL {
            ((std::vector<RECT>*)p)->push_back(*r);
            return TRUE;
        }, (LPARAM)&v);
        return v;
    }

    bool build() {
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        for (auto& s : surfaces_) DestroyWindow(s.hwnd);
        surfaces_.clear();
        for (const RECT& r : monitors()) {
            Surface s;
            s.rc = r;
            s.hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                                         WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                     kOverlayClass, L"Wompiz overlay", WS_POPUP, r.left, r.top, width(r), height(r),
                                     nullptr, nullptr, inst_, nullptr);
            if (!s.hwnd) return check(HRESULT_FROM_WIN32(GetLastError()), "overlay window");
            SetLayeredWindowAttributes(s.hwnd, 0, 255, LWA_ALPHA);
            DXGI_SWAP_CHAIN_DESC1 sc = {};
            sc.Width = width(r);
            sc.Height = height(r);
            sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sc.SampleDesc.Count = 1;
            sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc.BufferCount = 2;
            sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            ComPtr<ID3D11Texture2D> bb;
            if (!check(factory_->CreateSwapChainForComposition(dev.Get(), &sc, nullptr, &s.swap), "swap chain") ||
                !check(s.swap->GetBuffer(0, IID_PPV_ARGS(&bb)), "back buffer") ||
                !check(dev->CreateRenderTargetView(bb.Get(), nullptr, &s.rtv), "render target") ||
                !check(dcomp_->CreateTargetForHwnd(s.hwnd, TRUE, &s.target), "composition target") ||
                !check(dcomp_->CreateVisual(&s.visual), "composition visual")) return false;
            s.visual->SetContent(s.swap.Get());
            s.target->SetRoot(s.visual.Get());
            begin(s);
            s.swap->Present(0, 0);  // start out empty
            surfaces_.push_back(s);
        }
        return check(dcomp_->Commit(), "DirectComposition commit");
    }

    static bool touches(const Surface& s, const Item& i) {
        RECT all, hit;
        if (i.mode == MODE_COVER) return IntersectRect(&hit, &i.win, &s.rc);  // win is where it can be seen
        UnionRect(&all, &i.win, &i.tgt);
        // Most effects reach some way outside the window.
        if (i.mode == MODE_EXPLODE || i.mode == MODE_SHATTER || i.mode == MODE_SAND || i.mode == MODE_PEEL || i.mode == MODE_GLITCH) InflateRect(&all, width(all) * 2, height(all) * 2);
        else if (i.mode == MODE_WOBBLE) InflateRect(&all, 84 * (int)GetDpiForWindow(s.hwnd) / 96, 84 * (int)GetDpiForWindow(s.hwnd) / 96);
        else if (i.mode != MODE_GENIE) InflateRect(&all, width(all) / 2 + 300, height(all) / 2 + 500);
        return IntersectRect(&hit, &all, &s.rc);
    }

    static void show(Surface& s) {
        if (s.shown) return;
        SetWindowPos(s.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        s.shown = true;
    }

    void begin(Surface& s) {
        const float clear[4] = {};
        ctx->ClearRenderTargetView(s.rtv.Get(), clear);
        ctx->OMSetRenderTargets(1, s.rtv.GetAddressOf(), nullptr);
        ctx->OMSetBlendState(blend_.Get(), nullptr, ~0u);
        ctx->RSSetState(raster_.Get());
        D3D11_VIEWPORT vp = {0, 0, (float)width(s.rc), (float)height(s.rc), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_.Get(), nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
        ctx->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
        ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());
    }

    void draw(Surface& s, const Item& i) {
        LONG ox = s.rc.left, oy = s.rc.top;
        Constants c = {};
        c.win[0] = float(i.win.left - ox);
        c.win[1] = float(i.win.top - oy);
        c.win[2] = float(i.win.right - ox);
        c.win[3] = float(i.win.bottom - oy);
        c.tgt[0] = float(i.tgt.left - ox);
        c.tgt[1] = float(i.tgt.top - oy);
        c.tgt[2] = float(i.tgt.right - ox);
        c.tgt[3] = float(i.tgt.bottom - oy);
        c.view[0] = (float)width(s.rc);
        c.view[1] = (float)height(s.rc);
        c.progress = (float)i.p;
        auto fade = [&](double from) { return (float)std::clamp((1.0 - i.p) / (1 - from), 0.0, 1.0); };
        c.opacity = i.opacity;
        std::copy(i.k, i.k + 4, c.k);
        std::copy(i.tint, i.tint + 2, c.tint);
        int cols = 8, rows = 96, across = (int)i.k[0];
        auto square = [&] { return std::max(1, (int)std::lround(across * height(i.win) / (double)std::max<LONG>(1, width(i.win)))); };
        switch (i.mode) {
            case MODE_ZOOM: case MODE_SPIN: case MODE_FLIP: case MODE_SWIRL: case MODE_DREAM: case MODE_GLIDE:
            case MODE_BOUNCE: case MODE_HELIX:
                c.opacity *= fade(i.k[0]);
                if (i.mode == MODE_SWIRL) cols = rows = 64;
                if (i.mode == MODE_HELIX) rows = 240;
                break;
            case MODE_WOBBLE: cols = rows = 32; break;
            case MODE_BURN: case MODE_BEAM: case MODE_TV: case MODE_PIXELATE: case MODE_RAIN: break;
            case MODE_MELT: case MODE_HOLE: case MODE_GLITCH: case MODE_COVER: cols = rows = 1; break;
            case MODE_SHATTER: cols = across; rows = std::max(3, across / 2); break;
            case MODE_SAND: {
                // Grains get larger in a very large window, so that there are never too many to draw in time.
                double grain = std::max(i.k[0] * (double)GetDpiForWindow(s.hwnd) / 96, std::sqrt(width(i.win) * (double)height(i.win) / 150000));
                cols = std::max(1, (int)std::ceil(width(i.win) / grain));
                rows = std::max(1, (int)std::ceil(height(i.win) / grain));
                break;
            }
            case MODE_PEEL: cols = 1; rows = 400; c.opacity *= fade(0.7); break;
            case MODE_PLANE: cols = rows = 96; break;
            case MODE_RIBBONS: cols = across; rows = 48; break;
            case MODE_BLINDS: cols = 1; rows = across; break;
            case MODE_SHRED: cols = across; rows = 64; break;
            case MODE_EXPLODE: cols = across; rows = square(); c.opacity *= fade(0.5); break;
            case MODE_DOMINO: cols = across; rows = square(); break;
            case MODE_FOLD: rows = across * 8; c.opacity *= fade(0.8); break;
            case MODE_ROLL: rows = 320; cols = 1; c.opacity *= fade(0.85); break;
            default: c.opacity *= fade(0.92);
        }
        c.grid[0] = cols;
        c.grid[1] = rows;
        c.mode = i.mode;
        c.time = (float)i.time;
        c.seed = i.seed;
        c.unit = GetDpiForWindow(s.hwnd) / 96.f;
        c.shadow = i.shadow;
        c.turned = i.turned;
        for (int k = 0; i.nodes && k < 16; ++k) {
            c.node[k][0] = i.nodes[k][0] - ox;
            c.node[k][1] = i.nodes[k][1] - oy;
        }
        for (int k = 0; i.mode == MODE_COVER && k < 4; ++k) {
            c.node[k][0] = i.quad[k][0] - ox * i.quad[k][2];
            c.node[k][1] = i.quad[k][1] - oy * i.quad[k][2];
            c.node[k][2] = i.quad[k][2];
        }
        ctx->UpdateSubresource(cb_.Get(), 0, nullptr, &c, 0, 0);
        ctx->PSSetShaderResources(0, 1, &i.srv);
        ctx->Draw(c.grid[0] * c.grid[1] * 6, 0);
    }

    HINSTANCE inst_ = nullptr;
    std::vector<Surface> surfaces_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11SamplerState> smp_;
    ComPtr<ID3D11BlendState> blend_;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<IDXGIDevice> dxgi_;
    ComPtr<IDXGIFactory2> factory_;
    ComPtr<IDCompositionDevice> dcomp_;
};

// ---------------------------------------------------------------- window capture

template <class T>
static HRESULT factoryFor(const wchar_t* name, T** out) {
    HSTRING_HEADER hdr;
    HSTRING s;
    HRESULT hr = WindowsCreateStringReference(name, (UINT32)wcslen(name), &hdr, &s);
    return FAILED(hr) ? hr : RoGetActivationFactory(s, __uuidof(T), (void**)out);
}

struct Snapshot {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    SIZE size = {};
    RECT rect = {};
    double used = 0;
    unsigned version = 0;  // goes up with every new image
    bool shown = false;    // on screen when last seen, so that closing it should be animated
    int style = 0;         // the effect it was last minimized with
};

class Capture {
public:
    HWND hwnd = nullptr;

    bool init(ID3D11Device* dev) {
        ComPtr<IDXGIDevice> dxgi;
        dev->QueryInterface(IID_PPV_ARGS(&dxgi));
        ComPtr<IInspectable> insp;
        return check(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), &insp), "WinRT device") &&
               check(insp.As(&device_), "IDirect3DDevice") &&
               check(factoryFor(L"Windows.Graphics.Capture.GraphicsCaptureItem", interop_.GetAddressOf()), "capture interop") &&
               check(factoryFor(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool", pools_.GetAddressOf()), "frame pools");
    }

    bool start(HWND h) {
        stop();
        ComPtr<WGC::IGraphicsCaptureItem> item;
        if (!check(interop_->CreateForWindow(h, __uuidof(WGC::IGraphicsCaptureItem), (void**)item.GetAddressOf()), "CreateForWindow")) return false;
        item->get_Size(&poolSize_);
        if (poolSize_.Width < 1 || poolSize_.Height < 1) return false;
        if (!check(pools_->CreateFreeThreaded(device_.Get(), WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, poolSize_, &pool_), "CreateFreeThreaded") ||
            !check(pool_->CreateCaptureSession(item.Get(), &session_), "CreateCaptureSession")) { stop(); return false; }
        ComPtr<WGC::IGraphicsCaptureSession2> s2;
        ComPtr<WGC::IGraphicsCaptureSession3> s3;
        if (SUCCEEDED(session_.As(&s2))) s2->put_IsCursorCaptureEnabled(FALSE);
        // Without this Windows draws a yellow frame around whatever is being captured.
        if (FAILED(session_.As(&s3)) || !check(s3->put_IsBorderRequired(FALSE), "borderless capture")) { stop(); return false; }
        if (!check(session_->StartCapture(), "StartCapture")) { stop(); return false; }
        hwnd = h;
        return true;
    }

    void stop() {
        ComPtr<WF::IClosable> c;
        if (session_ && SUCCEEDED(session_.As(&c))) c->Close();
        c.Reset();
        if (pool_ && SUCCEEDED(pool_.As(&c))) c->Close();
        session_.Reset();
        pool_.Reset();
        hwnd = nullptr;
    }

    // Copies the newest available frame, if any, into the snapshot.
    void update(ID3D11Device* dev, ID3D11DeviceContext* ctx, Snapshot& snap) {
        if (!pool_) return;
        ComPtr<WGC::IDirect3D11CaptureFrame> frame, next;
        while (SUCCEEDED(pool_->TryGetNextFrame(next.ReleaseAndGetAddressOf())) && next) {
            close(frame);
            frame = next;
        }
        if (!frame) return;
        ABI::Windows::Graphics::SizeInt32 cs = {};
        frame->get_ContentSize(&cs);
        ComPtr<WGD::Direct3D11::IDirect3DSurface> surf;
        ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        ComPtr<ID3D11Texture2D> src;
        frame->get_Surface(&surf);
        if (surf && SUCCEEDED(surf.As(&access)) && SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&src)))) {
            bool resized = cs.Width != poolSize_.Width || cs.Height != poolSize_.Height;
            if (!resized) copy(dev, ctx, src.Get(), snap, cs.Width, cs.Height);
            close(frame);
            if (resized && cs.Width > 0 && cs.Height > 0) {
                poolSize_ = cs;
                check(pool_->Recreate(device_.Get(), WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, poolSize_), "Recreate");
            }
        }
    }

private:
    static void close(ComPtr<WGC::IDirect3D11CaptureFrame>& f) {
        ComPtr<WF::IClosable> c;
        if (f && SUCCEEDED(f.As(&c))) c->Close();
        f.Reset();
    }
    static void copy(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, Snapshot& snap, int w, int h) {
        if (!snap.tex || snap.size.cx != w || snap.size.cy != h) {
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = w;
            d.Height = h;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;  // full mip chain: the image shrinks a lot
            ComPtr<ID3D11Texture2D> t;
            ComPtr<ID3D11ShaderResourceView> v;
            if (!check(dev->CreateTexture2D(&d, nullptr, &t), "snapshot texture") ||
                !check(dev->CreateShaderResourceView(t.Get(), nullptr, &v), "snapshot view")) return;
            snap.tex = t;
            snap.srv = v;
            snap.size = {w, h};
        }
        D3D11_BOX box = {0, 0, 0, (UINT)w, (UINT)h, 1};
        ctx->CopySubresourceRegion(snap.tex.Get(), 0, 0, 0, 0, src, 0, &box);
        ++snap.version;
    }

    ComPtr<WGD::Direct3D11::IDirect3DDevice> device_;
    ComPtr<IGraphicsCaptureItemInterop> interop_;
    ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> pools_;
    ComPtr<WGC::IDirect3D11CaptureFramePool> pool_;
    ComPtr<WGC::IGraphicsCaptureSession> session_;
    ABI::Windows::Graphics::SizeInt32 poolSize_ = {};
};

// ---------------------------------------------------------------- what is on screen

// Pictures of the screens, kept in graphics memory only. Windows collects changes by itself, so this costs
// next to nothing until one is asked for, and then has it at once.
class Desk {
public:
    struct Patch {
        ComPtr<ID3D11ShaderResourceView> srv;
        RECT rc;
    };

    bool on() const { return !screens_.empty(); }
    void stop() { screens_.clear(); }

    bool start(ID3D11Device* dev) {
        stop();
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        dev->QueryInterface(IID_PPV_ARGS(&dxgi));
        dxgi->GetAdapter(&adapter);
        ComPtr<IDXGIOutput> out;
        for (UINT i = 0; SUCCEEDED(adapter->EnumOutputs(i, out.ReleaseAndGetAddressOf())); ++i) {
            DXGI_OUTPUT_DESC d;
            out->GetDesc(&d);
            ComPtr<IDXGIOutput1> out1;
            Screen s;
            s.rc = d.DesktopCoordinates;
            // The picture of a rotated screen comes unrotated; windows there simply open without an effect.
            if (d.Rotation > DXGI_MODE_ROTATION_IDENTITY || FAILED(out.As(&out1))) continue;
            if (check(out1->DuplicateOutput(dev, &s.dup), "DuplicateOutput")) screens_.push_back(s);
        }
        return on();
    }

    // Takes the newest picture of each screen, keeping the one before. False if Windows has ended it, as it
    // does for a change of resolution or the secure desktop.
    bool look(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
        for (auto& s : screens_) {
            DXGI_OUTDUPL_FRAME_INFO info;
            ComPtr<IDXGIResource> res;
            HRESULT hr = s.dup->AcquireNextFrame(0, &info, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                s.pic[s.cur].seen = nowMs();
                continue;
            }
            if (FAILED(hr)) { stop(); return false; }
            ComPtr<ID3D11Texture2D> src;
            if ((info.LastPresentTime.QuadPart || !s.pic[s.cur].tex) && SUCCEEDED(res.As(&src))) {
                Pic& p = s.pic[s.cur ^ 1];
                if (!p.tex) {
                    D3D11_TEXTURE2D_DESC d;
                    src->GetDesc(&d);
                    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    d.MiscFlags = 0;
                    d.Usage = D3D11_USAGE_DEFAULT;
                    d.CPUAccessFlags = 0;
                    dev->CreateTexture2D(&d, nullptr, &p.tex);
                }
                if (p.tex) {
                    ctx->CopyResource(p.tex.Get(), src.Get());
                    LARGE_INTEGER f;
                    QueryPerformanceFrequency(&f);
                    p.drawn = info.LastPresentTime.QuadPart * 1000.0 / f.QuadPart;
                    s.cur ^= 1;
                }
            }
            s.pic[s.cur].seen = nowMs();
            s.dup->ReleaseFrame();
        }
        return true;
    }

    // Whether the pictures are at most this old, in ms.
    bool fresh(double age) const {
        double t = nowMs();
        return std::all_of(screens_.begin(), screens_.end(), [&](auto& s) { return t - s.pic[s.cur].seen <= age; });
    }

    // Cuts an area out of the pictures, as it was before a moment if that is known. False if part of it is missing.
    bool cut(ID3D11Device* dev, ID3D11DeviceContext* ctx, const RECT& area, double before, std::vector<Patch>& out) {
        out.clear();
        for (auto& s : screens_) {
            Patch patch;
            if (!IntersectRect(&patch.rc, &area, &s.rc)) continue;
            const Pic &now = s.pic[s.cur], &last = s.pic[s.cur ^ 1];
            const Pic& p = now.drawn < before || !last.tex || last.seen < before - 50 ? now : last;
            if (!p.tex) return false;
            D3D11_TEXTURE2D_DESC d;
            p.tex->GetDesc(&d);
            D3D11_BOX box = {UINT(patch.rc.left - s.rc.left), UINT(patch.rc.top - s.rc.top), 0,
                             UINT(patch.rc.right - s.rc.left), UINT(patch.rc.bottom - s.rc.top), 1};
            if (box.right > d.Width || box.bottom > d.Height) return false;
            d.Width = width(patch.rc);
            d.Height = height(patch.rc);
            ComPtr<ID3D11Texture2D> t;
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &t)) || FAILED(dev->CreateShaderResourceView(t.Get(), nullptr, &patch.srv))) return false;
            ctx->CopySubresourceRegion(t.Get(), 0, 0, 0, 0, p.tex.Get(), 0, &box);
            out.push_back(patch);
        }
        return !out.empty();
    }

private:
    struct Pic {
        ComPtr<ID3D11Texture2D> tex;
        double drawn = 0, seen = 0;  // when it went on screen, and when it was last known to be still there
    };
    struct Screen {
        RECT rc = {};
        ComPtr<IDXGIOutputDuplication> dup;
        Pic pic[2];
        int cur = 0;
    };
    std::vector<Screen> screens_;
};

// ---------------------------------------------------------------- pictures for Alt+Tab

// Names, icons, and images of windows that have none or an old one. Each takes its time, so another thread makes them.
struct Pictures {
    struct Want {
        HWND h;
        bool image, missing;  // whether it can be captured; whether there is nothing to show for it yet
        SIZE blank;
        int widest;           // room for its name
        float unit;           // the scale of its monitor
    };
    struct Got {
        HWND h;
        ComPtr<ID3D11ShaderResourceView> name, blank;
        SIZE nameSize = {}, blankSize = {};
        Snapshot image;
    };
    std::atomic<bool> cancelled{false};
    std::mutex m;
    std::vector<Got> got;
};

static ComPtr<ID3D11ShaderResourceView> texture(ID3D11Device* dev, const Picture& p) {
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = p.w;
    d.Height = p.h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {p.pixels.data(), UINT(p.w * 4), 0};
    ComPtr<ID3D11Texture2D> t;
    ComPtr<ID3D11ShaderResourceView> v;
    if (check(dev->CreateTexture2D(&d, &data, &t), "picture")) dev->CreateShaderResourceView(t.Get(), nullptr, &v);
    return v;
}

static void makePictures(std::shared_ptr<Pictures> job, std::vector<Pictures::Want> wants,
                         ComPtr<ID3D11Device> dev, ComPtr<ID3D11DeviceContext> ctx, DWORD engine) {
    auto deliver = [&](Pictures::Got g) {
        { std::lock_guard<std::mutex> l(job->m); job->got.push_back(std::move(g)); }
        PostThreadMessageW(engine, WM_SWITCHKEY, SWITCH_PICTURES, 0);
    };
    for (auto& w : wants) {
        if (job->cancelled) return;
        Pictures::Got g = {w.h};
        Picture p = namePicture(w.h, w.unit, w.widest);
        g.name = texture(dev.Get(), p);
        g.nameSize = {p.w, p.h};
        if (w.missing) {
            p = blankPicture(w.h, w.unit, w.blank.cx, w.blank.cy);
            g.blank = texture(dev.Get(), p);
            g.blankSize = {p.w, p.h};
        }
        deliver(std::move(g));
    }
    Capture cap;
    if (!cap.init(dev.Get())) return;
    for (bool missing : {true, false})
        for (auto& w : wants) {
            if (job->cancelled) return;
            if (!w.image || w.missing != missing || IsIconic(w.h) || GetPropW(w.h, kProp) || !cap.start(w.h)) continue;
            Pictures::Got g = {w.h};
            for (double t = nowMs(); !g.image.srv && !job->cancelled && nowMs() - t < 400;) {
                Sleep(4);
                cap.update(dev.Get(), ctx.Get(), g.image);
            }
            cap.stop();
            if (g.image.srv) deliver(std::move(g));
        }
}

// ---------------------------------------------------------------- the app

struct Anim {
    HWND h;
    int dir;               // +1 minimizing, -1 restoring
    double p;              // 0 = window, 1 = taskbar
    double last = 0;
    RECT win = {}, tgt = {};
    ComPtr<ID3D11ShaderResourceView> srv;
    bool waiting = false;  // restoring, but Windows has not put the window back yet
    unsigned ticket = 0;
    double since = 0;
    bool mips = false;
    double handover = 0;   // when the real window was shown again; the image covers it a little longer
    int frames = 0;
    double worst = 0;
    double forgiven = 0;
    double turned = 0;     // paper plane: 0 = nose towards the taskbar, 1 = away from it
    Tuning tune;
};

// A window that has closed; only its last image is left.
struct Ghost {
    HWND h;
    ComPtr<ID3D11ShaderResourceView> srv;
    RECT win;
    Tuning tune;
    float seed;
    double p = 0, last = 0, begun = 0, worst = 0;
    int frames = 0;
};

// Hides a window from another thread, because that waits until the window's program answers.
struct Hiding {
    enum { WAITING, HIDDEN, REFUSED };
    std::atomic<int> state{WAITING};
    std::atomic<bool> cancelled{false};
};

// A window that is opening.
struct Entrance {
    HWND h;
    double since;                      // when it was created or, if that went unseen, shown
    double shown = 0, hidden = 0, begun = 0, handover = 0, last = 0, worst = 0;
    RECT at = {};                      // where it was when it was covered
    std::vector<Desk::Patch> before;   // what was on screen there
    std::shared_ptr<Hiding> hiding;
    Tuning tune;
    double p = 1;
    float seed = 0;
    unsigned version = 0;
    int frames = 0;
};

// A window that Windows counts as shown but still keeps off the screen, as it does with Store apps that are starting.
struct Veiled {
    HWND h;
    double since;
    std::shared_ptr<Hiding> hiding;
};

// A window that was let go while it moved fast glides on, slows down, and bounces off the edges of the desktop.
struct Flight {
    struct Screen { RECT rc, work; float scale; };
    std::vector<Screen> screens;
    float pos[2], size[2], v[2];  // left and top, and pixels per millisecond
    float slide, bounce;          // how long the speed lasts, in ms; how much of it is left after a bounce
    float unit;                   // pixels in 1/96 inch
    RECT border = {};             // from its visible corner to its real one, and its real size
    bool pulled[2] = {};          // being eased back onto the screen
    double since = 0;

    static float low(const RECT& r, int axis) { return (float)(axis ? r.top : r.left); }
    static float high(const RECT& r, int axis) { return (float)(axis ? r.bottom : r.right); }
    RECT at() const {
        LONG x = std::lround(pos[0]), y = std::lround(pos[1]);
        return {x, y, x + (LONG)size[0], y + (LONG)size[1]};
    }
    float overlap(const RECT& r, int axis) const { return std::min(pos[axis] + size[axis], high(r, axis)) - std::max(pos[axis], low(r, axis)); }

    // How far it can go from one monitor, on to the next ones too. A taskbar in between is in the way, and so is another
    // scale, as the window would change size there. `side`: -1 = left or up, 1 = right or down.
    float reach(const Screen* s, int axis, int side) const {
        int across = 1 - axis;
        float from = std::max(pos[across], low(s->rc, across)), to = std::min(pos[across] + size[across], high(s->rc, across));
        auto edge = [&](const RECT& r, int which) { return which > 0 ? high(r, axis) : low(r, axis); };
        for (size_t n = 0; n < screens.size(); ++n) {  // at most once each
            const Screen* next = nullptr;
            for (auto& o : screens)
                if (o.scale == s->scale && edge(o.rc, -side) == edge(s->rc, side) && edge(s->work, side) == edge(s->rc, side) &&
                    edge(o.work, -side) == edge(o.rc, -side) && low(o.rc, across) <= from && high(o.rc, across) >= to) next = &o;
            if (!next) break;
            s = next;
        }
        return edge(s->work, side);
    }

    // Between which values its left (or top) edge can be. False if it does not fit.
    bool room(int axis, float& lo, float& hi) const {
        const Screen* most = &screens[0];
        float best = 0;
        lo = -1e9f, hi = 1e9f;
        for (auto& s : screens) {
            float w = overlap(s.rc, 0), h = overlap(s.rc, 1);
            if (w <= 0 || h <= 0) continue;
            if (w * h > best) best = w * h, most = &s;
            lo = std::max(lo, reach(&s, axis, -1));
            hi = std::min(hi, reach(&s, axis, 1));
        }
        if (!best || hi - lo < size[axis]) lo = low(most->work, axis), hi = high(most->work, axis);
        hi -= size[axis];
        return hi >= lo;
    }

    // False once it has come to rest.
    bool step(double ms) {
        bool outside = false;
        int n = std::max(1, (int)std::ceil(std::min(ms, 50.0) / 4));
        float t = (float)std::min(ms, 50.0) / n;
        while (n--) {
            float speed = std::hypot(v[0], v[1]);
            float left = speed > 0 ? std::max(0.f, speed * std::exp(-t / slide) - 0.0004f * unit * t) / speed : 0;
            outside = false;
            for (int a : {0, 1}) {
                float lo, hi;
                v[a] *= left;
                if (!room(a, lo, hi)) { v[a] = 0; continue; }
                float edge = std::clamp(pos[a], lo, hi), off = pos[a] - edge;
                if (std::abs(off) > 0.5f) {  // it was let go partly off the screen: ease it back, unless it comes by itself
                    const float pull = 0.012f, least = 0.06f * unit, in = off > 0 ? -1 : 1;
                    if (v[a] * in < 0.2f * unit) pulled[a] = true;
                    if (pulled[a]) {
                        v[a] -= (off * pull * pull + 2 * pull * v[a]) * t;
                        if (std::abs(off) < 8 * unit && std::abs(v[a]) < least) v[a] = in * least;  // or the end would take forever
                    }
                    pos[a] += v[a] * t;
                    if (pulled[a] && (pos[a] - edge) * in >= 0) pos[a] = edge, v[a] = 0;
                    outside = true;
                    continue;
                }
                pulled[a] = false;
                pos[a] += v[a] * t;
                edge = std::clamp(pos[a], lo, hi);
                if (pos[a] == edge) continue;
                pos[a] = edge;
                v[a] = std::abs(v[a]) * bounce > 0.15f * unit ? -v[a] * bounce : 0;
            }
        }
        return outside || std::hypot(v[0], v[1]) > 0.03f * unit;
    }
};

// Sixteen weights in a 4 x 4 grid, joined by springs, with the one nearest the pointer pinned to the
// window. The window's image is stretched over them as a smooth surface. This is Compiz's model, and
// the middle strength uses its default stiffness, friction and mass.
struct Wobble {
    HWND h;
    ComPtr<ID3D11ShaderResourceView> srv;
    RECT at;                 // where the real window is
    float x[16][2], v[16][2] = {};
    int pin = 0;
    float off[2] = {};       // how far the pinned weight still is from its place, after being grabbed again
    float stiff, friction, see, shade;  // see: how see-through it gets while dragged; shade: strength of its shadow
    float seen = 0;
    bool held = true;        // still being dragged
    float slide = 0, bounce = 0;  // for when it is thrown; no slide = it stays where it is let go
    struct Spot { double t; LONG x, y; };
    std::vector<Spot> trail; // where it has been in the last moments
    std::optional<Flight> flight;
    double landed = 0;       // the flight is over, but the real window may still be on its way
    RECT sent = {};          // where the real window was told to go, and when
    double sentAt = 0;
    float real = 0;          // how much of it can be seen again, once the image has come to rest
    double last = 0, handover = 0, back = 0, leaving = 0, worst = 0;  // back: when it was all there again; leaving: when the image began to fade
    int frames = 0;

    float home(int i, int axis) const {
        return axis ? at.top + (at.bottom - at.top) * (i / 4) / 3.f : at.left + (at.right - at.left) * (i % 4) / 3.f;
    }
    void rest() {
        for (int i = 0; i < 16; ++i)
            for (int a : {0, 1}) { x[i][a] = home(i, a); v[i][a] = 0; }
    }
    void grab(POINT p) {
        float best = 1e30f;
        for (int i = 0; i < 16; ++i) {
            float dx = home(i, 0) - p.x, dy = home(i, 1) - p.y, d = dx * dx + dy * dy;
            if (d < best) { best = d; pin = i; }
        }
        for (int a : {0, 1}) off[a] = x[pin][a] - home(pin, a);
        held = true;
        trail.clear();
        flight.reset();
        landed = 0;
    }
    void track(double t) {
        // Nothing is drawn while it is held still, so then it was there until just now.
        if (!trail.empty() && t - trail.back().t > 30) trail.push_back({t - 10, trail.back().x, trail.back().y});
        trail.push_back({t, at.left, at.top});
        while (trail.size() > 2 && t - trail[1].t > 60) trail.erase(trail.begin());
    }
    // How fast it has been going, in pixels per millisecond.
    void speed(double t, const RECT& now, float (&v)[2]) const {
        v[0] = v[1] = 0;
        const Spot* s = nullptr;
        for (auto& e : trail)
            if (!s || t - e.t >= 50) s = &e;
        if (!s || t - s->t < 8) return;
        v[0] = (float)((now.left - s->x) / (t - s->t));
        v[1] = (float)((now.top - s->y) / (t - s->t));
    }
    // Largest distance from rest, or speed, of any weight.
    float unrest() const {
        float m = 0;
        for (int i = 0; i < 16; ++i)
            for (int a : {0, 1}) m = std::max({m, std::abs(x[i][a] - home(i, a)), std::abs(v[i][a]) * 4});
        return m;
    }
    void step(double ms) {
        const float mass = 15;
        float units = (float)std::min(ms, 50.0) / 15;  // Compiz's time step
        int n = std::max(1, (int)std::ceil(units * 8));
        float t = units / n;
        while (n--) {
            float f[16][2] = {};
            auto spring = [&](int a, int b) {
                for (int c : {0, 1}) {
                    float d = stiff * 0.5f * ((x[b][c] - x[a][c]) - (home(b, c) - home(a, c)));
                    f[a][c] += d;
                    f[b][c] -= d;
                }
            };
            for (int i = 0; i < 16; ++i) {
                if (i % 4 < 3) spring(i, i + 1);
                if (i < 12) spring(i, i + 4);
            }
            for (int i = 0; i < 16; ++i)
                for (int c : {0, 1}) {
                    if (i == pin) {
                        off[c] *= std::exp(-t * 0.6f);
                        x[i][c] = home(i, c) + off[c];
                        v[i][c] = 0;
                        continue;
                    }
                    v[i][c] += (f[i][c] - friction * v[i][c]) / mass * t;
                    // A violent shake should not tear the window across the whole screen.
                    float room = 0.6f * (c ? at.bottom - at.top : at.right - at.left);
                    x[i][c] = std::clamp(x[i][c] + v[i][c] * t, home(i, c) - room, home(i, c) + room);
                }
        }
    }
};

// Alt+Tab, in one of four ways. Cover Flow: the windows stand in a row, turned towards the middle, where the selected
// one faces you. Ring: they stand in a circle, and the selected one is nearest. Flip 3D: they stand behind each other,
// and the one in front flies past you to the back. Expose (`grid`): they shrink until all of them fit on the screen side by side, each on its own monitor.
struct Flow {
    struct Box { float x = 0, y = 0, w = 0, h = 0; };  // the middle, and the size
    struct Card {
        HWND h;
        RECT place = {};    // where it is on screen
        bool here = false;  // it can be seen there, so it sets out from there
        SIZE full = {};     // how large it is, also if there is no image of it yet
        ComPtr<ID3D11ShaderResourceView> name, blank;
        SIZE nameSize = {}, blankSize = {};
        unsigned mips = 0;  // the version of its image that these were made for
        Box to, now;        // its place in the grid, and how far it has come if that changed
        int row = 0;
        int screen = 0;     // which of the screens that is on
        float lit = 0;      // 1 = selected
    };
    struct Screen { RECT rc; float unit; };
    std::vector<Card> cards;
    std::vector<Screen> screens;  // what it takes up: every monitor for the grid, or else one
    bool grid = false;
    Box mark;               // the outline around the selected window
    POINT mouse = {};       // where the pointer was to begin with
    std::shared_ptr<Pictures> pictures;
    RECT screen = {};       // the monitor of the active window, and its scale
    float unit = 1;
    Tuning tune;
    double since = 0, begun = 0, last = 0, checked = 0, altSeen = 0;
    double open = 0;                // 0 = every window in its place, 1 = all in the row
    double at = 0, speed = 0;       // which card is in front, on the way to `goal`
    int goal = 0;                   // goes on counting past the last card
    bool active = false;            // the first card is the active window
    bool still = false;             // nothing to draw until something changes
    bool idle = false;              // nothing moved in the last frame
    bool demo = false;
    bool corner = false;            // opened with the mouse, so it stays until something is chosen
    HWND front = nullptr;           // the active window at that time
    bool leaving = false;
    int chosen = -1;                // the card that flies to its place at the end
    HWND land = nullptr;            // its window, if that is being activated
    double left = 0, handover = 0, fading = 0;
    int wheel = 0, frames = 0;
    double worst = 0;
    std::vector<std::pair<int, std::array<POINT, 4>>> drawn;  // where the cards were last drawn, the front one last

    int count() const { return (int)cards.size(); }
    int selected() const { return (goal % count() + count()) % count(); }
    // With three or more, the row is a ring that is open at the far side.
    bool ring() const { return count() > 2; }
    double farRight() const { return count() % 2 ? count() / 2.0 : count() / 2 + 0.5; }
    double offset(int i, double from) const {
        if (!ring()) return i - from;
        double lo = farRight() - count(), o = std::fmod(i - from - lo, count());
        return o + (o < 0 ? count() : 0) + lo;
    }
    void step(int by) {
        goal += by;
        if (grid || !ring()) goal = selected();
        if (grid) at = goal;
        still = false;
    }

    // Where a window stands once the switcher is open, compared to the middle of the screen. In pixels.
    struct Pose {
        float x = 0, lift = 0, away = 0, yaw = 0;
        float seen = 1, bright = 1;
        double depth = 0;  // those with more of it are drawn first
    };
    Pose pose(int i) const {
        Pose p;
        const float W = float(screen.right - screen.left), H = float(screen.bottom - screen.top), angle = tune.k[1] * 3.14159265f / 180;
        const int n = count();
        double o = offset(i, at);
        if (tune.mode == MODE_RING) {
            double turn = 2 * 3.14159265358979 * o / std::max(2, n);
            const float radius = 0.4f * W, back = (float)(1 - std::cos(turn)) / 2;  // 0 = nearest, 1 = at the far side
            p.x = radius * (float)std::sin(turn);
            p.away = 1.3f * radius * back;
            p.lift = 1.3f * radius * back * std::sin(angle);
            p.yaw = 0.5f * (float)std::sin(turn);
            p.bright = 1 - 0.45f * back;
            p.depth = back;
        } else if (tune.mode == MODE_STACK) {
            double place = std::fmod(o + 2.0 * n, n), past = n > 1 ? place - (n - 1) : 0;  // past: on its way from the front to the back
            const float gaps = (float)std::max(1, n - 1);
            p.yaw = -angle;
            p.depth = place;
            if (past > 0.5) {  // the first half of that: towards you, until it is gone
                float gone = 2 * (float)(1 - past);
                p.x = 0.12f * W + 0.1f * W * gone;
                p.away = -0.5f * H * gone;
                p.lift = -0.12f * H * gone;
                p.seen = 1 - gone;
                p.depth = -gone;
            } else {
                float d = (float)place;
                p.x = 0.12f * W - d * std::min(0.12f * W, 0.75f * W / gaps);
                p.away = d * std::min(0.32f * H, 2.2f * H / gaps);
                p.lift = d * std::min(0.13f * H, 0.95f * H / gaps);
                if (past > 0) p.seen = 1 - 2 * (float)past;
                p.bright = 1 - 0.3f * std::min(1.f, d / 6);
            }
        } else {
            float far_ = std::abs((float)o), side = o < 0 ? -1.f : 1.f, box = W * tune.k[0];
            float a = std::min(far_, 1.f), m = a * a * (3 - 2 * a);  // 0 = facing you, 1 = standing aside
            p.x = side * (m * (0.5f * box + 0.13f * W) + std::max(0.f, far_ - 1) * 0.13f * W);
            p.away = m * (0.5f * box * std::sin(angle) + 0.12f * H);
            p.yaw = side * m * angle;
            p.seen = std::clamp(7 - far_, 0.f, 1.f);
            if (ring()) p.seen *= (float)std::clamp(2 * std::min(farRight() - o, o - farRight() + n), 0.0, 1.0);
            p.bright = 1 - 0.35f * m;
            p.depth = far_;
        }
        return p;
    }
};

struct Event { DWORD id; HWND h; DWORD time; };
static std::vector<Event> g_events;
static std::function<void()> g_atOnce;  // handles what is in g_events; only set while the main loop reads its messages

static void CALLBACK onWinEvent(HWINEVENTHOOK, DWORD id, HWND h, LONG obj, LONG child, DWORD, DWORD time) {
    if ((id == EVENT_OBJECT_SHOW || id == EVENT_OBJECT_CREATE) && (!enabled(OPENING) || !h || GetAncestor(h, GA_ROOT) != h)) return;
    if (obj != OBJID_WINDOW || child != CHILDID_SELF || !h) return;
    g_events.push_back({id, h, time});
    // A window that opens brings many more messages, and by the time those are read it would be on screen.
    if ((id == EVENT_OBJECT_SHOW || id == EVENT_OBJECT_CREATE) && g_atOnce) {
        auto now = std::move(g_atOnce);
        g_atOnce = nullptr;
        now();
        g_atOnce = std::move(now);
    }
}

class App {
public:
    Renderer gfx;
    Capture cap;
    TaskbarLocator bar;
    Desk desk;
    bool lost = false;  // the graphics driver was restarted or replaced

    bool init(HINSTANCE inst) {
        if (!gfx.init(inst) || !cap.init(gfx.dev.Get())) return false;
        bar.start();
        // Snapshot what is already open, so windows animate without having been active first.
        EnumWindows([](HWND h, LPARAM p) -> BOOL {
            auto& q = *(std::vector<HWND>*)p;
            if (q.size() < 20 && !IsIconic(h) && eligible(h)) q.push_back(h);
            return TRUE;
        }, (LPARAM)&prime_);
        return true;
    }

    void shutdown() {
        watchKeys(false, false);
        stopFlow();
        if (entrance_) stopEntrance();
        for (auto& v : veiled_) v.hiding->cancelled = true;
        watchOpening(false);
        for (double t = nowMs(); g_jobs && nowMs() - t < 500;) Sleep(5);
        cap.stop();
        bar.stop();
        anims_.clear();
        ghosts_.clear();
        wobble_.reset();
        g_wobbling = nullptr;
        logf("disarmed %d window(s) on exit", repairAll());
    }

    void handleEvents() {
        std::vector<Event> ev;
        ev.swap(g_events);
        for (auto& e : ev) {
            if (e.id == EVENT_SYSTEM_FOREGROUND) {
                gfx.raise();
                used(e.h);
                // Something else came up, such as the Start menu.
                if (flow_ && flow_->corner && !flow_->leaving && GetForegroundWindow() != flow_->front) leaveFlow(false);
                if (cover_ && e.h != cover_ && GetWindow(e.h, GW_OWNER) == cover_) dropCover();  // "save changes?"
            }
            else if (e.id == EVENT_SYSTEM_MOVESIZESTART) dragStarted(e.h);
            else if (e.id == EVENT_SYSTEM_MOVESIZEEND) dragEnded(e.h);
            else if (e.id == EVENT_OBJECT_CREATE) created(e.h);
            else if (e.id == EVENT_OBJECT_SHOW) showing(e.h);
            else if (e.id == EVENT_OBJECT_HIDE || e.id == EVENT_OBJECT_DESTROY) {
                gone(e.h);
                closing(e.h);
            }
            else if (e.id == EVENT_SYSTEM_MINIMIZESTART) minimizing(e.h, e.time);
            else if (e.id == EVENT_SYSTEM_MINIMIZEEND) restoring(e.h);
        }
    }

    // Alt+Tab and the keys that go with it.
    void switchKey(SwitchKey k) {
        if (k == SWITCH_PICTURES) { takePictures(); return; }
        bool step = k == SWITCH_NEXT || k == SWITCH_PREVIOUS;
        if (step && flow_ && (flow_->leaving || flow_->demo)) {  // again, before the last one is done
            HWND was = flow_->land;
            endFlow();
            startFlow(k == SWITCH_NEXT ? 1 : -1, false, was);
        } else if (step && flow_) {
            flow_->step(k == SWITCH_NEXT ? 1 : -1);
        } else if (step) {
            startFlow(k == SWITCH_NEXT ? 1 : -1, false, nullptr);
        } else if (flow_ && !flow_->demo && !flow_->leaving) {
            if (k == SWITCH_UP || k == SWITCH_DOWN) stepTo(0, k == SWITCH_DOWN ? 1 : -1);
            else if (k == SWITCH_LEFT || k == SWITCH_RIGHT) stepTo(k == SWITCH_RIGHT ? 1 : -1, 0);
            else leaveFlow(k == SWITCH_COMMIT);
        }
    }

    // The arrow keys. In the grid they go to the window that lies that way, on the next monitor if need be. If there
    // is none, they go round on the same monitor.
    void stepTo(int dx, int dy) {
        Flow& f = *flow_;
        if (!f.grid) { f.step(dx + dy); return; }
        const int selected = f.selected();
        const Flow::Card& from = f.cards[selected];
        // The window for which `far_` is least, among those it is not negative for.
        auto nearest = [&](auto far_) {
            int best = -1;
            float least = 0;
            for (int i = 0; i < f.count(); ++i) {
                float d = i == selected ? -1 : far_(f.cards[i]);
                if (d >= 0 && (best < 0 || d < least)) best = i, least = d;
            }
            return best;
        };
        auto inRow = [&](int screen, int row) {
            return nearest([&](const Flow::Card& c) { return c.screen == screen && c.row == row ? std::abs(c.to.x - from.to.x) : -1.f; });
        };
        int rows = 0;
        for (auto& c : f.cards)
            if (c.screen == from.screen) rows = std::max(rows, c.row + 1);
        int best = -1;
        if (dx) best = nearest([&](const Flow::Card& c) { return c.screen == from.screen && c.row == from.row ? (c.to.x - from.to.x) * dx : -1.f; });
        else if (from.row + dy >= 0 && from.row + dy < rows) best = inRow(from.screen, from.row + dy);
        if (best < 0) {
            const RECT& r = f.screens[from.screen].rc;
            int next = nearest([&](const Flow::Card& c) {
                const RECT& o = f.screens[c.screen].rc;
                LONG gap = dx > 0 ? o.left - r.right : dx < 0 ? r.left - o.right : dy > 0 ? o.top - r.bottom : r.top - o.bottom;
                if (gap < 0) return -1.f;
                // First the nearest monitor, there the row at about this height, and in that the window at this end.
                float line = c.to.y + c.to.h / 2 - from.to.y - from.to.h / 2;
                return dx ? gap * 1e4f + std::abs(line) : gap * 1e4f + std::abs(c.to.x - from.to.x) / 100 + (dy > 0 ? c.row : 1000 - c.row) * 100;
            });
            if (next >= 0 && dx) {
                int screen = f.cards[next].screen, row = f.cards[next].row;
                next = nearest([&](const Flow::Card& c) { return c.screen == screen && c.row == row ? (c.to.x - from.to.x) * dx : -1.f; });
            }
            best = next;
        }
        if (best < 0 && dy && rows > 1) best = inRow(from.screen, (from.row + dy + rows) % rows);
        for (int i = 1; best < 0 && i < f.count(); ++i) {  // in reading order
            int k = (selected + i * (dx + dy) + f.count() * f.count()) % f.count();
            if (f.cards[k].screen == from.screen) best = k;
        }
        if (best >= 0) f.step(best - f.goal);
    }

    // The window at a point of the screen, or -1.
    static int cardAt(const Flow& f, POINT p) {
        for (auto c = f.drawn.rbegin(); c != f.drawn.rend(); ++c) {
            auto& q = c->second;  // clockwise
            bool in = true;
            for (int i = 0; i < 4; ++i) {
                POINT a = q[i], b = q[(i + 1) % 4];
                in &= (LONGLONG)(b.x - a.x) * (p.y - a.y) - (LONGLONG)(b.y - a.y) * (p.x - a.x) >= 0;
            }
            if (in) return c->first;
        }
        return -1;
    }

    // The mouse, which only comes here while the switcher is up.
    void switchMouse(const MSG& m) {
        if (!flow_ || flow_->leaving || flow_->demo || !flow_->begun) return;
        Flow& f = *flow_;
        if (m.message == WM_MOUSEWHEEL) {
            f.wheel += GET_WHEEL_DELTA_WPARAM(m.wParam);
            for (; std::abs(f.wheel) >= WHEEL_DELTA; f.wheel -= f.wheel > 0 ? WHEEL_DELTA : -WHEEL_DELTA) f.step(f.wheel > 0 ? -1 : 1);
        } else if (m.message == WM_LBUTTONDOWN) {
            int i = cardAt(f, m.pt);
            if (i >= 0) f.step((int)std::lround(f.offset(i, f.goal)));
            leaveFlow(i >= 0);
        } else if (m.message == WM_MOUSEMOVE && f.grid && f.open == 1) {
            // Pointing selects too, but not before the mouse has been moved: it may just happen to be there.
            if (std::abs(m.pt.x - f.mouse.x) + std::abs(m.pt.y - f.mouse.y) < 6 * f.unit) return;
            f.mouse = {LONG_MIN / 4, LONG_MIN / 4};
            if (int i = cardAt(f, m.pt); i >= 0 && i != f.selected()) f.step(i - f.goal);
        }
    }

    void stopFlow() {
        if (!flow_) return;
        endFlow();
        keysDone();
        if (!animating() && !cover_) gfx.frame({});
    }

    // What the pointer or keyboard suggests is about to be minimized or restored.
    struct Hint {
        bool ready = false;      // worth having the overlay on standby
        HWND title = nullptr;    // window whose title bar the pointer is on
        HWND pressed = nullptr;  // window that may be about to minimize, because something is being pressed
        bool resizing = false;   // what is being pressed may maximize, restore down or snap a window
        bool winKey = false;     // the Windows key is held: a shortcut may follow, for either
        bool minimizeKey = false;
        bool closing = false;    // pressed is about to close rather than minimize
    };

    // Which caption button is at p, asking the window itself. Remembered until the pointer moves.
    int captionPart(HWND h, POINT p, const RECT& r) {
        if (h == hitWindow_ && p.x == hitPoint_.x && p.y == hitPoint_.y) return hitPart_;
        hitWindow_ = h;
        hitPoint_ = p;
        DWORD_PTR part = HTNOWHERE;
        SendMessageTimeoutW(h, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y), SMTO_ABORTIFHUNG | SMTO_BLOCK, 15, &part);
        if (part == HTCLIENT || part == HTNOWHERE) {
            // The app draws its own title bar and does not say. Go by the usual button positions.
            LONG slot = (r.right - p.x) / std::max<LONG>(1, MulDiv(46, GetDpiForWindow(h), 96));
            part = slot == 0 ? HTCLOSE : slot == 1 ? HTMAXBUTTON : slot <= 4 ? HTMINBUTTON : HTCAPTION;
        }
        return hitPart_ = (int)part;
    }

    // The window that a click on the taskbar or a shortcut would minimize. Not always the captured one: that lags behind
    // after a click, and there is none for a moment after a window has come back.
    HWND inUse() {
        HWND h = GetForegroundWindow();  // the taskbar itself, while it is being clicked
        if (!snaps_.count(h)) h = recent_.empty() ? cap.hwnd : recent_.front();
        return snaps_.count(h) ? h : nullptr;
    }

    Hint hint() {
        Hint n;
        if (flow_) {
            n.ready = true;
            return n;
        }
        if (HWND p = g_preview) {  // the "Try it" button
            n.ready = true;
            if (g_reopening == p) return n;
            n.pressed = p;
            n.closing = true;
            return n;
        }
        if (drag_) {
            n.ready = n.resizing = true;  // it may end in a snap
            return n;
        }
        if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) {
            n.ready = !fullscreen(GetForegroundWindow());
            auto key = [](int k) { return (GetAsyncKeyState(k) & 0x8000) != 0; };
            // Win+Down minimizes a normal window, but only restores a maximized one.
            n.resizing = key(VK_UP) || key(VK_LEFT) || key(VK_RIGHT) || (key(VK_DOWN) && IsZoomed(GetForegroundWindow()));
            n.winKey = n.ready;
            n.minimizeKey = key('D') || key('M') || (key(VK_DOWN) && !IsZoomed(GetForegroundWindow()));
            if (n.ready && !n.resizing) n.pressed = inUse();
            return n;
        }
        POINT p;
        RECT r;
        if (!GetCursorPos(&p)) return n;
        HWND h = GetAncestor(WindowFromPoint(p), GA_ROOT);
        if (!h || !GetWindowRect(h, &r)) return n;
        bool down = GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000;
        std::wstring c = className(h);
        if (c == L"Shell_TrayWnd" || c == L"Shell_SecondaryTrayWnd") {
            n.ready = true;
            if (down) n.pressed = inUse();
        } else if (p.y < r.top + 56 && !fullscreen(h)) {
            n.ready = true;
            n.title = h;
            int part = captionPart(h, p, r);
            if (down && part == HTMINBUTTON) n.pressed = h;
            else if (down && part == HTCLOSE) n.closing = enabled(CLOSING), n.pressed = n.closing ? h : nullptr;
            else if (down) n.resizing = true;  // maximize button, double click, or drag to snap
        }
        return n;
    }

    // Windows only reports a minimize once the window is already disappearing, and a big app can be gone for
    // several frames before we can draw. So when one looks imminent, lay an identical image over the window
    // beforehand: when the real one vanishes nothing visibly changes, and the animation starts from there.
    void watch() {
        double t = nowMs();
        hint_ = hint();
        if (hint_.ready) warmUntil_ = t + 500;
        // Programs are mostly started with a click or the Enter key. While a window is being shown, Windows makes
        // everyone else wait, also for a picture of the screen. So have a recent one ready for a while after those.
        if (desk.on() && ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RETURN)) & 0x8001)) awakeUntil_ = t + 3000;
        if (t < awakeUntil_) {
            warmUntil_ = std::max(warmUntil_, t + 500);
            if (desk.on() && !drawing() && t - lastLook_ > 14) {
                lastLook_ = t;
                desk.look(gfx.dev.Get(), gfx.ctx.Get());
            }
        }

        // Windows has one switch for its minimize and maximize animations. Keep it off for the genie, and
        // turn it on just while a window may be maximized, restored down or snapped.
        // Windows acts on Win+Up too fast to catch the arrow in time, so the Windows key alone turns it on.
        // Once Win+Down has restored a window it looks like a minimize until the key is let go; ignore that.
        if (hint_.resizing) resizedAt_ = t;
        if (hint_.resizing || (hint_.winKey && !hint_.minimizeKey)) resizeUntil_ = t + 600;
        else if (hint_.pressed && (!hint_.winKey || t - resizedAt_ > 400)) resizeUntil_ = 0;
        bool native = g_userAnimates && (t < resizeUntil_ || !enabled(MINIMIZING));
        if (native != nativeOn_) {
            nativeOn_ = native;
            setMinAnimate(native);
            if (native) logf("Windows animation on for maximize or snap");
        }
        if (hint_.resizing && cover_) dropCover();
        dragging();
        if (flow_) watchFlow(t);

        HWND h = hint_.pressed;
        if (!enabled(MINIMIZING) && !hint_.closing) h = nullptr;
        if (!h) {
            armedPress_ = true;
        } else if (!cover_ && armedPress_ && !find(h) && !IsIconic(h) && !GetPropW(h, kProp)) {
            armedPress_ = false;  // once per press
            if (cap.hwnd == h) grab();
            auto it = snaps_.find(h);
            RECT r;
            if (it != snaps_.end() && it->second.srv && visibleRect(h, r) && EqualRect(&r, &it->second.rect) &&
                it->second.size.cx == width(r) && it->second.size.cy == height(r)) {
                cover_ = h;
                coverSince_ = coverHeld_ = t;
                coverDrawn_ = it->second.version - 1;
                raiseSoon_ = true;
            }
        }
        if (!cover_) return;
        if (hint_.pressed == cover_) coverHeld_ = t;
        RECT r;
        bool gone = !IsWindow(cover_) || !IsWindowVisible(cover_);
        bool moved = !gone && !IsIconic(cover_) && (!visibleRect(cover_, r) || !EqualRect(&r, &snaps_[cover_].rect));
        if (gone) closing(cover_);  // its event is on the way
        if (!cover_) return;
        if (gone || moved || t - coverHeld_ > 250 || t - coverSince_ > 1500) {
            dropCover();
            return;
        }
        if (cap.hwnd == cover_) grab();  // keep it live
    }

    bool animating() const { return !anims_.empty() || !ghosts_.empty() || wobble_ || entrance_ || flow_; }
    bool drawing() const { return animating() || cover_; }
    // A cover only needs drawing when its image changes, which leaves time to watch the keys closely.
    // A dragged window that is being held still does not need drawing either.
    bool needsFrame() {
        return !anims_.empty() || !ghosts_.empty() || (entrance_ && entranceMoving()) || (wobble_ && wobbleMoving()) || (flow_ && flowMoving()) || (cover_ && snaps_[cover_].version != coverDrawn_);
    }
    double waitTime() const { return !expected_.empty() ? 0.5 : drag_ || hint_.pressed || hint_.resizing || cover_ || !veiled_.empty() ? 1 : hint_.ready || flow_ ? 4 : nowMs() < awakeUntil_ ? 15 : 33; }  // ms

    // Until the new window is shown, the picture that covers its spot stays the same. Drawing it again would only
    // delay noticing that moment, and being late by a single frame is enough for the window to be seen.
    bool entranceMoving() const { return entrance_->shown || nowMs() - entrance_->since > 400; }

    // Housekeeping about 30 times a second.
    void poll() {
        double t = nowMs();
        expecting(t);
        if (t - lastPoll_ < 30) return;
        lastPoll_ = t;
        corners(t);
        watchKeys(enabled(SWITCHING), flow_ && flow_->corner && !flow_->leaving);
        if (g_trySwitching.exchange(false) && !flow_ && enabled(SWITCHING)) startFlow(1, true, nullptr);
        if (FAILED(gfx.dev->GetDeviceRemovedReason())) lost = true;
        std::erase_if(returning_, [&](auto& e) { return *e.second && t - *e.second > 1000; });

        for (auto it = snaps_.begin(); it != snaps_.end();) {
            HWND h = it->first;
            if (!IsWindow(h)) {
                closing(h);  // in case its event has not come yet
                if (cap.hwnd == h) cap.stop();
                bar.forget(h);
                it = snaps_.erase(it);
                continue;
            }
            // Never leave a window hidden once it is no longer minimized. This can notice a restore
            // before its event arrives; the event then finds the animation already running.
            if (!find(h) && !IsIconic(h) && GetPropW(h, kProp) && g_wobbling != h && !(wobble_ && wobble_->h == h) && !(entrance_ && entrance_->h == h) && !(flow_ && flow_->land == h) && !returning(h) &&
                std::none_of(veiled_.begin(), veiled_.end(), [&](auto& v) { return v.h == h; })) {
                if (IsWindowVisible(h)) restoring(h);
                else putBack(h);
            }
            ++it;
        }

        if (drag_) {
            // In case Windows never reports the end of the drag.
            GUITHREADINFO gi = {sizeof gi};
            if (GetGUIThreadInfo(GetWindowThreadProcessId(drag_, nullptr), &gi) && (gi.flags & GUI_INMOVESIZE)) dragSeen_ = t;
            if (t - dragSeen_ > 1500 || !IsWindow(drag_)) dragEnded(drag_);
        }

        // Starting a capture takes tens of milliseconds, so never do it during an animation.
        if (drawing()) return;
        watchOpening(enabled(OPENING) && !fullscreen(GetForegroundWindow()));
        if (g_alwaysReady && !fullscreen(GetForegroundWindow())) warmUntil_ = t + 500;
        gfx.warm(t < warmUntil_);
        if (drag_) return;  // stay with that window
        if (primeNext(t)) return;

        // A title bar under the pointer comes first: that window may be minimized without ever being active.
        HWND fg = GetForegroundWindow();
        if (hint_.title && eligible(hint_.title)) fg = hint_.title;
        if (hint_.pressed || GetAsyncKeyState(VK_LBUTTON) & 0x8000) holdCapture_ = std::max(holdCapture_, t + 300);
        if (fg != cap.hwnd && t >= holdCapture_ && !find(fg) && !IsIconic(fg) && !GetPropW(fg, kProp) && eligible(fg)) {
            grab();  // last look at the window we are leaving
            if (cap.start(fg)) {
                bar.request(fg);
                nextTarget_ = t + 600;  // again once a new window's button has appeared
                logf("watching %p %ls", (void*)fg, className(fg).c_str());
            } else {
                holdCapture_ = t + 1000;
            }
        }
        if (cap.hwnd && t >= nextTarget_ && !IsIconic(cap.hwnd)) {
            bar.request(cap.hwnd);
            nextTarget_ = t + 5000;
        }
        grab();
        refresh(t);
        evict();
    }

    // Windows does not always send a new image after a window has changed size, if nothing in it moves afterwards.
    // So if the image still does not fit once the size has settled, start over: that always brings one.
    void refresh(double t) {
        RECT r;
        auto it = snaps_.find(cap.hwnd);
        if (!cap.hwnd || it == snaps_.end() || !IsWindowVisible(cap.hwnd) || !visibleRect(cap.hwnd, r)) return;
        SIZE now = {width(r), height(r)};
        if (cap.hwnd != sized_ || now.cx != size_.cx || now.cy != size_.cy) {
            sized_ = cap.hwnd;
            size_ = now;
            refreshAt_ = t + 100;
        } else if (refreshAt_ && t >= refreshAt_) {
            refreshAt_ = 0;  // once per size: some windows never fit exactly
            if (it->second.size.cx != now.cx || it->second.size.cy != now.cy) cap.start(sized_);
        }
    }

    bool renderFrame() {
        double t = nowMs();
        if (lastFrameEnd_) g_worst.other = std::max(g_worst.other, t - lastFrameEnd_);
        std::vector<Renderer::Item> items;
        if (entrance_) coverEntrance(t, items);  // first, so that it is behind everything else
        size_t covers = items.size();
        for (auto& a : anims_) {
            advance(a, t);
            if (!a.waiting) {
                items.push_back(item(a.srv.Get(), a.win, a.tgt, a.p, a.tune));
                items.back().turned = (float)a.turned;
            }
            if (a.frames == 1) raiseSoon_ = true;
        }
        for (auto& g : ghosts_) {
            double dt = g.last ? t - g.last : 0;
            g.last = t;
            if (g.frames > 1) g.worst = std::max(g.worst, dt);
            g.p = std::min(1.0, g.p + std::min(dt, 50.0) / g.tune.ms);
            if (++g.frames == 1) raiseSoon_ = true;
            auto i = item(g.srv.Get(), g.win, g.win, g.p, g.tune);
            i.time = (t - g.begun) / 1000;
            i.seed = g.seed;
            items.push_back(i);
        }
        if (wobble_) wobbleFrame(t, items);
        if (entrance_) {
            entranceFrame(t, items);
            if (!entrance_) items.erase(items.begin(), items.begin() + covers);  // it ended, and its pictures went with it
        }
        if (cover_) {
            Snapshot& c = snaps_[cover_];
            items.push_back({c.srv.Get(), c.rect, c.rect, 0.0});
            coverDrawn_ = c.version;
        }
        if (flow_ && (flow_->begun || flowMoving())) flowFrame(t, items);
        double t1 = nowMs();
        g_worst.advance = std::max(g_worst.advance, t1 - t);
        if (!gfx.frame(items)) return false;
        if (raiseSoon_) gfx.raise();  // an always-on-top window may have got above us since last time
        raiseSoon_ = false;
        if (items.empty()) Sleep(1);  // nothing to pace us while waiting for a window to be put back
        for (auto& a : anims_) {
            if (a.mips) continue;
            gfx.ctx->GenerateMips(a.srv.Get());  // only needed once the image shrinks, so not before the first frame
            a.mips = true;
        }
        for (auto& g : ghosts_)
            if (g.frames == 1) gfx.ctx->GenerateMips(g.srv.Get());
        if (wobble_ && wobble_->frames == 1) {
            // The image is up, so the real window can go.
            HWND h = wobble_->h;
            aside([h] { hideForDrag(h); });
        }
        std::erase_if(ghosts_, [&](Ghost& g) {
            if (g.p < 1 && !(IsWindow(g.h) && IsWindowVisible(g.h))) return false;
            logf("close done: %d frames, slowest %.1f ms", g.frames, g.worst);
            return true;
        });
        lastFrameEnd_ = flow_ && flow_->idle ? 0 : nowMs();
        for (size_t i = 0; i < anims_.size();) {
            if (finished(anims_[i])) anims_.erase(anims_.begin() + i);
            else ++i;
        }
        if (!animating() && wasAnimating_) {
            if (!cover_ && !gfx.frame({})) return false;  // wipe the overlay
            logf("  slowest parts (ms): advance %.1f, present %.1f, z-order %.1f, between frames %.1f", g_worst.advance,
                 g_worst.present, g_worst.zorder, g_worst.other);
            g_worst = {};
            lastFrameEnd_ = 0;
        }
        wasAnimating_ = animating();
        return true;
    }

private:
    // Makes a hidden window visible again, without waiting for its program.
    void putBack(HWND h) {
        auto done = std::make_shared<std::atomic<double>>(0.0);
        returning_[h] = done;
        aside([h, done] { disarm(h); *done = nowMs(); });
    }

    bool returning(HWND h) const {
        auto it = returning_.find(h);
        return it != returning_.end() && *it->second == 0;
    }

    // Whether the image over a window that was put back can go: it needs a moment to repaint.
    bool settled(HWND h, double since) const {
        auto it = returning_.find(h);
        if (it == returning_.end()) return nowMs() - since > 80;
        double done = *it->second;
        return done ? nowMs() - std::max(since, done) > 80 : nowMs() - since > 500;
    }

    void armLater(HWND h) {
        if (GetPropW(h, kProp) && !returning(h)) return;
        aside([h] {
            for (int i = 0; i < 15 && !IsIconic(h); ++i) Sleep(2);  // the event can come slightly early
            if (!arm(h)) logf("did not arm %p (restored already, elevated, or custom layered)", (void*)h);
        });
    }

    Anim* find(HWND h) {
        for (auto& a : anims_)
            if (a.h == h) return &a;
        return nullptr;
    }

    void grab() {
        HWND h = cap.hwnd;
        RECT r;
        if (!h || find(h) || GetPropW(h, kProp) || !IsWindowVisible(h) || !visibleRect(h, r)) return;
        Snapshot& s = snaps_[h];
        cap.update(gfx.dev.Get(), gfx.ctx.Get(), s);
        s.rect = r;
        s.used = nowMs();
        s.shown = true;
    }

    // Works through the windows found at startup, one at a time. False once there are none left.
    bool primeNext(double t) {
        grab();
        while (!prime_.empty()) {
            HWND h = prime_.front();
            if (cap.hwnd == h) {
                auto it = snaps_.find(h);
                if ((it == snaps_.end() || !it->second.srv) && t - primeStart_ < 400) return true;
            } else if (!find(h) && !IsIconic(h) && eligible(h) && cap.start(h)) {
                bar.request(h);
                primeStart_ = t;
                return true;
            }
            prime_.erase(prime_.begin());
            if (prime_.empty()) logf("snapshotted %zu open window(s)", snaps_.size());
        }
        return false;
    }

    void evict() {
        while (snaps_.size() > kMaxSnapshots) {
            auto old = snaps_.end();
            for (auto it = snaps_.begin(); it != snaps_.end(); ++it)
                if (it->first != cap.hwnd && !find(it->first) && !GetPropW(it->first, kProp) &&
                    (old == snaps_.end() || it->second.used < old->second.used)) old = it;
            if (old == snaps_.end()) break;
            bar.forget(old->first);
            snaps_.erase(old);
        }
    }

    bool target(HWND h, RECT& r, unsigned* stamp = nullptr) {
        unsigned s = 0;
        if (!bar.get(h, r, s)) return false;
        if (stamp) *stamp = s;
        return true;
    }

    void dropCover() {
        cover_ = nullptr;
        if (!animating()) gfx.frame({});
    }

    static Renderer::Item item(ID3D11ShaderResourceView* srv, const RECT& win, const RECT& tgt, double p, const Tuning& t) {
        Renderer::Item i = {srv, win, tgt, p, t.mode};
        std::copy(t.k, t.k + 4, i.k);
        std::copy(t.tint, t.tint + 2, i.tint);
        return i;
    }

    // The chosen effect or, for Random, a different one each time.
    static int pick(int category) {
        auto& effects = g_effects[category].effects;
        int style = g_chosen[category];
        if (effects[style].mode != MODE_RANDOM) return style;
        static int last[CATEGORIES];
        do style = 1 + rand() % ((int)effects.size() - 2); while (style == last[category]);
        return last[category] = style;
    }

    // ---- Alt+Tab

    // Keeps the windows in the order they were last used.
    void used(HWND h) {
        if (!(h = switchable(h))) return;
        std::erase_if(recent_, [&](HWND r) { return r == h || !IsWindow(r); });
        recent_.insert(recent_.begin(), h);
    }

    // The corner of the desktop that the pointer is pushed into, or -1. Where another monitor follows, it is just passing.
    static int cornerAt(POINT p) {
        MONITORINFO mi = {sizeof mi};
        if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONULL), &mi)) return -1;
        const RECT& r = mi.rcMonitor;
        bool left = p.x < r.left + 2, top = p.y < r.top + 2;
        if ((!left && p.x < r.right - 2) || (!top && p.y < r.bottom - 2)) return -1;
        if (MonitorFromPoint({left ? r.left - 1 : r.right, p.y}, MONITOR_DEFAULTTONULL) ||
            MonitorFromPoint({p.x, top ? r.top - 1 : r.bottom}, MONITOR_DEFAULTTONULL)) return -1;
        return (top ? 0 : 2) + (left ? 0 : 1);
    }

    void corners(double t) {
        POINT p;
        if (!GetCursorPos(&p)) return;
        if (cornerDone_) {  // once each time, and the hand may tremble
            if (std::abs(p.x - cornerPoint_.x) < 40 && std::abs(p.y - cornerPoint_.y) < 40) return;
            cornerDone_ = false;
        }
        int at = cornerAt(p);
        if (at != corner_) corner_ = at, cornerSince_ = t;
        if (at < 0) return;
        // Whoever presses a button there is after something else, such as closing a maximized window.
        bool pressed = drag_ || ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000);
        if (!pressed && t - cornerSince_ < 200) return;
        cornerDone_ = true;
        cornerPoint_ = p;
        int what = g_corner[at];
        if (pressed || !what || leaveAlone(GetForegroundWindow()) || leaveAlone(GetAncestor(WindowFromPoint(p), GA_ROOT))) return;
        logf("corner %d: %ls", at, g_cornerChoices[what].name);
        if (flow_) {
            if (flow_->corner && !flow_->leaving) leaveFlow(false);
        } else if (what == CORNER_EXPOSE) {
            startFlow(0, false, nullptr, true);
        } else {
            aside([] {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                {
                    ComPtr<IShellDispatch4> shell;
                    if (check(CoCreateInstance(CLSID_Shell, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&shell)), "show desktop")) shell->ToggleDesktop();
                }
                CoUninitialize();
            });
        }
    }

    // How large a minimized window will be.
    static SIZE sizeOnceRestored(HWND h) {
        WINDOWPLACEMENT p = {sizeof p};
        if (!GetWindowPlacement(h, &p)) return {};
        RECT r = p.rcNormalPosition;
        MONITORINFO mi = {sizeof mi};
        if ((p.flags & WPF_RESTORETOMAXIMIZED) && GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) r = mi.rcWork;
        return {width(r), height(r)};
    }

    // `was`: the window that the last switch went to, if that is not over yet. `corner`: opened with the mouse, always as Expose.
    void startFlow(int step, bool demo, HWND was, bool corner = false) {
        double t = nowMs();
        Flow f;
        HWND active = was ? was : switchable(GetForegroundWindow());
        std::vector<HWND> all = switchableWindows(recent_);
        if (auto it = std::find(all.begin(), all.end(), active); it != all.end()) {
            std::rotate(all.begin(), it, it + 1);
            f.active = true;
        }
        if (all.empty()) return;
        if (cover_) dropCover();
        grab();
        // Letting go of Alt with nothing pressed in between, as far as the active window knows, would open its menu.
        if (!demo && !corner) {
            INPUT in[2] = {};
            for (auto& i : in) i.type = INPUT_KEYBOARD, i.ki.wVk = 0xE8;  // means nothing to anyone
            in[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, in, sizeof in[0]);
        }
        POINT p;
        GetCursorPos(&p);
        MONITORINFO mi = {sizeof mi};
        HMONITOR mon = f.active && !corner && !IsIconic(active) ? MonitorFromWindow(active, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
        GetMonitorInfoW(mon, &mi);
        f.screen = mi.rcMonitor;
        f.unit = gfx.scaleAt(f.screen);
        int style = g_chosen[SWITCHING];
        for (int e = 0; corner && e < (int)g_effects[SWITCHING].effects.size(); ++e)
            if (g_effects[SWITCHING].effects[e].mode == MODE_EXPOSE) style = e;
        f.tune = tuning(SWITCHING, style);
        if (f.tune.mode == MODE_NONE) return;  // switched off meanwhile
        f.grid = f.tune.mode == MODE_EXPOSE;
        f.screens = {{f.screen, f.unit}};
        if (f.grid)
            for (const RECT& r : gfx.screens())
                if (!EqualRect(&r, &f.screen)) f.screens.push_back({r, gfx.scaleAt(r)});
        f.mouse = p;
        std::vector<Pictures::Want> wants;
        for (HWND h : all) {
            Flow::Card c = {h};
            GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);  // of a minimized one, where it will be
            for (size_t s = 1; s < f.screens.size(); ++s)
                if (EqualRect(&f.screens[s].rc, &mi.rcMonitor)) c.screen = (int)s;
            const float unit = f.screens[c.screen].unit;
            c.here = visibleRect(h, c.place) && (f.grid || EqualRect(&mi.rcMonitor, &f.screen));
            auto s = snaps_.find(h);
            bool have = s != snaps_.end() && s->second.srv;
            if (have) freshen(c, s->second);
            if (!IsIconic(h) && width(c.place) > 0) c.full = {width(c.place), height(c.place)};
            else if (!have) c.full = sizeOnceRestored(h);
            c.full = {std::max<LONG>(40, c.full.cx), std::max<LONG>(40, c.full.cy)};
            DWORD affinity = 0;
            bool secret = GetWindowDisplayAffinity(h, &affinity) && affinity != WDA_NONE;
            SIZE blank = {LONG(800 * unit), LONG(500 * unit)};
            blank.cy = std::clamp<LONG>(MulDiv(blank.cx, c.full.cy, c.full.cx), 64, 4000);
            c.blankSize = blank;
            wants.push_back({h, !secret && !IsIconic(h) && h != cap.hwnd, !have, blank, width(f.screen) / 2, unit});
            f.cards.push_back(c);
        }
        if (f.grid) {
            arrange(f);
            for (int i = 0; i < f.count(); ++i) wants[i].widest = (int)std::max(f.cards[i].to.w + (f.tune.k[1] - 8) * wants[i].unit, 130 * wants[i].unit);
        }
        if (wants.size() > 1) std::swap(wants[0], wants[f.active ? 1 : 0]);  // the first one to be shown in front
        f.demo = demo;
        f.corner = corner;
        f.front = GetForegroundWindow();
        f.since = f.altSeen = was || corner ? t - kFlowDelay : t;
        if (f.active) f.step(step);
        else if (step < 0) f.step(-1);
        f.pictures = std::make_shared<Pictures>();
        aside([job = f.pictures, wants, dev = gfx.dev, ctx = gfx.ctx, engine = GetCurrentThreadId()] {
            RoInitialize(RO_INIT_MULTITHREADED);
            makePictures(job, wants, dev, ctx, engine);
            RoUninitialize();
        });
        warmUntil_ = t + 500;
        logf("switch: %d window(s)%s", f.count(), demo ? ", to try it" : "");
        flow_ = std::move(f);
    }

    void freshen(Flow::Card& c, Snapshot& s) {
        if (c.mips == s.version) return;
        gfx.ctx->GenerateMips(s.srv.Get());
        c.mips = s.version;
        c.full = {width(s.rect), height(s.rect)};
    }

    void takePictures() {
        if (!flow_) return;
        std::vector<Pictures::Got> got;
        { std::lock_guard<std::mutex> l(flow_->pictures->m); got.swap(flow_->pictures->got); }
        for (auto& g : got)
            for (auto& c : flow_->cards) {
                if (c.h != g.h) continue;
                if (g.name) c.name = g.name, c.nameSize = g.nameSize;
                if (g.blank) c.blank = g.blank, c.blankSize = g.blankSize;
                RECT r;
                if (g.image.srv && cap.hwnd != c.h && !find(c.h) && !GetPropW(c.h, kProp) && visibleRect(c.h, r)) {
                    Snapshot& s = snaps_[c.h];
                    if (!s.srv) bar.request(c.h);  // now that it can be minimized with an effect
                    s.tex = g.image.tex;
                    s.srv = g.image.srv;
                    s.size = g.image.size;
                    s.rect = r;
                    s.used = nowMs();
                    s.shown = true;
                    ++s.version;
                    freshen(c, s);
                }
                flow_->still = false;
            }
    }

    // The keys were let go, or something was clicked. Without `go`, everything returns to its place.
    void leaveFlow(bool go) {
        Flow& f = *flow_;
        if (f.leaving) return;
        keysDone();
        f.pictures->cancelled = true;
        f.chosen = go ? f.selected() : f.active ? 0 : -1;
        if (go) {
            HWND h = f.land = f.cards[f.chosen].h;
            used(h);
            aside([h] { activate(h); });
        }
        logf("switch %s %p after %.0f ms", go ? "to" : "cancelled", (void*)f.land, nowMs() - f.since);
        if (!f.begun) {  // so quick that there was nothing to see yet
            f.land = nullptr;
            endFlow();
            return;
        }
        f.leaving = true;
        f.left = nowMs();
        f.still = false;
    }

    // Leaves it to the caller to wipe the overlay.
    void endFlow() {
        Flow& f = *flow_;
        f.pictures->cancelled = true;
        if (f.frames) logf("switch done: %d frames, slowest %.1f ms", f.frames, f.worst);
        for (auto& s : f.screens) gfx.clickable(s.rc, false);
        HWND h = f.land;
        bool hidden = h && !f.handover && !IsIconic(h) && GetPropW(h, kProp);
        flow_.reset();
        if (hidden) showAgain(h);
    }

    void watchFlow(double t) {
        Flow& f = *flow_;
        if (cap.hwnd && !f.leaving) {  // the active window stays live
            grab();
            for (auto& c : f.cards)
                if (auto s = snaps_.find(c.h); c.h == cap.hwnd && s != snaps_.end() && s->second.srv && c.mips != s->second.version) {
                    freshen(c, s->second);
                    f.still = false;
                }
        }
        if (f.demo && !f.leaving) {
            double beat = f.tune.ms + 350;
            int n = (int)((t - f.since) / beat);
            if (n > f.wheel) { f.wheel = n; if (n < 3) f.step(1); }
            if (n >= 3) leaveFlow(false);
        } else if (!f.leaving && !f.corner) {
            // In case the keyboard hook missed it, as it does on the lock screen.
            if (GetAsyncKeyState(VK_MENU) & 0x8000) f.altSeen = t;
            else if (t - f.altSeen > 80) { leaveFlow(true); return; }
        }
        if (!flow_ || f.leaving || t - f.checked < 100) return;
        f.checked = t;
        for (int i = 0; i < f.count();) {
            if (IsWindow(f.cards[i].h) && IsWindowVisible(f.cards[i].h)) { ++i; continue; }
            int front = f.selected();
            double off = f.at - f.goal;
            f.cards.erase(f.cards.begin() + i);
            if (!i) f.active = false;
            if (!f.count()) { stopFlow(); return; }
            f.goal = std::min(i < front ? front - 1 : front, f.count() - 1);
            f.at = f.goal + off;
            f.still = false;
        }
    }

    // A quick Alt+Tab only switches. Showing the row for a moment would be in the way.
    static constexpr double kFlowDelay = 90;
    bool flowMoving() const { return flow_->begun ? !flow_->still : nowMs() - flow_->since >= kFlowDelay; }

    static Renderer::Item& sheet(std::vector<Renderer::Item>& items, const Flow& f, ID3D11ShaderResourceView* srv, float kind, SIZE size, float opacity) {
        Renderer::Item i = {srv, f.screen, {0, 0, size.cx, size.cy}, 0.0, MODE_COVER};
        i.k[0] = kind;
        i.opacity = opacity;
        items.push_back(i);
        return items.back();
    }
    static void flat(Renderer::Item& i, float l, float t, float r, float b) { i.quad = {{{l, t, 1}, {r, t, 1}, {l, b, 1}, {r, b, 1}}}; }
    // The same, but on every monitor that it reaches with its shadow, which is `more` pixels wide.
    static void across(Renderer::Item& i, float l, float t, float r, float b, float more) {
        flat(i, l, t, r, b);
        i.win = {(LONG)std::floor(l - more), (LONG)std::floor(t - more), (LONG)std::ceil(r + more), (LONG)std::ceil(b + more)};
    }

    void arrange(Flow& f) {
        for (int s = 0; s < (int)f.screens.size(); ++s) arrange(f, s);
    }

    // Finds the windows of one monitor their places in its grid: in reading order by last use, in as many rows as lets
    // them be largest.
    void arrange(Flow& f, int on) {
        std::vector<Flow::Card*> cards;
        for (auto& c : f.cards)
            if (c.screen == on) cards.push_back(&c);
        if (cards.empty()) return;
        const int n = (int)cards.size();
        const RECT& screen = f.screens[on].rc;
        const float unit = f.screens[on].unit, gap = f.tune.k[1] * unit, name = 58 * unit;
        const float roomW = width(screen) * f.tune.k[0], roomH = height(screen) * f.tune.k[0];
        std::vector<Flow::Box> size(n);
        float biggest = 1, total = 0;
        for (int i = 0; i < n; ++i) {
            SIZE z = cards[i]->full;
            size[i].w = (float)std::max<LONG>(1, z.cx);
            size[i].h = (float)std::max<LONG>(1, z.cy);
            biggest = std::max(biggest, size[i].w * size[i].h);
        }
        for (auto& s : size) {  // small windows shrink less, or there would be little left of them
            s.x = std::min(2.f, std::pow(biggest / (s.w * s.h), 0.25f));
            total += s.w * s.x;
        }
        float best = 0;
        std::vector<float> tall;
        for (int rows = 1; rows <= n; ++rows) {
            std::vector<int> row(n), count(rows);
            std::vector<float> w(rows), h(rows);
            float run = 0, high = 0;
            for (int i = 0; i < n; ++i) {
                float mine = size[i].w * size[i].x;
                int r = row[i] = std::min(rows - 1, (int)((run + mine / 2) / total * rows));
                run += mine;
                w[r] += mine;
                h[r] = std::max(h[r], size[i].h * size[i].x);
                ++count[r];
            }
            if (std::count(count.begin(), count.end(), 0)) continue;
            for (float each : h) high += each;
            float scale = (roomH - rows * name - (rows - 1) * gap) / high;
            for (int r = 0; r < rows; ++r) scale = std::min(scale, (roomW - (count[r] - 1) * gap) / w[r]);
            scale = std::max(scale, 0.02f);
            if (scale <= best) continue;
            best = scale;
            tall = h;
            for (int i = 0; i < n; ++i) cards[i]->row = row[i];
        }
        float y = 0;
        for (int i = 0; i < n; ++i) {
            float s = std::min(1.f, size[i].x * best);  // never larger than life
            cards[i]->to.w = size[i].w * s;
            cards[i]->to.h = size[i].h * s;
        }
        for (float& h : tall) h = 0;
        for (auto* c : cards) tall[c->row] = std::max(tall[c->row], c->to.h);
        for (float h : tall) y += h + name;
        y = (screen.top + screen.bottom - y - (tall.size() - 1) * gap) / 2;
        for (int i = 0, r = 0; i < n; ++r) {
            int end = i;
            float x = -gap;
            for (; end < n && cards[end]->row == r; ++end) x += cards[end]->to.w + gap;
            x = (screen.left + screen.right - x) / 2;
            y += tall[r];
            for (; i < end; ++i) {
                Flow::Box& to = cards[i]->to;
                to.x = x + to.w / 2;
                to.y = y - to.h / 2;  // standing on one line, with the names below it
                x += to.w + gap;
            }
            y += name + gap;
        }
    }

    void gridFrame(Flow& f, std::vector<Renderer::Item>& items, double dt, float e, float rest) {
        if (!f.leaving) arrange(f);
        const float part = (float)(1 - std::exp(-dt * 6 / f.tune.ms));
        bool moving = false;
        auto near_ = [&](float& v, float to, float close) {
            v = std::abs(to - v) < close ? to : v + (to - v) * part;
            moving |= v != to;
        };
        auto follow = [&](Flow::Box& b, const Flow::Box& to) {
            if (!b.w) b = to;  // the first time
            near_(b.x, to.x, 0.1f);
            near_(b.y, to.y, 0.1f);
            near_(b.w, to.w, 0.1f);
            near_(b.h, to.h, 0.1f);
        };
        for (int i = 0; i < f.count(); ++i) {
            follow(f.cards[i].now, f.cards[i].to);
            near_(f.cards[i].lit, i == f.selected() ? 1.f : 0.f, 0.01f);
        }
        follow(f.mark, f.cards[f.selected()].to);
        if (moving) f.idle = f.still = false;

        f.drawn.clear();
        auto draw = [&](int i) {
            Flow::Card& c = f.cards[i];
            auto s = snaps_.find(c.h);
            bool image = s != snaps_.end() && s->second.srv;
            if (!image && !c.blank) return;
            SIZE size = image ? s->second.size : c.blankSize;
            const float unit = f.screens[c.screen].unit;
            bool lands = f.leaving && i == f.chosen;
            float seen = lands || (!i && f.active && !f.leaving) ? 1 : f.leaving ? e : std::min(1.f, c.here ? 3 * e : e);
            Flow::Box b = c.now;
            float back = 1 - e;
            if (c.here) {
                b.x += back * ((c.place.left + c.place.right) / 2.f - b.x);
                b.y += back * ((c.place.top + c.place.bottom) / 2.f - b.y);
                b.w += back * (width(c.place) - b.w);
                b.h += back * (height(c.place) - b.h);
            } else {
                b.w *= 1 - 0.15f * back;
                b.h *= 1 - 0.15f * back;
            }
            float l = b.x - b.w / 2, top = b.y - b.h / 2, r = l + b.w, bottom = top + b.h;
            auto& card = sheet(items, f, image ? s->second.srv.Get() : c.blank.Get(), 0, size, seen * rest);
            card.k[1] = 1 - 0.25f * (1 - c.lit) * e;
            card.k[3] = 8 * unit * size.cx / std::max(1.f, b.w) * (IsZoomed(c.h) ? e : 1);
            card.shadow = e;
            across(card, l, top, r, bottom, 60 * unit);
            f.drawn.push_back({i, {{{(LONG)l, (LONG)top}, {(LONG)r, (LONG)top}, {(LONG)r, (LONG)bottom}, {(LONG)l, (LONG)bottom}}}});
            if (!c.name) return;
            auto& n = sheet(items, f, c.name.Get(), 3, c.nameSize, seen * e * e * e * e * (0.65f + 0.35f * c.lit));
            float x = std::round(b.x - c.nameSize.cx / 2.f), y = std::round(bottom + 9 * unit);
            across(n, x, y, x + c.nameSize.cx, y + c.nameSize.cy, 0);
        };
        // On the way, windows used more recently pass in front of the others.
        for (int i = f.count() - 1; i >= 0; --i)
            if (!f.leaving || i != f.chosen) draw(i);
        const float unit = f.screens[f.cards[f.selected()].screen].unit;
        float out = 6 * unit, w = f.mark.w + 2 * out, h = f.mark.h + 2 * out;
        auto& mark = sheet(items, f, nullptr, 4, {(LONG)w, (LONG)h}, e * e * e);
        mark.k[1] = f.tune.k[2];
        std::copy(f.tune.tint, f.tune.tint + 2, mark.tint);
        mark.k[2] = 3 * unit;
        mark.k[3] = 8 * unit + out;
        across(mark, f.mark.x - w / 2, f.mark.y - h / 2, f.mark.x + w / 2, f.mark.y + h / 2, 60 * unit);
        if (f.leaving && f.chosen >= 0) draw(f.chosen);
    }

    void flowFrame(double t, std::vector<Renderer::Item>& items) {
        Flow& f = *flow_;
        double dt = f.last && !f.idle ? t - f.last : 0;
        f.last = t;
        if (!f.begun) {
            f.begun = t;
            raiseSoon_ = true;
            for (auto& s : f.screens)
                if (!f.demo) gfx.clickable(s.rc, true);
        }
        if (++f.frames > 2 && dt < 100) f.worst = std::max(f.worst, dt);
        dt = std::min(dt, 50.0);

        Flow::Card* landing = f.chosen >= 0 ? &f.cards[f.chosen] : nullptr;
        if (f.leaving && landing && visibleRect(landing->h, landing->place)) landing->here = true;
        // One that was minimized gets its place once it is restored, so wait a little for that.
        bool wait = f.leaving && landing && !landing->here && t - f.left < 300;
        if (!wait) f.open = std::clamp(f.open + (f.leaving ? -dt : dt) / f.tune.ms, 0.0, 1.0);
        float e = (float)(f.open * f.open * (3 - 2 * f.open));
        // A spring that does not overshoot.
        double w = 6 / f.tune.ms, x = f.at - f.goal, push = (f.speed + w * x) * dt, damp = std::exp(-w * dt);
        f.speed = (f.speed - w * push) * damp;
        f.at = f.goal + (x + push) * damp;
        if (std::abs(f.at - f.goal) < 0.0005 && std::abs(f.speed) < 1e-5) f.at = f.goal, f.speed = 0;
        f.idle = f.still = !f.leaving && f.open == 1 && f.at == f.goal;

        if (f.leaving && f.open <= 0) {
            HWND h = f.land;
            if (!h && !f.fading) f.handover = f.fading = t;
            if (h && !f.handover) {
                if (!IsWindow(h) || (IsIconic(h) && t - f.left > 1500)) { endFlow(); return; }
                if (!IsIconic(h)) {
                    f.handover = t;
                    raiseSoon_ = true;  // keep the image over the real window while it repaints
                    if (GetPropW(h, kProp)) showAgain(h);
                }
            }
            if (f.handover && !f.fading && settled(h, f.handover)) f.fading = t;
            if (f.fading && t - f.fading >= 80) { endFlow(); return; }
        }
        float rest = f.fading ? (float)std::max(0.0, 1 - (t - f.fading) / 80) : 1;

        const float W = (float)width(f.screen), H = (float)height(f.screen), eyeX = f.screen.left + W / 2, eyeY = f.screen.top + H / 2;
        const float boxW = W * f.tune.k[0], boxH = H * f.tune.k[0], distance = 1.5f * H;
        const float ground = eyeY + boxH / 2 - 0.03f * H;
        auto add = [&](ID3D11ShaderResourceView* srv, float kind, SIZE size, float opacity) -> Renderer::Item& {
            return sheet(items, f, srv, kind, size, opacity);
        };
        for (auto& s : f.screens) {
            auto& dark = add(nullptr, 2, {1, 1}, e);
            dark.k[1] = f.tune.k[3];
            across(dark, (float)s.rc.left, (float)s.rc.top, (float)s.rc.right, (float)s.rc.bottom, 0);
        }
        if (f.grid) {
            gridFrame(f, items, dt, e, rest);
            return;
        }

        std::vector<int> order(f.cards.size());
        std::vector<Flow::Pose> poses;
        for (int i = 0; i < f.count(); ++i) {
            order[i] = i;
            poses.push_back(f.pose(i));
            if (i == f.chosen && f.leaving) poses[i].depth = -2;
        }
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return poses[a].depth > poses[b].depth; });
        f.drawn.clear();
        for (int i : order) {
            Flow::Card& c = f.cards[i];
            auto s = snaps_.find(c.h);
            bool image = s != snaps_.end() && s->second.srv;
            if (!image && !c.blank) continue;
            SIZE size = image ? s->second.size : c.blankSize;
            const Flow::Pose& p = poses[i];
            bool lands = f.leaving && i == f.chosen;
            float seen = p.seen;
            if (lands) seen = seen + (1 - seen) * (1 - e);
            else if (f.leaving) seen *= e;
            else if (i || !f.active) seen *= std::min(1.f, c.here ? 3 * e : e);
            if (seen <= 0) continue;

            // Its place among the others, and from there part of the way back to its place on the screen.
            float fit = std::min({boxW / size.cx, boxH / size.cy, image ? 1.25f : 10.f});
            float cw = size.cx * fit, ch = size.cy * fit, yaw = p.yaw, cx = eyeX + p.x, bottom = ground - p.lift, away = p.away;
            if (c.here) {
                float back = 1 - e;
                cx += back * ((c.place.left + c.place.right) / 2.f - cx);
                bottom += back * (c.place.bottom - bottom);
                cw += back * (width(c.place) - cw);
                ch += back * (height(c.place) - ch);
                yaw *= e;
                away *= e;
            } else {
                away += (1 - e) * 0.5f * H;
            }
            auto corner = [&](float across, float y) -> std::array<float, 3> {
                float q = across * cw / 2, z = away - q * std::sin(yaw), w = std::max(0.15f, 1 + z / distance);
                return {eyeX * w + (cx + q * std::cos(yaw) - eyeX), eyeY * w + (y - eyeY), w};
            };
            float bright = 1 - (1 - p.bright) * e, corners = 8 * f.unit * (IsZoomed(c.h) ? e : 1);
            ID3D11ShaderResourceView* srv = image ? s->second.srv.Get() : c.blank.Get();
            if (f.tune.k[2] > 0 && e > 0) {
                auto& r = add(srv, 1, size, seen * e * rest);
                r.k[1] = bright;
                r.k[2] = f.tune.k[2];
                r.k[3] = corners;
                r.quad = {corner(-1, bottom + ch + 2 * f.unit), corner(1, bottom + ch + 2 * f.unit), corner(-1, bottom + 2 * f.unit), corner(1, bottom + 2 * f.unit)};
            }
            auto& r = add(srv, 0, size, seen * rest);
            r.k[1] = bright;
            r.k[3] = corners;
            r.shadow = e;
            r.quad = {corner(-1, bottom - ch), corner(1, bottom - ch), corner(-1, bottom), corner(1, bottom)};
            std::array<POINT, 4> on;
            for (int k = 0; k < 4; ++k) {
                auto& q = r.quad[k < 2 ? k : 5 - k];  // clockwise
                on[k] = {(LONG)(q[0] / q[2]), (LONG)(q[1] / q[2])};
            }
            f.drawn.push_back({i, on});
        }
        for (int i : order) {
            Flow::Card& c = f.cards[i];
            float seen = 1 - 2 * (float)std::abs(f.offset(i, f.at));
            if (seen <= 0 || !c.name) continue;
            auto& n = add(c.name.Get(), 3, c.nameSize, seen * e * e);
            float x = eyeX + (f.tune.mode == MODE_STACK ? 0.12f * W : 0), l = std::round(x - c.nameSize.cx / 2.f), top = std::round(ground + 22 * f.unit);
            flat(n, l, top, l + c.nameSize.cx, top + c.nameSize.cy);
        }
    }

    // ---- closing

    void closing(HWND h) {
        auto it = snaps_.find(h);
        if (it == snaps_.end()) return;
        bool exists = IsWindow(h);
        if (exists && IsWindowVisible(h)) return;
        if (g_reopening == h) it->second.shown = false;  // only to show how it opens
        for (auto& g : ghosts_)
            if (g.h == h) {  // already on its way out
                it->second.shown = false;
                logf("close %p: again, ignored", (void*)h);
                return;
            }
        if (drag_ == h) drag_ = nullptr;
        if (wobble_ && wobble_->h == h) stopWobble();
        bool covered = cover_ == h, show = it->second.shown && it->second.srv && enabled(CLOSING) && !find(h);
        if (covered) cover_ = nullptr;
        it->second.shown = false;  // once
        DWORD cloaked = 0;         // on another virtual desktop
        if (exists) DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(MonitorFromRect(&it->second.rect, MONITOR_DEFAULTTONEAREST), &mi);
        if (!show || (exists && (IsIconic(h) || (GetPropW(h, kProp) && !returning(h)) || cloaked == DWM_CLOAKED_SHELL)) ||
            EqualRect(&mi.rcMonitor, &it->second.rect)) {
            if (covered && !animating()) gfx.frame({});
            return;
        }
        int style = pick(CLOSING);
        double t = nowMs();
        Ghost g = {h, it->second.srv, it->second.rect, tuning(CLOSING, style), (float)std::fmod(t, 997.0) / 997.f};
        g.begun = t;
        ghosts_.push_back(g);
        wasAnimating_ = true;
        logf("close %p: %ls, covered=%d", (void*)h, g_effects[CLOSING].effects[style].name, covered);
    }

    // ---- opening

    // Windows reports a window when it is created and again just after it is shown. By then it can already be on
    // screen for a moment, and hiding it means waiting for its program, which is busy starting. So the spot is
    // covered beforehand with a picture of what is there anyway, and uncovered once the window is hidden.

    void watchOpening(bool on) {
        double t = nowMs();
        if (on && !desk.on() && t >= deskRetry_) {
            deskRetry_ = t + 2000;
            if (desk.start(gfx.dev.Get()) && !createHook_)
                createHook_ = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, nullptr, onWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
        } else if (!on && (desk.on() || createHook_)) {
            desk.stop();
            if (createHook_) UnhookWinEvent(createHook_);
            createHook_ = nullptr;
            expected_.clear();
        }
    }

    // Like eligible(), but for a window that may not be visible yet.
    static bool openable(HWND h, bool hiddenByUs = false) {
        if (!IsWindow(h) || GetAncestor(h, GA_ROOT) != h || IsIconic(h) || (!hiddenByUs && GetPropW(h, kProp))) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        std::wstring c = className(h);
        if (pid == GetCurrentProcessId() && c != kSettingsClass) return false;
        LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE), ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) || !(style & WS_MINIMIZEBOX)) return false;
        COLORREF key;
        BYTE alpha;
        DWORD flags, affinity = 0;
        if (!hiddenByUs && (ex & WS_EX_LAYERED) &&
            (!GetLayeredWindowAttributes(h, &key, &alpha, &flags) || flags != LWA_ALPHA || alpha < 255)) return false;  // fades in by itself
        // An always-on-top window comes up above whatever covers its spot, so it would be seen before its effect.
        if (!hiddenByUs && (ex & WS_EX_TOPMOST) && !cloaked(h)) return false;
        if (GetWindowDisplayAffinity(h, &affinity) && affinity != WDA_NONE) return false;
        RECT r;  // Store apps only get their real size later
        return c != L"Windows.UI.Core.CoreWindow" && GetWindowRect(h, &r) && !fullscreen(h) &&
               (cloaked(h) || (width(r) >= 160 && height(r) >= 100));
    }

    static bool cloaked(HWND h) {
        DWORD c = 0;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &c, sizeof c);
        return c != 0;
    }

    void created(HWND h) {
        if (!desk.on() || cloaked(h) || !openable(h)) return;
        double t = nowMs();
        expected_.push_back({h, t});
        if (!desk.fresh(40) && !desk.look(gfx.dev.Get(), gfx.ctx.Get())) return;
        if (entrance_ && entrance_->shown) return;  // one at a time
        Entrance e = {h, t};
        if (coverSpot(e, t)) enter(e);
    }

    void showing(HWND h) {
        std::erase_if(expected_, [&](auto& e) { return e.first == h; });
        bool again = g_reopening == h;
        if (again) g_reopening = nullptr;
        if (!desk.on() || !enabled(OPENING) || (entrance_ && entrance_->shown)) return;
        bool ready = entrance_ && entrance_->h == h;
        auto hid = hidden_.find(h);
        // Some programs hide and show a window just to change something about it.
        if (!openable(h) || !IsWindowVisible(h) || find(h) || (!again && hid != hidden_.end() && nowMs() - hid->second < 500)) {
            if (ready) stopEntrance();
            return;
        }
        double t = nowMs();
        if (cloaked(h)) {  // a Store app: Windows shows it to us some time before anyone can see it
            if (ready) stopEntrance();
            veiled_.push_back({h, t, hideNew(h)});
            return;
        }
        RECT r;
        GetWindowRect(h, &r);
        if (!ready || !EqualRect(&r, &entrance_->at)) {
            Entrance e = {h, t};
            if (!desk.look(gfx.dev.Get(), gfx.ctx.Get()) || !coverSpot(e, t - 5)) {
                if (ready) stopEntrance();
                return;
            }
            enter(e);
        }
        perform(t, hideNew(h), ready ? "covered in time" : "covered when shown");
    }

    // Everything but the cover, which must be up by now if it is needed.
    void perform(double t, std::shared_ptr<Hiding> hiding, const char* how) {
        HWND h = entrance_->h;
        gfx.raise();
        cover_ = nullptr;  // from the click that started the program
        Entrance& e = *entrance_;
        e.shown = t;
        int style = std::max(1, pick(OPENING));  // it may be switched off at any moment
        e.tune = tuning(OPENING, style);
        e.seed = (float)std::fmod(t, 997.0) / 997.f;
        e.hiding = hiding;
        Snapshot& s = snaps_[h];
        s.shown = false;
        e.version = s.version;
        if (!cap.start(h)) { stopEntrance(); return; }
        logf("open %p: %ls, %s", (void*)h, g_effects[OPENING].effects[style].name, how);
    }

    std::shared_ptr<Hiding> hideNew(HWND h) {
        auto w = std::make_shared<Hiding>();
        aside([h, w] {
            bool ok = answers(h, 600);
            std::lock_guard<std::timed_mutex> l(lockOf(h));
            w->state = ok && !w->cancelled && hide(h, 1) ? Hiding::HIDDEN : Hiding::REFUSED;
        });
        return w;
    }

    // The window was hidden or closed.
    void gone(HWND h) {
        std::erase_if(expected_, [&](auto& e) { return e.first == h; });
        if (!enabled(OPENING)) return;
        if (entrance_ && entrance_->h == h && (!IsWindow(h) || !IsWindowVisible(h))) stopEntrance();
        double t = nowMs();
        std::erase_if(hidden_, [&](auto& e) { return t - e.second > 1000; });
        if (IsWindow(h) && GetAncestor(h, GA_ROOT) == h) hidden_[h] = t;
    }

    bool coverSpot(Entrance& e, double before) {
        GetWindowRect(e.h, &e.at);
        RECT area = e.at;
        int shadow = MulDiv(50, GetDpiForWindow(e.h), 96);
        InflateRect(&area, shadow, shadow);
        return desk.cut(gfx.dev.Get(), gfx.ctx.Get(), area, before, e.before);
    }

    // Puts the cover up at once, rather than with the next frame.
    void enter(Entrance& e) {
        bool busy = animating();
        entrance_ = std::move(e);
        wasAnimating_ = true;
        if (busy) return;
        std::vector<Renderer::Item> items;
        coverEntrance(nowMs(), items);
        gfx.frame(items);
    }

    void coverEntrance(double t, std::vector<Renderer::Item>& items) {
        Entrance& e = *entrance_;
        if (e.hidden && t - e.hidden > 40) return;  // the window is out of sight by now
        for (auto& b : e.before) items.push_back({b.srv.Get(), b.rc, b.rc, 0.0});
    }

    void entranceFrame(double t, std::vector<Renderer::Item>& items) {
        Entrance& e = *entrance_;
        if (!e.shown) {
            // It may never be shown, and what is behind it should not stand still for long.
            if (t - e.since > 400) entrance_.reset();
            return;
        }
        if (e.handover) {
            if (settled(e.h, e.handover)) {
                logf("open done: %d frames, slowest %.1f ms", e.frames, e.worst);
                if (cap.hwnd == e.h) cap.stop();
                holdCapture_ = t + 200;
                entrance_.reset();
                return;
            }
        } else if (e.hiding->state == Hiding::REFUSED) {
            logf("open %p: it cannot be hidden, or does not answer", (void*)e.h);
            stopEntrance();
            return;
        }
        Snapshot& s = snaps_[e.h];
        RECT r;
        if (!e.hidden && e.hiding->state == Hiding::HIDDEN) e.hidden = t;
        if (!e.handover) {
            unsigned was = s.version;
            cap.update(gfx.dev.Get(), gfx.ctx.Get(), s);
            if (s.version != was) gfx.ctx->GenerateMips(s.srv.Get());
        }
        if (!visibleRect(e.h, r)) { stopEntrance(); return; }
        if (!e.begun) {
            if (e.hidden && s.version != e.version && !cloaked(e.h)) e.begun = e.last = t;
            else if (t - e.shown > (e.hidden ? 1500 : 700)) {
                logf("open %p: no image came", (void*)e.h);
                stopEntrance();
            }
            if (!entrance_ || !e.begun) return;
        }
        s.rect = r;
        s.used = t;
        double dt = t - e.last;
        e.last = t;
        if (e.frames++ > 1) e.worst = std::max(e.worst, dt);
        e.p = std::max(0.0, e.p - std::min(dt, 50.0) / e.tune.ms);
        RECT small = r;  // what Zoom grows from
        InflateRect(&small, -width(r) * 3 / 10, -height(r) * 3 / 10);
        auto i = item(s.srv.Get(), r, e.tune.mode == MODE_ZOOM ? small : r, e.p, e.tune);
        i.time = (t - e.begun) / 1000;
        i.seed = e.seed;
        items.push_back(i);
        if (e.p <= 0 && !e.handover) {
            e.handover = t;
            s.shown = true;
            raiseSoon_ = true;  // keep the image over the real window while it repaints
            letGo(e.h, *e.hiding);
        }
    }

    // Shows the window again. That waits for its program too.
    void letGo(HWND h, Hiding& hiding) {
        hiding.cancelled = true;
        putBack(h);
    }

    void stopEntrance() {
        HWND h = entrance_->h;
        if (entrance_->shown && !entrance_->handover) {
            if (entrance_->hiding) letGo(h, *entrance_->hiding);
            if (cap.hwnd == h) cap.stop();
            holdCapture_ = nowMs() + 200;
            if (auto s = snaps_.find(h); s != snaps_.end() && !s->second.srv) snaps_.erase(s);
        }
        entrance_.reset();
        if (!animating() && !cover_) gfx.frame({});
    }

    // While a created window has yet to be shown, keep a recent picture at hand.
    void expecting(double t) {
        for (size_t i = 0; i < veiled_.size();) {
            Veiled v = veiled_[i];
            bool out = !cloaked(v.h);
            if (!out && t - v.since < 3000 && IsWindow(v.h)) { ++i; continue; }
            veiled_.erase(veiled_.begin() + i);
            if (!out || !enabled(OPENING) || entrance_ || !IsWindowVisible(v.h) || !openable(v.h, true)) {
                letGo(v.h, *v.hiding);
                continue;
            }
            entrance_ = Entrance{v.h, t};
            wasAnimating_ = true;
            perform(t, v.hiding, "not on screen yet");
        }
        std::erase_if(expected_, [&](auto& e) { return t - e.second > 5000 || !IsWindow(e.first); });
        if (expected_.empty() || !desk.on()) return;
        // A program may prepare its window long before showing it. This tells sooner than the event does, and just in time.
        for (auto& [h, since] : expected_) {
            if (entrance_ || !IsWindowVisible(h) || cloaked(h) || !openable(h)) continue;
            Entrance e = {h, t};
            if (coverSpot(e, t)) enter(e);
        }
        if (t - lastLook_ < 8) return;
        lastLook_ = t;
        desk.look(gfx.dev.Get(), gfx.ctx.Get());
    }

    // ---- dragging

    void dragStarted(HWND h) {
        if (!enabled(DRAGGING) || rigid_.count(h) || find(h) || !eligible(h) || !visibleRect(h, dragRect_)) return;
        drag_ = h;
        dragSeen_ = nowMs();
        dragFrom_ = dragRect_;
        if (wobble_ && wobble_->h == h && !wobble_->handover) {  // caught while still settling, or in flight
            POINT p;
            GetCursorPos(&p);
            if (width(dragRect_) == width(wobble_->at) && height(dragRect_) == height(wobble_->at)) wobble_->at = dragRect_;
            wobble_->grab(p);
            return;
        }
        stopWobble();
        dragVersion_ = 0;
        if (cap.hwnd != h) {  // no recent image: wait for a new one
            if (snaps_.count(h)) dragVersion_ = snaps_[h].version;
            if (entrance_) return;  // that needs the capture for a moment longer; dragging() starts it then
            grab();
            if (!cap.start(h)) drag_ = nullptr;
        }
    }

    void dragEnded(HWND h) {
        if (drag_ == h) drag_ = nullptr;
        if (!wobble_ || wobble_->h != h || !wobble_->held) return;
        wobble_->held = false;
        throwIt(*wobble_);
    }

    // Lets go of a window. If it was moving fast, it flies on.
    void throwIt(Wobble& w) {
        RECT r, real;
        POINT p;
        MONITORINFO mi = {sizeof mi};
        if (w.slide <= 0 || !visibleRect(w.h, r) || width(r) != width(w.at) || height(r) != height(w.at) || !GetWindowRect(w.h, &real)) return;
        // Esc puts it back where it was. With Shift, programs such as FancyZones give it a place.
        if (EqualRect(&r, &dragFrom_) || (GetAsyncKeyState(VK_ESCAPE) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) return;
        Flight f;
        f.unit = GetDpiForWindow(w.h) / 96.f;
        double t = nowMs();
        w.speed(t, r, f.v);
        float speed = std::hypot(f.v[0], f.v[1]), most = 8 * f.unit;
        if (speed < 0.8f * f.unit) return;
        if (speed > most)
            for (auto& v : f.v) v *= most / speed;
        // With the pointer at the edge of a monitor, Windows is about to snap it.
        BOOL snaps = FALSE;
        SystemParametersInfoW(SPI_GETWINARRANGING, 0, &snaps, 0);
        if (snaps && GetCursorPos(&p) && GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi)) {
            int near_ = (int)(8 * f.unit);
            if (p.x < mi.rcMonitor.left + near_ || p.x >= mi.rcMonitor.right - near_ || p.y < mi.rcMonitor.top + near_) return;
        }
        for (auto& s : gfx.screens())
            if (GetMonitorInfoW(MonitorFromRect(&s, MONITOR_DEFAULTTONEAREST), &mi)) f.screens.push_back({s, mi.rcWork, gfx.scaleAt(s)});
        if (f.screens.empty()) return;
        f.pos[0] = (float)r.left, f.pos[1] = (float)r.top;
        f.size[0] = (float)width(r), f.size[1] = (float)height(r);
        f.slide = w.slide;
        f.bounce = w.bounce;
        f.border = {real.left - r.left, real.top - r.top, width(real), height(real)};
        f.since = t;
        w.sent = r;
        w.flight = f;
        logf("throw %p at %.1f, %.1f px/ms", (void*)w.h, f.v[0], f.v[1]);
    }

    // Moves the image of a thrown window on, and has the real one follow it. False once both are there.
    bool fly(Wobble& w, const RECT& real, double t, double dt) {
        Flight& f = *w.flight;
        if (!w.landed) {
            // A press on the window catches it.
            POINT p;
            bool caught = (GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON)) & 0x8000 && GetCursorPos(&p) &&
                          GetAncestor(WindowFromPoint(p), GA_ROOT) == w.h;
            if (caught || !f.step(dt) || t - f.since > 8000) w.landed = t;
        }
        w.at = f.at();
        // Not again until it has done what it was told, so that a slow program does not fall further and further behind.
        // With the Windows key down it may be about to be snapped, and a move that comes after that would push it away again.
        if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) {
            if (w.landed) w.landed = t;
            return true;
        }
        // The same if it has just been snapped, which `real` may not show yet.
        RECT now;
        bool same = GetWindowRect(w.h, &now) && width(now) == f.border.right && height(now) == f.border.bottom;
        if (same && !EqualRect(&w.sent, &w.at) && (EqualRect(&real, &w.sent) || t - w.sentAt > 50)) {
            w.sent = w.at;
            w.sentAt = t;
            SetWindowPos(w.h, nullptr, w.at.left + f.border.left, w.at.top + f.border.top, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
        if (!w.landed || (!EqualRect(&real, &w.at) && t - w.landed < 300)) return true;
        logf("landed at %ld, %ld after %.0f ms", real.left, real.top, t - f.since);
        return false;
    }

    // Starts the wobble once the window has really moved, without changing size: until then it may be a plain
    // click, a resize, or a maximized window on its way back to normal.
    void dragging() {
        if (HWND h = g_cannotHide.exchange(nullptr)) {
            logf("%p does not allow being hidden, so it will not wobble", (void*)h);
            rigid_.insert(h);
            if (wobble_ && wobble_->h == h) stopWobble();
        }
        RECT r;
        if (!drag_ || wobble_ || rigid_.count(drag_) || returning(drag_) || !visibleRect(drag_, r)) return;
        if (cap.hwnd != drag_ && !entrance_) {
            if (snaps_.count(drag_)) dragVersion_ = snaps_[drag_].version;
            if (!cap.start(drag_)) { drag_ = nullptr; return; }
        }
        if (entrance_ && entrance_->h == drag_) return;
        if (cap.hwnd == drag_) grab();
        if (width(r) != width(dragRect_) || height(r) != height(dragRect_)) { dragRect_ = r; return; }
        if (EqualRect(&r, &dragRect_)) return;
        auto it = snaps_.find(drag_);
        if (it == snaps_.end() || !it->second.srv || it->second.version == dragVersion_ || it->second.size.cx != width(r) ||
            it->second.size.cy != height(r)) { dragRect_ = r; return; }
        Tuning tune = tuning(DRAGGING, g_chosen[DRAGGING]);
        if (tune.mode != MODE_WOBBLE) return;  // switched off meanwhile
        POINT p;
        GetCursorPos(&p);
        Wobble w;
        w.h = drag_;
        w.srv = it->second.srv;
        w.at = dragRect_;
        w.stiff = tune.k[0];
        w.friction = tune.k[1];
        w.see = tune.k[2];
        w.shade = tune.k[3];
        w.slide = 350 * tune.k[4];
        w.bounce = tune.k[5];
        w.rest();
        w.grab(p);
        gfx.ctx->GenerateMips(w.srv.Get());
        wobble_ = w;
        g_wobbling = drag_;
        wasAnimating_ = true;
        logf("wobble %p", (void*)drag_);
    }

    bool wobbleMoving() {
        RECT r;
        return wobble_->handover || !wobble_->held || wobble_->frames < 3 || wobble_->unrest() > 0.05f || wobble_->seen != wobble_->see ||
               !visibleRect(wobble_->h, r) || !EqualRect(&r, &wobble_->at);
    }

    void wobbleFrame(double t, std::vector<Renderer::Item>& items) {
        Wobble& w = *wobble_;
        RECT r;
        // A new size means it was snapped, or moved to a monitor with another scale: the image no longer fits.
        if (!visibleRect(w.h, r) || width(r) != width(w.at) || height(r) != height(w.at)) {
            stopWobble();
            return;
        }
        double dt = w.last ? t - w.last : 0;
        w.last = t;
        if (w.frames > 1 && dt < 200) w.worst = std::max(w.worst, dt);  // longer means it was held still
        if (w.flight && !fly(w, r, t, dt)) w.flight.reset();
        if (!w.flight) w.at = r;
        if (w.held) w.track(t);
        if (w.handover) {
            // The shadow of the real window comes back with it, and two of them would be darker than one. So let one
            // fade in while the other fades out. The image stays, as the window needs a moment to repaint.
            w.rest();
            if (!w.back) {
                float next = std::min(1.f, w.real + (float)std::min(dt, 30.0) / 120);
                if (reveal(w.h, next)) w.real = next;
                if (w.real == 1 || t - w.handover > 400) {
                    w.real = 1;
                    w.back = t;
                    showAgain(w.h);
                }
            } else if (!w.leaving) {
                if (settled(w.h, w.back)) w.leaving = t;
            } else if (t - w.leaving >= 80) {
                logf("wobble done: %d frames, slowest %.1f ms", w.frames, w.worst);
                wobble_.reset();
                return;
            }
        } else {
            w.step(dt);
            float to = w.held ? w.see : 0, by = (float)std::min(dt, 50.0) / 200;
            w.seen = w.seen < to ? std::min(to, w.seen + by) : std::max(to, w.seen - by);
            if (!w.held && !w.flight && !w.seen && w.unrest() < 0.4f) {
                w.rest();
                w.handover = t;
                g_wobbling = nullptr;
                raiseSoon_ = true;  // keep the image over the real window while it repaints
            }
        }
        if (++w.frames == 1) raiseSoon_ = true;
        RECT box = {LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
        for (auto& n : w.x) {
            box.left = std::min(box.left, (LONG)n[0]);
            box.top = std::min(box.top, (LONG)n[1]);
            box.right = std::max(box.right, (LONG)n[0] + 1);
            box.bottom = std::max(box.bottom, (LONG)n[1] + 1);
        }
        Renderer::Item i = {w.srv.Get(), r, box, 0.0, MODE_WOBBLE};
        i.shadow = (1 - w.real) * w.shade;
        i.opacity = w.leaving ? (float)std::max(0.0, 1 - (t - w.leaving) / 80) : 1 - w.seen;
        i.nodes = w.x;
        items.push_back(i);
    }

    void showAgain(HWND h) {
        putBack(h);
        if (cap.hwnd == h) cap.stop();  // drop frames taken while it was hidden
        holdCapture_ = nowMs() + 200;
    }

    void stopWobble() {
        if (!wobble_) return;
        HWND h = wobble_->h;
        bool hidden = !wobble_->back;
        logf("wobble ended early: %d frames", wobble_->frames);
        wobble_.reset();
        g_wobbling = nullptr;
        if (hidden && IsWindow(h)) showAgain(h);
    }

    // ---- minimizing and restoring

    void minimizing(HWND h, DWORD time) {
        if (entrance_ && entrance_->h == h) stopEntrance();
        if (drag_ == h) drag_ = nullptr;
        if (wobble_ && wobble_->h == h) stopWobble();
        if (flow_ && flow_->land == h) stopFlow();
        if (auto s = snaps_.find(h); s != snaps_.end()) s->second.shown = false;
        if (!enabled(MINIMIZING)) return;
        if (Anim* a = find(h)) {  // minimized again halfway through a restore: turn around
            a->dir = 1;
            a->handover = 0;
            a->waiting = false;
            return;
        }
        if (cap.hwnd == h) grab();
        auto it = snaps_.find(h);
        if (it == snaps_.end() || !it->second.srv) {
            logf("minimize %p: no snapshot, not animated", (void*)h);
            return;
        }
        Anim a = {h, 1, 0.0};
        int style = it->second.style = pick(MINIMIZING);
        a.tune = tuning(MINIMIZING, style);
        if (g_durationMs > 0) a.tune.ms = g_durationMs;
        if (!target(h, a.tgt)) {
            logf("minimize %p: taskbar button not known yet, not animated", (void*)h);
            return;
        }
        a.win = it->second.rect;
        a.srv = it->second.srv;
        it->second.used = nowMs();
        if (nativeOn_) {
            // Minimized by a shortcut before the Windows animation could be turned off again. Hide the real
            // window at once, so that it is not seen shrinking behind ours.
            armLater(h);
            resizeUntil_ = 0;
            nativeOn_ = false;
            setMinAnimate(0);
        }
        bool covered = cover_ == h;
        if (covered) cover_ = nullptr;  // the animation takes over from the same image
        anims_.push_back(a);
        wasAnimating_ = true;
        logf("minimize %p: %ls, event was %ld ms old, covered=%d, image %ldx%ld for window %ldx%ld", (void*)h, g_effects[MINIMIZING].effects[style].name, (long)(GetTickCount() - time),
             covered, it->second.size.cx, it->second.size.cy, width(a.win), height(a.win));
    }

    void restoring(HWND h) {
        if (Anim* a = find(h)) {  // restored halfway through a minimize: turn around
            a->dir = -1;
            return;
        }
        auto it = snaps_.find(h);
        if (it != snaps_.end()) it->second.shown = true;
        if (returning(h) || (flow_ && flow_->land == h)) return;  // Alt+Tab brings it back itself
        if (!GetPropW(h, kProp) || it == snaps_.end() || !it->second.srv || !enabled(MINIMIZING)) {
            putBack(h);
            return;
        }
        Anim a = {h, -1, 1.0};
        // With Random, a window comes back the way it went.
        bool same = chosen(MINIMIZING).mode == MODE_RANDOM && it->second.style;
        a.tune = tuning(MINIMIZING, same ? it->second.style : pick(MINIMIZING));
        if (g_durationMs > 0) a.tune.ms = g_durationMs;
        a.srv = it->second.srv;
        a.win = it->second.rect;
        a.waiting = true;
        a.turned = 1;
        a.mips = true;
        a.since = nowMs();
        a.ticket = bar.request(h);  // buttons may have moved while it was minimized
        gfx.ctx->GenerateMips(a.srv.Get());
        anims_.push_back(a);
        wasAnimating_ = true;
        logf("restore %p: mode %d", (void*)h, a.tune.mode);
    }

    void advance(Anim& a, double t) {
        // Once the first frames are out, hide the minimized window, ready for its restore.
        if (a.dir > 0 && a.frames == 2) {  // armLater waits if it is not quite minimized yet
            armLater(a.h);
        }
        if (a.waiting) {
            bool have = target(a.h, a.tgt), placed = visibleRect(a.h, a.win);
            if (placed && have) a.waiting = false;
            else if (t - a.since > 400) { a.waiting = false; a.p = 0; }  // give up and just show it
            a.last = t;
            return;
        }
        if (a.dir < 0) {
            visibleRect(a.h, a.win);  // follow the window if it moves meanwhile
            // The button may have moved while minimized. Early on, the switch is too small to see.
            RECT r;
            unsigned stamp = 0;
            if (a.p > 0.85 && target(a.h, r, &stamp) && (int)(stamp - a.ticket) >= 0) a.tgt = r;
        }
        double dt = a.last ? t - a.last : 0;
        a.last = t;
        if (a.frames > 1) a.worst = std::max(a.worst, dt);
        double skip = std::clamp(dt - 15, 0.0, 100 - a.forgiven);  // a brief hitch should pause it, not make it jump
        a.forgiven += skip;
        double ms = std::min(dt - skip, 250.0);
        a.p = std::clamp(a.p + a.dir * ms / a.tune.ms, 0.0, 1.0);
        if (a.tune.mode == MODE_PLANE) steer(a, ms);
        ++a.frames;
    }

    // A paper plane that is called back in mid-air turns around. Only while it flies, as the folds depend on where the
    // nose is, and only if there is time for it before it lands.
    static void steer(Anim& a, double ms) {
        double to = a.dir < 0 ? 1 : 0, folding = a.tune.k[0], togo = std::abs(to - a.turned);
        if (!togo || a.p <= folding) return;
        double left = (a.dir < 0 ? a.p - folding : 1 - a.p) * a.tune.ms, turn = std::min(300.0, 0.4 * (1 - folding) * a.tune.ms);
        if (togo == 1 && left < turn) return;
        double by = std::min(togo, ms / std::max(1.0, std::min(turn, left / togo)));
        a.turned += to > a.turned ? by : -by;
    }

    bool finished(Anim& a) {
        if (!IsWindow(a.h)) return true;
        if (a.waiting) return false;
        if (a.dir > 0 && a.p >= 1) {
            if (IsIconic(a.h)) armLater(a.h);
            else putBack(a.h);
            logf("minimize done: %d frames, slowest %.1f ms, armed=%d", a.frames, a.worst, GetPropW(a.h, kProp) != nullptr);
            return true;
        }
        if (a.dir < 0 && a.p <= 0) {
            if (!a.handover) {
                a.handover = nowMs();
                gfx.raise();  // the restored window may be on top of us; cover it while it repaints
                putBack(a.h);
                if (cap.hwnd == a.h) cap.stop();  // drop frames taken while it was transparent
                holdCapture_ = nowMs() + 200;
            }
            if (settled(a.h, a.handover)) {
                logf("restore done: %d frames, slowest %.1f ms", a.frames, a.worst);
                return true;
            }
        }
        return false;
    }

    std::map<HWND, Snapshot> snaps_;
    std::vector<Anim> anims_;
    std::map<HWND, std::shared_ptr<std::atomic<double>>> returning_;  // being made visible again; when that was done, or 0
    std::vector<HWND> prime_;
    double primeStart_ = 0;
    double lastFrameEnd_ = 0, warmUntil_ = 0, awakeUntil_ = 0, lastLook_ = 0;
    bool wasAnimating_ = false;
    std::vector<Ghost> ghosts_;
    std::optional<Wobble> wobble_;
    std::optional<Entrance> entrance_;
    std::vector<std::pair<HWND, double>> expected_;  // created, but not shown yet
    std::vector<Veiled> veiled_;
    std::map<HWND, double> hidden_;                  // hidden a moment ago
    std::optional<Flow> flow_;
    std::vector<HWND> recent_;  // the windows, by when they were last used
    int corner_ = -1;           // the corner that the pointer is in, since when, and where it was when that had an effect
    double cornerSince_ = 0;
    bool cornerDone_ = false;
    POINT cornerPoint_ = {};
    HWINEVENTHOOK createHook_ = nullptr;
    double deskRetry_ = 0;
    HWND drag_ = nullptr;      // window being moved or resized by the user
    RECT dragRect_ = {}, dragFrom_ = {};  // where it is, and where it was to begin with
    double dragSeen_ = 0;
    unsigned dragVersion_ = 0;  // its image is too old to use while it has this version
    std::set<HWND> rigid_;     // windows that do not allow being hidden
    Hint hint_;
    HWND cover_ = nullptr;  // window currently covered by its own image
    double coverSince_ = 0, coverHeld_ = 0;
    unsigned coverDrawn_ = 0;
    bool armedPress_ = true, raiseSoon_ = false;
    double resizeUntil_ = 0, resizedAt_ = -1e9;
    bool nativeOn_ = false;
    HWND hitWindow_ = nullptr;
    POINT hitPoint_ = {};
    int hitPart_ = HTNOWHERE;
    double lastPoll_ = 0, nextTarget_ = 0, holdCapture_ = 0;
    HWND sized_ = nullptr;     // for refresh(): the captured window, its size, and when to check the image against it
    SIZE size_ = {};
    double refreshAt_ = 0;
};

// ---------------------------------------------------------------- entry point

static int guard(DWORD pid, int minAnimate) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (p) {
        WaitForSingleObject(p, INFINITE);
        CloseHandle(p);
    }
    // A newer instance looks after its own windows and settings.
    if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kMutex)) { CloseHandle(m); return 0; }
    setMinAnimate(minAnimate);
    repairAll();
    return 0;
}

// From when it was called Genie. Both at once would do everything twice.
static bool closeGenie() {
    HWND h = FindWindowW(L"GeniePrototype.Messages", nullptr);
    if (!h) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(h, WM_CLOSE, 0, 0);
    bool closed = p && WaitForSingleObject(p, 5000) == WAIT_OBJECT_0;
    if (p) CloseHandle(p);
    return closed;
}

// Starts Wompiz anew with the same options, after the graphics driver was restarted or replaced.
static void restart(int argc, wchar_t** argv, int count) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L'"' + std::wstring(exe) + L'"';
    for (int i = 1; i < argc; ++i) {
        if (!lstrcmpW(argv[i], L"--restarted")) { i += 2; continue; }
        cmd += L" \"" + std::wstring(argv[i]) + L'"';
    }
    cmd += L" --restarted " + std::to_wstring(GetCurrentProcessId()) + L' ' + std::to_wstring(count);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    loadSettings();
    int restarts = 0;  // in quick succession
    ULONGLONG began = GetTickCount64();
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--guard" && i + 2 < argc) return guard(_wtoi(argv[i + 1]), _wtoi(argv[i + 2]));
        if (a == L"--quit") {
            if (HWND h = FindWindowW(kMsgClass, nullptr)) PostMessageW(h, WM_CLOSE, 0, 0);
            return 0;
        }
        if (a == L"--startup" && i + 1 < argc) return setStartsWithWindows(std::wstring(argv[i + 1]) == L"on") ? 0 : 1;
        if (a == L"--repair") {
            repairAll();
            setMinAnimate(1);
            return 0;
        }
        if (a == L"--duration" && i + 1 < argc) g_durationMs = std::clamp(_wtoi(argv[++i]), 50, 10000);
        else if (a == L"--always-ready") g_alwaysReady = true;
        else if (a == L"--target" && i + 1 < argc) swscanf(argv[++i], L"%ld,%ld", &g_fixedTarget.x, &g_fixedTarget.y);
        else if (a == L"--restarted" && i + 2 < argc) {
            restarts = _wtoi(argv[i + 2]);
            if (HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, _wtoi(argv[i + 1]))) {
                WaitForSingleObject(p, 10000);
                CloseHandle(p);
            }
            i += 2;
        }
    }
    for (int i = 1; i + 1 < argc && !g_log; ++i) {
        if (!lstrcmpW(argv[i], L"--log")) g_log = _wfopen(argv[i + 1], restarts ? L"a" : L"w");
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutex);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // Already running: open its settings, which is what starting it again most likely means.
        if (HWND h = FindWindowW(kMsgClass, nullptr)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(h, WM_OPENSETTINGS, 0, 0);
        }
        return 0;
    }
    // Genie's own mark. With it, a Genie started now stops at once, and the guard of the one closed here leaves everything to Wompiz.
    CreateMutexW(nullptr, FALSE, L"Local\\GeniePrototype.Running");
    if (!closeGenie()) {
        MessageBoxW(nullptr, L"Wompiz is the new name of Genie, which is still running. Quit Genie first.", L"Wompiz", MB_OK | MB_ICONWARNING);
        return 1;
    }
    takeOverStartup();
    repairAll();  // left over from a run that was killed together with its guard

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);  // it sleeps nearly always, but must react at once
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    RoInitialize(RO_INIT_MULTITHREADED);
    WNDCLASSW wc = {};
    wc.hInstance = inst;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);  // for Alt+Tab, when the overlay takes the mouse; without one it would look busy
    wc.lpszClassName = kOverlayClass;
    RegisterClassW(&wc);

    int exitCode = 0;
    {
        std::optional<App> holder;
        // A driver that is being replaced can take a while to come back.
        for (int tries = restarts ? 30 : 1; !holder; --tries) {
            holder.emplace();
            if (holder->init(inst)) break;
            holder->bar.stop();
            holder.reset();
            if (tries > 1) { Sleep(1000); continue; }
            MessageBoxW(nullptr, L"Wompiz could not start its graphics. Run it with --log wompiz.log for details.", L"Wompiz", MB_OK | MB_ICONERROR);
            return 1;
        }
        App& app = *holder;

        int minAnimate = getMinAnimate();
        wchar_t exe[MAX_PATH], cmd[MAX_PATH + 64];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        swprintf(cmd, MAX_PATH + 64, L"\"%ls\" --guard %lu %d", exe, GetCurrentProcessId(), minAnimate);
        STARTUPINFOW si = {sizeof si};
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            // Without the guard a crash could leave windows invisible, so do not run.
            app.shutdown();
            MessageBoxW(nullptr, L"Wompiz could not start its guard process.", L"Wompiz", MB_OK | MB_ICONERROR);
            return 1;
        }
        CloseHandle(pi.hThread);

        g_userAnimates = minAnimate != 0;
        setMinAnimate(0);
        startUi(inst);
        startWeather();
        startTools();
        HWINEVENTHOOK hook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, onWinEvent, 0, 0,
                                             WINEVENT_OUTOFCONTEXT);
        HWINEVENTHOOK hook2 = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, onWinEvent, 0, 0,
                                              WINEVENT_OUTOFCONTEXT);
        HWINEVENTHOOK hook3 = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr, onWinEvent, 0, 0,
                                              WINEVENT_OUTOFCONTEXT);
        HWINEVENTHOOK hook4 = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, nullptr, onWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
        logf("running, effects: %ls, %ls, %ls, %ls, %ls; system minimize animation was %d", chosen(MINIMIZING).name, chosen(CLOSING).name,
             chosen(OPENING).name, chosen(DRAGGING).name, chosen(SWITCHING).name, minAnimate);
        srand(GetTickCount());

        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        while (g_running) {
            MSG m;
            g_atOnce = [&] { app.handleEvents(); };
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_SWITCHKEY && !m.hwnd) app.switchKey((SwitchKey)m.wParam);
                if (m.message == WM_LBUTTONDOWN || m.message == WM_MOUSEWHEEL || m.message == WM_MOUSEMOVE) app.switchMouse(m);
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            g_atOnce = nullptr;
            if (g_displayChanged.exchange(false)) {
                app.stopFlow();
                if (!app.gfx.displayChanged()) app.lost = true;
                app.desk.stop();  // comes back by itself
            }
            app.handleEvents();
            app.watch();
            app.poll();
            if (app.lost) { exitCode = 2; break; }
            if (app.needsFrame()) {
                app.lost = !app.renderFrame();
            } else {
                // Look more often while the pointer is somewhere that matters, to catch the press in time.
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)(10000 * app.waitTime());
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
        }

        CloseHandle(timer);
        UnhookWinEvent(hook);
        UnhookWinEvent(hook2);
        UnhookWinEvent(hook3);
        UnhookWinEvent(hook4);
        stopTools();
        stopWeather();
        app.shutdown();  // before the settings window goes: it may be hidden, and must be running to be un-hidden
        setMinAnimate(minAnimate);
        stopUi();
        if (exitCode == 2) TerminateProcess(pi.hProcess, 0);  // everything is back in place, and the next Wompiz brings its own guard
        CloseHandle(pi.hProcess);
    }
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    if (exitCode == 2) {
        restarts = GetTickCount64() - began < 60000 ? restarts + 1 : 1;
        logf("the graphics device was lost");
        if (restarts <= 5) restart(argc, argv, restarts);
        else MessageBoxW(nullptr, L"Wompiz has stopped, because the graphics driver keeps failing.", L"Wompiz", MB_OK | MB_ICONERROR);
    }
    if (FILE* f = g_log) {
        g_log = nullptr;
        fclose(f);
    }
    if (g_jobs) TerminateProcess(GetCurrentProcess(), exitCode);  // still waiting for a stuck program; the guard puts its window right
    return exitCode;
}
