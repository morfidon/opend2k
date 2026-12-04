#include "render/command_panel.hpp"

#include "render/ui_text.hpp"

#include "render/sprites.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace d2k::render {

namespace {
using platform::KeyAction;
using Icon = UiSkin::Icon;
using State = UiSkin::State;
// Layout in original pixels, relative to the column's left edge (x) and the window top (y).
constexpr float kRadarX = 8, kRadarY = 8, kRadarSize = 144;  // minimap frame
constexpr float kRow1Y = 158, kRow1H = 24, kRow2Y = 186, kRow2H = 20;
struct Def { float x, y, w, h; Icon icon; KeyAction key = KeyAction::None; };
constexpr Def kDefs[] = {
    {8, kRow1Y, 34, kRow1H, Icon::Repair, KeyAction::Repair},     {46, kRow1Y, 34, kRow1H, Icon::Sell, KeyAction::Sell},
    {84, kRow1Y, 34, kRow1H, Icon::Guard, KeyAction::Guard},     {122, kRow1Y, 34, kRow1H, Icon::Retreat, KeyAction::Retreat},
    {8, kRow2Y, 72, kRow2H, Icon::Upgrade, KeyAction::Upgrades},    {84, kRow2Y, 72, kRow2H, Icon::Starport, KeyAction::Starport},
    {4, 3, 70, 17, Icon::Options},  // top-left of the window
};
}  // namespace

void CommandPanel::layout(float panelX, int outW, int outH) {
    panelX_ = panelX;
    outW_ = outW;
    outH_ = outH;
}

SDL_FRect CommandPanel::radarRect() const {
    const float in = skin_.px(4);
    return {panelX_ + skin_.px(kRadarX) + in, skin_.px(kRadarY) + in, skin_.px(kRadarSize) - 2 * in, skin_.px(kRadarSize) - 2 * in};
}

void CommandPanel::updateArmy(const game::World& w, int side) {
    std::array<int, formats::kMaxUnitTypes> counts{};
    std::array<std::int64_t, formats::kMaxUnitTypes> hpSum{}, hpMax{};
    const auto& owner = w.sides()[side];
    const auto& T = w.rules().templates->bin;
    std::vector<ArmyUnitSample> curUnits;
    for (int i = owner.firstUnit; i != -1; i = owner.nextObject(i)) {
        const auto& u = owner.units[i];
        if (u.selected && u.state != game::UnitState::Dead && u.type < counts.size()) {
            ++counts[u.type];
            hpSum[u.type] += std::max(0, int(u.health));
            hpMax[u.type] += std::max(1, int(T.units[u.type].hitPoints));
            curUnits.push_back({i, int(u.type), u.bornTick, int(u.health)});
        }
    }
    army_.clear();
    for (int type = 0; type < int(counts.size()); ++type)
        if (counts[type]) {
            const float frac = hpMax[type] > 0 ? std::clamp(float(double(hpSum[type]) / double(hpMax[type])), 0.0f, 1.0f) : 1.0f;
            army_.push_back({type, counts[type], frac});
        }
    const Uint64 nowMs = SDL_GetTicks();
    if (lastArmySide_ != side || army_.empty()) {
        lastArmySide_ = side;
        armyUnits_.clear();
        armyHp_.clear();
    } else {
        auto markDmg = [&](int type) {
            auto it = std::find_if(armyHp_.begin(), armyHp_.end(),
                                   [type](const ArmyHpTrack& t) { return t.type == type; });
            if (it == armyHp_.end()) armyHp_.push_back({type, nowMs});
            else it->dmgMs = nowMs;
        };
        for (const auto& prev : armyUnits_) {
            auto curIt = std::find_if(curUnits.begin(), curUnits.end(), [&](const ArmyUnitSample& c) {
                return c.index == prev.index && c.bornTick == prev.bornTick;
            });
            if (curIt != curUnits.end()) {
                if (curIt->health < prev.health) markDmg(prev.type);
            } else if (prev.index >= 0 && prev.index < int(owner.units.size())) {
                // Only count as a casualty if the previously selected unit actually died (not merely deselected).
                const auto& u = owner.units[std::size_t(prev.index)];
                const bool died = !u.alive || u.bornTick != prev.bornTick || u.state == game::UnitState::Dead;
                if (died) markDmg(prev.type);
            }
        }
        armyUnits_ = std::move(curUnits);
        // Drop types no longer in the selection so re-selecting them later starts fresh.
        armyHp_.erase(
            std::remove_if(armyHp_.begin(), armyHp_.end(), [&](const ArmyHpTrack& t) {
                return std::none_of(army_.begin(), army_.end(), [&](const ArmyGroup& g) { return g.type == t.type; });
            }),
            armyHp_.end());
    }
    if (armyStart_ >= int(army_.size()) || army_.size() <= kArmyPage) armyStart_ = 0;
}

