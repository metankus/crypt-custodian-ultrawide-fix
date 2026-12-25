// Crypt Custodian: 120 pictures per second with unchanged 60 Hz logic.
//
// The game counts steps, not time, so running it faster would speed everything up. Its runner calls "step", "draw" and
// "flip" separately, so only the drawing is doubled. One tick of the main loop:
//     step (untouched) -> OnDraw: draw the in-between picture, undo it, show it, then the game's own draw
//                      -> OnFlip: show the game's picture half a tick later, wait for the next tick
// The in-between picture comes BEFORE the real one: the draw whose effects stay is the game's own, with exact positions,
// so the game state is the same as without the mod. For the in-between one, positions, layers and cameras are put halfway
// between the last tick and this one; afterwards numbers, built-in fields and the random generator are put back.
// Two things drawing does once per tick are kept out of it: skeleton animation events (held until everything is
// restored) and the typewriter of the text library (its tick runs in the game's own draw only).
//
// Engine addresses are fixed to one build (exe time stamp + call targets); any other build keeps the game's 60 FPS.
#include "fps.h"
#include "gmrt.h"
#include "log.h"
#include "ultrawide.h"
#include <windows.h>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

bool g_fpsExtraDraw = false;

namespace {

// ---------------------------------------------------------------------------------------
// Engine layout, Steam build 15827622 (tools\checkfps.js proves the code addresses on the exe file)
enum : uint32_t {
    EXE_STAMP = 0x66F46B60,
    SITE_DRAW = 0x14DDB14, FN_DRAW = 0x1586890,
    SITE_FLIP = 0x14DF491, FN_FLIP = 0x1547210,
    SITE_BEGIN = 0x14DF440, FN_BEGIN = 0x15480E0,
    SITE_SPEED = 0x14DF50F, FN_SPEED = 0x153C8A0,        // game speed of the timer object in rcx
    SITE_TIMER = 0x14DEEB7, FN_TIMER = 0x1545EF0,        // microseconds since start
    SITE_ANIMCB = 0x14C348B, FN_ANIMCB = 0x14C42A0,      // lea of the skeleton animation callback
    SITE_BBOX = 0x1417A2B, FN_BBOX = 0x14B0610,          // queue an instance for the collision tree
    GET_ID = 0x154C145,                                  // getter of "id": mov eax,[rcx+I_ID]
    G_TIMEROBJ = 0x2394228, G_ROOM = 0x2394170, G_NEWROOM = 0x2050B68, G_CAMERAS = 0x2395F30, G_GLOBAL = 0x2178110,
    G_FRAMESTART = 0x2393CC8, G_RESETCOUNT = 0x2393CE4, G_VSYNCMETHOD = 0x204FC6C,
    G_RNG = 0x2397310, G_RNGSEED = 0x2397760, G_SKELINST = 0x2181430,
};
const size_t kRngBytes = 0x44;                           // 16 words + index
// room: active instances, layers, views; view: visible, camera id
enum { R_VIEWS = 0x78, R_INST = 0xD8, R_LAYERS = 0x178, V_VISIBLE = 0, V_CAMERA = 0x40 };
enum { L_X = 0x8, L_Y = 0xC, L_NEXT = 0x88 };
// instance
enum { I_VARS = 0x48, I_SKEL = 0xA0, I_FLAGS = 0xB8, I_ID = 0xBC, I_SPRITE = 0xC4, I_FIELDS = 0xD4, I_NEXT = 0x1A0 };
enum { F_INDEX = 0, F_SPEED = 2, F_XS = 3, F_YS = 4, F_ANGLE = 5, F_ALPHA = 6, F_BLEND = 7, F_X = 8, F_Y = 9, F_COUNT = 10 };   // floats from I_FIELDS
const uint32_t kBboxDirty = 8, kGone = 3;                // flags: collision box out of date; destroyed / deactivated
// camera: 6 matrices (projection, view, products, inverses), then x, y, w, h
enum { C_MAT = 0x8, C_TX = 0x78, C_TY = 0x7C, C_X = 0x188, C_W = 0x190, C_H = 0x194, C_ID = 0x1B0, C_DIRTY = 0x1E5 };
const int kCamFloats = (C_W - C_MAT) / 4;                // matrices, x, y

uint8_t* B;
template <class T> T& At(uint32_t rva) { return *(T*)(B + rva); }
template <class T> T& Fld(void* p, uint32_t off) { return *(T*)((uint8_t*)p + off); }

typedef void (*FnV)();
typedef void (*FnFlip)(uint8_t);
typedef double (*FnSpeed)(void*);
typedef long long (*FnTimer)();
typedef void (*FnInst)(void*);

// ---------------------------------------------------------------------------------------
// GML variables of an object: hash map int id -> RValue*
struct VarMap { int size, used; uint32_t mask, grow; struct E { RValue* v; int key; uint32_t hash; }* e; };

struct GmArray { void* vt; RValue* data; uint8_t pad[0x14]; int count; };   // count at +0x24

bool Scalar(const RValue& v) {
    uint32_t k = v.kind & KIND_MASK;
    return k == VALUE_REAL || k == VALUE_INT32 || k == VALUE_INT64 || k == VALUE_BOOL;
}

RValue* FindVar(void* obj, int id) {
    VarMap* m = Fld<VarMap*>(obj, I_VARS);
    if (!m || !m->e || id < 0) return nullptr;
    uint32_t h = ((uint32_t)id + 1) & 0x7FFFFFFF;
    for (uint32_t n = 0, i = h & m->mask; n <= m->mask; n++, i = (i + 1) & m->mask) {
        if (m->e[i].hash == h) return m->e[i].v;
        if (!m->e[i].hash) return nullptr;
    }
    return nullptr;
}

// Variables the game draws with instead of x / y / image_angle / image_xscale (height above the ground, tilt, squash).
// limit = largest change per tick that is a movement and not a jump to another place.
// MAP = LINEAR, but not while the map zooms (zoom, position and surface size change together there); ZOOM = only watched.
enum PoseKind { LINEAR, ANGLE, SCALE, MAP, ZOOM };
struct PoseVar { const char* name; PoseKind kind; float limit; int id; };
PoseVar g_pose[] = {
    { "z", LINEAR, 120 }, { "z2", LINEAR, 120 }, { "yz", LINEAR, 120 }, { "key_z", LINEAR, 120 },
    { "y_off", LINEAR, 60 }, { "yoff", LINEAR, 60 }, { "yo", LINEAR, 60 }, { "xo", LINEAR, 60 },
    { "zoom", ZOOM, 0.0005f }, { "xpos", MAP, 120 }, { "ypos", MAP, 120 },   // the map screen
    { "fake_angle", ANGLE, 60 }, { "ang", ANGLE, 60 }, { "angle", ANGLE, 60 }, { "spin_angle", ANGLE, 60 }, { "sword_ang", ANGLE, 60 },
    { "xs", SCALE, 0.5f }, { "ys", SCALE, 0.5f }, { "fake_scale", SCALE, 0.5f }, { "sword_xs", SCALE, 0.5f },
};
const int kPose = sizeof g_pose / sizeof *g_pose;

// Arrays that a draw event counts up itself (+= per draw; sweep of all draw events with yycincr.js).
const char* const kDrawArrays[] = { "arrow_fx" };
const int kArrays = sizeof kDrawArrays / sizeof *kDrawArrays;
int g_arrayId[kArrays];

// The two objects one can paint on (rooms AT_Boss, AZ_2) spray half-transparent paint into a kept (and saved) surface on
// every draw: a second draw would paint twice as strong. While one is in the room the game stays at its own 60.
const char kPaintVar[] = "make_surface_image";   // instance variable only these two have
int g_paintId = -1;

const float kMaxMove = 200, kMaxLayerMove = 400, kMaxTurn = 60, kMaxScale = 0.5f;

// ---------------------------------------------------------------------------------------
// Snapshots: where everything stood at the draw of the last tick and of this one

struct InstSnap {
    void* p; int id; int sprite; uint32_t flags, have;
    float f[F_COUNT];
    double pose[kPose];
};
struct LayerSnap { void* p; float x, y; };
struct CamSnap { void* p; uint8_t dirty; float v[kCamFloats]; };
struct Snap {
    void* room = nullptr;
    bool paint = false;
    std::vector<InstSnap> inst;
    std::vector<LayerSnap> layer;
    std::vector<CamSnap> cam;
    void Clear() { room = nullptr; paint = false; inst.clear(); layer.clear(); cam.clear(); }
};
Snap g_snaps[2];
Snap *g_now = &g_snaps[0], *g_prev = &g_snaps[1];
std::unordered_map<void*, int> g_prevAt;   // instance -> index in g_prev->inst

template <class F> void EachInst(void* room, F f) {
    for (void *i = Fld<void*>(room, R_INST), *n; i; i = n) { n = Fld<void*>(i, I_NEXT); f(i); }
}

template <class F> void EachCamera(void* room, F f) {
    void** cams = At<void**>(G_CAMERAS + 0x10);
    int n = At<int>(G_CAMERAS + 0x20);
    if (!cams) return;
    void* seen[8]; int ns = 0;
    for (int k = 0; k < 8; k++) {
        void* view = Fld<void*>(room, R_VIEWS + k * 8);
        if (!view || !Fld<uint8_t>(view, V_VISIBLE)) continue;
        int id = Fld<int>(view, V_CAMERA);
        void* cam = nullptr;
        for (int i = 0; id >= 0 && i < n && !cam; i++) if (cams[i] && Fld<int>(cams[i], C_ID) == id) cam = cams[i];
        for (int i = 0; i < ns; i++) if (seen[i] == cam) cam = nullptr;   // two views on one camera
        if (cam) { seen[ns++] = cam; f(cam); }
    }
}

void Take(Snap& s, void* room) {
    s.Clear();
    s.room = room;
    EachInst(room, [&](void* i) {
        s.inst.emplace_back();
        InstSnap& t = s.inst.back();
        t.p = i; t.id = Fld<int>(i, I_ID); t.sprite = Fld<int>(i, I_SPRITE); t.flags = Fld<uint32_t>(i, I_FLAGS);
        memcpy(t.f, (uint8_t*)i + I_FIELDS, sizeof t.f);
        t.have = 0;
        if (g_paintId >= 0 && FindVar(i, g_paintId)) s.paint = true;
        for (int k = 0; k < kPose; k++) {
            RValue* v = FindVar(i, g_pose[k].id);
            if (v && (v->kind & KIND_MASK) == VALUE_REAL) { t.pose[k] = v->real; t.have |= 1u << k; }
        }
    });
    for (void* l = Fld<void*>(room, R_LAYERS); l; l = Fld<void*>(l, L_NEXT)) s.layer.push_back({ l, Fld<float>(l, L_X), Fld<float>(l, L_Y) });
    EachCamera(room, [&](void* c) {
        s.cam.emplace_back();
        CamSnap& t = s.cam.back();
        t.p = c; t.dirty = Fld<uint8_t>(c, C_DIRTY);
        memcpy(t.v, (uint8_t*)c + C_MAT, sizeof t.v);
    });
}

float Turn(double d) { return (float)(d - 360.0 * floor((d + 180.0) / 360.0)); }   // shortest way round

// Halfway between a and b, or b when the change is no movement (jump, NaN).
float Mid(float a, float b, float limit) { float d = b - a; return fabsf(d) <= limit ? b - d * 0.5f : b; }

bool CameraCut(const CamSnap& a, const CamSnap& b) {
    float w = Fld<float>(b.p, C_W) * 0.25f, h = Fld<float>(b.p, C_H) * 0.25f;
    auto far_ = [&](int off, float lim) { int i = (off - C_MAT) / 4; return !(fabsf(b.v[i] - a.v[i]) <= lim); };
    return far_(C_TX, w) || far_(C_X, w) || far_(C_TY, h) || far_(C_X + 4, h);
}

// Put everything halfway between g_prev and g_now. A camera cut keeps the whole picture unblended.
void Blend() {
    for (auto& c : g_now->cam) for (auto& p : g_prev->cam) if (p.p == c.p && CameraCut(p, c)) return;
    for (auto& c : g_now->cam) for (auto& p : g_prev->cam) if (p.p == c.p) {
        float* v = &Fld<float>(c.p, C_MAT);
        for (int k = 0; k < kCamFloats; k++) v[k] = p.v[k] + (c.v[k] - p.v[k]) * 0.5f;
    }
    size_t li = 0;
    for (auto& l : g_now->layer) {   // same order in both snapshots unless layers came or went
        if (li >= g_prev->layer.size() || g_prev->layer[li].p != l.p) {
            for (li = 0; li < g_prev->layer.size() && g_prev->layer[li].p != l.p; li++) {}
            if (li >= g_prev->layer.size()) continue;
        }
        Fld<float>(l.p, L_X) = Mid(g_prev->layer[li].x, l.x, kMaxLayerMove);
        Fld<float>(l.p, L_Y) = Mid(g_prev->layer[li].y, l.y, kMaxLayerMove);
        li++;
    }
    for (auto& s : g_now->inst) {
        auto it = g_prevAt.find(s.p);
        if (it == g_prevAt.end()) continue;
        const InstSnap& o = g_prev->inst[it->second];
        if (o.id != s.id) continue;            // another instance at the same address
        if (!(fabsf(s.f[F_X] - o.f[F_X]) <= kMaxMove && fabsf(s.f[F_Y] - o.f[F_Y]) <= kMaxMove)) continue;   // moved elsewhere
        float* f = &Fld<float>(s.p, I_FIELDS);
        f[F_X] = Mid(o.f[F_X], s.f[F_X], kMaxMove);
        f[F_Y] = Mid(o.f[F_Y], s.f[F_Y], kMaxMove);
        float da = Turn((double)s.f[F_ANGLE] - o.f[F_ANGLE]);
        if (da != 0 && fabsf(da) <= kMaxTurn) f[F_ANGLE] = s.f[F_ANGLE] - da * 0.5f;
        if (o.sprite == s.sprite) {
            // a change of sign is the sprite turning round, not a squash
            if (o.f[F_XS] * s.f[F_XS] > 0) f[F_XS] = Mid(o.f[F_XS], s.f[F_XS], kMaxScale);
            if (o.f[F_YS] * s.f[F_YS] > 0) f[F_YS] = Mid(o.f[F_YS], s.f[F_YS], kMaxScale);
            // Skeletons only, forwards only: the runner replays the whole animation to go back, so never
            // before the frame the skeleton already shows (first float of its state).
            float* skel = Fld<float*>(s.p, I_SKEL);
            float a = o.f[F_INDEX], b = s.f[F_INDEX];
            if (skel && b > a && b - a <= 3) {
                float m = a + (b - a) * 0.5f;
                if (*skel > m) m = *skel < b ? *skel : b;
                f[F_INDEX] = m;
            }
        }
        bool zooms = false;
        for (int k = 0; k < kPose; k++) {
            if (!((s.have & o.have) >> k & 1) || s.pose[k] == o.pose[k]) continue;
            double a = o.pose[k], b = s.pose[k], d = b - a;
            if (g_pose[k].kind == ZOOM) { zooms = fabs(d) > g_pose[k].limit; continue; }   // eases on by tiny steps; listed before xpos / ypos
            if (g_pose[k].kind == MAP && zooms) continue;
            if (g_pose[k].kind == ANGLE) d = Turn(d);
            if (!(fabs(d) <= g_pose[k].limit) || (g_pose[k].kind == SCALE && a * b <= 0)) continue;
            if (RValue* v = FindVar(s.p, g_pose[k].id)) v->real = b - d * 0.5;
        }
    }
}

// ---------------------------------------------------------------------------------------
// Undo of the in-between draw

struct SavedVar { void* obj; RValue* v; RValue val; };
struct SavedItem { void* obj; int var, index; RValue val; };
std::vector<SavedVar> g_vars;
std::vector<SavedItem> g_items;
uint8_t g_rng[kRngBytes];
uint32_t g_rngSeed;
std::unordered_map<void*, char> g_live;

GmArray* ArrayVar(void* obj, int id) {
    RValue* v = FindVar(obj, id);
    if (!v || (v->kind & KIND_MASK) != VALUE_ARRAY) return nullptr;
    GmArray* a = (GmArray*)v->ptr;
    return a && a->data && a->count > 0 && a->count <= 64 ? a : nullptr;
}

void SaveState(void* room) {
    g_vars.clear();
    g_items.clear();
    auto add = [](void* o) {
        VarMap* m = Fld<VarMap*>(o, I_VARS);
        if (!m || !m->e) return;
        for (uint32_t i = 0; i <= m->mask; i++)
            if (m->e[i].hash && m->e[i].v && Scalar(*m->e[i].v)) g_vars.push_back({ o, m->e[i].v, *m->e[i].v });
    };
    if (void* g = At<void*>(G_GLOBAL)) add(g);
    EachInst(room, add);
    for (int k = 0; k < kArrays; k++) if (g_arrayId[k] >= 0) EachInst(room, [&](void* i) {
        if (GmArray* a = ArrayVar(i, g_arrayId[k]))
            for (int n = 0; n < a->count; n++) if (Scalar(a->data[n])) g_items.push_back({ i, g_arrayId[k], n, a->data[n] });
    });
    memcpy(g_rng, B + G_RNG, sizeof g_rng);
    g_rngSeed = At<uint32_t>(G_RNGSEED);
}

void RestoreState(void* room) {
    // Drawing may destroy instances: only those still in the room are touched.
    g_live.clear();
    EachInst(room, [](void* i) { g_live[i] = 1; });
    void* global = At<void*>(G_GLOBAL);
    void* last = nullptr;
    bool ok = false;
    for (auto& s : g_vars) {
        if (s.obj != last) { last = s.obj; ok = last == global || g_live.count(last); }
        // A number that became a surface, list ... (made by this draw) stays, or it would be made again every tick.
        if (ok && Scalar(*s.v) && (s.v->i64 != s.val.i64 || s.v->kind != s.val.kind)) *s.v = s.val;
    }
    for (auto& s : g_items) {   // looked up again: writing to an array may have copied it
        GmArray* a = g_live.count(s.obj) ? ArrayVar(s.obj, s.var) : nullptr;
        if (a && s.index < a->count && Scalar(a->data[s.index])) a->data[s.index] = s.val;
    }
    for (auto& s : g_now->inst) {
        if (!g_live.count(s.p)) continue;
        float* f = &Fld<float>(s.p, I_FIELDS);
        int from = Fld<int>(s.p, I_SPRITE) == s.sprite ? 0 : F_SPEED;   // another sprite: its frame stays with it
        if (memcmp(f + from, s.f + from, sizeof(float) * (F_COUNT - from)) != 0)
            memcpy(f + from, s.f + from, sizeof(float) * (F_COUNT - from));
        // The collision box was out of date and got computed from the in-between place: once more, from the real one.
        uint32_t& fl = Fld<uint32_t>(s.p, I_FLAGS);
        if ((s.flags & kBboxDirty) && !(fl & kBboxDirty)) { fl |= kBboxDirty; ((FnInst)(B + FN_BBOX))(s.p); }
    }
    for (auto& l : g_now->layer) { Fld<float>(l.p, L_X) = l.x; Fld<float>(l.p, L_Y) = l.y; }
    for (auto& c : g_now->cam) { memcpy((uint8_t*)c.p + C_MAT, c.v, sizeof c.v); Fld<uint8_t>(c.p, C_DIRTY) = c.dirty; }
    memcpy(B + G_RNG, g_rng, sizeof g_rng);
    At<uint32_t>(G_RNGSEED) = g_rngSeed;
}

// ---------------------------------------------------------------------------------------
// Skeleton animation events: the runner fires them while drawing and they run game code (end of an attack ...), so
// during the in-between draw they are kept and run right after the state is back.
struct SpineEvent { void* data; int pad, i; float f; int pad2; const char* str; };
struct SpineEntry { uint8_t pad[0x30]; int track; uint8_t rest[0x100]; };
typedef void (*FnAnimCb)(void* state, int type, SpineEntry* entry, SpineEvent* ev);
struct HeldEvent { void* inst; int track; SpineEvent ev; };
std::vector<HeldEvent> g_events;

void OnAnimEvent(void* state, int type, SpineEntry* entry, SpineEvent* ev) {
    if (!g_fpsExtraDraw || type != 5) { ((FnAnimCb)(B + FN_ANIMCB))(state, type, entry, ev); return; }
    void* inst = At<void*>(G_SKELINST);
    if (inst && entry && ev && ev->data) g_events.push_back({ inst, entry->track, *ev });
}

void RunHeldEvents(void* room) {
    if (g_events.empty()) return;
    std::vector<HeldEvent> list;
    list.swap(g_events);
    for (auto& e : list) {
        bool live = false;
        EachInst(room, [&](void* i) { if (i == e.inst && !(Fld<uint32_t>(i, I_FLAGS) & kGone)) live = true; });
        if (!live) continue;
        SpineEntry entry = {};
        entry.track = e.track;
        void* was = At<void*>(G_SKELINST);
        At<void*>(G_SKELINST) = e.inst;
        ((FnAnimCb)(B + FN_ANIMCB))(nullptr, 5, &entry, &e.ev);
        At<void*>(G_SKELINST) = was;
    }
}

// Typewriter of the text library (Scribble): one step per tick, with sounds and callbacks into game code.
typedef RValue* (*FnScript)(void* self, void* other, RValue* result, int argc, RValue** args);
FnScript oTypistTick;
unsigned g_typistTicks = 0;
RValue* OnTypistTick(void* self, void* other, RValue* result, int argc, RValue** args) {
    if (!g_fpsExtraDraw) { g_typistTicks++; return oTypistTick(self, other, result, argc, args); }
    result->i64 = 0;
    result->kind = VALUE_UNDEFINED;
    return result;
}

// ---------------------------------------------------------------------------------------
// Pacing. All times in seconds.

double Now() {
    static double f = 0;
    LARGE_INTEGER q;
    if (f == 0) { QueryPerformanceFrequency(&q); f = (double)q.QuadPart; }
    QueryPerformanceCounter(&q);
    return q.QuadPart / f;
}

void WaitUntil(double t) {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* high resolution */, TIMER_ALL_ACCESS);
    for (;;) {
        double d = t - Now();
        if (d <= 0) return;
        if (timer && d > 0.0012) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((d - 0.0008) * 1e7);
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(timer, 50); continue; }
        }
        if (!timer && d > 0.003) { Sleep(1); continue; }
        YieldProcessor();
    }
}

