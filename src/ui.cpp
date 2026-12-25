// Crypt Custodian ultrawide: GUI layer.
//
// The game draws its whole GUI (HUD, menus, map, dialogue, fades) in a 1920x1080 GUI space that
// the runner stretches over the window. While ultrawide is active the GUI space is mapped into the
// centred 16:9 area instead (display_set_gui_maximize with the window's scale and an x offset),
// so everything keeps its shape; the parts left and right of it are still drawn into, so:
//  - fills that cover the whole 16:9 width (fades, dimmers, flat backgrounds) are widened to the
//    whole window;
//  - the gameplay HUD is moved out towards the screen edges (Hud = edges / between / center).
// GUI drawing is recognised by the runner's current event (Draw GUI Begin / GUI / GUI End) and
// skipped while drawing into a surface.
#include "ultrawide.h"
#include "fps.h"
#include "gmrt.h"
#include "log.h"
#include <windows.h>
#include <intrin.h>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma intrinsic(_ReturnAddress)

GuiState g_gui;

static Hook* hGuiSize;
static Hook* hGuiMax;
static bool g_guiRequested = false;   // the game has set its GUI size
// Runner's render target stack size (> 0 while drawing into a surface).
static const int* g_rtDepth = nullptr;
// Runner's currently bound render targets (4 MRT slots, surface ids), read by its pop function.
// The runner binds the application surface for world drawing without surface_set_target, so an entry
// of our own target stack can go stale: it must also be the surface bound now (1.1.1, respawn eyes).
static const int* g_rtCurrent = nullptr;

// Runner's current event (event_type / event_number built-in variables).
static const int* g_evType = nullptr;
static const int* g_evNum = nullptr;

static inline bool InGui() {
    if (!g_gui.on || !g_evType || !g_rtDepth || *g_rtDepth > 0) return false;
    if (*g_evType != 8) return false;   // ev_draw
    int n = *g_evNum;
    return n == 64 || n == 74 || n == 75;   // ev_gui, ev_gui_begin, ev_gui_end
}

// ---------------------------------------------------------------------------------------
// Wide surfaces: full-screen GUI surfaces of the transitions (1920x1080, drawn at 0,0) are made
// window-wide; whatever is drawn into them moves right by the extra margin and the surface is
// drawn that much further left.

static std::unordered_map<int, double> g_wide;   // surface id -> extra width on each side (GUI units)

struct TargetEntry { int depth; int id; };
static TargetEntry g_targets[32];
static int g_targetCount = 0;

static void OnTargetSet(int id) {
    if (!g_rtDepth) return;
    int d = *g_rtDepth;
    while (g_targetCount > 0 && g_targets[g_targetCount - 1].depth >= d) g_targetCount--;
    if (g_targetCount < 32) g_targets[g_targetCount++] = { d, id };
}

// Extra margin of the surface being drawn into, 0 when it is not a wide one.
static double WideTarget() {
    if (g_wide.empty() || !g_rtDepth) return 0;
    int d = *g_rtDepth;
    if (d <= 0) return 0;
    while (g_targetCount > 0 && g_targets[g_targetCount - 1].depth > d) g_targetCount--;
    if (g_targetCount == 0 || g_targets[g_targetCount - 1].depth != d) return 0;
    int id = g_targets[g_targetCount - 1].id;
    auto it = g_wide.find(id);
    if (it == g_wide.end()) return 0;
    if (g_rtCurrent && *g_rtCurrent != id) {   // stale: the runner bound another surface at this depth
        if (g_cfg.debug) {
            static int logged = 0;
            if (logged < 20) { logged++; LogLine("wide target: stale entry surface %d at depth %d, bound %d - not shifted", id, d, *g_rtCurrent); }
        }
        g_targetCount--;
        return 0;
    }
    return it->second;
}

// surface_set_target fast path (YYC calls it directly): mov edx,ecx; xor ecx,ecx; jmp SetTarget
typedef bool (*FnSetTarget)(int slot, int id);
static FnSetTarget g_setTarget;
static bool D_SetTargetFast(int id) {
    bool r = g_setTarget(0, id);
    OnTargetSet(id);
    return r;
}

static Hook* hSurfCreate;
static Hook* hSurfFree;
static Hook* hSurfSetTarget;

static void* GmlReturnAddress();
static const char* GmlNameAt(void* ra);

// World-space darkness surfaces sized for the 16:9 view and drawn around the camera with
// draw_surface_ext: made wider by the Hor+ factor (+ a margin for an off-centre position).
static const char* const kWorldWide[] = {
    "Object_o_palace_cs_control_Draw_0",   // new game, palace opening: darkness with a light hole
    "Object_o_Lighting_under_Draw_0",      // rooms with o_Lighting: darkness under the lights
};

// surface_create(w, h, ...)
static void H_SurfCreate(RValue* r, void* self, void* other, int argc, RValue* args) {
    double extra = 0;
    const char* kind = nullptr;
    if (argc >= 2 && rv_is_number(args[0]) && rv_is_number(args[1]) && rv_num(args[0]) > 0) {
        double w = rv_num(args[0]);
        bool guiSized = g_gui.on && w == g_gui.reqW && rv_num(args[1]) == g_gui.reqH;
        bool hor = g_active && !g_pillar;
        if (guiSized || hor) {
            const char* who = GmlNameAt(GmlReturnAddress());
            if (who && guiSized && !strncmp(who, "Object_o_transition", 19)) {
                extra = floor(g_gui.margin + 0.5);
                kind = "transition";
            } else if (who && hor) {
                for (const char* n : kWorldWide) {
                    if (strcmp(who, n) != 0) continue;
                    extra = ceil(w * (g_T / (16.0 / 9.0) - 1) / 2) + 64;
                    kind = n;
                    break;
                }
            }
            if (extra > 0) rv_set_real(args[0], w + 2 * extra);
        }
    }
    CallOrig(hSurfCreate, r, self, other, argc, args);
    if (r && rv_kind(*r) != VALUE_UNDEFINED) {
        int id = (int)rv_num(*r);
        g_wide.erase(id);
        if (extra > 0) {
            g_wide[id] = extra;
            LogLine("%s surface %d made %gx%g (+%g each side)", kind, id, rv_num(args[0]), rv_num(args[1]), extra);
        }
    }
}

static void H_SurfFree(RValue* r, void* self, void* other, int argc, RValue* args) {
    if (argc >= 1 && !g_wide.empty()) g_wide.erase((int)rv_num(args[0]));
    CallOrig(hSurfFree, r, self, other, argc, args);
}

static void H_SurfSetTarget(RValue* r, void* self, void* other, int argc, RValue* args) {
    CallOrig(hSurfSetTarget, r, self, other, argc, args);
    if (argc >= 1) OnTargetSet((int)rv_num(args[0]));
}

// ---------------------------------------------------------------------------------------
// GUI mapping

static void ClientSize(int& w, int& h) {
    w = h = 0;
    HWND wnd = GameWindow();
    RECT r;
    if (wnd && GetClientRect(wnd, &r)) { w = r.right; h = r.bottom; }
}

static void SetGuiSizeOrig(double w, double h) {
    RValue r = rv_real(0);
    RValue a[2] = { rv_real(w), rv_real(h) };
    hGuiSize->orig(&r, nullptr, nullptr, 2, a);
}

static void Map(bool force) {
    if (!g_guiRequested || !hGuiSize->orig || !hGuiMax->orig) return;
    int cw, ch;
    ClientSize(cw, ch);
    bool want = g_active && cw > 0 && ch > 0 && (double)cw / ch > g_gui.reqW / g_gui.reqH + 0.01;
    if (want) {
        if (!force && g_gui.on && cw == g_gui.cw && ch == g_gui.ch) return;
        double s = ch / g_gui.reqH;
        double offX = (cw - g_gui.reqW * s) / 2;
        RValue r = rv_real(0);
        RValue a[4] = { rv_real(s), rv_real(s), rv_real(offX), rv_real(0) };
        hGuiMax->orig(&r, nullptr, nullptr, 4, a);
        g_gui.on = true;
        g_gui.cw = cw; g_gui.ch = ch;
        g_gui.scale = s; g_gui.offX = offX; g_gui.margin = offX / s;
        LogLine("GUI %gx%g -> centred in %dx%d (scale %.4f, offset %.1f px, margin %.1f)",
            g_gui.reqW, g_gui.reqH, cw, ch, s, offX, g_gui.margin);
    } else if (g_gui.on || force) {
        SetGuiSizeOrig(g_gui.reqW, g_gui.reqH);
        if (g_gui.on) LogLine("GUI back to the game's %gx%g (window %dx%d)", g_gui.reqW, g_gui.reqH, cw, ch);
        g_gui.on = false;
        g_gui.margin = 0; g_gui.offX = 0; g_gui.scale = 1;
        g_gui.cw = cw; g_gui.ch = ch;
    }
}

