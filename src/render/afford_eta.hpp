#pragma once
// "Can't afford yet" estimate (not original, presentation only). Production pays as it goes
// (World::productionStep deducts a little every tick and stalls while the side cannot pay), so a
// build whose remaining cost exceeds the credits will stall part-way. The sidebar shows how much
// is missing and, from the recent income rate (the credits HUD's 30-second window), roughly how
// long until it is covered.

namespace d2k::render {

struct AffordEta {
    int shortfall = 0;  // credits missing to finish (0 = affordable now)
    int seconds = -1;   // until the income covers it; -1 = no income
};

inline AffordEta affordEta(int remainingCost, int credits, int incomePerMin) {
    AffordEta r;
    if (remainingCost <= 0 || credits >= remainingCost) return r;
    r.shortfall = remainingCost - (credits > 0 ? credits : 0);
    if (incomePerMin > 0) r.seconds = int(((long long)r.shortfall * 60 + incomePerMin - 1) / incomePerMin);  // round up
    return r;
}

}  // namespace d2k::render
