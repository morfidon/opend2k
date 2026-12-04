#include "render/sidebar.hpp"

#include "render/afford_eta.hpp"
#include "render/build_icons.hpp"
#include "render/ui_text.hpp"
#include "formats/language.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>

namespace d2k::render {

namespace {
// Scroll buttons in the footer: direction per index (up, down).
constexpr int kArrowDir[2] = {-1, 1};
const char* const kTabNames[4] = {"Buildings", "Infantry", "Vehicles", "Special"};

bool inRect(const SDL_FRect& r, float x, float y) { return r.w > 0 && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

// "HARKONNEN COMBAT TANK" -> "Harkonnen Combat Tank" (names missing from Text.UIB).
std::string titleCase(std::string s) {
    bool start = true;
    for (auto& c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        c = static_cast<char>(start ? std::toupper(u) : std::tolower(u));
        start = !std::isalnum(u);
    }
    return s;
}

bool launchable(int beh) {
    return beh == game::behaviour::kSaboteur || beh == game::behaviour::kFremen || beh == game::behaviour::kOrnithopter ||
           beh == game::behaviour::kDeathHand;
}
}  // namespace

bool Sidebar::contains(float x, float y) const { return inRect(area_, x, y) || inRect(power_, x, y); }

void Sidebar::scrollBy(float px) {
    const int t = int(tab_);
    const float maxS = std::max(0.0f, contentH_ - (tray_.h - skin_.px(6)));
    const float next = scrollTarget_[t] + px;
    if (maxS > 0.5f) {
        if (px < -0.5f && next < 0.0f && scrollTarget_[t] <= 0.5f) {
            overscrollEdge_ = -1;
            overscrollMs_ = SDL_GetTicks();
        } else if (px > 0.5f && next > maxS && scrollTarget_[t] >= maxS - 0.5f) {
            overscrollEdge_ = 1;
            overscrollMs_ = SDL_GetTicks();
        }
    }
    scrollTarget_[t] = std::clamp(next, 0.0f, maxS);
    scroll_[t] = std::clamp(scroll_[t], 0.0f, maxS);
}

float Sidebar::readyFlashFor(int key, bool ready, Uint64 now) {
    if (!ready) return 0.0f;
    for (auto& tr : readyTracks_) {
        if (tr.key == key) {
            const float elapsed = float(now >= tr.sinceMs ? now - tr.sinceMs : 0);
            return elapsed < 450.0f ? (1.0f - elapsed / 450.0f) : 0.0f;
        }
    }
    readyTracks_.push_back({key, now});
    return 1.0f;
}

float Sidebar::clickPopFor(int key, Uint64 now) const {
    if (clickPopKey_ != key || now < clickPopMs_) return 0.0f;
    const float elapsed = float(now - clickPopMs_);
    if (elapsed >= 140.0f) return 0.0f;
    return std::sin((elapsed / 140.0f) * 3.14159265f);
}

void Sidebar::triggerClickPop(int key) {
    clickPopKey_ = key;
    clickPopMs_ = SDL_GetTicks();
}

float Sidebar::shakeOffsetFor(int key, Uint64 now) const {
    if (shakeKey_ != key || now < shakeMs_) return 0.0f;
    const float elapsed = float(now - shakeMs_);
    if (elapsed >= 260.0f) return 0.0f;
    const float u = elapsed / 260.0f;
    return std::sin(u * 25.13274f) * (1.0f - u) * skin_.px(3.5f);
}

void Sidebar::triggerShake(int key, bool insufficientFunds) {
    shakeKey_ = key;
    shakeMs_ = SDL_GetTicks();
    if (insufficientFunds) insufficientFundsFlash_ = true;
}

float Sidebar::cancelFlashFor(int key, Uint64 now) const {
    if (cancelFlashKey_ != key || now < cancelFlashMs_) return 0.0f;
    const float elapsed = float(now - cancelFlashMs_);
    if (elapsed >= 240.0f) return 0.0f;
    return 1.0f - elapsed / 240.0f;
}

void Sidebar::reset() {
    readyTracks_.clear();
    portPrices_.clear();
    lastPortSide_ = -1;
    lastPowerSide_ = -1;
    lastActualLowPower_ = -1;
    powerTransitionMs_ = 0;
    shownPower_ = -1.0f;
    clickPopKey_ = -1;
    shakeKey_ = -1;
    cancelFlashKey_ = -1;
    insufficientFundsFlash_ = false;
    lastUnlockSide_ = -1;
    seenUnlockKeys_.clear();
    freshUnlocks_.clear();
    tabSwitchMs_ = 0;
    overscrollEdge_ = 0;
    overscrollMs_ = 0;
}

void Sidebar::updateUnlocks(const std::array<std::vector<Item>, 4>& tabItems, int side, Uint64 now) {
    constexpr Uint64 kUnlockGlowMs = 2600;
    if (lastUnlockSide_ != side) {
        lastUnlockSide_ = side;
        seenUnlockKeys_.clear();
        freshUnlocks_.clear();
        for (int ti = 0; ti < 4; ++ti) {
            for (const auto& it : tabItems[ti]) {
                if (it.kind != Item::Building && it.kind != Item::Unit && it.kind != Item::Upgrade) continue;
                seenUnlockKeys_.push_back(itemAnimKey(it.kind, it.type));
            }
        }
        return;
    }
    freshUnlocks_.erase(
        std::remove_if(freshUnlocks_.begin(), freshUnlocks_.end(),
                       [now](const UnlockTrack& u) { return now < u.sinceMs || now - u.sinceMs >= kUnlockGlowMs; }),
        freshUnlocks_.end());
    for (int ti = 0; ti < 4; ++ti) {
        for (const auto& it : tabItems[ti]) {
            if (it.kind != Item::Building && it.kind != Item::Unit && it.kind != Item::Upgrade) continue;
            const int key = itemAnimKey(it.kind, it.type);
            if (std::find(seenUnlockKeys_.begin(), seenUnlockKeys_.end(), key) == seenUnlockKeys_.end()) {
                seenUnlockKeys_.push_back(key);
                freshUnlocks_.push_back({key, Tab(ti), now});
            }
        }
    }
}

float Sidebar::unlockGlowFor(int key, Uint64 now) const {
    for (const auto& u : freshUnlocks_) {
        if (u.key == key && now >= u.sinceMs && now - u.sinceMs < 2600)
            return 1.0f - float(now - u.sinceMs) / 2600.0f;
    }
    return 0.0f;
}

bool Sidebar::tabHasFreshUnlock(Tab t, Uint64 now) const {
    for (const auto& u : freshUnlocks_) {
        if (u.tab == t && now >= u.sinceMs && now - u.sinceMs < 2600) return true;
    }
    return false;
}

void Sidebar::triggerCancelFlash(int key) {
    cancelFlashKey_ = key;
    cancelFlashMs_ = SDL_GetTicks();
}

void Sidebar::scroll(float x, float y, float wheel) {
    if (!contains(x, y)) return;
    scrollBy(-wheel * std::max(1.0f, rowPitch_ / 2));
}

// The upgrade list like the original's UPGRADE page (Display__DrawUpgradeSideBarMenu 0x4278a0):
// every building group that can be upgraded now (CanSideUpgradeBuildingGroup), plus the one
// being upgraded when it no longer qualifies.
std::vector<game::BuildOption> Sidebar::upgradeList(const game::World& w, int side) const {
    auto list = w.upgradableBuildings(side);
    const game::QueueState q = w.upgradeQueue(side);
    if (q.active && std::none_of(list.begin(), list.end(), [&](const game::BuildOption& o) { return o.type == q.type; })) {
        const auto& T = *w.rules().templates;
        const int g = T.bin.buildings[q.type].buildingGroup;
        list.push_back({q.type, g, q.cost, T.firstBuildingIconFrame + q.type, int(w.sides()[side].upgrades[std::size_t(g)])});
    }
    return list;
}

std::vector<Sidebar::Item> Sidebar::items(Tab t, const game::World& w, int side) const {
    std::vector<Item> out;
    const auto& T = w.rules().templates->bin;
    auto unit = [&](const game::BuildOption& o) {
        Item it;
        it.kind = Item::Unit;
        it.type = o.type;
        it.group = o.group;
        it.iconFrame = o.iconFrame;
        it.cost = o.cost;
        return it;
    };
    switch (t) {
    case Tab::Buildings:
        for (const auto& o : w.buildableBuildings(side)) {
            Item it;
            it.kind = Item::Building;
            it.type = o.type;
            it.group = o.group;
            it.iconFrame = o.iconFrame;
            it.cost = o.cost;
            out.push_back(it);
        }
        break;
    case Tab::Infantry:
    case Tab::Vehicles:
        for (const auto& o : w.buildableUnits(side)) {
            const auto& ut = T.units[o.type];
            if (specialBuildUnit(ut.specialBehavior) || (ut.isInfantry != 0) != (t == Tab::Infantry)) continue;
            out.push_back(unit(o));
        }
        break;
    case Tab::Special: {
        auto header = [&](Section s) {
            Item h;
            h.kind = Item::Header;
            h.section = s;
            out.push_back(h);
        };
        bool first = true;
        for (const auto& o : w.buildableUnits(side)) {
            if (!specialBuildUnit(T.units[o.type].specialBehavior)) continue;
            if (first) header(Section::Palace);
            first = false;
            out.push_back(unit(o));
        }
        const auto ups = upgradeList(w, side);
        if (!ups.empty()) header(Section::Upgrades);
        for (const auto& o : ups) {
            Item it;
            it.kind = Item::Upgrade;
            it.type = o.type;
            it.group = o.group;
            it.iconFrame = o.iconFrame;
            it.cost = o.cost;
            it.level = o.upgradeLevel;
            out.push_back(it);
        }
        if (w.starportOpen(side)) {
            header(Section::Starport);
            Item p;
            p.kind = Item::Purchase;
            out.push_back(p);
            p.kind = Item::Cancel;
            out.push_back(p);
            for (const auto& o : w.starportUnits(side)) {
                if (o.type < 0) continue;
                Item it;
                it.kind = Item::Port;
                it.type = o.type;
                it.iconFrame = o.iconFrame;
                it.cost = o.price;
                it.stock = o.stock;
                it.ordered = o.ordered;
                it.available = o.available;
                out.push_back(it);
            }
        }
        break;
    }
    }
    return out;
}

// --- drawing ---

void Sidebar::drawSlotIcon(const SDL_FRect& rc, int frame, bool greyed, const game::QueueState& q, int house,
                           UiSkin::Bezel st) {
    const Sprite* bright = sprites_.get(frame, house);
    const Sprite* grey = sprites_.get(frame, house, true);
    // The icon sits in a bezel: drop shadow / hover glow, the picture, then glass and steel rim.
    skin_.bezelUnder(rc, st);
    SDL_FRect in = skin_.bezelInner(rc);
    if (st == UiSkin::Bezel::Pressed) in.y += std::max(1.0f, std::round(skin_.k() * 0.5f));
    // Greyed exactly like the original sidebar (0x426e80 / Image__BlitTImage_4326B0); the building
    // or unit in production as the original clock wedge (bright from 12 o'clock up to progress).
    if (q.active && !q.ready && !greyed) skin_.clock(bright, grey, in, q.fraction);
    else skin_.sprite(greyed ? grey : bright, in);
    // A thin progress line along the bottom while it builds: bright leading spark when active,
    // muted pulsing amber when on hold.
    if (q.active && !q.ready && !greyed) {
        const float h = std::max(2.0f, skin_.px(1.5f));
        const SDL_FRect pb{in.x, in.y + in.h - h, in.w, h};
        skin_.fill(pb, Colour{0, 0, 0, 170});
        const float fillW = std::round(pb.w * std::clamp(q.fraction, 0.0f, 1.0f));
        const float pulse = 0.5f + 0.5f * std::sin(float(SDL_GetTicks()) * 0.012f);
        if (q.onHold) {
            skin_.fill({pb.x, pb.y, fillW, pb.h},
                       Colour{185, 138, 52, Uint8(std::clamp(int(140.0f + 65.0f * pulse), 0, 210))});
        } else {
            const Colour a = skin_.accent();
            skin_.fill({pb.x, pb.y, fillW, pb.h}, Colour{a.r, a.g, a.b, 255});
            if (fillW > 1.0f && fillW < pb.w) {
                const float sparkW = std::min(fillW, std::max(2.0f, skin_.px(3.0f)));
                const float sx = pb.x + fillW - sparkW;
                skin_.fill({sx, pb.y, sparkW, pb.h},
                           Colour{255, 248, 210, Uint8(std::clamp(int(180.0f + 75.0f * pulse), 0, 255))});
                if (pb.y > in.y) {
                    skin_.fill({sx + sparkW * 0.35f, pb.y - 1.0f, std::max(1.0f, sparkW * 0.65f), 1.0f},
                               Colour{255, 232, 160, Uint8(std::clamp(int(110.0f + 90.0f * pulse), 0, 200))});
                }
            }
        }
    }
    skin_.bezelOver(rc, st);
}

// Ready / Hold (Display__DrawNormalSideBarMenu): in the original pulsing green (r = b = 20 + t,
// g = 210 + t, t 0..40 per drawn frame), centred on a dark pill, the slot framed in the same colour.
// When `flash > 0` (just became READY), adds a brief bright edge flash and subtle pill micro-bounce.
void Sidebar::drawReadyText(const SDL_FRect& slot, const char* text, float flash, bool sheen) {
    const SDL_FRect rc = skin_.bezelInner(slot);
    const int t = int(SDL_GetTicks() / 16 % 41);
    const Colour c{Uint8(20 + t), Uint8(210 + t), Uint8(20 + t), 255};
    const float one = std::max(1.0f, std::round(skin_.k() * 0.75f));
    skin_.outline(rc, c, one);
    if (flash > 0.0f) {
        const float expand = (1.0f - flash) * skin_.px(2.5f);
        const SDL_FRect glow{rc.x - expand, rc.y - expand, rc.w + 2 * expand, rc.h + 2 * expand};
        skin_.outline(glow, Colour{170, 255, 140, Uint8(std::clamp(int(flash * 220), 0, 220))},
                      std::max(1.0f, skin_.px(1.5f)));
        skin_.fill(rc, Colour{160, 255, 140, Uint8(std::clamp(int(flash * 75), 0, 75))});
    }
    // Periodic diagonal sheen sweep across READY icons only (never HOLD).
    const Uint64 nowMs = SDL_GetTicks();
    const float cycle = float(nowMs % 2400u) / 2400.0f;
    const float sweepT = !sheen ? -1.0f : (flash > 0.0f ? (1.0f - flash) : (cycle < 0.24f ? cycle / 0.24f : -1.0f));
    if (sweepT >= 0.0f && sweepT <= 1.0f) {
        const float slant = rc.h * 0.42f;
        const float bandW = rc.w * 0.26f;
        const float xStart = rc.x - slant - bandW + sweepT * (rc.w + slant + bandW * 2.0f);
        const float a = std::sin(sweepT * 3.14159265f) * (flash > 0.0f ? 0.42f : 0.24f);
        const SDL_FColor sc{0.85f, 1.0f, 0.80f, a};
        SDL_Rect prevClip{};
        const bool hadClip = SDL_RenderClipEnabled(skin_.renderer());
        if (hadClip) SDL_GetRenderClipRect(skin_.renderer(), &prevClip);
        const SDL_Rect innerClip{int(std::floor(rc.x)), int(std::floor(rc.y)),
                                 int(std::ceil(rc.w)), int(std::ceil(rc.h))};
        SDL_Rect clipped = innerClip;
        if (hadClip) SDL_GetRectIntersection(&prevClip, &innerClip, &clipped);
        SDL_SetRenderClipRect(skin_.renderer(), &clipped);
        SDL_SetRenderDrawBlendMode(skin_.renderer(), SDL_BLENDMODE_BLEND);
        const SDL_Vertex v[4] = {
            {{xStart + slant, rc.y}, sc, {0, 0}},
            {{xStart + slant + bandW, rc.y}, sc, {0, 0}},
            {{xStart + bandW, rc.y + rc.h}, sc, {0, 0}},
            {{xStart, rc.y + rc.h}, sc, {0, 0}},
        };
        constexpr int idx[6] = {0, 1, 2, 0, 2, 3};
        SDL_RenderGeometry(skin_.renderer(), nullptr, v, 4, idx, 6);
        SDL_SetRenderClipRect(skin_.renderer(), hadClip ? &prevClip : nullptr);
    }
    const float bounce = flash > 0.0f ? std::sin(flash * 3.14159265f) * skin_.px(2.2f) : 0.0f;
    const float ts = skin_.ts();
    const float tw = skin_.textW(text, ts, true), th = skin_.textH(ts);
    const SDL_FRect back{std::round(rc.x + (rc.w - tw) / 2 - skin_.px(4)),
                         std::round(rc.y + rc.h * 0.36f - th / 2 - skin_.px(1) - bounce),
                         std::round(tw + skin_.px(8)), std::round(th + skin_.px(2))};
    skin_.fill(back, Colour{0, 0, 0, 170});
    skin_.label(text, back.x + skin_.px(4), back.y + skin_.px(1), c, ts, true);
}

// Not original (extended production queue, re/notes/economy.md §10): a badge at the icon's
// top-left with the queued count, or an infinity mark (a lemniscate).
void Sidebar::drawQueueCount(const SDL_FRect& slot, const game::AutoQueueState& st, float pop) {
    const SDL_FRect rc = skin_.bezelInner(slot);
    const float ts = skin_.ts(), th = skin_.textH(ts);
    const std::string n = std::to_string(st.count);
    const float bw = st.infinite ? th * 1.7f : skin_.textW(n, ts, true) + skin_.px(6), bh = th + skin_.px(1);
    const float pad = pop > 0.0f ? std::round(pop * skin_.px(1.5f)) : 0.0f;
    const SDL_FRect badge{rc.x + skin_.px(2) - pad, rc.y + skin_.px(2) - pad, std::round(bw) + 2 * pad, std::round(bh) + 2 * pad};
    skin_.fill(badge, Colour{0, 0, 0, 190});
    const Colour rim = pop > 0.0f ? Colour{255, 240, 180, 255} : UiSkin::kGold;
    skin_.outline(badge, rim, std::max(1.0f, std::round(skin_.k() * (0.6f + 0.5f * pop))));
    if (!st.infinite) {
        skin_.label(n, badge.x + pad + skin_.px(3), badge.y + pad + skin_.px(0.5f), rim, ts, true);
        return;
    }
    const float cx = badge.x + badge.w / 2, cy = badge.y + badge.h / 2, a = bw * 0.38f;
    constexpr int kN = 48;
    SDL_FPoint pts[kN + 1];
    SDL_SetRenderDrawColor(skin_.renderer(), rim.r, rim.g, rim.b, 255);
    for (float o : {-0.5f, 0.0f, 0.5f}) {
        for (int i = 0; i <= kN; ++i) {
            const float t = float(i) * 6.2831853f / kN, sn = std::sin(t), d = 1 + sn * sn;
            pts[i] = {cx + a * std::cos(t) / d, cy + o + a * 1.15f * sn * std::cos(t) / d};
        }
        SDL_RenderLines(skin_.renderer(), pts, kN + 1);
    }
}

// Not original (render/afford_eta.hpp): when the remaining cost of an icon exceeds the credits, a
// thin amber bar along the icon's bottom shows the share the credits cover, and the top-right
// corner shows the time the recent income needs for the rest ("~14s"), or the missing amount
// when nothing comes in.
void Sidebar::drawShortfall(const SDL_FRect& slot, int remainingCost, int credits) {
    if (incomePerMin < 0) return;
    const AffordEta eta = affordEta(remainingCost, credits, incomePerMin);
    if (eta.shortfall <= 0) return;
    const SDL_FRect ir = skin_.bezelInner(slot);
    const float covered = std::clamp(float(remainingCost - eta.shortfall) / float(remainingCost), 0.0f, 1.0f);
    const float bh = std::max(2.0f, skin_.px(2));
    skin_.fill({ir.x, ir.y + ir.h - bh, ir.w, bh}, Colour{60, 20, 10, 200});
    if (covered > 0) skin_.fill({ir.x, ir.y + ir.h - bh, std::round(ir.w * covered), bh}, Colour{240, 170, 60, 230});
    std::string s;
    if (eta.seconds < 0) s = "-$" + std::to_string(eta.shortfall);
    else if (eta.seconds < 100) s = trf("~%ds", eta.seconds);
    else s = trf("~%dm", (eta.seconds + 59) / 60);
    const float ts = skin_.ts() * 0.85f, tw = skin_.textW(s, ts, true), th = skin_.textH(ts);
    const float x = ir.x + ir.w - tw - skin_.px(2), y = ir.y + skin_.px(1);
    skin_.fill({std::round(x - skin_.px(2)), std::round(y), std::round(tw + skin_.px(4)), std::round(th)}, Colour{0, 0, 0, 160});
    skin_.label(s, x, y, eta.seconds < 0 ? Colour{255, 110, 80, 255} : Colour{255, 200, 110, 255}, ts, true);
}

void Sidebar::drawItem(const Item& it, const game::World& w, int side, bool hover) {
    const int house = w.sides()[side].house;
    const Uint64 now = SDL_GetTicks();
    const int animKey = itemAnimKey(it.kind, it.type);
    const float pop = clickPopFor(animKey, now);
    const float shakeX = shakeOffsetFor(animKey, now);
    SDL_FRect rc = it.rc;
    rc.x += shakeX;
    if (pop > 0.0f && (it.kind == Item::Building || it.kind == Item::Unit || it.kind == Item::Upgrade || it.kind == Item::Port)) {
        const float shrinkX = rc.w * 0.03f * pop;
        const float shrinkY = rc.h * 0.03f * pop;
        rc = {rc.x + shrinkX, rc.y + shrinkY, rc.w - 2 * shrinkX, rc.h - 2 * shrinkY};
    }
    const SDL_FRect ir = skin_.bezelInner(rc);  // the picture inside the bezel
    const float ts = skin_.ts() * 0.92f;
    using B = UiSkin::Bezel;
    using S = UiSkin::State;
    const B bz = hover ? (pressed_ ? B::Pressed : B::Hot) : B::Normal;
    auto cornerText = [&](const std::string& s, bool right, bool bottom, Colour c) {
        const float tw = skin_.textW(s, ts, true), th = skin_.textH(ts);
        const float x = right ? ir.x + ir.w - tw - skin_.px(2) : ir.x + skin_.px(2);
        const float y = bottom ? ir.y + ir.h - th - skin_.px(1) : ir.y + skin_.px(1);
        skin_.fill({std::round(x - skin_.px(2)), std::round(y), std::round(tw + skin_.px(4)), std::round(th)}, Colour{0, 0, 0, 140});
        skin_.label(s, x, y, c, ts, true);
    };
    switch (it.kind) {
    case Item::Header: {
        // Section title with house-colour rules either side.
        const char* title = tr(it.section == Section::Upgrades ? "UPGRADES" : it.section == Section::Starport ? "STARPORT" : "PALACE");
        const float sc = skin_.ts();
        const float tw = skin_.textW(title, sc, true), cy = std::round(rc.y + rc.h / 2);
        const float tx = std::round(rc.x + (rc.w - tw) / 2);
        const Colour a = skin_.accent();
        const float t = std::max(1.0f, std::round(skin_.k() * 0.6f));
        skin_.fill({rc.x + skin_.px(2), cy, tx - skin_.px(5) - rc.x - skin_.px(2), t}, Colour{a.r, a.g, a.b, 200});
        skin_.fill({tx + tw + skin_.px(5), cy, rc.x + rc.w - skin_.px(2) - (tx + tw + skin_.px(5)), t}, Colour{a.r, a.g, a.b, 200});
        skin_.label(title, tx, rc.y + (rc.h - skin_.textH(sc)) / 2, UiSkin::kGold, sc, true);
        return;
    }
    case Item::Purchase: {
        const bool ok = w.starportPickedTotal(side) > 0 && !w.starportBusy(side);
        skin_.button(rc, UiSkin::Icon::Starport, !ok ? S::Disabled : hover ? (pressed_ ? S::Pressed : S::Hot) : S::Normal, tr("PURCHASE"));
        return;
    }
    case Item::Cancel: {
        const bool busy = w.starportBusy(side), picked = w.starportPickedTotal(side) > 0;
        const std::string status = busy ? std::string(tr("FRIGATE ON ITS WAY")) : std::string(tr("ORDER")) + " $" + std::to_string(w.starportOrderValue(side));
        skin_.label(status, rc.x + skin_.px(3), rc.y + (rc.h - skin_.lineH()) / 2, busy ? UiSkin::kWarn : UiSkin::kSand);
        const SDL_FRect cr{rc.x + rc.w - skin_.px(46), rc.y, skin_.px(46), rc.h};
        skin_.button(cr, UiSkin::Icon::None, !picked ? S::Disabled : hover ? S::Hot : S::Normal, tr("CANCEL"));
        return;
    }
    case Item::Building: {
        const game::QueueState bq = w.buildingQueue(side);
        game::QueueState q;
        if (bq.active && bq.type == it.type) q = bq;
        drawSlotIcon(rc, it.iconFrame, buildingIconGreyed(bq, it.type), q, house, bz);
        cornerText(std::to_string(it.cost), true, true, UiSkin::kGold);
        int plannedCount = 0;
        for (const auto& p : w.buildPlans())
            if (p.side == side && p.type == it.type) ++plannedCount;
        if (plannedCount > 0) {
            const float pPulse = 0.5f + 0.5f * std::sin(float(now) * 0.008f);
            const std::string tag = plannedCount > 1 ? trf("PLAN x%d", plannedCount) : std::string(tr("PLAN"));
            cornerText(tag, false, false, Colour{Uint8(120 + 60 * pPulse), Uint8(205 + 45 * pPulse), 255, 255});
            skin_.outline(ir, Colour{110, 200, 255, Uint8(std::clamp(int(80.0f + 110.0f * pPulse), 0, 195))},
                          std::max(1.0f, skin_.px(1.0f)));
        }
        if (!q.ready && !buildingIconGreyed(bq, it.type)) drawShortfall(rc, q.active ? q.cost - q.paid : it.cost, w.spendableCredits(side));
        const float flash = readyFlashFor(animKey, q.ready, now);
        if (q.ready) drawReadyText(rc, tr("READY"), flash, true);
        else if (q.onHold) drawReadyText(rc, tr("HOLD"));
        break;
    }
    case Item::Unit: {
        const auto queues = w.unitQueues(side);
        const game::QueueState* mine = nullptr;
        const bool busy = unitIconBusy(w, queues, it.type, &mine);
        const bool special = specialBuildUnit(w.rules().templates->bin.units[it.type].specialBehavior);
        const game::QueueState q = w.unitQueueFor(side, it.type);
        drawSlotIcon(rc, it.iconFrame, busy && !mine && (!extendedQueue || special), q, house, bz);
        if (!special) cornerText(std::to_string(it.cost), true, true, UiSkin::kGold);
        if (!special && !(q.active && q.ready)) drawShortfall(rc, q.active ? q.cost - q.paid : it.cost, w.spendableCredits(side));
        if (special && q.active && !q.ready && q.fraction >= 0.85f) {
            // Accelerating countdown pulse during the final 15% of superweapon charge.
            const float near = std::clamp((q.fraction - 0.85f) / 0.15f, 0.0f, 1.0f);
            const float freq = 0.008f + 0.018f * near;
            const float p = 0.5f + 0.5f * std::sin(float(now) * freq);
            const Colour ac = skin_.accent();
            skin_.outline(ir, Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int((80.0f + 170.0f * p) * (0.4f + 0.6f * near)), 0, 255))},
                          std::max(1.0f, skin_.px(1.2f + 0.6f * near)));
        }
        const float flash = readyFlashFor(animKey, q.active && q.ready, now);
        if (q.active && q.ready) {
            drawReadyText(rc, tr("READY"), flash, true);
            if (special && flash > 0.0f) {
                // Expanding shockwave ring radiating from the newly ready superweapon icon.
                const float u = 1.0f - flash;
                const float ease = 1.0f - (1.0f - u) * (1.0f - u);
                const float cx = ir.x + ir.w * 0.5f, cy = ir.y + ir.h * 0.5f;
                const float rad = std::min(ir.w, ir.h) * (0.22f + 0.55f * ease);
                const Colour ac = skin_.accent();
                SDL_FPoint ring[25];
                for (int ri = 0; ri <= 24; ++ri) {
                    const float a = float(ri) * 6.2831853f / 24.0f;
                    ring[ri] = {cx + rad * std::cos(a), cy + rad * std::sin(a)};
                }
                SDL_SetRenderDrawBlendMode(skin_.renderer(), SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(skin_.renderer(), ac.r, ac.g, ac.b, Uint8(std::clamp(int(flash * 235.0f), 0, 235)));
                SDL_RenderLines(skin_.renderer(), ring, 25);
            }
        } else if (q.active && q.onHold) drawReadyText(rc, tr("HOLD"));
        const game::AutoQueueState st = w.autoQueueFor(side, it.type);
        if (st.infinite || st.count > 1 || (extendedQueue && st.count == 1)) drawQueueCount(rc, st, pop);
        break;
    }
    case Item::Upgrade: {
        const game::QueueState uq = w.upgradeQueue(side);
        game::QueueState q;
        if (uq.active && uq.type == it.type) q = uq;
        drawSlotIcon(rc, it.iconFrame, uq.active && uq.type != it.type, q, house, bz);
        const std::string lvStr = trf("LV %d>%d", it.level, it.level + 1);
        const bool researching = q.active && !q.onHold;
        const float lvPulse = researching ? (0.5f + 0.5f * std::sin(float(now) * 0.01f)) : 0.0f;
        const Colour lvCol = researching
            ? Colour{Uint8(215 + 40 * lvPulse), Uint8(245 + 10 * lvPulse), Uint8(140 + 40 * lvPulse), 255}
            : Colour{200, 255, 180, 255};
        cornerText(lvStr, false, false, lvCol);
        if (researching) {
            // Subtle golden pulsing rim and a rightward-gliding progress chevron beside "LV X>Y".
            skin_.outline(rc, Colour{255, 224, 110, Uint8(std::clamp(int(95.0f + 125.0f * lvPulse), 0, 220))},
                          std::max(1.0f, skin_.px(1.2f)));
            const float lvW = skin_.textW(lvStr, ts, true);
            const float lvH = skin_.textH(ts);
            const float phase = std::fmod(float(now) * 0.0022f, 1.0f);
            const float ax = ir.x + skin_.px(4.5f) + lvW + phase * skin_.px(3.0f);
            const float ay = ir.y + skin_.px(1.0f) + lvH * 0.5f;
            const float tri = skin_.px(2.4f);
            const float ca = std::sin(phase * 3.14159265f);
            if (ax + tri < ir.x + ir.w - skin_.px(2.0f) && ca > 0.05f) {
                const SDL_FColor tc{1.0f, 0.88f, 0.42f, ca * 0.95f};
                SDL_Vertex tv[3] = {
                    {{ax - tri * 0.6f, ay - tri}, tc, {0, 0}},
                    {{ax + tri, ay}, tc, {0, 0}},
                    {{ax - tri * 0.6f, ay + tri}, tc, {0, 0}},
                };
                constexpr int tidx[3] = {0, 1, 2};
                SDL_SetRenderDrawBlendMode(skin_.renderer(), SDL_BLENDMODE_BLEND);
                SDL_RenderGeometry(skin_.renderer(), nullptr, tv, 3, tidx, 3);
            }
        }
        cornerText(std::to_string(it.cost), true, true, UiSkin::kGold);
        if (!(uq.active && uq.type != it.type)) drawShortfall(rc, q.active ? q.cost - q.paid : it.cost, w.spendableCredits(side));
        if (q.onHold) drawReadyText(rc, tr("HOLD"));
        break;
    }
    case Item::Port: {
        game::QueueState none;
        drawSlotIcon(rc, it.iconFrame, false, none, house, it.ordered ? B::Lit : !it.available ? B::Disabled : bz);
        if (!it.available) skin_.fill(ir, Colour{0, 0, 0, 140});
        if (it.ordered) cornerText("x" + std::to_string(it.ordered), true, false, UiSkin::kGood);
        cornerText(std::to_string(it.stock) + " " + tr("LEFT"), false, false, UiSkin::kSand);
        auto pit = std::find_if(portPrices_.begin(), portPrices_.end(),
                                [&](const PortPriceTrack& p) { return p.type == it.type; });
        const bool shifting = pit != portPrices_.end() && pit->deltaDir != 0 && pit->changedMs > 0 &&
                              now >= pit->changedMs && now - pit->changedMs < 2400;
        const float shiftFade = shifting ? std::clamp(1.0f - float(now - pit->changedMs) / 2400.0f, 0.0f, 1.0f) : 0.0f;
        const Colour priceCol = !shifting ? UiSkin::kGold
                              : pit->deltaDir < 0 ? Colour{135, 250, 130, 255}
                                                  : Colour{255, 130, 105, 255};
        const std::string costStr = std::to_string(it.cost);
        cornerText(costStr, true, true, priceCol);
        if (shifting) {
            // Crisp green downward (cheaper) or red upward (costlier) triangle beside the price.
            const float costW = skin_.textW(costStr, ts, true), costH = skin_.textH(ts);
            const float ax = ir.x + ir.w - costW - skin_.px(8.0f);
            const float ay = ir.y + ir.h - costH * 0.5f - skin_.px(1.0f);
            const float tri = skin_.px(3.2f);
            const float bob = std::sin(float(now) * 0.012f) * skin_.px(1.2f);
            const SDL_FColor tc = pit->deltaDir < 0 ? SDL_FColor{0.48f, 0.98f, 0.48f, shiftFade}
                                                    : SDL_FColor{1.0f, 0.42f, 0.32f, shiftFade};
            SDL_Vertex tv[3];
            if (pit->deltaDir < 0) {
                tv[0] = {{ax - tri, ay - tri * 0.6f + bob}, tc, {0, 0}};
                tv[1] = {{ax + tri, ay - tri * 0.6f + bob}, tc, {0, 0}};
                tv[2] = {{ax, ay + tri + bob}, tc, {0, 0}};
            } else {
                tv[0] = {{ax, ay - tri - bob}, tc, {0, 0}};
                tv[1] = {{ax - tri, ay + tri * 0.6f - bob}, tc, {0, 0}};
                tv[2] = {{ax + tri, ay + tri * 0.6f - bob}, tc, {0, 0}};
            }
            constexpr int tidx[3] = {0, 1, 2};
            SDL_SetRenderDrawBlendMode(skin_.renderer(), SDL_BLENDMODE_BLEND);
            SDL_RenderGeometry(skin_.renderer(), nullptr, tv, 3, tidx, 3);
            skin_.outline(ir,
                          pit->deltaDir < 0 ? Colour{120, 245, 120, Uint8(std::clamp(int(shiftFade * 175.0f), 0, 175))}
                                            : Colour{255, 110, 88, Uint8(std::clamp(int(shiftFade * 175.0f), 0, 175))},
                          std::max(1.0f, skin_.px(1.0f)));
        }
        break;
    }
    }
    if (shakeX != 0.0f) {
        const Uint64 age = now >= shakeMs_ ? now - shakeMs_ : 999;
        const float u = std::clamp(1.0f - float(age) / 260.0f, 0.0f, 1.0f);
        skin_.outline(rc, Colour{255, 92, 68, Uint8(std::clamp(int(u * 235.0f), 0, 235))},
                      std::max(1.0f, skin_.px(1.3f)));
    }
    const float cancelF = cancelFlashFor(animKey, now);
    if (cancelF > 0.0f) {
        const float barH = std::max(2.0f, skin_.px(2.0f));
        skin_.fill(ir, Colour{255, 64, 48, Uint8(std::clamp(int(cancelF * 65.0f), 0, 65))});
        skin_.fill({ir.x, ir.y + ir.h - barH, std::round(ir.w * cancelF), barH},
                   Colour{255, 88, 66, Uint8(std::clamp(int(cancelF * 235.0f), 0, 235))});
        skin_.outline(rc, Colour{255, 96, 72, Uint8(std::clamp(int(cancelF * 230.0f), 0, 230))},
                      std::max(1.0f, skin_.px(1.3f)));
    }
    // Golden "NEW UNLOCK" rim + gentle pulse when a tech/building unlocks this card.
    const float unlockF = unlockGlowFor(animKey, now);
    if (unlockF > 0.0f) {
        const float pulse = 0.5f + 0.5f * std::sin(float(now) * 0.011f);
        skin_.fill(ir, Colour{255, 224, 110, Uint8(std::clamp(int((20.0f + 42.0f * pulse) * unlockF), 0, 75))});
        skin_.outline(rc, Colour{255, 226, 120, Uint8(std::clamp(int((145.0f + 110.0f * pulse) * unlockF), 0, 255))},
                      std::max(1.0f, skin_.px(1.4f)));
    }
}

