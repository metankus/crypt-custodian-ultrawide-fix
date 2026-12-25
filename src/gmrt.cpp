// GameMaker YYC x64 runtime access (see gmrt.h).
//
// How the game reaches builtins: compiled GML calls a runner helper
//   RValue* CallBuiltin(self, other, RValue* result, int argc, int id, RValue** args)
// which looks up the_functions[id] = {char* name; TRoutine func; int argc; int flags} (24 bytes)
// and calls func(result, self, other, argc, argsCopy). Swapping `func` in that table redirects
// every call of a builtin from game code. The table only exists after the runner registered all
// builtins, so a one-shot detour on the helper patches it at the game's first builtin call.
// Ids come from the game's {char* name; int id} structs in .data, resolved by the runner at start.
#include "gmrt.h"
#include "log.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>

Module g_mod;
std::vector<Hook*> g_hooks;
bool g_logCalls = false;
bool (*g_simMiss)(const char* name) = nullptr;
bool g_stats = false;
void (*g_onRuntimeReady)() = nullptr;

struct FuncEntry { const char* name; TRoutine func; int argc; int flags; };
static_assert(sizeof(FuncEntry) == 24, "FuncEntry");

static FuncEntry** g_tablePtr = nullptr;     // &the_functions
static void** g_globalPtr = nullptr;         // &g_pGlobal (CInstance*)
static uint8_t* g_helper = nullptr;
static uint8_t g_helperOrig[14];
static std::unordered_map<std::string, uint8_t*> g_yyvars;    // variable name -> {char*, int id} struct
static std::unordered_map<std::string, uint8_t*> g_yyfuncs;   // function name -> {char*, int id} struct
static std::map<uintptr_t, const char*> g_gmlFuncs;          // gml function start -> name

long long QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
double QpcMs(long long ticks) {
    static double f = 0;
    if (f == 0) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); f = (double)q.QuadPart; }
    return ticks * 1000.0 / f;
}

// ---------------------------------------------------------------------------------------
// PE sections and patterns

static bool ReadSections() {
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    g_mod.base = base;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        char name[9] = {}; memcpy(name, sec->Name, 8);
        uint8_t* va = base + sec->VirtualAddress;
        size_t sz = sec->Misc.VirtualSize;
        if (!strcmp(name, ".text")) { g_mod.text = va; g_mod.textSize = sz; }
        else if (!strcmp(name, ".rdata")) { g_mod.rdata = va; g_mod.rdataSize = sz; }
        else if (!strcmp(name, ".data")) { g_mod.data = va; g_mod.dataSize = sz; }
    }
    return g_mod.text && g_mod.rdata && g_mod.data;
}

static bool ParseSig(const char* hex, std::vector<int>& out) {
    out.clear();
    for (const char* p = hex; *p;) {
        if (*p == ' ') { p++; continue; }
        if (p[0] == '?') { out.push_back(-1); p += (p[1] == '?') ? 2 : 1; continue; }
        unsigned v;
        if (sscanf(p, "%2x", &v) != 1) return false;
        out.push_back((int)v); p += 2;
    }
    return !out.empty();
}

static bool Match(const uint8_t* at, const std::vector<int>& sig) {
    for (size_t i = 0; i < sig.size(); i++) if (sig[i] >= 0 && at[i] != (uint8_t)sig[i]) return false;
    return true;
}

uint8_t* FindPattern(const char* sigHex, uint8_t* from, uint8_t* to) {
    std::vector<int> sig;
    if (!ParseSig(sigHex, sig) || sig[0] < 0) return nullptr;
    if (!from) from = g_mod.text;
    if (!to) to = g_mod.text + g_mod.textSize;
    uint8_t* end = to - sig.size() + 1;   // last start that still fits (was one short, 2026-12-15)
    for (uint8_t* p = from; p < end;) {
        p = (uint8_t*)memchr(p, sig[0], end - p);
        if (!p) return nullptr;
        if (Match(p, sig)) return p;
        p++;
    }
    return nullptr;
}