// ---------------------------------------------------------------------------------------
// Speech bubbles, shop / map pop-ups and the Kendra boomerang pointer are placed at
// 960 + (object x - camera centre) and kept on screen with clamp(x, min, max) - min/max being
// the 16:9 edges (constants such as 300 / 1620). With the wider view an object can stand
// beyond those edges, so the clamps get the ultrawide margin: min - margin, max + margin.
// Each load of such a constant (movsd xmm1/xmm2,[rip+const]) is pointed at our own value.

struct ClampSlot { double* lo; double* hi; double mn, mx; };
static std::vector<ClampSlot> g_clamps;
static double g_clampMargin = -1;

static uint8_t* RipTarget(uint8_t* insn, int len) { return insn + len + *(int32_t*)(insn + len - 4); }
// movsd xmmN,[rip+d32] of a constant in the exe's .rdata
static bool IsLoad(uint8_t* p, uint8_t modrm) {
    return p[0] == 0xF2 && p[1] == 0x0F && p[2] == 0x10 && p[3] == modrm && g_mod.InRData((uintptr_t)RipTarget(p, 8));
}
static void PointLoadAt(uint8_t* insn, const double* slot) {
    int32_t d = (int32_t)((const uint8_t*)slot - (insn + 8));
    WriteGameCode(insn + 4, &d, 4);
}

// In gml function `fn`, widen every clamp(x, mn, mx) whose bounds are loaded as constants
// right before the call. Returns how many clamps were changed.
static int WidenClamps(const char* fn, double mn, double mx) {
    uint8_t* f = (uint8_t*)GmlFuncAddr(fn);
    size_t n = f ? GmlFuncSize(f) : 0;
    int done = 0;
    for (size_t i = 0; f && i + 24 < n; i++) {
        uint8_t* p = f + i;
        if (!IsLoad(p, 0x15) || *(double*)RipTarget(p, 8) != mx) continue;          // movsd xmm2,[max]
        uint8_t* q = p + 8;
        uint8_t* thunkSite = nullptr;
        if (IsLoad(q, 0x0D) && *(double*)RipTarget(q, 8) == mn && q[8] == 0xE8) {       // movsd xmm1,[min]; call clamp
        } else if (IsLoad(q, 0x35) && *(double*)RipTarget(q, 8) == mn && q[8] == 0x0F && q[9] == 0x28 && q[10] == 0xCE && q[11] == 0xE8) {
            thunkSite = q;   // movsd xmm6,[min]; movaps xmm1,xmm6; call clamp - xmm6 (min) is used again later
        } else continue;
        double* slots = (double*)AllocNearExe(thunkSite ? 48 : 16);
        if (!slots) { LogLine("NOT widened: %s clamp (no memory near the exe)", fn); return done; }
        slots[0] = mn; slots[1] = mx;
        PointLoadAt(p, &slots[1]);
        if (!thunkSite) {
            PointLoadAt(q, &slots[0]);
        } else {
            // thunk: movsd xmm6,[original min]; movsd xmm1,[our min]; ret  - called instead of the 11 bytes
            slots[2] = mn;
            uint8_t* t = (uint8_t*)&slots[3];
            uint8_t code[17] = { 0xF2, 0x0F, 0x10, 0x35, 0, 0, 0, 0, 0xF2, 0x0F, 0x10, 0x0D, 0, 0, 0, 0, 0xC3 };
            *(int32_t*)(code + 4) = (int32_t)((uint8_t*)&slots[2] - (t + 8));
            *(int32_t*)(code + 12) = (int32_t)((uint8_t*)&slots[0] - (t + 16));
            memcpy(t, code, sizeof code);
            uint8_t call[11] = { 0xE8, 0, 0, 0, 0, 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 };   // call thunk; 6-byte nop
            *(int32_t*)(call + 1) = (int32_t)(t - (thunkSite + 5));
            WriteGameCode(thunkSite, call, sizeof call);
        }
        g_clamps.push_back({ &slots[0], &slots[1], mn, mx });
        done++;
        i += 16;
    }
    LogLine("%s: %d clamp(x, %g, %g) widened", fn, done, mn, mx);
    return done;
}

static void UpdateClamps() {
    double m = g_gui.on && !g_pillar ? g_gui.margin : 0;
    if (m == g_clampMargin) return;
    g_clampMargin = m;
    for (auto& c : g_clamps) { *c.lo = c.mn - m; *c.hi = c.mx + m; }
}

void GuiApply() { Map(false); UpdateClamps(); }

// display_set_gui_size(w, h)
static void H_GuiSize(RValue* r, void* self, void* other, int argc, RValue* args) {
    if (argc >= 2 && rv_is_number(args[0]) && rv_is_number(args[1]) && rv_num(args[0]) > 0 && rv_num(args[1]) > 0) {
        g_gui.reqW = rv_num(args[0]);
        g_gui.reqH = rv_num(args[1]);
        g_guiRequested = true;
        LogLine("game: display_set_gui_size(%g, %g)", g_gui.reqW, g_gui.reqH);
        UwTick();
        Map(true);
        if (r) *r = rv_real(0);
        return;
    }
    CallOrig(hGuiSize, r, self, other, argc, args);
}

// ---------------------------------------------------------------------------------------
// Callers and sprites (cached)

static const char kGameControlGui[] = "Object_o_Game_Control_Draw_64";

struct Caller { const char* name; bool gameControl; bool script; };
static const Caller& CallerOf(void* ra) {
    static std::unordered_map<void*, Caller> cache;
    auto it = cache.find(ra);
    if (it != cache.end()) return it->second;
    const char* f = GmlFuncOf(ra);
    Caller c{ f ? f : "?", f && !strcmp(f, kGameControlGui), f && !strncmp(f, "Script_", 7) };
    return cache[ra] = c;
}

static const char* GmlNameAt(void* ra) { return ra ? CallerOf(ra).name : nullptr; }

// A script draws for whichever event called it.
static bool FromGameControl(const Caller& c) {
    if (!c.script) return c.gameControl;
    const char* ev = GmlObjectEventOnStack(2);
    return ev && !strcmp(ev, kGameControlGui);
}

struct SprInfo { double w = 0, h = 0, xo = 0, yo = 0; std::string name; bool overlay = false; bool dynamic = false; };
static TRoutine fSprW, fSprH, fSprXo, fSprYo, fSprName, fSurfW, fSurfH;

static double CallNum1(TRoutine f, const RValue& a) {
    if (!f) return 0;
    RValue r = rv_real(0), arg = a;
    f(&r, nullptr, nullptr, 1, &arg);
    return rv_is_number(r) ? rv_num(r) : 0;
}

static void ReadSize(SprInfo& s, int spr) {
    RValue a = rv_real(spr);
    s.w = CallNum1(fSprW, a); s.h = CallNum1(fSprH, a);
    s.xo = CallNum1(fSprXo, a); s.yo = CallNum1(fSprYo, a);
}

static const SprInfo& Spr(int spr) {
    static std::unordered_map<int, SprInfo> cache;
    auto it = cache.find(spr);
    if (it != cache.end()) {
        if (it->second.dynamic) ReadSize(it->second, spr);   // made at run time: the index gets reused
        return it->second;
    }
    SprInfo& s = cache[spr];
    ReadSize(s, spr);
    if (fSprName) {
        RValue r = rv_real(0), arg = rv_real(spr);
        fSprName(&r, nullptr, nullptr, 1, &arg);   // the string is kept (once per sprite)
        s.name = FormatRV(r);
    }
    s.overlay = s.name.find("vign") != std::string::npos;
    s.dynamic = s.name.find("__newsprite") != std::string::npos;
    return s;
}

