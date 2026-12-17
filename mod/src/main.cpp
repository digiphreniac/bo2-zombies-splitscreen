// t6mod: proxy XINPUT1_3.dll for t6zm.exe.
//
// Load order: Windows loads this DLL (the exe imports XINPUT1_3 ordinals 2/3/4) before Steam's own startup code
// has unpacked the game, so the game's code is not there yet in DllMain. The mod does not touch that step: it waits
// for it. We hook three kernel32 import slots the real
// entry point uses immediately (__security_init_cookie -> GetSystemTimeAsFileTime is the first call
// after the unpacking). The first hook call that sees the unpacked entry bytes at T6_ENTRY_VA restores
// the slots, checks the build hash, installs the crash handler, applies patches and starts the guard.
#include "common.h"
#include "patch.h"
#include "patches_gen.h"
#include <string.h>

#ifndef T6MOD_VERSION
#define T6MOD_VERSION "0.2.1"
#endif

// The game version the address tables in this build were made for (patches.json, the *_gen.h files).
#define T6MOD_GAME_BUILD "Steam build 26246213, 10 December 2026"

// ---------------- entry hooks ----------------
struct EntryHook { const char* func; void* hook; void* orig; void** slot; };
static void WINAPI H_GetSystemTimeAsFileTime(LPFILETIME);
static void WINAPI H_GetStartupInfoW(LPSTARTUPINFOW);
static LPSTR WINAPI H_GetCommandLineA(void);
static EntryHook s_eh[] = {
    {"GetSystemTimeAsFileTime", (void*)H_GetSystemTimeAsFileTime, nullptr, nullptr},
    {"GetStartupInfoW", (void*)H_GetStartupInfoW, nullptr, nullptr},
    {"GetCommandLineA", (void*)H_GetCommandLineA, nullptr, nullptr},
};
static volatile LONG s_started = 0;
static CRITICAL_SECTION s_ehLock;      // the entry hooks' slots: ModStart restores them, EntryWatch re-installs them
static volatile LONG s_ehNotes = 0;

static void ModStart(const char* via) {
    EnterCriticalSection(&s_ehLock);
    for (auto& e : s_eh) Iat_Restore(e.slot, e.orig);
    LeaveCriticalSection(&s_ehLock);
    Log("game code ready; taking over via %s (main thread %lu)", via, GetCurrentThreadId());

    uint64_t h = Fnv1a64((void*)T6_TEXT_VA, T6_TEXT_SIZE);
    bool known = (h == T6_TEXT_FNV1A64);
    Log(".text fnv1a64 = %016llX (expected %016llX): %s", (unsigned long long)h,
        (unsigned long long)T6_TEXT_FNV1A64, known ? "known build" : "UNKNOWN BUILD");

    Crash_Install();
    if (!known && !g_cfg.allowUnknownBuild) {
        Log("refusing to patch an unknown build (set allow_unknown_build=1 only if you know why)");
        return;
    }
    Reloc_Apply();       // before the patch table: it verifies .text fields against the original bytes
    Pads_Init();
    { void XInput_HookGame(); XInput_HookGame(); }
    Lc_Init();
    Scripts_Init();
    Patches_ApplyAll();
    Guard_Start();
    Pads_StartOverlay();
}

static bool EntryUnpacked() {
    return Mem_Readable((void*)T6_ENTRY_VA, sizeof(T6_ENTRY_BYTES)) &&
           memcmp((void*)T6_ENTRY_VA, T6_ENTRY_BYTES, sizeof(T6_ENTRY_BYTES)) == 0;
}

static void TryStart(const char* via) {
    if (s_started) return;
    if (!EntryUnpacked()) {         // Steam's startup code has not unpacked the game yet
        if (InterlockedIncrement(&s_ehNotes) <= 6) {   // the first few, for the log: what the entry point looks like
            MEMORY_BASIC_INFORMATION mbi;
            memset(&mbi, 0, sizeof(mbi));
            VirtualQuery((void*)T6_ENTRY_VA, &mbi, sizeof(mbi));
            unsigned char b[sizeof(T6_ENTRY_BYTES)] = {0};
            if (Mem_Readable((void*)T6_ENTRY_VA, sizeof(b))) memcpy(b, (void*)T6_ENTRY_VA, sizeof(b));
            Log("entry hook %s called, game code not ready yet (state %lX protect %lX, bytes %02X %02X %02X %02X %02X %02X)",
                via, mbi.State, mbi.Protect, b[0], b[1], b[2], b[3], b[4], b[5]);
        }
        return;
    }
    if (InterlockedExchange(&s_started, 1) == 0) ModStart(via);
}

