#pragma once
#include <string>
#include <windows.h>

#define UW_VERSION "1.2.0"

struct Config {
    bool enabled = true;
    double hudPos = 0.5;    // [Ultrawide] Hud: 0 = center, 0.5 = between (default), 1 = edges (share of the way out)
    double hudAspect = 0;   // [Ultrawide] HudAspect: width of the HUD area at "edges" as an aspect ratio, 0 = whole screen
    int fps = 120;          // [Ultrawide] Fps: 120 = in-between pictures (fps.cpp), anything else = the game's own 60
    bool log = true;
    bool logCalls = false;  // [Debug] LogCalls: log calls of display/camera/surface builtins
    bool logHud = false;    // [Debug] LogHud: what each GUI object draws where
    bool debug = false;     // [Debug] Debug: test hotkeys + audit
};
extern Config g_cfg;
const char* HudModeName();
void ConfigPoll();
std::string IniDebugString(const wchar_t* key);   // [Debug] key, "" if missing
bool SimHas(const char* token);                  // [Debug] Simulate= list contains token
void CrashFilterRearm();                         // main.cpp: crash dump filter back on top
void UwExitSummary();                            // ultrawide.cpp: summary line at exit

// ultrawide.cpp
extern bool g_active;       // window wider than 16:9 and the mod enabled
extern bool g_pillar;      // active, room without views: original 16:9 picture (pillarboxed), GUI not widened
extern double g_T;          // window aspect while active, 16:9 otherwise
HWND GameWindow();
void UwTick();              // per-frame work (throttled): aspect, game globals, surface, GUI
void UltrawideRegister();
void UltrawideReady();      // runtime ready (first builtin call)

// ui.cpp - GUI layer: 1920x1080 GUI mapped into the centred 16:9 area, fills widened, HUD out.
struct GuiState {
    bool on = false;        // GUI mapped (ultrawide active)
    double reqW = 1920, reqH = 1080;   // GUI size the game asked for
    double scale = 1;       // window pixels per GUI unit
    double offX = 0;        // window pixels left of the 16:9 area
    double margin = 0;      // GUI units left/right of the 16:9 area
    int cw = 0, ch = 0;     // window client size used
};
extern GuiState g_gui;
void GuiRegister();
void GuiReady();
void GuiApply();            // from UwTick
extern DWORD g_traceUntil;  // [Debug] TraceWorld: trace world draws until this tick (set on room_goto)
void GuiDebugKeys();        // [Debug] Debug=1 test keys, from UwTick
bool DebugTrack(double out[4]);   // [Debug] Track=o_Player: id, x, y, z of that object's first instance
