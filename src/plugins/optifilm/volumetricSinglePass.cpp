#include <windows.h>
#include <d3d9.h>
#include <d3dcommon.h> // ID3DBlob (D3DCompile, loaded at runtime)
#include <cmath>
#include <cstring>
#include <map>
#include <vector>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "sfmDevice.h"
#include "liveOptions.h"
#include "volumetricSinglePass.h"

// ------------------ Handle volumetric lights in one pass (volumetricSinglePass) ------------------
// SFM draws every volumetric light as 64 camera facing slices, each one shaded with the lightshafts shader and
// blended into the RGBA32F scene, profiled: ~60ms a sample at 4k, 90% of an export, mostly the float32 blending
// we catch that draw and run one full screen pass per light instead, for every pixel it works out which of SFM's
// planes are inside the light's 6 clip planes and in front of the scene depth, runs SFM's per plane math
// (lightshafts_ps30, all 4 variants) for those and adds the sum once. same planes, textures and constants SFM bound
// the depth has to be readable for that, so while it's on SFM's D24S8 depth buffers get swapped for INTZ textures
// (a depth buffer to the GPU, but a shader can read it). anything that doesnt look right = SFM draws it itself

// ---- shader ----
// SFM's constants keep their registers (c0..c40, s0..s3), ours go above them:
//   c41-44 world to light texture, c45-48 view proj, c49-52 inverse view proj (rows), c53-58 clip planes in world space
//   c59 plane normal + first plane offset, c60 plane step + count, c61 viewport x, y, 2/w, 2/h
//   c62 randrot uv change per pixel (x, y) + 1/depth texture size, s4 scene depth (INTZ)
static const char* kPS = R"HLSL(
float4 c0 : register(c0);  float4 c1 : register(c1);  float4 c2 : register(c2);
float4 c13 : register(c13); float4 c14 : register(c14); float4 c28 : register(c28); float4 c30 : register(c30);
float4 c31 : register(c31); float4 c33 : register(c33); float4 c35 : register(c35); float4 c36 : register(c36);
float4 c37 : register(c37); float4 c38 : register(c38); float4 c39 : register(c39); float4 c40 : register(c40);
float4 w2t[4] : register(c41); float4 ivp[4] : register(c49);
float4 clipW[6] : register(c53); float4 plane : register(c59); float4 steps : register(c60);
float4 view : register(c61); float4 px : register(c62);
sampler2D cookieS : register(s0); sampler2D shadowS : register(s1); sampler2D randS : register(s2);
sampler2D noiseS : register(s3); sampler2D depthS : register(s4);

float4 Xf4(float4 r0, float4 r1, float4 r2, float4 r3, float4 p) { return float4(dot(r0, p), dot(r1, p), dot(r2, p), dot(r3, p)); }

// world point on the pixel's ray at depth 0 + the direction to depth 1
void Ray(float2 ndc, out float3 o, out float3 d)
{
    float4 a = Xf4(ivp[0], ivp[1], ivp[2], ivp[3], float4(ndc, 0, 1));
    float4 b = Xf4(ivp[0], ivp[1], ivp[2], ivp[3], float4(ndc, 1, 1));
    o = a.xyz / a.w;
    d = b.xyz / b.w - o;
}

// light texture uv of plane dk on a ray, for the texture gradients (what the GPU would get between neighbour pixels)
float2 LightUV(float3 o, float3 d, float dk)
{
    float3 w = o + d * ((dk - dot(plane.xyz, o)) / dot(plane.xyz, d));
    float4 t = Xf4(w2t[0], w2t[1], w2t[2], w2t[3], float4(w, 1));
    return t.xy / t.w;
}

