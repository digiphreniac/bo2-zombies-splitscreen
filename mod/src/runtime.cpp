// Crash dumps, offline guard, console commands.
#include "common.h"
#include <string>
#include "game.h"
#include "dump_table_gen.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <tlhelp32.h>

// ---------------- crash dumps ----------------
typedef BOOL (WINAPI* MiniDumpWriteDump_t)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
struct MinidumpExceptionInfo { DWORD ThreadId; EXCEPTION_POINTERS* ExceptionPointers; BOOL ClientPointers; };

static LPTOP_LEVEL_EXCEPTION_FILTER s_gameFilter = nullptr;   // what the game tried to install
static void* s_realSUEF = nullptr;
static void** s_suefSlot = nullptr;
static volatile LONG s_inFilter = 0;

// return addresses on a stack: game .text values preceded by a call instruction
static void LogStack(uint32_t esp) {
    char line[512]; int n = 0, found = 0;
    const uint32_t* sp = (const uint32_t*)esp;
    for (int i = 0; i < 16384 && found < 80; i++) {
        if (IsBadReadPtr(sp + i, 4)) break;
        uint32_t v = sp[i];
        if (v < 0x401010 || v >= 0x401000 + 0x6FE265) continue;
        const unsigned char* p = (const unsigned char*)v;
        bool call = p[-5] == 0xE8 || (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) ||
                    (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10);
        if (!call) continue;
        n += _snprintf(line + n, sizeof(line) - n, " %08X", v);
        found++;
        if (n > 440) { Log("  stack:%s", line); n = 0; }
    }
    if (n) Log("  stack:%s", line);
}

static LONG WINAPI ModFilter(EXCEPTION_POINTERS* ep) {
    if (InterlockedExchange(&s_inFilter, 1) == 0) {
        Log("UNHANDLED EXCEPTION %08lX at %p (thread %lu)", ep->ExceptionRecord->ExceptionCode,
            ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
        {
            CONTEXT* c = ep->ContextRecord;
            Log("  eax %08lX ebx %08lX ecx %08lX edx %08lX esi %08lX edi %08lX ebp %08lX esp %08lX, ctx %d",
                c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp, Ctx_Current());
            if (ep->ExceptionRecord->NumberParameters >= 2)
                Log("  access %s %08lX", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (unsigned long)ep->ExceptionRecord->ExceptionInformation[1]);
            LogStack(c->Esp);
            {   // option crash_dvar=<hex address of a dvar_t* global>: dump that dvar
                char path[MAX_PATH], v[32];
                _snprintf(path, sizeof(path), "%st6mod.ini", g_cfg.dir);
                GetPrivateProfileStringA("t6mod", "crash_dvar", "", v, sizeof(v), path);
                uint32_t at = v[0] ? strtoul(v, nullptr, 16) : 0;
                if (at && !IsBadReadPtr((void*)at, 4)) {
                    const uint32_t* dv = *(const uint32_t**)at;
                    if (dv && !IsBadReadPtr(dv, 0x40)) {
                        const char* nm = (const char*)dv[0];
                        Log("  dvar *%08X = %08X name %s: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", at, (uint32_t)dv,
                            (nm && !IsBadReadPtr(nm, 1)) ? nm : "?", dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], dv[6], dv[7], dv[8], dv[9]);
                    } else Log("  dvar *%08X = %08X (unreadable)", at, (uint32_t)dv);
                }
            }
            {   // raw words for manual unwinding (code addresses marked *)
                char line[600]; int n = 0;
                const uint32_t* sp = (const uint32_t*)c->Esp;
                for (int i = 0; i < 160; i++) {
                    if (IsBadReadPtr(sp + i, 4)) break;
                    uint32_t v = sp[i];
                    bool code = v >= 0x401000 && v < 0x401000 + 0x6FE265;
                    n += _snprintf(line + n, sizeof(line) - n, " %s%08X", code ? "*" : "", v);
                    if ((i & 15) == 15) { Log("  raw +%03X:%s", (i - 15) * 4, line); n = 0; }
                }
                if (n) Log("  raw:%s", line);
            }
        }
        if (g_cfg.minidumps) {
            HMODULE dbg = LoadLibraryA("dbghelp.dll");
            MiniDumpWriteDump_t mdwd = dbg ? (MiniDumpWriteDump_t)GetProcAddress(dbg, "MiniDumpWriteDump") : nullptr;
            if (mdwd) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                char path[MAX_PATH];
                _snprintf(path, sizeof(path), "%st6mod_crash_%04d%02d%02d_%02d%02d%02d.dmp", g_cfg.dir, t.wYear, t.wMonth,
                          t.wDay, t.wHour, t.wMinute, t.wSecond);
                HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    MinidumpExceptionInfo mei = {GetCurrentThreadId(), ep, FALSE};
                    // MiniDumpWithDataSegs | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo
                    BOOL ok = mdwd(GetCurrentProcess(), GetCurrentProcessId(), f, 0x1 | 0x40 | 0x1000, &mei, nullptr, nullptr);
                    CloseHandle(f);
                    Log("minidump %s: %s", ok ? "written" : "FAILED", path);
                }
            } else {
                Log("minidump: dbghelp.dll/MiniDumpWriteDump not available");
            }
        }
    }
    if (g_cfg.crashExit) {
        Log("crash_exit=1: terminating (the game's own crash handler hangs the window)");
        TerminateProcess(GetCurrentProcess(), ep->ExceptionRecord->ExceptionCode);
    }
    return s_gameFilter ? s_gameFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

