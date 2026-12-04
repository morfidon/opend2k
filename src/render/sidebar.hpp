#pragma once
// Enhanced production panel (the lower part of the right-hand column, under the command block),
// in the modern procedural skin (UiSkin): a power meter on the left (the original's percent / 200
// rule and colours), a segmented control of four tabs with vector icons (Buildings / Infantry /
// Vehicles / Special) with ready badges and a progress line, and a 2-column grid of the large unit /
// building icons (HQ / art-pack pictures) in bezels inside a recessed tray, empty bezels below.
// Production runs as the original clock wedge (FUN_004263b0) plus a progress line, READY / HOLD
// in the original pulsing green. Special holds the palace weapons / air strike, the building
// upgrades (the original's UPGRADE page 0x4278a0) and the starport (0x427690) with PURCHASE. Two
// scroll buttons close the panel. Drawing only reads the World; clicks are translated into
// actions the frontend executes.

#include "formats/uib.hpp"
#include "game/world.hpp"
#include "render/sprites.hpp"
#include "render/ui_skin.hpp"

#include <array>
#include <string>
#include <vector>

namespace d2k::render {

struct SidebarAction {
    enum Kind {
        None, BuildBuilding, CancelBuilding, BeginPlacement, BuildUnit, CancelUnit,
        SpecialWeapon,   // type = unit behaviour (saboteur / fremen): launch now
        TargetWeapon,    // type = unit behaviour (ornithopter / death hand): pick a target on the map
        StarportPick, StarportUnpick,     // type = unit template
        StarportPurchase, StarportCancel,
        Upgrade,         // type = building group (GenerateUpgradePickOrder)
        CancelUpgrade,   // type = building template being upgraded (hold, then cancel)
    } kind = None;
    int type = -1;
};

// Display names as the original's tooltips show them (FUN_0044b5c0): the Text.UIB entry of the
// template's group name, else the template name in title case.
std::string unitDisplayName(const game::World& w, const formats::StringTable* strings, int type);
std::string buildingDisplayName(const game::World& w, const formats::StringTable* strings, int type);

void appendBuildingStats(std::vector<UiSkin::TipLine>& lines, const game::World& world, int type);
void appendUnitStats(std::vector<UiSkin::TipLine>& lines, const game::World& world, int type, bool includeMaxHp);

class Sidebar {
public:
    Sidebar(UiSkin& skin, SpriteCache& sprites) : skin_(skin), sprites_(sprites) {}

    enum class Tab { Buildings, Infantry, Vehicles, Special };

    // Lays out and draws into `area` (the panel below the radar block down to the window's
    // bottom); remembers the hit rectangles for click(). mouse = for the hover highlight.
    void draw(const SDL_FRect& area, const game::World& w, int side, float mouseX, float mouseY);
    // Mouse press at (x, y) with SDL button index; returns what to do. Leaving the Special tab
    // with starport picks cancels them (as the original's MAIN button does).
    SidebarAction click(float x, float y, int button, const game::World& w, int side);
    void mouseUp() { pressedArrow_ = -1; pressed_ = false; }
    void scroll(float x, float y, float wheel);
    bool contains(float x, float y) const;
    // Open the Special tab at the palace / starport / upgrade section (STARPORT / UPGRADE buttons).
    void showPalace(bool on) { if (on) jump(Section::Palace); }
    void showStarport(bool on) { if (on) jump(Section::Starport); }
    void showUpgrades(bool on) { if (on) jump(Section::Upgrades); }
    bool starportShown() const { return tab_ == Tab::Special && section_ == Section::Starport; }
    bool upgradesShown() const { return tab_ == Tab::Special && section_ == Section::Upgrades; }
    // Text.UIB for the unit / building names (Templates group names, case-insensitive).
    void setStrings(const formats::StringTable* t) { strings_ = t; }
    // Reset transient presentation trackers (mission restart, save load, side switch).
    void reset();
    // Hover tooltip for the mouse at (x, y) (call after draw(); nothing outside the panel).
    void drawTooltip(float x, float y, const game::World& w, int side, float maxX, float maxY);
    // True once when a click was rejected due to zero/insufficient credits (lets CommandPanel flash credits).
    bool takeInsufficientFundsFlash() {
        const bool v = insufficientFundsFlash_;
        insufficientFundsFlash_ = false;
        return v;
    }
    std::string unitName(const game::World& w, int type) const;
    std::string buildingName(const game::World& w, int type) const;
    // Not original: Extended production queue mode (Settings::productionQueue) - busy factories'
    // unit icons are not greyed; queued types show their count / an infinity mark.
    bool extendedQueue = false;
    // Not original: recent income in credits per minute (CommandPanel::incomePerMin), for the
    // "can't afford yet" estimate on icons whose remaining cost exceeds the credits; -1 = off.
    int incomePerMin = -1;

private:
    enum class Section { None, Palace, Upgrades, Starport };
    struct Item {
        enum Kind { Building, Unit, Upgrade, Port, Header, Purchase, Cancel } kind = Building;
        int type = -1, group = -1;
        int iconFrame = -1, cost = 0, level = 0;
        int stock = 0, ordered = 0;  // starport
        bool available = true;       // starport: can be picked now
        Section section = Section::None;  // headers
        SDL_FRect rc{};
    };
    void jump(Section s) {
        if (tab_ != Tab::Special || section_ != s) {
            tabSwitchMs_ = SDL_GetTicks();
            overscrollEdge_ = 0;
        }
        tab_ = Tab::Special;
        section_ = s;
        jumpPending_ = true;
    }
    std::vector<Item> items(Tab t, const game::World& w, int side) const;
    std::vector<game::BuildOption> upgradeList(const game::World& w, int side) const;
    void drawTabs(const game::World& w, int side, float mouseX, float mouseY,
                  const std::array<std::vector<Item>, 4>& tabItems);
    void drawItem(const Item& it, const game::World& w, int side, bool hover);
    void drawSlotIcon(const SDL_FRect& rc, int frame, bool greyed, const game::QueueState& q, int house, UiSkin::Bezel st);
    void drawReadyText(const SDL_FRect& rc, const char* text, float flash = 0.0f, bool sheen = false);
    void drawShortfall(const SDL_FRect& rc, int remainingCost, int credits);
    void drawQueueCount(const SDL_FRect& rc, const game::AutoQueueState& st, float pop = 0.0f);
    void drawPower(unsigned actualPercent, unsigned previewPercent, float dt);
    void drawFooter(float mouseX, float mouseY);
    int arrowAt(float x, float y) const;
    SDL_FRect arrowRect(int i) const;
    void scrollBy(float px);
    static int itemAnimKey(Item::Kind kind, int type) { return (int(kind) << 16) | (type & 0xFFFF); }
    float readyFlashFor(int key, bool ready, Uint64 now);
    float clickPopFor(int key, Uint64 now) const;
    void triggerClickPop(int key);
    float shakeOffsetFor(int key, Uint64 now) const;
    void triggerShake(int key, bool insufficientFunds = false);
    float cancelFlashFor(int key, Uint64 now) const;
    void triggerCancelFlash(int key);