SDL_FRect CommandPanel::armyRect(int slot) const {
    return {panelX_ + skin_.px(8 + slot * 26), skin_.px(kRow1Y), skin_.px(slot == kArmyPage ? 17 : 25), skin_.px(20)};
}

int CommandPanel::armySlotAt(float x, float y) const {
    const SDL_FPoint point{x, y};
    for (int slot = 0; slot < kArmyPage && armyStart_ + slot < int(army_.size()); ++slot) {
        const auto rect = armyRect(slot);
        if (SDL_PointInRectFloat(&point, &rect)) return slot;
    }
    return -1;
}

int CommandPanel::armyTypeAt(float x, float y) const {
    const int slot = armySlotAt(x, y);
    return slot < 0 ? -1 : army_[armyStart_ + slot].type;
}

void CommandPanel::drawArmy(const game::World& w, int side, SpriteCache& icons, float mouseX, float mouseY) {
    const int hot = armyTypeAt(mouseX, mouseY);
    const Uint64 nowMs = SDL_GetTicks();
    for (int slot = 0; slot < kArmyPage && armyStart_ + slot < int(army_.size()); ++slot) {
        const auto group = army_[armyStart_ + slot];
        SDL_FRect rect = armyRect(slot);
        float pop = 0.0f;
        if (group.type == armyPopType_ && nowMs >= armyPopMs_) {
            const float elapsed = float(nowMs - armyPopMs_);
            if (elapsed < 130.0f) pop = std::sin((elapsed / 130.0f) * 3.14159265f);
        }
        if (pop > 0.0f) {
            const float sx = rect.w * 0.04f * pop, sy = rect.h * 0.04f * pop;
            rect = {rect.x + sx, rect.y + sy, rect.w - 2 * sx, rect.h - 2 * sy};
        }
        const auto state = hot == group.type ? UiSkin::Bezel::Hot : UiSkin::Bezel::Normal;
        skin_.bezelUnder(rect, state);
        const auto inner = skin_.bezelInner(rect);
        skin_.sprite(icons.get(w.rules().templates->firstUnitIconFrame + group.type, w.sides()[side].house), inner);
        skin_.bezelOver(rect, state);
        // Slim average HP bar for this unit type along the bottom of the card.
        const float bh = std::max(2.0f, skin_.px(2.0f));
        const SDL_FRect hpBar{inner.x, inner.y + inner.h - bh, inner.w, bh};
        skin_.fill(hpBar, Colour{0, 0, 0, 185});
        const Colour hc = group.hpFrac > 0.5f ? Colour{50, 225, 70, 240}
                        : group.hpFrac > 0.25f ? Colour{245, 200, 50, 240}
                                               : Colour{240, 55, 40, 240};
        skin_.fill({hpBar.x, hpBar.y, std::round(hpBar.w * group.hpFrac), hpBar.h}, hc);
        if (pop > 0.0f) {
            const float u = std::clamp(float(nowMs - armyPopMs_) / 130.0f, 0.0f, 1.0f);
            const float sweepW = inner.w * 0.42f;
            const float sx0 = inner.x + u * (inner.w - sweepW);
            skin_.fill({sx0, inner.y, sweepW, inner.h}, Colour{255, 240, 175, Uint8(std::clamp(int(pop * 110.0f), 0, 110))});
            skin_.outline(rect, Colour{255, 224, 130, Uint8(std::clamp(int(pop * 235.0f), 0, 235))},
                          std::max(1.0f, skin_.px(1.2f)));
        }
        // Brief red damage rim + tint flash when units of this selected type lose HP or die.
        auto hitIt = std::find_if(armyHp_.begin(), armyHp_.end(),
                                  [&](const ArmyHpTrack& t) { return t.type == group.type; });
        if (hitIt != armyHp_.end() && hitIt->dmgMs > 0 && nowMs >= hitIt->dmgMs && nowMs - hitIt->dmgMs < 380) {
            const float u = float(nowMs - hitIt->dmgMs) / 380.0f;
            const float fade = (1.0f - u) * (1.0f - u);
            skin_.fill(inner, Colour{255, 48, 36, Uint8(std::clamp(int(fade * 95.0f), 0, 95))});
            skin_.outline(rect, Colour{255, 76, 56, Uint8(std::clamp(int(fade * 245.0f), 0, 245))},
                          std::max(1.0f, skin_.px(1.3f)));
        }
        const auto count = std::to_string(group.count);
        const float scale = skin_.ts(), width = skin_.textW(count, scale, true), height = skin_.textH(scale);
        const float x = inner.x + inner.w - width, y = inner.y + inner.h - height - bh;
        skin_.fill({x - skin_.px(1), y, width + skin_.px(1), height}, {0, 0, 0, 210});
        skin_.label(count, x, y, UiSkin::kSand, scale, true);
    }
    if (army_.size() > kArmyPage)
        skin_.button(armyRect(kArmyPage), Icon::ChevronRight, State::Normal);
}

