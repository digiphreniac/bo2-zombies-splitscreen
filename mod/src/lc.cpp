// Phase 6: more than one local client (feature lc, max_local_clients = N).
//
// 1. Limits (tools/gen_lc.py -> lc_gen.h): every listed imm8 holds 1 today; all are verified, then set to N.
//    LOOP sites are client loops the compiler kept; BOUND are script builtin checks; DVAR the max of the
//    split-screen dvars; SCRMAX getmaxlocalclients(). Loop ends over relocated arrays are scaled in reloc.cpp.
// 2. Context switch (Ctx_Set). Most per-client code was compiled for client 0 only: it reads element 0 of
//    the per-player arrays and cg/cgs through cgArray/cgsArray. Instead of
//    rewriting those, Ctx_Set(lc) makes the code see client lc as client 0:
//    - every relocated .text field of an LC array points at element lc (Reloc_Repoint; data never moves,
//      so pointers inside it stay valid);
//    - CTRL arrays point at element c, the controller of client lc;
//    - g_localClients[lc] temporarily says self = 0, controller = 0 (LocalClient_GetControllerIndex(0)
//      checks self == lc), restored on the way back;
//    - cgArray / cgsArray / cg_viewModelArray point at client lc's block.
//    Ctx_Set(0) restores everything. While in context lc the real client 0 is not visible (loops over
//    clients see lc..lc+N-1). Callers must switch only at points where no other thread runs client code.
#include "common.h"
#include "game.h"
#include "lc_gen.h"
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

static const int kNumSites = sizeof(kLcSites) / sizeof(kLcSites[0]);
static int s_max = 1;
static int s_cur = 0;
static uint64_t s_visBits[8];   // each client's HUD visibility bits (entry 0 of 0x28A5F28 in its context)
// each client's copy of the HUD's "scores last sent" cache (0x3329D58: clientNum, in use, score per player,
// 0x20 apart, then the own client number at 0x3329DB8), entry 0 of the game's per-local-client arrays
static const uint32_t kScoreCache = 0x03329D58, kScoreCacheSize = 0x64;
static uint8_t s_scoreCache[8][kScoreCacheSize];
// each client's burn timer (0xFBC650: start, end, client; entry 0 of a per-local-client array, 12 bytes each)
static const uint32_t kBurnState = 0x00FBC650, kBurnStateSize = 0xC;
static uint8_t s_burnState[8][kBurnStateSize];
static const uint32_t kUiActiveMenu = 0x02875EB0 + 0x21D0;
static int s_uiMenu[8];   // each client's active menu while another client's context is active
static int s_glc = -1;                    // index of g_localClients in the relocation table
static uint32_t s_saved[2];               // g_localClients[lc] self, controller while in context
static const int kNumBlocks = 5;
static uint32_t s_blk[kNumBlocks];        // block pointers of client 0 (saved when leaving context 0)

static const uint32_t kGLocalClients = 0x024806F0;
static const uint32_t kNetQport = 0x0270CB38;
static uint32_t s_qport0;
// Held exclusively by the main thread while s_cur != 0, so other threads that run client code
// (the loading-screen thread) never see a client lc context.
static SRWLOCK s_ctxLock = SRWLOCK_INIT;
extern DWORD g_mainTid;
static int State(int lc);
static bool s_conn[8];   // client k (1-3) connected by the mod (Lc_Connect)
static bool s_luiRoot[8];  // client k (1-3) has its own LUI root and HUD (lui_per_client)
static int s_luiVp[8];      // view count client k's LUI root was last sized for
static int LuiPerClient();
static void LuiRootCreate(int lc);
static void LuiRootDrop(int lc);
static uint8_t* LuiRootMem(int lc);
static void LuiZoomMenus(bool menuOpen);
static void LuaProbe();
struct BlockPtr { uint32_t ptr; uint32_t stride; const char* name; };
// Hunk blocks allocated per local client (count = the client hunk count, reloc_clients) but reached
// through one pointer, element 0 only.
static const BlockPtr kBlocks[kNumBlocks] = {
    {0x0105F75C, 0x87700, "cgArray"},
    {0x0105F738, 0x5C60, "cgsArray"},
    {0x00FC83E8, 0xC0, "cg_viewModelArray"},
    {0x010E8344, 0x8A3E0, "clientActive (cl)"},        // allocated by 0x5516B0
    {0x010E8348, 0x358A8, "clientConnection (clc)"},   // allocated by 0x5516B0
};

int Lc_Max() { return s_max; }
// client 0's block (element 0) of kBlocks[i], also while another client's context is active (diagnostics)
uint32_t Lc_Block0(int i) { return s_cur ? s_blk[i] : *(uint32_t*)kBlocks[i].ptr; }
int Ctx_Current() { return s_cur; }
// In context lc the game's "pad 0" is client lc's controller (its entry reads controller 0: the real index is
// in s_saved[1]).
int Ctx_PadSlot() {
    if (!s_cur) return 0;
    int c = (int)s_saved[1];
    return (c < 0 || c > 3) ? s_cur : c;
}

// The DObj pool (animated models: players, zombies, weapons, props) is one pool of 2047 for the whole game:
// server entities and every local client's entities take their DObjs from it (alloc 0x6CA6A0, free count
// 0x254D0C8, flags 0x250E8C8, DObjs 0x250F0C8 + handle * 0x7C). Each player's view has its own copy of every
// entity's model, so with 4 players on TranZit about 4 x 450 + 200 were in use and a zombie wave ended the game
// with "No free DObjs" (Com_Error from 0x6CA7A1). The pool moves to a buffer of kDObjs; only the 6 pool functions
// at 0x6CA680..0x6CA9B6 address it, and handles are 16-bit (signed) in the entity maps, so up to 0x7FFF fits.
static const uint32_t kDObjs = 0x2000;
static void DObjPool_Grow() {
    struct Site { uint32_t at, old; int what; };   // what: 0 DObjs, 1 flags, 2 count, 3 count - 1
    static const Site kSites[] = {
        {0x006CA695, 0x0250F0C8, 0}, {0x006CA758, 0x0250F0C8, 0}, {0x006CA7D2, 0x0250F0C8, 0},
        {0x006CA80E, 0x0250F0C8, 0}, {0x006CA894, 0x0250F0C8, 0}, {0x006CA8F8, 0x0250F0C8, 0},
        {0x006CA9B1, 0x0250F0C8, 0},
        {0x006CA6C0, 0x0250E8C8, 1}, {0x006CA6E0, 0x0250E8C8, 1}, {0x006CA701, 0x0250E8C8, 1},
        {0x006CA88B, 0x0250E8C8, 1}, {0x006CA8EF, 0x0250E8C8, 1}, {0x006CA927, 0x0250E8C8, 1},
        {0x006CA6B8, 0x800, 2}, {0x006CA6CB, 0x800, 2}, {0x006CA920, 0x800, 2},   // search limits, flags memset
        {0x006CA93D, 0x7FF, 3},                                                     // free count at init
    };
    const int n = sizeof(kSites) / sizeof(kSites[0]);
    uint32_t at[sizeof(kSites) / sizeof(kSites[0])];
    for (int i = 0; i < n; i++) {   // the value's position inside the instruction; all must match before any write
        at[i] = 0;
        for (uint32_t o = 1; o <= 6 && !at[i]; o++)
            if (*(const uint32_t*)(kSites[i].at + o) == kSites[i].old) at[i] = kSites[i].at + o;
        if (!at[i]) { Log("dobj pool: %08X does not hold %08X: pool NOT grown", kSites[i].at, kSites[i].old); return; }
    }
    uint8_t* mem = (uint8_t*)VirtualAlloc(nullptr, kDObjs * 0x7C + kDObjs, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) { Log("dobj pool: no memory: pool NOT grown"); return; }
    uint32_t v[4] = {(uint32_t)(uintptr_t)mem, (uint32_t)(uintptr_t)mem + kDObjs * 0x7C, kDObjs, kDObjs - 1};
    for (int i = 0; i < n; i++)
        if (!Mem_Write(at[i], &v[kSites[i].what], 4)) { Log("dobj pool: write at %08X failed", at[i]); return; }
    Log("dobj pool: %u DObjs at %08X (was 2047)", kDObjs - 1, v[0]);
}

void Lc_Init() {
    if (!Config_Feature("lc", 0)) return;
    if (!Reloc_Active()) { Log("lc: needs feature_reloc=1; staying at 1 local client"); return; }
    int n = Reloc_EndSlots();             // reloc.cpp already clamped max_local_clients to the slots
    if (n < 2) { Log("lc: max_local_clients < 2, nothing to do"); return; }
    DObjPool_Grow();
    for (int k = 0; k < Reloc_ArrayCount(); k++) {
        uint32_t b, sz, sp, nb; const char *kind, *name;
        Reloc_ArrayInfo(k, &b, &sz, &sp, &kind, &name, &nb);
        if (b == kGLocalClients) s_glc = k;
    }
    if (s_glc < 0) { Log("lc: g_localClients is not relocated (regenerate reloc_gen.h); staying at 1"); return; }
    int bad = 0;
    for (int i = 0; i < kNumSites; i++)
        if (*(const unsigned char*)kLcSites[i].addr != 1) {
            if (bad++ < 8) Log("lc: site %08X (%s %s) holds %02X, expected 01", kLcSites[i].addr, kLcSites[i].kind,
                               kLcSites[i].what, *(const unsigned char*)kLcSites[i].addr);
        }
    if (bad) { Log("lc: %d of %d sites differ: limits NOT raised", bad, kNumSites); return; }
    unsigned char v = (unsigned char)n;
    // lc_kinds: which kinds to raise (default all); lc_skip / lc_only: site addresses (hex, comma separated)
    char kinds[128], skip[1024], only[1024], path[MAX_PATH];
    _snprintf(path, sizeof(path), "%st6mod.ini", g_cfg.dir);
    GetPrivateProfileStringA("t6mod", "lc_kinds", "LOOP,BOUND,DVAR,SCRMAX", kinds, sizeof(kinds), path);
    GetPrivateProfileStringA("t6mod", "lc_skip", "", skip, sizeof(skip), path);
    GetPrivateProfileStringA("t6mod", "lc_only", "", only, sizeof(only), path);
    int raised = 0, loops = 0, bounds = 0, dvars = 0;
    for (int i = 0; i < kNumSites; i++) {
        char hex[16];
        _snprintf(hex, sizeof(hex), "%X", kLcSites[i].addr);
        if (!strstr(kinds, kLcSites[i].kind)) continue;
        if (skip[0] && strstr(skip, hex)) continue;
        if (only[0] && !strstr(only, hex)) continue;
        if (!Mem_Write(kLcSites[i].addr, &v, 1)) { Log("lc: write at %08X failed (err %lu)", kLcSites[i].addr, GetLastError()); return; }
        raised++;
        loops += !strcmp(kLcSites[i].kind, "LOOP");
        bounds += !strcmp(kLcSites[i].kind, "BOUND");
        dvars += !strcmp(kLcSites[i].kind, "DVAR");
    }
    s_max = n;
    Log("lc: %d local clients: %d of %d sites raised (%d loops, %d bounds, %d dvar max)", n, raised, kNumSites,
        loops, bounds, dvars);

    if (Config_Int("lc_selftest", 0)) {
        // context round trip: every field must be back to its context-0 value
        uint64_t before = Fnv1a64((const void*)0x401000, 0x6FE265), after = 0;
        bool a = Ctx_Set(1);
        uint64_t mid = Fnv1a64((const void*)0x401000, 0x6FE265);
        uint32_t self = *(uint32_t*)(Reloc_Slot(kGLocalClients, 1) + 4);
        bool b = Ctx_Set(0);
        after = Fnv1a64((const void*)0x401000, 0x6FE265);
        Log("lc_selftest: ctx 1 %s (text changed %s, g_localClients[1].self %u), ctx 0 %s, text %s",
            a ? "ok" : "FAILED", mid != before ? "yes" : "NO", self, b ? "ok" : "FAILED",
            after == before ? "restored" : "DIFFERS");
    }
}

static uint32_t Controller(int lc) {
    uint32_t e = Reloc_Slot(kGLocalClients, lc);
    return e ? *(uint32_t*)(e + 8) : 0;
}

// skel_log=1: after a view was drawn, its animated models (scene DObjs at 0x345B408, stride 0x8C, count
// 0x345B404): how many got no LOD (every model's LOD byte at +0x4C is 0xFF: not drawn), the skeleton state
// (+0x30), and the distances of the dropped ones to the view's origin and to the global LOD origin 0x3509A54
static int s_lastViewLc = -1;   // the client whose view was drawn last (set after CG rendering)
static void SkelStat(int lc) {
    static int on = -1;
    if (on < 0) on = Config_Int("skel_log", 0);
    if (!on || lc < 0 || lc > 3) return;
    static uint32_t calls[4];
    static int sumN[4], sumCull[4], st[4][6], views[4], front[4], frontDrawn[4];
    static float dView[4], dLod[4];
    int n = *(int*)0x0345B404;
    if (n > 0x400) n = 0x400;
    uint32_t cg = Lc_Block0(0) + (uint32_t)lc * 0x87700;
    const float* vo = (const float*)(cg + 0x4D890 + 0x34);
    const float* lo = (const float*)0x03509A54;
    views[lc]++; sumN[lc] += n;
    for (int i = 0; i < n; i++) {
        uint8_t* e = (uint8_t*)0x0345B408 + i * 0x8C;
        uint32_t f = *(uint32_t*)(e + 0x30);
        st[lc][f > 4 ? 5 : f]++;
        {   // in front of the camera (within ~35 degrees) and closer than 1500: drawn (skinned) or not?
            const float* p = (const float*)(e + 0x1C);
            const float* fw = (const float*)(cg + 0x4D890 + 0x44);
            float a = p[0] - vo[0], b = p[1] - vo[1], c = p[2] - vo[2], d = sqrtf(a * a + b * b + c * c);
            uint16_t ent = *(uint16_t*)(e + 0x84);
            if (ent >= 4 && ent < 1022 && d > 60 && d < 800 && (a * fw[0] + b * fw[1] + c * fw[2]) > 0.82f * d) {
                front[lc]++;
                if (f > 4) frontDrawn[lc]++;
            }
        }
        uint32_t dobj = *(uint32_t*)(e + 0x70);
        int nm = dobj ? *(uint8_t*)(dobj + 9) : 0;
        bool any = false;
        for (int m = 0; m < nm && m < 32; m++) if (e[0x4C + m] != 0xFF) any = true;
        if (nm && !any) {
            const float* p = (const float*)(e + 0x1C);
            float a = p[0] - vo[0], b = p[1] - vo[1], c = p[2] - vo[2];
            float x = p[0] - lo[0], y = p[1] - lo[1], z = p[2] - lo[2];
            sumCull[lc]++;
            dView[lc] += sqrtf(a * a + b * b + c * c);
            dLod[lc] += sqrtf(x * x + y * y + z * z);
        }
    }
    if (calls[lc] % 300 == 150) {   // which entities this view's scene has (entity number +0x84, state)
        char line[900]; int k = 0;
        for (int i = 0; i < n && k < 860; i++) {
            uint8_t* e = (uint8_t*)0x0345B408 + i * 0x8C;
            k += _snprintf(line + k, sizeof(line) - k, " %u/%u", *(uint16_t*)(e + 0x84), *(uint32_t*)(e + 0x30));
        }
        line[k] = 0;
        Log("scene c%d (view org %.0f %.0f): ent/state%s", lc, vo[0], vo[1], line);
        // the client's DObj map (0x254D0D0, relocated [0x701] words per client): entities 4..1021 with a DObj
        uint32_t m = Reloc_Slot(0x0254D0D0, lc);
        if (!m && lc == 0) m = 0x0254D0D0;
        k = 0;
        for (int i = 4; m && i < 1022 && k < 860; i++)
            if (*(uint16_t*)(m + i * 2)) k += _snprintf(line + k, sizeof(line) - k, " %d", i);
        line[k] = 0;
        Log("dobj map c%d:%s", lc, line);
    }
    if (++calls[lc] % 300 == 0) {
        Log("skel c%d: %d views, avg %d dobjs; dropped (no LOD) %d, avg dist to view %.0f, to LOD origin %.0f; "
            "state 0/1/2/3/4/>4 %d/%d/%d/%d/%d/%d; in front %d, drawn %d; refdef lc %d; view org %.0f %.0f %.0f, LOD org %.0f %.0f %.0f",
            lc, views[lc], views[lc] ? sumN[lc] / views[lc] : 0, sumCull[lc],
            sumCull[lc] ? dView[lc] / sumCull[lc] : 0.f, sumCull[lc] ? dLod[lc] / sumCull[lc] : 0.f,
            st[lc][0], st[lc][1], st[lc][2], st[lc][3], st[lc][4], st[lc][5], front[lc], frontDrawn[lc],
            *(int*)(cg + 0x4D890 + 0x16D74), vo[0], vo[1], vo[2], lo[0], lo[1], lo[2]);
        views[lc] = sumN[lc] = sumCull[lc] = 0; dView[lc] = dLod[lc] = 0; memset(st[lc], 0, sizeof(st[lc])); front[lc] = frontDrawn[lc] = 0;
    }
}

// Player IK states (feet / weapon hand; 0x7C8330, IK_FindFreeIKState 0x7C8030): one block of 18 x 0xF90 per local
// client, block pointers at 0x2B353D8[lc] (index -1 is the server's). A state belongs to an entity number and
// holds the DObj it was last used with (+0x10); each DObj caches its state at +0x74. On PC every client's DObjs
// are local client 0's, so all players' DObjs of one character shared one state, which pointed at whichever DObj
// used it last. When one client rebuilt its DObj of that player (weapon change, e.g. the RPG), another client's
// skeleton job followed the state to the half-built DObj (models 0) and crashed (0x7C9463 via 0x7C7D80; likely
// also the crash when 3 players joined at once). ik_per_client=1: each client context gets its own block.
static const uint32_t kIkBlocks = 0x02B353D8, kIkBlockSize = 0x12 * 0xF90;
static uint32_t s_ikBlock[8];
static void IkSwap(int from, int to) {
    static int on = -1; if (on < 0) on = Config_Int("ik_per_client", 1);
    if (!on) return;
    uint32_t* p = (uint32_t*)kIkBlocks;
    s_ikBlock[from & 7] = *p;
    if (to && !s_ikBlock[to & 7] && s_ikBlock[0]) {
        s_ikBlock[to & 7] = (uint32_t)(uintptr_t)calloc(1, kIkBlockSize);
        Log("ik: client %d gets its own IK block %08X (client 0's %08X)", to, s_ikBlock[to & 7], s_ikBlock[0]);
    }
    *p = to ? s_ikBlock[to & 7] : s_ikBlock[0];
}
// IK state lookup (0x7C8330(entityNum, dobj, create), 5 call sites, patches ik_get_hook*). The DObj caches its
// state at +0x74 and the fast path trusts it while state[1] (entity) and state[3] (DObj client byte +0x70) match,
// without checking state[4] (the DObj the state was last pointed at). ik_log=1 logs (diagnosis): a DObj taking a
// state that another DObj held ("steal"), and a DObj using a state whose DObj is another one ("shared").
extern "C" uint32_t __cdecl Hook_IkGetState(int ent, uint32_t dobj, int create) {
    typedef uint32_t (__cdecl* Fn)(int, uint32_t, int);
    static int log = -1; if (log < 0) log = Config_Int("ik_log", 0);
    if (!log || !dobj) return ((Fn)0x007C8330)(ent, dobj, create);
    uint32_t cached = *(uint32_t*)(dobj + 0x74);
    int c = *(signed char*)(dobj + 0x70);
    uint32_t blk = (c >= -1 && c < 8) ? ((uint32_t*)0x02B353D8)[c] : 0;
    uint32_t slot = (blk && ent >= 0 && ent < 0x12) ? blk + (uint32_t)ent * 0xF90 : 0;
    uint32_t slotUsed = slot ? *(uint32_t*)slot : 0, slotDobj = slot ? *(uint32_t*)(slot + 0x10) : 0;
    uint32_t r = ((Fn)0x007C8330)(ent, dobj, create);
    static volatile LONG nSteal, nShared, nNew;
    if (!r) return r;
    uint32_t rDobj = *(uint32_t*)(r + 0x10);
    if (r != cached) {
        bool steal = r == slot && slotUsed && slotDobj && slotDobj != dobj;
        LONG n = InterlockedIncrement(steal ? &nSteal : &nNew);
        if (n <= 60 || n % 500 == 0)
            Log("ik: %s #%ld view %d ent %d dobj %08X (client byte %d): state %08X -> %08X (block %08X)%s%08X",
                steal ? "steal" : "new", n, s_cur, ent, dobj, c, cached, r, blk, steal ? ", was dobj " : "", steal ? slotDobj : 0u);
    } else if (rDobj != dobj) {
        LONG n = InterlockedIncrement(&nShared);
        if (n <= 60 || n % 500 == 0)
            Log("ik: shared #%ld view %d ent %d dobj %08X uses state %08X pointed at dobj %08X (block %08X)",
                n, s_cur, ent, dobj, r, rDobj, blk);
    }
    return r;
}
// IK solve per DObj (0x7CA430(dobj) -> applied, from the skeleton jobs; patches ik_solve_hook1-3).
// ik_repair=1 (default): in split-screen, sometimes all of one view's player IK states (feet / weapon hand) hold
// impossible pose data at +0x178..+0x2DC (values in the thousands, world-like coordinates, where the other views
// hold model-space values near 1) and a wrong origin height at +0x2E8; the solve then pulls the left arm straight
// out to the side (2026-12-08 play test: player 1's arm in one view; 12-07's "bent left arm"). The data is
// recomputed bad on every evaluation (setting the state up again did not help; terrain IK off did not help); the
// source is not found yet. Such a state's solve is reported as not applied, so that player keeps the animation's
// pose in that view (the left hand on the gun). Verified on 12 views flagged in 3 runs. ik_log=1 counts applied /
// skipped per DObj for the state dump below (diagnosis).
static volatile LONG s_ikSolveDobj[64], s_ikSolveYes[64], s_ikSolveNo[64];
static int IkSolveSlot(uint32_t dobj) {
    for (int i = 0; i < 64; i++) if ((uint32_t)s_ikSolveDobj[i] == dobj) return i;
    for (int i = 0; i < 64; i++)
        if (!s_ikSolveDobj[i] && !InterlockedCompareExchange(&s_ikSolveDobj[i], (LONG)dobj, 0)) return i;
    return -1;
}
extern "C" int __cdecl Hook_IkSolve(uint32_t dobj) {
    int r = ((int (__cdecl*)(uint32_t))0x007CA430)(dobj) & 0xFF;
    static int log = -1; if (log < 0) log = Config_Int("ik_log", 0);
    static int repair = -1; if (repair < 0) repair = Config_Int("ik_repair", 1);
    uint32_t st = dobj ? *(uint32_t*)(dobj + 0x74) : 0;
    if (repair && st && *(uint32_t*)st && *(int*)(st + 4) < 0x12) {
        bool bad = false;
        for (uint32_t o = 0x178; o < 0x2E0 && !bad; o += 4) {
            float f = *(float*)(st + o);
            bad = f != f || f > 5000.f || f < -5000.f;
        }
        if (bad) {
            static volatile LONG n;
            LONG k = InterlockedIncrement(&n);
            if (k <= 40 || k % 200 == 0)
                Log("ik: repair #%ld view %d ent %d dobj %08X state %08X: bad cached pose, IK skipped", k, s_cur,
                    *(int*)(st + 4), dobj, st);
            if (repair >= 2) {
                ((void (__cdecl*)(uint32_t))0x007C7F40)(st);   // set the state up again from the DObj
                *(int*)(st + 0x554) = 0; *(int*)(st + 0x55C) = 0;   // and re-evaluate it on the next solve
            }
            r = 0;   // not applied: the skeleton keeps the animation's pose
        }
    }
    if (log && dobj && (uint16_t)(*(uint16_t*)(dobj + 6) - 1) < 4) {   // players only
        int i = IkSolveSlot(dobj);
        if (i >= 0) InterlockedIncrement(r ? &s_ikSolveYes[i] : &s_ikSolveNo[i]);
    }
    return r;
}
// Per-frame IK update 0x7C7AC0(cg time, localClientNum, 0), called by each player's frame (0x525150 at 0x5253B3,
// patch ik_frame_hook): passthrough. Inside a client context the frame passes 0, so the update stamps the time on
// the current client's block (entry 0 with ik_per_client); the remap below is a guard for a frame that passes its
// real number (never seen). ik_log=1 dumps each view's player states every 600 frames, ik_log=2 also writes this
// view's client infos, IK states and anim trees to t6mod_ci_v<view>.bin, t6mod_ik_v<view>.bin, t6mod_tree_v<view>.bin.
extern "C" void __cdecl Hook_IkFrame(int time, int lc, int p3) {
    static int on = -1; if (on < 0) on = Config_Int("ik_per_client", 1);
    if (on && lc > 0 && lc < 8 && lc == s_cur) {
        static int logged; if (!logged++) Log("ik: frame update for client %d runs on its own block", lc);
        lc = 0;
    }
    ((void (__cdecl*)(int, int, int))0x007C7AC0)(time, lc, p3);
    static int log = -1; if (log < 0) log = Config_Int("ik_log", 0);
    static uint32_t last[8];
    int v = s_cur & 7;
    if (log && g_mainFrames - last[v] >= 600) {   // ik_log: each view's player states (diagnosis)
        last[v] = g_mainFrames;
        uint32_t blk = *(uint32_t*)0x02B353D8;
        char buf[1200]; int n = 0;
        for (int e = 0; e < 4 && blk; e++) {
            uint8_t* s = (uint8_t*)(uintptr_t)(blk + (uint32_t)e * 0xF90);
            uint32_t d = *(uint32_t*)(s + 0x10);
            int si = d ? IkSolveSlot(d) : -1;
            n += _snprintf(buf + n, sizeof(buf) - n, " | e%d use %u ent %d dobj %08X(%08X) valid %u act %u t %d ev %d/%d f %08X solve %ld/%ld",
                e, *(uint32_t*)s, *(int*)(s + 4), d, d ? *(uint32_t*)(d + 0x74) : 0u,
                *(uint32_t*)(s + 0x14), s[0x548], *(int*)(s + 0x1C), *(int*)(s + 0x554), *(int*)(s + 0x55C),
                *(uint32_t*)(s + 0x558), si >= 0 ? s_ikSolveYes[si] : -1L, si >= 0 ? s_ikSolveNo[si] : -1L);
        }
        int freeInfo = 0;   // XAnim info pool (0x2A8F208, 0x40 each, free list from entry 0's +2; 0x789150 allocates)
        for (uint16_t i = *(uint16_t*)0x02A8F20A; i && freeInfo < 70000; i = *(uint16_t*)(0x02A8F20A + (uint32_t)i * 0x40)) freeInfo++;
        Log("ik: view %d time %d frame-arg %d block %08X anim info free %d%s", s_cur, time, lc, blk, freeInfo, buf);
        // ik_log=2: this view's client infos 0-3 (cg + 0x69A60, 0x808 each) to t6mod_ci_v<view>.bin
        if (log >= 2) {
            uint8_t* cg = *(uint8_t**)0x0105F75C;
            char fn[64]; _snprintf(fn, sizeof(fn), "t6mod_ci_v%d.bin", s_cur);
            if (FILE* f = cg ? fopen(fn, "wb") : nullptr) { fwrite(cg + 0x69A60, 0x808, 4, f); fclose(f); }
            _snprintf(fn, sizeof(fn), "t6mod_ik_v%d.bin", s_cur);   // this view's IK states 0-3
            if (FILE* f = blk ? fopen(fn, "wb") : nullptr) { fwrite((void*)(uintptr_t)blk, 0xF90, 4, f); fclose(f); }
            // and each client info's anim tree (+0x5C0): the tree's anim infos depth first (info pool 0x2A8F208,
            // 0x40 each: +2 next sibling, +4 first child), as records { u32 ent, u32 depth, u32 index, 64 bytes }
            _snprintf(fn, sizeof(fn), "t6mod_tree_v%d.bin", s_cur);
            if (FILE* f = cg ? fopen(fn, "wb") : nullptr) {
                for (uint32_t e = 0; e < 4; e++) {
                    uint32_t tree = *(uint32_t*)(cg + 0x69A60 + e * 0x808 + 0x5C0);
                    if (!tree) continue;
                    uint16_t stk[64]; uint32_t dep[64]; int sp = 0, n = 0;
                    if (*(uint16_t*)(tree + 4)) { stk[sp] = *(uint16_t*)(tree + 4); dep[sp++] = 0; }
                    while (sp && n++ < 400) {
                        uint16_t i = stk[--sp]; uint32_t d = dep[sp];
                        const uint8_t* rec = (const uint8_t*)(uintptr_t)(0x02A8F208 + (uint32_t)i * 0x40);
                        uint32_t hdr[3] = {e, d, i};
                        fwrite(hdr, 4, 3, f); fwrite(rec, 0x40, 1, f);
                        uint16_t nx = *(uint16_t*)(rec + 2), ch = *(uint16_t*)(rec + 4);
                        if (nx && sp < 64) { stk[sp] = nx; dep[sp++] = d; }
                        if (ch && sp < 64) { stk[sp] = ch; dep[sp++] = d + 1; }
                    }
                }
                fclose(f);
            }
        }
    }
}
static void IkReset(int lc) {   // a dropped client's states point at DObjs the next match frees
    if (lc > 0 && lc < 8 && s_ikBlock[lc]) memset((void*)(uintptr_t)s_ikBlock[lc], 0, kIkBlockSize);
}
// Per-player FX systems (fx_per_client=1, default). The game allocates one FX system, effect buffer and marks
// system per local client (fx_systemPool 0x20D2864, fx_systemBufferPool 0x20D286C, fx_marksSystemPool 0x20D2868;
// count at 0x20D2860, the client count the mod raises), but the PC lookup 0x5C2ED0 and every spawn / init / kill
// function read element 0 only. Inside client lc's context the three pool pointers now point at element lc, the same
// way as cgArray: each player's CG_Init sets up its own system (it used to wipe the shared one), each player's
// client scripts, entity events, weapons and impacts spawn into it, and each player's frame updates and draws it with
// their own camera and time, as on the console. Without it every effect sat in one system that each frame re-aimed
// at its own camera (culling, spawn distance and LOD followed whichever player ran last) and the map's ambient
// effects existed once per player in it.
static const uint32_t kFxPools[3] = {0x020D2864, 0x020D286C, 0x020D2868};
static const uint32_t kFxStrides[3] = {0xBE0, 0x72D00, 0x26630};
static uint32_t s_fx0[3];
int FxPerClient() { static int v = -1; if (v < 0) v = Config_Int("fx_per_client", 1); return v; }
// Renderer entity links (which world cells each entity is in; the view's cell walk culls a linked entity whose
// cells are all out of view). The renderer has them per local client: the linked flag per entity (byte array
// *0x3346500[lc]), the link data per entity (*0x34ADC98[lc]) and, in every world cell row (world 0x34CC580 +
// 0x180, 0x400 bytes per row, 2 rows per cell), a bit slice of 0x34C7620 / 32 words at lc * that size. The PC
// sets up one local client (0x5520E7) and every player's CG links as client 0, so the players shared one slice.
// Their client entities (numbers 0x400+: zbarrier pieces, client models) get numbers in the order each player's
// CG made them, so the same number is a different object per player: player 1's board piece at the depot and
// players 2-4's mystery box piece at the diner. Whoever linked last won, and the box, linked once where it stands,
// was then culled by the cells of player 1's board (invisible box after the bus ride, once zombies had torn a
// board down at the depot). lc_link_per_client=1: each player keeps their own links; slice 0 holds the active
// player's, swapped with the context (the render thread is idle here: Ctx_Set waited for it).
static void RenderLinkSwap(int from, int to) {
    static int on = -1;
    if (on < 0) on = Config_Int("lc_link_per_client", 1);
    if (!on || from < 0 || from > 3 || to < 0 || to > 3 || from == to) return;
    uint32_t w = *(uint32_t*)0x034CC580, n = *(uint32_t*)0x034C7620;
    uint8_t* linked = *(uint8_t**)0x03346500;
    uint32_t* data = *(uint32_t**)0x034ADC98;
    if (!w || !linked || !data || n < 32 || n > 0x2000 || (n / 32) * 4 > 0x400) return;
    int rows = *(int*)(w + 0x174) * 2;
    uint8_t* bits = *(uint8_t**)(w + 0x180);
    if (!bits || rows <= 0 || rows > 0x4000) return;
    uint32_t slice = (n / 32) * 4;
    size_t size = n + n * 4 + (size_t)rows * slice;
    static uint8_t* saved[4];
    static bool valid[4];
    static size_t savedSize;
    static uint32_t savedKey[4];   // world, rows, n, bits: a new map invalidates every saved state
    uint32_t key[4] = {w, (uint32_t)rows, n, (uint32_t)bits};
    if (size != savedSize || memcmp(key, savedKey, sizeof(key))) {
        for (int i = 0; i < 4; i++) { free(saved[i]); saved[i] = (uint8_t*)malloc(size); valid[i] = false; }
        savedSize = size;
        memcpy(savedKey, key, sizeof(key));
        static int logged;
        if (logged++ < 4) Log("links: per-player renderer entity links, %d cell rows, %u entities", rows, n);
    }
    if (!saved[from] || !saved[to]) return;
    uint8_t* o = saved[from];
    memcpy(o, linked, n); o += n;
    memcpy(o, data, n * 4); o += n * 4;
    for (int r = 0; r < rows; r++, o += slice) memcpy(o, bits + r * 0x400, slice);
    valid[from] = true;
    if (valid[to]) {
        const uint8_t* q = saved[to];
        memcpy(linked, q, n); q += n;
        memcpy(data, q, n * 4); q += n * 4;
        for (int r = 0; r < rows; r++, q += slice) memcpy(bits + r * 0x400, q, slice);
    } else {   // nothing linked yet for this player: unlinked entities are not cell-culled
        memset(linked, 0, n);
        memset(data, 0, n * 4);
        for (int r = 0; r < rows; r++) memset(bits + r * 0x400, 0, slice);
    }
}