float4 main(float2 vpos : VPOS) : COLOR
{
    // d3d9: pixel i's center is at window coordinate i
    float2 ndc = float2((vpos.x - view.x) * view.z - 1, 1 - (vpos.y - view.y) * view.w);
    float3 o, d, ox, dx, oy, dy;
    Ray(ndc, o, d);
    Ray(ndc + float2(view.z, 0), ox, dx);
    Ray(ndc - float2(0, view.w), oy, dy);

    // ray range inside the 6 clip planes, between the near and far plane and in front of the scene (= the depth test)
    float t0 = 0, t1 = 1;
    for (int i = 0; i < 6; i++)
    {
        float a = dot(clipW[i].xyz, o) + clipW[i].w, b = dot(clipW[i].xyz, d);
        if (b > 0) t0 = max(t0, -a / b);
        else if (b < 0) t1 = min(t1, -a / b);
        else if (a < 0) t1 = -1;
    }
    float z = tex2Dlod(depthS, float4((vpos + 0.5) * px.zw, 0, 0)).r;
    float4 s = Xf4(ivp[0], ivp[1], ivp[2], ivp[3], float4(ndc, z, 1));
    t1 = min(t1, dot(s.xyz / s.w - o, d) / dot(d, d));
    if (t0 > t1) discard;

    // plane k = where dot(n, x) = first + k * step, as a range of k along the ray
    float nd = dot(plane.xyz, d), no = dot(plane.xyz, o);
    float ka = (no + nd * t0 - plane.w) / steps.x, kb = (no + nd * t1 - plane.w) / steps.x;
    float k0 = max(0, ceil(min(ka, kb))), k1 = min(steps.y - 1, floor(max(ka, kb)));
    if (k0 > k1) discard;

#ifdef SHADOWS
    // the random rotation only depends on the pixel
    float2 ruv = (ndc * 0.5 + 0.5) * c31.xy + c2.zw;
    float2 rot = (tex2Dgrad(randS, ruv, float2(px.x, 0), float2(0, px.y)).xy * 2 - 1) * (c2.x + c2.x);
    float2 rotY = float2(-rot.y, rot.x);
#endif
    float3 sum = 0;
    [loop] for (float k = k0; k <= k1; k++)
    {
        float dk = plane.w + k * steps.x;
        float3 W = o + d * ((dk - no) / nd);
        float4 T = Xf4(w2t[0], w2t[1], w2t[2], w2t[3], float4(W, 1));
        float it = 1 / T.w;
        float3 P = T.xyz * it;
        float2 gx = LightUV(ox, dx, dk) - P.xy, gy = LightUV(oy, dy, dk) - P.xy;

        // uberlight shape
        float uber = 1;
#ifdef UBER
        float4 w1 = float4(W, 1);
        float lx = dot(w1, c39), ly = dot(w1, c40), lz = dot(w1, c38);
        float2 zw = float2(lx, ly) * (1 / lz) - c36.xy;
        float4 q = abs(zw.xxyy) * c37.zwxy;
        float s1 = pow(pow(q.x, c36.z) + pow(q.z, c36.z), c36.w);
        float s2 = pow(pow(q.y, c36.z) + pow(q.w, c36.z), c36.w);
        float u0 = s1 * c37.x * c37.z;
        float den = s2 * c37.y * c37.w - u0;
        float3 e = saturate(float3((1 - u0) * (1 / den), (lz - c33.y) * c35.y, (lz - c33.z) * c35.z));
        float3 ee = e * e;
        float3 tt = 3 - 2 * e;
        uber = (1 - ee.x * tt.x) * (ee.y * tt.y) * (1 - ee.z * tt.z);
#endif
        float3 D = c14.xyz - W;
        float dist2 = dot(D, D);
        float rs = rsqrt(dist2);
        float atten = saturate(dot(c13.xyz, float3(1, rs, 1 / dist2)));
        float dist = 1 / rs;
        float front = -T.w >= 0 ? 0 : 1;
        float3 col = tex2Dgrad(cookieS, P.xy, gx, gy).xyz * front * c28.xyz;
#ifdef SHADOWS
        float sz = T.z * it - 0.99998999 >= 0 ? 0.99998999 : P.z;
        float2 suv = float2(dot(rot, float2(0.8806, 0.343)), dot(rotY, float2(0.8806, 0.343))) + P.xy;
        float sh = tex2Dlod(shadowS, float4(suv, sz, 0)).x;
        float ss = saturate(sh);
        float shAtt = c2.y * (1 - ss) + ss;
        col *= saturate(atten * (sh - shAtt) + shAtt);
#endif
        col *= atten * saturate(1 + c28.w);
        col *= saturate((dist - c13.w) * (1 / (-0.4 * c13.w)));
        col *= uber;
        col *= c0.y;
        float n1 = tex2Dgrad(noiseS, P.xy + c1.xy, gx, gy).x;
        float n2 = tex2Dgrad(noiseS, P.xy + c1.zw, gx, gy).y;
        col *= c0.x * (n1 * n2 - 1) + 1;
        sum += col * c30.x * 0.005;
    }
    return float4(sum, 1);
}
)HLSL";

