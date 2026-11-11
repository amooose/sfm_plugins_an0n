#include <windows.h>
#include <d3d9.h>
#include <d3dcommon.h> // ID3DBlob (D3DCompile, loaded at runtime)
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>
#include "plugin.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "hookSwitch.h"
#include "aoHalfRes.h"
#include "sfmDevice.h"
#include "liveOptions.h"
#include "playbackFps.h"

// ------------------ Handle fast preview AO (aoHalfRes) ------------------
// SFM's AO shader is ~430 instructions + 18 scattered depth reads per pixel at full res, then it gets blurred anyway
// so we run SFM's own AO draw into a half size target (quarter of the pixels) and StretchRect it back up into SFM's
// only g_vInvScreenExtents (c2) changes, the sample projection works in screen uv so it doesnt care about resolution
// the half target is a half scale copy of SFM's whole target, letterbox offset included (shot camera views)
// so vPos * 2 still lands on the same full res pixel
// blur + composite run like normal, anything unexpected falls back to SFM's own full res draw
// aoResolution: 0 auto (half from 2400px wide up, too coarse below that), 1 half, 2 full (temporal only, for quality)

namespace {

SafetyHookInline g_drawHook, g_resetHook;

bool g_toggleWasDown = false, g_failLogged = false;

// SFM's AO pixel shader defines c27 = (0.5, -0.5, 1e7, 0.618)
bool IsAOShader(const std::vector<DWORD>& code)
{
    static const DWORD kSig[4] = {0x3F000000, 0xBF000000, 0x4B189680, 0x3F1E353F};
    for (size_t i = 0; i + 4 <= code.size(); ++i)
        if (std::memcmp(&code[i], kSig, sizeof(kSig)) == 0)
            return true;
    return false;
}

std::map<IDirect3DPixelShader9*, bool> g_isAO;

bool IsAO(IDirect3DPixelShader9* ps)
{
    auto it = g_isAO.find(ps);
    if (it != g_isAO.end())
        return it->second;
    bool is   = false;
    UINT size = 0;
    if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8)
    {
        std::vector<DWORD> code(size / 4);
        is = SUCCEEDED(ps->GetFunction(code.data(), &size)) && IsAOShader(code);
        if (is)
            LOG("fast preview AO: found SFM's AO shader (%u bytes)\n", size);
    }
    return g_isAO[ps] = is;
}

IDirect3DTexture9* g_half    = nullptr; // SFM's AO drawn at half res
IDirect3DTexture9* g_blur    = nullptr; // final half res result, SFM's format so StretchRect can copy it up
IDirect3DTexture9* g_hist[2] = {};      // temporal history ping pong, x = AO, y = depth (16 bit float)
UINT               g_halfW = 0, g_halfH = 0;
D3DFORMAT          g_halfFormat = D3DFMT_UNKNOWN;
bool               g_stretchFailed = false;
bool               g_histValid     = false; // history textures hold a real frame

void ReleaseHalf()
{
    for (IDirect3DTexture9** t : {&g_half, &g_blur, &g_hist[0], &g_hist[1]})
    {
        if (*t)
            (*t)->Release();
        *t = nullptr;
    }
    g_halfW = g_halfH = 0;
    g_histValid = false;
}

bool EnsureHalf(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt)
{
    if (g_half && g_halfW == w && g_halfH == h && g_halfFormat == fmt)
        return true;
    ReleaseHalf();
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &g_half, nullptr)))
        return false;
    // the rest are optional, missing ones just skip their pass
    dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &g_blur, nullptr);
    for (IDirect3DTexture9*& t : g_hist)
        dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &t, nullptr);
    g_halfW = w, g_halfH = h, g_halfFormat = fmt;
    return true;
}