// Slave lights. Client scripts make the map's lights once, for player 1 (the master, with the script-driven mixer),
// and for each other player a copy marked with makelightslave(pl). On PC the mixer table (0x106A844, 0x19C per
// light, master centity at +0) has no slave slots, so makelightslave (0x4FDAE0) drops the copy: players 2-4 kept
// the map's default light (TranZit's power-off lamps lit for them only). The mod remembers each slave and copies
// the master's light state (colour, intensity, radius: centity +0x1B0 and +0x230, as makelight sets them) each frame.
struct LightSlave { uint16_t ent; int16_t pl; uint8_t lc; int16_t master; };
static LightSlave s_lslave[1024];
static int s_nlslave = 0;

static bool LightSlavesOn() { static int on = -1; if (on < 0) on = Config_Int("lc_light_slaves", 1); return on != 0; }

static uint8_t* LightSlaveEnt(int lc, int ent) {
    uint32_t pp = Reloc_Slot(0x01060E48, lc);
    uint32_t base = pp ? *(uint32_t*)pp : 0;
    return base ? (uint8_t*)(base + (uint32_t)ent * 0x380) : nullptr;
}

// from the script VM's method call, in player lc's context, after makelightslave(pl) on client entity entref
void Light_SlaveAdd(uint32_t entref, int lc) {
    if (!LightSlavesOn() || lc <= 0 || lc >= 4 || (entref >> 16)) return;
    int ent = (int)(entref & 0xFFFF);
    uint8_t* e = LightSlaveEnt(lc, ent);
    if (!e || *(int16_t*)(e + 0x2B4) != 10) return;
    int16_t pl = *(int16_t*)(e + 0x2B8);
    int i = 0;
    while (i < s_nlslave && !(s_lslave[i].lc == lc && s_lslave[i].ent == ent)) i++;
    if (i == s_nlslave) { if (s_nlslave >= 1024) return; s_nlslave++; }
    s_lslave[i] = { (uint16_t)ent, pl, (uint8_t)lc, -1 };
    static int logged = 0;
    if (logged++ < 3) Log("lights: player %d slave light %d (entity %d) follows player 1", lc + 1, pl, ent);
}

static void LightSlaveSync() {
    if (!s_nlslave || !LightSlavesOn()) return;
    uint32_t tab = *(uint32_t*)0x0106A844; int n = *(int*)0x0106A84C;
    if (!tab || n <= 0) return;
    for (int i = 0; i < s_nlslave; i++) {
        LightSlave& s = s_lslave[i];
        uint8_t* e = LightSlaveEnt(s.lc, s.ent);
        if (!e || *(int16_t*)(e + 0x2B4) != 10 || *(int16_t*)(e + 0x2B8) != s.pl) continue;   // freed / reused
        uint8_t* m = nullptr;
        if (s.master >= 0 && s.master < n) {
            m = *(uint8_t**)(tab + s.master * 0x19C);
            if (m && *(int16_t*)(m + 0x2B8) != s.pl) m = nullptr;
        }
        if (!m) {
            s.master = -1;
            for (int k = 0; k < n; k++) {
                uint8_t* c = *(uint8_t**)(tab + k * 0x19C);
                if (c && *(int16_t*)(c + 0x2B8) == s.pl) { m = c; s.master = (int16_t)k; break; }
            }
        }
        if (!m || m == e) continue;
        memcpy(e + 0x1B0, m + 0x1B0, 0x14);
        memcpy(e + 0x230, m + 0x230, 0x14);
    }
}