void Sidebar::drawPower(unsigned actualPercent, unsigned previewPercent, float dt) {
    // The original's power bar (FUN_00425860): the bottom min(percent, 200) / 200 filled in red
    // (< 51 %), yellow (< 100 %) or green; here a modern meter with a tick at 100 %,
    // smoothly interpolated, plus a pulsing delta preview segment when hovering a building card.
    const float target = float(std::min(200u, actualPercent));
    if (shownPower_ < 0.0f || dt <= 0.0f) {
        shownPower_ = target;
    } else {
        const float alpha = 1.0f - std::exp(-dt / 0.08f);
        shownPower_ += (target - shownPower_) * alpha;
        if (std::abs(target - shownPower_) < 0.25f) shownPower_ = target;
    }
    const Colour c = shownPower_ < 51.0f ? Colour{230, 70, 50, 255}
                   : shownPower_ < 100.0f ? Colour{240, 200, 60, 255}
                                          : Colour{90, 220, 90, 255};
    skin_.meter(power_, shownPower_ / 200.0f, c, 0.5f);
    const Uint64 now = SDL_GetTicks();
    if (previewPercent != actualPercent) {
        const float pulse = 0.5f + 0.5f * std::sin(float(now) * 0.011f);
        const float curFrac = std::clamp(shownPower_ / 200.0f, 0.0f, 1.0f);
        const float actualFrac = std::clamp(float(std::min(200u, actualPercent)) / 200.0f, 0.0f, 1.0f);
        const float prevFrac = std::clamp(float(std::min(200u, previewPercent)) / 200.0f, 0.0f, 1.0f);
        const float animPrevFrac = std::clamp(curFrac + (prevFrac - actualFrac), 0.0f, 1.0f);
        const float yCur = power_.y + power_.h * (1.0f - curFrac);
        const float yPrev = power_.y + power_.h * (1.0f - animPrevFrac);
        const float in = std::max(1.0f, skin_.px(1.0f));
        const float segW = std::max(1.0f, power_.w - 2.0f * in);
        if (previewPercent > actualPercent) {
            // Power producer (e.g. Windtrap): pulsing bright green gain segment above current fill.
            if (yCur > yPrev) {
                skin_.fill({power_.x + in, yPrev, segW, std::max(2.0f, yCur - yPrev)},
                           Colour{120, 255, 145, Uint8(std::clamp(int(120.0f + 120.0f * pulse), 0, 240))});
            }
        } else {
            // Power consumer: pulsing amber/red loss segment inside current fill.
            const bool dropsLow = previewPercent < 100 && actualPercent >= 100;
            const Colour dc = dropsLow ? Colour{255, 72, 52, Uint8(std::clamp(int(145.0f + 105.0f * pulse), 0, 250))}
                                       : Colour{255, 192, 64, Uint8(std::clamp(int(115.0f + 110.0f * pulse), 0, 225))};
            if (yPrev > yCur) {
                skin_.fill({power_.x + in, yCur, segW, std::max(2.0f, yPrev - yCur)}, dc);
            }
            if (dropsLow) {
                const SDL_FRect halo{power_.x - 1.0f, power_.y - 1.0f, power_.w + 2.0f, power_.h + 2.0f};
                skin_.outline(halo, Colour{255, 84, 56, Uint8(std::clamp(int(110.0f + 140.0f * pulse), 0, 250))},
                              std::max(1.0f, skin_.px(1.3f)));
            }
        }
    }
    if (actualPercent < 100) {
        const float pulse = 0.5f + 0.5f * std::sin(float(now) * 0.008f);
        const Colour warn = actualPercent < 51 ? Colour{255, 80, 56, Uint8(70 + 145 * pulse)}
                                               : Colour{255, 200, 64, Uint8(55 + 125 * pulse)};
        const SDL_FRect halo{power_.x - 1.0f, power_.y - 1.0f, power_.w + 2.0f, power_.h + 2.0f};
        skin_.outline(halo, warn, std::max(1.0f, skin_.px(1.0f)));
    }
    // Brownout flicker when dropping below 100% power; upward energy sweep when power is restored.
    if (powerTransitionMs_ > 0 && now >= powerTransitionMs_) {
        const Uint64 age = now - powerTransitionMs_;
        if (powerTransitionToLow_ && age < 560) {
            const float u = float(age) / 560.0f;
            const float flicker = (std::sin(u * 38.0f) > -0.15f) ? (1.0f - u) : 0.15f * (1.0f - u);
            skin_.fill(power_, Colour{255, 110, 48, Uint8(std::clamp(int(flicker * 135.0f), 0, 135))});
        } else if (!powerTransitionToLow_ && age < 440) {
            const float u = float(age) / 440.0f;
            const float ease = 1.0f - (1.0f - u) * (1.0f - u);
            const float bandH = std::max(skin_.px(10), power_.h * 0.18f);
            const float bandY = power_.y + power_.h * (1.0f - ease) - bandH * 0.5f;
            const float y0 = std::max(power_.y, bandY);
            const float y1 = std::min(power_.y + power_.h, bandY + bandH);
            if (y1 > y0) {
                skin_.fill({power_.x, y0, power_.w, y1 - y0},
                           Colour{165, 255, 175, Uint8(std::clamp(int((1.0f - u) * 210.0f), 0, 210))});
            }
            const SDL_FRect halo{power_.x - 1.0f, power_.y - 1.0f, power_.w + 2.0f, power_.h + 2.0f};
            skin_.outline(halo, Colour{130, 255, 150, Uint8(std::clamp(int((1.0f - u) * 220.0f), 0, 220))},
                          std::max(1.0f, skin_.px(1.2f)));
        }
    }
}

