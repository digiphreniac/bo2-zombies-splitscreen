// Phase 7: script assets (feature scripts).
//
// The zombies gametype scripts (_globallogic, _hud_util, _persistence, _rank, _medals, ...) normally come with the
// online fastfile of the day, so no match starts offline. We detour DB_FindXAssetHeader (0x59B6C0) and, for asset
// type scriptparsetree (0x30):
//   - script_override_dir (default t6mod_scripts): if <gamedir>\<dir>\<asset name> exists (a compiled T6 .gsc/.csc,
//     e.g. from gsc-tool), return it instead of looking in the fastfiles. Replacements are written by us.
//   - script_dump=1: write every script the game loads to <gamedir>\t6mod_dump\scripts\<asset name> (local only,
//     for decompiling with gsc-tool; never distributed).
#include "common.h"
#include <stdio.h>
#include <string.h>

namespace {
const uint32_t kDBFind = 0x0059B6C0;           // XAssetHeader DB_FindXAssetHeader(type, name, errorIfMissing, waitMs)
const unsigned char kDBFindOld[6] = {0x81, 0xEC, 0x84, 0x00, 0x00, 0x00};   // sub esp, 0x84
const int kTypeScriptParseTree = 0x30;

struct ScriptParseTree { const char* name; int len; unsigned char* buffer; };

typedef void* (__cdecl* DBFind_t)(int, const char*, char, int);
DBFind_t s_tramp = nullptr;
bool s_dump = false;
char s_dir[MAX_PATH];
char s_dumpDir[MAX_PATH];
SRWLOCK s_lock = SRWLOCK_INIT;

struct Override { char name[128]; ScriptParseTree spt; bool missing; };
// every name looked up is cached (found or missing). At 256 entries the table filled on TranZit classic before the
// client scripts were looked up, so their overrides silently never applied.
Override s_ovr[2048];
int s_nOvr = 0;
char s_dumped[1024][96];
int s_nDumped = 0;
volatile LONG s_served = 0;

void MakeDirs(const char* path) {   // create every directory in path (up to the last backslash)
    char b[MAX_PATH];
    strncpy(b, path, sizeof(b) - 1);
    b[sizeof(b) - 1] = 0;
    for (char* p = b + 3; *p; p++)
        if (*p == 0x5C) { *p = 0; CreateDirectoryA(b, nullptr); *p = 0x5C; }
}

void ToPath(char* out, size_t n, const char* dir, const char* name) {
    _snprintf(out, n, "%s%s", dir, name);
    out[n - 1] = 0;
    for (char* p = out + strlen(dir); *p; p++) if (*p == '/') *p = 0x5C;
}

// caller holds s_lock exclusively
ScriptParseTree* FindOverride(const char* name) {
    for (int i = 0; i < s_nOvr; i++)
        if (!_stricmp(s_ovr[i].name, name)) return s_ovr[i].missing ? nullptr : &s_ovr[i].spt;
    if (s_nOvr >= (int)(sizeof(s_ovr) / sizeof(s_ovr[0])) || strlen(name) >= sizeof(s_ovr[0].name)) {
        static bool told; if (!told) { told = true; Log("scripts: override table full at %s: no more overrides", name); }
        return nullptr;
    }
    Override& o = s_ovr[s_nOvr++];
    strcpy(o.name, name);
    o.missing = true;
    char path[MAX_PATH];
    ToPath(path, sizeof(path), s_dir, name);
    FILE* f = fopen(path, "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* buf = (unsigned char*)VirtualAlloc(nullptr, len + 16, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf || fread(buf, 1, len, f) != (size_t)len) { fclose(f); return nullptr; }
    fclose(f);
    o.spt.name = o.name;
    o.spt.len = (int)len;
    o.spt.buffer = buf;
    o.missing = false;
    Log("scripts: override %s (%ld bytes) from %s", name, len, path);
    return &o.spt;
}

void Dump(const char* name, const ScriptParseTree* s) {
    for (int i = 0; i < s_nDumped; i++) if (!strcmp(s_dumped[i], name)) return;
    if (s_nDumped < 1024 && strlen(name) < 96) strcpy(s_dumped[s_nDumped++], name);
    if (!Mem_Readable(s, sizeof(*s)) || !s->buffer || s->len <= 0 || !Mem_Readable(s->buffer, s->len)) return;
    char path[MAX_PATH];
    ToPath(path, sizeof(path), s_dumpDir, name);
    MakeDirs(path);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fwrite(s->buffer, 1, s->len, f);
    fclose(f);
}
// names a script refers to: its includes and the namespaces of its imports (+ ext)
int Refs(const ScriptParseTree* s, const char* ext, char (*out)[96], int max) {
    const unsigned char* b = s->buffer;
    int n = 0, len = s->len;
    if (len < 0x40 || b[0] != 0x80 || memcmp(b + 1, "GSC", 3) != 0) return 0;
    auto str = [&](uint32_t o) -> const char* { return o < (uint32_t)len ? (const char*)b + o : nullptr; };
    auto add = [&](const char* nm) {
        if (!nm || !*nm || n >= max || strlen(nm) + 5 >= 96) return;
        char t[96];
        _snprintf(t, sizeof(t), "%s%s", nm, ext);
        t[95] = 0;
        for (int i = 0; i < n; i++) if (!_stricmp(out[i], t)) return;
        strcpy(out[n++], t);
    };
    uint32_t inc = *(const uint32_t*)(b + 0xC), imp = *(const uint32_t*)(b + 0x20);
    int ninc = b[0x3C], nimp = *(const uint16_t*)(b + 0x36);
    for (int i = 0; i < ninc && inc + 4 * i + 4 <= (uint32_t)len; i++) add(str(*(const uint32_t*)(b + inc + 4 * i)));
    uint32_t o = imp;
    for (int i = 0; i < nimp && o + 8 <= (uint32_t)len; i++) {
        add(str(*(const uint16_t*)(b + o + 2)));
        o += 8 + 4 * *(const uint16_t*)(b + o + 4);
    }
    return n;
}

// request every script reachable from `name` once (zones are loaded by the time scripts are linked)
char s_queue[2048][96];
int s_qHead = 0, s_qTail = 0;
void Enqueue(const char* nm) {
    for (int i = 0; i < s_qTail; i++) if (!_stricmp(s_queue[i], nm)) return;
    if (s_qTail < 2048) strcpy(s_queue[s_qTail++], nm);
}
}  // namespace

static void WalkFrom(const char* root, const ScriptParseTree* s);

extern "C" void* __cdecl Hook_DBFindXAssetHeader(int type, const char* name, char errorIfMissing, int waitMs) {
    if (type == kTypeScriptParseTree && name) {
        static int logAll = -1; if (logAll < 0) logAll = Config_Int("script_lookup_log", 0);   // debug: 1 = client script lookups, 2 = all
        if (logAll && (logAll > 1 || strstr(name, ".csc"))) Log("scripts: lookup %s", name);
        AcquireSRWLockExclusive(&s_lock);
        ScriptParseTree* o = FindOverride(name);
        ReleaseSRWLockExclusive(&s_lock);
        if (o) { InterlockedIncrement(&s_served); return o; }
    }
    void* r = s_tramp(type, name, errorIfMissing, waitMs);
    if (type == kTypeScriptParseTree && s_dump && r && name) WalkFrom(name, (const ScriptParseTree*)r);
    return r;
}

static volatile LONG s_walking = 0;
static void WalkFrom(const char* root, const ScriptParseTree* s) {
    AcquireSRWLockExclusive(&s_lock);
    Dump(root, s);
    Enqueue(root);
    static const char* kRoots[] = {"maps/mp/zm_transit.gsc", "maps/mp/gametypes_zm/zstandard.gsc",
        "maps/mp/gametypes_zm/zclassic.gsc", "maps/mp/gametypes_zm/zgrief.gsc", "maps/mp/gametypes_zm/zcleansed.gsc",
        "clientscripts/mp/zm_transit.csc", "clientscripts/mp/zombies/_zm.csc", "maps/mp/zm_nuked.gsc",
        "clientscripts/mp/zm_nuked.csc", "maps/mp/gametypes_zm/_hud_util.gsc", "maps/mp/gametypes_zm/_callbacksetup.gsc"};
    for (const char* r : kRoots) Enqueue(r);
    ReleaseSRWLockExclusive(&s_lock);
    if (InterlockedExchange(&s_walking, 1)) return;   // one walker at a time; it drains the queue
    int found = 0, missing = 0;
    for (;;) {
        char nm[96];
        AcquireSRWLockExclusive(&s_lock);
        if (s_qHead >= s_qTail) { ReleaseSRWLockExclusive(&s_lock); break; }
        strcpy(nm, s_queue[s_qHead++]);
        ReleaseSRWLockExclusive(&s_lock);
        const char* ext = strstr(nm, ".csc") ? ".csc" : ".gsc";
        ScriptParseTree* o = nullptr;
        AcquireSRWLockExclusive(&s_lock);
        o = FindOverride(nm);
        ReleaseSRWLockExclusive(&s_lock);
        const ScriptParseTree* t = o ? o : (const ScriptParseTree*)s_tramp(kTypeScriptParseTree, nm, 0, 0);
        if (!t || !Mem_Readable(t, sizeof(*t)) || !t->name || _stricmp(t->name, nm) != 0) { missing++; Log("scripts: walk: %s not in the loaded zones", nm); continue; }
        found++;
        char refs[128][96];
        int n = Refs(t, ext, refs, 128);
        AcquireSRWLockExclusive(&s_lock);
        Dump(nm, t);
        for (int i = 0; i < n; i++) Enqueue(refs[i]);
        ReleaseSRWLockExclusive(&s_lock);
    }
    InterlockedExchange(&s_walking, 0);
    if (found || missing) Log("scripts: walk from %s: %d scripts found, %d missing (dumped %d so far)", root, found, missing, s_nDumped);
}

void Scripts_Init() {
    if (!Config_Feature("scripts", 0)) return;
    s_dump = Config_Int("script_dump", 0) != 0;
    _snprintf(s_dir, sizeof(s_dir), "%st6mod_scripts%c", g_cfg.dir, 0x5C);
    _snprintf(s_dumpDir, sizeof(s_dumpDir), "%st6mod_dump%cscripts%c", g_cfg.dir, 0x5C, 0x5C);
    if (memcmp((void*)kDBFind, kDBFindOld, 6) != 0) { Log("scripts: DB_FindXAssetHeader prologue differs, not hooked"); return; }
    // trampoline: sub esp,0x84 ; jmp 0x59B6C6
    unsigned char* t = (unsigned char*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) return;
    memcpy(t, kDBFindOld, 6);
    t[6] = 0xE9;
    *(int32_t*)(t + 7) = (int32_t)(kDBFind + 6 - ((uint32_t)(uintptr_t)t + 11));
    s_tramp = (DBFind_t)t;
    unsigned char j[6] = {0xE9, 0, 0, 0, 0, 0x90};
    *(int32_t*)(j + 1) = (int32_t)((uint32_t)(uintptr_t)Hook_DBFindXAssetHeader - (kDBFind + 5));
    if (!Mem_Write(kDBFind, j, 6)) { Log("scripts: write failed (err %lu)", GetLastError()); return; }
    Log("scripts: DB_FindXAssetHeader detoured; overrides from %s%s", s_dir, s_dump ? "; dumping loaded scripts" : "");
}

int Scripts_Served() { return (int)s_served; }