// LUI pools. Elements come from a static pool of 0xC00 (0x31708D0) and, when that is full, from an overflow pool
// *0x31708C4 ("LUIFrontendElements", same layout: 0xC00 x 0x148, free list next[i] at +0xF6000, head and
// generation at +0xF7800 = 0x0C010000); animation states likewise (static 0x3268100?, overflow *0x31708C8,
// 0xE40 entries, next at +0xB2200, +0xB3E80 = 0x0E410000). The game makes the overflow pools only in the menus
// (0x9359E0) and frees them on entering a match (0x935A60 -> 0x929600). One player's HUD fits the static pool;
// four HUDs on Mob of the Dead and Origins did not: Com_Error "Failed to allocate from element pool" in player
// 4's context ended the match. In a match the mod gives the game overflow pools of its own (lui_overflow_pools,
// 1), built the way 0x92BDB0 builds them. Only while the game has none (pointer 0: no element lives in one);
// the menus replace the pointers with their own again.
static void LuiPoolStatic(uint8_t* p, uint32_t freeOfs, int n, uint32_t headOfs) {
    memset(p, 0, freeOfs);
    for (int i = 0; i < n; i++) *(uint16_t*)(p + freeOfs + i * 2) = (uint16_t)(i + 1);
    *(uint32_t*)(p + headOfs) = (uint32_t)(n + 1) << 16;   // head 0, generation n + 1
}
static void LuiOverflowPools() {
    static int on = -1; if (on < 0) on = Config_Int("lui_overflow_pools", 1);
    if (!on || !*(uint32_t*)0x031708A0) return;   // no LUI state
    static uint8_t* el = nullptr; static uint8_t* st = nullptr;
    if (!*(uint8_t**)0x031708C4) {
        if (!el) el = (uint8_t*)VirtualAlloc(nullptr, 0xF7808, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (el) { LuiPoolStatic(el, 0xF6000, 0xC00, 0xF7800); *(uint8_t**)0x031708C4 = el; }
        static int n = 0; if (n++ < 4) Log("lui: overflow element pool %s (3072 more HUD elements)", el ? "added" : "NOT added");
    }
    if (!*(uint8_t**)0x031708C8) {
        if (!st) st = (uint8_t*)VirtualAlloc(nullptr, 0xB3E88, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (st) { LuiPoolStatic(st, 0xB2200, 0xE40, 0xB3E80); *(uint8_t**)0x031708C8 = st; }
    }
}

// Dvars written by client scripts: one value per local client. Client scripts run once per player, and the
// console's own scripts change dvars from there as if they had the machine to themselves (Mob of the Dead's
// player_lightning: n = getdvarfloat("r_lightTweakSunLight"), raise it, lerp it back to n). Shared, one player's
// loop read the value while another player's flash had it raised and "restored" that: the sun stayed three
// times as bright for the rest of the match. A dvar is added here on its first client-script setdvar /
// setsaveddvar (lcn.cpp); from then on each context sees its own value (swapped in Ctx_Set). Writes from the
// game's server scripts go to every player's value. Strings are left shared (the value is a pointer).
static const int kMaxClDvars = 64;
static uint32_t s_clDvar[kMaxClDvars];
static uint8_t s_clDvarVal[kMaxClDvars][8][16];
static volatile int s_clDvarN = 0;
static bool ClDvarPod(uint32_t d) { int t = *(int*)(d + 0x10); return t >= 1 && t <= 12 && t != 8; }
static int ClDvarFind(uint32_t d) { for (int i = 0; i < s_clDvarN; i++) if (s_clDvar[i] == d) return i; return -1; }
void ClDvar_ClientWrite(uint32_t d) {   // before a client script's setdvar / setsaveddvar on d (main thread)
    if (!d || !ClDvarPod(d) || ClDvarFind(d) >= 0 || s_clDvarN >= kMaxClDvars) return;
    int i = s_clDvarN;
    for (int k = 0; k < 8; k++) memcpy(s_clDvarVal[i][k], (void*)(d + 0x18), 16);
    s_clDvar[i] = d;
    s_clDvarN = i + 1;
    Log("dvar %s: one value per player from now on (client script write in context %d)", *(const char**)d, s_cur);
}
void ClDvar_ServerWrote(uint32_t d) {   // after a server script's setdvar / setsaveddvar on d
    int i = d ? ClDvarFind(d) : -1;
    if (i < 0) return;
    for (int k = 0; k < 8; k++) memcpy(s_clDvarVal[i][k], (void*)(d + 0x18), 16);
}
bool ClDvar_Get(uint32_t d, int lc, void* out16) {   // lc's value (the live one if lc is current)
    int i = d ? ClDvarFind(d) : -1;
    if (i < 0 || lc < 0 || lc > 7) return false;
    memcpy(out16, lc == s_cur ? (void*)(d + 0x18) : (void*)s_clDvarVal[i][lc], 16);
    return true;
}
static void ClDvarSwap(int from, int to) {
    for (int i = 0; i < s_clDvarN; i++) {
        uint32_t d = s_clDvar[i];
        memcpy(s_clDvarVal[i][from & 7], (void*)(d + 0x18), 16);
        memcpy((void*)(d + 0x18), s_clDvarVal[i][to & 7], 16);
    }
}

static void FxSwap(int lc) {   // called with the old context left and s_fx0 holding element 0
    if (!FxPerClient()) return;
    int n = *(int*)0x020D2860;
    if (lc >= n) {
        static int warned; if (warned++ < 3) Log("fx: only %d FX systems, client %d shares system 0", n, lc);
        lc = 0;
    }
    for (int i = 0; i < 3; i++)
        if (s_fx0[i]) *(uint32_t*)kFxPools[i] = s_fx0[i] + (uint32_t)lc * kFxStrides[i];
    static uint32_t logged;
    if (lc && logged != s_fx0[0]) {
        logged = s_fx0[0];
        Log("fx: per-client systems on (%d allocated, system 0 at %08X, client %d's at %08X)", n, s_fx0[0], lc,
            *(uint32_t*)kFxPools[0]);
    }
}

// perf log (shot.cpp PerfTick): time the main thread spent waiting for the renderer before a context switch
uint64_t g_perfCtxWaitTicks = 0;
unsigned g_perfCtxTimeouts = 0;
bool Ctx_Set(int lc) {
    if (s_max < 2 || lc < 0 || lc >= s_max) return false;
    if (lc == s_cur) return true;
    // Render jobs (dobj_skel / dobj_skin / model_skel on the JQ workers) call client code that reads the
    // relocated fields and the cl/cg block pointers; switching under them crashed a worker (0x7C9463 via
    // 0x55A6D0). Wait until they are idle, as the frontend handoff does (0x41C740 -> 0x752F70).
    static int waitJobs = -1;
    if (waitJobs < 0) waitJobs = Config_Int("ctx_wait_jobs", 1);
    // The render thread runs a submitted view's frontend (R_AddDObjSurfacesCamera -> dobj_skin jobs -> 0x55A760,
    // which reads the cl block pointer) after the handoff returned, so idle jobs at this moment are not enough
    // (crash 0x7CA27C): first wait until the render thread has drawn the last submitted view (Hook_Rb2D).
    if (waitJobs && GetCurrentThreadId() == g_mainTid) {
        DWORD t0 = GetTickCount();
        LARGE_INTEGER q0; QueryPerformanceCounter(&q0);
        while (g_viewPendingFd) {
            if (GetTickCount() - t0 > 250) {
                static int warned; if (warned++ < 5) Log("ctx: render thread did not finish view data %08X in 250 ms", g_viewPendingFd);
                g_viewPendingFd = 0; g_perfCtxTimeouts++; break;
            }
            Sleep(0);
        }
        int spins = 0;
        while (!((int (__cdecl*)(void))0x00752F70)()) {
            Sleep(0);
            if (++spins > 200000) { static int w; if (w++ < 5) Log("ctx: render jobs still busy after %d spins", spins); g_perfCtxTimeouts++; break; }
        }
        LARGE_INTEGER q1; QueryPerformanceCounter(&q1);
        g_perfCtxWaitTicks += (uint64_t)(q1.QuadPart - q0.QuadPart);
        if (s_lastViewLc >= 0) { SkelStat(s_lastViewLc); s_lastViewLc = -1; }
    }
    uint32_t c = 0;
    if (lc) {
        c = Controller(lc);
        if ((int)c < 0 || c >= (uint32_t)Reloc_Slots()) c = (uint32_t)lc;   // no controller yet: use the same index
    }
    static uint32_t delta[64];
    int na = Reloc_ArrayCount();
    for (int k = 0; k < na && k < 64; k++) {
        uint32_t b, sz, sp, nb; const char *kind, *name;
        Reloc_ArrayInfo(k, &b, &sz, &sp, &kind, &name, &nb);
        delta[k] = !strcmp(kind, "CTRL") ? c : (uint32_t)lc;
    }
    if (s_cur == 0) AcquireSRWLockExclusive(&s_ctxLock);   // entering a client lc context
    // leave the old context first: restore g_localClients[s_cur] and the block pointers
    if (s_cur) {
        uint32_t e = Reloc_Slot(kGLocalClients, s_cur);
        *(uint32_t*)(e + 4) = s_saved[0];
        *(uint32_t*)(e + 8) = s_saved[1];
    } else {
        for (int i = 0; i < kNumBlocks; i++) s_blk[i] = *(uint32_t*)kBlocks[i].ptr;
        s_qport0 = *(uint32_t*)kNetQport;
        for (int i = 0; i < 3; i++) s_fx0[i] = *(uint32_t*)kFxPools[i];
    }
    if (!Reloc_Repoint(delta)) {
        Log("ctx: repoint to client %d failed (needs reloc_slots >= %d + max_local_clients)", lc, lc);
        if (s_cur) {   // re-enter the old context's g_localClients view
            uint32_t e = Reloc_Slot(kGLocalClients, s_cur);
            *(uint32_t*)(e + 4) = 0;
            *(uint32_t*)(e + 8) = 0;
        } else {
            ReleaseSRWLockExclusive(&s_ctxLock);
        }
        return false;
    }
    if (lc) {
        uint32_t e = Reloc_Slot(kGLocalClients, lc);
        s_saved[0] = *(uint32_t*)(e + 4);
        s_saved[1] = *(uint32_t*)(e + 8);
        *(uint32_t*)(e + 4) = 0;
        *(uint32_t*)(e + 8) = 0;
    }
    for (int i = 0; i < kNumBlocks; i++)
        if (s_blk[i]) *(uint32_t*)kBlocks[i].ptr = s_blk[i] + (uint32_t)lc * kBlocks[i].stride;
    // net_qport: the client code adds the (folded, now 0) client number to it for the netchan (0x5548D0)
    *(uint32_t*)kNetQport = s_qport0 + (uint32_t)lc;
    FxSwap(lc);
    // HUD visibility bits (0x28A5F28, 8 bytes per local client, not in the relocated arrays): inside a context
    // the game uses entry 0, so each client keeps its own copy there while its context is active. Shared, the
    // first client to see a change (hud_visible after the intro) took the hud_update_bit event and the other's
    // HUD stayed hidden (player 1's points and ammo missing in some runs).
    {
        uint64_t* vb = (uint64_t*)0x028A5F28;
        s_visBits[s_cur & 7] = *vb;
        *vb = s_visBits[lc & 7];
    }
    RenderLinkSwap(s_cur, lc);
    // The points HUD (0x94DDB0 -> 0x94CAF0 "hud_update_competitive_scoreboard") compares each player's score
    // with that cache and sends the event only on a change, so shared, the first client to see a change took it
    // and the others' HUDs kept the old points (players 2 and 4 stuck at 500). Same per-client swap.
    memcpy(s_scoreCache[s_cur & 7], (const void*)kScoreCache, kScoreCacheSize);
    memcpy((void*)kScoreCache, s_scoreCache[lc & 7], kScoreCacheSize);
    // The burn screen effect (setburn 0x4B0430) keeps its start and end time there. Each client's frame checks
    // the end (0x4B23C0) and stops the effect (0x4B0480: clears the timer, fades the cg's flame overlay out).
    // Shared, client 0's check found client k's burn over first and cleared it while stopping its own (unlit)
    // overlay, so client k's overlay never got its stop: a burning player's view stayed orange for good.
    memcpy(s_burnState[s_cur & 7], (const void*)kBurnState, kBurnStateSize);
    memcpy((void*)kBurnState, s_burnState[lc & 7], kBurnStateSize);
    // The UI's active menu (0x2875EB0 + 0x21D0: 0 none, 3 in-game menu of the player who paused, 0x19 the
    // "paused" menu of the others). The console keeps one per local client (UI_SetActiveMenu 0x70D390 opens 3
    // for the pauser and 0x19 for everyone else, closes them all together); PC's 0x705640 returns the one block
    // for every client. Each client has its own value here, so the console's split pause works per context.
    {
        s_uiMenu[s_cur & 7] = *(int*)kUiActiveMenu;
        *(int*)kUiActiveMenu = s_uiMenu[lc & 7];
    }
    IkSwap(s_cur, lc);
    ClDvarSwap(s_cur, lc);
    s_cur = lc;
    if (lc == 0) ReleaseSRWLockExclusive(&s_ctxLock);
    return true;
}

// SCR_UpdateFrame's CL_IsLocalClientActive (patches viewport_*_active_hook)
// End of the game in one full-screen view (endgame_fullscreen=1). On the console every view shows the game over
// text and the intermission camera in its own view; all players get the same intermission camera, so
// the mod shows client 0's view alone once the intermission starts. Our _globallogic.gsc sets the dvar
// t6mod_endgame (registered here: Dvar_RegisterInt 0x757B90(name, default, min, max, flags, desc)) to 1 when the
// intermission starts and to 0 when a match starts.
static uint32_t s_endDvar = 0;
static bool s_endSolo = false;
static bool s_soloView = false;   // only client 0's view, full screen: end of game or pause menu
bool Pause_Solo(void);           // pads.cpp
bool Lc_Connected(int lc) { return lc >= 1 && lc < 8 && s_conn[lc] && State(lc) == 10; }
static void EndGameUpdate(void) {
    static int on = -1;
    if (on < 0) on = Config_Int("endgame_fullscreen", 1);
    bool pause = Pause_Solo();
    static bool pausePrev = false;
    if (pause != pausePrev) Log("pause: %s", pause ? "one full-screen view (client 0)" : "split views");
    pausePrev = pause;
    s_soloView = s_endSolo || pause;
    // t6mod_luihud (read by our _globallogic.gsc): 1 when players 2-4 get the game's own HUD (lui_per_client=1),
    // so their script HUD keeps only the ammo
    static uint32_t luiDvar = 0;
    if (!luiDvar)
        luiDvar = ((uint32_t (__cdecl*)(const char*, int, int, int, int, const char*))0x00757B90)(
            "t6mod_luihud", LuiPerClient() ? 1 : 0, 0, 1, 0, "t6mod: players 2-4 have the game's HUD");
    // t6mod_mark (test, set by our _globallogic.gsc as the match start flags fire): logged with a timestamp
    static uint32_t markDvar = 0; static int markPrev = 0;
    if (!markDvar)
        markDvar = ((uint32_t (__cdecl*)(const char*, int, int, int, int, const char*))0x00757B90)(
            "t6mod_mark", 0, 0, 1000, 0, "t6mod: match start marker (test)");
    if (markDvar) {
        int m = ((int (__cdecl*)(uint32_t))0x00755DA0)(markDvar);
        if (m != markPrev) { Log("mark: %d", m); markPrev = m; }
    }
    if (!on) return;
    if (!s_endDvar)
        s_endDvar = ((uint32_t (__cdecl*)(const char*, int, int, int, int, const char*))0x00757B90)(
            "t6mod_endgame", 0, 0, 1, 0, "t6mod: game over, show one full-screen view");
    bool solo = s_endDvar && State(0) == 10 && ((int (__cdecl*)(uint32_t))0x00755DA0)(s_endDvar) != 0;
    if (solo != s_endSolo) Log("endgame: %s", solo ? "one full-screen view (client 0)" : "split views");
    s_endSolo = solo;
    s_soloView = s_endSolo || pause;
}

// "Is this a split-screen game": 2+ local players in the game (PS3 IsSplitscreen 0x6448e0: more than one active
// local client). Updated every main frame; read by the issplitscreen builtins (patches issplitscreen_hook_gsc,
// issplitscreen_hook_csc, issplitscreen_player_hook). issplitscreen_scripts=0 keeps the PC's "false".
extern "C" { volatile unsigned char g_splitNow = 0; volatile unsigned char g_splitPlayer = 0; }
// Shellshock screen effect with 2+ views: a shock's "blurred" / "flashed" screen blend saves the screen into one
// image (RC_SAVE_SCREEN) and blends it over the view for the shock's duration. Every view is drawn full screen and
// then composed, so all views save into and blend from the same image: a shocked view showed another player's
// frame (player 2 saw player 1's third-person spectator camera when a burning zombie exploded next to them).
// While 2+ players are in the game the shocks use the game's own screen type "none" (view kick, sound and slowed
// aim stay); the parsed shocks are bg shock params 0x314CAE8 + i * 0x204 (16), screen type at +0x10
// (0 blurred, 1 flashed, 2 none). shock_screen_split=0 keeps the blend.
static void ShockScreenUpdate(bool split) {
    static int on = -1;
    if (on < 0) on = Config_Int("shock_screen_split", 0) == 0;
    if (!on) return;
    static int saved[16];
    static bool mine[16];
    static bool active = false;
    int* t0 = (int*)(0x0314CAE8 + 0x10);
    if (split) {
        int changed = 0;
        for (int i = 0; i < 16; i++) {
            int* t = (int*)((uint8_t*)t0 + i * 0x204);
            if (*t != 2) { saved[i] = *t; mine[i] = true; *t = 2; changed++; }   // (re)loaded at map start: set again
        }
        if (changed && !active) Log("shock: screen blend off while 2+ players are in the game (%d shocks)", changed);
        active = true;
    } else if (active) {
        for (int i = 0; i < 16; i++)
            if (mine[i]) { *(int*)((uint8_t*)t0 + i * 0x204) = saved[i]; mine[i] = false; }
        active = false;
        Log("shock: screen blend restored (1 player)");
    }
}

// issplitscreen_mask (debug): which hooks answer "split": 1 GSC builtin, 2 CSC builtin, 4 player method
static int SplitMask(void) { static int m = -1; if (m < 0) m = Config_Int("issplitscreen_mask", 7); return m; }
static void SplitNowUpdate(void) {
    static int on = -1;
    if (on < 0) on = Config_Int("issplitscreen_scripts", 1);
    int n = State(0) == 10 ? 1 : 0;
    for (int k = 1; k < s_max && k < 4; k++) if (s_conn[k] && State(k) == 10) n++;
    unsigned char v = on && n >= 2;
    if (v != g_splitNow) Log("issplitscreen: %s (%d local players in the game)", v ? "true" : "false", n);
    g_splitNow = v;
    g_splitPlayer = (SplitMask() & 4) ? v : 0;
    ShockScreenUpdate(v);
}
extern "C" unsigned char __cdecl Hook_IsSplitscreen(void) { return (SplitMask() & 1) ? g_splitNow : 0; }
extern "C" unsigned char __cdecl Hook_IsSplitscreenCsc(void) { return (SplitMask() & 2) ? g_splitNow : 0; }
// splice over `cmp byte ptr [eax+edx+0x40288], 0` in self issplitscreen(): the following je reads our flags
extern "C" __attribute__((naked)) void Hook_IsSplitscreenPlayer(void) {
    __asm__ volatile("cmpb $0, _g_splitPlayer\n\tret");
}

extern "C" unsigned char __cdecl Hook_ClientActiveInGame(int lc) {
    unsigned char a = ((unsigned char (__cdecl*)(int))0x00966740)(lc);
    if (!a || lc == 0 || s_cur != 0) return a;
    if (s_soloView) return 0;
    return State(lc) == 10;
}

// Model lighting slot lookup for scene DObjs (patch mlight_share_hook, 0x409780 -> 0x457960). Each local player
// keeps its own lighting handle per entity, so every view took its own slot for the same model; a slot is computed
// once and then reused while the model stands still. On TranZit (2026-12-08) idle zombies and players were black in
// views 2-4 and lit in view 1, even in two views watching from the same camera: their own slots held no usable
// light (same light result as view 1's slot, black on screen). mlight_share=1 (default): a model at exactly the same
// position (and with the same radius flag, which the lighting uses) as one looked up in the last 2 frames gets
// that slot handed in first, so 0x457960 reuses it: one slot per model for all views, as with one player. A model
// that moved gets a new slot as before (0x457960 checks the slot's stored position). mlight_log=1: diagnosis log.
int MlGpuCompare(const uint16_t* slots, int n, char* out, int outsz);   // shot.cpp
struct MlNew { uint16_t slot; uint8_t view, checked; uint32_t frame; int ent; float x, y, z; };
static MlNew g_mlNew[4096];
static volatile LONG g_mlNewN = 0;
static LONG g_mlChecked = 0;
// mlight_log: before a view's 3D stage, how many slots made new since the last check have no data in the upload
// staging copy (a written texel always has alpha 0xFF)
static void MlCheckStaging(uint32_t view) {
    const uint8_t* st = *(const uint8_t* const*)0x03954E5C;
    uint32_t w = *(uint32_t*)0x03954E70;
    if (!st || !w) return;
    // the slots missing at the previous check: data now? patch in which list?
    static uint16_t prev[64]; static int nprev = 0;
    {
        uint32_t bfd = *(uint32_t*)0x0350C884, fr = *(uint32_t*)0x033487D8;
        uint32_t nb = bfd ? *(uint32_t*)(bfd + 0x462C68) : 0, nf = fr ? *(uint32_t*)(fr + 0x462C68) : 0;
        char c[300]; int co = 0; c[0] = 0;
        for (int j = 0; j < nprev; j++) {
            uint32_t s = prev[j] - 1u;   // patches and texels use slot - 1 (0x457960 returns index + 1)
            uint32_t v = *(const uint32_t*)(st + ((s >> 5) & 0x7FFFFFC) * w + (s & 0x7F) * 16);
            int wb = -1, wf = -1;
            for (uint32_t k = 0; k < nb && k < 0x1000; k++) if (*(uint16_t*)(bfd + 0xDEC68 + k * 900) == s) { wb = k; break; }
            for (uint32_t k = 0; k < nf && k < 0x1000 && fr != bfd; k++) if (*(uint16_t*)(fr + 0xDEC68 + k * 900) == s) { wf = k; break; }
            if (co < 250) co += _snprintf(c + co, sizeof(c) - co, " %u(%s b%d/%u f%d/%u)", s, v ? "data" : "none", wb, nb, wf, nf);
        }
        static int pn = 0;
        if (nprev && pn < 300) { pn++; Log("mlcheck:   earlier missing, now:%s", c); }
        nprev = 0;
    }
    static int lvB = -1; if (lvB < 0) lvB = Config_Int("mlight_log", 0);
    LONG end = g_mlNewN, total = 0, zero = 0, other = 0;
    if (end - g_mlChecked > 4000) g_mlChecked = end - 4000;
    char b[300]; int o = 0;
    for (LONG i = g_mlChecked; i < end; i++) {
        MlNew& e = g_mlNew[i & 4095];
        uint32_t s = e.slot - 1u;
        uint32_t v = *(const uint32_t*)(st + ((s >> 5) & 0x7FFFFFC) * w + (s & 0x7F) * 16);
        total++;
        if (lvB >= 3 && g_mainFrames % 20 == 0) {
            // mlight_log=3: the block's mean colour (4x4x4 RGBA8 texels: 16 bytes per slot column, 4 rows, 4 slices)
            uint32_t sum[3] = {0, 0, 0};
            for (int zz = 0; zz < 4; zz++) for (int yy = 0; yy < 4; yy++) {
                const uint8_t* t = st + zz * 524288u + (((s >> 5) & 0x7FFFFFC) + yy) * w + (s & 0x7F) * 16;
                for (int xx = 0; xx < 4; xx++) { sum[0] += t[xx * 4]; sum[1] += t[xx * 4 + 1]; sum[2] += t[xx * 4 + 2]; }
            }
            static int bn = 0;
            if (bn++ < 3000) Log("mlbright: f%u view %u ent %d org %.0f %.0f %.0f slot %u mean %u %u %u", e.frame, e.view, e.ent, e.x, e.y, e.z, s + 1, sum[0] / 64, sum[1] / 64, sum[2] / 64);
        }
        if (!v) {
            zero++;
            if (nprev < 64) prev[nprev++] = (uint16_t)(s + 1);
            // where is its patch? b = backend data's list, f = front-end data's list (index / count)
            uint32_t bfd = *(uint32_t*)0x0350C884, fr = *(uint32_t*)0x033487D8;
            int wb = -1, wf = -1; uint32_t nb = bfd ? *(uint32_t*)(bfd + 0x462C68) : 0, nf = fr ? *(uint32_t*)(fr + 0x462C68) : 0;
            for (uint32_t k = 0; k < nb && k < 0x1000; k++) if (*(uint16_t*)(bfd + 0xDEC68 + k * 900) == s) { wb = k; break; }
            for (uint32_t k = 0; k < nf && k < 0x1000 && fr != bfd; k++) if (*(uint16_t*)(fr + 0xDEC68 + k * 900) == s) { wf = k; break; }
            if (o < 250) o += _snprintf(b + o, sizeof(b) - o, " %u(v%u f%u b%d/%u f%d/%u)", s, e.view, e.frame, wb, nb, wf, nf);
        }
        if (e.view != view) other++;
    }
    // mlight_log=2: also the GPU atlas for this view's new slots
    static int lv = -1; if (lv < 0) lv = Config_Int("mlight_log", 0);
    if (lv >= 2) {
        uint16_t sl[256]; int k = 0;
        for (LONG i = g_mlChecked; i < end && k < 256; i++) sl[k++] = g_mlNew[i & 4095].slot;
        char gb[300];
        int bad = MlGpuCompare(sl, k, gb, sizeof(gb));
        static int gn = 0;
        if ((bad || g_mainFrames % 120 == 0) && gn < 600) { gn++; Log("mlgpu: f%u view %u: %d new slots, %d differ on the GPU:%s", g_mainFrames, view, k, bad, gb); }
    }
    g_mlChecked = end;
    static int n = 0;
    if ((zero || g_mainFrames % 120 == 0) && n < 600) { n++;
        b[o] = 0;
        Log("mlcheck: f%u backend view %u: %ld new slots (%ld other views), %ld without data:%s", g_mainFrames, view, total, other, zero, zero ? b : ""); }
}
// main frame in which each lighting slot (1..8192) was last given out new
static uint32_t s_slotFrame[8193];
// true when a model lighting slot's atlas block (CPU copy 0x3954E5C, 4x4x4 RGBA8 texels) holds nothing: every
// texel the upload writes has a non-zero alpha
static bool MlSlotEmpty(uint32_t slot) {
    const uint8_t* st = *(const uint8_t* const*)0x03954E5C;
    uint32_t w = *(uint32_t*)0x03954E70, s = slot - 1u;
    if (!st || !w) return false;
    for (int z = 0; z < 4; z++) for (int y = 0; y < 4; y++) {
        const uint32_t* t = (const uint32_t*)(st + z * 524288u + (((s >> 5) & 0x7FFFFFC) + y) * w + (s & 0x7F) * 16);
        if (t[0] | t[1] | t[2] | t[3]) return false;
    }
    return true;
}
struct MlShare { uint32_t x, y, z, frame; uint16_t slot; uint8_t flag; };
static MlShare s_mlShare[1024];
extern "C" uint32_t __cdecl Hook_MLightLookup(float* org, float radius, uint32_t useRadius, uint16_t* handle, uint32_t* out) {
    static int share = -1; if (share < 0) share = Config_Int("mlight_share", 1);
    uint32_t bx, by, bz; memcpy(&bx, &org[0], 4); memcpy(&by, &org[1], 4); memcpy(&bz, &org[2], 4);
    uint8_t flag = (uint8_t)(useRadius & 0xFF);
    uint32_t hsh = (bx * 73856093u ^ by * 19349663u ^ bz * 83492791u ^ flag) & 1023;
    bool on2 = share && handle && g_splitNow;
    if (on2) {
        MlShare e = s_mlShare[hsh];
        if (e.x == bx && e.y == by && e.z == bz && e.flag == flag && g_mainFrames - e.frame <= 2 && e.slot) *handle = e.slot;
    }
    uint16_t before = handle ? *handle : 0;
    typedef uint32_t (__cdecl* Lookup_t)(float*, float, uint32_t, uint16_t*, uint32_t*);
    uint32_t r = ((Lookup_t)0x00457960)(org, radius, useRadius, handle, out);
    // mlight_refill=1: a reused slot whose atlas block was never written (its patch was lost, seen for models that
    // stood still from the first frames of a split-screen match: black in views 2-4 for the whole time) gets a
    // new slot, so its lighting is computed and uploaded again. Slots made in the last few frames may still be
    // waiting for their upload and are left alone.
    static int refill = -1; if (refill < 0) refill = Config_Int("mlight_refill", 1);
    if (r && r <= 8192) {
        if (r != before) s_slotFrame[r] = g_mainFrames;
        else if (refill && handle && g_splitNow && g_mainFrames - s_slotFrame[r] > 4 && MlSlotEmpty(r)) {
            *handle = 0;
            uint32_t r2 = ((Lookup_t)0x00457960)(org, radius, useRadius, handle, out);
            static volatile LONG nr = 0;
            if (InterlockedIncrement(&nr) <= 50) Log("mlight: slot %u had no lighting data, recomputed as slot %u (view %u)", r, r2, *(uint32_t*)0x03509DD0);
            if (r2 && r2 <= 8192) s_slotFrame[r2] = g_mainFrames;
            before = 0;
            r = r2;
        }
    }
    if (on2 && r) { MlShare e = {bx, by, bz, g_mainFrames, (uint16_t)r, flag}; s_mlShare[hsh] = e; }
    static int on = -1; if (on < 0) on = Config_Int("mlight_log", 0);
    static volatile LONG n = 0;
    if (on && g_mainFrames % 600 == 0) {
        static uint32_t lastF; if (lastF != g_mainFrames) { lastF = g_mainFrames;
        const uint32_t* g = (const uint32_t*)0x03954E00;
        Log("ml pool: base %u words %u start %u full %u | tex dwords %u e70 %u | static used %u | e5c %08X e6c %08X",
            g[1], g[0x54 / 4], g[0x58 / 4], g[0x30 / 4], g[0x74 / 4], g[0x70 / 4], *(uint32_t*)0x03954C84, g[0x5C / 4], g[0x6C / 4]); }
    }
    if (on && handle && r && r != before) {
        LONG i = InterlockedIncrement(&g_mlNewN) - 1;
        MlNew e = {(uint16_t)r, (uint8_t)*(uint32_t*)0x03509DD0, 0, g_mainFrames, *(int*)((uint8_t*)org + 0x74), org[0], org[1], org[2]};
        g_mlNew[i & 4095] = e;
    }
    if (on && handle && r && r != before && n < 400) {
        // a newly computed slot: its CPU-side record (13 floats at 0x3954E2C + (slot - base - 1) * 0x34)
        const uint32_t* g = (const uint32_t*)0x03954E00;
        const float* rec = (const float*)(g[0x2C / 4] + (r - g[1] - 1) * 0x34);
        InterlockedIncrement(&n);
        Log("mlnew: f%u view %u org %.0f %.0f %.0f slot %u out %08X rec %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f",
            g_mainFrames, *(uint32_t*)0x03509DD0, org[0], org[1], org[2], r, out ? *out : 0,
            rec[0], rec[1], rec[2], rec[3], rec[4], rec[5], rec[6], rec[7], rec[8], rec[9], rec[10], rec[11], rec[12]);
    }
    if (on && n < 4000 && g_mainFrames % 60 < 2) {
        InterlockedIncrement(&n);
        Log("ml: f%u view %u ent %d org %.0f %.0f %.0f r %.1f u %d h %p %u -> %u out %08X ret %u", g_mainFrames,
            *(uint32_t*)0x03509DD0, *(int*)((uint8_t*)org + 0x74), org[0], org[1], org[2], radius, useRadius & 0xFF,
            (void*)handle, before, handle ? *handle : 0, out ? *out : 0, r);
    }
    return r;
}

// diagnosis (patch dobj_surfs_hook, mlight_log>=1): where each drawn DObj's surface record (+0x6C) lives
extern "C" void __cdecl Hook_DObjSurfs(uint8_t* m, uint32_t slot, uint32_t b0, uint32_t a4, uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8) {
    static int on = -1; if (on < 0) on = Config_Int("mlight_log", 0);
    if (on) {
        static volatile LONG cnt[8][2];
        static volatile LONG n = 0;
        uint32_t v = *(uint32_t*)0x03509DD0 & 7, fd = *(uint32_t*)0x033487D8, rec = *(uint32_t*)(m + 0x6C);
        int in = rec >= fd && rec < fd + 0x48BF00;
        InterlockedIncrement(&cnt[v][in]);
        if (n < 300 && g_mainFrames % 200 == 0) {
            InterlockedIncrement(&n);
            // the slot's atlas block now (CPU copy): mean RGB and alpha
            uint32_t sum[4] = {0, 0, 0, 0};
            const uint8_t* stg = *(const uint8_t* const*)0x03954E5C; uint32_t w = *(uint32_t*)0x03954E70;
            uint32_t si = (slot & 0xFFFF) - 1u;
            if (stg && w && (slot & 0xFFFF))
                for (int zz = 0; zz < 4; zz++) for (int yy = 0; yy < 4; yy++) {
                    const uint8_t* tx = stg + zz * 524288u + (((si >> 5) & 0x7FFFFFC) + yy) * w + (si & 0x7F) * 16;
                    for (int xx = 0; xx < 4; xx++) for (int c = 0; c < 4; c++) sum[c] += tx[xx * 4 + c];
                }
            Log("dobj:   slot %u block mean %u %u %u a %u", slot & 0xFFFF, sum[0] / 64, sum[1] / 64, sum[2] / 64, sum[3] / 64);
            uint16_t ov = *(uint16_t*)(m + 0x80), ov2 = *(uint16_t*)(m + 0x82);
            const uint32_t* t = ov ? (const uint32_t*)(fd + (ov + 0x462D8u) * 0x10) : nullptr;
            const float* o = (const float*)m;
            Log("dobj: f%u view %u m %p org %.0f %.0f %.0f slot %u b0 %02X ov %u/%u (%02X %02X) entry %08X %08X %08X %08X", g_mainFrames, v,
                (void*)m, o[0], o[1], o[2], slot & 0xFFFF, b0 & 0xFF, ov, ov2, m[0x88], m[0x89],
                t ? t[0] : 0, t ? t[1] : 0, t ? t[2] : 0, t ? t[3] : 0);
        }
        static uint32_t lastF;
        if (g_mainFrames % 600 == 0 && lastF != g_mainFrames) { lastF = g_mainFrames;
            Log("dobj counts (outside/inside) by view: %ld/%ld %ld/%ld %ld/%ld %ld/%ld %ld/%ld", cnt[0][0], cnt[0][1], cnt[1][0], cnt[1][1],
                cnt[2][0], cnt[2][1], cnt[3][0], cnt[3][1], cnt[4][0], cnt[4][1]); }
    }
    ((void (__cdecl*)(uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))0x004127B0)(m, slot, b0, a4, a5, a6, a7, a8);
}

// The FOV calculation's cg_fov read (patch fov_per_client_hook): the game keeps one cg_fov for all local players
// and sets it to cg_fov_default_thirdperson while any player's camera is third person. Each player gets the
// value for their own camera: third person -> cg_fov_default_thirdperson; first person -> cg_fov, or
// cg_fov_default when cg_fov holds the third-person value another player's camera put there.
extern "C" float __cdecl Hook_FovRead(uint32_t dvar) {
    typedef float (__cdecl* GetF)(uint32_t);
    GetF get = (GetF)0x00755EB0;
    float v = get(dvar);
    static int on = -1; if (on < 0) on = Config_Int("fov_per_client", 1);
    uint32_t cg = *(uint32_t*)0x0105F75C;
    uint32_t dTp = *(uint32_t*)0x0293A898, dDef = *(uint32_t*)0x0293A8C0;
    if (!on || !cg || !dTp || !dDef) return v;
    bool tp = *(uint8_t*)(cg + 0x4812C) || *(uint8_t*)(cg + 0x4809C);
    float fTp = get(dTp), fDef = get(dDef);
    float out = tp ? fTp : ((v == fTp && fDef != fTp) ? fDef : v);
    static bool prevTp[8]; static float prevOut[8];
    int c = s_cur >= 0 && s_cur < 8 ? s_cur : 0;
    if (tp != prevTp[c] || out != prevOut[c]) {
        Log("fov: client %d %s camera, cg_fov %.1f -> %.1f", s_cur, tp ? "third-person" : "first-person", v, out);
        prevTp[c] = tp; prevOut[c] = out;
    }
    return out;
}

// Last input device (patches last_input_hook_*): Input_SetLastInput 0x6BE510(localClient, device) changes a
// player's device (g_localClients +0x14: 0 gamepad, 1/2 mouse, 3 keyboard) once the new one was seen for 200 ms.
// Its timer 0xC9026C is a single global, cleared by any call that names a player's current device: with several
// local players, the others' input cleared it every frame and no player's device could change while anyone else
// played. Player 1 starts on "keyboard" and falls back to mouse/keyboard on touching them (in a pause, say);
// from then on the right stick did not turn the view (the look code asks for a gamepad) until every other
// player let go of their controller for 200 ms. Each player gets their own timer (the player is the current
// context's: the game's calls all name client 0).
extern "C" void __cdecl Hook_SetLastInput(int lc, int device) {
    static int s_timer[4];
    int* t = (int*)0x00C9026C;
    int who = s_cur & 3;
    *t = s_timer[who];
    ((void (__cdecl*)(int, int))0x006BE510)(lc, device);
    s_timer[who] = *t;
}

// Mouse delta read (0x540FD0(cl, &dx, &dy)) from CL_MouseMove (0x543CB0, call at 0x543CF5; patch mouse_delta_hook).
// The mouse accumulates into one of two global slots (0x1074FB8 x / 0x1074FC0 y, index 0x1074FC8); each read
// takes the current slot, flips the index and clears the other one. Every player's command ran this read, so
// player 1's mouse motion was split between the players: the other players' cameras turned with part of it (at
// their own sensitivity) and player 1 got less. The mouse is player 1's (mouse_owner_only=1, default): inside
// another client's context the read returns no motion and leaves the slots alone.
extern "C" void __cdecl Hook_MouseDelta(uint32_t cl, float* dx, float* dy) {
    static int only = -1; if (only < 0) only = Config_Int("mouse_owner_only", 1);
    // test hooks: test_mouse_dx N adds N counts of mouse x motion per frame (as the window messages do, before
    // player 1's command); mouse_log=1 logs each client's yaw (cl + 0x2C90) every 300 frames
    static int tdx = -1, mlog = -1;
    if (tdx < 0) { tdx = Config_Int("test_mouse_dx", 0); mlog = Config_Int("mouse_log", 0); }
    if (tdx && s_cur == 0) *(int*)(0x01074FB8 + *(int*)0x01074FC8 * 4) += tdx;
    // test hook: test_kbm_p1=1 marks player 1's last input as keyboard / mouse every frame (g_localClients +0x14,
    // 0 = gamepad), as a player 1 on the mouse does
    static int tkbm = -1; if (tkbm < 0) tkbm = Config_Int("test_kbm_p1", 0);
    if (tkbm && s_cur == 0) { uint32_t e = Reloc_Slot(kGLocalClients, 0); if (e) *(int*)(e + 0x14) = 1; }
    if (mlog) {
        static uint32_t last[8];
        if (g_mainFrames - last[s_cur & 7] >= 300) {
            last[s_cur & 7] = g_mainFrames;
            int li[4]; for (int k = 0; k < 4; k++) { uint32_t e = Reloc_Slot(kGLocalClients, k); li[k] = e ? *(int*)(e + 0x14) : -1; }
            int aa[4]; for (int k = 0; k < 4; k++) { uint32_t e = Reloc_Slot(0x00F8648C, k); aa[k] = e ? *(uint8_t*)e : -1; }
            Log("mouse: client %d yaw %.2f pitch %.2f, last input %d %d %d %d, aim assist %d %d %d %d", s_cur, *(float*)(cl + 0x2C90), *(float*)(cl + 0x2C8C), li[0], li[1], li[2], li[3], aa[0], aa[1], aa[2], aa[3]);
        }
    }
    if (only && s_cur != 0) { *dx = 0.f; *dy = 0.f; return; }
    ((void (__cdecl*)(uint32_t, float*, float*))0x00540FD0)(cl, dx, dy);
}

// Aim assist (patch aim_assist_hook): CL_GamepadMove 0x5438D0 calls 0x48EE80(AimInput*, AimOutput*) when the
// player is on a pad (gates 0x4C6400, 0x77C150). Per-client block 0xF86420 (relocated per player): +0x6C on,
// +0x1270 target count, +0x128E slowdown found (+0x1290 its target), +0x1274 auto-aim target, +0x12AC lock-on
// target (0x3FF = none). Slowdown and lock-on also need 0x6BEE00(0) != 1 (player 1's input type).
// aim_log=1: counts per player how many frames each part engaged, logged every 600 frames. Measurement only.
extern "C" void __cdecl Hook_AimAssist(uint32_t in, float* out) {
    float pitch0 = *(float*)(in + 0x4), yaw0 = *(float*)(in + 0x10);
    ((void (__cdecl*)(uint32_t, float*))0x0048EE80)(in, out);
    static int on = -1; if (on < 0) on = Config_Int("aim_log", 0);
    if (!on) return;
    int c = s_cur & 3;
    uint32_t b = Reloc_Slot(0x00F86420, c);
    if (!b) return;
    static uint32_t run[4], slow[4], lock[4], aim[4], tgt[4], last[4];
    static float turn[4];
    run[c]++;
    if (*(int*)(b + 0x1270) > 0) tgt[c]++;
    if (*(uint8_t*)(b + 0x128E)) slow[c]++;
    if ((*(uint32_t*)(b + 0x12AC) & 0x3FF) != 0x3FF) lock[c]++;
    if ((*(uint32_t*)(b + 0x1274) & 0x3FF) != 0x3FF) aim[c]++;
    float dp = out[0] - pitch0, dyw = out[1] - yaw0;
    turn[c] += (dp < 0 ? -dp : dp) + (dyw < 0 ? -dyw : dyw);
    if (g_mainFrames - last[c] >= 600) {
        last[c] = g_mainFrames;
        int it = ((int (__cdecl*)(int))0x006BEE00)(0);
        auto db = [](uint32_t p) { uint32_t d = *(uint32_t*)p; return d ? (int)((char (__cdecl*)(uint32_t))0x00755D70)(d) : -1; };
        Log("aim: client %d on %d, input type(0) %d, frames %u: targets %u, slowdown %u, lock-on %u, auto-aim %u, turn %.1f deg;"
            " dvars slowdown %d lockon %d autoaim %d script_disable %d; ads %08X +60 %d +62 %d +34 %08X",
            c, *(uint8_t*)(b + 0x6C), it, run[c], tgt[c], slow[c], lock[c], aim[c], turn[c],
            db(0x00F85E7C), db(0x00F863D4), db(0x00F863C4), db(0x00F8640C),
            *(uint32_t*)(b + 0x30), *(uint8_t*)(b + 0x60), *(uint8_t*)(b + 0x62), *(uint32_t*)(b + 0x34));
        run[c] = slow[c] = lock[c] = aim[c] = tgt[c] = 0; turn[c] = 0.f;
    }
}

static void FlushClientLoopback();
static int State(int lc);
// CL's connectionless "disconnect" (0x551320): while the receiving client is still connecting (state 5..9; 10 =
// active, where the game has its own 3 s guard) it is a stray from the previous server, not the new one's answer.
static bool StrayDisconnect(const char* what) {
    static int on = -1; if (on < 0) on = Config_Int("ignore_stray_disconnect", 1);
    int st = State(s_cur);   // the connection state the handler read (relocated per client; 0x10E7E18 is stale)
    if (!on || st < 5 || st >= 10) {
        Log("cl_disconnect_packet: \"disconnect\" for %s (ctx %d, state %d, client states %d %d %d %d): passed on", what, s_cur,
            st, State(0), s_max > 1 ? State(1) : -1, s_max > 2 ? State(2) : -1, s_max > 3 ? State(3) : -1);
        return false;
    }
    Log("cl_disconnect_packet: ignored a stray \"disconnect\" while connecting (%s, ctx %d, state %d)", what, s_cur, st);
    return true;
}
extern "C" void __cdecl Hook_ClDiscPacketError(int code, const char* msg) {
    if (StrayDisconnect("client 0")) return;
    ((void (__cdecl*)(int, const char*))0x006C37A0)(code, msg);
}
extern "C" void __cdecl Hook_ClDiscPacketDrop(int lc) {
    if (StrayDisconnect("local client")) return;
    ((void (__cdecl*)(int))0x00551140)(lc);
}
// CL_Disconnect (0x556420(localClientNum, flag)), all 11 call sites (patches cl_disconnect_hook1-11): logs who
// disconnected which client from which call site, in which context, with every client's state. 2026-12-08 play
// test: mid-round black screen on TranZit, client 2 went to state 0 with no Com_Error and nothing else logged.
extern "C" void __cdecl Hook_ClDisconnect(int lc, int flag) {
    uint32_t site = (uint32_t)(uintptr_t)__builtin_return_address(0) - 5;
    int st[4];
    for (int k = 0; k < 4; k++) st[k] = k < s_max ? State(k) : -1;
    Log("cl_disconnect: client %d (flag %d) from %08X in context %d, client states %d %d %d %d, frame %u", lc, flag & 0xFF,
        site, s_cur, st[0], st[1], st[2], st[3], g_mainFrames);
    ((void (__cdecl*)(int, int))0x00556420)(lc, flag);
    // Connecting to a new map (0x553D20's disconnect, just before client 0 goes to CA_CONNECTING): drop packets left
    // in the clients' loopback queues by the last server. Client 0's queue is only read while it is active, so the
    // "disconnect" the old server sent each player at shutdown stayed queued at the menu and was the first packet
    // the next connect read: "Server Disconnected" on starting a second game (2026-12-09 play test).
    // Client 0 leaving a map in context 0: the dvars' live values are player 1's; drop the other players' values,
    // the next map starts shared again (as with one player).
    if (lc == 0 && s_cur == 0 && s_clDvarN) { Log("dvar: %d per-player client-script dvars back to shared", s_clDvarN); s_clDvarN = 0; }
    if (site == 0x00553E3A && s_cur == 0) {
        static int on = -1; if (on < 0) on = Config_Int("loopback_flush", 1);
        if (on) FlushClientLoopback();
    }
}

// LUI init's "is the front end up" check (patch lui_init_frontend_hook): 0x966790 is false while any local client
// is active and connecting or in a game. Player 1 alone decides (see the patch's desc).
extern "C" unsigned char __cdecl Hook_LuiInitFrontend(void) {
    unsigned char r = ((unsigned char (__cdecl*)(void))0x00966790)();
    int st[4];
    for (int k = 0; k < 4; k++) st[k] = k < s_max ? State(k) : -1;
    unsigned char out = r;
    if (!r && s_cur == 0 && st[0] < 4) out = 1;
    Log("lui init (front end): ctx %d, client states %d %d %d %d, raw %08X/%d: game's answer %d -> %d", s_cur,
        st[0], st[1], st[2], st[3], *(uint32_t*)0x010E7E10, *(int*)0x010E7E18, r, out);
    return out;
}

// CG_Init's first-client check (patch cg_init_first_client_hook)
extern "C" unsigned char __cdecl Hook_CgInitIsFirstClient(int lc) {
    {
        uint32_t cg = *(uint32_t*)0x0105F75C;
        Log("cg_init: ctx %d lc %d cg %08X +699C8 %08X +699CC %08X", s_cur, lc, cg, cg ? *(uint32_t*)(cg + 0x699C8) : 0,
            cg ? *(uint32_t*)(cg + 0x699CC) : 0);
    }
    return lc == 0 && s_cur == 0;
}

// FX_RewindTo (0x5CB4E0) call sites (patches fx_rewind_smoke_hook, fx_rewind_frame_hook). The PC game has one
// FX system (fx_systemPool holds one, 0x20D2864) and every client uses it. A rewind stops every effect and
// restarts only some of them; one-shot effects such as the wall-buy chalk drawings (client script playfx on
// connect) stay gone. A joining client's first snapshot rewinds to that client's time, which wiped player 1's
// chalk. fx_rewind_guard=1: skip rewinds inside a client lc context (lc > 0).
extern "C" void __cdecl Hook_FxRewind(int lc, int time) {
    static int guard = -1;
    if (guard < 0) guard = Config_Int("fx_rewind_guard", FxPerClient() ? 0 : 1);   // per-client systems: a rewind is the client's own
    uint32_t sys = *(uint32_t*)0x020D2864;
    static int logged;
    if (logged < 20) {
        logged++;
        Log("fx: rewind to %d requested (ctx %d, lc %d, fx time %d)%s", time, s_cur, lc, sys ? *(int*)(sys + 0x2C4) : -1,
            guard && s_cur != 0 ? " - skipped" : "");
    }
    if (guard && s_cur != 0) return;
    ((void (__cdecl*)(int, int))0x005CB4E0)(lc, time);
}

// Effects bolted to the view model (patches fx_vm_spawn_hook, fx_vm_bolt_hook). A view model flash or shell
// eject is spawned bolted to DObj handle 0x700, the view model of "local client 0". In a client lc context that
// handle is client lc's view model (the handle map 0x254D0D0 is per client), and with one FX system every
// player's frame moves every such effect onto its own gun before drawing it (0x5C8FF0 -> 0x5C8E60 -> 0x75F3E0):
// one player firing showed a muzzle flash on every player's gun. fx_vm_owner=1 (default): remember the context
// that spawned each one, and in the other contexts' updates put it far below the map instead, so it draws only
// in its owner's view (other players see their world-model flash, which the game spawns for them as usual).
static int FxVmOwnerOn() { static int v = -1; if (v < 0) v = Config_Int("fx_vm_owner", 1); return v; }
struct FxVmOwner { uint32_t handle; int ctx; };
static FxVmOwner s_fxVm[256];
static unsigned s_fxVmNext;
typedef uint32_t (__cdecl* FxSpawn_t)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                      uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
extern "C" uint32_t __cdecl Hook_FxSpawnBolted(uint32_t sys, uint32_t def, uint32_t time, uint32_t org, uint32_t axis,
        uint32_t dobj, uint32_t bone, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12, uint32_t a13,
        uint32_t a14, uint32_t a15, uint32_t a16) {
    uint32_t h = ((FxSpawn_t)0x005C4640)(sys, def, time, org, axis, dobj, bone, a8, a9, a10, a11, a12, a13, a14, a15, a16);
    {   // fx_spawn_log=1 (debug): which context and call site spawns which effect
        static int on = -1; if (on < 0) on = Config_Int("fx_spawn_log", 0);
        static int lines;
        if (on && lines < 1500) {
            lines++;
            const char* nm = (def > 0x10000 && *(uint32_t*)def > 0x10000) ? *(const char**)def : "?";
            Log("fxspawn: ctx %d site %08X def %s dobj %X bone %X sys %08X h %X t %u", s_cur,
                (uint32_t)(uintptr_t)__builtin_return_address(0), nm, dobj, bone, sys, h, time);
        }
    }
    if (h && dobj == 0x700 && s_max > 1 && FxVmOwnerOn()) {
        FxVmOwner& o = s_fxVm[s_fxVmNext++ % 256];
        o.handle = h; o.ctx = s_cur;
    }
    return h;
}
extern "C" void __cdecl Hook_FxBoltPos(uint8_t* eff, const float* boneMat, float* out) {
    ((void (__cdecl*)(uint8_t*, const float*, float*))0x0075F3E0)(eff, boneMat, out);
    if (!g_splitNow || !FxVmOwnerOn()) return;
    if (((*(uint32_t*)(eff + 0xB4) >> 10) & 0x7FF) != 0x700) return;
    uint32_t h = *(uint32_t*)(eff + 0xD4);
    for (int i = 0; i < 256; i++)
        if (s_fxVm[i].handle == h) {
            if (s_fxVm[i].ctx != s_cur) { out[0] = 0; out[1] = 0; out[2] = -65000.0f; }
            return;
        }
}

// replaces the loading-screen thread's SCR_UpdateScreen call (patch loading_screen_hook)
extern "C" void __cdecl Hook_LoadingScreenUpdate(void) {
    if (TryAcquireSRWLockShared(&s_ctxLock)) {
        ((void (__cdecl*)(void))0x0055C600)();
        ReleaseSRWLockShared(&s_ctxLock);
    } else {
        Sleep(5);
    }
}

// console command t6mod_ctx: switch to the next local client (0 -> 1 -> ... -> 0) and report
void __cdecl Cmd_T6modCtx(void) {
    char line[160];
    if (s_max < 2) {
        _snprintf(line, sizeof(line), "t6mod_ctx: feature lc is off (1 local client)");
    } else {
        int from = s_cur, to = (s_cur + 1) % s_max;
        bool ok = Ctx_Set(to);
        _snprintf(line, sizeof(line), "t6mod_ctx: client %d -> %d %s (controller %u, cgArray %08X)", from, to,
                  ok ? "ok" : "FAILED", to ? (unsigned)s_saved[1] : 0u, *(uint32_t*)kBlocks[0].ptr);
    }
    line[sizeof(line) - 1] = 0;
    Log("%s", line);
    if (g_cfg.conChannel >= 0) t6::Com_Printf(g_cfg.conChannel, "%s\n", line);
}

// ---- Phase 7: joining client 1 and running its input ----
// Game functions
static const uint32_t kLocalClientSetControllerIndex = 0x006BE1D0;   // (lc, controller)
static const uint32_t kLocalClientSetActive = 0x006BE290;            // (lc, bool): g_localClients flag bit 0
static const uint32_t kCLSetLocalClientActive = 0x009669D0;          // (lc, bool): cl_localClients flag bit 0
static const uint32_t kInputFrame = 0x0077D1D0;                      // pads -> key/axis events for controller 0
static const uint32_t kCLLocalClients = 0x010E7E10;

static uint32_t s_inFrames = 0, s_ctxFrames = 0;

static bool Joined(int lc) {
    uint32_t e = Reloc_Slot(kGLocalClients, lc);
    if (!e) return false;
    // while lc is the current context its entry reads self 0 / controller 0: use the saved values
    uint32_t self = (lc == s_cur && lc) ? s_saved[0] : *(uint32_t*)(e + 4);
    return (*(uint32_t*)e & 1) && self == (uint32_t)lc;
}

int Lc_Format(int lc, char* out, int n) {
    uint32_t e = Reloc_Slot(kGLocalClients, lc), c = Reloc_Slot(kCLLocalClients, lc);
    if (!e || !c) return _snprintf(out, n, "lc%d: no slot", lc);
    const uint32_t* g = (const uint32_t*)e;
    uint32_t self = (lc == s_cur && lc) ? s_saved[0] : g[1], ctl = (lc == s_cur && lc) ? s_saved[1] : g[2];
    int r = _snprintf(out, n, "lc%d: g_localClients flags %X self %d ctrl %d +C %X +10 %X src %d | cl flags %X state %d%s%s",
                      lc, g[0], (int)self, (int)ctl, g[3], g[4], (int)g[5], *(uint32_t*)c, *(int*)(c + 8),
                      Joined(lc) ? " | joined" : "", lc == s_cur ? " | CONTEXT" : "");
    if (n > 0) out[n - 1] = 0;
    return r;
}

// Make client lc a local client driven by controller `controller` (the steps of the console join path:
// controller index, LocalClient_SetActive, CL_SetLocalClientActive). Main thread, context 0 only.
bool Lc_Join(int lc, int controller) {
    if (s_max < 2 || lc < 1 || lc >= s_max || s_cur != 0) return false;
    if (controller < 0 || controller >= Reloc_Slots()) return false;
    uint32_t e = Reloc_Slot(kGLocalClients, lc);
    *(uint32_t*)(e + 4) = (uint32_t)lc;   // self: normally written by the (folded) init loop / swap 0x6BE6F0
    ((void (__cdecl*)(int, int))kLocalClientSetControllerIndex)(lc, controller);
    ((void (__cdecl*)(int, char))kLocalClientSetActive)(lc, 1);
    ((void (__cdecl*)(int, unsigned char))kCLSetLocalClientActive)(lc, 1);
    return Joined(lc);
}

// replaces IN_Frame's tail jump to the frame input function (patch in_frame_hook, feature lc)
// Split pause requests from pads.cpp (pause_split=2), run here in context 0 after the input frame.
static volatile int s_pauseReq = -1, s_pauseOthersOnly = 0, s_unpauseReq = -1;
// Split pause: the Lua UI is one state for every player. Inside client k's context the game calls k's controller 0
// (g_localClients swap), so every player's pause menu was opened as controller 0's and the pauser's Resume did
// nothing while the others' menus were open (Lua never called SetActiveMenu). While s_luaRealCtrl is set the
// "controller" Lua gets in context k is k's real one (Hook_LuaIntParam) and Lua's calls back are mapped to 0
// there (Hook_CtrlToClient), as on the console where every client is its own controller.
static volatile int s_luaRealCtrl = 0;
static int LuaRealCtrlOn() { static int v = -1; if (v < 0) v = Config_Int("pause_lua_controller", 1); return v; }
extern "C" int __cdecl LuaIntParamFix(const char* name, int v) {
    if (s_luaRealCtrl && s_cur && v == 0 && name && !strcmp(name, "controller")) return (int)s_saved[1];
    return v;
}
extern "C" int __cdecl CtrlToClientFix(int c) {
    if (s_cur && c != 0 && (uint32_t)c == s_saved[1]) return 0;
    return c;
}
// splice at 0x92D300: [esp] = return into the function, [esp+4] caller, +8 name, +C value, +10 L
extern "C" __attribute__((naked)) void Hook_LuaIntParam(void) {
    __asm__ volatile("pushal\n\tpushl 44(%esp)\n\tpushl 44(%esp)\n\tcall _LuaIntParamFix\n\taddl $8, %esp\n\t"
                     "movl %eax, 44(%esp)\n\tpopal\n\t"
                     "movl 0x10(%esp), %ecx\n\tmovl 0x24(%ecx), %eax\n\tret");
}
// splice at 0x6BE400: [esp] = return into the function, [esp+4] caller, +8 controller
extern "C" __attribute__((naked)) void Hook_CtrlToClient(void) {
    __asm__ volatile("pushal\n\tpushl 40(%esp)\n\tcall _CtrlToClientFix\n\taddl $4, %esp\n\t"
                     "movl %eax, 40(%esp)\n\tpopal\n\t"
                     "movl 8(%esp), %edx\n\txorl %ecx, %ecx\n\tret");
}
// splice at 0x671930 (profile lookup): eax = controller; then the replaced cmp esi,-1 / jle 0x6719A2
extern "C" __attribute__((naked)) void Hook_ProfileLookup(void) {
    __asm__ volatile("pushal\n\tpushl %eax\n\tcall _CtrlToClientFix\n\taddl $4, %esp\n\tmovl %eax, 28(%esp)\n\tpopal\n\t"
                     "cmpl $-1, %esi\n\tjg 1f\n\tmovl $0x6719A2, (%esp)\n1:\n\tret");
}
// ---- Per-player profiles (as the console's per-controller profiles) ----
// Every profile setting (look sensitivity, invert, rumble, stick and button layout, ...) is read per controller
// from one 0x7D3-byte slot of the relocated array 0x23FBE48 (inside client k's context slot 0 is k's). PC fills
// controller 0's only, so players 2-4 read an empty profile. Each joined player gets their saved profile
// (t6mod_profile_p<N>.bin next to the exe) or a copy of player 1's, and changes they make in their own Options
// menu are written back to that file.
static const uint32_t kProfileSlot = 0x023FBE48, kProfileSize = 0x7D3;
static uint32_t s_profCtrl[8];             // controller whose slot was set up for client lc (0 = none yet)
static unsigned char s_profSaved[8][0x7D3];
static void ProfilePath(int lc, char* out, size_t n) { _snprintf(out, n, "%st6mod_profile_p%d.bin", g_cfg.dir, lc + 1); out[n - 1] = 0; }
static void ProfileSlots(void) {
    static int on = -1; if (on < 0) on = Config_Int("per_player_profiles", 1);
    if (!on || s_cur != 0) return;
    static DWORD lastSave;
    bool saveNow = GetTickCount() - lastSave > 3000;
    if (saveNow) lastSave = GetTickCount();
    for (int lc = 1; lc < s_max && lc < 8; lc++) {
        uint32_t c = Lc_Connected(lc) ? Controller(lc) : 0;
        if (!c || (int)c >= Reloc_Slots()) { s_profCtrl[lc] = 0; continue; }
        unsigned char* slot = (unsigned char*)Reloc_Slot(kProfileSlot, (int)c);
        const unsigned char* p0 = (const unsigned char*)Reloc_Slot(kProfileSlot, 0);
        if (!slot || !p0) continue;
        char path[MAX_PATH]; ProfilePath(lc, path, sizeof(path));
        if (s_profCtrl[lc] != c) {
            s_profCtrl[lc] = c;
            bool loaded = false;
            if (FILE* f = fopen(path, "rb")) {
                unsigned char buf[0x7D3];
                if (fread(buf, 1, kProfileSize, f) == kProfileSize && fgetc(f) == EOF) { memcpy(slot, buf, kProfileSize); loaded = true; }
                fclose(f);
            }
            if (!loaded) memcpy(slot, p0, kProfileSize);
            memcpy(s_profSaved[lc], slot, kProfileSize);
            Log("profile: player %d (controller %u) %s", lc + 1, c, loaded ? "loaded from its file" : "starts as a copy of player 1's");
            continue;
        }
        if (saveNow && memcmp(s_profSaved[lc], slot, kProfileSize)) {
            if (FILE* f = fopen(path, "wb")) {
                bool ok = fwrite(slot, 1, kProfileSize, f) == kProfileSize;
                fclose(f);
                if (ok) {
                    memcpy(s_profSaved[lc], slot, kProfileSize);
                    typedef float (__cdecl* GetF)(int, int); typedef int (__cdecl* GetI)(int, int);
                    Log("profile: player %d settings saved (look sensitivity %.2f, invert %d, rumble %d; player 1: %.2f, %d, %d)",
                        lc + 1, ((GetF)0x00671B00)(4, (int)c), ((GetI)0x00671A90)(3, (int)c) & 0xFF, ((GetI)0x00671A90)(1, (int)c) & 0xFF,
                        ((GetF)0x00671B00)(4, 0), ((GetI)0x00671A90)(3, 0) & 0xFF, ((GetI)0x00671A90)(1, 0) & 0xFF);
                }
            }
        }
    }
}
// cmd_log=1 (debug): every command the game executes (patch cmd_exec_log)
extern "C" void __cdecl CmdExecLog(const char* t) {
    static int on = -1; if (on < 0) on = Config_Int("cmd_log", 0);
    if (on && t && Mem_Readable(t, 1)) Log("cmd: %.200s", t);
}
// splice at 0x6BCA40: [esp] = return into the function, +4 caller, +8 a1, +C a2, +10 text; eax is an input
extern "C" __attribute__((naked)) void Hook_CmdExecLog(void) {
    __asm__ volatile("pushal\n\tpushl 0x30(%esp)\n\tcall _CmdExecLog\n\taddl $4, %esp\n\tpopal\n\t"
                     "xchgl %ebx, (%esp)\n\tpushl %ebx\n\tmovl 0xc(%esp), %ebx\n\tret");
}
// lua_bind_log=1 (debug): log calls of the Lua Engine.* bindings (patch lua_bind_wrap). Each registered function
// gets a thunk: push name / call LuaBindLog / add esp,4 / jmp original.
static char s_bindMatch[64];
extern "C" void __cdecl LuaBindLog(const char* name) {
    static struct { const char* n; unsigned c; } seen[1024];
    static int nSeen;
    int i = 0;
    for (; i < nSeen; i++) if (seen[i].n == name) break;
    if (i == nSeen) { if (nSeen >= 1024) return; seen[nSeen].n = name; seen[nSeen].c = 0; nSeen++; }
    unsigned c = ++seen[i].c;
    bool match = s_bindMatch[0] && strstr(name, s_bindMatch);
    if (c <= 2 || match) Log("lua bind: %s (#%u, ctx %d)", name, c, s_cur);
}
extern "C" uint32_t __cdecl LuaBindWrap2(const char* name, uint32_t fn) {
    static int on = -1;
    if (on < 0) { on = Config_Int("lua_bind_log", 0);
                  char ini[MAX_PATH]; _snprintf(ini, sizeof(ini), "%st6mod.ini", g_cfg.dir); ini[MAX_PATH - 1] = 0;
                  GetPrivateProfileStringA("t6mod", "lua_bind_match", "", s_bindMatch, sizeof(s_bindMatch), ini); }
    if (!on || !name || !fn) return fn;
    static unsigned char* pool; static unsigned used;
    if (!pool) pool = (unsigned char*)VirtualAlloc(nullptr, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!pool || used + 20 > 0x10000) return fn;
    unsigned char* t = pool + used; used += 20;
    t[0] = 0x68; *(uint32_t*)(t + 1) = (uint32_t)(uintptr_t)name;                                            // push name
    t[5] = 0xE8; *(int32_t*)(t + 6) = (int32_t)((uint32_t)(uintptr_t)LuaBindLog - (uint32_t)(uintptr_t)(t + 10));   // call
    t[10] = 0x83; t[11] = 0xC4; t[12] = 0x04;                                                                 // add esp,4
    t[13] = 0xE9; *(int32_t*)(t + 14) = (int32_t)(fn - (uint32_t)(uintptr_t)(t + 18));                         // jmp fn
    return (uint32_t)(uintptr_t)t;
}
// splice at 0x948A80: [esp] = return into the function, +4 caller, +8 name, +C function
extern "C" __attribute__((naked)) void Hook_LuaBindRegister(void) {
    __asm__ volatile("pushal\n\tpushl 0x2c(%esp)\n\tpushl 0x2c(%esp)\n\tcall _LuaBindWrap2\n\taddl $8, %esp\n\t"
                     "movl %eax, 0x2c(%esp)\n\tpopal\n\t"
                     "xchgl %ebx, (%esp)\n\tpushl %ebp\n\tmovl 0xc(%esp), %ebp\n\tjmp *%ebx");
}
void Lc_PauseAll(int pauser, bool othersOnly) { s_pauseOthersOnly = othersOnly; s_pauseReq = pauser; }
void Lc_UnpauseAll(int pauser) { s_unpauseReq = pauser; }

static const uint32_t kUiSetActiveMenu = 0x0070D390;   // (lc, menu)
static void PauseRequests(void) {
    {   // debug while any menu is open: every client's menu state and cl_paused, once a second
        static DWORD last;
        s_uiMenu[0] = *(int*)kUiActiveMenu;
        bool open = false;
        for (int k = 0; k < s_max && k < 4; k++) open |= s_uiMenu[k] != 0;
        LuiZoomMenus(open);
        if (open && State(0) == 10 && GetTickCount() - last > 1000) {
            last = GetTickCount();
            uint32_t dv = *(uint32_t*)0x024829F0;
            Log("pause: menus %d %d %d %d, cl_paused %d", s_uiMenu[0], s_uiMenu[1], s_uiMenu[2], s_uiMenu[3],
                dv ? ((int (__cdecl*)(uint32_t))0x00755DA0)(dv) : -1);
        }
    }
    if (s_pauseReq >= 0) {
        int p = s_pauseReq; s_pauseReq = -1;
        s_luaRealCtrl = LuaRealCtrlOn();
        // the others' "paused" menus first, then the pauser's (sets cl_paused), each in its own context
        for (int pass = 0; pass < 2; pass++)
            for (int lc = 0; lc < s_max && lc < 4; lc++) {
                if ((pass == 1) != (lc == p)) continue;
                static int others = -1; if (others < 0) others = Config_Int("pause_others", 1);   // debug: 0 = pauser only
                if (pass == 0 && !others) continue;
                if (pass == 1 && s_pauseOthersOnly) continue;
                if (lc != 0 && !Lc_Connected(lc)) continue;
                if (lc != 0 && !Ctx_Set(lc)) continue;
                int r = ((int (__cdecl*)(int, int))kUiSetActiveMenu)(0, lc == p ? 3 : 0x19);
                Log("pause: client %d menu %s (UI_SetActiveMenu -> %d, state %d)", lc, lc == p ? "in-game (pauser)" : "paused",
                    r, *(int*)kUiActiveMenu);
                if (lc != 0) Ctx_Set(0);
            }
    }
    if (s_unpauseReq >= 0) {
        int p = s_unpauseReq; s_unpauseReq = -1;
        for (int lc = 0; lc < s_max && lc < 4; lc++) {
            if (lc != 0 && !Lc_Connected(lc)) continue;
            if (lc != 0 && !Ctx_Set(lc)) continue;
            int st = *(int*)kUiActiveMenu;
            if (st != 0) {   // still open (0x19, or the pauser's own if it resumed another way)
                ((int (__cdecl*)(int, int))kUiSetActiveMenu)(0, 0);
                Log("pause: client %d menu closed (was %d, paused by %d)", lc, st, p);
            }
            if (lc != 0) Ctx_Set(0);
        }
        s_luaRealCtrl = 0;
    }
}
// Each joined player's pad events (pads -> key/button events) must run once per pad update. The loop below runs
// them for every joined player right after player 1's (pads are polled in that call, Hook_GPadUpdate). A player
// in the match also runs IN_Frame from its own CL_Frame (inside Ctx_Set(k)), which would run the same pad edges a
// second time: the extra "-usereload" made a single tap of X count as the game's double tap (cl+0x8A3C0 reaches 2
// -> usercmd buttons2 0x2000 -> the server "uses" the trigger, 0x677380) instead of a tap-to-reload, so player
// 2-4 couldn't reload next to a barrier or a build table. That second pass is skipped.
static bool s_inPassDone[8];
static const uint32_t kClRumble = 0x0055B730;   // client 0's vibration update (called from the frame at 0x6C6FC1)
static int PadRumbleOn() { static int v = -1; if (v < 0) v = Config_Int("pad_rumble_all", 1); return v; }
extern "C" void __cdecl Hook_InFrame(void) {
    if (s_cur != 0) {
        int k = s_cur & 7;
        if (s_inPassDone[k]) { s_inPassDone[k] = false; return; }   // already ran for this pad update
        ((void (__cdecl*)(void))kInputFrame)();
        return;
    }
    ((void (__cdecl*)(void))kInputFrame)();
    s_inFrames++;
    memset(s_inPassDone, 0, sizeof(s_inPassDone));
    if (Pads_Count() < 2) return;   // client 1's pad is only polled with feature pads
    static bool rumbled[8];
    void XInput_StopRumble(int slot);
    for (int lc = 1; lc < s_max; lc++) {
        if (!Joined(lc)) {
            if (rumbled[lc]) { rumbled[lc] = false; XInput_StopRumble((int)Controller(lc)); }
            continue;
        }
        if (!Ctx_Set(lc)) continue;
        ((void (__cdecl*)(void))kInputFrame)();
        // Vibration: the game sends it once a frame for client 0 only (kClRumble: the controller of local client 0,
        // while that client is in the game and not paused; otherwise it stops the motors). The strengths are
        // per controller slot already, set by each client's own game frame. The same call in client lc's context
        // sends them to its controller (main.cpp maps the context's "pad 0" to that player's controller).
        if (PadRumbleOn()) { ((void (__cdecl*)(void))kClRumble)(); rumbled[lc] = true; }
        Ctx_Set(0);
        s_inPassDone[lc] = true;
        s_ctxFrames++;
    }
    PauseRequests();
}

static void Say(const char* line) {
    Log("%s", line);
    if (g_cfg.conChannel >= 0) t6::Com_Printf(g_cfg.conChannel, "%s\n", line);
}

// console command t6mod_join: client 1 joins with controller 1, then print every client
void __cdecl Cmd_T6modJoin(void) {
    char line[200];
    if (s_max < 2) { Say("t6mod_join: feature lc is off (1 local client)"); return; }
    bool ok = Lc_Join(1, 1);
    _snprintf(line, sizeof(line), "t6mod_join: client 1 with controller 1: %s", ok ? "joined" : "FAILED");
    line[sizeof(line) - 1] = 0;
    Say(line);
    Cmd_T6modLc();
}

// ---- Phase 7: connecting client lc to the local server ----
// On map load 0x553D20 connects client 0 only (the console loop over clients is folded). Lc_Connect does
// the same steps for client lc inside its context, where cl/clc (0x10E8344/0x10E8348) are lc's blocks and
// cl_localClients "[0]" is lc's entry. Packets: client lc uses loopback queue lc (g_localClients[lc]+0x10,
// read by 0x6C4230 via 0x6BE1A0); the server's queue is 4.
static const uint32_t kClFrame = 0x00551CD0;          // CL_Frame(lc, msec)
static const uint32_t kClReadLoopback = 0x006C4230;   // reads client 0's loopback queue -> CL_PacketEvent
static const uint32_t kClCheckForResend = 0x00550C90; // (lc): sends getchallenge / connect by state
static const uint32_t kNetStringToAdr = 0x006D34F0;   // (const char*, netadr*)
static const uint32_t kServerAddrStr = 0x010E835C;    // "localhost" after client 0 connected
static const uint32_t kConKeys = 0x010DE5CC;          // relocated array 13
static const uint32_t kConInitMessageWindows = 0x00549200;
static const uint32_t kLiveUser = 0x02F4FFF8;          // relocated array 36 (CTRL, 0x1070)
// s_conn (clients 1-3 connected by the mod) is declared at the top
static uint32_t s_rendCalls[8];   // CL_CGameRendering calls per client (render hook)
static uint32_t s_clFrames = 0;

static int State(int lc) {
    uint32_t c = Reloc_Slot(kCLLocalClients, lc);
    return c ? *(int*)(c + 8) : -1;
}

bool Lc_Connect(int lc) {
    char line[200];
    if (s_max < 2 || lc < 1 || lc >= s_max || s_cur != 0) return false;
    if (State(0) < 9) { Say("t6mod_connect: client 0 has not loaded the map yet"); return false; }
    if (!Joined(lc) && !Lc_Join(lc, lc)) { Say("t6mod_connect: join failed"); return false; }
    *(uint32_t*)(Reloc_Slot(kGLocalClients, lc) + 0x10) = (uint32_t)lc;   // loopback queue lc
    // per-client console/keys block (0x10DE5CC: message windows, key bindings): client 0's bindings,
    // then the message windows rebuilt for lc in its context (a zero line count divides by zero)
    for (int k = 0; k < Reloc_ArrayCount(); k++) {
        uint32_t b, sz, sp, nb; const char *kind, *name;
        Reloc_ArrayInfo(k, &b, &sz, &sp, &kind, &name, &nb);
        if (b == kConKeys) memcpy((void*)Reloc_Slot(b, lc), (void*)Reloc_Slot(b, 0), sz);
        // controller lc's live user block (0x2F4FFF8, CTRL): client 0's, with its own XUID string at +0x1050
        // (read by 0x86E850 for the connect string; XUID 0 gets the client dropped). The account id part
        // is replaced by a made-up local one: 0x7FFFFF00 + lc.
        if (b == kLiveUser && Controller(lc) != 0) {
            char* dst = (char*)Reloc_Slot(b, Controller(lc));
            const char* src = (const char*)Reloc_Slot(b, 0);
            memcpy(dst, src, sz);
            unsigned long long x = _strtoui64(src + 0x1050, nullptr, 16);
            x = (x & 0xFFFFFFFF00000000ull) | (0x7FFFFF00u + (unsigned)lc);
            if (!(x >> 32)) x |= 0x0110000100000000ull;
            _snprintf(dst + 0x1050, 0x20, "%llx", x);
            Log("lc: controller %u gets its own local player id (not logged: it is derived from the Steam account)", Controller(lc));
        }
    }
    if (!Ctx_Set(lc)) { Say("t6mod_connect: context switch failed"); return false; }
    ((void (__cdecl*)(void))kConInitMessageWindows)();
    uint8_t* cl = *(uint8_t**)0x010E8344;
    uint32_t* clc = *(uint32_t**)0x010E8348;
    uint32_t* entry = (uint32_t*)Reloc_Slot(kCLLocalClients, lc);
    memset(cl + 0x40, 0, 0x8A3A0);                       // what CL_InitLocalClient clears
    entry[0] |= 2 | 4;                                   // initialised, invited
    entry[2] = 5;                                        // CA_CONNECTING (as 0x553D20 does for localhost)
    clc[9] = 0xFFFFF448;                                 // last connect time -3000: send now
    clc[0] = *(uint32_t*)kNetQport;                      // net_qport + lc in this context
    ((int (__cdecl*)(const char*, void*))kNetStringToAdr)((const char*)kServerAddrStr, clc + 4);
    clc[7] = 4;
    *(uint16_t*)(clc + 5) = 4;                           // server loopback queue
    ((void (__cdecl*)(int))kClCheckForResend)(0);
    Ctx_Set(0);
    s_conn[lc] = true;
    _snprintf(line, sizeof(line), "t6mod_connect: client %d connecting (qport %u, cl %p, clc %p)", lc, clc[0], cl, clc);
    line[sizeof(line) - 1] = 0;
    Say(line);
    return true;
}

// 0x6C4230 takes esi = msg_t* (MSG_Init'd over a 64 KB buffer by its caller 0x6C42C0) and edi = lc
static const uint32_t kMsgInit = 0x006CF9F0;          // (msg_t*, buf, size)
static unsigned char s_msgBuf[0x10000];
alignas(16) static unsigned char s_msg[0x80];
static void ReadLoopback() {
    ((void (__cdecl*)(void*, void*, int))kMsgInit)(s_msg, s_msgBuf, sizeof(s_msgBuf));
    uint32_t a = (uint32_t)s_msg, c = kClReadLoopback;
    __asm__ volatile("pushl %%esi\n\tpushl %%edi\n\tmovl %%eax, %%esi\n\txorl %%edi, %%edi\n\t"
                     "call *%%ecx\n\tpopl %%edi\n\tpopl %%esi"
                     : "+a"(a), "+c"(c) : : "edx", "memory", "cc");
}

// Discard every packet waiting in the client loopback queues 0..3 (0x6D30D0(queue, netadr*, msg*) gets one;
// queue 4 is the server's and is left alone).
static void FlushClientLoopback() {
    int n[4] = {0, 0, 0, 0};
    for (int q = 0; q < 4; q++) {
        for (int guard = 0; guard < 256; guard++) {
            unsigned char adr[32];
            ((void (__cdecl*)(void*, void*, int))kMsgInit)(s_msg, s_msgBuf, sizeof(s_msgBuf));
            if (!((int (__cdecl*)(int, void*, void*))0x006D30D0)(q, adr, s_msg)) break;
            n[q]++;
        }
    }
    Log("loopback: flushed stale client packets before connecting: queues 0-3: %d %d %d %d", n[0], n[1], n[2], n[3]);
}

volatile uint32_t g_mainFrames = 0;
DWORD g_mainTid = 0;

// R_InitSkinnedCache (0x43F3A0) gets the skinnedVerts asset {name, vertex count, ...}; the caches are refilled
// every frame by every view, so split screen needs room for all views (patches skin_cache_size_hook*).
extern "C" void __cdecl Hook_SkinCacheInit(const uint32_t* asset) {
    static uint32_t copy[2];
    int scale = Config_Int("skin_cache_scale", s_max);
    if (asset && scale > 1) {
        copy[0] = asset[0];
        copy[1] = asset[1] * (uint32_t)scale;
        Log("skin cache: %u verts x %d = %u (%u KB per cache)", asset[1], scale, copy[1], copy[1] * 32 / 1024);
        asset = copy;
    }
    ((void (__cdecl*)(const uint32_t*))0x0043F3A0)(asset);
}

// Lobby (B), as on the console: at the menu pads 1-3 join the next match with A or START and leave with B
// (lobby_join=1). When client 0 is in the map, every joined pad's client connects at once (one per frame),
// so all players start the match together. With launch_on_start=1 (runtime.cpp) the match starts when any
// player presses START at the menu instead of after a timer.
static bool s_want[8];
static unsigned s_lobbyLast[8];
volatile LONG g_lobbyStart = 0;   // START pressed at the menu (runtime.cpp takes it)
volatile int g_lobbyReady = 0;    // runtime.cpp: the menu is up and launch_cmd waits for START
static int LobbyOn() { static int v = -1; if (v < 0) v = Config_Int("lobby_join", 1); return v; }
static int LobbyCount() { int n = 0; for (int k = 1; k < 8; k++) n += s_want[k]; return n; }
// lobby_p1_join=1: player 1 (pad 0) also presses A (or START) to join and B to leave; START only begins once
// player 1 is in. Player 1 stays in for the next match. 0 = player 1 is always in.
static int P1JoinOn() { static int v = -1; if (v < 0) v = Config_Int("lobby_p1_join", 1); return v; }
static bool P1In() { return !P1JoinOn() || s_want[0]; }
static void UiPoll();
static void ScoreboardPoll();
static bool s_lobbyUi = false;   // the game's lobby player list is on screen (kUiLua: t6mod_lobbyui_on/off)
// SPLIT-SCREEN was chosen (kUiLua: t6mod_lobbyui_flow), until the next match: the game's own lobby starts the
// match, so START no longer runs launch_cmd (launch_on_start) and the overlay's "Press START to begin" is hidden
static bool s_menuFlow = false;
static bool s_lobbySeen = false;   // the lobby list was on screen since the last match or main menu
// start_shortcut=1: START at the main menu runs launch_cmd (the old quick start). Default: off when the
// SPLIT-SCREEN menu flow is on (ui_split=1), so START can't start a different map than the one picked.
static int StartShortcut() {
    static int v = -1;
    if (v < 0) v = Config_Int("start_shortcut", Config_Int("ui_split", 1) ? 0 : 1);
    return v;
}
static void LobbyPoll() {
    if (!LobbyOn()) return;
    for (int lc = 0; lc < s_max && lc < Pads_Count(); lc++) {
        unsigned b = Pads_Buttons(lc), e = b & ~s_lobbyLast[lc];
        s_lobbyLast[lc] = b;
        if ((e & 0x10) && g_lobbyReady && StartShortcut() && !s_menuFlow && P1In() && (lc == 0 || s_want[lc])) {
            Log("lobby: player %d pressed START: starting (%d joined)", lc + 1, LobbyCount());
            InterlockedExchange(&g_lobbyStart, 1);
            continue;
        }
        if (lc == 0) continue;   // player 1 joins in Lobby_Pad0
        if (!Pads_Connected(lc)) {
            if (s_want[lc]) { s_want[lc] = false; Log("lobby: pad %d disconnected: player %d left", lc, lc + 1); }
            continue;
        }
        if ((e & 0x1010) && !s_want[lc]) { s_want[lc] = true; Log("lobby: player %d joined (pad %d)", lc + 1, lc); }
        else if ((e & 0x2000) && s_want[lc]) { s_want[lc] = false; Log("lobby: player %d left (pad %d)", lc + 1, lc); }
    }
}

// pads.cpp Hook_GPadUpdate, right after the game polled pad 0 (before the menus read it): player 1's join.
// Until player 1 joins, A/B/START on pad 0 are taken out of the game's pad state, so the join press does not
// also click the highlighted menu item; the press that joined stays hidden until it is released. Once in,
// player 1 stays in (pad 0 drives the menus as usual).
static bool s_p1Latch = false;
static unsigned s_p1Last = 0;
void Lobby_Pad0(uint8_t* slot) {
    if (!slot || !LobbyOn() || !P1JoinOn() || s_max < 2 || State(0) != 0) { s_p1Latch = false; return; }
    unsigned raw = *(uint16_t*)(slot + 2), e = raw & ~s_p1Last;
    s_p1Last = raw;
    if (!s_want[0] && (e & 0x1010)) { s_want[0] = true; s_p1Latch = true; Log("lobby: player 1 joined (pad 0)"); }
    if (!s_want[0] || s_p1Latch) {
        if (s_want[0] && !(raw & 0x3010)) { s_p1Latch = false; return; }
        *(uint16_t*)(slot + 2) &= ~0x3010;
        *(uint16_t*)(slot + 4) &= ~0x3010;
    }
}

// pads.cpp Lobby_MenuMerge: at the menus every player who joined in the lobby drives them (as on the console)
bool Lobby_MenuPads() { static int on = -1; if (on < 0) on = Config_Int("lobby_menu_pads", 1); return on && LobbyOn() && s_max > 1 && State(0) == 0; }
bool Lobby_PadJoined(int k) { return k >= 1 && k < 8 && s_want[k]; }

static bool s_gateWait[8];    // client lc is held at its first snapshot
static bool s_gateOpen = false;
static DWORD s_gateSince = 0;
static int JoinTogether() { static int v = -1; if (v < 0) v = Config_Int("join_together", 1); return v; }
static bool GateParticipant(int lc) { return lc == 0 || (s_want[lc] && Pads_Connected(lc)); }

// GSC getnumexpectedplayers() (0x61C080; patches expected_players_hook1-3 on its three Scr_AddInt calls): the
// party size, 1 on PC. _zm.gsc onallplayersready waits until that many players are connected and playing before
// round 1, and sets "solo_game" (solo lives, solo quick revive) when it is 1. With lobby players it is 1 + the
// players who joined in the lobby, so the match waits for everyone (all views exist before the "Round 1" intro,
// which every HUD then lays out for its split view) and is not treated as solo. A lobby player whose join fails
// leaves the lobby list (AutoJoin), so the count drops and the wait ends.
extern "C" void __cdecl Hook_ExpectedAddInt(int inst, int value) {
    static int on = -1; if (on < 0) on = Config_Int("lobby_expected_players", 1);
    if (on && LobbyOn() && s_max > 1) {
        int n = 1 + LobbyCount();
        // While the loading screen is held for the lobby players (Hook_FirstSnapGate) the server already runs the
        // match: answer more players than can connect, so round 1 and the zombies wait. Once the gate opens, only
        // the players who went in through it count (a player still stuck loading after join_wait_ms joins later
        // through localhotjoinspawner instead of holding everyone's round 1).
        if (JoinTogether() && LobbyCount() > 0 && !s_gateOpen) n = 8;
        else if (JoinTogether() && s_gateOpen && s_gateSince) {
            int in = 0;
            for (int k = 0; k < s_max && k < 8; k++) in += GateParticipant(k) && s_gateWait[k];
            if (in > 0) n = in;
        }
        if (n > value) {
            static int last = -1;
            if (last != n) { last = n; Log("getnumexpectedplayers: %d -> %d (lobby%s)", value, n, n == 8 ? ", held until everyone has loaded" : ""); }
            value = n;
        }
    }
    ((void (__cdecl*)(int, int))0x007EDD40)(inst, value);
}

// The lobby list at the menu, drawn after the menus (replaces SCR_UpdateFrame's call to 0x5459C0, patch
// lobby_draw_hook). R_AddCmdDrawText 0x41D360(text, maxChars, font, x, y, w, xScale, yScale, rotation,
// color, style, cursorPos, cursorChar, padding), pixels; R_RegisterFont 0x553940(name, imageTrack).
extern "C" void __cdecl Hook_LobbyDraw(void) {
    ((void (__cdecl*)(void))0x005459C0)();
    // (while the loading screen is held for the lobby players the game's own "Waiting for other players" shows)
    // ui_split=1: the game's own lobby lists the joined players; this dev-font list is only for the old flow
    static int split = -1; if (split < 0) split = Config_Int("ui_split", 1);
    if (split || !LobbyOn() || s_max < 2 || State(0) != 0 || Pads_Count() < 2 || s_lobbyUi) return;
    static void* font = nullptr;
    if (!font) font = ((void* (__cdecl*)(const char*, int))0x00553940)("fonts/bigDevFont", 0);
    if (!font) return;
    float H = (float)*(uint16_t*)0x03944A56, W = (float)*(uint16_t*)0x03944A54;
    if (H < 100) return;
    float s = 1.4f * H / 720.0f, x = W * 0.62f, y = H * 0.66f, dy = 22.0f * s;   // right half, clear of the menu
    static const float white[4] = {1, 1, 1, 0.95f}, green[4] = {0.45f, 1, 0.45f, 1}, grey[4] = {0.75f, 0.75f, 0.75f, 0.8f};
    auto text = [&](const char* t, const float* c) {
        *(int*)(*(uint32_t*)0x033487DC + 0x18) += 0x400;
        ((void* (__cdecl*)(const char*, int, void*, float, float, float, float, float, float, const float*, int, int, char, float))
            0x0041D360)(t, 0x7FFFFFFF, font, x, y, 1.0f, s, s, 0.0f, c, 3, -1, 0, 0.0f);
        *(int*)(*(uint32_t*)0x033487DC + 0x18) -= 0x400;
        y += dy;
    };
    if (P1In()) text("Player 1: in", green);
    else text("Player 1: press A to join", grey);
    char line[96];
    for (int lc = 1; lc < s_max && lc < 4; lc++) {
        if (!Pads_Connected(lc)) continue;
        _snprintf(line, sizeof(line), s_want[lc] ? "Player %d: in  (B to leave)" : "Player %d: press A to join", lc + 1);
        line[sizeof(line) - 1] = 0;
        text(line, s_want[lc] ? green : grey);
    }
    if (g_lobbyReady && StartShortcut() && !s_menuFlow) text("Press START to begin", white);
}

// Joining together (join_together=1, default). The PC connects only client 0 to the map (0x553D20); the mod
// connects the lobby players itself. They used to connect after player 1 was already playing, so the game showed
// player 1 alone first and then split. Now they connect as soon as client 0 is PRIMED (map loaded, loading screen
// still up), and the first-snapshot step (0x546C40, PRIMED -> ACTIVE) is held for every client until all lobby
// players reach it; then everyone goes in on the same frame and the first frame of the match is already split.
// After join_wait_ms (default 30 s) without everyone, the ones that are ready go in anyway.
extern "C" void __cdecl Hook_FirstSnapGate(int lc) {
    int me = s_cur;
    if (!JoinTogether() || s_max < 2 || !LobbyOn() || LobbyCount() == 0) s_gateOpen = true;
    if (!s_gateOpen) {
        s_gateWait[me] = true;
        if (!s_gateSince) { s_gateSince = GetTickCount(); Log("join: client %d ready, holding the loading screen for the lobby players", me); }
        bool all = true;
        for (int k = 0; k < s_max && k < 8; k++) if (GateParticipant(k) && !s_gateWait[k]) all = false;
        static int waitMs = -1; if (waitMs < 0) waitMs = Config_Int("join_wait_ms", 30000);
        bool late = GetTickCount() - s_gateSince > (DWORD)waitMs;
        if (all || late) {
            s_gateOpen = true;
            Log("join: %s after %lu ms: everyone goes in", all ? "all players ready" : "timed out", GetTickCount() - s_gateSince);
        } else {
            // not yet: keep the snapshot pending, so the next frame tries again
            uint8_t* cl = *(uint8_t**)0x010E8344;
            if (cl) *(int*)(cl + 0x2AB8) = 1;
            return;
        }
    }
    ((void (__cdecl*)(int))0x00546C40)(lc);
    // The loading screen belongs to the full-screen LUI root (opened while client 0 was the only active client).
    // The game closes it with "first_snapshot", sent to the root of the client's controller once 2+ clients are
    // active (0x546C40, render 0x55B47D): with everyone active at once, that is UIRoot0 and the loading card
    // stayed in player 1's view. Send it to the full root too, as the single-player path does.
    if (me == 0) {
        uint32_t L = *(uint32_t*)0x031708A0;
        const char* roots[2] = {(const char*)0x033257DC, "UIRoot0"};
        typedef unsigned char (__cdecl* Ev)(const char*, const char*, uint32_t);
        for (int r = 0; r < 2; r++) {
            if (!L || !roots[r][0] || !((Ev)0x00930820)(roots[r], "first_snapshot", L)) continue;
            ((void (__cdecl*)(const char*, int, uint32_t))0x0092D300)("controller", 0, L);
            ((void (__cdecl*)(const char*, int, uint32_t))0x0092D2C0)("activateDemoStartScreen", 0, L);
            ((void (__cdecl*)(const char*, int, uint32_t))0x0092D2C0)("openHighlightStartScreen", 0, L);
            ((void (__cdecl*)(uint32_t))0x0092AAC0)(L);
            Log("join: first_snapshot sent to %.16s", roots[r]);
        }
    }
}
// While held: the joining clients' CG_Init set the one screen placement (scrPlaceView) to their split view, and
// the loading screen drawn with it shrank into a quarter of the screen. Keep it full screen until everyone is in.
static int s_vpApplied[8];   // view count last fully applied per client (0 = never)
static void GateHoldScreen(void) {
    bool joining = false;
    for (int k = 1; k < s_max; k++) joining |= s_conn[k] && State(k) < 10;
    if (s_gateOpen || State(0) != 9 || !joining) return;
    // client 0's full CG_UpdateViewport with the one-view layout: screen placement and UIRoot0 full screen
    static const struct { float x, y, w, h; int flag; } full = {0, 0, 1, 1, 0};
    ((void (__cdecl*)(int, int, int, const void*))0x00522D60)(0, 0, 1, &full);
    s_vpApplied[0] = 0;   // the split layout is applied again when the match starts
}
static void GateReset(void) {
    if (!s_gateSince && !s_gateOpen) return;
    memset(s_gateWait, 0, sizeof(s_gateWait));
    s_gateOpen = false;
    s_gateSince = 0;
}

// Joining a match: pad k (k = 1..3) drives client k. A pad joins by pressing START once client 0 has been in
// the match for 3 s; with auto_join_all=1 every connected pad joins then without a press.
static DWORD s_inGameSince = 0;
static unsigned s_lastButtons[8];   // START edge detection; cleared when a match ends
static void AutoJoin() {
    static int mode = -1, all = 0, delay = 3000;
    if (mode < 0) { mode = Config_Int("auto_join", 1); all = Config_Int("auto_join_all", 0); delay = Config_Int("auto_join_delay_ms", 3000); }
    // players who joined in the lobby: connect now, one per frame
    for (int lc = 1; lc < s_max; lc++) {
        if (!s_want[lc] || s_conn[lc] || !Pads_Connected(lc)) continue;
        Log("lc%d: joined in the lobby -> connecting", lc);
        if (!Lc_Connect(lc)) { Log("lc%d: join failed", lc); s_want[lc] = false; }
        return;
    }
    if (!mode || !s_inGameSince || GetTickCount() - s_inGameSince < (DWORD)delay) return;   // hot-join: only in the match
    for (int lc = 1; lc < s_max && lc < Pads_Count(); lc++) {
        unsigned b = Pads_Buttons(lc);
        bool start = (b & 0x10) && !(s_lastButtons[lc] & 0x10);
        s_lastButtons[lc] = b;
        if (s_conn[lc] || !Pads_Connected(lc)) continue;
        if (!all && !start) continue;
        Log("lc%d: pad %d %s -> joining", lc, lc, start ? "pressed START" : "connected (auto_join_all)");
        if (!Lc_Connect(lc)) { Log("lc%d: join failed", lc); if (all) all = 0; }
        else s_want[lc] = true;   // stays in for the next match, as if joined in the lobby
        return;   // one per frame
    }
}

// A lobby player's connection normally goes CONNECTING (5) -> ... -> PRIMED (9) in about a second. In a play test
// player 2 stayed at state 7 when the second match started, and the loading screen was held for them until
// join_wait_ms. join_retry_ms (default 12 s): a client that long between 5 and 8 is reset to DISCONNECTED and
// AutoJoin connects it again (3 tries per match).
static DWORD s_loadSince[8];
static int s_loadTries[8];
static void JoinRetry() {
    static int ms = -1; if (ms < 0) ms = Config_Int("join_retry_ms", 12000);
    if (ms <= 0) return;
    for (int lc = 1; lc < s_max && lc < 8; lc++) {
        int st = State(lc);
        if (!s_conn[lc] || st < 5 || st > 8) { s_loadSince[lc] = 0; continue; }
        if (!s_loadSince[lc]) { s_loadSince[lc] = GetTickCount(); continue; }
        if (GetTickCount() - s_loadSince[lc] < (DWORD)ms || s_loadTries[lc] >= 3) continue;
        s_loadTries[lc]++;
        s_loadSince[lc] = 0;
        Log("lc%d: stuck at state %d for %d ms, connecting again (try %d)", lc, st, ms, s_loadTries[lc]);
        uint32_t c = Reloc_Slot(kCLLocalClients, lc);
        if (c) { *(int*)(c + 8) = 0; *(uint32_t*)c &= 7u; }
        s_conn[lc] = false;   // AutoJoin connects it again (s_want is still set)
    }
}

// SV_CalcPings (patch sv_ping_hook): every player of a split-screen match is on this machine; the mod's local
// clients 1-3 showed ~900 ms on the end scoreboard. With sv_local_ping=1 (default) their ping is player 1's
// (normally 0); the raw values are logged every 30 s.
extern "C" void __cdecl Hook_SvCalcPings(void) {
    ((void (__cdecl*)(void))0x006EBBE0)();
    static int on = -1; if (on < 0) on = Config_Int("sv_local_ping", 1);
    int n = *(int*)0x0283B980;
    uint8_t* base = *(uint8_t**)0x0283C040;
    if (!on || !base || n < 2 || s_max < 2 || (!s_conn[1] && !s_conn[2] && !s_conn[3])) return;
    int* p0 = (int*)(base + 0x2F9F8);
    static DWORD last;
    if (GetTickCount() - last > 30000) {
        last = GetTickCount();
        char line[96]; int k = 0;
        for (int i = 0; i < n && i < 4; i++) k += _snprintf(line + k, sizeof(line) - k, " %d", *(int*)(base + i * 0x4E180 + 0x2F9F8));
        Log("sv ping (raw):%s", line);
    }
    for (int i = 1; i < n && i < 8; i++) {
        uint8_t* c = base + i * 0x4E180;
        if (*(int*)c == 5) *(int*)(c + 0x2F9F8) = *p0;
    }
}

// Com_Error (0x6C37A0) on the main thread while a client k context is active: go back to context 0 first,
// so the error handling (disconnect, menu) runs on the real client 0 state. Patch com_error_ctx_hook.
volatile DWORD g_lastComErrorTick = 0;   // relaunch retries soon after a failed try (runtime.cpp)
extern "C" void __cdecl Hook_ComErrorEnter(int a) {
    g_lastComErrorTick = GetTickCount() | 1;
    {   // Com_Error(code, fmt, ...): above our argument are its saved esi, ebx and return address. Read through the
        // frame address: indexing past &a is undefined behaviour, and clang deleted this whole function body for it
        // (12-06 .. 12-09: no logging, no context switch, and it fell through into the next function).
        uint32_t* volatile f = (uint32_t*)((uintptr_t)__builtin_frame_address(0) + 8);
        int code = (int)f[4]; const char* fmt = (const char*)f[5];
        char msg[512] = "?";
        if (fmt && !IsBadReadPtr(fmt, 1)) _vsnprintf(msg, sizeof(msg) - 1, fmt, (va_list)&f[6]);
        msg[sizeof(msg) - 1] = 0;
        Log("Com_Error code %d in ctx %d (thread %lu, caller %08X): %s", code, s_cur, GetCurrentThreadId(), f[3], msg);
    }
    if (s_cur != 0 && GetCurrentThreadId() == g_mainTid) {
        Log("Com_Error in client %d context: switching back to client 0", s_cur);
        Ctx_Set(0);
    }
    ((void (__cdecl*)(int))0x007573D0)(a);
}

// Script memory (MT) free space, as MT_DumpTree (0x7E0230) counts it: head[17] words at *0x2B43280, nodes of
// 24 bytes at *0x2B42F00 (+0 and +2: child indices). Returns free buckets.
static unsigned MtCount(unsigned n) {
    if (!n) return 0;
    const uint16_t* node = (const uint16_t*)(*(uint32_t*)0x02B42F00 + n * 24);
    return 1 + MtCount(node[0]) + MtCount(node[1]);
}
static unsigned MtFreeBuckets() {
    const uint16_t* head = *(const uint16_t* const*)0x02B43280;
    if (!head || !*(uint32_t*)0x02B42F00) return 0;
    unsigned total = 0;
    for (int i = 0; i <= 16; i++) total += MtCount(head[i]) << i;
    return total;
}

// CL_ShutdownCGame (0x545710) shuts down client 0's cgame only: if flags & 0x10, CG_Shutdown(0) (0x4D9770) and
// flags &= ~0x30, then global renderer/sound teardown. Joined clients' cgames were never shut down, which leaked
// ~8500 script memory buckets per game (MT_AllocIndex failure in the 4th game). Run CG_Shutdown inside each
// joined client's context first (index 0 is client k there, as for CG_Init). Patches cgame_shutdown_hook*.
extern "C" void __cdecl Hook_ShutdownCGame(void) {
    static int on = -1; if (on < 0) on = Config_Int("lc_cg_shutdown", 1);
    if (on && s_cur == 0 && GetCurrentThreadId() == g_mainTid) {
        for (int lc = 1; lc < s_max; lc++) {
            uint32_t c = Reloc_Slot(kCLLocalClients, lc);
            if (!c || !(*(uint32_t*)c & 0x10)) continue;
            unsigned before = MtFreeBuckets();
            Ctx_Set(lc);
            ((void (__cdecl*)(int))0x004D9770)(0);
            Ctx_Set(0);
            *(uint32_t*)c &= ~0x30u;
            Log("lc%d: cgame shut down (script memory free %u -> %u)", lc, before, MtFreeBuckets());
        }
    }
    ((void (__cdecl*)(void))0x00545710)();
}

// replaces Com_Frame's call to CL_Frame(0, msec) (patch cl_frame_hook)
// fx_time_log=1 (debug): every 120 frames, each client's cg time and the shared FX system's time after its CL_Frame
static void FxTimeLog(int lc) {
    static int on = -1; if (on < 0) on = Config_Int("fx_time_log", 0);
    if (!on || g_mainFrames % 120) return;
    uint32_t sys = *(uint32_t*)0x020D2864;
    uint8_t* cg = *(uint8_t**)0x0105F75C;
    Log("fxtime: frame %u ctx %d cg time %d fx time %d", g_mainFrames, lc, cg ? *(int*)(cg + 0x4808C) : -1, sys ? *(int*)(sys + 0x2C4) : -1);
    if (sys) {   // element pool use (sys+0x370 -> +0xC, priority culling above 0x7E2) and the draw / update camera origins
        const uint8_t* s = (const uint8_t*)sys;
        const uint8_t* pool = *(const uint8_t* const*)(s + 0x370);
        const float* d = (const float*)s; const float* u = (const float*)(s + 0x140);
        Log("fxtime:   elems %d, draw cam %.0f %.0f %.0f valid %d, update cam %.0f %.0f %.0f valid %d",
            pool ? *(const int*)(pool + 0xC) : -1, d[0], d[1], d[2], *(const int*)(s + 0xC), u[0], u[1], u[2], *(const int*)(s + 0x14C));
    }
}
// FX frustum culling in split-screen. There is one FX system (0x20D2864) for every view, with one draw camera and one
// update camera (sys+0x0 / sys+0x140, built by 0x5C97B0: origin, frustum planes, plane count at +0x94). Every
// player's frame sets them, so effects were culled against another player's view: wall-buy chalk drawings missing
// unless all players looked the same way, ground fire flickering. fx_split_nocull=1 (default) stores plane count 0
// (0x5C9972: 5 planes, 0x5C99FC: 6 with a far plane) while split-screen is on, so FX does no frustum culling at all;
// the GPU still clips what is off screen.
// patches rb_3d_hook / rb_3d_hook_inline: the 3D stage of a submission. The backend uploads the model lighting
// patches (front-end data +0x462C68, written when a model gets a new lighting slot) only in the frame begin
// 0x43BB40 -> 0x457D90, which runs only for a submission flagged 1 (+0x4751BC bit 0): the frame's last one in
// split-screen. The other views' new slots were never uploaded, so their models were drawn with whatever that
// slot held before (black, grey or another model's light), different in every view and every frame.
// mlight_upload_each_view=1: upload them before every 3D stage. The patches written by this view's late model
// jobs (run after the hand-off, so filed in the next front-end data) are uploaded too; uploading one again later
// rewrites the same slot with the same data.
extern "C" void __cdecl Hook_Rb3D(void) {
    static int mode = -1;
    if (mode < 0) mode = Config_Int("mlight_upload_each_view", 1);
    if (mode && g_splitNow) {
        typedef void (__cdecl* Upload_t)(uint32_t list, uint32_t count);
        uint32_t bfd = *(uint32_t*)0x0350C884, front = *(uint32_t*)0x033487D8;
        if (bfd && !(*(uint8_t*)(bfd + 0x4751BC) & 1)) {
            uint32_t n = *(uint32_t*)(bfd + 0x462C68);
            if (n && n <= 0x1000) ((Upload_t)0x00457D90)(bfd + 0xDEC68, n);
        }
        if (front && front != bfd) {
            int spins = 0;
            while (!((int (__cdecl*)(void))0x00752F70)() && ++spins < 20000) Sleep(0);   // model jobs done
            uint32_t n = *(uint32_t*)(front + 0x462C68);
            if (n && n <= 0x1000) ((Upload_t)0x00457D90)(front + 0xDEC68, n);
        }
    }
    static int mlog = -1; if (mlog < 0) mlog = Config_Int("mlight_log", 0);
    if (mlog) { uint32_t bfd = *(uint32_t*)0x0350C884; MlCheckStaging(bfd ? *(uint32_t*)(bfd + 0x47420C) : 99); }
    ((void (__cdecl*)(void))0x0043C610)();
}
static void FxCullUpdate(void) {
    // per-client FX systems have their own player's camera, so culling stays on by default
    static int mode = -1; if (mode < 0) mode = Config_Int("fx_split_nocull", FxPerClient() ? 0 : 1);
    static int cur = -1;
    int want = mode == 1 && g_splitNow;
    if (want == cur) return;
    cur = want;
    unsigned char* a = (unsigned char*)0x005C9972 + 6; unsigned char* b = (unsigned char*)0x005C99FC + 6;
    DWORD old;
    VirtualProtect((void*)0x005C9960, 0xB0, PAGE_EXECUTE_READWRITE, &old);
    *a = want ? 0 : 5; *b = want ? 0 : 6;
    VirtualProtect((void*)0x005C9960, 0xB0, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)0x005C9960, 0xB0);
    Log("fx: frustum culling %s", want ? "off (split-screen)" : "on");
}
static bool s_smReset;
// t6mod_smlight_reset: drop every static model's lighting slot (0x458090, as at map load) before the next
// client frame, so each one is lit again when it is next drawn
void __cdecl Cmd_T6modSmLightReset(void) { s_smReset = true; }
extern "C" void __cdecl Hook_ClFrame(int lc0, int msec) {
    g_mainTid = GetCurrentThreadId();
    g_mainFrames++;
    if (s_conn[1] && g_mainFrames % 300 == 0)
        Log("status f%u: render calls lc0 %u lc1 %u, state %d/%d, cl_ingame %d, scr busy %d, uiActive %08X",
            g_mainFrames, s_rendCalls[0], s_rendCalls[1], State(0), State(1),
            *(unsigned char*)(*(uint32_t*)0x010E7E0C + 0x18), *(unsigned char*)0x011C45C0, *(uint32_t*)0x010E7E14);
    if (s_smReset) {
        s_smReset = false;
        Log("smlight: static lighting reset (%u slots were used)", *(uint32_t*)0x03954C84);
        ((void (__cdecl*)(void))0x00458090)();
    }
    ((void (__cdecl*)(int, int))kClFrame)(lc0, msec);
    if (s_cur != 0) return;
    FxTimeLog(0);
    FxCullUpdate();
    static int probeCtx = -1;
    if (probeCtx < 0) probeCtx = Config_Int("lua_probe_ctx", 0);
    if (State(0) == 10 && probeCtx == 0) LuaProbe();
    LuiOverflowPools();
    LightSlaveSync();
    if (LuiPerClient() && g_mainFrames % 600 == 0) {
        char b[600]; int o = 0;
        for (int c = 0; c < Reloc_Slots() && c < 4; c++) {
            const uint8_t* r = (const uint8_t*)Reloc_Slot(0x03325800, c);
            if (r) o += _snprintf(b + o, sizeof(b) - o, " [%d] '%.16s' act %d slot %d m %.5f %.5f", c, (const char*)r + 0x8C, r[0xAC], *(int*)(r + 0x80), ((const float*)r)[0], ((const float*)r)[5]);
        }
        const float* fm = (const float*)0x03325750;
        Log("lui roots:%s; full '%.16s' act %d, owner %d, slot %d m %.5f %.5f %.5f %.5f %.5f %.5f", b, (const char*)0x033257DC, *(uint8_t*)0x033257FC, *(int*)0x033256E4,
            *(int*)0x033257D0, fm[0], fm[5], fm[10], fm[11], fm[14], fm[15]);
        {
            uint32_t fd = *(uint32_t*)0x033487D8;
            const float* r0m = (const float*)Reloc_Slot(0x03325800, 0);
            if (fd && r0m) {
                const float* v7 = (const float*)(fd + 0x98000 + 7 * 0x150 + 0x40);
                Log("lui slot 7 proj %.5f %.5f %.5f %.5f %.5f %.5f | root0 %.5f %.5f %.5f %.5f %.5f %.5f", v7[0], v7[5], v7[10], v7[11], v7[14], v7[15],
                    r0m[0], r0m[5], r0m[10], r0m[11], r0m[14], r0m[15]);
            }
        }
        const uint8_t* r0 = (const uint8_t*)Reloc_Slot(0x03325800, 0);
        const uint8_t* r1 = (const uint8_t*)Reloc_Slot(0x03325800, 1);
        if (r0 && r1 && s_luiRoot[1]) {
            char d[700]; int q = 0;
            for (int off = 0xB0; off < 0x140 && q < 650; off += 4)
                if (*(const uint32_t*)(r0 + off) != *(const uint32_t*)(r1 + off))
                    q += _snprintf(d + q, sizeof(d) - q, " +%X %08X/%08X", off, *(const uint32_t*)(r0 + off), *(const uint32_t*)(r1 + off));
            Log("lui neighbours slot0/slot1 differ:%s", q ? d : " none");
        }
    }
    {
        static int mtLog = -1; if (mtLog < 0) mtLog = Config_Int("mt_log", 1);
        static int lastState = -1;
        int st = State(0);
        if (mtLog && ((st == 10 && g_mainFrames % 3600 == 0) || st != lastState))
            Log("mt: free buckets %u (state %d, clients %d%d%d)", MtFreeBuckets(), st, s_conn[1], s_conn[2], s_conn[3]);
        lastState = st;
    }
    if (s_conn[1] && g_mainFrames % 300 == 150 && Config_Int("skin_debug", 0)) {
        const uint32_t* k = (const uint32_t*)0x03942D10;
        uint32_t fe = *(uint32_t*)0x033487D8;
        Log("skin: %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X | idx %u, frame cache %08X used2 %08X",
            k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], k[10], k[11], k[12], k[13], k[14], k[15],
            k[16], k[17], k[18], k[19], *(uint32_t*)0x03942D7C, fe ? *(uint32_t*)(fe + 0x474198) : 0,
            fe ? *(uint32_t*)(fe + 0x47419C) : 0);
    }
    // Session end (game over -> menu, disconnect, error): client 0 left the match. The others had their
    // server-side players freed with it; running their frames now fails CL_SetCGameTime (!cl->snap.valid).
    EndGameUpdate();
    SplitNowUpdate();
    if (State(0) < 9) {
        GateReset();
        for (int lc = 1; lc < s_max; lc++) {
            if (!s_conn[lc]) continue;
            s_conn[lc] = false;
            LuiRootDrop(lc);
            s_visBits[lc] = 0;
            memset(s_scoreCache[lc], 0, kScoreCacheSize);
            memset(s_burnState[lc], 0, kBurnStateSize);
            IkReset(lc);
            uint32_t c = Reloc_Slot(kCLLocalClients, lc);
            if (c) {
                *(int*)(c + 8) = 0;           // CA_DISCONNECTED, as client 0 at the menu
                // back to the flags of a never-connected client (active, initialised, invited): with 0x8/0x20
                // still set, 0x553EC0 takes the restart path and skips CL_InitCGame (CG_Init) next match
                *(uint32_t*)c &= 7u;
            }
            Log("lc%d: client 0 left the match (state %d): client %d dropped", lc, State(0), lc);
        }
        if (s_inGameSince) {
            // client DObj handles (map [lc][0x701] words at 0x254D0D0, relocated per client) point into the shared
            // DObj pool, which the next match's CL_InitCGame resets (0x6CA920) for client 0's slot only; stale
            // handles of clients 1+ crashed the next match. Clear every other slot.
            for (int k = 1; k < Reloc_Slots(); k++) {
                uint32_t m = Reloc_Slot(0x0254D0D0, k);
                if (m) memset((void*)m, 0, 0xE02);
            }
        }
        s_inGameSince = 0;
        memset(s_lastButtons, 0, sizeof(s_lastButtons));
        memset(s_loadSince, 0, sizeof(s_loadSince));
        memset(s_loadTries, 0, sizeof(s_loadTries));
        LobbyPoll();
        UiPoll();
    } else {
        if (State(0) == 10 && !s_inGameSince) s_inGameSince = GetTickCount();
        // test aid (tp_test_ms, ini only): this long into the match, player 1's camera goes third person through
        // the game's own setter (0x4CD5D0, as the client script setthirdperson does), to check the per-player FOV
        static int tpMs = -1; static bool tpDone;
        if (tpMs < 0) tpMs = Config_Int("tp_test_ms", 0);
        if (tpMs > 0 && !tpDone && s_inGameSince && s_cur == 0 && GetTickCount() - s_inGameSince >= (DWORD)tpMs) {
            tpDone = true;
            ((void (__cdecl*)(int, char))0x004CD5D0)(0, 1);
            Log("tp_test: player 1's camera set to third person");
        }
        s_menuFlow = false;
        s_lobbySeen = false;
        JoinRetry();
        AutoJoin();
        GateHoldScreen();
        ProfileSlots();
        ScoreboardPoll();
    }
    for (int lc = 1; lc < s_max; lc++) {
        if (!s_conn[lc]) continue;
        if (!Ctx_Set(lc)) continue;
        ReadLoopback();
        ((void (__cdecl*)(int, int))kClFrame)(0, msec);
        FxTimeLog(lc);
        {   // the game's HUD for this player: build its LUI root 30 frames into the game
            static int inGame[8];
            if (State(lc) != 10) inGame[lc] = 0;
            else if (LuiPerClient() && !s_luiRoot[lc] && ++inGame[lc] >= 30) LuiRootCreate(lc);
        }
        {   // lua_probe_ctx=k (debug): run the Lua probe in client k's context instead of client 0's
            static int pc = -1;
            if (pc < 0) pc = Config_Int("lua_probe_ctx", 0);
            if (pc == lc && State(lc) == 10) LuaProbe();
        }
        Ctx_Set(0);
        s_clFrames++;
        static int lastState[8];
        int st = State(lc);
        if (st != lastState[lc]) {
            uint32_t cg = s_blk[0] + (uint32_t)lc * kBlocks[0].stride;
            Log("lc%d: state %d -> %d (frame %u), cg %08X +699C8 %08X +699CC %08X (cgArray %08X)", lc, lastState[lc], st,
                s_clFrames, cg, *(uint32_t*)(cg + 0x699C8), *(uint32_t*)(cg + 0x699CC), *(uint32_t*)0x0105F75C);
            lastState[lc] = st;
        }
        // CL_SetCGameTime (0x546E30) leaves PRIMED only after clc+0x2434D ("warmed") is set, which needs the
        // global load progress (0x581480) to read exactly 1; a second client's CG_Init doesn't get it there.
        static uint32_t primedSince[8];
        if (st != 9) primedSince[lc] = 0;
        else if (!primedSince[lc]) primedSince[lc] = s_clFrames;
        else if (s_clFrames - primedSince[lc] == 60) {
            uint8_t* clc = (uint8_t*)(s_blk[4] + (uint32_t)lc * kBlocks[4].stride);
            if (!clc[0x2434D]) { clc[0x2434D] = 1; Log("lc%d: primed for 60 frames, marking shaders warmed", lc); }
        }
        if (st == 9 && s_clFrames % 200 == 0) {
            const uint8_t* clc = (const uint8_t*)(s_blk[4] + (uint32_t)lc * kBlocks[4].stride);
            const uint8_t* cl = (const uint8_t*)(s_blk[3] + (uint32_t)lc * kBlocks[3].stride);
            Log("lc%d primed: warmed %d movieWait %d newSnap %d snapValid %d snapFlags %X serverTime %d",
                lc, clc[0x2434D], clc[0x2434E], *(int*)(cl + 0x2AB8), *(int*)(cl + 0x50), *(int*)(cl + 0x54),
                *(int*)(cl + 0x58));
        }
        // CL_Frame sets cl_ingame from the current client's state: put client 0's back
        ((void (__cdecl*)(uint32_t, int))0x00759330)(*(uint32_t*)0x010E7E0C, State(0) == 10);
    }
}

