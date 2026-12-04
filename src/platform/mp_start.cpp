#include "platform/mp_start.hpp"

#include "formats/colour_ramp.hpp"

#include <algorithm>

namespace d2k::platform {

std::uint32_t lobbyRulesOf(const Settings& s) {
    namespace r = game::mp_rules;
    std::uint32_t v = 0;
    if (s.modernMovement) v |= r::kModernMovement;
    if (s.unlimitedUnits) v |= r::kUnlimitedUnits;
    if (s.rallyPoints) v |= r::kRallyPoints;
    if (s.extendedQueue()) v |= r::kExtendedQueue;
    if (s.attackMove) v |= r::kAttackMove | r::kPatrol;  // (patrols are attack-moves: one setting)
    if (s.unlimitedOrders) v |= r::kUnlimitedOrders;
    if (s.tacticalPause) v |= r::kTacticalPause;
    if (s.veterancy) v |= r::kVeterancy;
    if (s.extendedQueue()) v |= r::kBuildPlans;  // (build plans go with the extended queue)
    return v;
}

game::MpStart hotSeatStart(const GameStart& base, const std::vector<int>& players, const Settings& host,
                           std::uint32_t seed, const std::vector<std::uint32_t>& freeColours) {
    game::MpStart m;
    m.map = base.map;
    m.tileset = base.tileset;
    m.seed = seed;
    for (std::size_t k = 0; k < players.size() && k < std::size_t(game::kMaxSides); ++k) {
        game::MpPlayer p;
        p.name = "Player " + std::to_string(k + 1);
        p.side = std::clamp(players[k], 0, game::kMaxSides - 1);
        p.house = (base.sk.playerHouse + p.side) % 3;
        static constexpr int kColours[6] = {0, 1, 2, 3, 5, 6};  // (4 and 7: colours the AI skips too)
        p.color = (p.side == 0 ? base.sk.playerColor : kColours[p.side % 6]) & 7;
        p.peer = 0;  // all on this machine
        if (k < freeColours.size() && freeColours[k]) {  // a free colour (the picker's): the nearest preset stays in `color`
            p.customRgb = freeColours[k];
            p.color = formats::nearestPreset(p.customRgb);
        }
        m.players.push_back(p);
    }
    const int sides = m.humanSideCount();
    for (int a = 0; a < base.sk.aiPlayers && sides + a < game::kMaxSides; ++a) {
        game::MpPlayer p;
        p.name = "Computer " + std::to_string(a + 1);
        p.human = false;
        m.players.push_back(p);
    }
    m.techLevel = base.sk.techLevel;
    m.startingCredits = base.sk.startingCredits;
    m.unitCount = base.sk.unitCount;
    m.worms = base.sk.worms;
    m.difficulty = base.sk.difficulty;
    m.crates = base.sk.crates;
    m.rules = lobbyRulesOf(host);
    m.gameSpeed = host.gameSpeed;
    return m;
}

}  // namespace d2k::platform