    struct ReadyTrack {
        int key = -1;
        Uint64 sinceMs = 0;
    };
    struct PortPriceTrack {
        int type = -1;
        int lastCost = 0;
        int deltaDir = 0;  // -1 cheaper, +1 costlier
        Uint64 changedMs = 0;
    };
    struct UnlockTrack {
        int key = -1;
        Tab tab = Tab::Buildings;
        Uint64 sinceMs = 0;
    };
    void updateUnlocks(const std::array<std::vector<Item>, 4>& tabItems, int side, Uint64 now);
    float unlockGlowFor(int key, Uint64 now) const;
    bool tabHasFreshUnlock(Tab t, Uint64 now) const;

    UiSkin& skin_;
    SpriteCache& sprites_;
    SDL_FRect area_{}, tray_{}, power_{}, footer_{};
    SDL_FRect tabRc_[4]{};
    std::vector<Item> laid_;   // this frame's items with rectangles (current tab)
    Tab tab_ = Tab::Buildings;
    Section section_ = Section::None;
    bool jumpPending_ = false;
    float scroll_[4] = {0, 0, 0, 0};
    float scrollTarget_[4] = {0, 0, 0, 0};
    int overscrollEdge_ = 0;       // -1 top edge hit, +1 bottom edge hit
    Uint64 overscrollMs_ = 0;
    float tabIndicatorX_ = -1.0f;
    float tabIndicatorVel_ = 0.0f;
    Uint64 tabSwitchMs_ = 0;
    float shownPower_ = -1.0f;
    int lastPowerSide_ = -1;
    int lastActualLowPower_ = -1;  // -1 unset, 0 >=100%, 1 <100%
    Uint64 powerTransitionMs_ = 0;
    bool powerTransitionToLow_ = false;
    Uint64 lastDrawMs_ = 0;
    int clickPopKey_ = -1;
    Uint64 clickPopMs_ = 0;
    int shakeKey_ = -1;
    Uint64 shakeMs_ = 0;
    int cancelFlashKey_ = -1;
    Uint64 cancelFlashMs_ = 0;
    bool insufficientFundsFlash_ = false;
    std::vector<ReadyTrack> readyTracks_;
    int lastPortSide_ = -1;
    std::vector<PortPriceTrack> portPrices_;
    int lastUnlockSide_ = -1;
    std::vector<int> seenUnlockKeys_;
    std::vector<UnlockTrack> freshUnlocks_;
    float contentH_ = 0, rowPitch_ = 0;
    int pressedArrow_ = -1;
    bool pressed_ = false;  // left button held on an item (pressed bezel while over it)
    const formats::StringTable* strings_ = nullptr;
};

}  // namespace d2k::render