void Sidebar::drawTabs(const game::World& w, int side, float mouseX, float mouseY,
                       const std::array<std::vector<Item>, 4>& tabItems) {
    static const UiSkin::Icon kIcons[4] = {UiSkin::Icon::Buildings, UiSkin::Icon::Infantry, UiSkin::Icon::Vehicles,
                                           UiSkin::Icon::Special};
    const game::QueueState bq = w.buildingQueue(side);
    const auto queues = w.unitQueues(side);
    const auto& T = w.rules().templates->bin;
    for (int i = 0; i < 4; ++i) {
        const Tab t = Tab(i);
        const bool empty = tabItems[i].empty();
        const SDL_FRect rc = tabRc_[i];
        const bool sel = t == tab_;
        const bool hot = !sel && !empty && inRect(rc, mouseX, mouseY);
        // A segmented control: the selected segment lit in the house colour.
        using S = UiSkin::State;
        skin_.button(rc, kIcons[i], sel ? S::Lit : empty ? S::Disabled : hot ? S::Hot : S::Normal);
        // Progress line of the tab's running production and a badge with the ready count.
        int ready = 0;
        float progress = -1;
        if (t == Tab::Buildings && bq.active) {
            if (bq.ready) ++ready;
            else progress = bq.fraction;
        }
        if (t == Tab::Infantry || t == Tab::Vehicles || t == Tab::Special) {
            for (const auto& q : queues) {
                const auto& ut = T.units[q.type];
                const bool sp = specialBuildUnit(ut.specialBehavior);
                const Tab qt = sp ? Tab::Special : ut.isInfantry ? Tab::Infantry : Tab::Vehicles;
                if (qt != t) continue;
                if (sp && q.ready) ++ready;
                else if (!q.ready && progress < 0) progress = q.fraction;
            }
        }
        if (t == Tab::Special) {
            const game::QueueState uq = w.upgradeQueue(side);
            if (uq.active && !uq.onHold && progress < 0) progress = uq.fraction;
        }
        if (progress >= 0) {
            const float h = std::max(2.0f, skin_.px(1.5f));
            const SDL_FRect pb{rc.x + skin_.px(4), rc.y + rc.h - h - skin_.px(2), rc.w - skin_.px(8), h};
            skin_.fill(pb, Colour{0, 0, 0, 200});
            const Colour a = skin_.accent();
            skin_.fill({pb.x, pb.y, std::round(pb.w * progress), pb.h}, Colour{a.r, a.g, a.b, 255});
        }
        if (ready > 0) {
            const std::string n = std::to_string(ready);
            const float ts = skin_.ts() * 0.9f, th = skin_.textH(ts);
            const float bw = std::max(th, skin_.textW(n, ts, true) + skin_.px(4));
            const SDL_FRect b{std::round(rc.x + rc.w - bw + skin_.px(2)), std::round(rc.y - skin_.px(3)), std::round(bw), std::round(th)};
            const int pulse = int(SDL_GetTicks() / 16 % 41);
            skin_.fill({b.x - 1, b.y - 1, b.w + 2, b.h + 2}, Colour{10, 30, 6, 255});
            skin_.fill(b, Colour{Uint8(30 + pulse), Uint8(170 + pulse), Uint8(30 + pulse), 255});
            skin_.label(n, b.x + (b.w - skin_.textW(n, ts, true)) / 2, b.y, Colour{255, 255, 255, 255}, ts, true);
        } else if (!sel && tabHasFreshUnlock(t, SDL_GetTicks())) {
            // Pulsing gold dot on another tab when new tech/units have just unlocked there.
            const float p = 0.5f + 0.5f * std::sin(float(SDL_GetTicks()) * 0.012f);
            const float dot = std::max(4.0f, std::round(skin_.px(4.5f)));
            const SDL_FRect db{std::round(rc.x + rc.w - dot - skin_.px(1.0f)), std::round(rc.y + skin_.px(1.0f)), dot, dot};
            skin_.fill({db.x - 1, db.y - 1, db.w + 2, db.h + 2}, Colour{24, 16, 6, 220});
            skin_.fill(db, Colour{255, Uint8(210 + 40 * p), Uint8(90 + 70 * p), 255});
        }
    }
    // Sliding accent bar beneath the active tab.
    if (tabIndicatorX_ >= 0.0f) {
        const SDL_FRect activeRc = tabRc_[int(tab_)];
        const float barH = std::max(2.0f, skin_.px(2.0f));
        const Colour a = skin_.accent();
        const float minX = tabRc_[0].x;
        const float maxX = tabRc_[3].x;
        const float drawX = std::clamp(tabIndicatorX_, minX - skin_.px(2), maxX + skin_.px(2));
        skin_.fill({std::round(drawX + skin_.px(2)), std::round(activeRc.y + activeRc.h + skin_.px(1)),
                    std::round(activeRc.w - skin_.px(4)), barH},
                   Colour{a.r, a.g, a.b, 235});
    }
}

