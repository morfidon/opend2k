#include "game/placement_exits.hpp"
#include "game/world.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace d2k::game {
namespace {
constexpr int radius = 6, width = 2 * radius + 1;
struct Step { int x, y; };
constexpr Step directions[] = {{0, 1}, {1, 0}, {-1, 0}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}};

// A path to the perimeter is a way out of the local building cluster. Remember its first step
// for the marker. Never treat the map edge itself as a destination outside the playable area.
template<class Flags>
Step wayOut(int sx, int sy, int side, bool modern, Flags flags) {
    using namespace cell_flags;
    auto pass = [&](int x, int y) {
        const auto f = flags(x, y);
        return f & kBuilding ? (f & kExitTile) && int(f & kOwnerMask) == side : bool(f & kDriveOn);
    };
    struct Node { int x, y; Step first; };
    std::array<Node, width * width> queue;
    std::array<bool, width * width> seen{};
    seen[radius * width + radius] = true;
    queue[0] = {sx, sy, {}};
    int end = 1;
    for (int i = 0; i < end; ++i) {
        const auto n = queue[i];
        const bool dockEscape = i == 0 && (!pass(sx, sy) ||
            (!pass(sx - 1, sy) && !pass(sx + 1, sy) && !pass(sx, sy - 1) && !pass(sx, sy + 1)));
        for (auto d : directions) {
            const int x = n.x + d.x, y = n.y + d.y;
            const int idx = (y - sy + radius) * width + x - sx + radius;
            if (seen[idx] || !pass(x, y)) continue;
            if (modern && d.x && d.y && (!pass(x, n.y) || !pass(n.x, y))) {
                if (!dockEscape) continue;
                if (pass(sx, sy) && (!(flags(x, n.y) & kBuilding) || !(flags(n.x, y) & kBuilding))) continue;
            }
            const Step first = i == 0 ? d : n.first;
            if (std::max(std::abs(x - sx), std::abs(y - sy)) == radius) return first;
            seen[idx] = true;
            queue[end++] = {x, y, first};
        }
    }
    return {};
}
}

std::vector<ExitPreview> placementExits(const World& w, int side, int type, int px, int py) {
    using namespace cell_flags;
    using namespace building_behaviour;
    const auto& t = w.rules().templates->bin.buildings[type];
    const auto behaviour = t.specialBehavior;
    auto solid = [&](int x, int y) {
        const int c = x - px, r = y - py;
        return behaviour != building_behaviour::kConcrete && c >= 0 && c < 4 && r >= 0 && r < 4 &&
               (t.tilesOccupiedSolid & (1u << (r * 4 + c)));
    };
    auto before = [&](int x, int y) -> std::uint32_t { return w.inBounds(x, y) ? w.cell(x, y).flags : 0; };
    auto after = [&](int x, int y) -> std::uint32_t {
        if (!w.inBounds(x, y) || !solid(x, y)) return before(x, y);
        const int c = x - px, r = y - py;
        const bool exit = (behaviour == kLightFactory && c == 2 && r == 1) ||
                          (behaviour == kHeavyFactory && c == 0 && r == 2) ||
                          (behaviour == kRepairPad && !(c == 1 && r == 1));
        return kBuilding | (exit ? kExitTile : 0u) | side;
    };
    std::vector<ExitPreview> result;
    const auto& s = w.sides()[side];
    for (int i = s.firstBuilding; i != -1; i = s.nextObject(i)) {
        const auto& b = s.buildings[i];
        const auto& bt = w.buildingTemplate(b);
        const bool factory = bt.specialBehavior == kLightFactory || bt.specialBehavior == kHeavyFactory;
        if (b.health <= 0 || (!factory && bt.specialBehavior != kRefinery)) continue;
        const int dockX = b.tileX + bt.exitPoint1X, dockY = b.tileY + bt.exitPoint1Y;
        const int x = factory ? b.tileX + bt.exitPoint2X : dockX;
        const int y = factory ? b.tileY + bt.exitPoint2Y : dockY;
        if (!w.inBounds(x, y) || px > x + 3 || py > y + 3 || px + 3 < x - 3 || py + 3 < y - 3) continue;
        const bool covered = (solid(x, y) && !(after(x, y) & kExitTile)) ||
                             (solid(dockX, dockY) && !(after(dockX, dockY) & kExitTile));
        const auto next = covered ? Step{} : wayOut(x, y, side, w.modernMovement(), after);
        const bool blocked = !next.x && !next.y;
        const auto arrow = blocked ? wayOut(x, y, side, w.modernMovement(), before) : next;
        if (!arrow.x && !arrow.y) continue;  // Already enclosed.
        result.push_back({x, y, arrow.x, arrow.y, blocked});
    }
    return result;
}
}