// [Debug] LogHud: each (caller, kind, sprite) once, with where it is drawn.
static void HudLog(const char* kind, void* ra, int spr, const char* fmt, ...) {
    if (!g_cfg.logHud) return;
    static std::unordered_set<std::string> seen;
    static unsigned lines = 0;
    if (lines >= 6000) return;
    const char* who = ra ? CallerOf(ra).name : "?";
    char key[256];
    snprintf(key, sizeof key, "%s|%s|%d", who, kind, spr);
    if (!seen.insert(key).second) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    lines++;
    if (spr >= 0) LogLine("hud %s %s spr %d %s %s", who, kind, spr, Spr(spr).name.c_str(), buf);
    else LogLine("hud %s %s %s", who, kind, buf);
}


// [Debug] TraceWorld=<part of a gml function name>: world draws (also into surfaces) of matching callers,
// for 6 s after each room_goto (what draws where around a respawn / room start).
DWORD g_traceUntil = 0;
static void TraceWorld(void* ra, int spr, float x, float y, const char* kind) {
    static std::string filt;
    static bool read = false;
    if (!read) { filt = IniDebugString(L"TraceWorld"); read = true; LogLine("trace: filter \"%s\", first caller %s", filt.c_str(), CallerOf(ra).name); }
    if (filt.empty()) return;
    static unsigned n = 0;
    if (n >= 4000) return;
    const char* who = CallerOf(ra).name;
    if (!strstr(who, filt.c_str())) return;
    n++;
    LogLine("trace %s %s %s at %.1f,%.1f target %g", who, kind, Spr(spr).name.c_str(), x, y, WideTarget());
}
static inline bool Tracing() { return g_cfg.debug && g_traceUntil && (int)(GetTickCount() - g_traceUntil) < 0; }

// ---------------------------------------------------------------------------------------
// What happens to one GUI draw

// o_Game_Control draws the gameplay HUD in its Draw GUI, and the pause menu instead while paused.
static int g_vPause = -1;
static bool g_paused = false;
static double g_pauseVal = -1;
static void* g_gameControl = nullptr;   // the o_Game_Control instance (debug: instance creation)
static void TrackPause(void* self) {
    if (self) g_gameControl = self;
    if (g_vPause < 0) {
        static DWORD next = 0;
        if ((int)(GetTickCount() - next) < 0) return;
        next = GetTickCount() + 1000;
        g_vPause = VarId("pause");   // instance variable ids may be resolved after the first builtin call
        if (g_vPause < 0) return;
        LogLine("GUI: pause var id %d", g_vPause);
    }
    if (!self) return;
    RValue* v = InstVar(self, g_vPause);
    if (!v || !rv_is_number(*v)) return;
    double p = rv_num(*v);
    if (p != g_pauseVal && g_cfg.logHud) LogLine("o_Game_Control.pause %g -> %g", g_pauseVal, p);
    g_pauseVal = p;
    g_paused = p != -1;   // its Draw GUI draws the HUD while pause == -1
}

// x range [l, r] covers the whole GUI width (never in rooms without views: those stay a clean 16:9 picture)
static inline bool FullWidth(double l, double r) {
    return !g_pillar && l <= 1 && r >= g_gui.reqW - 1;
}

// Widen [l, r] (a full-width fill) to the whole window: scale around its centre.
static inline double WidenFactor(double l, double r) {
    double w = r - l;
    return w > 0 ? (w + 2 * g_gui.margin + 4) / w : 1;
}

// An image with the window's aspect (a capture of the screen) can cover the whole window.
static inline bool ScreenAspect(double w, double h) {
    return w > 0 && h > 0 && g_gui.ch > 0 && fabs(w / h - (double)g_gui.cw / g_gui.ch) < 0.01;
}

// A sprite drawn over [l, r] that may be widened to the whole window.
static bool Widenable(const SprInfo& s, double l, double r) {
    if (!FullWidth(l, r) || s.w <= 0) return false;
    return s.w <= 64            // a small sprite stretched = a fill
        || s.overlay            // vignette
        || ScreenAspect(s.w, s.h);
}

// How far the gameplay HUD moves out (GUI units).
static double HudShift() {
    if (g_pillar) return 0;
    double m = g_gui.margin;
    if (g_cfg.hudAspect > 0) {
        double lim = (g_gui.reqH * g_cfg.hudAspect - g_gui.reqW) / 2;
        if (lim < m) m = lim > 0 ? lim : 0;
    }
    return m * g_cfg.hudPos;
}

// x offset for a HUD element over [l, r]: left half out to the left, right half to the right.
static int g_textDepth = 0;   // inside draw_text_scribble: its own draws follow the text's x

static double HudDx(const Caller& c, double l, double r) {
    if (g_paused || g_textDepth > 0 || (!c.gameControl && !c.script)) return 0;
    double mid = g_gui.reqW / 2;
    double dx = r <= mid ? -HudShift() : l >= mid ? HudShift() : 0;
    if (dx == 0 || !FromGameControl(c)) return 0;
    return dx;
}

// ---------------------------------------------------------------------------------------
// Parked GUI (checklist row 4): menus and pop-ups may park or slide their parts in from beyond
// the 16:9 edges - hidden by the screen edge in the original, visible on the extra sides here.
// A draw lying fully outside the 16:9 GUI area is skipped, except for the HUD and objects that
// place their GUI from their own world position (speech bubbles, shop/map pop-ups, pointers: they
// may legitimately stand on the sides; static list = GUI draw events reading x, 2026-12-15 sweep).
static const char* const kNetExempt[] = {
    "o_Game_Control", "o_boss_rush_menu", "o_kendra_boomerang",
    "o_Map_Draw",   // the map scrolls over the whole window, its icons go with it (1.2.0)
    "o_map_popp", "o_rat_shop", "oNumberofItems",
    "oTextBox", "o_confirm_buy", "o_equip_backup", "o_shop", "o_shrine_select", "o_text_choice",
};
static int g_netSkipped = 0;

static bool NetObjectExempt(const char* fn) {
    if (!fn || strncmp(fn, "Object_", 7) != 0) return true;   // unknown caller: leave it alone
    const char* obj = fn + 7;
    for (const char* e : kNetExempt) if (!strncmp(obj, e, strlen(e))) return true;
    return false;
}

static bool ParkedOff(void* ra, const Caller& c, double l, double r, int spr, const char* kind) {
    if (c.gameControl || g_gui.margin < 1 || g_textDepth > 0) return false;
    if (r > 0.5 && l < g_gui.reqW - 0.5) return false;                                // touches the 16:9 area
    if (r < -g_gui.margin - 2 || l > g_gui.reqW + g_gui.margin + 2) return false;     // off the window anyway
    static std::unordered_map<void*, bool> exempt;   // per call site (scripts: per first event on the stack)
    bool ex;
    if (!c.script) {
        auto it = exempt.find(ra);
        if (it != exempt.end()) ex = it->second;
        else ex = exempt[ra] = NetObjectExempt(c.name);
    } else {
        ex = NetObjectExempt(GmlObjectEventOnStack(3));
    }
    if (ex) return false;
    g_netSkipped++;
    static std::unordered_set<std::string> seen;
    char key[200];
    snprintf(key, sizeof key, "%s|%s|%d", c.name, kind, spr);
    if (seen.size() < 200 && seen.insert(key).second)
        LogLine("[net] skipped %s %s spr %d (%s) at x %.0f..%.0f - outside the 16:9 GUI", c.name, kind, spr,
            spr >= 0 ? Spr(spr).name.c_str() : "-", l, r);
    return true;
}

// ---------------------------------------------------------------------------------------
// Draw fast paths (YYC calls them directly, not through the builtin table)

typedef void (*FnRect)(float x1, float y1, float x2, float y2, bool outline);
static FnRect oRect;
static void D_Rect(float x1, float y1, float x2, float y2, bool outline) {
    UwTick();
    if (double w = WideTarget()) {
        float l = x1 < x2 ? x1 : x2, r = x1 < x2 ? x2 : x1;
        if (!outline && FullWidth(l, r)) { float e = (float)(2 * w + 2); if (x1 <= x2) { x1 -= 1; x2 += e; } else { x2 -= 1; x1 += e; } }
        else { x1 += (float)w; x2 += (float)w; }
    } else if (InGui()) {
        void* ra = _ReturnAddress();
        float l = x1 < x2 ? x1 : x2, r = x1 < x2 ? x2 : x1;
        HudLog("rect", ra, -1, "%g,%g %g,%g%s", x1, y1, x2, y2, outline ? " outline" : "");
        const Caller& c = CallerOf(ra);
        if (!outline && FullWidth(l, r)) {
            float m = (float)g_gui.margin + 2;
            if (x1 <= x2) { x1 -= m; x2 += m; } else { x2 -= m; x1 += m; }
        } else {
            if (ParkedOff(ra, c, l, r, -1, "rect")) return;
            float dx = (float)HudDx(c, l, r);
            x1 += dx; x2 += dx;
        }
    }
    oRect(x1, y1, x2, y2, outline);
}

