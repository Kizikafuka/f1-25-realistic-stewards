// SPDX-License-Identifier: MIT
// Realistic Stewards: judges car-to-car contacts in a race like real stewards do (who caused it, what it cost the other
// car) and gives the car at fault the game's own time penalty. The game's stewards almost never penalise AI cars; this
// addon fills that gap and leaves the game's own rules running as they are.
//
// How it works
// - Contacts: the core's telemetry.collision event (the game's own collision report), plus our own check of the live
//   positions every frame (two cars whose footprints overlap), in case the event does not reach us. One contact per pair
//   per 3 s.
// - Judging, 2.5 s after the contact (so we can see what it did):
//     fault: rear-end = the car behind; side contact = the car that moved sideways into the other (clearly faster
//            sideways); otherwise a racing incident (no penalty, like real stewards).
//     cost to the other car: retired, lost most of its speed or 3+ places = big (10 s); lost a place or real speed =
//            small (5 s); nothing lost = no further action. Lap 1 is judged more leniently (one step down).
// - Penalties go through the game's own Sess_Issue_TimePenalty (a launcher binding), so they show up in the game's
//   penalty list, results and timing like any other penalty. The rules object it needs is taken from
//   Sess_RuleManager_Initialise (also a launcher binding, wrapped, not replaced). Nothing is issued until it is known.
// - The game's own penalties are logged too (wrapped, passed on unchanged), so the log shows both sides.
// All game calls happen on the game's frame thread; the event handler only queues.
#include <windows.h>
#include <shlobj.h>

#define ADDON_STR2(x) #x
#define ADDON_STR(x) ADDON_STR2(x)
#ifdef ADDON_VERSION_RAW
#define ADDON_VERSION ADDON_STR(ADDON_VERSION_RAW)
#else
#define ADDON_VERSION "?"
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <swofty/events.hpp>
#include <swofty/live.hpp>
#include <swofty/mixin.hpp>
#include <swofty/storage.hpp>

#include "../../include/kizi_steward_events.h"

// Our two add-on events (kizi_steward_events.h): the C payloads plus the point name and version swofty::events needs.
// The static `version` hides the payload's field of the same name, so the fields are set through the base type.
struct InvestigationEvent : KiziStewardInvestigation {
    static constexpr const char *point = KIZI_STEWARD_EVENT_INVESTIGATION;
    static constexpr uint32_t version = KIZI_STEWARD_EVENTS_VERSION;
};
struct DecisionEvent : KiziStewardDecision {
    static constexpr const char *point = KIZI_STEWARD_EVENT_DECISION;
    static constexpr uint32_t version = KIZI_STEWARD_EVENTS_VERSION;
};
static_assert(sizeof(InvestigationEvent) == sizeof(KiziStewardInvestigation) && sizeof(DecisionEvent) == sizeof(KiziStewardDecision));

// The launcher bindings we use (official ids from the core's bindings file).
namespace swofty::game {
using Sess_RuleManager_Initialise_t = uint32_t(void *self, void *systems, void *components);
inline constexpr fn<"Sess_RuleManager_Initialise", Sess_RuleManager_Initialise_t> Sess_RuleManager_Initialise{};
using Sess_Issue_TimePenalty_t = void(void *rules, uint8_t *incident, uint32_t reason, uint32_t seconds);
inline constexpr fn<"Sess_Issue_TimePenalty", Sess_Issue_TimePenalty_t> Sess_Issue_TimePenalty{};
using Sess_Issue_Warning_t = void(void *rules, uint8_t *incident, uint32_t reason);
inline constexpr fn<"Sess_Issue_Warning", Sess_Issue_Warning_t> Sess_Issue_Warning{};
using Sess_Issue_DriveThrough_t = void(void *rules, uint8_t *incident, uint32_t reason);
inline constexpr fn<"Sess_Issue_DriveThrough", Sess_Issue_DriveThrough_t> Sess_Issue_DriveThrough{};
using Sess_Invalidate_Lap_Thunk_t = void(void *rules, uint32_t vehicle, uint32_t reason, char mode);
inline constexpr fn<"Sess_Invalidate_Lap_Thunk", Sess_Invalidate_Lap_Thunk_t> Sess_Invalidate_Lap_Thunk{};
}  // namespace swofty::game

constexpr bool enabled = true;   // no option: the launcher turns the addon itself on and off (0.5.2)
SWOFTY_SETTING(std::string_view, mode, "penalise");      // penalise: issue penalties; log: only write what they would be
SWOFTY_SETTING(std::string_view, who, "ai");             // ai: only AI cars get our penalties (the game judges you); all: everyone
SWOFTY_SETTING(std::string_view, strictness, "realistic");   // lenient, realistic, strict
SWOFTY_SETTING(bool, lap1_lenient, true);
// Contacts from the live positions: off for good (0.5.2). At Baku 2026-11-30 it gave Norris 5 s for a slipstream pass the
// game never reported as a contact; the game's own collision reports catch the real ones (81 in 13 laps).
constexpr bool position_contacts = false;
SWOFTY_SETTING(bool, detail_log, false);                 // every contact in the game log, not only the decisions
// 0.6.0: off by default and renamed (the launcher keeps saved values): the game never deletes an AI lap and never runs
// its corner-cutting judge for AI cars (Baku, Austria, Bahrain 2026-11/12), so both only work for cars the game judges.
SWOFTY_SETTING(bool, limits_strikes, false);             // count track limits strikes (warning, then penalties)
SWOFTY_SETTING(bool, limits_advantage, false);           // penalise a place gained off track and not given back
SWOFTY_SETTING(std::string_view, decision, "realistic"); // quick: at once; realistic: 20 s under investigation; slow: 60 s