// The game (and its CRT) call SetUnhandledExceptionFilter later; keep ours on top and chain to theirs.
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI Hook_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER f) {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = s_gameFilter;
    if (f != ModFilter) {
        s_gameFilter = f;
        Log("game set exception filter %p (chained behind t6mod)", f);
    }
    return prev;
}

void Crash_Install() {
    typedef LPTOP_LEVEL_EXCEPTION_FILTER (WINAPI* SUEF_t)(LPTOP_LEVEL_EXCEPTION_FILTER);
    s_gameFilter = SetUnhandledExceptionFilter(ModFilter);
    s_realSUEF = Iat_Hook("KERNEL32.dll", "SetUnhandledExceptionFilter", (void*)Hook_SetUnhandledExceptionFilter, &s_suefSlot);
    Log("crash handler installed (minidumps %s, IAT hook %s)", g_cfg.minidumps ? "on" : "off", s_realSUEF ? "ok" : "NOT FOUND");
    (void)(SUEF_t)s_realSUEF;
}

// ---------------- dvar reads (no game calls; safe from any thread) ----------------
static bool DvarRead(uint32_t global, int* out) {
    void** pp = (void**)global;
    if (!Mem_Readable(pp, 4) || !*pp) return false;
    unsigned char* d = (unsigned char*)*pp;
    if (!Mem_Readable(d, t6::DVAR_VALUE_OFS + 4)) return false;
    uint32_t type = *(uint32_t*)(d + t6::DVAR_TYPE_OFS);
    *out = (type == t6::DVAR_TYPE_BOOL) ? (int)*(unsigned char*)(d + t6::DVAR_VALUE_OFS) : *(int*)(d + t6::DVAR_VALUE_OFS);
    return true;
}

// ---------------- offline guard + automatic dumps ----------------
static void DumpAll(const char* why, bool console);

// ---------------- hardware write watchpoint (option watch_addr=<hex>) ----------------
static uint32_t s_watchAddr = 0;
static volatile LONG s_watchHits = 0;
static LONG WINAPI WatchVeh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    LONG n = InterlockedIncrement(&s_watchHits);
    if (n <= 40) {
        Log("WATCH %08X <- %08X at eip %08lX (thread %lu, ctx %d)", s_watchAddr, *(uint32_t*)s_watchAddr, c->Eip,
            GetCurrentThreadId(), Ctx_Current());
        if (n <= 12) LogStack(c->Esp);
    }
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void Watch_Arm() {
    if (!s_watchAddr) return;
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != (DWORD)-1) {
            CONTEXT c; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &c) && c.Dr0 != s_watchAddr) {
                c.Dr0 = s_watchAddr;
                c.Dr7 = (c.Dr7 & ~0xF0003ul) | 1 | (1u << 16) | (3u << 18);   // L0, write, 4 bytes
                SetThreadContext(th, &c);
            }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
}

// Hang watchdog (hang_log=1), its own thread, writes <gamedir>\t6mod_hang.log directly (not through Log, whose lock a
// stuck thread may hold): when the main thread makes no client frame for 4 s, it samples the main and render threads
// 5 times (EIP, EBP chain, code-like words on the stack). Once per hang.
extern volatile uint32_t g_mainFrames;
extern DWORD g_mainTid;
extern volatile DWORD g_renderTid;
static void HangSample(HANDLE f, const char* who, DWORD tid) {
    char line[600]; int n = 0;
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
    if (!th) return;
    if (SuspendThread(th) != (DWORD)-1) {
        CONTEXT c; c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(th, &c)) {
            SYSTEMTIME t; GetLocalTime(&t);
            n += sprintf(line + n, "%02d:%02d:%02d.%03d %s eip %08lX esp %08lX ebp %08lX, ebp chain:", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, who, c.Eip, c.Esp, c.Ebp);
            DWORD bp = c.Ebp;
            for (int k = 0; k < 12 && bp; k++) {
                DWORD fr[2]; SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), (void*)bp, fr, sizeof(fr), &got) || got != sizeof(fr)) break;
                n += sprintf(line + n, " %08lX", fr[1]);
                if (fr[0] <= bp) break;
                bp = fr[0];
            }
            DWORD st[128]; SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), (void*)c.Esp, st, sizeof(st), &got)) {
                n += sprintf(line + n, " | stack:");
                int m = 0;
                for (int k = 0; k < (int)(got / 4) && m < 24; k++)
                    if (st[k] >= 0x00401000 && st[k] < 0x00B00000) { n += sprintf(line + n, " %08lX", st[k]); m++; }
            }
        }
        ResumeThread(th);
    }
    CloseHandle(th);
    n += sprintf(line + n, "\r\n");
    DWORD w; WriteFile(f, line, n, &w, nullptr);
}
static DWORD WINAPI HangThread(LPVOID) {
    uint32_t lastF = 0; DWORD lastChange = GetTickCount(); bool reported = false;
    for (;;) {
        Sleep(250);
        DWORD now = GetTickCount();
        static DWORD lastBeat = 0;
        if (Config_Int("hang_heartbeat", 0) && now - lastBeat >= 5000) {   // test runs: frame counter every 5 s
            lastBeat = now;
            char path[MAX_PATH]; _snprintf(path, sizeof(path), "%st6mod_hang.log", g_cfg.dir); path[MAX_PATH - 1] = 0;
            HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                SYSTEMTIME t; GetLocalTime(&t);
                char b[96]; int n = sprintf(b, "%02d:%02d:%02d beat: frame %u\r\n", t.wHour, t.wMinute, t.wSecond, g_mainFrames);
                DWORD w; WriteFile(f, b, n, &w, nullptr); CloseHandle(f);
            }
        }
        if (g_mainFrames != lastF) { lastF = g_mainFrames; lastChange = now; reported = false; continue; }
        if (reported || !g_mainTid || !lastF || now - lastChange < 4000) continue;
        reported = true;
        char path[MAX_PATH]; _snprintf(path, sizeof(path), "%st6mod_hang.log", g_cfg.dir); path[MAX_PATH - 1] = 0;
        HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        char hdr[96]; int n = sprintf(hdr, "--- no client frame for %lu ms (frame %u)\r\n", now - lastChange, lastF);
        DWORD w; WriteFile(f, hdr, n, &w, nullptr);
        for (int s = 0; s < 5; s++) {
            HangSample(f, "main", g_mainTid);
            if (g_renderTid) HangSample(f, "render", g_renderTid);
            Sleep(300);
        }
        CloseHandle(f);
    }
}

