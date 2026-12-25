// Crypt Custodian ultrawide logic.
//
// The game already scales its camera from globals: oCamera uses viewwidth = 1920*cam_scale2,
// viewheight = 1080*cam_scale, projection aspect = res_width/res_height, and with
// cam_scale_switch set its Step sets the view port to 1920*cam_scale2 x 1080*cam_scale.
// The lighting pass sizes its surfaces from the same globals. Hor+ = keep cam_scale = 1 and set
// cam_scale2 = T / (16/9), give the application surface the window's aspect and the
// perspective projection the same aspect.
#include "ultrawide.h"
#include "fps.h"
#include "gmrt.h"
#include "log.h"
#include <windows.h>
#include <cmath>
#include <string>

static const double k169 = 16.0 / 9.0;

// global variable ids (resolved when the runtime is ready)
static int vResW = -1, vResH = -1, vCamScale = -1, vCamScale2 = -1, vCamSwitch = -1;
// oCamera instance variable ids
static int vViewwidth = -1, vViewheight = -1, vView_width = -1, vView_height = -1;

static Hook* hSurfaceResize;
static Hook* hProjFov;
static Hook* hCamViewSize;
static Hook* hViewWport;
static Hook* hViewHport;
static Hook* hSurfaceExists;
static Hook* hSetFullscreen;

double g_T = k169;                 // target aspect (window client area)
bool g_active = false;
bool g_pillar = false;             // active, but the room has no views: shown 16:9 (pillarboxed) like the original
static bool g_touched = false;     // the mod changed the game's globals
static RValue g_appSurf;            // application_surface (a ref) as the game passed it to surface_resize
static bool g_haveAppSurf = false;
static double g_reqW = 0, g_reqH = 0;   // last size the game asked for
static double g_setW = 0, g_setH = 0;   // last size we actually gave the surface

HWND GameWindow() {
    static HWND h = nullptr;
    if (h && IsWindow(h)) return h;
    h = nullptr;
    DWORD pid = GetCurrentProcessId();
    HWND w = nullptr;
    while ((w = FindWindowExW(nullptr, w, L"YYGameMakerYY", nullptr)) != nullptr) {
        DWORD p = 0; GetWindowThreadProcessId(w, &p);
        if (p == pid) { h = w; break; }
    }
    return h;
}

// Rooms without views (menu, intro, cutscenes, credits ...) draw the whole 1920x1080 room into the
// application surface - a wider surface would stretch them. view_enabled = byte [Run_Room + off],
// read from its built-in getter: mov [r8+0Ch],0; mov rax,[Run_Room]; test rax,rax; jne +n ... movzx eax,byte [rax+off]
static uint8_t* const* g_runRoom = nullptr;
static int g_viewEnabledOff = -1;

static void FindViewEnabled() {
    uint8_t* f = FindVarGetter("view_enabled");
    static const uint8_t sig[] = { 0x41, 0xC7, 0x40, 0x0C, 0, 0, 0, 0, 0x48, 0x8B, 0x05 };   // mov [r8+0Ch],0; mov rax,[rip+x]
    if (!f || memcmp(f, sig, sizeof sig) != 0 || f[15] != 0x48 || f[16] != 0x85 || f[17] != 0xC0 || f[18] != 0x75) {
        LogLine("NOT found: view_enabled - rooms without views (menus, cutscenes) would stretch");
        return;
    }
    uint8_t* g = f + 15 + *(int32_t*)(f + 11);
    uint8_t* t = f + 20 + (int8_t)f[19];
    if (!g_mod.InData((uintptr_t)g) || t[0] != 0x0F || t[1] != 0xB6 || t[2] != 0x40) {
        LogLine("NOT found: view_enabled field - rooms without views (menus, cutscenes) would stretch");
        return;
    }
    g_runRoom = (uint8_t* const*)g;
    g_viewEnabledOff = t[3];
}

// Built-in variable application_surface. Its id changes after start-up (the game's first
// surface_resize gets a placeholder), so read it each time. surface_resize with the current id
// only stores the new size (the runner resizes at the next frame): safe from any event.
typedef bool (*TVarGetter)(void* self, int index, RValue* out);
static TVarGetter g_appSurfGetter;