const double kIdle = 0.001;       // time per tick left to the runner's own idle work (freeing memory, background jobs)
const double kLate = 0.002;       // a tick this late counts as "too slow for 120"

bool g_on = false;                // installed and wanted
bool g_shown = false;             // the in-between picture of this tick is on the screen
double g_T = 1 / 60.0;            // tick length
double g_grid = 0;                // when this tick's first picture is due, 0 = not running
double g_lead = 0.004;            // step + in-between draw take this long
double g_free = 0;                // when the last tick's work ended
double g_offUntil = 0;            // too slow: the game's own 60 until then
int g_lateTicks = 0, g_window = 0;
bool g_hzOk = false;

struct Stats { unsigned ticks, extra, late, offs; double cost, costMax; } g_st = {}, g_stLast = {};

// The runner's present without its own timing: Vsync stays as the game set it.
void Present() {
    int& method = At<int>(G_VSYNCMETHOD);
    int was = method;
    method = 0;
    ((FnFlip)(B + FN_FLIP))(1);
    if (method == 0) method = was;
}

// ---------------------------------------------------------------------------------------
// [Debug] test tools
bool g_dbgOff = false;            // F11
int g_dbgShots = 0;               // F3: pictures still to save
int g_dbgSet = 0;

// The picture on the screen as [Debug] CaptureDir=<folder>\\<set>_<nn>_<half|real>.bmp
void DebugShot(const char* kind) {
    if (g_dbgShots <= 0) return;
    int n = 8 - g_dbgShots--;
    static int idZoom = VarId("zoom"), idX = VarId("xpos");
    if (n == 1) EachInst(At<void*>(G_ROOM), [&](void* i) { RValue *z = FindVar(i, idZoom), *x = FindVar(i, idX); if (z && x) LogLine("debug: map zoom %.6f xpos %.3f", z->real, x->real); });
    Sleep(60);                    // until the desktop shows it
    std::string dir = IniDebugString(L"CaptureDir");
    HWND w = GameWindow();
    RECT r;
    if (dir.empty() || !w || !GetClientRect(w, &r) || r.right <= 0) return;
    POINT o = { 0, 0 };
    ClientToScreen(w, &o);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = r.right; bi.bmiHeader.biHeight = r.bottom; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 24;
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    auto fDc = (HDC(WINAPI*)(HDC))GetProcAddress(gdi, "CreateCompatibleDC");
    auto fDib = (HBITMAP(WINAPI*)(HDC, const BITMAPINFO*, UINT, void**, HANDLE, DWORD))GetProcAddress(gdi, "CreateDIBSection");
    auto fSel = (HGDIOBJ(WINAPI*)(HDC, HGDIOBJ))GetProcAddress(gdi, "SelectObject");
    auto fBlt = (BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, DWORD))GetProcAddress(gdi, "BitBlt");
    auto fDel = (BOOL(WINAPI*)(HGDIOBJ))GetProcAddress(gdi, "DeleteObject");
    auto fDelDc = (BOOL(WINAPI*)(HDC))GetProcAddress(gdi, "DeleteDC");
    void* px = nullptr;
    HDC screen = GetDC(nullptr), dc = fDc(screen);
    HBITMAP bmp = fDib(dc, &bi, 0, &px, nullptr, 0);
    if (bmp) {
        HGDIOBJ was = fSel(dc, bmp);
        fBlt(dc, 0, 0, r.right, r.bottom, screen, o.x, o.y, SRCCOPY);
        DWORD bytes = ((r.right * 3 + 3) & ~3) * r.bottom, done;
        BITMAPFILEHEADER fh = { 0x4D42, 54 + bytes, 0, 0, 54 };
        char path[1024];
        snprintf(path, sizeof path, "%s\\%02d_%d_%s.bmp", dir.c_str(), g_dbgSet, n, kind);
        HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            WriteFile(f, &fh, 14, &done, nullptr);
            WriteFile(f, &bi.bmiHeader, 40, &done, nullptr);
            WriteFile(f, px, bytes, &done, nullptr);
            CloseHandle(f);
        } else LogLine("debug: cannot write %s", path);
        fSel(dc, was);
        fDel(bmp);
    }
    fDelDc(dc);
    ReleaseDC(nullptr, screen);
    double p[4];
    LogLine("debug: picture %02d_%d %s", g_dbgSet, n, kind);
    if (DebugTrack(p)) LogLine("debug:   tracked object at %.3f %.3f z %.3f", p[1], p[2], p[3]);
}