SDL_FRect CommandPanel::buttonRect(int b) const {
    const Def& d = kDefs[b];
    const float x0 = b == kOptions ? 0 : panelX_;
    return {x0 + skin_.px(d.x), skin_.px(d.y + (b == kOptions ? 0 : armyHeight())), skin_.px(d.w), skin_.px(d.h)};
}

// The original shows UPGRADE while something can be upgraded (FUN_00446760) and STARPORT with a
// starport; here they stay in place and are disabled otherwise.
bool CommandPanel::enabled(int b, const game::World& w, int side) const {
    if (b == kUpgrade) return !w.upgradableBuildings(side).empty() || w.upgradeQueue(side).active;
    if (b == kStarport) return w.starportOpen(side);
    return true;
}

int CommandPanel::hit(float x, float y) const {
    for (int b = 0; b < kCount; ++b) {
        const SDL_FRect rc = buttonRect(b);
        if (x >= rc.x && y >= rc.y && x < rc.x + rc.w && y < rc.y + rc.h) return b;
    }
    return -1;
}

SDL_FRect CommandPanel::creditsRect() const {
    const float w = skin_.px(92);
    return {panelX_ - w - skin_.px(6), skin_.px(3), w, skin_.px(17)};
}

SDL_FRect CommandPanel::powerRect() const {
    const SDL_FRect c = creditsRect();
    const float w = skin_.px(84);
    return {c.x - w - skin_.px(4), c.y, w, c.h};
}

SDL_FRect CommandPanel::timerRect() const {
    const float w = skin_.px(64);
    return {std::round(panelX_ / 2 - w / 2), skin_.px(3), w, skin_.px(17)};
}

bool CommandPanel::contains(float x, float y) const {
    auto in = [&](const SDL_FRect& r) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; };
    if (x >= panelX_ && y < blockBottom()) return true;
    if (in(buttonRect(kOptions)) || in(creditsRect()) || in(powerRect())) return true;
    return timerShown_ && in(timerRect());
}

