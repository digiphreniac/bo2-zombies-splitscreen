#pragma once
#include <stdint.h>

// One entry of the declarative patch table (generated into patches_gen.h).
// kind "bytes": neu != nullptr, write neu[0..len).
// kind "call":  neu == nullptr, rewrite the E8 rel32 at addr to call hook (orig = original target).
// kind "splice": neu != nullptr and hook != nullptr: write neu, whose bytes at callAt are E8 + rel32 to fill
//                in with hook (replaces an indirect call or inline code with a call into the DLL).
struct Patch {
    const char* name;
    const char* feature;
    uint32_t addr;
    uint32_t len;
    const unsigned char* old;
    const unsigned char* neu;
    uint32_t orig;
    void* hook;
    const char* hookName;
    uint32_t callAt;
};

// Applies every patch whose feature is enabled, all or nothing. Returns number applied, -1 on refusal.
int Patches_ApplyAll();
bool Patches_FeatureEnabled(const char* feature);
