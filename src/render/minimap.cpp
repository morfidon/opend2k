#include "render/minimap.hpp"
#include "render/side_colour.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

namespace d2k::render {

Minimap::Minimap(SDL_Renderer* r, const formats::R16File& tiles, const formats::HouseColours& colours)
    : r_(r), colours_(colours) {
    tileColour_.resize(tiles.frames.size(), 0xFF000000u);
    for (std::size_t i = 0; i < tiles.frames.size(); ++i) {
        const auto px = formats::decodeFrame(tiles, tiles.frames[i], false);
        if (px.empty()) continue;
        std::uint64_t r = 0, g = 0, b = 0;
        for (auto c : px) {
            r += c & 0xFF;
            g += (c >> 8) & 0xFF;
            b += (c >> 16) & 0xFF;
        }
        const auto n = px.size();
        tileColour_[i] = 0xFF000000u | std::uint32_t(b / n) << 16 | std::uint32_t(g / n) << 8 | std::uint32_t(r / n);
    }
}

Minimap::~Minimap() {
    if (tex_) SDL_DestroyTexture(tex_);
}

void Minimap::rebuild(const game::World& w, int side, bool blank) {
    if (!tex_ || w_ != w.width() || h_ != w.height()) {
        if (tex_) SDL_DestroyTexture(tex_);
        w_ = w.width();
        h_ = w.height();
        tex_ = SDL_CreateTexture(r_, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w_, h_);
        SDL_SetTextureScaleMode(tex_, SDL_SCALEMODE_NEAREST);
    }
    px_.resize(static_cast<std::size_t>(w_) * h_);
    auto& px = px_;
    if (blank) {  // Minimap without radar: Navigate - nothing revealed (the PS1 radar area without a radar)
        std::fill(px.begin(), px.end(), 0xFF000000u);
        SDL_UpdateTexture(tex_, nullptr, px.data(), w_ * 4);
        return;
    }
    for (int y = 0; y < h_; ++y)
        for (int x = 0; x < w_; ++x) {
            const int t = w.cell(x, y).tile & 0x0FFF;
            px[static_cast<std::size_t>(y) * w_ + x] =
                (w.cell(x, y).shroud & 0xF) == 1 ? 0xFF000000u
                : t < static_cast<int>(tileColour_.size()) ? tileColour_[t] : 0xFF000000u;
            auto& colour = px[std::size_t(y) * w_ + x];
            if (w.outsideSight(x, y)) colour = 0xFF000000u | ((colour & 0xFEFEFEu) >> 1);
        }
    // Buildings: every unshrouded cell the building's flags mark (the original's cell owner).
    for (int y = 0; y < h_; ++y)
        for (int x = 0; x < w_; ++x) {
            const auto& c = w.cell(x, y);
            if ((c.shroud & 0xF) == 1 || w.outsideSight(x, y) || !(c.flags & game::cell_flags::kBuilding)) continue;
            px[static_cast<std::size_t>(y) * w_ + x] = sideBaseColour(w, int(c.flags & game::cell_flags::kOwnerMask), colours_);
        }
    // Units (FUN_00426000): only where the whole shroud byte is 0 (not the low nibble: a "clear"
    // quirk cell keeping its variant hides them); enemy cloaked units hidden; flyers only ornithopters.
    const formats::Rgba worm = 0xFF000000u | (0xa5u << 16) | (0xb5u << 8) | 0xc6u;
    for (int s = 0; s < int(w.sides().size()); ++s) {
        const auto& sd = w.sides()[s];
        const formats::Rgba col = sideBaseColour(w, s, colours_);
        for (int i = sd.firstUnit; i != -1; i = sd.nextObject(i)) {
            const auto& u = sd.units[i];
            const int x = u.tileX(), y = u.tileY();
            if (!u.alive || x < 0 || y < 0 || x >= w_ || y >= h_ || w.cell(x, y).shroud != 0 || w.outsideSight(x, y)) continue;
            if (s != side && (u.flags & game::unit_flags::kCloaked)) continue;
            const int beh = w.unitTemplate(u).specialBehavior;
            if (beh == game::behaviour::kSandworm) px[static_cast<std::size_t>(y) * w_ + x] = worm;
            else if (!(u.flags & game::unit_flags::kFlying) || beh == game::behaviour::kOrnithopter)
                px[static_cast<std::size_t>(y) * w_ + x] = col;
        }
    }
    SDL_UpdateTexture(tex_, nullptr, px.data(), w_ * 4);
}

SDL_FRect Minimap::placement(const SDL_FRect& area) const {
    if (w_ <= 0 || h_ <= 0) return area;
    // Whole texels per tile when at least 1:1 fits (crisp), else the exact fit.
    float s = std::min(area.w / w_, area.h / h_);
    if (s >= 1.0f) s = std::floor(s);
    const float mw = w_ * s, mh = h_ * s;
    return SDL_FRect{std::round(area.x + (area.w - mw) / 2), std::round(area.y + (area.h - mh) / 2), mw, mh};
}

void Minimap::stepZoom(int dir) {
    if (dir > 0) zoomWant_ = std::min(zoomWant_ * 2.0f, 4.0f);
    else if (dir < 0) zoomWant_ = std::max(zoomWant_ * 0.5f, 1.0f);
}

void Minimap::draw(const SDL_FRect& area, const Camera& cam, int viewW, int viewH, float alpha, bool background,
                   const std::vector<SDL_FPoint>* footprint) {
    if (!tex_) return;
    const SDL_FRect fit = placement(area);
    shownArea_ = fit;
    // Zoom (not original): ease the shown factor (~150 ms), centre on the camera unless held.
    const unsigned long long now = SDL_GetTicks();
    const float dt = lastMs_ == 0 ? 1.0f : std::clamp(float(now - lastMs_) / 1000.0f, 0.0f, 0.1f);
    lastMs_ = now;
    zoomShown_ += (zoomWant_ - zoomShown_) * std::min(1.0f, dt * 14.0f);
    if (std::abs(zoomWant_ - zoomShown_) < 0.01f) zoomShown_ = zoomWant_;
    const float camCx = cam.x + viewW / (2.0f * cam.zoom), camCy = cam.y + viewH / (2.0f * cam.zoom);
    if (!hold_ || centreX_ < 0) {
        centreX_ = camCx;
        centreY_ = camCy;
    }
    SDL_FRect dst = fit;
    if (zoomShown_ > 1.0f) {
        dst.w = fit.w * zoomShown_;
        dst.h = fit.h * zoomShown_;
        const float k0 = dst.w / (w_ * 32.0f);
        dst.x = std::round(std::clamp(fit.x + fit.w / 2 - centreX_ * k0, fit.x + fit.w - dst.w, fit.x));
        dst.y = std::round(std::clamp(fit.y + fit.h / 2 - centreY_ * k0, fit.y + fit.h - dst.h, fit.y));
    }
    scale_ = dst.w / w_;
    const float mw = dst.w, mh = dst.h;
    dx_ = dst.x;
    dy_ = dst.y;
    struct Clip {  // the zoomed map is clipped to the fit rectangle
        SDL_Renderer* r;
        bool had;
        SDL_Rect old{};
        Clip(SDL_Renderer* rr, const SDL_FRect& f, bool on) : r(rr), had(SDL_RenderClipEnabled(rr)) {
            if (had) SDL_GetRenderClipRect(r, &old);
            if (!on) return;
            const SDL_Rect c{int(std::floor(f.x)), int(std::floor(f.y)), int(std::ceil(f.w)), int(std::ceil(f.h))};
            SDL_SetRenderClipRect(r, &c);
        }
        ~Clip() { SDL_SetRenderClipRect(r, had ? &old : nullptr); }
    } clip(r_, fit, zoomShown_ > 1.0f);

    if (background) {
        SDL_SetRenderDrawColor(r_, 0, 0, 0, Uint8(200 * alpha));
        SDL_RenderFillRect(r_, &area);
    }
    SDL_SetTextureScaleMode(tex_, scale_ == std::floor(scale_) ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_PIXELART);
    SDL_SetTextureAlphaModFloat(tex_, alpha);
    SDL_RenderTexture(r_, tex_, nullptr, &dst);
    SDL_SetTextureAlphaModFloat(tex_, 1.0f);

    // Camera rectangle (world pixels -> minimap pixels: /32 * scale).
    const float k = scale_ / 32.0f;
    SDL_SetRenderDrawColor(r_, 255, 255, 255, Uint8(230 * std::min(1.0f, alpha * 1.3f)));
    if (footprint) {  // 3D: the frustum's ground polygon (kept inside the map)
        if (footprint->size() < 2) return;
        std::vector<SDL_FPoint> pts;
        pts.reserve(footprint->size() + 1);
        for (const SDL_FPoint& p : *footprint)
            pts.push_back({std::clamp(std::round(dx_ + p.x * k), dx_, dx_ + mw - 1),
                           std::clamp(std::round(dy_ + p.y * k), dy_, dy_ + mh - 1)});
        pts.push_back(pts.front());
        SDL_RenderLines(r_, pts.data(), int(pts.size()));
        return;
    }
    SDL_FRect view{std::round(dx_ + cam.x * k), std::round(dy_ + cam.y * k), std::round(viewW / cam.zoom * k),
                   std::round(viewH / cam.zoom * k)};
    {  // (the view may reach past the map: draw the part over the map)
        const float x0 = std::clamp(view.x, dx_, dx_ + mw), y0 = std::clamp(view.y, dy_, dy_ + mh);
        const float x1 = std::clamp(view.x + view.w, dx_, dx_ + mw), y1 = std::clamp(view.y + view.h, dy_, dy_ + mh);
        view = {x0, y0, std::min(x1 - x0, mw), std::min(y1 - y0, mh)};
    }
    SDL_RenderRect(r_, &view);
}

bool Minimap::screenToWorld(float sx, float sy, float& wx, float& wy) const {
    if (sx < shownArea_.x || sy < shownArea_.y || sx >= shownArea_.x + shownArea_.w || sy >= shownArea_.y + shownArea_.h) return false;
    const float mx = (sx - dx_) / scale_, my = (sy - dy_) / scale_;
    if (mx < 0 || my < 0 || mx >= w_ || my >= h_) return false;
    wx = mx * 32.0f;
    wy = my * 32.0f;
    return true;
}

}  // namespace d2k::render
