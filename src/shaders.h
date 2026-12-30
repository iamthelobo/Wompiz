// All effects are one vertex shader that moves a grid and one pixel shader that colours it.
#pragma once

struct Constants {
    float win[4], tgt[4], view[2], progress, opacity;
    unsigned mode;
    float time, seed, unit;
    unsigned grid[2];
    float shadow, turned;
    float k[4];
    float tint[4];
    float node[16][4];
};

static const char kShader[] = R"(
cbuffer C : register(b0) {
    float4 win;       // window l,t,r,b in overlay pixels
    float4 tgt;       // taskbar button l,t,r,b
    float2 view;      // overlay size
    float progress;   // 0 = window, 1 = inside the taskbar button, or gone
    float opacity;
    uint mode;
    float time;       // seconds since the effect began
    float seed;
    float unit;       // display scale: 1 at 100%
    uint2 grid;       // columns, rows
    float shadow;     // strength of the drawn window shadow (wobble)
    float turned;     // paper plane: 0 = nose towards the taskbar, 1 = away from it, in between while it turns around
    float4 k;         // this effect's own settings, in the order of effects.h
    float4 tint;      // saturation and brightness of its colour, compared to its own
    float4 node[16];  // wobble: 4 x 4 control points; cover: the four corners, as x * w, y * w, w
};
Texture2D tex : register(t0);
SamplerState smp : register(s0);
#define GENIE 0
#define LAMP 1
#define ZOOM 2
#define SPIN 3
#define WOBBLE 4
#define BURN 5
#define EXPLODE 6
#define FOLD 7
#define FLIP 8
#define SWIRL 9
#define DREAM 10
#define BEAM 11
#define DOMINO 12
#define GLIDE 13
#define ROLL 14
#define PLANE 15
#define BOUNCE 16
#define RIBBONS 17
#define TV 18
#define MELT 19
#define PIXELATE 20
#define BLINDS 21
#define SHRED 22
#define HELIX 23
#define RAIN 24
#define HOLE 25
#define SHATTER 26
#define SAND 27
#define PEEL 28
#define GLITCH 29
#define COVER 30
static const float PI = 3.14159265;
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; float shade : TEXCOORD1; float fade : TEXCOORD2; float3 rim : TEXCOORD3; };

// Genie: the sheet narrows until it meets the button's near edge, then runs straight on to its far edge.
static const bool down = tgt.y + tgt.w > win.y + win.w;
static const float mouth = down ? tgt.y : tgt.w;
static const float end   = down ? tgt.w : tgt.y;
static const float bend  = smoothstep(0, 1, saturate(progress / 0.45));
static const float2 size = win.zw - win.xy;
static const float2 mid  = (win.xy + win.zw) * 0.5;

float hash(float2 p) {
    float3 q = frac(p.xyx * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return frac((q.x + q.y) * q.z);
}
float noise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3 - 2 * f);
    return lerp(lerp(hash(i), hash(i + float2(1, 0)), f.x), lerp(hash(i + float2(0, 1)), hash(i + 1), f.x), f.y);
}
float fbm(float2 p) {
    float s = 0, a = 0.5;
    for (int i = 0; i < 4; ++i) { s += a * noise(p); p = p * 2.03 + 17.1; a *= 0.5; }
    return s / 0.9375;
}

float3 turn(float3 v, float3 axis, float angle) {
    float s, c;
    sincos(angle, s, c);
    return v * c + cross(axis, v) * s + axis * dot(axis, v) * (1 - c);
}

// Turns a colour around the colour wheel, and then makes it paler or darker: with no saturation left, light is white.
// The settings window works out the same in ui.cpp.
float3 hue(float3 c, float degrees) {
    c = max(0, turn(c, float3(0.57735, 0.57735, 0.57735), radians(degrees)));
    return max(0, lerp(max(c.r, max(c.g, c.b)), c, tint.x)) * tint.y;
}

// Melt: when a column starts to run. Neighbours start at about the same time.
float dripping(float column) { return 0.65 * noise(float2(column * 0.17, seed * 90)) + 0.35 * hash(float2(column, seed * 100)); }

float2 genie(float2 g) {
    bool lamp = mode == LAMP;
    float first = lamp ? 0.25 : k.x, tip = lamp ? 1 : k.y, curve = lamp ? 1 : k.z;
    // Two overlapping phases: the sides bend towards the target (see bend), then the sheet slides in.
    float slide = smoothstep(0, 1, saturate((progress - first) / (1 - first)));

    // q runs from the edge far from the target (0) to the edge near it (1).
    float q    = down ? g.y : 1 - g.y;
    float far_ = down ? win.y : win.w;
    float near_= down ? win.w : win.y;
    float span = end - far_;

    float y = far_ + q * lerp(near_ - far_, span, bend) + slide * span;
    // Rows that reach the target pile up there; not before the bend has pulled them in.
    float yc = down ? min(y, max(end, near_)) : max(y, min(end, near_));
    yc = lerp(yc, down ? min(y, end) : max(y, end), bend);

    float along = saturate((yc - far_) / (mouth - far_));
    float s = smoothstep(0, 1, pow(along, curve)) * bend;
    float at = (tgt.x + tgt.z) * 0.5, wide = (tgt.z - tgt.x) * 0.5 * tip;
    float x = lerp(lerp(win.x, at - wide, s), lerp(win.z, at + wide, s), g.x);
    if (lamp) {
        // Waves run down the sheet, still at both ends so that it meets the window and the button cleanly.
        float amp = min(k.x * unit, abs(mouth - far_) * max(0.09, k.x * 0.0015)) * bend * sin(PI * along);
        x += amp * sin(2 * PI * (along * k.y - progress * k.z));
    }
    return float2(x, yc);
}