// ------------------ Handle the AO noise (temporal accumulation) ------------------
// SFM rotates each pixel's samples with a small tiling noise texture tied to screen position
// at half res those grains are too big for SFM's blur to hide, a fixed grain shows through moving stuff
// so the noise moves every frame and each frame gets blended with the last ones, reprojected to where the
// surface was last frame (SFM hands the AO pass its view-projection, eye and depth so we can rebuild world pos)
// history keeps AO + depth, depth mismatch / offscreen = start over there
// we only know the camera, not how characters move, so history gets clamped to what the current frame says
// SFM's noise repeats every 4x4 pixels so a 4x4 average cancels it, 4 bilinear fetches (each a 2x2 average) give
// that as 4 nearly noise free block means, history is clamped to their range so stale AO sliding inside a moving
// character gets cut right away (the old 3x3 point range was mostly noise, way too wide)
// depth check tolerance follows ddx/ddy of depth (free, the gpu has it): flat camera facing surfaces reject
// small shifts, slanted ones/edges get slack so camera moves dont throw history away
// blend = Opt::aoTemporalPercent per frame (not below 0.5%, the 16 bit history cant hold smaller steps), but where the history is way off from whats under the pixel now
// (outside the block means' spread, still areas sit inside it) it ramps up to 50% so moving stuff
// lets go of old AO faster without bringing the shimmer back on still surfaces
// a light 3x3 tent runs after to soften whats left
const char* kVS = "float4 main(float4 p : POSITION) : POSITION { return p; }";

// c200 = (1/halfW, 1/halfH, depth falloff, 0), c201 = nd uv per half pixel, c202 = viewport in half pixels (clamp)
const char* kBlurPS =
    "sampler2D nd : register(s0); sampler2D ao : register(s1);"
    "float4 c200 : register(c200); float4 c201 : register(c201); float4 c202 : register(c202);"
    "float4 main(float2 p : VPOS) : COLOR {"
    "  float dc = tex2Dlod(nd, float4((p + 0.5) * c201.xy, 0, 0)).w;"
    "  float sum = 0, wsum = 0;"
    "  [unroll] for (int y = -1; y <= 1; y++)"
    "  [unroll] for (int x = -1; x <= 1; x++) {"
    "    float2 q = clamp(p + float2(x, y), c202.xy, c202.zw) + 0.5;"
    "    float a = tex2Dlod(ao, float4(q * c200.xy, 0, 0)).x;"
    "    float t = saturate(abs(tex2Dlod(nd, float4(q * c201.xy, 0, 0)).w - dc) * c200.z);"
    "    float w = (1.0001 - t * t * (3 - 2 * t)) * (2 - abs(x)) * (2 - abs(y));"
    "    sum += a * w; wsum += w; }"
    "  float v = sum / wsum; return float4(v, v, v, 1); }";

// c200 = (1/halfW, 1/halfH, blend, reset), c201/c202 = like the blur
// c203 = (SFM's ndc->uv offset, uv -> history uv scale), c204-207 = inverse view-projection rows
// c208 = eye, c209 = eye dir, c210-213 = last frame's view-projection rows, c214 = last eye, c215 = last eye dir
// c216 = last ndc->uv offset, c217 = viewport in history uv
const char* kTemporalPS =
    "sampler2D nd : register(s0); sampler2D cur : register(s1); sampler2D hist : register(s2);"
    "sampler2D curL : register(s3);"
    "float4 c200 : register(c200); float4 c201 : register(c201); float4 c202 : register(c202);"
    "float4 c203 : register(c203); float4 c204 : register(c204); float4 c205 : register(c205);"
    "float4 c206 : register(c206); float4 c207 : register(c207); float4 c208 : register(c208);"
    "float4 c209 : register(c209); float4 c210 : register(c210); float4 c211 : register(c211);"
    "float4 c212 : register(c212); float4 c213 : register(c213); float4 c214 : register(c214);"
    "float4 c215 : register(c215); float4 c216 : register(c216); float4 c217 : register(c217);"
    "float4 main(float2 p : VPOS) : COLOR {"
    "  float2 uvN = (p + 0.5) * c201.xy;"
    "  float d = tex2Dlod(nd, float4(uvN, 0, 0)).w;"
    "  float dg = abs(ddx(d)) + abs(ddy(d));"
    "  float a = tex2Dlod(cur, float4((p + 0.5) * c200.xy, 0, 0)).x;"
    // 4 bilinear fetches at texel corners = 4 2x2 means covering the 4x4 around p
    "  float2 lo = c202.xy + 1, hi = c202.zw;"
    "  float b0 = tex2Dlod(curL, float4(clamp(p + float2(-1, -1), lo, hi) * c200.xy, 0, 0)).x;"
    "  float b1 = tex2Dlod(curL, float4(clamp(p + float2( 1, -1), lo, hi) * c200.xy, 0, 0)).x;"
    "  float b2 = tex2Dlod(curL, float4(clamp(p + float2(-1,  1), lo, hi) * c200.xy, 0, 0)).x;"
    "  float b3 = tex2Dlod(curL, float4(clamp(p + float2( 1,  1), lo, hi) * c200.xy, 0, 0)).x;"
    "  float mn = min(min(b0, b1), min(b2, b3)), mx = max(max(b0, b1), max(b2, b3));"
    "  float mean = (b0 + b1 + b2 + b3) * 0.25;"
    // world position: same ray SFM's AO uses, eye + ray * depth with dot(ray, eyeDir) = 1
    "  float2 ndc = (uvN - c203.xy) * float2(2, -2);"
    "  float4 wh = ndc.x * c204 + ndc.y * c205 + 0.5 * c206 + c207;"
    "  float3 dir = wh.xyz / wh.w - c208.xyz;"
    "  float3 world = c208.xyz + dir / dot(dir, c209.xyz) * d;"
    // where it was last frame
    "  float4 pc = world.x * c210 + world.y * c211 + world.z * c212 + c213;"
    "  float2 huv = ((pc.xy / pc.w) * float2(0.5, -0.5) + c216.xy) * c203.zw;"
    "  float4 h = tex2Dlod(hist, float4(huv, 0, 0));"
    "  float expect = dot(world - c214.xyz, c215.xyz);"
    "  bool ok = c200.w < 0.5 && pc.w > 0 && all(huv >= c217.xy) && all(huv <= c217.zw)"
    "            && abs(h.y - expect) < 0.005 * expect + 2 * dg;"
    "  float off = saturate((abs(h.x - mean) / (mx - mn + 0.02) - 1) * 0.5);"
    "  float o = ok ? lerp(clamp(h.x, mn - 0.02, mx + 0.02), a, lerp(c200.z, max(c200.z, 0.5), off)) : a;"
    "  return float4(o, d, 0, 1); }";

