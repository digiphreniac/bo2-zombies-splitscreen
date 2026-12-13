// Split-screen compositor (feature lc, option vp_compose=1, default).
//
// On PC the renderer's multi-view paths are incomplete: every 3D view goes through the full-screen
// post-process chain into the whole backbuffer, and the 'letterbox' copy that should place a smaller
// view (0x423FA0) maps it wrong. So each local client's view is submitted as its own frame
// (vp_end_mode=1) and rendered full screen. Its projection still has the split view's aspect, so the
// image is stretched. On the render thread, just before that submission's 2D stage
// (0x43CB60), the backbuffer is scaled into the view's rectangle of a composite texture, and the
// composite goes back into the backbuffer. The 2D stage then draws the view's HUD on top. After the 2D
// stage the backbuffer is saved as the new composite, so the next view's full-screen 3D doesn't erase
// it. All drawing happens in a private ID3D11DeviceContextState, so the game's cached D3D state stays
// valid.
#include "common.h"
#include <stdio.h>
#include <d3d11_1.h>
#include <d3dcommon.h>

bool Shot_Pending(void);
void Shot_SaveTexture(ID3D11Texture2D* tex, const char* prefix);

namespace {
typedef HRESULT (WINAPI* D3DCompile_t)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                       LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

const GUID kIID_Tex2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
const GUID kIID_Ctx1 = {0xbb2c6faa, 0xb5fb, 0x4082, {0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1}};
const GUID kIID_Dev1 = {0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};
const GUID kIID_Dev = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};

const char kShader[] =
    "Texture2D tx : register(t0); SamplerState sm : register(s0);\n"
    "struct O { float4 p : SV_Position; float2 t : TEXCOORD0; };\n"
    "O vs(uint id : SV_VertexID) { O o; float2 t = float2((id << 1) & 2, id & 2); o.t = t;\n"
    "  o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float4 ps(O i) : SV_Target { return float4(tx.Sample(sm, i.t).rgb, 1); }\n";

bool s_failed = false, s_ready = false;
ID3D11Device* s_dev = nullptr;
ID3D11DeviceContext* s_ctx = nullptr;
ID3D11DeviceContext1* s_ctx1 = nullptr;
ID3DDeviceContextState* s_state = nullptr;
ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_ps = nullptr;
ID3D11SamplerState* s_smp = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11Texture2D *s_tmp = nullptr, *s_comp = nullptr;
ID3D11ShaderResourceView* s_tmpSrv = nullptr;
ID3D11RenderTargetView* s_compRtv = nullptr;
UINT s_w = 0, s_h = 0;
DXGI_FORMAT s_fmt = DXGI_FORMAT_UNKNOWN;
bool s_active = false;   // this submission was composited (post-2D saves the backbuffer)
int s_log = 0;

void* SwapChain() {
    int idx = *(int*)0x03504288;
    return *(void**)(0x03504294 + idx * 0x14);
}

ID3D11Texture2D* BackBuffer() {
    IDXGISwapChain* sc = (IDXGISwapChain*)SwapChain();
    if (!sc) return nullptr;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, kIID_Tex2D, (void**)&bb))) return nullptr;
    return bb;
}

bool Init(ID3D11Texture2D* bb) {
    bb->GetDevice(&s_dev);
    s_dev->GetImmediateContext(&s_ctx);
    if (FAILED(s_ctx->QueryInterface(kIID_Ctx1, (void**)&s_ctx1))) { Log("compose: no ID3D11DeviceContext1"); return false; }
    ID3D11Device1* dev1 = nullptr;
    if (FAILED(s_dev->QueryInterface(kIID_Dev1, (void**)&dev1))) { Log("compose: no ID3D11Device1"); return false; }
    D3D_FEATURE_LEVEL fl = s_dev->GetFeatureLevel(), got;
    HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, kIID_Dev, &got, &s_state);
    dev1->Release();
    if (FAILED(hr)) { Log("compose: CreateDeviceContextState %08lX", hr); return false; }
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    D3DCompile_t compile = dc ? (D3DCompile_t)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) { Log("compose: no d3dcompiler_47.dll"); return false; }
    const char* model = fl >= D3D_FEATURE_LEVEL_11_0 ? "5_0" : fl >= D3D_FEATURE_LEVEL_10_0 ? "4_0" : "4_0_level_9_3";
    char vsT[32], psT[32];
    _snprintf(vsT, sizeof(vsT), "vs_%s", model);
    _snprintf(psT, sizeof(psT), "ps_%s", model);
    ID3DBlob *v = nullptr, *p = nullptr, *err = nullptr;
    hr = compile(kShader, sizeof(kShader) - 1, "t6mod_compose", nullptr, nullptr, "vs", vsT, 0, 0, &v, &err);
    if (FAILED(hr)) { Log("compose: vs compile %08lX %s", hr, err ? (const char*)err->GetBufferPointer() : ""); return false; }
    hr = compile(kShader, sizeof(kShader) - 1, "t6mod_compose", nullptr, nullptr, "ps", psT, 0, 0, &p, &err);
    if (FAILED(hr)) { Log("compose: ps compile %08lX %s", hr, err ? (const char*)err->GetBufferPointer() : ""); return false; }
    s_dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &s_vs);
    s_dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &s_ps);
    v->Release();
    p->Release();
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    s_dev->CreateSamplerState(&sd, &s_smp);
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    s_dev->CreateRasterizerState(&rd, &s_rs);
    if (!s_vs || !s_ps || !s_smp || !s_rs) { Log("compose: shader/state creation failed"); return false; }
    Log("compose: ready (feature level %x, shaders %s/%s)", (unsigned)fl, vsT, psT);
    return true;
}