SDL_FRect Sidebar::arrowRect(int i) const {
    const float w = std::floor((tray_.w - skin_.px(4)) / 2);
    return {std::round(tray_.x + i * (w + skin_.px(4))), footer_.y + skin_.px(3), w, footer_.h - skin_.px(6)};
}

void Sidebar::drawFooter(float mouseX, float mouseY) {
    const int hot = arrowAt(mouseX, mouseY);
    const float maxS = std::max(0.0f, contentH_ - (tray_.h - skin_.px(6)));
    const float s = scrollTarget_[int(tab_)];
    using S = UiSkin::State;
    for (int i = 0; i < 2; ++i) {
        const bool can = i == 0 ? s > 0 : s < maxS - 0.5f;
        skin_.button(arrowRect(i), i == 0 ? UiSkin::Icon::Up : UiSkin::Icon::Down,
                     !can ? S::Disabled : pressedArrow_ == i ? S::Pressed : hot == i ? S::Hot : S::Normal);
    }
}

int Sidebar::arrowAt(float x, float y) const {
    for (int i = 0; i < 2; ++i)
        if (inRect(arrowRect(i), x, y)) return i;
    return -1;
}

void Sidebar::draw(const SDL_FRect& area, const game::World& w, int side, float mouseX, float mouseY) {
    area_ = area;
    const Uint64 now = SDL_GetTicks();
    const float dt = lastDrawMs_ == 0 ? 0.0f : std::clamp(float(now >= lastDrawMs_ ? now - lastDrawMs_ : 0) * 0.001f, 0.0f, 0.05f);
    lastDrawMs_ = now;
    // Prune READY tracks based on actual queue state rather than slot visibility so scrolling or
    // switching tabs does not replay the completion flash.
    {
        const game::QueueState bq = w.buildingQueue(side);
        const auto uqs = w.unitQueues(side);
        readyTracks_.erase(
            std::remove_if(readyTracks_.begin(), readyTracks_.end(), [&](const ReadyTrack& tr) {
                if (bq.active && bq.ready && tr.key == itemAnimKey(Item::Building, bq.type)) return false;
                for (const auto& q : uqs)
                    if (q.active && q.ready && tr.key == itemAnimKey(Item::Unit, q.type)) return false;
                return true;
            }),
            readyTracks_.end());
    }
    const float k = skin_.k();
    footer_ = SDL_FRect{area.x, area.y + area.h - skin_.px(26), area.w, skin_.px(26)};
    // The column background is the command panel's; a fine groove separates the sections.
    skin_.fill({area.x + skin_.px(6), area.y, area.w - skin_.px(12), std::max(1.0f, std::round(k * 0.6f))}, Colour{0, 0, 0, 140});
    skin_.fill({area.x + skin_.px(6), area.y + std::max(1.0f, std::round(k * 0.6f)), area.w - skin_.px(12), 1}, Colour{255, 240, 210, 30});

    // Power meter along the left edge.
    power_ = SDL_FRect{area.x + skin_.px(4), area.y + skin_.px(4), skin_.px(7), footer_.y - skin_.px(2) - (area.y + skin_.px(4))};
    const auto actualPowerPercent = w.economy(side).powerPercent;
    const int actualLow = actualPowerPercent < 100 ? 1 : 0;
    if (lastPowerSide_ != side) {
        lastPowerSide_ = side;
        lastActualLowPower_ = actualLow;
        powerTransitionMs_ = 0;
    } else if (lastActualLowPower_ != actualLow) {
        lastActualLowPower_ = actualLow;
        powerTransitionMs_ = now;
        powerTransitionToLow_ = (actualLow == 1);
    }
    auto powerPercent = actualPowerPercent;

    // Build all four tab item lists once per frame and share across tab state, unlocks, and layout.
    std::array<std::vector<Item>, 4> tabItems;
    for (int i = 0; i < 4; ++i) tabItems[i] = items(Tab(i), w, side);

    // Tabs: pick the first tab with something in it when the current one is empty.
    if (tabItems[int(tab_)].empty()) {
        for (int i = 0; i < 4; ++i)
            if (!tabItems[i].empty()) { tab_ = Tab(i); break; }
    }
    if (tab_ != Tab::Special) section_ = Section::None;
    const float tabsX = area.x + skin_.px(15), tabsW = skin_.px(141), tabGap = skin_.px(2);
    const float tabW = std::floor((tabsW - 3 * tabGap) / 4);
    for (int i = 0; i < 4; ++i)
        tabRc_[i] = SDL_FRect{std::round(tabsX + i * (tabW + tabGap)), area.y + skin_.px(5), tabW, skin_.px(22)};
    const float targetTabX = tabRc_[int(tab_)].x;
    if (tabIndicatorX_ < 0.0f || dt <= 0.0f) {
        tabIndicatorX_ = targetTabX;
        tabIndicatorVel_ = 0.0f;
    } else {
        // Substepped underdamped spring (stable even at 20 FPS / dt = 0.05 s).
        constexpr float kStiffness = 520.0f;
        constexpr float kDamping = 34.0f;
        constexpr float kMaxStep = 0.008f;
        float rem = dt;
        while (rem > 0.0f) {
            const float step = std::min(rem, kMaxStep);
            const float accel = (targetTabX - tabIndicatorX_) * kStiffness - tabIndicatorVel_ * kDamping;
            tabIndicatorVel_ += accel * step;
            tabIndicatorX_ += tabIndicatorVel_ * step;
            rem -= step;
        }
        if (std::abs(targetTabX - tabIndicatorX_) < 0.35f && std::abs(tabIndicatorVel_) < 2.0f) {
            tabIndicatorX_ = targetTabX;
            tabIndicatorVel_ = 0.0f;
        }
    }
    tray_ = SDL_FRect{tabsX, area.y + skin_.px(31), tabsW, footer_.y - skin_.px(2) - (area.y + skin_.px(31))};
    skin_.well(tray_);
    updateUnlocks(tabItems, side, now);
    drawTabs(w, side, mouseX, mouseY, tabItems);

    // Grid layout (2 columns of 60:47 icons; headers / purchase rows span the tray).
    if (lastPortSide_ != side) {
        lastPortSide_ = side;
        portPrices_.clear();
    }
    // Track Starport CHOAM market prices regardless of active tab or scroll visibility.
    if (w.starportOpen(side)) {
        for (const auto& o : w.starportUnits(side)) {
            if (o.type < 0) continue;
            auto pit = std::find_if(portPrices_.begin(), portPrices_.end(),
                                    [&](const PortPriceTrack& p) { return p.type == o.type; });
            if (pit == portPrices_.end()) {
                portPrices_.push_back({o.type, o.price, 0, 0});
            } else if (pit->lastCost != o.price) {
                pit->deltaDir = o.price < pit->lastCost ? -1 : 1;
                pit->lastCost = o.price;
                pit->changedMs = now;
            }
        }
    }
    laid_ = std::move(tabItems[int(tab_)]);
    const float pad = skin_.px(4), gap = skin_.px(3);
    const SDL_FRect inner{tray_.x + pad, tray_.y + pad, tray_.w - 2 * pad, tray_.h - 2 * pad};
    const float cellW = std::floor((inner.w - gap) / 2), cellH = std::round(cellW * 47 / 60);
    rowPitch_ = cellH + gap;
    float y = 0;
    int col = 0;
    float jumpY = -1;
    for (auto& it : laid_) {
        const bool wide = it.kind == Item::Header || it.kind == Item::Purchase || it.kind == Item::Cancel;
        if (wide) {
            if (col) { y += rowPitch_; col = 0; }
            const float h = it.kind == Item::Header ? skin_.px(16) : it.kind == Item::Purchase ? skin_.px(22) : skin_.px(16);
            if (it.kind == Item::Header && it.section == section_ && jumpY < 0) jumpY = y;
            it.rc = {inner.x, y, inner.w, h};
            y += h + gap;
            continue;
        }
        it.rc = {inner.x + col * (cellW + gap), y, cellW, cellH};
        if (++col == 2) { col = 0; y += rowPitch_; }
    }
    if (col) y += rowPitch_;
    contentH_ = y;
    const int t = int(tab_);
    if (jumpPending_ && jumpY >= 0) scrollTarget_[t] = scroll_[t] = jumpY;
    jumpPending_ = false;
    scrollBy(0);  // clamp
    if (dt > 0.0f) {
        const float alpha = 1.0f - std::exp(-dt / 0.045f);
        scroll_[t] += (scrollTarget_[t] - scroll_[t]) * alpha;
        if (std::abs(scrollTarget_[t] - scroll_[t]) < 0.5f) scroll_[t] = scrollTarget_[t];
    } else {
        scroll_[t] = scrollTarget_[t];
    }
    const float s = scroll_[t];
    // Clip to the tray (bezel shadows may spill into its padding).
    const SDL_Rect clip{int(tray_.x + 1), int(tray_.y + 1), int(std::ceil(tray_.w - 2)), int(std::ceil(tray_.h - 2))};
    SDL_SetRenderClipRect(skin_.renderer(), &clip);
    // Empty slots below the list fill the tray.
    if (tab_ != Tab::Special || laid_.empty()) {
        const int rows = int(std::ceil((inner.h + s) / rowPitch_));
        const int used = int(laid_.size());
        for (int i = used; i < rows * 2; ++i) {
            const SDL_FRect rc{inner.x + (i % 2) * (cellW + gap), inner.y + (i / 2) * rowPitch_ - s, cellW, cellH};
            skin_.bezelUnder(rc, UiSkin::Bezel::Empty);
            skin_.bezelOver(rc, UiSkin::Bezel::Empty);
        }
    }
    const bool tabEntering = tabSwitchMs_ > 0 && now >= tabSwitchMs_ && now - tabSwitchMs_ < 200;
    const float tabAgeMs = tabEntering ? float(now - tabSwitchMs_) : 999.0f;
    for (auto& it : laid_) {
        it.rc.y += inner.y - s;
        if (tabEntering) {
            const int visRow = std::clamp(int(std::max(0.0f, (it.rc.y - inner.y) / std::max(1.0f, rowPitch_))), 0, 4);
            const float u = std::clamp((tabAgeMs - float(visRow) * 14.0f) / 130.0f, 0.0f, 1.0f);
            const float inv = 1.0f - u;
            it.rc.y += (inv * inv * inv) * skin_.px(5.0f);
        }
        if (it.rc.y + it.rc.h < inner.y || it.rc.y > inner.y + inner.h) continue;
        const bool hover = it.kind != Item::Header && it.kind != Item::Cancel && inRect(it.rc, mouseX, mouseY) &&
                           inRect(inner, mouseX, mouseY);
        if (hover && it.kind == Item::Building)
            powerPercent = w.economy(side).powerPercentAfter(w.rules().templates->bin.buildings[it.type].powerConsumption);
        drawItem(it, w, side, hover || (it.kind == Item::Cancel && inRect({it.rc.x + it.rc.w - skin_.px(46), it.rc.y, skin_.px(46), it.rc.h}, mouseX, mouseY)));
    }
    if (laid_.empty()) {
        const char* msg = tr("NOTHING TO BUILD");
        const float tw = skin_.textW(msg), tx = inner.x + (inner.w - tw) / 2, ty = inner.y + rowPitch_ / 2 - skin_.lineH() / 2;
        skin_.fill({std::round(tx - skin_.px(4)), std::round(ty - skin_.px(2)), std::round(tw + skin_.px(8)),
                    std::round(skin_.lineH() + skin_.px(4))}, Colour{6, 5, 4, 220});
        skin_.label(msg, tx, ty, UiSkin::kDim);
    }
    SDL_SetRenderClipRect(skin_.renderer(), nullptr);
    // Low-power brownout overlay and power-restored rim flash over the production tray.
    if (actualLow == 1 || (powerTransitionMs_ > 0 && now >= powerTransitionMs_ && now - powerTransitionMs_ < 560)) {
        const Uint64 age = (powerTransitionMs_ > 0 && now >= powerTransitionMs_) ? (now - powerTransitionMs_) : 9999;
        if (actualLow == 1) {
            float dimA = 24.0f;
            if (powerTransitionToLow_ && age < 560) {
                const float u = float(age) / 560.0f;
                const float glitch = (std::sin(u * 42.0f) > 0.0f) ? 1.0f : 0.25f;
                dimA += 58.0f * (1.0f - u) * glitch;
            }
            skin_.fill(tray_, Colour{22, 12, 6, Uint8(std::clamp(int(dimA), 0, 110))});
            // Subtle brownout scanlines across the recessed tray.
            const float step = std::max(3.0f, std::round(skin_.px(3)));
            const float drift = std::fmod(float(now) * 0.018f, step);
            const Uint8 lineA = (powerTransitionToLow_ && age < 560) ? 38 : 16;
            for (float sy = tray_.y + drift; sy < tray_.y + tray_.h - 1.0f; sy += step)
                skin_.fill({tray_.x + 1.0f, sy, tray_.w - 2.0f, 1.0f}, Colour{0, 0, 0, lineA});
        } else if (!powerTransitionToLow_ && age < 420) {
            const float u = float(age) / 420.0f;
            skin_.outline(tray_, Colour{120, 245, 140, Uint8(std::clamp(int((1.0f - u) * 165.0f), 0, 165))},
                          std::max(1.0f, skin_.px(1.2f)));
        }
    }
    drawPower(actualPowerPercent, powerPercent, dt);
    // Scroll hint: a soft shadow at the tray edge that has more content beyond it.
    if (s > 0) for (int i = 0; i < 4; ++i) skin_.fill({inner.x, inner.y + i * k, inner.w, k}, Colour{0, 0, 0, Uint8(120 - 30 * i)});
    if (s + inner.h < contentH_ - 1)
        for (int i = 0; i < 4; ++i) skin_.fill({inner.x, inner.y + inner.h - (i + 1) * k, inner.w, k}, Colour{0, 0, 0, Uint8(120 - 30 * i)});
    // Overscroll edge glow when bumping the top or bottom of a scrollable list.
    if (overscrollEdge_ != 0 && overscrollMs_ > 0 && now >= overscrollMs_ && now - overscrollMs_ < 220) {
        const float u = float(now - overscrollMs_) / 220.0f;
        const float fade = (1.0f - u) * (1.0f - u);
        const Colour ac = skin_.accent();
        for (int i = 0; i < 5; ++i) {
            const float stripA = fade * (1.0f - float(i) / 5.0f) * 150.0f;
            const float sy = overscrollEdge_ < 0 ? (inner.y + i * k) : (inner.y + inner.h - (i + 1) * k);
            skin_.fill({inner.x, sy, inner.w, k}, Colour{ac.r, ac.g, ac.b, Uint8(std::clamp(int(stripA), 0, 160))});
        }
    }
    drawFooter(mouseX, mouseY);
}

