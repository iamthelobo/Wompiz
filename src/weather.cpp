#define _WIN32_WINNT 0x0A00
#define NOMINMAX
#include "weather.h"

#include <windows.h>
#include <windowsx.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "effects.h"
#include "switcher.h"
#include "ui.h"

using Microsoft::WRL::ComPtr;

namespace {

const wchar_t kClass[] = L"Wompiz.Weather";

// Everything is drawn from lists of these. a: where it is, how large, and its kind. What the rest means depends on that:
//   SNOW, GLOW, STAR   b: colour and strength; STAR also c: angle; GLOW with 1 at the end of c has no core
//   FIRE               b: heat and strength
//   PILE               a: left, right and the edge it lies on; b: its height on the left and right
//   LINE               c: where it ends, how white its core is, and whether it glows; b: colour and strength
//   LEAF, CRYSTAL      b: colour and strength; c: angle, and how much of its width is seen or how far it has grown
struct Element { float a[4], b[4], c[4] = {}; };
enum { SNOW, FIRE, PILE, GLOW, LINE, LEAF, STAR, CRYSTAL };

struct Layer {
    std::vector<Element> list;
    float degrees = 0, tint[2] = {1, 1};  // turns its colours, see hue()
    bool brightest = false;               // where its parts overlap, the brightest counts, instead of all together
};

struct Constants { float view[2], origin[2], unit, degrees, tint[2]; unsigned first, unused[3]; };

const char kShader[] = R"(
cbuffer C : register(b0) { float2 view, origin; float unit, degrees; float2 tint; uint first; }
struct E { float4 a, b, c; };
StructuredBuffer<E> list : register(t0);
struct V { float4 pos : SV_Position; float2 q : TEXCOORD0; nointerpolation float4 b : TEXCOORD1; nointerpolation uint kind : TEXCOORD2; float seen : TEXCOORD3; nointerpolation float4 c : TEXCOORD4; };
static const float2 Q[6] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};

V vs(uint id : SV_VertexID) {
    E e = list[first + id / 12];
    uint c = id % 12;
    float2 q = Q[c % 6], p;
    V o;
    o.kind = (uint)e.a.w;
    o.b = e.b;
    o.c = e.c;
    o.seen = 1;
    if (o.kind == 2) {
        // Its body, and above that a thin edge that fades out, so that it looks smooth.
        float h = lerp(e.b.x, e.b.y, q.x);
        p.x = lerp(e.a.x, e.a.y, q.x);
        p.y = c < 6 ? e.a.z - h * (1 - q.y) : e.a.z - h - 1.5 * unit * (1 - q.y);
        o.seen = saturate(h / (1.5 * unit)) * (c < 6 ? 1 : q.y);
        o.q = float2(h, c < 6 ? h * (1 - q.y) : h);
    } else if (o.kind == 4) {
        float2 d = e.c.xy - e.a.xy;
        float len = length(d), w = e.a.z;
        d = len > 0.001 ? d / len : float2(1, 0);
        float2 at = float2(lerp(-w, len + w, q.x), (q.y * 2 - 1) * w) * (c < 6);
        p = e.a.xy + d * at.x + float2(-d.y, d.x) * at.y;
        o.q = at / w;
        o.seen = len / w;
    } else {
        p = e.a.xy + (q * 2 - 1) * e.a.z * (c < 6);
        o.q = q * 2 - 1;
    }
    p = (p - origin) / view * 2 - 1;
    o.pos = float4(p.x, -p.y, 0, 1);
    return o;
}

// The same as in shaders.h.
float3 hue(float3 c) {
    float s, k;
    sincos(radians(degrees), s, k);
    float3 n = 0.57735;
    c = max(0, c * k + cross(n, c) * s + n * dot(n, c) * (1 - k));
    return max(0, lerp(max(c.r, max(c.g, c.b)), c, tint.x)) * tint.y;
}

float2 turned(float2 p, float angle) {
    float s, c;
    sincos(angle, s, c);
    return float2(p.x * c + p.y * s, p.y * c - p.x * s);
}

float4 leaf(V i) {
    float2 p = turned(i.q, i.c.x);
    p.y /= max(0.12, abs(i.c.y));
    float soft = max(0.02, fwidth(p.y)), x = p.x, y = abs(p.y);
    float wide = 0.62 * sqrt(saturate(1 - x * x)) * (0.72 - 0.38 * x) * (1 + 0.10 * sin(x * 26)) * (x > -0.72);
    float a = smoothstep(soft, -soft, y - wide);
    float stem = smoothstep(soft, -soft, y - 0.035) * (x > -1) * (x < -0.6);
    float veins = smoothstep(0.03 + soft, 0.0, y) + 0.6 * smoothstep(0.10, 0.0, abs(frac(x * 3.2 - y * 2.4) - 0.5)) * (y < wide);
    float3 c = hue(i.b.rgb) * (p.y > 0 ? 1 : 0.86) * (1 - 0.28 * saturate(veins));
    return float4(lerp(c, c * 0.55, stem * (1 - a)), 1) * max(a, stem) * i.b.w;
}

// Six arms with twigs on both sides.
float4 crystal(V i) {
    float r = length(i.q), grown = i.c.y;
    float a = (atan2(i.q.y, i.q.x) + i.c.x) / 1.0471976;
    a = abs(a - round(a)) * 1.0471976;
    float2 p = float2(cos(a), sin(a)) * r;
    float soft = max(0.012, fwidth(r)), near_ = p.y - 0.022;
    for (int t = 0; t < 4; ++t) {
        float2 d = p - float2(0.24 + 0.18 * t, 0);
        float along = clamp(dot(d, float2(0.5, 0.866)), 0, 0.26 - 0.05 * t + 0.10 * (t == 1));
        near_ = min(near_, length(d - along * float2(0.5, 0.866)) - 0.016);
    }
    float s = smoothstep(soft, -soft, near_) * (r < 0.97 * grown), haze = 0.22 * saturate(1 - r / max(0.05, grown));
    return float4(lerp(hue(i.b.rgb), 1, 0.45 * s), 1) * saturate(s * 0.92 + haze) * i.b.w;
}

float4 ps(V i) : SV_Target {
    if (i.kind == 2) {
        // White on top, and a little blue in its depth, so that it can be told from a white window.
        float deep = saturate((i.q.x - i.q.y) / (14 * unit));
        return float4(lerp(float3(0.98, 0.99, 1), float3(0.74, 0.82, 0.93), deep), 1) * i.seen;
    }
    if (i.kind == 5) return leaf(i);
    if (i.kind == 7) return crystal(i);
    if (i.kind == 4) i.q.x -= clamp(i.q.x, 0, i.seen);
    float d = dot(i.q, i.q);
    if (d >= 1) discard;
    if (i.kind == 0) {
        float a = smoothstep(1, 0.25, d) * i.b.w;
        return float4(i.b.rgb * lerp(0.82, 1, 1 - d), 1) * a;
    }
    float f = (1 - d) * (1 - d);
    if (i.kind == 1) {
        float heat = i.b.x * (0.45 + 0.55 * f);
        float3 hot = lerp(float3(0.75, 0.10, 0.02), float3(1.0, 0.50, 0.08), smoothstep(0.12, 0.5, heat));
        hot = lerp(hot, float3(1.0, 0.90, 0.58), smoothstep(0.5, 0.95, heat));
        return saturate(float4(hue(hot), 0.6) * f * i.b.y);
    }
    float3 c = hue(i.b.rgb);
    if (i.kind == 4 && i.c.w < 0.5) return float4(c, 1) * (1 - d) * i.b.w;
    if (i.kind == 6) {
        float2 p = turned(i.q, i.c.x);
        f *= 0.05 / (abs(p.x * p.y) * 6 + 0.05);
    }
    // A bright core in a haze of its colour. It has to show on white too, so it is not only light.
    float core = 1 - smoothstep(0.08, 0.32, sqrt(d)), white = i.kind == 4 ? i.c.z : i.kind == 6 ? 0.4 : 0.7;
    if (i.kind == 3 && i.c.w > 0.5) core = 0;
    return saturate(float4(c * f * 0.9 + lerp(c, 1, white) * core, max(core, 0.6 * f)) * i.b.w);
}
)";

double now() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

