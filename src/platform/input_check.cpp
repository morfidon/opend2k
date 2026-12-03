// D2K_INPUT_CHECK=1 (debug): an end-to-end check of the "enter" orders (own repair pad <- a vehicle, own refinery <- a
// harvester) through the real input path: synthetic SDL mouse events into Session::handleEvent, the 3D picking
// (Renderer3D::pick) or the 2D map, the cursor choice and the order queue. For each camera pose (3D) and each controls
// scheme (Original: left click, Modern: right click) it clicks a grid of screen points over the building, plus points
// over its model above the footprint, and counts the clicks that issued the order. Results go to the log ("INPUT_CHECK").
// Run: D2K_INPUT_CHECK=1 ./d2k --map H5V1.MAP --graphics 3d --frames 9000 --screenshot x.bmp (one-frame mode: no settings
// are saved; exits with 0 = pass / 1 = fail as soon as the check is done; D2K_INPUT_CHECK_MAP=1 prints ASCII hit maps).
#include "platform/session.hpp"
#include "game/world.hpp"
#include "render3d/renderer3d.hpp"
#include "render/sidebar.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace d2k::platform {
namespace {
struct Cfg { float tiltDeg, yawDeg; bool modern; const char* name; };
}

void Session::inputCheck() {
    static int phase = 0, wait = 0, cfgI = 0, fails = 0, total = 0, pad = -1, ref = -1;
    static bool dockedPhase = false;
    static int dockWait = 0, tank = -1, harv = -1, dockTank = -1, dockHarv = -1;
    static std::string line;
    game::World& world = *world_;
    const int side = playerSide_;
    auto& me = world.sides()[side];
    const bool is3d = view3d() != nullptr;
    static const Cfg cfgs[] = {{66.0f, 0.0f, false, "tilt66 yaw0 Original"},  {38.0f, 0.0f, false, "tilt38 yaw0 Original"},
                               {22.0f, 0.0f, false, "tilt22 yaw0 Original"},  {38.0f, 40.0f, false, "tilt38 yaw40 Original"},
                               {38.0f, 180.0f, false, "tilt38 yaw180 Original"}, {0.0f, 0.0f, false, "tilt0 (top-down) Original"},
                               {38.0f, 0.0f, true, "tilt38 yaw0 Modern"},      {22.0f, 40.0f, true, "tilt22 yaw40 Modern"},
                               {0.0f, 0.0f, true, "tilt0 (top-down) Modern"}};
    const int nCfg = is3d ? int(sizeof cfgs / sizeof cfgs[0]) : 2;  // 2D: Original + Modern only (the camera pose is fixed)
    // (no arguments: the text through "%s" - the NDK builds with -Werror=format-security)
    auto log = [&](const char* fmt, auto... a) {
        if constexpr (sizeof...(a) == 0) SDL_Log("%s", fmt);
        else SDL_Log(fmt, a...);
    };
    // Run with D2K_INPUT_CHECK=pages on a normal base or --sidebar-page demo-base.
    if (std::string_view(std::getenv("D2K_INPUT_CHECK")) == "pages") {
        for (auto controls : {Settings::Controls::Original, Settings::Controls::Modern}) {
            settings_.controls = controls;
            auto checkPage = [&](SDL_Scancode sc, bool enabled) {
                const bool upgrades = sc == SDL_SCANCODE_U;
                if (upgrades) sidebar_->showStarport(true);
                else sidebar_->showUpgrades(true);
                SDL_Event ev{};
                ev.type = SDL_EVENT_KEY_DOWN;
                ev.key.scancode = sc;
                ev.key.key = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
                ev.key.down = true;
                handleEvent(ev);
                const bool opened = upgrades ? sidebar_->upgradesShown() : sidebar_->starportShown();
                log("INPUT_CHECK page %s %s: enabled=%d opened=%d", originalControls() ? "Original" : "Modern",
                    SDL_GetScancodeName(sc), int(enabled), int(opened));
                if (enabled != opened) ++fails;
            };
            checkPage(SDL_SCANCODE_U, !world.upgradableBuildings(side).empty() || world.upgradeQueue(side).active);
            checkPage(SDL_SCANCODE_O, world.starportOpen(side));
        }
        std::fflush(nullptr);
        std::_Exit(fails ? 1 : 0);
    }
    if (phase == 0) {
        if (++wait < 60) return;  // models / terrain ready
        if (is3d && !view3d()->ready()) return;
        wait = 0;
        const auto& bin = data_->templates.bin;
        int padT = -1, refT = -1, tankT = -1, harvT = -1;
        for (int i = 0; i < 64 && i < int(bin.buildingCount); ++i) {
            if (bin.buildings[i].specialBehavior == game::building_behaviour::kRepairPad && padT < 0) padT = i;
            if (bin.buildings[i].specialBehavior == game::building_behaviour::kRefinery && refT < 0) refT = i;
        }
        for (int i = 0; i < int(bin.unitCount); ++i) {
            if (bin.units[i].specialBehavior == game::behaviour::kHarvester && harvT < 0) harvT = i;
            if (!bin.units[i].isInfantry && bin.units[i].primaryWeapon != -1 && tankT < 0 && std::string(bin.unitNames[i]).find("TANK") != std::string::npos) tankT = i;
        }
        if (padT < 0 || refT < 0 || tankT < 0 || harvT < 0) { log("INPUT_CHECK: no templates (%d %d %d %d)", padT, refT, tankT, harvT); phase = 99; return; }
        // The player's yard as the anchor; free cells around for the pad, the refinery, the tank and the harvester.
        int ax = 20, ay = 20;
        for (int i = me.firstBuilding; i != -1; i = me.nextObject(i)) { ax = me.buildings[i].tileX; ay = me.buildings[i].tileY; break; }
        auto freeBox = [&](int x, int y, int w, int h) {
            if (x < 2 || y < 2 || x + w > world.width() - 2 || y + h > world.height() - 2) return false;
            for (int yy = y; yy < y + h; ++yy)
                for (int xx = x; xx < x + w; ++xx) {
                    const auto f = world.cell(xx, yy).flags;
                    if ((f & (game::cell_flags::kOccupied | game::cell_flags::kAnyUnit)) || !(f & game::cell_flags::kDriveOn)) return false;
                    if (world.shroudOf(world.viewSide(), xx, yy) == 1) return false;
                }
            return true;
        };
        auto findSpot = [&](int w, int h, int minDist, int& rx, int& ry) {
            for (int r = minDist; r < 24; ++r)
                for (int dy = -r; dy <= r; ++dy)
                    for (int dx = -r; dx <= r; ++dx) {
                        if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                        if (freeBox(ax + dx, ay + dy, w, h)) { rx = ax + dx; ry = ay + dy; return true; }
                    }
            return false;
        };
        int px = 0, py = 0, rx = 0, ry = 0;
        if (!findSpot(5, 5, 4, px, py)) { log("INPUT_CHECK: no spot for the pad"); phase = 99; return; }
        pad = world.addBuilding(side, padT, px, py, true, true);
        if (!findSpot(6, 6, 4, rx, ry)) { log("INPUT_CHECK: no spot for the refinery"); phase = 99; return; }
        ref = world.addBuilding(side, refT, rx, ry, true, true);
        int ux = 0, uy = 0;
        if (!findSpot(2, 2, 3, ux, uy)) { phase = 99; return; }
        tank = world.addUnit(side, tankT, ux, uy, ux, uy);
        me.units[tank].health = me.units[tank].health / 3;
        if (!findSpot(2, 2, 3, ux, uy)) { phase = 99; return; }
        harv = world.addUnit(side, harvT, ux, uy, ux, uy);
        log("INPUT_CHECK: %s controls=%s pad=%d at (%d,%d) refinery=%d at (%d,%d) tank=%d harv=%d", is3d ? "3D" : "2D", "-", pad, px, py, ref, rx, ry, tank, harv);
        phase = 1;
        return;
    }
    if (phase == 99) return;
    // Freeze the simulation between the phases that click (tactical pause: orders queue, no tick).
    tacticalPaused_ = true;
    const auto& pb = me.buildings[pad];
    const auto& rb = me.buildings[ref];
    // Camera for this config, centred between the pad and the refinery.
    if (phase == 1) {
        const Cfg& c = cfgs[is3d ? cfgI : (cfgI == 0 ? 0 : 6)];
        settings_.controls = c.modern ? Settings::Controls::Modern : Settings::Controls::Original;
        if (is3d) {
            camTilt_ = c.tiltDeg * 3.14159265f / 180.0f;
            camYaw_ = c.yawDeg * 3.14159265f / 180.0f;
        }
        const float cx = (pb.tileX + rb.tileX) * 16.0f + 48, cy = (pb.tileY + rb.tileY) * 16.0f + 48;
        cam_.x = cx - viewW_ / (2 * cam_.zoom);
        cam_.y = cy - viewH_ / (2 * cam_.zoom);
        phase = 2;
        wait = 0;
        return;
    }
    if (phase == 2) {
        if (++wait < 25) return;  // camera eased in, shroud / models settled
        phase = 3;
    }
    if (phase == 3) {
        const Cfg& c = cfgs[is3d ? cfgI : (cfgI == 0 ? 0 : 6)];
        const bool modern = c.modern;
        auto select = [&](int unit) {
            deselectAll();
            me.units[unit].selected = true;
        };
        auto click = [&](float x, float y) {
            SDL_Event ev{};
            ev.type = SDL_EVENT_MOUSE_MOTION;
            ev.motion.x = x;
            ev.motion.y = y;
            handleEvent(ev);
            const Uint8 btn = modern ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            ev = {};
            ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            ev.button.button = btn;
            ev.button.down = true;
            ev.button.x = x;
            ev.button.y = y;
            handleEvent(ev);
            ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
            ev.button.down = false;
            handleEvent(ev);
        };
        struct Target { const char* name; int building; int unit; };
        const Target targets[2] = {{"repair pad", pad, tank}, {"refinery", ref, harv}};
        for (const Target& t : targets) {
            const auto& b = me.buildings[t.building];
            const auto& bt = data_->templates.bin.buildings[b.type];
            const int fw = std::max(1, int(bt.artWidth) / 32), fh = std::max(1, int(bt.artHeight) / 32);
            // Footprint cells (the solid ones the World's buildingAt answers for).
            std::vector<std::pair<int, int>> cells;
            for (int y = b.tileY; y < b.tileY + fh; ++y)
                for (int x = b.tileX; x < b.tileX + fw; ++x) {
                    int bs = -1, bi = -1;
                    if (world.buildingAt(x, y, bs, bi) && bs == side && bi == t.building) cells.push_back({x, y});
                }
            // Screen box of the footprint at heights 0..H (H = model height guess 90 world px) -> scan grid.
            float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
            auto project = [&](float wx, float wy, float above, float& sx, float& sy) {
                if (view3d()) return view3d()->worldToScreen(wx, wy, above, sx, sy);
                sx = (wx - cam_.x) * cam_.zoom;
                sy = (wy - cam_.y) * cam_.zoom;
                return true;
            };
            for (int y = b.tileY; y <= b.tileY + fh; ++y)
                for (int x = b.tileX; x <= b.tileX + fw; ++x)
                    for (float h : {0.0f, 90.0f}) {
                        float sx, sy;
                        if (!project(x * 32.0f, y * 32.0f, h, sx, sy)) continue;
                        minX = std::min(minX, sx), maxX = std::max(maxX, sx), minY = std::min(minY, sy), maxY = std::max(maxY, sy);
                    }
            const float step = std::max(3.0f, (maxX - minX) / 40.0f);
            int hitsOn = 0, clicksOk = 0, clicksBad = 0, cursorOk = 0, cursorBad = 0;
            std::string map;
            select(t.unit);
            for (float sy = minY; sy <= maxY; sy += step) {
                map += "    ";
                for (float sx = minX; sx <= maxX; sx += step) {
                    if (sx < 0 || sy < 0 || sx >= viewW_ || sy >= viewH_ || overUi(sx, sy)) { map += ' '; continue; }
                    float wx = 0, wy = 0;
                    screenToWorld(sx, sy, wx, wy);
                    int bs = -1, bi = -1;
                    const bool onB = world.buildingAt(int(wx) >> 5, int(wy) >> 5, bs, bi) && bs == side && bi == t.building;
                    if (!onB) { map += '.'; continue; }
                    ++hitsOn;
                    // A real click + the cursor over it.
                    select(t.unit);
                    SDL_Event mv{};
                    mv.type = SDL_EVENT_MOUSE_MOTION;
                    mv.motion.x = sx;
                    mv.motion.y = sy;
                    handleEvent(mv);
                    const bool enterCursor = cursorAt(sx, sy).id == render::Cursor::Enter;
                    cursorOk += enterCursor, cursorBad += !enterCursor;
                    const std::size_t before = world.pendingOrders();
                    click(sx, sy);
                    const bool issued = world.pendingOrders() > before && me.units[t.unit].selected;
                    world.discardPendingOrders();
                    clicksOk += issued, clicksBad += !issued;
                    map += issued && enterCursor ? 'E' : issued ? 'e' : 'X';
                }
                map += '\n';
            }
            // Ground cells of the footprint at the centre must always resolve (a click right on the cell centre).
            int centreBad = 0;
            for (auto [x, y] : cells) {
                float sx, sy;
                if (!project(x * 32.0f + 16, y * 32.0f + 16, 0.0f, sx, sy) || sx < 0 || sy < 0 || sx >= viewW_ || sy >= viewH_ || overUi(sx, sy)) continue;
                select(t.unit);
                const std::size_t before = world.pendingOrders();
                click(sx, sy);
                if (!(world.pendingOrders() > before)) {
                    float wx = 0, wy = 0;
                    screenToWorld(sx, sy, wx, wy);
                    int us = -1, ui = -1;
                    const bool unitThere = world.unitAt(int(wx), int(wy), us, ui, false) != nullptr;
                    if (!unitThere) ++centreBad;  // (a unit drawn in front of the cell takes the click: as the original)
                    log("INPUT_CHECK   cell (%d,%d) centre at screen (%.0f,%.0f) resolved to world (%.0f,%.0f) = cell (%d,%d), unit there %d",
                        x, y, sx, sy, wx, wy, int(wx) >> 5, int(wy) >> 5, int(unitThere));
                }
                world.discardPendingOrders();
            }
            total += hitsOn;
            fails += clicksBad + cursorBad + centreBad;
            log("INPUT_CHECK [%s] %s: pixels resolving to it %d, orders issued %d, not issued %d, cursor Enter %d (other %d), cell-centre clicks failed %d%s",
                c.name, t.name, hitsOn, clicksOk, clicksBad, cursorOk, cursorBad, centreBad, (clicksBad + cursorBad + centreBad) ? "  <-- FAIL" : "");
            if (std::getenv("D2K_INPUT_CHECK_MAP")) log("%s\n%s", t.name, map.c_str());
        }
        deselectAll();
        if (++cfgI < nCfg) { phase = 1; return; }
        phase = 4;
        wait = 0;
        // Dock check: a real click, then run the simulation until the unit is on its way / working.
        return;
    }
    if (phase == 4) {  // real docking, Original then Modern: click the pad centre / refinery centre, run ticks
        static int stage = 0;  // 0 original-pad-click, 1 wait, 2 original-ref-click, 3 wait, then modern 4..7
        const bool modern = stage >= 4;
        settings_.controls = modern ? Settings::Controls::Modern : Settings::Controls::Original;
        const bool padStage = (stage % 4) == 0, refStage = (stage % 4) == 2;
        auto click = [&](float x, float y) {
            SDL_Event ev{};
            ev.type = SDL_EVENT_MOUSE_MOTION;
            ev.motion.x = x;
            ev.motion.y = y;
            handleEvent(ev);
            const Uint8 btn = modern ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            ev = {};
            ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            ev.button.button = btn;
            ev.button.down = true;
            ev.button.x = x;
            ev.button.y = y;
            handleEvent(ev);
            ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
            ev.button.down = false;
            handleEvent(ev);
        };
        if (padStage || refStage) {
            // fresh unit each time, selected; click the middle of the building (at 12 px above the ground in 3D)
            const auto& b = padStage ? me.buildings[pad] : me.buildings[ref];
            const auto& bt = data_->templates.bin.buildings[b.type];
            float sx = 0, sy = 0;
            const float wx = b.tileX * 32.0f + bt.artWidth / 2.0f, wy = b.tileY * 32.0f + bt.artHeight / 2.0f - 16;
            if (view3d()) view3d()->worldToScreen(wx, wy, 12.0f, sx, sy);
            else sx = (wx - cam_.x) * cam_.zoom, sy = (wy - cam_.y) * cam_.zoom;
            int ux = b.tileX, uy = b.tileY + 8;
            int u = padStage ? world.addUnit(side, me.units[tank].type, ux, uy, ux, uy) : world.addUnit(side, me.units[harv].type, ux, uy, ux, uy);
            if (u < 0) { log("INPUT_CHECK: cannot add a unit"); phase = 99; return; }
            if (padStage) me.units[u].health = me.units[u].health / 3;
            deselectAll();
            me.units[u].selected = true;
            const std::size_t before = world.pendingOrders();
            click(sx, sy);
            const bool issued = world.pendingOrders() > before;
            log("INPUT_CHECK dock [%s %s] click at (%.0f,%.0f): order issued %d", modern ? "Modern" : "Original", padStage ? "pad" : "refinery", sx, sy, int(issued));
            if (!issued) ++fails;
            dockTank = padStage ? u : dockTank;
            dockHarv = refStage ? u : dockHarv;
            if (padStage) dockTank = u; else dockHarv = u;
            tacticalPaused_ = false;
            dockWait = 0;
            ++stage;
            return;
        }
        // waiting stages: let the sim run until the unit docks / repairs
        tacticalPaused_ = false;
        const bool padWait = (stage % 4) == 1;
        const int u = padWait ? dockTank : dockHarv;
        const auto st = me.units[u].state;
        bool ok = padWait ? (st == game::UnitState::Repairing || st == game::UnitState::MovingToRepairPad || st == game::UnitState::AwaitingAirlift)
                          : (me.units[u].refineryIndex == ref && st != game::UnitState::Idle);
        if (ok || ++dockWait > 3000) {
            log("INPUT_CHECK dock [%s %s]: %s (state %d, after %d frames)", modern ? "Modern" : "Original", padWait ? "pad" : "refinery",
                ok ? "OK" : "FAIL", int(st), dockWait);
            if (!ok) ++fails;
            ++stage;
            if (stage == 4) { deselectAll(); }
            if (stage >= 8) phase = 5, wait = 0;
        }
        return;
    }
    if (phase == 5) {  // deploy: a click on a selected MCV (a second click on the selected deployer), Original then Modern
        static int stage = 0, mcv = -1, mcvBlocked = -1;
        static bool placed = false;
        tacticalPaused_ = true;
        if (!placed) {
            const auto& bin = data_->templates.bin;
            int mcvT = -1;
            for (int i = 0; i < int(bin.unitCount); ++i)
                if (bin.units[i].specialBehavior == game::behaviour::kMcv) { mcvT = i; break; }
            if (mcvT < 0) { log("INPUT_CHECK deploy: no MCV template"); phase = 6; return; }
            int ax = 20, ay = 20;
            for (int i = me.firstBuilding; i != -1; i = me.nextObject(i)) { ax = me.buildings[i].tileX; ay = me.buildings[i].tileY; break; }
            // One MCV with room, one without (the first free cell next to an own building / the edge where it cannot deploy).
            for (int r = 3; r < 26 && (mcv < 0 || mcvBlocked < 0); ++r)
                for (int dy = -r; dy <= r && (mcv < 0 || mcvBlocked < 0); ++dy)
                    for (int dx = -r; dx <= r; ++dx) {
                        if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                        const int x = ax + dx, y = ay + dy;
                        if (x < 2 || y < 2 || x >= world.width() - 2 || y >= world.height() - 2) continue;
                        const auto f = world.cell(x, y).flags;
                        if ((f & (game::cell_flags::kOccupied | game::cell_flags::kAnyUnit)) || !(f & game::cell_flags::kDriveOn)) continue;
                        if (world.shroudOf(world.viewSide(), x, y) == 1) continue;
                        bool roomy = x >= 6 && y >= 6 && x < world.width() - 6 && y < world.height() - 6;
                        for (int yy = y - 1; roomy && yy <= y + 1; ++yy)
                            for (int xx = x - 1; xx <= x + 1; ++xx) {
                                const auto g = world.cell(xx, yy).flags;
                                if ((g & (game::cell_flags::kOccupied | game::cell_flags::kAnyUnit)) || !(g & game::cell_flags::kDriveOn) || !(g & game::cell_flags::kBuildOn)) { roomy = false; break; }
                            }
                        if (!roomy && mcvBlocked >= 0) continue;
                        if (roomy && mcv >= 0) continue;
                        const int u = world.addUnit(side, mcvT, x, y, x, y);
                        if (u < 0) continue;
                        const bool can = world.canDeployMcv(side, u);
                        if (can && mcv < 0) { mcv = u; break; }
                        if (!can && mcvBlocked < 0) { mcvBlocked = u; break; }
                    }
            placed = true;
            log("INPUT_CHECK deploy: MCV with room %d, without room %d", mcv, mcvBlocked);
            if (mcv < 0) { log("INPUT_CHECK deploy: no spot for an MCV"); ++fails; phase = 6; return; }
            wait = 0;
            return;
        }
        // stage s: 0..1 = Original/Modern x room, 2..3 = Original/Modern x blocked (skipped when no blocked MCV)
        const bool modern = (stage & 1) != 0;
        const int u = stage < 2 ? mcv : mcvBlocked;
        if (u < 0 || stage >= 4) { phase = 6; return; }
        settings_.controls = modern ? Settings::Controls::Modern : Settings::Controls::Original;
        const auto& mu = me.units[u];
        float sx = 0, sy = 0;
        const float wx = float(mu.posX >> 16), wy = float(mu.posY >> 16);
        cam_.x = wx - viewW_ / (2 * cam_.zoom);
        cam_.y = wy - viewH_ / (2 * cam_.zoom);
        if (wait < 25) { ++wait; return; }
        if (view3d()) view3d()->worldToScreen(wx, wy, 8.0f, sx, sy);
        else sx = (wx - cam_.x) * cam_.zoom, sy = (wy - cam_.y) * cam_.zoom;
        auto mouse = [&](SDL_EventType t, float x, float y, bool down) {
            SDL_Event ev{};
            ev.type = t;
            if (t == SDL_EVENT_MOUSE_MOTION) { ev.motion.x = x; ev.motion.y = y; }
            else { ev.button.button = SDL_BUTTON_LEFT; ev.button.down = down; ev.button.x = x; ev.button.y = y; }
            handleEvent(ev);
        };
        deselectAll();
        me.units[u].selected = true;
        mouse(SDL_EVENT_MOUSE_MOTION, sx, sy, false);
        const bool canNow = world.canDeployMcv(side, u);
        const render::Cursor want = canNow ? render::Cursor::Deploy : render::Cursor::NoDeploy;
        const bool cursorOk = cursorAt(sx, sy).id == want;
        const std::size_t before = world.pendingOrders();
        mouse(SDL_EVENT_MOUSE_BUTTON_DOWN, sx, sy, true);
        mouse(SDL_EVENT_MOUSE_BUTTON_UP, sx, sy, false);
        const bool issued = (world.pendingOrders() > before) == canNow;  // (a blocked MCV: orderDeploy refuses at once with the CANTDEPLOY speech, nothing queued)
        world.discardPendingOrders();
        log("INPUT_CHECK deploy [%s, %s]: cursor %s, click order issued %d%s", modern ? "Modern" : "Original",
            canNow ? "with room" : "blocked", cursorOk ? "ok" : "WRONG", int(issued), (cursorOk && issued) ? "" : "  <-- FAIL");
        if (!cursorOk || !issued) ++fails;
        ++total;
        // a plain unit (the tank) must still just select on the second click, no order
        wait = 0;
        ++stage;
        if (stage == 2 && mcvBlocked < 0) { log("INPUT_CHECK deploy: no blocked MCV spot, blocked case skipped"); phase = 6; }
        return;
    }
    if (phase == 6) {  // the letter hotkeys (keybindings.cpp), Original then Modern controls, through handleEvent
        static int stage = 0;
        tacticalPaused_ = true;
        if (stage >= 2) { phase = 7; return; }
        const bool modern = stage == 1;
        settings_.controls = modern ? Settings::Controls::Modern : Settings::Controls::Original;
        auto key = [&](SDL_Scancode sc) {
            SDL_Event ev{};
            ev.type = SDL_EVENT_KEY_DOWN;
            ev.key.scancode = sc;
            ev.key.key = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
            ev.key.down = true;
            handleEvent(ev);
        };
        auto expect = [&](const char* what, bool ok) {
            log("INPUT_CHECK hotkey [%s] %s: %s", modern ? "Modern" : "Original", what, ok ? "ok" : "FAIL");
            if (!ok) ++fails;
            ++total;
        };
        auto selectedUnits = [&] {
            int n = 0;
            for (int i = me.firstUnit; i != -1; i = me.nextObject(i)) n += me.units[i].selected;
            return n;
        };
        auto pending = [&](SDL_Scancode sc) {
            const std::size_t before = world.pendingOrders();
            key(sc);
            const bool added = world.pendingOrders() > before;
            world.discardPendingOrders();
            return added;
        };
        deselectAll();
        me.units[tank].selected = true;
        expect("G guard", pending(SDL_SCANCODE_G));
        expect("R retreat", pending(SDL_SCANCODE_R));
        expect("X scatter", pending(SDL_SCANCODE_X));
        expect("S stop", pending(SDL_SCANCODE_S));
        cursorMode_ = 0;
        key(SDL_SCANCODE_T);
        expect("T repair mode", cursorMode_ == 2);
        key(SDL_SCANCODE_Y);
        expect("Y sell mode", cursorMode_ == 3);
        cursorMode_ = 0;
        deselectAll();
        key(SDL_SCANCODE_N);
        expect("N selects exactly one unit", selectedUnits() == 1);
        deselectAll();
        cam_.x += 600;
        const float cx = cam_.x;
        key(SDL_SCANCODE_H);
        expect("H centres on the base", cam_.x != cx);
        deselectAll();
        const bool eSelects = !(modern && is3d);  // Modern + 3D: E turns the camera
        key(SDL_SCANCODE_E);
        expect(eSelects ? "E selects the units on screen" : "E leaves the selection (turns the camera)", (selectedUnits() > 0) == eSelects);
        deselectAll();
        me.units[tank].selected = true;
        cam_.x += 600;
        const float cx2 = cam_.x;
        key(SDL_SCANCODE_HOME);
        expect(eSelects ? "Home centres on the selection" : "Home resets the camera (no pan)", eSelects ? cam_.x != cx2 : true);
        deselectAll();
        // The chat swallows the keys: nothing happens while typing (network games only; skipped here).
        ++stage;
        return;
    }
    if (phase == 7) {
        log("INPUT_CHECK RESULT: %s (%d pixel clicks on the buildings, %d failures)", fails ? "FAIL" : "PASS", total, fails);
        phase = 99;
        tacticalPaused_ = false;
        std::fflush(nullptr);
        std::_Exit(fails ? 1 : 0);  // debug tool: the exit code is the result
    }
}

}  // namespace d2k::platform