float2 patch(float2 t) {
    float2 a = 1 - t;
    float4 bx = float4(a.x * a.x * a.x, 3 * t.x * a.x * a.x, 3 * t.x * t.x * a.x, t.x * t.x * t.x);
    float4 by = float4(a.y * a.y * a.y, 3 * t.y * a.y * a.y, 3 * t.y * t.y * a.y, t.y * t.y * t.y);
    float2 p = 0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) p += bx[i] * by[j] * node[j * 4 + i].xy;
    return p;
}

// Folds the part of a sheet that lies outside a line through the origin, at `angle` from straight down, over to the back.
float3 crease(float3 v, float angle, float amount) {
    float s, c;
    sincos(angle, s, c);
    float3 along = float3(s * (v.x < 0 ? -1 : 1), c, 0);
    float out_ = abs(v.x) * c - v.y * s;
    if (out_ <= 0) return v;
    return turn(v, along, (v.x < 0 ? -1 : 1) * PI * amount);
}

// Shatter: where the glass is hit, and how far the farthest corner is from there.
static const float2 hit = 0.5 + 0.5 * (float2(hash(float2(seed * 100, 1)), hash(float2(seed * 100, 8))) - 0.5);
static const float reach = length((abs(hit - 0.5) + 0.5) * size);

// A corner of the web of cracks, in pixels from the window's top left: rays and rings around the place that was hit.
float2 web(uint2 at) {
    if (at.y == 0) return hit * size;
    float2 id = float2(at.x % grid.x, at.y) + seed * 100;
    float a = 2 * PI * (id.x + 0.6 * (hash(id) - 0.5)) / grid.x, r = at.y;
    if (at.y < grid.y) r += 0.6 * (hash(id + 31.7) - 0.5);
    r = pow(r / grid.y, 1.6) * reach * 1.05 / cos(1.6 * PI / grid.x);   // the last ring lies outside the window
    return hit * size + r * float2(cos(a), sin(a));
}

// Page Curl: `pull` points to where the page is lifted first. half_ is how far it reaches that way, and across.
static const float2 pull  = float2(sin(radians(k.y)), cos(radians(k.y)));
static const float2 half_ = 0.5 * float2(dot(abs(pull), size), dot(abs(pull.yx), size));
static const float curl   = min(k.x * unit, half_.x * 0.4);
static const float lifted = half_.x - (2 * half_.x + PI * curl) * lerp(progress, smoothstep(0, 1, progress), 0.6);