std::mt19937 g_dice(GetTickCount());
float random(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(g_dice); }

// ---------------------------------------------------------------- drawing

class Canvas {
public:
    struct Surface {
        RECT rc = {};
        HWND hwnd = nullptr;
        float unit = 1;
        ComPtr<IDXGISwapChain1> swap;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<IDCompositionTarget> target;
        ComPtr<IDCompositionVisual> visual;
        bool shown = false, away = false;  // away: a game or a video fills that monitor
    };
    std::vector<Surface> surfaces;

    static std::vector<RECT> monitors() {
        std::vector<RECT> v;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT r, LPARAM p) -> BOOL {
            ((std::vector<RECT>*)p)->push_back(*r);
            return TRUE;
        }, (LPARAM)&v);
        return v;
    }

    bool ready() const { return dev_ != nullptr; }

    bool same() const {
        auto m = monitors();
        bool ok = m.size() == surfaces.size();
        for (size_t i = 0; ok && i < m.size(); ++i) ok = EqualRect(&m[i], &surfaces[i].rc);
        return ok;
    }

    bool open() {
        if (create()) return true;
        close();
        return false;
    }

    void close() {
        for (auto& s : surfaces) if (s.hwnd) DestroyWindow(s.hwnd);
        *this = Canvas();
    }

    static void show(Surface& s, bool on) {
        if (s.shown == on) return;
        SetWindowPos(s.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | (on ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
        s.shown = on;
    }

    // Normally the mouse goes through to what is below.
    void clickable(bool on) {
        for (auto& s : surfaces) {
            LONG_PTR ex = GetWindowLongPtrW(s.hwnd, GWL_EXSTYLE);
            SetWindowLongPtrW(s.hwnd, GWL_EXSTYLE, on ? ex & ~(LONG_PTR)WS_EX_TRANSPARENT : ex | WS_EX_TRANSPARENT);
            if (on) SetWindowPos(s.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    bool draw(const std::vector<const Layer*>& layers) {
        size_t all = 0;
        for (auto* l : layers) all += l->list.size();
        if (all > room_) {
            room_ = std::max<size_t>(4096, all * 3 / 2);
            D3D11_BUFFER_DESC bd = {(UINT)(room_ * sizeof(Element)), D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
                                    D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(Element)};
            view_.Reset();
            if (FAILED(dev_->CreateBuffer(&bd, nullptr, buffer_.ReleaseAndGetAddressOf())) ||
                FAILED(dev_->CreateShaderResourceView(buffer_.Get(), nullptr, &view_))) {
                room_ = 0;
                return false;
            }
        }
        if (all) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx_->Map(buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
            auto* to = (Element*)m.pData;
            for (auto* l : layers) to = std::copy(l->list.begin(), l->list.end(), to);
            ctx_->Unmap(buffer_.Get(), 0);
        }
        for (auto& s : surfaces) {
            show(s, !s.away);
            if (s.away) continue;
            const float clear[4] = {};
            ctx_->ClearRenderTargetView(s.rtv.Get(), clear);
            ctx_->OMSetRenderTargets(1, s.rtv.GetAddressOf(), nullptr);
            ctx_->RSSetState(raster_.Get());
            const float w = float(s.rc.right - s.rc.left), h = float(s.rc.bottom - s.rc.top);
            D3D11_VIEWPORT vp = {0, 0, w, h, 0, 1};
            ctx_->RSSetViewports(1, &vp);
            ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx_->VSSetShader(vs_.Get(), nullptr, 0);
            ctx_->PSSetShader(ps_.Get(), nullptr, 0);
            ctx_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
            ctx_->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
            ctx_->VSSetShaderResources(0, 1, view_.GetAddressOf());
            unsigned first = 0;
            for (auto* l : layers) {
                if (l->list.empty()) continue;
                Constants c = {{w, h}, {(float)s.rc.left, (float)s.rc.top}, s.unit, l->degrees, {l->tint[0], l->tint[1]}, first, {}};
                ctx_->UpdateSubresource(cb_.Get(), 0, nullptr, &c, 0, 0);
                ctx_->OMSetBlendState((l->brightest ? brightest_ : blend_).Get(), nullptr, ~0u);
                ctx_->Draw((UINT)l->list.size() * 12, 0);
                first += (unsigned)l->list.size();
            }
            if (FAILED(s.swap->Present(0, 0))) return false;
        }
        return SUCCEEDED(dev_->GetDeviceRemovedReason());
    }

private:
    bool create() {
        D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_0};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, want, 1, D3D11_SDK_VERSION, &dev_, nullptr, &ctx_))) return false;
        ComPtr<ID3DBlob> code[2], err;
        for (int i : {0, 1})
            if (FAILED(D3DCompile(kShader, sizeof kShader - 1, "weather", nullptr, nullptr, i ? "ps" : "vs", i ? "ps_5_0" : "vs_5_0",
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code[i], err.ReleaseAndGetAddressOf()))) {
                if (err) logf("weather: %s", (const char*)err->GetBufferPointer());
                return false;
            }
        dev_->CreateVertexShader(code[0]->GetBufferPointer(), code[0]->GetBufferSize(), nullptr, &vs_);
        dev_->CreatePixelShader(code[1]->GetBufferPointer(), code[1]->GetBufferSize(), nullptr, &ps_);
        D3D11_BUFFER_DESC bd = {sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        dev_->CreateBuffer(&bd, nullptr, &cb_);
        D3D11_BLEND_DESC bl = {};
        bl.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                              D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
        dev_->CreateBlendState(&bl, &blend_);
        bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
        dev_->CreateBlendState(&bl, &brightest_);
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        dev_->CreateRasterizerState(&rd, &raster_);

        ComPtr<IDXGIDevice1> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(dev_.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
        dxgi->SetGPUThreadPriority(-3);  // everything else comes first
        dxgi->SetMaximumFrameLatency(1);
        if (FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp_)))) return false;
        for (const RECT& r : monitors()) {
            Surface s;
            s.rc = r;
            s.hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                     kClass, L"Wompiz weather", WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!s.hwnd) return false;
            surfaces.push_back(s);
            Surface& to = surfaces.back();
            SetLayeredWindowAttributes(s.hwnd, 0, 255, LWA_ALPHA);
            SetPropW(s.hwnd, L"NonRudeHWND", (HANDLE)TRUE);  // or the taskbar might take it for a fullscreen program
            to.unit = GetDpiForWindow(s.hwnd) / 96.f;
            DXGI_SWAP_CHAIN_DESC1 sc = {};
            sc.Width = r.right - r.left;
            sc.Height = r.bottom - r.top;
            sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sc.SampleDesc.Count = 1;
            sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc.BufferCount = 2;
            sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            ComPtr<ID3D11Texture2D> back;
            if (FAILED(factory->CreateSwapChainForComposition(dev_.Get(), &sc, nullptr, &to.swap)) || FAILED(to.swap->GetBuffer(0, IID_PPV_ARGS(&back))) ||
                FAILED(dev_->CreateRenderTargetView(back.Get(), nullptr, &to.rtv)) || FAILED(dcomp_->CreateTargetForHwnd(s.hwnd, TRUE, &to.target)) ||
                FAILED(dcomp_->CreateVisual(&to.visual))) return false;
            to.visual->SetContent(to.swap.Get());
            to.target->SetRoot(to.visual.Get());
        }
        return SUCCEEDED(dcomp_->Commit());
    }

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Buffer> cb_, buffer_;
    ComPtr<ID3D11ShaderResourceView> view_;
    ComPtr<ID3D11BlendState> blend_, brightest_;
    ComPtr<ID3D11RasterizerState> raster_;
    size_t room_ = 0;
};

// ---------------------------------------------------------------- sparks

// Whatever flies about and burns out: the sparks of fireworks, of a drawing, and behind the pointer.
struct Bit {
    float x, y, vx, vy, life, size, unit;
    float rgb[3];
    int kind = LINE;         // LINE: drawn as a streak, as long as it is fast
    float gravity = 0.0009f, drag = 1500, streak = 28, angle = 0, spin = 0;
    float flicker = 0;       // from 0 to 1
    float age = 0;
};

class Bits {
public:
    bool any() const { return !bits_.empty(); }
    int count() const { return (int)bits_.size(); }
    void clear() { bits_.clear(); }
    void add(const Bit& b) { if (bits_.size() < kMost) bits_.push_back(b); }