// SCR_UpdateFrame (0x55C130) counts the active clients into r_num_viewports and calls CL_CGameRendering
// (0x55AF40, lc in eax) for each (loop limit raised by lc). CL_CGameRendering was compiled for client 0
// (state, cgArray), so client lc >= 1 is drawn inside its context as client 0. Patch cgame_render_hook.
static const uint32_t kCGameRendering = 0x0055AF40;
static uint32_t s_renders = 0;
static int CallCGameRendering(int lc) {
    int r;
    uint32_t f = kCGameRendering;
    __asm__ volatile("call *%%ecx" : "=a"(r), "+c"(f) : "a"(lc) : "edx", "memory", "cc");
    return r;
}
// render command buffer (*0x33487DC): +0 base, +4 used, +8 reserved, +0x10 size
static uint32_t CmdUsed(void) {
    uint32_t b = *(uint32_t*)0x033487DC;
    return b ? *(uint32_t*)(b + 4) : 0;
}
static uint32_t CmdSize(void) {
    uint32_t b = *(uint32_t*)0x033487DC;
    return b ? *(uint32_t*)(b + 0x10) : 0;
}
// Split-screen view rectangles. CG_UpdateViewport (0x522D60(lc, index, count, layout)) writes cgs view
// x/y/w/h/aspect and the screen placement from a layout table (0xC8426C) whose PC copy only has the
// one-view entries, so we pass our own. The screen placement (scrPlaceView, 0x11E2950) has one slot, so
// it is set again before each view is drawn; the full call (it also resizes the LUI root) only on a change.
struct VpLayout { float x, y, w, h; int flag; };
// vp_layout=1 (default): the console's widescreen layout (PS3 CG_UpdateViewport 0xce838, table 0xca6528 used when
// wideScreen=1): 2 players top/bottom at 80% width (x 0.1), 3 players two top quarters + bottom centre quarter.
// vp_layout=2: the console's 4:3 table (0xca63e8): 2 full-width halves, 3rd player full width at the bottom.
// vp_layout=0: the mod's earlier layout (player 1 full width on top with 3 players).
static const VpLayout kVpConsoleWide[5][4] = {
    {},
    {{0, 0, 1, 1, 0}},
    {{.1f, 0, .8f, .5f, 0}, {.1f, .5f, .8f, .5f, 0}},
    {{0, 0, .5f, .5f, 1}, {.5f, 0, .5f, .5f, 1}, {.25f, .5f, .5f, .5f, 1}},
    {{0, 0, .5f, .5f, 1}, {.5f, 0, .5f, .5f, 1}, {0, .5f, .5f, .5f, 1}, {.5f, .5f, .5f, .5f, 1}},
};
static const VpLayout kVpConsole43[5][4] = {
    {},
    {{0, 0, 1, 1, 0}},
    {{0, 0, 1, .5f, 0}, {0, .5f, 1, .5f, 0}},
    {{0, 0, .5f, .5f, 1}, {.5f, 0, .5f, .5f, 1}, {0, .5f, 1, .5f, 0}},
    {{0, 0, .5f, .5f, 1}, {.5f, 0, .5f, .5f, 1}, {0, .5f, .5f, .5f, 1}, {.5f, .5f, .5f, .5f, 1}},
};
static const VpLayout kVpOld[5][4] = {
    {},
    {{0, 0, 1, 1, 0}},
    {{0, 0, 1, .5f, 0}, {0, .5f, 1, .5f, 0}},
    {{0, 0, 1, .5f, 0}, {0, .5f, .5f, .5f, 0}, {.5f, .5f, .5f, .5f, 0}},
    {{0, 0, .5f, .5f, 0}, {.5f, 0, .5f, .5f, 0}, {0, .5f, .5f, .5f, 0}, {.5f, .5f, .5f, .5f, 0}},
};
static const VpLayout (*VpTable(void))[4] {
    static int mode = -1;
    if (mode < 0) mode = Config_Int("vp_layout", 1);
    return mode == 0 ? kVpOld : mode == 2 ? kVpConsole43 : kVpConsoleWide;
}
// Screen placement safe areas (scrPlace, 0x7C bytes; filled by 0x57E4D0 -> 0x57E170): rects {x0, y0, x1, y1}
// at [6] and [10] in virtual units, [20] and [24] in pixels, relative to the view ([16]/[17] = view size in
// pixels, [4]/[5] = virtual units per pixel). 0x57E170 insets them by the TV safe-area margin only where the
// view touches the screen's edge, so a top view had the margin at its top and a bottom view at its bottom
// (bottom-row HUDs sat ~54 px higher at 720p). Split each axis's total inset evenly between both sides
// (no change for one full-screen view). place_even=0 turns it off.
static void EvenSafeArea(float* p) {
    static int on = -1;
    if (on < 0) on = Config_Int("place_even", 1);
    if (!on) return;
    const int at[4] = {6, 10, 20, 24};
    for (int r = 0; r < 4; r++) {
        float* q = p + at[r];
        float W = p[16], H = p[17];
        if (r < 2) { W *= p[4]; H *= p[5]; }
        float ix = (q[0] + (W - q[2])) * 0.5f, iy = (q[1] + (H - q[3])) * 0.5f;
        // the "user" safe area ([10], [24]; hud elements aligned user_*): client 0's comes from its profile
        // (0x671B00 0x24/0x25, the whole view on PC); clients 1-3 have no profile and got the TV margin.
        // Same as client 0: the whole view.
        if (r & 1) ix = iy = 0;
        q[0] = ix; q[2] = W - ix; q[1] = iy; q[3] = H - iy;
    }
}
static void ViewsInGame(int lc, int* idx, int* n) {
    *idx = 0; *n = 0;
    for (int k = 0; k < s_max && k < 4; k++) {
        bool in = k == 0 ? State(0) == 10 : (!s_soloView && s_conn[k] && State(k) == 10);
        if (!in) continue;
        if (k == lc) *idx = *n;
        (*n)++;
    }
}
// in client lc's context (or client 0 outside any context)
static void ApplyViewport(int lc, int idx, int n) {
    if (n < 1 || n > 4 || idx >= n) return;
    static int rev = -1;
    if (rev < 0) rev = Config_Int("vp_reverse", 0);   // debug: views in reverse order
    const VpLayout* L = &VpTable()[n][rev ? n - 1 - idx : idx];
    // client 0: the game's CG_UpdateViewport (it also resizes client 0's LUI root). Clients 1-3 have no LUI
    // root of their own: the full path ran LUI scripts in their context (crashed in Lua callbacks), so they
    // always take the direct path below.
    if (s_vpApplied[lc] != n && lc != 0) {
        s_vpApplied[lc] = n;
        Log("viewport: client %d -> view %d of %d (%.2f %.2f %.2f %.2f)", lc, idx, n, L->x, L->y, L->w, L->h);
    }
    if (s_vpApplied[lc] != n) {
        ((void (__cdecl*)(int, int, int, const VpLayout*))0x00522D60)(0, idx, n, L);
        s_vpApplied[lc] = n;
        // The Lua HUD sizes its safe area (GetUserSafeAreaForController: the view's shape) on the
        // "update_safe_area" event, which the game sends only from its own root setup (0x93201B, to a root
        // name that is not set on PC). Send it to UIRoot0 after a split change, or the HUD keeps the 16:9 box
        // it was built with (the full-screen HUD at half size in the middle of a wide view).
        static int sendEv = -1;
        if (sendEv < 0) sendEv = Config_Int("lui_wide_root", 1);
        uint32_t Ls = *(uint32_t*)0x031708A0;
        if (sendEv && Ls) {
            if (((unsigned char (__cdecl*)(uint32_t, const char*, uint32_t))0x00930820)((uint32_t)"UIRoot0", (const char*)0x00BE254C, Ls)) {
                ((void (__cdecl*)(const char*, int, uint32_t))0x0092D300)((const char*)0x00B10630, 0, Ls);
                ((void (__cdecl*)(uint32_t))0x0092AAC0)(Ls);
                Log("lui: sent update_safe_area for %d views", n);
            }
        }
        Log("viewport: client %d -> view %d of %d (%.2f %.2f %.2f %.2f)", lc, idx, n, L->x, L->y, L->w, L->h);
        return;
    }
    if (lc != 0 && s_luiRoot[lc] && s_luiVp[lc] != n) {
        // client k's own LUI root: the game's CG_UpdateViewport resizes it (0x931E40), then update_safe_area
        // to that root as for client 0; the direct path below still runs every frame
        s_luiVp[lc] = n;
        ((void (__cdecl*)(int, int, int, const VpLayout*))0x00522D60)(0, idx, n, L);
        uint32_t Ls = *(uint32_t*)0x031708A0;
        const char* name = (const char*)LuiRootMem(lc) + 0x8C;
        if (Ls && ((unsigned char (__cdecl*)(uint32_t, const char*, uint32_t))0x00930820)((uint32_t)name, (const char*)0x00BE254C, Ls)) {
            ((void (__cdecl*)(const char*, int, uint32_t))0x0092D300)((const char*)0x00B10630, 0, Ls);
            ((void (__cdecl*)(uint32_t))0x0092AAC0)(Ls);
            Log("lui: sent update_safe_area to %s for %d views", name, n);
        }
    }
    int W = *(int*)0x010F0D14, H = *(int*)0x010F0D18;
    float A = *(float*)0x010F0D34;
    int* cgs = *(int**)0x0105F738;
    cgs[0] = (int)(W * L->x); cgs[1] = (int)(H * L->y); cgs[2] = (int)(W * L->w); cgs[3] = (int)(H * L->h);
    float asp = L->w * A / L->h;
    memcpy(&cgs[4], &asp, 4);
    memcpy(&cgs[5], &L->x, 16);
    ((void (__cdecl*)(unsigned char))0x004120E0)(n == 1);
    uint32_t place = ((uint32_t (__cdecl*)(int))0x0057E050)(0);
    unsigned char fl = ((unsigned char (__cdecl*)(int))0x00966A40)(0);
    ((void (__cdecl*)(uint32_t, int, int, int, int, float, unsigned char))0x0057E800)(place, cgs[0], cgs[1], cgs[2], cgs[3], A, fl);
    EvenSafeArea((float*)place);
    static int placeLog = -1, logged[8];
    if (placeLog < 0) placeLog = Config_Int("place_log", 0);
    if (placeLog && logged[lc] != n) {
        logged[lc] = n;
        const float* p = (const float*)place;
        char buf[600]; int o = 0;
        for (int i = 0; i < 31 && o < 560; i++) o += snprintf(buf + o, sizeof(buf) - o, " [%d]%.1f", i, p[i]);
        Log("place: client %d view %d of %d:%s", lc, idx, n, buf);
    }
}

