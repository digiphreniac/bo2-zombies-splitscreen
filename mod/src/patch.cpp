// Declarative patch engine: verify every enabled patch first, then apply all of them or none.
#include "common.h"
#include "patches_gen.h"
#include <string.h>

bool Patches_FeatureEnabled(const char* feature) {
    // selftest and commands are harmless and on by default; everything else must be enabled in t6mod.ini
    int def = (!strcmp(feature, "selftest") || !strcmp(feature, "commands")) ? 1 : 0;
    return Config_Feature(feature, def) != 0;
}

static void CallBytes(const Patch& p, unsigned char out[5]) {
    if (p.old[0] == 0x68) {   // kind push: push the hook's address instead of orig
        uint32_t abs = (uint32_t)(uintptr_t)p.hook;
        out[0] = 0x68;
        memcpy(out + 1, &abs, 4);
        return;
    }
    int32_t rel = (int32_t)((uint32_t)(uintptr_t)p.hook - (p.addr + 5));
    out[0] = p.old[0];   // E8 call or E9 jmp (tail call), as in the original
    memcpy(out + 1, &rel, 4);
}

int Patches_ApplyAll() {
    bool on[256] = {};
    int bad = 0, want = 0;
    for (int i = 0; i < g_patchCount && i < 256; i++) {
        const Patch& p = g_patches[i];
        on[i] = Patches_FeatureEnabled(p.feature);
        if (!on[i]) { Log("patch %-20s feature '%s' disabled, skipped", p.name, p.feature); continue; }
        want++;
        if (!Mem_Readable((void*)p.addr, p.len) || memcmp((void*)p.addr, p.old, p.len) != 0) {
            Log("patch %-20s VERIFY FAILED at %08X", p.name, p.addr);
            Log_Hex("  expected", p.old, p.len);
            Log_Hex("  found   ", (void*)p.addr, p.len);
            bad++;
        }
    }
    if (bad) {
        Log("%d of %d patches failed verification: applying NONE", bad, want);
        return -1;
    }
    int applied = 0;
    for (int i = 0; i < g_patchCount && i < 256; i++) {
        if (!on[i]) continue;
        const Patch& p = g_patches[i];
        unsigned char buf[64];
        const unsigned char* src = p.neu;
        if (!src) { CallBytes(p, buf); src = buf; }
        else if (p.hook) {   // splice
            if (p.len > sizeof(buf) || p.callAt + 5 > p.len) { Log("patch %-20s bad splice", p.name); continue; }
            memcpy(buf, p.neu, p.len);
            int32_t rel = (int32_t)((uint32_t)(uintptr_t)p.hook - (p.addr + p.callAt + 5));
            buf[p.callAt] = 0xE8;
            memcpy(buf + p.callAt + 1, &rel, 4);
            src = buf;
        }
        if (!Mem_Write(p.addr, src, p.len)) {
            Log("patch %-20s WRITE FAILED at %08X (err %lu)", p.name, p.addr, GetLastError());
            continue;
        }
        applied++;
        if (p.neu && p.hook) Log("patch %-20s applied at %08X (%u bytes, call %s at +%u) [%s]", p.name, p.addr, p.len, p.hookName, p.callAt, p.feature);
        else if (p.neu) Log("patch %-20s applied at %08X (%u bytes) [%s]", p.name, p.addr, p.len, p.feature);
        else Log("patch %-20s applied at %08X: %s %08X -> %s (%p) [%s]", p.name, p.addr, p.old[0] == 0xE9 ? "jmp" : p.old[0] == 0x68 ? "push" : "call", p.orig, p.hookName, p.hook, p.feature);
    }
    Log("patches: %d applied of %d enabled (%d in table)", applied, want, g_patchCount);
    return applied;
}