// [Debug] Track=o_Player: its place after every step that moved it.
void DebugMove(double now) {
    static bool want = !IniDebugString(L"Track").empty();
    static double last[4] = {}, t0 = now;
    double p[4];
    if (!want || !DebugTrack(p) || !memcmp(p, last, sizeof p)) return;
    memcpy(last, p, sizeof p);
    LogLine("pos %d %u %.4f %.3f %.3f %.3f", g_dbgOff ? 60 : 120, g_st.ticks, now - t0, p[1], p[2], p[3]);
}

void CheckMonitor(double now) {
    static double next = 0;
    if (now < next) return;
    next = now + 5;
    HWND w = GameWindow();
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof mi;
    DEVMODEW dm = {};
    dm.dmSize = sizeof dm;
    int hz = 0;
    if (w && GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) hz = (int)dm.dmDisplayFrequency;
    static int last = -1;
    g_hzOk = hz >= 119;           // with Vsync, a slower monitor would slow the game down
    if (hz != last) { last = hz; LogLine("fps: monitor %d Hz -> %s", hz, g_hzOk ? "120 pictures per second" : "the game's own 60 (needs 120 Hz or more)"); }
}

bool WantExtra(double now, void* room) {
    if (!g_on || g_dbgOff || !room || At<int>(G_NEWROOM) != -1 || At<int>(G_RESETCOUNT) > 0) return false;
    CheckMonitor(now);
    if (!g_hzOk || now < g_offUntil || g_now->paint) return false;
    double sp = ((FnSpeed)(B + FN_SPEED))(B + G_TIMEROBJ);
    if (!(sp >= 59 && sp <= 61)) return false;
    g_T = 1 / sp;
    return g_prev->room == room;
}