V vs(uint id : SV_VertexID) {
    static const uint2 corner[6] = { {0,0},{1,0},{0,1},{0,1},{1,0},{1,1} };
    uint2 cell = uint2((id / 6) % grid.x, (id / 6) / grid.x);
    float2 g = (float2(cell) + corner[id % 6]) / float2(grid);
    float3 p = 0;       // z is towards the viewer, in pixels
    float2 uv = g;
    float shade = 1, alpha = 1;
    float3 rim = 1;
    float2 eye = mid;   // what perspective is centred on
    float e = smoothstep(0, 1, progress);
    float2 to = tgt.zw - tgt.xy, aim = (tgt.xy + tgt.zw) * 0.5;
    float small = lerp(1, min(1, min(to.x / size.x, to.y / size.y)), e);  // closing effects have no target, and stay as they are

    [branch] if (mode == GENIE || mode == LAMP) {
        p.xy = genie(g);
    } else if (mode == ZOOM || mode == SPIN) {
        float2 q = (g - 0.5) * size * small, way = aim - mid;
        float s, c;
        sincos(mode == SPIN ? 2 * PI * k.y * e : 0, s, c);
        float2 side = mode == ZOOM ? float2(-way.y, way.x) * 0.5 * k.y * sin(PI * e) : 0;
        p.xy = lerp(mid, aim, e) + side + float2(q.x * c - q.y * s, q.x * s + q.y * c);
    } else if (mode == FLIP) {
        float2 q = (g - 0.5) * size * small;
        float s, c;
        sincos(2 * PI * k.y * e, s, c);
        eye = lerp(mid, aim, e);
        p = float3(eye.x + q.x * c, eye.y + q.y, -q.x * s * k.z);
        shade = 0.55 + 0.45 * abs(c);
    } else if (mode == SWIRL) {
        // The middle turns further than the rim, like water going down a drain.
        float2 q = g - 0.5;
        float s, c;
        sincos(2 * PI * k.y * e * (1.5 - min(1, length(q) * 1.42)), s, c);
        q *= size * small;
        p.xy = lerp(mid, aim, e) + float2(q.x * c - q.y * s, q.x * s + q.y * c);
    } else if (mode == DREAM) {
        p.xy = lerp(mid, aim, e) + (g - 0.5) * size * small;
        p.x += k.y * unit * sin(2 * PI * (k.z * g.y + progress * 1.5)) * sin(PI * 0.5 * saturate(progress * 2.5)) * small;
    } else if (mode == WOBBLE) {
        // With room for the shadow. Beyond the window the sheet goes on straight, however bent it is.
        float2 m = 84 * unit / size;
        uv = lerp(-m, 1 + m, g);
        float2 near = saturate(uv), past = uv - near, back = sign(past) * 0.01;
        p.xy = patch(near);
        p.xy += (p.xy - patch(near - float2(back.x, 0))) * abs(past.x) * 100 + (p.xy - patch(near - float2(0, back.y))) * abs(past.y) * 100;
    } else if (mode == BURN) {
        float2 m = float2(30, k.x + 40) * unit / size;  // room for the flames
        uv = float2(lerp(-m.x, 1 + m.x, g.x), lerp(-m.y, 1, g.y));
        p.xy = win.xy + uv * size;
    } else if (mode == EXPLODE) {
        // Every triangle is a shard that flies outwards, tumbling, and then falls.
        bool second = id % 6 > 2;
        float2 c = (float2(cell) + (second ? 2.0 / 3 : 1.0 / 3)) / float2(grid);
        float2 id2 = float2(cell) * 2 + second + seed * 100;
        float3 r = float3(hash(id2), hash(id2 + 71.3), hash(id2 + 191.7));
        float burst = 1 - (1 - progress) * (1 - progress);
        float3 local = float3((g - c) * size, 0);
        float3 axis = normalize(r - 0.5 + 0.01);
        local = turn(local, axis, burst * (2 + 5 * r.x) * k.w);
        shade = lerp(1, 0.55 + 0.45 * abs(turn(float3(0, 0, 1), axis, burst * (2 + 5 * r.x) * k.w).z), saturate(progress * 6));
        p.xy = win.xy + c * size + ((c - 0.5) * size * 0.9 + (r.xy - 0.5) * 420 * unit) * burst * k.y;
        p.y += 480 * unit * progress * progress * k.z;
        p.z = (r.z - 0.25) * 900 * unit * burst * k.y;
        p += local;
    } else if (mode == DOMINO) {
        // Tiles come loose from the bottom corner upwards, and drop.
        float2 c = (float2(cell) + 0.5) / float2(grid);
        float r = hash(float2(cell) + seed * 100);
        float order = 0.3 * c.x + 0.6 * (1 - c.y) + 0.1 * r;
        float t = saturate((progress - order * k.y) / (1 - k.y));
        float3 local = float3((g - c) * size, 0);
        float a = t * (2.5 + 3 * r);
        local = turn(local, normalize(float3(1, 0.25 * (r - 0.5), 0.15)), a);
        p.xy = win.xy + c * size + float2((r - 0.5) * 160 * unit * t, 1100 * unit * k.z * t * t);
        p.z = 160 * unit * t;
        p += local;
        shade = lerp(1, 0.5 + 0.5 * abs(cos(a)), saturate(t * 6));
        alpha = 1 - smoothstep(0.55, 1, t);
    } else if (mode == GLIDE) {
        // Leans back while it moves away.
        float2 q = (g - 0.5) * size;
        float s, c;
        sincos(radians(k.z) * e, s, c);
        p = float3(mid.x + q.x, mid.y + q.y * c, q.y * s - k.y * 1500 * unit * e);
    } else if (mode == ROLL) {
        // The bottom edge curls towards you and rolls up to the top, like a blind.
        float R = k.x * unit, line_ = size.y * (1 - e), y = g.y * size.y, past = max(0, y - line_);
        float a = min(past / R, 1.5 * PI), s, c;
        sincos(a, s, c);
        p = float3(win.x + g.x * size.x, win.y + min(y, line_) + R * s, R * (1 - c));
        shade = past > 0 ? 0.62 + 0.38 * abs(c) * (a < PI ? 1 : 0.7) : 1;
    } else if (mode == BEAM) {
        float2 m = float2(20 * unit / size.x, 0.35);   // room for the light above
        uv = float2(lerp(-m.x, 1 + m.x, g.x), lerp(-m.y, 1, g.y));
        p.xy = win.xy + uv * size;
    } else if (mode == PLANE) {
        // The sheet is folded into a paper plane, nose towards the taskbar, which then flies off to the button. On its
        // way back the nose is at the other end of the sheet, so that it flies nose first and still unfolds upright.
        // Folded up, both look alike, so the ends can be swapped halfway through a turn.
        bool low = down != (turned > 0.5);   // the nose is at the bottom of the sheet
        if (low) g.y = 1 - g.y;   // so that what is folded back is always drawn first
        uv = g;
        float3 v = float3((g.x - 0.5) * size.x, (low ? 1 - g.y : g.y) * size.y, 0);
        float f = saturate(progress / k.x), t = saturate((progress - k.x) / (1 - k.x));
        v = crease(v, PI / 4, smoothstep(0, 0.6, f));
        v = crease(v, PI / 8, smoothstep(0.4, 1, f));
        float open = 0.7 * smoothstep(0.6, 1, f), side = v.x < 0 ? -1 : 1;
        v = float3(v.x * cos(open), v.y, v.z + abs(v.x) * sin(open));
        shade = lerp(1, side < 0 ? 0.72 : 0.95, smoothstep(0.3, 1, f));
        float2 way = aim - mid, bow = mid + way * 0.5 + float2(-way.y, way.x) * k.y;
        float s = t * t * (2 - t);
        float2 at = lerp(lerp(mid, bow, s), lerp(bow, aim, s), s);
        float2 dir = normalize(lerp(bow - mid, aim - bow, s) + float2(0, 0.01));
        dir = normalize(lerp(float2(0, down ? 1 : -1), dir, smoothstep(0, 0.35, t)) + float2(0.001, 0));
        float sn, cs;
        sincos(PI * smoothstep(0, 1, turned), sn, cs);
        dir = float2(dir.x * cs - dir.y * sn, dir.x * sn + dir.y * cs);
        float big = lerp(1, k.z, smoothstep(0.2, 1, f)) * lerp(1, min(1, 1.5 * min(to.x, to.y) / (size.y * k.z)), s);
        float2 q = float2(v.x, v.y - size.y * 0.5) * big;
        p.xy = at - dir * q.y + float2(-dir.y, dir.x) * q.x;
        if (low) p.xy = at - dir * q.y + float2(dir.y, -dir.x) * q.x;
        p.z = v.z * big;
        eye = at;
        alpha = 1 - smoothstep(0.88, 1, t);
    } else if (mode == BOUNCE) {
        // Hops over to the button, always away from the taskbar's side of the screen so that it stays in view, and is
        // squashed flat a little each time it lands.
        float hop = abs(sin(PI * k.y * e)), calm = saturate(progress * 8) * (1 - e);
        float flat_ = k.w * 0.5 * pow(1 - hop, 3) * calm;
        float2 q = (g - 0.5) * size * small * float2(1 + flat_, 1 - flat_);
        p.xy = lerp(mid, aim, e) + q;
        p.y += (0.5 * size.y * small * flat_ - hop * k.z * size.y * 0.6 * (1 - e)) * (down ? 1 : -1);
    } else if (mode == RIBBONS) {
        // Cut into strips that are drawn into the button one after the other, the nearest first.
        float c = (cell.x + 0.5) / grid.x, r = hash(float2(cell.x, 3.7));
        float x = win.x + c * size.x, q = down ? 1 - g.y : g.y;
        float late = saturate(abs(x - aim.x) / (max(abs(win.x - aim.x), abs(win.z - aim.x)) + 1));
        float t = saturate((progress - (late * 0.7 + q * 0.3) * k.y) / (1 - k.y)), s = smoothstep(0, 1, t);
        p.x = lerp(x, aim.x, s) + (g.x - c) * size.x * lerp(1, min(1, to.x / size.x * 3), s);
        p.x += sin(PI * s) * sin(6.28 * r + 5 * s) * 220 * unit * k.z;
        p.y = lerp(win.y + g.y * size.y, aim.y, t * t * (3 - 2 * t) * lerp(t, 1, 0.5));
        alpha = 1 - smoothstep(0.85, 1, t);
    } else if (mode == TV) {
        float2 m = 90 * unit / size;    // room for the glow
        uv = lerp(-m, 1 + m, g);
        p.xy = win.xy + uv * size;
    } else if (mode == MELT || mode == PIXELATE || mode == RAIN) {
        p.xy = win.xy + g * size;
        if (mode == MELT) {
            // The earliest and latest column, so that something always moves from beginning to end.
            shade = 1;
            alpha = 0;
            [loop] for (float n = 0; n < k.x; ++n) {
                float d = dripping(n);
                shade = min(shade, d);
                alpha = max(alpha, d);
            }
        }
    } else if (mode == BLINDS) {
        // Slats that turn until they are edge-on.
        float c = (cell.y + 0.5) / grid.y, t = saturate((progress - c * k.y) / (1 - k.y)), s, co;
        sincos(smoothstep(0, 1, t) * PI * 0.5, s, co);
        float q = (g.y - c) * size.y;
        p = float3(win.x + g.x * size.x, win.y + c * size.y + q * co, q * s * k.z * 3);
        shade = lerp(0.35, 1, co);
        alpha = 1 - step(0.999, t);
    } else if (mode == SHRED) {
        // A cut runs from the bottom to the top. What is below it hangs in strips, which drop.
        float r = hash(float2(cell.x, seed * 100)), r2 = hash(float2(cell.x, seed * 100 + 9));
        float s = max(0, g.y - 1 + progress * 1.7);
        p.xy = win.xy + g * size;
        p.x += (r - 0.5) * 260 * unit * k.y * s * s + sin(s * 9 + r2 * 6.28) * 16 * unit * k.y * saturate(s * 4);
        p.y += (500 + 500 * r2) * unit * k.z * s * s;
        p.z = (r2 - 0.5) * 300 * unit * k.y * s;
        shade = lerp(1, 0.62 + 0.38 * abs(cos(s * 7 + r * 6.28)), saturate(s * 5));
        alpha = 1 - smoothstep(0.35, 0.7, s);
    } else if (mode == HELIX) {
        // Twists around its upright middle line and tightens.
        float s, c, a = 2 * PI * k.y * e * (g.y - 0.5 + 0.5 * e), wide = 1 - k.z * e;
        sincos(a, s, c);
        float q = (g.x - 0.5) * size.x * wide;
        p = float3(mid.x + q * c, mid.y + (g.y - 0.5) * size.y * (1 - 0.35 * e), -q * s);
        shade = 0.5 + 0.5 * abs(c);
    } else if (mode == HOLE || mode == GLITCH) {
        // Room for the window to turn and for the glow, or for what is shifted.
        float2 m = (mode == HOLE ? 0.5 * (length(size) - size) + 60 * unit : float2(400 * k.y + k.z, 0) * unit) / size;
        uv = lerp(-m, 1 + m, g);
        p.xy = win.xy + uv * size;
    } else if (mode == SHATTER) {
        // Cracks spread from one spot. Then the shards drop out, from there outwards.
        bool second = id % 6 > 2;
        bool whole = cell.y > 0 && hash(float2(cell) + seed * 100 + 3.3) > 0.45;    // some shards have four corners
        float2 at = 0, middle = 0;
        [loop] for (uint q = 0; q < 4; ++q) {
            uint2 which = uint2(q & 1, q >> 1);
            float2 there = web(cell + which);
            if (all(which == corner[id % 6])) at = there;
            if (whole || q == 1 || q == 2 || q == (second ? 3u : 0u)) middle += there / (whole ? 4 : 3);
        }
        float2 id2 = float2(cell) * 2 + (second && !whole) + seed * 100;
        float3 r = float3(hash(id2), hash(id2 + 71.3), hash(id2 + 191.7));
        rim = float3(id % 3 == 0, id % 3 == 1, id % 3 == 2);
        if (whole && second) rim.z = 1;
        if (whole && !second) rim.x = 1;
        uv = at / size;
        float start = k.y + (1 - k.y) * 0.45 * (0.7 * saturate(length(middle - hit * size) / reach) + 0.3 * r.z);
        float t = saturate((progress - start) / (1 - start)), turned = t * (1.5 + 4 * r.x) * k.w;
        float3 axis = normalize(r - 0.5 + 0.01), n = turn(float3(0, 0, 1), axis, turned);
        p.xy = win.xy + at;    // exactly, so that there are no gaps while it still hangs together
        if (t > 0) p = float3(win.xy + middle, 0) + turn(float3(at - middle, 0), axis, turned);
        p.xy += normalize(middle - hit * size + 0.01) * 130 * unit * (0.3 + r.y) * t;
        p.y += 1100 * unit * k.z * t * t;
        p.z += (r.z - 0.35) * 600 * unit * t;
        shade = lerp(1, 0.62 + 0.38 * abs(n.z) + 0.7 * pow(abs(dot(n, float3(0.38, 0.5, 0.778))), 30), saturate(t * 8));
        alpha = 1 - smoothstep(0.65, 1, t);
    } else if (mode == SAND) {
        // Every cell is a grain. The wind takes those on the far side first.
        float2 c = (float2(cell) + 0.5) / float2(grid), id2 = float2(cell) + seed * 100, at = c * size / unit;
        float r = hash(id2), r2 = hash(id2 + 71.3);
        float order = saturate((0.7 * (k.y < 0 ? c.x : 1 - c.x) + 0.4 * noise(at / 85 + seed * 50) + 0.1 * r - 0.12) / 0.93);
        float t = saturate((progress - order * k.z) / (1 - k.z));
        float2 eddy = float2(sin(at.y / 60 + 5 * t + 2 * r), cos(at.x / 75 + 4 * t + 2 * r2) - 0.5);
        p.xy = win.xy + c * size + (g - c) * size * (1 - 0.6 * t);
        p.x += 430 * unit * k.y * t * t * (0.4 + r);
        p.xy += (eddy * 75 * k.w - float2(0, 90 * r2)) * unit * t * (0.3 + 0.7 * t);
        alpha = 1 - smoothstep(0.5, 1, t);
    } else if (mode == PEEL) {
        // The page is lifted at one corner, rolled over and turned away. Rows run from the far end to that corner, so
        // that what lies on top is drawn last.
        float s = lerp(-half_.x, half_.x, g.y), over = max(0, s - lifted), a = min(over / curl, PI), sn, c;
        float2 from = mid + pull * s + float2(pull.y, -pull.x) * lerp(-half_.y, half_.y, g.x);
        uv = (from - win.xy) / size;
        sincos(a, sn, c);
        float flat_ = max(0, over - PI * curl);
        p.xy = from + pull * (min(s, lifted) + curl * sn - flat_ - s);
        p.z = curl * (1 - c) + 0.3 * flat_;
        shade = a < PI / 2 ? 1 - 0.3 * sn * sn : 0.98 - 0.35 * sn * sn;
        alpha = a > PI / 2;    // showing its back
    } else if (mode == COVER) {
        // A sheet in space, with room for its shadow. The engine has worked out where its corners are.
        float2 m = k.x == 0 || k.x == 4 ? 60 * unit / to : 0;
        uv = lerp(-m, 1 + m, g);
        float3 at = lerp(lerp(node[0].xyz, node[1].xyz, uv.x), lerp(node[2].xyz, node[3].xyz, uv.x), uv.y);
        V o = (V)0;
        o.pos = float4(at.x / view.x * 2 - at.z, at.z - at.y / view.y * 2, 0, at.z);
        o.uv = uv;
        return o;
    } else {
        // Fold: collapses like an accordion, lit from above.
        uint FOLDS = (uint)k.x;
        uint seg = cell.y / (grid.y / FOLDS);
        float f = g.y * FOLDS - seg, s, c;
        sincos(smoothstep(0, 1, progress) * PI * 0.495, s, c);
        float h = size.y / FOLDS;
        p = float3(win.x + g.x * size.x, mid.y + (g.y - 0.5) * size.y * c, (seg % 2 ? 1 - f : f) * h * s * k.y);
        shade = 1 - s * (seg % 2 ? 0.15 : 0.5);
    }

    float w = max(0.2, 1 - p.z / (2200 * unit));
    p.xy = eye + (p.xy - eye) / w;
    V o;
    o.pos = float4(float2(p.x / view.x * 2 - 1, 1 - p.y / view.y * 2) * w, 0, w);
    o.uv = uv;
    o.shade = shade;
    o.fade = alpha;
    o.rim = rim;
    return o;
}