static bool IsIdent(const char* s) {
    int n = 0;
    for (; s[n]; n++) {
        char c = s[n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '@')) return false;
        if (n > 200) return false;
    }
    return n > 0;
}

// {char* name; int id; int pad} structs (id -1 for variables, 0 for functions in the file) and
// the gml function table rows {char* "gml_..."; void* func; void* var}.
static void IndexData() {
    uint8_t* p = g_mod.data;
    uint8_t* end = g_mod.data + g_mod.dataSize - 24;
    for (; p < end; p += 8) {
        uintptr_t s = *(uintptr_t*)p;
        if (!g_mod.InRData(s)) continue;
        const char* str = (const char*)s;
        uintptr_t next = *(uintptr_t*)(p + 8);
        if (g_mod.InText(next) && !strncmp(str, "gml_", 4)) { g_gmlFuncs[next] = str; continue; }
        if (*(int32_t*)(p + 12) != 0) continue;
        int id0 = *(int32_t*)(p + 8);
        if (id0 != 0 && id0 != -1) continue;
        if (!IsIdent(str)) continue;
        // a name can have both: a function reference (id 0) and a variable (id -1)
        (id0 == -1 ? g_yyvars : g_yyfuncs).emplace(str, p);
    }
}

// ---------------------------------------------------------------------------------------
// Inline detour (absolute jump, 14 bytes)