// --- input ---

SidebarAction Sidebar::click(float x, float y, int button, const game::World& w, int side) {
    if (!contains(x, y)) return {};
    const bool picked = w.starportPickedTotal(side) > 0;
    for (int i = 0; i < 4; ++i) {
        if (!inRect(tabRc_[i], x, y) || button != SDL_BUTTON_LEFT) continue;
        if (Tab(i) == tab_ || items(Tab(i), w, side).empty()) return {};
        const bool leaving = tab_ == Tab::Special;
        tab_ = Tab(i);
        tabSwitchMs_ = SDL_GetTicks();
        overscrollEdge_ = 0;
        section_ = Section::None;
        return leaving && picked ? SidebarAction{SidebarAction::StarportCancel} : SidebarAction{};
    }
    if (const int a = arrowAt(x, y); a >= 0) {
        pressedArrow_ = a;
        scrollBy(kArrowDir[a] * rowPitch_ * (button == SDL_BUTTON_RIGHT ? 3 : 1));  // right: a page
        return {};
    }
    if (!inRect(tray_, x, y)) return {};
    for (const auto& it : laid_) {
        if (!inRect(it.rc, x, y)) continue;
        pressed_ = button == SDL_BUTTON_LEFT;
        switch (it.kind) {
        case Item::Header: return {};
        case Item::Purchase:
            if (button == SDL_BUTTON_LEFT && picked && !w.starportBusy(side)) {
                if (w.spendableCredits(side) < w.starportOrderValue(side)) {
                    triggerShake(itemAnimKey(it.kind, it.type), true);
                }
                return {SidebarAction::StarportPurchase};
            }
            if (button == SDL_BUTTON_LEFT) triggerShake(itemAnimKey(it.kind, it.type), false);
            return {};
        case Item::Cancel:
            if (x >= it.rc.x + it.rc.w - skin_.px(46) && picked) return {SidebarAction::StarportCancel};
            return {};
        case Item::Port:
            if (w.starportBusy(side) || (button == SDL_BUTTON_LEFT && !it.available)) {
                // `available` reflects stock / frigate / 6-unit limit, not credits.
                triggerShake(itemAnimKey(it.kind, it.type), false);
                return {};
            }
            if (button == SDL_BUTTON_LEFT && w.spendableCredits(side) < w.starportOrderValue(side) + it.cost) {
                triggerShake(itemAnimKey(it.kind, it.type), true);
            } else {
                triggerClickPop(itemAnimKey(it.kind, it.type));
            }
            return {button == SDL_BUTTON_RIGHT ? SidebarAction::StarportUnpick : SidebarAction::StarportPick, it.type};
        case Item::Upgrade: {
            // Original page: left = GenerateUpgradePickOrder (starts it, or resumes it from hold),
            // right = GenerateUpgradeCancelOrder for that type (hold, then cancel).
            const game::QueueState uq = w.upgradeQueue(side);
            if (button == SDL_BUTTON_RIGHT) {
                if (uq.active && uq.type == it.type) {
                    if (uq.onHold) triggerCancelFlash(itemAnimKey(it.kind, it.type));
                    else triggerClickPop(itemAnimKey(it.kind, it.type));
                }
                return uq.active && uq.type == it.type ? SidebarAction{SidebarAction::CancelUpgrade, it.type} : SidebarAction{};
            }
            if (uq.active && uq.type != it.type) {
                triggerShake(itemAnimKey(it.kind, it.type));
                return {};
            }
            if (w.spendableCredits(side) <= 0 && !uq.active) triggerShake(itemAnimKey(it.kind, it.type), true);
            else triggerClickPop(itemAnimKey(it.kind, it.type));
            return {SidebarAction::Upgrade, it.group};
        }
        case Item::Building: {
            const auto q = w.buildingQueue(side);
            const bool mine = q.active && q.type == it.type;
            if (button == SDL_BUTTON_RIGHT) {
                if (mine) {
                    if (q.onHold || q.ready) triggerCancelFlash(itemAnimKey(it.kind, it.type));
                    else triggerClickPop(itemAnimKey(it.kind, it.type));
                }
                return mine ? SidebarAction{SidebarAction::CancelBuilding, it.type} : SidebarAction{};
            }
            if (buildingIconGreyed(q, it.type)) {
                triggerShake(itemAnimKey(it.kind, it.type));
                return {};
            }
            if (!mine && w.spendableCredits(side) <= 0) triggerShake(itemAnimKey(it.kind, it.type), true);
            else triggerClickPop(itemAnimKey(it.kind, it.type));
            if (mine && q.ready) return {SidebarAction::BeginPlacement, it.type};
            return {SidebarAction::BuildBuilding, it.type};
        }
        case Item::Unit: {
            // Palace weapons / air strike are built automatically and launched when ready.
            const int beh = w.rules().templates->bin.units[it.type].specialBehavior;
            if (launchable(beh)) {
                if (button == SDL_BUTTON_RIGHT) return {};
                if (!w.unitQueueFor(side, it.type).ready) {
                    triggerShake(itemAnimKey(it.kind, it.type));
                    return {};
                }
                triggerClickPop(itemAnimKey(it.kind, it.type));
                if (beh == game::behaviour::kOrnithopter || beh == game::behaviour::kDeathHand)
                    return {SidebarAction::TargetWeapon, beh};
                return {SidebarAction::SpecialWeapon, beh};
            }
            if (button == SDL_BUTTON_RIGHT) {
                const auto uq = w.unitQueueFor(side, it.type);
                const auto aq = w.autoQueueFor(side, it.type);
                if (extendedQueue) {
                    // Extended queue: right-click toggles repeat unless already infinite/cancelling with Ctrl.
                    triggerClickPop(itemAnimKey(it.kind, it.type));
                } else if (uq.active) {
                    if (uq.onHold) triggerCancelFlash(itemAnimKey(it.kind, it.type));
                    else triggerClickPop(itemAnimKey(it.kind, it.type));
                } else if (aq.count > 0) {
                    triggerCancelFlash(itemAnimKey(it.kind, it.type));
                }
                return {SidebarAction::CancelUnit, it.type};
            }
            const auto queues = w.unitQueues(side);
            const game::QueueState* mine = nullptr;
            const bool busy = unitIconBusy(w, queues, it.type, &mine);
            if (busy && !mine && !extendedQueue) {
                triggerShake(itemAnimKey(it.kind, it.type));
                return {};
            }
            if (w.spendableCredits(side) <= 0 && !mine) triggerShake(itemAnimKey(it.kind, it.type), true);
            else triggerClickPop(itemAnimKey(it.kind, it.type));
            return {SidebarAction::BuildUnit, it.type};
        }
        }
    }
    return {};
}

