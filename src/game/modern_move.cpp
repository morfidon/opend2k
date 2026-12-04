// "Unit movement: Modern" (not original; docs/modern-movement.md). A free-angle mover for ground
// vehicles that replaces MoveUnit 0x494260 for them when World::modernMovement() is on:
//  - positions stay the 16.16 pixels of the original; the body has a fine heading (65536 per
//    turn) that turns at the original rate (one 32nd per RotationSpeed + 1 ticks) while the
//    vehicle drives; speed accelerates / brakes towards the original speed of the cell it is on
//    (SPEED.BIN terrain factor, concrete, the damage rule of MoveUnit: StepSpeed);
//  - paths: an 8-way A* over the static passability (terrain, buildings, walls; occupied cells
//    only cost more), string-pulled with a line-of-sight test that keeps ~10 px clear of
//    blocked cells, so vehicles drive straight lines at any angle;
//  - no tile reservation ahead: a vehicle owns only the cell under its centre (the original
//    cell bits, so targeting, crushing, building placement and the infantry's movement work
//    unchanged), brakes for vehicles ahead / occupied cells, follows the vehicle in front,
//    asks idle friends to make room, re-plans round blockers, breaks head-on meetings with a
//    fixed tie-break (one pulls over off the other's lane and waits); a group move order gives every
//    vehicle its own tile round the target (applyModernFormations), and a vehicle whose goal
//    tile is taken near the end picks the nearest free one;
//  - the attack states brake to a stop as soon as their target is in range (the original fires
//    only from a tile centre, posSteps == 0: here = standing still), the turret aims at the
//    target while the hull drives.
// Pure integer maths, fixed iteration orders: deterministic like the rest of the model.

#include "game/battle_profile.hpp"
#include "game/geometry.hpp"
#include "game/world.hpp"

#include <algorithm>
#include <cstdlib>
#include <functional>

namespace d2k::game {

using namespace cell_flags;
using namespace unit_flags;

namespace {

// sin over a quarter turn, 1024 steps, Q16 (computed at compile time with a Q30 Taylor series:
// no floating point anywhere).
constexpr std::int64_t mulQ30(std::int64_t a, std::int64_t b) { return (a * b) / (std::int64_t(1) << 30); }
constexpr std::array<std::int32_t, 1025> makeSinQuarter() {
    std::array<std::int32_t, 1025> t{};
    constexpr std::int64_t kPiQ30 = 3373259426ll;  // pi * 2^30
    for (int a = 0; a <= 1024; ++a) {
        const std::int64_t x = kPiQ30 * a / 2048;
        const std::int64_t x2 = mulQ30(x, x);
        std::int64_t term = x, sum = x;
        for (int n = 1; n <= 8; ++n) {
            term = -mulQ30(term, x2) / ((2 * n) * (2 * n + 1));
            sum += term;
        }
        t[std::size_t(a)] = static_cast<std::int32_t>((sum + (1 << 13)) >> 14);
    }
    return t;
}
constexpr std::array<std::int32_t, 1025> kSinQ = makeSinQuarter();
static_assert(kSinQ[0] == 0 && kSinQ[1024] == 65536 && kSinQ[512] == 46341);

// sin / cos of a heading (65536 per turn), Q16.
std::int32_t sinH(std::int32_t h) {
    const int i = (h >> 4) & 4095, r = i & 1023;
    switch (i >> 10) {
    case 0: return kSinQ[std::size_t(r)];
    case 1: return kSinQ[std::size_t(1024 - r)];
    case 2: return -kSinQ[std::size_t(r)];
    default: return -kSinQ[std::size_t(1024 - r)];
    }
}
std::int32_t cosH(std::int32_t h) { return sinH(h + 16384); }

// Signed heading difference in -32768..32767.
int wrapH(int d) { return static_cast<std::int16_t>(static_cast<std::uint16_t>(d & 0xFFFF)); }

std::uint64_t isqrt64(std::uint64_t v) {
    std::uint64_t r = 0, bit = std::uint64_t(1) << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

std::int32_t dist16(std::int32_t dx, std::int32_t dy) {
    return static_cast<std::int32_t>(isqrt64(std::uint64_t(std::int64_t(dx) * dx + std::int64_t(dy) * dy)));
}

// Heading (65536 per turn) of the vector (dx, dy) in 16.16 px (y down): the original's GetFacing
// convention through Atan4096, both components scaled into its 15-bit input range.
int headingOf(std::int32_t dx, std::int32_t dy) {
    std::int64_t a = -std::int64_t(dx), b = dy;
    while (a > 32767 || a < -32767 || b > 32767 || b < -32767) {
        a /= 2;
        b /= 2;
    }
    return (atan4096(static_cast<int>(a), static_cast<int>(b)) << 4) & 0xFFFF;
}

// Speed reachable when braking over `dist` (both 16.16) with deceleration `decel` (16.16 per tick).
std::int32_t brakeSpeed(std::int32_t dist, std::int32_t decel) {
    if (dist <= 0) return 0;
    return static_cast<std::int32_t>(isqrt64(std::uint64_t(2) * std::uint64_t(decel) * std::uint64_t(dist)));
}

constexpr std::int32_t kClearPx = 10;                // line of sight keeps this far from blocked cells
constexpr std::int32_t kFollowGap = toFix(26);       // centre distance kept to the vehicle ahead
constexpr int kDeg = 65536 / 360;                    // heading units per degree (182)

std::int32_t centreOf(int tile) { return tileCentre(tile); }

}  // namespace

// ---------------------------------------------------------------------------------------
// Queries

bool World::isModernVehicle(const Unit& u) const {
    if (!modernMovement_) return false;
    const auto& t = unitTemplate(u);
    if (t.isInfantry) return false;
    switch (t.specialBehavior) {
    case behaviour::kCarryall: case behaviour::kSandworm: case behaviour::kFrigate: case behaviour::kOrnithopter:
    case behaviour::kDeathHand: case behaviour::kBird: return false;
    default: break;
    }
    return (u.flags & (kFlying | kDeathHand)) == 0;
}

// The cell rules of CanUnitUseSquare 0x45d990 for a vehicle without the units: terrain the
// vehicle may drive on, no building or wall, except the own building exit / dock tiles and the
// target building of the repair-pad / attack states.
bool World::modernStaticPass(int x, int y, const Unit& u) const {
    if (!inBounds(x, y)) return false;
    const std::uint32_t c = cell(x, y).flags;
    const int own = static_cast<int>(c & kOwnerMask);
    if ((c & kBuilding) && (c & kExitTile) && own == u.side) return true;
    if (c & kBuilding) {
        World& w = const_cast<World&>(*this);
        if (u.state == UnitState::MovingToRepairPad && own == u.side) {
            const Building* b = w.building(u.side, u.repairPadIndex);
            if (b && buildingOccupiesTile(*b, x, y)) return true;
        } else if (u.state == UnitState::AttackingBuilding) {
            const Building* b = w.building(u.enemySide, u.enemyIndex);
            if (b && buildingOccupiesTile(*b, x, y)) return true;
        }
        return false;
    }
    return (c & kDriveOn) != 0;
}

// Straight line a -> b (16.16 px) with kClearPx of clearance on every side passes only cells
// the vehicle may drive on.
bool World::modernLineClear(const Unit& u, std::int32_t ax, std::int32_t ay, std::int32_t bx, std::int32_t by) const {
    const std::int64_t dx = std::int64_t(bx) - ax, dy = std::int64_t(by) - ay;
    const std::int64_t len = std::max(std::llabs(dx), std::llabs(dy)) >> 16;
    const int n = static_cast<int>(len / 6) + 1;
    int lastX = -1000, lastY = -1000;
    // A plan round the units in the way (kAvoidUnits) keeps its lines off their cells too.
    const bool avoid = (u.mm.flags & ModernMotion::kAvoidUnits) != 0;
    auto pass = [&](int cx, int cy) {
        if (!modernStaticPass(cx, cy, u)) return false;
        if ((cx == u.blockFromX && cy == u.blockFromY) || !(cell(cx, cy).flags & kAnyUnit)) return true;
        if (avoid && chebyshev(cx, cy, u.blockFromX, u.blockFromY) <= 4) return false;
        // A unit standing there blocks the sight too (not on the goal): else string pulling straightened
        // a path planned round standing units back through them (owner report 2026-11-25).
        return (cx == u.targetX && cy == u.targetY) || modernUnitCellCost(cx, cy, u) < 60;
    };
    for (int i = 0; i <= n; ++i) {
        const int px = static_cast<int>((ax + dx * i / n) >> 16), py = static_cast<int>((ay + dy * i / n) >> 16);
        for (int k = 0; k < 4; ++k) {
            const int cx = (px + ((k & 1) ? kClearPx : -kClearPx)) >> 5, cy = (py + ((k & 2) ? kClearPx : -kClearPx)) >> 5;
            if (cx == lastX && cy == lastY) continue;
            if (!pass(cx, cy)) return false;
            if (k == 3) lastX = cx, lastY = cy;
        }
    }
    return true;
}

// The vehicle whose centre is on cell (x, y) (vehicleAt_, rebuilt at every tick start and kept up
// to date by modernEnterCell), or null.
const Unit* World::modernVehicleAt(int x, int y) const {
    if (!inBounds(x, y) || vehicleAt_.size() != cells_.size()) return nullptr;
    const std::int32_t v = vehicleAt_[std::size_t(y) * std::size_t(width_) + std::size_t(x)];
    if (v <= 0) return nullptr;
    const int s = (v - 1) >> 16, i = (v - 1) & 0xFFFF;
    if (s < 0 || s >= kMaxSides || i >= int(sides_[s].units.size())) return nullptr;
    const Unit& u = sides_[s].units[std::size_t(i)];
    if (!u.alive || u.state == UnitState::Dead || (u.flags & kExcluded) || u.blockFromX != x || u.blockFromY != y)
        return nullptr;
    return &u;
}

void World::modernIndexVehicles() {
    vehicleAt_.assign(cells_.size(), 0);
    vehicleAtTick_ = gameTicks_;
    for (int s = 0; s < kMaxSides; ++s) {
        const Side& side = sides_[s];
        for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
            const Unit& u = side.units[std::size_t(i)];
            if (!isModernVehicle(u) || (u.flags & kExcluded) || u.state == UnitState::Dead || !inBounds(u.blockFromX, u.blockFromY))
                continue;
            vehicleAt_[std::size_t(u.blockFromY) * std::size_t(width_) + std::size_t(u.blockFromX)] = ((s << 16) | i) + 1;
        }
    }
}

// The attack states stop as soon as the target is in range (they fire only standing).
bool World::modernWantsStop(const Unit& u) const {
    World& w = const_cast<World&>(*this);
    UnitState st = u.state;
    if (st == UnitState::Guarding && u.enemyIndex != kNoIndex) {  // chasing from guard (AttackUnit / AttackBuilding)
        if (u.enemySide >= 0 && u.enemySide < kMaxSides && w.unit(u.enemySide, u.enemyIndex)) st = UnitState::AttackingUnit;
        else if (u.enemySide >= 0 && u.enemySide < kMaxSides && w.building(u.enemySide, u.enemyIndex)) st = UnitState::AttackingBuilding;
    }
    switch (st) {
    case UnitState::AttackingUnit: {
        const Unit* e = u.enemySide >= 0 && u.enemySide < kMaxSides ? w.unit(u.enemySide, u.enemyIndex) : nullptr;
        return e && e->state != UnitState::Dead && canUnitAttackTile(u, e->blockFromX, e->blockFromY, false);
    }
    case UnitState::AttackingBuilding: {
        const Building* b = u.enemySide >= 0 && u.enemySide < kMaxSides ? w.building(u.enemySide, u.enemyIndex) : nullptr;
        if (!b || b->state == 17) return false;
        int x = 0, y = 0;
        closestBuildingTile(u.blockFromX, u.blockFromY, *b, x, y);
        return canUnitAttackTile(u, x, y, false);
    }
    case UnitState::AttackingTile:
    case UnitState::AttackingTileOnRoute:
        return canUnitAttackTile(u, u.targetX, u.targetY, false) &&
               !(u.blockFromX == u.targetX && u.blockFromY == u.targetY);
    default: return false;
    }
}

// ---------------------------------------------------------------------------------------
// Group attacks: a fan instead of a single file (owner report 2026-11-25, item 5)

// Several vehicles of a side attacking the same unit / building, still farther than their weapon
// range + 2 tiles from it (ex, ey): each one heads for its own point on an arc round the target at
// about weapon range, facing the group (the attackers' centroid), about 1.5 tiles apart in the
// order of the side's unit list - so they arrive side by side, as the original's units do (their FindPath
// routes round the units ahead). A single attacker, or one close to the target, heads for the target
// itself. Pure function of the current state (no saved slot). False: keep the target cell.
bool World::modernAttackApproach(const Unit& u, int ex, int ey, int& ax, int& ay) const {
    const auto& t = unitTemplate(u);
    if (t.primaryWeapon < 0) return false;
    const int range = static_cast<int>(rules_.templates->bin.weapons[t.primaryWeapon].range);  // px
    const int R = std::max(2, range / 32);
    if (chebyshev(u.blockFromX, u.blockFromY, ex, ey) <= R + 2) return false;
    const Side& side = sides_[u.side];
    auto attacker = [&](const Unit& o) {
        return o.state == u.state && o.enemySide == u.enemySide && o.enemyIndex == u.enemyIndex && isModernVehicle(o);
    };
    int n = 0;
    int rank = 0;
    bool seenSelf = false;
    std::int64_t sx = 0, sy = 0;
    for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
        if (i == u.index) seenSelf = true;
        const Unit& o = side.units[std::size_t(i)];
        if (!attacker(o)) continue;
        if (!seenSelf) ++rank;
        ++n;
        sx += o.posX >> 16;
        sy += o.posY >> 16;
    }
    if (n < 2) return false;
    const int tx = ex * 32 + 16, ty = ey * 32 + 16;
    const std::int64_t gx = sx / n - tx, gy = sy / n - ty;  // target -> the group's centroid
    if (std::llabs(gx) + std::llabs(gy) < 32) return false;
    // A fixed slot per attacker - its rank in the side's unit list - so the slots do not swap while
    // the group moves (ranking by the side of the approach line each one is on did: they wove into
    // one file again).
    const int base = headingOf(toFix(static_cast<std::int32_t>(gx)), toFix(static_cast<std::int32_t>(gy)));
    // Arc step: 48 px at about the weapon range = 48 / (R * 32) radians = 48 * 65536 / (2 pi * R * 32)
    // heading units; the group centred on its bearing, at most 90 degrees off it.
    const int arc = static_cast<int>(std::clamp<std::int64_t>(std::int64_t(48) * 65536 * 1000 / (std::int64_t(6283) * R * 32), 1, 8192));
    const int off = std::clamp((2 * rank - (n - 1)) * arc / 2, -16384, 16384);
    const int h = (base + off) & 0xFFFF;
    const int px = tx + static_cast<int>((std::int64_t(sinH(h)) * (R * 32 - 24)) >> 16);
    const int py = ty - static_cast<int>((std::int64_t(cosH(h)) * (R * 32 - 24)) >> 16);
    const int bx = px >> 5, by = py >> 5;
    // The nearest drivable cell to that point without a standing vehicle (rings out to 2).
    for (int r = 0; r <= 2; ++r)
        for (int dy = -r; dy <= r; ++dy)
            for (int dx = -r; dx <= r; ++dx) {
                if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                const int x = bx + dx, y = by + dy;
                if (!inBounds(x, y) || !modernStaticPass(x, y, u)) continue;
                const Unit* v = modernVehicleAt(x, y);
                if (v && v != &u && v->mm.speed == 0) continue;
                ax = x;
                ay = y;
                return true;
            }
    return false;
}

