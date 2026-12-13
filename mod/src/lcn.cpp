// Local client numbers for the game's own client scripts (lcn_scripts=1, default; needs feature lc).
//
// Every player's client code runs as local client 0 (Ctx_Set: the code sees client k as client 0). The client
// scripts are one VM for all players, as on the console, and on the console they tell players apart by the
// local client number: callbacks get it as their first argument, builtins take it as argument 0, and each
// player has its own script object for an entity (the VM keeps entnum + lc * 0x700). On PC every player was 0,
// so per-player script state collided (bus lights, vision sets, power-up glow ...). This file translates at the
// boundary between the engine and the client scripts, so the scripts see the console's numbers and the engine
// keeps seeing 0 inside each player's context:
//   - out (engine -> script): the callbacks' Scr_AddInt(1, localClientNum) (patches lcn_out_*) and the client
//     entity references (Scr_GetEntityId 0x7E7CF0, patch lcn_entity_id): 0 -> the current context's client;
//   - in (script -> engine): the VM's builtin and method calls (patches lcn_vm_call, lcn_vm_method): a builtin
//     whose argument 0 is a local client number (lcn_gen.h) and every method of a client entity run inside that
//     client's context, with the number the engine sees set to 0;
//   - getlocalplayers() returns every local player (console), not only the current context's.
// A script error inside a builtin unwinds with longjmp (0x7EC0A3, patch lcn_longjmp): the context is restored first.
#include <stdio.h>
#include "common.h"
#include "lcn_gen.h"
#include <string.h>

namespace {
const uint32_t kVmTop = 0x02D3A9E0, kVmParams = 0x02D3A9EC, kVmStride = 0x42A8;   // per script instance
const int kVarInt = 7;
struct VarValue { int type; int value; };   // VariableValue: type at +0, value at +4 (Scr_GetInt 0x7F2EF0)
const uint32_t kScrAddInt = 0x007ED870;      // (inst, value)
const uint32_t kScrMakeArray = 0x007EDEA0;   // (inst)
const uint32_t kScrAddArray = 0x007EDF10;    // (inst)
const uint32_t kScrAddEntityNum = 0x007EDAA0;   // (inst, entnum, classnum, lc)
const uint32_t kLongjmp = 0x00A25670;
const uint32_t kGetLocalPlayers = 0x004FA8E0;
const uint32_t kLocalClientActive = 0x004F9880;   // localclientactive(localClientNum)
const uint32_t kGetLocalClientNumber = 0x00502150;   // player method: the player's local client number
const uint32_t kCgSize = 0x87700;

int s_on = -1;
int s_log = 0;
volatile int s_force = -1;   // >= 0: the client entity references being created belong to this client
int s_depth = 0;             // builtin calls running in another client's context
int s_restore[16];
// statistics (lcn_log=1): switches and the time spent in them, every 10 s
LONG s_calls, s_switches, s_bad;
LARGE_INTEGER s_switchTime, s_freq;
DWORD s_lastStat;
}

static bool On() {
    if (s_on < 0) {
        s_on = Config_Int("lcn_scripts", 1) && Lc_Max() >= 2;
        s_log = Config_Int("lcn_log", 0);
        QueryPerformanceFrequency(&s_freq);
        Log("lcn: client scripts see each player's local client number: %s", s_on ? "on" : "off");
    }
    return s_on;
}

// the builtin (method = 0) or method (method = 1) f takes a local client number: its entry, else null
static const LcnBuiltin* LcnEntry(uint32_t f, int method) {
    int lo = 0, hi = (int)(sizeof(kLcnBuiltins) / sizeof(kLcnBuiltins[0])) - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (kLcnBuiltins[m].func == f) return kLcnBuiltins[m].method == method ? &kLcnBuiltins[m] : nullptr;
        if (kLcnBuiltins[m].func < f) lo = m + 1; else hi = m - 1;
    }
    return nullptr;
}
// the argument the scripts pass the local client number in (arg i is at top - i)
static VarValue* LcnArg(const LcnBuiltin* e, int inst) {
    VarValue* top = *(VarValue**)(kVmTop + inst * kVmStride);
    int n = *(int*)(kVmParams + inst * kVmStride);
    if (e->arg >= n || top[-(int)e->arg].type != kVarInt) return nullptr;
    return &top[-(int)e->arg];
}