    void step(float ms) {
        for (auto& b : bits_) {
            b.age += ms;
            float slow = std::exp(-ms / b.drag);
            b.vx *= slow;
            b.vy = b.vy * slow + b.gravity * b.unit * ms;
            b.x += b.vx * ms;
            b.y += b.vy * ms;
            b.angle += b.spin * ms;
        }
        std::erase_if(bits_, [](const Bit& b) { return b.age >= b.life; });
    }

    void draw(std::vector<Element>& list) const {
        for (auto& b : bits_) {
            float left = 1 - b.age / b.life, s = std::min(1.f, 2.2f * left);
            if (b.flicker > 0) s *= 1 - b.flicker * random(0, 1);
            if (b.kind == LINE)
                list.push_back({{b.x, b.y, b.size * (0.5f + 0.5f * left), LINE}, {b.rgb[0], b.rgb[1], b.rgb[2], s}, {b.x - b.vx * b.streak, b.y - b.vy * b.streak, 0.75f * left, 1}});
            else
                list.push_back({{b.x, b.y, b.size * (0.4f + 0.6f * std::sin(3.14f * std::min(1.f, 0.25f + 0.75f * b.age / b.life))), (float)b.kind}, {b.rgb[0], b.rgb[1], b.rgb[2], s}, {b.angle}});
        }
    }

private:
    static constexpr size_t kMost = 14000;
    std::vector<Bit> bits_;
};

// ---------------------------------------------------------------- snow, rain and leaves