typedef void (*FnSprExt)(void* self, int spr, float sub, float x, float y, float xs, float ys, float rot, int col, float alpha);
static FnSprExt oSprExt;
static void D_SprExt(void* self, int spr, float sub, float x, float y, float xs, float ys, float rot, int col, float alpha) {
    UwTick();
    if (Tracing() && !InGui()) TraceWorld(_ReturnAddress(), spr, x, y, "spr_ext");
    if (double w = WideTarget()) {
        x += (float)w;
    } else if (InGui()) {
        void* ra = _ReturnAddress();
        const Caller& c = CallerOf(ra);
        if (c.gameControl) TrackPause(self);
        const SprInfo& s = Spr(spr);
        double x0 = x - s.xo * xs, x1 = x0 + s.w * xs;
        double l = x0 < x1 ? x0 : x1, r = x0 < x1 ? x1 : x0;
        HudLog("spr_ext", ra, spr, "at %g,%g scale %g,%g rot %g a %g -> x %g..%g (w %g)", x, y, xs, ys, rot, alpha, l, r, s.w);
        if (rot == 0 && Widenable(s, l, r)) {
            double cx = (l + r) / 2, k = WidenFactor(l, r);
            x = (float)(cx + (x - cx) * k);
            xs = (float)(xs * k);
        } else {
            if (ParkedOff(ra, c, l, r, spr, "spr_ext")) return;
            x += (float)HudDx(c, l, r);
        }
    }
    oSprExt(self, spr, sub, x, y, xs, ys, rot, col, alpha);
}

typedef void (*FnSpr)(void* self, int spr, float sub, float x, float y);
static FnSpr oSpr;
static void D_Spr(void* self, int spr, float sub, float x, float y) {
    UwTick();
    if (Tracing() && !InGui()) TraceWorld(_ReturnAddress(), spr, x, y, "spr");
    if (double w = WideTarget()) {
        x += (float)w;
    } else if (InGui()) {
        void* ra = _ReturnAddress();
        const Caller& c = CallerOf(ra);
        if (c.gameControl) TrackPause(self);
        const SprInfo& s = Spr(spr);
        double l = x - s.xo, r = l + s.w;
        HudLog("spr", ra, spr, "at %g,%g -> x %g..%g", x, y, l, r);
        if (ParkedOff(ra, c, l, r, spr, "spr")) return;
        x += (float)HudDx(c, l, r);
    }
    oSpr(self, spr, sub, x, y);
}

typedef void (*FnSprPart)(void* self, int spr, int sub, float left, float top, float w, float h, float x, float y);
static FnSprPart oSprPart;
static void D_SprPart(void* self, int spr, int sub, float left, float top, float w, float h, float x, float y) {
    UwTick();
    if (double w = WideTarget()) {
        x += (float)w;
    } else if (InGui()) {
        void* ra = _ReturnAddress();
        const Caller& c = CallerOf(ra);
        if (c.gameControl) TrackPause(self);
        HudLog("spr_part", ra, spr, "part %g,%g %gx%g at %g,%g", left, top, w, h, x, y);
        if (ParkedOff(ra, c, x, x + w, spr, "spr_part")) return;
        x += (float)HudDx(c, x, x + w);
    }
    oSprPart(self, spr, sub, left, top, w, h, x, y);
}

// gml_Script_draw_text_scribble(x, y, string, ...) - the game's text drawing
typedef RValue* (*FnScript)(void* self, void* other, RValue* result, int argc, RValue** args);
static FnScript oTextScribble;
static RValue* D_TextScribble(void* self, void* other, RValue* result, int argc, RValue** args) {
    UwTick();
    if (InGui() && argc >= 2 && args && args[0] && args[1] && rv_is_number(*args[0])) {
        void* ra = _ReturnAddress();
        const Caller& c = CallerOf(ra);
        if (c.gameControl) TrackPause(self);
        double x = rv_num(*args[0]);
        HudLog("text", ra, -1, "at %s,%s %s", FormatRV(*args[0]).c_str(), FormatRV(*args[1]).c_str(),
            argc >= 3 && args[2] ? FormatRV(*args[2]).c_str() : "");
        double dx = HudDx(c, x - 150, x + 150);   // text extent unknown: a point with some room
        if (dx != 0 && argc <= 16) {
            RValue nx = *args[0];
            rv_set_real(nx, x + dx);
            RValue* a[16];
            for (int i = 0; i < argc; i++) a[i] = args[i];
            a[0] = &nx;   // a copy: the caller's value stays as it is
            g_textDepth++;
            RValue* res = oTextScribble(self, other, result, argc, a);
            g_textDepth--;
            return res;
        }
    }
    g_textDepth++;
    RValue* res = oTextScribble(self, other, result, argc, args);
    g_textDepth--;
    return res;
}

// ---------------------------------------------------------------------------------------
// Pillarboxed GUI: the Boss Rush menu lays its panels out past the screen edges on purpose (a
// carousel cut by the 16:9 frame). After its Draw GUI the side areas are painted black.

static TRoutine fGetColour, fSetColour, fGetAlpha, fSetAlpha;

static void SideBars() {
    if (!fGetColour || !fSetColour || !fGetAlpha || !fSetAlpha || !oRect) return;
    RValue col = rv_real(0), alpha = rv_real(1), r = rv_real(0);
    fGetColour(&col, nullptr, nullptr, 0, nullptr);
    fGetAlpha(&alpha, nullptr, nullptr, 0, nullptr);
    RValue black = rv_real(0), one = rv_real(1);
    fSetColour(&r, nullptr, nullptr, 1, &black);
    fSetAlpha(&r, nullptr, nullptr, 1, &one);
    float m = (float)g_gui.margin + 4, w = (float)g_gui.reqW, h = (float)g_gui.reqH;
    oRect(-m, -4, -1, h + 4, false);   // a filled rectangle covers x1..x2 inclusive
    oRect(w, -4, w + m, h + 4, false);
    fSetColour(&r, nullptr, nullptr, 1, &col);
    fSetAlpha(&r, nullptr, nullptr, 1, &alpha);
}

typedef void (*FnEvent)(void* self, void* other);
static FnEvent oBossRushGui;
static void D_BossRushGui(void* self, void* other) {
    oBossRushGui(self, other);
    if (InGui()) SideBars();
}

// ---------------------------------------------------------------------------------------
// Draw builtins called through the table

static Hook* hStretched;
static Hook* hStretchedExt;
static Hook* hRectColour;
static Hook* hSurface;
static Hook* hSurfaceExt;
static Hook* hSurfaceStretched;
static Hook* hSurfaceStretchedExt;
static Hook* hSprGeneral;
static Hook* hSprPartExt;
static Hook* hSprTiled;
static Hook* hSprTiledExt;

// Return address in the gml code that called the builtin (through the call helper).
static void* GmlReturnAddress() {
    void* frames[8];
    USHORT n = RtlCaptureStackBackTrace(2, 8, frames, nullptr);
    for (USHORT i = 0; i < n; i++) if (GmlFuncOf(frames[i])) return frames[i];
    return nullptr;
}

static const Caller kUnknown{ "?", false, false };
static inline const Caller& CallerAt(void* ra) { return ra ? CallerOf(ra) : kUnknown; }

static inline bool Num(int argc, RValue* args, std::initializer_list<int> idx) {
    for (int i : idx) if (i >= argc || !rv_is_number(args[i])) return false;
    return true;
}

static inline void AddX(RValue& v, double dx) { if (dx != 0) rv_set_real(v, rv_num(v) + dx); }

