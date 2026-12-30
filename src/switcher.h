// Alt+Tab: its keys, which windows there are to switch between, and their names and icons as pictures.
// How it looks is up to the engine, in main.cpp.
#pragma once
#include <windows.h>
#include <vector>

// What the keys ask for. They come to the engine's thread as WM_SWITCHKEY, with one of these as wParam.
enum SwitchKey { SWITCH_NEXT, SWITCH_PREVIOUS, SWITCH_COMMIT, SWITCH_CANCEL, SWITCH_UP, SWITCH_DOWN, SWITCH_PICTURES };
inline constexpr UINT WM_SWITCHKEY = WM_APP + 3;

void watchKeys(bool on);  // takes Alt+Tab over from Windows, or gives it back; for the engine's thread only
void keysDone();          // the switcher has gone without the keys having had a part in it

HWND switchable(HWND h);  // the window that Alt+Tab lists for this one: itself, its owner, or none
std::vector<HWND> switchableWindows(const std::vector<HWND>& recent);  // the one used last comes first
void activate(HWND h);    // may take as long as the window's program does

struct Picture {
    int w = 0, h = 0;
    std::vector<DWORD> pixels;  // premultiplied
};
Picture namePicture(HWND h, float unit, int widest);        // its icon and title
Picture blankPicture(HWND h, float unit, int w, int height);  // stands in for a window there is no image of

bool fullscreen(HWND h);  // main.cpp