float4 burn(float2 uv, float inside) {
    float2 p = uv * size / unit;
    float tall = size.y / unit;
    // The front runs down the window, ragged. e is the distance to it: positive = not burnt yet.
    float front = lerp(-0.5 * k.y - 60, tall + 0.5 * k.y + 130, progress);
    float e = p.y + (fbm(p * 0.011 + seed * 50) - 0.5) * k.y - front;
    float4 c = tex.Sample(smp, saturate(uv)) * inside * smoothstep(0, 2.5, e);
    c.rgb *= lerp(0.06, 1, smoothstep(2, 48, e));                      // charred
    float ember = exp(-abs(e - 1) / 5) * inside * (0.6 + 0.6 * noise(p * 0.08 + time * 2));
    // Flames rise from the front and die down as it passes the bottom.
    float up = -e, lick = fbm(float2(p.x * 0.024, p.y * 0.016 + time * 2.6) + seed * 30);
    float f = saturate((lick * 2.1 - 0.35) * saturate(1 - up / k.x)) * smoothstep(-14, 6, up);
    f *= smoothstep(-0.01, 0.03, uv.x) * smoothstep(-0.01, 0.03, 1 - uv.x);
    f *= smoothstep(-20, 30, front + 0.5 * k.y) * saturate((tall + 0.5 * k.y + 120 - front) / 130);
    float3 hot = lerp(float3(0.75, 0.10, 0.02), float3(1.0, 0.55, 0.08), smoothstep(0.15, 0.5, f));
    hot = lerp(hot, float3(1.0, 0.93, 0.62), smoothstep(0.5, 0.95, f));
    float3 glow = hue(hot * smoothstep(0, 0.35, f) + float3(1.0, 0.42, 0.08) * ember, k.z);
    return saturate(float4(c.rgb + glow, max(c.a, saturate(smoothstep(0, 0.6, f) * 0.75 + ember * 0.6))));
}