static void FindAppSurface() {
    uint8_t* f = FindVarGetter("application_surface");
    // mov dword [r8+0Ch],VALUE_REF; mov rcx,imm64; mov eax,[rip+id]; or rax,rcx; mov [r8],rax
    static const uint8_t sig[] = { 0x41, 0xC7, 0x40, 0x0C, 0x0F, 0, 0, 0, 0x48, 0xB9 };
    static const uint8_t tail[] = { 0x48, 0x0B, 0xC1, 0x49, 0x89, 0x00 };
    if (f && memcmp(f, sig, sizeof sig) == 0 && f[0x12] == 0x8B && f[0x13] == 0x05 && memcmp(f + 0x18, tail, sizeof tail) == 0)
        g_appSurfGetter = (TVarGetter)f;
    else
        LogLine("NOT found: application_surface getter - surface size follows only the game's own calls");
}

static bool CurrentAppSurface(RValue* out) {
    if (!g_appSurfGetter) return false;
    *out = rv_real(0);
    g_appSurfGetter(nullptr, (int)0x80000000, out);
    return rv_kind(*out) == VALUE_REF;
}

static bool RoomWithoutViews() {
    if (!g_runRoom || g_viewEnabledOff < 0) return false;
    const uint8_t* room = *g_runRoom;
    return room && room[g_viewEnabledOff] == 0;
}

static int g_fsReq = -1;            // last window_set_fullscreen() argument (-1 = not called yet)

// Fullscreen requested: the monitor's aspect (the window may still be switching over).
// Windowed: the client area of the game window.
static double WindowAspect() {
    HWND w = GameWindow();
    if (!w) return k169;
    if (g_fsReq == 1) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) {
            double mw = mi.rcMonitor.right - mi.rcMonitor.left, mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
            if (mw > 0 && mh > 0) return mw / mh;
        }
    }
    RECT r;
    if (!GetClientRect(w, &r) || r.right <= 0 || r.bottom <= 0) return k169;
    return (double)r.right / r.bottom;
}

static void UpdateAspect() {
    double t = WindowAspect();
    bool act = g_cfg.enabled && t > k169 + 0.02;
    if (act != g_active || fabs(t - g_T) > 1e-6) {
        LogLine("aspect %.4f -> %s", t, act ? "ultrawide" : "inactive (16:9 or narrower)");
    }
    g_T = act ? t : k169;
    g_active = act;
    bool pillar = act && RoomWithoutViews();
    if (pillar != g_pillar) LogLine("room %s views -> %s", pillar ? "without" : "with", pillar ? "16:9 pillarbox" : "Hor+");
    g_pillar = pillar;
}

// Application surface width for a requested size: window aspect in rooms with views (Hor+), the
// game's own size otherwise.
static double SurfaceWidth(double reqW, double reqH) {
    return g_active && !g_pillar ? floor(reqH * g_T + 0.5) : reqW;
}

// Game globals: cam_scale = 1, cam_scale2 = T/(16/9) while active.
static void ApplyScale() {
    if (vCamScale2 < 0) return;
    double cs = GlobalNum(vCamScale, 1), cs2 = GlobalNum(vCamScale2, 1);
    if (g_active) {
        double want2 = g_T / k169;
        if (cs != 1 || fabs(cs2 - want2) > 1e-9) {
            SetGlobalNum(vCamScale, 1);
            SetGlobalNum(vCamScale2, want2);
            SetGlobalNum(vCamSwitch, 1);
            g_touched = true;
            LogLine("globals: cam_scale %g -> 1, cam_scale2 %g -> %g", cs, cs2, want2);
        }
    } else if (g_touched) {
        double rw = GlobalNum(vResW, 1920), rh = GlobalNum(vResH, 1080);
        double back = (rh > 0 && rw / rh < 1.7) ? 1.12 : 1.0;   // the game's own 16:10 value
        SetGlobalNum(vCamScale, back);
        SetGlobalNum(vCamScale2, 1);
        SetGlobalNum(vCamSwitch, 1);
        g_touched = false;
        LogLine("globals restored: cam_scale %g, cam_scale2 1", back);
    }
}

static bool SurfaceExists(const RValue& s) {
    if (!hSurfaceExists || !hSurfaceExists->orig) return false;
    RValue res = rv_real(0);
    RValue a[1] = { s };
    hSurfaceExists->orig(&res, nullptr, nullptr, 1, a);
    return rv_is_number(res) && rv_num(res) != 0;
}