// Until the mod has started: put an entry hook back if something replaced it after DllMain (seen as "mod loads, no
// split-screen" under Proton), and say so in the log if the game code is ready but no hook was ever called.
static DWORD WINAPI EntryWatch(void*) {
    DWORD t0 = GetTickCount(), ready = 0;
    int notes = 0;
    bool said = false, saidBuild = false;
    while (!s_started && GetTickCount() - t0 < 120000) {
        EnterCriticalSection(&s_ehLock);
        if (!s_started) {
            for (auto& e : s_eh) {
                if (!e.slot || !e.orig) continue;
                void* cur = *e.slot;
                if (cur == e.hook) continue;
                bool ok = Iat_Set(e.slot, e.hook);
                if (ok) e.orig = cur;
                if (notes++ < 12) Log("entry hook %s was replaced (slot held %p): %s", e.func, cur, ok ? "installed again" : "could NOT be installed again");
            }
        }
        LeaveCriticalSection(&s_ehLock);
        if (!said && !s_started && EntryUnpacked()) {
            if (!ready) ready = GetTickCount();
            else if (GetTickCount() - ready > 3000) {
                Log("game code is ready but no entry hook was called: mod inactive (no split-screen)");
                said = true;
            }
        }
        if (!saidBuild && !s_started && GetTickCount() - t0 > 20000) {
            Log("the mod has not started: this is not the game version it was made for (" T6MOD_GAME_BUILD
                "). The game runs without split-screen. Update the game in Steam, or use a mod release made for your game version.");
            saidBuild = true;
        }
        Sleep(1);
    }
    return 0;
}

static void WINAPI H_GetSystemTimeAsFileTime(LPFILETIME ft) {
    TryStart("GetSystemTimeAsFileTime");
    ((void (WINAPI*)(LPFILETIME))s_eh[0].orig)(ft);
}
static void WINAPI H_GetStartupInfoW(LPSTARTUPINFOW si) {
    TryStart("GetStartupInfoW");
    ((void (WINAPI*)(LPSTARTUPINFOW))s_eh[1].orig)(si);
}
static LPSTR WINAPI H_GetCommandLineA(void) {
    TryStart("GetCommandLineA");
    return ((LPSTR (WINAPI*)(void))s_eh[2].orig)();
}

// ---------------- XInput forwarding ----------------
static HMODULE s_real = nullptr;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK LoadReal(PINIT_ONCE, void*, void**) {
    char sys[MAX_PATH], path[MAX_PATH];
    GetSystemDirectoryA(sys, MAX_PATH);   // SysWOW64 for this 32-bit process (WOW64 redirection)
    const char* names[] = {"xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll"};
    for (const char* n : names) {
        lstrcpyA(path, sys);
        lstrcatA(path, "\\");
        lstrcatA(path, n);
        s_real = LoadLibraryA(path);
        if (s_real) { Log("forwarding XInput to %s", path); break; }
    }
    if (!s_real) Log("no system XInput DLL found; controllers will report not connected");
    return TRUE;
}

static FARPROC Real(const char* name) {
    InitOnceExecuteOnce(&s_once, LoadReal, nullptr, nullptr);
    return s_real ? GetProcAddress(s_real, name) : nullptr;
}