// ---------------------------------------------------------------------------------------
// Planning

// The extra A* cost of a cell holding a unit (not the goal). A vehicle under way only costs a
// little (it moves on); a standing one - and friendly infantry, which a vehicle may not enter -
// costs about ten tiles of detour, the window in which the original's GetNextSquare 0x4936a0 takes
// a FindPath route round the units (mode 0: every unit blocks; adopted while len < total + 10).
// Owner report 2026-11-25: vehicles drove up to standing units and waited instead of going round.
// Enemy infantry the vehicle may crush costs little.
int World::modernUnitCellCost(int x, int y, const Unit& u) const {
    const std::uint32_t f = cell(x, y).flags;
    if (f & kVehicle) {
        const Unit* v = modernVehicleAt(x, y);
        return v && (v->mm.speed > 0 || v->posSteps != 0) ? 16 : 100;
    }
    return canUnitUseSquare(x, y, u, u.side, 0) ? 6 : 60;
}

// A* (8 neighbours, octile costs, no corner cutting) from the vehicle's cell to its target over
// modernStaticPass; cells holding a vehicle cost more (kAvoidUnits: those near the start are
// closed). An unreachable target becomes the closest reached cell. The cell path is then
// string-pulled into at most kModernWaypoints corners. Returns false when there is no step to
// take (the vehicle stays: target = its cell).
bool World::modernPlan(Unit& u) {
    ModernMotion& m = u.mm;
    const int W = width_, H = height_;
    const std::size_t N = std::size_t(W) * std::size_t(H);
    if (astarG_.size() != N) {
        astarG_.assign(N, 0);
        astarFrom_.assign(N, -1);
        astarSeen_.assign(N, {});
        astarStamp_ = 0;
    }
    if (++astarStamp_ == 0) {
        std::fill(astarSeen_.begin(), astarSeen_.end(), RouteCell{});
        astarStamp_ = 1;
    }
    const int sx = u.blockFromX, sy = u.blockFromY;
    const int tx = std::clamp(u.targetX, 0, W - 1), ty = std::clamp(u.targetY, 0, H - 1);
    const int start = sy * W + sx, goal = ty * W + tx;
    const bool avoid = (m.flags & ModernMotion::kAvoidUnits) != 0;
    // Standing on a cell it could not drive onto (a unit dropped on the starport's centre, owner
    // report 2026-11-25): the first step may leave diagonally between two blocked cells, as the
    // original's MoveUnit / MoveUnitSimple do (CanUnitUseSquare checks only the cell entered).
    const bool startBlocked = !modernStaticPass(sx, sy, u);
    auto heur = [&](int x, int y) {
        const int dx = std::abs(x - tx), dy = std::abs(y - ty);
        return 10 * std::max(dx, dy) + 4 * std::min(dx, dy);
    };
    const int startH = heur(sx, sy);
    // A* visits the smallest lower bound first. In avoid mode the caller would
    // discard every route longer than this and retry through the blockers.
    const int detourLimit = startH + 200;
    int nearestPossibleH = 0;
    if (start != goal && !modernStaticPass(tx, ty, u)) {
        if (avoid) {
            m.flags &= static_cast<std::uint8_t>(~ModernMotion::kAvoidUnits);
            return modernPlan(u);
        }
        // Outside this square h is at least 30. Include the starting cell:
        // a vehicle dropped onto a building can stand on impassable terrain.
        nearestPossibleH = std::min(startH, 30);
        for (int y = std::max(0, ty - 2); y <= std::min(H - 1, ty + 2); ++y)
            for (int x = std::max(0, tx - 2); x <= std::min(W - 1, tx + 2); ++x)
                if (modernStaticPass(x, y, u)) nearestPossibleH = std::min(nearestPossibleH, heur(x, y));
    }
    // A fallback search discards the outer frontier and returns its result directly.
    auto& open = astarOpen_;
    open.clear();
    constexpr std::greater<std::uint64_t> byLowestKey{};
    auto push = [&](int c, int g, int h) {
        open.push_back((std::uint64_t(std::uint32_t(g + h)) << 40) | (std::uint64_t(std::uint32_t(h)) << 16) | std::uint64_t(c));
        std::push_heap(open.begin(), open.end(), byLowestKey);
    };
    astarSeen_[std::size_t(start)].seen = astarStamp_;
    astarG_[std::size_t(start)] = 0;
    astarFrom_[std::size_t(start)] = -1;
    push(start, 0, startH);
    int best = start, bestH = startH, bestG = 0, end = -1;
    static constexpr int kDx[8] = {0, 1, 0, -1, 1, 1, -1, -1};
    static constexpr int kDy[8] = {-1, 0, 1, 0, -1, 1, 1, -1};
    while (!open.empty()) {
        std::pop_heap(open.begin(), open.end(), byLowestKey);
        const std::uint64_t key = open.back();
        open.pop_back();
        const int cc = static_cast<int>(key & 0xFFFF);
        const int f = static_cast<int>(key >> 40);
        const int g = astarG_[std::size_t(cc)];
        if (avoid && f > detourLimit) break;
        const int h = static_cast<int>((key >> 16) & 0xFFFFFFu);
        if (g + h != f) continue;  // a stale entry
        if (h < bestH || (h == bestH && g < bestG)) best = cc, bestH = h, bestG = g;
        if (cc == goal) {
            end = goal;
            break;
        }
        // A blocked goal uses the reachable tile with least (h, g). Once h
        // attains its lower bound, no remaining f = g + h can improve this pair.
        if (nearestPossibleH && bestH == nearestPossibleH && f >= bestG + bestH) break;
        const int cx = cc % W, cy = cc / W;
        bool cardinal[4]{};  // the four cardinal tests also decide whether diagonals may cut corners
        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx[d], ny = cy + kDy[d];
            if (!inBounds(nx, ny)) continue;
            const int n = ny * W + nx;
            auto& cell = astarSeen_[std::size_t(n)];
            // Neighbours share most of their adjacent cells. Occupancy is stable
            // during one synchronous search; a retry or the next vehicle gets a new stamp.
            if (cell.terrainStamp != astarStamp_) {
                cell.terrainStamp = astarStamp_;
                const bool occupied = (cells_[std::size_t(n)].flags & kAnyUnit) != 0;
                if (!modernStaticPass(nx, ny, u) ||
                    (avoid && occupied && n != start && n != goal && chebyshev(nx, ny, sx, sy) <= 4))
                    cell.cost = -1;
                else
                    cell.cost = occupied && n != goal ? modernUnitCellCost(nx, ny, u) : 0;
            }
            if (d < 4) cardinal[d] = cell.cost >= 0;
            if (cell.cost < 0) continue;
            if (d >= 4 && (!cardinal[d - 4] || !cardinal[(d - 3) % 4])) {
                if (cc != start) continue;
                // A driveable dock can have no clear cardinal exit, including when infantry
                // occupy the only straight lane. Let it leave through a gap between structures.
                if (!startBlocked && (cardinal[0] || cardinal[1] || cardinal[2] || cardinal[3] ||
                    !(this->cell(nx, cy).flags & kBuilding) || !(this->cell(cx, ny).flags & kBuilding))) continue;
            }
            const int ng = g + (d >= 4 ? 14 : 10) + cell.cost;
            if (cell.seen == astarStamp_ && astarG_[std::size_t(n)] <= ng) continue;
            cell.seen = astarStamp_;
            astarG_[std::size_t(n)] = ng;
            astarFrom_[std::size_t(n)] = cc;
            push(n, ng, heur(nx, ny));
        }
    }
    if (end < 0) {
        if (avoid) {  // closed in by the units round it: plan through them (they move on)
            m.flags &= static_cast<std::uint8_t>(~ModernMotion::kAvoidUnits);
            return modernPlan(u);
        }
        end = best;  // unreachable: the closest cell reached
    }
    m.wpCount = m.wpIndex = 0;
    m.flags &= static_cast<std::uint8_t>(~(ModernMotion::kPartial | ModernMotion::kYield));
    u.targetX = end % W;
    u.targetY = end / W;
    m.goalTileX = static_cast<std::int16_t>(u.targetX);
    m.goalTileY = static_cast<std::int16_t>(u.targetY);
    m.goalX = centreOf(u.targetX);
    m.goalY = centreOf(u.targetY);
    if (end == start) return false;
    // The cell path, start excluded.
    auto& path = astarPath_;
    path.clear();
    for (int c = end; c != start && c >= 0; c = astarFrom_[std::size_t(c)]) path.push_back(c);
    std::reverse(path.begin(), path.end());
    // String pulling: from the anchor, the farthest path cell in sight (doubling, then halving),
    // that cell becomes a corner and the next anchor.
    std::int32_t ax = u.posX, ay = u.posY;
    const int len = static_cast<int>(path.size());
    auto cx = [&](int i) { return centreOf(path[std::size_t(i)] % W); };
    auto cy = [&](int i) { return centreOf(path[std::size_t(i)] / W); };
    int i = 0;
    while (i < len) {
        int ok = i, step = 1, bad = len;
        while (ok + step < len) {
            const int k = ok + step;
            if (modernLineClear(u, ax, ay, cx(k), cy(k))) {
                ok = k;
                step *= 2;
            } else {
                bad = k;
                break;
            }
        }
        // Halve between the last cell in sight and the first one not.
        int lo = ok, hi = bad;
        while (hi - lo > 1) {
            const int mid = (lo + hi) / 2;
            if (modernLineClear(u, ax, ay, cx(mid), cy(mid))) lo = mid;
            else hi = mid;
        }
        ok = lo;
        if (m.wpCount == kModernWaypoints) {
            m.flags |= ModernMotion::kPartial;
            break;
        }
        m.wpX[m.wpCount] = static_cast<std::uint8_t>(path[std::size_t(ok)] % W);
        m.wpY[m.wpCount] = static_cast<std::uint8_t>(path[std::size_t(ok)] / W);
        ++m.wpCount;
        ax = cx(ok);
        ay = cy(ok);
        i = ok + 1;
    }
    return true;
}