static const char* kVS = "float4 main(float4 p : POSITION) : POSITION { return p; }";

struct Macro
{
    const char* name;
    const char* value;
};

using fnD3DCompile = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*,
                                      UINT, UINT, ID3DBlob**, ID3DBlob**);

static bool Compile(const char* src, const char* target, const Macro* defines, std::vector<DWORD>& out)
{
    static fnD3DCompile compile = [] {
        HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
        return m ? reinterpret_cast<fnD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    }();
    if (!compile)
        return false;
    ID3DBlob *code = nullptr, *errors = nullptr;
    const HRESULT hr = compile(src, strlen(src), nullptr, defines, nullptr, "main", target, 0, 0, &code, &errors);
    if (errors)
    {
        LOG("volumetrics in one pass: shader compile error: %s\n", static_cast<const char*>(errors->GetBufferPointer()));
        errors->Release();
    }
    if (FAILED(hr) || !code)
        return false;
    out.assign(static_cast<const DWORD*>(code->GetBufferPointer()),
               static_cast<const DWORD*>(code->GetBufferPointer()) + code->GetBufferSize() / 4);
    code->Release();
    return true;
}

// variant bits: 1 = shadows, 2 = uberlight, same as SFM's 4 lightshafts pixel shaders
struct VolShaders
{
    IDirect3DDevice9* device = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps[4] = {};
    IDirect3DVertexDeclaration9* decl = nullptr;
    bool ok = false;
};
static VolShaders g_shaders;

// compiling the 4 variants takes ~1s (timed), on the main thread that was a freeze the first time a volumetric
// light got drawn. so it runs on its own thread as soon as the option is on (boot), needs no device
// the shader objects get made on the main thread at the first draw after that, long before a light shows up
static std::vector<DWORD> g_vsCode, g_psCode[4];
static HANDLE g_compileThread = nullptr;
static volatile LONG g_compiled = 0; // 1 = done, 2 = failed

static DWORD WINAPI CompileThread(void*)
{
    static const Macro defs[4][3] = {{{nullptr, nullptr}},
                                     {{"SHADOWS", "1"}, {nullptr, nullptr}},
                                     {{"UBER", "1"}, {nullptr, nullptr}},
                                     {{"SHADOWS", "1"}, {"UBER", "1"}, {nullptr, nullptr}}};
    bool ok = Compile(kVS, "vs_3_0", nullptr, g_vsCode);
    for (int v = 0; v < 4 && ok; ++v)
        ok = Compile(kPS, "ps_3_0", defs[v], g_psCode[v]);
    InterlockedExchange(&g_compiled, ok ? 1 : 2);
    return 0;
}

static void StartCompile()
{
    if (!g_compileThread)
        g_compileThread = CreateThread(nullptr, 0, CompileThread, nullptr, 0, nullptr);
}

static bool InitShaders(IDirect3DDevice9* dev)
{
    if (g_shaders.device == dev)
        return g_shaders.ok;
    g_shaders.device = dev;
    // not done yet (light on screen right at boot / option just got turned on) = wait for it here
    StartCompile();
    if (g_compileThread)
        WaitForSingleObject(g_compileThread, INFINITE);
    static const D3DVERTEXELEMENT9 elems[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                                              D3DDECL_END()};
    g_shaders.ok = g_compiled == 1 && SUCCEEDED(dev->CreateVertexShader(g_vsCode.data(), &g_shaders.vs)) &&
                   SUCCEEDED(dev->CreateVertexDeclaration(elems, &g_shaders.decl));
    for (int v = 0; v < 4 && g_shaders.ok; ++v)
        g_shaders.ok = SUCCEEDED(dev->CreatePixelShader(g_psCode[v].data(), &g_shaders.ps[v]));
    LOG("volumetrics in one pass: shaders %s\n", g_shaders.ok ? "ready" : "failed, SFM draws them itself");
    return g_shaders.ok;
}

// ---- which pixel shaders are SFM's lightshafts, by the names in their bytecode ----
static std::map<IDirect3DPixelShader9*, int> g_kind; // -1 = not lightshafts, else variant bits

static bool Has(const std::vector<unsigned char>& code, const char* s)
{
    const size_t n = strlen(s);
    for (size_t i = 0; i + n <= code.size(); ++i)
        if (memcmp(code.data() + i, s, n) == 0)
            return true;
    return false;
}

