#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "plugin.h"
#include "hookSwitch.h"
#include "multicoreMaterials.h"

// ------------------ Handle override materials getting another model's colors with multicore on ------------------
// SFM writes a model's override materials into the game's real material right before it draws the model, after the
// draw it puts back what was there. with multicore the writes wait in the queue like the draws do, but the main thread
// reads "what was there" straight away, while the second thread can have another model's override in there
// so a green override got saved as the original and the next blue piece came out green
// fix: the real values are read once and kept. while recording, those get put back and SFM's own read isn't used
// to read them we wait for the second thread to finish the frame before this one, every override is out again then and
// nothing of this frame has run yet. switching to one thread here crashes, SFM is in the middle of recording
// material proxies read on the main thread too (paint colors). the engine has a second copy of a var for them, only
// filled with what the proxies wrote themselves, so ours go in there before they run
// there's only room for 254 second copies and SFM never checks, a model with lots of override materials has more. so
// its materials go in one at a time, all at once ran past the end and crashed
// the eyes of a scaled model are the same story: SFM multiplies their material's $EyeballRadius with the model's scale
// before the draw and puts back what it read. reading it while the second thread has the scaled one in there = the
// scaled one becomes the original, and it gets smaller every time until the eyes are gone. rare with one viewport, two
// of them in a frame do it right away (a heavy with its pelvis at 0.9375, 2026-12-20)

constexpr uintptr_t kUpdateMaterialVars = 0x23E3E0; // ifm.dll, stdcall(overrides, saved), saved = 0: only write them
constexpr uintptr_t kScaleEyes = 0x2434F0; // ifm.dll, thiscall(scale, saved), saved empty: scale and fill it, else put back
constexpr uintptr_t kFirstAttribute = 0x12C420; // ifm.dll CDmElement::FirstAttribute
constexpr uintptr_t kGetCachedMtl = 0x5C1220; // ifm.dll CDmeMaterial::GetCachedMTL
constexpr uintptr_t kDataModel = 0xE9A51C; // ifm.dll, IDataModel*
constexpr uintptr_t kDmeMaterialType = 0xEB4EC8; // ifm.dll, CDmeMaterial's type symbol
constexpr uintptr_t kThreadedAccess = 0x1A3C0; // materialsystem.dll EnableThreadedMaterialVarAccess(on, vars, count), cdecl
constexpr uintptr_t kForceSingle = 0xE960; // materialsystem.dll CMaterialSystem::ForceSingleThreaded()
constexpr uintptr_t kSecondCopies = 0x10DB38; // materialsystem.dll, the main thread's copies, 40 bytes each
constexpr uintptr_t kSecondCopyCount = 0x109A64;
constexpr size_t kMaxSecondCopies = 254;

// IMaterialVar
constexpr uint32_t kGetName = 1, kSetFloat = 3, kSetInt = 4, kSetString = 5, kSetVec = 12, kSetTexture = 14,
                   kSetUndefined = 18, kSetMatrix = 19;

struct MaterialVar
{
    void* vtable;
    const char* text;
    int intValue;
    float vec[4];
    uint8_t type; // low 4 bits, then 3 bits how many numbers a vector has
    uint8_t secondCopy; // 255 = none
    uint16_t name;
    void* material;
    void* pointer; // texture (-1 = the map's cubemap) or matrix
};
static_assert(sizeof(MaterialVar) == 40);

enum VarType { kFloat = 0, kString = 1, kVector = 2, kTexture = 3, kInt = 4, kUndefined = 6, kMatrix = 7 };

struct Value
{
    int type = -1, count = 0, number = 0;
    float f[16] = {};
    void* texture = nullptr;
    std::string text;
};

struct KnownVar
{
    MaterialVar* var;
    const char* name; // a freed var's address can come back as another one
    Value real, current;
};

struct ElementList
{
    const uint32_t* items;
    int allocated, growSize, count;
};

