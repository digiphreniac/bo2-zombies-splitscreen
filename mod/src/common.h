#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

// ---- log.cpp ----
void Log_Init(const char* dir);
void Log(const char* fmt, ...);
void Log_Hex(const char* label, const void* p, size_t n);

// ---- config.cpp ----  (t6mod.ini next to the exe, section [t6mod])
struct Config {
    char dir[MAX_PATH];        // folder of the game exe, with trailing backslash
    int enabled;               // 0 = do nothing at all (proxy only)
    int allowUnknownBuild;     // 1 = patch even if the .text hash differs (dangerous)
    int minidumps;             // write t6mod_crash_*.dmp on unhandled exceptions
    int crashExit;             // 1 = terminate right after the dump instead of running the game's own filter
    int guardAction;           // 0 = log, 1 = exit the game when online play is detected
    int guardIntervalMs;
    int conChannel;            // Com_Printf channel for mod output
    int autoDump;              // number of automatic dumps once in a match (0 = off)
    int autoDumpDelayMs;       // first automatic dump this long after cl_ingame becomes 1
    int autoDumpIntervalMs;    // gap between automatic dumps
    char launchCmd[512];       // console command queued once at the main menu (test launches); empty = off
    int launchDelayMs;         // how long after start to queue it
};
extern Config g_cfg;
void Config_Load();
int Config_Feature(const char* feature, int def);
int Config_Int(const char* key, int def);

// ---- reloc.cpp ---- (Phase 4: per-player arrays moved to new memory)
bool Reloc_Apply();                          // at takeover, before any game code; false = nothing moved
bool Reloc_Active();
uint32_t Reloc_Addr(uint32_t a);             // where a .data address of element 0 lives now
uint32_t Reloc_Slot(uint32_t a, int slot);   // same field in element `slot` (0 if that slot does not exist)
int Reloc_CheckCanary(bool logAll);          // -1 = off; else number of old arrays written to
int Reloc_Slots();
int Reloc_EndSlots();                        // elements a relocated loop-end compare now covers
int Reloc_ArrayCount();
bool Reloc_Repoint(const uint32_t* delta);   // per array: element the code sees as element 0 (Phase 6)
uint32_t Reloc_Delta(int k);
bool Reloc_ArrayInfo(int k, uint32_t* oldBase, uint32_t* size, uint32_t* span, const char** kind, const char** name,
                     uint32_t* newBase);

// ---- lc.cpp ---- (Phase 6: max local clients and the client context switch)
void Lc_Init();                              // after Reloc_Apply: raise the one-byte limits (feature lc)
int Lc_Max();                                // 1 unless feature lc is on
bool Ctx_Set(int lc);                        // code sees client lc (and its controller) as client 0; Ctx_Set(0) undoes it
int Ctx_Current();                           // client the code sees as client 0 now
int Ctx_PadSlot();                           // the controller slot the code sees as pad 0 now (0 outside a context)
bool Lc_Connected(int lc);                  // client lc (1-3) joined and in the game
uint32_t Lc_Block0(int i);                  // block i (0 = cg) of client 0, whatever the context
void __cdecl Cmd_T6modCtx(void);
int Lc_Format(int lc, char* out, int n);
bool Lc_Join(int lc, int controller);       // Phase 7: client lc becomes active with that controller
void __cdecl Cmd_T6modJoin(void);
void __cdecl Cmd_T6modLc(void);
bool Lc_Connect(int lc);
extern volatile uint32_t g_mainFrames;   // Com_Frame count (cl_frame_hook), for the hang detector
extern DWORD g_mainTid;                    // Phase 7: connect client lc to the local server (in a match)
// Phase 7: frontend data of the last per-view submission (Hook_ViewportEnd, main thread) that the render
// thread has not finished yet (cleared in Hook_Rb2D once that submission's 3D view is drawn). 0 = none.
extern volatile uint32_t g_viewPendingFd;
extern volatile DWORD g_lastComErrorTick;     // last Com_Error (0 = none), for relaunch retries
extern volatile LONG g_lobbyStart;               // lc.cpp: START pressed in the lobby (launch_on_start)
extern volatile int g_lobbyReady;                // runtime.cpp: launch waits for START at the menu
void __cdecl Cmd_T6modConnect(void);
void __cdecl Cmd_T6modMenu(void);
void __cdecl Cmd_T6modLua(void);
void __cdecl Cmd_T6modUi(void);
void __cdecl Cmd_T6modLobbyUiOn(void);
void __cdecl Cmd_T6modLobbyUiOff(void);
void __cdecl Cmd_T6modLobbyUiFlow(void);
void __cdecl Cmd_T6modMainMenuOn(void);
void __cdecl Cmd_T6modSmLightReset(void);
bool Lua_Run(const char* code, size_t len, const char* chunk);

// ---- scripts.cpp ---- (Phase 7: script asset overrides and dump)
void Scripts_Init();
int Scripts_Served();

// ---- shot.cpp ----
bool Shot_Take(const char* tag, char* pathOut, int n);
void __cdecl Cmd_T6modShot(void);

// ---- pads.cpp ---- (Phase 5: poll pads 1..pad_count-1 into the relocated gpad_states slots)
void Pads_Init();                            // after Reloc_Apply
void Pads_StartOverlay();
int Pads_Count();
bool Pads_Connected(int pad);                // pads 1-3 (polled by the mod); pad 0 is the game's
unsigned Pads_Buttons(int pad);              // XInput button bits of the last poll
int Pads_Format(int pad, char* out, int n);
void __cdecl Cmd_T6modPads(void);

// ---- mem.cpp ----
bool Mem_Readable(const void* p, size_t n);
bool Mem_Write(uint32_t addr, const void* src, size_t n);
uint64_t Fnv1a64(const void* p, size_t n);

// ---- crash.cpp ----
void Crash_Install();          // our filter + IAT hook on SetUnhandledExceptionFilter

// ---- guard.cpp ----
void Guard_Start();

// ---- iat.cpp ----
// Replace the exe's import slot for dll!func. Returns the previous pointer (nullptr if not found).
void* Iat_Hook(const char* dll, const char* func, void* hook, void*** slotOut);
void Iat_Restore(void** slot, void* orig);
bool Iat_Set(void** slot, void* value);
void Light_SlaveAdd(uint32_t entref, int lc);   // lc.cpp: makelightslave on player lc's light
void ClDvar_ClientWrite(uint32_t dvar);           // lc.cpp: client-script dvars, one value per player
void ClDvar_ServerWrote(uint32_t dvar);
bool ClDvar_Get(uint32_t dvar, int lc, void* out16);
