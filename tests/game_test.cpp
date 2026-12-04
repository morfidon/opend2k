#include "game/placement_exits.hpp"
// Game-logic unit tests. Synthetic maps/templates; no game data needed. If the original
// data is present (D2K_GAME_DATA_DIR), a mission is also loaded and a unit is moved.

#include "game/battle_profile.hpp"
#include "formats/bintables.hpp"
#include "formats/colour_ramp.hpp"
#include "render/side_colour.hpp"
#include "formats/io.hpp"
#include "formats/map.hpp"
#include "formats/mis.hpp"
#include "formats/content_manifest.hpp"
#include "formats/content_transfer.hpp"
#include "formats/mission_ini.hpp"
#include "formats/techpos.hpp"
#include "formats/templates.hpp"
#include "formats/tileatr.hpp"
#include "formats/vars.hpp"
#include "game/geometry.hpp"
#include "render/camera_smooth.hpp"
#include "render/alert_log.hpp"
#include "render/afford_eta.hpp"
#include "render/pan_slide.hpp"
#include "render/control_groups.hpp"
#include "render/cursor.hpp"
#include "render/scroll_input.hpp"
#include "render/haze_noise.hpp"
#include "render/lighting.hpp"
#include "render/motion.hpp"
#include "render/shroud_field.hpp"
#include "render/work_lamp.hpp"
#include "render3d/cargo_hang.hpp"
#include "render3d/flyer_motion.hpp"
#include "render/smooth_drive.hpp"
#include "render/haze_look.hpp"
#include "render/storm_clear.hpp"
#include "render/storm_gusts.hpp"
#include "render/storm_motion.hpp"
#include "render/storm_lightning.hpp"
#include "render3d/model_texture.hpp"
#include "platform/key_routing.hpp"
#include "platform/safe_fs.hpp"
#include "platform/user_dir_choice.hpp"
#include "render/art_pack_layout.hpp"
#include "platform/resolution3d.hpp"
#include "platform/frame_pacing.hpp"
#include "render3d/lights.hpp"
#include "game/pathfind.hpp"
#include "game/random.hpp"
#include "game/lockstep.hpp"
#include "game/replay.hpp"
#include "net/file_transfer.hpp"
#include "net/handshake.hpp"
#include "net/lobby.hpp"
#include "net/loopback.hpp"
#include "net/net_session.hpp"
#include "net/protocol.hpp"
#if defined(D2K_HAVE_SERVER_CORE)
#include "net/internet_transport.hpp"
#include "common/udp_socket.hpp"
#include "src/server_core.hpp"
#include <chrono>
#include <thread>
#endif
#include "game/save_check.hpp"
#include "game/savegame.hpp"
#include "game/scenario.hpp"
#include "game/audio_watchdog.hpp"
#include "game/sound_system.hpp"
#include "game/tables.hpp"
#include "game/campaign.hpp"
#include "game/world.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <fstream>
#include <initializer_list>
#include <map>
#include <set>
#include <memory>

namespace d2k::game {
// Test hooks into World internals (declared as a friend in world.hpp).
struct WorldTestAccess {
    static void setVet(World& w, int side, int unit, int type, int kills, int rank) {  // (veterancy)
        std::erase_if(w.vets_, [&](const VetRecord& v) { return v.side == side && v.unit == unit; });
        w.vets_.push_back({side, unit, type, kills, rank});
    }
    static int startReinforcement(World& w, int side, int x, int y, const std::uint8_t* u, int n, int a, int t) { return w.startReinforcement(side, x, y, u, n, a, t); }
    static void loadEvents(World& w, const formats::MisFile& m) { w.loadMissionEvents(m); }
    static Unit* nextUnitOnTile(World& w, int x, int y, int side, int& index) { return w.getNextUnitOnTile(x, y, side, index); }
    static void evaluateAllExists(World& w) { w.evaluateAllExists(); }
    static void updateShroud(World& w, int x0, int y0, int x1, int y1) { w.updateShroudInRegion(x0, y0, x1, y1); }
    static void removeSkirt(World& w, int x, int y, int type) { w.removeBuildingSkirt(x, y, type); }
    static int crateTypeAt(const World& w, int x, int y) { int i = 0; return w.crateTypeAt(x, y, i); }
    static void initStarport(World& w, int side) { w.initStarport(w.sides_[side]); }
    static void missionOutcome(World& w, bool win) { w.missionOutcome(win); }
    static void checkPlayAsEnd(World& w) { w.checkPlayAsEnd(); }
    static void mentat(World& w, int side, const char* name) { w.mentat(side, name, true); }
    static void setExists(World& w, int side, bool units, bool buildings) {
        w.unitsExist_[side & 7] = units;
        w.buildingsExist_[side & 7] = buildings;
    }
};
}  // namespace d2k::game

namespace {
int failures = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                                   \
        }                                                                                 \
    } while (0)

using namespace d2k;
using namespace d2k::game;

constexpr std::uint32_t kRock = 0x2000 | 0x4000 | (1u << 29);  // drive + walk, terrain type 1
constexpr std::uint32_t kDunes = 0x2000 | 0x4000 | 0x10000 | (2u << 29);
constexpr int kTank = 0, kInfantry = 1, kTrike = 2;

struct Fixture {
    std::unique_ptr<formats::Templates> templates = std::make_unique<formats::Templates>();
    formats::SpeedTable speed{};
    Fixture() {
        std::memset(&templates->bin, 0, sizeof(templates->bin));
        auto& b = templates->bin;
        b.unitCount = 3;
        auto& tank = b.units[kTank];
        tank.hitPoints = 400;
        tank.speed = 0x20000;  // 2 px/tick: exactly 16 ticks per straight tile on factor 1.0
        tank.primaryWeapon = 0;
        tank.secondaryWeapon = -1;
        tank.primaryWeaponUseBarrel = 1;  // has a turret
        tank.speedType = 1;               // tracked
        tank.canCrushInfantry = 1;
        auto& inf = b.units[kInfantry];
        inf.hitPoints = 50;
        inf.speed = 0x10000;
        inf.isInfantry = 1;
        inf.primaryWeapon = 1;
        inf.secondaryWeapon = -1;
        inf.speedType = 0;
        auto& trike = b.units[kTrike];
        trike.hitPoints = 100;
        trike.speed = 0x60000;
        trike.unitRotationSpeed = 1;
        trike.primaryWeapon = 2;
        trike.secondaryWeapon = -1;
        trike.speedType = 2;  // wheeled
        // Vanilla SPEED.BIN values (re/notes/movement.md §1.2).
        const float v[8][4] = {{1, 1, 0.9f, 1},  {1, 1, 1, 1},       {0.8f, 0.7f, 0.5f, 1}, {0.7f, 0.5f, 0.5f, 1},
                               {0.5f, 0.5f, 0.5f, 1}, {0.7f, 0.5f, 0.5f, 1}, {1, 1, 1, 1},  {1, 1, 1, 1}};
        std::memcpy(speed.values, v, sizeof(v));
    }
    Rules rules() const { return {templates.get(), &speed, nullptr}; }
    std::unique_ptr<World> world(int w, int h, std::uint32_t flags = kRock) const {
        auto wd = std::make_unique<World>(w, h, rules(), 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) wd->cell(x, y).flags = flags;
        return wd;
    }
};

// Run ticks until the unit is idle again (or the limit); returns the tick count or -1.
int runUntilIdle(World& w, int side, int idx, int limit) {
    for (int t = 1; t <= limit; ++t) {
        w.tick();
        const Unit* u = w.unit(side, idx);
        if (u && u->state == UnitState::Idle && u->posSteps == 0) return t;
    }
    return -1;
}

void testRandom() {
    // MSVC rand() after srand(1): 41, 18467, 6334, 26500, 19169.
    Random rng(1);
    CHECK(rng.next() == 41);
    CHECK(rng.next() == 18467);
    CHECK(rng.next() == 6334);
    CHECK(rng.next() == 26500);
    CHECK(rng.next() == 19169);
}

void testGeometry() {
    CHECK(getDir8(5, 5, 6, 5) == 8);    // east
    CHECK(getDir8(5, 5, 5, 4) == 0);    // north
    CHECK(getDir8(5, 5, 5, 6) == 16);   // south
    CHECK(getDir8(5, 5, 4, 5) == 24);   // west
    CHECK(getDir8(5, 5, 6, 4) == 4);    // north-east
    CHECK(getDir8(5, 5, 4, 6) == 20);   // south-west
    CHECK(getFacing(0, 0, 1, -2) == 2);  // ~26.6 deg: rounds to facing 2 ...
    CHECK(getDir8(0, 0, 1, -2) == 0);    // ... and GetDir8 truncates it to north
    CHECK(getBestAngle(0, 0, 3, -1) == 8);  // dominant axis
    CHECK(getBestAngle(0, 0, 2, -2) == 4);  // exact diagonal (north-east)
    CHECK(getBestAngle(0, 0, -2, 2) == 20);
    int x = 3, y = 3;
    stepInDirection(x, y, 28);
    CHECK(x == 2 && y == 2);
}

void testObjectPool() {
    Side s;
    s.initPool();
    const int a = s.allocObject(), b = s.allocObject(), c = s.allocObject();
    CHECK(a == 999 && b == 998 && c == 997);  // CSide::Init: free top = slot 999
    s.linkObject(a, SlotKind::Unit);
    s.linkObject(b, SlotKind::Building);
    s.linkObject(c, SlotKind::Unit);
    CHECK(s.firstUnit == 999 && s.nextObject(999) == 997 && s.nextObject(997) == -1);  // insertion order
    CHECK(s.firstBuilding == 998);
    s.freeObject(a);
    CHECK(s.firstUnit == 997);
    CHECK(s.allocObject() == 999);  // LIFO: the freed slot comes back first
    CHECK(s.allocObject() == 996);

    // Units and buildings share one pool: indices interleave.
    Fixture f;
    auto w = f.world(8, 8);
    CHECK(w->addUnit(0, kTank, 1, 1, 1, 1) == 999);
    CHECK(w->addUnit(0, kTank, 2, 1, 2, 1) == 998);
    CHECK(w->addUnit(1, kTank, 3, 1, 3, 1) == 999);  // per side
}

// "Order limit" (re/notes/limits.md): GenerateUnitMoveOrder 0x459450 and the other group-order
// generators collect at most 0x40 selected units in the side's list order; Unlimited = all.
void testOrderLimit() {
    Fixture f;
    auto place = [&](World& w, int n) {
        for (int k = 0; k < n; ++k) w.addUnit(0, kTank, 1 + k % 12, 1 + k / 12, 1 + k % 12, 1 + k / 12);
        auto& me = w.sides()[0];
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) me.units[i].selected = true;
    };
    {  // 60 selected: all obey (the cap is 64, not ~50)
        auto w = f.world(16, 16);
        place(*w, 60);
        CHECK(w->orderUnitLimit() == kOrderUnitsOriginal);
        CHECK(w->smartOrder(0, 14 * 32 + 5, 14 * 32 + 5) == SmartOrder::Move);
        CHECK(w->pendingOrders() == 60);
    }
    {  // 80 selected, Original: the first 64 in list order get the order, the last 16 nothing
        auto w = f.world(16, 16);
        place(*w, 80);
        CHECK(w->orderGroup(0).size() == 64);
        CHECK(w->smartOrder(0, 14 * 32 + 5, 14 * 32 + 5) == SmartOrder::Move);
        CHECK(w->pendingOrders() == 64);
        w->tick();
        const auto& me = w->sides()[0];
        int n = 0, moving = 0;
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i), ++n) {
            const bool ordered = me.units[i].state == UnitState::Moving;
            moving += ordered ? 1 : 0;
            CHECK(ordered == (n < 64));  // list order = allocation order: slots 999..936
        }
        CHECK(moving == 64 && w->unit(0, 936)->state == UnitState::Moving && w->unit(0, 935)->state != UnitState::Moving);
        // A dead selected unit is skipped and does not count (state 0x11).
        auto w2 = f.world(16, 16);
        place(*w2, 80);
        w2->sides()[0].units[999].state = UnitState::Dead;
        const auto g = w2->orderGroup(0);
        CHECK(g.size() == 64 && g.front() == 998 && g.back() == 935);
        CHECK(w2->orderGuardSelected(0) && w2->pendingOrders() == 64);  // GenerateUnitGuardOrder 0x459980
    }
    {  // 80 selected, Unlimited: all 80
        auto w = f.world(16, 16);
        place(*w, 80);
        w->setOrderUnitLimit(0);
        CHECK(w->smartOrder(0, 14 * 32 + 5, 14 * 32 + 5) == SmartOrder::Move);
        CHECK(w->pendingOrders() == 80);
        w->tick();
        const auto& me = w->sides()[0];
        int moving = 0;
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) moving += me.units[i].state == UnitState::Moving ? 1 : 0;
        CHECK(moving == 80);
        CHECK(w->orderGuardSelected(0) && w->pendingOrders() == 80);
    }
}

// "Unit limit" (re/notes/limits.md): Original = 1000 shared slots per side; a full pool refuses
// units / buildings with the "ReachedUnitLimit" message (ModelAddUnit 0x455870 / ModelAddBuilding
// 0x4563b0) and bullets / explosions silently. Unlimited = the pool grows (saved with the game).
void testUnitLimit() {
    Fixture f;
    {  // Original
        auto w = f.world(8, 8);
        CHECK(!w->unlimitedObjects());
        int added = 0;
        while (w->addUnit(0, kTank, 1 + added % 6, 1 + (added / 6) % 6, 1, 1) >= 0) ++added;
        CHECK(added == kObjectsPerSide && w->sides()[0].poolSize() == kObjectsPerSide);
        CHECK(w->messages().size() == 1 && w->messages()[0].textId == kTextReachedUnitLimit);
        CHECK(w->addBullet(0, 0, 0, 999, 32, 32, 64, 64) == -1);  // no slot, no message
        CHECK(w->messages().size() == 1);
        CHECK(w->addUnit(1, kTank, 2, 2, 2, 2) == 999);  // other sides are unaffected
    }
    {  // Unlimited: slots below 1000 in the original LIFO order, then 1000, 1001, ...
        Rules r = f.rules();
        r.unlimitedObjects = true;
        auto w = std::make_unique<World>(16, 16, r, 0);
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) w->cell(x, y).flags = kRock;
        CHECK(w->unlimitedObjects());
        Side& s = w->sides()[0];
        const Unit* base = s.units.data();
        int last = -1;
        for (int k = 0; k < 1500; ++k) {
            last = w->addUnit(0, kTank, 1 + k % 14, 1 + (k / 14) % 14, 1, 1);
            if (k == 0) CHECK(last == 999);
            if (k == 999) CHECK(last == 0);
            if (k == 1000) CHECK(last == 1000);
        }
        CHECK(last == 1499 && s.poolSize() == 2000 && w->messages().empty());
        CHECK(s.units.data() == base);  // capacity reserved at the start: nothing moved
        CHECK(w->unit(0, 1499) && w->unit(0, 1499)->index == 1499);
        // Freed slots come back LIFO, before the untouched new ones.
        s.freeObject(500);
        CHECK(w->addUnit(0, kTank, 3, 3, 3, 3) == 500);
        CHECK(w->addUnit(0, kTank, 3, 3, 3, 3) == 1500);
        for (int t = 0; t < 3; ++t) w->tick();
        // Save / load with the grown pool, into a world constructed with the Original limit.
        const auto state = saveWorldState(*w);
        auto b = f.world(16, 16);
        loadWorldState(*b, state);
        CHECK(b->unlimitedObjects() && b->sides()[0].poolSize() == 2000);
        CHECK(worldStateHash(*b) == worldStateHash(*w));
        CHECK(b->addUnit(0, kTank, 4, 4, 4, 4) == 1501);
        CHECK(w->addUnit(0, kTank, 4, 4, 4, 4) == 1501);
        for (int t = 0; t < 5; ++t) {
            w->tick();
            b->tick();
        }
        CHECK(worldStateHash(*b) == worldStateHash(*w));
        // The ceiling.
        auto c = std::make_unique<World>(8, 8, r, 0);
        int added = 0;
        while (c->addUnit(0, kTank, 1 + added % 6, 1 + (added / 6) % 6, 1, 1) >= 0) ++added;
        CHECK(added == kMaxObjectsUnlimited && c->messages().size() == 1);
    }
    {  // A version 7 world section (no limit tail) loads as an Original 1000-slot game.
        auto w = f.world(8, 8);
        w->addUnit(0, kTank, 2, 2, 2, 2);
        auto state = saveWorldState(*w);
        state.resize(state.size() - (1 + 4 * kMaxSides));
        Rules r = f.rules();
        r.unlimitedObjects = true;
        auto b = std::make_unique<World>(8, 8, r, 0);
        loadWorldState(*b, state, 7);
        CHECK(!b->unlimitedObjects() && b->sides()[0].poolSize() == kObjectsPerSide && b->unit(0, 999));
        bool threw = false;
        try { loadWorldState(*b, state); } catch (const SaveError&) { threw = true; }  // as v8: truncated
        CHECK(threw);
    }
}

void testSpawnFields() {
    Fixture f;
    auto w = f.world(8, 8);
    const int i0 = w->addUnit(0, kTank, 2, 3, 2, 3);
    const int i1 = w->addUnit(1, kTank, 4, 3, 4, 3);
    const Unit& u0 = w->sides()[0].units[i0];
    const Unit& u1 = w->sides()[1].units[i1];
    CHECK(u0.posX == tileCentre(2) && u0.posY == tileCentre(3));
    CHECK(u0.state == UnitState::Idle);      // the local player's units stay idle
    CHECK(u1.state == UnitState::Guarding);  // other sides guard in single player
    CHECK(u1.rememberX == 4 && u1.rememberY == 3);
    CHECK((w->cell(2, 3).flags & 0xF) == (0x8 | 0));
    CHECK((w->cell(4, 3).flags & 0xF) == (0x8 | 1));
    CHECK(u0.health == 400 && u0.lastAttacked == 0xFF && u0.enemyIndex == kNoIndex);
}

void testSpeed() {
    Fixture f;
    auto w = f.world(8, 8);
    const int i = w->addUnit(0, kTank, 2, 2, 2, 2);
    Unit& u = w->sides()[0].units[i];
    CHECK(w->getSpeed(u) == 0x20000);  // rock, tracked: 1.0
    w->cell(2, 2).flags = kDunes;
    CHECK(w->getSpeed(u) == static_cast<int>(131072.0 * static_cast<double>(0.7f)));  // dunes, tracked 0.7
    CHECK(w->getSpeed(u) == 91750);
    w->cell(2, 2).flags = kDunes | 0x800;  // concrete overrides terrain: x1.1
    CHECK(w->getSpeed(u) == 144179);
    w->cell(2, 2).flags = kRock;
    u.health = 400;
    CHECK(w->stepSpeed(u) == 0x20000);
    u.health = 150;  // 2*150 < 400 <= 3*150: x0.66
    CHECK(w->stepSpeed(u) == 86507);
    u.health = 100;  // 3*100 < 400: x0.85 (the original's quirk: faster than at 150)
    CHECK(w->stepSpeed(u) == 111411);

    const int j = w->addUnit(0, kTrike, 4, 4, 4, 4);
    Unit& t = w->sides()[0].units[j];
    w->cell(4, 4).flags = 0x2000 | 0x4000;  // terrain 0: wheeled 0.9
    CHECK(w->getSpeed(t) == static_cast<int>(393216.0 * static_cast<double>(0.9f)));

    const int k = w->addUnit(0, kInfantry, 5, 5, 5, 5);
    Unit& inf = w->sides()[0].units[k];
    CHECK(w->stepSpeed(inf) == 0x10000);
    inf.animType = 5;  // crawling: half speed
    CHECK(w->stepSpeed(inf) == 0x8000);
}

void testInfantrySubcells() {
    Fixture f;
    auto w = f.world(8, 8);
    // ModelAddUnit takes sub-cells TL(4), DL(3), DR(2), TR(1), MID(0).
    const int expect[5] = {4, 3, 2, 1, 0};
    const int offX[5] = {16, 23, 23, 7, 7}, offY[5] = {21, 14, 26, 26, 14};
    for (int n = 0; n < 5; ++n) {
        const int i = w->addUnit(0, kInfantry, 3, 3, 3, 3);
        const Unit& u = w->sides()[0].units[i];
        CHECK(u.cellspotFrom == expect[n] && u.cellspotTo == expect[n]);
        CHECK(u.posX == toFix(3 * 32 + offX[expect[n]]) && u.posY == toFix(3 * 32 + offY[expect[n]]));
    }
    CHECK((w->cell(3, 3).flags & 0x3E0) == 0x3E0);
    CHECK(((w->cell(3, 3).flags >> 25) & 7) == 0);
    // A full cell is no longer usable by friendly infantry.
    const int other = w->addUnit(0, kInfantry, 5, 3, 5, 3);
    CHECK(!w->canUnitUseSquare(3, 3, w->sides()[0].units[other], 0, 0));

    // Moving keeps the sub-spot when it is free in the new cell, else the first free from TL.
    auto w2 = f.world(8, 8);
    const int a = w2->addUnit(0, kInfantry, 1, 1, 1, 1);  // spot 4 (TL)
    const int b = w2->addUnit(0, kInfantry, 2, 1, 2, 1);  // spot 4 in the destination cell
    w2->orderMove(0, a, 2, 1);
    const int t = runUntilIdle(*w2, 0, a, 400);
    CHECK(t > 0);
    const Unit& ua = w2->sides()[0].units[a];
    CHECK(ua.blockFromX == 2 && ua.cellspotFrom == 3);  // TL taken -> DL
    // At 1 px/tick an axis stops once x >= (target - Speed/2) >> 16, i.e. one pixel short
    // when approaching from below (MoveUnit 0x494260, faithful).
    CHECK(ua.posX == toFix(2 * 32 + 7 - 1) && ua.posY == toFix(1 * 32 + 26 - 1));
    CHECK((w2->cell(1, 1).flags & 0x3E0) == 0);
    CHECK((w2->cell(2, 1).flags & 0x3E0) == (0x200 | 0x100));
    (void)b;
}

// One soldier ordered onto a cell holding N friendly soldiers (owner report 2026-11-25, "Alt lets one
// infantry join a group of up to 4"). HandleBattlefieldClick 0x4433a0: a click on an own unit without
// Ctrl selects it whatever Alt says (Alt 0x797e8a is only read for another side's infantry with a
// crusher selected), so a click never orders a move onto own infantry; GetUnitOnTile 0x4a5270 finds
// the nearest soldier on the cell (Manhattan < 0x800), i.e. any pixel of the cell. A move order to the
// cell (radar click / Modern right click) joins while a sub-cell is free: CanUnitUseSquare 0x45d990
// routeMode 0 -> FindFreeSpotForInfantry, so N = 1..4 joins and N = 5 (full) does not.
void testInfantryJoinGroup() {
    Fixture f;
    for (int n = 1; n <= 5; ++n) {
        auto w = f.world(10, 10);
        int last = -1;
        for (int k = 0; k < n; ++k) last = w->addUnit(0, kInfantry, 5, 5, 5, 5);
        const int a = w->addUnit(0, kInfantry, 2, 5, 2, 5);
        w->sides()[0].units[a].selected = true;
        const Unit& g = w->sides()[0].units[last];
        for (int alt = 0; alt < 2; ++alt) {
            CHECK(w->smartOrder(0, fixToPixel(g.posX), fixToPixel(g.posY), false, alt != 0) == SmartOrder::Friendly);
            CHECK(w->smartOrder(0, 5 * 32 + 1, 5 * 32 + 1, false, alt != 0) == SmartOrder::Friendly);  // cell corner
        }
        w->orderMove(0, a, 5, 5);
        for (int t = 0; t < 600; ++t) w->tick();
        const Unit& ua = w->sides()[0].units[a];
        const bool joined = ua.blockFromX == 5 && ua.blockFromY == 5;
        std::printf("join group: %d soldiers on the cell -> %s (at %d,%d)\n", n, joined ? "joined" : "stopped",
                    ua.blockFromX, ua.blockFromY);
        CHECK(joined == (n < 5));
        if (n == 5) CHECK(std::abs(ua.blockFromX - 5) <= 1 && std::abs(ua.blockFromY - 5) <= 1);
    }
}

void testFindPath() {
    Fixture f;
    auto w = f.world(16, 16);
    for (int y = 2; y <= 13; ++y) w->cell(8, y).flags = 0;  // vertical wall
    const int i = w->addUnit(0, kTank, 4, 8, 4, 8);
    const Unit& u = w->sides()[0].units[i];
    const Passable pass = [&](int x, int y) { return w->canUnitUseSquare(x, y, u, 0, 0); };
    PathFinder pf;
    PathResult r = pf.findPath(4, 8, 12, 8, pass);
    CHECK(r.status == kPathReached);
    CHECK(r.len > 0 && r.path[r.len - 1] == (PathPoint{12, 8}));
    auto valid = [&](const PathPoint* p, int len) {
        PathPoint prev{4, 8};
        for (int k = 0; k < len; ++k) {
            if (chebyshev(prev.x, prev.y, p[k].x, p[k].y) != 1) return false;
            if (!pass(p[k].x, p[k].y)) return false;
            prev = p[k];
        }
        return true;
    };
    CHECK(valid(r.path, r.len));
    const int rawLen = r.len;
    pf.smoothPath(4, 8, r.path, r.len, pass);
    CHECK(valid(r.path, r.len));
    CHECK(r.len <= rawLen && r.path[r.len - 1] == (PathPoint{12, 8}));
    // Goes round an end of the wall (y < 2 or y > 13).
    bool around = false;
    for (int k = 0; k < r.len; ++k)
        if (r.path[k].x == 8) around = r.path[k].y < 2 || r.path[k].y > 13;
    CHECK(around);

    // An enclosed target: no route; the result is a partial path or [S] without status 1.
    auto w2 = f.world(16, 16);
    for (int k = 9; k <= 13; ++k) {
        w2->cell(k, 9).flags = 0;
        w2->cell(k, 13).flags = 0;
        w2->cell(9, k).flags = 0;
        w2->cell(13, k).flags = 0;
    }
    const int j = w2->addUnit(0, kTank, 2, 2, 2, 2);
    const Unit& u2 = w2->sides()[0].units[j];
    const Passable pass2 = [&](int x, int y) { return w2->canUnitUseSquare(x, y, u2, 0, 0); };
    PathResult r2 = pf.findPath(2, 2, 11, 11, pass2);
    CHECK(r2.status != kPathReached);
}

void testVehicleMove() {
    Fixture f;
    auto w = f.world(16, 16);
    const int i = w->addUnit(0, kTank, 2, 2, 2, 2);
    w->orderMove(0, i, 7, 2);
    const Unit& u = w->sides()[0].units[i];
    bool sawTwoCells = false;
    int t = 0;
    for (t = 1; t <= 300; ++t) {
        w->tick();
        int marked = 0;
        for (int x = 0; x < 16; ++x) marked += (w->cell(x, 2).flags & 0x8) != 0;
        if (marked == 2) sawTwoCells = true;  // reserved BlockTo + BlockFrom until halfway
        CHECK(marked == 1 || marked == 2);
        if (u.state == UnitState::Idle) break;
    }
    // Facing 0 -> 8 turns in place first (one step per tick, rotation speed 0): 8 ticks; the
    // 0x80000000 -> 0x40000000 re-check then drops the route once (1 tick, movement.md §1.5);
    // 5 tiles x 16 ticks at 2 px/tick; +1 tick for the arrival check.
    CHECK(t == 8 + 1 + 5 * 16 + 1);
    CHECK(sawTwoCells);
    CHECK(u.blockFromX == 7 && u.blockFromY == 2 && u.blockToX == 7);
    CHECK(u.posX == tileCentre(7) && u.posY == tileCentre(2));  // exact centre: 32 / 2 px steps
    CHECK(u.facing == 8 && u.facingTurret == 8);
    CHECK((w->cell(7, 2).flags & 0xF) == 0x8);
    CHECK((w->cell(2, 2).flags & 0x8) == 0);
    CHECK((u.flags & unit_flags::kBlockToMarked) == 0);

    // Around a wall to a far tile, arriving exactly at the centre (diagonals included).
    auto w2 = f.world(16, 16);
    for (int y = 0; y <= 10; ++y) w2->cell(6, y).flags = 0;
    const int j = w2->addUnit(0, kTank, 2, 2, 2, 2);
    w2->orderMove(0, j, 10, 3);
    CHECK(runUntilIdle(*w2, 0, j, 2000) > 0);
    const Unit& u2 = w2->sides()[0].units[j];
    CHECK(u2.blockFromX == 10 && u2.blockFromY == 3);
    CHECK(u2.posX == tileCentre(10) && u2.posY == tileCentre(3));
    int vehicleCells = 0;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) vehicleCells += (w2->cell(x, y).flags & 0x8) != 0;
    CHECK(vehicleCells == 1);
}

void testBlockedTarget() {
    // Ordered onto a friendly unit's tile: RouteMode escalates, the blocker is asked to move
    // away, and the mover accepts a tile within 2 of the goal. Nothing hangs.
    Fixture f;
    auto w = f.world(16, 16);
    const int mover = w->addUnit(0, kTank, 2, 8, 2, 8);
    const int blocker = w->addUnit(0, kTank, 10, 8, 10, 8);
    w->orderMove(0, mover, 10, 8);
    for (int t = 0; t < 3000; ++t) w->tick();
    const Unit& m = w->sides()[0].units[mover];
    const Unit& b = w->sides()[0].units[blocker];
    CHECK(m.state == UnitState::Idle && b.state == UnitState::Idle);
    CHECK(chebyshev(m.blockFromX, m.blockFromY, 10, 8) <= 2);
    CHECK(!(m.blockFromX == b.blockFromX && m.blockFromY == b.blockFromY));
    int vehicleCells = 0;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) vehicleCells += (w->cell(x, y).flags & 0x8) != 0;
    CHECK(vehicleCells == 2);
}

// Owner play-test O6V1 (re/notes/movement.md §5.6): a tank on a building's corner exit tile at
// the map edge, boxed in by IDLE friendlies. Ordered 2 tiles away it gives up where it stands
// (RouteMode 0 and 1 find no path, then GetNextSquare 0x4936a0's "RouteMode >= 2 and within 2
// tiles of the goal" rule fires before any mode-2 route exists, so AskUnitsOnTileToMoveAway
// is never reached) - faithful. Ordered 3 tiles away, the mode-2 route makes the blocker
// step aside and the tank arrives.
void testBoxedInNearGoal() {
    Fixture f;
    for (int far = 0; far < 2; ++far) {
        auto w = f.world(16, 16);
        w->cell(14, 4).flags = w->cell(15, 4).flags = w->cell(14, 5).flags = 0;  // solid (building)
        const int mover = w->addUnit(0, kTank, 15, 5, 15, 5);
        const int b1 = w->addUnit(0, kTank, 14, 6, 14, 6);
        const int b2 = w->addUnit(0, kTank, 15, 6, 15, 6);
        const int ty = far ? 8 : 7;
        w->orderMove(0, mover, 14, ty);
        bool asked = false;
        for (int t = 0; t < 2000; ++t) {
            w->tick();
            for (int b : {b1, b2}) asked |= w->sides()[0].units[b].state == UnitState::MovingAway;
        }
        const Unit& m = w->sides()[0].units[mover];
        CHECK(m.state == UnitState::Idle);
        if (!far) {
            CHECK(!asked);
            CHECK(m.blockFromX == 15 && m.blockFromY == 5 && m.targetX == 15 && m.targetY == 5);
        } else {
            CHECK(asked);
            CHECK(m.blockFromX == 14 && m.blockFromY == 8);
        }
    }
}

void testInfantryAnimation() {
    Fixture f;
    auto w = f.world(16, 16);
    const int i = w->addUnit(0, kInfantry, 2, 2, 2, 2);
    w->orderMove(0, i, 8, 2);
    const Unit& u = w->sides()[0].units[i];
    bool walked = false;
    for (int t = 0; t < 60; ++t) {
        w->tick();
        if (u.posSteps != 0 && u.animType == 1 && u.animFrame >= 1 && u.animFrame <= 6) walked = true;
    }
    CHECK(walked);
    CHECK(runUntilIdle(*w, 0, i, 2000) > 0);
    w->tick();
    CHECK(u.animType == 0 || u.animType == 4 || u.animType >= 14);  // standing (or fidgeting)
}

void testRealMission() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR;
    const std::string mapPath = formats::findFileNoCase(data + "/Missions", "H5V1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_H5V1.MIS");
    if (mapPath.empty() || misPath.empty()) {
        std::printf("(game data not found: skipping mission test)\n");
        return;
    }
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(data + "/bin", mis.tileAttributes + ".BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(data + "/bin", "TILEDATA.BIN"));
    auto templates = std::make_unique<formats::Templates>(
        formats::loadTemplates(formats::findFileNoCase(data + "/bin", "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(data + "/bin", "SPEED.BIN"));
    World w(map, mis, tileAtr, tileData, {templates.get(), &speed, nullptr}, 0);
    int units = 0, buildings = 0;
    for (const auto& side : w.sides()) {
        for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) ++units;
        for (int i = side.firstBuilding; i != -1; i = side.nextObject(i)) {
            ++buildings;
            const Building& b = side.buildings[i];
            CHECK(w.cell(b.tileX, b.tileY).buildingIndex >= 0 || templates->bin.buildings[b.type].tilesOccupiedSolid == 0 ||
                  !(templates->bin.buildings[b.type].tilesOccupiedSolid & 1));
        }
    }
    CHECK(units > 0 && buildings > 0);
    std::printf("mission test: H5V1 has %d units, %d buildings\n", units, buildings);
    // Move the first ordinary ground vehicle (any side) a few tiles and check it arrives.
    bool moved = false;
    for (int sd = 0; sd < kMaxSides && !moved; ++sd) {
    Side& s0 = w.sides()[sd];
    for (int i = s0.firstUnit; i != -1; i = s0.nextObject(i)) {
        Unit& u = s0.units[i];
        const auto& t = w.unitTemplate(u);
        if (t.isInfantry || (u.flags & 0x40) || t.specialBehavior != 0) continue;
        int tx = -1, ty = -1;
        for (int r = 4; r >= 1 && tx < 0; --r)
            for (int dy = -r; dy <= r && tx < 0; ++dy)
                for (int dx = -r; dx <= r && tx < 0; ++dx)
                    if (w.canUnitUseSquare(u.blockFromX + dx, u.blockFromY + dy, u, sd, 0)) {
                        tx = u.blockFromX + dx;
                        ty = u.blockFromY + dy;
                    }
        if (tx < 0) continue;
        w.orderMove(sd, i, tx, ty);
        int arrived = -1;
        for (int k = 1; k <= 1500 && arrived < 0; ++k) {
            w.tick();
            if (u.state != UnitState::Moving && u.posSteps == 0 && k > 1) arrived = k;
        }
        CHECK(arrived > 0);
        CHECK(u.blockFromX == tx && u.blockFromY == ty);
        std::printf("mission test: side %d unit #%d reached (%d,%d) in %d ticks\n", sd, i, tx, ty, arrived);
        moved = true;
        break;
    }
    }
    CHECK(moved);
#endif
}


// ---------------------------------------------------------------------------------------
// Combat

constexpr int kDummy = 3;  // unarmed target vehicle
constexpr int kTurret = 0; // building type

// Fixture plus weapons, warheads, an explosion and a turret building.
struct CombatFixture : Fixture {
    formats::ArmourTable armour{};
    CombatFixture() {
        auto& b = templates->bin;
        std::memset(b.groupIds, 0xff, sizeof(b.groupIds));  // no special weapons/explosions...
        b.groupIds[49] = 0;                                  // ...no debris
        b.groupIds[58] = 0;                                  // EX_WHITEN1 = explosion 0
        b.unitCount = 4;
        auto& w = b.weapons[0];
        w.projectileSpeed = 0x80000;  // 8 px/tick
        w.damage = 100;
        w.range = 128;                // 4 tiles
        w.warhead = 0;
        w.hitExplosion = 0;
        w.trailExplosion = -1;
        b.weapons[1] = w;
        b.weapons[2] = w;
        b.projectileArtDirections[0] = 32;
        auto& tank = b.units[kTank];
        tank.primaryWeaponLongDelay = 10;
        tank.primaryWeaponShootOffset = 2;  // muzzle 30 px from an adjacent target: no inaccuracy
        tank.barrelArt = 0;  // muzzle offset follows the turret (barrelArt -1: the body)
        tank.muzzleFlashExplosion = -1;
        tank.deathExplosion = -1;
        b.units[kInfantry].barrelArt = -1;
        b.units[kInfantry].muzzleFlashExplosion = -1;
        b.units[kInfantry].deathExplosion = -1;
        b.units[kInfantry].primaryWeaponLongDelay = 10;
        b.units[kTrike].muzzleFlashExplosion = -1;
        b.units[kTrike].deathExplosion = -1;
        b.units[kTrike].barrelArt = -1;
        auto& d = b.units[kDummy];
        d.hitPoints = 400;
        d.speed = 0x20000;
        d.primaryWeapon = d.secondaryWeapon = -1;
        d.speedType = 1;
        d.deathExplosion = 0;
        d.muzzleFlashExplosion = -1;
        d.barrelArt = -1;
        auto& t = b.buildings[kTurret];
        t.hitPoints = 1000;
        t.primaryWeapon = 0;
        t.secondaryWeapon = -1;
        t.actLikeTurret = 1;
        t.primaryWeaponLongDelay = 10;
        t.artHeight = 32;
        t.artWidth = 32;
        t.tilesOccupiedAll = t.tilesOccupiedSolid = 1;
        t.specialBehavior = 16;
        t.deathExplosion = -1;
        t.muzzleFlashExplosion = -1;
        t.flags = 0x400000;  // no concrete
        templates->explosions.assign(1, formats::ExplosionTemplate{0, 0, 0, 0, -1});
        templates->animationArtFrames.assign(1, 4);
        templates->animationArtFlags.assign(1, 0);
        armour.warheads[0].versusArmour.fill(50);  // 50 % against every armour
        armour.warheads[0].radius = 16;
        armour.warheads[0].infantryDeath = 2;
    }
    Rules rules() const { return {templates.get(), &speed, &armour}; }
    std::unique_ptr<World> world(int w, int h) const {
        auto wd = std::make_unique<World>(w, h, rules(), 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) wd->cell(x, y).flags = kRock;
        return wd;
    }
};

void testSinCosTable() {
    CHECK(sinTable(8, 32) == 0x10000);    // 1 px east
    CHECK(cosTable(0, 32) == 0x10000);    // 1 px north
    CHECK(cosTable(16, 32) == -0x10000);  // south
    CHECK(sinTable(0, 100) == 0);
    // The whole table is built with std::sin / std::cos at start-up: the C library must give the
    // same truncated values on every platform (macOS libm, glibc, the MSVC CRT) or the simulation
    // diverges. FNV-1a over all 2 x 16384 entries, value from macOS / arm64.
    std::uint32_t h = 2166136261u;
    for (int i = 0; i < kSinCosSize; ++i)
        for (const std::int32_t v : {sinTableFlat(i), cosTableFlat(i)})
            for (int b = 0; b < 4; ++b) {
                h ^= (static_cast<std::uint32_t>(v) >> (8 * b)) & 0xffu;
                h *= 16777619u;
            }
    if (h != 0x72e12f77u) std::fprintf(stderr, "sin/cos table hash 0x%08x\n", static_cast<unsigned>(h));
    CHECK(h == 0x72e12f77u);
}

// A tank ordered to attack an adjacent unarmed vehicle: no inaccuracy (muzzle 30 px away),
// the shell lands on the target's pixel, damage = 100 * 50 % = 50, 400 hp -> 8 shots.
void testAttackUnitKills() {
    CombatFixture f;
    auto w = f.world(12, 12);
    const int a = w->addUnit(0, kTank, 5, 5, 5, 5);
    const int t = w->addUnit(1, kDummy, 6, 5, 6, 5);
    Unit& tu = w->sides()[1].units[t];
    CHECK(tu.state == UnitState::Idle);  // unarmed: Guarding refused
    w->orderAttackUnit(0, a, 1, t);
    int shots = 0, killedAt = -1, hits = 0;
    std::int32_t hp = tu.health;
    for (int k = 1; k <= 400 && killedAt < 0; ++k) {
        w->tick();
        const Unit& au = w->sides()[0].units[a];
        if (au.reloadDelay == 10) ++shots;
        if (tu.health != hp) {
            ++hits;
            CHECK(hp - tu.health == 50 || tu.health == 0);
            hp = tu.health;
        }
        if (tu.state == UnitState::Dead) killedAt = k;
    }
    CHECK(killedAt > 0);
    CHECK(shots == 8);
    CHECK(hits == 8);
    CHECK(w->sides()[0].units[a].state == UnitState::AttackingUnit || w->sides()[0].units[a].state == UnitState::Moving ||
          w->sides()[0].units[a].state == UnitState::Idle);
    CHECK(w->sides()[1].unitsLost == 1 && w->sides()[0].unitsKilled == 1);
    CHECK(tu.attackerSide == 0 && tu.attackerIndex == a);
    // Death explosion: EX_WHITEN1 + the template's explosion (both type 0 here).
    int explosions = 0;
    for (int i = w->sides()[1].firstExplosion; i != -1; i = w->sides()[1].nextObject(i)) ++explosions;
    CHECK(explosions == 2);
    // The wreck stays 10 ticks (DeadStateTimer), then the slot is freed and the cell released.
    for (int k = 0; k < 12; ++k) w->tick();
    CHECK(w->unit(1, t) == nullptr);
    CHECK((w->cell(6, 5).flags & cell_flags::kVehicle) == 0);
    CHECK(w->sides()[1].allocObject() == t);  // LIFO: the freed slot comes back first
    // Explosions are gone after 4 frames x 3 ticks.
    int left = 0;
    for (int i = w->sides()[1].firstExplosion; i != -1; i = w->sides()[1].nextObject(i)) ++left;
    CHECK(left == 0);
    // The attacker returned to rest (target gone -> Moving -> Idle).
    for (int k = 0; k < 5; ++k) w->tick();
    CHECK(w->sides()[0].units[a].enemyIndex == kNoIndex || w->sides()[0].units[a].state == UnitState::Idle);
}

// A straight bullet: (dist << 16) / speed steps, then it explodes at the target pixel.
void testBulletFlight() {
    CombatFixture f;
    f.templates->bin.weapons[0].projectileSpeed = 0x40000;  // 4 px/tick
    auto w = f.world(12, 12);
    const int b = w->addBullet(0, 0, 0, kNoIndex, 16, 16, 116, 16);
    CHECK(b == 999);
    const Bullet& bu = w->sides()[0].bullets[b];
    CHECK(bu.moveSteps == 25 && bu.speedX == 0x40000 && bu.speedY == 0);
    CHECK(bu.animFrame == 8);  // facing east, 32 directions
    for (int k = 0; k < 25; ++k) w->tick();
    CHECK(w->sides()[0].links[b].kind == SlotKind::Bullet);
    CHECK(bu.posX == 116 << 16 && bu.posY == 16 << 16);
    w->tick();
    // Freed after the update; the hit explosion was allocated during it (next slot).
    CHECK(w->sides()[0].links[b].kind == SlotKind::Free);
    CHECK(w->sides()[0].firstBullet == -1 && w->sides()[0].firstExplosion == 998);
    const Explosion& e = w->sides()[0].explosions[w->sides()[0].firstExplosion];
    CHECK(e.posX == 116 << 16 && e.posY == 16 << 16 && e.frame == 1);  // updated once in the same tick
}

// A turret building engages an enemy unit two tiles away (rotating its turret first).
void testTurretEngages() {
    CombatFixture f;
    auto w = f.world(12, 12);
    const int bi = w->addBuilding(1, kTurret, 2, 2, false);
    CHECK(bi == 999);
    const int t = w->addUnit(0, kDummy, 4, 2, 4, 2);
    Unit& tu = w->sides()[0].units[t];
    for (int k = 0; k < 60; ++k) w->tick();
    const Building& b = w->sides()[1].buildings[bi];
    CHECK(b.facing == 8);  // turned east
    CHECK(b.enemySide == 0 && b.enemyIndex == t);
    CHECK(tu.health < 400);
    CHECK(tu.attackerSide == 1 && tu.attackerIndex == bi);
    // Terrain under the hits collected damage: 100 * 50 % / 100 / 40 = 1 per hit.
    CHECK(w->cell(4, 2).damage > 0);
}

// An infantry kill picks the warhead's death animation (infantryDeath + 9).
void testInfantryDeath() {
    CombatFixture f;
    auto w = f.world(12, 12);
    const int i = w->addUnit(1, kInfantry, 6, 6, 6, 6);
    Unit& u = w->sides()[1].units[i];
    u.health = 10;
    w->damageTiles(u.posX >> 16, u.posY >> 16, 0, 0, 0, kNoIndex, false);
    CHECK(u.state == UnitState::Dead);
    CHECK(u.animType == 11);
    CHECK(u.deadStateTimer == 50);
}

// DestroyBuilding 0x49ca10 + UpdateBuilding state 17: 2 death explosions per solid tile inside
// the footprint (delay 0/1, hidden frame 0), the building keeps its slot and tiles (and is
// drawn) for 30 ticks, survivors leave at DeadTimer 25 (tick 6), removal on tick 31.
void testBuildingDeathSequence() {
    CombatFixture f;
    constexpr int kBunker = 1;
    auto& bt = f.templates->bin.buildings[kBunker];
    bt = f.templates->bin.buildings[kTurret];
    bt.primaryWeapon = -1;
    bt.actLikeTurret = 0;
    bt.specialBehavior = 0;
    bt.artWidth = 64;
    bt.artHeight = 64;
    bt.tilesOccupiedAll = bt.tilesOccupiedSolid = 0x33;  // 2x2
    bt.deathExplosion = 0;
    bt.costBuild = 300;
    bt.flags = 0x400000 | building_flags::kSelectable;
    f.templates->bin.units[kInfantry].cost = 50;  // 300 / 3 / 50 = 2 survivors
    f.templates->animationArtFrames[0] = 10;      // death explosion: 10 frames x 3 ticks
    auto w = f.world(16, 16);
    const int bi = w->addBuilding(1, kBunker, 6, 6, false);
    Side& s = w->sides()[1];
    Building& b = s.buildings[bi];
    auto countExplosions = [&](bool visibleOnly) {
        int n = 0;
        for (int i = s.firstExplosion; i >= 0; i = s.nextObject(i))
            if (!visibleOnly || !(s.explosions[i].flags & explosion_flags::kHidden)) ++n;
        return n;
    };
    auto countInfantry = [&] {
        int n = 0;
        for (int i = s.firstUnit; i >= 0; i = s.nextObject(i)) n += s.units[i].type == kInfantry;
        return n;
    };
    b.health = 10;
    w->damageTiles(7 * 32 + 16, 7 * 32 + 16, 0, 0, 0, kNoIndex, false);
    CHECK(b.state == 17 && b.deadTimer == 30 && b.health == 10);  // the killing hit does not zero health
    CHECK(countExplosions(false) == 8);
    CHECK(countExplosions(true) == 0);  // flag 0x20: frame 0 is never drawn
    for (int i = s.firstExplosion; i >= 0; i = s.nextObject(i)) {
        const auto& e = s.explosions[i];
        CHECK(e.posX >> 16 >= 6 * 32 && e.posX >> 16 < 8 * 32);
        CHECK(e.posY >> 16 >= 6 * 32 && e.posY >> 16 < 8 * 32);
        CHECK(e.delay <= 1);
    }
    int tick = 0, survivorsAt = -1, removedAt = -1, maxVisible = 0;
    while (tick < 60) {
        w->tick();
        ++tick;
        maxVisible = std::max(maxVisible, countExplosions(true));
        if (survivorsAt < 0 && countInfantry() > 0) survivorsAt = tick;
        if (s.links[bi].kind != SlotKind::Building || !b.alive) {
            removedAt = tick;
            break;
        }
        CHECK(w->cell(6, 6).buildingSide == 1 && w->cell(7, 7).buildingSide == 1);  // tiles kept while dying
    }
    CHECK(maxVisible == 8);
    CHECK(survivorsAt == 6);
    CHECK(countInfantry() == 2);
    CHECK(removedAt == 31);
    CHECK(w->cell(6, 6).buildingSide < 0 && w->cell(7, 7).buildingSide < 0);
    std::printf("building death: 8 explosions, survivors at tick %d, removed at tick %d\n", survivorsAt, removedAt);
}

// Crushing (CrushInfantry 0x49f8f0): the squashed infantry stays as a dead unit playing the
// crushed animation (type 13) for the death timer, then is removed.
void testCrushInfantry() {
    CombatFixture f;
    auto w = f.world(12, 12);
    const int a = w->addUnit(0, kTank, 2, 6, 2, 6);
    const int i = w->addUnit(1, kInfantry, 4, 6, 4, 6);
    w->orderMove(0, a, 6, 6);
    bool crushed = false;
    int deadTicks = 0;
    for (int t = 0; t < 200; ++t) {
        w->tick();
        const Unit& u = w->sides()[1].units[i];
        if (std::getenv("D2K_TRACE_CRUSH"))
            std::printf("t%d alive %d kind %d state %d anim %d/%d dead %d flags %x\n", t, u.alive,
                        int(w->sides()[1].links[i].kind), int(u.state), u.animType, u.animFrame, u.deadStateTimer, u.flags);
        if (w->sides()[1].links[i].kind == SlotKind::Unit && u.state == UnitState::Dead) {
            crushed = crushed || u.animType == 13;
            ++deadTicks;
        }
    }
    CHECK(crushed);
    CHECK(deadTicks > 10);
}

// A survivor walking out (LEAVING_BUILDING, state 8) whose exit cell an enemy vehicle takes after the step began
// waits in state 8 forever (UpdateUnit case 6). Vanilla DamageTiles skips state 8, so it was immune (an original
// bug); like the community patch we only skip it on building tiles (owner's O8V1 save).
void testLeavingBuildingInfantryDamage() {
    CombatFixture f;
    {
        Rules r = f.rules();
        auto w = std::make_unique<World>(12, 12, r, 0);
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 12; ++x) w->cell(x, y).flags = kRock;
        const int i = w->addUnit(1, kInfantry, 5, 6, 6, 6);
        Unit& u = w->sides()[1].units[i];
        CHECK(u.state == UnitState::LeavingBuilding);
        for (int t = 0; t < 10 && u.posSteps == 0; ++t) w->tick();
        CHECK(u.posSteps != 0 && (u.flags & unit_flags::kBlockToMarked));
        w->addUnit(0, kDummy, 6, 6, 6, 6);  // an enemy vehicle drives onto the reserved exit cell
        for (int t = 0; t < 50; ++t) w->tick();
        CHECK(u.state == UnitState::LeavingBuilding);  // stuck (faithful)
        const std::int32_t hp = u.health;
        w->damageTiles(u.posX >> 16, u.posY >> 16, 0, 0, 0, kNoIndex, false);
        CHECK(u.state == UnitState::Dead);
        (void)hp;
        // Still on a building tile: immune either way.
        auto w2 = std::make_unique<World>(12, 12, r, 0);
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 12; ++x) w2->cell(x, y).flags = kRock;
        const int j = w2->addUnit(1, kInfantry, 5, 6, 6, 6);
        Unit& v = w2->sides()[1].units[j];
        w2->cell(5, 6).flags |= cell_flags::kBuilding;
        w2->damageTiles(v.posX >> 16, v.posY >> 16, 0, 0, 0, kNoIndex, false);
        CHECK(v.state == UnitState::LeavingBuilding && v.health == f.templates->bin.units[kInfantry].hitPoints);
    }
}

// Right-click semantics: enemy unit -> attack (target flickers), empty tile -> move.
void testSmartOrder() {
    CombatFixture f;
    auto w = f.world(12, 12);
    const int a = w->addUnit(0, kTank, 2, 2, 2, 2);
    const int t = w->addUnit(1, kDummy, 8, 8, 8, 8);
    w->sides()[0].units[a].selected = true;
    CHECK(w->smartOrder(0, 8 * 32 + 10, 8 * 32 + 10) == SmartOrder::AttackUnit);
    CHECK(w->sides()[1].units[t].flicker == 7);
    w->tick();
    CHECK(w->sides()[0].units[a].state == UnitState::AttackingUnit);
    CHECK(w->sides()[0].units[a].enemyIndex == t);
    CHECK(w->smartOrder(0, 3 * 32, 9 * 32) == SmartOrder::Move);
    w->tick();
    CHECK(w->sides()[0].units[a].state == UnitState::Moving);
    w->decayFlicker();
    CHECK(w->sides()[1].units[t].flicker == 6);
}

// Ctrl on an empty cell (GenerateUnitAttackTileOrder 0x4598d0): state AttackingTile, the tank
// drives into range (AttackTile 0x496ff0) and then fires at the cell's centre (3D picking report:
// "red circle but nothing happens" - the order itself works; the click had missed the building).
void testForceAttackGround() {
    CombatFixture f;
    auto w = f.world(16, 16);
    const int a = w->addUnit(0, kTank, 1, 1, 1, 1);
    w->sides()[0].units[a].selected = true;
    CHECK(w->smartOrder(0, 12 * 32 + 5, 1 * 32 + 5, true) == SmartOrder::AttackTile);
    w->tick();
    const Unit& u = w->sides()[0].units[a];
    CHECK(u.state == UnitState::AttackingTile);
    CHECK(u.targetX == 12 && u.targetY == 1);
    int shots = 0, firstShotX = -1;
    for (int k = 0; k < 600; ++k) {
        w->tick();
        if (u.reloadDelay == 10) {
            if (!shots) firstShotX = u.blockFromX;
            ++shots;
        }
    }
    CHECK(shots >= 3);
    CHECK(firstShotX >= 8 && firstShotX < 12);  // moved into range (4 tiles) first, not onto the cell
    CHECK(u.state == UnitState::AttackingTile);  // keeps firing at the ground
}

// Alt (force move) on enemy infantry, 0x4433a0: with a crusher selected and a drivable cell it is a
// plain GenerateUnitMoveOrder to the cell - the tank drives over the infantry and never fires
// (UpdateUnit state Moving does no targeting). Without a crusher, without Alt or on an undrivable
// cell it stays an attack order. Ctrl on an own unit = attack it.
void testForceMoveCrush() {
    CombatFixture f;
    {
        auto w = f.world(12, 12);
        const int a = w->addUnit(0, kTank, 1, 5, 1, 5);
        const int i = w->addUnit(1, kInfantry, 8, 5, 8, 5);  // out of the tank's 4-tile range
        f.templates->bin.units[kInfantry].primaryWeapon = -1;  // keep it from walking up to the tank
        Unit& tank = w->sides()[0].units[a];
        Unit& inf = w->sides()[1].units[i];
        tank.selected = true;
        const int px = fixToPixel(inf.posX), py = fixToPixel(inf.posY);
        CHECK(w->smartOrder(0, px, py, false, true) == SmartOrder::Move);
        CHECK(inf.flicker == 7);
        w->tick();
        CHECK(tank.state == UnitState::Moving && tank.targetX == 8 && tank.targetY == 5 && tank.enemyIndex == kNoIndex);
        bool fired = false;
        for (int t = 0; t < 200 && inf.state != UnitState::Dead; ++t) {
            w->tick();
            fired = fired || w->sides()[0].firstBullet != -1;  // (reloadDelay starts at LongDelay at spawn)
        }
        CHECK(inf.state == UnitState::Dead);  // crushed
        CHECK(!fired);
        CHECK(tank.blockToX == 8 && tank.blockToY == 5);
        f.templates->bin.units[kInfantry].primaryWeapon = 1;
    }
    {
        auto w = f.world(12, 12);
        const int a = w->addUnit(0, kTrike, 2, 5, 2, 5);  // cannot crush
        const int i = w->addUnit(1, kInfantry, 6, 5, 6, 5);
        w->sides()[0].units[a].selected = true;
        const Unit& inf = w->sides()[1].units[i];
        CHECK(w->smartOrder(0, fixToPixel(inf.posX), fixToPixel(inf.posY), false, true) == SmartOrder::AttackUnit);
        w->sides()[0].units[a].selected = false;
        const int b = w->addUnit(0, kTank, 2, 7, 2, 7);
        w->sides()[0].units[b].selected = true;
        w->sides()[0].units[a].selected = true;  // any crusher among the selection is enough
        CHECK(w->smartOrder(0, fixToPixel(inf.posX), fixToPixel(inf.posY), false, true) == SmartOrder::Move);
        w->cell(6, 5).flags &= ~cell_flags::kDriveOn;  // not drivable: attack instead
        CHECK(w->smartOrder(0, fixToPixel(inf.posX), fixToPixel(inf.posY), false, true) == SmartOrder::AttackUnit);
        // Own unit: no Ctrl -> left to the frontend (select), Ctrl -> attack it.
        const int o = w->addUnit(0, kDummy, 9, 9, 9, 9);
        const Unit& own = w->sides()[0].units[o];
        CHECK(w->smartOrder(0, fixToPixel(own.posX), fixToPixel(own.posY)) == SmartOrder::Friendly);
        CHECK(w->smartOrder(0, fixToPixel(own.posX), fixToPixel(own.posY), true) == SmartOrder::AttackUnit);
        w->tick();
        CHECK(w->sides()[0].units[b].state == UnitState::AttackingUnit && w->sides()[0].units[b].enemyIndex == o);
    }
}

// A selected own turret with no units selected (0x4433a0 -> GenerateBuildingAttackUnitOrder
// 0x459d20 / GenerateBuildingAttackBuildingOrder 0x459de0, ProcessOrder cases 0xb / 0xc):
// enemy objects with a plain click, own ones with Ctrl; only within reach of the mouse tile /
// building (else nothing: the frontend selects the object); no attack-ground order for buildings.
void testTurretForceAttack() {
    CombatFixture f;
    constexpr int kBunker = 1;
    auto& bt = f.templates->bin.buildings[kBunker];
    bt = f.templates->bin.buildings[kTurret];
    bt.primaryWeapon = -1;
    bt.barrelArt = -1;
    bt.actLikeTurret = 0;
    bt.specialBehavior = 0;
    bt.flags = 0x400000 | building_flags::kSelectable;
    auto w = f.world(16, 16);
    const int ti = w->addBuilding(0, kTurret, 2, 2, false);
    Building& turret = w->sides()[0].buildings[ti];
    const int own = w->addUnit(0, kDummy, 4, 2, 4, 2);
    Unit& ou = w->sides()[0].units[own];
    const int far = w->addUnit(1, kDummy, 12, 12, 12, 12);
    const int ob = w->addBuilding(0, kBunker, 2, 5, false);
    const int eb = w->addBuilding(1, kBunker, 5, 3, false);
    turret.selected = true;
    const int opx = fixToPixel(ou.posX), opy = fixToPixel(ou.posY);
    CHECK(w->selectedBarrelBuilding(0) == &turret);
    CHECK(w->smartOrder(0, opx, opy) == SmartOrder::Friendly);
    CHECK(w->smartOrder(0, opx, opy, true) == SmartOrder::TurretAttackUnit);
    CHECK(ou.flicker == 7);
    w->tick();
    CHECK(turret.state == 4 && turret.enemySide == 0 && turret.enemyIndex == own);
    for (int k = 0; k < 80; ++k) w->tick();
    CHECK(ou.health < 400);  // the turret shot its own unit
    // Out of reach: nothing ordered.
    const Unit& fu = w->sides()[1].units[far];
    CHECK(w->smartOrder(0, fixToPixel(fu.posX), fixToPixel(fu.posY), true) == SmartOrder::None);
    // Ground: no building attack-tile order.
    CHECK(w->smartOrder(0, 3 * 32 + 16, 4 * 32 + 16, true) == SmartOrder::None);
    // Enemy building in range: plain click; own building: Ctrl.
    CHECK(w->smartOrder(0, 5 * 32 + 16, 3 * 32 + 16) == SmartOrder::TurretAttackBuilding);
    w->tick();
    CHECK(turret.state == 5 && turret.enemySide == 1 && turret.enemyIndex == eb);
    CHECK(w->smartOrder(0, 2 * 32 + 16, 5 * 32 + 16) == SmartOrder::Friendly);
    CHECK(w->smartOrder(0, 2 * 32 + 16, 5 * 32 + 16, true) == SmartOrder::TurretAttackBuilding);
    w->tick();
    CHECK(turret.state == 5 && turret.enemySide == 0 && turret.enemyIndex == ob);
    // Ctrl on the turret itself: ProcessOrder ignores the self target.
    turret.state = 2;
    CHECK(w->smartOrder(0, 2 * 32 + 16, 2 * 32 + 16, true) == SmartOrder::TurretAttackBuilding);
    w->tick();
    CHECK(turret.state == 2);
    // With units selected the units get the order instead.
    ou.selected = true;
    CHECK(w->smartOrder(0, fixToPixel(fu.posX), fixToPixel(fu.posY)) == SmartOrder::AttackUnit);
}

// Sidebar Guard / Retreat buttons (GenerateUnitGuardOrder 0x459980 / GenerateUnitRetreatOrder
// 0x459ab0): guard needs a selected armed unit; retreat needs a base position (a building).
void testGuardRetreat() {
    CombatFixture f;
    auto w = f.world(12, 12);
    const int a = w->addUnit(0, kTank, 2, 2, 2, 2);
    CHECK(!w->orderGuardSelected(0));  // nothing selected
    w->sides()[0].units[a].selected = true;
    CHECK(w->orderGuardSelected(0));
    w->tick();
    CHECK(w->sides()[0].units[a].state == UnitState::Guarding);
    int x = -1, y = -1;
    CHECK(!w->findBestBasePosition(0, x, y));  // no buildings
    CHECK(x == 2 && y == 2);                    // falls back to the first ground unit
    CHECK(!w->orderRetreatSelected(0));
}

// Data-backed soak: real campaign missions with ARMOUR.BIN / BUILEXP.BIN, 3000 ticks of
// combat after ordering every armed unit to attack; checks the object lists stay consistent.
void testRealCombatSoak() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR;
    const std::string bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    for (const char* name : {"H5V1", "A3V1", "O6V1", "A8V1"}) {
        const std::string mapPath = formats::findFileNoCase(data + "/Missions", std::string(name) + ".MAP");
        const std::string misPath = formats::findFileNoCase(data + "/maps", std::string("_") + name + ".MIS");
        if (mapPath.empty() || misPath.empty()) continue;
        const auto map = formats::loadMap(mapPath);
        const auto mis = formats::loadMis(misPath);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        World w(map, mis, tileAtr, tileData, {templates.get(), &speed, &armour, nullptr, &builexp}, 0);
        int maxBullets = 0, unitsBefore = 0, unitsAfter = 0, buildingsBefore = 0, buildingsAfter = 0;
        for (const auto& sd : w.sides()) {
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) ++unitsBefore;
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) ++buildingsBefore;
        }
        // Every armed ground unit attacks the nearest enemy unit (exercises all combat paths).
        for (int sd = 0; sd < kMaxSides; ++sd) {
            Side& S = w.sides()[sd];
            for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
                const Unit& u = S.units[i];
                if (w.unitTemplate(u).primaryWeapon < 0 || (u.flags & 0x40)) continue;
                int best = 1 << 30, bs = -1, bi = -1;
                for (int es = 0; es < kMaxSides; ++es) {
                    if (w.diplomacy(sd, es) != 1) continue;
                    const Side& E = w.sides()[es];
                    for (int j = E.firstUnit; j != -1; j = E.nextObject(j)) {
                        const Unit& e = E.units[j];
                        if (e.flags & 0x400140) continue;
                        const int d = std::abs(e.blockFromX - u.blockFromX) + std::abs(e.blockFromY - u.blockFromY);
                        if (d < best) { best = d; bs = es; bi = j; }
                    }
                }
                if (bs >= 0) w.orderAttackUnit(sd, i, bs, bi);
            }
        }
        for (int k = 0; k < 3000; ++k) {
            w.tick();
            int bullets = 0;
            for (const auto& sd : w.sides()) {
                for (int i = sd.firstBullet; i != -1; i = sd.nextObject(i)) {
                    ++bullets;
                    CHECK(sd.links[i].kind == SlotKind::Bullet && sd.bullets[i].alive);
                }
                for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) CHECK(sd.units[i].alive);
            }
            if (bullets > maxBullets) maxBullets = bullets;
        }
        for (const auto& sd : w.sides()) {
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) ++unitsAfter;
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) ++buildingsAfter;
        }
        std::printf("combat soak %s: units %d -> %d, buildings %d -> %d, max bullets in flight %d\n", name, unitsBefore,
                    unitsAfter, buildingsBefore, buildingsAfter, maxBullets);
    }
#endif
}


// ---------------------------------------------------------------------------------------
// Economy and production (re/notes/economy.md)

constexpr std::uint32_t kBuildRock = kRock | 0x8000;  // rock you can build on
constexpr int kHarv = 4, kCarry = 5, kMcv = 6;        // unit types added by EcoFixture
constexpr int kYard = 0, kWind = 1, kRefin = 2, kHeavy = 3, kSlab = 4;  // building types
constexpr int kGrpYard = 0, kGrpWind = 1, kGrpRefin = 2, kGrpHeavy = 3, kGrpSlab = 4;

struct EcoFixture : Fixture {
    EcoFixture() {
        auto& b = templates->bin;
        std::memset(b.groupIds, 0xff, sizeof(b.groupIds));
        b.groupIds[group_ids::kHeavyFactoryQueue] = kGrpHeavy;
        b.groupIds[group_ids::kRefinery] = kGrpRefin;
        b.groupIds[group_ids::kHarvester] = kHarv;
        b.groupIds[group_ids::kCarryall] = kCarry;
        b.unitCount = 7;
        b.units[kTank].unitGroup = 0;
        b.units[kInfantry].unitGroup = 1;
        b.units[kTrike].unitGroup = 2;
        auto& tank = b.units[kTank];
        tank.ownerHouse = 0xff;
        tank.cost = 700;
        tank.buildSpeed = 1000;
        tank.prereq1BuildingGroup = kGrpHeavy;
        tank.prereq1OwnerHouse = 0xff;
        tank.prereq2BuildingGroup = -1;
        for (int t : {kInfantry, kTrike}) b.units[t].prereq1BuildingGroup = b.units[t].prereq2BuildingGroup = -1;
        auto& h = b.units[kHarv];
        h.unitGroup = 4;
        h.ownerHouse = 0xff;
        h.hitPoints = 500;
        h.speed = 0x10000;
        h.speedType = 1;
        h.primaryWeapon = h.secondaryWeapon = -1;
        h.specialBehavior = behaviour::kHarvester;
        h.cost = 1200;
        h.buildSpeed = 18;
        h.prereq1BuildingGroup = kGrpHeavy;
        h.prereq1OwnerHouse = 0xff;
        h.prereq2BuildingGroup = -1;
        auto& c = b.units[kCarry];
        c.unitGroup = 5;
        c.ownerHouse = 0xff;
        c.hitPoints = 300;
        c.speed = 0x40000;
        c.unitRotationSpeed = 1;
        c.speedType = 3;
        c.primaryWeapon = c.secondaryWeapon = -1;
        c.specialBehavior = behaviour::kCarryall;
        c.prereq1BuildingGroup = c.prereq2BuildingGroup = -1;
        auto& m = b.units[kMcv];
        m.unitGroup = 6;
        m.ownerHouse = 0xff;
        m.hitPoints = 800;
        m.speed = 0xc000;
        m.speedType = 1;
        m.primaryWeapon = m.secondaryWeapon = -1;
        m.specialBehavior = behaviour::kMcv;
        m.prereq1BuildingGroup = m.prereq2BuildingGroup = -1;

        b.buildingCount = 5;
        auto bld = [&](int i, int group, int beh, std::uint32_t all, std::uint32_t solid, int power, std::uint32_t cost,
                       std::uint32_t speed, int art) -> formats::BuildingTemplate& {
            auto& t = b.buildings[i];
            t.hitPoints = 1000;
            t.ownerHouse = 0xff;
            t.buildingGroup = static_cast<std::uint8_t>(group);
            t.specialBehavior = static_cast<std::uint8_t>(beh);
            t.tilesOccupiedAll = all;
            t.tilesOccupiedSolid = solid;
            t.powerConsumption = power;
            t.costBuild = cost;
            t.buildSpeedBuild = speed;
            t.artHeight = static_cast<std::uint8_t>(art);
            t.artWidth = 96;
            t.primaryWeapon = t.secondaryWeapon = -1;
            t.prereq1BuildingGroup = kGrpYard;
            t.prereq1OwnerHouse = 0xff;
            t.prereq2BuildingGroup = -1;
            t.flags = building_flags::kSelectable;
            return t;
        };
        bld(kYard, kGrpYard, building_behaviour::kConstructionYard, 0x777, 0x77, -20, 2000, 0, 96).techLevelBuild = 9;
        b.buildings[kYard].prereq1BuildingGroup = -1;
        bld(kWind, kGrpWind, 0, 0x33, 0x33, -200, 300, 2304, 64);
        auto& r = bld(kRefin, kGrpRefin, building_behaviour::kRefinery, 0x777, 0x36, 75, 1500, 2304, 96);
        r.exitPoint1X = 2;
        r.exitPoint1Y = 1;
        auto& f = bld(kHeavy, kGrpHeavy, building_behaviour::kHeavyFactory, 0x777, 0x77, 100, 1000, 2304, 96);
        f.exitPoint1X = 1;
        f.exitPoint1Y = 2;
        f.exitPoint2X = 1;
        f.exitPoint2Y = 3;
        bld(kSlab, kGrpSlab, building_behaviour::kConcrete, 0x1, 0x33, 0, 20, 2304, 32);
    }
};

int countUnits(const Side& s, int type) {
    int n = 0;
    for (int i = s.firstUnit; i != -1; i = s.nextObject(i)) n += s.units[i].type == type;
    return n;
}

// Harvesting takes one spice level per load step and rewrites the cell (map-and-spawn §1.6).
void testHarvestCell() {
    EcoFixture fx;
    auto w = fx.world(16, 16);
    Cell& c = w->cell(5, 5);
    c.flags |= 0x400000;  // thick spice (level 4)
    c.tile = 0x2ed;
    const int hi = w->addUnit(0, kHarv, 5, 5, 5, 5);
    Unit& h = w->sides()[0].units[hi];
    CHECK(h.state == UnitState::Harvesting);
    const int delay = static_cast<int>(w->vars().harvestLoadSpiceDelay);
    w->tick();
    CHECK(c.spice() == 3 && h.byte29 == 1 && h.animDelay == delay);
    for (int k = 0; k < delay + 1; ++k) w->tick();
    CHECK(c.spice() == 2 && h.byte29 == 2);
    for (int k = 0; k < delay + 1; ++k) w->tick();
    CHECK(c.spice() == 1 && h.byte29 == 3);
    for (int k = 0; k < delay + 1; ++k) w->tick();
    CHECK(c.spice() == 0 && h.byte29 == 4);
    const std::uint16_t sand[] = {48, 49, 50, 51, 68, 69, 70, 71};
    CHECK(std::find(std::begin(sand), std::end(sand), c.tile) != std::end(sand));
    for (int k = 0; k < delay + 1; ++k) w->tick();
    // No spice left anywhere and no refinery: loaded harvester goes for a refinery, finds none, idles.
    CHECK(h.byte29 == 4 && (h.state == UnitState::MovingToRefinery || h.state == UnitState::Idle));
    // Levels 6/7 drop straight to 2 (quirk).
    Cell& c2 = w->cell(9, 9);
    c2.flags |= 0x700000;
    const int h2 = w->addUnit(0, kHarv, 9, 9, 9, 9);
    w->tick();
    CHECK(c2.spice() == 2 && w->sides()[0].units[h2].byte29 == 1);
}

// Original behaviour (UnitAdjustState 0x49deb0): a harvester in EnteringRefinery / UnloadingSpice refuses
// a player move order (states 14/15 accept only 15/16/17); the order is simply dropped, the dock stays
// occupied and the load is kept until the unload finishes. LeavingRefinery accepts only state 11 (and only at frame 0).
void testHarvesterRefusesOrdersWhileDocked() {
    EcoFixture fx;
    auto w = fx.world(24, 24);
    Side& s = w->sides()[0];
    w->addBuilding(0, kRefin, 10, 10, true, true);
    const int hi = w->addUnit(0, kHarv, 12, 15, 12, 15);
    Unit& h = s.units[hi];
    h.byte29 = 7;
    w->unitAdjustState(h, UnitState::MovingToRefinery);
    bool unloading = false;
    for (int t = 0; t < 4000 && !unloading; ++t) {
        w->tick();
        unloading = h.state == UnitState::UnloadingSpice;
    }
    CHECK(unloading);
    for (int k = 0; k < 200 && h.byte29 == 7; ++k) w->tick();
    const int load = h.byte29;
    CHECK(load < 7 && load > 0);
    w->orderMove(0, hi, 3, 3);
    w->tick();
    CHECK(h.state == UnitState::UnloadingSpice || h.state == UnitState::EnteringRefinery);
    CHECK(h.byte29 <= load && h.blockFromX == 12 && h.blockFromY == 11);
    CHECK(!w->unitAdjustState(h, UnitState::Moving));
}

// Docking and unloading: each blob adds harvestBlobValue spice to the spice drip, paid out at
// max(10, (|spiceDrip| + |cashDrip|) / 16) per tick; credits = cash + spice.
void testUnloadCredits() {
    EcoFixture fx;
    auto w = fx.world(24, 24);
    Side& s = w->sides()[0];
    s.cash = 1000;
    const int ri = w->addBuilding(0, kRefin, 10, 10, true, true);
    CHECK(ri >= 0);
    const int hi = w->addUnit(0, kHarv, 12, 15, 12, 15);
    Unit& h = s.units[hi];
    CHECK(h.refineryIndex == ri);  // GetRefineryIndex at ModelAddUnit
    h.byte29 = 7;
    w->unitAdjustState(h, UnitState::MovingToRefinery);
    bool sawDock = false, checkedDrip = false;
    int t = 0;
    for (; t < 4000; ++t) {
        w->tick();
        if (h.state == UnitState::UnloadingSpice) {
            sawDock = true;
            CHECK(h.blockFromX == 12 && h.blockFromY == 11 && h.facing == 12);  // refinery (10,10) + exit point (2,1)
        }
        if (!checkedDrip && s.spiceHarvested == 100) {
            checkedDrip = true;
            CHECK(s.spice == 10 && s.spiceDrip == 90);  // first payout step of the first blob
        }
        if (h.state == UnitState::LeavingRefinery || h.state == UnitState::MovingToHarvest) break;
    }
    CHECK(sawDock && checkedDrip);
    CHECK(h.byte29 == 0);
    for (int k = 0; k < 200; ++k) w->tick();
    CHECK(s.spiceHarvested == 700);
    CHECK(s.maxStorage == 2000);
    CHECK(w->credits(0) == 1700 && s.spiceDrip == 0 && s.cash == 1000 && s.spice == 700);
    std::printf("economy: harvester unloaded 7 blobs in %d ticks, credits 1000 -> %d\n", t, w->credits(0));
}

// Storage cap: spice above MaxStorage is lost.
void testStorageCap() {
    EcoFixture fx;
    auto w = fx.world(24, 24);
    Side& s = w->sides()[0];
    w->addBuilding(0, kRefin, 10, 10, true, true);
    w->addSpice(0, 2600);
    for (int k = 0; k < 400; ++k) w->tick();
    CHECK(s.maxStorage == 2000 && s.spice == 2000 && s.spiceDrip == 0);
}

// Spend uses spice first, the change goes through the drips.
void testSpendAndDrip() {
    EcoFixture fx;
    auto w = fx.world(8, 8);
    Side& s = w->sides()[0];
    s.cash = 500;
    s.spice = 300;
    CHECK(!w->spend(0, 801));
    CHECK(w->spend(0, 200) && s.spiceDrip == -200 && s.cashDrip == 0);
    CHECK(w->spend(0, 400) && s.spiceDrip == -300 && s.cashDrip == -300);  // 100 spice left, 300 from cash
    for (int k = 0; k < 100; ++k) w->tick();
    CHECK(s.spice == 0 && s.cash == 200 && s.cashDrip == 0 && s.spiceDrip == 0);
}

// Power: producers scaled by health (+200 base when any), consumers (+200).
void testPowerBalance() {
    EcoFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    CHECK(w->economy(0).powerPercentAfter(-200) == 200);  // first generator also activates the base allowance
    CHECK(w->economy(0).powerPercentAfter(100) == 0);
    w->addBuilding(0, kYard, 2, 2, true);    // produces 20
    w->addBuilding(0, kHeavy, 10, 2, true);  // consumes 100
    w->tick();
    CHECK(s.powerOutput == 220 && s.powerDemand == 300 && s.powerPercent == 73);
    CHECK(w->economy(0).powerPercentAfter(-200) == 140);  // matches the Wind Trap placed below
    CHECK(w->economy(0).powerPercentAfter(100) == 55);
    CHECK(w->economy(0).powerPercentAfter(0) == s.powerPercent);
    const int wi = w->addBuilding(0, kWind, 6, 8, true);  // produces 200
    w->tick();
    CHECK(s.powerOutput == 420 && s.powerPercent == 140);
    s.buildings[wi].health = 500;  // half health: half output
    w->tick();
    CHECK(s.powerOutput == 320 && s.powerPercent == 106);
    // Low power halves the build speed (73 %: >> 1).
    s.buildings[wi].health = 0;
    w->tick();
    CHECK(s.powerPercent == 73 && w->buildingBuildSpeedPercent(0) == 50);
    s.buildings[wi].health = 1000;
    w->tick();
    CHECK(w->buildingBuildSpeedPercent(0) == 100);
    w->difficulty = 0;  // easy: the local player builds at 125 % and pays 75 %
    CHECK(w->buildingBuildSpeedPercent(0) == 125 && w->buildingCost(kWind, 0, 0) == 225 && w->buildingCost(kWind, 0, 1) == 300);
}

// Make a factory primary by clicking it while selected (both mouse schemes share World::orderPrimaryClick, the queued
// SetPrimary order 0x20): the next unit leaves the primary one. A plain first click or a lone factory does nothing.
void testPrimaryClick() {
    EcoFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 9000;
    w->addBuilding(0, kYard, 2, 2, true);
    w->addBuilding(0, kWind, 6, 2, true);
    const int f1 = w->addBuilding(0, kHeavy, 10, 10, true);
    CHECK(!w->orderPrimaryClick(0, 10, 10));  // a single factory: nothing to make primary
    const int f2 = w->addBuilding(0, kHeavy, 18, 10, true);
    w->tick();
    CHECK(!w->orderPrimaryClick(0, 18, 10));  // not selected yet: the click only selects
    s.buildings[f2].selected = true;
    CHECK(!w->orderPrimaryClick(0, 25, 25));  // empty ground
    CHECK(!w->orderPrimaryClick(1, 18, 10));  // another side's building
    CHECK(w->orderPrimaryClick(0, 18, 10));
    w->tick();
    CHECK((s.buildings[f2].flags & building_flags::kPrimary) && !(s.buildings[f1].flags & building_flags::kPrimary));
    CHECK(!w->orderPrimaryClick(0, 18, 10));  // already primary
    CHECK(w->orderBuildUnit(0, kTank));
    for (int k = 0; k < 40 && countUnits(s, kTank) == 0; ++k) w->tick();
    CHECK(countUnits(s, kTank) == 1);
    for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
        if (s.units[i].type == kTank) CHECK(s.units[i].blockFromX == 19);  // factory 2 (18,10) + exit point 1 (1,2)
}

void testUpgradeUnlocks() {
    EcoFixture fx;
    auto& t = fx.templates->bin;
    t.units[kTank].prereq1UpgradesNeeded = 1;
    t.units[kHarv].prereq1UpgradesNeeded = 2;
    t.buildings[kWind].prereq2BuildingGroup = kGrpHeavy;
    t.buildings[kWind].prereq2OwnerHouse = 1;
    t.buildings[kWind].prereq2UpgradesNeeded = 1;
    auto w = fx.world(32, 32, kBuildRock);
    w->addBuilding(0, kYard, 2, 2, true);
    w->addBuilding(0, kHeavy, 10, 10, true);
    const auto hash = worldSyncHash(*w);
    CHECK(w->buildingUnlocks(0, kHeavy).units.empty());  // a second factory does not grant its upgrade
    const auto first = w->upgradeUnlocks(0, kGrpHeavy);
    CHECK(first.units == std::vector<int>{kTank});
    CHECK(first.buildings == std::vector<int>{kWind});
    CHECK(worldSyncHash(*w) == hash);
    ++w->sides()[0].upgrades[kGrpHeavy];
    w->updateIcons(0);
    const auto second = w->upgradeUnlocks(0, kGrpHeavy);
    CHECK(second.units == std::vector<int>{kHarv});
    CHECK(second.buildings.empty());
}

// A unit is paid for progressively and leaves the factory at exit point 1 towards exit point 2.
void testUnitProduction() {
    EcoFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 5000;
    w->addBuilding(0, kYard, 2, 2, true);
    w->addBuilding(0, kWind, 6, 2, true);
    const auto hashBeforeHover = worldSyncHash(*w);
    const auto preview = w->buildingUnlocks(0, kHeavy);
    CHECK(std::find(preview.units.begin(), preview.units.end(), kTank) != preview.units.end());
    CHECK(worldSyncHash(*w) == hashBeforeHover);
    const int fi = w->addBuilding(0, kHeavy, 10, 10, true);
    const auto opts = w->buildableUnits(0);
    CHECK(std::any_of(opts.begin(), opts.end(), [](const BuildOption& o) { return o.type == kTank && o.cost == 700; }));
    CHECK(w->orderBuildUnit(0, kTank));
    CHECK(!w->orderBuildUnit(0, kMcv));  // not on the sidebar
    w->tick();
    QueueState q = w->unitQueueFor(0, kTank);
    CHECK(q.active && q.progress == 1000 && q.paid == 30);  // trunc(1000/23040 * 700)
    CHECK(s.buildings[fi].flags & building_flags::kAnimPermanent);
    // A second unit of the same factory group is refused while the first is being built.
    w->orderBuildUnit(0, kHarv);
    w->tick();
    CHECK(!w->unitQueueFor(0, kHarv).active);
    int paidMid = 0, ticks = 2;
    while (countUnits(s, kTank) == 0 && ticks < 100) {
        w->tick();
        ++ticks;
        if (ticks == 12) paidMid = w->unitQueueFor(0, kTank).paid;
    }
    CHECK(paidMid > 300 && paidMid < 400);  // ~ half way
    CHECK(countUnits(s, kTank) == 1 && ticks == 24);  // 0x5a00 / 1000 = 23.04 steps
    for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
        if (s.units[i].type == kTank) {
            const Unit& u = s.units[i];
            CHECK(u.blockFromX == 11 && u.blockFromY == 12);  // factory (10,10) + exit point 1 (1,2)
            CHECK(u.targetX == 11 && u.targetY == 13 && u.state == UnitState::LeavingBuilding);
        }
    CHECK(!(s.buildings[fi].flags & building_flags::kAnimPermanent));
    CHECK(!w->unitQueueFor(0, kTank).active);
    for (int k = 0; k < 100; ++k) w->tick();
    CHECK(w->credits(0) == 5000 - 700);
    // Pause, resume and cancel with refund of the progress share.
    CHECK(w->orderBuildUnit(0, kTank));
    for (int k = 0; k < 6; ++k) w->tick();
    q = w->unitQueueFor(0, kTank);
    const int paid = q.paid, progress = q.progress;
    w->orderCancelUnit(0, kTank);  // first: on hold
    for (int k = 0; k < 5; ++k) w->tick();
    q = w->unitQueueFor(0, kTank);
    CHECK(q.onHold && q.paid == paid && q.progress == progress);
    w->orderCancelUnit(0, kTank);  // second: cancel, refund progress * cost / 0x5a00
    for (int k = 0; k < 100; ++k) w->tick();
    CHECK(!w->unitQueueFor(0, kTank).active);
    CHECK(w->credits(0) == 4300 - paid + progress * 700 / 0x5a00);
}

// Placement rules: free, buildable, within 2 tiles of an own building or own concrete, not row 0.
void testBuildingPlacement() {
    EcoFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    for (int y = 0; y < 32; ++y)
        for (int x = 10; x < 32; ++x) w->cell(x, y).flags = kDunes;  // sand: not buildable
    Side& s = w->sides()[0];
    s.cash = 5000;
    w->addBuilding(0, kYard, 5, 5, false, true);  // occupies 5..7 x 5..7 (no concrete)
    CHECK(w->canPlaceBuilding(0, kWind, 8, 5));     // adjacent rock
    CHECK(!w->canPlaceBuilding(0, kWind, 2, 15));   // too far from the base
    CHECK(!w->canPlaceBuilding(0, kWind, 9, 5));    // second column on sand
    CHECK(!w->canPlaceBuilding(0, kWind, 6, 6));    // on the yard
    CHECK(w->canPlaceBuilding(0, kWind, 3, 3));     // diagonal, 1 tile gap
    CHECK(!w->canPlaceBuilding(1, kWind, 8, 5));    // another side's base does not count
    std::array<bool, 16> tiles{};
    CHECK(!w->canPlaceBuilding(0, kWind, 9, 5, &tiles) && tiles[0] && !tiles[1] && tiles[4] && !tiles[5]);
    w->addUnit(0, kTank, 8, 6, 8, 6);  // a unit in the footprint blocks it
    CHECK(!w->canPlaceBuilding(0, kWind, 8, 5));
    CHECK(w->canPlaceBuilding(0, kWind, 3, 8));
    // Concrete only needs one placeable tile.
    CHECK(w->canPlaceBuilding(0, kSlab, 8, 3));
    // Produce and place a wind trap.
    CHECK(!w->orderPlaceBuilding(0, kWind, 3, 8));  // nothing ready
    {
        const auto opts = w->buildableBuildings(0);  // one vector: begin/end of two temporaries was UB
        CHECK(std::any_of(opts.begin(), opts.end(), [](const BuildOption& o) { return o.type == kWind; }));
    }
    CHECK(w->orderBuildBuilding(0, kWind));
    int t = 0;
    while (!w->buildingQueue(0).ready && t < 100) {
        w->tick();
        ++t;
    }
    CHECK(w->buildingQueue(0).ready && w->buildingQueue(0).paid == 300);
    CHECK(!w->orderPlaceBuilding(0, kWind, 2, 15));
    CHECK(w->orderPlaceBuilding(0, kWind, 3, 8));
    w->tick();
    int sd = 0, bi = 0;
    const Building* b = w->buildingAt(3, 8, sd, bi);
    CHECK(b && b->type == kWind && sd == 0 && !w->buildingQueue(0).active);
    CHECK(!(w->cell(3, 8).flags & 0x8000) && (w->cell(4, 9).flags & 0x10));
}

// Build plans (not original; game/build_plans.cpp): a single plan places the building in production
// by itself when it is ready; a blocked plan waits; a line of repeat plans is built one after another;
// a cancel drops the plans; a save round trip mid-line is identical; multiplayer needs the lobby rule.
void testBuildPlans() {
    EcoFixture fx;
    auto base = [&]() {
        auto w = fx.world(32, 32, kBuildRock);
        w->sides()[0].cash = 5000;
        w->addBuilding(0, kYard, 5, 5, false, true);
        return w;
    };
    auto readyIn = [](World& w, int limit) {
        for (int t = 0; t < limit; ++t) {
            if (w.buildingQueue(0).ready) return true;
            w.tick();
        }
        return w.buildingQueue(0).ready;
    };
    {  // single plan
        auto w = base();
        CHECK(w->orderBuildBuilding(0, kWind));
        for (int k = 0; k < 5; ++k) w->tick();
        CHECK(w->buildingQueue(0).active && !w->buildingQueue(0).ready);
        CHECK(w->orderBuildPlan(0, kWind, 3, 8, false, false));
        w->tick();
        CHECK(w->buildPlans().size() == 1);
        int sd = 0, bi = 0;
        for (int k = 0; k < 200 && !w->buildingAt(3, 8, sd, bi); ++k) w->tick();
        const Building* b = w->buildingAt(3, 8, sd, bi);
        CHECK(b && b->type == kWind && !w->buildingQueue(0).active && w->buildPlans().empty());
    }
    {  // a blocked plan waits (the building stays ready) until the cell is free
        auto w = base();
        const int blocker = w->addUnit(0, kTank, 4, 9, 4, 9);
        CHECK(w->orderBuildBuilding(0, kWind));
        w->tick();
        CHECK(w->orderBuildPlan(0, kWind, 3, 8, false, false));
        CHECK(readyIn(*w, 200));
        for (int k = 0; k < 20; ++k) w->tick();
        CHECK(w->buildingQueue(0).ready && w->buildPlans().size() == 1);
        w->unit(0, blocker)->posX = 20 * 32 * 65536;  // (moved away by hand: the cell flags follow below)
        w->cell(4, 9).flags &= ~cell_flags::kAnyUnit;
        w->tick();
        int sd = 0, bi = 0;
        CHECK(w->buildingAt(3, 8, sd, bi) && w->buildPlans().empty());
    }
    {  // a line: three plans built one after another; then a cancel drops what is left
        auto w = base();
        CHECK(w->orderBuildPlan(0, kWind, 8, 5, true, true));
        CHECK(w->orderBuildPlan(0, kWind, 3, 3, true, true));
        CHECK(w->orderBuildPlan(0, kWind, 3, 8, true, true));
        w->tick();
        CHECK(w->buildPlans().size() == 3 && w->buildingQueue(0).active);  // the idle yard started it
        int placed = 0;
        for (int k = 0; k < 1200 && placed < 3; ++k) {
            w->tick();
            placed = 0;
            int sd = 0, bi = 0;
            for (auto [x, y] : {std::pair{8, 5}, {3, 3}, {3, 8}})
                if (const Building* b = w->buildingAt(x, y, sd, bi); b && b->type == kWind) ++placed;
        }
        std::printf("build plans: a line of 3 wind traps placed: %d%s", placed, "\n");
        CHECK(placed == 3 && w->buildPlans().empty() && !w->buildingQueue(0).active);
        CHECK(w->orderBuildPlan(0, kWind, 3, 12, true, true));
        w->tick();
        CHECK(w->buildingQueue(0).active);
        w->orderCancelBuilding(0, kWind);  // on hold
        w->tick();
        w->orderCancelBuilding(0, kWind);  // cancelled: the plans go too
        w->tick();
        w->tick();
        CHECK(w->buildPlans().empty() && !w->buildingQueue(0).active);
    }
    {  // a line growing away from the base (wall drag): a segment too far at first waits for its neighbour
        auto w = base();
        CHECK(!w->canPlaceBuilding(0, kWind, 10, 5) && w->canPlaceBuilding(0, kWind, 8, 5));
        CHECK(w->orderBuildPlan(0, kWind, 10, 5, true, true));  // listed first, placeable only later
        CHECK(w->orderBuildPlan(0, kWind, 8, 5, true, true));
        int sd = 0, bi = 0;
        int firstAt = -1, secondAt = -1;
        for (int k = 0; k < 900 && secondAt < 0; ++k) {
            w->tick();
            if (firstAt < 0 && w->buildingAt(8, 5, sd, bi)) firstAt = k;
            if (secondAt < 0 && w->buildingAt(10, 5, sd, bi)) secondAt = k;
        }
        std::printf("build plans: outward line, near segment at tick %d, far one at %d%s", firstAt, secondAt, "\n");
        CHECK(firstAt > 0 && secondAt > firstAt && w->buildPlans().empty());
    }
    {  // a single plan belongs to its job: a cancel drops it; without money an idle yard waits instead of holding
        auto w = base();
        CHECK(w->orderBuildBuilding(0, kWind));
        w->tick();
        CHECK(w->orderBuildPlan(0, kWind, 3, 8, false, false));
        w->tick();
        CHECK(w->buildPlans().size() == 1);
        w->orderCancelBuilding(0, kWind);
        w->tick();
        w->orderCancelBuilding(0, kWind);
        w->tick();
        CHECK(w->buildPlans().empty() && !w->buildingQueue(0).active);
        // no single plan without a job of that type
        w->orderBuildPlan(0, kWind, 3, 8, false, false);
        w->tick();
        CHECK(w->buildPlans().empty());
        w->sides()[0].cash = 0;
        w->sides()[0].spice = 0;
        w->orderBuildPlan(0, kWind, 3, 8, true, true);
        for (int k = 0; k < 5; ++k) w->tick();
        CHECK(w->buildPlans().size() == 1 && !w->buildingQueue(0).active);
        w->sides()[0].cash = 1000;
        w->tick();
        CHECK(w->buildingQueue(0).active && !w->buildingQueue(0).onHold);
    }
    // A save round trip in the middle of a line.
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 2) {
            w.orderBuildPlan(0, kWind, 8, 5, true, true);
            w.orderBuildPlan(0, kWind, 3, 3, true, true);
            w.orderBuildPlan(0, kWind, 3, 8, true, true);
        }
    };
    const RoundTripReport r = saveRoundTrip(base, 120, 900, orders, 50);
    std::printf("save round trip build plans: %s%s", r.ok ? "identical" : r.error.c_str(), "\n");
    CHECK(r.ok);
    // Multiplayer: only with the lobby rule.
    for (std::uint32_t rules : {0u, mp_rules::kBuildPlans}) {
        auto w = base();
        w->setHumanSides(0b011);
        w->setMpRules(rules);
        w->orderBuildPlan(0, kWind, 3, 8, true, true);
        w->tick();
        CHECK(w->buildPlans().size() == (rules ? 1u : 0u));
    }
}

// Selling refunds half the cost when the building leaves the map; a refinery's refund
// excludes the free harvester.
void testSellAndRepair() {
    EcoFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    w->addBuilding(0, kYard, 2, 2, true);
    const int wi = w->addBuilding(0, kWind, 8, 2, true);
    const int ri = w->addBuilding(0, kRefin, 8, 8, true, true);
    CHECK(w->orderSellBuilding(0, wi));
    for (int k = 0; k < 200; ++k) w->tick();
    CHECK(w->building(0, wi) == nullptr);
    CHECK(w->credits(0) == 150);
    w->orderSellBuilding(0, ri);
    for (int k = 0; k < 200; ++k) w->tick();
    CHECK(w->credits(0) == 150 + (1500 - 1200) / 2);
    // Repair: BuildingRepairValue hp per step for ((cost * value) >> 1) / maxHP credits, one
    // side per tick (gGameTicks & 7).
    s.cash = 1000;
    const int yi = s.firstBuilding;
    Building& y = s.buildings[yi];
    y.health = 900;
    CHECK(w->orderRepairBuilding(0, yi));
    for (int k = 0; k < 8 * 5; ++k) w->tick();
    CHECK(y.health == 900 + 5 * 12);
    for (int k = 0; k < 8 * 20; ++k) w->tick();
    CHECK(y.health == 1000 && !(y.flags & building_flags::kRepairing));
    for (int k = 0; k < 100; ++k) w->tick();
    CHECK(w->credits(0) == 1000 - 9 * 12);  // 9 steps of ((2000 * 12) >> 1) / 1000 = 12
}

// GetNextUnitOnTile walks the units of one tile from the list head (kNoIndex). The extended events (Check Tiles / Add Building
// destroying units) started with -1 instead, which read the pool's links[-1] - heap garbage: a random unit index, i.e. a random
// crash or wrong answer, mostly after a load (found by AddressSanitizer on Summers' Solstice S03V2). A stray index is now
// refused instead of read.
void testNextUnitOnTile() {
    EcoFixture fx;
    auto w = fx.world(24, 24, kBuildRock);
    const int a = w->addUnit(0, kHarv, 8, 8, 8, 8), b = w->addUnit(0, kHarv, 8, 8, 8, 8), c = w->addUnit(0, kHarv, 9, 8, 9, 8);
    CHECK(a >= 0 && b >= 0 && c >= 0);
    int index = kNoIndex, n = 0;
    while (Unit* u = WorldTestAccess::nextUnitOnTile(*w, 8, 8, 0, index)) {
        CHECK(u->index == a || u->index == b);
        ++n;
    }
    CHECK(n == 2);
    int stray = -1;
    CHECK(WorldTestAccess::nextUnitOnTile(*w, 8, 8, 0, stray) == nullptr);
    stray = 5000;
    CHECK(WorldTestAccess::nextUnitOnTile(*w, 8, 8, 0, stray) == nullptr);
}

// MCV deploy turns the MCV into the side's construction yard one tile up-left.
void testMcvDeploy() {
    EcoFixture fx;
    auto w = fx.world(24, 24, kBuildRock);
    Side& s = w->sides()[0];
    const int mi = w->addUnit(0, kMcv, 8, 8, 8, 8);
    CHECK(w->canDeployMcv(0, mi));
    CHECK(w->orderDeploy(0, mi));
    for (int k = 0; k < 100; ++k) w->tick();
    int sd = 0, bi = 0;
    const Building* b = w->buildingAt(7, 7, sd, bi);
    CHECK(b && b->type == kYard && b->tileX == 7 && b->tileY == 7);
    CHECK(countUnits(s, kMcv) == 0);
    CHECK(!w->buildableBuildings(0).empty());  // the yard enables the sidebar
    // Not on sand.
    for (int x = 0; x < 24; ++x) w->cell(x, 18).flags = kDunes;
    const int m2 = w->addUnit(0, kMcv, 4, 18, 4, 18);
    CHECK(!w->canDeployMcv(0, m2) && !w->orderDeploy(0, m2));
}

// A selected Devastator deploys anywhere (self-destruct, state 31); a thumper only on sand; plain units never.
void testDeployRules() {
    EcoFixture fx;
    fx.templates->bin.units[kTrike].specialBehavior = behaviour::kDevastator;
    auto w = fx.world(16, 16, kDunes);
    Side& s = w->sides()[0];
    const int di = w->addUnit(0, kTrike, 5, 5, 5, 5);
    const int ti = w->addUnit(0, kTank, 9, 9, 9, 9);
    CHECK(w->canDeploy(0, di));          // on sand, where an MCV couldn't deploy
    CHECK(!w->canDeploy(0, ti));         // no special behaviour
    CHECK(w->orderDeploy(0, di));
    w->tick();
    CHECK(s.units[di].state == UnitState::Selfdestruct);
}

// A new refinery's free harvester arrives by carryall from the nearest map edge.
void testFreeHarvesterDelivery() {
    EcoFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    w->addBuilding(0, kRefin, 12, 12, true);
    CHECK(s.deliveries[0].active && s.deliveries[0].x == 14 && s.deliveries[0].y == 13);
    int t = 0, maxCarry = 0;
    while (countUnits(s, kHarv) == 0 && t < 2000) {
        w->tick();
        ++t;
        maxCarry = std::max(maxCarry, countUnits(s, kCarry));
    }
    CHECK(countUnits(s, kHarv) == 1 && maxCarry == 1);
    for (int k = 0; k < 2000 && countUnits(s, kCarry) != 0; ++k) w->tick();
    CHECK(countUnits(s, kCarry) == 0);  // the carryall left the map
    CHECK(!s.deliveries[0].active && s.carryallCount == 0 && s.carryallsAlive == 0);
    std::printf("economy: free harvester delivered after %d ticks\n", t);
}

// ---------------------------------------------------------------------------------------
// Starport and air strikes (re/notes/starport.md)

constexpr int kFrigateU = 7, kOrni = 8;  // unit types added by PortFixture
constexpr int kPort = 5, kGrpPort = 5;   // starport building

struct PortFixture : EcoFixture {
    PortFixture() {
        auto& b = templates->bin;
        b.groupIds[group_ids::kFrigate] = kFrigateU;
        b.groupIds[18] = kOrni;
        b.unitCount = 9;
        b.units[kTank].availableInStarport = 1;
        auto& trike = b.units[kTrike];
        trike.availableInStarport = 1;
        trike.ownerHouse = 0xff;
        trike.cost = 400;
        auto& fr = b.units[kFrigateU];
        fr.unitGroup = 7;
        fr.ownerHouse = 0xff;
        fr.hitPoints = 2000;
        fr.speed = 0x30000;
        fr.unitRotationSpeed = 1;
        fr.speedType = 3;
        fr.primaryWeapon = fr.secondaryWeapon = -1;
        fr.specialBehavior = behaviour::kFrigate;
        fr.prereq1BuildingGroup = fr.prereq2BuildingGroup = -1;
        auto& o = b.units[kOrni];
        o.unitGroup = 8;
        o.ownerHouse = 0xff;
        o.hitPoints = 200;
        o.speed = 0x60000;
        o.unitRotationSpeed = 1;
        o.speedType = 3;
        o.primaryWeapon = 3;
        o.secondaryWeapon = -1;
        o.specialBehavior = behaviour::kOrnithopter;
        o.prereq1BuildingGroup = o.prereq2BuildingGroup = -1;
        auto& wp = b.weapons[3];
        wp.projectileSpeed = 0x80000;
        wp.damage = 50;
        wp.range = 128;
        wp.hitExplosion = -1;
        wp.trailExplosion = -1;
        b.buildingCount = 6;
        auto& p = b.buildings[kPort];
        p.hitPoints = 1000;
        p.ownerHouse = 0xff;
        p.buildingGroup = kGrpPort;
        p.specialBehavior = building_behaviour::kStarport;
        p.tilesOccupiedAll = 0x777;
        p.tilesOccupiedSolid = 0x277;  // vanilla: bottom corners free (the units drive out there)
        p.artHeight = 96;
        p.artWidth = 96;
        p.primaryWeapon = p.secondaryWeapon = -1;
        p.prereq1BuildingGroup = p.prereq2BuildingGroup = -1;
        p.flags = building_flags::kSelectable;
    }
};

// Pick (pays now, max 5 per type / 6 per order, from the stock), unpick (refund), purchase:
// after starportFrigateDelay ticks a frigate flies from the nearest edge to the starport, drops
// the units one by one (every 8 ticks), and leaves; the starport takes orders again.
void testStarportPurchase() {
    PortFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 5000;
    w->addBuilding(0, kPort, 20, 6, true);
    WorldTestAccess::initStarport(*w, 0);
    CHECK(s.starportTypes[0] == kTank && s.starportTypes[1] == kTrike && s.starportTypes[2] == -1);
    s.starportPrice[kTank] = 600;
    s.starportStock[kTank] = 3;
    s.starportPrice[kTrike] = 300;
    s.starportStock[kTrike] = 2;
    s.starportPriceTimer = s.starportStockTimer = 100000;  // freeze the upkeep for the test
    CHECK(w->starportOpen(0) && !w->starportBusy(0));
    CHECK(!w->orderStarportPurchase(0));  // nothing picked
    CHECK(w->orderStarportPick(0, kTank) && w->orderStarportPick(0, kTank) && w->orderStarportPick(0, kTrike));
    w->tick();
    CHECK(s.starportOrdered[kTank] == 2 && s.starportStock[kTank] == 1 && s.starportOrdered[kTrike] == 1);
    CHECK(s.starportSpent == 1500 && w->starportPickedTotal(0) == 3);
    CHECK(w->orderStarportUnpick(0, kTrike));
    for (int k = 0; k < 3; ++k) w->orderStarportPick(0, kTank);  // only one left in stock
    w->tick();
    CHECK(s.starportOrdered[kTrike] == 0 && s.starportStock[kTrike] == 2);
    CHECK(s.starportOrdered[kTank] == 3 && s.starportStock[kTank] == 0 && s.starportSpent == 1800);
    const auto opts = w->starportUnits(0);
    CHECK(opts.size() == 8 && opts[0].ordered == 3 && !opts[0].available && opts[1].available && opts[1].price == 300);
    for (int k = 0; k < 200; ++k) w->tick();  // cash drip pays out
    CHECK(w->credits(0) == 5000 - 1800);
    CHECK(w->orderStarportPurchase(0));
    CHECK(!w->orderStarportPurchase(0));  // already pending
    w->tick();
    const std::uint32_t bought = w->gameTicks();
    CHECK(w->starportBusy(0) && w->starportPickedTotal(0) == 0);
    CHECK(s.deliveries[0].active && s.deliveries[0].type == 2 && s.deliveries[0].units[0] == kTank &&
          s.deliveries[0].units[2] == kTank && s.deliveries[0].units[3] == 0xff);
    CHECK(!w->orderStarportPick(0, kTrike));  // no picks while the frigate is on its way
    int firstTank = -1, maxFrigates = 0, frigateAt = -1;
    std::uint32_t t = 0;
    for (; t < 6000; ++t) {
        w->tick();
        const int fr = countUnits(s, kFrigateU);
        if (fr && frigateAt < 0) frigateAt = static_cast<int>(w->gameTicks() - bought);
        maxFrigates = std::max(maxFrigates, fr);
        if (firstTank < 0 && countUnits(s, kTank)) firstTank = static_cast<int>(w->gameTicks() - bought);
        if (countUnits(s, kTank) == 3 && fr == 0) break;
    }
    CHECK(countUnits(s, kTank) == 3 && maxFrigates == 1 && countUnits(s, kFrigateU) == 0);
    CHECK(frigateAt >= static_cast<int>(w->vars().starportFrigateDelay) - 8 && firstTank > frigateAt);
    CHECK(!w->starportBusy(0) && s.starportSpent == 0 && !s.deliveries[0].active);
    CHECK(w->orderStarportPick(0, kTrike));  // open again
    w->tick();
    CHECK(s.starportOrdered[kTrike] == 1);
    // Empty list slots (-1) read SpiceDrip (+0x24264, the int before +0x24268) into the picked
    // total: 6 empty slots x drip 1 = 6 blocks the next pick (orders run before the drip pays out).
    s.spiceDrip = 1;
    CHECK(w->orderStarportPick(0, kTrike));
    w->tick();
    CHECK(s.starportOrdered[kTrike] == 1);
    s.spiceDrip = 0;
    CHECK(w->orderStarportPick(0, kTrike));
    w->tick();
    CHECK(s.starportOrdered[kTrike] == 2);
    std::printf("starport: frigate after %d ticks, first unit after %d, done after %u\n", frigateAt, firstTank,
                t);
}

void testStarportBlockedDelivery() {
    PortFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    auto& s = w->sides()[0];
    s.cash = 5000;
    w->addBuilding(0, kPort, 20, 6, true);
    WorldTestAccess::initStarport(*w, 0);
    CHECK(w->addUnit(0, kTrike, 21, 7, 21, 7, 0, 0) >= 0);  // frigate's unloading tile
    s.starportStock[kTank] = 2;
    CHECK(w->orderStarportPick(0, kTank) && w->orderStarportPick(0, kTank));
    w->tick();
    CHECK(w->orderStarportPurchase(0));
    w->tick();
    auto slots = s.freeList;
    s.freeList.clear();  // no slot for the frigate
    const auto due = s.deliveries[0].time;
    while (w->gameTicks() < due + 100) w->tick();
    CHECK(s.deliveries[0].active && !s.deliveries[0].started);
    s.deliveries[0].started = true;  // recover a pending order written by an older build
    s.freeList.push_back(slots.back());  // frigate can spawn, cargo still cannot
    slots.pop_back();
    for (int i = 0; i < 2500; ++i) w->tick();
    CHECK(countUnits(s, kFrigateU) == 1 && countUnits(s, kTank) == 0 && w->starportBusy(0));
    s.freeList.insert(s.freeList.end(), slots.begin(), slots.end());
    for (int i = 0; i < 6000 && w->starportBusy(0); ++i) w->tick();
    CHECK(countUnits(s, kTank) == 2 && !s.deliveries[0].active && !w->starportBusy(0));
}

// Starport upkeep: prices cost - var .. cost - 1 (var = cost * CostVariationPercent / 100),
// re-rolled every starportUpdateDelay/8 calls only while nothing is picked; stock grows to 5.
void testStarportPrices() {
    PortFixture fx;
    auto w = fx.world(24, 24, kBuildRock);
    Side& s = w->sides()[1];
    WorldTestAccess::initStarport(*w, 1);
    w->tick();
    for (int k = 0; k < 8; ++k) w->tick();  // every side's slot ran once
    const std::uint32_t tankCost = w->unitCost(kTank, 1), var = tankCost * 25 / 100;
    const int p0 = s.starportPrice[kTank];
    CHECK(p0 >= static_cast<int>(tankCost - var) && p0 < static_cast<int>(tankCost));
    CHECK(s.starportPrice[kTrike] >= 300 && s.starportPrice[kTrike] < 400);
    int changes = 0, prev = p0, maxStock = 0;
    for (int k = 0; k < 40000; ++k) {
        w->tick();
        if (s.starportPrice[kTank] != prev) ++changes;
        prev = s.starportPrice[kTank];
        CHECK(s.starportStock[kTank] <= 5);
        maxStock = std::max(maxStock, s.starportStock[kTank]);
    }
    CHECK(changes > 0 && maxStock > 0);
    // Frozen while something is picked.
    s.starportStock[kTrike] = std::max(1, s.starportStock[kTrike]);
    s.cash = 5000;
    w->orderStarportPick(1, kTrike);
    w->tick();
    const int frozen = s.starportPrice[kTank];
    for (int k = 0; k < 3000; ++k) w->tick();
    CHECK(s.starportPrice[kTank] == frozen);
    w->orderStarportCancel(1);
    w->tick();
    CHECK(s.starportOrdered[kTrike] == 0 && s.starportSpent == 0);
    std::printf("starport: tank price %d (cost %u), %d price changes in 40000 ticks, max stock %d\n", p0, tankCost,
                changes, maxStock);
}

// Losing the starport refunds the booked order and drops the frigate delivery.
void testStarportLost() {
    PortFixture fx;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 3000;
    const int pi = w->addBuilding(0, kPort, 10, 10, true);
    WorldTestAccess::initStarport(*w, 0);
    s.starportPrice[kTank] = 500;
    s.starportStock[kTank] = 2;
    s.starportPriceTimer = s.starportStockTimer = 100000;
    w->orderStarportPick(0, kTank);
    w->tick();
    w->orderStarportPurchase(0);
    w->tick();
    CHECK(s.deliveries[0].active && s.starportSpent == 500);
    w->destroyBuilding(s.buildings[pi], true);
    for (int k = 0; k < 400; ++k) w->tick();
    CHECK(!s.deliveries[0].active && !w->starportBusy(0) && s.starportSpent == 0 && !w->starportOpen(0));
    CHECK(w->credits(0) == 3000);
}

// Air strike: the ready queue slot is consumed, three ornithopters enter 4/7/10 tiles outside the
// edge nearest to the side's home view, fly to the target, fire their 12 shots and leave the map.
void testAirStrike() {
    PortFixture fx;
    auto w = fx.world(64, 64, kBuildRock);
    Side& s = w->sides()[1];
    w->addBuilding(1, kYard, 6, 30, true);  // home view: left edge is nearest
    s.unitQueue[3].type = kOrni;
    s.unitQueue[3].progress = kBuildDone;
    CHECK(!w->orderSpecialWeapon(1, behaviour::kDeathHand, 40, 30));
    CHECK(w->orderSpecialWeapon(1, behaviour::kOrnithopter, 40, 30));
    w->tick();
    CHECK(s.unitQueue[3].type == -1);
    std::vector<int> ornis;
    for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
        if (s.units[i].type == kOrni) ornis.push_back(i);
    CHECK(ornis.size() == 3);
    for (int i : ornis) {
        const Unit& o = s.units[i];
        CHECK(o.posZ == 0x3c0000 && (o.flags & 0x10840) == 0x10840 && o.targetX == 40 && o.targetY == 30);
        CHECK(o.posX < 0);  // west of the map
        CHECK(o.state == UnitState::Moving);
    }
    int shots = 0, t = 0, closest = 1 << 30;
    std::array<int, 3> ammo{12, 12, 12};
    for (; t < 4000; ++t) {
        w->tick();
        for (int k = 0; k < 3; ++k)
            if (const Unit* o = w->unit(1, ornis[k]); o && o->type == kOrni && o->byte29 < ammo[k]) {
                shots += ammo[k] - o->byte29;  // FlyUnit fires every 8th tick within 4 tiles
                ammo[k] = o->byte29;
            }
        for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
            if (s.units[i].type == kOrni) {
                const int dx = s.units[i].tileX() - 40, dy = s.units[i].tileY() - 30;
                closest = std::min(closest, dx * dx + dy * dy);
            }
        if (countUnits(s, kOrni) == 0) break;
    }
    CHECK(countUnits(s, kOrni) == 0);  // all left the map
    CHECK(shots == 36 && closest < 0x10);
    std::printf("air strike: ornithopters gone after %d ticks, %d shots\n", t, shots);
}

// AI BuyUnitsFromStarport: every 128 ticks an AI with a starport picks the units it wants (armed,
// price <= cost * factor) and sends the order.
void testAiStarport() {
    PortFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    Side& s = w->sides()[1];
    s.cash = 20000;
    w->addBuilding(1, kPort, 20, 20, true);
    WorldTestAccess::initStarport(*w, 1);
    AiState& a = w->ai(1);
    a.b(1) = 1;  // enabled
    a.b(4) = 1;  // BuyUnits
    a.set<float>(0xf68, 0.8f);
    a.set<std::uint32_t>(0x1074, 0);
    s.starportPrice[kTank] = 500;  // <= 700 * 0.8 (fewer than 4 unit icons: factor 1.2)
    s.starportStock[kTank] = 2;
    s.starportPrice[kTrike] = 300;
    s.starportStock[kTrike] = 0;
    s.starportPriceTimer = s.starportStockTimer = 100000;
    while ((w->gameTicks() & 0x7f) != 0x7f) w->tick();
    w->tick();  // AI buys (orders queued), ProcessOrder runs them in the same tick
    CHECK(w->starportBusy(1));
    w->tick();
    CHECK(s.deliveries[0].active && s.deliveries[0].type == 2 && s.deliveries[0].units[0] == kTank &&
          s.deliveries[0].units[1] == kTank && s.deliveries[0].units[2] == 0xff);
    for (int k = 0; k < 6000 && w->starportBusy(1); ++k) w->tick();
    CHECK(!w->starportBusy(1) && countUnits(s, kTank) == 2);
}

// The community patch's berserk rules (Mod__CAI__DoSetGoBerserk): Summers' Solstice "Razorback" - the Harkonnen
// ally starts with nothing and gets an MCV later; the original check sent it berserk at tick 3 and it sold the
// construction yard the moment it was deployed.
void testAiBerserkPatch() {
    auto berserkAfter = [](int mode, int practice, bool addUnit, bool addMcv, int ticks) {
        PortFixture fx;
        fx.templates->bin.groupIds[group_ids::kMcv] = kMcv;
        auto w = fx.world(40, 40, kBuildRock);
        w->sides()[1].cash = 20000;
        AiState& a = w->ai(1);
        a.b(1) = 1;
        a.b(3) = static_cast<std::uint8_t>(practice);
        a.b(0x19f5) = static_cast<std::uint8_t>(mode);
        for (int k = 0; k < 20; ++k) w->tick();
        if (addUnit) w->addUnit(1, kTank, 10, 10, 10, 10);
        if (addMcv) w->addUnit(1, kMcv, 12, 10, 12, 10);
        for (int k = 0; k < ticks; ++k) w->tick();
        return int(a.b(0x1e));
    };
    CHECK(berserkAfter(0, 1, false, false, 64) == 0);  // started with nothing: never berserk
    CHECK(berserkAfter(0, 1, true, false, 64) != 0);    // has built a unit, no conyard / factory: berserk (the original)
    CHECK(berserkAfter(0, 1, true, true, 64) == 0);     // ... but an MCV exists: not berserk
    CHECK(berserkAfter(0, 0, true, false, 64) == 0);    // not a practice AI: the original's rule
    CHECK(berserkAfter(1, 1, true, false, 64) == 0);    // AutoBerserkMode 1: never
    CHECK(berserkAfter(2, 0, true, false, 64) != 0);    // AutoBerserkMode 2: every AI
    {   // already berserk (Berserk event / earlier), then an MCV arrives: berserk turns off
        PortFixture fx;
        fx.templates->bin.groupIds[group_ids::kMcv] = kMcv;
        auto w = fx.world(40, 40, kBuildRock);
        w->sides()[1].cash = 20000;
        AiState& a = w->ai(1);
        a.b(1) = 1;
        a.b(3) = 1;
        a.b(0x1e) = 1;
        for (int k = 0; k < 20; ++k) w->tick();
        CHECK(a.b(0x1e) == 1);
        w->addUnit(1, kMcv, 12, 10, 12, 10);
        for (int k = 0; k < 16; ++k) w->tick();
        CHECK(a.b(0x1e) == 0);
    }
}

// Data-backed: on A1V1 the player builds a wind trap and a refinery; the free harvester is
// delivered and spice turns into credits.
void testRealEconomy() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR;
    const std::string mapPath = formats::findFileNoCase(data + "/Missions", "A1V1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_A1V1.MIS");
    const std::string varsPath = formats::findFileNoCase(data + "/bin", "VARS.BIN");
    if (mapPath.empty() || misPath.empty() || varsPath.empty()) {
        std::printf("(game data not found: skipping economy test)\n");
        return;
    }
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(data + "/bin", mis.tileAttributes + ".BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(data + "/bin", "TILEDATA.BIN"));
    auto templates = std::make_unique<formats::Templates>(
        formats::loadTemplates(formats::findFileNoCase(data + "/bin", "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(data + "/bin", "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(data + "/bin", "ARMOUR.BIN"));
    const auto vars = formats::loadVars(varsPath);
    CHECK(vars.harvestBlobValue == 100 && vars.harvestUnloadDelay == 60 && vars.harvesterDriveDistance == 64);
    World w(map, mis, tileAtr, tileData, {templates.get(), &speed, &armour, nullptr, nullptr, &vars}, 0);
    Side& me = w.sides()[0];
    CHECK(w.credits(0) == 2300);
    auto buildBeh = [&](int beh) {
        int type = -1;
        for (const auto& o : w.buildableBuildings(0)) {
            const auto& bt = templates->bin.buildings[o.type];
            if (bt.specialBehavior == beh && (beh != 0 || bt.powerConsumption < 0)) type = o.type;
        }
        if (type < 0 || !w.orderBuildBuilding(0, type)) return false;
        for (int k = 0; k < 5000 && !w.buildingQueue(0).ready; ++k) w.tick();
        const Building& yard = me.buildings[me.firstBuilding];
        for (int r = 1; r < 10; ++r)
            for (int dy = -r; dy <= r; ++dy)
                for (int dx = -r; dx <= r; ++dx)
                    if (w.orderPlaceBuilding(0, type, yard.tileX + dx, yard.tileY + dy)) {
                        w.tick();
                        return true;
                    }
        return false;
    };
    CHECK(buildBeh(0));
    CHECK(buildBeh(building_behaviour::kRefinery));
    CHECK(w.credits(0) == 2300 - 225 - 1500 || me.cashDrip != 0);
    int low = w.credits(0), trips = 0;
    UnitState prevState = UnitState::Dummy;
    for (int k = 0; k < 6000; ++k) {
        w.tick();
        low = std::min(low, w.credits(0));
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
            if (templates->bin.units[me.units[i].type].specialBehavior == behaviour::kHarvester) {
                if (me.units[i].state == UnitState::UnloadingSpice && prevState != UnitState::UnloadingSpice) ++trips;
                prevState = me.units[i].state;
            }
    }
    CHECK(trips >= 2 && me.spiceHarvested >= 1400 && w.credits(0) >= low + 1400);
    std::printf("economy: A1V1 refinery: %d unload trips, %d spice harvested, credits %d -> %d\n", trips,
                me.spiceHarvested, low, w.credits(0));
#endif
}

// Data-backed: ActivateAI 0x41b250 multiplies UnitBuildRate by 1.5 (truncated) for every active computer
// player on Hard, using the difficulty known when the World is built (campaign path); Easy/Normal keep the
// mission's value.
void testHardAiBuildRate() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR;
    const std::string mapPath = formats::findFileNoCase(data + "/Missions", "H5V1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_H5V1.MIS");
    const std::string varsPath = formats::findFileNoCase(data + "/bin", "VARS.BIN");
    if (mapPath.empty() || misPath.empty() || varsPath.empty()) {
        std::printf("(game data not found: skipping hard AI rate test)\n");
        return;
    }
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(data + "/bin", mis.tileAttributes + ".BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(data + "/bin", "TILEDATA.BIN"));
    auto templates = std::make_unique<formats::Templates>(
        formats::loadTemplates(formats::findFileNoCase(data + "/bin", "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(data + "/bin", "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(data + "/bin", "ARMOUR.BIN"));
    const auto vars = formats::loadVars(varsPath);
    int active = 0;
    for (int diff = 0; diff < 3; ++diff) {
        World w(map, mis, tileAtr, tileData, {templates.get(), &speed, &armour, nullptr, nullptr, &vars}, 0, -1, diff);
        CHECK(w.difficulty == diff);
        for (int s = 0; s < kMaxSides; ++s) {
            if (mis.aiSegments[std::size_t(s)][1] == 0) continue;
            std::uint32_t base;
            std::memcpy(&base, mis.aiSegments[std::size_t(s)].data() + 0x1d2c, 4);
            const std::uint32_t got = w.ai(s).get<std::uint32_t>(0x1d2c);
            CHECK(got == (diff == 2 ? static_cast<std::uint32_t>(static_cast<double>(base) * 1.5) : base));
            if (diff == 2) CHECK(got > base);
            ++active;
        }
    }
    CHECK(active >= 3);
#endif
}

}  // namespace


// ---------------------------------------------------------------------------------------
// Shroud (re/notes/shroud.md)

void testShroudReveal() {
    Fixture f;
    auto w = f.world(20, 20);
    // Fresh map: everything fully shrouded (0x11 = edge id 1, checker variant 1 as loaded).
    CHECK((w->cell(10, 10).shroud & 0xF) == 1);
    w->revealCircle(10, 10, 3);
    CHECK(w->cell(10, 10).shroud == 0);
    // Radius-3 mask: top row reveals x-1..x+1, the corners stay shrouded.
    CHECK(w->cell(9, 7).shroud == 0 && w->cell(10, 7).shroud == 0 && w->cell(11, 7).shroud == 0);
    CHECK((w->cell(12, 7).shroud & 0xF) != 0 && (w->cell(7, 7).shroud & 0xF) != 0);
    CHECK(w->cell(7, 10).shroud == 0 && w->cell(13, 10).shroud == 0 && (w->cell(6, 10).shroud & 0xF) != 0);
    // (10,6): only S, SW, SE clear -> mask 0x1f -> edge 3; variant ((6&1)*2 + (10&1)) = 0.
    CHECK(w->cell(10, 6).shroud == 0x03);
    // (7,7): only SE clear -> mask 0x7f -> edge 2; variant (7&1)*2 + (7&1) = 3.
    CHECK(w->cell(7, 7).shroud == 0x32);
    // Far away: still fully shrouded, its variant rewritten only inside the update box.
    CHECK(w->cell(0, 0).shroud == 0x11);
    // A shrouded cell whose 8 neighbours are all clear is cleared by the edge table (entry 0)
    // but keeps its checker variant in the high nibble (quirk: the byte is not 0).
    w->revealMap();
    w->cell(5, 15).shroud = 0x11;
    WorldTestAccess::updateShroud(*w, 4, 14, 7, 17);
    CHECK(w->cell(5, 15).shroud == 0x30);
    // Map borders count as shrouded: a shrouded corner next to clear cells.
    w->cell(0, 0).shroud = 0x11;
    WorldTestAccess::updateShroud(*w, 0, 0, 2, 2);
    CHECK(w->cell(0, 0).shroud == 0x0D);  // mask 0x2f (W/NW/SW/N/NE off-map) -> edge 13

#ifdef D2K_GAME_DATA_DIR
    // The built-in masks equal bin/CIRCLES.BIN.
    const std::string circ = formats::findFileNoCase(std::string(D2K_GAME_DATA_DIR) + "/bin", "CIRCLES.BIN");
    if (!circ.empty()) {
        const auto bytes = formats::readFile(circ);
        CHECK(bytes.size() == 680);
        Rules r = f.rules();
        r.circles = &bytes;
        for (int rad = 0; rad <= 7; ++rad) {
            World a(20, 20, f.rules(), 0), b(20, 20, r, 0);
            a.revealCircle(9, 9, rad);
            b.revealCircle(9, 9, rad);
            bool same = true;
            for (int y = 0; y < 20; ++y)
                for (int x = 0; x < 20; ++x) same = same && a.cell(x, y).shroud == b.cell(x, y).shroud;
            CHECK(same);
        }
    }
#endif
}

void testShroudUnitSight() {
    Fixture f;
    f.templates->bin.units[kTank].sightRadius = 2;
    auto w = f.world(24, 24);
    const int me = w->addUnit(0, kTank, 5, 5, 5, 5);
    const int enemy = w->addUnit(1, kTank, 18, 18, 18, 18);
    CHECK(me >= 0 && enemy >= 0);
    for (int t = 0; t < 8; ++t) w->tick();  // FUN_0044cff0 visits every unit once per 8 ticks
    CHECK(w->cell(5, 5).shroud == 0 && w->cell(7, 5).shroud == 0 && w->cell(5, 3).shroud == 0);
    CHECK((w->cell(8, 5).shroud & 0xF) != 0);
    CHECK((w->cell(18, 18).shroud & 0xF) == 1);  // enemy units reveal nothing
    // An allied side (diplomacy towards the player = 0) shares its sight.
    w->setDiplomacy(1, 0, 0);
    for (int t = 0; t < 8; ++t) w->tick();
    CHECK(w->cell(18, 18).shroud == 0);
}

// ---------------------------------------------------------------------------------------
// Mission events (re/notes/mission-events.md)

std::array<std::uint8_t, formats::kMisConditionSize> rawCondition(int type, int side, std::uint32_t val2, int arg2) {
    std::array<std::uint8_t, formats::kMisConditionSize> c{};
    std::memcpy(&c[0], &val2, 4);
    c[24] = static_cast<std::uint8_t>(side);
    c[25] = static_cast<std::uint8_t>(type);
    c[27] = static_cast<std::uint8_t>(arg2);
    return c;
}
std::array<std::uint8_t, formats::kMisEventSize> rawEvent(int type, int side, std::initializer_list<int> conds) {
    std::array<std::uint8_t, formats::kMisEventSize> e{};
    e[13] = static_cast<std::uint8_t>(type);
    e[15] = static_cast<std::uint8_t>(side);
    int n = 0;
    for (int c : conds) e[19 + n++] = static_cast<std::uint8_t>(c);
    e[12] = static_cast<std::uint8_t>(n);
    return e;
}

void testMissionTimerMessage() {
    Fixture f;
    auto w = f.world(16, 16);
    formats::MisFile mis;
    mis.timeLimit = -1;
    mis.conditions.push_back(rawCondition(3, 0, 5, 2));  // Timer: counter == 5
    auto ev = rawEvent(17, 0, {0});                      // Show Message 4711
    const std::uint32_t id = 4711;
    std::memcpy(&ev[47 + 21], &id, 4);
    mis.events.push_back(ev);
    WorldTestAccess::loadEvents(*w, mis);
    for (int t = 0; t < 4; ++t) w->tick();
    CHECK(w->messages().empty());
    w->tick();
    CHECK(w->messages().size() == 1 && w->messages()[0].textId == 4711 && w->messages()[0].tick == 5);
    bool chat = false;
    for (const auto& s : w->soundEvents()) chat = chat || (s.name && std::strcmp(s.name, "S_CHATMSG") == 0);
    CHECK(chat);
    w->tick();
    CHECK(w->messages().size() == 1);
    CHECK(w->gameEndState() == GameEnd::None);
    // Set Timer / countdown.
    formats::MisFile m2;
    m2.timeLimit = 100;
    WorldTestAccess::loadEvents(*w, m2);
    w->tick();
    CHECK(w->missionTimer() == 99);
}

void testMissionWinWhenEnemyDestroyed() {
    Fixture f;
    auto w = f.world(16, 16);
    w->addUnit(0, kTank, 2, 2, 2, 2);
    const int e = w->addUnit(1, kInfantry, 12, 12, 12, 12);
    WorldTestAccess::evaluateAllExists(*w);
    CHECK(w->unitsExist(1) && !w->buildingsExist(1));
    formats::MisFile mis;
    mis.timeLimit = -1;
    mis.conditions.push_back(rawCondition(5, 1, 0, 0));  // Base Destroyed (side 1)
    mis.conditions.push_back(rawCondition(6, 1, 0, 0));  // Units Destroyed (side 1)
    mis.conditions.push_back(rawCondition(6, 0, 0, 0));  // Units Destroyed (side 0)
    mis.events.push_back(rawEvent(10, 0, {0, 1}));       // Mission Win
    mis.events.push_back(rawEvent(11, 0, {2}));          // Mission Fail
    WorldTestAccess::loadEvents(*w, mis);
    for (int t = 0; t < 32; ++t) w->tick();
    CHECK(w->gameEndState() == GameEnd::None);
    w->destroyUnit(w->sides()[1].units[e]);
    int ticks = 0;
    while (w->gameEndState() == GameEnd::None && ticks < 200) {
        w->tick();
        ++ticks;
    }
    CHECK(w->gameEndState() == GameEnd::Won);
    std::printf("mission: won %d ticks after the last enemy died\n", ticks);
    bool won = false;
    for (const auto& s : w->soundEvents()) won = won || (s.house && s.name && std::strcmp(s.name, "MISSIONWON") == 0 && s.queue);
    CHECK(won);
}

void testSkirmishDefaultRules() {
    Fixture f;
    auto w = f.world(16, 16);
    w->skirmish = true;
    w->addUnit(0, kTank, 2, 2, 2, 2);
    const int e = w->addUnit(1, kTank, 12, 12, 12, 12);
    WorldTestAccess::evaluateAllExists(*w);
    for (int t = 0; t < 20; ++t) w->tick();
    CHECK(w->gameEndState() == GameEnd::None);
    w->destroyUnit(w->sides()[1].units[e]);
    for (int t = 0; t < 40 && w->gameEndState() == GameEnd::None; ++t) w->tick();
    CHECK(w->gameEndState() == GameEnd::Won && w->gameOver());
}

int phantomVehicleCells(const World& w);

// Skirmish start (Setup_SpawnMapObjects skirmish pass) on a real 4-player map.
void testSkirmishSpawn() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    const std::string mapPath = formats::findFileNoCase(data + "/maps", "4PLAY1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_SPAWN.MIS");
    const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
    if (mapPath.empty() || misPath.empty() || tpPath.empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const auto techPos = formats::loadTechPos(tpPath);
    CHECK(techPos.entries[1][2].unitGroup[2] == 6 && techPos.entries[1][2].dx == 1 && techPos.entries[1][2].dy == -2);
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    SkirmishSetup setup;
    setup.techPos = &techPos;
    setup.aiPlayers = 3;
    setup.techLevel = 3;
    setup.unitCount = 10;
    World w(map, mis, tileAtr, tileData, {templates.get(), &speed, &armour}, setup);
    CHECK(w.spawnLocations().size() == 8);
    CHECK(w.skirmish && !w.ai(0).enabled());
    int mcvs = 0, units = 0;
    for (int s = 0; s < 4; ++s) {
        CHECK(s == 0 || w.ai(s).enabled());
        const Side& S = w.sides()[s];
        for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
            ++units;
            if (w.unitTemplate(S.units[i]).specialBehavior == behaviour::kMcv) ++mcvs;
        }
    }
    CHECK(mcvs == 4);
    CHECK(units == 4 * 11);  // MCV + 10 TECHPOS units each (tech level 3 uses all 10 slots)
    CHECK(w.sides()[0].cash == 5000 && w.sides()[1].cash == 10500);
    std::printf("skirmish: 4PLAY1 with 3 AIs: %d units, houses %d %d %d %d\n", units, w.sides()[0].house,
                w.sides()[1].house, w.sides()[2].house, w.sides()[3].house);
    // Let the AIs play (the human side idles): they deploy their MCVs and build bases.
    for (int k = 0; k < 20000; ++k) w.tick();
    CHECK(phantomVehicleCells(w) == 0);
    for (int s = 1; s < 4; ++s) {
        const Side& S = w.sides()[s];
        int b = 0, u = 0;
        for (int i = S.firstBuilding; i != -1; i = S.nextObject(i)) ++b;
        for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) ++u;
        std::printf("  skirmish AI side %d after 20000 ticks: built %d buildings, %d units; now %d buildings, %d units\n", s,
                    S.buildingsBuilt, S.unitsBuilt, b, u);
    }
    std::printf("  skirmish end state %d, game over %d\n", static_cast<int>(w.gameEndState()), w.gameOver());
#endif
}

// Data-backed soak over the campaign missions: the AIs play 15000 ticks; counts starport
// purchases, frigate flights and ornithopter strikes per mission, and replays the busiest
// mission to check the game stays deterministic.
void testStarportSoak() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const int frigate = static_cast<std::uint8_t>(templates->bin.groupIds[group_ids::kFrigate]);
    const int orni = static_cast<std::uint8_t>(templates->bin.groupIds[18]);
    struct Result { int purchases = 0, frigates = 0, strikes = 0, delivered = 0; std::uint32_t hash = 0; };
    auto run = [&](const std::string& name, int player) {
        Result r;
        const auto map = formats::loadMap(formats::findFileNoCase(data + "/Missions", name + ".MAP"));
        const auto mis = formats::loadMis(formats::findFileNoCase(data + "/maps", "_" + name + ".MIS"));
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        World w(map, mis, tileAtr, tileData, {templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles}, player);
        std::array<bool, kMaxSides> busy{};
        std::array<int, kMaxSides> ornis{};
        bool sawFrigate = false;
        for (int k = 0; k < 15000; ++k) {
            w.tick();
            bool frigateNow = false;
            for (int s = 0; s < kMaxSides; ++s) {
                const Side& S = w.sides()[s];
                if (S.starportFrigateBusy && !busy[s]) ++r.purchases;
                busy[s] = S.starportFrigateBusy;
                int o = 0;
                for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
                    const Unit& u = S.units[i];
                    if (u.type == frigate) frigateNow = true;
                    if (u.type == orni && (u.flags & 0x10000)) ++o;
                    if (k % 100 == 0 && (u.flags & 0x40000) && S.deliveries[u.byte2E % 10].type == 2) ++r.delivered;
                }
                if (o > ornis[s]) ++r.strikes;
                ornis[s] = o;
            }
            if (frigateNow && !sawFrigate) ++r.frigates;
            sawFrigate = frigateNow;
        }
        CHECK(phantomVehicleCells(w) == 0);
        r.hash = static_cast<std::uint32_t>(w.rng().next());
        for (const auto& S : w.sides())
            for (int i = S.firstUnit; i != -1; i = S.nextObject(i))
                r.hash = r.hash * 31u + static_cast<std::uint32_t>(S.units[i].posX ^ S.units[i].posY ^ S.units[i].type);
        return r;
    };
    int total[3] = {0, 0, 0}, best = -1;
    std::string bestName;
    int bestPlayer = 0;
    Result bestResult;
    for (const char house : {'A', 'H', 'O'})
        for (int n = 1; n <= 9; ++n) {
            const std::string name = std::string(1, house) + std::to_string(n) + "V1";
            if (formats::findFileNoCase(data + "/Missions", name + ".MAP").empty() ||
                formats::findFileNoCase(data + "/maps", "_" + name + ".MIS").empty())
                continue;
            const int player = house == 'A' ? 0 : house == 'H' ? 1 : 2;
            const Result r = run(name, player);
            total[0] += r.purchases;
            total[1] += r.frigates;
            total[2] += r.strikes;
            if (r.purchases || r.strikes)
                std::printf("starport soak %s: %d purchases, %d frigate flights, %d air strikes\n", name.c_str(),
                            r.purchases, r.frigates, r.strikes);
            if (r.purchases + r.strikes > best) {
                best = r.purchases + r.strikes;
                bestName = name;
                bestPlayer = player;
                bestResult = r;
            }
        }
    if (best > 0) {
        const Result again = run(bestName, bestPlayer);
        CHECK(again.hash == bestResult.hash && again.purchases == bestResult.purchases && again.strikes == bestResult.strikes);
        std::printf("starport soak: replay of %s deterministic %s\n", bestName.c_str(), again.hash == bestResult.hash ? "yes" : "NO");
    }
    std::printf("starport soak: %d purchases, %d frigate flights, %d air strikes over the campaign (15000 ticks each)\n",
                total[0], total[1], total[2]);
#endif
}

// Vehicle occupancy bit (0x8) consistency: every marked cell is BlockFrom/BlockTo of a live
// ground vehicle. Returns the number of phantom cells.
int phantomVehicleCells(const World& w) {
    std::vector<std::uint8_t> claimed(static_cast<std::size_t>(w.width()) * w.height(), 0);
    for (const auto& S : w.sides())
        for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
            const Unit& u = S.units[i];
            const auto& t = w.unitTemplate(u);
            if (t.isInfantry) continue;
            for (const auto& p : {std::array<int, 2>{u.blockFromX, u.blockFromY}, std::array<int, 2>{u.blockToX, u.blockToY}})
                if (w.inBounds(p[0], p[1])) claimed[static_cast<std::size_t>(p[1]) * w.width() + p[0]] = 1;
        }
    int phantom = 0;
    for (int y = 0; y < w.height(); ++y)
        for (int x = 0; x < w.width(); ++x)
            if ((w.cell(x, y).flags & cell_flags::kVehicle) && !claimed[static_cast<std::size_t>(y) * w.width() + x]) ++phantom;
    return phantom;
}

// Issue #10: a reinforcement MCV (carryall drop, scripted state) must stop at its drop cell, obey orders and deploy
// where there is room; with no room, orderDeploy refuses with the original's CANTDEPLOY speech (the UI used to call
// orderDeploy only when canDeploy was true, so the click / D key were silent).
// Multiplayer-only units (Thumper, Grenadier, Stealth Raider, MP Sardaukar; issue #4): UpdateIcons 0x46c0b0 disables them
// only in the campaign (!NetworkGame && GameType != 1); the Thumper also needs gNetWorms. Prerequisites as ever.
void testMultiplayerOnlyUnits() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto& T = templates->bin;
    const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
    const std::string skMap = formats::findFileNoCase(data + "/maps", "4PLAY1.MAP"), skMis = formats::findFileNoCase(data + "/maps", "_SPAWN.MIS");
    const std::string cMap = formats::findFileNoCase(data + "/Missions", "H5V1.MAP"), cMis = formats::findFileNoCase(data + "/maps", "_H5V1.MIS");
    if (tpPath.empty() || skMap.empty() || skMis.empty() || cMap.empty() || cMis.empty()) return;
    const auto techPos = formats::loadTechPos(tpPath);
    std::vector<int> mpOnly;
    for (int t = 0; t < T.unitCount; ++t)
        if (T.units[t].multiplayerOnly) mpOnly.push_back(t);
    CHECK(mpOnly.size() == 4);  // Thumper, Grenadier, Stealth Raider, MP Sardaukar
    // Gives `side` every building its prerequisites ask for (an owner-house match, the upgrade levels), then reports
    // which of the MP-only units show up as sidebar icons (by unit group).
    auto probe = [&](World& w, int side) {
        Side& S = w.sides()[static_cast<std::size_t>(side)];
        S.techLevel = 9;
        int px = 6, py = 6;
        auto give = [&](int group, std::uint8_t houses, int upgrades) {
            if (group < 0) return;
            for (int t = 0; t < T.buildingCount; ++t) {
                if (T.buildings[t].buildingGroup != group || !(T.buildings[t].ownerHouse & houses)) continue;
                for (int tries = 0; tries < 400; ++tries, px += 5) {
                    if (px > w.width() - 8) px = 6, py += 5;
                    if (py > w.height() - 8) py = 6;
                    if (w.addBuilding(side, t, px, py, true, true) >= 0) break;
                }
                break;
            }
            S.upgrades[static_cast<std::size_t>(group)] = static_cast<std::uint8_t>(std::max<int>(S.upgrades[static_cast<std::size_t>(group)], upgrades));
        };
        for (int t : mpOnly) {
            give(T.units[t].prereq1BuildingGroup, T.units[t].prereq1OwnerHouse, T.units[t].prereq1UpgradesNeeded);
            give(T.units[t].prereq2BuildingGroup, 0xFF, 0);
        }
        w.updateIcons(side);
        std::vector<bool> has;
        for (int t : mpOnly) {
            bool h = false;
            for (int icon : S.unitIcons) h = h || T.units[icon].unitGroup == T.units[t].unitGroup;
            has.push_back(h);
        }
        return has;
    };
    auto skirmish = [&](int worms) {
        const auto map = formats::loadMap(skMap);
        const auto mis = formats::loadMis(skMis);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        SkirmishSetup setup;
        setup.techPos = &techPos;
        setup.playerHouse = 1;  // Harkonnen
        setup.aiPlayers = 1;
        setup.techLevel = 9;
        setup.worms = worms;
        World w(map, mis, tileAtr, tileData, rules, setup);
        return probe(w, 0);
    };
    const std::vector<bool> on = skirmish(1), noWorms = skirmish(0);
    int onCount = 0, noWormsCount = 0;
    for (std::size_t i = 0; i < mpOnly.size(); ++i) {
        onCount += on[i];
        noWormsCount += noWorms[i];
        const bool thumper = T.units[mpOnly[i]].specialBehavior == 14;
        CHECK(on[i]);                                    // skirmish: all four, as the original
        CHECK(noWorms[i] == !thumper);                   // worms off: only the Thumper goes
    }
    {  // The campaign keeps them disabled (the missions stay bit-exact).
        const auto map = formats::loadMap(cMap);
        const auto mis = formats::loadMis(cMis);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        World w(map, mis, tileAtr, tileData, rules, 1);
        const std::vector<bool> camp = probe(w, 1);
        for (std::size_t i = 0; i < mpOnly.size(); ++i) CHECK(!camp[i]);
    }
    std::printf("multiplayer-only units: skirmish %d of %zu buildable, worms off %d, campaign 0\n", onCount, mpOnly.size(), noWormsCount);
#endif
}

void testMcvReinforcementDeploys() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const std::string mapPath = formats::findFileNoCase(data + "/Missions", "A5V1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_A5V1.MIS");
    if (mapPath.empty() || misPath.empty()) return;
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    int mcvType = -1;
    for (int t = 0; t < 30; ++t)
        if (templates->bin.units[t].specialBehavior == behaviour::kMcv) mcvType = t;
    CHECK(mcvType >= 0);
    for (const bool modern : {false, true}) {
        World w(map, mis, tileAtr, tileData, rules, 0);
        w.setModernMovement(modern);
        const std::uint8_t units[2] = {static_cast<std::uint8_t>(mcvType), 0xFF};
        // The drop cell (54,56) sits next to the base: the 3x3 yard does not fit there.
        CHECK(WorldTestAccess::startReinforcement(w, 0, 54, 56, units, 1, 0, 1) >= 0);
        int idx = -1;
        for (int k = 0; k < 2000 && idx < 0; ++k) {
            w.tick();
            const Side& S = w.sides()[0];
            for (int i = S.firstUnit; i != -1; i = S.nextObject(i))
                if (w.unitTemplate(S.units[i]).specialBehavior == behaviour::kMcv) idx = i;
        }
        CHECK(idx >= 0);
        if (idx < 0) continue;
        for (int k = 0; k < 250; ++k) w.tick();
        const Unit& u = w.sides()[0].units[idx];
        CHECK(u.state == UnitState::Idle);  // it stopped on its own, no scripted state keeps it driving
        CHECK(!w.canDeployMcv(0, idx));
        CHECK(!w.orderDeploy(0, idx));
        w.tick();  // UI speech is reported with the next tick's sound events
        int cant = 0;
        for (const SoundEvent& e : w.soundEvents()) cant += e.name && std::string(e.name) == "CANTDEPLOY";
        CHECK(cant == 1);  // "can't deploy here" is spoken
        // Drive to the nearest open 3x3 spot and deploy there.
        int bx = -1, by = -1, bd = 1 << 30;
        for (int y = 2; y < w.height() - 2; ++y)
            for (int x = 2; x < w.width() - 2; ++x) {
                bool ok = true;
                for (int yy = y - 1; yy <= y + 1 && ok; ++yy)
                    for (int xx = x - 1; xx <= x + 1 && ok; ++xx) {
                        const std::uint32_t f = w.cell(xx, yy).flags;
                        if (!(f & cell_flags::kBuildOn) || (f & cell_flags::kOccupied)) ok = false;
                    }
                const int d = std::abs(x - u.blockFromX) + std::abs(y - u.blockFromY);
                if (ok && d < bd && d > 3) { bd = d; bx = x; by = y; }
            }
        CHECK(bx >= 0);
        w.orderMove(0, idx, bx, by);
        for (int k = 0; k < 40; ++k) w.tick();
        w.orderStop(0, idx);  // stop on the way
        for (int k = 0; k < 120; ++k) w.tick();
        CHECK(w.sides()[0].units[idx].state == UnitState::Idle);
        w.orderMove(0, idx, bx, by);
        for (int k = 0; k < 600; ++k) w.tick();
        CHECK(w.sides()[0].units[idx].blockFromX == bx && w.sides()[0].units[idx].blockFromY == by);
        CHECK(w.canDeployMcv(0, idx));
        CHECK(w.orderDeploy(0, idx));
        for (int k = 0; k < 200; ++k) w.tick();
        int yards = 0;
        const Side& S = w.sides()[0];
        for (int i = S.firstBuilding; i != -1; i = S.nextObject(i))
            yards += w.buildingTemplate(S.buildings[i]).specialBehavior == building_behaviour::kConstructionYard;
        CHECK(yards == 1);
        std::printf("MCV reinforcement deploy (%s movement): ok\n", modern ? "modern" : "original");
    }
#endif
}

// Data-backed AI soak: campaign missions with computer players, N thousand ticks; logs what
// the AIs build and how often they attack the player; checks object lists and occupancy.
void testAiSoak() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    struct Case { const char* name; int player; int ticks; };
    for (const Case c : {Case{"A1V1", 0, 20000}, Case{"A3V1", 0, 25000}, Case{"A4V1", 0, 20000}, Case{"H5V1", 1, 15000}, Case{"O6V1", 2, 15000}}) {
        const std::string mapPath = formats::findFileNoCase(data + "/Missions", std::string(c.name) + ".MAP");
        const std::string misPath = formats::findFileNoCase(data + "/maps", std::string("_") + c.name + ".MIS");
        if (mapPath.empty() || misPath.empty()) continue;
        const auto map = formats::loadMap(mapPath);
        const auto mis = formats::loadMis(misPath);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
        World w(map, mis, tileAtr, tileData, rules, c.player);
        std::array<int, kMaxSides> b0{}, u0{};
        for (int s = 0; s < kMaxSides; ++s) {
            b0[s] = w.sides()[s].buildingsBuilt;
            u0[s] = w.sides()[s].unitsBuilt;
        }
        int attackTicks = 0, maxAttackers = 0, maxPhantom = 0, messages = 0;
        bool listsOk = true;
        GameEnd end = GameEnd::None;
        int endTick = -1;
        for (int k = 0; k < c.ticks; ++k) {
            w.tick();
            messages += static_cast<int>(w.messages().size());
            w.clearMessages();
            if (end == GameEnd::None && w.gameEndState() != GameEnd::None) {
                end = w.gameEndState();
                endTick = k + 1;
            }
            if (k % 50 != 0) continue;
            int attackers = 0;
            for (int s = 0; s < kMaxSides; ++s) {
                const Side& S = w.sides()[s];
                for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
                    const Unit& u = S.units[i];
                    listsOk = listsOk && u.alive && S.links[i].kind == SlotKind::Unit;
                    if (w.ai(s).enabled() && w.diplomacy(s, c.player) == 1 && u.enemySide == c.player &&
                        (u.state == UnitState::AttackingUnit || u.state == UnitState::AttackingBuilding))
                        ++attackers;
                }
                for (int i = S.firstBuilding; i != -1; i = S.nextObject(i))
                    listsOk = listsOk && S.buildings[i].alive && S.links[i].kind == SlotKind::Building;
            }
            if (attackers) ++attackTicks;
            maxAttackers = std::max(maxAttackers, attackers);
            maxPhantom = std::max(maxPhantom, phantomVehicleCells(w));
        }
        CHECK(listsOk);
        CHECK(maxPhantom == 0);
        std::printf("ai soak %s (%d ticks, player side %d): end %s at %d, %d messages, attacks seen in %d/%d samples (max %d attackers), phantom vehicle cells %d\n",
                    c.name, c.ticks, c.player, end == GameEnd::Won ? "won" : end == GameEnd::Lost ? "lost" : "none", endTick,
                    messages, attackTicks, c.ticks / 50, maxAttackers, maxPhantom);
        for (int s = 0; s < kMaxSides; ++s) {
            if (!w.ai(s).enabled()) continue;
            const Side& S = w.sides()[s];
            int bNow = 0, uNow = 0;
            for (int i = S.firstBuilding; i != -1; i = S.nextObject(i)) ++bNow;
            for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) ++uNow;
            std::printf("  AI side %d: built %d buildings, %d units; now %d buildings, %d units, credits %d\n", s,
                        S.buildingsBuilt - b0[s], S.unitsBuilt - u0[s], bNow, uNow, w.credits(s));
        }
    }
#endif
}


// Data-backed soak over many campaign missions for the audit-1 subsystems: occupancy (no phantom
// vehicle cells), worm cells, crate bits vs. records, object lists; prints how often worms,
// blooms, stealth and repair/capture states occurred.
void testAuditSoak() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    int maps = 0;
    for (const char house : {'A', 'H', 'O'})
        for (int n = 1; n <= 9; ++n) {
            const std::string name = std::string(1, house) + std::to_string(n) + "V1";
            const std::string mapPath = formats::findFileNoCase(data + "/Missions", name + ".MAP");
            const std::string misPath = formats::findFileNoCase(data + "/maps", "_" + name + ".MIS");
            if (mapPath.empty() || misPath.empty()) continue;
            const auto map = formats::loadMap(mapPath);
            const auto mis = formats::loadMis(misPath);
            const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
            const int player = house == 'A' ? 0 : house == 'H' ? 1 : 2;
            Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
            World w(map, mis, tileAtr, tileData, rules, player);
            ++maps;
            int worms = 0, wormWander = 0, wormEat = 0, cloaked = 0, repair = 0, infiltr = 0, deviated = 0;
            int maxPhantom = 0, crateMismatch = 0, wormMismatch = 0, bloomsStart = 0, bloomsEnd = 0, mounds = 0;
            bool listsOk = true;
            for (const auto& c : w.crates()) bloomsStart += c.active;
            std::array<std::uint8_t, kMaxCrates> lastType{};
            for (int i = 0; i < kMaxCrates; ++i) lastType[i] = w.crates()[i].active ? w.crates()[i].type : 0;
            const int ticks = 12000;
            for (int k = 0; k < ticks; ++k) {
                w.tick();
                w.clearMessages();
                for (int i = 0; i < kMaxCrates; ++i) {
                    const Crate& c = w.crates()[i];
                    const std::uint8_t t = c.active ? c.type : 0;
                    if (lastType[i] >= 8 && t == 7) ++mounds;  // burst + regrow
                    lastType[i] = t;
                }
                if (k % 25 != 0) continue;
                std::vector<std::uint8_t> wormCells(static_cast<std::size_t>(w.width()) * w.height(), 0);
                for (int sd = 0; sd < kMaxSides; ++sd) {
                    const Side& S = w.sides()[sd];
                    for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
                        const Unit& u = S.units[i];
                        listsOk = listsOk && u.alive && S.links[i].kind == SlotKind::Unit;
                        const int beh = w.unitTemplate(u).specialBehavior;
                        if (beh == behaviour::kSandworm) {
                            ++worms;
                            wormWander += u.state == UnitState::Wandering;
                            wormEat += u.state == UnitState::Eating;
                            for (const auto& p : {std::array<int, 2>{u.blockFromX, u.blockFromY}, std::array<int, 2>{u.blockToX, u.blockToY}})
                                if (w.inBounds(p[0], p[1])) wormCells[static_cast<std::size_t>(p[1]) * w.width() + p[0]] = 1;
                        } else if (u.flags & unit_flags::kCloaked) {
                            ++cloaked;
                        }
                        repair += u.state == UnitState::MovingToRepairPad || u.state == UnitState::Repairing ||
                                  u.state == UnitState::LeavingRepairPad;
                        infiltr += u.state == UnitState::Infiltrating;
                        deviated += (u.flags & unit_flags::kDeviated) != 0;
                    }
                    for (int i = S.firstBuilding; i != -1; i = S.nextObject(i))
                        listsOk = listsOk && S.buildings[i].alive && S.links[i].kind == SlotKind::Building;
                }
                for (int y = 0; y < w.height(); ++y)
                    for (int x = 0; x < w.width(); ++x) {
                        const std::uint32_t f = w.cell(x, y).flags;
                        if ((f & cell_flags::kWorm) && !wormCells[static_cast<std::size_t>(y) * w.width() + x]) ++wormMismatch;
                        if (f & cell_flags::kCrate) {
                            bool rec = false;
                            for (const auto& c : w.crates()) rec = rec || (c.active && c.x == x && c.y == y);
                            crateMismatch += !rec;
                        }
                    }
                maxPhantom = std::max(maxPhantom, phantomVehicleCells(w));
            }
            for (const auto& c : w.crates()) bloomsEnd += c.active;
            CHECK(listsOk);
            CHECK(maxPhantom == 0);
            CHECK(wormMismatch == 0);
            std::printf("audit soak %s: blooms %d -> %d (%d burst+regrow), worm samples %d (wandering %d, eating %d), "
                        "cloaked samples %d, repair samples %d, infiltrating %d, deviated %d, crate-bit mismatches %d\n",
                        name.c_str(), bloomsStart, bloomsEnd, mounds, worms, wormWander, wormEat, cloaked, repair, infiltr,
                        deviated, crateMismatch);
        }
    std::printf("audit soak: %d missions x 12000 ticks\n", maps);
#endif
}

// Repair pad (UpdateUnit states 24..26, order 0x21): drive onto the pad, repair for credits,
// drive off again.
void testRepairPad() {
    EcoFixture fx;
    auto& b = fx.templates->bin;
    constexpr int kPad = 5;
    b.buildingCount = 6;
    auto& pad = b.buildings[kPad];
    pad = b.buildings[kWind];
    pad.specialBehavior = building_behaviour::kRepairPad;
    pad.tilesOccupiedAll = pad.tilesOccupiedSolid = 0x777;
    pad.artHeight = 96;
    pad.exitPoint1X = 1;
    pad.exitPoint1Y = 1;
    pad.buildingGroup = 5;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 1000;
    const int pi = w->addBuilding(0, kPad, 10, 10, true, true);
    const int ti = w->addUnit(0, kTank, 4, 11, 4, 11);
    Unit& u = s.units[ti];
    u.health = 200;
    CHECK(w->orderRepairUnit(0, ti, pi));
    CHECK(!w->orderRepairUnit(0, w->addUnit(0, kInfantry, 2, 2, 2, 2), pi));  // infantry: rejected
    bool repaired = false, left = false;
    for (int k = 0; k < 600; ++k) {
        w->tick();
        if (u.state == UnitState::Repairing) repaired = true;
        if (repaired && u.health == 400 && u.state != UnitState::Repairing &&
            !(u.blockFromX == 11 && u.blockFromY == 11) && u.posSteps == 0)
            left = true;
        if (left) break;
    }
    CHECK(repaired && u.health == 400 && left);
    // 25 steps of 8 hp, max(1, (700 * 8 / 400) >> 1) = 7 credits each.
    CHECK(w->credits(0) == 1000 - 25 * 7);
}

// Issue #14: with a vehicle selected a click on an own repair pad sends it there (order 0x21), with only harvesters
// selected a click on an own refinery docks them (order 0x17); both through smartOrder (Modern right click) and
// orderEnterBuilding (Original left click, 0x4433a0 -> 0x459540 / 0x4595e0). Ctrl / Alt skip it. Repair mode on a unit.
void testEnterOrders() {
    EcoFixture fx;
    auto& b = fx.templates->bin;
    constexpr int kPad = 5;
    b.buildingCount = 6;
    auto& pad = b.buildings[kPad];
    pad = b.buildings[kWind];
    pad.specialBehavior = building_behaviour::kRepairPad;
    pad.tilesOccupiedAll = pad.tilesOccupiedSolid = 0x777;
    pad.artHeight = 96;
    pad.exitPoint1X = 1;
    pad.exitPoint1Y = 1;
    pad.buildingGroup = 5;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 1000;
    const int pi = w->addBuilding(0, kPad, 10, 10, true, true);
    const int ri = w->addBuilding(0, kRefin, 16, 10, true, true);
    const int ti = w->addUnit(0, kTank, 4, 11, 4, 11);
    const int hi = w->addUnit(0, kHarv, 4, 20, 4, 20);
    int bs = -1, bi = -1;
    const int ii = w->addUnit(0, kInfantry, 4, 14, 4, 14);
    s.units[ti].health = 200;
    auto select = [&](std::initializer_list<int> l) {
        for (int i = s.firstUnit; i != -1; i = s.nextObject(i)) s.units[i].selected = false;
        for (int i : l) s.units[i].selected = true;
    };
    const int px = 10 * 32 + 16, py = 10 * 32 + 16;
    int rcx = 16, rcy = 10;  // a solid cell of the refinery
    for (int y = 10; y < 13; ++y)
        for (int x = 16; x < 19; ++x)
            if (w->buildingAt(x, y, bs, bi) && bi == ri) rcx = x, rcy = y;
    const int rx = rcx * 32 + 16, ry = rcy * 32 + 16;
    // Cell (10,10) must be part of the pad footprint.
    CHECK(w->buildingAt(10, 10, bs, bi) && bs == 0 && bi == pi);
    // Pad: Ctrl and Alt do not enter; infantry alone is not enough; the tank is.
    select({ti});
    CHECK(w->smartOrder(0, px, py, true, false) != SmartOrder::Enter);
    CHECK(w->smartOrder(0, px, py, false, true) == SmartOrder::Friendly);
    select({ii});
    const std::size_t pend0 = w->pendingOrders();
    CHECK(w->smartOrder(0, px, py) == SmartOrder::Friendly);
    CHECK(!w->orderEnterBuilding(0, pi));
    CHECK(w->pendingOrders() == pend0);
    select({ti});
    CHECK(w->smartOrder(0, px, py) == SmartOrder::Enter);
    CHECK(w->pendingOrders() == pend0 + 1);
    // A harvester is not "all harvesters" together with the tank: the pad takes both (vehicles), the refinery nothing.
    bool repaired = false;
    for (int k = 0; k < 600 && !repaired; ++k) {
        w->tick();
        repaired = s.units[ti].state == UnitState::Repairing;
    }
    CHECK(repaired);
    // Refinery: only harvesters.
    select({hi, ti});
    const std::size_t before = w->pendingOrders();
    CHECK(!w->orderEnterBuilding(0, ri));
    CHECK(w->pendingOrders() == before);
    select({hi});
    CHECK(w->smartOrder(0, rx, ry) == SmartOrder::Enter);
    w->tick();
    CHECK(s.units[hi].refineryIndex == ri);
    CHECK(s.units[hi].state != UnitState::Idle);
    // Repair mode: a damaged own vehicle goes to the nearest pad (index 0xffff); a full-health one / infantry do not.
    const int t2 = w->addUnit(0, kTank, 4, 25, 4, 25);
    s.units[t2].health = 100;
    CHECK(w->orderRepairModeUnit(0, 4 * 32 + 16, 25 * 32 + 16) == s.units[t2].type);
    w->tick();
    CHECK(s.units[t2].state == UnitState::MovingToRepairPad || s.units[t2].state == UnitState::AwaitingAirlift);
    CHECK(w->orderRepairModeUnit(0, 4 * 32 + 16, 14 * 32 + 16) == -1);  // infantry
    s.units[t2].health = 400;
    CHECK(w->orderRepairModeUnit(0, 4 * 32 + 16, 25 * 32 + 16) == -1);  // full health
}

// Deviator hit: the unit changes to the attacker's side (flag 0x1000, timer 0xf0, oldSide).
void testDeviator() {
    CombatFixture f;
    auto w = f.world(16, 16);
    w->addUnit(0, kTank, 2, 2, 2, 2);  // keeps side 0 alive (deviated units only return then)
    const int ti = w->addUnit(0, kTank, 8, 8, 8, 8);
    f.armour.warheads[0].radius = 16;
    f.armour.warheads[0].versusArmour[0] = 10;
    w->damageTiles(8 * 32 + 16, 8 * 32 + 16, 0, 0, 1, kNoIndex, true);
    const Unit* old = w->unit(0, ti);
    CHECK(old && old->state == UnitState::Dead);
    const Unit* nu = nullptr;
    for (int i = w->sides()[1].firstUnit; i != -1; i = w->sides()[1].nextObject(i)) nu = &w->sides()[1].units[i];
    CHECK(nu && (nu->flags & unit_flags::kDeviated) && nu->byte2E == 0xf0 && nu->oldSide == 0 && nu->blockFromX == 8);
    CHECK((w->cell(8, 8).flags & cell_flags::kOwnerMask) == 1 && (w->cell(8, 8).flags & cell_flags::kVehicle));
}

// ---------------------------------------------------------------------------------------
// Audit-1 fixes: building skirt, sandworms, spice blooms, stealth.

// Map__PlaceBuildingSkirt 0x44f1b0 / Map__RemoveBuildingSkirt 0x44f2f0: the skirt rows get
// skirt tiles on placement; on removal every non-concrete skirt cell draws rand() & 7 into
// kDamagedConcreteTiles (0x4e0af0), concrete cells get 0x28b without a draw.
void testBuildingSkirt() {
    EcoFixture fx;
    auto& wt = fx.templates->bin.buildings[kWind];
    wt.flags |= building_flags::kHasSkirt;
    wt.artWidth = 64;  // 2 columns
    wt.artHeight = 64;
    auto w = fx.world(32, 32, kBuildRock);
    w->cell(9, 3).flags |= cell_flags::kConcrete;  // one concrete cell under the skirt
    const int wi = w->addBuilding(0, kWind, 8, 2, false, true);
    CHECK(wi >= 0);
    // Rows y + (64 >> 5) - 2 = 2 and 3; 2-wide skirt tiles 0x269 (+0x20 on concrete) + col + row * 0x14.
    CHECK(w->cell(8, 2).tile == 0x269 && w->cell(9, 2).tile == 0x26a);
    CHECK(w->cell(8, 3).tile == 0x269 + 0x14 && w->cell(9, 3).tile == 0x289 + 1 + 0x14);
    // Direct removal: 3 rand draws (the concrete cell draws none).
    static constexpr std::uint16_t kDamaged[8] = {0x228, 0x229, 0x22a, 0x22b, 0x22c, 0x23c, 0x23d, 0x23e};
    Random ref = w->rng();
    WorldTestAccess::removeSkirt(*w, 8, 2, kWind);
    const std::uint16_t t0 = kDamaged[ref.next() & 7], t1 = kDamaged[ref.next() & 7], t2 = kDamaged[ref.next() & 7];
    CHECK(w->cell(8, 2).tile == t0 && w->cell(9, 2).tile == t1 && w->cell(8, 3).tile == t2);
    CHECK(w->cell(9, 3).tile == 0x28b);
    CHECK(w->rng().seed() == ref.seed());
    // Selling runs RemoveBuildingFromMap, which removes the skirt (tiles leave the skirt range).
    for (int x = 8; x < 10; ++x)
        for (int y = 2; y < 4; ++y) w->cell(x, y).tile = 0x269;
    CHECK(w->orderSellBuilding(0, wi));
    for (int k = 0; k < 200; ++k) w->tick();
    CHECK(w->building(0, wi) == nullptr);
    CHECK(w->cell(8, 2).tile != 0x269 && w->cell(9, 3).tile == 0x28b);
}

// Sandworm states 29 (sleeping) -> 27 (wandering) -> 28 (eating) and the shot-sleep rule.
void testSandworm() {
    Fixture fx;
    auto& b = fx.templates->bin;
    constexpr int kWormType = 3;
    b.unitCount = 4;
    auto& wt = b.units[kWormType];
    wt.hitPoints = 1000;
    wt.speed = 0x20000;
    wt.speedType = 1;
    wt.primaryWeapon = 0;
    wt.secondaryWeapon = -1;
    wt.specialBehavior = behaviour::kSandworm;
    wt.deathExplosion = -1;
    auto w = fx.world(24, 24, kDunes);
    const int wi = w->addUnit(7, kWormType, 4, 4, 4, 4);
    Unit* worm = w->unit(7, wi);
    CHECK(worm && worm->state == UnitState::Sleeping && worm->animDelay == 50);  // SandWormInitialSleep
    worm->animDelay = 2;
    int ticks = 0;
    Random ref = w->rng();
    while (worm->state == UnitState::Sleeping && ticks < 1000) {
        ref = w->rng();
        w->tick();
        ++ticks;
        if (worm->state == UnitState::Sleeping) CHECK((worm->flags & unit_flags::kCloaked) != 0);
    }
    CHECK(ticks == 2 * 101 + 1);  // +0x25 counts in units of 101 ticks, then one wake-up tick
    CHECK(worm->state == UnitState::Wandering && worm->health == 1000);
    const int ex = static_cast<int>(static_cast<std::uint32_t>(ref.next()) % 24u);
    const int ey = static_cast<int>(static_cast<std::uint32_t>(ref.next()) % 24u);
    CHECK(worm->targetX == ex && worm->targetY == ey);
    CHECK(w->rng().seed() == ref.seed());
    // A tank on sand is swallowed when the worm arrives on its tile.
    const int ti = w->addUnit(0, kTank, 9, 4, 9, 4);
    CHECK(ti >= 0);
    worm->targetX = 9;
    worm->targetY = 4;
    for (int k = 0; k < 400 && worm->state == UnitState::Wandering; ++k) w->tick();
    CHECK(worm->state == UnitState::Eating && worm->animDelay <= 0x32 && worm->byte29 == 1);
    CHECK(w->sides()[0].unitsLost == 1);
    CHECK(w->unit(0, ti) && w->unit(0, ti)->state == UnitState::Dead);
    for (int k = 0; k < 11; ++k) w->tick();  // deadStateTimer 10
    CHECK(w->unit(0, ti) == nullptr);  // swallowed: freed after the dead state
    // Digest, then no target left: a random destination (2 rand), wandering again.
    for (int k = 0; k < 60 && worm->state == UnitState::Eating; ++k) w->tick();
    CHECK(worm->state == UnitState::Wandering);
    // Shot below half health: back to sleep for SandWormShotSleep.
    worm->health = 400;
    w->tick();
    CHECK(worm->state == UnitState::Sleeping && worm->animDelay == 90);
}

// Spice blooms: growth on the timer, a low hit on a grown bloom bursts it into a spice mound
// (spice shells) without damaging the unit on it, and RecycleCrate regrows it.
void testSpiceBloom() {
    Fixture fx;
    auto w = fx.world(32, 32, kDunes);
    w->placeCrate(10, 10, 1, 7, 4, 0);
    CHECK((w->cell(10, 10).flags & cell_flags::kCrate) && WorldTestAccess::crateTypeAt(*w, 10, 10) == 7);
    Random ref = w->rng();
    w->tick();  // timer expires: stage 8, new timer 2000..2999
    CHECK(WorldTestAccess::crateTypeAt(*w, 10, 10) == 8);
    const Crate* c = nullptr;
    for (const auto& k : w->crates())
        if (k.active && k.x == 10 && k.y == 10) c = &k;
    CHECK(c && c->image == 5 && c->timer == static_cast<std::uint32_t>(ref.next()) % 1000 + 2000 - 0);
    // A tank on the bloom is not damaged by a low hit; the bloom bursts (no regrowths left).
    const int ti = w->addUnit(1, kTank, 10, 10, 10, 10);
    CHECK(ti >= 0);
    w->damageTiles(10 * 32 + 16, 10 * 32 + 16, 0, 0, 0, kNoIndex, false);
    CHECK(w->unit(1, ti)->health == 400);
    CHECK(WorldTestAccess::crateTypeAt(*w, 10, 10) == 0xff && !(w->cell(10, 10).flags & cell_flags::kCrate));
    int bullets = 0;
    for (const auto& sd : w->sides())
        for (int i = sd.firstBullet; i != -1; i = sd.nextObject(i)) ++bullets;
    CHECK(bullets > 0);
    // With regrowths left the record restarts as a new bloom (stage 7, image 4).
    w->placeCrate(20, 20, 3000, 9, 6, 2);
    w->damageTiles(20 * 32 + 16, 20 * 32 + 16, 0, 0, 0, kNoIndex, false);
    for (const auto& k : w->crates())
        if (k.active && k.x == 20 && k.y == 20) c = &k;
    CHECK(c && c->x == 20 && c->type == 7 && c->image == 4 && c->respawns == 1 && c->timer >= 2000 && c->timer < 3000);
    // A high shot (z > 0x60000) ignores the bloom.
    w->damageTiles(20 * 32 + 16, 20 * 32 + 16, 0x70000, 0, 0, kNoIndex, false);
    CHECK(WorldTestAccess::crateTypeAt(*w, 20, 20) == 7);
}

// Unit_UpdateStealth 0x49f610: a stealth unit cloaks once it has not fired for a while and
// decloaks (22-tick fade) when enemy infantry comes next to it.
void testStealthCloak() {
    Fixture fx;
    auto w = fx.world(24, 24);
    const int ti = w->addUnit(0, kTrike, 5, 5, 5, 5);
    // A visible unit of the same side, so UncloakRemainingStealthUnit 0x455480 stays out of it.
    const int ni = w->addUnit(0, kTank, 15, 15, 15, 15);
    Unit* u = w->unit(0, ti);
    u->flags |= unit_flags::kStealth;
    w->tick();
    CHECK((u->flags & unit_flags::kCloaked) && u->stealthTimer == 0x16);
    for (int k = 0; k < 0x16; ++k) w->tick();
    CHECK((u->flags & unit_flags::kCloaked) && u->stealthTimer == 0);
    // Enemy infantry adjacent: decloak.
    CHECK(w->addUnit(1, kInfantry, 6, 5, 6, 5) >= 0);
    w->tick();

    CHECK(!(u->flags & unit_flags::kCloaked) && u->stealthTimer == 0x16);
    // A non-stealth unit never cloaks.
    for (int k = 0; k < 10; ++k) w->tick();
    CHECK(!(w->unit(0, ni)->flags & unit_flags::kCloaked));
}

// Save games (game/savegame.*): save after N ticks, load into a freshly constructed world, run
// both M more ticks with the same scripted orders (AIs active on real data) and require
// identical state hashes / save bytes. Also: file header checks and corrupt-file rejection.
void reportRoundTrip(const char* name, const RoundTripReport& r) {
    CHECK(r.ok);
    CHECK(r.freshDiffered);
    std::printf("save round trip %s: %s%s (world %zu bytes, file %zu bytes, %d pending orders saved, hash %016llx -> %016llx)\n",
                name, r.ok ? "identical" : "FAILED: ", r.error.c_str(), r.saveBytes, r.fileBytes, r.pendingOrdersSaved,
                static_cast<unsigned long long>(r.hashAtSave), static_cast<unsigned long long>(r.hashAtEnd));
}

// Tactical pause (platform/session.cpp, Settings::tacticalPause): while paused the session does not
// tick and every order goes into World::orders_; the first tick after the resume runs them. The same
// orders given in several "paused frames", with a save / load in the middle of the pause, must give
// exactly the state of a world that got them all just before that tick - and they must act at once.
void testTacticalPauseOrders() {
    CombatFixture f;
    auto make = [&]() {
        auto w = f.world(32, 32);
        for (int i = 0; i < 6; ++i) {
            w->addUnit(0, i % 2 ? kTank : kInfantry, 4 + i, 6, 4 + i, 6);
            w->addUnit(1, i % 2 ? kTrike : kTank, 20 + i, 20, 20 + i, 20);
        }
        return w;
    };
    constexpr int kBefore = 120, kAfter = 600;
    // The orders of the pause, in batches (one batch per drawn frame while paused).
    auto batch = [](World& w, int k) {
        const Side& me = w.sides()[0];
        int n = 0;
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i), ++n) {
            if (k == 0 && n % 2 == 0) w.orderMove(0, i, 22, 18);
            if (k == 1 && n % 2 == 1) w.orderAttackMove(0, i, 24, 20);
            if (k == 2 && n == 0) w.orderStop(0, i);
        }
        if (k == 2) scriptedOrders(w, 0, 50);  // production / placement / starport orders too
    };
    // A: all batches at once, then run.
    auto a = make();
    for (int t = 0; t < kBefore; ++t) a->tick();
    for (int k = 0; k < 3; ++k) batch(*a, k);
    // B: batch 0, save + load into a fresh world (a save while tactically paused), batches 1-2 there.
    auto b0 = make();
    for (int t = 0; t < kBefore; ++t) b0->tick();
    const std::uint64_t idle = worldStateHash(*b0);
    batch(*b0, 0);
    CHECK(worldStateHash(*b0) != idle);  // the pending orders are part of the saved state
    const auto state = saveWorldState(*b0);
    auto b = make();
    loadWorldState(*b, state);
    CHECK(worldStateHash(*b) == worldStateHash(*b0));
    for (int k = 1; k < 3; ++k) batch(*b, k);
    CHECK(worldStateHash(*b) == worldStateHash(*a));
    // C: no orders - the first tick after the resume must already differ (the orders ran in it).
    auto c = make();
    for (int t = 0; t < kBefore; ++t) c->tick();
    a->tick();
    b->tick();
    c->tick();
    CHECK(worldStateHash(*a) == worldStateHash(*b));
    CHECK(worldStateHash(*a) != worldStateHash(*c));
    for (int t = 1; t < kAfter; ++t) {
        a->tick();
        b->tick();
    }
    CHECK(worldStateHash(*a) == worldStateHash(*b));
    std::printf("tactical pause: orders queued while paused (save/load between) -> identical after %d ticks\n", kAfter);
}

void testSaveRoundTrip() {
    // Synthetic: two sides fighting on an empty map (no game data needed).
    {
        CombatFixture f;
        auto make = [&]() {
            auto w = f.world(32, 32);
            for (int i = 0; i < 6; ++i) {
                w->addUnit(0, i % 2 ? kTank : kInfantry, 4 + i, 6, 4 + i, 6);
                w->addUnit(1, i % 2 ? kTrike : kTank, 20 + i, 20, 20 + i, 20);
            }
            return w;
        };
        // The fresh world must differ from the saved one: give the original a head start.
        auto orders = [](World& w, std::uint32_t step) {
            if (step == 10)
                for (int i = w.sides()[0].firstUnit; i != -1; i = w.sides()[0].nextObject(i)) w.orderMove(0, i, 22, 18);
            if (step == 200)
                for (int i = w.sides()[1].firstUnit; i != -1; i = w.sides()[1].nextObject(i)) w.orderMove(1, i, 6, 8);
            scriptedOrders(w, 0, step);
        };
        reportRoundTrip("synthetic", saveRoundTrip(make, 150, 1500, orders, 50));
    }
    // File format guards.
    {
        Fixture fx;
        auto w = fx.world(8, 8);
        SaveMeta m;
        m.name = "H5V1 - test";
        m.map = "H5V1.MAP";
        m.skirmish = true;
        m.aiPlayers = 3;
        m.cameraX = 123.5f;
        auto file = writeSaveFile(m, *w);
        CHECK(std::memcmp(file.data(), "D2KSAVE", 8) == 0);
        const SaveMeta back = readSaveMeta(file);
        CHECK(back.name == m.name && back.map == m.map && back.skirmish && back.aiPlayers == 3 && back.cameraX == 123.5f);
        std::span<const std::uint8_t> section;
        bool threw = false;
        auto bad = file;
        bad[bad.size() / 2] ^= 0x55;
        try { readSaveFile(bad, section); } catch (const SaveError&) { threw = true; }
        CHECK(threw);
        threw = false;
        bad = file;
        bad[8] = 99;  // version
        try { readSaveMeta(bad); } catch (const SaveError&) { threw = true; }
        CHECK(threw);
        threw = false;
        auto other = fx.world(9, 8);  // map size mismatch
        try {
            readSaveFile(file, section);
            loadWorldState(*other, section);
        } catch (const SaveError&) { threw = true; }
        CHECK(threw);
    }
    // Campaign-map saves (UISaveGame FUN_00474e20 outside a battle): meta only, empty world section.
    {
        SaveMeta m;
        m.name = "Before the sietch";
        m.savedAt = 1700000000;
        m.campaignHouse = 2;
        m.missionNumber = 6;
        m.difficulty = 2;
        const auto file = writeCampaignSaveFile(m);
        std::span<const std::uint8_t> section;
        const SaveMeta back = readSaveFile(file, section);
        CHECK(back.kind == SaveKind::CampaignMap && section.empty());
        CHECK(back.campaignHouse == 2 && back.missionNumber == 6 && back.difficulty == 2);
        CHECK(back.name == m.name && back.savedAt == m.savedAt);
        CHECK(readSaveMeta(file).kind == SaveKind::CampaignMap);
        // Writing it again gives the same bytes (nothing else is stored).
        CHECK(writeCampaignSaveFile(back) == file);
        // A battle save keeps its kind; writeSaveFile always marks Battle.
        Fixture fx;
        auto w = fx.world(8, 8);
        SaveMeta bm = m;  // kind Battle by default even when copied from campaign fields
        const auto battle = writeSaveFile(bm, *w);
        CHECK(readSaveFile(battle, section).kind == SaveKind::Battle && !section.empty());
        // Version 6 files (no kind / missionNumber at the end of the metadata) still load as battles.
        {
            SaveReader r(battle);
            char magic[8];
            r.bytes(magic, 8);
            r.u32();
            const std::uint32_t metaLen = r.u32();
            const auto meta = r.take(metaLen);
            const std::uint32_t worldLen = r.u32();
            const auto world = r.take(worldLen);
            SaveWriter v6;
            v6.bytes(kSaveMagic, 8);
            v6.u32(6);
            v6.u32(metaLen - 6);  // u8 kind + i32 missionNumber (v7) + u8 modernMovement (v10)
            v6.bytes(meta.data(), metaLen - 6);
            v6.u32(worldLen);
            v6.bytes(world.data(), world.size());
            v6.u64(fnv1a64(v6.data()));
            const SaveMeta old6 = readSaveFile(v6.data(), section);
            CHECK(old6.kind == SaveKind::Battle && old6.missionNumber == 0 && old6.name == m.name);
            CHECK(section.size() == worldLen);
        }
        // Inconsistent kinds are rejected.
        bool threw = false;
        try {
            // A campaign-map kind with a world section: the battle file rebuilt with the kind byte set.
            SaveReader r(battle);
            char magic[8];
            r.bytes(magic, 8);
            r.u32();
            const std::uint32_t metaLen = r.u32();
            const auto meta = r.take(metaLen);
            const std::uint32_t worldLen = r.u32();
            const auto world = r.take(worldLen);
            std::vector<std::uint8_t> metaBytes(meta.begin(), meta.end());
            metaBytes[metaLen - 6] = 1;  // kind = CampaignMap (then missionNumber, modernMovement)
            SaveWriter f;
            f.bytes(kSaveMagic, 8);
            f.u32(kSaveVersion);
            f.u32(metaLen);
            f.bytes(metaBytes.data(), metaBytes.size());
            f.u32(worldLen);
            f.bytes(world.data(), world.size());
            f.u64(fnv1a64(f.data()));
            readSaveFile(f.data(), section);
        } catch (const SaveError&) { threw = true; }
        CHECK(threw);
    }
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) {
        std::printf("(game data not found: save round trip on real missions skipped)\n");
        return;
    }
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    // Campaign missions (the player's side gets scripted orders, the computer players play).
    struct Mission { const char* name; int player; int pre, post; };
    for (const Mission c : {Mission{"H5V1", 1, 3000, 3000}, Mission{"H8V1", 1, 6000, 4000}}) {
        const std::string mapPath = formats::findFileNoCase(data + "/Missions", std::string(c.name) + ".MAP");
        const std::string misPath = formats::findFileNoCase(data + "/maps", std::string("_") + c.name + ".MIS");
        if (mapPath.empty() || misPath.empty()) continue;
        const auto map = formats::loadMap(mapPath);
        const auto mis = formats::loadMis(misPath);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        int frigateTicks = 0, deliveries = 0;
        auto orders = [&, player = c.player](World& w, std::uint32_t step) {
            scriptedOrders(w, player, step);
            if (step % 10 == 0)
                for (const Side& S : w.sides()) {
                    frigateTicks += S.starportFrigateBusy;
                    for (const Delivery& d : S.deliveries) deliveries += d.active;
                }
        };
        auto make = [&]() { return std::make_unique<World>(map, mis, tileAtr, tileData, rules, c.player); };
        reportRoundTrip(c.name, saveRoundTrip(make, c.pre, c.post, orders));
        std::printf("  %s: starport frigate busy in %d samples, active deliveries in %d samples (both worlds)\n", c.name,
                    frigateTicks, deliveries);
    }
    // Skirmish with three computer players (the loaded world starts from another seed).
    {
        const std::string mapPath = formats::findFileNoCase(data + "/maps", "4PLAY1.MAP");
        const std::string misPath = formats::findFileNoCase(data + "/maps", "_SPAWN.MIS");
        const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
        if (!mapPath.empty() && !misPath.empty() && !tpPath.empty()) {
            const auto techPos = formats::loadTechPos(tpPath);
            const auto map = formats::loadMap(mapPath);
            const auto mis = formats::loadMis(misPath);
            const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
            std::uint32_t seed = 7;
            auto make = [&]() {
                SkirmishSetup setup;
                setup.techPos = &techPos;
                setup.aiPlayers = 3;
                setup.techLevel = 7;
                setup.crates = true;
                setup.seed = seed++;
                return std::make_unique<World>(map, mis, tileAtr, tileData, rules, setup);
            };
            reportRoundTrip("4PLAY1 skirmish (3 AIs)",
                            saveRoundTrip(make, 4000, 4000, [](World& w, std::uint32_t step) { scriptedOrders(w, 0, step); }));
            {  // Issue #11: SkirmishSetup::crates (the Enhanced lobby's Crates row now sets it) spawns crates
                auto crateCount = [&](bool on) {
                    SkirmishSetup setup;
                    setup.techPos = &techPos;
                    setup.aiPlayers = 1;
                    setup.crates = on;
                    setup.seed = 11;
                    World w(map, mis, tileAtr, tileData, rules, setup);
                    int most = 0;
                    for (int t = 0; t < 6000; ++t) {
                        w.tick();
                        int n = 0;
                        for (const auto& c : w.crates()) n += c.active;
                        most = std::max(most, n);
                    }
                    return most;
                };
                const int off = crateCount(false), on = crateCount(true);
                std::printf("skirmish crates: off -> %d active records, on -> %d\n", off, on);
                CHECK(on > off);
            }
        }
    }
#endif
}

// ---------------------------------------------------------------------------------------
// Sound (re/notes/audio.md)

// Fake AIL channels: a started sample plays until finish(ch).
struct FakeChannels : SoundOutput {
    struct Ch { bool busy = false; int sample = -1, volume = 0, pan = 64; };
    std::array<Ch, SoundSystem::kChannels> ch{};
    std::vector<int> started;  // sample ids in start order
    bool busy(int c) const override { return ch[c].busy; }
    int sample(int c) const override { return ch[c].sample; }
    int volume(int c) const override { return ch[c].volume; }
    void start(int c, int s, int pan, int vol) override {
        ch[c] = {true, s, vol, pan};
        started.push_back(s);
    }
    void finish(int c) { ch[c].busy = false; }
};

// QueueAudioToPlay / FUN_0046faa0: one speech at a time, priority 1 first, flag-0 requests only
// into empty queues, flag-1 requests deduplicated, per-sample repeat guard.
void testSoundQueue() {
    FakeChannels out;
    SoundSystem snd;
    snd.setMoneyTick(99);
    CHECK(snd.queue(out, 10, true, 0, 0, 1));   // UNITREADY
    CHECK(!snd.queue(out, 10, true, 0, 0, 1));  // already waiting
    CHECK(snd.queue(out, 11, true, 0, 1, 1));   // REINFORCE (priority 1)
    CHECK(!snd.queue(out, 12, false, 0, 0, 1)); // unit response: queues not empty -> dropped
    snd.update(out, 100);
    CHECK(out.started.size() == 1 && out.started[0] == 11 && out.ch[0].busy && out.ch[0].volume == 100);
    CHECK(!snd.queue(out, 11, true, 0, 1, 2));  // playing right now -> dropped
    snd.update(out, 100);                       // still talking: nothing new
    CHECK(out.started.size() == 1);
    out.finish(0);
    snd.update(out, 100);                       // channel free: the flag clears this frame...
    CHECK(out.started.size() == 1 && !snd.speaking());
    snd.update(out, 100);                       // ...the next sample starts on the next one
    CHECK(out.started.size() == 2 && out.started[1] == 10 && snd.queuesEmpty());
    // Flag 0 while talking with empty queues: waits behind the current speech...
    CHECK(!snd.queue(out, 99, false, 15, 0, 3));  // ...but a money tick never does
    CHECK(snd.queue(out, 12, false, 0, 0, 3));
    out.finish(0);
    snd.update(out, 100);
    snd.update(out, 100);
    CHECK(out.started.back() == 12);
    out.finish(0);
    snd.update(out, 100);
    CHECK(snd.queue(out, 99, false, 15, 0, 20));  // idle: the money tick plays
    snd.update(out, 100);
    CHECK(out.started.back() == 99 && !snd.queue(out, 12, false, 0, 0, 20));  // nothing waits behind it
    CHECK(!snd.queue(out, 99, false, 15, 0, 30));  // repeat guard (15 ticks)
    out.finish(0);
    snd.update(out, 100);
    // A queue holds 4 waiting samples.
    for (int i = 0; i < 6; ++i) snd.queue(out, 20 + i, true, 0, 0, 4);
    CHECK(snd.queued(0) == 4);
    snd.reset();
    CHECK(snd.queuesEmpty());
    // Repeat guard: UNDERATTACK (300 ticks) requested every tick of a fight.
    FakeChannels out2;
    SoundSystem s2;
    int queued = 0;
    for (std::uint32_t t = 1; t <= 700; ++t) {
        if (s2.queue(out2, 30, true, 300, 0, t)) ++queued;
        s2.update(out2, 100);
        out2.finish(0);
    }
    CHECK(queued == 3);  // ticks 1, 301, 601
}

// PlaySoundAt: 50 on screen (centred), quieter and panned off screen, never below 5; channels
// 1..5, the quietest replaced only by a louder sound.
// A dead audio device keeps every stream "busy" for ever (queued bytes never drain); the watch reports it once.
void testAudioStallWatch() {
    AudioStallWatch w(2500);
    CHECK(!w.update(0, 0, false));
    CHECK(!w.update(100, 40000, false));
    CHECK(!w.update(1000, 30000, false));   // draining: fine
    CHECK(!w.update(3000, 30000, false));   // unchanged for 2 s only
    CHECK(w.update(3600, 30000, false));    // 2.6 s without progress: stalled
    CHECK(!w.update(3700, 30000, false));   // once per timeout
    CHECK(!w.update(9000, 30000, true));    // paused on purpose (background): never a stall
    CHECK(!w.update(20000, 30000, true));
    CHECK(!w.update(20100, 0, false));      // nothing queued: idle, not stalled
    CHECK(!w.update(30000, 0, false));
}

void testSoundPositional() {
    const SoundView view{0, 0, 480, 352};  // 15 x 11 tiles from (0, 0)
    int pan = 0, vol = 0;
    SoundSystem::positionalMix(7, 5, view, 64, 100, pan, vol);
    CHECK(pan == 64 && vol == 50);
    SoundSystem::positionalMix(7, 5, view, 64, 50, pan, vol);
    CHECK(vol == 25);
    SoundSystem::positionalMix(39, 5, view, 64, 100, pan, vol);  // 32 tiles right of the centre
    CHECK(pan == 128 - (64 - 32 * 64 / 64 < 16 ? 16 : 64 - 32 * 64 / 64) && vol == 35 - 32 * 35 / 64);
    SoundSystem::positionalMix(63, 63, view, 64, 100, pan, vol);
    CHECK(vol == 5 && pan > 64);
    FakeChannels out;
    for (int i = 0; i < 5; ++i) CHECK(SoundSystem::playAt(out, 40 + i, 7, 5, view, 64, 100) == i + 1);
    CHECK(!out.ch[0].busy);                                          // never the speech channel
    CHECK(SoundSystem::playAt(out, 50, 63, 63, view, 64, 100) == -1); // quieter than all: dropped
    out.ch[3].volume = 4;
    CHECK(SoundSystem::playAt(out, 51, 63, 63, view, 64, 100) == 3);  // replaces the quieter one
    CHECK(SoundSystem::playing(out, 51) && !SoundSystem::playing(out, 50));
    CHECK(SoundSystem::playUi(out, 52, 100) == 0);                   // UI: any channel, centre
}

int countMentat(const World& w, const char* name, bool queue, int throttle = 0) {
    int n = 0;
    for (const auto& e : w.soundEvents())
        if (e.house && e.name && std::strcmp(e.name, name) == 0 && e.queue == queue && e.throttle == throttle) ++n;
    return n;
}

// Simulation-side speech: construction complete once, unit lost, base under attack on every
// hit (the queue's 300-tick guard spaces it out), only for the local player.
void testSoundEvents() {
    {
        EcoFixture fx;
        auto w = fx.world(32, 32, kBuildRock);
        w->sides()[0].cash = 5000;
        w->addBuilding(0, kYard, 5, 5, false, true);
        CHECK(w->orderBuildBuilding(0, kWind));
        int ready = 0, building = 0, t = 0;
        for (; t < 120; ++t) {
            w->tick();
            ready += countMentat(*w, "BUILDREADY", true);
            building += countMentat(*w, "BUILDING", false);
        }
        CHECK(w->buildingQueue(0).ready && ready == 1 && building == 1);
    }
    {
        CombatFixture f;
        auto w = f.world(16, 16);
        const int bi = w->addBuilding(0, kTurret, 2, 2, false);
        const int ui = w->addUnit(0, kDummy, 8, 8, 8, 8);
        w->addBuilding(1, kTurret, 12, 12, false);
        w->tick();
        Building& b = w->sides()[0].buildings[bi];
        b.health = 100000;
        FakeChannels out;
        SoundSystem snd;
        int hits = 0, queued = 0;
        for (std::uint32_t t = 0; t < 400; ++t) {
            w->tick();
            w->damageTiles(2 * 32 + 16, 2 * 32 + 16, 0, 0, 1, kNoIndex, false);
            hits += countMentat(*w, "UNDERATTACK", true, 300);
            for (const auto& e : w->soundEvents())
                if (e.house && std::strcmp(e.name, "UNDERATTACK") == 0 && snd.queue(out, 7, e.queue, e.throttle, e.priority, w->gameTicks()))
                    ++queued;
            snd.update(out, 100);
            out.finish(0);
        }
        CHECK(hits == 400 && queued == 2);  // requested on every hit, played at t 1 and 301
        Unit& u = w->sides()[0].units[ui];
        u.health = 10;
        w->damageTiles(u.posX >> 16, u.posY >> 16, 0, 0, 1, kNoIndex, false);
        CHECK(u.state == UnitState::Dead && countMentat(*w, "UNITLOST", true) == 1);
        // The other side's losses are silent for us.
        const int e = w->addUnit(1, kDummy, 10, 4, 10, 4);
        w->tick();
        Unit& eu = w->sides()[1].units[e];
        eu.health = 10;
        w->damageTiles(eu.posX >> 16, eu.posY >> 16, 0, 0, 0, kNoIndex, false);
        CHECK(eu.state == UnitState::Dead && countMentat(*w, "UNITLOST", true) == 0);
    }
}


// The speech queue's drop policy as the original has it (QueueAudioToPlay 0x46f820 / FUN_0046f770: rings of 5 =
// 4 waiting lines per priority, a full ring drops the NEW request) and what that means for the essential lines.
void testSpeechPolicy() {
    using R = SoundSystem;
    enum { kAttack = 1, kLost, kBldLost, kHarv, kReady, kUnitReady, kVoice };
    {
        FakeChannels out;
        SoundSystem snd;
        std::uint32_t t = 1000;
        CHECK(snd.queueEx(out, kAttack, true, 300, 0, t) == R::Queued);
        snd.update(out, 100);  // UNDERATTACK starts on channel 0
        CHECK(out.started.size() == 1 && out.started[0] == kAttack);
        // While it talks: the repeat guard, the "already playing" rule, a flag-0 unit voice (queues are empty, so
        // it waits) and four more distinct always-lines fill the ring (4 waiting).
        CHECK(snd.queueEx(out, kAttack, true, 300, 0, t + 1) == R::DroppedThrottle);
        CHECK(snd.queueEx(out, kAttack, true, 0, 0, t + 1) == R::DroppedPlaying);
        CHECK(snd.queueEx(out, kLost, true, 0, 0, t + 2) == R::Queued);
        CHECK(snd.queueEx(out, kVoice, false, 0, 0, t + 2) == R::DroppedQueuesBusy);  // a flag-0 line needs both queues empty
        CHECK(snd.queueEx(out, kLost, true, 0, 0, t + 3) == R::DroppedDuplicate);
        CHECK(snd.queueEx(out, kBldLost, true, 0, 0, t + 3) == R::Queued);
        CHECK(snd.queueEx(out, kHarv, true, 300, 0, t + 3) == R::Queued);
        CHECK(snd.queueEx(out, kUnitReady, true, 0, 0, t + 3) == R::Queued);
        CHECK(snd.queued(0) == 4);
        // The ring is full: the next request is the one lost (the original's behaviour; BUILDREADY included)...
        CHECK(snd.queueEx(out, kReady, true, 0, 0, t + 4) == R::DroppedFull);
        // ...but priority 1 has its own ring and plays first.
        CHECK(snd.queueEx(out, 77, true, 0, 1, t + 4) == R::Queued);
        out.finish(0);
        snd.update(out, 100);
        snd.update(out, 100);
        CHECK(out.started.back() == 77);
        out.finish(0);
        snd.update(out, 100);
        snd.update(out, 100);
        CHECK(out.started.back() == kLost && snd.queued(0) == 3);
        // A slot freed: BUILDREADY queues again and plays after the three that waited (FIFO).
        CHECK(snd.queueEx(out, kReady, true, 0, 0, t + 5) == R::Queued);
        for (int i = 0; i < 4; ++i) {
            out.finish(0);
            snd.update(out, 100);
            snd.update(out, 100);
        }
        CHECK(out.started.back() == kReady && snd.queuesEmpty());
    }
    // Modern announcer (not original): "ready" lines are never dropped, a repeated warning is not queued twice.
    {
        FakeChannels out;
        SoundSystem snd;
        snd.setModern(true);
        for (int w : {int(kAttack), int(kLost), int(kBldLost), int(kHarv)}) snd.setLineClass(w, SoundSystem::LineClass::Warning);
        for (int e : {int(kReady), int(kUnitReady), 78, 79, 80}) snd.setLineClass(e, SoundSystem::LineClass::Essential);
        std::uint32_t t = 1000;
        CHECK(snd.queueEx(out, kAttack, true, 300, 0, t) == R::Queued);
        snd.update(out, 100);  // UNDERATTACK plays
        CHECK(snd.queueEx(out, kAttack, true, 0, 0, t + 1) == R::DroppedPlaying);       // (c) as the original
        CHECK(snd.queueEx(out, kAttack, true, 300, 0, t + 1) == R::DroppedThrottle);    // (c) throttles unchanged
        CHECK(snd.queueEx(out, kLost, true, 0, 0, t + 2) == R::Queued);
        CHECK(snd.queueEx(out, kLost, true, 0, 0, t + 3) == R::DroppedDuplicate);        // (b) no two UNITLOST
        CHECK(snd.queueEx(out, kVoice, false, 0, 0, t + 3) == R::DroppedQueuesBusy);     // (c) flag 0 unchanged
        CHECK(snd.queueEx(out, kBldLost, true, 0, 0, t + 3) == R::Queued);
        CHECK(snd.queueEx(out, kHarv, true, 300, 0, t + 3) == R::Queued);
        CHECK(snd.queueEx(out, kUnitReady, true, 0, 0, t + 3) == R::Queued);
        CHECK(snd.queued(0) == 4);
        CHECK(snd.queueEx(out, kBldLost, true, 0, 0, t + 4) == R::DroppedDuplicate);
        CHECK(snd.queueEx(out, 81, true, 0, 0, t + 4) == R::DroppedFull);                // an unclassed line is still dropped
        // (a) BUILDREADY in a full ring: replaces the newest waiting warning (HARVATTACK), nothing else moves.
        CHECK(snd.queueEx(out, kReady, true, 0, 0, t + 5) == R::QueuedReplaced);
        CHECK(snd.queued(0) == 4 && snd.queueEx(out, kHarv, true, 0, 0, t + 5) == R::DroppedFull);
        CHECK(snd.queueEx(out, kReady, true, 0, 0, t + 5) == R::DroppedDuplicate);
        CHECK(snd.queueEx(out, 78, true, 0, 0, t + 6) == R::QueuedReplaced);             // replaces BUILDINGLOST
        CHECK(snd.queueEx(out, 79, true, 0, 0, t + 6) == R::QueuedReplaced);             // replaces UNITLOST
        // Only essential lines wait now: the next one waits for a free slot (and only once).
        CHECK(snd.queueEx(out, 80, true, 0, 0, t + 7) == R::QueuedPending && snd.pending() == 1);
        CHECK(snd.queueEx(out, 80, true, 0, 0, t + 7) == R::DroppedDuplicate);
        // Play out: UNITREADY, BUILDREADY, 78, 79 in order, then the pending one.
        const int expect[] = {kUnitReady, kReady, 78, 79, 80};
        for (int e : expect) {
            out.finish(0);
            snd.update(out, 100);
            snd.update(out, 100);
            CHECK(out.started.back() == e);
        }
        CHECK(snd.queuesEmpty() && snd.pending() == 0);
        // The same burst in Original mode loses BUILDREADY (unchanged behaviour).
        snd.setModern(false);
        snd.reset();
        out.finish(0);
        CHECK(snd.queueEx(out, kLost, true, 0, 0, t + 100) == R::Queued);
        CHECK(snd.queueEx(out, kBldLost, true, 0, 0, t + 100) == R::Queued);
        CHECK(snd.queueEx(out, kHarv, true, 0, 0, t + 100) == R::Queued);
        CHECK(snd.queueEx(out, 82, true, 0, 0, t + 100) == R::Queued);
        CHECK(snd.queueEx(out, kReady, true, 0, 0, t + 101) == R::DroppedFull);
    }
    // Construction complete is requested and played for every building of a run, with the instant-build cheat too
    // (the speech lasts 150 ticks; the buildings come one tick apart): the dedupe only merges requests that wait together.
    {
        EcoFixture fx;
        auto w = fx.world(32, 32, kBuildRock);
        w->sides()[0].cash = 20000;
        w->addBuilding(0, kYard, 5, 5, false, true);
        CHECK(w->orderCheatInstantBuild(0, true));
        FakeChannels out;
        SoundSystem snd;
        const int kBuildReady = 900;
        int requested = 0, played = 0, spot = 0;
        for (int n = 0; n < 4; ++n) {
            CHECK(w->orderBuildBuilding(0, kWind));
            for (int t = 0; t < 400 && !w->buildingQueue(0).ready; ++t) {
                w->tick();
                for (const auto& e : w->soundEvents())
                    if (e.house && e.name && std::strcmp(e.name, "BUILDREADY") == 0) {
                        ++requested;
                        if (snd.queue(out, kBuildReady, e.queue, e.throttle, e.priority, w->gameTicks())) ++spot;
                    }
                snd.update(out, 100);
                if (t % 150 == 149) out.finish(0);
            }
            CHECK(w->buildingQueue(0).ready);
            bool placed = false;
            for (int y = 2; y < 20 && !placed; ++y)
                for (int x = 2; x < 20 && !placed; ++x) placed = w->canPlaceBuilding(0, kWind, x, y) && w->orderPlaceBuilding(0, kWind, x, y);
            CHECK(placed);
            w->tick();
            snd.update(out, 100);
            snd.update(out, 100);
            for (int t = 0; t < 160; ++t) {  // the line finishes before the next building
                out.finish(0);
                snd.update(out, 100);
            }
        }
        for (int c : out.started) played += c == kBuildReady;
        CHECK(requested == 4 && spot == 4 && played == 4);
    }
}

// Campaign table, territory map and score (game/campaign.*, re/notes/campaign-flow.md).
void testCampaignScore() {
    using namespace d2k::game;
    // Score targets (FUN_0043ec70): units 150 * share of the losses not ours, spice 50 * our share.
    ScoreInput in;
    in.mySide = 0;
    in.sides[0] = {true, 0, 10, 2, 3000};
    in.sides[1] = {true, 1, 30, 6, 1000};
    in.sides[2] = {false, 2, 100, 100, 100};  // not participating: ignored
    const ScoreTargets t = scoreTargets(in);
    CHECK(t.ours[0] == 112 && t.theirs[0] == 38);  // (40 - 10) * 150 / 40
    CHECK(t.ours[1] == 75 && t.theirs[1] == 25);
    CHECK(t.ours[2] == 37 && t.theirs[2] == 13);   // 3000 * 50 / 4000
    ScoreInput none;
    none.sides[0].participates = true;
    const ScoreTargets z = scoreTargets(none);
    CHECK(z.ours[0] == 0 && z.theirs[0] == 0 && z.theirs[2] == 0);

    // Counting (FUN_0043f030): +1 per call, 2 s pauses after units and buildings.
    ScoreCounter c(in, 1.5f);
    std::uint32_t now = 0;
    int ticks = 0;
    for (int i = 0; i < 112; ++i) ticks += c.step(now) ? 1 : 0;
    CHECK(ticks == 112 && c.counter(true, 0) == 112 && c.counter(false, 0) == 38 && c.category() == 1);
    CHECK(!c.step(now + 1999) && c.counter(true, 1) == 0);  // paused
    CHECK(c.step(now + 2000) && c.counter(true, 1) == 1);
    now += 2000;
    while (!c.done()) {
        now += 2001;
        c.step(now);
    }
    CHECK(c.shown(true, 0) == 168 && c.shown(false, 0) == 57);  // ftol(112 * 1.5), ftol(38 * 1.5)
    CHECK(c.ourTotal() == 168 + 112 + 55 && c.theirTotal() == 57 + 37 + 19);
    CHECK(c.barWidth(true, 0) == 74 && c.barWidth(true, 2) == 74);
    // A lost mission: ours halved, our total halved again (quirk), theirs not.
    in.lost = true;
    ScoreCounter l(in, 1.0f);
    for (std::uint32_t k = 0; !l.done() && k < 1000; ++k) l.step(k * 2001);
    CHECK(l.shown(true, 0) == 56 && l.shown(false, 0) == 38 && l.ourTotal() == (56 + 37 + 18) / 2);

    CHECK(scoreRank(0) == 0 && scoreRank(250) == 1 && scoreRank(500) == 4 && scoreRank(1350) == 11);
    std::array<HighScore, kHighScores> hs{};
    CHECK(insertHighScore(hs, 300, 0, 2) == 0 && hs[0].mission == 1 && hs[0].rank == 2);
    CHECK(insertHighScore(hs, 900, 1, 5) == 0 && hs[1].score == 300 && hs[0].mission == 4);
    CHECK(insertHighScore(hs, 100, 2, 1) == 2 && hs[2].mission == 1);  // MissionNumber 1 -> 1

    // Territories.
    CHECK(pointInRegion(13, 320, 140) && !pointInRegion(13, 100, 300));
    CHECK(regionPointerPos(9)[0] == (181 + 313 + 221 + 194) / 4 - 16);

    const std::string data = D2K_GAME_DATA_DIR;
    const std::string path = data + "/UI_DATA/campaign.uib";
    if (!std::filesystem::exists(path)) return;
    const CampaignTable tab = CampaignTable::parse(d2k::formats::readFile(path));
    const CampaignRecord& a1 = tab.at(0, 1);
    CHECK(a1.region[0] == 7 && a1.region[1] == 8 && a1.mission[0] == "a1v1" && a1.mission[1] == "a1v2");
    CHECK(a1.pointerX[0] == 121 && a1.pointerY[0] == 199 && a1.revealSound[0] == "C_A1a");
    CHECK(tab.at(0, 9).scoreMultiplier == 5.0f && tab.at(0, 3).enemyHouse == 2 && tab.at(1, 0).music == "Arakatak");
    // Atreides, MissionNumber 2: record 0 as the old state, record 1 appearing.
    const GlobeState g = globeState(tab, 0, 2);
    CHECK(g.owner[1] == 0 && g.owner[2] == 0 && g.owner[11] == 1 && g.owner[20] == 2);  // regions 2, 3, 12, 21
    CHECK(g.fresh[6] && g.owner[6] == 0 && g.fresh[0] && g.owner[0] == 0);  // 7 (mission), 1 (A list)
    CHECK(g.fresh[12] && g.owner[12] == 1 && !g.fresh[1] && g.ownerBefore[6] == kNoOwner);
    const auto order = revealOrder(tab, g, 0, 2);
    // Record 2 reveals Atreides (0), then Ordos (2), then Harkonnen (1) with C_A2a / b / c.
    CHECK(!order.empty() && order.front().region == 1 && order.front().sound == "C_A2a");
    CHECK(order.size() == 9 && order[3].sound == "C_A2b" && g.owner[order[3].region - 1] == 2);
    int variant = -1;
    CHECK(choosableRegionAt(tab, 0, 2, 120, 100, &variant) == 5 && variant == 0);  // a2v1 territory
}

// ---------------------------------------------------------------------------------------
// Cheats (cheats.cpp, not original): queued orders, saved state.

bool hasOption(const std::vector<BuildOption>& v, int type) {
    return std::any_of(v.begin(), v.end(), [&](const BuildOption& o) { return o.type == type; });
}

void testCheatCredits() {
    EcoFixture fx;
    auto w = fx.world(24, 24, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 1000;
    s.cashDrip = 300;  // pending: would change the total later
    CHECK(!w->cheatsUsed());
    CHECK(w->orderCheatSetCredits(0, 12345));
    CHECK(w->credits(0) == 1000);  // queued, not executed yet
    w->tick();
    CHECK(w->credits(0) == 12345 && w->cheatsUsed());
    for (int k = 0; k < 100; ++k) w->tick();
    CHECK(w->credits(0) == 12345);
    CHECK(w->orderCheatAddCredits(0, 10000));
    w->tick();
    CHECK(w->credits(0) == 22345);
    CHECK(w->orderCheatAddCredits(0, -50000));
    w->tick();
    CHECK(w->credits(0) == 0);
}

void testCheatTechAndOverrides() {
    EcoFixture fx;
    fx.templates->bin.units[kTank].techLevel = 3;
    auto w = fx.world(32, 32, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 5000;
    s.techLevel = 1;
    w->addBuilding(0, kYard, 2, 2, true);
    w->addBuilding(0, kWind, 6, 2, true);
    w->addBuilding(0, kHeavy, 10, 10, true);
    CHECK(!hasOption(w->buildableUnits(0), kTank));  // tech 1 < 3
    CHECK(w->orderCheatTechLevel(0, 5));
    w->tick();
    CHECK(s.techLevel == 5 && hasOption(w->buildableUnits(0), kTank));
    // Overrides: block a default option, allow ones the rules never list.
    CHECK(hasOption(w->buildableBuildings(0), kWind) && !hasOption(w->buildableUnits(0), kMcv));
    w->orderCheatUnitOverride(0, kTank, BuildOverride::Blocked);
    w->orderCheatUnitOverride(0, kMcv, BuildOverride::Allowed);
    w->orderCheatBuildingOverride(0, kWind, BuildOverride::Blocked);
    w->tick();
    CHECK(!hasOption(w->buildableUnits(0), kTank) && hasOption(w->buildableUnits(0), kMcv));
    CHECK(!hasOption(w->buildableBuildings(0), kWind) && hasOption(w->buildableBuildings(0), kHeavy));
    CHECK(w->unitOverride(0, kMcv) == BuildOverride::Allowed && w->unitOverride(1, kMcv) == BuildOverride::Default);
    CHECK(!w->orderBuildUnit(0, kTank));
    // An allowed unit without a factory it can leave from is built and delivered by carryall.
    CHECK(w->orderCheatInstantBuild(0, true));
    w->tick();
    CHECK(w->instantBuild(0) && w->orderBuildUnit(0, kMcv));
    int t = 0;
    for (; t < 3000 && countUnits(s, kMcv) == 0; ++t) w->tick();
    CHECK(countUnits(s, kMcv) == 1);
    // Instant build of a normal unit: done within a couple of ticks.
    w->orderCheatResetOverrides(0);
    w->tick();
    CHECK(hasOption(w->buildableUnits(0), kTank) && !hasOption(w->buildableUnits(0), kMcv) &&
          hasOption(w->buildableBuildings(0), kWind));
    CHECK(w->orderBuildUnit(0, kTank));
    for (int k = 0; k < 3; ++k) w->tick();
    CHECK(countUnits(s, kTank) == 1);
    std::printf("cheats: allowed MCV without factory delivered after %d ticks\n", t);
}

void testCheatDelivery() {
    // With a starport: frigate trips of up to 39 units, free.
    {
        PortFixture fx;
        auto w = fx.world(48, 48, kBuildRock);
        Side& s = w->sides()[0];
        s.cash = 777;
        w->addBuilding(0, kPort, 20, 6, true);
        WorldTestAccess::initStarport(*w, 0);
        CHECK(w->orderCheatDeliver(0, kTank, 42) && w->orderCheatDeliver(0, kTrike, 3));
        w->tick();
        CHECK(w->cheatDeliveriesPending(0) == 0);
        int frigates = 0;
        for (int k = 0; k < 20000 && !(countUnits(s, kTank) == 42 && countUnits(s, kTrike) == 3); ++k) {
            w->tick();
            frigates = std::max(frigates, countUnits(s, kFrigateU));
        }
        CHECK(countUnits(s, kTank) == 42 && countUnits(s, kTrike) == 3 && frigates == 1);
        for (int k = 0; k < 300; ++k) w->tick();
        CHECK(w->credits(0) == 777);
        std::printf("cheats: by frigate %d tanks %d trikes, max frigates %d, tick %u\n", countUnits(s, kTank), countUnits(s, kTrike), frigates, w->gameTicks());
    }
    // Without a starport: carryall to the base.
    {
        EcoFixture fx;
        auto w = fx.world(32, 32, kBuildRock);
        Side& s = w->sides()[0];
        s.cash = 100;
        w->addBuilding(0, kYard, 10, 10, true);
        CHECK(w->orderCheatDeliver(0, kTrike, 3));
        for (int k = 0; k < 3000 && countUnits(s, kTrike) < 3; ++k) w->tick();
        CHECK(countUnits(s, kTrike) == 3 && w->credits(0) == 100);
    }
}

void testCheatSpawn() {
    EcoFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    CHECK(w->orderCheatSpawnUnit(1, kTank, 30, 30, 5));
    CHECK(w->canCheatSpawnBuilding(kHeavy, 20, 5));
    CHECK(!w->canCheatSpawnBuilding(kHeavy, 38, 5));  // off the map
    CHECK(w->orderCheatSpawnBuilding(2, kHeavy, 20, 5, true));
    w->tick();
    CHECK(countUnits(w->sides()[1], kTank) == 5);
    int found = 0;
    for (int i = w->sides()[2].firstBuilding; i != -1; i = w->sides()[2].nextObject(i))
        found += w->sides()[2].buildings[i].type == kHeavy;
    CHECK(found == 1);
    CHECK(!w->canCheatSpawnBuilding(kWind, 21, 6));  // occupied now
    CHECK(!w->orderCheatSpawnBuilding(0, kWind, 21, 6));
    // Every spawned tank on its own tile.
    const Side& s1 = w->sides()[1];
    for (int i = s1.firstUnit; i != -1; i = s1.nextObject(i))
        for (int j = s1.nextObject(i); j != -1; j = s1.nextObject(j))
            CHECK(s1.units[i].blockFromX != s1.units[j].blockFromX || s1.units[i].blockFromY != s1.units[j].blockFromY);
}

void testCheatSaveRoundTrip() {
    PortFixture f;
    auto make = [&]() {
        auto w = f.world(40, 40, kBuildRock);
        w->sides()[0].cash = 3000;
        w->sides()[0].techLevel = 2;
        w->addBuilding(0, kYard, 2, 2, true);
        w->addBuilding(0, kHeavy, 8, 2, true);
        w->addBuilding(0, kPort, 20, 6, true);
        w->addBuilding(1, kYard, 30, 30, true);
        return w;
    };
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 5) {
            w.orderCheatSetCredits(0, 50000);
            w.orderCheatTechLevel(0, 7);
            w.orderCheatUnitOverride(0, kMcv, BuildOverride::Allowed);
            w.orderCheatBuildingOverride(0, kWind, BuildOverride::Blocked);
            w.orderCheatInstantBuild(0, true);
            w.orderCheatDeliver(0, kTank, 50);  // two trips: the second is still queued at the save
            w.orderCheatSpawnUnit(1, kTrike, 32, 25, 4);
        }
        if (step == 60) {  // pending at the save point
            w.orderCheatSpawnBuilding(1, kHeavy, 34, 30, true);
            w.orderCheatDeliver(0, kTrike, 2);
        }
        if (step == 300) w.orderBuildUnit(0, kMcv);
    };
    auto r = saveRoundTrip(make, 60, 3000, orders, 100);
    reportRoundTrip("cheats", r);
    auto w = make();
    for (std::uint32_t k = 0; k < 10; ++k) {
        orders(*w, k);
        w->tick();
    }
    CHECK(w->cheatsUsed());
}

// Cheat reinforcements: scheduled carryall deliveries (the .MIS Reinforcement event path).
void testCheatReinforcements() {
    EcoFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    Side& s = w->sides()[1];  // a computer side (not the player's)
    w->addBuilding(1, kYard, 24, 24, true);
    const std::vector<std::uint8_t> units = {kTank, kTank, kTrike};
    CHECK(!w->orderCheatReinforce(1, {}, 0));          // nothing to send
    CHECK(!w->orderCheatReinforce(1, units, 0, 99, 5)); // off the map
    CHECK(w->orderCheatReinforce(1, units, 100, -1, -1, 3));  // in 100 ticks, from the west edge
    CHECK(w->orderCheatReinforce(1, {kTrike}, 50));           // cancelled below
    w->tick();  // tick 1: the orders run
    CHECK(w->cheatReinforcements().size() == 2);
    const ScheduledReinforcement r = w->cheatReinforcements()[0];
    CHECK(r.side == 1 && r.due == 101 && r.edge == 3 && r.units.size() == 3);
    CHECK(w->orderCheatCancelReinforcement(w->cheatReinforcements()[1].id));
    auto anyDelivery = [&] {
        for (const auto& d : s.deliveries)
            if (d.active) return true;
        return false;
    };
    int deliveryAt = -1, carryallAt = -1;
    float carryallX = 0;
    while (w->gameTicks() < 2000 && countUnits(s, kTank) + countUnits(s, kTrike) < 3) {
        w->tick();
        if (deliveryAt < 0 && anyDelivery()) {
            deliveryAt = static_cast<int>(w->gameTicks());
            for (const auto& d : s.deliveries)
                if (d.active) CHECK(d.type == 1 && d.entryEdge == 3);
        }
        if (carryallAt < 0 && countUnits(s, kCarry) > 0) {
            carryallAt = static_cast<int>(w->gameTicks());
            for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
                if (s.units[i].type == kCarry) carryallX = static_cast<float>(s.units[i].posX >> 16);
        }
    }
    CHECK(deliveryAt == 101);                                  // exactly when due
    CHECK(carryallAt >= 101 && carryallAt < 101 + 8);          // updateDeliveries: one side per tick
    CHECK(carryallX < 0);                                      // entered from the west edge
    CHECK(countUnits(s, kTank) == 2 && countUnits(s, kTrike) == 1);  // the cancelled trike never came
    CHECK(w->cheatReinforcements().empty() && w->cheatsUsed());
    std::printf("cheats: reinforcement due at 101, delivery %d, carryall %d, landed by %u\n", deliveryAt, carryallAt,
                w->gameTicks());
}

// Rally points (rally.cpp, not original): a unit built at a factory with a rally point drives there.
void testRallyPoint() {
    EcoFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 5000;
    w->addBuilding(0, kYard, 2, 2, true);
    w->addBuilding(0, kWind, 6, 2, true);
    const int fi = w->addBuilding(0, kHeavy, 10, 10, true);
    const int yi = s.firstBuilding;
    CHECK(w->canHaveRallyPoint(0, fi) && !w->canHaveRallyPoint(0, yi));
    CHECK(!w->canHaveRallyPoint(1, fi));
    CHECK(!w->orderSetRallyPoint(0, yi, 20, 20));  // not a factory
    CHECK(w->orderSetRallyPoint(0, fi, 24, 22));
    CHECK(w->orderBuildUnit(0, kTank));
    w->tick();
    int x = 0, y = 0;
    CHECK(w->rallyPoint(0, fi, x, y) && x == 24 && y == 22);
    int tank = -1;
    for (int t = 0; t < 1500; ++t) {
        w->tick();
        for (int i = s.firstUnit; i != -1 && tank < 0; i = s.nextObject(i))
            if (s.units[i].type == kTank) tank = i;
        if (tank >= 0 && s.units[tank].blockFromX == 24 && s.units[tank].blockFromY == 22 &&
            s.units[tank].state == UnitState::Idle)
            break;
    }
    CHECK(tank >= 0);
    if (tank >= 0) CHECK(s.units[tank].blockFromX == 24 && s.units[tank].blockFromY == 22);
    // Cleared: the next unit stays at the factory exit.
    CHECK(w->orderClearRallyPoint(0, fi));
    w->tick();
    CHECK(!w->rallyPoint(0, fi, x, y));
    std::printf("rally point: tank at (%d,%d) by tick %u\n", tank >= 0 ? s.units[tank].blockFromX : -1,
                tank >= 0 ? s.units[tank].blockFromY : -1, w->gameTicks());
}

// Save/load with a pending reinforcement and a rally point (+ a unit on its way to it).
void testReinforcementSaveRoundTrip() {
    EcoFixture f;
    auto make = [&]() {
        auto w = f.world(40, 40, kBuildRock);
        w->sides()[0].cash = 5000;
        w->addBuilding(0, kYard, 2, 2, true);
        w->addBuilding(0, kWind, 6, 2, true);
        w->addBuilding(0, kHeavy, 10, 10, true);
        w->addBuilding(1, kYard, 30, 30, true);
        return w;
    };
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 5) {
            w.orderCheatReinforce(1, {kTank, kTrike, kTrike}, 150, 20, 30, 2);  // due at tick 156
            w.orderSetRallyPoint(0, w.sides()[0].lastBuilding, 25, 18);
            w.orderBuildUnit(0, kTank);
        }
        if (step == 60) w.orderCheatReinforce(1, {kTank}, 0);  // queued (not executed) at the save
    };
    auto r = saveRoundTrip(make, 60, 600, orders, 50);
    reportRoundTrip("reinforcements", r);
    auto w = make();
    for (std::uint32_t k = 0; k < 60; ++k) {
        orders(*w, k);
        w->tick();
    }
    CHECK(w->cheatReinforcements().size() == 1 && w->cheatReinforcements()[0].due == 156);
    for (std::uint32_t k = 60; k < 1200; ++k) {
        orders(*w, k);
        w->tick();
    }
    CHECK(countUnits(w->sides()[1], kTrike) == 2 && countUnits(w->sides()[1], kTank) == 2);
}

// Attack-move (attack_move.cpp, not original): a tank sent past enemy vehicles engages each one
// that comes into weapon range, then goes on and guards at the destination. A plain move order on
// the same layout passes them without a shot (the original's moving units never auto-target).
void testQueuedMove() {
    CombatFixture f;
    for (bool modern : {false, true}) {
        auto w = f.world(40, 16);
        w->setModernMovement(modern);
        int id = w->addUnit(0, kTank, 2, 5, 2, 5);
        auto& u = w->sides()[0].units[id];
        u.selected = true;
        w->smartOrder(0, 10 * 32 + 16, 5 * 32 + 16, false, false, true);
        w->orderMove(0, id, 10, 12, true);
        w->orderMove(0, id, 20, 12, true);
        w->tick();
        auto resumed = f.world(40, 16);
        loadWorldState(*resumed, saveWorldState(*w));
        int reached = 0;
        const std::array<std::array<int, 2>, 3> points{{{10, 5}, {10, 12}, {20, 12}}};
        for (int tick = 0; tick < 900; ++tick) {
            w->tick();
            resumed->tick();
            if (reached < 3 && u.blockFromX == points[reached][0] && u.blockFromY == points[reached][1]) ++reached;
        }
        CHECK(reached == 3);
        CHECK(worldSyncHash(*w) == worldSyncHash(*resumed));
        for (bool stop : {false, true}) {
            w->orderMove(0, id, 30, 12);
            w->orderMove(0, id, 30, 5, true);
            w->tick();
            if (stop) w->orderStop(0, id);
            else w->orderMove(0, id, 12, 8);
            for (int tick = 0; tick < 600; ++tick) w->tick();
            if (stop) CHECK(u.blockFromX < 16);
            else CHECK(u.blockFromX == 12 && u.blockFromY == 8);
        }
    }
}

void testAttackMove() {
    CombatFixture f;
    auto make = [&]() {
        auto w = f.world(40, 12);
        w->addUnit(0, kTank, 2, 5, 2, 5);
        w->addUnit(1, kDummy, 12, 7, 12, 7);  // 2 tiles off the route
        w->addUnit(1, kDummy, 24, 3, 24, 3);
        return w;
    };
    // Plain move: both targets survive.
    {
        auto w = make();
        const int a = w->sides()[0].firstUnit;
        w->orderMove(0, a, 34, 5);
        for (int k = 0; k < 900; ++k) w->tick();
        CHECK(w->sides()[0].units[a].blockFromX == 34);
        int alive = 0;
        for (int i = w->sides()[1].firstUnit; i != -1; i = w->sides()[1].nextObject(i))
            if (w->sides()[1].units[i].state != UnitState::Dead) ++alive;
        CHECK(alive == 2);
        CHECK(w->attackMoves().empty());
    }
    // Attack-move: both die, the tank arrives and guards.
    auto w = make();
    const int a = w->sides()[0].firstUnit;
    w->sides()[0].units[a].selected = true;
    CHECK(w->orderGroupAttackMove(0, 34, 5) == 1);
    w->tick();
    CHECK(w->isAttackMoving(0, a));
    int engagedTicks = 0, firstKill = -1, secondKill = -1, arrived = -1, killEvents = 0;
    for (int k = 1; k <= 1500 && arrived < 0; ++k) {
        w->tick();
        for (const auto& e : w->killEvents())  // (render-only kill log; each kill seen in its own tick)
            if (e.tick == w->gameTicks()) {
                ++killEvents;
                CHECK(e.killerSide == 0 && e.killer == a && e.victimSide == 1 && !e.building);
            }
        const Unit& u = w->sides()[0].units[a];
        if (u.state == UnitState::AttackingUnit) ++engagedTicks;
        if (w->sides()[1].unitsLost >= 1 && firstKill < 0) firstKill = k;
        if (w->sides()[1].unitsLost >= 2 && secondKill < 0) secondKill = k;
        if (u.state == UnitState::Guarding && u.blockFromX == 34 && u.blockFromY == 5) arrived = k;
    }
    std::printf("attack-move: kills at ticks %d / %d, at the destination (guarding) at %d, %d ticks engaged\n",
                firstKill, secondKill, arrived, engagedTicks);
    CHECK(firstKill > 0 && secondKill > firstKill);
    CHECK(arrived > secondKill);
    CHECK(engagedTicks > 0);
    CHECK(w->sides()[0].unitsKilled == 2);
    CHECK(killEvents == 2);
    CHECK(w->attackMoves().empty());
    const Unit& g = w->sides()[0].units[a];
    CHECK(g.rememberX == 34 && g.rememberY == 5);
    // A new order ends an attack-move; an unarmed unit just moves (no record).
    {
        auto w2 = make();
        const int t = w2->sides()[0].firstUnit;
        w2->orderAttackMove(0, t, 34, 5);
        w2->tick();
        CHECK(w2->isAttackMoving(0, t));
        w2->orderStop(0, t);
        w2->tick();
        CHECK(!w2->isAttackMoving(0, t));
        const int d = w2->addUnit(0, kDummy, 2, 8, 2, 8);
        w2->orderAttackMove(0, d, 10, 8);
        w2->tick();
        CHECK(!w2->isAttackMoving(0, d) && w2->sides()[0].units[d].state == UnitState::Moving &&
              w2->sides()[0].units[d].targetX == 10);
    }
    // Leash: a fast target that runs away is chased at most kAttackMoveLeash tiles, then the tank
    // goes on to its destination.
    {
        CombatFixture f2;
        f2.templates->bin.units[kDummy].speed = 0x100000;  // 16 px/tick
        auto w3 = f2.world(40, 40);
        const int t = w3->addUnit(0, kTank, 2, 5, 2, 5);
        const int d = w3->addUnit(1, kDummy, 6, 7, 6, 7);
        w3->orderAttackMove(0, t, 34, 5);
        bool chased = false, fled = false;
        int maxY = 0, arrivedAt = -1;
        for (int k = 1; k <= 2000 && arrivedAt < 0; ++k) {
            const Unit& u = w3->sides()[0].units[t];
            if (!fled && u.state == UnitState::AttackingUnit) {
                chased = true;
                fled = true;
                w3->orderMove(1, d, 6, 38);
            }
            w3->tick();
            maxY = std::max(maxY, w3->sides()[0].units[t].blockFromY);
            if (u.state == UnitState::Guarding && u.blockFromX == 34) arrivedAt = k;
        }
        std::printf("attack-move leash: chased to row %d, at the destination at tick %d\n", maxY, arrivedAt);
        CHECK(chased);
        CHECK(maxY <= 5 + World::kAttackMoveLeash + 2);
        CHECK(arrivedAt > 0);
    }
}

// Save / load in the middle of an attack-move (the records and the engaged state are saved).
void testAttackMoveSaveRoundTrip() {
    CombatFixture f;
    auto make = [&]() {
        auto w = f.world(40, 16);
        for (int i = 0; i < 3; ++i) w->addUnit(0, i == 1 ? kInfantry : kTank, 2, 4 + 3 * i, 2, 4 + 3 * i);
        w->addUnit(1, kDummy, 12, 6, 12, 6);
        w->addUnit(1, kDummy, 20, 9, 20, 9);
        w->addUnit(1, kTrike, 28, 7, 28, 7);
        return w;
    };
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 3)
            for (int i = w.sides()[0].firstUnit; i != -1; i = w.sides()[0].nextObject(i)) w.orderAttackMove(0, i, 36, 7);
        if (step == 400)  // a fresh attack-move after the save, too
            for (int i = w.sides()[0].firstUnit; i != -1; i = w.sides()[0].nextObject(i)) w.orderAttackMove(0, i, 5, 12);
    };
    // Saved at tick 120: the tanks are engaged / on their way.
    auto r = saveRoundTrip(make, 120, 1200, orders, 25);
    reportRoundTrip("attack-move", r);
    auto w = make();
    for (std::uint32_t k = 0; k < 120; ++k) {
        orders(*w, k);
        w->tick();
    }
    CHECK(!w->attackMoves().empty());
    // A world that never attack-moved saves the same bytes as before version 9 (no tail).
    auto plain = make();
    const auto before = saveWorldState(*plain);
    plain->orderAttackMove(0, plain->sides()[0].firstUnit, 30, 7);
    plain->tick();
    CHECK(saveWorldState(*plain).size() > before.size());
}

// Patrol (not original; attack_move.cpp): an attack-move that turns round at each end; any other
// order ends it; saved in the v14 QOL tail; deterministic over a save / load; a multiplayer world
// drops the order unless the lobby has both Attack-move and Patrol.
void testPatrol() {
    CombatFixture f;
    {
        auto w = f.world(40, 12);
        const int a = w->addUnit(0, kTank, 4, 5, 4, 5);
        w->orderPatrol(0, a, 20, 5);
        w->tick();
        CHECK(w->isPatrolling(0, a) && w->isAttackMoving(0, a));
        CHECK(w->patrols().size() == 1 && w->patrols()[0].ax == 4 && w->patrols()[0].bx == 20);
        // Out to the far end, then back towards the start: it never stops to guard.
        bool reachedB = false, backAtA = false;
        for (int k = 0; k < 3000 && !backAtA; ++k) {
            w->tick();
            const Unit& u = w->sides()[0].units[a];
            if (u.blockFromX == 20 && u.blockFromY == 5) reachedB = true;
            if (reachedB && u.blockFromX == 4 && u.blockFromY == 5) backAtA = true;
            CHECK(u.state != UnitState::Guarding);
        }
        std::printf("patrol: reached the far end %s, back at the start %s, still patrolling %s\n", reachedB ? "yes" : "no",
                    backAtA ? "yes" : "no", w->isPatrolling(0, a) ? "yes" : "no");
        CHECK(reachedB && backAtA && w->isPatrolling(0, a));
        // Any other order ends it.
        w->orderStop(0, a);
        w->tick();
        CHECK(!w->isPatrolling(0, a) && !w->isAttackMoving(0, a));
        // A queued (Shift) waypoint ends a patrol too, so the waypoint can run.
        w->orderPatrol(0, a, 20, 5);
        w->tick();
        CHECK(w->isPatrolling(0, a));
        w->orderMove(0, a, 10, 9, true);
        w->tick();
        CHECK(!w->isPatrolling(0, a) && !w->isAttackMoving(0, a));
        // An unarmed unit just moves (no route).
        const int d = w->addUnit(0, kDummy, 4, 8, 4, 8);
        w->orderPatrol(0, d, 12, 8);
        w->tick();
        CHECK(!w->isPatrolling(0, d));
    }
    // Saved while patrolling: the loaded world goes on exactly as the original.
    auto make = [&]() {
        auto w = f.world(40, 16);
        w->addUnit(0, kTank, 3, 5, 3, 5);
        w->addUnit(0, kTank, 3, 8, 3, 8);
        w->addUnit(1, kDummy, 30, 6, 30, 6);
        return w;
    };
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 2)
            for (int i = w.sides()[0].firstUnit; i != -1; i = w.sides()[0].nextObject(i)) w.orderPatrol(0, i, 34, 7);
    };
    const RoundTripReport r = saveRoundTrip(make, 300, 1500, orders, 50);
    reportRoundTrip("patrol", r);
    CHECK(r.ok);
    // A world that never patrolled saves the same bytes as version 13 (no QOL tail); one that does, more.
    {
        auto plain = make();
        plain->orderAttackMove(0, plain->sides()[0].firstUnit, 30, 7);
        plain->tick();
        const auto am = saveWorldState(*plain);
        auto pat = make();
        pat->orderPatrol(0, pat->sides()[0].firstUnit, 30, 7);
        pat->tick();
        CHECK(saveWorldState(*pat).size() > am.size());
    }
    // Multiplayer: the order needs both lobby rules.
    for (std::uint32_t rules : {mp_rules::kAttackMove, mp_rules::kAttackMove | mp_rules::kPatrol}) {
        auto w = f.world(32, 12);
        w->setHumanSides(0b011);
        w->setMpRules(rules);
        const int a = w->addUnit(0, kTank, 4, 5, 4, 5);
        w->orderPatrol(0, a, 20, 5);
        w->tick();
        CHECK(w->isPatrolling(0, a) == ((rules & mp_rules::kPatrol) != 0));
    }
}

// Veterancy (not original; game/veterancy.cpp): kills give ranks with the rule on and nothing at all
// with it off; ranks raise damage dealt and lower damage taken (integer percent); a save round trip
// with veterans is identical; a multiplayer world follows the lobby rule bit.
void testVeterancy() {
    CombatFixture f;
    auto make = [&](bool on) {
        auto w = f.world(40, 12);
        w->setVeterancy(on);
        w->addUnit(0, kTank, 2, 5, 2, 5);
        for (int i = 0; i < 4; ++i) w->addUnit(1, kDummy, 8 + 5 * i, 4 + (i % 3), 8 + 5 * i, 4 + (i % 3));
        return w;
    };
    auto run = [](World& w) {
        const int a = w.sides()[0].firstUnit;
        w.orderAttackMove(0, a, 36, 5);
        int promotedAt = -1;
        for (int k = 0; k < 2500; ++k) {
            w.tick();
            for (const auto& e : w.promotionEvents())
                if (e.tick == w.gameTicks() && promotedAt < 0) promotedAt = k;
        }
        return promotedAt;
    };
    {
        auto off = make(false);
        run(*off);
        CHECK(off->sides()[0].unitsKilled == 4 && off->veterans().empty() && off->vetRank(0, off->sides()[0].firstUnit) == 0);
        auto on = make(true);
        const int promoted = run(*on);
        const int a = on->sides()[0].firstUnit;
        std::printf("veterancy: 4 kills -> rank %d (promoted at tick %d), records %zu\n", on->vetRank(0, a), promoted,
                    on->veterans().size());
        CHECK(on->sides()[0].unitsKilled == 4 && on->vetRank(0, a) == 1 && promoted > 0);
        CHECK(on->veterans().size() == 1 && on->veterans()[0].kills == 4);
    }
    // The damage of one shell against a ranked and an unranked victim, from a ranked and an unranked firer.
    {
        auto w = f.world(20, 12);
        w->setVeterancy(true);
        const int t = w->addUnit(0, kTank, 2, 2, 2, 2);
        const int v = w->addUnit(1, kTank, 10, 5, 10, 5);
        auto hit = [&](int firer) {
            Unit* u = w->unit(1, v);
            u->health = 400;
            w->damageTiles(10 * 32 + 16, 5 * 32 + 16, 0, w->rules().templates->bin.units[kTank].primaryWeapon, 0, firer, false);
            return 400 - u->health;
        };
        const int base = hit(kNoIndex);
        WorldTestAccess::setVet(*w, 0, t, kTank, 3, 1);  // the firer: rank 1
        const int ranked = hit(t);
        WorldTestAccess::setVet(*w, 1, v, kTank, 10, 3);  // the victim: elite
        const int both = hit(t);
        std::printf("veterancy: shell damage %d, rank-1 firer %d, rank-1 firer on an elite %d\n", base, ranked, both);
        CHECK(base > 0 && ranked == base * 110 / 100 && both == (base * 110 / 100) * 70 / 100);
    }
    // Saved with a veteran mid-fight: identical afterwards; a game without the rule has no QOL tail.
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 2) w.orderAttackMove(0, w.sides()[0].firstUnit, 36, 5);
    };
    const RoundTripReport r = saveRoundTrip([&] { return make(true); }, 700, 1500, orders, 50);
    reportRoundTrip("veterancy", r);
    CHECK(r.ok);
    {
        auto plain = make(false);
        auto ruled = make(true);
        CHECK(saveWorldState(*ruled).size() > saveWorldState(*plain).size());
    }
    // Multiplayer: the lobby bit, not the single-player flag.
    for (std::uint32_t rules : {0u, mp_rules::kVeterancy}) {
        auto w = make(false);
        w->setHumanSides(0b011);
        w->setMpRules(rules | mp_rules::kAttackMove);
        CHECK(w->veterancyOn() == (rules != 0));
    }
}

// ---- Community extended event system (game/mission_ext.cpp, docs/extended-events.md) -------
namespace ext {
using Ev = std::array<std::uint8_t, formats::kMisEventSize>;
using Co = std::array<std::uint8_t, formats::kMisConditionSize>;
void put32(std::uint8_t* p, std::int32_t v) { std::memcpy(p, &v, 4); }
Co cond(int type, int side = 0, int arg1 = 0, int arg2 = 0, std::int32_t val1 = 0, std::int32_t val2 = 0,
        std::int32_t val3 = 0) {
    Co c{};
    put32(&c[0], val2);
    put32(&c[4], val1);
    put32(&c[8], val3);
    c[24] = static_cast<std::uint8_t>(side);
    c[25] = static_cast<std::uint8_t>(type);
    c[26] = static_cast<std::uint8_t>(arg1);
    c[27] = static_cast<std::uint8_t>(arg2);
    return c;
}
Ev event(int type, std::initializer_list<int> conds, int side = 0, std::int32_t value = 0, int flags = 0) {
    Ev e{};
    e[13] = static_cast<std::uint8_t>(type);
    e[15] = static_cast<std::uint8_t>(side);
    put32(&e[8], value);
    int n = 0;
    for (int c : conds) {
        const bool neg = c < 0;
        e[19 + n] = static_cast<std::uint8_t>(neg ? -c - 1 : c);
        e[33 + n] = neg ? 1 : 0;
        ++n;
    }
    e[12] = static_cast<std::uint8_t>(n);
    e[46] = static_cast<std::uint8_t>(flags);
    return e;
}
formats::MisFile mission(std::vector<Co> conds, std::vector<Ev> events) {
    formats::MisFile m;
    m.timeLimit = -1;
    m.extended = true;
    m.extendedConditions = static_cast<int>(conds.size());
    m.extendedEvents = static_cast<int>(events.size());
    m.extConditions = std::move(conds);
    m.extEvents = std::move(events);
    return m;
}
}  // namespace ext

void testExtendedEvents() {
    using namespace ext;
    Fixture f;
    // C0 timer ==5, C1 timer ==10, C2 Check Units (side 1, type tank, tag 7, >= 2), C3 flag,
    // C4 Interval (start 2, every 3 ticks, 3 runs), C5 Timer == 20.
    Co checkTanks = cond(14, 1, 0, 2);
    checkTanks[8] = 1;   // criteria 0: type
    checkTanks[16] = kTank;
    checkTanks[9] = 5;   // criteria 1: tag
    checkTanks[17] = 7;  // (and_or 0 = AND)
    std::vector<Co> conds = {cond(3, 0, 0, 2, 0, 5), cond(3, 0, 0, 2, 0, 10), checkTanks, cond(9),
                             cond(2, 0, 0, 0, 2, 3, 3), cond(3, 0, 0, 2, 0, 20)};
    // E0: Unit Spawn 2 tanks for side 1 at (5,5), tag 7, run once.
    Ev spawn = event(18, {0}, 1, 7, 1);
    spawn[0] = 5; spawn[4] = 5; spawn[14] = 2; spawn[17] = 2;  // amount 2, facing 2
    spawn[47] = kTank; spawn[48] = kTank;
    // E1: when the tanks exist: Set Flag C3 = 1 (side byte = condition index).
    Ev setFlag = event(19, {2}, 3, 1, 1);
    // E2: Interval -> Add Unit (trike) for side 2 at (1, 1 + ...): counts the interval runs via tag.
    Ev addTrike = event(23, {4}, 2, 9);  // value = tag 9
    addTrike[0] = 1; addTrike[4] = 1; addTrike[16] = kTrike;
    addTrike[17] = 1;  // movement: random adjacent
    // E3: at tick 10, Set Unit Property tag (offset 14, byte) := 3 on side 1 tanks with tag 7
    // (filter at data+1: criteria type tag == 7), limit 1 (data[0]).
    Ev setTag = event(55, {1}, 1, 3, 1);
    setTag[14] = 0; setTag[16] = 14; setTag[17] = 0;
    setTag[47] = 1;           // limit 1
    setTag[47 + 1 + 8] = 5;   // criteria type: tag
    setTag[47 + 1 + 16] = 7;  // == 7
    // E4: flag set (C3) AND C5 -> Mission Win; E5 blocked lose (never runs); E6 OR test: unblock nothing.
    Ev win = event(10, {3, 5}, 0, 0, 1);
    Ev lose = event(11, {0}, 0, 0, 2);  // blocked from the start
    std::vector<Ev> events = {spawn, setFlag, addTrike, setTag, win, lose};
    auto make = [&]() {
        auto w = f.world(24, 24);
        WorldTestAccess::loadEvents(*w, mission(conds, events));
        return w;
    };
    auto w = make();
    CHECK(w->extendedEvents());
    auto count = [&](int side, int type, int tag) {
        int n = 0;
        const Side& s = w->sides()[side];
        for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
            if (s.units[i].type == type && (tag < 0 || s.units[i].tag == tag)) ++n;
        return n;
    };
    for (int t = 0; t < 4; ++t) w->tick();
    CHECK(count(1, kTank, -1) == 0);
    w->tick();  // tick 5: spawn
    CHECK(count(1, kTank, 7) == 2);
    w->tick();  // tick 6: Check Units sees them -> flag
    for (int t = 0; t < 4; ++t) w->tick();  // tick 10: tag of one tank -> 3
    CHECK(count(1, kTank, 7) == 1 && count(1, kTank, 3) == 1);
    CHECK(w->gameEndState() == GameEnd::None);
    for (int t = 0; t < 10; ++t) w->tick();  // tick 20: win
    CHECK(w->gameEndState() == GameEnd::Won);
    // Interval: start 2 (+1 off-by-one) -> ticks 3, 7, 11 (period 3 + 1), 3 runs.
    CHECK(count(2, kTrike, 9) == 3);
    std::printf("extended events: spawn/check/flag/property/interval/win ok\n");

    // Save round trip with an extended mission running.
    auto orders = [](World&, std::uint32_t) {};
    auto r = saveRoundTrip(make, 7, 40, orders, 5);
    reportRoundTrip("extended events", r);
}

// Check Tiles with a unit criterion (unit type on the tile) walks the tile's units with GetNextUnitOnTile from the list head.
void testExtendedCheckTilesUnit() {
    using namespace ext;
    Fixture f;
    Co c = cond(17, 8, 0, 1);  // Check Tiles, any side, "at least", amount 1
    c[0] = 5; c[1] = 5; c[2] = 5; c[3] = 5;  // the tile (5,5)
    c[4] = 1;                                // check the position
    c[8] = 15;                               // criterion: tile has a unit of type ...
    c[16] = kTank;
    Co c2 = c;
    c2[16] = kTrike;                         // ... a trike: never
    Ev win = event(10, {0}, 0, 0, 1);
    Ev lose = event(11, {1}, 0, 0, 1);
    auto w = f.world(24, 24);
    WorldTestAccess::loadEvents(*w, mission({c, c2}, {win, lose}));
    for (int t = 0; t < 3; ++t) w->tick();
    CHECK(w->gameEndState() == GameEnd::None);  // nobody there
    w->addUnit(1, kTrike, 6, 5, 6, 5);          // (a trike elsewhere)
    w->addUnit(1, kTank, 5, 5, 5, 5);
    for (int t = 0; t < 3; ++t) w->tick();
    CHECK(w->gameEndState() == GameEnd::Won);  // the tank on (5,5) was found
}

// Data-backed: community missions that need the extended event system (Summers' Solstice
// starts with an empty map; its units come from events). Runs N ticks headlessly and checks
// that events spawn units and that the mission can end.
void testExtendedRealMissions() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR;
    // choice: buildings the player "builds" at tick 10 (FEYS01: the four buildings the mission
    // asks for, which starts its timers and enemy reinforcements); wipe: side whose forces are
    // destroyed afterwards (-1 = the player) and the expected outcome.
    struct Case { const char* map; const char* mis; int ticks; std::vector<int> choice; int wipe; GameEnd expect; };
    for (const Case& c : {Case{"FEYS01V1.MAP", "_FEYS01V1.MIS", 6000, {11, 17, 35, 73}, -1, GameEnd::Lost},
                          Case{"Coalition of Nobles sequel 02.map", "_COALITION OF NOBLES SEQUEL 02.MIS", 6000, {}, 1,
                               GameEnd::Won}}) {
        const std::string mapPath = formats::findFileNoCase(data + "/Missions", c.map);
        const std::string misPath = formats::findFileNoCase(data + "/Missions", c.mis);
        if (mapPath.empty() || misPath.empty()) {
            std::printf("(community mission %s not found: skipping)\n", c.map);
            continue;
        }
        std::string iniPath = mapPath.substr(0, mapPath.rfind('.')) + ".ini";
        const auto ini = formats::loadMissionIni(iniPath);
        const std::string mods = formats::missionModsDataDir(data, ini);
        auto binFile = [&](const std::string& name) { return formats::findOverlayFile(mods, data, "bin", name); };
        const auto map = formats::loadMap(mapPath);
        const auto mis = formats::loadMis(misPath);
        CHECK(mis.extended && !mis.extEvents.empty());
        auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(binFile("Templates.bin")));
        const auto speed = formats::loadSpeed(binFile("SPEED.BIN"));
        const auto armour = formats::loadArmour(binFile("ARMOUR.BIN"));
        const auto builexp = formats::readFile(binFile("BUILEXP.BIN"));
        const auto circles = formats::readFile(binFile("CIRCLES.BIN"));
        const auto vars = formats::loadVars(binFile("VARS.BIN"));
        const auto tileData = formats::loadTileData(binFile("TILEDATA.BIN"));
        const auto tileAtr = formats::loadTileAtr(binFile(mis.tileAttributes + ".BIN"));
        Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
        const int player = ini.sideId >= 0 ? ini.sideId & 7 : 0;
        World w(map, mis, tileAtr, tileData, rules, player);
        CHECK(w.extendedEvents());
        auto totalUnits = [&] {
            int n = 0;
            for (const auto& s : w.sides())
                for (int i = s.firstUnit; i != -1; i = s.nextObject(i)) ++n;
            return n;
        };
        const int units0 = totalUnits();
        int maxUnits = units0, messages = 0, endTick = -1;
        GameEnd end = GameEnd::None;
        for (int k = 0; k < c.ticks; ++k) {
            if (k == 10)
                for (std::size_t n = 0; n < c.choice.size(); ++n) w.addBuilding(player, c.choice[n], 2 + 4 * int(n), 2, false);
            w.tick();
            messages += static_cast<int>(w.messages().size());
            w.clearMessages();
            maxUnits = std::max(maxUnits, totalUnits());
            if (end == GameEnd::None && w.gameEndState() != GameEnd::None) {
                end = w.gameEndState();
                endTick = k + 1;
            }
        }
        std::printf("community mission %s: units %d at start, max %d, %d messages, player units %s, end %s at tick %d\n",
                    c.map, units0, maxUnits, messages, w.unitsExist(player) ? "yes" : "no",
                    end == GameEnd::Won ? "won" : end == GameEnd::Lost ? "lost" : "none", endTick);
        CHECK(maxUnits > units0);  // events spawned units
        CHECK(messages > 0);
        // Scripted end: the mission's own Mission Win / Mission Fail events must be able to fire.
        // Destroy every unit and building of one side and run until the mission reacts.
        if (end == GameEnd::None) {
            Side& me = w.sides()[c.wipe < 0 ? player : c.wipe];
            for (int i = me.firstBuilding; i != -1;) { const int n = me.nextObject(i); w.destroyBuilding(me.buildings[i], true); i = n; }
            for (int i = me.firstUnit; i != -1;) { const int n = me.nextObject(i); w.destroyUnit(me.units[i]); i = n; }
            for (int k = 0; k < 2000 && w.gameEndState() == GameEnd::None; ++k) w.tick();
            std::printf("  after destroying side %d's forces: %s\n", c.wipe < 0 ? player : c.wipe,
                        w.gameEndState() == GameEnd::Lost ? "lost" : w.gameEndState() == GameEnd::Won ? "won" : "no end");
            CHECK(w.gameEndState() == c.expect);
        }
    }
#endif
}

// Data-backed regression: Summers' Solstice S03V2 "Razorback". The Harkonnen ally (side 3, a practice AI) starts with no
// objects and gets an MCV at tick 15000 (UnitSpawn, Interval 1550 + 13450 AND Timer % 750). The vanilla AutoBerserkCheck sent it
// berserk at tick 3, so it SOLD the construction yard right after deploying the MCV (the player lost). With the patch's
// check (never berserk without a first unit / building, and not with an MCV) the yard stays.
void testRazorbackHarkonnenMcv() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR;
    const std::string mapPath = formats::findFileNoCase(data + "/Missions", "FEYS03V2.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/Missions", "_FEYS03V2.MIS");
    if (mapPath.empty() || misPath.empty()) {
        std::printf("(Razorback FEYS03V2 not found: skipping)\n");
        return;
    }
    const auto ini = formats::loadMissionIni(mapPath.substr(0, mapPath.rfind('.')) + ".ini");
    const std::string mods = formats::missionModsDataDir(data, ini);
    auto binFile = [&](const std::string& name) { return formats::findOverlayFile(mods, data, "bin", name); };
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(binFile("Templates.bin")));
    const auto speed = formats::loadSpeed(binFile("SPEED.BIN"));
    const auto armour = formats::loadArmour(binFile("ARMOUR.BIN"));
    const auto builexp = formats::readFile(binFile("BUILEXP.BIN"));
    const auto circles = formats::readFile(binFile("CIRCLES.BIN"));
    const auto vars = formats::loadVars(binFile("VARS.BIN"));
    const auto tileData = formats::loadTileData(binFile("TILEDATA.BIN"));
    const auto tileAtr = formats::loadTileAtr(binFile(mis.tileAttributes + ".BIN"));
    Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const int player = ini.sideId >= 0 ? ini.sideId & 7 : 0;
    World w(map, mis, tileAtr, tileData, rules, player);
    CHECK(w.extendedEvents());
    constexpr int kHarkonnen = 3;
    CHECK(w.sides()[kHarkonnen].unitsBuilt == 0 && w.sides()[kHarkonnen].buildingsBuilt == 0);
    auto buildings = [&] { int n = 0; const Side& s = w.sides()[kHarkonnen]; for (int i = s.firstBuilding; i != -1; i = s.nextObject(i)) ++n; return n; };
    bool deployed = false, sold = false;
    for (int k = 0; k < 15900; ++k) {
        w.tick();
        if (k < 4000 && (k & 255) == 0) CHECK(w.ai(kHarkonnen).b(0x1e) == 0);  // never berserk with nothing built
        if (buildings() > 0) deployed = true;
        if (deployed && buildings() == 0) sold = true;
    }
    CHECK(deployed);   // the AI deployed the MCV
    CHECK(!sold);      // ... and kept the yard
    CHECK(w.ai(kHarkonnen).b(0x1e) == 0);
    std::printf("Razorback: Harkonnen MCV deployed, construction yard kept (%d buildings)\n", buildings());
#endif
}

// D2K_EXT_SCAN=1 (with D2K_TEST_EXT_ONLY): every extended community mission, 3000 ticks
// headless; prints units / messages / early end per mission (a smoke scan, no checks).
void scanExtendedMissions() {
#ifdef D2K_GAME_DATA_DIR
    namespace fs = std::filesystem;
    const std::string data = D2K_GAME_DATA_DIR;
    std::vector<std::string> files;
    for (const auto& e : fs::directory_iterator(data + "/Missions"))
        if (e.path().extension() == ".MIS" && fs::file_size(e.path()) > 68066) files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    for (const auto& misPath : files) {
        const std::string stem = fs::path(misPath).stem().string().substr(1);
        const std::string mapPath = formats::findFileNoCase(data + "/Missions", stem + ".map");
        if (mapPath.empty()) continue;
        const auto ini = formats::loadMissionIni(mapPath.substr(0, mapPath.rfind('.')) + ".ini");
        const std::string mods = formats::missionModsDataDir(data, ini);
        auto binFile = [&](const std::string& name) { return formats::findOverlayFile(mods, data, "bin", name); };
        try {
            const auto map = formats::loadMap(mapPath);
            const auto mis = formats::loadMis(misPath);
            auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(binFile("Templates.bin")));
            const auto speed = formats::loadSpeed(binFile("SPEED.BIN"));
            const auto armour = formats::loadArmour(binFile("ARMOUR.BIN"));
            const auto builexp = formats::readFile(binFile("BUILEXP.BIN"));
            const auto circles = formats::readFile(binFile("CIRCLES.BIN"));
            const auto vars = formats::loadVars(binFile("VARS.BIN"));
            const auto tileData = formats::loadTileData(binFile("TILEDATA.BIN"));
            const auto tileAtr = formats::loadTileAtr(binFile(mis.tileAttributes + ".BIN"));
            Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
            const int player = ini.sideId >= 0 ? ini.sideId & 7 : 0;
            World w(map, mis, tileAtr, tileData, rules, player);
            auto count = [&] { int n = 0; for (const auto& sd : w.sides()) for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) ++n; return n; };
            const int u0 = count();
            int maxU = u0, msgs = 0, endT = -1;
            for (int k = 0; k < 3000; ++k) {
                w.tick();
                msgs += int(w.messages().size());
                w.clearMessages();
                maxU = std::max(maxU, count());
                if (endT < 0 && w.gameEndState() != GameEnd::None) endT = k + 1;
            }
            std::printf("scan %-36s events %4d units %3d -> max %3d, msgs %3d, player %s, end %s@%d\n", stem.c_str(),
                        mis.extendedEvents, u0, maxU, msgs, w.unitsExist(player) || w.buildingsExist(player) ? "alive" : "gone",
                        w.gameEndState() == GameEnd::Won ? "won" : w.gameEndState() == GameEnd::Lost ? "lost" : "-", endT);
        } catch (const std::exception& ex) {
            std::printf("scan %-36s ERROR %s\n", stem.c_str(), ex.what());
        }
    }
#endif
}

// ---- Extended unit queue (not original; re/notes/economy.md §10) ----------------------------
// EcoFixture with the trike moved into the heavy factory group (cost 300, ~12 ticks per unit),
// so the tank (700, 24 ticks) and the trike share one factory queue.
struct AutoQueueFixture : EcoFixture {
    AutoQueueFixture() {
        auto& t = templates->bin.units[kTrike];
        t.ownerHouse = 0xff;
        t.cost = 300;
        t.buildSpeed = 2000;
        t.prereq1BuildingGroup = kGrpHeavy;
        t.prereq1OwnerHouse = 0xff;
        t.prereq2BuildingGroup = -1;
    }
    std::unique_ptr<World> base(int& factory) const {
        auto w = world(40, 40, kBuildRock);
        w->sides()[0].cash = 50000;
        w->addBuilding(0, kYard, 2, 2, true);
        w->addBuilding(0, kWind, 6, 2, true);
        factory = w->addBuilding(0, kHeavy, 10, 10, true);
        w->tick();
        return w;
    }
};

// Ticks and returns the types of the units that left the factory, in order; each new unit is
// sent away so that the exit stays free.
std::vector<int> autoBuilt(World& w, int ticks, std::size_t want = 1000) {
    std::vector<int> out;
    Side& s = w.sides()[0];
    std::vector<bool> seen(kObjectsPerSide, false);
    for (int i = s.firstUnit; i != -1; i = s.nextObject(i)) seen[std::size_t(i)] = true;
    for (int t = 0; t < ticks && out.size() < want; ++t) {
        w.tick();
        for (int i = s.firstUnit; i != -1; i = s.nextObject(i)) {
            if (!seen[std::size_t(i)]) {
                seen[std::size_t(i)] = true;
                out.push_back(s.units[i].type);
            }
            if (s.units[i].state == UnitState::Idle && s.units[i].blockFromY < 18)
                w.orderMove(0, i, 2 + (i % 30), 20 + ((i / 30) % 8) * 2);
        }
    }
    return out;
}

void testAutoQueueCounts() {
    AutoQueueFixture fx;
    int fi = 0;
    auto w = fx.base(fi);
    CHECK(w->orderAutoAdd(0, kTank));
    CHECK(w->orderAutoAdd(0, kTank));
    CHECK(w->orderAutoAdd(0, kTank));
    CHECK(!w->orderAutoAdd(0, kMcv));  // not on the sidebar
    w->tick();
    AutoQueueState st = w->autoQueueFor(0, kTank);
    CHECK(st.count == 3 && !st.infinite && st.position == 0);
    CHECK(w->unitQueueFor(0, kTank).active);  // the first one started
    CHECK(w->orderAutoAdd(0, kTank, 10));     // Shift+click
    w->tick();
    CHECK(w->autoQueueFor(0, kTank).count == 13);
    CHECK(w->orderAutoRemove(0, kTank));      // Ctrl+right: one fewer
    w->tick();
    CHECK(w->autoQueueFor(0, kTank).count == 12);
    CHECK(w->orderAutoAdd(0, kTank, 500));    // capped
    w->tick();
    CHECK(w->autoQueueFor(0, kTank).count == kAutoMaxCount);
    CHECK(w->orderAutoInfinite(0, kTank));    // right click: infinite
    w->tick();
    st = w->autoQueueFor(0, kTank);
    CHECK(st.infinite && st.count == 1);
    CHECK(w->orderAutoAdd(0, kTank));         // no effect on an infinite type
    w->tick();
    CHECK(w->autoQueueFor(0, kTank).infinite);
    // Shift+click = ten single clicks (same state afterwards).
    int f1 = 0, f2 = 0;
    auto a = fx.base(f1), b = fx.base(f2);
    a->orderAutoAdd(0, kTrike, 10);
    for (int i = 0; i < 10; ++i) b->orderAutoAdd(0, kTrike);
    for (int k = 0; k < 50; ++k) { a->tick(); b->tick(); }
    CHECK(a->autoQueueFor(0, kTrike).count == b->autoQueueFor(0, kTrike).count);
    CHECK(a->autoQueueFor(0, kTrike).count > 0 && a->autoQueueFor(0, kTrike).count < 10);
    CHECK(a->credits(0) == b->credits(0) && a->sides()[0].autoQueue.size() == 1);
    std::printf("auto queue: counts ok (tank %d, trike after 50 ticks %d)\n", w->autoQueueFor(0, kTank).count,
                a->autoQueueFor(0, kTrike).count);
}

void testAutoQueueOrder() {
    AutoQueueFixture fx;
    auto seq = [](const std::vector<int>& v) {
        std::string r;
        for (int t : v) r += t == kTank ? 'K' : t == kTrike ? 'T' : '?';
        return r;
    };
    {  // FIFO across types: 2 tanks chosen first, then 2 trikes (then one more tank click)
        int fi = 0;
        auto w = fx.base(fi);
        w->orderAutoAdd(0, kTank);
        w->orderAutoAdd(0, kTrike);
        w->orderAutoAdd(0, kTrike);
        w->orderAutoAdd(0, kTank);  // adds to the tank entry (keeps its place)
        const std::string r = seq(autoBuilt(*w, 2000, 4));
        CHECK(r == "KKTT");
        CHECK(w->sides()[0].autoQueue.empty());
        std::printf("auto queue: FIFO %s\n", r.c_str());
    }
    {  // two infinite types alternate
        int fi = 0;
        auto w = fx.base(fi);
        w->orderAutoInfinite(0, kTank);
        w->orderAutoInfinite(0, kTrike);
        const std::string r = seq(autoBuilt(*w, 3000, 6));
        CHECK(r == "KTKTKT");
        std::printf("auto queue: two infinite %s\n", r.c_str());
    }
    {  // infinite first, then a finite type: the finite one is finished, then the infinite resumes
        int fi = 0;
        auto w = fx.base(fi);
        w->orderAutoInfinite(0, kTank);
        w->orderAutoAdd(0, kTrike, 2);
        const std::string r = seq(autoBuilt(*w, 3000, 6));
        CHECK(r == "KTTKKK");
        std::printf("auto queue: mixed %s\n", r.c_str());
    }
    {  // finite first, then infinite: the finite count is used up first
        int fi = 0;
        auto w = fx.base(fi);
        w->orderAutoAdd(0, kTrike, 3);
        w->orderAutoInfinite(0, kTank);
        const std::string r = seq(autoBuilt(*w, 3000, 5));
        CHECK(r == "TTTKK");
        std::printf("auto queue: finite then infinite %s\n", r.c_str());
    }
}

void testAutoQueueCancel() {
    AutoQueueFixture fx;
    {  // right click on an infinite type cancels it: refund progress * cost / 0x5a00
        int fi = 0;
        auto w = fx.base(fi);
        const int c0 = w->credits(0);
        w->orderAutoInfinite(0, kTank);
        for (int k = 0; k < 9; ++k) w->tick();
        const QueueState q = w->unitQueueFor(0, kTank);
        CHECK(q.active && q.paid > 0);
        w->orderAutoInfinite(0, kTank);
        for (int k = 0; k < 100; ++k) w->tick();
        CHECK(!w->unitQueueFor(0, kTank).active && w->sides()[0].autoQueue.empty());
        CHECK(w->credits(0) == c0 - q.paid + q.progress * 700 / 0x5a00);
    }
    {  // queued-but-unstarted units cost nothing; removing the last one cancels with a refund
        int fi = 0;
        auto w = fx.base(fi);
        const int c0 = w->credits(0);
        w->orderAutoAdd(0, kTank, 5);
        for (int k = 0; k < 6; ++k) w->tick();
        for (int i = 0; i < 4; ++i) w->orderAutoRemove(0, kTank);
        w->tick();
        CHECK(w->autoQueueFor(0, kTank).count == 1 && w->unitQueueFor(0, kTank).active);
        const QueueState q = w->unitQueueFor(0, kTank);
        const Side& s0 = w->sides()[0];  // (payments reach cash/spice through the drips)
        CHECK(s0.cash + s0.spice + s0.cashDrip + s0.spiceDrip == c0 - q.paid);  // only the unit in production is paid
        w->orderAutoRemove(0, kTank);
        for (int k = 0; k < 100; ++k) w->tick();
        CHECK(!w->unitQueueFor(0, kTank).active && w->autoQueueFor(0, kTank).count == 0);
        CHECK(w->credits(0) == c0 - q.paid + q.progress * 700 / 0x5a00);
    }
    {  // Ctrl+right on an infinite type: the unit in production is finished, then it stops
        int fi = 0;
        auto w = fx.base(fi);
        w->orderAutoInfinite(0, kTrike);
        w->tick();
        w->tick();
        w->orderAutoRemove(0, kTrike);
        const auto built = autoBuilt(*w, 400);
        CHECK(built.size() == 1 && w->sides()[0].autoQueue.empty() && !w->unitQueueFor(0, kTrike).active);
    }
    {  // no money: production waits (progressive payment stalls), resumes with credits
        int fi = 0;
        auto w = fx.base(fi);
        Side& s = w->sides()[0];
        s.cash = 0;
        s.spice = 0;
        w->orderAutoAdd(0, kTrike, 2);
        for (int k = 0; k < 50; ++k) w->tick();
        CHECK(w->unitQueueFor(0, kTrike).active && w->unitQueueFor(0, kTrike).progress == 0);
        CHECK(!w->unitQueueFor(0, kTrike).onHold && w->autoQueueFor(0, kTrike).count == 2);
        s.cash = 1000;
        CHECK(autoBuilt(*w, 400).size() == 2);
    }
    {  // factory destroyed: the group's queue is cleared and nothing more is paid
        int fi = 0;
        auto w = fx.base(fi);
        w->orderAutoAdd(0, kTank, 5);
        w->orderAutoInfinite(0, kTrike);
        for (int k = 0; k < 5; ++k) w->tick();
        w->destroyBuilding(w->sides()[0].buildings[fi], true);
        for (int k = 0; k < 400; ++k) w->tick();
        const int c1 = w->credits(0);
        for (int k = 0; k < 200; ++k) w->tick();
        CHECK(w->sides()[0].autoQueue.empty() && w->unitQueues(0).empty() && w->credits(0) == c1);
    }
    std::printf("auto queue: cancel / refunds / no money / factory lost ok\n");
}

void testAutoQueueSaveRoundTrip() {
    AutoQueueFixture f;
    auto make = [&]() {
        int fi = 0;
        return f.base(fi);
    };
    auto orders = [](World& w, std::uint32_t step) {
        if (step == 3) {
            w.orderAutoAdd(0, kTank, 3);
            w.orderAutoInfinite(0, kTrike);
        }
        if (step == 70) w.orderAutoAdd(0, kTank, 10);  // pending at the save point
        if (step == 500) w.orderAutoRemove(0, kTank);
        if (step == 900) w.orderAutoInfinite(0, kTrike);  // cancel
        if (step == 1000) w.orderAutoInfinite(0, kTank);
        // send the finished units away so that the factory exit stays free
        Side& s = w.sides()[0];
        if (step % 20 == 0)
            for (int i = s.firstUnit, k = 0; i != -1; i = s.nextObject(i), ++k)
                if (s.units[i].state == UnitState::Idle) w.orderMove(0, i, 2 + k % 30, 20 + (k / 30) * 2);
    };
    reportRoundTrip("auto queue", saveRoundTrip(make, 70, 1500, orders, 50));
}

// "Play as any side" (not original; docs/play-as.md): Atreides mission 9a played as the
// Emperor's Sardaukar (side 3). The chosen side has no AI, the Atreides (side 0) get one from
// their .MIS block and play; outcome rules; save/load round trip.
// Menu key routing (platform/key_routing.hpp): Backspace while typing never means "back" (it closed the lobby).
void testKeyRouting() {
    using d2k::platform::keyIsBack;
    CHECK(keyIsBack(0x1B, false) && keyIsBack(0x1B, true));
    CHECK(keyIsBack(0x08, false));
    CHECK(!keyIsBack(0x08, true));
    CHECK(!keyIsBack(0x61, false));
}

// The co-op briefing phase (net/lobby.hpp): everybody done -> the host starts; one not done -> no start;
// the host may force-start; a cancelled phase clears the marks. Over the loopback.
void testLobbyBriefing() {
    net::LoopbackNetwork netw(5);
    net::LoopbackTransport t0(netw), t1(netw), t2(netw);
    std::uint64_t now = 1000;
    netw.setTime(now);
    net::LobbySettings set;
    set.mode = net::LobbyMode::CoopCampaign;
    set.mission = "A1V1.MAP";
    set.missionSide = 0;
    set.briefing = true;
    net::LobbyPlayer hostRow;
    hostRow.name = "Host";
    net::LobbyHost host(t0, set, hostRow, 7);
    net::LobbyClient c1(t1, t0.node(), "Ann", 7, now), c2(t2, t0.node(), "Bob", 7, now);
    c1.autoReady = c2.autoReady = true;
    auto pump = [&](int ms) {
        for (int i = 0; i < ms / 5; ++i) {
            now += 5;
            netw.setTime(now);
            host.poll(now);
            c1.poll(now);
            c2.poll(now);
        }
    };
    pump(1500);
    CHECK(host.state().players.size() == 3 && net::lobbyBlocker(host.state()).empty());
    CHECK(host.beginBriefing() && host.state().briefPhase);
    pump(600);
    CHECK(c1.lobby().briefPhase && c2.lobby().briefPhase);  // the clients see the phase
    CHECK(!net::briefingComplete(host.state()) && net::briefingWaitingFor(host.state()).size() == 3);
    host.hostBriefed();
    c1.mine().briefDone = true;
    c1.changed();
    pump(800);
    CHECK(!net::briefingComplete(host.state()));  // Bob is still reading: no start
    CHECK(net::briefingWaitingFor(host.state()) == std::vector<std::string>{"Bob"});
    c2.mine().briefDone = true;
    c2.changed();
    pump(800);
    CHECK(net::briefingComplete(host.state()));  // everybody done: the host's frame starts the game
    // A cancelled phase clears the marks; with the rule off there is no phase.
    host.cancelBriefing();
    pump(600);
    CHECK(!host.state().briefPhase && !c1.lobby().briefPhase && !c1.mine().briefDone);
    CHECK(host.beginBriefing());
    pump(300);
    host.hostBriefed();
    pump(300);
    CHECK(!net::briefingComplete(host.state()));
    CHECK(!host.start(99, 0) && !host.started());  // no forced start while the others read
    c1.mine().briefDone = c2.mine().briefDone = true;
    c1.changed();
    c2.changed();
    pump(800);
    CHECK(host.start(99, 0) && host.started());
    pump(600);
    CHECK(c1.state() == net::LobbyClient::State::Started && c2.state() == net::LobbyClient::State::Started);
}

// "3D resolution: Auto" (platform/resolution3d.hpp): the cap by pixel count, fixed shares, and the
// dynamic steps (down while GPU-bound and slow, back up after steady frames, never above the cap).
void testResolution3D() {
    using d2k::platform::Resolution3D;
    CHECK(Resolution3D::cap(1728 * 2, 1050 * 2, 4) <= 1.0f);
    CHECK(Resolution3D::cap(1280, 800, 4) == 1.0f);
    const float big = Resolution3D::cap(5120, 1924, 4);
    CHECK(big < 1.0f && big >= Resolution3D::kMin);
    CHECK(Resolution3D::cap(5120, 1924, 1) >= big);
    Resolution3D r;
    CHECK(r.update(75, 5120, 1924, 4, 30, 2, 10, true) == 0.75f);
    Resolution3D a;
    float s = a.update(0, 5120, 1924, 4, 10, 2, 10, false);
    CHECK(s == big);
    for (int i = 0; i < 200; ++i) s = a.update(0, 5120, 1924, 4, 20, 2, 10, true);  // GPU-bound, 50 fps
    CHECK(s < big && s >= Resolution3D::kMin);
    const float low = s;
    for (int i = 0; i < 200; ++i) s = a.update(0, 5120, 1924, 4, 20, 19, 10, true);  // CPU-bound: no change
    CHECK(s == low);
    for (int i = 0; i < 3000; ++i) s = a.update(0, 5120, 1924, 4, 10, 2, 10, true);  // at the rate: back up
    CHECK(s > low && s <= big);
}

// The main loop's frame cap (platform/frame_pacing.hpp): under VSync always just above the display's rate (a
// composited present does not always wait), a lower limit exactly, Unlimited none.
void testFramePace() {
    using d2k::platform::framePace;
    using d2k::platform::FramePace;
    FramePace p = framePace(-1, true, 100.0f);  // Display refresh + VSync
    CHECK(p.hz > 100.0f && p.hz < 103.0f && !p.precise && p.why == FramePace::Why::VsyncCap);
    p = framePace(120, true, 100.0f);  // a limit above the display's rate: still the display's
    CHECK(p.hz > 100.0f && p.hz < 103.0f && !p.precise);
    p = framePace(60, true, 120.0f);  // below it: exactly the limit
    CHECK(p.hz == 60.0f && p.precise && p.why == FramePace::Why::Limit);
    p = framePace(0, true, 100.0f);  // Unlimited
    CHECK(p.hz == 0.0f && p.why == FramePace::Why::None);
    p = framePace(-1, false, 100.0f);  // VSync off: the display's rate, precisely
    CHECK(p.hz == 100.0f && p.precise);
    p = framePace(-1, false, 0.0f);  // ... unknown
    CHECK(p.hz == 144.0f && p.why == FramePace::Why::Unknown);
    p = framePace(240, false, 100.0f);
    CHECK(p.hz == 240.0f && p.precise);
}

// The 3D light grid (render3d/lights.hpp): every light that reaches a ground / model point is listed in that
// point's cell (the shaders visit only those), spot footprints included, and the per-cell cap keeps the first.
void testLightGrid() {
    using namespace d2k::render3d;
    std::uint32_t seed = 12345;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 8) / float(1u << 24);
    };
    std::vector<GridLight> lights;
    for (int i = 0; i < 300; ++i) {
        GridLight g;
        g.posRadius[0] = 200 + rnd() * 3000;
        g.posRadius[2] = 100 + rnd() * 1500;
        g.posRadius[1] = 4 + rnd() * 20;
        g.posRadius[3] = 20 + rnd() * 100;
        g.color[0] = g.color[1] = g.color[2] = 1;
        if (i % 2) {  // a headlight: mostly level, tilted down
            const float a = rnd() * 6.2832f, ahead = g.posRadius[3] * 0.45f, drop = g.posRadius[1];
            const float l = std::sqrt(ahead * ahead + drop * drop);
            g.spot[0] = std::sin(a) * ahead / l;
            g.spot[1] = -drop / l;
            g.spot[2] = -std::cos(a) * ahead / l;
            g.spot[3] = std::cos(0.42f * 1.15f + rnd() * 0.2f);
            g.boundSpot();
        } else {
            g.boundSphere();
        }
        lights.push_back(g);
    }
    LightGrid grid;
    grid.build(lights, 255);
    CHECK(grid.lights == 300);
    CHECK(grid.droppedEntries == 0);
    CHECK(grid.words.size() % 4 == 0);
    PointLightsU u;
    grid.place(u);
    CHECK(u.info[0] == 300.0f);
    int missing = 0, reached = 0;
    std::vector<int> listed;
    for (int k = 0; k < 20000; ++k) {
        const float x = 100 + rnd() * 3300, z = rnd() * 1800, y = rnd() * 24;
        listed.clear();
        grid.forPoint(x, z, [&](int i) { listed.push_back(i); });
        for (int i = 0; i < int(lights.size()); ++i) {
            const GridLight& g = lights[std::size_t(i)];
            const float dx = g.posRadius[0] - x, dy = g.posRadius[1] - y, dz = g.posRadius[2] - z;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 >= g.posRadius[3] * g.posRadius[3]) continue;
            if (g.spot[3] > -1.5f) {
                const float d = std::sqrt(std::max(d2, 1e-4f));
                if (-(dx * g.spot[0] + dy * g.spot[1] + dz * g.spot[2]) / d <= g.spot[3]) continue;
            }
            ++reached;
            if (std::find(listed.begin(), listed.end(), i) == listed.end()) ++missing;
        }
    }
    CHECK(reached > 1000);
    CHECK(missing == 0);
    // Spot footprints are smaller than their spheres (fewer cells to visit).
    {  // a tank's headlight as Renderer3D makes it: 80 px beam, lamp 6 px up, aimed 40 px ahead
        GridLight h;
        h.posRadius[3] = 88;
        const float l = std::sqrt(40.0f * 40.0f + 8.0f * 8.0f);
        h.spot[0] = 40.0f / l;
        h.spot[1] = -8.0f / l;
        h.spot[3] = std::cos(0.42f * 1.15f);
        h.boundSpot();
        CHECK(h.br < 0.8f * h.posRadius[3] && h.bx > 0);
    }
    // A full cell keeps the first lights (priority order).
    std::vector<GridLight> same(10);
    for (auto& g : same) {
        g.posRadius[0] = 500;
        g.posRadius[2] = 500;
        g.posRadius[3] = 10;
        g.boundSphere();
    }
    grid.build(same, 4);
    listed.clear();
    grid.forPoint(500, 500, [&](int i) { listed.push_back(i); });
    CHECK(listed.size() == 4 && listed[0] == 0 && listed[3] == 3);
    CHECK(grid.droppedEntries > 0);
    grid.build({});
    CHECK(grid.lights == 0 && grid.words.empty());
}

void testPlayAs() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    const std::string mapPath = formats::findFileNoCase(data + "/Missions", "A9V1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_A9V1.MIS");
    if (mapPath.empty() || misPath.empty() || formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) {
        std::printf("(game data not found: play-as test skipped)\n");
        return;
    }
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    constexpr int kAtreides = 0, kSardaukar = 3;
    CHECK(mis.houseId[kSardaukar] == 3);
    const auto counts = sideObjectCounts(map, tileData);
    CHECK(counts[kAtreides] > 0 && counts[kSardaukar] > 0);

    // Normal start: unchanged.
    {
        World w(map, mis, tileAtr, tileData, rules, kAtreides);
        CHECK(!w.playAs() && w.scriptSide() == kAtreides);
        CHECK(!w.ai(kAtreides).enabled() && w.ai(kSardaukar).enabled());
        World w2(map, mis, tileAtr, tileData, rules, kAtreides, kAtreides);  // same side = normal
        CHECK(!w2.playAs() && worldStateHash(w) == worldStateHash(w2));
    }
    auto make = [&]() { return std::make_unique<World>(map, mis, tileAtr, tileData, rules, kSardaukar, kAtreides); };
    {
        auto w = make();
        CHECK(w->playAs() && w->mySide() == kSardaukar && w->scriptSide() == kAtreides);
        CHECK(!w->ai(kSardaukar).enabled() && w->ai(kAtreides).enabled());
        // The former player's starting units guard (computer side), the chosen side's stay idle.
        const Side& at0 = w->sides()[kAtreides];
        const int built0 = at0.unitsBuilt + at0.buildingsBuilt;
        int busyMax = 0;
        for (int t = 0; t < 6000 && w->gameEndState() == GameEnd::None; ++t) {
            w->tick();
            if (t % 100 == 0) {
                int busy = 0;
                for (int i = at0.firstUnit; i != -1; i = at0.nextObject(i))
                    busy += at0.units[i].state != UnitState::Idle && at0.units[i].state != UnitState::Guarding;
                busyMax = std::max(busyMax, busy);
            }
        }
        const int built = at0.unitsBuilt + at0.buildingsBuilt - built0;
        std::printf("play as: A9V1 as the Sardaukar, %u ticks: Atreides AI built %d, up to %d units busy, end state %d\n",
                    w->gameTicks(), built, busyMax, int(w->gameEndState()));
        CHECK(built > 0 || busyMax > 0);  // the Atreides AI acts
    }
    // Mission Win / Fail events decide for the Atreides: inverted for their enemy.
    {
        auto w = make();
        WorldTestAccess::missionOutcome(*w, true);  // "Mission Win" (Atreides succeeded)
        CHECK(w->gameEndState() == GameEnd::Lost);
        auto w2 = make();
        WorldTestAccess::missionOutcome(*w2, false);  // "Mission Fail"
        CHECK(w2->gameEndState() == GameEnd::Won);
    }
    // Elimination: nothing left -> lost; no hostile side left -> won.
    {
        auto w = make();
        WorldTestAccess::checkPlayAsEnd(*w);
        CHECK(w->gameEndState() == GameEnd::None);
        WorldTestAccess::setExists(*w, kSardaukar, false, false);
        WorldTestAccess::checkPlayAsEnd(*w);
        CHECK(w->gameEndState() == GameEnd::Lost);
        auto w2 = make();
        WorldTestAccess::checkPlayAsEnd(*w2);  // sees the hostile sides
        for (int s = 0; s < kMaxSides; ++s)
            if (s != kSardaukar && (w2->diplomacy(kSardaukar, s) == 1 || w2->diplomacy(s, kSardaukar) == 1))
                WorldTestAccess::setExists(*w2, s, false, false);
        WorldTestAccess::checkPlayAsEnd(*w2);
        CHECK(w2->gameEndState() == GameEnd::Won);
    }
    reportRoundTrip("A9V1 played as the Sardaukar",
                    saveRoundTrip(make, 2000, 3000, [](World& w, std::uint32_t step) { scriptedOrders(w, 3, step); }));
#endif
}

// ---------------------------------------------------------------------------------------
// OpenD2K's own missions: the groundwork the Emperor campaign stands on (docs/emperor-campaign.md
// 1.3 gaps G1 / G4 / G6 and section 7 "Phase 0"; the built-in mission loader G5 is in formats_test).

// G1 (synthetic: runs without game data). Extended events 44 / 43 / 42 put another unit type into
// a starport slot at tick 10. The price table is per unit type and only the listed types are
// re-rolled, so without Set Starport Cost "default cost" the swapped-in type is free until the
// next re-roll; with it the price is the template cost, later cost - 1..25 % like any other. The
// stock is what the script says, and the frigate lands the infantry like any cargo.
void testStarportSlotSwap() {
    using namespace ext;
    PortFixture fx;
    fx.templates->bin.units[kInfantry].cost = 120;
    fx.templates->bin.units[kInfantry].ownerHouse = 0xff;
    auto start = [&](bool defaultCost) {
        auto w = fx.world(40, 40, kBuildRock);
        w->sides()[0].cash = 5000;
        w->addBuilding(0, kPort, 20, 6, true);
        WorldTestAccess::initStarport(*w, 0);
        Ev swap = event(44, {0});   // Change Starport Unit: slot 1 (the trike's) := infantry
        swap[14] = 1;
        swap[16] = kInfantry;
        Ev cost = event(43, {0});   // Set Starport Cost: default cost
        cost[16] = kInfantry;
        cost[18] = 1;
        Ev stock = event(42, {0}, 0, 3);  // Set Starport Stock: := 3
        stock[16] = kInfantry;
        std::vector<Ev> events = {swap, stock};
        if (defaultCost) events.push_back(cost);
        WorldTestAccess::loadEvents(*w, mission({cond(3, 0, 0, 2, 0, 10)}, events));  // Timer == 10
        return w;
    };
    {
        auto w = start(true);
        Side& s = w->sides()[0];
        for (int t = 0; t < 9; ++t) w->tick();
        CHECK(s.starportTypes[0] == kTank && s.starportTypes[1] == kTrike);
        w->tick();  // tick 10: the three events
        CHECK(s.starportTypes[0] == kTank && s.starportTypes[1] == kInfantry);
        const auto opts = w->starportUnits(0);
        CHECK(opts.size() == 8 && opts[1].type == kInfantry && opts[1].price == 120 && opts[1].stock == 3 && opts[1].available);
        CHECK(w->orderStarportPick(0, kInfantry) && w->orderStarportPick(0, kInfantry));
        w->tick();
        CHECK(s.starportOrdered[kInfantry] == 2 && s.starportStock[kInfantry] == 1 && s.starportSpent == 240);
        CHECK(w->orderStarportPurchase(0));
        int t = 0;
        for (; t < 6000 && !(countUnits(s, kInfantry) == 2 && countUnits(s, kFrigateU) == 0); ++t) w->tick();
        CHECK(countUnits(s, kInfantry) == 2 && !w->starportBusy(0));
        for (int k = 0; k < 300; ++k) w->tick();  // the drip pays out
        CHECK(w->credits(0) == 5000 - 240);
        // The next re-roll (every starportUpdateDelay ticks) prices it like any listed type.
        while (w->gameTicks() < 2 * w->vars().starportUpdateDelay + 200) w->tick();
        const int p = s.starportPrice[kInfantry];
        CHECK(p >= 90 && p <= 119);
        CHECK(s.starportStock[kInfantry] >= 1 && s.starportStock[kInfantry] <= 5);
        std::printf("starport slot swap: infantry in slot 1 at cost 120, 2 bought and landed after %d ticks, later price %d\n", t, p);
    }
    {
        auto w = start(false);
        for (int t = 0; t < 10; ++t) w->tick();
        CHECK(w->starportUnits(0)[1].type == kInfantry && w->starportUnits(0)[1].price == 0);  // free without event 43
    }
}

// G4 (synthetic). Income without a refinery is the extended Set Cash event with the operation
// "add" on an Interval, here while a building stands. (Transfer Credits, type 40, only moves
// credits between spice storage and cash: the total does not change.)
void testStipendEvent() {
    using namespace ext;
    EcoFixture fx;
    auto w = fx.world(24, 24, kBuildRock);
    Side& s = w->sides()[0];
    s.cash = 1000;
    const int wind = w->addBuilding(0, kWind, 4, 4, true);
    Ev pay = event(8, {0, 1}, 0, 500);   // Set Cash side 0: add 500
    pay[17] = 1;
    Ev transfer = event(40, {2}, 0, 300);  // Transfer Credits side 0: value to spice (storage)
    transfer[17] = 4;
    WorldTestAccess::loadEvents(*w, mission({cond(2, 0, 0, 0, 49, 49, 0),   // Interval: ticks 50, 100, 150, ...
                                             cond(0, 0, kWind),             // Building Exists (side 0, wind trap)
                                             cond(3, 0, 0, 2, 0, 20)},      // Timer == 20
                                            {pay, transfer}));
    auto total = [&] { return s.cash + s.cashDrip + s.spice + s.spiceDrip; };
    for (int t = 0; t < 49; ++t) w->tick();
    CHECK(total() == 1000);   // (the transfer at tick 20 gave nothing)
    w->tick();                // tick 50
    CHECK(total() == 1500);
    for (int t = 0; t < 50; ++t) w->tick();
    CHECK(total() == 2000);   // tick 100
    w->destroyBuilding(s.buildings[wind], true);
    for (int t = 0; t < 120; ++t) w->tick();
    CHECK(total() == 2000);   // no building, no stipend
    for (int t = 0; t < 400; ++t) w->tick();
    CHECK(w->credits(0) == 2000 && s.cashDrip == 0);  // paid out as cash
}

// G6 (synthetic). The player starts with nothing on the map: the mission does not end at tick 1
// (the side only gets its place in the defeat order, a score record); Change Viewport at tick 1
// asks the frontend for the start view; the first squad comes by carryall; the lose condition is
// guarded by a flag that is set once units exist.
void testEmptySideStart() {
    using namespace ext;
    EcoFixture fx;
    auto w = fx.world(40, 40, kBuildRock);
    w->addBuilding(1, kYard, 30, 30, true);  // the enemy, far away
    Ev view = event(31, {0});         // Change Viewport: centred on tile 12,10
    view[0] = 12;
    view[4] = 10;
    Ev drop = event(0, {1}, 0);       // Reinforcement for side 0: three infantry at 12,10
    drop[0] = 12;
    drop[4] = 10;
    drop[14] = 3;
    drop[47] = drop[48] = drop[49] = kInfantry;
    Ev landed = event(19, {-3}, 3, 1, 1);  // Set Flag C3 := 1 once units exist (!C2), run once
    Ev lose = event(11, {3, 2});            // Mission Fail: landed and no unit left
    WorldTestAccess::loadEvents(*w, mission({cond(3, 0, 0, 2, 0, 1), cond(3, 0, 0, 2, 0, 5), cond(6, 0), cond(9)},
                                            {view, drop, landed, lose}));
    const Side& s = w->sides()[0];
    CHECK(s.firstUnit == -1 && s.firstBuilding == -1 && !w->unitsExist(0) && !w->buildingsExist(0));
    w->tick();
    CHECK(w->extUiRequests().viewport && w->extUiRequests().viewportCentred);
    CHECK(w->extUiRequests().viewportX == 12 * 32 + 16 && w->extUiRequests().viewportY == 10 * 32 + 16);
    int landedAt = -1;
    for (int t = 0; t < 1500 && landedAt < 0; ++t) {
        w->tick();
        CHECK(w->gameEndState() == GameEnd::None);  // an empty side is not a lost mission
        if (countUnits(s, kInfantry) == 3) landedAt = static_cast<int>(w->gameTicks());
    }
    CHECK(landedAt > 5);
    for (int t = 0; t < 40; ++t) w->tick();  // the existence flags of a side refresh every 16 ticks
    CHECK(w->unitsExist(0) && w->gameEndState() == GameEnd::None);
    Side& ms = w->sides()[0];
    for (int i = ms.firstUnit; i != -1;) {
        const int n = ms.nextObject(i);
        if (ms.units[i].type == kInfantry) w->destroyUnit(ms.units[i]);
        i = n;
    }
    for (int t = 0; t < 400 && w->gameEndState() == GameEnd::None; ++t) w->tick();
    CHECK(w->gameEndState() == GameEnd::Lost);
    std::printf("empty side start: view request at tick 1, squad on the ground at tick %d, lost only after it died\n", landedAt);
}

// The Emperor campaign's two prototypes on the player's own maps (data-backed; skipped without the
// game data or the campaigns folder): the Sardaukar icon rule, E5 "Port of Call" (the Guild's
// catalogue, buying Sardaukar, the stipend) and E2a "No Witnesses" (empty seat, clock, win / lose),
// each mission inside the band of its number (docs/emperor-campaign.md 5.1), and a save round trip.
void testEmperorCampaign() {
#if defined(D2K_GAME_DATA_DIR) && defined(D2K_CAMPAIGNS_DIR)
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin", camp = std::string(D2K_CAMPAIGNS_DIR) + "/emperor";
    const formats::MissionFiles e5 = formats::findBuiltinMission(data, {camp}, "E5V1");
    const formats::MissionFiles e2 = formats::findBuiltinMission(data, {camp}, "E2V1");
    const formats::MissionFiles e1 = formats::findBuiltinMission(data, {camp}, "E1V1");
    const formats::MissionFiles e3 = formats::findBuiltinMission(data, {camp}, "E3V1");
    const formats::MissionFiles e4 = formats::findBuiltinMission(data, {camp}, "E4V1");
    if (e4.mis.empty() || e4.map.empty() || e5.mis.empty() || e5.map.empty() || e2.mis.empty() || e2.map.empty() || e1.mis.empty() || e1.map.empty() ||
        e3.mis.empty() || e3.map.empty() || formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) {
        std::printf("(game data or campaigns/emperor not found: Emperor campaign tests skipped)\n");
        return;
    }
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto& T = templates->bin;
    auto unitNamed = [&](const char* name) {
        for (int i = 0; i < T.unitCount; ++i)
            if (templates->unitName(i) == name) return i;
        return -1;
    };
    auto buildingNamed = [&](const char* name) {
        for (int i = 0; i < T.buildingCount; ++i)
            if (templates->buildingName(i) == name) return i;
        return -1;
    };
    const int kSard = unitNamed("SARDAUKAR"), kLight = unitNamed("LIGHT INF"), kTrooper = unitNamed("TROOPER"),
              kTrikeU = unitNamed("TRIKE"), kQuad = unitNamed("QUAD"), kHarvester = unitNamed("HARVESTER"),
              kTankH = unitNamed("HARKONNEN COMBAT TANK"), kMcvU = unitNamed("MCV"), kMissile = unitNamed("MISSILE TANK"),
              kSiege = unitNamed("SIEGE TANK"), kCarryall = unitNamed("CARRYALL2");  // (the last version of its group)
    const int kBarracksH = buildingNamed("HARKONNEN BARRACKS"), kPalace = buildingNamed("IMPERIAL PALACE"),
              kPortH = buildingNamed("HARKONNEN STAR PORT"), kYardH = buildingNamed("HARKONNEN CONSTRUCTION YARD"),
              kYardI = buildingNamed("IMPERIAL CONSTRUCTION YARD"), kWindH = buildingNamed("HARKONNEN WIND TRAP"),
              kRefineryH = buildingNamed("HARKONNEN REFINERY");
    CHECK(kYardI >= 0 && kWindH >= 0 && kRefineryH >= 0);
    CHECK(kSard >= 0 && kLight >= 0 && kTrooper >= 0 && kBarracksH >= 0 && kPalace >= 0 && kPortH >= 0 && kYardH >= 0);
    if (kSard < 0 || kBarracksH < 0 || kPalace < 0 || kPortH < 0 || kYardH < 0) return;
    constexpr int kEmperor = 3;

    // --- The Sardaukar icon (stock Templates.bin, house 3): on the barracks strip with a barracks
    // and an Imperial palace at tech 5; not at tech 4; not without either building.
    {
        auto strip = [&](int tech, bool barracks, bool palace) {
            World w(40, 40, rules, kEmperor);  // (an empty map: side s plays house s)
            w.sides()[kEmperor].techLevel = tech;
            if (barracks) w.addBuilding(kEmperor, kBarracksH, 4, 4, false);
            if (palace) w.addBuilding(kEmperor, kPalace, 12, 4, false);
            w.updateIcons(kEmperor);
            for (const BuildOption& o : w.buildableUnits(kEmperor))
                if (o.type == kSard) return o.cost;
            return -1;
        };
        CHECK(strip(5, true, true) == 120);
        CHECK(strip(8, true, true) == 120);
        CHECK(strip(4, true, true) == -1);
        CHECK(strip(5, true, false) == -1);
        CHECK(strip(5, false, true) == -1);
    }

    // --- The tool's "InitAI defaults" block is the engine's (tools/mission/ai_fields.py mirrors
    // World::aiDefaults): a side our specs do not mention has exactly the engine's block.
    const auto mis5 = formats::loadMis(e5.mis);
    const auto mis2 = formats::loadMis(e2.mis);
    const auto mis1 = formats::loadMis(e1.mis);
    const auto mis3 = formats::loadMis(e3.mis);
    const auto mis4 = formats::loadMis(e4.mis);
    {
        World empty(8, 8, rules);
        for (const auto* mis : {&mis5, &mis2, &mis1, &mis3, &mis4})
            for (int s : {5, 6}) CHECK(mis->aiSegments[std::size_t(s)] == empty.ai(s).raw);
    }

    // --- Every mission inside the band of its number (docs/emperor-campaign.md 5.1): the computer
    // players' timing values and the scripted enemy deliveries (carryall, deploy action "hunt").
    struct Band { int tech, attackLo, attackHi, betweenLo, betweenHi, rateLo, rateHi, strengthLo, strengthHi, eventsLo, eventsHi,
                  costLo, costHi, firstLo, firstHi; std::uint32_t creditsLo, creditsHi; };
    auto inBand = [&](const char* name, const formats::MisFile& mis, const std::vector<int>& enemies, const Band& b) {
        std::uint32_t credits = 0;
        int events = 0, cost = 0, first = 1 << 30;
        for (int s : enemies) {
            const auto& ai = mis.aiSegments[std::size_t(s)];
            auto d = [&](std::size_t off) { std::uint32_t v; std::memcpy(&v, ai.data() + off, 4); return static_cast<int>(v); };
            CHECK(ai[1] == 1 && mis.techLevel[std::size_t(s)] == b.tech);
            CHECK(d(0xf10) >= b.attackLo && d(0xf10) <= b.attackHi);    // FirstAttackBuildingDelay
            CHECK(d(0xf14) >= b.betweenLo && d(0xf14) <= b.betweenHi);  // TimeBetweenBuildingAttacks
            CHECK(d(0x1d2c) >= b.rateLo && d(0x1d2c) <= b.rateHi);      // UnitBuildRate
            CHECK(ai[0xf3d] >= b.strengthLo && ai[0xf3d] <= b.strengthHi);  // AttackBuildingStrength
            CHECK(ai[4] == 0);                                          // no starport buying in these bands
            credits += mis.startingMoney[std::size_t(s)];
        }
        for (const auto& e : mis.extEvents) {
            if (e[13] != 0 || e[18] != 1 || std::find(enemies.begin(), enemies.end(), int(e[15])) == enemies.end()) continue;
            ++events;
            for (int k = 0; k < e[14]; ++k)
                if (T.units[e[47 + k]].primaryWeapon != -1) cost += static_cast<int>(T.units[e[47 + k]].cost);
            const auto& c = mis.extConditions[e[19]];  // its Timer == N condition
            std::int32_t ticks = 0;
            std::memcpy(&ticks, c.data(), 4);
            CHECK(e[12] == 1 && c[25] == 3 && c[27] == 2);
            first = std::min(first, static_cast<int>(ticks));
        }
        CHECK(credits >= b.creditsLo && credits <= b.creditsHi);
        CHECK(events >= b.eventsLo && events <= b.eventsHi);
        CHECK(cost >= b.costLo && cost <= b.costHi);
        CHECK(first >= b.firstLo && first <= b.firstHi);
        std::printf("emperor campaign: %s in its band - enemy credits %u, %d hunting deliveries worth %d, the first at %d\n", name,
                    credits, events, cost, first);
    };
    CHECK(mis1.extended && mis2.extended && mis5.extended && mis1.houseId[kEmperor] == 3 && mis2.houseId[kEmperor] == 3 &&
          mis5.houseId[kEmperor] == 3);
    CHECK(mis1.techLevel[kEmperor] == 0 && mis1.startingMoney[kEmperor] == 2300);                                    // band 1
    CHECK(mis2.techLevel[kEmperor] == 1 && mis2.startingMoney[kEmperor] >= 3000 && mis2.startingMoney[kEmperor] <= 5000);  // band 2
    CHECK(mis5.techLevel[kEmperor] == 4 && mis5.startingMoney[kEmperor] == 6000);
    //                              tech  first attack  between     build rate  strength  deliveries cost         first      credits
    inBand("E1", mis1, {1}, Band{1, 1600, 4000, 1000, 5000, 500, 1000, 100, 100, 1, 2, 100, 250, 3500, 4400, 1, 5000});
    inBand("E2", mis2, {1}, Band{1, 3000, 5000, 3000, 7000, 500, 1500, 30, 100, 2, 4, 850, 1750, 1500, 5850, 1, 5000});
    CHECK(mis3.extended && mis3.houseId[kEmperor] == 3 && mis3.techLevel[kEmperor] == 2 && mis3.startingMoney[kEmperor] == 5000);
    inBand("E3", mis3, {2}, Band{2, 2000, 12000, 1500, 5000, 500, 2500, 35, 70, 2, 8, 1570, 5350, 3000, 4500, 3000, 7000});
    CHECK(mis4.extended && mis4.houseId[kEmperor] == 3 && mis4.techLevel[kEmperor] == 3 && mis4.startingMoney[kEmperor] == 5000 &&
          mis4.houseId[4] == 1);
    inBand("E4", mis4, {1, 4}, Band{3, 5000, 9000, 8000, 9000, 700, 800, 30, 50, 3, 7, 1200, 8770, 2500, 10000, 5000, 15000});
    inBand("E5", mis5, {1, 4}, Band{4, 1000, 15000, 2000, 7000, 600, 1700, 30, 100, 6, 10, 5540, 14870, 1000, 6000, 8000, 17000});

    // --- Every mission runs on a map of its own (campaigns/emperor/<stem>.MAP, authored with
    // tools/mission/map_tool.py), inside the size band of its mission number; no BaseMap. The
    // spice on it (specials 1 thin / 2 thick) is inside the band the original maps of that
    // mission number span (docs/emperor-campaign.md 10.2), and it has a sandworm.
    auto ownMap = [&](const formats::MissionFiles& f, int cellsLo, int cellsHi, int spiceLo, int spiceHi, int thickLo,
                      int thickHi) {
        CHECK(f.ownMap && f.baseMap.empty() && std::filesystem::path(f.map).parent_path() == std::filesystem::path(camp));
        const auto m = formats::loadMap(f.map);
        CHECK(m.width * m.height >= cellsLo && m.width * m.height <= cellsHi);
        int thin = 0, thick = 0, worms = 0;
        for (const formats::MapCell& c : m.cells) {
            thin += c.special == 1;
            thick += c.special == 2;
            worms += c.special == 20;
        }
        CHECK(thin + thick >= spiceLo && thin + thick <= spiceHi && thick >= thickLo && thick <= thickHi && worms >= 1);
        return m;
    };
    auto destroyAll = [&](World& w, int side, int buildingType) {  // buildingType -1: every building
        Side& sd = w.sides()[side];
        for (int i = sd.firstBuilding; i != -1;) {
            const int n = sd.nextObject(i);
            if (buildingType < 0 || sd.buildings[i].type == buildingType) w.destroyBuilding(sd.buildings[i], true);
            i = n;
        }
    };
    auto killAll = [&](World& w, int side) {
        Side& sd = w.sides()[side];
        for (int i = sd.firstUnit; i != -1;) {
            const int n = sd.nextObject(i);
            w.destroyUnit(sd.units[i]);
            i = n;
        }
    };
    auto armedUnits = [&](const Side& sd) {
        int n = 0;
        for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i))
            if (T.units[sd.units[i].type].primaryWeapon != -1) ++n;
        return n;
    };

    // --- E1 "The Quiet Landing": a yard and seven units, a quota of 2500, Sardaukar by carryall.
    {
        const auto map = ownMap(e1, 672, 672, 103, 208, 33, 87);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis1.tileAttributes + ".BIN"));
        auto make = [&]() { return std::make_unique<World>(map, mis1, tileAtr, tileData, rules, kEmperor); };
        auto w = make();
        const Side& s = w->sides()[kEmperor];
        CHECK(s.firstBuilding != -1 && s.buildings[s.firstBuilding].type == kYardI && armedUnits(s) == 7);
        CHECK(armedUnits(w->sides()[1]) >= 3 && armedUnits(w->sides()[1]) <= 5 && w->sides()[1].firstBuilding == -1);  // band 1
        CHECK(w->credits(kEmperor) == 2300 && mis1.timeLimit == -1);
        w->tick();
        bool wind = false, refinery = false, barracks = false;
        for (const BuildOption& o : w->buildableBuildings(kEmperor)) {
            wind = wind || o.type == kWindH;
            refinery = refinery || o.type == kRefineryH;
            barracks = barracks || o.type == kBarracksH;
        }
        CHECK(wind && !barracks);  // tech 0, as in the original first missions (the refinery wants the wind trap first)
        (void)refinery;
        int landed = -1;
        while (w->gameTicks() < 3900 && landed < 0) {
            w->tick();
            if (countUnits(s, kSard) == 3) landed = static_cast<int>(w->gameTicks());
        }
        CHECK(landed > 3200 && w->gameEndState() == GameEnd::None);
        // (a) The quota: won.
        {
            auto a = make();
            for (int t = 0; t < 50; ++t) a->tick();
            CHECK(a->orderCheatAddCredits(kEmperor, 150));
            for (int t = 0; t < 50; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::None);  // 2450
            CHECK(a->orderCheatAddCredits(kEmperor, 50));
            for (int t = 0; t < 100 && a->gameEndState() == GameEnd::None; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::Won);
        }
        // (b) No refinery and no yard: lost.
        {
            auto b = make();
            for (int t = 0; t < 50; ++t) b->tick();
            destroyAll(*b, kEmperor, kYardI);
            for (int t = 0; t < 200 && b->gameEndState() == GameEnd::None; ++t) b->tick();
            CHECK(b->gameEndState() == GameEnd::Lost);
        }
        std::printf("emperor campaign: E1 - own map %dx%d, yard and 7 units, Sardaukar landed at tick %d, won by the quota, lost "
                    "without yard and refinery\n", map.width, map.height, landed);
        reportRoundTrip("E1V1 (Emperor campaign)",
                        saveRoundTrip(make, 800, 1200, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
    }

    // --- E2 "No Witnesses": base against base, as an original second mission.
    {
        const auto map = ownMap(e2, 2304, 2304, 242, 376, 39, 117);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis2.tileAttributes + ".BIN"));
        CHECK(mis2.timeLimit == -1);
        auto make = [&]() { return std::make_unique<World>(map, mis2, tileAtr, tileData, rules, kEmperor); };
        auto w = make();
        const Side& s = w->sides()[kEmperor];
        const Side& h = w->sides()[1];
        int enemyBuildings = 0;
        bool enemyYard = false, enemyBarracks = false;
        for (int i = h.firstBuilding; i != -1; i = h.nextObject(i)) {
            ++enemyBuildings;
            enemyYard = enemyYard || h.buildings[i].type == kYardH;
            enemyBarracks = enemyBarracks || h.buildings[i].type == kBarracksH;
        }
        CHECK(s.firstBuilding != -1 && s.buildings[s.firstBuilding].type == kYardI && armedUnits(s) == 7);
        CHECK(enemyBuildings >= 3 && enemyBuildings <= 5 && enemyYard && enemyBarracks);          // band 2: 3-5 core buildings
        CHECK(armedUnits(h) >= 7 && armedUnits(h) <= 17 && w->diplomacy(kEmperor, 1) == 1);        // band 2: 7-17 units
        int landed = -1;
        while (w->gameTicks() < 6200 && landed < 0) {
            w->tick();
            if (countUnits(s, kSard) == 3) landed = static_cast<int>(w->gameTicks());
        }
        CHECK(landed > 5500 && w->gameEndState() == GameEnd::None);
        // (a) Post and garrison destroyed: won - not before both are.
        {
            auto a = make();
            for (int t = 0; t < 100; ++t) a->tick();
            destroyAll(*a, 1, -1);
            for (int t = 0; t < 100; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::None);
            for (int k = 0; k < 40 && a->gameEndState() == GameEnd::None; ++k) {  // (the AI may finish a unit meanwhile)
                killAll(*a, 1);
                for (int t = 0; t < 50 && a->gameEndState() == GameEnd::None; ++t) a->tick();
            }
            CHECK(a->gameEndState() == GameEnd::Won);
        }
        // (b) Everything of ours destroyed: lost.
        {
            auto b = make();
            for (int t = 0; t < 100; ++t) b->tick();
            destroyAll(*b, kEmperor, -1);
            killAll(*b, kEmperor);
            for (int t = 0; t < 400 && b->gameEndState() == GameEnd::None; ++t) b->tick();
            CHECK(b->gameEndState() == GameEnd::Lost);
        }
        std::printf("emperor campaign: E2 - own map %dx%d, %d enemy buildings and %d units, Sardaukar landed at tick %d, won and "
                    "lost as an original mission 2\n", map.width, map.height, enemyBuildings, armedUnits(make()->sides()[1]), landed);
        reportRoundTrip("E2V1 (Emperor campaign)",
                        saveRoundTrip(make, 800, 1200, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
    }

    // --- E3 "A Friend Unseen": base against base on 64x64, a neutral third House on the map.
    {
        const auto map = ownMap(e3, 4096, 4096, 320, 656, 46, 283);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis3.tileAttributes + ".BIN"));
        auto make = [&]() { return std::make_unique<World>(map, mis3, tileAtr, tileData, rules, kEmperor); };
        auto w = make();
        const Side& s = w->sides()[kEmperor];
        const Side& o = w->sides()[2];
        int enemyBuildings = 0;
        for (int i = o.firstBuilding; i != -1; i = o.nextObject(i)) ++enemyBuildings;
        CHECK(s.firstBuilding != -1 && s.buildings[s.firstBuilding].type == kYardI && armedUnits(s) == 6);
        CHECK(enemyBuildings >= 7 && enemyBuildings <= 13 && armedUnits(o) >= 8 && armedUnits(o) <= 16);  // band 3
        CHECK(w->diplomacy(kEmperor, 2) == 1 && w->diplomacy(kEmperor, 0) == 2 && w->diplomacy(0, kEmperor) == 2 &&
              w->diplomacy(0, 2) == 1 && w->sides()[0].firstBuilding != -1 && mis3.aiSegments[0][1] == 0);  // the bystanders
        int landed = -1;
        while (w->gameTicks() < 6700 && landed < 0) {
            w->tick();
            if (countUnits(s, kSard) == 4) landed = static_cast<int>(w->gameTicks());
        }
        CHECK(landed > 6000 && w->gameEndState() == GameEnd::None);
        {
            auto a = make();
            for (int t = 0; t < 100; ++t) a->tick();
            destroyAll(*a, 0, -1);  // the Atreides falling changes nothing
            killAll(*a, 0);
            for (int t = 0; t < 100; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::None);
            destroyAll(*a, 2, -1);
            for (int k = 0; k < 40 && a->gameEndState() == GameEnd::None; ++k) {
                killAll(*a, 2);
                for (int t = 0; t < 50 && a->gameEndState() == GameEnd::None; ++t) a->tick();
            }
            CHECK(a->gameEndState() == GameEnd::Won);
        }
        {
            auto b = make();
            for (int t = 0; t < 100; ++t) b->tick();
            destroyAll(*b, kEmperor, -1);
            killAll(*b, kEmperor);
            for (int t = 0; t < 400 && b->gameEndState() == GameEnd::None; ++t) b->tick();
            CHECK(b->gameEndState() == GameEnd::Lost);
        }
        // Without a base no carryall comes: the Sardaukar are sent to an outpost, not to stragglers
        // (and the Ordos then hunt down what is left - the idle player of the probe is dead by
        // about tick 11400, as in the original third missions).
        {
            auto c = make();
            for (int t = 0; t < 100; ++t) c->tick();
            destroyAll(*c, kEmperor, -1);
            while (c->gameTicks() < 6700 && c->gameEndState() == GameEnd::None) c->tick();
            CHECK(countUnits(c->sides()[kEmperor], kSard) == 0);
        }
        std::printf("emperor campaign: E3 - own map %dx%d, %d enemy buildings, Sardaukar landed at tick %d (none without a base), "
                    "won and lost as an original mission 3\n", map.width, map.height, enemyBuildings, landed);
        reportRoundTrip("E3V1 (Emperor campaign)",
                        saveRoundTrip(make, 800, 1200, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
    }

    // --- E4 "The Evidence": base against base on 64x64 (another tileset) in the original manner -
    // a yard and a few units, build up, harvest, destroy both Harkonnen sides (base and post).
    {
        const auto map = ownMap(e4, 4096, 6300, 433, 1008, 157, 402);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis4.tileAttributes + ".BIN"));
        CHECK(mis4.tileset == "BLOXWAST" && mis4.timeLimit == -1);
        auto make = [&]() { return std::make_unique<World>(map, mis4, tileAtr, tileData, rules, kEmperor); };
        auto w = make();
        const Side& s = w->sides()[kEmperor];
        int core = 0, turrets = 0;
        for (int e : {1, 4}) {
            const Side& h = w->sides()[e];
            for (int i = h.firstBuilding; i != -1; i = h.nextObject(i))
                (T.buildings[h.buildings[i].type].primaryWeapon != -1 ? turrets : core) += 1;
        }
        const int enemyArmy = armedUnits(w->sides()[1]) + armedUnits(w->sides()[4]);
        CHECK(s.firstBuilding != -1 && s.buildings[s.firstBuilding].type == kYardI && armedUnits(s) == 9);  // band 4: 7-12 units
        CHECK(core >= 12 && core <= 16 && turrets >= 2 && turrets <= 8 && enemyArmy >= 9 && enemyArmy <= 27);  // band 4
        CHECK(w->diplomacy(kEmperor, 1) == 1 && w->diplomacy(kEmperor, 4) == 1 && w->diplomacy(1, 4) == 0);
        // Harder after the owner's play-test (2026-11-26, docs/emperor-campaign.md 10.6): the base has
        // two refineries, rocket turrets and power to spare (an underpowered base builds slowly and,
        // poor, would sell), both sides march with a small home guard (GuardGroupSize 250: the
        // default 1000 kept every new unit at home and the marches went out empty).
        {
            int refineries = 0, rockets = 0;
            const Side& hb = w->sides()[1];
            for (int i = hb.firstBuilding; i != -1; i = hb.nextObject(i)) {
                refineries += hb.buildings[i].type == kRefineryH;
                rockets += templates->buildingName(hb.buildings[i].type) == "HARKONNEN LARGE GUN TURRET";  // (the rocket turret)
            }
            CHECK(core == 16 && turrets == 7 && refineries == 2 && rockets == 2);
            CHECK(mis4.startingMoney[1] + mis4.startingMoney[4] == 13000);
            for (int e : {1, 4}) {
                const auto& ai = mis4.aiSegments[std::size_t(e)];
                std::uint32_t guard = 0;
                std::memcpy(&guard, ai.data() + 0xf5c, 4);
                CHECK(ai[0x1d] == 1 && guard == 250);  // GuardBase, GuardGroupSize
            }
            for (int t = 0; t < 2; ++t) w->tick();  // power is counted in the model tick
            for (int e : {1, 4}) CHECK(w->sides()[e].powerOutput >= w->sides()[e].powerDemand + 100);
            std::printf("emperor campaign: E4 - Harkonnen power %u/%u (base), %u/%u (post), %d refineries, %d rocket turrets\n",
                        w->sides()[1].powerOutput, w->sides()[1].powerDemand, w->sides()[4].powerOutput,
                        w->sides()[4].powerDemand, refineries, rockets);
        }
        int landed = -1;
        while (w->gameTicks() < 6700 && landed < 0) {
            w->tick();
            if (countUnits(s, kSard) == 4) landed = static_cast<int>(w->gameTicks());
        }
        CHECK(landed > 6000 && w->gameEndState() == GameEnd::None);
        // (a) The post alone destroyed wins nothing; with the base too the mission is won.
        {
            auto a = make();
            for (int t = 0; t < 100; ++t) a->tick();
            destroyAll(*a, 4, -1);
            killAll(*a, 4);
            for (int t = 0; t < 200; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::None);
            destroyAll(*a, 1, -1);
            killAll(*a, 1);
            for (int t = 0; t < 400 && a->gameEndState() == GameEnd::None; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::Won);
        }
        // (b) The base alone destroyed wins nothing; (c) everything of ours destroyed: lost.
        {
            auto c = make();
            for (int t = 0; t < 100; ++t) c->tick();
            destroyAll(*c, 1, -1);
            killAll(*c, 1);
            for (int t = 0; t < 200; ++t) c->tick();
            CHECK(c->gameEndState() == GameEnd::None);
            destroyAll(*c, kEmperor, -1);
            killAll(*c, kEmperor);
            for (int t = 0; t < 400 && c->gameEndState() == GameEnd::None; ++t) c->tick();
            CHECK(c->gameEndState() == GameEnd::Lost);
        }
        std::printf("emperor campaign: E4 - own map %dx%d (%s), %d enemy buildings + %d turrets, %d units, Sardaukar landed at "
                    "tick %d, won with both Harkonnen sides destroyed, lost with everything of ours\n", map.width, map.height,
                    mis4.tileset.c_str(), core, turrets, enemyArmy, landed);
        reportRoundTrip("E4V1 (Emperor campaign)",
                        saveRoundTrip(make, 800, 1200, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
    }

    // --- E5 "Port of Call" on its own map: a starport economy, the port must stand.
    {
        const auto map = ownMap(e5, 4096, 6400, 549, 858, 180, 316);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis5.tileAttributes + ".BIN"));
        CHECK(mis5.timeLimit == 24000 && mis5.houseId[4] == 1);  // (16:00 on the clock) two Harkonnen sides
        auto make = [&]() { return std::make_unique<World>(map, mis5, tileAtr, tileData, rules, kEmperor); };
        auto w = make();
        Side& s = w->sides()[kEmperor];
        CHECK(countUnits(s, kSard) == 5 && s.primaryBuilding[7] != kNoIndex && s.buildings[s.primaryBuilding[7]].type == kPortH);
        CHECK(w->diplomacy(kEmperor, 2) == 0 && w->diplomacy(2, kEmperor) == 0 && w->diplomacy(kEmperor, 1) == 1 &&
              w->diplomacy(4, kEmperor) == 1 && w->diplomacy(1, 4) == 0);
        bool harkonnenBarracks = false;  // side 4's map buildings in their Harkonnen versions
        for (int i = w->sides()[4].firstBuilding; i != -1; i = w->sides()[4].nextObject(i))
            harkonnenBarracks = harkonnenBarracks || w->sides()[4].buildings[i].type == kBarracksH;
        CHECK(harkonnenBarracks);
        const int enemyArmy = armedUnits(w->sides()[1]) + armedUnits(w->sides()[4]);
        CHECK(enemyArmy >= 15 && enemyArmy <= 41);  // band 5
        // The owner's play-test (2026-11-23): two real Harkonnen bases, H5V1's size in all (band 5:
        // core 18-29, turrets 6-12), each with a heavy factory, a research centre (missile tanks: the
        // heavy factory starts upgraded) and refineries with harvesters; hosts with a heavy factory.
        const int kHeavyH = buildingNamed("HARKONNEN HEAVY FACTORY"), kResearchH = buildingNamed("HARKONNEN RESEARCH CENTRE"),
                  kHeavyO = buildingNamed("ORDOS HEAVY FACTORY");
        int core5 = 0, turrets5 = 0;
        for (int e : {1, 4}) {
            const Side& h = w->sides()[e];
            int heavy = 0, research = 0, refineries = 0;
            for (int i = h.firstBuilding; i != -1; i = h.nextObject(i)) {
                const int ty = h.buildings[i].type;
                (T.buildings[ty].primaryWeapon != -1 ? turrets5 : core5) += 1;
                heavy += ty == kHeavyH;
                research += ty == kResearchH;
                refineries += ty == kRefineryH;
            }
            CHECK(heavy == 1 && research == 1 && refineries >= 1 && countUnits(h, kHarvester) >= 2);
        }
        CHECK(core5 >= 18 && core5 <= 29 && turrets5 >= 6 && turrets5 <= 12);
        bool hostsHeavy = false;
        for (int i = w->sides()[2].firstBuilding; i != -1; i = w->sides()[2].nextObject(i))
            hostsHeavy = hostsHeavy || w->sides()[2].buildings[i].type == kHeavyO;
        CHECK(hostsHeavy);
        for (int t = 0; t < 9; ++t) w->tick();
        for (int e : {1, 2, 4}) {
            // Power to spare: one wind trap lost never puts a computer player short of power (the
            // AI sells buildings when short of power and under 400 credits - ai.cpp DoOverrides).
            const Side& h = w->sides()[e];
            CHECK(h.powerOutput >= h.powerDemand + 200);
            if (e == 2) continue;
            bool missile = false;
            for (const BuildOption& o : w->buildableUnits(e)) missile = missile || o.type == kMissile;
            CHECK(missile);
        }
        const int stock[8] = {kTrikeU, kQuad, kHarvester, kTankH, kMcvU, kMissile, kSiege, kCarryall};
        for (int k = 0; k < 8; ++k) CHECK(s.starportTypes[std::size_t(k)] == stock[k]);  // the stock list until tick 10
        w->tick();
        const int guild[8] = {kTrikeU, kQuad, kLight, kTankH, kTrooper, kMissile, kSiege, kSard};
        for (int k = 0; k < 8; ++k) CHECK(s.starportTypes[std::size_t(k)] == guild[k]);  // all eight slots stay filled
        const auto opts = w->starportUnits(kEmperor);
        CHECK(opts[7].type == kSard && opts[7].price == 120 && opts[7].stock == 3 && opts[7].available);
        CHECK(opts[2].price == 50 && opts[4].price == 90);
        CHECK(w->credits(kEmperor) == 6000);
        CHECK(w->orderStarportPick(kEmperor, kSard) && w->orderStarportPick(kEmperor, kSard));
        w->tick();
        CHECK(s.starportOrdered[kSard] == 2 && s.starportStock[kSard] == 1 && s.starportSpent == 240);
        CHECK(w->orderStarportPurchase(kEmperor));
        int landed = -1;
        while (w->gameTicks() < 2400 && landed < 0) {  // (the first Harkonnen drop comes at 2500)
            w->tick();
            if (countUnits(s, kSard) == 7) landed = static_cast<int>(w->gameTicks());
        }
        CHECK(landed > static_cast<int>(vars.starportFrigateDelay));
        auto total = [&] { return s.cash + s.cashDrip + s.spice + s.spiceDrip; };
        while (w->gameTicks() < 4999) w->tick();
        CHECK(s.starportPrice[kSard] >= 90 && s.starportPrice[kSard] <= 119);  // re-rolled like any listed type
        const int before = total();
        w->tick();  // tick 5000: the Guild stipend
        CHECK(total() == before + 1500);
        CHECK(w->gameEndState() == GameEnd::None && w->missionTimer() == 19000);
        std::printf("emperor campaign: E5 - own map %dx%d, Sardaukar in the port's slot 7 at 120, two landed at tick %d, later "
                    "price %d, stipend at 5000\n", map.width, map.height, landed, s.starportPrice[kSard]);
        // Losing the port loses the mission, at any time.
        w->destroyBuilding(s.buildings[s.primaryBuilding[7]], true);
        for (int t = 0; t < 200 && w->gameEndState() == GameEnd::None; ++t) w->tick();
        CHECK(w->gameEndState() == GameEnd::Lost);
        reportRoundTrip("E5V1 (Emperor campaign)",
                        saveRoundTrip(make, 1200, 2200, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));

        // The smugglers' den (owner 2026-11-26): side 5 on the middle mesa - an outpost, a repair pad,
        // a wind trap, two turrets, seven guards; neutral both ways. The player never gets a refinery
        // (starport-only economy): none on the map, none for side 3, none in the den.
        {
            constexpr int kSmug = 5, kDenX = 38, kDenY = 41;
            const int kEngineer = unitNamed("ENGINEER");
            auto groupOf = [&](const Side& sd, int i) { return std::string(T.buildingGroupNames[T.buildings[sd.buildings[i].type].buildingGroup]); };
            auto denGroups = [&](const World& ww, int side) {  // the den's buildings (not walls) a side holds near the mesa
                std::map<std::string, int> out;
                const Side& sd = ww.sides()[side];
                for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) {
                    const Building& b = sd.buildings[i];
                    if (b.state == 17 || T.buildings[b.type].specialBehavior == building_behaviour::kWall) continue;
                    if (std::abs(b.tileX - kDenX) <= 8 && std::abs(b.tileY - kDenY) <= 6) ++out[groupOf(sd, i)];
                }
                return out;
            };
            auto d0 = make();
            const auto den = denGroups(*d0, kSmug);
            CHECK(den.size() == 4 && den.at("OUTPOST") == 1 && den.at("REPAIR_PAD") == 1 && den.at("WIND_TRAP") == 1 &&
                  den.at("MEDIUM_GUN_TURRET") == 2);
            CHECK(armedUnits(d0->sides()[kSmug]) == 7 && !d0->ai(kSmug).enabled());
            for (int e = 0; e < kMaxSides; ++e)
                if (e != kSmug && e != 7 && e != 0 && e != 6) CHECK(d0->diplomacy(kSmug, e) == 2 && d0->diplomacy(e, kSmug) == 2);
            for (int side : {kEmperor, kSmug})
                for (int i = d0->sides()[side].firstBuilding; i != -1; i = d0->sides()[side].nextObject(i))
                    CHECK(T.buildings[d0->sides()[side].buildings[i].type].specialBehavior != building_behaviour::kRefinery);
            // Engineers may take the den's outpost and a Harkonnen heavy factory (template flag 0x400).
            int denOutpost = -1, heavy4 = -1;
            for (int i = d0->sides()[kSmug].firstBuilding; i != -1; i = d0->sides()[kSmug].nextObject(i))
                if (groupOf(d0->sides()[kSmug], i) == "OUTPOST") denOutpost = i;
            for (int i = d0->sides()[4].firstBuilding; i != -1; i = d0->sides()[4].nextObject(i))
                if (groupOf(d0->sides()[4], i) == "HEAVY_FACTORY") heavy4 = i;
            CHECK(denOutpost >= 0 && heavy4 >= 0);
            if (denOutpost < 0 || heavy4 < 0) return;
            CHECK((d0->sides()[kSmug].buildings[denOutpost].flags & 0x400) && (d0->sides()[4].buildings[heavy4].flags & 0x400));
            for (int t = 0; t < 10; ++t) d0->tick();
            CHECK(d0->cell(kDenX, kDenY).shroud != 0 && d0->buildableBuildings(kEmperor).empty());  // unseen; no yard, nothing to build
            // A captured Harkonnen heavy factory builds tanks for the Emperor (tech 4).
            {
                auto h = make();
                for (int t = 0; t < 10; ++t) h->tick();
                killAll(*h, 4);  // (an engineer of ours next to the factory, nothing of theirs to shoot it)
                const int eng = h->addUnit(kEmperor, kEngineer, 23, 61, 23, 61);
                CHECK(eng >= 0);
                if (eng < 0) return;
                h->tick();
                h->orderAttackBuilding(kEmperor, eng, 4, heavy4);
                bool taken = false;
                for (int t = 0; t < 400 && !taken; ++t) {
                    h->tick();
                    for (int i = h->sides()[kEmperor].firstBuilding; i != -1; i = h->sides()[kEmperor].nextObject(i))
                        taken = taken || groupOf(h->sides()[kEmperor], i) == "HEAVY_FACTORY";
                }
                CHECK(taken);
                h->updateIcons(kEmperor);
                std::string list;
                bool tank = false;
                for (const BuildOption& o : h->buildableUnits(kEmperor)) {
                    tank = tank || o.type == kTankH;
                    list += " " + templates->unitName(o.type);
                }
                CHECK(tank);
                std::printf("emperor campaign: E5 - a captured Harkonnen heavy factory builds for the Emperor:%s\n", list.c_str());
            }
            // Inside the walls (the centre revealed): the smugglers and we are enemies, both ways.
            {
                auto r = make();
                for (int t = 0; t < 10; ++t) r->tick();
                r->cell(kDenX, kDenY).shroud = 0;
                r->tick();
                CHECK(r->diplomacy(kSmug, kEmperor) == 1 && r->diplomacy(kEmperor, kSmug) == 1 && r->diplomacy(kSmug, 1) == 2);
            }
            // (a) The last guard dead: the den is ours, with 2500 credits; at 13500 the Baron's carryall
            // lands on our den instead of buying it.
            {
                auto a = make();
                for (int t = 0; t < 100; ++t) a->tick();
                const Side& as = a->sides()[kEmperor];
                auto purse = [&] { return as.cash + as.cashDrip + as.spice + as.spiceDrip; };
                const int before = purse();
                killAll(*a, kSmug);
                for (int t = 0; t < 400 && a->sides()[kSmug].firstUnit != -1; ++t) a->tick();  // (the dying infantry)
                for (int t = 0; t < 17; ++t) a->tick();  // (a side's units are counted every 16 ticks)
                CHECK(a->sides()[kSmug].firstBuilding == -1 && purse() == before + 2500);
                const auto ours = denGroups(*a, kEmperor);
                CHECK(ours.size() == 4 && ours.at("OUTPOST") == 1 && ours.at("REPAIR_PAD") == 1 && ours.at("MEDIUM_GUN_TURRET") == 2);
                while (a->gameTicks() < 13501) a->tick();
                bool drop = false;
                for (const Delivery& d : a->sides()[1].deliveries)
                    drop = drop || (d.active && d.type != 2 && d.x == kDenX && d.y == kDenY);
                CHECK(drop && denGroups(*a, 1).empty());
            }
            // (b) Still the smugglers' at 13500: buildings and guards go over to the Harkonnen camp.
            {
                auto b = make();
                while (b->gameTicks() < 13499) b->tick();
                const int guards = armedUnits(b->sides()[kSmug]);
                b->tick();
                b->tick();
                const auto theirs = denGroups(*b, 1);
                CHECK(b->sides()[kSmug].firstBuilding == -1 && armedUnits(b->sides()[kSmug]) == guards && guards == 7 &&
                      theirs.size() == 4 && theirs.at("OUTPOST") == 1);
                CHECK(b->diplomacy(kSmug, 1) == 0 && b->diplomacy(1, kSmug) == 0 && b->diplomacy(kSmug, 4) == 0 &&
                      b->diplomacy(kSmug, kEmperor) == 1 && b->diplomacy(kEmperor, kSmug) == 1);
                for (int t = 0; t < 200; ++t) b->tick();
                CHECK(denGroups(*b, kEmperor).empty());  // no late surrender to us
            }
            // (c) The Guild's technician: at 6000 exactly one engineer at 1000 in the light infantry's
            // slot; the stock rule never adds a second; bought, the light infantry gets its slot back.
            {
                auto c = make();
                Side& cs = c->sides()[kEmperor];
                while (c->gameTicks() < 6001) c->tick();
                CHECK(cs.starportTypes[2] == kEngineer && cs.starportStock[std::size_t(kEngineer)] == 1);
                bool capped = true, wasOk = true;
                while (c->gameTicks() < 9200) {  // two stock re-rolls (every 1500 ticks)
                    c->tick();
                    // (the script runs before the stock rule in a tick: a re-roll shows for the one tick
                    // until the next pass puts stock and price back)
                    const bool ok = cs.starportStock[std::size_t(kEngineer)] == 1 && cs.starportPrice[std::size_t(kEngineer)] == 1000;
                    capped = capped && (ok || wasOk);
                    wasOk = ok;
                }
                CHECK(capped);
                CHECK(c->orderStarportPick(kEmperor, kEngineer));
                c->tick();
                CHECK(cs.starportStock[std::size_t(kEngineer)] == 0 && cs.starportOrdered[std::size_t(kEngineer)] == 1 &&
                      cs.starportTypes[2] == kEngineer);
                CHECK(c->orderStarportPurchase(kEmperor));
                for (int t = 0; t < 3; ++t) c->tick();
                CHECK(cs.starportTypes[2] == kLight && cs.starportStock[std::size_t(kEngineer)] == 0);
                int landed = 0;
                for (int t = 0; t < 4000 && !landed; ++t) {
                    c->tick();
                    landed = countUnits(cs, kEngineer);
                }
                CHECK(landed == 1);
                for (int t = 0; t < 3000; ++t) c->tick();
                CHECK(cs.starportStock[std::size_t(kEngineer)] == 0 && cs.starportTypes[2] == kLight);
            }
            std::printf("emperor campaign: E5 - smugglers' den: 4 kinds of building, 7 guards, neutral; surrender, sale to the "
                        "Baron at 13500 and the Guild's engineer as scripted (1000; template cost %u)\n", T.units[kEngineer].cost);
        }

        // Regular Harkonnen ground attacks (owner's play-test 2026-11-23 (2), docs/emperor-campaign.md
        // 10.8). A march takes its share of the units built since the last one, after the home guard
        // has its fill; the pre-placed army is the base group and stays home (FreePercentage 0, as in
        // H5V1). So: a small guard (150), fast production, the two bases marching in turn every 7000
        // (+-10 %) - the base first - and two growth steps (faster building at 21000, the whole share
        // of new units from 30000).
        {
            auto aiD = [&](int side, std::size_t off) { std::uint32_t v; std::memcpy(&v, mis5.aiSegments[std::size_t(side)].data() + off, 4); return v; };
            for (int e : {1, 4}) {
                const auto& ai = mis5.aiSegments[std::size_t(e)];
                CHECK(ai[0x1d] == 1 && aiD(e, 0xf5c) == 150 && ai[0xf0d] == 0);    // GuardBase, GuardGroupSize, FreePercentage
                CHECK(aiD(e, 0xf14) == 7000 && ai[0xf6e] == 10 && ai[0xf3d] == 75);  // between, timing random %, strength
            }
            CHECK(aiD(4, 0xf10) < aiD(1, 0xf10) && aiD(4, 0x1d2c) == 800 && aiD(1, 0x1d2c) == 950);
            auto m = make();
            auto marching = [&](int side) {  // units of the side in an attack-building or hunt group
                const World& ww = *m;
                const Side& sd = ww.sides()[side];
                int n = 0;
                for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
                    const int g = sd.units[i].groupId;
                    if (g >= 32) continue;
                    const std::size_t go = 0x2c + std::size_t(g) * 0x2c;
                    const int task = ww.ai(side).b(go + 0x1c);
                    if (ww.ai(side).b(go + 0x26) && (task == 5 || task == 14)) ++n;
                }
                return n;
            };
            while (m->gameTicks() < 9500) m->tick();
            const int before = marching(4);
            while (m->gameTicks() < 11500) m->tick();
            const int first = marching(4);
            CHECK(before == 0 && first >= 2);  // the base's first march: a few units (the blooms on the E5 map shift the RNG: 2..4), at ~7:15 on the clock
            while (m->gameTicks() < 21001) m->tick();
            CHECK(m->ai(4).get<std::uint32_t>(0x1d2c) == 650 && m->ai(1).get<std::uint32_t>(0x1d2c) == 800);
            while (m->gameTicks() < 30001) m->tick();
            CHECK(m->ai(4).b(0xf3d) == 100 && m->ai(1).b(0xf3d) == 100);
            std::printf("emperor campaign: E5 - Harkonnen marches: the base's first leaves between 9500 and 11500 with %d units; "
                        "build rates 650 / 800 from 21000, whole share from 30000\n", first);
        }
    }

    // --- E6 "Bought and Paid For" (docs/emperor-campaign.md 11.3): two Ordos bases and a mercenary
    // company on the port mesa; an engineer takes the port, the company changes sides, the frigates
    // land for us, the Guild lists Sardaukar in slot 0. The port must stand, before and after.
    if (const formats::MissionFiles e6 = formats::findBuiltinMission(data, {camp}, "E6V1"); !e6.mis.empty() && !e6.map.empty()) {
        const auto mis6 = formats::loadMis(e6.mis);
        const auto map = ownMap(e6, 6400, 7200, 756, 1328, 259, 574);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis6.tileAttributes + ".BIN"));
        constexpr int kMerc = 6;
        const int kPortO = buildingNamed("ORDOS STAR PORT"), kEngineer = unitNamed("ENGINEER");
        CHECK(kPortO == 48 && kEngineer >= 0);  // (the tool's starport_o, which the script's conditions name)
        CHECK(mis6.extended && mis6.tileset == "BLOXBGBS" && mis6.timeLimit == -1 && mis6.houseId[kEmperor] == 3 &&
              mis6.techLevel[kEmperor] == 5 && mis6.startingMoney[kEmperor] == 6000 && mis6.houseId[1] == 2 &&
              mis6.houseId[2] == 2 && mis6.houseId[kMerc] == 6);
        //                              tech  first attack  between     build rate  strength  deliveries cost         first      credits
        inBand("E6", mis6, {1, 2}, Band{5, 5000, 14000, 4000, 8000, 750, 1000, 30, 100, 4, 12, 6120, 14820, 2000, 5500, 10000, 30000});
        {
            // The company never sends an attack group (it would remember us as its target after the
            // switch - 11.2), keeps its whole garrison on the mesa and builds nothing.
            const auto& ai = mis6.aiSegments[kMerc];
            auto d = [&](std::size_t off) { std::uint32_t v; std::memcpy(&v, ai.data() + off, 4); return v; };
            CHECK(ai[1] == 1 && ai[4] == 0 && d(0xf10) == 1000000000u && d(0xf5c) == 300 && d(0x1d2c) == 250000 &&
                  mis6.techLevel[kMerc] == 5);
            for (int e : {1, 2}) {
                const auto& a = mis6.aiSegments[std::size_t(e)];
                std::uint32_t guard = 0;
                std::memcpy(&guard, a.data() + 0xf5c, 4);
                CHECK(a[0x1d] == 1 && guard == 250);
            }
        }
        auto make = [&]() { return std::make_unique<World>(map, mis6, tileAtr, tileData, rules, kEmperor); };
        auto portOf = [&](const World& ww, int side) {  // the Ordos-type port of a side (not a dying record)
            const Side& sd = ww.sides()[side];
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
                if (sd.buildings[i].type == kPortO && sd.buildings[i].state != 17) return i;
            return -1;
        };
        auto w = make();
        const Side& s = w->sides()[kEmperor];
        CHECK(s.firstBuilding != -1 && s.buildings[s.firstBuilding].type == kYardI && s.nextObject(s.firstBuilding) == -1);
        CHECK(armedUnits(s) == 12 && countUnits(s, kSard) == 3);  // band 6: 5-13 units
        int core = 0, turrets = 0;
        for (int e : {1, 2, kMerc}) {
            const Side& h = w->sides()[e];
            for (int i = h.firstBuilding; i != -1; i = h.nextObject(i)) {
                const auto& bt = T.buildings[h.buildings[i].type];
                if (bt.specialBehavior == building_behaviour::kWall) continue;
                (bt.primaryWeapon != -1 ? turrets : core) += 1;
            }
        }
        const int enemyArmy = armedUnits(w->sides()[1]) + armedUnits(w->sides()[2]) + armedUnits(w->sides()[kMerc]);
        CHECK(core >= 26 && core <= 43 && turrets >= 10 && turrets <= 16 && enemyArmy >= 20 && enemyArmy <= 32);  // band 6
        for (int a : {1, 2, kMerc}) {
            CHECK(w->diplomacy(a, kEmperor) == 1 && w->diplomacy(kEmperor, a) == 1);
            for (int b : {1, 2, kMerc}) CHECK(w->diplomacy(a, b) == 0);
        }
        // The port: the mercenaries' own, Ordos type, open to an engineer (template flag 0x400), and no
        // turret within three cells of it (a turret's death or a shell aimed at one must not hit it).
        const int port = portOf(*w, kMerc);
        CHECK(port >= 0 && portOf(*w, 1) < 0 && portOf(*w, 2) < 0);
        if (port < 0) return;
        const Building& pb = w->sides()[kMerc].buildings[port];
        CHECK(pb.flags & 0x400);
        const int px = pb.tileX, py = pb.tileY;
        for (int i = w->sides()[kMerc].firstBuilding; i != -1; i = w->sides()[kMerc].nextObject(i)) {
            const Building& b = w->sides()[kMerc].buildings[i];
            if (T.buildings[b.type].primaryWeapon == -1) continue;
            const int dx = std::max({px - b.tileX, b.tileX - (px + 2), 0}), dy = std::max({py - b.tileY, b.tileY - (py + 2), 0});
            CHECK(std::max(dx, dy) >= 3);
        }
        for (int t = 0; t < 2; ++t) w->tick();
        for (int e : {1, 2, kMerc}) {  // power to spare and a purse: the ported selling rule cannot fire
            const Side& h = w->sides()[e];
            CHECK(h.powerOutput >= h.powerDemand + 200 && w->credits(e) >= 400);
        }
        std::printf("emperor campaign: E6 - own map %dx%d (%s), %d enemy buildings + %d turrets (3 sides), %d units; power "
                    "%u/%u, %u/%u, %u/%u\n", map.width, map.height, mis6.tileset.c_str(), core, turrets, enemyArmy,
                    w->sides()[1].powerOutput, w->sides()[1].powerDemand, w->sides()[2].powerOutput, w->sides()[2].powerDemand,
                    w->sides()[kMerc].powerOutput, w->sides()[kMerc].powerDemand);
        // Clear the mesa (garrison and turrets) and walk an engineer of ours into the port.
        auto clearMesa = [&](World& ww) {
            killAll(ww, kMerc);
            Side& m = ww.sides()[kMerc];
            for (int i = m.firstBuilding; i != -1;) {
                const int n = m.nextObject(i);
                if (T.buildings[m.buildings[i].type].primaryWeapon != -1) ww.destroyBuilding(m.buildings[i], true);
                i = n;
            }
        };
        auto sendEngineer = [&](World& ww) {
            const int eng = ww.addUnit(kEmperor, kEngineer, px + 1, py + 3, px + 1, py + 3);
            CHECK(eng >= 0);
            if (eng >= 0) ww.orderAttackBuilding(kEmperor, eng, kMerc, portOf(ww, kMerc));
            return eng >= 0;
        };
        // (a) The capture with a company frigate party in the field: the three stances flip, slot 0 is
        // the Sardaukar at 120 with three in stock, the Ordos quicken their marches 400 ticks later and
        // our first frigate comes 600 ticks later; for 10000 ticks nothing of the company hits us.
        {
            auto a = make();
            for (int t = 0; t < 10; ++t) a->tick();
            clearMesa(*a);
            for (int o : {1, 2}) a->ai(o).b(1) = 0;  // (no Ordos marches: an idle player must last the 10000 ticks)
            while (a->gameTicks() < 7000 || (a->gameTicks() < 9000 && armedUnits(a->sides()[kMerc]) < 4)) a->tick();
            const int hunters = armedUnits(a->sides()[kMerc]);  // the first frigate (7000) has landed its hunters
            CHECK(hunters >= 4);
            Side& as = a->sides()[kEmperor];
            CHECK(as.starportTypes[0] == kTrikeU && a->diplomacy(kMerc, kEmperor) == 1);
            if (!sendEngineer(*a)) return;
            int flipped = -1;
            for (int t = 0; t < 600 && flipped < 0; ++t) {
                a->tick();
                if (a->diplomacy(kMerc, kEmperor) == 0) flipped = static_cast<int>(a->gameTicks());
            }
            CHECK(flipped > 0 && portOf(*a, kEmperor) >= 0 && portOf(*a, kMerc) < 0);
            if (flipped < 0) return;
            a->tick();  // (the flag closes the group; its events ran in the flip tick)
            CHECK(a->diplomacy(kEmperor, kMerc) == 0 && a->diplomacy(kMerc, 1) == 1 && a->diplomacy(1, kMerc) == 1 &&
                  a->diplomacy(kMerc, 2) == 1 && a->diplomacy(2, kMerc) == 1 && a->diplomacy(1, 2) == 0);
            CHECK(as.starportTypes[0] == kSard && as.primaryBuilding[7] != kNoIndex);
            const auto opts = a->starportUnits(kEmperor);
            CHECK(opts[0].type == kSard && opts[0].price == 120 && opts[0].stock == 3);
            bool burnSeen = false, frigateSeen = false;
            int hitByCompany = 0;
            const int end = flipped + 10000;
            while (static_cast<int>(a->gameTicks()) < end && a->gameEndState() == GameEnd::None) {
                a->tick();
                const int t = static_cast<int>(a->gameTicks());
                if (t == flipped + 401)
                    burnSeen = a->ai(1).get<std::uint32_t>(0xf14) == 4000 && a->ai(2).get<std::uint32_t>(0xf14) == 4500;
                if (t == flipped + 601)
                    for (const Delivery& d : as.deliveries) frigateSeen = frigateSeen || (d.active && d.type == 2);
                for (int i = as.firstUnit; i != -1; i = as.nextObject(i))
                    hitByCompany += as.units[i].lastAttacked == 0 && as.units[i].attackerSide == kMerc;
                for (int i = as.firstBuilding; i != -1; i = as.nextObject(i))
                    hitByCompany += as.buildings[i].lastAttacked == 0 && as.buildings[i].attackerSide == kMerc;
            }
            CHECK(burnSeen && frigateSeen && hitByCompany == 0);
            CHECK(a->diplomacy(kMerc, kEmperor) == 0 && static_cast<int>(a->gameTicks()) == end);
            std::printf("emperor campaign: E6 - port captured at %d with %d company hunters in the field: stances flipped, "
                        "Sardaukar in slot 0 at 120 x3, Ordos rhythm 4000/4500 at +400, our frigate at +600, no company hit "
                        "on us for 10000 ticks (game state %d)\n", flipped, hunters, static_cast<int>(a->gameEndState()));
            // (b) The captured port destroyed: lost.
            if (a->gameEndState() == GameEnd::None) {
                const int ours = portOf(*a, kEmperor);
                CHECK(ours >= 0);
                if (ours >= 0) a->destroyBuilding(a->sides()[kEmperor].buildings[ours], true);
                for (int t = 0; t < 300 && a->gameEndState() == GameEnd::None; ++t) a->tick();
                CHECK(a->gameEndState() == GameEnd::Lost);
            }
        }
        // (c) The port destroyed before the capture: lost.
        {
            auto c = make();
            for (int t = 0; t < 100; ++t) c->tick();
            c->destroyBuilding(c->sides()[kMerc].buildings[portOf(*c, kMerc)], true);
            for (int t = 0; t < 300 && c->gameEndState() == GameEnd::None; ++t) c->tick();
            CHECK(c->gameEndState() == GameEnd::Lost);
        }
        // (d) A starport we build ourselves (Imperial = starport_h) changes nothing.
        {
            auto d = make();
            CHECK(d->addBuilding(kEmperor, kPortH, 3, 75, false) >= 0);
            for (int t = 0; t < 700; ++t) d->tick();
            bool frigate = false;
            for (const Delivery& dl : d->sides()[kEmperor].deliveries) frigate = frigate || (dl.active && dl.type == 2);
            CHECK(d->diplomacy(kMerc, kEmperor) == 1 && d->sides()[kEmperor].starportTypes[0] == kTrikeU && !frigate &&
                  d->gameEndState() == GameEnd::None);
        }
        // (e) Both Ordos sides removed: not won without the port; the capture then wins at once.
        {
            auto e = make();
            for (int t = 0; t < 10; ++t) e->tick();
            for (int o : {1, 2}) {
                destroyAll(*e, o, -1);
                killAll(*e, o);
            }
            clearMesa(*e);
            for (int t = 0; t < 300; ++t) e->tick();
            CHECK(e->gameEndState() == GameEnd::None);
            if (!sendEngineer(*e)) return;
            for (int t = 0; t < 800 && e->gameEndState() == GameEnd::None; ++t) e->tick();
            CHECK(e->gameEndState() == GameEnd::Won && portOf(*e, kEmperor) >= 0);
        }
        // (f) Everything of ours destroyed: lost.
        {
            auto f = make();
            for (int t = 0; t < 10; ++t) f->tick();
            destroyAll(*f, kEmperor, -1);
            killAll(*f, kEmperor);
            for (int t = 0; t < 400 && f->gameEndState() == GameEnd::None; ++t) f->tick();
            CHECK(f->gameEndState() == GameEnd::Lost);
        }
        // Deliveries: our Sardaukar at 6000, the company's first frigate at 7000 (while the port is theirs).
        {
            while (w->gameTicks() < 6400) w->tick();
            CHECK(countUnits(s, kSard) >= 7 - 3);  // (3 at the start, 4 more landing; some may have fallen by now)
            bool frigate = false;
            while (w->gameTicks() < 7002) w->tick();
            for (const Delivery& d : w->sides()[kMerc].deliveries) frigate = frigate || (d.active && d.type == 2);
            CHECK(frigate);
        }
        // Save / load round trip across the capture (the engineer goes in at step 6; the save is at 40,
        // before the old record is gone; the burn timer and our first frigate fall inside the run).
        reportRoundTrip("E6V1 (Emperor campaign, across the capture)",
                        saveRoundTrip(make, 40, 1400, [&](World& ww, std::uint32_t step) {
                            if (step == 5) clearMesa(ww);
                            if (step == 6) sendEngineer(ww);
                            scriptedOrders(ww, 3, step);
                        }));
    } else {
        std::printf("(campaigns/emperor/E6V1 not found: E6 tests skipped)\n");
    }

    // --- E8 "Throne on the Sand" (docs/emperor-campaign.md 11.5): two Harkonnen sides and the
    // Atreides in a pact; the Imperial palace lands on the rock shelf at 18000 (Add Building); a hired
    // company that warns and goes home past its casualty thresholds (Set AI Property + Select Unit +
    // Order Retreat); the Baron's palace gone -> the Duke stands down the same way.
    if (const formats::MissionFiles e8 = formats::findBuiltinMission(data, {camp}, "E8V1"); !e8.mis.empty() && !e8.map.empty()) {
        const auto mis8 = formats::loadMis(e8.mis);
        const auto map = ownMap(e8, 7200, 9216, 1130, 1495, 410, 486);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis8.tileAttributes + ".BIN"));
        constexpr int kMerc = 6, kDuke = 0, kBaron = 1, kWorks = 4;
        const int kPalaceH = buildingNamed("HARKONNEN PALACE"), kPortO = buildingNamed("ORDOS STAR PORT"),
                  kWallH = buildingNamed("HARKONNEN WALL"), kDeathHand = 24;  // (the tool's death_hand)
        CHECK(kPalaceH >= 0 && kPortO == 48 && kWallH >= 0 && T.units[kDeathHand].specialBehavior == behaviour::kDeathHand);
        CHECK(mis8.extended && mis8.tileset == "BLOXBAT" && mis8.timeLimit == 18000 && mis8.houseId[kEmperor] == 3 &&
              mis8.techLevel[kEmperor] == 7 && mis8.startingMoney[kEmperor] == 7000 && mis8.houseId[kDuke] == 0 &&
              mis8.houseId[kBaron] == 1 && mis8.houseId[kWorks] == 1 && mis8.houseId[kMerc] == 6);
        // Band 8 (5.1): first attack 6000-10000, between 6000-7000, build rate 950-1150, strength
        // 60-100, starport buying allowed; enemy credits 15000-28000; 6-15 hunting deliveries worth
        // 8900-11750, the first at 1-3000. (inBand above forbids buying, so band 8 is checked here.)
        {
            std::uint32_t credits = 0;
            for (int e : {kDuke, kBaron, kWorks}) {
                const auto& ai = mis8.aiSegments[std::size_t(e)];
                auto d = [&](std::size_t off) { std::uint32_t v; std::memcpy(&v, ai.data() + off, 4); return static_cast<int>(v); };
                CHECK(ai[1] == 1 && mis8.techLevel[std::size_t(e)] == 7 && ai[0x1d] == 1);
                CHECK(d(0xf10) >= 6000 && d(0xf10) <= 10000 && d(0xf14) >= 6000 && d(0xf14) <= 7000);
                CHECK(d(0x1d2c) >= 950 && d(0x1d2c) <= 1150 && ai[0xf3d] >= 60 && ai[0xf3d] <= 100);
                CHECK(d(0xf5c) >= 250 && d(0xf5c) <= 300);
                credits += mis8.startingMoney[std::size_t(e)];
            }
            int events = 0, cost = 0, first = 1 << 30;
            for (const auto& e : mis8.extEvents) {
                if (e[13] != 0 || e[18] != 1 || (e[15] != kDuke && e[15] != kBaron && e[15] != kWorks)) continue;
                ++events;
                for (int k = 0; k < e[14]; ++k)
                    if (T.units[e[47 + k]].primaryWeapon != -1) cost += static_cast<int>(T.units[e[47 + k]].cost);
                const auto& c = mis8.extConditions[e[19]];  // its first condition: Timer == N
                std::int32_t ticks = 0;
                std::memcpy(&ticks, c.data(), 4);
                CHECK(c[25] == 3 && c[27] == 2);
                first = std::min(first, static_cast<int>(ticks));
            }
            CHECK(credits >= 15000 && credits <= 28000 && events >= 6 && events <= 15 && cost >= 8900 && cost <= 11750 &&
                  first >= 1 && first <= 3000);
            std::printf("emperor campaign: E8 in its band - enemy credits %u, %d hunting deliveries worth %d, the first at %d\n",
                        credits, events, cost, first);
            const auto& ai = mis8.aiSegments[kMerc];  // the company: never marches, builds nothing
            auto d = [&](std::size_t off) { std::uint32_t v; std::memcpy(&v, ai.data() + off, 4); return v; };
            CHECK(ai[1] == 1 && ai[4] == 0 && d(0xf10) == 1000000000u && d(0x1d2c) == 250000);
        }
        auto make = [&]() { return std::make_unique<World>(map, mis8, tileAtr, tileData, rules, kEmperor); };
        if (const char* pr = std::getenv("D2K_E8_PROBE")) {  // balance probe: the company (side 6) with an idle player, log per 500 ticks
            auto w = make();
            const int until = std::atoi(pr);
            int firstKill = -1, lastKills = 0;
            while (static_cast<int>(w->gameTicks()) < until && w->gameEndState() == GameEnd::None) {
                w->tick();
                const int t = static_cast<int>(w->gameTicks());
                if (std::getenv("D2K_E8_PROBE_IMMORTAL") && t % 10 == 0)
                    for (int i = w->sides()[3].firstBuilding; i != -1; i = w->sides()[3].nextObject(i))
                        w->sides()[3].buildings[i].health = std::max<std::int32_t>(w->sides()[3].buildings[i].health, 20000);
                const Side& m = w->sides()[kMerc];
                if (m.unitsKilled > lastKills) { if (firstKill < 0) firstKill = t; lastKills = m.unitsKilled; }
                if (const char* pu = std::getenv("D2K_E8_PROBE_UNITS"); pu && t >= std::atoi(pu) && t < std::atoi(pu) + 1500 && t % 100 == 0) {
                    std::printf("E8UNITS t=%d:", t);
                    for (int i = m.firstUnit; i != -1; i = m.nextObject(i)) {
                        const Unit& u = m.units[i];
                        if (T.units[u.type].primaryWeapon == -1 || u.groupId == 1) continue;
                        std::printf(" [%d@%d,%d st%d->%d,%d]", u.type, u.tileX(), u.tileY(), int(u.state), u.targetX, u.targetY);
                    }
                    std::printf("\n");
                }
                if (const char* pn = std::getenv("D2K_E8_PROBE_NEAR"); pn && t >= std::atoi(pn) && t < std::atoi(pn) + 1500 && t % 100 == 0) {
                    int cx = 0, cy = 0, n = 0;
                    for (int i = m.firstUnit; i != -1; i = m.nextObject(i)) { const Unit& u = m.units[i];
                        if (T.units[u.type].primaryWeapon == -1 || u.groupId == 1 || u.tileY() < 20) continue; cx += u.tileX(); cy += u.tileY(); ++n; }
                    if (n) { cx /= n; cy /= n;
                        std::printf("E8NEAR t=%d merc %d at %d,%d; enemies within 12:", t, n, cx, cy);
                        for (int e : {kDuke, kBaron, kWorks}) { const Side& h = w->sides()[e];
                            for (int i = h.firstUnit; i != -1; i = h.nextObject(i)) { const Unit& u = h.units[i];
                                if (std::abs(u.tileX() - cx) + std::abs(u.tileY() - cy) <= 12) std::printf(" s%d:%d@%d,%d", e, u.type, u.tileX(), u.tileY()); } }
                        std::printf("\n"); }
                }
                if (t % 500 == 0) {
                    int n = 0, moving = 0, cx = 0, cy = 0;
                    for (int i = m.firstUnit; i != -1; i = m.nextObject(i)) {
                        const Unit& u = m.units[i];
                        if (T.units[u.type].primaryWeapon == -1) continue;
                        ++n; cx += u.tileX(); cy += u.tileY();
                        moving += u.state != UnitState::Idle && u.state != UnitState::Guarding;
                    }
                    if (n) { cx /= n; cy /= n; }
                    int eb = 0, eu = 0;
                    for (int e : {kDuke, kBaron, kWorks}) { const Side& h = w->sides()[e];
                        for (int i = h.firstBuilding; i != -1; i = h.nextObject(i)) ++eb;
                        for (int i = h.firstUnit; i != -1; i = h.nextObject(i)) ++eu; }
                    std::printf("E8PROBE t=%5d merc armed %2d active %2d centroid %2d,%2d killed %3d lost %3d cred %5d | enemy bld %d units %d | player armed %d\n",
                                t, n, moving, cx, cy, m.unitsKilled, m.unitsLost, w->credits(kMerc), eb, eu, armedUnits(w->sides()[kEmperor]));
                }
            }
            std::printf("E8PROBE end at %d, merc first kill %d, state %d\n", static_cast<int>(w->gameTicks()), firstKill, int(w->gameEndState()));
            return;
        }
        auto findBuilding = [&](const World& ww, int side, int type) {
            const Side& sd = ww.sides()[side];
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
                if (sd.buildings[i].type == type && sd.buildings[i].state != 17) return i;
            return -1;
        };
        // Enemies that cannot reach us: computer players off and their units removed (called every
        // 250 ticks, the scripted parties included), so a test can run long on an idle player.
        auto neuter = [&](World& ww, std::initializer_list<int> sides) {
            for (int o : sides) {
                ww.ai(o).b(1) = 0;
                killAll(ww, o);
            }
        };
        auto hitBy = [&](const World& ww, int attacker) {
            const Side& sd = ww.sides()[kEmperor];
            int n = 0;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i))
                n += sd.units[i].lastAttacked == 0 && sd.units[i].attackerSide == attacker;
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
                n += sd.buildings[i].lastAttacked == 0 && sd.buildings[i].attackerSide == attacker;
            return n;
        };
        auto w = make();
        const Side& s = w->sides()[kEmperor];
        int ours = 0;
        for (int i = s.firstBuilding; i != -1; i = s.nextObject(i)) ours += s.buildings[i].type == kYardI || s.buildings[i].type == kWindH;
        CHECK(ours == 2 && armedUnits(s) == 14 && countUnits(s, kSard) == 4);  // band 8: 0-2 buildings, 9-14 units
        int core = 0, turrets = 0, enemyArmy = 0, enemyValue = 0;
        for (int e : {kDuke, kBaron, kWorks}) {
            const Side& h = w->sides()[e];
            for (int i = h.firstBuilding; i != -1; i = h.nextObject(i)) {
                const auto& bt = T.buildings[h.buildings[i].type];
                if (bt.specialBehavior == building_behaviour::kWall) continue;
                (bt.primaryWeapon != -1 ? turrets : core) += 1;
            }
            enemyArmy += armedUnits(h);
            for (int i = h.firstUnit; i != -1; i = h.nextObject(i))
                if (T.units[h.units[i].type].primaryWeapon != -1) enemyValue += static_cast<int>(T.units[h.units[i].type].cost);
        }
        CHECK(core >= 54 && core <= 57 && turrets >= 13 && turrets <= 15 && enemyArmy >= 19 && enemyArmy <= 35 &&
              enemyValue >= 5220 && enemyValue <= 11810);  // band 8
        for (int a : {kDuke, kBaron, kWorks}) {
            CHECK(w->diplomacy(a, kEmperor) == 1 && w->diplomacy(kEmperor, a) == 1 && w->diplomacy(a, kMerc) == 1 &&
                  w->diplomacy(kMerc, a) == 1);
            for (int b : {kDuke, kBaron, kWorks}) CHECK(w->diplomacy(a, b) == 0);
        }
        CHECK(w->diplomacy(kMerc, kEmperor) == 0 && w->diplomacy(kEmperor, kMerc) == 0);
        CHECK(findBuilding(*w, kBaron, kPalaceH) >= 0 && findBuilding(*w, kMerc, kPortO) >= 0 &&
              findBuilding(*w, kEmperor, kPalace) < 0);
        for (int t = 0; t < 2; ++t) w->tick();
        for (int e : {kDuke, kBaron, kWorks, kMerc}) {  // power to spare and a purse: the selling rule cannot fire
            const Side& h = w->sides()[e];
            CHECK(h.powerOutput >= h.powerDemand + 200 && w->credits(e) >= 400);
        }
        std::printf("emperor campaign: E8 - own map %dx%d (%s), %d enemy buildings + %d turrets, %d units worth %d; power "
                    "%u/%u, %u/%u, %u/%u, %u/%u\n", map.width, map.height, mis8.tileset.c_str(), core, turrets, enemyArmy,
                    enemyValue, w->sides()[kDuke].powerOutput, w->sides()[kDuke].powerDemand, w->sides()[kBaron].powerOutput,
                    w->sides()[kBaron].powerDemand, w->sides()[kWorks].powerOutput, w->sides()[kWorks].powerDemand,
                    w->sides()[kMerc].powerOutput, w->sides()[kMerc].powerDemand);

        // The landing shelf: rock in the open sand; no cell of it within two cells (the placement
        // rule's reach) of any other buildable rock - four cells of sand at the least.
        constexpr int kShelfX = 27, kShelfY = 56;
        {
            auto buildable = [&](int x, int y) {
                return x >= 0 && y >= 0 && x < map.width && y < map.height &&
                       (tileAtr.flagsFor(map.cells[std::size_t(y * map.width + x)].tile) & cell_flags::kBuildOn) != 0;
            };
            std::vector<char> shelf(std::size_t(map.width * map.height), 0);  // buildable cells joined to (27,56)
            std::vector<std::pair<int, int>> todo{{kShelfX, kShelfY}};
            int cells = 0;
            while (!todo.empty()) {
                auto [x, y] = todo.back();
                todo.pop_back();
                if (!buildable(x, y) || shelf[std::size_t(y * map.width + x)]) continue;
                shelf[std::size_t(y * map.width + x)] = 1;
                ++cells;
                for (auto [dx, dy] : {std::pair{1, 0}, {-1, 0}, {0, 1}, {0, -1}}) todo.push_back({x + dx, y + dy});
            }
            int gap = 99;
            for (int y = 0; y < map.height; ++y)
                for (int x = 0; x < map.width; ++x) {
                    if (!shelf[std::size_t(y * map.width + x)]) continue;
                    for (int yy = std::max(0, y - 6); yy <= std::min(map.height - 1, y + 6); ++yy)
                        for (int xx = std::max(0, x - 6); xx <= std::min(map.width - 1, x + 6); ++xx)
                            if (buildable(xx, yy) && !shelf[std::size_t(yy * map.width + xx)])
                                gap = std::min(gap, std::max(std::abs(xx - x), std::abs(yy - y)) - 1);
                }
            for (int y = kShelfY; y < kShelfY + 3; ++y)
                for (int x = kShelfX; x < kShelfX + 3; ++x) CHECK(buildable(x, y) && shelf[std::size_t(y * map.width + x)]);
            CHECK(cells >= 25 && cells <= 60 && gap >= 4);
            std::printf("emperor campaign: E8 - landing shelf %d cells of buildable rock, %d cells of sand to other rock\n", cells,
                        gap);
        }

        // (a) The landing: a base walled out to the beachhead's eastern rim cannot build on the shelf
        // before 18000; at 18000 the palace stands at (27,56) at full health, an enemy tank parked on
        // its cells has become ours, Sardaukar are on the barracks strip, the guard comes at 24000; then
        // the palace destroyed loses.
        {
            auto a = make();
            for (int t = 0; t < 20; ++t) a->tick();
            CHECK(a->addBuilding(kEmperor, kBarracksH, 3, 44, false) >= 0);
            int walls = 0;  // walls wherever the placement rule allows them on the beachhead, out to its rim
            for (int pass = 0; pass < 12; ++pass)
                for (int y = 36; y < 64; ++y)
                    for (int x = 10; x < 24; ++x)
                        if (a->canPlaceBuilding(kEmperor, kWallH, x, y) && a->addBuilding(kEmperor, kWallH, x, y, false) >= 0) ++walls;
            auto sardOnStrip = [&](World& ww) {
                ww.updateIcons(kEmperor);
                for (const BuildOption& o : ww.buildableUnits(kEmperor))
                    if (o.type == kSard) return true;
                return false;
            };
            while (a->gameTicks() < 17990) {
                a->tick();
                if (a->gameTicks() % 250 == 0) neuter(*a, {kDuke, kBaron, kWorks});
            }
            bool shelfPlaceable = false;
            for (int y = kShelfY - 4; y < kShelfY + 7; ++y)
                for (int x = kShelfX - 4; x < kShelfX + 7; ++x) shelfPlaceable = shelfPlaceable || a->canPlaceBuilding(kEmperor, kWallH, x, y);
            CHECK(walls >= 20 && !shelfPlaceable && !sardOnStrip(*a) && a->gameEndState() == GameEnd::None &&
                  findBuilding(*a, kEmperor, kPalace) < 0);
            const int tank = a->addUnit(kBaron, kTankH, kShelfX + 1, kShelfY + 1, kShelfX + 1, kShelfY + 1);
            CHECK(tank >= 0);
            auto alive = [&](const Side& sd, int type) {  // (killed units stay in the list while they die)
                int n = 0;
                for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) n += sd.units[i].type == type && sd.units[i].state != UnitState::Dead;
                return n;
            };
            const int tanksBefore = alive(a->sides()[kEmperor], kTankH);
            while (a->gameTicks() < 18001) a->tick();
            const int pal = findBuilding(*a, kEmperor, kPalace);
            CHECK(pal >= 0);
            if (pal < 0) return;
            const Building& pb = a->sides()[kEmperor].buildings[pal];
            const int hp = pb.health;
            // The tank's cell gets no concrete (ModelAddConcrete skips occupied cells), so the palace
            // starts at half its hit points + half times the share on concrete and decays: the reason
            // for "clear the landing shelf". Without anything on the shelf it lands whole: (a2) below.
            const int fullHp = static_cast<int>(T.buildings[kPalace].hitPoints);
            CHECK(pb.tileX == kShelfX && pb.tileY == kShelfY && hp < fullHp && hp > fullHp / 2);
            CHECK(alive(a->sides()[kEmperor], kTankH) == tanksBefore + 1 && alive(a->sides()[kBaron], kTankH) == 0);
            CHECK(a->missionTimer() <= 0);  // the clock has run out
            for (int t = 0; t < 60; ++t) a->tick();
            bool shelfOurs = false;  // the shelf round the palace is ours to build on now
            for (int y = kShelfY - 2; y < kShelfY + 5; ++y)
                for (int x = kShelfX - 2; x < kShelfX + 5; ++x) shelfOurs = shelfOurs || a->canPlaceBuilding(kEmperor, kWallH, x, y);
            CHECK(shelfOurs && sardOnStrip(*a) && a->gameEndState() == GameEnd::None);
            const int sardBefore = countUnits(a->sides()[kEmperor], kSard);
            while (a->gameTicks() < 24900) {
                a->tick();
                if (a->gameTicks() % 250 == 0) neuter(*a, {kDuke, kBaron, kWorks});
            }
            CHECK(countUnits(a->sides()[kEmperor], kSard) >= sardBefore + 3 && a->gameEndState() == GameEnd::None);
            std::printf("emperor campaign: E8 - %d walls to the rim, shelf not placeable at 17990; palace landed at 27,56 "
                        "(%d hp), the Baron's tank on it is ours, Sardaukar on the strip, guard at 24000\n", walls, hp);
            const int pal2 = findBuilding(*a, kEmperor, kPalace);
            CHECK(pal2 >= 0);
            if (pal2 >= 0) a->destroyBuilding(a->sides()[kEmperor].buildings[pal2], true);
            for (int t = 0; t < 300 && a->gameEndState() == GameEnd::None; ++t) a->tick();
            CHECK(a->gameEndState() == GameEnd::Lost);
        }
        // (a2) Nothing on the shelf: the palace lands whole, on concrete, and does not decay.
        {
            auto a2 = make();
            while (a2->gameTicks() < 18300) {
                a2->tick();
                if (a2->gameTicks() % 250 == 0) neuter(*a2, {kDuke, kBaron, kWorks});
            }
            const int pal = findBuilding(*a2, kEmperor, kPalace);
            CHECK(pal >= 0 && a2->gameEndState() == GameEnd::None);
            if (pal >= 0) {
                const Building& pb = a2->sides()[kEmperor].buildings[pal];
                CHECK(pb.health == static_cast<int>(T.buildings[kPalace].hitPoints) && !(pb.flags & 0x8000));
            }
        }
        // (b) Before the landing only "everything lost" loses.
        {
            auto b = make();
            for (int t = 0; t < 20; ++t) b->tick();
            destroyAll(*b, kEmperor, -1);
            Side& bs = b->sides()[kEmperor];
            for (int i = bs.firstUnit, n = 0; i != -1;) {  // all but one unit
                const int nx = bs.nextObject(i);
                if (n++ > 0) b->destroyUnit(bs.units[i]);
                i = nx;
            }
            for (int t = 0; t < 600; ++t) {
                b->tick();
                if (b->gameTicks() % 100 == 0) neuter(*b, {kDuke, kBaron, kWorks});
            }
            CHECK(b->gameEndState() == GameEnd::None);
            killAll(*b, kEmperor);
            for (int t = 0; t < 400 && b->gameEndState() == GameEnd::None; ++t) b->tick();
            CHECK(b->gameEndState() == GameEnd::Lost);
        }
        // (c) The company: 21 lost at 2.1 per kill -> the warning (its carryall parties go on); 33 lost at 3.3 ->
        // it goes home: computer player off, its units ordered back to its camp, no party any more;
        // it stays our ally.
        {
            auto c = make();
            for (int t = 0; t < 7600; ++t) {
                c->tick();
                if (c->gameTicks() % 250 == 0) neuter(*c, {kDuke, kBaron, kWorks});
            }
            Side& m = c->sides()[kMerc];
            CHECK(armedUnits(m) >= 8);  // (the garrison; the answering parties of 1800 and 3800 may be gone: enemy buildings are not hunted)
            m.unitsLost = 21;  // over the warning (20 at 1.1 per kill), under the quit (32 at 1.25)
            m.unitsKilled = 10;
            for (int t = 0; t < 5; ++t) c->tick();
            CHECK(c->ai(kMerc).b(1) == 1);
            m.unitsLost = 33;  // over the quit
            int quitAt = -1;
            for (int t = 0; t < 5 && quitAt < 0; ++t) {
                c->tick();
                if (c->ai(kMerc).b(1) == 0) quitAt = static_cast<int>(c->gameTicks());
            }
            CHECK(quitAt > 0);
            c->tick();  // (the queued Retreat orders are executed in the next tick)
            int bx = 0, by = 0;
            c->findBestBasePosition(kMerc, bx, by);
            int home = 0, units = 0;
            for (int i = m.firstUnit; i != -1; i = m.nextObject(i)) {
                const Unit& u = m.units[i];
                if (T.units[u.type].primaryWeapon == -1) continue;
                ++units;
                home += u.targetX == bx && u.targetY == by;
            }
            CHECK(units > 0 && home == units && c->diplomacy(kMerc, kEmperor) == 0 && c->diplomacy(kEmperor, kMerc) == 0);
            int parties = 0;
            while (c->gameTicks() < 28000) {
                c->tick();
                if (c->gameTicks() % 250 == 0) neuter(*c, {kDuke, kBaron, kWorks});
                for (const Delivery& d : m.deliveries) parties += d.active && c->gameTicks() % 50 == 0;
            }
            CHECK(parties == 0 && c->ai(kMerc).b(1) == 0);
            std::printf("emperor campaign: E8 - company warned, then quit at %d: computer player off, %d of %d units sent home "
                        "to %d,%d, no party (10800 .. 24300) to 28000\n", quitAt, home, units, bx, by);
        }
        // (d) The pact: the Atreides march on us (their computer player on, the Harkonnen held); the
        // Baron's palace destroyed (or captured) -> 0<->3 and 0<->6 allies both ways, the Duke's
        // computer player off, his units sent home, and nothing of the Atreides hits anything of ours
        // for 20000 ticks. A captured palace also puts the Death Hand on our strip.
        auto splitTest = [&](bool capture) {
            auto d = make();
            int bx0 = 0, by0 = 0;
            d->findBestBasePosition(kDuke, bx0, by0);
            auto awayFromHome = [&](World& ww) {
                int n = 0;
                const Side& sd = ww.sides()[kDuke];
                for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i))
                    if (T.units[sd.units[i].type].primaryWeapon != -1 &&
                        std::max(std::abs(sd.units[i].tileX() - bx0), std::abs(sd.units[i].tileY() - by0)) > 30)
                        ++n;
                return n;
            };
            auto killDrops = [&](World& ww) {  // the Atreides carryall parties at c: not the case under test
                Side& sd = ww.sides()[kDuke];
                for (int i = sd.firstUnit; i != -1;) {
                    const int nx = sd.nextObject(i);
                    if (std::abs(sd.units[i].tileX() - 20) <= 10 && std::abs(sd.units[i].tileY() - 33) <= 10) ww.destroyUnit(sd.units[i]);
                    i = nx;
                }
            };
            int away = 0;
            while (d->gameTicks() < 30000) {
                d->tick();
                const auto t = d->gameTicks();
                if (t % 250 == 0) neuter(*d, {kBaron, kWorks});
                if (t == 3700 || t == 9200) killDrops(*d);
                if (t > 9500 && (away = awayFromHome(*d)) >= 3) break;
            }
            CHECK(away >= 3 && d->gameEndState() == GameEnd::None);
            const int pal = findBuilding(*d, kBaron, kPalaceH);
            CHECK(pal >= 0);
            if (pal < 0) return;
            if (capture) {  // the spur's turrets silenced, an engineer of ours walked in
                Side& hb = d->sides()[kBaron];
                for (int i = hb.firstBuilding; i != -1;) {
                    const int n = hb.nextObject(i);
                    if (T.buildings[hb.buildings[i].type].primaryWeapon != -1) d->destroyBuilding(hb.buildings[i], true);
                    i = n;
                }
                const Building& pb = hb.buildings[pal];
                const int eng = d->addUnit(kEmperor, unitNamed("ENGINEER"), pb.tileX + 1, pb.tileY + 3, pb.tileX + 1, pb.tileY + 3);
                CHECK(eng >= 0);
                if (eng >= 0) d->orderAttackBuilding(kEmperor, eng, kBaron, pal);
            } else {
                d->destroyBuilding(d->sides()[kBaron].buildings[pal], true);
            }
            int split = -1;
            for (int t = 0; t < 800 && split < 0; ++t) {
                d->tick();
                if (d->diplomacy(kDuke, kEmperor) == 0) split = static_cast<int>(d->gameTicks());
            }
            CHECK(split > 0);
            if (split < 0) return;
            d->tick();
            CHECK(d->diplomacy(kEmperor, kDuke) == 0 && d->diplomacy(kDuke, kMerc) == 0 && d->diplomacy(kMerc, kDuke) == 0 &&
                  d->ai(kDuke).b(1) == 0 && d->diplomacy(kDuke, kBaron) == 0);
            int bx = 0, by = 0, home = 0, units = 0;
            d->findBestBasePosition(kDuke, bx, by);
            const Side& ds = d->sides()[kDuke];
            for (int i = ds.firstUnit; i != -1; i = ds.nextObject(i)) {
                const Unit& u = ds.units[i];
                if (T.units[u.type].primaryWeapon == -1) continue;
                ++units;
                home += u.targetX == bx && u.targetY == by;
            }
            CHECK(units > 0 && home >= std::min(units, 64) * 3 / 4);
            int hits = 0;
            const int end = split + 20000;
            while (static_cast<int>(d->gameTicks()) < end && d->gameEndState() == GameEnd::None) {
                d->tick();
                if (d->gameTicks() % 250 == 0) neuter(*d, {kBaron, kWorks, kMerc});  // (the company's hunters would end the game: not under test)
                if (static_cast<int>(d->gameTicks()) > split + 20) hits += hitBy(*d, kDuke);
            }
            CHECK(hits == 0 && static_cast<int>(d->gameTicks()) == end && d->diplomacy(kDuke, kEmperor) == 0);
            if (capture) {
                bool deathHand = false;
                d->updateIcons(kEmperor);
                for (const BuildOption& o : d->buildableUnits(kEmperor)) deathHand = deathHand || o.type == kDeathHand;
                CHECK(deathHand);
            }
            std::printf("emperor campaign: E8 - Baron's palace %s at %d with %d Atreides units on the march: allies both ways, "
                        "computer player off, %d of %d sent home, no Atreides hit on us for 20000 ticks%s\n",
                        capture ? "captured" : "destroyed", split, away, home, units, capture ? ", Death Hand on our strip" : "");
        };
        splitTest(false);
        splitTest(true);
        // (e) Both Harkonnen sides removed: won, the Atreides alive.
        {
            auto e = make();
            for (int t = 0; t < 20; ++t) e->tick();
            for (int o : {kBaron, kWorks}) {
                destroyAll(*e, o, -1);
                killAll(*e, o);
            }
            for (int t = 0; t < 400 && e->gameEndState() == GameEnd::None; ++t) e->tick();
            CHECK(e->gameEndState() == GameEnd::Won && e->sides()[kDuke].firstBuilding != -1);
        }
        // (f) Everything of ours destroyed: lost.
        {
            auto f = make();
            for (int t = 0; t < 20; ++t) f->tick();
            destroyAll(*f, kEmperor, -1);
            killAll(*f, kEmperor);
            for (int t = 0; t < 400 && f->gameEndState() == GameEnd::None; ++t) f->tick();
            CHECK(f->gameEndState() == GameEnd::Lost);
        }
        // Deliveries: the two early landings at 1500 and the company's answer (a carryall party) at 1800.
        {
            while (w->gameTicks() < 1502) w->tick();
            int hunt = 0;
            for (int e : {kBaron, kWorks})
                for (const Delivery& d : w->sides()[e].deliveries) hunt += d.active && d.type == 1;
            CHECK(hunt == 2);
            while (w->gameTicks() < 1850) w->tick();
            bool party = false;
            for (const Delivery& d : w->sides()[kMerc].deliveries) party = party || (d.active && d.type == 1 && d.deployAction == 1);
            CHECK(party);
        }
        // The company is not passive (docs 11.5 "The company, tuned"): seven carryall parties that hunt (answering the Houses'
        // landings at 1800 and 3800, the marches at 10800 .. 24300), none by frigate; with the player idle it has
        // killed the first enemies by 3000 (before the tuning its first kill came at 15000).
        {
            int parties = 0, frigates = 0;
            for (const auto& e : mis8.extEvents) {
                if (e[15] != kMerc) continue;
                parties += e[13] == 0 && e[18] == 1;
                frigates += e[13] == 1;
            }
            CHECK(parties == 7 && frigates == 0);
            auto k = make();
            while (k->gameTicks() < 3000) k->tick();
            CHECK(k->sides()[kMerc].unitsKilled >= 3 && k->sides()[kMerc].unitsLost <= 2 && k->gameEndState() == GameEnd::None);
            while (k->gameTicks() < 6000) k->tick();
            CHECK(k->sides()[kMerc].unitsKilled >= 5);
            std::printf("emperor campaign: E8 - the company answers the landings: %d carryall parties, %d kills / %d losses at 6000\n",
                        parties, k->sides()[kMerc].unitsKilled, k->sides()[kMerc].unitsLost);
        }
        // Save / load round trips across the landing (enemies held, so the base lives to see it) and
        // across the split (the Baron's palace destroyed at step 5 of a run that starts at 12000).
        auto makeAt = [&](int ticks, bool heldEnemies) {
            return [&, ticks, heldEnemies]() {
                auto ww = make();
                while (static_cast<int>(ww->gameTicks()) < ticks) {
                    ww->tick();
                    if (heldEnemies && ww->gameTicks() % 250 == 0) neuter(*ww, {kDuke, kBaron, kWorks});
                }
                return ww;
            };
        };
        reportRoundTrip("E8V1 (Emperor campaign, across the palace landing)",
                        saveRoundTrip(makeAt(17700, true), 200, 600, [&](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
        reportRoundTrip("E8V1 (Emperor campaign, across the Atreides stand-down)",
                        saveRoundTrip(makeAt(12000, false), 40, 1400, [&](World& ww, std::uint32_t step) {
                            if (step == 5) {
                                const int p = findBuilding(ww, kBaron, kPalaceH);
                                if (p >= 0) ww.destroyBuilding(ww.sides()[kBaron].buildings[p], true);
                            }
                            scriptedOrders(ww, 3, step);
                        }));
    } else {
        std::printf("(campaigns/emperor/E8V1 not found: E8 tests skipped)\n");
    }
#endif
}

// Smooth camera (render/camera_smooth.hpp): render / input only. The eased motion must not depend
// on the frame rate (60 / 120 / 144 Hz and uneven frames end at the same place), the scroll eases
// in and out, the zoom glide ends exactly on its target, and a drag that rested gives no flick.
// Smooth driving (render/smooth_drive.hpp): a tank driving a route with corners, drawn at 3 frames
// per tick. The drawn position stays within 8 px of the tick-interpolated one, leaves the straight
// 8-direction legs at the corners, the drawn heading turns without jumps, and the simulation is
// bit-identical to a run without it (positions restored after every frame).
// ---------------------------------------------------------------------------------------
// "Unit movement: Modern" (game/modern_move.cpp, docs/modern-movement.md)

int vehicleCellCount(const World& w) {
    int n = 0;
    for (int y = 0; y < w.height(); ++y)
        for (int x = 0; x < w.width(); ++x) n += (w.cell(x, y).flags & cell_flags::kVehicle) != 0;
    return n;
}

// A straight drive at an angle that is not a multiple of 45 degrees: the hull points along the
// line (fine heading), the track stays on the line (no 8-way staircase), and the tank stops
// exactly at the target tile's centre.
void testModernDiagonal() {
    Fixture f;
    auto w = f.world(32, 32);
    w->setModernMovement(true);
    const int i = w->addUnit(0, kTank, 2, 2, 2, 2);
    w->orderMove(0, i, 20, 11);
    const Unit& u = w->sides()[0].units[i];
    // The line from (2,2) to (20,11) centres: direction (18, 9) tiles.
    const double lx = 18, ly = 9, ll = std::sqrt(lx * lx + ly * ly);
    double maxOff = 0;
    int t = 0, headingSeen = -1;
    for (t = 1; t <= 600; ++t) {
        w->tick();
        const double px = u.posX / 65536.0 - (2 * 32 + 16), py = u.posY / 65536.0 - (2 * 32 + 16);
        maxOff = std::max(maxOff, std::abs(px * ly - py * lx) / ll);
        if (t == 60) headingSeen = u.mm.heading;
        CHECK(vehicleCellCount(*w) == 1);
        if (u.state == UnitState::Idle) break;
    }
    std::printf("modern: diagonal 18x9 tiles in %d ticks, max %.2f px off the line, heading %d (line %d)\n", t, maxOff,
                headingSeen, int(std::lround(std::atan2(lx, -ly) * 32768 / 3.14159265)) & 0xFFFF);
    CHECK(u.state == UnitState::Idle && u.blockFromX == 20 && u.blockFromY == 11);
    CHECK(u.posX == tileCentre(20) && u.posY == tileCentre(11));
    CHECK(maxOff < 4.0);
    // Heading along the line (atan2(dx, -dy) with screen y down: 18 east, 9 south = 116.6 degrees).
    const int lineHeading = int(std::lround(std::atan2(lx, -ly) * 32768 / 3.14159265)) & 0xFFFF;
    CHECK(std::abs(headingSeen - lineHeading) < 2 * 182);
    CHECK((w->cell(20, 11).flags & 0xF) == 0x8 && (w->cell(2, 2).flags & 0x8) == 0);
    // Straight-line time: ~ distance / speed (2 px/tick) plus the turn and the ramps.
    const double dist = std::sqrt(18.0 * 18 + 9 * 9) * 32;
    CHECK(t < int(dist / 2) + 60);
}

// Ten tanks through a 2-tile gap in a wall to a point beyond it: no deadlock, every tank on its
// own tile round the target, never two vehicles on one cell.
void testModernGroupChoke() {
    Fixture f;
    auto w = f.world(40, 24);
    w->setModernMovement(true);
    for (int y = 0; y < 24; ++y)
        if (y != 11 && y != 12) w->cell(20, y).flags = 0;
    std::vector<int> ids;
    for (int k = 0; k < 10; ++k) ids.push_back(w->addUnit(0, kTank, 4 + (k % 5) * 2, 6 + (k / 5) * 3, 4 + (k % 5) * 2, 6 + (k / 5) * 3));
    for (int id : ids) w->orderMove(0, id, 31, 16);
    int t = 0;
    bool allIdle = false;
    for (t = 1; t <= 4000 && !allIdle; ++t) {
        w->tick();
        CHECK(vehicleCellCount(*w) == 10);
        allIdle = true;
        for (int id : ids) allIdle = allIdle && w->sides()[0].units[id].state == UnitState::Idle;
        if (std::getenv("D2K_MODERN_DEBUG") && (t % 25 == 0 || t == 1)) {
            std::printf("t=%d", t);
            for (int id : ids) {
                const Unit& u = w->sides()[0].units[id];
                std::printf(" [%d %d,%d (%d,%d) s%d st%d sp%x stall%d T%d,%d wp%d/%d]", id, u.blockFromX, u.blockFromY, u.posX >> 16,
                            u.posY >> 16, int(u.state), u.posSteps, u.mm.speed, u.mm.stall, u.targetX, u.targetY, u.mm.wpIndex, u.mm.wpCount);
            }
            std::printf("\n");
        }
    }
    int far = 0, maxR = 0;
    for (std::size_t a = 0; a < ids.size(); ++a) {
        const Unit& u = w->sides()[0].units[ids[a]];
        far += u.blockFromX > 20;
        maxR = std::max(maxR, chebyshev(u.blockFromX, u.blockFromY, 31, 16));
        for (std::size_t b = a + 1; b < ids.size(); ++b) {
            const Unit& v = w->sides()[0].units[ids[b]];
            CHECK(!(u.blockFromX == v.blockFromX && u.blockFromY == v.blockFromY));
        }
    }
    std::printf("modern: 10 tanks through a 2-tile gap: all idle after %d ticks, %d beyond the wall, spread %d tiles\n", t, far,
                maxR);
    CHECK(allIdle);
    CHECK(far == 10);
    CHECK(maxR <= 3);
}

// Two vehicles of a side meeting head-on (owner report 2026-11-19: two tanks next to a cliff
// side-stepping in lockstep): in the open, and inside a 1-tile corridor through a thick wall. One
// of them (the higher pool index) pulls over off the other's lane and waits, the other holds; both
// reach their goals, never two vehicles on one cell.
void testModernHeadOn() {
    auto run = [](const char* name, bool corridor, int ax, int bx, int y, int limit) {
        Fixture f;
        auto w = f.world(32, 21);
        w->setModernMovement(true);
        if (corridor)
            for (int yy = 0; yy < 21; ++yy)
                for (int x = 13; x <= 17; ++x)
                    if (yy != y) w->cell(x, yy).flags = 0;
        const int a = w->addUnit(0, kTank, ax, y, ax, y);
        const int b = w->addUnit(0, kTank, bx, y, bx, y);
        w->orderMove(0, a, bx, y);
        w->orderMove(0, b, ax, y);
        const Unit& ua = w->sides()[0].units[a];
        const Unit& ub = w->sides()[0].units[b];
        int t = 0;
        bool done = false;
        for (t = 1; t <= limit && !done; ++t) {
            w->tick();
            CHECK(vehicleCellCount(*w) == 2);
            CHECK(!(ua.blockFromX == ub.blockFromX && ua.blockFromY == ub.blockFromY));
            done = ua.state == UnitState::Idle && ub.state == UnitState::Idle && ua.blockFromX == bx && ub.blockFromX == ax &&
                   ua.blockFromY == y && ub.blockFromY == y;
            if (std::getenv("D2K_MODERN_DEBUG") && t % 20 == 0)
                std::printf("t=%d A(%d,%d) st%d stall%d fl%d  B(%d,%d) st%d stall%d fl%d\n", t, ua.posX >> 16, ua.posY >> 16,
                            int(ua.state), ua.mm.stall, ua.mm.flags, ub.posX >> 16, ub.posY >> 16, int(ub.state), ub.mm.stall,
                            ub.mm.flags);
        }
        std::printf("modern: head-on %s: %s after %d ticks (A at %d,%d, B at %d,%d)\n", name, done ? "both arrived" : "NOT arrived",
                    t, ua.blockFromX, ua.blockFromY, ub.blockFromX, ub.blockFromY);
        CHECK(done);
    };
    run("in the open", false, 6, 24, 10, 1500);
    run("in a 1-tile corridor", true, 6, 24, 10, 2000);
}

// A harvester's whole cycle with Modern movement: from the field to the refinery dock (it stops
// exactly on the dock tile's centre and docks facing south-east), unloads, drives back to spice.
void testModernHarvesterCycle() {
    EcoFixture fx;
    auto w = fx.world(32, 32);
    w->setModernMovement(true);
    Side& s = w->sides()[0];
    const int ri = w->addBuilding(0, kRefin, 6, 6, true, true);
    CHECK(ri >= 0);
    for (int y = 19; y <= 23; ++y)
        for (int x = 19; x <= 23; ++x) w->cell(x, y).flags |= 0x200000;  // spice level 2
    const int hi = w->addUnit(0, kHarv, 21, 21, 21, 21);
    Unit& h = s.units[hi];
    CHECK(h.state == UnitState::Harvesting && h.refineryIndex == ri);
    int dx = 0, dy = 0;
    for (int k = 0; k < 4; ++k) dx = 8, dy = 7;  // refinery (6,6) + exit point (2,1)
    bool docked = false, back = false, dockExact = false;
    int t = 0, maxVehicles = 0;
    UnitState prev = h.state;
    for (t = 1; t <= 12000 && !back; ++t) {
        w->tick();
        maxVehicles = std::max(maxVehicles, vehicleCellCount(*w));
        if (h.state == UnitState::UnloadingSpice && !docked) {
            docked = true;
            dockExact = h.blockFromX == dx && h.blockFromY == dy && h.posX == tileCentre(dx) && h.posY == tileCentre(dy) &&
                        h.facing == 12;
            if (!dockExact)
                std::printf("dock: at %d,%d px %d,%d facing %d (dock %d,%d)\n", h.blockFromX, h.blockFromY, h.posX >> 16, h.posY >> 16,
                            h.facing, dx, dy);
        }
        if (docked && h.state == UnitState::Harvesting && prev == UnitState::MovingToHarvest) back = true;
        prev = h.state;
    }
    std::printf("modern: harvester field -> dock (%s) -> unload -> field in %d ticks, spice harvested %d\n",
                dockExact ? "exact" : "OFF", t, s.spiceHarvested);
    CHECK(docked && dockExact && back);
    CHECK(s.spiceHarvested == 700);
    CHECK(maxVehicles == 1);
    CHECK(w->cell(h.blockFromX, h.blockFromY).flags & 0x700000);  // back on spice
}

// Owner report 2026-11-27 ("my carryalls are not picking up harvesters ... they are driving on
// their own"): a full harvester far from its refinery with an idle carryall asks for it at once
// (LAB_004999dd: squared distance > HarvesterDriveDistance at a tile centre) and is carried, under
// both movement rules. Modern vehicles never rest on the tile centres they drive through, so before
// the fix they asked only when traffic stopped them.
void runHarvesterAirlift(bool modern) {
    EcoFixture fx;
    auto w = fx.world(32, 32);
    w->setModernMovement(modern);
    Side& s = w->sides()[0];
    w->addBuilding(0, kRefin, 6, 6, true, true);  // dock (8,7)
    for (int y = 23; y <= 27; ++y)
        for (int x = 23; x <= 27; ++x) w->cell(x, y).flags |= 0x200000;  // spice level 2
    const int hi = w->addUnit(0, kHarv, 25, 25, 25, 25);
    const int ci = w->addUnit(0, kCarry, 10, 10, 10, 10);  // flies in from the edge, then idles
    const Unit& h = s.units[hi];
    const Unit& c = s.units[ci];
    CHECK(h.state == UnitState::Harvesting && s.carryallCount == 1);
    int askTick = -1, liftTick = -1, unloadTick = -1, askX = -1, askY = -1;
    for (int t = 1; t <= 12000 && unloadTick < 0; ++t) {
        w->tick();
        if (askTick < 0 && h.state == UnitState::AwaitingAirlift) {
            askTick = t;
            askX = h.blockFromX;
            askY = h.blockFromY;
            CHECK(c.state == UnitState::Idle || c.state == UnitState::Moving);  // the carryall had arrived
        }
        if (liftTick < 0 && h.state == UnitState::Airlifted) liftTick = t;
        if (h.state == UnitState::UnloadingSpice) unloadTick = t;
    }
    std::printf("%s: harvester asked for a carryall at %d (cell %d,%d), lifted at %d, unloading at %d\n",
                modern ? "modern" : "original", askTick, askX, askY, liftTick, unloadTick);
    CHECK(askTick > 0 && liftTick > askTick && unloadTick > liftTick);
    // It asked as it set off from the field (the original: at the first tile centre), not on the way.
    CHECK(askX >= 22 && askY >= 22);
}

void testHarvesterAirlift() {
    runHarvesterAirlift(false);
    runHarvesterAirlift(true);
}

// Owner report 2026-11-25 ("units walking into other units - I still see my harvester asking some
// troops to move"): the harvester's way from the field to the dock crosses a 3x3 block of idle
// infantry with open ground round it. Modern drives round them (only a unit on the goal, or one
// with no way round, is asked to make room); counts the move-away requests (infantry entering
// MovingAway) and the ticks of the field -> dock trip, with and without the infantry.
struct HarvThroughResult { int dockTick = -1, asked = 0; };
// late: the infantry block is placed 4 tiles ahead of the harvester once it drives to the refinery
// (troops that walked into its way after it planned).
HarvThroughResult runHarvesterThroughInfantry(bool modern, bool infantry, bool late = false) {
    EcoFixture fx;
    auto w = fx.world(32, 32);
    w->setModernMovement(modern);
    Side& s = w->sides()[0];
    w->addBuilding(0, kRefin, 6, 6, true, true);
    for (int y = 19; y <= 23; ++y)
        for (int x = 19; x <= 23; ++x) w->cell(x, y).flags |= 0x200000;
    const int hi = w->addUnit(0, kHarv, 21, 21, 21, 21);
    std::vector<int> inf;
    int bx0 = 13, by0 = 13, bx1 = 15, by1 = 15;  // D2K_HARV_INF="x0,y0,x1,y1": another block (exploration)
    if (const char* e = std::getenv("D2K_HARV_INF")) std::sscanf(e, "%d,%d,%d,%d", &bx0, &by0, &bx1, &by1);
    if (infantry && !late)
        for (int y = by0; y <= by1; ++y)
            for (int x = bx0; x <= bx1; ++x) inf.push_back(w->addUnit(0, kInfantry, x, y, x, y));
    const Unit& h = s.units[hi];
    HarvThroughResult r;
    std::vector<UnitState> prev(inf.size(), UnitState::Idle);
    for (int k = 0; k < int(inf.size()); ++k) prev[std::size_t(k)] = s.units[inf[std::size_t(k)]].state;
    for (int t = 1; t <= 8000 && r.dockTick < 0; ++t) {
        w->tick();
        if (late && infantry && inf.empty() && h.state == UnitState::MovingToRefinery && h.blockFromX <= 18) {
            // 4 tiles ahead along its heading (towards the dock at 8,7)
            const int cx = h.blockFromX - 4, cy = h.blockFromY - 4;
            for (int y = cy - 1; y <= cy + 1; ++y)
                for (int x = cx - 1; x <= cx + 1; ++x) inf.push_back(w->addUnit(0, kInfantry, x, y, x, y));
            prev.assign(inf.size(), UnitState::Idle);
            for (std::size_t k = 0; k < inf.size(); ++k) prev[k] = s.units[inf[k]].state;
        }
        for (std::size_t k = 0; k < inf.size(); ++k) {
            const UnitState st = s.units[inf[k]].state;
            r.asked += st == UnitState::MovingAway && prev[k] != UnitState::MovingAway;
            prev[k] = st;
        }
        if (h.state == UnitState::EnteringRefinery || h.state == UnitState::UnloadingSpice) r.dockTick = t;
    }
    return r;
}

void testModernHarvesterThroughInfantry() {
    const HarvThroughResult o = runHarvesterThroughInfantry(false, true), m0 = runHarvesterThroughInfantry(true, false),
                            m = runHarvesterThroughInfantry(true, true);
    std::printf("harvester to the dock past 9 idle infantry: original docked at %d ticks, %d move-away requests; modern %d "
                "(%d without the infantry), %d requests\n", o.dockTick, o.asked, m.dockTick, m0.dockTick, m.asked);
    const HarvThroughResult ol = runHarvesterThroughInfantry(false, true, true), ml = runHarvesterThroughInfantry(true, true, true);
    std::printf("  the same block put 4 tiles ahead while it drives: original %d ticks, %d requests; modern %d, %d requests\n",
                ol.dockTick, ol.asked, ml.dockTick, ml.asked);
    CHECK(m.dockTick > 0 && m0.dockTick > 0 && ml.dockTick > 0);
    CHECK(m.asked == 0 && ml.asked == 0);
    CHECK(m.dockTick <= m0.dockTick + 120);
}

// A vehicle standing on a building cell whose only ways out are diagonal between two building
// cells (owner report 2026-11-25, SAVE2.SAV / load row "3.", E5V1: a siege tank on the starport's
// centre cell, the frigate drop tile, never moved again: the A* forbade cutting the corners).
// The original's MoveUnit steps diagonally there (CanUnitUseSquare checks the cell entered only).
void testModernLeaveBuildingCell() {
    Fixture f;
    auto w = f.world(24, 24);
    w->setModernMovement(true);
    for (int y = 10; y <= 12; ++y)
        for (int x = 10; x <= 12; ++x)
            if (!(y == 12 && x != 11)) w->cell(x, y).flags = cell_flags::kBuilding;  // a starport-like 3x3, open bottom corners
    const int i = w->addUnit(0, kTank, 11, 11, 11, 11);
    w->orderMove(0, i, 11, 20);
    const Unit& u = w->sides()[0].units[i];
    bool onBuilding = false;
    int t = runUntilIdle(*w, 0, i, 600);
    for (int y = 10; y <= 12; ++y)
        for (int x = 10; x <= 12; ++x) onBuilding = onBuilding || (w->cell(x, y).flags & cell_flags::kVehicle);
    std::printf("modern: off a building cell through a diagonal gap: %s after %d ticks at %d,%d\n",
                u.blockFromY == 20 ? "arrived" : "STUCK", t, u.blockFromX, u.blockFromY);
    CHECK(u.blockFromX == 11 && u.blockFromY == 20);
    CHECK(!onBuilding && vehicleCellCount(*w) == 1);
}

void testPlacementExitPreview() {
    EcoFixture fixture;
    auto world = fixture.world(32, 32);
    world->setModernMovement(true);
    CHECK(world->addBuilding(0, kRefin, 10, 10, true, true) >= 0);
    const int x = 12, y = 11;
    auto preview = [&](int type, int px, int py) {
        return placementExits(*world, 0, type, px, py);
    };
    // Leave only the southeast diagonal out of the refinery dock.
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            if ((dx || dy) && !(dx == 1 && dy == 1)) world->cell(x + dx, y + dy).flags |= cell_flags::kBuilding;
    world->cell(x + 1, y + 1).flags |= cell_flags::kInfantryMask;
    const auto open = preview(kSlab, x + 1, y + 1);
    CHECK(open.size() == 1 && !open[0].newlyBlocked && open[0].dx == 1 && open[0].dy == 1);
    const auto blocked = preview(kWind, x + 1, y + 1);
    CHECK(blocked.size() == 1 && blocked[0].newlyBlocked);
    world->cell(x + 1, y + 1).flags |= cell_flags::kBuilding;
    CHECK(preview(kWind, x + 1, y + 1).empty());  // Existing enclosure.
    CHECK(preview(kWind, 25, 25).empty());

    auto factory = fixture.world(32, 32);
    CHECK(factory->addBuilding(0, kHeavy, 10, 10, true, true) >= 0);
    const auto apron = placementExits(*factory, 0, kWind, 11, 13);
    CHECK(apron.size() == 1 && apron[0].newlyBlocked);
    const auto beside = placementExits(*factory, 0, kWind, 13, 13);
    CHECK(beside.size() == 1 && !beside[0].newlyBlocked);
}

// A dock is driveable, but adjacent structures can leave only a diagonal exit.
void testModernSingleVehicleLeavesDock() {
    EcoFixture f;
    for (int type : {kHarv, kTank}) {
        enum Layout { Closed, Open, InfantryInStraightLane };
        for (Layout layout : {Closed, Open, InfantryInStraightLane}) {
            const bool open = layout != Closed;
            auto w = f.world(24, 24);
            w->setModernMovement(true);
            CHECK(w->addBuilding(0, kRefin, 6, 6, true, true) >= 0);
            const int sx = 8, sy = 7;
            for (int y = sy - 1; y <= sy + 1; ++y)
                for (int x = sx - 1; x <= sx + 1; ++x)
                    if (!(x == sx && y == sy) && !(open && x == sx - 1 && y == sy + 1) &&
                        !(layout == InfantryInStraightLane && x == sx + 1 && y == sy))
                        w->cell(x, y).flags |= cell_flags::kBuilding;
            if (layout == InfantryInStraightLane) CHECK(w->addUnit(0, kInfantry, sx + 1, sy, sx + 1, sy) >= 0);
            const int i = w->addUnit(0, type, sx, sy, sx, sy);
            Unit& u = w->sides()[0].units[i];
            u.selected = true;
            CHECK(w->smartOrder(0, 3 * 32 + 16, 10 * 32 + 16) == SmartOrder::Move);
            runUntilIdle(*w, 0, i, 1200);
            CHECK(u.blockFromX == (open ? 3 : sx) && u.blockFromY == (open ? 10 : sy));
            CHECK(vehicleCellCount(*w) == 1);
        }
    }
}

// A harvester on a refinery dock in a pocket of buildings whose only straight way out is the cell
// the next harvester waits on to dock (owner report 2026-11-25, SAVE3.SAV / load row "4.", E5V1:
// three Ordos harvesters by two adjacent refineries stood for good). The boxed-in one is the
// yielder by the tie-break but has no cell to pull over to; the waiting one now pulls over itself.
void testModernDockPocket() {
    EcoFixture fx;
    auto w = fx.world(32, 32);
    w->setModernMovement(true);
    Side& s = w->sides()[0];
    const int ri = w->addBuilding(0, kRefin, 6, 6, true, true);
    CHECK(ri >= 0);
    w->cell(9, 6).flags = cell_flags::kBuilding;  // a neighbour's walls: the dock (8,7) opens east only
    w->cell(9, 8).flags = cell_flags::kBuilding;
    for (int x = 6; x <= 8; ++x) w->cell(x, 8).flags = cell_flags::kBuilding;
    for (int y = 19; y <= 23; ++y)
        for (int x = 19; x <= 23; ++x) w->cell(x, y).flags |= 0x200000;
    const int a = w->addUnit(0, kHarv, 8, 7, 8, 7);    // on the dock, off to the field (the higher index: the yielder)
    const int b = w->addUnit(0, kHarv, 9, 7, 9, 7);    // waiting to dock
    // Parked tanks round the waiting one: no cell to pull over to when it first tries (stall 48);
    // the one east of it leaves later (as other traffic did in the save).
    int parked[3];
    for (int k = 0; k < 3; ++k) parked[k] = w->addUnit(0, kTank, 10, 6 + k, 10, 6 + k);
    w->orderMove(0, a, 21, 21);
    Unit& ub = s.units[b];
    ub.selected = true;
    w->tick();
    CHECK(w->orderRetreatSelected(0));
    const Unit& ua = s.units[a];
    bool aField = false, bDocked = false;
    int t = 0;
    for (t = 1; t <= 3000 && !(aField && bDocked); ++t) {
        if (t == 150) w->orderMove(0, parked[1], 14, 2);
        w->tick();
        CHECK(vehicleCellCount(*w) == 5);
        aField = aField || ua.state == UnitState::Harvesting;
        bDocked = bDocked || ub.state == UnitState::EnteringRefinery || ub.state == UnitState::LeavingRefinery;
        if (std::getenv("D2K_MODERN_DEBUG") && t % 10 == 0)
            std::printf("t=%d A %d,%d st%d stall%d fl%d T%d,%d | B %d,%d st%d stall%d fl%d T%d,%d\n", t, ua.blockFromX, ua.blockFromY,
                        int(ua.state), ua.mm.stall, ua.mm.flags, ua.targetX, ua.targetY, ub.blockFromX, ub.blockFromY, int(ub.state),
                        ub.mm.stall, ub.mm.flags, ub.targetX, ub.targetY);
    }
    std::printf("modern: dock pocket: harvester out to the field %s, the next one docked %s (%d ticks)\n", aField ? "yes" : "NO",
                bDocked ? "yes" : "NO", t);
    CHECK(aField && bDocked);
}

void testModernParkedConvoy() {
    Fixture fx;
    for (bool stopAtBay : {false, true}) {
        auto w = fx.world(24, 12);
        w->setModernMovement(true);
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 24; ++x)
                if (y != 6 && !(x == 10 && y == 5)) w->cell(x, y).flags |= cell_flags::kBuilding;
        const int guard = w->addUnit(0, kTrike, 10, 6, 10, 6);
        Unit& car = w->sides()[0].units[guard];
        car.selected = true;
        CHECK(w->orderGuardSelected(0));
        int tanks[3];
        for (int i = 0; i < 3; ++i) {
            tanks[i] = w->addUnit(0, kTank, 8 - 2 * i, 6, 8 - 2 * i, 6);
            w->orderMove(0, tanks[i], 20 - 2 * i, 6);
        }
        bool usedBay = false, returnedEarly = false;
        std::unique_ptr<World> resumed;
        for (int tick = 0; tick < 1400; ++tick) {
            w->tick();
            if (resumed) resumed->tick();
            if (!usedBay && car.blockFromY == 5 && car.mm.speed == 0) {
                usedBay = true;
                if (stopAtBay) w->orderStop(0, guard);
                else {
                    resumed = fx.world(24, 12);
                    loadWorldState(*resumed, saveWorldState(*w));
                }
            }
            if (usedBay && car.blockFromY == 6 && w->sides()[0].units[tanks[2]].blockFromX <= 10)
                returnedEarly = true;
        }
        CHECK(usedBay && !returnedEarly);
        for (int i = 0; i < 3; ++i) CHECK(w->sides()[0].units[tanks[i]].blockFromX == 20 - 2 * i);
        CHECK(car.blockFromX == 10 && car.blockFromY == (stopAtBay ? 5 : 6));
        if (!stopAtBay) CHECK(car.state == UnitState::Guarding);
        if (resumed) CHECK(worldSyncHash(*resumed) == worldSyncHash(*w));
    }

    // Regression: if the original post becomes permanently blocked (by a building or another
    // parked unit), the vehicle must give up returning and restore Guarding at the bay instead of
    // staying stuck in Moving forever.
    for (bool blockWithBuilding : {true, false}) {
        auto w = fx.world(24, 12);
        w->setModernMovement(true);
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 24; ++x)
                if (y != 6 && !(x == 10 && y == 5)) w->cell(x, y).flags |= cell_flags::kBuilding;
        const int guard = w->addUnit(0, kTrike, 10, 6, 10, 6);
        Unit& car = w->sides()[0].units[guard];
        car.selected = true;
        CHECK(w->orderGuardSelected(0));
        const int tank = w->addUnit(0, kTank, 8, 6, 8, 6);
        w->orderMove(0, tank, 20, 6);
        bool blockedPost = false;
        int settleTick = -1;
        for (int tick = 0; tick < 800; ++tick) {
            w->tick();
            if (!blockedPost && car.blockFromY == 5 && car.mm.speed == 0 &&
                w->sides()[0].units[tank].blockFromX >= 14) {
                blockedPost = true;
                if (blockWithBuilding) {
                    w->cell(10, 6).flags |= cell_flags::kBuilding;
                } else {
                    w->addUnit(0, kTrike, 10, 6, 10, 6);
                }
            }
            if (blockedPost && settleTick < 0 && car.state == UnitState::Guarding) settleTick = tick;
        }
        CHECK(blockedPost);
        CHECK(settleTick >= 0);
        CHECK(car.state == UnitState::Guarding);
        CHECK(!(car.mm.flags & ModernMotion::kReturnToPost));
        CHECK(car.blockFromX == 10 && car.blockFromY == 5);
        CHECK(car.rememberX == 10 && car.rememberY == 5);
    }

    // Regression: while waiting in the bay with the post occupied, the vehicle still auto-targets
    // enemies that enter range (mm.stall remains non-zero).
    {
        auto w = fx.world(24, 12);
        w->setModernMovement(true);
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 24; ++x)
                if (y != 6 && !(x == 10 && y == 5) && !(x == 10 && y == 3))
                    w->cell(x, y).flags |= cell_flags::kBuilding;
        const int guard = w->addUnit(0, kTrike, 10, 6, 10, 6);
        Unit& car = w->sides()[0].units[guard];
        car.selected = true;
        CHECK(w->orderGuardSelected(0));
        const int tank = w->addUnit(0, kTank, 8, 6, 8, 6);
        w->orderMove(0, tank, 20, 6);
        bool spawnedEnemy = false, firedAtEnemy = false;
        int enemyIdx = -1;
        std::int32_t enemyStartHp = 0;
        for (int tick = 0; tick < 500; ++tick) {
            w->tick();
            if (!spawnedEnemy && car.blockFromY == 5 && car.mm.speed == 0 &&
                w->sides()[0].units[tank].blockFromX >= 12) {
                spawnedEnemy = true;
                w->addUnit(0, kTrike, 10, 6, 10, 6);  // keep post occupied
                enemyIdx = w->addUnit(1, kTrike, 10, 3, 10, 3);  // enemy within weapon range
                enemyStartHp = w->sides()[1].units[enemyIdx].health;
            }
            if (spawnedEnemy &&
                (car.enemyIndex == enemyIdx || w->sides()[1].units[enemyIdx].health < enemyStartHp)) {
                firedAtEnemy = true;
                break;
            }
        }
        CHECK(spawnedEnemy && firedAtEnemy);
    }
}

// Owner report 2026-11-25 (item 4): "units walking through a base keep going towards the unit in
// their way instead of trying another path". A line of busy tanks (firing at a tile, so nobody asks
// them to move) across the way with a gap 5 tiles off the straight line: the tank should plan through
// the gap (the original's GetNextSquare takes a FindPath route round standing units right away)
// instead of driving into the line and waiting there.
void testModernRoundStandingUnits() {
    CombatFixture f;
    auto w = f.world(32, 18);
    w->setModernMovement(true);
    for (int y = 1; y <= 16; ++y) {
        if (y == 13) continue;  // the gap, 5 tiles off the straight line
        const int b = w->addUnit(0, kTank, 14, y, 14, y);
        w->orderAttackTile(0, b, 16, y);  // busy: standing and firing
    }
    const int i = w->addUnit(0, kTank, 3, 8, 3, 8);
    w->tick();
    w->orderMove(0, i, 26, 8);
    const Unit& u = w->sides()[0].units[i];
    int stalled = 0, t = 0;
    for (t = 1; t <= 1500; ++t) {
        w->tick();
        stalled += u.mm.speed == 0 && u.state == UnitState::Moving;
        if (std::getenv("D2K_MODERN_DEBUG") && t % 20 == 0)
            std::printf("busy t=%d %d,%d st%d sp%d wp%d/%d stall%d\n", t, u.blockFromX, u.blockFromY, int(u.state), u.mm.speed >> 12,
                        u.mm.wpIndex, u.mm.wpCount, u.mm.stall);
        if (u.state == UnitState::Idle && u.blockFromX == 26) break;
    }
    std::printf("modern: round a line of busy tanks through a gap: %s after %d ticks, %d ticks standing\n",
                u.blockFromX == 26 ? "arrived" : "NOT arrived", t, stalled);
    CHECK(u.blockFromX == 26 && u.blockFromY == 8);
    CHECK(stalled < 15 && t < 450);  // no waiting at the line (before: 495 ticks, 30 standing)
}

// Owner report 2026-11-25 (item 5): "when units attack in a group they go like a snake (single
// file)". Eight tanks in a 4 x 2 block attack one standing target 18 tiles east (range 4 tiles).
// Measures the ticks until 4 / 8 of them have fired and the spread of the firing line
// (perpendicular to the approach) once all of them fired. Original and Modern movement.
struct GroupAttackResult {
    int first = -1, half = -1, all = -1;
    int spreadY = 0;
    std::vector<std::vector<std::pair<int, int>>> frames;  // positions every 20 ticks (px)
};
GroupAttackResult runGroupAttack(bool modern, bool building, int limit = 1500) {
    CombatFixture f;
    f.templates->bin.units[kDummy].hitPoints = 1000000;
    f.templates->bin.buildings[kTurret].hitPoints = 1000000;
    f.templates->bin.buildings[kTurret].primaryWeapon = -1;  // a target that does not shoot back
    auto w = f.world(40, 28);
    w->setModernMovement(modern);
    std::vector<int> ids;
    for (int k = 0; k < 8; ++k) ids.push_back(w->addUnit(0, kTank, 3 + k % 4, 13 + k / 4, 3 + k % 4, 13 + k / 4));
    int target = -1;
    if (building) target = w->addBuilding(1, kTurret, 24, 14, true, true);
    else target = w->addUnit(1, kDummy, 24, 14, 24, 14);
    for (int id : ids) {
        if (building) w->orderAttackBuilding(0, id, 1, target);
        else w->orderAttackUnit(0, id, 1, target);
    }
    GroupAttackResult r;
    std::vector<int> fired(ids.size(), -1);
    for (int t = 1; t <= limit && r.all < 0; ++t) {
        w->tick();
        int n = 0;
        for (std::size_t k = 0; k < ids.size(); ++k) {
            const Unit& u = w->sides()[0].units[ids[k]];
            if (fired[k] < 0 && u.reloadDelay == 10) fired[k] = t;  // (a shot: the long delay)
            n += fired[k] >= 0;
        }
        if (n >= 1 && r.first < 0) r.first = t;
        if (n >= 4 && r.half < 0) r.half = t;
        if (n == 8 && r.all < 0) r.all = t;
        if (std::getenv("D2K_MODERN_DEBUG") && modern && !building && t % 40 == 0) {
            std::printf("t=%d", t);
            for (int id : ids) {
                const Unit& u = w->sides()[0].units[id];
                std::printf(" [%d %d,%d st%d T%d,%d G%d,%d sp%d]", id, u.blockFromX, u.blockFromY, int(u.state), u.targetX, u.targetY,
                            u.mm.goalTileX, u.mm.goalTileY, u.mm.speed >> 12);
            }
            std::printf("\n");
        }
        if (t % 20 == 0 || r.all == t) {
            std::vector<std::pair<int, int>> fr;
            for (int id : ids) fr.push_back({w->sides()[0].units[id].posX >> 16, w->sides()[0].units[id].posY >> 16});
            r.frames.push_back(fr);
        }
    }
    int lo = 1000, hi = -1;
    for (int id : ids) {
        lo = std::min(lo, w->sides()[0].units[id].blockFromY);
        hi = std::max(hi, w->sides()[0].units[id].blockFromY);
    }
    r.spreadY = hi - lo + 1;
    return r;
}

void testModernGroupAttack() {
    for (int b = 0; b < 2; ++b) {
        const GroupAttackResult o = runGroupAttack(false, b), m = runGroupAttack(true, b);
        std::printf("group attack on a %s, 8 tanks: original first/4/8 fired at %d/%d/%d ticks, firing line %d rows; "
                    "modern %d/%d/%d, %d rows\n", b ? "building" : "unit", o.first, o.half, o.all, o.spreadY, m.first, m.half, m.all,
                    m.spreadY);
        if (const char* dir = std::getenv("D2K_GROUP_ATTACK_DUMP")) {  // positions every 20 ticks, for the frame strip tool
            for (int mode = 0; mode < 2; ++mode) {
                const GroupAttackResult& r = mode ? m : o;
                const std::string path = std::string(dir) + "/" + (mode ? "modern" : "original") + (b ? "_building" : "_unit") + ".csv";
                if (FILE* fp = std::fopen(path.c_str(), "w")) {
                    for (std::size_t i = 0; i < r.frames.size(); ++i)
                        for (std::size_t k = 0; k < r.frames[i].size(); ++k)
                            std::fprintf(fp, "%zu,%zu,%d,%d\n", i, k, r.frames[i][k].first, r.frames[i][k].second);
                    std::fclose(fp);
                }
            }
        }
        CHECK(o.all > 0 && m.all > 0);
    }
}

// Attack while moving: a tank chases a vehicle behind a wall; on the way round the wall its
// turret tracks the target while the hull drives elsewhere, it stops to fire whenever the target
// is in range (the original fires only standing), and follows the target when it moves on.
void testModernAttackWhileMoving() {
    CombatFixture f;
    auto w = f.world(32, 32);
    w->setModernMovement(true);
    for (int y = 6; y < 32; ++y) w->cell(9, y).flags = 0;  // a wall: the way round it is to the north
    const int a = w->addUnit(0, kTank, 3, 22, 3, 22);
    const int d = w->addUnit(1, kDummy, 16, 24, 16, 24);
    w->orderMove(1, d, 17, 12);
    w->orderAttackUnit(0, a, 1, d);
    const Unit& au = w->sides()[0].units[a];
    const Unit& du = w->sides()[1].units[d];
    int shots = 0, apart = 0, movingShots = 0;
    for (int t = 1; t <= 600 && du.state != UnitState::Dead; ++t) {
        w->tick();
        if (au.reloadDelay == 10) {
            ++shots;
            movingShots += au.mm.speed != 0;
        }
        const int diff = std::abs(((au.facingTurret - au.facing) & 31) - 16);
        if (std::getenv("D2K_MODERN_DEBUG") && t % 10 == 0)
            std::printf("t=%d A %d,%d st%d ps%d sp%x f%d tf%d rl%d | D %d,%d st%d hp%d en%d\n", t, au.posX >> 16, au.posY >> 16, int(au.state),
                        au.posSteps, au.mm.speed, au.facing, au.facingTurret, au.reloadDelay, du.posX >> 16, du.posY >> 16, int(du.state),
                        du.health, au.enemyIndex);
        if (au.mm.speed > 0 && diff < 13) ++apart;  // turret >= 3 steps off the hull while driving
    }
    std::printf("modern: attack while moving: %d shots (%d while rolling), turret off the hull for %d ticks, target %s\n", shots,
                movingShots, apart, du.state == UnitState::Dead ? "destroyed" : "alive");
    CHECK(shots >= 3);
    CHECK(movingShots == 0);  // fires only standing, as the original
    CHECK(apart > 5);
    CHECK(du.state == UnitState::Dead || du.health < 400);
}

// Owner report 2026-11-25 ("many units move very slowly towards empty space, e.g. a quad trying to
// attack me ... like a guarding mode"): a guarding vehicle that spots an enemy within its guard
// radius but out of weapon range drives up to it. Modern used to crawl (target flip-flop guard post
// <-> enemy every tick: ~0.2 px/tick, 0.375 px/tick reached then braked) because a modern vehicle
// has posSteps 1 for its whole drive. Measures the ticks to the first shot and the average speed of
// the approach in both rules.
int runGuardChase(bool modern, int dist, double* avgSpeed) {
    CombatFixture f;
    f.templates->bin.units[kDummy].hitPoints = 1000000;
    auto w = f.world(32, 20);
    w->setModernMovement(modern);
    const int g = w->addUnit(0, kTank, 5, 10, 5, 10);
    w->addUnit(1, kDummy, 5 + dist, 10, 5 + dist, 10);
    w->sides()[0].units[g].selected = true;
    w->orderGuardSelected(0);
    const Unit& u = w->sides()[0].units[g];
    const std::int32_t x0 = u.posX;
    int firstShot = -1, moveTicks = 0;
    for (int t = 1; t <= 600 && firstShot < 0; ++t) {
        const std::int32_t before = u.posX;
        w->tick();
        moveTicks += u.posX != x0 || before != u.posX;
        if (u.reloadDelay == 10) firstShot = t;
    }
    if (avgSpeed) *avgSpeed = moveTicks ? double(u.posX - x0) / 65536.0 / moveTicks : 0.0;
    return firstShot;
}

void testModernGuardChase() {
    double so = 0, sm = 0;
    const int o = runGuardChase(false, 6, &so), m = runGuardChase(true, 6, &sm);
    std::printf("guard chase (enemy 6 tiles from the post, range 4): original first shot at %d ticks (%.2f px/tick), "
                "modern %d (%.2f px/tick; template %.2f)\n", o, so, m, sm, 0x20000 / 65536.0);
    CHECK(o > 0 && m > 0);
    CHECK(m <= o + 20);   // (before the fix: modern never got in range within 600 ticks / crawled)
    CHECK(sm > 1.0);
}

// Owner report 2026-11-25 (B): "when you select a few units and order them to go somewhere, they
// follow each other like a snake, even fast units". 8 mixed vehicles (3 tanks 2 px/tick, 3 trikes
// 6 px/tick, 2 slow dummies 2 px/tick) in a 4 x 2 block plus 4 infantry, one move order 24 tiles
// east across open ground. Measures the arrival ticks (first / last vehicle), the vehicle-ticks spent
// standing short of the goal (blocked), and the lateral spread (rows) of the vehicles half-way.
struct GroupMoveResult {
    int firstArrive = -1, lastArrive = -1, blocked = 0, midRows = 0, endRows = 0, endCols = 0;
    std::vector<std::vector<std::pair<int, int>>> frames;  // every 10 ticks (px), vehicles then infantry
};
// layout 0: a 4 x 2 block; 1: a single file along the way (as when leaving a base, the usual case).
GroupMoveResult runGroupMove(bool modern, int layout = 0) {
    CombatFixture f;
    auto w = f.world(40, 22);
    w->setModernMovement(modern);
    std::vector<int> veh, inf;
    const int types[8] = {kTank, kTrike, kDummy, kTank, kTrike, kTank, kDummy, kTrike};
    for (int k = 0; k < 8; ++k) {
        const int x = layout ? 3 + k : 3 + k % 4, y = layout ? 10 : 9 + k / 4;
        veh.push_back(w->addUnit(0, types[k], x, y, x, y));
    }
    for (int k = 0; k < 4; ++k) inf.push_back(w->addUnit(0, kInfantry, 2, 8 + k, 2, 8 + k));
    w->tick();
    for (int id : veh) w->orderMove(0, id, 28, 10);
    for (int id : inf) w->orderMove(0, id, 28, 10);
    GroupMoveResult r;
    std::vector<int> arrived(veh.size(), -1);
    for (int t = 1; t <= 1500; ++t) {
        w->tick();
        int lo = 1000, hi = -1, done = 0;
        for (std::size_t k = 0; k < veh.size(); ++k) {
            const Unit& u = w->sides()[0].units[veh[k]];
            if (arrived[k] < 0 && u.state == UnitState::Idle) arrived[k] = t;
            done += arrived[k] >= 0;
            if (u.state == UnitState::Moving && u.posSteps == 0 && u.mm.speed == 0 && t > 20) ++r.blocked;
            if (modern ? (u.state == UnitState::Moving && u.mm.speed == 0 && t > 20) : false) {}
            lo = std::min(lo, u.blockFromY);
            hi = std::max(hi, u.blockFromY);
        }
        if (!modern) {  // original: standing = no step in progress and not arrived
            r.blocked += 0;
        }
        if (t == 120) r.midRows = hi - lo + 1;
        if (done >= 1 && r.firstArrive < 0) r.firstArrive = t;
        if (t % 10 == 0) {
            std::vector<std::pair<int, int>> fr;
            for (int id : veh) fr.push_back({w->sides()[0].units[id].posX >> 16, w->sides()[0].units[id].posY >> 16});
            for (int id : inf) fr.push_back({w->sides()[0].units[id].posX >> 16, w->sides()[0].units[id].posY >> 16});
            r.frames.push_back(fr);
        }
        if (done == int(veh.size())) {
            r.lastArrive = t;
            r.endRows = hi - lo + 1;
            int cl = 1000, ch = -1;
            for (int id : veh) cl = std::min(cl, w->sides()[0].units[id].blockFromX), ch = std::max(ch, w->sides()[0].units[id].blockFromX);
            r.endCols = ch - cl + 1;
            break;
        }
    }
    return r;
}

void testModernGroupMove() {
  for (int layout = 0; layout < 2; ++layout) {
    const GroupMoveResult o = runGroupMove(false, layout), m = runGroupMove(true, layout);
    std::printf("group move (%s), 8 mixed vehicles + 4 infantry, 24 tiles: original first/last arrival %d/%d ticks, %d rows half-way, "
                "end %dx%d tiles; modern %d/%d, %d rows half-way, end %dx%d, %d vehicle-ticks blocked\n",
                layout ? "from a single file" : "from a block", o.firstArrive, o.lastArrive, o.midRows, o.endCols, o.endRows, m.firstArrive, m.lastArrive, m.midRows, m.endCols,
                m.endRows, m.blocked);
    if (const char* dir = std::getenv("D2K_GROUP_MOVE_DUMP")) {
        for (int mode = 0; mode < 2; ++mode) {
            const GroupMoveResult& r = mode ? m : o;
            const std::string path = std::string(dir) + "/" + (mode ? "modern" : "original") + (layout ? "_file" : "_block") + ".csv";
            if (FILE* fp = std::fopen(path.c_str(), "w")) {
                for (std::size_t i = 0; i < r.frames.size(); ++i)
                    for (std::size_t k = 0; k < r.frames[i].size(); ++k)
                        std::fprintf(fp, "%zu,%zu,%d,%d\n", i, k, r.frames[i][k].first, r.frames[i][k].second);
                std::fclose(fp);
            }
        }
    }
    CHECK(o.lastArrive > 0 && m.lastArrive > 0);
  }
}

// Save / load in the middle of a Modern group move: identical continuation; the state hash
// covers the modern state; two runs give the same hash.
void testModernSaveRoundTrip() {
    Fixture f;
    auto make = [&f]() {
        auto w = f.world(40, 24);
        w->setModernMovement(true);
        for (int y = 0; y < 24; ++y)
            if (y != 11 && y != 12) w->cell(20, y).flags = 0;
        for (int k = 0; k < 10; ++k) w->addUnit(0, kTank, 4 + (k % 5) * 2, 6 + (k / 5) * 3, 4 + (k % 5) * 2, 6 + (k / 5) * 3);
        w->addUnit(0, kTrike, 10, 20, 10, 20);
        return w;
    };
    auto script = [](World& w, std::uint32_t step) {
        if (step == 0 || step == 300) {
            const int tx = step == 0 ? 31 : 6, ty = step == 0 ? 16 : 4;
            for (int i = w.sides()[0].firstUnit; i != -1; i = w.sides()[0].nextObject(i)) w.orderMove(0, i, tx, ty);
        }
        if (step == 120) w.orderMove(0, 989, 35, 2);  // the trike
    };
    const RoundTripReport r = saveRoundTrip(make, 140, 600, script, 20);  // saved mid-move
    if (!r.ok) std::printf("modern save round trip: %s\n", r.error.c_str());
    CHECK(r.ok);
    // Determinism: a second run from scratch reaches the same state.
    auto w1 = make(), w2 = make();
    for (std::uint32_t k = 0; k < 500; ++k) {
        script(*w1, k);
        script(*w2, k);
        w1->tick();
        w2->tick();
    }
    CHECK(worldStateHash(*w1) == worldStateHash(*w2));
    // The hash sees the modern state (speed / heading of a moving tank).
    const std::uint64_t h = worldStateHash(*w1);
    w1->sides()[0].units[999].mm.speed ^= 1;
    CHECK(worldStateHash(*w1) != h);
    // Original games save without the modern tail (and so hash as before).
    auto o = f.world(16, 16);
    o->addUnit(0, kTank, 2, 2, 2, 2);
    const auto bytes = saveWorldState(*o);
    o->setModernMovement(true);
    CHECK(saveWorldState(*o).size() > bytes.size());
    o->setModernMovement(false);
    CHECK(saveWorldState(*o) == bytes);
}

// Data-backed Modern soak: campaign missions with their computer players and every armed ground
// unit sent at the nearest enemy; occupancy stays consistent (no phantom / missing vehicle
// cells, never two vehicles on one cell), object lists intact, and a save round trip.
void testModernSoak() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    struct Case { const char* name; int player; int ticks; };
    for (const Case c : {Case{"A4V1", 0, 8000}, Case{"H5V1", 1, 8000}, Case{"O6V1", 2, 8000}, Case{"A8V1", 0, 6000}}) {
        const std::string mapPath = formats::findFileNoCase(data + "/Missions", std::string(c.name) + ".MAP");
        const std::string misPath = formats::findFileNoCase(data + "/maps", std::string("_") + c.name + ".MIS");
        if (mapPath.empty() || misPath.empty()) continue;
        const auto map = formats::loadMap(mapPath);
        const auto mis = formats::loadMis(misPath);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
        auto make = [&]() {
            auto w = std::make_unique<World>(map, mis, tileAtr, tileData, rules, c.player);
            w->setModernMovement(true);
            return w;
        };
        auto w = make();
        auto attackAll = [&](World& wd) {
            for (int sd = 0; sd < kMaxSides; ++sd) {
                Side& S = wd.sides()[sd];
                for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
                    const Unit& u = S.units[i];
                    if (wd.unitTemplate(u).primaryWeapon < 0 || (u.flags & 0x40) || wd.unitTemplate(u).specialBehavior != 0) continue;
                    int best = 1 << 30, bs = -1, bi = -1;
                    for (int es = 0; es < kMaxSides; ++es) {
                        if (wd.diplomacy(sd, es) != 1) continue;
                        const Side& E = wd.sides()[es];
                        for (int j = E.firstUnit; j != -1; j = E.nextObject(j)) {
                            const Unit& e = E.units[j];
                            const int beh = wd.unitTemplate(e).specialBehavior;
                            if ((e.flags & 0x400140) || beh == 5 || beh == 2 || beh == 8) continue;
                            const int d = std::abs(e.blockFromX - u.blockFromX) + std::abs(e.blockFromY - u.blockFromY);
                            if (d < best) { best = d; bs = es; bi = j; }
                        }
                    }
                    if (bs >= 0) wd.orderAttackUnit(sd, i, bs, bi);
                }
            }
        };
        attackAll(*w);
        int maxPhantom = 0, missing = 0, shared = 0, moved = 0;
        bool listsOk = true;
        std::vector<int> seen(static_cast<std::size_t>(w->width()) * w->height());
        for (int k = 0; k < c.ticks; ++k) {
            if (k == 3000) attackAll(*w);
            w->tick();
            if (k % 10 != 0) continue;
            std::fill(seen.begin(), seen.end(), 0);
            for (int sd = 0; sd < kMaxSides; ++sd) {
                const Side& S = w->sides()[sd];
                for (int i = S.firstUnit; i != -1; i = S.nextObject(i)) {
                    const Unit& u = S.units[i];
                    listsOk = listsOk && u.alive && S.links[i].kind == SlotKind::Unit;
                    if (!w->isModernVehicle(u) || (u.flags & 0x400140) || u.state == UnitState::Dead) continue;
                    moved += u.mm.speed != 0;
                    const std::uint32_t f = w->cell(u.blockFromX, u.blockFromY).flags;
                    if (!(f & cell_flags::kVehicle) || static_cast<int>(f & 7) != sd) ++missing;
                    if (++seen[static_cast<std::size_t>(u.blockFromY) * w->width() + u.blockFromX] > 1) ++shared;
                }
            }
            maxPhantom = std::max(maxPhantom, phantomVehicleCells(*w));
        }
        std::printf("modern soak %s (%d ticks): phantom %d, missing %d, shared %d, vehicle-samples moving %d\n", c.name, c.ticks,
                    maxPhantom, missing, shared, moved);
        CHECK(listsOk);
        CHECK(maxPhantom == 0);
        CHECK(missing == 0);
        CHECK(shared == 0);
        // Save / load mid-battle.
        const int player = c.player;
        const RoundTripReport r = saveRoundTrip(make, 1500, 1500, [player](World& wd, std::uint32_t step) { scriptedOrders(wd, player, step); });
        if (!r.ok) std::printf("modern soak %s save round trip: %s\n", c.name, r.error.c_str());
        CHECK(r.ok);
    }
#endif
}

void testSmoothDrive() {
    Fixture f, f2;
    auto w = f.world(20, 20), w2 = f2.world(20, 20);
    const int i = w->addUnit(0, kTank, 2, 2, 2, 2), i2 = w2->addUnit(0, kTank, 2, 2, 2, 2);
    w->orderMove(0, i, 12, 7);  // Bresenham: diagonal and straight steps (45 degree corners)
    w2->orderMove(0, i2, 12, 7);
    d2k::render::MotionInterpolator mi;
    d2k::render::SmoothDrive drive;
    const Unit& u = w->sides()[0].units[i];
    float maxOff = 0, maxTurn = 0, lastF = -1;
    bool curved = false;
    for (int t = 1; t <= 260; ++t) {
        mi.beforeTick(*w);
        const std::int32_t px = u.posX, py = u.posY;
        w->tick();
        w2->tick();
        for (int k = 1; k <= 3; ++k) {
            const float a = float(k) / 3;
            const float ix = (float(px) + float(u.posX - px) * a) / 65536.0f, iy = (float(py) + float(u.posY - py) * a) / 65536.0f;
            const std::int32_t sx = u.posX, sy = u.posY;
            drive.beginFrame(double(w->gameTicks()) + a, a, 1.0f / 60);
            mi.apply(*w, a, -1, &drive);
            const float dx = float(u.posX) / 65536.0f - ix, dy = float(u.posY) / 65536.0f - iy;
            maxOff = std::max(maxOff, std::hypot(dx, dy));
            // Off both the horizontal and the diagonal leg through the interpolated point = on a curve.
            if (std::hypot(dx, dy) > 1.0f) curved = true;
            if (const auto* o = drive.out(0, i)) {
                if (lastF >= 0) {
                    float d = std::fmod(o->facing - lastF + 48.0f, 32.0f) - 16.0f;
                    maxTurn = std::max(maxTurn, std::abs(d));
                }
                lastF = o->facing;
            }
            mi.restore(*w);
            CHECK(u.posX == sx && u.posY == sy);
        }
    }
    CHECK(u.blockFromX == 12 && u.blockFromY == 7);
    CHECK(maxOff <= 8.01f);
    CHECK(curved);
    CHECK(maxTurn < 1.0f);  // < 11 degrees per frame
    const Unit& u2 = w2->sides()[0].units[i2];
    CHECK(u.posX == u2.posX && u.posY == u2.posY && u.facing == u2.facing && w->gameTicks() == w2->gameTicks());
    CHECK(std::abs(d2k::render::SmoothDrive::facingOf(1, 0) - 8) < 1e-4f);
    CHECK(std::abs(d2k::render::SmoothDrive::facingOf(0, 1) - 16) < 1e-4f);
}

// Model textures (render3d/model_texture.*, docs/memory.md): mip chains, BC1 / BC3 / BC5 blocks that decode
// close to their source, exact 0 / 255 alpha (cut-out / opaque), levels dropped by texel density.
void testModelTextures() {
    using namespace d2k::render3d;
    // A gradient block over 150 steps: 4 palette colours along it, so up to ~1/6 of the range off.
    std::uint32_t px[16], out[16];
    for (int i = 0; i < 16; ++i) px[i] = std::uint32_t(40 + i * 10) | (std::uint32_t(200 - i * 8) << 8) | (std::uint32_t(90) << 16) | 0xFF000000u;
    std::uint8_t blk[8];
    encodeBc1(px, blk);
    decodeBc1(blk, out);
    int worst = 0;
    for (int i = 0; i < 16; ++i)
        for (int k = 0; k < 24; k += 8) worst = std::max(worst, std::abs(int((px[i] >> k) & 0xFF) - int((out[i] >> k) & 0xFF)));
    CHECK(worst <= 30);
    // A flat block: exact (565 representable).
    for (auto& p : px) p = 0xFF000000u | (0x84u << 16) | (0x82u << 8) | 0x84u;
    encodeBc1(px, blk);
    decodeBc1(blk, out);
    CHECK((out[5] & 0xFFFFFFu) == (px[5] & 0xFFFFFFu));
    // BC4: cut-out 0, opaque 255 and emission values in one block keep 0 and 255 exactly.
    std::uint8_t a[16] = {0, 0, 255, 255, 255, 200, 180, 128, 0, 255, 255, 255, 140, 255, 0, 255}, ad[16];
    encodeBc4(a, blk);
    decodeBc4(blk, ad);
    bool exact = true;
    int aw = 0;
    for (int i = 0; i < 16; ++i) {
        if ((a[i] == 0 || a[i] == 255) && ad[i] != a[i]) exact = false;
        aw = std::max(aw, std::abs(int(a[i]) - int(ad[i])));
    }
    CHECK(exact);
    CHECK(aw <= 10);
    // A 64 x 64 texture: chain down to 4 x 4 for BC (5 levels), to 1 x 1 for RGBA8 (7), sizes add up.
    std::vector<std::uint32_t> img(64 * 64);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) img[std::size_t(y * 64 + x)] = std::uint32_t(x * 4) | (std::uint32_t(y * 4) << 8) | 0xFF000000u;
    TexCaps bc;
    bc.bc = true;
    const PreparedTexture t1 = prepareTexture(img, 64, 64, TexKind::Color, 0, bc);
    CHECK(t1.format == TexFormat::BC1 && t1.levels == 5 && t1.bytes() == std::size_t(8 * (256 + 64 + 16 + 4 + 1)));
    const PreparedTexture t2 = prepareTexture(img, 64, 64, TexKind::Color, 0, TexCaps{});
    CHECK(t2.format == TexFormat::RGBA8 && t2.levels == 7 && t2.levelOffset(1) == 64 * 64 * 4);
    // Level 1 is the 2 x 2 box filter of level 0.
    std::uint32_t l1;
    std::memcpy(&l1, t2.data.data() + t2.levelOffset(1), 4);
    CHECK((l1 & 0xFF) == 2 && ((l1 >> 8) & 0xFF) == 2);
    img[0] = 0x7F000000u;  // one non-opaque texel: BC3
    CHECK(prepareTexture(img, 64, 64, TexKind::Color, 0, bc).format == TexFormat::BC3);
    CHECK(prepareTexture(img, 64, 64, TexKind::Normal, 0, bc).format == TexFormat::BC5);
    // Texel density: a 1024 map at 64 texels per world px drops to 256 (16 per px), never below 256.
    std::vector<std::uint32_t> big(1024 * 1024, 0xFF808080u);
    CHECK(prepareTexture(big, 1024, 1024, TexKind::Color, 64.0f, TexCaps{}).w == 256);
    CHECK(prepareTexture(big, 1024, 1024, TexKind::Color, 1000.0f, TexCaps{}).w == 256);
    CHECK(prepareTexture(big, 1024, 1024, TexKind::Color, 20.0f, TexCaps{}).w == 1024);
}

// Scroll wheel vs trackpad (render/scroll_input.hpp): the Auto classifier.
void testScrollClassifier() {
    using d2k::render::ScrollClassifier;
    using d2k::render::ScrollKind;
    {  // a mouse wheel: whole notches, far apart, stays a mouse
        ScrollClassifier c;
        double t = 0;
        for (int i = 0; i < 6; ++i) CHECK(c.wheel(0, (i & 1) ? -1.0f : 1.0f, t += 0.2) == ScrollKind::Mouse);
        CHECK(c.wheel(0, 3.0f, t += 0.01) == ScrollKind::Mouse);  // a fast spin
    }
    {  // a trackpad: fractional deltas flip it at once, and it stays through whole-number samples in the stream
        ScrollClassifier c;
        CHECK(c.wheel(0.0f, 0.3f, 1.0) == ScrollKind::Trackpad);
        double t = 1.0;
        for (int i = 0; i < 20; ++i) CHECK(c.wheel(0.0f, (i % 4 == 0) ? 1.0f : 0.4f, t += 0.008) == ScrollKind::Trackpad);
        CHECK(c.wheel(0.0f, 1.0f, t += 0.3) == ScrollKind::Trackpad);  // one lone whole event does not flip it
    }
    {  // a horizontal component alone is only weak evidence: it takes two of them
        ScrollClassifier c;
        CHECK(c.wheel(1.0f, 0.0f, 0.0) == ScrollKind::Mouse);
        CHECK(c.wheel(1.0f, 0.0f, 0.01) == ScrollKind::Trackpad);
    }
    {  // trackpad then a mouse: needs a few separate whole notches, not one
        ScrollClassifier c;
        c.wheel(0.0f, 0.25f, 0.0);
        c.wheel(0.0f, 0.25f, 0.01);
        CHECK(c.kind() == ScrollKind::Trackpad);
        CHECK(c.wheel(0.0f, 1.0f, 1.0) == ScrollKind::Trackpad);
        CHECK(c.wheel(0.0f, 1.0f, 1.3) == ScrollKind::Trackpad);
        CHECK(c.wheel(0.0f, -1.0f, 1.6) == ScrollKind::Mouse);
    }
    {  // pinch is always a trackpad, and counts as strong evidence
        ScrollClassifier c;
        CHECK(c.pinch(0.0) == ScrollKind::Trackpad);
        CHECK(c.wheel(0.0f, 1.0f, 0.5) == ScrollKind::Trackpad);
    }
}

void testPanSlide() {
    using namespace d2k::render;
    const float kPi = 3.14159265f;
    const PanRange R{100, 900};
    const float speed = 10.0f;
    // Bottom edge (y at its max), "right" turned by the yaw: the move along the edge keeps the asked speed at
    // 0 / 30 / 45 degrees; without keepSpeed only the projection is left.
    for (float deg : {0.0f, 30.0f, 45.0f}) {
        const float a = deg * kPi / 180, dx = std::cos(a) * speed, dy = std::sin(a) * speed;
        float ox, oy;
        slidePan(dx, dy, 500, 900, R, R, true, ox, oy);
        CHECK(std::abs(ox - speed) < 0.01f && std::abs(oy) < 0.001f);
        slidePan(dx, dy, 500, 900, R, R, false, ox, oy);
        CHECK(std::abs(ox - dx) < 0.001f && oy == 0.0f);
    }
    {  // left edge, moving up at yaw 30: slides along y at full speed
        const float a = 30 * kPi / 180;
        float ox, oy;
        slidePan(-std::sin(a) * speed, -std::cos(a) * speed, 100, 500, R, R, true, ox, oy);
        CHECK(ox == 0.0f && std::abs(oy + speed) < 0.01f);
    }
    {  // pushing almost straight into the edge does not run sideways
        const float a = 85 * kPi / 180;
        float ox, oy;
        slidePan(std::cos(a) * speed, std::sin(a) * speed, 500, 900, R, R, true, ox, oy);
        CHECK(std::abs(ox - std::cos(a) * speed) < 0.01f && oy == 0.0f);
        slidePan(0, speed, 500, 900, R, R, true, ox, oy);
        CHECK(ox == 0.0f && oy == 0.0f);
    }
    {  // corner stays; free space unchanged; a centred (lo == hi) axis does not move
        float ox, oy;
        slidePan(7, 7, 900, 900, R, R, true, ox, oy);
        CHECK(ox == 0.0f && oy == 0.0f);
        slidePan(3, -4, 500, 500, R, R, true, ox, oy);
        CHECK(ox == 3.0f && oy == -4.0f);
        slidePan(6, 8, 500, 500, PanRange{500, 500}, R, true, ox, oy);
        CHECK(ox == 0.0f && std::abs(oy - 10.0f) < 0.01f);
    }
}

// QOL (not original, presentation only): the alert history merges repeats of one fight, keeps the
// newest first, caps its length and drops entries after kShowMs.
void testAlertLog() {
    using d2k::render::AlertLog;
    AlertLog log;
    AlertLog::Kind k{};
    CHECK(AlertLog::kindOf("UNDERATTACK", k) && k == AlertLog::Kind::BaseAttack);
    CHECK(AlertLog::kindOf("WORMATTACK", k) && k == AlertLog::Kind::Worm);
    CHECK(!AlertLog::kindOf("UNITREADY", k));
    log.add(AlertLog::Kind::BaseAttack, 1000, 1000, 100);
    log.add(AlertLog::Kind::BaseAttack, 1050, 990, 2000);  // the same fight: merged
    CHECK(log.n == 1 && log.e[0].count == 2 && log.e[0].firstMs == 100 && log.e[0].lastMs == 2000);
    log.add(AlertLog::Kind::BaseAttack, 3000, 1000, 2500);  // another place: a new entry, first
    CHECK(log.n == 2 && log.e[0].x == 3000 && log.e[1].x == 1050);
    log.add(AlertLog::Kind::BaseAttack, 1010, 1000, 3000);  // the old fight again: refreshed, moved to the front
    CHECK(log.n == 2 && log.e[0].count == 3 && log.e[1].x == 3000);
    log.add(AlertLog::Kind::Worm, 1010, 1000, 3100);  // another kind at the same place: its own entry
    CHECK(log.n == 3 && log.e[0].kind == AlertLog::Kind::Worm);
    for (int i = 0; i < 6; ++i) log.add(AlertLog::Kind::HarvesterAttack, i * 1000, 5000, 4000 + std::uint64_t(i));
    CHECK(log.n == AlertLog::kMax && log.e[0].x == 5000 && log.e[AlertLog::kMax - 1].x == 1000);
    log.add(AlertLog::Kind::HarvesterAttack, 0, 5000, 4000 + AlertLog::kMergeMs + 10);  // too late to merge
    CHECK(log.e[0].count == 1 && log.e[0].x == 0);
    CHECK(AlertLog::alpha(log.e[0], log.e[0].lastMs) == 1.0f);
    log.expire(log.e[0].lastMs + AlertLog::kShowMs + 1);
    CHECK(log.n == 0);
}

// QOL (not original): the "can't afford yet" estimate on sidebar icons.
void testAffordEta() {
    using d2k::render::affordEta;
    CHECK(affordEta(500, 800, 600).shortfall == 0);                 // affordable
    CHECK(affordEta(0, 0, 0).shortfall == 0);                       // nothing left to pay
    CHECK(affordEta(900, 300, 0).shortfall == 600 && affordEta(900, 300, 0).seconds == -1);  // no income
    CHECK(affordEta(900, 300, 600).seconds == 60);                  // 600 at 600/min: exactly 60 s
    CHECK(affordEta(901, 300, 600).seconds == 61);                  // 601: rounded up
    CHECK(affordEta(900, -50, 1200).shortfall == 900);              // negative credits count as none
}

void testCameraSmooth() {
    using d2k::render::CameraSmoother;
    {
        // The player's zoom range (0.0.4): 3D goes to 6x (the trailer's close shots), 2D stays at 4x; a saved
        // zoom from a 3D game comes back into the 2D range.
        namespace r = d2k::render;
        CHECK(r::maxZoom(true) == 6.0f && r::maxZoom(false) == 4.0f);
        CHECK(r::clampZoom(5.5f, true) == 5.5f && r::clampZoom(9.0f, true) == 6.0f);
        CHECK(r::clampZoom(5.5f, false) == 4.0f && r::clampZoom(2.0f, false) == 2.0f);
        CHECK(r::clampZoom(0.1f, false) == r::kMinZoom && r::clampZoom(0.1f, true) == r::kMinZoom3D);
    }
    // 0.5 s of held keys, then 0.5 s released, at a given frame rate: the distance covered.
    auto run = [](double hz, bool uneven) {
        CameraSmoother c;
        double x = 0, t = 0;
        int i = 0;
        while (t < 1.0 - 1e-9) {
            double dt = 1.0 / hz;
            if (uneven) dt *= (i++ % 3 == 0) ? 1.6 : 0.7;
            dt = std::min(dt, (t < 0.5 - 1e-9 ? 0.5 : 1.0) - t);  // (a frame boundary at the release)
            float dx = 0, dy = 0;
            c.scroll(t < 0.5 - 1e-9 ? 1200.0f : 0.0f, 0, float(dt), dx, dy);
            x += dx;
            t += dt;
        }
        return x;
    };
    const double x60 = run(60, false), x120 = run(120, false), x144 = run(144, false), xu = run(90, true);
    if (std::getenv("D2K_TEST_VERBOSE")) std::printf("smooth scroll: %.3f %.3f %.3f %.3f\n", x60, x120, x144, xu);
    CHECK(std::abs(x60 - x120) < 1.0 && std::abs(x60 - x144) < 1.0 && std::abs(x60 - xu) < 1.0);
    CHECK(x60 > 590 && x60 < 610);  // the ease lags in and catches up out: ~the instant 600 px
    {
        CameraSmoother c;  // the first frame does not jump to full speed
        float dx = 0, dy = 0;
        c.scroll(1200, 0, 1.0f / 120, dx, dy);
        CHECK(dx > 0 && dx < 0.5f * 1200 / 120);
        for (int k = 0; k < 120; ++k) c.scroll(0, 0, 1.0f / 120, dx, dy);
        CHECK(!c.moving());  // stopped within a second of the release
    }
    {
        CameraSmoother c;  // zoom: ends on the target, monotonic, the same after 0.3 s at 60 / 144 Hz
        auto zoomRun = [](double hz) {
            CameraSmoother z;
            z.zoomBy(1.1f * 1.1f, 1.0f, 100, 100, 0.25f, 4.0f);
            float zoom = 1.0f;
            for (double t = 0; t < 0.3; t += 1.0 / hz) {
                const float n = z.zoomStep(zoom, float(1.0 / hz));
                if (n < zoom) return -1.0f;
                zoom = n;
            }
            return z.zooming() ? -2.0f : zoom;
        };
        CHECK(zoomRun(60) == zoomRun(144) && std::abs(zoomRun(60) - 1.21f) < 1e-5f);
        c.zoomBy(10.0f, 1.0f, 0, 0, 0.25f, 4.0f);
        CHECK(c.zoomTarget() == 4.0f);  // clamped
    }
    {
        CameraSmoother c;  // a flick keeps moving; a rested drag does not
        c.dragBegin();
        for (int k = 0; k < 10; ++k) c.dragSample(10, 0, 1.0 + k / 120.0);
        c.dragRelease(1.0 + 10 / 120.0, 5000);
        CHECK(c.moving());
        float dx = 0, dy = 0;
        c.scroll(0, 0, 1.0f / 60, dx, dy);
        CHECK(dx > 0);
        c.dragBegin();
        for (int k = 0; k < 10; ++k) c.dragSample(10, 0, 2.0 + k / 120.0);
        c.dragRelease(2.0 + 10 / 120.0 + 0.2, 5000);
        CHECK(!c.moving());
    }
    {
        CameraSmoother c;  // glide: reaches the target in ~0.25-0.5 s whatever the frame rate
        float x = 0, y = 0;
        c.glideTo(400, -200);
        for (int k = 0; k < 120 && c.gliding(); ++k) c.glideStep(x, y, 1.0f / 120);
        CHECK(!c.gliding() && x == 400 && y == -200);
    }
}

// Time of day / Modern lighting (render/lighting.hpp): pure, render-only model. Classic Day must be
// the identity (the old look); the Cycle starts and ends on Day and passes through Night.
void testLighting() {
    using namespace d2k::render;
    const SceneLight id = sceneLight(TimeOfDay::Day, LightingStyle::Classic);
    CHECK(id.identity && id.lamps == 0 && id.bloom == 0 && id.sat == 1);
    const float base[3] = {-0.5417f, 0.6428f, -0.5417f};
    float out[3];
    id.sunDirection(base, out);
    CHECK(out[0] == base[0] && out[1] == base[1] && out[2] == base[2]);
    float g[3];
    id.grade(0.62f, 0.55f, 0.64f, g);
    CHECK(g[0] == 1 && g[1] == 1 && g[2] == 1);
    const SceneLight night = sceneLight(TimeOfDay::Night, LightingStyle::Modern);
    CHECK(!night.identity && night.lamps == 1 && night.bloom > 0);
    night.grade(0.62f, 0.55f, 0.8f, g);
    CHECK(g[2] > g[0] && g[0] < 0.5f);  // cool and dark
    const SceneLight dusk = sceneLight(TimeOfDay::Dusk, LightingStyle::Classic);
    CHECK(dusk.bloom == 0);  // Classic: no bloom
    dusk.sunDirection(base, out);
    CHECK(out[1] < base[1] && out[1] >= std::sin(0.349f) - 1e-4f);  // lower sun, never below 20 degrees
    const double len = cycleLength();
    const SceneLight c0 = sceneLight(TimeOfDay::Cycle, LightingStyle::Classic, 0.0);
    CHECK(c0.identity);
    const SceneLight cn = sceneLight(TimeOfDay::Cycle, LightingStyle::Modern, len * 0.7);
    CHECK(cn.lamps == 1);
    const SceneLight lite = sceneLight(TimeOfDay::Night, LightingStyle::Modern, 0, true);
    CHECK(lite.lamps == 0 && lite.bloom == 0);
    CHECK(timeOfDayFrom(timeOfDayName(TimeOfDay::Dawn)) == TimeOfDay::Dawn);
}

// The Enhanced soft shroud's darkness field (render/shroud_field.hpp): render only. Checked on
// synthetic shroud maps built the way the game builds them (reveal circles, the ring of edge
// pieces around clear cells): nothing hidden is revealed, the incremental update equals a full
// rebuild, the changed-texel rects are complete, the edge is smooth, the unit light.
namespace shroud_field_test {
using render::ShroudField;
constexpr int K = ShroudField::kTexelsPerCell;
// RevealCircle's masks (re/notes/shroud.md §3): row half-widths.
const int kHalf[8][15] = {{0}, {0, 1, 0}, {1, 2, 2, 2, 1}, {1, 2, 3, 3, 3, 2, 1}, {1, 3, 3, 4, 4, 4, 3, 3, 1},
                          {2, 3, 4, 5, 5, 5, 5, 5, 4, 3, 2}, {2, 4, 5, 5, 6, 6, 6, 6, 6, 5, 5, 4, 2},
                          {2, 4, 5, 6, 6, 7, 7, 7, 7, 7, 6, 6, 5, 4, 2}};
struct Map {
    int w, h;
    std::vector<std::uint8_t> clear, bytes;
    Map(int w_, int h_) : w(w_), h(h_), clear(std::size_t(w_ * h_), 0), bytes(std::size_t(w_ * h_), 0x11) {}
    void set(int x, int y) {
        if (x >= 0 && y >= 0 && x < w && y < h) clear[std::size_t(y * w + x)] = 1;
    }
    void reveal(int x, int y, int r) {
        for (int dy = -r; dy <= r; ++dy)
            for (int dx = -kHalf[r][dy + r]; dx <= kHalf[r][dy + r]; ++dx) set(x + dx, y + dy);
        update();
    }
    // UpdateShroudInRegion, simplified: a shrouded cell with a clear 8-neighbour is an edge piece.
    void update() {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                bool edge = false;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        edge = edge || (nx >= 0 && ny >= 0 && nx < w && ny < h && clear[std::size_t(ny * w + nx)]);
                    }
                bytes[std::size_t(y * w + x)] = clear[std::size_t(y * w + x)] ? 0x00 : edge ? std::uint8_t(0x10 | (2 + (x + y) % 14)) : 0x11;
            }
    }
    bool hidden(int x, int y) const { return x >= 0 && y >= 0 && x < w && y < h && (bytes[std::size_t(y * w + x)] & 0xF) == 1; }
};
// Every texel in or (8-)next to a fully shrouded cell is opaque: the bilinear filter is black
// over the whole area of every such cell.
bool hiddenBlack(const Map& m, const ShroudField& f) {
    for (int ty = 0; ty < f.height(); ++ty)
        for (int tx = 0; tx < f.width(); ++tx) {
            bool near = false;
            for (int dy = -1; dy <= 1 && !near; ++dy)
                for (int dx = -1; dx <= 1 && !near; ++dx) {
                    const int x = tx + dx, y = ty + dy;
                    near = x >= 0 && y >= 0 && x < f.width() && y < f.height() && m.hidden(x / K, y / K);
                }
            if (near && f.alpha(tx, ty) != 255) return false;
        }
    return true;
}
// The pixels as a texture updated only through dirty() would hold them.
struct Mirror {
    std::vector<std::uint32_t> px;
    bool follow(const ShroudField& f, bool all) {
        if (all || px.size() != f.pixels().size()) px = f.pixels();
        for (const ShroudField::Rect& d : f.dirty())
            for (int y = d.y0; y < d.y1; ++y)
                for (int x = d.x0; x < d.x1; ++x) px[std::size_t(y * f.width() + x)] = f.pixels()[std::size_t(y * f.width() + x)];
        return px == f.pixels();
    }
};
int maxStep(const ShroudField& f) {  // the largest darkness step between two neighbouring texels
    int m = 0;
    for (int ty = 0; ty < f.height(); ++ty)
        for (int tx = 0; tx < f.width(); ++tx) {
            if (tx + 1 < f.width()) m = std::max(m, std::abs(f.alpha(tx, ty) - f.alpha(tx + 1, ty)));
            if (ty + 1 < f.height()) m = std::max(m, std::abs(f.alpha(tx, ty) - f.alpha(tx, ty + 1)));
        }
    return m;
}
int maxChange(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
    int m = 0;
    for (std::size_t i = 0; i < a.size(); ++i) m = std::max(m, std::abs(int(a[i] >> 24) - int(b[i] >> 24)));
    return m;
}
}  // namespace shroud_field_test

// Flyer motion (render3d/flyer_motion.hpp): straight flight stays level, a turn banks into it within the clamp
// and the bank goes again on straight flight, braking lifts the nose, a hovering flyer bobs a pixel or so (never
// more), nothing moves at touch-down height, a pause holds, the wing beat phase is continuous and fast.
// Carried cargo (render3d/cargo_hang.hpp): the hang ignores the top few percent of columns; the cargo's matrix is the
// carrier's, straight down along its own up axis (rigid: same x/z while level, same heading, rolls with it).
void testCargoHang() {
    using namespace d2k::render3d;
    std::vector<float> cols(100, 4.0f);
    cols[7] = 25.0f, cols[40] = 24.0f;  // a thin spike of the cargo
    CHECK(hangSeparation(cols, 1.0f) == 25.0f);
    CHECK(hangSeparation(cols) == 4.0f);
    CHECK(hangSeparation({}) == 0.0f);
    float m[16] = {0};
    m[0] = m[5] = m[10] = m[15] = 1;
    m[12] = 10, m[13] = 60, m[14] = 20;
    float c[16];
    cargoMatrix(m, 28, c);
    CHECK(c[12] == 10 && c[13] == 32 && c[14] == 20 && c[0] == 1 && c[10] == 1);
    const float a = 0.3f;  // rolled 0.3 rad about z: the cargo swings with it, 28 px along the carrier's own down
    m[0] = std::cos(a), m[1] = std::sin(a), m[4] = -std::sin(a), m[5] = std::cos(a);
    cargoMatrix(m, 28, c);
    CHECK(std::fabs(c[12] - (10 + std::sin(a) * 28)) < 1e-4f && std::fabs(c[13] - (60 - std::cos(a) * 28)) < 1e-4f);
    CHECK(c[0] == m[0] && c[1] == m[1]);
}

void testFlyerMotion() {
    using render3d::FlyerMotion;
    using render3d::WingBeat;
    const float dt = 1.0f / 60.0f;
    FlyerMotion m;
    FlyerMotion::Input in;
    in.x = 100, in.y = 100, in.alt = 60, in.yaw = 1.5708f;  // east
    m.reset(in, 0.3f);
    float t = 0;
    for (int i = 0; i < 120; ++i, t += dt) in.x += 200 * dt, m.step(in, dt);  // 200 px/s east
    CHECK(std::abs(m.pose(t).roll) < 0.01f && std::abs(m.pose(t).pitch) < 0.02f && std::abs(m.pose(t).bob) < 0.05f);
    float maxRoll = 0;
    for (int i = 0; i < 60; ++i, t += dt) {  // a right (clockwise) turn at 2 rad/s
        in.yaw += 2.0f * dt;
        in.x += 200 * std::sin(in.yaw) * dt, in.y -= 200 * std::cos(in.yaw) * dt;
        m.step(in, dt);
        maxRoll = std::max(maxRoll, m.pose(t).roll);
        CHECK(m.pose(t).roll > -0.02f && m.pose(t).roll <= FlyerMotion::kMaxRoll + 1e-4f);
    }
    CHECK(maxRoll > 0.2f);
    for (int i = 0; i < 90; ++i, t += dt) in.x += 200 * std::sin(in.yaw) * dt, in.y -= 200 * std::cos(in.yaw) * dt, m.step(in, dt);
    CHECK(std::abs(m.pose(t).roll) < 0.03f);
    // Braking to a stop: nose up, then a hover (small, slow bob).
    float maxPitch = 0, maxBob = 0;
    for (int i = 0; i < 300; ++i, t += dt) {
        const float v = std::max(0.0f, 200.0f - 400.0f * float(i) * dt);
        in.x += v * std::sin(in.yaw) * dt, in.y -= v * std::cos(in.yaw) * dt;
        m.step(in, dt);
        maxPitch = std::max(maxPitch, m.pose(t).pitch);
        if (i > 120) maxBob = std::max(maxBob, std::abs(m.pose(t).bob));
        CHECK(m.pose(t).pitch <= FlyerMotion::kMaxPitch + FlyerMotion::kSwayPitch + 1e-4f);
    }
    CHECK(maxPitch > 0.05f);
    CHECK(m.hover > 0.9f && maxBob > 0.3f && maxBob <= FlyerMotion::kBob + 1e-4f);
    // A pause (dt 0) holds; at touch-down height everything is level.
    const FlyerMotion held = m;
    m.step(in, 0);
    CHECK(m.roll == held.roll && m.pitch == held.pitch);
    in.alt = 10;
    for (int i = 0; i < 60; ++i, t += dt) m.step(in, dt);
    const FlyerMotion::Pose ground = m.pose(t);
    CHECK(ground.roll == 0 && ground.pitch == 0 && ground.bob == 0 && ground.drift == 0);
    // Frigates lean less.
    FlyerMotion f;
    FlyerMotion::Input fi = in;
    fi.alt = 60, fi.frigate = true;
    f.reset(fi, 0);
    for (int i = 0; i < 120; ++i) {
        fi.yaw += 3.0f * dt;
        fi.x += 200 * std::sin(fi.yaw) * dt, fi.y -= 200 * std::cos(fi.yaw) * dt;
        f.step(fi, dt);
        CHECK(f.roll <= FlyerMotion::kMaxRollFrigate + 1e-4f);
    }
    // Wing beat: kWingHz +-5 %, continuous phase.
    for (int idx : {0, 7, 999}) {
        int wraps = 0;
        float prev = WingBeat::phase(0, idx);
        for (int i = 1; i <= 600; ++i) {
            const float p = WingBeat::phase(float(i) / 600.0f, idx);  // 1 s at 600 Hz
            if (p < prev) ++wraps;
            prev = p;
        }
        CHECK(wraps >= 12 && wraps <= 14);
    }
    CHECK(std::abs(WingBeat::position(0)) < 1e-6f && std::abs(WingBeat::position(WingBeat::kPhases / 4) - 1) < 1e-6f);
}

// A harvester blocked by another one on a better spice cell flips Harvesting <-> MovingToHarvest every tick (the
// original's logic; owner-2104 recording): its work lamps must hold through that, not blink with the raw state.
void testWorkLampHold() {
    d2k::render::WorkLampHold h;
    const double frame = 1.0 / 60, tick = 1.0 / 15;
    double t = 10;
    float minAfterRise = 1, maxStep = 0, prev = 0;
    for (int n = 0; n < 60 * 8; ++n, t += frame) {
        const bool harvesting = int(t / tick) % 2 == 0;  // on one tick in two
        const float l = h.level(harvesting, t);
        if (n > 20) minAfterRise = std::min(minAfterRise, l);
        maxStep = std::max(maxStep, std::abs(l - prev));
        prev = l;
    }
    CHECK(minAfterRise > 0.99f);
    CHECK(maxStep < 0.12f);
    // Really stops harvesting: fades out in about 1.1 s, no pop.
    float last = 1;
    double stop = t;
    float stepMax = 0;
    for (; t < stop + 2; t += frame) {
        const float l = h.level(false, t);
        stepMax = std::max(stepMax, std::abs(l - last));
        last = l;
    }
    CHECK(last == 0.0f && stepMax < 0.05f);
}

void testShroudField() {
    using namespace shroud_field_test;
    const std::vector<ShroudField::Source> none;
    constexpr float dt = 1.0f / 60.0f;
    // 1. A straight edge: black up to kEdgeStart px from the fully shrouded cells, rising
    // monotonically to full light kEdgeTiles tiles from them.
    {
        Map m(40, 24);
        for (int y = 0; y < m.h; ++y)
            for (int x = 20; x < m.w; ++x) m.set(x, y);
        m.update();  // fully shrouded up to column 18 (608 px), column 19 = edge pieces
        ShroudField f;
        f.reset(m.w, m.h, 8);
        f.update(m.bytes.data(), none, 0, true, true);
        CHECK(hiddenBlack(m, f));
        const int ty = 12 * K;
        int prev = 255;
        bool mono = true;
        for (int tx = 0; tx < f.width(); ++tx) {
            const float d = (float(tx) + 0.5f) * ShroudField::kTexelPx - 19.0f * 32.0f;  // px from the shrouded cells
            const int a = f.alpha(tx, ty);
            mono = mono && a <= prev;
            prev = a;
            if (d < ShroudField::kEdgeStart) CHECK(a == 255);
            if (d > 44.0f && d < 60.0f) CHECK(a > 90 && a < 200);  // about half way 1.6 tiles in
            if (d > ShroudField::kEdgeTiles * 32.0f + 8.0f) CHECK(a == 0);
        }
        CHECK(mono);
        CHECK(maxStep(f) <= 44);  // (smoothstep over 80 px in 8 px texels: at most 0.15 per texel)
        // darknessAt (3D flyers' fade): the texture's alpha at the texel centres, bilinear between them,
        // black over every fully shrouded cell and outside the map, continuous across the edge.
        for (int tx = 0; tx < f.width(); tx += 3) {
            const float cx = (float(tx) + 0.5f) * ShroudField::kTexelPx, cy = (float(ty) + 0.5f) * ShroudField::kTexelPx;
            CHECK(std::fabs(f.darknessAt(cx, cy) - float(f.alpha(tx, ty)) / 255.0f) < 1e-4f);
        }
        CHECK(f.darknessAt(18.5f * 32, 100) == 1.0f && f.darknessAt(-1, 100) == 1.0f && f.darknessAt(30 * 32, 24 * 32 + 1) == 1.0f);
        CHECK(f.darknessAt(30 * 32, 12 * 32) == 0.0f);
        float prevD = 1, maxD = 0;
        for (float x = 18 * 32; x < 26 * 32; x += 1) {
            const float d = f.darknessAt(x, 12 * 32 + 5);
            maxD = std::max(maxD, std::fabs(d - prevD));
            prevD = d;
        }
        CHECK(maxD < 0.03f);  // (1 px steps: no jump)
    }
    // 2. Random reveals, as a game makes them: every frame nothing hidden is revealed and the
    // dirty rects cover every changed texel; once the fades have run out the field equals one
    // built from scratch (the incremental update is exact); no blocks (steps between texels).
    {
        Map m(56, 44);
        ShroudField f;
        f.reset(m.w, m.h, 64);
        Mirror mirror;
        std::uint32_t seed = 12345;
        auto rnd = [&](int n) {
            seed = seed * 0x343FD + 0x269EC3;
            return int((seed >> 16) & 0x7FFF) % n;
        };
        std::vector<ShroudField::Source> src;
        bool black = true, mirrored = true, exact = true;
        int steps = 0;
        // (the small openings' pools stay once given - the field depends on the order of the reveals - so
        // the field built from scratch is fed the same sequence of shroud states)
        std::vector<std::vector<std::uint8_t>> states{m.bytes};
        f.update(m.bytes.data(), none, 0, true, true);
        mirrored = mirror.follow(f, true);
        for (int round = 0; round < 40; ++round) {
            const int x = rnd(m.w), y = rnd(m.h), r = rnd(6);
            if (round % 7 == 3) {  // a shooter's cell (FireAt): one clear cell
                m.set(x, y);
                m.update();
            } else {
                m.reveal(x, y, r);
            }
            states.push_back(m.bytes);
            // A unit in the middle of the reveal, another one creeping along, a building.
            src = {{0, float(x * 32 + 16), float(y * 32 + 16), float(x * 32 + 16), float(y * 32 + 16)},
                   {1, float(x * 32 - 80), float(y * 32), float(x * 32 - 80), float(y * 32)},
                   {2, float(x * 32 + 40), float(y * 32 + 40), float(x * 32 + 104), float(y * 32 + 104)}};
            for (int frame = 0; frame < 6; ++frame) {
                src[1].x0 = src[1].x1 = src[1].x0 + 1.25f;
                f.update(m.bytes.data(), src, dt, true, false);
                black = black && hiddenBlack(m, f);
                mirrored = mirrored && mirror.follow(f, false);
            }
            if (round % 4 == 0) {
                for (int frame = 0; frame < 200 && (f.fading() > 0 || frame < 40); ++frame) {
                    f.update(m.bytes.data(), none, dt, true, false);
                    black = black && hiddenBlack(m, f);
                    mirrored = mirrored && mirror.follow(f, false);
                }
                CHECK(f.fading() == 0);
                ShroudField fresh;
                fresh.reset(m.w, m.h, 64);
                for (const auto& st : states) fresh.update(st.data(), none, 0, true, true);
                exact = exact && fresh.pixels() == f.pixels();
                steps = std::max(steps, maxStep(f));
            }
        }
        CHECK(black);
        CHECK(mirrored);
        CHECK(exact);
        CHECK(steps <= 120);  // (the steepest thing is a shooter's cell: full light to black in under a tile)
    }
    // 3. A shooter's cell (one clear cell in a ring of edge pieces): lit, a soft round pool.
    {
        Map m(24, 24);
        m.set(12, 12);
        m.update();
        ShroudField f;
        f.reset(m.w, m.h, 8);
        f.update(m.bytes.data(), none, 0, true, true);
        CHECK(hiddenBlack(m, f));
        for (int sy = 0; sy < K; ++sy)
            for (int sx = 0; sx < K; ++sx) CHECK(f.alpha(12 * K + sx, 12 * K + sy) <= 12);
        CHECK(f.alpha(12 * K - 2, 12 * K + 1) > 0 && f.alpha(12 * K - 2, 12 * K + 1) < 255);  // soft inside the ring
        // 3b. The player's sight then reaches it (owner 2026-11-25: the turret "covered in fog of war again,
        // flickering once"): the opening is no longer small, but its cell keeps its light - at no frame of the
        // dissolve is it darker than before; the fully shrouded cells stay black.
        m.reveal(9, 12, 2);  // clears up to column 11, next to the shooter's cell
        int worst = 0;
        for (int frame = 0; frame < 90; ++frame) {
            f.update(m.bytes.data(), none, dt, true, false);
            for (int sy = 0; sy < K; ++sy)
                for (int sx = 0; sx < K; ++sx) worst = std::max(worst, f.alpha(12 * K + sx, 12 * K + sy));
            CHECK(hiddenBlack(m, f));
        }
        CHECK(worst <= 12);
        // A cell shrouded again (a load into the same field) loses it.
        Map dark(24, 24);
        f.update(dark.bytes.data(), none, dt, true, true);
        CHECK(f.alpha(12 * K + 1, 12 * K + 1) == 255);
    }
    // 4. Unit light. A harvester (sight 1) alone in the dark: dim without it, lit with it; the
    // fully shrouded cells stay black. A unit in the open changes nothing at all. A unit that
    // drives along the frontier moves its light without steps.
    {
        Map m(40, 30);
        m.reveal(10, 15, 1);
        ShroudField f, plain;
        f.reset(m.w, m.h, 8);
        plain.reset(m.w, m.h, 8);
        const float ux = 10 * 32 + 16.0f, uy = 15 * 32 + 16.0f;
        const std::vector<ShroudField::Source> unit{{3, ux, uy, ux, uy}};
        plain.update(m.bytes.data(), none, 0, true, true);
        f.update(m.bytes.data(), unit, 0, true, true);
        const int cx = 10 * K + K / 2, cy = 15 * K + K / 2;
        CHECK(plain.alpha(cx, cy) > 120);
        CHECK(f.alpha(cx, cy) < 16);
        CHECK(hiddenBlack(m, f));
        CHECK(maxStep(f) <= 110);
        // In the open: a wide revealed area, the unit deep inside it.
        Map open(40, 30);
        for (int y = 2; y < 28; ++y)
            for (int x = 2; x < 38; ++x) open.set(x, y);
        open.update();
        ShroudField a, b;
        a.reset(open.w, open.h, 8);
        b.reset(open.w, open.h, 8);
        const std::vector<ShroudField::Source> deep{{3, 20 * 32.0f, 15 * 32.0f, 20 * 32.0f, 15 * 32.0f}};
        a.update(open.bytes.data(), none, 0, true, true);
        b.update(open.bytes.data(), deep, 0, true, true);
        CHECK(a.pixels() == b.pixels());
        // Along the frontier, 56 px from the fully shrouded cells, 1 px per frame: the light follows continuously.
        std::vector<ShroudField::Source> mover{{3, 8 * 32.0f, 88.0f, 8 * 32.0f, 88.0f}};
        b.update(open.bytes.data(), mover, 0, true, true);
        int jump = 0, moved = 0;
        for (int frame = 0; frame < 120; ++frame) {
            const std::vector<std::uint32_t> before = b.pixels();
            mover[0].x0 = mover[0].x1 = mover[0].x0 + 1.0f;
            b.update(open.bytes.data(), mover, dt, true, false);
            const int change = maxChange(before, b.pixels());
            jump = std::max(jump, change);
            moved += change > 0;
            CHECK(hiddenBlack(open, b));
        }
        CHECK(moved > 100);  // it does light the edge next to it, every frame
        CHECK(jump <= 8);    // without steps (of 255)
        // Gone (carried off): its light fades out, it does not pop.
        jump = 0;
        for (int frame = 0; frame < 40; ++frame) {
            const std::vector<std::uint32_t> before = b.pixels();
            b.update(open.bytes.data(), none, dt, true, false);
            jump = std::max(jump, maxChange(before, b.pixels()));
        }
        CHECK(jump <= 16);
        CHECK(a.pixels() == b.pixels());
    }
    // 5. The dissolve. One reveal: nothing at once, done after kFadeSeconds, never lighter on the
    // way than at the end. A unit revealing cell after cell (every 0.5 s): the reveals chain
    // into an even glide - no frame changes much more than the average one.
    {
        Map m(48, 20);
        m.reveal(8, 10, 2);
        ShroudField f;
        f.reset(m.w, m.h, 8);
        f.update(m.bytes.data(), none, 0, true, true);
        const std::vector<std::uint32_t> start = f.pixels();
        m.reveal(10, 10, 2);
        ShroudField end;
        end.reset(m.w, m.h, 8);
        end.update(m.bytes.data(), none, 0, true, true);
        f.update(m.bytes.data(), none, 0, true, false);
        CHECK(f.pixels() == start && f.fading() > 0);
        bool never = true;
        for (int frame = 0; frame < int(ShroudField::kFadeSeconds * 60.0f) + 2; ++frame) {
            f.update(m.bytes.data(), none, dt, true, false);
            for (std::size_t i = 0; i < start.size(); ++i) never = never && (f.pixels()[i] >> 24) >= (end.pixels()[i] >> 24);
        }
        CHECK(never);
        CHECK(f.fading() == 0 && f.pixels() == end.pixels());
        // Fade off: at once.
        m.reveal(12, 10, 2);
        f.update(m.bytes.data(), none, dt, false, false);
        ShroudField end2;
        end2.reset(m.w, m.h, 8);
        end2.update(m.bytes.data(), none, 0, true, true);
        CHECK(f.pixels() == end2.pixels());
        // The chain.
        for (int frame = 0; frame < 90; ++frame) f.update(m.bytes.data(), none, dt, true, false);
        std::vector<double> change;
        for (int step = 0; step < 8; ++step) {
            m.reveal(13 + step, 10, 2);
            for (int frame = 0; frame < 30; ++frame) {
                const std::vector<std::uint32_t> before = f.pixels();
                f.update(m.bytes.data(), none, dt, true, false);
                double sum = 0;
                for (std::size_t i = 0; i < before.size(); ++i) sum += std::abs(int(before[i] >> 24) - int(f.pixels()[i] >> 24));
                if (step >= 2) change.push_back(sum);
            }
            CHECK(hiddenBlack(m, f));
        }
        double mean = 0, mx = 0, mn = 1e30;
        for (double c : change) {
            mean += c / double(change.size());
            mx = std::max(mx, c);
            mn = std::min(mn, c);
        }
        CHECK(mean > 0 && mx < 1.5 * mean && mn > 0.5 * mean);
    }
}

// The Emperor campaign, E7 "The Pact" (docs/emperor-campaign.md 11.4; data-backed, skipped without
// the game data or campaigns/emperor/E7V1.*): the palace in the start base, two Ordos sides, two
// Atreides sides allied until the Duke's ultimatum. Checks the band, power and purses, the palace
// channel (Sardaukar on the barracks strip, the guard drop), the ultimatum (clock 3000, the held
// marches) and the turn (enemies both ways, the march countdowns 300 / 3000, the air strike released,
// the strike parties), no Atreides shot at us before the turn, the turned Atreides really attacking
// us, the trip-wires (a hit by us, an engineer capture), win / lose and a save round trip across the
// ultimatum. (Events new to our missions: Set Timer / Hide Timer mid-mission, Activate Timer on
// inactive Timer conditions, Set AI Property on 0xf18 / 0x1d18, Check Buildings filters as raw hex.)
void testEmperorE7() {
#if defined(D2K_GAME_DATA_DIR) && defined(D2K_CAMPAIGNS_DIR)
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin", camp = std::string(D2K_CAMPAIGNS_DIR) + "/emperor";
    const formats::MissionFiles e7 = formats::findBuiltinMission(data, {camp}, "E7V1");
    if (e7.mis.empty() || e7.map.empty() || formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) {
        std::printf("(game data or campaigns/emperor/E7V1 not found: E7 tests skipped)\n");
        return;
    }
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto& T = templates->bin;
    auto unitNamed = [&](const char* name) {
        for (int i = 0; i < T.unitCount; ++i)
            if (templates->unitName(i) == name) return i;
        return -1;
    };
    auto buildingNamed = [&](const char* name) {
        for (int i = 0; i < T.buildingCount; ++i)
            if (templates->buildingName(i) == name) return i;
        return -1;
    };
    constexpr int kEmperor = 3, kGuardBase = 0, kCamp = 4;
    const int kSard = unitNamed("SARDAUKAR"), kEngineer = unitNamed("ENGINEER"), kTankH = unitNamed("HARKONNEN COMBAT TANK"),
              kSonic = unitNamed("SONIC TANK");
    const int kPalace = buildingNamed("IMPERIAL PALACE"), kBarracksH = buildingNamed("HARKONNEN BARRACKS"),
              kYardI = buildingNamed("IMPERIAL CONSTRUCTION YARD"), kHighTechA = buildingNamed("ATREIDES HIGH TECH FACTORY"),
              kOutpostA = buildingNamed("ATREIDES OUTPOST");
    CHECK(kSard >= 0 && kEngineer >= 0 && kTankH >= 0 && kSonic >= 0 && kPalace >= 0 && kBarracksH >= 0 && kYardI >= 0 &&
          kHighTechA >= 0 && kOutpostA >= 0);
    if (kPalace < 0 || kBarracksH < 0 || kEngineer < 0 || kOutpostA < 0) return;

    const auto mis = formats::loadMis(e7.mis);
    CHECK(e7.ownMap && e7.baseMap.empty());
    const auto map = formats::loadMap(e7.map);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    auto make = [&]() { return std::make_unique<World>(map, mis, tileAtr, tileData, rules, kEmperor); };
    auto destroyAll = [&](World& w, int side) {
        Side& sd = w.sides()[side];
        for (int i = sd.firstBuilding; i != -1;) {
            const int n = sd.nextObject(i);
            w.destroyBuilding(sd.buildings[i], true);
            i = n;
        }
    };
    auto killAll = [&](World& w, int side) {
        Side& sd = w.sides()[side];
        for (int i = sd.firstUnit; i != -1;) {
            const int n = sd.nextObject(i);
            w.destroyUnit(sd.units[i]);
            i = n;
        }
    };
    auto hasMessage = [&](const World& w, int id) {
        for (const MissionMessage& m : w.messages())
            if (m.textId == id) return true;
        return false;
    };
    auto findBuilding = [&](const World& w, int side, int type) {
        const Side& sd = w.sides()[side];
        for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
            if (sd.buildings[i].type == type) return i;
        return -1;
    };
    // Something of ours whose recorded attacker is one of the Duke's sides (the probe's test of a shot).
    auto hitByDuke = [&](const World& w) {
        const Side& p = w.sides()[kEmperor];
        for (int i = p.firstUnit; i != -1; i = p.nextObject(i)) {
            const Unit& u = p.units[i];
            if (u.lastAttacked != 0xFF && u.attackerSide != 0xFF && ((u.attackerSide & 7) == kGuardBase || (u.attackerSide & 7) == kCamp))
                return true;
        }
        for (int i = p.firstBuilding; i != -1; i = p.nextObject(i)) {
            const Building& b = p.buildings[i];
            if (b.lastAttacked != 0xFF && b.attackerSide != 0xFF && ((b.attackerSide & 7) == kGuardBase || (b.attackerSide & 7) == kCamp))
                return true;
        }
        return false;
    };
    auto aiD = [&](int side, std::size_t off) { std::uint32_t v; std::memcpy(&v, mis.aiSegments[std::size_t(side)].data() + off, 4); return v; };

    if (const char* pr = std::getenv("D2K_E7_PROBE")) {  // balance probe: the player idle, AI vs AI, log per 1000 ticks
        auto w = make();
        const int until = std::atoi(pr);
        auto cnt = [&](int side, bool bld) { const Side& sd = w->sides()[side]; int n = 0;
            for (int i = bld ? sd.firstBuilding : sd.firstUnit; i != -1; i = sd.nextObject(i)) ++n; return n; };
        int fallen[8] = {0};
        while (static_cast<int>(w->gameTicks()) < until && w->gameEndState() == GameEnd::None) {
            w->tick();
            const int t = static_cast<int>(w->gameTicks());
            if (std::getenv("D2K_E7_PROBE_IMMORTAL") && t % 10 == 0)  // keep the idle player's base alive so the run goes on
                for (int i = w->sides()[3].firstBuilding; i != -1; i = w->sides()[3].nextObject(i)) w->sides()[3].buildings[i].health = std::max<std::int32_t>(w->sides()[3].buildings[i].health, 20000);
            if (std::getenv("D2K_E7_PROBE_LOSSES") && t % 25 == 0)  // which buildings of the Ordos/Atreides vanish, and when
                for (int s : {0, 1, 2, 4}) {
                    static std::set<std::pair<int, int>> seen[8];
                    static std::map<std::pair<int,int>, int> last[8];
                    std::set<std::pair<int, int>> now;
                    const Side& sd = w->sides()[s];
                    for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) { now.insert({sd.buildings[i].tileX, sd.buildings[i].tileY}); last[s][{sd.buildings[i].tileX, sd.buildings[i].tileY}] = sd.buildings[i].type; }
                    for (const auto& k : seen[s]) if (!now.count(k)) std::printf("PROBE LOSS t=%d side %d type %d at %d,%d\n", t, s, last[s][k], k.first, k.second);
                    seen[s] = now;
                }
            if (const char* k = std::getenv("D2K_E7_PROBE_KILLORDOS"))  // a player who keeps beating the Ordos field armies: kill their units every 1500 ticks from tick k
                if (t >= std::atoi(k) && t % 1500 == 0)
                    for (int s : {1, 2}) {  // only the field armies: units farther than 20 cells from their own base centre stay alive at home
                        Side& sd = w->sides()[s];
                        const int cx = s == 1 ? 73 : 68, cy = s == 1 ? 43 : 8;
                        for (int i = sd.firstUnit; i != -1;) {
                            const int n = sd.nextObject(i);
                            if (std::abs(sd.units[i].tileX() - cx) + std::abs(sd.units[i].tileY() - cy) > (std::getenv("D2K_E7_PROBE_KILLALL") ? 0 : 20)) w->destroyUnit(sd.units[i]);
                            i = n;
                        }
                    }
            for (int s : {0, 1, 2, 4}) if (!fallen[s] && t > 50 && cnt(s, true) == 0) { fallen[s] = t; std::printf("PROBE side %d has no building at %d\n", s, t); }
            if (t % 1000 == 0) {  // total hit points of the two Ordos bases and where the Atreides units are (mean distance to 68,8 / 73,43)
                auto hp = [&](int side) { const Side& sd = w->sides()[side]; long n = 0; for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) n += sd.buildings[i].health; return n; };
                auto near = [&](int side, int cx, int cy, int r) { const Side& sd = w->sides()[side]; int n = 0;
                    for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) if (std::abs(sd.units[i].tileX() - cx) + std::abs(sd.units[i].tileY() - cy) <= r) ++n; return n; };
                std::printf("PROBE   hp s1 %ld s2 %ld  Atreides units within 25 of s2 base: s0 %d s4 %d; of s1 base: s0 %d s4 %d\n", hp(1), hp(2), near(0, 66, 10, 25), near(4, 66, 10, 25), near(0, 72, 43, 25), near(4, 72, 43, 25));
            }
            if (t % 1000 == 0)
                std::printf("PROBE t=%5d  B/U  s0 %2d/%2d  s1 %2d/%2d  s2 %2d/%2d  s3 %2d/%2d  s4 %2d/%2d  turned=%d\n", t,
                            cnt(0, true), cnt(0, false), cnt(1, true), cnt(1, false), cnt(2, true), cnt(2, false), cnt(3, true),
                            cnt(3, false), cnt(4, true), cnt(4, false), int(hasMessage(*w, 9709)));
        }
        std::printf("PROBE end at %d\n", static_cast<int>(w->gameTicks()));
    }
    // --- Sides, diplomacy and the band of mission 7 (docs/emperor-campaign.md 5.1).
    CHECK(mis.extended && mis.houseId[kEmperor] == 3 && mis.techLevel[kEmperor] == 6 && mis.startingMoney[kEmperor] == 5000);
    CHECK(mis.houseId[1] == 2 && mis.houseId[2] == 2 && mis.houseId[kGuardBase] == 0 && mis.houseId[kCamp] == 0);
    std::uint32_t credits = 0;
    for (int e : {0, 1, 2, 4}) {
        const auto& ai = mis.aiSegments[std::size_t(e)];
        CHECK(ai[1] == 1 && mis.techLevel[std::size_t(e)] == 6);
        CHECK(aiD(e, 0xf10) >= 7000 && aiD(e, 0xf10) <= 14000);  // first attack (band 7000-12000; the allied camp 14000)
        CHECK(aiD(e, 0xf14) >= 5000 && aiD(e, 0xf14) <= 9000);   // between attacks
        CHECK(aiD(e, 0x1d2c) >= 750 && aiD(e, 0x1d2c) <= 900);   // unit build rate
        CHECK(ai[0xf3d] >= 30 && ai[0xf3d] <= 100);              // attack strength
        CHECK(ai[0x1d] == 1 && aiD(e, 0xf5c) == 250);            // a small home guard (10.6)
        float engineer = 1;
        std::memcpy(&engineer, ai.data() + 0x19f8 + 4 * 2, 4);
        CHECK(engineer == 0.0f);                                  // never an engineer (11.2: the palace)
        credits += mis.startingMoney[std::size_t(e)];
    }
    CHECK(credits >= 17000 && credits <= 41000);
    CHECK(mis.aiSegments[2][4] == 1 && mis.aiSegments[kCamp][4] == 1 && mis.aiSegments[1][4] == 0);  // 2 of 4 buy at a starport
    CHECK(aiD(kCamp, 0x1d18) == 36000);  // no air strike before 36000 (E7 balance: it razed the top Ordos base)
    {
        int ordos = 0, ordosCost = 0, duke = 0, dukeCost = 0, first = 1 << 30;
        for (const auto& e : mis.extEvents) {
            if (e[13] != 0 || e[18] != 1) continue;  // Reinforcement, deploy "attack"
            int cost = 0;
            for (int k = 0; k < e[14]; ++k)
                if (T.units[e[47 + k]].primaryWeapon != -1) cost += static_cast<int>(T.units[e[47 + k]].cost);
            if (e[15] == 1 || e[15] == 2) {
                ++ordos;
                ordosCost += cost;
                std::int32_t ticks = 0;
                std::memcpy(&ticks, mis.extConditions[e[19]].data(), 4);
                first = std::min(first, static_cast<int>(ticks));
            } else if (e[15] == kGuardBase || e[15] == kCamp) {
                ++duke;
                dukeCost += cost;
            }
        }
        CHECK(ordos == 4 && ordosCost >= 3520 && ordosCost <= 13130 && first >= 3000 && first <= 10000);
        CHECK(duke == 3);
        std::printf("emperor campaign: E7 in its band - enemy credits %u, Ordos 4 hunting deliveries worth %d from %d, the Duke's "
                    "3 after the turn worth %d\n", credits, ordosCost, first, dukeCost);
    }

    auto w0 = make();
    {
        World& w = *w0;
        for (int t = 0; t < 40; ++t) w.tick();
        CHECK(findBuilding(w, kEmperor, kPalace) >= 0 && findBuilding(w, kEmperor, kYardI) >= 0 && w.sides()[kEmperor].firstBuilding != -1);
        CHECK(w.diplomacy(kEmperor, kGuardBase) == 0 && w.diplomacy(kGuardBase, kEmperor) == 0 && w.diplomacy(kCamp, kEmperor) == 0 &&
              w.diplomacy(kEmperor, 1) == 1 && w.diplomacy(2, kEmperor) == 1 && w.diplomacy(kGuardBase, 1) == 1 &&
              w.diplomacy(1, kCamp) == 1 && w.diplomacy(1, 2) == 0);
        // Power to spare (200) and a purse over 400 for every computer side: the selling rule cannot fire.
        for (int e : {0, 1, 2, 4}) {
            const Side& sd = w.sides()[e];
            if (!(sd.powerOutput >= sd.powerDemand + 200 && sd.cash + sd.spice >= 400)) std::printf("side %d power %d/%d purse %u\n", e, int(sd.powerOutput), int(sd.powerDemand), unsigned(sd.cash + sd.spice));
            CHECK(sd.powerOutput >= sd.powerDemand + 200 && sd.cash + sd.spice >= 400);
        }
        // The camp's high-tech factory is the Atreides one and starts upgraded (the air strike).
        CHECK(findBuilding(w, kCamp, kHighTechA) >= 0);
        // Nothing of ours carries an Atreides template, so the capture trip-wire is quiet.
        CHECK(!hasMessage(w, 9711) && w.diplomacy(kGuardBase, kEmperor) == 0);
        // Sardaukar on the barracks strip once a barracks stands under the palace (120).
        Side& p = w.sides()[kEmperor];
        int sardCost = -1;
        w.updateIcons(kEmperor);
        for (const BuildOption& o : w.buildableUnits(kEmperor)) if (o.type == kSard) sardCost = o.cost;
        CHECK(sardCost == -1);
        CHECK(w.addBuilding(kEmperor, kBarracksH, 46, 67, false) >= 0);
        w.updateIcons(kEmperor);
        for (const BuildOption& o : w.buildableUnits(kEmperor)) if (o.type == kSard) sardCost = o.cost;
        CHECK(sardCost == 120);
        (void)p;
    }

    // --- The palace guard: three Sardaukar by carryall at 6000 while the palace stands; none for a
    // lost palace (and losing the palace loses the mission).
    {
        auto w = make();
        while (w->gameTicks() < 6001) w->tick();
        bool guard = false;
        for (const Delivery& d : w->sides()[kEmperor].deliveries) {
            int sard = 0;
            for (std::uint8_t u : d.units) sard += u == kSard;
            guard = guard || (d.active && d.x == 45 && d.y == 72 && sard == 3);
        }
        CHECK(guard && hasMessage(*w, 9703));
        auto l = make();
        for (int t = 0; t < 100; ++t) l->tick();
        const int pal = findBuilding(*l, kEmperor, kPalace);
        CHECK(pal >= 0);
        if (pal >= 0) l->destroyBuilding(l->sides()[kEmperor].buildings[pal], true);
        for (int t = 0; t < 200 && l->gameEndState() == GameEnd::None; ++t) l->tick();
        CHECK(l->gameEndState() == GameEnd::Lost && hasMessage(*l, 9715));
    }

    // --- The ultimatum and the turn: both Ordos sides stripped of buildings at tick 500 -> the clock
    // shows 3000 and runs, the Duke's marches and air strike are held; 3000 ticks later the turn.
    {
        auto w = make();
        while (w->gameTicks() < 500) w->tick();
        destroyAll(*w, 1);
        destroyAll(*w, 2);
        int ultAt = -1;
        bool dukeShotBefore = false;
        while (w->gameTicks() < 600 && ultAt < 0) {
            w->tick();
            if (w->missionTimer() > 0) ultAt = static_cast<int>(w->gameTicks());
        }
        CHECK(ultAt > 500 && ultAt <= 560 && w->missionTimer() == 3000 && hasMessage(*w, 9707));  // (buildings die over 30 ticks)
        CHECK(w->ai(kGuardBase).get<std::uint32_t>(0xf18) > 900000 && w->ai(kCamp).get<std::uint32_t>(0xf18) > 900000 &&
              w->ai(kCamp).get<std::uint32_t>(0x1d18) == 0x7fffffffu);
        CHECK(w->diplomacy(kGuardBase, kEmperor) == 0 && w->diplomacy(kEmperor, kCamp) == 0);
        while (static_cast<int>(w->gameTicks()) < ultAt + 1500) { w->tick(); dukeShotBefore = dukeShotBefore || hitByDuke(*w); }
        CHECK(hasMessage(*w, 9708) && w->missionTimer() == 1500 && w->diplomacy(kGuardBase, kEmperor) == 0);
        while (static_cast<int>(w->gameTicks()) < ultAt + 3000) { w->tick(); dukeShotBefore = dukeShotBefore || hitByDuke(*w); }
        CHECK(w->diplomacy(kGuardBase, kEmperor) == 0 && w->missionTimer() == 0);  // the clock at 0:00 sets the flag
        int turnAt = -1;
        while (turnAt < 0 && static_cast<int>(w->gameTicks()) < ultAt + 3010) {
            w->tick();
            if (w->diplomacy(kGuardBase, kEmperor) == 1) turnAt = static_cast<int>(w->gameTicks());
            else dukeShotBefore = dukeShotBefore || hitByDuke(*w);
        }
        CHECK(turnAt == ultAt + 3001);  // the turn on the next tick
        CHECK(!dukeShotBefore);  // the allied computer players never picked us during the two minutes
        CHECK(w->diplomacy(kGuardBase, kEmperor) == 1 && w->diplomacy(kEmperor, kGuardBase) == 1 && w->diplomacy(kCamp, kEmperor) == 1 &&
              w->diplomacy(kEmperor, kCamp) == 1 && w->missionTimer() == -1 && hasMessage(*w, 9709));
        // The countdowns: set to 300 / 1800 by the turn's events (counted down from the next AI update).
        const std::uint32_t c0 = w->ai(kGuardBase).get<std::uint32_t>(0xf18), c4 = w->ai(kCamp).get<std::uint32_t>(0xf18);
        CHECK(c0 >= 295 && c0 <= 300 && c4 >= 2995 && c4 <= 3000);
        CHECK(w->ai(kCamp).get<std::uint32_t>(0x1d18) == 0 && w->ai(kGuardBase).b(0xf3d) == 35 && w->ai(kCamp).b(0xf3d) == 25);
        CHECK(w->ai(kGuardBase).get<std::uint32_t>(0xf14) == 4500 && w->ai(kCamp).get<std::uint32_t>(0xf14) == 5500 &&
              w->ai(kGuardBase).get<std::uint32_t>(0x1d2c) == 750 && w->ai(kCamp).get<std::uint32_t>(0x1d2c) == 750);
        CHECK(w->extUiRequests().music == "AMBUSH.AUD");
        bool strike = false;
        for (const Delivery& d : w->sides()[kGuardBase].deliveries) strike = strike || (d.active && d.x == 22 && d.y == 62 && d.deployAction == 1);
        CHECK(strike);
        while (static_cast<int>(w->gameTicks()) < turnAt + 1201) w->tick();
        bool sonic = false;
        for (const Delivery& d : w->sides()[kCamp].deliveries) {
            bool has = false;
            for (std::uint8_t u : d.units) has = has || u == kSonic;
            sonic = sonic || (d.active && d.x == 30 && d.y == 53 && has);
        }
        CHECK(sonic);
        // The turned Atreides attack us: the guard base's march (300 ticks after the turn) leaves with
        // units, and the Duke's fire reaches something of ours within 4000 ticks.
        auto marching = [&](int side) {
            const Side& sd = w->sides()[side];
            int n = 0;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
                const int g = sd.units[i].groupId;
                if (g >= 32) continue;
                const std::size_t go = 0x2c + std::size_t(g) * 0x2c;
                const int task = w->ai(side).b(go + 0x1c);
                if (w->ai(side).b(go + 0x26) && (task == 5 || task == 14)) ++n;
            }
            return n;
        };
        int marched0 = 0, marched4 = 0, hitAt = -1, palaceLostAt = -1;
        while (static_cast<int>(w->gameTicks()) < turnAt + 4000) {
            w->tick();
            if (palaceLostAt < 0 && findBuilding(*w, kEmperor, kPalace) < 0) palaceLostAt = static_cast<int>(w->gameTicks()) - turnAt;
            marched0 = std::max(marched0, marching(kGuardBase));
            marched4 = std::max(marched4, marching(kCamp));
            if (hitAt < 0 && hitByDuke(*w)) hitAt = static_cast<int>(w->gameTicks()) - turnAt;
        }
        CHECK(marched0 >= 3 && marched4 >= 3 && hitAt >= 0);
        std::printf("emperor campaign: E7 - ultimatum at %d, the turn at %d (clock 3000), marches of %d / %d units, first Atreides "
                    "hit on us %d ticks after the turn, none before\n", ultAt, turnAt, marched0, marched4, hitAt);
        // The palace under the turned Duke with nobody defending it (the Ordos removed by hand, so the
        // Atreides are unbled): how long it stands.
        while (palaceLostAt < 0 && static_cast<int>(w->gameTicks()) < turnAt + 12000) {
            w->tick();
            if (findBuilding(*w, kEmperor, kPalace) < 0) palaceLostAt = static_cast<int>(w->gameTicks()) - turnAt;
        }
        std::printf("emperor campaign: E7 - an idle palace with unbled Atreides falls %d ticks after the turn\n", palaceLostAt);
    }

    // --- Win: Ordos and Atreides destroyed (carryalls on their way are killed as they land).
    {
        auto w = make();
        for (int t = 0; t < 6000 && w->gameEndState() == GameEnd::None; ++t) {
            if (t % 100 == 0)
                for (int e : {0, 1, 2, 4}) { destroyAll(*w, e); killAll(*w, e); }
            w->tick();
        }
        CHECK(w->gameEndState() == GameEnd::Won);
    }

    // --- The trip-wires: an Atreides building hit by one of ours turns both Atreides sides on the
    // next tick, without the clock; so does an Atreides building taken by our engineer.
    auto tripByHit = [&](int side, int bx, int by) {
        auto w = make();
        while (w->gameTicks() < 100) w->tick();
        int target = -1;
        const Side& sd = w->sides()[side];
        for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
            if (std::abs(sd.buildings[i].tileX - bx) <= 1 && std::abs(sd.buildings[i].tileY - by) <= 1) target = i;
        CHECK(target >= 0);
        if (target < 0) return;
        const int tank = w->addUnit(kEmperor, kTankH, bx + 3, by, bx + 3, by);
        CHECK(tank >= 0);
        w->tick();
        w->orderAttackBuilding(kEmperor, tank, side, target);
        int hitAt = -1, turnAt = -1;
        for (int t = 0; t < 600 && turnAt < 0; ++t) {
            w->tick();
            if (hitAt < 0 && sd.buildings[target].attackerIndex != kNoIndex) hitAt = static_cast<int>(w->gameTicks());
            if (w->diplomacy(kGuardBase, kEmperor) == 1) turnAt = static_cast<int>(w->gameTicks());
        }
        CHECK(hitAt > 0 && turnAt > hitAt && turnAt <= hitAt + 2 && hasMessage(*w, 9711));
        CHECK(w->diplomacy(kCamp, kEmperor) == 1 && w->diplomacy(kEmperor, kGuardBase) == 1);
        bool strike = false;
        for (const Delivery& d : w->sides()[kGuardBase].deliveries) strike = strike || (d.active && d.x == 22 && d.y == 62);
        CHECK(strike && w->diplomacy(1, kEmperor) == 1);  // the Ordos still stand: a three-sided war
        std::printf("emperor campaign: E7 - trip-wire: side %d's building hit by us at %d, the Duke turned at %d\n", side, hitAt, turnAt);
    };
    tripByHit(kGuardBase, 15, 46);  // the guard base's turret on the east rim
    tripByHit(kCamp, 21, 11);       // a camp turret over its ramp
    {
        auto w = make();
        while (w->gameTicks() < 100) w->tick();
        const int outpost = findBuilding(*w, kGuardBase, kOutpostA);
        CHECK(outpost >= 0);
        if (outpost >= 0) {
            const Building& b = w->sides()[kGuardBase].buildings[outpost];
            const int eng = w->addUnit(kEmperor, kEngineer, b.tileX + 1, b.tileY + 3, b.tileX + 1, b.tileY + 3);
            CHECK(eng >= 0);
            w->tick();
            w->orderAttackBuilding(kEmperor, eng, kGuardBase, outpost);
            int takenAt = -1, turnAt = -1;
            for (int t = 0; t < 600 && turnAt < 0; ++t) {
                w->tick();
                if (takenAt < 0 && findBuilding(*w, kEmperor, kOutpostA) >= 0) takenAt = static_cast<int>(w->gameTicks());
                if (w->diplomacy(kGuardBase, kEmperor) == 1) turnAt = static_cast<int>(w->gameTicks());
            }
            CHECK(takenAt > 0 && turnAt > takenAt && turnAt <= takenAt + 2 && hasMessage(*w, 9711));
            std::printf("emperor campaign: E7 - trip-wire: the guard base's outpost taken by our engineer at %d, the Duke turned at %d\n",
                        takenAt, turnAt);
        }
    }

    // --- The cap: the Ordos left standing -> the warning at 54000 is a message, the ultimatum at 60000
    // (checked on the script: both Timer conditions exist with those ticks).
    {
        int warn = 0, cap = 0;
        for (const auto& c : mis.extConditions) {
            std::int32_t ticks = 0;
            std::memcpy(&ticks, c.data(), 4);
            if (c[25] == 3 && c[27] == 2 && ticks == 54000) ++warn;
            if (c[25] == 3 && c[27] == 2 && ticks == 60000) ++cap;
        }
        CHECK(warn == 1 && cap == 1);
    }

    // --- Losing everything loses (the palace aside).
    {
        auto w = make();
        for (int t = 0; t < 50; ++t) w->tick();
        destroyAll(*w, kEmperor);
        killAll(*w, kEmperor);
        for (int t = 0; t < 400 && w->gameEndState() == GameEnd::None; ++t) w->tick();
        CHECK(w->gameEndState() == GameEnd::Lost);
    }

    // --- Save / load across the ultimatum (the clock, the two inactive timers started by Activate
    // Timer, the flags): the Ordos removed at tick 0, saved at 1200, compared to 3800 (past the turn).
    reportRoundTrip("E7V1 (Emperor campaign, across the ultimatum)",
                    saveRoundTrip(
                        [&]() {
                            auto w = make();
                            destroyAll(*w, 1);
                            destroyAll(*w, 2);
                            return w;
                        },
                        1200, 2600, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
#endif
}

// The Hidden Hand, mission 9 "The Lion Throne" (docs/emperor-campaign.md 11.6): the finale against
// all four enemy sides - band 9, the 20:00 clock, the three player channels, the joint assault at
// 30000, the Guild's last lift, the palace that loses the mission, the epilogue and the delayed win.
void testEmperorE9() {
#if defined(D2K_GAME_DATA_DIR) && defined(D2K_CAMPAIGNS_DIR)
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin", camp = std::string(D2K_CAMPAIGNS_DIR) + "/emperor";
    const formats::MissionFiles e9 = formats::findBuiltinMission(data, {camp}, "E9V1");
    if (e9.mis.empty() || e9.map.empty() || formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) {
        std::printf("(game data or campaigns/emperor/E9V1 not found: E9 tests skipped)\n");
        return;
    }
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto& T = templates->bin;
    auto unitNamed = [&](const char* name) {
        for (int i = 0; i < T.unitCount; ++i)
            if (templates->unitName(i) == name) return i;
        return -1;
    };
    auto buildingNamed = [&](const char* name) {
        for (int i = 0; i < T.buildingCount; ++i)
            if (templates->buildingName(i) == name) return i;
        return -1;
    };
    constexpr int kEmperor = 3;
    const std::vector<int> enemies{0, 1, 2, 4};
    const int kSard = unitNamed("SARDAUKAR"), kEngineer = unitNamed("ENGINEER");
    const int kPalace = buildingNamed("IMPERIAL PALACE"), kYardI = buildingNamed("IMPERIAL CONSTRUCTION YARD"),
              kPalaceH = buildingNamed("HARKONNEN PALACE"), kPalaceA = buildingNamed("ATREIDES PALACE"),
              kPalaceO = buildingNamed("ORDOS PALACE");
    int kDeathHand = -1;
    for (int i = 0; i < T.unitCount; ++i)
        if (T.units[i].specialBehavior == behaviour::kDeathHand && kDeathHand < 0) kDeathHand = i;
    CHECK(kSard >= 0 && kEngineer >= 0 && kPalace >= 0 && kYardI >= 0 && kPalaceH >= 0 && kPalaceA >= 0 && kPalaceO >= 0 &&
          kDeathHand >= 0);
    if (kSard < 0 || kPalace < 0 || kDeathHand < 0) return;

    const auto mis = formats::loadMis(e9.mis);
    CHECK(e9.ownMap && e9.baseMap.empty());
    const auto map = formats::loadMap(e9.map);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    auto make = [&]() { return std::make_unique<World>(map, mis, tileAtr, tileData, rules, kEmperor); };
    auto destroyAll = [&](World& w, int side) {
        Side& sd = w.sides()[side];
        for (int i = sd.firstBuilding; i != -1;) {
            const int n = sd.nextObject(i);
            w.destroyBuilding(sd.buildings[i], true);
            i = n;
        }
    };
    auto killAll = [&](World& w, int side) {
        Side& sd = w.sides()[side];
        for (int i = sd.firstUnit; i != -1;) {
            const int n = sd.nextObject(i);
            w.destroyUnit(sd.units[i]);
            i = n;
        }
    };
    // Everything of a side but its first `keep` buildings, its computer player off (keeps the side
    // "alive" for the win condition while the world runs fast).
    auto stripBut = [&](World& w, int side, int keep) {
        killAll(w, side);
        Side& sd = w.sides()[side];
        int kept = 0;
        for (int i = sd.firstBuilding; i != -1;) {
            const int n = sd.nextObject(i);
            if (kept++ >= keep) w.destroyBuilding(sd.buildings[i], true);
            i = n;
        }
        w.ai(side).b(1) = 0;
    };
    auto hasMessage = [&](const World& w, int id) {
        for (const MissionMessage& m : w.messages())
            if (m.textId == id) return true;
        return false;
    };
    auto findBuilding = [&](const World& w, int side, int type) {
        const Side& sd = w.sides()[side];
        for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
            if (sd.buildings[i].type == type) return i;
        return -1;
    };
    auto aiD = [&](int side, std::size_t off) { std::uint32_t v; std::memcpy(&v, mis.aiSegments[std::size_t(side)].data() + off, 4); return v; };
    auto armedCost = [&](const auto& e) {
        int cost = 0;
        for (int k = 0; k < e[14]; ++k)
            if (T.units[e[47 + k]].primaryWeapon != -1) cost += static_cast<int>(T.units[e[47 + k]].cost);
        return cost;
    };
    auto deliveryOf = [&](const World& w, int side, int x, int y, int type, int count) {
        for (const Delivery& d : w.sides()[side].deliveries) {
            if (!d.active || d.x != x || d.y != y) continue;
            int n = 0;
            for (std::uint8_t u : d.units) n += u == type;
            if (n == count) return true;
        }
        return false;
    };

    // --- Sides, diplomacy and the band of mission 9 (docs/emperor-campaign.md 5.1).
    CHECK(mis.extended && mis.houseId[kEmperor] == 3 && mis.techLevel[kEmperor] == 8 && mis.startingMoney[kEmperor] == 7000);
    CHECK(mis.houseId[0] == 0 && mis.houseId[1] == 1 && mis.houseId[2] == 2 && mis.houseId[4] == 1);
    CHECK(mis.timeLimit == 30000);
    std::uint32_t credits = 0;
    for (int e : enemies) {
        const auto& ai = mis.aiSegments[std::size_t(e)];
        CHECK(ai[1] == 1 && mis.techLevel[std::size_t(e)] == 8);
        CHECK(aiD(e, 0xf10) >= 5000 && aiD(e, 0xf10) <= 24000);  // first attack
        CHECK(aiD(e, 0xf14) >= 4000 && aiD(e, 0xf14) <= 8000);   // between attacks
        CHECK(aiD(e, 0x1d2c) >= 500 && aiD(e, 0x1d2c) <= 900);   // unit build rate
        CHECK(ai[0xf3d] >= 30 && ai[0xf3d] <= 100);              // attack strength
        CHECK(ai[0x1d] == 1 && (aiD(e, 0xf5c) == 250 || aiD(e, 0xf5c) == 300));  // a small home guard (10.6)
        for (int t : {2, 23, 24}) {                              // never an engineer, a saboteur, a Death Hand unit
            float p = 1;
            std::memcpy(&p, ai.data() + 0x19f8 + 4 * std::size_t(t), 4);
            CHECK(p == 0.0f);
        }
        credits += mis.startingMoney[std::size_t(e)];
    }
    CHECK(credits >= 16000 && credits <= 31000);
    CHECK(mis.aiSegments[1][4] == 1 && mis.aiSegments[0][4] == 0 && mis.aiSegments[2][4] == 0 && mis.aiSegments[4][4] == 0);  // the Baron buys
    CHECK(aiD(1, 0x1d18) == 10000 && aiD(0, 0x1d18) == 12000);  // the Death Hand from 10000, the air strike from 12000
    {
        int events = 0, cost = 0, first = 1 << 30, last = 0, ours = 0;
        for (const auto& e : mis.extEvents) {
            if (e[13] == 0 && e[15] == kEmperor) ++ours;
            if (e[13] != 0 || e[18] != 1) continue;  // Reinforcement, deploy "attack"
            CHECK(std::find(enemies.begin(), enemies.end(), int(e[15])) != enemies.end());
            ++events;
            cost += armedCost(e);
            std::int32_t ticks = 0;
            std::memcpy(&ticks, mis.extConditions[e[19]].data(), 4);
            first = std::min(first, static_cast<int>(ticks));
            last = std::max(last, static_cast<int>(ticks));
            // never an engineer or a saboteur in an enemy list (11.2: the palace)
            for (int k = 0; k < e[14]; ++k) CHECK(e[47 + k] != kEngineer && T.units[e[47 + k]].specialBehavior != behaviour::kSaboteur);
        }
        CHECK(events == 12 && cost >= 7520 && cost <= 25770 && first >= 1000 && first <= 5500 && last <= 75000);
        CHECK(ours == 5);  // 4000, the guard, 20000, 60000 and the harvester
        std::printf("emperor campaign: E9 in its band - enemy credits %u, %d hunting deliveries worth %d from %d to %d\n", credits, events,
                    cost, first, last);
    }

    // --- The start: map, bases, power and purses, the palace, no Ordos palace.
    {
        auto w = make();
        for (int t = 0; t < 40; ++t) w->tick();
        CHECK(map.width == 100 && map.height == 110);
        CHECK(findBuilding(*w, kEmperor, kPalace) >= 0 && findBuilding(*w, kEmperor, kYardI) >= 0);
        CHECK(findBuilding(*w, 1, kPalaceH) >= 0 && findBuilding(*w, 0, kPalaceA) >= 0);
        for (int s = 0; s < 8; ++s) CHECK(findBuilding(*w, s, kPalaceO) < 0);
        int ourBuildings = 0, ourArmed = 0, sard = 0, enemyBuildings = 0, enemyArmed = 0, enemyValue = 0;
        const Side& p = w->sides()[kEmperor];
        for (int i = p.firstBuilding; i != -1; i = p.nextObject(i)) ++ourBuildings;
        for (int i = p.firstUnit; i != -1; i = p.nextObject(i)) {
            const auto& t = T.units[p.units[i].type];
            if (t.primaryWeapon != -1) ++ourArmed;
            sard += p.units[i].type == kSard;
        }
        CHECK(ourBuildings == 16 && ourArmed == 16 && sard == 6);
        for (int e : enemies) {
            const Side& sd = w->sides()[e];
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) ++enemyBuildings;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
                const auto& t = T.units[sd.units[i].type];
                if (t.primaryWeapon != -1) { ++enemyArmed; enemyValue += static_cast<int>(t.cost); }
            }
            // power to spare (200) and a purse over 400: the ported selling rule cannot fire (11.2)
            CHECK(sd.powerOutput >= sd.powerDemand + 200 && sd.cash + sd.spice >= 400);
        }
        CHECK(p.powerOutput >= p.powerDemand);  // our starting base has the power for its four turrets
        CHECK(enemyBuildings == 112 && enemyArmed == 39 && enemyValue >= 11760 && enemyValue <= 16500);
        CHECK(w->diplomacy(0, kEmperor) == 1 && w->diplomacy(kEmperor, 1) == 1 && w->diplomacy(2, kEmperor) == 1 &&
              w->diplomacy(4, kEmperor) == 1 && w->diplomacy(0, 1) == 0 && w->diplomacy(2, 4) == 0 && w->diplomacy(1, 4) == 0);
        CHECK(w->missionTimer() > 29900 && w->missionTimer() <= 30000);
        // The Guild's list: Sardaukar in the trike's slot, three in stock, at the template price.
        CHECK(p.starportTypes[0] == kSard && p.starportStock[kSard] == 3);
        std::printf("emperor campaign: E9 - start: our %d buildings / %d units, enemy %d buildings, %d armed units worth %d; power "
                    "%u/%u (us)\n", ourBuildings, ourArmed, enemyBuildings, enemyArmed, enemyValue, p.powerOutput, p.powerDemand);

        // How hard the Baron's Death Hand hits the palace (the computer player aims it at its best building).
        Side& h = w->sides()[1];
        int q = -1;
        for (int k = 0; k < 10; ++k)
            if (h.unitQueue[k].type == -1 && q < 0) q = k;
        const int pal = findBuilding(*w, kEmperor, kPalace);
        if (q >= 0 && pal >= 0) {
            h.unitQueue[q].type = kDeathHand;
            h.unitQueue[q].progress = kBuildDone;
            const Building& b = p.buildings[pal];
            const int hp0 = b.health;
            CHECK(w->orderSpecialWeapon(1, behaviour::kDeathHand, b.tileX + 1, b.tileY + 1));
            for (int t = 0; t < 1500 && findBuilding(*w, kEmperor, kPalace) == pal; ++t) w->tick();
            const int hp1 = findBuilding(*w, kEmperor, kPalace) == pal ? p.buildings[pal].health : 0;
            CHECK(hp1 > 0);  // one Death Hand does not end the mission
            std::printf("emperor campaign: E9 - a Death Hand on the palace leaves %d of %d hit points\n", hp1, hp0);
        }
    }

    // --- The stand on the full mission with an idle player: our first channels (5 Sardaukar at
    // 4000, the guard from 5000), the 12000 top-up, the first enemy shot; how long the palace holds.
    {
        auto w = make();
        Side& p = w->sides()[kEmperor];
        bool sardAt4000 = false, guardAt5000 = false;
        int stock11999 = -1, lostAt = -1;
        while (w->gameTicks() < 30000 && w->gameEndState() == GameEnd::None) {
            w->tick();
            if (w->gameTicks() == 4001) sardAt4000 = deliveryOf(*w, kEmperor, 56, 58, kSard, 5);
            if (w->gameTicks() == 5001) guardAt5000 = deliveryOf(*w, kEmperor, 56, 58, kSard, 3);
            if (w->gameTicks() == 11999) stock11999 = p.starportStock[kSard];
            if (w->gameTicks() == 12001) CHECK(p.starportStock[kSard] == std::min(5, stock11999 + 2) && hasMessage(*w, 9904));
        }
        if (w->gameEndState() == GameEnd::Lost) lostAt = static_cast<int>(w->gameTicks());
        CHECK(sardAt4000 && guardAt5000 && hasMessage(*w, 9901) && hasMessage(*w, 9902) && hasMessage(*w, 9903));
        std::printf("emperor campaign: E9 - full mission, idle player: %s\n",
                    lostAt > 0 ? ("lost at " + std::to_string(lostAt)).c_str() : "the palace stands at 30000");
    }

    // --- The joint assault (on a map with three buildings left per enemy side, computer players on,
    // so it runs fast): the clock at 0:00, the three heavy parties at 30001, the four march countdowns
    // 200 / 400 / 600 / 900 with strength 100, the strengths back at 33001.
    {
        auto w = make();
        for (int e : enemies) {
            stripBut(*w, e, 3);
            w->ai(e).b(1) = 1;
        }
        // (the hunting parties still land: the palace is kept whole by hand, this is a wiring test)
        auto healPalace = [&]() {
            const int pal = findBuilding(*w, kEmperor, kPalace);
            if (pal >= 0) w->sides()[kEmperor].buildings[pal].health = static_cast<std::int32_t>(T.buildings[kPalace].hitPoints);
        };
        while (w->gameTicks() < 30000 && w->gameEndState() == GameEnd::None) {
            w->tick();
            healPalace();
            if (w->gameTicks() == 22501) CHECK(hasMessage(*w, 9905));
            if (w->gameTicks() == 29999) CHECK(!hasMessage(*w, 9906) && w->missionTimer() > 0);
        }
        CHECK(w->gameEndState() == GameEnd::None && w->missionTimer() == 0);
        w->tick();  // 30001: the assault
        CHECK(hasMessage(*w, 9906) && w->extUiRequests().music == "SOLDAPPR.AUD");
        CHECK(deliveryOf(*w, 1, 52, 38, unitNamed("DEVASTATOR TANK"), 1) && deliveryOf(*w, 0, 31, 61, unitNamed("SONIC TANK"), 1) &&
              deliveryOf(*w, 2, 37, 70, unitNamed("DEVIATOR"), 1));
        const int want[5] = {400, 900, 600, 0, 200};
        for (int e : enemies) {
            const std::uint32_t c = w->ai(e).get<std::uint32_t>(0xf18);
            CHECK(c + 5 >= std::uint32_t(want[e]) && c <= std::uint32_t(want[e]) && w->ai(e).b(0xf3d) == 100);
        }
        w->tick();
        CHECK(w->missionTimer() == -1 || w->missionTimer() == 0);
        while (w->gameTicks() < 33001 && w->gameEndState() == GameEnd::None) { w->tick(); healPalace(); }
        CHECK(w->ai(4).b(0xf3d) == 70 && w->ai(0).b(0xf3d) == 60 && w->ai(2).b(0xf3d) == 60 && w->ai(1).b(0xf3d) == 60);
    }

    // --- The same timeline on a stripped map (the enemies reduced to one building each, so it runs
    // fast): the guard drops exactly eight times, the 60000 companies, the lift only with the port.
    for (const bool withPort : {true, false}) {
        auto w = make();
        for (int e : enemies) stripBut(*w, e, 1);
        Side& p = w->sides()[kEmperor];
        if (!withPort) {
            for (int i = p.firstBuilding; i != -1;) {
                const int n = p.nextObject(i);
                if (T.buildings[p.buildings[i].type].buildingGroup == T.buildings[47].buildingGroup) w->destroyBuilding(p.buildings[i], true);
                i = n;
            }
        }
        int guardDrops = 0, lift = 0, companies = 0;
        std::uint32_t lastDelivery = 0;
        while (w->gameTicks() < 62000 && w->gameEndState() == GameEnd::None) {
            w->tick();
            for (const Delivery& d : p.deliveries) {
                if (!d.active || d.time <= lastDelivery) continue;
                int n = 0, all = 0;
                for (std::uint8_t u : d.units) { n += u == kSard; all += u != 0xFF && u != 0xFE; }
                if (d.x == 56 && d.y == 58 && n == 3 && all == 3) ++guardDrops;
                if (d.x == 56 && d.y == 58 && n == 8) ++companies;
                if (d.type == 2 && all == 12) ++lift;
            }
            for (const Delivery& d : p.deliveries) if (d.active) lastDelivery = std::max(lastDelivery, d.time);
        }
        CHECK(w->gameEndState() == GameEnd::None);
        CHECK(guardDrops == 8 && companies == 1 && hasMessage(*w, 9912) && hasMessage(*w, 9907));
        CHECK(lift == (withPort ? 1 : 0) && hasMessage(*w, 9908) == withPort);
        std::printf("emperor campaign: E9 - stripped run %s the port: %d guard drops, the companies %d, the lift %d\n",
                    withPort ? "with" : "without", guardDrops, companies, lift);
        if (withPort) {  // the soft cap: every computer player builds at 400 from 100000
            while (w->gameTicks() < 100001 && w->gameEndState() == GameEnd::None) w->tick();
            for (int e : enemies) CHECK(w->ai(e).get<std::uint32_t>(0x1d2c) == 400);
        }
    }

    // --- The palace destroyed loses at once (with 9914); everything else destroyed loses too.
    {
        auto w = make();
        for (int t = 0; t < 100; ++t) w->tick();
        const int pal = findBuilding(*w, kEmperor, kPalace);
        CHECK(pal >= 0);
        if (pal >= 0) w->destroyBuilding(w->sides()[kEmperor].buildings[pal], true);
        for (int t = 0; t < 200 && w->gameEndState() == GameEnd::None; ++t) w->tick();
        CHECK(w->gameEndState() == GameEnd::Lost && hasMessage(*w, 9914));
        // no guard drop for a lost palace
        bool guard = false;
        for (const Delivery& d : w->sides()[kEmperor].deliveries) guard = guard || (d.active && d.x == 56 && d.y == 58);
        CHECK(!guard);
    }
    {
        auto w = make();
        for (int t = 0; t < 50; ++t) w->tick();
        destroyAll(*w, kEmperor);
        killAll(*w, kEmperor);
        for (int t = 0; t < 400 && w->gameEndState() == GameEnd::None; ++t) w->tick();
        CHECK(w->gameEndState() == GameEnd::Lost);
    }

    // --- The end: the four Houses removed -> the epilogue line (9913), and the win 450 ticks later.
    {
        auto w = make();
        int goneAt = -1, msgAt = -1, wonAt = -1;
        for (int t = 0; t < 4000 && w->gameEndState() == GameEnd::None; ++t) {
            if (t % 100 == 0 && goneAt < 0)
                for (int e : enemies) { destroyAll(*w, e); killAll(*w, e); }
            w->tick();
            bool any = false;
            for (int e : enemies) any = any || w->sides()[e].firstBuilding != -1 || w->sides()[e].firstUnit != -1;
            if (!any && goneAt < 0) goneAt = static_cast<int>(w->gameTicks());
            if (msgAt < 0 && hasMessage(*w, 9913)) msgAt = static_cast<int>(w->gameTicks());
            if (wonAt < 0 && w->gameEndState() == GameEnd::Won) wonAt = static_cast<int>(w->gameTicks());
        }
        CHECK(msgAt > 0 && wonAt > 0 && wonAt - msgAt >= 450 && wonAt - msgAt <= 452);
        CHECK(hasMessage(*w, 9909) && hasMessage(*w, 9910) && hasMessage(*w, 9911));
        std::printf("emperor campaign: E9 - the four Houses gone (last at %d): the epilogue at %d, won at %d\n", goneAt, msgAt, wonAt);
    }

    // --- Save / load across the assault (the clock running out, the march countdowns, the flags),
    // on the stripped map: saved at 29600, compared up to 31600.
    reportRoundTrip("E9V1 (Emperor campaign, across the joint assault)",
                    saveRoundTrip(
                        [&]() {
                            auto w = make();
                            for (int e : enemies) {
                                stripBut(*w, e, 3);
                                w->ai(e).b(1) = 1;  // the computer players stay on: the countdowns are part of the state
                            }
                            return w;
                        },
                        29600, 2000, [](World& ww, std::uint32_t step) { scriptedOrders(ww, 3, step); }));
#endif
}

// ---------------------------------------------------------------------------------------
// Multiplayer (docs/multiplayer.md): several human sides, the lockstep order stream, lobby rules,
// co-op.

// Each human side: attack the nearest enemy unit with one unit, move another (synthetic maps).
void duelOrders(World& w, int side, std::uint32_t step) {
    if (step % 40 != side * 7) return;
    const Side& me = w.sides()[side];
    int n = 0;
    for (int i = me.firstUnit; i != -1; i = me.nextObject(i), ++n) {
        const Unit& u = me.units[i];
        if (n % 2 == 0) {
            int best = 1 << 30, bs = -1, bi = -1;
            for (int s = 0; s < kMaxSides; ++s) {
                if (s == side || w.diplomacy(side, s) != 1) continue;
                const Side& es = w.sides()[s];
                for (int j = es.firstUnit; j != -1; j = es.nextObject(j)) {
                    const int d = std::abs(es.units[j].blockFromX - u.blockFromX) + std::abs(es.units[j].blockFromY - u.blockFromY);
                    if (d < best) { best = d; bs = s; bi = j; }
                }
            }
            if (bs >= 0) w.orderAttackUnit(side, i, bs, bi);
        } else {
            w.orderMove(side, i, std::clamp(u.blockFromX + static_cast<int>(step % 5) - 2, 0, w.width() - 1),
                        std::clamp(u.blockFromY + static_cast<int>(step % 3) - 1, 0, w.height() - 1));
        }
    }
}

void testMultiplayerSynthetic() {
    CombatFixture f;
    for (int t : {kTank, kInfantry, kTrike}) f.templates->bin.units[t].sightRadius = 3;  // (shroud planes)
    auto make = [&]() {
        auto w = f.world(32, 32);
        w->setHumanSides(0b011);
        w->setMpRules(mp_rules::kRallyPoints);
        for (int i = 0; i < 5; ++i) {
            w->addUnit(0, i % 2 ? kTank : kInfantry, 4 + i, 6, 4 + i, 6);
            w->addUnit(1, i % 2 ? kTrike : kTank, 20 + i, 22, 20 + i, 22);
            w->addUnit(2, kTank, 26, 4 + i, 26, 4 + i);  // a third side (no human)
        }
        return w;
    };
    {
        auto w = f.world(32, 32);
        w->setHumanSides(3);
        const int scout = w->addUnit(0, kTank, 4, 4, 4, 4);
        w->addUnit(1, kTank, 26, 26, 26, 26);
        CHECK(!w->outsideSight(0, 26, 26));
        w->setMpRules(mp_rules::kDynamicFog);
        CHECK(!w->outsideSight(0, 4, 4) && w->outsideSight(1, 4, 4));
        for (int i = 0; i < 10; ++i) w->tick();
        w->orderMove(0, scout, 15, 4);
        for (int i = 0; i < 600; ++i) w->tick();
        CHECK(w->shroudOf(0, 4, 4) == 0 && w->outsideSight(0, 4, 4));
        CHECK(!w->outsideSight(0, 15, 4) && w->outsideSight(1, 15, 4));
        w->sides()[0].units[scout].selected = true;
        CHECK(w->smartOrder(0, 26 * 32 + 16, 26 * 32 + 16, false, false) == SmartOrder::Move);
        (void)w->takeOrders();
        const auto hash = worldSyncHash(*w);
        w->setViewSide(1);
        CHECK(!w->outsideSight(26, 26) && worldSyncHash(*w) == hash);
        w->orderMove(0, scout, 4, 4);
        for (int i = 0; i < 600; ++i) w->tick();
        CHECK(!w->outsideSight(0, 4, 4));
    }
    {
        auto w = make();
        CHECK(w->multiplayer() && w->isHuman(0) && w->isHuman(1) && !w->isHuman(2) && w->mySide() == 0);
        CHECK(!w->ai(0).enabled() && !w->ai(1).enabled());  // a human side has no computer player
        // Side 1 has its own shroud plane, revealed around its own units only.
        for (int t = 0; t < 16; ++t) w->tick();
        CHECK(w->shroudOf(1, 22, 22) == 0 && (w->shroudOf(1, 5, 6) & 0xF) != 0);
        CHECK(w->shroudOf(0, 5, 6) == 0 && (w->shroudOf(0, 22, 22) & 0xF) != 0);
        // Speech is recorded per human side (SoundEvent::side).
        WorldTestAccess::mentat(*w, 1, "UNITLOST");
        WorldTestAccess::mentat(*w, 2, "UNITLOST");  // not human: nothing
        int tagged1 = 0, tagged2 = 0;
        for (const SoundEvent& e : w->soundEvents()) {
            tagged1 += e.side == 1;
            tagged2 += e.side == 2;
        }
        CHECK(tagged1 == 1 && tagged2 == 0);
        // swapViewShroud shows side 1's plane in Cell::shroud and swaps back.
        w->setViewSide(1);
        const std::uint8_t mine = w->cell(5, 6).shroud;
        w->swapViewShroud();
        CHECK(w->cell(22, 22).shroud == 0 && (w->cell(5, 6).shroud & 0xF) != 0);
        w->swapViewShroud();
        CHECK(w->cell(5, 6).shroud == mine);
        // The cursor reads the viewer's own shroud plane (Cell::shroud is mySide()'s): side 1 selects a
        // tank next to a side-2 enemy that only side 1 sees -> attack, not the shrouded-cell "move".
        w->addUnit(2, kTank, 22, 24, 22, 24);
        for (int t = 0; t < 4; ++t) w->tick();
        CHECK((w->shroudOf(0, 22, 24) & 0xF) == 1 && w->shroudOf(1, 22, 24) == 0);
        Side& s1 = w->sides()[1];
        for (int i = s1.firstUnit; i != -1; i = s1.nextObject(i)) s1.units[i].selected = true;
        SaveWriter canonical, snapshot;
        writeSyncAndSnapshot(*w, canonical, snapshot);
        CHECK(snapshot.data() == saveWorldState(*w));
        CHECK(fnv1a64(canonical.data()) == worldSyncHash(*w));
        render::CursorQuery cq;
        cq.side = 1;
        cq.overBattlefield = true;
        cq.worldX = 22 * 32 + 16;
        cq.worldY = 24 * 32 + 16;
        CHECK(render::pickCursor(*w, cq) == render::Cursor::Attack);
    }
    // The lockstep pair: both humans fight each other; scrambled arrival order, hashes compared.
    const PeerScript duel = [](World& w, int side, int, std::uint32_t step) { duelOrders(w, side, step); };
    const LockstepPairReport r = runLockstepPair(make, {0, 1}, 1200, 3, 50, duel);
    CHECK(r.ok && r.checks == 24 && r.orders > 0);
    std::printf("multiplayer: synthetic 2 humans lockstep: %s, %d orders, hash %016llx\n", r.ok ? "ok" : r.error.c_str(),
                r.orders, static_cast<unsigned long long>(r.finalHash));
    // Two runs give the same hash; a deliberate desync is caught.
    CHECK(runLockstepPair(make, {0, 1}, 1200, 3, 50, duel).finalHash == r.finalHash);
    const LockstepPairReport bad = runLockstepPair(make, {0, 1}, 1200, 3, 50, duel, 300);
    CHECK(!bad.ok && bad.divergedAt > 300);
    // Canonical order: the same tick's orders arriving in any order run identically.
    {
        auto a = make(), b = make();
        OrderStamper sa(0, 0), sb(0, 1);
        OrderStream streamA, streamB;
        for (std::uint32_t step = 0; step < 600; ++step) {
            duelOrders(*a, 0, step);
            duelOrders(*a, 1, step);  // (one world issues both, as hot-seat does)
            std::vector<StampedOrder> got = sa.collect(*a);
            // Re-stamp side 1's orders as player 1 (another peer) and feed b reversed.
            for (StampedOrder& o : got)
                if (o.side == 1) o.player = 1;
            streamA.add(got);
            std::reverse(got.begin(), got.end());
            for (const StampedOrder& o : got) streamB.add(o);
            (void)sb;
            stepWithStream(*a, streamA);
            stepWithStream(*b, streamB);
        }
        CHECK(worldStateHash(*a) == worldStateHash(*b));
        // The wire encoding round-trips.
        const auto all = streamA.all();
        const auto back = decodeOrders(encodeOrders(all));
        CHECK(back.size() == all.size() && encodeOrders(back) == encodeOrders(all));
    }
    // Save / load mid-game keeps the multiplayer state (planes, humans, rules): v11 tail.
    reportRoundTrip("multiplayer synthetic (2 humans)", saveRoundTrip(make, 400, 400, [](World& w, std::uint32_t step) {
        duelOrders(w, 0, step);
        duelOrders(w, 1, step);
    }, 50));
    {
        auto w = make();
        for (int t = 0; t < 100; ++t) w->tick();
        auto fresh = f.world(32, 32);  // a single-player world: the load must restore the multiplayer state
        loadWorldState(*fresh, saveWorldState(*w));
        CHECK(fresh->multiplayer() && fresh->isHuman(1) && fresh->mpRules() == mp_rules::kRallyPoints);
        CHECK(worldStateHash(*fresh) == worldStateHash(*w));
    }
    // Single player is untouched: no multiplayer tail, the old meaning of isHuman.
    {
        auto w = f.world(16, 16);
        CHECK(!w->multiplayer() && w->isHuman(0) && !w->isHuman(1) && w->humanMask() == 1);
    }
    // Lobby rules win over a peer's local settings; cheats are dropped.
    {
        auto w = make();
        w->rallyPointsEnabled = false;
        w->setModernMovement(true);
        w->setOrderUnitLimit(0);
        const std::int32_t cash = w->sides()[0].cash;
        w->orderCheatAddCredits(0, 5000);
        w->tick();
        CHECK(w->rallyPointsEnabled && !w->modernMovement() && w->orderUnitLimit() == kOrderUnitsOriginal);
        CHECK(w->sides()[0].cash == cash);
    }
    // Two peers with different local settings (written every frame) keep identical hashes.
    const LockstepPairReport rs = runLockstepPair(make, {0, 1}, 1200, 3, 50, [](World& w, int side, int player, std::uint32_t step) {
        if (player == 1) {
            w.rallyPointsEnabled = false;
            w.setModernMovement(true);
            w.setOrderUnitLimit(0);
            w.orderCheatSetCredits(side, 99999);
        }
        duelOrders(w, side, step);
    });
    CHECK(rs.ok && rs.finalHash == r.finalHash);
    // Co-op shared command: two players' orders interleaved on ONE side.
    const LockstepPairReport rc = runLockstepPair(make, {0, 0}, 1200, 3, 50, [](World& w, int side, int player, std::uint32_t step) {
        if (player == 0) duelOrders(w, side, step);
        else if (step % 60 == 30) {
            const Side& me = w.sides()[side];
            for (int i = me.firstUnit; i != -1; i = me.nextObject(i))
                w.orderMove(side, i, std::clamp(me.units[i].blockFromX + 1, 0, w.width() - 1), me.units[i].blockFromY);
        }
    });
    CHECK(rc.ok && rc.orders > 0);
    std::printf("multiplayer: co-op shared side (synthetic): %s, %d orders\n", rc.ok ? "ok" : rc.error.c_str(), rc.orders);
    // The game start description round-trips; players map to sides many-to-one.
    {
        MpStart s;
        s.map = "4PLAY1.MAP";
        s.seed = 77;
        s.rules = mp_rules::kExtendedQueue | mp_rules::kRallyPoints;
        s.players = {{"A", true, -1, 1, 3, 1, -1, 0}, {"B", true, 0, 2, 5, 1, -1, 1}, {"C", true, -1, 0, 2, 2, 4, 2},
                     {"AI", false, -1, 0, 0, 2, -1, -1}};
        CHECK(s.humanCount() == 3 && s.humanSideCount() == 2 && s.sideOf(1) == 0 && s.sideOf(2) == 1);
        const MpStart t = decodeStart(encodeStart(s));
        CHECK(encodeStart(t) == encodeStart(s) && t.players[2].spawn == 4);
        const SkirmishSetup k = skirmishSetupOf(s, nullptr);
        CHECK(k.humans.size() == 2 && k.aiPlayers == 1 && k.humans[0].house == 1 && k.humans[1].house == 0 &&
              k.aiTeams.size() == 1 && k.aiTeams[0] == 2 && k.mpRules == s.rules);
        // A free colour travels in MpStart (3 bytes RGB beside the preset index) into the SkirmishSetup.
        s.players[0].customRgb = 0x2850D0;
        s.players[0].color = formats::nearestPreset(0x2850D0);
        const MpStart u = decodeStart(encodeStart(s));
        CHECK(u.players[0].customRgb == 0x2850D0 && u.players[1].customRgb == 0 && u.players[0].color == s.players[0].color && encodeStart(u) == encodeStart(s));
        const SkirmishSetup k2 = skirmishSetupOf(u, nullptr);
        CHECK(k2.humans[0].customRgb == 0x2850D0 && k2.humans[1].customRgb == 0);
        CHECK(World::packPlayerColour(3, 0) == 3 && (World::packPlayerColour(3, 0x2850D0) & World::kCustomColourFlag));
    }
}


// ---------------------------------------------------------------------------------------
// Networked lockstep (docs/multiplayer.md Phase B): two NetSessions over the loopback transport
// with loss, duplication, latency and reordering - the real handshake, the real packets.

struct NetPairResult {
    bool connected = false, ok = false;
    std::uint32_t ticks[2] = {0, 0};
    std::uint64_t hash[2] = {0, 0};
    int checks[2] = {0, 0};
    bool desync[2] = {false, false};
    bool leftSeen = false;  // the host saw the client leave
    std::uint32_t movieTick[2][2] = {{0, 0}, {0, 0}};  // [peer][player]: the tick the peer saw that player's MovieDone
    bool movieDoneSeen[2][2] = {{false, false}, {false, false}};  // ns.movieDone(player) at the end
    std::uint64_t simMs = 0, sent = 0, dropped = 0;
    std::string error;
};

// `sabotageTick` > 0: the client alone runs one extra order then (the network check must catch it).
// `leaveTick` > 0: the client leaves then; the host plays on alone to `ticks`.
NetPairResult runNetPair(const WorldFactory& make, MpStart start, std::uint32_t ticks, const net::LinkConditions& cond,
                         const PeerScript& script, std::uint32_t sabotageTick = 0, std::uint32_t leaveTick = 0,
                         std::uint32_t seed = 7,
                         const std::function<void(int, net::NetSession&, World&)>& hook = {}) {
    NetPairResult res;
    net::LoopbackNetwork netw(seed);
    netw.setConditions(cond);
    net::LoopbackTransport th(netw), tc(netw);
    std::uint64_t now = 1000;
    netw.setTime(now);
    net::HostWait host(th, start, 0xABCDEFull);
    net::JoinWait join(tc, th.node(), "Client", 0xABCDEFull, now);
    for (int i = 0; i < 4000 && !(host.ready() && join.state() == net::JoinWait::State::Started); ++i) {
        now += 5;
        netw.setTime(now);
        host.poll(now);
        join.poll(now);
    }
    if (!host.ready() || join.state() != net::JoinWait::State::Started) {
        res.error = "handshake failed: " + join.error();
        return res;
    }
    res.connected = true;
    if (join.player() != 1 || join.start().players[1].name != "Client" || encodeStart(join.start()) != encodeStart(host.start())) {
        res.error = "the joiner got another start";
        return res;
    }
    std::array<std::unique_ptr<World>, 2> w{make(), make()};
    std::array<std::unique_ptr<net::NetSession>, 2> ns{std::make_unique<net::NetSession>(th, host.config(), now),
                                                       std::make_unique<net::NetSession>(tc, join.config(), now)};
    std::array<std::uint32_t, 2> scripted{0xFFFFFFFFu, 0xFFFFFFFFu};
    const std::uint64_t limit = now + std::uint64_t(ticks) * 60 + 60000;
    // Peer frames: the host every 4 ms, the client every 7 ms (different rates, different phases);
    // each frame runs up to 3 ticks (a peer that waited catches up).
    for (; now < limit; ++now) {
        netw.setTime(now);
        bool allDone = true;
        for (int k = 0; k < 2; ++k) {
            if (now % (k == 0 ? 4 : 7) != 0) {
                allDone = false;
                continue;
            }
            net::NetSession& s = *ns[k];
            World& ww = *w[k];
            s.poll(now);
            if (hook) hook(k, s, ww);
            const bool leaving = k == 1 && leaveTick > 0 && ww.gameTicks() >= leaveTick;
            if (leaving && s.state() == net::NetSession::State::Running) s.leave(now);
            for (int n = 0; n < 3 && ww.gameTicks() < ticks && s.canTick(ww); ++n) {
                if (scripted[k] != ww.gameTicks()) {  // the "UI": orders for its own side, once per shown tick
                    scripted[k] = ww.gameTicks();
                    script(ww, s.localSide(), k, ww.gameTicks());
                }
                s.collect(ww);
                if (k == 1 && sabotageTick > 0 && ww.gameTicks() + 1 == sabotageTick) {
                    const Side& sd = ww.sides()[s.localSide()];
                    for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
                        const Unit& u = sd.units[i];
                        if (ww.unitTemplate(u).specialBehavior != behaviour::kNone) continue;
                        s.sabotageNextTick(World::Order{World::Order::Move, s.localSide(), i,
                                                        u.blockFromX + (u.blockFromX < ww.width() / 2 ? 6 : -6), u.blockFromY});
                        break;
                    }
                }
                s.step(ww);
            }
            s.flush(now);
            for (const net::NetEvent& e : s.takeEvents()) {
                if (k == 0 && e.kind == net::NetEvent::Kind::PlayerLeft && e.player == 1) res.leftSeen = true;
                if (e.kind == net::NetEvent::Kind::MovieDone && e.player >= 0 && e.player < 2) res.movieTick[k][e.player] = static_cast<std::uint32_t>(e.x);
            }
            for (int pl = 0; pl < 2; ++pl) res.movieDoneSeen[k][pl] = s.movieDone(pl);
            const bool stopped = s.state() != net::NetSession::State::Running;
            const bool finished = ww.gameTicks() >= ticks && s.peersHave(ticks);
            if (!(stopped || finished) || (k == 1 && leaving && !s.leaveDone(now))) allDone = false;
        }
        const bool desyncAny = ns[0]->desync() || ns[1]->desync();
        if (desyncAny && ns[0]->desync() && ns[1]->desync()) break;  // both know
        if (allDone && !desyncAny) break;
    }
    for (int k = 0; k < 2; ++k) {
        res.ticks[k] = w[k]->gameTicks();
        res.hash[k] = worldSyncHash(*w[k]);
        res.checks[k] = ns[k]->syncChecks();
        res.desync[k] = ns[k]->desync() != nullptr;
    }
    res.simMs = now;
    res.sent = netw.sent();
    res.dropped = netw.dropped();
    res.ok = res.ticks[0] == ticks && (leaveTick > 0 || (res.ticks[1] == ticks && res.hash[0] == res.hash[1])) && !res.desync[0] &&
             !res.desync[1];
    return res;
}

// Co-op "Cutscenes: Together" (docs/multiplayer.md "Cutscenes"): the lobby's movie phase (one player done early:
// no start; all done: the host starts and everybody has the same start; a leaver does not block; Each / Off have no
// phase) and the end-of-mission MovieDone record (stamped: every peer sees it at the same tick; a leaver counts as done).
// Control groups are the local player's (render/control_groups.hpp): in a network game Ctrl+N must not write
// World state outside the order stream (the 2026-11 co-op desync at tick 12200: Unit::groupId is the AI's team
// field, saved and hashed). Two lockstep peers; co-op shared command with different groups on the same units;
// a reused pool slot does not inherit a group; single player keeps the original's Unit::groupId.
void testControlGroupsSync() {
    CombatFixture f;
    auto make = [&]() {
        auto w = f.world(32, 32);
        w->setHumanSides(0b011);
        for (int i = 0; i < 5; ++i) {
            w->addUnit(0, i % 2 ? kTank : kInfantry, 4 + i, 6, 4 + i, 6);
            w->addUnit(1, i % 2 ? kTrike : kTank, 20 + i, 22, 20 + i, 22);
        }
        return w;
    };
    auto selectFirst = [](World& w, int side, int n) {
        Side& me = w.sides()[side];
        int k = 0;
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) me.units[i].selected = k++ < n;
    };
    // Reference: both peers give the same orders, nobody touches groups.
    auto moves = [](World& w, int side, std::uint32_t step) {
        if (step % 150 != 40) return;
        for (int i : w.orderGroup(side)) {
            const Unit& u = w.sides()[side].units[i];
            w.orderMove(side, i, std::clamp(u.blockFromX + (step % 300 ? 2 : -2), 0, w.width() - 1), u.blockFromY);
        }
    };
    const LockstepPairReport ref = runLockstepPair(make, {0, 1}, 900, 3, 50, [&](World& w, int side, int, std::uint32_t step) {
        if (step == 100) selectFirst(w, side, 5);
        moves(w, side, step);
    });
    CHECK(ref.ok);
    // Peer 1 assigns groups (Ctrl+3 / Ctrl+4), selects them (3, 4) and orders the selected group: in sync, and
    // the same final world as the reference (the groups are not World state).
    std::array<render::ControlGroups, 2> cg;
    for (auto& c : cg) c.setUseWorld(false);
    bool peer1Grouped = false;
    const LockstepPairReport rg = runLockstepPair(make, {0, 1}, 900, 3, 50, [&](World& w, int side, int player, std::uint32_t step) {
        if (step == 100) selectFirst(w, side, 5);
        if (player == 1) {
            if (step == 60) { selectFirst(w, side, 2); cg[1].assign(w, side, 3); }
            if (step == 70) { selectFirst(w, side, 5); cg[1].assign(w, side, 4); }  // takes the first two out of 3
            if (step == 80) cg[1].select(w, side, 4);
            if (step == 100) {
                cg[1].select(w, side, 4);
                int n = 0;
                for (int i = w.sides()[side].firstUnit; i != -1; i = w.sides()[side].nextObject(i))
                    n += cg[1].groupOf(w.sides()[side].units[i]) == 4 && w.sides()[side].units[i].groupId == 0xFF;
                peer1Grouped = n == 5 && !cg[1].used(w, side, 3);
            }
        }
        moves(w, side, step);
    });
    CHECK(rg.ok && rg.finalHash == ref.finalHash && peer1Grouped);
    std::printf("control groups: one peer's Ctrl+N in a network game: %s (hash %016llx, reference %016llx)\n",
                rg.ok ? "in sync" : rg.error.c_str(), static_cast<unsigned long long>(rg.finalHash),
                static_cast<unsigned long long>(ref.finalHash));
    // The old way (Unit::groupId written by one peer's UI) is caught by the sync hash.
    const LockstepPairReport bad = runLockstepPair(make, {0, 1}, 900, 3, 50, [&](World& w, int side, int player, std::uint32_t step) {
        if (player == 1 && step == 60) w.sides()[side].units[w.sides()[side].firstUnit].groupId = 3;
        moves(w, side, step);
    });
    CHECK(!bad.ok && bad.divergedAt > 0);
    // Co-op shared command: both players group the same units differently, each keeps their own groups.
    std::array<render::ControlGroups, 2> cs;
    for (auto& c : cs) c.setUseWorld(false);
    std::array<bool, 2> own{};
    const LockstepPairReport rc = runLockstepPair(make, {0, 0}, 900, 3, 50, [&](World& w, int side, int player, std::uint32_t step) {
        if (step == 50) { selectFirst(w, side, 5); cs[player].assign(w, side, player == 0 ? 1 : 2); }
        if (step == 300) {
            cs[player].select(w, side, player == 0 ? 1 : 2);
            int mine = 0, other = 0;
            for (int i = w.sides()[side].firstUnit; i != -1; i = w.sides()[side].nextObject(i)) {
                const Unit& u = w.sides()[side].units[i];
                mine += cs[player].groupOf(u) == (player == 0 ? 1 : 2) && u.selected;
                other += cs[player].groupOf(u) == (player == 0 ? 2 : 1);
            }
            own[player] = mine == 5 && other == 0;
        }
        if (player == 0) moves(w, side, step);
    });
    CHECK(rc.ok && own[0] && own[1]);
    std::printf("control groups: co-op shared side, different groups on the same units: %s\n", rc.ok && own[0] && own[1] ? "ok" : "FAILED");
    // A freed slot taken by a new unit later does not inherit the group (Unit::bornTick).
    {
        auto w = make();
        for (int t = 0; t < 5; ++t) w->tick();
        render::ControlGroups g;
        g.setUseWorld(false);
        Side& me = w->sides()[0];
        const int slot = me.firstUnit;
        selectFirst(*w, 0, 1);
        g.assign(*w, 0, 7);
        CHECK(g.groupOf(me.units[slot]) == 7 && g.used(*w, 0, 7));
        me.units[slot].state = UnitState::None;
        me.freeObject(slot);
        w->tick();
        const int fresh = w->addUnit(0, kTank, 10, 10, 10, 10);
        CHECK(fresh == slot && me.units[slot].bornTick == w->gameTicks());
        CHECK(g.groupOf(me.units[slot]) == render::ControlGroups::kNone && !g.used(*w, 0, 7));
        // bornTick is saved (v12) and round-trips.
        auto back = make();
        loadWorldState(*back, saveWorldState(*w));
        CHECK(back->sides()[0].units[slot].bornTick == w->gameTicks() && worldStateHash(*back) == worldStateHash(*w));
    }
    // Single player: the original's Unit::groupId (SetUnitGroup 0x44b170), saved with the game.
    {
        auto w = f.world(32, 32);
        for (int i = 0; i < 3; ++i) w->addUnit(0, kTank, 4 + i, 6, 4 + i, 6);
        render::ControlGroups g;
        CHECK(g.usesWorld());
        selectFirst(*w, 0, 2);
        g.assign(*w, 0, 5);
        const Side& me = w->sides()[0];
        int inWorld = 0;
        for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) inWorld += me.units[i].groupId == 5;
        CHECK(inWorld == 2 && g.used(*w, 0, 5));
    }
    // "Sync day/night" (render only): the shared clock is a function of the tick and the lobby's start time.
    {
        using namespace render;
        const double len = cycleLength();
        CHECK(std::fabs(syncedCycleSeconds(kDayNightDay, 0) - 0.0) < 1e-9);
        CHECK(std::fabs(syncedCycleSeconds(kDayNightNight, 0) - 0.58 * len) < 1e-6);
        CHECK(std::fabs(syncedCycleSeconds(kDayNightDawn, 400, 0.5) - (0.92 * len + 400.5 / 20.0)) < 1e-6);
        const SceneLight night = sceneLight(TimeOfDay::Cycle, LightingStyle::Modern, syncedCycleSeconds(kDayNightNight, 200));
        const SceneLight day = sceneLight(TimeOfDay::Cycle, LightingStyle::Modern, syncedCycleSeconds(kDayNightDay, 200));
        const SceneLight fixedNight = sceneLight(TimeOfDay::Night, LightingStyle::Modern);
        const SceneLight fixedDay = sceneLight(TimeOfDay::Day, LightingStyle::Modern);
        CHECK(night.lamps == fixedNight.lamps && night.sun[0] == fixedNight.sun[0] && night.amb[2] == fixedNight.amb[2]);
        CHECK(day.lamps == fixedDay.lamps && day.sun[0] == fixedDay.sun[0] && night.sun[0] != day.sun[0]);
        MpStart s;
        s.map = "4PLAY1.MAP";
        s.players = {{"A", true, -1, 1, 3, 1, -1, 0}};
        s.dayNight = kDayNightNight;
        CHECK(decodeStart(encodeStart(s)).dayNight == kDayNightNight);
        s.dayNight = 9;
        bool threw = false;
        try { decodeStart(encodeStart(s)); } catch (const SaveError&) { threw = true; }
        CHECK(threw);
    }
}

void testCoopCutscenes() {
    net::LoopbackNetwork netw(5);
    net::LoopbackTransport t0(netw), t1(netw), t2(netw);
    std::uint64_t now = 1000;
    netw.setTime(now);
    net::LobbySettings set;
    set.mode = net::LobbyMode::CoopCampaign;
    set.mission = "A1V1.MAP";
    set.missionSide = 0;
    set.briefing = false;
    CHECK(set.cutscenes == game::CoopCutscenes::Together);  // the default for co-op missions
    net::LobbyPlayer hostRow;
    hostRow.name = "Host";
    net::LobbyHost host(t0, set, hostRow, 7);
    net::LobbyClient c1(t1, t0.node(), "Ann", 7, now), c2(t2, t0.node(), "Bob", 7, now);
    c1.autoReady = c2.autoReady = true;
    auto pump = [&](int ms) {
        for (int i = 0; i < ms / 5; ++i) {
            now += 5;
            netw.setTime(now);
            host.poll(now);
            c1.poll(now);
            c2.poll(now);
        }
    };
    pump(1500);
    CHECK(host.state().players.size() == 3 && net::lobbyBlocker(host.state()).empty());
    CHECK(c1.lobby().set.cutscenes == game::CoopCutscenes::Together);  // joiners see the rule
    // The rule travels in the start; Off / Each have no movie phase.
    host.edit().set.cutscenes = game::CoopCutscenes::Each;
    CHECK(!host.beginMovies() && !host.state().moviePhase);
    host.edit().set.cutscenes = game::CoopCutscenes::Off;
    CHECK(!host.beginMovies());
    host.edit().set.cutscenes = game::CoopCutscenes::Together;
    host.changed(false);
    pump(600);
    CHECK(host.beginMovies() && host.state().moviePhase);
    pump(600);
    CHECK(c1.lobby().moviePhase && c2.lobby().moviePhase);
    CHECK(!net::moviesComplete(host.state()) && net::moviesWaitingFor(host.state()).size() == 3);
    // One finishes (or skips) early: nobody starts.
    c1.mine().movieDone = true;
    c1.changed();
    host.hostMovieDone();
    pump(800);
    CHECK(!net::moviesComplete(host.state()) && net::moviesWaitingFor(host.state()) == std::vector<std::string>{"Bob"});
    // The host skips again and again (and tries to start) while Bob still watches: no start.
    for (int k = 0; k < 5; ++k) {
        host.hostMovieDone();
        CHECK(!host.start(7, 0) && !host.started());
        pump(100);
    }
    // A leaver counts as done: the phase completes without Bob.
    c2.leave();
    pump(1200);
    CHECK(host.state().players.size() == 2 && net::moviesComplete(host.state()));
    // A cancelled phase clears the marks.
    host.cancelMovies();
    pump(600);
    CHECK(!host.state().moviePhase && !c1.lobby().moviePhase && !c1.mine().movieDone);
    // A new phase with everybody done: the start carries the rule, the same for every peer.
    CHECK(host.beginMovies());
    pump(400);
    host.hostMovieDone();
    c1.mine().movieDone = true;
    c1.changed();
    pump(800);
    CHECK(net::moviesComplete(host.state()));
    CHECK(host.start(99, 0) && host.started());
    pump(600);
    CHECK(c1.state() == net::LobbyClient::State::Started);
    CHECK(host.gameStart().cutscenes == game::CoopCutscenes::Together && encodeStart(host.gameStart()) == encodeStart(c1.gameStart()));
    CHECK(decodeStart(encodeStart(host.gameStart())).cutscenes == game::CoopCutscenes::Together);

    // The start: both peers begin at tick 0 and end up with the same hash (the movie came before the start, no tick ran).
    // The end movie: MovieDone is stamped into the lockstep, so both peers see each record at the same tick.
    CombatFixture f;
    for (int t : {kTank, kInfantry, kTrike}) f.templates->bin.units[t].sightRadius = 3;
    auto make = [&]() {
        auto w = f.world(32, 32);
        w->setHumanSides(0b011);
        for (int i = 0; i < 4; ++i) {
            w->addUnit(0, i % 2 ? kTank : kInfantry, 4 + i, 6, 4 + i, 6);
            w->addUnit(1, i % 2 ? kTrike : kTank, 20 + i, 22, 20 + i, 22);
        }
        return w;
    };
    MpStart start;
    start.map = "SYNTH";
    start.cutscenes = CoopCutscenes::Together;
    start.players = {{"Host", true, -1, 0, 0, 0, -1, 0}, {"Slot", true, -1, 1, 1, 0, -1, 1}};
    start.inputDelay = 4;
    start.adaptiveDelay = false;
    start.syncEvery = 50;
    const PeerScript duel = [](World& w, int side, int, std::uint32_t step) { duelOrders(w, side, step); };
    {
        // Player 0 finishes its movie at tick 100, player 1 at tick 400 ("one peer finishes early").
        bool sent[2] = {false, false};
        const std::uint32_t at[2] = {100, 400};
        const NetPairResult r = runNetPair(make, start, 1000, {}, duel, 0, 0, 7, [&](int k, net::NetSession& s, World& w) {
            if (!sent[k] && w.gameTicks() >= at[k]) {
                s.sendMovieDone();
                sent[k] = true;
            }
        });
        CHECK(r.ok && r.hash[0] == r.hash[1] && r.ticks[0] == 1000);
        CHECK(r.movieTick[0][0] > 0 && r.movieTick[0][1] > r.movieTick[0][0] + 200);
        CHECK(r.movieTick[0][0] == r.movieTick[1][0] && r.movieTick[0][1] == r.movieTick[1][1]);  // the same tick everywhere
        CHECK(r.movieDoneSeen[0][0] && r.movieDoneSeen[0][1] && r.movieDoneSeen[1][0] && r.movieDoneSeen[1][1]);
        std::printf("co-op cutscenes: movie done seen at ticks %u / %u on both peers, hash %016llx\n", r.movieTick[0][0], r.movieTick[0][1],
                    static_cast<unsigned long long>(r.hash[0]));
    }
    {
        // Peer 1 never reports (it leaves at 300): peer 0 counts it as done and does not wait for ever.
        const NetPairResult r = runNetPair(make, start, 1500, {}, duel, 0, 300);
        CHECK(r.ok && r.leftSeen && r.movieDoneSeen[0][1] && !r.movieDoneSeen[0][0]);
    }
}

void testNetLoopback() {
    CombatFixture f;
    for (int t : {kTank, kInfantry, kTrike}) f.templates->bin.units[t].sightRadius = 3;
    auto make = [&]() {
        auto w = f.world(32, 32);
        w->setHumanSides(0b011);
        w->setMpRules(mp_rules::kRallyPoints);
        for (int i = 0; i < 5; ++i) {
            w->addUnit(0, i % 2 ? kTank : kInfantry, 4 + i, 6, 4 + i, 6);
            w->addUnit(1, i % 2 ? kTrike : kTank, 20 + i, 22, 20 + i, 22);
            w->addUnit(2, kTank, 26, 4 + i, 26, 4 + i);
        }
        return w;
    };
    MpStart start;
    start.map = "SYNTH";
    start.players = {{"Host", true, -1, 0, 0, 0, -1, 0}, {"Slot", true, -1, 1, 1, 0, -1, 1}};
    start.inputDelay = 4;
    start.adaptiveDelay = false;  // (the clean and the lossy run must run every order in the same tick)
    start.syncEvery = 50;
    const PeerScript duel = [](World& w, int side, int, std::uint32_t step) { duelOrders(w, side, step); };
    // The protocol messages round-trip.
    {
        const auto h = net::decodeHello(net::encodeHello({net::kNetProtocol, 99, "Ann"}));
        CHECK(h.protocol == net::kNetProtocol && h.rulesHash == 99 && h.name == "Ann");
        const auto s = net::decodeStartMsg(net::encodeStartMsg(1, start));
        CHECK(s.player == 1 && encodeStart(s.start) == encodeStart(start));
        CHECK(!net::messageType(std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6}));
    }
    // Clean network: the reference.
    const NetPairResult clean = runNetPair(make, start, 4000, {}, duel);
    CHECK(clean.ok && clean.checks[0] >= 70 && clean.checks[1] >= 70);
    // Bad network: 20 % loss, 10 % duplicates, 5..90 ms latency (reordering).
    net::LinkConditions bad;
    bad.loss = 0.2;
    bad.duplicate = 0.1;
    bad.minLatencyMs = 5;
    bad.maxLatencyMs = 90;
    const NetPairResult r = runNetPair(make, start, 4000, bad, duel);
    CHECK(r.ok && r.hash[0] == clean.hash[0]);
    std::printf("net loopback (synthetic): clean %s hash %016llx, %d checks; lossy %s hash %016llx, %d checks, %llu datagrams, %llu lost, %.1f s simulated\n",
                clean.ok ? "ok" : clean.error.c_str(), static_cast<unsigned long long>(clean.hash[0]), clean.checks[0],
                r.ok ? "ok" : r.error.c_str(), static_cast<unsigned long long>(r.hash[0]), r.checks[0],
                static_cast<unsigned long long>(r.sent), static_cast<unsigned long long>(r.dropped), (r.simMs - 1000) / 1000.0);
    // A deliberate desync over the network: both peers stop with Desync.
    const NetPairResult d = runNetPair(make, start, 4000, bad, duel, 1234);
    CHECK(!d.ok && d.desync[0] && d.desync[1] && d.ticks[0] < 1234 + 200 && d.ticks[1] < 1234 + 200);
    std::printf("net loopback: deliberate desync at 1234 caught: host stopped at %u, client at %u\n", d.ticks[0], d.ticks[1]);
    // The client leaves at 1500: the host plays on alone (the client's side idles).
    const NetPairResult lv = runNetPair(make, start, 3000, bad, duel, 0, 1500);
    CHECK(lv.ok && lv.leftSeen && lv.ticks[0] == 3000 && lv.ticks[1] >= 1500 && lv.ticks[1] < 1600);
    std::printf("net loopback: client left at %u, host went on to %u: %s\n", lv.ticks[1], lv.ticks[0], lv.ok && lv.leftSeen ? "ok" : "FAILED");
    // Handshake refusals: another protocol, another rules fingerprint, a full game.
    {
        net::LoopbackNetwork netw;
        net::LoopbackTransport th(netw), a(netw), b(netw), c(netw);
        net::HostWait host(th, start, 1);
        net::JoinWait ja(a, th.node(), "A", 2, 0);  // other data
        net::JoinWait jb(b, th.node(), "B", 1, 0);
        net::JoinWait jc(c, th.node(), "C", 1, 0);  // too many
        for (std::uint64_t t = 1; t < 2000; t += 10) {
            ja.poll(t);
            jb.poll(t);
            if (t > 500) jc.poll(t);
            host.poll(t);
        }
        CHECK(ja.state() == net::JoinWait::State::Rejected && ja.error().find("game data mismatch") != std::string::npos);
        CHECK(jb.state() == net::JoinWait::State::Started && host.ready());
        CHECK(jc.state() == net::JoinWait::State::Rejected);
        std::vector<std::uint8_t> v = net::encodeHello({net::kNetProtocol + 1, 1, "D"});
        th.send(a.node(), v);  // (any datagram)
        net::LoopbackTransport e(netw);
        e.send(th.node(), v);  // another version to a running host's transport -> a HostWait answers REJECT
        net::HostWait host2(th, start, 1);
        host2.poll(3000);
        int peer = -1;
        std::vector<std::uint8_t> got;
        bool versionRefused = false;
        while (e.receive(peer, got))
            if (net::messageType(got) == net::MsgType::Reject && net::decodeReject(got).find("version mismatch") != std::string::npos) versionRefused = true;
        CHECK(versionRefused);
    }
}

// Four human-controlled sides, identical spawn order, seed and tick-stamped commands on each run.
int benchmarkMinorErg(const std::string& data) {
    using namespace cell_flags;
    const std::string bin = data + "/bin";
    const std::string mapPath = formats::findFileNoCase(data + "/maps", "4PLAY1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_SPAWN.MIS");
    const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
    if (mapPath.empty() || misPath.empty() || tpPath.empty()) return 2;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto techPos = formats::loadTechPos(tpPath);
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    int tank = 0;
    while (tank < templates->bin.unitCount && templates->unitName(tank) != "HARKONNEN COMBAT TANK") ++tank;
    if (tank == templates->bin.unitCount) return 2;
    MpStart start;
    start.map = "4PLAY1.MAP";
    start.seed = 4242;
    start.rules |= mp_rules::kModernMovement;
    for (int s = 0; s < 4; ++s) start.players.push_back({"P", true, s, s % 3, s, 0, s, s});
    for (bool choke : {true, false}) {
        auto world = std::make_unique<World>(map, mis, tileAtr, tileData, rules, skirmishSetupOf(start, &techPos));
        auto& w = *world;
        if (!w.modernMovement() || w.humanMask() != 15) return 4;
        const int cx = w.width() / 2, cy = w.height() / 2;
        if (choke) { // Controlled two-cell passage on the original terrain.
            for (int y = 0; y < w.height(); ++y) w.cell(cx, y).flags &= ~kDriveOn;
            for (int y : {cy, cy + 1}) w.cell(cx, y).flags |= kDriveOn;
        }
        std::array<std::vector<int>, 4> armies;
        for (int s = 0; s < 4; ++s) {
            const int dx = (s & 1) ? 1 : -1, dy = (s & 2) ? 1 : -1;
            for (int y = 1; y < cy - 1 && armies[s].size() < 64; ++y)
                for (int x = 4; x < cx - 1 && armies[s].size() < 64; ++x) {
                    const int tx = cx + dx * x, ty = cy + dy * y;
                    const auto flags = w.cell(tx, ty).flags;
                    if (!(flags & kDriveOn) || (flags & (kBuilding | kAnyUnit))) continue;
                    const int id = w.addUnit(s, tank, tx, ty, tx, ty);
                    if (id >= 0) armies[s].push_back(id);
                }
            if (armies[s].size() != 64) return 3;
        }
        struct Sample { double ms; BattleProfile phases; };
        std::vector<Sample> samples;
        for (int tick = 0; tick < 600; ++tick) {
            if (tick == 0 || tick == 240) {
                for (int s = 0; s < 4; ++s) for (int i = 0; i < 64; ++i) {
                    const int id = armies[s][i];
                    if (!w.sides()[s].units[id].alive) continue;
                    if (choke) w.orderMove(s, id, cx + ((s & 1) ? -6 : 6), cy + (i % 3));
                    else {
                        const int enemy = s ^ 2;
                        const int target = armies[enemy][i];
                        if (w.sides()[enemy].units[target].alive) w.orderAttackUnit(s, id, enemy, target);
                    }
                }
            }
            BattleProfile phases;
            BattleProfile::active = &phases;
            const auto begin = std::chrono::steady_clock::now();
            w.tick();
            const auto elapsed = std::chrono::steady_clock::now() - begin;
            BattleProfile::active = nullptr;
            samples.push_back({std::chrono::duration<double, std::milli>(elapsed).count(), phases});
        }
        std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return a.ms < b.ms; });
        Sample slow{};
        const auto count = samples.size() / 100;
        for (auto it = samples.end() - count; it != samples.end(); ++it) {
            slow.ms += it->ms;
            slow.phases.routeMs += it->phases.routeMs;
            slow.phases.avoidanceMs += it->phases.avoidanceMs;
            slow.phases.targetMs += it->phases.targetMs;
        }
        std::printf("4PLAY1 %s 256 tanks, p99=%.3f ms, slowest 1%% mean=%.3f route=%.3f avoidance=%.3f target=%.3f hash=%016llx\n",
            choke ? "passage" : "two fronts", samples[samples.size()-count-1].ms, slow.ms/count,
            slow.phases.routeMs/count, slow.phases.avoidanceMs/count, slow.phases.targetMs/count,
            static_cast<unsigned long long>(worldSyncHash(w)));
    }
    return 0;
}

void testMultiplayerSkirmish() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = std::getenv("D2K_SKIRMISH_TEST_DATA") ? std::getenv("D2K_SKIRMISH_TEST_DATA") : D2K_GAME_DATA_DIR, bin = data + "/bin";
    const std::string mapPath = formats::findFileNoCase(data + "/maps", "4PLAY1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_SPAWN.MIS");
    const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
    if (mapPath.empty() || misPath.empty() || tpPath.empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const auto techPos = formats::loadTechPos(tpPath);
    const auto map = formats::loadMap(mapPath);
    const auto mis = formats::loadMis(misPath);
    const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
    MpStart start;
    start.map = "4PLAY1.MAP";
    start.seed = 4242;
    start.techLevel = 7;
    start.crates = true;
    start.rules = mp_rules::kRallyPoints | mp_rules::kExtendedQueue;
    start.adaptiveDelay = false;  // (compared with the in-process pair at a fixed delay of 6)
    start.players = {{"P1", true, -1, 0, 0, 0, -1, 0}, {"P2", true, -1, 1, 1, 0, -1, 1}, {"AI", false, -1, 0, 0, 0, -1, -1}};
    auto makeFor = [&](const MpStart& s) {
        return [&, s]() { return std::make_unique<World>(map, mis, tileAtr, tileData, rules, skirmishSetupOf(s, &techPos)); };
    };
    {
        net::LobbyState lobby;
        lobby.set.map = start.map;
        lobby.set.techLevel = 7;
        lobby.set.unitCount = 3;
        lobby.players.resize(2);
        lobby.players[1].house = 3;
        auto imperial = net::startFromLobby(lobby, 4242);
        auto w = makeFor(imperial)();
        auto& sd = w->sides()[1];
        CHECK(sd.house == 3 && w->isHuman(1));
        int count = 0, mcvs = 0;
        for (int i = sd.firstUnit; i >= 0; i = sd.nextObject(i)) {
            ++count;
            mcvs += w->unitTemplate(sd.units[i]).specialBehavior == behaviour::kMcv;
        }
        CHECK(mcvs == 1 && count > 1);
        auto building = [&](const char* name) {
            for (int i = 0; i < templates->bin.buildingCount; ++i)
                if (templates->buildingName(i) == name) return i;
            return -1;
        };
        int x = 4;
        for (auto name : {"IMPERIAL CONSTRUCTION YARD", "HARKONNEN WIND TRAP", "HARKONNEN REFINERY",
                          "HARKONNEN BARRACKS", "HARKONNEN OUTPOST", "IMPERIAL HEAVY FACTORY", "HARKONNEN RESEARCH CENTRE"}) {
            const int type = building(name);
            CHECK(type >= 0);
            if (type < 0) return;
            w->addBuilding(1, type, x, 6, false);
            x += 4;
        }
        sd.upgrades[templates->bin.buildings[building("IMPERIAL HEAVY FACTORY")].buildingGroup] = 1;
        w->updateIcons(1);
        const int palace = building("IMPERIAL PALACE");
        CHECK(palace >= 0 && w->orderBuildBuilding(1, palace));
        if (palace < 0) return;
        w->addBuilding(1, palace, x, 6, false);
        w->updateIcons(1);
        bool recruits = false;
        for (const auto& option : w->buildableUnits(1))
            if (templates->unitName(option.type) == "SARDAUKAR") recruits = w->orderBuildUnit(1, option.type);
        CHECK(recruits);
        std::printf("4PLAY1 Imperial lobby: %d starting units, %d MCV, Sardaukar recruitment %s\n", count, mcvs, recruits ? "ok" : "failed");
    }
    const WorldFactory make = makeFor(start);
    {
        auto w = make();
        CHECK(w->multiplayer() && w->humanMask() == 0b011 && w->mySide() == 0);
        CHECK(!w->ai(0).enabled() && !w->ai(1).enabled() && w->ai(2).enabled());  // humans: no computer player
        CHECK(w->sides()[0].cash == 5000 && w->sides()[1].cash == 5000 && w->sides()[2].cash == 10500);
        CHECK(w->sides()[0].house == 0 && w->sides()[1].house == 1 && w->playerColor(1) == 1);
        int mcvs = 0;
        for (int s = 0; s < 3; ++s)
            for (int i = w->sides()[s].firstUnit; i != -1; i = w->sides()[s].nextObject(i))
                mcvs += w->unitTemplate(w->sides()[s].units[i]).specialBehavior == behaviour::kMcv;
        CHECK(mcvs == 3);
    }
    const PeerScript own = [](World& w, int side, int, std::uint32_t step) { mpScriptedOrders(w, side, step); };
    const LockstepPairReport r = runLockstepPair(make, {0, 1}, 4000, 6, 100, own);
    CHECK(r.ok && r.checks == 40);
    std::printf("multiplayer: 4PLAY1 2 humans + AI lockstep: %s, %d ticks, %d orders, hash %016llx\n",
                r.ok ? "ok" : r.error.c_str(), r.ticks, r.orders, static_cast<unsigned long long>(r.finalHash));
    {  // the humans actually played: both deployed and built
        auto w = make();
        OrderStamper st(0);
        OrderStream stream;
        for (std::uint32_t step = 0; step < 4000; ++step) {
            mpScriptedOrders(*w, 0, step);
            mpScriptedOrders(*w, 1, step);
            stream.add(st.collect(*w));
            stepWithStream(*w, stream);
        }
        CHECK(w->sides()[0].buildingsBuilt > 1 && w->sides()[1].buildingsBuilt > 1);
        std::printf("  humans built %d / %d buildings, %d / %d units\n", w->sides()[0].buildingsBuilt,
                    w->sides()[1].buildingsBuilt, w->sides()[0].unitsBuilt, w->sides()[1].unitsBuilt);
    }
    reportRoundTrip("4PLAY1 multiplayer (2 humans + AI)", saveRoundTrip(make, 2500, 2500, [](World& w, std::uint32_t step) {
        mpScriptedOrders(w, 0, step);
        mpScriptedOrders(w, 1, step);
    }));
    {  // Over the (lossy) loopback network: the same game, the same hash as the in-process pair.
        net::LinkConditions bad;
        bad.loss = 0.15;
        bad.duplicate = 0.05;
        bad.minLatencyMs = 10;
        bad.maxLatencyMs = 70;
        const NetPairResult n = runNetPair(make, start, 4000, bad, own);
        CHECK(n.ok && n.hash[0] == r.finalHash && n.checks[0] >= 35);
        std::printf("net loopback 4PLAY1: %s, hash %016llx (pair %016llx), %d checks, %llu datagrams (%llu lost)\n",
                    n.ok ? "ok" : n.error.c_str(), static_cast<unsigned long long>(n.hash[0]), static_cast<unsigned long long>(r.finalHash),
                    n.checks[0], static_cast<unsigned long long>(n.sent), static_cast<unsigned long long>(n.dropped));
    }
    // Co-op shared command: players 0 and 1 both command side 0.
    MpStart coop = start;
    coop.players[1].side = 0;
    const LockstepPairReport rc = runLockstepPair(makeFor(coop), {0, 0}, 3000, 6, 100, [](World& w, int side, int player, std::uint32_t step) {
        if (player == 0) mpScriptedOrders(w, side, step);
        else coopPartnerOrders(w, side, step);
    });
    CHECK(rc.ok);
    std::printf("multiplayer: 4PLAY1 co-op shared side: %s, %d orders\n", rc.ok ? "ok" : rc.error.c_str(), rc.orders);
#endif
}

// Co-op "take an ally": a campaign mission with an allied side switched to human; the mission's
// player stays scriptSide / mySide, the ally loses its computer player, the game stays in lockstep.
void testCoopTakeAlly() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    const char* houses = "AHO";
    for (int h = 0; h < 3; ++h)
        for (int m = 1; m <= 9; ++m) {
            const std::string name = std::string(1, houses[h]) + std::to_string(m) + "V1";
            const std::string mapPath = formats::findFileNoCase(data + "/Missions", name + ".MAP");
            const std::string misPath = formats::findFileNoCase(data + "/maps", "_" + name + ".MIS");
            const std::string iniPath = formats::findFileNoCase(data + "/Missions", name + ".ini");
            if (mapPath.empty() || misPath.empty() || iniPath.empty()) continue;
            const int player = formats::loadMissionIni(iniPath).sideId;
            if (player < 0) continue;
            const auto map = formats::loadMap(mapPath);
            const auto mis = formats::loadMis(misPath);
            const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
            auto probe = std::make_unique<World>(map, mis, tileAtr, tileData, rules, player);
            int ally = -1;
            for (int s = 0; s < kMaxSides && ally < 0; ++s) {
                const Side& S = probe->sides()[s];
                if (s == player || probe->diplomacy(s, player) != 0 || probe->diplomacy(player, s) != 0) continue;
                int units = 0;
                for (int i = S.firstUnit; i != -1; i = S.nextObject(i))
                    units += probe->unitTemplate(S.units[i]).specialBehavior == behaviour::kNone;
                if (units >= 2) ally = s;
            }
            if (ally < 0) continue;
            const WorldFactory make = [&, player, ally]() {
                auto w = std::make_unique<World>(map, mis, tileAtr, tileData, rules, player);
                w->setHumanSides(static_cast<std::uint8_t>((1u << player) | (1u << ally)), true);
                return w;
            };
            {
                auto w = make();
                CHECK(w->mySide() == player && w->scriptSide() == player && w->isHuman(ally) && !w->ai(ally).enabled());
                CHECK(!w->skirmish && w->gameEndState(ally) == GameEnd::None);
            }
            const LockstepPairReport r = runLockstepPair(make, {player, ally}, 3000, 6, 100,
                                                         [](World& w, int side, int, std::uint32_t step) { scriptedOrders(w, side, step); });
            CHECK(r.ok && r.checks == 30);
            std::printf("multiplayer: co-op take an ally in %s (player side %d, ally side %d): %s, %d orders\n", name.c_str(),
                        player, ally, r.ok ? "ok" : r.error.c_str(), r.orders);
            reportRoundTrip((name + " co-op ally").c_str(), saveRoundTrip(make, 1500, 1500, [player, ally](World& w, std::uint32_t step) {
                scriptedOrders(w, player, step);
                scriptedOrders(w, ally, step);
            }));
            return;  // one mission is enough
        }
    std::printf("(no campaign mission with an allied side found: co-op ally test skipped)\n");
#endif
}

// ---------------------------------------------------------------------------------------
// Phase C (docs/multiplayer.md): the lobby over the loopback, lobby starts of co-op games, stamped
// pause records and the AI takeover of a leaver's side - N NetSessions, the real lobby protocol.

struct NetGroupPlan {
    std::uint32_t ticks = 2000;
    int pauseBy = -1;               // this player pauses at pauseTick (resumes resumeAfterMs later; 0 = never)
    std::uint32_t pauseTick = 0;
    std::uint64_t resumeAfterMs = 60;
    std::function<int(int player)> vote;  // a consent request: 1 yes, 2 no, 0 no answer (answered 30 ms later)
    // Orders while paused: this player issues one Stop order (the marker) for its first unit once paused.
    int pausedOrderBy = -1;
    int leaver = -1;                // this player leaves at leaveTick
    std::uint32_t leaveTick = 0;
    int saveBy = -1;                // this player asks for a save at saveTick
    std::uint32_t saveTick = 0;
    // Resume a saved game: the save's world section (every peer loads it over make(start)), its resume start
    // and content hash; the lobby rows take the seats in row order.
    std::vector<std::uint8_t> resumeWorld;
    std::optional<MpStart> resume;
    std::uint64_t resumeHash = 0;
    net::LinkConditions cond;
    PeerScript script;
};
struct NetGroupResult {
    bool ok = false;
    std::string error;
    MpStart start;
    std::vector<std::uint32_t> ticks, pausedAt, resumedAt, takeoverAt, declinedAt, requestedAt;
    std::vector<std::uint64_t> resumedMs;  // the clock when the pause ended there
    std::uint64_t pausedMs = 0;            // the clock when the first peer paused
    std::vector<std::uint64_t> hash;
    std::vector<int> checks;
    std::vector<bool> aiOn;  // the leaver's side has a computer player at the end
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> delays;  // per peer: (tick, delay) changes
    std::vector<std::pair<int, int>> lastRiseLinks;
    std::vector<std::uint32_t> savedAt;              // per peer: the tick the save was taken after
    std::vector<std::vector<std::uint8_t>> savedWorld;
    std::vector<MpStart> savedStart;
    std::vector<Replay> replays;                     // per peer (endHash filled)
    std::vector<std::uint32_t> markerTick;           // per peer: the tick the paused order (Stop) ran in
};

// `humans` players join a LobbyHost (row 0 = the host) over the loopback, `computers` computer rows
// are added, everyone is ready, the host starts; then the lockstep (a mesh) runs `plan.ticks` ticks.
NetGroupResult runNetGroup(const std::function<std::unique_ptr<World>(const MpStart&)>& make, net::LobbySettings set, int humans,
                           int computers, const NetGroupPlan& plan, std::uint32_t seed = 4242) {
    NetGroupResult res;
    net::LoopbackNetwork netw(11);
    netw.setConditions(plan.cond);
    std::vector<std::unique_ptr<net::LoopbackTransport>> tr;
    for (int k = 0; k < humans; ++k) tr.push_back(std::make_unique<net::LoopbackTransport>(netw));
    std::uint64_t now = 1000;
    netw.setTime(now);
    if (plan.resume) {
        set.saveHash = plan.resumeHash;
        set.saveTitle = "test save";
        set.saveTick = plan.resume->startTick;
        set.saveSeats = net::savedSeatsOf(*plan.resume);
    }
    net::LobbyPlayer hostRow;
    hostRow.name = "Host";
    hostRow.haveSave = plan.resume.has_value();
    net::LobbyHost host(*tr[0], set, hostRow, 0x1234);
    if (plan.resume) host.edit().loaded = *plan.resume;
    for (int c = 0; c < computers; ++c) host.addComputer();
    std::vector<std::unique_ptr<net::LobbyClient>> cl;
    for (int k = 1; k < humans; ++k) {
        cl.push_back(std::make_unique<net::LobbyClient>(*tr[static_cast<std::size_t>(k)], tr[0]->node(), "P" + std::to_string(k + 1), 0x1234, now));
        cl.back()->autoReady = true;
        cl.back()->setPeerResolver(net::loopbackPeer);
    }
    bool started = false, saveMarked = false;
    for (int i = 0; i < 4000 && !started; ++i) {
        now += 5;
        netw.setTime(now);
        host.poll(now);
        for (auto& c : cl) {
            c->poll(now);
            if (plan.resume && c->state() == net::LobbyClient::State::InLobby && !c->mine().haveSave) {
                c->mine().haveSave = true;  // (the platform finds its copy by the content hash)
                c->changed();
                saveMarked = true;
            }
        }
        (void)saveMarked;
        if (!host.started() && net::lobbyBlocker(host.state()).empty() && static_cast<int>(host.state().players.size()) == humans + computers)
            host.start(seed, 0);
        started = host.started();
        for (auto& c : cl) started = started && c->state() == net::LobbyClient::State::Started;
    }
    if (!started) {
        res.error = "lobby start failed: " + net::lobbyBlocker(host.state());
        return res;
    }
    res.start = host.gameStart();
    for (auto& c : cl)
        if (encodeStart(c->gameStart()) != encodeStart(res.start)) {
            res.error = "a client got another start";
            return res;
        }
    std::vector<std::unique_ptr<World>> w;
    std::vector<std::unique_ptr<net::NetSession>> ns;
    for (int k = 0; k < humans; ++k) {
        w.push_back(make(res.start));
        if (!plan.resumeWorld.empty()) loadWorldState(*w.back(), plan.resumeWorld);
        ns.push_back(std::make_unique<net::NetSession>(*tr[static_cast<std::size_t>(k)], k == 0 ? host.config() : cl[static_cast<std::size_t>(k - 1)]->config(), now));
    }
    const auto n = static_cast<std::size_t>(humans);
    std::vector<std::uint32_t> scripted(n, 0xFFFFFFFFu);
    res.pausedAt.assign(n, 0);
    res.resumedAt.assign(n, 0);
    res.resumedMs.assign(n, 0);
    res.takeoverAt.assign(n, 0);
    res.declinedAt.assign(n, 0);
    res.requestedAt.assign(n, 0);
    res.delays.assign(n, {});
    res.savedAt.assign(n, 0);
    res.savedWorld.assign(n, {});
    res.savedStart.assign(n, MpStart{});
    res.markerTick.assign(n, 0);
    std::vector<std::uint64_t> voteAt(n, 0);
    std::uint64_t resumeAt = 0;
    bool pauseAsked = false, saveAsked = false, markerSent = false;
    int markerUnit = -1;
    const std::uint64_t limit = now + std::uint64_t(plan.ticks) * 60 + 120000;
    for (; now < limit; ++now) {
        netw.setTime(now);
        bool allDone = true;
        for (std::size_t k = 0; k < n; ++k) {
            if (now % (4 + 3 * k) != 0) {
                allDone = false;
                continue;
            }
            net::NetSession& s = *ns[k];
            World& ww = *w[k];
            s.poll(now);
            const bool isLeaver = static_cast<int>(k) == plan.leaver;
            if (isLeaver && ww.gameTicks() >= plan.leaveTick && s.state() == net::NetSession::State::Running) s.leave(now);
            // Orders while paused (the marker): the pauser stops its first unit once, during the pause.
            if (static_cast<int>(k) == plan.pausedOrderBy && s.paused() && !markerSent) {
                const Side& sd = ww.sides()[s.localSide()];
                markerUnit = sd.firstUnit;
                if (markerUnit >= 0) ww.orderStop(s.localSide(), markerUnit);
                s.collect(ww);
                markerSent = true;
            }
            for (int m = 0; m < 3 && ww.gameTicks() < plan.ticks && s.canTick(ww); ++m) {
                if (scripted[k] != ww.gameTicks()) {
                    scripted[k] = ww.gameTicks();
                    if (plan.script) plan.script(ww, s.localSide(), static_cast<int>(k), ww.gameTicks());
                }
                if (static_cast<int>(k) == plan.pauseBy && !pauseAsked && ww.gameTicks() == plan.pauseTick) pauseAsked = s.requestPause();
                if (static_cast<int>(k) == plan.saveBy && !saveAsked && ww.gameTicks() == plan.saveTick) saveAsked = s.requestSave();
                s.collect(ww);
                s.step(ww);
                for (const StampedOrder& o : s.lastTickOrders())
                    if (markerSent && o.order.kind == World::Order::Stop && static_cast<int>(o.player) == plan.pausedOrderBy && o.order.unitIndex == markerUnit &&
                        res.markerTick[k] == 0)
                        res.markerTick[k] = ww.gameTicks();
            }
            s.flush(now);
            for (const net::NetEvent& e : s.takeEvents()) {
                if (e.kind == net::NetEvent::Kind::Paused) {
                    res.pausedAt[k] = ww.gameTicks();
                    if (!res.pausedMs) res.pausedMs = now;
                    if (e.player == static_cast<int>(k) && plan.resumeAfterMs > 0) resumeAt = now + plan.resumeAfterMs;
                }
                if (e.kind == net::NetEvent::Kind::Resumed) {
                    res.resumedAt[k] = ww.gameTicks();
                    res.resumedMs[k] = now;
                }
                if (e.kind == net::NetEvent::Kind::AiTakeover) res.takeoverAt[k] = static_cast<std::uint32_t>(e.x);
                if (e.kind == net::NetEvent::Kind::PauseDeclined) res.declinedAt[k] = static_cast<std::uint32_t>(e.x);
                if (e.kind == net::NetEvent::Kind::PauseRequested) {
                    res.requestedAt[k] = static_cast<std::uint32_t>(e.x);
                    if (plan.vote && e.player != static_cast<int>(k)) voteAt[k] = now + 30;
                }
                if (e.kind == net::NetEvent::Kind::DelayChanged) res.delays[k].emplace_back(static_cast<std::uint32_t>(e.y), static_cast<std::uint32_t>(e.x));
                if (e.kind == net::NetEvent::Kind::SaveGame) {
                    res.savedAt[k] = ww.gameTicks();
                    res.savedWorld[k] = saveWorldState(ww);
                    res.savedStart[k] = s.resumeStart();
                    s.saveDone();
                }
            }
            if (voteAt[k] && now >= voteAt[k]) {
                const int v = plan.vote(static_cast<int>(k));
                if (v == 1 || v == 2) s.votePause(v == 1);
                voteAt[k] = 0;
            }
            if (resumeAt && now >= resumeAt && static_cast<int>(k) == plan.pauseBy) {
                s.requestResume();
                resumeAt = 0;
            }
            const bool stopped = s.state() != net::NetSession::State::Running;
            const bool finished = ww.gameTicks() >= plan.ticks && s.peersHave(plan.ticks);
            if (isLeaver) {
                if (!s.leaveDone(now)) allDone = false;
            } else if (!(stopped || finished)) {
                allDone = false;
            }
        }
        if (allDone) break;
    }
    res.ok = true;
    for (std::size_t k = 0; k < n; ++k) {
        res.ticks.push_back(w[k]->gameTicks());
        res.hash.push_back(worldSyncHash(*w[k]));
        res.checks.push_back(ns[k]->syncChecks());
        res.lastRiseLinks.push_back(ns[k]->lastDelayRiseLink());
        res.aiOn.push_back(plan.leaver >= 0 && w[k]->ai(res.start.sideOf(plan.leaver)).enabled());
        Replay rp = ns[k]->replay();
        rp.endHash = worldSyncHash(*w[k]);
        rp.startWorld = plan.resumeWorld;
        rp.startWorldVersion = plan.resumeWorld.empty() ? 0 : kSaveVersion;
        res.replays.push_back(std::move(rp));
        if (ns[k]->desync()) res.ok = false, res.error = "desync: " + ns[k]->desync()->detail;
        if (static_cast<int>(k) == plan.leaver) continue;
        if (w[k]->gameTicks() != plan.ticks) res.ok = false, res.error = "peer " + std::to_string(k) + " stopped at " + std::to_string(w[k]->gameTicks());
        const std::size_t ref = plan.leaver == 0 ? 1 : 0;
        if (res.hash[k] != res.hash[ref]) res.ok = false, res.error = "different final hashes";
    }
    return res;
}

// Frame stability with a slow peer (docs/multiplayer.md "Adaptive input delay and pacing"): two NetSessions run
// the Session's frame loop (fixed 16 ms frames, tick accumulator x paceFactor, canTick/step, flush) on a virtual
// clock; peer 1 stalls for 40 ms every 90 ticks. Peer 0's frame must never block (its real cost per frame is
// measured: no frame longer than 2x the 16.7 ms target), never run a burst of ticks, and the pacing must
// keep the number of frames that wait for the slow peer low.
void testNetFrameStability() {
    CombatFixture f;
    for (int t : {kTank, kInfantry, kTrike}) f.templates->bin.units[t].sightRadius = 3;
    auto make = [&](const MpStart& s) {
        auto w = f.world(40, 40);
        w->setHumanSides(s.humanMask());
        w->setMpRules(s.rules);
        for (int side = 0; side < 2; ++side)
            for (int i = 0; i < 5; ++i)
                w->addUnit(side, i % 2 ? kTank : kInfantry, 4 + side * 24 + i, 6, 4 + side * 24 + i, 6);
        return w;
    };
    net::LobbySettings set;
    set.map = "SYNTH";
    set.maxPlayers = 2;
    set.inputDelay = 3;
    net::LinkConditions cond;
    cond.minLatencyMs = 15;
    cond.maxLatencyMs = 35;
    net::LoopbackNetwork netw(11);
    netw.setConditions(cond);
    net::LoopbackTransport t0(netw), t1(netw);
    std::uint64_t now = 1000;
    netw.setTime(now);
    net::LobbyPlayer hostRow;
    hostRow.name = "Host";
    net::LobbyHost host(t0, set, hostRow, 0x1234);
    net::LobbyClient cl(t1, t0.node(), "P2", 0x1234, now);
    cl.autoReady = true;
    cl.setPeerResolver(net::loopbackPeer);
    bool started = false;
    for (int i = 0; i < 4000 && !started; ++i) {
        now += 5;
        netw.setTime(now);
        host.poll(now);
        cl.poll(now);
        if (!host.started() && net::lobbyBlocker(host.state()).empty() && host.state().players.size() == 2) host.start(4242, 0);
        started = host.started() && cl.state() == net::LobbyClient::State::Started;
    }
    CHECK(started);
    if (!started) return;
    const MpStart start = host.gameStart();
    std::unique_ptr<World> w[2] = {make(start), make(start)};
    net::NetSession ns0(t0, host.config(), now), ns1(t1, cl.config(), now);
    net::NetSession* ns[2] = {&ns0, &ns1};
    double acc[2] = {0, 0};
    const double frameS = 1.0 / 60.0;
    const int kEnd = 1500;
    int waitFrames = 0, burstFrames = 0, frames = 0;
    double worstMs = 0, worstSyncMs = 0;
    std::uint64_t stallUntil = 0;
    std::uint32_t nextStall = 90;
    for (int fr = 0; fr < 20000 && (w[0]->gameTicks() < std::uint32_t(kEnd) || w[1]->gameTicks() < std::uint32_t(kEnd)); ++fr) {
        for (int sub = 0; sub < 4; ++sub) {  // 4 ms steps: the network delivers inside the frame
            now += 4;
            netw.setTime(now);
            if (sub == 0) {
                // One frame of every peer (the Session::stepSimulation loop).
                for (int k = 0; k < 2; ++k) {
                    if (k == 1) {
                        if (now < stallUntil) continue;  // the stalled peer: no frame at all
                        if (w[1]->gameTicks() >= nextStall) {
                            stallUntil = now + 40;
                            nextStall += 90;
                            continue;
                        }
                    }
                    const auto t0c = std::chrono::steady_clock::now();
                    net::NetSession& s = *ns[k];
                    World& ww = *w[k];
                    s.poll(now);
                    s.collect(ww);
                    acc[k] += frameS * double(host.config().ticksPerSecond) * s.paceFactor(now) * 1.0;
                    int ran = 0;
                    for (int n = 0; acc[k] >= 1.0 && n < 10; ++n) {
                        if (ww.gameTicks() >= std::uint32_t(kEnd)) {
                            acc[k] = 0;
                            break;
                        }
                        if (!s.canTick(ww)) {
                            acc[k] = std::min(acc[k], 1.5);
                            if (k == 0 && ran == 0) ++waitFrames;
                            break;
                        }
                        s.step(ww);
                        ++ran;
                        acc[k] -= 1.0;
                    }
                    if (acc[k] >= 1.0) acc[k] -= std::floor(acc[k]);
                    s.flush(now);
                    (void)s.takeEvents();
                    if (k == 0) {
                        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0c).count();
                        // The frame that runs a sync-hash tick (every syncEvery ticks) serialises the world: counted apart
                        // (Debug build, synthetic map: not a measure of the Release cost).
                        const bool syncFrame = ran > 0 && ww.gameTicks() % start.syncEvery == 0;
                        if (syncFrame) worstSyncMs = std::max(worstSyncMs, ms);
                        else if (frames >= 10) worstMs = std::max(worstMs, ms);  // (the first frames build caches)
                        ++frames;
                        if (ran > 2) ++burstFrames;
                    }
                }
            }
        }
    }
    const std::uint64_t h0 = worldSyncHash(*w[0]), h1 = worldSyncHash(*w[1]);
    std::printf("net frame stability: 2 peers, peer 2 stalls 40 ms every 90 ticks: ticks %u/%u, hashes %s, peer 1 frames %d, waiting frames %d (%.1f %%), "
                "burst frames (>2 ticks) %d, worst frame work %.3f ms (limit 33.3), sync-hash frames %.1f ms\n",
                w[0]->gameTicks(), w[1]->gameTicks(), h0 == h1 ? "equal" : "DIFFERENT", frames, waitFrames, 100.0 * waitFrames / std::max(1, frames),
                burstFrames, worstMs, worstSyncMs);
    CHECK(w[0]->gameTicks() >= std::uint32_t(kEnd) && w[1]->gameTicks() >= std::uint32_t(kEnd));
    CHECK(h0 == h1);
    CHECK(worstMs < 2.0 * 16.7);
    CHECK(burstFrames == 0);
    CHECK(waitFrames * 100 < frames * 25);  // pacing: fewer than a quarter of the frames wait
}

// The mesh, the adaptive input delay, the pause rules, multiplayer saves and replays (docs/multiplayer.md
// "Mesh, adaptive delay, pause rules, saves, replays"): up to four NetSessions on a synthetic map over a
// lossy loopback, the real lobby protocol.
void testNetMesh() {
    CombatFixture f;
    for (int t : {kTank, kInfantry, kTrike}) f.templates->bin.units[t].sightRadius = 3;
    auto make = [&](const MpStart& s) {
        auto w = f.world(40, 40);
        w->setHumanSides(s.humanMask());
        w->setMpRules(s.rules);
        static const int kCorner[4][2] = {{4, 6}, {28, 30}, {28, 6}, {4, 30}};
        for (int side = 0; side < 4; ++side)
            for (int i = 0; i < 5; ++i)
                w->addUnit(side, i % 2 ? kTank : (side % 2 ? kTrike : kInfantry), kCorner[side][0] + i, kCorner[side][1], kCorner[side][0] + i,
                           kCorner[side][1]);
        return w;
    };
    const PeerScript duel = [](World& w, int side, int, std::uint32_t step) { duelOrders(w, side, step); };
    net::LobbySettings set;
    set.map = "SYNTH";
    set.maxPlayers = 4;
    set.rules = mp_rules::kRallyPoints;
    net::LinkConditions lossy;
    lossy.loss = 0.15;
    lossy.duplicate = 0.05;
    lossy.minLatencyMs = 10;
    lossy.maxLatencyMs = 70;
    auto replayOk = [&](const Replay& r0, const char* what) {
        // The replay file round trip, then a playback from the start: every hash and the final one must match.
        const Replay r = decodeReplay(encodeReplay(r0));
        auto w = make(r.start);
        if (!r.startWorld.empty()) loadWorldState(*w, r.startWorld, r.startWorldVersion);
        const ReplayCheck c = verifyReplay(*w, r);
        CHECK(c.ok && c.finalHash == r0.endHash && c.ticks == r0.endTick && c.checks > 0);
        std::printf("  replay (%s): %s, %u ticks, %zu orders, %zu records, %d hashes checked, final %016llx (recorded %016llx)\n", what,
                    c.ok ? "reproduced" : "DIFFERS", c.ticks, r.orders.size(), r.records.size(), c.checks,
                    static_cast<unsigned long long>(c.finalHash), static_cast<unsigned long long>(r0.endHash));
        return c.ok;
    };

    // Two players append waypoints while their units are already moving.
    {
        NetGroupPlan plan;
        plan.ticks = 300;
        plan.cond = lossy;
        plan.script = [](World& w, int side, int, std::uint32_t tick) {
            if (tick != 5) return;
            const int unit = w.sides()[side].firstUnit;
            w.orderMove(side, unit, 15, 15);
            w.orderMove(side, unit, 15, 20, true);
            w.orderMove(side, unit, 20, 20, true);
        };
        const auto result = runNetGroup(make, set, 2, 0, plan);
        CHECK(result.ok && result.hash[0] == result.hash[1]);
        const auto& replay = result.replays[1];
        CHECK(std::count_if(replay.orders.begin(), replay.orders.end(), [](const StampedOrder& o) {
            return o.order.kind == World::Order::AppendMove;
        }) == 4);
        replayOk(replay, "queued waypoints");
    }

    // (1) Adaptive input delay: a slow, jittery link (40..160 ms one way). The authority raises the delay; every
    // peer switches in the same tick; the hashes stay equal.
    {
        net::LinkConditions slow;
        slow.loss = 0.05;
        slow.minLatencyMs = 40;
        slow.maxLatencyMs = 160;
        NetGroupPlan plan;
        plan.ticks = 2500;
        plan.cond = slow;
        plan.script = duel;
        net::LobbySettings s3 = set;
        s3.inputDelay = 3;
        const NetGroupResult r = runNetGroup(make, s3, 3, 0, plan);
        CHECK(r.ok && r.start.adaptiveDelay && !r.delays[0].empty());
        CHECK(r.delays[0] == r.delays[1] && r.delays[0] == r.delays[2]);
        const auto [from, to] = r.lastRiseLinks[0];
        CHECK(from >= 0 && from < 3 && to >= 0 && to < 3 && from != to);
        CHECK(r.lastRiseLinks[0] == r.lastRiseLinks[1] && r.lastRiseLinks[0] == r.lastRiseLinks[2]);
        std::string seq;
        for (const auto& [t, d] : r.delays[0]) seq += " " + std::to_string(d) + "@" + std::to_string(t);
        std::printf("net mesh: adaptive delay, 3 peers, 40..160 ms: %s, delay changes (delay@tick):%s - the same on all 3 peers: %s\n",
                    r.ok ? "ok" : r.error.c_str(), seq.c_str(), r.delays[0] == r.delays[1] && r.delays[0] == r.delays[2] ? "yes" : "NO");
        replayOk(r.replays[2], "adaptive delay, peer 3");
        // A fast link: the delay comes down from 8 towards the minimum.
        net::LinkConditions fast;
        fast.minLatencyMs = 1;
        fast.maxLatencyMs = 3;
        NetGroupPlan pf = plan;
        pf.cond = fast;
        net::LobbySettings s8 = set;
        s8.inputDelay = 8;
        const NetGroupResult rf = runNetGroup(make, s8, 2, 0, pf);
        CHECK(rf.ok && !rf.delays[0].empty() && rf.delays[0].back().second < 8 && rf.delays[0] == rf.delays[1]);
        std::printf("net mesh: fast link: delay 8 -> %u (%zu steps), the same on both peers\n", rf.delays[0].empty() ? 8 : rf.delays[0].back().second,
                    rf.delays[0].size());
    }
    // (2) The host leaves: 3 and 4 peers over the lossy loopback, the host leaves at tick 900; the others play on
    // to the end with equal hashes, and the computer takes the host's side over in the same tick everywhere.
    for (int humans : {3, 4}) {
        NetGroupPlan plan;
        plan.ticks = 2400;
        plan.cond = lossy;
        plan.script = duel;
        plan.leaver = 0;
        plan.leaveTick = 900;
        const NetGroupResult r = runNetGroup(make, set, humans, 0, plan);
        bool sameTakeover = r.ok;
        for (int k = 2; k < humans && r.ok; ++k) sameTakeover = sameTakeover && r.takeoverAt[k] == r.takeoverAt[1];
        CHECK(r.ok && r.takeoverAt[1] > 900 && sameTakeover && r.aiOn[1]);
        std::printf("net mesh: %d peers, the host left at 900: %s, the others reached %u, AI takeover of side 0 at %u on every peer: %s, hash %016llx\n",
                    humans, r.ok ? "ok" : r.error.c_str(), r.ticks.size() > 1 ? r.ticks[1] : 0, r.takeoverAt.size() > 1 ? r.takeoverAt[1] : 0,
                    sameTakeover ? "yes" : "NO", static_cast<unsigned long long>(r.hash.size() > 1 ? r.hash[1] : 0));
        if (humans == 4) replayOk(r.replays[3], "host left, AI takeover");
    }
    // (3) A multiplayer save at an agreed tick, loaded through the lobby and continued.
    {
        NetGroupPlan plan;
        plan.ticks = 1500;
        plan.cond = lossy;
        plan.script = duel;
        plan.saveBy = 1;
        plan.saveTick = 700;
        const NetGroupResult r = runNetGroup(make, set, 3, 0, plan);
        const std::uint64_t h0 = mpSaveContentHash(r.savedStart[0], r.savedWorld[0]);
        bool same = r.ok;
        for (int k = 1; k < 3 && r.ok; ++k)
            same = same && r.savedAt[k] == r.savedAt[0] && r.savedWorld[k] == r.savedWorld[0] && mpSaveContentHash(r.savedStart[k], r.savedWorld[k]) == h0;
        CHECK(r.ok && r.savedAt[0] > 700 && same && r.savedStart[0].startTick == r.savedAt[0]);
        std::printf("net mesh: save asked at 700 by player 2: every peer saved after tick %u, identical (content %016llx): %s\n", r.savedAt[0],
                    static_cast<unsigned long long>(h0), same ? "yes" : "NO");
        // The file round trip.
        {
            SaveMeta meta;
            meta.name = "test";
            auto wsave = make(r.savedStart[0]);
            loadWorldState(*wsave, r.savedWorld[0]);
            const auto bytes = encodeMpSave(r.savedStart[0], writeSaveFile(meta, *wsave));
            const MpSave back = decodeMpSave(bytes);
            CHECK(isMpSave(bytes) && back.contentHash == h0 && encodeStart(back.start) == encodeStart(r.savedStart[0]));
        }
        // Resume with the seats swapped in row order (rows: host, P2, P3 take seats 0, 1, 2), continue 800 ticks.
        NetGroupPlan cont;
        cont.ticks = r.savedAt[0] + 800;
        cont.cond = lossy;
        cont.script = duel;
        cont.resume = r.savedStart[0];
        cont.resumeWorld = r.savedWorld[0];
        cont.resumeHash = h0;
        const NetGroupResult c = runNetGroup(make, set, 3, 0, cont);
        CHECK(c.ok && c.start.startTick == r.savedAt[0] && c.start.saveHash == h0 && c.checks[0] > 0);
        std::printf("net mesh: the save resumed through the lobby at tick %u, continued to %u: %s, %d checks, hash %016llx\n", c.start.startTick,
                    c.ticks.empty() ? 0 : c.ticks[0], c.ok ? "ok" : c.error.c_str(), c.checks.empty() ? 0 : c.checks[0],
                    static_cast<unsigned long long>(c.hash.empty() ? 0 : c.hash[0]));
        replayOk(c.replays[1], "resumed save");
        // Two players resume a three-player save: the third seat is absent and the computer takes it over.
        const NetGroupResult c2 = runNetGroup(make, set, 2, 0, cont);
        CHECK(c2.ok && c2.start.players[2].absent && c2.takeoverAt[0] > 0 && c2.takeoverAt[0] == c2.takeoverAt[1]);
        std::printf("net mesh: 2 of 3 players resume the save: seat 3 absent, AI takeover at %u on both: %s\n",
                    c2.takeoverAt.empty() ? 0 : c2.takeoverAt[0], c2.ok ? "ok" : c2.error.c_str());
    }
    // (4) Pause rules (tactical pause on).
    net::LobbySettings ps = set;
    ps.rules |= mp_rules::kTacticalPause;
    ps.pauseWho = PauseWho::Consent;
    {  // Consent asked by player 2, accepted by the others: paused in the same tick everywhere.
        NetGroupPlan plan;
        plan.ticks = 1600;
        plan.cond = lossy;
        plan.script = duel;
        plan.pauseBy = 1;
        plan.pauseTick = 600;
        plan.resumeAfterMs = 200;
        plan.vote = [](int) { return 1; };
        const NetGroupResult r = runNetGroup(make, ps, 3, 0, plan);
        CHECK(r.ok && r.start.pauseWho == PauseWho::Consent && r.requestedAt[0] > 600 && r.requestedAt[0] == r.requestedAt[2]);
        CHECK(r.pausedAt[0] > r.requestedAt[0] && r.pausedAt[0] == r.pausedAt[1] && r.pausedAt[0] == r.pausedAt[2]);
        std::printf("net mesh: consent pause asked at %u, accepted by both others: paused after %u / %u / %u: %s\n", r.requestedAt[0], r.pausedAt[0],
                    r.pausedAt[1], r.pausedAt[2], r.ok ? "ok" : r.error.c_str());
        // Declined by player 3: no pause, the refusal lands in the same tick everywhere.
        plan.vote = [](int k) { return k == 2 ? 2 : 1; };
        const NetGroupResult d = runNetGroup(make, ps, 3, 0, plan);
        CHECK(d.ok && d.pausedAt[0] == 0 && d.declinedAt[0] > 0 && d.declinedAt[0] == d.declinedAt[1] && d.declinedAt[0] == d.declinedAt[2]);
        std::printf("net mesh: consent pause declined by player 3: no pause, declined at %u on every peer: %s\n", d.declinedAt[0],
                    d.ok ? "ok" : d.error.c_str());
    }
    {  // A 30 s limit, nobody resumes: the pause ends by itself after 30 s, the game goes on after the same tick.
        net::LobbySettings tl = set;
        tl.rules |= mp_rules::kTacticalPause;
        tl.pauseMaxSec = 30;
        NetGroupPlan plan;
        plan.ticks = 1400;
        plan.cond = lossy;
        plan.script = duel;
        plan.pauseBy = 0;
        plan.pauseTick = 500;
        plan.resumeAfterMs = 0;
        plan.pausedOrderBy = 0;  // and an order given during the pause
        const NetGroupResult r = runNetGroup(make, tl, 3, 0, plan);
        const std::uint64_t first = *std::min_element(r.resumedMs.begin(), r.resumedMs.end());
        CHECK(r.ok && r.pausedAt[0] > 500 && r.pausedAt[0] == r.pausedAt[1] && r.pausedAt[0] == r.pausedAt[2]);
        CHECK(r.resumedAt[0] == r.pausedAt[0] && r.resumedAt[1] == r.pausedAt[0] && r.resumedAt[2] == r.pausedAt[0]);
        CHECK(first >= r.pausedMs + 30000 && first < r.pausedMs + 31000);
        // The order given while paused ran in the same tick on every peer, after the resume (pause tick + 1 + delay).
        CHECK(r.markerTick[0] > r.pausedAt[0] && r.markerTick[0] == r.markerTick[1] && r.markerTick[0] == r.markerTick[2]);
        std::printf("net mesh: pause limit 30 s: paused after %u, resumed by itself after %.1f s, the game went on after tick %u everywhere; "
                    "the order given while paused ran in tick %u on all 3 peers: %s\n",
                    r.pausedAt[0], (first - r.pausedMs) / 1000.0, r.resumedAt[0], r.markerTick[0], r.ok ? "ok" : r.error.c_str());
        // Without the tactical pause the same order is dropped (the shared pause: no orders).
        plan.resumeAfterMs = 300;
        const NetGroupResult h = runNetGroup(make, set, 3, 0, plan);
        CHECK(h.ok && h.pausedAt[0] > 0 && h.markerTick[0] == 0 && h.markerTick[1] == 0);
        std::printf("net mesh: shared pause (tactical off): the order given while paused was dropped on every peer: %s\n", h.ok ? "ok" : h.error.c_str());
    }
}

#if defined(D2K_HAVE_SERVER_CORE)
// Internet play with the mesh (docs/multiplayer.md section 12 "Internet games"): three real InternetTransports on
// 127.0.0.1 against an in-process opend2k-server core (one test clock, real sockets). Player 3 is relay-only (as behind
// a NAT that lets nothing through), so its links to both others go through the room's relay; the START mesh table names
// the machines by room member ids. The host leaves at tick 900 and its transport tells the server; the started room
// stays, and the two joiners play on to the end through the relay with equal hashes.
void testOnlineMesh() {
    CombatFixture f;
    for (int t : {kTank, kInfantry, kTrike}) f.templates->bin.units[t].sightRadius = 3;
    auto make = [&](const MpStart& s) {
        auto w = f.world(40, 40);
        w->setHumanSides(s.humanMask());
        w->setMpRules(s.rules);
        static const int kCorner[3][2] = {{4, 6}, {28, 30}, {28, 6}};
        for (int side = 0; side < 3; ++side)
            for (int i = 0; i < 5; ++i)
                w->addUnit(side, i % 2 ? kTank : (side % 2 ? kTrike : kInfantry), kCorner[side][0] + i, kCorner[side][1], kCorner[side][0] + i,
                           kCorner[side][1]);
        return w;
    };
    static std::uint64_t now = 1000;
    opend2k::ServerCore core(opend2k::ServerConfig{}, 11);
    opend2k::UdpSocket ssock;
    std::string err, server;
    for (std::uint16_t port = 47280; port < 47300 && server.empty(); ++port)
        if (ssock.open(port, err, (127u << 24) | 1)) server = "127.0.0.1:" + std::to_string(port);
    if (server.empty()) {
        std::printf("online mesh: SKIPPED (no UDP socket on 127.0.0.1: %s)\n", err.c_str());
        return;
    }
    auto pumpServer = [&]() {
        opend2k::Endpoint from;
        std::vector<std::uint8_t> d;
        std::vector<opend2k::Outgoing> out;
        while (ssock.receiveFrom(from, d)) {
            out.clear();
            core.handle(from, d, now, out);
            for (const auto& o : out) ssock.sendTo(o.to, o.data);
        }
        core.tick(now);
    };
    std::vector<std::unique_ptr<net::InternetTransport>> tr;
    for (int k = 0; k < 3; ++k) {
        tr.push_back(std::make_unique<net::InternetTransport>());
        tr.back()->setClock([] { return now; });
        tr.back()->setPunchWindowMs(1500);
        CHECK(tr.back()->open(server, err));
    }
    tr[2]->setPunchEnabled(false);  // relay only
    net::OnlineRoom room;
    room.name = "mesh test";
    room.isPublic = false;
    room.maxPlayers = 3;
    tr[0]->host(room);
    auto step = [&](int ms) {
        for (int i = 0; i < ms; ++i) {
            ++now;
            pumpServer();
            if (i % 2 == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    };
    for (int i = 0; i < 200 && tr[0]->status() != net::InternetTransport::Status::Ready; ++i) {
        step(5);
        int p;
        std::vector<std::uint8_t> d;
        while (tr[0]->receive(p, d)) {}
    }
    CHECK(tr[0]->status() == net::InternetTransport::Status::Ready);
    const std::string code = tr[0]->displayCode();
    net::LobbySettings set;
    set.map = "SYNTH";
    set.maxPlayers = 3;
    set.rules = mp_rules::kRallyPoints;
    net::LobbyPlayer hostRow;
    hostRow.name = "Host";
    net::LobbyHost host(*tr[0], set, hostRow, 0x1234);
    std::vector<std::unique_ptr<net::LobbyClient>> cl;
    for (int k = 1; k < 3; ++k) {
        tr[static_cast<std::size_t>(k)]->join(code, "");
        cl.push_back(std::make_unique<net::LobbyClient>(*tr[static_cast<std::size_t>(k)], 0, "P" + std::to_string(k + 1), 0x1234, now));
        cl.back()->autoReady = true;
        cl.back()->setPeerResolver(tr[static_cast<std::size_t>(k)]->meshResolver());
    }
    bool started = false;
    for (int i = 0; i < 3000 && !started; ++i) {
        step(5);
        host.poll(now);
        for (auto& c : cl) c->poll(now);
        if (!host.started() && net::lobbyBlocker(host.state()).empty() && host.state().players.size() == 3) {
            host.start(4242, 0);
            tr[0]->updateRoom(3, 3, false);  // (NetConnect::takeGame) the room is closed for joiners
        }
        started = host.started();
        for (auto& c : cl) started = started && c->state() == net::LobbyClient::State::Started;
    }
    CHECK(started);
    if (!started) return;
    const MpStart start = host.gameStart();
    // The mesh table holds room member ids, and each joiner resolved a link to the other joiner (not just the host).
    std::vector<net::NetConfig> cfg = {host.config(), cl[0]->config(), cl[1]->config()};
    CHECK(cfg[1].links.size() == 2 && cfg[2].links.size() == 2);
    std::vector<std::unique_ptr<World>> w;
    std::vector<std::unique_ptr<net::NetSession>> ns;
    for (int k = 0; k < 3; ++k) {
        w.push_back(make(start));
        ns.push_back(std::make_unique<net::NetSession>(*tr[static_cast<std::size_t>(k)], cfg[static_cast<std::size_t>(k)], now));
    }
    const std::uint32_t ticks = 2400, leaveTick = 900;
    std::vector<std::uint32_t> scripted(3, 0xFFFFFFFFu), takeoverAt(3, 0);
    bool hostGone = false;
    int roomAfterLeave = -1;
    std::uint64_t relayAtLeave = 0;
    const std::uint64_t limit = now + std::uint64_t(ticks) * 40 + 120000;
    while (now < limit) {
        step(10);  // (~100 datagrams per second per link: a real game's frame rate, inside the relay's per-link budget)
        bool done = true;
        for (std::size_t k = 0; k < 3; ++k) {
            if (k == 0 && hostGone) continue;
            net::NetSession& s = *ns[k];
            World& ww = *w[k];
            s.poll(now);
            if (k == 0 && ww.gameTicks() >= leaveTick && s.state() == net::NetSession::State::Running) s.leave(now);
            for (int m = 0; m < 3 && ww.gameTicks() < ticks && s.canTick(ww); ++m) {
                if (scripted[k] != ww.gameTicks()) {
                    scripted[k] = ww.gameTicks();
                    duelOrders(ww, s.localSide(), ww.gameTicks());
                }
                s.collect(ww);
                s.step(ww);
            }
            s.flush(now);
            for (const net::NetEvent& e : s.takeEvents()) {
                if (e.kind == net::NetEvent::Kind::AiTakeover) takeoverAt[k] = static_cast<std::uint32_t>(e.x);
            }
            if (k == 0) {
                if (s.state() == net::NetSession::State::Leaving && s.leaveDone(now)) {
                    // The host's machine goes away: its transport tells the server (Leave), the room must stay.
                    ns[0].reset();
                    tr[0].reset();
                    hostGone = true;
                    step(20);
                    roomAfterLeave = core.roomMembers(code.substr(code.size() - 6));
                    relayAtLeave = core.stats(now).relayPackets;
                } else {
                    done = false;
                }
            } else if (!(s.state() != net::NetSession::State::Running || (ww.gameTicks() >= ticks && s.peersHave(ticks)))) {
                done = false;
            }
        }
        if (done) break;
    }
    const std::uint64_t h1 = worldSyncHash(*w[1]), h2 = worldSyncHash(*w[2]);
    const bool ok = hostGone && w[1]->gameTicks() == ticks && w[2]->gameTicks() == ticks && h1 == h2 && !ns[1]->desync() && !ns[2]->desync();
    // Player 3 reaches player 2 only through the relay, both ways; the relay carried traffic after the host left.
    const int p2to3 = tr[1]->peerForMember(tr[2]->memberId()), p3to2 = tr[2]->peerForMember(tr[1]->memberId());
    const bool relayed = tr[1]->path(p2to3) == net::InternetTransport::Path::Relay && tr[2]->path(p3to2) == net::InternetTransport::Path::Relay &&
                         core.stats(now).relayPackets > relayAtLeave + 100;
    CHECK(ok);
    CHECK(roomAfterLeave >= 2);  // the started room kept its two joiners (+ the host's placeholder)
    CHECK(relayed);
    CHECK(takeoverAt[1] > leaveTick && takeoverAt[1] == takeoverAt[2]);
    std::printf("online mesh: 3 peers via a local server (room %s, player 3 relay-only), the host left at %u: room kept (%d members), "
                "the joiners reached %u / %u, AI takeover at %u / %u, hashes %016llx / %016llx: %s; links of player 2: %s, of player 3: %s; relay packets "
                "after the leave %llu\n",
                code.c_str(), leaveTick, roomAfterLeave, w[1]->gameTicks(), w[2]->gameTicks(), takeoverAt[1], takeoverAt[2],
                static_cast<unsigned long long>(h1), static_cast<unsigned long long>(h2), ok ? "ok" : "FAILED", tr[1]->pathSummary().c_str(),
                tr[2]->pathSummary().c_str(), static_cast<unsigned long long>(core.stats(now).relayPackets - relayAtLeave));
}
#else
void testOnlineMesh() { std::printf("online mesh: SKIPPED (built without the server core)\n"); }
#endif

void testLobby() {
    // Messages round-trip.
    net::LobbyState st;
    st.version = 7;
    st.set.mode = net::LobbyMode::CoopCampaign;
    st.set.mission = "A4V1.MAP";
    st.set.missionSide = 0;
    st.set.allySide = 4;
    st.set.coopMode = CoopMode::Ally;
    st.set.coopAvail = 7;
    st.set.coopReason = {0, 0, 0};
    st.set.partnerSide = 6;
    st.set.spawnX = 30;
    st.set.spawnY = 40;
    st.set.credits = 7000;
    st.set.rules = mp_rules::kRallyPoints | mp_rules::kTacticalPause;
    st.set.pauses = 2;
    st.set.dayNight = kDayNightDusk;
    st.players = {{true, "Ann", 0, 1, 0, -1, true, -1}, {true, "Bob", 2, 3, 1, 2, false, 5}, {false, "Computer 1", 1, 0, 2, -1, true, -1}};
    st.chat = {{"Ann", "hello"}};
    const net::LobbyStateMsg m = net::decodeLobbyState(net::encodeLobbyState(st, 1, 3));
    CHECK(m.you == 1 && m.chatAck == 3 && m.state.version == 7 && m.state.set.mode == net::LobbyMode::CoopCampaign &&
          m.state.set.mission == "A4V1.MAP" && m.state.set.allySide == 4 && m.state.set.takeAlly() && m.state.set.coopAvail == 7 && m.state.set.partnerSide == 6 &&
          m.state.set.spawnX == 30 && m.state.set.spawnY == 40 && m.state.set.credits == 7000 &&
          m.state.set.rules == st.set.rules && m.state.set.pauses == 2 && m.state.players.size() == 3 && m.state.players[1].name == "Bob" &&
          m.state.players[1].color == 3 && m.state.players[1].spawn == 2 && !m.state.players[2].human && m.state.chat.size() == 1);
    const MpStart ms = net::startFromLobby(m.state, 9);
    CHECK(ms.campaign() && ms.players.size() == 2 && ms.sideOf(0) == 0 && ms.sideOf(1) == 4 && ms.humanMask() == 0b10001 &&
          ms.pausesPerPlayer == 2 && ms.seed == 9 && m.state.set.dayNight == kDayNightDusk && ms.dayNight == kDayNightDusk);
    CHECK(encodeStart(decodeStart(encodeStart(ms))) == encodeStart(ms) && decodeStart(encodeStart(ms)).dayNight == kDayNightDusk);
    {
        net::LanGame g;
        g.port = 47100;
        g.protocol = net::kNetProtocol;
        g.host = "Ann";
        g.title = "The Minor Erg";
        g.mode = net::LobbyMode::CoopSkirmish;
        g.players = 1;
        g.maxPlayers = 4;
        const net::LanGame b = net::decodeBeacon(net::encodeBeacon(g));
        CHECK(b.port == 47100 && b.host == "Ann" && b.title == "The Minor Erg" && b.mode == net::LobbyMode::CoopSkirmish && b.maxPlayers == 4);
    }
    // Over the loopback (lossy): the client's row and chat reach the host, the host's rules reach the client.
    net::LoopbackNetwork netw(3);
    net::LinkConditions bad;
    bad.loss = 0.25;
    bad.minLatencyMs = 5;
    bad.maxLatencyMs = 60;
    netw.setConditions(bad);
    net::LoopbackTransport th(netw), tc(netw);
    net::LobbySettings set;
    set.maxPlayers = 4;
    net::LobbyPlayer me;
    me.name = "Host";
    me.color = 2;
    net::LobbyHost host(th, set, me, 77);
    net::LobbyClient client(tc, th.node(), "Guest", 77, 0);
    std::uint64_t now = 0;
    auto run = [&](int ms) {
        for (int i = 0; i < ms; i += 5) {
            now += 5;
            netw.setTime(now);
            host.poll(now);
            client.poll(now);
        }
    };
    run(1500);
    CHECK(client.state() == net::LobbyClient::State::InLobby && client.you() == 1 && host.state().players.size() == 2 &&
          host.state().players[1].name == "Guest" && host.state().players[1].color != 2);
    client.mine().house = 2;
    client.mine().color = 2;  // the host's colour: refused
    client.mine().team = 1;
    client.mine().ready = true;
    client.changed();
    client.say("hi all");
    run(2000);
    const net::LobbyPlayer& g = host.state().players[1];
    CHECK(g.house == 2 && g.team == 1 && g.ready && g.color != 2 && !host.state().chat.empty() && host.state().chat.back().text == "hi all");
    CHECK(net::lobbyBlocker(host.state()).empty());
    host.edit().set.credits = 10000;
    host.changed(/*resetReady*/ true);
    host.say("rules changed");
    run(2000);
    CHECK(client.lobby().set.credits == 10000 && client.lobby().chat.size() == 2 && !host.state().players[1].ready);
    CHECK(net::lobbyBlocker(host.state()).find("ready") != std::string::npos);
    client.mine().ready = true;  // ready again for the new rules
    client.changed();
    run(1500);
    CHECK(host.state().players[1].ready && net::lobbyBlocker(host.state()).empty());
    std::printf("lobby: round trip over a lossy loopback: ok (host sees %s, house %d, colour %d, team %d; client sees credits %u)\n",
                g.name.c_str(), g.house, g.color, g.team, client.lobby().set.credits);
    // Free colours (docs/multiplayer.md "Free colours"): the guest proposes sky blue and the host takes it; a colour
    // practically identical to the host's is refused; both peers build the same MpStart with the custom colours.
    {
        host.edit().players[0].customRgb = 0xD03030;  // the host's own free colour (red)
        host.edit().players[0].color = formats::nearestPreset(0xD03030);
        host.changed(false);
        client.mine().customRgb = 0x6EC0F0;
        client.mine().color = formats::nearestPreset(0x6EC0F0);
        client.changed();
        run(2000);
        CHECK(host.state().players[1].customRgb == 0x6EC0F0 && client.lobby().players[1].customRgb == 0x6EC0F0 && client.lobby().players[0].customRgb == 0xD03030);
        const MpStart a = net::startFromLobby(host.state(), 5), b = net::startFromLobby(client.lobby(), 5);
        CHECK(encodeStart(a) == encodeStart(b) && a.players.size() == 2 && a.players[0].customRgb == 0xD03030 && a.players[1].customRgb == 0x6EC0F0);
        client.mine().customRgb = 0xD43634;  // near-identical to the host's red
        client.changed();
        run(2000);
        CHECK(host.state().players[1].customRgb == 0x6EC0F0 && client.mine().customRgb == 0x6EC0F0);  // refused; the host's word comes back
        client.mine().customRgb = 0x2850D0;  // blue next to sky blue is fine for the others, only the host's red counts here
        client.changed();
        run(2000);
        CHECK(host.state().players[1].customRgb == 0x2850D0);
        CHECK(net::colourVerdict(host.state(), 1, 0xD43634).problem == formats::ColourProblem::TooClose && !net::colourFree(host.state(), 1, 1));
        host.edit().players[0].customRgb = 0;
        host.edit().players[0].color = 2;
        client.mine().customRgb = 0;
        client.mine().color = 3;
        client.changed();
        host.changed(false);
        run(2000);
    }
    // Leaving the lobby: the row goes.
    client.leave();
    run(500);
    CHECK(host.state().players.size() == 1);
}


// Content fingerprints in the lobby (docs/multiplayer.md "Same files on every machine"): host and client each
// have a synthetic community map / mission in their own data folder; the same files give "Same" and an allowed
// start, a changed byte "Different" allows a start, a missing file "Missing" blocks it.
namespace {
void writeTestFile(const std::filesystem::path& p, const std::string& bytes) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << bytes;
}
// A game folder "<root>/Dune 2000" with data/{maps,Missions,bin}: a community map with two start positions
// (not parsed by the fingerprint, any bytes do), _SPAWN.MIS, a community mission with a mods folder.
std::string makeContentGame(const std::filesystem::path& root, const std::string& mapBytes, const std::string& modsBytes) {
    const auto data = root / "Dune 2000" / "data";
    writeTestFile(data / "maps" / "_SPAWN.MIS", "spawn mission");
    writeTestFile(data / "bin" / "Templates.bin", "templates");
    writeTestFile(data / "maps" / "0PLAYX.MAP", mapBytes);
    writeTestFile(data / "Missions" / "CMX1.MAP", "campaign map");
    writeTestFile(data / "Missions" / "CMX1.MIS", "campaign mission");
    writeTestFile(data / "Missions" / "CMX1.ini", "[Basic]\nName=Test - Mission 1\nSideId=0\n[Data]\nCampaignFolder=Test\nModsFolder=Mods1\n");
    writeTestFile(root / "Dune 2000" / "CustomCampaignData" / "Test" / "Mods1" / "data" / "bin" / "Templates.bin", modsBytes);
    writeTestFile(root / "Dune 2000" / "CustomCampaignData" / "Test" / "Mods1" / "data" / "DATA.R16", "sprites");
    return data.string();
}
}  // namespace

void testLobbyContent() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "d2k_content_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const std::string hostData = makeContentGame(root / "host", "map v1", "mods v1");
    const std::string sameData = makeContentGame(root / "same", "map v1", "mods v1");
    // Both peers use this fork but have different base rules installed.
    writeTestFile(fs::path(sameData) / "bin" / "Templates.bin", "alternate templates");
    CHECK(formats::rulesFingerprint(hostData) == formats::rulesFingerprint(sameData));
    const std::string diffData = makeContentGame(root / "diff", "map v2", "mods v1");
    const std::string modsDiffData = makeContentGame(root / "modsdiff", "map v1", "mods v2");
    const std::string emptyData = (root / "empty" / "Dune 2000" / "data").string();
    fs::create_directories(emptyData);
    auto resolver = [](const std::string& dir, bool mission) {
        return [dir, mission](const net::LobbySettings& s) -> std::uint64_t {
            return mission ? formats::missionContent(dir, {}, s.mission, s.campaignId).lobbyHash() : formats::skirmishContent(dir, s.map).lobbyHash();
        };
    };
    // The fingerprint itself: stable, covers the map and (for a mission) the mods folder; 0 when a file is missing.
    const std::uint64_t hMap = formats::skirmishContent(hostData, "0PLAYX.MAP").lobbyHash();
    CHECK(hMap != 0 && hMap == formats::skirmishContent(sameData, "0PLAYX.MAP").lobbyHash() &&
          hMap != formats::skirmishContent(diffData, "0PLAYX.MAP").lobbyHash() && formats::skirmishContent(emptyData, "0PLAYX.MAP").lobbyHash() == 0);
    const std::uint64_t hMis = formats::missionContent(hostData, {}, "CMX1.MAP", "").lobbyHash();
    CHECK(hMis != 0 && hMis == formats::missionContent(sameData, {}, "CMX1.MAP", "").lobbyHash() &&
          hMis != formats::missionContent(modsDiffData, {}, "CMX1.MAP", "").lobbyHash());
    {
        bool sawMods = false;
        for (const auto& f : formats::missionContent(hostData, {}, "CMX1.MAP", "").files) sawMods = sawMods || f.name == "mods/bin/templates.bin";
        CHECK(sawMods);
    }
    CHECK(formats::mapStartPositions((fs::path(hostData) / "Missions" / "CMX1.MAP").string()) == 0);
    {
        // 2 start-position cells (special 0x17) in a 2x1 map.
        const std::string two = std::string("\x02\x00\x01\x00", 4) + std::string("\x00\x00\x17\x00\x00\x00\x17\x00", 8);
        writeTestFile(root / "starts.map", two);
        CHECK(formats::mapStartPositions((root / "starts.map").string()) == 2);
    }
    for (const bool mission : {false, true}) {
        // The lobby over a lossy loopback, host + client(s) with different data folders.
        net::LoopbackNetwork netw(5);
        net::LinkConditions bad;
        bad.loss = 0.1;
        bad.minLatencyMs = 5;
        bad.maxLatencyMs = 40;
        netw.setConditions(bad);
        net::LoopbackTransport th(netw), tc(netw);
        net::LobbySettings set;
        set.mode = mission ? net::LobbyMode::CoopCampaign : net::LobbyMode::Versus;
        set.map = "0PLAYX.MAP";
        set.mission = "CMX1.MAP";
        set.missionSide = 0;
        set.maxPlayers = 4;
        net::LobbyPlayer me;
        me.name = "Host";
        net::LobbyHost host(th, set, me, 77);
        host.setContentResolver(resolver(hostData, mission));
        CHECK(host.state().set.contentHash == (mission ? hMis : hMap));
        net::LobbyClient client(tc, th.node(), "Guest", 77, 0);
        std::uint64_t now = 0;
        auto run = [&](int ms) {
            for (int i = 0; i < ms; i += 5) {
                now += 5;
                netw.setTime(now);
                host.poll(now);
                client.poll(now);
            }
        };
        auto ready = [&]() {
            client.mine().ready = true;
            client.changed();
            run(1500);
        };
        // Same files: OK, and the host may start.
        client.setContentResolver(resolver(sameData, mission));
        run(1500);
        ready();
        CHECK(client.lobby().set.contentHash == host.state().set.contentHash && host.state().players[1].files == net::FilesState::Same);
        CHECK(client.lobby().players[1].files == net::FilesState::Same);
        CHECK(net::lobbyBlocker(host.state()).empty());
        CHECK(net::firstFilesProblem(host.state()) < 0);
        // Files missing on the client: "missing".
        client.setContentResolver(resolver(emptyData, mission));
        run(1500);
        CHECK(host.state().players[1].files == net::FilesState::Missing && net::lobbyBlocker(host.state()).find("does not have") != std::string::npos);
        CHECK(!host.start(1, 99));
        client.setContentResolver(resolver(mission ? modsDiffData : diffData, mission));
        run(1500);
        ready();
        CHECK(host.state().players[1].files == net::FilesState::Different);
        CHECK(net::lobbyBlocker(host.state()).empty());
        CHECK(host.start(1, 99));
        std::printf("lobby content (%s): same -> start allowed; changed file -> different, allowed; no files -> missing, blocked: ok\n",
                    mission ? "co-op mission with a mods folder" : "community map");
    }
    fs::remove_all(root, ec);
}

// In-lobby transfer of community content (docs/multiplayer.md section 14): path sanitising, the provenance rule
// (original files are never sent), the chunk stream under loss / duplicates / reordering, the hash checks, and a
// whole lobby over a lossy loopback where the joiner lacks the host's community map / mission and gets it.
void testFileTransfer() {
    namespace fs = std::filesystem;
    using formats::sanitizeTransferPath;
    // Paths: relative, in a download place, an allowed type.
    CHECK(sanitizeTransferPath("data/maps/My Map.MAP") == "data/maps/My Map.MAP");
    CHECK(sanitizeTransferPath("data/Missions/X1.ini") == "data/Missions/X1.ini");
    CHECK(sanitizeTransferPath("CustomCampaignData/C/M/data/bin/Templates.bin") == "CustomCampaignData/C/M/data/bin/Templates.bin");
    CHECK(sanitizeTransferPath("CustomCampaignData/C/Colours/c.bin") == "CustomCampaignData/C/Colours/c.bin");
    CHECK(sanitizeTransferPath("campaigns/E1.MIS") == "campaigns/E1.MIS");
    for (const char* bad : {"../x.map", "data/../x.map", "data/maps/../../x.map", "/etc/x.map", "C:/x.map", "data\\maps\\x.map", "data/maps/x.exe",
                            "data/maps/x.dll", "data/maps/", "data//maps/x.map", "data/maps/./x.map", "data/bin/Templates.bin", "x.map", "data/maps/sub/x.map",
                            "data/maps/CON.map", "data/maps/x.map.", "CustomCampaignData/C/M/notdata/x.bin", "Dune 2000/data/maps/x.map",
                            "data/maps/x:y.map", "CustomCampaignData/C/M/data/run.sh"})
        CHECK(sanitizeTransferPath(bad).empty());
    // Provenance by name.
    for (const char* o : {"A1V1.MAP", "_a1v1.mis", "H9V2.ini", "_SPAWN.MIS", "_PRAC.MIS", "2PLAY3.MAP", "8PLAY6.map", "_TESTA.MIS"})
        CHECK(formats::isOriginalGameFileName(o));
    for (const char* c : {"4PLAY8.MAP", "0PLAYX.MAP", "CMX1.MAP", "AntiFremen 01.MAP", "2PLAY11.MAP", "A1V1X.MAP"}) CHECK(!formats::isOriginalGameFileName(c));

    const fs::path root = fs::temp_directory_path() / "d2k_transfer_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const std::string hostData = makeContentGame(root / "host", "map v1", "mods v1");
    // The host's original data: an original map and a mods-folder file that is a copy of an original one.
    writeTestFile(fs::path(hostData) / "maps" / "2PLAY3.MAP", "original map");
    writeTestFile(fs::path(hostData) / "DATA.R16", "sprites");  // = Mods1/data/DATA.R16 (an unchanged original file)
    {
        // An original map: nothing to send.
        const auto off = formats::transferManifestOf(formats::skirmishContent(hostData, "2PLAY3.MAP"), hostData, 1);
        CHECK(off.nothingToSend && off.entries.empty());
        // The community map: the map is sent, _SPAWN.MIS (original) stays Local without a download place.
        const auto m = formats::skirmishContent(hostData, "0PLAYX.MAP");
        const auto sk = formats::transferManifestOf(m, hostData, m.fingerprint());
        CHECK(sk.refusal.empty() && sk.sendCount() == 1);
        for (const auto& e : sk.entries) {
            if (e.role == "map") CHECK(e.kind == formats::TransferKind::Send && e.dest == "data/maps/0PLAYX.MAP");
            if (e.role == "mission") CHECK(e.kind == formats::TransferKind::Local && e.dest.empty());
        }
        // The mission: map / .MIS / .ini / the changed Templates.bin sent; DATA.R16 equals the original: Local (copied by the joiner).
        const auto mm = formats::missionContent(hostData, {}, "CMX1.MAP", "");
        const auto mi = formats::transferManifestOf(mm, hostData, mm.fingerprint());
        CHECK(mi.refusal.empty() && mi.sendCount() == 4);
        bool sawLocalCopy = false;
        for (const auto& e : mi.entries)
            if (e.role == "mods/data.r16") sawLocalCopy = e.kind == formats::TransferKind::Local && e.localRel == "DATA.R16";
        CHECK(sawLocalCopy);
        // A program in a mods folder: refused (never sent).
        writeTestFile(root / "host" / "Dune 2000" / "CustomCampaignData" / "Test" / "Mods1" / "data" / "setup.exe", "MZ");
        const auto bad = formats::missionContent(hostData, {}, "CMX1.MAP", "");
        CHECK(!formats::transferManifestOf(bad, hostData, bad.fingerprint()).refusal.empty());
        fs::remove(root / "host" / "Dune 2000" / "CustomCampaignData" / "Test" / "Mods1" / "data" / "setup.exe", ec);
    }
    {
        // The joiner checks the offer too: an original file offered as Send, an unsafe path, a wrong hash.
        formats::TransferManifest evil;
        evil.fingerprint = 5;
        formats::TransferEntry e;
        e.role = "mission";
        e.dest = "data/maps/_SPAWN.MIS";
        e.size = 4;
        e.kind = formats::TransferKind::Send;
        evil.entries = {e};
        const std::string stage = (root / "stage").string();
        CHECK(!formats::planTransfer(evil, {}, hostData, stage).refusal.empty());
        evil.entries[0].dest = "data/maps/../../../evil.map";
        CHECK(!formats::planTransfer(evil, {}, hostData, stage).refusal.empty());
        evil.entries[0].dest = "data/maps/ok.map";
        const std::string body = "abcd";
        evil.entries[0].hash = formats::contentHashBytes(reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
        const auto plan = formats::planTransfer(evil, {}, hostData, stage);
        CHECK(plan.refusal.empty() && plan.want.size() == 1 && plan.want[0]);
        std::string err;
        CHECK(!formats::storeTransferFile(evil, 0, {'a', 'b', 'c', 'X'}, stage, err) && !fs::exists(fs::path(stage) / "data/maps/ok.map"));
        CHECK(!formats::storeTransferFile(evil, 0, {'a', 'b', 'c'}, stage, err));
        CHECK(formats::storeTransferFile(evil, 0, {'a', 'b', 'c', 'd'}, stage, err) && fs::exists(fs::path(stage) / "data/maps/ok.map"));
        // A Local file this machine does not have: "Missing original game data".
        evil.entries[0].kind = formats::TransferKind::Local;
        evil.entries[0].dest.clear();
        const auto miss = formats::planTransfer(evil, {}, hostData, stage);
        CHECK(miss.missingOriginal && miss.refusal.find("Missing original game data") != std::string::npos);
        // The offer's encoding round trip, and garbage refused.
        const auto enc = net::encodeTransferManifest(evil);
        CHECK(net::decodeTransferManifest(enc).entries.size() == 1);
        bool threw = false;
        try {
            std::vector<std::uint8_t> junk(enc.begin(), enc.end() - 1);
            net::decodeTransferManifest(junk);
        } catch (const game::SaveError&) {
            threw = true;
        }
        CHECK(threw);
    }
    {
        // The chunk stream: 300 KB through 30 % loss, 10 % duplicates and reordering both ways.
        std::mt19937 rng(7);
        std::vector<std::uint8_t> payload(300000);
        for (auto& b : payload) b = static_cast<std::uint8_t>(rng());
        net::ChunkSender tx;
        net::ChunkReceiver rx;
        struct Pkt {
            std::uint64_t at;
            bool ack;
            std::uint32_t seq;
            bool last;
            std::vector<std::uint8_t> data;
            net::XferAck a;
        };
        std::vector<Pkt> wire;
        std::uniform_real_distribution<double> u(0, 1);
        std::uint64_t now = 1;
        net::XferLimits lim;
        lim.window = 64;
        std::size_t fed = 0;
        bool ok = true;
        for (int step = 0; step < 200000 && !(tx.done() && rx.done()); ++step, ++now) {
            if (fed < payload.size()) {  // the producer adds bytes as the window needs them
                const std::size_t n = std::min(payload.size() - fed, tx.bytesWanted(lim));
                tx.payload().insert(tx.payload().end(), payload.begin() + fed, payload.begin() + fed + n);
                fed += n;
                if (fed == payload.size()) tx.finish();
            }
            tx.poll(now, lim, [&](std::uint32_t seq, bool last, std::span<const std::uint8_t> d) {
                if (u(rng) < 0.3) return;
                const int copies = u(rng) < 0.1 ? 2 : 1;
                for (int c = 0; c < copies; ++c) wire.push_back({now + 5 + static_cast<std::uint64_t>(u(rng) * 40), false, seq, last, {d.begin(), d.end()}, {}});
            });
            for (std::size_t i = 0; i < wire.size();) {
                if (wire[i].at > now) {
                    ++i;
                    continue;
                }
                Pkt p = std::move(wire[i]);
                wire.erase(wire.begin() + static_cast<std::ptrdiff_t>(i));
                if (p.ack) tx.onAck(p.a, now);
                else {
                    ok = ok && rx.onChunk(p.seq, p.last, p.data, payload.size());
                    if (u(rng) >= 0.3) wire.push_back({now + 5 + static_cast<std::uint64_t>(u(rng) * 40), true, 0, false, {}, rx.ack(1, 1)});
                }
            }
        }
        CHECK(ok && tx.done() && rx.done() && rx.ready() == payload);
        std::printf("transfer: chunk stream 300 KB through 30%% loss + duplicates + reordering: %s (%llu ms simulated)\n",
                    rx.ready() == payload ? "ok" : "FAILED", static_cast<unsigned long long>(now));
    }
    // The whole lobby: the host has the community map / mission, the joiner only the original files; over a lossy
    // loopback the joiner gets the files, its verdict turns Same, the host may start, and the fingerprints agree.
    for (const bool mission : {false, true}) {
        const fs::path jroot = root / (mission ? "joinM" : "joinS");
        const std::string joinData = (jroot / "Dune 2000" / "data").string();
        writeTestFile(fs::path(joinData) / "maps" / "_SPAWN.MIS", "spawn mission");
        writeTestFile(fs::path(joinData) / "bin" / "Templates.bin", "templates");
        writeTestFile(fs::path(joinData) / "DATA.R16", "sprites");
        writeTestFile(fs::path(joinData) / "maps" / "0PLAYX.MAP", "an older map v0");  // skirmish: Different, not Missing
        const fs::path downloads = jroot / "mp-downloads";
        auto hexOf = [](std::uint64_t v) {
            char b[24];
            std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
            return std::string(b);
        };
        auto content = [&](const std::string& dir, const net::LobbySettings& s, const std::string& ov) {
            return mission ? formats::missionContent(dir, {}, s.mission, s.campaignId, ov) : formats::skirmishContent(dir, s.map, ov);
        };
        auto joinResolver = [&](const net::LobbySettings& s) -> std::uint64_t {  // as platform mpContentHash
            const std::uint64_t mine = content(joinData, s, {}).lobbyHash();
            const fs::path ov = downloads / hexOf(s.contentHash);
            if (mine != s.contentHash && fs::is_directory(ov)) return content(joinData, s, ov.string()).lobbyHash();
            return mine;
        };
        net::LoopbackNetwork netw(11);
        net::LinkConditions bad;
        bad.loss = 0.1;
        bad.duplicate = 0.05;
        bad.minLatencyMs = 5;
        bad.maxLatencyMs = 40;
        netw.setConditions(bad);
        net::LoopbackTransport th(netw), tc(netw);
        net::LobbySettings set;
        set.mode = mission ? net::LobbyMode::CoopCampaign : net::LobbyMode::Versus;
        set.map = "0PLAYX.MAP";
        set.mission = "CMX1.MAP";
        set.missionSide = 0;
        set.maxPlayers = 4;
        net::LobbyPlayer me;
        me.name = "Host";
        net::LobbyHost host(th, set, me, 77);
        host.setContentResolver([&](const net::LobbySettings& s) { return content(hostData, s, {}).lobbyHash(); });
        const std::uint64_t fp = host.state().set.contentHash;
        const auto offer = formats::transferManifestOf(content(hostData, host.state().set, {}), hostData, fp);
        host.edit().set.transfer = net::XferAvail::Offer;
        host.changed(false);
        std::unique_ptr<net::FileSender> sender;
        std::uint64_t now = 0;
        host.setTransferHandler([&](int peer, net::MsgType type, std::span<const std::uint8_t> d) {
            if (!sender && type == net::MsgType::XferRequest)
                sender = std::make_unique<net::FileSender>(th, peer, net::xferSessionOf(d), offer, [](const formats::TransferEntry& e, std::vector<std::uint8_t>& out) {
                    out = formats::readFile(e.hostPath);
                    return true;
                }, now);
            if (sender) sender->onMessage(type, d, now);
        });
        net::LobbyClient client(tc, th.node(), "Guest", 77, 0);
        client.setContentResolver(joinResolver);
        std::unique_ptr<net::FileReceiver> receiver;
        bool rechecked = false;
        client.setTransferHandler([&](net::MsgType type, std::span<const std::uint8_t> d) {
            if (receiver) receiver->onMessage(type, d, now);
        });
        auto run = [&](int ms) {
            for (int i = 0; i < ms; i += 5) {
                now += 5;
                netw.setTime(now);
                host.poll(now);
                client.poll(now);
                if (sender) sender->poll(now);
                if (receiver) {
                    receiver->poll(now);
                    if (!rechecked && receiver->state() == net::FileReceiver::State::Done) {
                        rechecked = true;
                        client.recheckContent();
                    }
                }
            }
        };
        run(1000);
        client.mine().ready = true;
        client.changed();
        run(1500);
        CHECK(host.state().players[1].ready);
        CHECK(host.state().players.size() == 2 && host.state().players[1].files == (mission ? net::FilesState::Missing : net::FilesState::Different));
        CHECK(net::lobbyBlocker(host.state()).empty() == !mission);
        // "Get files from host" (as NetConnect::requestFiles).
        const fs::path stage = downloads / (hexOf(fp) + ".part"), final = downloads / hexOf(fp);
        net::FileReceiver::Hooks hk;
        hk.plan = [&](const formats::TransferManifest& o, std::vector<bool>& want, std::string& refusal, bool& missing) {
            fs::create_directories(stage);
            const auto plan = formats::planTransfer(o, content(joinData, client.lobby().set, {}), joinData, stage.string());
            want = plan.want;
            refusal = plan.refusal;
            missing = plan.missingOriginal;
            return plan.refusal.empty();
        };
        hk.store = [&](const formats::TransferManifest& o, int i, const std::vector<std::uint8_t>& b, std::string& err) {
            return formats::storeTransferFile(o, i, b, stage.string(), err);
        };
        hk.commit = [&](std::string& err) {
            if (content(joinData, client.lobby().set, stage.string()).lobbyHash() != fp) {
                err = "fingerprint";
                return false;
            }
            fs::rename(stage, final);
            return true;
        };
        receiver = std::make_unique<net::FileReceiver>(tc, th.node(), fp, 4242, hk, now);
        run(8000);
        CHECK(receiver->state() == net::FileReceiver::State::Done && sender && sender->state() == net::FileSender::State::Done);
        run(1500);
        CHECK(host.state().players[1].files == net::FilesState::Same);
        CHECK(!fs::exists(stage) && fs::is_directory(final));
        // Nothing went outside the download folder; the original files were not sent (a mods copy of DATA.R16 was copied locally).
        CHECK(!fs::exists(fs::path(joinData) / "Missions"));
        CHECK(content(joinData, client.lobby().set, final.string()).fingerprint() == fp);
        CHECK(net::firstFilesProblem(host.state()) < 0);
        CHECK(host.start(3, fp));
        run(500);
        CHECK(client.state() == net::LobbyClient::State::Started && client.gameStart().dataHash == fp);
        std::printf("transfer: lobby over a lossy loopback (%s): %s -> received %llu bytes -> Same, start allowed, fingerprints equal: ok\n",
                    mission ? "co-op community mission with a mods folder" : "community map", mission ? "Missing" : "Different",
                    static_cast<unsigned long long>(receiver->totalBytes()));
    }
    fs::remove_all(root, ec);
}

void testLobbyGames() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    net::LinkConditions bad;
    bad.loss = 0.1;
    bad.duplicate = 0.05;
    bad.minLatencyMs = 5;
    bad.maxLatencyMs = 50;
    // Skirmish map 4PLAY1.
    const std::string mapPath = formats::findFileNoCase(data + "/maps", "4PLAY1.MAP");
    const std::string misPath = formats::findFileNoCase(data + "/maps", "_SPAWN.MIS");
    const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
    if (!mapPath.empty() && !misPath.empty() && !tpPath.empty()) {
        const auto techPos = formats::loadTechPos(tpPath);
        const auto map = formats::loadMap(mapPath);
        const auto mis = formats::loadMis(misPath);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        auto make = [&](const MpStart& s) { return std::make_unique<World>(map, mis, tileAtr, tileData, rules, skirmishSetupOf(s, &techPos)); };
        {  // Free colours in a world: the humans' colours, the computer players dodge them, the render table row is the ramp.
            MpStart s;
            s.map = "4PLAY1.MAP";
            s.seed = 11;
            s.players = {{"A", true, -1, 0, 0, 0, -1, 0}, {"B", true, -1, 1, 1, 0, -1, 1}, {"AI 1", false, -1, 0, 0, 0, -1, -1}, {"AI 2", false, -1, 0, 0, 0, -1, -1}};
            s.players[0].customRgb = 0x2850D0;
            s.players[0].color = formats::nearestPreset(0x2850D0);
            s.players[1].customRgb = 0xD03030;
            s.players[1].color = formats::nearestPreset(0xD03030);
            const auto w = make(s);
            CHECK(w->customColour(0) == 0x2850D0 && w->customColour(1) == 0xD03030 && w->customColour(2) < 0);
            for (int ai = 2; ai < 4; ++ai)
                for (int h = 0; h < 2; ++h)
                    CHECK(formats::colourDistance(formats::presetRgb(w->playerColor(ai)), std::uint32_t(w->customColour(h))) >= formats::kMinColourDistance);
            formats::HouseColours table{};
            render::fillCustomColours(table, s);
            CHECK(render::sideColour(*w, 0) == formats::kCustomColourRow && render::sideColour(*w, 1) == formats::kCustomColourRow + 1 && render::sideColour(*w, 2) < 8);
            CHECK(render::sideBaseColour(*w, s.sideOf(0), table) == formats::rgbToRgba(0x2850D0));
            CHECK(render::sideBaseColour(*w, s.sideOf(1), table) == formats::rgbToRgba(0xD03030));
            const int aiSide = s.sideOf(2);
            table[w->playerColor(aiSide)][8] = formats::rgbToRgba(0x12AB34);
            CHECK(render::sideBaseColour(*w, aiSide, table) == formats::rgbToRgba(0x12AB34));
            CHECK(table[8][8] == formats::rgbToRgba(0x2850D0) && table[9][8] == formats::rgbToRgba(0xD03030) && table[8][0] != table[8][15]);
            // Same start, no free colours: the presets, as before (the rng draws are untouched).
            MpStart p = s;
            p.players[0].customRgb = p.players[1].customRgb = 0;
            const auto w0 = make(p);
            CHECK(w0->customColour(0) < 0 && render::sideColour(*w0, 0) < 8);
            std::printf("multiplayer: free colours in a world: sides %d %d, AIs %d %d\n", render::sideColour(*w, 0), render::sideColour(*w, 1), w->playerColor(2), w->playerColor(3));
        }
        net::LobbySettings set;
        set.map = "4PLAY1.MAP";
        set.maxPlayers = 4;
        set.rules = mp_rules::kRallyPoints;
        // (a) Co-op skirmish: two players command side 0 against a computer player; the partner pauses once.
        set.mode = net::LobbyMode::CoopSkirmish;
        NetGroupPlan coop;
        coop.ticks = 2500;
        coop.cond = bad;
        coop.pauseBy = 1;
        coop.pauseTick = 700;
        coop.script = [](World& w, int side, int player, std::uint32_t step) {
            if (player == 0) mpScriptedOrders(w, side, step);
            else coopPartnerOrders(w, side, step);
        };
        const NetGroupResult c = runNetGroup(make, set, 2, 1, coop);
        CHECK(c.ok && c.start.sideOf(0) == 0 && c.start.sideOf(1) == 0 && c.start.humanSideCount() == 1 && c.start.players.size() == 3);
        CHECK(c.pausedAt.size() == 2 && c.pausedAt[0] > 0 && c.pausedAt[0] == c.pausedAt[1]);
        std::printf("lobby game: 4PLAY1 co-op skirmish (2 players on side 0 + AI): %s, hash %016llx, %d checks, paused at %u / %u\n",
                    c.ok ? "ok" : c.error.c_str(), static_cast<unsigned long long>(c.hash.empty() ? 0 : c.hash[0]), c.checks.empty() ? 0 : c.checks[0],
                    c.pausedAt.empty() ? 0 : c.pausedAt[0], c.pausedAt.size() > 1 ? c.pausedAt[1] : 0);
        // (b) Versus, 3 players: player 2 leaves at 1000, the host's computer player takes its side over;
        // the two remaining peers stay in sync.
        set.mode = net::LobbyMode::Versus;
        NetGroupPlan lv;
        lv.ticks = 2500;
        lv.cond = bad;
        lv.leaver = 2;
        lv.leaveTick = 1000;
        lv.script = [](World& w, int side, int, std::uint32_t step) { mpScriptedOrders(w, side, step); };
        const NetGroupResult t = runNetGroup(make, set, 3, 0, lv);
        CHECK(t.ok && t.takeoverAt.size() == 3 && t.takeoverAt[0] > 1000 && t.takeoverAt[0] == t.takeoverAt[1] && t.aiOn[0] && t.aiOn[1]);
        std::printf("lobby game: 4PLAY1 3 players, player 3 left at 1000, AI takeover at %u / %u: %s, hash %016llx\n",
                    t.takeoverAt.empty() ? 0 : t.takeoverAt[0], t.takeoverAt.size() > 1 ? t.takeoverAt[1] : 0, t.ok ? "ok" : t.error.c_str(),
                    static_cast<unsigned long long>(t.hash.empty() ? 0 : t.hash[0]));
    }
    // (c) Co-op missions: A4V1 with "take an ally" (the Fremen), and A1V1 with a shared player side.
    for (const char* name : {"A4V1", "A1V1"}) {
        const std::string mPath = formats::findFileNoCase(data + "/Missions", std::string(name) + ".MAP");
        const std::string sPath = formats::findFileNoCase(data + "/maps", std::string("_") + name + ".MIS");
        const std::string iPath = formats::findFileNoCase(data + "/Missions", std::string(name) + ".ini");
        if (mPath.empty() || sPath.empty() || iPath.empty()) continue;
        const int player = formats::loadMissionIni(iPath).sideId;
        const auto map = formats::loadMap(mPath);
        const auto mis = formats::loadMis(sPath);
        const auto tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, mis.tileAttributes + ".BIN"));
        int ally = -1;
        const auto counts = sideObjectCounts(map, tileData);
        for (int s = 0; s < kMaxSides && ally < 0; ++s)
            if (s != player && mis.houseId[s] != 7 && counts[s] >= 2 && mis.allegiance[s][player] == 0 && mis.allegiance[player][s] == 0) ally = s;
        const bool takeAlly = std::string(name) == "A4V1";
        if (takeAlly && ally < 0) {
            std::printf("(A4V1 has no allied side here: take-ally lobby test skipped)\n");
            continue;
        }
        auto make = [&](const MpStart& s) {
            auto w = std::make_unique<World>(map, mis, tileAtr, tileData, rules, s.missionSide, -1, s.difficulty);
            applyMpCampaign(*w, s);
            return w;
        };
        net::LobbySettings set;
        set.mode = net::LobbyMode::CoopCampaign;
        set.mission = std::string(name) + ".MAP";
        set.missionSide = player;
        set.allySide = ally;
        set.coopMode = takeAlly ? CoopMode::Ally : CoopMode::Shared;
        set.coopAvail = takeAlly ? 3 : 1;
        NetGroupPlan plan;
        plan.ticks = 2000;
        plan.cond = bad;
        plan.script = [](World& w, int side, int player, std::uint32_t step) {
            if (player == 0) scriptedOrders(w, side, step);
            else coopPartnerOrders(w, side, step);
        };
        const NetGroupResult r = runNetGroup(make, set, 2, 0, plan);
        CHECK(r.ok && r.start.campaign() && r.start.sideOf(0) == player && r.start.sideOf(1) == (takeAlly ? ally : player));
        std::printf("lobby game: co-op mission %s (%s, sides %d / %d): %s, hash %016llx, %d checks\n", name, takeAlly ? "take an ally" : "shared side",
                    r.start.sideOf(0), r.start.players.size() > 1 ? r.start.sideOf(1) : -1, r.ok ? "ok" : r.error.c_str(),
                    static_cast<unsigned long long>(r.hash.empty() ? 0 : r.hash[0]), r.checks.empty() ? 0 : r.checks[0]);
    }
#endif
}

// Co-op modes per mission (game/coop.hpp, docs/multiplayer.md "Co-op modes"): the analysis is deterministic,
// A1V1 offers only the shared base (spice quota, no ally), A4V1 the ally, H3V2 no own base (unsafe), H6V2 the far
// side of the player's big plateau, O7V1 an own base on the separate bottom-left plateau; an own-base start
// gives player 2 an MCV that deploys, and a lockstep pair over it keeps equal hashes.
void testCoopModes() {
#ifdef D2K_GAME_DATA_DIR
    const std::string data = D2K_GAME_DATA_DIR, bin = data + "/bin";
    if (formats::findFileNoCase(bin, "ARMOUR.BIN").empty()) return;
    auto templates = std::make_unique<formats::Templates>(formats::loadTemplates(formats::findFileNoCase(bin, "Templates.bin")));
    const auto speed = formats::loadSpeed(formats::findFileNoCase(bin, "SPEED.BIN"));
    const auto armour = formats::loadArmour(formats::findFileNoCase(bin, "ARMOUR.BIN"));
    const auto builexp = formats::readFile(formats::findFileNoCase(bin, "BUILEXP.BIN"));
    const auto circles = formats::readFile(formats::findFileNoCase(bin, "CIRCLES.BIN"));
    const auto vars = formats::loadVars(formats::findFileNoCase(bin, "VARS.BIN"));
    const auto tileData = formats::loadTileData(formats::findFileNoCase(bin, "TILEDATA.BIN"));
    const std::string tpPath = formats::findFileNoCase(bin, "TECHPOS.BIN");
    if (tpPath.empty()) return;
    const auto techPos = formats::loadTechPos(tpPath);
    const Rules rules{templates.get(), &speed, &armour, nullptr, &builexp, &vars, &circles};
    struct Mission {
        formats::MapFile map;
        formats::MisFile mis;
        formats::TileAtr tileAtr;
        int side = 0;
        bool ok = false;
    };
    auto load = [&](const char* name) {
        Mission m;
        const std::string mPath = formats::findFileNoCase(data + "/Missions", std::string(name) + ".MAP");
        const std::string sPath = formats::findFileNoCase(data + "/maps", std::string("_") + name + ".MIS");
        const std::string iPath = formats::findFileNoCase(data + "/Missions", std::string(name) + ".ini");
        if (mPath.empty() || sPath.empty() || iPath.empty()) return m;
        m.side = formats::loadMissionIni(iPath).sideId & 7;
        m.map = formats::loadMap(mPath);
        m.mis = formats::loadMis(sPath);
        m.tileAtr = formats::loadTileAtr(formats::findFileNoCase(bin, m.mis.tileAttributes + ".BIN"));
        m.ok = true;
        return m;
    };
    auto plan = [&](const Mission& m, const char* stem) {
        const World w(m.map, m.mis, m.tileAtr, tileData, rules, m.side, -1, 1);
        return analyseCoopMission(w, m.mis, stem);
    };
    if (const Mission a1 = load("A1V1"); a1.ok) {
        const CoopPlan p = plan(a1, "A1V1"), q = plan(a1, "A1V1");
        CHECK(coopPlanIni("A1V1", p) == coopPlanIni("A1V1", q));  // deterministic
        CHECK(p.available[0] && !p.available[1] && !p.available[2] && p.reason[1] == CoopReason::NoAlly &&
              p.reason[2] == CoopReason::HarvestGoal && bestCoopMode(p) == CoopMode::Shared);
        std::printf("co-op modes: A1V1 shared only (%s)\n", coopReasonText(p.reason[2], p.reasonArg).c_str());
    }
    if (const Mission a4 = load("A4V1"); a4.ok) {
        const CoopPlan p = plan(a4, "A4V1");
        CHECK(p.available[1] && p.allySide == 4);
        std::printf("co-op modes: A4V1 offers the ally (side %d)%s\n", p.allySide, p.available[2] ? " and an own base" : "");
    }
    if (const Mission h3 = load("H3V2"); h3.ok) {  // free rock only on the enemy's plateau: refused as unsafe
        const CoopPlan p = plan(h3, "H3V2");
        CHECK(!p.available[2] && p.reason[2] == CoopReason::Unsafe && p.spot == CoopSpot::None);
        std::printf("co-op modes: H3V2 no own base (%s)\n", coopReasonText(p.reason[2], p.reasonArg).c_str());
    }
    if (const Mission h6 = load("H6V2"); h6.ok) {  // the player's plateau holds two bases: its far side
        const CoopPlan p = plan(h6, "H6V2");
        CHECK(p.available[2] && p.spot == CoopSpot::SharedBig && p.spawnDistance >= coop_rules::kSweetMin);
        std::printf("co-op modes: H6V2 own base %s at %d,%d (%d cells from the player)\n", coopSpotName(p.spot), p.spawnX, p.spawnY,
                    p.spawnDistance);
    }
    // Free choice of the partner house: the Emperor and the Mercenaries (docs/multiplayer.md section 11).
    {
        CHECK(coopFreeHouseValid(0) && coopFreeHouseValid(3) && coopFreeHouseValid(6) && !coopFreeHouseValid(4) &&
              !coopFreeHouseValid(5) && !coopFreeHouseValid(7) && coopFreeHouse(5) == 0);
        CHECK(coopNextFreeHouse(2) == 3 && coopNextFreeHouse(3) == 6 && coopNextFreeHouse(6) == 0);
        CHECK(std::string(mentatPrefixForHouse(0)) == "S_" && std::string(mentatPrefixForHouse(1)) == "H_" &&
              std::string(mentatPrefixForHouse(2)) == "O_" && std::string(mentatPrefixForHouse(3)) == "H_" &&
              std::string(mentatPrefixForHouse(6)) == "O_" && mentatPrefixForHouse(4) == nullptr &&
              mentatPrefixForHouse(5) == nullptr && mentatPrefixForHouse(7) == nullptr);
        const auto& T = templates->bin;
        auto unitNamed = [&](const char* n) {
            for (int i = 0; i < T.unitCount; ++i)
                if (std::string(T.unitNames[i]) == n) return i;
            return -1;
        };
        auto buildingNamed = [&](const char* n) {
            for (int i = 0; i < T.buildingCount; ++i)
                if (std::string(T.buildingNames[i]) == n) return i;
            return -1;
        };
        const int kSard = unitNamed("SARDAUKAR"), kPalace = buildingNamed("IMPERIAL PALACE"), kYardI = buildingNamed("IMPERIAL CONSTRUCTION YARD"),
                  kHeavyI = buildingNamed("IMPERIAL HEAVY FACTORY"), kBarracksH = buildingNamed("HARKONNEN BARRACKS"),
                  kOutpostH = buildingNamed("HARKONNEN OUTPOST"), kResearchH = buildingNamed("HARKONNEN RESEARCH CENTRE"),
                  kWindH = buildingNamed("HARKONNEN WIND TRAP"), kRefineryH = buildingNamed("HARKONNEN REFINERY"),
                  kYardO = buildingNamed("ORDOS CONSTRUCTION YARD"), kHeavyM = buildingNamed("MERCENARY HEAVY FACTORY");
        CHECK(kSard >= 0 && kPalace >= 0 && kYardI >= 0 && kHeavyI >= 0 && kBarracksH >= 0 && kOutpostH >= 0 && kResearchH >= 0 &&
              kWindH >= 0 && kRefineryH >= 0 && kYardO >= 0 && kHeavyM >= 0);
        // A co-op own-base world of a mission with the partner as `house`; null when the mission offers no own base.
        auto partnerWorld = [&](const Mission& m, const char* stem, int house, int& partnerSide) -> std::unique_ptr<World> {
            const CoopPlan cp = plan(m, stem);
            if (!cp.available[2]) return nullptr;
            MpStart st;
            st.mission = std::string(stem) + ".MAP";
            st.map = st.mission;
            st.missionSide = m.side;
            st.coopMode = CoopMode::OwnBase;
            st.coopSpawnX = cp.spawnX;
            st.coopSpawnY = cp.spawnY;
            MpPlayer host, guest;
            host.name = "Host";
            host.side = m.side;
            host.house = m.mis.houseId[static_cast<std::size_t>(m.side)];
            guest.name = "Guest";
            guest.side = cp.freeSide;
            guest.house = house;
            guest.color = 3;
            guest.peer = 1;
            st.players = {host, guest};
            partnerSide = cp.freeSide;
            auto w = std::make_unique<World>(m.map, m.mis, m.tileAtr, tileData, rules, st.missionSide, -1, st.difficulty);
            applyMpCampaign(*w, st, &techPos);
            return w;
        };
        auto hasBuilding = [&](const World& w, int side, int type) {
            for (const BuildOption& o : w.buildableBuildings(side))
                if (o.type == type) return true;
            return false;
        };
        auto hasUnit = [&](const World& w, int side, int type) {
            for (const BuildOption& o : w.buildableUnits(side))
                if (o.type == type) return true;
            return false;
        };
        // The partner's base, as the first minutes build it (yard, power, refinery, barracks, outpost, heavy factory upgraded
        // once, research centre): the Imperial palace's prerequisites.
        auto origin = [&](const World& w, int side) {  // the partner's MCV cell
            const Side& sd = w.sides()[static_cast<std::size_t>(side)];
            return sd.firstUnit == -1 ? std::pair<int, int>{3, 3}
                                      : std::pair<int, int>{sd.units[static_cast<std::size_t>(sd.firstUnit)].posX / 65536 / 32,
                                                            sd.units[static_cast<std::size_t>(sd.firstUnit)].posY / 65536 / 32};
        };
        auto base = [&](World& w, int side, bool imperial) {
            Side& sd = w.sides()[static_cast<std::size_t>(side)];
            const auto [ox, oy] = origin(w, side);
            int x = std::max(2, ox - 12);
            for (int t : {imperial ? kYardI : kYardO, kWindH, kRefineryH, kBarracksH, kOutpostH, imperial ? kHeavyI : kHeavyM, kResearchH,
                          buildingNamed("ORDOS LIGHT FACTORY"), buildingNamed("ORDOS REPAIR PAD")}) {
                w.addBuilding(side, t, x, std::max(2, oy - 8), false);
                x += 4;
            }
            sd.upgrades[static_cast<std::size_t>(T.buildings[imperial ? kHeavyI : kHeavyM].buildingGroup)] = 1;
            w.updateIcons(side);
        };
        int palaceGames = 0, earlyGames = 0, placedGames = 0;
        for (const char* stem : {"A3V1", "O5V1", "A6V1", "H6V2", "A7V1", "H7V2", "O7V1", "A8V1", "H8V1", "O8V1", "A9V1", "H9V1", "O9V1"}) {
            const Mission m = load(stem);
            if (!m.ok) continue;
            int ps = -1;
            auto w = partnerWorld(m, stem, 3, ps);
            if (!w) continue;
            const Side& sd = w->sides()[static_cast<std::size_t>(ps)];
            CHECK(sd.house == 3 && w->coopPartner() == ps);
            int mcvs = 0, units = 0;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
                ++units;
                mcvs += w->unitTemplate(sd.units[static_cast<std::size_t>(i)]).specialBehavior == behaviour::kMcv;
            }
            CHECK(mcvs == 1);
            base(*w, ps, true);
            const bool offered = hasBuilding(*w, ps, kPalace);
            const int tech = sd.techLevel;
            CHECK(offered == (tech >= 7));  // the palace tech level of the three houses
            const bool sardaukar = hasUnit(*w, ps, kSard);
            CHECK(!sardaukar);                // not without the palace
            // The mission's own side (a different house) never gets the Imperial palace.
            CHECK(!hasBuilding(*w, m.side, kPalace));
            std::printf("co-op houses: %s Emperor partner, tech %d: palace %s\n", stem, tech, offered ? "offered" : "not offered");
            if (!offered) {
                ++earlyGames;
                continue;
            }
            ++palaceGames;
            // Build it: pay, build, place; the Sardaukar then train at the barracks.
            w->sides()[static_cast<std::size_t>(ps)].cash = 20000;
            CHECK(w->orderBuildBuilding(ps, kPalace));
            w->tick();  // (the order runs; the build clock is then wound to the end: power and the enemy's attacks are not the point)
            w->sides()[static_cast<std::size_t>(ps)].buildingQueue.progress = kBuildDone;
            w->tick();
            bool placed = false;
            const auto [ox, oy] = origin(*w, ps);
            (void)ox;
            (void)oy;
            for (int y = 2; y < w->height() - 2 && !placed; ++y)
                for (int x = 2; x < w->width() - 2 && !placed; ++x) {
                    if (!w->canPlaceBuilding(ps, kPalace, x, y)) continue;
                    placed = w->orderPlaceBuilding(ps, kPalace, x, y);
                }
            placedGames += placed;
            for (int t = 0; t < 20; ++t) w->tick();
            bool built = false;
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i))
                built |= sd.buildings[static_cast<std::size_t>(i)].type == kPalace;
            if (!built) {  // (the synthetic base sits where the map allows no placement: put one down)
                w->addBuilding(ps, kPalace, 40, 40, false);
                built = true;
            }
            w->updateIcons(ps);
            CHECK(built && hasUnit(*w, ps, kSard));
            std::printf("co-op houses: %s Emperor partner builds the Imperial palace (placed by order: %s) and trains Sardaukar\n", stem,
                        placed ? "yes" : "no");
        }
        CHECK(palaceGames >= 1 && placedGames >= 3);  // a mission 8 / 9 (tech >= 7) with an own base
        std::printf("co-op houses: Imperial palace offered in %d, withheld in %d tested missions\n", palaceGames, earlyGames);
        // Mercenaries: the Ordos tree with their own heavy factory; everything the base needs is buildable (no Deviator).
        for (const char* stem : {"O7V1", "O8V1", "H8V1"}) {
            const Mission m = load(stem);
            if (!m.ok) continue;
            int ps = -1;
            auto w = partnerWorld(m, stem, 6, ps);
            if (!w) continue;
            Side& sd = w->sides()[static_cast<std::size_t>(ps)];
            CHECK(sd.house == 6 && w->coopPartner() == ps);
            int mcvs = 0;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i))
                mcvs += w->unitTemplate(sd.units[static_cast<std::size_t>(i)]).specialBehavior == behaviour::kMcv;
            CHECK(mcvs == 1);
            base(*w, ps, false);
            sd.techLevel = 9;
            w->updateIcons(ps);
            CHECK(hasBuilding(*w, ps, buildingNamed("ORDOS PALACE")) && hasBuilding(*w, ps, buildingNamed("ORDOS STAR PORT")) &&
                  hasBuilding(*w, ps, buildingNamed("ORDOS RESEARCH CENTRE")) && !hasBuilding(*w, ps, kPalace));
            CHECK(hasUnit(*w, ps, unitNamed("RAIDER")) && hasUnit(*w, ps, unitNamed("ORDOS COMBAT TANK")) && hasUnit(*w, ps, unitNamed("HARVESTER")) &&
                  hasUnit(*w, ps, unitNamed("MCV")) && hasUnit(*w, ps, unitNamed("SIEGE TANK")) && !hasUnit(*w, ps, unitNamed("HARKONNEN COMBAT TANK")));
            int starport = 0;
            for (int t : sd.starportTypes) starport += t >= 0;
            CHECK(starport == 8);
            std::printf("co-op houses: %s Mercenaries partner: Ordos tree, %d starport slots, %zu building / %zu unit icons\n", stem, starport,
                        sd.buildingIcons.size(), sd.unitIcons.size());
            break;
        }
    }
    const Mission o7 = load("O7V1");
    if (!o7.ok) return;
    const CoopPlan p = plan(o7, "O7V1");
    CHECK(p.available[2] && p.freeSide >= 0 && p.spawnX >= 0 && bestCoopMode(p) == CoopMode::OwnBase);
    // The owner's example: the big separate plateau in the bottom left (not the player's own rock, top left).
    CHECK(p.spot == CoopSpot::Separate && p.spawnX < 16 && p.spawnY > 52 && p.plateauCells >= coop_rules::kPlateauCells);
    std::printf("co-op modes: O7V1 own base %s at %d,%d (plateau %d cells, %d from the player, %d from the enemy, %d spice)\n",
                coopSpotName(p.spot), p.spawnX, p.spawnY, p.plateauCells, p.spawnDistance, p.enemyDistance, p.spiceNear);
    if (!p.available[2]) return;
    MpStart start;
    start.mission = "O7V1.MAP";
    start.map = start.mission;
    start.missionSide = o7.side;
    start.coopMode = CoopMode::OwnBase;
    start.coopSpawnX = p.spawnX;
    start.coopSpawnY = p.spawnY;
    MpPlayer host, guest;
    host.name = "Host";
    host.side = o7.side;
    host.house = o7.mis.houseId[static_cast<std::size_t>(o7.side)];
    guest.name = "Guest";
    guest.side = p.freeSide;
    guest.house = 1;  // a Harkonnen base beside the Ordos
    guest.color = 3;
    guest.peer = 1;
    start.players = {host, guest};
    CHECK(decodeStart(encodeStart(start)).coopPartnerSide() == p.freeSide);
    auto make = [&]() {
        auto w = std::make_unique<World>(o7.map, o7.mis, o7.tileAtr, tileData, rules, start.missionSide, -1, start.difficulty);
        applyMpCampaign(*w, start, &techPos);
        return w;
    };
    {
        auto w = make();
        const Side& ps = w->sides()[static_cast<std::size_t>(p.freeSide)];
        int units = 0, mcvs = 0;
        for (int i = ps.firstUnit; i != -1; i = ps.nextObject(i)) {
            ++units;
            mcvs += w->unitTemplate(ps.units[static_cast<std::size_t>(i)]).specialBehavior == behaviour::kMcv;
        }
        CHECK(mcvs == 1 && units >= 2 && ps.house == 1 && w->isHuman(p.freeSide) && w->coopPartner() == p.freeSide &&
              w->diplomacy(p.freeSide, o7.side) == 0 && w->diplomacy(o7.side, p.freeSide) == 0);
        for (int s = 0; s < kMaxSides; ++s)  // the player's enemies are the partner's
            if (s != p.freeSide && w->diplomacy(o7.side, s) == 1) CHECK(w->diplomacy(p.freeSide, s) == 1);
        int buildings = 0;
        for (std::uint32_t step = 0; step < 800; ++step) {
            mpScriptedOrders(*w, p.freeSide, step);
            w->tick();
        }
        for (int i = ps.firstBuilding; i != -1; i = ps.nextObject(i)) ++buildings;
        CHECK(buildings >= 1);
        std::printf("co-op modes: O7V1 own base - partner side %d at %d,%d: %d units, %d buildings after 800 ticks\n", p.freeSide, p.spawnX,
                    p.spawnY, units, buildings);
    }
    {  // Shared win and lose: the player's base and units gone while the partner stands - the mission goes on;
       // the partner gone too - lost (O7V1 loses on Base Destroyed + Units Destroyed of the player's side).
        auto w = make();
        auto wipe = [&](int side) {
            Side& sd = w->sides()[static_cast<std::size_t>(side)];
            std::vector<int> us, bs;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) us.push_back(i);
            for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) bs.push_back(i);
            for (int i : bs)
                if (sd.buildings[static_cast<std::size_t>(i)].state != 17) w->destroyBuilding(sd.buildings[static_cast<std::size_t>(i)], true);
            for (int i : us) {
                Unit& u = sd.units[static_cast<std::size_t>(i)];
                if (u.state != UnitState::Dead && !(u.flags & (unit_flags::kCarried | unit_flags::kGone))) w->destroyUnit(u);
            }
        };
        for (int t = 0; t < 50; ++t) w->tick();
        wipe(o7.side);
        for (int t = 0; t < 400; ++t) {
            if (t % 50 == 0) wipe(o7.side);  // (survivors, reinforcements)
            w->tick();
        }
        const GameEnd alone = w->gameEndState();
        wipe(p.freeSide);
        for (int t = 0; t < 400; ++t) {
            if (t % 50 == 0) wipe(p.freeSide);
            w->tick();
        }
        const GameEnd both = w->gameEndState();
        CHECK(alone == GameEnd::None && both == GameEnd::Lost);
        std::printf("co-op modes: O7V1 own base - player wiped out, partner standing: %s; both wiped out: %s\n",
                    alone == GameEnd::None ? "still playing" : "ended", both == GameEnd::Lost ? "lost" : "not lost");
    }
    const LockstepPairReport r = runLockstepPair(make, {o7.side, p.freeSide}, 2000, 6, 100, [](World& w, int side, int player, std::uint32_t step) {
        if (player == 0) scriptedOrders(w, side, step);
        else mpScriptedOrders(w, side, step);
    });
    CHECK(r.ok && r.checks >= 19);
    std::printf("co-op modes: O7V1 own base lockstep pair: %s, %d checks, hash %016llx\n", r.ok ? "ok" : r.error.c_str(), r.checks,
                static_cast<unsigned long long>(r.finalHash));
    // The harvester replacement of the mission script (the player's event, e.g. O7V1 / A4V1) also serves every other human
    // side: a partner (own base) or the played ally that owns a refinery and has no harvester gets one by carryall.
    {
        const auto& T = templates->bin;
        auto refineryOf = [&](int house) {
            for (int i = 0; i < T.buildingCount; ++i)
                if (T.buildings[i].specialBehavior == building_behaviour::kRefinery && ((T.buildings[i].ownerHouse >> house) & 1)) return i;
            return -1;
        };
        auto harvesters = [&](const World& w, int side) {
            const Side& sd = w.sides()[static_cast<std::size_t>(side)];
            int n = 0;
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i))
                n += w.unitTemplate(sd.units[static_cast<std::size_t>(i)]).specialBehavior == behaviour::kHarvester &&
                     sd.units[static_cast<std::size_t>(i)].state != UnitState::Dead;
            return n;
        };
        auto killHarvesters = [&](World& w, int side) {
            Side& sd = w.sides()[static_cast<std::size_t>(side)];
            for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i))
                if (w.unitTemplate(sd.units[static_cast<std::size_t>(i)]).specialBehavior == behaviour::kHarvester &&
                    sd.units[static_cast<std::size_t>(i)].state != UnitState::Dead)
                    w.destroyUnit(sd.units[static_cast<std::size_t>(i)]);
        };
        auto scenario = [&](World& w, int side, int rx, int ry, const char* what) {
            const int ref = refineryOf(w.sides()[static_cast<std::size_t>(side)].house);
            CHECK(ref >= 0);
            killHarvesters(w, side);
            for (int t = 0; t < 1100; ++t) w.tick();
            CHECK(harvesters(w, side) == 0);  // no refinery: nothing is sent
            w.addBuilding(side, ref, rx, ry, false, true);  // a refinery without its own free harvester
            for (int t = 0; t < 1400; ++t) w.tick();
            const int first = harvesters(w, side);
            killHarvesters(w, side);
            CHECK(harvesters(w, side) == 0);
            for (int t = 0; t < 1400; ++t) w.tick();
            const int second = harvesters(w, side);
            std::printf("co-op modes: %s - harvester replacement for the human side %d: %d after the first loss, %d after the second\n", what,
                        side, first, second);
            CHECK(first == 1 && second == 1);
        };
        {
            auto w = make();
            scenario(*w, p.freeSide, p.spawnX + 5, p.spawnY, "O7V1 own base");
        }
        if (const Mission a4 = load("A4V1"); a4.ok) {
            const CoopPlan ap = plan(a4, "A4V1");
            if (ap.available[1]) {
                MpStart st;
                st.mission = "A4V1.MAP";
                st.map = st.mission;
                st.missionSide = a4.side;
                st.coopMode = CoopMode::Ally;
                MpPlayer h, g;
                h.name = "Host";
                h.side = a4.side;
                h.house = a4.mis.houseId[static_cast<std::size_t>(a4.side)];
                g.name = "Guest";
                g.side = ap.allySide;
                g.house = a4.mis.houseId[static_cast<std::size_t>(ap.allySide)];
                g.color = 3;
                g.peer = 1;
                st.players = {h, g};
                World w(a4.map, a4.mis, a4.tileAtr, tileData, rules, st.missionSide, -1, st.difficulty);
                applyMpCampaign(w, st, &techPos);
                CHECK(w.isHuman(ap.allySide));
                const Side& as = w.sides()[static_cast<std::size_t>(ap.allySide)];
                int bx = 20, by = 20;
                if (as.firstBuilding != -1) {
                    bx = as.buildings[static_cast<std::size_t>(as.firstBuilding)].posX / 65536 / 32 + 6;
                    by = as.buildings[static_cast<std::size_t>(as.firstBuilding)].posY / 65536 / 32;
                }
                scenario(w, ap.allySide, bx, by, "A4V1 played ally");
            }
        }
    }
#endif
}

// The "Sandstorm" shroud's noise textures (render/haze_noise.hpp): render only, pure. Both must tile, hold the
// slopes of their own heights (one fetch lights them from any side), and keep their statistics (the shaders' and
// the shader-free path's constants are tuned to them).
void testHazeNoise() {
    using render::HazeNoise;
    const HazeNoise& nz = render::hazeNoise();
    CHECK(&render::hazeNoise() == &nz);  // one bake
    CHECK(nz.cloud.size() == std::size_t(HazeNoise::kCloudSize) * HazeNoise::kCloudSize * 4);
    CHECK(nz.wisp.size() == std::size_t(HazeNoise::kWispSize) * HazeNoise::kWispSize * 4);
    for (int t = 0; t < 2; ++t) {
        const std::vector<std::uint8_t>& px = t ? nz.wisp : nz.cloud;
        const int n = t ? HazeNoise::kWispSize : HazeNoise::kCloudSize;
        if (px.size() != std::size_t(n) * n * 4) continue;
        auto h = [&](int i, int j) { return float(px[(std::size_t((j + n) % n) * n + std::size_t((i + n) % n)) * 4]) / 255.0f; };
        double mean = 0, sq = 0, slopeErr = 0;
        int clipped = 0;
        float inner = 0, seam = 0;  // the largest height step between neighbours: inside the tile, across its edges
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const std::size_t k = (std::size_t(j) * n + std::size_t(i)) * 4;
                mean += h(i, j);
                sq += double(h(i, j)) * h(i, j);
                clipped += px[k + 1] <= 1 || px[k + 1] >= 255 || px[k + 2] <= 1 || px[k + 2] >= 255;
                // the stored slope against the stored height's own central difference (height per tile)
                slopeErr += std::abs(HazeNoise::slope(px[k + 1]) - (h(i + 1, j) - h(i - 1, j)) * float(n) * 0.5f);
                slopeErr += std::abs(HazeNoise::slope(px[k + 2]) - (h(i, j + 1) - h(i, j - 1)) * float(n) * 0.5f);
                const float step = std::max(std::abs(h(i + 1, j) - h(i, j)), std::abs(h(i, j + 1) - h(i, j)));
                if (i == n - 1 || j == n - 1) seam = std::max(seam, step);
                else inner = std::max(inner, step);
            }
        const double count = double(n) * n;
        mean /= count;
        const double sd = std::sqrt(std::max(0.0, sq / count - mean * mean));
        slopeErr /= 2 * count;
        std::printf("haze noise %s: mean %.3f, spread %.3f, slope error %.2f per tile, %d clipped slopes, largest step %.3f inside / %.3f at the seam\n",
                    t ? "wisp" : "cloud", mean, sd, slopeErr, clipped, double(inner), double(seam));
        CHECK(std::abs(mean - 0.5) < 0.01);
        CHECK(sd > 0.17 && sd < 0.20);
        CHECK(clipped < int(count * 0.005));
        CHECK(slopeErr < (t ? 1.1 : 0.6));  // (the height's 8 bits: half a level over two texels)
        CHECK(seam <= inner + 1e-6f);       // it wraps: the edge is like any other place
    }
    // The wisp noise's alpha: sparse specks.
    std::size_t specks = 0;
    for (std::size_t k = 3; k < nz.wisp.size(); k += 4) specks += nz.wisp[k] > 25;
    const double share = double(specks) / double(nz.wisp.size() / 4);
    CHECK(share > 0.005 && share < 0.08);
    // The mip levels: a 2 x 2 box filter per channel.
    const std::vector<std::uint8_t> half = render::hazeNoiseHalf(nz.cloud, HazeNoise::kCloudSize);
    CHECK(half.size() == nz.cloud.size() / 4);
    if (half.size() == nz.cloud.size() / 4) {
        const int n = HazeNoise::kCloudSize;
        const int want = (int(nz.cloud[0]) + int(nz.cloud[4]) + int(nz.cloud[std::size_t(n) * 4]) + int(nz.cloud[std::size_t(n) * 4 + 4]) + 2) / 4;
        CHECK(int(half[0]) == want);
    }
}

// The storm's lightning (render/storm_lightning.hpp): render only, pure. Rare, one smooth pulse, only deep in the
// storm, and the same for the same clock, view and shroud.
void testStormLightning() {
    using render::StormLightning;
    // The schedule: one flash per 1.87 s slot, 1 .. 2.7 s after the last (owner 2026-11-27: 2 x storm-v5's 2 .. 5.5 s); a bolt with about three in ten of them.
    double prev = StormLightning::startOf(0), minGap = 1e9, maxGap = 0;
    int bolts = 0;
    for (int k = 1; k < 3000; ++k) {
        const double s = StormLightning::startOf(k);
        minGap = std::min(minGap, s - prev);
        maxGap = std::max(maxGap, s - prev);
        bolts += StormLightning::hasBolt(k);
        prev = s;
    }
    CHECK(minGap > 0.97 && maxGap < 2.8);
    CHECK(minGap > 2.0 * StormLightning::kDuration);  // at most one pulse per second (well under 3 flashes/s): each is over long before the next
    CHECK(bolts > 750 && bolts < 1050);
    // The pulse: nothing before it and after kDuration, one rise to at most 1, one fall - never a flicker - and no
    // jump from one 60 Hz frame to the next.
    CHECK(StormLightning::glowAt(0) == 0 && StormLightning::glowAt(StormLightning::kDuration) == 0 && StormLightning::glowAt(-1) == 0);
    float peak = 0, last = 0, frameStep = 0;
    int turns = 0;  // rise -> fall changes
    bool rising = true;
    for (int i = 1; i <= 2000; ++i) {
        const double t = StormLightning::kDuration * i / 2000.0;
        const float g = StormLightning::glowAt(t);
        peak = std::max(peak, g);
        if (rising && g < last - 1e-6f) rising = false, ++turns;
        else if (!rising && g > last + 1e-6f) rising = true, ++turns;
        last = g;
        frameStep = std::max(frameStep, std::abs(StormLightning::glowAt(t + 1.0 / 60.0) - g));
        CHECK(StormLightning::boltAt(t) <= 1.0f && StormLightning::boltAt(t) >= 0.0f);
    }
    CHECK(peak > 0.9f && peak <= 1.0f);
    CHECK(turns == 1);
    CHECK(frameStep < 0.45f);
    CHECK(StormLightning::boltAt(0.2) == 0);
    // Where: a 64 x 64 map with a revealed disc; the view shows all of it.
    constexpr int W = 64, H = 64;
    std::vector<char> clear(std::size_t(W) * H, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) clear[std::size_t(y) * W + std::size_t(x)] = (x - 20) * (x - 20) + (y - 30) * (y - 30) <= 81;
    const std::function<bool(int, int)> shrouded = [&](int x, int y) { return !clear[std::size_t(y) * W + std::size_t(x)]; };
    const float quad[4][2] = {{0, 0}, {W * 32.0f, 0}, {W * 32.0f, H * 32.0f}, {0, H * 32.0f}};
    StormLightning storm;
    int flashes = 0, lastK = -10;
    float lastX = 0;
    for (int k = 0; k < 300; ++k) {
        const double at = StormLightning::startOf(k) + 0.06;
        CHECK(!storm.update(at - 0.5, quad, W, H, shrouded).active);  // nothing between two flashes
        const render::StormFlash f = storm.update(at, quad, W, H, shrouded);
        if (!f.active) continue;
        ++flashes;
        // two flashes in a row never in the same spot (the slots take turns between the view's left / right part)
        if (lastK == k - 1) CHECK(std::abs(f.x - lastX) >= 0.12f * W * 32.0f - 0.5f);
        lastK = k;
        lastX = f.x;
        const float d = StormLightning::clearDistance(f.x, f.y, W, H, shrouded);
        CHECK(d >= StormLightning::kMinCells * 32.0f - 0.01f);                     // deep in the storm
        CHECK(f.radius <= d - StormLightning::kMarginCells * 32.0f + 0.01f);       // its glow ends before the edge
        CHECK(f.radius <= StormLightning::kMaxReach + 0.01f && f.radius >= 64.0f);
        CHECK(f.glow > 0.5f && f.glow <= 1.0f && f.bolt >= 0.0f && f.bolt <= 1.0f);
        for (const auto& p : f.pts) CHECK(std::hypot(p[0] - f.x, p[1] - f.y) <= f.radius * 1.25f);  // the bolt inside it
        StormLightning again;  // the same from scratch
        const render::StormFlash g = again.update(at, quad, W, H, shrouded);
        CHECK(g.active && g.x == f.x && g.y == f.y && g.radius == f.radius && g.glow == f.glow && g.bolt == f.bolt);
    }
    std::printf("storm lightning: %d of 300 slots found a place in a 64 x 64 map with a 9-cell clearing\n", flashes);
    CHECK(flashes > 250);
    // Ground revealed while it flashes: the glow keeps its margin or ends.
    {
        StormLightning s2;
        int k = 0;
        render::StormFlash f;
        for (; k < 300 && !f.active; ++k) f = s2.update(StormLightning::startOf(k) + 0.05, quad, W, H, shrouded);
        CHECK(f.active);
        const int cx = std::clamp(int(f.x / 32.0f) + 4, 0, W - 1), cy = std::clamp(int(f.y / 32.0f), 0, H - 1);
        clear[std::size_t(cy) * W + std::size_t(cx)] = 1;  // a cell 4 away is revealed
        const render::StormFlash g = s2.update(StormLightning::startOf(k - 1) + 0.07, quad, W, H, shrouded);
        const float d = StormLightning::clearDistance(g.x, g.y, W, H, shrouded);
        CHECK(!g.active || g.radius <= d - StormLightning::kMarginCells * 32.0f + 0.01f);
        clear[std::size_t(cy) * W + std::size_t(cx)] = 0;
    }
    // Nothing left of the storm in view: no lightning.
    std::fill(clear.begin(), clear.end(), 1);
    StormLightning none;
    for (int k = 0; k < 50; ++k) CHECK(!none.update(StormLightning::startOf(k) + 0.06, quad, W, H, shrouded).active);
}

// The sandstorm's motion field (render/storm_motion.hpp, storm-v5): the local speed is 1/3 .. 1/2 of v3's, varies over the
// map (some areas near 1/3, others near 1/2, smooth over ~20 .. 40 cells), and the area's own wind turns (different
// directions in different places, the main wind's direction on average). Pure.
void testStormMotion() {
    namespace sm = render::storm_motion;
    float lo = 9, hi = 0;
    double maxStep = 0;  // the largest speed change between two points one cell apart
    for (int t = 0; t < 1200; t += 37)
        for (int j = 0; j < 80; ++j)
            for (int i = 0; i < 80; ++i) {
                const float s = sm::speedAt(i * 32.0f, j * 32.0f, t);
                lo = std::min(lo, s);
                hi = std::max(hi, s);
                maxStep = std::max(maxStep, double(std::abs(s - sm::speedAt((i + 1) * 32.0f, j * 32.0f, t))));
            }
    std::printf("storm motion: speed factor %.3f .. %.3f over the map and 20 minutes (1/3 = 0.333, 1/2 = 0.5), max step per cell %.4f\n", lo, hi, maxStep);
    CHECK(lo >= 1.0f / 3.0f - 1e-4f && hi <= 0.5f + 1e-4f);
    CHECK(lo < 0.37f && hi > 0.46f);  // both the creeping and the rolling areas exist
    CHECK(maxStep < 0.02);            // smooth: no jumps
    // The velocity: the angle from the main wind at 400 spread points differs by tens of degrees, and the mean is the wind.
    const float wx = 0.908f, wy = -0.419f;
    double sx = 0, sy = 0, minDot = 1, maxDot = -1;
    int n = 0;
    for (int j = 0; j < 20; ++j)
        for (int i = 0; i < 20; ++i, ++n) {
            float v[2];
            sm::velocityAt(i * 1100.0f + 57.0f, j * 1100.0f + 311.0f, 777.0, wx, wy, v);
            const double len = std::hypot(v[0], v[1]);
            sx += v[0];
            sy += v[1];
            const double dot = (v[0] * wx + v[1] * wy) / len;
            minDot = std::min(minDot, dot);
            maxDot = std::max(maxDot, dot);
        }
    std::printf("storm motion: local wind directions %.0f .. %.0f degrees off the main wind\n", std::acos(std::min(maxDot, 1.0)) * 57.2958, std::acos(minDot) * 57.2958);
    CHECK(minDot < 0.5);  // somewhere the wind is turned by more than 60 degrees
    CHECK(sx * wx + sy * wy > 0.0 && maxDot > 0.95);
}

// The own units' clear discs (render/storm_clear.hpp): only units on revealed cells near the storm, never on shrouded ones.
void testStormClear() {
    Fixture f;
    auto w = f.world(40, 16);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 40; ++x) w->cell(x, y).shroud = x >= 20 ? 0x11 : 0;
    w->addUnit(0, kTank, 2, 8, 2, 8);    // 18 cells from the storm: no disc
    w->addUnit(0, kTank, 15, 8, 15, 8);  // 5 cells: a disc
    w->addUnit(0, kTank, 19, 3, 19, 3);  // the last revealed column: a disc
    w->addUnit(0, kTank, 25, 8, 25, 8);  // inside the storm (shrouded cell): none
    w->addUnit(1, kTank, 16, 8, 16, 8);  // another side's: none
    const formats::Templates t{};
    render::HazeLook look;
    const float quad[4][2] = {{0, 0}, {40 * 32.0f, 0}, {40 * 32.0f, 16 * 32.0f}, {0, 16 * 32.0f}};
    const int n = render::stormClearDiscs(*w, t, 0, quad, false, look);
    CHECK(n == 2);
    for (int i = 0; i < n; ++i) {
        const int cx = int(look.disc[i][0] / 32.0f), cy = int(look.disc[i][1] / 32.0f);
        CHECK(!w->shrouded(cx, cy));  // every disc's centre stands on a revealed cell
        CHECK(look.disc[i][2] > 0 && look.disc[i][3] > look.disc[i][2] && look.disc[i][3] - look.disc[i][2] <= 16.5f);
    }
    CHECK(look.disc[2][3] == 0);  // (the rest cleared)
    // Nothing of the storm in reach: no discs.
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 40; ++x) w->cell(x, y).shroud = 0;
    CHECK(render::stormClearDiscs(*w, t, 0, quad, false, look) == 0);
}

// The small gusts at the storm's end (render/storm_gusts.hpp): render only, pure. A puff starts at the storm's edge
// with the storm upwind of it, lives 1 - 3 s, stays within a few cells and is the same for the same clock, view and
// shroud.
void testStormGusts() {
    using render::StormGusts;
    // The schedule: per channel one puff per slot, wholly inside it, 3 .. 5.5 s long, 22 .. 34 px/s.
    for (int c = 0; c < StormGusts::kPuffs; ++c)
        for (int k = 0; k < 500; ++k) {
            const double start = StormGusts::startOf(c, k), life = StormGusts::lifeOf(c, k);
            CHECK(life >= 3.0 - 1e-4 && life <= 5.5 + 1e-4);
            CHECK(start >= k * StormGusts::slotLength(c) - 1e-9 && start + life <= (k + 1) * StormGusts::slotLength(c) + 1e-6);
            CHECK(StormGusts::speedOf(c, k) >= 22.0f && StormGusts::speedOf(c, k) <= 34.0f);
        }
    // Its strength: in, out, never more than 1; nothing outside its life.
    CHECK(StormGusts::envelope(0) == 0 && StormGusts::envelope(1) == 0 && StormGusts::envelope(-0.1f) == 0);
    float peak = 0, last = 0;
    int turns = 0;
    bool rising = true;
    for (int i = 1; i < 1000; ++i) {
        const float e = StormGusts::envelope(float(i) / 1000.0f);
        peak = std::max(peak, e);
        if (rising && e < last - 1e-6f) rising = false, ++turns;
        else if (!rising && e > last + 1e-6f) rising = true, ++turns;
        last = e;
    }
    CHECK(peak > 0.9f && peak <= 1.0f && turns == 1);
    // Where: a 64 x 64 map, a clearing of 9 cells round (20, 30), the wind to the east-north-east.
    constexpr int W = 64, H = 64;
    std::vector<char> clear(std::size_t(W) * H, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) clear[std::size_t(y) * W + std::size_t(x)] = (x - 20) * (x - 20) + (y - 30) * (y - 30) <= 81;
    const std::function<bool(int, int)> shrouded = [&](int x, int y) { return !clear[std::size_t(y) * W + std::size_t(x)]; };
    auto storm = [&](float x, float y) {
        const int cx = int(std::floor(x / 32.0f)), cy = int(std::floor(y / 32.0f));
        return cx < 0 || cy < 0 || cx >= W || cy >= H || shrouded(cx, cy);
    };
    const float quad[4][2] = {{0, 0}, {W * 32.0f, 0}, {W * 32.0f, H * 32.0f}, {0, H * 32.0f}};
    const float wx = 0.908f, wy = -0.419f;
    StormGusts gusts;
    int seen = 0, most = 0;
    for (int f = 0; f < 60 * 60; ++f) {  // a minute at 60 Hz
        const double clock = f / 60.0;
        const render::StormPuff* p = gusts.update(clock, quad, wx, wy, W, H, shrouded);
        StormGusts again;
        int alive = 0;
        for (int c = 0; c < StormGusts::kPuffs; ++c) {
            CHECK(p[c].alpha >= 0.0f && p[c].alpha <= StormGusts::kMaxAlpha + 1e-5f);
            if (p[c].alpha <= 0) continue;
            ++alive;
            ++seen;
            // Back along the wind from its centre the storm's edge lies at most its travel away (7 cells), and the
            // puff began on clear ground just downwind of the storm.
            const float travel = p[c].travel;  // (the puffs run on the storm's slower clock, each at its area's own speed)
            CHECK(travel >= 14.0f && travel <= 7.6f * 32.0f);
            const float x0 = p[c].x - wx * travel, y0 = p[c].y - wy * travel;
            CHECK(!storm(x0, y0));
            CHECK(storm(x0 - wx * 16.0f, y0 - wy * 16.0f));
            CHECK(p[c].size >= 30.0f && p[c].size <= 130.0f);
        }
        most = std::max(most, alive);
        if (f % 97 == 0) {  // the same from scratch (a fresh instance placed mid-life finds the same puffs)
            const render::StormPuff* q = again.update(clock, quad, wx, wy, W, H, shrouded);
            for (int c = 0; c < StormGusts::kPuffs; ++c) CHECK(q[c].x == p[c].x && q[c].y == p[c].y && q[c].alpha == p[c].alpha);
        }
    }
    std::printf("storm gusts: %.1f puffs alive on average over a minute, at most %d at once\n", seen / 3600.0, most);
    CHECK(seen > 3600 && most <= StormGusts::kPuffs);
    // No storm's edge in view: no puffs.
    std::fill(clear.begin(), clear.end(), 1);
    StormGusts none;
    const float inner[4][2] = {{640, 640}, {1280, 640}, {1280, 1280}, {640, 1280}};
    for (int f = 0; f < 600; ++f) {
        const render::StormPuff* p = none.update(f / 60.0, inner, wx, wy, W, H, shrouded);
        for (int c = 0; c < StormGusts::kPuffs; ++c) CHECK(p[c].alpha == 0);
    }
}


// Windows 7 user-data problems (docs/building.md "Windows 7"; platform/safe_fs.hpp, user_data.hpp, render/art_pack_layout.hpp).
void testUserDataAndPackLayout() {
    namespace fs = std::filesystem;
    namespace sf = platform::safefs;
    std::error_code ec;
    const fs::path root = fs::temp_directory_path(ec) / ("d2k-userdata-test-" + std::to_string(std::rand()));
    fs::remove_all(root, ec);
    auto touch = [&](const fs::path& p, const std::string& text = "x") {
        fs::create_directories(p.parent_path(), ec);
        std::ofstream(p, std::ios::binary) << text;
    };

    // --- save read-back verification ---
    {
        const std::vector<std::uint8_t> bytes = {1, 2, 3, 4, 5, 6, 7, 8};
        const fs::path f = root / "saves" / "SAVE0.SAV";
        std::string why;
        CHECK(sf::writeFileVerified(f, bytes, why));  // creates the folder, replaces nothing
        std::vector<std::uint8_t> back;
        CHECK(sf::readAll(f, back) && back == bytes);
        const std::vector<std::uint8_t> bytes2 = {9, 9, 9};
        CHECK(sf::writeFileVerified(f, bytes2, why));  // replaces an existing save
        CHECK(sf::readAll(f, back) && back == bytes2);
        // a "write" that reports success but leaves no file
        sf::WriteHooks none;
        none.write = [](const fs::path&, const std::vector<std::uint8_t>&, std::string&) { return true; };
        CHECK(!sf::writeFileVerified(f, bytes, why, &none));
        CHECK(why.find("does not exist") != std::string::npos);
        CHECK(sf::readAll(f, back) && back == bytes2);  // the old save is untouched
        // a write that leaves a truncated file
        sf::WriteHooks half;
        half.write = [](const fs::path& p, const std::vector<std::uint8_t>& b, std::string& w) {
            return sf::writeRaw(p, std::vector<std::uint8_t>(b.begin(), b.begin() + 3), w);
        };
        CHECK(!sf::writeFileVerified(f, bytes, why, &half));
        CHECK(why.find("3 of 8") != std::string::npos);
        CHECK(sf::readAll(f, back) && back == bytes2);
        // no leftover temp files
        int files = 0;
        for (const auto& e : fs::directory_iterator(root / "saves", ec)) { (void)e; ++files; }
        CHECK(files == 1);
        // ensureDir judges the result: an existing folder, a deep new one, a file in the way
        CHECK(sf::ensureDir(root / "saves"));
        CHECK(sf::ensureDir(root / "a" / "b" / "c" / ""));
        CHECK(sf::isDir(root / "a" / "b" / "c"));
        std::string dirWhy;
        CHECK(!sf::ensureDir(f / "sub", &dirWhy) && !dirWhy.empty());
        // movePath replaces a file
        touch(root / "m1.txt", "one");
        touch(root / "m2.txt", "two");
        CHECK(sf::movePath(root / "m1.txt", root / "m2.txt", why));
        CHECK(!sf::exists(root / "m1.txt") && sf::isFile(root / "m2.txt"));
    }

    // --- portable / custom user data location ---
    {
        const fs::path exe = root / "exe";
        fs::create_directories(exe, ec);
        CHECK(!platform::portableMarkerPresent(exe));
        CHECK(platform::chooseUserDir("", "", exe).source == platform::UserDirSource::System);
        touch(exe / "portable.txt", "");
        std::string which;
        CHECK(platform::portableMarkerPresent(exe, &which) && which == "portable.txt");
        auto c = platform::chooseUserDir("", "", exe);
        CHECK(c.source == platform::UserDirSource::PortableMarker && c.dir == exe / "UserData");
        c = platform::chooseUserDir("", "/somewhere/else", exe);  // --user-dir wins over the marker
        CHECK(c.source == platform::UserDirSource::CommandLine && c.dir == fs::path("/somewhere/else"));
        c = platform::chooseUserDir("/env", "/somewhere/else", exe);  // the test variable wins over everything
        CHECK(c.source == platform::UserDirSource::Env);
        fs::remove(exe / "portable.txt", ec);
        touch(exe / "portable.txt.txt", "");  // Explorer hides ".txt": the file can really be portable.txt.txt
        CHECK(platform::portableMarkerPresent(exe));
        fs::remove(exe / "portable.txt.txt", ec);
        fs::create_directories(exe / "portable", ec);  // an EMPTY portable folder is a marker ...
        CHECK(platform::portableMarkerPresent(exe));
        touch(exe / "portable" / "settings-default.ini", "");  // ... a folder with content is the read-only content mode
        CHECK(!platform::portableMarkerPresent(exe));
        CHECK(platform::chooseUserDir("", "", exe).source == platform::UserDirSource::System);
        // non-ASCII paths on a Windows without the UTF-8 code page need the short ASCII form
        CHECK(platform::needsAsciiPath("C:\\Games\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD\\AppData", false));
        CHECK(!platform::needsAsciiPath("C:\\Games\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD", true));
        CHECK(!platform::needsAsciiPath("C:\\Games\\Dune", false));
        CHECK(platform::user_data_detail::writableDir(root / "w" / "x"));
    }

    // --- art pack folders ---
    {
        namespace pl = render::packlayout;
        const fs::path ap = root / "artpacks";
        fs::create_directories(ap, ec);
        CHECK(pl::detect(ap, "opend2k-redesign").layout == pl::Layout::NotFound);
        // correct: artpacks/opend2k-redesign/pack.ini
        touch(ap / "opend2k-redesign" / "pack.ini", "[pack]\nname=x\n");
        CHECK(pl::detect(ap, "opend2k-redesign").layout == pl::Layout::Ok);
        // extras: their marker content
        touch(ap / "photo-terrain" / "cliff_albedo.d2kt");
        CHECK(pl::detect(ap, "photo-terrain").layout == pl::Layout::Ok);
        touch(ap / "ground-clutter" / "clutter" / "a.glb");
        CHECK(pl::detect(ap, "ground-clutter").layout == pl::Layout::Ok);
        touch(ap / "models-reimagined" / "models" / "unit" / "a.glb");
        CHECK(pl::detect(ap, "models-reimagined").layout == pl::Layout::Ok);
        CHECK(pl::nestedContainers(ap).empty());
        // one level too deep: artpacks/<zip name>/<pack>/ and artpacks/<pack>/<pack>/
        touch(ap / "OpenD2K-reimagined-models-pack-0.0.4" / "README.md");
        fs::remove_all(ap / "models-reimagined", ec);
        touch(ap / "OpenD2K-reimagined-models-pack-0.0.4" / "models-reimagined" / "models" / "a" / "b.glb");
        const pl::Detection nest = pl::detect(ap, "models-reimagined");
        CHECK(nest.layout == pl::Layout::Nested && nest.path == ap / "OpenD2K-reimagined-models-pack-0.0.4" / "models-reimagined");
        const auto cont = pl::nestedContainers(ap);
        CHECK(cont.size() == 1 && cont[0].filename() == "OpenD2K-reimagined-models-pack-0.0.4");
        fs::remove_all(ap / "photo-terrain", ec);
        touch(ap / "photo-terrain" / "photo-terrain" / "cliff_albedo.d2kt");
        CHECK(pl::detect(ap, "photo-terrain").layout == pl::Layout::Nested);
        CHECK(pl::nestedContainers(ap).size() == 2);
        // missing pack.ini: the folder exists but the pack's files are not in it
        fs::remove_all(ap / "opend2k-redesign", ec);
        touch(ap / "opend2k-redesign" / "README.md");
        const pl::Detection miss = pl::detect(ap, "opend2k-redesign");
        CHECK(miss.layout == pl::Layout::MissingMarker && !miss.hint.empty());
        // too shallow: the files directly in artpacks/
        fs::remove_all(ap / "opend2k-redesign", ec);
        touch(ap / "pack.ini", "[pack]\n");
        touch(ap / "DATA" / "1.png");
        const pl::Detection shallow = pl::detect(ap, "opend2k-redesign");
        CHECK(shallow.layout == pl::Layout::TooShallow && shallow.hint.find("opend2k-redesign") != std::string::npos);
        // the Russian voices are no art pack
        touch(ap / "ru-ai-voices" / "GAMESFX" / "x.AUD");
        CHECK(!pl::voicesHint(ap, (root / "Voices" / "ru-ai").string()).empty());
        fs::create_directories(root / "Voices" / "ru-ai" / "GAMESFX", ec);
        CHECK(pl::voicesHint(ap, (root / "Voices" / "ru-ai").string()).empty());
    }
    fs::remove_all(root, ec);
}

int main() {
    if (std::getenv("D2K_TEST_QOL_ONLY")) {  // the QOL / gameplay addition tests alone
        testAlertLog();
        testAffordEta();
        testAttackMove();
        testPatrol();
        testVeterancy();
        testBuildPlans();
        std::printf("%s\n", failures ? "QOL TESTS FAILED" : "qol tests passed");
        return failures ? 1 : 0;
    }
    if (std::getenv("D2K_TEST_PANSLIDE_ONLY")) { testPanSlide(); std::printf("%s\n", failures ? "FAILED" : "panslide ok"); return failures ? 1 : 0; }
    if (std::getenv("D2K_TEST_MPUNITS_ONLY")) { testMultiplayerOnlyUnits(); std::printf("%s\n", failures ? "FAILED" : "mpunits ok"); return failures ? 1 : 0; }
    if (std::getenv("D2K_TEST_MCV_ONLY")) { testMcvReinforcementDeploys(); std::printf("%s\n", failures ? "FAILED" : "mcv ok"); return failures ? 1 : 0; }
    if (std::getenv("D2K_TEST_ENTER_ONLY")) { testEnterOrders(); testRepairPad(); std::printf("%s\n", failures ? "FAILED" : "enter ok"); return failures ? 1 : 0; }
    if (std::getenv("D2K_TEST_SCROLL_ONLY")) {
        testScrollClassifier();
        std::printf("%s\n", failures == 0 ? "scroll tests passed" : "SCROLL TESTS FAILED");
        return failures == 0 ? 0 : 1;
    }
    if (std::getenv("D2K_TEST_NETFRAME_ONLY")) {  // the frame stability test alone
        testNetFrameStability();
        std::printf("%s\n", failures == 0 ? "netframe tests passed" : "NETFRAME TESTS FAILED");
        return failures == 0 ? 0 : 1;
    }
    if (std::getenv("D2K_TEST_CONTENT_ONLY")) {  // the lobby content fingerprint tests alone
        testLobbyContent();
        testFileTransfer();
        std::printf("%s\n", failures == 0 ? "content tests passed" : "CONTENT TESTS FAILED");
        return failures == 0 ? 0 : 1;
    }
    if (std::getenv("D2K_TEST_COOP_ONLY")) {  // quick run of the co-op mode tests
        testCoopModes();
        std::printf(failures ? "%d co-op test failures\n" : "all co-op tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (std::getenv("D2K_TEST_ONLINE_ONLY")) {  // the internet mesh test alone
        testOnlineMesh();
        std::printf("%s\n", failures == 0 ? "online mesh test passed" : "ONLINE MESH TEST FAILED");
        return failures == 0 ? 0 : 1;
    }
    if (std::getenv("D2K_TEST_MESH_ONLY")) {  // the mesh / delay / pause rules / saves / replays tests alone
        testNetMesh();
    testNetFrameStability();
        testOnlineMesh();
        std::printf("%s\n", failures == 0 ? "mesh tests passed" : "MESH TESTS FAILED");
        return failures == 0 ? 0 : 1;
    }
    if (std::getenv("D2K_TEST_STORM_ONLY")) {  // quick run of the sandstorm tests (docs/enhanced-graphics.md)
        testStormLightning();
        testStormGusts();
        testStormMotion();
        testStormClear();
        std::printf("%s\n", failures == 0 ? "storm tests passed" : "FAILED");
        return failures == 0 ? 0 : 1;
    }
    if (std::getenv("D2K_TEST_MP_ONLY")) {  // quick run of the multiplayer tests (docs/multiplayer.md)
        testMultiplayerSynthetic();
        testControlGroupsSync();
        testNetLoopback();
        testCoopCutscenes();
        testMultiplayerSkirmish();
        testCoopTakeAlly();
        testLobby();
    testLobbyContent();
        testLobbyContent();
        testFileTransfer();
        testLobbyGames();
        testNetMesh();
    testNetFrameStability();
        testOnlineMesh();
        testCoopModes();
        std::printf(failures ? "%d multiplayer test failures\n" : "all multiplayer tests passed\n", failures);
        return failures ? 1 : 0;
    }
    if (std::getenv("D2K_TEST_E8_ONLY")) {  // the Emperor campaign checks (E8 among them; + the D2K_E8_PROBE company log) alone
        testEmperorCampaign();
        std::printf("%s\n", failures ? "FAILED" : "Emperor campaign tests passed");
        return failures ? 1 : 0;
    }
    if (std::getenv("D2K_TEST_E7_ONLY")) {  // E7 checks (+ the D2K_E7_PROBE balance log) alone
        testEmperorE7();
        std::printf("%s\n", failures ? "FAILED" : "E7 tests passed");
        return failures ? 1 : 0;
    }
    if (std::getenv("D2K_TEST_EXT_ONLY")) {  // quick run of the extended-event tests
        if (std::getenv("D2K_EXT_SCAN")) { scanExtendedMissions(); return 0; }
        testCrushInfantry();
        testExtendedEvents();
        testExtendedCheckTilesUnit();
        testExtendedRealMissions();
        testRazorbackHarkonnenMcv();
        testStarportSlotSwap();
        testStipendEvent();
        testEmptySideStart();
        testEmperorCampaign();
        testEmperorE7();
        testEmperorE9();
        std::printf("%s\n", failures ? "FAILED" : "extended tests passed");
        return failures ? 1 : 0;
    }
    if (const char* data = std::getenv("D2K_BENCH_4PLAY1_DATA")) return benchmarkMinorErg(data);
    if (std::getenv("D2K_BENCH_MP")) {
        Fixture f;
        auto w = f.world(64, 48);
        w->setModernMovement(true);
        for (int y = 0; y < 48; ++y)
            if (y != 23 && y != 24) w->cell(32, y).flags = 0;
        std::vector<int> tanks;
        for (int i = 0; i < 64; ++i) {
            const int x = 4 + 2 * (i % 8), y = 12 + 2 * (i / 8);
            tanks.push_back(w->addUnit(0, kTank, x, y, x, y));
        }
        auto measureTicks = [&]() {
            const auto begin = std::chrono::steady_clock::now();
            for (int i = 0; i < 600; ++i) w->tick();
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        };
        const double idle = measureTicks();
        for (int id : tanks) w->orderMove(0, id, 50, 24);
        const double movement = measureTicks();
        const auto begin = std::chrono::steady_clock::now();
        std::uint64_t hash = 0;
        SaveWriter scratch;
        for (int i = 0; i < 50; ++i) hash = worldSyncHash(*w, scratch);
        const double hashMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() / 50;
        const auto snap = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; ++i) (void)saveWorldState(*w);
        const double snapshotMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - snap).count() / 20;
        SaveWriter exact;
        const auto both = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; ++i) {
            writeSyncAndSnapshot(*w, scratch, exact);
            hash = fnv1a64(scratch.data());
        }
        const double checkpointMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - both).count() / 20;
        if (exact.data() != saveWorldState(*w) || hash != worldSyncHash(*w)) return 1;
        std::printf("checkpoint_ms=%.3f ", checkpointMs);
        std::printf("idle600=%.2f move600=%.2f sync_ms=%.3f snapshot_ms=%.3f hash=%016llx\n",
                    idle, movement, hashMs, snapshotMs, static_cast<unsigned long long>(hash));
        return 0;
    }
    if (std::getenv("D2K_TEST_MODERN_ONLY")) {  // quick run of the Modern movement tests (not the soak)
        testModernDiagonal();
        testModernGroupChoke();
        testModernHeadOn();
        testModernHarvesterCycle();
        testHarvesterAirlift();
        testModernLeaveBuildingCell();
        testPlacementExitPreview();
        testModernSingleVehicleLeavesDock();
        testModernDockPocket();
        testModernParkedConvoy();
        testModernRoundStandingUnits();
        testModernGroupAttack();
        testModernAttackWhileMoving();
        testModernGuardChase();
        testModernHarvesterThroughInfantry();
        testModernGroupMove();
        testModernSaveRoundTrip();
        std::printf("%s\n", failures ? "FAILED" : "modern tests passed");
        return failures ? 1 : 0;
    }
    testRandom();
    testLighting();
    testCameraSmooth();
    testAlertLog();
    testAffordEta();
    testPanSlide();
    testScrollClassifier();
    testUserDataAndPackLayout();
    testModelTextures();
    testSmoothDrive();
    testModernDiagonal();
    testModernGroupChoke();
    testModernHeadOn();
    testModernHarvesterCycle();
    testHarvesterAirlift();
    testModernLeaveBuildingCell();
    testPlacementExitPreview();
    testModernSingleVehicleLeavesDock();
    testModernDockPocket();
    testModernParkedConvoy();
    testModernRoundStandingUnits();
    testModernGroupAttack();
    testModernAttackWhileMoving();
    testModernGuardChase();
    testModernHarvesterThroughInfantry();
    testModernGroupMove();
    testModernSaveRoundTrip();
    testModernSoak();
    testGeometry();
    testObjectPool();
    testOrderLimit();
    testUnitLimit();
    testSpawnFields();
    testSpeed();
    testInfantrySubcells();
    testInfantryJoinGroup();
    testFindPath();
    testVehicleMove();
    testBlockedTarget();
    testBoxedInNearGoal();
    testInfantryAnimation();
    testSinCosTable();
    testAttackUnitKills();
    testBulletFlight();
    testTurretEngages();
    testInfantryDeath();
    testBuildingDeathSequence();
    testCrushInfantry();
    testLeavingBuildingInfantryDamage();
    testSmartOrder();
    testForceAttackGround();
    testForceMoveCrush();
    testTurretForceAttack();
    testGuardRetreat();
    testRealMission();
    testRealCombatSoak();
    testHarvestCell();
    testHarvesterRefusesOrdersWhileDocked();
    testUnloadCredits();
    testStorageCap();
    testSpendAndDrip();
    testPowerBalance();
    testUpgradeUnlocks();
    testUnitProduction();
    testPrimaryClick();
    testBuildingPlacement();
    testSellAndRepair();
    testMcvDeploy();
    testNextUnitOnTile();
    testDeployRules();
    testFreeHarvesterDelivery();
    testStarportPurchase();
    testStarportBlockedDelivery();
    testStarportPrices();
    testStarportLost();
    testAirStrike();
    testAiStarport();
    testAiBerserkPatch();
    testStarportSoak();
    testRealEconomy();
    testHardAiBuildRate();
    testShroudReveal();
    testShroudUnitSight();
    testMissionTimerMessage();
    testMissionWinWhenEnemyDestroyed();
    testSoundQueue();
    testSoundPositional();
    testAudioStallWatch();
    testSoundEvents();
    testSpeechPolicy();
    testSkirmishDefaultRules();
    testSkirmishSpawn();
    testMultiplayerSynthetic();
    testControlGroupsSync();
    testNetLoopback();
    testMultiplayerSkirmish();
    testCoopTakeAlly();
    testLobby();
    testLobbyContent();
    testFileTransfer();
    testLobbyGames();
    testNetMesh();
    testNetFrameStability();
    testOnlineMesh();
    testCoopModes();
    testMcvReinforcementDeploys();
    testMultiplayerOnlyUnits();
    testAiSoak();
    testBuildingSkirt();
    testSandworm();
    testSpiceBloom();
    testStealthCloak();
    testRepairPad();
    testEnterOrders();
    testDeviator();
    testAuditSoak();
    testSaveRoundTrip();
    testTacticalPauseOrders();
    testCampaignScore();
    testCheatCredits();
    testCheatTechAndOverrides();
    testCheatDelivery();
    testCheatSpawn();
    testCheatSaveRoundTrip();
    testCheatReinforcements();
    testRallyPoint();
    testReinforcementSaveRoundTrip();
    testQueuedMove();
    testAttackMove();
    testAttackMoveSaveRoundTrip();
    testPatrol();
    testVeterancy();
    testBuildPlans();
    testAutoQueueCounts();
    testAutoQueueOrder();
    testAutoQueueCancel();
    testAutoQueueSaveRoundTrip();
    testExtendedEvents();
    testExtendedCheckTilesUnit();
    testExtendedRealMissions();
    testRazorbackHarkonnenMcv();
    testPlayAs();
    testStarportSlotSwap();
    testStipendEvent();
    testEmptySideStart();
    testEmperorCampaign();
    testEmperorE7();
    testEmperorE9();
    testResolution3D();
    testFramePace();
    testKeyRouting();
    testLobbyBriefing();
    testCoopCutscenes();
    testLightGrid();
    testWorkLampHold();
    testShroudField();
    testHazeNoise();
    testStormLightning();
    testStormGusts();
    testStormMotion();
    testStormClear();
    testCargoHang();
    testFlyerMotion();
    std::printf("%s\n", failures ? "FAILED" : "all game tests passed");
    return failures ? 1 : 0;
}