bool Textures(ID3D11Texture2D* bb) {
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    if (s_tmp && d.Width == s_w && d.Height == s_h && d.Format == s_fmt) return true;
    if (s_tmpSrv) { s_tmpSrv->Release(); s_tmpSrv = nullptr; }
    if (s_compRtv) { s_compRtv->Release(); s_compRtv = nullptr; }
    if (s_tmp) { s_tmp->Release(); s_tmp = nullptr; }
    if (s_comp) { s_comp->Release(); s_comp = nullptr; }
    if (d.SampleDesc.Count != 1) { Log("compose: multisampled backbuffer, not supported"); return false; }
    D3D11_TEXTURE2D_DESC t = d;
    t.Usage = D3D11_USAGE_DEFAULT;
    t.CPUAccessFlags = 0;
    t.MiscFlags = 0;
    t.MipLevels = 1;
    t.ArraySize = 1;
    DXGI_FORMAT view = d.Format;
    // typeless backbuffers need a typed view format; the game's is R8G8B8A8_UNORM
    if (view == DXGI_FORMAT_R8G8B8A8_TYPELESS) view = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (view == DXGI_FORMAT_B8G8R8A8_TYPELESS) view = DXGI_FORMAT_B8G8R8A8_UNORM;
    t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(s_dev->CreateTexture2D(&t, nullptr, &s_tmp))) return false;
    t.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(s_dev->CreateTexture2D(&t, nullptr, &s_comp))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = view;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (FAILED(s_dev->CreateShaderResourceView(s_tmp, &sv, &s_tmpSrv))) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rv = {};
    rv.Format = view;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(s_dev->CreateRenderTargetView(s_comp, &rv, &s_compRtv))) return false;
    s_w = d.Width;
    s_h = d.Height;
    s_fmt = d.Format;
    Log("compose: textures %ux%u format %d", s_w, s_h, (int)s_fmt);
    return true;
}

// scale s_tmp (whole) into rect of s_comp
void Blit(int x, int y, int w, int h) {
    ID3DDeviceContextState* prev = nullptr;
    s_ctx1->SwapDeviceContextState(s_state, &prev);
    D3D11_VIEWPORT vp = {(float)x, (float)y, (float)w, (float)h, 0.f, 1.f};
    s_ctx->OMSetRenderTargets(1, &s_compRtv, nullptr);
    s_ctx->RSSetViewports(1, &vp);
    s_ctx->RSSetState(s_rs);
    s_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_ctx->IASetInputLayout(nullptr);
    s_ctx->VSSetShader(s_vs, nullptr, 0);
    s_ctx->PSSetShader(s_ps, nullptr, 0);
    s_ctx->PSSetShaderResources(0, 1, &s_tmpSrv);
    s_ctx->PSSetSamplers(0, 1, &s_smp);
    s_ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    s_ctx->PSSetShaderResources(0, 1, &none);
    ID3D11RenderTargetView* noRt = nullptr;
    s_ctx->OMSetRenderTargets(1, &noRt, nullptr);
    s_ctx1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
}

bool ViewRect(int* r) {
    uint32_t fd = *(uint32_t*)0x0350C884;
    // the view this submission draws: index +0x474208 of +0x47420C (RB_Draw3D 0x43C610; with vp_keep_view_index
    // the index runs 0..n-1 over a frame's submissions, as on the console)
    if (!fd) return false;
    uint32_t n = *(uint32_t*)(fd + 0x47420C), i = *(uint32_t*)(fd + 0x474208);
    if (n < 1 || n > 4 || i >= n) return false;
    uint32_t views = *(uint32_t*)(fd + 0x474210);
    if (!views) return false;
    memcpy(r, (void*)(views + i * 0xC50 + 0x160), 16);
    return true;
}
}  // namespace