// CUtlMap<IMaterial*, float>, a new one for every draw so the first count nodes are the used ones
struct SavedRadii
{
    struct Node
    {
        uint16_t links[4];
        void* material;
        float radius;
    };
    uint32_t compare;
    Node* nodes;
    int allocated, growSize;
    uint16_t root, count;
};
static_assert(sizeof(SavedRadii::Node) == 16 && offsetof(SavedRadii, count) == 0x12);

static SafetyHookInline g_updateHook, g_accessHook, g_forceHook, g_eyesHook;
static uintptr_t g_ifm = 0, g_matsys = 0;
static bool (*g_queueing)() = nullptr;
static std::unordered_map<void*, std::vector<KnownVar>> g_known; // by material
static std::vector<MaterialVar*> g_written; // by the model being drawn
static bool g_ours = false; // multicoreRender.cpp's own switch to one thread, the materials are still the same

template <typename Ret, typename... Args>
static Ret Call(void* object, uint32_t slot, Args... args)
{
    return (*reinterpret_cast<Ret(__thiscall***)(void*, Args...)>(object))[slot](object, args...);
}

static Value Read(const MaterialVar* var)
{
    Value v;
    v.type = var->type & 15;
    v.count = (var->type >> 4) & 7;
    v.number = var->intValue;
    memcpy(v.f, var->vec, sizeof(var->vec));
    if (v.type == kTexture)
        v.texture = var->pointer;
    else if (v.type == kMatrix)
        memcpy(v.f, var->pointer, sizeof(v.f));
    else if (v.type == kString && var->text)
        v.text = var->text;
    return v;
}

static void Write(MaterialVar* var, const Value& v)
{
    switch (v.type)
    {
    case kFloat: Call<void>(var, kSetFloat, v.f[0]); break;
    case kString: Call<void>(var, kSetString, v.text.c_str()); break;
    case kVector: Call<void>(var, kSetVec, &v.f[0], v.count); break;
    case kTexture: Call<void>(var, kSetTexture, v.texture); break;
    case kInt: Call<void>(var, kSetInt, v.number); break;
    case kUndefined: Call<void>(var, kSetUndefined); break;
    case kMatrix: Call<void>(var, kSetMatrix, &v.f[0]); break;
    }
}

static KnownVar* Find(MaterialVar* var)
{
    const auto it = g_known.find(var->material);
    if (it != g_known.end())
        for (KnownVar& k : it->second)
            if (k.var == var && k.name == Call<const char*>(var, kGetName))
                return &k;
    return nullptr;
}

// same walk as SFM's own: every $ attribute of an override (not $flags / $flags2) its material has a var for
// one list per override, empty if there's nothing to write
static std::vector<std::vector<MaterialVar*>> OverriddenVars(const ElementList* overrides)
{
    std::vector<std::vector<MaterialVar*>> all(overrides->count > 0 ? overrides->count : 0);
    void* dataModel = *reinterpret_cast<void**>(g_ifm + kDataModel);
    const uint32_t type = *reinterpret_cast<uint32_t*>(g_ifm + kDmeMaterialType);
    for (int i = 0; i < overrides->count; ++i)
    {
        void* element = Call<void*>(dataModel, 18, overrides->items[i]); // GetElement
        if (!element || !Call<bool>(element, 4, type)) // IsA
            continue;
        void* material = reinterpret_cast<void*(__thiscall*)(void*)>(g_ifm + kGetCachedMtl)(element);
        if (!material)
            continue;
        uint8_t* attr = reinterpret_cast<uint8_t*(__thiscall*)(void*)>(g_ifm + kFirstAttribute)(element);
        for (; attr; attr = *reinterpret_cast<uint8_t**>(attr))
        {
            const char* name = *reinterpret_cast<const char**>(attr + 20);
            if (!name || name == reinterpret_cast<const char*>(-1) || *name != '$' || !_stricmp(name, "$flags") || !_stricmp(name, "$flags2"))
                continue;
            bool found = false;
            MaterialVar* var = Call<MaterialVar*>(material, 11, name, &found, false); // FindVar
            if (var && found && var->material)
                all[i].push_back(var);
        }
    }
    return all;
}

