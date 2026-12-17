// Screenshots of the game window for unattended test runs (t6mod_shot, and shot_interval_ms while in a match).
// PrintWindow(PW_RENDERFULLCONTENT) captures the D3D window; GDI+ writes a PNG to <gamedir>\t6mod_shots\.
#include "common.h"
#include "game.h"
#include <stdio.h>
#include <objidl.h>
#include <gdiplus.h>

namespace {
HWND s_wnd = nullptr;

BOOL CALLBACK FindWnd(HWND h, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
    char cls[64];
    GetClassNameA(h, cls, sizeof(cls));
    if (!strncmp(cls, "t6mod", 5)) return TRUE;   // our own overlay window
    RECT r;
    GetClientRect(h, &r);
    if (r.right - r.left < 320) return TRUE;
    s_wnd = h;
    return FALSE;
}

bool PngClsid(CLSID* out) {
    UINT n = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&n, &size);
    if (!size) return false;
    Gdiplus::ImageCodecInfo* info = (Gdiplus::ImageCodecInfo*)malloc(size);
    Gdiplus::GetImageEncoders(n, size, info);
    bool ok = false;
    for (UINT i = 0; i < n; i++)
        if (!wcscmp(info[i].MimeType, L"image/png")) { *out = info[i].Clsid; ok = true; break; }
    free(info);
    return ok;
}
}  // namespace

// test runs: match_cmd "!key <vk>" posts a key press (down + up) to the game window, e.g. !key 27 = Esc
void Shot_PostKey(int vk) {
    s_wnd = nullptr;
    EnumWindows(FindWnd, 0);
    if (!s_wnd) { Log("key: no game window"); return; }
    UINT sc = MapVirtualKeyA(vk, 0);
    PostMessageA(s_wnd, WM_KEYDOWN, vk, 1 | (sc << 16));
    Sleep(80);
    PostMessageA(s_wnd, WM_KEYUP, vk, 1 | (sc << 16) | 0xC0000000u);
    Log("key: posted vk %d", vk);
}

// test runs: match_cmd "!mouse x y" moves the mouse over the game window (client pixels) in 10 steps from the
// window's centre to (x, y): cursor position plus WM_MOUSEMOVE, as a player moving the mouse
void Shot_PostMouse(int x, int y) {
    s_wnd = nullptr;
    EnumWindows(FindWnd, 0);
    if (!s_wnd) { Log("mouse: no game window"); return; }
    RECT rc; GetClientRect(s_wnd, &rc);
    int cx = rc.right / 2, cy = rc.bottom / 2;
    for (int i = 1; i <= 10; i++) {
        POINT pt = {cx + (x - cx) * i / 10, cy + (y - cy) * i / 10};
        POINT sp = pt; ClientToScreen(s_wnd, &sp);
        SetCursorPos(sp.x, sp.y);
        PostMessageA(s_wnd, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x, pt.y));
        Sleep(30);
    }
    Log("mouse: moved to %d %d", x, y);
}

bool Shot_Take(const char* tag, char* pathOut, int n) {
    static ULONG_PTR token = 0;
    if (!token) {
        Gdiplus::GdiplusStartupInput in;
        if (Gdiplus::GdiplusStartup(&token, &in, nullptr) != Gdiplus::Ok) return false;
    }
    s_wnd = nullptr;
    EnumWindows(FindWnd, 0);
    if (!s_wnd) { Log("shot: no game window"); return false; }
    RECT r;
    GetClientRect(s_wnd, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC wdc = GetDC(s_wnd);
    HDC mdc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, w, h);
    HGDIOBJ old = SelectObject(mdc, bmp);
    BOOL ok = PrintWindow(s_wnd, mdc, 3 /* PW_CLIENTONLY | PW_RENDERFULLCONTENT */);
    SelectObject(mdc, old);
    char dir[MAX_PATH], path[MAX_PATH];
    _snprintf(dir, sizeof(dir), "%st6mod_shots", g_cfg.dir);
    CreateDirectoryA(dir, nullptr);
    SYSTEMTIME st;
    GetLocalTime(&st);
    _snprintf(path, sizeof(path), "%s%c%02d%02d%02d_%s.png", dir, 0x5C, st.wHour, st.wMinute, st.wSecond, tag ? tag : "shot");
    bool saved = false;
    if (ok) {
        Gdiplus::Bitmap* b = Gdiplus::Bitmap::FromHBITMAP(bmp, nullptr);
        CLSID png;
        wchar_t wpath[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, MAX_PATH);
        if (b && PngClsid(&png)) saved = b->Save(wpath, &png, nullptr) == Gdiplus::Ok;
        delete b;
    }
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(s_wnd, wdc);
    Log("shot: %s %dx%d -> %s", saved ? "saved" : "FAILED", w, h, path);
    if (pathOut) { strncpy(pathOut, path, n - 1); pathOut[n - 1] = 0; }
    return saved;
}

