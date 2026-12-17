// Phase 5: poll more than one game pad.
//
// The game polls only pad 0: GPad_UpdateState (0x77C7F0, one caller at 0x77D1D4) hard-codes
// XInputGetState(0) / XInputGetCapabilities(0). The helpers it uses are already per pad (index * 0x7C into
// gpad_states 0x2A88518), and Phase 4 gave gpad_states 4 slots. Hook_GPadUpdate runs the original for pad 0,
// unchanged, then fills slots 1..pad_count-1 with the game's own helpers:
//   0x77C080 sticks   (eax = pad, edi = XINPUT_GAMEPAD*)   uses only gpad_stick_* dvars
//   0x77BE20 triggers (eax = pad, edi = XINPUT_GAMEPAD*)   uses only gpad_button_deadzone
// Buttons are stored here instead of with 0x77BD80: that one also reads per-controller profile settings
// (0x671B00(0xE/0xD, pad)), which print a warning each frame for a pad with no profile. The only thing
// skipped is its masking of the stick-click bits (0x40/0x80) while a stick is deflected.
// Nothing reads slots 1+ yet: events still come from pad 0 only (0x77D1D0), so the game is unchanged.
//
// gpad_states slot layout (0x7C): +0 connected, +2 buttons, +4 previous buttons, +8/+C LT/RT,
// +10/+14 previous LT/RT, +18..+24 LX LY RX RY, +28..+34 previous sticks, +38 stick-pressed bytes,
// +48/+4C rumble, +50 XINPUT_VIBRATION, +54 XINPUT_CAPABILITIES.
#include "common.h"
#include "game.h"
#include <string.h>
#include <stdio.h>

extern "C" DWORD WINAPI Proxy_XInputGetState(DWORD i, void* s);
extern "C" DWORD WINAPI Proxy_XInputGetCapabilities(DWORD i, DWORD fl, void* c);
extern "C" unsigned XInput_ClaimScan(int slots);   // main.cpp (pad_claim)
extern "C" int XInput_SlotPort(int k);
void Lc_PauseAll(int pauser, bool othersOnly);   // lc.cpp: split pause requests, run in Hook_InFrame
void Lc_UnpauseAll(int pauser);
bool Lc_Connected(int lc);   // lc.cpp: client lc (1-3) joined and in the game
extern DWORD g_padsInitTick;   // set in Pads_Init (fake_pressN test hook)

