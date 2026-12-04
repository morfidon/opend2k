// Veterancy (NOT ORIGINAL; a game rule: the multiplayer lobby's "Veterancy", single player Options ->
// Veterancy (new games)). A ground unit that destroys enemy units or buildings gains ranks:
//   rank 1 at kVetKills[0] kills, rank 2 at kVetKills[1], rank 3 (elite) at kVetKills[2];
// each rank adds kVetPercent % to the damage its weapons deal and takes kVetPercent % off the damage
// it receives; an elite unit also repairs itself slowly, up to half its hit points.
// Integer arithmetic on the original's damage values, no RNG calls, records only for units that
// scored a kill (World::vets_, saved in the QOL tail from v15), so with the rule off nothing here
// runs and games are unchanged. The frontend draws chevrons and a promotion flash (PromotionEvent,
// render only).

#include "game/world.hpp"

#include <algorithm>

namespace d2k::game {

bool World::veterancyOn() const { return mp_.active ? (mp_.rules & mp_rules::kVeterancy) != 0 : veterancy_; }

const VetRecord* World::vetRecord(int side, int unitIndex) const {
    if (vets_.empty()) return nullptr;
    for (const VetRecord& v : vets_)
        if (v.side == side && v.unit == unitIndex) return &v;
    return nullptr;
}

int World::vetRank(int side, int unitIndex) const {
    const VetRecord* v = vetRecord(side, unitIndex);
    if (!v || side < 0 || side >= kMaxSides) return 0;
    const Side& S = sides_[side];
    if (unitIndex < 0 || unitIndex >= static_cast<int>(S.links.size()) || S.links[unitIndex].kind != SlotKind::Unit) return 0;
    const Unit& u = S.units[unitIndex];
    return u.alive && u.type == v->type ? v->rank : 0;
}

// A kill by `side`'s object `firer` (a bullet's firer slot): counts when that slot is a live ground unit.
void World::vetCreditKill(int side, int firer) {
    if (!veterancyOn() || side < 0 || side >= kMaxSides || firer == kNoIndex) return;
    Side& S = sides_[side];
    if (firer < 0 || firer >= static_cast<int>(S.links.size()) || S.links[firer].kind != SlotKind::Unit) return;
    const Unit& u = S.units[firer];
    if (!u.alive || u.state == UnitState::Dead) return;
    const auto& t = unitTemplate(u);
    if (t.specialBehavior == behaviour::kSandworm || (u.flags & unit_flags::kFlying)) return;
    auto it = std::find_if(vets_.begin(), vets_.end(), [&](const VetRecord& v) { return v.side == side && v.unit == firer; });
    if (it != vets_.end() && it->type != u.type) {  // (a reused slot)
        vets_.erase(it);
        it = vets_.end();
    }
    if (it == vets_.end()) {
        vets_.push_back({side, firer, u.type, 0, 0});
        it = vets_.end() - 1;
    }
    ++it->kills;
    int rank = 0;
    while (rank < 3 && it->kills >= kVetKills[rank]) ++rank;
    if (rank > it->rank) {
        it->rank = rank;
        promotions_.push_back({gameTicks_, side, firer, rank, u.posX / 65536, u.posY / 65536});  // (render only)
    }
}

// Damage scaled by the firer's and the victim's ranks (percent steps; firer -1 / victim -1 = none).
std::uint32_t World::vetScaleDamage(std::uint32_t dmg, int firerRank, int victimRank) const {
    if (firerRank <= 0 && victimRank <= 0) return dmg;
    std::uint64_t d = dmg;
    if (firerRank > 0) d = d * static_cast<std::uint64_t>(100 + kVetPercent * firerRank) / 100;
    if (victimRank > 0) d = d * static_cast<std::uint64_t>(100 - kVetPercent * victimRank) / 100;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(d, 0x7fffffff));
}

// Once per tick with the rule on: drop records of freed / replaced units, let elite units repair.
void World::updateVeterans() {
    std::erase_if(vets_, [&](const VetRecord& v) {
        const Unit* u = unit(v.side, v.unit);
        return !u || !u->alive || u->state == UnitState::Dead || u->type != v.type;
    });
    if (gameTicks_ % kVetRepairTicks != 0) return;
    for (const VetRecord& v : vets_) {
        if (v.rank < 3) continue;
        Unit* u = unit(v.side, v.unit);
        const std::int32_t hp = static_cast<std::int32_t>(unitTemplate(*u).hitPoints);
        if (u->health >= hp / 2) continue;
        u->health = std::min(hp / 2, u->health + std::max(1, hp / 100));
    }
}

}  // namespace d2k::game