// The goal tile is taken (a vehicle standing on it, a building put there): the nearest free tile
// round it (rings out to 4) that no other vehicle of the side is heading for.
bool World::modernPickFreeGoal(Unit& u) {
    const int tx = u.targetX, ty = u.targetY;
    const Side& side = sides_[u.side];
    auto claimed = [&](int x, int y) {
        for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
            const Unit& v = side.units[std::size_t(i)];
            if (&v != &u && v.posSteps != 0 && v.targetX == x && v.targetY == y && isModernVehicle(v)) return true;
        }
        return false;
    };
    for (int r = 1; r <= 4; ++r) {
        int bx = -1, by = -1;
        std::int64_t bd = 0;
        for (int dy = -r; dy <= r; ++dy)
            for (int dx = -r; dx <= r; ++dx) {
                if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                const int x = tx + dx, y = ty + dy;
                if (!modernStaticPass(x, y, u) || (cell(x, y).flags & (kAnyUnit | kBuilding)) || claimed(x, y)) continue;
                const std::int64_t ddx = std::int64_t(centreOf(x) - u.posX) >> 8, ddy = std::int64_t(centreOf(y) - u.posY) >> 8;
                const std::int64_t d = ddx * ddx + ddy * ddy;
                if (bx < 0 || d < bd) bx = x, by = y, bd = d;
            }
        if (bx >= 0) {
            u.targetX = bx;
            u.targetY = by;
            return true;
        }
    }
    return false;
}

// Head-on meetings (two vehicles each stopped by the other). Without a tie-break both re-plan round
// each other on the same tick with the same search, pick the same side, turn back towards each
// other and meet again - forever (owner report 2026-11-19). The one that yields pulls over to a
// free cell off the other's lane and waits there; the other holds without re-planning.

