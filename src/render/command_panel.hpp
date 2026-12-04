#pragma once
// Enhanced in-game UI: the top of the right-hand column and the readouts along the top edge,
// drawn with the modern procedural skin (UiSkin):
//  - the column background (brushed graphite, house-colour accent on the battlefield edge),
//  - the minimap frame (radarRect(); the session draws the minimap or the radar-off screen),
//  - the command buttons with vector icons: repair, sell (click modes), guard, retreat, and
//    UPGRADE / STARPORT (enabled under the original's conditions: something upgradable / a
//    starport; they open the production panel's Special sections),
//  - top: OPTIONS (pause menu), the power readout (lamp, output / demand), the credits readout and
//    the mission timer when one runs.
// Drawing only reads the World; clicks become CommandActions for the session.

#include "game/world.hpp"
#include "platform/keybindings.hpp"
#include "render/ui_skin.hpp"

#include <string>
#include <vector>

namespace d2k::render {

struct CommandAction {
    enum Kind { None, Options, RepairMode, SellMode, Guard, Retreat, Upgrade, Starport, FilterUnitType, CentreUnitType } kind = None;
    int type = -1;
};

class CommandPanel {
public:
    explicit CommandPanel(UiSkin& skin) : skin_(skin) {}

    // panelX = left edge of the right-hand column (= battlefield width).
    void layout(float panelX, int outW, int outH);
    static constexpr float kBlockH = 212;  // original pixels: minimap + command rows
    float blockBottom() const { return skin_.px(kBlockH + armyHeight()); }
    SDL_FRect radarRect() const;
    float topBarH() const { return skin_.px(22); }
    int incomePerMin() const { return incomePerMin_; }  // recent credit gains (30 s window), per minute

    void updateArmy(const game::World& w, int side);
    void drawArmy(const game::World& w, int side, SpriteCache& icons, float mouseX, float mouseY);
    int armyTypeAt(float x, float y) const;

    // cursorMode: the session's click mode (2 repair, 3 sell) shows its button active.
    // upgradeLit / starportLit: the production panel shows that section.
    // mouseX / mouseY: hover.
    void drawBlock(const game::World& w, int side, int cursorMode, bool upgradeLit, bool starportLit, platform::KeyContext keys, float mouseX = -1,
                   float mouseY = -1);
    // Upgrade reminder: 0..1 = the glow of the UPGRADE button this frame (shown only while an upgrade can start);
    // negative = off (Settings::upgradeReminder). Presentation only.
    void setUpgradePulse(float p) { upgradePulse_ = p; }
    // Brief red flash + micro-shake on the credits readout when a click lacks funds.
    void flashInsufficientFunds() { fundsRejectMs_ = SDL_GetTicks(); }
    void drawTopBar(const game::World& w, int side, float mouseX = -1, float mouseY = -1);

    CommandAction mouseDown(float x, float y, int button, int clicks, const game::World& w, int side);
    void mouseUp() { pressed_ = -1; }
    bool contains(float x, float y) const;
    std::vector<UiSkin::TipLine> tooltipAt(float x, float y, const game::World& w, int side, platform::KeyContext keys) const;

private:
    enum Btn { kRepair, kSell, kGuard, kRetreat, kUpgrade, kStarport, kOptions, kCount };
    SDL_FRect buttonRect(int b) const;
    bool enabled(int b, const game::World& w, int side) const;
    int hit(float x, float y) const;
    SDL_FRect creditsRect() const;
    SDL_FRect powerRect() const;
    SDL_FRect timerRect() const;

    struct ArmyGroup { int type, count; float hpFrac; };
    struct ArmyUnitSample {
        int index = -1;
        int type = -1;
        std::uint32_t bornTick = 0;
        int health = 0;
    };
    struct ArmyHpTrack {
        int type = -1;
        Uint64 dmgMs = 0;
    };
    static constexpr int kArmyPage = 5;
    std::vector<ArmyGroup> army_;
    std::vector<ArmyUnitSample> armyUnits_;
    std::vector<ArmyHpTrack> armyHp_;
    int lastArmySide_ = -1;
    int armyStart_ = 0;
    int lastArmyType_ = -1;
    SDL_FRect lastArmyRect_{};
    int armyPopType_ = -1;
    Uint64 armyPopMs_ = 0;
    int armySlotAt(float x, float y) const;
    float armyHeight() const { return army_.empty() ? 0.f : 23.f; }
    SDL_FRect armyRect(int slot) const;

    struct CreditPopup {
        int delta = 0;
        Uint64 bornMs = 0;
    };
    struct IncomeSample {
        int gain = 0;
        Uint64 ms = 0;
    };

    UiSkin& skin_;
    float panelX_ = 0;
    int outW_ = 0, outH_ = 0;
    int pressed_ = -1;
    int btnFlashIdx_ = -1;
    Uint64 btnFlashMs_ = 0;
    float upgradePulse_ = -1;
    bool timerShown_ = false;
    int lastCreditsSide_ = -1;
    int lastCredits_ = 0;
    double shownCredits_ = -1.0;
    int lastLowPower_ = -1;
    Uint64 powerEventMs_ = 0;
    bool powerEventLow_ = false;
    Uint64 fundsRejectMs_ = 0;
    Uint64 creditPopMs_ = 0;
    int creditPopSign_ = 0;
    Uint64 lastTopBarMs_ = 0;
    int pendingDelta_ = 0;
    Uint64 pendingDeltaMs_ = 0;
    std::vector<CreditPopup> creditPopups_;
    std::vector<IncomeSample> incomeSamples_;
    int incomePerMin_ = 0;
};

}  // namespace d2k::render
