// Phase 4: move the per-player .data arrays (tools/gen_reloc.py -> reloc_gen.h) to new memory with room for
// reloc_slots elements each, then optionally let the client code allocate reloc_clients local clients.
//
// At takeover (game code unpacked, CRT not yet initialised, no game code has run):
//   1. verify that every listed .text field still holds its expected value (all or nothing);
//   2. allocate slots*S per array, keeping the address modulo 4 KB (SSE alignment), copy element 0;
//   3. rewrite every field to newBase + (old - base); loop ends (base+S+off) keep one element;
//   4. fill the old element 0 with a canary byte so the guard thread can report missed references;
//   5. only then patch CL_InitClientHunks' count (lea esi,[edi-7] -> [edi-7+extra]).
// The game still runs one player: Phase 4 only proves the move is complete.
#include "common.h"
#include "reloc_gen.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define T6_TEXT_VA   0x00401000u   // xlat:keep
#define T6_TEXT_SIZE 0x006FE845u   // xlat:keep  the size of .text, not an address: take it from patches_gen.h after a port

static const int kNumArrays = sizeof(kRelocArrays) / sizeof(kRelocArrays[0]);
static const int kNumFields = sizeof(kRelocFields) / sizeof(kRelocFields[0]);
static const int kNumEnds = sizeof(kRelocEnds) / sizeof(kRelocEnds[0]);
static const unsigned char kCanary = 0xCD;

static uint32_t s_new[kNumArrays];
static int s_slots = 0, s_canary = 0, s_endSlots = 1;
static bool s_on = false;
static bool s_canaryReported[kNumArrays];

// CL_InitClientHunks: n = edi - 7 with edi = 8 (lea esi, [edi-7])
static const uint32_t kClientCountSite = 0x00556E5D;
static const unsigned char kClientCountOld[3] = {0x8D, 0x77, 0xF9};

static uint32_t PadBytes(const RelocArray& a) { return (a.size + 0xFFF) & ~0xFFFu; }
// Slot stride: S, or the span if that is larger (array 0x3325800, the LUI roots: per-controller neighbours sit
// where element 1 would be). The game only indexes these with controller 0 (one controller on PC; inside a
// client context the context's controller is 0), so each slot can hold element + neighbours: a slot's root
// then doesn't overlap the next slot's neighbours (root 1 overwrote client 0's LUI font pointer).
static uint32_t Stride(const RelocArray& a) { return a.span > a.size ? (a.span + 15) & ~15u : a.size; }
static uint32_t BodyBytes(const RelocArray& a) { return Stride(a) * (uint32_t)s_slots; }
static uint32_t RegionStart(int k) { return (s_new[k] & ~0xFFFu) - PadBytes(kRelocArrays[k]); }

static int FindArray(uint32_t a) {
    for (int k = 0; k < kNumArrays; k++)
        if (a - kRelocArrays[k].base < kRelocArrays[k].span) return k;
    return -1;
}

bool Reloc_Active() { return s_on; }
int Reloc_Slots() { return s_on ? s_slots : 1; }
int Reloc_EndSlots() { return s_endSlots; }
int Reloc_ArrayCount() { return kNumArrays; }
// for the Phase 6 context switch: array k's base, element size, span, kind and new location
bool Reloc_ArrayInfo(int k, uint32_t* oldBase, uint32_t* size, uint32_t* span, const char** kind, const char** name, uint32_t* newBase) {
    if (k < 0 || k >= kNumArrays) return false;
    const RelocArray& a = kRelocArrays[k];
    *oldBase = a.base; *size = a.size; *span = a.span; *kind = a.kind; *name = a.name;
    *newBase = s_on ? s_new[k] : 0;
    return true;
}

uint32_t Reloc_Slot(uint32_t a, int slot) {
    int k = s_on ? FindArray(a) : -1;
    if (k < 0) return slot == 0 ? a : 0;   // not moved: only element 0 exists
    if (slot >= s_slots) return 0;
    return s_new[k] + (a - kRelocArrays[k].base) + (uint32_t)slot * Stride(kRelocArrays[k]);
}

uint32_t Reloc_Addr(uint32_t a) { return Reloc_Slot(a, 0); }

static bool CheckAll() {
    int bad = 0;
    const RelocField* lists[2] = {kRelocFields, kRelocEnds};
    int counts[2] = {kNumFields, kNumEnds};
    for (int l = 0; l < 2; l++)
        for (int i = 0; i < counts[l]; i++) {
            const RelocField& f = lists[l][i];
            uint32_t v = *(const uint32_t*)f.addr;
            if (v != f.old) {
                if (bad < 10) Log("reloc: VERIFY FAILED at %08X: %08X, expected %08X", f.addr, v, f.old);
                bad++;
            }
        }
    if (bad) Log("reloc: %d of %d fields differ: relocating NOTHING", bad, kNumFields + kNumEnds);
    return bad == 0;
}

