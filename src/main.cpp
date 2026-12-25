// Crypt Custodian ultrawide fix - version.dll proxy entry point.
#include "fps.h"
#include "gmrt.h"
#include "log.h"
#include "ultrawide.h"
#include <windows.h>
#include <dbghelp.h>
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
    g_cfg.fps = (int)GetPrivateProfileIntW(L"Ultrawide", L"Fps", 120, g_iniPath);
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
    FpsInstall();
    DebugUnlock();
}

// [Debug] Passive=1: no hooks at all (only Unlock), the baseline for performance tests.
static void OnReadyPassive() {
    DebugUnlock();
}

// [Debug] Simulate=a,b,... fault injection for the update protection (read once at start):
//   readonly (game folder not writable), crash (access violation 10 s after start),
//   fault:<part> (that per-frame part raises an exception), miss:<builtin> / miss:fastpaths.
static std::string g_simulate;
bool SimHas(const char* token) {
    if (g_simulate.empty()) return false;
    std::string list = "," + g_simulate + ",", t = std::string(",") + token + ",";
    return list.find(t) != std::string::npos;
}

// Init only inside the game exe (other programs may load a version.dll from this folder too) and
// only once per process.
static bool HostOk() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* n = wcsrchr(exe, L'\\');
    n = n ? n + 1 : exe;
    if (_wcsicmp(n, L"CryptCustodian.exe") != 0) return false;
    wchar_t name[64];
    wsprintfW(name, L"Local\\CryptCustodianUltrawide_%lu", GetCurrentProcessId());
    HANDLE m = CreateMutexW(nullptr, FALSE, name);
    return !(m && GetLastError() == ERROR_ALREADY_EXISTS);
}

// Files the mod writes (log, crash dump) go to the game folder, or to
// %LOCALAPPDATA%\CryptCustodianUltrawide when that is not writable.
static wchar_t g_outDir[MAX_PATH];
static bool g_outFallback = false;
static void UseFallbackDir() {
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", g_outDir, MAX_PATH - 40);
    if (!n || n >= MAX_PATH - 40) { g_outDir[0] = 0; return; }
    lstrcatW(g_outDir, L"\\CryptCustodianUltrawide");
    CreateDirectoryW(g_outDir, nullptr);
    lstrcatW(g_outDir, L"\\");
    g_outFallback = true;
}

// Crash dump: any crash of the game process leaves ultrawide_crash.dmp and a log line, then the
// game's own handling continues (previous filter).
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1) == 0) {
        void* addr = ep->ExceptionRecord->ExceptionAddress;
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &m);
        wchar_t mod[MAX_PATH] = L"?";
        if (m) GetModuleFileNameW(m, mod, MAX_PATH);
        const wchar_t* mn = wcsrchr(mod, L'\\');
        LogLine("[crash] exception %08X at %p (%ls+%X), writing ultrawide_crash.dmp", ep->ExceptionRecord->ExceptionCode, addr,
            mn ? mn + 1 : mod, (unsigned)((uintptr_t)addr - (uintptr_t)m));
        typedef BOOL(WINAPI* TDump)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
            PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
        HMODULE dh = LoadLibraryW(L"dbghelp.dll");
        TDump dump = dh ? (TDump)GetProcAddress(dh, "MiniDumpWriteDump") : nullptr;
        wchar_t path[MAX_PATH];
        lstrcpyW(path, g_outDir);
        lstrcatW(path, L"ultrawide_crash.dmp");
        HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (dump && f != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei = { GetCurrentThreadId(), ep, FALSE };
            BOOL ok = dump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, &mei, nullptr, nullptr);
            LogLine("[crash] dump %s", ok ? "written" : "failed");
        }
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
    return g_prevFilter ? g_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

// The runner (and overlays) install their own filter after start-up: re-armed on room changes,
// chaining to whatever was there.
void CrashFilterRearm() {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(CrashFilter);
    if (prev != CrashFilter) {
        g_prevFilter = prev;
        static int n = 0;
        if (n++ < 4) LogLine("crash handler re-armed (replaced %p)", (void*)prev);
    }
}

