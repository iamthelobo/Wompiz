// Every effect and everything about it that can be tuned. The engine, the settings window and
// wompiz.ini all go by this table, so adding an effect means adding a line here and drawing it in shaders.h.
#pragma once
#include <atomic>
#include <vector>

enum Mode { MODE_NONE = -1, MODE_GENIE, MODE_LAMP, MODE_ZOOM, MODE_SPIN, MODE_WOBBLE, MODE_BURN, MODE_EXPLODE, MODE_FOLD,
            MODE_FLIP, MODE_SWIRL, MODE_DREAM, MODE_BEAM, MODE_DOMINO, MODE_GLIDE, MODE_ROLL, MODE_PLANE, MODE_BOUNCE, MODE_RIBBONS, MODE_TV, MODE_MELT, MODE_PIXELATE, MODE_BLINDS, MODE_SHRED,
            MODE_HELIX, MODE_RAIN, MODE_HOLE, MODE_SHATTER, MODE_SAND, MODE_PEEL, MODE_GLITCH, MODE_COVER, MODE_EXPOSE, MODE_RING, MODE_STACK, MODE_SNOW, MODE_RAINFALL, MODE_LEAVES, MODE_FIREFLIES, MODE_FIREWORKS,
            MODE_FIRE, MODE_SPARKS, MODE_ICE, MODE_NEON, MODE_STARDUST, MODE_ROLLUP, MODE_FADE, MODE_DIM, MODE_MAGNIFY, MODE_RANDOM };

enum Unit { AS_SECONDS, AS_PERCENT, AS_PIXELS, AS_COUNT, AS_DECIMAL, AS_TURNS, AS_DEGREES, AS_HUE, AS_PERCENT_OR_OFF, AS_TIMES };

struct Param {
    const wchar_t *key, *label;
    float lo, hi, def, step;
    Unit unit;
    unsigned base = 0;  // for a hue: the colour at 0 degrees, 0xRRGGBB, as in shaders.h
};

struct Effect {
    const wchar_t *key, *name;
    Mode mode;
    std::vector<Param> params;  // the length, if it has one, comes first; the shader gets the next four as k.xyzw
    const wchar_t* note = L"";  // shown when there is nothing to tune
};

enum { MINIMIZING, CLOSING, OPENING, DRAGGING, SWITCHING, ROLLING, FADING, DIMMING, ZOOMING, WEATHER, DRAWING, POINTER, CATEGORIES };
inline constexpr int kMaxParams = 6, kMaxEffects = 24;

struct Category {
    const wchar_t *key, *label;
    int fallback;
    std::vector<Effect> effects;  // the first always means "leave it to Windows"
};

inline Param lengthOf(float seconds, float longest = 3) { return {L"Length", L"Length", 0.1f, longest, seconds, 0.01f, AS_SECONDS}; }
inline Param fadeFrom(float percent) { return {L"Fade", L"Start fading at", 0, 95, percent, 1, AS_PERCENT}; }
inline Param hueOf(const wchar_t* label, unsigned base) { return {L"Colour", label, 0, 360, 0, 1, AS_HUE, base}; }
inline std::vector<Param> springs(float stiffness, float friction) {
    return {{L"Stiffness", L"Stiffness", 0.5f, 20, stiffness, 0.1f, AS_DECIMAL},
            {L"Friction", L"Friction", 0.3f, 12, friction, 0.1f, AS_DECIMAL},
            {L"SeeThrough", L"See-through", 0, 80, 0, 1, AS_PERCENT},
            {L"Shadow", L"Shadow", 0, 200, 100, 1, AS_PERCENT},
            {L"Throw", L"Throw distance", 0, 300, 0, 5, AS_PERCENT_OR_OFF},
            {L"Bounce", L"Bounce at edges", 0, 90, 50, 1, AS_PERCENT}};
}