// draw_sprite_stretched(spr, sub, x, y, w, h) / _ext(..., col, alpha)
static void StretchedCommon(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args) {
    UwTick();
    if (InGui() && Num(argc, args, { 0, 2, 4 })) {
        void* ra = GmlReturnAddress();
        int spr = (int)rv_num(args[0]);
        HudLog(h->name, ra, spr, "(%s)", FormatArgs(argc, args).c_str());
        double x = rv_num(args[2]), w = rv_num(args[4]);
        double l = w >= 0 ? x : x + w, rr = w >= 0 ? x + w : x;
        if (Widenable(Spr(spr), l, rr)) {
            double m = g_gui.margin + 2;
            rv_set_real(args[2], w >= 0 ? x - m : x + m);
            rv_set_real(args[4], w >= 0 ? w + 2 * m : w - 2 * m);
        } else {
            if (ParkedOff(ra, CallerAt(ra), l, rr, spr, h->name)) return;
            AddX(args[2], HudDx(CallerAt(ra), l, rr));
        }
    }
    CallOrig(h, r, self, other, argc, args);
}
static void H_Stretched(RValue* r, void* s, void* o, int n, RValue* a) { StretchedCommon(hStretched, r, s, o, n, a); }
static void H_StretchedExt(RValue* r, void* s, void* o, int n, RValue* a) { StretchedCommon(hStretchedExt, r, s, o, n, a); }

// draw_rectangle_colour(x1, y1, x2, y2, c1, c2, c3, c4, outline)
static Hook* hRectColor;
static void RectCommon(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args) {
    UwTick();
    if (InGui() && Num(argc, args, { 0, 2 })) {
        void* ra = GmlReturnAddress();
        HudLog(h->name, ra, -1, "(%s)", FormatArgs(argc, args).c_str());
        bool outline = argc >= 9 && rv_is_number(args[8]) && rv_num(args[8]) != 0;
        double x1 = rv_num(args[0]), x2 = rv_num(args[2]);
        double l = x1 < x2 ? x1 : x2, rr = x1 < x2 ? x2 : x1;
        if (!outline && FullWidth(l, rr)) {
            double m = g_gui.margin + 2;
            if (x1 <= x2) { x1 -= m; x2 += m; } else { x2 -= m; x1 += m; }
            rv_set_real(args[0], x1); rv_set_real(args[2], x2);
        } else {
            if (ParkedOff(ra, CallerAt(ra), l, rr, -1, h->name)) return;
            double dx = HudDx(CallerAt(ra), l, rr);
            AddX(args[0], dx); AddX(args[2], dx);
        }
    }
    CallOrig(h, r, self, other, argc, args);
}
static void H_RectColour(RValue* r, void* s, void* o, int n, RValue* a) { RectCommon(hRectColour, r, s, o, n, a); }
static void H_RectColor(RValue* r, void* s, void* o, int n, RValue* a) { RectCommon(hRectColor, r, s, o, n, a); }

// draw_surface(surf, x, y) / _ext(surf, x, y, xs, ys, rot, col, alpha)
// draw_surface_stretched(surf, x, y, w, h) / _ext(..., col, alpha)
static void SurfaceCommon(Hook* h, bool stretched, bool scaled, RValue* r, void* self, void* other, int argc, RValue* args) {
    UwTick();
    // Widened surface (transition in the GUI, darkness in the world): draw it so that its original
    // part lands where the game put it.
    if (!g_wide.empty() && argc >= 3 && Num(argc, args, { 1, 2 })) {
        auto wide = g_wide.find((int)rv_num(args[0]));
        if (wide != g_wide.end()) {
            double e = wide->second, xs = 1, rot = 0;
            if (stretched && Num(argc, args, { 3 })) {
                double sw = CallNum1(fSurfW, args[0]), orig = sw - 2 * e;
                if (orig > 0) {
                    xs = rv_num(args[3]) / orig;
                    rv_set_real(args[3], rv_num(args[3]) * sw / orig);
                }
            } else if (scaled && Num(argc, args, { 3 })) {
                xs = rv_num(args[3]);
                if (argc >= 6 && rv_is_number(args[5])) rot = rv_num(args[5]) * 3.14159265358979323846 / 180;
            }
            rv_set_real(args[1], rv_num(args[1]) - e * xs * cos(rot));
            rv_set_real(args[2], rv_num(args[2]) + e * xs * sin(rot));
            CallOrig(h, r, self, other, argc, args);
            return;
        }
    }
    if (InGui() && argc >= 3 && Num(argc, args, { 1, 2 })) {
        void* ra = GmlReturnAddress();
        HudLog(h->name, ra, -1, "(%s)", FormatArgs(argc, args).c_str());
        double sw = CallNum1(fSurfW, args[0]), sh = CallNum1(fSurfH, args[0]);
        double x = rv_num(args[1]), w = sw;
        if (stretched && Num(argc, args, { 3 })) w = rv_num(args[3]);
        else if (scaled && Num(argc, args, { 3 })) w = sw * rv_num(args[3]);
        double l = w >= 0 ? x : x + w, rr = w >= 0 ? x + w : x;
        bool rotated = scaled && argc >= 6 && rv_is_number(args[5]) && rv_num(args[5]) != 0;
        if (!rotated && FullWidth(l, rr) && ScreenAspect(sw, sh) && (stretched || scaled)) {
            double k = WidenFactor(l, rr), cx = (l + rr) / 2;
            rv_set_real(args[1], cx + (x - cx) * k);
            rv_set_real(args[3], rv_num(args[3]) * k);
        } else {
            AddX(args[1], HudDx(CallerAt(ra), l, rr));
        }
    }
    CallOrig(h, r, self, other, argc, args);
}
static void H_Surface(RValue* r, void* s, void* o, int n, RValue* a) { SurfaceCommon(hSurface, false, false, r, s, o, n, a); }
static void H_SurfaceExt(RValue* r, void* s, void* o, int n, RValue* a) { SurfaceCommon(hSurfaceExt, false, true, r, s, o, n, a); }
static void H_SurfaceStretched(RValue* r, void* s, void* o, int n, RValue* a) { SurfaceCommon(hSurfaceStretched, true, false, r, s, o, n, a); }
static void H_SurfaceStretchedExt(RValue* r, void* s, void* o, int n, RValue* a) { SurfaceCommon(hSurfaceStretchedExt, true, false, r, s, o, n, a); }

// draw_sprite_part_ext(spr, sub, left, top, w, h, x, y, xs, ys, col, alpha)
// draw_sprite_general(spr, sub, left, top, w, h, x, y, xs, ys, rot, c1, c2, c3, c4, alpha)
static void PartCommon(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args) {
    UwTick();
    if (InGui() && Num(argc, args, { 0, 4, 6, 8 })) {
        void* ra = GmlReturnAddress();
        HudLog(h->name, ra, (int)rv_num(args[0]), "(%s)", FormatArgs(argc, args).c_str());
        double x = rv_num(args[6]), w = rv_num(args[4]) * rv_num(args[8]);
        double l = w >= 0 ? x : x + w, rr = w >= 0 ? x + w : x;
        if (ParkedOff(ra, CallerAt(ra), l, rr, (int)rv_num(args[0]), h->name)) return;
        AddX(args[6], HudDx(CallerAt(ra), l, rr));
    }
    CallOrig(h, r, self, other, argc, args);
}
static void H_SprGeneral(RValue* r, void* s, void* o, int n, RValue* a) { PartCommon(hSprGeneral, r, s, o, n, a); }
static void H_SprPartExt(RValue* r, void* s, void* o, int n, RValue* a) { PartCommon(hSprPartExt, r, s, o, n, a); }

// draw_line(x1, y1, x2, y2) / draw_line_colour(..., c1, c2) / draw_line_width(x1, y1, x2, y2, w) / _colour(...)
static void LineCommon(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args) {
    UwTick();
    if (InGui() && Num(argc, args, { 0, 2 })) {
        void* ra = GmlReturnAddress();
        HudLog(h->name, ra, -1, "(%s)", FormatArgs(argc, args).c_str());
        double x1 = rv_num(args[0]), x2 = rv_num(args[2]);
        double dx = HudDx(CallerAt(ra), x1 < x2 ? x1 : x2, x1 < x2 ? x2 : x1);
        AddX(args[0], dx); AddX(args[2], dx);
    }
    CallOrig(h, r, self, other, argc, args);
}
static Hook* hLine;
static Hook* hLineColour;
static Hook* hLineWidth;
static Hook* hLineWidthColour;
static void H_Line(RValue* r, void* s, void* o, int n, RValue* a) { LineCommon(hLine, r, s, o, n, a); }
static void H_LineColour(RValue* r, void* s, void* o, int n, RValue* a) { LineCommon(hLineColour, r, s, o, n, a); }
static void H_LineWidth(RValue* r, void* s, void* o, int n, RValue* a) { LineCommon(hLineWidth, r, s, o, n, a); }
static void H_LineWidthColour(RValue* r, void* s, void* o, int n, RValue* a) { LineCommon(hLineWidthColour, r, s, o, n, a); }
// American spellings are separate table entries
static Hook* hLineColor;
static Hook* hLineWidthColor;
static void H_LineColor(RValue* r, void* s, void* o, int n, RValue* a) { LineCommon(hLineColor, r, s, o, n, a); }
static void H_LineWidthColor(RValue* r, void* s, void* o, int n, RValue* a) { LineCommon(hLineWidthColor, r, s, o, n, a); }