// which builtins switch contexts (lcn_log=1): the top ones every 10 s
static struct { uint32_t func; int from, to; LONG n; } s_sw[32];
static void CountSwitch(uint32_t func, int from, int to) {
    if (!s_log) return;
    for (auto& e : s_sw) {
        if (e.func == func && e.from == from && e.to == to) { e.n++; return; }
        if (!e.func) { e.func = func; e.from = from; e.to = to; e.n = 1; return; }
    }
}

// a local client number the scripts may use: client 0, or a joined client in the game
static bool Valid(int k) { return k == 0 || (k > 0 && k < Lc_Max() && Lc_Connected(k)); }

// lcn_log=2: per player, how often each callback site (Scr_AddInt of a local client number) and each builtin /
// method ran in the last 10 s, so a feature that runs for player 1 only shows up
static struct { uint32_t key; int k; LONG n; } s_per[256];
static void CountPer(uint32_t key, int k) {
    if (s_log < 2) return;
    for (auto& e : s_per) {
        if (e.key == key && e.k == k) { e.n++; return; }
        if (!e.key) { e.key = key; e.k = k; e.n = 1; return; }
    }
}
static void StatPer() {
    if (s_log < 2) return;
    char line[512];
    int len = 0;
    for (auto& e : s_per) {
        if (!e.key) break;
        len += _snprintf(line + len, sizeof(line) - len, " %08X/%d:%ld", e.key, e.k, e.n);
        if (len > 400) { Log("lcn: per player:%s", line); len = 0; }
    }
    if (len) Log("lcn: per player:%s", line);
    memset(s_per, 0, sizeof(s_per));
}

void Lcn_ThreadStats(uint32_t* resumes, uint32_t* switches, int* live, int* full);
static void Stat() {
    if (!s_log) return;
    DWORD now = GetTickCount();
    if (now - s_lastStat < 10000) return;
    s_lastStat = now;
    Log("lcn: %ld lcn builtin/method calls, %ld context switches (%.1f ms), %ld bad numbers in the last 10 s",
        s_calls, s_switches, s_switchTime.QuadPart * 1000.0 / s_freq.QuadPart, s_bad);
    s_calls = s_switches = s_bad = 0;
    s_switchTime.QuadPart = 0;
    {
        uint32_t r, w; int live, full; Lcn_ThreadStats(&r, &w, &live, &full);
        Log("lcn: client threads: %u resumed as their own player, %u of them in another player's frame; %d saved, %d evictions", r, w, live, full);
    }
    for (int r = 0; r < 6; r++) {
        int best = -1;
        for (int i = 0; i < 32; i++) if (s_sw[i].n && (best < 0 || s_sw[i].n > s_sw[best].n)) best = i;
        if (best < 0) break;
        Log("lcn:   %ld switches by %08X (client %d -> %d)", s_sw[best].n, s_sw[best].func, s_sw[best].from, s_sw[best].to);
        s_sw[best].n = 0;
    }
    memset(s_sw, 0, sizeof(s_sw));
    StatPer();
}

static bool Enter(int k, uint32_t func = 0) {   // run in client k's context; false = could not switch
    int cur = Ctx_Current();
    if (k != cur) CountSwitch(func, cur, k);
    if (s_depth >= 16) return false;
    s_restore[s_depth] = cur;
    if (k != cur) {
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        bool ok = Ctx_Set(k);
        QueryPerformanceCounter(&t1);
        s_switchTime.QuadPart += t1.QuadPart - t0.QuadPart;
        s_switches++;
        if (!ok) return false;
    }
    s_depth++;
    return true;
}
static void Leave() {
    if (s_depth <= 0) return;
    int prev = s_restore[--s_depth];
    if (Ctx_Current() != prev) Ctx_Set(prev);
}