inline const Category g_effects[CATEGORIES] = {
    {L"Minimizing", L"&Minimizing", 1, {
        {L"Windows", L"Windows Default", MODE_NONE, {}, L"The default Windows animation is used. There is nothing to tune."},
        {L"Genie", L"Genie", MODE_GENIE, {lengthOf(0.45f),
            {L"Bend", L"Bend before sliding", 0, 60, 25, 1, AS_PERCENT},
            {L"Tip", L"Width at the button", 30, 300, 100, 1, AS_PERCENT},
            {L"Curve", L"Curve", 50, 200, 100, 1, AS_PERCENT}}},
        {L"MagicLamp", L"Magic Lamp", MODE_LAMP, {lengthOf(0.45f),
            {L"WaveSize", L"Wave size", 0, 200, 60, 1, AS_PIXELS},
            {L"Waves", L"Number of waves", 0.5f, 5, 1.6f, 0.1f, AS_DECIMAL},
            {L"WaveSpeed", L"Wave speed", 0, 5, 1.5f, 0.1f, AS_DECIMAL}}},
        {L"Zoom", L"Zoom", MODE_ZOOM, {lengthOf(0.45f), fadeFrom(75),
            {L"Arc", L"Curved path", -100, 100, 0, 1, AS_PERCENT}}},
        {L"Spin", L"Spin", MODE_SPIN, {lengthOf(0.45f), fadeFrom(75),
            {L"Turns", L"Turns", -5, 5, 1, 0.5f, AS_TURNS}}},
        {L"Flip", L"Flip", MODE_FLIP, {lengthOf(0.6f), fadeFrom(75),
            {L"Flips", L"Flips", 0.5f, 5, 1, 0.5f, AS_TURNS},
            {L"Depth", L"Depth", 0, 200, 100, 1, AS_PERCENT}}},
        {L"Swirl", L"Swirl", MODE_SWIRL, {lengthOf(0.65f), fadeFrom(80),
            {L"Twist", L"Twist", -4, 4, 1.2f, 0.1f, AS_TURNS}}},
        {L"Dream", L"Dream", MODE_DREAM, {lengthOf(0.6f), fadeFrom(30),
            {L"WaveSize", L"Wave size", 0, 150, 45, 1, AS_PIXELS},
            {L"Waves", L"Number of waves", 0.5f, 8, 3, 0.1f, AS_DECIMAL}}},
        {L"PaperPlane", L"Paper Plane", MODE_PLANE, {lengthOf(1.1f, 5),
            {L"Folding", L"Time spent folding", 10, 80, 45, 1, AS_PERCENT},
            {L"Arc", L"Curved path", -100, 100, 35, 1, AS_PERCENT},
            {L"Size", L"Size of the plane", 10, 100, 45, 1, AS_PERCENT}}},
        {L"Bounce", L"Bounce", MODE_BOUNCE, {lengthOf(0.9f), fadeFrom(85),
            {L"Hops", L"Hops", 1, 8, 3, 1, AS_COUNT},
            {L"Height", L"Height", 0, 200, 60, 1, AS_PERCENT},
            {L"Squash", L"Squash", 0, 150, 60, 1, AS_PERCENT}}},
        {L"Ribbons", L"Ribbons", MODE_RIBBONS, {lengthOf(0.8f),
            {L"Strips", L"Ribbons", 2, 80, 24, 1, AS_COUNT},
            {L"Stagger", L"One after another", 0, 90, 50, 1, AS_PERCENT},
            {L"Flutter", L"Flutter", 0, 300, 60, 1, AS_PERCENT}}},
        {L"Random", L"Random", MODE_RANDOM, {}, L"Plays one of the other effects in the list, a different one each time, each with its own settings. A window comes back the way it went."},
    }},
    {L"Closing", L"&Closing", 1, {
        {L"Windows", L"Windows Default", MODE_NONE, {}, L"The default Windows animation is used. There is nothing to tune."},
        {L"Burn", L"Burn", MODE_BURN, {lengthOf(1, 5),
            {L"Flames", L"Flame height", 20, 400, 135, 1, AS_PIXELS},
            {L"Ragged", L"Ragged edge", 0, 400, 150, 1, AS_PIXELS},
            hueOf(L"Flame colour", 0xFF8014)}},
        {L"Explode", L"Explode", MODE_EXPLODE, {lengthOf(0.8f, 5),
            {L"Pieces", L"Pieces across", 3, 60, 18, 1, AS_COUNT},
            {L"Force", L"Force", 10, 300, 100, 1, AS_PERCENT},
            {L"Gravity", L"Gravity", 0, 300, 100, 1, AS_PERCENT},
            {L"Tumble", L"Tumbling", 0, 300, 100, 1, AS_PERCENT}}},
        {L"Fold", L"Fold", MODE_FOLD, {lengthOf(0.5f),
            {L"Folds", L"Folds", 2, 24, 8, 1, AS_COUNT},
            {L"Depth", L"Depth", 0, 200, 100, 1, AS_PERCENT}}},
        {L"BeamUp", L"Beam Up", MODE_BEAM, {lengthOf(1, 5),
            {L"Beams", L"Beams", 4, 150, 45, 1, AS_COUNT},
            hueOf(L"Beam colour", 0x1F73FF),
            {L"Brightness", L"Brightness", 0, 200, 100, 1, AS_PERCENT}}},
        {L"Domino", L"Domino", MODE_DOMINO, {lengthOf(1.1f, 5),
            {L"Tiles", L"Tiles across", 2, 40, 12, 1, AS_COUNT},
            {L"Stagger", L"One after another", 0, 90, 60, 1, AS_PERCENT},
            {L"Gravity", L"Gravity", 10, 300, 100, 1, AS_PERCENT}}},
        {L"Dream", L"Dream", MODE_DREAM, {lengthOf(0.8f), fadeFrom(10),
            {L"WaveSize", L"Wave size", 0, 150, 60, 1, AS_PIXELS},
            {L"Waves", L"Number of waves", 0.5f, 8, 3, 0.1f, AS_DECIMAL}}},
        {L"Glide", L"Glide", MODE_GLIDE, {lengthOf(0.5f), fadeFrom(10),
            {L"Distance", L"Distance", -100, 200, 70, 1, AS_PERCENT},
            {L"Tilt", L"Tilt", -90, 90, 45, 1, AS_DEGREES}}},
        {L"RollUp", L"Roll Up", MODE_ROLL, {lengthOf(0.7f),
            {L"Size", L"Roll size", 6, 100, 26, 1, AS_PIXELS}}},
        {L"TvOff", L"TV Off", MODE_TV, {lengthOf(0.6f),
            {L"Line", L"Line thickness", 1, 30, 4, 1, AS_PIXELS},
            {L"Glow", L"Glow", 0, 200, 100, 1, AS_PERCENT},
            {L"Scanlines", L"Scan lines", 0, 100, 40, 1, AS_PERCENT},
            hueOf(L"Light colour", 0x99D9FF)}},
        {L"Melt", L"Melt", MODE_MELT, {lengthOf(1, 5),
            {L"Columns", L"Columns", 4, 300, 90, 1, AS_COUNT},
            {L"Uneven", L"Unevenness", 0, 90, 50, 1, AS_PERCENT},
            {L"Stretch", L"Squeeze", 0, 100, 0, 1, AS_PERCENT}}},
        {L"Pixelate", L"Pixelate", MODE_PIXELATE, {lengthOf(0.8f, 5),
            {L"Size", L"Square size", 6, 150, 36, 1, AS_PIXELS},
            {L"Sweep", L"From top to bottom", 0, 100, 0, 1, AS_PERCENT}}},
        {L"Blinds", L"Blinds", MODE_BLINDS, {lengthOf(0.6f),
            {L"Slats", L"Slats", 2, 60, 14, 1, AS_COUNT},
            {L"Stagger", L"One after another", 0, 90, 40, 1, AS_PERCENT},
            {L"Depth", L"Depth", 0, 200, 100, 1, AS_PERCENT}}},
        {L"Shredder", L"Shredder", MODE_SHRED, {lengthOf(1.1f, 5),
            {L"Strips", L"Strips", 3, 150, 40, 1, AS_COUNT},
            {L"Spread", L"Spread", 0, 300, 100, 1, AS_PERCENT},
            {L"Gravity", L"Gravity", 0, 300, 100, 1, AS_PERCENT}}},
        {L"Helix", L"Helix", MODE_HELIX, {lengthOf(0.8f, 5), fadeFrom(60),
            {L"Twist", L"Twist", -5, 5, 1.5f, 0.1f, AS_TURNS},
            {L"Tighten", L"Tighten", 0, 100, 75, 1, AS_PERCENT}}},
        {L"CodeRain", L"Code Rain", MODE_RAIN, {lengthOf(1.4f, 5),
            {L"Size", L"Character size", 6, 60, 16, 1, AS_PIXELS},
            {L"Trail", L"Trail length", 5, 150, 60, 1, AS_PERCENT},
            hueOf(L"Colour", 0x1AF24D),
            {L"Brightness", L"Brightness", 20, 200, 100, 1, AS_PERCENT}}},
        {L"BlackHole", L"Black Hole", MODE_HOLE, {lengthOf(1.2f, 5),
            {L"Twist", L"Twist", -4, 4, 0.8f, 0.1f, AS_TURNS},
            {L"Stagger", L"Stretching", 0, 85, 45, 1, AS_PERCENT},
            {L"Size", L"Size of the hole", 0, 150, 34, 1, AS_PIXELS},
            hueOf(L"Light colour", 0xFF731A)}},
        {L"Shatter", L"Shatter", MODE_SHATTER, {lengthOf(1.2f, 5),
            {L"Pieces", L"Cracks", 5, 40, 14, 1, AS_COUNT},
            {L"Cracking", L"Time spent cracking", 2, 80, 25, 1, AS_PERCENT},
            {L"Gravity", L"Gravity", 0, 300, 100, 1, AS_PERCENT},
            {L"Tumble", L"Tumbling", 0, 300, 100, 1, AS_PERCENT}}},
        {L"Sand", L"Sand", MODE_SAND, {lengthOf(1.4f, 5),
            {L"Size", L"Grain size", 2, 30, 4, 1, AS_PIXELS},
            {L"Wind", L"Wind", -300, 300, 100, 1, AS_PERCENT},
            {L"Stagger", L"One after another", 0, 90, 60, 1, AS_PERCENT},
            {L"Swirl", L"Swirling", 0, 300, 100, 1, AS_PERCENT}}},
        {L"PageCurl", L"Page Curl", MODE_PEEL, {lengthOf(0.9f, 5),
            {L"Size", L"Curl size", 5, 200, 45, 1, AS_PIXELS},
            {L"Angle", L"Angle", -80, 80, 40, 1, AS_DEGREES},
            {L"Paper", L"White back", 0, 100, 80, 1, AS_PERCENT}}},
        {L"Glitch", L"Glitch", MODE_GLITCH, {lengthOf(0.7f, 5),
            {L"Size", L"Row height", 3, 80, 14, 1, AS_PIXELS},
            {L"Shift", L"Sideways jumps", 0, 300, 100, 1, AS_PERCENT},
            {L"Split", L"Colours apart", 0, 60, 12, 1, AS_PIXELS},
            {L"Jumps", L"Jumps", 3, 60, 16, 1, AS_COUNT}}},
        {L"Random", L"Random", MODE_RANDOM, {}, L"Plays one of the other effects in the list, a different one each time, each with its own settings."},
    }},
    // The closing effects played backwards, and shorter: here one is waiting for the window.
    {L"Opening", L"&Opening", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Windows open as usual. Pick an effect to have new windows appear with it."},
        {L"Zoom", L"Zoom", MODE_ZOOM, {lengthOf(0.3f), fadeFrom(20)}},
        {L"Glide", L"Glide In", MODE_GLIDE, {lengthOf(0.35f), fadeFrom(10),
            {L"Distance", L"Distance", -100, 200, 70, 1, AS_PERCENT},
            {L"Tilt", L"Tilt", -90, 90, 45, 1, AS_DEGREES}}},
        {L"Unfold", L"Unfold", MODE_FOLD, {lengthOf(0.4f),
            {L"Folds", L"Folds", 2, 24, 8, 1, AS_COUNT},
            {L"Depth", L"Depth", 0, 200, 100, 1, AS_PERCENT}}},
        {L"Unroll", L"Unroll", MODE_ROLL, {lengthOf(0.45f),
            {L"Size", L"Roll size", 6, 100, 26, 1, AS_PIXELS}}},
        {L"Blinds", L"Blinds", MODE_BLINDS, {lengthOf(0.4f),
            {L"Slats", L"Slats", 2, 60, 14, 1, AS_COUNT},
            {L"Stagger", L"One after another", 0, 90, 40, 1, AS_PERCENT},
            {L"Depth", L"Depth", 0, 200, 100, 1, AS_PERCENT}}},
        {L"Assemble", L"Assemble", MODE_EXPLODE, {lengthOf(0.5f, 5),
            {L"Pieces", L"Pieces across", 3, 60, 18, 1, AS_COUNT},
            {L"Force", L"Force", 10, 300, 100, 1, AS_PERCENT},
            {L"Gravity", L"Gravity", 0, 300, 100, 1, AS_PERCENT},
            {L"Tumble", L"Tumbling", 0, 300, 100, 1, AS_PERCENT}}},
        {L"BurnIn", L"Burn In", MODE_BURN, {lengthOf(0.6f, 5),
            {L"Flames", L"Flame height", 20, 400, 135, 1, AS_PIXELS},
            {L"Ragged", L"Ragged edge", 0, 400, 150, 1, AS_PIXELS},
            hueOf(L"Flame colour", 0xFF8014)}},
        {L"BeamDown", L"Beam Down", MODE_BEAM, {lengthOf(0.6f, 5),
            {L"Beams", L"Beams", 4, 150, 45, 1, AS_COUNT},
            hueOf(L"Beam colour", 0x1F73FF),
            {L"Brightness", L"Brightness", 0, 200, 100, 1, AS_PERCENT}}},
        {L"TvOn", L"TV On", MODE_TV, {lengthOf(0.4f),
            {L"Line", L"Line thickness", 1, 30, 4, 1, AS_PIXELS},
            {L"Glow", L"Glow", 0, 200, 100, 1, AS_PERCENT},
            {L"Scanlines", L"Scan lines", 0, 100, 40, 1, AS_PERCENT},
            hueOf(L"Light colour", 0x99D9FF)}},
        {L"CodeRain", L"Code Rain", MODE_RAIN, {lengthOf(0.7f, 5),
            {L"Size", L"Character size", 6, 60, 16, 1, AS_PIXELS},
            {L"Trail", L"Trail length", 5, 150, 60, 1, AS_PERCENT},
            hueOf(L"Colour", 0x1AF24D),
            {L"Brightness", L"Brightness", 20, 200, 100, 1, AS_PERCENT}}},
        {L"BlackHole", L"Black Hole", MODE_HOLE, {lengthOf(0.7f, 5),
            {L"Twist", L"Twist", -4, 4, 0.8f, 0.1f, AS_TURNS},
            {L"Stagger", L"Stretching", 0, 85, 45, 1, AS_PERCENT},
            {L"Size", L"Size of the hole", 0, 150, 34, 1, AS_PIXELS},
            hueOf(L"Light colour", 0xFF731A)}},
        {L"Shatter", L"Unshatter", MODE_SHATTER, {lengthOf(0.7f, 5),
            {L"Pieces", L"Cracks", 5, 40, 14, 1, AS_COUNT},
            {L"Cracking", L"Time spent cracking", 2, 80, 25, 1, AS_PERCENT},
            {L"Gravity", L"Gravity", 0, 300, 100, 1, AS_PERCENT},
            {L"Tumble", L"Tumbling", 0, 300, 100, 1, AS_PERCENT}}},
        {L"Sand", L"Sand", MODE_SAND, {lengthOf(0.8f, 5),
            {L"Size", L"Grain size", 2, 30, 4, 1, AS_PIXELS},
            {L"Wind", L"Wind", -300, 300, 100, 1, AS_PERCENT},
            {L"Stagger", L"One after another", 0, 90, 60, 1, AS_PERCENT},
            {L"Swirl", L"Swirling", 0, 300, 100, 1, AS_PERCENT}}},
        {L"PageCurl", L"Page Curl", MODE_PEEL, {lengthOf(0.5f, 5),
            {L"Size", L"Curl size", 5, 200, 45, 1, AS_PIXELS},
            {L"Angle", L"Angle", -80, 80, 40, 1, AS_DEGREES},
            {L"Paper", L"White back", 0, 100, 80, 1, AS_PERCENT}}},
        {L"Glitch", L"Glitch", MODE_GLITCH, {lengthOf(0.45f, 5),
            {L"Size", L"Row height", 3, 80, 14, 1, AS_PIXELS},
            {L"Shift", L"Sideways jumps", 0, 300, 100, 1, AS_PERCENT},
            {L"Split", L"Colours apart", 0, 60, 12, 1, AS_PIXELS},
            {L"Jumps", L"Jumps", 3, 60, 16, 1, AS_COUNT}}},
        {L"Random", L"Random", MODE_RANDOM, {}, L"Plays one of the other effects in the list, a different one each time, each with its own settings."},
    }},
    {L"Dragging", L"&Dragging", 2, {
        {L"Off", L"Off", MODE_NONE, {}, L"Windows move as usual."},
        {L"Gentle", L"Gentle wobble", MODE_WOBBLE, springs(10, 5.5f)},
        {L"Normal", L"Wobbly", MODE_WOBBLE, springs(8, 3)},
        {L"Wild", L"Very wobbly", MODE_WOBBLE, springs(4.5f, 1.8f)},
    }},
    {L"Switching", L"S&witching", 0, {
        {L"Windows", L"Windows Default", MODE_NONE, {}, L"Alt+Tab works as usual. Pick an effect to have Wompiz show the windows instead."},
        {L"CoverFlow", L"Cover Flow", MODE_COVER, {lengthOf(0.35f, 2),
            {L"Size", L"Size", 20, 80, 50, 1, AS_PERCENT},
            {L"Tilt", L"Tilt", 0, 80, 55, 1, AS_DEGREES},
            {L"Reflection", L"Reflection", 0, 100, 40, 1, AS_PERCENT},
            {L"Darken", L"Darken the desktop", 0, 100, 75, 1, AS_PERCENT}}},
        {L"Ring", L"Ring", MODE_RING, {lengthOf(0.4f, 2),
            {L"Size", L"Size", 20, 80, 46, 1, AS_PERCENT},
            {L"Tilt", L"Seen from above", 0, 60, 27, 1, AS_DEGREES},
            {L"Reflection", L"Reflection", 0, 100, 30, 1, AS_PERCENT},
            {L"Darken", L"Darken the desktop", 0, 100, 80, 1, AS_PERCENT}}},
        {L"Flip3D", L"Flip 3D", MODE_STACK, {lengthOf(0.35f, 2),
            {L"Size", L"Size", 20, 80, 58, 1, AS_PERCENT},
            {L"Tilt", L"Tilt", 0, 70, 38, 1, AS_DEGREES},
            {L"Reflection", L"Reflection", 0, 100, 0, 1, AS_PERCENT},
            {L"Darken", L"Darken the desktop", 0, 100, 70, 1, AS_PERCENT}}},
        {L"Expose", L"Expos\u00e9", MODE_EXPOSE, {lengthOf(0.35f, 2),
            {L"Size", L"Size", 40, 96, 86, 1, AS_PERCENT},
            {L"Gap", L"Spacing", 0, 150, 40, 1, AS_PIXELS},
            hueOf(L"Highlight colour", 0x8B7CFF),
            {L"Darken", L"Darken the desktop", 0, 100, 85, 1, AS_PERCENT}}},
    }},
    {L"Rolling", L"Rolling &up", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick Roll up to turn a window into just its title bar: scroll up on the title bar, and down again to unroll it."},
        {L"RollUp", L"Roll up", MODE_ROLLUP, {{L"Length", L"Length", 0.02f, 1, 0.2f, 0.01f, AS_SECONDS}}},
    }},
    {L"Fading", L"&Fading", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick See-through to look through a window: hold the Windows key and Alt, and scroll over it."},
        {L"SeeThrough", L"See-through", MODE_FADE, {
            {L"Least", L"Fades down to", 10, 90, 20, 1, AS_PERCENT},
            {L"Step", L"Each step", 2, 30, 8, 1, AS_PERCENT}}},
    }},
    {L"Dimming", L"D&imming", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick Dim the rest to darken everything but the window you are using."},
        {L"Dim", L"Dim the rest", MODE_DIM, {{L"Length", L"Length", 0.02f, 2, 0.3f, 0.01f, AS_SECONDS},
            {L"Darken", L"Darken by", 5, 90, 35, 1, AS_PERCENT}}},
    }},
    {L"Zooming", L"&Zooming", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick Zoom to look closer at the screen: hold the Windows key and scroll."},
        {L"Zoom", L"Zoom", MODE_MAGNIFY, {{L"Length", L"Length", 0.02f, 1, 0.2f, 0.01f, AS_SECONDS},
            {L"Step", L"Each step", 5, 100, 25, 1, AS_PERCENT},
            {L"Most", L"Up to", 2, 16, 8, 0.5f, AS_TIMES}}},
    }},
    {L"Weather", L"Weat&her", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick something to have it fall or fly over the desktop. Snow piles up on your windows, and leaves settle on them."},
        {L"Snow", L"Snow", MODE_SNOW, {
            {L"Amount", L"Amount", 10, 300, 100, 5, AS_PERCENT},
            {L"Size", L"Size of the flakes", 50, 250, 100, 5, AS_PERCENT},
            {L"Speed", L"Speed", 30, 300, 100, 5, AS_PERCENT},
            {L"Wind", L"Wind", -100, 100, 15, 1, AS_PERCENT},
            {L"Pile", L"Piles up to", 0, 150, 40, 1, AS_PIXELS}}},
        {L"Rain", L"Rain", MODE_RAINFALL, {
            {L"Amount", L"Amount", 10, 300, 100, 5, AS_PERCENT},
            {L"Speed", L"Speed", 30, 200, 100, 5, AS_PERCENT},
            {L"Wind", L"Wind", -100, 100, 15, 1, AS_PERCENT},
            {L"Splash", L"Splashes", 0, 300, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xA8CCF5)}},
        {L"Leaves", L"Autumn leaves", MODE_LEAVES, {
            {L"Length", L"Lie for", 1, 120, 25, 1, AS_SECONDS},
            {L"Amount", L"Amount", 10, 300, 100, 5, AS_PERCENT},
            {L"Size", L"Size of the leaves", 50, 250, 100, 5, AS_PERCENT},
            {L"Speed", L"Speed", 30, 300, 100, 5, AS_PERCENT},
            {L"Wind", L"Wind", -100, 100, 20, 1, AS_PERCENT},
            hueOf(L"Colour", 0xD96B1A)}},
        {L"Fireflies", L"Fireflies", MODE_FIREFLIES, {
            {L"Amount", L"Amount", 10, 300, 100, 5, AS_PERCENT},
            {L"Size", L"Size", 50, 250, 100, 5, AS_PERCENT},
            {L"Speed", L"Speed", 30, 300, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xC7FF4F)}},
        {L"Fireworks", L"Fireworks", MODE_FIREWORKS, {
            {L"Length", L"One about every", 0.5f, 60, 5, 0.5f, AS_SECONDS},
            {L"Amount", L"Sparks", 30, 250, 100, 5, AS_PERCENT},
            {L"Size", L"Size", 40, 250, 100, 5, AS_PERCENT}}},
    }},
    {L"Drawing", L"Drawi&ng", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick something to draw on the screen with: hold the Windows key and Shift, and drag with the left mouse button."},
        {L"Fire", L"Fire", MODE_FIRE, {
            {L"Length", L"Burns for", 0.5f, 20, 4, 0.1f, AS_SECONDS},
            {L"Size", L"Flame size", 30, 300, 100, 5, AS_PERCENT},
            hueOf(L"Flame colour", 0xFF8014)}},
        {L"Sparks", L"Sparks", MODE_SPARKS, {
            {L"Length", L"Burns for", 0.5f, 20, 3, 0.1f, AS_SECONDS},
            {L"Size", L"Size", 30, 300, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xFFB340)}},
        {L"Ice", L"Ice", MODE_ICE, {
            {L"Length", L"Melts after", 1, 60, 8, 0.5f, AS_SECONDS},
            {L"Size", L"Size of the crystals", 30, 300, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xB3DEFF)}},
        {L"Neon", L"Neon light", MODE_NEON, {
            {L"Length", L"Shines for", 1, 60, 6, 0.5f, AS_SECONDS},
            {L"Size", L"Size", 30, 300, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xFF40B5)}},
        {L"Fireworks", L"Fireworks", MODE_FIREWORKS, {
            {L"Size", L"Size", 40, 250, 100, 5, AS_PERCENT},
            {L"Amount", L"Sparks", 30, 250, 100, 5, AS_PERCENT}}},
    }},
    {L"Pointer", L"&Pointer", 0, {
        {L"Off", L"Off", MODE_NONE, {}, L"Pick what the mouse pointer leaves behind as it moves."},
        {L"Stardust", L"Stardust", MODE_STARDUST, {
            {L"Length", L"Lasts", 0.2f, 4, 0.9f, 0.05f, AS_SECONDS},
            {L"Amount", L"Amount", 10, 300, 100, 5, AS_PERCENT},
            {L"Size", L"Size", 50, 250, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xFFDE99)}},
        {L"Sparks", L"Sparks", MODE_SPARKS, {
            {L"Length", L"Lasts", 0.2f, 4, 0.7f, 0.05f, AS_SECONDS},
            {L"Amount", L"Amount", 10, 300, 100, 5, AS_PERCENT},
            {L"Size", L"Size", 50, 250, 100, 5, AS_PERCENT},
            hueOf(L"Colour", 0xFFA638)}},
    }},
};

