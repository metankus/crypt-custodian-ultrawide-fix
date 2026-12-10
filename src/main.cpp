// Crypt Custodian ultrawide fix - version.dll proxy entry point.
#include "gmrt.h"
#include "log.h"
#include "ultrawide.h"
#include <windows.h>
#include <cstdio>
#include <string>

void LoadRealVersionDll();

Config g_cfg;
static wchar_t g_gameDir[MAX_PATH];
static wchar_t g_iniPath[MAX_PATH];
static FILETIME g_iniTime;

static FILETIME IniWriteTime() {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(g_iniPath, GetFileExInfoStandard, &fa)) return fa.ftLastWriteTime;
    return FILETIME{};
}

// [Debug] list keys (comma separated), read when used.
std::string IniDebugString(const wchar_t* key) {
    wchar_t buf[2048];
    GetPrivateProfileStringW(L"Debug", key, L"", buf, 2048, g_iniPath);
    char out[2048];
    WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, sizeof out, nullptr, nullptr);
    return out;
}

const char* HudModeName() { return g_cfg.hudPos >= 1 ? "edges" : g_cfg.hudPos > 0 ? "between" : "center"; }

// Hud and HudAspect, the settings that may change while the game runs.
static void ReadHudConfig() {
    wchar_t buf[64];
    GetPrivateProfileStringW(L"Ultrawide", L"Hud", L"between", buf, 64, g_iniPath);
    if (_wcsicmp(buf, L"center") == 0 || _wcsicmp(buf, L"centre") == 0 || wcscmp(buf, L"0") == 0) g_cfg.hudPos = 0;
    else if (_wcsicmp(buf, L"edges") == 0 || _wcsicmp(buf, L"edge") == 0 || wcscmp(buf, L"1") == 0) g_cfg.hudPos = 1;
    else g_cfg.hudPos = 0.5;   // between (default)
    GetPrivateProfileStringW(L"Ultrawide", L"HudAspect", L"0", buf, 64, g_iniPath);
    double a = 0, b = 0;
    if (swscanf(buf, L"%lf:%lf", &a, &b) == 2 && b > 0) g_cfg.hudAspect = a / b;
    else if (swscanf(buf, L"%lf", &a) == 1 && a > 0) g_cfg.hudAspect = a;
    else g_cfg.hudAspect = 0;
}

static void ReadConfig() {
    lstrcpyW(g_iniPath, g_gameDir);
    lstrcatW(g_iniPath, L"ultrawide.ini");
    g_iniTime = IniWriteTime();
    g_cfg.enabled = GetPrivateProfileIntW(L"Ultrawide", L"Enabled", 1, g_iniPath) != 0;
    g_cfg.log = GetPrivateProfileIntW(L"Debug", L"Log", 1, g_iniPath) != 0;
    g_cfg.logCalls = GetPrivateProfileIntW(L"Debug", L"LogCalls", 0, g_iniPath) != 0;
    g_cfg.debug = GetPrivateProfileIntW(L"Debug", L"Debug", 0, g_iniPath) != 0;
    g_cfg.logHud = GetPrivateProfileIntW(L"Debug", L"LogHud", 0, g_iniPath) != 0;
    g_stats = GetPrivateProfileIntW(L"Debug", L"Stats", 0, g_iniPath) != 0;
    ReadHudConfig();
}

void ConfigPoll() {
    static DWORD next = 0;
    DWORD now = GetTickCount();
    if ((int)(now - next) < 0) return;
    next = now + 2000;
    FILETIME t = IniWriteTime();
    if (CompareFileTime(&t, &g_iniTime) == 0) return;
    g_iniTime = t;
    ReadHudConfig();
    LogLine("ultrawide.ini reloaded: hud %s (aspect %g)", HudModeName(), g_cfg.hudAspect);
}

// [Debug] Unlock=1: no 60 FPS cap (game_set_speed), to measure the mod's cost as max FPS.
static void DebugUnlock() {
    if (!g_cfg.debug || IniDebugString(L"Unlock") != "1") return;
    TRoutine f = FindBuiltin("game_set_speed");
    if (!f) { LogLine("debug: game_set_speed not found"); return; }
    RValue r = rv_real(0);
    RValue a[2] = { rv_real(1000), rv_real(0) };   // gamespeed_fps
    f(&r, nullptr, nullptr, 2, a);
    LogLine("debug: game_set_speed(1000) - frame cap off");
}

static void OnReady() {
    UltrawideReady();
    DebugUnlock();
}

// [Debug] Passive=1: no hooks at all (only Unlock), the baseline for performance tests.
static void OnReadyPassive() {
    DebugUnlock();
}

static void Init() {
    GetModuleFileNameW(nullptr, g_gameDir, MAX_PATH);
    wchar_t* slash = wcsrchr(g_gameDir, L'\\');
    if (slash) slash[1] = 0;
    ReadConfig();
    if (g_cfg.log || g_cfg.logCalls || g_stats) {
        wchar_t logPath[MAX_PATH];
        lstrcpyW(logPath, g_gameDir);
        lstrcatW(logPath, L"ultrawide_log.txt");
        LogOpen(logPath);
    }
    LogLine("Crypt Custodian ultrawide fix v" UW_VERSION ", enabled=%d hud=%s debug=%d", g_cfg.enabled, HudModeName(), g_cfg.debug);
    if (!RtInit()) return;
    g_logCalls = g_cfg.logCalls;
    bool passive = g_cfg.debug && IniDebugString(L"Passive") == "1";
    if (passive) LogLine("debug: passive - no hooks");
    else UltrawideRegister();
    g_onRuntimeReady = passive ? OnReadyPassive : OnReady;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        LoadRealVersionDll();
        Init();
    } else if (reason == DLL_PROCESS_DETACH) {
        StatsDump();
        LogClose();
    }
    return TRUE;
}
