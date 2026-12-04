#pragma once
// Delayed damage trail for Enhanced / 3D health bars (render-only; never touches simulation state).
// When a unit or building loses HP, a bright warm trail holds briefly (~140 ms) then catches up
// smoothly to the actual health fraction so incoming burst damage is immediately readable.

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace d2k::render {

class HealthTrailCache {
public:
    static std::uint64_t unitKey(int side, int index, std::uint32_t bornTick) {
        return (std::uint64_t(side & 0xFF) << 56) | (std::uint64_t(index & 0xFFFF) << 32) | std::uint64_t(bornTick);
    }

    static std::uint64_t buildingKey(int side, int index, int tileX, int tileY, int type) {
        return (std::uint64_t(1) << 63) | (std::uint64_t(side & 0x7F) << 56) | (std::uint64_t(index & 0xFFFF) << 40) |
               (std::uint64_t(type & 0xFF) << 32) | (std::uint64_t(tileX & 0xFFFF) << 16) | std::uint64_t(tileY & 0xFFFF);
    }

    void beginFrame(Uint64 nowMs) {
        dt_ = lastMs_ == 0 ? 0.0f : std::clamp(float(nowMs >= lastMs_ ? nowMs - lastMs_ : 0) * 0.001f, 0.0f, 0.05f);
        nowMs_ = nowMs;
        lastMs_ = nowMs;
        ++frame_;
        if ((frame_ & 63u) == 0u && entries_.size() > 64) {
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (frame_ - it->second.lastSeenFrame > 90u) it = entries_.erase(it);
                else ++it;
            }
        }
    }

    float trailFor(std::uint64_t key, float frac) {
        frac = std::clamp(frac, 0.0f, 1.0f);
        auto [it, inserted] = entries_.emplace(key, Entry{frac, 0, frame_});
        Entry& e = it->second;
        const bool staleGap = !inserted && (frame_ - e.lastSeenFrame > 2u);
        e.lastSeenFrame = frame_;
        if (inserted || staleGap) {
            e.shownFrac = frac;
            e.holdUntilMs = 0;
            return frac;
        }

        if (frac >= e.shownFrac) {
            e.shownFrac = frac;
            e.holdUntilMs = 0;
            return frac;
        }
        if (e.holdUntilMs == 0) {
            e.holdUntilMs = nowMs_ + 140;
        } else if (nowMs_ >= e.holdUntilMs && dt_ > 0.0f) {
            const float diff = e.shownFrac - frac;
            const float step = std::max(diff * (1.0f - std::exp(-dt_ / 0.14f)), 0.75f * dt_);
            e.shownFrac = std::max(frac, e.shownFrac - step);
            if (e.shownFrac <= frac + 0.002f) {
                e.shownFrac = frac;
                e.holdUntilMs = 0;
            }
        }
        return std::max(frac, e.shownFrac);
    }

private:
    struct Entry {
        float shownFrac = 1.0f;
        Uint64 holdUntilMs = 0;
        std::uint32_t lastSeenFrame = 0;
    };
    std::unordered_map<std::uint64_t, Entry> entries_;
    Uint64 nowMs_ = 0;
    Uint64 lastMs_ = 0;
    float dt_ = 0.0f;
    std::uint32_t frame_ = 0;
};

inline void drawHealthBarWithTrail(SDL_Renderer* r, float x, float y, float bw, float bh, float frac, float trailFrac,
                                   bool criticalPulse = false) {
    const SDL_FRect back{x, y, bw, bh};
    SDL_SetRenderDrawColor(r, 0, 0, 0, 180);
    SDL_RenderFillRect(r, &back);
    if (trailFrac > frac + 0.005f) {
        const SDL_FRect trail{x, y, std::round(bw * std::clamp(trailFrac, 0.0f, 1.0f)), bh};
        SDL_SetRenderDrawColor(r, 255, 190, 175, 225);
        SDL_RenderFillRect(r, &trail);
    }
    const bool crit = criticalPulse && frac > 0.0f && frac <= 0.25f;
    const float p = crit ? (0.5f + 0.5f * std::sin(float(SDL_GetTicks()) * 0.014f)) : 0.0f;
    if (frac > 0.5f) SDL_SetRenderDrawColor(r, 40, 220, 60, 255);
    else if (frac > 0.25f) SDL_SetRenderDrawColor(r, 240, 200, 40, 255);
    else if (crit) SDL_SetRenderDrawColor(r, 255, Uint8(45 + 65 * p), Uint8(35 + 45 * p), 255);
    else SDL_SetRenderDrawColor(r, 230, 40, 30, 255);
    const SDL_FRect fill{x, y, std::round(bw * std::clamp(frac, 0.0f, 1.0f)), bh};
    SDL_RenderFillRect(r, &fill);
    if (crit) {
        const SDL_FRect rim{x - 1.0f, y - 1.0f, bw + 2.0f, bh + 2.0f};
        SDL_SetRenderDrawColor(r, 255, 72, 52, Uint8(110 + 140 * p));
        SDL_RenderRect(r, &rim);
    }
}

}  // namespace d2k::render