// getlocalplayers(): every local player in the game, ordered by local client number (the console's array).
// Read from each client's cg block (no context switch): the same tests as the game's builtin (0x4FA8E0).
static void GetLocalPlayers() {
    ((void(__cdecl*)(int))kScrMakeArray)(1);
    uint32_t cg0 = Lc_Block0(0);
    for (int k = 0; k < Lc_Max(); k++) {
        if (!Valid(k)) continue;
        uint32_t cg = cg0 + (uint32_t)k * kCgSize;
        if (!cg || !*(int*)(cg + 0x28) || !(*(uint8_t*)(cg + 0x4AE2C) & 2)) continue;
        s_force = k;
        ((void(__cdecl*)(int, int, int, int))kScrAddEntityNum)(1, *(int*)(cg + 0x4AC90), 0, k);
        s_force = -1;
        ((void(__cdecl*)(int))kScrAddArray)(1);
    }
}

// VM_Execute's builtin call (0x7EF8AF), via Hook_LcnVmCall
// setdvar 0x4F4B10 / setsaveddvar 0x4F4BF0 (both script instances): name = Scr_GetString(inst, 0) 0x7F3480,
// Dvar_FindVar 0x755DF0. See ClDvar_* in lc.cpp.
static const uint32_t kBiSetDvar = 0x004F4B10, kBiSetSavedDvar = 0x004F4BF0;
static uint32_t DvarArg0(int inst) {
    const char* name = ((const char*(__cdecl*)(int, int))0x007F3480)(inst, 0);
    return name ? ((uint32_t(__cdecl*)(const char*))0x00755DF0)(name) : 0;
}
extern "C" void __cdecl LcnVmCall(uint32_t func, int inst) {
    if ((func == kBiSetDvar || func == kBiSetSavedDvar) && (inst == 0 || inst == 1) && On()) {
        uint32_t d = DvarArg0(inst);
        if (inst == 1) ClDvar_ClientWrite(d);
        ((void(__cdecl*)(void))func)();
        if (inst == 0) ClDvar_ServerWrote(d);
        return;
    }
    if (inst != 1 || !On()) { ((void(__cdecl*)(void))func)(); return; }
    if (func == kGetLocalPlayers) { GetLocalPlayers(); return; }
    if (func == kLocalClientActive) {
        // localclientactive(k): the builtin reads cl_localClients[k] (0x966210), which inside player c's context is
        // not player k's entry. The scripts' "for every active local client" loops (_fx playlightloopexploder /
        // stoplightloopexploder, _lights) then skipped players when a thread ran as another player than player 1:
        // a lamp's looping effect was rarely started for player 4 and started but not deleted for player 3.
        VarValue* top = *(VarValue**)(kVmTop + inst * kVmStride);
        int n = *(int*)(kVmParams + inst * kVmStride);
        if (n >= 1 && top && top->type == kVarInt) {
            int k = top->value, a = 0;
            if (Valid(k)) {
                if (Enter(k, func)) { a = ((unsigned char(__cdecl*)(int))0x00966210)(0) ? 1 : 0; Leave(); }
                else a = 1;
            }
            ((void(__cdecl*)(int, int))kScrAddInt)(inst, a);
            return;
        }
    }
    const LcnBuiltin* e = LcnEntry(func, 0);
    if (!e) { ((void(__cdecl*)(void))func)(); return; }
    VarValue* top = LcnArg(e, inst);
    s_calls++;
    if (!top) { ((void(__cdecl*)(void))func)(); return; }   // no number there: the builtin reports it
    int k = top->value;
    if (!Valid(k)) {
        // not a player in the game: let the builtin's own check report it (it accepts only 0 inside a context)
        if (s_bad++ < 20 && s_log) Log("lcn: builtin %08X called with local client %d (not in the game)", func, k);
        top->value = 99;
        ((void(__cdecl*)(void))func)();
        return;
    }
    CountPer(func, k);
    top->value = 0;
    if (!Enter(k, func)) { ((void(__cdecl*)(void))func)(); Stat(); return; }
    ((void(__cdecl*)(void))func)();
    Leave();
    Stat();
}

