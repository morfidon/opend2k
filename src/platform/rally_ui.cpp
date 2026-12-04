#include "platform/rally_ui.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace d2k::platform {

namespace {

struct RallyStampState {
    int side = -1;
    int bi = -1;
    int tx = -1;
    int ty = -1;
    Uint64 sinceMs = 0;
};
RallyStampState gRallyStamp{};

SDL_FPoint factoryCentre(const game::World& w, const game::Building& b) {
    const auto& t = w.rules().templates->bin.buildings[b.type];
    return {float(game::fixToPixel(b.posX)) + t.artWidth / 2.0f, float(game::fixToPixel(b.posY)) - t.artHeight / 2.0f};
}

bool onFactory(const game::World& w, const game::Building& b, int wx, int wy) {
    const auto& t = w.rules().templates->bin.buildings[b.type];
    const int x0 = game::fixToPixel(b.posX), y0 = game::fixToPixel(b.posY) - t.artHeight;
    return wx >= x0 && wy >= y0 && wx < x0 + t.artWidth && wy < y0 + t.artHeight;
}

}  // namespace

int selectedRallyFactory(const game::World& w, int side) {
    if (side < 0 || side >= game::kMaxSides) return -1;
    const game::Side& s = w.sides()[static_cast<std::size_t>(side)];
    for (int i = s.firstUnit; i != -1; i = s.nextObject(i))
        if (s.units[i].selected) return -1;
    int found = -1;
    for (int i = s.firstBuilding; i != -1; i = s.nextObject(i)) {
        if (!s.buildings[i].selected) continue;
        if (found >= 0 || !w.canHaveRallyPoint(side, i)) return -1;
        found = i;
    }
    return found;
}

bool rallyClick(game::World& w, int side, int wx, int wy) {
    const int bi = selectedRallyFactory(w, side);
    if (bi < 0) return false;
    const game::Building& b = w.sides()[static_cast<std::size_t>(side)].buildings[bi];
    if (onFactory(w, b, wx, wy)) {
        w.orderClearRallyPoint(side, bi);
        gRallyStamp = {};
    } else if (w.inBounds(wx >> 5, wy >> 5)) {
        w.orderSetRallyPoint(side, bi, wx >> 5, wy >> 5);
        gRallyStamp = {side, bi, wx >> 5, wy >> 5, SDL_GetTicks()};
    }
    return true;
}

void drawRallyPoint(SDL_Renderer* r, const game::World& w, int side, float camX, float camY, float zoom) {
    drawRallyPoint(
        r, w, side,
        [&](float x, float y, float& sx, float& sy) {
            sx = (x - camX) * zoom;
            sy = (y - camY) * zoom;
            return true;
        },
        zoom);
}