// States whose target stays put while the vehicle drives (the plan to it may be replaced by a
// pull-over detour); the attack states retarget every tick and keep the right of way.
bool World::modernCanYield(const Unit& u) const {
    switch (u.state) {
    case UnitState::Moving: case UnitState::MovingAway: case UnitState::Guarding: case UnitState::Idle:
    case UnitState::MovingToHarvest: case UnitState::MovingToRefinery: case UnitState::Wandering:
        return true;
    default: return false;
    }
}

// Another vehicle within a tile of this one is driving (the one we pulled over for still passing).
bool World::modernMovingVehicleNear(const Unit& u) const {
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            const Unit* v = modernVehicleAt(u.blockFromX + dx, u.blockFromY + dy);
            if (v && v != &u && v->mm.speed > 0) return true;
        }
    return false;
}

// Pull over for `v`: the nearest free cell (breadth-first over free drivable cells, up to 8 steps,
// fixed neighbour order) at least ~28 px off v's lane (its position through its remaining corners)
// that no other vehicle of the side is heading for. The path to it becomes a partial plan flagged
// kYield (the target and goalTile stay, so no re-plan replaces it). False when there is none.
bool World::modernPullOver(Unit& u, const Unit& v) {
    constexpr int R = 8, D = 2 * R + 1;
    // v's lane in whole px (stack buffer: avoids per-call heap allocation).
    std::array<std::pair<std::int64_t, std::int64_t>, kModernWaypoints + 4> lane{};
    std::size_t laneSize = 0;
    lane[laneSize++] = {v.posX >> 16, v.posY >> 16};
    for (int i = v.mm.wpIndex; i < v.mm.wpCount && laneSize < lane.size(); ++i)
        lane[laneSize++] = {v.mm.wpX[i] * 32 + 16, v.mm.wpY[i] * 32 + 16};
    if (laneSize == 1) lane[laneSize++] = {u.posX >> 16, u.posY >> 16};
    {  // and on past us in v's direction (its plan may end short)
        const auto& [lx, ly] = lane[laneSize - 2];
        const auto& [ex, ey] = lane[laneSize - 1];
        const std::int64_t ddx = ex - lx, ddy = ey - ly, len = std::max<std::int64_t>(1, std::max(std::llabs(ddx), std::llabs(ddy)));
        if (laneSize == 2) lane[laneSize++] = {ex + ddx * 64 / len, ey + ddy * 64 / len};
    }
    auto onLane = [&](int x, int y) {
        const std::int64_t px = x * 32 + 16, py = y * 32 + 16;
        for (std::size_t k = 0; k + 1 < laneSize; ++k) {
            const std::int64_t ax = lane[k].first, ay = lane[k].second, bx = lane[k + 1].first, by = lane[k + 1].second;
            const std::int64_t ex = bx - ax, ey = by - ay, l2 = ex * ex + ey * ey;
            std::int64_t qx = ax, qy = ay;
            if (l2 > 0) {
                const std::int64_t tq = std::clamp<std::int64_t>((px - ax) * ex + (py - ay) * ey, 0, l2);
                qx = ax + ex * tq / l2;
                qy = ay + ey * tq / l2;
            }
            if ((px - qx) * (px - qx) + (py - qy) * (py - qy) < 28 * 28) return true;
        }
        return false;
    };
    const int sx = u.blockFromX, sy = u.blockFromY;
    auto idx = [&](int x, int y) { return (y - sy + R) * D + (x - sx + R); };
    // Pre-mark cells claimed by friendly modern vehicles inside the local D x D window in a single O(N) pass.
    std::array<std::uint8_t, D * D> claimedGrid{};
    const Side& side = sides_[u.side];
    for (int i = side.firstUnit; i != -1; i = side.nextObject(i)) {
        const Unit& o = side.units[std::size_t(i)];
        if (&o != &u && isModernVehicle(o) &&
            std::abs(o.targetX - sx) <= R && std::abs(o.targetY - sy) <= R) {
            claimedGrid[static_cast<std::size_t>(idx(o.targetX, o.targetY))] = 1;
        }
    }
    auto claimed = [&](int x, int y) { return claimedGrid[static_cast<std::size_t>(idx(x, y))] != 0; };
    std::array<std::int16_t, D * D> from;
    from.fill(-2);
    auto free = [&](int x, int y) {
        return std::abs(x - sx) <= R && std::abs(y - sy) <= R && modernStaticPass(x, y, u) && !(cell(x, y).flags & kAnyUnit);
    };
    static constexpr int kDx[8] = {0, 1, 0, -1, 1, 1, -1, -1};
    static constexpr int kDy[8] = {-1, 0, 1, 0, -1, 1, 1, -1};
    std::array<std::int16_t, D * D> queue;
    std::array<std::uint8_t, D * D> depth{};
    int head = 0, tail = 0, found = -1;
    from[std::size_t(idx(sx, sy))] = -1;
    queue[std::size_t(tail++)] = static_cast<std::int16_t>(idx(sx, sy));
    while (head < tail && found < 0) {
        const int c = queue[std::size_t(head++)];
        const int cx = sx - R + c % D, cy = sy - R + c / D;
        if (depth[std::size_t(c)] >= R) continue;
        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx[d], ny = cy + kDy[d];
            if (!free(nx, ny) || from[std::size_t(idx(nx, ny))] != -2) continue;
            if (d >= 4 && (!free(cx + kDx[d], cy) || !free(cx, cy + kDy[d]))) continue;
            const int n = idx(nx, ny);
            from[std::size_t(n)] = static_cast<std::int16_t>(c);
            depth[std::size_t(n)] = static_cast<std::uint8_t>(depth[std::size_t(c)] + 1);
            if (!onLane(nx, ny) && !claimed(nx, ny)) {
                found = n;
                break;
            }
            queue[std::size_t(tail++)] = static_cast<std::int16_t>(n);
        }
    }
    if (found < 0) return false;
    int path[R + 1], len = 0;
    for (int c = found; c != idx(sx, sy) && len <= R; c = from[std::size_t(c)]) path[len++] = c;
    ModernMotion& m = u.mm;
    m.wpCount = static_cast<std::uint8_t>(len);
    m.wpIndex = 0;
    for (int k = 0; k < len; ++k) {
        const int c = path[len - 1 - k];
        m.wpX[std::size_t(k)] = static_cast<std::uint8_t>(sx - R + c % D);
        m.wpY[std::size_t(k)] = static_cast<std::uint8_t>(sy - R + c / D);
    }
    m.flags = static_cast<std::uint8_t>((m.flags | ModernMotion::kPartial | ModernMotion::kYield) &
                                        ~(ModernMotion::kAvoidUnits | ModernMotion::kStopping));
    m.stall = 0;
    return true;
}

// Use the same off-lane search as a head-on meeting. Here the last corner is a
// temporary destination, so other vehicles can see that the parking space is claimed.
bool World::modernParkForPassage(Unit& parked, const Unit& passing) {
    if (!isModernVehicle(parked) || !unitCanTakeOrders(&parked, false) ||
        (passing.targetX == parked.blockFromX && passing.targetY == parked.blockFromY) ||
        !modernPullOver(parked, passing)) return false;
    const UnitState duty = parked.state;
    unitAdjustState(parked, UnitState::Moving);
    parked.oldState = duty;
    if (duty != UnitState::Guarding) {
        parked.rememberX = parked.blockFromX;
        parked.rememberY = parked.blockFromY;
    }
    ModernMotion& m = parked.mm;
    parked.targetX = m.goalTileX = m.wpX[m.wpCount - 1];
    parked.targetY = m.goalTileY = m.wpY[m.wpCount - 1];
    m.goalX = centreOf(parked.targetX);
    m.goalY = centreOf(parked.targetY);
    m.lastX = parked.posX;
    m.lastY = parked.posY;
    m.flags = ModernMotion::kReturnToPost;
    return true;
}

bool World::modernPostClear(const Unit& parked) const {
    const int x = parked.rememberX, y = parked.rememberY;
    if (!inBounds(x, y) || !modernStaticPass(x, y, parked) || (cell(x, y).flags & kAnyUnit)) return false;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const Unit* v = modernVehicleAt(x + dx, y + dy);
            if (v && v != &parked && v->mm.speed > 0) return false;
        }
    return true;
}

// The vehicle's centre moved into cell (nx, ny): the original cell bookkeeping of MoveUnit's
// reservation + halfway handover in one go (vehicle bit and owner on the new cell, the old
// cell's owner back to its infantry), and the crate pickup of entering a cell.
void World::modernEnterCell(Unit& u, int nx, int ny) {
    std::uint32_t& from = cell(u.blockFromX, u.blockFromY).flags;
    if (!modernVehicleAt(u.blockFromX, u.blockFromY) || modernVehicleAt(u.blockFromX, u.blockFromY) == &u) {
        from &= ~kVehicle;
        if (from & kInfantryMask) from = (from & ~kOwnerMask) | ((from >> kInfantryOwnerShift) & 7);
        if (vehicleAt_.size() == cells_.size())
            vehicleAt_[std::size_t(u.blockFromY) * std::size_t(width_) + std::size_t(u.blockFromX)] = 0;
    }
    std::uint32_t& to = cell(nx, ny).flags;
    to = (to & ~kOwnerMask) | static_cast<std::uint32_t>(u.side) | kVehicle;
    u.blockFromX = u.blockToX = nx;
    u.blockFromY = u.blockToY = ny;
    if (vehicleAt_.size() == cells_.size())
        vehicleAt_[std::size_t(ny) * std::size_t(width_) + std::size_t(nx)] = ((u.side << 16) | u.index) + 1;
    if ((to & kCrate) && pickupCrate(u)) u.mm.goalTileX = -1;  // units crate: re-plan round the new units
}