static void LogOnly(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args) {
    UwTick();
    if (InGui() && g_cfg.logHud) HudLog(h->name, GmlReturnAddress(), -1, "(%s)", FormatArgs(argc, args).c_str());
    CallOrig(h, r, self, other, argc, args);
}
static void H_SprTiled(RValue* r, void* s, void* o, int n, RValue* a) { LogOnly(hSprTiled, r, s, o, n, a); }
static void H_SprTiledExt(RValue* r, void* s, void* o, int n, RValue* a) { LogOnly(hSprTiledExt, r, s, o, n, a); }

// ---------------------------------------------------------------------------------------
// [Debug] Debug=1 test keys:
//   F7 / F8   previous / next room of the test list ([Debug] Rooms=a,b,c replaces the built-in list)
//   F6        move the player next to the next object of [Debug] Near=o_a,o_b present in the room
//   F9        create the next object of [Debug] Spawn=o_a,o_b (default: the three transitions)
//   F10       destroy the last object F9 created
//   F3 / F11  fps.cpp: save the next pictures as .bmp / in-between pictures off and on

static std::vector<std::string> DebugList(const wchar_t* key, std::vector<std::string> def) {
    std::string v = IniDebugString(key);
    if (v.empty()) return def;
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= v.size()) {
        size_t q = v.find(',', p);
        if (q == std::string::npos) q = v.size();
        std::string t = v.substr(p, q - p);
        while (!t.empty() && t.front() == ' ') t.erase(t.begin());
        while (!t.empty() && t.back() == ' ') t.pop_back();
        if (!t.empty()) out.push_back(t);
        p = q + 1;
    }
    return out;
}

// A string argument for a builtin (the runtime never frees it: huge ref count).
static RValue DebugStr(const char* text) {
    static RefString pool[16];
    static int next = 0;
    RefString& rs = pool[next++ % 16];
    rs.str = text; rs.refCount = 1 << 28; rs.size = (int)strlen(text);
    RValue r; r.i64 = 0; r.rstr = &rs; r.flags = 0; r.kind = VALUE_STRING;
    return r;
}

static int ObjectIndex(const char* name) {
    TRoutine fName = FindBuiltin("object_get_name"), fExists = FindBuiltin("object_exists");
    if (!fName || !fExists) return -1;
    int misses = 0;
    for (int i = 0; i < 20000 && misses < 50; i++) {
        RValue a = rv_real(i), r = rv_real(0);
        fExists(&r, nullptr, nullptr, 1, &a);
        if (!rv_is_number(r) || rv_num(r) == 0) { misses++; continue; }
        misses = 0;
        r = rv_real(0);
        fName(&r, nullptr, nullptr, 1, &a);
        if (rv_kind(r) == VALUE_STRING && r.rstr && r.rstr->str && !strcmp(r.rstr->str, name)) return i;
    }
    return -1;
}

static RValue g_lastSpawn = rv_real(-1);

static void DebugCreate(const char* objName) {
    TRoutine fCreate = FindBuiltin("instance_create_depth");
    int obj = ObjectIndex(objName);
    if (!fCreate || obj < 0 || !g_gameControl) { LogLine("debug: cannot create %s (%d)", objName, obj); return; }
    RValue r = rv_real(0);
    RValue a[4] = { rv_real(0), rv_real(0), rv_real(-15000), rv_real(obj) };
    fCreate(&r, g_gameControl, g_gameControl, 4, a);
    g_lastSpawn = r;
    LogLine("debug: created %s (object %d)", objName, obj);
}

// [Debug] SpawnAtNear=1: F9 puts the new instance on the object F6 last moved the player to (forced hits
// for the difficulty mod: projectiles that do not place themselves; 2026-12-15).
static double g_nearX = 0, g_nearY = 0;
static bool g_nearSet = false;
static void InstSet(const RValue& inst, const char* var, double v);

static void DebugSpawn() {
    static int cur = -1;
    auto list = DebugList(L"Spawn", { "o_transition", "o_transition_out", "o_transition_palace" });
    if (list.empty()) return;
    cur = (cur + 1) % (int)list.size();
    DebugCreate(list[cur].c_str());
    if (g_nearSet && !DebugList(L"SpawnAtNear", {}).empty() && rv_num(g_lastSpawn) >= 0) {
        InstSet(g_lastSpawn, "x", g_nearX); InstSet(g_lastSpawn, "y", g_nearY);
        LogLine("debug: moved it to %g,%g", g_nearX, g_nearY);
    }
}

static void DebugDestroy() {
    TRoutine fDestroy = FindBuiltin("instance_destroy");
    if (!fDestroy || !g_gameControl) return;
    RValue r = rv_real(0), a = g_lastSpawn;
    fDestroy(&r, g_gameControl, g_gameControl, 1, &a);
    LogLine("debug: destroyed the last created instance");
}

// Instance id of an object in the room ("o_name" = the first, "o_name#2" = the third).
static bool FindInstance(const char* spec, RValue& out) {
    TRoutine fFind = FindBuiltin("instance_find"), fNum = FindBuiltin("instance_number");
    std::string objName = spec;
    int nth = 0;
    size_t hash = objName.find('#');
    if (hash != std::string::npos) { nth = atoi(objName.c_str() + hash + 1); objName.resize(hash); }
    int obj = ObjectIndex(objName.c_str());
    if (!fFind || !fNum || obj < 0) return false;
    RValue n = rv_real(0), a = rv_real(obj);
    fNum(&n, g_gameControl, g_gameControl, 1, &a);
    if (!rv_is_number(n) || rv_num(n) < nth + 1) {
        LogLine("debug: %s = object %d, %g active instance(s)", spec, obj, rv_num(n));
        return false;
    }
    RValue args[2] = { rv_real(obj), rv_real(nth) };
    out = rv_real(-4);
    fFind(&out, g_gameControl, g_gameControl, 2, args);
    return true;
}

static double InstGet(const RValue& inst, const char* var) {
    TRoutine f = FindBuiltin("variable_instance_get");
    if (!f) return 0;
    RValue r = rv_real(0), a[2] = { inst, DebugStr(var) };
    f(&r, g_gameControl, g_gameControl, 2, a);
    return rv_num(r);
}
static void InstSet(const RValue& inst, const char* var, double v) {
    TRoutine f = FindBuiltin("variable_instance_set");
    if (!f) return;
    RValue r = rv_real(0), a[3] = { inst, DebugStr(var), rv_real(v) };
    f(&r, g_gameControl, g_gameControl, 3, a);
}

static void DebugNear() {
    static int cur = -1;
    auto list = DebugList(L"Near", { "o_guidenpc", "o_frognpc", "o_roy_npc", "o_skully_npc", "o_grizznpc", "o_saveshrine" });
    RValue player, target;
    if (!g_gameControl || !FindInstance("o_Player", player)) { LogLine("debug: no player"); return; }
    for (size_t k = 0; k < list.size(); k++) {
        cur = (cur + 1) % (int)list.size();
        if (!FindInstance(list[cur].c_str(), target)) continue;
        double x = InstGet(target, "x"), y = InstGet(target, "y");
        double px = InstGet(player, "x"), py = InstGet(player, "y");
        g_nearX = x; g_nearY = y; g_nearSet = true;
        InstSet(player, "x", x - 140);
        InstSet(player, "y", y + 20);
        LogLine("debug: player %g,%g moved next to %s at %g,%g (now %g,%g)", px, py, list[cur].c_str(), x, y,
            InstGet(player, "x"), InstGet(player, "y"));
        return;
    }
    LogLine("debug: none of the Near objects is in this room");
}

