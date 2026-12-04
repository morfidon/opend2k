#include "render/soft_shroud.hpp"

#include "game/world.hpp"
#include "render/map_renderer.hpp"
#include "render/shroud_haze.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace d2k::render {

namespace {

// Reveal dissolve: snap everything during the first game ticks (the initial reveal: a skirmish
// reveals its units over the first 8 ticks) and after a jump of the game clock (a load).
constexpr std::uint32_t kStartTicks = 12, kJumpTicks = 200;

// Debug / comparison overrides: D2K_SHROUD_EDGE=<tiles> (the edge's width), D2K_SHROUD_SMOOTH=<px>,
// D2K_SHROUD_GAIN=<x> (the unit light's strength), D2K_SHROUD_CHAIN=0 (no chained linear fades).
ShroudField::Tuning tuning() {
    ShroudField::Tuning t;
    auto num = [](const char* name, float& v) {
        if (const char* e = std::getenv(name); e && *e) v = float(std::atof(e));
    };
    num("D2K_SHROUD_EDGE", t.edgeTiles);
    num("D2K_SHROUD_SMOOTH", t.smoothPx);
    num("D2K_SHROUD_GAIN", t.unitGain);
    num("D2K_SHROUD_TARGET", t.unitTarget);
    num("D2K_SHROUD_OUTER", t.unitOuter);
    if (const char* e = std::getenv("D2K_SHROUD_CHAIN"); e && e[0] == '0') t.chain = false;
    return t;
}

}  // namespace

SoftShroud::SoftShroud(SDL_Renderer* r) : r_(r) {}

SoftShroud::~SoftShroud() {
    if (tex_) SDL_DestroyTexture(tex_);
}

// The light sources (render/soft_shroud.hpp). Called inside the map draw, so the units stand
// at their drawn positions.
void SoftShroud::collectSources(const game::World& w) {
    sources_.clear();
    if (!lightOn_) return;
    const auto& sides = w.sides();
    const int me = w.viewSide() & 7;
    for (int s = 0; s < int(sides.size()); ++s) {
        if (w.diplomacy(s, me) != 0) continue;
        const auto& sd = sides[std::size_t(s)];
        const std::uint32_t base = std::uint32_t(std::size_t(s) * pool_);
        for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
            const game::Unit& u = sd.units[std::size_t(i)];
            if ((u.flags & (game::unit_flags::kExcluded | game::unit_flags::kNotDrawn)) || w.unitTemplate(u).sightRadius == 0) continue;
            const float x = float(double(u.posX) / 65536.0), y = float(double(u.posY) / 65536.0);
            sources_.push_back({base + std::uint32_t(i), x, y, x, y});
        }
        if (s != me) continue;
        for (int i = sd.firstBuilding; i != -1; i = sd.nextObject(i)) {
            const game::Building& b = sd.buildings[std::size_t(i)];
            const auto& t = w.buildingTemplate(b);
            sources_.push_back({base + std::uint32_t(i), float(b.tileX * 32), float(b.tileY * 32), float(b.tileX * 32 + t.artWidth),
                                float(b.tileY * 32 + t.artHeight)});
        }
    }
}