// The wanted size changed after the game's last surface_resize (room with/without views, fullscreen
// toggle): resize the application surface ourselves.
static void ApplySurface() {
    if (!g_haveAppSurf || g_reqH <= 0 || !hSurfaceResize->orig) return;
    double w = SurfaceWidth(g_reqW, g_reqH);
    double h = g_reqH;
    if (w == g_setW && h == g_setH) return;
    RValue surf;
    if (!CurrentAppSurface(&surf)) {
        // Unknown runner: only the id the game passed, and only while it is valid - surface_resize
        // on a stale id raises "Surface does not exist".
        surf = g_appSurf;
        if (!SurfaceExists(surf)) return;
    }
    RValue res = rv_real(0);
    RValue a[3] = { surf, rv_real(w), rv_real(h) };
    hSurfaceResize->orig(&res, nullptr, nullptr, 3, a);
    g_setW = w; g_setH = h;
    LogLine("application surface %gx%g (game asked %gx%g)", w, h, g_reqW, g_reqH);
}

// Per-frame parts, each isolated: an exception (another game build, a state nobody tested) is
// logged and the part is switched off after 3 faults within 600 ticks; the rest keeps running.
enum Part { P_ASPECT, P_SCALE, P_SURFACE, P_GUI, P_CONFIG, P_DEBUG, P_COUNT };
static const char* const kPartNames[P_COUNT] = { "aspect", "scale", "surface", "gui", "config", "debug" };
static int g_partFaults[P_COUNT];
static unsigned g_partFirstFault[P_COUNT];
static bool g_partOff[P_COUNT];
static bool g_partSim[P_COUNT];
static unsigned g_ticks = 0;
static double g_tickMsSum = 0, g_tickMsMax = 0;

static void PartFault(int p, unsigned code) {
    if (g_ticks - g_partFirstFault[p] > 600) { g_partFirstFault[p] = g_ticks; g_partFaults[p] = 0; }
    g_partFaults[p]++;
    LogLine("[fault] part %s: exception %08X (%d in this window)", kPartNames[p], code, g_partFaults[p]);
    if (g_partFaults[p] >= 3) { g_partOff[p] = true; LogLine("[fault] part %s switched off", kPartNames[p]); }
}

static void RunPart(int p, void (*fn)()) {
    if (g_partOff[p]) return;
    unsigned code = 0;
    __try {
        if (g_partSim[p]) RaiseException(0xE0000001, 0, 0, nullptr);
        fn();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        PartFault(p, code);
    }
}

static void DebugKeysPart() { GuiDebugKeys(); }

static void Tick() {
    long long t0 = QpcNow();
    RunPart(P_ASPECT, UpdateAspect);
    RunPart(P_SCALE, ApplyScale);
    RunPart(P_SURFACE, ApplySurface);
    RunPart(P_GUI, GuiApply);
    double ms = QpcMs(QpcNow() - t0);
    g_ticks++;
    g_tickMsSum += ms;
    if (ms > g_tickMsMax) g_tickMsMax = ms;
}

// Per-frame work, at most every 4 ms (called from frequent hooks in every room).
void UwTick() {
    if (g_fpsExtraDraw) return;   // what it sets would be undone with the in-between picture
    static long long last = 0;
    long long now = QpcNow();
    if (last && QpcMs(now - last) < 4.0) return;
    last = now;
    // The runner (or Steam) installs its own crash filter after our init; re-arm ours every ~2 s,
    // not only on room starts (2026-12-15: a crash during the view-less intro left no dump).
    static long long lastArm = 0;
    if (!lastArm || QpcMs(now - lastArm) > 2000.0) { lastArm = now; CrashFilterRearm(); }
    Tick();
    RunPart(P_CONFIG, ConfigPoll);
    if (g_cfg.debug) RunPart(P_DEBUG, DebugKeysPart);
}