// Each column turns to light from the bottom up, narrows, and shoots away.
float4 beam(float2 uv, float inside) {
    float at = uv.x * k.x, column = floor(at), r = hash(float2(column, seed * 100));
    float t = saturate(progress * 1.7 - r * 0.7), across = abs(frac(at) - 0.5) * 2;
    float melt = smoothstep(0, 0.45, t);
    float edge = 1 - t * 1.3;                          // everything below this has gone
    float4 c = tex.Sample(smp, saturate(uv)) * inside * (1 - melt);
    float thin = lerp(1, 0.12, smoothstep(0.2, 1, t));
    float body = smoothstep(thin, thin * 0.35, across) * step(0, uv.x) * step(uv.x, 1);
    float tall = smoothstep(edge + 0.25, edge - 0.05, uv.y) * smoothstep(-0.35, 0.05, uv.y + 0.02 - t * 0.1);
    float power = body * tall * sin(PI * saturate(t)) * k.z * (0.75 + 0.35 * noise(float2(column, uv.y * 14 + time * 9)));
    float3 light = hue(lerp(float3(0.12, 0.45, 1.0), float3(0.85, 0.97, 1.0), saturate(power * power)), k.y) * power;
    return saturate(float4(c.rgb + light, max(c.a, power * 0.55)));
}

