# Wompiz

Compiz-style window effects for Windows 11, with nothing injected into other programs. C++ and Direct3D 11.
A prototype. Inspired by Compiz, but not affiliated with it. Wompiz was called Genie at first.

![A window minimizing, burning, folding into a paper plane, wobbling and dissolving into code](docs/wompiz.gif)

- **Minimizing:** Genie (as on macOS), Magic Lamp (the same with waves), Zoom, Spin, Flip, Swirl, Dream, Paper Plane, Bounce
  or Ribbons, in and out of the taskbar button.
- **Closing:** Burn, Explode, Fold, Beam Up, Domino, Dream, Glide, Roll Up, TV Off, Melt, Pixelate, Blinds, Shredder,
  Helix, Code Rain, Black Hole, Shatter, Sand, Page Curl or Glitch.
- **Opening:** Zoom, Glide In, Unfold, Unroll, Blinds, Assemble, Burn In, Beam Down, TV On, Code Rain, Black Hole,
  Unshatter, Sand, Page Curl or Glitch. Off until you pick one.
- **Dragging:** wobbly windows, in three strengths. Let go of one while it moves fast, and it can glide on and bounce off the edges. Throwing is
  off until you turn it up.
- **Switching:** Alt+Tab as Cover Flow or Exposé. Off until you pick one.
- **Hot corners:** push the mouse into a corner of the screen for Exposé or the desktop. Off until you pick one.

Every effect has its own settings. Minimizing, closing and opening can also be set to Random, a different effect each
time; a minimized window then comes back with the effect it was minimized with.

Minimizing:

![The ten minimizing effects](docs/minimizing.png)

Closing:

![The twenty closing effects](docs/closing.png)

## Download