bool inside(const RECT& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

class Sky {
public:
    // pile: how high snow gets. lie: how long leaves stay, in ms. splash: how much of it rain makes.
    struct Look { Mode mode = MODE_NONE; float amount = 1, size = 1, speed = 1, wind = 0, pile = 0, splash = 0, lie = 0; };

    bool any() const { return !flakes_.empty(); }
    int flakes() const { return (int)flakes_.size(); }

    // Without weather no more falls, and what lies on the windows comes down.
    void step(const std::vector<Canvas::Surface>& screens, const Look& k, double t, float ms) {
        const bool on = k.mode == MODE_SNOW || k.mode == MODE_RAINFALL || k.mode == MODE_LEAVES;
        if (!on) {
            for (auto& w : windows_) shed(w, 1, 0, 0), drop(w, 1, 0);
            windows_.clear();
        } else {
            look(screens, k, t, ms);
        }
        const float gust = std::sin((float)std::fmod(t, 1e7) * 0.00031f) * 0.5f + std::sin((float)std::fmod(t, 1e7) * 0.00083f) * 0.25f;
        for (auto& s : screens) {
            if (!on || s.away) continue;
            const float w = float(s.rc.right - s.rc.left), h = float(s.rc.bottom - s.rc.top);
            // How many there are at a time on a screen of 2560 x 1440, however fast they fall, and how fast that is.
            const float many = k.mode == MODE_RAINFALL ? 260.f : k.mode == MODE_LEAVES ? 60.f : 450.f;
            const float fast = k.mode == MODE_RAINFALL ? 1.9f : 0.07f;
            float due = k.amount * many * w * h / (3.7e6f * s.unit * s.unit) * ms * fast * k.speed * s.unit / h;
            for (int n = (int)(due + random(0, 1)); n > 0 && flakes_.size() < kMost; --n) {
                Flake f;
                f.unit = s.unit;
                f.close = random(0, 1) < 0.15f;  // these fall in front of everything
                f.phase = random(0, 6.28f);
                f.y = (float)s.rc.top;
                if (k.mode == MODE_RAINFALL) {
                    f.kind = DROP;
                    f.vy = random(1.6f, 2.2f) * k.speed * s.unit * (f.close ? 1.25f : 1);
                    f.vx = 0.55f * k.wind * f.vy;
                    f.size = random(18, 38) * s.unit;
                    float slant = 0.55f * k.wind * h;
                    f.x = s.rc.left - std::max(0.f, slant) + random(0, 1) * (w + std::abs(slant));
                } else {
                    f.kind = k.mode == MODE_LEAVES ? LEAFLET : FLAKE;
                    f.vy = random(0.05f, 0.09f) * k.speed * s.unit * (f.close ? 1.5f : 1);
                    f.size = (f.close ? random(4.5f, 7) : random(1.8f, 4.2f)) * k.size * s.unit;
                    if (k.mode == MODE_LEAVES) {
                        f.size = random(9, 17) * (f.close ? 1.35f : 1) * k.size * s.unit;
                        f.spin = random(-0.0016f, 0.0016f);
                        f.shade = (int)random(0, 4.999f);
                    }
                    f.x = s.rc.left + random(-0.2f, 1.2f) * w;
                    f.y -= f.size;
                }
                flakes_.push_back(f);
            }
        }
        for (size_t i = 0; i < flakes_.size();) {
            if (move(i, screens, k, gust, ms)) { ++i; continue; }
            flakes_[i] = flakes_.back();
            flakes_.pop_back();
        }
    }

    void draw(std::vector<Element>& list) const {
        for (size_t i = 0; i < windows_.size(); ++i) {
            const Window& w = windows_[i];
            if (w.empty && w.leaves.empty()) continue;
            const float base = (float)w.rc.top;
            // Not where another window lies over it.
            std::vector<std::pair<float, float>> covered;
            for (size_t o = 0; o < i; ++o)
                if (windows_[o].rc.top <= w.rc.top - 1 && windows_[o].rc.bottom > w.rc.top - 1) covered.push_back({(float)windows_[o].rc.left, (float)windows_[o].rc.right});
            auto hidden = [&](float l, float r) { return std::any_of(covered.begin(), covered.end(), [&](auto& o) { return r > o.first && l < o.second; }); };
            for (size_t c = 0; !w.empty && c + 1 < w.snow.size(); ++c) {
                if (w.snow[c] + w.snow[c + 1] < 0.2f) continue;
                float l = w.rc.left + (c + 0.5f) * w.cell, r = l + w.cell;
                if (!hidden(l, r)) list.push_back({{l, r, base + 1, PILE}, {w.snow[c], w.snow[c + 1], 0, 0}});
            }
            for (auto& f : w.leaves) {
                float x = w.rc.left + f.x, seen = std::min(1.f, f.lie / 1200);
                if (!hidden(x - f.size * 0.5f, x + f.size * 0.5f)) list.push_back(leafAt(f, x, base - f.size * 0.22f, 0.42f, seen));
            }
        }
        for (auto& f : flakes_) switch (f.kind) {
            case FLAKE: case POWDER: list.push_back({{f.x, f.y, f.size, SNOW}, {0.95f, 0.98f, 1, f.close ? 0.75f : 0.95f}}); break;
            case DROP: {
                float part = f.size / std::hypot(f.vx, f.vy);
                list.push_back({{f.x, f.y, (f.close ? 2.4f : 1.7f) * f.unit, LINE}, {0.66f, 0.80f, 0.96f, f.close ? 0.9f : 0.75f}, {f.x - f.vx * part, f.y - f.vy * part}});
                break;
            }
            case SPLASH: list.push_back({{f.x, f.y, f.size, LINE}, {0.74f, 0.86f, 0.98f, 0.7f}, {f.x - f.vx * 14, f.y - f.vy * 14}}); break;
            case LEAFLET: list.push_back(leafAt(f, f.x, f.y, 0.35f + 0.65f * std::abs(std::cos(f.phase * 1.7f)), 1)); break;
        }
    }

private:
    static constexpr size_t kMost = 9000;
    enum Kind { FLAKE, POWDER, DROP, SPLASH, LEAFLET };
    struct Flake {
        float x = 0, y = 0, vx = 0, vy = 0, size = 1, phase = 0, unit = 1;
        Kind kind = FLAKE;
        bool close = false;
        float spin = 0, angle = random(0, 6.28f), lie = 0;  // for leaves
        int shade = 0;
    };
    struct Window {
        HWND h;
        RECT rc;
        bool holds, empty = true;   // holds: things stay on it
        float unit, cell;
        std::vector<float> snow;    // how high it lies, from left to right
        std::vector<Flake> leaves;  // x is from its left edge
    };

    static Element leafAt(const Flake& f, float x, float y, float turn, float seen) {
        static const float shades[5][3] = {{0.85f, 0.42f, 0.10f}, {0.78f, 0.22f, 0.10f}, {0.92f, 0.66f, 0.16f}, {0.60f, 0.34f, 0.14f}, {0.66f, 0.56f, 0.18f}};
        auto& c = shades[f.shade];
        return {{x, y, f.size, LEAF}, {c[0], c[1], c[2], seen}, {f.angle, turn}};
    }

    static bool counts(HWND h) {
        if (!IsWindowVisible(h) || IsIconic(h)) return false;
        LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (ex & WS_EX_TRANSPARENT) return false;
        DWORD cloaked = 0;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
        if (cloaked) return false;
        wchar_t c[64] = {};
        GetClassNameW(h, c, 64);
        for (auto name : {L"Progman", L"WorkerW", kClass, L"Wompiz.Overlay"})  // the desktop, and what is drawn over it
            if (!lstrcmpW(c, name)) return false;
        return true;
    }

    static bool place(HWND h, RECT& r) { return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)) && r.right - r.left > 8 && r.bottom - r.top > 8; }

    // Whether anything can lie on it: not on tooltips and the like, and there has to be room above.
    static bool holding(HWND h, const RECT& r, const std::vector<Canvas::Surface>& screens, float& unit) {
        wchar_t c[64] = {};
        GetClassNameW(h, c, 64);
        bool bar = !lstrcmpW(c, L"Shell_TrayWnd") || !lstrcmpW(c, L"Shell_SecondaryTrayWnd");
        for (auto& s : screens) {
            if (!inside(s.rc, (r.left + r.right) / 2.f, (float)std::clamp(r.top, s.rc.top, s.rc.bottom - 1))) continue;
            unit = s.unit;
            return (bar || !(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) && r.right - r.left > 120 * unit && (bar || r.bottom - r.top > 24 * unit) && r.top > s.rc.top + 8 * unit;
        }
        return false;
    }

    // Sees where the windows are now, and what that does to what lies on them.
    void look(const std::vector<Canvas::Surface>& screens, const Look& k, double t, float ms) {
        if (t - listed_ > 100) {
            listed_ = t;
            std::vector<HWND> all;
            EnumWindows([](HWND h, LPARAM p) -> BOOL { if (counts(h)) ((std::vector<HWND>*)p)->push_back(h); return TRUE; }, (LPARAM)&all);
            std::vector<Window> next;
            for (HWND h : all) {
                auto old = std::find_if(windows_.begin(), windows_.end(), [&](auto& w) { return w.h == h; });
                if (old != windows_.end()) {
                    next.push_back(std::move(*old));
                    old->h = nullptr;
                    continue;
                }
                Window w = {};
                w.h = h;
                w.empty = true;
                w.unit = 1;
                if (!place(h, w.rc)) continue;
                w.holds = holding(h, w.rc, screens, w.unit);
                w.cell = std::round(4 * w.unit);
                fit(w, w.rc);
                next.push_back(std::move(w));
            }
            for (auto& w : windows_)
                if (w.h) shed(w, 1, 0, 0), drop(w, 1, 0);  // it was closed or minimized
            windows_.swap(next);
        }
        for (auto& w : windows_) {
            RECT r;
            if (!place(w.h, r)) continue;
            const RECT was = w.rc;
            bool moved = r.left != was.left || r.top != was.top, sized = r.right - r.left != was.right - was.left;
            if (moved || sized) w.holds = holding(w.h, r, screens, w.unit);
            if (!w.holds || k.mode != MODE_SNOW) shed(w, 1, 0, 0);
            if (!w.holds || k.mode != MODE_LEAVES) drop(w, 1, 0);
            if (moved && (!w.empty || !w.leaves.empty())) {
                // Carried along slowly, it stays. The faster it goes, the more is left behind.
                float vx = (r.left - was.left) / ms, vy = (r.top - was.top) / ms, fast = std::hypot(vx, vy) / w.unit - 0.45f;
                if (fast > 0) {
                    float part = 1 - std::exp(-fast * 0.008f * ms);
                    shed(w, part, vx, vy);
                    drop(w, part, vx);
                }
            }
            if (sized) fit(w, r);
            w.rc = r;
            for (auto& f : w.leaves) f.lie -= ms;
            std::erase_if(w.leaves, [&](const Flake& f) { return f.lie <= 0 || f.x < 0 || f.x >= r.right - r.left; });
            if (!w.empty) settle(w, k);
        }
    }

    // Gives it as many columns as it is wide. When it is made wider or narrower, the snow stays where it is on the screen.
    static void fit(Window& w, const RECT& r) {
        std::vector<float> to(std::max<size_t>(2, (size_t)((r.right - r.left) / w.cell)));
        int by = (int)std::lround((r.left - w.rc.left) / w.cell);
        for (int i = 0; i < (int)to.size(); ++i)
            if (i + by >= 0 && i + by < (int)w.snow.size()) to[i] = w.snow[i + by];
        w.snow.swap(to);
        for (auto& f : w.leaves) f.x -= r.left - w.rc.left;
    }

    // It cannot lie steeper than this, nor higher than was asked for, and less so near the round corners.
    static float highest(const Window& w, size_t i, const Look& k) {
        float edge = (std::min(i, w.snow.size() - 1 - i) - 1.f) * w.cell / (45 * w.unit), hills = 0.8f + 0.2f * std::sin(i * w.cell / w.unit * 0.021f + (float)((size_t)w.h % 97));
        return edge <= 0 ? 0 : k.pile * w.unit * std::sqrt(std::min(1.f, edge)) * hills;
    }
    static void settle(Window& w, const Look& k) {
        const float steep = 0.55f * w.cell;
        w.empty = true;
        for (size_t i = 1; i + 1 < w.snow.size(); ++i) w.snow[i] += 0.03f * (w.snow[i - 1] + w.snow[i + 1] - 2 * w.snow[i]);  // rounded
        for (size_t i = 0; i < w.snow.size(); ++i) {
            if (i + 1 < w.snow.size()) {
                float d = w.snow[i] - w.snow[i + 1], over = std::abs(d) - steep;
                if (over > 0) {
                    over *= d > 0 ? 0.5f : -0.5f;
                    w.snow[i] -= over;
                    w.snow[i + 1] += over;
                }
            }
            w.snow[i] = std::min(w.snow[i], highest(w, i, k));
            if (w.snow[i] > 0.05f) w.empty = false;
        }
    }

    // Part of the snow that lies there falls down.
    void shed(Window& w, float part, float vx, float vy) {
        if (w.empty) return;
        float all = 0, held = 0;
        for (float h : w.snow) all += h * w.cell * part;
        const float each = std::max(14 * w.unit * w.unit, all / 1500);
        for (size_t i = 0; i < w.snow.size(); ++i) {
            float fall = w.snow[i] * part;
            held += fall * w.cell;
            for (; held >= each; held -= each) {
                Flake f;
                f.kind = POWDER;
                f.x = w.rc.left + (i + random(0, 1)) * w.cell;
                f.y = w.rc.top - random(0, 1) * w.snow[i] - 1;
                f.vx = vx * random(0.1f, 0.5f) + random(-0.06f, 0.06f) * w.unit;
                f.vy = std::min(0.f, vy * 0.3f) + random(-0.08f, 0.08f) * w.unit;
                f.size = std::sqrt(each / 2.2f) * random(0.7f, 1.2f);
                f.unit = w.unit;
                if (flakes_.size() < kMost) flakes_.push_back(f);
            }
            w.snow[i] -= fall;
        }
        if (part >= 1) w.empty = true;
    }

    // And part of the leaves.
    void drop(Window& w, float part, float vx) {
        for (size_t i = 0; i < w.leaves.size();) {
            if (random(0, 1) >= part) { ++i; continue; }
            Flake f = w.leaves[i];
            f.x += w.rc.left;
            f.y = w.rc.top - f.size * 0.3f;
            f.vx = vx * random(0.2f, 0.6f);
            f.vy = random(0.05f, 0.09f) * f.unit;
            f.close = true;  // it does not land there again
            flakes_.push_back(f);
            w.leaves[i] = w.leaves.back();
            w.leaves.pop_back();
        }
    }

    void splash(float x, float y, float unit, float much) {
        for (int n = (int)(much * random(1, 3) + random(0, 1)); n > 0 && flakes_.size() < kMost; --n) {
            Flake f;
            f.kind = SPLASH;
            f.x = x;
            f.y = y - 1;
            f.vx = random(-0.16f, 0.16f) * unit;
            f.vy = -random(0.10f, 0.30f) * unit;
            f.size = random(1.3f, 2.1f) * unit;
            f.unit = unit;
            f.lie = y;
            flakes_.push_back(f);
        }
    }

    // False once it has landed, or is out of sight.
    bool move(size_t which, const std::vector<Canvas::Surface>& screens, const Look& k, float gust, float ms) {
        Flake& f = flakes_[which];
        float from = f.y;
        if (f.kind == POWDER || f.kind == SPLASH) {
            f.vy = std::min(f.vy + (f.kind == SPLASH ? 0.0016f : 0.0011f) * f.unit * ms, 0.5f * f.unit);
            f.vx *= std::exp(-ms / 500);
            f.x += f.vx * ms;
        } else if (f.kind == DROP) {
            f.x += f.vx * ms;
        } else {
            f.phase += ms * 0.0013f;
            float sway = f.kind == LEAFLET ? 0.07f * std::sin(f.phase) : 0.018f * std::sin(f.phase);
            f.vx *= std::exp(-ms / 600);
            f.angle += (f.spin + (f.kind == LEAFLET ? 0.0012f * std::cos(f.phase) : 0)) * ms;
            f.x += f.vx * ms + (k.wind * (0.12f + 0.05f * gust) + sway + 0.008f * gust) * f.unit * (f.close ? 1.4f : 1) * ms;
            if (f.kind == LEAFLET) f.y += 0.03f * std::cos(2 * f.phase) * f.unit * ms;  // it glides from side to side
        }
        f.y += f.vy * ms;
        if (f.kind == SPLASH) return f.vy < 0 || f.y < f.lie;
        const Canvas::Surface* on = nullptr;
        for (auto& s : screens) {
            float side = (f.kind == DROP ? 0.6f : 0.25f) * (s.rc.right - s.rc.left);
            if (f.y < s.rc.bottom + f.size && f.y > s.rc.top - 60 * s.unit && f.x > s.rc.left - side && f.x < s.rc.right + side) on = &s;
        }
        if (!on) {
            const float x = f.x, unit = f.unit;
            for (auto& s : screens)
                if (f.kind == DROP && x >= s.rc.left && x < s.rc.right && from < s.rc.bottom && f.y >= s.rc.bottom) { splash(x, (float)s.rc.bottom, unit, k.splash); break; }
            return false;
        }
        if (f.close || f.vy <= 0) return true;
        for (size_t i = 0; i < windows_.size(); ++i) {
            Window& w = windows_[i];
            if (!w.holds || f.x < w.rc.left || f.x >= w.rc.right || f.y < w.rc.top - 200 * w.unit) continue;
            if (from > w.rc.top + 2) {
                if (f.kind == DROP && f.y < w.rc.bottom) return false;  // blown in from the side: that is behind the window
                continue;
            }
            int c = std::min((int)((f.x - w.rc.left) / w.cell), (int)w.snow.size() - 1);
            if (f.y < w.rc.top - w.snow[c]) continue;
            bool covered = false;
            for (size_t o = 0; o < i && !covered; ++o) covered = inside(windows_[o].rc, f.x, w.rc.top - 1.f);
            if (covered) continue;
            if (f.kind == DROP) {
                const float x = f.x, unit = f.unit;
                splash(x, (float)w.rc.top, unit, k.splash);  // f may have moved now
                return false;
            }
            if (f.kind == LEAFLET) {
                if (k.mode != MODE_LEAVES || k.lie <= 0 || w.leaves.size() > 400) return true;
                Flake lying = f;
                lying.x -= w.rc.left;
                lying.angle = random(-0.3f, 0.3f) + (random(0, 1) < 0.5f ? 3.14f : 0);
                lying.lie = k.lie * random(0.6f, 1.4f);
                w.leaves.push_back(lying);
                return false;
            }
            // It is spread over a few columns.
            const float add = f.size * f.size * 2.2f / w.cell;
            static const float part[] = {1 / 9.f, 2 / 9.f, 3 / 9.f, 2 / 9.f, 1 / 9.f};
            for (int d = -2; d <= 2; ++d)
                if (int at = c + d; at >= 0 && at < (int)w.snow.size() && k.pile > 0) w.snow[at] = std::max(w.snow[at], std::min(w.snow[at] + add * part[d + 2], highest(w, at, k)));
            w.empty = false;
            return false;
        }
        return true;
    }

    std::vector<Flake> flakes_;
    std::vector<Window> windows_;  // the one in front comes first
    double listed_ = 0;
};