// An old television: the picture collapses into a bright line, and the line into a dot.
float4 tv(float2 uv) {
    float a = smoothstep(0, 0.5, progress), b = smoothstep(0.45, 0.92, progress);
    a = 1 - (1 - a) * (1 - a);
    float2 part = float2(max(1 - b, 0.002), lerp(1, min(1, k.x * unit / size.y), a));
    float2 away = abs(uv - 0.5) * size - 0.5 * size * part;      // pixels outside the picture
    float in_ = saturate(0.5 - away.x) * saturate(0.5 - away.y);
    float4 c = tex.SampleLevel(smp, saturate((uv - 0.5) / part + 0.5), 0) * in_;
    c.rgb *= 1 - k.z * 0.6 * saturate(progress * 8) * step(0.5, frac(uv.y * size.y / (4 * unit)));
    float3 light = hue(float3(0.6, 0.85, 1), k.w);
    c.rgb = lerp(c.rgb, light * in_ * max(c.a, 0.001), a * a * a * 0.92);
    float near_ = length(max(away, 0));
    float glow = k.y * a * a * (0.55 * exp(-near_ / (7 * unit)) + 0.25 * exp(-near_ / (26 * unit))) * smoothstep(90 * unit, 40 * unit, near_);
    c = saturate(c + float4(light * glow, glow * 0.6) * (1 - c.a * 0.5));
    return c * (1 - smoothstep(0.86, 1, progress));
}

// Columns run down like wet paint, each in its own time.
float4 melt(float2 uv, float first, float last_) {
    float at = floor(uv.x * k.x);
    float late = saturate((dripping(at) - first) / max(last_ - first, 0.001));
    float t = saturate((progress - late * k.y) / (1 - k.y)), off = t * t;
    float v = lerp(uv.y - off, (uv.y - off) / max(1 - off, 0.001), k.z);
    return tex.SampleLevel(smp, float2(uv.x, saturate(v)), 0) * saturate((uv.y - off) * size.y + step(t, 0));
}

// The picture turns into ever larger squares, which shrink away.
float4 pixelate(float2 uv) {
    float full = k.x * unit, steps = ceil(log2(full)), t = saturate(progress / 0.45);
    float2 at = uv * size, block = floor(at / full);
    float b = full / exp2(floor(steps * (1 - t) + 0.999)), order = lerp(hash(block + seed * 100), saturate((block.y + 0.5) * full / size.y), k.y);
    float2 from = b < 1.5 ? at : (floor(at / b) + 0.5) * b;
    float4 c = 0;
    for (int i = 0; i < 9; ++i) c += tex.SampleLevel(smp, saturate((from + (float2((uint)i % 3, (uint)i / 3) - 1.0) * (b < 1.5 ? 0 : b / 3)) / size), 0) / 9;
    float gone = smoothstep(0, 1, saturate((progress - 0.35 - order * 0.4) / 0.25));
    float2 f = abs(at / full - block - 0.5);
    return c * (gone <= 0 ? 1 : saturate((0.5 * (1 - gone) - max(f.x, f.y)) * full + 0.5) * step(gone, 0.999));
}