// --- names and tooltips ---

// The names the original's tooltips show (FUN_0044b5c0): Text.UIB entry of the template's group
// name (_UnitGroupTextIds / _BuildingGroupTextIds, GetTextID is case-insensitive).
std::string unitDisplayName(const game::World& w, const formats::StringTable* strings, int type) {
    const auto& T = *w.rules().templates;
    if (strings)
        if (const std::string* t = strings->findNoCase(T.bin.unitGroupNames[T.bin.units[type].unitGroup])) return *t;
    return titleCase(T.unitName(type));
}

std::string buildingDisplayName(const game::World& w, const formats::StringTable* strings, int type) {
    const auto& T = *w.rules().templates;
    if (strings)
        if (const std::string* t = strings->findNoCase(T.bin.buildingGroupNames[T.bin.buildings[type].buildingGroup]))
            return *t;
    return titleCase(T.buildingName(type));
}

// The panel's TrueType font takes UTF-8: the Text.UIB names converted from the text code page.
std::string Sidebar::unitName(const game::World& w, int type) const {
    return formats::lang::toUtf8(unitDisplayName(w, strings_, type), formats::lang::activeCodepage());
}
std::string Sidebar::buildingName(const game::World& w, int type) const {
    return formats::lang::toUtf8(buildingDisplayName(w, strings_, type), formats::lang::activeCodepage());
}