static bool SplitActive(void) { int vi, vn; ViewsInGame(0, &vi, &vn); return vn >= 2; }
// Player 1's LUI HUD size in a split view, relative to the game's (half its full-screen size in a 360-px-high
// view): lui_split_scale_pct=140 draws it 1.4x larger, about the size of players 2-4's script HUD.
static float LuiSplitScale(void) {
    static float s = 0;
    if (s == 0) {
        int pct = Config_Int("lui_split_scale_pct", 120);
        if (pct < 50 || pct > 300) pct = 100;
        s = pct / 100.0f;
    }
    return s;
}
// The split HUD zoom (LuiSplitScale, applied to each root's matrix below) also zoomed the pause menu, whose
// title and button prompts sit at the root's edges: they were cut off in every view (play test 2026-12-08). While
// any player's menu is open, every root is drawn at zoom 1 (LuiZoomMenus, each frame); the HUD's zoom comes back
// when the menus close. s_zoom: per root, the HUD's zoom (set by Hook_LuiRootRect) and the zoom in its matrix now.
static struct { void* root; float hud, cur; } s_zoom[8];
static void LuiZoomSet(void* root, float z) {   // root's matrix was just rebuilt with zoom z
    int f = -1;
    for (int i = 0; i < 8; i++) if (s_zoom[i].root == root) { f = i; break; }
    if (f < 0) for (int i = 0; i < 8; i++) if (!s_zoom[i].root) { f = i; break; }
    if (f < 0) return;
    s_zoom[f].root = root; s_zoom[f].hud = z; s_zoom[f].cur = z;
}
static void LuiZoomMenus(bool menuOpen) {
    static int on = -1; if (on < 0) on = Config_Int("lui_menu_unzoom", 1);
    if (!on) return;
    for (int i = 0; i < 8; i++) {
        if (!s_zoom[i].root || s_zoom[i].cur <= 0) continue;
        float target = menuOpen ? 1.0f : s_zoom[i].hud;
        if (target == s_zoom[i].cur) continue;
        float* m = (float*)s_zoom[i].root;
        float k = target / s_zoom[i].cur;
        for (int j = 0; j < 8; j++) m[j] *= k;
        ((char (__cdecl*)(const float*, float*))0x00963000)(m, m + 16);
        s_zoom[i].cur = target;
    }
}
// Client 0's LUI root rectangle (patch lui_root_rect_hook, the call to 0x931CB0 in 0x931E40). The game passes
// (0, 0, 720 * 16/9 * w, 720 * h) for a view of w x h screen fractions; the Lua HUD fits a 1280x720 layout
// into the root's height, so a 1 x 0.5 view got the full-screen HUD at half size in its middle. Same shape,
// scaled to 720 units high: the projection is unchanged and the HUD's edges reach the view's edges.
extern "C" void __cdecl Hook_LuiRootRect(void* root, float x0, float y0, float x1, float y1) {
    static int on = -1;
    if (on < 0) on = Config_Int("lui_wide_root", 1);
    float h = y1 - y0;
    bool split = on && h > 1.0f && h < 719.0f;
    if (split) {
        float k = 720.0f / h;
        x0 *= k; y0 *= k; x1 *= k; y1 *= k;
    }
    ((void (__cdecl*)(void*, float, float, float, float))0x00931CB0)(root, x0, y0, x1, y1);
    // Larger HUD: LUI maps 720 units to the view's height through the root's matrix (root +0, 16 floats; rows 0
    // and 1 give clip x and y; inverse at +0x40, used for picking), whatever the root's size. Zoom clip x/y by
    // the scale about the view's centre; Hook_LuiSafeArea shrinks the safe area by the same factor, so items
    // anchored to it still end at the view's edges.
    float sc = LuiSplitScale();
    float* m = (float*)root;
    static int logOn = -1;
    if (logOn < 0) logOn = Config_Int("place_log", 0);
    if (logOn) Log("lui root (ctx %d): rect %.1f %.1f %.1f %.1f split %d, m %.5f %.5f %.5f %.4f / %.5f %.5f %.5f %.4f / %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f",
                   s_cur, x0, y0, x1, y1, (int)split, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    if (split && sc != 1.0f) {
        for (int i = 0; i < 8; i++) m[i] *= sc;
        ((char (__cdecl*)(const float*, float*))0x00963000)(m, m + 16);
    }
    LuiZoomSet(root, split ? sc : 1.0f);
}
// lui_split_edge_r / lui_split_edge_b: how far (720-high units, before the scale) player 1's safe area reaches
// past the right and bottom edges of a split view
static float EdgeR(void) { static int v = -9999; if (v == -9999) v = Config_Int("lui_split_edge_r", 0); return (float)v; }
static float EdgeB(void) { static int v = -9999; if (v == -9999) v = Config_Int("lui_split_edge_b", 0); return (float)v; }
// LUI's GetUserSafeAreaForController (0x938B50, patch lui_safearea_hook on its registration): pushes left, top,
// right, bottom of the view's safe area in units of a 720-high screen. While split, divided by the same
// scale as the root, so the HUD's layout still spans the (smaller) root and every item is drawn larger.
extern "C" int __cdecl Hook_LuiSafeArea(uint32_t L) {
    uint32_t top0 = *(uint32_t*)(L + 0x24);
    int r = ((int (__cdecl*)(uint32_t))0x00938B50)(L);
    int vi, vn;
    ViewsInGame(0, &vi, &vn);
    float s = LuiSplitScale();
    float in[4] = {0, 0, 0, 0}, out[4] = {0, 0, 0, 0};
    bool four = r == 4 && *(uint32_t*)(L + 0x24) == top0 + 32;
    // Inside client k's context (its own LUI root, lui_per_client) the game returns an empty safe area (that
    // controller has no profile settings): the HUD was squeezed into a 50x35 box. Every view has the same size
    // in the console layouts, so client k gets client 0's (cached here, before the scaling below).
    static float c0[4];
    static bool haveC0;
    if (four) {
        for (int i = 0; i < 4; i++) {
            uint32_t* o = (uint32_t*)(top0 + i * 8);
            if (o[0] != 3) continue;
            float v; memcpy(&v, &o[1], 4);
            if (s_cur == 0) { c0[i] = v; if (i == 3) haveC0 = true; }
            else if (haveC0) v = c0[i];
            in[i] = v;
            memcpy(&o[1], &v, 4);
            if (vn >= 2) {
                v /= s;
                // the HUD's own right/bottom margins (ammo, points) were made for a TV-safe full screen and grow
                // with the scale: push those edges out so player 1's ammo sits where players 2-4's does
                if (i == 2) v += EdgeR();
                if (i == 3) v += EdgeB();
                memcpy(&o[1], &v, 4);
            }
            out[i] = v;
        }
    }
    static int logOn = -1;
    if (logOn < 0) logOn = Config_Int("place_log", 0);
    if (logOn && four)
        Log("lui safe area (%d views): in %.1f %.1f %.1f %.1f -> out %.1f %.1f %.1f %.1f", vn,
            in[0], in[1], in[2], in[3], out[0], out[1], out[2], out[3]);
    return r;
}
// LUI's SetViewport (patches lui_setviewport_hook_a/b): ignored while the mod lays out 2+ views
extern "C" void __cdecl Hook_LuiSetViewport(int lc, int idx, int count, const void* layout) {
    int vi, vn;
    ViewsInGame(0, &vi, &vn);
    if (vn >= 2) return;
    ((void (__cdecl*)(int, int, int, const void*))0x00522D60)(lc, idx, count, layout);
}

// Cursor hints ("Hold [Use] to buy ...") for clients 1-3. The game draws them only from LUI's ownerdraw
// (CG_OwnerDraw 0x4E5790, id 0x48 -> 0x4DD150), and LUI runs for client 0 only. 0x4DD150 is plain cgame code
// (reads cg's cursor hint state, queues 2D text), so it is called here inside client k's context after its
// view is drawn. Arguments: edi = rectDef {x, y, w, h, horzAlign, vertAlign}; stack: localClientNum, font,
// scale, color*, textStyle.
extern "C" __attribute__((naked)) void CallCursorHint(const void* rect, int lc, uint32_t font, float scale,
                                                      const float* color, int style) {
    __asm__ volatile(
        "pushl %edi\n\t"
        "movl 8(%esp), %edi\n\t"
        "pushl 28(%esp)\n\t"
        "pushl 28(%esp)\n\t"
        "pushl 28(%esp)\n\t"
        "pushl 28(%esp)\n\t"
        "pushl 28(%esp)\n\t"
        "movl $0x004DD150, %eax\n\t"
        "call *%eax\n\t"
        "addl $20, %esp\n\t"
        "popl %edi\n\t"
        "ret");
}
static void DrawCursorHint(void) {
    static int on = -1;
    static float y, sc;
    if (on < 0) {
        on = Config_Int("lc_cursor_hints", 1);
        y = (float)Config_Int("lc_hint_y", 60);
        sc = Config_Int("lc_hint_scale_pct", 40) / 100.0f;
    }
    uint32_t font = *(uint32_t*)0x0105FC14;   // cgMedia smallFont (CG_Init)
    if (!on || !font) return;
    struct { float x, y, w, h; int horz, vert; } rc = {-160.0f, y, 320.0f, 24.0f, 2, 2};   // centre / centre
    static int hintLog = Config_Int("lc_hint_log", 0);
    if (hintLog) {   // debug: cg cursor hint type / string index per client, on change
        static int last[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
        uint32_t cg = *(uint32_t*)0x0105F75C;
        int k = Ctx_Current() & 7, t = cg ? *(int*)(cg + 0x695F8) : -1, i = cg ? *(int*)(cg + 0x69604) : -1;
        if (t * 1000 + i != last[k]) { last[k] = t * 1000 + i; Log("hint lc%d: type %d string %d", k, t, i); }
    }
    static int predLog = Config_Int("lc_pred_log", 0);
    if (predLog) {   // debug: prediction misses (CG_PredictPlayerState error time cg+0x4AE64, vector +0x4AE68) per 10 s
        static int lastT[8], misses[8]; static DWORD since[8]; static float worst[8];
        uint32_t cg = *(uint32_t*)0x0105F75C;
        int k = Ctx_Current() & 7;
        if (cg) {
            int t = *(int*)(cg + 0x4AE64);
            const float* e = (const float*)(cg + 0x4AE68);
            if (t != lastT[k]) {
                lastT[k] = t; misses[k]++;
                float m = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
                if (m > worst[k]) worst[k] = m;
            }
            if (!since[k]) since[k] = GetTickCount();
            if (GetTickCount() - since[k] >= 10000) {
                Log("pred lc%d: %d prediction misses in 10 s, largest error^2 %.2f", k, misses[k], worst[k]);
                misses[k] = 0; worst[k] = 0; since[k] = GetTickCount();
            }
        }
    }
    float white[4] = {1, 1, 1, 1};   // written: the hint fades by scaling white[3]
    CallCursorHint(&rc, 0, font, sc, white, 3);
}

// Actors (zombies) are culled before they go into the scene: CG_Actor (0x499A50) tests their bounds with
// 0x40FD70(mins, maxs, localClientNum) against the view frustum block 0x334577C + lc * 0x360, which the
// renderer's view setup (0x40E7A0) fills when it draws a view. Every client draws as client 0, so block 0
// always held the frustum of the view drawn before: client 1's zombies were culled with client 0's camera,
// client 0's with the last client's, and so on. A zombie outside that other camera had no body (its fire and
// other effects still drew) until it came into the other player's view, e.g. to attack them.
// lc_cull_per_view=1: keep each client's own frustum and put it back before that client's view is built.
// Called right before a view's CG frame; by then the previous view has been drawn (Ctx_Set waited for it),
// so block 0 holds that view's frustum.
static void ViewFrustumSwap(int lc, int vn) {
    static int on = -1;
    if (on < 0) on = Config_Int("lc_cull_per_view", 1);
    static uint8_t saved[4][0x360];
    static bool valid[4];
    static int prev = -1;
    uint8_t* blk = (uint8_t*)0x0334577C;
    if (!on || lc < 0 || lc > 3) return;
    if (vn < 2) { prev = -1; memset(valid, 0, sizeof(valid)); return; }
    if (prev >= 0 && prev != lc) { memcpy(saved[prev], blk, sizeof(saved[0])); valid[prev] = true; }
    if (valid[lc]) memcpy(blk, saved[lc], sizeof(saved[0]));
    prev = lc;
    static int logged;
    if (logged < 4) { logged++; Log("cull: view frustum swap for client %d (renderer view index %d)", lc, *(int*)0x034ADC70); }
}

extern "C" int __cdecl CGameRenderingC(int lc) {
    static int swapOrder = -1;
    if (swapOrder < 0) swapOrder = Config_Int("vp_swap_order", 0);   // debug: draw client 1 first
    if (swapOrder && s_cur == 0 && (lc == 0 || lc == 1) && s_conn[1] && State(1) == 10) lc ^= 1;
    static int skipLc = -2;
    if (skipLc == -2) skipLc = Config_Int("vp_skip_lc", -1);   // debug: don't draw this client while split
    if (lc == skipLc && s_conn[1] && State(1) == 10) return 0;
    static uint32_t n;
    if (lc >= 0 && lc < 8) s_rendCalls[lc]++;
    uint32_t u0 = CmdUsed();
    int r, vi, vn;
    ViewsInGame(lc, &vi, &vn);
    if (lc == 0 || s_cur != 0) {
        if (lc == 0 && s_cur == 0 && (vn >= 2 || s_vpApplied[0] >= 2)) ApplyViewport(0, vi, vn);
        if (lc == 0 && s_cur == 0) ViewFrustumSwap(0, vn);
        r = CallCGameRendering(lc);
        if (lc == 0) s_lastViewLc = 0;
    } else {
        if (State(lc) != 10 || !Ctx_Set(lc)) return 0;
        ApplyViewport(lc, vi, vn);
        ViewFrustumSwap(lc, vn);
        r = CallCGameRendering(0);
        s_lastViewLc = lc;
        DrawCursorHint();
        Ctx_Set(0);
        s_renders++;
    }
    {
        static uint32_t dbg;
        int* cg = *(int**)0x0105F738;
        if (vn >= 2 && (dbg++ % 300) < 2)
        {
            int* rd = (int*)(*(uint32_t*)0x0105F75C + 0x4D890);
            Log("vp lc%d (view %d of %d): cgs rect after draw %d %d %d %d, client 0 refdef %d %d %d %d, frame views %u",
                lc, vi, vn, cg[0], cg[1], cg[2], cg[3], rd[0], rd[1], rd[2], rd[3], *(uint32_t*)0x03509DD0);
        }
    }
    if (s_renders && (n++ % 1201) < 2 && n < 20000)
        Log("render lc%d: fe %u cmd buffer %u -> %u of %u (rsv %u)", lc, *(uint32_t*)0x039ACA90, u0, CmdUsed(), CmdSize(), *(uint32_t*)(*(uint32_t*)0x033487DC + 8));
    return r;
}
extern "C" __attribute__((naked)) void Hook_CGameRendering(void) {
    __asm__ volatile("pushl %eax\n\tcall _CGameRenderingC\n\taddl $4, %esp\n\tret");
}

// SCR_UpdateFrame's end of a split-screen view that is not the last one (patch viewport_end_hook).
// Before the frame's last end the game runs 0x41EB60: end-of-list command, rewind the command buffer, and
// zero the pending view count (0x3509DD0). This end had none of it, so the first view's command buffer
// grew until it overflowed. 0x41EB60 itself can't be used here: zeroing the view count before the submit
// leaves the first view with no 3D scene. So: end-of-list command, submit, then rewind that buffer.
// scene_log=1: models in the scene of the view about to be submitted (animated DObjs 0x345B404, rigid models
// 0x348000C), per client, every ~300 views
static void SceneLog(const char* where) {
    static int on = -1;
    if (on < 0) on = Config_Int("scene_log", 0);
    if (!on) return;
    static uint32_t n;
    static int sumD[4], sumM[4], cnt[4];
    int lc = Ctx_Current() & 3;
    sumD[lc] += *(int*)0x0345B404; sumM[lc] += *(int*)0x0348000C; cnt[lc]++;
    if (++n % 1200 == 0) {
        Log("scene (%s): avg dobjs/models per view: c0 %d/%d  c1 %d/%d  c2 %d/%d  c3 %d/%d", where,
            cnt[0] ? sumD[0] / cnt[0] : -1, cnt[0] ? sumM[0] / cnt[0] : -1, cnt[1] ? sumD[1] / cnt[1] : -1, cnt[1] ? sumM[1] / cnt[1] : -1,
            cnt[2] ? sumD[2] / cnt[2] : -1, cnt[2] ? sumM[2] / cnt[2] : -1, cnt[3] ? sumD[3] / cnt[3] : -1, cnt[3] ? sumM[3] / cnt[3] : -1);
        memset(sumD, 0, sizeof(sumD)); memset(sumM, 0, sizeof(sumM)); memset(cnt, 0, sizeof(cnt));
    }
}
static bool s_mergedEnd;
extern "C" void __cdecl Hook_FrameEnd(uint32_t flags) {
    SceneLog("frame end");
    if (s_mergedEnd) {
        flags |= 1; s_mergedEnd = false;
        static uint32_t dbg;
        uint32_t fd = *(uint32_t*)0x033487D8;
        if (fd && dbg == 600) {   // debug: raw view records for offline diffing
            uint32_t nv = *(uint32_t*)(fd + 0x47420C), vi = *(uint32_t*)(fd + 0x474210);
            char path[MAX_PATH];
            _snprintf(path, sizeof(path), "%st6mod_views.bin", g_cfg.dir);
            HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, (void*)vi, nv * 0xC50, &w, nullptr); CloseHandle(h); }
            Log("views: wrote %u view records to %s", nv, path);
        }
        if (fd && (dbg++ % 300) == 0) {
            uint32_t nv = *(uint32_t*)(fd + 0x47420C), vi = *(uint32_t*)(fd + 0x474210);
            for (uint32_t i = 0; i < nv && i < 4; i++) {
                int* v = (int*)(vi + i * 0xC50);
                char line[700]; int n = 0;
                for (int k = 0x150 / 4; k < 0x1C0 / 4; k++) n += _snprintf(line + n, sizeof(line) - n, "%s%d", (k % 4) ? " " : " | ", v[k]);
                Log("frame view %u/%u +150:%s", i, nv, line);
                Log("  +780 %d  +968 %d  +ad0 %d  +794 %08X", v[0x780 / 4], *((unsigned char*)v + 0x968), *((unsigned char*)v + 0xAD0), v[0x794 / 4]);
            }
        }
    }
    ((void (__cdecl*)(uint32_t))0x0041C7E0)(flags);
}
bool Compose_Enabled();
static void* AllocRenderCmd(uint32_t size, uint32_t type) {   // 0x41C9D0: edi = size, edx = type
    void* r;
    uint32_t f = 0x0041C9D0;
    __asm__ volatile("call *%%ecx" : "=a"(r), "+c"(f), "+d"(type) : "D"(size) : "memory", "cc");
    return r;
}
extern "C" void __cdecl Hook_ViewportEnd(uint32_t flags) {
    SceneLog("view end");
    static int mode = -1;
    if (mode < 0) mode = Config_Int("vp_end_mode", 1);
    // 3 = merge: no end between views; all views go into one frame submission (the backend draws every
    //     view of a frame, up to 4). 1 = end-of-list, submit, rewind. 2 = 0x41EB60. 0 = as the game.
    if (mode == 3) { s_mergedEnd = true; return; }
    uint32_t cmd = *(uint32_t*)0x033487DC;
    if (mode == 2) ((void (__cdecl*)(void))0x0041EB60)();
    if (mode == 1 && cmd) {
        *(uint32_t*)(cmd + 0x18) += 0x400;
        AllocRenderCmd(4, 0);
        *(uint32_t*)(cmd + 0x18) -= 0x400;
        // 0x10: run this submission's 2D stage without presenting (0x43CB60 checks flags & 0x12), so the
        // view's HUD is drawn and the compositor (compose.cpp) places the view
        if (Compose_Enabled()) flags |= 0x10;
        if (Compose_Enabled()) g_viewPendingFd = *(uint32_t*)0x033487D8;   // the data handed off below
    }
    ((void (__cdecl*)(uint32_t))0x0041C7E0)(flags);
    if (mode == 1 && cmd) {
        *(uint32_t*)(cmd + 4) = 0;
        *(uint32_t*)(cmd + 8) = 0;
        *(uint32_t*)(cmd + 0xC) = 0;
        // View index (R_GenerateSortedDrawSurfs: index = 0x3509DD0++). vp_keep_view_index=1 (default): as on the
        // console (PS3 SCR_UpdateFrame 0x124BC8 submits once per local client), the index keeps counting over a
        // frame's views; the frame start (0x41EB60) resets it. The renderer's per-frame work keyed to view 0 (the
        // model lighting cache rotation 0x457B60 in 0x41CB60) then runs once per real frame, not once per view.
        // 0: every view is view 0 of its own frame (the old behaviour). Each frame buffer holds 4 views.
        static int keep = -1;
        if (keep < 0) keep = Config_Int("vp_keep_view_index", 1);
        uint32_t fd = *(uint32_t*)0x033487D8;
        if (!keep || *(uint32_t*)0x03509DD0 >= 4) {
            *(uint32_t*)0x03509DD0 = 0;
            if (fd) *(uint32_t*)(fd + 0x47420C) = 0;
        }
        // the handoff also ends skinning for the frame (0x3942D50 = 0: the skinned-vertex cache is not
        // mapped), so the next views' skinned models (viewmodels, players, zombies) failed to allocate.
        // Map the new frame data's cache again, as the frame start does (0x41EB39 in 0x41EAC0).
        static int remap = -1;
        if (remap < 0) remap = Config_Int("vp_skin_remap", 1);
        if (fd && remap) {
            uint32_t cache = *(uint32_t*)(fd + 0x474198);
            if (cache) {
                *(uint8_t*)0x03942D80 = 1;
                *(uint32_t*)0x03942D50 = *(uint32_t*)(cache + 0xC);
            }
        }
    }
}