namespace {

#define LOG(...) swofty::log("[steward] " __VA_ARGS__)

namespace live = swofty::live;

// The game's infringement reasons (the same numbers its UDP telemetry uses) and the penalty type for a time penalty.
constexpr uint32_t REASON_BIG_COLLISION = 3, REASON_SMALL_COLLISION = 4;
constexpr uint32_t REASON_CUT_GAINED_TIME = 7, REASON_CUT_OVERTAKE = 8;
constexpr uint8_t PEN_TIME = 4, PEN_WARNING = 5;

std::mutex g_mx;
void *g_rules = nullptr;          // the session's rule manager (from Sess_RuleManager_Initialise)
bool g_issuing = false;           // true while we call the game: our own calls are not logged as the game's
bool g_template_ok = false;       // a real incident record seen from the game
uint8_t g_template[0x40] = {};
int g_game_pens = 0, g_our_pens = 0, g_noted = 0, g_incidents = 0;

struct Snap {
    uint32_t v = 0;
    float pos[3]{}, vel[3]{};
    float speed = 0;   // m/s
    int place = 0, lap = 0;
    int tyres_bad = 0;  // wheels with a puncture or a burst tyre
    bool player = false;
};

constexpr ULONGLONG JUDGE_MS = 8000;   // how long after a contact we watch what it did before judging (a retirement
                                       // from terminal damage shows up to ~5 s after the hit)

// Every car's position and speed every 100 ms, the last 1.6 s: the game reports a collision a moment after the impact, when
// the cars are already tangled, so the fault is judged from where they were just before.
struct Motion {
    ULONGLONG t = 0;
    float pos[3]{}, vel[3]{};
    float lap_m = -1;
};
constexpr int HIST = 16;

// The track's direction, learned from the field (0.5.5): every 4 m of the lap, the average direction (x, z) the racing
// cars drive there. Sideways speed against the two cars' average direction always splits half and half (0.5.0-0.5.4 read
// "side 0.0" on every side contact); against the road, the car that moved across shows. The cars ahead have already
// driven every spot, so it works from lap 1; a car's own laps fill it too.
constexpr float FLOW_STEP = 4.f;
constexpr int FLOW_N = 2400;   // 9.6 km
struct Flow {
    float dx = 0, dz = 0;
    uint16_t n = 0;
};
Flow g_flow[FLOW_N];
Motion g_hist[SWOFTY_LIVE_MAX_CARS][HIST];
int g_hist_i = 0;
ULONGLONG g_hist_t = 0;

struct Contact {
    Snap a, b;      // at the moment the game reported it (places, speeds, tyres)
    Snap pa, pb;    // positions and speeds 0.35 s earlier, before the impact: who was where and going where
    ULONGLONG t0 = 0;
    const char *source = "";
    float min_a = 1e9f, min_b = 1e9f;   // each car's lowest speed (m/s) in the JUDGE_MS after the contact
    float max_split = 0;                // largest angle (deg) between the two cars' directions after it: knocked off line
    float oa[3]{}, ob[3]{};             // positions ~0.4 s before pa / pb: sideways movement from positions, not velocity
    float odt = 0;                      // seconds between oa/ob and pa/pb (0 = none)
    float lm_a = -1, lm_b = -1;         // lap distance (m) at pa / pb, for the road direction there (0.5.5)
    bool pit_a = false, pit_b = false;  // the car headed into the pits during the JUDGE_MS (0.6.4): its speed after that
                                        // and the places its stop costs are not the contact's doing
};

// The car is going into the pits or is in the pit lane (the pit limiter and the stop cost it speed and places).
bool pitting(const live::Car &c)
{
    if (live::in_pit(c))
        return true;
    auto ps = live::pit_status(c);
    return ps && *ps >= 1;
}

// What the stewards need to see, by strictness. closing: a rear-end counts as a clear hit from this closing speed (km/h);
// side: sideways speed difference (m/s) that makes one car the one moving into the other; minor / major: the speed the hit
// car lost MORE than the other car (a share of its speed: both slow down in a braking zone, so only the difference counts);
// places: places lost to other cars (not to the car that hit it) for a big consequence.
struct Thresholds {
    float closing_kmh, side_ms, minor_loss, major_loss;
    int major_places;
};
Thresholds thresholds()
{
    if (strictness == "strict")
        return {8.f, 1.2f, 0.15f, 0.40f, 2};
    if (strictness == "lenient")
        return {18.f, 2.5f, 0.35f, 0.60f, 4};
    return {12.f, 1.8f, 0.25f, 0.50f, 3};
}

// The race report: every contact, strike and decision with its numbers, kept in memory and written once when the session
// ends (the addon's storage, SwoftyMod\addon-storage\kizi.steward), so the log stays short and nothing is written while racing.
std::mutex g_rep_mx;
std::vector<std::string> g_report;
ULONGLONG g_race_t0 = 0;
void report(const std::string &line)
{
    std::lock_guard rk(g_rep_mx);
    if (g_report.size() < 4000)
        g_report.push_back(line);
}

// Collisions we penalised (pair key -> tick): the game's own warning or penalty for the same touch is then dropped.
std::mutex g_pen_mx;
std::map<uint32_t, ULONGLONG> g_recent_pen;

// The game's own decision on a collision (a warning or a small time penalty), held until the stewards have judged the
// same incident: then it is replaced by our penalty, or passed on unchanged. So the game's investigation (the broadcast
// overlay's UNDER INVESTIGATION card) ends in one decision. Under g_pen_mx; released on the frame thread.
struct Held {
    int kind;   // 0 warning, 1 time penalty, 2 drive-through
    void *rules;
    uint8_t inc[0x40];
    uint32_t reason, seconds;
    ULONGLONG t;
};
std::vector<Held> g_held;
using WarnFn = void (*)(void *, uint8_t *, uint32_t);
using TimeFn = void (*)(void *, uint8_t *, uint32_t, uint32_t);
WarnFn g_orig_warning = nullptr, g_orig_drive = nullptr;
TimeFn g_orig_time = nullptr;
int g_held_n = 0, g_replaced = 0;
int g_dropped = 0, g_inv_calls = 0;

std::vector<Contact> g_pending;                 // waiting to be judged
std::map<uint32_t, ULONGLONG> g_pair_t;         // pair key -> last contact tick
std::map<uint32_t, ULONGLONG> g_car_pen_t;      // vehicle -> last penalty tick (one penalty per car per 10 s)
std::map<uint32_t, uint32_t> g_p2v;             // participant -> vehicle
ULONGLONG g_prox_t = 0;

// ---- track limits state ----
struct TrackLimits {
    int lap = -1;
    bool valid = true;
    int strikes = 0;
    bool black_white = false;
    ULONGLONG last_breach = 0;
};
TrackLimits g_tl[live::max_cars];
struct Breach {
    uint32_t vehicle;
    uint32_t reason;   // the game's invalidation reason, or 0xffffffff when only the lap flag told us
    int mode;
    ULONGLONG t;
};
std::vector<Breach> g_breaches;               // from the game's lap invalidation (any thread), handled on the frame
struct PlaceSample {
    ULONGLONG t;
    int place[live::max_cars];
};
std::deque<PlaceSample> g_places;             // every car's place, every 250 ms, the last 4 s
struct AdvantageCheck {
    uint32_t vehicle;
    int place_before;
    std::vector<uint32_t> ahead_before;       // the cars in front of it just before it went off
    ULONGLONG t_check;
};
std::vector<AdvantageCheck> g_adv;
int g_tl_strikes = 0, g_tl_pens = 0;

float len3(const float *v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// Driver names, kept per car once known (0.6.4): the core does not always give a name (a car that retired, the moment
// a decision comes), and "car 19" in a decision means nothing to the player. Cleared each session.
std::mutex g_name_mx;
std::string g_names[live::max_cars];
uint32_t g_name_tick = 0;

std::string name_of(uint32_t v)
{
    auto n = live::driver_name(v);
    std::lock_guard nk(g_name_mx);
    if (n && !n->empty()) {
        auto sp = n->rfind(' ');
        std::string s = sp == std::string::npos ? *n : n->substr(sp + 1);   // surname, like the TV graphics
        if (v < live::max_cars)
            g_names[v] = s;
        return s;
    }
    if (v < live::max_cars && !g_names[v].empty())
        return g_names[v];
    return "car " + std::to_string(v);
}

void clear_names()
{
    std::lock_guard nk(g_name_mx);
    for (auto &s : g_names)
        s.clear();
}

std::optional<Snap> snap(uint32_t v)
{
    auto c = live::car(v);
    if (!c || !live::is_racer(*c) || !live::has(*c, SWOFTY_LIVE_HAVE_WORLD))
        return std::nullopt;
    Snap s;
    s.v = v;
    std::memcpy(s.pos, c->world_pos, sizeof s.pos);
    std::memcpy(s.vel, c->world_vel, sizeof s.vel);
    s.speed = len3(c->world_vel);
    s.place = c->position;
    s.lap = c->lap + 1;   // the live lap counts from 0 (race control calls the first lap "lap 1")
    s.player = live::is_player(*c);
    if (live::has(*c, SWOFTY_LIVE_HAVE_TYRE_DAMAGE))
        for (uint8_t t : c->tyre_damage)
            s.tyres_bad += t != 0 ? 1 : 0;
    return s;
}

bool race_running(const live::Session &s)
{
    if (s.type < 15 || s.type > 17)   // race, race 2, race 3
        return false;
    if (s.red_flag || s.chequered)
        return false;
    auto sc = live::safety_car(s);
    return sc == live::SafetyCar::none || sc == live::SafetyCar::unknown;
}

uint32_t pair_key(uint32_t a, uint32_t b) { return std::min(a, b) * 64 + std::max(a, b); }

// Queue a contact (from the event or the proximity check). Caller holds g_mx.
void queue_contact(uint32_t va, uint32_t vb, const char *source)
{
    if (va == vb || va >= live::max_cars || vb >= live::max_cars)
        return;
    const ULONGLONG now = GetTickCount64();
    ULONGLONG &last = g_pair_t[pair_key(va, vb)];
    if (last && now - last < 8000)
        return;   // the same battle: the game reports a touch several times while two cars run side by side
    last = now;
    auto sa = snap(va), sb = snap(vb);
    if (!sa || !sb)
        return;
    auto c1 = live::car(va), c2 = live::car(vb);
    if (live::in_pit(*c1) || live::in_pit(*c2))
        return;
    Contact c{*sa, *sb, *sa, *sb, now, source};
    c.pit_a = pitting(*c1);   // already heading for the pit entry (pit_status 1): slowing for it
    c.pit_b = pitting(*c2);
    // the newest sample at least 0.35 s old for both cars, and one ~0.4 s before that
    ULONGLONG pt = 0;
    for (int k = 1; k < HIST; ++k) {
        const int i = (g_hist_i - k + HIST * 2) % HIST;
        const Motion &ma = g_hist[va][i], &mb = g_hist[vb][i];
        if (!ma.t || !mb.t || now - ma.t > 1600)
            break;
        if (!pt && now - ma.t >= 350) {
            if (now - ma.t > 1200)
                break;
            pt = ma.t;
            std::memcpy(c.pa.pos, ma.pos, sizeof ma.pos);
            std::memcpy(c.pa.vel, ma.vel, sizeof ma.vel);
            std::memcpy(c.pb.pos, mb.pos, sizeof mb.pos);
            std::memcpy(c.pb.vel, mb.vel, sizeof mb.vel);
            c.pa.speed = len3(ma.vel);
            c.pb.speed = len3(mb.vel);
            c.lm_a = ma.lap_m;
            c.lm_b = mb.lap_m;
        } else if (pt && pt - ma.t >= 350) {
            std::memcpy(c.oa, ma.pos, sizeof c.oa);
            std::memcpy(c.ob, mb.pos, sizeof c.ob);
            c.odt = float(pt - ma.t) / 1000.f;
            break;
        }
    }
    g_pending.push_back(c);
}

// One motion sample for every racing car, every 100 ms (caller holds g_mx).
void sample_motion(const live::Session &ss, ULONGLONG now)
{
    if (now - g_hist_t < 100)
        return;
    g_hist_t = now;
    g_hist_i = (g_hist_i + 1) % HIST;
    ++g_name_tick;
    for (uint32_t v = 0; v < std::min<uint32_t>(ss.cars, live::max_cars); ++v) {
        Motion &m = g_hist[v][g_hist_i];
        auto c = live::car(v);
        if (!c || !live::is_racer(*c) || !live::has(*c, SWOFTY_LIVE_HAVE_WORLD)) {
            m.t = 0;
            continue;
        }
        m.t = now;
        std::memcpy(m.pos, c->world_pos, sizeof m.pos);
        std::memcpy(m.vel, c->world_vel, sizeof m.vel);
        m.lap_m = c->lap_m;
        if (g_name_tick % 20 == v % 20) {   // every 2 s, spread over the cars: learn the name while the car is running
            bool known;
            {
                std::lock_guard nk(g_name_mx);
                known = !g_names[v].empty();
            }
            if (!known)
                name_of(v);
        }
        // the flow map: racing cars at speed, not in the pit lane, not pointing the wrong way (a spin)
        const float hs = std::hypot(m.vel[0], m.vel[2]);
        const int k = int(c->lap_m / FLOW_STEP);
        if (hs < 10.f || c->lap_m < 0 || k >= FLOW_N || c->result_status != 2 || live::in_pit(*c))
            continue;
        Flow &f = g_flow[k];
        const float ux = m.vel[0] / hs, uz = m.vel[2] / hs;
        if (f.n >= 3) {
            const float fl = std::hypot(f.dx, f.dz);
            if (fl > 0.01f && (f.dx * ux + f.dz * uz) / fl < 0.8f)
                continue;   // > ~37 deg off the field's direction: spinning or rejoining
        }
        const float w = f.n < 10 ? 1.f / float(f.n + 1) : 0.1f;
        f.dx += (ux - f.dx) * w;
        f.dz += (uz - f.dz) * w;
        if (f.n < 60000)
            ++f.n;
    }
}

// The road's direction (horizontal unit; x, z) at a lap distance: the flow map around it (+-8 m). False if too few
// cars have driven there yet.
bool road_dir(float lap_m, float out[3])
{
    if (lap_m < 0)
        return false;
    const int k = int(lap_m / FLOW_STEP);
    float x = 0, z = 0;
    int n = 0;
    for (int d = -2; d <= 2; ++d) {
        const int i = k + d;
        if (i < 0 || i >= FLOW_N || g_flow[i].n < 2)
            continue;
        x += g_flow[i].dx * g_flow[i].n;
        z += g_flow[i].dz * g_flow[i].n;
        n += g_flow[i].n;
    }
    const float l = std::hypot(x, z);
    if (n < 4 || l < 0.01f)
        return false;
    out[0] = x / l;
    out[1] = 0;
    out[2] = z / l;
    return true;
}

uint32_t vehicle_of(int64_t participant)
{
    auto it = g_p2v.find(static_cast<uint32_t>(participant));
    if (it != g_p2v.end())
        return it->second;
    auto ss = live::session();
    if (ss)
        for (uint32_t v = 0; v < std::min<uint32_t>(ss->cars, live::max_cars); ++v) {
            auto c = live::car(v);
            if (c && live::is_racer(*c))
                g_p2v[c->participant] = v;
        }
    it = g_p2v.find(static_cast<uint32_t>(participant));
    return it != g_p2v.end() ? it->second : static_cast<uint32_t>(participant);
}

// Why each car retired (telemetry.retirement b = the game's raw RTMT reason, per the Swofty bot 2026-12-02): 3 terminal
// damage, 8 mechanical / canned failure, 1 retired, 6 black flag, 0 = classification only (unknown). A car that retired
// with a mechanical failure was not put out by the contact, so that never counts as the contact's consequence.
std::atomic<uint8_t> g_ret_reason[SWOFTY_LIVE_MAX_CARS];

void on_retirement(const SwoftyEvent *e, void *)
{
    const uint32_t v = vehicle_of(e->a);
    if (v >= live::max_cars)
        return;
    const uint8_t r = static_cast<uint8_t>(e->b);
    g_ret_reason[v] = r;
    LOG("%s retired: reason %u (%s)", name_of(v).c_str(), r,
        r == 3 ? "terminal damage" : r == 8 ? "mechanical failure" : r == 6 ? "black flag" : r == 1 ? "retired" : r == 0 ? "unknown" : "other");
}

void on_collision(const SwoftyEvent *e, void *)
{
    if (!enabled || !live::available())
        return;
    auto ss = live::session();
    if (!ss || !race_running(*ss))
        return;
    std::lock_guard lk(g_mx);
    queue_contact(vehicle_of(e->a), vehicle_of(e->b), "game");
}

// Our own contact check: two racers whose footprints (5.4 x 1.9 m, along the faster car's heading) overlap.
void proximity_check()
{
    std::vector<Snap> cars;
    auto ss = live::session();
    if (!ss)
        return;
    for (uint32_t v = 0; v < std::min<uint32_t>(ss->cars, live::max_cars); ++v) {
        auto c = live::car(v);
        if (!c || !live::is_racer(*c) || c->result_status != 2 || live::in_pit(*c))
            continue;
        if (auto s = snap(v); s && s->speed > 8.f)
            cars.push_back(*s);
    }
    for (size_t i = 0; i < cars.size(); ++i)
        for (size_t j = i + 1; j < cars.size(); ++j) {
            const Snap &a = cars[i], &b = cars[j];
            float rel[3] = {b.pos[0] - a.pos[0], b.pos[1] - a.pos[1], b.pos[2] - a.pos[2]};
            if (len3(rel) > 6.f)
                continue;
            const Snap &f = a.speed >= b.speed ? a : b;
            float fw[3] = {f.vel[0] / f.speed, f.vel[1] / f.speed, f.vel[2] / f.speed};
            const float along = std::fabs(dot3(rel, fw));
            const float lat = std::sqrt(std::max(0.f, dot3(rel, rel) - along * along));
            if (along < 5.0f && lat < 1.8f)
                queue_contact(a.v, b.v, "proximity");
        }
}

struct Verdict {
    int at_fault = -1;    // 0 = a, 1 = b, -1 = nobody (racing incident)
    bool clear = false;   // wholly to blame (a real hit from behind, or clearly moving into the other car)
    float closing_kmh = 0, side_ms = 0;
    float ahead = 0, lat = 0;   // at the impact (m): along and across the cars' direction
    bool have_road = false;
    float a_in = 0, b_in = 0;   // each car's sideways speed towards the other, against the road (m/s), just before
    float across = 0;           // how fast they closed sideways just before the impact (m/s)
    std::string how;
};

// Who moved across, against the ROAD's direction (the flow map). 0.5.0-0.5.4 measured sideways speed against the two
// cars' average direction, and against that frame any sideways move splits exactly half and half (both cars always read
// the same, "side 0.0": Bahrain 2026-12-02). Returns a_in - b_in (+ = a moved over towards b), 0 without road data.
float road_side_ms(const Contact &c, const float rel[3], Verdict &vd)
{
    float ra[3], rb[3];
    const bool ha = road_dir(c.lm_a, ra), hb = road_dir(c.lm_b, rb);
    if (!ha && !hb)
        return 0.f;
    float r[3] = {(ha ? ra[0] : 0) + (hb ? rb[0] : 0), 0, (ha ? ra[2] : 0) + (hb ? rb[2] : 0)};
    const float rl = std::hypot(r[0], r[2]);
    if (rl < 0.01f)
        return 0.f;
    r[0] /= rl;
    r[2] /= rl;
    // across the road towards b
    const float along = rel[0] * r[0] + rel[2] * r[2];
    float s[3] = {rel[0] - along * r[0], 0, rel[2] - along * r[2]};
    const float sl = std::hypot(s[0], s[2]);
    if (sl < 0.3f)
        return 0.f;   // one right behind the other: no side to move towards
    s[0] /= sl;
    s[2] /= sl;
    vd.have_road = true;
    vd.a_in = c.pa.vel[0] * s[0] + c.pa.vel[2] * s[2];
    vd.b_in = -(c.pb.vel[0] * s[0] + c.pb.vel[2] * s[2]);
    return vd.a_in - vd.b_in;
}

// pa / pb: just before the impact (speeds and directions); a / b: where they were when the game reported the hit (the
// shape of the contact). A car pulling out to pass is often 2 m to the side 0.35 s before it hits a rear wheel, so the
// rear / side split also looks at the impact itself (0.5.0 called those rear-ends side contacts: Baku 2026-11-30).
Verdict judge_fault(const Contact &c, const Thresholds &th)
{
    const Snap &a = c.pa, &b = c.pb, &ia = c.a, &ib = c.b;
    Verdict vd;
    float rel[3] = {b.pos[0] - a.pos[0], b.pos[1] - a.pos[1], b.pos[2] - a.pos[2]};
    float fw[3] = {a.vel[0] + b.vel[0], a.vel[1] + b.vel[1], a.vel[2] + b.vel[2]};
    const float fl = len3(fw);
    if (fl < 2.f) {
        vd.how = "had a low-speed touch with";
        return vd;
    }
    for (float &x : fw)
        x /= fl;
    const float ahead = dot3(rel, fw);   // + = b in front of a
    const float lat = std::sqrt(std::max(0.f, dot3(rel, rel) - ahead * ahead));
    float irel[3] = {ib.pos[0] - ia.pos[0], ib.pos[1] - ia.pos[1], ib.pos[2] - ia.pos[2]};
    const float iahead = dot3(irel, fw);
    const float ilat = std::sqrt(std::max(0.f, dot3(irel, irel) - iahead * iahead));
    vd.ahead = iahead;
    vd.lat = ilat;
    const bool rear_before = std::fabs(ahead) > 2.2f && lat < 1.6f;
    const bool rear_at_hit = std::fabs(iahead) > 2.4f && ilat < 2.4f && (ahead > 0) == (iahead > 0);
    if (rear_before || rear_at_hit) {
        // One car behind the other: the one behind is to blame only for a real hit (closing speed), not a slipstream nudge.
        const Snap &behind = ahead > 0 ? a : b, &front = ahead > 0 ? b : a;
        float dv[3] = {behind.vel[0] - front.vel[0], behind.vel[1] - front.vel[1], behind.vel[2] - front.vel[2]};
        vd.closing_kmh = dot3(dv, fw) * 3.6f;
        // Offset (a rear wheel hit while one car was pulling out): if the car in front was the one moving across, it
        // closed the door on the car behind and is the one to blame.
        if (!rear_before && lat > 0.3f) {
            float side[3] = {(rel[0] - ahead * fw[0]) / lat, (rel[1] - ahead * fw[1]) / lat, (rel[2] - ahead * fw[2]) / lat};
            vd.across = dot3(a.vel, side) - dot3(b.vel, side);
            const float moved = road_side_ms(c, rel, vd);   // + = a moved over towards b
            const float front_moved = ahead > 0 ? -moved : moved;
            vd.side_ms = std::fabs(moved);
            if (front_moved > th.side_ms) {
                vd.at_fault = ahead > 0 ? 1 : 0;
                vd.clear = front_moved > 1.5f * th.side_ms;
                vd.how = vd.clear ? "moved across into" : "squeezed";
                return vd;
            }
        }
        if (vd.closing_kmh <= 2.f) {
            vd.how = "was touched from behind by";   // the car in front slowed into it, or they barely met
            return vd;
        }
        vd.at_fault = ahead > 0 ? 0 : 1;
        vd.clear = vd.closing_kmh >= th.closing_kmh;
        vd.how = vd.clear ? "ran into the back of" : "nudged the back of";
        return vd;
    }
    // Side contact: who moved sideways towards the other?
    if (lat < 0.05f) {
        vd.how = "touched";
        return vd;
    }
    float side[3] = {(rel[0] - ahead * fw[0]) / lat, (rel[1] - ahead * fw[1]) / lat, (rel[2] - ahead * fw[2]) / lat};
    vd.across = dot3(a.vel, side) - dot3(b.vel, side);   // + = closing sideways
    const float moved = road_side_ms(c, rel, vd);
    vd.side_ms = std::fabs(moved);
    // Blame needs the two to have been closing sideways too (a car turning in while the other moves away is not a squeeze),
    // and clear blame a real closing speed.
    if (vd.side_ms > th.side_ms && vd.across > 0.3f) {
        vd.at_fault = moved > 0 ? 0 : 1;
        vd.clear = vd.side_ms > 1.5f * th.side_ms && vd.across > 1.0f;
        vd.how = vd.clear ? "moved across into" : "squeezed";
    } else {
        vd.how = "made side-by-side contact with";
    }
    return vd;
}

void issue_time_penalty(uint32_t vehicle, uint32_t other, uint32_t seconds, uint32_t reason)
{
    auto fn = swofty::game::Sess_Issue_TimePenalty.get();
    if (!fn || !g_rules)
        return;
    alignas(16) uint8_t inc[0x40];
    std::memcpy(inc, g_template, sizeof inc);
    if (!g_template_ok)
        std::memset(inc, 0, sizeof inc);
    inc[0] = static_cast<uint8_t>(vehicle);
    inc[1] = inc[2] = inc[3] = 0;
    const uint32_t secs = seconds;
    std::memcpy(inc + 4, &secs, 4);
    inc[8] = PEN_TIME;
    inc[9] = static_cast<uint8_t>(other);
    LOG("issuing %u s to vehicle %u (reason %u, record from %s)", seconds, vehicle, reason, g_template_ok ? "the game's last one" : "defaults");
    g_issuing = true;
    fn(g_rules, inc, reason, seconds);
    g_issuing = false;
}

// ---- decisions: an incident is "under investigation" for a while before the penalty is announced, like real stewards
// (and like the broadcast overlay's incident card, which shows UNDER INVESTIGATION on the game's collision report and
// then the decision). Frame thread only.
struct Decision {
    ULONGLONG due;
    uint32_t vehicle, other, seconds, reason;
    std::string what;
    uint32_t id;       // the investigation it decides
    uint8_t outcome;   // KIZI_STEWARD_OUTCOME_*
    int lap;
    ULONGLONG contact_t;   // when the contact happened (tick): a flashback before it undoes the decision (0.6.2)
};
std::vector<Decision> g_decisions;

// Penalties we gave (frame thread): a flashback to after the contact but before the penalty takes the penalty away in the
// game, so it is given again (0.6.2, ectaneko's report 2026-12-04).
struct Issued {
    ULONGLONG contact_t, issued_t;
    uint32_t vehicle, other, seconds, reason;
};
std::vector<Issued> g_issued;

void give_time_penalty(uint32_t vehicle, uint32_t other, uint32_t seconds, uint32_t reason, ULONGLONG contact_t)
{
    issue_time_penalty(vehicle, other, seconds, reason);
    const ULONGLONG now = GetTickCount64();
    g_issued.push_back(Issued{contact_t ? contact_t : now, now, vehicle, other, seconds, reason});
}

// ---- our add-on events (kizi_steward_events.h): an investigation opens, its decision follows ----------------------------
bool g_events_ok = false;
uint32_t g_inv_id = 0;

int lap_of(uint32_t v)
{
    auto c = live::car(v);
    return c ? c->lap + 1 : 0;
}

uint32_t open_investigation(uint32_t a, uint32_t b, uint8_t kind)
{
    const uint32_t id = ++g_inv_id;
    InvestigationEvent ev{};
    KiziStewardInvestigation &e = ev;
    e.size = sizeof(KiziStewardInvestigation);
    e.version = KIZI_STEWARD_EVENTS_VERSION;
    e.id = id;
    e.car_a = static_cast<uint8_t>(a);
    e.car_b = static_cast<uint8_t>(b < live::max_cars ? b : KIZI_STEWARD_NO_CAR);
    e.kind = kind;
    e.lap = lap_of(a);
    if (g_events_ok)
        swofty::events::fire(ev);
    LOG("investigation %u opened: %s%s%s (%s, lap %d)", id, name_of(a).c_str(), b < live::max_cars ? " / " : "",
        b < live::max_cars ? name_of(b).c_str() : "",
        kind == KIZI_STEWARD_KIND_COLLISION ? "collision" : kind == KIZI_STEWARD_KIND_TRACK_LIMITS ? "track limits" : "off-track advantage", e.lap);
    return id;
}

void fire_decision(uint32_t id, uint32_t car, uint32_t other, uint8_t outcome, uint32_t infringement, uint32_t seconds, int lap)
{
    DecisionEvent ev{};
    KiziStewardDecision &e = ev;
    e.size = sizeof(KiziStewardDecision);
    e.version = KIZI_STEWARD_EVENTS_VERSION;
    e.id = id;
    e.car = static_cast<uint8_t>(car);
    e.other = static_cast<uint8_t>(other < live::max_cars ? other : KIZI_STEWARD_NO_CAR);
    e.outcome = outcome;
    e.infringement = static_cast<uint8_t>(outcome == KIZI_STEWARD_OUTCOME_NO_ACTION ? 0 : infringement);
    e.seconds = outcome == KIZI_STEWARD_OUTCOME_TIME ? seconds : 0;
    e.lap = lap;
    if (g_events_ok)
        swofty::events::fire(ev);
}

ULONGLONG decision_delay_ms() { return decision == "quick" ? 0 : decision == "slow" ? 60000 : 20000; }

void decide_time_penalty(uint32_t vehicle, uint32_t other, uint32_t seconds, uint32_t reason, const std::string &what, uint8_t kind,
                         ULONGLONG contact_t = 0)
{
    const uint32_t id = open_investigation(vehicle, other, kind);
    const int lap = lap_of(vehicle);
    const ULONGLONG d = decision_delay_ms();
    if (!contact_t)
        contact_t = GetTickCount64();
    if (d == 0) {
        fire_decision(id, vehicle, other, KIZI_STEWARD_OUTCOME_TIME, reason, seconds, lap);   // before the game's penalty
        give_time_penalty(vehicle, other, seconds, reason, contact_t);
        return;
    }
    g_decisions.push_back(Decision{GetTickCount64() + d, vehicle, other, seconds, reason, what, id, KIZI_STEWARD_OUTCOME_TIME, lap, contact_t});
    LOG("%s: under investigation, decision in %llu s", name_of(vehicle).c_str(), static_cast<unsigned long long>(d / 1000));
}

// An incident worth a look that ends in no further action: opened now, closed after the decision time.
void decide_no_action(uint32_t vehicle, uint32_t other, uint8_t kind, const std::string &what, ULONGLONG contact_t = 0)
{
    const uint32_t id = open_investigation(vehicle, other, kind);
    const int lap = lap_of(vehicle);
    g_decisions.push_back(Decision{GetTickCount64() + decision_delay_ms(), vehicle, other, 0, 0, what, id, KIZI_STEWARD_OUTCOME_NO_ACTION, lap,
                                   contact_t ? contact_t : GetTickCount64()});
}

void decisions_frame()
{
    if (g_decisions.empty())
        return;
    const ULONGLONG now = GetTickCount64();
    std::vector<Decision> due;
    for (auto it = g_decisions.begin(); it != g_decisions.end();) {
        if (now >= it->due) {
            due.push_back(*it);
            it = g_decisions.erase(it);
        } else {
            ++it;
        }
    }
    for (const Decision &d : due) {
        if (d.outcome == KIZI_STEWARD_OUTCOME_NO_ACTION) {
            fire_decision(d.id, d.vehicle, d.other, KIZI_STEWARD_OUTCOME_NO_ACTION, 0, 0, d.lap);
            LOG("decision %u: %s - no further action", d.id, name_of(d.vehicle).c_str());
            continue;
        }
        auto c = live::car(d.vehicle);
        if (!c || !live::is_racer(*c) || c->result_status != 2) {
            fire_decision(d.id, d.vehicle, d.other, KIZI_STEWARD_OUTCOME_NO_ACTION, 0, 0, d.lap);
            LOG("decision %u for %s: no further action (no longer racing)", d.id, name_of(d.vehicle).c_str());
            continue;
        }
        LOG("decision %u: %s - %s", d.id, name_of(d.vehicle).c_str(), d.what.c_str());
        report(std::to_string((now - g_race_t0) / 1000) + "\tdecision\t" + name_of(d.vehicle) + "\t" + d.what);
        fire_decision(d.id, d.vehicle, d.other, KIZI_STEWARD_OUTCOME_TIME, d.reason, d.seconds, d.lap);   // before the game's penalty
        give_time_penalty(d.vehicle, d.other, d.seconds, d.reason, d.contact_t);
    }
}

void issue_warning(uint32_t vehicle, uint32_t reason)
{
    auto fn = swofty::game::Sess_Issue_Warning.get();
    if (!fn || !g_rules)
        return;
    alignas(16) uint8_t inc[0x40];
    std::memcpy(inc, g_template, sizeof inc);
    if (!g_template_ok)
        std::memset(inc, 0, sizeof inc);
    inc[0] = static_cast<uint8_t>(vehicle);
    inc[1] = inc[2] = inc[3] = 0;
    std::memset(inc + 4, 0, 4);
    inc[8] = PEN_WARNING;
    inc[9] = 0xff;
    LOG("issuing a warning to vehicle %u (reason %u)", vehicle, reason);
    g_issuing = true;
    fn(g_rules, inc, reason);
    g_issuing = false;
}

// Why a penalty for this car cannot be given now (empty = it can).
std::string blocked_for(bool player)
{
    if (player && who != "all")
        return "not given: you are judged by the game";
    if (mode != "penalise")
        return "log only";
    if (!g_rules)
        return "not given: the game's rules object is not known yet";
    if (!swofty::game::Sess_Issue_TimePenalty.get())
        return "not given: Sess_Issue_TimePenalty is not resolved on this build";
    return {};
}

std::string turn_of(uint32_t v)
{
    auto c = live::car(v);
    if (!c)
        return {};
    auto t = live::turn(*c);
    if (!t || t->label[0] == 0)
        return {};
    return std::string(" at ") + std::string(t->label, strnlen(t->label, sizeof t->label));
}

// Strikes for the final warning and for the first penalty, by strictness (real F1: the black and white flag at 3, a 5 s
// penalty from the 4th).
int bw_at() { return strictness == "strict" ? 2 : strictness == "lenient" ? 4 : 3; }

// One more 5 s for this car, unless it got one in the last 10 s. Returns the text to add to the log line.
std::string give_5s(uint32_t v, uint32_t other, uint32_t reason, bool player)
{
    if (std::string b = blocked_for(player); !b.empty())
        return " (" + b + ")";
    const ULONGLONG now = GetTickCount64();
    ULONGLONG &lastp = g_car_pen_t[v];
    if (lastp && now - lastp < 10000)
        return " (not given: already penalised in the last 10 s)";
    lastp = now;
    decide_time_penalty(v, other, 5, reason,
                        reason == REASON_CUT_OVERTAKE ? "5 s for leaving the track and gaining a lasting advantage" : "5 s for exceeding track limits",
                        reason == REASON_CUT_OVERTAKE ? KIZI_STEWARD_KIND_OFF_TRACK : KIZI_STEWARD_KIND_TRACK_LIMITS);
    ++g_tl_pens;
    ++g_our_pens;
    return {};
}

void track_limits_breach(uint32_t v, uint32_t reason, int gmode, const char *source)
{
    auto c = live::car(v);
    if (!c || !live::is_racer(*c) || c->result_status != 2 || live::in_pit(*c))
        return;
    const bool player = live::is_player(*c);
    if (player && who != "all")
        return;   // the game already judges your track limits
    TrackLimits &tl = g_tl[v];
    const ULONGLONG now = GetTickCount64();
    if (tl.last_breach && now - tl.last_breach < 4000)
        return;   // the same moment off track, seen twice
    tl.last_breach = now;
    ++tl.strikes;
    ++g_tl_strikes;
    const std::string n = name_of(v), where = turn_of(v);
    char why[48] = "";
    if (reason != 0xffffffffu)
        snprintf(why, sizeof why, ", game reason %u mode %d", reason, gmode);
    std::string what;
    if (tl.strikes < bw_at()) {
        what = "lap time deleted, strike " + std::to_string(tl.strikes);
    } else if (tl.strikes == bw_at() && !tl.black_white) {
        tl.black_white = true;
        what = "strike " + std::to_string(tl.strikes) + ": black and white flag (final warning)";
        if (std::string b = blocked_for(player); b.empty())
        {
            const uint32_t id = open_investigation(v, KIZI_STEWARD_NO_CAR, KIZI_STEWARD_KIND_TRACK_LIMITS);
            fire_decision(id, v, KIZI_STEWARD_NO_CAR, KIZI_STEWARD_OUTCOME_WARNING, REASON_CUT_GAINED_TIME, 0, lap_of(v));
            issue_warning(v, REASON_CUT_GAINED_TIME);
        }
        else
            what += " (" + b + ")";
    } else {
        what = "strike " + std::to_string(tl.strikes) + ": 5 s time penalty for exceeding track limits" +
               give_5s(v, 0xff, REASON_CUT_GAINED_TIME, player);
    }
    LOG("lap %d: %s (P%d) left the track%s [%s%s]: %s", c->lap + 1, n.c_str(), c->position, where.c_str(), source, why, what.c_str());
    report(std::to_string((now - g_race_t0) / 1000) + "\tlap " + std::to_string(c->lap + 1) + "\ttrack limits\t" + n + where + "\t" + what);

    // Lasting advantage: remember who was in front just before it went off, judge 10 s later.
    if (limits_advantage && !g_places.empty()) {
        const PlaceSample *before = &g_places.front();
        for (const PlaceSample &p : g_places)
            if (now - p.t >= 1500)
                before = &p;
        const int pb = before->place[v];
        if (pb > 1) {
            AdvantageCheck a{v, pb, {}, now + 10000};
            for (uint32_t o = 0; o < live::max_cars; ++o)
                if (o != v && before->place[o] > 0 && before->place[o] < pb)
                    a.ahead_before.push_back(o);
            g_adv.push_back(std::move(a));
        }
    }
}

void judge_advantage(const AdvantageCheck &a)
{
    auto c = live::car(a.vehicle);
    if (!c || !live::is_racer(*c) || c->result_status != 2)
        return;
    // Cars that were ahead before it went off, are behind it now, still racing and not in the pits: places kept.
    std::vector<uint32_t> passed;
    for (uint32_t o : a.ahead_before) {
        auto oc = live::car(o);
        if (oc && live::is_racer(*oc) && oc->result_status == 2 && !live::in_pit(*oc) && oc->position > c->position)
            passed.push_back(o);
    }
    if (passed.empty())
        return;
    std::string names;
    for (uint32_t o : passed)
        names += (names.empty() ? "" : ", ") + name_of(o);
    const std::string what = "5 s time penalty for leaving the track and gaining a lasting advantage" +
                             give_5s(a.vehicle, passed.front(), REASON_CUT_OVERTAKE, live::is_player(*c));
    LOG("lap %d: %s (P%d, was P%d) kept the place(s) taken off track from %s: %s", c->lap + 1, name_of(a.vehicle).c_str(), c->position,
        a.place_before, names.c_str(), what.c_str());
}

// Every frame while racing (g_mx held): the place history, the breaches the game reported, the lap valid flags and the
// advantage checks that are due.
void track_limits_frame(const live::Session &ss, ULONGLONG now)
{
    const uint32_t n = std::min<uint32_t>(ss.cars, live::max_cars);
    if (g_places.empty() || now - g_places.back().t >= 250) {
        PlaceSample p{now, {}};
        for (uint32_t v = 0; v < n; ++v)
            if (auto c = live::car(v); c && live::is_racer(*c) && c->result_status == 2)
                p.place[v] = c->position;
        g_places.push_back(p);
        while (g_places.size() > 16)
            g_places.pop_front();
    }
    std::vector<Breach> from_game;
    from_game.swap(g_breaches);
    for (const Breach &b : from_game)
        if (b.vehicle < live::max_cars)
            track_limits_breach(b.vehicle, b.reason, b.mode, "game");
    static ULONGLONG diag_t = 0;
    const bool diag = !diag_t || now - diag_t >= 60000;
    static ULONGLONG flags_t = 0;   // the lap flags every 100 ms is enough (a lap stays invalid until the line)
    if (!diag && now - flags_t < 100)
        goto advantage_checks;
    flags_t = now;
    {
    int with_data = 0, invalid_now = 0;
    for (uint32_t v = 0; v < n; ++v) {
        auto d = live::car_detail(v);
        if (!d || !live::has(*d, SWOFTY_LIVE_HAVE_LAP_TIMES))
            continue;
        const int lap = static_cast<int>(d->laps_completed);
        const bool valid = (d->lap_flags & SWOFTY_LIVE_LAP_CURRENT_VALID) != 0;
        ++with_data;
        invalid_now += valid ? 0 : 1;
        TrackLimits &tl = g_tl[v];
        if (tl.lap == lap && tl.valid && !valid)
            track_limits_breach(v, 0xffffffffu, -1, "lap invalid");
        tl.lap = lap;
        tl.valid = valid;
    }
    if (diag) {
        diag_t = now;
        LOG("track limits watch: lap data for %d of %u car(s), %d on an invalid lap now; %d lap invalidation(s) from the game so far, %d strike(s)",
            with_data, n, invalid_now, g_inv_calls, g_tl_strikes);
    }
    }
advantage_checks:
    for (auto it = g_adv.begin(); it != g_adv.end();) {
        if (now >= it->t_check) {
            AdvantageCheck a = *it;
            it = g_adv.erase(it);
            judge_advantage(a);
        } else {
            ++it;
        }
    }
}

std::vector<Held> take_held(uint32_t key)
{
    std::vector<Held> out;
    std::lock_guard pk(g_pen_mx);
    for (auto it = g_held.begin(); it != g_held.end();) {
        if (pair_key(it->inc[0], it->inc[9]) == key) {
            out.push_back(*it);
            it = g_held.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

// Pass the game's own decisions on unchanged (frame thread; straight to the next in the chain, not through our wrap).
// innocent: the car we found NOT at fault; the game's own decision against it is dropped (0.5.6: the game warned
// Ricciardo for Raikkonen moving across into him, Bahrain 2026-12-02).
void release_held(std::vector<Held> &held, const char *why, int innocent = -1)
{
    for (Held &h : held) {
        if (innocent >= 0 && h.inc[0] == uint8_t(innocent)) {
            LOG("game's own %s for %s dropped (the other car was at fault)", h.kind == 0 ? "warning" : h.kind == 1 ? "time penalty" : "drive-through",
                name_of(h.inc[0]).c_str());
            ++g_dropped;
            continue;
        }
        LOG("game's own %s for %s / %s passed on (%s)", h.kind == 0 ? "warning" : h.kind == 1 ? "time penalty" : "drive-through",
            name_of(h.inc[0]).c_str(), name_of(h.inc[9]).c_str(), why);
        if (h.kind == 0 && g_orig_warning)
            g_orig_warning(h.rules, h.inc, h.reason);
        else if (h.kind == 1 && g_orig_time)
            g_orig_time(h.rules, h.inc, h.reason, h.seconds);
        else if (h.kind == 2 && g_orig_drive)
            g_orig_drive(h.rules, h.inc, h.reason);
    }
    held.clear();
}

// Held decisions of incidents we never judged (no contact seen for that pair): passed on after 12 s.
void release_old_held()
{
    std::vector<Held> old;
    {
        std::lock_guard pk(g_pen_mx);
        const ULONGLONG now = GetTickCount64();
        for (auto it = g_held.begin(); it != g_held.end();) {
            if (now - it->t > 12000) {
                old.push_back(*it);
                it = g_held.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!old.empty())
        release_held(old, "no stewards' decision on it");
}

// Report numbers (0.5.5): how far each car turned towards the other before the impact, and how fast they closed sideways.
std::string side_diag(const Contact &c)
{
    float rel[3] = {c.pb.pos[0] - c.pa.pos[0], c.pb.pos[1] - c.pa.pos[1], c.pb.pos[2] - c.pa.pos[2]};
    float fw[3] = {c.pa.vel[0] + c.pb.vel[0], c.pa.vel[1] + c.pb.vel[1], c.pa.vel[2] + c.pb.vel[2]};
    const float fl = len3(fw);
    if (fl < 2.f)
        return "no side data";
    for (float &x : fw)
        x /= fl;
    const float ahead = dot3(rel, fw);
    float p[3] = {rel[0] - ahead * fw[0], rel[1] - ahead * fw[1], rel[2] - ahead * fw[2]};
    const float l = len3(p);
    Verdict vd;
    road_side_ms(c, rel, vd);
    char buf[200];
    const float across = l > 0.05f ? (dot3(c.pa.vel, p) - dot3(c.pb.vel, p)) / l : 0.f;
    if (!vd.have_road) {
        snprintf(buf, sizeof buf, "no road direction at %.0f / %.0f m; closing across %.2f m/s", c.lm_a, c.lm_b, across);
        return buf;
    }
    snprintf(buf, sizeof buf, "towards the other across the road: A %+.2f B %+.2f m/s (at %.0f m); closing across %.2f m/s", vd.a_in,
             vd.b_in, c.lm_a, across);
    return buf;
}
void judge(const Contact &c)
{
    auto ss = live::session();
    if (!ss || ss->type < 15 || ss->type > 17)
        return;
    ++g_incidents;
    const Thresholds th = thresholds();
    // Fault from where the cars were just before the impact (the moment of the report is already the aftermath).
    Verdict vd = judge_fault(c, th);
    // The driving is judged first, not the outcome: Contact Physics can break a suspension on a 2 km/h touch (a chance
    // roll) and Canned Events retires cars at random, so a retirement alone never makes a car guilty. No clear fault:
    // look again at 60% of the margins; a car found there only "contributed", which is penalised (5 s) only when the
    // other car's race was ended or its tyre cut (see the decision table below).
    if (vd.at_fault < 0) {
        Thresholds relaxed = th;
        relaxed.side_ms *= 0.6f;
        relaxed.closing_kmh *= 0.6f;
        Verdict v2 = judge_fault(c, relaxed);
        if (v2.at_fault >= 0) {
            v2.clear = false;   // contributed, not wholly to blame
            v2.how = v2.how == "ran into the back of" || v2.how == "nudged the back of" ? "hit the back of" : "moved into";
            vd = v2;
        }
    }
    const int lap = std::max(c.a.lap, c.b.lap);
    std::vector<Held> held = take_held(pair_key(c.a.v, c.b.v));
    char head[160];
    snprintf(head, sizeof head, "%.0f\tlap %d\t%s\t%s (P%d)\t%s\t%s (P%d)", double(c.t0 - g_race_t0) / 1000.0, lap, c.source, name_of(c.a.v).c_str(),
             c.a.place, vd.how.c_str(), name_of(c.b.v).c_str(), c.b.place);
    if (vd.at_fault < 0) {
        ++g_noted;
        char nums[128];
        snprintf(nums, sizeof nums, "closing %.0f km/h, side %.1f m/s, at the hit %.1f m along / %.1f m across", vd.closing_kmh, vd.side_ms,
                 vd.ahead, vd.lat);
        report(std::string(head) + "\t" + nums + " [" + side_diag(c) + "]\tracing incident");
        if (detail_log)
            LOG("%s (%s): racing incident", head, nums);
        release_held(held, "racing incident");
        return;
    }
    const Snap &guilty = vd.at_fault == 0 ? c.a : c.b;
    const Snap &victim = vd.at_fault == 0 ? c.b : c.a;
    const std::string ng = name_of(guilty.v), nv = name_of(victim.v);

    // What did it cost the other car, compared with the car at fault?
    auto now_v = live::car(victim.v), now_g = live::car(guilty.v);
    const float min_v = vd.at_fault == 0 ? c.min_b : c.min_a, min_g = vd.at_fault == 0 ? c.min_a : c.min_b;
    const float drop_v = victim.speed > 5.f ? std::clamp(1.f - min_v / victim.speed, 0.f, 1.f) : 0.f;
    const float drop_g = guilty.speed > 5.f ? std::clamp(1.f - min_g / guilty.speed, 0.f, 1.f) : 0.f;
    const float rel_loss = std::max(0.f, drop_v - drop_g);   // braking zones cancel out
    bool out = false, puncture = false, passed = false;
    int lost_others = 0;
    if (now_v && now_g) {
        out = now_v->result_status >= 4;
        if (out) {
            const uint8_t why_out = g_ret_reason[victim.v];
            if (why_out != 0 && why_out != 3) {
                out = false;   // retired, but not from damage (a mechanical / canned failure): not this contact's doing
                LOG("%s is out, but from reason %u (not terminal damage): not counted against %s", nv.c_str(), why_out, ng.c_str());
            }
        }
        if (auto sv = snap(victim.v))
            puncture = sv->tyres_bad > victim.tyres_bad;
        passed = guilty.place > victim.place && now_g->position < now_v->position;   // the car at fault took the place
        lost_others = std::max(0, now_v->position - victim.place - (passed ? 1 : 0));
    }
    // The hit car went into the pits in the judge window (0.6.4): the places its stop costs, and being "passed" while it
    // slows for the pit entry, are the stop's doing, not the contact's (its speed after pit entry is already left out).
    const bool victim_pitted = vd.at_fault == 0 ? c.pit_b : c.pit_a;
    if (victim_pitted) {
        lost_others = 0;
        passed = false;
    }
    // Knocked off line: how far the two cars' directions split after the contact, beyond how they ran before it (only when
    // the hit car came off worse, not when the car at fault spun itself).
    float base = 0;
    if (c.pa.speed > 5.f && c.pb.speed > 5.f)
        base = std::acos(std::clamp(dot3(c.pa.vel, c.pb.vel) / (c.pa.speed * c.pb.speed), -1.f, 1.f)) * 57.2958f;
    const float split = drop_g > drop_v + 0.2f ? 0.f : std::max(0.f, c.max_split - base);
    // The hit itself: a rear hit at 2x the closing speed that makes it a clear fault is a real hit, at 4x a heavy one (a car
    // pushed from behind speeds up, so speed loss alone misses it).
    const bool heavy_hit = vd.closing_kmh >= 4.f * th.closing_kmh;
    // A car slowing for the pit entry makes a high closing speed out of a light touch: then the hit alone is not a
    // consequence, only a heavy one is (or a real loss before the pit entry, a puncture, a retirement).
    // 0.6.5: only a rear hit counts by itself (the car pushed from behind shows no loss). A side swipe must cost something
    // (speed, places, being knocked well off line): 0.6.4 reports gave 5 s for side touches with 0% / 0 deg / 0 places.
    const bool real_hit = !victim_pitted && vd.closing_kmh >= 2.f * th.closing_kmh;
    // Knocked off line: 25 deg on its own (two cars on different lines through a corner differ ~15-20 deg without any
    // moment), 15 deg together with some speed lost.
    const bool off_line = split >= 25.f || (split >= 15.f && rel_loss >= 0.10f);
    const bool major = out || puncture || heavy_hit || split >= 45.f || rel_loss >= th.major_loss || lost_others >= th.major_places;
    const bool minor = !major && (real_hit || off_line || rel_loss >= th.minor_loss || lost_others >= 1 || (passed && rel_loss >= 0.10f));
    int level = 0;   // 0 no further action, 1 = 5 s, 2 = 10 s
    if (vd.clear)
        level = major ? 2 : minor ? 1 : 0;
    else if ((out || puncture) && strictness != "lenient")
        level = 1;   // contributed to it and it cost the other car its race or a tyre
    const bool lap1 = lap <= 1;
    if (lap1 && lap1_lenient && level > 0)
        --level;

    char cost[260];
    snprintf(cost, sizeof cost, "closing %.0f km/h, side %.1f m/s; %s lost %.0f%% more speed than %s, knocked %.0f deg off line, %d place(s) to others%s%s%s%s",
             vd.closing_kmh, vd.side_ms, nv.c_str(), rel_loss * 100.f, ng.c_str(), split, lost_others, passed ? ", was passed by it" : "",
             puncture ? ", PUNCTURE" : "", out ? ", RETIRED" : "", lap1 ? " (lap 1)" : victim_pitted ? " (it pitted)" : "");
#define VERDICT_FMT "lap %d: %s (P%d) %s %s (P%d) [%s]: %s -> %s"
    if (level == 0) {
        ++g_noted;
        const char *why = vd.clear ? "no consequence, no further action" : "not wholly to blame, no further action";
        report(std::string(head) + "\t" + cost + " [" + side_diag(c) + "]\t" + why);
        if (detail_log || major || minor)
            LOG(VERDICT_FMT, guilty.lap, ng.c_str(), guilty.place, vd.how.c_str(), nv.c_str(), victim.place, c.source, cost, why);
        // something worth a look (a clear fault, or it cost the other car): an investigation that ends in no further
        // action, unless the game already decided this one itself (then its decision is the one shown)
        // (only when it cost the other car something: a clean hit with no consequence is just noted, so the overlay is
        // not full of investigations that end in nothing)
        if (held.empty() && (major || minor) && mode == "penalise" && !(guilty.player && who != "all"))
            decide_no_action(guilty.v, victim.v, KIZI_STEWARD_KIND_COLLISION, why, c.t0);
        release_held(held, "no further action", int(victim.v));
        return;
    }
    const uint32_t secs = level == 2 ? 10 : 5;
    const uint32_t reason = level == 2 ? REASON_BIG_COLLISION : REASON_SMALL_COLLISION;
    std::string what = std::to_string(secs) + " s time penalty to " + ng + " for causing a collision";
    if (std::string b = blocked_for(guilty.player); !b.empty())
        what += " (" + b + ")";
    else {
        const ULONGLONG now = GetTickCount64();
        ULONGLONG &lastp = g_car_pen_t[guilty.v];
        if (lastp && now - lastp < 10000) {
            what += " (not given: already penalised in the last 10 s)";
        } else {
            lastp = now;
            LOG(VERDICT_FMT, guilty.lap, ng.c_str(), guilty.place, vd.how.c_str(), nv.c_str(), victim.place, c.source, cost, what.c_str());
            report(std::string(head) + "\t" + cost + " [" + side_diag(c) + "]\t" + what);
            {
                std::lock_guard pk(g_pen_mx);
                g_recent_pen[pair_key(guilty.v, victim.v)] = now;
            }
            if (!held.empty()) {
                // the game already investigated it: our decision replaces the game's, now, so its investigation ends in it
                g_replaced += static_cast<int>(held.size());
                LOG("the game's own decision on %s / %s is replaced by the stewards' %u s", ng.c_str(), nv.c_str(), secs);
                report(std::to_string((now - g_race_t0) / 1000) + "\tdecision\t" + ng + "\t" + std::to_string(secs) +
                       " s (replaces the game's own decision)");
                const uint32_t id = open_investigation(guilty.v, victim.v, KIZI_STEWARD_KIND_COLLISION);
                fire_decision(id, guilty.v, victim.v, KIZI_STEWARD_OUTCOME_TIME, reason, secs, guilty.lap);
                give_time_penalty(guilty.v, victim.v, secs, reason, c.t0);
            } else {
                decide_time_penalty(guilty.v, victim.v, secs, reason, std::to_string(secs) + " s for causing a collision with " + nv,
                                    KIZI_STEWARD_KIND_COLLISION, c.t0);
            }
            ++g_our_pens;
            return;
        }
    }
    report(std::string(head) + "\t" + cost + "\t" + what);
    LOG(VERDICT_FMT, guilty.lap, ng.c_str(), guilty.place, vd.how.c_str(), nv.c_str(), victim.place, c.source, cost, what.c_str());
    release_held(held, "stewards did not give theirs", int(victim.v));
}

// ---- flashback (0.6.2) ----------------------------------------------------------------------------------------------
// The game rewinds its own state on a flashback (positions, its penalty list) but not ours. ectaneko, 2026-12-04: a
// collision undone by a flashback still got our penalty (the decision was pending), and a penalty for a contact that
// still happened vanished after a flashback to between the contact and the penalty. There is no flashback event in the
// SDK, so: every 100 ms each racing car's total distance; most cars going backwards at once = a flashback. The
// flashback screen scrubs back and forth, so it is handled only once the cars drive at real-time speed again for 1 s.
// Then the moment rewound to (T) is found in the distance history, and: contacts / decisions after T are dropped, our
// penalties for contacts before T that were given after T are given again, and the motion history is cleared.
struct DistSample {
    ULONGLONG t = 0;
    float m[SWOFTY_LIVE_MAX_CARS];
    float tl = -1;   // the session clock (time left, s; counts down and rewinds with a flashback), -1 = none (EA builds)
};
std::deque<DistSample> g_dist;   // the timeline as driven, oldest first, ~150 s
DistSample g_dist_prev;          // the last sample (also while a flashback is pending)
bool g_dist_have_prev = false;
ULONGLONG g_dist_t = 0;
ULONGLONG g_rw_since = 0;        // a flashback is pending since (0 = none)
int g_rw_steady = 0;             // samples in a row at real-time speed since it was seen
struct Reissue {
    ULONGLONG due;
    ULONGLONG contact_t;         // the g_issued entry: contact time + vehicle
    uint32_t vehicle;
};
std::vector<Reissue> g_reissue;
int g_flashbacks = 0;

void apply_rewind(ULONGLONG T, ULONGLONG seen_at)
{
    ++g_flashbacks;
    const double back_s = double(seen_at - T) / 1000.0;
    int contacts = 0, decisions = 0, reissue = 0, undone_pens = 0;
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        if (it->t0 > T) {
            ++contacts;
            it = g_pending.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_decisions.begin(); it != g_decisions.end();) {
        if (it->contact_t > T) {
            ++decisions;
            fire_decision(it->id, it->vehicle, it->other, KIZI_STEWARD_OUTCOME_NO_ACTION, 0, 0, it->lap);
            LOG("decision %u for %s dropped: the contact was undone by a flashback", it->id, name_of(it->vehicle).c_str());
            report(std::to_string((GetTickCount64() - g_race_t0) / 1000) + "\tflashback\t" + name_of(it->vehicle) + "\t" + it->what +
                   " dropped (contact undone)");
            it = g_decisions.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_reissue.begin(); it != g_reissue.end();)
        it = it->contact_t > T ? g_reissue.erase(it) : std::next(it);
    for (size_t i = 0; i < g_issued.size();) {
        Issued &p = g_issued[i];
        if (p.contact_t > T) {   // undone: the game took the penalty back itself when it rewound past it
            ++undone_pens;
            g_issued.erase(g_issued.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        const bool queued = std::any_of(g_reissue.begin(), g_reissue.end(),
                                        [&](const Reissue &r) { return r.contact_t == p.contact_t && r.vehicle == p.vehicle; });
        if (p.issued_t > T && !queued) {   // the contact stands, the penalty was rewound away: give it again
            ++reissue;
            g_reissue.push_back(Reissue{GetTickCount64() + 1500, p.contact_t, p.vehicle});
        }
        ++i;
    }
    auto drop_after = [T](std::map<uint32_t, ULONGLONG> &m) {
        for (auto it = m.begin(); it != m.end();)
            it = it->second > T ? m.erase(it) : std::next(it);
    };
    drop_after(g_pair_t);
    drop_after(g_car_pen_t);
    {
        std::lock_guard pk(g_pen_mx);
        drop_after(g_recent_pen);
        for (auto it = g_held.begin(); it != g_held.end();)
            it = it->t > T ? g_held.erase(it) : std::next(it);
    }
    for (auto &car : g_hist)
        for (Motion &m : car)
            m.t = 0;
    g_places.clear();
    g_adv.clear();
    g_breaches.clear();
    LOG("flashback: back about %.1f s; dropped %d contact(s) and %d pending decision(s), %d penalty(ies) undone, %d to give again",
        back_s, contacts, decisions, undone_pens, reissue);
    report(std::to_string((GetTickCount64() - g_race_t0) / 1000) + "\tflashback\tback about " + std::to_string(int(back_s + 0.5)) + " s\t" +
           std::to_string(contacts + decisions) + " contact(s)/decision(s) dropped, " + std::to_string(reissue) + " penalty(ies) given again");
}

// Called every frame under g_mx while a race runs.
void rewind_watch(const live::Session &ss, ULONGLONG now)
{
    if (now - g_dist_t < 100)
        return;
    const float dt = g_dist_t ? float(now - g_dist_t) / 1000.f : 0.1f;
    g_dist_t = now;
    DistSample s;
    s.t = now;
    if (live::has(ss, SWOFTY_LIVE_SHAVE_TIME_LEFT) && ss.time_left_s > 0)
        s.tl = ss.time_left_s;
    // the session clock going back up = a flashback, exactly (Swofty bot, 2026-12-04: Steam builds have it)
    const bool clock_back = g_dist_have_prev && s.tl > 0 && g_dist_prev.tl > 0 && s.tl > g_dist_prev.tl + 1.5f;
    int n = 0, drops = 0, steady = 0, moving = 0;
    for (uint32_t v = 0; v < live::max_cars; ++v) {
        s.m[v] = -1;
        if (v >= ss.cars)
            continue;
        auto c = live::car(v);
        if (!c || !live::is_racer(*c) || c->result_status != 2 || live::in_pit(*c))
            continue;
        s.m[v] = c->total_m;
        if (!g_dist_have_prev || g_dist_prev.m[v] < 0)
            continue;
        ++n;
        const float adv = s.m[v] - g_dist_prev.m[v];
        if (adv < -15.f)
            ++drops;
        const float expect = c->speed * dt;   // speed in m/s
        if (c->speed > 5.f) {
            ++moving;
            if (adv > 0 && std::fabs(adv - expect) < 0.5f * expect + 1.f)
                ++steady;
        }
    }
    g_dist_prev = s;
    g_dist_have_prev = true;
    if (clock_back || (n >= 2 && drops >= std::max(2, n / 2))) {
        if (!g_rw_since)
            LOG("flashback seen (%s%d of %d cars went back): waiting until the race runs again",
                clock_back ? "session clock went back, " : "", drops, n);
        g_rw_since = now;
        g_rw_steady = 0;
        return;
    }
    if (g_rw_since) {
        g_rw_steady = moving >= 2 && steady * 10 >= moving * 7 ? g_rw_steady + 1 : 0;
        if (g_rw_steady < 10 && now - g_rw_since > 120000) {
            LOG("flashback: the race never ran steadily again within 2 min: judging resumes without changes");
            g_rw_since = 0;
            g_rw_steady = 0;
        }
        if (g_rw_steady < 10)
            return;   // still in the flashback screen (paused or scrubbing)
        // the moment rewound to. With the session clock: the newest old sample whose clock is at or before where it was
        // when the race resumed (1 s ago: the steady second already driven). Without it: per car, from the distances.
        const ULONGLONG seen0 = g_dist.empty() ? now : g_dist.back().t;
        if (s.tl > 0 && !g_dist.empty() && g_dist.back().tl > 0) {
            const float target = s.tl + 1.f;
            ULONGLONG T = g_dist.front().t;
            for (auto it = g_dist.rbegin(); it != g_dist.rend(); ++it)
                if (it->tl > 0 && it->tl >= target - 0.05f) {
                    T = it->t;
                    break;
                }
            g_rw_since = 0;
            g_rw_steady = 0;
            LOG("flashback: session clock %.1f s -> %.1f s", g_dist.back().tl, target);
            apply_rewind(T, seen0);
            while (!g_dist.empty() && g_dist.back().t > T)
                g_dist.pop_back();
            return;
        }
        std::vector<ULONGLONG> ts;
        for (uint32_t v = 0; v < live::max_cars; ++v) {
            if (s.m[v] < 0)
                continue;
            // where the car was 1 s ago (the steady second already driven since the flashback)
            const float back_m = s.m[v] - std::max(0.f, live::car(v) ? live::car(v)->speed : 0.f) * 1.f;
            ULONGLONG found = g_dist.empty() ? 0 : g_dist.front().t;
            for (auto it = g_dist.rbegin(); it != g_dist.rend(); ++it)
                if (it->m[v] >= 0 && it->m[v] <= back_m + 2.f) {
                    found = it->t;
                    break;
                }
            if (found)
                ts.push_back(found);
        }
        const ULONGLONG seen = g_dist.empty() ? now : g_dist.back().t;
        g_rw_since = 0;
        g_rw_steady = 0;
        if (ts.empty())
            return;
        std::nth_element(ts.begin(), ts.begin() + ts.size() / 2, ts.end());
        const ULONGLONG T = ts[ts.size() / 2];
        apply_rewind(T, seen);
        while (!g_dist.empty() && g_dist.back().t > T)
            g_dist.pop_back();   // that part of the timeline no longer happened
        return;
    }
    g_dist.push_back(s);
    while (g_dist.size() > 1500)
        g_dist.pop_front();
}

// Penalties rewound away by a flashback, given again (frame thread, outside g_mx).
void reissue_frame()
{
    if (g_reissue.empty())
        return;
    const ULONGLONG now = GetTickCount64();
    for (auto it = g_reissue.begin(); it != g_reissue.end();) {
        if (now < it->due) {
            ++it;
            continue;
        }
        auto pit = std::find_if(g_issued.begin(), g_issued.end(),
                                [&](const Issued &p) { return p.contact_t == it->contact_t && p.vehicle == it->vehicle; });
        if (pit != g_issued.end()) {
            Issued &p = *pit;
            auto c = live::car(p.vehicle);
            if (c && live::is_racer(*c) && c->result_status == 2) {
                LOG("flashback: %u s for %s given again (the contact still happened)", p.seconds, name_of(p.vehicle).c_str());
                issue_time_penalty(p.vehicle, p.other, p.seconds, p.reason);
                p.issued_t = now;
            }
        }
        it = g_reissue.erase(it);
    }
}

void frame(double, void *)
{
    if (!enabled || !live::available())
        return;
    auto ss = live::session();
    std::vector<Contact> ready;
    {
        std::lock_guard lk(g_mx);
        const ULONGLONG now = GetTickCount64();
        if (ss && race_running(*ss)) {
            rewind_watch(*ss, now);
            if (g_rw_since)
                return;   // in the flashback screen: nothing is judged or decided until the race runs again
            sample_motion(*ss, now);
        }
        if (position_contacts && ss && race_running(*ss) && now - g_prox_t >= 50) {
            g_prox_t = now;
            proximity_check();
        }
        if (limits_strikes && ss && race_running(*ss))
            track_limits_frame(*ss, now);
        else
            g_breaches.clear();
        for (auto it = g_pending.begin(); it != g_pending.end();) {
            auto ca = live::car(it->a.v), cb = live::car(it->b.v);
            // once a car heads into the pits its speed (pit limiter, the stop) is no longer the contact's doing
            if (ca && !it->pit_a && pitting(*ca))
                it->pit_a = true;
            if (cb && !it->pit_b && pitting(*cb))
                it->pit_b = true;
            if (ca && !it->pit_a)
                it->min_a = std::min(it->min_a, len3(ca->world_vel));
            if (cb && !it->pit_b)
                it->min_b = std::min(it->min_b, len3(cb->world_vel));
            if (ca && cb && !it->pit_a && !it->pit_b) {   // turning into the pit entry is not being knocked off line
                const float sa = len3(ca->world_vel), sb = len3(cb->world_vel);
                if (sa > 5.f && sb > 5.f) {
                    const float cs = std::clamp(dot3(ca->world_vel, cb->world_vel) / (sa * sb), -1.f, 1.f);
                    it->max_split = std::max(it->max_split, std::acos(cs) * 57.2958f);
                }
            }
            if (now - it->t0 >= JUDGE_MS) {
                ready.push_back(*it);
                it = g_pending.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const Contact &c : ready)
        judge(c);
    release_old_held();
    decisions_frame();
    reissue_frame();
}

void log_game_penalty(const char *kind, const uint8_t *inc, uint32_t reason, int seconds)
{
    if (g_issuing || !inc)
        return;
    ++g_game_pens;
    std::memcpy(g_template, inc, sizeof g_template);
    g_template_ok = true;
    char hex[3 * 0x20 + 1] = {};
    for (int i = 0; i < 0x20; ++i)
        snprintf(hex + 3 * i, 4, "%02x ", inc[i]);
    const uint32_t v = inc[0];
    LOG("game's own %s: %s (vehicle %u), reason %u%s%s; record %s", kind, v < live::max_cars ? name_of(v).c_str() : "?", v, reason,
        seconds >= 0 ? ", seconds " : "", seconds >= 0 ? std::to_string(seconds).c_str() : "", hex);
}

void on_session_start()
{
    {
        std::lock_guard rk(g_rep_mx);
        g_report.clear();
    }
    g_race_t0 = GetTickCount64();
    g_inv_id = 0;
    for (auto &r : g_ret_reason)
        r = 0;
    for (auto &f : g_flow)
        f = Flow{};
    std::lock_guard lk(g_mx);
    g_pending.clear();
    g_pair_t.clear();
    g_car_pen_t.clear();
    g_p2v.clear();
    g_game_pens = g_our_pens = g_noted = g_incidents = 0;
    for (auto &t : g_tl)
        t = TrackLimits{};
    g_breaches.clear();
    g_places.clear();
    g_adv.clear();
    g_tl_strikes = g_tl_pens = 0;
    g_inv_calls = 0;
    g_decisions.clear();
    g_issued.clear();
    g_reissue.clear();
    clear_names();
    g_dist.clear();
    g_dist_have_prev = false;
    g_dist_t = 0;
    g_rw_since = 0;
    g_rw_steady = 0;
    g_flashbacks = 0;
    std::lock_guard pk(g_pen_mx);
    g_recent_pen.clear();
    g_dropped = 0;
    g_held.clear();
    g_held_n = g_replaced = 0;
}

// Write the race report: one file per race session, written once at the end (off the racing frames).
void write_report(const char *summary)
{
    std::vector<std::string> lines;
    {
        std::lock_guard rk(g_rep_mx);
        lines.swap(g_report);
    }
    if (lines.empty())
        return;
    // 0.6.1: in the addon's own storage (SwoftyMod\addon-storage\kizi.steward), not Documents: Swofty's review approves
    // addons that write only there. The newest MAX_REPORTS are kept.
    if (!swofty::storage::available()) {
        LOG("race report not written: addon storage is not available");
        return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    char name[64];
    snprintf(name, sizeof name, "race_%04d%02d%02d_%02d%02d%02d.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string text = "Realistic Stewards " ADDON_VERSION " race report\nsettings: penalties " + std::string(mode.get()) + ", judged " +
                       (who == "all" ? "everyone" : "AI cars") + ", " + std::string(strictness.get()) + ", decision " +
                       std::string(decision.get()) + ", lap 1 leniency " + (lap1_lenient ? "on" : "off") + ", track limits " +
                       (limits_strikes ? "on" : "off") + ", proximity " + (position_contacts ? "on" : "off") + "\n" + summary +
                       "\n\nseconds\tlap\tsource\tcar A\twhat\tcar B\tnumbers\tdecision\n";
    for (const std::string &l : lines)
        text += l + "\n";
    const auto r = swofty::storage::write(name, text);
    if (r != swofty::storage::Result::ok) {
        LOG("could not write the race report (%s)", swofty::storage::name(r));
        return;
    }
    LOG("race report written: addon storage\\kizi.steward\\%s (%zu line(s))", name, lines.size());
    // keep the newest reports only
    constexpr size_t MAX_REPORTS = 20;
    std::vector<char> buf(64 * 1024);
    size_t len = 0;
    if (swofty::storage::list("", buf.data(), buf.size(), &len) == swofty::storage::Result::ok) {
        std::vector<std::string> reports;
        size_t s = 0;
        for (size_t k = 0; k <= len; ++k) {
            if (k == len || buf[k] == '\n') {
                std::string n(buf.data() + s, k - s);
                if (!n.empty() && n.back() == '\r')
                    n.pop_back();
                if (n.rfind("race_", 0) == 0 && n.size() > 4 && n.compare(n.size() - 4, 4, ".txt") == 0)
                    reports.push_back(n);
                s = k + 1;
            }
        }
        std::sort(reports.begin(), reports.end());   // race_YYYYMMDD_hhmmss: oldest first
        for (size_t k = 0; reports.size() > MAX_REPORTS && k < reports.size() - MAX_REPORTS; ++k)
            swofty::storage::remove(reports[k]);
    }
}

void on_session_end()
{
    char summary[400] = "";
    {
        std::lock_guard lk(g_mx);
        snprintf(summary, sizeof summary,
                 "%d contact(s) judged, %d noted / no action; %d track limits strike(s), %d track limits penalty(ies); "
                 "%d penalty(ies) from us in all, %d from the game itself (%d held for our decision, %d replaced by ours), "
                 "%d of the game's dropped as already judged",
                 g_incidents, g_noted, g_tl_strikes, g_tl_pens, g_our_pens, g_game_pens, g_held_n, g_replaced, g_dropped);
        if (g_incidents || g_game_pens || g_tl_strikes)
            LOG("session over: %s", summary);
        g_pending.clear();
        // g_rules stays: the game makes its rule manager once (Sess_RuleManager_Initialise ran only for the first session
        // on 2026-11-27) and keeps it for every later session.
    }
    write_report(summary);
}

}  // namespace

// ---- launcher bindings: wrapped, the game's code runs (except its own decision on a collision we already penalised) ------

bool already_judged(const uint8_t *incident, uint32_t reason);

// Hold the game's own decision on a collision until the stewards have judged it (see Held). True = held, do not run it now.
bool hold_game_decision(int kind, void *rules, const uint8_t *incident, uint32_t reason, uint32_t seconds)
{
    if (g_issuing || !incident || !enabled || mode != "penalise")
        return false;
    if (reason != REASON_BIG_COLLISION && reason != REASON_SMALL_COLLISION)
        return false;
    if (incident[0] >= live::max_cars || incident[9] >= live::max_cars)
        return false;
    if (kind == 0 ? !g_orig_warning : kind == 1 ? !g_orig_time : !g_orig_drive)
        return false;
    Held h{kind, rules, {}, reason, seconds, GetTickCount64()};
    std::memcpy(h.inc, incident, sizeof h.inc);
    std::lock_guard pk(g_pen_mx);
    if (g_held.size() >= 32)
        return false;
    g_held.push_back(h);
    ++g_held_n;
    return true;
}

SWOFTY_WRAP(Sess_RuleManager_Initialise, uint32_t, void *self, void *systems, void *components)
{
    const uint32_t r = orig(self, systems, components);
    g_rules = self;
    LOG("rules object known (%p): penalties can be given", self);
    return r;
}

SWOFTY_WRAP(Sess_Issue_TimePenalty, void, void *rules, uint8_t *incident, uint32_t reason, uint32_t seconds)
{
    if (rules)
        g_rules = rules;
    g_orig_time = orig;
    if (already_judged(incident, reason))
        return;
    log_game_penalty("time penalty", incident, reason, static_cast<int>(seconds));
    if (hold_game_decision(1, rules, incident, reason, seconds))
        return;
    orig(rules, incident, reason, seconds);
}

// The game's own warning or penalty for a collision we already penalised (same two cars, last 15 s): one decision per
// incident, like real stewards. Only collision reasons, only while we give penalties.
bool already_judged(const uint8_t *incident, uint32_t reason)
{
    if (g_issuing || !incident || !enabled || mode != "penalise")
        return false;
    if (reason != REASON_BIG_COLLISION && reason != REASON_SMALL_COLLISION)
        return false;
    const uint32_t a = incident[0], b = incident[9];
    if (a >= live::max_cars || b >= live::max_cars)
        return false;
    std::lock_guard pk(g_pen_mx);
    auto it = g_recent_pen.find(pair_key(a, b));
    if (it == g_recent_pen.end() || GetTickCount64() - it->second > 15000)
        return false;
    ++g_dropped;
    LOG("game's own decision for %s / %s (reason %u) dropped: the stewards already penalised this collision", name_of(a).c_str(),
        name_of(b).c_str(), reason);
    return true;
}

SWOFTY_WRAP(Sess_Issue_Warning, void, void *rules, uint8_t *incident, uint32_t reason)
{
    if (rules)
        g_rules = rules;
    g_orig_warning = orig;
    if (already_judged(incident, reason))
        return;
    log_game_penalty("warning", incident, reason, -1);
    if (hold_game_decision(0, rules, incident, reason, 0))
        return;
    orig(rules, incident, reason);
}

SWOFTY_WRAP(Sess_Issue_DriveThrough, void, void *rules, uint8_t *incident, uint32_t reason)
{
    if (rules)
        g_rules = rules;
    g_orig_drive = orig;
    if (already_judged(incident, reason))
        return;
    log_game_penalty("drive-through", incident, reason, -1);
    if (hold_game_decision(2, rules, incident, reason, 0))
        return;
    orig(rules, incident, reason);
}

SWOFTY_WRAP(Sess_Invalidate_Lap_Thunk, void, void *rules, uint32_t vehicle, uint32_t reason, char mode)
{
    if (rules)
        g_rules = rules;
    orig(rules, vehicle, reason, mode);
    if (++g_inv_calls <= 5)
        LOG("game invalidated a lap: vehicle %u, reason %u, mode %d (call %d)", vehicle, reason, static_cast<int>(mode), g_inv_calls);
    if (!g_issuing && enabled && limits_strikes) {
        std::lock_guard lk(g_mx);
        if (g_breaches.size() < 64)
            g_breaches.push_back(Breach{vehicle, reason, static_cast<int>(mode), GetTickCount64()});
    }
}

SWOFTY_ON_LOAD
{
    {
        const auto r1 = swofty::events::define<InvestigationEvent>();
        const auto r2 = swofty::events::define<DecisionEvent>();
        g_events_ok = r1 == swofty::events::Result::ok && r2 == swofty::events::Result::ok;
        LOG("events " KIZI_STEWARD_EVENT_INVESTIGATION " / " KIZI_STEWARD_EVENT_DECISION " (version %u): %s / %s",
            KIZI_STEWARD_EVENTS_VERSION, swofty::events::name(r1), swofty::events::name(r2));
    }
    using swofty::events::on;
    using swofty::events::Context;
    auto r = on("session.start").after([](std::span<const std::byte>, const Context &) { on_session_start(); });
    if (r != swofty::events::Result::ok)
        LOG("event session.start: %s", swofty::events::name(r));
    r = on("session.end").after([](std::span<const std::byte>, const Context &) { on_session_end(); });
    if (r != swofty::events::Result::ok)
        LOG("event session.end: %s", swofty::events::name(r));
    if (auto rt = swofty::events::subscribe("telemetry.retirement", on_retirement); rt != swofty::events::Result::ok)
        LOG("event telemetry.retirement: %s (every retirement counts as damage)", swofty::events::name(rt));
    auto rr = swofty::events::subscribe("telemetry.collision", on_collision);
    if (rr != swofty::events::Result::ok)
        LOG("event telemetry.collision: %s (contacts come from the live positions only)", swofty::events::name(rr));
    auto f = swofty::events::on_frame(frame);
    if (f != swofty::events::Result::ok)
        LOG("frame callback: %s - the addon cannot judge anything", swofty::events::name(f));
    LOG("v" ADDON_VERSION " ready: mode %s, %s cars, %s, track limits %s; time penalty function %s; live state %s",
        std::string(mode.get()).c_str(), who == "all" ? "all" : "AI", std::string(strictness.get()).c_str(), limits_strikes ? "on" : "off",
        swofty::game::Sess_Issue_TimePenalty.get() ? "found" : "not resolved yet", live::available() ? "available" : "not available yet");
}

SWOFTY_ADDON()