using fnD3DCompile = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*,
                                      UINT, UINT, ID3DBlob**, ID3DBlob**);

bool Compile(const char* src, const char* target, std::vector<DWORD>& out)
{
    static fnD3DCompile compile = [] {
        HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
        return m ? reinterpret_cast<fnD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    }();
    if (!compile)
        return false;
    ID3DBlob *code = nullptr, *errors = nullptr;
    const HRESULT hr = compile(src, strlen(src), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    if (errors)
    {
        LOG("fast preview AO: shader compile error: %s\n", static_cast<const char*>(errors->GetBufferPointer()));
        errors->Release();
    }
    if (FAILED(hr) || !code)
        return false;
    out.assign(static_cast<const DWORD*>(code->GetBufferPointer()),
               static_cast<const DWORD*>(code->GetBufferPointer()) + code->GetBufferSize() / 4);
    code->Release();
    return true;
}

struct Shaders
{
    IDirect3DDevice9*            device   = nullptr;
    IDirect3DVertexShader9*      vs       = nullptr;
    IDirect3DPixelShader9*       blur     = nullptr;
    IDirect3DPixelShader9*       temporal = nullptr; // null = no temporal, blur only
    IDirect3DVertexDeclaration9* decl     = nullptr;
    bool                         ok       = false;
} g_shaders;

bool InitShaders(IDirect3DDevice9* dev)
{
    if (g_shaders.device == dev)
        return g_shaders.ok;
    g_shaders.device = dev;
    std::vector<DWORD> vs, blur, temporal;
    static const D3DVERTEXELEMENT9 elems[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                                              D3DDECL_END()};
    g_shaders.ok = Compile(kVS, "vs_3_0", vs) && Compile(kBlurPS, "ps_3_0", blur) &&
                   SUCCEEDED(dev->CreateVertexShader(vs.data(), &g_shaders.vs)) &&
                   SUCCEEDED(dev->CreatePixelShader(blur.data(), &g_shaders.blur)) &&
                   SUCCEEDED(dev->CreateVertexDeclaration(elems, &g_shaders.decl));
    if (!g_shaders.ok)
        LOG("fast preview AO: shader setup failed, AO will look grainier\n");
    else if (!Compile(kTemporalPS, "ps_3_0", temporal) || FAILED(dev->CreatePixelShader(temporal.data(), &g_shaders.temporal)))
        LOG("fast preview AO: temporal shader failed, smoothing only\n");
    return g_shaders.ok;
}

// one of our full screen passes into target, s1/s2 get the given textures (s0 keeps SFM's normal/depth buffer)
// everything it touches gets put back so SFM's next draw sees the same state
bool RunPass(IDirect3DDevice9* dev, IDirect3DPixelShader9* shader, IDirect3DTexture9* target, const D3DVIEWPORT9& vp,
             IDirect3DTexture9* tex1, IDirect3DTexture9* tex2, IDirect3DTexture9* tex3, const float* consts,
             UINT constCount)
{
    IDirect3DSurface9* surf = nullptr;
    if (!target || FAILED(target->GetSurfaceLevel(0, &surf)))
        return false;

    IDirect3DPixelShader9*       ps   = nullptr;
    IDirect3DVertexShader9*      vs   = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DBaseTexture9*       old[3] = {};
    IDirect3DVertexBuffer9*      vb   = nullptr;
    UINT                         vbOffset = 0, vbStride = 0;
    dev->GetPixelShader(&ps);
    dev->GetVertexShader(&vs);
    dev->GetVertexDeclaration(&decl);
    dev->GetTexture(1, &old[0]);
    dev->GetTexture(2, &old[1]);
    dev->GetTexture(3, &old[2]);
    dev->GetStreamSource(0, &vb, &vbOffset, &vbStride);
    const D3DSAMPLERSTATETYPE kStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_ADDRESSU,
                                           D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE};
    DWORD saved[3][6] = {};
    for (int s = 0; s < 3; ++s)
        for (int i = 0; i < 6; ++i)
            dev->GetSamplerState(1 + s, kStates[i], &saved[s][i]);

    dev->SetRenderTarget(0, surf);
    dev->SetViewport(&vp);
    dev->SetPixelShader(shader);
    dev->SetVertexShader(g_shaders.vs);
    dev->SetVertexDeclaration(g_shaders.decl);
    dev->SetPixelShaderConstantF(200, consts, constCount);
    dev->SetTexture(1, tex1);
    dev->SetTexture(2, tex2);
    dev->SetTexture(3, tex3);
    // s1 = point (exact half res texels), s2 = linear (history fetched at reprojected spots)
    // s3 = linear (same texture as s1, one fetch = a 2x2 average)
    const DWORD ours[3][6] = {{D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, FALSE},
                              {D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, FALSE},
                              {D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, FALSE}};
    for (int s = 0; s < 3; ++s)
        for (int i = 0; i < 6; ++i)
            dev->SetSamplerState(1 + s, kStates[i], ours[s][i]);
    static const float quad[4][4] = {{-1, 1, 0.5f, 1}, {1, 1, 0.5f, 1}, {-1, -1, 0.5f, 1}, {1, -1, 0.5f, 1}};
    const bool ok = SUCCEEDED(dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0])));

    for (int s = 0; s < 3; ++s)
        for (int i = 0; i < 6; ++i)
            dev->SetSamplerState(1 + s, kStates[i], saved[s][i]);
    dev->SetTexture(1, old[0]);
    dev->SetTexture(2, old[1]);
    dev->SetTexture(3, old[2]);
    dev->SetStreamSource(0, vb, vbOffset, vbStride); // DrawPrimitiveUP clears stream 0
    dev->SetVertexDeclaration(decl);
    dev->SetVertexShader(vs);
    dev->SetPixelShader(ps);
    for (IUnknown* u : {static_cast<IUnknown*>(ps), static_cast<IUnknown*>(vs), static_cast<IUnknown*>(decl),
                        static_cast<IUnknown*>(old[0]), static_cast<IUnknown*>(old[1]), static_cast<IUnknown*>(old[2]),
                        static_cast<IUnknown*>(vb)})
        if (u)
            u->Release();
    surf->Release();
    return ok;
}

