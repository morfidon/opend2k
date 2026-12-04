#pragma once
// Enhanced "Soft" shroud (docs/enhanced-graphics.md): instead of the original's 32x32 edge pieces,
// a darkness mask built from World shroud bytes and drawn over the map stretched with linear
// filtering (3D: sampled by the terrain / sprite / model shaders). Render only: reads
// Cell::shroud, never writes it.
//
// The mask itself - the analytic soft edge (distance to the nearest fully shrouded cell), the
// reveal dissolve, the unit light, the incremental updates and the rule that nothing hidden is
// revealed - is render/shroud_field.hpp (pure, tested by game_test). This class owns the
// texture: it feeds the field the cells' shroud bytes and the light sources each frame and
// uploads the texel rects that changed.
//
// Light sources: the units whose sight reveals for the player (his own and allied sides',
// with a sight radius, on the ground) at their drawn positions - the tick-interpolated ones
// the map draw uses (render/motion.hpp), with sub-pixel precision - and the player's own
// buildings (their art box). D2K_SHROUD_UNIT_LIGHT=0 turns them off (comparisons).
//
// Big changes are shown at once (no dissolve): the first build, a load / restart, the first
// ticks of a battle, more than ShroudField::kSnapCells cells at once, fade off.

#include "render/shroud_field.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

struct SDL_Renderer;
struct SDL_Texture;

namespace d2k::game {
class World;
}

namespace d2k::render {

struct Camera;
class ShroudHaze2D;
struct HazeLook;

class SoftShroud {
public:
    explicit SoftShroud(SDL_Renderer* r);
    ~SoftShroud();
    SoftShroud(const SoftShroud&) = delete;
    SoftShroud& operator=(const SoftShroud&) = delete;

    // Draws the mask over the map view (same origin rounding as the terrain). haze + look: as the Sandstorm
    // shroud's dust haze (render/shroud_haze.hpp; black when neither its shader nor its texture twin is available).
    // True: drawn as the haze (with look->map[2] it then fills the whole view, also beyond the map).
    bool draw(const game::World& w, const Camera& cam, int viewW, int viewH, ShroudHaze2D* haze = nullptr,
              const HazeLook* look = nullptr);
    // The mask itself, brought up to date (3D mode: sampled by the terrain / sprite shaders;
    // kTexelsPerCell texels per cell, alpha = darkness). nullptr if it could not be created.
    SDL_Texture* mask(const game::World& w) {
        sync(w);
        return tex_;
    }

    // Once per frame before draw() / mask(): the frame's real time (s) and whether changes
    // dissolve (Shroud = Soft) or appear at once.
    void setFrame(float dt, bool fade) {
        pendingDt_ += dt;
        fade_ = fade;
    }

    // The darkness (0..1) the mask shows at map pixel (x, y) as of the last mask() / draw() (1 outside
    // the map; render/shroud_field.hpp darknessAt).
    float darknessAt(float x, float y) const { return tex_ ? field_.darknessAt(x, y) : 1.0f; }
    // 3D: how much of a flyer (and its lamps) is shown at map pixel (x, y), its ground point: 0 where the
    // mask is black (over every fully shrouded cell, where the flyer is hidden anyway), 1 once the ground
    // there is a third lit - so it fades in / out at the edge of the shroud instead of popping at the cell.
    float flyerFade(float x, float y) const {
        const float k = std::clamp((1.0f - darknessAt(x, y)) / 0.35f, 0.0f, 1.0f);
        const float f = k * k * (3 - 2 * k);
        return f < 0.004f ? 0.0f : f > 0.996f ? 1.0f : f;
    }

    // 3D (storm-v5, edgefix): the same for a flyer BEYOND the map's edge while the Sandstorm covers the world there: the
    // storm's density d at its ground point - the edge's darkness at the nearest map point over the distant storm's ramp
    // (smoothstep 16 .. 224 px from the edge, haze_msl.hpp hazeBeyond) - fades it only where the storm is high:
    // d 0.45 .. 0.95 (about 3.5 .. 6.2 cells out over a revealed edge), so a craft flies on over the terrain 3D shows
    // beyond the map, enters the storm and goes INSIDE it. (The simulation removes delivery craft 4 cells out; the
    // renderer's FlyerGhosts carry them on until this has faded them.) 1 on the map's side of the edge.
    float flyerFadeBeyond(float x, float y, float mapW, float mapH) const {
        const float ox = std::max({-x, x - mapW, 0.0f}), oy = std::max({-y, y - mapH, 0.0f});
        const float o = std::sqrt(ox * ox + oy * oy);
        if (o <= 0.0f) return flyerFade(x, y);
        const float t = std::clamp((o - 16.0f) / 208.0f, 0.0f, 1.0f), ramp = t * t * (3 - 2 * t);
        const float edge = darknessAt(std::clamp(x, 0.0f, mapW), std::clamp(y, 0.0f, mapH));
        const float d = 1.0f - (1.0f - edge) * (1.0f - ramp);
        const float k = std::clamp((d - 0.45f) / 0.50f, 0.0f, 1.0f);
        return 1.0f - k * k * (3 - 2 * k);
    }

    // Whether the mask shows any darkness within the map-pixel rect (x0, y0) .. (x1, y1) as of the last mask() /
    // draw() - true without a mask. (3D: the Sandstorm pass is left out while there is none near the view.)
    bool anyDark(float x0, float y0, float x1, float y1) const;
    // Whether the last mask() snapped (no dissolve: the first ticks, a load, a big reveal) - the 3D sand smoke's eased
    // mask snaps with it.
    bool snapped() const { return field_.snapped(); }

    static constexpr int kTexelsPerCell = ShroudField::kTexelsPerCell;

private:
    void sync(const game::World& w);
    void collectSources(const game::World& w);

    SDL_Renderer* r_;
    SDL_Texture* tex_ = nullptr;
    const game::World* world_ = nullptr;
    int cw_ = 0, ch_ = 0;  // map size in cells
    ShroudField field_;
    std::vector<std::uint8_t> bytes_;  // this frame's shroud bytes
    std::vector<ShroudField::Source> sources_;
    std::size_t pool_ = 0;
    bool lightOn_ = true;
    bool fade_ = false;
    float pendingDt_ = 0;
    std::vector<std::uint32_t> fogPixels_;
    std::vector<std::uint8_t> fogSight_;
    std::vector<std::pair<int, int>> fogSpans_;  // dirty cell interval per row
    int fogViewer_ = -1;
    int bytesViewer_ = -1;
    std::uint32_t lastTicks_ = 0;
};

}  // namespace d2k::render