// Camera view per room in the log (mod-vs-vanilla diffs, zoom options), and a warning when the
// view is wider than the room (camera clamp inverted: the area past the room edge would show).
typedef bool (*TGetter)(void* self, int index, RValue* out);
static TGetter g_roomWidthGetter, g_roomGetter;
static int g_roomsSeen = 0, g_narrowRooms = 0;
static void CamCheck(double w, double h) {
    if (!g_roomWidthGetter || !g_roomGetter) return;
    RValue rw = rv_real(0), rm = rv_real(-1);
    g_roomWidthGetter(nullptr, (int)0x80000000, &rw);
    g_roomGetter(nullptr, (int)0x80000000, &rm);
    double roomW = rv_num(rw), room = rv_num(rm);
    static double lastRoom = -1, lastW = -1, lastH = -1;
    static DWORD lastLog = 0;
    static bool warned = false;
    bool newRoom = room != lastRoom;
    if (newRoom) { lastRoom = room; warned = false; g_roomsSeen++; CrashFilterRearm(); }
    bool changed = fabs(w - lastW) > 0.5 || fabs(h - lastH) > 0.5;
    DWORD now = GetTickCount();
    if (newRoom || (changed && g_cfg.debug && now - lastLog > 250)) {
        // Debug: the loaded save slot on each room start (global.savefilenum), so test scripts can refuse a
        // wrong slot before the game writes it (2026-12-15: the menu's remembered slot loaded the user's save).
        static int slotId = VarId("savefilenum");
        if (newRoom && g_cfg.debug && slotId >= 0)
            LogLine("cam room %g w %g: view %.0fx%.0f (room start) save slot %g", room, roomW, w, h, GlobalNum(slotId, -1));
        else
            LogLine("cam room %g w %g: view %.0fx%.0f%s", room, roomW, w, h, newRoom ? " (room start)" : "");
        lastW = w; lastH = h; lastLog = now;
    }
    if (!warned && roomW > 0 && w > roomW + 1) {
        warned = true; g_narrowRooms++;
        LogLine("ANOM cam room %g: view %.0f wider than the room (%g) - clamp inverted", room, w, roomW);
    }
}

void UwExitSummary() {
    LogLine("exit: %u ticks, mod tick avg %.4f ms max %.3f ms, rooms %d, narrow-view rooms %d, parts off: %s%s%s%s%s%s",
        g_ticks, g_ticks ? g_tickMsSum / g_ticks : 0.0, g_tickMsMax, g_roomsSeen, g_narrowRooms,
        g_partOff[0] ? "aspect " : "", g_partOff[1] ? "scale " : "", g_partOff[2] ? "surface " : "",
        g_partOff[3] ? "gui " : "", g_partOff[4] ? "config " : "", g_partOff[5] ? "debug" : "");
}

// surface_resize(application_surface, w, h)
static void H_SurfaceResize(RValue* r, void* self, void* other, int argc, RValue* args) {
    if (argc >= 3 && rv_is_number(args[1]) && rv_is_number(args[2])) {
        g_appSurf = args[0]; g_haveAppSurf = true;
        g_reqW = rv_num(args[1]); g_reqH = rv_num(args[2]);
        LogLine("game: surface_resize(%s)", FormatArgs(argc, args).c_str());
        UpdateAspect();
        ApplyScale();
        if (g_active) rv_set_real(args[1], SurfaceWidth(g_reqW, g_reqH));
        g_setW = rv_num(args[1]); g_setH = g_reqH;
    }
    CallOrig(hSurfaceResize, r, self, other, argc, args);
}

// matrix_build_projection_perspective_fov(fov_y, aspect, znear, zfar)
static void H_ProjFov(RValue* r, void* self, void* other, int argc, RValue* args) {
    Tick();
    if (g_active && !g_pillar && argc >= 2 && rv_is_number(args[1])) {
        LogLine("projection aspect %g -> %g", rv_num(args[1]), g_T);
        rv_set_real(args[1], g_T);
    }
    CallOrig(hProjFov, r, self, other, argc, args);
}

// camera_set_view_size(cam, w, h) - oCamera Create/Step/Alarm (self = oCamera), every frame.
static void H_CamViewSize(RValue* r, void* self, void* other, int argc, RValue* args) {
    Tick();
    if (g_active && argc >= 3 && rv_is_number(args[2])) {
        double h = rv_num(args[2]);
        rv_set_real(args[1], h * g_T);
        CamCheck(h * g_T, h);
        // oCamera's own width variables (used by its room-edge clamps)
        if (self && vViewwidth >= 0) {
            RValue* vw = InstVar(self, vViewwidth);
            RValue* vh = InstVar(self, vViewheight);
            if (vw && vh && rv_is_number(*vw) && rv_is_number(*vh)) {
                double want = rv_num(*vh) * g_T;
                if (fabs(rv_num(*vw) - want) > 1e-6) {
                    LogLine("oCamera viewwidth %g -> %g", rv_num(*vw), want);
                    rv_set_real(*vw, want);
                }
            }
            RValue* vw2 = InstVar(self, vView_width);
            RValue* vh2 = InstVar(self, vView_height);
            if (vw2 && vh2 && rv_is_number(*vw2) && rv_is_number(*vh2)) {
                double want = rv_num(*vh2) * g_T;
                if (fabs(rv_num(*vw2) - want) > 1e-6) rv_set_real(*vw2, want);
            }
        }
    }
    CallOrig(hCamViewSize, r, self, other, argc, args);
}