static void Compose_Pre2D() {
    s_active = false;
    if (s_failed) return;
    static int enabled = -1;
    if (enabled < 0) enabled = Config_Int("vp_compose", 1);
    if (!enabled) return;
    int r[4];
    if (!ViewRect(r)) return;
    int W = *(uint16_t*)0x03944A54, H = *(uint16_t*)0x03944A56;
    if (r[0] == 0 && r[1] == 0 && r[2] == W && r[3] == H) return;   // one full-screen view: nothing to do
    ID3D11Texture2D* bb = BackBuffer();
    if (!bb) return;
    if (!s_ready) {
        if (!Init(bb)) { s_failed = true; bb->Release(); Log("compose: disabled"); return; }
        s_ready = true;
    }
    if (!Textures(bb)) { s_failed = true; bb->Release(); Log("compose: texture setup failed, disabled"); return; }
    s_ctx->CopyResource(s_tmp, bb);
    // The console layouts (vp_layout) leave parts of the screen outside every view (bars beside 2 players, beside
    // the 3rd player's view): start each frame's composite black. The frame's first view is the top-left one
    // in every layout (y 0, x < W/4; the second top view starts at W/2).
    if (r[1] == 0 && r[0] < W / 4) {
        const float black[4] = {0, 0, 0, 1};
        s_ctx->ClearRenderTargetView(s_compRtv, black);
    }
    static int raw = -1;
    if (raw < 0) raw = Config_Int("compose_rawshot", 0);
    if (raw && Shot_Pending()) { char pre[16]; _snprintf(pre, sizeof(pre), "raw_%d_%d_", r[0], r[1]); Shot_SaveTexture(s_tmp, pre); }
    Blit(r[0], r[1], r[2], r[3]);
    if (raw >= 2 && Shot_Pending()) { char pre[16]; _snprintf(pre, sizeof(pre), "cmp_%d_%d_", r[0], r[1]); Shot_SaveTexture(s_comp, pre); }
    s_ctx->CopyResource(bb, s_comp);
    bb->Release();
    s_active = true;
    if (s_log < 4) { s_log++; Log("compose: view rect %d %d %d %d of %dx%d (thread %lu)", r[0], r[1], r[2], r[3], W, H, GetCurrentThreadId()); }
}

static void Compose_Post2D() {
    if (!s_active) return;
    ID3D11Texture2D* bb = BackBuffer();
    if (!bb) return;
    s_ctx->CopyResource(s_comp, bb);
    static int raw2 = -1; if (raw2 < 0) raw2 = Config_Int("compose_rawshot", 0);
    if (raw2 >= 2 && Shot_Pending()) Shot_SaveTexture(s_comp, "p2d_");
    bb->Release();
    s_active = false;
}

// patches rb_2d_hook (render thread 0x43CDFE) and rb_2d_hook_inline (0x41C904): call 0x43CB60
volatile uint32_t g_viewPendingFd = 0;
volatile DWORD g_renderTid = 0;
static void CmdLog_Install();
extern "C" void __cdecl Hook_Rb2D(void) {
    CmdLog_Install();
    g_renderTid = GetCurrentThreadId();
    // this submission's 3D view (and its frontend jobs) is done: release a main thread waiting in Ctx_Set
    uint32_t bfd = *(uint32_t*)0x0350C884;
    if (bfd && bfd == g_viewPendingFd) InterlockedCompareExchange((volatile LONG*)&g_viewPendingFd, 0, (LONG)bfd);
    Compose_Pre2D();
    // With vp_keep_view_index a frame's submissions carry view index 0..3 (count = index + 1). The 2D stage
    // (0x43CB60 -> 0x425920) runs every view's own 2D list [0..count) and then the HUD list of view 0, which in
    // this ping-pong buffer is another submission's (stale) view: HUDs were drawn twice and in the wrong view.
    // The console's 2D pass handles only the view just drawn; show the stage that view alone.
    uint32_t* pCount = bfd ? (uint32_t*)(bfd + 0x47420C) : nullptr;
    uint32_t* pViews = bfd ? (uint32_t*)(bfd + 0x474210) : nullptr;
    uint32_t* pIndex = bfd ? (uint32_t*)(bfd + 0x474208) : nullptr;
    uint32_t sCount = 0, sViews = 0, sIndex = 0;
    bool shifted = false;
    if (pCount && *pCount > 1 && *pCount <= 4 && *pIndex < *pCount && *pViews) {
        sCount = *pCount; sViews = *pViews; sIndex = *pIndex;
        *pViews = sViews + sIndex * 0xC50;
        *pCount = 1;
        *pIndex = 0;
        shifted = true;
    }
    ((void (__cdecl*)(void))0x0043CB60)();
    if (shifted) { *pCount = sCount; *pViews = sViews; *pIndex = sIndex; }
    Compose_Post2D();
}