// 4x4 inverse (rows), false if it cant be inverted
bool Invert4(const float m[16], float out[16])
{
    double inv[16], det;
    const double* a = nullptr;
    double        d[16];
    for (int i = 0; i < 16; ++i)
        d[i] = m[i];
    a = d;
    inv[0]  = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4]  = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8]  = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1]  = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5]  = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9]  = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2]  = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6]  = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3]  = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7]  = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (std::fabs(det) < 1e-20)
        return false;
    for (int i = 0; i < 16; ++i)
        out[i] = float(inv[i] / det);
    return true;
}

// last frame's camera, for reprojecting the history
struct Camera
{
    float viewProj[16]; // c5-c8
    float eye[4];       // c3
    float eyeDir[4];    // c4
    float uvOffset[2];  // c9.zw
};
Camera   g_lastCam      = {};
uint32_t g_aoFrame      = 0; // AO draws seen
uint32_t g_lastTemporal = 0; // AO draw the history was last updated on, gap = start over
int      g_histIndex    = 0;

// AO -> history (temporal) -> g_blur (light tent), returns the texture to upscale, null = use g_half as is
IDirect3DTexture9* Smooth(IDirect3DDevice9* dev, const D3DVIEWPORT9& halfVp, const float c2[4], const Camera& cam, float sc)
{
    if (!g_blur || !InitShaders(dev))
        return nullptr;
    const float invHalf[2] = {1.0f / g_halfW, 1.0f / g_halfH};
    const float vpClamp[4] = {float(halfVp.X), float(halfVp.Y), float(halfVp.X + halfVp.Width - 1),
                              float(halfVp.Y + halfVp.Height - 1)};

    IDirect3DTexture9* src = g_half;
    float              inv[16];
    if (g_shaders.temporal && g_hist[0] && g_hist[1] && Invert4(cam.viewProj, inv))
    {
        // fresh textures, or the mode was off for a while
        const bool reset = !g_histValid || g_lastTemporal + 1 != g_aoFrame;
        const float consts[18][4] = {
            {invHalf[0], invHalf[1], (std::clamp)(Opt::aoTemporalPercent, 0.5f, 100.0f) / 100.0f, reset ? 1.0f : 0.0f},
            {c2[0] * sc, c2[1] * sc, 0, 0},
            {vpClamp[0], vpClamp[1], vpClamp[2], vpClamp[3]},
            {cam.uvOffset[0], cam.uvOffset[1], 1.0f / (sc * c2[0] * g_halfW), 1.0f / (sc * c2[1] * g_halfH)},
            {inv[0], inv[1], inv[2], inv[3]},
            {inv[4], inv[5], inv[6], inv[7]},
            {inv[8], inv[9], inv[10], inv[11]},
            {inv[12], inv[13], inv[14], inv[15]},
            {cam.eye[0], cam.eye[1], cam.eye[2], 0},
            {cam.eyeDir[0], cam.eyeDir[1], cam.eyeDir[2], 0},
            {g_lastCam.viewProj[0], g_lastCam.viewProj[1], g_lastCam.viewProj[2], g_lastCam.viewProj[3]},
            {g_lastCam.viewProj[4], g_lastCam.viewProj[5], g_lastCam.viewProj[6], g_lastCam.viewProj[7]},
            {g_lastCam.viewProj[8], g_lastCam.viewProj[9], g_lastCam.viewProj[10], g_lastCam.viewProj[11]},
            {g_lastCam.viewProj[12], g_lastCam.viewProj[13], g_lastCam.viewProj[14], g_lastCam.viewProj[15]},
            {g_lastCam.eye[0], g_lastCam.eye[1], g_lastCam.eye[2], 0},
            {g_lastCam.eyeDir[0], g_lastCam.eyeDir[1], g_lastCam.eyeDir[2], 0},
            {g_lastCam.uvOffset[0], g_lastCam.uvOffset[1], 0, 0},
            {halfVp.X * invHalf[0], halfVp.Y * invHalf[1], (halfVp.X + halfVp.Width) * invHalf[0],
             (halfVp.Y + halfVp.Height) * invHalf[1]},
        };
        IDirect3DTexture9* prev = g_hist[g_histIndex];
        IDirect3DTexture9* next = g_hist[g_histIndex ^ 1];
        if (RunPass(dev, g_shaders.temporal, next, halfVp, g_half, prev, g_half, &consts[0][0], 18))
        {
            g_histIndex ^= 1;
            g_histValid    = true;
            g_lastTemporal = g_aoFrame;
            g_lastCam      = cam;
            src            = next;
        }
    }
    const float blurConsts[3][4] = {
        {invHalf[0], invHalf[1], 100.0f, 0}, // same depth falloff as SFM's blur
        {c2[0] * sc, c2[1] * sc, 0, 0},
        {vpClamp[0], vpClamp[1], vpClamp[2], vpClamp[3]},
    };
    return RunPass(dev, g_shaders.blur, g_blur, halfVp, src, nullptr, nullptr, &blurConsts[0][0], 3) ? g_blur : nullptr;
}
// -----------------------------------------------------------------------------