void drawRallyPoint(SDL_Renderer* r, const game::World& w, int side,
                    const std::function<bool(float, float, float&, float&)>& project, float zoom) {
    const int bi = selectedRallyFactory(w, side);
    int tx = 0, ty = 0;
    if (bi < 0 || !w.rallyPoint(side, bi, tx, ty)) return;
    const game::Building& b = w.sides()[static_cast<std::size_t>(side)].buildings[bi];
    const SDL_FPoint c = factoryCentre(w, b);
    SDL_FPoint a{}, p{};
    if (!project(c.x, c.y, a.x, a.y) || !project(tx * 32.0f + 16, ty * 32.0f + 24, p.x, p.y)) return;
    // Animated dashed line factory -> point (clipped to viewport, dark outline under a light dash).
    const Uint64 nowMs = SDL_GetTicks();
    const float dx = p.x - a.x, dy = p.y - a.y, len = std::hypot(dx, dy);
    const float k = std::max(1.0f, zoom);
    if (len >= 2.0f && std::isfinite(len)) {
        int outW = 0, outH = 0;
        SDL_GetCurrentRenderOutputSize(r, &outW, &outH);
        const float maxX = float(std::max(1, outW)) + 24.0f, maxY = float(std::max(1, outH)) + 24.0f;
        float t0 = 0.0f, t1 = 1.0f;
        auto clipEdge = [&](float pv, float qv) {
            if (pv == 0.0f) return qv >= 0.0f;
            const float u = qv / pv;
            if (pv < 0.0f) { if (u > t1) return false; if (u > t0) t0 = u; }
            else { if (u < t0) return false; if (u < t1) t1 = u; }
            return true;
        };
        if (clipEdge(-dx, a.x + 24.0f) && clipEdge(dx, maxX - a.x) && clipEdge(-dy, a.y + 24.0f) && clipEdge(dy, maxY - a.y) && t1 > t0) {
            const float ux = dx / len, uy = dy / len;
            const float dash = 6.0f * k, period = 2.0f * dash;
            const float phase = std::fmod(float(nowMs) * 0.04f * k, period);
            const float visStart = t0 * len, visEnd = t1 * len;
            const float baseD = phase + std::floor((visStart - phase) / period) * period;
            const int maxSteps = std::min(1024, int(std::ceil((visEnd - baseD) / period)) + 1);
            for (int step = 0; step < maxSteps; ++step) {
                const float d = baseD + float(step) * period;
                if (d >= visEnd) break;
                const float d0 = std::max(visStart, d), d1 = std::min(visEnd, d + dash);
                if (d1 <= d0) continue;
                const SDL_FPoint s0{a.x + ux * d0, a.y + uy * d0}, s1{a.x + ux * d1, a.y + uy * d1};
                SDL_SetRenderDrawColor(r, 0, 0, 0, 150);
                SDL_RenderLine(r, s0.x + 1, s0.y + 1, s1.x + 1, s1.y + 1);
                SDL_SetRenderDrawColor(r, 255, 226, 150, 220);
                SDL_RenderLine(r, s0.x, s0.y, s1.x, s1.y);
            }
            // Marching directional chevrons along the rally line.
            const float chevPeriod = 34.0f * k;
            const float chevPhase = std::fmod(float(nowMs) * 0.055f * k, chevPeriod);
            const float chevBase = chevPhase + std::floor((visStart - chevPhase) / chevPeriod) * chevPeriod;
            const int maxChevs = std::min(256, int(std::ceil((visEnd - chevBase) / chevPeriod)) + 1);
            const float px = -uy, py = ux;
            const float arm = 4.5f * k, spread = 3.2f * k;
            SDL_SetRenderDrawColor(r, 255, 240, 185, 235);
            for (int cStep = 0; cStep < maxChevs; ++cStep) {
                const float d = chevBase + float(cStep) * chevPeriod;
                if (d < std::max(visStart, 10.0f * k) || d > std::min(visEnd, len - 10.0f * k)) continue;
                const float cx = a.x + ux * d, cy = a.y + uy * d;
                SDL_RenderLine(r, cx, cy, cx - ux * arm + px * spread, cy - uy * arm + py * spread);
                SDL_RenderLine(r, cx, cy, cx - ux * arm - px * spread, cy - uy * arm - py * spread);
            }
        }
    }
    // Track rally changes (including multiplayer / hotkey updates) to trigger drop-in bounce & ground ripple.
    if (gRallyStamp.side != side || gRallyStamp.bi != bi || gRallyStamp.tx != tx || gRallyStamp.ty != ty) {
        if (gRallyStamp.side == side && gRallyStamp.bi == bi) gRallyStamp = {side, bi, tx, ty, nowMs};
        else gRallyStamp = {side, bi, tx, ty, 0};
    }
    float dropY = 0.0f;
    if (gRallyStamp.sinceMs > 0 && nowMs >= gRallyStamp.sinceMs) {
        const float age = float(nowMs - gRallyStamp.sinceMs);
        if (age < 280.0f) {
            const float u = age / 280.0f;
            dropY = -std::abs(std::cos(u * 4.712389f)) * (1.0f - u) * 14.0f * k;
        }
        if (age < 420.0f) {
            const float u = age / 420.0f;
            const float ease = 1.0f - (1.0f - u) * (1.0f - u);
            const float rx = (6.0f + 16.0f * ease) * k, ry = (2.5f + 6.5f * ease) * k;
            SDL_FPoint ripple[25];
            for (int i = 0; i <= 24; ++i) {
                const float ang = float(i) * 6.2831853f / 24.0f;
                ripple[i] = {p.x + rx * std::cos(ang), p.y + ry * std::sin(ang)};
            }
            SDL_SetRenderDrawColor(r, 255, 232, 155, Uint8(std::clamp(int((1.0f - u) * 230.0f), 0, 230)));
            SDL_RenderLines(r, ripple, 25);
        }
    }
    // Flag: pole with a wind-animated pennant, on a gently pulsing ground ring.
    const float wave = std::sin(float(nowMs) * 0.008f) * 2.2f * k;
    const float pulse = 0.5f + 0.5f * std::sin(float(nowMs) * 0.006f);
    const float fy = p.y + dropY;
    SDL_SetRenderDrawColor(r, 0, 0, 0, 160);
    SDL_FRect pole{p.x - 1 * k + 1, fy - 20 * k + 1, 2 * k, 20 * k};
    SDL_RenderFillRect(r, &pole);
    SDL_SetRenderDrawColor(r, 230, 220, 200, 255);
    pole = {p.x - 1 * k, fy - 20 * k, 2 * k, 20 * k};
    SDL_RenderFillRect(r, &pole);
    const SDL_FColor fc{0.94f, 0.66f, 0.2f, 1};
    const SDL_Vertex v[3] = {{{p.x + 1 * k, fy - 20 * k}, fc, {0, 0}},
                             {{p.x + 13 * k + wave * 0.35f, fy - 15 * k + wave}, fc, {0, 0}},
                             {{p.x + 1 * k, fy - 10 * k}, fc, {0, 0}}};
    SDL_RenderGeometry(r, nullptr, v, 3, nullptr, 0);
    const float rw = (6.0f + 1.5f * pulse) * k, rh = (2.0f + 0.5f * pulse) * k;
    SDL_SetRenderDrawColor(r, 255, 226, 150, Uint8(165 + 75 * pulse));
    const SDL_FRect ring{p.x - rw, p.y - rh, 2 * rw, 2 * rh};
    SDL_RenderRect(r, &ring);
}