// Falling columns of glowing characters eat the window.
float4 rain(float2 uv) {
    float2 box = float2(k.x, k.x * 1.3) * unit, at = uv * size / box, cell = floor(at), f = at - cell;
    float r = hash(float2(cell.x, seed * 100));
    float d = progress * (1 + k.y + 0.6) - r * 0.6 - (cell.y + 0.5) * box.y / size.y;   // how long ago the head came by
    if (d < 0) return tex.SampleLevel(smp, uv, 0);
    float left = saturate(1 - d / k.y);
    float2 dot_ = floor(f * float2(6, 8));
    float on = step(0.48, hash(float2(abs(dot_.x - 2), dot_.y) + cell * 7.31 + floor(time * 5 + 9 * hash(cell + 5)) * 3.17));
    on *= step(dot_.x, 4.5) * step(dot_.y, 6.5);
    float3 light = lerp(hue(float3(0.1, 0.95, 0.3), k.z), min(1, tint.y), step(d, box.y / size.y) * 0.8);
    float power = saturate(on * left * 1.3 * k.w);
    return float4(light * power, max(power, 0.8 * left * smoothstep(0, 0.35, left)));
}

// How far a point has fallen into the hole; r = 1 is the farthest corner. What is near goes first, and so is drawn out.
float fallen(float r) { return smoothstep(0, 1, saturate((progress - k.y * r) / (1 - k.y))); }

// Everything spirals into a black hole in the middle, which then closes.
float4 hole(float2 uv) {
    float2 p = (uv - 0.5) * size;
    float far_ = 0.5 * length(size), d = max(length(p), 0.01) / far_, a = 0, b = 1;
    // Where did what is seen here come from?
    [loop] for (int i = 0; i < 16; ++i) {
        float m = 0.5 * (a + b);
        if (m * (1 - fallen(m)) < d) a = m; else b = m;
    }
    float t = fallen(b), s, c;
    float r = t < 0.01 ? d / (1 - t) : b;
    sincos(-2 * PI * k.x * t, s, c);
    float2 q = p / d * r, from = float2(q.x * c - q.y * s, q.x * s + q.y * c) / size + 0.5;
    float2 f = max(fwidth(from), 1e-6), e = min(from, 1 - from) / f;
    float4 col = tex.SampleLevel(smp, saturate(from), 0) * saturate(min(e.x, e.y) + 0.5) * step(d, 1 - fallen(1) + 1e-4);
    float open = smoothstep(0, 0.3, progress) * (1 - smoothstep(0.86, 1, progress)), R = min(k.z * unit, 0.2 * min(size.x, size.y)) * open, x = d * far_;
    col.rgb *= lerp(1, smoothstep(0.6 * R, 3.5 * R + 1, x), open) * (1 - 0.35 * t);
    // The light around it is brighter on the side that turns towards us.
    float angle = atan2(p.y, p.x), side = 0.65 + 0.35 * sin(angle - progress * 14 * (k.x < 0 ? -1 : 1));
    float past = x - R, glow = open * side * (past < 0 ? exp(past / (2 * unit)) : 0.9 * exp(-past / (4 * unit)) + 0.4 * exp(-past / (0.45 * R + 1)));
    glow *= smoothstep(60 * unit, 0, x - 0.5 * min(size.x, size.y));
    float3 light = hue(lerp(float3(1, 0.45, 0.1), float3(1, 0.93, 0.8), saturate(glow * glow)), k.w) * glow;
    float black = saturate(R - x + 0.5) * step(0.5, R);
    col = lerp(col, float4(0, 0, 0, 1), black);
    return saturate(float4(col.rgb + light, max(col.a, glow * 0.8)));
}

// The back of the page, or its front with the shadow of what has been turned over it.
float4 peel(float2 uv, float inside, float shade, float back) {
    float4 c = tex.Sample(smp, saturate(uv)) * inside;
    float2 q = (uv - 0.5) * size;
    float s = dot(q, pull);
    if (back > 0.5) c.rgb = lerp(c.rgb, 0.95 * c.a, k.z);
    else if (s < lifted) {
        float2 above = (q + pull * (2 * (lifted - s) + PI * curl)) / size;       // the part of the page that lies over this
        float away = length(max(abs(above) - 0.5, 0) * size);
        shade *= 1 - 0.4 * smoothstep(45 * unit, 0, away) * smoothstep(0, 0.12, progress);
    }
    c.rgb *= shade;
    return c * opacity;
}

float4 tap(float2 uv) {
    float2 e = min(uv, 1 - uv) * size;
    return tex.SampleLevel(smp, saturate(uv), 0) * saturate(min(e.x, e.y) + 0.5);
}

// A broken signal: rows jump sideways, the colours come apart, and blocks drop out.
float4 glitch(float2 uv) {
    float jump = floor(progress * k.w), s = 0;
    float much = smoothstep(0, 0.25, progress) * (0.3 + 0.7 * hash(float2(jump, seed * 100)));
    float2 row = floor(uv.y * size.y / (k.x * unit) / float2(4, 1)) + seed * 100;
    if (hash(float2(row.x, jump * 7.1)) > 0.5) s += hash(float2(row.x, jump * 7.1 + 3)) - 0.5;
    if (hash(float2(row.y, jump * 5.3)) > 0.8) s += 1.6 * (hash(float2(row.y, jump * 5.3 + 3)) - 0.5);
    uv.x -= s * 300 * unit * k.y * much / size.x;
    float2 apart = float2(k.z * unit * much / size.x, 0);
    float4 r = tap(uv + apart), g = tap(uv), b = tap(uv - apart);
    float4 c = float4(r.r, g.g, b.b, max(g.a, max(r.a, b.a)));
    float2 block = floor(uv * size / (k.x * unit * float2(4, 1))) + seed * 100;
    float last_ = 0.3 + 0.68 * hash(block), kind = hash(block + 17.7);
    if (progress > last_ - 1.5 / k.w && kind > 0.6)
        c.rgb = lerp(c.rgb, (kind > 0.87 ? float3(0, 0.95, 1) : kind > 0.74 ? float3(1, 0.05, 0.6) : 1 - c.rgb) * c.a, 0.85 * smoothstep(0, 0.1, progress));
    c.rgb *= 1 - 0.3 * much * step(0.5, frac(uv.y * size.y / (4 * unit)));
    return c * step(progress, last_);
}

