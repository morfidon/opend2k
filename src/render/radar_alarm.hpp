#pragma once

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>

namespace d2k::render {

// A single local contact. Its location stays available after the visual pulse ends.
struct RadarAlarm {
    enum class Kind { Attack, Worm, Special };

    int x = -1, y = -1;  // world pixels
    Uint64 lastHit = 0;
    Kind kind = Kind::Attack;

    void draw(SDL_Renderer* renderer, SDL_FRect map, int tilesWide, int tilesHigh) const {
        if (x < 0 || tilesWide <= 0 || tilesHigh <= 0 || map.w < 1 || map.h < 1) return;
        const Uint64 now = SDL_GetTicks();
        if (now < lastHit || now - lastHit >= 4000) return;
        const float cx = map.x + map.w * x / (32.f * tilesWide);
        const float cy = map.y + map.h * y / (32.f * tilesHigh);
        const float tileScale = std::max(1.f, map.w / tilesWide);
        const float ageFade = std::clamp(1.f - float(now - lastHit) / 4000.f, 0.25f, 1.f);

        Uint8 cr = 255, cg = 88, cb = 52;
        if (kind == Kind::Worm) { cr = 255; cg = 176; cb = 52; }
        else if (kind == Kind::Special) { cr = 255; cg = 228; cb = 84; }

        SDL_BlendMode prevBlend = SDL_BLENDMODE_NONE;
        SDL_GetRenderDrawBlendMode(renderer, &prevBlend);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

        // Two staggered expanding radar waves with smooth fade-out.
        for (int w = 0; w < 2; ++w) {
            const float phase = float((now + Uint64(w) * 450) % 900) / 900.f;
            const float eased = 1.f - (1.f - phase) * (1.f - phase);
            const float radius = (2.f + 7.5f * eased) * tileScale;
            const Uint8 alpha = Uint8(std::clamp(int((1.f - phase) * ageFade * 245.f), 0, 245));
            if (alpha == 0) continue;
            SDL_FPoint ring[25];
            for (int i = 0; i <= 24; ++i) {
                const float a = i * 6.2831853f / 24;
                ring[i] = {std::clamp(cx + radius * std::cos(a), map.x, map.x + map.w - 1),
                           std::clamp(cy + radius * std::sin(a), map.y, map.y + map.h - 1)};
            }
            SDL_SetRenderDrawColor(renderer, cr, cg, cb, alpha);
            SDL_RenderLines(renderer, ring, 25);
        }

        // Crisp center crosshair so the exact ping point stays readable.
        const float arm = std::max(2.f, 1.8f * tileScale);
        SDL_SetRenderDrawColor(renderer, 255, 245, 220, Uint8(std::clamp(int(ageFade * 235.f), 0, 235)));
        SDL_RenderLine(renderer, std::clamp(cx - arm, map.x, map.x + map.w - 1), cy,
                       std::clamp(cx + arm, map.x, map.x + map.w - 1), cy);
        SDL_RenderLine(renderer, cx, std::clamp(cy - arm, map.y, map.y + map.h - 1),
                       cx, std::clamp(cy + arm, map.y, map.y + map.h - 1));
        SDL_SetRenderDrawBlendMode(renderer, prevBlend);
    }
};

}  // namespace d2k::render