namespace {
const uint32_t kGPadUpdateState = 0x0077C7F0;
const uint32_t kGPadSticks = 0x0077C080;
const uint32_t kGPadTriggers = 0x0077BE20;
const uint32_t kDvarGetBool = 0x00755D70;
const uint32_t kDvarGPadEnabled = 0x02A884E4;   // dvar_t* gpad_enabled (not per pad)
const int kMaxPads = 4;

struct XGamepad { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };
struct XState { uint32_t packet; XGamepad pad; };

int s_count = 0;               // pads polled (1 = game only)
bool s_real[kMaxPads];        // a real XInput controller answered on this pad last time
DWORD s_nextProbe[kMaxPads];   // disconnected pads are probed once a second (XInput is slow on empty ports)
bool s_connected[kMaxPads];
uint16_t s_lastLogged[kMaxPads];
volatile LONG s_updates = 0;   // Hook_GPadUpdate calls (one per client frame)

uint8_t* Slot(int pad) { return (uint8_t*)Reloc_Slot(t6::gpad_states, pad); }

// game helpers with register arguments; they keep ebx/esi/edi/ebp and the x87 stack balanced
void CallPadHelper(uint32_t fn, int pad, XGamepad* g) {
    __asm__ volatile("call *%[f]"
                     : "+a"(pad), "+D"(g)
                     : [f] "b"(fn)
                     : "ecx", "edx", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7");
}

bool GPadEnabled() {
    uint32_t dv = *(uint32_t*)kDvarGPadEnabled;
    return dv && ((char (__cdecl*)(uint32_t))kDvarGetBool)(dv) != 0;
}

// The game reads controllers only while its "gamepad" option is on (dvar gpad_enabled, off on a new profile):
// with it off, pad 0 reads as not connected and so does every pad the mod polls, so a controller did nothing in
// the menus or the game until the option was switched on some other way. Split-screen needs controllers: once a
// controller has taken a player slot (or a test pad stands in for one), the option is kept on.
void EnsureGPadEnabled() {
    uint32_t dv = *(uint32_t*)kDvarGPadEnabled;
    if (!dv || *(uint8_t*)(dv + t6::DVAR_VALUE_OFS)) return;
    static DWORD next = 0;
    DWORD now = GetTickCount();
    if (now < next) return;
    next = now + 500;
    bool any = false;
    uint8_t caps[20];
    for (int k = 0; k < 4 && !any; k++) any = Proxy_XInputGetCapabilities((DWORD)k, 1, caps) == 0;   // a player slot has a controller
    if (!any) return;
    // as the game's own "Enable gamepad" option does: the setting, then the controller's button layout
    t6::Cbuf_AddText(0, "set gpad_enabled 1\nexeccontrollerbindings\n");
    static int times = 0;
    if (times++ < 3) Log("pads: the game's gamepad option was off: switched on (a controller has joined)");
}

void UpdatePad(int pad) {
    uint8_t* s = Slot(pad);
    if (!s) return;
    XState st;
    memset(&st, 0, sizeof(st));
    bool ok = false;
    // test hook: fake_pad_mask bit p makes pad p a connected pad with fixed sticks (fake_pad_ly/rx) and
    // buttons (fake_pad_buttons), so routing can be checked without pressing anything.
    // A real controller on pad p always wins: the fake pad only fills a port with nothing plugged in.
    // fake_pad_pulse_ms > 0: the buttons are pressed for that long, then released for that long (press edges)
    static int fakeMask = -1, fakeLy, fakeRx, fakeButtons, fakePulse;
    if (fakeMask < 0) {
        fakeMask = Config_Int("fake_pad_mask", 0);
        fakeLy = Config_Int("fake_pad_ly", 0);
        fakeRx = Config_Int("fake_pad_rx", 0);
        fakeButtons = Config_Int("fake_pad_buttons", 0);
        fakePulse = Config_Int("fake_pad_pulse_ms", 0);
    }
    bool real = false;
    if (s_real[pad] || GetTickCount() >= s_nextProbe[pad]) {
        real = Proxy_XInputGetCapabilities(pad, 1, s + 0x54) == 0 && Proxy_XInputGetState(pad, &st) == 0;
        if (!real) s_nextProbe[pad] = GetTickCount() + 1000;
    }
    if (real != s_real[pad] && (fakeMask & (1 << pad)))
        Log("pads: pad %d %s", pad, real ? "real controller found, replacing the fake pad" : "real controller gone, fake pad again");
    s_real[pad] = real;
    if (real) {
        ok = true;
    } else if (fakeMask & (1 << pad)) {
        ok = true;
        memset(&st, 0, sizeof(st));
        memset(s + 0x54, 0, 20);
        s[0x54] = 1;   // XINPUT_DEVTYPE_GAMEPAD
        s[0x55] = 1;   // XINPUT_DEVSUBTYPE_GAMEPAD
        st.pad.ly = (int16_t)fakeLy;
        st.pad.rx = (int16_t)fakeRx;
        st.pad.buttons = (uint16_t)((fakePulse <= 0 || (GetTickCount() / (DWORD)fakePulse) % 2 == 0) ? fakeButtons : 0);
        // test hook: fake_pressN_pad / _buttons / _at_ms (N = 1..24): that fake pad holds those buttons for 200 ms,
        // at_ms after the pads were set up (one-off presses: pause as player k, pick a menu item)

        static int prPad[25], prBtn[25], prAt[25], prLoaded;
        if (!prLoaded) {
            prLoaded = 1;
            for (int n = 1; n <= 24; n++) {
                char k[32];
                _snprintf(k, sizeof(k), "fake_press%d_pad", n);     prPad[n] = Config_Int(k, -1);
                _snprintf(k, sizeof(k), "fake_press%d_buttons", n); prBtn[n] = Config_Int(k, 0);
                _snprintf(k, sizeof(k), "fake_press%d_at_ms", n);   prAt[n] = Config_Int(k, 0);
            }
        }
        for (int n = 1; n <= 24; n++) {
            if (prAt[n] <= 0 || prPad[n] != pad) continue;
            DWORD t = GetTickCount() - g_padsInitTick;
            if (t >= (DWORD)prAt[n] && t < (DWORD)prAt[n] + 200) st.pad.buttons |= (uint16_t)prBtn[n];
        }
        // fake_pad_demo=1 (recordings): each fake pad walks, turns and shoots in a 9 s cycle, offset per pad
        static int demo = -1;
        if (demo < 0) demo = Config_Int("fake_pad_demo", 0);
        if (demo) {
            DWORD t = (GetTickCount() + (DWORD)pad * 2300) % 9000;
            int dir = (pad & 1) ? 1 : -1;
            st.pad.ly = 0; st.pad.rx = 0; st.pad.lx = 0; st.pad.ry = 0; st.pad.rt = 0;
            if (t < 3000) { st.pad.ly = 22000; st.pad.rx = (int16_t)(dir * 5000); }        // walk, drifting
            else if (t < 4500) st.pad.rx = (int16_t)(dir * 16000);                       // look around
            else if (t < 7500) { st.pad.ry = (int16_t)(((t / 750) % 2) ? -3000 : 3000);  // aim and shoot
                                 st.pad.rt = ((t / 300) % 2) ? 255 : 0; }
            else { st.pad.ly = -14000; st.pad.lx = (int16_t)(dir * 12000); }             // back off
            if (demo >= 2 && t >= 7500 && t < 7700) st.pad.buttons |= 0x0200;           // =2: throw a grenade (RB)
            if (demo == 3 && t >= 4500 && t < 7500) { st.pad.lt = 255;                  // =3: aim down sights while
                                                       st.pad.rx = (int16_t)(dir * 6000); }  // aiming, sweeping slowly
        }
    }
    if (ok != s_connected[pad]) Log("pads: pad %d %s", pad, ok ? "connected" : "disconnected");
    s_connected[pad] = ok;
    s[0] = ok && GPadEnabled();
    s[1] = 0;
    if (!ok) memset(&st, 0, sizeof(st));   // neutral state, like the game after a disconnect
    *(uint16_t*)(s + 4) = *(uint16_t*)(s + 2);
    *(uint16_t*)(s + 2) = st.pad.buttons;
    CallPadHelper(kGPadSticks, pad, &st.pad);
    CallPadHelper(kGPadTriggers, pad, &st.pad);
}
// Pause menu in split screen (pause_split=1). The PC's pause menu belongs to player 1 (the only LUI root) and
// was drawn in player 1's view. Console: every view gets the menu and the player who paused controls it. Here: START on any joined player's pad switches to one full-screen view (lc.cpp,
// Pause_Solo), then a few frames later the mod calls UI_SetActiveMenu(0, 3) as player 1's START would, so the
// game opens its own pause menu at full size, and while the menu is open the pauser's pad is fed to pad 0 (player 1's controller) so the pauser
// controls it. The others' START presses are ignored until the menu closes.
// Menu state: UI_SetActiveMenu keeps the active menu at 0x2875EB0 + 0x21D0 (3 = in-game menu); cl_paused dvar*
// at 0x24829F0.

int s_pauseOwner = -1;   // pad that paused, -1 = none
int s_pauseInject = 0;   // frames until the in-game menu is opened
DWORD s_pauseSeen = 0;   // last time the menu was seen open (or the pause was requested)
int UiMenuState() { return *(int*)(0x02875EB0 + 0x21D0); }
bool ClPaused() {
    uint32_t dv = *(uint32_t*)0x024829F0;
    return dv && ((int (__cdecl*)(uint32_t))0x00755DA0)(dv) != 0;
}
int PauseMode() {
    static int on = -1;
    if (on < 0) on = Config_Int("pause_split", 2);
    return on;
}
bool PauseOn() { return PauseMode() == 1; }
void StripStart(int p) { uint8_t* s = Slot(p); if (s) *(uint16_t*)(s + 2) &= ~0x10; }
bool s_startLatch[kMaxPads];   // START still held since the pause began or ended: not a new press
// pause_split=2 (default): the console's split pause. START on a joined player's pad pauses; every player keeps
// their own view and gets their own menu in it (lc.cpp Lc_PauseAll: in each client's context, UI_SetActiveMenu 3
// for the pauser, 0x19 "paused" for the others), each driven by that player's own pad. When the pauser resumes
// (cl_paused back to 0) the others' menus close (Lc_UnpauseAll). Other players' START is ignored while paused.
void PauseRouteConsole() {
    static DWORD since = 0;
    for (int p = 0; p < s_count; p++) {
        uint8_t* s = Slot(p);
        if (!s) continue;
        if (!(*(uint16_t*)(s + 2) & 0x10)) s_startLatch[p] = false;
        else if (s_startLatch[p]) StripStart(p);
    }
    bool paused = ClPaused();
    if (s_pauseOwner >= 0) {
        for (int p = 0; p < s_count; p++) if (p != s_pauseOwner) StripStart(p);
        if (paused) since = GetTickCount();
        else if (GetTickCount() - since > 300) {
            Log("pause: resumed (paused by pad %d): closing the other players' menus", s_pauseOwner);
            Lc_UnpauseAll(s_pauseOwner);
            for (int q = 0; q < s_count; q++) s_startLatch[q] = true;
            s_pauseOwner = -1;
        }
        return;
    }
    bool any = Lc_Connected(1) || Lc_Connected(2) || Lc_Connected(3);
    if (paused) {   // paused another way (Esc on the keyboard: player 1's menu): open the others' menus too
        if (!any) return;
        s_pauseOwner = 0;
        since = GetTickCount();
        Log("pause: paused by player 1 (keyboard): the others get their menus");
        Lc_PauseAll(0, true);
        return;
    }
    if (!any) return;   // one player: the game's own way
    for (int p = 0; p < s_count; p++) {
        uint8_t* s = Slot(p);
        if (!s || (p != 0 && !Lc_Connected(p))) continue;
        uint16_t b = *(uint16_t*)(s + 2), prev = *(uint16_t*)(s + 4);
        if ((b & 0x10) && !(prev & 0x10)) {
            s_pauseOwner = p;
            since = GetTickCount() + 1000;   // give the request time to open the menu
            for (int q = 0; q < s_count; q++) { StripStart(q); s_startLatch[q] = true; }
            Log("pause: START on pad %d: every player gets a menu in their own view", p);
            Lc_PauseAll(p, false);
            return;
        }
    }
}
// After a pause (no patch, from the pad update every frame): the server keeps each client's newest command (client_t +0x514C,
// the server clients at *0x283C040, stride 0x4E180) and SV_UserMove (0x6E6C4F) drops every command that is not
// newer. While the game is paused, the players other than the one in the pause menu keep sending commands whose
// time runs on (up to 20 s ahead of the server, SV_ClientThink 0x6E3A91); the server stores them but moves no
// one. After the resume their real commands were all "older" and dropped until the clock caught up, as long as
// the pause had lasted: those players froze in place, and on the moving TranZit bus the bus drove off without
// them (TranZit play test: player 1 left behind after a resume). On the resume, a client whose stored command is
// ahead of its player's last move (ps.commandTime, the game client at g_entities 0x210F640 + n * 0x31C, +0x154)
// gets it set back to that move, so its next commands count. The commands queued during the pause are read only
// after the resume, so this runs every frame for 3 s after it.
static void PauseResyncCommands() {
    uint32_t base = *(uint32_t*)0x0283C040;
    if (!base) return;
    for (int n = 0; n < 4; n++) {
        uint8_t* c = (uint8_t*)(base + (uint32_t)n * 0x4E180);
        if (*(int*)c < 4) continue;   // not connected
        uint32_t gc = *(uint32_t*)(0x0210F640 + n * 0x31C + 0x154);
        if (!gc) continue;
        int moved = *(int*)gc, &last = *(int*)(c + 0x514C);
        if (last > moved + 1000) {   // a frame ahead is normal
            Log("pause: client %d's stored command was %d ms ahead of its player: set back so its commands count", n, last - moved);
            last = moved;
        }
    }
}
void PauseRoute() {
    {
        // the commands queued during the pause reach the server only after the resume: check for 3 s after it
        static bool was = false;
        static DWORD resumedAt = 0;
        static bool checking = false;   // not "resumedAt != 0" with the time made odd: that put it 1 ms ahead, and the
                                        // unsigned elapsed time then read as huge: the check ended at once on every other resume
        bool now = ClPaused();
        if (was && !now) { resumedAt = GetTickCount(); checking = true; Log("pause: resumed: checking the players' stored commands for 3 s"); }
        was = now;
        if (checking) {
            if (now || GetTickCount() - resumedAt > 3000) checking = false;
            else PauseResyncCommands();
        }
    }
    if (PauseMode() == 2 && s_count >= 2) { PauseRouteConsole(); return; }
    if (!PauseOn() || s_count < 2) return;
    for (int p = 0; p < s_count; p++) {
        uint8_t* s = Slot(p);
        if (!s) continue;
        if (!(*(uint16_t*)(s + 2) & 0x10)) s_startLatch[p] = false;
        else if (s_startLatch[p] && p != s_pauseOwner) StripStart(p);
    }
    bool open = UiMenuState() == 3 || ClPaused();
    if (s_pauseOwner >= 0) {
        for (int p = 0; p < s_count; p++) if (p != s_pauseOwner) StripStart(p);
        uint8_t* s0c = Slot(0);
        if (s0c && s_pauseOwner >= 1) s0c[0] = 1;   // pad 0 may be empty (player 1 on the keyboard): it must read as connected
        if (s_pauseInject > 0) {
            StripStart(0);
            if (--s_pauseInject == 0) {
                // UI_SetActiveMenu(client 0, 3): what START does for player 1 (opens the in-game menu, pauses)
                int r = ((int (__cdecl*)(int, int))0x0070D390)(0, 3);
                Log("pause: in-game menu opened for pad %d (UI_SetActiveMenu -> %d, menu state %d)", s_pauseOwner, r, UiMenuState());
            }
            s_pauseSeen = GetTickCount();
            return;
        }
        if (open) s_pauseSeen = GetTickCount();
        else if (GetTickCount() - s_pauseSeen > 1000) {   // menu closed (or never opened)
            Log("pause: menu closed (paused by pad %d)", s_pauseOwner);
            for (int q = 0; q < s_count; q++) s_startLatch[q] = true;
            s_pauseOwner = -1;
            return;
        }
        if (s_pauseOwner == 0 && s_startLatch[0]) StripStart(0);
        if (s_pauseOwner >= 1) {   // pauser's pad drives pad 0; its own client sees a neutral pad
            uint8_t *s0 = Slot(0), *sk = Slot(s_pauseOwner);
            if (s0 && sk) {
                memcpy(s0 + 1, sk + 1, 0x48 - 1);
                s0[0] = 1;
                // the START that paused is still held: not a press for the menu (it would close it again)
                if (s_startLatch[s_pauseOwner]) { *(uint16_t*)(s0 + 2) &= ~0x10; *(uint16_t*)(s0 + 4) &= ~0x10; }
                memset(sk + 2, 0, 0x48 - 2);
            }
        }
        return;
    }
    if (open) return;   // opened from the keyboard (Esc): Pause_Solo still gives it the full screen
    for (int p = 0; p < s_count; p++) {
        uint8_t* s = Slot(p);
        if (!s || (p != 0 && !Lc_Connected(p))) continue;
        uint16_t b = *(uint16_t*)(s + 2), prev = *(uint16_t*)(s + 4);
        if ((b & 0x10) && !(prev & 0x10)) {
            if (!Lc_Connected(1) && !Lc_Connected(2) && !Lc_Connected(3)) return;   // one player: the game's own way
            s_pauseOwner = p;
            s_pauseInject = 4;
            s_pauseSeen = GetTickCount();
            for (int q = 0; q < s_count; q++) { StripStart(q); s_startLatch[q] = true; }
            Log("pause: START on pad %d: one full-screen view, menu for pad %d", p, p);
            return;
        }
    }
}
}  // namespace

// lc.cpp: one full-screen view while the pause menu is open or about to open
bool Pause_Solo() { return PauseOn() && s_count >= 2 && (s_pauseOwner >= 0 || UiMenuState() == 3); }

void Lobby_Pad0(uint8_t* slot);   // lc.cpp: player 1's lobby join
bool Lobby_MenuPads();            // lc.cpp: at the menus with lobby joins on
bool Lobby_PadJoined(int k);

// At the menus (lobby_menu_pads=1): the pads of players who joined in the lobby also drive the menus, merged into
// pad 0 (the only pad the game reads events from). Their B is not merged: for players 2-4 it means "leave the
// lobby" (lc.cpp LobbyPoll); player 1's own B stays "back". The A (or START) that joined a pad is held at the
// moment of joining: that pad is merged only after it has released every button. Sticks: the pad pushed furthest
// wins. Pad 0 reads as connected while a merged pad has input (player 1 may be on the keyboard).
namespace { bool s_menuArmed[kMaxPads]; }
static void Lobby_MenuMerge() {
    uint8_t* s0 = Slot(0);
    if (!s0 || !Lobby_MenuPads()) { memset(s_menuArmed, 0, sizeof(s_menuArmed)); return; }
    for (int k = 1; k < s_count; k++) {
        uint8_t* sk = Slot(k);
        if (!sk || !s_connected[k] || !Lobby_PadJoined(k)) { s_menuArmed[k] = false; continue; }
        uint16_t b = *(uint16_t*)(sk + 2), prev = *(uint16_t*)(sk + 4);
        if (!s_menuArmed[k]) { if (!b && !prev) s_menuArmed[k] = true; continue; }
        b &= ~0x2000; prev &= ~0x2000;
        float* f0 = (float*)(s0 + 0x18); float* fk = (float*)(sk + 0x18);
        bool stick = fk[0] * fk[0] + fk[1] * fk[1] > f0[0] * f0[0] + f0[1] * f0[1];
        if (!b && !prev && !stick) continue;
        *(uint16_t*)(s0 + 2) |= b;
        *(uint16_t*)(s0 + 4) |= prev;
        if (stick) memcpy(s0 + 0x18, sk + 0x18, 0x48 - 0x18);   // sticks, previous sticks, stick-pressed bytes
        s0[0] = 1;
    }
}

// replaces the call at 0x77D1D4 (frame input function 0x77D1D0)
extern "C" void __cdecl Hook_GPadUpdate(void) {
    // Phase 7: the frame input function also runs inside Ctx_Set(lc) for joined clients (Hook_InFrame).
    // There "pad 0" is that client's controller slot, already polled below in context 0: don't poll again.
    if (Ctx_Current() != 0) return;
    // Pad 0's slot is rewritten by the game only while a controller is on pad 0. The menu merge and the pause
    // routing below write other pads' input into it; with player 1 on the keyboard (no pad 0) that input stayed
    // there: after player 2's first d-pad press pad 0 read "d-pad held" for good (the menu scrolled by itself or
    // took no more presses). Put back what the game left in it before they write again.
    static uint8_t s_pad0Clean[0x48];
    static bool s_pad0Saved = false;
    if (uint8_t* s0 = Slot(0)) if (s_pad0Saved) memcpy(s0, s_pad0Clean, sizeof(s_pad0Clean));
    void XInput_Probe(void);
    XInput_Probe();
    // pad_claim: a controller that just pressed A/START took a player slot; read that slot this frame
    unsigned claimed = XInput_ClaimScan(s_count);
    EnsureGPadEnabled();
    for (int p = 1; p < kMaxPads; p++) if (claimed & (1u << p)) s_nextProbe[p] = 0;
    ((void (__cdecl*)(void))kGPadUpdateState)();
    s_updates++;
    if (uint8_t* s0 = Slot(0)) { memcpy(s_pad0Clean, s0, sizeof(s_pad0Clean)); s_pad0Saved = true; }
    for (int p = 1; p < s_count; p++) UpdatePad(p);
    PauseRoute();
    Lobby_Pad0(Slot(0));
    Lobby_MenuMerge();
    for (int p = 0; p < s_count; p++) {
        uint8_t* s = Slot(p);
        uint16_t b = s ? *(uint16_t*)(s + 2) : 0;
        if (b != s_lastLogged[p]) { Log("pads: pad %d buttons %04X", p, b); s_lastLogged[p] = b; }
    }
}

int Pads_Count() { return s_count; }
bool Pads_Connected(int pad) { return pad >= 0 && pad < kMaxPads && s_connected[pad]; }
unsigned Pads_Buttons(int pad) {
    uint8_t* s = (pad >= 0 && pad < s_count) ? Slot(pad) : nullptr;
    return s ? *(uint16_t*)(s + 2) : 0;
}

DWORD g_padsInitTick = 0;
// called at takeover, after Reloc_Apply
void Pads_Init() {
    g_padsInitTick = GetTickCount();
    if (!Config_Feature("pads", 0)) { s_count = 1; return; }
    int want = Config_Int("pad_count", 2);
    if (want < 1) want = 1;
    if (want > kMaxPads) want = kMaxPads;
    if (want > 1 && (!Reloc_Active() || !Reloc_Slot(t6::gpad_states, want - 1))) {
        Log("pads: pad_count=%d needs feature_reloc=1 with reloc_slots >= %d (gpad_states has one slot): polling pad 0 only",
            want, want);
        want = 1;
    }
    s_count = want;
    Log("pads: polling %d pad(s); slots at %08X stride 0x7C", s_count, Reloc_Addr(t6::gpad_states));
}

// one line per pad, for t6mod_dump / t6mod_pads and the overlay
int Pads_Format(int pad, char* out, int n) {
    uint8_t* s = Slot(pad);
    if (!s) return _snprintf(out, n, "pad%d  -", pad);
    float* f = (float*)s;
    // game: gpad_states +0 (XInput connected and gpad_enabled); xinput: what this mod saw (pads 1+ only)
    const char* xi = pad == 0 ? "  " : (s_connected[pad] ? "x+" : "x-");
    return _snprintf(out, n, "pad%d %s %s port %2d btn %04X LT %.2f RT %.2f  L %+.2f %+.2f  R %+.2f %+.2f  [%ld]", pad,
                     s[0] ? "ON " : "off", xi, XInput_SlotPort(pad), *(uint16_t*)(s + 2), f[2], f[3], f[6], f[7], f[8],
                     f[9], (long)s_updates);
}

// ---------------- overlay (pad_overlay=1): a click-through topmost window, not drawn by the game ----------------
static HWND s_wnd;

static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(80, 255, 80));
        HFONT old = (HFONT)SelectObject(dc, GetStockObject(ANSI_FIXED_FONT));
        char line[160];
        for (int p = 0; p < kMaxPads; p++) {
            int n = Pads_Format(p, line, sizeof(line));
            if (p >= s_count) n = _snprintf(line, sizeof(line), "pad%d (not polled)", p);
            TextOutA(dc, 6, 4 + p * 16, line, n);
        }
        SelectObject(dc, old);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_TIMER) { InvalidateRect(h, nullptr, FALSE); return 0; }
    return DefWindowProcA(h, m, w, l);
}