Get the zip from the [latest release](https://github.com/iamthelobo/Genie/releases/latest), unpack it to a folder where it can
stay, and run `wompiz.exe`. There is no installer. It needs 64-bit Windows 11.

The program is not signed, so Windows may show "Windows protected your PC" the first time. "More info", then "Run anyway",
starts it. If you would rather not, build it yourself: it takes one command (see below).

To remove it, untick "Start Wompiz when I sign in", quit Wompiz from its icon, and delete the folder.

## Use

Run `wompiz.exe`. It sits in the notification area (the icon may be in the overflow menu). Double-click the
icon for settings, or right-click it for a menu with Settings and Quit. Starting Wompiz again while it is
running also opens the settings.

The settings window has a tab each for minimizing, closing, opening, dragging and switching, which also shows the effect chosen there. In a tab,
pick an effect from the list, or turn it off ("Windows' own", "Off"). Its sliders are below: its length, and what makes it
look the way it does, such as flame height and colour for Burn. Colour sliders show the colours themselves; click the colour next to one
for any other, white and black included, or to type a code such as `#FF8014`. "Try it" plays
the effect on the settings window itself. "Reset this effect" puts one effect back to its defaults, "Reset all effects"
everything.

With Cover Flow or Exposé, hold Alt and press Tab to go through your windows, or Shift+Tab to go back. The arrow keys and
the mouse wheel do the same. Exposé shows the windows of every monitor on that monitor; the arrow keys go to the window that lies that way, also
from one monitor to the next, and pointing at a window selects it. Let go of Alt, press Enter or click a window to switch to it. Esc, or a click beside the windows, leaves
everything as it was. A quick Alt+Tab switches at once, without showing anything.

To throw windows, turn up "Throw distance" in the Dragging tab. It is part of the wobble, and each strength has its own. Then flick a window by its
title bar and let go. It glides on, also to the next monitor, and stops above the taskbar and inside the outer edges of the desktop. "Bounce at
edges" says how hard it bounces off them; at 0% it stays there. Click the window to catch it. A window that you let go slowly stays where it is, and
so does one let go with Shift held. With the pointer at the edge of a screen, Windows snaps it as usual.

Hot corners, at the bottom of the settings window, work whichever Alt+Tab you use. Hold the mouse in the corner for a moment. Exposé
then stays up without any key: click a window, or use the arrow keys and Enter. The corner again, Esc, or a click beside the windows
closes it. Show desktop brings the windows back the second time. Pressing a mouse button in the corner does what it always did.

Everything is saved in `wompiz.ini`, next to `wompiz.exe` (or, if that folder is protected, in
`%APPDATA%\Wompiz`): the chosen effects under `[Wompiz]`, and what you changed under
one heading per effect, such as `[Closing.Burn]`, and the hot corners under `[Corners]`. Settings from older versions are carried over.

To go from Genie to Wompiz, put `wompiz.exe` in the folder where `genie.exe` is and run it. It closes Genie if that is running, copies the settings
from `genie.ini`, and starts with Windows if Genie did. After that, `genie.exe` and `genie.ini` can be deleted.

"Start Wompiz when I sign in" adds this copy of `wompiz.exe` to your Windows startup list (the per-user `Run` key). It
can also be switched off in Task Manager under Startup apps. If you move the folder, tick it again.

| Option | Effect |
| --- | --- |
| `--duration 450` | Length of the minimize effect in milliseconds (50 to 10000) for this run, instead of the saved one |
| `--always-ready` | Keep the overlay on standby all the time (see below) |
| `--log wompiz.log` | Write a log, including frame timings |
| `--quit` | Close the running copy |
| `--startup on` or `off` | Start with Windows, or stop doing so |
| `--repair` | Un-hide any window left hidden, and turn the Windows minimize animation on |
| `--target x,y` | Aim at a fixed screen position (for testing) |

## Build

    powershell -ExecutionPolicy Bypass -File build.ps1

This uses a portable compiler, which is not part of this repository: download `llvm-mingw-20261215-ucrt-x86_64.zip` from
https://github.com/mstorsjo/llvm-mingw/releases and unpack it into `tools\`, so that there is a folder
`tools\llvm-mingw-20261215-ucrt-x86_64\bin`. Nothing needs to be installed.

The code is in `src\`: `main.cpp` is the engine, `effects.h` lists the effects and their settings, `shaders.h` draws them, `switcher.cpp` has the keys and the window list for Alt+Tab, `ui.cpp` is the tray icon and settings window. The icon is drawn by
`assets\make-icon.ps1`; run that again after changing it, then build.

## How it works

1. The active window is captured continuously, because once a window is minimized there is
   nothing left to capture. Windows already open are captured once at startup.
2. When Windows reports a minimize, that image is drawn on a click-through overlay and warped
   towards the taskbar button, which is found through UI Automation. As in Compiz, the sides
   finish narrowing at the near edge of the button and the window carries on to its far edge. Wompiz also
   fades it out over that distance, so it melts into the button instead of ending in a hard line.
3. While minimized, the real window is made fully transparent. When it is restored it stays
   invisible until the reverse animation ends.

**Closing** works the same way, from the last image of the window, once Windows reports that it is gone. Windows' own closing
fade still plays underneath.

**Opening** plays a closing effect backwards. Windows reports a window when it is created, usually a little before it is on
screen. Wompiz then covers that spot with a picture of what is there already, so the window can appear and be made all but
transparent without being seen. Its first image starts the effect, and the image stays live while it plays. If a program does not
answer within 0.6 seconds, or cannot be hidden, its window simply opens. For the picture, Wompiz has Windows keep the current
contents of each screen at hand (desktop duplication) while an opening effect is chosen. They stay in graphics memory, and are
never saved or sent anywhere. Everyone has to wait while Windows is showing a window, so after a click or the Enter key, which
is how programs are mostly started, Wompiz keeps a recent picture ready for three seconds.

**Dragging:** when a window starts to move, its image is drawn over it on a 4 x 4 grid of weights joined by springs, and the
real window is made all but transparent (1/255, so that it can still be clicked). The model, and the values used for "Wobbly",
follow Compiz's wobbly plugin; the code is new. Once the springs settle, the real window
fades back in underneath while the drawn shadow fades out, so that there are never two shadows at once.

A thrown window keeps the speed it had over the last 50 milliseconds. The image flies ahead and the real window follows, one move at a time, so that
a slow program does not fall behind. While the Windows key is down the real window waits, as it may be about to be snapped.

**Switching:** while Cover Flow or Exposé is chosen, or a hot corner has opened Exposé, a keyboard hook catches Alt+Tab. It sees every key press, as such hooks do, but only acts
on Alt+Tab and the keys used with it, and keeps or logs none of them. The windows are drawn from their last images. Each is then
captured once more in the background, and the active one stays live. A window that cannot be captured, or has been minimized since
before Wompiz started, is shown as a card with its icon.

Windows only reports a minimize once the window is already disappearing, and a large program can be
gone for 10 ms or more before anything can be drawn. So when the mouse is pressed on a window's title
bar buttons or on a taskbar, or the Windows key is held, Wompiz first covers the window with an
identical live image. The window then vanishes unseen behind it, and the animation starts from there.

Each monitor has its own overlay, shown only when needed. A minimize that comes with no such warning,
for example when a program minimizes itself, can still show a short gap. `--always-ready` keeps the
overlay on standby, which shortens that gap but does not remove it. Its effect on windowed games and
battery life has not been measured.

Two things are changed while Wompiz runs, and both are undone when it quits:

- **The Windows minimize/maximize animation is mostly off.** Windows has one setting for both. Wompiz turns
  it on for a moment when a window may be maximized, restored down or snapped (title bar, maximize
  button, Win+arrows), so those use the normal Windows animation. If you had turned this setting off
  yourself, it stays off. It is never saved, so signing out also resets it.
- **Minimized windows, and windows being dragged or opened, are transparent.** A second `wompiz.exe` process waits for the first to end
  and un-hides them if it crashes. If both are killed, start Wompiz again or run `wompiz.exe --repair`.

## Known limits

- A program that maximizes itself, without a click or shortcut, does so without animation.
- The image is a still, so video pauses during an animation, and for as long as a window is being dragged.
- A thrown window does not cross to a monitor with another scale, as it would change size on the way. It bounces off instead.
- Only the title bar drag that Windows itself provides wobbles. Dialogs, windows being resized, and programs running as
  administrator do not.
- A program closed by other means than its close button (Alt+F4, its menu) may blink for a moment before the effect.
- A window that opens appears later than it would without an effect, by the length of the effect and about a tenth of a second.
- The edge or title bar of an opening window may, now and then, show for one screen refresh before the effect. This is mostly
  down to programs that show their window the very moment they create it.
- Always-on-top windows open without an effect: nothing can be laid over them in time, so they would flash first.
- Windows that fade themselves in open without an effect.
- If the graphics driver is restarted or updated, Wompiz restarts itself, which closes its settings window.
- When several windows open at the same moment, only one of them gets the effect. Dialogs, and windows on a rotated screen, open as usual.
- The window's shadow is missing during the animation.
- Pop-ups that belong to a window appear before the window does on restore.
- Programs running as administrator minimize with the effect but restore without it.
- Fullscreen games and windows that block screen capture are skipped.
- While a fullscreen program or one running as administrator is active, Alt+Tab is Windows' own. So is Ctrl+Alt+Tab.
- Cover Flow and Exposé show only the windows of the current virtual desktop. Cover Flow shows all of them on one monitor.
- With several monitors, only the outer corners of the desktop are hot corners, and none are while a fullscreen program is active.
- Taskbars on the left or right edge are not handled.

## License

MIT, see [LICENSE](LICENSE).