static uint8_t* AllocExec(size_t n) {
    static uint8_t* mem = nullptr; static size_t used = 0;
    if (!mem || used + n > 0x10000) {
        mem = (uint8_t*)VirtualAlloc(nullptr, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        used = 0;
        if (!mem) return nullptr;
    }
    uint8_t* r = mem + used;
    used += (n + 15) & ~(size_t)15;
    return r;
}

static void WriteAbsJmp(uint8_t* at, void* target) {
    at[0] = 0xFF; at[1] = 0x25; *(int32_t*)(at + 2) = 0;
    *(void**)(at + 6) = target;
}

static void WriteCode(uint8_t* at, const void* src, size_t n) {
    DWORD old;
    VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old);
    memcpy(at, src, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
}

void* InlineHook(uint8_t* at, const char* sigHex, size_t steal, void* detour, const char* what) {
    std::vector<int> sig;
    if (!at || steal < 14 || !ParseSig(sigHex, sig) || sig.size() < steal || !Match(at, sig)) {
        LogLine("NOT hooked: %s (bytes differ - other game version?)", what);
        return nullptr;
    }
    uint8_t* tr = AllocExec(steal + 14);
    if (!tr) return nullptr;
    memcpy(tr, at, steal);
    WriteAbsJmp(tr + steal, at + steal);
    uint8_t patch[32];
    WriteAbsJmp(patch, detour);
    for (size_t i = 14; i < steal; i++) patch[i] = 0x90;
    WriteCode(at, patch, steal);
    return tr;
}

bool PatchJump(uint8_t* at, const char* sigHex, size_t len, void* detour, const char* what) {
    std::vector<int> sig;
    if (!at || len < 14 || len > 32 || !ParseSig(sigHex, sig) || sig.size() < len || !Match(at, sig)) {
        LogLine("NOT hooked: %s (bytes differ - other game version?)", what);
        return false;
    }
    uint8_t patch[32];
    WriteAbsJmp(patch, detour);
    for (size_t i = 14; i < len; i++) patch[i] = 0xCC;
    WriteCode(at, patch, len);
    return true;
}

// ---------------------------------------------------------------------------------------
// Builtin table

typedef RValue* (*THelper)(void* self, void* other, RValue* result, int argc, int id, RValue** args);
static THelper g_helperTramp = nullptr;
static bool g_ready = false;
static const int kMaxIds = 16384;
static unsigned g_counts[kMaxIds];
static long long g_statsT0 = 0;

// Generic redirect for log-only hooks: one instantiated function per slot.
static Hook* g_genSlots[256];
template <int N> static void GenThunk(RValue* r, void* self, void* other, int argc, RValue* args) {
    CallOrig(g_genSlots[N], r, self, other, argc, args);
}
template <int... I> static constexpr auto MakeThunks(std::integer_sequence<int, I...>) {
    return std::array<TRoutine, sizeof...(I)>{ { &GenThunk<I>... } };
}
static const auto g_genThunks = MakeThunks(std::make_integer_sequence<int, 256>{});

static int TableCount() { return g_tablePtr ? *(int*)((uint8_t*)g_tablePtr + 8) : 0; }

static int FindTableId(const char* name) {
    FuncEntry* t = g_tablePtr ? *g_tablePtr : nullptr;
    int n = TableCount();
    if (!t || n <= 0 || n > 20000) return -1;
    for (int i = 0; i < n; i++) if (t[i].name && !strcmp(t[i].name, name)) return i;
    return -1;
}

TRoutine FindBuiltin(const char* name) {
    int id = FindTableId(name);
    return id >= 0 ? (*g_tablePtr)[id].func : nullptr;
}

static void InstallTable() {
    FuncEntry* table = *g_tablePtr;
    int ok = 0, slot = 0;
    LogLine("builtin table: %d entries", TableCount());
    for (Hook* h : g_hooks) {
        if (g_simMiss && g_simMiss(h->name)) { LogLine("NOT resolved: %s (Simulate=miss)", h->name); continue; }
        h->id = h->yyvar ? *(int*)(h->yyvar + 8) : FindTableId(h->name);
        if (h->id < 0 || h->id >= kMaxIds || !table) { LogLine("NOT resolved: %s (id %d)", h->name, h->id); continue; }
        FuncEntry* e = &table[h->id];
        if (!e->name || strcmp(e->name, h->name) != 0) { LogLine("NOT hooked: %s (table entry %d is %s)", h->name, h->id, e->name ? e->name : "null"); continue; }
        h->orig = e->func;
        ok++;
        if (!h->redirect) continue;
        if (h->handler) e->func = h->handler;
        else if (h->logLevel != LOG_NONE && slot < 256) { g_genSlots[slot] = h; e->func = g_genThunks[slot++]; }
    }
    LogLine("builtin table at %p: %d/%u hooks resolved", (void*)table, ok, (unsigned)g_hooks.size());
}

static RValue* Hook_Helper(void* self, void* other, RValue* result, int argc, int id, RValue** args) {
    if (!g_ready) {
        g_ready = true;
        InstallTable();
        if (!g_stats) WriteCode(g_helper, g_helperOrig, 14);   // one-shot: back to the original bytes
        else g_statsT0 = QpcNow();
        if (g_onRuntimeReady) g_onRuntimeReady();
    }
    if ((unsigned)id < (unsigned)kMaxIds) g_counts[id]++;
    return g_helperTramp(self, other, result, argc, id, args);
}

void StatsDump() {
    if (!g_stats || !g_tablePtr || !*g_tablePtr) return;
    double sec = QpcMs(QpcNow() - g_statsT0) / 1000.0;
    std::vector<std::pair<unsigned, int>> v;
    for (int i = 0; i < kMaxIds; i++) if (g_counts[i]) v.push_back({ g_counts[i], i });
    std::sort(v.rbegin(), v.rend());
    LogLine("stats over %.1f s (%u builtins used):", sec, (unsigned)v.size());
    FuncEntry* t = *g_tablePtr;
    for (size_t i = 0; i < v.size() && i < 400; i++)
        LogLine("  %10u  %8.1f/s  %s", v[i].first, v[i].first / sec, t[v[i].second].name ? t[v[i].second].name : "?");
}

Hook* AddHook(const char* name, TRoutine handler, int logLevel) {
    for (Hook* h : g_hooks) if (!strcmp(h->name, name)) {
        if (handler) h->handler = handler;
        if (logLevel > h->logLevel) h->logLevel = logLevel;
        return h;
    }
    Hook* h = new Hook();
    h->name = name; h->handler = handler; h->logLevel = logLevel;
    auto it = g_yyfuncs.find(name);
    if (it != g_yyfuncs.end()) h->yyvar = it->second;   // else: looked up by name in the table later
    g_hooks.push_back(h);
    return h;
}

Hook* ResolveOnly(const char* name) {
    Hook* h = AddHook(name, nullptr, LOG_NONE);
    if (!h->handler && h->logLevel == LOG_NONE) h->redirect = false;
    return h;
}

// ---------------------------------------------------------------------------------------
// Variables

int VarId(const char* name) {
    auto it = g_yyvars.find(name);
    if (it == g_yyvars.end()) return -1;
    return *(int*)(it->second + 8);
}

RValue* GlobalVar(int id) {
    if (id < 0 || !g_globalPtr || !*g_globalPtr) return nullptr;
    void* g = *g_globalPtr;
    auto fn = (RValue * (*)(void*, int))((*(void***)g)[1]);
    return fn(g, id);
}

RValue* InstVar(void* inst, int id) {
    if (id < 0 || !inst) return nullptr;
    auto fn = (RValue * (*)(void*, int))((*(void***)inst)[2]);
    return fn(inst, id);
}

double GlobalNum(int id, double def) {
    RValue* v = GlobalVar(id);
    return (v && rv_is_number(*v)) ? rv_num(*v) : def;
}

void SetGlobalNum(int id, double v) {
    RValue* r = GlobalVar(id);
    if (!r) return;
    uint32_t k = rv_kind(*r);
    if (k != VALUE_REAL && k != VALUE_INT32 && k != VALUE_INT64 && k != VALUE_BOOL && k != VALUE_UNDEFINED) return;
    rv_set_real(*r, v);
}

// ---------------------------------------------------------------------------------------
// Calls and logging

std::string FormatRV(const RValue& v) {
    char buf[96];
    switch (rv_kind(v)) {
    case VALUE_REAL: snprintf(buf, sizeof buf, "%g", v.real); return buf;
    case VALUE_INT32: snprintf(buf, sizeof buf, "%di", v.i32); return buf;
    case VALUE_INT64: snprintf(buf, sizeof buf, "%lldL", (long long)v.i64); return buf;
    case VALUE_BOOL: return v.real != 0 ? "true" : "false";
    case VALUE_UNDEFINED: return "undef";
    case VALUE_REF: snprintf(buf, sizeof buf, "ref%llx", (unsigned long long)v.i64); return buf;
    case VALUE_STRING: {
        std::string s = "\"";
        if (v.rstr && v.rstr->str) s.append(v.rstr->str, strnlen(v.rstr->str, 60));
        return s + "\"";
    }
    default: snprintf(buf, sizeof buf, "<kind %u>", rv_kind(v)); return buf;
    }
}

std::string FormatArgs(int argc, const RValue* args) {
    std::string s;
    for (int i = 0; i < argc && i < 12; i++) { if (i) s += ", "; s += FormatRV(args[i]); }
    return s;
}

static const char* GmlCaller() {
    void* frames[12];
    USHORT n = RtlCaptureStackBackTrace(2, 12, frames, nullptr);
    for (USHORT i = 0; i < n; i++) {
        DWORD64 imageBase;
        auto rf = RtlLookupFunctionEntry((DWORD64)frames[i], &imageBase, nullptr);
        if (!rf) continue;
        uintptr_t start = (uintptr_t)(imageBase + rf->BeginAddress);
        auto it = g_gmlFuncs.find(start);
        if (it != g_gmlFuncs.end()) return it->second + 4;
    }
    return "?";
}

const char* GmlFuncOf(void* addr) {
    DWORD64 imageBase;
    auto rf = RtlLookupFunctionEntry((DWORD64)addr, &imageBase, nullptr);
    if (!rf) return nullptr;
    auto it = g_gmlFuncs.find((uintptr_t)(imageBase + rf->BeginAddress));
    return it != g_gmlFuncs.end() ? it->second + 4 : nullptr;
}

// Getter of a built-in variable, registered as `lea rdx,getter ... lea rcx,"name"` (getters start
// with mov dword [r8+0Ch],kind). nullptr if not found.
uint8_t* FindVarGetter(const char* name) {
    size_t n = strlen(name) + 1;
    uint8_t* rd = g_mod.rdata;
    for (size_t i = 1; i + n <= g_mod.rdataSize; i++) {
        if (rd[i] != (uint8_t)name[0] || memcmp(rd + i, name, n) != 0) continue;   // no NUL needed before it (merged string tails, 2026-12-23)
        uintptr_t str = (uintptr_t)(rd + i);
        uint8_t* t = g_mod.text;
        for (size_t k = 20; k + 7 <= g_mod.textSize; k++) {
            if (t[k] != 0x48 || t[k + 1] != 0x8D || t[k + 2] != 0x0D) continue;
            if ((uintptr_t)(t + k + 7) + *(int32_t*)(t + k + 3) != str) continue;
            for (size_t j = k - 20; j < k; j++) {
                if (t[j] != 0x48 || t[j + 1] != 0x8D || t[j + 2] != 0x15) continue;
                uint8_t* f = t + j + 7 + *(int32_t*)(t + j + 3);
                if (g_mod.InText((uintptr_t)f) && f[0] == 0x41 && f[1] == 0xC7 && f[2] == 0x40 && f[3] == 0x0C) return f;
            }
        }
    }
    return nullptr;
}

// Bytes from a gml function's start to the next gml function (its code), 0 if unknown.
size_t GmlFuncSize(void* start) {
    auto it = g_gmlFuncs.upper_bound((uintptr_t)start);
    if (it == g_gmlFuncs.end()) return 0;
    size_t n = it->first - (uintptr_t)start;
    return n < 0x200000 ? n : 0;
}

// Read/write/execute memory within +-2 GB of the game exe (targets of rip-relative operands and rel32 calls).
uint8_t* AllocNearExe(size_t n) {
    static uint8_t* mem = nullptr; static size_t used = 0;
    n = (n + 15) & ~(size_t)15;
    if (!mem) {
        SYSTEM_INFO si; GetSystemInfo(&si);
        uintptr_t gran = si.dwAllocationGranularity;
        uintptr_t lo = (uintptr_t)g_mod.base, start = (lo + 0x4000000) & ~(gran - 1);   // past the image
        for (uintptr_t a = start; a < lo + 0x70000000 && !mem; a += gran) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) break;
            if (mbi.State == MEM_FREE && mbi.RegionSize >= 0x10000)
                mem = (uint8_t*)VirtualAlloc((void*)a, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            else
                a = (((uintptr_t)mbi.BaseAddress + mbi.RegionSize + gran - 1) & ~(gran - 1)) - gran;
        }
        if (!mem) return nullptr;
    }
    if (used + n > 0x10000) return nullptr;
    uint8_t* r = mem + used;
    used += n;
    return r;
}