// Within a quarter tile of the centre of its cell (each axis): where a modern vehicle may ask for
// a carryall (World::airliftRequestPoint). Every route passes that close to the centres of the
// cells it crosses often enough (its plan runs from centre to centre).
bool World::modernNearCellCentre(const Unit& u) const {
    const std::int32_t cx = (u.blockFromX << 21) + (1 << 20), cy = (u.blockFromY << 21) + (1 << 20);
    constexpr std::int32_t kNear = 8 << 16;
    return std::abs(u.posX - cx) <= kNear && std::abs(u.posY - cy) <= kNear;
}

// ---------------------------------------------------------------------------------------
// Group move orders: every vehicle its own tile round the target, keeping the group's shape.

void World::applyModernFormations() {
    std::vector<FormationEntry> batch = std::move(formationBatch_);
    formationBatch_.clear();
    std::vector<char> done(batch.size(), 0);
    for (std::size_t a = 0; a < batch.size(); ++a) {
        if (done[a]) continue;
        std::vector<Unit*> group;
        for (std::size_t b = a; b < batch.size(); ++b) {
            if (done[b] || batch[b].side != batch[a].side || batch[b].x != batch[a].x || batch[b].y != batch[a].y) continue;
            done[b] = 1;
            Unit* u = unit(batch[b].side, batch[b].index);
            if (u && isModernVehicle(*u) && u->state == UnitState::Moving && u->targetX == batch[b].x &&
                u->targetY == batch[b].y && std::find(group.begin(), group.end(), u) == group.end())
                group.push_back(u);
        }
        const int n = static_cast<int>(group.size());
        if (n < 2) continue;
        const int tx = batch[a].x, ty = batch[a].y;
        // The group's centre and its offsets (px), squeezed to about sqrt(n) tiles across.
        std::int64_t cx = 0, cy = 0;
        for (const Unit* u : group) cx += u->posX >> 16, cy += u->posY >> 16;
        cx /= n;
        cy /= n;
        int spread = 1;
        while (spread * spread < n) ++spread;
        const std::int64_t limit = std::int64_t(spread) * 32;
        std::int64_t far = 1;
        for (const Unit* u : group)
            far = std::max<std::int64_t>({far, std::llabs((u->posX >> 16) - cx), std::llabs((u->posY >> 16) - cy)});
        // Free tiles round the target, nearest rings first.
        std::vector<std::pair<int, int>> slots;
        auto isMember = [&](int x, int y) {
            for (const Unit* u : group)
                if (u->blockFromX == x && u->blockFromY == y) return true;
            return false;
        };
        for (int r = 0; r <= 8 && int(slots.size()) < 2 * n; ++r)
            for (int dy = -r; dy <= r; ++dy)
                for (int dx = -r; dx <= r; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                    const int x = tx + dx, y = ty + dy;
                    if (!modernStaticPass(x, y, *group[0])) continue;
                    if ((cell(x, y).flags & (kAnyUnit | kBuilding)) && !isMember(x, y)) continue;
                    slots.push_back({x, y});
                }
        if (slots.empty()) continue;
        // Wanted tile per unit; those nearest the centre choose first.
        std::vector<std::array<std::int64_t, 4>> want;  // {order key, wantX px, wantY px, unit}
        for (int k = 0; k < n; ++k) {
            const Unit* u = group[std::size_t(k)];
            std::int64_t ox = (u->posX >> 16) - cx, oy = (u->posY >> 16) - cy;
            if (far > limit) ox = ox * limit / far, oy = oy * limit / far;
            want.push_back({ox * ox + oy * oy, tx * 32 + 16 + ox, ty * 32 + 16 + oy, k});
        }
        // A group strung out along the way (a file leaving a base, owner report 2026-11-25: "they follow
        // each other like a snake, even fast units") would keep its file shape: instead it forms a box
        // across the way - about sqrt(n) side by side, the front row on the target, the units ahead in
        // the front rows, each row ordered by its units' sides of the way - so they drive side by side.
        {
            const std::int64_t gx = tx * 32 + 16 - cx, gy = ty * 32 + 16 - cy;
            if (std::llabs(gx) + std::llabs(gy) >= 64) {
                const int hd = headingOf(toFix(static_cast<std::int32_t>(gx)), toFix(static_cast<std::int32_t>(gy)));
                const std::int64_t hx = sinH(hd), hy = -cosH(hd);  // along the way (Q16)
                std::vector<std::array<std::int64_t, 3>> loc;      // {along, lat, k}
                std::int64_t aLo = 0, aHi = 0, lLo = 0, lHi = 0;
                for (int k = 0; k < n; ++k) {
                    const Unit* u = group[std::size_t(k)];
                    const std::int64_t ox = (u->posX >> 16) - cx, oy = (u->posY >> 16) - cy;
                    const std::int64_t a = (ox * hx + oy * hy) >> 16, l = (ox * -hy + oy * hx) >> 16;
                    loc.push_back({a, l, k});
                    aLo = std::min(aLo, a), aHi = std::max(aHi, a), lLo = std::min(lLo, l), lHi = std::max(lHi, l);
                }
                if (aHi - aLo > 3 * (lHi - lLo) / 2 + 32) {  // longer along the way than across it
                    std::sort(loc.begin(), loc.end(), [](const auto& p, const auto& q) {
                        return p[0] != q[0] ? p[0] > q[0] : p[2] < q[2];  // front first
                    });
                    const int cols = spread;
                    want.clear();
                    for (int r0 = 0; r0 < n; r0 += cols) {
                        const int r1 = std::min(n, r0 + cols);
                        std::sort(loc.begin() + r0, loc.begin() + r1, [](const auto& p, const auto& q) {
                            return p[1] != q[1] ? p[1] < q[1] : p[2] < q[2];  // left to right across the way
                        });
                        const int inRow = r1 - r0, row = r0 / cols;
                        for (int c = 0; c < inRow; ++c) {
                            const std::int64_t lat = (2 * c - (inRow - 1)) * 16, along = -row * 32;  // 1 tile apart
                            const std::int64_t wx = tx * 32 + 16 + ((along * hx + lat * -hy) >> 16);
                            const std::int64_t wy = ty * 32 + 16 + ((along * hy + lat * hx) >> 16);
                            want.push_back({std::int64_t(r0 + c), wx, wy, loc[std::size_t(r0 + c)][2]});
                        }
                    }
                }
            }
        }
        std::sort(want.begin(), want.end());
        std::vector<char> used(slots.size(), 0);
        for (const auto& w : want) {
            std::size_t pick = slots.size();
            std::int64_t bd = 0;
            for (std::size_t s = 0; s < slots.size(); ++s) {
                if (used[s]) continue;
                const std::int64_t dx = slots[s].first * 32 + 16 - w[1], dy = slots[s].second * 32 + 16 - w[2];
                const std::int64_t d = dx * dx + dy * dy;
                if (pick == slots.size() || d < bd) pick = s, bd = d;
            }
            if (pick == slots.size()) break;
            used[pick] = 1;
            Unit* u = group[std::size_t(w[3])];
            u->targetX = slots[pick].first;
            u->targetY = slots[pick].second;
        }
    }
}

// ---------------------------------------------------------------------------------------
// One tick of a modern vehicle (called through moveUnit). Returns false when it has arrived
// (stands on its target tile), true while driving, turning or waiting - MoveUnit's contract.
// posSteps = 1 while it is under way, 0 standing (the original's "at a tile centre" for the
// callers that fire / plan only from rest).

