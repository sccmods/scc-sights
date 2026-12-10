// ConvictionSights - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit; Conviction_game.exe
// retail 1.04 and the Ubisoft Connect 2015 build, addresses in comments are retail).
// Field of view, the reticle and weapon accuracy, all configured in ConvictionSights.ini.
//
// [Accuracy] - one accuracy value for every player weapon.
//   The player's shot spread and the HUD reticle size both come from one function:
//     float __thiscall GetCurrentDispersion(weapon) @ 0x53DFBA
//       returns weapon+0xCB0 (smoothed spread angle) when the owner pawn has flag 0x100000 at
//       +0x64 (player-controlled), otherwise 0 - NPC aim does not go through it.
//     Callers: 0x53FA84 and 0x53FE73 (fire: the shot direction is rotated by a random angle in
//       [-spread, +spread] via fptan), 0xDB71BC (HUD: stored at hud+0xB0, the reticle size).
//   The spread itself (weapon+0xCA0) is m_FireDispersionDef from WeaponTuning.ini (min/max/per
//   shot, recovery, precision / crouch modifiers, upgrade overrides at vtable +0x6BC/+0x6C0),
//   accumulated at 0x53E251 and recovered at 0x53E0B0..0x53E24E. The script flag
//   m_bDisableSpread (+0x85C & 0x400) forces it to 0 there.
//   This plugin hooks the entry of 0x53DFBA and multiplies the result by (100 - Accuracy) / 100,
//   so Accuracy = 100 means every bullet goes exactly where the reticle points. Shotgun pellets
//   use their own cone (m_fMinimum/MaximumShellConeAngle), set through the INI hook below.
//
// [Reticle] - the reticle bloom (the HUD call site 0xDB71BC is always redirected to the unscaled
//   original, scaled by the fixed bloom or by the spread scale) and ConvictionCamera.ini [Default]
//   reticle / reticlePos.
//
// [FOV] - ConvictionCamera*.ini FOV keys (base FOV, aim zoom, scope, split screen), plus FOVFactor:
//   an entry hook on the camera mode step 0x5B32D0 (thiscall(camera)) that, after the original
//   wrote camera+0x2C (FOV), scales it while the mode entity (camera+0x28; vt+0xB4 = type, vt+0xB0
//   = mode id) is a gameplay mode (type 2) in kFovModes. View only, not sim input.
//
// INI keys are changed as the game reads the file: a chained hook on FConfigFile::Read (0x43E7B0),
// notes\ini-overrides.md. Values are computed from the RETAIL Conviction.umd values, so the result
// is the same whatever the UMD holds. Hooks on it chain; the last one loaded runs outermost, so its
// values win on a key two hooks set.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <share.h>
#include "scc.h"

using scc::g_log;
using scc::OpenLog;
using scc::Log;
using scc::CheckBytes;
using scc::WriteCode;