void drawMoveRoutes(SDL_Renderer* r, const game::World& w, int side,
                    const std::function<bool(float, float, float&, float&)>& project) {
    if (side < 0 || side >= game::kMaxSides) return;
    const auto& army = w.sides()[side];
    using Tile = std::array<int, 2>;
    std::set<Tile> markers;
    std::set<std::pair<Tile, Tile>> sharedLegs;
    const auto tilePoint = [&](Tile tile, SDL_FPoint& p) {
        return project(tile[0] * 32.f + 16.f, tile[1] * 32.f + 16.f, p.x, p.y);
    };
    const auto moving = [](const game::Unit& u) {
        return u.state == game::UnitState::Moving || u.state == game::UnitState::MovingToHarvest;
    };
    const Uint64 nowMs = SDL_GetTicks();
    const float flow = std::fmod(float(nowMs) * 0.045f, 36.0f);
    const auto segment = [&](const SDL_FPoint& a, const SDL_FPoint& b) {
        SDL_SetRenderDrawColor(r, 18, 38, 22, 255);
        SDL_RenderLine(r, a.x, a.y + 1, b.x, b.y + 1);
        SDL_SetRenderDrawColor(r, 134, 235, 157, 255);
        SDL_RenderLine(r, a.x, a.y, b.x, b.y);
        // Gently marching directional chevrons along the leg.
        const float dx = b.x - a.x, dy = b.y - a.y;
        const float dist = std::hypot(dx, dy);
        if (dist >= 22.0f && dist < 4096.0f) {
            const float ux = dx / dist, uy = dy / dist;
            const float px = -uy, py = ux;
            SDL_SetRenderDrawColor(r, 220, 255, 185, 220);
            for (float d = flow; d < dist - 8.0f; d += 36.0f) {
                if (d < 8.0f) continue;
                const float cx = a.x + ux * d, cy = a.y + uy * d;
                SDL_RenderLine(r, cx, cy, cx - ux * 5.0f + px * 3.5f, cy - uy * 5.0f + py * 3.5f);
                SDL_RenderLine(r, cx, cy, cx - ux * 5.0f - px * 3.5f, cy - uy * 5.0f - py * 3.5f);
            }
        }
    };
    const auto fromUnit = [&](const game::Unit& u, Tile dest) {
        SDL_FPoint a, b;
        if (project(float(game::fixToPixel(u.posX)), float(game::fixToPixel(u.posY)), a.x, a.y) && tilePoint(dest, b))
            segment(a, b);
    };
    for (int i = army.firstUnit; i >= 0; i = army.nextObject(i)) {
        const auto& u = army.units[i];
        if (!u.selected || !moving(u)) continue;
        Tile current{u.targetX, u.targetY};
        fromUnit(u, current);
        markers.insert(current);
    }
    for (const auto& route : w.moveRoutes()) {
        if (route.side != side || route.unit < 0 || route.unit >= int(army.units.size()) || route.points.empty()) continue;
        const auto& u = army.units[route.unit];
        if (!u.alive || !u.selected || u.state == game::UnitState::Dead) continue;
        Tile previous{u.targetX, u.targetY};
        bool havePrevious = moving(u);
        for (const Tile& next : route.points) {
            if (!havePrevious) fromUnit(u, next);
            else if (previous != next && sharedLegs.emplace(previous, next).second) {
                SDL_FPoint a, b;
                if (tilePoint(previous, a) && tilePoint(next, b)) segment(a, b);
            }
            markers.insert(next);
            previous = next;
            havePrevious = true;
        }
    }
    for (Tile tile : markers) {
        SDL_FPoint p;
        if (!tilePoint(tile, p)) continue;
        const SDL_FPoint diamond[] = {{p.x, p.y - 4}, {p.x + 4, p.y}, {p.x, p.y + 4}, {p.x - 4, p.y}, {p.x, p.y - 4}};
        SDL_SetRenderDrawColor(r, 238, 255, 201, 255);
        SDL_RenderLines(r, diamond, 5);
    }
}

}  // namespace d2k::platform