// window_set_fullscreen(full)
static void H_SetFullscreen(RValue* r, void* self, void* other, int argc, RValue* args) {
    if (argc >= 1 && rv_is_number(args[0])) g_fsReq = rv_num(args[0]) != 0 ? 1 : 0;
    CallOrig(hSetFullscreen, r, self, other, argc, args);
}

// window_set_size(w, h): in windowed mode o_Game_Control keeps the window 16:9 (Alarm 6, every
// second). [Debug] FreeWindow=1 lets a test window keep any shape (32:9, 21:9 ... windows).
static Hook* hWindowSetSize;
static void H_WindowSetSize(RValue* r, void* self, void* other, int argc, RValue* args) {
    static int freeWindow = -1;
    if (freeWindow < 0) freeWindow = g_cfg.debug && IniDebugString(L"FreeWindow") == "1";
    if (freeWindow) return;
    CallOrig(hWindowSetSize, r, self, other, argc, args);
}

// room_goto(room): log the target room's name (test scripts wait for these lines).
static Hook* hRoomGoto;
static Hook* hRoomGetName;
static void H_RoomGoto(RValue* r, void* self, void* other, int argc, RValue* args) {
    if (argc >= 1 && hRoomGetName->orig) {
        RValue n = rv_real(0);
        hRoomGetName->orig(&n, self, other, 1, args);
        LogLine("room -> %s", FormatRV(n).c_str());
        if (g_cfg.debug) g_traceUntil = GetTickCount() + 6000;
    }
    CallOrig(hRoomGoto, r, self, other, argc, args);
}

void UltrawideRegister() {
    GuiRegister();
    hRoomGetName = ResolveOnly("room_get_name");
    hRoomGoto = AddHook("room_goto", H_RoomGoto, LOG_NONE);
    hSurfaceExists = ResolveOnly("surface_exists");
    hSetFullscreen = AddHook("window_set_fullscreen", H_SetFullscreen, LOG_RARE);
    if (g_cfg.debug) hWindowSetSize = AddHook("window_set_size", H_WindowSetSize, LOG_RARE);
    hSurfaceResize = AddHook("surface_resize", H_SurfaceResize, LOG_RARE);
    hProjFov = AddHook("matrix_build_projection_perspective_fov", H_ProjFov, LOG_RARE);
    hCamViewSize = AddHook("camera_set_view_size", H_CamViewSize, LOG_FREQ);
    if (g_cfg.logCalls) {
        const char* rare[] = {
            "window_set_fullscreen", "display_set_gui_size", "view_set_wport", "view_set_hport",
            "application_surface_draw_enable", "camera_create", "camera_set_proj_mat", "surface_create",
            "window_set_position", "window_center", "instance_deactivate_all",
        };
        const char* freq[] = {
            "camera_get_view_width", "camera_get_view_x", "camera_get_view_height", "display_get_width",
            "display_get_height", "window_get_width", "window_get_height", "display_get_gui_width",
            "draw_surface", "draw_surface_ext", "draw_surface_stretched", "surface_get_width", "matrix_build_lookat",
            "camera_set_view_mat", "draw_rectangle_color", "draw_text",
        };
        for (auto n : rare) AddHook(n, nullptr, LOG_RARE);
        for (auto n : freq) AddHook(n, nullptr, LOG_FREQ);
    }
}

void UltrawideReady() {
    for (int p = 0; p < P_COUNT; p++) g_partSim[p] = SimHas((std::string("fault:") + kPartNames[p]).c_str());
    g_roomWidthGetter = (TGetter)FindVarGetter("room_width");
    g_roomGetter = (TGetter)FindVarGetter("room");
    if (!g_roomWidthGetter || !g_roomGetter) LogLine("NOT found: room / room_width getters (cam lines off)");
    FindViewEnabled();
    FindAppSurface();
    vResW = VarId("res_width"); vResH = VarId("res_height");
    vCamScale = VarId("cam_scale"); vCamScale2 = VarId("cam_scale2"); vCamSwitch = VarId("cam_scale_switch");
    vViewwidth = VarId("viewwidth"); vViewheight = VarId("viewheight");
    vView_width = VarId("view_width"); vView_height = VarId("view_height");
    GuiReady();
    LogLine("var ids: res_width %d res_height %d cam_scale %d cam_scale2 %d cam_scale_switch %d viewwidth %d viewheight %d view_width %d view_height %d",
        vResW, vResH, vCamScale, vCamScale2, vCamSwitch, vViewwidth, vViewheight, vView_width, vView_height);
}