// only while the second thread has nothing to do
static void Learn(const std::vector<MaterialVar*>& vars)
{
    for (MaterialVar* var : vars)
        if (!Find(var))
        {
            Call<void>(var->material, 61); // loads the material if it's still only names
            const char* name = Call<const char*>(var, kGetName);
            auto& list = g_known[var->material];
            for (size_t i = 0; i < list.size(); ++i)
                if (list[i].var == var)
                    list.erase(list.begin() + i--);
            list.push_back({var, name, Read(var), Read(var)});
        }
}

static MaterialVar* SecondCopy(MaterialVar* var)
{
    if (var->secondCopy == 255)
        var->secondCopy = static_cast<uint8_t>((*reinterpret_cast<int*>(g_matsys + kSecondCopyCount))++);
    return reinterpret_cast<MaterialVar*>(g_matsys + kSecondCopies) + var->secondCopy;
}

static void __stdcall hkUpdateMaterialVars(const ElementList* overrides, const ElementList* saved)
{
    if (!saved)
    {
        // after the draw
        if (g_written.empty())
            return g_updateHook.unsafe_stdcall<void>(overrides, saved);
        for (MaterialVar* var : g_written)
            if (KnownVar* k = Find(var))
            {
                Write(var, k->real);
                k->current = k->real;
            }
        g_written.clear();
        return;
    }
    g_written.clear();
    const std::vector<std::vector<MaterialVar*>> all = OverriddenVars(overrides);
    std::vector<MaterialVar*> vars;
    bool fits = true;
    for (const auto& one : all)
    {
        vars.insert(vars.end(), one.begin(), one.end());
        fits = fits && one.size() <= kMaxSecondCopies; // a single material never has that many
    }
    if (vars.empty() || !fits)
        return g_updateHook.unsafe_stdcall<void>(overrides, saved);
    bool known = true;
    for (MaterialVar* var : vars)
        known = known && Find(var);
    if (!known)
    {
        MulticoreWait();
        Learn(vars);
    }
    if (!g_queueing())
        return g_updateHook.unsafe_stdcall<void>(overrides, saved);

    // with the second copies on, SFM's writes go in the queue and in there, that's where we get the values from
    for (size_t i = 0; i < all.size(); ++i)
    {
        if (all[i].empty())
            continue;
        const ElementList one = {overrides->items + i, 1, 0, 1};
        g_accessHook.unsafe_ccall<char>(1, static_cast<MaterialVar**>(nullptr), 0);
        g_updateHook.unsafe_stdcall<void>(&one, static_cast<const ElementList*>(nullptr));
        for (MaterialVar* var : all[i])
            if (var->secondCopy != 255)
                Find(var)->current = Read(SecondCopy(var));
        std::vector<MaterialVar*> done = all[i];
        g_accessHook.unsafe_ccall<char>(0, done.data(), static_cast<int>(done.size()));
    }
    g_written = std::move(vars);
}

static void __fastcall hkScaleEyes(void* puppet, void* /*edx*/, float scale, SavedRadii* saved)
{
    const bool before = saved->count == 0;
    g_eyesHook.unsafe_thiscall<void>(puppet, scale, saved);
    for (int i = 0; i < saved->count; ++i)
    {
        SavedRadii::Node& node = saved->nodes[i];
        bool found = false;
        MaterialVar* var = Call<MaterialVar*>(node.material, 11, "$EyeballRadius", &found, false); // FindVar
        if (!var || !found || !var->material)
            continue;
        KnownVar* k = Find(var);
        if (!k && before && g_queueing())
        {
            // what SFM just wrote is still in the queue, after the wait the real one is in there
            MulticoreWait();
            Learn({var});
            k = Find(var);
        }
        if (!k || k->real.type != kFloat)
            continue;
        if (!before)
        {
            k->current = k->real;
            continue;
        }
        if (g_queueing() && node.radius != k->real.f[0])
        {
            node.radius = k->real.f[0]; // SFM puts this back after the draw
            Call<void>(var, kSetFloat, node.radius * scale);
        }
        k->current.f[0] = k->real.f[0] * scale;
    }
}