// The view setup's ClearRenderTargetView (patch viewport_clear_hook, a splice: stack = ctx, rtv, color;
// stdcall, the hook pops them). Split-screen: only the frame's first submission (flags bit 0, set by the
// SCR_UpdateFrame end call 0x41C7E0(1)) clears; later views draw over it.
extern "C" void __cdecl ClearBackingC(void** ctx, void* rtv, const float* color) {
    static int mode = -1;
    if (mode < 0) mode = Config_Int("vp_clear_mode", 1);
    uint32_t fd = *(uint32_t*)0x0350C884;
    uint32_t flags = fd ? *(uint32_t*)(fd + 0x4751BC) : 3;
    static int logged;
    if (logged < 6 && s_vpApplied[0] >= 2) { logged++; Log("clear backing: thread %lu flags %u", GetCurrentThreadId(), flags); }
    if (mode == 1 && !(flags & 1)) return;
    typedef void (__stdcall* ClearRtv_t)(void**, void*, const float*);
    ((ClearRtv_t)((void**)*ctx)[0xC8 / 4])(ctx, rtv, color);
}
extern "C" __attribute__((naked)) void Hook_ClearBacking(void) {
    __asm__ volatile("pushl 12(%esp)\n\tpushl 12(%esp)\n\tpushl 12(%esp)\n\t"
                     "call _ClearBackingC\n\taddl $12, %esp\n\tret $12");
}