// Parts that only touch memory, isolated: an exception switches the feature off, the game goes on at 60.
template <class F> bool Guard(const char* what, F f) {
    struct Run { static bool Go(F& g, unsigned& code) { __try { g(); return true; } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) { return false; } } };
    unsigned code = 0;
    if (Run::Go(f, code)) return true;
    g_on = false;
    LogLine("[fault] fps %s: exception %08X - back to the game's 60 FPS", what, code);
    return false;
}

// Counters while F11 has the in-between pictures off, same pace as the log line of OnFlip.
void DebugStats(double now) {
    static double at = 0;
    static unsigned ticks = 0, typed = 0;
    if (at == 0 || now - at > 7) { at = now; ticks = g_st.ticks; typed = g_typistTicks; }
    if (now - at < 5) return;
    LogLine("fps off (F11): %.2f steps/s, typewriter %.2f/s", (g_st.ticks - ticks) / (now - at), (g_typistTicks - typed) / (now - at));
    at = now; ticks = g_st.ticks; typed = g_typistTicks;
}

void OnDraw() {
    g_shown = false;
    if (!g_on) { ((FnV)(B + FN_DRAW))(); return; }
    double t0 = Now();
    void* room = At<void*>(G_ROOM);
    bool snapped = room && Guard("snapshot", [&] { Take(*g_now, room); });
    if (snapped && WantExtra(t0, room) && Guard("save", [&] { SaveState(room); if (SimHas("fault:fps")) RaiseException(0xE0000001, 0, 0, nullptr); })) {
        double t1 = Now();
        bool blended = Guard("blend", [&] { Blend(); });
        if (blended) {
            g_fpsExtraDraw = true;
            ((FnV)(B + FN_DRAW))();
            g_fpsExtraDraw = false;
        }
        double t2 = Now();
        Guard("restore", [&] { RestoreState(room); });
        RunHeldEvents(room);
        double t3 = Now();
        double cost = (t1 - t0) + (t3 - t2);
        g_st.cost += cost;
        if (cost > g_st.costMax) g_st.costMax = cost;
        if (blended) {
            if (g_free > 0) {                     // work since the last tick's end = how early a tick must start
                double c = t3 - g_free + 0.0005;
                g_lead = c > g_lead ? c : g_lead + (c - g_lead) * 0.02;
                if (g_lead > 0.007) g_lead = 0.007;
            }
            if (g_grid <= 0) g_grid = t3;
            WaitUntil(g_grid);
            Present();
            DebugShot("half");
            ((FnV)(B + FN_BEGIN))();
            g_shown = true;
            g_st.extra++;
        }
    }
    if (snapped) {                                // this tick becomes "the last one"
        Snap* s = g_prev; g_prev = g_now; g_now = s;
        g_prevAt.clear();
        for (size_t i = 0; i < g_prev->inst.size(); i++) g_prevAt[g_prev->inst[i].p] = (int)i;
    }
    ((FnV)(B + FN_DRAW))();
}