// before and after the proxies of a material run, while recording
static char __cdecl hkThreadedAccess(char on, MaterialVar** vars, int count)
{
    const char r = g_accessHook.unsafe_ccall<char>(on, vars, count);
    if (on && count > 0 && !g_known.empty())
    {
        const auto it = g_known.find(vars[0]->material);
        if (it != g_known.end())
            for (KnownVar& k : it->second)
                for (int i = 0; i < count; ++i)
                    if (vars[i] == k.var)
                        Write(SecondCopy(k.var), k.current);
    }
    return r;
}

// SFM does this before it reloads or frees materials
static int __fastcall hkForceSingle(void* ms, void* /*edx*/)
{
    if (!g_ours)
        g_known.clear();
    return g_forceHook.unsafe_thiscall<int>(ms);
}

void MulticoreMaterialsKeep(bool keep)
{
    g_ours = keep;
}

bool InstallMulticoreMaterials(bool (*queueing)())
{
    const uintptr_t ifm = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"ifm.dll"));
    const uintptr_t matsys = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"materialsystem.dll"));
    static const BYTE kUpdateStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x8B, 0x45, 0x08, 0x53, 0x56, 0x8B, 0x70, 0x0C, 0x33, 0xDB, 0x57};
    static const BYTE kAccessStart[] = {0x55, 0x8B, 0xEC, 0x8A, 0x45, 0x08, 0x38, 0x05};
    static const BYTE kForceStart[] = {0x57, 0x8B, 0xF9, 0xFF, 0x15};
    static const BYTE kFirstStart[] = {0x8B, 0x41, 0x30, 0xC3}; // mov eax,[ecx+30h]; ret
    static const BYTE kEyesStart[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x34, 0xA1}; // the address after it gets relocated
    if (!ifm || !matsys || memcmp(reinterpret_cast<void*>(ifm + kScaleEyes), kEyesStart, sizeof(kEyesStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(ifm + kUpdateMaterialVars), kUpdateStart, sizeof(kUpdateStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(ifm + kFirstAttribute), kFirstStart, sizeof(kFirstStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(matsys + kThreadedAccess), kAccessStart, sizeof(kAccessStart)) != 0 ||
        memcmp(reinterpret_cast<void*>(matsys + kForceSingle), kForceStart, sizeof(kForceStart)) != 0)
        return false;
    g_ifm = ifm;
    g_matsys = matsys;
    g_queueing = queueing;
    const auto off = safetyhook::InlineHook::StartDisabled;
    g_updateHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm + kUpdateMaterialVars), reinterpret_cast<void*>(&hkUpdateMaterialVars), off);
    g_eyesHook = safetyhook::create_inline(reinterpret_cast<void*>(ifm + kScaleEyes), reinterpret_cast<void*>(&hkScaleEyes), off);
    g_accessHook = safetyhook::create_inline(reinterpret_cast<void*>(matsys + kThreadedAccess), reinterpret_cast<void*>(&hkThreadedAccess), off);
    g_forceHook = safetyhook::create_inline(reinterpret_cast<void*>(matsys + kForceSingle), reinterpret_cast<void*>(&hkForceSingle), off);
    atexit([] {
        ForgetIfTargetUnloaded(g_updateHook);
        ForgetIfTargetUnloaded(g_eyesHook);
        ForgetIfTargetUnloaded(g_accessHook);
        ForgetIfTargetUnloaded(g_forceHook);
    });
    return g_updateHook && g_eyesHook && g_accessHook && g_forceHook;
}

void RefreshMulticoreMaterials(bool on)
{
    g_known.clear();
    Switch(g_updateHook, on);
    Switch(g_eyesHook, on);
    Switch(g_accessHook, on);
    Switch(g_forceHook, on);
}
// -----------------------------------------------------------------------------
