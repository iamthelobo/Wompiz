// What can be done to windows and the screen with the scroll wheel: rolling a window up into its title bar, making it
// see-through, and zooming in. And darkening everything but the window in use.
#pragma once
#include <windows.h>

void startTools();
void stopTools();

// These are in main.cpp, with the rest of what is done to other programs' windows. Each window carries what it takes to
// undo it, so that nothing is left behind, not even after a crash. They may have to wait for the program.
int fadedTo(HWND h);               // how much of it is seen, from 0 to 255; -1 if it cannot be faded
bool fade(HWND h, int to);         // 255: as it was
int rolledFrom(HWND h);            // its height before it was rolled up, or 0
bool markRolled(HWND h, int from);  // 0: it no longer is
bool usable(HWND h);               // a normal window, and not a game or a video that fills the screen
