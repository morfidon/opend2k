#pragma once
// Alert history (not original, presentation only): the last few mentat alerts that name a place
// (base under attack, harvester under attack, building lost, worm), newest first. The battlefield
// HUD lists them and a click moves the camera there. Repeats of one alert near one place (the
// model reports "under attack" on every hit, 300-tick speech guard aside) refresh the entry
// instead of filling the list.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace d2k::render {

struct AlertLog {
    enum class Kind : std::uint8_t { BaseAttack, HarvesterAttack, BuildingLost, Worm };
    struct Entry {
        Kind kind = Kind::BaseAttack;
        int x = 0, y = 0;            // world pixels
        std::uint64_t firstMs = 0;   // when it was first reported
        std::uint64_t lastMs = 0;    // the latest repeat
        int count = 1;               // repeats merged into it
    };
    static constexpr int kMax = 5;
    static constexpr int kMergeRadius = 6 * 32;       // px: one fight
    static constexpr std::uint64_t kMergeMs = 15000;  // a repeat within this refreshes the entry
    static constexpr std::uint64_t kShowMs = 30000;   // listed this long after the last repeat

    std::array<Entry, kMax> e{};
    int n = 0;

    // The kind of a mentat speech name, or false for speech that is not an alert.
    static bool kindOf(std::string_view name, Kind& k) {
        if (name == "UNDERATTACK") k = Kind::BaseAttack;
        else if (name == "HARVATTACK") k = Kind::HarvesterAttack;
        else if (name == "BUILDINGLOST") k = Kind::BuildingLost;
        else if (name == "WORMSIGN" || name == "WORMATTACK") k = Kind::Worm;
        else return false;
        return true;
    }

    void add(Kind kind, int x, int y, std::uint64_t nowMs) {
        for (int i = 0; i < n; ++i) {
            Entry& o = e[std::size_t(i)];
            if (o.kind != kind || nowMs - o.lastMs > kMergeMs) continue;
            if (std::abs(o.x - x) > kMergeRadius || std::abs(o.y - y) > kMergeRadius) continue;
            o.lastMs = nowMs;
            o.x = x;
            o.y = y;
            ++o.count;
            // the refreshed entry moves to the front
            std::rotate(e.begin(), e.begin() + i, e.begin() + i + 1);
            return;
        }
        if (n < kMax) ++n;
        std::move_backward(e.begin(), e.begin() + (n - 1), e.begin() + n);
        e[0] = Entry{kind, x, y, nowMs, nowMs, 1};
    }
    // Drops entries older than kShowMs (call once per frame).
    void expire(std::uint64_t nowMs) {
        while (n > 0 && nowMs - e[std::size_t(n - 1)].lastMs > kShowMs) --n;
    }
    // 1 while fresh, fading to 0 over the last 5 s of kShowMs.
    static float alpha(const Entry& o, std::uint64_t nowMs) {
        const std::uint64_t age = nowMs - o.lastMs;
        if (age >= kShowMs) return 0.0f;
        return std::clamp(float(kShowMs - age) / 5000.0f, 0.0f, 1.0f);
    }
    void clear() { n = 0; }
};

}  // namespace d2k::render