static int Kind(IDirect3DPixelShader9* ps)
{
    auto it = g_kind.find(ps);
    if (it != g_kind.end())
        return it->second;
    int kind = -1;
    UINT size = 0;
    if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size)
    {
        std::vector<unsigned char> code(size);
        if (SUCCEEDED(ps->GetFunction(code.data(), &size)) && Has(code, "cFlashlightColor") && Has(code, "g_NoiseScroll") &&
            Has(code, "cLightScale") && Has(code, "NoiseSampler"))
            kind = (Has(code, "ShadowDepthSampler") ? 1 : 0) | (Has(code, "g_vShearRound") ? 2 : 0);
    }
    g_kind[ps] = kind;
    return kind;
}

// ---- readable depth: SFM's D24S8 depth surfaces swapped for INTZ textures while it's on ----
static const D3DFORMAT kINTZ = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));

struct Swap
{
    IDirect3DSurface9* orig; // SFM's, we hold a ref so the pointer stays it
    IDirect3DTexture9* tex;
    IDirect3DSurface9* surf;
};
static std::vector<Swap> g_swaps;

static SafetyHookInline g_drawHook, g_setDSHook, g_resetHook;
static bool g_intzOk = false, g_intzChecked = false;

static bool IsTextureSurface(IDirect3DSurface9* s)
{
    void* tex = nullptr;
    if (SUCCEEDED(s->GetContainer(__uuidof(IDirect3DTexture9), &tex)) && tex)
    {
        static_cast<IUnknown*>(tex)->Release();
        return true;
    }
    return false;
}

static bool IntzSupported(IDirect3DDevice9* dev)
{
    if (g_intzChecked)
        return g_intzOk;
    g_intzChecked = true;
    IDirect3D9* d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS cp = {};
    D3DDISPLAYMODE mode = {};
    if (SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d)
    {
        if (SUCCEEDED(dev->GetCreationParameters(&cp)) && SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode)))
            g_intzOk = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format, D3DUSAGE_DEPTHSTENCIL,
                                                         D3DRTYPE_TEXTURE, kINTZ));
        d3d->Release();
    }
    LOG("volumetrics in one pass: readable depth (INTZ) %s\n", g_intzOk ? "supported" : "not supported, SFM draws them itself");
    return g_intzOk;
}

// ours for SFM's depth surface s, made the first time, nullptr = leave s alone
static IDirect3DSurface9* Substitute(IDirect3DDevice9* dev, IDirect3DSurface9* s)
{
    for (const Swap& w : g_swaps)
        if (w.surf == s)
            return s; // already ours (SFM got it back from GetDepthStencilSurface)
    D3DSURFACE_DESC d = {};
    if (FAILED(s->GetDesc(&d)) || (d.Format != D3DFMT_D24S8 && d.Format != D3DFMT_D24X8) ||
        d.MultiSampleType != D3DMULTISAMPLE_NONE || IsTextureSurface(s) || !IntzSupported(dev))
        return nullptr;
    for (const Swap& w : g_swaps)
    {
        if (w.orig != s)
            continue;
        D3DSURFACE_DESC o = {};
        w.surf->GetDesc(&o);
        if (o.Width == d.Width && o.Height == d.Height)
            return w.surf;
    }
    Swap w = {s, nullptr, nullptr};
    if (FAILED(dev->CreateTexture(d.Width, d.Height, 1, D3DUSAGE_DEPTHSTENCIL, kINTZ, D3DPOOL_DEFAULT, &w.tex, nullptr)) ||
        FAILED(w.tex->GetSurfaceLevel(0, &w.surf)))
    {
        if (w.tex)
            w.tex->Release();
        return nullptr;
    }
    s->AddRef();
    g_swaps.push_back(w);
    return w.surf;
}

static IDirect3DTexture9* DepthTexture(IDirect3DSurface9* bound)
{
    for (const Swap& w : g_swaps)
        if (w.surf == bound)
            return w.tex;
    // another plugin made it readable first (shaderfx swaps SFM's depth the same way), use that one
    D3DSURFACE_DESC d = {};
    void* tex = nullptr;
    if (SUCCEEDED(bound->GetDesc(&d)) && d.Format == kINTZ &&
        SUCCEEDED(bound->GetContainer(__uuidof(IDirect3DTexture9), &tex)) && tex)
    {
        static_cast<IUnknown*>(tex)->Release(); // stays alive, it's the bound depth buffer
        return static_cast<IDirect3DTexture9*>(tex);
    }
    return nullptr;
}