void Shot_RequestBackbuffer(void);
void __cdecl Cmd_T6modShot(void) {
    if (Config_Int("shot_backbuffer", 1)) Shot_RequestBackbuffer();
    else Shot_Take("cmd", nullptr, 0);
}

// ---- Backbuffer capture just before IDXGISwapChain::Present (patch present_hook) ----
// t6mod_shot asks for one; the next Present copies the backbuffer to a staging texture and saves a PNG.
// Unlike PrintWindow this sees exactly the frame that is shown.
#include <d3d11.h>
static volatile LONG s_bbPending = 0;
void Shot_RequestBackbuffer(void) { InterlockedExchange(&s_bbPending, 1); }

bool Shot_Pending(void) { return s_bbPending != 0; }

// saves a texture as <dir>t6mod_shots\<prefix>NNN.png (prefix "bb": the backbuffer at Present)
void Shot_SaveTexture(ID3D11Texture2D* bb, const char* prefix) {
    static int seq = 0;
    ID3D11Device* dev = nullptr;
    bb->GetDevice(&dev);
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    ID3D11Texture2D* src = bb;
    ID3D11Texture2D* resolved = nullptr;
    if (d.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC r = d;
        r.SampleDesc.Count = 1; r.SampleDesc.Quality = 0; r.BindFlags = 0; r.MiscFlags = 0;
        if (SUCCEEDED(dev->CreateTexture2D(&r, nullptr, &resolved))) {
            ctx->ResolveSubresource(resolved, 0, bb, 0, d.Format);
            src = resolved;
        }
    }
    D3D11_TEXTURE2D_DESC s = d;
    s.SampleDesc.Count = 1; s.SampleDesc.Quality = 0; s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0; s.MipLevels = 1; s.ArraySize = 1;
    ID3D11Texture2D* st = nullptr;
    bool saved = false;
    char path[MAX_PATH];
    path[0] = 0;
    if (SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &st))) {
        ctx->CopyResource(st, src);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            int w = d.Width, h = d.Height;
            unsigned char* px = (unsigned char*)malloc((size_t)w * h * 4);
            bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            for (int y = 0; y < h; y++) {
                const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                unsigned char* o = px + (size_t)y * w * 4;
                for (int x = 0; x < w; x++) {
                    o[4 * x + 0] = row[4 * x + (rgba ? 2 : 0)];
                    o[4 * x + 1] = row[4 * x + 1];
                    o[4 * x + 2] = row[4 * x + (rgba ? 0 : 2)];
                    o[4 * x + 3] = 255;
                }
            }
            ctx->Unmap(st, 0);
            static ULONG_PTR token = 0;
            if (!token) { Gdiplus::GdiplusStartupInput in; Gdiplus::GdiplusStartup(&token, &in, nullptr); }
            char dir[MAX_PATH];
            _snprintf(dir, sizeof(dir), "%st6mod_shots", g_cfg.dir);
            CreateDirectoryA(dir, nullptr);
            _snprintf(path, sizeof(path), "%s%c%s%03d.png", dir, 0x5C, prefix, seq++);
            Gdiplus::Bitmap b(w, h, w * 4, PixelFormat32bppRGB, px);
            CLSID png;
            wchar_t wpath[MAX_PATH];
            MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, MAX_PATH);
            if (PngClsid(&png)) saved = b.Save(wpath, &png, nullptr) == Gdiplus::Ok;
            free(px);
        }
        st->Release();
    }
    Log("bbshot: %s %ux%u fmt %d samples %u -> %s", saved ? "saved" : "FAILED", d.Width, d.Height, (int)d.Format,
        d.SampleDesc.Count, path);
    if (resolved) resolved->Release();
    ctx->Release();
    dev->Release();
}

static void SaveBackbuffer(IDXGISwapChain* sc) {
    static const GUID kTex2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, kTex2D, (void**)&bb)) || !bb) { Log("bbshot: GetBuffer failed"); return; }
    Shot_SaveTexture(bb, "bb");
    bb->Release();
}