// LUI error handler hooks (patches lui_error_msg_hook / lui_error_report_hook)
static volatile LONG s_luiErrors = 0;
extern "C" void __cdecl Hook_LuiErrorMsg(const char* msg) {
    LONG n = InterlockedIncrement(&s_luiErrors);
    if (n <= 100) Log("LUI error #%ld (ctx %d, thread %lu): %s", n, s_cur, GetCurrentThreadId(), msg ? msg : "(null)");
}
extern "C" unsigned char __cdecl Hook_LuiErrorReport(uint32_t dvar) {
    static int fatal = -1;
    if (fatal < 0) fatal = Config_Int("lui_errors_fatal", 0);
    if (!fatal) return 0;
    return ((unsigned char (__cdecl*)(uint32_t))0x00755D70)(dvar);
}

// ---- The game's own HUD for players 2-4 (lui_per_client=1), as on the console ----
// PS3's LUI init builds a root per active local client (UIRoot<k>, draw slot 7 - k) and T6.HUD on each; PC
// builds root 0 only (0x935510). The root array (0x3325800, 0xB0 per controller) is relocated per controller
// (Phase 4) and inside client k's context it is root 0, so the game's update (0x934A60), draw (0x931A70) and
// view resize (0x931E40 from CG_UpdateViewport) already use client k's root there. This builds it, in that
// context, once the client is in the game: name, rect (0x931540, root in esi), slot, then "addmenu" T6.HUD.
static int LuiPerClient() { static int v = -1; if (v < 0) v = Config_Int("lui_per_client", 1); return v; }
static uint8_t* LuiRootMem(int lc) {
    // inside client lc's context g_localClients[lc]'s controller reads 0: the real one is saved
    uint32_t c = !lc ? 0 : (lc == s_cur ? s_saved[1] : Controller(lc));
    if ((int)c <= 0 || c >= (uint32_t)Reloc_Slots()) return nullptr;
    return (uint8_t*)Reloc_Slot(0x03325800, (int)c);
}
static void LuiRootCreate(int lc) {   // inside client lc's context, main thread
    uint8_t* root = LuiRootMem(lc);
    uint32_t L = *(uint32_t*)0x031708A0;
    if (!root || !L) return;
    // the per-controller LUI variables after the root (font 0x33258B0, flags ...; this slot's own copy, see
    // Stride in reloc.cpp) as LUI init set them for controller 0
    memcpy(root + 0xB0, (const void*)(Reloc_Slot(0x03325800, 0) + 0xB0), 0x13C - 0xB0);
    memset(root, 0, 0xB0);
    _snprintf((char*)root + 0x8C, 0x20, "UIRoot%d", lc);
    static float a[4];
    float h = (float)*(uint32_t*)0x0350430C;
    a[0] = 0; a[1] = 0; a[2] = h * *(float*)0x03504328; a[3] = h;
    uint32_t f = 0x00931540, c = 0, d = 0;
    __asm__ volatile("movl %3, %%esi\n\tpushl 12(%4)\n\tpushl 8(%4)\n\tpushl 4(%4)\n\tpushl (%4)\n\t"
                     "call *%0\n\taddl $16, %%esp"
                     : "+a"(f), "+c"(c), "+d"(d) : "b"(root), "D"(a) : "esi", "memory", "cc");
    static int slotBase = -1; if (slotBase < 0) slotBase = Config_Int("lui_root_slot", 7);   // PS3: 7 - k
    *(int*)(root + 0x80) = slotBase == 99 ? 7 - lc : slotBase;
    ((void (__cdecl*)(uint8_t*, uint32_t, int, uint32_t))0x00931120)(root + 0x8C, 0x00BE2768, 0, L);
    // CL_CGameRendering sends "first_snapshot" once per client (0x55B478; the HUD closes its loading-screen
    // card on it). This client's went out before its root existed: send it again, as the game does.
    typedef unsigned char (__cdecl* Ev)(const char*, const char*, uint32_t);
    if (((Ev)0x00930820)((const char*)root + 0x8C, "first_snapshot", L)) {
        ((void (__cdecl*)(const char*, int, uint32_t))0x0092D300)("controller", 0, L);
        ((void (__cdecl*)(const char*, int, uint32_t))0x0092D2C0)("activateDemoStartScreen", 0, L);
        ((void (__cdecl*)(const char*, int, uint32_t))0x0092D2C0)("openHighlightStartScreen", 0, L);
        ((void (__cdecl*)(uint32_t))0x0092AAC0)(L);
    }
    // The HUD's state (weapon, ammo, visibility bits, ...) comes from snapshot updates (0x94E370): a full
    // refresh (0x94E260) only on the first snapshot, changes after that. Run the full refresh now, with this
    // client's cg (cgArray 0x105F75C in its context) and next snapshot, as 0x94E370 does.
    uint8_t* cg = *(uint8_t**)0x0105F75C;
    uint8_t* ns = cg ? *(uint8_t**)(cg + 0x28) : nullptr;
    if (ns) {
        uint32_t u3 = *(uint32_t*)(cg + 0x69A8C + *(int*)(ns + 0x1B0) * 0x808);
        ((void (__cdecl*)(int, uint8_t*, uint32_t, uint8_t*))0x0094E260)(0, ns + 0x10, u3, ns + 0x23B00);
    }
    // HUD visibility bits (0x28A5F28 [lc], 64 bits, rebuilt each frame by 0x55B780): 0x94BD30(lc, new, old)
    // sends hud_update_bit_N only for bits that changed, and this client's changed before its root existed
    // (they went to UIRootFull): the HUD's widgets stayed hidden. Send all 64 (old = complement).
    {
        uint32_t a = Reloc_Slot(0x028A5F28, lc);
        if (!a || a == 0x028A5F28) a = Reloc_Slot(0x028A5F28, 0);
        uint32_t lo = *(uint32_t*)a, hi = *(uint32_t*)(a + 4);
        ((void (__cdecl*)(int, uint32_t, uint32_t, uint32_t, uint32_t))0x0094BD30)(0, lo, hi, ~lo, ~hi);
        Log("lui: client %d visibility bits %08X %08X resent (at %08X)", lc, hi, lo, a);
    }
    // The mouse is player 1's. Every root got LUI's mouse events and hit-tested the pointer in its own view: in
    // the split pause player 1's mouse moved the other players' menu focus, so player 2 could not reach Options
    // (play test 2026-12-08). This root ignores mouse events (mousemove / mousedown / mouseup).
    static int mouseBlock = -1; if (mouseBlock < 0) mouseBlock = Config_Int("lui_mouse_p1_only", 1);
    if (mouseBlock) {
        bool Lua_Run(const char*, size_t, const char*);
        char code[512];
        int n = _snprintf(code, sizeof(code),
            "local r = LUI.roots and LUI.roots[\"%s\"] "
            "if r and not r.t6mod_mouseBlock then local f = r.processEvent "
            "r.processEvent = function(self, ev) "
            "if type(ev) == \"table\" and type(ev.name) == \"string\" and string.find(ev.name, \"^mouse\") then return end "
            "return f(self, ev) end r.t6mod_mouseBlock = true end", (char*)root + 0x8C);
        if (n > 0 && n < (int)sizeof(code)) Log("lui: client %d root ignores the mouse: %s", lc, Lua_Run(code, n, "@t6mod_mouse") ? "ok" : "failed");
    }
    s_luiRoot[lc] = true;
    s_luiVp[lc] = 0;
    Log("lui: client %d root %s at %p built (active %d, slot %d, %.0fx%.0f)", lc, (char*)root + 0x8C, root,
        root[0xAC], *(int*)(root + 0x80), a[2], a[3]);
}
static void LuiRootDrop(int lc) {
    if (!s_luiRoot[lc]) return;
    s_luiRoot[lc] = false;
    uint8_t* root = LuiRootMem(lc);
    // Clear the whole root (name, rect, slot), as if it was never built, not only its active flag: the next match
    // starts a new LUI state, and with 3+ players the game's root walk at the match start found the old named root
    // and looked up its (gone) Lua element: "attempt to index a nil value", fatal (int3 at 0x90F357) in the second
    // match. lui_root_drop_clear=0: old behaviour.
    static int clear = -1; if (clear < 0) clear = Config_Int("lui_root_drop_clear", 1);
    if (root) { if (clear) memset(root, 0, 0xB0); else root[0xAC] = 0; }
    Log("lui: client %d root dropped%s", lc, clear ? " (cleared)" : "");
}
// ---- Lua probe (diagnosis, lua_probe=1): runs t6mod_probe.lua (next to the exe) in the LUI VM whenever the
// file changes (main thread, context 0, LUI lock 0x28) and logs the string it returns. Stack values are
// {type, payload} pairs at L+0x24 (top); globals at L+0x38. 0x4F17A0 pushes a string, 0x8FCD70 indexes a
// table, 0x911EC0 is pcall(L, nargs, nresults, errfunc), 0x901A70 converts a value to a C string.
static void LuaProbe() {
    static int on = -1; if (on < 0) on = Config_Int("lua_probe", 0);
    if (!on || g_mainFrames % 600) return;
    static FILETIME last;
    static int runs;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA("t6mod_probe.lua", GetFileExInfoStandard, &fa)) return;
    if (CompareFileTime(&fa.ftLastWriteTime, &last)) { last = fa.ftLastWriteTime; runs = 0; }
    if (runs++ >= 4) return;   // every 10 s, 4 times per version of the file
    static char code[16384];
    FILE* f = fopen("t6mod_probe.lua", "rb");
    if (!f) return;
    size_t n = fread(code, 1, sizeof(code) - 1, f); fclose(f); code[n] = 0;
    uint32_t L = *(uint32_t*)0x031708A0;
    if (!L) return;
    ((void (__cdecl*)(int))0x00760E30)(0x28);
    uint32_t top0 = *(uint32_t*)(L + 0x24);
    typedef void (__cdecl* PushStr)(uint32_t, const char*, size_t);
    typedef uint64_t (__cdecl* GetT)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    ((PushStr)0x004F17A0)(L, "loadstring", 10);
    uint32_t* t = (uint32_t*)(*(uint32_t*)(L + 0x24) - 8);
    uint64_t v = ((GetT)0x008FCD70)(L, *(uint32_t*)(L + 0x38), *(uint32_t*)(L + 0x3C), t[0], t[1]);
    t[0] = (uint32_t)v; t[1] = (uint32_t)(v >> 32);
    ((PushStr)0x004F17A0)(L, code, n);
    int r1 = ((int (__cdecl*)(uint32_t, int, int, int))0x00911EC0)(L, 1, 1, 0);
    int r2 = r1 ? -1 : ((int (__cdecl*)(uint32_t, int, int, int))0x00911EC0)(L, 0, 1, 0);
    uint32_t top = *(uint32_t*)(L + 0x24);
    const char* out = top > top0 ? ((const char* (__cdecl*)(uint32_t, uint32_t, int))0x00901A70)(L, top - 8, 0) : nullptr;
    Log("lua probe: load %d, run %d, %u bytes of code", r1, r2, (unsigned)n);
    if (out) for (size_t o = 0, len = strlen(out); o < len; o += 900) Log("lua probe> %.900s", out + o);
    else Log("lua probe: no string result (top type %u)", top > top0 ? *(uint32_t*)(top - 8) : 0xFFFFFFFFu);
    *(uint32_t*)(L + 0x24) = top0;
    ((void (__cdecl*)(int))0x00760E70)(0x28);
}

// lui_event_log=1: every (context, root, event) pair, the first 3 times (patch lui_event_hook)
extern "C" void __cdecl LuiEventLog(const char* root, const char* ev) {
    static int on = -1; if (on < 0) on = Config_Int("lui_event_log", 0);
    if (!on) return;
    // lui_event_log=2: also every event whose name contains lui_event_match (no 3-per-pair limit)
    static char match[40]; static int matchLoaded;
    if (!matchLoaded) { matchLoaded = 1; char ini[MAX_PATH]; _snprintf(ini, sizeof(ini), "%st6mod.ini", g_cfg.dir); ini[MAX_PATH - 1] = 0;
                          GetPrivateProfileStringA("t6mod", "lui_event_match", "", match, sizeof(match), ini); }
    if (on == 2 && match[0] && ev && strstr(ev, match)) { Log("lui event*: ctx %d root %s: %s", s_cur, root ? root : "(null)", ev); return; }
    static struct { char r[16], e[40]; int c, n; } seen[600];
    static int nSeen;
    char r[16], e[40];
    _snprintf(r, sizeof(r), "%s", root ? root : "(null)"); r[15] = 0;
    _snprintf(e, sizeof(e), "%s", ev ? ev : "(null)"); e[39] = 0;
    for (int i = 0; i < nSeen; i++)
        if (seen[i].c == s_cur && !strcmp(seen[i].r, r) && !strcmp(seen[i].e, e)) {
            if (++seen[i].n <= 3) Log("lui event: ctx %d root %s: %s (#%d)", s_cur, r, e, seen[i].n);
            return;
        }
    if (nSeen < 600) { strcpy(seen[nSeen].r, r); strcpy(seen[nSeen].e, e); seen[nSeen].c = s_cur; seen[nSeen].n = 1; nSeen++; }
    Log("lui event: ctx %d root %s: %s (#1)", s_cur, r, e);
}
extern "C" __attribute__((naked)) void Hook_LuiEventEntry(void) {
    __asm__ volatile("pushal\n\tpushl 44(%esp)\n\tpushl 44(%esp)\n\tcall _LuiEventLog\n\taddl $8, %esp\n\tpopal\n\t"
                     "popl %eax\n\tpushl %esi\n\tmovl 0x10(%esp), %esi\n\tjmp *%eax");
}
// SV_DropClient entry (patch sv_drop_client_log): who is dropped, why, and from where.
extern "C" void __cdecl SvDropLog(uint32_t cl, const char* reason, uint32_t caller) {
    char r[96] = "?";
    if (reason && !IsBadReadPtr(reason, 1)) { strncpy(r, reason, sizeof(r) - 1); r[sizeof(r) - 1] = 0; }
    Log("sv_drop: client %08X (state %d) reason \"%s\" from %08X, ctx %d, client states %d %d %d %d", cl,
        cl && !IsBadReadPtr((void*)cl, 4) ? *(int*)cl : -1, r, caller - 5, s_cur,
        s_max > 0 ? State(0) : -1, s_max > 1 ? State(1) : -1, s_max > 2 ? State(2) : -1, s_max > 3 ? State(3) : -1);
}
extern "C" __attribute__((naked)) void Hook_SvDropEntry(void) {
    __asm__ volatile("pushal\n\tpushl 36(%esp)\n\tpushl 48(%esp)\n\tpushl 48(%esp)\n\tcall _SvDropLog\n\taddl $12, %esp\n\tpopal\n\t"
                     "addl $4, %esp\n\tsubl $0x24, %esp\n\tpushl %ebx\n\tpushl %ebp\n\tpushl $0x006E3D35\n\tret");
}
// CL_CGameRendering's LUI draw (patch lui_draw2_hook): as Hook_LuiDraw, the full-screen root stays client 0's
extern "C" void __cdecl Hook_LuiDraw2(int lc) {
    if (s_cur != 0) {
        if (!s_luiRoot[s_cur]) return;
        int own = *(int*)0x033256E4;
        *(int*)0x033256E4 = -1;
        ((void (__cdecl*)(int))0x00931A70)(lc);
        *(int*)0x033256E4 = own;
        return;
    }
    ((void (__cdecl*)(int))0x00931A70)(lc);
}