// ---------------------------------------------------------------- fireflies

class Fireflies {
public:
    bool any() const { return !flies_.empty(); }

    void step(const std::vector<Canvas::Surface>& screens, float amount, float speed, bool on, float ms) {
        if (screens.size() != screens_) flies_.clear(), screens_ = screens.size();
        for (size_t i = 0; i < screens.size(); ++i) {
            const RECT& r = screens[i].rc;
            const float w = float(r.right - r.left), h = float(r.bottom - r.top), unit = screens[i].unit;
            int want = on && !screens[i].away ? std::max(1, (int)(amount * 34 * w * h / (3.7e6f * unit * unit))) : 0, have = 0;
            for (auto& f : flies_) if (f.screen == i) f.leaving = ++have > want;
            for (; have < want; ++have) flies_.push_back({r.left + random(0, w), r.top + random(0, h), random(0, 6.28f), random(0, 6.28f), random(0.6f, 1.4f), 0, i, false});
        }
        for (auto& f : flies_) {
            const RECT& r = screens[f.screen].rc;
            const float unit = screens[f.screen].unit, edge = 60 * unit;
            f.there = std::clamp(f.there + (f.leaving ? -ms : ms) / 1200, 0.f, 1.f);
            f.heading += random(-0.009f, 0.009f) * ms;
            // Back towards the middle at the edges.
            if (f.x < r.left + edge || f.x > r.right - edge || f.y < r.top + edge || f.y > r.bottom - edge) {
                float to = std::atan2((r.top + r.bottom) / 2 - f.y, (r.left + r.right) / 2 - f.x);
                f.heading += std::remainder(to - f.heading, 6.2832f) * 0.0025f * ms;
            }
            f.phase += 0.0021f * f.pace * ms;
            float v = 0.055f * speed * f.pace * unit * ms;
            f.x += std::cos(f.heading) * v;
            f.y += std::sin(f.heading) * v * 0.7f + 0.018f * std::sin(f.phase * 1.9f) * unit * ms;
        }
        std::erase_if(flies_, [](const Fly& f) { return f.leaving && f.there <= 0; });
    }

    void draw(std::vector<Element>& list, const std::vector<Canvas::Surface>& screens, float size) const {
        for (auto& f : flies_) {
            float lit = std::max(0.f, std::sin(f.phase)), unit = screens[f.screen].unit * size;
            lit = f.there * (0.06f + 0.94f * lit * lit);
            list.push_back({{f.x, f.y, 24 * unit * (0.6f + 0.4f * lit), GLOW}, {0.78f, 1, 0.31f, 0.38f * lit}});
            list.push_back({{f.x, f.y, 7 * unit, GLOW}, {0.78f, 1, 0.31f, 0.95f * lit}});
        }
    }

private:
    struct Fly { float x, y, heading, phase, pace, there; size_t screen; bool leaving; };
    std::vector<Fly> flies_;
    size_t screens_ = 0;
};

// ---------------------------------------------------------------- fireworks

class Fireworks {
public:
    bool any() const { return !rockets_.empty() || !flashes_.empty() || sparks_.any(); }
    int sparks() const { return sparks_.count(); }

    // One that bursts at x, y, sent up from the bottom of that screen.
    void launch(float x, float y, const Canvas::Surface& s) {
        if (rockets_.size() > 40) return;
        Rocket r;
        r.unit = s.unit;
        r.y = (float)s.rc.bottom;
        r.vy = -std::sqrt(2 * kGravity * s.unit * std::max(60.f * s.unit, r.y - y));
        r.left = -r.vy / (kGravity * s.unit);
        r.vx = random(-0.10f, 0.10f) * s.unit;
        r.x = x - r.vx * r.left;
        rockets_.push_back(r);
    }