static DWORD WINAPI SimCrashThread(LPVOID) {
    Sleep(10000);
    LogLine("debug: Simulate=crash - access violation now");
    *(volatile int*)nullptr = 1;
    return 0;
}

// [Debug] the game's own show_debug_message output in the mod log (capped).
static Hook* hDebugMsg;
static void H_DebugMsg(RValue* r, void* s, void* o, int argc, RValue* a) {
    static int n = 0;
    if (argc >= 1 && n < 2000) { n++; LogLine("[game] %s", FormatRV(a[0]).c_str()); }
    CallOrig(hDebugMsg, r, s, o, argc, a);
}

static void Init() {
    GetModuleFileNameW(nullptr, g_gameDir, MAX_PATH);
    wchar_t* slash = wcsrchr(g_gameDir, L'\\');
    if (slash) slash[1] = 0;
    ReadConfig();
    if (g_cfg.debug) g_simulate = IniDebugString(L"Simulate");
    lstrcpyW(g_outDir, g_gameDir);
    bool simReadOnly = SimHas("readonly");
    if (g_cfg.log || g_cfg.logCalls || g_stats) {
        wchar_t logPath[MAX_PATH], prevPath[MAX_PATH];
        lstrcpyW(logPath, g_gameDir);
        lstrcatW(logPath, L"ultrawide_log.txt");
        lstrcpyW(prevPath, g_gameDir);
        lstrcatW(prevPath, L"ultrawide_log_prev.txt");   // the previous session's log is kept
        if (!simReadOnly) MoveFileExW(logPath, prevPath, MOVEFILE_REPLACE_EXISTING);
        if (simReadOnly || !LogOpen(logPath)) {
            UseFallbackDir();
            lstrcpyW(logPath, g_outDir);
            lstrcatW(logPath, L"ultrawide_log.txt");
            LogOpen(logPath);
        }
    }
    LogLine("Crypt Custodian ultrawide fix v" UW_VERSION ", enabled=%d hud=%s hudaspect=%g fps=%d debug=%d log=%d (ini %ls)",
        g_cfg.enabled, HudModeName(), g_cfg.hudAspect, g_cfg.fps, g_cfg.debug, g_cfg.log, g_iniPath);
    {
        auto* dos = (IMAGE_DOS_HEADER*)GetModuleHandleW(nullptr);
        auto* nt = (IMAGE_NT_HEADERS*)((BYTE*)dos + dos->e_lfanew);
        LogLine("host CryptCustodian.exe pid %lu, exe timestamp %08X, screen %dx%d%s", GetCurrentProcessId(),
            nt->FileHeader.TimeDateStamp, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
            g_outFallback ? ", files in %LOCALAPPDATA%\\CryptCustodianUltrawide (game folder not writable)" : "");
    }
    if (!g_simulate.empty()) LogLine("debug: Simulate=%s", g_simulate.c_str());
    g_prevFilter = SetUnhandledExceptionFilter(CrashFilter);
    if (SimHas("crash")) CloseHandle(CreateThread(nullptr, 0, SimCrashThread, nullptr, 0, nullptr));
    g_simMiss = [](const char* n) { return SimHas((std::string("miss:") + n).c_str()); };
    if (!RtInit()) return;
    g_logCalls = g_cfg.logCalls;
    bool passive = g_cfg.debug && IniDebugString(L"Passive") == "1";
    if (passive) LogLine("debug: passive - no hooks");
    else UltrawideRegister();
    if (g_cfg.debug && !passive) hDebugMsg = AddHook("show_debug_message", H_DebugMsg, LOG_NONE);
    g_onRuntimeReady = passive ? OnReadyPassive : OnReady;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        LoadRealVersionDll();
        if (HostOk()) Init();
    } else if (reason == DLL_PROCESS_DETACH) {
        StatsDump();
        UwExitSummary();
        FpsExitSummary();
        LogClose();
    }
    return TRUE;
}