// CL_CGameRendering's LUI HUD draw (patch lui_draw_hook). Client lc >= 1 has no LUI root of its own yet
// (drawing it as client 0 indexes a nil value and the error path traps), so inside a context it is skipped.
static int s_luiSkips;
static int s_luiSplitSkip = -1;   // debug: also skip client 0's LUI draw while split (lui_split_skip=1)
static bool SplitActive(void);
extern "C" void __cdecl Hook_LuiDraw(int lc) {
    if (s_cur != 0) {
        if (!s_luiRoot[s_cur]) { s_luiSkips++; return; }
        // client k's own root (inside its context it is root 0); controller 0 there is also the full-screen
        // owner (0x33256E4, not per controller), which would update UIRootFull once more per client
        int own = *(int*)0x033256E4;
        *(int*)0x033256E4 = -1;
        ((void (__cdecl*)(int))0x00934A60)(lc);
        *(int*)0x033256E4 = own;
        return;
    }
    if (s_luiSplitSkip < 0) s_luiSplitSkip = Config_Int("lui_split_skip", 0);
    if (s_luiSplitSkip && SplitActive()) return;
    ((void (__cdecl*)(int))0x00934A60)(lc);
}

// console command t6mod_connect: connect the next local client that isn't connecting yet
// console command t6mod_menu (test): UI_SetActiveMenu(0, menu_test) (ini, re-read each time; 0xB = split-screen lobby)
void __cdecl Cmd_T6modMenu(void) {
    int m = Config_Int("menu_test", 11);
    int r = ((int (__cdecl*)(int, int))0x0070D390)(0, m);
    char line[96]; _snprintf(line, sizeof(line), "t6mod_menu: UI_SetActiveMenu(0, %d) -> %d", m, r); line[95] = 0; Say(line);
}
// Run our own Lua in the UI's Lua state (HavokScript): hksL_loadbuffer 0x926FE0 compiles the text, the
// protected call 0x912010 runs it (as the LUI event dispatch 0x92AAC0 does). Main thread only, outside Lua.
bool Lua_Run(const char* code, size_t len, const char* chunk) {
    uint32_t L = *(uint32_t*)0x031708A0;
    if (!L || !code) return false;
    typedef int (__cdecl* Load_t)(uint32_t, uint32_t, const char*, size_t, const char*);
    typedef int (__cdecl* PCall_t)(uint32_t, int, int, int);
    uint32_t top = *(uint32_t*)(L + 0x24);
    int r = ((Load_t)0x00926FE0)(L, *(uint32_t*)(L + 0x8) + 0x2D8, code, len, chunk);
    if (r == 0) r = ((PCall_t)0x00912010)(L, 0, 0, 0);
    if (r != 0) {
        ((void (__cdecl*)(const char*, uint32_t))0x00929660)((const char*)0x00BE1DBC, L);   // the LUI error print
        Log("lua: %s failed (%d)", chunk, r);
    }
    *(uint32_t*)(L + 0x24) = top;
    return r == 0;
}
static bool Lua_RunFile(const char* name) {
    char path[MAX_PATH]; _snprintf(path, sizeof(path), "%s%s", g_cfg.dir, name); path[MAX_PATH - 1] = 0;
    FILE* f = fopen(path, "rb");
    if (!f) { Log("lua: %s not found", path); return false; }
    static char buf[256 * 1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f); buf[n] = 0;
    char chunk[80]; _snprintf(chunk, sizeof(chunk), "@%s", name); chunk[79] = 0;
    bool ok = Lua_Run(buf, n, chunk);
    Log("lua: ran %s (%u bytes): %s", name, (unsigned)n, ok ? "ok" : "error");
    return ok;
}
// console command t6mod_lua (test): runs the file named by lua_test_file (default t6mod_test.lua) next to the exe
void __cdecl Cmd_T6modLua(void) {
    char ini[MAX_PATH], name[128]; _snprintf(ini, sizeof(ini), "%st6mod.ini", g_cfg.dir); ini[MAX_PATH - 1] = 0;
    GetPrivateProfileStringA("t6mod", "lua_test_file", "t6mod_test.lua", name, sizeof(name), ini);
    Lua_RunFile(name);
}
// Split-screen menu flow (ui_split=1, our own Lua). At the menu the mod runs kUiLua about once a second and
// whenever the lobby joins change (console command t6mod_ui, queued by UiPoll). It
//  - adds SPLIT-SCREEN to the main menu (under ONLINE). It opens the game's own local-play flow
//    (CoD.MainMenu.OpenLocalMatchLobby): map and mode on the globe, then the LOCAL lobby with Start Match,
//    Map and Difficulty, as on the console. Start Match runs the game's own launch (map <name>).
//  - shows the players who joined in the lobby (pads 1-3, A to join, B to leave) in the lobby's player list:
//    Engine.GetPlayersInLobby and Engine.PartyGetPlayerCount are wrapped to add them as local players.
// A t6mod_ui.lua next to the exe replaces the built-in script (for testing changes without a rebuild).
static const char kUiLua[] = R"LUA(
-- t6mod split-screen menu flow (our own Lua). The mod prepends CoD.t6mod = {joined, count, changed, button, log}.
local function find(e, id, depth)
	if depth > 10 or not e then return nil end
	if e.id == id then return e end
	local c = e:getFirstChild()
	while c do
		local r = find(c, id, depth + 1)
		if r then return r end
		c = c:getNextSibling()
	end
end
local function S() return CoD.t6mod or {count = 0, joined = {}} end   -- read at call time: CoD may be rebuilt
local function log(s) if S().log then Engine.Exec(0, "t6lua " .. string.gsub(tostring(s), "[%c;\"]", " ")) end end
local function joined(c) local s = S() return type(c) == "number" and c >= 1 and c <= 3 and s.joined[c] and not Engine.IsInGame() end
local function extra() return S().count or 0 end
-- wrap tbl[name] once; again when the game registers its functions anew (the wrapper is kept on the table)
local installed = false
local function wrap(tbl, name, make)
	if not tbl or type(tbl[name]) ~= "function" or tbl[name] == tbl["t6mod_" .. name] then return end
	local w = make(tbl[name])
	tbl["t6mod_" .. name] = w
	tbl[name] = w
	installed = true
end
-- The local lobby (CoD.SplitscreenGameLobby) lists the players from Engine.GetPlayersInLobby and the controllers
-- in use. At the menus the players who joined (pads 1-3, A) are local players named "Player N".
-- add the players who joined (pads 1-3) to a player list as copies of the host row, if they are missing
local function addLocal(t)
	if type(t) ~= "table" or not t[1] or extra() == 0 or Engine.IsInGame() then return t end
	local have = {}
	for _, p in ipairs(t) do if type(p) == "table" and p.controller then have[p.controller] = true end end
	local host = t[1]
	for c = 1, 3 do
		if S().joined[c] and not have[c] then
			local p = {}
			for k, v in pairs(host) do p[k] = v end
			p.isHost, p.controller, p.clientNum = 0, c, c
			p.gamertag = "Player " .. (c + 1)
			p.clean_gamertag = p.gamertag
			p.xuid = string.sub(tostring(host.xuid), 1, -2) .. c
			table.insert(t, p)
		end
	end
	return t
end
wrap(Engine, "GetPlayersInLobby", function(f) return function(...) return addLocal(f(...)) end end)
-- The lobby also redraws the list from a second source that has the host only (at least when the "Game
-- starting" countdown begins): add the joined players there too.
if CoD.LobbyPlayerLists then
	wrap(CoD.LobbyPlayerLists, "Update", function(f) return function(lists, players, ...)
		if S().log then log("ui: list update " .. tostring(lists and lists.id) .. " " .. (type(players) == "table" and #players or -1)) end
		return f(lists, addLocal(players), ...)
	end end)
end
wrap(Engine, "PartyGetPlayerCount", function(f) return function(...)
	local n = f(...)
	if type(n) == "number" and n > 0 then n = n + extra() end
	return n
end end)
wrap(Engine, "IsControllerUsed", function(f) return function(c, ...) if joined(c) then return true end return f(c, ...) end end)
wrap(Engine, "GetGamertagForController", function(f) return function(c, ...) if joined(c) then return "Player " .. (c + 1) end return f(c, ...) end end)
wrap(Engine, "GetXUIDStringForController", function(f) return function(c, ...)
	if joined(c) then return string.sub(tostring(f(0)), 1, -2) .. c end
	return f(c, ...)
end end)
wrap(Engine, "GetLocalClientNum", function(f) return function(c, ...) if joined(c) then return c end return f(c, ...) end end)
wrap(Engine, "GetCountUsedAndSignedInLocalClients", function(f) return function(...)
	local n = f(...)
	if type(n) == "number" and not Engine.IsInGame() then n = n + extra() end
	return n
end end)
-- UIExpression: the lobby's controller loop (GetMaxControllerCount is 1 on PC) and its "Press A To Play" row
wrap(UIExpression, "GetMaxControllerCount", function(f) return function(...)
	local n = f(...)
	if type(n) == "number" and n < 4 and S().count and not Engine.IsInGame() then n = 4 end
	return n
end end)
wrap(UIExpression, "IsControllerBeingUsed", function(f) return function(c, ...)
	if joined(c) and select("#", ...) == 0 then return 1 end
	return f(c, ...)
end end)
wrap(UIExpression, "GetUsedControllerCount", function(f) return function(...)
	local n = f(...)
	if type(n) == "number" and not Engine.IsInGame() then n = n + extra() end
	return n
end end)
wrap(UIExpression, "GetNonUsedControllerCount", function(f) return function(...)
	local n = f(...)
	if type(n) == "number" and not Engine.IsInGame() then n = math.max(0, 3 - extra()) end
	return n
end end)
local T = S()
if installed then T.changed = true log("ui: installed wrappers") end
local root = LUI.roots and LUI.roots.UIRootFull
if not root then return end
-- main menu: SPLIT-SCREEN under the first button (ONLINE)
local main = find(root, "Menu.MainMenu", 0)
local list = main and find(main, "ButtonList", 0)
if list and not list.t6modSplit and T.button then
	local first = list:getFirstChild()
	while first and not string.find(tostring(first.id), "^CoD9Button") do first = first:getNextSibling() end
	local b = CoD.ButtonList.AddButton(list, "SPLIT-SCREEN", "Play Zombies with up to 4 players on one screen: pick a map and mode, then other controllers press A to join.")
	if b then
		list.t6modSplit = b
		b:registerEventHandler("button_action", function(self, event)
			log("ui: SPLIT-SCREEN")
			Engine.Exec(0, "t6mod_lobbyui_flow")
			CoD.MainMenu.OpenLocalMatchLobby(main, event)
		end)
		if first and b.addElementAfter then
			b:close()
			if not pcall(b.addElementAfter, b, first) then list:addElement(b) end
			pcall(LUI.UIVerticalList.UpdateNavigation, list)
		end
		log("ui: added SPLIT-SCREEN")
	end
end
-- lobby: refresh the player list when it opens, when someone joins or leaves, and after a reinstall
local lists = find(root, "PanelManager.lobbyPane.PlayerLists", 0)
if lists and (lists ~= T.lists or T.changed or T.shown ~= T.count) then
	T.lists, T.shown = lists, T.count
	-- Update(lists, players) rebuilds the rows from the given list (Refresh only redraws the rows it has)
	local ok, err = pcall(CoD.LobbyPlayerLists.Update, lists, Engine.GetPlayersInLobby())
	log("ui: lobby refresh (" .. tostring(T.count) .. " joined) " .. tostring(ok) .. " " .. tostring(err))
end
-- tell the mod whether the lobby list is on screen (its own join overlay is hidden there)
-- tell the mod when the main menu is up (backing out of the lobby drops the joined players)
local onMain = (main and not lists) and 1 or 0
if T.mainui ~= onMain then T.mainui = onMain if onMain == 1 then Engine.Exec(0, "t6mod_mainmenu_on") log("ui: main menu") end end
local onScreen = lists and 1 or 0
if T.lobbyui ~= onScreen then T.lobbyui = onScreen Engine.Exec(0, onScreen == 1 and "t6mod_lobbyui_on" or "t6mod_lobbyui_off") end
)LUA";
static unsigned s_uiMask = 0xFFFFFFFF;

void __cdecl Cmd_T6modLobbyUiOn(void) { s_lobbyUi = true; s_lobbySeen = true; }
// kUiLua: the main menu is on screen. Backing out of the lobby to it forgets the players who joined (pads 1-3):
// they press A again in the next lobby. Player 1 stays. (MAP in the lobby opens the globe, not the main menu.)
void __cdecl Cmd_T6modMainMenuOn(void) {
    if (!s_lobbySeen) return;
    s_lobbySeen = false;
    s_menuFlow = false;
    int n = 0;
    for (int lc = 1; lc < 8; lc++) if (s_want[lc]) { s_want[lc] = false; n++; }
    Log("lobby: back at the main menu: %d joined player(s) dropped", n);
}
void __cdecl Cmd_T6modLobbyUiOff(void) { s_lobbyUi = false; }
void __cdecl Cmd_T6modLobbyUiFlow(void) { s_menuFlow = true; }
void __cdecl Cmd_T6modUi(void) {
    unsigned mask = 0; int n = 0;
    for (int lc = 1; lc < 4 && lc < s_max; lc++) if (s_want[lc] && Pads_Connected(lc)) { mask |= 1u << lc; n++; }
    bool changed = mask != s_uiMask;
    s_uiMask = mask;
    static int button = -1, logOn;
    if (button < 0) { button = Config_Int("ui_split_button", 1); logOn = Config_Int("ui_log", 0); }
    static char buf[64 * 1024];
    int len = _snprintf(buf, sizeof(buf),
        "CoD.t6mod = CoD.t6mod or {}\nlocal T = CoD.t6mod\nT.joined = {%s, %s, %s}\nT.count = %d\nT.changed = %s\n"
        "T.button = %s\nT.log = %s\n",
        mask & 2 ? "true" : "false", mask & 4 ? "true" : "false", mask & 8 ? "true" : "false", n,
        changed ? "true" : "false", button ? "true" : "false", logOn ? "true" : "false");
    char path[MAX_PATH]; _snprintf(path, sizeof(path), "%st6mod_ui.lua", g_cfg.dir); path[MAX_PATH - 1] = 0;
    FILE* f = fopen(path, "rb");
    if (f) { len += (int)fread(buf + len, 1, sizeof(buf) - 1 - len, f); fclose(f); }
    else { size_t k = sizeof(kUiLua) - 1; if (k > sizeof(buf) - 1 - len) k = sizeof(buf) - 1 - len; memcpy(buf + len, kUiLua, k); len += (int)k; }
    buf[len] = 0;
    static int fails = 0;
    if (!Lua_Run(buf, len, "@t6mod_ui") && ++fails >= 5) { Log("ui: the script failed 5 times: off until restart"); s_uiMask = 0xFFFFFFFE; }
}
// End-of-game scoreboard in split-screen (our own Lua): the game's PC layout puts a 32-px Ping column after the
// frame (the row border stops 33 px short of it, "Headshots" runs into "Ping"). Local split-screen has no
// meaningful ping (the console's local game shows none), so hide that column: the last text of the header and
// of every row, in the open Scoreboard menu every 0.5 s of a split-screen match (scoreboard_ping=1 keeps it). The
// text is detached (close), not only made transparent: about 8 s into the end screen the rows animate and set it
// back to visible. The board is then made 32 units narrower so the frame ends at the Headshots column, and the
// game's split-screen enlargement (1.35x) is undone: the end screen is one full-screen view. The players' HUDs
// get the same split-screen scales in every view (see the end of the script).
static const char kSbLua[] = R"LUA(
local function find(e, id, depth)
	if not e or depth > 6 then return nil end
	if e.id == id then return e end
	local c = e:getFirstChild()
	while c do local r = find(c, id, depth + 1) if r then return r end c = c:getNextSibling() end
end
-- a header (only texts, 6 or more) or a row (7 or more texts: name, 5 stats, ping): hide the last text
local function hide(e, depth)
	if not e or depth > 8 then return end
	local n, other, last, c = 0, false, nil, e:getFirstChild()
	while c do
		if c.id == "LUIText" then n = n + 1 last = c else other = true end
		c = c:getNextSibling()
	end
	if n >= 5 then LUI.t6mod_sb = LUI.t6mod_sb .. string.format(" %d%s%s", n, other and "o" or "", (last and ((not other and n >= 6) or n >= 7)) and "h" or "") end
	if last and ((not other and n >= 6) or n >= 7) then last:setAlpha(0) last:close() end
	c = e:getFirstChild()
	while c do hide(c, depth + 1) c = c:getNextSibling() end
end
-- rows (they hold a Border): frame and stripe end at the Headshots column, where the Ping column was
local function rows(e, depth)
	if not e or depth > 8 then return end
	local c, border = e:getFirstChild(), nil
	while c do if c.id == "Border" then border = c end c = c:getNextSibling() end
	if border then
		border:setLeftRight(true, true, 25, -1)
		c = e:getFirstChild()
		while c do
			local ok, a, b, r, d = pcall(function() return c:getLocalRect() end)
			if ok and c.id == "LUIImage" and a == 27 and b == 0 and d == 7 then c:setLeftRight(true, true, 27, -3) end
			c = c:getNextSibling()
		end
		return
	end
	c = e:getFirstChild()
	while c do rows(c, depth + 1) c = c:getNextSibling() end
end
LUI.t6mod_sb = ""
for k, r in pairs(LUI.roots or {}) do
	local m = find(r, "Menu.Scoreboard", 0)
	LUI.t6mod_sb = LUI.t6mod_sb .. " [" .. tostring(k) .. (m and " sb" or "") .. "]"
	if m then
		hide(m, 0)
		-- the game draws the scoreboard 1.35x larger (a scale on its container) when 2+ local players are in the
		-- game, for the console's small split views; the mod shows it in one full-screen view: normal size
		local box = m:getFirstChild()
		if box then box:setScale(1) box.scale = 1 end
		-- 32 units narrower (no Ping column), still centred
		m:setLeftRight(false, false, -416, 416)
		rows(m, 0)
	end
end
-- Player HUDs: in split-screen the game enlarges parts of each player's HUD (a scale on a container: 1.2 for the
-- points list, round number, perks, power-ups, buildables and d-pad areas, 1.5 for the spectating panel and a
-- safe-area text), but a HUD built under other conditions (seen: player 4's, every one of them) kept 1: smaller
-- and placed differently from the other views. Elements at the same place in the four HUD trees get the
-- largest scale any of them has; only unscaled ones (1) are raised, animations to other values are left alone.
local by = {}
local function collect(e, depth, path)
	if not e or depth > 9 then return end
	local c, i = e:getFirstChild(), 0
	while c do
		i = i + 1
		local p = path .. "/" .. tostring(c.id) .. "#" .. i
		local s = tonumber(c.scale)
		if s then
			local t = by[p]
			if not t then t = {top = 1, list = {}} by[p] = t end
			if s > t.top then t.top = s end
			table.insert(t.list, c)
		end
		collect(c, depth + 1, p)
		c = c:getNextSibling()
	end
end
for k, r in pairs(LUI.roots or {}) do
	if string.find(tostring(k), "^UIRoot%d$") then collect(r, 0, "") end
end
for p, t in pairs(by) do
	if t.top > 1 and not string.find(p, "Menu.Scoreboard", 1, true) then   -- the end board is set to 1 above
		for _, e in ipairs(t.list) do
			if tonumber(e.scale) == 1 then
				LUI.t6mod_sb = LUI.t6mod_sb .. string.format(" %s %.2f", string.match(p, "([^/]*/[^/]*)$") or p, t.top)
				e:setScale(t.top)
				e.scale = t.top   -- setScale does not store it; the game's own code keeps it in this field
			end
		end
	end
end
)LUA";
static const char kSbLogLua[] = "error(\"scoreboard:\" .. tostring(LUI.t6mod_sb))";
// test aid (cs_rumble_log=1): log the rumble names in the shared configstring table (index 0x3F3.., offsets at
// 0x1131B0C, strings at 0x11372BC) whenever the list changes. CG_PlayRumble looks names up here.
static void RumbleCsLog() {
    static int on = -1; if (on < 0) on = Config_Int("cs_rumble_log", 0);
    if (!on) return;
    static DWORD last = 0; DWORD now = GetTickCount();
    if (now - last < 1000) return;
    last = now;
    char buf[1024]; int n = 0; uint32_t h = 2166136261u;
    for (int i = 0x3F3; i < 0x3F3 + 0x2F && n < 960; i++) {
        const char* s = (const char*)(0x011372BC + ((const int*)0x01131B0C)[i]);
        if (!*s) break;
        n += _snprintf(buf + n, sizeof(buf) - n, "%s ", s);
    }
    buf[n] = 0;
    for (int i = 0; i < n; i++) h = (h ^ (unsigned char)buf[i]) * 16777619u;
    static uint32_t prev = 0;
    if (h != prev) { prev = h; Log("cs_rumble: [%s]", buf); }
}
static void ScoreboardPoll() {
    RumbleCsLog();
    static int keep = -1; if (keep < 0) keep = Config_Int("scoreboard_ping", 0);
    static DWORD last = 0; static int fails = 0;
    DWORD now = GetTickCount();
    if (keep || fails >= 5 || !s_inGameSince || now - last < 500) return;
    bool split = false;
    for (int k = 1; k < s_max && k < 4; k++) if (s_conn[k]) split = true;
    if (!split) return;
    last = now;
    if (!Lua_Run(kSbLua, sizeof(kSbLua) - 1, "@t6mod_scoreboard") && ++fails >= 5) Log("scoreboard: the script failed 5 times: off");
    static int dbg = -1; if (dbg < 0) dbg = Config_Int("scoreboard_log", 0);   // debug: what the hider saw, every 3 s
    static DWORD lastLog = 0;
    if (dbg && now - lastLog >= 3000) { lastLog = now; Lua_Run(kSbLogLua, sizeof(kSbLogLua) - 1, "@t6mod_sblog"); }
}
// LobbyPoll (main thread, at the menu, outside any Lua call): run the script once a second and as soon as the
// joins change. Called directly: a queued command would wait behind any "wait" in the command buffer.
static void UiPoll() {
    static int on = -1; if (on < 0) on = Config_Int("ui_split", 1);
    if (!on || s_uiMask == 0xFFFFFFFE || !*(uint32_t*)0x031708A0) return;
    unsigned mask = 0;
    for (int lc = 1; lc < 4 && lc < s_max; lc++) if (s_want[lc] && Pads_Connected(lc)) mask |= 1u << lc;
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (mask == s_uiMask && now - last < 1000) return;
    last = now;
    Cmd_T6modUi();
}
void __cdecl Cmd_T6modConnect(void) {
    for (int lc = 1; lc < s_max; lc++)
        if (!s_conn[lc]) { Lc_Connect(lc); Cmd_T6modLc(); return; }
    Say(s_max < 2 ? "t6mod_connect: feature lc is off" : "t6mod_connect: every local client is connecting already");
}

// console command t6mod_lc: print every local client
void __cdecl Cmd_T6modLc(void) {
    char line[200];
    for (int lc = 0; lc < (s_max > 1 ? s_max : 1); lc++) { Lc_Format(lc, line, sizeof(line)); Say(line); }
    _snprintf(line, sizeof(line), "lc: input frames %u, in client contexts %u, extra client frames %u, renders %u, lui skips %d",
              s_inFrames, s_ctxFrames, s_clFrames, s_renders, s_luiSkips);
    line[sizeof(line) - 1] = 0;
    Say(line);
}

// ---- debug (feature physdbg): client physics character bodies ----
extern "C" void __cdecl PhysBodyResetLog(uint32_t world, uint32_t key) {
    static int n;
    if (n++ < 40) Log("physdbg: body reset world %08X key %08X (ctx %d, thread %lu)", world, key, s_cur, GetCurrentThreadId());
}
extern "C" __attribute__((naked)) void Hook_PhysBodyReset(void) {
    __asm__ volatile("pushl %ecx\n\tpushl 8(%esp)\n\tpushl %ecx\n\tcall _PhysBodyResetLog\n\taddl $8, %esp\n\t"
                     "popl %ecx\n\tmovl $0x008CCA80, %eax\n\tjmp *%eax");
}
extern "C" void __cdecl Hook_PhysPmoveBody(uint32_t* q, void* origin) {
    static uint32_t last[2][8];
    int sv = ((unsigned char*)q)[4] != 0;
    int c = s_cur & 7;
    if (last[sv][c] != q[0]) {
        last[sv][c] = q[0];
        uint32_t o2 = q[2], o3 = q[3];
        Log("physdbg: pmove body key %08X %s (ctx %d) q2 %08X [vt %08X] q3 %08X [vt %08X]", q[0], sv ? "server" : "client", s_cur,
            o2, (o2 && Mem_Readable((void*)o2, 4)) ? *(uint32_t*)o2 : 0xFFFFFFFF, o3, (o3 && Mem_Readable((void*)o3, 4)) ? *(uint32_t*)o3 : 0xFFFFFFFF);
    }
    ((void (__cdecl*)(uint32_t*, void*))0x008CCB60)(q, origin);
}

// Client prediction for clients 1-3. The client pmove block (relocated array at 0x010639E0, 0xC70 per client)
// holds C++ members that only a static initializer (0xAFA1D0, CRT startup) builds, for element 0: at +0x270 the
// physics query callback (vtable 0xB1AFFC) that Pmove's character body hands to the client physics world
// (0x8CCB60 -> 0x7B71F0). In elements 1+ it stayed zero, so the first predicting client k crashed in the query
// (0x7B7045, call through a null vtable). Same initialization for element k, once.
static void PredictInit(int lc) {
    static bool done[8];
    if (lc <= 0 || lc >= 8 || done[lc]) return;
    uint8_t* e = (uint8_t*)Reloc_Slot(0x010639E0, lc);
    if (!e) return;
    done[lc] = true;
    if (*(uint32_t*)(e + 0x270)) return;   // already built
    float a = *(float*)0x00B19A8C, b = *(float*)0x00B19A88;
    memset(e + 0x280, 0, 0x60);
    memset(e + 0x08, 0, 8);
    memset(e + 0x44, 0, 8);
    for (int i = 0; i < 3; i++) { ((float*)(e + 0x280))[i] = a; ((float*)(e + 0x290))[i] = b; }
    *(uint32_t*)(e + 0x270) = 0x00B1AFFC;
    *(uint32_t*)(e + 0x2F0) = 0;
    e[0x2F4] = 0;
    Log("lc%d: client pmove block %08X initialized for prediction", lc, (uint32_t)e);
}

// patch predict_sync_hook: CG_PredictPlayerState's Dvar_GetBool(g_synchronousClients)
extern "C" unsigned char __cdecl Hook_PredictSync(uint32_t dvar) {
    static int predict = -1;
    if (predict < 0) predict = Config_Int("lc_predict", 1);
    if (s_cur != 0 && !predict) return 1;
    if (s_cur != 0) PredictInit(s_cur);
    return ((unsigned char (__cdecl*)(uint32_t))0x00755D70)(dvar);
}