static DWORD WINAPI OverlayThread(void*) {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "t6mod_pad_overlay";
    RegisterClassA(&wc);
    s_wnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
                            wc.lpszClassName, "t6mod pads", WS_POPUP, 8, 8, 560, 4 + kMaxPads * 16 + 4, nullptr, nullptr,
                            wc.hInstance, nullptr);
    if (!s_wnd) { Log("pads: overlay window failed (err %lu)", GetLastError()); return 0; }
    SetLayeredWindowAttributes(s_wnd, 0, 200, LWA_ALPHA);
    ShowWindow(s_wnd, SW_SHOWNOACTIVATE);
    SetTimer(s_wnd, 1, 100, nullptr);
    Log("pads: overlay window shown (top-left of the screen; visible over a windowed game)");
    MSG msg;
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}

void Pads_StartOverlay() {
    if (!Config_Feature("pads", 0) || !Config_Int("pad_overlay", 1)) return;
    HANDLE h = CreateThread(nullptr, 0, OverlayThread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
}

// console command t6mod_pads
void __cdecl Cmd_T6modPads(void) {
    char line[160];
    for (int p = 0; p < kMaxPads; p++) {
        Pads_Format(p, line, sizeof(line));
        Log("%s", line);
        if (g_cfg.conChannel >= 0) t6::Com_Printf(g_cfg.conChannel, "%s\n", line);
    }
}