bool Compose_Enabled() {
    static int enabled = -1;
    if (enabled < 0) enabled = Config_Int("vp_compose", 1);
    return enabled && !s_failed;
}

// patches postfx_view_quad_hook*: the post chain's (0x460520) last quad of the flame, revive/downed and
// other screen effects. 0x433CE0(material, viewInfo) draws it in the view's rectangle: quad at 0,0 of size
// viewInfo+0x168/+0x16C with UVs from the view rect (+0x160). On PC every 3D view is rendered full screen and
// the compositor shrinks it afterwards, so that quad showed as a view-sized copy in the top-left corner of a
// burning or downed player's view (the "inset glitch"). The game's own full-screen variant 0x433C40(material)
// is what a single full-screen view gets, so it is used while the compositor is on.
extern "C" void __cdecl Hook_PostFxViewQuad(uint32_t material, uint32_t viewInfo) {
    static int dbg = -1, n = 0;
    if (dbg < 0) dbg = Config_Int("postfx_log", 0);
    if (dbg && n < 60) {
        n++;
        const char* nm = (material && Mem_Readable((void*)material, 4) && Mem_Readable(*(void**)material, 1)) ? *(const char**)material : "?";
        Log("postfx quad: material %08X '%s' from %p, s_active %d", material, nm, __builtin_return_address(0), (int)s_active);
    }
    if (Compose_Enabled()) { ((void (__cdecl*)(uint32_t))0x00433C40)(material); return; }
    ((void (__cdecl*)(uint32_t, uint32_t))0x00433CE0)(material, viewInfo);
}

// patch letterbox_hook: 0x425920's call to the single smaller-view letterbox (0x423FA0). The compositor
// places views itself, so the letterbox (clear + misplaced quad) is skipped while it is on.
extern "C" void __cdecl Hook_Letterbox(void) {
    if (Compose_Enabled()) return;
    ((void (__cdecl*)(void))0x00423FA0)();
}

// patch views_late_hook: the 2D stage's call to 0x425920 (letterbox + per-view late pass). Debug captures only.
extern "C" void __cdecl Hook_ViewsLate(void) {
    static int skip = -1, raw = -1;
    if (skip < 0) { skip = Config_Int("compose_skip_late", 0); raw = Config_Int("compose_rawshot", 0); }
    if (!skip) ((void (__cdecl*)(void))0x00425920)();
    if (raw >= 2 && s_active && Shot_Pending()) {
        ID3D11Texture2D* bb = BackBuffer();
        if (bb) { Shot_SaveTexture(bb, "late_"); bb->Release(); }
    }
}

// patch stretchpic_log_hook*: calls of R_AddCmdDrawStretchPic 0x41CF00(x, y, w, h, s0, t0, s1, t1, f9, color, material).
// Debug only (stretchpic_log=1): logs each distinct material drawn at least 400x200 pixels.
extern "C" void __cdecl Hook_StretchPicLog(float x, float y, float z, float w, float h, float s0, float t0, float s1,
                                           float t1, const float* color, uint32_t material) {
    static int dbg = -1, n = 0;
    static uint32_t seen[64];
    if (dbg < 0) dbg = Config_Int("stretchpic_log", 0);
    if (dbg && w >= 400 && h >= 200 && n < 64) {
        uint32_t ra = (uint32_t)__builtin_return_address(0);
        bool dup = false;
        for (int i = 0; i < n; i++) if (seen[i] == (material ^ ra ^ (uint32_t)w)) dup = true;
        if (!dup) {
            seen[n++] = material ^ ra ^ (uint32_t)w;
            const char* nm = (material && Mem_Readable((void*)material, 4) && Mem_Readable(*(void**)material, 1)) ? *(const char**)material : "?";
            float c[4] = {-1, -1, -1, -1};
            if (color && Mem_Readable(color, 16)) memcpy(c, color, 16);
            uint32_t* sp = (uint32_t*)__builtin_frame_address(0);
            char cs[160]; int cl = 0; cs[0] = 0;
            for (int k = 0; k < 160 && cl < 140; k++) {
                uint32_t v = sp[k];
                if (v >= 0x00401000 && v < 0x00A00000 && Mem_Readable((void*)(v - 5), 5) && *(uint8_t*)(v - 5) == 0xE8)
                    cl += _snprintf(cs + cl, sizeof(cs) - cl, " %08X", v);
            }
            Log("stretchpic: '%s' %.0f %.0f %.0f x %.0f color %.3f %.3f %.3f %.3f from %08X ctx %d, calls:%s",
                nm, x, y, w, h, c[0], c[1], c[2], c[3], ra, Ctx_Current(), cs);
        }
    }
    ((void (__cdecl*)(float, float, float, float, float, float, float, float, float, const float*, uint32_t))0x0041CF00)(
        x, y, z, w, h, s0, t0, s1, t1, color, material);
}