    // Now and then one goes up by itself, about once in so many ms.
    void now_and_then(const std::vector<Canvas::Surface>& screens, double t, double every) {
        if (!next_ || next_ - t > 2 * every) next_ = t + random(0.1f, 0.4f) * every;
        if (t < next_ || screens.empty()) return;
        next_ = t + random(0.4f, 1.6f) * every;
        auto& s = screens[(size_t)random(0, screens.size() - 0.001f)];
        if (s.away) return;
        float w = float(s.rc.right - s.rc.left), h = float(s.rc.bottom - s.rc.top), x = s.rc.left + random(0.12f, 0.88f) * w;
        for (int n = random(0, 1) < 0.25f ? 3 : 1; n > 0; --n) launch(x + random(-0.08f, 0.08f) * w * (n > 1), s.rc.top + random(0.12f, 0.5f) * h, s);
    }
    void rest() { next_ = 0; }

    void step(float ms, float amount, float size) {
        for (auto& r : rockets_) {
            r.vy += kGravity * r.unit * ms;
            r.x += r.vx * ms;
            r.y += r.vy * ms;
            r.left -= ms;
            for (int n = (int)(ms * 0.12f + random(0, 1)); n > 0; --n) {
                float back = random(0, ms);
                sparks_.add({r.x - r.vx * back, r.y - r.vy * back, random(-0.03f, 0.03f) * r.unit, random(0, 0.08f) * r.unit, random(150, 420), random(1.6f, 2.6f) * r.unit, r.unit, {1, 0.72f, 0.36f}});
            }
            if (r.left <= 0) burst(r, amount, size);
        }
        std::erase_if(rockets_, [](const Rocket& r) { return r.left <= 0; });
        for (auto& f : flashes_) f.age += ms;
        std::erase_if(flashes_, [](const Flash& f) { return f.age >= 260; });
        sparks_.step(ms);
    }

    void draw(std::vector<Element>& list) const {
        for (auto& f : flashes_) {
            float left = 1 - f.age / 260;
            list.push_back({{f.x, f.y, f.size * (1.3f - 0.3f * left), GLOW}, {f.rgb[0], f.rgb[1], f.rgb[2], 0.8f * left * left}, {0, 0, 0, 1}});
        }
        for (auto& r : rockets_) list.push_back({{r.x, r.y, 6 * r.unit, GLOW}, {1, 0.8f, 0.5f, 1}});
        sparks_.draw(list);
    }

private:
    static constexpr float kGravity = 0.0009f;
    struct Rocket { float x, y, vx, vy, left, unit; };
    struct Flash { float x, y, size, rgb[3], age = 0; };

    void burst(const Rocket& r, float amount, float size) {
        static const float colours[][3] = {{1, 0.25f, 0.22f}, {1, 0.62f, 0.12f}, {1, 0.88f, 0.30f}, {0.35f, 1, 0.42f}, {0.25f, 0.75f, 1}, {0.50f, 0.42f, 1}, {1, 0.38f, 0.82f}, {0.92f, 0.95f, 1}};
        enum { BALL, RING, WILLOW, TWO, CRACKLE };
        const int type = (int)random(0, 4.999f);
        const float *one = colours[(int)random(0, 7.999f)], *two = colours[(int)random(0, 7.999f)], gold[] = {1, 0.74f, 0.30f};
        if (type == WILLOW) one = gold;
        const float fast = random(0.34f, 0.5f) * size * r.unit, tilt = random(0.3f, 1), turn = random(0, 6.28f);
        const int many = (int)(random(100, 150) * amount);
        for (int i = 0; i < many; ++i) {
            Bit b = {};
            b.x = r.x, b.y = r.y, b.unit = r.unit;
            // Evenly over a ball, seen from the side.
            float a = random(0, 6.2832f), z = random(-1, 1), far_ = std::sqrt(1 - z * z), v = fast * random(0.9f, 1.05f);
            const float* c = one;
            if (type == RING && i % 3) {
                float px = std::cos(a), py = std::sin(a) * tilt;
                b.vx = (px * std::cos(turn) - py * std::sin(turn)) * v * 1.1f;
                b.vy = (px * std::sin(turn) + py * std::cos(turn)) * v * 1.1f;
            } else {
                if (type == RING || (type == TWO && i % 2)) v *= 0.5f, c = two;
                b.vx = std::cos(a) * far_ * v;
                b.vy = std::sin(a) * far_ * v;
            }
            std::copy(c, c + 3, b.rgb);
            b.vy += 0.3f * r.vy;
            b.kind = LINE;
            b.size = random(3.4f, 5.2f) * std::sqrt(size) * r.unit;
            b.life = random(1000, 1900);
            b.gravity = 0.00026f;
            b.drag = 420;
            b.streak = 55;
            if (type == WILLOW) b.life *= 1.7f, b.gravity = 0.00034f, b.streak = 130, b.drag = 620;
            if (type == CRACKLE) b.flicker = 0.9f;
            b.age = 0;
            sparks_.add(b);
        }
        Flash f = {r.x, r.y, 190 * size * r.unit, {one[0], one[1], one[2]}};
        flashes_.push_back(f);
    }

    std::vector<Rocket> rockets_;
    std::vector<Flash> flashes_;
    Bits sparks_;
    double next_ = 0;
};

// ---------------------------------------------------------------- drawing with the mouse

class Brush {
public:
    bool any() const { return !points_.empty() || !flames_.empty() || sparks_.any(); }
    int flames() const { return (int)flames_.size() + sparks_.count(); }
    void clear() { points_.clear(); }
    // What is on the screen belongs to one way of drawing.
    void use(Mode m) {
        if (m == mode_) return;
        mode_ = m;
        points_.clear();
        flames_.clear();
        sparks_.clear();
    }

    void begin(float x, float y, float unit, double t) {
        last_[0] = x, last_[1] = y;
        add(x, y, x, y, unit, t);
    }
    void line(float x, float y, float unit, double t) {
        float dx = x - last_[0], dy = y - last_[1], far_ = std::hypot(dx, dy), gap = (mode_ == MODE_ICE ? 11 : mode_ == MODE_NEON ? 7 : 5) * unit;
        if (far_ < gap) return;
        for (int i = 1; i * gap <= far_; ++i) add(last_[0] + dx * i * gap / far_, last_[1] + dy * i * gap / far_, last_[0] + dx * (i - 1) * gap / far_, last_[1] + dy * (i - 1) * gap / far_, unit, t);
        float used = std::floor(far_ / gap) * gap / far_;
        last_[0] += dx * used;
        last_[1] += dy * used;
    }

    void step(double t, float ms, double lasts, float size) {
        std::erase_if(points_, [&](const Point& p) { return t - p.since > lasts; });
        // With a lot on the screen each part gets fewer, so that there is never more than can be drawn.
        const float rate = std::min(mode_ == MODE_SPARKS ? 0.011f : 0.03f, (mode_ == MODE_SPARKS ? 12000 : kMost) / 750.f / std::max<size_t>(1, points_.size()));
        for (auto& e : points_) {
            if (mode_ != MODE_FIRE && mode_ != MODE_SPARKS) break;
            float left = (float)(1 - (t - e.since) / lasts), high = std::min(1.f, 2.5f * left);
            for (int n = (int)(rate * ms + random(0, 1)); n > 0; --n) {
                if (mode_ == MODE_SPARKS) {
                    float a = random(0, 6.2832f), v = random(0.04f, 0.32f) * std::sqrt(size) * (0.4f + 0.6f * high) * e.unit;
                    sparks_.add({e.x, e.y, std::cos(a) * v, std::sin(a) * v - 0.12f * e.unit, random(250, 900) * (0.5f + 0.5f * high), random(2.2f, 3.8f) * std::sqrt(size) * e.unit, e.unit, {1, random(0.55f, 0.85f), 0.25f}});
                    continue;
                }
                if (flames_.size() >= kMost) break;
                Flame f;
                f.x = e.x + random(-4, 4) * size * e.unit;
                f.y = e.y + random(-3, 3) * size * e.unit;
                f.vx = random(-0.02f, 0.02f) * e.unit;
                f.vy = -random(0.06f, 0.22f) * e.unit * std::sqrt(size) * (0.4f + 0.6f * high);
                f.life = random(350, 1150) * (0.5f + 0.5f * high);
                f.size = random(11, 21) * size * e.unit * (0.5f + 0.5f * high);
                f.unit = e.unit;
                flames_.push_back(f);
            }
        }
        for (auto& f : flames_) {
            f.age += ms;
            // Neighbours are blown about together, which makes tongues of them.
            float wave = std::sin(f.y * 0.021f / f.unit + (float)std::fmod(t, 1e6) * 0.006f) + std::sin(f.x * 0.047f / f.unit - (float)std::fmod(t, 1e6) * 0.0043f);
            f.vx += wave * 0.00009f * f.unit * ms;
            f.vy -= 0.00012f * f.unit * ms;
            f.x += f.vx * ms;
            f.y += f.vy * ms;
        }
        std::erase_if(flames_, [](const Flame& f) { return f.age >= f.life; });
        sparks_.step(ms);
    }