static DWORD WINAPI GuardThread(void*) {
    int lastOnline = -1, lastLink = -1, lastIngame = -1;
    DWORD start = GetTickCount(), ingameSince = 0;
    int menuDumped = 0, matchDumps = 0, launched = 0, lastMatch = 0;
    for (;;) {
        Sleep(g_cfg.guardIntervalMs);
        Reloc_CheckCanary(false);
        Watch_Arm();
        // dobj_log=1: the shared DObj pool (2047 entries at 0x250F0C8, in-use bytes at 0x250E8C8, free count
        // 0x254D0C8) and how many entries the server map (0x250E0C8) and each client map (0x254D0D0) hold
        {
            static int dl = -1;
            static DWORD lastDl;
            if (dl < 0) dl = Config_Int("dobj_log", 0);
            if (dl && GetTickCount() - lastDl >= 10000) {
                lastDl = GetTickCount();
                int used = 0, sv = 0, cl[4] = {0, 0, 0, 0};
                for (int i = 1; i < 0x800; i++) used += *(uint8_t*)(0x0250E8C8 + i) != 0;
                for (int i = 0; i < 0x400; i++) sv += *(uint16_t*)(0x0250E0C8 + i * 2) != 0;
                for (int k = 0; k < 4; k++) {
                    uint32_t m = Reloc_Slot(0x0254D0D0, k);
                    if (!m && k == 0) m = 0x0254D0D0;
                    if (!m) { cl[k] = -1; continue; }
                    for (int i = 0; i < 0x701; i++) cl[k] += *(uint16_t*)(m + i * 2) != 0;
                }
                // last skeleton time stamps that hit "CL_SKEL_MEMORY_SIZE exceeded" (render side, client side)
                Log("dobj pool: free %d, in use %d; server %d, clients %d %d %d %d; skel overflow stamps %d %d",
                    *(int*)0x0254D0C8, used, sv, cl[0], cl[1], cl[2], cl[3], *(int*)0x011C3774, *(int*)0x010C53F8);
                // skinned LOD scale per client (cg + 0x647B0, set from the skinned-cache usage 0x3509DF4[lc]:
                // > 0.9 -> r_skinnedCacheOverflowLodMaxScale, < 0.1 -> 1)
                uint32_t Lc_Block0(int i);
                uint32_t cgb = Lc_Block0(0);
                float sc[4] = {0, 0, 0, 0};
                if (cgb) for (int k = 0; k < 4; k++) sc[k] = *(float*)(cgb + k * 0x87700 + 0x647B0);
                const float* use = (const float*)0x03509DF4;
                Log("skin lod: scale %.2f %.2f %.2f %.2f; cache use %.2f %.2f %.2f %.2f",
                    sc[0], sc[1], sc[2], sc[3], use[0], use[1], use[2], use[3]);
            }
        }
        int online = -1, link = -1, ingame = -1;
        DvarRead(t6::dvar_onlinegame, &online);
        DvarRead(t6::dvar_systemlink, &link);
        DvarRead(t6::dvar_cl_ingame, &ingame);
        if (online != lastOnline || link != lastLink || ingame != lastIngame) {
            Log("guard: onlinegame=%d systemlink=%d cl_ingame=%d", online, link, ingame);
            lastOnline = online;
            lastLink = link;
            if (ingame == 1 && lastIngame != 1) { ingameSince = GetTickCount(); matchDumps = 0; }
            lastIngame = ingame;
        }
        // Hang detector: the main thread's client frames stopped while in a match -> log where it is.
        {
            static uint32_t lastFrames; static int still, reports;
            uint32_t f = g_mainFrames;
            if (ingame == 1 && g_mainTid && f == lastFrames) {
                if (++still == 2 && reports < 4) {
                    reports++;
                    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_mainTid);
                    if (th && SuspendThread(th) != (DWORD)-1) {
                        CONTEXT c; c.ContextFlags = CONTEXT_FULL;
                        if (GetThreadContext(th, &c)) {
                            Log("HANG: main thread %lu stuck for %d ms at eip %08lX (ctx %d, frames %u)", g_mainTid,
                                still * g_cfg.guardIntervalMs, c.Eip, Ctx_Current(), f);
                            Log("  eax %08lX ebx %08lX ecx %08lX edx %08lX esi %08lX edi %08lX ebp %08lX esp %08lX",
                                c.Eax, c.Ebx, c.Ecx, c.Edx, c.Esi, c.Edi, c.Ebp, c.Esp);
                            LogStack(c.Esp);
                        }
                        ResumeThread(th);
                    }
                    if (th) CloseHandle(th);
                    still = 0;   // report again if it is still stuck later
                }
            } else still = 0;
            lastFrames = f;
        }
        // Test launch: queue launch_cmd once, at the menu, after launch_delay_ms (the front end must be up;
        // a +map on the command line runs before it and the gametype scripts are missing).
        // relaunch=1: after a match ends (back at the menu), queue launch_cmd again (game over -> new game)
        {
            static int relaunch = -1;
            static DWORD menuSince = 0;
            if (relaunch < 0) relaunch = Config_Int("relaunch", 0);
            static int tries = 0;
            static DWORD triedAt = 0;
            if (ingame == 1) { menuSince = 0; tries = 0; triedAt = 0; }
            // a relaunch from the post-game lobby can fail (Com_Error "Unable to find player ... in party");
            // the error cleanup stops that party, so another try from the menu works
            // (the error arrives a few seconds after the try: retry 5 s after it instead of waiting the full minute)
            DWORD err = g_lastComErrorTick;
            bool failed = triedAt && err && (LONG)(err - triedAt) > 0 && GetTickCount() - err >= 5000;
            if (relaunch && triedAt && ingame == 0 && tries < 3 &&
                (failed || GetTickCount() - triedAt >= (DWORD)Config_Int("relaunch_retry_ms", 60000))) {
                lastMatch = 1;
                triedAt = 0;
                if (failed) Log("relaunch: try %d ended in an error, trying again", tries);
                else Log("relaunch: no match %d s after try %d, trying again", Config_Int("relaunch_retry_ms", 60000) / 1000, tries);
            }
            if (ingame == 1) {}
            else if (relaunch && launched && ingame == 0 && lastMatch) {
                if (!menuSince) menuSince = GetTickCount();
                else if (GetTickCount() - menuSince >= (DWORD)Config_Int("relaunch_delay_ms", 10000)) {
                    launched = 0; start = GetTickCount() - (DWORD)g_cfg.launchDelayMs; lastMatch = 0; menuSince = 0;
                    tries++; triedAt = GetTickCount();
                    Log("relaunch: back at the menu, starting the next game");
                }
            }
            if (ingame == 1) lastMatch = 1;
        }
        // launch_on_start=1: once the menu is up (launch_delay_ms), wait for a player's START in the lobby (lc.cpp)
        static int onStart = -1;
        if (onStart < 0) onStart = Config_Int("launch_on_start", 0);
        bool launchReady = !launched && g_cfg.launchCmd[0] && ingame == 0 && GetTickCount() - start >= (DWORD)g_cfg.launchDelayMs;
        g_lobbyReady = launchReady && onStart;
        if (!g_lobbyReady) InterlockedExchange(&g_lobbyStart, 0);
        if (launchReady && (!onStart || InterlockedExchange(&g_lobbyStart, 0))) {
            g_lobbyReady = 0;
            char cmd[520];
            _snprintf(cmd, sizeof(cmd), "%s\n", g_cfg.launchCmd);
            cmd[sizeof(cmd) - 1] = 0;
            Log("launch_cmd: queueing \"%s\"", g_cfg.launchCmd);
            t6::Cbuf_AddText(0, cmd);
            launched = 1;
        }
        // Test automation in a match: match_cmd once, match_cmd_delay_ms after cl_ingame=1; screenshots every
        // shot_interval_ms while in a match (PrintWindow from this thread; no game calls).
        {
            // match_cmd2 / match_cmd3 (with their own _delay_ms): more timed commands for test runs
            static int matchCmdDone[3] = {0, 0, 0};
            static DWORD lastShot = 0;
            static char matchCmd[3][512] = {{1}, {1}, {1}};
            static const char* kKey[3] = {"match_cmd", "match_cmd2", "match_cmd3"};
            DWORD now = GetTickCount();
            for (int k = 0; k < 3; k++) {
                if (matchCmd[k][0] == 1)
                    GetPrivateProfileStringA("t6mod", kKey[k], "", matchCmd[k], sizeof(matchCmd[k]), (std::string(g_cfg.dir) + "t6mod.ini").c_str());
                char dkey[32];
                _snprintf(dkey, sizeof(dkey), "%s_delay_ms", kKey[k]);
                dkey[sizeof(dkey) - 1] = 0;
                if (ingame == 1 && !matchCmdDone[k] && matchCmd[k][0] &&
                    now - ingameSince >= (DWORD)Config_Int(dkey, 20000)) {
                    char cmd[520];
                    _snprintf(cmd, sizeof(cmd), "%s\n", matchCmd[k]);
                    cmd[sizeof(cmd) - 1] = 0;
                    Log("%s: queueing \"%s\"", kKey[k], matchCmd[k]);
                    if (!strncmp(matchCmd[k], "!key ", 5)) { void Shot_PostKey(int); Shot_PostKey(atoi(matchCmd[k] + 5)); }
                    else if (!strncmp(matchCmd[k], "!mouse ", 7)) { void Shot_PostMouse(int, int); int mx = 0, my = 0; sscanf(matchCmd[k] + 7, "%d %d", &mx, &my); Shot_PostMouse(mx, my); }
                    else t6::Cbuf_AddText(0, cmd);
                    matchCmdDone[k] = 1;
                }
            }
            // postmatch_cmd (test): once, postmatch_cmd_delay_ms after the first match ends (cl_ingame 1 -> 0)
            {
                static int st = 0; static DWORD outSince = 0; static char pm[512] = {1};
                if (pm[0] == 1)
                    GetPrivateProfileStringA("t6mod", "postmatch_cmd", "", pm, sizeof(pm), (std::string(g_cfg.dir) + "t6mod.ini").c_str());
                if (ingame == 1 && st == 0) st = 1;
                else if (ingame != 1 && st == 1) { st = 2; outSince = now; }
                if (st == 2 && pm[0] && now - outSince >= (DWORD)Config_Int("postmatch_cmd_delay_ms", 8000)) {
                    char cmd[520];
                    _snprintf(cmd, sizeof(cmd), "%s\n", pm);
                    cmd[sizeof(cmd) - 1] = 0;
                    Log("postmatch_cmd: queueing \"%s\"", pm);
                    t6::Cbuf_AddText(0, cmd);
                    st = 3;
                }
            }
            // rec_fps recording: from 5 s after the match starts, for rec_seconds (default 90) per match
            {
                extern volatile LONG g_recOn;
                LONG want = ingame == 1 && now - ingameSince >= 5000 &&
                            now - ingameSince < 5000u + (DWORD)Config_Int("rec_seconds", 90) * 1000u;
                // rec_from_ms > 0 (test): instead from that long after the mod started (loading screen included)
                extern DWORD g_padsInitTick;
                static int from = -1; if (from < 0) from = Config_Int("rec_from_ms", 0);
                if (from > 0) want = now - g_padsInitTick >= (DWORD)from &&
                                     now - g_padsInitTick < (DWORD)from + (DWORD)Config_Int("rec_seconds", 90) * 1000u;
                if (want != g_recOn) { InterlockedExchange(&g_recOn, want); Log("rec: %s", want ? "on" : "off"); }
            }
            int iv = Config_Int("shot_interval_ms", 0);
            static int sfrom = -1; if (sfrom < 0) sfrom = Config_Int("shot_start_ms", 5000);   // test: first shot this long after the match starts
            if (ingame == 1 && iv > 0 && now - lastShot >= (DWORD)iv && now - ingameSince >= (DWORD)sfrom) {
                if (Config_Int("shot_game", 1)) t6::Cbuf_AddText(0, "screenshotJpeg\n");   // the renderer's own capture
                else if (Config_Int("shot_backbuffer", 1)) { void Shot_RequestBackbuffer(void); Shot_RequestBackbuffer(); }
                else Shot_Take("auto", nullptr, 0);
                lastShot = now;
            }
            // test hook: shot_menu_interval_ms > 0: backbuffer shots at the menu too (lobby text)
            static int miv = -1; if (miv < 0) miv = Config_Int("shot_menu_interval_ms", 0);
            if (ingame == 0 && miv > 0 && now - lastShot >= (DWORD)miv) {
                void Shot_RequestBackbuffer(void); Shot_RequestBackbuffer();
                lastShot = now;
            }
        }
        // Automatic dumps (memory reads only, written to the log; no game calls from this thread):
        // one baseline at the menu, then auto_dump dumps while in a match.
        if (g_cfg.autoDump > 0) {
            DWORD now = GetTickCount();
            if (!menuDumped && ingame == 0 && now - start >= (DWORD)g_cfg.autoDumpDelayMs) {
                DumpAll("auto, main menu baseline", false);
                menuDumped = 1;
            }
            if (ingame == 1 && matchDumps < g_cfg.autoDump &&
                now - ingameSince >= (DWORD)(g_cfg.autoDumpDelayMs + matchDumps * g_cfg.autoDumpIntervalMs)) {
                char why[64];
                _snprintf(why, sizeof(why), "auto, in match %d/%d, %lu s after cl_ingame=1", matchDumps + 1,
                          g_cfg.autoDump, (now - ingameSince) / 1000);
                why[sizeof(why) - 1] = 0;
                DumpAll(why, false);
                matchDumps++;
            }
        }
        // An online match with the mod loaded: always close the game (there is no setting to turn this off).
        if (online == 1 && link != 1) {
            Log("guard: ONLINE game detected -> closing the game");
            TerminateProcess(GetCurrentProcess(), 0x7E57);
        }
    }
}