// AO at half res, false = let SFM draw it normally
bool HalfResAO(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts, UINT startIndex,
               UINT primCount)
{
    if (g_stretchFailed)
        return false;
    IDirect3DSurface9* rt = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &rt)) || !rt)
        return false;
    D3DSURFACE_DESC desc = {};
    rt->GetDesc(&desc);
    D3DVIEWPORT9 vp = {};
    dev->GetViewport(&vp);
    // 2 = half res, 1 = full res (only worth it for the temporal smoothing, raw full res is just SFM's own)
    const UINT sc = Opt::aoResolution == 2 ? 1 : Opt::aoResolution == 1 ? 2 : vp.Width >= 2400 ? 2 : 1;
    if (sc == 1 && Opt::aoHalfResRaw)
    {
        rt->Release();
        return false;
    }
    // same layout as SFM's target at 1/sc scale, the viewport keeps its (scaled) offset
    const UINT hw = (desc.Width + sc - 1) / sc, hh = (desc.Height + sc - 1) / sc;
    D3DVIEWPORT9 halfVp = {vp.X / sc, vp.Y / sc, (vp.Width + sc - 1) / sc, (vp.Height + sc - 1) / sc, vp.MinZ, vp.MaxZ};
    halfVp.Width  = (std::min)(halfVp.Width, hw - halfVp.X);
    halfVp.Height = (std::min)(halfVp.Height, hh - halfVp.Y);
    if (vp.Width < 16 || vp.Height < 16 || !EnsureHalf(dev, hw, hh, desc.Format))
    {
        rt->Release();
        return false;
    }
    IDirect3DSurface9* half = nullptr;
    g_half->GetSurfaceLevel(0, &half);
    ++g_aoFrame;

    float c2[4] = {};
    dev->GetPixelShaderConstantF(2, c2, 1);
    const float halfC2[4] = {c2[0] * sc, c2[1] * sc, c2[2], c2[3]}; // half pixel i -> full pixel 2i+1

    // the camera SFM gave this AO pass, the temporal pass needs it now and next frame
    Camera cam = {};
    float  c9[4] = {};
    dev->GetPixelShaderConstantF(5, cam.viewProj, 4);
    dev->GetPixelShaderConstantF(3, cam.eye, 1);
    dev->GetPixelShaderConstantF(4, cam.eyeDir, 1);
    dev->GetPixelShaderConstantF(9, c9, 1);
    cam.uvOffset[0] = c9[2], cam.uvOffset[1] = c9[3];

    // temporal mode: shift the noise pattern (cNoiseOffset, c1) every frame so the history averages it out
    // R2 sequence = evenly spread offsets frame to frame, the noise texture wraps so any offset is fine
    const bool temporal = !Opt::aoHalfResRaw;
    float      c1[4]    = {};
    dev->GetPixelShaderConstantF(1, c1, 1);
    const float movedC1[4] = {c1[0] + float(std::fmod(g_aoFrame * 0.7548776662, 1.0)),
                              c1[1] + float(std::fmod(g_aoFrame * 0.5698402910, 1.0)), c1[2], c1[3]};

    dev->SetRenderTarget(0, half);
    dev->SetViewport(&halfVp);
    dev->SetPixelShaderConstantF(2, halfC2, 1);
    if (temporal)
        dev->SetPixelShaderConstantF(1, movedC1, 1);
    const HRESULT hr = g_drawHook.stdcall<HRESULT>(dev, type, base, minIndex, numVerts, startIndex, primCount);
    dev->SetPixelShaderConstantF(2, c2, 1);
    if (temporal)
        dev->SetPixelShaderConstantF(1, c1, 1);
    IDirect3DTexture9* result = SUCCEEDED(hr) && temporal ? Smooth(dev, halfVp, c2, cam, float(sc)) : nullptr;
    dev->SetRenderTarget(0, rt);
    dev->SetViewport(&vp);

    // scale it back up into SFM's AO target, the blur after this reads it like always
    IDirect3DSurface9* up = half;
    if (result)
        result->GetSurfaceLevel(0, &up);
    const RECT src = {LONG(halfVp.X), LONG(halfVp.Y), LONG(halfVp.X + halfVp.Width), LONG(halfVp.Y + halfVp.Height)};
    const RECT dst = {LONG(vp.X), LONG(vp.Y), LONG(vp.X + vp.Width), LONG(vp.Y + vp.Height)};
    const bool ok  = SUCCEEDED(hr) && SUCCEEDED(dev->StretchRect(up, &src, rt, &dst, sc == 1 ? D3DTEXF_POINT : D3DTEXF_LINEAR));
    if (result)
        up->Release();
    if (!ok)
    {
        g_stretchFailed = true; // dont keep trying every frame
        LOG("fast preview AO: upscale failed, using SFM's full res AO\n");
        g_drawHook.stdcall<HRESULT>(dev, type, base, minIndex, numVerts, startIndex, primCount);
    }
    half->Release();
    rt->Release();
    return true;
}