// D3DPOOL_DEFAULT, has to go before a reset; SFM's own surface goes back in if ours is bound
static void ReleaseSwaps(IDirect3DDevice9* dev)
{
    if (g_swaps.empty())
        return;
    IDirect3DSurface9* bound = nullptr;
    if (dev && SUCCEEDED(dev->GetDepthStencilSurface(&bound)) && bound)
    {
        for (const Swap& w : g_swaps)
            if (w.surf == bound)
                g_setDSHook.stdcall<HRESULT>(dev, w.orig);
        bound->Release();
    }
    for (Swap& w : g_swaps)
    {
        w.surf->Release();
        w.tex->Release();
        w.orig->Release();
    }
    g_swaps.clear();
}

static HRESULT __stdcall hkSetDepthStencil(IDirect3DDevice9* dev, IDirect3DSurface9* s)
{
    if (Opt::volumetricSinglePass && s)
        if (IDirect3DSurface9* ours = Substitute(dev, s))
            return g_setDSHook.stdcall<HRESULT>(dev, ours);
    return g_setDSHook.stdcall<HRESULT>(dev, s);
}

// ---- the pass ----
static bool Invert(const float m[16], float out[16])
{
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    double det = double(m[0]) * inv[0] + double(m[1]) * inv[4] + double(m[2]) * inv[8] + double(m[3]) * inv[12];
    if (std::fabs(det) < 1e-30)
        return false;
    for (int i = 0; i < 16; ++i)
        out[i] = float(inv[i] / det);
    return true;
}

struct V3
{
    double x, y, z;
};
static V3 Sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

// the slices out of the vertex buffer: n quads of 4, all parallel, evenly spaced. false = not what we expect
static bool ReadPlanes(IDirect3DDevice9* dev, INT base, UINT minIndex, UINT numVerts, float planeOut[4], float stepsOut[4])
{
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (FAILED(dev->GetVertexDeclaration(&decl)) || !decl)
        return false;
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
    UINT count = 0;
    int posOffset = -1;
    if (SUCCEEDED(decl->GetDeclaration(el, &count)))
        for (UINT i = 0; i < count && el[i].Stream != 0xFF; ++i)
            if (el[i].Stream == 0 && el[i].Usage == D3DDECLUSAGE_POSITION && el[i].UsageIndex == 0 &&
                (el[i].Type == D3DDECLTYPE_FLOAT3 || el[i].Type == D3DDECLTYPE_FLOAT4))
                posOffset = el[i].Offset;
    decl->Release();
    if (posOffset < 0)
        return false;

    IDirect3DVertexBuffer9* vb = nullptr;
    UINT offset = 0, stride = 0;
    if (FAILED(dev->GetStreamSource(0, &vb, &offset, &stride)) || !vb)
        return false;
    std::vector<V3> pts(numVerts);
    void* data = nullptr;
    bool ok = stride >= 12 && SUCCEEDED(vb->Lock(offset + (base + minIndex) * stride, numVerts * stride, &data, D3DLOCK_READONLY));
    if (ok)
    {
        for (UINT i = 0; i < numVerts; ++i)
        {
            const float* p = reinterpret_cast<const float*>(static_cast<const char*>(data) + i * stride + posOffset);
            pts[i] = {p[0], p[1], p[2]};
        }
        vb->Unlock();
    }
    vb->Release();
    if (!ok)
        return false;

    const UINT n = numVerts / 4;
    V3 nv = Cross(Sub(pts[1], pts[0]), Sub(pts[2], pts[0]));
    double len = std::sqrt(Dot(nv, nv));
    if (n < 2 || len < 1e-9)
        return false;
    nv = {nv.x / len, nv.y / len, nv.z / len};
    std::vector<double> dk(n);
    double scale = 0.0;
    for (UINT k = 0; k < n; ++k)
    {
        dk[k] = Dot(nv, pts[k * 4]);
        for (int j = 0; j < 4; ++j)
            scale = std::fmax(scale, std::fabs(Dot(nv, pts[k * 4 + j])));
    }
    const double step = (dk[n - 1] - dk[0]) / (n - 1);
    const double eps = 1e-4 * std::fmax(scale, 1.0);
    if (std::fabs(step) < eps)
        return false;
    for (UINT k = 0; k < n; ++k)
    {
        if (std::fabs(dk[k] - (dk[0] + k * step)) > std::fabs(step) * 1e-3 + eps)
            return false; // not evenly spaced
        for (int j = 1; j < 4; ++j)
            if (std::fabs(Dot(nv, pts[k * 4 + j]) - dk[k]) > eps)
                return false; // quad not flat / not parallel
    }
    planeOut[0] = float(nv.x);
    planeOut[1] = float(nv.y);
    planeOut[2] = float(nv.z);
    planeOut[3] = float(dk[0]);
    stepsOut[0] = float(step);
    stepsOut[1] = float(n);
    stepsOut[2] = stepsOut[3] = 0.0f;
    return true;
}