void CommandPanel::drawBlock(const game::World& w, int side, int cursorMode, bool upgradeLit, bool starportLit, platform::KeyContext keys, float mouseX,
                             float mouseY) {
    // The whole column's background (the production panel draws on top of it).
    skin_.panel({panelX_, 0, float(outW_) - panelX_, float(outH_)});
    skin_.frame({panelX_ + skin_.px(kRadarX), skin_.px(kRadarY), skin_.px(kRadarSize), skin_.px(kRadarSize)});
    const int hot = hit(mouseX, mouseY);
    const Uint64 btnNow = SDL_GetTicks();
    static const char* const kLabels[kCount] = {"", "", "", "", "UPGRADE", "STARPORT", "OPTIONS"};
    for (int b = 0; b < kCount; ++b) {
        if (b == kOptions) continue;
        const bool on = enabled(b, w, side);
        const bool lit = (b == kRepair && cursorMode == 2) || (b == kSell && cursorMode == 3) || (b == kUpgrade && upgradeLit) ||
                         (b == kStarport && starportLit);
        const State s = !on ? State::Disabled : pressed_ == b ? State::Pressed : lit ? State::Lit : hot == b ? State::Hot : State::Normal;
        const SDL_FRect rc = buttonRect(b);
        skin_.button(rc, kDefs[b].icon, s, *kLabels[b] ? tr(kLabels[b]) : "", *kLabels[b] ? skin_.px(6) : 0);
        // Active mode breathing glow on Repair (green) / Sell (amber) buttons.
        if ((b == kRepair && cursorMode == 2) || (b == kSell && cursorMode == 3)) {
            const float p = 0.5f + 0.5f * std::sin(float(btnNow) * 0.008f);
            const Colour mc = b == kRepair ? Colour{90, 235, 165, 255} : Colour{255, 185, 64, 255};
            const float in = std::max(1.0f, skin_.px(1.0f));
            const SDL_FRect innerRc{rc.x + in, rc.y + in, rc.w - 2.0f * in, rc.h - 2.0f * in};
            skin_.fill(innerRc, Colour{mc.r, mc.g, mc.b, Uint8(std::clamp(int(18.0f + 42.0f * p), 0, 70))});
            skin_.outline(innerRc, Colour{mc.r, mc.g, mc.b, Uint8(std::clamp(int(130.0f + 120.0f * p), 0, 250))},
                          std::max(1.0f, skin_.px(1.4f)));
        }
        // Brief confirmation pulse when a command button is clicked.
        if (btnFlashIdx_ == b && btnFlashMs_ > 0 && btnNow >= btnFlashMs_ && btnNow - btnFlashMs_ < 220) {
            const float u = float(btnNow - btnFlashMs_) / 220.0f;
            const float fade = (1.0f - u) * (1.0f - u);
            const float in = std::max(1.0f, skin_.px(1.0f));
            const SDL_FRect innerRc{rc.x + in, rc.y + in, rc.w - 2.0f * in, rc.h - 2.0f * in};
            skin_.fill(innerRc, Colour{255, 236, 170, Uint8(std::clamp(int(fade * 90.0f), 0, 90))});
            skin_.outline(rc, Colour{255, 232, 150, Uint8(std::clamp(int(fade * 245.0f), 0, 245))},
                          std::max(1.0f, skin_.px(1.5f)));
        }
        if (kDefs[b].key != KeyAction::None) {
            const SDL_Scancode sc = platform::actionScancode(kDefs[b].key, keys);
            if (sc != SDL_SCANCODE_UNKNOWN) {
                const char* key = SDL_GetScancodeName(sc);
                const float scale = skin_.ts() * 0.88f;
                skin_.label(key, rc.x + rc.w - skin_.px(2) - skin_.textW(key, scale, true),
                            rc.y + rc.h - skin_.px(2) - skin_.textH(scale), on ? UiSkin::kSand : Colour{150, 142, 128, 255}, scale, true);
            }
        }
    }
    // Upgrade reminder (Settings::upgradeReminder; the original only shows the button): the whole UPGRADE button
    // breathes softly in the accent colour while an upgrade can be started; still while one runs or the list is open.
    if (upgradePulse_ >= 0 && !upgradeLit && !w.upgradableBuildings(side).empty() && !w.upgradeQueue(side).active) {
        const float p = std::clamp(upgradePulse_, 0.0f, 1.0f);
        const SDL_FRect rc = buttonRect(kUpgrade);
        const Colour a = skin_.accent();
        const float in = std::max(1.0f, skin_.px(1));
        skin_.fill({rc.x + in, rc.y + in, rc.w - 2 * in, rc.h - 2 * in}, Colour{a.r, a.g, a.b, Uint8(8 + 64 * p)});
        skin_.outline({rc.x + in, rc.y + in, rc.w - 2 * in, rc.h - 2 * in}, Colour{a.r, a.g, a.b, Uint8(20 + 200 * p)}, std::max(1.0f, skin_.px(1.5f)));
    }
}