HRESULT __stdcall hkDrawIndexed(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT numVerts,
                                UINT startIndex, UINT primCount)
{
    // only full screen quad draws, everything else goes straight through
    if (primCount == 2 && numVerts == 4)
    {
        IDirect3DPixelShader9* ps = nullptr;
        if (SUCCEEDED(dev->GetPixelShader(&ps)) && ps)
        {
            const bool ao = IsAO(ps);
            ps->Release();
            if (ao)
            {
                // Ctrl+Alt+Shift cycles off -> temporal -> raw for a quick look/speed compare, only while SFM is focused
                DWORD pid = 0;
                const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                                  (GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
                                  GetWindowThreadProcessId(GetForegroundWindow(), &pid) && pid == GetCurrentProcessId();
                if (down && !g_toggleWasDown)
                {
                    const bool smoothed = !Opt::aoHalfRes && !Opt::aoHalfResRaw;
                    Opt::aoHalfResRaw   = Opt::aoHalfRes;
                    Opt::aoHalfRes      = smoothed;
                    LOG("fast preview AO %s\n", Opt::aoHalfRes ? "ON (temporal)" : Opt::aoHalfResRaw ? "ON (raw)" : "OFF");
                }
                g_toggleWasDown = down;
                // exports always get SFM's own AO
                const bool on = (Opt::aoHalfRes || Opt::aoHalfResRaw) && !SfmExporting();
                if (on && HalfResAO(dev, type, base, minIndex, numVerts, startIndex, primCount))
                    return D3D_OK;
                if (on && !g_failLogged)
                {
                    g_failLogged = true;
                    LOG("fast preview AO: couldn't handle this AO pass, using SFM's\n");
                }
            }
        }
    }
    return g_drawHook.stdcall<HRESULT>(dev, type, base, minIndex, numVerts, startIndex, primCount);
}

HRESULT __stdcall hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
{
    ReleaseHalf(); // D3DPOOL_DEFAULT, has to be gone before a reset
    return g_resetHook.stdcall<HRESULT>(dev, pp);
}

} // namespace