void WriteGameCode(uint8_t* at, const void* src, size_t n) { WriteCode(at, src, n); }

void* GmlFuncAddr(const char* name) {
    for (auto& kv : g_gmlFuncs) if (!strcmp(kv.second + 4, name)) return (void*)kv.first;
    return nullptr;
}

// First gml_Object_* function on the stack (skips scripts), or nullptr.
const char* GmlObjectEventOnStack(int skip) {
    void* frames[16];
    USHORT n = RtlCaptureStackBackTrace(skip + 1, 16, frames, nullptr);
    for (USHORT i = 0; i < n; i++) {
        const char* f = GmlFuncOf(frames[i]);
        if (f && !strncmp(f, "Object_", 7)) return f;
    }
    return nullptr;
}

static bool ShouldLog(Hook* h) {
    if (!g_logCalls || h->logLevel == LOG_NONE) return false;
    unsigned n = ++h->logged;
    switch (h->logLevel) {
    case LOG_RARE: return n <= 400;
    case LOG_FREQ: return n <= 40 || (n % 600) == 0;
    default: return n <= 15 || (n % 5000) == 0;
    }
}

void CallOrig(Hook* h, RValue* r, void* self, void* other, int argc, RValue* args) {
    h->calls++;
    if (g_logCalls && h->logLevel != LOG_NONE) {
        std::string a = FormatArgs(argc, args);
        h->orig(r, self, other, argc, args);
        if (ShouldLog(h)) LogLine("call %s(%s) -> %s  [%s #%u]", h->name, a.c_str(), FormatRV(*r).c_str(), GmlCaller(), h->logged);
        return;
    }
    h->orig(r, self, other, argc, args);
}