// one lightshafts draw done our way, false = let SFM draw it
static bool SinglePass(IDirect3DDevice9* dev, int kind, INT base, UINT minIndex, UINT numVerts)
{
    if (!InitShaders(dev))
        return false;
    DWORD clipEnable = 0;
    dev->GetRenderState(D3DRS_CLIPPLANEENABLE, &clipEnable);
    if (clipEnable != 0x3F)
        return false;
    IDirect3DSurface9* ds = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&ds)) || !ds)
        return false;
    IDirect3DTexture9* depth = DepthTexture(ds);
    if (!depth)
    {
        ds->Release();
        return false;
    }

    float consts[22][4] = {}; // c41..c62
    float vp[16], ivp[16];
    if (!ReadPlanes(dev, base, minIndex, numVerts, consts[18], consts[19]) ||
        FAILED(dev->GetVertexShaderConstantF(8, vp, 4)) || FAILED(dev->GetVertexShaderConstantF(48, consts[0], 4)) ||
        !Invert(vp, ivp))
    {
        ds->Release();
        return false;
    }
    std::memcpy(consts[4], vp, sizeof(vp));
    std::memcpy(consts[8], ivp, sizeof(ivp));
    // clip planes are in clip space with shaders: dot(p, VP x) = dot(sum p_j * row_j, x) in world space
    for (int i = 0; i < 6; ++i)
    {
        float p[4] = {};
        dev->GetClipPlane(i, p);
        for (int c = 0; c < 4; ++c)
            consts[12 + i][c] = p[0] * vp[c] + p[1] * vp[4 + c] + p[2] * vp[8 + c] + p[3] * vp[12 + c];
    }
    D3DVIEWPORT9 view = {};
    dev->GetViewport(&view);
    D3DSURFACE_DESC dd = {};
    depth->GetLevelDesc(0, &dd);
    float c31[4] = {};
    dev->GetPixelShaderConstantF(31, c31, 1);
    consts[20][0] = float(view.X);
    consts[20][1] = float(view.Y);
    consts[20][2] = 2.0f / view.Width;
    consts[20][3] = 2.0f / view.Height;
    consts[21][0] = c31[0] / view.Width;
    consts[21][1] = c31[1] / view.Height;
    consts[21][2] = 1.0f / dd.Width;
    consts[21][3] = 1.0f / dd.Height;

    // save what we touch (SFM's shader api caches it), draw, put it all back
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DBaseTexture9* tex4 = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT vbOffset = 0, vbStride = 0;
    float savedConsts[22][4];
    dev->GetPixelShader(&ps);
    dev->GetVertexShader(&vs);
    dev->GetVertexDeclaration(&decl);
    dev->GetTexture(4, &tex4);
    dev->GetStreamSource(0, &vb, &vbOffset, &vbStride);
    dev->GetPixelShaderConstantF(41, savedConsts[0], 22);
    const D3DSAMPLERSTATETYPE kStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_ADDRESSU,
                                           D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE};
    const DWORD kOurs[] = {D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, FALSE};
    DWORD savedSampler[6] = {};
    for (int i = 0; i < 6; ++i)
        dev->GetSamplerState(4, kStates[i], &savedSampler[i]);
    DWORD zEnable = 0;
    dev->GetRenderState(D3DRS_ZENABLE, &zEnable);

    g_setDSHook.stdcall<HRESULT>(dev, nullptr); // we read it, so it cant be the bound depth buffer too
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    dev->SetPixelShader(g_shaders.ps[kind]);
    dev->SetVertexShader(g_shaders.vs);
    dev->SetVertexDeclaration(g_shaders.decl);
    dev->SetPixelShaderConstantF(41, consts[0], 22);
    dev->SetTexture(4, depth);
    for (int i = 0; i < 6; ++i)
        dev->SetSamplerState(4, kStates[i], kOurs[i]);
    static const float quad[4][4] = {{-1, 1, 0.5f, 1}, {1, 1, 0.5f, 1}, {-1, -1, 0.5f, 1}, {1, -1, 0.5f, 1}};
    const bool ok = SUCCEEDED(dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0])));

    for (int i = 0; i < 6; ++i)
        dev->SetSamplerState(4, kStates[i], savedSampler[i]);
    dev->SetTexture(4, tex4);
    dev->SetPixelShaderConstantF(41, savedConsts[0], 22);
    dev->SetStreamSource(0, vb, vbOffset, vbStride); // DrawPrimitiveUP clears stream 0
    dev->SetVertexDeclaration(decl);
    dev->SetVertexShader(vs);
    dev->SetPixelShader(ps);
    dev->SetRenderState(D3DRS_CLIPPLANEENABLE, clipEnable);
    dev->SetRenderState(D3DRS_ZENABLE, zEnable);
    g_setDSHook.stdcall<HRESULT>(dev, ds);
    for (IUnknown* u : {static_cast<IUnknown*>(ps), static_cast<IUnknown*>(vs), static_cast<IUnknown*>(decl),
                        static_cast<IUnknown*>(tex4), static_cast<IUnknown*>(vb), static_cast<IUnknown*>(ds)})
        if (u)
            u->Release();
    return ok;
}

