// Build plans (NOT ORIGINAL; a game rule: the multiplayer lobby's "Build plans", single player with
// Options -> Production queue: Extended). The player marks where a building goes before it is ready:
//   - a single plan (the icon of the building in production clicked, then the ground): when that
//     building is ready it is placed there by itself;
//   - a line of plans (a ready wall dragged along the ground): the first segment is placed as usual,
//     the others are queued; the construction yard builds them one after another (an idle yard
//     picks the next planned type) and each is placed on the first free planned cell.
// The placement test is the original's own (canPlaceBuilding, the cursor rule), checked when the
// building is ready, in plan order; a plan that does not fit yet stays and is tried again. Any
// manual placement of the type drops its single plans; cancelling the type drops all its plans.
// Order-driven, saved (World::buildPlans_, the QOL tail from v16), no RNG: deterministic.

#include "game/world.hpp"

#include <algorithm>

namespace d2k::game {

namespace {
constexpr std::size_t kMaxBuildPlans = 64;  // per side
}

bool World::buildPlansOn() const {
    return mp_.active ? (mp_.rules & mp_rules::kBuildPlans) != 0 : true;  // (single player: the frontend's setting)
}

bool World::orderBuildPlan(int side, int type, int tileX, int tileY, bool append, bool repeat) {
    if (type < 0 || type >= formats::kMaxBuildingTypes || !inBounds(tileX, std::max(1, tileY))) return false;
    Order o{Order::BuildPlan, side, (append ? 1 : 0) | (repeat ? 2 : 0), tileX, tileY};
    o.targetIndex = type;
    orders_.push_back(o);
    return true;
}

bool World::orderClearBuildPlans(int side) {
    orders_.push_back({Order::ClearBuildPlans, side, kNoIndex, 0, 0});
    return true;
}

void World::processBuildPlanOrder(const Order& o) {
    if (o.kind == Order::ClearBuildPlans) {
        std::erase_if(buildPlans_, [&](const BuildPlan& p) { return p.side == o.side; });
        return;
    }
    const int type = o.targetIndex;
    if (type < 0 || type >= formats::kMaxBuildingTypes || !inBounds(o.x, std::max(1, o.y))) return;
    const Side& s = sides_[o.side];
    // Only a type the side can build now (its icon) or the one in its yard.
    const bool listed = std::find(s.buildingIcons.begin(), s.buildingIcons.end(), type) != s.buildingIcons.end();
    if (!listed && s.buildingQueue.type != type) return;
    const bool append = (o.unitIndex & 1) != 0, repeat = (o.unitIndex & 2) != 0;
    if (!append) std::erase_if(buildPlans_, [&](const BuildPlan& p) { return p.side == o.side; });
    const auto mine = std::count_if(buildPlans_.begin(), buildPlans_.end(), [&](const BuildPlan& p) { return p.side == o.side; });
    if (static_cast<std::size_t>(mine) >= kMaxBuildPlans) return;
    for (const BuildPlan& p : buildPlans_)
        if (p.side == o.side && p.x == o.x && p.y == o.y) return;  // (one plan per cell)
    buildPlans_.push_back({o.side, type, o.x, o.y, repeat});
}

// A manual placement of `type` uses up the side's single plans of it; a cancel drops all of them.
void World::buildPlansPlaced(int side, int type) {
    if (!buildPlans_.empty())
        std::erase_if(buildPlans_, [&](const BuildPlan& p) { return p.side == side && p.type == type && !p.repeat; });
}
void World::buildPlansCancelled(int side, int type) {
    if (!buildPlans_.empty()) std::erase_if(buildPlans_, [&](const BuildPlan& p) { return p.side == side && p.type == type; });
}

// After the production tick: place ready buildings on their plans, start the next planned type.
void World::updateBuildPlans() {
    for (int side = 0; side < kMaxSides; ++side) {
        if (std::none_of(buildPlans_.begin(), buildPlans_.end(), [&](const BuildPlan& p) { return p.side == side; })) continue;
        Side& s = sides_[side];
        ProductionSlot& q = s.buildingQueue;
        if (q.type >= 0 && q.progress >= kBuildDone && !q.onHold) {
            const int type = q.type;
            for (auto it = buildPlans_.begin(); it != buildPlans_.end(); ++it) {
                if (it->side != side || it->type != type || !canPlaceBuilding(side, type, it->x, it->y)) continue;
                const int x = it->x, y = std::max(1, it->y);
                buildPlans_.erase(it);
                placeBuilding(side, type, x, y);
                break;
            }
        } else if (q.type < 0) {
            // An idle yard: the first planned type of a line that is still on the sidebar.
            for (auto it = buildPlans_.begin(); it != buildPlans_.end();) {
                if (it->side != side || !it->repeat) {
                    ++it;
                    continue;
                }
                if (std::find(s.buildingIcons.begin(), s.buildingIcons.end(), it->type) == s.buildingIcons.end()) {
                    it = buildPlans_.erase(it);  // (no longer buildable: the plan goes)
                    continue;
                }
                buildingPick(side, it->type);
                break;
            }
        }
    }
}

}  // namespace d2k::game