// VM_Execute's method call (0x7EF942): func(entref, lc) on a client entity of client lc
extern "C" void __cdecl LcnVmMethod(uint32_t func, int inst, uint32_t entref, int lc) {
    typedef void(__cdecl * Method)(uint32_t, int);
    if (inst != 1 || !On()) { ((Method)func)(entref, lc); return; }
    int k = lc;
    if (const LcnBuiltin* e = LcnEntry(func, 1)) {   // a method that also takes a local client number: it decides
        if (VarValue* a = LcnArg(e, inst)) {
            k = a->value;
            a->value = Valid(k) ? 0 : 99;
        }
    }
    s_calls++;
    CountPer(func, k);
    if (!Valid(k)) { if (s_bad++ < 20 && s_log) Log("lcn: method %08X on client %d (not in the game)", func, k); k = Ctx_Current(); }
    if (!Enter(k, func)) { ((Method)func)(entref, 0); return; }
    ((Method)func)(entref, 0);
    if (func == 0x004FDB60) Light_SlaveAdd(entref, k);   // makelightslave: PC has no slave slots (lc.cpp)
    if (func == kGetLocalClientNumber) {   // the engine answers 0 for the context's own player
        VarValue* top = *(VarValue**)(kVmTop + inst * kVmStride);
        if (top->type == kVarInt && top->value == 0) top->value = k;
    }
    Leave();
    Stat();
}

// Scr_GetEntityId(inst, entnum, classnum, lc) entry (0x7E7CF0): a client entity reference made inside client k's
// context belongs to client k
extern "C" int __cdecl LcnEntityLc(int inst, int lc) {
    if (inst != 1 || lc != 0 || !On()) return lc;
    return s_force >= 0 ? s_force : Ctx_Current();
}

// the callbacks' Scr_AddInt(1, localClientNum) (patches lcn_out_*)
extern "C" void __cdecl Hook_LcnAddInt(int inst, int v) {
    if (inst == 1 && v == 0 && On()) v = Ctx_Current();
    if (inst == 1) CountPer((uint32_t)__builtin_return_address(0) - 5, v);
    ((void(__cdecl*)(int, int))kScrAddInt)(inst, v);
}

// the script error's longjmp back into VM_Execute (0x7EC0A3)
extern "C" void __cdecl Hook_LcnLongjmp(void* buf, int val) {
    if (s_depth > 0) {
        int to = s_restore[0];
        s_depth = 0;
        if (Ctx_Current() != to) Ctx_Set(to);
        if (s_log) Log("lcn: script error inside another client's builtin: context %d restored", to);
    }
    ((void(__cdecl*)(void*, int))kLongjmp)(buf, val);
}