RValue CallBuiltin(Hook* h, std::initializer_list<double> args) {
    RValue r = rv_real(0);
    RValue a[8];
    int n = 0;
    for (double d : args) if (n < 8) a[n++] = rv_real(d);
    if (h && h->orig) h->orig(&r, nullptr, nullptr, n, a);
    return r;
}

// ---------------------------------------------------------------------------------------

bool RtInit() {
    if (!ReadSections()) { LogLine("NOT started: exe sections not found"); return false; }
    IndexData();
    LogLine("index: %u variable and %u function refs, %u gml functions", (unsigned)g_yyvars.size(), (unsigned)g_yyfuncs.size(), (unsigned)g_gmlFuncs.size());

    // Builtin call helper: ... movsxd rax,[rbp+60h] ... lea r10,[rax+rax*2]; mov rax,[the_functions]; lea r14,[rax+r10*8]
    uint8_t* m = FindPattern("4C 8D 14 40 48 8B 05 ?? ?? ?? ?? 4E 8D 34 D0");
    if (!m) { LogLine("NOT started: builtin call helper not found"); return false; }
    g_tablePtr = (FuncEntry**)(m + 11 + *(int32_t*)(m + 7));
    g_helper = m - 0x3D;
    if (!g_mod.InData((uintptr_t)g_tablePtr)) {
        LogLine("NOT started: odd builtin table pointer"); return false;
    }

    // Global instance pointer: mov rcx,[g_pGlobal]; mov rax,[rcx]; mov edx,[id]; call [rax+8] - most common target.
    std::unordered_map<uintptr_t, int> cnt;
    uint8_t* p = g_mod.text;
    for (int i = 0; i < 400; i++) {
        p = FindPattern("48 8B 0D ?? ?? ?? ?? 48 8B 01 8B 15 ?? ?? ?? ?? FF 50 08", p);
        if (!p) break;
        cnt[(uintptr_t)(p + 7 + *(int32_t*)(p + 3))]++;
        p++;
    }
    int best = 0;
    for (auto& kv : cnt) if (kv.second > best) { best = kv.second; g_globalPtr = (void**)kv.first; }
    if (!g_globalPtr) { LogLine("NOT started: global instance pointer not found"); return false; }
    LogLine("helper rva 0x%llx, table ptr rva 0x%llx, global ptr rva 0x%llx (%d refs)",
        (unsigned long long)(g_helper - g_mod.base), (unsigned long long)((uint8_t*)g_tablePtr - g_mod.base),
        (unsigned long long)((uint8_t*)g_globalPtr - g_mod.base), best);

    memcpy(g_helperOrig, g_helper, 14);
    // push rbp; push r12; push r13; push r14; push r15; sub rsp,40h  (14 bytes, position independent)
    g_helperTramp = (THelper)InlineHook(g_helper, "40 55 41 54 41 55 41 56 41 57 48 83 EC 40", 14, (void*)&Hook_Helper, "builtin call helper");
    return g_helperTramp != nullptr;
}