// What the user has chosen. Written by the settings window, read by the engine.
inline std::atomic<int> g_chosen[CATEGORIES] = {1, 1, 0, 2};
inline std::atomic<float> g_value[CATEGORIES][kMaxEffects][kMaxParams];
// Goes with a hue: how saturated and how bright the colour is, compared to the effect's own (1).
inline std::atomic<float> g_tint[CATEGORIES][kMaxEffects][2];

// What pushing the mouse into a corner of the screen does. Top left, top right, bottom left, bottom right.
enum Corner { CORNER_NOTHING, CORNER_EXPOSE, CORNER_DESKTOP, CORNER_CHOICES };
struct CornerChoice { const wchar_t *key, *name; };
inline const CornerChoice g_cornerChoices[CORNER_CHOICES] = {{L"Nothing", L"Nothing"}, {L"Expose", L"Expos\u00e9"}, {L"Desktop", L"Show desktop"}};
inline std::atomic<int> g_corner[4];

inline const Effect& chosen(int category) { return g_effects[category].effects[g_chosen[category]]; }
inline bool enabled(int category) { return g_chosen[category] != 0; }

struct Tuning {
    Mode mode = MODE_GENIE;
    double ms = 450;
    float k[kMaxParams] = {};
    float tint[2] = {1, 1};
};

inline Tuning tuning(int category, int effect) {
    const Effect& e = g_effects[category].effects[effect];
    Tuning t;
    t.mode = e.mode;
    int k = 0;
    for (size_t i = 0; i < e.params.size(); ++i) {
        float v = g_value[category][effect][i];
        if (e.params[i].unit == AS_SECONDS) t.ms = v * 1000;
        else t.k[k++] = e.params[i].unit == AS_PERCENT || e.params[i].unit == AS_PERCENT_OR_OFF ? v / 100 : v;
        if (e.params[i].unit == AS_HUE)
            for (int n : {0, 1}) t.tint[n] = g_tint[category][effect][n];
    }
    return t;
}