bool InstallAOHalfRes()
{
    // hook Reset + DrawIndexedPrimitive on SFM's own device
    atexit([] {
        ForgetIfTargetUnloaded(g_drawHook);
        ForgetIfTargetUnloaded(g_resetHook);
    });
    WhenSfmDeviceReady([](IDirect3DDevice9* dev) {
        void** vt   = *reinterpret_cast<void***>(dev);
        g_resetHook = safetyhook::create_inline(vt[16], reinterpret_cast<void*>(&hkReset));
        g_drawHook  = safetyhook::create_inline(vt[82], reinterpret_cast<void*>(&hkDrawIndexed));
        // the device usually shows up after boot's refresh, so match the options here (nothing's been made yet)
        if (!Opt::aoHalfRes && !Opt::aoHalfResRaw)
        {
            Switch(g_drawHook, false);
            Switch(g_resetHook, false);
        }
        LOG("fast preview AO %s (Ctrl+Alt+Shift cycles off / temporal / raw while it's on)\n", g_drawHook ? "installed" : "failed");
    });
    return true;
}

// off = our textures go (main thread, same as the draws) and both device hooks come out
// Ctrl+Alt+Shift lives in the draw hook, so it only works while one of the two is on in Settings
void RefreshAOHalfResHooks()
{
    const bool on = Opt::aoHalfRes || Opt::aoHalfResRaw;
    if (!on)
        ReleaseHalf();
    else if (g_drawHook && !g_drawHook.enabled())
        g_isAO.clear(); // shaders freed while it was off, their addresses get reused
    Switch(g_drawHook, on);
    Switch(g_resetHook, on);
}
// -----------------------------------------------------------------------------