// ---------------- Steam offline check ----------------
// The mod only runs while Steam is in offline mode, so nobody takes a modified game online by mistake (online play
// with a modified game can get a Steam account banned). The game's own steam_api.dll is asked: SteamUser() returns
// the ISteamUser interface once the game has started Steam, and its second virtual function is BLoggedOn(), which
// is true only while Steam is signed in online. Checked as soon as Steam answers, then every 3 s for as long as the
// game runs. Online (at start or later), or no answer within two minutes: the game is closed at once, and the
// warning is shown by a separate process (rundll32 running T6modSteamWarning from this DLL) so it stays up after
// the game is gone. Works the same under Proton (SteamOS).
extern "C" void CALLBACK T6modSteamWarning(HWND, HINSTANCE, LPSTR, int) {
    MessageBoxA(nullptr,
        "Black Ops II split-screen mod\n\n"
        "Steam is not in offline mode (or did not answer), so the mod has closed the game.\n\n"
        "Switch Steam to offline mode (Steam menu > Go Offline), then start the game again.\n"
        "This protects your account: never take a modified game online.",
        "BO2 split-screen: Steam must be offline", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
}
static void SteamCheckFail(const char* why) {
    Log("steam check: %s -> closing the game", why);
    char dll[MAX_PATH] = "", sys[MAX_PATH] = "", cmd[3 * MAX_PATH];
    HMODULE me = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&SteamCheckFail, &me);
    if (me && GetModuleFileNameA(me, dll, MAX_PATH) && GetSystemDirectoryA(sys, MAX_PATH)) {   // 32-bit: SysWOW64
        _snprintf(cmd, sizeof(cmd), "\"%s\\rundll32.exe\" \"%s\",T6modSteamWarning", sys, dll);
        cmd[sizeof(cmd) - 1] = 0;
        STARTUPINFOA si; PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
        if (CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
    }
    TerminateProcess(GetCurrentProcess(), 0x0FF1);
}
static int SteamLoggedOn() {   // 1 online, 0 offline, -1 no answer yet
    HMODULE api = GetModuleHandleA("steam_api.dll");
    if (!api) return -1;
    typedef void* (__cdecl* SteamUser_t)(void);
    SteamUser_t su = (SteamUser_t)GetProcAddress(api, "SteamUser");
    if (!su) return -1;
    void* user = su();
    if (!user) return -1;
    typedef bool (__thiscall* BLoggedOn_t)(void*);
    BLoggedOn_t f = (*(BLoggedOn_t**)user)[1];
    return f(user) ? 1 : 0;
}
static DWORD WINAPI SteamCheckThread(void*) {
    DWORD start = GetTickCount();
    int last = -2;
    for (;;) {
        int on = SteamLoggedOn();
        if (on != last) { Log("steam check: %s", on == 1 ? "Steam is ONLINE" : on == 0 ? "Steam is offline: OK" : "waiting for Steam"); last = on; }
        if (on == 1) SteamCheckFail("Steam is online");
        if (on < 0 && GetTickCount() - start > 120000) SteamCheckFail("Steam did not answer within 2 minutes");
        Sleep(on < 0 ? 250 : 3000);
    }
}

void Guard_Start() {
    {
        HANDLE hs = CreateThread(nullptr, 0, SteamCheckThread, nullptr, 0, nullptr);
        if (hs) CloseHandle(hs); else SteamCheckFail("could not start the check");
    }
    {
        char v[32];
        GetPrivateProfileStringA("t6mod", "watch_addr", "", v, sizeof(v), (std::string(g_cfg.dir) + "t6mod.ini").c_str());
        s_watchAddr = v[0] ? strtoul(v, nullptr, 16) & ~3u : 0;
        if (s_watchAddr) { AddVectoredExceptionHandler(1, WatchVeh); Log("watch: hardware write watch on %08X", s_watchAddr); }
    }
    if (Config_Int("hang_log", 1)) { HANDLE hw = CreateThread(nullptr, 0, HangThread, nullptr, 0, nullptr); if (hw) CloseHandle(hw); }
    HANDLE h = CreateThread(nullptr, 0, GuardThread, nullptr, 0, nullptr);
    Log("offline guard started (online match: close the game; every %d ms)", g_cfg.guardIntervalMs);
    if (h) CloseHandle(h);
}

// ---------------- console commands ----------------
// Out() goes to the log, and to the game console only when s_console is set (main-thread commands).
// The automatic dump runs on the guard thread and must not call into the game.
static bool s_console = false;
static SRWLOCK s_dumpLock = SRWLOCK_INIT;

static void Out(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 2] = 0;
    Log("%s", buf);
    strcat(buf, "\n");
    if (s_console && g_cfg.conChannel >= 0) t6::Com_Printf(g_cfg.conChannel, "%s", buf);   // -1 = log file only
}