#include <stdio.h>
#define ERR_NC 1167 /* ERROR_DEVICE_NOT_CONNECTED */
// The DLL's exports for the three functions the game imports are plain forwarders to the system XInput. Other
// programs patch these exports in place (Steam's overlay and Steam Input do, to supply their own controllers,
// and may answer without running the code behind them): with the mod's player-slot logic behind the exports it
// was skipped whenever that happened (player 1's slot read whatever is on port 0, a controller that pressed A
// first did not become player 1, ...). The slot logic is in the Proxy_ functions below: the game's import table
// is pointed at those (XInput_HookGame), and they read the controllers through these exports, so what such a
// program supplies still arrives.
extern "C" {
__attribute__((noinline)) DWORD WINAPI Export_XInputGetState(DWORD i, void* s) {
    static FARPROC f = Real("XInputGetState");
    return f ? ((DWORD (WINAPI*)(DWORD, void*))f)(i, s) : ERR_NC;
}
__attribute__((noinline)) DWORD WINAPI Export_XInputSetState(DWORD i, void* v) {
    static FARPROC f = Real("XInputSetState");
    return f ? ((DWORD (WINAPI*)(DWORD, void*))f)(i, v) : ERR_NC;
}
__attribute__((noinline)) DWORD WINAPI Export_XInputGetCapabilities(DWORD i, DWORD fl, void* c) {
    static FARPROC f = Real("XInputGetCapabilities");
    return f ? ((DWORD (WINAPI*)(DWORD, DWORD, void*))f)(i, fl, c) : ERR_NC;
}
DWORD WINAPI Proxy_XInputGetState(DWORD i, void* s);
DWORD WINAPI Proxy_XInputSetState(DWORD i, void* v);
DWORD WINAPI Proxy_XInputGetCapabilities(DWORD i, DWORD fl, void* c);
}
// the game imports XInput by ordinal: 2 GetState, 3 SetState, 4 GetCapabilities
void XInput_HookGame() {
    unsigned char* base = (unsigned char*)GetModuleHandleA(nullptr);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int done = 0;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); dd.VirtualAddress && d->Name; d++) {
        if (_strnicmp((const char*)(base + d->Name), "xinput", 6)) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            void* to = nullptr;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                DWORD o = IMAGE_ORDINAL(names->u1.Ordinal);
                to = o == 2 ? (void*)Proxy_XInputGetState : o == 3 ? (void*)Proxy_XInputSetState : o == 4 ? (void*)Proxy_XInputGetCapabilities : nullptr;
            } else {
                const char* fn = ((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name;
                to = !strcmp(fn, "XInputGetState") ? (void*)Proxy_XInputGetState : !strcmp(fn, "XInputSetState") ? (void*)Proxy_XInputSetState
                   : !strcmp(fn, "XInputGetCapabilities") ? (void*)Proxy_XInputGetCapabilities : nullptr;
            }
            if (to && Iat_Set((void**)&iat->u1.Function, to)) done++;
        }
    }
    const unsigned char* b = (const unsigned char*)Export_XInputGetState;
    Log("pads: the game's %d controller calls go to the mod directly%s", done,
        (b[0] == 0xE9 || b[0] == 0xE8 || b[0] == 0xFF) ? " (another program, e.g. Steam's overlay, has patched the DLL's exports)" : "");
}
extern "C" DWORD WINAPI Proxy_XInputGetState(DWORD i, void* s);
extern "C" DWORD WINAPI Proxy_XInputGetState(DWORD i, void* s);
// pad_probe=1 (debug, e.g. Steam Input): every few seconds log what each loaded XInput DLL reports for pads
// 0-3 and the first bytes of its XInputGetState (a jump there means something, e.g. Steam's overlay, hooked it)
extern "C" void XInput_Probe(void) {
    static int on = -1;
    static DWORD last = 0;
    if (on < 0) on = Config_Int("pad_probe", 0);
    if (!on || GetTickCount() - last < 3000) return;
    last = GetTickCount();
    struct { const char* name; FARPROC f; } src[8];
    int n = 0;
    src[n].name = "mod export"; src[n++].f = (FARPROC)Proxy_XInputGetState;
    const char* dlls[] = {"xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll", "xinputuap.dll"};
    for (const char* d : dlls) {
        HMODULE h = GetModuleHandleA(d);
        if (!h) continue;
        char p[MAX_PATH];
        GetModuleFileNameA(h, p, MAX_PATH);
        src[n].name = d; src[n++].f = GetProcAddress(h, "XInputGetState");
        Log("probe: %s loaded from %s", d, p);
    }
    if (s_real) { src[n].name = "forward target"; src[n++].f = GetProcAddress(s_real, "XInputGetState"); }
    // the game's own import of XInputGetState (an import-table hook would show up here)
    {
        unsigned char* base = (unsigned char*)GetModuleHandleA(nullptr);
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
        IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); dd.VirtualAddress && d->Name; d++) {
            const char* dn = (const char*)(base + d->Name);
            if (_strnicmp(dn, "xinput", 6)) continue;
            IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
            IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
            for (; names->u1.AddressOfData; names++, iat++) {
                char fn[64];
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) _snprintf(fn, sizeof(fn), "#%lu", (unsigned long)IMAGE_ORDINAL(names->u1.Ordinal));
                else _snprintf(fn, sizeof(fn), "%s", ((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name);
                Log("probe: game imports %s!%s -> %p", dn, fn, (void*)iat->u1.Function);
                if ((!strcmp(fn, "XInputGetState") || !strcmp(fn, "#2")) && n < 8) { src[n].name = "game import"; src[n++].f = (FARPROC)iat->u1.Function; }
            }
        }
    }
    for (int k = 0; k < n; k++) {
        if (!src[k].f) continue;
        const unsigned char* b = (const unsigned char*)src[k].f;
        char line[256];
        int o = _snprintf(line, sizeof(line), "probe: %-14s %p [%02X %02X %02X %02X %02X]", src[k].name, b, b[0], b[1], b[2], b[3], b[4]);
        for (DWORD i = 0; i < 4; i++) {
            unsigned char st[16] = {};
            DWORD r = ((DWORD (WINAPI*)(DWORD, void*))src[k].f)(i, st);
            o += _snprintf(line + o, sizeof(line) - o, "  pad%lu=%s", i, r == 0 ? "ok" : r == ERR_NC ? "none" : "err");
            if (r == 0) o += _snprintf(line + o, sizeof(line) - o, "(b%04X)", *(unsigned short*)(st + 4));
        }
        Log("%s", line);
    }
}
// pad_shift=k (t6mod.ini): player slot i reads physical controller i - k, so with k = 1 player 1 has keyboard and
// mouse only and the first controller drives player 2. Slots below k read as unplugged. Applies to every XInput
// call that takes a controller index (the game's own pad 0 read and the mod's pads 1-3 both pass slot numbers).
static int PadShift() {
    static int v = -1;
    if (v < 0) { v = Config_Int("pad_shift", 0); if (v < 0 || v > 3) v = 0; if (v) Log("pads: pad_shift=%d (slot i = controller i-%d)", v, v); }
    return v;
}
// pad_claim=1 (default): as on a console, player slots go to controllers in the order they first press A or
// START, whatever XInput port Windows gave them. Leftover virtual pads (a streaming host's, DS4Windows')
// that never press anything can't take player 1. A slot with no controller reads as unplugged. A slot whose
// controller is gone for 3 s is freed; pressing A again claims the lowest free slot. With pad_shift=k the claims
// start at player k+1 (player 1 = keyboard and mouse, the first controller to press A is player 2).
static int PadClaim() {
    static int v = -1;
    if (v < 0) { v = Config_Int("pad_claim", 1); Log("pads: pad_claim=%d%s", v, v ? " (first controller to press A/START is player 1)" : ""); }
    return v;
}
static volatile int s_slotPhys[4] = {-1, -1, -1, -1};   // player slot -> XInput port
static DWORD s_slotLost[4];                               // when the slot's controller was first seen gone (0 = present)
static DWORD s_physNextProbe[4];
static WORD s_physLast[4];
static DWORD RealGetState(DWORD i, void* s) { return Export_XInputGetState(i, s); }
static void NoteSlot(int slot, bool ok) {
    if (slot < 0 || slot > 3 || s_slotPhys[slot] < 0) return;
    if (ok) { s_slotLost[slot] = 0; return; }
    DWORD now = GetTickCount();
    if (!s_slotLost[slot]) { s_slotLost[slot] = now ? now : 1; return; }
    if (now - s_slotLost[slot] > 3000) {
        Log("pads: player %d's controller (port %d) is gone: slot freed", slot + 1, s_slotPhys[slot]);
        s_slotPhys[slot] = -1;
        s_slotLost[slot] = 0;
    }
}
// pads.cpp, once per frame before any pad is read: unclaimed controllers that press A or START claim the lowest
// free slot below `slots`. Returns the slots claimed now (their press reaches the game in the same frame).
extern "C" unsigned XInput_ClaimScan(int slots) {
    if (!PadClaim()) return 0;
    if (slots > 4) slots = 4;
    DWORD now = GetTickCount();
    unsigned got = 0;
    for (int phys = 0; phys < 4; phys++) {
        bool owned = false;
        for (int k = 0; k < 4; k++) owned |= s_slotPhys[k] == phys;
        if (owned) { s_physLast[phys] = 0xFFFF; continue; }   // a release is needed before it can claim again
        if (now < s_physNextProbe[phys]) continue;
        unsigned char st[16] = {};
        if (RealGetState(phys, st) != 0) { s_physNextProbe[phys] = now + 1000; s_physLast[phys] = 0; continue; }
        WORD b = *(WORD*)(st + 4), e = b & ~s_physLast[phys];
        s_physLast[phys] = b;
        if (!(e & 0x1010)) continue;
        for (int k = PadShift(); k < slots; k++) {
            if (s_slotPhys[k] >= 0) continue;
            s_slotPhys[k] = phys;
            s_slotLost[k] = 0;
            got |= 1u << k;
            Log("pads: controller on port %d pressed %s: player %d", phys, (e & 0x1000) ? "A" : "START", k + 1);
            break;
        }
    }
    return got;
}
// XInput port of player slot k, -1 = none (t6mod_pads)
extern "C" int XInput_SlotPort(int k) {
    if (k < 0 || k > 3) return -1;
    if (!PadClaim()) return k - PadShift();
    return s_slotPhys[k];
}
static bool Port(DWORD& i) {
    if (PadClaim()) {
        if (i > 3 || s_slotPhys[i] < 0) return false;
        i = (DWORD)s_slotPhys[i];
        return true;
    }
    int p = (int)i - PadShift();
    if (p < 0) return false;
    i = (DWORD)p;
    return true;
}
// test hook (player 1 has no fake pad otherwise): while no controller has claimed slot 0, fake_p1_buttons makes
// slot 0 a connected controller that presses those buttons for 200 ms every fake_p1_every_ms from fake_p1_from_ms
// after the first read; bit 0x10000 = right trigger (fire), 0x20000 = left trigger (aim).
static bool FakeP1(DWORD slot, void* s) {
    static int btn = -1, every, from;
    static DWORD t0;
    if (btn < 0) { btn = Config_Int("fake_p1_buttons", 0); every = Config_Int("fake_p1_every_ms", 0); from = Config_Int("fake_p1_from_ms", 0); t0 = GetTickCount(); }
    if (slot != 0 || !btn || every <= 0 || (PadClaim() && s_slotPhys[0] >= 0)) return false;
    if (s) {
        unsigned char* st = (unsigned char*)s;
        memset(st, 0, 16);
        DWORD t = GetTickCount() - t0;
        *(DWORD*)st = t / 16;   // packet number
        if (t >= (DWORD)from && (t - from) % (DWORD)every < 200) {
            *(WORD*)(st + 4) = (WORD)btn;
            if (btn & 0x10000) st[7] = 255;
            if (btn & 0x20000) st[6] = 255;
        }
        // fake_p1_pressN_buttons / _at_ms (N = 1..16): one-off 200 ms presses (pause, then pick a menu item)
        static int pb[17], pa[17], loaded;
        if (!loaded) { loaded = 1; for (int n = 1; n <= 16; n++) { char k[40]; _snprintf(k, sizeof(k), "fake_p1_press%d_buttons", n); pb[n] = Config_Int(k, 0);
                                                                  _snprintf(k, sizeof(k), "fake_p1_press%d_at_ms", n); pa[n] = Config_Int(k, 0); } }
        for (int n = 1; n <= 16; n++) if (pb[n] && t >= (DWORD)pa[n] && t < (DWORD)pa[n] + 200) *(WORD*)(st + 4) |= (WORD)pb[n];
    }
    return true;
}
extern "C" {
DWORD WINAPI Proxy_XInputGetState(DWORD i, void* s) {
    DWORD slot = i;
    if (FakeP1(slot, s)) return 0;
    if (!Port(i)) return ERR_NC;
    DWORD r = RealGetState(i, s);
    if (PadClaim()) NoteSlot((int)slot, r == 0);
    return r;
}
// Vibration. Inside a player's context the game says "pad 0" and means that player's controller.
static WORD s_rumble[4][2];
DWORD WINAPI Proxy_XInputSetState(DWORD i, void* v) {
    if (i == 0 && Ctx_Current() != 0) i = (DWORD)Ctx_PadSlot();
    if (i < 4 && v) {
        WORD l = ((WORD*)v)[0], r = ((WORD*)v)[1];
        s_rumble[i][0] = l; s_rumble[i][1] = r;
    }
    if (!Port(i)) return ERR_NC;
    return Export_XInputSetState(i, v);
}
// a player left: stop that controller's motors
void XInput_StopRumble(int slot) {
    if (slot < 0 || slot > 3 || !(s_rumble[slot][0] | s_rumble[slot][1])) return;
    WORD z[2] = {0, 0};
    DWORD i = (DWORD)slot;
    s_rumble[slot][0] = s_rumble[slot][1] = 0;
    if (Port(i)) Export_XInputSetState(i, z);
}
DWORD WINAPI Proxy_XInputGetCapabilities(DWORD i, DWORD fl, void* c) {
    if (FakeP1(i, nullptr)) {   // a wired gamepad
        if (c) { memset(c, 0, 20); ((unsigned char*)c)[0] = 1; ((unsigned char*)c)[1] = 1; }
        return 0;
    }
    if (!Port(i)) return ERR_NC;
    return Export_XInputGetCapabilities(i, fl, c);
}
void WINAPI Proxy_XInputEnable(BOOL e) {
    static FARPROC f = Real("XInputEnable");
    if (f) ((void (WINAPI*)(BOOL))f)(e);
}
DWORD WINAPI Proxy_XInputGetDSoundAudioDeviceGuids(DWORD i, GUID* r, GUID* c) {
    static FARPROC f = Real("XInputGetDSoundAudioDeviceGuids");
    return f ? ((DWORD (WINAPI*)(DWORD, GUID*, GUID*))f)(i, r, c) : ERR_NC;
}
DWORD WINAPI Proxy_XInputGetBatteryInformation(DWORD i, BYTE t, void* b) {
    static FARPROC f = Real("XInputGetBatteryInformation");
    return f ? ((DWORD (WINAPI*)(DWORD, BYTE, void*))f)(i, t, b) : ERR_NC;
}
DWORD WINAPI Proxy_XInputGetKeystroke(DWORD i, DWORD r, void* k) {
    static FARPROC f = Real("XInputGetKeystroke");
    return f ? ((DWORD (WINAPI*)(DWORD, DWORD, void*))f)(i, r, k) : ERR_NC;
}
DWORD WINAPI Proxy_XInputGetStateEx(DWORD i, void* s) {           // ordinal 100
    static FARPROC f = Real((const char*)100);
    if (!Port(i)) return ERR_NC;
    return f ? ((DWORD (WINAPI*)(DWORD, void*))f)(i, s) : ERR_NC;
}
DWORD WINAPI Proxy_XInputWaitForGuideButton(DWORD i, DWORD fl, void* l) {   // ordinal 101
    static FARPROC f = Real((const char*)101);
    return f ? ((DWORD (WINAPI*)(DWORD, DWORD, void*))f)(i, fl, l) : ERR_NC;
}
DWORD WINAPI Proxy_XInputCancelGuideButtonWait(DWORD i) {          // ordinal 102
    static FARPROC f = Real((const char*)102);
    return f ? ((DWORD (WINAPI*)(DWORD))f)(i) : ERR_NC;
}
DWORD WINAPI Proxy_XInputPowerOffController(DWORD i) {             // ordinal 103
    static FARPROC f = Real((const char*)103);
    return f ? ((DWORD (WINAPI*)(DWORD))f)(i) : ERR_NC;
}
}