// 0x7EF8A9: mov [eax+2D3A9E0h], esi; call ecx (8 bytes) -> call Hook_LcnVmCall; 3 NOPs.
// edi = script instance, ecx = builtin. VM_Execute reloads its state from memory after the call.
extern "C" __attribute__((naked)) void Hook_LcnVmCall(void) {
    __asm__ volatile(
        "movl %esi, 0x02D3A9E0(%eax)\n\t"
        "pushl %edi\n\t"
        "pushl %ecx\n\t"
        "call _LcnVmCall\n\t"
        "addl $8, %esp\n\t"
        "ret");
}
// 0x7EF940: mov [edx], ebx; call [ebp+2Ch] (5 bytes) -> call Hook_LcnVmMethod. Stack on entry: return,
// entref, lc (as the method would see them).
extern "C" __attribute__((naked)) void Hook_LcnVmMethod(void) {
    __asm__ volatile(
        "movl %ebx, (%edx)\n\t"
        "pushl 8(%esp)\n\t"      // lc
        "pushl 8(%esp)\n\t"      // entref
        "pushl %edi\n\t"         // inst
        "pushl 0x2C(%ebp)\n\t"   // method
        "call _LcnVmMethod\n\t"
        "addl $16, %esp\n\t"
        "ret");
}
// 0x7E7CF0 entry: mov ecx, [esp+8]; push ebx (5 bytes) -> call Hook_LcnEntityId. Stack on entry: return into
// 0x7E7CF5, caller's return, inst, entnum, classnum, lc.
extern "C" __attribute__((naked)) void Hook_LcnEntityId(void) {
    __asm__ volatile(
        "pushl %ecx\n\t"
        "pushl %edx\n\t"
        "pushl 28(%esp)\n\t"     // lc: 20 + 8 (ecx, edx)
        "pushl 20(%esp)\n\t"     // inst: 8 + 8 + 4 (lc)
        "call _LcnEntityLc\n\t"
        "addl $8, %esp\n\t"
        "movl %eax, 28(%esp)\n\t"
        "popl %edx\n\t"
        "popl %ecx\n\t"
        "popl %eax\n\t"          // return into 0x7E7CF5
        "movl 8(%esp), %ecx\n\t" // replaced: mov ecx, [esp+8]
        "pushl %ebx\n\t"         // replaced: push ebx
        "jmp *%eax");
}

// Client entity fields (self.origin, self.type ...): the VM's field get/set for inst 1 call the client handlers
// 0x506100 / 0x506140 (classnum, entnum, lc, offset), which find the entity through cg_entities_ptrs[lc]. Run
// them inside the context of the client the entity reference belongs to, with lc 0 (patches lcn_field_get/set).
extern "C" int __cdecl Hook_LcnFieldSet(int cls, int ent, int lc, int off) {
    typedef int(__cdecl * F)(int, int, int, int);
    lc &= 0xFFFF;
    if (!On() || !Valid(lc) || !Enter(lc, 0x00506140)) return ((F)0x00506140)(cls, ent, lc, off);
    int r = ((F)0x00506140)(cls, ent, 0, off);
    Leave();
    return r;
}
extern "C" void __cdecl Hook_LcnFieldGet(int cls, int ent, int lc, int off) {
    typedef void(__cdecl * F)(int, int, int, int);
    lc &= 0xFFFF;
    if (!On() || !Valid(lc) || !Enter(lc, 0x00506100)) { ((F)0x00506100)(cls, ent, lc, off); return; }
    ((F)0x00506100)(cls, ent, 0, off);
    Leave();
}

// Clientfield callbacks (zombie eyes, burning, power-up glow ...): the engine queues them per local client
// (0x493600) and runs the queue (0x493770), pushing the entry's local client number through a function pointer
// of the client script VM ([vm+12FB8h](lc)), not through Scr_AddInt. Inside client k's context that number is 0:
// pass k, so the game's client scripts set up eye glow etc. in player k's own view (patch lcn_clientfield).
extern "C" void __cdecl LcnClientFieldLc(void (__cdecl* push)(int), int v) {
    if (v == 0 && On()) v = Ctx_Current();
    CountPer(0x0049390C, v);
    push(v);
}
// replaces "mov edx, [eax+12FB8h]; push ecx; call edx" (9 bytes at 0x49390C): the pushed number stays on the
// stack as before (the caller pops it later)
extern "C" __attribute__((naked)) void Hook_LcnClientField(void) {
    __asm__ volatile(
        "popl %edx\n\t"
        "pushl %ecx\n\t"            // the argument the original leaves on the stack
        "pushl %edx\n\t"            // our return address
        "pushl %ecx\n\t"
        "pushl 0x12FB8(%eax)\n\t"
        "call _LcnClientFieldLc\n\t"
        "addl $8, %esp\n\t"
        "ret\n\t");
}