// Addresses of element 0 of a relocated array are read where the array lives now (Phase 4).
static void HexOut(const char* label, uint32_t addr, size_t n) {
    addr = Reloc_Addr(addr);
    char line[3 * 64 + 1];
    size_t k = 0;
    if (!Mem_Readable((void*)addr, n)) { Out("%-22s %08X: <unreadable>", label, addr); return; }
    for (size_t i = 0; i < n && i < 64; i++) k += _snprintf(line + k, sizeof(line) - k, "%02X ", ((unsigned char*)addr)[i]);
    line[k] = 0;
    Out("%-22s %08X: %s", label, addr, line);
}

static uint32_t ReadU32(uint32_t addr) {
    addr = Reloc_Addr(addr);
    return Mem_Readable((void*)addr, 4) ? *(uint32_t*)addr : 0xFFFFFFFF;
}

// One line per Phase 3 array: non-zero bytes in element 0, hash, and whether it changed since the last dump.
static uint64_t s_prevHash[sizeof(kDumpArrays) / sizeof(kDumpArrays[0])];
static int s_dumpNo = 0;

static void DumpArrays() {
    Out("-- per-player arrays (element 0; data/per_client.json) --");
    for (size_t i = 0; i < sizeof(kDumpArrays) / sizeof(kDumpArrays[0]); i++) {
        DumpArray a = kDumpArrays[i];
        a.base = Reloc_Addr(a.base);
        if (!Mem_Readable((void*)a.base, a.size)) { Out("%-15s %08X x%-5X <unreadable>", a.tag, a.base, a.size); continue; }
        const unsigned char* p = (const unsigned char*)a.base;
        uint32_t nz = 0;
        for (uint32_t k = 0; k < a.size; k++) nz += p[k] != 0;
        uint64_t h = Fnv1a64(p, a.size);
        const char* ch = s_dumpNo == 0 ? "first" : (h != s_prevHash[i] ? "CHANGED" : "same");
        s_prevHash[i] = h;
        Out("%-15s %08X x%-5X nz=%5u/%-6u %08X%08X %-7s %s", a.tag, a.base, a.size, nz, a.size, (uint32_t)(h >> 32),
            (uint32_t)h, ch, a.name);
        HexOut("   +0", kDumpArrays[i].base, a.size < 0x20 ? a.size : 0x20);
    }
}

