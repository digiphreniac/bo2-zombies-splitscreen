#pragma once
// Addresses in t6zm.exe (build with .text FNV-1a64 T6_TEXT_FNV1A64). Names/evidence: data/t6zm_symbols.json.
#include <stdint.h>

namespace t6 {
// cmd system
struct cmd_function_s {              // 0x14 bytes (static nodes at 0x24805F0 - n*0x14)
    cmd_function_s* next;            // +0x00
    const char* name;                // +0x04
    const char* autoCompleteDir;     // +0x08 (unverified)
    const char* autoCompleteExt;     // +0x0C (unverified)
    void (__cdecl* function)(void);  // +0x10
};
typedef void (__cdecl* Cmd_AddCommandInternal_t)(const char* name, void (__cdecl* fn)(void), cmd_function_s* node);
static const Cmd_AddCommandInternal_t Cmd_AddCommandInternal = (Cmd_AddCommandInternal_t)0x006BC4B0;
typedef void (__cdecl* Cmd_Init_t)(void);
static const Cmd_Init_t Cmd_Init = (Cmd_Init_t)0x006BD6B0;
typedef void (__cdecl* Com_Printf_t)(int channel, const char* fmt, ...);
static const Com_Printf_t Com_Printf = (Com_Printf_t)0x006C33C0;
// Cbuf_AddText(localClientNum, text): takes the CBUF critical section (0x33) itself, so any thread may call it.
typedef void (__cdecl* Cbuf_AddText_t)(int localClientNum, const char* text);
static const Cbuf_AddText_t Cbuf_AddText = (Cbuf_AddText_t)0x006BBC50;

// dvars: dvar_t* stored in these globals once registered. type at +0x10 (1 = bool), value at +0x18.
static const uint32_t DVAR_TYPE_OFS = 0x10, DVAR_VALUE_OFS = 0x18, DVAR_TYPE_BOOL = 1;
static const uint32_t dvar_onlinegame = 0x02502BD4;
static const uint32_t dvar_systemlink = 0x010E3C24;
static const uint32_t dvar_cl_ingame = 0x010E7E0C;
static const uint32_t dvar_sv_running = 0x02482A48;
static const uint32_t dvar_splitscreen = 0x010E832C;

// per-local-client data (Phase 1)
static const uint32_t g_primaryLocalClient = 0x00C9025C;   // int, -1 = none
static const uint32_t g_localClients = 0x024806F0;         // 0x18-byte entries, table ends 0x2480710
static const uint32_t cl_localClients = 0x010E7E10;        // stride 0x458
static const uint32_t cgArray = 0x0105F75C;                // cg_t* (n x 0x87700)
static const uint32_t cgsArray = 0x0105F738;               // cgs_t* (n x 0x5C60)
static const uint32_t gpad_states = 0x02A88518;            // stride 0x7C
}
