#include "render/order_feedback.hpp"
#include "render/cloak.hpp"

#include <algorithm>
#include <cmath>

#include "game/world.hpp"

namespace d2k::render {

namespace {
constexpr double kDrawnFrame = 1.0 / 60.0;  // the original's drawn frame (cnc-ddraw maxfps 60)
constexpr float kMoveLife = 0.6f, kAttackLife = 0.75f, kOutsideLife = 0.8f, kHoverLife = 0.45f, kLineLife = 0.85f,
                kScatterLife = 0.55f, kPatrolLife = 1.25f;
}  // namespace

// AddCursorPuffAnimationToQueue 0x456d50: the first finished entry (frame >= frame count) takes
// the puff; when all ten are running, the one with the highest frame (the oldest) is replaced.
// The original then clears the delay of entry 10 (one past the array, an index slip) instead of
// the chosen one, so a replaced entry keeps its delay counter - reproduced.
void OrderFeedback::addPuff(int wx, int wy) {
    if (puffFirst_ < 0 || puffFrames_ <= 0) return;
    for (Puff& p : puffs_)
        if (p.frame >= puffFrames_) {
            p = {wx, wy, 0, 0};
            return;
        }
    std::size_t oldest = 0;
    int best = 0;
    for (std::size_t i = 0; i < puffs_.size(); ++i)
        if (best < puffs_[i].frame) {
            best = puffs_[i].frame;
            oldest = i;
        }
    puffs_[oldest].x = wx;
    puffs_[oldest].y = wy;
    puffs_[oldest].frame = 0;
}

void OrderFeedback::addMove(float wx, float wy, bool attackGround) {
    Marker m;
    m.kind = attackGround ? Marker::AttackGround : Marker::Move;
    m.x = wx;
    m.y = wy;
    markers_.push_back(m);
}

void OrderFeedback::addAttackMove(float wx, float wy) {
    Marker m;
    m.kind = Marker::AttackMove;
    m.x = wx;
    m.y = wy;
    markers_.push_back(m);
}

bool OrderFeedback::addPatrol(const game::World& w, int side, float destX, float destY) {
    if (side < 0 || side >= int(w.sides().size())) return false;
    const auto& s = w.sides()[std::size_t(side)];
    const auto group = w.orderGroup(side);
    double sx = 0.0, sy = 0.0;
    int count = 0;
    for (int idx : group) {
        if (idx < 0 || idx >= int(s.units.size())) continue;
        const auto& u = s.units[std::size_t(idx)];
        if (!u.alive || u.state == game::UnitState::Dead) continue;
        // Match World::processAttackMoveOrder: unarmed units and aircraft convert patrol to plain Move.
        const auto& t = w.unitTemplate(u);
        const bool aircraft = t.specialBehavior == game::behaviour::kCarryall ||
                              t.specialBehavior == game::behaviour::kOrnithopter ||
                              t.specialBehavior == game::behaviour::kFrigate ||
                              t.specialBehavior == game::behaviour::kDeathHand;
        if (t.primaryWeapon == -1 || aircraft || (u.flags & game::unit_flags::kFlying)) continue;
        sx += double(game::fixToPixel(u.posX));
        sy += double(game::fixToPixel(u.posY));
        ++count;
    }
    if (count == 0) return false;
    Marker m;
    m.kind = Marker::Patrol;
    m.x = destX;
    m.y = destY;
    m.x0 = float(sx / double(count));
    m.y0 = float(sy / double(count));
    markers_.push_back(m);
    return true;
}

void OrderFeedback::addScatter(float wx, float wy) {
    Marker m;
    m.kind = Marker::Scatter;
    m.x = wx;
    m.y = wy;
    markers_.push_back(m);
}

void OrderFeedback::addOrderLines(const game::World& w, int side, float destX, float destY, bool attackGround, bool attackMove) {
    if (side < 0 || side >= int(w.sides().size())) return;
    const auto& s = w.sides()[std::size_t(side)];
    const Marker::Kind kind = attackGround ? Marker::AttackGround : attackMove ? Marker::AttackMove : Marker::Move;
    // Sample only from units that actually receive the order (respects World::orderGroup unit limit).
    const auto group = w.orderGroup(side);
    if (group.empty()) return;
    constexpr std::size_t kMaxNew = 12;
    const std::size_t stride = group.size() > kMaxNew ? (group.size() + kMaxNew - 1) / kMaxNew : 1;
    for (std::size_t i = 0; i < group.size(); i += stride) {
        const int idx = group[i];
        if (idx < 0 || idx >= int(s.units.size())) continue;
        const auto& u = s.units[std::size_t(idx)];
        if (!u.alive || u.state == game::UnitState::Dead) continue;
        const float ux = float(game::fixToPixel(u.posX)), uy = float(game::fixToPixel(u.posY));
        const float dx = destX - ux, dy = destY - uy;
        if (dx * dx + dy * dy < 16.0f * 16.0f) continue;
        if (lines_.size() >= 24) lines_.erase(lines_.begin());
        lines_.push_back({ux, uy, destX, destY, kind, 0.0f});
    }
}

void OrderFeedback::addAttackUnit(int side, int index) {
    std::erase_if(markers_, [&](const Marker& m) { return m.kind == Marker::AttackUnit && m.side == side && m.index == index; });
    Marker m;
    m.kind = Marker::AttackUnit;
    m.side = side;
    m.index = index;
    markers_.push_back(m);
}

void OrderFeedback::addAttackBuilding(int side, int index) {
    std::erase_if(markers_,
                  [&](const Marker& m) { return m.kind == Marker::AttackBuilding && m.side == side && m.index == index; });
    Marker m;
    m.kind = Marker::AttackBuilding;
    m.side = side;
    m.index = index;
    markers_.push_back(m);
}

void OrderFeedback::addOutside(float wx, float wy) {
    std::erase_if(markers_, [](const Marker& m) { return m.kind == Marker::Outside; });  // one at a time
    Marker m;
    m.kind = Marker::Outside;
    m.x = wx;
    m.y = wy;
    markers_.push_back(m);
}

void OrderFeedback::hoverOutside(float wx, float wy) {
    hoverX_ = wx;
    hoverY_ = wy;
    hoverLeft_ = kHoverLife;
}

// Display__DrawCursorPuffs 0x428220, after the blit: delay + 1; past 2 -> delay 0, frame + 1.
void OrderFeedback::stepPuffs() {
    for (Puff& p : puffs_) {
        if (p.frame >= puffFrames_) continue;
        if (++p.delay > 2) {
            p.delay = 0;
            ++p.frame;
        }
    }
}

void OrderFeedback::update(double dt) {
    if (dt <= 0) return;
    puffClock_ = std::min(puffClock_ + dt, 8 * kDrawnFrame);
    while (puffClock_ >= kDrawnFrame) {
        puffClock_ -= kDrawnFrame;
        stepPuffs();
    }
    for (Marker& m : markers_) m.age += float(dt);
    for (OrderLine& l : lines_) l.age += float(dt);
    hoverLeft_ = std::max(0.0f, hoverLeft_ - float(dt));
    std::erase_if(markers_, [](const Marker& m) {
        return m.age >= (m.kind == Marker::Outside ? kOutsideLife
                         : m.kind == Marker::Scatter ? kScatterLife
                         : m.kind == Marker::Patrol ? kPatrolLife
                         : m.kind == Marker::Move || m.kind == Marker::AttackGround || m.kind == Marker::AttackMove ? kMoveLife
                                                                                                                 : kAttackLife);
    });
    std::erase_if(lines_, [](const OrderLine& l) { return l.age >= kLineLife; });
}

void OrderFeedback::clear() {
    puffs_ = {};
    puffClock_ = 0;
    markers_.clear();
    lines_.clear();
    hoverLeft_ = 0;
}

namespace {

// A ground ring (world radii r0..r1 around cx, cy) through the projection, as one triangle list.
void ring(SDL_Renderer* r, const std::function<bool(float, float, float&, float&)>& project, float cx, float cy,
          float r0, float r1, SDL_FColor c, float squash = 1.0f) {
    constexpr int kSeg = 32;
    std::vector<SDL_Vertex> v;
    std::vector<int> idx;
    v.reserve((kSeg + 1) * 2);
    for (int i = 0; i <= kSeg; ++i) {
        const float a = float(i) * 6.2831853f / kSeg, ca = std::cos(a), sa = std::sin(a) * squash;
        SDL_Vertex in{}, out{};
        if (!project(cx + ca * r0, cy + sa * r0, in.position.x, in.position.y) ||
            !project(cx + ca * r1, cy + sa * r1, out.position.x, out.position.y))
            return;
        in.color = out.color = c;
        v.push_back(in);
        v.push_back(out);
    }
    for (int i = 0; i < kSeg; ++i) {
        const int a = i * 2;
        idx.insert(idx.end(), {a, a + 1, a + 2, a + 1, a + 3, a + 2});
    }
    SDL_RenderGeometry(r, nullptr, v.data(), int(v.size()), idx.data(), int(idx.size()));
}

float easeOut(float t) { return 1 - (1 - t) * (1 - t); }

// A cross lying on the ground (two bars of half length len, half width wid, world px) through the projection.
void cross(SDL_Renderer* r, const std::function<bool(float, float, float&, float&)>& project, float cx, float cy, float len,
           float wid, SDL_FColor c) {
    SDL_Vertex v[8];
    constexpr float k = 0.70710678f;
    for (int b = 0; b < 2; ++b) {
        const float dx = k, dy = b ? -k : k;  // the bar's direction; its normal is (-dy, dx)
        const float ex[4] = {-len, len, len, -len}, ew[4] = {-wid, -wid, wid, wid};
        for (int i = 0; i < 4; ++i) {
            SDL_Vertex& q = v[b * 4 + i];
            q = SDL_Vertex{};
            if (!project(cx + dx * ex[i] - dy * ew[i], cy + dy * ex[i] + dx * ew[i], q.position.x, q.position.y)) return;
            q.color = c;
        }
    }
    static constexpr int idx[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    SDL_RenderGeometry(r, nullptr, v, 8, idx, 12);
}

}  // namespace

void OrderFeedback::drawModern(SDL_Renderer* r, const game::World& w,
                               const std::function<bool(float, float, float&, float&)>& project) const {
    if (markers_.empty() && lines_.empty() && hoverLeft_ <= 0) return;
    SDL_BlendMode prev;
    SDL_GetRenderDrawBlendMode(r, &prev);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    // Animated dashed directional order lines from ordered units to their target.
    int outW = 0, outH = 0;
    SDL_GetCurrentRenderOutputSize(r, &outW, &outH);
    const float clipMinX = -24.0f, clipMinY = -24.0f;
    const float clipMaxX = float(std::max(1, outW)) + 24.0f, clipMaxY = float(std::max(1, outH)) + 24.0f;
    auto clipSegment = [&](float x0, float y0, float x1, float y1, float& t0, float& t1) {
        const float dx = x1 - x0, dy = y1 - y0;
        t0 = 0.0f;
        t1 = 1.0f;
        auto clipEdge = [&](float p, float q) {
            if (p == 0.0f) return q >= 0.0f;
            const float u = q / p;
            if (p < 0.0f) {
                if (u > t1) return false;
                if (u > t0) t0 = u;
            } else {
                if (u < t0) return false;
                if (u < t1) t1 = u;
            }
            return true;
        };
        return clipEdge(-dx, x0 - clipMinX) && clipEdge(dx, clipMaxX - x0) &&
               clipEdge(-dy, y0 - clipMinY) && clipEdge(dy, clipMaxY - y0);
    };
    for (const OrderLine& l : lines_) {
        float sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
        if (!project(l.x0, l.y0, sx0, sy0) || !project(l.x1, l.y1, sx1, sy1)) continue;
        if (!std::isfinite(sx0) || !std::isfinite(sy0) || !std::isfinite(sx1) || !std::isfinite(sy1)) continue;
        const float dx = sx1 - sx0, dy = sy1 - sy0;
        const float dist = std::hypot(dx, dy);
        if (dist < 10.0f) continue;
        float ct0 = 0.0f, ct1 = 1.0f;
        if (!clipSegment(sx0, sy0, sx1, sy1, ct0, ct1) || ct1 <= ct0) continue;
        const float t = std::clamp(l.age / kLineLife, 0.0f, 1.0f);
        const float fade = t < 0.2f ? (t / 0.2f) : (1.0f - (t - 0.2f) / 0.8f);
        const Uint8 a = Uint8(std::clamp(int(fade * 165.0f), 0, 165));
        if (a == 0) continue;
        const float ux = dx / dist, uy = dy / dist;
        const float dash = 10.0f, gap = 7.0f, period = dash + gap;
        const float phase = std::fmod(l.age * 72.0f, period);
        if (l.kind == Marker::AttackGround) SDL_SetRenderDrawColor(r, 255, 84, 58, a);
        else if (l.kind == Marker::AttackMove) SDL_SetRenderDrawColor(r, 255, 152, 34, a);
        else SDL_SetRenderDrawColor(r, 118, 255, 118, a);
        const float visStart = ct0 * dist;
        const float visEnd = std::min(dist - 4.0f, ct1 * dist);
        const float firstIdx = std::floor((visStart - phase) / period);
        const float baseD = phase + firstIdx * period;
        const int maxSteps = std::min(2048, int(std::ceil((visEnd - baseD) / period)) + 1);
        for (int step = 0; step < maxSteps; ++step) {
            const float d = baseD + float(step) * period;
            if (d >= visEnd) break;
            const float d0 = std::max(visStart, d);
            const float d1 = std::min(visEnd, d + dash);
            if (d1 > d0) SDL_RenderLine(r, sx0 + ux * d0, sy0 + uy * d0, sx0 + ux * d1, sy0 + uy * d1);
        }
        // Small chevron arrowhead near the destination (only when destination is visible).
        if (ct1 >= 0.999f) {
            const float tip = std::max(0.0f, dist - 6.0f);
            const float ax = sx0 + ux * tip, ay = sy0 + uy * tip;
            const float px = -uy, py = ux;
            SDL_RenderLine(r, ax, ay, ax - ux * 6.0f + px * 4.0f, ay - uy * 6.0f + py * 4.0f);
            SDL_RenderLine(r, ax, ay, ax - ux * 6.0f - px * 4.0f, ay - uy * 6.0f - py * 4.0f);
        }
    }
    if (hoverLeft_ > 0) {  // the pointer over the land beyond the map: a faint red cross
        const float a = 0.5f * std::min(1.0f, hoverLeft_ / (kHoverLife * 0.6f));
        cross(r, project, hoverX_ + 0.8f, hoverY_ + 0.8f, 7.6f, 2.0f, SDL_FColor{0, 0, 0, 0.5f * a});
        cross(r, project, hoverX_, hoverY_, 7.0f, 1.3f, SDL_FColor{0.95f, 0.2f, 0.16f, a});
    }
    for (const Marker& m : markers_) {
        if (m.kind == Marker::Scatter) {
            const float t = std::clamp(m.age / kScatterLife, 0.0f, 1.0f);
            const float e = easeOut(t);
            const float a = 1.0f - t;
            const SDL_FColor col{0.55f, 1.0f, 0.65f, 0.9f * a};
            const float rad = 6.0f + 22.0f * e;
            ring(r, project, m.x, m.y, rad - 1.0f, rad + 0.8f, col, 0.75f);
            const Uint8 la = Uint8(std::clamp(int(a * 230.0f), 0, 230));
            SDL_SetRenderDrawColor(r, 150, 255, 165, la);
            for (int k = 0; k < 4; ++k) {
                const float ang = 0.78539816f + float(k) * 1.5707963f;
                const float ca = std::cos(ang), sa = std::sin(ang);
                const float r0 = 8.0f + 12.0f * e, r1 = 16.0f + 22.0f * e;
                float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                if (project(m.x + ca * r0, m.y + sa * r0, x0, y0) && project(m.x + ca * r1, m.y + sa * r1, x1, y1)) {
                    SDL_RenderLine(r, x0, y0, x1, y1);
                    const float ddx = x1 - x0, ddy = y1 - y0;
                    const float dl = std::hypot(ddx, ddy);
                    if (dl > 3.0f) {
                        const float ux = ddx / dl, uy = ddy / dl;
                        SDL_RenderLine(r, x1, y1, x1 - ux * 5.0f - uy * 3.5f, y1 - uy * 5.0f + ux * 3.5f);
                        SDL_RenderLine(r, x1, y1, x1 - ux * 5.0f + uy * 3.5f, y1 - uy * 5.0f - ux * 3.5f);
                    }
                }
            }
            continue;
        }
        if (m.kind == Marker::Outside) {  // a click beyond the map: the cross pops, then fades
            const float t = std::clamp(m.age / kOutsideLife, 0.0f, 1.0f);
            const float a = t < 0.5f ? 1.0f : 1.0f - (t - 0.5f) / 0.5f;
            const float len = 7.0f + 4.0f * easeOut(std::min(1.0f, t * 4.0f)) - 1.5f * t;
            cross(r, project, m.x + 1, m.y + 1, len + 0.8f, 2.6f, SDL_FColor{0, 0, 0, 0.55f * a});
            cross(r, project, m.x, m.y, len, 1.8f, SDL_FColor{1.0f, 0.16f, 0.12f, 0.95f * a});
            continue;
        }
        if (m.kind == Marker::Patrol) {
            // Animated ping-pong patrol loop between origin centroid (x0, y0) and waypoint (x, y).
            const float t = std::clamp(m.age / kPatrolLife, 0.0f, 1.0f);
            const float a = t < 0.72f ? 1.0f : 1.0f - (t - 0.72f) / 0.28f;
            const SDL_FColor col{0.36f, 0.85f, 1.0f, 0.92f * a};
            const float rad = 14.0f - 6.0f * easeOut(std::min(1.0f, t * 2.0f));
            ring(r, project, m.x, m.y, rad - 1.1f, rad + 0.6f, col, 0.75f);
            ring(r, project, m.x, m.y, 0.0f, 1.8f, col, 0.75f);
            float sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
            if (project(m.x0, m.y0, sx0, sy0) && project(m.x, m.y, sx1, sy1) &&
                std::isfinite(sx0) && std::isfinite(sy0) && std::isfinite(sx1) && std::isfinite(sy1)) {
                const float dx = sx1 - sx0, dy = sy1 - sy0;
                const float dist = std::hypot(dx, dy);
                float ct0 = 0.0f, ct1 = 1.0f;
                if (dist >= 14.0f && clipSegment(sx0, sy0, sx1, sy1, ct0, ct1) && ct1 > ct0) {
                    const float ux = dx / dist, uy = dy / dist;
                    const float px = -uy, py = ux;
                    const Uint8 la = Uint8(std::clamp(int(a * 210.0f), 0, 210));
                    SDL_SetRenderDrawColor(r, 95, 220, 255, la);
                    const float dash = 9.0f, period = 16.0f;
                    const float visStart = ct0 * dist, visEnd = ct1 * dist;
                    const float baseD = std::floor(visStart / period) * period;
                    const int maxSteps = std::min(1024, int(std::ceil((visEnd - baseD) / period)) + 1);
                    for (int step = 0; step < maxSteps; ++step) {
                        const float d = baseD + float(step) * period;
                        if (d >= visEnd) break;
                        const float d0 = std::max(visStart, d), d1 = std::min(visEnd, d + dash);
                        if (d1 > d0) SDL_RenderLine(r, sx0 + ux * d0, sy0 + uy * d0, sx0 + ux * d1, sy0 + uy * d1);
                    }
                    // Ping-pong glider moving A -> B -> A along the patrol segment.
                    const float ping = t < 0.5f ? (t * 2.0f) : (2.0f - t * 2.0f);
                    const float dir = t < 0.5f ? 1.0f : -1.0f;
                    const float gd = ping * dist;
                    if (gd >= visStart && gd <= visEnd) {
                        const float gx = sx0 + ux * gd, gy = sy0 + uy * gd;
                        SDL_SetRenderDrawColor(r, 255, 236, 150, Uint8(std::clamp(int(a * 245.0f), 0, 245)));
                        SDL_RenderLine(r, gx + ux * dir * 6.0f, gy + uy * dir * 6.0f,
                                       gx - ux * dir * 4.0f + px * 4.5f, gy - uy * dir * 4.0f + py * 4.5f);
                        SDL_RenderLine(r, gx + ux * dir * 6.0f, gy + uy * dir * 6.0f,
                                       gx - ux * dir * 4.0f - px * 4.5f, gy - uy * dir * 4.0f - py * 4.5f);
                    }
                    // Small origin ring when visible.
                    if (ct0 <= 0.001f) {
                        SDL_FColor oc = col;
                        oc.a *= 0.65f;
                        ring(r, project, m.x0, m.y0, 5.5f, 7.0f, oc, 0.75f);
                    }
                }
            }
            continue;
        }
        if (m.kind == Marker::Move || m.kind == Marker::AttackGround || m.kind == Marker::AttackMove) {
            // A ring closing in on the point (16 -> 5 px), fading over its last 40 %, plus a second,
            // later ring for a "landing" pulse; a small dot at the centre.
            const float t = std::clamp(m.age / kMoveLife, 0.0f, 1.0f);
            const float a = t < 0.6f ? 1.0f : 1.0f - (t - 0.6f) / 0.4f;
            // Green = move, red = attack the ground, orange = attack-move (not original).
            const SDL_FColor col = m.kind == Marker::AttackGround ? SDL_FColor{1.0f, 0.32f, 0.22f, 0.95f * a}
                                   : m.kind == Marker::AttackMove ? SDL_FColor{1.0f, 0.58f, 0.12f, 0.95f * a}
                                                                  : SDL_FColor{0.45f, 1.0f, 0.45f, 0.95f * a};
            const SDL_FColor shadow{0, 0, 0, 0.45f * a};
            const float rad = 16.0f - 11.0f * easeOut(t);
            ring(r, project, m.x + 1, m.y + 1, rad - 1.5f, rad + 1.0f, shadow, 0.75f);
            ring(r, project, m.x, m.y, rad - 1.2f, rad + 0.6f, col, 0.75f);
            if (t > 0.25f) {
                const float t2 = (t - 0.25f) / 0.75f, r2 = 14.0f - 10.0f * easeOut(t2);
                SDL_FColor c2 = col;
                c2.a *= 0.55f;
                ring(r, project, m.x, m.y, r2 - 0.8f, r2 + 0.4f, c2, 0.75f);
            }
            if (m.kind == Marker::AttackMove) {
                // Four inward-closing tactical ticks so Attack-Move stands apart from plain Move.
                const float e = easeOut(t);
                const float tr0 = 20.0f - 12.0f * e, tr1 = 26.0f - 14.0f * e;
                SDL_SetRenderDrawColor(r, 255, 195, 95, Uint8(std::clamp(int(a * 235.0f), 0, 235)));
                for (int k = 0; k < 4; ++k) {
                    const float ang = 0.78539816f + float(k) * 1.5707963f;
                    const float ca = std::cos(ang), sa = std::sin(ang) * 0.75f;
                    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                    if (project(m.x + ca * tr0, m.y + sa * tr0, x0, y0) && project(m.x + ca * tr1, m.y + sa * tr1, x1, y1))
                        SDL_RenderLine(r, x0, y0, x1, y1);
                }
            }
            ring(r, project, m.x, m.y, 0, 1.6f, col, 0.75f);
            continue;
        }
        // Attacked unit / building: a red ring pulsing twice around it (follows it while alive).
        if (m.side < 0 || m.side >= int(w.sides().size())) continue;
        const auto& s = w.sides()[std::size_t(m.side)];
        float cx = 0, cy = 0, rad = 14;
        if (m.kind == Marker::AttackUnit) {
            if (m.index < 0 || m.index >= int(s.units.size()) || !s.units[std::size_t(m.index)].alive) continue;
            const game::Unit& u = s.units[std::size_t(m.index)];
            if (cloakedFrom(u, w.viewSide())) continue;  // it cloaked: the ring must not keep following it
            cx = float(game::fixToPixel(u.posX));
            cy = float(game::fixToPixel(u.posY));
            rad = w.unitTemplate(u).isInfantry ? 9.0f : 15.0f;
        } else {
            if (m.index < 0 || m.index >= int(s.buildings.size()) || !s.buildings[std::size_t(m.index)].alive) continue;
            const game::Building& b = s.buildings[std::size_t(m.index)];
            const auto& t = w.rules().templates->bin.buildings[b.type];
            cx = float(game::fixToPixel(b.posX)) + t.artWidth / 2.0f;
            cy = float(game::fixToPixel(b.posY)) - t.artHeight / 2.0f;
            rad = std::max(t.artWidth, t.artHeight) * 0.42f + 2.0f;
        }
        const float t = std::clamp(m.age / kAttackLife, 0.0f, 1.0f);
        const float pulse = std::fmod(t * 2.0f, 1.0f);  // two pulses
        const float a = (1.0f - pulse) * (t < 0.5f ? 1.0f : 0.8f);
        const float rr = rad * (1.25f - 0.25f * easeOut(pulse));
        ring(r, project, cx + 1, cy + 1, rr - 2.0f, rr + 1.0f, SDL_FColor{0, 0, 0, 0.4f * a});
        ring(r, project, cx, cy, rr - 1.6f, rr + 0.6f, SDL_FColor{1.0f, 0.25f, 0.2f, 0.95f * a});
    }
    SDL_SetRenderDrawBlendMode(r, prev);
}

}  // namespace d2k::render