// Alt+Tab. k.x is what to draw: 0 a window, 1 its reflection, 2 the dark behind them all, 3 a name,
// 4 the outline of the selected one. k.y is how bright (or dark) it is, k.z how strong the reflection, and k.w the
// radius of the corners. For an outline, k.y is its colour and k.z its width.
float4 cover(float2 uv) {
    if (k.x == 2) return float4(0, 0, 0, saturate(k.y * (0.88 + 0.5 * dot(uv - 0.5, uv - 0.5)))) * opacity;
    if (k.x == 3) return tex.Sample(smp, uv) * opacity;
    float2 box = tgt.zw - tgt.xy, q = abs(uv - 0.5) * box - 0.5 * box + k.w;
    float d = length(max(q, 0)) + min(max(q.x, q.y), 0) - k.w;      // pixels outside the window
    if (k.x == 4) {
        float past = abs(d) - 0.5 * k.z, a = saturate(max(0.5 - past, d > 0 ? 0.5 * exp(-max(past, 0) / (10 * unit)) : 0));
        return float4(hue(float3(0.545, 0.486, 1), k.y) * a, a) * opacity;
    }
    float4 c = tex.Sample(smp, saturate(uv)) * saturate(0.5 - d / max(fwidth(d), 1e-4));
    c.rgb *= k.y;
    if (k.x == 1) return c * k.z * pow(saturate(uv.y * 1.6 - 0.6), 1.7) * opacity;
    c.a += (1 - c.a) * 0.5 * shadow * exp(-max(d, 0) / (16 * unit)) * smoothstep(60 * unit, 30 * unit, d);
    return c * opacity;
}

// How dark a blurred rectangle is, moved down by `down`; lo and hi are the distances to its edges.
float blurred(float2 lo, float2 hi, float blur, float down) {
    float4 z = float4(lo.x, lo.y - down, hi.x, hi.y + down) / blur;
    float4 part = 1 / (1 + exp(-1.5976 * z - 0.07056 * z * z * z));   // very nearly the normal distribution
    return saturate(part.x + part.z - 1) * saturate(part.y + part.w - 1);
}

float4 ps(V i) : SV_Target {
    float2 fw = max(fwidth(i.uv), 1e-6);
    float2 lo = i.uv / fw, hi = (1 - i.uv) / fw;   // pixels to each edge
    [branch] if (mode == GENIE || mode == LAMP) {
        // Inside the button the sheet melts away with depth, so that it is never cut off in a line. A window
        // that reached over the taskbar to begin with keeps that part until the bend has started.
        float depth = saturate((i.pos.y - mouth) / (end - mouth));
        if (down ? win.w > mouth + 1 : win.y < mouth - 1) depth *= bend;
        float melt = 1 - smoothstep(0, 0.9, depth);
        // Soften the slanted left/right edges: by one pixel outside, and more the deeper it goes.
        float edge = saturate((min(lo.x, hi.x) + 0.5) / lerp(1, 9, smoothstep(0, 0.6, depth)));
        return tex.Sample(smp, i.uv) * (opacity * edge * melt);   // premultiplied
    }
    float inside = saturate(min(min(lo.x, hi.x), min(lo.y, hi.y)) + 0.5);
    if (mode == BURN) return burn(i.uv, inside);
    if (mode == BEAM) return beam(i.uv, inside);
    if (mode == TV) return tv(i.uv);
    if (mode == MELT) return melt(i.uv, i.shade, i.fade);
    if (mode == PIXELATE) return pixelate(i.uv);
    if (mode == RAIN) return rain(i.uv);
    if (mode == HOLE) return hole(i.uv);
    if (mode == GLITCH) return glitch(i.uv);
    if (mode == PEEL) return peel(i.uv, inside, i.shade, i.fade);
    if (mode == COVER) return cover(i.uv);
    if (mode == EXPLODE || mode == FOLD || mode == DOMINO || mode == ROLL || mode == RIBBONS || mode == BLINDS || mode == SHRED || mode == SAND) inside = 1;  // no soft edges where pieces meet
    float4 c = tex.Sample(smp, saturate(i.uv)) * inside;
    c.rgb *= i.shade;
    if (mode == SHATTER) {
        // The cracks: a bright line with a dark one beside it.
        float3 e = i.rim / max(fwidth(i.rim), 1e-6);
        float d = min(e.x, min(e.y, e.z)) / unit, seen = smoothstep(0, 0.08, 1.15 * progress / k.y - length((i.uv - hit) * size) / reach);
        c.rgb = lerp(c.rgb, c.a, 0.6 * saturate(1.4 - d) * seen) * (1 - 0.35 * saturate(1 - abs(d - 2.2)) * seen);
    }
    if (mode == WOBBLE) {
        // Hiding the real window hides its shadow too, so draw one just like it, or it would show when they change places.
        float s = 1 - (1 - 0.311 * blurred(lo, hi, 19.4 * unit, 27.6 * unit)) * (1 - 0.071 * blurred(lo, hi, 5.4 * unit, -11.4 * unit));
        c.a += (1 - c.a) * s * shadow;
    }
    return c * opacity * i.fade;
}
)";