static void appendWeaponStats(std::vector<UiSkin::TipLine>& lines, const formats::TemplatesBin& templates,
                              int primary, int secondary) {
    const auto add = [&](std::string value) { lines.push_back({std::move(value), UiSkin::kSand}); };
    const auto valid = [&](int id) { return id >= 0 && id < templates.weaponCount && id < formats::kMaxWeapons; };
    if (!valid(primary)) return;
    const bool two = valid(secondary) && secondary != primary;
    const auto weaponLine = [&](int id, const char* label) {
        const auto& weapon = templates.weapons[id];
        std::string line = two ? std::string(tr(label)) + "  " : "";
        line += trf("Range: %g tiles", weapon.range / 32.0);
        line += "   " + trf("Base damage: %u", weapon.damage);
        if (weapon.antiAircraft) line += "   " + std::string(tr("Anti-air"));
        add(line);
    };
    weaponLine(primary, "Primary");
    if (two) weaponLine(secondary, "Secondary");
}

// Not original: what a weapon is good against, from ARMOUR.BIN (its warhead's damage % versus each
// armour type, the model's World::warheadVersus) averaged over the distinct armour types of the
// game's infantry, ground vehicles and buildings (flyers, worms and the frigate left out). Two lines:
// the best class, and the three percentages.
static void appendCounterStats(std::vector<UiSkin::TipLine>& lines, const game::World& world, int weaponId) {
    const auto& T = world.rules().templates->bin;
    const formats::ArmourTable* armour = world.rules().armour;
    if (!armour || weaponId < 0 || weaponId >= T.weaponCount || weaponId >= formats::kMaxWeapons) return;
    const int wh = T.weapons[weaponId].warhead;
    if (wh < 0 || wh >= formats::kOrigWarheads) return;
    const auto& vs = armour->warheads[std::size_t(wh)].versusArmour;
    std::array<std::array<bool, formats::kOrigArmourTypes>, 3> seen{};  // infantry, vehicles, buildings
    for (int t = 0; t < int(T.unitCount); ++t) {
        const auto& u = T.units[t];
        const int beh = u.specialBehavior;
        if (u.hitPoints == 0 || beh == game::behaviour::kSandworm || beh == game::behaviour::kFrigate || beh == game::behaviour::kCarryall ||
            beh == game::behaviour::kOrnithopter || beh == game::behaviour::kDeathHand || beh == game::behaviour::kBird)
            continue;
        if (u.armorType < formats::kOrigArmourTypes) seen[u.isInfantry ? 0 : 1][u.armorType] = true;
    }
    for (int t = 0; t < int(T.buildingCount); ++t) {
        const auto& b = T.buildings[t];
        if (b.hitPoints == 0 || b.specialBehavior == game::building_behaviour::kConcrete) continue;
        if (b.armorType < formats::kOrigArmourTypes) seen[2][b.armorType] = true;
    }
    int pct[3] = {-1, -1, -1};
    for (int c = 0; c < 3; ++c) {
        int sum = 0, n = 0;
        for (int a = 0; a < formats::kOrigArmourTypes; ++a)
            if (seen[std::size_t(c)][std::size_t(a)]) {
                sum += vs[std::size_t(a)];
                ++n;
            }
        if (n) pct[c] = (sum + n / 2) / n;
    }
    if (pct[0] < 0 || pct[1] < 0 || pct[2] < 0) return;
    static const char* const kClass[3] = {"infantry", "vehicles", "buildings"};
    int best = 0;
    for (int c = 1; c < 3; ++c)
        if (pct[c] > pct[best]) best = c;
    const bool even = pct[best] - std::min({pct[0], pct[1], pct[2]}) < 15;
    lines.push_back({even ? std::string(tr("Good all-round")) : trf("Best against %s", tr(kClass[best])), UiSkin::kGood});
    lines.push_back({trf("Damage vs infantry %d%%  vehicles %d%%  buildings %d%%", pct[0], pct[1], pct[2]), UiSkin::kDim});
}

void appendBuildingStats(std::vector<UiSkin::TipLine>& lines, const game::World& world, int type) {
    const auto& templates = world.rules().templates->bin;
    const auto& building = templates.buildings[type];
    if (building.specialBehavior == game::building_behaviour::kOutpost)
        lines.push_back({tr("Enables radar at 100% power or more"), UiSkin::kSand});
    appendWeaponStats(lines, templates, building.primaryWeapon, building.secondaryWeapon);
    appendCounterStats(lines, world, building.primaryWeapon);
}