// Free of a client entity's script object, 0x7E7A60(inst, key = entnum + lc * 0x700, classnum) (patches
// lcn_free_ent_*): the entity shutdown, the client script delete() method and 0x4F5F40 compute the key with
// local client 0 inside client k's context, which freed player 1's object for the same entity number (its
// variables were lost and its threads kept running, unreachable by notifies). Client k frees its own.
extern "C" void __cdecl Hook_LcnFreeEntity(int inst, uint32_t key, int classnum) {
    if (inst == 1 && classnum == 0 && key < 0x700 && On()) {
        int k = Ctx_Current();
        if (k > 0 && k < 4) key += (uint32_t)k * 0x700;
    }
    ((void(__cdecl*)(int, uint32_t, int))0x007E7A60)(inst, key, classnum);
}

// The client entity notify 0x7ED1E0 ("entityshutdown", entity events) looks up the entity's script object with
// 0x7E7C80(inst, entnum, classnum, lc) (find only; patch lcn_notify_entity): inside client k's context lc 0 is
// client k. Before, the notify went to player 1's object: player 1's threads ended early and players 2-4's never
// ended (Mob of the Dead: afterlife hand effect stuck in player 1's view).
extern "C" int __cdecl Hook_LcnFindEntity(int inst, int entnum, int classnum, int lc) {
    if (inst == 1 && lc == 0 && On()) lc = s_force >= 0 ? s_force : Ctx_Current();
    return ((int(__cdecl*)(int, int, int, int))0x007E7C80)(inst, entnum, classnum, lc);
}

// Entity argument of a client builtin: 0x7F37B0 -> 0x7E82D0(inst, id) returns entnum | classnum << 16 in eax and
// the object's lc in edx (patch lcn_entity_arg). Inside a context the engine is client 0 and its per-client arrays
// already point at the context's slot, so the lc must be 0 there, as for methods (LcnVmMethod).
extern "C" uint64_t __cdecl Hook_LcnEntityRef(int inst, uint32_t id) {
    uint64_t r = ((uint64_t(__cdecl*)(int, uint32_t))0x007E82D0)(inst, id);
    if (inst == 1 && On()) r &= 0xFFFFFFFFull;
    return r;
}

