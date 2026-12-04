#pragma once

#include <vector>

namespace d2k::game {
class World;

struct ExitPreview {
    int x, y;    // Dock or factory exit, in tiles.
    int dx, dy;  // First step towards open ground.
    bool newlyBlocked;
};

// Nearby ground-vehicle exits during placement. Ignores temporary unit occupancy.
std::vector<ExitPreview> placementExits(const World& world, int side, int type, int x, int y);
}