// ---- Recording (rec_fps > 0): raw frames for tools/rawtomp4 ----
// While g_recOn (set by the runtime thread in a match), every 1000/rec_fps ms the backbuffer is copied to one of
// two staging textures and the previous copy is read back (one capture behind, so the GPU is not stalled).
// File: t6mod_shots\rec.raw, frames of {'T6RF', width, height, tick ms} + width*height BGRA.
volatile LONG g_recOn = 0;
static void RecFrame(IDXGISwapChain* sc) {
    static int fps = -1;
    static DWORD last = 0;
    static ID3D11Texture2D* stage[2] = {};
    static int cur = 0, have = 0;
    static DWORD stamp[2];
    static FILE* f = nullptr;
    static unsigned char* row = nullptr;
    static UINT W = 0, H = 0;
    static bool rgba = false;
    if (fps < 0) fps = Config_Int("rec_fps", 0);
    if (fps <= 0) return;
    if (!g_recOn) { if (have && f) fflush(f); have = 0; return; }
    DWORD now = GetTickCount();
    if (have && now - last < 1000u / (DWORD)fps) return;
    static const GUID kTex2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, kTex2D, (void**)&bb)) || !bb) return;
    ID3D11Device* dev = nullptr;
    bb->GetDevice(&dev);
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    if (!stage[0]) {
        W = d.Width; H = d.Height;
        rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        D3D11_TEXTURE2D_DESC s = d;
        s.SampleDesc.Count = 1; s.SampleDesc.Quality = 0; s.Usage = D3D11_USAGE_STAGING;
        s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0; s.MipLevels = 1; s.ArraySize = 1;
        for (int i = 0; i < 2; i++) dev->CreateTexture2D(&s, nullptr, &stage[i]);
        char path[MAX_PATH];
        _snprintf(path, sizeof(path), "%st6mod_shots", g_cfg.dir);
        CreateDirectoryA(path, nullptr);
        _snprintf(path, sizeof(path), "%st6mod_shots%crec.raw", g_cfg.dir, 0x5C);
        f = fopen(path, "wb");
        if (f) setvbuf(f, nullptr, _IOFBF, 1 << 22);
        row = (unsigned char*)malloc((size_t)W * 4);
        Log("rec: %ux%u fmt %d samples %u at %d fps -> %s (%s)", W, H, (int)d.Format, d.SampleDesc.Count, fps, path,
            f && stage[0] && stage[1] ? "ok" : "FAILED");
    }
    if (f && stage[0] && stage[1] && d.Width == W && d.Height == H && d.SampleDesc.Count == 1) {
        ctx->CopyResource(stage[cur], bb);
        stamp[cur] = now;
        int prev = cur ^ 1;
        D3D11_MAPPED_SUBRESOURCE m;
        if (have && SUCCEEDED(ctx->Map(stage[prev], 0, D3D11_MAP_READ, 0, &m))) {
            uint32_t hdr[4] = {0x46523654u, W, H, stamp[prev]};
            fwrite(hdr, sizeof(hdr), 1, f);
            for (UINT y = 0; y < H; y++) {
                const unsigned char* r = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
                if (rgba) {
                    for (UINT x = 0; x < W; x++) {
                        row[4 * x] = r[4 * x + 2]; row[4 * x + 1] = r[4 * x + 1]; row[4 * x + 2] = r[4 * x]; row[4 * x + 3] = 255;
                    }
                    fwrite(row, (size_t)W * 4, 1, f);
                } else fwrite(r, (size_t)W * 4, 1, f);
            }
            ctx->Unmap(stage[prev], 0);
        }
        cur = prev;
        have = 1;
        last = now;
    }
    ctx->Release();
    dev->Release();
    bb->Release();
}

// perf_log (default 1): the time between frames. Every 10 s in which a frame took over 50 ms, one log line:
// frame count and average, the worst frame, how many were slow, and how long the mod's context switches waited
// for the renderer. 2 = a line every 10 s, 0 = off. (Loading a map gives long frames too.)
extern uint64_t g_perfCtxWaitTicks;
extern unsigned g_perfCtxTimeouts;
static void PerfTick() {
    static int mode = -1;
    if (mode < 0) mode = Config_Int("perf_log", 1);
    if (!mode) return;
    static LARGE_INTEGER freq, last;
    static int n, over50, over100;
    static double worst, sum;
    static DWORD t0;
    static uint64_t waitAt; static unsigned toAt;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); last = now; t0 = GetTickCount(); return; }
    double ms = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
    last = now;
    n++; sum += ms;
    if (ms > worst) worst = ms;
    if (ms > 50) over50++;
    if (ms > 100) over100++;
    if (GetTickCount() - t0 < 10000) return;
    if (mode == 2 || over50)
        Log("perf: %d frames in 10 s (average %.1f ms), worst %.0f ms, %d over 50 ms, %d over 100 ms; waited for the renderer %.0f ms, %u timeout(s)",
            n, n ? sum / n : 0.0, worst, over50, over100,
            (double)(g_perfCtxWaitTicks - waitAt) * 1000.0 / (double)freq.QuadPart, g_perfCtxTimeouts - toAt);
    n = over50 = over100 = 0; worst = sum = 0; t0 = GetTickCount();
    waitAt = g_perfCtxWaitTicks; toAt = g_perfCtxTimeouts;
}