    void draw(std::vector<Element>& list, double t, double lasts, float size) const {
        for (auto& p : points_) {
            const float age = float(t - p.since), left = float(lasts) - age;
            if (mode_ == MODE_SPARKS) {
                list.push_back({{p.x, p.y, 7 * std::sqrt(size) * p.unit, GLOW}, {1, 0.6f, 0.25f, 0.35f * std::min(1.f, left / 600) * random(0.5f, 1)}});
            } else if (mode_ == MODE_ICE) {
                // It grows from the middle, and thins out as it melts.
                float grown = 1 - std::pow(1 - std::min(1.f, age / 450), 3.f), there = std::min(1.f, left / 1400);
                list.push_back({{p.x + p.dice[0] * 9 * size * p.unit, p.y + p.dice[1] * 9 * size * p.unit, (13 + 15 * p.dice[2] * p.dice[2]) * size * p.unit, CRYSTAL}, {0.70f, 0.87f, 1, 0.95f * there}, {p.dice[3] * 6.28f, grown * (0.6f + 0.4f * there)}});
                float glint = std::sin(age * 0.0017f + p.dice[3] * 40);
                if (p.dice[2] > 0.8f && glint > 0.9f) list.push_back({{p.x, p.y, 15 * size * p.unit, STAR}, {0.9f, 0.97f, 1, (glint - 0.9f) * 10 * there}, {0.4f}});
            } else if (mode_ == MODE_NEON) {
                // Comes on and goes off with a flicker, as such a tube does.
                float lit = 0.94f + 0.06f * std::sin((float)std::fmod(t, 1e6) * 0.05f);
                if (age < 220 && std::fmod(age, 80) < 34) lit = 0.25f;
                if (left < 500) lit *= std::fmod(left, 130) < 60 ? 0.2f : 0.8f;
                list.push_back({{p.x, p.y, 17 * size * p.unit, LINE}, {1, 0.25f, 0.71f, lit}, {p.from[0], p.from[1], 0.85f, 1}});
            }
        }
        for (auto& f : flames_) {
            float a = f.age / f.life;
            list.push_back({{f.x, f.y, f.size * (1 - 0.65f * a), FIRE}, {1.05f * (1 - a), 0.34f * std::min(1.f, a * 8) * (1 - a * a), 0, 0}});
        }
        sparks_.draw(list);
    }

private:
    static constexpr size_t kMost = 16000;
    struct Point { float x, y, from[2], unit; double since; float dice[4]; };
    struct Flame { float x, y, vx, vy, size, life, unit, age = 0; };
    void add(float x, float y, float fromX, float fromY, float unit, double t) {
        if (points_.size() < 6000) points_.push_back({x, y, {fromX, fromY}, unit, t, {random(-1, 1), random(-1, 1), random(0, 1), random(0, 1)}});
    }
    Mode mode_ = MODE_FIRE;
    std::vector<Point> points_;
    std::vector<Flame> flames_;
    Bits sparks_;
    float last_[2] = {};
};

// ---------------------------------------------------------------- behind the pointer

class Trail {
public:
    bool any() const { return bits_.any(); }

    // Whether the pointer has moved since the last time.
    static bool pointer(POINT& at) {
        static POINT last = {LONG_MIN, 0};
        if (!GetCursorPos(&at)) return false;
        bool moved = last.x != LONG_MIN && (at.x != last.x || at.y != last.y);
        last = at;
        return moved;
    }

    void step(const std::vector<Canvas::Surface>& screens, Mode mode, POINT at, bool on, float ms, float lasts, float amount, float size) {
        bits_.step(ms);
        const POINT from = known_ ? last_ : at;
        last_ = at;
        known_ = on;
        if (!on) return;
        float unit = 1;
        for (auto& s : screens) if (inside(s.rc, (float)at.x, (float)at.y)) unit = s.unit;
        float dx = float(at.x - from.x), dy = float(at.y - from.y), far_ = std::hypot(dx, dy);
        if (far_ < 1 || far_ > 3000 * unit) return;
        due_ = std::min(due_ + far_ / unit * 0.085f * amount, 120.f);
        for (; due_ >= 1; --due_) {
            float p = random(0, 1);
            Bit b = {};
            b.x = from.x + dx * p + random(-5, 5) * unit;
            b.y = from.y + dy * p + random(-5, 5) * unit;
            b.unit = unit;
            b.life = lasts * random(0.4f, 1.2f);
            if (mode == MODE_SPARKS) {
                b.vx = dx / ms * random(0, 0.25f) + random(-0.09f, 0.09f) * unit;
                b.vy = dy / ms * random(0, 0.25f) + random(-0.14f, 0.05f) * unit;
                b.size = random(1.6f, 2.8f) * size * unit;
                b.gravity = 0.0007f, b.drag = 900, b.streak = 30;
                b.rgb[0] = 1, b.rgb[1] = random(0.5f, 0.8f), b.rgb[2] = 0.22f;
            } else {
                b.kind = STAR;
                b.vx = random(-0.02f, 0.02f) * unit;
                b.vy = random(-0.01f, 0.03f) * unit;
                b.size = (random(0, 1) < 0.2f ? random(14, 22) : random(7, 13)) * size * unit;
                b.gravity = 0.00006f, b.drag = 1500;
                b.angle = random(-0.3f, 0.3f), b.spin = random(-0.0008f, 0.0008f), b.flicker = 0.25f;
                b.rgb[0] = 1, b.rgb[1] = random(0.70f, 0.88f), b.rgb[2] = random(0.25f, 0.60f);
            }
            bits_.add(b);
        }
    }
    void draw(std::vector<Element>& list) const { bits_.draw(list); }

private:
    Bits bits_;
    POINT last_ = {};
    bool known_ = false;
    float due_ = 0;
};

// ---------------------------------------------------------------- the thread

std::thread g_thread;
std::atomic<bool> g_stop{false};
Brush g_brush;          // only for that thread, as is what follows
Fireworks g_clicked;    // sent up by clicking
Canvas g_canvas;
bool g_armed = false;   // the keys for drawing are held, so the mouse comes here
bool g_drawing = false;
bool g_displayOn = true;

void launchAt(float x, float y) {
    for (auto& s : g_canvas.surfaces) if (inside(s.rc, x, y)) g_clicked.launch(x, y, s);
}

LRESULT CALLBACK overlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    static float sent[2];
    auto at = [&](float& x, float& y) {
        POINT p = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ClientToScreen(h, &p);
        x = (float)p.x, y = (float)p.y;
        return GetDpiForWindow(h) / 96.f;
    };
    float x, y;
    const bool rockets = chosen(DRAWING).mode == MODE_FIREWORKS;
    switch (m) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            if (!g_armed) return 0;
            g_drawing = true;
            SetCapture(h);
            float unit = at(x, y);
            if (rockets) launchAt(sent[0] = x, sent[1] = y);
            else g_brush.begin(x, y, unit, now());
            // Without another key in between, letting go of the Windows key would open the Start menu.
            INPUT in[2] = {};
            for (auto& i : in) i.type = INPUT_KEYBOARD, i.ki.wVk = 0xE8;  // means nothing to anyone
            in[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, in, sizeof in[0]);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_drawing) {
                float unit = at(x, y);
                if (!rockets) g_brush.line(x, y, unit, now());
                else if (std::hypot(x - sent[0], y - sent[1]) > 170 * unit) launchAt(sent[0] = x, sent[1] = y);
            }
            return 0;
        case WM_LBUTTONUP:
            ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            g_drawing = false;
            return 0;
        case WM_RBUTTONDOWN:
            g_brush.clear();
            return 0;
        case WM_POWERBROADCAST:
            if (w == PBT_POWERSETTINGCHANGE) {
                auto* s = (POWERBROADCAST_SETTING*)l;
                if (s->PowerSetting == GUID_CONSOLE_DISPLAY_STATE) g_displayOn = *(DWORD*)s->Data != 0;
            }
            return TRUE;
    }
    return DefWindowProcW(h, m, w, l);
}

