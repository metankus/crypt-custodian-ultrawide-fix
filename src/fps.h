// 120 pictures per second (Fps=120): the game's logic stays at its 60 steps per second, one more picture is drawn
// between two steps with everything halfway between its last two positions. See fps.cpp.
#pragma once

extern bool g_fpsExtraDraw;   // the in-between picture is being drawn: mod per-frame work must not run
void FpsInstall();            // runtime ready (main thread): checks the build, hooks the main loop
void FpsExitSummary();
void FpsDebugToggle();         // [Debug] F11: in-between pictures off / on (A/B in one run)
void FpsDebugCapture();        // [Debug] F3: save the next pictures (in-between and real, in order) as .bmp