// ---------------- client script threads run as their own player ----------------
// The client VM is one instance for every player. A thread that waits (wait, waitrealtime, waittill) is saved by
// 0x7EC1F0 and later resumed by the VM's resume loop (0x7F28B0) from whichever player's frame runs the client VM
// first, so the code after a wait ran in a random player's context: implicit per-player state (client-script
// dvars, entity references made by the thread) went to the wrong player. Each saved client thread remembers the
// context it was running in (the player it was started for: callbacks start in their player's context, and
// threads they start run in the same context), and is resumed in that context.
static const uint32_t kVmExecute = 0x007EEAD0;   // the archive 0x7EC1F0 is called from the naked hook below
static const int kOwnSlots = 8192;   // open addressing on the saved-stack buffer pointer
static uint32_t s_ownKey[kOwnSlots];
static uint8_t s_ownCtx[kOwnSlots];
static int s_ownCount = 0, s_ownFull = 0;
static unsigned OwnHash(uint32_t k) { return (k >> 4) * 2654435761u >> 19; }   // 13 bits
static void OwnPut(uint32_t key, int ctx) {
    // threads ended while waiting (endon) are never resumed: their entries stay until the buffer address is
    // reused (same key: updated) or a crowded probe run evicts them
    unsigned h0 = OwnHash(key) & (kOwnSlots - 1), h = h0; int freeAt = -1;
    for (int i = 0; i < 32; i++, h = (h + 1) & (kOwnSlots - 1)) {
        if (s_ownKey[h] == key) { s_ownCtx[h] = (uint8_t)ctx; return; }
        if (s_ownKey[h] <= 1 && freeAt < 0) freeAt = (int)h;
        if (s_ownKey[h] == 0) break;
    }
    if (freeAt < 0) { freeAt = (int)((h0 + (s_ownFull++ & 31)) & (kOwnSlots - 1)); }   // evict an old entry
    else s_ownCount++;
    s_ownKey[freeAt] = key; s_ownCtx[freeAt] = (uint8_t)ctx;
}
static int OwnTake(uint32_t key) {   // -1: unknown
    unsigned h = OwnHash(key) & (kOwnSlots - 1);
    for (int i = 0; i < 32; i++, h = (h + 1) & (kOwnSlots - 1)) {
        if (s_ownKey[h] == key) { s_ownKey[h] = 1; s_ownCount--; return s_ownCtx[h]; }   // 1 = deleted
        if (s_ownKey[h] == 0) return -1;
    }
    return -1;
}
extern "C" void __cdecl LcnArchiveNote(uint32_t buf, int inst) {
    if (inst == 1 && buf > 1 && On()) OwnPut(buf, Ctx_Current());
}
// 0x7EC1F0(inst, ...) takes more arguments than it shows (5 or more): call it with the caller's own stack. The
// return address waits in a per-thread slot (the server's script VM can run on another thread; the archive itself
// never runs script code, so one slot per thread is enough).
static DWORD s_archTls = TLS_OUT_OF_INDEXES;
extern "C" void __cdecl LcnArchSaveRet(uint32_t ret) {
    if (s_archTls == TLS_OUT_OF_INDEXES) {
        DWORD t = TlsAlloc();
        if ((DWORD)InterlockedCompareExchange((volatile LONG*)&s_archTls, (LONG)t, (LONG)TLS_OUT_OF_INDEXES) != TLS_OUT_OF_INDEXES) TlsFree(t);
    }
    TlsSetValue(s_archTls, (void*)(uintptr_t)ret);
}
extern "C" uint32_t __cdecl LcnArchTakeRet(void) { return (uint32_t)(uintptr_t)TlsGetValue(s_archTls); }
extern "C" __attribute__((naked)) void Hook_LcnThreadArchive(void) {
    __asm__ volatile(
        "pushl (%esp)\n\t"           // copy of the return address
        "call _LcnArchSaveRet\n\t"
        "addl $8, %esp\n\t"          // drop the copy and the return address: [esp] = the first argument
        "movl $0x007EC1F0, %ecx\n\t"
        "call *%ecx\n\t"
        "pushl %eax\n\t"             // result; [esp+4] = inst
        "pushl 4(%esp)\n\t"          // inst
        "pushl 4(%esp)\n\t"          // buf
        "call _LcnArchiveNote\n\t"
        "addl $8, %esp\n\t"
        "call _LcnArchTakeRet\n\t"
        "movl %eax, %ecx\n\t"
        "popl %eax\n\t"
        "pushl %ecx\n\t"
        "ret");
}
static uint32_t s_resumeSwitches = 0, s_resumes = 0;
extern "C" uint32_t __cdecl LcnThreadResume(int inst, uint32_t buf) {
    typedef uint32_t(__cdecl * Exec)(int);
    int k = (inst == 1 && buf > 1) ? OwnTake(buf) : -1;
    if (k < 0 || !On() || !Valid(k)) return ((Exec)kVmExecute)(inst);
    s_resumes++;
    if (k == Ctx_Current()) return ((Exec)kVmExecute)(inst);
    s_resumeSwitches++;
    if (!Enter(k, kVmExecute)) return ((Exec)kVmExecute)(inst);
    uint32_t r = ((Exec)kVmExecute)(inst);
    Leave();
    return r;
}
// 0x7F2970: push esi; call VM_Execute -> call Hook_LcnThreadResume. ebx = the restored thread's saved-stack buffer.
extern "C" __attribute__((naked)) void Hook_LcnThreadResume(void) {
    __asm__ volatile(
        "pushl %ebx\n\t"
        "pushl 8(%esp)\n\t"      // inst (pushed by the caller)
        "call _LcnThreadResume\n\t"
        "addl $8, %esp\n\t"
        "ret");
}
void Lcn_ThreadStats(uint32_t* resumes, uint32_t* switches, int* live, int* full) {
    *resumes = s_resumes; *switches = s_resumeSwitches; *live = s_ownCount; *full = s_ownFull;
}