static void DumpRuntimeBlocks() {
    Out("-- per-client blocks from CG_AllocLocalClientData --");
    uint32_t cg = ReadU32(t6::cgArray), cgs = ReadU32(t6::cgsArray);
    Out("cgArray  ptr          = %08X", cg);
    Out("cgsArray ptr          = %08X", cgs);
    if (cg && cg != 0xFFFFFFFF) {
        Out("cg[0]+0x4808C (time?)  = %u", ReadU32(cg + 0x4808C));
        HexOut("cg[0]+0", cg, 0x20);
        HexOut("cg[1]+0 (past end)", cg + 0x87700, 0x10);
    }
    if (cgs && cgs != 0xFFFFFFFF) HexOut("cgs[0]+0", cgs, 0x20);
    struct { const char* n; uint32_t g; uint32_t len; } blk[] = {
        {"cg_viewModelArray", 0xFC83E8, 0xC0}, {"cg_attachmentsArray", 0xFC83E4, 0xFC},
        {"weapons[0]", 0xFC83F8, 0x2400},       {"destructibles[0]", 0x2ADB9E0, 0x3F00},
        {"ikStates[0]", 0xFC8450, 0x11820}};
    for (auto& b : blk) {
        uint32_t ptr = ReadU32(b.g);
        uint32_t nz = 0;
        bool ok = ptr && ptr != 0xFFFFFFFF && Mem_Readable((void*)ptr, b.len);
        if (ok) for (uint32_t k = 0; k < b.len; k++) nz += ((unsigned char*)ptr)[k] != 0;
        Out("%-20s slot %08X -> %08X  nz=%u/%u%s  next slot %08X", b.n, b.g, ptr, nz, b.len, ok ? "" : " (not readable)",
            Reloc_Active() ? (Reloc_Slot(b.g, 1) ? *(uint32_t*)Reloc_Slot(b.g, 1) : 0xFFFFFFFF) : ReadU32(b.g + 4));
    }
    HexOut("record0x60[0]", 0x10628B0, 0x60);
    Out("0x10639E0+0x260 (self index) = %d", (int)ReadU32(0x10639E0 + 0x260));
    Out("numLocalClients? 0x10E833C   = %d", (int)ReadU32(0x10E833C));
}