extern "C" HRESULT __cdecl PresentC(IDXGISwapChain* sc, UINT sync, UINT flags) {
    PerfTick();
    if (s_bbPending && InterlockedExchange(&s_bbPending, 0)) SaveBackbuffer(sc);
    RecFrame(sc);
    return sc->Present(sync, flags);
}
extern "C" __attribute__((naked)) void Hook_Present(void) {
    __asm__ volatile("pushl 12(%esp)\n\tpushl 12(%esp)\n\tpushl 12(%esp)\n\t"
                     "call _PresentC\n\taddl $12, %esp\n\tret $12");
}

// ---- diagnosis (mlight_log=2): compare the model lighting atlas on the GPU with the CPU staging copy ----
// The atlas SRV is *(*0x3954E1C), a 3D texture; the CPU copy is 0x3954E5C, uploaded whole (0x3954E74 dwords).
// Compares every row (assumes 4-byte texels, CPU rows packed). Returns the number of differing rows; out lists the
// first few as z/y:x (x = first differing texel).
int MlGpuCompare(const uint16_t* slots, int n, char* out, int outsz) {
    (void)slots; (void)n;
    out[0] = 0;
    ID3D11DeviceContext* ctx = *(ID3D11DeviceContext**)0x034CC788;
    uint32_t pv = *(uint32_t*)0x03954E1C;
    const uint8_t* cpu = *(const uint8_t* const*)0x03954E5C;
    uint32_t total = *(uint32_t*)0x03954E74 * 4;
    if (!ctx || !pv || !*(uint32_t*)pv || !cpu || !total) return -1;
    ID3D11View* view = *(ID3D11View**)pv;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (!res) return -2;
    D3D11_RESOURCE_DIMENSION dim; res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE3D) { res->Release(); return -3; }
    ID3D11Texture3D* tex = (ID3D11Texture3D*)res;
    static ID3D11Texture3D* st = nullptr;
    D3D11_TEXTURE3D_DESC d; tex->GetDesc(&d);
    static bool logged = false;
    if (!logged) { logged = true; Log("mlgpu: atlas %ux%ux%u fmt %u mips %u, cpu bytes %u", d.Width, d.Height, d.Depth, d.Format, d.MipLevels, total); }
    if (!st) {
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        D3D11_TEXTURE3D_DESC s = d;
        s.Usage = D3D11_USAGE_STAGING; s.BindFlags = 0; s.CPUAccessFlags = D3D11_CPU_ACCESS_READ; s.MiscFlags = 0;
        if (dev) { dev->CreateTexture3D(&s, nullptr, &st); dev->Release(); }
        if (!st) { res->Release(); return -4; }
    }
    ctx->CopyResource(st, tex);
    res->Release();
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) return -5;
    uint32_t rowb = d.Width * 4;
    int bad = 0, o = 0;
    for (uint32_t z = 0; z < d.Depth; z++)
        for (uint32_t y = 0; y < d.Height; y++) {
            size_t co = ((size_t)z * d.Height + y) * rowb;
            if (co + rowb > total) continue;
            const uint8_t* g = (const uint8_t*)m.pData + z * m.DepthPitch + y * m.RowPitch;
            const uint8_t* c = cpu + co;
            if (!memcmp(g, c, rowb)) continue;
            bad++;
            uint32_t x = 0; while (x < d.Width && !memcmp(g + x * 4, c + x * 4, 4)) x++;
            uint32_t gv = *(const uint32_t*)(g + x * 4), cv = *(const uint32_t*)(c + x * 4);
            if (o < outsz - 60) o += _snprintf(out + o, outsz - o, " %u/%u:%u(g%08X c%08X)", z, y, x, gv, cv);
        }
    ctx->Unmap(st, 0);
    return bad;
}