namespace {

char g_dir[MAX_PATH];
char g_ini[MAX_PATH];

// Blank or unparsable -> def.
double ReadNum(const char* sec, const char* key, double def) {
    char buf[64];
    GetPrivateProfileStringA(sec, key, "", buf, sizeof(buf), g_ini);
    char* end = nullptr;
    double v = strtod(buf, &end);
    return (!buf[0] || end == buf) ? def : v;
}

const char* BaseName(const char* p) {
    const char* b = p;
    for (const char* q = p; *q; ++q)
        if (*q == '\\' || *q == '/') b = q + 1;
    return b;
}

bool WriteJmp(DWORD at, const void* to) {
    BYTE j[5] = {0xE9};
    *reinterpret_cast<DWORD*>(j + 1) = reinterpret_cast<DWORD>(to) - (at + 5);
    return WriteCode(at, j, 5);
}

// Copies `n` position-independent prologue bytes from `at` and jumps back to at+n.
void* MakeTrampoline(DWORD at, size_t n) {
    auto t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return nullptr;
    memcpy(t, reinterpret_cast<void*>(at), n);
    t[n] = 0xE9;
    *reinterpret_cast<DWORD*>(t + n + 1) = (at + n) - reinterpret_cast<DWORD>(t + n + 5);
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    return t;
}

// =============================================================================================
// Settings
// =============================================================================================
struct Config {
    // [Accuracy]
    double accuracy = 100;      // percent; 0 = retail spread, 100 = none
    double pelletSpread = 0;    // percent of the retail shotgun pellet cone; < 0 = leave
    // [Reticle]
    double reticleBloom = -1;   // < 0 = follow the real spread; else percent of the retail bloom
    double reticleX = -1000;    // -1000 = leave
    double reticleY = -1000;
    int hideReticle = 0;
    // [FOV]
    double baseFov = -1;        // < 0 = leave (retail 90)
    double aimZoom = 0;         // percent of the retail aim zoom; < 0 = leave
    double scopeFov = -1;       // < 0 = leave (retail 65)
    double splitscreenFov = -1; // < 0 = leave (retail 0.7)
    double fovFactor = 1;       // multiplier on the gameplay-mode FOV, live
};
Config g_cfg;

float g_spreadScale = 0.0f;  // multiplier on GetCurrentDispersion
float g_hudScale = 1.0f;     // multiplier on the unscaled value for the reticle (fixed bloom)

// =============================================================================================
// [Accuracy]: GetCurrentDispersion hook
// =============================================================================================
// Addresses: scc::VA(retail 1.04, Ubisoft Connect 2015), 0 on any other build.
const DWORD FN_GetCurrentDispersion = scc::VA(0x0053DFBA, 0x0053E6E9);  // float __thiscall(weapon)
const DWORD CALL_HudDispersion = scc::VA(0x00DB71BC, 0x00DB70D9);       // E8 -> 0x53DFBA in the HUD reticle update
const DWORD kFireCalls[] = {scc::VA(0x0053FA84, 0x00540193),            // E8 -> 0x53DFBA in the two fire paths
                            scc::VA(0x0053FE73, 0x00540582)};

using DispFn = float(__fastcall*)(void* weapon);
DispFn g_origDisp = nullptr;
volatile LONG g_loggedFire = 0, g_loggedHud = 0;

float __fastcall Hook_GetCurrentDispersion(void* weapon) {
    float raw = g_origDisp(weapon);
    float out = raw * g_spreadScale;
    if (raw > 0.0f && InterlockedExchange(&g_loggedFire, 1) == 0)
        Log("First player spread seen: retail %.5f rad -> %.5f rad", raw, out);
    return out;
}

float __fastcall Hook_HudDispersion(void* weapon) {
    float raw = g_origDisp(weapon);
    float out = raw * g_hudScale;
    if (raw > 0.0f && InterlockedExchange(&g_loggedHud, 1) == 0)
        Log("First reticle bloom seen: retail %.5f -> %.5f", raw, out);
    return out;
}

DWORD CallTarget(DWORD site) { return site + 5 + *reinterpret_cast<int*>(site + 1); }

bool g_hudHooked = false;  // the HUD call site goes to Hook_HudDispersion

bool InstallDispersionHooks() {
    // The spread hook is always installed (Accuracy = 0 multiplies by 1, the retail value), so
    // ConvictionReload can change Accuracy while the game runs.
    // The HUD call site is redirected too (ReticleBloom < 0 scales it like the spread, the same
    // value the spread hook would give), so ReticleBloom can change while the game runs.
    bool wantSpread = true;
    // Caller sites must all call the function, so this is the build the addresses come from.
    for (DWORD c : kFireCalls) {
        if (*reinterpret_cast<BYTE*>(c) != 0xE8 || CallTarget(c) != FN_GetCurrentDispersion) {
            Log("Fire call site %08lX does not call %08lX; [Accuracy] disabled", c, FN_GetCurrentDispersion);
            return false;
        }
    }
    bool hudOk = *reinterpret_cast<BYTE*>(CALL_HudDispersion) == 0xE8 &&
                 CallTarget(CALL_HudDispersion) == FN_GetCurrentDispersion;
    if (!hudOk) Log("HUD call site %08lX differs; ReticleBloom is ignored", CALL_HudDispersion);

    BYTE* at = reinterpret_cast<BYTE*>(FN_GetCurrentDispersion);
    if (at[0] == 0xE9) {
        // Another mod hooked it first: chain onto its hook.
        g_origDisp = reinterpret_cast<DispFn>(CallTarget(FN_GetCurrentDispersion));
        Log("GetCurrentDispersion already hooked (-> %p); chaining", (void*)g_origDisp);
    } else {
        // sub esp,20h; push esi; mov esi,ecx | mov eax,[esi+7Ch]; test eax,eax; jz; test [eax+64h],100000h
        if (!CheckBytes(FN_GetCurrentDispersion, "83 EC 20 56 8B F1 8B 46 7C 85 C0 74 1B F7 40 64 00 00 10 00")) {
            Log("GetCurrentDispersion at %08lX has unexpected bytes; [Accuracy] disabled", FN_GetCurrentDispersion);
            return false;
        }
        g_origDisp = reinterpret_cast<DispFn>(MakeTrampoline(FN_GetCurrentDispersion, 6));
        if (!g_origDisp) return false;
    }

    if (wantSpread) {
        if (!WriteJmp(FN_GetCurrentDispersion, &Hook_GetCurrentDispersion)) return false;
        Log("[Accuracy] Accuracy=%.1f%%: player spread x%.3f (fire and reticle)", g_cfg.accuracy, g_spreadScale);
    }
    if (hudOk) {
        DWORD rel = reinterpret_cast<DWORD>(&Hook_HudDispersion) - static_cast<DWORD>(CALL_HudDispersion + 5);
        if (!WriteCode(CALL_HudDispersion + 1, &rel, 4)) return false;
        g_hudHooked = true;
        if (g_cfg.reticleBloom >= 0)
            Log("[Reticle] ReticleBloom=%.1f%%: reticle drawn at x%.3f of the retail bloom", g_cfg.reticleBloom,
                g_hudScale);
    }
    return true;
}

// =============================================================================================
// [FOV] FOVFactor: camera mode step hook
// =============================================================================================
const DWORD FN_CameraStep = scc::VA(0x005B32D0, 0x005B3484);  // void __thiscall(camera)
constexpr DWORD CAM_Mode = 0x28;             // mode entity
constexpr DWORD CAM_Fov = 0x2C;              // float, degrees (16:9 horizontal)
constexpr DWORD VF_ModeId = 0xB0;
constexpr DWORD VF_ModeType = 0xB4;          // 2 = gameplay

// Mode ids (exe id -> name switch 0x5A1A9E) whose FOV is [Default]'s, or a share of it, in the
// retail ConvictionCamera.ini, minus _Zoom/_Scope/_Execute and scripted / close-up modes.
// notes\sights-accuracy-fov.md has the names and how the list was derived.
const unsigned char kFovModes[] = {2,   5,   6,   9,   12,  13,  14,  15,  16,  17,  18,  19,  20,  22,
                                   24,  26,  28,  29,  30,  34,  35,  39,  41,  43,  47,  51,  53,  55,
                                   57,  62,  67,  72,  77,  82,  87,  92,  97,  102, 107, 112, 117, 118,
                                   124, 132, 137, 138, 139, 214, 217, 220, 223, 226, 229};
bool g_fovMode[256];
volatile float g_fovFactor = 1.0f;

using CamStepFn = void(__fastcall*)(void* cam, void* edx);
CamStepFn g_origCamStep = nullptr;
using IntVfFn = int(__fastcall*)(void* self, void* edx);

void ScaleFov(BYTE* cam, float k) {
    __try {
        void* mode = *reinterpret_cast<void**>(cam + CAM_Mode);
        if (!mode) return;
        void** vt = *reinterpret_cast<void***>(mode);
        if (reinterpret_cast<IntVfFn>(vt[VF_ModeType / 4])(mode, nullptr) != 2) return;
        unsigned id = (unsigned)reinterpret_cast<IntVfFn>(vt[VF_ModeId / 4])(mode, nullptr);
        if (id >= 256 || !g_fovMode[id]) return;
        float& fov = *reinterpret_cast<float*>(cam + CAM_Fov);
        float v = fov * k;
        fov = v < 1.0f ? 1.0f : (v > 150.0f ? 150.0f : v);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The original writes camera+0x2C fresh on every step, so scaling it afterwards never compounds.
void __fastcall Hook_CameraStep(void* cam, void* edx) {
    g_origCamStep(cam, edx);
    float k = g_fovFactor;
    if (k != 1.0f && cam) ScaleFov(static_cast<BYTE*>(cam), k);
}

bool InstallFovHook() {
    for (unsigned char id : kFovModes) g_fovMode[id] = true;
    BYTE* at = reinterpret_cast<BYTE*>(FN_CameraStep);
    if (at[0] == 0xE9) {
        g_origCamStep = reinterpret_cast<CamStepFn>(CallTarget(FN_CameraStep));
        Log("Camera step already hooked (-> %p); chaining", (void*)g_origCamStep);
    } else {
        // push ebp; mov ebp,esp; sub esp,1Ch (6 bytes, position independent) | ... call [eax+0B4h]; cmp eax,1
        if (!CheckBytes(FN_CameraStep, "55 8B EC 83 EC 1C 53 8B D9 8B 4B 28 8B 01 FF 90 B4 00 00 00 83 F8 01")) {
            Log("Camera step at %08lX has unexpected bytes; FOVFactor disabled", FN_CameraStep);
            return false;
        }
        g_origCamStep = reinterpret_cast<CamStepFn>(MakeTrampoline(FN_CameraStep, 6));
        if (!g_origCamStep) return false;
    }
    return WriteJmp(FN_CameraStep, &Hook_CameraStep);
}

double ReadFovFactor() {
    double f = ReadNum("FOV", "FOVFactor", 1);
    return f < 0.5 ? 0.5 : (f > 2 ? 2 : f);
}

// =============================================================================================
// INI edits, applied when the game reads the INI (FConfigFile::Read hook)
// =============================================================================================
const DWORD FN_ConfigFileRead = scc::VA(0x0043E7B0, 0x0043F072);  // void __thiscall(FConfigFile*, const char* name, FFileManager*)
const DWORD FN_MapFind = scc::VA(0x0043DD0E, 0x0043E85B);         // FConfigFile* __thiscall(TMap<FString,FConfigFile>*, FString*)
const DWORD VA_GConfig = scc::VA(0x013A0FE0, 0x013A20A0);
const DWORD VA_GConfig2 = scc::VA(0x013A0FE4, 0x013A20A4);
const DWORD VT_ConfigCacheIni = scc::VA(0x00F40534, 0x00F40574);  // TConfigCacheIni<char>
const DWORD FN_GetSectionPrivate = scc::VA(0x0043EFCC, 0x0043F86F);  // its vtable +0x28
const DWORD FN_SetString = scc::VA(0x0043F0B1, 0x0043F954);          // its vtable +0x3C
constexpr DWORD CFG_Files = 0x4;
constexpr DWORD FILE_Dirty = 0x18;
constexpr DWORD PAIR_Size = 0x34;
constexpr DWORD PAIR_Key = 0x4;
constexpr DWORD PAIR_Value = 0x1C;
constexpr DWORD VF_GetSectionPrivate = 0x28;
constexpr DWORD VF_SetString = 0x3C;

// One key to rewrite. For camera keys ("t== v=90", "t== x=0 y=9") `tag` names the number to
// replace inside the current value ('v', 'x', 'y'); 0 = the whole value is the number.
struct Edit {
    const char* file;
    const char* section;
    const char* key;
    char tag;
    double value;
    const char* what;
};

constexpr int kMaxEdits = 64;
Edit g_edits[kMaxEdits];
int g_numEdits = 0;

void Add(const char* file, const char* section, const char* key, char tag, double value, const char* what) {
    if (g_numEdits < kMaxEdits) g_edits[g_numEdits++] = {file, section, key, tag, value, what};
}

// Retail ConvictionCamera.ini sections whose FOV multiplies the [_Zoom] FOV (0.5) while aiming in
// cover, downed, peeking or narrative walk. (The installed UMD sets the first ten to 1.0.)
struct ZoomComp {
    const char* section;
    const char* key;  // "FoV" in Back2Wall_Zoom
    double retail;
};
const ZoomComp kZoomComp[] = {
    {"Downed_zoom", "FOV", 1.8},
    {"Back2Wall_Zoom", "FoV", 1.5},
    {"PeekLeft_Zoom", "FOV", 1.5},
    {"PeekLeftPlus_Zoom", "FOV", 1.33},
    {"PeekRight_Zoom", "FOV", 1.5},
    {"PeekRightPlus_Zoom", "FOV", 1.33},
    {"ExtendedPeekLeft_Zoom", "FOV", 1.33},
    {"ExtendedPeekRight_Zoom", "FOV", 1.33},
    {"Back2WallStandPlus_Zoom", "FOV", 1.33},
    {"Back2WallStand_Zoom", "FOV", 1.5},
    {"NarrativeWalk_Zoom", "FOV", 1.2},
    {"NarrativeGrim_Zoom", "FOV", 1.2},
};
constexpr double kRetailZoom = 0.5;

const char* const kShotguns[] = {"Echelon.GI_Gun_Shotgun_M3", "Echelon.GI_Gun_Shotgun_SPAS12",
                                 "Echelon.GI_Gun_Shotgun500"};

void BuildEdits() {
    const Config& c = g_cfg;
    // [Accuracy] shotgun pellet cones (retail 0.04 / 0.065 rad on all three shotguns).
    if (c.pelletSpread >= 0) {
        for (const char* s : kShotguns) {
            Add("WeaponTuning.ini", s, "m_fMinimumShellConeAngle", 0, 0.04 * c.pelletSpread / 100, "PelletSpread");
            Add("WeaponTuning.ini", s, "m_fMaximumShellConeAngle", 0, 0.065 * c.pelletSpread / 100, "PelletSpread");
        }
    }
    // [FOV]
    if (c.baseFov > 0) {
        Add("ConvictionCamera.ini", "Default", "FOV", 'v', c.baseFov, "BaseFOV");
        Add("ConvictionCameraChase.ini", "Default", "FOV", 'v', c.baseFov, "BaseFOV");
        Add("ConvictionCameraTest.ini", "Default", "FOV", 'v', c.baseFov, "BaseFOV");
        Add("ConvictionCameraCoste.ini", "Default", "FOV", 'v', 70.0 * c.baseFov / 90.0, "BaseFOV");  // retail 70
    }
    if (c.aimZoom >= 0) {
        // z = 0: no zoom anywhere; z = 1: retail. Each mode keeps its retail share of the zoom:
        // effective = 1 - z * (1 - 0.5 * retailComp); comp = effective / (1 - z * 0.5).
        double z = c.aimZoom / 100.0;
        double zoom = 1.0 - z * (1.0 - kRetailZoom);
        if (zoom < 0.05) zoom = 0.05;
        Add("ConvictionCamera.ini", "_Zoom", "FOV", 'v', zoom, "AimZoom");
        for (const ZoomComp& zc : kZoomComp) {
            double eff = 1.0 - z * (1.0 - kRetailZoom * zc.retail);
            Add("ConvictionCamera.ini", zc.section, zc.key, 'v', eff / zoom, "AimZoom");
        }
    }
    if (c.scopeFov > 0) Add("ConvictionCamera.ini", "_Scope", "FOV", 'v', c.scopeFov, "ScopeFOV");
    if (c.splitscreenFov > 0)
        Add("ConvictionCamera.ini", "Echelon.ECamera", "m_splitscreenFOVmultiplier", 0, c.splitscreenFov,
            "SplitscreenFOVMultiplier");
    // [Reticle]
    if (c.hideReticle) Add("ConvictionCamera.ini", "Default", "reticle", 'v', 0, "HideReticle");
    if (c.reticleX > -1000) Add("ConvictionCamera.ini", "Default", "reticlePos", 'x', c.reticleX, "ReticleX");
    if (c.reticleY > -1000) Add("ConvictionCamera.ini", "Default", "reticlePos", 'y', c.reticleY, "ReticleY");
}

struct FakeStr {  // read-only view laid out like FString (0x14 bytes)
    const char* data;
    int num;
    int max;
    int pad0, pad1;
};
static_assert(sizeof(FakeStr) == 0x14, "FString size");

FakeStr Str(const char* s) {
    FakeStr f{};
    f.data = s;
    f.num = f.max = (int)strlen(s) + 1;
    return f;
}

inline void** VT(void* obj) { return *reinterpret_cast<void***>(obj); }

using MapFindFn = void*(__thiscall*)(void* map, FakeStr* key);
using GetSectionFn = BYTE*(__thiscall*)(void* cfg, const char* sec, int force, int isConst, const char* file);
using SetStringFn = void(__thiscall*)(void* cfg, const char* sec, const char* key, const char* val, const char* file);

const char* StrData(BYTE* fstr) {
    const char* d = *reinterpret_cast<const char**>(fstr);
    int num = *reinterpret_cast<int*>(fstr + 4);
    return (num && d) ? d : "";
}

// First value of sec/key (case-insensitive) and the key's exact spelling.
bool CurrentValue(void* cfg, const char* sec, const char* key, const char* file, char* val, size_t valSize,
                  char* exactKey, size_t keySize) {
    val[0] = 0;
    strncpy_s(exactKey, keySize, key, _TRUNCATE);
    BYTE* map = reinterpret_cast<GetSectionFn>(VT(cfg)[VF_GetSectionPrivate / 4])(cfg, sec, 0, 1, file);
    if (!map) return false;
    BYTE* pairs = *reinterpret_cast<BYTE**>(map);
    int num = *reinterpret_cast<int*>(map + 4);
    for (int i = 0; i < num; ++i) {
        BYTE* pr = pairs + i * PAIR_Size;
        if (_stricmp(StrData(pr + PAIR_Key), key)) continue;
        strncpy_s(val, valSize, StrData(pr + PAIR_Value), _TRUNCATE);
        strncpy_s(exactKey, keySize, StrData(pr + PAIR_Key), _TRUNCATE);
        return true;
    }
    return false;
}

void FormatNum(char* out, size_t n, double v) {
    snprintf(out, n, "%.4f", v);
    // trim trailing zeros: 90.0000 -> 90, 0.5000 -> 0.5
    char* dot = strchr(out, '.');
    if (!dot) return;
    char* e = out + strlen(out) - 1;
    while (e > dot && *e == '0') *e-- = 0;
    if (e == dot) *e = 0;
}

// Replace the number after "<tag>=" in `cur` (camera syntax); build "t==\tv=N" if it is missing.
void ComposeValue(const Edit& e, const char* cur, char* out, size_t n) {
    char num[32];
    FormatNum(num, sizeof(num), e.value);
    if (!e.tag) {
        snprintf(out, n, "%s", num);
        return;
    }
    char pat[3] = {e.tag, '=', 0};
    const char* p = nullptr;
    for (const char* s = cur; (s = strstr(s, pat)) != nullptr; ++s) {
        // the tag must start a token ("t==" must not match "v=")
        if (s == cur || s[-1] == ' ' || s[-1] == '\t') {
            p = s;
            break;
        }
    }
    if (!p) {
        if (e.tag == 'v') snprintf(out, n, "t==\tv=%s", num);
        else snprintf(out, n, "%s\t%c=%s", cur[0] ? cur : "t==", e.tag, num);
        return;
    }
    const char* numStart = p + 2;
    const char* numEnd = numStart;
    while (*numEnd && *numEnd != ' ' && *numEnd != '\t') ++numEnd;
    snprintf(out, n, "%.*s%s%s", (int)(numStart - cur), cur, num, numEnd);
}

void* OwningCache(void* file, const char* name) {
    const DWORD globals[2] = {VA_GConfig, VA_GConfig2};
    for (DWORD g : globals) {
        void* cfg = *reinterpret_cast<void**>(g);
        if (!cfg || *reinterpret_cast<DWORD*>(cfg) != VT_ConfigCacheIni) continue;
        FakeStr key = Str(name);
        void* found = reinterpret_cast<MapFindFn>(FN_MapFind)(static_cast<BYTE*>(cfg) + CFG_Files, &key);
        if (found == file) return cfg;
    }
    return nullptr;
}

void ApplyEdits(void* file, const char* name) {
    const char* base = BaseName(name);
    void* cfg = nullptr;
    bool looked = false;
    int& dirty = *reinterpret_cast<int*>(static_cast<BYTE*>(file) + FILE_Dirty);
    int wasDirty = dirty;
    for (int i = 0; i < g_numEdits; ++i) {
        const Edit& e = g_edits[i];
        if (_stricmp(base, e.file)) continue;
        if (!looked) {
            looked = true;
            cfg = OwningCache(file, name);
            if (!cfg) Log("%s loaded, but no config cache owns it under that name; edits not applied", name);
        }
        if (!cfg) return;
        char cur[256], key[64], val[256];
        bool had = CurrentValue(cfg, e.section, e.key, name, cur, sizeof(cur), key, sizeof(key));
        if (!had && e.tag) {
            // A camera key the file doesn't define would change inheritance; skip it.
            Log("%s [%s] %s not present; %s skipped", e.file, e.section, e.key, e.what);
            continue;
        }
        ComposeValue(e, cur, val, sizeof(val));
        reinterpret_cast<SetStringFn>(VT(cfg)[VF_SetString / 4])(cfg, e.section, key, val, name);
        Log("%s [%s] %s=%s (was %s) <- %s", e.file, e.section, key, val, had ? cur : "<unset>", e.what);
    }
    dirty = wasDirty;  // never write the merged INI back to disk
}

using ReadFn = void(__fastcall*)(void* file, void* edx, const char* name, void* fm);
ReadFn g_origRead;
volatile LONG g_depth = 0;

void __fastcall Hook_Read(void* file, void* edx, const char* name, void* fm) {
    g_origRead(file, edx, name, fm);
    if (!name) return;
    if (InterlockedIncrement(&g_depth) == 1) {
        __try {
            ApplyEdits(file, name);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("%s: applying edits faulted (code %08lX)", name, GetExceptionCode());
        }
    }
    InterlockedDecrement(&g_depth);
}

bool InstallReadHook() {
    BYTE* at = reinterpret_cast<BYTE*>(FN_ConfigFileRead);
    if (at[0] == 0xE9) {
        DWORD prev = CallTarget(FN_ConfigFileRead);
        g_origRead = reinterpret_cast<ReadFn>(prev);
        Log("FConfigFile::Read already hooked (-> %08lX); chaining", prev);
    } else {
        // push ebp; lea ebp,[esp-70h]  (5 bytes, position independent)
        if (!CheckBytes(FN_ConfigFileRead, "55 8D 6C 24 90 81 EC 94 00 00 00 53 89 4D 68 E8")) {
            Log("FConfigFile::Read at %08lX has unexpected bytes", FN_ConfigFileRead);
            return false;
        }
        g_origRead = reinterpret_cast<ReadFn>(MakeTrampoline(FN_ConfigFileRead, 5));
        if (!g_origRead) return false;
    }
    return WriteJmp(FN_ConfigFileRead, &Hook_Read);
}

bool CheckConfigCode() {
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_ConfigCacheIni);
    __try {
        if (vt[VF_GetSectionPrivate / 4] != FN_GetSectionPrivate || vt[VF_SetString / 4] != FN_SetString) return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (scc::UbiLayout())
        return CheckBytes(FN_MapFind, "53 56 8B D9 8B 73") &&
               CheckBytes(scc::VA(0, 0x0043F48F), "8D 7E 04 50 8B CF E8 C1 F3 FF FF") &&  // Find: map at cache+4, MapFind
               CheckBytes(scc::VA(0, 0x0043F537), "E8 36 FB FF FF") &&                     // Find calls Read
               CheckBytes(scc::VA(0, 0x0043F2FD), "C2 08 00") &&                           // Read: ret 8
               CheckBytes(scc::VA(0, 0x00445E0C), "A3 A0 20 3A 01");                       // GConfig store
    return CheckBytes(FN_MapFind, "53 56 8B D9 8B 73") &&
           CheckBytes(0x0043EBEC, "8D 7E 04 50 8B CF E8 17 F1 FF FF") &&  // Find: map at cache+4, MapFind
           CheckBytes(0x0043EC94, "E8 17 FB FF FF") &&                     // Find calls Read
           CheckBytes(0x0043EA3B, "C2 08 00") &&                           // Read: ret 8
           CheckBytes(0x0044552D, "A3 E0 0F 3A 01");                       // GConfig store
}

double ReadAccuracy() {
    double a = ReadNum("Accuracy", "Accuracy", 50);
    if (a > 100) a = 100;
    if (a < -900) a = -900;
    return a;
}

// ReticleBloom: < 0 = follow the real spread, else 0..500 % of the retail bloom.
double ReadBloom() {
    double b = ReadNum("Reticle", "ReticleBloom", -1);
    return b > 500 ? 500 : b;
}

void UpdateScales() {
    g_spreadScale = (float)((100.0 - g_cfg.accuracy) / 100.0);
    g_hudScale = g_cfg.reticleBloom >= 0 ? (float)(g_cfg.reticleBloom / 100.0) : g_spreadScale;
}

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionSights.ini", g_dir);
    Config& c = g_cfg;
    c.accuracy = ReadAccuracy();
    c.pelletSpread = ReadNum("Accuracy", "PelletSpread", 40);
    if (c.pelletSpread > 1000) c.pelletSpread = 1000;
    c.reticleBloom = ReadBloom();
    // blank = leave (-1000); a number is kept inside the screen area the camera INI allows
    c.reticleX = ReadNum("Reticle", "ReticleX", -1000);
    if (c.reticleX > -1000) c.reticleX = c.reticleX < -80 ? -80 : c.reticleX > 80 ? 80 : c.reticleX;
    c.reticleY = ReadNum("Reticle", "ReticleY", -1000);
    if (c.reticleY > -1000) c.reticleY = c.reticleY < -45 ? -45 : c.reticleY > 45 ? 45 : c.reticleY;
    c.hideReticle = (int)ReadNum("Reticle", "HideReticle", 0);
    c.baseFov = ReadNum("FOV", "BaseFOV", -1);
    if (c.baseFov > 170) c.baseFov = 170;
    c.aimZoom = ReadNum("FOV", "AimZoom", 0);
    if (c.aimZoom > 200) c.aimZoom = 200;
    c.scopeFov = ReadNum("FOV", "ScopeFOV", -1);
    if (c.scopeFov > 170) c.scopeFov = 170;
    c.splitscreenFov = ReadNum("FOV", "SplitscreenFOVMultiplier", -1);
    if (c.splitscreenFov > 3) c.splitscreenFov = 3;
    c.fovFactor = ReadFovFactor();
    g_fovFactor = (float)c.fovFactor;

    UpdateScales();
    BuildEdits();
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// Only Accuracy, ReticleBloom and FOVFactor can change: the INI edits (PelletSpread, the other [FOV]
// and reticle keys) go into the game's INIs when it reads them, once at startup.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    g_cfg.accuracy = ReadAccuracy();
    g_cfg.reticleBloom = ReadBloom();
    g_cfg.fovFactor = ReadFovFactor();
    g_fovFactor = (float)g_cfg.fovFactor;
    UpdateScales();
    Log("Settings reloaded (Conviction.Sync): Accuracy=%.1f%% (player spread x%.3f) ReticleBloom=%.1f (x%.3f) "
        "FOVFactor=%.2f",
        g_cfg.accuracy, g_spreadScale, g_cfg.reticleBloom, g_hudScale, g_cfg.fovFactor);
    double pellet = ReadNum("Accuracy", "PelletSpread", 40);
    if (pellet != g_cfg.pelletSpread)
        Log("PelletSpread=%.1f differs from the startup value %.1f; it takes effect after a restart", pellet,
            g_cfg.pelletSpread);
    if (!g_hudHooked && g_cfg.reticleBloom >= 0)
        Log("ReticleBloom=%.1f is ignored (the HUD call site was not redirected)", g_cfg.reticleBloom);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (ReadNum("MAIN", "Log", 1) != 0) {
        g_log = OpenLog(g_dir, "ConvictionSights");
    }
    Log("ConvictionSights loaded");

    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Not Conviction_game.exe at 0x400000; nothing installed");
        return TRUE;
    }
    if (scc::GameBuild() == scc::BUILD_UNKNOWN) {
        Log("Conviction_game.exe build not known (neither retail 1.04 nor Ubisoft Connect 2015); nothing installed");
        return TRUE;
    }
    Log("Game build: %s", scc::BuildName(scc::GameBuild()));

    if (!InstallDispersionHooks()) Log("Dispersion hooks not installed");
    // Always installed (factor 1 changes nothing), so FOVFactor applies live.
    if (InstallFovHook()) Log("[FOV] camera step hooked; FOVFactor=%.2f", g_cfg.fovFactor);

    if (g_numEdits) {
        for (int i = 0; i < g_numEdits; ++i) {
            const Edit& e = g_edits[i];
            char num[32];
            FormatNum(num, sizeof(num), e.value);
            if (e.tag) Log("INI edit: %s -> %s [%s] %s %c=%s", e.what, e.file, e.section, e.key, e.tag, num);
            else Log("INI edit: %s -> %s [%s] %s=%s", e.what, e.file, e.section, e.key, num);
        }
        if (!CheckConfigCode()) Log("Unexpected config code in Conviction_game.exe; INI edits disabled");
        else Log(InstallReadHook() ? "Hook installed on FConfigFile::Read" : "Hook install failed; INI edits disabled");
    } else {
        Log("No INI edits configured");
    }
    return TRUE;
}