static void DumpAll(const char* why, bool console) {
    AcquireSRWLockExclusive(&s_dumpLock);
    s_console = console;
    Out("---- t6mod_dump #%d (%s) ----", s_dumpNo + 1, why);
    struct { const char* n; uint32_t g; } dv[] = {
        {"onlinegame", t6::dvar_onlinegame}, {"systemlink", t6::dvar_systemlink}, {"cl_ingame", t6::dvar_cl_ingame},
        {"sv_running", t6::dvar_sv_running}, {"splitscreen", t6::dvar_splitscreen}};
    for (auto& d : dv) {
        int v;
        if (DvarRead(d.g, &v)) Out("dvar %-17s = %d", d.n, v);
        else Out("dvar %-17s = <not registered>", d.n);
    }
    Out("g_primaryLocalClient   = %d", (int)ReadU32(t6::g_primaryLocalClient));
    HexOut("g_localClients[0]", t6::g_localClients, 0x18);
    HexOut("g_localClients[1]", t6::g_localClients + 0x18, 0x08);
    HexOut("cl_localClients[0]", t6::cl_localClients, 0x20);
    HexOut("gpad_states[0]", t6::gpad_states, 0x20);
    DumpRuntimeBlocks();
    DumpArrays();
    if (Reloc_Active()) {
        Out("-- relocation (Phase 4) --");
        Out("cl_localClients[0] now at %08X, [1] at %08X", Reloc_Addr(t6::cl_localClients), Reloc_Slot(t6::cl_localClients, 1));
        int hit = Reloc_CheckCanary(true);
        Out("old element 0 canary: %d arrays written to%s", hit, hit > 0 ? " (see t6mod.log)" : hit < 0 ? " (canary off)" : "");
    }
    if (Pads_Count() > 1) {
        Out("-- pads (Phase 5) --");
        char line[160];
        for (int p = 0; p < Pads_Count(); p++) { Pads_Format(p, line, sizeof(line)); Out("%s", line); }
    }
    if (Lc_Max() > 1) {
        Out("-- local clients (Phase 6/7) --");
        char line[200];
        for (int lc = 0; lc < Lc_Max(); lc++) { Lc_Format(lc, line, sizeof(line)); Out("%s", line); }
    }
    s_dumpNo++;
    Out("---- end of dump ----");
    s_console = false;
    ReleaseSRWLockExclusive(&s_dumpLock);
}

static void __cdecl Cmd_T6modDump(void) { DumpAll("console command", true); }

// Deliberate access violation, to check that crash dumps are written.
static void __cdecl Cmd_T6modCrash(void) {
    Out("t6mod_crash: writing to address 0 on purpose");
    *(volatile int*)0 = 0x7E57;
}

// Test: raise the game's own "Server Disconnected" error (Com_Error 0x6C37A0, code 3), as the client does when its
// server sends "disconnect" (0x5479F6). Checks Hook_ComErrorEnter's logging and the error path back to the menu.
static t6::cmd_function_s s_cmdComErr;
static void __cdecl Cmd_T6modComError(void) {
    Out("t6mod_comerror: raising Com_Error 3 EXE_SERVER_DISCONNECTED on purpose");
    { const uint8_t* b = (const uint8_t*)0x006C37A5; Out("t6mod_comerror: bytes at 006C3995: %02X %02X %02X %02X %02X (target %08X)", b[0], b[1], b[2], b[3], b[4], 0x006C37AA + *(int32_t*)(b + 1)); }
    ((void (__cdecl*)(int, const char*))0x006C37A0)(3, "EXE_SERVER_DISCONNECTED");
}

