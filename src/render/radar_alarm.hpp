#pragma once

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>

namespace d2k::render {

// A single local contact. Its location stays available after the visual pulse ends.
struct RadarAlarm {
    int x = -1, y = -1;  // world pixels
    Uint64 lastHit = 0;

    void draw(SDL_Renderer* renderer, SDL_FRect map, int tilesWide, int tilesHigh) const {
        if (x < 0 || tilesWide <= 0 || tilesHigh <= 0 || map.w < 1 || map.h < 1) return;
        const Uint64 now = SDL_GetTicks();
        if (now - lastHit >= 4000) return;
        const float cx = map.x + map.w * x / (32.f * tilesWide);
        const float cy = map.y + map.h * y / (32.f * tilesHigh);
        // Keep pulsing under sustained fire, even when hits arrive every tick.
        const float radius = (2.5f + 4.f * float(now % 800) / 800.f) * std::max(1.f, map.w / tilesWide);
        SDL_FPoint ring[25];
        for (int i = 0; i <= 24; ++i) {
            const float a = i * 6.2831853f / 24;
            ring[i] = {std::clamp(cx + radius * std::cos(a), map.x, map.x + map.w - 1),
                       std::clamp(cy + radius * std::sin(a), map.y, map.y + map.h - 1)};
        }
        SDL_SetRenderDrawColor(renderer, 255, 88, 52, 255);
        SDL_RenderLines(renderer, ring, 25);
    }
};

}  // namespace d2k::render