bool DebugTrack(double out[4]) {
    static int obj = -2, idZ = -1;
    static TRoutine fFind = nullptr;
    if (!g_gameControl) return false;
    if (obj == -2) {
        std::string n = IniDebugString(L"Track");
        obj = n.empty() ? -1 : ObjectIndex(n.c_str());
        fFind = FindBuiltin("instance_find");
    }
    if (obj < 0 || !fFind) return false;
    RValue args[2] = { rv_real(obj), rv_real(0) }, inst = rv_real(-4);
    fFind(&inst, g_gameControl, g_gameControl, 2, args);
    if (rv_num(inst) < 0) return false;
    out[0] = rv_num(inst); out[1] = InstGet(inst, "x"); out[2] = InstGet(inst, "y"); out[3] = InstGet(inst, "z");
    return true;
}

// Debug: F7 / F8 = previous / next room of a test list (room_goto).
static const std::vector<std::string> kTestRooms = {
    "rm_intro", "rm_credits", "rm_choose_language", "ACutscene_1", "rm_cs2", "rm_endcs0", "rm_endcs1",
    "rm_endcs2", "rm_endcs3", "rm_endcs4", "rm_credits2", "BossRushMenu", "Rush_End", "r_expire",
    "AO_10", "AB_2", "AB_2End", "AA_15", "AK_6", "AN_36", "AZ_End", "AO_5", "AN_45", "AE_13", "AM_0", "AF_1", "AS_23",
    "AX_2", "AR_21", "AL_9", "AY_2", "AA_24", "AT_Boss", "AK_Boss", "A1_1", "ATheatre1", "ATheatreBoss",
};
static int RoomIndex(const char* name) {
    TRoutine fName = FindBuiltin("room_get_name"), fExists = FindBuiltin("room_exists");
    if (!fName || !fExists) return -1;
    for (int i = 0; i < 2000; i++) {
        RValue a = rv_real(i), r = rv_real(0);
        fExists(&r, nullptr, nullptr, 1, &a);
        if (!rv_is_number(r) || rv_num(r) == 0) break;
        r = rv_real(0);
        fName(&r, nullptr, nullptr, 1, &a);
        if (rv_kind(r) == VALUE_STRING && r.rstr && r.rstr->str && !strcmp(r.rstr->str, name)) return i;
    }
    return -1;
}
static void DebugRoom(int step) {
    static int cur = -1;
    auto list = DebugList(L"Rooms", kTestRooms);
    const int n = (int)list.size();
    if (!n) return;
    cur = ((cur + step) % n + n) % n;
    int idx = RoomIndex(list[cur].c_str());
    TRoutine fGoto = FindBuiltin("room_goto");
    if (idx < 0 || !fGoto) { LogLine("debug: no room %s", list[cur].c_str()); return; }
    RValue r = rv_real(0), a = rv_real(idx);
    fGoto(&r, g_gameControl, g_gameControl, 1, &a);
    LogLine("debug: room_goto %s (%d)", list[cur].c_str(), idx);
}

// Debug: F5 = player death for the death screen: global [Debug] Kill= (default player_health) -> 0.
static void DebugKill() {
    auto list = DebugList(L"Kill", { "player_health" });
    for (auto& n : list) {
        int id = VarId(n.c_str());
        RValue* v = GlobalVar(id);
        if (!v || !rv_is_number(*v)) continue;
        LogLine("debug: global %s %g -> 0", n.c_str(), rv_num(*v));
        rv_set_real(*v, 0);
        return;
    }
    LogLine("debug: no Kill variable found");
}

// Debug: F4 = next Camera Zoom option ([Debug] Zoom=0,1,2,3 option indexes) through the game's own
// gml_Script_change_zoom, as the options menu does; the cam lines show the resulting view.
static void DebugZoom() {
    static int cur = -1;
    auto list = DebugList(L"Zoom", { "0", "1", "2", "3", "4" });
    auto f = (RValue * (*)(void*, void*, RValue*, int, RValue**))GmlFuncAddr("Script_change_zoom");
    if (!f || list.empty() || !g_gameControl) { LogLine("debug: change_zoom not callable"); return; }
    cur = (cur + 1) % (int)list.size();
    RValue res = rv_real(0), arg = rv_real(atof(list[cur].c_str()));
    RValue* args[1] = { &arg };
    f(g_gameControl, g_gameControl, &res, 1, args);
    LogLine("debug: change_zoom(%s) -> zoom_set %g", list[cur].c_str(), GlobalNum(VarId("zoom_set"), -1));
}

// The keys go through the game window's procedure (the game's main thread, between frames), so
// they also work in rooms where nothing passes the draw hooks.
static WNDPROC g_prevWndProc = nullptr;
static LRESULT CALLBACK DebugWndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lp & (1 << 30))) {   // first press, not auto-repeat (F10 is a "system" key)
        switch (wp) {
        case VK_F3: FpsDebugCapture(); break;
        case VK_F4: DebugZoom(); break;
        case VK_F5: DebugKill(); break;
        case VK_F6: DebugNear(); break;
        case VK_F7: DebugRoom(-1); break;
        case VK_F8: DebugRoom(1); break;
        case VK_F9: DebugSpawn(); break;
        case VK_F10: DebugDestroy(); return 0;
        case VK_F11: FpsDebugToggle(); break;
        }
    }
    return CallWindowProcW(g_prevWndProc, w, msg, wp, lp);
}

void GuiDebugKeys() {
    if (g_prevWndProc) return;
    HWND w = GameWindow();
    if (!w) return;
    g_prevWndProc = (WNDPROC)SetWindowLongPtrW(w, GWLP_WNDPROC, (LONG_PTR)DebugWndProc);
    LogLine("debug keys: F3 save pictures, F4 zoom option, F5 kill, F6 near object, F7/F8 room, F9 spawn, F10 destroy spawned, F11 in-between pictures off/on");
}

// ---------------------------------------------------------------------------------------
// Setup

// Built-in variable getter registered under `name` (lea rdx,getter ... lea rcx,"name"), whose code
// is `mov [r8+0Ch],0; mov al,1; movd xmm0,[global]`: returns the global it reads.
static const int* FindVarGlobal(const char* name) {
    uint8_t* f = FindVarGetter(name);
    static const uint8_t sig[] = { 0x41, 0xC7, 0x40, 0x0C, 0, 0, 0, 0, 0xB0, 0x01, 0x66, 0x0F, 0x6E, 0x05 };
    if (!f || memcmp(f, sig, sizeof sig) != 0) return nullptr;
    uint8_t* g = f + 18 + *(int32_t*)(f + 14);
    return g_mod.InData((uintptr_t)g) ? (const int*)g : nullptr;
}