void appendUnitStats(std::vector<UiSkin::TipLine>& lines, const game::World& world, int type, bool includeMaxHp) {
    const auto& templates = world.rules().templates->bin;
    const auto& unit = templates.units[type];
    const auto add = [&](std::string value) { lines.push_back({std::move(value), UiSkin::kSand}); };
    appendWeaponStats(lines, templates, unit.primaryWeapon, unit.secondaryWeapon);
    if (!specialBuildUnit(unit.specialBehavior)) appendCounterStats(lines, world, unit.primaryWeapon);
    if (includeMaxHp) add(trf("Max HP: %u", unit.hitPoints));
    add(trf("Sight: %d tiles", int(unit.sightRadius)));
}

void Sidebar::drawTooltip(float x, float y, const game::World& w, int side, float maxX, float maxY) {
    if (!contains(x, y)) return;
    const Colour gold = UiSkin::kGold, hint = UiSkin::kDim, good = UiSkin::kGood;
    std::vector<UiSkin::TipLine> lines;
    const auto& templates = *w.rules().templates;
    auto showUnlocks = [&](const game::UpgradeUnlocks& unlocks) {
        if (unlocks.units.empty() && unlocks.buildings.empty()) return;
        lines.push_back({tr("Unlocks"), good});
        const int house = w.sides()[side].house;
        for (int t : unlocks.units)
            lines.push_back({unitName(w, t), UiSkin::kSand, sprites_.get(templates.firstUnitIconFrame + t, house)});
        for (int t : unlocks.buildings)
            lines.push_back({buildingName(w, t), UiSkin::kSand, sprites_.get(templates.firstBuildingIconFrame + t, house)});
    };
    // Not original (render/afford_eta.hpp): what is missing to finish, and when the income covers it.
    auto shortfallLine = [&](int remainingCost) {
        if (incomePerMin < 0) return;
        const AffordEta eta = affordEta(remainingCost, w.spendableCredits(side), incomePerMin);
        if (eta.shortfall <= 0) return;
        if (eta.seconds < 0) lines.push_back({trf("Short by $%d - no income, production will stall", eta.shortfall), UiSkin::kBad});
        else lines.push_back({trf("Short by $%d - covered in ~%d s at the current income", eta.shortfall, eta.seconds), UiSkin::kWarn});
    };
    for (int i = 0; i < 4 && lines.empty(); ++i) {
        if (!inRect(tabRc_[i], x, y)) continue;
        const int n = int(items(Tab(i), w, side).size());
        lines.push_back({tr(kTabNames[i]), gold});
        lines.push_back({n ? tr("Click to show this tab") : tr("Nothing to build here yet"), hint});
    }
    if (lines.empty() && inRect(power_, x, y)) {
        const auto eco = w.economy(side);
        lines = {{std::string(tr("Power")) + " " + std::to_string(eco.powerPercent) + "%", gold},
                 {std::string(tr("Output")) + " " + std::to_string(eco.powerOutput) + "   " + tr("Demand") + " " + std::to_string(eco.powerDemand), hint}};
    }
    if (lines.empty() && arrowAt(x, y) >= 0) lines = {{tr("Scroll"), gold}, {tr("Right click: a page"), hint}};
    if (lines.empty() && inRect(tray_, x, y)) {
        const Item* hit = nullptr;
        for (const auto& it : laid_)
            if (inRect(it.rc, x, y)) hit = &it;
        if (!hit) return;
        const Item& it = *hit;
        switch (it.kind) {
        case Item::Header:
            if (it.section == Section::Upgrades) lines = {{tr("Building upgrades"), gold}, {tr("Upgrades unlock new units and structures"), hint}};
            else if (it.section == Section::Starport) lines = {{tr("Starport"), gold}, {tr("Order units at today's prices (CHOAM)"), hint}};
            else lines = {{tr("PALACE"), gold}, {tr("Special weapons, launched when charged"), hint}};
            break;
        case Item::Purchase:
            lines = {{tr("Purchase"), gold}, {trf("Order: %d / 6 units   $%d", w.starportPickedTotal(side), w.starportOrderValue(side)), UiSkin::kSand}};
            if (w.starportBusy(side)) lines.push_back({tr("FRIGATE ON ITS WAY"), UiSkin::kWarn});
            else if (!w.starportPickedTotal(side)) lines.push_back({tr("Pick units for the delivery first"), hint});
            break;
        case Item::Cancel: lines = {{tr("Cancel"), gold}, {trf("Refund reserved units: $%d", w.starportOrderValue(side)), hint}}; break;
        case Item::Upgrade: {
            const game::QueueState uq = w.upgradeQueue(side);
            // The tile already shows both levels and the price. Leave it visible.
            maxX = std::min(maxX, it.rc.x);
            lines.push_back({buildingName(w, it.type), gold});
            const auto unlocks = w.upgradeUnlocks(side, it.group);
            if (unlocks.buildings.empty() && unlocks.units.empty()) {
                lines.push_back({tr("No new production options right now"), hint});
            } else {
                showUnlocks(unlocks);
            }
            if (!(uq.active && uq.type != it.type)) shortfallLine(uq.active ? uq.cost - uq.paid : it.cost);
            if (uq.active && uq.type == it.type) {
                lines.push_back({uq.onHold ? tr("On hold") : trf("Upgrading %d%%", int(uq.fraction * 100)), uq.onHold ? UiSkin::kWarn : UiSkin::kSand});
                lines.push_back({uq.onHold ? tr("Left: resume   Right: cancel") : tr("Right: hold"), hint});
            } else if (uq.active) {
                lines.push_back({tr("Another upgrade is running"), UiSkin::kWarn});
            }
            break;
        }
        case Item::Port:
            lines.push_back({unitName(w, it.type), gold});
            lines.push_back({"$" + std::to_string(it.cost) + "   " + trf("%d in stock", it.stock), it.stock ? UiSkin::kSand : UiSkin::kBad});
            if (w.starportBusy(side)) lines.push_back({tr("FRIGATE ON ITS WAY"), UiSkin::kWarn});
            else {
                if (w.starportPickedTotal(side) >= 6) lines.push_back({tr("Cargo full"), UiSkin::kBad});
                else if (it.ordered >= 5) lines.push_back({tr("Reserved: 5 / 5"), UiSkin::kBad});
                else if (it.stock && w.spendableCredits(side) < it.cost)
                    lines.push_back({trf("Short by $%d", it.cost - w.spendableCredits(side)), UiSkin::kBad});
                if (it.ordered) lines.push_back({tr("Right: remove one for a refund"), hint});
            }
            appendUnitStats(lines, w, it.type, true);
            break;
        case Item::Building: {
            maxX = std::min(maxX, power_.x - skin_.px(2));  // keep the preview meter visible beside the tooltip
            const game::QueueState q = w.buildingQueue(side);
            lines.push_back({buildingName(w, it.type), gold});
            const auto& building = templates.bin.buildings[it.type];
            const int power = building.powerConsumption;
            const auto eco = w.economy(side);
            const auto after = eco.powerPercentAfter(power);
            const bool lowPowerWarning = after < 100 && eco.powerPercent >= 100;
            if (lowPowerWarning) {
                const char* warning = w.radarActive(side) ? "Radar offline" : "Low power";
                lines.push_back({std::to_string(eco.powerPercent) + "% -> " + std::to_string(after) + "%  " + tr(warning), UiSkin::kWarn});
            }
            appendBuildingStats(lines, w, it.type);
            const auto unlocks = w.buildingUnlocks(side, it.type);
            showUnlocks(unlocks);
            UiSkin::TipLine production{tr("Produces"), hint};
            const auto& owner = w.sides()[side];
            for (int t : owner.unitIcons) {
                const auto& unit = templates.bin.units[t];
                if (unit.prereq1BuildingGroup != building.buildingGroup || !(unit.prereq1OwnerHouse & building.ownerHouse)) continue;
                if (std::find(unlocks.units.begin(), unlocks.units.end(), t) != unlocks.units.end()) continue;
                if (const Sprite* icon = sprites_.get(templates.firstUnitIconFrame + t, owner.house)) {
                    if (production.icons.size() == 5) {
                        lines.push_back(std::move(production));
                        production = {"", hint};
                    }
                    production.icons.push_back(icon);
                } else {
                    lines.push_back({std::string(tr("Produces")) + "  " + unitName(w, t), hint});
                }
            }
            if (!production.icons.empty()) lines.push_back(std::move(production));
            if (power && !lowPowerWarning)
                lines.push_back({std::string(tr(power < 0 ? "Output" : "Demand")) + "  " + std::to_string(std::abs(power)), hint});
            if (!(q.active && (q.ready || q.type != it.type))) shortfallLine(q.active ? q.cost - q.paid : it.cost);
            if (q.active && q.type == it.type) {
                if (q.ready) lines.push_back({tr("Ready - left click, then place it"), good});
                else if (q.onHold) lines.push_back({tr("On hold - left: resume, right: cancel"), UiSkin::kWarn});
                else lines.push_back({trf("Building %d%%   Right: hold", int(q.fraction * 100)), hint});
            } else if (q.active) {
                lines.push_back({tr("Construction yard is busy"), UiSkin::kWarn});
            }
            break;
        }
        case Item::Unit: {
            const int beh = w.rules().templates->bin.units[it.type].specialBehavior;
            lines.push_back({unitName(w, it.type), gold});
            appendUnitStats(lines, w, it.type, true);
            if (specialBuildUnit(beh)) {
                const bool ready = w.unitQueueFor(side, it.type).ready;
                lines.push_back({ready ? tr("Ready - left click to launch") : tr("Charging (palace / airstrike)"), ready ? good : hint});
            } else {
                lines.push_back({"$" + std::to_string(it.cost), UiSkin::kSand});
                const auto q = w.unitQueueFor(side, it.type);
                shortfallLine(q.active ? q.cost - q.paid : it.cost);
                if (q.active) lines.push_back({q.onHold ? tr("On hold") : trf("Production: %d%%", int(q.fraction * 100)), q.onHold ? UiSkin::kWarn : UiSkin::kSand});
                if (extendedQueue) {
                    const auto queue = w.autoQueueFor(side, it.type);
                    if (queue.infinite || queue.count) lines.push_back({queue.infinite ? tr("Continuous production") : trf("Queued: %d", int(queue.count)), good});
                    lines.push_back({tr("Left: +1   Shift + left: +10"), hint});
                    lines.push_back({queue.infinite ? tr("Right: cancel repeat") : tr("Right: repeat"), hint});
                    if (queue.count || queue.infinite) lines.push_back({tr("Ctrl / Cmd + right: remove one"), hint});
                }
                else if (q.active && q.type == it.type) lines.push_back({q.onHold ? tr("Left: resume   Right: cancel") : tr("Right: hold"), hint});
            }
            break;
        }
        }
    }
    skin_.tooltip(lines, x, y, maxX, maxY);
}

}  // namespace d2k::render
