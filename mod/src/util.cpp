// Logging, config, memory helpers, IAT hooking.
#include "common.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

// ---------------- log ----------------
static CRITICAL_SECTION s_logCs;
static HANDLE s_logFile = INVALID_HANDLE_VALUE;

void Log_Init(const char* dir) {
    InitializeCriticalSection(&s_logCs);
    char path[MAX_PATH];
    _snprintf(path, sizeof(path), "%st6mod.log", dir);
    path[MAX_PATH - 1] = 0;
    s_logFile = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void Log(const char* fmt, ...) {
    char buf[2048];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = _snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d [%5lu] ", t.wHour, t.wMinute, t.wSecond,
                      t.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    int m = _vsnprintf(buf + n, sizeof(buf) - n - 3, fmt, ap);
    va_end(ap);
    if (m < 0) m = (int)strlen(buf + n);
    n += m;
    buf[n++] = '\r';
    buf[n++] = '\n';
    buf[n] = 0;
    OutputDebugStringA(buf);
    if (s_logFile == INVALID_HANDLE_VALUE) return;
    EnterCriticalSection(&s_logCs);
    DWORD w;
    WriteFile(s_logFile, buf, (DWORD)n, &w, nullptr);
    FlushFileBuffers(s_logFile);
    LeaveCriticalSection(&s_logCs);
}

void Log_Hex(const char* label, const void* p, size_t n) {
    char line[3 * 64 + 1];
    size_t k = 0;
    const unsigned char* b = (const unsigned char*)p;
    if (!Mem_Readable(p, n)) { Log("%s @%p: <unreadable>", label, p); return; }
    for (size_t i = 0; i < n && k + 4 < sizeof(line); i++) k += _snprintf(line + k, sizeof(line) - k, "%02X ", b[i]);
    line[k] = 0;
    Log("%s @%p: %s", label, p, line);
}

// ---------------- config ----------------
Config g_cfg;

static char s_ini[MAX_PATH];

void Config_Load() {
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    char* slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    strncpy(g_cfg.dir, exe, MAX_PATH);
    _snprintf(s_ini, sizeof(s_ini), "%st6mod.ini", g_cfg.dir);
    g_cfg.enabled = GetPrivateProfileIntA("t6mod", "enabled", 1, s_ini);
    g_cfg.allowUnknownBuild = GetPrivateProfileIntA("t6mod", "allow_unknown_build", 0, s_ini);
    g_cfg.minidumps = GetPrivateProfileIntA("t6mod", "minidumps", 1, s_ini);
    g_cfg.crashExit = GetPrivateProfileIntA("t6mod", "crash_exit", 1, s_ini);
    g_cfg.guardIntervalMs = GetPrivateProfileIntA("t6mod", "guard_interval_ms", 2000, s_ini);
    g_cfg.conChannel = GetPrivateProfileIntA("t6mod", "console_channel", 0, s_ini);
    g_cfg.autoDump = GetPrivateProfileIntA("t6mod", "auto_dump", 3, s_ini);
    g_cfg.autoDumpDelayMs = GetPrivateProfileIntA("t6mod", "auto_dump_delay_ms", 20000, s_ini);
    g_cfg.autoDumpIntervalMs = GetPrivateProfileIntA("t6mod", "auto_dump_interval_ms", 30000, s_ini);
    GetPrivateProfileStringA("t6mod", "launch_cmd", "", g_cfg.launchCmd, sizeof(g_cfg.launchCmd), s_ini);
    g_cfg.launchDelayMs = GetPrivateProfileIntA("t6mod", "launch_delay_ms", 25000, s_ini);
    char act[32];
    GetPrivateProfileStringA("t6mod", "guard_action", "log", act, sizeof(act), s_ini);
    g_cfg.guardAction = (_stricmp(act, "exit") == 0) ? 1 : 0;
}

int Config_Feature(const char* feature, int def) {
    char key[96];
    _snprintf(key, sizeof(key), "feature_%s", feature);
    key[sizeof(key) - 1] = 0;
    return GetPrivateProfileIntA("t6mod", key, def, s_ini);
}

int Config_Int(const char* key, int def) { return GetPrivateProfileIntA("t6mod", key, def, s_ini); }

// ---------------- memory ----------------
bool Mem_Readable(const void* p, size_t n) {
    uintptr_t a = (uintptr_t)p, end = a + n;
    if (!p || end < a) return false;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
        DWORD pr = mbi.Protect & 0xFF;
        if (pr == PAGE_NOACCESS || pr == PAGE_EXECUTE || (mbi.Protect & PAGE_GUARD)) return false;
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

bool Mem_Write(uint32_t addr, const void* src, size_t n) {
    DWORD old;
    if (!VirtualProtect((void*)addr, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)addr, src, n);
    DWORD tmp;
    VirtualProtect((void*)addr, n, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), (void*)addr, n);
    return true;
}

uint64_t Fnv1a64(const void* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    const unsigned char* b = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

// ---------------- IAT ----------------
// Write one import slot and check that the value is really there. Import slots are data, so if the page cannot be
// made writable and executable at once (some Linux setups under Proton refuse that), plain read/write is enough.
bool Iat_Set(void** slot, void* value) {
    DWORD old, tmp;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old) &&
        !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    return *slot == value;
}

void* Iat_Hook(const char* dll, const char* func, void* hook, void*** slotOut) {
    unsigned char* base = (unsigned char*)GetModuleHandleA(nullptr);
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS32* nt = (IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; d++) {
        if (_stricmp((const char*)(base + d->Name), dll) != 0) continue;
        IMAGE_THUNK_DATA32* names = (IMAGE_THUNK_DATA32*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA32* slots = (IMAGE_THUNK_DATA32*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, func) != 0) continue;
            void** slot = (void**)&slots->u1.Function;
            void* orig = *slot;
            if (!Iat_Set(slot, hook)) {
                Log("import slot %p for %s could not be written (error %lu)", (void*)slot, func, GetLastError());
                return nullptr;
            }
            if (slotOut) *slotOut = slot;
            return orig;
        }
    }
    return nullptr;
}

void Iat_Restore(void** slot, void* orig) {
    if (slot && orig) Iat_Set(slot, orig);
}