// Debug (view_list_skip bitmask): skip one of the per-view 2D lists 0x424960 draws.
// 1 = 0x42BDB0 (view+0x7AC), 2 = 0x440B40 (view+0x8A8), 4 = 0x43C560 (view+0x780). Register args, no stack args.
extern "C" volatile int g_viewListSkip = -1;
extern "C" void __cdecl ViewListSkipInit(void) { if (g_viewListSkip < 0) g_viewListSkip = Config_Int("view_list_skip", 0); }
#define VIEW_LIST_HOOK(name, bit, target)                                                              \
    extern "C" uint32_t name##_target = target;                                                        \
    extern "C" __attribute__((naked)) void name(void) {                                                \
        __asm__ volatile("pushl %eax\n\tpushl %ecx\n\tpushl %edx\n\tcall _ViewListSkipInit\n\t"        \
                         "popl %edx\n\tpopl %ecx\n\tpopl %eax\n\t"                                     \
                         "testl $" #bit ", _g_viewListSkip\n\tjnz 1f\n\t"                              \
                         "jmp *_" #name "_target\n1:\n\tret");                                         \
    }
VIEW_LIST_HOOK(Hook_ViewList1, 1, 0x0042BDB0)
VIEW_LIST_HOOK(Hook_ViewList2, 2, 0x00440B40)
VIEW_LIST_HOOK(Hook_ViewList4, 4, 0x0043C560)

// Debug (cmd_log=1, cmd_skip_type=N): wraps the 2D command dispatch table 0xC5F230 (33 entries, called as
// handler(&cmdPtr) by 0x43C560) to log each distinct command (type, first dword) run in a composited view's 2D
// stage, and optionally to skip one command type there.
typedef void (__cdecl* CmdFn)(void**);
static CmdFn s_cmdOrig[33];
static int s_cmdSkip = -1;
extern "C" void __cdecl Hook_CmdDispatch(void** pcmd) {
    uint8_t* c = (uint8_t*)*pcmd;
    int type = c[2];
    if (s_active) {
        static uint32_t seen[96];
        static int n = 0;
        uint32_t key = ((uint32_t)type << 24) ^ *(uint32_t*)(c + 4);
        bool dup = false;
        for (int i = 0; i < n; i++) if (seen[i] == key) dup = true;
        if (!dup && n < 96) {
            seen[n++] = key;
            uint32_t* d = (uint32_t*)c;
            uint32_t m = d[1];
            const char* nm = (m && Mem_Readable((void*)m, 4) && Mem_Readable(*(void**)m, 1)) ? *(const char**)m : "-";
            Log("cmd: type %d size %u '%.40s' | %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", type,
                (unsigned)*(uint16_t*)c, nm, d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10]);
        }
        if (type == s_cmdSkip) return;
    }
    if (type < 33 && s_cmdOrig[type]) s_cmdOrig[type](pcmd);
}
static void CmdLog_Install() {
    static bool done = false;
    if (done) return;
    done = true;
    if (!Config_Int("cmd_log", 0)) return;
    s_cmdSkip = Config_Int("cmd_skip_type", -1);
    uint32_t* tab = (uint32_t*)0x00C5F230;
    DWORD old;
    VirtualProtect(tab, 33 * 4, PAGE_READWRITE, &old);
    for (int i = 0; i < 33; i++) {
        s_cmdOrig[i] = (CmdFn)tab[i];
        if (tab[i]) tab[i] = (uint32_t)&Hook_CmdDispatch;
    }
    VirtualProtect(tab, 33 * 4, old, &old);
    Log("cmd_log: dispatch table wrapped (skip type %d)", s_cmdSkip);
}