void CommandPanel::drawTopBar(const game::World& w, int side, float mouseX, float mouseY) {
    const int hot = hit(mouseX, mouseY);
    skin_.button(buttonRect(kOptions), Icon::Options, pressed_ == kOptions ? State::Pressed : hot == kOptions ? State::Hot : State::Normal,
                 tr("OPTIONS"));

    // Credits (FUN_004254a0): CashReal + SpiceReal clamped to 9999999.
    // Smoothly rolls displayed digits and spawns brief floating +/- delta popups on notable income/spending.
    const auto eco = w.economy(side);
    const int actualCredits = std::clamp(eco.credits, 0, 9999999);
    const Uint64 now = SDL_GetTicks();
    const float dt = lastTopBarMs_ == 0 ? 0.0f : std::clamp(float(now >= lastTopBarMs_ ? now - lastTopBarMs_ : 0) * 0.001f, 0.0f, 0.05f);
    lastTopBarMs_ = now;
    if (lastCreditsSide_ != side || shownCredits_ < 0.0) {
        lastCreditsSide_ = side;
        lastCredits_ = actualCredits;
        shownCredits_ = double(actualCredits);
        lastLowPower_ = eco.powerPercent < 100 ? 1 : 0;
        powerEventMs_ = 0;
        pendingDelta_ = 0;
        pendingDeltaMs_ = now;
        creditPopups_.clear();
        incomeSamples_.clear();
        incomePerMin_ = 0;
    } else {
        const int diff = actualCredits - lastCredits_;
        lastCredits_ = actualCredits;
        if (diff > 0) {
            incomeSamples_.push_back({diff, now});
            if (incomeSamples_.size() > 256) incomeSamples_.erase(incomeSamples_.begin());
        }
        incomeSamples_.erase(
            std::remove_if(incomeSamples_.begin(), incomeSamples_.end(),
                           [now](const IncomeSample& s) { return now < s.ms || now - s.ms > 30000; }),
            incomeSamples_.end());
        int sumGain = 0;
        for (const auto& s : incomeSamples_) sumGain += s.gain;
        incomePerMin_ = sumGain * 2;  // 30-second rolling window -> per minute
        if (diff != 0) {
            if (std::abs(diff) >= 100) {
                creditPopMs_ = now;
                creditPopSign_ = diff > 0 ? 1 : -1;
            }
            // Coalesce same-sign ticks (e.g. harvester unload or factory drain) before emitting a popup.
            if (pendingDelta_ != 0 && ((pendingDelta_ > 0) != (diff > 0))) {
                if (std::abs(pendingDelta_) >= 50) {
                    if (creditPopups_.size() >= 4) creditPopups_.erase(creditPopups_.begin());
                    creditPopups_.push_back({pendingDelta_, now});
                    creditPopMs_ = now;
                    creditPopSign_ = pendingDelta_ > 0 ? 1 : -1;
                }
                pendingDelta_ = 0;
            }
            if (pendingDelta_ == 0) pendingDeltaMs_ = now;
            pendingDelta_ += diff;
        }
        if (pendingDelta_ != 0 && now >= pendingDeltaMs_ &&
            ((now - pendingDeltaMs_ >= 280 && std::abs(pendingDelta_) >= 50) || std::abs(pendingDelta_) >= 300)) {
            if (creditPopups_.size() >= 4) creditPopups_.erase(creditPopups_.begin());
            creditPopups_.push_back({pendingDelta_, now});
            creditPopMs_ = now;
            creditPopSign_ = pendingDelta_ > 0 ? 1 : -1;
            pendingDelta_ = 0;
        }
        if (dt > 0.0f) {
            const double alpha = 1.0 - std::exp(-double(dt) / 0.075);
            shownCredits_ += (double(actualCredits) - shownCredits_) * alpha;
            if (std::abs(double(actualCredits) - shownCredits_) < 0.5) shownCredits_ = double(actualCredits);
        }
    }

    SDL_FRect c = creditsRect();
    float rejectFlash = 0.0f;
    if (fundsRejectMs_ > 0 && now >= fundsRejectMs_ && now - fundsRejectMs_ < 320) {
        const float u = float(now - fundsRejectMs_) / 320.0f;
        rejectFlash = 1.0f - u;
        c.x += std::sin(u * 25.13274f) * rejectFlash * skin_.px(2.5f);
    }
    skin_.well(c);
    if (rejectFlash > 0.0f) {
        skin_.fill(c, Colour{255, 55, 40, Uint8(std::clamp(int(rejectFlash * 85.0f), 0, 85))});
        skin_.outline(c, Colour{255, 92, 68, Uint8(std::clamp(int(rejectFlash * 240.0f), 0, 240))},
                      std::max(1.0f, skin_.px(1.3f)));
    }
    const bool silosHigh = eco.storage > 0 && std::int64_t(eco.spice) * 100 >= std::int64_t(eco.storage) * 85;
    const float siloPulse = silosHigh ? (0.5f + 0.5f * std::sin(float(now) * 0.01f)) : 0.0f;
    if (silosHigh) {
        const bool silosFull = eco.spice >= eco.storage;
        const Colour rim = silosFull ? Colour{255, 92, 58, Uint8(110 + 135 * siloPulse)}
                                     : Colour{255, 176, 56, Uint8(80 + 130 * siloPulse)};
        skin_.outline(c, rim, std::max(1.0f, skin_.px(1.2f)));
        // Rising golden/amber spice motes along the credits box when silos are near/at capacity.
        const int moteCount = silosFull ? 6 : 3;
        for (int i = 0; i < moteCount; ++i) {
            const float phase = std::fmod(float(now) * 0.0011f + float(i) * (1.0f / float(moteCount)), 1.0f);
            const float mx = c.x + skin_.px(6.0f) + (c.w - skin_.px(12.0f)) * std::fmod(float(i) * 0.37f + 0.13f, 1.0f)
                           + std::sin(phase * 6.2831853f + float(i)) * skin_.px(1.5f);
            const float my = c.y + c.h * (0.85f - phase * 0.95f);
            const float sz = std::max(1.5f, skin_.px(1.6f) * (1.0f - 0.4f * phase));
            const Uint8 ma = Uint8(std::clamp(int(std::sin(phase * 3.14159265f) * (silosFull ? 225.0f : 145.0f)), 0, 225));
            const Colour mc = silosFull ? Colour{255, 185, 70, ma} : Colour{255, 220, 110, ma};
            skin_.fill({std::round(mx), std::round(my), sz, sz}, mc);
        }
    }
    // Directional gain/spend flow trail along the bottom of the credits box.
    float creditPop = 0.0f;
    if (creditPopMs_ > 0 && now >= creditPopMs_ && now - creditPopMs_ < 260) {
        const float u = float(now - creditPopMs_) / 260.0f;
        creditPop = std::sin(u * 3.14159265f);
        const float trailW = c.w * 0.38f;
        const float travel = creditPopSign_ > 0 ? (1.0f - u) : u;
        const float tx = c.x + travel * (c.w - trailW);
        const float th = std::max(1.5f, skin_.px(1.8f));
        const Colour tc = creditPopSign_ > 0 ? Colour{120, 255, 130, Uint8(std::clamp(int(creditPop * 210.0f), 0, 210))}
                                             : Colour{255, 130, 88, Uint8(std::clamp(int(creditPop * 195.0f), 0, 195))};
        skin_.fill({tx, c.y + c.h - th - 1.0f, trailW, th}, tc);
    }
    const float cy = c.y + c.h / 2;
    // A small spice gem: an amber diamond (pulses brighter orange-red when silos are >= 85% full).
    {
        const float d = skin_.px(4.5f) * (1.0f + 0.14f * siloPulse), x = c.x + skin_.px(8);
        SDL_Vertex v[4];
        const SDL_FColor top = silosHigh ? SDL_FColor{1.0f, 0.72f - 0.25f * siloPulse, 0.25f, 1}
                                         : SDL_FColor{1.0f, 0.86f, 0.5f, 1};
        const SDL_FColor bot = silosHigh ? SDL_FColor{0.92f, 0.28f, 0.1f, 1}
                                         : SDL_FColor{0.75f, 0.42f, 0.12f, 1};
        v[0] = {{x, cy - d}, top, {0, 0}};
        v[1] = {{x + d * 0.8f, cy}, bot, {0, 0}};
        v[2] = {{x, cy + d}, bot, {0, 0}};
        v[3] = {{x - d * 0.8f, cy}, top, {0, 0}};
        const int idx[6] = {0, 1, 2, 0, 2, 3};
        SDL_RenderGeometry(skin_.renderer(), nullptr, v, 4, idx, 6);
    }
    const int displayCredits = std::clamp(int(std::lround(shownCredits_)), 0, 9999999);
    const std::string cr = std::to_string(displayCredits);
    const float sc = skin_.ts() * (1.15f + 0.12f * creditPop);
    const double deltaSign = double(actualCredits) - shownCredits_;
    const Colour numCol = (deltaSign > 15.0 || (creditPop > 0.2f && creditPopSign_ > 0)) ? Colour{160, 245, 145, 255}
                        : (deltaSign < -15.0 || (creditPop > 0.2f && creditPopSign_ < 0)) ? Colour{255, 150, 120, 255}
                                                                                          : Colour{255, 214, 130, 255};
    skin_.label(cr, c.x + c.w - skin_.px(5) - skin_.textW(cr, sc, true), cy - skin_.textH(sc) / 2, numCol, sc, true);

    // Floating +/- credit popups beneath the credits box.
    constexpr Uint64 kPopupLifeMs = 950;
    creditPopups_.erase(
        std::remove_if(creditPopups_.begin(), creditPopups_.end(),
                       [now](const CreditPopup& p) { return now < p.bornMs || now - p.bornMs >= kPopupLifeMs; }),
        creditPopups_.end());
    for (std::size_t i = 0; i < creditPopups_.size(); ++i) {
        const auto& p = creditPopups_[i];
        const float u = float(now - p.bornMs) / float(kPopupLifeMs);
        const float fade = u < 0.2f ? (u / 0.2f) : (1.0f - (u - 0.2f) / 0.8f);
        const Uint8 a = Uint8(std::clamp(int(fade * 240.0f), 0, 240));
        const std::string txt = (p.delta > 0 ? "+$" : "-$") + std::to_string(std::abs(p.delta));
        const float psc = skin_.ts() * 0.95f;
        const float tw = skin_.textW(txt, psc, true), th = skin_.textH(psc);
        const float px = c.x + c.w - skin_.px(4) - tw;
        const float py = c.y + c.h + skin_.px(3) + u * skin_.px(14) + float(i) * (th + skin_.px(1));
        skin_.fill({std::round(px - skin_.px(3)), std::round(py - skin_.px(1)), std::round(tw + skin_.px(6)),
                    std::round(th + skin_.px(2))},
                   Colour{12, 10, 8, Uint8(a * 0.65f)});
        const Colour tc = p.delta > 0 ? Colour{120, 245, 120, a} : Colour{255, 125, 100, a};
        skin_.label(txt, px, py, tc, psc, true);
    }

    // Power: a lamp (green / yellow / red like the power bar) and output / demand.
    const SDL_FRect p = powerRect();
    skin_.well(p);
    const int pct = int(eco.powerPercent);
    const int lowNow = pct < 100 ? 1 : 0;
    if (lastLowPower_ >= 0 && lastLowPower_ != lowNow) {
        lastLowPower_ = lowNow;
        powerEventMs_ = now;
        powerEventLow_ = (lowNow == 1);
    } else if (lastLowPower_ < 0) {
        lastLowPower_ = lowNow;
    }
    Colour lamp = pct >= 100 ? Colour{90, 230, 90, 255} : pct > 50 ? Colour{240, 200, 50, 255} : Colour{240, 60, 40, 255};
    if (powerEventMs_ > 0 && now >= powerEventMs_) {
        const Uint64 age = now - powerEventMs_;
        if (powerEventLow_ && age < 600) {
            const float u = float(age) / 600.0f;
            const bool dim = std::sin(u * 40.0f) < 0.0f;
            if (dim) lamp = Colour{90, 40, 24, 255};
            skin_.outline(p, Colour{255, 110, 52, Uint8(std::clamp(int((1.0f - u) * 235.0f), 0, 235))},
                          std::max(1.0f, skin_.px(1.2f)));
        } else if (!powerEventLow_ && age < 450) {
            const float u = float(age) / 450.0f;
            lamp = Colour{150, 255, 165, 255};
            skin_.outline(p, Colour{120, 255, 145, Uint8(std::clamp(int((1.0f - u) * 220.0f), 0, 220))},
                          std::max(1.0f, skin_.px(1.2f)));
        }
    }
    skin_.lamp(p.x + skin_.px(8), p.y + p.h / 2, skin_.px(8), lamp);
    const std::string pw = std::to_string(eco.powerOutput) + "/" + std::to_string(eco.powerDemand);
    float ps = skin_.ts();
    const float room = p.w - skin_.px(19);
    while (ps > 0.7f && skin_.textW(pw, ps) > room) ps -= 0.125f;
    const Colour pc = pct >= 100 ? UiSkin::kSand : pct > 50 ? UiSkin::kWarn : UiSkin::kBad;
    skin_.label(pw, p.x + skin_.px(15) + (room - skin_.textW(pw, ps)) / 2, p.y + (p.h - skin_.textH(ps)) / 2, pc, ps);

    // Mission timer (FUN_004255e0: "%02d:%02d" of t / 1500, t / 25 % 60), red like FONTCOL.
    timerShown_ = w.missionTimer() >= 0;
    if (timerShown_) {
        const SDL_FRect t = timerRect();
        skin_.well(t);
        const int ticks = w.missionTimer();
        char buf[16];
        std::snprintf(buf, sizeof buf, "%02d:%02d", ticks / 1500, ticks / 25 % 60);
        const float ts = skin_.ts() * 1.1f;
        skin_.label(buf, t.x + (t.w - skin_.textW(buf, ts, true)) / 2, t.y + (t.h - skin_.textH(ts)) / 2, Colour{255, 90, 64, 255}, ts, true);
    }
}

