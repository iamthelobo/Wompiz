// Tray icon and settings window. They run on their own thread, so an open menu or a dragged
// slider can never hold up an animation.
#pragma once
#include <windows.h>
#include <atomic>

inline constexpr wchar_t kMsgClass[] = L"Wompiz.Messages";
inline constexpr wchar_t kSettingsClass[] = L"Wompiz.Settings";
inline constexpr UINT WM_OPENSETTINGS = WM_APP + 2;

inline constexpr int kDefaultMs = 450;  // of the minimize effect, in files from before each effect had its own

inline std::atomic<double> g_durationMs{0};           // --duration: length of the minimize effect for this run, if not 0
inline std::atomic<bool> g_running{true};
inline std::atomic<bool> g_displayChanged{false};
inline std::atomic<HWND> g_preview{nullptr};          // window about to minimize or close itself, to show the effect

inline std::atomic<HWND> g_reopening{nullptr};        // window about to hide and open again, to show the opening effect
inline std::atomic<bool> g_trySwitching{false};       // show how Alt+Tab looks, without switching

int repairAll();        // main.cpp
void logf(const char* format, ...);
void loadSettings();    // reads wompiz.ini, next to wompiz.exe
bool startsWithWindows();
bool setStartsWithWindows(bool on);
void takeOverStartup();  // from when it was called Genie
bool startUi(HINSTANCE inst);
void stopUi();