void OnFlip(uint8_t mode) {
    g_st.ticks++;
    if (g_cfg.debug && mode) DebugMove(Now());
    if (!mode) g_prev->room = nullptr;            // no picture this tick (room change): "the last tick" is too old
    if (!mode || !g_shown) {                      // the game's own path and timing
        ((FnFlip)(B + FN_FLIP))(mode);
        g_grid = 0; g_free = 0;
        g_shown = false;
        if (g_dbgOff) DebugStats(Now());
        return;
    }
    g_shown = false;
    WaitUntil(g_grid + g_T * 0.5);
    Present();
    DebugShot("real");
    g_grid += g_T;
    double now = Now();
    double start = g_grid - g_lead;               // the next step begins here
    if (++g_window > 120) { g_window = 0; g_lateTicks = 0; }
    if (now > start + kLate) {
        g_st.late++;
        if (++g_lateTicks >= 30) {                // a quarter of the last two seconds
            g_offUntil = now + 10;
            g_lateTicks = g_window = 0;
            if (g_st.offs++ < 20) LogLine("fps: too slow for 120 - the game's own 60 for 10 s");
        }
    }
    if (now > start) g_grid = now + g_lead;       // late: like the game, slow down instead of rushing after
    else WaitUntil(start - kIdle);
    // Tell the runner how much of its frame is left, or it would wait a second time.
    At<long long>(G_FRAMESTART) = ((FnTimer)(B + FN_TIMER))() - (long long)((g_T - (now > start ? 0 : kIdle)) * 1e6);
    g_free = Now() + (now > start ? 0 : kIdle);

    static double logAt = 0;
    if (logAt == 0) logAt = now;
    static unsigned typed = 0;
    double every = g_cfg.debug ? 5 : 60;
    if (now - logAt >= every) {
        static int lines = 0;
        double s = now - logAt;
        unsigned dt = g_st.ticks - g_stLast.ticks, dx = g_st.extra - g_stLast.extra;
        if (lines++ < (g_cfg.debug ? 2000 : 5))
            LogLine("fps: %.2f steps/s, %.2f pictures/s, late ticks %u, lead %.2f ms, mod cost %.3f ms per tick, %u instances, %u variables, typewriter %.2f/s", dt / s, (dt + dx) / s,
                g_st.late - g_stLast.late, g_lead * 1000, dx ? (g_st.cost - g_stLast.cost) * 1000 / dx : 0.0, (unsigned)g_prev->inst.size(), (unsigned)g_vars.size(), (g_typistTicks - typed) / s);
        typed = g_typistTicks;
        logAt = now;
        g_stLast = g_st;
    }
}