static HRESULT __stdcall hkDrawIndexed(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts,
                                       UINT startIndex, UINT primCount)
{
    // shader objects as soon as the compile is through, so the driver has them early too
    if (g_shaders.device != dev && g_compiled && Opt::volumetricSinglePass)
        InitShaders(dev);
    // lightshafts = a list of quads: 4 vertices + 2 triangles per slice
    if (Opt::volumetricSinglePass && type == D3DPT_TRIANGLELIST && numVerts >= 8 && numVerts % 4 == 0 &&
        primCount * 2 == numVerts && numVerts <= 4 * 1024)
    {
        IDirect3DPixelShader9* ps = nullptr;
        if (SUCCEEDED(dev->GetPixelShader(&ps)) && ps)
        {
            const int kind = Kind(ps);
            ps->Release();
            if (kind >= 0 && SinglePass(dev, kind, base, minIndex, numVerts))
                return D3D_OK;
        }
    }
    return g_drawHook.stdcall<HRESULT>(dev, type, base, minIndex, numVerts, startIndex, primCount);
}

static HRESULT __stdcall hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
{
    ReleaseSwaps(dev);
    return g_resetHook.stdcall<HRESULT>(dev, pp);
}

bool InstallVolumetricSinglePass()
{
    atexit([] {
        ForgetIfTargetUnloaded(g_drawHook);
        ForgetIfTargetUnloaded(g_setDSHook);
        ForgetIfTargetUnloaded(g_resetHook);
    });
    WhenSfmDeviceReady([](IDirect3DDevice9* dev) {
        void** vt = *reinterpret_cast<void***>(dev);
        g_resetHook = safetyhook::create_inline(vt[16], reinterpret_cast<void*>(&hkReset));
        g_setDSHook = safetyhook::create_inline(vt[39], reinterpret_cast<void*>(&hkSetDepthStencil));
        g_drawHook = safetyhook::create_inline(vt[82], reinterpret_cast<void*>(&hkDrawIndexed));
        // the device usually shows up after boot's refresh, so match the option here
        if (!Opt::volumetricSinglePass)
        {
            Switch(g_drawHook, false);
            Switch(g_setDSHook, false);
            Switch(g_resetHook, false);
        }
        LOG("volumetrics in one pass %s\n", g_drawHook && g_setDSHook ? "installed" : "failed");
    });
    return true;
}

// off = SFM's own depth buffers go back in and the device hooks come out (main thread, same as the draws)
void RefreshVolumetricSinglePassHooks()
{
    if (Opt::volumetricSinglePass)
        StartCompile();
    if (!Opt::volumetricSinglePass)
        ReleaseSwaps(GetSfmDevice());
    else if (g_drawHook && !g_drawHook.enabled())
        g_kind.clear(); // shaders freed while it was off, their addresses get reused
    Switch(g_drawHook, Opt::volumetricSinglePass);
    Switch(g_setDSHook, Opt::volumetricSinglePass);
    Switch(g_resetHook, Opt::volumetricSinglePass);
}
// -----------------------------------------------------------------------------
