// GameMaker YYC x64 runtime access: built-in function table redirection, game variables by
// name, inline detours. Everything is found by byte patterns and verified; on any mismatch the
// affected part logs "NOT ..." and stays off.
#pragma once
#include "gm.h"
#include <cstddef>
#include <initializer_list>
#include <string>
#include <vector>

enum LogLevel { LOG_NONE = 0, LOG_RARE = 1, LOG_FREQ = 2, LOG_NOISY = 3 };

struct Hook {
    const char* name = nullptr;
    TRoutine handler = nullptr;   // nullptr: log-only redirect (or resolve-only when logLevel = LOG_NONE)
    int logLevel = LOG_NONE;
    bool redirect = true;         // false: only resolve orig, keep the game's table entry
    TRoutine orig = nullptr;
    int id = -1;
    uint8_t* yyvar = nullptr;     // {char* name; int id} struct in .data
    unsigned long long calls = 0;
    unsigned logged = 0;
};

struct Module {
    uint8_t* base = nullptr;
    uint8_t* text = nullptr; size_t textSize = 0;
    uint8_t* rdata = nullptr; size_t rdataSize = 0;
    uint8_t* data = nullptr; size_t dataSize = 0;
    bool InText(uintptr_t p) const { return p >= (uintptr_t)text && p < (uintptr_t)text + textSize; }
    bool InRData(uintptr_t p) const { return p >= (uintptr_t)rdata && p < (uintptr_t)rdata + rdataSize; }
    bool InData(uintptr_t p) const { return p >= (uintptr_t)data && p < (uintptr_t)data + dataSize; }
};
extern Module g_mod;

// Setup (DllMain): sections, YYVAR name index, builtin-call helper, global instance pointer.
bool RtInit();
// Register a builtin before the game starts (handlers are installed at the first GML call).
Hook* AddHook(const char* name, TRoutine handler, int logLevel = LOG_NONE);
Hook* ResolveOnly(const char* name);
// Any registered builtin by name (after the runtime is ready), nullptr if missing.
TRoutine FindBuiltin(const char* name);
// Called once, from the first builtin call of the game (main thread), after the runner has
// registered every builtin. Set by the mod: runs right after the table is patched.
extern void (*g_onRuntimeReady)();
// [Debug] Stats=1: keep the call-helper detour and count calls per builtin id.
extern bool g_stats;
void StatsDump();

// Game variables. VarId() reads the id the runner resolved at startup (-1 when unknown).
int VarId(const char* name);
RValue* GlobalVar(int id);                 // global.<name>
RValue* InstVar(void* inst, int id);       // inst.<name> (creates it when missing)
double GlobalNum(int id, double def = 0);
void SetGlobalNum(int id, double v);

// gml function containing a code address ("Object_x_Draw_64", "Script_y"; no "gml_" prefix) or nullptr.
const char* GmlFuncOf(void* addr);
const char* GmlObjectEventOnStack(int skip);
uint8_t* FindVarGetter(const char* name);  // getter code of a built-in variable (view_enabled, room ...), nullptr if missing
size_t GmlFuncSize(void* start);           // code bytes of a gml function (up to the next one), 0 if unknown
uint8_t* AllocNearExe(size_t n);           // RWX memory within +-2 GB of the exe, nullptr if none
void WriteGameCode(uint8_t* at, const void* src, size_t n);   // write over game code (protection + icache)
void* GmlFuncAddr(const char* name);       // "Script_x" -> code address, nullptr if missing

// Calling and logging builtins.
void CallOrig(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args);
RValue CallBuiltin(Hook* h, std::initializer_list<double> args);
std::string FormatRV(const RValue& v);
std::string FormatArgs(int argc, const RValue* args);
extern std::vector<Hook*> g_hooks;
extern bool g_logCalls;
extern bool (*g_simMiss)(const char* name);   // [Debug] Simulate=miss:<builtin>: treat as missing

// Detour a function by address: the first `steal` bytes must be whole, position-independent
// instructions matching `sigHex` ("??" = any byte). Returns a trampoline to the original or
// nullptr (nothing patched) on mismatch.
void* InlineHook(uint8_t* at, const char* sigHex, size_t steal, void* detour, const char* what);
// Replace a whole short function (`len` bytes incl. its int3 padding, matching `sigHex`) with a
// jump to `detour`; the detour does the function's work itself.
bool PatchJump(uint8_t* at, const char* sigHex, size_t len, void* detour, const char* what);
uint8_t* FindPattern(const char* sigHex, uint8_t* from = nullptr, uint8_t* to = nullptr);

long long QpcNow();
double QpcMs(long long ticks);