CommandAction CommandPanel::mouseDown(float x, float y, int button, int clicks, const game::World& w, int side) {
    const SDL_FPoint point{x, y};
    const int previous = lastArmyType_;
    lastArmyType_ = -1;
    if (button != SDL_BUTTON_LEFT) return {};
    // Filtering collapses the row before the second press. Use the original icon's bounds.
    if (clicks == 2 && previous >= 0 && SDL_PointInRectFloat(&point, &lastArmyRect_))
        return {CommandAction::CentreUnitType, previous};
    const int slot = armySlotAt(x, y);
    if (slot >= 0) {
        lastArmyRect_ = armyRect(slot);
        lastArmyType_ = army_[armyStart_ + slot].type;
        armyPopType_ = lastArmyType_;
        armyPopMs_ = SDL_GetTicks();
        return {CommandAction::FilterUnitType, lastArmyType_};
    }
    const auto next = armyRect(kArmyPage);
    if (army_.size() > kArmyPage && SDL_PointInRectFloat(&point, &next)) {
        armyStart_ += kArmyPage;
        if (armyStart_ >= int(army_.size())) armyStart_ = 0;
        return {};
    }
    const int b = hit(x, y);
    if (b < 0 || !enabled(b, w, side)) return {};
    pressed_ = b;
    btnFlashIdx_ = b;
    btnFlashMs_ = SDL_GetTicks();
    switch (b) {
    case kRepair: return {CommandAction::RepairMode};
    case kSell: return {CommandAction::SellMode};
    case kGuard: return {CommandAction::Guard};
    case kRetreat: return {CommandAction::Retreat};
    case kUpgrade: return {CommandAction::Upgrade};
    case kStarport: return {CommandAction::Starport};
    case kOptions: return {CommandAction::Options};
    default: return {};
    }
}