// ---------------- GSC linker: stub unresolved script-function imports ----------------
// Called instead of the resolver 0x7E0DB0 (cdecl, 5 args, returns al). Import entry layout:
// u16 name, u16 namespace, u16 refCount, u8 params, u8 flags, then refCount i32 code offsets.
// On failure, do what the resolver does on success, but with the engine's default stub function
// (the one FUN_007E11E0 links to: "Linking to default stub function instead").
typedef char (__cdecl* ScrLinkImport_t)(int inst, unsigned char* gsc, unsigned short* imp, unsigned char opcode, char isRef);
extern "C" char __cdecl Hook_ScrLinkImport(int inst, unsigned char* gsc, unsigned short* imp, unsigned char opcode, char isRef) {
    if (((ScrLinkImport_t)0x007E0DB0)(inst, gsc, imp, opcode, isRef)) return 1;
    void* stub = *(void**)(inst == 1 ? 0x00CAE938 : 0x00CAE934);
    const char* name = (const char*)gsc + imp[0];
    const char* ns = (const char*)gsc + imp[1];
    const char* script = (const char*)gsc + *(unsigned short*)(gsc + 0x30);
    if (!stub) {
        Log("script link: unresolved %s::%s in %s, and no default stub -> game error", ns, name, script);
        return 0;
    }
    const int32_t* refs = (const int32_t*)(imp + 4);
    for (unsigned i = 0; i < imp[2]; i++) {
        uint32_t ofs;
        if (!isRef) {
            gsc[refs[i]] = opcode;
            gsc[refs[i] + 1] = (unsigned char)imp[3];
            ofs = refs[i] + 5;
        } else {
            ofs = refs[i] + 4;
        }
        *(void**)(gsc + (ofs & ~3u)) = stub;
    }
    Log("script link: unresolved %s::%s (%u params, %u refs) in %s -> default stub %p", ns[0] ? ns : "", name,
        (unsigned)(unsigned char)imp[3], (unsigned)imp[2], script, stub);
    return 1;
}

static t6::cmd_function_s s_cmdDump, s_cmdCrash, s_cmdPads, s_cmdCtx, s_cmdJoin, s_cmdLc, s_cmdShot, s_cmdConnect, s_cmdMenu, s_cmdLua, s_cmdUi, s_cmdLobbyOn, s_cmdLobbyOff, s_cmdLobbyFlow, s_cmdMainMenu, s_cmdSmReset;

extern "C" void __cdecl Hook_CmdInit(void) {
    t6::Cmd_Init();
    memset(&s_cmdDump, 0, sizeof(s_cmdDump));
    memset(&s_cmdCrash, 0, sizeof(s_cmdCrash));
    memset(&s_cmdPads, 0, sizeof(s_cmdPads));
    memset(&s_cmdCtx, 0, sizeof(s_cmdCtx));
    memset(&s_cmdJoin, 0, sizeof(s_cmdJoin));
    memset(&s_cmdLc, 0, sizeof(s_cmdLc));
    memset(&s_cmdShot, 0, sizeof(s_cmdShot));
    memset(&s_cmdConnect, 0, sizeof(s_cmdConnect));
    t6::Cmd_AddCommandInternal("t6mod_dump", Cmd_T6modDump, &s_cmdDump);
    t6::Cmd_AddCommandInternal("t6mod_crash", Cmd_T6modCrash, &s_cmdCrash);
    memset(&s_cmdComErr, 0, sizeof(s_cmdComErr));
    t6::Cmd_AddCommandInternal("t6mod_comerror", Cmd_T6modComError, &s_cmdComErr);
    t6::Cmd_AddCommandInternal("t6mod_pads", Cmd_T6modPads, &s_cmdPads);
    t6::Cmd_AddCommandInternal("t6mod_ctx", Cmd_T6modCtx, &s_cmdCtx);
    t6::Cmd_AddCommandInternal("t6mod_join", Cmd_T6modJoin, &s_cmdJoin);
    t6::Cmd_AddCommandInternal("t6mod_lc", Cmd_T6modLc, &s_cmdLc);
    t6::Cmd_AddCommandInternal("t6mod_shot", Cmd_T6modShot, &s_cmdShot);
    t6::Cmd_AddCommandInternal("t6mod_connect", Cmd_T6modConnect, &s_cmdConnect);
    memset(&s_cmdMenu, 0, sizeof(s_cmdMenu));
    t6::Cmd_AddCommandInternal("t6mod_menu", Cmd_T6modMenu, &s_cmdMenu);
    memset(&s_cmdLua, 0, sizeof(s_cmdLua));
    t6::Cmd_AddCommandInternal("t6mod_lua", Cmd_T6modLua, &s_cmdLua);
    memset(&s_cmdUi, 0, sizeof(s_cmdUi));
    t6::Cmd_AddCommandInternal("t6mod_ui", Cmd_T6modUi, &s_cmdUi);
    memset(&s_cmdLobbyOn, 0, sizeof(s_cmdLobbyOn));
    t6::Cmd_AddCommandInternal("t6mod_lobbyui_on", Cmd_T6modLobbyUiOn, &s_cmdLobbyOn);
    memset(&s_cmdLobbyOff, 0, sizeof(s_cmdLobbyOff));
    t6::Cmd_AddCommandInternal("t6mod_lobbyui_off", Cmd_T6modLobbyUiOff, &s_cmdLobbyOff);
    memset(&s_cmdLobbyFlow, 0, sizeof(s_cmdLobbyFlow));
    t6::Cmd_AddCommandInternal("t6mod_lobbyui_flow", Cmd_T6modLobbyUiFlow, &s_cmdLobbyFlow);
    memset(&s_cmdMainMenu, 0, sizeof(s_cmdMainMenu));
    t6::Cmd_AddCommandInternal("t6mod_mainmenu_on", Cmd_T6modMainMenuOn, &s_cmdMainMenu);
    memset(&s_cmdSmReset, 0, sizeof(s_cmdSmReset));
    t6::Cmd_AddCommandInternal("t6mod_smlight_reset", Cmd_T6modSmLightReset, &s_cmdSmReset);
    Log("Cmd_Init hook: registered t6mod_dump, t6mod_crash, t6mod_pads, t6mod_ctx, t6mod_join, t6mod_lc, t6mod_shot");
}
