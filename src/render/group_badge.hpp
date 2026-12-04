#pragma once
// Enhanced / 3D (not original): an own unit's control-group number (Unit::groupId 1..10, key 0 =
// group 10 shown as "0") as a small dark badge with a light digit in the UI font, drawn left of the
// unit's health bar (Settings::groupNumbers; MapRenderer::drawHealthBars, Renderer3D::drawOverlays).

#include "render/ttf_font.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

namespace d2k::render {

// right / midY: the badge's right edge and vertical centre in screen pixels; z: the overlay scale
// (1, 1.5 or 2 - the health bars' sqrt(zoom) step); flash: 0..1 brief pop when assigned / selected.
inline void drawGroupBadge(SDL_Renderer* r, TtfFont* font, int group, float right, float midY, float z, float flash = 0.0f) {
    if (!font || group < 1 || group > 10) return;
    const char digit[2] = {char('0' + group % 10), 0};
    const float f = std::clamp(flash, 0.0f, 1.0f);
    const float px = std::round(11 * z);
    const float tw = font->width(digit, px);
    const float pad = f > 0.0f ? std::round(f * 2.2f * z) : 0.0f;
    const float h = std::round(px + 1) + 2 * pad, w = std::round(std::max(std::round(px + 1) * 0.8f, tw + 4 * z)) + 2 * pad;
    const SDL_FRect box{std::round(right - w + pad), std::round(midY - h / 2), w, h};
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, Uint8(std::min(255, int(115 * f))), Uint8(std::min(255, int(85 * f))), Uint8(std::min(255, int(20 * f))),
                           Uint8(std::min(255, int(175 + 65 * f))));
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, 255, Uint8(std::min(255, int(255 - 18 * f))), Uint8(std::min(255, int(255 - 85 * f))),
                           Uint8(std::min(255, int(90 + 165 * f))));
    SDL_RenderRect(r, &box);
    if (f > 0.01f) {
        const float expand = (1.0f - f) * 5.0f * z;
        const SDL_FRect halo{box.x - expand, box.y - expand, box.w + 2.0f * expand, box.h + 2.0f * expand};
        SDL_SetRenderDrawColor(r, 255, 224, 120, Uint8(std::clamp(int(f * 230.0f), 0, 230)));
        SDL_RenderRect(r, &halo);
    }
    font->draw(digit, std::round(box.x + (w - tw) / 2), box.y + std::round((h - font->lineHeight(px)) / 2), px,
               f > 0.0f ? Colour{255, 250, 220, 255} : Colour{255, 236, 170, 255});
}

}  // namespace d2k::render