// ---- access tracer (reloc_trace=<hex base>[,<hex base>...]) ----
// PAGE_GUARD on the pages of the old element 0 of the listed arrays; a vectored handler logs every distinct
// EIP that touches the old span (a missed reference), single-steps the instruction and re-arms the page.
// Slow on pages shared with hot variables: a diagnostic, not for play.
struct TracePage { uint32_t page; };
static TracePage s_tracePages[256];
static int s_nTracePages = 0;
static DWORD s_tlsRearm = TLS_OUT_OF_INDEXES;
static uint32_t s_traceEip[128];
static volatile LONG s_nTraceEip = 0;
static bool s_traced[kNumArrays];

static bool IsTracePage(uint32_t page) {
    for (int i = 0; i < s_nTracePages; i++) if (s_tracePages[i].page == page) return true;
    return false;
}

static LONG CALLBACK TraceVeh(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == STATUS_GUARD_PAGE_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        uint32_t addr = (uint32_t)ep->ExceptionRecord->ExceptionInformation[1];
        if (!IsTracePage(addr & ~0xFFFu)) return EXCEPTION_CONTINUE_SEARCH;
        for (int k = 0; k < kNumArrays; k++) {
            if (!s_traced[k] || addr - kRelocArrays[k].base >= kRelocArrays[k].span) continue;
            uint32_t eip = ep->ContextRecord->Eip;
            bool seen = false;
            LONG n = s_nTraceEip;
            for (LONG i = 0; i < n && i < 128; i++) if (s_traceEip[i] == eip) { seen = true; break; }
            if (!seen && n < 128) {
                LONG idx = InterlockedIncrement(&s_nTraceEip) - 1;
                if (idx < 128) s_traceEip[idx] = eip;
                Log("reloc: TRACE %s of old %08X+%X (%s) by EIP %08X (thread %lu)",
                    ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", kRelocArrays[k].base,
                    addr - kRelocArrays[k].base, kRelocArrays[k].kind, eip, GetCurrentThreadId());
            }
        }
        TlsSetValue(s_tlsRearm, (void*)(uintptr_t)(addr & ~0xFFFu));
        ep->ContextRecord->EFlags |= 0x100;   // trap after this instruction, then re-arm
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == STATUS_SINGLE_STEP) {
        uint32_t page = (uint32_t)(uintptr_t)TlsGetValue(s_tlsRearm);
        if (!page) return EXCEPTION_CONTINUE_SEARCH;
        TlsSetValue(s_tlsRearm, nullptr);
        DWORD old;
        VirtualProtect((void*)page, 1, PAGE_READWRITE | PAGE_GUARD, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void Trace_Start() {
    char list[512], ini[MAX_PATH + 16];
    _snprintf(ini, sizeof(ini), "%st6mod.ini", g_cfg.dir);
    ini[sizeof(ini) - 1] = 0;
    GetPrivateProfileStringA("t6mod", "reloc_trace", "", list, sizeof(list), ini);
    if (!list[0]) return;
    bool all = _stricmp(list, "all") == 0;
    for (char* tok = all ? list : strtok(list, ", "); tok; tok = all ? nullptr : strtok(nullptr, ", ")) {
      for (int ka = 0; ka < (all ? kNumArrays : 1); ka++) {
        uint32_t b = all ? kRelocArrays[ka].base : strtoul(tok, nullptr, 16);
        int k = FindArray(b);
        if (k < 0) { Log("reloc_trace: %s is not a relocated array", tok); continue; }
        s_traced[k] = true;
        const RelocArray& a = kRelocArrays[k];
        for (uint32_t p = a.base & ~0xFFFu; p < a.base + a.span && s_nTracePages < 256; p += 0x1000)
            if (!IsTracePage(p)) s_tracePages[s_nTracePages++].page = p;
      }
    }
    if (!s_nTracePages) return;
    s_tlsRearm = TlsAlloc();
    AddVectoredExceptionHandler(1, TraceVeh);
    for (int i = 0; i < s_nTracePages; i++) {
        DWORD old;
        VirtualProtect((void*)s_tracePages[i].page, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
    }
    Log("reloc_trace: guarding %d page(s) of the old arrays", s_nTracePages);
}

bool Reloc_Apply() {
    if (!Config_Feature("reloc", 0)) { Log("reloc: feature 'reloc' disabled, arrays stay in .data"); return false; }
    s_slots = Config_Int("reloc_slots", 4);
    if (s_slots < 1) s_slots = 1;
    if (s_slots > 8) s_slots = 8;
    s_canary = Config_Int("reloc_canary", 1);
    int clients = Config_Int("reloc_clients", 1);
    // Phase 6 (feature lc): loops over per-player arrays run max_local_clients elements; client hunks follow
    int ends = 1;
    if (Config_Feature("lc", 0)) {
        ends = Config_Int("max_local_clients", 2);
        if (ends < 1) ends = 1;
        if (ends > s_slots) ends = s_slots;
        if (clients < ends) clients = ends;
    }
    s_endSlots = ends;
    if (!CheckAll()) return false;

    // 2. allocate and copy. Each array gets a zero pad of one element (page-rounded) on both sides: the game
    // reads element -1 (controller -1 = none, e.g. sub_870A60 from sub_84C520), which used to land in
    // neighbouring .data and must stay readable.
    uint32_t total = 0;
    for (int k = 0; k < kNumArrays; k++) {
        const RelocArray& a = kRelocArrays[k];
        uint32_t pad = PadBytes(a);
        uint32_t len = pad + BodyBytes(a) + 0x1000 + pad;
        unsigned char* r = (unsigned char*)VirtualAlloc(nullptr, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!r) {
            Log("reloc: VirtualAlloc(%u) failed for %08X (err %lu): relocating NOTHING", len, a.base, GetLastError());
            for (int j = 0; j < k; j++) VirtualFree((void*)RegionStart(j), 0, MEM_RELEASE);
            return false;
        }
        s_new[k] = (uint32_t)(uintptr_t)r + pad + (a.base & 0xFFF);
        memcpy((void*)s_new[k], (const void*)a.base, a.span);
        total += BodyBytes(a);
    }

    // 3. rewrite .text in one go
    DWORD old;
    if (!VirtualProtect((void*)T6_TEXT_VA, T6_TEXT_SIZE, PAGE_EXECUTE_READWRITE, &old)) {
        Log("reloc: VirtualProtect(.text) failed (err %lu): relocating NOTHING", GetLastError());
        for (int k = 0; k < kNumArrays; k++) VirtualFree((void*)RegionStart(k), 0, MEM_RELEASE);
        return false;
    }
    for (int i = 0; i < kNumFields; i++) {
        const RelocField& f = kRelocFields[i];
        *(uint32_t*)f.addr = s_new[f.array] + (f.old - kRelocArrays[f.array].base);
    }
    // base + S + off -> newBase + S + off: the loop still stops after element 0 (Phase 6 lc: after `ends` elements)
    for (int i = 0; i < kNumEnds; i++) {
        const RelocField& f = kRelocEnds[i];
        *(uint32_t*)f.addr = s_new[f.array] + (f.old - kRelocArrays[f.array].base) + (uint32_t)(ends - 1) * Stride(kRelocArrays[f.array]);
    }
    DWORD tmp;
    VirtualProtect((void*)T6_TEXT_VA, T6_TEXT_SIZE, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), (void*)T6_TEXT_VA, T6_TEXT_SIZE);
    s_on = true;

    // 4. canary in the old element 0
    if (s_canary)
        for (int k = 0; k < kNumArrays; k++) memset((void*)kRelocArrays[k].base, kCanary, kRelocArrays[k].span);
    Trace_Start();

    Log("reloc: applied: %d arrays x %d slots (%u KB) , %d fields, %d loop ends (%d element(s)); canary %s", kNumArrays, s_slots,
        total / 1024, kNumFields, kNumEnds, ends, s_canary ? "on (0xCD in old element 0)" : "off");
    for (int k = 0; k < kNumArrays; k++)
        Log("reloc:   %2d %-4s %08X x%-6X -> %08X  %s", k, kRelocArrays[k].kind, kRelocArrays[k].base,
            kRelocArrays[k].size, s_new[k], kRelocArrays[k].name);

    // 5. client count
    if (clients > 1) {
        if (clients > s_slots) clients = s_slots;
        // CL_ResizeClientHunksIfNeeded: `cmp dword ptr [localClientCount 0x10E833C], 1` decides whether the
        // hunks must be rebuilt. Left at 1, every map load rebuilds them and wipes the parsed gamestate
        // (CG_Init then fails "Client/Server game mismatch").
        static const uint32_t kResizeCmp = 0x00556E38;
        static const unsigned char kResizeOld[7] = {0x83, 0x3D, 0x3C, 0x83, 0x0E, 0x01, 0x01};
        if (memcmp((void*)kClientCountSite, kClientCountOld, 3) != 0 || memcmp((void*)kResizeCmp, kResizeOld, 7) != 0) {
            Log("reloc_clients: CL_InitClientHunks count sites differ, left at 1");
        } else {
            unsigned char b[3] = {0x8D, 0x77, (unsigned char)(0xF9 + clients - 1)};
            unsigned char c = (unsigned char)clients;
            if (Mem_Write(kClientCountSite, b, 3) && Mem_Write(kResizeCmp + 6, &c, 1))
                Log("reloc_clients: client hunks allocated for %d local clients", clients);
            else Log("reloc_clients: write failed (err %lu)", GetLastError());
        }
    }
    return true;
}

// Phase 6 context switch: point every relocated .text field (and loop end) of array k at element delta[k]
// (in elements) instead of element 0. The data never moves, so pointers inside it stay valid.
static uint32_t s_delta[kNumArrays];
bool Reloc_Repoint(const uint32_t* delta) {
    if (!s_on) return false;
    for (int k = 0; k < kNumArrays; k++)
        if (delta[k] + (uint32_t)s_endSlots > (uint32_t)s_slots) return false;   // would run past the slots
    // .text stays writable after the first repoint: two VirtualProtect calls over the whole 7 MB section cost about
    // 0.2 ms per context switch, and the client scripts switch thousands of times a second (lcn.cpp)
    static bool s_writable = false;
    if (!s_writable) {
        DWORD old;
        if (!VirtualProtect((void*)T6_TEXT_VA, T6_TEXT_SIZE, PAGE_EXECUTE_READWRITE, &old)) return false;
        s_writable = true;
    }
    for (int i = 0; i < kNumFields; i++) {
        const RelocField& f = kRelocFields[i];
        const RelocArray& a = kRelocArrays[f.array];
        *(uint32_t*)f.addr = s_new[f.array] + (f.old - a.base) + delta[f.array] * Stride(a);
    }
    for (int i = 0; i < kNumEnds; i++) {
        const RelocField& f = kRelocEnds[i];
        const RelocArray& a = kRelocArrays[f.array];
        *(uint32_t*)f.addr = s_new[f.array] + (f.old - a.base) + (delta[f.array] + (uint32_t)s_endSlots - 1) * Stride(a);
    }
    FlushInstructionCache(GetCurrentProcess(), (void*)T6_TEXT_VA, T6_TEXT_SIZE);
    memcpy(s_delta, delta, sizeof(s_delta));
    return true;
}
uint32_t Reloc_Delta(int k) { return (k >= 0 && k < kNumArrays) ? s_delta[k] : 0; }

// Guard thread: report (once per array) any byte of an old element 0 that is no longer the canary.
// Also report (once per array) writes to the pads around the slots: an element -1 or slot-overflow write.
static bool s_padReported[kNumArrays];

static uint32_t FirstNonZero(uint32_t from, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        if (((const unsigned char*)from)[i]) return from + i;
    return 0;
}

int Reloc_CheckCanary(bool logAll) {
    if (!s_on) return -1;
    for (int k = 0; k < kNumArrays; k++) {
        if (s_padReported[k]) continue;
        const RelocArray& a = kRelocArrays[k];
        uint32_t pad = PadBytes(a), lo = RegionStart(k);
        uint32_t hiFrom = s_new[k] + BodyBytes(a);
        uint32_t hiTo = lo + pad + BodyBytes(a) + 0x1000 + pad;
        uint32_t w = FirstNonZero(lo, (s_new[k] & ~0xFFFu) - lo);
        if (!w) w = FirstNonZero(s_new[k] - (a.base & 0xFFF), a.base & 0xFFF);
        if (!w) w = FirstNonZero(hiFrom, hiTo - hiFrom);
        if (!w) continue;
        s_padReported[k] = true;
        Log("reloc: PAD WRITTEN for %08X (%s %s) at element offset %d bytes (outside slots 0..%d)", a.base, a.kind,
            a.name, (int)(w - s_new[k]), s_slots - 1);
    }
    if (!s_canary) return -1;
    int hit = 0;
    for (int k = 0; k < kNumArrays; k++) {
        if (s_traced[k]) continue;   // guarded pages: every byte read would fault; the tracer reports instead
        const RelocArray& a = kRelocArrays[k];
        const unsigned char* p = (const unsigned char*)a.base;
        uint32_t first = 0xFFFFFFFF, n = 0;
        for (uint32_t i = 0; i < a.span; i++)
            if (p[i] != kCanary) { if (first == 0xFFFFFFFF) first = i; n++; }
        if (!n) continue;
        hit++;
        if (s_canaryReported[k] && !logAll) continue;
        s_canaryReported[k] = true;
        Log("reloc: CANARY CHANGED in %08X (%s %s): %u bytes, first at +%X", a.base, a.kind, a.name, n, first);
        Log_Hex("reloc:   old bytes", p + first, n < 32 ? (n < 4 ? 4 : n) : 32);
    }
    if (logAll) Log("reloc: canary check: %d of %d old arrays touched", hit, kNumArrays);
    return hit;
}