// ---------------- DllMain ----------------
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void*) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(inst);
    {   // loaded by rundll32 for the Steam warning (runtime.cpp T6modSteamWarning): nothing else to do
        char exe[MAX_PATH] = "";
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        const char* b = strrchr(exe, '\\');
        if (b && _stricmp(b + 1, "rundll32.exe") == 0) return TRUE;
    }
    Config_Load();
    Log_Init(g_cfg.dir);
    Log("t6mod " T6MOD_VERSION " (bo2-zombies-splitscreen) loaded into %s", g_cfg.dir);
    Log("made for the game's " T6MOD_GAME_BUILD);
    if (!g_cfg.enabled) {
        Log("enabled=0 in t6mod.ini: XInput proxy only, no hooks");
        return TRUE;
    }
    int hooked = 0;
    InitializeCriticalSection(&s_ehLock);
    for (auto& e : s_eh) {
        e.orig = Iat_Hook("KERNEL32.dll", e.func, e.hook, &e.slot);
        Log("entry hook %-24s %s (slot %p, was %p)", e.func, e.orig ? "installed" : "NOT INSTALLED", e.slot, e.orig);
        if (e.orig) hooked++;
    }
    if (!hooked) Log("no entry hooks could be installed: mod inactive");
    else {
        HANDLE h = CreateThread(nullptr, 0, EntryWatch, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    }
    return TRUE;
}