void SoftShroud::sync(const game::World& w) {
    const int cw = w.width(), ch = w.height();
    const auto& sides = w.sides();
    std::size_t pool = 0;
    for (const auto& sd : sides) pool = std::max({pool, sd.units.size(), sd.buildings.size()});
    bool snap = false;
    if (&w != world_ || cw != cw_ || ch != ch_ || pool != pool_ || !tex_) {
        world_ = &w;
        cw_ = cw;
        ch_ = ch;
        pool_ = pool;
        if (tex_) SDL_DestroyTexture(tex_);
        tex_ = nullptr;
        if (cw <= 0 || ch <= 0) return;
        const char* e = std::getenv("D2K_SHROUD_UNIT_LIGHT");
        lightOn_ = !(e && e[0] == '0');
        field_.reset(cw, ch, pool * sides.size(), tuning());
        tex_ = SDL_CreateTexture(r_, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, field_.width(), field_.height());
        if (!tex_) return;
        SDL_SetTextureBlendMode(tex_, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(tex_, SDL_SCALEMODE_LINEAR);
        bytes_.assign(std::size_t(cw) * std::size_t(ch), 0);
        pendingDt_ = 0;
        lastTicks_ = w.gameTicks();
        snap = true;
    }
    // Snap big or unnatural changes (see kStartTicks / kJumpTicks; ShroudField::kSnapCells).
    const std::uint32_t ticks = w.gameTicks();
    const bool fresh = snap;
    snap = snap || ticks < kStartTicks || ticks < lastTicks_ || ticks - lastTicks_ > kJumpTicks;
    const bool refreshBytes = fresh || ticks != lastTicks_ || bytesViewer_ != w.viewSide();
    if (refreshBytes) {
        bytesViewer_ = w.viewSide();
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x) bytes_[std::size_t(y) * std::size_t(cw) + std::size_t(x)] = w.cell(x, y).shroud;
    }
    const bool refreshFog = fresh || ticks != lastTicks_ || fogViewer_ != w.viewSide();
    collectSources(w);
    lastTicks_ = ticks;
    const float dt = pendingDt_;
    pendingDt_ = 0;
    field_.update(bytes_.data(), sources_, dt, fade_, snap);
    const int tw = field_.width();
    const std::uint32_t* px = field_.pixels().data();
    if (w.dynamicFog()) {
        if (!refreshFog && field_.dirty().empty()) return;
        const bool full = fresh || fogViewer_ < 0;
        fogViewer_ = w.viewSide();
        fogPixels_.resize(field_.pixels().size());
        fogSight_.resize(bytes_.size());
        fogSpans_.assign(ch, full ? std::pair{0, cw} : std::pair{cw, 0});
        for (const auto& d : field_.dirty()) {
            for (int y = d.y0 / kTexelsPerCell; y * kTexelsPerCell < d.y1; ++y) {
                auto& [left, right] = fogSpans_[y];
                left = std::min(left, d.x0 / kTexelsPerCell);
                right = std::max(right, (d.x1 + kTexelsPerCell - 1) / kTexelsPerCell);
            }
        }
        for (int y = 0; y < ch; ++y) {
            auto& [left, right] = fogSpans_[y];
            auto* sight = fogSight_.data() + y * cw;
            if (refreshFog || full) {
                for (int x = 0; x < cw; ++x) {
                    const bool outside = w.outsideSight(x, y);
                    if (sight[x] != outside) {
                        sight[x] = outside;
                        left = std::min(left, x);
                        right = std::max(right, x + 1);
                    }
                }
            }
            for (int j = 0; j < kTexelsPerCell; ++j) {
                const auto row = std::size_t(y * kTexelsPerCell + j) * tw;
                for (int x = left; x < right; ++x) {
                    const auto floor = sight[x] ? 0x80000000u : 0u;
                    const auto offset = row + x * kTexelsPerCell;
                    for (int i = 0; i < kTexelsPerCell; ++i)
                        fogPixels_[offset + i] = std::max(px[offset + i], floor);
                }
            }
        }
        for (int y = 0; y < ch;) {
            const int first = y++;
            while (y < ch && fogSpans_[y] == fogSpans_[first]) ++y;
            const auto [left, right] = fogSpans_[first];
            if (left >= right) continue;
            const SDL_Rect rect{left * kTexelsPerCell, first * kTexelsPerCell,
                                (right - left) * kTexelsPerCell, (y - first) * kTexelsPerCell};
            SDL_UpdateTexture(tex_, &rect, fogPixels_.data() + rect.y * tw + rect.x, tw * 4);
        }
    } else if (fresh || fogViewer_ >= 0) {  // a new texture or a switch back to ordinary shroud
        fogViewer_ = -1;
        SDL_UpdateTexture(tex_, nullptr, px, tw * 4);
    } else {
        for (const ShroudField::Rect& d : field_.dirty()) {
            const SDL_Rect rect{d.x0, d.y0, d.x1 - d.x0, d.y1 - d.y0};
            SDL_UpdateTexture(tex_, &rect, px + std::size_t(d.y0) * std::size_t(tw) + std::size_t(d.x0), tw * 4);
        }
    }
    // D2K_SHROUD_DUMP=<file.pgm>: the mask (255 = black) as it is now, rewritten every 60 frames.
    if (static const char* dump = std::getenv("D2K_SHROUD_DUMP"); dump && *dump) {
        static int frame = 0;
        if (frame++ % 60 == 59)
            if (std::FILE* f = std::fopen(dump, "wb")) {
                std::fprintf(f, "P5\n%d %d\n255\n", tw, field_.height());
                for (std::size_t i = 0; i < field_.pixels().size(); ++i) std::fputc(int(px[i] >> 24), f);
                std::fclose(f);
            }
    }
}

bool SoftShroud::anyDark(float x0, float y0, float x1, float y1) const {
    const int tw = cw_ * kTexelsPerCell, th = ch_ * kTexelsPerCell;
    const auto& px = world_ && world_->dynamicFog() ? fogPixels_ : field_.pixels();
    if (!tex_ || tw <= 0 || th <= 0 || px.size() != std::size_t(tw) * std::size_t(th)) return true;
    // (one texel more on every side: the mask is stretched with linear filtering)
    const float k = 1.0f / ShroudField::kTexelPx;
    const int i0 = std::max(0, int(std::floor(x0 * k)) - 1), i1 = std::min(tw - 1, int(std::floor(x1 * k)) + 1);
    const int j0 = std::max(0, int(std::floor(y0 * k)) - 1), j1 = std::min(th - 1, int(std::floor(y1 * k)) + 1);
    for (int j = j0; j <= j1; ++j) {
        const std::uint32_t* row = px.data() + std::size_t(j) * std::size_t(tw);
        for (int i = i0; i <= i1; ++i)
            if (row[i] >> 24) return true;
    }
    return false;
}

bool SoftShroud::draw(const game::World& w, const Camera& cam, int viewW, int viewH, ShroudHaze2D* haze, const HazeLook* look) {
    sync(w);
    if (!tex_) return false;
    // The same origin snapping as the terrain (MapRenderer::drawTerrain), so the mask cannot
    // drift against the tiles at any zoom or fractional camera position.
    const double z = cam.zoom;
    const double ox = std::round(cam.x * z), oy = std::round(cam.y * z);
    const SDL_FRect dst{float(-ox), float(-oy), float(std::round(cw_ * 32 * z)), float(std::round(ch_ * 32 * z))};
    if (haze && look && haze->draw(tex_, dst, SDL_FRect{0, 0, float(viewW), float(viewH)}, *look)) return true;
    SDL_RenderTexture(r_, tex_, nullptr, &dst);
    return false;
}

}  // namespace d2k::render