void GuiRegister() {
    hGuiSize = AddHook("display_set_gui_size", H_GuiSize, LOG_RARE);
    hGuiMax = ResolveOnly("display_set_gui_maximize");
    hStretched = AddHook("draw_sprite_stretched", H_Stretched, LOG_NONE);
    hStretchedExt = AddHook("draw_sprite_stretched_ext", H_StretchedExt, LOG_NONE);
    hRectColour = AddHook("draw_rectangle_colour", H_RectColour, LOG_NONE);
    hSurface = AddHook("draw_surface", H_Surface, LOG_NONE);
    hSurfaceExt = AddHook("draw_surface_ext", H_SurfaceExt, LOG_NONE);
    hSurfaceStretched = AddHook("draw_surface_stretched", H_SurfaceStretched, LOG_NONE);
    hSurfaceStretchedExt = AddHook("draw_surface_stretched_ext", H_SurfaceStretchedExt, LOG_NONE);
    hSprGeneral = AddHook("draw_sprite_general", H_SprGeneral, LOG_NONE);
    hSprPartExt = AddHook("draw_sprite_part_ext", H_SprPartExt, LOG_NONE);
    hSprTiled = AddHook("draw_sprite_tiled", H_SprTiled, LOG_NONE);
    hSprTiledExt = AddHook("draw_sprite_tiled_ext", H_SprTiledExt, LOG_NONE);
    hSurfCreate = AddHook("surface_create", H_SurfCreate, LOG_NONE);
    hSurfFree = AddHook("surface_free", H_SurfFree, LOG_NONE);
    hSurfSetTarget = AddHook("surface_set_target", H_SurfSetTarget, LOG_NONE);
    hLine = AddHook("draw_line", H_Line, LOG_NONE);
    hLineColour = AddHook("draw_line_colour", H_LineColour, LOG_NONE);
    hLineWidth = AddHook("draw_line_width", H_LineWidth, LOG_NONE);
    hLineWidthColour = AddHook("draw_line_width_colour", H_LineWidthColour, LOG_NONE);
    hLineColor = AddHook("draw_line_color", H_LineColor, LOG_NONE);
    hLineWidthColor = AddHook("draw_line_width_color", H_LineWidthColor, LOG_NONE);
    hRectColor = AddHook("draw_rectangle_color", H_RectColor, LOG_NONE);

    g_evType = FindVarGlobal("event_type");
    g_evNum = FindVarGlobal("event_number");
    if (!g_evType || !g_evNum) LogLine("NOT found: current event globals - GUI fills/HUD stay as they are");

    uint8_t* b = g_mod.base;
    // Fast paths (YYC calls these runner functions directly). The addresses are this build's; each is
    // byte-checked first (another build: "NOT hooked", that part stays vanilla).
    bool fast = !SimHas("miss:fastpaths") && g_mod.textSize > 0x1480000;
    if (!fast) LogLine("NOT hooked: draw fast paths (Simulate=miss:fastpaths or other build)");
    // surface_set_target fast path: mov edx,ecx; xor ecx,ecx; jmp rel32; int3 x7
    uint8_t* sst = fast ? b + 0x147F3C0 : nullptr;
    if (sst && !memcmp(sst, "\x8B\xD1\x33\xC9\xE9", 5)) {
        g_setTarget = (FnSetTarget)(sst + 9 + *(int32_t*)(sst + 5));
        if (!PatchJump(sst, "8B D1 33 C9 E9 ?? ?? ?? ?? CC CC CC CC CC CC CC", 16, (void*)D_SetTargetFast, "surface_set_target")) g_setTarget = nullptr;
    } else LogLine("NOT hooked: surface_set_target (bytes differ - other game version?)");
    if (fast) {
        oRect = (FnRect)InlineHook(b + 0x145EF30, "48 83 EC 58 0F B6 84 24 80 00 00 00 88 44 24 40", 16, (void*)D_Rect, "draw_rectangle");
        oSprExt = (FnSprExt)InlineHook(b + 0x147F120, "48 89 5C 24 10 57 48 83 EC 70 0F 29 74 24 60", 15, (void*)D_SprExt, "draw_sprite_ext");
        oSpr = (FnSpr)InlineHook(b + 0x147F0A0, "40 53 48 83 EC 40 0F 29 74 24 30 0F 57 C0", 14, (void*)D_Spr, "draw_sprite");
    }
    // YYC script prologue: mov [rsp+10h],rbx; mov [rsp+18h],r8; push rbp; push rsi; push rdi; push r12
    oTextScribble = (FnScript)InlineHook((uint8_t*)GmlFuncAddr("Script_draw_text_scribble"),
        "48 89 5C 24 10 4C 89 44 24 18 55 56 57 41 54", 15, (void*)D_TextScribble, "draw_text_scribble");
    // mov rax,rsp; mov [rax+10h],rdx; push rbp; push rbx; push rsi; push rdi; push r12; push r13
    oBossRushGui = (FnEvent)InlineHook((uint8_t*)GmlFuncAddr("Object_o_boss_rush_menu_Draw_64"),
        "48 8B C4 48 89 50 10 55 53 56 57 41 54 41 55", 15, (void*)D_BossRushGui, "Boss Rush menu GUI");
    if (fast) oSprPart = (FnSprPart)InlineHook(b + 0x147F230, "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 70", 15, (void*)D_SprPart, "draw_sprite_part");
    // on-screen clamps of world-anchored GUI elements (x only; y keeps the game's limits)
    WidenClamps("Object_oTextBox_Draw_64", 300, 1620);          // speech bubbles
    WidenClamps("Object_oNumberofItems_Draw_64", 300, 1620);    // item count bubble
    WidenClamps("Object_o_map_popp_Draw_64", 400, 1500);        // map pop-up
    WidenClamps("Object_o_rat_shop_Draw_64", 400, 1500);        // shop bubbles
    WidenClamps("Object_o_rat_shop1077_Draw_64", 400, 1500);
    WidenClamps("Object_o_kendra_boomerang_Draw_64", 80, 1840); // off-screen pointer
}

// surface_reset_target -> the runner's pop function: push rbx; sub rsp,0A0h; mov r8d,[stack size]
static const int* FindTargetStackSize() {
    uint8_t* f = (uint8_t*)FindBuiltin("surface_reset_target");
    if (!f || !g_mod.InText((uintptr_t)f)) return nullptr;
    static const uint8_t sig[] = { 0x40, 0x53, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x8B, 0x05 };
    for (int i = 0; i < 0x40; i++) {
        if (f[i] != 0xE8) continue;
        uint8_t* t = f + i + 5 + *(int32_t*)(f + i + 1);
        if (!g_mod.InText((uintptr_t)t) || memcmp(t, sig, sizeof sig) != 0) continue;
        uint8_t* g = t + 16 + *(int32_t*)(t + 12);
        if (!g_mod.InData((uintptr_t)g)) continue;
        // ... lea rsi,[stack]; imul; lea rcx,[slot 3]; add; lea r9,[slot 0]: the bound targets array
        if (!memcmp(t + 0x2A, "\x48\x8D\x35", 3) && !memcmp(t + 0x38, "\x48\x8D\x0D", 3) && !memcmp(t + 0x42, "\x4C\x8D\x0D", 3)) {
            uint8_t* s0 = t + 0x49 + *(int32_t*)(t + 0x45);
            uint8_t* s3 = t + 0x3F + *(int32_t*)(t + 0x3B);
            if (g_mod.InData((uintptr_t)s0) && s3 == s0 + 12) g_rtCurrent = (const int*)s0;
        }
        return (const int*)g;
    }
    return nullptr;
}

void GuiReady() {
    g_rtDepth = FindTargetStackSize();
    if (!g_rtDepth) LogLine("NOT found: render target stack - GUI fills/HUD stay as they are");
    else if (!g_rtCurrent || SimHas("miss:rtcurrent")) { g_rtCurrent = nullptr; LogLine("NOT found: bound render target - wide surfaces trust surface_set_target only"); }
    fSprW = FindBuiltin("sprite_get_width");
    fSprH = FindBuiltin("sprite_get_height");
    fSprXo = FindBuiltin("sprite_get_xoffset");
    fSprYo = FindBuiltin("sprite_get_yoffset");
    fSprName = FindBuiltin("sprite_get_name");
    fSurfW = FindBuiltin("surface_get_width");
    fGetColour = FindBuiltin("draw_get_colour");
    fSetColour = FindBuiltin("draw_set_colour");
    fGetAlpha = FindBuiltin("draw_get_alpha");
    fSetAlpha = FindBuiltin("draw_set_alpha");
    if (!fGetColour || !fSetColour || !fGetAlpha || !fSetAlpha) LogLine("NOT found: draw colour builtins (Boss Rush side bars off)");
    fSurfH = FindBuiltin("surface_get_height");
    g_vPause = VarId("pause");
    LogLine("GUI: pause var id %d", g_vPause);
    if (g_cfg.debug) {   // [Debug] Rva=Object_x_Draw_64,Script_y: code addresses for static analysis
        for (auto& n : DebugList(L"Rva", {})) {
            void* a = GmlFuncAddr(n.c_str());
            LogLine("debug: %s rva 0x%llx", n.c_str(), a ? (unsigned long long)((uint8_t*)a - (uint8_t*)GetModuleHandleW(nullptr)) : 0ull);
        }
        for (auto& n : DebugList(L"Owner", {})) {   // [Debug] Owner=13d620f,a7c334: gml function containing each rva
            uint8_t* at = (uint8_t*)GetModuleHandleW(nullptr) + strtoull(n.c_str(), nullptr, 16);
            const char* f = GmlFuncOf(at);
            LogLine("debug: rva %s is in %s", n.c_str(), f ? f : "?");
        }
    }
    LogLine("GUI: event globals %s, target stack %s, draw hooks rect %d spr_ext %d spr %d part %d",
        g_evType ? "found" : "missing", g_rtDepth ? "found" : "missing", oRect != nullptr, oSprExt != nullptr, oSpr != nullptr, oSprPart != nullptr);
}