bool World::moveUnitModern(Unit& u) {
    ModernMotion& m = u.mm;
    const auto& t = unitTemplate(u);
    const int side = u.side;
    // Anything that moved the unit or turned its body (MoveUnitSimple leaving a factory, a
    // carryall drop, FireAt turning a turretless unit, a load) restarts from rest / that facing.
    if (m.heading < 0 || (((m.heading + 1024) >> 11) & 31) != (u.facing & 31)) m.heading = (u.facing & 31) << 11;
    if (u.posX != m.lastX || u.posY != m.lastY) {
        m.speed = 0;
        m.goalTileX = -1;
    }
    if ((u.flags & kBlockToMarked) && (u.blockToX != u.blockFromX || u.blockToY != u.blockFromY)) {
        // An original step (MoveUnitSimple) in progress: let it finish where it is going.
        u.targetX = u.blockToX;
        u.targetY = u.blockToY;
    }
    if (u.flags & kStateChanged) {  // a new order / state (a plan to the same tile stays: docking, repair pads)
        u.flags &= 0x3FFFFFFFu;
        m.flags &= static_cast<std::uint8_t>(~ModernMotion::kAvoidUnits);
        m.stall = 0;
    }
    // The attack states chase: the target follows the enemy every tick (AttackUnit / AttackBuilding
    // set it only from rest - posSteps 0 - which a modern vehicle on the move is not).
    if (u.state == UnitState::AttackingUnit && u.enemySide >= 0 && u.enemySide < kMaxSides) {
        if (const Unit* e = unit(u.enemySide, u.enemyIndex); e && e->state != UnitState::Dead && inBounds(e->blockToX, e->blockToY)) {
            u.targetX = e->blockToX;
            u.targetY = e->blockToY;
            modernAttackApproach(u, e->blockToX, e->blockToY, u.targetX, u.targetY);  // a group fans out
        }
    } else if (u.state == UnitState::AttackingBuilding && u.enemySide >= 0 && u.enemySide < kMaxSides) {
        if (const Building* b = building(u.enemySide, u.enemyIndex); b && b->state != 17) {
            closestBuildingTile(u.blockFromX, u.blockFromY, *b, u.targetX, u.targetY);
            modernAttackApproach(u, u.targetX, u.targetY, u.targetX, u.targetY);
        }
    }
    u.flags &= ~kTurningInPlace;
    if (m.repath) --m.repath;
    const int fixedSelf = fixToTile(u.posX), fixedSelfY = fixToTile(u.posY);
    if (inBounds(fixedSelf, fixedSelfY) && (fixedSelf != u.blockFromX || fixedSelfY != u.blockFromY) &&
        !(u.flags & kBlockToMarked)) {
        // (a position set by someone else without the cell bookkeeping: adopt the cell)
        modernEnterCell(u, fixedSelf, fixedSelfY);
    }
    auto finish = [&](bool moving) {
        u.posSteps = moving ? 1 : 0;
        u.posStepsMax = 0;
        u.stepTargetX = m.goalX;
        u.stepTargetY = m.goalY;
        m.lastX = u.posX;
        m.lastY = u.posY;
        u.facing = ((m.heading + 1024) >> 11) & 31;
    };
    // Waiting for targets while stuck (MoveUnit's UnitAutoTarget when RouteRetryDelay is set).
    if (m.stall != 0 && (static_cast<std::uint32_t>(u.index & 7) == (gameTicks_ & 7) || u.enemyIndex != kNoIndex) &&
        !unitIsHiddenStealth(u) && u.state != UnitState::AttackingTileOnRoute && u.state == UnitState::Moving) {
        unitAutoTarget(u);
        if (u.flags & kStateChanged) {  // it engaged: the attack state drives from the next tick
            finish(m.speed != 0);
            return true;
        }
    }

    // Include the fallback search inside modernPlan once, even when it retries recursively.
    const auto plan = [&] {
        BattleProfile::Scope timing(&BattleProfile::routeMs);
        return modernPlan(u);
    };
    // ---- plan ----
    if (u.targetX != m.goalTileX || u.targetY != m.goalTileY) {
        const bool throttle = m.goalTileX >= 0 && m.repath > 0 && m.wpCount != 0 &&
                              (u.state == UnitState::AttackingUnit || u.state == UnitState::AttackingBuilding);
        if (!throttle) {
            m.repath = 8;
            m.flags &= static_cast<std::uint8_t>(~(ModernMotion::kStopping | ModernMotion::kPartial | ModernMotion::kYield));
            if (u.targetX == u.blockFromX && u.targetY == u.blockFromY) {
                m.goalTileX = static_cast<std::int16_t>(u.targetX);
                m.goalTileY = static_cast<std::int16_t>(u.targetY);
                m.goalX = u.posX;
                m.goalY = u.posY;
                m.wpCount = m.wpIndex = 0;
                if (m.speed == 0) {  // already there
                    finish(false);
                    return false;
                }
                m.flags |= ModernMotion::kStopping;  // brake where it is
            } else if (!plan()) {
                m.speed = 0;
                finish(false);
                return false;  // nowhere to go: stays (target = its cell)
            }
        }
    } else if (m.speed == 0 && u.targetX == u.blockFromX && u.targetY == u.blockFromY &&
               ((m.flags & ModernMotion::kStopping) || (u.posX == m.goalX && u.posY == m.goalY))) {
        m.flags &= static_cast<std::uint8_t>(~ModernMotion::kStopping);
        finish(false);
        return false;  // arrived
    }
    const bool stopping = (m.flags & ModernMotion::kStopping) != 0;

    // Pulled over for a vehicle met head-on: wait on the pull-over cell until nothing drives past
    // within a tile (at least 12 ticks, at most 150), then plan to the target again.
    if ((m.flags & ModernMotion::kYield) && m.wpCount != 0 && m.wpIndex + 1 >= m.wpCount && m.speed == 0 &&
        u.posX == centreOf(m.wpX[m.wpCount - 1]) && u.posY == centreOf(m.wpY[m.wpCount - 1])) {
        ++m.stall;
        if ((m.stall >= 12 && !modernMovingVehicleNear(u)) || m.stall >= 150) {
            m.flags &= static_cast<std::uint8_t>(~(ModernMotion::kYield | ModernMotion::kPartial));
            m.goalTileX = -1;  // plan to the target from the next tick
            m.stall = 0;
        }
        finish(false);
        return true;
    }

    // Near the goal and it is taken by a vehicle standing there (or now blocked): another tile.
    const bool mayRetarget = u.state == UnitState::Moving || u.state == UnitState::MovingAway ||
                             u.state == UnitState::Guarding || u.state == UnitState::MovingToHarvest;
    if (!stopping && mayRetarget && chebyshev(u.blockFromX, u.blockFromY, u.targetX, u.targetY) <= 2 &&
        (u.targetX != u.blockFromX || u.targetY != u.blockFromY)) {
        const Unit* v = modernVehicleAt(u.targetX, u.targetY);
        const std::uint32_t gf = inBounds(u.targetX, u.targetY) ? cell(u.targetX, u.targetY).flags : 0;
        const bool taken = (v && v != &u && v->posSteps == 0) ||
                           (!v && (gf & kAnyUnit) && !canUnitUseSquare(u.targetX, u.targetY, u, side, 0)) ||
                           !modernStaticPass(u.targetX, u.targetY, u);
        if (taken) {
            if (modernPickFreeGoal(u)) {
                if (!plan()) {
                    m.speed = 0;
                    finish(false);
                    return false;
                }
            } else if (m.speed == 0) {  // nothing free round it: stop here
                u.targetX = u.blockFromX;
                u.targetY = u.blockFromY;
                m.goalTileX = static_cast<std::int16_t>(u.targetX);
                m.goalTileY = static_cast<std::int16_t>(u.targetY);
                m.wpCount = m.wpIndex = 0;
                finish(false);
                return false;
            }
        }
    }

    // ---- steer ----
    const bool wantStop = stopping || modernWantsStop(u);
    // The point to drive at: the next corner; skip ahead once the one after it is in sight.
    std::int32_t px = m.goalX, py = m.goalY;
    bool final = true, pullOver = false;
    if (!stopping) {
        while (m.wpIndex < m.wpCount) {
            const std::int32_t wx = centreOf(m.wpX[m.wpIndex]), wy = centreOf(m.wpY[m.wpIndex]);
            const bool last = m.wpIndex + 1 == m.wpCount;
            const std::int32_t d = dist16(wx - u.posX, wy - u.posY);
            if (last && !(m.flags & ModernMotion::kPartial)) {  // the goal itself
                px = wx, py = wy;
                break;
            }
            if (last && (m.flags & ModernMotion::kYield)) {  // the pull-over cell: stop on its centre
                px = wx, py = wy;
                final = false;
                pullOver = true;
                break;
            }
            bool skip = d < toFix(10);
            if (!skip && d < toFix(64)) {
                const std::int32_t nx = last ? m.goalX : centreOf(m.wpX[m.wpIndex + 1]);
                const std::int32_t ny = last ? m.goalY : centreOf(m.wpY[m.wpIndex + 1]);
                skip = !last && modernLineClear(u, u.posX, u.posY, nx, ny);
            }
            if (!skip) {
                px = wx, py = wy;
                final = false;
                break;
            }
            ++m.wpIndex;
            if (last) {  // the end of a partial plan: plan the rest
                m.goalTileX = -1;
                finish(m.speed != 0);
                return true;
            }
        }
    }
    const std::int32_t toGoal = dist16(m.goalX - u.posX, m.goalY - u.posY);
    const std::int32_t toPoint = dist16(px - u.posX, py - u.posY);
    const int desired = (stopping || toPoint < toFix(1) / 2) ? m.heading : headingOf(px - u.posX, py - u.posY);
    const bool wheeled = t.speedType == 2;
    const int rate = std::max(1, 2048 / (int(t.unitRotationSpeed) + 1));
    int err = wrapH(desired - m.heading);
    m.heading = (m.heading + std::clamp(err, -rate, rate)) & 0xFFFF;
    err = wrapH(desired - m.heading);
    const int aerr = std::abs(err);

    // ---- speed ----
    std::int32_t maxS = std::max<std::int32_t>(stepSpeed(u), 0x2000);
    {
        // The original moves both axes at Speed (a diagonal tile step takes as long as a straight
        // one): the same time per tile of Chebyshev distance at any heading keeps the balance.
        const std::int32_t s = std::abs(sinH(m.heading)), c = std::abs(cosH(m.heading));
        maxS = static_cast<std::int32_t>(std::int64_t(maxS) * 65536 / std::max<std::int32_t>(std::max(s, c), 46341));
    }
    const std::int32_t base = std::max<std::int32_t>(static_cast<std::int32_t>(t.speed), 0x4000);
    const int accelDiv = (t.specialBehavior == behaviour::kHarvester || t.specialBehavior == behaviour::kMcv) ? 16
                         : wheeled ? 6 : 10;
    const std::int32_t accel = std::max<std::int32_t>(base / accelDiv, 0x800);
    const std::int32_t decel = std::max<std::int32_t>(base / 5, 0x1000);
    std::int32_t want = wantStop ? 0 : maxS;
    if (!wantStop) {
        // Slow into turns; tracked vehicles pivot on the spot for sharp ones, wheeled ones arc.
        if (aerr > 60 * kDeg) {
            want = (wheeled && toGoal > toFix(48) && m.speed > 0) ? maxS / 3 : 0;
        } else if (aerr > 15 * kDeg) {
            want = static_cast<std::int32_t>(std::int64_t(want) * (60 * kDeg - (aerr - 15 * kDeg) * 4 / 5) / (60 * kDeg));
        }
        if (final) want = std::min(want, std::max<std::int32_t>(brakeSpeed(toGoal, decel), toGoal > 0 ? 0x1000 : 0));
        if (pullOver) want = std::min(want, std::max<std::int32_t>(brakeSpeed(toPoint, decel), toPoint > 0 ? 0x1000 : 0));
    }
    // Cells ahead holding a unit we may not enter, and the vehicle in front: brake in time.
    int blockX = -1, blockY = -1;
    if (want > 0) {
        BattleProfile::Scope timing(&BattleProfile::avoidanceMs);
        const std::int32_t hx = sinH(m.heading), hy = -cosH(m.heading);
        const std::int32_t look = std::min<std::int32_t>(toFix(48), toFix(18) + std::int32_t(std::int64_t(m.speed) * m.speed / (2 * decel)));
        int lastCx = u.blockFromX, lastCy = u.blockFromY;
        for (std::int32_t s = toFix(6); s <= look; s += toFix(6)) {
            const int cx = fixToTile(u.posX + std::int32_t(std::int64_t(hx) * s >> 16));
            const int cy = fixToTile(u.posY + std::int32_t(std::int64_t(hy) * s >> 16));
            if (cx == lastCx && cy == lastCy) continue;
            lastCx = cx, lastCy = cy;
            if (!inBounds(cx, cy)) break;
            if (final && cx == u.targetX && cy == u.targetY && (cell(cx, cy).flags & kAnyUnit) == 0) continue;
            if ((cell(cx, cy).flags & kAnyUnit) && !canUnitUseSquare(cx, cy, u, side, 0)) {
                // A vehicle driving on the same way is followed (below), not braked for.
                if (const Unit* v = modernVehicleAt(cx, cy); v && v != &u && v->mm.speed > 0 && v->posSteps != 0 &&
                    (std::int64_t(sinH(v->mm.heading)) * hx + std::int64_t(-cosH(v->mm.heading)) * hy) >> 16 > 32768)
                    continue;
                want = std::min(want, brakeSpeed(s - toFix(14), decel));
                blockX = cx, blockY = cy;
                // A unit standing in the way (not near the goal): plan round it now, as the original's
                // GetNextSquare searches again as soon as its next route cell is blocked (at most every
                // 16 ticks; when going round costs more than ~10 tiles the plan still goes through it).
                const Unit* sv = modernVehicleAt(cx, cy);
                const bool standing = !sv || (sv->mm.speed == 0 && sv->posSteps == 0);
                if (standing && m.repath == 0 && !stopping && !(m.flags & ModernMotion::kYield) &&
                    chebyshev(cx, cy, u.targetX, u.targetY) > 1) {
                    m.goalTileX = -1;
                    m.repath = 16;
                }
                break;
            }
        }
        // Following: the nearest vehicle ahead within ~1.5 tiles of the line.
        const int ax = fixToTile(u.posX + 24 * hx), ay = fixToTile(u.posY + 24 * hy);
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const Unit* v = modernVehicleAt(ax + dx, ay + dy);
                if (!v || v == &u) continue;
                const std::int64_t vx = std::int64_t(v->posX - u.posX), vy = std::int64_t(v->posY - u.posY);
                const std::int64_t along = (vx * hx + vy * hy) >> 16, lat = std::llabs((vx * hy - vy * hx) >> 16);
                // (one about beside it - less than 10 px ahead - does not hold it back: the cells keep them apart)
                // A standing one (an attacker stopped to fire short of its cell's centre) holds us back
                // only when nearly in line: the cells keep the vehicles apart, and a wider check left
                // the next attacker stuck beside it for good (group attack, 2026-11-25).
                const bool standingV = v->mm.speed == 0 && v->posSteps == 0;
                if (along <= toFix(10) || lat >= toFix(standingV ? 12 : 20) || along >= toFix(48)) continue;
                std::int32_t lim = brakeSpeed(static_cast<std::int32_t>(along) - kFollowGap, decel);
                std::int64_t same = 0;
                if (v->posSteps != 0 && v->mm.speed > 0) {
                    same = (std::int64_t(sinH(v->mm.heading)) * hx + std::int64_t(-cosH(v->mm.heading)) * hy) >> 16;
                    if (same > 0) lim += static_cast<std::int32_t>(std::int64_t(v->mm.speed) * same >> 16);
                }
                if (lim < want) {
                    want = lim;
                    if (want == 0 && blockX < 0) blockX = v->blockFromX, blockY = v->blockFromY;
                    // Overtaking (owner report 2026-11-25, "fast units crawl"): held back by a slower
                    // vehicle driving the same way (a trike behind a column of tanks at half its speed),
                    // plan round the vehicles ahead - the original's GetNextSquare 0x4936a0 searches
                    // FindPath mode 0 (every unit blocks) as soon as its next cell is held and takes
                    // that route while it is shorter than total + 10 (kAvoidUnits then stays until the
                    // next order / state, as for the stuck re-plan below).
                    if (same > 0 && std::int64_t(v->mm.speed) * 3 < std::int64_t(maxS) * 2 && lim * 4 < maxS * 3 &&
                        m.repath == 0 && !stopping && !(m.flags & (ModernMotion::kAvoidUnits | ModernMotion::kYield)) &&
                        chebyshev(u.blockFromX, u.blockFromY, u.targetX, u.targetY) > 3) {
                        m.flags |= ModernMotion::kAvoidUnits;
                        m.goalTileX = -1;
                    }
                }
            }
    }
    if (m.speed < want) m.speed = std::min(want, m.speed + accel);
    else m.speed = std::max(want, m.speed - decel);

    // ---- move ----
    bool arrived = false;
    std::int32_t nx = u.posX, ny = u.posY;
    if (m.speed > 0) {
        nx = u.posX + std::int32_t(std::int64_t(m.speed) * sinH(m.heading) >> 16);
        ny = u.posY - std::int32_t(std::int64_t(m.speed) * cosH(m.heading) >> 16);
        if (!stopping && final && toGoal <= m.speed && aerr < 30 * kDeg) {  // reaches the goal this tick
            nx = m.goalX, ny = m.goalY;
            m.speed = 0;
            arrived = true;
        }
        if (pullOver && toPoint <= m.speed && aerr < 30 * kDeg) {  // on the pull-over cell's centre: wait there
            nx = px, ny = py;
            m.speed = 0;
        }
    } else if (!stopping && final && toGoal != 0 && toGoal < toFix(2) && !wantStop) {
        nx = m.goalX, ny = m.goalY;  // creep the last pixel
        arrived = true;
    } else if (pullOver && toPoint != 0 && toPoint < toFix(2) && !wantStop) {
        nx = px, ny = py;
    }
    // The cell the centre moves into must be free: else slide along the cell edge (one axis of the
    // step) when that is free - a vehicle clipping the corner of an occupied / blocked cell glides
    // past it instead of stopping.
    int staticHit = 0, unitX = -1, unitY = -1;
    // Leaving a building cell it stands on (the starport's centre) diagonally: the corner it cuts
    // may touch the building cells beside both - pass them, as the original's diagonal step does.
    const bool escaping = !modernStaticPass(u.blockFromX, u.blockFromY, u) && m.wpIndex < m.wpCount &&
                          chebyshev(m.wpX[m.wpIndex], m.wpY[m.wpIndex], u.blockFromX, u.blockFromY) == 1;
    auto enterable = [&](std::int32_t x, std::int32_t y) {
        const int tx = fixToTile(x), ty = fixToTile(y);
        if (tx == u.blockFromX && ty == u.blockFromY) return true;
        const bool cornerCell = escaping && inBounds(tx, ty) && (cell(tx, ty).flags & kBuilding) &&
                                chebyshev(tx, ty, m.wpX[m.wpIndex], m.wpY[m.wpIndex]) == 1 &&
                                chebyshev(tx, ty, u.blockFromX, u.blockFromY) == 1;
        if (!cornerCell && (!inBounds(tx, ty) || !modernStaticPass(tx, ty, u))) {
            ++staticHit;
            return false;
        }
        if (canUnitUseSquare(tx, ty, u, side, 0)) return true;
        if (unitX < 0) unitX = tx, unitY = ty;
        return false;
    };
    bool blocked = false;
    if (!enterable(nx, ny)) {
        const bool xFirst = std::abs(nx - u.posX) >= std::abs(ny - u.posY);
        const std::int32_t ax1 = xFirst ? nx : u.posX, ay1 = xFirst ? u.posY : ny;
        const std::int32_t ax2 = xFirst ? u.posX : nx, ay2 = xFirst ? ny : u.posY;
        if ((ax1 != u.posX || ay1 != u.posY) && enterable(ax1, ay1)) nx = ax1, ny = ay1;
        else if ((ax2 != u.posX || ay2 != u.posY) && enterable(ax2, ay2)) nx = ax2, ny = ay2;
        else blocked = true;
        arrived = false;
        if (!blocked) m.speed -= m.speed / 4;  // scraping along the edge
        if (unitX >= 0 && blockX < 0) blockX = unitX, blockY = unitY;
        if (blocked && staticHit && unitX < 0) m.goalTileX = -1;  // something new in the way (a building): plan again
    }
    const int ntx = fixToTile(nx), nty = fixToTile(ny);
    if (blocked) {
        m.speed = 0;
        arrived = false;
    } else {
        u.posX = nx;
        u.posY = ny;
        if (ntx != u.blockFromX || nty != u.blockFromY) modernEnterCell(u, ntx, nty);
        if (stopping && (u.targetX != u.blockFromX || u.targetY != u.blockFromY)) {
            u.targetX = u.blockFromX;  // braking carried it into the next cell: stop there
            u.targetY = u.blockFromY;
            m.goalTileX = static_cast<std::int16_t>(u.targetX);
            m.goalTileY = static_cast<std::int16_t>(u.targetY);
        }
    }

    // ---- stuck behind someone ----
    if (m.speed == 0 && !wantStop && !arrived && aerr <= 60 * kDeg && blockX >= 0) {
        ++m.stall;
        const Unit* v = modernVehicleAt(blockX, blockY);
        int vs = 0, vi = 0;
        const Unit* any = v ? v : getUnitOnTile(blockX << 5, blockY << 5, vs, vi, false);
        const int owner = any ? any->side : static_cast<int>(cell(blockX, blockY).flags & kOwnerMask);
        const bool friendly = diplomacy(side, owner) == 0;
        // Make room - only when there is no way round (owner report 2026-11-25: "my harvester still
        // asks troops to move"). The original's GetNextSquare 0x4936a0 asks the units on the next route
        // cell to move away only in RouteMode >= 2, i.e. after its mode 0 / 1 searches found no route
        // round them. So: a blocker on / beside the goal is asked at once; otherwise the first stop
        // re-plans round the units in the way (kAvoidUnits closes their cells), and only when that
        // plan found no way round (modernPlan dropped kAvoidUnits) are they asked.
        const bool atGoal = chebyshev(blockX, blockY, u.targetX, u.targetY) <= 1;
        const bool idleBlocker = friendly && any && any->posSteps == 0 &&
                                 (any->state == UnitState::Idle || any->state == UnitState::Guarding);
        if (idleBlocker && !atGoal && m.stall == 6 && !(m.flags & ModernMotion::kAvoidUnits)) {
            m.flags |= ModernMotion::kAvoidUnits;  // round them first
            m.goalTileX = -1;
        } else if (idleBlocker && (atGoal ? (m.stall == 6 || m.stall % 40 == 0)
                                          : ((m.stall > 6 && !(m.flags & ModernMotion::kAvoidUnits) &&
                                              (m.stall == 12 || m.stall % 40 == 0)) ||
                                             (m.stall >= 80 && m.stall % 40 == 0)))) {  // (still stuck after all)
            Unit* parked = v ? unit(v->side, v->index) : nullptr;
            if (!parked || !modernParkForPassage(*parked, u))
                askUnitsOnTileToMoveAway(u, blockX, blockY);
        }
        // Head-on with a friendly vehicle stopped by us (it faces us within 60 degrees and is stuck
        // too): a fixed tie-break instead of both re-planning round each other the same way. The
        // yielder (one that may give up its plan; of two, the higher side/pool index) pulls over off
        // the other's lane; the other holds its plan and does not re-plan while the yielder clears
        // the way (it tries to pull over itself after 48 ticks, re-plans as before after 96).
        bool holdForYield = false, pulledOver = false;
        if (friendly && v && v != &u && !(m.flags & ModernMotion::kYield)) {
            if (v->mm.flags & ModernMotion::kYield) {
                holdForYield = m.stall < 150;  // it is pulling over: let it
            } else if (v->mm.speed == 0 && v->mm.stall > 0) {
                const std::int64_t dx = std::int64_t(u.posX) - v->posX, dy = std::int64_t(u.posY) - v->posY;
                const std::int64_t along = (dx * sinH(v->mm.heading) - dy * cosH(v->mm.heading)) >> 16;
                if (along * 2 > dist16(static_cast<std::int32_t>(dx), static_cast<std::int32_t>(dy))) {
                    const int keyU = (u.side << 16) | u.index, keyV = (v->side << 16) | v->index;
                    const bool yields = modernCanYield(u) && (!modernCanYield(*v) || keyU > keyV);
                    if (yields) {
                        pulledOver = m.stall >= 6 && (m.stall - 6) % 12 == 0 && modernPullOver(u, *v);
                    } else {
                        // (and again every 48 ticks: the yielder may be boxed in for good - a
                        // harvester on a refinery dock in a pocket of the building whose only way
                        // out is the cell we hold, owner report 2026-11-25)
                        pulledOver = m.stall >= 48 && m.stall % 48 == 0 && modernCanYield(u) && modernPullOver(u, *v);
                        holdForYield = m.stall < 96;
                    }
                }
            }
        }
        if (pulledOver) {
            // (drives to the pull-over cell from the next tick)
        } else if (!friendly && m.stall == 30 && t.primaryWeapon != -1 && u.state == UnitState::Moving) {
            // An enemy in the way: attack it, then go on (GetNextSquare's state 10 rule).
            u.rememberX = u.targetX;
            u.rememberY = u.targetY;
            u.oldState = u.state;
            u.targetX = blockX;
            u.targetY = blockY;
            unitAdjustState(u, UnitState::AttackingTileOnRoute);
        } else if (m.stall % 24 == 0 && !holdForYield) {
            if (chebyshev(u.blockFromX, u.blockFromY, u.targetX, u.targetY) <= 2 && m.stall >= 72) {
                u.targetX = u.blockFromX;  // close enough and still blocked: stay
                u.targetY = u.blockFromY;
            } else {
                m.flags |= ModernMotion::kAvoidUnits;  // round the vehicles in the way
                m.goalTileX = -1;
            }
        }
    } else if (m.speed > 0) {
        m.stall = 0;
        if (m.flags & ModernMotion::kAvoidUnits) {
            // (kept until the next plan: a re-plan for another reason routes normally again)
        }
    }

    // ---- turret: at the enemy while the hull drives ----
    if (t.primaryWeaponUseBarrel) {
        int want32 = ((m.heading + 1024) >> 11) & 31;
        const int ux = u.posX >> 16, uy = u.posY >> 16;
        if (u.state == UnitState::AttackingUnit || (u.state == UnitState::Guarding && u.enemyIndex != kNoIndex)) {
            if (const Unit* e = u.enemySide >= 0 && u.enemySide < kMaxSides ? unit(u.enemySide, u.enemyIndex) : nullptr)
                want32 = getFacing(ux, uy, e->posX >> 16, e->posY >> 16);
        } else if (u.state == UnitState::AttackingTile || u.state == UnitState::AttackingTileOnRoute) {
            want32 = getFacing(ux, uy, u.targetX * 32 + 16, u.targetY * 32 + 16);
        } else if (u.state == UnitState::AttackingBuilding) {
            if (const Building* b = u.enemySide >= 0 && u.enemySide < kMaxSides ? building(u.enemySide, u.enemyIndex) : nullptr) {
                int bx = 0, by = 0;
                closestBuildingTile(u.blockFromX, u.blockFromY, *b, bx, by);
                want32 = getFacing(ux, uy, bx * 32 + 16, by * 32 + 16);
            }
        }
        rotateTurret(u, want32);
    }

    if (arrived || (stopping && m.speed == 0)) {
        m.flags &= static_cast<std::uint8_t>(~ModernMotion::kStopping);
        if (stopping) {
            u.targetX = u.blockFromX;
            u.targetY = u.blockFromY;
            m.goalTileX = static_cast<std::int16_t>(u.targetX);
            m.goalTileY = static_cast<std::int16_t>(u.targetY);
        }
        m.goalX = u.posX;
        m.goalY = u.posY;
        finish(false);
        return !(u.blockFromX == u.targetX && u.blockFromY == u.targetY);
    }
    // Under way (or turning towards the way) unless held at rest by the attack range.
    const bool underWay = m.speed != 0 || (!wantStop && aerr != 0) || (!wantStop && toPoint != 0 && blockX < 0);
    finish(underWay);
    return true;
}

}  // namespace d2k::game