// ---------------------------------------------------------------------------------------
// Install

uint32_t Rel(uint32_t at) { return at + 4 + *(int32_t*)(B + at); }
bool Calls(uint32_t site, uint32_t fn) { return B[site] == 0xE8 && Rel(site + 1) == fn; }

// Point a rel32 (call, or lea with the displacement at +3) at our function through a jump near the exe.
bool Retarget(uint32_t dispAt, void* fn) {
    uint8_t* t = AllocNearExe(16);
    if (!t) return false;
    uint8_t jmp[14] = { 0xFF, 0x25 };
    memcpy(jmp + 6, &fn, 8);
    memcpy(t, jmp, sizeof jmp);
    int32_t d = (int32_t)(t - (B + dispAt + 4));
    WriteGameCode(B + dispAt, &d, 4);
    return true;
}

}  // namespace

void FpsInstall() {
    if (g_cfg.fps != 120 || !g_cfg.enabled) { LogLine("fps: the game's own 60 (Fps=%d, Enabled=%d)", g_cfg.fps, g_cfg.enabled); return; }
    B = g_mod.base;
    auto* nt = (IMAGE_NT_HEADERS64*)(B + ((IMAGE_DOS_HEADER*)B)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != EXE_STAMP || SimHas("miss:fps")) {
        LogLine("NOT available: 120 FPS (made for another build of the game) - the game's own 60");
        return;
    }
    static const uint8_t lea[] = { 0x48, 0x8D, 0x0D };
    static const uint8_t getId[] = { 0x8B, 0x81, I_ID, 0, 0, 0 };
    if (!Calls(SITE_DRAW, FN_DRAW) || !Calls(SITE_FLIP, FN_FLIP) || !Calls(SITE_BEGIN, FN_BEGIN) || !Calls(SITE_SPEED, FN_SPEED) ||
        !Calls(SITE_TIMER, FN_TIMER) || !Calls(SITE_BBOX, FN_BBOX) || memcmp(B + SITE_ANIMCB, lea, 3) != 0 || Rel(SITE_ANIMCB + 3) != FN_ANIMCB ||
        memcmp(B + GET_ID, getId, sizeof getId) != 0) {
        LogLine("NOT available: 120 FPS (engine code differs) - the game's own 60");
        return;
    }
    int found = 0;
    for (auto& p : g_pose) { p.id = VarId(p.name); found += p.id >= 0; }
    for (int k = 0; k < kArrays; k++) g_arrayId[k] = VarId(kDrawArrays[k]);
    g_paintId = VarId(kPaintVar);
    // mov rax,rsp; mov [rax+20h],r9d; mov [rax+18h],r8; mov [rax+10h],rdx
    oTypistTick = (FnScript)InlineHook((uint8_t*)GmlFuncAddr("Script___tick@anon@21337@__scribble_class_typist___scribble_class_typist"),
        "48 8B C4 44 89 48 20 4C 89 40 18 48 89 50 10", 15, (void*)OnTypistTick, "typewriter tick");
    if (!oTypistTick) { LogLine("NOT available: 120 FPS (typewriter not found) - the game's own 60"); return; }
    if (!Retarget(SITE_ANIMCB + 3, (void*)OnAnimEvent) || !Retarget(SITE_FLIP + 1, (void*)OnFlip) || !Retarget(SITE_DRAW + 1, (void*)OnDraw)) {
        LogLine("NOT available: 120 FPS (no memory near the exe) - the game's own 60");
        return;
    }
    g_on = true;
    LogLine("fps: 120 pictures per second, logic stays at 60 (%d of %d pose variables)", found, kPose);
}

void FpsDebugToggle() { g_dbgOff = !g_dbgOff; LogLine("debug: in-between pictures %s", g_dbgOff ? "off" : "on"); }
void FpsDebugCapture() { g_dbgSet++; g_dbgShots = 8; }

void FpsExitSummary() {
    if (!g_st.extra) return;
    LogLine("exit: fps %u ticks, %u in-between pictures, %u late ticks, %u times too slow, mod cost avg %.3f ms max %.3f ms", g_st.ticks, g_st.extra, g_st.late, g_st.offs,
        g_st.cost * 1000 / g_st.extra, g_st.costMax * 1000);
}