// Nothing falls or flies with the battery saver on, nor where nobody sees it: with the PC locked or the display off.
bool resting() {
    SYSTEM_POWER_STATUS p;
    if (!g_displayOn || (GetSystemPowerStatus(&p) && p.SystemStatusFlag == 1)) return true;
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return true;
    CloseDesktop(d);
    return false;
}

// A layer in the colour that is chosen for that category.
Layer layerOf(int category, const Tuning& s) {
    Layer l;
    int k = 0;
    for (auto& p : chosen(category).params) {
        if (p.unit == AS_HUE) l.degrees = s.k[k];
        if (p.unit != AS_SECONDS) ++k;
    }
    l.tint[0] = s.tint[0], l.tint[1] = s.tint[1];
    return l;
}

void run() {
    WNDCLASSW wc = {};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = overlayProc;
    wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);  // it is only seen while drawing
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    HWND power = CreateWindowExW(0, kClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    HPOWERNOTIFY display = RegisterPowerSettingNotification(power, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    Canvas& canvas = g_canvas;
    Sky sky;
    Fireflies flies;
    Fireworks show;
    Trail trail;
    double last = 0, checked = 0, failed = -1e9, idle = 0, due = 0, busiest = 0, spent = 0, told = 0;
    int frames = 0;
    bool rest = false;
    const double kFrame = 1000 / 60.0;
    while (!g_stop) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        double t = now();
        const bool falling = enabled(WEATHER) && !rest, drawing = enabled(DRAWING), trailing = enabled(POINTER) && !rest;
        bool keys = drawing && (GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000 && GetAsyncKeyState(VK_SHIFT) & 0x8000 && !leaveAlone(GetForegroundWindow());
        if (t - checked > 500) {
            checked = t;
            rest = resting();
            if (canvas.ready() && !canvas.same()) {
                logf("weather: the monitors changed");
                canvas.close();
                g_armed = g_drawing = false;
            }
            // Not over a game or a video.
            HWND front = GetForegroundWindow();
            RECT r;
            bool full = leaveAlone(front) && GetWindowRect(front, &r);
            for (auto& s : canvas.surfaces) s.away = full && inside(s.rc, (r.left + r.right) / 2.f, (r.top + r.bottom) / 2.f);
        }
        POINT pointer = {};
        bool moved = trailing && Trail::pointer(pointer);
        bool nowhere = canvas.ready() && std::all_of(canvas.surfaces.begin(), canvas.surfaces.end(), [](auto& s) { return s.away; });
        bool live = falling || sky.any() || flies.any() || show.any() || g_brush.any() || g_clicked.any() || trail.any() || moved || keys || g_armed;
        if (live && !canvas.ready() && t - failed > 5000) {
            bool ok = canvas.open();
            if (!ok) failed = t;
            logf(ok ? "weather: opened in %.0f ms" : "weather: no graphics, after %.0f ms", now() - t);
        }
        if (!live && canvas.ready()) {
            for (auto& s : canvas.surfaces) Canvas::show(s, false);
            if (!idle) idle = t;
            if (t - idle > 3000 && !trailing) canvas.close();
        }
        if (live) idle = 0;
        if (!live || !canvas.ready() || nowhere) {
            if (canvas.ready() && nowhere)
                for (auto& s : canvas.surfaces) Canvas::show(s, false);
            last = due = 0;
            MsgWaitForMultipleObjectsEx(0, nullptr, trailing && !nowhere ? 15 : drawing ? 25 : 200, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        if (keys != g_armed && (keys || !g_drawing)) {
            g_armed = keys;
            canvas.clickable(keys);
        }

        float ms = last ? (float)std::min(t - last, 60.0) : (float)kFrame;
        last = t;
        // The settings come in the order in which effects.h lists them, without the length.
        const Tuning s = tuning(WEATHER, g_chosen[WEATHER]), d = tuning(DRAWING, g_chosen[DRAWING]), p = tuning(POINTER, g_chosen[POINTER]);
        const auto& k = s.k;
        Sky::Look look;
        if (falling) look.mode = s.mode;
        look.amount = k[0];
        if (s.mode == MODE_SNOW) look.size = k[1], look.speed = k[2], look.wind = k[3], look.pile = k[4];
        if (s.mode == MODE_RAINFALL) look.speed = k[1], look.wind = k[2], look.splash = k[3];
        if (s.mode == MODE_LEAVES) look.size = k[1], look.speed = k[2], look.wind = k[3], look.lie = (float)s.ms;
        sky.step(canvas.surfaces, look, t, ms);
        flies.step(canvas.surfaces, k[0], k[2], falling && s.mode == MODE_FIREFLIES, ms);
        if (falling && s.mode == MODE_FIREWORKS) show.now_and_then(canvas.surfaces, t, s.ms);
        else show.rest();
        show.step(ms, s.mode == MODE_FIREWORKS ? k[0] : 1, s.mode == MODE_FIREWORKS ? k[1] : 1);
        g_clicked.step(ms, d.mode == MODE_FIREWORKS ? d.k[1] : 1, d.mode == MODE_FIREWORKS ? d.k[0] : 1);
        g_brush.use(d.mode);
        g_brush.step(t, ms, d.ms, d.k[0]);
        trail.step(canvas.surfaces, p.mode, pointer, trailing, ms, (float)p.ms, p.k[0], p.k[1]);

        Layer weather = layerOf(WEATHER, s), drawn = layerOf(DRAWING, d), rockets, behind = layerOf(POINTER, p);
        drawn.brightest = d.mode == MODE_NEON;
        sky.draw(weather.list);
        flies.draw(weather.list, canvas.surfaces, s.mode == MODE_FIREFLIES ? k[1] : 1);
        show.draw(rockets.list);
        g_clicked.draw(rockets.list);
        g_brush.draw(drawn.list, t, d.ms, d.k[0]);
        trail.draw(behind.list);
        if (!canvas.draw({&weather, &rockets, &drawn, &behind})) {
            logf("weather: the graphics device was lost");
            canvas.close();
            g_armed = g_drawing = false;
            failed = t;
            continue;
        }
        double took = now() - t;
        busiest = std::max(busiest, took);
        spent += took;
        ++frames;
        if (t - told > 10000) {
            if (told) logf("weather: %d frames, %.2f ms each, slowest %.1f ms; %d falling, %d burning, %zu drawn", frames, spent / frames, busiest, sky.flakes(), g_brush.flames() + show.sparks() + g_clicked.sparks(),
                           weather.list.size() + rockets.list.size() + drawn.list.size() + behind.list.size());
            told = t;
            frames = 0;
            busiest = spent = 0;
        }

        due = std::max(due + kFrame, now() - kFrame);
        double wait = due - now();
        if (wait <= 0) continue;
        LARGE_INTEGER at;
        at.QuadPart = -(LONGLONG)(10000 * wait);
        SetWaitableTimer(timer, &at, 0, nullptr, nullptr, FALSE);
        // The mouse is followed at once, but that does not make for more frames.
        while (!g_stop && MsgWaitForMultipleObjectsEx(1, &timer, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1)
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    }
    canvas.close();
    if (display) UnregisterPowerSettingNotification(display);
    DestroyWindow(power);
    CloseHandle(timer);
}

}  // namespace

void startWeather() {
    g_stop = false;
    g_thread = std::thread(run);
}

void stopWeather() {
    if (!g_thread.joinable()) return;
    g_stop = true;
    g_thread.join();
}