std::vector<UiSkin::TipLine> CommandPanel::tooltipAt(float x, float y, const game::World& w, int side, platform::KeyContext keys) const {
    const Colour hint{170, 155, 125, 255};
    const auto eco = w.economy(side);
    auto in = [&](const SDL_FRect& r) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; };
    if (in(powerRect()))
        return {{std::string(tr("Power")) + " " + std::to_string(eco.powerPercent) + "%", UiSkin::kGold},
                {std::string(tr("Output")) + " " + std::to_string(eco.powerOutput) + "   " + tr("Demand") + " " + std::to_string(eco.powerDemand), hint},
                {tr("Below 100%: slower building, no radar"), hint}};
    if (in(creditsRect())) {
        std::vector<UiSkin::TipLine> lines = {
            {tr("Credits"), UiSkin::kGold},
            {std::string(tr("Cash")) + " " + std::to_string(eco.cash) + "   " + tr("Spice") + " " + std::to_string(eco.spice) + " / " + std::to_string(eco.storage), hint},
        };
        if (incomePerMin_ > 0)
            lines.push_back({std::string(tr("Income")) + " ~+$" + std::to_string(incomePerMin_) + "/min", UiSkin::kGood});
        if (eco.storage > 0 && std::int64_t(eco.spice) * 100 >= std::int64_t(eco.storage) * 85)
            lines.push_back({tr("Silos nearly full - build a silo"), UiSkin::kWarn});
        else
            lines.push_back({tr("Refineries and silos store the spice"), hint});
        return lines;
    }
    if (timerShown_ && in(timerRect())) return {{tr("Mission timer"), UiSkin::kGold}, {tr("Remaining mission time at the current game speed"), hint}};
    const int button = hit(x, y);
    if (button < 0) return {};
    const bool on = enabled(button, w, side);
    const auto title = [&](const char* name) {
        const auto key = platform::shortcutLabel(kDefs[button].key, keys);
        return key.empty() ? std::string(tr(name)) : std::string(tr(name)) + "  [" + key + "]";
    };
    switch (button) {
    case kRepair: return {{title("Repair"), UiSkin::kGold}, {tr("Then click a building (or a damaged vehicle)"), hint}};
    case kSell: return {{title("Sell"), UiSkin::kGold}, {tr("Then click one of your buildings"), hint}};
    case kGuard: return {{title("Guard"), UiSkin::kGold}, {tr("Selected units hold and guard their area"), hint}};
    case kRetreat: return {{title("Retreat"), UiSkin::kGold}, {tr("Selected units fall back to the base"), hint}};
    case kUpgrade: return {{title("Upgrades"), UiSkin::kGold}, {on ? tr("Shows the building upgrades") : tr("Nothing can be upgraded now"), hint}};
    case kStarport: return {{title("Starport"), UiSkin::kGold}, {on ? tr("Order units at today's prices (CHOAM)") : tr("Needs a Starport"), hint}};
    case kOptions: return {{title("Options"), UiSkin::kGold}, {tr("Pause menu (Esc)"), hint}};
    default: return {};
    }
}

}  // namespace d2k::render
